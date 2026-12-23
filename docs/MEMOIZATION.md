# Memoization policy

Only keep a cache when its hit rate pays for the lookup.  Counters are
per-thread plain values (relaxed by construction) reported at one exit point
(`AIWN_AIR_CACHE_STATS=1`), and any cache of a fact that a pass can
invalidate must be reset per function by an epoch that every mutating pass
bumps.

## Probe: air_arity (rejected)

`air_arity()` is asked for almost every value by almost every pass.  A
shared relaxed-atomic table with an out-of-line fill was measured on the
SQLite amalgamation through aircc:

| metric | value |
|---|---|
| calls | 5,599,293 |
| misses | 44 |
| hit rate | 1.0000 |
| instructions with cache | 4,656.5M |
| instructions without cache | 4,616.0M |

The hit rate is perfect, but the switch already compiles to a jump table, so
the extra hot-path work (relaxed load, predictable branch, per-thread
counter) costs about 0.9%.  The emitted object is byte-identical
(`263e8818...`).  Rejected; no cache committed.

The same infrastructure is only worth reviving for a computation far more
expensive than a jump table - e.g. cached `air_valid()` results, dominator
sets or rule-table lookups - and those need the per-function epoch
invalidation to be explicit.
