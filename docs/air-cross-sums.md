# Independent and interleaved integer sums in AirCross

The baseline is `c1690c15198487ebe89c56db4847225b3866d226`. These plans
use the [typed SIMD allocator](air-cross-simd.md) on native x86-64 SysV AOT.
Enable all three switches with `AIR_CROSS_SSA=1 AIR_CROSS_SSA_ALLOC=1
AIR_CROSS_SSA_SIMD=1`. The default remains off. The changes are private
to counted VPlan. Serialized AIR, public data structures, horizontal
reduction instructions and portable SVEC specialization are unchanged.

## Legality

* The forward case reuses counted-loop recognition and requires a zero
  start, a direct unsigned 64-bit index and invariant bound, a separate
  unit latch and two to four independent additions. The reverse case
  requires a pre-test of remaining count greater than zero and a decrement
  before every subscript. Its natural loop has exactly two blocks and a
  dominating unconditional preheader. It can have one to four additions.
* Indexed inputs use an invariant base and an exact element-size scale.
  Each result is written once and reads its own prior value plus one
  load. All recipes agree on the accumulator lane width. The existing
  [promotion rules](air-cross-reductions.md) allow mixed unsigned byte,
  word and dword sources in dword sums, signed dword sums and unsigned
  qword sums. Read-only streams may overlap. The matcher excludes memory
  writes, calls, volatile reads, unknown memory modes and dependencies
  through another accumulator, address or bound.
* For decreasing indices, a full chunk consumes the half-open interval
  from remaining count minus step to remaining count. The vector can
  visit that interval in ascending address order because no scalar prefix
  is observed. Count and address extent guards run before the first load.
  Each vector iteration checks the next remaining count before repeating.
  The original loop finishes the low tail. A signed dword partial sum can
  wrap while all scalar prefixes fit. The fold restores the signed low
  dword before the tail.
* Four stride-four byte streams qualify when their disjoint offset masks
  are exactly `0x1111 << j` for j from zero to three. Every byte of each
  16-byte group is consumed once. The proof checks pointer movement and
  whether each address used the old or updated pointer. It accepts both
  a post-increment by 16 and a pre-decrement by 16. The loop tests an
  unsigned remaining byte count against 16 and subtracts exactly 16.
  Each sum has an explicit modulo-32 result. All four seeds, the pointer
  and the residual count are restored before the original header.
* Only the complete byte group has a separate 256-value recognition
  bound. Scalar cost is charged per byte, one load and one add. The
  normal 128-value bound still protects indexed cost estimation. The
  target and budget checks must select whole groups, with at least 64
  input bytes at runtime. The number of vector accumulators after
  unrolling is bounded by four. Widening requires AVX2, including on
  AVX-512 machines. SSE2 keeps these byte groups scalar.

## Real activation

SQLite at `f3d536d37825302e31ed0eddd811c689f38f85a3` has the same
checksum in `tool/sqldiff.c:866` and `ext/rbu/sqlite3rbu.c:516`.
RBU checksums require the upstream option `RBU_ENABLE_DELTA_CKSUM=1`.
The original loop has 194 AIR values, a pointer induction and a decreasing
count. The generic forward matcher and its single-sum recipe miss it.
The new plan packs the columns into eight dwords. The unrolled loads
start at offsets 0 and 8, preserving the column of each lane. Only the
exit combines the two vectors, stores one 32-byte result and adds lanes
j and j+4 to seed j. There is no frame access in the vector backedge.

On Chopped at both O2 and O3, each function reported `shape=columns
vf=8 uf=2 vb=32 rec=1` and `ymm=5 phis=2 spilled=0`. Temporary GDB
breakpoints on the first VPADDD in each function fired during both
literal and copy-based delta round trips at both levels. The O3
sqldiff loop fell from 52 instructions per 16 bytes to 11, counting
the loop branch. The candidate uses two VPMOVZXBD qword reads and
two VPADDD operations into YMM8 and YMM9. The original loop is retained
for short inputs and tails.

SQLite pager checksums skip 199 bytes between sampled bytes. A contiguous
load lacks coverage there. Adler-32 in zlib and libdeflate uses intermediate
prefixes. Both patterns remain outside this proof. No sparse gather,
arbitrary stride, pointer-dependent bound or signed countdown is inferred.

## Reproduction on Chopped

The benchmark uses two complete pinned translation units with small
wrappers exposing the file-local delta encoder and decoder. A common GCC
driver and system libsqlite3 are linked into every executable. The library
supplies support functions such as allocation. The tested encoder and
decoder come from the compiled objects. Prepare the SQLite sources with
the [project benchmark](../bench/projects/README.md), then run

```sh
bazel build -c opt --jobs=8 //:aircc
for cpu in 4 8; do
  python3 -B bench/projects/ssa_alloc.py --source-root "$SOURCES" \
    --baseline "$BASE/aircc" --candidate bazel-bin/aircc --cpu "$cpu" \
    --simd-march haswell --simd-previous "$BASE/aircc" \
    --project delta --rounds 4 --runs 3 > "delta-$cpu.csv"
done
```

The base and candidate AIRcc SHA-256 digests were
`6d89a946fdd7fc2f91d38826e78a9c2fd535ea5e206216e275f532086babe51d`
and `2da1f8d2bff675b35cb251d32b7f572302bbb1a747ca82beb19ecbac54468aec`.
The CPU was an AMD Ryzen 7 7745HX. Each round rotates the build order,
warms the executables and alternates execution order. Each cell has 12
paired observations. The comparison uses `prev` (base with SIMD enabled)
and `native` (candidate with SIMD enabled). The `aa` arm reruns the same
base executable. The `prior` and `scalar` arms disable SIMD on the base
and candidate and must have identical object hashes.

The driver generates deterministic 262,156-byte targets. The literal
workload starts with an empty source and runs 1,024 iterations. The copy
workload starts with a nearly identical source and runs 48 iterations,
including hash construction and matching. Both time delta creation,
verified application and a full byte comparison. The driver also checks
that a corrupt checksum is rejected outside the timed interval. GCC and
all AIRcc arms must agree on encoded size and digest.

## Results

[Raw samples](air-cross-sums.csv) include both sessions. CPU 4 showed
large A/A variation during a busy period. CPU 8 and its sibling were
idle when chosen for the repeat. Compile figures are medians over four
builds, shown as base / candidate. CPU and elapsed milliseconds sum both
translation units, RSS is the larger compiler peak, and text is the linked
`.text` section in bytes. Spills sum AIR reports. Frame counts are static
instructions with RBP or RSP memory operands, excluding LEA, across both
objects. Both include code outside the hot loop.

| CPU | Opt | CPU ms | Wall ms | RSS KiB | Text | Spills | Frame operands |
|---:|:---|---:|---:|---:|---:|---:|---:|
| 4 | O2 | 141.48 / 141.71 | 200.37 / 158.51 | 19846 / 20094 | 80234 / 80682 | 134 / 134 | 2797 / 2817 |
| 4 | O3 | 146.76 / 149.24 | 225.97 / 241.91 | 20032 / 20148 | 79146 / 79690 | 137 / 137 | 2679 / 2711 |
| 8 | O2 | 137.36 / 138.62 | 138.17 / 139.36 | 19908 / 20058 | 80234 / 80682 | 134 / 134 | 2797 / 2817 |
| 8 | O3 | 141.93 / 142.08 | 142.69 / 142.82 | 20040 / 20126 | 79146 / 79690 | 137 / 137 | 2679 / 2711 |

Times are medians in milliseconds. Change is the median paired ratio
minus one. A/A is the median absolute paired change on the base binary.

| CPU | Opt | Delta | Base ms | Candidate ms | Change | A/A |
|---:|:---|:---|---:|---:|---:|---:|
| 4 | O2 | lit | 493.88 | 128.76 | -72.69% | 13.47% |
| 4 | O2 | copy | 241.84 | 224.67 | -7.71% | 27.77% |
| 4 | O3 | lit | 411.22 | 163.05 | -61.13% | 16.00% |
| 4 | O3 | copy | 153.48 | 142.12 | -12.42% | 17.26% |
| 8 | O2 | lit | 316.03 | 99.67 | -68.54% | 0.47% |
| 8 | O2 | copy | 136.74 | 141.72 | +3.61% | 0.55% |
| 8 | O3 | lit | 274.40 | 99.21 | -63.90% | 0.36% |
| 8 | O3 | copy | 135.53 | 117.76 | -13.13% | 0.14% |

Literal delta time fell well beyond the control variation in both sessions.
The cost includes 448 extra text bytes at O2 and 544 at O3. Static frame
operands increased by 20 and 32 respectively, including scalar tail and
exit code. Reported spills were unchanged.

The copy workload is sensitive to code placement. CPU 4 is inconclusive.
On CPU 8 the ordinary O2 link **regressed 3.61%** and O3 improved 13.13%.
A [separate placement check](air-cross-sums-layout.csv) verified the
same object hashes, then linked 0, 16, 32 or 48 bytes of inert text
before the two objects. The driver, link order and input were otherwise
unchanged. Each offset had one warmup and four measured pairs with
a repeated base. The encoder's normalized instruction sequence outside
the checksum was unchanged between compilers. Its entry shifted by
32 bytes modulo 64 at O2 and by 16 at O3.

| Padding | O2 change | O2 A/A | O3 change | O3 A/A |
|---:|---:|---:|---:|---:|
| 0 | +3.25% | 0.94% | -13.29% | 0.67% |
| 16 | -8.24% | 1.87% | -6.80% | 0.59% |
| 32 | -18.42% | 0.89% | +0.91% | 0.84% |
| 48 | -7.76% | 0.83% | -6.18% | 1.10% |

The O2 regression reproduced with the original placement. Its sign
changed with every other placement. This test shifts other routines too,
so it cannot isolate one alignment effect. No padding or alignment policy
was added to AIR. These results do not establish a general copy-workload
or database speedup.

## Correctness evidence

The final `bazel test -c opt --jobs=8 --nocache_test_results --test_output=errors //...`
gate passed all 113 executed tests. Bazel skipped the RISC-V-only
`rv64_ssa_pool_test` on this x86-64 host. Manual JDK tests were excluded.

* The [native AIRcc test](../tests/c23/cross_sums.py) uses a GCC harness
  and an independent scalar reference. It checks lengths 0 through 511
  against both ends of a protected page, overlapping reads, pointer and
  count live-outs, mixed source widths, unsigned wrap and signed lane
  overflow with defined sequential prefixes. It also checks negative
  shapes for dependent sums, overwriting a future input, volatile loads,
  skipped and duplicated offsets, an incorrect trip threshold, signed
  bytes and narrowing. The hardware ran SSE2, AVX2 and AVX-512 at O2
  and O3. Explicit SIMD-off and default outputs matched.
* In a separate local check, wrappers exposed both original SQLite
  checksums. GCC with undefined-behavior checks, baseline AIRcc and
  candidate AIRcc at both levels and all three targets agreed with an
  unsigned big-endian byte-weighted sum for lengths 0 through 4096 at
  both guard boundaries and for 136 MiB plus 12 bytes of 0xff. The
  first byte of a partial final word was restricted to 0 through 127
  to keep the upstream promoted left shift by 24 defined.
* The compiler test also ran with AddressSanitizer and UndefinedBehaviorSanitizer
  on the AIR and x64 SysV implementation objects. The direct cross allocator
  tests passed with leak detection. In a separate instrumented AIRcc run,
  a calloc wrapper failed the 256-word allocation in `x64_cross_plan` for
  the forward four-column kernel at O3 Haswell. The failed trial emitted
  no success trace and its object matched the SIMD-off object byte for byte.
* A Haswell object comparison across the ten default project source sets
  at O2 and O3 found 122 identical pairs per mode with stock options,
  the legacy cross pass and cross allocation with SIMD off.

## Integration note

Keep the column plan out of generic horizontal folds when combining this
work with backend changes. The two YMM accumulators may combine lane by
lane, but folding across residues would mix separate outputs. Preserve the
32-byte exit scratch reservation until there is an equivalent four-result
extraction. The packed proof and tests do not depend on a particular
implementation of ordinary signed or unsigned horizontal sums.

## Unsigned induction-only reductions

In native x86-64 SysV C at `-O3-aggressive`, the resident VPlan also
recognizes pre-tested word countdowns with no loads in the body. For
example, `while (n) { acc += (n ^ key) & mask; --n; }` can run entirely
in SIMD registers on the vector backedge. A scalar self-tail call must
first have been converted to a real CFG loop; an interposable public
function in a PIC object does not meet that requirement.

The plan requires an unsigned 64-bit counter decremented by exactly one,
one unsigned ADD or XOR accumulator, and a bounded expression over the
old counter, constants and invariant words using AND, OR, XOR, ADD or SUB.
Header copies are allowed only if they snapshot immutable-within-header
roots; a read after a carried slot is overwritten is not silently treated
as the old value. The scalar header runs after the fold, including for a
zero remainder, so downstream snapshot values remain correct. Volatile
accesses, other side effects and accumulator feedback are rejected.

The guarded prefix uses SSE2 or AVX2 lanes; the reduction combines the
partial sums or XORs with the scalar seed exactly once. Short trips fall
through the original scalar path. The cost and register-pressure gates
can decline a legal expression or lower the unroll factor. Ordinary
`-O2`/`-O3` defaults and JIT tiers are unchanged. Use
`--no-air-loop-vectorize` or `--no-air-cross-simd` to veto the path;
`AIR_CV_TRACE=1` prints `shape=induction-reduce` only for a committed
plan. See [the executable oracle and code-shape test](../tests/c23/vplan_iv_reduce.py).
