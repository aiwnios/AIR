# Cross-block SSA for native C

Use `AIR_CROSS_SSA=1` with the x86-64 SysV AOT compiler. The small
and JIT paths keep their existing representations. The experiment is
independent of [wide flow](air-wide-flow.md). Select expression reuse
with `--air-dom-gvn --air-simple-pre`. Set `AIR_CROSS_SSA_TRACE=1` to see
per-function application, local, phi, input, reuse and edge counts.

## Representation and limits

CIR records the source ID, Apter node index, scalar width, signedness and
AIR word type for promoted locals. Existing private access checks exclude
address exposure and partial accesses. For locals outside the bounded
scoped planner, a full entry definition before any read provides a
sufficient dominance proof. Other unproven objects stay in memory.
The source table is indexed by the virtual slot across scheduling.
The public AIR encoding and the existing Apter arena stay unchanged.

The actual SSA graph is a side table over scheduled AIR. In
`block_cross_ssa.h`, a one-based ID names an instruction, phi or synthetic
edge computation. Each use resolves through its definition's root.
`air_cross_origin` maps a virtual read, write or local phi to its CIR
source before canonicalization. The pass shares AirFlow's adjacency,
dominators and SCCs. It groups accesses by slot and reuses stamped
per-block scratch for backward liveness and iterated dominance frontiers.
The iterative dominator traversal uses one undo record per definition.
Duplicate switch edges retain independent input positions.

GVN numbers pure integer arithmetic with a bounded availability search.
PRE handles acyclic joins with two incoming edges. It may insert a missing
pure expression with dominating operands or ordinary literal operands.
Loads and calls remain opaque. The allocator adapter creates homes only
for transported values and phis, uses predecessor-local values directly
when possible and reads all parallel-copy sources before writing any
destination. It splits branching edges carrying copies, remaps calls and
switches, verifies the private output and refreshes liveness before allocation.

Profiles, setjmp, volatile accesses and computed goto exclude the experiment.
Functions cloned by optional vector transformations retain the normal pipeline
unless the [typed SIMD allocator](air-cross-simd.md) accepts a private trial.
Failed SSA construction, budget exhaustion or rejected lowering keeps the
scheduled AIR. The experiment bypasses the older virtual-slot solve and the
earlier carrier-based GVN/PRE when selected, so falling back at allocation
can still change optimization decisions. For sparse SSA ranges, coalescing and
register-resident transfers, enable the separate
[allocator experiment](air-ssa-allocation.md) with `AIR_CROSS_SSA_ALLOC=1`
alongside `AIR_CROSS_SSA=1`. The historical measurements below predate
that allocator and dead-phi pruning.

## Validation

The flow test checks 65,536 blocks, values and slots, 250 randomized switch
graphs, a loop-carried swap with duplicate critical edges and an unreachable
predecessor, undefined inputs and expression reuse without any original
virtual slots. The native C test compares O2 and O3 against GCC across
a mixed integer/SSE aggregate return and escaped memory. It also checks
byte parity for volatile and computed-goto barriers.

## Matched comparison

Both compilers were built in Release mode from
`b20bf345b54923fa14f53f1400991ff8457f531f`. The baseline used an unmodified
archive of main. The candidate includes the AirFlow worktree changes.
All arms use GNU11, `-D_GNU_SOURCE`, `--air-dom-gvn`, `--air-simple-pre`
and `--air-licm`. Only the enabled arm sets `AIR_CROSS_SSA=1`.
`AIR_WIDE_FLOW` is unset in all arms. These are whole compiler measurements.

```sh
python3 bench/projects/wide_flow.py --cross --cpu 4 --rounds 3 --runs 3 \
  --source-root "$SOURCES" --baseline "$BASE/aircc" --candidate "$NEW/aircc" > cross.csv
```

Compile columns give main / disabled / enabled medians in milliseconds.
The remaining columns give main / enabled. CPU sums user and system time
for compilation children with optimization reporting enabled, excluding
linking and disassembly. Spills sum reported per-function spill slots.
Frame counts are static disassembled instructions with an RBP or RSP base,
excluding LEA. Neither metric measures executed memory traffic. Text is
the linked GNU size text column in bytes. Runtime is the median of three
round medians, each with a warmup and three measured executions.

| Project | Compile CPU ms | Compile wall ms | Spill slots | Frame operands | Text bytes | Runtime ms |
|---|---:|---:|---:|---:|---:|---:|
| sqlite -O2 | 527.5 / 520.1 / 473.7 | 533.9 / 528.8 / 480.2 | 1112 / 1139 | 58005 / 67262 | 1484380 / 1553500 | 211.82 / 211.54 |
| sqlite -O3 | 563.3 / 498.6 / 496.9 | 593.0 / 510.3 / 528.6 | 1012 / 1035 | 38044 / 43279 | 1360082 / 1408962 | 199.63 / 187.46 |
| lua -O2 | 281.5 / 298.0 / 283.0 | 326.1 / 365.9 / 351.9 | 678 / 679 | 7367 / 7425 | 305676 / 305964 | 517.02 / 487.56 |
| lua -O3 | 301.2 / 286.0 / 284.6 | 356.9 / 330.1 / 328.8 | 621 / 622 | 5573 / 5598 | 300249 / 300361 | 394.81 / 393.47 |
| tcc -O2 | 176.3 / 176.0 / 181.2 | 191.1 / 185.8 / 201.1 | 336 / 366 | 20751 / 25756 | 643411 / 681379 | 42.05 / 36.62 |
| tcc -O3 | 186.3 / 191.2 / 194.5 | 190.9 / 202.3 / 199.5 | 302 / 329 | 9994 / 12486 | 577047 / 602823 | 35.60 / 35.13 |

All 54 [raw measurements](air-cross-ssa.csv) matched workload output hashes
within each project and optimization level. Disabled objects were byte
identical to main. Enabled code used more spill slots and frame operands
in all six cases. TinyCC O3 had 25% more frame operands. Compile CPU
varied by workload and enabled runtime medians were lower in this sample.
The variation between identical-output arms and the small sample make
timing gains uncertain. Keep the experiment opt-in.

### Renaming scratch when numbering is disabled

The dominator walk uses slot versions, undo records and predecessor ordinals
in every mode. Its value-numbering hash and occurrence/key arrays are only
consumed by GVN or PRE. Allocate those arrays only when at least one of those
requests is active; their size and lifetime stay unchanged otherwise.

Measured against `9e2d4cb1` on x86-64: the two renamer allocation sites made
220 instead of 440 allocations across 49 SQLite, Lua, zlib and xxHash source
files, requesting 1,183,684 rather than 11,188,132 cumulative bytes (−89.4%).
This is not a peak RSS or compile-time measurement. The scratch-only control
produced identical native objects across 160 TUs (including AIR, Git and
CPython), and 49/49 objects with GVN separately enabled and 49/49 with PRE
enabled. Strict self-host verified 56/56 TUs per stage, all 59 stage 2/3
artifact digests, and nine smoke/driver/preprocessor checks. The production
renamer is preprocessor-equivalent to the tested enabled experiment; unrelated
literal-phi experiments are excluded. No timing claims are made because the
benchmark core's SMT sibling was busy.
