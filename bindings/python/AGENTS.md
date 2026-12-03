# AGENTS.md: `bindings/python` (CPython extension)

`fhx_parser.cpp` adapts Python file objects to `fhx::ByteReader`, converts `fhx::Object` trees into `FhxObject` dicts, and defines the `fhx_parser` module. `fhx_parser.pyi` is the hand-written type stub installed next to the extension. Full reference: `docs/FHX_PYTHON_BINDINGS.md`.

## How it is built

`CMakeLists.txt` builds this file with `python_add_library(... USE_SABI 3.10)`, which defines `Py_LIMITED_API` and links against the stable ABI (`python3.lib` on Windows). scikit-build-core passes the SABI settings from `wheel.py-api = "cp310"` and tags the wheel `cp310-abi3`. The `#ifndef Py_LIMITED_API` guard at the top of the file keeps a direct compiler invocation working too.

Both the extension and the stub are installed at the wheel root, so `import fhx_parser` finds the extension and type checkers find `fhx_parser.pyi`.

## Constraints

- **Limited API 3.10 only.** No `PyTypeObject` fields, no `PyDictObject` layout, no non-limited macros such as `PyList_SET_ITEM` or `PyTuple_GET_ITEM`. If an API is missing from the 3.10 stable ABI, find a limited equivalent or stop and ask.
- **Heap types.** Both types come from `PyType_Spec`. Every instance holds a reference to its type: `tp_dealloc` must end with `Py_DECREF(Py_TYPE(self))` and `tp_traverse` must visit the type.
- **`FhxObject` extra fields** live after the opaque dict struct at `fhx_extra_offset`, which is computed at import. Reach them only through `EXTRA(obj)`.
- **No C++ exception may reach CPython.** The core already guarantees this for parsing. Any new C++ code here that can throw (allocation, `std::string`) must be caught at the boundary or use `std::nothrow`.
- **Pending Python exceptions.** Do not call into Python while an exception is set; park it with `PyErr_Fetch`/`PyErr_Restore` as the existing read-failure path does.
- **Keep the stub in sync.** Any change to a function signature, attribute or property needs the same change in `fhx_parser.pyi` and in section 1 of `docs/FHX_PYTHON_BINDINGS.md`.

## After a change

Reinstall and run the Python tests (`uv sync --group test --reinstall-package fhx-parser`, then `uv run pytest`). Add a test in `tests/python/` for any behaviour change.
