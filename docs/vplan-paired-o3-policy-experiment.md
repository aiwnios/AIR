# O3 policy trial for guarded paired outer tiles

The true baseline is official AIR `9e2d4cb1fe7ae82ef4a469ea44b5a92430f5cf02`.
Ordinary O3 already selects five paired inner-loop VPlans in upstream
xxHash (scalar-source build) but selects no outer stripes. The existing
aggressive tier selects four outer tiles. Do not compare ordinary O3
against aggressive or assume the two-stripe path was already active.

The proposed narrowly scoped ordinary native SysV x86-64 O3 producer
requests the typed stripe-tile feature, respecting
`--no-air-x64-pair-tile` and its last-option precedence. No activation
in O2, non-AOT, FAST, debug, unwind, profile generation/use, LTO,
or legacy non-aggressive descriptors without an explicit typed request.
The separate aggressive keep-X selector remains unchanged. The existing
exact-tail and two-chunk experiments are both off.

The matched pair-lane contract recognizes structural properties, not
source names: exact 8 inner elements, 16-byte lanes, one matched paired
reduction recipe, five-block affine nest, private slot and effect proofs.
The four/two/one version checks complete disjoint nonwrapping destination,
data and key spans independently for both wide paths. The ordinary O3
low-count routing can use n-j without checking underflow again because
the matcher proved the outer header condition j<n, the preheader has
one predecessor, and the matched region cannot alter n or j on this edge.
One remaining stripe is sent directly to the original path before any
wide-span computation. Four-span overlap can go directly to the
independently checked two-span guard, because the four-count test has
already succeeded. The existing bounds and a 224-value additional
IR cap still apply. The scalar original is not cloned per candidate,
and all successful tiles rejoin one common original latch.

## Evidence at the original O3-policy trial

All 61 pristine O3 objects matched explicitly disabling the new
request. Activating the two-only and original hybrid paths changed only
xxhash.c. All 61 O2 and 61 existing aggressive-tier outputs still
matched their original byte hashes. All 33 O3 workload oracles
(stock/two/hybrid at 11 upstream workload configurations) matched GCC.
Each xxHash implementation passed 72,704 separate 64/128 output
comparisons against the independent namespaced GCC reference. The selector,
direct pair, counted-loop and exact-tail checks passed.

Benchmark: upstream xxHash e626a72bc2321cd320e953a0ccf1584cad60f363,
scalar build options as in bench/projects/run.py, x86-64 SSE2, ordinary
-O3. The 96 MiB driver ran eight seeded hashes. Within each set, both
identical baselines and both variants use matched kernel entry address
residues modulo 64, five repetitions across four addresses and rotated
measurement order. Hash-region-only PMU counters had no multiplexing.

| O3 bulk | Identical A/A | Two only | Original 4→2→1 |
|---|---:|---:|---:|
| Cycles | −0.10% | −37.04% (20/20) | −48.46% (20/20) |
| Hash-region wall | +1.12% | −32.17% (20/20) | −47.49% (20/20) |
| Retired instructions | 0.00% | −37.42% | −49.27% |
| Branches | 0.00% | −64.52% | −74.19% |

The original hybrid added a redundant count/range path for a final
single stripe. In 241-byte hashes, it retired slightly more instructions
than stock and was slower than two-only in the initial short sweep.
A low-count routing trial eliminates unnecessary range calculations
in this case. Whole-object .text bytes: 30,075 / 32,939 / 37,419 / 37,291
(stock / two / original hybrid / low-count hybrid). The long symbol
occupies 1,608 / 3,088 / 5,290 / 5,226 bytes. This is a material code-size
cost despite the dynamic-work savings. No shape name or source length
threshold is hard-coded.

| Input bytes | O3 stock | 2 only | Original hybrid | Low-count hybrid |
|---:|---:|---:|---:|---:|
| 241 | 543 | 528 | 550 | 492 |
| 257 | 666 | 504 | 425 | 419 |
| 321 | 789 | 687 | 619 | 566 |
| 385 | 912 | 663 | 595 | 578 |
| 449 | 1,035 | 846 | 789 | 725 |
| 513 | 1,158 | 822 | 664 | 652 |
| 769 | 1,650 | 1,140 | 903 | 885 |
| 1,024 | 2,019 | 1,482 | 1,267 | 1,191 |
| 1,025 | 2,285 | 1,507 | 1,257 | 1,233 |
| 4,096 | 8,352 | 5,445 | 4,480 | 4,332 |
| 65,536 | 135,012 | 84,705 | 68,740 | 67,152 |
| 1,048,576 | 2,161,572 | 1,352,865 | 1,096,900 | 1,072,272 |

These are exact Callgrind instructions in the seeded long kernel, not whole-call timings. At 1 MiB, the low-count hybrid executes 64,595 frame-memory references (stock 60,425; two 78,977), 32,775 branches (stock 126,965), and the unchanged packed multiply count. Frame references do not imply spills.

Repeating the 61-TU census after the low-count change yields 305 comparisons across ordinary O3 explicit veto/two/low-count hybrid, O2, and aggressive O3. Only xxhash.c O3 hybrid changes from the preceding trial. Repeated direct counted/paired gates and 72,704 GCC comparisons for this changed object passed.
## Final native short/medium and bulk checks

The expanded native input-size sweep measures 32 MiB worth of hashes per
measurement, with 17 length/offset combinations and five rotated A/A/2/old
hybrid/low-count measurements. All 425 digests match independent GCC
and kernel entry PC residues match. A previous 32 MiB run accidentally
mapped the route arm to the baseline; it was discarded entirely, the
mapping corrected, and distinct executable hashes verified before rerun.
The 64- and 240-byte control cases execute unchanged work. Relative cycle
medians for the successful sweep:

| Bytes | Offset | A/A | Two vs stock | Route vs stock | Route vs two | Route instructions vs stock |
|---:|---:|---:|---:|---:|---:|---:|
| 64 | 0 | -5.74% | -4.64% | -0.66% | +3.26% | +0.00% |
| 240 | 0 | +1.31% | -0.77% | -1.82% | -0.91% | -0.00% |
| 241 | 0 | +0.14% | -1.72% | -2.92% | -0.87% | -4.28% |
| 241 | 3 | +2.25% | +3.46% | -0.85% | -3.31% | -4.28% |
| 257 | 7 | -3.00% | -7.52% | -11.32% | -4.68% | -18.80% |
| 321 | 0 | +0.66% | -3.22% | -18.42% | -16.26% | -15.52% |
| 385 | 0 | -1.79% | -11.89% | -15.94% | -4.05% | -21.41% |
| 385 | 7 | -2.22% | -14.69% | -19.94% | -5.95% | -21.41% |
| 449 | 31 | -1.12% | -6.38% | -15.03% | -10.49% | -18.42% |
| 513 | 0 | -0.44% | -12.95% | -19.26% | -10.95% | -28.02% |
| 513 | 3 | +5.22% | -17.11% | -23.56% | -10.29% | -28.02% |
| 769 | 7 | -1.85% | -19.86% | -31.08% | -13.57% | -33.29% |
| 1024 | 0 | +0.61% | -14.07% | -27.29% | -15.12% | -31.05% |
| 1025 | 31 | -1.42% | -26.99% | -30.93% | -8.49% | -35.87% |
| 4096 | 0 | +3.39% | -28.35% | -36.23% | -11.00% | -44.67% |
| 4096 | 3 | +6.94% | -27.37% | -43.81% | -17.07% | -44.67% |
| 65536 | 7 | +0.64% | -38.22% | -50.32% | -21.54% | -50.02% |

The low-count version is the preferable ordinary O3 shape: every changed
length has lower median cycles than both stock and two-only. In the 241B
cases these cycle reductions are modest; independent instruction counts
show the old route regression fixed. The tiny path below 241B is not
transformed. Do not claim a general compiler performance increase.

The final bulk check repeated twelve rotations (three × four PC residues)
with all five variants. The new route reduced cycles 49.61% vs original
O3 (12/12) and 20.48% vs two-only (11/12); instruction count fell 50.40%
vs stock in all twelve. The identical A/A cycle change was −0.80%.
Compared with the original already-wide hybrid, the new route reduces
retired work 2.24% (12/12), cycles 3.68% (9/12). Hash-region wall fell
51.83% vs stock (12/12), but A/A region wall was −9.73%; emphasize PMU.
Median sibling occupancy was about 69% for the bulk run and 67% for
the final short run; these are not isolated idle-host throughput figures.

## Compile cost

Three rotated A/A/two/low-count rounds over the full 61-TU corpus, 732
compilations, pinned CPU12 with shared lock. Pooling matched per-TU
percentage deltas: CPU A/A −0.80%, two-only +0.36%, low-count −0.46%;
wall A/A +0.03%, low-count +0.09%. Per-round summed CPU deltas for
low-count: −1.01%, −2.97%, +4.65%, while total A/A deltas were −6.14%,
+28.58%, +17.71%; the heavy SQLite translation dominates noisy totals.
Median unrelated sibling occupancy was 80%. No extra compile work
detectable above A/A, but do not claim a compile speedup or a rigorous
idle-host overhead bound.

The O3 default respects the existing explicit selector veto and leaves
-O2 and -O3-aggressive byte-identical across the entire corpus. Only
the narrow fixed-recipe outer transform is admitted. No application
names or speculative semantic assumptions are used. Existing aggressive
experiments remain separate.

## Exact independent correctness gate

The O3 candidate and timing documentation were exported directly on top
of 9e2d4cb1 as frozen commit
5711a2d359eb7b3ae07590a28ee59f5e24a4afd8. This independent export excludes
the exact-tail / straight-line loop experiments. The official strict
self-host gate used Release CMake/GCC stage 0, explicit -O3, two workers:
56/56 directly produced native TUs at each of stages 1–3, all nine
native-smoke/driver/preprocessor checks pass, and all 59 stage2/3
object/archive/compiler digests match. Both self-hosted stage2 and
stage3 independently compiled upstream xxHash using the new default
and selected four stripes with the two-stripe residue at all four
admitted sites. Their output object SHA256
3f11d0e84a6c1ec5895b51b254c7a3fcbd092c03b3c2b2d192328473fd22cd38
matches the GCC-hosted candidate used in all timing measurements.
Each self-hosted object passed the 72,704-result independent GCC oracle.

Whole CTest on the same frozen Release stage0, two workers: 574 passed,
3 expected skips (s390x direct_call, s390x odd_literal, AIRDB REPL),
0 failed, 577 registered; wall 643.96 seconds on the contended host.
To avoid a redundant host backend rebuild, ordinary tests link the
exact production static archive (AIR_TEST_SHARED_LIBAIR=OFF,
AIR_BUILD_TESTS=ON, AIR_USE_MIMALLOC=OFF as in the bootstrap gate).
An independent default-shared configure and static configure have
identical 577 registered test IDs/order and skip/failure properties;
the actual frozen test registration matches both. The stage0 aircc,
airc23-fe, libair archive and generated-header hashes were verified
before/after test configuration; the three production binaries/archive
still matched after the full test build and execution.

No broad default at O2, aggressive behavior unchanged; the evidence
supports only the narrow proven O3 outer-tile request.

## Combined integration gate

The signed O3 code commit preserves tree
`95a7e5ac3cc966a479adcab192b11bc31847097d`, based on scratch-only main
`8f73e553`. The only code delta versus the frozen O3 gate is the renamer
scratch header. Both complete GCC depfiles and exact stage3 AIRcc `-M`
outputs for the 56 production TUs identify only `x64_sysv.c` and `risc.c`
as consumers. The two were rebuilt from the combined source with the
fixed-point stage3 compiler and audited integrated-object wrapper; the 54
unaffected stage3 objects were reused after hash verification, and the
production archive and both drivers relinked with the audited linker.
Combined AIRcc SHA256:
`6d89002caa23b75d14088fd7f2f16a59d569eb26525e688df4ed399243e8fbed`.

All 244/244 real native objects matched the frozen route candidate byte
for byte: 61 each at O3 default, explicit veto, O2 and O3-aggressive.
Four-stripe admission counts also matched. Independent GCC xxHash result
checks passed 72,704 comparisons in each of default O3, veto and O2.
All 16 focused regressions passed against the combined compiler/archive.
This targeted combined gate supplements the independent full CTest and
strict self-host gates; it is not a second full-suite run or a new timing
measurement.
