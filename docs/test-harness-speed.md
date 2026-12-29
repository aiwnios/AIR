# Test harness speedups

Only test harnesses and the inspector's CTest timeout changed. The actual compiler, target libraries, ABI and production flags are unchanged.

- The AIRRules inspector executes 158 repeated draft mutation invocations in process through the same generator entry point. The first per family, all positive checks, cross-seed/path checks and CLI diagnostics still execute as independent subprocesses. All 235 original invocations matched exit status and diagnostics; CLI launches fell from 235 to 77.
- The independent Posit oracle uses decoder-derived exact power anchors, checks the integer bracket and falls back to binary search; exact quotient/remainder and widened midpoint comparisons preserve ties-to-even. The old and new streams match all 416,160 default and 332,448 tier vectors byte-for-byte, plus 26,376 additional boundaries/ties/general rational comparisons. The arithmetic harness reuses its invariant GCC runner and expected vectors, separately executing both optimization tiers and retaining ABI/archive/DSO routes. No expected values come from the compiler under test.
- Cross-allocator tests retain all 64 distinct AIRcc invocations (76 before deduplication), every trace check and all nine distinct executable byte/output results, including the GCC oracle. GCC invocations decrease 69 to 11 and executions 68 to 9.
- Native smoke retains an original standalone executable per affected language matrix and independently compiles each other source/flag case with its original flags. The 44 audited pure cases require exactly one defined global main, no undefined symbols or runtime initialization/TLS sections. Their independently compiled entries share a normal final link and each executes in a fresh process. Linker-, ABI-, ELF-, diagnostic- and freestanding-specific tests keep their original standalone paths. Invariant GCC host objects are also reused.

## Combined validation

Exact test source tree 6c8d9ee6cdaef072a23ca00e79f135dff4da3e2a (validation revision 169efc389a04d5dc0af93791843221417707d6f1), based on main fd515f76. Fresh CMake test configuration and byte-identical copies of previously validated compiler/test executables, static archives, shared test library and generated headers. All 574 original test IDs retained; 571 passed, 3 skipped (same IDs), 0 failed. No JDK. Two-job full CTest wall time 339.84 → 297.16 seconds (one full-suite observation, about 12.6% lower).

| Target | Previous CTest wall s | New CTest wall s |
|---|---:|---:|
| Rewrite inspector | 51.41 | 17.48 |
| Posit arithmetic | 32.11 | 5.25 |
| Posit oracle | 28.38 | 5.91 |
| Native frontend smoke | 23.99 | 24.13 |
| Cross alloc | 17.35 | 11.15 |

Additional serialized, isolated CPU12 checks: three matched inspector rounds 51.45→17.57s CPU (65.95% less, A/A 0.155%); three cross alloc rounds 17.37→11.15s CPU (35.75% less, A/A 0.058%). Initial isolated posit oracle and arithmetic tests 28.32→5.73s and 31.51→5.07s CPU, respectively; exact vector coverage confirmed and subsequent core pairs replicate approximately 80% reduction. Native smoke first matched triplet 23.93/23.65s A/A vs 21.90s candidate CPU (about 7.9% lower than mean controls); full-suite difference is effectively flat and should not be treated as a measured suite-wide speedup for that test alone. Separate further repetitions are not part of this publication gate.
