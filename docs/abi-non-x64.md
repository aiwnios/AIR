# Non-x64 ABI profile consumption: design

The x64 and s390x backends consume `AirAbiProfile` today (see
`abi-custom.md`). This note scopes the remaining backends and recommends an
order. Nothing here beyond s390x is implemented yet.

## Model

Each backend gets a small view struct with the fields it can actually honor:

* integer/FP argument register lists and counts,
* integer/FP result registers,
* callee-saved GPR/FP masks (or lists),
* stack alignment, shadow/header bytes,
* any backend-specific flag (for example "push all arguments").

The view is filled with the same precedence the x64 path uses: an explicit
`AirFunction.abi_profile`, the embedder resolver, the thread-local scope,
then the backend's native descriptor. If the resolved view equals the native
one, the backend must take exactly its old path (the `x64_abi_view_same()`
trick), which is what keeps the default byte-identical.

## Candidate assessment

| Backend | Source size | Where the ABI lives | Work | Payoff |
| --- | --- | --- | --- | --- |
| Wasm (`wasm.c`) | 1,643 | Stack machine; no register file | Trivial: map `push_args`, stack alignment | Low: almost nothing to configure |
| JVM (`jvm.c`) | 2,337 | Bytecode locals; no native register file | Trivial: metadata only | Low |
| s390x (`s390x_layout.h`) | 1,551 | `s390x_arg_loc()` assigns `r2..r6` / `f0,f2,f4,f6`; one ret pair `r2/f0`; header 160B | Done: `S390xAbiView` drives placement, results and the saved-GPR set | Real register ABI in one file |
| AArch64 + RV64 (`risc64_layout.h`) | 2,338 | Shared layout selected by `l->s->rv`; `x0..x7`/`v0..v7`, `sp/fp/ra`, callee-saved banks, TLS x28, platform x18 | Done: `RiscAbiView` drives placement, results, saved masks, and rejects fixed-role claims | Covers two backends at once |
| E2K (`e2k.c`, `e2k_sched.c`) | 3,218+ | Hardware register windows, rotating file | Large: the profile model does not map cleanly | Low until the window model is expressed |

## s390x (implemented)

`s390x_arg_loc()` was the single place that decided which argument goes
where. The `S390xAbiView` conversion is landed: argument/result placement and
the callee-saved GPR set now come from the profile with native byte identity,
and the QEMU witness covers a moved argument register, a moved result
register and a reduced saved set. The remaining s390x gaps are the FP
callee-saved mask (carried, FP pooling still native), fixed stack alignment
and header, and descriptor-only TLS/cleanup/variadic fields.

```c
static S390xArg s390x_arg_loc(S390xArgs *used, int fp) {
  if (fp && used->fi < 4)
    return (S390xArg){(used->fi++) * 2u, -1, 1}; /* f0, f2, f4, f6 */
  if (!fp && used->gi < 5)
    return (S390xArg){2u + used->gi++, -1, 0};   /* r2..r6 */
  ...
}
```

The layout stores the result of that decision per argument
(`arg_live_reg[]`, `arg_live_fp[]`, `arg_home_slot[]`), and the prologue
consumes those arrays, so the conversion stayed local:

1. `S390xAbiView` lives in `S390xLayout` with the int/FP argument and result
   files, `saved_gpr_mask` and `saved_fp_mask`.
2. It is initialized with the profile precedence at allocation entry; the
   native descriptor matches `r2..r6`, `f0..f6`, `r2/f0` and `r6..r13`.
3. `s390x_arg_loc()` walks the view lists.
4. The prologue/epilogue select the saved set from the mask; the native
   `stmg/lmg r6,r15` pair is kept verbatim. The fixed SSA pool (`r7..r10`,
   `f5/f7`) is still native, so a profile that wants those registers must
   account for it.
5. The FNV object digest confirms the native path is unchanged, and the QEMU
   witness exercises the custom placement.

## AArch64 + RV64 (implemented)

`risc64_layout.h` serves both AAPCS64 and LP64D through an `l->s->rv` flag.
`RiscAbiView` now drives argument/result placement and the saved GPR/FP masks
for both, with fixed-role validation for SP/FP/link, the scratch set,
AArch64 x18/x28 and RV64 x4. Native object digests are unchanged and both
QEMU witnesses pass. Remaining gaps are the incumbent RV64 FP/integer
ordinal coupling, FP fixed-role validation, and stack shape.

## Wasm and JVM

These have no register ABI. The profile can only contribute
`push_all_args`, stack alignment and metadata; converting them is nearly
free but mostly meaningless. Do them last, or document the trivial mapping
instead of writing a view.

## E2K

The windowed register file makes "argument register list" a different
concept. Leave E2K on its native descriptor until the window model is
written down.
