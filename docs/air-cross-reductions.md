# AirCross reductions in libdeflate and stb_truetype

The starting point is the [typed SIMD allocator](air-cross-simd.md) at
`417921a8d70bc9ddfb2cdf61e5cfab7eb2a526cd`, based on
`b8c0b4833440b83513025bdeb6b8c401becad81f`. The same three opt-in switches
and native SysV AOT restrictions apply. The experiment keeps the existing
loop shape, access, cost, trip, overflow and scalar-tail checks.

## Where the loops were missed

* In libdeflate's `calculate_min_match_len`, the loop at
  `lib/deflate_compress.c` line 2352 counts the 256 entries of a byte
  presence table. The C frontend promotes the unsigned byte to int and
  then to unsigned. The old reduction matcher expected a 32-bit load for a
  modulo-32 sum. Reject tracing identified the straight-line recipe builder.
  The separate 32-bit frequency sum at line 2370 already activated in
  `deflate_compress_lazy_generic` with the previous compiler.
* In `stb_truetype.h` line 3622, `stbtt__rasterize` adds signed 32-bit
  winding counts before allocating edges. Both the load and the sum have
  explicit sign extensions. The old matcher only recognized a zero-extended
  sum. After matching the sum, a second rejection appeared during AirFlow
  validation. A dead instruction had become a NOP while retaining its F32
  result type. The private scheduled trial now clears stale NOP fields
  before validation. A NOP still cannot define a live operand.
* Other apparent candidates require different proofs. SQLite's
  `pager_cksum` walks backwards by 200 bytes, Lua's table-size search
  observes intermediate prefix sums, and the Vorbis page parser reloads a
  memory bound. Those cases keep their original paths.

## Lowering and boundaries

The new matcher requires one data write, one load, one accumulator read
feeding the add directly, and matching scalar types. An explicit sign or
zero extension after each add permits reassociation modulo 2³². A load's
promotion must preserve all low 32 bits. Narrowing a word to a byte,
truncating the accumulator to 16 bits, or dropping a signed widening
conversion would violate that condition. Signed partial sums can wrap in
SIMD lanes while every scalar prefix stays in range. Restore the sign of
the low 32 bits after including the original seed and before the scalar tail.
The 32-to-64 unsigned case instead keeps the carries in 64-bit lanes.

| Input and accumulator | Vector operation | Input bytes per chunk |
|---|---|---:|
| unsigned byte to unsigned 32 | VPMOVZXBD, VPADDD | 8 |
| unsigned word to unsigned 32 | VPMOVZXWD, VPADDD | 16 |
| unsigned 32 to unsigned 64 | VPMOVZXDQ, VPADDQ | 16 |
| signed 32 to signed 32 | PADDD or VPADDD | 16, 32 or 64 |

Widening loads require the existing AVX2 YMM form, including on an
AVX-512 target with AVX2. The input access width sets the stride, while
the result width sets the number of elements. The memory coverage check
requires an exact match between each widening source and its access.
Unsupported combinations retain fallback.

For YMM sums the private plan feeds a concrete 32-byte value to the
existing `AIR_SVEC_REDUCE` operation. Input SVEC still goes through
specialization before planning. The backend checks the concrete source,
feature bit, element and result types and ADD operation. Two reserved
scratch registers combine pairs of unsigned dwords into qwords, swap
128-bit halves, then swap qwords and transfer the low result to a GPR.
Qword input skips the first step. No frame scratch is reserved for these
folds. The subsequent [register folds](air-cross-folds.md) extend this
approach to SSE2, AVX-512F and XOR.

## Paired measurements on Chopped

The compiler SHA-256 was
`6d89a946fdd7fc2f91d38826e78a9c2fd535ea5e206216e275f532086babe51d`.
The [original report](air-cross-simd.md) lists the base and previous
compiler hashes. All builds used `bazel build -c opt --jobs=8 //:aircc`.
The extra projects are opt-in. The original project workload list stays
unchanged.

```sh
python3 -B bench/projects/prepare.py --source-root "$SOURCES" \
  --project libdeflate --project stb --verify-only
python3 -B bench/projects/ssa_alloc.py --source-root "$SOURCES" \
  --baseline "$BASE/aircc" --candidate bazel-bin/aircc --cpu 4 \
  --simd-march haswell --simd-previous "$PREV/aircc" \
  --project libdeflate --project stbtt --rounds 4 --runs 3 > reductions.csv
```

[Raw observations](air-cross-reductions.csv) cover four rotating build
rounds per cell. Each has a warmup and three measured executions with
alternating order. The `prior` and `scalar` arms compare base and candidate
with SIMD off and check object parity. The `prev` and `native` arms enable
SIMD on the previous and current branch revisions. A/A repeats the same
`prev` executable. Compile columns repeat for the runs sharing a build.

The benchmark compiles the pinned upstream translation units, links the
same GCC-built driver across arms, and compares outputs against GCC.
libdeflate uses generic C matchfinders with the intrinsic feature macros
disabled. AIRcc also undefines `__GNUC__` to avoid GCC-specific headers.
The benchmark compresses 64 short blocks and a 1 MiB stream at level 6,
checking the last output of each size with zlib and hashing it. The
stb_truetype test rasterizes ten contour counts from 1 to 256, compares
all pixels against exact rectangle coverage, and hashes the bitmaps.
Only compression and rasterization are timed.

Each pair below shows previous / current medians. CPU and elapsed time
sum the library compiles in ms. RSS is the largest child peak in KiB.
Text includes the linked driver. Slots count reported temporary spill
slots. Frame counts use static RBP/RSP memory instructions excluding LEA
in the library objects. These counts do not measure executed memory traffic.

| Project | CPU ms | Wall ms | RSS KiB | .text bytes | Slots | Frame ops |
|---|---:|---:|---:|---:|---:|---:|
| libdeflate O2 | 23.47 / 23.33 | 23.91 / 23.62 | 20100 / 20148 | 41645 / 41757 | 43 / 43 | 1795 / 1787 |
| libdeflate O3 | 23.61 / 23.47 | 24.02 / 23.85 | 20132 / 20106 | 40717 / 40845 | 43 / 43 | 1704 / 1696 |
| stb_truetype O2 | 32.62 / 32.37 | 33.23 / 32.83 | 24018 / 24194 | 111845 / 112149 | 359 / 360 | 4240 / 4250 |
| stb_truetype O3 | 33.65 / 33.58 | 35.84 / 33.95 | 24156 / 24122 | 109557 / 109893 | 309 / 310 | 3774 / 3784 |

Paired change is the median of 12 within-run percentage changes.
A/A is the median absolute percentage change for the same binary.

| Project | Runtime ms | Paired change | A/A |
|---|---:|---:|---:|
| libdeflate O2 | 181.33 / 182.40 | −0.17% | 0.82% |
| libdeflate O3 | 182.17 / 180.99 | −2.00% | 1.50% |
| stb_truetype O2 | 217.63 / 214.43 | −0.98% | 2.78% |
| stb_truetype O3 | 216.78 / 218.20 | +0.92% | 1.71% |

The shared host shows substantial variation, including individual A/A
outliers. These observations establish activation and correctness on the
chosen workloads. They do not establish a general runtime improvement.

The final eight-job Bazel gate executed 112 tests successfully, with one
RISC-V-only test skipped. The three-target O2/O3 project API checks,
366 opt-out object comparisons and sanitizer checks passed. Disassembly
and allocator diagnostics demonstrate generated reduction phis; an attempt
to count their actual executions with Callgrind failed in the system
loader, and GDB could not trace the inferior in the sandbox. No dynamic
instruction-count claim is made.
