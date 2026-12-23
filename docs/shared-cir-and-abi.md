# Shared C/HolyC lowering and the two x86 ABIs

This is a shared CIR migration contract. HolyC source compilation and the
paired runtime described below belong to the separate Aiwnios product tree.
Standalone AIR carries the shared CIR utilities and original C23 frontend,
not a HolyC frontend or the former native C23 LTO route. Historical CIR
serialization details do not describe an active standalone driver mode.

## A shared frontend pipeline, distinct source grammars

See [common-typed-cir.md](common-typed-cir.md) for the concrete shared typed,
effect-aware Apter CIR (`compiler/include/air/cir.h`, `compiler/src/cir.c`),
its hazard model, the live C23 scalar arithmetic + load/store migration, and
the HolyC bridge (`compiler/include/air/cir_holyc.h`).

Use one `aircc` driver, target/ABI selection, compilation pipeline and
Apter-backed CIR implementation. C and HolyC keep dialect-specific parsing,
name lookup, type construction and diagnostic rules. The wrappers should
select the dialect and build mode rather than own their own target backend.
The [native build-tree endpoint](../../docs/BUILD_AND_TEST.md#native-unified-driver)
already routes `aircc -std=holyc --jit` to the paired runtime, not to a
unified CIR pipeline. Existing Aiwnios switches still belong to the separate
legacy entry.

These are the current boundaries:

| Path | Owned representation |
| --- | --- |
| AIRcc C23 | `c23/frontend/cir.h`: typed instructions, explicit CFG, and typed operands, calls, and globals. Native lowering is in `c23/frontend/cir_air.c`. |
| Aiwnios bootstrap C-written HolyC parser | `compiler/holyc/frontend/parser.c` emits the HolyC CIR in `compiler/holyc/frontend/cir.c` and `c/cir.h`: 256-node immovable slabs, stable IDs, and a dense execution-order view. It is not a C23 parser. |
| Self-hosted HolyC | `Src/KernelA.HH` mirrors the CIR and array prefix. `Src/AIWNIOS_CodeGen.HC` lends data through `compiler/holyc/frontend/direct_handoff.c` into `compiler/holyc/backend/block_lower.inc`; the lifetime belongs to the HolyC caller. |
| AIR scheduler | `src/sched.c` has Apter-64 scheduling storage. That layout is private to the optimizer, not a frontend interchange or wire format. |

Share the storage and builder behind a deliberately small typed contract.
Retain stable node IDs across pass rewrites, and produce a dense iterator for
code generation. Separate fixed records from variable-arity operands and
metadata. For adoption, start with a scalar function from each source
language, and compare the emitted AIR IR, runtime outputs and diagnostics.
Do not start by casting one compiler's existing struct to the other's:
aggregate values, C varargs, atomics, labels, source/exception metadata and
HolyC's borrowed frame data have different requirements. Add them through
explicit operations and side tables as differential fixtures become available.
Keep producer provenance and ownership, not language-specific rules in the
target emitter.

## Reflection is a shared query, not a frontend AST

`include/air/scalar_storage.h` is the single reflection/layout service. Its
original fixed-width integer storage recipe is unchanged; the same header now
also carries a producer-neutral description of resolved facts:

- `AirReflectType`: kind, storage kind, size, alignment, bit width, natural
  alignment, flags, array element/count/stride, and record members.
- `AirReflectField`: member name, type, byte offset, bit-field offset/width.
- `AirReflectDecl`: declaration name, kind (object, parameter, function,
  typedef, field, enum constant, tag), type, register/frame location, pointer
  depth and flattened element count.
- `AirReflectDebugLocal`: the subset a legacy HCRT debug local (and a future
  airdb DWARF reader) needs.
- `AirReflectAbi`: the SysV eightbyte classes, with the same merge rules and
  post-merge cleanup the C frontend already uses.

Both producers hand in facts they have already computed: the C23 frontend
adapts `Type`/`Field`/`Var` in `c23/frontend/reflect.c` and uses the shared ABI
walk in `cir_type`, while the HolyC frontend adapts `CHashClass`/`CMemberLst`
after `PrsClass` completes a record. Consumers only query the description;
they never see a frontend type, and there is no second metadata path.
Descriptions are metadata, not proofs about an address, so validation checks
self-consistency (bounds, alignment, strides, bit widths) rather than program
correctness.

## ABI is a lowering profile, not a lexer feature

Native is the default for hosted Aiwnios. Design an explicit x86-64 legacy
profile, provisionally `-mabi=templeos`, for free-standing compatibility.
The actual assembler syntax and selected ABI are independent. Treat a custom
profile as a validated description rather than letting each function or
frontend make up preservation rules:

- Argument and return classification, order, alignment and hidden storage.
- Stack ownership, entry alignment, caller or callee cleanup, and typed
  variadic/callback handling, including calls across profiles.
- Caller/callee-saved registers, reserved registers, flags and frame policy.
- Separate policy for FS/GS segment usage, including privilege and who
  initializes or restores their bases. In hosted mode, never overwrite the
  system C runtime's TLS base to impersonate TempleOS.
- Stable identity and diagnostics when objects, functions or function
  pointers disagree about ABI. An unimplemented flag combination must
  reject rather than generate a native call that looks like a legacy call.

Do not confuse the hosted shim with the historical convention. In current
Aiwnios, `asm/ffi_call_tos.s` and `asm/miscTOSX86.s` enter from SysV register
arguments, despite their names. The host thunk in `compiler/holyc/backend/ffi_thunks.inc`
packs words for its legacy wrapper, mirrors its return from RAX to XMM0, and
maintains the two-frame RBP chain inspected by `Caller()`. Current AIR x64
also carries a HolyC argument count in AH separately from SysV's AL XMM
count. These facts describe today's hosted bridge, not the new legacy
profile. Linux hosted HolyC uses GS for the guest task segment while libc
keeps FS; other platforms have separate policy.

The in-tree Linux x86-64 JIT offers an [explicit classic stack bridge](../../docs/BUILD_AND_TEST.md#call-a-trusted-classic-templeos-function-from-hosted-holyc)
for trusted fixed-word callees, including a synchronous cookie-bound callback
into a specified hosted HolyC function. A separately
[marked fixed-I64 definition](../../docs/BUILD_AND_TEST.md#emit-a-separate-classic-entry-from-a-holyc-definition)
can publish a second, compiler-generated classic entry alongside its native
symbol. These are isolated edges, not a full ABI mode for HolyC declarations,
function pointers or unrelated calls.
AIRcc C's ELF SysV and Microsoft choices, and the separate [HolyC Windows
object pilot](../../docs/HOLYC_NATIVE_WIN64_PILOT.md), do not switch the ABI of
the paired JIT or HCRT.

Start with a fixed-arity integer/pointer function and no segment writes.
Use a legacy caller/callee oracle with observable register canaries, stack
pointer checks, recursion and both call directions. Add floating results and
variadic support only with separate references. FS/GS ownership and a full
TempleOS image require another gate in an emulator where the guest owns its
segments. Compiling a fixture alone does not establish a working ABI.

## Replace HCRT bridges with exports only where the new path works

The current native `STK_` wrappers adapt host implementations to the HolyC
guest calling convention. The native library design uses a typed export
manifest and direct native calls on both sides. Retain the compatibility
adapters at explicit legacy boundaries, not in every native call. Register
simple function exports first, compare their ordered binding and exact native
arguments/results with the existing boot path, then admit callbacks and TLS
as separate steps. Old `.BIN` images still need their existing import and
fixup machinery. Replacing it, switching the CLI, and writing a new HCRT
artifact are not the same change.

## Shared CIR switches stay opt-in

The bounded shared descriptors in `include/air/cir_scalar.h`,
`cir_scalar_columns.h`, `cir_cfg_diamond.h`, `cir_cfg_phi.h`,
`cir_loop_slot.h` and `lex_class_span.h` are consumed on both sides of this
contract: the Aiwnios HolyC backend includes the scalar/CFG/loop descriptors,
and both frontends include the lexer span helper. Their integration into the
standalone C23 lowering in `c23/frontend/cir_air.c` is selected by
`AIR_EXPERIMENTAL_SHARED_CIR_*` and `AIR_EXPERIMENTAL_SHARED_LEX_SPAN`, which
default to 0 in the headers. No CMake option turns them on; only
`AIR_EXPERIMENTAL_SHARED_CIR_SCALAR` is wired, through
`AIR_TEST_SHARED_CIR_TRACE` (=2) in `cmake/AirSharedCirTests.cmake`.
Do not prune the headers while Aiwnios still consumes them; retiring the
default-off integration needs coordination with that tree.
