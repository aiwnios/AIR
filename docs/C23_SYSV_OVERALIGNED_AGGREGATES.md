# Over-aligned aggregate calls on x86-64 System V

A structure containing `_Alignas(32) float lane[8]` is a MEMORY-class aggregate,
not a native 256-bit vector. Passing it by value requires a writable copy at an
aligned stack address. Returning it uses the usual hidden caller-provided
destination. No SIMD ISA, library-name special case, or vector instruction is
needed. See the [x86-64 psABI, stack frame and parameter passing](https://gitlab.com/x86-psABIs/x86-64-ABI/-/blob/master/x86-64-ABI/low-level-sys-info.tex).

For native SysV x86-64, CIR preserves the size and natural alignment in the
existing `AirStackArg`. An offset in eightbytes is rounded to the argument's
boundary before both reserving and writing it; incoming layout uses that same
rule. Correct offsets alone do not ensure correct addresses. A caller with only
ordinary incoming alignment dynamically rounds its outgoing RSP down to the
largest alignment required by its calls. RBP still identifies the original
incoming arguments, callee saves, and unwind frame. Dynamic stack allocations
preserve this stronger outgoing alignment and reserve the argument area below
a live VLA. Frames without stronger alignment requirements keep their previous
native layout.

MEMORY-class variadic arguments consume no GP or SSE register. The overflow
pointer is rounded to the requested object's alignment, and advanced by its size
rounded up to an eightbyte. The VM's synthetic frame uses its base **plus 16**
for argument slot zero and restores all high-end alignment padding. Named
by-value VM arguments refer to the callee's writable copy, never the caller's
source object.

Raw descriptors accept power-of-two alignments within the existing conservative
16 MiB argument-area validation budget. This is not a new AVX vector ABI, LLVM
export feature, or ABI for other targets. No change to public aggregate
descriptor layout, wire format, or SIMD headers.

## Tests

`ctest -R 'air_c23_native_sysv_overaligned|air_bc_vm'` exercises the native
and interpreted contracts. For both directions across a particular host
compiler, run `sh tests/c23/sysv-overaligned/check.sh /path/to/aircc /path/to/cc`
(use `ABI_TEST_STD=c23` for standard C23 spellings). The assembly witness
checks the raw incoming boundary and exact positions of a spilled scalar,
32-byte struct and 64-byte union. The caller also obtains a 128-byte-aligned
structure by hidden return, traverses mixed varargs and va_copy, and keeps a
VLA live across calls with eight possible incoming stack residues. An external
pointer observer checks actual object alignment independently of the compiler
that declared the type.
