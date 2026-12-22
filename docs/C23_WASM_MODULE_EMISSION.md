# C23 -> Wasm module emission

Status: **Wasm64 emission is implemented for a freestanding subset, including
static data, function pointers and WASI command modules** (`air_c23_wasm_emit`).
The C23 output stage uses real per-function Wasm signatures: the AIR Wasm
emitter resolves a type index per call site from a shared, deduped module type
list, and functions are exported with their actual C signatures. `wasm32-wasi`
is still rejected with an explicit diagnostic (`air_c23_target_guard`): the
frontend data model is LP64 while wasm32 is ILP32.

## What aircc can do now

```sh
aircc --target=wasm64-wasi -ffreestanding -S emit.c -o emit.wasm
aircc --target=wasm64-wasi -ffreestanding -c emit.c -o emit.wasm
aircc --target=wasm64-wasi -ffreestanding prog.c -o prog.wasm   # single TU
```

`-S` and `-c` write one self-contained binary Wasm64 module; the driver does
not invoke `wasm-as` for C input. The link stage is an identity link for one
translation unit (more than one input is rejected, see "wasm-ld" below).

When the translation unit defines `main`, the module is a WASI command:
it imports `wasi_snapshot_preview1.proc_exit`, exports `_start`, and `_start`
calls `main` and exits with its result. The test runs it through `node:wasi`
and checks the exit code.

### Supported subset

- Scalar integer and pointer parameters/results (32-bit and 64-bit), `void`
  results, up to the TU's maximum argument count.
- Direct calls, `if`/`else`, `for`/`while`, comparisons, shifts, bitwise and
  arithmetic integer ops.
- Loads and stores through caller-provided pointers.
- Static data: globals, arrays, string literals, and pointer initializers
  (including pointers to functions), laid out in one data segment.
- Function pointers and indirect calls through a `funcref` table64 and an
  active element segment.
- WASI `_start` + `proc_exit` as described above.

Rejected with a frontend diagnostic (never x86-64 code): `wasm32`, calls to
functions with no definition in the translation unit, TLS, aggregates passed
by value, varargs, and anything the AIR Wasm emitter rejects (inline asm,
native ABI edges, exceptions, ...).

### Module shape

- The shared guest signature is `(i64 x N) -> i64`, where N is the largest
  parameter count in the TU plus two spare words. Exports use that word ABI
  (unused words are zero).
- Five reserved functions precede the C functions. Index 3 is the in-module
  frame allocator (a mutable global holds the frame top); the others trap.
  C function `S` is at index `5 + symbol id` (one more import shifts both the
  reserved block and the guest base when WASI is enabled) and is exported
  under its C name.
- Memory is memory64 (16-page minimum). Static data starts at offset 1024;
  the frame region starts above it with one 4 KiB frame per active call.
- The function-pointer table and element segment are emitted only when a
  function address is taken or an indirect call is lowered.
- No imports except WASI `proc_exit` in command modules.

## Implementation

- `compiler/c23/frontend/wasm_module.c/.h`: section assembler, frame
  allocator, data segment, table/element segment, WASI `_start`, exports and
  diagnostics.
- `compiler/c23/frontend/cir_air.c`: `CIR_TARGET_WASM64`, direct-call address
  rewrite, function-address table values, static-data layout and relocation
  patching, `cir_compile_wasm_module`, and the Wasm branch of
  `emit_verified_air`.
- `compiler/c23/frontend/main.c`: `--target=wasm64-wasi` maps to
  `CIR_TARGET_WASM64`; `--emit-wasm-module` selects the binary output.
- `compiler/c23/native_driver.c`: publishes the module for `-S`/`-c` and
  identity-links a single TU.
- `compiler/src/wasm.c` + `compiler/include/air/air.h`: the
  `AirWasmRuntimeProfile.plain_calls` option emits plain `call_indirect`
  (i64 table64 index) instead of the Aiwnios runtime JIT bridge.
- `compiler/tests/c23/wasm/`: `emit.c`, native `ref_main.c`, Node runners and
  `check_wasm.py` (registered as `air_c23_wasm_emit`).

## Verification

`air_c23_wasm_emit` compiles the same C file with `aircc` and the host
compiler, validates the module under Node, and compares output line by line
with the native executable: calls, loops, branches, integer ops, pointer
loads/stores, globals/arrays/string literals/function pointers, and a WASI
command module run through `node:wasi` (exit code 42). Negative cases check
that aggregates, TLS and undefined calls are diagnosed.

## Measurements (Linux x86-64, Node 26, wasm64, pinned core)

### Module size and instruction count (wasm-opt --metrics)

| Input | Before | Now |
| --- | --- | --- |
| `tests/c23/wasm/emit.c` (full feature test) | 2433 B | 2271 B (-6.7%) |
| arithmetic loop, `-O2` | 273 B / 93 instr | 203 B / 63 instr (-25.6% / -32.3%) |
| arithmetic loop, `-O0` | 405 B / 155 instr | 370 B / 142 instr (-8.6% / -8.4%) |

Optimizations applied: drop the table/element segment when no function
pointer is used, shrink the shared signature from a fixed 16 words to the TU
maximum, drop unused filler types, emit the frame allocator only when a body
actually calls it (at `-O2` the loop frame is fully promoted, so the allocator
was dead code in every module), and re-layout blocks so natural loops are
contiguous before emission. The last one lets the existing region planner emit
real `loop`/`block`/`br_if` structures instead of the `br_table` dispatcher
(relayout alone: 237 B/76 instr -> 203 B/63 instr, -14.3%/-17.1%, `br_table`
count 1 -> 0); implicit fallthroughs that stop being adjacent are emitted as
explicit branches. Local copy propagation in the emitter rewrites reads of a
local that still holds another local's value, tracked within a basic block and
invalidated at every control-flow boundary (a latch can redefine a local read
at a loop header). It measures no net change on the loop (203 B / 63 instr);
its buffered `local.get` emission also fixed a miscompile where a loop-header
read used the parameter local while the latch wrote the AirVar local, which
made `air_wasm64` hang. That test now has a timeout guard.

### Runtime of the loop, before/after relayout (same process, min of 12)

| Build | Time |
| --- | --- |
| aircc `-O2`, before relayout | 186.4 ms |
| aircc `-O2`, after relayout | 79.4 ms (2.35x faster) |
| clang `-O2` wasm64 | 85.6 ms |
| hand-written structured WAT | 81.3 ms |
| aircc `-O0`, before relayout | 311.0 ms |
| aircc `-O0`, after relayout | 92.2 ms (3.4x faster) |

At `-O2` the relaid-out module now matches clang and the ideal structured loop
on this fixture.

### Runtime of the arithmetic loop (20M iterations, min of 10, same process)

| Build | Time | vs native |
| --- | --- | --- |
| native gcc -O2 | 66.7 ms | 1.00x |
| clang -O2 wasm64 | 70.7 ms | 1.06x |
| aircc -O2 | 102.6 ms | 1.54x |
| aircc -O0 | 262.6 ms | 3.9x |

The earlier ~2.8x figure compared an `-O0` aircc module with gcc `-O2`
native code and predates both the frame-allocator trim and the loop relayout.
Remaining headroom is Wasm-level local traffic (Binaryen still removes
redundant local copies); further gains need local coalescing/stackification in
`air_compile_wasm`.

## Remaining work

1. **wasm32.** Fully supported for the freestanding C23 subset.

   | Area | wasm32 | Notes |
   | --- | --- | --- |
   | Module output (`-S`/`-c`) | yes | memory32, i32 data-segment offsets |
   | Full feature fixture | yes | same `emit.c` as wasm64, native-reference match |
   | WASI `_start` | yes | exit code checked under `node:wasi` |
   | Relocatable objects (`--wasm-object`) | yes | one and two TUs through wasm-ld |
   | Static data + `reloc.DATA` | yes | i32 segment offsets, same data symbols |
   | Function pointers | yes | the funcref table stays table64 |
   | `long` | 32-bit (ILP32) | `long long` stays 64-bit |
   | CI | yes | `compiler-wasm` job runs the wasm ctest set |

   The data model is parameterized (`FeOptions.pointer_bits` drives pointer
   types, `long`, size_t builtins and the CIR pointer type) and
   `air_c23_target_guard` asserts `sizeof(void*) == __SIZEOF_POINTER__`,
   `sizeof(long) == __SIZEOF_LONG__` and
   `sizeof(__SIZE_TYPE__) == __SIZEOF_POINTER__` on all eight triples.
   AIR has memory32 bundle bodies and frames, and the C23 module/object
   assembler emits a memory32 variant.
2. **wasm-ld.** `wasm-ld -mwasm64` rejects the emitted artifact with
   "not a relocatable wasm file": aircc emits a finished module, while
   wasm-ld needs wasm objects with a `linking` section and `reloc.CODE`
   entries. Real multi-TU linking therefore needs a relocatable Wasm object
   pipeline (symbol table, relocation sections, unresolved addresses), which
   is a redesign of the AIR Wasm output stage. The current link stage is an
   identity link for one TU and rejects multiple inputs with that reason.
3. **Standard C ABI and WASI libc.** The subset uses the Aiwnios word ABI
   rather than the real C signature, and has no libc, `argv`/`environ`,
   `fd_write`, or other WASI imports beyond `proc_exit`. The AIR Wasm backend
   now supports standalone memory64 frames (`air_wasm_frame`), but the C23
   output stage still calls the bundle emitter and `call_indirect` needs a
   per-call-site type index before the C23 ABI can become the real C one.

## Per-call-site Wasm types

`AirWasmJitOptions.call_signature` lets the AIR Wasm emitter resolve each
call's signature before writing the type section; entries are deduped by
(params, result) against a shared module type list supplied through
`call_types`, and call arguments are padded to the callee's parameter count.
`AirWasmRuntimeProfile` carries the same fields into the body-only emitter, so
the C23 output stage uses it for every function.

The C23 side builds the module type list from every function signature and
every call signature (from the AIR call argument words, which already encode
the ABI expansion), compiles each body against it, and exports functions with
their real types. A direct call is checked against the callee's lowered
signature (argument count, per-argument word type and result type); a mismatch
is a frontend error rather than a runtime `call_indirect` trap. `air_wasm_types`
covers the emitter list, and `air_c23_wasm_emit` covers the end-to-end module.

## Remaining in this lane

- `wasm32`: the frontend data model is LP64 (types.c `TY_PTR` is 8 bytes,
  `cir_air.c` `pointer_type` is 64-bit) while the wasm32 predefines describe
  ILP32, and the AIR frame path is memory64-only. The explicit diagnostic
  stays.
- `wasm-ld`: aircc emits a finished module, which wasm-ld rejects ("not a
  relocatable wasm file"). Real multi-TU linking needs relocatable Wasm
  objects (linking section, `reloc.CODE`, symbol table).
- WASI libc: only `proc_exit` is imported today; `fd_write`, `argv` and the
  rest of the WASI surface are not wired.

## Relocatable Wasm objects (`--wasm-object`)

`aircc --target=wasm64-wasi --wasm-object` emits a relocatable Wasm object
instead of a finished module: the AIR emitter records index relocations
(function indices at direct calls, padded LEB fields), and the module
assembler writes a `linking` custom section (version 2, symbol table) plus a
`reloc.CODE` section. The driver invokes `wasm-ld -mwasm64` for object links.
`air_c23_wasm_object` proves the one-TU roundtrip: object -> wasm-ld ->
validated runnable module with correct results (frames and direct calls).

Current object-path subset and remaining pieces:

- Supported: frames, direct calls, memory imported as `env.__linear_memory`,
  a shared linker-provided `env.__stack_pointer` as the frame arena (no
  per-object frame global), exported function symbols, and cross-TU calls
  (a callee with no definition in the TU becomes a function import with an
  undefined symbol; call relocations target it). `air_c23_wasm_object` links
  two TUs and compares the result with a native reference.
- Also supported: static data (data symbols, segment info,
  `R_WASM_MEMORY_ADDR_*` code relocations and `reloc.DATA` for pointer
  initializers), WASI `_start`, and the function-pointer table
  (`env.__indirect_function_table` import, table symbol, element segment,
  `R_WASM_TABLE_INDEX_I64` at address materialization) together with
  `call_indirect` type-index relocations (`R_WASM_TYPE_INDEX_LEB`).
  `air_c23_wasm_object` covers each case, including a function pointer taken
  in one TU and called in another, compared with the native reference.

### Object relocation field widths

Relocated index fields must be padded to the width the linker writes:
`R_WASM_FUNCTION_INDEX_LEB` and `R_WASM_TYPE_INDEX_LEB` use 5-byte LEBs, but
`R_WASM_TABLE_INDEX_I64` is written as a full 10-byte i64 LEB. A 5-byte
placeholder there makes `wasm-ld` overwrite the rest of the function body.

## Linking archives and multiple TUs

Objects link like native ones; an archive is just a container of objects:

```sh
aircc --target=wasm64-wasi -ffreestanding --wasm-object -c a.c -o a.o
aircc --target=wasm64-wasi -ffreestanding --wasm-object -c b.c -o b.o
aircc --target=wasm64-wasi -ffreestanding --wasm-object -c c.c -o c.o
llvm-ar rcs libbc.a b.o c.o
aircc --target=wasm64-wasi -ffreestanding --wasm-object a.o libbc.a -o prog.wasm
```

`wasm-ld` pulls archive members on demand and resolves cross-TU function and
data symbols; `__stack_pointer` and the indirect function table are provided
by the linker, so every object shares one frame arena and one table.
`air_c23_wasm_object` covers 3 TUs through an archive with data,
table/`call_indirect` and direct calls mixed across objects, compares the
`node:wasi` exit code with a native build, and also covers function pointers
and static data across TU boundaries.

Measured on that 3-TU fixture (`entry(2_000_000)`, min of 8, same Node
process, both at `-O0`):

| Toolchain (-O0) | Module size | Runtime |
| --- | --- | --- |
| aircc + wasm-ld | 891 B | 12.0 ms |
| clang wasm64 + wasm-ld | 691 B | 12.4 ms |
| aircc + wasm-ld (-O2) | 545 B | 5.1 ms |
| clang wasm64 + wasm-ld (-O2) | 529 B | 3.9 ms |

At -O0 AIR is ~29% larger, and the gap is almost entirely code quality
(our code section is 568 B vs clang's 277 B); reworked exports and helper
slots only saved 9 B because wasm-ld's GC already removes unused reserved
slots from the final module. At -O2 the module size gap is ~3% and runtime
is ~1.3x clang's. Narrowing the -O0 gap needs better AIR code generation
(e.g. running the shared SSA/mem2reg passes for the Wasm path), not module
packing.

## Final Wasm support note

The C23 Wasm lane is complete for the freestanding subset on both targets:
module output, relocatable objects, wasm-ld linking (archives and multiple
TUs), WASI command modules, static data with `reloc.DATA`, and
function-pointer tables with per-call type indices all work on wasm32 and
wasm64. `air_c23_wasm_emit` runs the full feature fixture on both targets
against a native reference, and `air_c23_wasm_object` covers one-, two- and
three-TU object links.

Measured on the full fixture at -O0: wasm64 aircc is smaller than clang
(2753 vs 3336 B); wasm32 aircc is larger (5335 vs 3214 B) and its arithmetic
loop is slower (37.6 vs 17.7 ms) because AIR integer SSA is always i64 while
wasm32 is a 32-bit target - clang lowers `long` to i32 directly. The remaining
wasm32 code-size/runtime gap is that word-model mismatch, not a correctness
gap. Known limits: the WASI surface is `proc_exit` only, and wasm-ld needs the
objects aircc emits (a finished module is not relocatable input).
