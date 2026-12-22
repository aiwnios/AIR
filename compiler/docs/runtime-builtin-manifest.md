# Runtime builtin ISA manifest

Goal: every builtin with an ISA-specific implementation gets the same
layout as `compiler/runtime/mem/`: a portable baseline, per-ISA files
(`_sse2/`, `_avx2/`, ...), a dispatcher that consults
`air_cpu_features()`, legal compile-time gating, and a test per ISA.

## Stage 1 - memory (done, `9b2fb552`)

`compiler/runtime/mem/`

- `scalar/` musl `memcpy`, `memmove`, `memset`, `memcmp` (MIT).
- `_sse2/` musl x86-64 assembly `memcpy`/`memset`, plus availability.
- `_avx2/` original AIR 32-byte copy/set.
- `dispatcher.c` with `air_cpu_features()`, overlap-safe `memmove` and the
  `rep movsb`/`stosb` large-size heuristic.
- `bench_air_mem.c` for the 0..1M aligned/unaligned sweep.

## Stage 2 - compare and scan

Candidates: `memcmp`, `memchr`, `strlen`, V128 compare/movemask, the
page-safe word scans in `x64_layout.h`, and `AIR_X64_V128_CMP` mask forms.

Plan: move each into `compiler/runtime/scan/` with `scalar/`, `_sse2/`
(`pcmpeqb` + `pmovmskb`) and `_avx2/` (`vpcmpeqb` + `vpmovmskb`, 32-bit
mask). Keep the page-safe word scan as the scalar fallback. Tests compare
all paths against the scalar oracle and a page-boundary buffer.

## Stage 3 - bit operations

Candidates: `AIR_BITOP`, `AIR_X64_BMI`, atomic bit ops, popcount/ctz/clz
helpers, and the per-target bit tests in `x64_layout.h`, `s390x_layout.h`,
`risc64_layout.h`.

Plan: `compiler/runtime/bit/` with `scalar/` (portable masks), `_sse2/`
(128-bit bitwise), `_avx2/` (256-bit), plus target-only files for BMI1/2,
`s390x` and AArch64. The AIR opcode remains the dispatcher boundary.

## Stage 4 - conversions and math

Candidates: `f2i`/`i2f`/`f2u`/`u2f`, `fconvert`, `fsqrt`, posit conversions,
and the saturating float casts.

Plan: `compiler/runtime/convert/` with a scalar baseline and `_sse2/`
(`cvtsd2si`, `cvttsd2si`, `sqrtsd`) / `_avx2/` only where the operation is
vectorizable. Posit stays portable; ISA variants only for the bit
manipulation helpers.

## Stage 5 - crypto and checksums

Candidates: `AIR_X64_CRC32` (SSE4.2 / ARM CRC / s390x vector), future SHA
extensions.

Plan: `compiler/runtime/crypto/` with `scalar/` tableless CRC and per-ISA
files; dispatcher checks `air_cpu_features()`.

## Rules

- Every ISA file must compile to an "unavailable" stub on illegal targets;
  no ISA is required unconditionally.
- Each stage keeps default output byte-identical until its dispatcher is
  explicitly enabled.
- Tests: scalar oracle, per-ISA differential when the host supports it,
  and a forced-mask test for the dispatcher.
