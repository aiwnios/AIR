# Signed interval guard trial

A normalized pair of exact comparisons on one rooted SSA value,
one lower bound `x >= 0` (or `x > -1`) and one nonnegative signed
upper bound, can be tested using one unsigned comparison at the same
integer width. For `x < C && x >= 0` this is `(unsigned)x < C`; inclusive
upper bounds use ULE instead of incrementing the literal. Branch polarity,
operand order, extensions and Boolean inversion wrappers are accounted for.
The second branch must have a unique predecessor, the same rejection
target with no phi, no observable/trapping operations and all comparison
uses confined to their condition chain. Equality of unrelated loads or
opaque narrow slots is not inferred. Construct an unlocated literal in
the first block when the upper limit originally occurs in the second.
Existing SCCP handles the determined second branch and phi edges;
no metadata or CFG admission changes.

Research gate: `AIR_SSA_INTERVAL_GUARD_TRIAL=1`, opt-in only. No
default enable recommendation. Trace accepted canonical output with
`AIR_SSA_INTERVAL_GUARD_TRACE=1`.

Standalone x64 pilot from d914bbdc (CPython
3c3c05ec04b647b404a16fc93ec6ab8bd2e1e2d3, archived original -O3/-g
flags) hit 113 guards across 40/201 TUs; 91 matching function symbol sizes
changed, net -463 B. The exact float-deallocation symbol is still 109 B:
symbolic TLS currently vetoes its canonical SSA route. This trial does not
change that verifier. Three matched A/AA/B rotations on Richards,
DeltaBlue, nbody showed effectively unchanged retired instructions
(+0.002/+0.003/+0.004%) and no robust cycle gain (+0.32/+2.79/+0.29%
vs AA -0.52/+1.51/+0.62%). CPython 1639 tests, 31 expected skips passed.

Native unit fixture with both branch orders, signed extremes, inclusive
limits, observable second path, differing rooted values, volatile reads,
and distinct failure-phi edge matched GCC at -O2/-O3 g/g0 OFF/ON.
For the ordinary signed stable-load pair, the native sequence of two
comparisons becomes one unsigned compare. This is a proof and code-shape
win, not evidence that the standalone trial should be default-enabled.
