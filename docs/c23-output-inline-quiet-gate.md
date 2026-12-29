# Quiet O2/O3 guarded private-output IPA timing

## Exact inputs and method

This is measurement-only follow-up on official base
9e2d4cb1fe7ae82ef4a469ea44b5a92430f5cf02, IPA experiment 1020c7e1.
Read-only copies of original O2 SQLite objects verified:
A SHA256 4479ed1d0bff30f9f1fce3611d73eb8134a375dde89deba733899d9dc5c9461e,
E SHA256 b9b1a5b1d9145d52bb0589d369cdeffa4aabf1273d2a3a026fdfed0031b5679d.
Archived A/E compilers SHA256 respectively
13ff30840bbaf2214f42524e688a9516ff587b6d8ee621409788a7a62338aff8 and
70e72e758cb92f93b449f5ebb7eafca44c97a7535e0ef11c5f2b70415e9c696f.
SQLite amalgamation SHA256 6c35bc5f7f85eac9c49928bacbb02bb694b547aabf69197e058cca245ad80e83.
Original Codex worktree not edited.

A/E are the original compile-time experiment disabled/enabled, not a
runtime feature toggle. Fresh O3 objects built from the same compilers,
SQLite flags and original source. Both exact O3 source flags and trace
establish one admitted call from sqlite3BtreeTableMoveto to
sqlite3GetVarint, depth 3, nine exits/496 CIR instructions. At O3 caller
size 1,189→1,842 bytes, aggregate SQLite object .text 1,157,397→1,158,053
(+656 B). At O2 caller 1,274→2,071 B, original +797 B.

The original 3-scan/128-index/1024-index workload and all nine rowid
base/width probes use shared GCC-built drivers linked against A or E
SQLite objects (fixed non-PIE link, four 16-byte padding residues).
Exact per-case outputs independently matched original GCC-built SQLite.
PMU user-mode cycles, instructions, branches and misses enabled strictly
inside the prepared-query loop: exclude open, insert, index construction
and preparation; still independently record whole process CPU/wall.
All measured counters ran without multiplexing.

Every case is run at four matched sqlite3BtreeTableMoveto entry-PC residues
0/16/32/48 modulo 64, three rotated A/A/B triads per residue. To control
the 32-byte relative layout displacement after the grown function, a
separate matched sqlite3VdbeExec (also GetVarint) entry sweep covers scan,
both indexes, and medium/negative rowid cases. This deliberately does
not pretend one pad can align both distant functions simultaneously.
Total 204 matched triads per tier. CPU12 timing serialized, sibling
CPU13 occupancy checked before and during each triad. Retry predeclared
only for >10% sibling occupancy, retain all rejected triads and the last
triad if still noisy. Median sibling activity 0% both tiers. O2 204/204
final triads quiet; O3 203/204 quiet (1-byte case reported also excluding
its single noisy repeat). No runs selected by performance.

## Region-cycle medians (percentage change versus identical stock A)

| Workload / match anchor | O2 E/A | O3 E/A |
|---|---:|---:|
| Rowid base 1 / Btree | −0.63% | −8.87% |
| 128 / Btree | +1.31% | −7.29% |
| 16384 / Btree | +0.81% | −5.08% |
| 2^21 / Btree | +0.32% | −4.90% |
| 2^21 / VdbeExec | −0.59% | −4.88% |
| 2^28 / Btree | −0.59% | −2.91% |
| 2^40 / Btree | −1.40% | −2.53% |
| 2^42 / Btree | −1.19% | −3.80% |
| 2^49 / Btree | −2.83% | −4.60% |
| −50001 / Btree | −4.35% | −2.95% |
| −50001 / VdbeExec | −5.70% | −2.37% |
| index128 / Btree | +0.20% | −5.00% |
| index128 / VdbeExec | −1.98% | −4.32% |
| index1024 / Btree | −1.49% | −5.98% |
| index1024 / VdbeExec | −2.10% | −4.20% |
| scan3 / Btree | +1.25% | −1.58% |
| scan3 / VdbeExec | +0.89% | −3.68% |

At O3 index128 was faster in 12/12 pairs in both matches, index1024
12/12 and 10/12. Both retire ~5.90–5.93% fewer instructions in the
measured query region. All nine rowid widths retire fewer instructions
and every width has a lower median region cycle count. For base 1 the
quiet-only median is −9.18% and all 11 quiet comparisons are faster.
At O2 index query region instructions fall 4.23–4.30%, but common short
rowid cases are slower and short index result changes sign with layout.
Scan query instructions and branches effectively unchanged at both
tiers, so scan timings reflect layout, not savings from the pass in that
loop. The previous whole-process scan instruction reduction came from
the unmeasured setup, not the query loop. These results are for the
SQLite workload/one admitted helper, not a general O3 performance claim.

## O3 compile cost

Same eight pinned TUs from the prior O2 timing corpus (SQLite amalgamation
and driver, Lua, zlib, xxHash, Git, CPython, AIR), with O2 replaced by O3.
Three fully quiet rotated A/AA/E rounds, 72 invocations. Every A/AA/E
output hash stable across rounds, SQLite hash matches independent O3
runtime build; only SQLite amalgamation differs among eight. perf-stat
user instructions and cycles include the compiler and driver children.

| Metric, summed across 8 units per round | Median A/A | Median E/A |
|---|---:|---:|
| CPU | −0.243% | +0.170% |
| Wall | −0.948% | −0.652% |
| Retired instructions | −0.017% | +0.037% |
| Cycles | +0.109% | +0.344% |

SQLite O3 compilation paired CPU E/A +0.466%, control A/A +1.265%;
instructions +0.082%, A/A −0.006%. No material compile cost detected
in sample; no compile-speed claim.

## Disposition

Recommend O3-only default for this narrow verified helper rule; O2 remains
off by default and explicitly selectable. Preserve explicit veto,
private noninterposable call/ABI and ISA matching, original debug,
unwind, PGO, kernel, LTO, file-assembly and shape/budget exclusions.
Runtime option policy will be separately verified by integration; the
exact archived compiler only has compile-time enabled/disabled arms.
The prior measured O2 160-TU corpus changed only SQLite; this quiet O3
sample is eight TUs and must not be interpreted as a full O3 corpus.

Evidence: prep.py, measure.py, report.py, O2/O3 layouts, runtime.jsonl,
rejected-noisy.jsonl, O2/O3-summary.txt, compiler JSONL/summary,
O3 build traces and SHA256SUMS. No push or code edits in this lane.
