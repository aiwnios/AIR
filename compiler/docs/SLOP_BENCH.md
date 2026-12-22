# Slop benchmark

Acceptance test for canonicalization passes: deliberately sloppy C input is
compiled through the AIR pipeline and the recovered quality is compared with
the same source at `-O2`.

```sh
python3 scripts/slop-bench.py --aircc build/aircc
```

Each corpus file in `slop/` is compiled twice with aircc (`-O0` = sloppy AIR,
`-O2` = reference) plus a GCC `-O2` object for an independent size reference.
A `clang -E -P` preprocessed copy of every entry is generated into the
output directory and measured the same way, approximating the "total
bullshit C" shape of transpiler output without committing generated input.
Real EDG-transpiled C can be dropped into `slop/` later and is picked up
automatically.

Baseline (2026-12-22, standalone AIR `eff/air-valid-1222`):

| file | O0 bytes | O2 bytes | byte gap | O0 ins | O2 ins | ins gap | gcc -O2 |
|---|---:|---:|---:|---:|---:|---:|---:|
| mangled.c | 2192 | 1608 | 36.3% | 279 | 176 | 58.5% | 1424 |
| mini-join.c | 1688 | 1528 | 10.5% | 192 | 151 | 27.2% | 1624 |
| ternary.c | 1520 | 1360 | 11.8% | 172 | 135 | 27.4% | 1312 |

The preprocessed copies measure identically. `mini-join.c` is the
nested/branch ternary join fixture; after the ternary truth-lowering fix its
condition contexts branch directly instead of merging through locals.

A corpus entry is added when a pass claims to recover quality: the pass must
shrink the O0-to-O2 gap on this table, not just pass its unit tests.

## SCCP on the slop corpus

With `AIWN_SCCP=1` the table above is unchanged, entry for entry: SCCP does
not close the O0-vs-O2 gap on this corpus (the slop is dominated by memory
traffic and redundant joins, not constant-heavy branches).  It is therefore
not proposed for enabling; it stays opt-in.  Re-check when the corpus grows
(EDG output, larger control-flow spaghetti) or when a branch-folding-capable
CFG simplify lands.
