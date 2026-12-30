# Definite initialization for private records in closed dispatch

Private by-value records of 1/2/4/8 bytes already have an optimized raw
word path. A single-predecessor chain can transport a full store to a later
read, but the original path rejects a join even when every predecessor
initializes the record. In a computed-goto evaluator such as CPython's
`_PyEval_EvalFrameDefault`, this keeps many tiny snapshots in frame homes.

`AIR_REGWORD_JOIN_TRIAL=1` is an opt-in research gate, **not enabled by
default**. It applies only to admitted, closed indirect dispatch functions
without CFI. Original entry allocation, record ABI, escape, qualifier,
partial-write, and opaque-barrier restrictions still apply. The linear
proof remains the common fast path. For candidates it cannot establish,
walk backwards from first reads through direct predecessor lists; a full
write terminates that path. Reaching entry without a write rejects a
candidate. Computed goto targets are the verified union of source labels
and label addresses; model all indirect sources as predecessors of each
target, expanded once per candidate. This is equivalent to walking uninitialized
paths forward from entry, but does not rescan unrelated opcode handlers.
Bound graph size, candidate count and memory/work; incomplete proof is a
veto. The existing VSET/VGET path transports only proved raw values.

## CPython checkpoint

AIR base `d914bbdc5156a3debd922c451b3c5a3e85050e15`; CPython
`3c3c05ec04b647b404a16fc93ec6ab8bd2e1e2d3`. Exact archived original
O3/debug/frame-pointer command line, 201 linked objects. ON/OFF from the
same newly built compiler; only the evaluator object changed. The previous
base's obmalloc debug line table embeds a different compiler resource
directory for xmmintrin.h (all other ELF sections identical).

| Evaluator | OFF | ON |
|---|---:|---:|
| Private record snapshots | 679 | 1018 |
| Function symbol bytes | 85542 | 80895 |
| Static instructions | 21412 | 20922 |
| Static frame-memory operands | 3469 | 2662 |

CPython 21 regression modules, 1639 tests, 31 expected skips passed. The
first forward-search implementation generated exactly the same OFF/ON
evaluator object hashes as the reverse-search version. Three randomized
A/AA/B rotations on one physical core with sibling activity below 2.5%:

| Workload | cycles ON vs A | cycles AA vs A | retired instructions ON vs A |
|---|---:|---:|---:|
| Richards | -2.05% | +1.75% | -0.54% |
| DeltaBlue | -2.44% | +0.61% | -2.06% |
| nbody | -3.74% | +0.55% | -2.11% |

Seven matched compiler timing rotations on the exact evaluator alone:
forward proof +7.08% CPU, reverse proof +3.53% CPU (median about 11ms
additional CPU). Reverse proof visits fewer unrelated handlers and
keeps the same 339 candidates. This is per-TU overhead, not a whole-project
compile claim. No claimed change to other projects or target backends.
