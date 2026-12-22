# x86-64 SysV extended floating point

The frontend retains both words of IEEE binary128 values. Native lowering
uses the System V XMM and aligned overflow-stack ABI with system libgcc's
TF arithmetic, comparison and conversion routines. It does not substitute
x87 for quad. Structs containing one quad and by-value variadic traversal
use the same register class. Atomic wide memory accesses, unsupported x86
address spaces and Microsoft floating signatures are not enabled here.

The supported narrow types are IEEE binary16 and GNU bfloat16. They are
distinct 2-byte types; scalar results occupy the low bits of XMM0. AIR
rounds narrow arithmetic results to the expression's type, rather than
retaining excess precision across source-level operators. This is the
behavior compared with GCC's '-fexcess-precision=16'. It can differ from
GCC modes that permit excess precision. The target needs libgcc's native
TF/HF helpers and needs its BF helpers for programs using bfloat16.
Extended literal conversion currently requires GNU/Linux on x86-64 with
glibc's strtof128 and a host compiler supporting __float128.

The cross-compiler tests include all 65,536 bit patterns for each narrow
format, NaNs, signed zero, decimal ties, integer conversions, the low
binary128 significand bit, aggregate returns and both register and stack
variadic arguments. This is scalar support, not a promise of quadmath,
full Annex F exception behavior or general C complex quad intrinsics.
