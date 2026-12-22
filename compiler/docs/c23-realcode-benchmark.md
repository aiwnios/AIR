# AIRcc real-code benchmark snapshot (21 December 2026)

Full runtime + compile-time matrix of `aircc` against GCC, Clang and TinyCC
on the pinned real-project corpus (LZ4, scalar XXH3, zlib, KissFFT, QOI, stb,
minimp3, cJSON, Lua, SQLite scan/index), taken on the merged origin tip
(`dba486f1`; origin `d9f1d77c`) to check for regressions after the December
merge wave. `SOURCES.tsv` pins every upstream revision; no upstream source
was modified.

## Method

- Host: AMD Ryzen 7 7745HX, 16 logical CPUs, Linux x86-64. Shared, loaded
  host: workloads report **CPU time** (`CLOCK_PROCESS_CPUTIME_ID`; Lua uses
  `os.clock`), not wall time. Ratios are paired within a round.
- CPU 12 pinned with `taskset`; 8 matched rounds per workload, compiler
  order shuffled per round with a fixed seed, four GCC A/A pairs per
  workload; one capped compiler process at a time.
- Compilers: `aircc` built from this branch at the merged tip, GCC 16.2.1,
  Clang 23.1.5, TinyCC 0.9.28rc; targets at `-O2 -std=gnu11 -D_GNU_SOURCE`.
- Outputs verified against GCC before timing: **44/44 output gates** and
  **352/352 timed records** matched (KissFFT 2e-6 relative tolerance, all
  others exact). 40/40 builds succeeded.

## Runtime medians (ms, CPU time)

| Workload | AIRcc | GCC | Clang | TCC | AIRcc/TCC | GCC A/A worst |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| lz4 | 344.75 | 72.09 | 70.50 | 729.99 | 0.47x | 2.3% |
| xxhash | 435.98 | 157.97 | 77.81 | 2790.78 | 0.16x | 7.6% |
| zlib | 652.21 | 368.36 | 347.92 | 861.67 | 0.76x | 1.9% |
| kissfft | 492.72 | 259.38 | 260.53 | 637.56 | 0.77x | 4.0% |
| qoi | 309.78 | 159.26 | 174.56 | 337.43 | 0.92x | 8.0% |
| stb | 663.57 | 193.29 | 184.07 | 676.30 | 0.99x | 8.5% |
| minimp3 | 646.97 | 138.86 | 178.04 | 659.67 | 0.98x | 1.5% |
| cjson | 379.97 | 265.50 | 265.80 | 362.15 | 1.05x | 5.1% |
| lua | 1273.21 | 504.57 | 536.31 | 1481.41 | 0.89x | 9.8% |
| sqlite-scan | 276.70 | 135.48 | 153.67 | 404.40 | 0.68x | 4.7% |
| sqlite-index | 453.50 | 224.58 | 236.76 | 631.64 | 0.72x | 3.8% |

Geomean ratios (lower is better for AIRcc): **GCC 2.463**, **Clang 2.519**,
**TinyCC 0.692**. AIRcc is ~2.46x GCC, ~2.52x Clang and ~1.45x faster than
TinyCC.

## Versus the previous snapshots

Previous AIRcc numbers: this branch's 20 Dec-comparable snapshot
(`2.467 / 2.584 / 0.722` for GCC / Clang / TCC) and the original 20 December
publication (`2.630 / 2.692 / 0.747`).

| Comparator | 20 Dec | previous snapshot | now |
| --- | ---: | ---: | ---: |
| GCC | 2.630 | 2.467 | 2.463 |
| Clang | 2.692 | 2.584 | 2.519 |
| TinyCC | 0.747 | 0.722 | 0.692 |

Per-workload GCC ratio against the previous snapshot. The A/A band used for
a flag is the larger of the two runs' bands, since both measurements carry
noise:

| Workload | ratio now | previous | delta | A/A now | A/A previous | flag |
| --- | ---: | ---: | ---: | ---: | ---: | --- |
| lz4 | 4.709 | 4.888 | -3.7% | 2.3% | 4.3% | |
| xxhash | 2.735 | 2.315 | +18.1% | 7.6% | 29.8% | |
| zlib | 1.788 | 1.781 | +0.4% | 1.9% | 7.3% | |
| kissfft | 1.869 | 1.897 | -1.5% | 4.0% | 1.8% | |
| qoi | 1.938 | 2.084 | -7.0% | 8.0% | 2.0% | |
| stb | 3.521 | 3.757 | -6.3% | 8.5% | 1.3% | |
| minimp3 | 4.664 | 4.274 | +9.1% | 1.5% | 8.6% | **REGRESSED** (marginal) |
| cjson | 1.426 | 1.493 | -4.5% | 5.1% | 6.5% | |
| lua | 2.519 | 2.495 | +1.0% | 9.8% | 30.3% | |
| sqlite-scan | 2.039 | 2.105 | -3.1% | 4.7% | 22.4% | |
| sqlite-index | 2.021 | 2.053 | -1.6% | 3.8% | 14.9% | |

Only **minimp3** falls outside its noise band (a 9.1% worse ratio against an
8.6% band): suspect, not confirmed. Against this run's tighter band alone,
xxhash (+18.1% vs 7.6%) and lz4 (-3.7% vs 2.3%) would also flag, but xxhash
was inside the previous run's 29.8% band. No workload is a clear improvement
or regression beyond noise.

## Compile time per project (s)

Wall clock on the loaded host, one sequential build per cell; `A/G` and
`A/C` are AIRcc/GCC and AIRcc/Clang.

| Project | AIRcc | GCC | Clang | TCC | A/G | A/C |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| lz4 | 0.097 | 2.986 | 1.282 | 0.033 | 0.03 | 0.08 |
| xxhash | 0.097 | 0.983 | 0.630 | 0.025 | 0.10 | 0.15 |
| zlib | 0.480 | 2.332 | 1.625 | 0.118 | 0.21 | 0.30 |
| kissfft | 0.065 | 0.328 | 1.233 | 0.031 | 0.20 | 0.05 |
| qoi | 0.048 | 0.229 | 0.178 | 0.024 | 0.21 | 0.27 |
| stb | 0.096 | 0.780 | 0.579 | 0.033 | 0.12 | 0.17 |
| minimp3 | 0.128 | 0.933 | 0.680 | 0.023 | 0.14 | 0.19 |
| cjson | 0.097 | 0.581 | 0.429 | 0.032 | 0.17 | 0.23 |
| lua | 1.297 | 7.265 | 4.772 | 0.375 | 0.18 | 0.27 |
| sqlite | 1.082 | 32.148 | 15.290 | 0.133 | 0.03 | 0.07 |

Totals: AIRcc 3.49 s, GCC 48.6 s, Clang 26.7 s, TinyCC 0.83 s. **No project
is more than 2x slower to compile than GCC or Clang** - AIRcc is faster on
all ten (worst ratio 0.30). It is slower than TinyCC in total (4.2x).

## sqlite3.c peak RSS and CPU

One capped compile (`ulimit -v 4 GiB`), pinned to CPU 12:
**peak RSS 194,224 KiB** (no-reflection baseline ~183 MiB), **CPU 1.06 s**
(0.94 user + 0.12 sys), wall 1.74 s, object SHA-256
`b117aa940f1b1b4a0c77476fee14464e0b30e0b10cdf25a256a7d1745c7c29b3`. This
is back at baseline; the earlier 19 GB type-registration blow-up is gone.

## Reproduce

Pinned external benchmark kit (`run.py`, `summarize.py`, `cases/`,
`SOURCES.tsv`) with `AIRcc` pointed at this branch's `aircc` and
`cases/bench.c`'s clock set to `CLOCK_PROCESS_CPUTIME_ID`; raw records are
`build.csv`, `runtime.csv`, `verify.csv`, `aa.csv`.
