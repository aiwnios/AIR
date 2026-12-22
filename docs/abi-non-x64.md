# Non-x64 ABI profile consumption: design

The x64 backend consumes `AirAbiProfile` through `X64AbiView`
(`x64_layout.h`). This note scopes the same step for the other backends and
recommends an order. Nothing here is implemented yet.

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
| s390x (`s390x_layout.h`) | 1,551 | `s390x_arg_loc()` assigns `r2..r6` / `f0,f2,f4,f6`; one ret pair `r2/f0`; header 160B | Small: one placement function plus saved-mask fields | Medium-high: a real register ABI in one file |
| AArch64 + RV64 (`risc64_layout.h`) | 2,338 | Shared layout selected by `l->s->rv`; `x0..x7`/`v0..v7`, `sp/fp/ra`, callee-saved banks, TLS x28, platform x18 | Medium: two presets at once, many fixed register roles | High: covers two backends |
| E2K (`e2k.c`, `e2k_sched.c`) | 3,218+ | Hardware register windows, rotating file | Large: the profile model does not map cleanly | Low until the window model is expressed |

## Recommendation: s390x first

`s390x_arg_loc()` is the single place that decides which argument goes where:

```c
static S390xArg s390x_arg_loc(S390xArgs *used, int fp) {
  if (fp && used->fi < 4)
    return (S390xArg){(used->fi++) * 2u, -1, 1}; /* f0, f2, f4, f6 */
  if (!fp && used->gi < 5)
    return (S390xArg){2u + used->gi++, -1, 0};   /* r2..r6 */
  ...
}
```

The layout already stores the result of that decision per argument
(`arg_live_reg[]`, `arg_live_fp[]`, `arg_home_slot[]`), and the prologue
consumes those arrays. So the conversion is:

1. Add `S390xAbiView { uint8_t int_args[5], n_int; uint8_t fp_args[4], n_fp;
   unsigned int_ret, fp_ret; uint64_t saved_gpr_mask, saved_fp_mask;
   unsigned stack_align, header_bytes; }` to `S390xLayout`.
2. Initialize it from the profile precedence at layout entry, with a native
   descriptor exactly matching today's `r2..r6`, `f0..f6`, `r2/f0`, 8-byte
   stack alignment and 160-byte header.
3. Make `s390x_arg_loc()` walk `int_args[]` / `fp_args[]` instead of the
   literals.
4. Replace `.int_ret = 2, .fp_ret = 0` (line ~1403) and the fixed SSA-pool
   assumptions (`r7..r10`, `f5/f7`) with view-derived checks, or fail
   validation when a profile asks for a register the fixed pool needs.
5. Add an s390x object digest (same FNV corpus idea as x64) before/after to
   prove the native path is unchanged, plus a permuted-argument execution
   test under QEMU if available, or a layout-level witness otherwise.

## Second: AArch64 + RV64

`risc64_layout.h` serves both AAPCS64 and LP64D through an `l->s->rv` flag.
It already has a structured `RiscLayout` with argument-live arrays, callee
save lists and a frame plan, so a `RiscAbiView` would cover two presets with
one conversion. It is more work than s390x because the layout also hardcodes
TLS/platform registers (x28, x18) and several scratch roles that a profile
must not steal; those should become validation errors rather than silent
clobbers.

## Wasm and JVM

These have no register ABI. The profile can only contribute
`push_all_args`, stack alignment and metadata; converting them is nearly
free but mostly meaningless. Do them last, or document the trivial mapping
instead of writing a view.

## E2K

The windowed register file makes "argument register list" a different
concept. Leave E2K on its native descriptor until the window model is
written down.
