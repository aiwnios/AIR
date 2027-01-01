# Scheduler cost catalog

The normal scheduling target carries only a one-byte cost-model ID, not
an opcode-table pointer and a separate mode-table pointer. Built-in IDs
are stable within this native source ABI:

| ID | Model |
| --: | --- |
| 0 | NONE, scalar-class fallback |
| 1 | X64, common to SysV and Win64 |
| 2 | AArch64 |
| 3 | RV64 |
| 4 | s390x |
| 5 | E2K |

The register/issue budgets and scalar fallback latencies stay in
AirSchedTarget, which is 56 bytes on the LP64 host (formerly 72). The
static catalog holds one contiguous AirSchedCostModel per ID with
opcode rows and semantic-mode rows. Each row remains the same four-byte
latency, reciprocal throughput, uop count, unit tuple. The scheduler
resolves the model once at entry and selects one row per window node;
there is no table allocation or per-operation target dispatch. A zero
mode-row latency falls back to the opcode row; a zero opcode-row latency
falls back to the existing scalar classes.

air_sched_cost_model(id) returns the borrowed static descriptor (NULL
for an invalid ID). air_sched_value_cost and air_sched_op_unit now
accept this descriptor, not a pointer to the target. Normal callers
using air_sched_target_default and air_schedule* need no source
changes, but must rebuild together with AIR because the target layout
changed. The known Aiwnios public f85ccdb caller constructs a default
target and adjusts only its register limits; its source is unchanged.

A caller with its own costs uses the explicit borrowed custom-model
entry point. For example:

    AirSchedTarget t = air_sched_target_default(AIR_TARGET_X64_SYSV);
    AirSchedCostModel custom = *air_sched_cost_model(t.cost_model);
    custom.op[AIR_ADD] = (AirSchedOpCost){2, 4, 1, 0};
    int ok = air_schedule_with_custom_costs(f, alloc, &t, mode, stats,
                                            loop_hint, residency, &custom);

The descriptor overrides the built-in ID for that call only. A
zero-initialized descriptor with selected rows supplies a family-wide
custom model with scalar fallback, as the former optional custom
pointer did. The explicit x64_fold_pairs flag controls the existing
x86-64 addressing-fold preservation policy; a zero-initialized custom
model does not infer a target from pointer identity. Null custom
descriptors, invalid IDs and out-of-range execution classes are
rejected at the scheduling entry point. No compatibility aliases or
registration table for private pointers are kept.

The x64 cost rows in src/arch/x86_64/sched_model.inc are derived from Agner
Fog's Instruction tables (2025-09-20), AMD Zen 4 section, the core AIRcc is
tuned on. Each architecture contributes one designated element of the
static model catalog.

## Row layout

`AirSchedOpCost` (`include/air/block_sched.h`) has four bytes:

- `lat` - dependency latency in cycles,
- `rtq` - reciprocal throughput in quarter cycles (4 = one instruction per
  cycle, 2 = two per cycle),
- `uops` - macro-ops issued,
- `unit` - execution class: 0 integer ALU, 1 floating point/SIMD, 2 memory.

Both Apter-64 and CSR consume latency and execution class; Apter-64 also
uses the uop count. Reciprocal throughput remains recorded in the catalog;
the three-unit issue model does not represent per-port restrictions.

## Source mapping

| AIR opcodes | x64 form AIR emits | Agner row(s) | lat | rtq |
| --- | --- | --- | ---: | ---: |
| `ARG`, `IMM`, `COPY`, `PIN_*`, `*_ADDR`, `X64_ABS_ADDR32` | `MOV r,r` / `MOV r,i` / `LEA` | MOV, LEA | 1 | 1 |
| `ADD`, `SUB`, `AND`, `OR`, `XOR`, `NEG`, `BNOT`, `SEXT`, `ZEXT` | ALU `r,r` / `r,i` | ADD, SUB, AND/OR/XOR | 1 | 1 |
| `ZERO`, `ICMP` | `TEST`/`CMP` + `SETcc` | CMP, SETcc | 2 | 2 |
| `SELECT` | `CMOVcc` | CMOVcc | 1 | 2 |
| `SHL`, `SHR`, `SAR` | `SHL`/`SHR`/`SAR r,i/CL` | SHL, SHR, SAR | 1 | 2 |
| `MUL` | `IMUL r64` | IMUL r64 | 3 | 4 |
| `UMULHI` | `MUL r64` | MUL r64 | 3 | 4 |
| `SDIV`, `UDIV`, `SMOD`, `UMOD` | `IDIV`/`DIV r64` | DIV/IDIV r64 | 18 | 32 |
| `LOAD`, `SEG_LOAD`, `X64_SEG_LOAD`, `X64_ATOMIC_LOAD`, `VGET` | `MOV r,[m]` | MOV r,m | 4 | 2 |
| `STORE`, `X64_SEG_STORE`, `VSET` | `MOV [m],r` | MOV m,r | 1 | 2 |
| `ATOMIC_RMW` | `LOCK XADD m,r` | XADD m,r | 8 | 32 |
| `ATOMIC_CAS` | `LOCK CMPXCHG m,r` | CMPXCHG m,r | 10 | 36 |
| `X64_ATOMIC_EXCHANGE` | `XCHG m,r` | XCHG m,r | 8 | 32 |
| `BITOP` | `BT`/`BTS`/`BTR m,r` | BT m,r | 7 | 3 |
| `BOUNDS_CHECK` | `CMP` + `Jcc` | CMP, Jcc | 1 | 2 |
| `CALL` | `CALL near` | CALL near | 10 | 8 |
| `X64_CTZ` | `BSF` + zero repair | BSF | 2 | 2 |
| `X64_BSR32`, `X64_BSR64`, `X64_TZCNT`, `X64_BMI` | `BSR`, `TZCNT`, BMI | BSR, TZCNT, ANDN | 1 | 1 |
| `X64_CRC32` | `CRC32 r,r` | CRC32 | 3 | 4 |
| `X64_PAUSE` | `PAUSE` | PAUSE | 8 | ~65 (capped) |
| `FADD`, `FSUB`, `FMUL` | `ADDSD`/`SUBSD`/`MULSD` | ADDSS/D, MULSS/D | 3 | 2 |
| `FDIV` | `DIVSD` | DIVSD | 13 | 20 |
| `FSQRT` | `SQRTSD` | SQRTSD | 21 | 32 |
| `FNEG`, `FABS` | `XORPS`/`ANDPS` | AND/OR/XORPS | 1 | 1 |
| `FCMP` | `UCOMISD` + `SETcc` | UCOMISD, SETcc | 5 | 4 |
| `I2F`, `U2F`, `F2I`, `F2U` | `CVTSI2SD` / `CVTTSD2SI` | CVTSI2SD, CVTTSD2SI | 6 | 4 |
| `FCONVERT` | `CVTSD2SS`/`CVTSS2SD` | CVTSD2SS | 3 | 2 |
| `BITCAST_I2F`, `BITCAST_F2I` | `MOVQ` across domains | MOVD/Q | 3 | 4 |
| `FMA` | `VFMADD...` | VFMADD | 4 | 2 |
| `V128_LOAD`, `V128_BIN_MEM`, `*_LANE_MEM`, `V128_FMA_ACCUM_MEM` | `MOVDQA`/`MOVUPS` load, memory op | MOVAPS/D x,m | 5 | 2 |
| `V128_STORE`, `X64_V128_MOVNTDQ` | `MOVDQA`/`MOVNTDQ` store | MOVAPS/D m,x | 4 | 4 |
| `V128_BIN_RR`, `X64_V128_CMP`, `X64_V256_CMP` | `PADD*`, `PCMPEQ*` | PADD, PCMPEQ | 1 | 1 |
| `X64_V128_MOVEMASK`, `X64_V256_MOVEMASK` | `PMOVMSKB` | PMOVMSKB | 3 | 1 |
| `X64_V128_SHR_BYTES` | `PSRLDQ` | PSRLDQ | 1 | 0.5 (2 ops) |
| `MEMCPY_SMALL`, `MEMSET_SMALL` | `rep movs`/`stos` or unrolled | MOVS, STOS | 3-5 | 3 |
| `MEMCMP_SMALL`, `MEMCHR`, `STRLEN` | scalar/`rep` string loops | CMPS, SCAS | 6-10 | 3 |
| `STACK_SAVE`, `STACK_RESTORE`, `STACK_ALLOC` | stack pointer arithmetic | ADD, SUB | 1 | 1 |
| `SYSV_VA_START` | register spill sequence | MOV m,r | 4 | 4 |

Intel Skylake rows agree with Zen 4 for the scalar ALU, load and FP-add cases;
they differ mainly on `DIV r64` (26 vs 10-18) and `SQRTSD` (18 vs 21), which is
why the table names one core.

## Measuring a model change

- Scheduler cost: `taskset -c N perf stat -e instructions:u -r 7 -- aircc -S TU.c`.
  Frontend-only output is deterministic to about 0.01%.
- Code quality: object bytes and `size` text, plus `perf stat -e instructions:u`
  of the built workload binaries (dynamic instruction count captures spill and
  branch-layout changes exactly; wall time on a shared host is too noisy for
  sub-percent effects).
- Model quality: temporary counters around `schedule_window_apter64` sum the
  modelled cycles of the source order and of the accepted order
  (`before`/`after`); compare the *relative* reduction, since each model has its
  own absolute latency scale.
