# Narrow-result arithmetic operands

Narrow-result operand lowering is enabled by default for native x86-64
SysV C-to-AIR at O2 and O3. `--no-air-lowbits-operands` disables it for
differential diagnosis; a later `--air-lowbits-operands` restores it.

When a plain 8-, 16- or 32-bit integer add, subtract, multiply, AND, OR
or XOR will normalize the result to N bits, both operands need only
their low N bits. Lowering may therefore bypass a pure sign or zero
extension whose input width is **at least** N bits on that edge. The
extension remains intact for other consumers. The input expression is
not copied or re-evaluated. This is safe even if a narrow ABI argument
arrives in a register with unspecified upper bits.

The output keeps its normal signed/unsigned extension. Division,
comparison, right shift, pointer offset, boolean, padded integer,
floating-point and checked-overflow operations do not use this proof.
Unwind builds, MS ABI, kernel code model, and targets other than
x86-64 SysV keep their normal lowering. Debug information does not
change eligibility: optimized -g and -g0 function bytes remain equal.

Counted-loop vectorization has priority over changing its scalar input
shape. With loop vectorization requested (including debug builds where
the vectorizer itself declines), functions with possible back
edges are left alone, apart from ELF-marked indirect-dispatch functions
that already categorically decline counted SIMD. This loop guard is a
profitability rule, not part of the arithmetic proof: removing the
normalizations too early previously prevented recognition of zlib's
packed saturating subtraction. That loop must retain its packed form.
