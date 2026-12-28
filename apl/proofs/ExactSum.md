# When an ordered sum may use a reduction tree

With round-to-nearest binary64, the ordered `+/` policy may use its SIMD tree
only if the rounded result equals the specified left fold. This is not a
license to reassociate general floating-point expressions.

1. On a homogeneous F64 input, inspect binary64 words to find `q`, the least
   exponent of any nonzero value's lowest set bit, and `m`, the maximum absolute
   value in units of `2^q`. Admit finite, non-subnormal data, `q >= -1022`,
   `m <= 2^53-1`. Reject negative zero. Full-owner success/failure can be
   cached in unused F64 header fields. Subviews may use owner-wide bounds but
   do not publish their own bounds on the owner. Reset the fact on element
   writes, buffer reuse and allocation; raw initialization precedes publication.
2. For `+`/`-`, align two grids to the finer grid exactly and sum their absolute
   bounds using checked integer arithmetic. For `×`, add the exponents and
   multiply the integer bounds. Reject any operation whose bound cannot be
   represented in binary64, or that might create a negative zero. Mark sums or
   differences as possibly zero. A square is nonnegative, including at zero.
   No FMA or approximate division is requested. Unsupported operations decline.
3. For a root with `n` elements, if `n*m <= 2^53-1` and that bound stays
   finite on the grid, every subset sum is exactly representable. By induction
   all scalar and vector orders give the mathematical sum. Exact cancellation
   gives positive zero under round-to-nearest; the negative-zero input guard
   protects the sign of a folded all-zero input.
4. If only the whole-sum bound was too loose, a nonnegative root can instead
   be checked *after* a provisional SIMD fold. Accept only if the computed
   result is **strictly below** `2^(q+53)`. This cutoff is exactly representable.
   At any node where rounding could first occur, the exact nonnegative sum
   is already at least the cutoff; round-to-nearest cannot take it below the
   cutoff. Every subsequent addition/merge is monotone. An accepted result
   therefore had no rounded intermediate, and its left-fold prefixes cannot
   reach the cutoff either. A conservative exponent precheck excludes even
   potential speculative overflow. A provisional trial, including its cold
   kernel compilation, runs with the prior floating environment saved and
   exceptions masked. Restore sticky flags and trap controls before publishing
   or replaying; a failed setup selects the ordered path and a failed restore
   is an error. On rejection, discard the provisional
   result and rerun once with the ordered kernel. The underlying result is not
   cached – changing a leaf's values can change which path is permitted.

`test_air_apl` checks actual selected scalar/vector paths and exact F64 bits,
including mutation, pooling, signed zero, subnormals, cancellation, and both
sides of the guarded final cutoff. `apl/tests/exact_sum_grid.py` is an
independent randomized sequential binary64 oracle. This document describes the
runtime argument; it is not a mechanically checked proof.
