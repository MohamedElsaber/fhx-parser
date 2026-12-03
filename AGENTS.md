# AGENTS.md

Streaming parser for Emerson DeltaV FHX configuration exports. A portable, header-only C++ core plus a CPython extension built as a single `cp310-abi3` wheel per platform with scikit-build-core.

## Layout

| Path | What lives there |
|---|---|
| `include/fhx/fhx_core.hpp` | The parser. Header-only, C++14, no Python or OS dependencies. See `include/fhx/AGENTS.md`. |
| `bindings/python/` | `fhx_parser.cpp` (CPython limited-API binding) and `fhx_parser.pyi` (type stub). See `bindings/python/AGENTS.md`. |
| `tests/core/` | C++ tests of the core alone, run through CTest. |
| `tests/python/` | pytest tests of the installed `fhx_parser` module. |
| `docs/FHX_CORE.md` | Core design, grammar, error model, porting notes. |
| `docs/FHX_PYTHON_BINDINGS.md` | Python API, object mapping, abi3 details, lifetime rules. |
| `CMakeLists.txt` | Targets `fhx::core` (INTERFACE), `fhx_parser` (Python module), core tests. |
| `pyproject.toml` | Package metadata and scikit-build-core configuration. |
| `.github/workflows/ci.yml` | Manual run only: C++ core tests, one abi3 wheel per platform tested on CPython 3.10 to 3.14, and an sdist build, metadata check and test. Publishes nothing. |
| `.github/workflows/build-wheels.yml` | Manual run only (`workflow_dispatch`): builds a wheel on Linux and Windows and publishes them as releases of this repository (`fhx_parser_v<version>` and `fhx_parser_latest`). With the `publish_to_pypi` input ticked it also uploads the wheels and an sdist to PyPI through trusted publishing (environment `pypi`). PyPI rejects a version that already exists, so bump `version` in `pyproject.toml` first. |

Future bindings (Node-API, WebAssembly, CLI) go in `bindings/<host>/` and link `fhx::core`. They must not add host code to the core.

## Commands

All commands run from the repository root. A C++17 compiler is required (MSVC Build Tools on Windows, GCC or Clang elsewhere); CMake and Ninja are fetched by scikit-build-core if missing.

```sh
# Build the wheel into dist/
uv build --wheel

# Install into .venv with the test group, then run the Python tests
uv sync --group test
uv run pytest

# After editing any .cpp/.hpp, reinstall so the extension is recompiled
uv sync --group test --reinstall-package fhx-parser

# Core-only C++ tests, no Python involved
cmake -S . -B build/core -DFHX_BUILD_PYTHON=OFF -DFHX_BUILD_TESTS=ON
cmake --build build/core --config Release
ctest --test-dir build/core -C Release --output-on-failure
```

Without uv: `pip install . && pip install pytest && pytest`.

## Rules that apply everywhere

- The Python module name is `fhx_parser` and is a top-level extension module, not a package. `PyInit_fhx_parser`, `PyModuleDef.m_name` and the CMake target name must stay in agreement.
- The extension targets the limited API (`Py_LIMITED_API 0x030A0000`). Do not use any CPython API outside the 3.10 stable ABI; `wheel.py-api = "cp310"` in `pyproject.toml` depends on it.
- Behaviour visible from Python is a compatibility contract (see `docs/FHX_PYTHON_BINDINGS.md`, section 1). Changes to keys, value types, positions or exception args need a doc update and a test.
- When you change behaviour, update the matching doc in `docs/` in the same change.
- Keep C++, Python and CMake sources ASCII with LF line endings.
- Build output goes to `build/` and `dist/`; never commit either.
