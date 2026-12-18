# Fixed frame addresses in the C frontend

When a fixed entry-block C local is referenced in a later block, AIRcc
used to write its frame address to a virtual slot and reload that address
across blocks. This made a memory access to the actual local depend on an
extra pointer load, or made the pointer occupy a callee-saved register for
the lifetime of the function.

At the ordinary optimized C entry point, rematerialize only these addresses
for locals up to eight bytes with at most eight-byte alignment. The local retains the same
single frame allocation and C pointer identity. Each consuming block builds
the address from the fixed frame offset once; the x64 address matcher can
fold that address into ordinary memory accesses. Rematerialization itself
changes where the address comes from; subsequent x64 frame promotion may
keep eligible nonescaping values in registers. Non-entry locals
and over-aligned objects retain normal lowering. Exclude opaque frame
operations, indirect control flow, returns-twice calls, variadic/alloca
functions, the kernel model, debug/unwind emission, and functions marked
noipa. Ordinary indirect calls are allowed: they preserve the caller's
frame base; the pointed-to C object remains in memory.

The motivating profile was SQLite's full table scan, with roughly 64% of
AIR-produced user-cycle samples in sqlite3VdbeExec. The native regression
exercises mutation through an escaped address and an indirect call in two
different blocks, checks the disassembly rematerializes the same
RBP-relative address in both, and retains an over-alignment/VLA runtime
control.

Functions containing volatile CIR memory accesses retain the previous
address-export path. AIR currently drops the C volatile qualifier when
lowering a load or store; a direct frame operand can therefore make a
volatile access look eligible for x64 frame promotion. This fallback checks
the access, not just the local declaration, so it covers qualified pointer
casts and volatile struct members. It addresses this cross-block
rematerialization regression only; it does not fix pre-existing elimination
of straight-line volatile reloads in AIR.
