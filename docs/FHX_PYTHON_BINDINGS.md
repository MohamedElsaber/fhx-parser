# fhx_parser.cpp — CPython bindings

`fhx_parser.cpp` is now only the Python layer. All parsing is in `fhx_core.hpp` (see `FHX_CORE.md`); this file adapts a Python file object to the core's input interface, converts the core's C++ tree into Python objects, and defines the module.

The file keeps its original name and still exports `PyInit_fhx_parser`. It lives in `bindings/python/` and includes the core as `"fhx/fhx_core.hpp"`, so the repository's `include/` directory must be on the include path (CMake does this; see [section 9](#9-building)).

Contents:

1. [Python API](#1-python-api)
2. [How the file is organised](#2-how-the-file-is-organised)
3. [How it uses the core](#3-how-it-uses-the-core)
4. [Tree to Python mapping](#4-tree-to-python-mapping)
5. [Limited API and abi3](#5-limited-api-and-abi3)
6. [Object lifetime and garbage collection](#6-object-lifetime-and-garbage-collection)
7. [Error handling](#7-error-handling)
8. [Differences from the original file](#8-differences-from-the-original-file)
9. [Building](#9-building)
10. [What was tested](#10-what-was-tested)

---

## 1. Python API

The Python-visible API is unchanged.

```python
import fhx_parser

for obj in fhx_parser.parse_file("export.fhx"):
    print(obj.fhxtype, obj.get("@NAME"), obj.start, obj.end)
```

### Module functions

| Function | Returns |
|---|---|
| `parse_file(path, unescape=False, skip_errors=False)` | `FhxParser` iterator. `path` is opened with Python's `open(path, "rb")`, so `str`, `bytes` and `PathLike` all work. |
| `parse_string(text, unescape=False, skip_errors=False)` | `FhxParser` iterator over a `str` or `bytes`. `bytes` get the same BOM detection as a file. |

- `unescape=True` decodes `\n`, `\r`, `\t` and `\\` inside quoted string values.
- `skip_errors=True` records a broken top-level object in `parser.errors` and continues with the next one, instead of raising.

### `FhxParser`

An iterator that yields one top-level `FhxObject` per step. It cannot be instantiated directly.

| Attribute | Type | Content |
|---|---|---|
| `warnings` | `list[str]` | Recoverable oddities noticed so far. Grows during iteration. |
| `errors` | `list[tuple]` | In `skip_errors` mode, one 8-tuple per skipped object, in the same layout as `FhxParseError.args`. Empty otherwise. |

### `FhxObject`

A `dict` subclass, so it works with `json.dumps`, `.get`, `in`, and iteration.

| Key | Value |
|---|---|
| `"@NAME"` | header attribute, `str` |
| `"NAME"` | body field, `str` |
| `"TYPE"` | `list[FhxObject]`, every child of that type in document order |
| `"__fhxtype"` | on top-level objects only, the type keyword |

Read-only properties, which are not dict entries and so are never serialised:

| Property | Value |
|---|---|
| `.fhxtype` | the object's type keyword |
| `.parent` | the enclosing `FhxObject`, or `None`. Held weakly. |
| `.start` | `(line, col, offset)` of the type keyword |
| `.end` | `(line, col, offset)` of the closing `}` |

`line` and `col` are 1-based and `offset` is 0-based. `col` and `offset` count bytes of the decoded UTF-8 text, not characters. The property docstrings say "character offset", which is only accurate for ASCII; this was already the case before the split.

### `FhxParseError`

Raised in the default stop mode. `args` is:

```
(message, object_type, obj_line, obj_col, obj_offset, fail_line, fail_col, fail_offset)
```

`obj_*` locate the top-level object being parsed and `fail_*` locate the byte where parsing failed.

---

## 2. How the file is organised

| Section | Purpose |
|---|---|
| `PyFileReader` | Implements `fhx::ByteReader` on top of a Python binary file object. New in this split. |
| `FhxObjectExtra`, `EXTRA()` | C fields stored after the opaque `dict` struct in each `FhxObject`. |
| `FhxObject_*` | Getters, GC hooks, type spec for the dict subclass. |
| `pystr`, `set_field`, `add_child`, `object_to_py*` | Convert an `fhx::Object` tree to `FhxObject`s. |
| `PyFhxParser`, `FhxParser_*` | The iterator type. |
| `flush_warnings`, `flush_skipped`, `build_error_args` | Move the core's warnings and skipped errors into the Python lists. |
| `fhx_parse_file`, `fhx_parse_string` | Module functions. |
| `PyInit_fhx_parser` | Type creation, layout computation, module setup. |

---

## 3. How it uses the core

### Input: `PyFileReader`

```cpp
struct PyFileReader final : fhx::ByteReader {
    PyObject* file;    // owned
    PyObject* block;   // owned; bytes object of the current block
    bool read(size_t hint, const char** data, size_t* len) override;
};
```

`read()` calls `file.read(hint)` and gives the core a pointer into the returned `bytes` object. The `ByteReader` contract requires the block to stay valid until the next `read()`, so the `bytes` object is kept in `block` and released at the start of the next call. If `file.read()` raises, or returns something other than `bytes`, `read()` returns `false` and leaves the Python exception pending.

`parse_string` does not use a reader. It calls `fhx::Parser::load_memory`, which transcodes and copies the text immediately, so the Python object passed in does not need to outlive the call.

### The iterator struct

```cpp
typedef struct {
    PyObject_HEAD
    fhx::Parser* core;      // owned
    PyFileReader* reader;   // owned; null for parse_string()
    PyObject* warnings;
    PyObject* errors;
} PyFhxParser;
```

The `unescape` and `skip_errors` flags now live in the core's `fhx::Options`. The core holds a non-owning pointer to the reader, so `tp_dealloc` deletes the core first and the reader second.

### One iteration step

`FhxParser_iternext` is now short:

1. Call `core->next(obj, err)`.
2. Move `core->take_warnings()` into `parser.warnings` and `core->take_skipped()` into `parser.errors`.
3. Act on the result:

| `fhx::Next` | Python result |
|---|---|
| `Object` | return `object_to_py(obj)` |
| `End` | return `NULL` with no exception, which is `StopIteration` |
| `Error` | raise `FhxParseError` with the 8-tuple |
| `IoError` | propagate the exception `file.read()` left pending |

The loop that used to live here (parse, catch `ParseError`, resync in skip mode, try again) is inside `fhx::Parser::next()`. No C++ exception reaches this file.

---

## 4. Tree to Python mapping

`object_to_py_inner` walks one `fhx::Object`:

- Each header attribute becomes `dict["@" + name] = text`.
- Each body field becomes `dict[name] = text`. If the same name appears twice, the later one wins.
- Each child is converted recursively and appended to the list at `dict[child.type]`. The list is created on first use. If that key currently holds a non-list, which happens when a field and a child type share a name, the list replaces the field value.
- Every value is a `str`, whatever its `fhx::Kind`. Compound `{…}`, bytes `(…)` and index `[…]` values are the raw source text including their delimiters.

`object_to_py` then adds `"__fhxtype"` to the top-level object.

Because header keys start with `@`, a header attribute can never collide with a body field or a child type.

---

## 5. Limited API and abi3

The file defines `Py_LIMITED_API 0x030A0000`, so one build tagged `cp310-abi3` runs on every CPython from 3.10 on that platform. This section is unchanged from the original; it is summarised here because it explains several things that look odd in the code.

- **Heap types.** `PyTypeObject` is opaque in the limited API, so both types are created at import from a `PyType_Spec`.
- **Extra fields after an opaque base.** `PyDictObject`'s layout is not visible, so `FhxObject` cannot embed it. The module reads `dict.__basicsize__` at import, rounds it up to the alignment of `FhxObjectExtra`, stores that as `fhx_extra_offset`, and patches the spec's `basicsize`. `EXTRA(obj)` adds the offset to the object pointer.
- **Weak references.** The weak-list offset is published through a member named `__weaklistoffset__`. `PyMemberDef` only joined the limited API in 3.12, so a byte-compatible local struct `FhxMemberDef` is used.
- **Chaining to dict.** `tp_traverse`, `tp_clear` and `tp_dealloc` of `dict` are looked up with `PyType_GetSlot` at import. That call accepts static types only from 3.10, which is one reason for the 3.10 floor. The other is `PyUnicode_AsUTF8AndSize`.
- **Heap-type reference rule.** Each instance holds a reference to its type, so `tp_traverse` visits the type and `tp_dealloc` ends by releasing it.

---

## 6. Object lifetime and garbage collection

- A child's `.parent` is a weak reference. Parents own children through the per-type lists and children do not own parents, so a parsed tree has no reference cycles and is freed by reference counting alone. If the root is dropped while a child is still held, `child.parent` reads `None`.
- `FhxObject` is still GC-tracked, for the benefit of Python subclasses and user code that add their own cycles.
- `FhxParser` is GC-tracked because user code can put the parser into its own `warnings` or `errors` list. `tp_traverse` visits the file object held by the reader and both lists. `tp_clear` releases the file, the current block and both lists.
- If the collector clears the parser's file while iteration is still possible, `PyFileReader::read` reports end of input rather than touching a null pointer.
- The file opened by `parse_file` is closed when its last reference goes, which is when the parser is deallocated. There is no explicit `close()`.
- The `fhx::Object` tree for a top-level object is destroyed as soon as `object_to_py` returns, so only one C++ tree exists at a time.

---

## 7. Error handling

| Situation | Result |
|---|---|
| Structural error, stop mode | `FhxParseError`. Iterating again continues from the failure point without resynchronising. |
| Structural error, skip mode | 8-tuple appended to `parser.errors`; iteration continues with the next top-level object. |
| `file.read()` raises | That exception propagates from `next()`. A further `next()` raises `StopIteration`. |
| `file.read()` returns non-bytes | `TypeError: file.read() did not return bytes (open in 'rb' mode)` |
| File cannot be opened | Whatever `open()` raises, from `parse_file` itself |
| `parse_string` given neither `str` nor `bytes` | `TypeError` |
| Malformed UTF-8 in a UTF-8 file | `UnicodeDecodeError` from the step that yields the affected object. The core does not validate UTF-8. |
| Failure appending a warning | Ignored. Warnings never interrupt iteration. |

---

## 8. Differences from the original file

Behaviour seen from Python is intended to be identical. The changes are:

- **Parsing code removed.** `Kind`, `Value`, `Field`, `BodyItem`, `Object`, `ParseError`, `Transcoder`, `Source` and `StreamParser` moved to `fhx_core.hpp` and are referenced as `fhx::…`.
- **`PyFileReader` added.** It replaces the `PyObject* file` field and the `file.read()` call that were inside `Source`.
- **`PyFhxParser` fields.** `Source* src`, `unescape` and `skip_errors` are replaced by `fhx::Parser* core` and `PyFileReader* reader`.
- **`FhxParser_iternext` simplified**, as described in section 3.
- **Pending exceptions are protected.** When a read fails, the pending exception is parked with `PyErr_Fetch` while warnings are copied across, then restored. `parse_file` does the same while closing the file after an allocation failure. Previously these paths called into Python with an exception set.
One small memory difference: the `bytes` object for the current block now stays alive until the next read, so at most one extra block (1 MiB by default) is held during parsing.

---

## 9. Building

The package builds with scikit-build-core from `pyproject.toml` and the root `CMakeLists.txt`:

```sh
uv build --wheel            # or: pip wheel . -w dist
```

- `wheel.py-api = "cp310"` makes scikit-build-core pass `SKBUILD_SABI_COMPONENT` and `SKBUILD_SABI_VERSION` to CMake and tag the wheel `cp310-abi3`.
- CMake builds the module with `python_add_library(fhx_parser MODULE WITH_SOABI USE_SABI 3.10 ...)`. That defines `Py_LIMITED_API` and links the stable-ABI library (`python3.lib` on Windows).
- The module gets its include path from the header-only `fhx::core` target, which points at `include/`. The binding includes the core as `"fhx/fhx_core.hpp"`.
- `fhx_parser.pyi` is installed next to the extension at the wheel root.

Direct compile without CMake, from the repository root on Linux:

```sh
g++ -std=c++17 -O2 -shared -fPIC $(python3-config --includes) -Iinclude \
    bindings/python/fhx_parser.cpp -o fhx_parser.abi3.so
```

The core needs C++14. The bindings compile as C++14 or later; CMake builds them as C++17.

---

## 10. What was tested

The split extension was built on Linux with g++ 13 and CPython 3.12 and checked against expected results for:

- `parse_string` and `parse_file` on the same content as plain UTF-8, UTF-8 with BOM and UTF-16-LE with BOM, including a non-BMP character, all giving identical objects
- header attributes, fields, grouped children, compound, bytes and index values, a comment kept inside a compound, the `"` CR LF TAB `"` wrapper, doubled quotes, a `/` inside a word
- `unescape=True`
- `.fhxtype`, `.start`, `.end`, `.parent` on top-level and nested objects, and `.parent` reading `None` after the root is released
- stop mode raising `FhxParseError` with the expected 8-tuple, and skip mode filling `parser.errors` and continuing
- warnings reaching `parser.warnings`
- an exception raised by `file.read()` propagating unchanged, followed by `StopIteration`
- a text-mode file object producing the `TypeError`
- a parser placed in its own `warnings` list being collected

Not tested: Windows and macOS builds, CPython versions other than 3.12, very large real exports, and performance against the original.
