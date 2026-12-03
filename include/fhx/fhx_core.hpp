// fhx_core.hpp
//
// Portable core of the FHX (Emerson DeltaV configuration) streaming parser.
//
// This header has NO dependency on Python, Node, Emscripten or any OS API. It
// needs only the C++14 standard library (<string>, <vector>, <memory>,
// <cstring>, <cstdint>, <cstddef>, <utility>). It is header-only: every binding
// (CPython, N-API, WebAssembly, a CLI tool) includes it from exactly one or
// more translation units and supplies two things of its own:
//
//   1. a ByteReader  -- where the raw bytes come from (file, fd, JS buffer...)
//   2. a tree walker -- how an fhx::Object becomes a host-language object
//
// Public surface, in the order a binding author meets it:
//
//   fhx::ByteReader    pull-style input interface the host implements
//   fhx::MemoryReader  ready-made ByteReader over a byte range in memory
//   fhx::Options       unescape / skip_errors
//   fhx::Parser        facade: next() returns one top-level Object at a time
//   fhx::Next          result code of Parser::next()
//   fhx::ErrorInfo     structural-error description (no exception escapes)
//   fhx::Object, Field, Value, Kind, BodyItem   the parsed tree
//
// The lower layers (Transcoder, Source, StreamParser, ParseError) are public
// too, for hosts that want finer control, but most bindings only need Parser.
//
// See docs/FHX_CORE.md for the full description and porting notes.

#ifndef FHX_CORE_HPP
#define FHX_CORE_HPP

#include <string>
#include <cstring>           // memchr for fast newline scanning in Source
#include <vector>
#include <memory>            // std::unique_ptr for the tree nodes
#include <cstdint>
#include <cstddef>
#include <utility>

// ------------------------------------------------------------------ constants

// Fixed read/buffer granularity (compile-time). This is the number of bytes
// requested from the ByteReader per read() and transcoded into the UTF-8
// working buffer. The working buffer still grows beyond this if a single token
// needs more lookahead, so no object is ever un-parseable; this constant only
// sets the I/O block size and the read-ahead slack.
//
// To override at build time (e.g. in CMakeLists.txt):
//   target_compile_definitions(fhx PRIVATE FHX_BUFFER_SIZE=4194304)  // 4 MiB
#ifndef FHX_BUFFER_SIZE
#define FHX_BUFFER_SIZE (1u << 20)   /* 1 MiB */
#endif

namespace fhx {

// --------------------------------------------------------------- C++ data model
//
// Parsing builds this lightweight tree (Object/Value); each binding then walks
// it to produce host-language objects. Keeping an intermediate tree (rather
// than emitting host objects directly) keeps the parser free of any host
// runtime's bookkeeping and is what makes the core portable.
//
// PERFORMANCE NOTES (why the shapes below):
//   * `Value` is a small POD-ish struct stored BY VALUE inside Field (not behind
//     a pointer). Scalar/string values are by far the most numerous nodes, so
//     giving each one its own heap allocation was a major cost; inlining them
//     into the Field vectors removes ~all per-value heap churn.
//   * `Kind` is an enum, not a std::string, so classifying a value costs nothing
//     and doesn't allocate.
//   * Object children use std::unique_ptr (recursive type needs indirection);
//     unique_ptr avoids the atomic refcount traffic that shared_ptr incurs.

// A value's kind.
enum class Kind : unsigned char { String, Scalar, Compound, Bytes, Index };

// A parsed value, stored inline in Field. `text` holds:
//   String   -> the decoded content of a "..." (doubled "" collapsed; wrapper
//               dropped; optionally unescaped)
//   Scalar   -> the unquoted token (number / enum / T / F / -1 / ...)
//   Compound -> the RAW text of a { ... } value, INCLUDING the braces
//   Bytes    -> the RAW text of a ( ... ) value, INCLUDING the parens
//   Index    -> the RAW text of a [ ... ] value, INCLUDING the brackets
struct Value {
    Kind kind = Kind::Scalar;
    std::string text;
};

// A NAME=VALUE pair (header attribute or body field). The value is inline.
struct Field {
    std::string name;
    Value value;
};

struct Object;
using ObjectPtr = std::unique_ptr<Object>;

// One entry in an object's body, in document order. It is EITHER a field
// (is_object == false, `field` valid) OR a child object (is_object == true,
// `child` valid). Preserving order + duplicates here is what lets a binding
// group children into per-type lists deterministically.
struct BodyItem {
    bool is_object = false;
    Field field;                 // valid when !is_object
    ObjectPtr child;             // valid when is_object
};

// A parsed object node. `attributes` are the header ATTR=VALUE pairs; `items`
// is the ordered body (fields + children); line/col/offset mark where the
// object's TYPE keyword starts (the first token) and end_* mark the closing
// '}' (the last token). Comments are skipped during parsing and not stored.
//
// Positions: line and col are 1-based; offset is 0-based. col and offset count
// BYTES of the decoded UTF-8 stream (after BOM removal / UTF-16 transcoding),
// not code points and not bytes of the original file.
struct Object {
    std::string type;
    std::vector<Field> attributes;   // header attributes, in order
    std::vector<BodyItem> items;     // body: fields + children, in order
    size_t line = 0, col = 0, offset = 0;               // first token ('TYPE')
    size_t end_line = 0, end_col = 0, end_offset = 0;   // last token ('}')
};

// ------------------------------------------------------------ parse exception
// Thrown by StreamParser on a structural error. fhx::Parser::next() catches it
// and reports it as an ErrorInfo, so it never crosses into a binding unless
// the binding drives StreamParser directly.
struct ParseError {
    std::string message;
    size_t line, col, offset;
};

// ================================================================= ByteReader
// The ONE thing a host must supply for streaming input. The parser pulls raw,
// undecoded bytes through it; it never opens, seeks or closes anything itself.
struct ByteReader {
    virtual ~ByteReader() = default;

    // Produce the next block of raw bytes.
    //   hint   preferred block size (FHX_BUFFER_SIZE). Returning more or fewer
    //          bytes is fine.
    //   *data  set to the first byte of the block. The block must stay valid
    //          until the next read() call or the reader's destruction; the
    //          parser copies what it needs before calling read() again.
    //   *len   set to the block length. 0 means END OF INPUT (and is final:
    //          read() is not called again afterwards).
    // Return true on success (including EOF), false on an I/O error. After a
    // false return the parser stops reading and Parser::next() reports
    // Next::IoError; the host keeps its own error detail (errno, a pending
    // Python exception, a JS error, ...).
    virtual bool read(size_t hint, const char** data, size_t* len) = 0;
};

// A ByteReader over a byte range already in memory (a mapped file, a JS
// ArrayBuffer copied into the WASM heap, a Node Buffer, ...). It hands the
// range out in `hint`-sized slices, so the parser's working buffer stays about
// one block regardless of input size. Does not own or copy the range: the
// caller keeps it alive for the lifetime of the Parser.
struct MemoryReader final : ByteReader {
    const char* p = nullptr;
    size_t left = 0;
    MemoryReader() = default;
    MemoryReader(const char* data, size_t len) : p(data), left(len) {}
    bool read(size_t hint, const char** data, size_t* len) override {
        size_t n = left < hint ? left : hint;
        *data = p; *len = n;
        p += n; left -= n;
        return true;
    }
};

// ================================================================= Transcoder
// Converts an incoming byte stream (of unknown encoding) into UTF-8, carrying
// incomplete units across feed() calls so a multi-byte character split across
// two reads is still decoded correctly.
//
// feed() is called once per raw read block. It appends whatever it can fully
// decode to `out` (the shared UTF-8 buffer) and keeps any undecodable tail in
// `raw_carry` to be completed by the next call.
//
// NOTE: UTF-16 input is decoded and re-encoded, so it always yields well-formed
// UTF-8. UTF-8 input is passed through WITHOUT validation; only a truncated
// trailing sequence is held back. A binding whose string constructor rejects
// malformed UTF-8 must be prepared for that on corrupt files.
struct Transcoder {
    enum Enc { UNKNOWN, UTF8, UTF16LE };
    Enc enc = UNKNOWN;              // decided once, on the first bytes (see detect)
    std::string raw_carry;          // undecoded leftover bytes from prior feed()s
    uint32_t pending_hi = 0;        // pending UTF-16 high surrogate (0 = none),
                                    // used when a surrogate pair splits across reads
    bool bom_done = false;          // has the BOM/encoding decision been made yet?

    // Append one Unicode code point `cp` to `out` as 1-4 UTF-8 bytes. Standard
    // UTF-8 encoding: the lead byte's high bits encode the length, and each
    // continuation byte is 10xxxxxx.
    static void append_cp(uint32_t cp, std::string& out) {
        if (cp <= 0x7F) {                                  // 1 byte  (ASCII)
            out.push_back(static_cast<char>(cp));
        } else if (cp <= 0x7FF) {                          // 2 bytes
            out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        } else if (cp <= 0xFFFF) {                         // 3 bytes
            out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        } else {                                           // 4 bytes
            out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        }
    }

    // Decide the encoding from the leading bytes (a Byte Order Mark), once.
    //   FF FE       -> UTF-16-LE (BOM stripped)
    //   EF BB BF    -> UTF-8 with BOM (BOM stripped)
    //   otherwise   -> plain UTF-8 / ASCII
    // If fewer than 3 bytes are available and we are not at EOF, we wait (return
    // false) so a BOM split across the very first tiny read is still recognized.
    bool detect(bool eof) {
        if (bom_done) return true;
        const std::string& b = raw_carry;
        if (b.size() >= 2 && (unsigned char)b[0] == 0xFF && (unsigned char)b[1] == 0xFE) {
            enc = UTF16LE; raw_carry.erase(0, 2); bom_done = true; return true;
        }
        if (b.size() >= 3 && (unsigned char)b[0] == 0xEF && (unsigned char)b[1] == 0xBB
                          && (unsigned char)b[2] == 0xBF) {
            enc = UTF8; raw_carry.erase(0, 3); bom_done = true; return true;
        }
        // Not enough bytes to be sure of a BOM yet: wait for more unless EOF.
        if (!eof && b.size() < 3) return false;
        enc = UTF8; bom_done = true; return true;   // default: UTF-8 / ASCII
    }

    // Consume one raw read block. `data`/`len` is the new block; `eof` is true on
    // the final (empty) read. Fully-decoded UTF-8 is appended to `out`; anything
    // that can't yet be decoded stays in raw_carry for next time. Recoverable
    // encoding oddities are reported via `warnings` (may be null).
    void feed(const char* data, size_t len, bool eof, std::string& out,
              std::vector<std::string>* warnings) {
        if (len) raw_carry.append(data, len);   // new bytes join any prior leftover
        if (!detect(eof)) return;               // still waiting to identify a BOM

        if (enc == UTF16LE) {
            // Process whole 16-bit code units. A surrogate pair (a high unit
            // 0xD800-0xDBFF followed by a low unit 0xDC00-0xDFFF) encodes one
            // code point > 0xFFFF. Either half can be the last unit of this
            // block, so a half is remembered in pending_hi across feed() calls.
            const unsigned char* p = reinterpret_cast<const unsigned char*>(raw_carry.data());
            size_t n = raw_carry.size(), i = 0;
            while (i + 1 < n) {                         // need 2 bytes for a unit
                uint32_t u = p[i] | (uint32_t(p[i + 1]) << 8);   // little-endian
                i += 2;
                if (u >= 0xD800 && u <= 0xDBFF) {       // high surrogate: remember it
                    pending_hi = u;
                } else if (u >= 0xDC00 && u <= 0xDFFF) { // low surrogate: pair up
                    if (pending_hi) {
                        uint32_t cp = 0x10000 + ((pending_hi - 0xD800) << 10) + (u - 0xDC00);
                        append_cp(cp, out); pending_hi = 0;
                    } else if (warnings) {              // low without a preceding high
                        warnings->push_back("lone low surrogate in UTF-16 input");
                    }
                } else {                                // ordinary BMP code point
                    if (pending_hi && warnings)         // a high that never paired
                        warnings->push_back("unpaired high surrogate in UTF-16 input");
                    pending_hi = 0;
                    append_cp(u, out);
                }
            }
            // Keep the trailing odd byte (if any) for the next block.
            std::string leftover(reinterpret_cast<const char*>(p + i), n - i);
            raw_carry.swap(leftover);
            if (eof && !raw_carry.empty() && warnings)
                warnings->push_back("trailing odd byte in UTF-16 input");
            return;
        }

        // UTF-8 / ASCII path: emit the longest prefix that ends on a COMPLETE
        // UTF-8 sequence, and hold back a trailing partial multi-byte sequence.
        std::string& b = raw_carry;
        size_t n = b.size(), cut = n;              // `cut` = how many bytes to emit
        if (!eof && n > 0) {
            // Walk back over up to 3 continuation bytes (10xxxxxx) to find the
            // lead byte of the final sequence...
            size_t j = n;
            size_t back = 0;
            while (j > 0 && ((unsigned char)b[j - 1] & 0xC0) == 0x80 && back < 3) { --j; ++back; }
            if (j > 0) {
                // ...then infer how many bytes that lead byte needs, and if the
                // buffer doesn't yet contain them all, hold the partial tail back.
                unsigned char lead = (unsigned char)b[j - 1];
                size_t need = 1;
                if ((lead & 0x80) == 0x00) need = 1;        // 0xxxxxxx  ASCII
                else if ((lead & 0xE0) == 0xC0) need = 2;   // 110xxxxx
                else if ((lead & 0xF0) == 0xE0) need = 3;   // 1110xxxx
                else if ((lead & 0xF8) == 0xF0) need = 4;   // 11110xxx
                size_t have = n - (j - 1);
                if (have < need) cut = j - 1;   // incomplete tail, hold it back
            }
        }
        out.append(b.data(), cut);                 // emit the complete prefix
        std::string leftover(b.data() + cut, n - cut);
        b.swap(leftover);                          // keep the partial tail
    }
};

// ==================================================================== helpers
inline bool is_ws(char c) {
    return c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '\f' || c == '\v';
}
// characters that terminate an unquoted word/scalar
inline bool is_delim(char c) {
    return is_ws(c) || c == '=' || c == '{' || c == '}' ||
           c == '(' || c == ')' || c == '[' || c == ']' || c == '"';
}

// The three ways a '"' inside a string is interpreted (see StreamParser::
// classify_here): a doubled "" is one literal quote; the exact 5-byte sequence
// " <CR><LF><TAB> " is a DeltaV/Objectivity storage artifact to be dropped; any
// other lone " terminates the string.
enum QuoteKind { Q_ESCAPE, Q_WRAPPER, Q_CLOSE };

// ==================================================================== Source
// A character source that the parser pulls from ONE character at a time. It
// hides all buffering/refilling/transcoding, so the parser is a clean single
// pass: every input byte is touched exactly once (there is no separate
// object-boundary scan).
//
// Buffering: `buf_` holds a window of decoded UTF-8; `pos_` is the read cursor.
// ensure(k) guarantees at least k characters are available at pos_ (or EOF),
// compacting the consumed prefix and reading another block when needed. Only a
// tiny lookahead (<=5) is ever required to CLASSIFY a token; token CONTENT is
// consumed straight into the output string, so the input window stays ~one
// block regardless of how large a value is.
//
// Position: line/col/offset are maintained incrementally as characters are
// consumed, so the parser gets O(1) positions with no rescanning.
struct Source {
    ByteReader* reader = nullptr;  // NOT owned. null = no streaming input (the
                                   // buffer was pre-filled, see Parser::load_memory)
    Transcoder trans;
    std::string buf_;
    size_t pos_ = 0;
    bool input_done = false;       // no more raw bytes will come from the reader
    bool io_error = false;         // reader->read() returned false (pending report)
    std::vector<std::string> warnstore;   // transcode warnings, drained by caller

    // Absolute position of buf_[pos_] in the whole (decoded) input.
    size_t offset = 0, line = 1, col = 1;

    // Pull one raw block from the reader and transcode it onto the end of buf_.
    void refill() {
        if (input_done) return;
        if (!reader) { input_done = true; trans.feed(nullptr, 0, true, buf_, &warnstore); return; }
        const char* data = nullptr; size_t len = 0;
        if (!reader->read((size_t)FHX_BUFFER_SIZE, &data, &len)) {
            input_done = true; io_error = true;         // host holds the detail
            return;
        }
        bool eof = (len == 0);
        trans.feed(data, len, eof, buf_, &warnstore);
        if (eof) input_done = true;
    }

    // Ensure >= need chars available at pos_ (or EOF). Compacts first so the
    // window doesn't grow. Returns the number actually available.
    size_t ensure(size_t need) {
        while (buf_.size() - pos_ < need && !input_done) {
            if (pos_ > 0) { buf_.erase(0, pos_); pos_ = 0; }   // compact
            refill();
        }
        return buf_.size() - pos_;
    }

    // Character `ahead` positions past the cursor, or -1 if beyond EOF.
    int peek(size_t ahead = 0) {
        if (buf_.size() - pos_ <= ahead) ensure(ahead + 1);
        size_t i = pos_ + ahead;
        return i < buf_.size() ? (int)(unsigned char)buf_[i] : -1;
    }
    // Consume and return one character (updating position), or -1 at EOF.
    int getc() {
        if (pos_ >= buf_.size()) { ensure(1); if (pos_ >= buf_.size()) return -1; }
        char c = buf_[pos_++];
        ++offset;
        if (c == '\n') { ++line; col = 1; } else { ++col; }
        return (int)(unsigned char)c;
    }
    bool at_eof() { return peek() < 0; }

    // ---- fast-path accessors (let hot loops scan the buffer directly instead
    // of paying peek()+getc() overhead per character) ----
    size_t avail() const { return buf_.size() - pos_; }     // buffered chars ahead
    const char* head() const { return buf_.data() + pos_; } // ptr to buf_[pos_]
    // Consume n already-buffered chars, updating line/col/offset. Uses memchr to
    // find newlines so the common newline-free span (words, string content) is
    // O(1)-ish rather than a per-character branch.
    void skip_buffered(size_t n) {
        const char* base = buf_.data() + pos_;
        const char* e = base + n;
        const char* nl = (const char*)memchr(base, '\n', n);
        if (!nl) {
            col += n;                       // no newline in the span
        } else {
            const char* last = nl; size_t lines = 1;
            for (;;) {
                const char* m = (const char*)memchr(last + 1, '\n', (size_t)(e - (last + 1)));
                if (!m) break;
                last = m; ++lines;
            }
            line += lines;
            col = (size_t)(e - last);       // chars after the final '\n', 1-based
        }
        pos_ += n; offset += n;
    }
};

// ============================================================== StreamParser
// Single-pass recursive-descent parser reading from a Source. It builds the
// small per-object tree (Object/Value). On a structural error it throws
// ParseError carrying the position of the failing character, and remembers the
// position/type of the current top-level object; the caller then either stops
// or discards the object and resyncs to the next one (see Parser::next).
//
// /* ... */ comments are treated as whitespace: they are consumed so the
// grammar stays intact, but their contents are discarded and never recorded.
class StreamParser {
public:
    StreamParser(Source& src, bool unescape, std::vector<std::string>& warnings)
        : s_(src), unescape_(unescape), warnings_(warnings) {}

    bool at_eof() { return s_.at_eof(); }

    // Skip whitespace + /* */ comments (comments are discarded).
    void skip_trivia() { skip_trivia_impl(); }

    // Parse one top-level object.
    ObjectPtr parse_top_object() {
        depth_ = 0;
        // Record the object's own position for error reporting.
        obj_line_ = s_.line; obj_col_ = s_.col; obj_offset_ = s_.offset;
        ObjectPtr o = parse_object_impl(/*top=*/true);
        return o;
    }

    // After an error, in skip mode: consume the rest of the broken object so
    // the next parse starts cleanly at the following top-level object.
    // Best-effort for corrupt input: balance structural braces (honoring
    // strings/comments) back to depth 0. If we were not yet inside a body
    // (depth_==0), skip forward to and through the next balanced { ... }.
    // May itself throw ParseError (EOF inside a string or bracket).
    void resync() {
        int depth = depth_;
        if (depth == 0) {                    // error before body opened
            while (!s_.at_eof() && s_.peek() != '{') consume_one_raw();
            if (s_.at_eof()) return;
        }
        // Now balance braces to 0.
        while (!s_.at_eof()) {
            int c = s_.peek();
            if (c == '"') { skip_string_raw(nullptr); continue; }
            if (c == '/' && s_.peek(1) == '*') { skip_comment(nullptr); continue; }
            if (c == '(') { skip_balanced_raw('(', ')', nullptr); continue; }
            if (c == '[') { skip_balanced_raw('[', ']', nullptr); continue; }
            if (c == '{') { ++depth; s_.getc(); continue; }
            if (c == '}') { s_.getc(); if (--depth <= 0) return; continue; }
            s_.getc();
        }
    }

    // Error context accessors (for the caller building the error record).
    const std::string& cur_type() const { return cur_type_; }
    size_t obj_line() const { return obj_line_; }
    size_t obj_col() const { return obj_col_; }
    size_t obj_offset() const { return obj_offset_; }

private:
    // ---- object ----
    ObjectPtr parse_object_impl(bool top) {
        skip_trivia_impl();
        auto obj = std::make_unique<Object>();
        obj->line = s_.line; obj->col = s_.col; obj->offset = s_.offset;
        std::string type = read_word();
        if (type.empty()) fail("expected object type");
        if (top) { cur_type_ = type; obj_line_ = obj->line;
                   obj_col_ = obj->col; obj_offset_ = obj->offset; }
        obj->type = std::move(type);

        // Header attributes up to '{'.
        for (;;) {
            skip_trivia_impl();
            int c = s_.peek();
            if (c == '{' || c == -1 || c == '}') break;
            std::string name = read_word();
            if (name.empty()) { warn("unexpected character in object header"); s_.getc(); continue; }
            skip_trivia_impl();
            if (s_.peek() == '=') { s_.getc(); skip_trivia_impl();
                                    obj->attributes.push_back({ std::move(name), parse_value() }); }
            else { warn("header attribute '" + name + "' without '='");
                   obj->attributes.push_back({ std::move(name), Value{ Kind::Scalar, "" } }); }
        }
        expect('{'); ++depth_;
        parse_body(obj);
        expect_close(obj); --depth_;
        return obj;
    }

    void parse_body(const ObjectPtr& obj) {
        std::vector<BodyItem>& items = obj->items;
        for (;;) {
            skip_trivia_impl();
            int c = s_.peek();
            if (c == '}' || c == -1) return;
            if (c == '"' || c == '(' || c == '[' || c == '=') {
                warn(std::string("unexpected '") + (char)c + "' at start of body item");
                s_.getc(); continue;
            }
            // Position of the first token of this item (before we read its name),
            // so a child object records where its type keyword actually starts.
            size_t il = s_.line, ic = s_.col, io = s_.offset;
            std::string name = read_word();
            if (name.empty()) { warn("unexpected character in body"); s_.getc(); continue; }
            skip_trivia_impl();
            int d = s_.peek();
            if (d == '=') {                                   // field
                s_.getc(); skip_trivia_impl();
                BodyItem it; it.is_object = false;
                it.field.name = std::move(name);
                it.field.value = parse_value();
                items.push_back(std::move(it));
            } else if (d == '{' || (d != '}' && d != -1)) {   // child object
                ObjectPtr child = parse_child(std::move(name), il, ic, io);
                BodyItem it; it.is_object = true; it.child = std::move(child);
                items.push_back(std::move(it));
            } else {                                          // bare word (rare)
                warn("body item '" + name + "' has no value or body");
                BodyItem it; it.is_object = false;
                it.field.name = std::move(name); it.field.value = Value{ Kind::Scalar, "" };
                items.push_back(std::move(it));
            }
        }
    }

    ObjectPtr parse_child(std::string name, size_t sline, size_t scol, size_t soff) {
        auto child = std::make_unique<Object>();
        child->line = sline; child->col = scol; child->offset = soff;   // first token
        child->type = std::move(name);
        for (;;) {
            skip_trivia_impl();
            int c = s_.peek();
            if (c == '{' || c == -1 || c == '}') break;
            std::string an = read_word();
            if (an.empty()) { warn("unexpected char in child header"); s_.getc(); continue; }
            skip_trivia_impl();
            if (s_.peek() == '=') { s_.getc(); skip_trivia_impl();
                                    child->attributes.push_back({ std::move(an), parse_value() }); }
            else { warn("child attribute '" + an + "' without '='");
                   child->attributes.push_back({ std::move(an), Value{ Kind::Scalar, "" } }); }
        }
        expect('{'); ++depth_;
        parse_body(child);
        expect_close(child); --depth_;
        return child;
    }

    // ---- values ----
    Value parse_value() {
        skip_trivia_impl();
        int c = s_.peek();
        if (c == '"') return parse_string();
        if (c == '{') return parse_compound();
        if (c == '(') return parse_raw_block('(', ')', Kind::Bytes);
        if (c == '[') return parse_raw_block('[', ']', Kind::Index);
        std::string w = read_word();
        if (w.empty()) fail("expected a value");
        return Value{ Kind::Scalar, std::move(w) };
    }

    // Classify a '"' using small lookahead (doubled "", 5-byte wrapper, or close).
    QuoteKind classify_here() {
        int n1 = s_.peek(1);
        if (n1 == '"') return Q_ESCAPE;
        if (n1 == '\r' || n1 == '\n' || n1 == '\t') {
            if (s_.peek(1) == '\r' && s_.peek(2) == '\n' &&
                s_.peek(3) == '\t' && s_.peek(4) == '"') return Q_WRAPPER;
            return Q_CLOSE;    // quote against control byte but not the exact quintet
        }
        return Q_CLOSE;        // includes n1 == -1 (EOF): a trailing quote closes
    }

    Value parse_string() {
        s_.getc();                                   // opening quote
        std::string out;
        for (;;) {
            // Fast-scan buffered content up to the next '"'.
            const char* b = s_.head(); size_t n = s_.avail(), i = 0;
            while (i < n && b[i] != '"') ++i;
            if (i) { out.append(b, i); s_.skip_buffered(i); }
            int c = s_.peek();
            if (c == -1) fail("unterminated string");
            if (c == '"') {
                QuoteKind q = classify_here();
                if (q == Q_ESCAPE)  { s_.getc(); s_.getc(); out.push_back('"'); continue; }
                if (q == Q_WRAPPER) { for (int k = 0; k < 5; ++k) s_.getc(); continue; }
                s_.getc();                            // Q_CLOSE
                return Value{ Kind::String, unescape_ ? apply_escapes(out) : std::move(out) };
            }
            // else: buffer boundary landed exactly at end; loop refills via peek.
        }
    }

    // Compound { ... }: capture RAW text including braces, brace-balanced and
    // honoring strings/comments/nested ()/[] so their contents can't miscount.
    // A comment INSIDE a compound is part of the raw value text and is kept
    // there verbatim (it is not "recorded" as a comment anywhere).
    Value parse_compound() {
        std::string raw;
        int depth = 0;
        for (;;) {
            // Fast-scan plain chars up to a structural/quote/comment character.
            const char* b = s_.head(); size_t n = s_.avail(), i = 0;
            while (i < n) {
                char c = b[i];
                if (c == '{' || c == '}' || c == '"' || c == '(' || c == '[' || c == '/') break;
                ++i;
            }
            if (i) { raw.append(b, i); s_.skip_buffered(i); }
            int c = s_.peek();
            if (c == -1) fail("unterminated '{ }' value");
            if (c == '"') { skip_string_raw(&raw); continue; }
            if (c == '/') { if (s_.peek(1) == '*') { skip_comment(&raw); continue; }
                            raw.push_back('/'); s_.getc(); continue; }
            if (c == '(') { skip_balanced_raw('(', ')', &raw); continue; }
            if (c == '[') { skip_balanced_raw('[', ']', &raw); continue; }
            if (c == '{') { ++depth; raw.push_back((char)s_.getc()); continue; }
            if (c == '}') { raw.push_back((char)s_.getc()); if (--depth == 0) break; continue; }
        }
        return Value{ Kind::Compound, std::move(raw) };
    }

    Value parse_raw_block(char open, char close, Kind kind) {
        std::string raw;
        skip_balanced_raw(open, close, &raw);
        return Value{ kind, std::move(raw) };
    }

    // ---- low-level scanners ----
    // Consume a balanced open/close block, appending raw chars to *out (if set).
    // Honors quoted strings so a delimiter inside a string doesn't miscount.
    void skip_balanced_raw(char open, char close, std::string* out) {
        int depth = 0;
        for (;;) {
            // Fast-scan plain chars (not a delimiter that needs handling).
            const char* b = s_.head(); size_t n = s_.avail(), i = 0;
            while (i < n) {
                char c = b[i];
                if (c == open || c == close || c == '"') break;
                ++i;
            }
            if (i) { if (out) out->append(b, i); s_.skip_buffered(i); }
            int c = s_.peek();
            if (c == -1) fail(std::string("unterminated '") + open + "' value");
            if (c == '"') { skip_string_raw(out); continue; }
            if (c == open)  { ++depth; emit(out, s_.getc()); continue; }
            if (c == close) { emit(out, s_.getc()); if (--depth == 0) return; continue; }
            // (only reached if fast-scan stopped at buffer end) -> loop refills
        }
    }
    // Consume a "..." string raw (quotes + content + wrapper/doubles) into *out.
    void skip_string_raw(std::string* out) {
        emit(out, s_.getc());                         // opening quote
        for (;;) {
            int c = s_.peek();
            if (c == -1) fail("unterminated string");
            if (c == '"') {
                QuoteKind q = classify_here();
                if (q == Q_ESCAPE)  { emit(out, s_.getc()); emit(out, s_.getc()); continue; }
                if (q == Q_WRAPPER) { for (int k = 0; k < 5; ++k) emit(out, s_.getc()); continue; }
                emit(out, s_.getc()); return;         // Q_CLOSE
            }
            emit(out, s_.getc());
        }
    }
    // Consume a /* ... */ comment. If `raw` is set, append its bytes there (used
    // when a comment sits inside a compound's raw text); otherwise the comment
    // is discarded entirely.
    void skip_comment(std::string* raw) {
        emit(raw, s_.getc()); emit(raw, s_.getc());   // "/*"
        for (;;) {
            // Fast-scan comment body up to the next '*'.
            const char* b = s_.head(); size_t n = s_.avail(), i = 0;
            while (i < n && b[i] != '*') ++i;
            if (i) { if (raw) raw->append(b, i); s_.skip_buffered(i); }
            int c = s_.peek();
            if (c == -1) return;                      // unterminated: swallow to EOF
            if (c == '*') {
                if (s_.peek(1) == '/') {
                    emit(raw, s_.getc()); emit(raw, s_.getc());
                    return;
                }
                emit(raw, s_.getc());                 // lone '*'
            }
        }
    }
    static void emit(std::string* out, int ch) { if (out && ch >= 0) out->push_back((char)ch); }
    void consume_one_raw() { s_.getc(); }

    void skip_trivia_impl() {
        for (;;) {
            // Fast-scan a run of whitespace already in the buffer.
            const char* b = s_.head(); size_t n = s_.avail(), i = 0;
            while (i < n) {
                char c = b[i];
                if (c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '\f' || c == '\v') ++i;
                else break;
            }
            if (i) s_.skip_buffered(i);
            int c = s_.peek();
            if (c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '\f' || c == '\v') continue; // spanned refill
            if (c == '/' && s_.peek(1) == '*') { skip_comment(nullptr); continue; }
            break;
        }
    }

    // Read an unquoted word/scalar up to a delimiter or the start of a comment.
    std::string read_word() {
        std::string w;
        for (;;) {
            // Fast-scan the buffered run of word characters. Stop at a delimiter
            // or at '/' (which might begin a comment -- resolved on the slow path).
            const char* b = s_.head(); size_t n = s_.avail(), i = 0;
            while (i < n) {
                char c = b[i];
                if (is_delim(c) || c == '/') break;
                ++i;
            }
            if (i) { w.append(b, i); s_.skip_buffered(i); }
            if (i < n) {                              // stopped on a real char
                int c = s_.peek();
                if (c == '/') {                       // comment start, or a literal '/'
                    if (s_.peek(1) == '*') break;     // '/*' -> word ends
                    w.push_back('/'); s_.getc(); continue;
                }
                break;                                // delimiter -> word ends
            }
            if (s_.peek() < 0) break;                 // buffer spanned: refilled or EOF
        }
        return w;
    }
    void expect(char c) {
        skip_trivia_impl();
        if (s_.peek() != (int)(unsigned char)c) fail(std::string("expected '") + c + "'");
        s_.getc();
    }
    // Like expect('}') but records the position of the '}' (the object's last
    // token) into the object before consuming it.
    void expect_close(const ObjectPtr& obj) {
        skip_trivia_impl();
        obj->end_line = s_.line; obj->end_col = s_.col; obj->end_offset = s_.offset;
        if (s_.peek() != '}') fail("expected '}'");
        s_.getc();
    }

    static std::string apply_escapes(const std::string& s) {
        std::string o; o.reserve(s.size());
        for (size_t i = 0; i < s.size(); ++i) {
            if (s[i] == '\\' && i + 1 < s.size()) {
                char n = s[i + 1];
                if (n == 'n') { o.push_back('\n'); ++i; continue; }
                if (n == 'r') { o.push_back('\r'); ++i; continue; }
                if (n == 't') { o.push_back('\t'); ++i; continue; }
                if (n == '\\') { o.push_back('\\'); ++i; continue; }
            }
            o.push_back(s[i]);
        }
        return o;
    }

    [[noreturn]] void fail(const std::string& msg) {
        throw ParseError{ msg, s_.line, s_.col, s_.offset };
    }
    void warn(const std::string& msg) {
        warnings_.push_back(msg + " (line " + std::to_string(s_.line) +
                            ", col " + std::to_string(s_.col) + ")");
    }

    Source& s_;
    bool unescape_;
    std::vector<std::string>& warnings_;
    int depth_ = 0;                 // structural body-brace depth (for resync)
    std::string cur_type_;          // current top-level object's type (for errors)
    size_t obj_line_ = 1, obj_col_ = 1, obj_offset_ = 0;   // its start position
};

// ==================================================================== facade
//
// fhx::Parser is what bindings use. It owns the Source, runs one StreamParser
// step per next() call, and converts the internal ParseError exception into a
// plain result code + ErrorInfo, so NO C++ exception crosses into binding code.

struct Options {
    bool unescape = false;      // decode \n \r \t \\ inside "..." string values
    bool skip_errors = false;   // record a broken top-level object and move on,
                                // instead of stopping at it
};

// A structural error. obj_* locate the top-level object being parsed; line/
// col/offset locate the character where parsing failed.
struct ErrorInfo {
    std::string message;
    std::string object_type;
    size_t obj_line = 0, obj_col = 0, obj_offset = 0;
    size_t line = 0, col = 0, offset = 0;
};

enum class Next {
    Object,     // `out` holds one complete top-level object
    End,        // clean end of input
    Error,      // structural error (only when !skip_errors); `err` is filled
    IoError     // the ByteReader reported failure; the host holds the detail
};

class Parser {
public:
    explicit Parser(Options opt = Options()) : opt_(opt) {}
    Parser(const Parser&) = delete;
    Parser& operator=(const Parser&) = delete;

    // Streaming input. The reader is NOT owned and must outlive the Parser (or
    // be detached with set_reader(nullptr) once input is exhausted).
    void set_reader(ByteReader* r) { src_.reader = r; }

    // One-shot input: transcode the whole text into the working buffer now.
    // The bytes are copied; the caller's buffer may be released on return.
    // Memory use is the full decoded text. For flat memory over a large
    // in-memory input use MemoryReader + set_reader() instead.
    void load_memory(const char* data, size_t len) {
        src_.trans.feed(data, len, /*eof=*/true, src_.buf_, &src_.warnstore);
        src_.input_done = true;
    }

    // Parse the next top-level object.
    //   Next::Object   `out` is set.
    //   Next::End      no more objects.
    //   Next::Error    stop mode only: `err` describes the failure. The input
    //                  position is left where parsing failed; calling next()
    //                  again continues from there without resynchronising.
    //   Next::IoError  the reader failed. Reported once; later calls return
    //                  Next::End (the input is treated as finished).
    // In skip_errors mode a broken object is appended to the skipped-error
    // list, the input is resynchronised to the following top-level object and
    // parsing continues, so Next::Error is never returned.
    //
    // After every call, take_warnings() / take_skipped() hand over whatever
    // accumulated during it.
    Next next(ObjectPtr& out, ErrorInfo& err) {
        StreamParser p(src_, opt_.unescape, warnings_);
        for (;;) {
            p.skip_trivia();                               // whitespace + comments
            if (src_.at_eof()) {
                drain_source_warnings();
                if (take_io_error()) return Next::IoError;
                return Next::End;
            }
            try {
                out = p.parse_top_object();
                drain_source_warnings();
                return Next::Object;
            } catch (const ParseError& e) {
                drain_source_warnings();
                if (take_io_error()) return Next::IoError; // I/O caused the failure
                ErrorInfo info;
                info.message = e.message;
                info.object_type = p.cur_type();
                info.obj_line = p.obj_line(); info.obj_col = p.obj_col();
                info.obj_offset = p.obj_offset();
                info.line = e.line; info.col = e.col; info.offset = e.offset;
                if (opt_.skip_errors) {
                    skipped_.push_back(std::move(info));
                    try { p.resync(); }                    // skip the broken object
                    catch (const ParseError&) { /* hit EOF while resyncing */ }
                    continue;                              // try the next object
                }
                err = std::move(info);
                return Next::Error;
            }
        }
    }

    // Recoverable oddities noticed since the last call (moved out; the internal
    // list is left empty).
    std::vector<std::string> take_warnings() {
        std::vector<std::string> w; w.swap(warnings_); return w;
    }
    // Objects skipped since the last call (skip_errors mode), moved out.
    std::vector<ErrorInfo> take_skipped() {
        std::vector<ErrorInfo> s; s.swap(skipped_); return s;
    }

    const Options& options() const { return opt_; }
    Source& source() { return src_; }      // advanced use / diagnostics

private:
    // An I/O failure is reported exactly once; later calls see plain End.
    bool take_io_error() {
        bool e = src_.io_error; src_.io_error = false; return e;
    }
    void drain_source_warnings() {
        for (std::string& w : src_.warnstore) warnings_.push_back(std::move(w));
        src_.warnstore.clear();
    }

    Options opt_;
    Source src_;
    std::vector<std::string> warnings_;
    std::vector<ErrorInfo> skipped_;
};

} // namespace fhx

#endif // FHX_CORE_HPP
