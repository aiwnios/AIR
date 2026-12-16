# Elbrus-8SV independent quad-packed groups

Use the [MCST Elbrus-8SV product page](https://www.mcst.ru/elbrus-8cb),
[MCST e2k-v5 target list](https://www.mcst.ru/elbrus_linux), and
[manual: software pipelining and unroll](https://www.mcst.ru/doc/elbrus_prog/html/chapter6.html).
Elbrus-8SV, 8CB and E8C2 are spellings of the same v5 processor.
The SDK LCC 1.29.16 v5 e2kintrin.h and MCST gas agree on the following
distinctions. A QP register is one 128-bit register; issuing two
independent instructions on ALC0 and ALC3 does not create a 256-bit op.

| Instruction family | Per 128-bit result | Admitted here |
| --- | --- | --- |
| QPADDB/H/W/D and QPSUBB/H/W/D | 16×8, 8×16, 4×32, 2×64 modulo lanes | All 8 variants |
| QPADDS/U, QPSUBS/U with B/H forms | Saturating byte/short vs unsigned saturation | No: different overflow semantics |
| QPHADDH/W, QPHSUBH/W | Horizontal neighboring lanes | No: different data dependency |
| QPFADDS/D, QPFMULS/D | 4×f32 or 2×f64 | No: separate rounding/NaN/exception proof |

Actual ALC choices: QP arithmetic 0/3, LDQP 0/2/3/5, STQP 2/5.
Input and output addresses are 16-byte aligned; the numbered QP operands
do not have to be even. SETWD still uses pairs of numbered registers.
Actual generated QP requires NFX=0, DBL=1, with no live upper half across
a guest transfer, callback, context, or outside its owner. See the
[separate physical NFX fault control](e2k-packed-loops.md).

## Native matched calibration

Test ELF c7104ae03bb403d427fa3777f25354a3d3939e55066aa9bfd2a71ec2bbc0fb21.
On E8C2 CPU 31, 360 exact images, 13,200 oracle runs. Semantic controls
include zero with null addresses, partial overlap on ordered code,
exact in-place and nonoverlap on the independent arms, all modular lane
widths and additive/subtractive residue. The experiment is not a general
runtime proof of arbitrary pointers: the harness owns resident/aligned
test arrays and checks the whole writable span before crediting disjoint
scheduling. Generated code is custom jump-only and uses no context syscall.

The timing matrix used 1,470 matched groups with one run per mode:
ordered snapshot, separate private alias domains, and those same domains
with forced ALC/LSU cluster placement. It sweeps hard2/4/8/16/32,
1/2/4 concurrent 128-bit scratch pairs, 1-/4-byte lanes and seven trip
counts with rotated mode order. Compare within this exact fixture, not
against the older scalar-SWAR or different gateway baseline.

| Group and banks | n=2,048 ordered | Independent | Pinned | Independent code |
| --- | ---: | ---: | ---: | ---: |
| 2, two | 41,186 | 18,658 | 18,658 | 320 B |
| 4, four | 41,186 | 13,536 | 13,024 | 416 B |
| 8, four | 41,186 | 12,253 | 12,252 | 552 B |
| 16, four | 41,187 | 10,589 | 10,845 | 840 B |
| 32, four | 41,187 | 9,757 | 10,141 | 1,416 B |

Times are median CLKR ticks, for byte lanes (the long word-lane medians
agree). Best hard32 independent is −76.31% vs equal hard32 ordered,
and −47.7% vs independent hard2. Code 2,304 to 1,416 bytes, issued
packets 129 to 42, static scheduled cycles 192 to 43; ALS unchanged
(133), WD unchanged (24 words). It actually pairs 16 QP arithmetic
packets and reaches four quad loads/two quad stores in individual
packets, as validated by the emitter's channel metadata. Manual pinning
had one fewer packet but more modeled cycles and took 3.94% longer.
This is a demonstrated throughput difference, not a PMU, instruction
cache, application FPS, or beam-search claim.

Hard32 n=0/1/4/16 medians tie against ordered because the tail stays
scalar; hard2 independent beats matched ordered by 15.06% at 4 and
33.08% at 16. At 40, independent hard8/four banks (441.29 ticks) beats
hard32/four banks (509.29) because eight vectors remain scalar after
the latter's only bulk group. Scratch use was 18/20/24 words for
1/2/4 concurrent pairs. Observed maxima were nonworse only 176/210
independent cells and 179/210 pinned; worst +82.10% and +137.11% at
zero-trip outliers. Do not equate seven observed maxima with p100
guarantees.

Matched emission compile median for hard32/four was 260.0 to 233.4 µs,
yet independent hard2/two was only 58.1 µs. AOT shape/size choice must
therefore stay separate from a small interactive JIT decision. Keep
both selectors off on primary until measured useful on real workloads.

Build with v5 LCC and -DAIR_ENABLE_E2K_BACKEND=ON -DAIR_BUILD_TESTS=ON
-DAIR_EXPERIMENTAL_E2K_UNROLL=ON -DAIR_EXPERIMENTAL_E2K_PACKED=ON. Then:

~~~sh
cmake --build BUILD --target test_e2k_qp_clusters
taskset -c 31 BUILD/test_e2k_qp_clusters
taskset -c 31 BUILD/test_e2k_qp_clusters --bench > qp-clusters.csv
python3 tools/e2k_retbench/qp-clusters-summary.py qp-clusters.csv
~~~

Compare full paired CSV and raw maxima. Never time the QEMU pass.

## AOT burst emission

The optional source pass accepts a complete induction-indexed add/sub
loop only if the writable and both readable spans are proved private,
frame-aligned and disjoint or exactly equal. It recognizes an SSA slot
or a single initialized, aligned, full-word induction home whose
address stays private; the induction home cannot intersect *any*
vectorized span. Calls, break/side exits, opaque effects, escapes,
unsupported frames and block-map requests retain the scalar CFG.
A preheader partial or unknown memory write after the induction
initialization disqualifies the frame-home case. Only the successful
AOT proof sets the internal private burst marker. Unknown, unaligned
and overlapping loops are not assigned false memory independence.

An explicit factor selects a 32/64/128/256/512-byte burst (separate
128-bit values); a masked bound leaves a source-order scalar tail.
The packed region fences both ends, retiring every upper half and
quarantining the per-slice alias tokens from other guest memory/ABI
activity. The backend reserves two four-word scratch banks by default
for source bursts, with explicit four-bank experiments available in
typed test IR; it does not silently apply the calibrated hand kernel.
Only on requested stats traces does it count dual QP/peak LSU occupancy.

The separate small JIT policy never makes a wider memory op or performs
an unbounded compile-time search. It applies the existing exactly-two,
pure loop proof only when at most 48 values/8 blocks and no call,
switch, variable args, bounds handler, assembly or pin are present.
The matched reduction corpus verifies exact results and byte-identical
no-proof fallbacks, including AOT rejection of this JIT selector.
