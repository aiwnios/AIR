# Retaining typed words during native C lowering

On x86-64 SysV, `-O3-aggressive` (also `--air-tier3`) can reuse a 64-bit
integer's already emitted AIR value when the next consumer is in the same
CIR block. Ordinary `-O3` does not enable this policy. The two independent
vetoes are `--no-air-retain-values` and `--no-air-retain-exports`.
The positive spellings restore the corresponding behavior only at the
explicit aggressive tier.

- **Private mutable local:** the existing C promotion planner must already
  have shown that the local is addressless and that all accesses are
  compatible full-width private accesses. The first incoming read emits
  the normal `VGET`. Each store still emits its normal transport `VSET`,
  but remembers its normalized operand. Later reads in the block use that
  operand directly. A subsequent store replaces it.
- **Immutable CIR result:** when the producer is elsewhere, the first
  access in a consuming block reads the exported compiler slot once.
  Further operands use that same local AIR ID. For a load result this
  reuses the *snapshot*, not a second read of the underlying memory.

No raw AIR ID crosses a block boundary; joins and loop backedges keep the
same transport representation. Neither optimization removes ABI, volatile,
atomic or escaped storage. Debug/CFI, PGO, FAST scheduling and the other
unsupported modes retain the ordinary path. Neither changes serialized AIR
or introduces a frontend analysis allocation.

`AIR_SHARED_CIR_TRACE=1` prints diagnostic counts per function immediately
after translation: private and immutable hits, raw VGET/VSET counts, slot
count and total AIR values. It does not activate the policy. The
`air_c23_retain_values` CTest checks the option matrix and compares native
execution with GCC, including loop joins, mutations after a reaching
definition, escaped pointers and calls. Fewer frontend records do not,
by themselves, establish smaller binaries or a runtime speedup.
