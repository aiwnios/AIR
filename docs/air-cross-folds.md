# Register folds for typed AirCross reductions

The Linux x86-64 SysV AOT [typed SIMD trial](air-cross-simd.md) remains
opt-in. Enable `AIR_CROSS_SSA=1 AIR_CROSS_SSA_ALLOC=1 AIR_CROSS_SSA_SIMD=1`.
The change covers exits from already selected, resident counted-loop plans.
Loop recognition, unrolling, trip and range guards, portable SVEC
specialization and the legacy memory path retain their existing policies.

## Why the reduction is equivalent

* The resident loop still reads exactly the guarded vector prefix, including
  the original access widths for widening loads. The same scalar loop handles
  the remainder. The exit reads only private accumulator values and the
  original scalar seed. Removing the frame temporary introduces no user
  memory access or alias assumption.
* The original lane operation first combines the unrolled accumulators.
  U32 ADD splits each qword into two zero-extended dwords and adds them
  as qwords, preserving carries in the U64 result of `AIR_SVEC_REDUCE`.
  Adding the seed once and then taking the low 32 bits is equivalent to
  wrapping at each scalar step. The original signed or unsigned extension
  restores the scalar state before the tail. U64 addition wraps modulo
  2⁶⁴. XOR is bitwise associative. For narrower XOR, only the low element
  of the folded vector is zero-extended, so high seed bits survive.
* Every exchange pairs disjoint groups. For ZMM, VSHUFI32X4 immediates
  0x4e and 0xb1 exchange halves then adjacent quarters. YMM uses
  VPERM2I128 to exchange halves. Within the low XMM, PSHUFD 0x4e
  exchanges qwords. Further XOR steps combine adjacent dwords, words
  and bytes as needed. Each original lane contributes exactly once to
  the low result. The ZMM path uses AVX-512F without DQ, BW or VL.
* The shared eligibility check requires a concrete source, available ISA,
  unsigned element type and U64 result. ADD accepts 32/64 bits. XOR also
  accepts 8/16 bits on XMM and YMM. The native C driver tests exercise
  64-bit XOR. Direct backend tests exercise all admitted element widths.
* The SysV scratch pair 14/15 is disjoint from arguments 0–7 and AirCross
  colors 8–13 across scalar FP and all vector widths. An actual spill can
  reload into 14. The first dependent write targets 15 before overwriting
  14. A resident source survives a later use. The single scalar transfer
  uses the normal GPR home and existing call and return handling.

## Verification

Run the following on an x86-64 Linux host. The driver runs native code for
supported CPU features and checks generated instructions for all three ISAs.

```sh
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DAIR_BUILD_TESTS=ON -DAIR_BUILD_C23=ON
cmake --build build -j8 --target aircc test_air_cross_alloc
AIR_ALLOC_VERIFY=1 ctest --test-dir build --output-on-failure \
  -R '^(air_cross_alloc|air_c23_cross_simd)$'
```

The driver regression covers O2/O3, 513 lengths, inaccessible pages after
the last element, partial-sum overflow, high-bit seeds, overlap guards,
live FP and disabled paths. Disassembly checks catch final vector stores
even when the allocator reports zero spills. The allocator regression
executes 9,760 direct checks on this host. Each width and operation sees
all one-hot input bits, all ones and 32 pseudo-random vectors, with and
without a forced spill across a clobbering call. A later store checks the
entire original vector. A separate GCC ASan/UBSan build of the test,
`src/air.c` and `src/x64_sysv.c`, linked with the other Release objects,
passed with leak detection and allocation verification.

The broader Release CTest run excluded JVM and APL tests. It passed
494 cases and skipped two s390x cases requiring cross-binutils and the
experimental AIRDB REPL. A separate 24-test run with all three switches
and allocation verification passed, including ABI, VPlan, allocator and
driver checks.

## Measurement protocol

Base `c1690c15198487ebe89c56db4847225b3866d226`, CMake Release,
Ryzen 7 7745HX on a shared host, GCC 16.2.1, Linux. AIRcc binary SHA-256
digests in base and candidate order are
`a6aaa7a5f1317999a4bea0eb11c2afc8ad1d1be12bb6099fd25f3d7514602c61` and
`16d463daa4fd8b642dd82cd5955b75a771edd29fb93872be8de729c456f96177`.

All arms use O3 and the indicated target. Stock is unmodified AIRcc with
default options. Prior and new enable the same three switches on base and
candidate. Only prior versus new isolates the change. GCC uses the same
target and disables FP contraction. Each delta is the median of matched
new/prior percentage changes. A/A is the median absolute percentage
difference on a repeat of the same prior executable. These exploratory
measurements have no confidence bounds.

### Focused results

The three kernels from `tests/c23/cross_simd.py` run 800,000 calls per
sample on CPU 10, varying the start by 0–7 elements and the length by
0–15. Ten rotating rounds per target produced 900 timed observations
with matching checksums. The initial SSE2 U64 sum and XOR comparisons
at lengths 32–47 showed +45.23% and +44.54%. Both take the scalar path
below the 56-element guard. Their entry addresses shifted 16 bytes.
A separate control relinked the exact objects at four matched entry offsets
modulo 64, verified by nm. Five rounds per offset gave 660 observations
including A/A. At 32–47 the paired SSE2 changes fell to −0.13% and +0.27%
against A/A of 1.96% and 3.19%.

At 64–79 elements all kernels enter the vector loop. The table gives
paired changes at each entry offset, their pooled median and A/A.
The largest consistent reductions were in AVX-512 exits. AVX2 XOR
also improved across offsets, with substantial noise. SSE2 was mixed.

| Target | Kernel | 0 | 16 | 32 | 48 | Pooled | A/A |
|---|---|---:|---:|---:|---:|---:|---:|
| x86-64 | sum | +10.77% | -12.40% | -1.63% | -6.96% | -1.63% | 1.96% |
| x86-64 | sum64 | -2.74% | +0.42% | -0.38% | -1.53% | -0.78% | 0.45% |
| x86-64 | xors | -2.85% | -0.72% | -0.10% | -2.32% | -0.94% | 0.60% |
| haswell | sum | -2.47% | -0.48% | +0.82% | -0.37% | -0.35% | 5.38% |
| haswell | sum64 | +1.52% | -0.02% | +1.39% | -0.20% | +0.17% | 3.77% |
| haswell | xors | -19.99% | -13.49% | -17.97% | -19.12% | -18.55% | 15.57% |
| skylake-avx512 | sum | -34.57% | -20.98% | -20.96% | -32.16% | -26.99% | 3.38% |
| skylake-avx512 | sum64 | -24.92% | -17.46% | -14.32% | -23.62% | -17.42% | 1.97% |
| skylake-avx512 | xors | -24.40% | -16.25% | -15.59% | -24.58% | -17.67% | 1.96% |

### Project results

The [pinned projects](../bench/projects/SOURCES.tsv) used the existing
`bench/projects/run.py` translation units, defines and iteration counts on
CPU 6. libdeflate uses the generic matchfinders and shared GCC driver from
`ssa_alloc.py` with 48 repetitions. xxHash uses the harness's scalar source
configuration. SQLite runs the scan and index cases from the same binary.
No optimization-report flags were enabled. The harness rotates build order
and reverses execution order on alternate runs. It checks every warmup and
timed output against GCC. The candidate with default options matched stock
objects and executables. With only SIMD disabled and the other two switches
enabled, all 16 object pairs matched. Separate trace builds with allocation
verification reproduced all 16 candidate objects.

At `-march=x86-64`, libdeflate's `deflate_compress_lazy_generic` replaces
a 16-byte store and four stack reads with the XMM fold. The frame allocation
drops from 0x138 to 0x128. At `-march=skylake-avx512` the two libdeflate
reductions actually use YMM and now finish with VEX.128 instructions after
combining the halves. Linked text is unchanged at both targets. No other
project's object hash changed between prior and new, including both SQLite
workloads. Observed differences there measure variability. The results
do not establish an application speedup.

Runtime medians in ms, six samples per cell and arm, including six A/A
repeats of prior. The paired change can differ from the ratio of medians.
All 300 observations matched GCC. Outputs were `3897dfe24e0b4767`
(libdeflate), `34af55a3215312fd` (xxHash), `7452310 acc0917c5a6c2f49`
(LZ4), `85940939` (SQLite scan) and `40959358` (SQLite index).

| Target | Workload | Stock | Prior | New | GCC | Paired | A/A |
|---|---|---:|---:|---:|---:|---:|---:|
| skylake-avx512 | libdeflate | 669.20 | 679.48 | 689.83 | 162.24 | +0.58% | 0.78% |
| skylake-avx512 | xxhash | 265.99 | 264.68 | 264.76 | 76.01 | +0.07% | 0.28% |
| skylake-avx512 | lz4 | 377.64 | 330.39 | 329.92 | 151.79 | -0.01% | 0.09% |
| skylake-avx512 | sqlite-scan | 501.86 | 496.15 | 490.08 | 255.52 | +0.09% | 0.94% |
| skylake-avx512 | sqlite-index | 737.16 | 748.60 | 777.03 | 432.73 | +2.68% | 0.69% |
| x86-64 | libdeflate | 719.04 | 707.63 | 700.79 | 173.20 | -1.11% | 4.56% |
| x86-64 | xxhash | 254.67 | 257.95 | 259.49 | 166.70 | -0.90% | 1.83% |
| x86-64 | lz4 | 387.62 | 348.13 | 350.25 | 151.90 | -1.61% | 5.95% |
| x86-64 | sqlite-scan | 498.38 | 491.99 | 499.93 | 251.14 | +1.14% | 2.32% |
| x86-64 | sqlite-index | 748.83 | 733.14 | 750.41 | 440.64 | +0.02% | 0.71% |

Compiler CPU / wall in ms per project, excluding link, disassembly and
execution. AIR columns are medians of three builds. GCC was built once
per cell, so these compile times are indicative. A/A compiler runs were
independent prior rebuilds with identical objects and executables.

| Target | Project | Stock | Prior | New | GCC |
|---|---|---:|---:|---:|---:|
| skylake-avx512 | libdeflate | 75.86 / 76.59 | 78.51 / 79.25 | 78.74 / 79.51 | 6074.56 / 6077.55 |
| skylake-avx512 | xxhash | 94.11 / 94.84 | 95.70 / 96.41 | 96.31 / 97.00 | 3803.60 / 3805.92 |
| skylake-avx512 | lz4 | 250.93 / 251.75 | 265.14 / 265.95 | 274.21 / 275.13 | 10653.04 / 10657.69 |
| skylake-avx512 | sqlite | 1889.96 / 1891.36 | 1993.32 / 1994.71 | 1986.98 / 1988.40 | 77506.96 / 77533.77 |
| x86-64 | libdeflate | 77.50 / 78.58 | 86.29 / 87.11 | 79.12 / 79.95 | 5652.61 / 5655.70 |
| x86-64 | xxhash | 100.28 / 101.11 | 106.07 / 106.90 | 107.37 / 108.18 | 3022.66 / 3024.97 |
| x86-64 | lz4 | 257.66 / 258.59 | 267.25 / 269.84 | 268.31 / 269.28 | 8539.67 / 8543.54 |
| x86-64 | sqlite | 1947.87 / 1949.34 | 2087.60 / 2089.05 | 2057.87 / 2059.47 | 75582.12 / 75613.77 |

The raw run bundle includes the harnesses, object and executable hashes,
disassemblies, traces and per-observation timings. SHA-256 digests for
the two project CSVs, in runtime and compile order, are
`d5ff185a094485a3d4877041a9ecb5e13d91e821b722969c2317fde229839aa4` and
`c312116f7eb37888c82a56c6458d35a36f83dd28f39c7c87492126744228ffba`.
