# Experimental e2k counted-loop unrolling

The default e2k backend still emits the original loop. Building with
`-DAIR_EXPERIMENTAL_E2K_UNROLL=ON` makes the experiment available; callers set
`AirFunction.e2k_unroll_factor` to 2 or 4 explicitly. `AIR_E2K_UNROLL_EXACT2` is a
separate, restricted policy for a proved two-trip integer leaf. It rejects
memory operations, oversized bodies, and more than two arithmetic operations
per lane that could survive literal substitution. It is not a general
profitability guarantee.

The [MCST guide §6.3.1][guide] explains why grouping logical iterations helps
VLIW issue. [§6.3.4][recurrence] also distinguishes independent ALU work from
real memory or arithmetic recurrences. This pass does not reassociate
floating point, assume independent addresses, use speculative accesses, or
change the custom software guest ABI. The existing prepared CTPR2 path handles
the wide backedge.

## What is proved before copying

The first candidate is a one-block post-test loop or a straight-line body
with a pure separate test. The loop has one syntactic preheader, no escaped
labels, one full-width unit increment, and a stable comparison bound. A
signed or unsigned order test is required before interpreting `bound - IV`
as exact unsigned distance. If distance exceeds the group size, every
omitted iteration test would have passed, the wide increments cannot
overflow in comparison order, and at least one original iteration remains.
The original scalar CFG handles short/zero-trip and wrap cases and the last
one to four iterations. Neither source block IDs nor executable source label
offsets are fabricated.

Mutable variables need preheader initialization. Addressable locals are
accepted only when direct, aligned and nonescaping with full-word preheader
initialization, and when all stores in the body are proved disjoint local
words or the unique update itself. Indirect writes in that case are rejected.
Ordinary copied loads/stores stay in source memory issue order, even when
an earlier load's result is unused, while nonfaulting integer arithmetic
can share issue packets between iterations. Calls, raw assembly, atomics,
faulting arithmetic, bounds reporters and other opaque work do not qualify.

If a call-free self-loop instead has an exact small constant span, the
copy replaces that loop in place. There is no guard, alternate body, or
cleanup loop. Literal induction lanes are substituted without reassociating
the recurrence. The initial result and surrounding code stay stock for
unsupported or failed transforms. Only one bounded loop per function can grow.

## Physical measurements

E8C2 model 9 rev 3, CPU 31 pinned, LCC 1.29.16. Two reversed orders, compiler
and runtime medians within each run; the table averages the paired medians.
The timer measures generated guest execution plus one gateway entry per
batch, not GUI performance. CLKR values are ticks per original iteration.
No emulator timing is used for claims. Exact trip tests use the same
synthetic integer and aliased-memory kernels.

| Dynamic test (2048 trips) | Stock | 2× | 4× | Stock → 4× emission |
|---|---:|---:|---:|---:|
| Integer reduction | 11.105 | 9.118 | 8.122 | 58.0 → 177.0 µs |
| Dependent integer chain | 14.105 | 12.617 | 11.870 | 60.1 → 189.8 µs |
| Ordered overlapping memory | 12.105 | 11.616 | 10.369 | 63.8 → 207.8 µs |

At 1/4/8 trips the dynamic guard costs more than it saves. All three eventually
win at 64 or more trips in the tested sample. For the reduction body, the
original image grows 176 → 488 → 616 B, but a group uses 10 or 16 packets
instead of the stock 6 per iteration after excluding the one-time scalar
preparation (r1's original CSV included it). The wide bodies fit the same
22-GPR window without spills; static ALS slots per issued body packet
increase from 1.83 to 2.00 to 2.25. The source copy/optimizer/allocator/encoder
pipeline runs once on success. Its extra compile work comes from larger
IR, more scheduler nodes and more packets/fixups, not recompiling the
stock candidate. The fresh-mapping first-call control was 16.8 → 14.1 →
12.8 µs for this kernel at 2048 trips; it is not a measured I-cache flush.

| Exact trip | Reduction (emit µs) | Dependent integer (emit µs) | Aliased memory (emit µs) |
|---|---:|---:|---:|
| Two, stock → unrolled | 58.0 → 50.3 | 60.1 → 58.4 | 63.8 → 70.6 |
| Four, stock → unrolled | 58.0 → 65.4 | 60.1 → 80.4 | 63.8 → 109.3 |

The exact two-trip reduction used 128 instead of 176 B; its hot cost
went 111.55 → 105.04 ticks/iteration including entry. An exact four-trip
loop reduced runtime in all three shapes but failed the compile gate.
The dynamic 2×/4× policies also fail that gate. Do not select either by
default on this evidence. The restrictive `exact2` opt-in is the only
policy drawn from a measured compile winner.

## Reproduce

Enable the e2k backend, this experiment and AIR tests in CMake. Build
`test_e2k_unroll`. On a real E8C2:

```sh
taskset -c 31 ./test_e2k_unroll
taskset -c 31 ./test_e2k_unroll --measure 0
taskset -c 31 ./test_e2k_unroll --measure 2
taskset -c 31 ./test_e2k_unroll --measure 4
# Reverse the order, then compare fixed trip counts separately:
taskset -c 31 ./test_e2k_unroll --measure 0 2
taskset -c 31 ./test_e2k_unroll --measure 2 2
taskset -c 31 ./test_e2k_unroll --measure exact2 2
taskset -c 31 ./test_e2k_unroll --measure 0 4
taskset -c 31 ./test_e2k_unroll --measure 4 4
```

In the CSV, factor 1 means `exact2`; the final `exact` column records actual
selection, including refused shapes. Do not compare different shapes or infer
application FPS. The parity driver also works with the matched MCST QEMU.
It checks page-sensitive branches, original block maps, wrap boundaries,
loop entry polarity, memory ordering and aliases against independent C.

[guide]: https://dev.mcst.ru/book/chapter6.html#vliw-oooss
[recurrence]: https://dev.mcst.ru/book/chapter6.html#id6
