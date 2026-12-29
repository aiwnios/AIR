# Complete-pair qword reduction (experimental)

`--air-vplan-paired-reduce` is an explicit, default-off native x86-64
counted-loop policy. Neither the existing affine matcher nor normal vector
memory legality accepts `i ^ 1` as affine. The separate grouped matcher
recognizes two modulo-64-bit additive read/modify/write updates only:

```
D[i ^ 1] += X[i];
D[i]     += Y[i];
```

or the second contribution formed by multiplying the two unsigned 32-bit
halves of `X[i] ^ Y[i]`. This is a typed expression/operand proof, not
function or source name recognition. It requires a literal, positive even
trip count, zero start, exact unit 64-bit induction, qword accesses with
no extra loads/stores and no volatile/atomic/call/trap or surviving local
state in the transformed loop. A true trap is never treated as an assume.

For each adjacent pair `j,j+1`, the scalar destination sequence is
`j+1,j,j,j+1`. The per-location contributions are independent of the old
value except for associative wrapping addition. Therefore, after a whole
pair, the final result is `old D[j] + X[j^1] + contribution[j]`. There is
no dependence that crosses that pair. The vector factor is exactly two
qwords, unroll steps are even, and any unprocessed tail remains scalar.
Odd starts/trips and unknown trip counts are deliberately not admitted.

The full destination span is runtime-checked against *both* source spans
before choosing the grouped path (even when ordinary scalar TBAA would
permit lane-wise use). Source/source overlap is allowed; destination/source
alias falls back to original scalar order. The existing VPlan address-wrap
and range checks still apply. Like existing memory vectorization, the proof
assumes the original nonvolatile accesses are valid; it must not be used to
move a real explicit trap or other observable operation. The original loop
is retained as guard fallback.

The new lane modes are 128-bit memory RMW operations consuming all three
address operands, including the old destination, and returning the
original destination address. The x64 SSE2 lowering uses unaligned MOVDQU,
PSHUFD 0x4e to exchange qwords, PADDQ, and for the split-product mode a
PSRLQ by 32 and PMULUDQ (full 32x32 unsigned products). Every input is read
before any store. The existing VPlan cost/size policy can still reject
a technically legal but unprofitable loop. `AIR_CV_TRACE=1` distinguishes
proof, cost rejection, and selected `paired-reduce` plans. No public
AIR opcode/wire IDs change. The experimental modes are not emitted for
non-x64 targets, no-SSE, LLVM/AIRBC modes. Raw interpreter requests for
these new native-only modes return unsupported rather than reinterpret
unknown lane ops. Existing vector-home SSA conservatively declines the
three-input RMW until it has explicit handling for it.


### Aggressive AOT two-stripe tile (native x86-64 SysV)

Explicit `-O3-aggressive` (alias `--air-tier3`) can tile two *outer*
iterations of a selected 8-qword paired reduction. Ordinary `-O3` does not
enable the tile, even with `--air-x64-pair-tile`. Use
`-O3-aggressive --no-air-x64-pair-tile` to keep the rest of the aggressive
tier but disable this transform. The outer loop must be a single-entry, unsigned
unit-stride loop, with invariant destination, 64-byte data step, 8-byte
key step, and a private induction-variable update. Skipped local writes
must be dead or reconstructed at the unique rejoin. Calls, inline assembly,
nontrivial intervening work, alternate exits, and profiling/unwind metadata
are excluded. This is not ordinary vectorization of the eight lane indices.

Each tile checks that at least two iterations remain, that its address
ranges do not wrap, and that the 64-byte destination is disjoint from
**both** the whole 128-byte data range and the whole 72-byte key range.
Overlapping read-only data/key ranges are allowed. On failure, the original
single-stripe guard and scalar fallback run unchanged. On success, each
unaligned 16-byte destination pair is loaded once, updated by two pure
`V128_LANE_RR` pair contributions and two wrapping qword adds, then stored
once. No accumulator lives across a call or control-flow edge. The raw
memory pair modes retain their original snapshot/overlap semantics.
`AIR_CV_TRACE=1` reports selected tiles as `AIR_CV_PAIR_TILE`.

The tile reuses existing scalar AirVars. Their use counts are placement
heuristics, not liveness proofs. As in the original VPlan scalar guard,
the trial does not increment these borrowed counters: counting both
mutually exclusive paths would bias ranking, and even a successful IR
trial can later fall back during native compilation.

### Four-stripe experiment (off by default)

Setting `AIR_EXPERIMENT_VPLAN_FOUR_STRIPES=1` on top of the existing aggressive AOT pair-tile feature tests a wider outer tile. It uses the same five-block affine proof and keeps four destination pairs; the guard checks four or more remaining stripes and whole disjoint, nonwrapping spans of 64, 256 and 88 bytes (destination, data, key). The common latch contributes the fourth outer-IV step after the tile advances by three. Insufficient remaining stripes or overlapping ranges take the existing single-stripe route. This is separate from changing the one-stripe VPlan's exit.

On the seeded 1 MiB real upstream XXH3 long kernel, four stripes retired 1,095,039 vs 1,352,865 instructions, 62,583 vs 78,977 frame-memory references, and 28,688 vs 45,056 branches. All 65,536 packed multiplies remained. Static instructions grew from 704 to 864; static frame-memory references stayed at 86. But it loses the original two-stripe residue: at 241, 385 and 449 bytes it retired **39%, 19% and 15% more** instructions respectively. Do not select this variant unconditionally. These are execution counts, not a throughput claim.


### Preserve the two-stripe residue (separate experiment)

`AIR_EXPERIMENT_VPLAN_FOUR_WITH_RESIDUE=1` tries four stripes, then two,
then the single original stripe. A count check routes short residues straight
to the original two-stripe guard. For a larger count, failure of the four-stripe
range check retries the full two-stripe range check. The original loop nest is
copied once during the trial, not once per candidate. Both tile bodies rejoin
one original latch; the fallback remains reachable. The extra version is
limited to the scratch-free fixed recipe, the existing target/AOT gates and
growth budget, and at most 224 additional IR values above the two-stripe plan.
These are static bounds, not a measured profile or a dynamic spill estimator.
If the complete additional version cannot be admitted, use the admitted narrow
version when available. Extremely large functions do not enter the trial.

Test workload: upstream xxHash `e626a72bc2321cd320e953a0ccf1584cad60f363`
using the project's scalar source flags from `bench/projects/run.py`, AIRcc
`-O3-aggressive -march=x86-64`. Most lengths at or below 240 bytes select a
different implementation entirely. The seeded long-path instruction counts
below are for the isolated function, measured by Callgrind at input offset 3.
They do not include checksum setup or the caller.

| Input bytes | Original 2→1 | 4→1 | 4→2→1 |
|---:|---:|---:|---:|
| 241 | 528 | 735 | 550 |
| 257 | 504 | 425 | 425 |
| 321 | 687 | 608 | 619 |
| 385 | 663 | 791 | 595 |
| 449 | 846 | 974 | 789 |
| 513 | 822 | 664 | 664 |
| 769 | 1,140 | 903 | 903 |
| 1,024 | 1,482 | 1,452 | 1,267 |
| 1,025 | 1,507 | 1,255 | 1,255 |
| 4,096 | 5,445 | 4,659 | 4,474 |
| 65,536 | 84,705 | 68,799 | 68,614 |
| 1,048,576 | 1,352,865 | 1,095,039 | 1,094,854 |

With a 1 MiB seed-123 input, the hybrid's hot function executes 62,553
frame references (original 78,977), 32,773 branches (original 45,056), and
exactly the same 65,536 packed multiplies. These are instructions touching
the frame, not necessarily register-allocation spills. Its code occupies
5,276 bytes / 1,134 static instructions / 97 static frame reference sites,
versus 3,088 / 704 / 86 originally. The full xxHash object’s text grows from
32,779 to 37,243 bytes (+13.6%). Only xxhash.c changed among 61 real
translation units in 10 projects. Keep both versions experimental, not a
general default; the hybrid is preferable for a mixed-length bulk workload
if the additional instruction footprint is affordable.

To reproduce the differential check use the upstream tree indicated above.
The GCC reference is in a separate namespace; each test compares a 64-bit
result and both halves of a 128-bit result across seeds, lengths and shifts.

```sh
# From the AIR checkout; XXH points to upstream xxHash.
cc -O2 -DXXH_NAMESPACE=ref_ -I"$XXH" -c "$XXH/xxhash.c" -o /tmp/xxh-ref.o
AIR_EXPERIMENT_VPLAN_FOUR_WITH_RESIDUE=1 build/aircc -O3-aggressive -march=x86-64 \
    -std=gnu11 -D_GNU_SOURCE -DXXH_VECTOR=0 -U__SSE2__ -U__AVX2__ \
    -U__AVX512F__ -U__SIZEOF_INT128__ -I"$XXH" -c "$XXH/xxhash.c" -o /tmp/xxh-air.o
cc -O2 -I"$XXH" bench/projects/cases/xxh3_tile_oracle.c /tmp/xxh-air.o /tmp/xxh-ref.o -o /tmp/xxh-oracle
/tmp/xxh-oracle
```

### Native matched measurements

Upstream driver, eight passes over a 96 MiB input, four matched hot-kernel
entry PC residues (0/16/32/48 modulo 64), five repetitions, rotated A/A/B.
A and A′ are the identical executable. Hardware counters are enabled only
around hashing. Compile CPU and wall are nine rotated compiles of xxhash.c.
Values are median within-triad changes; parentheses count lower measurements.

| Measurement | 4→1 A/A | 4→1 A/B | 4→2→1 A/A | 4→2→1 A/B |
|---|---:|---:|---:|---:|
| Hash region wall | -7.67% (13/20) | -18.20% (17/20) | +1.13% (10/20) | -14.97% (19/20) |
| Hash region cycles | -1.38% (11/20) | -17.18% (20/20) | +1.59% (6/20) | -15.40% (20/20) |
| Hash instructions | -0.00% (13/20) | -19.08% (20/20) | +0.00% (9/20) | -19.08% (20/20) |
| Hash branches | -0.00% (13/20) | -36.36% (20/20) | +0.00% (9/20) | -27.27% (20/20) |
| Compiler CPU | -3.54% (6/9) | +3.55% (4/9) | +0.23% (4/9) | -0.61% (6/9) |
| Compiler wall | -3.84% (5/9) | +5.11% (4/9) | -2.29% (5/9) | -1.47% (6/9) |

CPU12 was pinned and timing serialized. Unrelated work occupied sibling CPU13 a median 68% and 72% in the respective bulk runs; compile medians were 70% and 73%. Short-message A/A cycles varied substantially; no small-input throughput or compile-time win is claimed.
All 22 whole-workload results per outer experiment matched GCC (11 workloads in each of two configurations). Across 17 lengths/offsets and five rotated A/A/B rounds per configuration, every digest matched independently compiled GCC. At 241 bytes the hybrid still increases native instructions by 1.87% including the caller; at 4 KiB it lowers them by 15.93% at both offsets 0 and 3. The 64- and 240-byte control cases have unchanged instruction and branch counts.
