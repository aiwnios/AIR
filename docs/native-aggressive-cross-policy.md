# Native cross-SSA experiment policy

`-O3-aggressive` and `--air-tier3` select the explicit native C AOT
experiment tier. Ordinary `-O3` still selects its existing heavy unroll/SLP
caps, but does **not** implicitly select these cross-block experiments.

| Switch (with `--no-air-...` counterpart) | Historical unmarked producer variable | Where applicable |
|---|---|---|
| `--air-cross-ssa` | `AIR_CROSS_SSA` | SysV x64 large eligible source CFGs; AArch64 candidate admission |
| `--air-cross-alloc` | `AIR_CROSS_SSA_ALLOC` | Allocation of those cross-block ranges |
| `--air-cross-simd` | `AIR_CROSS_SSA_SIMD` | Existing typed SIMD residency paths (x64/AArch64) |
| `--air-cross-loop-loans` | `AIR_CROSS_SSA_LOOP_LOANS` | SysV x64 immutable spill reload loan after cross coloring |

Current native C compiler invocations use explicit CLI and tier policy
only: last explicit switch wins, inherited activation variables in the
middle column no longer change native C compilation. Without an explicit
switch these options default on only for the explicit aggressive native
SysV x64 / AAPCS64 C mode (loans are x64-only). The default experiment policy declines
JIT/HolyC, LLVM, AIRBC, other targets/ABIs, kernel, debug, unwind and PGO
modes. Existing per-function proof and eligibility gates are unchanged;
requesting a pass never forces it to run. The parent cross-SSA/allocator
switches still gate dependent SIMD/loan execution. In particular switching
off cross allocation preserves the existing scalar-only cross-SSA mode
where the backend supports it. An explicit parent opt-out is never
silently undone by a dependent aggressive default.

The frontend resolves the options once per translation unit using the
existing native driver option table. Native C producers carry the result
through `AirFunction.features` (`AirFeatures`, a checked word array of
indexed optimization IDs, and marker `AIR_OPT_FEATURES`). This is not
`target_features` (the issuer's ISA capability promise), nor
`AirTierConfig` (JIT promotion policy). Unmarked producers retain the
old environment behavior; for these cross-SSA feature IDs, marked
producers do not read activation environment at the backend. The field is appended: prior field offsets
are unchanged, but `AirFunction` size grows, so library and consumers
(including the Aiwnios vendor) must be rebuilt together. No new serialized
record or host process-global state is introduced. Additional feature
IDs are reserved for separate reviewed implementations, not enabled by
this policy; the typed array grows by appending IDs. JIT-specific IDs
(such as TIER_SCCP) must be resolved from typed tier configuration, not
inherited inadvertently from a native AOT record. The helper indexes
`id / 64`, uses a 64-bit shift by `id % 64` only after bounds checks, and
validates unused bits in the last word.
The marker and the separate explicit-aggressive flag are not serialized.
Deferred tier clones clear only the native feature record/marker, preserving
existing legacy flags (including the current T2/T3 aggressive request).
Same-function AOT trial copies preserve resolved policy. No global process environment is mutated, no new variable
is introduced, and no new bytecode/IR record is needed. AAPCS64 retains
its existing compare-emitted-cost acceptance gate before publishing a
cross candidate. There is no new unconditional second x64 compile.

## Other resolved native and source features

The following IDs intentionally preserve the feature-specific admissions
and existing aggressive defaults, not a new unconditional pass sweep.

| Feature ID | CLI / preserved default |
|---|---|
| 4 Cross snapshots | `--[no-]air-cross-snapshots`, explicit opt-in only |
| 5 Vector SSA | `--[no-]air-vector-ssa`, existing explicit aggressive x64 default |
| 6 Keep XMM input | `--[no-]air-x64-pair-keep-x`, existing aggressive native SysV selector |
| 7 Paired stripe tile | `--[no-]air-x64-pair-tile`, existing aggressive native SysV selector |
| 8 Retained private values | `--[no-]air-retain-values`, existing aggressive eligible native source default |
| 9 Immutable exported words | `--[no-]air-retain-exports`, existing aggressive eligible native source default |
| 10 Direct entry locals | `--[no-]air-direct-locals`, existing aggressive default and separate direct-scalar prerequisite |
| 11 Direct frame address | `--[no-]air-c-direct-risc-frame-offsets`, explicit aggressive native AArch64/RV64 C default |
| 17 Direct cross exports | `--[no-]air-cross-direct-exports`, explicit SysV x64 opt-in only |

The marked descriptor has one authoritative request for IDs 5–7: a marked
empty set vetoes stale legacy request bits. Unmarked library callers retain
the prior x64 flags/selector behavior (including AIRPL and JIT). Native
C AOT parent switches are rejected in JIT/HolyC CLI modes; the separate
legacy host policy remains available. Snapshot ID 4 supersedes legacy
bit 23 only when marked; direct export ID 17 resolves into the existing
private request, with the old CirOptions field retained for unmarked C. IDs 8–11
are resolved before their original source-lowering eligibility checks; ID 10
does not bypass `--no-air-direct-scalar`. RV64 direct frame identity is a
source query and does not mark its backend with the x64/AArch64 cross policy.
The paired-multiply and tiling implementations retain all their existing
legality guards. Keep-X request resolution occurs once at x64 generation
entry, while the existing register proof stays lazy at the first live paired
multiply. Legacy CirOptions source fields remain for unmarked clients.
This branch migrates feature carriers, not underlying transforms; the
explicit aggressive cross-chain default is a deliberate policy activation
change versus independent main's original parent-admission defaults.

## Holdouts and compatibility

* `--air-unroll-jam` (ID 25) requires `-O3-aggressive` or `--air-tier3`
  on native x64 SysV C. It defaults off. Both `--no-air-unroll-jam` and
  `-fno-unroll-loops` disable it. After counted vectorization declines,
  the scalar unroller can pair two adjacent rows of one rectangular nest.
  It requires an even outer trip count, constant positive steps, and a
  single ordinary in-place update with disjoint row spans. The two
  counters must each run 2–64 iterations. The original loop remains the
  fallback if the proof, private copy, verification, or code generation fails.
* [Inline constant dispatch](inline-constant-dispatch.md) is enabled by
  default for native x86-64 SysV C at `-O3-aggressive`.
  Use `--no-air-inline-constant-dispatch` to veto it.
* [Dominated facts](dominated-facts.md) is available at `-O3` or
  `-O3-aggressive` with `--air-dominated-facts` on x86-64 SysV. It requires
  whole-function allocation (`--air-global-regalloc` at O2); defaults remain off. The explicit veto is
  `--no-air-dominated-facts`.
* `--air-loop-forward` defaults on for native x86-64 SysV C at
  `-O3-aggressive`. Use `--no-air-loop-forward` to veto it or request it
  explicitly at `-O3`. FAST scheduling, PGO, debug, unwind, kernel, JIT,
  LTO and other ABIs are excluded. Explicit dominated facts take priority.
  The bounded planner uses the same pruned SSA names as scalar promotion.
  Larger functions keep their existing cross-SSA path.
  The independent loop-cache experiment and its switches have been removed.
* `--no-air-sched-hazard-cert` is a veto of the existing RISC scheduler
  certificate; the default remains on. Both controls resolve per TU.
* `AIR_WIDE_FLOW`, `AIR_NO_BITSET_DSE`, `AIR_NO_XBLK_RLE`, and
  `AIR_NO_MSSA` remain existing activation/ablation paths. Reserved IDs
  12–16 (including tier SCCP) require separate behavior reviews.
* `--air-x64-icache-align=BYTES` and `--air-x64-icache-pad=BYTES` tune
  an already active x64 I-cache layout; the legacy numeric environment
  variables no longer affect generation. The function-layout controls
  `--air-fn-layout-align=BYTES` and `--air-fn-layout-cold=PERCENT` remain
  independent. Numeric options do not activate layout themselves.
  Do not silently activate branch-relaxation/line-fit or any other
  unreviewed optimization.
* Trace, verification, census, report paths, toolchain overrides and PGO
  output path variables do not select a new optimization. No change.
* `AIR_TIER_CROSS_SSA` and the separate APL context's existing cross-SSA
  configuration are JIT/runtime policy, outside native C AOT. They retain
  their documented behavior. Old unmarked native library calls can still
  use the legacy cross variables. Current C tests and benchmarks use the
  CLI; benchmark adapters retain old variables only for historical binaries
  which fail a cached switch capability probe outside timed builds. Old
  test/document recipes that use env toggles describe pre-migration
  versions. Legacy library/JIT environment paths can be retired only after
  those other producers are migrated and compatibility deliberately dropped.

An aggressive request is not a speed claim. Compare it to the same
explicit aggressive tier with its individual pass opt-outs, verify every
workload's output, and measure compilation separately from runtime.
