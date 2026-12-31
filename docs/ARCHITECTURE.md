# Inside AIR: A Guided Tour of the Compiler Collider

> "If the universe is the answer, what is the question? In compiler engineering, the question is usually: why did my inner loop just spill six registers to the stack?"

Welcome to **AIR** (Aiwnios Intermediate Representation). If you have ever walked the four-mile underground tunnel of a superconducting proton synchrotron and thought, "Nice magnets, shame it cannot emit `s390x` machine code," you are in the right place.

AIR is a zero-dependency C11 compiler library that takes typed, flat intermediate representation from a frontend (such as Aiwnios's HolyC compiler, or any C/text caller via `<air/air.h>` and `<air/text.h>`) and accelerates it into native machine code for x86-64, AArch64, RV64GC, Elbrus E2K, and IBM Z (`s390x`), as well as WebAssembly (`wasm32`/`wasm64`) and JVM `.class` bytecode. No LLVM megabytes. No garbage-collected runtime. Just clean C11, tight arrays, and ruthless attention to what real silicon and real JIT engines actually do.

For the concise opcode vocabulary and target-gap table, see [the opcode map and target coverage](opcode-map-and-target-coverage.md). This document is the physics tour: how the beamline actually works.

## 1. The Beamline at a Glance

```text
  Frontend IR (CIR / C API / .air text)
       │
       ▼
  ┌──────────────────────────────────────────────────────────────────┐
  │ 1. Flat Value-Indexed Arena (AirFunction: v[], b[], calls[])     │
  │    Block-local SSA values + vget/vset virtual slots              │
  └───────────────────────────────┬──────────────────────────────────┘
                                  ▼
  ┌──────────────────────────────────────────────────────────────────┐
  │ 2. Legalize, Simplify & Optimize                                 │
  │    narrow-int legalize -> local_combine -> CFG/dominators ->     │
  │    block_ssa -> block_licm -> block_inline -> self-tail TCO      │
  └───────────────────────────────┬──────────────────────────────────┘
                                  ▼
  ┌──────────────────────────────────────────────────────────────────┐
  │ 3. Pre-RA Collider (src/sched.c, include/air/block_sched.h)      │
  │    • E-Graph Equality Saturation (Tier 2 / AOT)                  │
  │    • Apter-64 Columnar Bitmask DAG (N <= 64, zero heap alloc)    │
  │    • LLVM-inspired Bidirectional Pressure + Latency Scheduler    │
  │    • Gated by PGO block_counts[] & branch_prob[] (Q16)           │
  └───────────────────────────────┬──────────────────────────────────┘
                                  ▼
  ┌──────────────────────────────────────────────────────────────────┐
  │ 4. Target Detectors (Instruction Selection, RA & Emission)       │
  │   x86-64 │ AArch64 │ RV64GC │ E2K VLIW │ s390x │ Wasm64 │ JVM   │
  └──────────────────────────────────────────────────────────────────┘
```

## 2. The Particle: Flat Value-Indexed SSA (`include/air/ir.h`)

A physicist does not store protons in a doubly linked list scattered across 4 gigabytes of RAM, and neither does AIR.

An `AirFunction` is a flat, contiguous array of `AirValue` records partitioned into contiguous `AirBlock` slices (`[start, end)`). Each `AirValue` is a compact struct carrying an opcode, a semantic type (`i8`/`u8` through `i64`/`u64`, `f32`, `f64`), up to three integer operand indices, an auxiliary index, a 64-bit immediate, and a source line number.

- **Operands are array indices, not pointers**: Every operand refers to an earlier value index in the same basic block. Validation (`air_valid`) is a single linear sweep. Cache prefetchers love linear sweeps.
- **Virtual slots (`vget` / `vset`) bridge blocks**: Cross-block mutable state travels through numbered `AirVar` slots rather than forcing a full-function SSA phi-node web on cold Tier-0 compiles. When optimization budgets allow (Tier 1, Tier 2, AOT), `block_cfg.h`, `block_ssa.h`, `block_licm.h`, and `block_inline.h` compute dominators, promote slots into SSA form, hoist loop invariants, and inline hot callees.
- **Side tables keep the hot array skinny**: Calls (`calls[]`, `call_args[]`), inclusive signed-key switch tables (`switch.h`), and inline raw assembly live in side tables indexed by `aux`, so ordinary arithmetic never drags cold metadata through L1d.

## 3. The Collider: E-Graph Saturation and Apter-64 Pre-RA Scheduling (`src/sched.c`)

Ordinary instruction schedulers suffer from a tragic conservation law: they can only permute the instructions you handed them. If a frontend wrote `(((a + b) + c) + d)`, a classic list scheduler stares at a 3-cycle serial chain and shrugs.

In `AIR_SCHED_MODE_EGRAPH` (Tier 2 JIT and AOT), AIR first runs **bounded e-graph equality saturation** over each scheduling region before a single instruction is placed:

```text
  Before E-Graph (depth 3, 2 muls)        After E-Graph Extraction (depth 2, 1 mul)

     a*c       b*c                             a     b
       \       /                                \   /
        \     /                                  add
         add  ───▶  lat_mul + lat_alu              \     c
                                                    \   /
  (((a+b)+c)+d)  ───▶  depth 3                       mul  (1 fewer mul, lower pressure)

                                             (a+b)   (c+d)
                                                \     /
                                                 add      ───▶  depth 2 (ILP unlocked!)
```

The e-graph pass saturates each region with:
- **Hashconsed GVN/CSE** with commutative canonicalization so `a + b` and `b + a` land in the exact same equivalence class.
- **Algebraic identities and annihilators** (`x + 0 -> x`, `x * 1 -> x`, `x ^ x -> 0`, `x & 0 -> 0`).
- **Power-of-2 strength reduction** turning expensive multiplies (`lat_mul`) into single-cycle shifts (`lat_alu`).
- **Constant reassociation and cancellation** folding constants buried across associative chains.
- **Distributive factoring** (`a*c + b*c -> (a+b)*c`).
- **Associative tree-height balancing** (`(((a+b)+c)+d) -> (a+b) + (c+d)`), cutting critical-path latency and exposing instruction-level parallelism.

A target-aware cost model then extracts the lowest-latency, lowest-pressure equivalent DAG in place without growing `f->v[]`.

### Apter-64 Columnar Bitmask Storage

The scheduler entry point and shared policy remain in `src/sched.c`. Its two private window engines are [Apter-64](../src/sched/window_apter64.inc) and [CSR](../src/sched/window_csr.inc); both are compiled into the same translation unit.

Once the DAG is extracted, AIR builds its dependency graph covering SSA RAW edges, `AirVar` RAW/WAR/WAW hazards, frame-disambiguated memory aliasing, and call/atomic/trap barriers.

For regions up to 64 instructions (which covers the overwhelming majority of real basic blocks), AIR uses **Apter-64 columnar bitmask storage**: three fixed arrays `uint64_t preds[64]`, `succs[64]`, and `operands[64]` on the stack. Each operand mask records the unique SSA inputs before memory and ordering edges are added. Candidate scoring and register pressure updates reuse these masks. Adding an edge uses bitwise OR to deduplicate it. Checking whether a node is ready is a single bitmask compare. Empirical microbenchmarking shows this Apter-64 representation is **1.08x to 1.79x faster** than heap-allocated CSR edge lists. Regions with `64 < N <= 256` fall back seamlessly to CSR.

### LLVM-Inspired Pressure and Latency Heuristics

With the DAG in hand, AIR runs a target-parameterized scheduler (`AirSchedTarget` defines `gpr_limit`, `fpr_limit`, `issue_width`, `alu_units`, `fp_units`, `mem_units`, and per-op latencies `lat_alu`..`lat_fdiv`, plus `prefer_latency` for in-order/VLIW machines like RV64 and E2K).

The bidirectional (`Top` + `Bot` frontier) scheduler ranks ready candidates using the priority cascade inspired by LLVM's `GenericScheduler::tryCandidate`:

```text
  RegExcess ──▶ RegCritical ──▶ LatencyStall ──▶ RegMax ──▶
  IssueResource ──▶ CriticalPath (Height / Depth / Slack) ──▶ OriginalOrder
```

In plain English: first prevent register spills (spilling to memory is the thermal runaway of a JIT), then avoid pipeline stalls, then respect execution-unit bandwidth, then drain the critical path, and finally preserve original program order for determinism. Functions containing inline assembly or pinned physical registers hit a strict `air_can_schedule(f)` interlock and bypass reordering completely.

## 4. Beam Optics: Profile-Guided Optimization (`block_counts` and `branch_prob`)

Optimizing cold error-handling blocks with the same energy as an inner rasterizer loop is like firing the Tevatron at a parking lot. Every `AirFunction` carries two optional PGO arrays populated by Tier-2 runtime counters or AOT heuristics:

- `block_counts[k]`: observed or synthesized execution weight of basic block `k`.
- `branch_prob[k]`: Q16 fixed-point taken probability (`0..65535`) of block `k`'s conditional exit.

Four passes read these numbers directly:
1. **Pre-RA Scheduler (`src/sched.c`)**: skips cold blocks (`blocks_pgo_skipped`) and concentrates e-graph + bidirectional scheduling budget on hot blocks (`blocks_hot`).
2. **Inliner (`include/air/block_inline.h`)**: scales callee size budgets up at hot call sites and refuses to inline into cold (`block_counts[k] == 0`) blocks.
3. **Frame Promotion (`include/air/x64_frame_promotion.h`)**: weights loop and block frequencies when deciding which stack frame slots earn permanent register homes.
4. **Register Allocation (`include/air/risc64_layout.h`)**: prioritizes hot blocks when assigning scarce callee-saved registers across calls.

## 5. Conservation of Stack Frames: Tail-Call Optimization (TCO)

Recursion is mathematically elegant until it blows a 64 KiB task stack. AIR treats tail-call elimination at two levels:

- **Universal IR self-tail-recursion**: When a function's tail return calls itself cleanly, rewriting the recursive call into argument reassignment plus a backedge jump to the entry header turns stack-hungry recursion into a flat register loop across every backend (native, Wasm64, and JVM alike).
- **E2K hardware jump-only TCO (`AIR_E2K_OPT_TCO` in `src/e2k.c`)**: On Elbrus VLIW, eligible tail calls restore the register window and branch directly via `ct %ctpr1` without pushing a new hardware procedure-stack frame.

## 6. The VLIW Spectrometer: Elbrus E2K (`src/e2k*.c`)

If x86-64 is an out-of-order engine that forgives messy instruction streams in silicon, Elbrus E2K is a pure, exposed-pipeline **VLIW** machine where the compiler *is* the instruction scheduler. AIR's E2K backend (`e2k.c`, `e2k_sched.c`, `e2k_alloc.c`, `e2k_unroll.h`) embraces the architecture instead of fighting it:

- **Multi-pass resource-aware packet scheduling (`REGION=512`)**: Packs up to six ALU/FP/memory operations plus control-transfer preparations into wide VLIW bundles, respecting exact E8C2 v5 channel constraints and latencies.
- **Safe `,sm` speculative loads and predicated if-conversion**: Hoists side-effect-free loads across branches using hardware speculative-mode tagging (`,sm`) and flattens short diamonds via predicate rotation and `PLS0 landp` fusion.
- **v5 `%lsr1` hardware loops and FP unrolling**: Counted loops lower into zero-overhead hardware loop counters (`%lsr1`) with hyperblock scheduling, cycle-lead `DISP+CT` branch preparation, smart `SS.ipd` instruction-prefetch control, `Packet-0` prologue fusion, and 256-byte L1I loop alignment.
- **Register-window allocation**: Exploits E2K's rotating/windowed register file (`%r*`, `%b*`) plus the callee-saved `%g18..%g31` spill tier and coalesces dying `AIR_COPY`/`BITCAST` operands directly in the RR allocator.

## 7. The Six Other Target Detectors

| Target | Source | Signature Engineering Highlights |
|---|---|---|
| **x86-64** (SysV & Win64) | `x64_layout.h`, `x64_frame_promotion.h` | ABI-specific register pools, fused SIB addressing and mask tests, stable register homes across calls, SSE2 (and gated AVX2) 128-bit frame-loop vectorization. The shared driver is [src/x64.inc](../src/x64.inc); its [private implementation files](../src/arch/x86_64/driver/) handle allocated code generation, cross-block trials, speculative scheduling, and the optimization pipeline. The [layout facade](../include/air/x64_layout.h) keeps shared state and include order; [private layout modules](../include/air/x64_layout/) separate homes, address planning, allocation, value transport, frame emission, operand selection and machine emission. SysV and Win64 each instantiate the same driver in one translation unit. |
| **AArch64** | `risc64_layout.h`, `src/risc.c` | Single-use scaled register offsets (`LSL`, `UXTW`, `SXTW`), `TST`/`TBZ`/`TBNZ` fused mask branches, `TBZ` bitset-switch membership, NEON fixed-size bit ops, link-register leaf lowering. |
| **RV64GC** (`LP64D`) | `risc64_layout.h`, `src/risc.c` | Call-aware SSA allocator (`t0`/`t1`, `s10`/`s11`, borrowing unused `a6`/`a7` for pre-call live ranges), `AMO`/`LR-SC` atomics, large-TLS addressing, latency-preferring scheduler profile. |
| **IBM Z (`s390x`)** | `s390x_layout.h`, `src/s390x.c` | Big-endian z10+ ELF ABI (`r2..r6` args, 160-byte save area, `a0:a1` TLS), 6-byte `larl`/`brcl`/`brasl` PC-relative relocations with `lay` odd-byte fixups, `iihf`/`iilf` 64-bit immediates, `csy` big-endian lane-shifted subword atomics. |
| **WebAssembly (`wasm32`/`wasm64`)** | `src/wasm.c`, `wasm_loop_fill.inc` | V8 Liftoff/Turboshaft-guided codegen: native `AIR_SWITCH` inside `structured_loops()` (no outer `br_table` flattening), sound `< 1024`/frame `memarg.offset` folding on `memory64`, direct AOT `call`, fused `i32` cmp+branch, native `exnref` `try_table`, SIMD128 & shared-memory atomics. |
| **JVM** (`.class`) | `src/jvm.c`, `include/air/jvm.h` | Direct `.class` bytecode emission with zero `javac` dependency. Safe scalar mode rejects raw pointers; opt-in `jvm-unsafe` lowers off-heap loads/stores, fixed-size memory intrinsics, `StaticData`, and `TaskContext` segment scopes. |

## 8. The Radiation Interlock: Exhaustive Real-Code Verification

In high-energy physics, you never trust a magnet quench detector that was only tested on a whiteboard. You test the real hardware against every boundary condition until the interlock trips on purpose.

AIR follows the exact same rule. Alongside unit tests (`ctest`) and cross-target QEMU suites (`qemu-aarch64`, `qemu-riscv64`, `qemu-s390x`), Aiwnios's formal verification harness (`tests/mc/mc_air_real.c` and `specs/AirInvariants.tla`) directly `#include`s the **real production `vendor/air/src/wasm.c`** under `clang -Wall -Wextra -Werror -fsanitize=address,undefined` and exhaustively checks:

- **2.62 million CFGs** (`N = 1..5` blocks, including empty forwarding blocks exercising `air_switch_case_body()`): verifies zero crossing loop intervals, zero side entries, exact `branch_depth()`, and constructive WebAssembly `block`/`loop` label-stack equivalence.
- **33.66 million `(base, imm)` `memory64` pairs**: exhaustively proves that every displacement folded by `wasm_match_mem_offset()` is 64-bit wrap-free (and confirms the exact counterexample at `imm = 1025, base = UINT64_MAX` that justifies the `< 1024` guard-page bound).
- **6,400 exhaustive `AIR_BOUNDS_CHECK` shadow states**: verifies zero missed out-of-bounds accesses and zero false positives across all alignments, widths, and cross-granule straddles.

If a future optimization tries to bend the laws of arithmetic or control flow, the interlock catches it before a single beam hits the target.
