# In-place SSA affected-user rewriting experiment

Independent exact-base experiment at `9e2d4cb1fe7ae82ef4a469ea44b5a92430f5cf02`. Opt in to native x64 scalar SSA with `AIR_EXPERIMENT_SSA_FIXEDPOINT`; `AIR_NO_SSA_FIXEDPOINT` is the run-time veto in such a build. Not a replacement intermediate representation.

## Why this location

AIR's normal block-local canonicalization runs before its optional cross-block dominance renaming. Renaming yields typed stable IDs with canonical roots for VGET/VSET/copy and explicit phi edge inputs. Ordinary native allocation collapses trivial phi inputs after pruning; it need not reconsider the scheduled arithmetic consumers of those now-equal SSA roots. A separate global SSA rebuild or generic GVN pass would duplicate existing machinery.

Instead `air_cross_fixedpoint` runs after renaming, before `air_cross_prune`, before LICM and machine allocation. The AIR instructions are immutable, and the same value and phi tables retain their stable IDs. Only the canonical-root relationship changes. A full-width integer pure result can alias a value already computed when its operation is an identity, annihilator, or idempotent on the renamed inputs. An explicit phi can alias a single strictly dominating root if every incoming non-self root agrees. The first actionable seed admits the worklist; if no seed exists no reverse-use graph is allocated. Reverse users are linked by current canonical root. Each successful union deletes one root permanently, splicing all affected candidate links onto its survivor and enqueuing only changed users. The bounded queue deduplicates entries; edge scans are charged to finite fuel and phi fan-in is at most eight. On exhaustion valid unions remain; no rollback or global analysis rerun is necessary.

All root references and phi input roots are normalized before the ordinary effect-root sweep. Effects, calls, phi predecessor edge identity, CFG/dominance, source hints and block-labels are unchanged. Congruence numbering/PRE and metadata-sensitive debug/CFI modes are vetoed rather than invalidating partially understood tables. The ordinary prune preserves observable calls, memory/trap roots, and terminators; no guessed alias or memory fact. I64/U64 exact type equality only. No FP, shifts, width coercion, vector values, implicit zero, symbolic immediates, side-effecting or flagged operations. Computed goto and SIMD requests are excluded.

## Direct loop closure and legality

The focused fixture builds actual AIR SSA and uses native prepare/transport, then interprets the lowered graph against its original semantics. The positive recurrence `p=(p&p)*1` and exit `p|0` yields four worklist merges including one phi in eight visits. The formerly loop-carried p has one incoming initial argument and its own backedge after the arithmetic rewrite. Both early exit and later body aliases resolve to the entry definition; the phi count drops 2→1 (the loop counter remains). The changed recurrence `p=(p&p)+1` retains both phis and changes the result each trip. All 960 executions (four on/off/positive/negative modes ×15 trip counts ×16 input patterns) matched. Tested exact unsigned and signed word identities; mixed signedness, U32, F64, symbolic constants, nonzero aux, shifts, LOAD/STORE refused. A separate real SSA fixture's discarded load result is eliminated by multiply-by-zero, but the load is still an effect-root.

Raw evidence, compiler/corpus scripts and focused test receipts: `~/workspace/air-bench/runs/ssa-fixedpoint-native-9e2d/`. No compile or runtime improvement is inferred from this focused correctness fixture.

## Whole-corpus results

Control and candidate are the same verified Release GCC native driver and front-end objects; only the candidate x64_sysv backend object was rebuilt with the experimental define. A compiler SHA-256 `13ff30840bbaf2214f42524e688a9516ff587b6d8ee621409788a7a62338aff8`, B compiler SHA-256 `0d3974d7f912b8c69b68861c68113381711fc58af088cd869165c519749e2a61`. Source and compile arguments are the pinned 160-unit manifest already used in the previous SSA experiment, with a consistent source-root rewrite for both compilers. Feature-veto control produces 160/160 bit-identical objects to A. B changes 38/160 native objects. All standard SQLite scan/index, Lua, zlib, and xxHash GCC oracles passed.

| Corpus | TUs | Root merges | Phi merges | Native code-byte delta | Reported static spill-slot delta |
|---|---:|---:|---:|---:|---:|
| AIR compiler | 55 | 22,164 | 0 | -79,144 | -7 |
| Git | 40 | 57 | 0 | -155 | 0 |
| CPython | 16 | 10 | 1 | +2 | 0 |
| SQLite | 2 | 25 | 1 | -40 | 0 |
| Lua | 33 | 0 | 0 | 0 | 0 |
| zlib | 12 | 0 | 0 | 0 | 0 |
| xxHash | 2 | 0 | 0 | 0 | 0 |

AIR's reported code bytes fell by about 0.522%, not a claim about whole-program text, dynamic instruction counts, or runtime. Some ordinary functions grew: `air_compile_copy` +71 bytes, +2 spill slots; `s390x_mem_reg` +105 bytes. The earlier narrow literal-phi experiment is absent.

Direct linked allocator interception in the candidate compiler measured 286 worklist admissions, making 1,144 malloc/calloc requests for 28,578,733 cumulative bytes. This includes the upper-bound reverse-edge reservation (2,293,933 edge records total; actual populated edges may be fewer), not RSS. Largest admitted graph 35,377 value IDs, largest reservation 73,199 edge records; no allocation on no-seed paths. There were 2,133 separately traced native frontend SSA requests (2,029 applied), distinct from graph attempts because the backend can retry. There were 22,256 successful merges and 43,342 worklist pops; 36 graph invocations had more visits than merges, demonstrating affected-user revisits. All 160 instrumented emitted objects matched their uninstrumented B counterparts. This is measured compiler work/heap churn, not a compile-time percentage. The candidate must demonstrate net performance rather than simply reducing static code bytes.

## Why generated AIR code changes much more

Exact disassembly of actual project objects:
- `x64i_edge_sort_impl`: 755 `sub reg,0` instructions disappear; native instructions 32,342→31,697, static stack-memory references 2,336→2,310. Reported code bytes 115,477→113,038.
- `x64g_spill_sort_impl`: also 755 subtract-zero disappear; instructions 32,413→31,773, stack-memory references 2,307→2,283, reported bytes 115,492→113,065.
- Parser `case_conversion`: all 1,446 subtract-zero instructions disappear, instructions 56,484→55,135. Code bytes 194,507→188,485.

These are repeated generated sorting-network or inlined diagnostic paths: several similar code templates across many branch alternatives. Each execution visits only a subset. More MOV instructions appear after the root/RA changes; do not infer a runtime percentage from the reduction. A native harness linked the actual `x64i_edge_sort` entry from the changed x64 object, not a synthetic sort implementation. At function entry addresses aligned to 0/16/32/48 modulo 256, five sizes (16,63,128,4096,65536), eight patterns per size (random, sorted, reverse, all equal, organ-pipe, few unique, adversarial alternating, sawtooth) all 160 aligned A:B pairs matched an exact GCC qsort reference. No valid timing sample was obtained for this round under the shared CPU12 + idle SMT13 policy; all tested admission windows were too busy. No speed claim.

The initial B worklist passed strict native self-host: 56/56 TUs at stages 1, 2 and 3, 59 stage2/3 digests byte-identical, and 9/9 smoke/driver/PP tests. Separate explicit GVN-on and PRE-on candidate-vs-stock controls each matched 49/49 objects. Those flags bypass the experiment instead of reusing stale congruence tables. `selfhost-B/report.json`, `air-dom-gvn.jsonl`, and `air-simple-pre.jsonl` contain the receipts.

## Dynamic work without an uncontended timing core

Host saturation precluded paired timing; separately, retired **user-mode instructions** and branches are measurable without claiming speed. `perf stat instructions:u,branches:u` required 100% counter running. The linked edge-sort program ran identical A/A/B inputs at all four matched function entry PCs, 16/63/4096 elements and eight patterns, totaling 96 comparison groups. A/A maximum instruction-count difference 0.00026%. In each affected pattern, all four PCs agreed:

| Workload | Median retired-instruction change |
|---|---:|
| 63-element organ-pipe | -1.210% |
| 63-element sawtooth | -1.217% |
| 4096-element organ-pipe | -0.032% |
| 4096-element sawtooth | -0.811% |

The remaining 20 pattern-size cases were effectively unchanged; no group regressed by >0.01% instructions. Maximum absolute branch delta 0.0016%. The count encompasses a common test driver, memcpy and validation (thus is not a per-instruction-of-sort-only count). This corroborates the path-specific benefit and demonstrates why the large static SUB reduction does not translate to proportionate dynamic work for every input. It deliberately omits cycles and timing.

## Compact follow-up, independent from scratch-numbering cleanup

Local commit `8df4628b` retains exactly the same rewrite order, root yields and fuel semantics. The initial candidate admission scan counts bounded arities and candidate IDs, allocating a single arena sized to the actual reverse-dependency shape. The head's high bit tracks ring membership; link indices are all bounded well below bit31. The queue is sized to candidate count, not all original values. No additional full graph walk. No storage is reserved for a value that is neither a candidate node nor an incoming dependency (except one dense reverse-head index per existing stable value ID).

On all 160 exact corpus TUs, compact C produces **160/160 native objects byte-identical to B** and identical per-function merge/phi/visit traces, including the code growth controls. C SHA-256 `33036619f238cdc6b49f1eb51f25257a0282fc7aabbb1c54ae6e57c0e6f29849`. All 286 worklists now use one allocation apiece instead of four; cumulatively 10,305,668 requested bytes vs 28,578,733 (**−63.94%**), and 576,417 reserved/used edges instead of 2,293,933 reserved. Largest arena 394,892 bytes, capacity 26,518 edges (previous largest reserved capacity 73,199). No RSS claim.

The sanitizer fixture also stresses an identity/late-idempotence chain over 4,096 stable IDs, including high-bit queue tracking and reverse-list splicing: 4,094 merges, 7,671 worklist pops, 8,188/8,188 edge capacity exactly populated. All surviving alias roots and previous native-loop/width/effect checks matched. This is separate code from the earlier sparse SSA renamer scratch allocation improvement now on main.

### Compiler work counter control for compact C

No uncontended CPU12/SMT13 timing window was available. A separately predeclared 12-TU subset (AIR 44/7/51/27/42/43, Git28, CPython1, SQLite0, Lua0, zlib3, xxHash0) uses matched A/AA/B/C user-mode retired instructions, perf counter 100% running. Each emitted object matched the corpus reference for that arm. Whole compiler aggregate counts:

| Arm | Instructions | Delta vs A/AA center |
|---|---:|---:|
| A | 24,568,306,566 | +0.0035% |
| AA | 24,566,609,311 | -0.0035% |
| B | 24,636,099,841 | +0.2794% |
| C | 24,636,427,837 | +0.2807% |

A/A relative difference −0.0069%, C/B +0.0013%. The compact implementation saves memory traffic, not retired compiler instructions in aggregate on this subset. Individual C changes vs A/AA center range from parser.c −0.591% to AIR 27.o +1.088%; SQLite +0.207%, x64_sysv TU +0.419%, Git28 +0.015%, zlib3 +0.167%. Arithmetic changes are exact code parity C:B; differences between B/C counters are compiler work/layout effects rather than a different target program. No wall, CPU, peak RSS, or broad runtime speedup claimed. Keep opt-in pending uncontended performance and further coverage, but the cheap in-place mechanism has real code-size and path-specific dynamic instruction benefits.

Joint compatibility: exact code/test patch applied cleanly to official `8f73e553a816b3966721350a0dd41da68172988f` (the independent production SSA renamer scratch cleanup). Direct header-level GCC ASan+UBSan build exercised both changes together: all 960 loop comparisons, legality and effect-root checks, plus 4096-ID queue stress passed. The library used for unrelated interpreter/layout helpers is the already verified stock build; this is a focused joint gate, not a jointly rebuilt native AIRcc or whole test suite. `joint-focused-san.log` records it. No push.

Compact C strict self-host completed successfully on the same frozen base, explicitly retaining the compact define at stages 1–3. Each generation verified 56/56 TUs and passed native smoke/driver/preprocessor; all 59 stage2/3 digests were identical. `selfhost-C/report.json` contains that independent gate. Host was heavily occupied throughout; elapsed time is not a performance measurement. The joint local staging commit `f9828c355d0372e210885912ad78842f1c761c39` applies the exact compact code/test delta atop signed scratch-only main. Keep the worklist opt-in; no promotion to an unmeasured optimization tier.

## Quiet-host O2 admission follow-up (Dec 30)

User closed PoE2 to permit proper timing. Exact frozen A and compact C compiler hashes matched the earlier receipts. Under the shared CPU12 lock and idle SMT13 policy, no new compiler builds, five shuffled complete A/A/C rounds ×160 TUs produced **2,400/2,400 objects matching their prior stock/candidate hashes**. Whole-corpus paired median CPU +0.297% (range −0.139…+0.383%, four of five slower), A/A median absolute difference 0.163%; wall +0.292% (A/A 0.338%). Median A/AA/C CPU 11.9076/11.8672/11.9178 sec; the paired result rather than ratio of separate medians is the reported delta. AIR corpus +0.336% CPU, Git +0.406%, CPython −0.054%, SQLite +0.405%; short unchanged-Lua/zlib/xxHash sets have control noise comparable to candidate differences. CPU13 stayed below 0.34% busy in each compile round. The earlier retired compiler instruction increase (~0.28%) thus corresponds to a small real compile cost, not a large slowdown.

Runtime matrix: five randomized replicates, all 24 sort size/pattern combinations with four aligned PCs for the four previously instruction-benefiting patterns and rotated PCs for controls; standard SQLite/Lua/zlib/xxHash oracles; additional JSONB conversion with matched jsonTranslateBlobToText entry PCs; mixed-build Git diff and pack; CPython repeated codegen compilation. **720/720 runtime rows completed with exact group output keys**; CPU13 0.32% busy aggregate. Git mixed build replaces all 40 corpus objects in a pre-existing compatible common build and recompiles the real shared gettext.c once due prior archive/corpus config mismatch; CPython mixed build replaces only affected Python/codegen.o in a common pre-existing build (posixmodule configuration differs, so it is excluded). These are not whole-program GCC-vs-AIR comparisons. Lua/zlib/xxHash and sort B binaries reused only after proving candidate C object parity.

| Workload | Paired median CPU delta | Median abs A/A | Wins |
|---|---:|---:|---:|
| SQLite scan | −1.23% | 2.98% | 5/5 |
| SQLite index | −1.97% | 1.39% | 4/5 |
| SQLite JSONB conversion (20 pairs) | −0.60% | 0.30% | 11/20 |
| Git diff (mixed) | +1.67% | 4.06% | 2/5 |
| Git pack (mixed) | **+3.79%** | **0.25%** | **0/5** |
| CPython codegen (mixed) | +0.07% | 1.06% | 2/5 |
| Sort 63 organ-pipe | −0.08% | 0.26% | 10/20 |
| Sort 63 sawtooth | −0.40% | 0.67% | 11/20 |
| Sort 4096 organ-pipe | +0.10% | 1.02% | 10/20 |
| Sort 4096 sawtooth | −0.15% | 1.15% | 12/20 |

Sort controls and byte-identical libraries show runtime variation of the same order. No robust dynamic throughput gain in the four sort paths despite earlier retired-instruction reductions. JSONB conversion is layout-sensitive even with changed function entry matched: CPU +1.129%, −1.282%, −1.417%, +3.054% at entry offsets 0/16/32/48 modulo256 (5 pairs each). Matching one entry does not guarantee all hot PCs.

### Isolating the Git pack slowdown

The robust fixed-layout Git pack regression had equal output; the only changed function in `builtin/pack-objects.o` is `find_deltas`, one SSA merge and 6 code bytes fewer (one ADD, MOV and XOR fewer in static disassembly). `try_delta`, `ll_find_deltas` and `prepare_pack` code-byte and spill-slot counts are unchanged. Re-link P, which replaces only pack-objects.o with C's object in the all-A hybrid. Re-link A/P/C with matched `try_delta` and `find_deltas` entry PCs modulo256. At each offset, 5 paired A/A/P/C groups with matching pack bytes; CPU13 0.42% busy. A/A median abs 0.12–0.32%.

| Matched entry offset | P CPU | Full C CPU | P user cycles | Full C user cycles |
|---|---:|---:|---:|---:|
| 0 | −0.42% | −3.54% | −0.34% | −3.95% |
| 16 | +3.59% | −0.90% | +3.88% | −1.54% |
| 32 | +1.70% | +4.89% | +0.97% | +5.62% |
| 48 | −4.55% | +0.29% | −5.04% | +0.19% |

Unmultiplexed `perf stat instructions:u,branches:u,cycles:u` 100% counter running (one independent A/A/P/C count per offset); retired instructions and branches agree to about 0.001%. `ll_find_deltas` moves by 16 bytes in P/C even with `try_delta` and `find_deltas` matched, and `create_delta` moves by 16 or 48. Cycles flip with layout despite the same dynamic work. This is a genuine regression in the original linked arrangement, **not evidence of slower generated arithmetic or more dynamic instructions**. An application-name veto would hide the symptom, not cure the generic layout issue; a blanket single-merge rejection is unsupported and could lose hot meaningful identities. No new backend modification or expensive rebuild was justified on these results.

**O2 admission disposition:** retain the compact rewrite opt-in. The code-size and dynamic-instruction gains are genuine, but measured runtime benefit is not robust and one concrete arrangement suffers a repeatable slowdown. O3/AOT may have a different budget or layout tradeoff, but must be measured independently rather than enabled sight unseen. Timing lock released to other lanes after isolation. No push. Evidence: `quiet-compile.jsonl`, `quiet-runtime.jsonl`, `quiet-git-isolate.jsonl`, `quiet-summary.jsonl`, `quiet-runtime-prep.log`, `timing-admission.jsonl`, harness scripts and exact compiler hashes under the original receipt directory.

## High-yield minimum-seed O2 trial (unbuilt follow-up)

A generic gate is preferable to app-name exclusions. The earlier C traces give a useful *upper-bound projection*, not an actual gate census: 282 unique observed hit functions, 286 invocation traces. Restricting observed final merge counts ≥2/4/8 gives 168/84/42 potentially retained functions, 22,140/21,930/21,711 of 22,256 merges, and −79,051/−78,445/−77,507 of −79,337 native code bytes when summing those original functions. Threshold 8 excludes the sparse hits in Git (31), SQLite (19), CPython (9), and both AIR growth controls `air_compile_copy` (2 merges) and `s390x_mem_reg` (3). It potentially retains 97.55% of observed merges and 97.69% of static byte reduction, concentrated in 42 AIR functions including generated sorts and case conversion. Final merge counts are **not a count of immediately provable seeds**, and actual admitted outputs may differ; even this projection is not a counterfactual code-size result.

Separate local branch `research/ssa-fixedpoint-high-yield-9e2d` implements `-DAIR_EXPERIMENT_SSA_FP_MIN_SEEDS=8` with the existing experimental fixedpoint define. The same candidate count pass saturates actual immediately provable seed count at 8 and does not allocate on rejection. Raised-minimum admission queries are read-only, before any root union or path compression; the old min1 mode is preserved. No new graph walk or app heuristics. The admission trace explicitly names seed count saturated at the requested bound, threshold, roots/candidates and function; this must drive an exact 160-TU measurement. A focused threshold-8 test target checks 7-vs-8 actual seeds, rejected graph byte equality (including a synthetic chained root), high-hit queue stress, low-hit loop/effect preservation and normal native interpreter equivalence. Patch and test prepared while other lanes hold timing priority; deliberately not built/tested yet. Do not claim admission or default compatibility until actual seed census, native correctness and runtime gates pass.

## Dense native admission

The later integrated native O2/O3 policy uses eight immediately provable
seeds, saturates the count during the existing scan, and leaves rejected
SSA graphs unchanged. `AIR_C23_SSA_FIXEDPOINT=0` vetoes it; `=1` explicitly
selects the original broad experimental threshold, and the consumer's
`AIR_NO_SSA_FIXEDPOINT` veto remains available. Default library/JIT and
unsupported targets are unaffected.

On the actual combined frozen compiler at `fe312876`, 160 native O2 TUs
were compiled with policy on and vetoed, and 105/105 external project
objects were byte-identical. The 42 admitted AIR functions retained 21,711
root merges, shrinking AIR code by 77,507 bytes and reducing reported
spill slots by nine. The broad variant retained roughly 79 KB of savings
but changed sparse external functions. Native compiler smoke/driver/PP
checks and 160 paired sort results against GCC matched. At O3, 49/49
external project objects matched with only this pass vetoed; 31 admitted
AIR functions removed 62,056 bytes and ten reported spill slots. These
are output and correctness measurements, not new runtime speed claims.
