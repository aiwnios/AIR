# x86 vector object types and ABI checks

The natural alignment of `__m128{i,d}` and `__m256{i,d}` is their width
(also true for the plain floating variants). The GNU `_u` pointer-target
types keep that width but have one-byte alignment. This matters even
outside loadu intrinsics: a user can put the types in structs, take their
address, index them, or copy them directly. The six typedefs have
`may_alias`; AIRcc currently withholds scalar type-based alias shortcuts
in a translation unit using that attribute. This change does not lower
the alignment of ordinary vector objects.

Run `python3 tests/c23/x64_vector_object_abi.py /path/to/aircc gcc clang`
on an AVX2 x86-64 Linux host. The fixture compiles each half separately
at O0/O2/O3 and runs every pairing. It checks all 1,024 independent
source/destination byte offset pairs, surrounding canaries, overlapping
stores/loads, 128/256-bit natural and explicitly unaligned types,
a ninth YMM argument, and alternating unnamed XMM/YMM arguments plus
an integer sentinel. Cross checks for this change used GCC 14.2.0
(`x86_64-linux-gnu`) and Clang 19.1.7 (`x86_64-pc-linux-gnu`).
These results cover **SysV** on Linux; they are not Windows results.

A Linux function annotated `ms_abi` is a distinct interoperability
question. At `-O2 -mavx2`, GCC and Clang in the above configurations
agree on pointer arguments and an XMM0 result for a 16-byte vector.
They **disagree** on a 32-byte vector result: GCC receives storage in
RCX, while Clang returns YMM0. Do not equate agreement on size/alignment
with agreement on the calling convention, or treat Linux extension
tests as execution on an actual Windows target.

## 512-bit SysV objects

`-mavx512f` (or an architecture with that feature) admits 64-byte GNU
vectors. `__m512`, `__m512d`, `__m512i` are 64-byte aligned; their
`_u` equivalents are byte aligned. The ABI class of a whole vector,
including a struct wrapping it or a qualifying overlay, is ZMM, distinct
from eight INTEGER/SSE slots. Fixed arguments use up to eight vector
registers. Unnamed variadic and register-overflow vectors use an aligned
64-byte slot; returns use ZMM0. An INTEGER member overlapping the first
eightbyte of a 64-byte vector union instead makes the union a memory
argument. Private entry snapshots reserve enough room for dynamic alignment
even when the caller owes only 16-byte stack alignment.

`tests/c23/x64_zmm_object_abi.py` crosses separate TUs built by AIRcc,
GCC and Clang at three optimization levels. It checks ten simultaneous
vector parameters, a vector return through a function pointer, a wrapper
struct, two different union classifications, interleaved integer/unnamed
ZMM varargs, all 4,096 pairs of source/destination misalignments with
canaries, mask typedef identity, and real full-width inline assembly.
The test compiles all pairings even on a CPU without AVX512F, but only
executes when that flag is present. This is native Linux SysV coverage,
not a blanket claim about every emitter or every AVX-512 instruction.


## Microsoft x64 calling convention on ELF

AIRcc now passes raw 16/32/64-byte vector parameters to fixed-signature
`ms_abi` functions via private aligned copies. It returns raw 16-byte
vectors in XMM0. This covers definitions, direct calls and typed function
pointers. The test pairs every AIRcc/GCC/Clang caller and callee at
O0/O2/O3 and separately uses an assembly callee which checks 16-byte
pointer alignment, overwrites all three private copies and verifies no
write escapes to the caller's original objects.

**Wide results are diagnosed**, not guessed. On x86_64-linux-gnu GCC
14.2 returns 256- and 512-bit raw vector results through a hidden RCX
pointer, whereas x86_64-pc-linux-gnu Clang 19.1.7 returns them in
YMM0/ZMM0. Clang 19.1.7 produced the same register results when targeting
x86_64-pc-windows-msvc and x86_64-w64-windows-gnu. Those last two are
cross-target assembly observations, not executed PE/COFF tests. This
change does not introduce Microsoft vectorcall, variadic vector handling
or general by-value aggregate classification.
