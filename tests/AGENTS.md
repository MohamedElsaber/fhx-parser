# AGENTS.md: `tests`

| Directory | Runner | What it covers |
|---|---|---|
| `core/` | CTest (`-DFHX_BUILD_TESTS=ON`) | `fhx_core.hpp` alone, built twice: default block size and `FHX_BUFFER_SIZE=3`. |
| `python/` | pytest | The installed `fhx_parser` extension, through its public API only. |

Commands are in the root `AGENTS.md`.

## Conventions

- Core tests use the local `CHECK` macro, not `assert`, so they still run in Release builds where `NDEBUG` is set. `main` returns non-zero if any check failed.
- Python tests import the installed module (`--import-mode=importlib`); there is no in-tree `fhx_parser` to shadow it. Rebuild before running after any C++ change.
- Keep FHX inputs inline in the test, or write them to `tmp_path`. Do not commit real customer exports; they can contain plant configuration.
- Cover new behaviour on both sides when it lives in the core: a C++ check of the tree and a Python check of the resulting dict.
- When testing encodings, compare `parse_file` against `parse_string` on the same bytes so both input paths stay identical.
