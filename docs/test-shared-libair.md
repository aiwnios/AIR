# Build-tree test library

On native Linux, ordinary AIR tests now link a private shared library constructed from the same sources and target configuration as static libair. No shared library is installed. AIR::air, host compiler tools, performance benchmarks, and the five tests using linker allocation wrappers continue to use the static archive. Static remains the default on other systems, cross builds and E2K; native developers can use `-DAIR_TEST_SHARED_LIBAIR=OFF` for static test linkage. A tests-disabled build creates no test DSO. This intentionally compiles a separate PIC copy rather than changing the code or linkage of production libair.

Measured on a fresh Release Ninja build on Linux x86-64, compared with the same SSA-cleanup tree before shared linkage (0facba5c):

| Artifact | Before (bytes) | After (bytes) |
|---|---:|---:|
| 175 test and benchmark executables | 613,591,904 | 66,977,800 |
| Test shared library | 0 | 6,095,800 |
| Additional PIC objects | 0 | 7,182,680 |
| Net bytes saved | | 533,335,624 |

135 executables depend on the test DSO; the other 40 are static or do not use libair. The complete tested build directory was approximately 706 MiB before and 181 MiB after. These are storage measurements, not a claim about compiler runtime or compile-time speed. The extra PIC compilation is deliberate; incremental changes relink one shared object rather than every ordinary test.

## Combined cleanup gate

The exact code and test tree 6208ed21a303546282410a2715b2b1fc0b59280d (local validation revision 296180455130e51d023bc8b53629e6ce25c50d9b) combines SSA policy cleanup, the inherited fixture fixes, shared test linkage, and AST-deduplication changes. A full Release build completed 599/599 steps, CTest 571 passed / 3 skipped / 0 failed (339.84 seconds, two jobs). All 348 real C translation-unit/tier object comparisons against main 0d8f1423 were byte-identical. Strict native self-host compiled 56/56 TUs in each of stages 1–3, with zero stage-2/stage-3 digest differences. Static opt-out and tests-disabled configurations, installed CMake exports, DSO dependencies and allocation-wrapper exemptions were checked separately. No JDK tests or unrelated benchmark experiments are included.
