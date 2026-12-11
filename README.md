# AIR

AIR is a C11 block IR and little-endian machine-code generator. It needs no
Aiwnios checkout, parser, MIR, Cranelift, executable allocator, or loader.
It emits x86-64 SysV/Win64, AArch64, RV64GC, Wasm32 and Wasm64.

## Try it without writing C

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
ctest --test-dir build --output-on-failure

./build/airc check examples/sum.air
./build/airc emit x64-sysv examples/sum.air sum.bin
# Or: bazel run //:airc -- check examples/sum.air
```

[sum.air](examples/sum.air) is a loop with named mutable registers and
predicate branches. [AIR 3 typed assembly](docs/text-format.md) is
PTX-inspired and does not require SSA. Files start directly with `fn`.
An older `air 3` marker is optional; versions 1 and 2 are no longer accepted. See [AIR architecture and target coverage](docs/architecture.md)
for the pipeline, opcode groups, and per-target optimization gaps.
`airc` outputs raw function bytes, not an object file or executable, and
refuses to overwrite an existing output.

Use `airc opcodes` for the complete opcode vocabulary. The [runnable examples](examples/README.md)
use typed registers and labels, including calls, memory intrinsics, and
switches. Numbered records remain a compatibility format for existing
compiler-generated input. `emit-reloc` reports fixups for the host.

## Atomic compare-exchange

`old = atomic_cas(addr, expected, replacement)` is a strong, sequentially
consistent compare-exchange. It returns the old value whether it stores or
not. `aux` is the width in bytes (1, 2, 4 or 8); inputs are truncated to
that width and the result is zero-extended to `u64`. A frontend can compare
`old` against the truncated expected value to produce a success flag.
The address must be naturally aligned. Standalone Wasm modules using this
opcode export shared memory and require Wasm threads support.

## Use it from another project

To use an installed SDK, run `cmake --install build --prefix /path/to/air-sdk`,
then configure your project with `-DCMAKE_PREFIX_PATH=/path/to/air-sdk`:

```cmake
find_package(AIR 0.1.0 CONFIG REQUIRED)
target_link_libraries(my_frontend PRIVATE AIR::air)
```

You can also use `add_subdirectory(path/to/air)` and the same CMake target,
or add AIR as a Bazel module and depend on `@air//:air`. Your C or C++ frontend
only needs `<air/air.h>`. [examples/emit.c](examples/emit.c) shows how to
declare IR as C literals; [tests/consumer](tests/consumer) is a separate CMake
project that builds against the installed package.

To accept AIR text inside your own executable, include `<air/text.h>` and
call `air_text_parse(source, length, &error)`. It returns an owned program;
`air_text_function(program)` borrows the lowered `AirFunction` until
`air_text_free(program)`. Pass it directly to the compiler or inspect the
IR first. The parser takes a byte buffer, doesn't keep it, and has no file
I/O. `airc` is a thin caller of this same API.

AIR stores SSA values local to their block. Cross-block values go through
virtual slots. `air_compile` borrows arrays and optimizes them in place
without copying the input IR; `air_compile_copy` preserves your original
arrays, for example when comparing targets. This C API takes trusted compiler
input, not serialized IR or untrusted binaries.

AIR 3 has native `f32` arithmetic on x86-64 SysV, Win64, AArch64, and
RV64 with the F/D extensions and the LP64D ABI. The existing float
arithmetic opcodes take `f32` or `f64` operands of matching width;
`fconvert` changes the width explicitly. Float loads and stores use the
floating-point bit in `aux` plus a byte width (36 for `f32`). The legacy
ABI fields named `param_f64`, `ret_f64`, and `is_f64` indicate the
floating-point register class; the SSA type determines precision. A C
variadic caller must widen `f32` to `f64` before passing it. The RISC
backends use ordinary SSA register/stack slots for single-precision bits
and FP registers for arithmetic and ABI moves; RV64 re-boxes singles
when loading them into FP registers.

The freestanding cross-architecture execution test can be run with
`tests/test_risc_f32.sh path/to/airc`. It needs Clang, LLD, and
`qemu-aarch64` and `qemu-riscv64` on PATH (or set `QEMU_AARCH64` and
`QEMU_RISCV64` to the emulator binaries).

The integer types `i8/u8`, `i16/u16`, and `i32/u32` use the same
opcodes as `i64/u64`. A shared pass normalizes narrow SSA results before
the usual optimizer and register allocator; arithmetic wraps to the
result width. Signed operations such as `sdiv`, `smod`, and `sar`
sign-extend operands from their declared widths. Widening a signed value
with `copy` sign-extends it; widening an unsigned value zero-extends it.
The pass also applies the target's narrow integer ABI extension where
necessary. The lower-level emitter headers expect already legalized
integer IR; use `air_compile` to run the full pipeline.

The PTX-style AIR 3 spelling `add.u8`, `add.s32`, and `add.u64`
produces `AIR_ADD` with the corresponding type, exactly as if an embedder
filled in an `AirValue` in C. Floating spellings `add.f32` and `add.f64`
produce the existing `AIR_FADD`. The named syntax lowers to the same SSA values, virtual slots, and block
exits as explicit AIR 3 records.

Unhandled operations or target features fail compilation instead of emitting
placeholder machine code. Use `air_compile_detailed` to get the reason and,
when known, the input line. The CLI reports this diagnostic and exits
nonzero without creating a partial output file.

The library API returns self-contained machine code and never allocates
executable memory. For host relocations or lower-level control over the
passes, use the headers directly (`AIR::headers` or `@air//:headers`).
Use one layout family per translation unit. The host owns symbol resolution,
address fixups, debug metadata, memory protection and code publication.

## Where the backend lives

- `include/air/ir.h`: typed IR, independent of any frontend.
- `block_ir.h`, `block_cfg.h`, `block_ssa.h`, `block_licm.h`, `block_inline.h`:
  shared optimizer and optional passes.
- `x64_layout.h`, `risc64_layout.h`, `emitters/`: register allocation,
  ABI lowering, instruction selection, fixups, and instruction encoding.

Aiwnios uses the same headers inside its existing backend translation unit.
There is no serialization, wrapper call, or extra IR copy in that path.
Aiwnios still decides when to run the optional passes and what it can assume
about host imports or bindings.

Extracted from Aiwnios. Distribution terms are in [LICENSE](LICENSE).
Selected instruction encoders derive from MIR; see
[its license](include/air/emitters/LICENSE.mir) and the file headers.

### Measuring backend compile time

Use the same saved AIR inputs and the same Release-build toolchain for both
revisions. `tools/bench_compile.c` warms up once, then reports mean CPU time
per corpus pass for the compile API alone (including legalization, shared
optimization, allocation and emission). It excludes text parsing and disk I/O.
Pin both executables to the same CPU and alternate execution order. Compare
medians across process pairs and track code size separately.

```sh
cmake -S . -B /tmp/air-release -DCMAKE_BUILD_TYPE=Release
cmake --build /tmp/air-release
cc -O2 -Iinclude tools/bench_compile.c /tmp/air-release/libair.a -o /tmp/air-bench
taskset -c 2 /tmp/air-bench 8 x64-sysv corpus/*.air
```

### Native frame-loop SIMD

On x64 and AArch64, the C compile API/`airc` can widen one counted loop per
function when both AOT and CFG analysis are enabled (AIR 3
`flags 0 1 0 1`). It recognizes contiguous 8-, 16-, 32- or 64-bit integer
loads followed by AND, OR or XOR and a store. The three spans must be
provably inside the native local frame. The destination must be disjoint
from each source, or have exactly the same base. Partially overlapping spans
that could introduce a loop-carried dependency are left scalar.

A constant count divisible by the number of lanes needs no extra loop.
Otherwise the vector loop handles only complete 16-byte chunks and the
original loop handles the remainder. Counts must be constant or bounded by
an integer mask so the pass can prove all accesses fit. Unknown
pointers, calls, exceptions, and the normal JIT path are unchanged.
The pass uses the existing SSE2/NEON lowerings of `AIR_V128_BIN_MEM`.

### Experimental standalone wasm64

`airc emit wasm64 examples/sum.air /tmp/sum.wasm` emits a complete module.
Load it in a memory64-capable engine and call export `run` (integer parameters
and results use Wasm i64, hence BigInt in JavaScript). It exports one
memory64 page as `memory`; addresses are i64 and out-of-bounds accesses trap.
The module can use scalar integer and float operations, typed integer
legalization, virtual slots and direct control flow. Arbitrary CFGs use a
`br_table` dispatcher, not a structured control-flow optimizer.

This is not the Aiwnios Wasm runtime or its ABI. It does not link modules,
call imports, lower native frame layouts or relocations, or support raw
assembly, indirect jumps and native pinning. Unsupported live operations
fail with a compile diagnostic. Integer division uses Wasm traps. Nontrapping
float-to-integer conversions use Wasm's saturating casts. Run the tests on
a memory64-capable Node with `ctest -R wasm64`.

`wasm32` uses the same pipeline with i32 linear memory addresses; AIR integer
values and the exported scalar ABI stay i64. An address above 0xffffffff
traps rather than wrapping. Both Wasm targets lower existing small copy and
fill intrinsics to `memory.copy` and `memory.fill`.
The Wasm targets also implement unsigned high multiply with integer limbs and
`memcmp_small` with bounded loads. Like the native opcode, the latter returns
0 for equal bytes and 1 for unequal bytes, not a C `memcmp` ordering result. Standalone modules
that contain atomic operations export shared memory. Integer RMW and CAS
require naturally aligned addresses and use Wasm's atomic ordering.

`wasm64-aux` targets the Aiwnios late-link module shape instead of exporting
its own memory. It imports the shared memory64, scratch page, table64 and
reserved table index. Its start function installs `run` in the reserved slot
and reports that slot through scratch. The function and fixed-signature
indirect calls use the HolyC Wasm 16-word calling convention, including float
bit patterns. `emit-reloc` supports absolute data references through a
fixed 10-byte signed LEB128 `i64.const` relocation. Resolve these before
instantiating the module. The CLI profile only supports task-local
static frames for non-calling, non-suspending leaf functions.

For the Aiwnios JIT, `air_compile_wasm_jit` takes integer-legalized AIR
and additionally supports backward-edge polling and calls to generated
16-word table entries. The embedder must classify callees before using
this API. The runtime supplies the suspending break-check and on-demand
link imports. For framed functions, `__aiwn_frame_cell` returns the
address of the task's cursor, with the arena's lower bound eight bytes
before it. The emitter reserves and restores the frame around nested
calls. This profile does not assemble an Aiwnios AOT bundle.

### Shared integer strength reduction

Pass typed integer operations to AIR as ordinary multiply, divide, remainder,
and compare instructions. The shared lowering accepts 8-, 16-, 32-, and 64-bit
integers, reduces power-of-two multiply/divide/remainder, and replaces other
known integer divisors with reciprocal multiplication and correction. For odd
divisors, an equality or inequality test against a zero remainder can use a
modular inverse without computing the remainder. RV64 can keep a native
`rem` for small signed 64-bit divisors when the remainder itself is needed.

Zero divisors, signed `-1` division/remainder, and dynamic divisors keep
their existing target behavior. Native embedders using the emitters directly
can call `air_lower_integers_owned` from `air/integer_lowering.h` before
the non-growing optimizer. The library compile entry points do this lowering
automatically without taking ownership of caller-owned buffers.

### Bounded CFG and dominator tree

For up to 64 reachable blocks (and at most 64 blocks total), the analysis
keeps immediate dominators as a compact parent column. Inspired by
[Apter-style indexed trees](https://github.com/tlack/atree), it builds a second
column of root-path masks in reverse postorder. The deepest common dominator
is the highest bit common to all forward predecessor paths. Backedge
validation needs one bit test, and the path column reuses the DFS work buffer.
The CFG itself is still a graph; this is only its dominator tree.

RISC frame-slot promotion only needs to know whether a reachable loop might
exist. It uses a cycle-only DFS that stops at the first backedge and stays
conservative for large CFGs, raw assembly, or unknown successors. LICM
continues to use the full dominator and natural-loop analysis.

Bootstrap LICM levels 2 and 3 include loops with direct switch edges. They can
move a single integer operation if it eliminates a repeated load from an
initialized private frame slot. Bounded `memset` and `memcpy` writes kill
overlapping byte ranges; a `memcpy` source or either `memcmp` operand does not
write the frame. An escaped frame address, an untrusted call inside the loop,
or an unproven divisor still prevents speculative frame reads or division.
The default JIT does not invoke LICM.

### Frame load forwarding

The native optimizer tracks integer values in bounded frame byte ranges within
each block. A second load can reuse an identical earlier load or a full-width
store of the same type. This includes declared argument homes. Taking a frame
address is not itself a write. An overlapping store invalidates that range,
while calls, unknown writes and atomics clear the cache: a callback can use
an escaped pointer to reach even a neighboring slot.

The lookup is bounded to eight entries and sixteen IR instructions. For
functions that may loop, AIR keeps the older, more conservative policy:
reload reuse only for unexposed local frames. Extending live ranges in hot
loops can add spills. Inline assembly, pinned registers, bounds-check slow
paths, and Wasm linear memory are outside this optimization.

**Experimental edge placement:** Configure CMake with
`-DAIR_EXPERIMENTAL_EDGE_PLACEMENT=ON` (Bazel:
`--copt=-DAIR_ENABLE_EDGE_PLACEMENT=1`). The pass moves a closed, nontrapping
integer expression and its private slot assignment below a branch when only
the single-entry fallthrough needs it. Kept off by default: it removes
unnecessary instructions on a synthetic fork but has not demonstrated a whole
workload runtime win. Ordinary elimination of unread private slot writes does
not require the experiment.
