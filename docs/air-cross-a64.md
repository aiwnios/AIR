# AArch64 cross-block scalar and typed NEON residency

Base: `c1690c15198487ebe89c56db4847225b3866d226`.
The experimental AArch64 AOT path is enabled with `AIR_CROSS_SSA=1`
and `AIR_CROSS_SSA_ALLOC=1`. For concrete 16-byte vector slots also set
`AIR_CROSS_SSA_SIMD=1`. Default, RV64, JIT, and the x64 allocation policy
remain unchanged. No wire or public descriptor layout changes.

## Design and boundaries

The existing AirCross private edge adapter renames type-consistent scheduled
machine-word/FP slots (and concrete Q slots in SIMD mode), with all edge
inputs read before any destination write. The existing RISC variable
interference graph colors the resulting locations and its block-local
allocator handles snapshots. The trial is bounded to 256 variables and
512 blocks, uses default AAPCS64 only, and declines ambiguous typed views,
non-16-byte vector slots, indirect CFGs, raw asm, pins, setjmp, varargs,
profile/debug and unsafe metadata cases through the common AirFlow guard.
The baseline is emitted first and retained, including relocations, unless
the entire trial succeeds, at least one location is resident, and one of
code bytes or combined slot counts strictly improves without worsening the
other. Allocation failure/nonconvergent liveness rejects the trial.

X/W share a color; D/Q share a color, but no full Q value can inhabit a
callee-saved D register across a call. Incoming/outgoing argument-register
unions, return and scratch registers stay excluded from the caller-saved
variable bank. A graph verifier rejects interference or call-clobber
violations, and vector slots are two-word aligned. Narrow unsupported
forms retain fallback. `air_cross_home` retains concrete vector width in
legacy edge-lowered homes. AArch64 real-project activations here are scalar;
NEON residency is independently exercised by direct mixed scalar/vector
cyclic CFG fixtures, not claimed for these three application TUs.

## Real project evidence (Chopped)

[Raw paired compile measurements](air-cross-a64.csv) cover the pinned
zlib adler32, cJSON and LZ4 translation units. Six rotating base/candidate
opt-out/candidate opt-in rounds per O2/O3 cell (108 measured rows). Every
repeat matched its warm-up object hash; all warm-up linked QEMU workload
outputs matched GCC and opt-out objects matched the exact base. QEMU is a
correctness oracle only, not a native-runtime benchmark. CPU and elapsed
milliseconds are compiler time measured on CPU 8. RSS is KiB; frame counts
are static SP/X29 memory instructions. Base/candidate compiler SHA-256:
`6d89a946fdd7fc2f91d38826e78a9c2fd535ea5e206216e275f532086babe51d` /
`a6801b1ec76b032f224b9bb7ad5b053bbef9a636bf5f9e4b8dfe43c287d425b0`.

| Project | Tier | CPU ms | Wall ms | RSS KiB | Text bytes | Frame ops | Slots in selected functions | Resident phis |
|---|---|---:|---:|---:|---:|---:|---:|---:|
| zlib | O2 | 18.26 / 18.64 | 18.68 / 19.09 | 15524 / 15654 | 2128 / 2092 | 92 / 70 | 14 / 14 | 25 / 25 |
| zlib | O3 | 18.21 / 18.57 | 18.65 / 19.02 | 15508 / 15654 | 2128 / 2092 | 92 / 70 | 14 / 14 | 25 / 25 |
| cJSON | O2 | 56.15 / 60.83 | 56.65 / 61.29 | 17530 / 17724 | 34840 / 34372 | 1148 / 1060 | 21 / 19 | 12 / 12 |
| cJSON | O3 | 55.90 / 60.58 | 56.40 / 61.04 | 17556 / 17640 | 34840 / 34372 | 1148 / 1060 | 21 / 19 | 12 / 12 |
| LZ4 | O2 | 208.69 / 220.59 | 209.20 / 221.17 | 27772 / 27976 | 201772 / 201552 | 8729 / 8697 | 23 / 15 | 16 / 16 |
| LZ4 | O3 | 208.48 / 220.97 | 209.05 / 221.62 | 27826 / 28048 | 201772 / 201552 | 8729 / 8697 | 23 / 15 | 16 / 16 |

55 selected functions per tier, 53/53 resident phis; aggregate text -724
bytes and static frame operands -142 per tier. Compile CPU rises around
2–8%; no native speedup claim. Reproduce with:

```sh
bazel build -c opt --jobs=8 //:aircc
python3 -B bench/projects/a64_cross.py --source-root "$SOURCES" \
  --cpu 8 --baseline "$BASE/aircc" --candidate bazel-bin/aircc --rounds 6
```

## Verification

Focused `a64_cross_test` and `aircc_a64_cross_test` passed on Chopped using
GCC and QEMU, not the missing-tool skip. Direct vector cyclic swaps,
critical/duplicate switch edges, pressure, Q register upper-half and GPR
call clobber tests, scalar FP, overlapping register banks, alignment and
one forced planning allocation failure are checked against reference
results. Cross-target whole-object byte parity: 40 RV64 and 40 x64 pairs
(including default, cross enabled and SIMD modes), and 20 AArch64 opt-out
pairs on O2/O3 across four upstream TUs and a mixed test TU.

Fresh ASan/UBSan/leak-check run instrumenting `src/risc.c`, `src/air.c`
and `tests/test_a64_cross.c` passed. QEMU instruction translation traces
from both levels matched the timed object hashes and showed entry into
shortened functions: zlib `adler32_z` 1588→1552 B; cJSON 7 functions
(including `parse_array` 756→736 B); LZ4 4 functions (including
`LZ4_memcpy_using_offset` 1588→1556 B). Trace hits establish actual
selection and execution, not hardware timing. The final eight-job
`bazel test -c opt --jobs=8 --nocache_test_results --test_output=errors //...`
gate passed 114 executed tests with one RISC-V-host-only skip.
