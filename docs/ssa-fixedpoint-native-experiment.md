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
