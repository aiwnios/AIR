# Posit arithmetic validation

The oracle checks raw 32- and 64-bit encodings using Python integers, with
two exponent bits at both widths. It follows [Posit Standard (2022), §§3.3
and 4.1](https://posithub.org/docs/posit_standard-2.pdf). It computes the
exact arithmetic result in fixed dyadic units (a rational for division).
The ordered positive encodings are bracketed by exactly decoded powers of
two; numerical interpolation proposes a candidate, but the independent
decoder must establish that it and its successor bound the exact value.
The original binary search is the fallback if the proposed bracket fails.
Integer quotient and remainder distinguish an exact tie at the decoded
extra-bit rounding threshold from either side. It does not imitate the
production packer or round through host floating point. Near extrema the standard's threshold differs from the arithmetic
midpoint: the upper neighboring values are maxPos/16 and maxPos, but the
threshold is maxPos/4. The suite also covers signed saturation, NaR, exact
cancellation, division by zero, random raw data, common regimes and both tie parities.

From the repository root, using a POSIX host:

```sh
out=$(mktemp -d)
cc -std=c11 -O2 -Wall -Wextra -Werror -Iinclude \
  tests/posit/posit_probe.c src/posit.c -o "$out/probe"
python3 tests/posit/oracle.py "$out/probe"
# For additional randomized cases, add --random 100000.
```

Microbenchmark on the same host, pinned if supported. The example uses
GCC's scalar flag; use `-fno-vectorize -fno-slp-vectorize` with Clang.
Compile separate translation units without LTO. Drop
`-DPOSIT_MATCH_CALLS` to measure inline hardware double arithmetic too.

```sh
cc -std=c11 -O3 -fno-tree-vectorize -ffp-contract=off -Iinclude \
  -DPOSIT_MATCH_CALLS tests/posit/posit_bench.c \
  tests/posit/posit_bench_fp.c src/posit.c -o "$out/bench"
taskset -c 12 "$out/bench" 512 > "$out/times.csv"
```

All formats receive the same exactly representable inputs. Independent
add, subtract, multiply and divide pairs use array loads and volatile
result stores; the dependent addition chain uses alternating opposite
values to avoid drift or saturation. The six rounds rotate format order.
The CSV reports elapsed loop time per operation, including loop overhead.
Binary64 differs in precision and rounding. It is a cost control, not a
Posit reference or a measurement of equivalent numerical accuracy.

## Regime-zero fast path

Positive inputs in `[1,16)` use exact significand arithmetic and round once.
Posit64 multiply uses a native wide product when available; the general
two-limb implementation remains the fallback. On Ryzen 7 7745HX CPU 12,
GCC 16.2.1, `-O3`, six balanced before/after pairs with 2,097,152 operations
per round, the observed median loop costs were:

| Workload | Posit32 before → after | Posit64 before → after |
| --- | ---: | ---: |
| Near-one add pairs | 13.14 → 3.76 ns/op | 13.06 → 4.09 ns/op |
| Near-one multiply pairs | 16.53 → 8.78 ns/op | 14.55 → 5.10 ns/op |
| Dependent, cancelling add chain | 11.94 → 11.38 ns/op | 10.20 → 10.49 ns/op |

The binary64 call-matched control was about 1.71 ns/op and unchanged.
Checksums matched. These are one machine's scalar loop timings, not generic
speedups across regimes or a precision-equivalent comparison with binary64.
The oracle also checks all exponent pairs on the fast paths; the expanded
UBSan run passed 779,976 cases each with and without native 128-bit multiply.

## Wide multiply, hardware division and inlined rounding

The general kernel now uses one native wide multiply when the compiler
provides `__int128`, a single `divq` (or the wide type off x86-64) instead
of the restoring division loop, a 64-bit product for posit32 multiply, and
inlines the one rounding step so each caller folds its constant width.
The portable split multiply and restoring loop remain the fallback.

On Ryzen 7 7745HX CPU 12, GCC 16.2.1, `-O3`, 262,144 full-range operand
pairs per operator (three interleaved runs, minimum cycle count; the host
was shared during the run, so cycle counts are the stable figure):

| Operator | Posit32 instructions | Posit64 instructions | Posit32 cycles | Posit64 cycles |
| --- | ---: | ---: | ---: | ---: |
| add | 50.2M → 45.9M | 49.7M → 46.4M | 27.7M → 26.1M | 28.2M → 21.8M |
| sub | 50.0M → 45.0M | 48.7M → 45.0M | 25.6M → 23.3M | 25.9M → 18.1M |
| mul | 43.8M → 34.2M | 49.5M → 35.5M | 27.6M → 23.2M | 28.7M → 19.6M |
| div | 248.5M → 41.1M | 248.0M → 36.9M | 226.9M → 27.9M | 220.5M → 20.2M |

Candidates measured and dropped because they lost: a one-limb aligned
add/sub with a sticky bit (more instructions than the two-limb exact sum),
a power-of-two multiply shortcut (within 1% of the plain wide multiply),
a posit32 subtraction fast path, and multiply-by-one. `__int128`
multiplication was kept where it measured faster; `__int128` division was
replaced by `divq` because GCC emitted an out-of-line `__udivti3` call.

## What reaches AIR

C23 posit arithmetic is lowered to hidden runtime calls in AIR. The AIR
lowering now resolves the exact identities that need no rounding, using
the same reference kernel for compile-time constant pairs:

| Source | AIR result |
| --- | --- |
| `x + 0`, `x - 0` | `x` |
| `x * 1`, `x / 1` | `x` |
| `x / 0` | NaR |
| `x` with a literal NaR operand | NaR |
| `-x` | ordinary `AIR_SUB(0, x)` |
| `x * -1`, `x / -1` | ordinary `AIR_SUB(0, x)` |

Multiplying by zero is not folded: NaR times zero is NaR, and a
non-constant operand is not known to be finite.

The inlined negation feeds the existing AIRRules `zero_left_sub_identity`
recipe (the scheduler turns it into `AIR_NEG`) and the existing
`NEG(NEG)` cancellation. No new AIR rule was needed. On posit32 the
canonicalizing mask around the negation prevents the `NEG(NEG)` cancel;
that narrow masked form was left alone rather than adding a private
integer rule.

A fully inlined AIR recipe for posit32/posit64 add, subtract and
multiply was implemented and checked bit-exact against the kernel
(`air_posit_inline` test: boundary encodings and 200,000 random words per
width and operator, zero mismatches). It is deliberately not wired into
codegen: on the reference host it measured 2-5x slower than the helper
(1.9x-2.6x for the six add/sub/mul cases) and about 2.4x larger
(2.8-3.7 KiB versus 1.2-1.5 KiB per helper). The recipe is kept in
`posit_inline.h` as an executable probe, not as an active lowering.
Division has no AIR 128/64 opcode and was never a candidate.

One feasible AIR change was measured on the identity fixture: code size
1361 -> 1105 bytes (-19%), 159.2M -> 52.7M instructions (-67%) and
61.4M -> 20.7M cycles (-66%) for 200,000 iterations over the identity set.
These are instruction and cycle counters on the shared host, not wall
time.
