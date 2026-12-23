# AIR architecture and target coverage

AIR is a standalone C11 compiler library. Aiwnios lowers HolyC CIR into
AIR, then uses AIR's optimizer and emitters directly. Another frontend can
build the same records with [the C API](../include/air/air.h) or parse
text with [the text API](../include/air/text.h). The text is an input
format, not a separate optimizer or a separate set of instructions.

## IR and compilation

- A function is a flat array of `AirValue` instructions, split into
  contiguous basic blocks. Each value carries an opcode, type, up to three
  operand indices, an auxiliary field, an immediate and a source line.
  Operands refer to preceding values in the same block.
- `vget` and `vset` carry mutable virtual slots across blocks. A slot is not
  a physical register or necessarily a memory access. Calls, switch ranges,
  and raw assembly have side tables. Switch intervals are inclusive and
  signed-key ordered; holes go to the default target.
- The compile path validates IR, legalizes narrow integer arithmetic and
  applies cheap combines, constant folding, branch simplification and
  threading, virtual-slot forwarding, and liveness. Emitters then select
  instructions, assign registers or Wasm locals, lay out the function and
  emit fixups. Signed and unsigned integer widths are 8, 16, 32 and 64;
  floating widths are 32 and 64. Width describes semantics, not the size
  of the physical register. There is no general i128, f80, f128 or vector
  SSA type.
- Optional analyses in `block_cfg.h`, `block_ssa.h`, `block_licm.h` and
  `block_inline.h` provide CFG/dominators, cross-block slot analysis,
  bounded LICM, and small-call inlining. Aiwnios decides which to run
  during bootstrap, AOT or JIT. The shared representation is still
  block-local SSA, not a whole-function SSA IR with general phi nodes.
  The C compile API can also widen a bounded frame-local bitwise loop
  with AOT and CFG analysis enabled on x64 and AArch64.
- The standalone API can mutate the supplied records; use
  `air_compile_copy` if they must survive unchanged. Some legalizations
  use temporary arrays. Aiwnios does not serialize its CIR-to-AIR
  handoff. AIR does not allocate executable memory; a native embedder
  resolves relocations, sets memory protections and publishes entry
  points. Wasm output carries a module header and requires a Wasm engine.

## Opcode map

The source of truth is [opcodes.def](../include/air/opcodes.def) and
[exitcodes.def](../include/air/exitcodes.def). Run `airc opcodes` to see the
vocabulary in the installed build. A listed opcode is not a promise that
every target accepts it in every mode.

| Family | Opcodes |
| --- | --- |
| Values and slots | `nop arg imm copy vget vset` |
| Addresses and native bindings | `frame_addr pin_get pin_set pin_addr data_addr short_addr laddr` |
| Integer/bitwise | `zero neg bnot sext zext add sub mul umulhi sdiv udiv smod umod and or xor shl shr sar icmp select` |
| Floating point and casts | `fadd fsub fmul fdiv fneg fabs fsqrt fcmp i2f u2f f2i f2u bitcast_i2f bitcast_f2i fconvert` |
| Memory and atomics | `load store seg_load bounds_check atomic_rmw atomic_cas bitop` |
| Fixed-size memory intrinsics | `memcpy_small memset_small memcmp_small v128_bin_mem v128_lane_mem` |
| Calls and raw code | `call raw_asm` |
| Wasm host integration | `wasm_try wasm_longjmp wasm_aot_yield` |

Terminators: `next ret jmp jnz jmpi trap switch`.

A few semantics frontend authors should not infer from names:
`memcmp_small` compares for equality (0 equal, 1 different), not
lexicographic order. `atomic_cas` is strong and sequentially consistent,
returns the old value, and requires natural alignment. `v128_bin_mem` does
two complete 16-byte reads before a bitwise AND/OR/XOR and one write; it
returns the destination address. `v128_lane_mem` is the lane-wise
add/sub/min/max form used by the opt-in loop vectorizer. These are IR operations, not automatic
rewrites of arbitrary calls with matching names.

## What targets lower

| Target | Current coverage and constraints |
| --- | --- |
| x86-64 SysV / Win64 | Native ABI-specific allocation and calls. Fused addressing and mask tests; reuse of stable register homes across calls; SSE2 fixed-size vector bit operations; AVX2 is optional and must be promised by the target. Native relocations and raw bytes require host handling; some call forms are ABI-specific. |
| AArch64 | Native scalar/FP lowering, NEON fixed-size bit operations, immediate/address folding and TST/TBZ/TBNZ for mask branches. Single-use full-width address sums can feed scalar integer loads/stores directly. Natural-width scales and explicit 32-bit extensions select LSL, UXTW or SXTW register offsets. Can use link-register leaf lowering when eligible. |
| RV64GC | LP64D scalar/FP lowering and AMO/LR-SC paths. The default integer SSA allocator uses t0/t1 and s10/s11; it can also borrow unused a6/a7 for intervals ending before a call. It reuses already-saved s10/s11 across calls. A two-register build remains available. The 128-bit memory bit-op has a scalar fallback, not RVV. |
| s390x (Linux-on-Z) | 64-bit big-endian ELF ABI scalar/FP lowering; sub-word values are handled with transparent width windows. Uses the shared list scheduler. No vector facility (z/Arch VX) lowering yet. |
| E2K (Elbrus, experimental) | Jump-only guest ABI (not the native LCC ABI). Wide-instruction packing with a multi-pass VLIW scheduler, cluster-balanced operand placement, SSA, unrolling and packed bundles (all enabled by default, see `include/air/e2k.h`), if-conversion, and FP register allocation. |
| Wasm32 / Wasm64 | Scalar ops, floats, typed integer lowering, direct control flow for supported nested and disjoint loops, bulk memory, SIMD128 bit ops and shared-memory atomics. Linear-memory address widths differ; the scalar i64 ABI does not. Standalone modules do not support native pins, native raw assembly, indirect native jumps, or host call tables. |
| JVM classfile (experimental) | Emits a public static method with scalar arguments, virtual slots and control flow. Uses JVM locals and the operand stack, not native register allocation. No raw addresses by default; opt-in `jvm-unsafe` supports plain off-heap loads/stores via a Java helper. No indirect native calls or relocations. |
| Aiwnios Wasm64 auxiliary | Host-integrated modules with shared memory, table/import contracts, specialized frame/call lowering, and Wasm runtime operations. Distinct from standalone Wasm64. Standalone Wasm32 support does not imply a Wasm32 Aiwnios port. |

Unsupported live operations fail compilation. Use
`air_compile_detailed` for the diagnostic, or `airc emit-reloc` when the
target needs fixups. A listed optimization is not guaranteed to fire:
types, target features, aliasing, liveness and ABI may prevent it.

## Optimization gaps worth measuring

These are gaps in general coverage, not claims that no special case is
implemented. Compare identical inputs, and track compile CPU time
separately from generated-code runtime.

| Layer | What to try next | How to tell it worked |
| --- | --- | --- |
| Shared AIR | Extend loop-carried slot promotion beyond the shapes we already recognize. Forward frame loads across calls only when the slot cannot escape and the call effect is known. Add a cheap pressure check before extending live ranges. Keep broader LICM and alias work bootstrap/AOT-only until it earns its cost. | Fewer dynamic loads and spills in hot loops, unchanged results, bounded JIT compile cost. |
| x86-64 | Improve spill/reload placement across calls and backedges; rematerialize cheap values where profitable. Extend the current 128-bit frame-loop pass to profitable AVX2 kernels with an explicit feature gate and scalar tails. | Stack traffic, prologue/save overhead on both ABIs, and runtime on full replays. Check that AVX2 really improves on SSE2 for the same workload. |
| AArch64 | Measure indexed floating-point accesses and pair adjacent private-frame accesses only when layout and intervening effects allow it. Extend NEON beyond the existing bitwise frame-loop pattern. Measure call-heavy AOT separately: ordinary small calls such as the AOT benchmark helper can still execute an indirect call. Indexed memory selection does not resolve callee identity. | Count address setup, spills, and residual calls in generated code; use native hardware for cycle/performance claims rather than QEMU host timings. |
| RV64GC | Measure remaining spill placement opportunities after call-aware SSA allocation. Consider RVV only as an explicit target feature with scalar fallback. | Measure spill/reload traffic, callee saves, and code size separately; confirm changes on real hardware after QEMU correctness checks. |
| s390x (Linux-on-Z) | 64-bit big-endian ELF ABI scalar/FP lowering; sub-word values are handled with transparent width windows. Uses the shared list scheduler. No vector facility (z/Arch VX) lowering yet. |
| E2K (Elbrus, experimental) | Jump-only guest ABI (not the native LCC ABI). Wide-instruction packing with a multi-pass VLIW scheduler, cluster-balanced operand placement, SSA, unrolling and packed bundles (all enabled by default, see `include/air/e2k.h`), if-conversion, and FP register allocation. |
| Wasm32 / Wasm64 | Broaden structured control flow beyond supported contiguous natural loops. Keep dispatcher fallback for side entries and other rejected control-flow shapes. Reduce redundant local traffic without duplicating side effects or traps. Expand SIMD128 pattern coverage, and measure Binaryen separately from AIR. | Count dispatcher trips, locals and module bytes; separate engine compile/instantiate time from cold HolyC JIT and warm execution. Verify shared-memory and host ABI behavior. |

Benchmark both the optimizer and the workload: record input and output
hashes, report which backend actually compiled the code, and separate
bootstrap, JIT/AOT compilation, and warm execution. For cross-target
runs, record the emulator/engine and do not compare emulated wall times
against native times as if they were hardware throughput.
