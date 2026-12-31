# x64 machine model for the AIR scheduler

`src/arch/x86_64/sched_model.inc` defines `agner_x64`, the scheduler table
with a row per AIR opcode
(one four-byte row per AirOp). It replaces the hand-written x64 latency classes
with measured values from Agner Fog's *Instruction tables* (2025-09-20), AMD
Zen 4 section, the core AIRcc is tuned on. Rows are indexed by `AirOp` and left
zero when an opcode has no useful x64 equivalent; those keep the scalar class
model in `AirSchedTarget`.

## Row layout

`AirSchedOpCost` (`include/air/block_sched.h`) has four bytes:

- `lat` - dependency latency in cycles,
- `rtq` - reciprocal throughput in quarter cycles (4 = one instruction per
  cycle, 2 = two per cycle),
- `uops` - macro-ops issued,
- `unit` - execution class: 0 integer ALU, 1 floating point/SIMD, 2 memory.

The scheduler consumes `lat` (through `op_latency()`) and `unit` (through
`op_unit()`) in both the Apter-64 and CSR window paths. `rtq` and `uops` are
recorded for a future per-port issue model; the current three-unit issue model
cannot represent per-port restrictions, and a variant that consumed them was
not measurably better.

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
