# Portable integer folds and typed vector memory operands

The [SysV typed allocation trial](air-cross-simd.md) stays off by default.
The comparison point is signed commit
`9ffa2fc041fae90fbaf6b5938498ee53efde6da2`. No loop selection, trip
guard, alias check, tail, unroll factor or calling convention changed.

## Where the scratch space went

For portable input with vector slots, the internal AOT entry
`air_compile_cross_simd` first chooses the usual target width. Previously
`air_lower_svec_copy` always expanded a horizontal reduction to a frame
store, lane reloads and a scalar tree. The trial can now remap the original
reduction to the specialized input and keep it until instruction selection.
The scratch sizing pass uses the same predicate, so a remaining extract,
scalar tree or two-vector operation still gets its full allocation.
Only retained reductions bypass a second specialization. Width and type
are checked again at typed allocation and emission. A rejected trial
discards its clone and retries the ordinary path.

* Results must be signed or unsigned 64-bit integers. ADD accepts U32
  and both 64-bit types. U32 lanes widen before addition to keep every
  carry. Signed and unsigned 64-bit addition have identical low bits.
  Signed narrow sums still sign-extend each lane in the scalar tree.
* XOR accepts signed and unsigned 32/64-bit lanes and, on SSE2 and
  AVX2, 8/16-bit lanes. The XOR of the sign bits is the result sign bit,
  so one final sign extension gives the same 64 bits as extending each
  signed input first. Unsigned lanes use zero extension.
* SSE2 uses XMM, AVX2 uses YMM and AVX-512F uses ZMM without requiring
  BW, DQ or VL. The [register fold](air-cross-folds.md) reads the
  original vector, uses reserved vector temporaries and returns a GPR
  value. Later uses still see the source. Live ranges crossing calls
  retain their full-width spill requirements. Untyped input, ordinary
  compilation, JIT, NEON and RV64 retain their existing specialization.

## What reaches the C driver

No C23 translation unit in this census produced a portable reduction.
The counted-loop planner creates a concrete reduction after specialization.
Its exit already used register folds in the base. The recurring cost in
the body was an explicit unaligned vector load immediately consumed by
an integer ADD. For example, in libdeflate's lazy compressor the pair
`vmovdqu ymm0,[rdx]` and `vpaddd ymm8,ymm8,ymm0` becomes
`vpaddd ymm8,ymm8,[rdx]`.

The typed emitter accepts only a full-width, non-widening load followed
in the same block by a matching 32/64-bit integer ADD or XOR. The last
use is the immediately following instruction and the loaded value occurs
only on the right. The left vector and address already occupy registers
in distinct classes. No segment move, call, store or other instruction
can intervene. The AVX2 or AVX-512F memory operand reads the same bytes
once with the original unaligned access semantics. SSE2 keeps its separate
load because legacy packed arithmetic can require alignment. Allocation,
destination spills and scalar tails are unchanged.

## Checks

Use the [CMake Release configuration](air-cross-folds.md) and run

```sh
cmake --build build -j8 --target aircc test_air_cross_alloc test_air_svec
AIR_ALLOC_VERIFY=1 ctest --test-dir build --output-on-failure \
  -R '^(air_cross_alloc|air_svec|air_c23_cross_simd)$'
```

The allocator test exercises both sides of the scratch decision, live
sources across opaque clobbers, later stores, high bits, unaligned buffers,
spilled operands, duplicate uses and segment moves. The driver checks
O2/O3, lengths 0 through 512, protected pages, aliasing and disassembly.
On Chopped, 66 focused CTests passed with allocation verification and
again with all three trial switches set. The allocator test also passed
with GCC ASan, UBSan and leak detection on the test, compile entry and
SysV encoder linked with the remaining Release objects.
A separate direct probe executed
1,000 vectors per case on x86-64 and via QEMU on NEON and scalar RV64.
Ordinary code bytes matched the base in all ten target/operation cases.

For a two-block portable load, slot transfer and fold, the following
sizes include the return sequence. Each trial removed the vector frame
store and all lane reloads.

| Width | U32 ADD bytes, base → new | I32 XOR bytes, base → new |
|---|---:|---:|
| SSE2 | 52 → 53 | 56 → 39 |
| AVX2 | 97 → 62 | 103 → 53 |
| AVX-512F | 269 → 82 | 283 → 69 |

## Corpus and timings

The native `aircc -O3` census covered 64 translation units for each of
`x86-64`, `haswell` and `skylake-avx512`. Cases were libdeflate, stb
truetype, stb image, zlib, Lua, LZ4, xxHash, QOI, cJSON, KissFFT,
minimp3 and SQLite. All 192 default objects and all 192 with scalar
AirCross allocation enabled and SIMD explicitly disabled matched their
respective base objects byte for byte. With all three switches enabled,
188 matched. Only libdeflate and stb truetype changed on the two AVX
targets. Each lost six and two explicit loads respectively. Executable
text shrank by 32 and 16 bytes on Haswell, 48 and 16 on Skylake AVX-512.

The machine was a shared Ryzen 7 7745HX, Linux, CPU 6, GCC 16.2.1.
The project sources were libdeflate `78051988f96d` and stb `21866938dc82`.
The same GCC O2 driver from `bench/projects/cases/ssa_reductions.c`
linked against each library. Generic libdeflate used the same feature
undefines as the project harness. GCC kept its compiler identity and
used `-ffp-contract=off`. Level 6 used 48 iterations and the rasterizer
used 256. A second driver changed only the compression level to 10
and used one iteration. Separate debugger runs reached both lazy
compressor additions, all four near-optimal merge additions and both
rasterizer additions on each AVX target. Every output passed inflation
or pixel verification and matched GCC, with digests `3897dfe24e0b4767`
(level 6), `59c5a190a9a5f43d` (level 10) and `2840b17d2cc09025` (stb).

Stock is the base with default switches. Base and new both enable
`AIR_CROSS_SSA=1 AIR_CROSS_SSA_ALLOC=1 AIR_CROSS_SSA_SIMD=1`. Times
below are median milliseconds inside the workload. The last columns are
the median paired new/base change and median absolute same-executable
A/A change. Positive change means slower. Level 6 and stb each used five
build rounds and three runtime pairs per round. The final compiler
reproduced the timed objects and executables byte for byte. Level 10
used six additional pairs after builds finished.

| Target | Case | Stock | Base | New | GCC | Paired | A/A |
|---|---|---:|---:|---:|---:|---:|---:|
| Haswell | level 6 | 665.86 | 679.22 | 678.89 | 157.93 | +0.13% | 0.29% |
| Haswell | level 10 | 748.49 | 754.53 | 764.46 | 195.79 | +1.39% | 0.27% |
| Haswell | stb | 828.95 | 836.06 | 836.54 | 248.60 | +0.00% | 0.32% |
| Skylake AVX-512 | level 6 | 664.24 | 676.27 | 674.82 | 161.54 | −0.36% | 0.55% |
| Skylake AVX-512 | level 10 | 746.17 | 758.96 | 755.79 | 198.64 | −0.34% | 0.27% |
| Skylake AVX-512 | stb | 828.11 | 835.98 | 837.12 | 245.63 | −0.02% | 0.10% |

Compilation is separate. Entries are median child CPU / elapsed ms
for the library translation units only, including compiler startup,
excluding driver and link. Five rotating AIR builds per arm included
an independent A/A rebuild. GCC was built once per project and target.

| Target | Library | Stock | Base | New | GCC |
|---|---|---:|---:|---:|---:|
| Haswell | libdeflate | 76.16 / 76.94 | 78.85 / 79.55 | 78.97 / 79.76 | 6306.44 / 6310.80 |
| Haswell | stb | 113.39 / 113.81 | 115.20 / 115.55 | 114.92 / 115.28 | 4234.30 / 4236.91 |
| Skylake AVX-512 | libdeflate | 76.22 / 76.99 | 79.28 / 80.12 | 79.58 / 80.33 | 6067.04 / 6069.93 |
| Skylake AVX-512 | stb | 112.15 / 112.57 | 115.22 / 115.64 | 114.89 / 115.28 | 4221.78 / 4224.35 |

The first ten level 10 pairs gave +1.23% (0.16% A/A) on Haswell and
+0.06% (0.83% A/A) on Skylake AVX-512. The latter overlapped a build,
so the table reports the repeat. Haswell showed a repeatable slowdown
with the ordinary link. The entry of `deflate_compress_near_optimal`
moved 32 bytes there and 48 bytes on Skylake AVX-512. A separate
control relinked the same objects with leading padding and checked
the entry offset modulo 64 with `nm`. Each offset used four pairs.
This matches the compression entry only. Internal loop addresses and
other functions can still differ.

| Target | Offset 0 | 16 | 32 | 48 | Pooled | Pooled A/A |
|---|---:|---:|---:|---:|---:|---:|
| Haswell | −0.23% | −0.31% | +1.09% | +0.66% | +0.30% | 0.21% |
| Skylake AVX-512 | +7.96% | −6.50% | +6.59% | −8.29% | +0.10% | 0.11% |

Both targets change sign with placement. The evidence supports removal
of explicit loads in active code and scratch traffic in the portable
probe. It establishes no robust runtime gain. A useful next experiment
would vary hot loop alignment independently of function placement.

AIRcc SHA-256 for the base was
`16d463daa4fd8b642dd82cd5955b75a771edd29fb93872be8de729c456f96177`.
The final build was
`6f0a51e521f96ab738e58c0f4c9229a13f15089138cefb14ed5b4250ad8e12cb`.
