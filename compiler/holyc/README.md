# Retained HolyC integration sources

Standalone AIR has no HolyC source frontend. The C bootstrap frontend and
self-hosted frontend live in [Aiwnios](https://github.com/aiwnios/Aiwnios).

- `backend/` retains the product adapter that lowers HolyC CIR into shared AIR.
  The standalone build does not provide Aiwnios’s HCRT runtime.
- `asm/` retains guest assembly/disassembly source and opcode data.
- The C23 compiler under `compiler/c23/` does not use either HolyC parser.
  Shared AIR headers, target emitters, AIRVM, and AIRDB artifact readers are
  independent of that frontend exclusion.
