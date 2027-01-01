# Register allocation for cross-block scalar SSA

This is an opt-in SysV x86-64 AIRcc experiment on top of
[the published AirCross path](air-cross-ssa.md). Both switches must be
exactly `1`. For example, from a Release build directory run

```sh
AIR_CROSS_SSA=1 AIR_CROSS_SSA_ALLOC=1 AIR_CROSS_SSA_TRACE=1 \
  ./aircc -O3 -c example.c -o example.o
```

The `cross-alloc` line reports `allocated=1` only after successful native
emission. `ranges` counts sparse segments, `residents` counts original SSA
nodes assigned registers, `merged` counts contracted nodes, `stack` counts
additional shared spill locations and `copies` counts remaining edge
transfers. The separate `cross` line reports phi counts before trivial-phi
collapse and splits after choosing physical locations. With only
`AIR_CROSS_SSA=1`, AIRcc still uses the original adapter. With neither
switch, the regular compilation path remains selected.

## Why allocation happens before edge expansion

The previous adapter gave each phi and nonlocal value its own AirVar
before deciding which values might share a register. This inflated the
apparent pressure and split branches even when all incoming values
could have used the same register. Once lowered, a local temporary's
last use cannot distinguish a phi operand on one arm of a switch from
an ordinary block use.

The new policy consumes the existing AirCross roots, scheduled positions,
pruned phis and AirFlow predecessor lists. CIR and Apter provenance
continues to refer to the original source table. No new serialized IR,
front-end pass or expression insertion is involved.

1. Collapse phis with one distinct non-self root under the shared work
   budget. Keep IDs and edge ordinals stable. In particular an existing
   PRE operand computed on an edge is not a trivial input.
2. Build use chains only for transported scalars and parallel transfers.
   Snapshot reads end the nonlocal range. The existing temporary allocator
   then protects their local uses. Each phi input reaches the end of its
   predecessor, never the beginning of every incoming path. A backward
   walk stops at the definition, emitting at most one segment per visited
   block and value. Empty blocks have distinct entry and exit coordinates.
3. Sweep the segments with the existing x64 interference builder. Charge
   repeated overlaps to its edge budget and deduplicate the adjacency
   lists before conservative move contraction, simplify and select.
   Use native callee-saved GPRs and non-argument XMM8–13, excluding
   scratch registers. A call forbids all XMM colors for a crossing
   interval. A snapshot taken before a call and used afterwards also
   needs the local allocator's call protection.
4. Bind a typed AirVar handle per physical register and type, reused
   across disjoint ranges. The x64 allocator excludes these registers
   from frame promotion and both local and segmented allocation pools.
   Only uncolored ranges needing storage get stack locations. Interfering
   spill groups cannot share a slot. The original adapter still handles
   opaque source variables and rematerializable literals.
5. Remove identity transfers before counting splits. For remaining copies,
   read all sources before writing destinations. Existing local allocation
   supplies temporaries for cycles and tracks the next write by physical
   register. The existing branch/switch adapter handles duplicate arms and
   fallthrough layout. Ordinary loads, stores, calls and their ABI records
   are lowered by the original machinery.

A native attempt keeps private allocation, lowered arrays, relocation and
machine-code buffers. It publishes only after verification, allocation and
emission succeed. On rejection, the compiler restores counters and retries
the published adapter using the scheduled function. Its own fallback is
still scheduled AIR. The existing `AIR_CROSS_SSA` front-end decisions
precede that checkpoint. The retry therefore preserves those decisions.
Turning off both switches can generate different code.

The scope is the same large native AOT functions (more than 64 scheduled
blocks) as AirCross. Profiled, volatile, indirect-branch, setjmp and
unsupported ABI cases retain their guards. The initial implementation
reserved colors for the whole function, displacing opaque frame locals
or short-lived temporaries. The lifetime-hole extension below reuses those
colors on proven dead intervals. Vector and VPlan chains have a separate
[opt-in policy](air-cross-simd.md).

## What the comparison supports

Across the eleven builds at each level, counting SQLite once, the
allocator traded more compiler work for fewer static frame references
relative to the published SSA adapter. The following percentages compare
the sums of project medians. Peak RSS uses the largest project median.

| Level | CPU | Wall | Peak RSS | Linked text | Spill slots | Frame operands |
|---|---:|---:|---:|---:|---:|---:|
| O2 | +5.68% | +5.61% | +2.75% | −9.10% | −0.14% | −34.33% |
| O3 | +4.84% | +4.79% | +3.97% | −2.64% | +1.18% | −5.27% |

The choice of control matters. At O3 the regular compiler still produced
less aggregate text (2,658,648 versus 2,700,648 bytes) and fewer frame
operands (65,928 versus 73,225) than allocator SSA. At O2 those totals
fell from 2,898,325 to 2,789,573 bytes and from 105,160 to 84,223 frame
operands. One remaining concern is reserving up to five callee-saved
GPRs in high-pressure functions with competing frame locals.

The paired LZ4 O2 and minimp3 O2 samples were shorter by 14.85% and
22.87%, respectively, with median absolute A/A differences of 2.56% and
7.35%. SQLite index O2 was 4.82% slower against 1.18% A/A. Both Lua
levels and both SQLite O3 workloads were within their observed A/A
variation. Six pairs per workload on a shared laptop are insufficient
for a general runtime conclusion. Keep the allocator opt-in. Before
considering a change of default, measure the competition between
long-lived scalar ranges and the frame/local pools at O3. SIMD or VPlan
residency would also need explicit vector-width liveness, call-clobber
and alignment coverage before sharing the same mechanism.

## Allocation coverage

A separate native trace build matched all 22 timed native object sets.
The table counts functions per optimization level. Attempts are requests
from CIR, applied counts successful SSA lowering by either path, and
allocated counts successful native allocation. TinyCC's `main` reported
no promoted locals, phis or expression reuse at both levels and used
the old adapter. KissFFT and QOI had no qualifying requests. The corpus
did not exercise trivial-phi collapse, which has a dedicated regression.
Add `--trace` to the matched command for per-function diagnostics on
stderr. Keep tracing disabled for timing.

| Project | attempts | applied | allocated | trivial | ranges | residents | merged | stack | copies |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| sqlite -O2 | 183 | 174 | 174 | 0 | 317057 | 9926 | 515 | 1797 | 3291 |
| sqlite -O3 | 183 | 174 | 174 | 0 | 320601 | 9943 | 513 | 1799 | 3283 |
| lua -O2 | 6 | 5 | 5 | 0 | 1610 | 112 | 6 | 13 | 14 |
| lua -O3 | 6 | 5 | 5 | 0 | 1610 | 112 | 6 | 13 | 14 |
| tcc -O2 | 96 | 93 | 92 | 0 | 92912 | 5492 | 447 | 454 | 1465 |
| tcc -O3 | 96 | 93 | 92 | 0 | 92912 | 5492 | 447 | 454 | 1466 |
| lz4 -O2 | 17 | 15 | 15 | 0 | 93253 | 3754 | 124 | 235 | 1732 |
| lz4 -O3 | 17 | 15 | 15 | 0 | 93253 | 3754 | 124 | 235 | 1732 |
| xxhash -O2 | 3 | 1 | 1 | 0 | 59 | 20 | 14 | 0 | 0 |
| xxhash -O3 | 3 | 1 | 1 | 0 | 59 | 20 | 14 | 0 | 0 |
| zlib -O2 | 7 | 6 | 6 | 0 | 15516 | 481 | 8 | 59 | 523 |
| zlib -O3 | 7 | 6 | 6 | 0 | 15516 | 481 | 8 | 59 | 522 |
| kissfft -O2 | 0 | 0 | 0 | 0 | 0 | 0 | 0 | 0 | 0 |
| kissfft -O3 | 0 | 0 | 0 | 0 | 0 | 0 | 0 | 0 | 0 |
| qoi -O2 | 0 | 0 | 0 | 0 | 0 | 0 | 0 | 0 | 0 |
| qoi -O3 | 0 | 0 | 0 | 0 | 0 | 0 | 0 | 0 | 0 |
| stb -O2 | 3 | 2 | 2 | 0 | 3562 | 144 | 4 | 18 | 40 |
| stb -O3 | 3 | 2 | 2 | 0 | 3562 | 144 | 4 | 18 | 40 |
| minimp3 -O2 | 4 | 4 | 4 | 0 | 5379 | 289 | 2 | 52 | 173 |
| minimp3 -O3 | 4 | 4 | 4 | 0 | 5379 | 289 | 2 | 52 | 173 |
| cjson -O2 | 2 | 1 | 1 | 0 | 111 | 12 | 4 | 0 | 0 |
| cjson -O3 | 2 | 1 | 1 | 0 | 111 | 12 | 4 | 0 | 0 |
| Total | 642 | 602 | 600 | 0 | 1062462 | 40477 | 2246 | 5258 | 14468 |

## Reproducing the measurements

On Linux x86-64 use the sources in [SOURCES.tsv](../bench/projects/SOURCES.tsv)
and the [preparation procedure](../bench/projects/README.md) with TinyCC.
Use separate Release build directories for the unmodified
`b58b1c88bda340a30272b165bc58784d9dedb149` and this tree.

```sh
cmake -S "$BASE_SRC" -B "$BASE" -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DAIR_BUILD_TESTS=ON -DAIR_BUILD_C23=ON
cmake --build "$BASE" -j2 --target aircc
python3 -B bench/projects/ssa_alloc.py --source-root "$SOURCES" --cpu 4 \
  --baseline "$BASE/aircc" --candidate "$BASE/aircc" --before > before.csv
cmake -S . -B "$NEW" -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DAIR_BUILD_TESTS=ON -DAIR_BUILD_C23=ON
cmake --build "$NEW" -j2
ctest --test-dir "$NEW" --output-on-failure -j1 -E 'jvm|jdk|java'
python3 -B bench/projects/ssa_alloc.py --source-root "$SOURCES" --cpu 4 \
  --baseline "$BASE/aircc" --candidate "$NEW/aircc" > after.csv
```

All AIRcc arms use GNU11, `-D_GNU_SOURCE`, `--air-dom-gvn --air-simple-pre
--air-licm` and the indicated optimization level. The project flags and
repetition counts come from `bench/projects/run.py`. TinyCC uses the
one-source self-compilation in `wide_flow.py`. All binaries link with
GCC `-no-pie`. The GCC oracle uses the same source flags and optimization
level with `-ffp-contract=off`. We compare stdout, allowing the existing
KissFFT tolerance, and compare the SHA-256 of the self-compiled object for
TinyCC. The runner checks ordered object digests before timing. All three
controls matched in all 66 project-level build rounds. The candidate's
default and explicit allocator-off objects matched stock, and its old
SSA objects matched published SSA. The pre-change run recorded 576
runtime observations. The matched follow-up recorded 1,008.

There are three rotating build rounds per project and level. The baseline
compares stock AIRcc, an explicit disabled control and the published
`AIR_CROSS_SSA=1` path. The follow-up additionally compares the candidate
with the old SSA path and the allocator enabled. Each executable gets
a checked warmup and two measured runs per build, reversing order on
alternate runs. A/A executes the very same published SSA binary again.
The two SQLite cases share each build. CPU and elapsed milliseconds sum
compiler invocations with `AIR_OPT_REPORT`, excluding links and disassembly.
GNU time measures the largest individual compiler process RSS in KiB.
The matched run includes the same timing wrapper in every arm. Linux
`wait4` supplies CPU time including the wrapper. GNU size reports linked
text in bytes. Spills sum AIRcc's
block allocator spill slots, which exclude variable homes. Frame counts
include disassembled object instructions referencing RBP or RSP, excluding
LEA. Both are static indicators. Runtime is the internal BENCH timer or,
for TinyCC, elapsed process time through hashing the generated object.
Paired percentages are the median of the six per-run ratios minus one. Noise is the median absolute paired
A/A percentage. CPU 4 on the Ryzen 7 7745HX was pinned with affinity,
without core isolation or frequency control. The host ran GCC 16.2.1.

The first baseline ran before compiler edits. It used a monotonic wall
clock and direct `wait4` for CPU time and peak RSS. The latter included a pre-exec Python
high-water mark for small compiles. The baseline RSS column below uses a
separate GNU time build of every project and level in each of the two
displayed modes. All 44 ordered object digests matched. Compare arms
within a table. The timing wrapper and host load differ between tables.

## Pre-change baseline

Each pair is stock / published SSA. Percentages compare published SSA
with stock. The A/A column repeats the published SSA executable.

### Compiler cost

| Project | CPU ms | Wall ms | Peak KiB |
|---|---:|---:|---:|
| sqlite -O2 | 989.4 / 934.3 | 1000.1 / 959.7 | 159852 / 159820 |
| sqlite -O3 | 564.3 / 547.0 | 566.3 / 548.3 | 159860 / 157772 |
| lua -O2 | 328.4 / 307.7 | 336.1 / 313.8 | 28740 / 28736 |
| lua -O3 | 333.6 / 345.8 | 341.4 / 353.8 | 30964 / 30960 |
| tcc -O2 | 218.4 / 199.8 | 219.1 / 200.4 | 71700 / 84328 |
| tcc -O3 | 203.5 / 204.9 | 205.2 / 208.3 | 71324 / 73848 |
| lz4 -O2 | 68.5 / 61.4 | 69.1 / 62.0 | 26804 / 28956 |
| lz4 -O3 | 79.7 / 69.2 | 80.4 / 69.9 | 26668 / 26688 |
| xxhash -O2 | 28.4 / 28.7 | 28.9 / 29.1 | 18804 / 18796 |
| xxhash -O3 | 28.2 / 28.7 | 28.6 / 29.1 | 18720 / 18820 |
| zlib -O2 | 100.7 / 99.3 | 103.5 / 102.0 | 18708 / 18808 |
| zlib -O3 | 103.9 / 116.5 | 106.6 / 120.3 | 18716 / 18656 |
| kissfft -O2 | 24.4 / 24.3 | 24.9 / 24.7 | 18696 / 18664 |
| kissfft -O3 | 22.2 / 22.5 | 22.6 / 22.9 | 18624 / 18668 |
| qoi -O2 | 15.5 / 14.9 | 15.9 / 15.2 | 16548 / 16580 |
| qoi -O3 | 16.1 / 16.1 | 16.5 / 16.6 | 16636 / 16560 |
| stb -O2 | 28.5 / 29.7 | 29.2 / 30.1 | 20672 / 20568 |
| stb -O3 | 30.1 / 29.9 | 30.6 / 30.4 | 18504 / 20564 |
| minimp3 -O2 | 24.4 / 24.6 | 24.7 / 24.9 | 20692 / 20724 |
| minimp3 -O3 | 25.1 / 25.4 | 25.4 / 25.7 | 18748 / 18600 |
| cjson -O2 | 27.4 / 27.8 | 27.8 / 28.3 | 20604 / 20776 |
| cjson -O3 | 28.4 / 28.6 | 28.9 / 29.0 | 20644 / 20648 |

### Generated code

| Workload | Text B | Slots | Frame ops | Time ms | Paired % | A/A abs % |
|---|---:|---:|---:|---:|---:|---:|
| sqlite-scan -O2 | 1484380 / 1552156 | 1112 / 1139 | 58005 / 67160 | 297.8 / 276.4 | -2.05 | 26.34 |
| sqlite-index -O2 | 1484380 / 1552156 | 1112 / 1139 | 58005 / 67160 | 435.8 / 444.3 | +1.07 | 5.94 |
| sqlite-scan -O3 | 1360082 / 1407474 | 1012 / 1035 | 38044 / 43191 | 142.0 / 144.4 | +0.04 | 3.94 |
| sqlite-index -O3 | 1360082 / 1407474 | 1012 / 1035 | 38044 / 43191 | 229.6 / 229.1 | +0.19 | 24.14 |
| lua -O2 | 305676 / 305964 | 678 / 679 | 7367 / 7425 | 578.5 / 593.5 | +10.15 | 9.63 |
| lua -O3 | 300249 / 300297 | 621 / 622 | 5573 / 5598 | 478.1 / 456.2 | -0.28 | 2.97 |
| tcc -O2 | 643411 / 680627 | 336 / 366 | 20751 / 25687 | 40.2 / 44.8 | +11.07 | 7.91 |
| tcc -O3 | 577047 / 602135 | 302 / 329 | 9994 / 12428 | 38.4 / 37.8 | +2.24 | 1.40 |
| lz4 -O2 | 164267 / 209259 | 73 / 64 | 10498 / 16504 | 118.9 / 122.1 | +3.25 | 1.47 |
| lz4 -O3 | 130293 / 160549 | 60 / 56 | 5147 / 7679 | 108.5 / 116.0 | +5.56 | 4.20 |
| xxhash -O2 | 35518 / 35566 | 135 / 135 | 1602 / 1620 | 70.6 / 71.8 | +1.49 | 1.05 |
| xxhash -O3 | 34982 / 35014 | 116 / 116 | 1554 / 1552 | 75.1 / 72.1 | -1.32 | 3.76 |
| zlib -O2 | 120708 / 136292 | 46 / 53 | 2309 / 4509 | 269.9 / 268.3 | +0.67 | 4.06 |
| zlib -O3 | 117596 / 126796 | 33 / 30 | 1896 / 2780 | 248.1 / 250.0 | +0.76 | 0.86 |
| kissfft -O2 | 9816 / 9816 | 15 / 15 | 178 / 178 | 178.4 / 172.6 | -1.38 | 1.09 |
| kissfft -O3 | 9535 / 9535 | 12 / 12 | 154 / 154 | 155.4 / 153.7 | -1.12 | 0.27 |
| qoi -O2 | 7341 / 7341 | 4 / 4 | 273 / 273 | 160.0 / 160.0 | -0.42 | 0.84 |
| qoi -O3 | 6834 / 6834 | 2 / 2 | 227 / 227 | 158.0 / 157.9 | +0.23 | 0.29 |
| stb -O2 | 51556 / 52532 | 310 / 310 | 2381 / 2534 | 204.0 / 214.5 | +5.44 | 1.17 |
| stb -O3 | 49739 / 50779 | 197 / 197 | 2042 / 2202 | 228.6 / 234.9 | +2.82 | 0.62 |
| minimp3 -O2 | 45976 / 49672 | 17 / 18 | 1274 / 1837 | 206.6 / 227.5 | +9.94 | 1.65 |
| minimp3 -O3 | 43228 / 45164 | 13 / 14 | 868 / 1049 | 180.7 / 180.5 | -0.15 | 0.63 |
| cjson -O2 | 29676 / 29740 | 47 / 47 | 522 / 526 | 172.1 / 171.4 | -0.31 | 0.55 |
| cjson -O3 | 29063 / 29159 | 43 / 43 | 429 / 435 | 182.0 / 178.8 | -0.89 | 1.32 |

## Matched run on the allocator revision

The measured code is commit `83a1e7114d042a2c4273fa8d5fbd1715aafa4847`.
Each triple is stock / published SSA / allocator SSA. Paired percentages
compare allocator SSA with published SSA. A negative value means less
elapsed time. A/A repeats the published SSA executable. Timing noise
varies by workload and the median absolute difference describes variation
within this sample. No confidence interval was estimated.

### Compiler cost

| Project | CPU ms | Wall ms | Peak KiB |
|---|---:|---:|---:|
| sqlite -O2 | 494.9 / 488.3 / 538.8 | 496.3 / 489.9 / 540.5 | 159840 / 159892 / 164292 |
| sqlite -O3 | 566.1 / 531.4 / 594.1 | 569.1 / 534.3 / 597.6 | 159824 / 157824 / 164088 |
| lua -O2 | 317.8 / 317.4 / 325.5 | 324.8 / 324.1 / 332.1 | 28828 / 28852 / 29156 |
| lua -O3 | 317.8 / 331.9 / 338.0 | 323.3 / 338.9 / 345.0 | 30956 / 30920 / 31320 |
| tcc -O2 | 192.3 / 183.4 / 184.4 | 193.0 / 183.9 / 185.0 | 71848 / 82244 / 72100 |
| tcc -O3 | 203.9 / 192.7 / 189.8 | 204.5 / 193.3 / 190.4 | 71768 / 71796 / 72152 |
| lz4 -O2 | 66.1 / 62.6 / 71.3 | 66.6 / 63.1 / 71.9 | 26732 / 28988 / 35092 |
| lz4 -O3 | 74.7 / 64.6 / 69.9 | 75.3 / 65.1 / 70.4 | 26732 / 26764 / 35092 |
| xxhash -O2 | 28.3 / 28.6 / 29.0 | 28.7 / 29.0 / 29.4 | 18812 / 18760 / 19008 |
| xxhash -O3 | 29.0 / 29.3 / 30.0 | 29.5 / 29.7 / 30.4 | 18824 / 18840 / 19096 |
| zlib -O2 | 100.2 / 96.0 / 98.1 | 102.4 / 98.1 / 100.2 | 18688 / 18736 / 23080 |
| zlib -O3 | 101.4 / 102.6 / 102.2 | 104.1 / 105.1 / 104.8 | 18700 / 18728 / 22956 |
| kissfft -O2 | 22.2 / 22.6 / 22.2 | 22.5 / 23.0 / 22.6 | 18672 / 18640 / 18808 |
| kissfft -O3 | 23.5 / 23.3 / 22.5 | 23.9 / 23.7 / 22.9 | 18644 / 18636 / 18860 |
| qoi -O2 | 15.9 / 15.9 / 15.2 | 16.2 / 16.2 / 15.5 | 16488 / 16616 / 16656 |
| qoi -O3 | 18.7 / 17.0 / 16.9 | 19.2 / 17.5 / 17.4 | 16620 / 16568 / 16928 |
| stb -O2 | 33.9 / 30.8 / 34.7 | 34.5 / 31.3 / 35.3 | 20612 / 20592 / 20904 |
| stb -O3 | 33.0 / 34.7 / 34.0 | 33.6 / 35.4 / 34.6 | 18408 / 20600 / 20892 |
| minimp3 -O2 | 34.0 / 31.1 / 31.7 | 34.5 / 32.3 / 32.4 | 20692 / 20704 / 21056 |
| minimp3 -O3 | 32.2 / 32.2 / 32.0 | 32.8 / 33.1 / 32.5 | 18712 / 18660 / 18740 |
| cjson -O2 | 29.0 / 28.4 / 28.4 | 29.4 / 28.9 / 28.8 | 20584 / 20736 / 21028 |
| cjson -O3 | 30.5 / 31.0 / 28.7 | 31.0 / 31.6 / 29.0 | 20580 / 20516 / 21052 |

### Generated code

| Workload | Text B | Slots | Frame ops | Time ms | Paired % | A/A abs % |
|---|---:|---:|---:|---:|---:|---:|
| sqlite-scan -O2 | 1484380 / 1552156 / 1435644 | 1112 / 1139 / 1151 | 58005 / 67160 / 49027 | 141.7 / 142.2 / 144.7 | +2.21 | 2.55 |
| sqlite-index -O2 | 1484380 / 1552156 / 1435644 | 1112 / 1139 / 1151 | 58005 / 67160 / 49027 | 222.1 / 218.7 / 230.0 | +4.82 | 1.18 |
| sqlite-scan -O3 | 1360082 / 1407474 / 1380946 | 1012 / 1035 / 1059 | 38044 / 43191 / 42458 | 133.7 / 131.9 / 135.8 | +1.65 | 3.25 |
| sqlite-index -O3 | 1360082 / 1407474 / 1380946 | 1012 / 1035 / 1059 | 38044 / 43191 / 42458 | 213.6 / 210.1 / 216.5 | +0.77 | 3.13 |
| lua -O2 | 305676 / 305964 / 305196 | 678 / 679 / 679 | 7367 / 7425 / 7305 | 541.2 / 549.9 / 598.9 | -1.50 | 6.29 |
| lua -O3 | 300249 / 300297 / 300713 | 621 / 622 / 622 | 5573 / 5598 / 5721 | 436.2 / 444.5 / 438.6 | -1.45 | 4.55 |
| tcc -O2 | 643411 / 680627 / 601187 | 336 / 366 / 360 | 20751 / 25687 / 13397 | 39.0 / 40.1 / 39.3 | -3.53 | 0.86 |
| tcc -O3 | 577047 / 602135 / 585447 | 302 / 329 / 332 | 9994 / 12428 / 11841 | 36.3 / 36.9 / 36.7 | +0.65 | 0.89 |
| lz4 -O2 | 164267 / 209259 / 144507 | 73 / 64 / 60 | 10498 / 16504 / 5586 | 111.3 / 117.8 / 100.6 | -14.85 | 2.56 |
| lz4 -O3 | 130293 / 160549 / 137765 | 60 / 56 / 60 | 5147 / 7679 / 5236 | 102.3 / 106.5 / 100.0 | -8.49 | 5.82 |
| xxhash -O2 | 35518 / 35566 / 35502 | 135 / 135 / 135 | 1602 / 1620 / 1598 | 67.4 / 68.3 / 70.8 | +2.36 | 1.27 |
| xxhash -O3 | 34982 / 35014 / 34982 | 116 / 116 / 116 | 1554 / 1552 / 1552 | 68.1 / 69.1 / 69.5 | -0.25 | 0.95 |
| zlib -O2 | 120708 / 136292 / 124548 | 46 / 53 / 48 | 2309 / 4509 / 2950 | 244.3 / 254.0 / 235.2 | -7.18 | 2.62 |
| zlib -O3 | 117596 / 126796 / 122124 | 33 / 30 / 29 | 1896 / 2780 / 2639 | 236.6 / 239.4 / 236.7 | -1.10 | 0.42 |
| kissfft -O2 | 9816 / 9816 / 9816 | 15 / 15 / 15 | 178 / 178 / 178 | 162.6 / 163.5 / 162.5 | -0.00 | 1.78 |
| kissfft -O3 | 9535 / 9535 / 9535 | 12 / 12 / 12 | 154 / 154 / 154 | 147.7 / 147.1 / 149.3 | +1.02 | 1.33 |
| qoi -O2 | 7341 / 7341 / 7341 | 4 / 4 / 4 | 273 / 273 / 273 | 154.0 / 154.4 / 154.7 | -0.07 | 0.25 |
| qoi -O3 | 6834 / 6834 / 6834 | 2 / 2 / 2 | 227 / 227 / 227 | 158.6 / 155.9 / 155.9 | -1.20 | 2.20 |
| stb -O2 | 51556 / 52532 / 50788 | 310 / 310 / 310 | 2381 / 2534 / 2252 | 211.8 / 213.9 / 209.2 | -2.43 | 2.06 |
| stb -O3 | 49739 / 50779 / 49243 | 197 / 197 / 197 | 2042 / 2202 / 1991 | 249.5 / 258.3 / 247.8 | -3.38 | 6.08 |
| minimp3 -O2 | 45976 / 49672 / 45352 | 17 / 18 / 17 | 1274 / 1837 / 1144 | 222.2 / 252.7 / 199.5 | -22.87 | 7.35 |
| minimp3 -O3 | 43228 / 45164 / 43868 | 13 / 14 / 13 | 868 / 1049 / 962 | 196.7 / 198.6 / 181.9 | -5.80 | 8.80 |
| cjson -O2 | 29676 / 29740 / 29692 | 47 / 47 / 47 | 522 / 526 / 513 | 177.0 / 185.1 / 179.9 | -0.22 | 7.77 |
| cjson -O3 | 29063 / 29159 / 29191 | 43 / 43 / 43 | 429 / 435 / 444 | 175.7 / 181.4 / 176.7 | -2.97 | 4.02 |

## Output checks

Both levels and all modes produced these same results, including warmups.
TinyCC reports the SHA-256 of the generated object.

| Workload | Output |
|---|---|
| sqlite-scan | `85940939` |
| sqlite-index | `40959358` |
| lua | `37354777` |
| tcc | `cafd656f639b767d0da2e6d3f1649a4318b9e288efc188d91e5a8956a0d775fb` |
| lz4 | `7452310 acc0917c5a6c2f49` |
| xxhash | `34af55a3215312fd` |
| zlib | `4917784 98a39dd56cd05995` |
| kissfft | `6949372.40472` |
| qoi | `4647424 1109e32c6ee3ef81` |
| stb | `45a0f64c342d15d9` |
| minimp3 | `8220 22215f322a01c16d` |
| cjson | `3071904000` |

## Regression coverage

The Linux Release suite excluding Java/JVM tests had 492 passes and
three skips (`air_c23_s390x_direct_call`, `air_c23_s390x_odd_literal`
and `air_airdb_repl`). There were no failures. The 14 focused checks
below passed with both switches enabled. The ASan/UBSan command below
also passed. These checks cover Linux SysV x86-64. No JDK workload or
hosted CI was run.

```sh
AIR_CROSS_SSA=1 AIR_CROSS_SSA_ALLOC=1 ctest --test-dir "$NEW" -j1 \
  --output-on-failure -R '^air_(flow|cross_alloc|c23_(cross_ssa|cross_alloc|native_pgo|global_regalloc|graph_regalloc|graph_leaf_remat|abi_matrix|direct_abi|native_gnu_ms_abi|x64_default_abi)|x64_(global_alloc|graph_alloc))$'
```

`air_cross_alloc` exercises a definition and a trivial phi above ID
65,536. It runs native code for a loop-carried swap with three incoming
switch arms sharing a target and checks that no variable stack slot is
needed. The Linux test links with `--wrap=calloc` to fail planner scratch
allocation through `air_compile_cross` and compares the resulting machine
bytes with a separate legacy compilation.

`air_c23_cross_ssa` runs the mixed RAX/XMM0 return and escaped-memory
fixture in both allocator modes, checks actual activation and verifies
volatile and indirect-branch exclusions. `air_c23_cross_alloc` generates
six seeded multi-entry cyclic graphs with switches, three-way permutations,
double-precision values and a callee that overwrites XMM8–13. Each graph
runs on 256 inputs at both levels, with and without allocation, against
GCC. It also checks profile-generation object parity. The local expanded
run used 48 graphs (49,152 comparisons across modes and levels).

For the focused sanitizer run, instrument the SysV backend and the direct
test, linking the remaining targets from the Release static library.

```sh
gcc -std=gnu11 -Iinclude -O0 -g -fsanitize=address,undefined \
  -fno-omit-frame-pointer src/x64_sysv.c tests/test_air_cross_alloc.c \
  "$NEW/libair.a" -Wl,--wrap=calloc -pthread -lm -o "$NEW/san-cross"
ASAN_OPTIONS=detect_leaks=1 UBSAN_OPTIONS=halt_on_error=1 "$NEW/san-cross"
```

The measured Release AIRcc SHA-256 digests were
`123e5a8954814fbca2f60136bd19263cc256a77519bcc44256008877357f9cc8`
for the base and
`b6caa97738734578897bafab59159e7b94b29dfe28c620bee8ab4559bac23bea`
for the allocator. Prepared source and support file digests follow.

| File | SHA-256 |
|---|---|
| sqlite/sqlite3.c | `6c35bc5f7f85eac9c49928bacbb02bb694b547aabf69197e058cca245ad80e83` |
| sqlite/sqlite3.h | `89b62c671c5964e137409ce034941b7b05a3af2c9875aba41f47f9483d0c2515` |
| tcc/config.h | `fb8eb5412f1eeb5fed22b9e6f2450d9faf588dfb8ac556701a35fb6e123a7b05` |
| tcc/libtcc1.a | `f440344b13ead46dbbceb2c797191e304b6ea3573a4b997cded7ce8e8a94e0bd` |
| minimp3/vectors/l3-test45.bit | `384ccca2d558a3505bb2e7c2860e12aa3b651473ace655cda3a2c8cfb1b2fc53` |


## Lifetime-hole reuse

The x64 lowerer now carries cross-SSA live-out physical masks into the
scheduled block coordinates. A backwards physical kill/use scan and a
forward snapshot-lifetime scan build a bounded range-OR index; local and
segmented allocation may borrow a cross-SSA color only for a complete
proven-dead range. Named private homes and eligible frame words may borrow
colors over whole blocks, with those claims incorporated into the boundary
masks before temporary allocation. A candidate register is still excluded
from the ordinary permanent pools. The verifier checks the entire committed
borrowed range, and failure falls back to the old adapter transactionally.

Register-class aggregate calls write their caller's result home implicitly,
even when the callee is described as memory-read-only. The frame-promotion
proof shares the AA padded 16-byte/32-byte footprint rule and blocks
overlapping words for both existing and hole-based frame promotion. A
65-block executable regression naturally colors all five callee-saved GPRs:
both INTEGER/SSE result lanes now preserve the actual call results, and a
disjoint third word still borrows a register. Separate proof tests cover
mixed lanes, SSE128, X87 and COMPLEX_X87, including disjoint words.

Reproduce the measurements using three `bazel build -c opt --jobs=16
//:aircc` builds with their generated `air-c23-include` and other support
files next to each compiler. The base is `b58b1c88`, previous allocator
`45efa5ac`, and candidate this extension. Run the existing script with
`--baseline`, `--previous`, `--candidate`, `--source-root`, `--cpu 4`,
`--rounds 3 --runs 2`, with the same pinned upstream projects. There are
24 workload/level cells, 144 matched 8-arm timed trials (1,152 observations),
including prior-binary A/A controls. Every AIR output equaled the other arms
and passed the GCC oracle; stock/default/off and cross/legacy object hashes
were exactly equal. All 110 registered applicable native Bazel tests passed
fresh with `--jobs=16` (no JDK workload).

Summed project medians, counting SQLite once (peak RSS is maximum project
median), relative to the first scalar allocator:

| Level | CPU | Wall | Peak RSS | Linked text | Spill slots | Frame operands | Runtime geomean |
|---|---:|---:|---:|---:|---:|---:|---:|---:|
| O2 | +2.92% | +2.92% | −0.43% | −0.25% | −3.72% | −1.55% | −0.55% |
| O3 | +2.16% | +3.46% | −0.45% | −0.15% | −3.42% | −1.02% | +1.56% |

Runtime uses each cell's median of matched new/previous ratios and their
geometric mean. Example O2 improvements: LZ4 −5.88% (median absolute A/A
1.07%), zlib −2.72% (A/A 1.36%); SQLite index O3 +7.68% (A/A 4.24%). The
unchanged-objects xxHash O3 measurement +3.03% is not causal evidence.
Relative to stock O2, frame operands fell 21.15%, linked text fell 4.00%,
and runtime geomean improved 1.71%; O3 stock still has fewer frame operands
(+9.94% with this extension), and runtime geomean is +1.85%. Across levels
there is no universal runtime improvement or default-promotion justification.
Keep both opt-in switches and measure slot pressure/compile cost before
widening activation. These exact measurements were collected before the
subsequent integration onto main, so do not ascribe them to that newer tree.

After integration with the unified `AIR_SVEC` representation, both scalar
AirCross adapters conservatively decline functions containing a vector value
or vector home. Vector width is not yet part of the scalar home key; treating
V128/V256/V512 as interchangeable would be incorrect. Such functions still use
ordinary code generation by default. The separate
[SIMD trial](air-cross-simd.md) validates concrete widths and keys each
physical register or spill handle by both type and width.

### Explicit x64 SysV allocation policy

AOT `--air-x64-ra-policy=default|auction|leaf-linear` selects the existing tier policy, the existing CrossSSA auction, or the capped segmented leaf allocator. `--air-x64-leaf-linear` and `--no-air-x64-leaf-linear` are aliases for `leaf-linear` and `default`. The parent `--no-air-cross-ssa` or `--no-air-cross-alloc` veto wins. Unsupported functions retain the established native path. No default changes. Scalar cheap canonical-home allocation is native tiered JIT only, not a C AOT option.

For native SysV x64 JIT, `AirTierConfig.x64_ra_policy_tiers` is a single two-bit-per-tier field, initialized to zero. Set independent optimizing-tier policies using `AIR_TIER_X64_RA_AT(tier, policy)` (tiers 1 through 3):

```c
AirTierConfig cfg;
air_tier_config_init(&cfg);
cfg.x64_ra_policy_tiers = AIR_TIER_X64_RA_AT(1, AIR_X64_RA_LEAF_CHEAP)
                       | AIR_TIER_X64_RA_AT(2, AIR_X64_RA_AUCTION);
/* The size-aware API reads the new tail; the legacy entry point does not. */
AirTierEntry *entry = air_tier_compile_ex(AIR_TARGET_X64_SYSV, f, NULL, 0,
                                          &cfg, sizeof cfg, &host, sizeof host, error);
```

`AIR_X64_RA_DEFAULT` preserves the old `cross_ssa` policy; `AIR_X64_RA_AUCTION` explicitly requests CrossSSA for that tier; `AIR_X64_RA_LEAF_LINEAR` requests the existing exact segmented start-order placement with at most four placement/refinement sweeps. `AIR_X64_RA_LEAF_CHEAP` requests one exact segmented start-order sweep (a second saved-register group opening only if justified), canonical stack backing instead of speculative carriers/islands/reload regions, and one owned aligned selected-shape allocation. Vector-valued or unsupported leaf cases keep the bounded leaf or established fallback; mandatory ABI, fixed endpoints, slot, register, web and original parallel-edge contracts still verify. `cross_ssa < 0` vetoes every explicit mode. The cheap native path remains optional: it reduces cost relative to the full CrossSSA auction, not necessarily relative to the classic nonresident T1 path.

The config field is appended at the previous record end; new source uses the size-aware `air_tier_config_init_ex` through the inline initializer, while old compiled callers keep the original unsized symbol and extent. Native library consumers that compile their own functions can set the typed `AIR_OPT_FEATURE_X64_LEAF_LINEAR` or `AIR_OPT_FEATURE_X64_LEAF_CHEAP` feature on the function; cheap mode is accepted only for non-AOT native functions.
