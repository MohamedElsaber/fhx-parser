// fhx_parser.cpp -- CPython bindings for the FHX parser.
//
// All parsing lives in fhx_core.hpp (portable, no Python). This file only:
//   * adapts a Python binary file object to fhx::ByteReader   (PyFileReader)
//   * converts an fhx::Object tree to FhxObject dicts         (object_to_py)
//   * exposes the iterator, the exception and the module      (FhxParser, ...)
//
// See docs/FHX_PYTHON_BINDINGS.md.
#define PY_SSIZE_T_CLEAN     // make Python APIs use Py_ssize_t (not int) for sizes

// abi3: restrict this translation unit to CPython's limited API, 3.10 floor.
// The build system (CMake USE_SABI / setup tooling) may define it first; the
// guard keeps a plain `g++ -I$PYINC -Iinclude fhx_parser.cpp` build working too.
#ifndef Py_LIMITED_API
#define Py_LIMITED_API 0x030A0000    /* CPython 3.10+ stable ABI */
#endif
#include <Python.h>

#include <string>
#include <vector>
#include <cstddef>
#include <new>               // std::nothrow

#include "fhx/fhx_core.hpp"

// ============================================================ Python bindings
//
// LIMITED API / abi3 NOTE
// -----------------------
// Everything below is written against CPython's *limited* API (Py_LIMITED_API
// = 0x030A0000, i.e. 3.10+), so one built wheel -- tagged cp310-abi3 -- runs on
// every CPython >= 3.10 on that OS. The structural consequences:
//
//   * No static PyTypeObject, no direct slot assignment: PyTypeObject is an
//     OPAQUE struct in the limited API. Both types are created at module init
//     as HEAP types from a PyType_Spec (FhxObject via PyType_FromSpecWithBases
//     with dict as its base).
//   * PyDictObject's layout is also opaque, so the FhxObject instance struct
//     cannot embed it. Instead the extra C fields live in an FhxObjectExtra
//     block appended AFTER the base dict struct: its offset is computed at
//     init from dict.__basicsize__ (rounded up for alignment), the spec's
//     basicsize is patched at runtime, and fields are reached via EXTRA(obj).
//   * Weak-reference support can't use tp_weaklistoffset directly; instead a
//     member named "__weaklistoffset__" (recognized by PyType_FromSpec since
//     3.9) publishes the offset. PyMemberDef itself only joined the limited
//     API in 3.12, but its LAYOUT is part of the stable ABI, so a
//     byte-compatible local struct (FhxMemberDef) is used and handed to the
//     (void*) Py_tp_members slot.
//   * dict's inherited behaviors (traverse / clear / dealloc) are resolved at
//     init with PyType_GetSlot(&PyDict_Type, ...). PyType_GetSlot accepts
//     STATIC types only since 3.10 -- one of the two reasons 3.10 is the floor
//     (the other: PyUnicode_AsUTF8AndSize entered the limited API in 3.10).
//   * Heap-type hygiene: every instance owns a strong reference to its type,
//     so tp_dealloc ends with Py_DECREF(Py_TYPE(self)) and tp_traverse visits
//     the type. (subtype_dealloc/subtype_traverse skip their own type
//     decref/visit when the deferred-to base is a heap type, so Python-level
//     subclasses of FhxObject stay balanced.)
//   * PyList_SET_ITEM (a non-limited macro) is replaced by PyList_SetItem,
//     which also steals the item reference (even on failure).
//
// Python-facing model (designed for speed + ergonomics):
//   * FhxObject is a dict SUBCLASS. Header attributes land under "@NAME" keys,
//     body fields under plain "NAME" keys, and children are grouped into
//     per-type lists under their "TYPE" key -- so the whole tree serializes
//     with json.dumps() and walks like plain data.
//   * Top-level objects additionally carry "__fhxtype" (their type keyword).
//   * Non-dict INSTANCE attributes (never serialized): .fhxtype, .parent (a
//     weak reference -- no cycles, subtrees free by refcount alone), .start
//     and .end (1-based line, col, absolute offset) on every object.
//   * The parser object is a plain iterator; its .warnings / .errors lists
//     surface recoverable oddities without interrupting iteration.

static PyObject* FhxParseError_Type = nullptr;

// Interned dict key for the synthetic top-level entry. Interning once at init
// makes the per-object PyDict_SetItem call a hash-cache hit.
static PyObject* KEY_fhxtype  = nullptr;   // "__fhxtype"

// The two heap types, created in PyInit_fhx_parser. Held as PyObject* because that is
// what PyType_FromSpec* returns; cast to PyTypeObject* where an API needs it.
static PyObject* FhxObject_Type = nullptr;
static PyObject* FhxParser_Type = nullptr;

// dict's own GC / lifecycle behavior, resolved once at init via PyType_GetSlot
// (accepts static types since 3.10). Our FhxObject hooks chain to these.
static traverseproc dict_tp_traverse = nullptr;
static inquiry      dict_tp_clear    = nullptr;
static destructor   dict_tp_dealloc  = nullptr;

// ---- PyFileReader : Python binary file -> fhx::ByteReader ---------------------
//
// The only place the core's input meets Python. read() calls file.read(hint)
// and hands the core a view into the returned bytes object, which is kept
// alive in `block` until the next read() (the ByteReader contract). On failure
// the Python exception is left pending and false is returned; the core then
// reports Next::IoError and FhxParser_iternext propagates the exception.
struct PyFileReader final : fhx::ByteReader {
    PyObject* file = nullptr;    // owned; a binary file-like object
    PyObject* block = nullptr;   // owned; the bytes object of the current block

    ~PyFileReader() override { Py_XDECREF(block); Py_XDECREF(file); }

    bool read(size_t hint, const char** data, size_t* len) override {
        Py_CLEAR(block);
        if (!file) { *data = nullptr; *len = 0; return true; }   // cleared by GC: EOF
        PyObject* res = PyObject_CallMethod(file, "read", "n", (Py_ssize_t)hint);
        if (!res) return false;                         // Python error pending
        if (!PyBytes_Check(res)) {
            Py_DECREF(res);
            PyErr_SetString(PyExc_TypeError,
                            "file.read() did not return bytes (open in 'rb' mode)");
            return false;
        }
        char* d = nullptr; Py_ssize_t n = 0;
        if (PyBytes_AsStringAndSize(res, &d, &n) != 0) { Py_DECREF(res); return false; }
        block = res;                                    // keep the view alive
        *data = d; *len = (size_t)n;
        return true;
    }
};

// ---- FhxObject : dict subclass ---------------------------------------------
//
// Extra C-level state appended after the (opaque) dict base struct. The
// weakref parent link is the key design point: children never own their
// parent, so an FHX tree has NO reference cycles and frees promptly by
// refcounting alone (the GC hooks below exist for completeness and for
// Python-level subclasses that create their own cycles).
struct FhxObjectExtra {
    PyObject* fhxtype;      // str, the object's TYPE keyword
    PyObject* parent_wr;    // weakref to parent FhxObject, or null for top-level
    PyObject* weakreflist;  // weakref list head (instances are weakref-able)
    size_t s_line, s_col, s_off;   // first token ('TYPE' keyword)
    size_t e_line, e_col, e_off;   // last token (closing '}')
};

// Byte offset of FhxObjectExtra inside an instance == dict.__basicsize__
// rounded up to FhxObjectExtra's alignment. Computed in PyInit_fhx_parser.
static Py_ssize_t fhx_extra_offset = 0;

static inline FhxObjectExtra* EXTRA(PyObject* o) {
    return reinterpret_cast<FhxObjectExtra*>(reinterpret_cast<char*>(o) + fhx_extra_offset);
}

// ---- FhxObject getters (exposed as read-only properties) ----
static PyObject* FhxObject_get_fhxtype(PyObject* self, void*) {
    PyObject* t = EXTRA(self)->fhxtype;
    if (!t) t = Py_None;
    Py_INCREF(t);
    return t;
}
static PyObject* FhxObject_get_parent(PyObject* self, void*) {
    FhxObjectExtra* x = EXTRA(self);
    if (!x->parent_wr) Py_RETURN_NONE;
    // Calling a weakref returns the referent, or None once it died (NEW ref).
    // (Avoids PyWeakref_GetObject, whose borrowed-ref API is deprecated.)
    return PyObject_CallNoArgs(x->parent_wr);
}
static PyObject* FhxObject_get_start(PyObject* self, void*) {
    FhxObjectExtra* x = EXTRA(self);
    return Py_BuildValue("(nnn)", (Py_ssize_t)x->s_line, (Py_ssize_t)x->s_col,
                                  (Py_ssize_t)x->s_off);
}
static PyObject* FhxObject_get_end(PyObject* self, void*) {
    FhxObjectExtra* x = EXTRA(self);
    return Py_BuildValue("(nnn)", (Py_ssize_t)x->e_line, (Py_ssize_t)x->e_col,
                                  (Py_ssize_t)x->e_off);
}

static PyGetSetDef FhxObject_getset[] = {
    { "fhxtype", FhxObject_get_fhxtype, nullptr,
      PyDoc_STR("The object's FHX type keyword (str)."), nullptr },
    { "parent",  FhxObject_get_parent, nullptr,
      PyDoc_STR("The enclosing FhxObject, or None. Held weakly: once the root\n"
                "is released the link reads None (no reference cycles)."), nullptr },
    { "start",   FhxObject_get_start, nullptr,
      PyDoc_STR("(line, col, offset) of the object's first token, 1-based\n"
                "line/col, absolute character offset."), nullptr },
    { "end",     FhxObject_get_end, nullptr,
      PyDoc_STR("(line, col, offset) of the object's closing '}'."), nullptr },
    { nullptr, nullptr, nullptr, nullptr, nullptr }
};

// PyMemberDef only became part of the limited API in 3.12, but its layout is
// frozen in the stable ABI. This byte-compatible struct is passed through the
// (void*) Py_tp_members slot; only the special "__weaklistoffset__" entry is
// used (values: 19 == T_PYSSIZET, 1 == READONLY -- required for that member).
struct FhxMemberDef {
    const char* name;
    int type;
    Py_ssize_t offset;
    int flags;
    const char* doc;
};
static FhxMemberDef FhxObject_members[] = {
    { "__weaklistoffset__", /*T_PYSSIZET*/ 19, 0 /*patched at init*/,
      /*READONLY*/ 1, nullptr },
    { nullptr, 0, 0, 0, nullptr }
};

// ---- FhxObject GC / lifecycle (chaining to dict's behavior) ----
static int FhxObject_traverse(PyObject* self, visitproc visit, void* arg) {
    Py_VISIT(Py_TYPE(self));            // heap-type rule: instances ref their type
    FhxObjectExtra* x = EXTRA(self);
    Py_VISIT(x->fhxtype);
    Py_VISIT(x->parent_wr);
    return dict_tp_traverse(self, visit, arg);
}
static int FhxObject_clear(PyObject* self) {
    FhxObjectExtra* x = EXTRA(self);
    Py_CLEAR(x->fhxtype);
    Py_CLEAR(x->parent_wr);
    return dict_tp_clear(self);
}
static void FhxObject_dealloc(PyObject* self) {
    PyTypeObject* tp = Py_TYPE(self);
    PyObject_GC_UnTrack(self);
    FhxObjectExtra* x = EXTRA(self);
    if (x->weakreflist) PyObject_ClearWeakRefs(self);
    Py_CLEAR(x->fhxtype);
    Py_CLEAR(x->parent_wr);
    dict_tp_dealloc(self);   // clears dict contents, frees via OUR tp_free
    Py_DECREF(tp);           // the instance held a strong ref to its heap type
}

static const char FhxObject_doc_str[] =
    "A parsed FHX object: a dict subclass.\n\n"
    "Keys: '@NAME' header attributes, 'NAME' body fields, and one 'TYPE' key\n"
    "per child object type holding a list of child FhxObjects. Top-level\n"
    "objects also carry '__fhxtype'. /* */ comments are ignored.\n"
    "Instance attributes (not dict entries, never\n"
    "serialized): .fhxtype, .parent (weak), .start, .end.";

static PyType_Slot FhxObject_slots[] = {
    { Py_tp_doc,      (void*)FhxObject_doc_str },
    { Py_tp_getset,   (void*)FhxObject_getset },
    { Py_tp_members,  (void*)FhxObject_members },
    { Py_tp_traverse, (void*)FhxObject_traverse },
    { Py_tp_clear,    (void*)FhxObject_clear },
    { Py_tp_dealloc,  (void*)FhxObject_dealloc },
    { 0, nullptr }
};
static PyType_Spec FhxObject_spec = {
    "fhx_parser.FhxObject",
    0,          // basicsize: patched at init (dict.__basicsize__ + extra block)
    0,          // itemsize
    Py_TPFLAGS_DEFAULT | Py_TPFLAGS_BASETYPE | Py_TPFLAGS_HAVE_GC |
        Py_TPFLAGS_IMMUTABLETYPE,
    FhxObject_slots
};

// ------------------------------------------------- C++ tree -> Python objects

static inline PyObject* pystr(const std::string& s) {
    return PyUnicode_FromStringAndSize(s.data(), (Py_ssize_t)s.size());
}

// Set the non-dict instance attributes on a fresh FhxObject. On failure the
// dict reference is CONSUMED (decref'd) so callers can just return null.
static bool set_object_attrs(PyObject* dict, const fhx::Object* o, PyObject* parent) {
    FhxObjectExtra* x = EXTRA(dict);
    x->fhxtype = pystr(o->type);
    if (!x->fhxtype) { Py_DECREF(dict); return false; }
    if (parent) {
        x->parent_wr = PyWeakref_NewRef(parent, nullptr);
        if (!x->parent_wr) { Py_DECREF(dict); return false; }
    }
    x->s_line = o->line;     x->s_col = o->col;     x->s_off = o->offset;
    x->e_line = o->end_line; x->e_col = o->end_col; x->e_off = o->end_offset;
    return true;
}

// dict[name] = value(str). Plain last-wins on duplicate names.
static bool set_field(PyObject* dict, const char* name, const std::string& text) {
    PyObject* v = pystr(text);
    if (!v) return false;
    int rc = PyDict_SetItemString(dict, name, v);
    Py_DECREF(v);
    return rc == 0;
}

// Append `child` to the per-type list dict[type], creating the list on first
// use. CONSUMES the child reference (the list becomes the owner).
static bool add_child(PyObject* dict, const std::string& type, PyObject* child) {
    PyObject* list = PyDict_GetItemString(dict, type.c_str());   // borrowed
    if (list && PyList_Check(list)) {
        Py_INCREF(list);
    } else {                       // first child of this type (or clobber a field)
        list = PyList_New(0);
        if (!list) { Py_DECREF(child); return false; }
        if (PyDict_SetItemString(dict, type.c_str(), list) != 0) {
            Py_DECREF(list); Py_DECREF(child); return false;
        }
    }
    int rc = PyList_Append(list, child);
    Py_DECREF(list);
    Py_DECREF(child);
    return rc == 0;
}

// Recursively convert one Object node.
static PyObject* object_to_py_inner(const fhx::Object* o, PyObject* parent) {
    PyObject* dict = PyObject_CallNoArgs(FhxObject_Type);
    if (!dict) return nullptr;
    if (!set_object_attrs(dict, o, parent)) return nullptr;  // consumed dict

    // Header attributes -> "@NAME" keys.
    std::string key;
    for (const fhx::Field& a : o->attributes) {
        key.clear(); key.push_back('@'); key += a.name;
        if (!set_field(dict, key.c_str(), a.value.text)) { Py_DECREF(dict); return nullptr; }
    }

    // Body: fields -> "NAME" keys, children -> grouped per-type lists.
    for (const fhx::BodyItem& it : o->items) {
        if (!it.is_object) {
            const fhx::Field& f = it.field;
            if (!set_field(dict, f.name.c_str(), f.value.text)) { Py_DECREF(dict); return nullptr; }
        } else {
            PyObject* child = object_to_py_inner(it.child.get(), dict);
            if (!child) { Py_DECREF(dict); return nullptr; }
            if (!add_child(dict, it.child->type, child)) { Py_DECREF(dict); return nullptr; }
        }
    }
    return dict;
}

// Convert a complete top-level Object tree into its Python FhxObject, adding
// the synthetic "__fhxtype" key.
static PyObject* object_to_py(const fhx::ObjectPtr& o) {
    PyObject* dict = object_to_py_inner(o.get(), nullptr);
    if (!dict) return nullptr;

    // "__fhxtype"
    PyObject* t = pystr(o->type);
    if (!t || PyDict_SetItem(dict, KEY_fhxtype, t) != 0) {
        Py_XDECREF(t); Py_DECREF(dict); return nullptr;
    }
    Py_DECREF(t);
    return dict;
}

// ---- FhxParser : the iterator ------------------------------------------------

typedef struct {
    PyObject_HEAD
    fhx::Parser* core;      // owned (heap); the portable parser
    PyFileReader* reader;   // owned (heap); null for parse_string()
    PyObject* warnings;     // list[str]
    PyObject* errors;       // list[tuple] (skip_errors mode)
} PyFhxParser;

// Best-effort: move the core's accumulated warning strings into
// parser.warnings. Never leaves a NEW exception set (warnings must not break
// iteration).
static void flush_warnings(PyFhxParser* self) {
    std::vector<std::string> warns = self->core->take_warnings();
    if (warns.empty() || !self->warnings) return;
    for (const std::string& w : warns) {
        PyObject* s = pystr(w);
        if (!s) { PyErr_Clear(); continue; }
        if (PyList_Append(self->warnings, s) != 0) PyErr_Clear();
        Py_DECREF(s);
    }
}

// (message, object_type, obj_line, obj_col, obj_offset,
//  fail_line, fail_col, fail_offset) -- the FhxParseError args tuple, also
// what parser.errors records in skip_errors mode.
static PyObject* build_error_args(const fhx::ErrorInfo& e) {
    return Py_BuildValue("(ssnnnnnn)",
                         e.message.c_str(), e.object_type.c_str(),
                         (Py_ssize_t)e.obj_line, (Py_ssize_t)e.obj_col,
                         (Py_ssize_t)e.obj_offset,
                         (Py_ssize_t)e.line, (Py_ssize_t)e.col, (Py_ssize_t)e.offset);
}

// Move the objects the core skipped during the last next() into parser.errors.
// Returns false with an exception set if a record could not be stored.
static bool flush_skipped(PyFhxParser* self) {
    std::vector<fhx::ErrorInfo> skipped = self->core->take_skipped();
    if (skipped.empty() || !self->errors) return true;
    for (const fhx::ErrorInfo& e : skipped) {
        PyObject* args = build_error_args(e);
        if (!args) return false;
        int rc = PyList_Append(self->errors, args);
        Py_DECREF(args);
        if (rc != 0) return false;
    }
    return true;
}

static PyObject* FhxParser_iternext(PyObject* selfp) {
    PyFhxParser* self = (PyFhxParser*)selfp;
    if (!self->core) return nullptr;                      // -> StopIteration

    fhx::ObjectPtr o;
    fhx::ErrorInfo err;
    fhx::Next r = self->core->next(o, err);

    if (r == fhx::Next::IoError) {
        // file.read() raised (or returned a non-bytes object): that exception
        // is already pending. Park it while the warnings are moved across so
        // the bookkeeping can neither see nor clobber it.
        PyObject *et, *ev, *tb;
        PyErr_Fetch(&et, &ev, &tb);
        flush_warnings(self);
        if (!flush_skipped(self)) PyErr_Clear();
        if (et) PyErr_Restore(et, ev, tb);
        else PyErr_SetString(PyExc_OSError, "fhx_parser: reading input failed");
        return nullptr;
    }

    flush_warnings(self);
    if (!flush_skipped(self)) return nullptr;

    switch (r) {
        case fhx::Next::Object:
            return object_to_py(o);
        case fhx::Next::Error: {
            PyObject* args = build_error_args(err);
            if (!args) return nullptr;
            PyErr_SetObject(FhxParseError_Type, args);
            Py_DECREF(args);
            return nullptr;
        }
        default:                                          // fhx::Next::End
            return nullptr;                               // -> StopIteration
    }
}

static PyObject* FhxParser_iter(PyObject* self) {
    Py_INCREF(self);
    return self;
}

static PyObject* FhxParser_get_warnings(PyObject* selfp, void*) {
    PyFhxParser* self = (PyFhxParser*)selfp;
    Py_INCREF(self->warnings);
    return self->warnings;
}
static PyObject* FhxParser_get_errors(PyObject* selfp, void*) {
    PyFhxParser* self = (PyFhxParser*)selfp;
    Py_INCREF(self->errors);
    return self->errors;
}

static PyGetSetDef FhxParser_getset[] = {
    { "warnings", FhxParser_get_warnings, nullptr,
      PyDoc_STR("list[str]: recoverable oddities noticed so far (grows as you\n"
                "iterate)."), nullptr },
    { "errors", FhxParser_get_errors, nullptr,
      PyDoc_STR("list[tuple]: in skip_errors mode, one FhxParseError-style args\n"
                "tuple per skipped object. Empty in the default stop mode."), nullptr },
    { nullptr, nullptr, nullptr, nullptr, nullptr }
};

// GC support: the parser's Python-visible lists could be woven into a cycle by
// user code (e.g. parser.warnings.append(parser)); making the parser
// traversable lets the collector see through it.
static int FhxParser_traverse(PyObject* selfp, visitproc visit, void* arg) {
    PyFhxParser* self = (PyFhxParser*)selfp;
    Py_VISIT(Py_TYPE(selfp));                 // heap-type rule
    if (self->reader) Py_VISIT(self->reader->file);
    Py_VISIT(self->warnings);
    Py_VISIT(self->errors);
    return 0;
}
static int FhxParser_clear(PyObject* selfp) {
    PyFhxParser* self = (PyFhxParser*)selfp;
    if (self->reader) { Py_CLEAR(self->reader->file); Py_CLEAR(self->reader->block); }
    Py_CLEAR(self->warnings);
    Py_CLEAR(self->errors);
    return 0;
}
static void FhxParser_dealloc(PyObject* selfp) {
    PyFhxParser* self = (PyFhxParser*)selfp;
    PyTypeObject* tp = Py_TYPE(selfp);
    PyObject_GC_UnTrack(selfp);
    FhxParser_clear(selfp);
    // The core holds a non-owning pointer to the reader: drop the core first.
    if (self->core)   { delete self->core;   self->core = nullptr; }
    if (self->reader) { delete self->reader; self->reader = nullptr; }
    freefunc free_fn = (freefunc)PyType_GetSlot(tp, Py_tp_free);
    free_fn(selfp);
    Py_DECREF(tp);           // pairs with the alloc-time incref of the heap type
}

static const char FhxParser_doc_str[] =
    "Streaming FHX parser/iterator. Create with fhx_parser.parse_file() or\n"
    "fhx_parser.parse_string(); iterating yields one top-level FhxObject at a time.\n"
    "Not instantiable directly.";

static PyType_Slot FhxParser_slots[] = {
    { Py_tp_doc,      (void*)FhxParser_doc_str },
    { Py_tp_getset,   (void*)FhxParser_getset },
    { Py_tp_iter,     (void*)FhxParser_iter },
    { Py_tp_iternext, (void*)FhxParser_iternext },
    { Py_tp_traverse, (void*)FhxParser_traverse },
    { Py_tp_clear,    (void*)FhxParser_clear },
    { Py_tp_dealloc,  (void*)FhxParser_dealloc },
    { 0, nullptr }
};
static PyType_Spec FhxParser_spec = {
    "fhx_parser.FhxParser",
    (int)sizeof(PyFhxParser),
    0,
    Py_TPFLAGS_DEFAULT | Py_TPFLAGS_HAVE_GC | Py_TPFLAGS_DISALLOW_INSTANTIATION |
        Py_TPFLAGS_IMMUTABLETYPE,
    FhxParser_slots
};

// Allocate + zero a parser instance. PyType_GenericAlloc zeroes the struct and
// takes the strong reference to the heap type that dealloc releases.
static PyFhxParser* new_parser(bool unescape, bool skip_errors) {
    PyFhxParser* p = (PyFhxParser*)PyType_GenericAlloc((PyTypeObject*)FhxParser_Type, 0);
    if (!p) return nullptr;
    fhx::Options opt;
    opt.unescape = unescape;
    opt.skip_errors = skip_errors;
    p->core = new (std::nothrow) fhx::Parser(opt);
    if (!p->core) { Py_DECREF(p); PyErr_NoMemory(); return nullptr; }
    p->warnings = PyList_New(0);
    if (!p->warnings) { Py_DECREF(p); return nullptr; }
    p->errors = PyList_New(0);
    if (!p->errors) { Py_DECREF(p); return nullptr; }
    return p;
}

static PyObject* fhx_parse_file(PyObject*, PyObject* args, PyObject* kwargs) {
    static const char* kwlist[] = { "path", "unescape", "skip_errors", nullptr };
    PyObject* path = nullptr;
    int unescape = 0, skip_errors = 0;
    if (!PyArg_ParseTupleAndKeywords(args, kwargs, "O|pp", (char**)kwlist,
                                     &path, &unescape, &skip_errors))
        return nullptr;

    // Open through Python's own open() so str/bytes/PathLike paths, and any
    // io-layer niceties, behave exactly as users expect. Binary mode: the
    // core's Transcoder owns decoding (BOM auto-detection).
    PyObject* builtins = PyImport_ImportModule("builtins");
    if (!builtins) return nullptr;
    PyObject* file = PyObject_CallMethod(builtins, "open", "Os", path, "rb");
    Py_DECREF(builtins);
    if (!file) return nullptr;

    PyFhxParser* p = new_parser(unescape != 0, skip_errors != 0);
    PyFileReader* reader = p ? new (std::nothrow) PyFileReader() : nullptr;
    if (!p || !reader) {
        if (p) { Py_DECREF(p); PyErr_NoMemory(); }
        // Close while preserving the exception that brought us here.
        PyObject *et, *ev, *tb;
        PyErr_Fetch(&et, &ev, &tb);
        PyObject* r = PyObject_CallMethod(file, "close", nullptr);
        if (!r) PyErr_Clear(); else Py_DECREF(r);
        PyErr_Restore(et, ev, tb);
        Py_DECREF(file);
        return nullptr;
    }
    reader->file = file;                     // reader owns this reference now
    p->reader = reader;                      // parser owns the reader
    p->core->set_reader(reader);
    return (PyObject*)p;
}

static PyObject* fhx_parse_string(PyObject*, PyObject* args, PyObject* kwargs) {
    static const char* kwlist[] = { "text", "unescape", "skip_errors", nullptr };
    PyObject* text = nullptr;
    int unescape = 0, skip_errors = 0;
    if (!PyArg_ParseTupleAndKeywords(args, kwargs, "O|pp", (char**)kwlist,
                                     &text, &unescape, &skip_errors))
        return nullptr;

    const char* data = nullptr;
    Py_ssize_t len = 0;
    if (PyUnicode_Check(text)) {
        data = PyUnicode_AsUTF8AndSize(text, &len);   // limited API since 3.10
        if (!data) return nullptr;
    } else if (PyBytes_Check(text)) {
        char* raw = nullptr;
        if (PyBytes_AsStringAndSize(text, &raw, &len) != 0) return nullptr;
        data = raw;
    } else {
        PyErr_SetString(PyExc_TypeError, "parse_string() expects str or bytes");
        return nullptr;
    }

    PyFhxParser* p = new_parser(unescape != 0, skip_errors != 0);
    if (!p) return nullptr;
    // One transcoder pass over the whole text: for bytes this performs BOM
    // detection / UTF-16 decoding exactly like the file path; str input is
    // already clean UTF-8 (a stray leading UTF-8 BOM is stripped too). The
    // core copies the bytes, so `text` need not outlive this call.
    p->core->load_memory(data, (size_t)len);
    return (PyObject*)p;
}

static PyMethodDef module_methods[] = {
    { "parse_file", (PyCFunction)fhx_parse_file, METH_VARARGS | METH_KEYWORDS,
      PyDoc_STR("parse_file(path, unescape=False, skip_errors=False) -> FhxParser\n\n"
                "Open an FHX file (encoding auto-detected: UTF-16-LE / UTF-8 BOM /\n"
                "UTF-8) and return an iterator of top-level FhxObjects.") },
    { "parse_string", (PyCFunction)fhx_parse_string, METH_VARARGS | METH_KEYWORDS,
      PyDoc_STR("parse_string(text, unescape=False, skip_errors=False) -> FhxParser\n\n"
                "Parse FHX source from a str (or bytes, with BOM auto-detection)\n"
                "and return an iterator of top-level FhxObjects.") },
    { nullptr, nullptr, 0, nullptr }
};

static struct PyModuleDef moduledef = {
    PyModuleDef_HEAD_INIT,
    "fhx_parser",
    PyDoc_STR("Streaming parser for Emerson DeltaV FHX configuration files.\n\n"
              "fhx_parser.parse_file(path) / fhx_parser.parse_string(text) return an iterator\n"
              "yielding one fully-parsed top-level FhxObject (a dict subclass)\n"
              "at a time, with flat memory use regardless of file size."),
    -1,
    module_methods,
    nullptr, nullptr, nullptr, nullptr
};

PyMODINIT_FUNC PyInit_fhx_parser(void) {
    // ---- FhxObject instance layout: (opaque) dict struct + our extra block.
    // dict's basicsize is only knowable at runtime under the limited API; read
    // it via the type's __basicsize__ attribute and patch the spec.
    PyObject* bs_obj = PyObject_GetAttrString((PyObject*)&PyDict_Type, "__basicsize__");
    if (!bs_obj) return nullptr;
    Py_ssize_t dict_basic = PyLong_AsSsize_t(bs_obj);
    Py_DECREF(bs_obj);
    if (dict_basic <= 0) {
        if (!PyErr_Occurred())
            PyErr_SetString(PyExc_SystemError, "fhx_parser: bad dict.__basicsize__");
        return nullptr;
    }
    const Py_ssize_t align = (Py_ssize_t)alignof(FhxObjectExtra);
    fhx_extra_offset = (dict_basic + align - 1) / align * align;
    FhxObject_members[0].offset =
        fhx_extra_offset + (Py_ssize_t)offsetof(FhxObjectExtra, weakreflist);
    FhxObject_spec.basicsize = (int)(fhx_extra_offset + (Py_ssize_t)sizeof(FhxObjectExtra));

    // dict's inherited behaviors (PyType_GetSlot accepts static types: 3.10+).
    dict_tp_traverse = (traverseproc)PyType_GetSlot(&PyDict_Type, Py_tp_traverse);
    dict_tp_clear    = (inquiry)PyType_GetSlot(&PyDict_Type, Py_tp_clear);
    dict_tp_dealloc  = (destructor)PyType_GetSlot(&PyDict_Type, Py_tp_dealloc);
    if (!dict_tp_traverse || !dict_tp_clear || !dict_tp_dealloc) {
        PyErr_SetString(PyExc_SystemError, "fhx_parser: could not resolve dict type slots");
        return nullptr;
    }

    PyObject* bases = PyTuple_Pack(1, (PyObject*)&PyDict_Type);
    if (!bases) return nullptr;
    FhxObject_Type = PyType_FromSpecWithBases(&FhxObject_spec, bases);
    Py_DECREF(bases);
    if (!FhxObject_Type) return nullptr;

    FhxParser_Type = PyType_FromSpec(&FhxParser_spec);
    if (!FhxParser_Type) return nullptr;

    KEY_fhxtype  = PyUnicode_InternFromString("__fhxtype");
    if (!KEY_fhxtype) return nullptr;

    PyObject* m = PyModule_Create(&moduledef);
    if (!m) return nullptr;

    // The exception type. Its args are the 8-tuple:
    // (message, object_type, obj_line, obj_col, obj_offset,
    //  fail_line, fail_col, fail_offset)
    FhxParseError_Type = PyErr_NewExceptionWithDoc(
        "fhx_parser.FhxParseError",
        PyDoc_STR("Structural FHX parse error.\n\n"
                  "args = (message, object_type, obj_line, obj_col, obj_offset,\n"
                  "        fail_line, fail_col, fail_offset)\n"
                  "obj_* locate the top-level object being parsed; fail_* locate\n"
                  "the character where parsing failed (1-based line/col, absolute\n"
                  "offset)."),
        nullptr, nullptr);
    if (!FhxParseError_Type) { Py_DECREF(m); return nullptr; }

    Py_INCREF(FhxObject_Type);
    PyModule_AddObject(m, "FhxObject", FhxObject_Type);
    Py_INCREF(FhxParser_Type);
    PyModule_AddObject(m, "FhxParser", FhxParser_Type);
    Py_INCREF(FhxParseError_Type);
    PyModule_AddObject(m, "FhxParseError", FhxParseError_Type);
    PyModule_AddIntConstant(m, "BUFFER_SIZE", (long)FHX_BUFFER_SIZE);
    return m;
}
