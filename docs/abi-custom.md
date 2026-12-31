# Custom ABI profiles in AIR

`air/abi_profile.h` describes a calling convention as a value: argument and
result register files, callee-saved register sets, stack shape, cleanup
ownership, variadic policy, an optional argc register, and the TLS model.
A client can start from a built-in preset and override any field from a
textual specification, then install the profile on a thread-local stack for
the scope that compiles a function.

The subsystem was ported from the Aiwnios monorepo's AIR tree
(`include/air/abi_profile.h`, `src/abi_profile.c`) into
standalone AIR. It has no Aiwnios or HolyC header dependencies: only
`<stdbool.h>`, `<stddef.h>`, `<stdint.h>`, `<ctype.h>`, `<stdio.h>`,
`<stdlib.h>`, and `<string.h>`.

## What landed

| Piece | Location |
| --- | --- |
| Public descriptor and API | `include/air/abi_profile.h` |
| Presets, parser, validation, scope stack | `src/abi_profile.c` |
| x64 emission view | `include/air/x64_layout.h` (`X64AbiView`) |
| s390x emission view | `include/air/s390x_layout.h` (`S390xAbiView`) |
| AArch64/RV64 emission view | `include/air/risc64_layout.h` (`RiscAbiView`) |
| Build integration | `CMakeLists.txt`: `src/abi_profile.c` in the `air` target |
| Tests | `tests/test_abi_profile.c` (`air_abi_profile` CTest, `air_abi_profile_test` Bazel) |

## Build and test

From the standalone AIR checkout:

```sh
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release -DAIR_BUILD_TESTS=ON
cmake --build build -j16
ctest --test-dir build --output-on-failure -j16
```

Result on this worktree (`abi/custom`, base `origin/main` 34966bc):

```
100% tests passed out of 69
Total Test time (real) = 5.94 sec
```

The focused witness:

```sh
./build/test_abi_profile
# abi_profile: ok
```

The C23 frontend is intentionally off in this configuration. The profile
subsystem is a C11 library component and does not depend on AIRcc.

## The descriptor

`AirAbiProfile` carries every policy field the ABI layer can express:

| Field | Meaning |
| --- | --- |
| `preset`, `arch`, `name` | Provenance and target identity |
| `n_int_arg_regs`, `int_arg_regs[]` | Integer argument register file (up to 8) |
| `n_fp_arg_regs`, `fp_arg_regs[]` | FP/SIMD argument register file (up to 8) |
| `n_int_ret_regs`, `int_ret_regs[]` | Integer result registers (up to 2) |
| `n_fp_ret_regs`, `fp_ret_regs[]` | FP result registers (up to 2) |
| `callee_saved_gpr_mask` | Callee-saved GPRs as a 64-bit architectural mask |
| `callee_saved_fp_mask` | Callee-saved FP registers as a 64-bit mask |
| `stack_align` | Required stack alignment in bytes |
| `red_zone_size` | Leaf red-zone bytes |
| `shadow_space_bytes` | Caller-owned home space before stack arguments |
| `stack_cleanup` | `caller` or `callee` pops arguments |
| `argc_reg` | `none`, `ah`, or a GPR id carrying a variadic count |
| `variadic_fp_in_gpr` | Variadic FP arguments travel in GPRs |
| `push_all_args` | Every argument is passed on the stack |
| `is_holyc` | Guest language mode flag |
| `tls_model` | Host, guest peephole, real FS/GS, ELF global/local, emulated |

`air_abi_profile_validate()` checks counts and caps, duplicate registers in a
file, ids below 64, `argc_reg` range, power-of-two stack alignment, and that a
result register is never also callee-saved (the epilogue would clobber it).
`air_abi_profile_parse()` validates its result before returning.

## Textual grammar

```
[preset][,key=value...]
```

The first token may be a preset name, or the whole string can start with a
`key=value` override (the base is then `default`). An absent or empty
specification, or `default`, selects `air_abi_default_preset(arch,
is_holyc)`.

The `aircc` CLI forwards `-mabi=` to the C frontend, but the C target
checks accept only standard presets: `sysv` or `ms` on x86-64, and the native
preset on the ABI-checked cross targets (AArch64, RV64, s390x, E2K; `aircc`
validates and then drops `-mabi=` for those). A `key=value` override makes the
profile `custom`, which those checks reject. The override grammar below is a
library-client interface (`air_abi_profile_parse`), not a supported `aircc`
spelling for C input.

| Key | Values |
| --- | --- |
| `arch` | `x86_64`, `aarch64`, `riscv64`, `s390x`, `e2k`, `airbc`, `wasm32`, `wasm64` |
| `name` | Any non-comma text shorter than `AIR_ABI_NAME_CAP` |
| `tls` / `tls-model` | `host`, `fs-peephole`, `fs-gs-real`, `global-exec`, `local-exec`, `emulated` |
| `argc-reg` | `none`, `ah`, or any GPR (`rax`..`r15`, `r10`, ...) |
| `stack-cleanup` | `caller`, `callee` |
| `stack-align` | Power of two, 1..256 |
| `red-zone` | 0..4096 |
| `shadow-space` | 0..4096 |
| `variadic-fp-in-gpr` | `0`/`1` |
| `push-args` | `0`/`1` |
| `holyc-mode` / `guest-mode` | `0`/`1` |
| `int-args`, `fp-args` | A register list, or a count that truncates the preset's list |
| `int-rets`, `fp-rets` | A register list |
| `callee-saved-gpr`, `callee-saved-fp` | A register list; replaces the preset mask |

Lists are separated by `+`, `|`, or `:` because `,` separates keys. Entries
are register names, decimal register ids, or (for masks) `0x`-prefixed bit
literals. Integer names accept `rax`..`r15`, their 32-bit aliases, `al`, and
generic `xN`/`rN`/`wN`/`aN` spellings; FP names accept `xmmN`, `vN`, and `fN`.
For example:

```text
sysv,arch=aarch64,name=VendorTest,int-args=x0+x1+x2+x3,fp-args=v0|v1,\
int-rets=x0,fp-rets=v0,callee-saved-gpr=x19:x20,callee-saved-fp=v8,\
stack-align=32,red-zone=256,shadow-space=64,stack-cleanup=callee,\
argc-reg=r10,variadic-fp-in-gpr=0,push-args=1,tls=global-exec,holyc-mode=1
```

(The backslashes are shell continuation only; the specification itself is a
single line.)

## Client API: per-function and per-scope presets

A function's ABI is resolved in this order:

1. `AirFunction.abi_profile`, a borrowed pointer attached to the function
   itself.
2. The thread-local profile stack, when non-empty.
3. The target's native descriptor.

The per-function attachment is what a client should use when functions are
queued, compiled later, promoted to another tier, or handed to another
thread. The stack is for lexical scopes (a driver flag, a `#exe{}` block)
where several functions share one contract:

```c
#include "air/abi_profile.h"

AirAbiProfile guest;
char err[256];
if (air_abi_profile_parse("templeos-native", AIR_ARCH_X86_64, 1,
                          &guest, err, sizeof err) != 0) {
  /* err describes the bad field */
}

/* Per function: survives queues and promotion. */
AirFunction fa = { /* ... */ .abi_profile = &guest };
air_compile(AIR_TARGET_X64_SYSV, &fa, &code);

/* Per scope: applies to every function compiled inside it. */
if (air_abi_push_profile(&guest) == 0) {
  AirFunction fb = { /* ... */ }; /* no attachment: uses the stack */
  air_compile(AIR_TARGET_X64_SYSV, &fb, &code);
  air_abi_pop_profile();
}
```

The attachment is borrowed, not owned: the profile must outlive the
compilation. `air_abi_push_spec()` is the one-call push form.
`air_abi_current_profile()` returns the top of the stack, or a fallback
profile when the stack is empty. `air_abi_set_fallback_profile()` replaces
that fallback (`NULL` restores the built-in default), and
`air_abi_reset_profile_stack()` empties the stack.

`AirFunction` is copied normally, so the pointer travels with the IR into
worker queues and tiered promotion. The stack is `_Thread_local` and does not
leak between threads; a function compiled on another thread must either carry
an attachment or be compiled inside a scope that pushes the same profile.
`src/tier.c` does not read the profile stack itself, so no promotion decision
changes because of a profile.

The empty-stack fallback in standalone AIR is `AIR_ABI_SYSV`. The Aiwnios
monorepo source defaulted to `AIR_ABI_AIWNIOS_SYSV`; a guest client must
install its profile explicitly. This is a deliberate decoupling, not an
accident.

## Driver and embedder surfaces

The standalone driver (`airc`) accepts `--air-abi=SPEC` (or `--air-abi SPEC`)
anywhere in its argument list:

```sh
airc emit x64-sysv --air-abi=sysv,stack-align=32 in.air out.bin
airc emit --air-abi=custom,int-args=rsi+rdi+rdx+rcx+r8+r9 x64-sysv in.air out.bin
```

The driver parses the specification once with `air_abi_push_spec()` and
installs it as the invocation scope; every function compiled in that
invocation inherits it. `air_abi_push_spec()` is the JIT-entry equivalent of
the flag, and `air_abi_pop_profile()` releases the scope. An invalid
specification is rejected before code generation:

```
airc: invalid --air-abi 'sysv,stack-align=3': stack-align must be a power of two in 1..256
```

Embedders have two per-function hooks above that scope:

* `AirFunction.abi_profile` - a borrowed pointer attached to one function.
* `air_abi_set_function_resolver(fn, ctx)` - a callback consulted when no
  attachment exists. It receives the `AirFunction` being compiled and fills
  an `AirAbiProfile`; for example Aiwnios can select a preset per function
  from its own metadata without touching the thread-local stack.

Precedence is: attachment, resolver, invocation/thread-local scope, native
descriptor. A profile that resolves to the native descriptor is treated as
native, so the default code path and its scratch heuristics stay untouched.

## Presets

| Preset | Arch | Notable policy |
| --- | --- | --- |
| `aiwnios-sysv` | x86-64 | SysV register file, `%ah` argc, peephole TLS |
| `templeos-peephole` | x86-64 | All args on stack, callee cleanup, 8-byte align, peephole TLS |
| `templeos-native` | x86-64 | `templeos-peephole` with real `%fs:`/`%gs:` TLS |
| `sysv` | x86-64 | Standard SysV, host TLS |
| `ms` | x86-64 | Win64, 32-byte shadow space, variadic FP in GPRs |
| `aapcs64` | AArch64 | x0..x7 / v0..v7, x19..x28 and v8..v15 saved |
| `lp64d` | RV64 | a0..a7 / fa0..fa7, LP64D saved sets |
| `s390x` | s390x | r2..r6 / f0,f2,f4,f6, 160-byte register save area |
| `e2k` | E2K | Windowed parameter registers, no software saved mask |
| `airbc` | AIRBC | No register args, push all args, emulated TLS |
| `wasm32`, `wasm64` | Wasm | No register args, emulated TLS |
| `custom` | x86-64 | Starts from SysV with an empty registration |

## x64 emission integration

`include/air/x64_layout.h` builds an `X64AbiView` for every allocation:

* If the profile stack is empty, the view is the compile-time native
  descriptor (SysV on Linux, Win64 on Windows), so the default path is
  byte-identical by construction.
* If a client profile is pushed, the view takes its integer and FP argument
  files, integer and FP result files, callee-saved GPR/FP lists (ascending
  mask bits), stack alignment, and shadow space. A non-x86-64 profile is
  ignored and the native view stays.

The allocator, prologue/epilogue, and call lowering consume the view:
incoming parameters, outgoing call arguments, callee-save pushes/pops,
XMM variable promotion, return-value stores, outgoing stack area and frame
padding. When a profile asks for more than 16-byte stack alignment, the
prologue adds a dynamic `and rsp, -align` after the frame allocation and the
epilogue restores RSP from RBP.

Byte-identity evidence (FNV-1a 64 of every emitted byte, four functions:
two-int add, FP add, seven-argument sum, frame load/store):

| Build | add2 | f64add1 | sum7 | frame |
| --- | --- | --- | --- | --- |
| SysV before/after | `38207e2bb8ce5fad` | `1f2d40b3f95fbb22` | `6416cdc934581909` | `4d0cdd1d94f4573c` |
| Win64 before/after | `9fe7882dd9106f6b` | `a644984b5f3a7153` | `73a36eb838e5a062` | `4d0cdd1d94f4573c` |

The same digests are produced by building the base commit and the changed
tree and diffing their output. `tests/test_abi_profile.c` additionally
asserts that an explicitly pushed `sysv` profile emits exactly the same bytes
as the empty-stack default.

### x64: truly configurable vs still compile-time

| Configurable from `AirAbiProfile` | Still compile-time |
| --- | --- |
| Integer/FP argument register files (incoming and outgoing calls) | `AIR_X64_WIN64` target selection and platform-only paths |
| Integer/FP result register files (scalar, and the multi-register SysV return path) | Scratch XMM registers (`x64_xmm_tmp0/1`) |
| Callee-saved GPR list (allocator, pushes, pops) | x87 and SSE128 return conventions |
| Callee-saved FP list (XMM variable promotion and save area) | Fixed `%rax:%rdx` staging for div/mod and `%cl` shifts |
| Stack alignment, including dynamic realignment above 16 | Win64 4 KiB guard-page probing |
| Shadow space in the outgoing area | Red zone: carried in the descriptor, never used by the emitter |
| Argc register policy: `%ah` mirror when `argc-reg=ah`, `%al`-only when `none`, a free GPR when one exists | Win64 positional argument window and its shadow layout |
| `arch`/`name`/`holyc-mode` and all descriptor-only fields | TLS model, stack cleanup, variadic flags: descriptor-only for x64 |

## s390x emission integration

`include/air/s390x_layout.h` builds an `S390xAbiView` with the same
precedence: per-function attachment, embedder resolver, thread-local scope,
native descriptor. The native descriptor is the Linux-on-Z ABI: integer
arguments in `r2..r6`, FP arguments in `f0/f2/f4/f6`, results in `r2`/`f0`,
callee-saved `r6..r13` (FP `f8..f15`), an 8-byte stack unit and the 160-byte
register save area.

Consumed by the s390x backend:

* integer and FP argument placement, for incoming parameters, outgoing calls
  and tail calls (`s390x_arg_loc`);
* integer and FP result registers;
* the callee-saved GPR set: prologue/epilogue saves, pin preservation and
  frame-omission checks. The native set keeps the exact incumbent
  `stmg r6,r15,48(r15)` / `lmg r6,r15,disp(r11)` pair; a custom set saves runs
  into the ABI save area and always preserves the link register.

Byte-identity evidence (FNV-1a 64 of machine code plus relocation records;
five functions: two-int add, seven-argument sum, FP add, frame load/store,
call with a cross-call variable):

| Build | add2 | sum7 | fp | frame | call |
| --- | --- | --- | --- | --- | --- |
| s390x before/after | `8aab8d5a38859771` | `af537f7948411a23` | `611168c037abd289` | `fb04bb4d7450c01e` | `d5265c464ae5ba64` |

Still native-only on s390x: the FP callee-saved mask is carried but the FP
SSA pool (`f1/f3`) is unchanged, stack alignment and the 160-byte header are
fixed, and TLS/cleanup/variadic flags are descriptor-only.

The s390x witness uses `int-args=r3+...`, `int-rets=r8`,
`callee-saved-gpr=r12+r13`: an assembly `_start` passes the argument in `%r3`,
checks the result in `%r8`, and verifies `%r12`/`%r13` sentinels survive. It
executes under `qemu-s390x` when available (it is exercised on this host),
and the test also asserts that an explicit `s390x` preset reproduces the
native object exactly and that the custom prologue saves `r12/r13` rather
than the native `r6..r15` range.

## AArch64 / RV64 emission integration

`include/air/risc64_layout.h` builds a `RiscAbiView` for both targets with
the same precedence chain. The native descriptor is AAPCS64 for AArch64
(`x0..x7` / `v0..v7`, result `x0`/`v0`, saved `x19..x28` / `v8..v15`) and
LP64D for RV64 (`a0..a7` = `x10..x17` / `fa0..fa7`, result `a0`/`fa0`, saved
`s1,s2..s11` and `fs0,fs1,fs2..fs11`).

Consumed by the shared backend:

* integer and FP argument placement for incoming parameters, calls and tail
  calls (`risc_arg`);
* integer and FP result registers (`int_ret`/`fp_ret`);
* the callee-saved GPR mask for pin preservation and callee-saved variable
  promotion, and the callee-saved FP mask as a filter on the FP promotion
  pool.

Fixed architectural roles are validated per target. A profile that claims
SP/FP/link, the per-function scratch set, AArch64 `x18` (platform) or `x28`
(TLS, argument/result lists only) or RV64 `x4` (thread pointer) is rejected
with `ABI profile claims a fixed architectural register`. `x28` remains
legal in a saved mask because the native AArch64 ABI already preserves it.

Byte-identity evidence (FNV-1a 64 of machine code plus relocations; five
functions: two-int add, seven-argument sum, FP add, frame load/store, call
with a cross-call variable):

| Build | add2 | sum7 | fp | frame | call |
| --- | --- | --- | --- | --- | --- |
| AArch64 before/after | `87411230cb899824` | `b0014529772bc051` | `1064fd7e65222f7b` | `3f8a44800ce5fa07` | `8cbf29da7a55174c` |
| RV64 before/after | `35fefdef2d3342f8` | `35cc4438a93550b9` | `0f349b6947c1faae` | `d3bf600c2f57906a` | `0370bd85866ed178` |

What each arch honors now:

| Arch | Argument files | Result regs | Saved mask | Rejected fixed roles |
| --- | --- | --- | --- | --- |
| AArch64 | integer + FP | integer + FP | GPR drives saves/pins; FP filters promotion | `x18`, `x28` as arg/ret, scratch |
| RV64 | integer + FP | integer + FP | GPR drives saves/pins; FP filters promotion | `x4`, scratch |

Still native-only: the RV64 rule that FP arguments share the integer
ordinal counter (kept from the incumbent ABI), FP fixed-role validation,
stack alignment/frame shape, and the ordering of the native promotion lists
(they are filtered by the masks, not regenerated).

`test_risc_abi_profile` asserts native-preset object identity for both
targets, that a custom register file changes the object, that the saved mask
drives `risc_callee_saved`, and that fixed-role claims are rejected. Under
`qemu-aarch64` and `qemu-riscv64` it executes a custom preset
(`int-args=x1+...`/`x11+...`, `int-rets=x2`/`x12`): the assembly caller passes
the argument in the custom register, reads the result from the custom result
register, and verifies a callee-saved sentinel. Both witnesses exit 0 on this
host.

## Per-arch support matrix

| Backend | Argument files | Result regs | Saved masks | Stack metadata | What is rejected | Evidence |
| --- | --- | --- | --- | --- | --- | --- |
| x64 SysV/Win64 | yes | yes | GPR + FP | alignment, shadow space; `argv` argc policy | none (the native descriptor is the profile) | digests, permuted witness, argc test |
| s390x | yes | yes | GPR (FP carried) | native | none | digests, QEMU witness |
| AArch64 | yes | yes | GPR + FP filter | native | `x18`, `x28` as arg/result, scratch | digests, QEMU witness |
| RV64 | yes | yes | GPR + FP filter | native | `x4`, scratch | digests, QEMU witness |
| Wasm32/64 | rejected | not consumed | not consumed | `stack_align` not consumed (guest-managed) | any register argument file | `test_stack_machine_abi` |
| JVM | rejected | not consumed | not consumed | `stack_align` drives private-frame padding | any register argument file | `test_stack_machine_abi` |
| E2K | native only | native | native | native | - | not started (windowed register file) |

## Wasm and JVM: stack-machine metadata

Both stack-machine backends resolve the client profile with the same
precedence (`air_abi_resolve_for_function`). What they can express is small:

* `push_all_args` describes the only passing model - arguments are locals and
  call operands are pushed on the operand stack - so it is accepted either way
  and never changes codegen.
* A profile with a register argument file is rejected with
  `stack-machine backend has no register argument file`; this is the only
  codegen-affecting validation.
* JVM: `stack_align` drives the private-frame padding arithmetic (`align_to`
  in `frame_validate`); the default 16 keeps class bytes identical.
* Wasm: stack alignment is not consumed because the linear-memory stack is
  guest-managed. Wasm has no architectural stack-alignment requirement AIR
  could enforce.
* Result registers, saved masks, argc register, TLS model and cleanup owner
  are not consumed by either backend.

`test_stack_machine_abi` asserts that `push-args=1` leaves both outputs
unchanged, that `stack-align=32` changes the JVM class but not the Wasm
module, and that a register argument file is rejected on both.

## Caller/callee witness

`tests/test_abi_profile.c` compiles real AIR functions with the native x64
emitter, executes them from a C caller, and asserts the result. It checks a
two-integer callee and an FP callee (`arg0 + 1.0`) against the SysV register
files (`rdi rsi rdx rcx r8 r9`, `xmm0`..`xmm7`) that the host caller and the
AIR callee actually use. A permuted descriptor is the negative control: it no
longer matches the machine's first two argument homes.

A second witness uses a fully custom preset that differs from SysV:
`int-args=rsi+rdi+...`, `callee-saved-gpr=r12+r13`, `callee-saved-fp=xmm8`,
`stack-align=32`, `shadow-space=64`. It proves:

* the compiled callee reads `arg0` from `%rsi` and `arg1` from `%rdi`: an
  assembly caller that honors the preset gets `100 - 7 == 93`, while an
  ordinary C call is permuted;
* the prologue pushes `%r12`/`%r13` (not `%rbx`), the saved mask is exactly
  the preset's, and the frame is 32-byte aligned with an `and rsp, -32`;
* a calling function reserves the 64-byte shadow space, while the native
  control reserves none;
* an explicitly pushed `sysv` preset reproduces the empty-stack bytes.

A further test compiles two functions on one thread with different presets
(SysV and the reversed custom one) while a decoy profile sits on the stack:
each function follows its own attachment, and an unattached function follows
the stack; the resolver hook is checked to outrank the stack and to lose to
an attachment. The argc policy test checks that the native default and
`aiwnios-sysv` mirror the count into `%ah`, while `sysv` (`argc-reg=none`)
emits only the `%al` XMM count.

`air_abi_driver_flag` runs the driver on `examples/sum.air`: the default
object equals an explicit `--air-abi=sysv` object, `stack-align=32` and a
custom integer register file each change the object, and
`--air-abi=sysv,stack-align=3` exits non-zero with a `stack-align`
diagnostic and writes no object.

## Known gaps and divergences

* The standalone `air` target now compiles `abi_profile.c`; the old standalone
  export did not, so linking `air_abi_*` from a pure standalone build used to
  fail. That is fixed here.
* `int-args`/`fp-args` used to accept only counts. They now accept full
  register lists as well; a count keeps the preset's first N registers.
* The parser exposes no aggregate classification, no argument *type* rules,
  and no unwind tables. Those stay in the client.
* `AirAbiProfile` carries no reserved-register set, no pins, and no frame
  layout. `AirFunction` and the target layout own those.
* Only the x64 emitter consumes the profile. AArch64, RV64, s390x, E2K, Wasm,
  JVM and AIRBC keep their compile-time ABI descriptors.
* On x64, the red zone is descriptive (the emitter never allocates in it),
  and the TLS model, stack-cleanup owner and variadic flags are not
  consumed. The argc register is consumed as `%ah` vs `%al`-only; an
  arbitrary GPR is materialized only when it has no other role, and under
  the native register assignment every GPR already has one (argument,
  result, scratch, or callee-saved), so the emitter declines to clobber it.
* The per-function attachment is borrowed, not owned: `AirFunction.abi_profile`
  must outlive compilation. A function with no attachment compiled on a
  thread whose stack is empty gets the native descriptor.
* The empty-stack fallback differs from the monorepo source (SysV here,
  Aiwnios SysV there) as described above.

## Salvage list from the monorepo branch

The Aiwnios monorepo AIR tree (`compiler/` at `retard-air-decouple-1222`)
contains many changes that standalone AIR `origin/main` (34966bc) does not.
This is a curated list of what is worth porting, not a merge plan. Files are
grouped by value.

### Correctness fixes (port first)

| Fix | Where | Why |
| --- | --- | --- |
| RV64 variadic FP arguments count as integer arguments | `risc64_layout.h` | The LP64D psABI passes variadic float/double in a0-a7/stack, never fa0-fa7; `printf("%f")`/`va_arg` otherwise reads garbage |
| Cross-block operand guard in the TCO frame-escape scan | `block_tco.h` | `derived[v->a-start]` underflows for an operand defined in another block: OOB read, and it can miss an escape and wrongly enable TCO |
| Atomic PGO block counters | `src/pgo.c` | Plain LOAD/ADD/STORE loses counts when threads update the same block |
| Cross-process lock around PGO merge-save | `src/pgo.c` | Two processes merging one profile path lose updates |
| Width-aware shift-chain combining | `local_combine.h` | 64-bit-only masking can fold a u32 SHR chain to a nonzero shift where the true result is zero |
| Treat volatile/unknown memory as a scheduler barrier | `src/sched.c` | The scheduler could move loads/stores across a volatile access |
| Reject volatile/unknown frame-promotion candidates | `x64_frame_promotion.h` | Promoting a volatile access into a register would drop the mandatory load/store |
| Require a full-width, non-degenerate ADD for addressing modes | `x64_layout.h` | A 32-bit or degenerate add folded into one 64-bit address loses the upper half or the offset hint |
| Validate memory modes even with `skip_verify` | `src/arch/x86_64/driver/allocated_codegen.inc` | `skip_verify` bypassed the only rejection, then lowered at the wrong width |
| Reject volatile/unknown memory on unsupported targets | `src/air.c` | Otherwise silently lowered as an ordinary access |
| Consume dynamic vargc in RAX before parallel argument moves | `x64_layout.h`, `src/x64.inc` | An argument move reading RAX can clobber the variadic count |
| Validate memory modes at layout entry | `risc64_layout.h`, `s390x_layout.h` | Unknown aux bits were masked to a width and emitted as ordinary memory |
| Reject volatile in JVM/direct emitters | `src/jvm.c`, `src/private.h` | A marked access would be emitted as a normal load/store |
| Skip volatile frame slots in promotion | `risc64_layout.h` | A volatile local could be cached in a register |
| Wrap memory32 addresses in Wasm | `src/wasm.c` | Wasm address arithmetic is modulo 2^32; sign-extended i32 pointers hit the `unreachable` guard |
| Guard `wasm_get` against `UINT32_MAX` | `src/wasm.c` | A dead-but-consumed value encodes `local.get 0xffffffff`, invalid Wasm |
| Attach PGO with the full function fingerprint | `src/tier.c` | A same-CFG profile from another function or build could attach |

Most of the volatile rows are one shared model: the `AIR_MEM_VOLATILE` aux bit
and the `air_mem_is_volatile` / `air_mem_has_unknown_mode` helpers in `ir.h`
and `block_ir.h`, plus emitter support. Port that cluster as one unit; the
individual guards are only correct once the model and every emitter agree.

### Features worth porting

| Feature | Where | Why |
| --- | --- | --- |
| PGO v2 format: build-id header, full-IR function fingerprint, AIRPGO02 trailer | `pgo.h`, `src/pgo.c` | Rejects stale or cross-build profiles; breaks the on-disk format, so do it once |
| Raw-asm effect contracts (`contract`, memory, clobbers) | `ir.h`, `block_ir.h`, `frame_reload.h` | Lets reload and verification reason across declared-pure asm instead of treating every blob as opaque |
| Per-register clobber records for x64 asm | `x64_layout.h`, `block_sched.h` | Keeps values in registers the asm does not destroy instead of spilling at every asm; biggest codegen-quality win |
| PGO block ordering, hot-edge inversion, counters | `x64_layout.h` | Profile-guided layout; byte-identical without block counts |
| 32-bit IMUL/ALU forms when only the low half feeds a ZEXT | `x64_layout.h` | Shorter encodings with last-use and evaluation-order guards |
| SEXT straight from the ABI result register | `x64_layout.h` | Removes a copy home when the extension is the call result's only use |
| Parallel-call path for SysV varargs and label-only asm | `x64_layout.h`, `emitters/x86_64.h` | Avoids push/pop argument shuffles |
| `AIR_MEMCHR` / `AIR_STRLEN` opcodes and lowering | `block_ir.h`, `x64_layout.h`, `risc64_layout.h`, `register_text.inc` | Implements two library ops that have no AIR lowering today |
| `AIR_X64_PAUSE` | `block_ir.h`, `x64_layout.h`, `emitters/x86_64.h` | Spin-loop hint plus barrier modelling |
| Wasm standalone module mode | `src/wasm.c` | In-module frame arena, relocations, linked output; large, port only if standalone Wasm is a goal |
| Wasm copy propagation, loop-aware relayout, frame-var SSA | `src/wasm.c` | Better Wasm output with no correctness dependency |
| RV64 short call pair (`auipc ra,0; jalr ra,0(ra)`) | `risc64_layout.h` | Removes blob load plus indirect jump; AArch64 already has the equivalent |
| AArch64 switch bit test via TBZ | `risc64_layout.h` | One-word peephole, same branch target |
| E2K volatile ordering token | `src/e2k.c`, `src/e2k_sched.c` | Correct volatile semantics on E2K; depends on the marker model |
| Loop-idiom and slot-branch rewrites | `src/risc.c`, `src/s390x.c`, `src/x64.inc`, `src/arch/x86_64/driver/opt_pipeline.inc` | Optimization; the slot-branch pass lives in `src/cfg_slot_branches.inc` |
| Text format 3.1, `.volatile.` syntax, memory-record formatter | `text.h`, `src/text.c`, `full_text.inc` | Round-trips the newer IR records |
| Scheduler: SEXT/ZEXT through COPY, contracted-asm transparency | `src/sched.c` | Lets the copy die and treats declared no-memory asm as transparent |
| `AirAbiProfile` descriptor, full parser, scope stack | `abi_profile.h`, `src/abi_profile.c` | Ported by this change |

Shared-CIR hazard certificates and the scheduler support for them are inert
without a certificate producer; skip them unless the shared CIR frontend is
also brought over.

### Not worth porting

* The classic TempleOS ABI mode in `x64_layout.h` (`x64_allocate_mode`,
  `classic_pop`, `ret imm16`, extra saved GPRs). Only the HolyC/TempleOS
  frontend uses it; a standalone client should express it with an ABI
  profile instead.
* `holyc_abi.h`, `holyc_batch.h`, `cir_holyc.h`, and the HolyC frontend glue:
  these bind AIR to the Aiwnios runtime and the AIRcc driver.
* HCRT `.BIN`/`AIWNIOS_IMPORT_SYMS` LTO support and the reflection bridge
  that reaches into `../runtime/bootstrap`: runtime concerns, not AIR library
  concerns.
* `AIWN_EXPERIMENTAL_TIER_LIFECYCLE` owner-queue plumbing: Aiwnios tier
  lifecycle.
* Generated bootstrap rewrite tables as a porting target. Port the proven
  arithmetic or the rule source, not the checked-in snapshots.
* The `x64_abi_profile.h`/generated-rule includes in `x64_layout.h`: build
  infrastructure of the monorepo, not library behavior.
* The HolyC/Aiwnios-specific ABI presets and `%ah` argc handling as AIR
  defaults. Keep them as presets in a client-owned profile instead.

## Lane handoff

Branch `abi/custom` in the standalone AIR checkout, based on `origin/main`
34966bc, never pushed. Commits in order:

| Commit | Subject |
| --- | --- |
| `d3ffe50` | abi: add customizable ABI profile descriptor, parser and scope stack |
| `1f916a6` | x64: drive argument, result, saved-register and stack policy from ABI profiles |
| `8d3eb80` | abi: attach profiles per function and consume the argc-register policy |
| `96e8ca9` | abi: add --air-abi driver flag and per-function resolver hook |
| `15d2db7` | s390x: consume ABI profiles for argument, result and saved-register placement |
| `8d27a7b` | risc: consume ABI profiles for AArch64 and RV64 placement and saved sets |
| this commit | wasm/jvm stack-machine mapping, support matrix and handoff |

Configurable per arch: x64 is the full case (argument/FP files, result
registers, saved GPR/FP sets, stack alignment with dynamic realignment,
shadow space, argc-register policy); s390x honors argument/FP files, result
registers and the saved GPR set; AArch64/RV64 honor argument/FP files, result
registers and saved GPR/FP masks with fixed-role rejection; Wasm/JVM only
reject register files and (JVM) consume stack alignment.

Stays native: E2K entirely; the FP SSA pooling on s390x; RV64's incumbent
FP/integer ordinal coupling; stack shape on s390x/risc; TLS, stack-cleanup
owner and variadic flags on every backend; the x64 scratch XMM choice,
x87/SSE128 returns and Win64 probing.

Tests: `air_abi_profile` (parser, presets, scope stack, resolver, x64 and
custom witnesses), `air_abi_driver_flag` (airc `--air-abi`), `air_s390x`
(including a QEMU witness), `air_risc_abi_profile` (including QEMU AArch64 and
RV64 witnesses), `air_stack_machine_abi`. Standalone suite: 72/72 in this
worktree on x86-64 Linux; cross witnesses run under qemu-s390x, qemu-aarch64
and qemu-riscv64 when installed.
