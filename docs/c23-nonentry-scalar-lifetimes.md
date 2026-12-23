# A private inlined scalar need not live in the entry block

Native C call-site inlining happens while constructing the caller's typed CIR,
before scoped C mem2reg and before eligible AIR variable-SSA optimization.
Inlining inside a loop puts the copied helper's local definitions in a caller
loop block. Until now, a declaration outside `bb1` was disqualified from
scoped mem2reg even if every use was private, ordinary and dominated by an
initializer.

**Observed example:** in scalar xxHash, `XXH3_accumulate_512_scalar` is already
inlined into `XXH3_accumulate_scalar`. Its helper counter is `local %43` in
`bb2`, initialized at that site, read by the loop tests in `bb7`/`bb8` and
read/updated by `bb10`. No source-level inlining budget change is needed.

`--air-c-inner-mem2reg` opts into recognizing this shape at -O2/-O3 in the
existing native x64 scoped C planner. Default policy is unchanged. The inliner,
CIR layout, serialization and ABI are unchanged; there are no new AIR opcodes,
target-specific register choices or source-name matches.

* Use stable existing value IDs. The whole-function use proof already rejects
  every C address escape, derived alias, partial access, atomic or volatile
  access before the CFG planner sees the home.
* Consider additional nonentry homes only after reserving the original entry
  candidates. Require exact ordinary scalar accesses and a full typed store as
  the first access **in its declaring block after its declaration**.
* In the forward must analysis, only that initializing block generates the
  lifetime bit. Other stores cannot invent a lifetime on a bypass path. Every
  access in another reachable block must have the lifetime bit from **every**
  reachable predecessor. Reentering the declaring block executes its original
  store each time, so no value is carried into a new lifetime through a skipped
  initializer. Neither a declaration nor a store is hoisted.
* Require reads and multiple accessing blocks. Ordinary liveness still rejects
  values live across a call; unreachable accesses, addressable labels,
  computed gotos and other existing unsupported cases stay on the old path.
  Missing scratch space declines the new cohort without displacing old
  candidates. As before, bounded dataflow failing to converge disables the
  planner rather than guessing.

The result is a normal AIR private variable (VSET/VGET at the original sites).
Existing allocator/SSA decisions remain responsible for its physical registers
or spills. This is separate from same-block direct value forwarding. It is not
a blanket relaxation of global SSA eligibility and does not invent a PHI
for early-return results with separate arm initializers. The new focused CTest
`air_c23_inner_mem2reg` compares repeated dynamic lifetimes and fallback cases
against GCC; `-fverbose-asm` reports the number of promoted nonentry homes.

## Scalar xxHash experiment on e034da7

Upstream xxHash e626a72, x86-64, scalar/SWAR forced. A debugger trace found
the same inlined helper's counter in three callers. Turning on this option
promotes one additional local in each. The O2 typed CIR dump is byte-identical.
The downstream AIR SSA summary reports zero folds/dead instructions in these
three functions both ways; there is no evidence this is a new constant fold.

| O2 caller | Native bytes (off → on) | Static RBP/RSP memory references |
|---|---:|---:|
| XXH3_accumulate_scalar | 305 → 272 | 13 → 9 |
| XXH3_hashLong_internal_loop | 623 → 568 | 44 → 37 |
| XXH3_digest_long | 624 → 603 | 38 → 34 |

On CPU12 of a Ryzen 7 7745HX, six balanced A/A/B groups on the 96 MiB × 8
workload reduced O2's timed hash interval from 870.46 to 752.70 ms
(median paired change −13.44%; same-binary A/A within 0.45%). Whole-process
user cycles changed −7.52% and retired instructions −9.69%; those counters
include harness setup. O2 compile time stayed within same-binary noise.
Outputs for 24,606 size/offset/seed combinations, both XXH3-64 and XXH3-128,
matched GCC at O2 and O3. Five focused CTests passed. O3 runtime, SIMD,
other targets and whole-corpus speed were not measured in this experiment.
