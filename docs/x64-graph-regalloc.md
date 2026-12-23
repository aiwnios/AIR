# x86-64 graph allocator: policy, scope and measurements

AIRcc attempts graph coloring for native SysV x86-64 AOT functions at **-O3**.
At -O0/-O1/-O2, size/debug levels, and with no -O flag, per-block allocation
remains the default. Use `--no-air-graph-regalloc` to opt out even at -O3,
or `--air-graph-regalloc` to opt in at another level. Explicit overrides
beat the tier regardless of order; within each family, the last flag wins.
Choosing the graph allocator does not switch the fast scheduler at -O0/-O1
to the full scheduler. MS ABI definitions are excluded. Other unsupported
functions fall back. Inspect `-S -fverbose-asm` for the per-function decision
and counters: `merges`, `home-defs`, `call-splits`, `max-degree`. A successful
compile alone does not establish that a particular function used coloring.

## Experimental admission of native computed goto

The ordinary allocator can handle GNU computed-goto dispatch without a
separate regional allocator if every assembler fragment is a compiler-owned
zero-byte ELF label at the **first** IR position of a block. This path
requires the independent opt-in `--air-graph-labels` switch; without it
computed goto still falls back at `-O3`. The descriptor
must identify its own relocation and have no declared effects or clobbers.
The candidate reruns AIR validation on this special path: regular values,
call operands and the terminator can only read definitions from their own
block. A computed edge therefore carries no allocator-owned temporary.
Named AirVars keep their existing homes; incoming register arguments that
are read are snapshotted at entry on functions containing JMPI. No generic
raw-asm, interior-label, pin, setjmp, SIMD-argument or JIT support is implied.

Against stock 0e52005, Lua 5.4.7 (1ab3208a), default computed-goto
`luaV_execute` is colored (2,386 merges, 227 home definitions, nine call
splits) and shrinks from 38,949 to 36,495 bytes. Six balanced CPU-12 Lua
sort comparisons at ten iterations had 1.70% **longer** process CPU time;
six additional counter rounds retired 4.20% fewer user instructions.
Do not infer that smaller code runs faster or use this as a justification
to enable the path by default. These figures describe this candidate,
not the unpatched experimental branch.

## What changes relative to 515722d

* Retain the **complete** interference neighborhood of each original interval.
  Crossing 128 neighbors is not a reason to spill: a long range can have 300
  short, mutually disjoint neighbors and still need just two registers. The
  cap instead applies to 1,048,576 edges per function. If construction cannot
  finish, discard the attempt rather than omit edges. When simplify runs out
  of low-degree nodes, a lazy min-heap chooses its optimistic spill candidate;
  after removing it, reconsider neighbors that have become low-degree.
* Before simplify/select, conservatively contract noninterfering move and
  two-address partners of the same class. The union must have enough available
  colors for its high-degree/fixed neighbors; fixed homes and ABI values
  cannot be contracted. The emitter still forbids destructive right-operand
  reuse on noncommutative operations. If a contraction cannot be colored,
  its original intervals receive spill slots rather than silently overlapping.
  This is a conservative prepass, not iterated coalescing with repeated freeze
  phases or cross-block PHI lowering.
* Reuse proven stable variable and promoted-frame reads; track the next
  overwrite by physical home in each block. A scalar integer producer may
  target the following VSET's reserved callee-save home if the operand's last
  read is that VSET and the old physical home does not interfere. An incoming
  register cannot be clobbered ahead of its last direct argument read.
* For an otherwise spilled range with at least three reads and a single
  register-only integer-argument call less than 128 IR positions from its
  definition, try a free caller-saved register on either side of the call.
  Save to a private 8-byte frame slot **before** argument setup; restore **after**
  result capture. Interfering neighbors, implicit divide/shift registers and
  the ABI return register remain unavailable. Distinct call sites can reuse
  a bridge slot for the same register. This handles scalar GPR and FP values;
  it does not split through multiple calls, a sibling tail call, a TLS call,
  an MS ABI call, a bounds check, or across arbitrary CFG edges. Merged
  intervals are not candidates for this split. General iterative spill
  rewriting and cross-block SSA are outside this implementation.

## Validation and policy evidence

Gate on output *and* actual graph usage. The graph CTests include eight
host/per-block/graph C programs, a nonzero VSET producer count, a 300-neighbor
coloring witness, coalescing under pressure, and 4,096 calls across a real
XMM-clobbering callee. Another 4,096 cases exercise two calls spanning the
same value, checking the result and verifying that it was *not* split. The C23 ABI stress driver ran with the graph flag,
GCC 16.2.1 / Clang 23.1.5, 16 seeded random fixtures plus deterministic cases,
at -O0/-O2: **224/224 differential checks**. Unsupported functions can fall
back; this is not a claim that the graph handles every ABI by itself. Win64,
JIT, non-x86 targets and the full project test suite were not validated here.

The following measurements are from the allocator donor follow-up (tree
99f3cab3), before the tier policy integration. They use its per-block default, unchanged 515722d with
its graph flag, and the candidate with the same flag, all at -O2/GNU11.
Whole libraries were built via the AIRcc driver; zlib and SQLite share a
GCC-built benchmark harness. The genuine pinned sources were Lua 1ab3208a,
zlib 51b7f2ab and SQLite f3d536d3 (amalgamation). Every run checked output
and exit status against GCC. Six balanced, randomized rounds on a Ryzen 7
7745HX on Linux, logical CPU 12: two copies of the default (A/A), old graph,
new graph per round; 96 process samples total. Percentages are medians of
within-round ratios, using the arithmetic mean of the two default samples.

| Workload | GCC-checked output | Retired instructions vs default | vs old graph | Cycles vs default | Benchmark time vs default |
|---|---|---:|---:|---:|---:|
| Lua sort, 10 | 37354777 | -0.92% | -1.24% | -5.43% | -5.86% |
| zlib round trip | 4917784 98a39dd56cd05995 | -0.32% | -0.38% | +0.72% | +1.01% |
| SQLite scan | 85940939 | -1.16% | -1.42% | -2.49% | -3.70% |
| SQLite index | 40959358 | -0.82% | -1.02% | -1.07% | +0.56% |

Counters are process-wide userspace measurements. The harness times the
operation separately (Lua uses process CPU time). A/A cycle spreads ranged
from +0.17% to +4.10% on zlib and from -36.82% to +0.87% on SQLite scan.
SQLite index and Lua also showed considerable A/A variation. **Do not treat
these timing differences as wins. -O3 is a policy choice, not a speed claim.** The
lower dynamic instruction counts and smaller ELF code sections are repeatable
outcomes; they do not prove throughput superiority.

| ELF .text, bytes | Default | Old graph | New graph |
|---|---:|---:|---:|
| Lua | 298285 | 298813 | 295405 |
| zlib | 88682 | 89066 | 88234 |
| SQLite | 1126634 | 1131082 | 1121818 |

Allocator work is not free. Three randomized compile rounds over crc32,
deflate, lvm, ltable and sqlite3 (two default runs per round) measured native
frontend assembly generation with verbose instrumentation enabled. Candidate
compile instructions vs default rose 0.63%–4.74% across these TUs. For sqlite3
the compiler used median 0.49 s CPU and 218076 KiB peak RSS vs default 0.46 s
and 218080 KiB (old graph 0.50 s/218316 KiB). The SQLite run reported
18,641 contractions, 739 VSET homes, 58 split values and maximum original
degree 87: the high-degree cap is a correctness/coverage limit, not the
measured cause of the SQLite improvement. These are counts, not per-feature
ablations. Benchmark individual hot functions and repeat timings on a quiet
host before extending this default to other tiers or broadening the split policy.
