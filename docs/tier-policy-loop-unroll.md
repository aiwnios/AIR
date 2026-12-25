# Tier policy: bounded unroll, guarded SLP, tiered SSA, AA/TBAA, and Tier 3

Status: implemented across standalone AIR (`src/tier.c`, `include/air/tier.h`,
`include/air/block_ssa.h`, `include/air/block_unroll.h`,
`include/air/block_slp.h`, `include/air/block_slp_f32.h`,
`include/air/block_vectorize_counted.h`, `include/air/air_aa.h`), `aircc`
(`c23/frontend/main.c`), and the Aiwnios host adapter (`c/backend/tier.inc`).

## 1. What "tier" means in standalone AIR today

Standalone AIR has two independent tier axes. They share a name but serve
different latency/throughput budgets:

1. **Runtime JIT tiers** (`include/air/tier.h`, `src/tier.c`). `AirTierEntry`
   publishes code through an immutable entry stub and an atomic dispatch
   target across `x86-64` SysV/Win64, `AArch64`, `RV64`, `s390x`, and `E2K`.
   - **Tier 0 (baseline)**: `air_optimize_target(..., 0)`, no SSA, no LICM,
     no inlining, no scheduling. Lowest compile latency.
   - **Tier 1 (warm)**: optional host `inline_fn`, bounded unroll, capped
     frame SLP (`air_slp_pack_frame_ex`, 4 packs / 64-op window in Aiwnios),
     `air_optimize_target`, **zero-alloc stack-bitset SSA** (`AirSsaCaps`:
     `max_slots=32, allow_wide=0`), `AIR_SCHED_MODE_FAST` (pressure-only OoO
     pre-RA on x86-64/AArch64; disabled on E2K), sibling TCO, and live PGO
     counters spliced after unrolling so counters map 1:1 to blocks. On
     x86-64, Aiwnios enables lean flags: `CMOV_COST | SHARED_EPILOGUE |
     CALL_AFFINITY | STRICT_ALIAS | VECTOR_AA | REMAT | VAR_HOME_REUSE`.
   - **Tier 2 (hot)**: measured/synthesized PGO (`block_counts[]`,
     `branch_prob[]`), optional `inline_fn`, bounded unroll, full SLP (16
     packs + FMA) + counted-loop VPlan vectorization, **1-slab wide SSA**
     (`AirSsaCaps`: `max_slots=128, wide_work=2M`), up to four bounded LICM
     rounds, `CFG_THREAD | VECTOR_SSA | ICACHE_LAYOUT | GLOBAL_REGALLOC`,
     `AIR_SCHED_MODE_FAST` (E2K pre-RA OFF — uses post-RA `e2k_sched.c`),
     and sibling TCO with zero counter overhead.
   - **Tier 3 (turbo, opt-in `enable_t3=1`)**: `AIR_SCHED_MODE_EGRAPH`
     (snapshot-coordinate AEGraph + Ershov/pressure-aware extraction),
     32-pack SLP, plus host `jump_thread_fn` / `remat_fn` / graph-coloring
     regalloc hooks. Failures fall back to Tier 2, never Tier 0.
   Promotion is count driven: `t0_threshold` defaults to 4 for functions with
   a back edge and 16 otherwise; `t1_threshold` defaults to `t0/2` (8 calls)
   for loop functions in Aiwnios (cutting live-PGO warmup ~4×) and `t0*8`
   otherwise.

2. **C23 frontend optimization tiers** (`c23/frontend/main.c`).
   - **`-O0`/`-Og`/`-Os`/`-Oz` (`opt_tier=0`)**: baseline codegen, TBAA and
     wide vector AA off.
   - **`-O`/`-O1` (`opt_tier=1`)**: `scoped_mem2reg`, bounded unroll, guarded
     SLP (`2×F64`/`4×F32`), fast scheduling; near-TCC compile time while
     beating TCC runtime.
   - **`-O2` (`opt_tier=2`)**: shared SSA, LICM, counted-loop VPlan
     vectorization, `indirect_mem2reg`, `AIR_X64_OPT_STRICT_ALIAS`, **default-on
     aggressive ISO C TBAA** (`--air-tbaa`, disabled via `-fno-strict-aliasing`),
     and **default-on wide-op vector/small-mem AA** (`--air-vector-aa`) across
     all native targets.
   - **`-O3` (`opt_tier=3`)**: `-O2` plus `heavy` caps, `inline_branchy`,
     graph-coloring regalloc (`AIR_X64_OPT_GRAPH_REGALLOC`), and
     snapshot-coordinate AEGraph scheduling (`AIR_SCHED_MODE_EGRAPH`).

## 2. Policy table

| Tier | Character | Pass set |
| --- | --- | --- |
| 0 | Baseline | Direct baseline emit + countdown stub; zero SSA/LICM/sched. |
| 1 | Cheap, always profitable | Zero-alloc stack-bitset SSA (`<=32` slots), bounded unroll, capped SLP (4 packs), lean x64 opts (`STRICT_ALIAS \| VECTOR_AA \| REMAT \| VAR_HOME_REUSE`), `FAST` schedule (E2K pre-RA OFF), live PGO counters. |
| 2 | Peak steady-state | 1-slab wide SSA (`<=128` slots), PGO `block_counts[]`/`branch_prob[]`, LICM, full SLP (16 packs + FMA) + counted-loop VPlan, `CFG_THREAD \| VECTOR_SSA \| ICACHE_LAYOUT \| GLOBAL_REGALLOC`, `FAST` schedule, zero counters. |
| 3 | Turbo, opt-in | `EGRAPH` saturation + 32-pack SLP + opt-in graph-coloring regalloc (`AIR_X64_OPT_GRAPH_REGALLOC`) and `jump_thread_fn`/`remat_fn` hooks (`AIWN_TIER3=1` / `aircc -O3`). |

The unroll and SLP policy is on by default from Tier 1 upward. Clients can
turn each off with `AirTierConfig.disable_unroll` / `disable_slp` (JIT) or
`-fno-unroll-loops` / `-fno-slp-vectorize` (AIRcc C23).

## 3. Bounded known-trip unroll

### 3.1 Shape

`air_unroll_loop()` (in `include/air/block_unroll.h`) fully unrolls **one**
known-trip-count natural loop per call. It appends `trip-1` copies of the
loop members after the original blocks and redirects the original latch to
the first copy. The original header guard is retained, each copy keeps its
own guard, and the last copy's latch jumps to the loop exit. This executes
exactly `trip` iterations and leaves the induction slot at the same post-loop
value as the original loop.

Keeping the original blocks in place (instead of deleting and re-emitting
them) means every block index outside the loop, every fall-through edge and
every side-table entry stays valid. Only the latch's back edge is rewritten.

### 3.2 Profitability guards

The pass declines unless all of the following hold:

- Reducible CFG, at most 64 blocks, no raw asm, no switches, no `AIR_LADDR`
  or indirect jumps, and no exceptional control flow (`AIR_WASM_TRY`,
  `AIR_WASM_LONGJMP`).
- A natural loop with a dedicated preheader, a single latch (`JMP` back to
  the header), a single exit block, and no entries into the loop except the
  preheader edge.
- The header guard is `AIR_JNZ` on an `AIR_ICMP` of a 64-bit induction slot
  against a constant (optionally through the C booleanization `ICMP NE(x,0)`
  and `SEXT`/`ZEXT`/`COPY`). The slot may hold the value directly or the
  address of a frame-backed induction variable loaded/stored by the loop.
  The header must contain only pure integer/param operations plus that one
  induction load (skipping the final guard evaluation must not change side
  effects).
- The preheader's last definition of the induction state is a constant, the
  latch updates it by a constant `+/- step`, and no other member writes it.
- The trip count is exactly computable by bounded simulation for the
  comparison (`<`, `<=`, `>`, `>=`, `==`, `!=`) without 64-bit overflow, is
  at least 2, and is at most `max_trip`.
- Code growth is under the caps: added values `(trip-1) * member_values`,
  added blocks `(trip-1) * (member_blocks + trampolines)`.
- Member blocks contain no `AIR_CALL`: cloned calls would share
  `AirCallArg` indices with the original block. Loops with calls are
  therefore "complex bodies" and stay unrolled-off until the call side
  table is cloned too.

Defaults: `max_trip = 8`, `max_growth_values = 512`,
`max_growth_blocks = 64`. These are the documented code-growth cap.

### 3.3 Interactions and limits

- **PGO counters (Tier 1)**: unrolling runs before
  `air_pgo_instrument_direct()`, so `pgo_nblocks` and the counter array still
  describe the published code 1:1.
- **PGO hints (Tier 2)**: unrolling runs before SSA/LICM and drops
  `block_counts`/`branch_prob` because their indices are stale. The existing
  static backedge synthesis then rebuilds scheduling weights. Preserving
  measured hints across unrolling is future work and needs measurement.
- **`AirVar.uses`**: the vars array is borrowed unchanged, so static use
  weights are not refreshed. They are allocation heuristics only, never a
  correctness input.
- **AOT**: `AirFunction.enable_unroll` selects the pass in `air_compile()`.
  AIRcc sets it from `opt_tier >= 1` by default; `aiwnios -b` heavy mode can
  set the same field. The C23 frontend's own exact-trip C expansion is also
  enabled from `-O1`, with a trip cap of 8 and its existing 96-node budget as
  the code-growth cap. `-fno-unroll-loops` disables both. The pass compiles a
  private copy, so a declined loop takes the ordinary path unchanged.
- 32-bit induction variables, partial (factor) unrolling with a remainder
  loop, nested loops, and multiple loops per call are future work.

## 4. Guarded SLP

`include/air/block_slp.h`, `include/air/slp.h`, and `include/air/block_slp_f32.h`
implement both `2×F64` and `4×F32` frame/pointer SLP packing across x86-64
SSE2/AVX2, AArch64 NEON, and Wasm64 SIMD128:

- **Certificate first**: the pass runs only when the client supplies both an
  SLP hook and a valid provenance certificate (`AirSlpCertificate`).
- **Tier-scaled caps (`AirSlpFrameCaps`)**: Aiwnios scales frame SLP by tier
  (T1: `4` packs / `64`-op window / `1024` values; T2: `16` packs / `512`-op
  window + FMA; T3: `32` packs).
- **Guards**: straight-line, side-effect-free groups only, proven byte-range
  disjointness (`air_aa.h`), no address/control-flow escape, no widening of
  cold blocks when PGO is available.
- **Wide-op AA synergy**: `AIR_X64_OPT_VECTOR_AA` classifies all resulting
  `AIR_V128_*` / `AIR_V256_*` / `AIR_MEM*_SMALL` footprints across RLE,
  private-frame DSE, LICM, and Apter-64/CSR `MEM_RMW` scheduling.

## 5. Enabling and opt-outs

- JIT: `AirTierConfig.disable_unroll` / `disable_slp` default to 0 (enabled).
  `unroll_caps` / `slp_caps` override the defaults; zero fields mean
  defaults.
- JIT Tier 3: `AirTierConfig.enable_t3` defaults to 0. When set, Tier 2 is
  published with a countdown prefix and promotes to Tier 3 after
  `t2_threshold` calls (default `t1_threshold * 2`). Tier 3 uses
  `t3_unroll_caps` (default trip 16, +1024 values, +64 blocks),
  `t3_slp_caps`, `t3_sched_mode`, and the optional
  `AirTierHost.jump_thread_fn` / `remat_fn` hooks.
- AIRcc C23: `-fno-unroll-loops` and `-fno-slp-vectorize` disable the
  respective policy; `-funroll-loops` / `-fslp-vectorize` force them even at
  `-O0`. SLP still needs a certificate to do anything.
- AOT heavy mode: `aircc --air-tier3` (alias `-O3-aggressive`) sets
  `opt_tier=3`, `AirFunction.heavy_opt`, and the SLP policy. `aiwnios -b`
  heavy mode is the external equivalent: it sets the same
  `AirFunction.heavy_opt` and supplies its own host hooks. The flag is a
  policy selector, not a new language mode.
- `AirTierPromoteStats` reports `unrolled_loops`, `unroll_added_values`,
  `slp_widenings`, `jump_threads` and `remats`.

## 6. Tier 3 / heavy AOT design

Tier 3 is a bucket, not a single pass. It should be selected explicitly:
JIT embedders set an `enable_t3` request, while `aircc`/`aiwnios -b` select
heavy mode. Tier 2 keeps today's set. The passes below are candidates; each
entry names who selects it, the tradeoff, and the measurement required
before it is enabled by default in that client.

| Pass | Client | Code-size / compile-time tradeoff | Measurement before enabling |
| --- | --- | --- | --- |
| **Jump threading** | JIT T3 and AOT heavy | Small code growth, small compile-time cost, can remove whole blocks. | CFG shape counts, text size, branch misses, runtime on branch-heavy code. (Another worker owns this pass.) |
| **Rematerialization** | JIT T3 and AOT heavy | Usually shrinks code by dropping spills/reloads but increases live-range analysis time. | Spill/reload counts, stack traffic, register pressure, compile time, runtime. (Another worker owns this pass.) |
| **Larger unroll factors** | JIT T3 and AOT heavy | Linear code growth and I-cache pressure; JIT latency grows. | Same methodology as section 3 plus instruction-cache misses and Tier-3 compile latency. |
| **SLP / vectorization expansion** | JIT T3 and AOT heavy (same certificate rule) | Wider ops can shrink instruction count but add register pressure and shuffle overhead. | Widened groups, added values, dynamic instruction count, vector/SIMD utilization, runtime on vectorizable kernels. |
| **Aggressive inlining** | JIT T3 and AOT heavy | Superlinear code growth and compile time; can destroy I-cache. | Call-site size distribution, text size, I-cache misses, runtime, compile time. |
| **Multi-round LICM / e-graph saturation** | JIT T3 and AOT heavy | Compile-time heavy, usually small code change. | Pass time, hoist counts, runtime on loop-heavy code. |
| **Loop peeling / software pipelining** | AOT heavy first | Code growth proportional to peeled iterations; scheduling time grows. | Steady-state loop cycles, prologue/epilogue size, runtime across trip-count residues. |
| **Full devirtualization / callback specialization** | AOT heavy first | Code growth from cloned callees; compile time. | Indirect-call counts, monomorphic site coverage, runtime. |

Tier-3 gating rules:

1. Every pass must be individually switchable and reported in promotion
   stats. A Tier-3 failure must fall back to Tier 2 code, never to Tier 0.
2. Shared caps (values, blocks, compile time) bound the whole bucket, not
   just one pass.
3. No pass may change default Tier 1/Tier 2 output. The opt-in flag or heavy
   mode is the only selector.
4. AOT heavy mode and JIT Tier 3 use the same pass implementations where the
   IR allows it; AOT may run them more times because it is not latency
   sensitive.

## 7. Tier-3 plumbing status

Implemented in this lane:

- `AirTierState` has `AIR_TIER_STATE_COMPILING_T3` and `AIR_TIER_STATE_T3`.
- `AirTierEntry` has a `t2_counter`, `tier3_code`, and a fourth `handles[]`
  slot with atomic publication/fallback rules. A failed Tier-3 compile falls
  back to the raw Tier-2 body, never to Tier 0.
- `AirTierConfig` has `t2_threshold`, `t3_sched_mode`, `enable_t3`
  (default 0), `t3_unroll_caps`, `t3_slp_caps`, `t3_slp_certificate`,
  `disable_jump_thread` and `disable_remat`.
- `air_tier_promote()` accepts target 3 and sequences T0->T1->T2->T3 (or the
  skip-T1 path). `air_tier_entry_level()` and the `active_tier` docs allow 3.
- `direct_patch` keeps returning the stub while Tier 2 counts toward Tier 3,
  then patches to the final Tier-3 body. `on_promote` documents
  `from_tier`/`to_tier` up to 3.
- `tests/test_air_tier.c` covers the default-disabled case, the T2->T3
  transition, the aggressive caps/hooks, and handle accounting.

Still missing outside this lane:

- The real jump-threading and rematerialization passes: only the host hooks
  (`jump_thread_fn`, `remat_fn`) are wired. Another worker owns the passes.
- The SLP pass itself: only the certificate-gated policy hook exists.
- AOT heavy mode: the design table names the clients, but a driver flag that
  selects the whole Tier-3 bucket in `aircc` / `aiwnios -b` is not defined
  yet. `AirFunction.enable_unroll` currently carries only the unroll part.
- Measured evidence for the Tier-3 defaults: no benchmark numbers exist for
  the larger unroll caps or the aggressive bucket yet.

## 8. Measurement gate for the default-on policy

The current default-on unroll/SLP policy must be measured per target and
kept only if it passes:

1. **Runtime**: per-benchmark results on loop-heavy code, not just a
   geomean; no statistically significant regression.
2. **Code size and I-cache**: text bytes and instruction-cache misses.
3. **Branches**: branch misses and taken-branch counts.
4. **Compile cost**: AIRcc wall time and peak memory on SQLite-sized inputs;
   JIT Tier-1 publication latency.
5. **Promotion behavior**: Tier-1->Tier-2 rate and time, and PGO counter
   fidelity after unrolling.
6. **Correctness**: differential execution against the baseline over the
   full suite plus randomized loop shapes; byte-identical output when the
   policy is disabled.
7. **Platforms**: each backend separately; in-order/VLIW targets may value
   unrolling differently from x86-64.

If a measurement regresses, report the numbers and tighten the specific
guard (trip cap, growth cap, body allowlist, or SLP certificate rule)
instead of leaving the regression enabled silently.

## 9. Measured effect (2026-12-22, x86-64 SysV)

- SQLite amalgamation (`sqlite3.c`, AIRcc with
  `-DSQLITE_THREADSAFE=0 -DSQLITE_OMIT_LOAD_EXTENSION`):
  - `-O2`: the object is **byte-identical** with the default policy and with
    `-fno-unroll-loops` (1,695,840 bytes, 287,582 disassembled instructions
    via `objdump -d`).
  - `-O1`: default policy 2,068,536 bytes / 382,017 instructions versus
    2,068,024 bytes / 381,892 instructions disabled, i.e. **+512 bytes and
    +125 instructions** (0.02%). The linked SQLite index workload ran in
    1.26-1.27 s default versus 1.27-1.29 s disabled: within noise, no
    measurable runtime regression. Compile-time readings were noisy in both
    directions (1.9-3.0 s) and are not evidence of a change.
  - Guard to tighten if runtime evidence turns negative: lower
    `CUNROLL_MAX_TRIP` / `AirUnrollCaps.max_trip`, or restrict the default to
    `-O2` and above. The current numbers do not justify tightening yet.
- AOT heavy mode (`--air-tier3`) on the same SQLite compile:

  | Policy | Object bytes | Instructions | Compile time |
  | --- | ---: | ---: | ---: |
  | `-O2` (Tier 2) | 1,695,840 | 287,582 | 1.34-1.70 s |
  | `-O2 --air-tier3`, initial caps (trip 16, +1024 values) | 1,695,840 | 287,582 | 1.78 s |
  | `-O2 --air-tier3`, parked caps (trip 8, +512 values) | 1,695,840 | 287,582 | 1.74 s |

  The object is byte-identical in all three configurations, so the SQLite
  runtime is identical by construction. The initial Tier-3 unroll caps were
  therefore **neutral in code and negative in compile time (~33% slower)**.
  `air_unroll_caps_aggressive()` now returns the Tier-1/2 caps; the Tier-3
  bucket still selects SLP, jump-threading/remat hooks and deeper LICM when
  those passes exist. Raising the unroll caps again requires a benchmark that
  shows a code or runtime win.
- Monty harness: not measured. Monty's harness links its vendored AIR
  backend, so it would not exercise this worktree without repointing the
  dependency.
- Micro-fixtures in `tests/test_air_unroll.c` cover both direct and
  frame-backed induction variables, a 5-trip loop (larger than the old
  2-4 C expansion), unknown trip counts, and every cap. `tests/test_air_tier.c`
  covers the Tier-1/Tier-2/Tier-3 policy and the certificate-gated SLP hook.

## 10. Measured effect (2026-12-25, cross-arch & 11-workload real-C corpus)

- **11-workload real-C corpus (`aircc -O3 -march=native`, default flags,
  with default-on ISO C TBAA + wide vector AA, snapshot-coordinate AEGraph,
  and unified frontend/IAS arenas)**:
  - **Runtime geomean**: **`1.838×`** vs `gcc -O3 -march=native`,
    **`1.901×`** vs `clang -O3 -march=native` (**11/11 oracle PASS** across
    `lz4`, `xxhash`, `zlib`, `kissfft`, `qoi`, `stb`, `minimp3`, `cjson`,
    `lua`, `sqlite-scan`, `sqlite-index`).
  - **Compile time (`sqlite3.c -O3`)**: **`721 ms`** (`aircc`) vs
    **`12,273 ms`** (`clang`, 17× slower) and **`33,539 ms`** (`gcc`, 46.5×
    slower), with `-42.5%` fewer heap allocations across 37 real TUs.
- **Non-LTO Aiwnios JIT tiering (`bench.HC`, `diag.HC`, `Talons` across
  x86-64, AArch64, RV64, and Elbrus-8SV E8C2 `lperf`)**:
  - `T1 = T2 = AIR_SCHED_MODE_FAST` beats `EGRAPH` at T2 on both compile
    latency (`-9%..-43%`) and steady-state runtime (`-5%..-15%`).
  - E2K pre-RA scheduling OFF (`811.5M` vs `811.6M` `lperf` ticks, zero
    steady-state loss, `-39%..-49%` compile time).
  - 8-call loop T1->T2 threshold + zero-alloc T1 bitset SSA + T1
    `REMAT | VAR_HOME_REUSE | VECTOR_AA`: `bench.HC` dropped from `34.03 ms`
    to `28.62 ms` (`28.13 ms` with `AIWN_AIR_TBAA=1`), with `-54.6%` x64
    warmup time.
