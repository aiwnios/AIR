# Cross-block scalar slot promotion (block_ssa.h)

The global SSA policy renames variable slots per block, meets phi facts over
predecessors, folds constant reads, and removes dead stores.  It is
default-on and byte-identical on the SQLite amalgamation (`263e8818...`).
Every eligible slot is promoted (the budget is `AIR_SSA_LIMIT`, the same
bound the policy enforces on `nvars`).

Remaining declines and why each is kept:

| decline | reason |
|---|---|
| any `AIR_LADDR` in the function | the address may escape; a frame or slot could be observed through it |
| `AIR_WASM_TRY` / `AIR_WASM_LONGJMP` / `AIR_WASM_AOT_YIELD` | exception values cross the block boundary with non-local control |
| slot without both reads and writes | nothing to promote |
| frame slots when `f->ncalls` or `f->bc_fail_fn` | a call can observe the frame |
| non-scalar widths (vectors, aggregates) | a V4I32/aggregate access is wider than the 8-byte scalar slot model; keeping it needs 16-byte register promotion in the backend |

Vector-SSA review: `block_vectorize.h` proves vector element slots for its
own rewrites, but a 16-byte `VGET`/`VSET` cannot be represented as one
scalar SSA name, so promotion correctly ignores them.  No safe extension
exists without 16-byte register promotion; the escape and call rules are
unchanged.
