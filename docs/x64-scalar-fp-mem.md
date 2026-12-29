# Scalar floating-point memory operands on x86-64

Native SysV C AOT builds use the scalar selector at `-O3` and
`-O3-aggressive`. Use `--no-air-x64-scalar-fp-mem` for a diagnostic control.
The request uses typed feature ID 37. Lower tiers, FAST scheduling, JIT, explicit ABI profiles,
debug and asynchronous unwind emission, PGO, LTO, assembly and vector
functions retain their existing paths.

## What makes a fold legal

The x64 emitter checks the selected machine source. Arithmetic uses the
right operand. UCOMIS uses the operand dictated by the predicate after
normalizing less-than and less-or-equal. Square root and precision
conversion read their original source width. Float-to-integer retains the
existing widening step. A non-NaN left literal can use the literal pool
on addition or multiplication. No reassociation or contraction is involved.

* A direct load must have the exact nonvolatile FP width. A frame access
  promoted to a register cannot read stale memory. The sole consumer must
  be within six positions in the same block. Only holes and independent
  XMM register copies may intervene. Segment moves, stores, calls, atomic
  operations and other computations stop the search.
* Under unified SSA residency, check the defining object and selected
  reads before suppressing a load. An exported home, another view, an
  edge read or a coalesced definition can require the original write.
  Query the physical base and index at the load. Their SSA views can
  expire there. The intervening instruction checks prove the registers
  still contain those bits at the memory operand. A left spill reload
  uses the private frame. Materializing a literal must spare the address.
* In the global scan, a stack variable read can reuse an XMM copy left by
  a store. A recovered read stays explicit so subsequent reads can use
  its destination. A potentially folded read invalidates that destination
  in the recovery table.
* A spilled source uses its private slot at the consumer after segment
  transfers. The instruction reads the low four or eight bytes. A folded
  reload still reads memory.

Selection follows allocation. It adds no allocation attempt, frame word,
IR pass or extra code generation. The existing SSA allocator already
prices copy and phi endpoints. This change leaves those choices alone.

Run `ctest -R '^air_c23_scalar_fp_mem$' --output-on-failure` in a hosted
test build. The test checks SSE and AVX encodings, opt-outs, bit patterns,
MXCSR flags, a multi-entry SSA loop, aliasing stores, a mutating call,
volatile reads and an atomic double against separate controls.

## Measurements on December 29, 2026

Branch `codex/ssa-scalar-fp-ecde31b1` starts at
`ecde31b1d15f42e62a3edb4f90d62f35abe76fab`, verified against origin/main
before editing. A later remote check showed
`09d7f4c262f4ab0d267f91d8f5f081d352ae5125`. All results here use the
original pin. Release AIRcc SHA-256 prefixes are `9cc477553052` for the
pin and `1e9ed499179f` for the candidate. Raw logs, matched binaries,
pins, runner and test receipts are under
`~/workspace/air-bench/runs/ssa-scalar-fp-ecde31b1-b5eb/`.

### Emitted code at O3

The table compares the pinned default with the candidate default.
An unchanged count appears once. GNU objdump counts are static across
90 objects, including the core C harnesses. Text includes local pools
and alignment. MOV loads count AT&T memory sources, XMM moves count
register MOVs involving an XMM, and stack columns use rbp/rsp addressing.
Those columns include locals and arguments. Spill slots come from a
separate AIR_OPT_REPORT build that reproduced the timed object hashes.
Memory operations include scalar comparisons, arithmetic, square root
and precision conversions. They can still generate load traffic.

| Project | Text bytes | MOV loads | XMM loads | XMM moves | Stack MOV loads to XMM | Stack MOV stores from XMM | FP memory ops | Spill slots |
|---|---:|---:|---:|---:|---:|---:|---:|---:|
| box2d | 376285 → 370623 | 18306 → 17407 | 8549 → 7650 | 3937 → 3665 | 4313 → 3835 | 3915 | 0 → 1173 | 922 |
| kissfft | 6336 → 6243 | 246 → 233 | 144 → 131 | 85 → 77 | 16 → 15 | 13 | 0 → 21 | 9 |
| minimp3 | 29747 → 29247 | 900 → 851 | 253 → 204 | 222 → 156 | 28 → 26 | 28 | 0 → 115 | 31 |
| lua | 263532 → 263436 | 9849 → 9837 | 352 → 340 | 180 → 161 | 207 → 197 | 247 | 0 → 31 | 674 |
| sqlite | 1159101 → 1158697 | 54045 → 54017 | 637 → 609 | 335 → 280 | 162 → 144 | 273 | 0 → 85 | 2339 |
| xxhash | 30920 → 30916 | 1236 → 1235 | 136 → 135 | 3 → 2 | 33 → 32 | 47 | 0 → 2 | 118 |
| zlib | 67169 → 67165 | 3100 → 3099 | 20 → 19 | 5 → 4 | 2 → 1 | 2 | 0 → 2 | 71 |
| cjson | 24880 → 24844 | 772 → 768 | 87 → 83 | 39 → 34 | 37 → 34 | 39 | 0 → 9 | 41 |
| Total | 1957970 → 1951171 | 88454 → 87447 | 10178 → 9171 | 4806 → 4379 | 4798 → 4284 | 4564 | 0 → 1438 | 4205 |

The pin with the old option explicitly enabled already had 9,191 XMM
loads, 4,377 register moves involving XMM and 1,421 FP memory operations.
Relative to that control, the candidate saves another 154 text bytes
and 20 standalone loads at the cost of two register moves. Eleven new
memory subtractions appear in Box2D's b2RotateNodes. Lua's luaV_equalobj
and SQLite's sqlite3VdbeRecordCompareWithSkip each fold a comparison.
Seven of 90 objects change against that control.

### Timing

On a Ryzen 7 7745HX, the driver used pinned air-bench sources and the
tracked project specifications, inputs and GCC checks, including the four
fixed Box2D oracles. Box2D uses AVX2. The other projects use the default
ISA. All arms disable contraction. Timing ran serially on CPU 12 under
`/tmp/air-bench-timing.lock`. Concurrent builds and tests in this lane excluded CPUs 12
and 13 during timing. Concurrent system load and frequency were uncontrolled.

Each triple is the median for baseline A, independent baseline AA and
candidate C. Three rotated builds per arm produced identical A/AA object
hashes. Times sum per-TU compiler processes, excluding links. RSS is the
maximum per-TU peak. The 32-byte alignment control used
`-falign-functions=32` on all AIR arms.

| O3 project | Compile CPU ms | Compile wall ms | RSS KiB |
|---|---:|---:|---:|
| box2d | 1246.0 / 1254.7 / 1252.2 | 1258.0 / 1266.2 / 1264.3 | 68992 / 69244 / 69396 |
| kissfft | 75.8 / 76.5 / 75.6 | 76.5 / 77.2 / 76.3 | 17920 / 17932 / 17924 |
| minimp3 | 110.2 / 109.1 / 109.0 | 110.8 / 109.8 / 109.7 | 22224 / 22172 / 22140 |
| lua | 1257.3 / 1276.2 / 1280.0 | 1269.0 / 1287.9 / 1291.5 | 50868 / 50928 / 50856 |
| sqlite | 2755.3 / 2774.0 / 2767.0 | 2756.7 / 2775.4 / 2768.3 | 150600 / 150648 / 150676 |
| xxhash | 106.6 / 107.2 / 107.2 | 107.3 / 107.8 / 107.9 | 20344 / 20224 / 20444 |
| zlib | 385.4 / 389.5 / 389.5 | 389.8 / 393.7 / 393.8 | 24272 / 24288 / 24236 |
| cjson | 109.7 / 109.1 / 107.7 | 110.5 / 109.7 / 108.4 | 20000 / 19948 / 20004 |

Runtime uses each workload's internal wall timer after one warmup, with
five shuffled rounds per arm, seven for minimp3. AA measures its change
from A. C compares with the mean of the two baseline medians. Negative
values are faster. The last two columns repeat the comparison with
32-byte alignment.

| Workload | O3 ms A / AA / C | AA | C | Aligned AA | Aligned C |
|---|---:|---:|---:|---:|---:|
| Box2D large | 168.99 / 167.62 / 166.18 | -0.81% | -1.26% | -0.09% | -0.15% |
| Box2D many | 652.42 / 650.45 / 662.08 | -0.30% | +1.63% | +0.49% | -0.37% |
| Box2D joints | 149.15 / 150.10 / 145.07 | +0.64% | -3.05% | -1.18% | -1.97% |
| Box2D queries | 126.02 / 125.77 / 125.61 | -0.20% | -0.22% | +1.87% | -0.33% |
| kissfft | 459.44 / 455.18 / 455.54 | -0.93% | -0.39% | -1.57% | -1.47% |
| lua | 1255.96 / 1251.87 / 1271.32 | -0.33% | +1.39% | -1.40% | +0.33% |
| xxhash | 231.72 / 236.30 / 234.03 | +1.97% | +0.01% | -0.87% | -0.66% |
| zlib | 835.80 / 839.47 / 850.59 | +0.44% | +1.55% | -0.43% | -0.17% |
| cjson | 576.21 / 581.28 / 577.76 | +0.88% | -0.17% | -0.67% | -3.54% |
| sqlite-scan | 330.91 / 329.41 / 334.43 | -0.45% | +1.29% | -0.21% | -1.65% |
| sqlite-index | 615.47 / 606.94 / 607.33 | -1.38% | -0.63% | +0.38% | -0.11% |
| minimp3 | 527.60 / 527.47 / 499.57 | -0.02% | -5.30% | +1.08% | -5.58% |

### Decision and limits

Keep folding at O3. The minimp3 gain survived both alignment choices and
a separate nine-round check linking every decoder to A's driver object
(−5.73% default, −5.00% aligned). The decoder object matches the pin with
folding explicitly enabled. This gain comes from the O3 policy change.
Box2D joints also improved in both layouts. The many-pyramids and SQLite
scan deltas changed sign with alignment. Lua was slower by 1.39% at
default alignment and 0.33% aligned. In xxHash and zlib only the benchmark
driver changed. These short runs support no general throughput claim.

At aligned O3-aggressive the pin already folds. The candidate reduced
Box2D text from 377,455 to 377,317 bytes. Scene times ranged from −1.46%
to +0.23%. The kissfft and minimp3 objects were identical across revisions
at this tier, yet their medians moved +1.06% and −1.32%. The incremental
SSA change has a measurable instruction-count benefit and an unresolved
runtime effect. No separate copy or phi affinity change was made.

### Correctness checks

* For each of O2 and O3 with FAST, all 90 objects matched the same
  mode on the pin byte for byte. O3 with folding disabled also matched
  the pin’s O3 default on all 90 objects.
* The focused AIRcc test requires both multi-entry functions to use SSA.
  All 72 indexed subtractions fold in the single-use loop and none in the
  loop that exports the loaded value. The pin with aggressive folding
  emitted 72 separate loads in the single-use loop. GCC supplied the
  independent reference for 1,024 inputs across four rounding modes per
  ISA. A separate 24-function alias and call pressure test matched GCC
  at O3 and O3-aggressive under SSE and AVX.
* The residency campaign matched 8,192 GCC rows over 32 allocated functions
  per tier at O2, O3 and O3-aggressive. All 264 ABI differential checks
  passed. The native project gate passed ten projects (61 audited objects)
  and TinyCC's upstream tests using the Release driver.
* Full non-JDK CTest ran 575 tests with 570 passes, three skips
  (two s390x cases and the airdb REPL) and two assertion failures.
  Both reproduced with the pin's library and the same harness objects,
  and independently with the pinned sources at O3. air_descriptor_init
  rejects the target-feature validation result at line 95 and
  air_vectorize_counted expects q > 0 at line 1626. AIRcc and its
  libraries used CMake Release. Standalone test_* executable sources
  used O0 for build time. The compiler hashes stayed unchanged.
* The run used one Linux x86-64 host. It did not cover a full self-host
  bootstrap, JDK tests or integration with the later remote revision.

## Combined integration verification

The scalar floating-point change and shared-SSA loop forwarding were
independently replayed on official main
`fc9bbe74fe6043bf3ca077a3db9b9307957c6dcd` (tested source tree
`d3d2529556534ad4328b3164d328317395874e5f`). A full Release build with
standalone assertion-enabled test harnesses passed 569 non-JDK CTests;
three skipped, and two (descriptor unknown feature bit and counted
vectorizer assertion) also abort on the exact unmodified main.
The strict native bootstrap linked all 56 TUs at each of stages 1–3,
with 59/59 stage-2/stage-3 digests identical and the nine native
smoke/driver/preprocessor checks passing. All eleven pinned upstream
project gates, including TinyCC's upstream make test, and 264/264
ABI differential checks passed. Both O3 and O3-aggressive matched GCC
for all eleven core benchmark workloads on both baseline and candidate.

Fresh CPU12 runtime pairs on the Ryzen 7 7745HX used identical GCC-built
minimp3 harness objects, GCC-matched output and randomized independent
A/A controls; seven paired measurements per layout. Internal elapsed
time improved 5.65% (A/A -0.02%) at ordinary O3, and 5.86% (A/A +0.006%)
with 32-byte function alignment, winning 7/7 rounds in both layouts.
This is a workload result, not a general compile-time or whole-suite
speed claim.

The tracked loop-forward harness at O3-aggressive used pinned zlib
`51b7f2abdade71cd9bb0e7a373ef2610ec6f9daf` and GCC checksum oracles.
Median paired elapsed deltas versus baseline:

| Workload | A/A | Combined | Wins |
| --- | ---: | ---: | ---: |
| 19-symbol construct | -0.11% | -11.54% | 7/7 |
| 288-symbol construct | +0.04% | -0.62% | 7/7 |
| 48-byte payload decode | -0.41% | -1.96% | 7/7 |
| 4096-byte payload decode | -0.22% | -0.14% | 5/7 |

The final decode result is effectively flat. The low-risk retained
forwarding optimization has narrow benefits; loop-cache was rejected
because of SQLite regressions. No broad runtime improvement is inferred.
