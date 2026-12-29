# C23 scoped local promotion: skip unconsumed liveness

Base `0d182e3a8bc719050c435356e66d70856c37baae`.
This patch does not change the local storage representation, escape analysis,
must-definition rules or the ABI.

The scoped mem2reg planner first records type/definition/read facts and a
candidate mask. The read and cross-block admission filters only clear
candidate bits. The subsequent reachability/must-definition walk also only
clears candidates; it never creates any. Move the former filters before
either CFG fixed point, so a function with no remaining candidate can free
its existing scratch immediately. Keep the special verified-entry cohort's
own cross-block admission rule, and do not filter it by the ordinary inner-home
rules. For a nonempty cohort, retain the original forward must-def proof.

The backward worklist and the following reverse instruction walk compute one
piece of information used by this planner: which private locals are live
across a call. It is consumed by the ordinary MS ABI call-live veto and by
the large-dispatch profitability selector. Ordinary relaxed-call functions
without dispatch admission never consult this result. Skip both backward
walks there. They are still performed for exactly the consumers that need
them. The old liveness convergence cap remains for those consumers; it no
longer vetoes a proven private local just because an otherwise unused
analysis did not converge within its budget. The immutable-store and inner
lifetime proofs still consume the same forward facts.

Regression cases in the production planner's wrapped-scratch unit exercise
SysV and MS ABI call-live slots with and without a call, plus a no-cross-block
local in a multiple-block function. They retain the existing tests for
fault-injected scratch allocation, verified entry cohort, 64-slot boundaries,
large switch edges, bypassing initialization and immutable homes.

## Matched release measurement

Same 183 real TUs and native integrated driver as the independent admission
gates experiment: Git40, CPython16, GNU libiberty65, historical AIR selfhost56,
SQLite/Lua/zlib/xxhash/minimp3/cJSON. Randomized A/AA/B triplets in two full
rounds, CPU12, serialized timing lock, fixed source date epoch. The independent
candidate changes only the scoped planner and the test, not the wide/sret
admission gates. All **366/366 sequential triplets** (1,098 compiler
invocations) produced the identical object bytes. Some selfhost sources
occur twice with different compile flags; do not aggregate those as one TU.

| Corpus | Median CPU delta | Median wall delta |
|---|---:|---:|
| Git | −0.418% | −0.413% |
| CPython | −0.422% | −0.400% |
| libiberty | −0.103% | −0.107% |
| Historical AIR selfhost | −0.434% | −0.435% |
| Six library TUs | −0.573% | −0.573% |
| All 183 TUs | −0.429% | −0.425% |

Total CPU rounds −0.395%, −0.462%; matched A/A +0.056%, +0.058%.
Peak process RSS median +0.056%, no memory improvement claimed. Object
identity excludes a generated-code speedup on this corpus. The separate
admission-gate results do not prove additive gains until combined and timed.

Receipts: `~/workspace/air-bench/runs/cir-hotpaths-0d182e3a`;
`scoped-timing.jsonl`, `scoped-unit.log`, `scoped-liveness.patch`,
`run.py`, `build.py`. The candidate compiler SHA-256 is
`244061a0957109467af85e8108f7b493174794f7a6550a57aa67e85ca5ddc630`.
