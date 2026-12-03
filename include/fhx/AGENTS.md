# AGENTS.md: `include/fhx` (parser core)

`fhx_core.hpp` is the whole parser. Every binding includes it as `#include "fhx/fhx_core.hpp"` through the `fhx::core` CMake target. Design and grammar: `docs/FHX_CORE.md`.

## Constraints

- **Portable C++14.** Only the standard library. No Python, Node, Emscripten, OS or filesystem headers. It must compile with `-std=c++14 -Wall -Wextra -pedantic` and with MSVC.
- **Header-only.** Anything defined at namespace scope must be `inline`, a template, or a class member, so that including the header from several translation units still links.
- **No exception escapes `fhx::Parser`.** `StreamParser` throws `ParseError` internally; `Parser::next()` converts it into `Next::Error` or a skipped `ErrorInfo`. Bindings, including WebAssembly builds, rely on that.
- **Streaming, flat memory.** Input is pulled through `ByteReader` in `FHX_BUFFER_SIZE` blocks. Do not add code that reads the whole input or keeps more than one top-level object tree alive.
- **Correctness must not depend on `FHX_BUFFER_SIZE`.** `tests/core` builds a second test binary with `FHX_BUFFER_SIZE=3` so every token crosses a block boundary; keep it passing.
- **Positions are UTF-8 byte counts** of the decoded stream (1-based line/col, 0-based offset). Do not change this without updating every binding and both docs.

## After a change

1. Run the core tests (see the root `AGENTS.md`).
2. Rebuild the Python extension and run pytest, since the binding mirrors the tree layout.
3. Update `docs/FHX_CORE.md` if the public surface, grammar, error list or limits changed.
