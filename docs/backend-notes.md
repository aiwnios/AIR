# AIR backend notes

See [architecture and target coverage](opcode-map-and-target-coverage.md) for the pipeline and opcode map.

## Atomic compare-exchange

`old = atomic_cas(addr, expected, replacement)` is a strong, sequentially
consistent compare-exchange. It returns the old value whether it stores or
not. `aux` is the width in bytes (1, 2, 4 or 8); inputs are truncated to
that width and the result is zero-extended to `u64`. A frontend can compare
`old` against the truncated expected value to produce a success flag.
The address must be naturally aligned. Standalone Wasm modules using this
opcode export shared memory and require Wasm threads support.

## Measuring backend compile time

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

## Loop SIMD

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

### Counted-loop vectorization (opt-in)

`AirFunction.loop_vectorize` (C23: `--air-loop-vectorize`) enables a second,
AOT-only pass in `block_vectorize_counted.h`. It generalizes the frame-span
widening above to counted loops over contiguous memory whose addresses are
`base + i*width` with a unit-stride induction variable:

* map: `a[i] = b[i] OP c[i]`, `a[i] = b[i] OP k`, or `a[i] = b[i]`;
* fill: `a[i] = k`;
* reduce: `acc = acc OP a[i]` for xor, 64-bit sum, and min/max;
* mask: `acc |= / &= (a[i] EQ/NE k)` any/all, and early-exit search for the
  first matching element (the index is handed back to the scalar header).

The loop must be natural with one preheader, `i` initialized to zero and
incremented by one, and a loop-invariant limit. Both the canonical while shape
(body jumps to header) and the rotated C23 shape (header, body, separate latch
that increments `i` and jumps back) are recognized, including the `sext`/
`zext`/`copy` wrappers the C frontend puts around the induction variable,
limit and stored values. Every write range is checked
against every read range: statically disjoint frame spans are accepted
directly, exact element-wise in-place is safe, and otherwise a one-time
runtime overlap guard branches back to the untouched scalar header. The same
guard rejects a negative or overflowing trip count and counts too small to
amortize the vector prologue. Complete 16-byte chunks run four at a time in
the vector body; the original scalar loop remains as the peeled remainder, so
exact multiples and partial tails share one shape. Unaligned accesses are
native to the vector op, so no alignment prologue is needed.

Bitwise shapes use `AIR_V128_BIN_MEM` and stay target independent (x64 SSE2,
AArch64 NEON). Lane add/sub and min/max use `AIR_V128_LANE_MEM`, lowered to
SSE2 on x86-64.

Mask shapes use `AIR_X64_V128_CMP` (`pcmpeqb/pcmpeqw/pcmpeqd`) followed by
`AIR_X64_V128_MOVEMASK` (`pmovmskb`); the early-exit search uses `tzcnt` on the
mask to hand the exact first index to the unchanged scalar loop. Wasm V128 is
part of the backend contract, so `air_cv_target_features()` reports
`AIR_CPU_SIMD128` for Wasm targets without probing the host.

Chunk width is selected from `air_cpu_features()` (`air/cpu.h`, cached once):
x86-64 probes CPUID leaf 1 for SSE2/OSXSAVE/AVX and leaf 7 for AVX2/BMI/
AVX-512, and only advertises AVX-family bits when XGETBV XCR0 has enabled the
YMM (or ZMM/opmask) state. AArch64 reads `AT_HWCAP` for ASIMD/SVE. The
16-byte SSE2 path is the always-safe fallback; with OS-enabled AVX2 the pass
emits `AIR_V256_LANE_MEM` (32-byte VEX-encoded chunks) instead. Tests
simulate the mask through `air_cpu_features_override()` rather than requiring
AVX2 hardware. Sum reductions are vectorized only at 64-bit width because
narrower lanes would overflow differently from the 64-bit scalar sum; min/max
are bounded to the SSE2-native unsigned-byte and signed-word forms for now.
The wider (AVX2) min/max forms remain future work.

`airc --air-loop-vectorize` is off by default for one-shot compiles. The
tiering layer enables the pass on Tier-1/Tier-2 IR unless
`AirTierConfig.vectorize_loops` is negative (`air_tier_config_set_vectorize_*`),
and hosts may set `AirFunction.loop_vectorize` for AOT themselves.

## WebAssembly profiles

`airc emit wasm64 examples/sum.air /tmp/sum.wasm` emits a complete module.
Load it in a memory64-capable engine and call export `run` (integer parameters
and results use Wasm i64, hence BigInt in JavaScript). It exports one
memory64 page as `memory`; addresses are i64 and out-of-bounds accesses trap.
The module can use scalar integer and float operations, typed integer
legalization, virtual slots and direct control flow for supported branch and loop shapes.
Unsupported control-flow shapes use a `br_table` dispatcher.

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

## Shared integer strength reduction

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

## Bounded CFG and dominator tree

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

## Frame load forwarding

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
