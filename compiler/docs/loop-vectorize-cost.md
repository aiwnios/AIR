# Counted-loop vectorization cost/benefit

Measured on the x86-64 Linux host with `aircc -O2 -c`, pinned to one core.
Instruction counts come from `perf stat -e instructions:u`; CPU time from
`/usr/bin/time` (10 ms resolution). A/A controls are repeated runs of the
same configuration.

## Compile-time overhead

| Workload | Configuration | Instructions (median) | User CPU (median) | Object size |
| --- | --- | --- | --- | --- |
| SQLite amalgamation (8.7 MB) | off | 5,094,659,052 | 0.64 s | 1,725,544 B |
| SQLite amalgamation | on | 5,095,421,342 | 0.64 s | byte-identical |
| loop-heavy fixture (120 fns) | off | 163,278,985 | 0.025 s | 47,736 B |
| loop-heavy fixture | on | 519,355,549 | 0.080 s | 149,984 B |

- SQLite: **+762,290 instructions (+0.015%)**, no measurable CPU-time
  change, and the object is byte-identical. A/A spread was 22k instructions
  off/off and 284k on/on, so the effect is small but above A/A noise. Since
  the emitted object is identical, no SQLite loop matched the recognized
  shapes; the cost is matching only.
- Loop-heavy fixture (every function is a vectorizable fill/map/sum at
  widths 1/2/4/8): **+356.1M instructions (+218%)**, CPU 0.025 s -> 0.080 s,
  code size 3.14x. A/A spread was 4.7k off/off and 6.3k on/on.

## Runtime benefit

Loop-heavy fixture, 200 rounds over 4096-element arrays (median of 5):
scalar 0.52 s, vectorized 0.13 s, **4.0x faster**. The A/A runtime spread
was 0.32-0.53 s scalar and 0.09-0.16 s vector.

AIR-level microbenchmarks (n = 1,048,576, best of 5, one loop per function):

| Shape | SSE2 path | AVX2 path |
| --- | --- | --- |
| fill u32 | 6.2-6.5x | 12-17x |
| map xor u32 | 4.7-5.6x | 8-10x |
| sum u64 | 2.9-3.8x | 6.4-8.6x |

The ranges span runs; the host clock is not stable enough for tighter
claims. AVX2 is selected only when CPUID and XCR0 prove OS-enabled YMM
state, otherwise the SSE2 path runs.

## Recommendation

General code pays essentially nothing (SQLite: +0.015% instructions,
byte-identical output) while loop-dense code pays 3x code size and compile
time but gains 4x runtime. The win/overhead ratio is excellent for hot loops
and neutral elsewhere, but the code-size growth means it is not a free
lunch at the current 4-chunk unroll.

- Enable by default for **AOT -O2/-O3** only, keeping the per-function cap
  (one loop, 4 chunks) and the explicit `--no-air-loop-vectorize` opt-out.
- **Tier 1 JIT** is enabled with the capped policy: unroll 2 and at most 48
  new IR values (1.15x code, +36% JIT compile CPU in the synthetic worst
  case). `AirTierConfig.vectorize_loops < 0` opts out; `vectorize_unroll`
  and `vectorize_max_values` override the caps. Cap 64 measured ~2.06x JIT
  latency, so it is not the default.
- Next lever: lower the unroll for cold loops or add a size budget so the
  3x code growth is paid only when the runtime win is likely.
