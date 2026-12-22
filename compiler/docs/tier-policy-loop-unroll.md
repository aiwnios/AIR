# Tier policy and bounded loop unrolling

Status: design proposal. The only behavior implemented from this document is
the opt-in `air_unroll_loop()` pass and its Tier-1 wiring behind
`AirTierConfig.t1_unroll`; all defaults are unchanged.

## 1. What "tier" means in standalone AIR today

Standalone AIR has two independent tier axes. They share a name but not a
policy table:

1. **Runtime JIT tiers** (`include/air/tier.h`, `src/tier.c`). This is the
   axis this document is about. `AirTierEntry` publishes code through an
   immutable entry stub and an atomic dispatch target.
   - **Tier 0 (baseline)**: `air_optimize_target(..., 0)`, no SSA, no LICM,
     no inlining, no scheduling. Lowest latency.
   - **Tier 1 (warm)**: optional host `inline_fn`, `air_optimize_target`,
     global SSA, `AIR_SCHED_MODE_FAST`, sibling tail-call marking. Live PGO
     counters are spliced in before these passes.
   - **Tier 2 (hot)**: measured/profile PGO, optional `inline_fn`,
     `air_optimize_target`, global SSA, up to four bounded LICM rounds,
     `AIR_SCHED_MODE_EGRAPH`, sibling TCO.
   Promotion is count driven: `t0_threshold` defaults to 4 for a function
   with a back edge and 16 otherwise; `t1_threshold` defaults to `t0*2` for a
   loop and `t0*8` otherwise. There is no Tier 3: `AirTierState` stops at
   `AIR_TIER_STATE_T2`, `AirTierEntry.handles` has three slots,
   `air_tier_promote()` rejects targets above 2, and the public docs describe
   `active_tier` as 0, 1 or 2.

2. **C23 frontend optimization tiers** (`tools/c23/frontend/main.c`).
   `-O0/-Og/-Os/-Oz` map to `opt_tier=0`, `-O`/`-O1` to 1, and
   `-O2`/`-O3` to 2. `opt_tier` selects shared SSA, LICM, scoped mem2reg,
   inlining and the default scheduler. This axis has no tier-3 policy either:
   `-O3` is currently identical to `-O2` here. It is mentioned so future work
   does not confuse the two axes; no frontend behavior is changed by this
   document.

## 2. Proposed policy

| Tier | Character | Pass set |
| --- | --- | --- |
| 0 | Baseline | Today's set. No change. |
| 1 | Cheap, always profitable | Today's Tier-1 set plus **bounded known-trip loop unroll** (initially behind an opt-in flag). Only transforms whose cost is bounded by a small constant and whose payoff does not need a profile. |
| 2 | Today's aggressive set | Today's Tier-2 set, unchanged. PGO, LICM, e-graph scheduling, larger inline budgets. |
| 3 | Super-aggressive, opt-in only | New bucket. Large unroll factors, SLP-style expansion hooks, aggressive inlining. Never selected by default. |

Tier 3 is a design item, not implemented here. Section 5 lists exactly what
the tier plumbing is missing.

## 3. Bounded loop unroll

### 3.1 Shape

`air_unroll_loop()` (in `include/air/block_unroll.h`) fully unrolls **one**
known-trip-count natural loop per call. It appends `trip-1` copies of the
loop members after the original blocks and redirects the original latch to
the first copy. The original header guard is retained, each copy keeps its
own guard, and the last copy's latch jumps to the loop exit. This executes
exactly `trip` iterations and leaves the induction slot at the same
post-loop value as the original loop.

Keeping the original blocks in place (instead of deleting and re-emitting
them) means every block index outside the loop, every fall-through edge and
every switch/indirect target stays valid. Only the latch's back edge is
rewritten.

### 3.2 Eligibility

The pass declines unless all of the following hold:

- Reducible CFG, at most 64 blocks, no raw asm, no switches, no `AIR_LADDR`
  or indirect jumps, and no exceptional control flow (`AIR_WASM_TRY`,
  `AIR_WASM_LONGJMP`).
- A natural loop with a dedicated preheader, a single latch (`JMP` back to
  the header), a single exit block, and no entries into the loop except the
  preheader edge.
- The header's guard is `AIR_JNZ` on an `AIR_ICMP` of a 64-bit `AirVar`
  induction slot against a constant, and the header contains only pure
  integer/param operations (so skipping the final guard evaluation cannot
  change side effects).
- The preheader's last definition of the induction slot is a constant, the
  latch updates it by a constant `+/- step`, and no other member writes the
  slot.
- The trip count is exactly computable by bounded simulation for the
  comparison (`<`, `<=`, `>`, `>=`, `==`, `!=`) without 64-bit overflow, is
  at least 2, and is at most `max_trip`.
- Code growth is under the caps: added values `(trip-1) * member_values`,
  added blocks `(trip-1) * (member_blocks + trampolines)`.

Defaults: `max_trip = 8`, `max_growth_values = 512`,
`max_growth_blocks = 64`.

### 3.3 Interactions and limits

- **PGO counters**: Tier-1 live instrumentation must run *after* unrolling,
  otherwise `pgo_nblocks` and `block_counts[]` no longer describe the code.
  The Tier-1 wiring unrolls immediately after cloning the snapshot, before
  `air_pgo_instrument_direct()`.
- **PGO hints**: `block_counts`/`branch_prob` are dropped from the unrolled
  function because their indices are stale.
- **`AirVar.uses`**: the vars array is borrowed unchanged, so the static use
  weights are not refreshed. They are allocation heuristics only, never a
  correctness input.
- **Block maps**: functions carrying an e2k block map, debug PC map, or
  other per-block side table are declined by the caller or have the stale
  table cleared.
- 32-bit induction variables, partial (factor) unrolling with a remainder
  loop, nested loops, and multiple loops per call are future work.

## 4. Enabling in Tier 1

`AirTierConfig.t1_unroll` is zero by default, so every existing caller is
byte-identical. When non-zero, `tier_promote_t1()` runs the pass on the cloned
snapshot before PGO instrumentation. `AirTierConfig.t1_unroll_caps` may
override the default caps; a zeroed caps struct means defaults.
`AirTierPromoteStats` reports `unrolled_loops` and `unroll_added_values`.

## 5. Tier-3 plumbing that does not exist yet

Tier 3 needs all of the following before it can be real:

- `AirTierState`: add `AIR_TIER_STATE_COMPILING_T3` and `AIR_TIER_STATE_T3`.
- `AirTierEntry`: a `t2_counter`, `tier3_code`, a fourth `handles[]` slot,
  and atomic publication/fallback rules for a third dispatch target.
- `AirTierConfig`: a `t2_threshold`, `t3_threshold`, `t3_sched_mode`,
  `t3_unroll_caps`, `t3_inline_budget`, and an explicit `enable_t3` flag
  (default 0).
- `AirTierPromoteStats`: a Tier-3 pass/measurement record.
- `air_tier_promote()`: accept target 3 and define the T1->T3 and T0->T3
  paths; `air_tier_entry_level()` and the `active_tier` docs must allow 3.
- `air_tier_entry_code()`: define `direct_patch` behavior for Tier 3.
- `on_promote`: document `from_tier`/`to_tier` values up to 3.
- Tests: promotion counts, concurrent promotion races, fallback when Tier-3
  compilation fails, and PGO/hint lifetime across three promotions.

## 6. What must be measured before default-on

The unroll flag must stay off until all of these are measured on the
supported target matrix (at least x86-64 SysV, AArch64, RV64 and s390x; E2K
separately):

1. **Runtime**: geomean speedup on loop-heavy benchmarks, with per-benchmark
   results, not just a geomean. Acceptance should require no statistically
   significant regression on any benchmark.
2. **Code size and I-cache**: text bytes and instruction-cache misses. A
   small loop unroll that doubles hot text can lose more than it wins.
3. **Branch behavior**: branch misses and taken-branch counts, since
   unrolling trades a predictable back edge for straight-line code.
4. **JIT cost**: Tier-1 compile time and peak memory. Tier 1 is a latency
   tier; an unroll that delays Tier-1 publication can be a net loss.
5. **Promotion behavior**: Tier-1->Tier-2 rate and time, because unrolled
   Tier-1 code changes the PGO counter shape used by Tier 2.
6. **PGO fidelity**: verify counters still map 1:1 to blocks after
   unrolling, and that Tier-2 hints are not silently dropped more often.
7. **Correctness**: differential execution of unrolled versus baseline code
   over the full test suite plus randomized loop shapes; byte-identical
   output when the flag is off.
8. **Platform**: each backend separately. In-order/VLIW targets (RV64,
   E2K) may value unrolling differently from x86-64.

A reasonable initial gate: flag off by default; opt-in Tier-1 unroll only
when (a) all correctness tests pass, (b) no benchmark regresses by more than
noise, (c) geomean improves by a margin larger than the measured noise, and
(d) Tier-1 compile time grows by less than a small fixed budget.
