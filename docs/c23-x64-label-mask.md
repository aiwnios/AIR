# Literal mask branches in GNU C computed-goto functions

At native x86-64 SysV C `-O3`, an ELF label used by a computed goto need
not prevent an unrelated integer branch from using `test reg, immediate; jcc`.
Disable this selection with `--no-air-x64-label-mask`. O0–O2, debug and
asynchronous-unwind emission keep their existing behavior.

This is not general flag liveness or a new allocator. AIR verifies that **all**
raw records are pure zero-byte ELF labels at block entry, with valid relocation
metadata and no operand/flag effects. Within a block the original bounded
matcher must still prove that an integer AND is consumed only by the branch
predicate, without crossing other live work. Only a literal mask representable
as an unsigned 32-bit value selects the existing register TEST emitter. The
new path does not fold the input load into the compare, change its read width,
reorder memory operations, or make assumptions about values at indirect targets.

The optimization does not apply to opaque assembly, pinned functions, custom
ABIs or setjmp. It does not change ordinary mask selection in asm-free functions
or the shared matcher policy for other architectures.
