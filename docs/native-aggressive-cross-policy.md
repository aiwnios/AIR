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
old environment behavior; new typed producers do not read activation
environment at the backend. The field is appended: prior field offsets
are unchanged, but `AirFunction` size grows, so library and consumers
(including the Aiwnios vendor) must be rebuilt together. No new serialized
record or host process-global state is introduced. Additional feature
IDs are reserved for separate reviewed implementations, not enabled by
this policy; the typed array grows by appending IDs. JIT-specific IDs
(such as TIER_SCCP) must be resolved from typed tier configuration, not
inherited inadvertently from a native AOT record. The helper indexes
`id / 64`, uses a 64-bit shift by `id % 64` only after bounds checks, and
validates unused bits in the last word.
The marker and the separate explicit-aggressive flag are not serialized;
deferred tier clones clear both. Same-function AOT trial copies preserve
resolved policy. No global process environment is mutated, no new variable
is introduced, and no new bytecode/IR record is needed. AAPCS64 retains
its existing compare-emitted-cost acceptance gate before publishing a
cross candidate. There is no new unconditional second x64 compile.

## Holdouts and compatibility

* `AIR_LOOP_CACHE` stays explicitly experimental, **not** part of the
  aggressive tier. The conservative alias guard in c7be8db does not prove
  the complete planner profitable or ready for automatic admission.
* `AIR_WIDE_FLOW` and `AIR_EXPERIMENTAL_DIRECT_LOCALS` remain their
  historical opt-in experiments. The former changes global CFG/dataflow
  scope; the latter changes source-local identity across output backends.
  Neither is implicitly added by this policy. Future independent evidence
  can move their explicit controls to the same CLI policy table.
* `AIR_NO_DIRECT_SCALAR`, `AIR_NO_BITSET_DSE`, `AIR_NO_XBLK_RLE`, and
  `AIR_NO_MSSA` are existing ablation/compatibility switches for already
  enabled behavior, not aggressive features. Leave them unchanged here.
* `AIR_X64_ICACHE_ALIGN`, `AIR_X64_ICACHE_PAD`, `AIR_FN_LAYOUT_ALIGN` and
  `AIR_FN_LAYOUT_COLD` are numeric knobs for existing explicit layout
  experiments. They do not enable layout themselves. Do not silently
  activate branch-relaxation/line-fit or any not-yet-merged optimization.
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
