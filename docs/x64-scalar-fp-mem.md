# Scalar floating-point memory operands on x86-64

Use `aircc -O3 --air-x64-scalar-fp-mem` to try this selector in native SysV C
AOT builds. It defaults off at `-O3` and on at `-O3-aggressive`. The last of
`--air-x64-scalar-fp-mem` and `--no-air-x64-scalar-fp-mem` wins. The request
uses typed feature ID 37 and requires successful global, regional, or cross-SSA
allocation. Lower tiers, explicit ABI profiles, debug and asynchronous unwind
emission, PGO, LTO, assembly and vector functions stay on the existing path.

For scalar float and double addition, subtraction, multiplication and division,
the emitter can read the original right operand (or a non-NaN literal pool
entry on commutative addition/multiplication) directly from memory.

* An exact-width nonvolatile load or a stack variable read must immediately
  precede its only use in the same block. The left input must already have an
  XMM register. The address must be available without scratch materialization.
  A register transfer at the consumer prevents the fold.
* A spilled right input uses its actual private slot after any segment moves.
  The instruction reads the low four or eight bytes of that slot.
* Legacy SSE preserves the existing left-input copy. AVX can encode the left
  input and destination separately. Operand order, precision and the number
  of arithmetic operations stay fixed, including for addition and multiplication.

Allocation, frame size and spill decisions precede this selection. A folded
reload still reads memory. Count the resulting arithmetic memory operands
alongside standalone loads when measuring traffic.

Run `ctest -R '^air_c23_scalar_fp_mem$' --output-on-failure` in a hosted test
build to check instruction forms, opt-outs, bit patterns and MXCSR flags.
