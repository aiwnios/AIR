# AIRBC Profile 4 — Fully Computable General-Purpose VM (`AirBcVm`)

Profile 4 extends AIR's interpreter family from bounded pure scalar/bundle
profiles (1–3) into a general-purpose, JVM-like execution target implemented in
portable C11 (`compiler/include/air/bc_vm.h`, `compiler/src/bc_vm.c`).

On native hosts with an AIR codegen backend (x86-64, AArch64, RV64, s390x,
E2K), hot functions can transparently tier up to native machine code through
the `AirVmJitCompiler` hook. On portable targets such as WebAssembly
(Emscripten/WASI), execution stays entirely in the C11 interpreter so `aircc`
and `aiwnios` run natively in WASM without host JIT dependencies.

## Memory Model

`AirBcVm` owns a single contiguous little-endian guest address space:

- `[0, 16)`: reserved guard region so guest address `0` always represents `NULL`.
- `[heap_base, heap_limit)`: bump allocator with inline headers (`AVMH` magic),
  first-fit free-list reuse, and adjacent-block coalescing (`air_vm_alloc` /
  `air_vm_free_mem`).
- `[heap_limit, mem_size)`: top-down call/alloca stack used by fixed function
  frames (`frame_size` + `extra_frame`), `AIR_FRAME_ADDR`, `AIR_STACK_SAVE`,
  `AIR_STACK_RESTORE`, and `AIR_STACK_ALLOC`. A frame's logical base is its
  top (the incoming stack pointer), so `AIR_FRAME_ADDR` offsets are negative
  for locals, matching the native backends' `rbp`-relative home convention
  and `AirFunction.frame_size`.

All scalar loads/stores (8/16/32/64-bit signed, unsigned, and floating) and
memory intrinsics (`memcpy`, `memset`, `memcmp`) are bounds-checked against
`mem_size` and return `AIR_INTERPRET_MEMORY_BOUNDS` on out-of-range access.
Volatile accesses (`AIR_MEM_VOLATILE`) emit C11 acquire/release fences and
signal barriers; atomic RMW (`AIR_ATOMIC_RMW`), CAS (`AIR_ATOMIC_CAS`),
exchange (`AIR_X64_ATOMIC_EXCHANGE`), atomic load (`AIR_X64_ATOMIC_LOAD`), and
bit operations (`AIR_BITOP`) execute under sequential consistency fencing.

## Call Frames, Indirect Calls, and Host FFI

- Every call pushes an `AirVmFrame` with local SSA scratch, mutable virtual
  variable slots, argument storage, and a saved guest stack pointer.
- Direct calls use `AIR_CALL` with `is_short = 1`; indirect calls read the
  callee operand through `AirCall` (it is not part of `air_arity`). By
  default the operand is a raw index into `vm->func_table`. Once
  `air_vm_set_code_base()` has installed a synthetic code window, operands
  inside it resolve as `base + index * AIR_VM_CODE_STRIDE`, so programs that
  carry real function pointers can dispatch. Values below the window keep
  the raw-index meaning; a disabled window (`base = 0`) is byte-for-byte the
  historical behavior.
- `AIR_JMPI` and `AIR_SWITCH` support computed block dispatch and interval
  switch tables. `AIR_LADDR` yields the target block index (the VM's
  portable label address), not a host code address, and `AIR_JMPI` consumes
  that index.
- Host-FFI imports are registered via `air_vm_register_import()` using
  `AirVmHostImport` entries (name, callback, user context). Guest pointers are
  passed as `uint64_t` offsets and validated through `air_vm_read` /
  `air_vm_write`.
- Guest code reaches imports through the function table:
  `air_vm_bind_import()` binds an existing entry to a named import, and
  `air_vm_add_import_function()` appends a body-less stub (arity and return
  type included) that `AIR_CALL` can target directly or through the code
  window. Import stubs are also valid entry functions. Bound entries are
  never handed to the JIT hook.

## Data Segments and Segment Bases

`AIR_DATA_ADDR` / `AIR_SHORT_ADDR` historically returned their raw `imm`
operand. `air_vm_add_data()` now allocates guest memory, copies an
initializer, and maps a data index (the instruction's `aux`) to that base;
`air_vm_map_data()` maps an index to caller-provided memory. A mapped
address is `base + imm`, and unmapped indices keep the raw-`imm` behavior,
so existing programs are unchanged. Relocations inside a data image (for
example a global holding another global's address) remain the embedder's
responsibility before the bytes are copied.

`air_vm_set_segment_base()` supplies guest FS/GS bases for `AIR_SEG_LOAD`
and `AIR_X64_SEG_LOAD` / `AIR_X64_SEG_STORE`. With no base set those
operations report `AIR_INTERPRET_UNSUPPORTED`; the VM never reads the
host's TLS.

Profile-2 AIRBC (private guest offsets) can be loaded into the VM as well:
`air_bytecode_guest_function()` returns its IR and
`air_bytecode_guest_size()` the guest span (the original
`air_bytecode_function()` still returns NULL for profile 2), and
`airc vm-run` accepts such images when the VM is large enough.

### HCRT globals shared across threads

The HCRT AIRBC export has an opt-in shared-global projection
(`AIWN_HCRT_AIRBC_SHARED=1`, an Aiwnios runtime knob read by the Aiwnios
HCRT build, not by AIR). It rewrites absolute global accesses
(`DATA_ADDR`/`SHORT_ADDR`/`ABS_ADDR32`) into private guest offsets
`8 + symbol_index * 8 + addend`, converts ordinary frame homes to slots and
encodes the function as profile 2. Every function of one image therefore
agrees on a global's guest address, and all threads of one `AirVmShared`
see the same mutable word. The HCRT global model reaches storage through a
pointer slot at that address; the embedder (or test harness) initializes
the slots just like the runtime does. Synchronization uses the existing
guest atomics and blocking imports.

`test_bc_vm --shared-globals WRITER.airbc READER.airbc` proves the pair:
the reader observes zero first, four writer threads store one value, four
reader threads observe it, and a fresh serial VM (write then read) must
produce the same value. Per-thread VM fuel is reported. `tests/backend/
check_hcrt_ir_vm.py --bc-vm` does this with real exported Aiwnios functions.

## AIRBC versioning

All of the above are C API extensions in `air/bc_vm.h`. No AIRBC wire
format changed: 1.0 (profile 1), 1.1 (profile 2) and 1.2 (profile 3
bundle) decode and execute exactly as before, and no new opcode or header
field was introduced. Programs that want the new behavior build the VM
state through the API.

## Variadic Traversal (`AIR_SYSV_VA_START`)

`AIR_SYSV_VA_START` on a variadic function writes the standard SysV
`va_list` (`gp_offset`, `fp_offset`, `overflow_arg_area`, `reg_save_area`)
into guest memory at its operand address. The VM mirrors the x64 backend:

- `gp_offset`/`fp_offset` start after the fixed parameters' GP/SSE slots
  (`8 * va_gp` and `48 + 16 * va_sse`).
- A 176-byte register image is reserved at the bottom of the frame. GP
  arguments fill slots `[gp_offset/8, 6)` and SSE arguments fill
  `[48 + 16 * (fp_offset-48)/16, 176)`, so the frontend's existing
  `va_arg` address selection works unchanged.
- `overflow_arg_area` points at `frame_base + 16 + 8 * va_stack`: the
  caller's argument block, where stack-passed fixed and variadic arguments
  already live (see below).
- Per-argument SSE classes come from the call site's `AirCallArg.is_f64`.
  At an entry invocation the variadic tail is integer-classed, because no
  call site exists to describe it.

## Stack Arguments, Aggregate Returns and Pins

- `AirCallArg.on_stack` arguments are copied from their guest address into
  the callee's incoming block (`[frame_base+16, ...)`) exactly like the x64
  caller loop, including 16-byte alignment. `AIR_FRAME_ADDR` positive
  offsets therefore address real stack homes. The block is released when
  the callee returns.
- `AirCall.sysv_ret_abi` register returns copy only the named lanes from
  the callee's padded buffer into the caller's frame home at
  `sysv_ret_offset` (INTEGER/SSE eightbytes, `AIR_ABI_SSE128`, or the 10-byte
  `x87` payloads). A by-memory return stays the ordinary hidden-pointer
  argument. Entry invocations without a caller frame get a scratch result
  home, returned as the result word.
- `AIR_PIN_GET`/`AIR_PIN_SET` operate on a modeled 32-word physical register
  file per frame; `PIN_GET rsp` reports the guest stack pointer and `rbp`
  starts at the frame base. `AIR_PIN_ADDR` returns the guest address of the
  pin's home and refreshes it from the modeled register.
- Multi-threaded guest execution is available through
  `air_vm_shared_create` / `air_vm_create_thread` / `air_vm_spawn`; see
  [AIR_VM_THREADS.md](AIR_VM_THREADS.md).

## Aggregate Results, TLS GD and Bounded Host Constructs

- Register aggregate returns (`AirCall.sysv_ret_abi`) now also cross the
  JIT and import boundaries. For those callees the VM prepends the caller's
  padded result home (`frame_base + sysv_ret_offset`) as argument 0, the
  SysV hidden-result-pointer convention. An import fills the home and its
  return word is ignored; a JIT entry must do the same. Interpreted callees
  keep the direct lane copy in `AIR_RET`.
- `AIR_CALL.x64_tls_gd` is modeled: with a guest FS base and
  `air_vm_map_tls()` mapping the ELF TLS symbol index to an offset, the call
  produces `fs_base + offset` without invoking `__tls_get_addr`.
  Initial-exec and local-exec are plain `fs:`-relative accesses
  (`AIR_SEG_LOAD`, `AIR_X64_SEG_LOAD/STORE`); the VM does not distinguish
  them because both carry the offset from the FS base, and
  `air_vm_tls_addr()` resolves a mapped symbol for all three models.
- `AIR_WASM_AOT_YIELD` has a bounded coroutine model: a registered
  `__aiwn_yield` host import owns the park/wake decision; without one the VM
  yields the host thread once and resumes with the next-task operand.
- `AirCall.has_vargc_val` is accepted: the hidden vararg count is an
  ordinary block value (validated for range) and remains readable. AL/AH are
  not modeled, so `vargc_imm` is metadata only; `AIR_SYSV_VA_START` derives
  its offsets from the fixed parameter ABI, not from the count.
- `AIR_RAW_ASM` is bounded: compiler-owned `THREAD_FENCE` / `SIGNAL_FENCE`
  fragments become C11 fences and `ELF_LABEL` markers are no-ops. Authored
  host bytes and GNU `setjmp`/`longjmp` receivers stay
  `AIR_INTERPRET_UNSUPPORTED` - the VM never executes arbitrary host code.
- `AIR_X64_ABS_ADDR32` resolves through the same symbol-index space as
  `DATA_ADDR` (`air_vm_map_data`), applying the documented 32-bit
  relocation and I64 sign extension. An unmapped symbol is an explicit gap,
  never a host address.

## Conformance matrix

Status values: **yes** = executed with the portable semantics, **modeled** =
the VM gives a portable meaning to a native concept, **bounded** = only a
safe subset executes and the rest is rejected, **no** = rejected with
`AIR_INTERPRET_UNSUPPORTED` (and a diagnostic when one is available).

| Feature | Status | Test |
|---|---|---|
| Scalar ALU, shifts, ICMP/SELECT, ZERO/NEG/BNOT/SEXT/ZEXT | yes | `test_conformance`, `air_interpret` |
| SDIV/SMOD/UDIV/UMOD incl. divide-by-zero | yes | `test_conformance`, `air_interpret` |
| F32/F64 arithmetic, conversions, bitcasts, FCMP | yes | `test_conformance`, `air_interpret` |
| Posit32/Posit64 kernels and host imports | yes | `test_posit` |
| Virtual slots, JMP/JNZ/NEXT | yes | `test_conformance`, `test_general_program` |
| JMPI + LADDR computed block dispatch | yes | `test_jmpi` |
| SWITCH interval tables | yes | `examples/switch.air` (CLI) |
| Direct `AIR_CALL` | yes | `test_general_program` |
| Indirect call, raw function index | yes (legacy) | `test_general_program` |
| Indirect call, synthetic code address | yes (opt-in) | `test_general_program` |
| Host import as call target / entry | yes | `test_general_program` |
| Guest loads/stores all widths, memcpy/memset/memcmp | yes | `test_memory` |
| Data segments (`DATA_ADDR`/`SHORT_ADDR`) | yes (mapped; raw `imm` fallback) | `test_general_program` |
| 16-byte memory forms (V128/BIN/CMP/MASK/SHR/MOVNT) | yes | `test_v128` |
| Atomics: aligned 1/2/4/8 (SC) | yes | `test_atomics`, `test_threads` |
| Atomics: unaligned | bounded (striped locks) | documented |
| Volatile memory | yes | `test_memory`, `air_volatile_text` |
| Structured try/longjmp | yes | `test_try_longjmp`, `try.air` |
| `va_start`/vararg traversal | yes | `test_va_start`, `va.air` |
| Stack-passed call arguments | yes | `test_stack_and_sret` |
| Aggregate returns: interpreter | yes | `test_stack_and_sret` |
| Aggregate returns: JIT and import callees | yes (hidden home pointer) | `test_sret_callees` |
| x87 aggregate payloads | yes (10-byte copy) | `test_stack_and_sret` |
| TLS GD call records | modeled (`fs_base + offset`) | `test_tls_gd` |
| TLS IE/LE (`fs:`-relative) | yes | `test_tls_gd`, `test_segments` |
| FS/GS segment windows | yes | `test_segments` |
| Physical-register pins | modeled (per-frame register file) | `test_pins` |
| `RAW_ASM` compiler fence fragments | yes | `test_raw_and_abs` |
| `RAW_ASM` authored host bytes / GNU setjmp | no, with diagnostic | `test_raw_and_abs`, `raw.air` |
| `ABS_ADDR32` via mapped symbol | bounded | `test_raw_and_abs` |
| `WASM_AOT_YIELD` | bounded (import or host yield) | `test_wasm_yield` |
| `has_vargc_val` | yes as metadata (AL/AH not modeled) | `test_vargc_val` |
| Multi-threaded execution, spawn/join | yes on native hosts | `test_threads` |
| Multi-threaded execution on wasm | no (documented) | - |
| Thread-safe JIT publication | yes | `test_threads_jit` |
| Blocking futex/mutex/cond imports | yes | `test_threads` |
| Blocking-object pruning on thread exit | yes | `test_sync_prune` |
| Real HCRT function on the threaded VM | yes | `check_hcrt_ir_vm.py --bc-vm` |
| HCRT globals shared across VM threads | yes (opt-in export) | `check_hcrt_ir_vm.py --bc-vm` |
| Profile-2 AIRBC loaded into the VM | yes | `airc vm-run`, `--shared-globals` |
| Thread instruction counts (fuel) | yes | `--thread-bc` output, HCRT script |
| VM-vs-native timing ratio on an admitted body | measured | `test_bc_vm --bench-bc` |
| Aggregate `va_arg` / x87 `va_arg` | partial (frontend `va_arg` path) | - |

## Known gaps (subset that still fails)

The VM reports `AIR_INTERPRET_UNSUPPORTED` rather than guessing for the
remaining operations:

- `AIR_RAW_ASM` with authored host bytes or GNU setjmp/longjmp fragments,
  and `AIR_X64_ABS_ADDR32` for symbols the embedder has not mapped. The VM
  sets `air_vm_diagnostic()` for these rejections.
- The experimental e2k packed `AIR_V128_ARITH_MEM` form, when that build
  option is enabled.
- True multi-thread atomicity beyond the documented model: overlapping
  *unaligned* atomics share striped locks and bulk memory operations are not
  atomic. See [AIR_VM_THREADS.md](AIR_VM_THREADS.md).
- Fuel accounting stops at the JIT boundary: a native compiled entry is
  not charged per instruction, exactly like the native AIRBC path.
- Guest address `0` is a zero-filled guard region, but accesses there are
  not rejected; a faulting NULL page would change existing profile-2
  memory semantics.

## Conformance tests

`compiler/tests/test_bc_vm.c` now includes:

- `test_general_program`: a multi-function guest program with a data
  segment holding a function pointer and a string, a host import called
  directly, an indirect call through the code window, recursion, and a
  host service reading guest memory.
- `test_v128`: 16-byte AND, movemask, byte-shift and compare memory forms.
- `test_segments`: FS/GS base windows for `AIR_SEG_LOAD` and the x64
  segment forms.
- `test_frame_and_stack`: `AIR_FRAME_ADDR` locals must land inside the
  reserved frame (`[-frame_size, 0)` from its top), and
  `AIR_STACK_ALLOC`/`SAVE`/`RESTORE` must round-trip.
- `test_va_start`: `AIR_SYSV_VA_START` field values (offsets, overflow and
  register image), GP/SSE vararg reads at the call site, stack overflow of
  excess GP varargs, and the entry-invocation path.
- `test_stack_and_sret`: stack-passed argument homes, two-lane aggregate
  returns, and the `x87` aggregate payload.
- `test_pins`: `AIR_PIN_SET`/`GET` and the addressable pin home from
  `AIR_PIN_ADDR`.
- `test_thread_stress`: twelve threads share a host mutex while allocating
  and freeing guest heap blocks; the counter total, empty blocking table and
  single remaining thread are asserted.
- `--bench-bc FILE ITERS ARG` times the interpreter against a native entry
  compiled once through the VM's JIT hook and prints the ratio.
- `test_threads`: four OS threads run the same shared-memory program
  (atomic RMW counter, then a host-mutex critical section); the totals must
  equal the serial replay on the same address space.
- `test_threads_jit`: four threads race to tier up one function; exactly one
  compile is published and every thread uses the compiled entry.
- `test_sync_prune`: blocking objects referenced by a thread disappear from
  the shared table when that thread handle is freed.
- `test_sret_callees`: register aggregate returns through an import stub
  (hidden home pointer) and through a JIT-compiled callee.
- `test_tls_gd`: GD call records resolve through the mapped FS base and TLS
  offset (and report UNSUPPORTED without one), and IE/LE `fs:`-relative
  forms read the same TLS word.
- `test_vargc_val`: a dynamic vararg count is accepted as metadata with the
  same result as the plain call, and an out-of-block count is rejected.
- `test_raw_and_abs`: bounded raw-asm fragments, never-executed host bytes
  (with the diagnostic), and absolute-address resolution through mapped
  symbols.
- `test_wasm_yield`: bounded coroutine yield with and without a
  `__aiwn_yield` host import.
- A ThreadSanitizer build is documented in
  [AIR_VM_THREADS.md](AIR_VM_THREADS.md).
- `test_bc_vm --thread-bc FILE N ARGS...` replays any profile-1 AIRBC function
  on N threads and compares with the scalar interpreter and the native-JIT
  entry; `tests/backend/check_hcrt_ir_vm.py --bc-vm` uses it on real exported
  Aiwnios/HCRT functions (one interpreter-bound loop and one natively compiled
  leaf).
- `test_bc_vm --shared-globals WRITER.airbc READER.airbc` runs a pair of
  HCRT-derived profile-2 functions across four VM threads over one shared
  global and compares with a serial oracle, reporting per-thread fuel.
- `test_conformance`: for the native admission subset (pure scalar,
  forward edges, no slots/calls) every program and argument vector is run
  three ways - `AirBcVm` interpreter, `air_interpret_scalar`, and the real
  native JIT through `air_bytecode_run(..., AIR_BYTECODE_ALLOW_HOST_JIT)` -
  and the results must match, with the native path asserted to have been
  taken on x86-64 Linux. Calls, variadic traversal, pins and aggregate
  returns are outside the native AIRBC admission subset, so those cases
  use explicit expected values (computed independently in the test) while
  the three-way harness covers everything the JIT admits.

`compiler/tests/test_airc_vm_run.py` additionally runs real repository AIR
programs (`examples/gcd_u64.air`, `examples/switch.air`) through
`airc vm-run`, a variadic `air 3.1` text program that reads its first GP
vararg through `sysv_va_start`, and cross-checks `gcd_u64` against the
profile-1 wire format plus the reference scalar interpreter.

## Numeric & ALU Coverage

- Full 8/16/32/64-bit signed/unsigned integer ALU, `UMULHI`, `SDIV`/`UDIV`/
  `SMOD`/`UMOD` (division by zero returns `AIR_INTERPRET_DIV_BY_ZERO`;
  `INT64_MIN / -1` wraps cleanly to `INT64_MIN` with remainder `0`).
- Bit-counts and x86 intrinsics: `AIR_X64_CTZ`, `AIR_X64_TZCNT`,
  `AIR_X64_BSR32`, `AIR_X64_BSR64`, `AIR_X64_CRC32`, `AIR_X64_BMI`.
- IEEE-754 F32/F64 arithmetic (`FADD`, `FSUB`, `FMUL`, `FDIV`, `FNEG`, `FABS`,
  `FSQRT`, `FCMP`), conversions (`I2F`, `U2F`, `F2I`, `F2U`, `FCONVERT`), and
  bitcasts (`BITCAST_I2F`, `BITCAST_F2I`). Float-to-integer conversions
  saturate and map `NaN` to `0`.
- Exact 2022-standard Posit32/Posit64 arithmetic wired directly to
  `air/posit.h` (`air_posit32_*`, `air_posit64_*`), available both via the C
  API (`air_vm_posit32_*` / `air_vm_posit64_*`) and as pre-registered host
  imports (`__air_posit32_add`, ..., `__air_posit64_div`).

## Structured Unwinding (`setjmp` / `longjmp`)

`air_vm_setjmp()` captures frame depth, block index, instruction cursor, call
destination, guest stack pointer, and virtual variable slots in an internal VM
unwind table (`vm->jmp_bufs[]`), storing only an opaque token in guest memory.
`air_vm_longjmp()` (normalizing `val == 0` to `1`) unwinds intervening frames,
restores the saved frame and guest stack pointer, and resumes execution with
the unwind value. `AIR_WASM_TRY` and `AIR_WASM_LONGJMP` lower directly onto
this mechanism so HolyC `try`/`catch` executes natively on the VM.

## JIT / Interpreter Tiering

Each `AirVmFuncEntry` maintains:

- `exec_count`: invocation counter incremented on entry.
- `hot_threshold`: call count threshold (default `1000`).
- `compiled_entry`: cached `AirVmCompiledFn` pointer.
- `jit_handle`: opaque backend allocation freed by `jit_free`.

Execution policy (`AirVmExecMode`):

- `AIR_VM_MODE_AUTO`: interprets cold functions and invokes `jit_compile` once
  `exec_count >= hot_threshold` (if `air_vm_host_supports_jit()` is true).
- `AIR_VM_MODE_INTERPRET`: forces pure C11 interpretation everywhere.
- `AIR_VM_MODE_JIT`: requests immediate JIT compilation when supported.

Any non-OK return from `jit_compile` leaves `jit_attempted = 1` and keeps the
function transparently in the interpreter.

With multiple threads attached, hotness is tracked with atomic increments and
compilation is serialized by `AirVmShared.jit_lock`: the first thread past the
threshold compiles, stores the handle and publishes `compiled_entry` with a
release store; other threads acquire-load and reuse it. Published code stays
alive until the address space is destroyed, so threads can exit independently.
See [AIR_VM_THREADS.md](AIR_VM_THREADS.md).

## CLI Usage

`airc vm-run` accepts a profile-3 bundle, a profile-1/2 AIRBC image, or AIR
text. AIR text is detected by content, so both the `air 3.1`-headed form and
the legacy headerless `fn ...` form parse; bytecode diagnostics are kept for
binary inputs.

```sh
airc vm-run <bundle.airbc> [--entry=<fn>] [--jit|--interpret] [--mem-mb=<N>] [--fuel=<N>] [ARG ...]
```

- `--entry=<fn>`: function index (`0..63`) or registered symbol name.
- `--jit` / `--interpret`: select `AIR_VM_MODE_JIT` or `AIR_VM_MODE_INTERPRET`
  (defaults to `AIR_VM_MODE_AUTO`).
- `--mem-mb=<N>`: linear guest memory size in MiB (`1..4096`, default `16`).
  The VM reserves a 1 MiB guest stack by default, so `--mem-mb=1` is rejected
  as invalid; the smallest usable CLI size is 2 MiB.
- `--fuel=<N>`: optional instruction/terminator fuel cap (`0` = unlimited).
