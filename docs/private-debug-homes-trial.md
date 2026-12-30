# Scoped private entry homes with a forced debug frame

The native direct-scalar ABI gate deliberately disallows functions
containing unrelated ordinary variadic calls, unusual ABI or layout
requirements, and large CIR bodies. This also used to veto the underlying
private-storage proof for framed debug functions even when all uses of
individual local objects were provably independent. The frame pointer
and line table do not expose those addresses.

`AIR_PRIVATE_DEBUG_HOMES_TRIAL=1` is a **separate opt-in** for the
existing entry-local and scoped mem2reg proof only. It retains the
128-block / 2,048-ID / 4,096-operation caps and ordinary SysV x64 native,
non-PGO, non-LTO, non-CFI debug/forced-frame requirements. Validate the
same scoped whole-body restrictions; reject opaque control, labels and
computed goto, non-prototyped or unusual ABI calls, frame/return-address
introspection, variable stack allocation, returns-twice and other
existing vetoes. Use per-object escape, full-width and reaching-definition
checks. Neither direct-scalar ABI admission, call/return carriers nor raw
record snapshot admission is extended. Do not remove the reserved frame
word.

## CPython research checkpoint

Base AIR d914bbdc, CPython 3c3c05ec04b647b404a16fc93ec6ab8bd2e1e2d3,
original O3/debug/frame-pointer flags. Exact 201-object A/AA comparison
matched; scalar-only ON changed 141 TUs. The evaluator's text size is
unchanged. Selected matching function symbol sizes and static frame
operands:

| Function | OFF bytes | ON bytes | OFF frame refs | ON frame refs |
|---|---:|---:|---:|---:|
| _PyObject_GetMethodStackRef | 2398 | 2322 | 206 | 148 |
| _PyObject_GenericGetAttrWithDict | 1326 | 1191 | 82 | 45 |
| _PyObject_GetAttrStackRef | 536 | 471 | 38 | 25 |

The broader initial mixed scalar+raw trial strongly shrank code, but raw
alone did not materially improve these workloads' retired instructions.
It is not included here.

Five matched A/AA/B rotations on one physical core with sibling below
5%: Richards instructions -0.795% and cycles -3.848% (AA -0.003%,
+0.263%); DeltaBlue -0.243% and -1.158% (AA -0.017%, -0.155%);
nbody +0.058% instructions and +0.745% cycles (AA +0.001%, -1.095%,
one large A-cycle anomaly). Removing that anomaly leaves a small
possible numeric-workload cycle tradeoff. This is an opt-in object-heavy
workload result, **not an unconditional default recommendation**.

Eight original-flag real TUs, three matched rotations each; of 24
rotations, 20 met the sibling threshold. Weighted compiler CPU -0.117%
(AA -0.031%), wall -0.119% (AA -0.029%) and retired instructions
-0.346% (AA -0.023%). No material compile-time cost measured.

The native regression fixture checks ordinary variadic calls including
record arguments, private mutable entry values, escaped scalar and
record-locals, partial stores, volatile reads and frame introspection
against GCC; it also checks O1, no debug, CFI and direct-scalar feature
veto byte parity and verifies that raw snapshot decisions do not change.
