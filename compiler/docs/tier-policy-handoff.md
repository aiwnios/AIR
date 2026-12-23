# Tier policy handoff

Historical donor results below are not benchmarks of the integrated build. In the native driver heavy mode selects -O3 plus the heavy bucket; a later ordinary optimization level clears heavy mode. Explicit graph overrides retain their original semantics. JIT Tier 3 remains opt-in via the embedding API, not this flag.

Status as of the TP-2 telemetry commit. Worktree history:
`cafdfda` -> `b8770b6` -> `71eca85` -> `9156093` -> `af709ea` ->
`8015381` -> `e527621` -> `f2cfe3f` -> TP-2 telemetry (this commit,
`git log --grep TP-2`).

## 1. Commit map

| Commit | What it established |
| --- | --- |
| `cafdfda` | Initial tier-policy design doc. |
| `b8770b6` | `block_unroll.h`: bounded known-trip loop unroll with guards and caps. |
| `71eca85` | Tier-1/2 unroll policy, guarded SLP hook, tests. |
| `9156093` | AIRcc selects unroll/SLP from `-O1`; LTO policy merge fix. |
| `af709ea` | Tier-3 design and SLP dependency documented. |
| `8015381` | SQLite measurement recorded. |
| `e527621` | Tier-3 plumbing: states, counter, code slot, config, promotion, hooks, tests. |
| `f2cfe3f` | AOT heavy mode (`--air-tier3`) and parked unmeasured T3 unroll caps. |
| TP-2 (this commit) | Per-function tier telemetry, CSV dump, countdown bench, byte-identity check. |

## 2. Flags and configuration

JIT (`include/air/tier.h`):

- `AirTierConfig.t0_threshold`, `t1_threshold`, `t2_threshold`: promotion
  countdowns. Defaults: T0 = 4 with a loop else 16; T1 = T0*2 with a loop else
  T0*8; T2 = T1*2.
- `AirTierConfig.enable_t3`: Tier 3 is **off by default**. When set, Tier 2
  is published with a countdown prefix and can promote to Tier 3.
- `AirTierConfig.disable_unroll` / `disable_slp`: both default to 0
  (enabled). `unroll_caps`, `slp_caps`, `t3_unroll_caps`, `t3_slp_caps`
  override the pass bounds; `slp_certificate` / `t3_slp_certificate` are the
  typed-CIR provenance certificates.
- `AirTierConfig.disable_jump_thread` / `disable_remat`: Tier-3 host hooks.
- `AirTierConfig.telemetry`: optional caller-owned `AirTierTelemetry`.
  NULL means telemetry is off and no counters or clocks are touched.

AOT:

- `AirFunction.enable_unroll` selects bounded unroll in `air_compile()`.
- `AirFunction.heavy_opt` selects the AOT heavy bucket.
- AIRcc: `--air-tier3` (alias `-O3-aggressive`) enables heavy mode;
  `-fno-unroll-loops` / `-fno-slp-vectorize` opt out; `-funroll-loops` /
  `-fslp-vectorize` force the policy.
- `aiwnios -b` is external: it selects the same heavy bucket by setting
  `AirFunction.heavy_opt` and supplying its own SLP/jump-thread/remat hooks.

### Record ABI

`AirTierHost` and `AirTierConfig` are growable public records. Each carries an
`AirTierAbi` descriptor (`size`, `version`) at a frozen offset
(`AIR_TIER_HOST_ABI_OFFSET`, `AIR_TIER_CONFIG_ABI_OFFSET`); new fields are
appended after the descriptor, never inserted before it.
`air_tier_host_init()` / `air_tier_config_init()` zero a record and stamp the
current size and `AIR_TIER_ABI_VERSION`, and the `air_tier_*_set_*` accessors
set fields without naming the layout.
`air_tier_compile_ex()` takes the caller's `sizeof` for both records and reads
only whole fields covered by those sizes and by the descriptor: a caller built
against another AIR revision gets today's defaults for fields it does not have
instead of a layout mismatch. `air_tier_compile()` keeps the original
entry-point behavior for callers that pass no sizes. Bump
`AIR_TIER_ABI_VERSION` when an existing field changes meaning or type;
appending fields keeps the version.

## 3. What each client selects

| Client | Default | Heavy / Tier 3 |
| --- | --- | --- |
| AIR JIT, Tier 1 | bounded unroll + certified SLP + SSA + fast schedule | n/a |
| AIR JIT, Tier 2 | PGO + LICM + e-graph + bounded unroll + certified SLP | n/a |
| AIR JIT, Tier 3 | **off** | `enable_t3`: larger-bucket hooks, deeper LICM, SLP, jump-thread/remat when supplied |
| AIRcc C23 `-O1`..`-O3` | bounded unroll + SLP policy from `-O1`; SLP no-op without certificate | n/a |
| AIRcc C23 `--air-tier3` | n/a | same as `-O3` plus `AirFunction.heavy_opt` and Tier-3 policy |
| `aiwnios -b` | external policy | external heavy mode sets `heavy_opt` |

## 4. TP-2 telemetry

`AirTierTelemetry` records one row per tier:

```
name,tier,compile_ns,entry_count,backedge_count,threshold,counter_left,published,reason,t3_enabled,t3_threshold,t3_counter_left
```

- `compile_ns`: wall time spent compiling that tier.
- `entry_count`: countdown entries consumed (`threshold - counter_left`,
  including overshoot when the counter goes negative).
- `backedge_count`: PGO-weighted backedges from `pgo_hints` when they match
  the snapshot (0 otherwise).
- `threshold` / `counter_left`: the countdown that led to the transition.
- `published` / `reason`: success and `AirTierPromoteReason` (`countdown`,
  `explicit`, `skip_t1`, `fallback`, `none`).
- `t3_enabled`, `t3_threshold`, `t3_counter_left`: Tier-3 counter state.

Usage:

```c
AirTierTelemetry tel;
air_tier_telemetry_init(&tel);
AirTierConfig cfg = {.enable_t3 = 1, .telemetry = &tel};
/* ... air_tier_compile / air_tier_promote ... */
char csv[4096];
size_t n = air_tier_telemetry_csv(&tel, "my_function", csv, sizeof csv);
```

Telemetry is caller-owned, debug-only, and not thread-safe: use one record per
entry while quiescent. It never modifies AIR IR or generated code.

## 5. Measured vs unmeasured

Measured (x86-64 SysV):

- SQLite amalgamation, AIRcc `-O2`: byte-identical object with the default
  unroll policy on or off (1,695,840 bytes, 287,582 instructions).
- SQLite, AIRcc `-O1`: default 2,068,536 bytes / 382,017 instructions vs
  2,068,024 / 381,892 off (+512 bytes, +125 instructions); SQLite index
  runtime 1.26-1.27 s vs 1.27-1.29 s (noise).
- AOT heavy mode on SQLite: byte-identical object in all configurations.
  Initial T3 caps (trip 16, +1024 values) were neutral in code and ~33%
  slower to compile, so they are parked at the Tier-1/2 caps.
- Full CTest suite passes, including the unroll unit/differential fixtures,
  Tier-3 promotion/fallback/hook tests, and the telemetry byte-identity test.

Unmeasured / open:

- Runtime benefit of Tier 3 or AOT heavy mode on a real corpus (SQLite code
  is identical, so no runtime claim).
- SLP itself: the pass is not in this tree; only the certificate-gated hook.
- Jump threading and rematerialization: hooks only; the passes are another
  worker's lane.
- Monty harness: it links its vendored AIR, not this worktree.
- Non-x86-64 backends, and PGO quality after unrolling in Tier 2 (hints are
  dropped and rebuilt statically).
