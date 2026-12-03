# fhx_core.hpp — portable FHX parser core

`fhx_core.hpp` is the parsing half of the original `fhx_parser.cpp`, with every Python dependency removed. It is a header-only C++14 library that turns a stream of bytes from an Emerson DeltaV FHX export into a tree of plain C++ structs, one top-level object at a time.

It includes only `<string>`, `<cstring>`, `<vector>`, `<memory>`, `<cstdint>`, `<cstddef>` and `<utility>`. There is no file I/O, no threading, no OS call and no global state, so the same header compiles for CPython, Node-API and WebAssembly.

Contents:

1. [What was split out, and what changed](#1-what-was-split-out-and-what-changed)
2. [Architecture](#2-architecture)
3. [Public API](#3-public-api)
4. [The parsed tree](#4-the-parsed-tree)
5. [Grammar the parser accepts](#5-grammar-the-parser-accepts)
6. [Errors, warnings and recovery](#6-errors-warnings-and-recovery)
7. [Memory and performance](#7-memory-and-performance)
8. [Writing a binding](#8-writing-a-binding)
9. [Porting to Node-API](#9-porting-to-node-api)
10. [Porting to WebAssembly](#10-porting-to-webassembly)
11. [Limitations to know before porting](#11-limitations-to-know-before-porting)
12. [Building and testing the core alone](#12-building-and-testing-the-core-alone)

---

## 1. What was split out, and what changed

| Original `fhx_parser.cpp` | Now lives in |
|---|---|
| `Kind`, `Value`, `Field`, `BodyItem`, `Object`, `ParseError` | `fhx_core.hpp` |
| `Transcoder` (BOM detection, UTF-16-LE to UTF-8) | `fhx_core.hpp` |
| `Source` (buffering, lookahead, line/col/offset) | `fhx_core.hpp`, minus the Python `file.read()` call |
| `StreamParser` (recursive descent, `resync`) | `fhx_core.hpp`, unchanged |
| The parse / skip / resync loop inside `FhxParser_iternext` | `fhx::Parser::next()` in `fhx_core.hpp` |
| `PyObject* file` and `PyObject_CallMethod(file, "read", …)` | `PyFileReader` in `fhx_parser.cpp` |
| `FhxObject`, `FhxParser`, `object_to_py`, module init | `fhx_parser.cpp` |

The parsing code itself was moved, not rewritten. These are the deliberate differences:

- **Input is an interface.** `Source` held a `PyObject* file` and called `file.read()` directly. It now holds an `fhx::ByteReader*` and calls `reader->read()`. This is the one seam that made the core unportable.
- **The iteration loop moved into the core.** The loop that skipped trivia, parsed one object, caught `ParseError`, and resynchronised in skip mode was written inside the Python `tp_iternext`. It is now `fhx::Parser::next()`, so every binding gets identical stop/skip behaviour and none of them has to catch a C++ exception.
- **I/O failure is a flag, not a Python exception.** `Source::io_error` is set when the reader returns `false`; `Parser::next()` reports it once as `Next::IoError`.
- **Everything is in `namespace fhx`.**
- **Dead code removed.** `NPOS` was never used. `<ctime>` and `<unistd.h>` were included for "expiry / grace date math" and `gethostname`, neither of which appears in the file.
- **Two cosmetic fixes.** The UTF-16 loop condition `i + 1 < n || (i + 1 == n && false)` is now `i + 1 < n` (identical behaviour). `Transcoder::feed` no longer calls `std::string::append(nullptr, 0)` on the final empty read.
- **Renamed:** `Source::file_done` is now `Source::input_done`.

One problem in the original is worth knowing about: the module init referenced `FHX_GRACE_DAYS`, which is not defined anywhere in the file, so the file as supplied would not compile unless the build system defines it. See the bindings document for how that is handled.

---

## 2. Architecture

```
 host bytes ──► ByteReader ──► Transcoder ──► Source ──► StreamParser ──► Object tree
 (file, Buffer,   (host        (BOM detect,   (UTF-8      (recursive        │
  ArrayBuffer)    supplies)    UTF-16 → UTF-8) window,     descent)         ▼
                                               line/col)                 binding walks
                         └──────────── fhx::Parser (facade) ───────────┘   the tree
```

| Layer | Responsibility |
|---|---|
| `ByteReader` | Host-implemented. Hands over raw, undecoded bytes block by block. |
| `Transcoder` | Decides the encoding from the first bytes and emits UTF-8. Carries a split multi-byte sequence or surrogate pair from one block to the next. |
| `Source` | Holds a sliding window of decoded UTF-8, gives the parser `peek`/`getc` plus a fast path over the buffer, and tracks line, column and offset as bytes are consumed. |
| `StreamParser` | Single-pass recursive descent. Builds one `Object` tree per top-level object. Throws `ParseError` on a structural error. |
| `Parser` | The facade bindings use. Owns the `Source`, runs one step per `next()`, turns `ParseError` into a result code, and implements skip-and-resync. |

The parser touches each input byte once. There is no separate pass to find object boundaries.

---

## 3. Public API

### `fhx::ByteReader`

```cpp
struct ByteReader {
    virtual ~ByteReader() = default;
    virtual bool read(size_t hint, const char** data, size_t* len) = 0;
};
```

The contract:

- `hint` is the preferred block size (`FHX_BUFFER_SIZE`, 1 MiB by default). Returning more or fewer bytes is fine.
- Set `*data` and `*len` to a block of bytes. The block must stay valid until the next `read()` call or until the reader is destroyed. The parser copies what it needs before asking again, so the host can reuse one buffer.
- `*len == 0` means end of input. `read()` is not called again after that.
- Return `false` for an I/O error. The host keeps the detail (errno, a pending exception, a JS error); the core only learns that reading stopped.

The call is synchronous. See [section 10](#10-porting-to-webassembly) for what that means in a browser.

### `fhx::MemoryReader`

A ready-made `ByteReader` over a byte range that is already in memory. It hands the range out in `hint`-sized slices, so the working buffer stays about one block. It does not copy or own the range; keep the bytes alive as long as the `Parser`.

### `fhx::Options`

| Field | Default | Effect |
|---|---|---|
| `unescape` | `false` | Decode `\n`, `\r`, `\t` and `\\` inside quoted string values. Other backslash sequences are left alone. |
| `skip_errors` | `false` | On a structural error, record it, skip the broken top-level object and continue, instead of stopping. |

### `fhx::Parser`

```cpp
explicit Parser(Options opt = Options());
void set_reader(ByteReader* r);                    // streaming input, not owned
void load_memory(const char* data, size_t len);    // one-shot input, copied
Next next(ObjectPtr& out, ErrorInfo& err);
std::vector<std::string> take_warnings();
std::vector<ErrorInfo>   take_skipped();
```

Use either `set_reader` or `load_memory`, once, before the first `next()`.

- `set_reader` is for streaming. Memory stays flat.
- `load_memory` transcodes the whole input into the working buffer immediately and copies it, so the caller's buffer can be released straight away. Memory use is the full decoded text. For a large input that is already in memory, `MemoryReader` plus `set_reader` uses less.

`next()` returns:

| `Next` | Meaning |
|---|---|
| `Object` | `out` holds one complete top-level object. |
| `End` | No more objects. |
| `Error` | Stop mode only. `err` is filled in. The input position stays where parsing failed; a further `next()` continues from there without resynchronising, which usually produces more errors. |
| `IoError` | The reader returned `false`. Reported once; later calls return `End`. |

After every `next()`, call `take_warnings()` and `take_skipped()`. Each moves out whatever accumulated during that call and leaves the internal list empty.

A `Parser` is not copyable and is not thread-safe. Separate `Parser` instances are independent and can run on separate threads.

### `fhx::ErrorInfo`

```cpp
struct ErrorInfo {
    std::string message, object_type;
    size_t obj_line, obj_col, obj_offset;   // start of the top-level object
    size_t line, col, offset;               // where parsing failed
};
```

### Lower layers

`Transcoder`, `Source`, `StreamParser` and `ParseError` are public for hosts that need finer control (for example a push-style front end). If a binding drives `StreamParser` directly it must catch `fhx::ParseError` itself.

---

## 4. The parsed tree

```cpp
enum class Kind : unsigned char { String, Scalar, Compound, Bytes, Index };
struct Value    { Kind kind; std::string text; };
struct Field    { std::string name; Value value; };
struct BodyItem { bool is_object; Field field; ObjectPtr child; };
struct Object {
    std::string type;
    std::vector<Field>    attributes;   // header NAME=VALUE pairs, in order
    std::vector<BodyItem> items;        // body fields and children, in order
    size_t line, col, offset;               // first token (the type keyword)
    size_t end_line, end_col, end_offset;   // the closing '}'
};
```

What `Value::text` holds for each kind:

| Kind | Source form | `text` |
|---|---|---|
| `String` | `"…"` | Decoded content. Doubled `""` collapsed to `"`, the storage wrapper removed, escapes applied if `unescape` is on. Outer quotes are not included. |
| `Scalar` | unquoted token | The token as written: `123`, `T`, `-1`, an enum name. Empty for a name that had no value. |
| `Compound` | `{ … }` as a value | Raw text including the braces, with any comments inside kept verbatim. |
| `Bytes` | `( … )` | Raw text including the parentheses. |
| `Index` | `[ … ]` | Raw text including the brackets. |

`Compound`, `Bytes` and `Index` values are not parsed further. The Python binding ignores `kind` and exposes every value as a string; a new binding can use `kind` to do better, for example by converting scalars to numbers.

Document order and duplicates are preserved in both vectors. Grouping children by type, and deciding what happens when two fields share a name, is a binding decision, not something the core does.

**Positions.** `line` and `col` are 1-based, `offset` is 0-based. `col` and `offset` count bytes of the decoded UTF-8 stream, after the BOM is removed and after UTF-16 is transcoded. They are neither code-point counts nor byte offsets into the original file. For an ASCII file the distinction does not matter.

---

## 5. Grammar the parser accepts

```
file      := trivia (object trivia)*
object    := TYPE (NAME '=' value)* '{' body '}'
body      := (field | object)*
field     := NAME '=' value
value     := string | compound | bytes | index | scalar
string    := '"' … '"'
compound  := '{' … '}'      brace-balanced, captured raw
bytes     := '(' … ')'      paren-balanced, captured raw
index     := '[' … ']'      bracket-balanced, captured raw
trivia    := whitespace | '/*' … '*/'
```

Details that are easy to get wrong when re-implementing or testing:

- **Field or child?** Inside a body, a word followed by `=` is a field. A word followed by anything else other than `}` or end of input starts a child object. A word followed directly by `}` is a bare word: it becomes a field with an empty scalar value and a warning.
- **Words** end at whitespace, `=`, `{`, `}`, `(`, `)`, `[`, `]`, `"`, or at `/*`. A lone `/` is part of the word, so `a/b` is one token.
- **Quotes inside a string** are classified with at most four bytes of lookahead:
  - `""` is one literal quote.
  - The exact five bytes `"` CR LF TAB `"` are a DeltaV storage wrapper and are dropped, joining the two halves into one string.
  - Any other `"` closes the string.
- **Balanced values** honour quoted strings, so a `}` or `)` inside a string does not end the value. Compounds also honour comments and nested `()` and `[]`.
- **Comments** are whitespace everywhere except inside a compound value, where they are part of the raw text. An unterminated comment swallows the rest of the input without an error.
- **Encodings.** `FF FE` selects UTF-16-LE, `EF BB BF` selects UTF-8, anything else is treated as UTF-8. The BOM is removed. UTF-16-BE is not detected.

---

## 6. Errors, warnings and recovery

**Structural errors** are things the parser cannot continue past inside the current object:

- `expected object type`
- `expected '{'`, `expected '}'`
- `expected a value`
- `unterminated string`
- `unterminated '{ }' value`, `unterminated '(' value`, `unterminated '[' value`

In stop mode `next()` returns `Next::Error`. In skip mode the error goes to the skipped list and `StreamParser::resync()` runs: it balances braces back to depth zero, honouring strings, comments and bracketed values, or, if the object body had not opened yet, skips to and through the next balanced `{ … }`. This is best effort. A badly damaged object can take the following object with it.

**Warnings** are recoverable oddities. The parser carries on and adds a message with line and column:

- a header attribute or body item with no `=` and no body
- an unexpected character at the start of a body item or in a header
- UTF-16 problems: a lone low surrogate, an unpaired high surrogate, a trailing odd byte

**I/O errors** come from the reader and surface as `Next::IoError`.

---

## 7. Memory and performance

- With a `ByteReader`, the working buffer holds roughly one block of decoded text at a time. Peak memory is about one block plus the tree of the largest single top-level object.
- `FHX_BUFFER_SIZE` sets the block size requested from the reader. Override it with `-DFHX_BUFFER_SIZE=…`. Correctness does not depend on it: the test run for this split used a 3-byte block to force every token across a block boundary and got identical output.
- Token content is appended to its destination string in runs found by scanning the buffer directly, not byte by byte. Line counting uses `memchr`.
- `Value` is stored inline in `Field`, and `Kind` is an enum, so scalar values cost no separate allocation.
- Children use `std::unique_ptr`. The tree for one top-level object is freed when the `ObjectPtr` goes out of scope, so a binding should convert the object and drop it before calling `next()` again.

---

## 8. Writing a binding

Every binding does the same four things:

1. Implement `ByteReader` for the host's byte source, or use `MemoryReader` / `load_memory`.
2. Create a `Parser`, attach the input.
3. Loop on `next()`, and after each call drain `take_warnings()` and `take_skipped()`.
4. Walk each `Object` and build host objects.

To stay compatible with the Python output, follow the same mapping:

| Core | Host object |
|---|---|
| header attribute `NAME=v` | key `"@NAME"`, string value |
| body field `NAME=v` | key `"NAME"`, string value; a later duplicate replaces an earlier one |
| child object of type `T` | appended to an array under key `"T"`; if `"T"` currently holds a non-array (a field of the same name), the array replaces it |
| top-level object | additionally key `"__fhxtype"` holding its type |
| `line/col/offset`, `end_*` | Python exposes these as `.start` and `.end` properties rather than keys |

---

## 9. Porting to Node-API

The core needs nothing special here. Node-API addons are native code, C++ exceptions work, and the synchronous pull model fits `fs.readSync` or plain `fread`.

The binding below uses the C Node-API (`node_api.h`) from a C++ file. It was compiled and run against Node 22 while preparing this document, and produced the same object shape as the Python binding for UTF-8 and UTF-16-LE input in both stop and skip mode.

```cpp
// fhx_napi.cpp
#include <node_api.h>
#include "fhx/fhx_core.hpp"

#define CHECK(call) do { if ((call) != napi_ok) return nullptr; } while (0)

static napi_value js_str(napi_env env, const std::string& s) {
    napi_value v = nullptr;
    napi_create_string_utf8(env, s.data(), s.size(), &v);
    return v;
}

static napi_value to_js(napi_env env, const fhx::Object& o) {
    napi_value obj; CHECK(napi_create_object(env, &obj));
    for (const fhx::Field& a : o.attributes)
        CHECK(napi_set_named_property(env, obj, ("@" + a.name).c_str(),
                                      js_str(env, a.value.text)));
    for (const fhx::BodyItem& it : o.items) {
        if (!it.is_object) {
            CHECK(napi_set_named_property(env, obj, it.field.name.c_str(),
                                          js_str(env, it.field.value.text)));
            continue;
        }
        const char* key = it.child->type.c_str();
        napi_value list; bool is_array = false, has = false;
        CHECK(napi_has_named_property(env, obj, key, &has));
        if (has) { CHECK(napi_get_named_property(env, obj, key, &list));
                   CHECK(napi_is_array(env, list, &is_array)); }
        if (!is_array) { CHECK(napi_create_array(env, &list));
                         CHECK(napi_set_named_property(env, obj, key, list)); }
        napi_value child = to_js(env, *it.child);
        if (!child) return nullptr;
        uint32_t n = 0; CHECK(napi_get_array_length(env, list, &n));
        CHECK(napi_set_element(env, list, n, child));
    }
    return obj;
}

static std::string describe(const fhx::ErrorInfo& e) {
    return e.message + " in " + e.object_type + " at line " +
           std::to_string(e.line) + ", col " + std::to_string(e.col);
}

// parse(buffer, skipErrors = false) -> { objects, warnings, errors }
static napi_value Parse(napi_env env, napi_callback_info info) {
    size_t argc = 2; napi_value argv[2];
    CHECK(napi_get_cb_info(env, info, &argc, argv, nullptr, nullptr));
    void* data = nullptr; size_t len = 0;
    if (argc < 1 || napi_get_buffer_info(env, argv[0], &data, &len) != napi_ok) {
        napi_throw_type_error(env, nullptr, "parse(buffer[, skipErrors]) expects a Buffer");
        return nullptr;
    }
    fhx::Options opt;
    if (argc > 1) napi_get_value_bool(env, argv[1], &opt.skip_errors);

    fhx::MemoryReader reader(static_cast<const char*>(data), len);
    fhx::Parser parser(opt);
    parser.set_reader(&reader);

    napi_value objects, warnings, errors, result;
    CHECK(napi_create_array(env, &objects));
    CHECK(napi_create_array(env, &warnings));
    CHECK(napi_create_array(env, &errors));
    uint32_t no = 0, nw = 0, ne = 0;

    for (;;) {
        fhx::ObjectPtr o; fhx::ErrorInfo err;
        fhx::Next r = parser.next(o, err);
        for (const std::string& w : parser.take_warnings())
            CHECK(napi_set_element(env, warnings, nw++, js_str(env, w)));
        for (const fhx::ErrorInfo& e : parser.take_skipped())
            CHECK(napi_set_element(env, errors, ne++, js_str(env, describe(e))));
        if (r == fhx::Next::End) break;
        if (r == fhx::Next::Error) {
            napi_throw_error(env, "FHX_PARSE", describe(err).c_str());
            return nullptr;
        }
        if (r == fhx::Next::IoError) {
            napi_throw_error(env, "FHX_IO", "read failed");
            return nullptr;
        }
        napi_value js = to_js(env, *o);
        if (!js) return nullptr;
        CHECK(napi_set_named_property(env, js, "__fhxtype", js_str(env, o->type)));
        CHECK(napi_set_element(env, objects, no++, js));
    }
    CHECK(napi_create_object(env, &result));
    CHECK(napi_set_named_property(env, result, "objects", objects));
    CHECK(napi_set_named_property(env, result, "warnings", warnings));
    CHECK(napi_set_named_property(env, result, "errors", errors));
    return result;
}

NAPI_MODULE_INIT() {
    napi_value fn;
    CHECK(napi_create_function(env, "parse", NAPI_AUTO_LENGTH, Parse, nullptr, &fn));
    CHECK(napi_set_named_property(env, exports, "parse", fn));
    return exports;
}
```

Built for the test with:

```sh
g++ -std=c++17 -O2 -shared -fPIC -I/usr/include/node -Iinclude fhx_napi.cpp -o fhx.node
```

A real package would use `node-gyp` or `cmake-js` instead. Things to add for production use, none of which need a change to the core:

- **An iterator instead of one array.** Wrap a heap-allocated `fhx::Parser` plus its reader in a JS object with `napi_wrap`, expose `next()`, and return `{ value, done }`. This keeps memory flat on the JS side too.
- **A file reader.** A `ByteReader` over `fopen`/`fread` with a 1 MiB buffer avoids loading the file into a `Buffer` first. On Windows use `_wfopen` so non-ASCII paths work.
- **Handle scopes.** When building many objects in one native call, open a `napi_handle_scope` per top-level object so handles do not accumulate.
- **Off the main thread.** `Parser::next()` uses no JS. It can run inside `napi_create_async_work`; only the tree walk has to happen back on the JS thread.
- **Invalid UTF-8.** See [section 11](#11-limitations-to-know-before-porting).

---

## 10. Porting to WebAssembly

No Emscripten toolchain was available while preparing this split, so nothing in this section has been compiled. The points below follow from the code; the sketch at the end is a starting point, not a tested binding.

**Exceptions must be enabled.** `StreamParser` reports structural errors by throwing `ParseError`, which `Parser::next()` catches. Emscripten disables C++ exception catching by default, in which case the first malformed object aborts the module. Build with `-fwasm-exceptions` (native WASM exceptions) or `-fexceptions` (JS-based, larger and slower). No exception leaves `Parser::next()`, so the JS side needs no special handling.

**The stack is small.** Nested objects are parsed by mutual recursion between `parse_body` and `parse_child`, with no depth limit. Real FHX nesting is shallow, but the default Emscripten stack is far smaller than a native thread's, and corrupt input can nest arbitrarily. Raise it with `-sSTACK_SIZE=…`, and consider adding a depth counter that calls `fail()` past a limit.

**Memory.** Use `-sALLOW_MEMORY_GROWTH=1`. On wasm32 `size_t` is 32 bits, so `offset` wraps past 4 GiB of decoded text.

**Reading is synchronous.** `ByteReader::read` must return bytes before it returns. That shapes the three workable designs:

| Design | How | Fits |
|---|---|---|
| Whole file in the WASM heap | Copy the `ArrayBuffer` into `malloc`'d memory, point a `MemoryReader` at it | Simplest. Costs the file size in WASM memory. |
| Synchronous reads in a Worker | A `ByteReader` that calls out to JS, which uses `FileReaderSync` in a browser Worker or `fs.readSync` in Node | Flat memory for very large files. Not available on the browser main thread. |
| Push front end | Drive `Transcoder`/`Source` directly from stream chunks | Needs new code: the parser cannot currently pause mid-object and resume when more bytes arrive. Buffering whole chunks until a complete top-level object is available is the practical route. |

**Crossing the boundary.** Creating JS objects node by node through embind works but pays a call across the boundary for every field. For large files it is usually faster to serialise each top-level object to one string in C++, hand over a pointer and length, and let JS call `JSON.parse`. A sketch of that shape, with the serialiser left to write:

```cpp
// fhx_wasm.cpp -- NOT compiled or tested; outline only.
#include <emscripten/emscripten.h>
#include <string>
#include "fhx/fhx_core.hpp"

namespace {
struct Session {
    fhx::MemoryReader reader;
    fhx::Parser parser;
    std::string out;                 // last result, owned here
    Session(const char* p, size_t n, fhx::Options o) : reader(p, n), parser(o) {
        parser.set_reader(&reader);
    }
};
// Walk the tree and append JSON for one object, using the same mapping as the
// Python binding ("@NAME", "NAME", arrays of children). Strings need JSON
// escaping. To be written.
void to_json(const fhx::Object& o, std::string& out);
}

extern "C" {

// `data` must stay allocated until fhx_close().
EMSCRIPTEN_KEEPALIVE Session* fhx_open(const char* data, size_t len, int skip_errors) {
    fhx::Options o; o.skip_errors = skip_errors != 0;
    return new Session(data, len, o);
}

// Returns 1 = object (JSON in fhx_result), 0 = end, -1 = parse error
// (message in fhx_result), -2 = I/O error.
EMSCRIPTEN_KEEPALIVE int fhx_next(Session* s) {
    fhx::ObjectPtr obj; fhx::ErrorInfo err;
    s->out.clear();
    switch (s->parser.next(obj, err)) {
        case fhx::Next::Object:  to_json(*obj, s->out); return 1;
        case fhx::Next::End:     return 0;
        case fhx::Next::Error:   s->out = err.message; return -1;
        default:                 return -2;
    }
}
EMSCRIPTEN_KEEPALIVE const char* fhx_result(Session* s)     { return s->out.data(); }
EMSCRIPTEN_KEEPALIVE size_t      fhx_result_len(Session* s) { return s->out.size(); }
EMSCRIPTEN_KEEPALIVE void        fhx_close(Session* s)      { delete s; }

}
```

Warnings and skipped errors would be exposed the same way, by draining `take_warnings()` and `take_skipped()` after each `fhx_next`.

---

## 11. Limitations to know before porting

These are properties of the parser as it was written. None was introduced by the split, and none was changed.

- **UTF-8 input is not validated.** UTF-16 input is decoded and re-encoded, so it always yields well-formed UTF-8. UTF-8 input is passed through as is; only a sequence cut off at a block boundary is held back. A corrupt file can therefore put malformed UTF-8 into `Value::text`. CPython raises `UnicodeDecodeError` when that reaches a string; `napi_create_string_utf8` and `TextDecoder` substitute U+FFFD. Decide what the port should do.
- **Positions are UTF-8 byte counts**, as described in section 4. JavaScript string indices are UTF-16 code units, so `col` and `offset` cannot be used to index a JS string when the text contains non-ASCII characters.
- **Recursion depth is unbounded** (see section 10).
- **No UTF-16-BE, no BOM-less UTF-16.** A UTF-16 file without the `FF FE` mark is read as UTF-8 and will fail.
- **A high surrogate at the very end of UTF-16 input** is dropped without a warning.
- **`Compound`, `Bytes` and `Index` values are opaque strings.**
- **Stop mode leaves the input mid-object.** After `Next::Error`, calling `next()` again does not skip to the next object.
- **`resync` is best effort** on badly damaged input.

---

## 12. Building and testing the core alone

The core compiles with no Python headers on the include path:

```cpp
// core_test.cpp
#include "fhx/fhx_core.hpp"
#include <cstdio>
#include <cstring>

int main() {
    const char* text = "MODULE TAG=\"M1\" { X=1 FB NAME=\"A\" { } }\nOK { }";
    fhx::MemoryReader reader(text, std::strlen(text));
    fhx::Parser parser;
    parser.set_reader(&reader);

    fhx::ObjectPtr obj; fhx::ErrorInfo err;
    while (parser.next(obj, err) == fhx::Next::Object)
        std::printf("%s at line %zu, %zu body items\n",
                    obj->type.c_str(), obj->line, obj->items.size());
}
```

```sh
g++ -std=c++14 -Wall -Wextra -pedantic -Iinclude core_test.cpp -o core_test && ./core_test
```

The repository keeps a test of this kind in `tests/core/core_test.cpp`. CMake builds it with `-DFHX_BUILD_TESTS=ON` and CTest runs it twice, once with the default block size and once with `FHX_BUFFER_SIZE=3`.

A test of this kind was built with `-std=c++14 -Wall -Wextra -pedantic -DFHX_BUFFER_SIZE=4` and ran clean, including a skipped broken object.

Because the header is header-only, there is nothing to link. If it is included from several translation units in one binary, define `FHX_BUFFER_SIZE` identically for all of them.
