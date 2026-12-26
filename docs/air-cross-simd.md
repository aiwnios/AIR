# Typed SIMD allocation for AirCross

The experiment is off by default. Build and compile on Linux x86-64 with

```sh
bazel build -c opt --jobs=8 //:aircc
AIR_CROSS_SSA=1 AIR_CROSS_SSA_ALLOC=1 AIR_CROSS_SSA_SIMD=1 \
AIR_CROSS_SSA_TRACE=1 AIR_ALLOC_VERIFY=1 \
  bazel-bin/aircc -O3 -march=haswell -c example.c -o example.o
```

All three switches must be exactly `1`. The native SysV AOT driver tries
selected VPlan loops even below the scalar pass's 65-block threshold.
`--no-air-loop-vectorize` disables the driver trial. The internal
`air_compile_cross_simd` entry also handles explicit full-width vector slots
and portable SVEC after target specialization. Other targets and JIT
entry points keep their original policies.

A `cross-simd` line indicates successful native emission. XMM, YMM and ZMM
counts are resident SSA definitions including coalesced members. `phis`
and `spilled` count vector phis with homes and vector definitions with
stack locations. Copies and splits cover the whole function. The existing
scalar traces still report functions with a CIR source table.

## Scope and invariants

* The trial uses a private function clone and the original counted-loop
  legality, overlap, cost, target-feature, trip and tail checks. The
  selected plan can represent invariant fills, broadcasts feeding binary
  chains, and direct integer XOR and modular ADD reductions. It reserves
  virtual slots for invariants and independent unrolled accumulators.
  Intra-chunk temporaries stay in the existing register recipe path.
  Up to 16 selected plans and four unrolled chunks per plan are supported.
* The horizontal exit combines the unrolled values at full width.
  [Register folds](air-cross-folds.md) finish resident integer sums and
  XOR in registers on SSE2, AVX2 and AVX-512F. The
  [project reduction follow-up](air-cross-reductions.md) covers the exact
  promotion, extension, access width and instruction-selection rules.
  [Portable folds and vector load selection](air-cross-svec.md) covers
  typed SVEC inputs and adjacent integer memory operands.
  Pressure and calls can still require real spills.
* Unproven graphs keep their existing recipes. Examples include signed
  widening reductions, paired memory RMW, mixed memory consumers, masks, and
  shift-count broadcasts. Purely local chains without a transported
  invariant or reduction do not independently trigger this pass. The
  trial does not run separate SLP packing or scalar unrolling on the
  selected clone. No new PRE or serialized AIR representation is used.
* AirCross checks concrete 16/32/64-byte vector definitions, slots,
  snapshots and copies before and after optimization. It rejects implicit
  widths, inconsistent views, legacy destructive BIN_RR, vector FMA,
  unsupported vector ABI uses and missing ISA features. Existing AirFlow
  exclusions apply. All widths and scalar FP interfere in one physical
  register class. Only equal-width, equal-type values coalesce or share a
  handle. Registers 8 through 13 exclude both scratch registers and SysV
  arguments. Upper-lane clearing is suppressed inside live wide regions by
  the existing emitter's wide-home guard.
* The sparse range walk forbids all SIMD colors across calls and bounds
  checks. The local scan protects an earlier snapshot used after a call
  with a full-width spill. This special handling is confined to the typed
  trial. The legacy allocator's one-word call spill and integer-register
  eligibility for such snapshots remain a separate risk on direct AIR.
  Spill alignment is in slot units and memory transfers allow unaligned
  addresses.
* The local scan can write a binary result straight to an adjacent
  assigned VSET. SSE requires the dying left register there. Three-operand
  AVX2 and AVX-512 allow either input. The physical next-write scan
  protects overlapping snapshots. All edge sources are read before any
  destination writes, including swaps on duplicate switch edges.
* Trial code, relocations and counters publish on success. Rejection
  retries from the original function with its original scalar policy.
  Optional plan traces are buffered until success. The private clone and
  repeated planning on rejection are deliberate compile-cost tradeoffs.

## Initial review evidence on Chopped at `417921a8`

Base `b8c0b4833440b83513025bdeb6b8c401becad81f`. Both compilers used
`bazel build -c opt --jobs=8 //:aircc`. The base and candidate AIRcc SHA-256
digests were `336754d958ffe4b0164020e9f92a6b8f8e9aa5c5cc314e19cc6c47c48ff95ddb`
and `49c8d0ece8c6e22d0b7e17cfc159ddc9c8d583321fce642c189ba06c1a1c2fd9`.
Keep the generated include directory, libraries and frontend beside each
driver. Use the [pinned projects](../bench/projects/SOURCES.tsv) and run

```sh
python3 -B bench/projects/ssa_alloc.py --source-root "$SOURCES" \
  --baseline "$BASE/aircc" --candidate bazel-bin/aircc --cpu 4 \
  --simd-march haswell --project zlib --project stb --project lua \
  --rounds 3 --runs 2 > simd.csv
```

The [144 timed observations](air-cross-simd.csv) comprise six matched
sets per cell, each with a base allocator run (`prior`), its identical
binary repeated (`aa`), the candidate with SIMD off (`scalar`), and the
candidate with SIMD on (`native`). Compile order rotates by round and
runtime order reverses on alternating runs. All outputs including warmups
matched the GCC oracle. The three projects were selected for observed
activation. This is a shared Ryzen 7 7745HX host.

Cells show base allocator / SIMD medians. CPU and elapsed time sum the
same translation units in milliseconds, including optimization reporting,
excluding link and disassembly. RSS is the largest GNU time peak across
the compilation children in KiB. Text is linked ELF `.text` in bytes.
Slots sum the compiler's reported temporary spill slots. Named homes
are separate. Frame counts are static instructions using RBP or RSP,
excluding LEA. Neither is a dynamic traffic measurement.

| Project | CPU ms | Wall ms | RSS KiB | .text | Slots | Frame ops |
|---|---:|---:|---:|---:|---:|---:|
| zlib O2 | 103.66 / 100.79 | 105.93 / 102.64 | 22028 / 22196 | 85970 / 86002 | 38 / 38 | 2878 / 2863 |
| zlib O3 | 99.55 / 95.72 | 101.68 / 97.17 | 22112 / 22124 | 83818 / 83882 | 26 / 26 | 2618 / 2603 |
| stb O2 | 30.19 / 30.50 | 30.57 / 30.81 | 20000 / 20164 | 46245 / 46005 | 310 / 310 | 2251 / 2245 |
| stb O3 | 30.03 / 30.88 | 30.39 / 31.29 | 20028 / 20084 | 44764 / 44588 | 197 / 197 | 1991 / 1991 |
| Lua O2 | 325.68 / 324.38 | 331.87 / 330.23 | 34300 / 34412 | 287255 / 287191 | 677 / 677 | 7290 / 7290 |
| Lua O3 | 320.75 / 316.44 | 326.20 / 321.27 | 34288 / 34388 | 282708 / 282644 | 622 / 622 | 5719 / 5719 |

Paired change uses the median percentage difference within matched runs.
A/A is the median absolute difference between executions of the same
base binary. These samples do not establish a general runtime gain.

| Project | Runtime ms | Paired change | A/A |
|---|---:|---:|---:|
| zlib O2 | 232.88 / 230.12 | −0.78% | 1.40% |
| zlib O3 | 229.26 / 228.43 | −0.12% | 0.84% |
| stb O2 | 196.36 / 194.44 | −0.53% | 0.50% |
| stb O3 | 216.58 / 216.34 | −0.11% | 1.82% |
| Lua O2 | 501.73 / 490.03 | −1.12% | 2.88% |
| Lua O3 | 405.15 / 408.61 | +0.53% | 4.89% |

Separate trace builds matched the six timed SIMD object sets exactly.
At each level, zlib had one XMM definition in `inflate_table`, stb had
three YMM definitions in each vertical resampler, and Lua had one YMM
definition in `rehash`. At O3 the individual symbol sizes changed from
2537 to 2605, 2186 to 2076, 3264 to 3197 and 504 to 444 bytes respectively.
These were invariant and chain activations. None of the three traced
projects demonstrated a vector reduction phi.

The native driver regression covers all three target widths at O2 and O3
with 513 lengths, misaligned starts, overlapping inputs, noncommutative
integer and double chains, fills, XOR and wrapping sums. On Haswell the
sum loop updates YMM8 and YMM9 directly with VPADDD and combines them
after the backedge. The direct allocator test executes mixed-width swaps
with scalar FP, duplicate and critical switch edges, pressure, call
clobbers and portable SVEC. Forced calloc failures at range planning and
hole-index construction reproduce the original machine bytes. The
AVX-512 invariant frame fill runs through both paths. SVEC two-scratch
and aggregate result-home tests remain enabled.

A separate same-TU parity check covered all ten non-TinyCC projects from
the project harness at O2/O3 with the same Haswell and optimization flags.
All 122 object pairs matched in each of stock, cross without allocation,
and scalar allocation with SIMD off. No JDK workload or hosted CI was run.

The final local gate used
`bazel test -c opt --jobs=8 --nocache_test_results --test_output=errors //...`.
All 112 executed tests passed. Bazel skipped the Linux RISC-V-only
`rv64_ssa_pool_test` on this x86-64 host. A separate GCC build instrumenting
`src/air.c`, `src/x64_sysv.c` and `tests/test_air_cross_alloc.c` with
ASan and UBSan passed with leak detection and `AIR_ALLOC_VERIFY=1`.
The remaining library objects were from the optimized Bazel build.
