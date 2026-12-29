# Quiet-core scrub default gate (owner TG7444/TG7447/TG7451)
On Dec 30 01:24–01:26 EET, once the owner stopped the game, remeasured the exact native scrub A/B. Worktree patch c0849af7 on 9e2d4cb1, independent exact-base stock binary SHA13ff30840bbaf2214f42524e688a9516ff587b6d8ee621409788a7a62338aff8 and standalone SHA ec77890b1749603918b5058fcf4620e0a574dbf07c05f63b768356b97ab260a1. This is an isolated experiment, not a benchmark of all later integrated AIR changes.

## Runtime
Re-used frozen objects from the prior O2/O3/O3-aggressive direct native A/P corpus (all 49 SQLite/Lua/zlib/xxHash TUs per tier). Program variants relinked separately with a padding object to align each selected hot-symbol entry at 0/16/32/48 modulo64: SQLite sqlite3VdbeExec for scan/index, btreeCreateTable for DDL, Lua luaV_execute, xxHash XXH64, zlib inflate_fast. Other functions may shift; alignment does not make the entire executable identical. All four zlib links are byte-identical across A/P for each tier; a genuine negative control. Eight A/A/P groups per workload and tier (two per aligned PC), random arm order, shared CPU12 lock and affinity, with CPU13 sibling utilization measured per observation. Groups with any of the three runs above 5% sibling utilization are excluded uniformly. All 432 observations matched GCC output, including excluded samples. Quiet accepted groups: O2 43/48, O3 44/48, aggressive 47/48. Median measured sibling occupancy 0.0%. The runtime objects are the earlier A/P (combined research binary with all other experiment toggles off); 160/160 O2 disabled objects independently matched stock, and isolated patch's selected 14 direct tests reproduced earlier A/P digests. Fresh 63 stock A/AA versus standalone-disabled timed object triples also all byte-identical (21 distinct source/tier combinations, three rounds). We are NOT asserting full fresh O3/aggressive object parity until the remaining 49×3×2 screen can run after IPA releases the core.

Paired median cycle % change, relative to arithmetic mean of A and AA in same group, then median across accepted groups. A/A column gives median absolute pair variation of the two stock runs; it is not confidence interval:

| Workload | O2 delta / A/A | O3 delta / A/A | O3-aggressive delta / A/A |
|---|---:|---:|---:|
| SQLite scan | −0.027 / 0.225 | −0.641 / 0.907 | −0.438 / 1.318 |
| SQLite index | +0.107 / 0.931 | −0.081 / 0.642 | +0.354 / 0.402 |
| SQLite DDL | +0.751 / 0.978 | +0.658 / 0.583 | −0.482 / 0.613 |
| Lua | −0.161 / 1.133 | −1.591 / 1.824 | −0.012 / 0.483 |
| scalar xxHash | −0.234 / 0.149 | −0.024 / 0.088 | +0.553 / 0.347 |
| zlib byte-exact null | −0.318 / 0.224 | +0.332 / 0.391 | −0.458 / 0.583 |

No broad speed gain established. DDL and xxHash small positive/negative variations are close to matched controls and the null-control variation. For xxHash aggressive only 2/8 wins and no instruction count difference; secondary PC/layout can still matter. Lua's instruction variance from the workload is itself A/A ~0.3–0.4%, with P delta between −0.206% and +0.259%; no causal performance claim. Full CPU/wall/cycle/instruction rows and raw per-group observations in receipts.

## Compilation cost (frozen independent stock compiler A/AA vs standalone on P vs standalone disabled D)
Seven fixed real TUs, SQLite sqlite3.c, Lua lvm.c, scalar xxHash xxhash.c, zlib deflate.c, Git refs.c, CPython unicodeobject.c, AIR src/air.c. Three matched logical CPU12 rounds for each tier; all four arms random order and same inputs/flags/output locations. 252 compiler observations, 63 A/AA/D output digest triples exact. P changed 36/63 objects. Per-arm report distinguishes process-tree CPU/wall from hardware cycles/instructions. Full round summed times avoid tiny-TU timing ratios dominating; weighted sibling% measured over the timed durations. Exclude round with weighted sibling >5%, report all others. Several small TUs are near the one-tick sibling sample resolution; aggregated weighted samples are more informative. CPU and walls are separately reported; frequency/layout changes can affect duration even with stable instruction count.

| Tier/round | Weighted sibling % | P CPU % | A/A CPU % | P wall % | A/A wall % | P retired instructions % |
|---|---:|---:|---:|---:|---:|---:|
| O3/0 | 0.447 | +0.886 | 0.020 | +0.636 | 0.522 | +0.102 |
| O3/1 (excluded) | 10.021 | −4.815 | 6.170 | −5.016 | 6.688 | +0.133 |
| O3/2 | 2.016 | −0.680 | 2.998 | −0.655 | 2.986 | +0.086 |
| O2/0 | 3.356 | +3.419 | 0.919 | +2.762 | 2.025 | +0.103 |
| O2/1 | 4.032 | −3.477 | 4.263 | −3.422 | 4.290 | +0.092 |
| O2/2 | 0.835 | +0.871 | 0.133 | +0.833 | 0.064 | +0.082 |
| O3-aggressive/0 | 0.420 | +0.058 | 0.757 | +0.661 | 0.767 | +0.058 |
| O3-aggressive/1 | 2.288 | −0.307 | 0.021 | −0.517 | 0.469 | +0.051 |
| O3-aggressive/2 | 0.414 | +0.197 | 0.254 | −0.092 | 0.866 | +0.064 |

D instruction counts differ by less than 0.05% from true stock in all rounds; D uses identical objects but has some measured duration outliers (e.g. O3/0 D CPU +8.405%, cycles +0.787% and instructions −0.017%): timing is not proportional to executed instruction counts. P overhead is roughly a tenth of a percent retired compiler instructions, robustly positive, but no material higher-tier compile duration penalty established.

## Code bytes and reserved stack words
Four representative pinned runtime projects, 49 emitted TUs per tier: SQLite/Lua/zlib/xxHash reduce summed reported code bytes by O2 190, O3 215, aggressive 235; zero change in aggregate allocator spill words for those projects. The four exact AIR lowering/backend TUs lose 4,904/4,471/4,671 bytes and −11/+2/+7 reserved spill words respectively, yet the full emitted common-symbol frame-reference sweep gives −674/−575/−566 static references (see SCRUB_AGGRESSIVE_FOLLOWUP.md). The prior 55-TU O2 AIR slice reduces 24,527 bytes and 38 reserved slots; this larger O2 slice is NOT the four-TU higher-tier sample. Existing upstream project replay, strict three-stage self-host and TinyCC checks all passed as recorded in REPORT.md. No new code changes or push in this gate.

**Decision:** user explicitly values real code-size benefit even with no cycle speed gain. Recommend guarded native O3 default, including explicit aggressive O3 (opt_tier==3), keep O2 off due tighter requested compile budget and duration uncertainty. The static code-size improvement is modest on tested runtime projects, larger on compiler/backend code, and higher-tier compiler instruction overhead ~0.05–0.10%. Existing correctness vetoes must remain, with explicit disable and no new blanket promotion of broader rejected fixed-point passes. Isolated candidate only: integration with other passes still needs independent validation by root.
