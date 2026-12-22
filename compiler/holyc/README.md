# HolyC compiler

- `frontend/` is the C bootstrap compiler: lexer, parser, CIR arena,
  early optimization, and the zero-copy handoff from self-hosted HolyC.
- `backend/` lowers HolyC CIR into shared AIR and adapts AOT/JIT publication.
  Per-ISA AIR machine-code emission remains in `compiler/src/`.
- `asm/` is the canonical guest assembly/disassembly source and opcode data.

CMake and Bazel build these modules from the same files. The C23 frontend
still has its own language semantics under `compiler/c23/`. The
self-hosted HolyC compiler still participates in the HCRT build from
`Src/`. Shared C-side ABI headers stay in `c/` until their consumers are
separated, and the [host runtime](../../runtime/) has its own source tree.

This is a source and build separation. It does not change the guest ABI,
HCRT image format, or the execution order of either frontend.
