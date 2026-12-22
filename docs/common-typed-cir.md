# Common Typed, Effect-Aware Apter CIR (`air/cir.h`)

This document specifies AIR's single shared in-memory CIR representation for
both the C23 (`aircc`) and HolyC (`aiwnios`) frontends.

- Public header: `compiler/include/air/cir.h`
- Implementation: `compiler/src/cir.c`
- HolyC adapter: `compiler/include/air/cir_holyc.h`
- C23 producer/consumer integration: `compiler/c23/frontend/cir_air_shared.inc`
  and `compiler/c23/frontend/cir_air.c`
- HolyC backend integration: `compiler/holyc/backend/block_lower.inc` and `c/cir.h`

Serialized LTO artifacts (`.air.full.cir` v1/v2/v3) remain versioned wire
formats separate from this in-memory CIR.

---

## 1. Apter Chunked Slab Data Layout

The shared CIR extends Aiwnios's Apter-tree chunked arena (`c/cir.h`):

- **Immovable 256-node slabs**: `AIR_CIR_CHUNK_BITS = 8`, `AIR_CIR_CHUNK_SZ = 256`,
  `AIR_CIR_CHUNK_MASK = 255`. `c/cir.h` asserts parity with `_Static_assert`,
  while keeping its 88-byte `CIRNode` / 40-byte `CIRArray` binary prefix intact
  for HolyC's self-hosted HCRT direct handoff (`Src/KernelA.HH`).
- **Single-slab fast path**: `air_cir_node(a, i)` indexes `chunk[0]->node[u]`
  directly when `a->nchunk == 1` (covering >99% of functions with zero shift/mask
  indirection).
- **Stable 1-based node IDs & tombstones**: index `0` is `AIR_CIR_HEAD` /
  `AIR_CIR_NONE`. Deleted nodes become `AIR_CIR_OP_NOP` tombstones instead of
  being freed, so pointers and node IDs stay valid across passes.
- **Dense execution-order array**: `a->order[1..n_order-1]` lists live node IDs
  in execution order with O(N) rebuild via `air_cir_rebuild_order()`.
- **Zero-churn reuse**: `air_cir_reset()` retains allocated chunks and side-table
  capacities across functions in a translation unit.
- **Apter side tables**: variable-arity and cold metadata live in flat parallel
  arrays (`blocks[]`, `homes[]`, `calls[]`, `call_args[]`, `call_arg_types[]`,
  `switches[]`, `switch_cases[]`, `asms[]`, `hazards[]`) indexed from fixed-size
  `AirCirNode` records.

---

## 2. Explicit Value Types, Storage Types, and Storage Homes

Every `AirCirNode` carries:

1. `value_type` (`AirCirType`, 16 bytes): the semantic SSA value type produced
   (`kind` in `VOID|INT|FLOAT|PTR|BOOL|VEC|AGG`, `flags`, `abi`, `addr_space`,
   `bits`, `size`, `align`).
2. `storage_type` (`AirCirType`, 16 bytes): the explicit storage width,
   signedness, alignment, address space (`FLAT|FRAME|GLOBAL|FS|GS`), and
   qualifiers (`VOLATILE|ATOMIC|BY_MEMORY|SEG_FS|SEG_GS|RESTRICT`) for memory,
   local, param, cast, atomic, and copy operations.
3. `home_id`: 1-based index into `arena->homes[]` (`AirCirStorageHome`), naming
   a typed storage object (`LOCAL_FRAME`, `PARAM`, `VIRTUAL_VAR`, `GLOBAL`,
   `STATIC`, `TLS`) with explicit `is_private` (non-escaping), `is_readonly`,
   `is_volatile`, `is_atomic`, `frame_offset`, and `source_id`.

Separating `value_type` from `storage_type` and `home_id` lets both C23 (which
canonicalizes narrow integers in signed/unsigned 64-bit carriers) and HolyC
(which carries integer words in `AIR_I64` while keeping subword storage widths
on loads/stores) share the exact same representation without silent coercions.

---

## 3. Unified Opcode Set (`AirCirOp`)

`AirCirOp` represents the complete AIRcc C23 `CirOp` vocabulary (all 62 opcodes)
plus HolyC core operations:

| Category | Shared `AirCirOp` | C23 `CirOp` | HolyC `IC_*` |
| --- | --- | --- | --- |
| Values / addresses | `PARAM`, `CONST`, `FCONST`, `LOCAL`, `SYMBOL`, `TLS_ADDR`, `LABEL_MARK`, `LABEL_ADDR`, `FRAME_ADDRESS`, `RETURN_ADDRESS` | 1-to-1 | `IC_I64`/`CHR`, `IC_F64`, `IC_BASE_PTR`/`LOCAL`, `IC_GLOBAL`/`STATIC`/`RELOC`/`SHORT_ADDR` |
| Virtual / pinned regs | `VGET`, `VSET`, `REG_GET`, `REG_SET` | mem2reg / `%rsp` | `IC_IREG`, `IC_FREG` |
| Memory & stack | `LOAD`, `STORE`, `COPY`, `ALLOCA`, `VLA_ALLOC`, `STACK_SAVE`, `STACK_RESTORE` | 1-to-1 | `IC_LOAD`/`DEREF`, `IC_STORE`/`EQ` |
| Casts & select | `CAST`, `TO_BOOL`, `SELECT` | `CIR_CAST` | `IC_TO_I64`/`TO_F64`/`TYPECAST`, `IC_TO_BOOL` |
| Scalar arithmetic | `ADD`, `SUB`, `MUL`, `DIV`, `MOD`, `SHL`, `SHR`, `AND`, `OR`, `XOR`, `NEG`, `BNOT`, `LNOT`, `PTRADD` | 1-to-1 | `IC_ADD`..`IC_RSH`, `IC_NEG`, `IC_BNOT`, `IC_LNOT` |
| Comparisons | `EQ`, `NE`, `LT`, `LE`, `GT`, `GE` | 1-to-1 | `IC_EQ_EQ`, `IC_NE`, `IC_LT`, `IC_LE`, `IC_GT`, `IC_GE` |
| Control flow | `CALL`, `JUMP`, `BRANCH`, `RETURN`, `UNREACHABLE`, `INDIRECT_JUMP`, `SWITCH`, `GNU_SETJMP`, `GNU_LONGJMP` | 1-to-1 | `IC_CALL`/`__IC_CALL`, `IC_GOTO`, `IC_GOTO_IF`, `IC_RET`, `IC_*_SWITCH` |
| Inline asm / hints | `ASM`, `RAW_BYTES`, `X64_PAUSE` | `CIR_ASM`, `CIR_X64_PAUSE` | `IC_RAW_BYTES`, `IC_X64_PAUSE` |
| Atomics / builtins / varargs | `ATOMIC_OP`, `BIT_INTRINSIC`, `OVERFLOW`, `VA_START`, `VA_COPY`, `VA_END`, `VA_ARG` | 1-to-1 | `ICF_LOCK_EXPR` -> `AIR_CIR_ORD_SEQ_CST` |
| Vector / x86 ISA | `VECTOR_CMP`, `VECTOR_MOVEMASK`, `VECTOR_SHR_BYTES`, `VECTOR_BITWISE`, `VECTOR_MOVNTDQ`, `X64_CRC32`, `X64_BMI` | 1-to-1 | — |
| HolyC math / bit-test / misc | `MIN`, `MAX`, `ABS`, `SQRT`, `SQR`, `POW`, `BIT_TEST*`, `SEG_BASE`, `F32_PACK/UNPACK_BITS`, `SUB_CALL/PROLOG/RET`, `BOUNDS_CHECK` | — | `IC_MIN_*`/`MAX_*`/`ABS`/`SQRT`/`SQR`/`POW`, `IC_BT`/`BTS`/`BTR`/`BTC`/`LBTS`/`LBTR`/`LBTC`, `IC_FS`/`GS`, `IC_F32_*_BITS`, `IC_SUB_*` |

---

## 4. Per-Operation Effects (`AirCirEffects`)

`air_cir_compute_effects(arena, node)` derives conservative effects from the
node's opcode, types, storage home, memory order, and side-table descriptors,
and `air_cir_refresh_node_effects()` caches summary bits directly on each node:

- **Register & flag effects (`AirCirRegEffect`)**: physical `gpr_read`,
  `gpr_write`, `gpr_clobber` (target-aware call-clobber masks: SysV, Win64/MS
  and TempleOS on x86-64; AAPCS64 and LP64D caller-saved sets from
  `air/abi_profile.h` on AArch64/RV64), `fpr_*`, status flags (`CF..OF`), and
  special roles (`SP`, `FP`, `FS`, `GS`, `OPAQUE`).
- **Memory effects (`AIR_CIR_MEM_*`) & ordering (`AirCirMemOrder`)**:
  `NONE`, `READ`, `WRITE`, `RMW`, `ALLOC`, `STACK`, `OPAQUE`; paired with
  `ORD_NONE`, `ORD_VOLATILE`, `ORD_RELAXED`, `ORD_CONSUME`, `ORD_ACQUIRE`,
  `ORD_RELEASE`, `ORD_ACQ_REL`, `ORD_SEQ_CST`, `ORD_SIGNAL_FENCE`.
- **Control effects (`AIR_CIR_CTRL_*`)**: `MAY_TRAP` (integer `DIV`/`MOD`,
  `BOUNDS_CHECK`), `BRANCH`, `JUMP`, `INDIRECT_JUMP`, `SWITCH`, `CALL`,
  `RETURN`, `RETURNS_TWICE`, `NORETURN`, `OPAQUE`.

---

## 5. Data-Hazard Metadata & Analyzer

`air_cir_analyze_hazards(arena)` walks dense execution order per block and
records explicit `AirCirHazardEdge` entries (plus summary `AIR_CIR_HAZ_HAS_RAW`,
`WAR`, `WAW` bits on nodes and an optional zero-alloc Apter-64 bitmask view
`AirCirHazardMasks64` for blocks of ≤ 64 nodes):

1. **SSA RAW**: direct value operand references (`a`, `b`, `c`, call args).
2. **Memory / Storage-Home RAW, WAR, WAW**:
   - Same `home_id`: exact alias (`AIR_CIR_ALIAS_EXACT_HOME`).
   - Distinct `home_id` where either is `is_private = 1` (or one private frame
     home vs an ordinary non-opaque pointer): disjoint (no spurious memory edge).
   - Unknown/non-private pointers: conservative may-alias (`AIR_CIR_ALIAS_MAY`).
3. **Volatile ordering**: `AIR_CIR_ORD_VOLATILE` ops serialize against all other
   volatiles and memory barriers (`AIR_CIR_DEP_VOLATILE`).
4. **Atomic ordering**:
   - `CONSUME` / `ACQUIRE`: prevents later memory/volatile/barrier ops from
     hoisting above the acquire (`AIR_CIR_DEP_ATOMIC`).
   - `RELEASE`: prevents earlier memory/volatile/barrier ops from sinking below
     the release.
   - `ACQ_REL` / `SEQ_CST` / `THREAD_FENCE` / `SIGNAL_FENCE`: bidirectional
     ordering barrier.
   - `RELAXED`: enforces RAW/WAR/WAW on aliasing locations and orders against
     fences/barriers without acting as a global fence.
5. **Register, flag, stack, and control barriers**: physical register/flag
   RAW/WAR/WAW (`REG_GET`/`REG_SET`, `ASM`, `CALL`), stack mark serialization
   (`ALLOCA`/`VLA_ALLOC`/`STACK_SAVE`/`STACK_RESTORE`), and trap/terminator
   control ordering (`AIR_CIR_DEP_CTRL`).

`air_cir_may_reorder(arena, earlier_id, later_id)` answers transitive
reorderability queries over the analyzed hazard graph.

`AirCirHazardCertificate` (`compiler/include/air/hazard_certificate.h`) is the
scheduler-facing projection of that graph: `air_cir_build_hazard_certificate()`
maps the block's CIR node ids to AIR value ids (recorded during lowering in
`compiler/c23/frontend/cir_air.c`), keeps the direct hazard edges and closes
them transitively. `AIR_SCHED_HAZARD_CERT_OFF=1` disables certificate
production for before/after measurements. AIR's pre-RA scheduler consumes it
through `AirSchedTarget.hazard_certs` in both the Apter-64 and the CSR
windows: a memory pair is only reordered when both values are mapped and the
later one has no path to the earlier one
(`air_cir_certificate_proves_independent()`), counted in
`AirSchedStats.cert_edges_skipped`.

Measured on RV64 (unit fixtures in `tests/test_air_sched.c`): a 51-value
block with one false alias releases 12 edges, the chosen order changes and the
scheduler's critical-path estimate drops from 47 to 42 cycles; a 67-value
block releases 16 edges in the CSR window with 63 -> 58 cycles. At the C level
(`AIR_SCHED_HAZARD_CERT_OFF=1` as control) the effect on code size is small and
mixed - `tests/emit_jvm_address_providers.c` loses 2 instructions / 8 text
bytes while `tests/c23/frontend/gnu_nested_direct.c` gains 2 / 8 - so the
certificate is not yet a guaranteed codegen win; runtime results are
unchanged.

---

## 6. Migrated Producer/Consumer Path & Verification

### Live C23 Migration (`compiler/c23/frontend/cir_air_shared.inc`)

Every C23 function compiled by `aircc` / `airc23-fe` now stages its blocks,
typed private local homes, and instructions into a TU-reused `AirCirArena`, and
lowers the migrated scalar slice unconditionally through `air_cir_lower_node()`
(`air_cir_policy_c23_x64()`):

- Integer/pointer arithmetic: `ADD`, `PTRADD`, `SUB`, `MUL`, `DIV`, `MOD`,
  `SHL`, `SHR`, `AND`, `OR`, `XOR`, `NEG`, `BNOT` (all widths 1..64 including
  `_Bool` and `_BitInt(<=64)`)
- Floating-point arithmetic: `ADD`, `SUB`, `MUL`, `DIV`, `NEG` on `float` and
  `double` (`AIR_FADD`..`AIR_FDIV`, `AIR_FNEG`; x87 80-bit stays legacy)
- Integer/pointer and floating-point comparisons: `EQ`, `NE`, `LT`, `LE`,
  `GT`, `GE` (`AIR_ICMP` / `AIR_FCMP`)
- Scalar memory: `LOAD` and `STORE` (1/2/4/8-byte signed/unsigned int, pointer,
  float, double, `volatile`, `_Atomic`, `__seg_fs`, `__seg_gs`)
- Aggregate byte copies: `COPY` of 1..128 bytes as `AIR_MEMCPY_SMALL`; wider
  copies stay on the legacy `memmove` path
- Scalar casts: `_Bool` truth, `float`/`double` conversions (`AIR_FCONVERT`,
  `AIR_I2F`/`U2F`, `AIR_F2I`/`F2U`) followed by narrow normalization; x87
  80-bit casts stay legacy
- Multi-way switch terminators: `CIR_SWITCH` block targets are staged into the
  shared switch table (`air_cir_switch_add`) and lowered through the
  `emit_switch` policy hook of `air_cir_lower_terminator()` (C23 only reaches
  `CIR_SWITCH` with `--optimize-switches`, enabled by `-O2`)
- Calls on x86-64: the shared call side table drives
  `AirFunction.calls[]`/`call_args[]` through the `emit_call` policy hook of
  `air_cir_lower_call()` for direct and indirect callees, fixed and variadic
  prototypes, hidden aggregate returns, and scalar int/pointer/bool/F32/F64
  arguments and results. `ms_abi`, returns-twice, by-value aggregate
  arguments, wide types, x87 returns and register-exhausted calls stay on the
  legacy path.

Existing C23 optimizations (store-to-load forwarding, virtual locals,
entry-writer promotion, 128-bit wide ints) and x86-64 `.s`/`.o` output remain
byte-identical. Set `AIR_SHARED_CIR_VERIFY=1` to run live `air_cir_validate()`
and `air_cir_analyze_hazards()` on every compiled C23 function, and
`AIR_SHARED_CIR_TRACE=1` to print per-function node/home/hazard/lowered counts.

### HolyC Bridge (`compiler/include/air/cir_holyc.h` & `block_lower.inc`)

`air/cir_holyc.h` maps HolyC `IC_*`, `RT_*`, and `ICF_LOCK_EXPR` nodes into the
exact same `AirCirArena` / `AirCirNode` contract (with `_Static_assert` checks
in `compiler/holyc/backend/block_lower.inc`), stages switch and call side
tables from the projected node payload, and `holyc_try_shared_binary()` lowers
through `air_cir_lower_node()` (`air_cir_policy_holyc_x64()`).

### Tests

- `air_shared_cir_core` (`compiler/tests/shared_cir/test_shared_cir_core.c`)
- `air_shared_cir_equivalence` (`compiler/tests/shared_cir/test_shared_cir_equivalence.c`)
- `air_c23_shared_cir_migration` (`compiler/tests/shared_cir/check_shared_cir_migration.py`)
- `air_c23_shared_cir` (C23 live JIT) and `compiler/tests/shared_cir/check.py`
  (supports C23 and HolyC; the monorepo `aiwn_holyc_shared_cir` test drives the
  HolyC side when `AIR_TEST_SHARED_CIR_TRACE` is on)

## 7. Variadic calls

### Current lowering

- **C23** (`compiler/c23/frontend/cir_air.c`): `CIR_CALL` carries
  `CIR_CALL_VARIADIC` and `nfixed`. `call()` records `AirCall.is_vararg` and
  `vararg_fixed` (ABI slots of the named prefix, including an implicit sret
  pointer). The argument values stay typed SSA values; the x86-64 AIR layout
  places them in SysV registers/stack and computes the vector-register count
  (AL) from the call arguments.
- **HolyC** (`compiler/holyc/backend/block_lower.inc`): `__IC_VARGS` pops
  `length` values, promotes F32 to F64, allocates a fresh extra-frame vector
  (`air_alloc_extra_frame(cnt * 8)`) and stores every argument into it; the
  call consumes that memory vector and the count travels in `%argc` (AH) for
  the Aiwnios SysV convention. Every vararg call therefore spills its tail to
  the stack even when the ABI registers are free.

### Typed prototype (`AirCirCallDesc`, `AirCirArena.call_arg_abi`)

- A variadic call is `nfixed` + `AIR_CIR_CALL_VARIADIC`; the descriptor now
  records the tail's register placement in `vararg_gpr`/`vararg_fpr`/
  `vararg_stack`.
- `AirCirArena.call_arg_abi[]` stores one `AirCirArgAbi` per argument
  (`GPR`, `FPR`, `STACK`, `MEMORY`), classified by `air_cir_call_add()` from the
  unified ABI profile of the arena target: AAPCS64/LP64D on RISC, or
  SysV/MS/TempleOS on x86-64. RV64 passes variadic FP arguments in integer
  registers; x86-64 keeps SSE placement and the AL count.
- `air_cir_lower_call()` hands the placement to the `emit_call` policy hook, so
  a backend can pass the typed tail directly in ABI registers and spill only
  when a class is exhausted, instead of always materializing a memory vector.
- Covered by `air_shared_cir_core` (per-target placement and stack
  exhaustion) and the C23/HolyC equivalence test (identical descriptors and
  placements from both producers).

### Remaining follow-up

The AIR x86-64 backend and the HolyC `__IC_VARGS` producer still use the
memory-vector form; switching them must preserve the `%argc` (AH) convention
and the existing HolyC inline assembly/opcode tables. The shared descriptor is
the typed contract they can consume.

### Remaining Follow-up Work

- Migrate the remaining call classes (indirect, variadic, `ms_abi`,
  hidden/aggregate returns, >6 GPR or >8 SSE arguments) and inline asm in
  `cir_air.c`; aggregate copies wider than 128 bytes still use the legacy
  `memmove` path (a call).
- `AirCirRegEffect` masks follow `AirCirArena.target` (x86-64, AArch64 or
  RV64) and the unified `air/abi_profile.h` register sets; the x64 masks are
  verified against both backend tables by
  `tests/shared_cir/test_call_clobber_abi.c`. Inline asm lowering remains.
- Stage full HolyC functions (beyond the opt-in scalar binary hook) into
  `AirCirArena` in `compiler/holyc/backend/block_lower.inc`, including HolyC
  CFG/switch/subswitch and direct-handoff frame homes.
- The certificate is currently produced for RISC targets only (x86-64 has no
  pre-RA scheduler in the C23 path) and consumed by the Apter-64 fast window
  of `src/sched.c`; the CSR window and the E2K/JIT scheduler entries do not
  consume it yet.
- Inline asm lowering and a runnable HolyC runtime harness for the monorepo
  remain blocked as described in sections 6 and 7.
