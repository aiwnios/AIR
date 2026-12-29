# Compile time in the x64 SSA allocator

These changes affect the SysV x86-64 scalar SSA residency allocator. They
leave its admission checks, then-current opt-out (`AIR_X64_SSA_RESIDENCY=0`), search
budget, priorities, cost model and fallback in place. No change adds a
code generation attempt. The JIT does not request this AOT-only allocator.

## Why these operations

Sampling a fresh Release compiler on AIR's own pinned `src/x64_sysv.c`
at O3 put 9.58% of samples in placement, 5.10% in victim queries, 4.14%
in insertion and 3.36% in removal. Inlining changes where these samples
appear. The performance measure below is the whole compilation of a C
translation unit to an object in a fresh process.

* **9f2453c4** updates the disjoint interval trees without recording a
  fixed-size path. Each subtree ends at its rightmost segment. On insertion
  the new end can extend the maximum on descent. A split can shorten only
  the right spine of its left half. On removal only the final sequence of
  right turns can lose a maximum. During a join each left node inherits
  the maximum of the *remaining* right subtree. A query descends iteratively
  when it only needs one side. It still visits victims in order and charges
  the same nodes to the budget. Rehoming a single victim reuses its
  just-computed affinity scores.
* **65383806** delays removing pair endpoints until a probe needs the
  occupied register. The existing hypothetical open set prices the pair
  even while endpoints are still resident. The first successful probe
  still checks mutual interference. A swap candidate's displaced peer can
  only probe registers other than the target. Pricing the target from its
  open count before insertion avoids a temporary insertion and removal.
* **32356205** stores the parent index on each occupied segment. The
  allocator already has the segment ID when removing it, so it can splice
  the two children into the parent directly and repair maxima upward. An
  index remains valid when the segment array grows. Each segment now uses
  36 bytes instead of 32 on this host. There is no separate parent array.

## Checks

The focused test in `tests/test_air_ra_residency.c` exercises a 96-node
spine, a split through that spine and a join that first descends into the
right tree. The old 64-entry path limit could abandon a split after
rewiring links. This synthetic case checks the tree invariant directly.

Separate differential runs compared the original and revised algorithms
on 200,000 occupancy mutations and on 30,000 multi-segment banks with
both generous and constrained search budgets. The first compared roots,
root maxima, victim order, clearance and budget. The second compared
colors, bridges, open registers, move counts and budget. A further
100,000 small placement cases compared the lazy refinement with the
first change alone.

## Measurement protocol

The reference is public AIR main `701a487e54c6ac762379ddb515d5fdf99c60abb3`
at the start of this experiment. GCC 16.2.1 (20261122) built the compiler
with CMake Release, Ninja, AIR_BUILD_C23 and AIR_BUILD_TESTS enabled.
Screening rebuilt the affected translation unit using the Ninja compile
line and relinked against the other reference objects.

Each comparison uses CPU 12 under `flock /tmp/air-bench-timing.lock`.
Builds use other cores, avoiding sibling 13. After one warm-up triplet,
the six orders ABC, BCA, CAB, CBA, BAC and ACB rotate. A and B run the
same reference executable. C runs the candidate. Each arm uses a fresh
process, `-std=gnu11 -D_GNU_SOURCE -c`, fixed inputs, warm filesystem
cache and SOURCE_DATE_EPOCH=1700000000. Every triplet checks object
SHA-256 equality. CPU is wait4 user plus system, wall includes process
startup, and RSS is the child high-water mark in KiB. Small RSS readings
can include the launcher's inherited memory. Ratios are medians of
within-triplet changes relative to A. Noise is the median absolute
percentage difference between B and A.

The benchmark inputs are LZ4 lib/lz4.c, Lua lvm.c with LUA_USE_LINUX,
the minimp3 implementation wrapper, xxhash.c, cJSON.c and SQLite sqlite3.c
with SQLITE_THREADSAFE=0 and SQLITE_OMIT_LOAD_EXTENSION. The self-compile
case freezes the reference headers and x64_sysv.c with the loop phi
branch, loop test and guarded unroll switches enabled. Source revisions,
commands and binary hashes are retained with the run.

## Trials left out

* Delaying scheduler last-use construction and skipping cold rescans
  reduced O3 instructions by at most 0.15% across LZ4, minimp3 and
  SQLite. Timing did not establish a win. Another compiler shared CPU 12
  for part of this early screen, so its SQLite wall results are excluded.
  The scheduler counts dead consumers too, so using the allocator's
  live-only table directly would change semantics.
* Combining segment length and span collection and stopping at an
  affinity-free gain ceiling gave mixed results. SQLite cycles were flat.
* Searching for the first subtree with the erased segment's end and
  using a branchless overlap check did not improve the 12-round screen.
* Predecoding layout successors for the static frequency iteration saved
  0.20–0.33% of instructions with no repeatable cycle gain.
* Combining the two pair-scoring loops after lazy detachment kept
  decisions identical but cost 4.45% on Lua and 1.54% on LZ4 at O3
  relative to the preceding implementation. Both exceed A/A variation.

* Packing object, next and parent indices into bit fields recovered the
  previous segment size. Lua regressed by 1.38% and LZ4 by 0.67% without
  a clear RSS improvement. The retained version uses ordinary indices.

## Retained steps

On the AMD Ryzen 7 7745HX host the first change reduced O3 compiler
instructions by 4.98% on LZ4, 1.94% on minimp3 and 2.74% on SQLite.
The subsequent lazy refinement saved another 1.58% CPU on LZ4 and 1.05%
on Lua in a six-round comparison. Parent indices then saved another 1.35%
on LZ4 and 3.50% on Lua over 12 rounds. These are separate comparisons.
The table below compares the combined compiler directly to main.

Reference compiler SHA-256
`8be84fc7fda11c55a4638c9dcf582b7a46f96763bf2dafdb34438f2d1b12ec73`.
Candidate code revision `32356205425ef858039c9387025bd0588c05d7ec`.
The object comparison used the project's pinned sources for Box2D,
LZ4, xxHash, zlib, kissfft, QOI, stb, minimp3, cJSON, Lua and SQLite.
All 87 translation units matched byte for byte at each of O0, O2, O3
and O3-aggressive. This includes all code and relocation bytes.

The final CMake build matched the screened candidate SHA-256
`681150e251df5c29c519a2089307de2202cb951019e0830a4e16445087f05daa`.
The compiler's text grew by 1,424 bytes (8,706,177 to 8,707,601).
The table uses 12 rounds for each short input, nine for SQLite and
six for AIR. Absolute times and RSS are medians for the indicated arm.
The relative columns use paired ratios, so they can differ from a ratio
of column medians.

| Input | Opt | CPU ms A | CPU ms C | A/A | Noise | CPU Δ | Wall Δ | RSS KiB A | RSS KiB C |
| --- | --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| LZ4 | O0 | 38.18 | 38.25 | -0.07% | 0.39% | +0.03% | +0.09% | 21706 | 22096 |
| Lua VM | O0 | 84.12 | 84.44 | +0.36% | 0.68% | +0.23% | +0.25% | 32044 | 32428 |
| minimp3 | O0 | 35.66 | 35.60 | -0.42% | 0.65% | -0.27% | -0.34% | 21970 | 22270 |
| xxHash | O0 | 75.81 | 75.94 | -0.04% | 0.71% | -0.08% | +0.02% | 58908 | 59410 |
| cJSON | O0 | 48.51 | 48.47 | -0.22% | 0.90% | +0.03% | -0.06% | 19800 | 20098 |
| SQLite | O0 | 941.82 | 937.62 | +0.15% | 0.49% | -0.32% | -0.32% | 148640 | 149136 |
| LZ4 | O2 | 327.77 | 313.28 | +0.11% | 0.41% | -4.34% | -4.33% | 32368 | 32484 |
| Lua VM | O2 | 96.16 | 96.11 | -0.21% | 0.61% | -0.38% | -0.45% | 30500 | 30670 |
| minimp3 | O2 | 67.60 | 66.05 | +0.08% | 0.61% | -1.88% | -1.93% | 22176 | 22324 |
| xxHash | O2 | 100.93 | 101.20 | +0.28% | 0.35% | +0.31% | +0.31% | 61190 | 61506 |
| cJSON | O2 | 63.96 | 63.71 | +0.39% | 0.52% | -0.49% | -0.49% | 20080 | 20218 |
| SQLite | O2 | 2390.91 | 2351.26 | -0.03% | 0.26% | -1.65% | -1.64% | 144868 | 143132 |
| LZ4 | O3 | 344.14 | 330.96 | -0.12% | 0.60% | -3.69% | -3.77% | 32332 | 32530 |
| Lua VM | O3 | 160.40 | 148.91 | -0.17% | 0.63% | -7.16% | -7.12% | 50970 | 51198 |
| minimp3 | O3 | 73.00 | 71.73 | +0.32% | 0.79% | -1.64% | -1.76% | 22278 | 22458 |
| xxHash | O3 | 103.63 | 103.89 | +0.31% | 2.08% | +0.44% | +0.44% | 59286 | 59466 |
| cJSON | O3 | 71.37 | 71.29 | -0.14% | 0.73% | +0.01% | -0.03% | 20048 | 20228 |
| SQLite | O3 | 2690.58 | 2636.21 | +0.16% | 0.78% | -2.04% | -2.07% | 150732 | 150872 |
| AIR x64 | O3 | 4912.30 | 4629.34 | -0.18% | 0.43% | -5.66% | -5.63% | 244236 | 244406 |

The O0 rows are within control variation. At O2 the clearest gains were
LZ4, SQLite and minimp3. At O3 Lua and AIR's own x64 backend benefited
most. There is no clear xxHash or cJSON speedup. The parent index has a
real per-segment storage cost. Most O3 child RSS medians rose by roughly
140–230 KiB. RSS also varied on O0 inputs that bypass SSA, so the change
in high-water marks cannot be attributed entirely to segment storage.

The opt-out comparison compiled LZ4, Lua and minimp3 identically at O2
and O3. Three rounds per tier served as a correctness control only.

CTest had the same 569 passes, three skips and two failures in both
builds. The unknown target feature assertion in air_descriptor_init and
the q>0 assertion in air_vectorize_counted matched the reference. The
reference library and compiler were frozen before editing. The inline
residency test compiled during editing, so its original source and headers
were also compiled and run separately. The extra budget and victim-order
test in f07e6994 passed both CTest and the sanitizer run.

The strict native bootstrap linked 56 verified translation units at
each of three stages, passed three checks per stage and matched all
59 stage 2/3 digests. The focused allocator test and 30,000-bank
differential also passed with AddressSanitizer and UndefinedBehaviorSanitizer.

## Independent runtime checks

GCC compiled a common benchmark driver and a separate output oracle.
The O3 LZ4 objects each have 127,114 bytes of text and the SQLite
objects each have 1,201,653. All three stripped executables within each
workload matched byte for byte. LZ4 ran four passes over 16 MiB and
returned `7452310 acc0917c5a6c2f49`. SQLite ran 800 index queries
and returned `40959358`. All results matched GCC.

An early SQLite trial with an intermediate compiler appeared 4.02% slower
despite identical object bytes. The separately linked executables differed
only by a filename byte. After stripping, the discrepancy followed the
physical file as labels rotated. For the final controls each arm ran each
physical copy for six rounds. Over 18 rotated rounds SQLite was +0.35%
with 1.15% A/A noise and LZ4 +0.13% with 0.69% noise. Neither supports
a runtime change.

## Reproduction and evidence

The local run is in `~/workspace/air-bench/runs/astra-be-71a9`. It includes
`ref`, `candidate7.sha`, `parity7.log`, `objects7/log`, `bootstrap7/report.json`,
`runtime7/repeat.log`, `baseline.tests`, `candidate7.tests`, the perf profiles
and the raw triplets in `seven*/raw`. In that directory `build/A` is main,
`B1` is the tree-update experiment, `B2` includes the query change, `B5`
adds lazy refinement, and `B7` is the retained parent-index implementation.
The other binaries are trials. The early T1 tree attempt was stopped after
a differential failure. Only the corrected B series is used above.

With the pinned sources and those binaries, run the following from the
AIR worktree. Choose a fresh label to keep previous measurements intact.

```sh
R="$HOME/workspace/air-bench/runs/astra-be-71a9"
flock /tmp/air-bench-timing.lock taskset -c 12 python3 "$R/pinned.py" \
  "replay-$(date +%s)" A B7 3 lz,lua,mp,xx,json 12
```
