# V128 in AIR SSA

Status: design plus first memory-home increment.

## Where we are

AIR values are scalar: `AirValue.type` is a 64-bit integer, `f64`, or a
`bool`. Vector work is expressed by memory operations whose operands are
addresses: `AIR_V128_BIN_MEM` (two 16-byte reads, bitwise op, one write) and
`AIR_V128_LANE_MEM`/`AIR_V256_LANE_MEM` (lane add/sub/min/max, optionally
accumulating into the destination). A "vector value" therefore lives in a
16-byte memory home, usually private frame scratch.

`block_ssa.h` currently promotes compiler-owned `AirVar` slots and 8-byte
scalar frame homes. Its facts are scalar (`imm`, `type`, `root`, `aux`), its
phis meet equal facts or become `VARYING`, and surviving phis lower through
the existing `AirVar` stores on predecessor paths, so no critical-edge
splitting or global register allocation is needed.

## What block_ssa needs for V128

1. **Value class.** A vector SSA name denotes one 16-byte home definition.
   The compact representation is an identity, not the 16 bytes themselves:
   `{kind, home, source}` where `source` is the defining vector value or the
   copied-from home. Two vector names are equal only when the identity is
   equal. (A full constant representation would need two `uint64_t` words and
   is only worth it once vector constants exist in the IR.)
2. **Phi meet.** Meet is identity equality: equal definitions stay `KNOWN`,
   anything else is `VARYING`. Vector min/max/add are not lattice joins of
   values, so merging different definitions must not invent one.
3. **Home and spill rules.** Until AIR has a first-class vector type, a home
   is a 16-byte aligned private frame span. It must be fully inside the
   logical frame, touched only by full-width vector memory operations, never
   volatile, never escaping (no `ADD`, store-as-data, call, pin or block
   result), and never overlapped by a scalar access. If those fail, the home
   is not an SSA candidate. A vector phi is materialized as a copy on each
   predecessor path into the merged home; no XMM home is required.
4. **Interaction with the counted-loop pass.** The counted-loop vectorizer
   creates private frame scratch for the broadcast block and for the unrolled
   reduction accumulators. The broadcast is written by scalar stores at width
   `1/2/4/8` and the accumulators are read by the scalar fold, so neither is a
   pure vector home today. Once the fold can consume a vector SSA name, the
   scratch can become an SSA home and the accumulator round-trip can be
   elided. Until then the vector SSA pass leaves counted-loop scratch alone.

## Staged plan

- **Stage 1 (implemented).** Memory-home copy SSA for pure V128 homes.
  `air_vector_ssa_policy()` in `block_ssa.h` discovers private 16-byte homes,
  runs a forward meet over the CFG, treats `BIN_MEM(dst,src,src,OR)` (and the
  lane-OR equivalent) as `dst = src`, and forwards reads of a home that holds
  a copy. A read is only rewritten when the source `FRAME_ADDR` already
  exists earlier in the same block, or when an unused `AIR_NOP` there can be
  rematerialized into it. No values are inserted and the default output is
  byte-identical. Backward vector liveness then removes copy writes that are
  dead on their path, even when another path still reads the home.
  Enabled by `AIR_X64_OPT_VECTOR_SSA`, off by default; stats land in
  `AirX64OptStats`.
- **Stage 2.** Vector phis with parallel copies on predecessor edges. In the
  memory-home model a phi whose incoming values differ cannot be collapsed
  to one source: the predecessor copies only normalize the phi home, and
  eliminating it needs a register-resident vector value. Stage 2 therefore
  targets phi-home normalization plus liveness-driven cleanup, and the full
  value-phi needs stage 3. Implemented so far: cross-block fact meet,
  same-block and NOP-rematerialized forwarding, and per-path liveness DSE.
- **Stage 3 (design, first subset implemented).** A first-class V128 value
  class in `AirValue`, XMM home allocation, spill/reload rules, and
  register-form `AIR_V128_*` operations. Then vector phis can stay in
  registers instead of memory. Implemented subset: `AIR_V128` is registered
  as a first-class `AirType` and `air_is_xmm_type()` gives it the XMM
  register class, so an `AirVar` of that type gets an XMM home when one is
  free and is spilled to its frame slot across a call or under pressure.
  `AIR_V128_LOAD/STORE/BIN_RR` move the opaque 128-bit payload; the older
  `AIR_F64` carrier is still accepted by validation and lowering as a
  fallback. Tests cover XMM residence, call spill and native execution.
  Design sketch:
  1. *Value class.* Add `AIR_V128` to `AirType` (16 bytes, no scalar
     arithmetic), and `AirVar.type = AIR_V128` for slot homes. Value
     numbering, block-local operand rules and `air_valid` stay unchanged;
     only the type class and its consumers grow.
  2. *Phi meet.* A vector phi is a real value phi, not a memory fact. Meet
     keeps identical incoming values and otherwise emits a phi value. It
     is lowered by parallel copies into the phi's home on predecessor
     edges, with critical edges split first (the current memory-home pass
     needs no edge split because the home already exists).
  3. *Home and spill rules.* x86-64 homes are XMM registers; a home live
     across a call is caller-saved, so it either spills to a 16-byte
     aligned private frame slot or forces the call-free gate. AArch64 uses
     the NEON q-register pool. Homes never overlap GPR ranges, and a vector
     value is never reinterpreted as a scalar.
  4. *Operations.* Start with register-form bitwise ops and a vector copy,
     enough for phi elimination; then add lane add/min/max and a
     horizontal-reduce op that replaces the memory fold.
  5. *Counted-loop interaction.* The broadcast becomes a register splat,
     the unrolled accumulators become independent XMM phis, and the fold
     becomes a horizontal reduce on the final register value. The memory
     scratch remains for targets without a vector register file.
  6. *First safe increment.* Introduce the type and register-form
     XOR/OR/AND plus a two-predecessor phi test, default-off, while every
     existing memory vector op keeps its current contract.

## Measured payoff

`AIR_X64_OPT_VECTOR_SSA` was measured on the loop-dense C fixture (120
fill/map/sum functions) and the SQLite amalgamation. Both objects were
byte-identical with the flag on and off (SQLite
`cf12520cd0d116388e0224e71b74472163221f52f8d6aacc14d0c8dbf537c604`,
loop fixture `f63f743a0c08c9544a5dee8f07ecfe119934cf9b355bb2b6907f3eab4f4742a1`),
so runtime is unchanged (1.00x). Compile instructions were within A/A
noise (SQLite ~5.31B, loop fixture ~572.6M in every configuration). The
AIR microbenchmark also produced identical code sizes and vector times
with the flag on and off.

The pass does rewrite the crafted vector copy/phi tests, but counted-loop
output keeps accumulators in frame scratch rather than copy chains, so the
real workloads never trigger it. Keep it off by default; the measured
numbers do not justify extending the value class to 256-bit.

## Tests

`tests/test_air_vector_ssa.c` covers cross-block forwarding of a copied home,
rematerialization into a NOP when the source address is not yet present,
a diamond merge with equal and differing copy sources, and a scalar access
that disqualifies the home. The counted-loop tests keep the default path
unchanged.
