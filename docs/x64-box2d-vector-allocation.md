# x86-64 vector register allocation: Box2D

Base: `33a4848f0caab72c60365881c154fb2bbdd60254`. Measurements are for the unmodified upstream Box2D 3.0.0 engine, not a stand-in vector loop. See `bench/projects/box2d.py` for the pinned inputs, build flags, single-worker scenes and output oracle.

## What was wrong

The whole-function global allocator admitted scalar floats but rejected a function as soon as it saw a short-vector value. Simply deleting that check would have been incorrect: the allocator reserved a single eight-byte word for a spill and could coalesce or recycle it without considering width. The emitter already knew full-width spill instructions. It could have written a 32-byte value over the following 24 bytes of someone else's spill.

The ordinary named-XMM allocator also stopped after ten candidates when its coloring alternative declined. A long function with many scalar or vector locals could therefore get fewer register homes than a shorter function. Finally, the old allocation census ran partway through allocation. A count of zero there did not mean the emitted function had no stack traffic.

## Allocation contract

* XMM, YMM and ZMM are aliases of one physical register bank. Spill storage is counted in eight-byte words; a 128-, 256- or 512-bit value consumes two, four or eight words. Separate width classes prevent unsafe subword recycling or coalescing. A naturally aligned *slot index* does not imply the hardware stack pointer is aligned to 64 bytes; full-width stack moves are unaligned.
* SysV has no preserved XMM register. Win64 preserves only the lower 128 bits of XMM6–15. The wide upper bits cannot be assumed to survive a call, `vzeroupper` or a scalar save. A value that stays in a volatile register on both sides needs a matching full-width save before that call and reload after it. Don't infer this from there being a split somewhere else in the function.
* Common, repeatedly used local vector values can use a bounded single-call bridge. Unproved barriers and unsupported ABIs retain the existing safe memory path. Scalar use of a named XMM does not establish a wide home.
* Final allocation statistics count storage reserved, including register bridges. Static stack offsets, emitted stack-memory instructions and measured dynamic traffic answer different questions; report them separately.

## Frontend and memory findings

`AIR_V128_STORE` is a side-effect instruction. Its own result type does **not** encode the size it writes. Alias checking must take its memory footprint from the stored vector. A cached load must be invalidated if even the last byte overlaps. The focused tests include stores affecting the upper part of a 256- or 512-bit access.

In the SSE2-only engine, SIMDe expresses some 256-bit operations as two 128-bit operations inside a C aggregate. Merely admitting more of these helpers to the inliner removed calls but expanded the contact solver from 7,555 to 12,920 static instructions at O3. Instead, the frontend models the two pieces separately through private, fixed-offset copies. It only rewrites a wrapper when both returned pieces, their inputs and the order of both operations are proved. It does not infer operation semantics from a function name, reorder floating-point operands, drop unknown writes or read uninitialized bytes. SROA prioritizes compound records over the fields it just emitted so its bounded worklist can reach the rest of the same loop.

## Verification and interpretation

`tests/test_x64_global_alloc.c` constructs 20 distinct vector values, keeps them live across an externally implemented clobber and checks three complete output regions and their guards byte-for-byte. The widths are mixed; checking only lane zero would miss this failure. `tests/test_air_aa.c` covers forwarding and invalidation. `tests/c23/native_simd_inline.py` exercises both the packed by-value case and a helper whose volatile side effect must survive.

The physics benchmark uses one GCC-built driver for every engine. The entire engine is rebuilt with each compiler/ISA, and all four scene outputs must agree with the upstream-oracle checks. Compare native AVX2 against native AVX2, and the SSE2 fallback against SSE2; do not aggregate those two into a native-code speedup. Always include a duplicate baseline arm, run single-worker on the same core, and distinguish runtime from compile cost.

## Matched wall times

Seven measured rounds per scene after warm-up, randomized engine order within each round, Ryzen 7 7745HX on Linux (CPU 12 with the SMT sibling monitored). Each engine was rebuilt from the same 35 upstream TUs. GCC 16.2.1 built the common driver for both compilers. Reject the *whole group* if any process CPU/wall utilization falls below 97%, sibling activity exceeds 25% or CPU temperature reaches 90°C. All runs, including rejected groups, produced the same expected output. V6, an experimental alternative, was byte-identical to V5 on all 140 translation units; it is not an independent speedup.

Stock = pinned main, V2 = allocator/alias changes, V5 = V2 plus private packed-pair proof and SROA ordering. Times are medians in milliseconds. The relative column is the median of paired V5/GCC ratios, not the ratio of separate medians.

| ISA / tier | Scene | Stock | V2 | V5 | GCC | V5 / GCC | A/A range | Kept |
|---|---|---:|---:|---:|---:|---:|---:|---:|
| avx2-O3 | large | 63.2 | 62.2 | 62.7 | 35.4 | 1.768× | 0.949–1.057 | 7/7 |
| avx2-O3 | many | 241.0 | 237.1 | 237.1 | 129.8 | 1.834× | 0.963–1.019 | 7/7 |
| avx2-O3 | joints | 59.3 | 59.0 | 59.2 | 27.8 | 2.128× | 0.982–1.010 | 7/7 |
| avx2-O3 | queries | 46.7 | 47.4 | 47.2 | 38.0 | 1.245× | 0.978–1.032 | 7/7 |
| avx2-O2 | large | 66.1 | 63.6 | 63.2 | 35.0 | 1.810× | 0.986–1.008 | 7/7 |
| avx2-O2 | many | 252.8 | 243.6 | 244.8 | 130.2 | 1.868× | 0.970–1.043 | 7/7 |
| avx2-O2 | joints | 58.3 | 57.8 | 57.9 | 27.8 | 2.091× | 0.987–1.089 | 7/7 |
| avx2-O2 | queries | 46.9 | 46.3 | 47.0 | 38.5 | 1.218× | 0.996–1.020 | 7/7 |
| sse2-O3 | large | 1,684.7 | 1,679.4 | 1,170.7 | 119.3 | 9.812× | 0.998–1.001 | 7/7 |
| sse2-O3 | many | 6,514.5 | 6,503.4 | 4,515.7 | 455.6 | 9.917× | 0.999–1.004 | 7/7 |
| sse2-O3 | joints | 59.6 | 62.5 | 62.4 | 28.9 | 2.165× | 0.993–1.008 | 7/7 |
| sse2-O3 | queries | 47.1 | 46.0 | 46.9 | 38.7 | 1.210× | 0.980–1.032 | 7/7 |
| sse2-O2 | large | 1,682.3 | 1,684.7 | 1,203.5 | 118.5 | 10.131× | 0.996–1.003 | 7/7 |
| sse2-O2 | many | 6,507.4 | 6,509.2 | 4,646.3 | 452.8 | 10.261× | 0.996–1.001 | 7/7 |
| sse2-O2 | joints | 60.5 | 60.3 | 60.4 | 28.8 | 2.098× | 0.978–1.010 | 6/7 |
| sse2-O2 | queries | 46.8 | 46.9 | 47.0 | 38.9 | 1.213× | 0.978–1.029 | 7/7 |

The wrapper proof changes only the SSE2 contact-solver object at both tiers. The large and many-pyramid scenes take about 29% less time at O2, 31% less at O3. SSE2 O3 joints are about 5% slower; that regression is already present in V2, before wrapper compaction. AVX2 saw **no** additional benefit from wrapper compaction: all native V2 and V5 engine objects compare byte-for-byte equal. Native AVX2 queries meet 1.5× GCC, but the other three scenes still do not in this checkpoint.

## What the hardware profile says about native AVX2

Each counter below is the median of three measured-region runs of exactly the
same O3 scene against GCC. Setup and teardown were outside the perf counter
group; all outputs matched. These are ratios of dynamic totals, not static
object-file counts.

| Scene | Cycles | Instructions | Branches | Branch misses |
|---|---:|---:|---:|---:|
| Large pyramid | 1.81× | 1.93× | 1.75× | 1.06× |
| Many pyramids | 1.88× | 1.94× | 1.76× | 1.14× |
| Joints | 2.18× | 1.85× | 1.44× | 1.12× |
| Queries | 1.22× | 1.94× | 1.49× | 1.02× |

On many pyramids, `b2GatherBodies` accounted for 16.9% of AIR cycles and 7.8%
of GCC cycles (percentages have different denominators). Among 2,309 AIR samples
attributed to that function, 87.0% of sampled cycle weight landed immediately after the 32-byte load
of a just-constructed eight-float value. In `b2SolveRevoluteJoint`, 38.9% of
the function's sampled cycle weight landed at the copy-out following an eight-byte reload
of a pair of freshly stored floats. Sampling skid means neither observation
alone proves a store-forwarding stall. The isolated candidate eliminates the
former chain without changing any benchmark or source-level FP operation.

### Allocation-provider compatibility

The ordinary allocator uses `AirValue` IDs, whereas the cross-SSA allocator builds graph nodes with its own synthetic IDs. A graph node carries its spill width explicitly. Never index a function's original `v[]` by a cross-SSA graph ID. Also, a caller-supplied cross-SSA vector plan owns its preassigned accumulator registers: keep its established in-place emitter instead of independently recoloring the same accumulator into a temporary and copying it back. `air_c23_cross_simd` checks that the arithmetic actually updates the assigned XMM/YMM/ZMM register, not just that the allocator's abstract spill count looks good. `air_c23_cross_alloc`, `air_c23_cross_sums`, `air_cross_alloc`, and `air_apl` exercise the other producer paths.
