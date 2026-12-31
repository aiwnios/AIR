/* E-graph + Apter-64 pre-RA instruction scheduler for AIR.
 *
 * Why this pass is built on e-graphs + Apter-64 columnar storage:
 *   1. Fixed-expression DAG scheduling can only permute existing instructions;
 *      it cannot exploit algebraic equivalences that shorten the critical path
 *      or cut register pressure. In AIR_SCHED_MODE_EGRAPH (Tier 2 & AOT), each
 *      scheduling region first undergoes bounded e-graph equality saturation:
 *        - hashconsed GVN/CSE with constant-right commutative canonicalization,
 *        - iterative e-graph rebuilding & congruence closure to fixpoint,
 *        - algebraic identities, annihilators, and constant folding,
 *        - power-of-2 multiply strength reduction (lat_mul -> lat_alu),
 *        - constant reassociation & cancellation,
 *        - budgeted distributive factoring (a*c + b*c -> (a+b)*c),
 *        - associative tree-height balancing (((a+b)+c)+d -> (a+b)+(c+d)).
 *      A strictly monotonic Knuth-Dijkstra cost model extracts the lowest-
 *      latency / lowest-pressure acyclic DAG in-place and compacts eliminated
 *      nodes out of f->v[] without growing f->v[] or leaving AIR_NOP padding.
 *   2. Empirical microbenchmarking of AIR scheduling regions (N <= 64) shows
 *      Apter-64 columnar bitmask storage (uint64_t preds[64]/succs[64]/operands[64],
 *      L1d-resident; zero heap allocation when nvars <= 64 and per-instruction
 *      unique window operands <= 32) outperforms heap-allocated CSR edge lists
 *      with single-instruction edge deduplication and ready-set checks. Regions
 *      with N <= 64 use the Apter-64 fast path; larger regions (64 < N <= 256)
 *      fall back to heap-allocated CSR edge lists, while both share the exact
 *      same per-edge latency, functional-unit, and pressure acceptance model.
 *   3. Scheduling uses a bidirectional (Top + Bot frontier) or fast top-down
 *      list scheduler following LLVM GenericScheduler::tryCandidate priority:
 *        RegExcess -> RegCritical -> LatencyStall -> RegMax ->
 *        IssueResource -> CriticalPath(Height/Depth/Slack) -> OriginalOrder.
 *   4. Always respects air_can_schedule(f) (bypassing inline asm / register
 *      pins) and gates scheduling budget by PGO block_counts / branch_prob.
 */
#include "rules/integer_identity.h"
#include "rules/integer_rhs.h"
#include "air/block_sched.h"
#include "air/block_aa.h"
#include "air/pass_state.h"
#include "air/closed_elf_labels.h"

#include <limits.h>
#include <stdlib.h>
#include <string.h>

enum {
  SCHED_NONE = UINT32_MAX,
  SCHED_APTER_MAX = 64,
  SCHED_WINDOW_FULL = 256,
  SCHED_WINDOW_FAST = 128,
  SCHED_MEM_TRACK_MAX = 256,
  RC_NONE = 0,
  RC_GPR = 1,
  RC_FPR = 2,
  UNIT_ALU = 0,
  UNIT_FP = 1,
  UNIT_MEM = 2
};

/* Per-architecture pipeline latency/throughput tables, defined above op_latency(). */
static const AirSchedOpCost agner_x64[AIR_OP_COUNT];
static const AirSchedOpCost sched_costs_aarch64[AIR_OP_COUNT];
static const AirSchedOpCost sched_costs_rv64[AIR_OP_COUNT];
static const AirSchedOpCost sched_costs_s390x[AIR_OP_COUNT];
static const AirSchedOpCost sched_costs_e2k[AIR_OP_COUNT];

AirSchedTarget air_sched_target_default(AirTarget target) {
  AirSchedTarget t;
  air_sched_target_init(&t);
  switch (target) {
  case AIR_TARGET_X64_SYSV:
    /* AIR's x86-64 SysV linear-scan allocator keeps callee-saved GPRs for
     * cross-block AirVars and reserves 3 scratch GPRs, leaving 5 volatile GPRs
     * and 12 volatile XMMs for block-local SSA values before spilling begins. */
    t.gpr_limit = 5; t.fpr_limit = 12;
    t.issue_width = 4; t.alu_units = 3; t.fp_units = 2; t.mem_units = 2;
    t.lat_alu = 1; t.lat_mul = 3; t.lat_div = 14; t.lat_load = 4;
    t.lat_fadd = 3; t.lat_fmul = 4; t.lat_fdiv = 12;
    t.prefer_latency = 0;
    break;
  case AIR_TARGET_X64_WIN64:
    /* Win64 has only 4 volatile GPRs and 4 volatile XMMs in the local pool. */
    t.gpr_limit = 4; t.fpr_limit = 4;
    t.issue_width = 4; t.alu_units = 3; t.fp_units = 2; t.mem_units = 2;
    t.lat_alu = 1; t.lat_mul = 3; t.lat_div = 14; t.lat_load = 4;
    t.lat_fadd = 3; t.lat_fmul = 4; t.lat_fdiv = 12;
    t.prefer_latency = 0;
    break;
  case AIR_TARGET_AARCH64:
    /* AIR's RISC local allocator uses up to 10 GPRs and 8 FPRs per block. */
    t.gpr_limit = 10; t.fpr_limit = 8;
    t.issue_width = 4; t.alu_units = 3; t.fp_units = 2; t.mem_units = 2;
    t.lat_alu = 1; t.lat_mul = 3; t.lat_div = 12; t.lat_load = 4;
    t.lat_fadd = 3; t.lat_fmul = 4; t.lat_fdiv = 11;
    t.prefer_latency = 0;
    break;
  case AIR_TARGET_RV64:
    /* RV64 implementations are frequently in-order or narrow dual-issue:
     * weight latency stall hiding higher while respecting the 10 GPR / 8 FPR
     * local allocator pool. */
    t.gpr_limit = 10; t.fpr_limit = 8;
    t.issue_width = 2; t.alu_units = 2; t.fp_units = 1; t.mem_units = 1;
    t.lat_alu = 1; t.lat_mul = 4; t.lat_div = 18; t.lat_load = 4;
    t.lat_fadd = 4; t.lat_fmul = 5; t.lat_fdiv = 14;
    t.prefer_latency = 1;
    break;
  case AIR_TARGET_E2K:
    /* E2K is a 6-wide VLIW architecture with large rotating register files;
     * pre-RA e-graph + scheduling exposes ILP and breaks long dependency chains
     * ahead of the post-RA VLIW bundler (e2k_sched.c). */
    t.gpr_limit = 32; t.fpr_limit = 32;
    t.issue_width = 6; t.alu_units = 4; t.fp_units = 2; t.mem_units = 2;
    t.lat_alu = 1; t.lat_mul = 4; t.lat_div = 16; t.lat_load = 5;
    t.lat_fadd = 4; t.lat_fmul = 5; t.lat_fdiv = 14;
    t.prefer_latency = 1;
    break;
  case AIR_TARGET_S390X:
    /* AIR's s390x local allocator pool has 9 GPRs (r7-r10 + call-local r6,r4,r5,r3,r2)
     * and 6 FPRs (f1,f3 + call-local f2,f4,f6,f0); IBM z15/z16/z17 Telum II is
     * 6-wide superscalar with 4 FXU/ALU pipes, 2 VFU/FP pipes, 2 LSU pipes. */
    t.gpr_limit = 9; t.fpr_limit = 6;
    t.issue_width = 6; t.alu_units = 4; t.fp_units = 2; t.mem_units = 2;
    t.lat_alu = 1; t.lat_mul = 5; t.lat_div = 28; t.lat_load = 4;
    t.lat_fadd = 6; t.lat_fmul = 6; t.lat_fdiv = 24;
    t.prefer_latency = 0;
    break;
  default:
    t.gpr_limit = 10; t.fpr_limit = 8;
    t.issue_width = 2; t.alu_units = 2; t.fp_units = 1; t.mem_units = 1;
    t.lat_alu = 1; t.lat_mul = 3; t.lat_div = 12; t.lat_load = 4;
    t.lat_fadd = 3; t.lat_fmul = 4; t.lat_fdiv = 12;
    t.prefer_latency = 0;
    break;
  }
  switch (target) {
  case AIR_TARGET_X64_SYSV:
  case AIR_TARGET_X64_WIN64: t.op_costs = agner_x64; break;
  case AIR_TARGET_AARCH64:   t.op_costs = sched_costs_aarch64; break;
  case AIR_TARGET_RV64:      t.op_costs = sched_costs_rv64; break;
  case AIR_TARGET_S390X:     t.op_costs = sched_costs_s390x; break;
  case AIR_TARGET_E2K:       t.op_costs = sched_costs_e2k; break;
  default: break;
  }
  return t;
}

typedef enum {
  MEM_NONE = 0,
  MEM_LOAD,
  MEM_STORE,
  MEM_RMW,
  MEM_TRAP,
  MEM_BARRIER
} MemKind;

static MemKind classify_mem(const AirFunction *f, const AirValue *v) {
  if (air_mem_is_volatile(v) || air_mem_has_unknown_mode(v)) return MEM_BARRIER;
  /* Contracted raw asm that declares no memory effects is transparent to
   * memory motion. Its remaining register opacity is why air_can_schedule
   * still bypasses scheduling for any function with asm. */
  if (v->op == AIR_RAW_ASM && !air_value_memory_barrier(f, v)) return MEM_NONE;
  switch (v->op) {
  case AIR_LOAD:
  case AIR_V128_LOAD:
  case AIR_MEMCMP_SMALL:
  case AIR_MEMCHR:
  case AIR_STRLEN:
    return MEM_LOAD;
  case AIR_STORE:
  case AIR_V128_STORE:
  case AIR_MEMSET_SMALL:
    return MEM_STORE;
  case AIR_MEMCPY_SMALL:
  case AIR_V128_BIN_MEM:
  case AIR_V128_BIN_RR:
  case AIR_V128_LANE_MEM:
  case AIR_V256_LANE_MEM:
  case AIR_X64_V256_CMP:
#if AIR_EXPERIMENTAL_E2K_PACKED
  case AIR_V128_ARITH_MEM:
#endif
    return MEM_RMW;
  case AIR_SDIV:
  case AIR_UDIV:
  case AIR_SMOD:
  case AIR_UMOD:
    return MEM_TRAP;
  case AIR_V128_FMA_ACCUM_MEM: /* Read/write memory and update FP status. */
  case AIR_FMA: /* Do not move round/status changes across calls or effects. */
  case AIR_CALL:
  case AIR_ATOMIC_RMW:
  case AIR_ATOMIC_CAS:
  case AIR_BITOP:
  case AIR_BOUNDS_CHECK:
  case AIR_SEG_LOAD:
  case AIR_X64_SEG_LOAD:
  case AIR_X64_SEG_STORE:
  case AIR_X64_ATOMIC_EXCHANGE:
  case AIR_X64_ATOMIC_LOAD:
  case AIR_X64_V128_CMP:
  case AIR_X64_V128_MOVEMASK:
  case AIR_X64_V128_SHR_BYTES:
  case AIR_X64_V128_MOVNTDQ:
  case AIR_RAW_ASM:
  case AIR_X64_PAUSE:
  case AIR_SYSV_VA_START:
  case AIR_C_REG_GUARD:
  case AIR_I128_BIN:case AIR_I128_SHIFT:case AIR_I128_FROM:case AIR_I128_TO:case AIR_I128_CMP:
  case AIR_F80_LITERAL:case AIR_F80_BIN:case AIR_F80_FROM:case AIR_F80_TO:case AIR_F80_CMP:
  case AIR_VA_ARG: case AIR_VA_COPY: case AIR_VA_END:
  case AIR_STACK_ALLOC:
  case AIR_STACK_SAVE:
  case AIR_STACK_RESTORE:
  case AIR_PIN_GET:
  case AIR_PIN_SET:
  case AIR_WASM_TRY:
  case AIR_WASM_LONGJMP:
  case AIR_WASM_AOT_YIELD:
    return MEM_BARRIER;
  default:
    return MEM_NONE;
  }
}

/* ---- Agner-derived x64 machine model ---- */
/* Source: Agner Fog, "Instruction tables" (2025-09-20), AMD Zen 4 section
 * (the host this compiler is tuned on). Each row is the dominating x64
 * instruction(s) the AIR opcode lowers to; lat = dependency latency in
 * cycles, rtq = reciprocal throughput in quarter cycles (4 = one per
 * cycle), uops = macro-ops, unit = execution class. Unlisted opcodes keep
 * the scalar class model above. Intel Skylake rows agree for the scalar
 * ALU/load/FP-add cases; they differ mainly on DIV r64 (26 vs 10-18) and
 * SQRTSD (18 vs 21), which is why the table names one core explicitly. */
static const AirSchedOpCost agner_x64[AIR_OP_COUNT] = {
  /* Moves, immediates, address materialisation (MOV r,r / r,i / LEA). */
  [AIR_ARG] = {1, 1, 1, UNIT_ALU},
  [AIR_IMM] = {1, 1, 1, UNIT_ALU},
  [AIR_COPY] = {1, 1, 1, UNIT_ALU},
  [AIR_PIN_GET] = {1, 1, 1, UNIT_ALU},
  [AIR_PIN_SET] = {1, 1, 1, UNIT_ALU},
  [AIR_FRAME_ADDR] = {1, 1, 1, UNIT_ALU},
  [AIR_PIN_ADDR] = {1, 1, 1, UNIT_ALU},
  [AIR_DATA_ADDR] = {1, 1, 1, UNIT_ALU},
  [AIR_SHORT_ADDR] = {1, 1, 1, UNIT_ALU},
  [AIR_LADDR] = {1, 1, 1, UNIT_ALU},
  [AIR_X64_ABS_ADDR32] = {1, 1, 1, UNIT_ALU},
  /* Integer ALU (ADD/SUB/AND/OR/XOR/NEG/NOT, MOVSX/MOVZX). */
  [AIR_ADD] = {1, 1, 1, UNIT_ALU},
  [AIR_SUB] = {1, 1, 1, UNIT_ALU},
  [AIR_AND] = {1, 1, 1, UNIT_ALU},
  [AIR_OR] = {1, 1, 1, UNIT_ALU},
  [AIR_XOR] = {1, 1, 1, UNIT_ALU},
  [AIR_NEG] = {1, 1, 1, UNIT_ALU},
  [AIR_BNOT] = {1, 1, 1, UNIT_ALU},
  [AIR_SEXT] = {1, 1, 1, UNIT_ALU},
  [AIR_ZEXT] = {1, 1, 1, UNIT_ALU},
  /* TEST+SETcc, CMP+SETcc, CMOVcc. */
  [AIR_ZERO] = {2, 2, 2, UNIT_ALU},
  [AIR_ICMP] = {2, 2, 2, UNIT_ALU},
  [AIR_SELECT] = {1, 2, 1, UNIT_ALU},
  /* SHL/SHR/SAR r,i or r,CL. */
  [AIR_SHL] = {1, 2, 1, UNIT_ALU},
  [AIR_SHR] = {1, 2, 1, UNIT_ALU},
  [AIR_SAR] = {1, 2, 1, UNIT_ALU},
  /* IMUL r64; MUL r64 for the high half. */
  [AIR_MUL] = {3, 4, 1, UNIT_ALU},
  [AIR_UMULHI] = {3, 4, 2, UNIT_ALU},
  /* DIV/IDIV/MOD r64: latency 10-18, throughput 7-12; 64-bit worst case. */
  [AIR_SDIV] = {18, 32, 2, UNIT_ALU},
  [AIR_UDIV] = {18, 32, 2, UNIT_ALU},
  [AIR_SMOD] = {18, 32, 2, UNIT_ALU},
  [AIR_UMOD] = {18, 32, 2, UNIT_ALU},
  /* MOV r,[m] / MOV [m],r; VGET/VSET are the same slot traffic. */
  [AIR_LOAD] = {4, 2, 1, UNIT_MEM},
  [AIR_STORE] = {1, 2, 1, UNIT_MEM},
  [AIR_VGET] = {4, 2, 1, UNIT_MEM},
  [AIR_VSET] = {1, 2, 1, UNIT_MEM},
  [AIR_SEG_LOAD] = {4, 2, 1, UNIT_MEM},
  [AIR_X64_SEG_LOAD] = {4, 2, 1, UNIT_MEM},
  [AIR_X64_SEG_STORE] = {1, 2, 1, UNIT_MEM},
  [AIR_X64_ATOMIC_LOAD] = {4, 2, 1, UNIT_MEM},
  /* LOCK XADD / LOCK CMPXCHG / XCHG m / BT m. */
  [AIR_ATOMIC_RMW] = {8, 32, 4, UNIT_MEM},
  [AIR_ATOMIC_CAS] = {10, 36, 6, UNIT_MEM},
  [AIR_X64_ATOMIC_EXCHANGE] = {8, 32, 2, UNIT_MEM},
  [AIR_BITOP] = {7, 12, 2, UNIT_MEM},
  /* CMP+Jcc. */
  [AIR_BOUNDS_CHECK] = {1, 2, 1, UNIT_ALU},
  /* CALL near: 2 macro-ops, 2/cycle; long result latency. */
  [AIR_CALL] = {10, 8, 2, UNIT_ALU},
  /* BSF plus zero repair; BSR/TZCNT/BMI; CRC32 r,r. */
  [AIR_X64_ROR_IMM] = {1, 1, 1, UNIT_ALU},
  [AIR_X64_CTZ] = {2, 2, 2, UNIT_ALU},
  [AIR_X64_BSR32] = {1, 1, 1, UNIT_ALU},
  [AIR_X64_BSR64] = {1, 1, 1, UNIT_ALU},
  [AIR_X64_TZCNT] = {1, 1, 1, UNIT_ALU},
  [AIR_X64_BMI] = {1, 1, 1, UNIT_ALU},
  [AIR_X64_CRC32] = {3, 4, 1, UNIT_ALU},
  [AIR_PREFETCH] = {1, 4, 1, UNIT_MEM}, /* optional non-faulting hint */
  [AIR_X64_PAUSE] = {8, 255, 8, UNIT_ALU}, /* ~65 cycles, capped at 255/4 */
  /* Scalar FP: ADDSD/SUBSD/MULSD, DIVSD, SQRTSD, UCOMISD+SETcc, CVT. */
  [AIR_FADD] = {3, 2, 1, UNIT_FP},
  [AIR_FSUB] = {3, 2, 1, UNIT_FP},
  [AIR_FMUL] = {3, 2, 1, UNIT_FP},
  [AIR_FDIV] = {13, 20, 1, UNIT_FP},
  [AIR_FSQRT] = {21, 32, 1, UNIT_FP},
  [AIR_FNEG] = {1, 1, 1, UNIT_FP},
  [AIR_FABS] = {1, 1, 1, UNIT_FP},
  [AIR_FCMP] = {5, 4, 2, UNIT_FP},
  [AIR_I2F] = {6, 4, 2, UNIT_FP},
  [AIR_U2F] = {6, 4, 2, UNIT_FP},
  [AIR_F2I] = {6, 4, 2, UNIT_FP},
  [AIR_F2U] = {6, 4, 2, UNIT_FP},
  [AIR_FCONVERT] = {3, 2, 1, UNIT_FP},
  [AIR_BITCAST_I2F] = {3, 4, 1, UNIT_FP},
  [AIR_BITCAST_F2I] = {3, 4, 1, UNIT_FP},
  [AIR_FMA] = {4, 2, 1, UNIT_FP},
  /* Vector memory forms (MOVDQA/MOVUPS/PADD/PCMPEQ/PMOVMSKB/PSRLDQ). */
  [AIR_V128_LOAD] = {5, 2, 1, UNIT_MEM},
  [AIR_V128_STORE] = {4, 4, 1, UNIT_MEM},
  [AIR_V128_BIN_RR] = {1, 1, 1, UNIT_FP},
  [AIR_V128_LANE_RR] = {3, 1, 1, UNIT_FP},
  [AIR_V128_SPLAT_RR] = {1, 1, 1, UNIT_FP},
  [AIR_V256_FMADD_RR] = {4, 1, 1, UNIT_FP},
  [AIR_VEC_CMP_MASK] = {4, 2, 1, UNIT_FP},
  [AIR_V128_BIN_MEM] = {5, 2, 1, UNIT_MEM},
  [AIR_X64_V128_CMP] = {1, 1, 1, UNIT_FP},
  [AIR_X64_V128_MOVEMASK] = {3, 4, 1, UNIT_FP},
  [AIR_X64_V128_SHR_BYTES] = {1, 2, 2, UNIT_FP},
  [AIR_X64_V128_MOVNTDQ] = {4, 4, 1, UNIT_MEM},
  [AIR_V128_LANE_MEM] = {5, 2, 1, UNIT_MEM},
  [AIR_V256_LANE_MEM] = {5, 2, 1, UNIT_MEM},
  [AIR_X64_V256_CMP] = {1, 1, 1, UNIT_MEM},
  [AIR_X64_V256_MOVEMASK] = {3, 4, 1, UNIT_FP},
  [AIR_V128_FMA_ACCUM_MEM] = {5, 2, 1, UNIT_MEM},
  /* Block moves/copies (rep movs/stos or unrolled; size in imm). */
  [AIR_MEMCPY_SMALL] = {5, 12, 5, UNIT_MEM},   /* MOVS: 5 ops, 3/cycle */
  [AIR_MEMSET_SMALL] = {3, 12, 3, UNIT_MEM},   /* STOS: 3 ops, 3/cycle */
  [AIR_MEMCMP_SMALL] = {6, 12, 6, UNIT_MEM},   /* CMPS: 6 ops, 3/cycle */
  [AIR_MEMCHR] = {10, 12, 4, UNIT_MEM},       /* SCAS + loop */
  [AIR_STRLEN] = {10, 12, 4, UNIT_MEM},       /* SCAS + loop */
  [AIR_POPCNT] = {3, 4, 1, UNIT_ALU},         /* POPCNT r64, r64 */
  [AIR_GF2P8AFFINE] = {4, 4, 1, UNIT_FP},     /* GFNI GF2P8AFFINEQB */
  [AIR_CLMUL] = {6, 4, 1, UNIT_FP},           /* PCLMULQDQ */
  [AIR_BYTE_XLAT] = {8, 12, 4, UNIT_MEM},
  [AIR_BYTE_SCAN_LUT] = {8, 12, 4, UNIT_MEM},
  [AIR_CUSE] = {10, 12, 4, UNIT_MEM},
  [AIR_STRCPY] = {8, 12, 4, UNIT_MEM},
  /* Stack scopes and va_start bookkeeping. */
  [AIR_STACK_SAVE] = {1, 1, 1, UNIT_ALU},
  [AIR_STACK_RESTORE] = {1, 1, 1, UNIT_ALU},
  [AIR_STACK_ALLOC] = {1, 1, 1, UNIT_ALU},
  [AIR_SYSV_VA_START] = {4, 4, 4, UNIT_ALU},
};

/* ---- AArch64 machine model (ARM Neoverse N2 / V2 & Apple M-series SOG) ---- */
static const AirSchedOpCost sched_costs_aarch64[AIR_OP_COUNT] = {
  [AIR_ARG] = {1, 1, 1, UNIT_ALU}, [AIR_IMM] = {1, 1, 1, UNIT_ALU},
  [AIR_COPY] = {1, 1, 1, UNIT_ALU}, [AIR_FRAME_ADDR] = {1, 1, 1, UNIT_ALU},
  [AIR_DATA_ADDR] = {1, 1, 1, UNIT_ALU}, [AIR_SHORT_ADDR] = {1, 1, 1, UNIT_ALU},
  [AIR_LADDR] = {1, 1, 1, UNIT_ALU},
  [AIR_ADD] = {1, 1, 1, UNIT_ALU}, [AIR_SUB] = {1, 1, 1, UNIT_ALU},
  [AIR_AND] = {1, 1, 1, UNIT_ALU}, [AIR_OR] = {1, 1, 1, UNIT_ALU},
  [AIR_XOR] = {1, 1, 1, UNIT_ALU}, [AIR_NEG] = {1, 1, 1, UNIT_ALU},
  [AIR_BNOT] = {1, 1, 1, UNIT_ALU}, [AIR_SEXT] = {1, 1, 1, UNIT_ALU},
  [AIR_ZEXT] = {1, 1, 1, UNIT_ALU}, [AIR_SHL] = {1, 1, 1, UNIT_ALU},
  [AIR_SHR] = {1, 1, 1, UNIT_ALU}, [AIR_SAR] = {1, 1, 1, UNIT_ALU},
  [AIR_ZERO] = {2, 2, 2, UNIT_ALU}, [AIR_ICMP] = {2, 2, 2, UNIT_ALU},
  [AIR_SELECT] = {1, 1, 1, UNIT_ALU},
  [AIR_MUL] = {3, 4, 1, UNIT_ALU}, [AIR_UMULHI] = {4, 4, 1, UNIT_ALU},
  [AIR_SDIV] = {12, 24, 1, UNIT_ALU}, [AIR_UDIV] = {12, 24, 1, UNIT_ALU},
  [AIR_SMOD] = {14, 28, 2, UNIT_ALU}, [AIR_UMOD] = {14, 28, 2, UNIT_ALU},
  [AIR_LOAD] = {4, 2, 1, UNIT_MEM}, [AIR_STORE] = {1, 2, 1, UNIT_MEM},
  [AIR_VGET] = {1, 1, 1, UNIT_ALU}, [AIR_VSET] = {1, 1, 1, UNIT_ALU},
  [AIR_SEG_LOAD] = {3, 2, 1, UNIT_MEM}, [AIR_PREFETCH] = {1, 2, 1, UNIT_MEM},
  [AIR_ATOMIC_RMW] = {6, 16, 2, UNIT_MEM}, [AIR_ATOMIC_CAS] = {8, 20, 2, UNIT_MEM},
  [AIR_BITOP] = {5, 8, 2, UNIT_MEM}, [AIR_BOUNDS_CHECK] = {1, 2, 1, UNIT_ALU},
  [AIR_CALL] = {8, 4, 1, UNIT_ALU},
  [AIR_FADD] = {2, 2, 1, UNIT_FP}, [AIR_FSUB] = {2, 2, 1, UNIT_FP},
  [AIR_FMUL] = {3, 2, 1, UNIT_FP}, [AIR_FMA] = {4, 2, 1, UNIT_FP},
  [AIR_FDIV] = {10, 16, 1, UNIT_FP}, [AIR_FSQRT] = {12, 20, 1, UNIT_FP},
  [AIR_FNEG] = {2, 2, 1, UNIT_FP}, [AIR_FABS] = {2, 2, 1, UNIT_FP},
  [AIR_FCMP] = {3, 2, 2, UNIT_FP}, [AIR_I2F] = {3, 2, 1, UNIT_FP},
  [AIR_U2F] = {3, 2, 1, UNIT_FP}, [AIR_F2I] = {3, 2, 1, UNIT_FP},
  [AIR_F2U] = {3, 2, 1, UNIT_FP}, [AIR_FCONVERT] = {3, 2, 1, UNIT_FP},
  [AIR_BITCAST_I2F] = {2, 2, 1, UNIT_FP}, [AIR_BITCAST_F2I] = {2, 2, 1, UNIT_FP},
  [AIR_V128_LOAD] = {4, 2, 1, UNIT_MEM}, [AIR_V128_STORE] = {2, 2, 1, UNIT_MEM},
  [AIR_V128_BIN_RR] = {2, 2, 1, UNIT_FP}, [AIR_V128_LANE_RR] = {2, 2, 1, UNIT_FP},
  [AIR_V128_SPLAT_RR] = {2, 2, 1, UNIT_FP}, [AIR_V256_FMADD_RR] = {4, 2, 1, UNIT_FP},
  [AIR_VEC_CMP_MASK] = {4, 4, 2, UNIT_FP}, [AIR_V128_BIN_MEM] = {6, 4, 2, UNIT_MEM},
  [AIR_V128_LANE_MEM] = {6, 4, 2, UNIT_MEM}, [AIR_V128_FMA_ACCUM_MEM] = {8, 4, 3, UNIT_MEM},
  [AIR_MEMCPY_SMALL] = {5, 8, 4, UNIT_MEM}, [AIR_MEMSET_SMALL] = {3, 8, 3, UNIT_MEM},
  [AIR_MEMCMP_SMALL] = {6, 8, 4, UNIT_MEM}, [AIR_MEMCHR] = {8, 8, 4, UNIT_MEM},
  [AIR_STRLEN] = {8, 8, 4, UNIT_MEM}, [AIR_POPCNT] = {4, 4, 4, UNIT_FP},
  [AIR_GF2P8AFFINE] = {12, 16, 4, UNIT_ALU}, [AIR_CLMUL] = {8, 8, 2, UNIT_ALU},
  [AIR_BYTE_XLAT] = {8, 8, 4, UNIT_MEM}, [AIR_BYTE_SCAN_LUT] = {8, 8, 4, UNIT_MEM},
  [AIR_CUSE] = {10, 12, 4, UNIT_MEM}, [AIR_STRCPY] = {8, 8, 4, UNIT_MEM},
};

/* ---- RV64 machine model (RVA23 / SiFive P670 / XuanTie C910 class) ---- */
static const AirSchedOpCost sched_costs_rv64[AIR_OP_COUNT] = {
  [AIR_ARG] = {1, 2, 1, UNIT_ALU}, [AIR_IMM] = {1, 2, 1, UNIT_ALU},
  [AIR_COPY] = {1, 2, 1, UNIT_ALU}, [AIR_FRAME_ADDR] = {1, 2, 1, UNIT_ALU},
  [AIR_DATA_ADDR] = {2, 2, 2, UNIT_ALU}, [AIR_SHORT_ADDR] = {2, 2, 2, UNIT_ALU},
  [AIR_LADDR] = {2, 2, 2, UNIT_ALU},
  [AIR_ADD] = {1, 2, 1, UNIT_ALU}, [AIR_SUB] = {1, 2, 1, UNIT_ALU},
  [AIR_AND] = {1, 2, 1, UNIT_ALU}, [AIR_OR] = {1, 2, 1, UNIT_ALU},
  [AIR_XOR] = {1, 2, 1, UNIT_ALU}, [AIR_NEG] = {1, 2, 1, UNIT_ALU},
  [AIR_BNOT] = {1, 2, 1, UNIT_ALU}, [AIR_SEXT] = {1, 2, 1, UNIT_ALU},
  [AIR_ZEXT] = {1, 2, 1, UNIT_ALU}, [AIR_SHL] = {1, 2, 1, UNIT_ALU},
  [AIR_SHR] = {1, 2, 1, UNIT_ALU}, [AIR_SAR] = {1, 2, 1, UNIT_ALU},
  [AIR_ZERO] = {1, 2, 1, UNIT_ALU}, [AIR_ICMP] = {1, 2, 1, UNIT_ALU},
  [AIR_SELECT] = {2, 4, 2, UNIT_ALU},
  [AIR_MUL] = {3, 4, 1, UNIT_ALU}, [AIR_UMULHI] = {4, 4, 1, UNIT_ALU},
  [AIR_SDIV] = {18, 36, 1, UNIT_ALU}, [AIR_UDIV] = {18, 36, 1, UNIT_ALU},
  [AIR_SMOD] = {18, 36, 1, UNIT_ALU}, [AIR_UMOD] = {18, 36, 1, UNIT_ALU},
  [AIR_LOAD] = {4, 4, 1, UNIT_MEM}, [AIR_STORE] = {1, 4, 1, UNIT_MEM},
  [AIR_VGET] = {4, 4, 1, UNIT_MEM}, [AIR_VSET] = {1, 4, 1, UNIT_MEM},
  [AIR_SEG_LOAD] = {4, 4, 1, UNIT_MEM}, [AIR_PREFETCH] = {1, 4, 1, UNIT_MEM},
  [AIR_ATOMIC_RMW] = {10, 24, 2, UNIT_MEM}, [AIR_ATOMIC_CAS] = {12, 28, 3, UNIT_MEM},
  [AIR_BITOP] = {6, 8, 2, UNIT_MEM}, [AIR_BOUNDS_CHECK] = {2, 4, 2, UNIT_ALU},
  [AIR_CALL] = {8, 8, 1, UNIT_ALU},
  [AIR_FADD] = {4, 4, 1, UNIT_FP}, [AIR_FSUB] = {4, 4, 1, UNIT_FP},
  [AIR_FMUL] = {5, 4, 1, UNIT_FP}, [AIR_FMA] = {5, 4, 1, UNIT_FP},
  [AIR_FDIV] = {14, 28, 1, UNIT_FP}, [AIR_FSQRT] = {20, 40, 1, UNIT_FP},
  [AIR_FNEG] = {2, 4, 1, UNIT_FP}, [AIR_FABS] = {2, 4, 1, UNIT_FP},
  [AIR_FCMP] = {3, 4, 1, UNIT_FP}, [AIR_I2F] = {4, 4, 1, UNIT_FP},
  [AIR_U2F] = {4, 4, 1, UNIT_FP}, [AIR_F2I] = {4, 4, 1, UNIT_FP},
  [AIR_F2U] = {4, 4, 1, UNIT_FP}, [AIR_FCONVERT] = {4, 4, 1, UNIT_FP},
  [AIR_BITCAST_I2F] = {2, 4, 1, UNIT_FP}, [AIR_BITCAST_F2I] = {2, 4, 1, UNIT_FP},
  [AIR_V128_LOAD] = {5, 4, 1, UNIT_MEM}, [AIR_V128_STORE] = {2, 4, 1, UNIT_MEM},
  [AIR_V128_BIN_RR] = {4, 4, 1, UNIT_FP}, [AIR_V128_LANE_RR] = {4, 4, 1, UNIT_FP},
  [AIR_V128_SPLAT_RR] = {3, 4, 1, UNIT_FP}, [AIR_V128_BIN_MEM] = {6, 4, 2, UNIT_MEM},
  [AIR_V128_LANE_MEM] = {6, 4, 2, UNIT_MEM}, [AIR_V128_FMA_ACCUM_MEM] = {8, 4, 3, UNIT_MEM},
  [AIR_MEMCPY_SMALL] = {6, 12, 4, UNIT_MEM}, [AIR_MEMSET_SMALL] = {4, 12, 3, UNIT_MEM},
  [AIR_MEMCMP_SMALL] = {6, 12, 4, UNIT_MEM}, [AIR_MEMCHR] = {8, 12, 4, UNIT_MEM},
  [AIR_STRLEN] = {8, 12, 4, UNIT_MEM}, [AIR_POPCNT] = {2, 4, 1, UNIT_ALU},
  [AIR_GF2P8AFFINE] = {14, 16, 4, UNIT_ALU}, [AIR_CLMUL] = {10, 12, 2, UNIT_ALU},
  [AIR_BYTE_XLAT] = {8, 12, 4, UNIT_MEM}, [AIR_BYTE_SCAN_LUT] = {8, 12, 4, UNIT_MEM},
  [AIR_CUSE] = {10, 12, 4, UNIT_MEM}, [AIR_STRCPY] = {8, 12, 4, UNIT_MEM},
};

/* ---- IBM Z / s390x machine model (z15 / z16 Telum / z17 Telum II) ---- */
static const AirSchedOpCost sched_costs_s390x[AIR_OP_COUNT] = {
  [AIR_ARG] = {1, 1, 1, UNIT_ALU}, [AIR_IMM] = {1, 1, 1, UNIT_ALU},
  [AIR_COPY] = {1, 1, 1, UNIT_ALU}, [AIR_FRAME_ADDR] = {1, 1, 1, UNIT_ALU},
  [AIR_DATA_ADDR] = {1, 1, 1, UNIT_ALU}, [AIR_SHORT_ADDR] = {1, 1, 1, UNIT_ALU},
  [AIR_LADDR] = {1, 1, 1, UNIT_ALU},
  [AIR_ADD] = {1, 1, 1, UNIT_ALU}, [AIR_SUB] = {1, 1, 1, UNIT_ALU},
  [AIR_AND] = {1, 1, 1, UNIT_ALU}, [AIR_OR] = {1, 1, 1, UNIT_ALU},
  [AIR_XOR] = {1, 1, 1, UNIT_ALU}, [AIR_NEG] = {1, 1, 1, UNIT_ALU},
  [AIR_BNOT] = {2, 2, 2, UNIT_ALU}, [AIR_SEXT] = {1, 1, 1, UNIT_ALU},
  [AIR_ZEXT] = {1, 1, 1, UNIT_ALU}, [AIR_SHL] = {1, 1, 1, UNIT_ALU},
  [AIR_SHR] = {1, 1, 1, UNIT_ALU}, [AIR_SAR] = {1, 1, 1, UNIT_ALU},
  [AIR_ZERO] = {2, 2, 2, UNIT_ALU}, [AIR_ICMP] = {2, 2, 2, UNIT_ALU},
  [AIR_SELECT] = {1, 2, 1, UNIT_ALU}, /* z196+ LOCGR / z13+ LOCGHI */
  [AIR_MUL] = {5, 4, 1, UNIT_ALU},    /* MSGR / MSGRK */
  [AIR_UMULHI] = {7, 8, 2, UNIT_ALU}, /* MLGR (even-odd pair) */
  [AIR_SDIV] = {28, 48, 2, UNIT_ALU}, [AIR_UDIV] = {28, 48, 2, UNIT_ALU},
  [AIR_SMOD] = {28, 48, 2, UNIT_ALU}, [AIR_UMOD] = {28, 48, 2, UNIT_ALU},
  [AIR_LOAD] = {4, 2, 1, UNIT_MEM},   /* LG / L / LMG */
  [AIR_STORE] = {1, 2, 1, UNIT_MEM},  /* STG / ST / STMG */
  [AIR_VGET] = {4, 2, 1, UNIT_MEM}, [AIR_VSET] = {1, 2, 1, UNIT_MEM},
  [AIR_SEG_LOAD] = {2, 2, 2, UNIT_ALU}, /* EAR a2:a3 / a4:a5 zero-memory Fs/Gs */
  [AIR_PREFETCH] = {1, 2, 1, UNIT_MEM}, /* PFD 0xE336 */
  [AIR_ATOMIC_RMW] = {10, 24, 2, UNIT_MEM}, /* LAAG / LAN / LAO / LAX */
  [AIR_ATOMIC_CAS] = {12, 28, 2, UNIT_MEM}, /* CSG */
  [AIR_BITOP] = {6, 8, 2, UNIT_MEM}, [AIR_BOUNDS_CHECK] = {1, 2, 1, UNIT_ALU},
  [AIR_CALL] = {8, 4, 2, UNIT_ALU},   /* BRASL / BASR (+ BPP) */
  [AIR_FADD] = {6, 2, 1, UNIT_FP}, [AIR_FSUB] = {6, 2, 1, UNIT_FP},
  [AIR_FMUL] = {6, 2, 1, UNIT_FP}, [AIR_FMA] = {6, 2, 1, UNIT_FP}, /* MADBR */
  [AIR_FDIV] = {24, 36, 1, UNIT_FP}, [AIR_FSQRT] = {30, 44, 1, UNIT_FP},
  [AIR_FNEG] = {2, 2, 1, UNIT_FP}, [AIR_FABS] = {2, 2, 1, UNIT_FP},
  [AIR_FCMP] = {4, 2, 2, UNIT_FP}, [AIR_I2F] = {6, 4, 1, UNIT_FP},
  [AIR_U2F] = {6, 4, 1, UNIT_FP}, [AIR_F2I] = {6, 4, 1, UNIT_FP},
  [AIR_F2U] = {6, 4, 1, UNIT_FP}, [AIR_FCONVERT] = {6, 2, 1, UNIT_FP},
  [AIR_BITCAST_I2F] = {4, 2, 1, UNIT_FP}, [AIR_BITCAST_F2I] = {4, 2, 1, UNIT_FP},
  [AIR_V128_LOAD] = {4, 2, 1, UNIT_MEM}, [AIR_V128_STORE] = {2, 2, 1, UNIT_MEM},
  [AIR_V128_BIN_RR] = {2, 2, 1, UNIT_FP}, [AIR_V128_LANE_RR] = {4, 2, 1, UNIT_FP},
  [AIR_V128_SPLAT_RR] = {2, 2, 1, UNIT_FP}, [AIR_V128_BIN_MEM] = {6, 4, 2, UNIT_MEM},
  [AIR_V128_LANE_MEM] = {6, 4, 2, UNIT_MEM}, [AIR_V128_FMA_ACCUM_MEM] = {8, 4, 3, UNIT_MEM},
  [AIR_MEMCPY_SMALL] = {4, 4, 2, UNIT_MEM},  /* VLM+VSTM on VX / MVC */
  [AIR_MEMSET_SMALL] = {4, 4, 1, UNIT_MEM},  /* XC / MVI+MVC */
  [AIR_MEMCMP_SMALL] = {4, 4, 1, UNIT_MEM},  /* CLC */
  [AIR_MEMCHR] = {6, 8, 4, UNIT_MEM},        /* VLBB+LCBB+VFEEB / SRST */
  [AIR_STRLEN] = {6, 8, 4, UNIT_MEM},        /* VLBB+LCBB+VFENEZB / SRST */
  [AIR_POPCNT] = {2, 2, 1, UNIT_ALU},        /* z15+ POPCNT 0xB9E1 M3=8 */
  [AIR_GF2P8AFFINE] = {12, 16, 4, UNIT_ALU},
  [AIR_CLMUL] = {5, 4, 1, UNIT_FP},          /* hardware VGFMG 0xE7B4 */
  [AIR_BYTE_XLAT] = {4, 4, 2, UNIT_MEM},     /* hardware TR 0xDC (256B/insn) */
  [AIR_BYTE_SCAN_LUT] = {4, 4, 2, UNIT_MEM}, /* hardware EXRL+TRT 0xDD (256B/insn) */
  [AIR_CUSE] = {6, 6, 2, UNIT_MEM},          /* hardware CUSE 0xB257 */
  [AIR_STRCPY] = {4, 4, 2, UNIT_MEM},        /* hardware MVST 0xB255 */
};

/* ---- MCST Elbrus E2K machine model (E8C2 e2k-v5 / 2S3 e2k-v6 VLIW) ---- */
static const AirSchedOpCost sched_costs_e2k[AIR_OP_COUNT] = {
  [AIR_ARG] = {1, 1, 1, UNIT_ALU}, [AIR_IMM] = {1, 1, 1, UNIT_ALU},
  [AIR_COPY] = {1, 1, 1, UNIT_ALU}, [AIR_FRAME_ADDR] = {1, 1, 1, UNIT_ALU},
  [AIR_DATA_ADDR] = {1, 1, 1, UNIT_ALU}, [AIR_SHORT_ADDR] = {1, 1, 1, UNIT_ALU},
  [AIR_LADDR] = {1, 1, 1, UNIT_ALU},
  [AIR_ADD] = {1, 1, 1, UNIT_ALU}, [AIR_SUB] = {1, 1, 1, UNIT_ALU},
  [AIR_AND] = {1, 1, 1, UNIT_ALU}, [AIR_OR] = {1, 1, 1, UNIT_ALU},
  [AIR_XOR] = {1, 1, 1, UNIT_ALU}, [AIR_NEG] = {1, 1, 1, UNIT_ALU},
  [AIR_BNOT] = {1, 1, 1, UNIT_ALU}, [AIR_SEXT] = {1, 1, 1, UNIT_ALU},
  [AIR_ZEXT] = {1, 1, 1, UNIT_ALU}, [AIR_SHL] = {1, 1, 1, UNIT_ALU},
  [AIR_SHR] = {1, 1, 1, UNIT_ALU}, [AIR_SAR] = {1, 1, 1, UNIT_ALU},
  [AIR_ZERO] = {1, 1, 1, UNIT_ALU}, [AIR_ICMP] = {1, 1, 1, UNIT_ALU},
  [AIR_SELECT] = {1, 1, 1, UNIT_ALU}, /* merged / cmoved */
  [AIR_MUL] = {3, 2, 1, UNIT_ALU}, [AIR_UMULHI] = {4, 2, 1, UNIT_ALU},
  [AIR_SDIV] = {18, 24, 2, UNIT_ALU}, [AIR_UDIV] = {18, 24, 2, UNIT_ALU},
  [AIR_SMOD] = {20, 28, 3, UNIT_ALU}, [AIR_UMOD] = {20, 28, 3, UNIT_ALU},
  [AIR_LOAD] = {3, 2, 1, UNIT_MEM}, [AIR_STORE] = {1, 2, 1, UNIT_MEM},
  [AIR_VGET] = {3, 2, 1, UNIT_MEM}, [AIR_VSET] = {1, 2, 1, UNIT_MEM},
  [AIR_SEG_LOAD] = {3, 2, 1, UNIT_MEM}, [AIR_PREFETCH] = {1, 2, 1, UNIT_MEM},
  [AIR_ATOMIC_RMW] = {8, 16, 2, UNIT_MEM}, [AIR_ATOMIC_CAS] = {10, 20, 2, UNIT_MEM},
  [AIR_BITOP] = {5, 6, 2, UNIT_MEM}, [AIR_BOUNDS_CHECK] = {1, 1, 1, UNIT_ALU},
  [AIR_CALL] = {6, 4, 1, UNIT_ALU},
  [AIR_FADD] = {4, 2, 1, UNIT_FP}, [AIR_FSUB] = {4, 2, 1, UNIT_FP},
  [AIR_FMUL] = {4, 2, 1, UNIT_FP}, [AIR_FMA] = {4, 2, 1, UNIT_FP},
  [AIR_FDIV] = {16, 24, 1, UNIT_FP}, [AIR_FSQRT] = {18, 28, 1, UNIT_FP},
  [AIR_FNEG] = {1, 1, 1, UNIT_FP}, [AIR_FABS] = {1, 1, 1, UNIT_FP},
  [AIR_FCMP] = {3, 2, 1, UNIT_FP}, [AIR_I2F] = {4, 2, 1, UNIT_FP},
  [AIR_U2F] = {4, 2, 1, UNIT_FP}, [AIR_F2I] = {4, 2, 1, UNIT_FP},
  [AIR_F2U] = {4, 2, 1, UNIT_FP}, [AIR_FCONVERT] = {4, 2, 1, UNIT_FP},
  [AIR_BITCAST_I2F] = {1, 1, 1, UNIT_FP}, [AIR_BITCAST_F2I] = {1, 1, 1, UNIT_FP},
  [AIR_MEMCPY_SMALL] = {5, 8, 3, UNIT_MEM}, [AIR_MEMSET_SMALL] = {4, 8, 2, UNIT_MEM},
  [AIR_MEMCMP_SMALL] = {6, 8, 3, UNIT_MEM},
};

/* Class-based fallback for opcodes the target's cost table does not cover. */
static unsigned op_latency_class(const AirValue *v, const AirSchedTarget *t) {
  switch (v->op) {
  case AIR_IMM:
  case AIR_NOP:
  case AIR_ARG:
  case AIR_FRAME_ADDR:
  case AIR_X64_ABS_ADDR32:
  case AIR_DATA_ADDR:
  case AIR_SHORT_ADDR:
  case AIR_LADDR:
    return 1;
  case AIR_MUL:
  case AIR_UMULHI:
    return t->lat_mul;
  case AIR_SDIV:
  case AIR_UDIV:
  case AIR_SMOD:
  case AIR_UMOD:
    return t->lat_div;
  case AIR_X64_CRC32:case AIR_X64_TZCNT:case AIR_X64_BMI:
  case AIR_X64_BSR32:case AIR_X64_BSR64:
    return t->lat_alu + 2;
  case AIR_X64_CTZ:
    /* BSF plus conditional zero repair in the baseline x86-64 lowering. */
    return t->lat_alu + 3;
  case AIR_LOAD:
  case AIR_SEG_LOAD:
  case AIR_X64_SEG_LOAD:
  case AIR_X64_ATOMIC_LOAD:
  case AIR_MEMCMP_SMALL:
    return t->lat_load;
  case AIR_FADD:
  case AIR_FSUB:
  case AIR_FCMP:
  case AIR_FNEG:
  case AIR_FABS:
  case AIR_FCONVERT:
  case AIR_I2F:
  case AIR_U2F:
  case AIR_F2I:
  case AIR_F2U:
  case AIR_BITCAST_I2F:
  case AIR_BITCAST_F2I:
    return t->lat_fadd;
  case AIR_FMUL:
    return t->lat_fmul;
  case AIR_FDIV:
  case AIR_FSQRT:
    return t->lat_fdiv;
  case AIR_CALL:
  case AIR_ATOMIC_RMW:
  case AIR_ATOMIC_CAS:
  case AIR_X64_ATOMIC_EXCHANGE:
  case AIR_BITOP:
    return t->lat_load + 2;
  default:
    return t->lat_alu;
  }
}

/* Per-opcode latency from the target's cost table when present, else the
 * scalar class model. The table hit stays inline so the common case avoids
 * the large class switch entirely. */
static inline unsigned op_latency(const AirValue *v, const AirSchedTarget *t) {
  unsigned agner = t->op_costs ? t->op_costs[v->op].lat : 0;
  return agner ? agner : op_latency_class(v, t);
}

static unsigned op_unit_class(const AirValue *v) {
  switch (v->op) {
  case AIR_LOAD:
  case AIR_STORE:
  case AIR_SEG_LOAD:
  case AIR_X64_SEG_LOAD:
  case AIR_X64_SEG_STORE:
  case AIR_X64_ATOMIC_LOAD:
  case AIR_MEMCPY_SMALL:
  case AIR_MEMSET_SMALL:
  case AIR_MEMCMP_SMALL:
  case AIR_ATOMIC_RMW:
  case AIR_ATOMIC_CAS:
  case AIR_X64_ATOMIC_EXCHANGE:
  case AIR_BITOP:
  case AIR_V128_BIN_MEM:
  case AIR_V128_LANE_MEM:
  case AIR_V256_LANE_MEM:
  case AIR_X64_V256_CMP:
#if AIR_EXPERIMENTAL_E2K_PACKED
  case AIR_V128_ARITH_MEM:
#endif
    return UNIT_MEM;
  case AIR_V128_FMA_ACCUM_MEM: return UNIT_MEM;
  case AIR_FADD:
  case AIR_FSUB:
  case AIR_FMUL:
  case AIR_FDIV:
  case AIR_FNEG:
  case AIR_FABS:
  case AIR_FSQRT:
  case AIR_FCMP:
  case AIR_I2F:
  case AIR_U2F:
  case AIR_F2I:
  case AIR_F2U:
  case AIR_BITCAST_I2F:
  case AIR_BITCAST_F2I:
  case AIR_FCONVERT:
    return UNIT_FP;
  default:
    return UNIT_ALU;
  }
}

static unsigned op_unit(const AirValue *v, const AirSchedTarget *t) {
  return air_sched_op_unit(t, v->op, op_unit_class(v));
}

static uint8_t value_reg_class(const AirValue *v, int is_live) {
  if (!is_live) return RC_NONE;
  switch (v->op) {
  case AIR_NOP:
  case AIR_IMM:
  case AIR_STORE:
  case AIR_VSET:
  case AIR_MEMCPY_SMALL:
  case AIR_MEMSET_SMALL:
  case AIR_BOUNDS_CHECK:
  case AIR_WASM_LONGJMP:
  case AIR_WASM_AOT_YIELD:
    return RC_NONE;
  default:
    return air_is_float_type(v->type) ? RC_FPR : RC_GPR;
  }
}

/* Sound frame-slot disambiguation & trap-speculation rule:
 *   - Direct AIR_FRAME_ADDR loads/stores with valid byte widths (1, 2, 4, 8)
 *     target guaranteed-valid private stack slots; non-overlapping [off, off+w)
 *     ranges cannot alias, and direct frame loads cannot fault so they may
 *     speculate across MEM_TRAP (div/mod) unless store-aliased.
 *   - Any non-frame load (arbitrary pointer or AIR_MEMCMP_SMALL) may fault and
 *     conservatively aliases all memory accesses; it MUST stay ordered relative
 *     to MEM_TRAP in both directions so signal/try fault identity is preserved. */
typedef struct {
  unsigned node;
  uint32_t tbaa_tag; /* scalar source class separate from legacy frame/root facts */
  uint8_t is_frame;
  uint8_t width;
  int64_t off;
  AirAaAccess acc; /* root/offset facts; only filled when AirAaFacts exist */
} MemAccess;

static MemAccess make_mem_access(const AirFunction *f, const AirAaFacts *aa,
                                 unsigned global_idx, unsigned local_idx) {
  MemAccess m = {.node=local_idx};
  const AirValue *v=&f->v[global_idx];
  if(aa&&(v->op==AIR_LOAD||v->op==AIR_STORE)){
    unsigned width=(unsigned)v->aux&15u;
    if((v->imm&AIR_AA_C_SCALAR_TAG)&&
       (width==1||width==2||width==4||width==8))m.tbaa_tag=(uint32_t)v->imm;
  }
  AirFrameRange range;
  int is_frame = air_aa_mem_range(f, global_idx, &range) ||
                 air_aa_v128_frame_access_ex(aa, f, global_idx, &range);
  if (is_frame) {
    m.is_frame = 1;
    m.width = (uint8_t)range.width;
    m.off = range.offset;
  }
  /* Populate AirAaAccess when AirAaFacts exist: covers frame ranges,
   * restrict-rooted scalar/wide accesses, private-frame disambiguation, and
   * wide ops (V128_LOAD/STORE/BIN_RR, MEMSET_SMALL) under VECTOR_AA. */
  if (aa && (is_frame || (f->x64_opt_flags & AIR_X64_OPT_VECTOR_AA) ||
             v->op == AIR_LOAD || v->op == AIR_STORE)) {
    if (air_aa_access(aa, f, global_idx, &m.acc) && !m.is_frame &&
        m.acc.frame.known &&
        (v->op == AIR_V128_LOAD || v->op == AIR_V128_STORE ||
         v->op == AIR_V128_BIN_RR || v->op == AIR_MEMSET_SMALL)) {
      m.is_frame = 1;
      m.width = (uint8_t)m.acc.frame.width;
      m.off = m.acc.frame.offset;
    }
  }
  return m;
}

static int mem_may_alias(const AirAaFacts *aa, const MemAccess *a,
                         const MemAccess *b) {
  if (aa) return air_aa_access_may_alias(aa, &a->acc, &b->acc);
  return air_aa_may_alias((AirFrameRange){a->off, a->width, a->is_frame},
                          (AirFrameRange){b->off, b->width, b->is_frame});
}

/* Proven same/overlapping memory location (exact RAW/WAW hazard) vs uncertain
 * may-alias sequencing edge (Open64-style OoO priority latency separation). */
static int mem_must_alias(const AirAaFacts *aa, const MemAccess *a,
                          const MemAccess *b) {
  if (a->is_frame && b->is_frame)
    return air_aa_ranges_overlap((AirFrameRange){a->off, a->width, 1},
                                 (AirFrameRange){b->off, b->width, 1});
  if (aa) return air_aa_access_same_location(aa, &a->acc, &b->acc);
  return 0;
}

/* Count dependence edges dropped only because AirAaFacts proved the pair
 * disjoint; frame-range drops keep their historical (uncounted) path. */
static int mem_may_alias_counted(const AirAaFacts *aa, const MemAccess *a,
                                 const MemAccess *b, AirSchedStats *stats) {
  int may = mem_may_alias(aa, a, b);
  if (aa && !may && stats) {
    if (air_aa_type_disjoint(a->tbaa_tag, b->tbaa_tag)) {
      AirAaAccess x = a->acc, y = b->acc;
      x.type_tag = y.type_tag = 0;
      if (air_aa_access_may_alias(aa, &x, &y)) stats->tbaa_edges_skipped++;
    }
    stats->aa_edges_skipped++;
  }
  return may;
}

/* Precompute block-local last_use[gid - b->start] once in O(len) so windows
 * never rescan [win_hi, b->end). Stores max(consumer_gid + 1), or b->end + 1
 * if consumed by b->result, or 0 if unused.
 * Note: air_arity(AIR_CALL) == 0 because AirCall holds callee/args/vargc_val,
 * so AIR_CALL is handled in an exclusive branch; AirSwitch/AirSwitchCase and
 * AirRawAsm carry no AirValue indices. */
static void compute_block_last_use(const AirFunction *f, const AirBlock *b,
                                   unsigned *last_use) {
  unsigned len = b->end - b->start;
  memset(last_use, 0, len * sizeof *last_use);
  if (air_exit_has_value(b->exit) &&
      b->result >= b->start && b->result < b->end) {
    last_use[b->result - b->start] = b->end + 1;
  }
  for (unsigned gid = b->start; gid < b->end; gid++) {
    const AirValue *v = &f->v[gid];
    unsigned at = gid + 1;
    if (v->op == AIR_CALL) {
      if ((unsigned)v->aux >= f->ncalls) continue;
      const AirCall *c = &f->calls[v->aux];
      if (!c->is_short && v->a >= b->start && v->a < b->end &&
          last_use[v->a - b->start] < at)
        last_use[v->a - b->start] = at;
      if (c->arg_start <= f->ncall_args && c->nargs <= f->ncall_args - c->arg_start) {
        for (unsigned j = 0; j < c->nargs; j++) {
          unsigned op = f->call_args[c->arg_start + j].val;
          if (op >= b->start && op < b->end && last_use[op - b->start] < at)
            last_use[op - b->start] = at;
        }
      }
      if (c->has_vargc_val && c->vargc_val >= b->start && c->vargc_val < b->end &&
          last_use[c->vargc_val - b->start] < at)
        last_use[c->vargc_val - b->start] = at;
    } else {
      int ar = air_arity(v->op);
      if (ar >= 1 && v->a >= b->start && v->a < b->end &&
          last_use[v->a - b->start] < at)
        last_use[v->a - b->start] = at;
      if (ar >= 2 && v->b >= b->start && v->b < b->end &&
          last_use[v->b - b->start] < at)
        last_use[v->b - b->start] = at;
      if (ar == 3 && v->c >= b->start && v->c < b->end &&
          last_use[v->c - b->start] < at)
        last_use[v->c - b->start] = at;
    }
  }
}

/* ============================================================================
 * PART 1: O(N) Cranelift-Style Acyclic E-Graph (AEGraph) + Algebraic Rewrite
 * ============================================================================
 * Single-pass topological GVN + algebraic simplification over barrier-free
 * regions [win_lo, win_hi). Supports 32-bit and 64-bit integers and AIR_BOOL:
 *   - Constant folding (unary, binary, ICMP, SELECT, SEXT, ZEXT)
 *   - Algebraic identities, annihilators, pow2 mul->shl, shift-add/factoring
 *   - O(1) associative constant reassociation without tree-balance bloat
 *   - Intra-region GVN without AIR_IMM live-range lengthening
 *   - Strict width preservation (never collapses wider ops onto narrower kids) */
enum {
  AE_MAX_NODES = 256,
  AE_HT_SIZE = 512,
  AE_NONE = 0xffffu
};

/* Interning and rewrite probes gather children by node ID. Keep those
 * fields in an eight-byte row; source locations and large constants are
 * separate, as source is only read at extraction and immediates are conditional. */
enum { AE_OP_MASK = 0x7fffu, AE_OPAQUE = 0x8000u, AE_EXT = AIR_MAX_VALUES };
_Static_assert(AIR_OP_COUNT <= AE_OP_MASK + 1, "AEGraph opcode tag overflow");
_Static_assert(AIR_TYPE_COUNT <= 16, "AEGraph node type overflow");
_Static_assert(AIR_CC_UGE < 16, "AEGraph comparison aux overflow");

typedef struct {
  uint16_t a, b, c;
  uint16_t op_tag;        /* opcode (15 bits) and opaque flag (bit 15) */
  uint8_t type_aux;       /* low: type; high: pure aux (or 0 if opaque) */
} AeNode;
_Static_assert(sizeof(AeNode) <= 12, "AEGraph node rows must remain dense");

typedef struct {
  uint64_t imm;
  union {
    struct { int line; unsigned debug_location; } code;
    unsigned ref;        /* opaque local ID, or AE_EXT | external value ID */
  } loc;
} AePayload;

typedef struct {
  AeNode nodes[AE_MAX_NODES];
  AePayload payload[AE_MAX_NODES];
  uint16_t nnodes;
  uint16_t ht[AE_HT_SIZE];
  /* Slots actually written since the last reset, so a region clears only
   * those instead of all AE_HT_SIZE entries. */
  uint16_t ht_used[AE_MAX_NODES];
  uint16_t nht_used;
} AeGraph;

static inline const AeNode *ae_node(const AeGraph *ae, uint16_t id) {
  return &ae->nodes[id];
}

static inline const AePayload *ae_payload(const AeGraph *ae, uint16_t id) {
  return &ae->payload[id];
}

static inline uint64_t ae_imm(const AeGraph *ae, uint16_t id) {
  return ae_payload(ae, id)->imm;
}

static inline AirOp ae_op(const AeNode *n) { return (AirOp)(n->op_tag & AE_OP_MASK); }
static inline AirType ae_type(const AeNode *n) { return (AirType)(n->type_aux & 15u); }
static inline int ae_aux(const AeNode *n) { return n->type_aux >> 4; }
static inline int ae_is_opaque(const AeNode *n) { return n->op_tag & AE_OPAQUE; }
static inline int ae_is_const(const AeNode *n) { return n->op_tag == AIR_IMM; }

static inline void ae_store_pure(AeGraph *ae, uint16_t id, AirOp op, AirType ty,
                                  uint16_t a, uint16_t b, uint16_t c, int aux,
                                  uint64_t imm, int line, unsigned debug_location) {
  /* Pure aux is 0 for arithmetic, 1/2/4 for extends, or an AIR_ICMP code. */
  ae->nodes[id] = (AeNode){a, b, c, (uint16_t)op, (uint8_t)(ty | (unsigned)aux << 4)};
  ae->payload[id] = (AePayload){.imm = imm, .loc.code = {line, debug_location}};
}

static inline void ae_store_opaque(AeGraph *ae, uint16_t id,
                                    const AirValue *v, unsigned ref) {
  ae->nodes[id] = (AeNode){AE_NONE, AE_NONE, AE_NONE,
                           (uint16_t)((unsigned)v->op | AE_OPAQUE), (uint8_t)v->type};
  ae->payload[id].loc.ref = ref;
}

static inline unsigned ae_type_width(AirType t) {
  switch (t) {
  case AIR_I32: case AIR_U32: return 32u;
  case AIR_I64: case AIR_U64: return 64u;
  case AIR_BOOL: return 1u;
  default: return 0u;
  }
}

/* Narrow integer identities have their own admission domain. Do not feed
 * these widths to the general e-graph rules: several of those folds are
 * intentionally 32/64-bit, including comparisons and constant extension. */
static inline unsigned ae_narrow_width(AirType t) {
  unsigned w = air_int_width(t);
  return w == 8u || w == 16u ? w : 0u;
}

static inline uint64_t ae_width_mask(unsigned w) {
  return w == 64u ? UINT64_MAX : (w == 32u ? 0xffffffffULL : 1ULL);
}

static inline int ae_is_comm(AirOp op, int aux) {
  if (op == AIR_ADD || op == AIR_MUL || op == AIR_AND ||
      op == AIR_OR || op == AIR_XOR)
    return 1;
  if (op == AIR_ICMP && (aux == AIR_CC_EQ || aux == AIR_CC_NE))
    return 1;
  return 0;
}

static inline int ae_is_assoc(AirOp op) {
  return op == AIR_ADD || op == AIR_MUL || op == AIR_AND ||
         op == AIR_OR || op == AIR_XOR;
}

static inline AirCc ae_swap_icmp(AirCc cc) {
  switch (cc) {
  case AIR_CC_SLT: return AIR_CC_SGT;
  case AIR_CC_SLE: return AIR_CC_SGE;
  case AIR_CC_SGT: return AIR_CC_SLT;
  case AIR_CC_SGE: return AIR_CC_SLE;
  case AIR_CC_ULT: return AIR_CC_UGT;
  case AIR_CC_ULE: return AIR_CC_UGE;
  case AIR_CC_UGT: return AIR_CC_ULT;
  case AIR_CC_UGE: return AIR_CC_ULE;
  default: return cc;
  }
}

static int ae_is_pure_rewritable(const AirValue *v) {
  if (air_is_float_type(v->type)) return 0;
  if (ae_narrow_width(v->type)) {
    switch (v->op) {
    case AIR_IMM: case AIR_COPY:
    case AIR_ADD: case AIR_SUB: case AIR_MUL:
    case AIR_AND: case AIR_OR: case AIR_XOR:
      return v->aux == 0;
    default: return 0;
    }
  }
  if (!ae_type_width(v->type)) return 0;
  switch (v->op) {
  case AIR_IMM:
  case AIR_COPY:
  case AIR_NEG:
  case AIR_BNOT:
  case AIR_ZERO:
  case AIR_ADD:
  case AIR_SUB:
  case AIR_MUL:
  case AIR_AND:
  case AIR_OR:
  case AIR_XOR:
  case AIR_SHL:
  case AIR_SHR:
  case AIR_SAR:
  case AIR_SELECT:
    return v->aux == 0;
  case AIR_SEXT:
  case AIR_ZEXT:
    return v->aux == 1 || v->aux == 2 || v->aux == 4;
  case AIR_ICMP:
    return (unsigned)v->aux <= AIR_CC_UGE;
  default:
    return 0;
  }
}

static inline uint32_t ae_child_key(const AeGraph *ae, uint16_t id) {
  if (id == AE_NONE) return 0xdeadbeefU;
  const AeNode *n = ae_node(ae, id);
  if (ae_is_const(n)) {
    uint64_t x = ae_imm(ae, id) ^ ((uint64_t)ae_type(n) * 0x9e3779b97f4a7c15ULL);
    return (uint32_t)(x ^ (x >> 32)) | 0x80000000U;
  }
  return (uint32_t)id;
}

static inline int ae_child_eq(const AeGraph *ae, uint16_t x, uint16_t y) {
  if (x == y) return 1;
  if (x == AE_NONE || y == AE_NONE) return 0;
  const AeNode *nx = ae_node(ae, x), *ny = ae_node(ae, y);
  return ae_is_const(nx) && ae_is_const(ny) &&
         ae_type(nx) == ae_type(ny) && ae_imm(ae, x) == ae_imm(ae, y);
}

static uint32_t ae_hash(const AeGraph *ae, AirOp op, AirType type,
                        uint16_t a, uint16_t b, uint16_t c, int aux) {
  uint64_t h = (uint64_t)op * 0x9e3779b97f4a7c15ULL;
  h ^= (uint64_t)type * 0xbf58476d1ce4e5b9ULL;
  h ^= ((uint64_t)ae_child_key(ae, a) << 32) | ae_child_key(ae, b);
  h ^= ((uint64_t)ae_child_key(ae, c) * 0x94d049bb133111ebULL) ^ (uint64_t)(uint32_t)aux;
  h ^= h >> 30;
  h *= 0xbf58476d1ce4e5b9ULL;
  h ^= h >> 27;
  return (uint32_t)h;
}

static uint16_t ae_make_const(AeGraph *ae, AirType type, uint64_t val, int line) {
  if (ae->nnodes >= AE_MAX_NODES) return AE_NONE;
  uint16_t id = ae->nnodes++;
  ae_store_pure(ae, id, AIR_IMM, type, AE_NONE, AE_NONE, AE_NONE, 0, val, line, 0);
  return id;
}

static uint16_t ae_intern(AeGraph *ae, AirOp op, AirType type,
                          uint16_t a, uint16_t b, uint16_t c,
                          int aux, uint64_t imm, int line,
                          unsigned debug_location, int *gvn_hit) {
  if (gvn_hit) *gvn_hit = 0;
  if (op == AIR_IMM && aux == 0) {
    if (ae->nnodes >= AE_MAX_NODES) return AE_NONE;
    uint16_t id = ae->nnodes++;
    ae_store_pure(ae, id, AIR_IMM, type, AE_NONE, AE_NONE, AE_NONE,
                  0, imm, line, debug_location);
    return id;
  }
  if (ae_is_comm(op, aux) && a != AE_NONE && b != AE_NONE) {
    int ac = ae_is_const(ae_node(ae, a)), bc = ae_is_const(ae_node(ae, b));
    if ((ac && !bc) || (ac == bc && a > b)) {
      uint16_t t = a; a = b; b = t;
    }
  }
  uint32_t slot = ae_hash(ae, op, type, a, b, c, aux) & (AE_HT_SIZE - 1u);
  for (unsigned probe = 0; probe < AE_HT_SIZE; probe++) {
    uint16_t idx = ae->ht[slot];
    if (idx == AE_NONE) break;
    const AeNode *n = ae_node(ae, idx);
    if (!ae_is_opaque(n) && !ae_is_const(n) && ae_op(n) == op && ae_type(n) == type &&
        ae_aux(n) == aux && ae_imm(ae, idx) == imm &&
        ae_child_eq(ae, n->a, a) && ae_child_eq(ae, n->b, b) &&
        ae_child_eq(ae, n->c, c)) {
      if (gvn_hit) *gvn_hit = 1;
      return idx;
    }
    slot = (slot + 1u) & (AE_HT_SIZE - 1u);
  }
  if (ae->nnodes >= AE_MAX_NODES) return AE_NONE;
  uint16_t id = ae->nnodes++;
  ae_store_pure(ae, id, op, type, a, b, c, aux, imm, line, debug_location);
  ae->ht[slot] = id;
  ae->ht_used[ae->nht_used++] = (uint16_t)slot;
  return id;
}

static int ae_fits_i32_u32(AirType ty, uint64_t val) {
  if (ty == AIR_U32) return (val & ~0xffffffffULL) == 0ULL;
  if (ty == AIR_I32) {
    uint64_t se = (uint64_t)(int64_t)(int32_t)(uint32_t)val;
    return val == se || (val & ~0xffffffffULL) == 0ULL;
  }
  return 1;
}

static int ae_fold_bin_typed(AirOp op, AirType ty, uint64_t av, uint64_t bv,
                             uint64_t *out) {
  unsigned w = ae_type_width(ty);
  if (w == 64u)
    return air_eval_bin_width(op, 64u, av, bv, 1, out);
  if (w == 32u) {
    if (!ae_fits_i32_u32(ty, av) || !ae_fits_i32_u32(ty, bv)) return 0;
    uint64_t r = 0;
    if (!air_eval_bin_width(op, 32u, av, bv, 1, &r)) return 0;
    if (ty == AIR_I32 && (r & 0x80000000ULL)) r |= ~0xffffffffULL;
    *out = r;
    return 1;
  }
  return 0;
}

/* Only called once the scheduler has matched nested adds with constant
 * RHS terms and checked the shared value width. Other associative ops
 * keep their existing dispatch. */
static inline int ae_fold_nested_add(AirType ty, uint64_t first, uint64_t second,
                                     uint64_t *result) {
  (void)ty; (void)first; (void)second; (void)result;
#define AIR_INTEGER_ADD_CONST_REASSOC
#if defined(AIR_USE_GENERATED_REWRITE_RULES) && AIR_USE_GENERATED_REWRITE_RULES
#include <air/rules/rewrite_expr.inc>
#else
#include "air/bootstrap/rewrite_expr.inc"
#endif
#undef AIR_INTEGER_ADD_CONST_REASSOC
  return 0;
}

/* Extension hoisting. Each generated proof admits only a common nonzero
 * byte width that fits in the matched word; the e-graph consumer matches
 * the two same-kind extensions and rebuilds one extension of the bitwise
 * op on their sources. */
static inline int ae_zext_and_pair(unsigned width, unsigned lhs_bytes,
                                   unsigned rhs_bytes, unsigned *bytes) {
  (void)width; (void)lhs_bytes; (void)rhs_bytes; (void)bytes;
#define AIR_INTEGER_ZEXT_AND_PAIR
#if defined(AIR_USE_GENERATED_REWRITE_RULES) && AIR_USE_GENERATED_REWRITE_RULES
#include <air/rules/rewrite_expr.inc>
#else
#include "air/bootstrap/rewrite_expr.inc"
#endif
#undef AIR_INTEGER_ZEXT_AND_PAIR
  return 0;
}

static inline int ae_zext_or_pair(unsigned width, unsigned lhs_bytes,
                                  unsigned rhs_bytes, unsigned *bytes) {
  (void)width; (void)lhs_bytes; (void)rhs_bytes; (void)bytes;
#define AIR_INTEGER_ZEXT_OR_PAIR
#if defined(AIR_USE_GENERATED_REWRITE_RULES) && AIR_USE_GENERATED_REWRITE_RULES
#include <air/rules/rewrite_expr.inc>
#else
#include "air/bootstrap/rewrite_expr.inc"
#endif
#undef AIR_INTEGER_ZEXT_OR_PAIR
  return 0;
}

static inline int ae_zext_xor_pair(unsigned width, unsigned lhs_bytes,
                                   unsigned rhs_bytes, unsigned *bytes) {
  (void)width; (void)lhs_bytes; (void)rhs_bytes; (void)bytes;
#define AIR_INTEGER_ZEXT_XOR_PAIR
#if defined(AIR_USE_GENERATED_REWRITE_RULES) && AIR_USE_GENERATED_REWRITE_RULES
#include <air/rules/rewrite_expr.inc>
#else
#include "air/bootstrap/rewrite_expr.inc"
#endif
#undef AIR_INTEGER_ZEXT_XOR_PAIR
  return 0;
}

static inline int ae_sext_and_pair(unsigned width, unsigned lhs_bytes,
                                   unsigned rhs_bytes, unsigned *bytes) {
  (void)width; (void)lhs_bytes; (void)rhs_bytes; (void)bytes;
#define AIR_INTEGER_SEXT_AND_PAIR
#if defined(AIR_USE_GENERATED_REWRITE_RULES) && AIR_USE_GENERATED_REWRITE_RULES
#include <air/rules/rewrite_expr.inc>
#else
#include "air/bootstrap/rewrite_expr.inc"
#endif
#undef AIR_INTEGER_SEXT_AND_PAIR
  return 0;
}

static inline int ae_sext_or_pair(unsigned width, unsigned lhs_bytes,
                                  unsigned rhs_bytes, unsigned *bytes) {
  (void)width; (void)lhs_bytes; (void)rhs_bytes; (void)bytes;
#define AIR_INTEGER_SEXT_OR_PAIR
#if defined(AIR_USE_GENERATED_REWRITE_RULES) && AIR_USE_GENERATED_REWRITE_RULES
#include <air/rules/rewrite_expr.inc>
#else
#include "air/bootstrap/rewrite_expr.inc"
#endif
#undef AIR_INTEGER_SEXT_OR_PAIR
  return 0;
}

static inline int ae_sext_xor_pair(unsigned width, unsigned lhs_bytes,
                                   unsigned rhs_bytes, unsigned *bytes) {
  (void)width; (void)lhs_bytes; (void)rhs_bytes; (void)bytes;
#define AIR_INTEGER_SEXT_XOR_PAIR
#if defined(AIR_USE_GENERATED_REWRITE_RULES) && AIR_USE_GENERATED_REWRITE_RULES
#include <air/rules/rewrite_expr.inc>
#else
#include "air/bootstrap/rewrite_expr.inc"
#endif
#undef AIR_INTEGER_SEXT_XOR_PAIR
  return 0;
}

static inline int ae_truncating_zext_sext(unsigned width, unsigned inner_bytes,
                                          unsigned outer_bytes) {
  (void)width; (void)inner_bytes; (void)outer_bytes;
#define AIR_INTEGER_TRUNCATING_ZEXT_SEXT
#if defined(AIR_USE_GENERATED_REWRITE_RULES) && AIR_USE_GENERATED_REWRITE_RULES
#include <air/rules/rewrite_expr.inc>
#else
#include "air/bootstrap/rewrite_expr.inc"
#endif
#undef AIR_INTEGER_TRUNCATING_ZEXT_SEXT
  return 0;
}

static inline int ae_truncating_sext_zext(unsigned width, unsigned inner_bytes,
                                          unsigned outer_bytes) {
  (void)width; (void)inner_bytes; (void)outer_bytes;
#define AIR_INTEGER_TRUNCATING_SEXT_ZEXT
#if defined(AIR_USE_GENERATED_REWRITE_RULES) && AIR_USE_GENERATED_REWRITE_RULES
#include <air/rules/rewrite_expr.inc>
#else
#include "air/bootstrap/rewrite_expr.inc"
#endif
#undef AIR_INTEGER_TRUNCATING_SEXT_ZEXT
  return 0;
}

static inline int ae_boolean_extension(unsigned width, unsigned ext_bytes) {
  (void)width; (void)ext_bytes;
#define AIR_INTEGER_BOOLEAN_EXT
#if defined(AIR_USE_GENERATED_REWRITE_RULES) && AIR_USE_GENERATED_REWRITE_RULES
#include <air/rules/rewrite_expr.inc>
#else
#include "air/bootstrap/rewrite_expr.inc"
#endif
#undef AIR_INTEGER_BOOLEAN_EXT
  return 0;
}

/* Canonical narrow facts for the structural comparison proof. A node is
 * canonical at `bytes` bytes when extending it to that width changes
 * nothing: a zero fill above the width for ZEXT, or a full sign fill with
 * the sign bit itself set for SEXT. Bounded producer walk; a miss is
 * conservative. */
/* Unified Known-Bits query over the AEGraph, sharing the exact same
 * AirKnownBits transfer functions as block_ir.h / canonicalize.h. */
static AirKnownBits ae_known_bits(const AeGraph *ae, uint16_t id, unsigned depth) {
  if (id == AE_NONE) return air_kb_unknown();
  const AeNode *n = ae_node(ae, id);
  if (ae_is_const(n)) return air_kb_const(ae_imm(ae, id));
  if (ae_is_opaque(n)) return air_kb_unknown();
  AirOp op = ae_op(n);
  if (op == AIR_ICMP || op == AIR_FCMP || op == AIR_ZERO || ae_type(n) == AIR_BOOL)
    return air_kb_bool();
  /* The shared shift transfers below model a 64-bit lane (including a
   * six-bit count). Do not manufacture high-bit facts for a 32-bit shift
   * by looking at bit 63 instead of the true sign bit. */
  if ((op == AIR_SHL || op == AIR_SHR || op == AIR_SAR) &&
      ae_type_width(ae_type(n)) != 64u)
    return air_kb_unknown();
  if (!depth) {
    if (op == AIR_ZEXT && (ae_aux(n) == 1 || ae_aux(n) == 2 || ae_aux(n) == 4))
      return air_kb_zext(air_kb_unknown(), (unsigned)ae_aux(n));
    if (op == AIR_SEXT && (ae_aux(n) == 1 || ae_aux(n) == 2 || ae_aux(n) == 4))
      return air_kb_sext(air_kb_unknown(), (unsigned)ae_aux(n));
    if (op == AIR_SHR && n->b != AE_NONE && ae_is_const(ae_node(ae, n->b)))
      return air_kb_shr_imm(air_kb_unknown(), (unsigned)ae_imm(ae, n->b));
    if (op == AIR_SAR && n->b != AE_NONE && ae_is_const(ae_node(ae, n->b)))
      return air_kb_sar_imm(air_kb_unknown(), (unsigned)ae_imm(ae, n->b));
    return air_kb_unknown();
  }
  switch (op) {
  case AIR_COPY:
    /* A truncation or sign-changing widening is not a bitwise identity. */
    if (n->a == AE_NONE || ae_type_width(ae_type(n)) !=
                           ae_type_width(ae_type(ae_node(ae, n->a))))
      return air_kb_unknown();
    return ae_known_bits(ae, n->a, depth - 1u);
  case AIR_ZEXT:
    if (n->a != AE_NONE && (ae_aux(n) == 1 || ae_aux(n) == 2 || ae_aux(n) == 4))
      return air_kb_zext(ae_known_bits(ae, n->a, depth - 1u), (unsigned)ae_aux(n));
    return air_kb_unknown();
  case AIR_SEXT:
    if (n->a != AE_NONE && (ae_aux(n) == 1 || ae_aux(n) == 2 || ae_aux(n) == 4))
      return air_kb_sext(ae_known_bits(ae, n->a, depth - 1u), (unsigned)ae_aux(n));
    return air_kb_unknown();
  case AIR_BNOT:
    return n->a != AE_NONE ? air_kb_bnot(ae_known_bits(ae, n->a, depth - 1u))
                           : air_kb_unknown();
  case AIR_AND:
    return (n->a != AE_NONE && n->b != AE_NONE)
               ? air_kb_and(ae_known_bits(ae, n->a, depth - 1u),
                            ae_known_bits(ae, n->b, depth - 1u))
               : air_kb_unknown();
  case AIR_OR:
    return (n->a != AE_NONE && n->b != AE_NONE)
               ? air_kb_or(ae_known_bits(ae, n->a, depth - 1u),
                           ae_known_bits(ae, n->b, depth - 1u))
               : air_kb_unknown();
  case AIR_XOR:
    return (n->a != AE_NONE && n->b != AE_NONE)
               ? air_kb_xor(ae_known_bits(ae, n->a, depth - 1u),
                            ae_known_bits(ae, n->b, depth - 1u))
               : air_kb_unknown();
  case AIR_SHL:
    if (n->a != AE_NONE && n->b != AE_NONE && ae_is_const(ae_node(ae, n->b)))
      return air_kb_shl_imm(ae_known_bits(ae, n->a, depth - 1u),
                            (unsigned)ae_imm(ae, n->b));
    return air_kb_unknown();
  case AIR_SHR:
    if (n->a != AE_NONE && n->b != AE_NONE && ae_is_const(ae_node(ae, n->b)))
      return air_kb_shr_imm(ae_known_bits(ae, n->a, depth - 1u),
                            (unsigned)ae_imm(ae, n->b));
    return air_kb_unknown();
  case AIR_SAR:
    if (n->a != AE_NONE && n->b != AE_NONE && ae_is_const(ae_node(ae, n->b)))
      return air_kb_sar_imm(ae_known_bits(ae, n->a, depth - 1u),
                            (unsigned)ae_imm(ae, n->b));
    return air_kb_unknown();
  default:
    return air_kb_unknown();
  }
}

static int ae_extension_canonical(const AeGraph *ae, uint16_t id, unsigned bytes,
                                  int sign, unsigned depth) {
  if (id == AE_NONE || !bytes || bytes > 8) return 0;
  AirKnownBits kb = ae_known_bits(ae, id, depth);
  return sign ? air_kb_is_sext(kb, bytes) : air_kb_is_zext(kb, bytes);
}

static int ae_known_bit_zero(const AeGraph *ae, uint16_t id, unsigned bit,
                             unsigned depth) {
  return air_kb_bit_zero(ae_known_bits(ae, id, depth), bit);
}

/* Mask operand of an AND with a constant, or AE_NONE. */
static uint16_t ae_and_mask(const AeGraph *ae, uint16_t id) {
  if (id == AE_NONE) return AE_NONE;
  const AeNode *n = ae_node(ae, id);
  if (ae_is_opaque(n) || ae_op(n) != AIR_AND) return AE_NONE;
  if (n->a != AE_NONE && ae_is_const(ae_node(ae, n->a))) return n->a;
  if (n->b != AE_NONE && ae_is_const(ae_node(ae, n->b))) return n->b;
  return AE_NONE;
}

/* Constant count operand of a shift, or AE_NONE. */
static uint16_t ae_shift_count(const AeGraph *ae, uint16_t id, AirOp op) {
  if (id == AE_NONE) return AE_NONE;
  const AeNode *n = ae_node(ae, id);
  if (ae_is_opaque(n) || ae_op(n) != op || n->b == AE_NONE ||
      !ae_is_const(ae_node(ae, n->b))) return AE_NONE;
  return n->b;
}

static int ae_known_nonnegative(const AeGraph *ae, uint16_t id, unsigned depth) {
  if (id == AE_NONE) return 0;
  unsigned w = ae_type_width(ae_type(ae_node(ae, id)));
  return (w == 32u || w == 64u) && ae_known_bit_zero(ae, id, w - 1u, depth);
}

/* Structural comparison fragment (e-graph context). The fragment fills both
 * source ids, the predicate to use on them and the admission decision; the
 * caller applies the edit and keeps the comparison's result type. */
static inline int ae_icmp_extension_sources(AeGraph *ae, uint16_t ca, uint16_t cb,
                                            int aux, uint16_t *lhs_source_out,
                                            uint16_t *rhs_source_out,
                                            AirCc *predicate_out) {
  uint16_t lhs_source = AE_NONE, rhs_source = AE_NONE;
  AirCc predicate = AIR_CC_EQ;
  unsigned matched = 0;
  (void)lhs_source; (void)rhs_source; (void)predicate; (void)matched;
#define AIR_INTEGER_ICMP_EXTENSION_PAIR
#if defined(AIR_USE_GENERATED_REWRITE_RULES) && AIR_USE_GENERATED_REWRITE_RULES
#include <air/rules/rewrite_expr.inc>
#else
#include "air/bootstrap/rewrite_expr.inc"
#endif
#undef AIR_INTEGER_ICMP_EXTENSION_PAIR
  if (!matched) return 0;
  *lhs_source_out = lhs_source;
  *rhs_source_out = rhs_source;
  *predicate_out = predicate;
  return 1;
}

/* Structural comparison through an extension pair. Each fragment returns both
 * source ids, the predicate to use on them and the narrow AIR type it proved;
 * the caller applies the edit and keeps the comparison's result type. */
static inline int ae_zext_compare_sources(AeGraph *ae, uint16_t ca, uint16_t cb,
                                          int aux, uint16_t *lhs_source_out,
                                          uint16_t *rhs_source_out,
                                          AirCc *predicate_out,
                                          AirType *narrow_out) {
  uint16_t lhs_source = AE_NONE, rhs_source = AE_NONE;
  AirCc predicate = AIR_CC_EQ;
  AirType narrow = AIR_I64;
  unsigned matched = 0;
  (void)lhs_source; (void)rhs_source; (void)predicate; (void)narrow; (void)matched;
#define AIR_INTEGER_ZEXT_COMPARE_SOURCES
#if defined(AIR_USE_GENERATED_REWRITE_RULES) && AIR_USE_GENERATED_REWRITE_RULES
#include <air/rules/rewrite_expr.inc>
#else
#include "air/bootstrap/rewrite_expr.inc"
#endif
#undef AIR_INTEGER_ZEXT_COMPARE_SOURCES
  if (!matched) return 0;
  *lhs_source_out = lhs_source;
  *rhs_source_out = rhs_source;
  *predicate_out = predicate;
  *narrow_out = narrow;
  return 1;
}

static inline int ae_sext_compare_sources(AeGraph *ae, uint16_t ca, uint16_t cb,
                                          int aux, uint16_t *lhs_source_out,
                                          uint16_t *rhs_source_out,
                                          AirCc *predicate_out,
                                          AirType *narrow_out) {
  uint16_t lhs_source = AE_NONE, rhs_source = AE_NONE;
  AirCc predicate = AIR_CC_EQ;
  AirType narrow = AIR_I64;
  unsigned matched = 0;
  (void)lhs_source; (void)rhs_source; (void)predicate; (void)narrow; (void)matched;
#define AIR_INTEGER_SEXT_COMPARE_SOURCES
#if defined(AIR_USE_GENERATED_REWRITE_RULES) && AIR_USE_GENERATED_REWRITE_RULES
#include <air/rules/rewrite_expr.inc>
#else
#include "air/bootstrap/rewrite_expr.inc"
#endif
#undef AIR_INTEGER_SEXT_COMPARE_SOURCES
  if (!matched) return 0;
  *lhs_source_out = lhs_source;
  *rhs_source_out = rhs_source;
  *predicate_out = predicate;
  *narrow_out = narrow;
  return 1;
}

static inline int ae_masked_compare_type(unsigned width, uint64_t mask, AirCc cc,
                                         AirType *narrow, AirCc *adjusted) {
  (void)narrow; (void)adjusted;
#define AIR_INTEGER_MASKED_COMPARE_TYPE
#if defined(AIR_USE_GENERATED_REWRITE_RULES) && AIR_USE_GENERATED_REWRITE_RULES
#include <air/rules/rewrite_expr.inc>
#else
#include "air/bootstrap/rewrite_expr.inc"
#endif
#undef AIR_INTEGER_MASKED_COMPARE_TYPE
  return 0;
}

static inline int ae_mixed_extension_sources(AeGraph *ae, uint16_t ca, uint16_t cb,
                                             int aux, uint16_t *lhs_source_out,
                                             uint16_t *rhs_source_out,
                                             AirType *narrow_out) {
  uint16_t lhs_source = AE_NONE, rhs_source = AE_NONE;
  AirType narrow = AIR_I64;
  unsigned matched = 0;
  (void)lhs_source; (void)rhs_source; (void)narrow; (void)matched;
#define AIR_INTEGER_MIXED_EXTENSION_SOURCES
#if defined(AIR_USE_GENERATED_REWRITE_RULES) && AIR_USE_GENERATED_REWRITE_RULES
#include <air/rules/rewrite_expr.inc>
#else
#include "air/bootstrap/rewrite_expr.inc"
#endif
#undef AIR_INTEGER_MIXED_EXTENSION_SOURCES
  if (!matched) return 0;
  *lhs_source_out = lhs_source;
  *rhs_source_out = rhs_source;
  *narrow_out = narrow;
  return 1;
}

static inline int ae_shr_compare_type(unsigned width, uint64_t shift, AirCc cc,
                                      AirType *narrow, AirCc *adjusted) {
  (void)narrow; (void)adjusted;
#define AIR_INTEGER_SHR_COMPARE_TYPE
#if defined(AIR_USE_GENERATED_REWRITE_RULES) && AIR_USE_GENERATED_REWRITE_RULES
#include <air/rules/rewrite_expr.inc>
#else
#include "air/bootstrap/rewrite_expr.inc"
#endif
#undef AIR_INTEGER_SHR_COMPARE_TYPE
  return 0;
}

static inline int ae_sext_zext_chain_sources(AeGraph *ae, uint16_t ca, uint16_t cb,
                                             int aux, uint16_t *lhs_source_out,
                                             uint16_t *rhs_source_out,
                                             AirCc *predicate_out,
                                             AirType *narrow_out) {
  uint16_t lhs_source = AE_NONE, rhs_source = AE_NONE;
  AirCc predicate = AIR_CC_EQ;
  AirType narrow = AIR_I64;
  unsigned matched = 0;
  (void)lhs_source; (void)rhs_source; (void)predicate; (void)narrow; (void)matched;
#define AIR_INTEGER_SEXT_ZEXT_CHAIN_SOURCES
#if defined(AIR_USE_GENERATED_REWRITE_RULES) && AIR_USE_GENERATED_REWRITE_RULES
#include <air/rules/rewrite_expr.inc>
#else
#include "air/bootstrap/rewrite_expr.inc"
#endif
#undef AIR_INTEGER_SEXT_ZEXT_CHAIN_SOURCES
  if (!matched) return 0;
  *lhs_source_out = lhs_source;
  *rhs_source_out = rhs_source;
  *predicate_out = predicate;
  *narrow_out = narrow;
  return 1;
}

static inline int ae_mask_compare_or(AirType word, AirCc cc, uint64_t mask,
                                     uint64_t literal, uint64_t *or_mask,
                                     uint64_t *or_literal, AirType *narrow) {
  (void)word; (void)or_mask; (void)or_literal; (void)narrow;
#define AIR_INTEGER_MASK_COMPARE_OR
#if defined(AIR_USE_GENERATED_REWRITE_RULES) && AIR_USE_GENERATED_REWRITE_RULES
#include <air/rules/rewrite_expr.inc>
#else
#include "air/bootstrap/rewrite_expr.inc"
#endif
#undef AIR_INTEGER_MASK_COMPARE_OR
  return 0;
}

static inline int ae_mask_compare_and(AirType word, AirCc cc, uint64_t mask,
                                      uint64_t literal, uint64_t *and_mask,
                                      uint64_t *and_literal, AirType *narrow) {
  (void)word; (void)and_mask; (void)and_literal; (void)narrow;
#define AIR_INTEGER_MASK_COMPARE_AND
#if defined(AIR_USE_GENERATED_REWRITE_RULES) && AIR_USE_GENERATED_REWRITE_RULES
#include <air/rules/rewrite_expr.inc>
#else
#include "air/bootstrap/rewrite_expr.inc"
#endif
#undef AIR_INTEGER_MASK_COMPARE_AND
  return 0;
}

static inline int ae_shl_and_commutes(AirType word, unsigned shift, uint64_t mask,
                                       uint64_t literal, uint64_t *folded_mask,
                                       uint64_t *folded_literal, AirType *narrow) {
  (void)word; (void)folded_mask; (void)folded_literal; (void)narrow;
#define AIR_INTEGER_SHL_AND_MASK_COMPARE
#if defined(AIR_USE_GENERATED_REWRITE_RULES) && AIR_USE_GENERATED_REWRITE_RULES
#include <air/rules/rewrite_expr.inc>
#else
#include "air/bootstrap/rewrite_expr.inc"
#endif
#undef AIR_INTEGER_SHL_AND_MASK_COMPARE
  return 0;
}

static inline int ae_shr_mask_narrow(AirType word, unsigned shift, uint64_t mask,
                                     AirType *narrow, uint64_t *folded_mask) {
  (void)word; (void)narrow; (void)folded_mask;
#define AIR_INTEGER_SHR_MASK_NARROW
#if defined(AIR_USE_GENERATED_REWRITE_RULES) && AIR_USE_GENERATED_REWRITE_RULES
#include <air/rules/rewrite_expr.inc>
#else
#include "air/bootstrap/rewrite_expr.inc"
#endif
#undef AIR_INTEGER_SHR_MASK_NARROW
  return 0;
}

static inline int ae_shr_shl_roundtrip(unsigned width, unsigned shift,
                                      AirType *narrow, uint64_t *mask) {
  (void)narrow; (void)mask;
#define AIR_INTEGER_SHR_SHL_ROUNDTRIP
#if defined(AIR_USE_GENERATED_REWRITE_RULES) && AIR_USE_GENERATED_REWRITE_RULES
#include <air/rules/rewrite_expr.inc>
#else
#include "air/bootstrap/rewrite_expr.inc"
#endif
#undef AIR_INTEGER_SHR_SHL_ROUNDTRIP
  return 0;
}

static inline int ae_shl_shr_roundtrip(unsigned width, unsigned shift,
                                      AirType *narrow, uint64_t *mask) {
  (void)narrow; (void)mask;
#define AIR_INTEGER_SHL_SHR_ROUNDTRIP
#if defined(AIR_USE_GENERATED_REWRITE_RULES) && AIR_USE_GENERATED_REWRITE_RULES
#include <air/rules/rewrite_expr.inc>
#else
#include "air/bootstrap/rewrite_expr.inc"
#endif
#undef AIR_INTEGER_SHL_SHR_ROUNDTRIP
  return 0;
}

static inline int ae_mask_shift_chain(unsigned width, unsigned shift,
                                     uint64_t mask, AirType *narrow,
                                     uint64_t *folded) {
  (void)narrow; (void)folded;
#define AIR_INTEGER_MASK_SHIFT_CHAIN
#if defined(AIR_USE_GENERATED_REWRITE_RULES) && AIR_USE_GENERATED_REWRITE_RULES
#include <air/rules/rewrite_expr.inc>
#else
#include "air/bootstrap/rewrite_expr.inc"
#endif
#undef AIR_INTEGER_MASK_SHIFT_CHAIN
  return 0;
}

static inline int ae_add_compare_commutes(unsigned width, AirCc cc, uint64_t amount,
                                          uint64_t literal, uint64_t *adjusted) {
  (void)adjusted;
#define AIR_INTEGER_ADD_COMPARE_COMMUTE
#if defined(AIR_USE_GENERATED_REWRITE_RULES) && AIR_USE_GENERATED_REWRITE_RULES
#include <air/rules/rewrite_expr.inc>
#else
#include "air/bootstrap/rewrite_expr.inc"
#endif
#undef AIR_INTEGER_ADD_COMPARE_COMMUTE
  return 0;
}

static inline int ae_sub_compare_commutes(unsigned width, AirCc cc, uint64_t amount,
                                          uint64_t literal, uint64_t *adjusted) {
  (void)adjusted;
#define AIR_INTEGER_SUB_COMPARE_COMMUTE
#if defined(AIR_USE_GENERATED_REWRITE_RULES) && AIR_USE_GENERATED_REWRITE_RULES
#include <air/rules/rewrite_expr.inc>
#else
#include "air/bootstrap/rewrite_expr.inc"
#endif
#undef AIR_INTEGER_SUB_COMPARE_COMMUTE
  return 0;
}

static int ae_fold_icmp_typed(AirCc cc, AirType src_ty, uint64_t av, uint64_t bv,
                              uint64_t *out) {
  unsigned w = ae_type_width(src_ty);
  if (w == 64u || (w == 32u && ae_fits_i32_u32(src_ty, av) && ae_fits_i32_u32(src_ty, bv))) {
    *out = air_eval_icmp_width(cc, w, av, bv);
    return 1;
  }
  return 0;
}

static inline int ae_is_boolean_node(const AeNode *n) {
  return ae_op(n) == AIR_ICMP || ae_op(n) == AIR_FCMP || ae_op(n) == AIR_ZERO ||
         ae_type(n) == AIR_BOOL;
}

static inline int ae_same_carrier(AirType src, AirType dst) {
  return src == dst || (ae_type_width(src) == 64u && ae_type_width(dst) == 64u);
}

static uint16_t ae_simplify_and_intern(AeGraph *ae, AirOp op, AirType ty,
                                       uint16_t ca, uint16_t cb, uint16_t cc,
                                       int aux, uint64_t imm, int line,
                                       unsigned debug_location,
                                       const AirSchedTarget *t,
                                       unsigned *rewrites) {
  unsigned narrow = ae_narrow_width(ty);
  if (narrow) {
    /* The original payload must be genuinely zero/one, not just its low
     * bits: narrow values may flow into a wider opaque consumer. Require
     * the exact signedness and width of all operands, and keep every
     * conversion, shift, comparison and general arithmetic fold out of
     * this first tranche. */
    if (op == AIR_COPY && ca != AE_NONE && ae_type(ae_node(ae, ca)) == ty) {
      (*rewrites)++;
      return ca;
    }
    if (ca != AE_NONE && cb != AE_NONE &&
        ae_type(ae_node(ae, ca)) == ty && ae_type(ae_node(ae, cb)) == ty) {
      if (ae_is_comm(op, aux) && ae_is_const(ae_node(ae, ca)) &&
          !ae_is_const(ae_node(ae, cb))) {
        uint16_t tmp = ca; ca = cb; cb = tmp;
      }
      if (ae_child_eq(ae, ca, cb)) {
        AirIntegerEqualRewrite rule = air_integer_equal_rewrite(op, narrow, narrow);
        if (rule == AIR_EQUAL_LHS) {
          (*rewrites)++;
          return ca;
        }
        if (rule == AIR_EQUAL_ZERO) {
          (*rewrites)++;
          return ae_make_const(ae, ty, 0, line);
        }
        /* add_self_shift: x + x -> x << 1 is exact at every width above
         * one, including the narrow domain. */
        if (op == AIR_ADD) {
          uint16_t one = ae_make_const(ae, ty, 1, line);
          if (one != AE_NONE) {
            (*rewrites)++;
            air_rule_hit(AIR_RULE_STAT_add_self_shift);
            return ae_simplify_and_intern(ae, AIR_SHL, ty, ca, one, AE_NONE,
                                          0, 0, line, debug_location, t,
                                          rewrites);
          }
        }
      }
      if (ae_is_const(ae_node(ae, cb)) && ae_imm(ae, cb) <= 1u) {
        AirIntegerRhsRewrite rule = air_integer_rhs_rewrite(
            op, ae_imm(ae, cb), (UINT64_C(1) << narrow) - 1);
        if (rule == AIR_RHS_LHS) {
          (*rewrites)++;
          return ca;
        }
        if (rule == AIR_RHS_ZERO) {
          (*rewrites)++;
          return ae_make_const(ae, ty, 0, line);
        }
      }
    }
    int hit = 0;
    uint16_t id = ae_intern(ae, op, ty, ca, cb, cc, aux, imm, line,
                            debug_location, &hit);
    if (hit) (*rewrites)++;
    return id;
  }
  unsigned w = ae_type_width(ty);
  uint64_t mask = ae_width_mask(w);

  if (op == AIR_IMM)
    return ae_intern(ae, AIR_IMM, ty, AE_NONE, AE_NONE, AE_NONE, 0, imm, line,
                     debug_location, NULL);

  if (op == AIR_COPY) {
    if (ca != AE_NONE && ae_same_carrier(ae_type(ae_node(ae, ca)), ty)) {
      (*rewrites)++;
      return ca;
    }
    int hit = 0;
    uint16_t id = ae_intern(ae, op, ty, ca, AE_NONE, AE_NONE, 0, 0, line,
                            debug_location, &hit);
    if (hit) (*rewrites)++;
    return id;
  }

  /* Unary rules */
  if (cb == AE_NONE && cc == AE_NONE) {
    const AeNode *na = ae_node(ae, ca);
    if (ae_is_const(na)) {
      uint64_t folded = 0;
      if (op == AIR_NEG || op == AIR_BNOT) {
        if (w == 64u && air_fold_un(op, 0, ae_imm(ae, ca), &folded)) {
          (*rewrites)++;
          return ae_make_const(ae, ty, folded, line);
        }
        if (w == 32u && ae_fits_i32_u32(ty, ae_imm(ae, ca))) {
          uint32_t u = (uint32_t)ae_imm(ae, ca);
          uint64_t r = op == AIR_NEG ? (uint32_t)(0u - u) : (uint32_t)(~u);
          if (ty == AIR_I32 && (r & 0x80000000ULL)) r |= ~0xffffffffULL;
          (*rewrites)++;
          return ae_make_const(ae, ty, r, line);
        }
      } else if (op == AIR_ZERO) {
        unsigned sw = ae_type_width(ae_type(na));
        if (sw == 64u || (sw == 32u && ae_fits_i32_u32(ae_type(na), ae_imm(ae, ca)))) {
          uint64_t v_masked = ae_imm(ae, ca) & ae_width_mask(sw);
          (*rewrites)++;
          return ae_make_const(ae, ty, v_masked == 0 ? 1ULL : 0ULL, line);
        }
      } else if ((op == AIR_SEXT || op == AIR_ZEXT) &&
                 air_fold_un(op, aux, ae_imm(ae, ca), &folded)) {
        /* Same typed-constant discipline as NEG/BNOT above: a folded
         * extension is only a constant of this type when the result is
         * canonical for its width. */
        if (w == 64u) {
          (*rewrites)++;
          return ae_make_const(ae, ty, folded, line);
        }
        if (w == 32u) {
          uint32_t u = (uint32_t)folded;
          uint64_t r = u;
          if (ty == AIR_I32 && (u & 0x80000000u)) r |= ~0xffffffffULL;
          if (ae_fits_i32_u32(ty, r)) {
            (*rewrites)++;
            return ae_make_const(ae, ty, r, line);
          }
        }
      }
    }
    if ((op == AIR_NEG || op == AIR_BNOT) && !ae_is_opaque(na) && ae_op(na) == op &&
        ae_type(na) == ty && na->a != AE_NONE &&
        ae_same_carrier(ae_type(ae_node(ae, na->a)), ty)) {
      (*rewrites)++;
      return na->a;
    }
    if ((op == AIR_SEXT || op == AIR_ZEXT) && !ae_is_opaque(na) && ae_type(na) == ty) {
      if (ae_op(na) == op && na->a != AE_NONE) {
        (*rewrites)++;
        /* An equal or wider outer extension keeps the bits of the inner
         * result. A narrower one must instead extend the original low bits. */
        if (aux >= ae_aux(na)) return ca;
        return ae_simplify_and_intern(ae, op, ty, na->a, AE_NONE, AE_NONE,
                                      aux, 0, line, debug_location, t, rewrites);
      }
      if (op == AIR_SEXT && ae_op(na) == AIR_ZEXT && ae_aux(na) < aux &&
          na->a != AE_NONE) {
        (*rewrites)++;
        return ca;
      }
      /* Truncation composition across kinds: a narrower outer extension
       * only observes bytes the inner one already fixed. */
      if (((op == AIR_ZEXT && ae_op(na) == AIR_SEXT) ||
           (op == AIR_SEXT && ae_op(na) == AIR_ZEXT)) && na->a != AE_NONE) {
        unsigned inner = (unsigned)ae_aux(na), outer = (unsigned)aux;
        int truncating = op == AIR_ZEXT ? ae_truncating_zext_sext(w, inner, outer)
                                        : ae_truncating_sext_zext(w, inner, outer);
        if (truncating) {
          (*rewrites)++;
          return ae_simplify_and_intern(ae, op, ty, na->a, AE_NONE, AE_NONE,
                                        aux, 0, line, debug_location, t, rewrites);
        }
      }
      if (op == AIR_ZEXT && ae_is_boolean_node(na)) {
        (*rewrites)++;
        return ca;
      }
      if (op == AIR_SEXT && ae_is_boolean_node(na) && ae_boolean_extension(w, (unsigned)aux)) {
        (*rewrites)++;
        return ca;
      }
    }
    int hit = 0;
    uint16_t id = ae_intern(ae, op, ty, ca, AE_NONE, AE_NONE, aux, 0, line,
                            debug_location, &hit);
    if (hit) (*rewrites)++;
    return id;
  }

  /* Ternary SELECT rules */
  if (op == AIR_SELECT) {
    const AeNode *nc = ae_node(ae, ca);
    const AeNode *nt = ae_node(ae, cb);
    const AeNode *nf = ae_node(ae, cc);
    if (ae_is_const(nc)) {
      uint16_t picked = ae_imm(ae, ca) ? cb : cc;
      if (ae_same_carrier(ae_type(ae_node(ae, picked)), ty)) {
        (*rewrites)++;
        return picked;
      }
    }
    if (ae_child_eq(ae, cb, cc) && ae_same_carrier(ae_type(nt), ty)) {
      (*rewrites)++;
      return cb;
    }
    if (ae_is_const(nt) && ae_is_const(nf) && ae_imm(ae, cb) == 1ULL &&
        ae_imm(ae, cc) == 0ULL && ae_is_boolean_node(nc) && ae_type(nc) == ty) {
      (*rewrites)++;
      return ca;
    }
    if (!ae_is_opaque(nc) && ae_op(nc) == AIR_ZERO && nc->a != AE_NONE &&
        ae_type_width(ae_type(ae_node(ae, nc->a))) == ae_type_width(ae_type(nc))) {
      (*rewrites)++;
      return ae_simplify_and_intern(ae, AIR_SELECT, ty, nc->a, cc, cb, 0, 0,
                                    line, debug_location, t, rewrites);
    }
    int hit = 0;
    uint16_t id = ae_intern(ae, op, ty, ca, cb, cc, aux, 0, line,
                            debug_location, &hit);
    if (hit) (*rewrites)++;
    return id;
  }

  /* Binary rules */
  const AeNode *na = ae_node(ae, ca), *nb = ae_node(ae, cb);
  unsigned aw = ae_type_width(ae_type(na)), bw = ae_type_width(ae_type(nb));

  /* Both constant */
  if (ae_is_const(na) && ae_is_const(nb)) {
    uint64_t folded = 0;
    if (op == AIR_ICMP) {
      if (ae_type(na) == ae_type(nb) &&
          ae_fold_icmp_typed((AirCc)aux, ae_type(na), ae_imm(ae, ca), ae_imm(ae, cb),
                             &folded)) {
        (*rewrites)++;
        return ae_make_const(ae, ty, folded, line);
      }
    } else if (aw == w && bw == w &&
               ae_fold_bin_typed(op, ty, ae_imm(ae, ca), ae_imm(ae, cb), &folded)) {
      (*rewrites)++;
      return ae_make_const(ae, ty, folded, line);
    }
  }

  /* Same-operand identities */
  if (ae_child_eq(ae, ca, cb)) {
    switch (air_integer_equal_rewrite(op, aw, w)) {
    case AIR_EQUAL_LHS:
      if (ae_same_carrier(ae_type(na), ty)) {
        (*rewrites)++;
        return ca;
      }
      break;
    case AIR_EQUAL_ZERO:
      (*rewrites)++;
      return ae_make_const(ae, ty, 0, line);
    case AIR_EQUAL_NO_RULE: break;
    }
    if (op == AIR_ICMP) {
      AirCc acc = (AirCc)aux;
      uint64_t res = (acc == AIR_CC_EQ || acc == AIR_CC_SLE ||
                      acc == AIR_CC_SGE || acc == AIR_CC_ULE ||
                      acc == AIR_CC_UGE) ? 1ULL : 0ULL;
      (*rewrites)++;
      return ae_make_const(ae, ty, res, line);
    }
  }

  /* Extension is a bitwise homomorphism: two same-kind extensions at one
   * byte width under a bitwise op become one extension of the op on the
   * already-evaluated sources. Mixed kinds or widths are different fills
   * and are declined by the generated proof. */
  if ((op == AIR_AND || op == AIR_OR || op == AIR_XOR) &&
      !ae_is_opaque(na) && !ae_is_opaque(nb) &&
      (ae_op(na) == AIR_ZEXT || ae_op(na) == AIR_SEXT) &&
      ae_op(nb) == ae_op(na) && ae_type(na) == ty && ae_type(nb) == ty &&
      na->a != AE_NONE && nb->a != AE_NONE &&
      ae_type(ae_node(ae, na->a)) == ae_type(ae_node(ae, nb->a))) {
    unsigned bytes = 0;
    int admitted;
    if (ae_op(na) == AIR_ZEXT)
      admitted = op == AIR_AND
                     ? ae_zext_and_pair(w, (unsigned)ae_aux(na), (unsigned)ae_aux(nb), &bytes)
                 : op == AIR_OR
                     ? ae_zext_or_pair(w, (unsigned)ae_aux(na), (unsigned)ae_aux(nb), &bytes)
                     : ae_zext_xor_pair(w, (unsigned)ae_aux(na), (unsigned)ae_aux(nb), &bytes);
    else
      admitted = op == AIR_AND
                     ? ae_sext_and_pair(w, (unsigned)ae_aux(na), (unsigned)ae_aux(nb), &bytes)
                 : op == AIR_OR
                     ? ae_sext_or_pair(w, (unsigned)ae_aux(na), (unsigned)ae_aux(nb), &bytes)
                     : ae_sext_xor_pair(w, (unsigned)ae_aux(na), (unsigned)ae_aux(nb), &bytes);
    if (admitted) {
      AirType source_ty = ae_type(ae_node(ae, na->a));
      uint16_t inner = ae_simplify_and_intern(ae, op, source_ty, na->a, nb->a,
                                             AE_NONE, 0, 0, line, debug_location,
                                             t, rewrites);
      if (inner != AE_NONE) {
        (*rewrites)++;
        return ae_simplify_and_intern(ae, ae_op(na), ty, inner, AE_NONE, AE_NONE,
                                      (int)bytes, 0, line, debug_location, t,
                                      rewrites);
      }
    }
  }

  /* ((x >> k) & M) cmp C -> ((x >> k) & (M & (all >> k))) cmp C: mask bits
   * above the shifted range are always zero. The narrowed mask cannot match
   * again, so the rule is one-way. */
  if (op == AIR_ICMP && !ae_is_opaque(na) && ae_op(na) == AIR_AND &&
      ae_is_const(nb)) {
    const AeNode *an = ae_node(ae, ca);
    uint16_t a0 = an->a, a1 = an->b;
    uint16_t shr_id = (a0 != AE_NONE && ae_op(ae_node(ae, a0)) == AIR_SHR) ? a0
                    : (a1 != AE_NONE && ae_op(ae_node(ae, a1)) == AIR_SHR) ? a1
                    : AE_NONE;
    uint16_t mask_id = shr_id == a0 ? a1 : a0;
    if (shr_id != AE_NONE && mask_id != AE_NONE &&
        ae_is_const(ae_node(ae, mask_id))) {
      const AeNode *sh = ae_node(ae, shr_id);
      uint16_t count_id = sh->b;
      if (count_id != AE_NONE && ae_is_const(ae_node(ae, count_id))) {
        AirType narrow;
        uint64_t folded_mask;
        AirType word = ae_type(an);
        if (ae_shr_mask_narrow(word, (unsigned)ae_imm(ae, count_id),
                               ae_imm(ae, mask_id), &narrow, &folded_mask)) {
          (void)narrow; /* typed-result fact; the ICMP keeps its result type */
          AirType word_ty = word;
          uint16_t fm = ae_make_const(ae, word_ty, folded_mask, line);
          if (fm != AE_NONE) {
            uint16_t newand = ae_simplify_and_intern(ae, AIR_AND, word_ty,
                                                    shr_id, fm, AE_NONE, 0, 0,
                                                    line, debug_location, t,
                                                    rewrites);
            if (newand != AE_NONE) {
              (*rewrites)++;
              return ae_simplify_and_intern(ae, AIR_ICMP, ty, newand, cb,
                                            AE_NONE, aux, 0, line,
                                            debug_location, t, rewrites);
            }
          }
        }
      }
    }
  }

  /* Mask-shift chains: (x >>u k) << k and (x << k) >>u k are single masks,
   * and ((x << k) & M) >>u k drops the shift when M avoids the low bits.
   * Restrict emission to legalized word shifts: narrow type annotations do
   * not themselves add a truncation on targets that use a 64-bit shift. */
  if (w == 64u && !ae_is_opaque(na) &&
      ((op == AIR_SHL && ae_op(na) == AIR_SHR) ||
       (op == AIR_SHR && ae_op(na) == AIR_SHL))) {
    const AeNode *inner = ae_node(ae, ca);
    uint16_t count_in = inner->b, count_out = cb;
    if (w == ae_type_width(ae_type(na)) &&
        inner->a != AE_NONE && count_in != AE_NONE && count_out != AE_NONE &&
        ae_is_const(ae_node(ae, count_in)) &&
        ae_is_const(ae_node(ae, count_out)) &&
        ae_imm(ae, count_in) == ae_imm(ae, count_out) &&
        ae_imm(ae, count_in) < w) {
      AirType narrow;
      uint64_t mask;
      int proved = op == AIR_SHL
          ? ae_shr_shl_roundtrip(w, (unsigned)ae_imm(ae, count_in), &narrow, &mask)
          : ae_shl_shr_roundtrip(w, (unsigned)ae_imm(ae, count_in), &narrow, &mask);
      if (proved) {
        uint16_t mc = ae_make_const(ae, ty, mask, line);
        if (mc != AE_NONE) {
          (*rewrites)++;
          return ae_simplify_and_intern(ae, AIR_AND, ty, inner->a, mc, AE_NONE,
                                        0, 0, line, debug_location, t, rewrites);
        }
      }
    }
  }
  if (w == 64u && op == AIR_SHR && !ae_is_opaque(na) && ae_op(na) == AIR_AND &&
      w == ae_type_width(ae_type(na)) && ae_is_const(nb) && ae_imm(ae, cb) < w) {
    const AeNode *an = ae_node(ae, ca);
    uint16_t p0 = an->a, p1 = an->b;
    uint16_t shl_id = (p0 != AE_NONE && ae_op(ae_node(ae, p0)) == AIR_SHL) ? p0
                    : (p1 != AE_NONE && ae_op(ae_node(ae, p1)) == AIR_SHL) ? p1
                    : AE_NONE;
    uint16_t mask_id = shl_id == p0 ? p1 : p0;
    if (shl_id != AE_NONE && mask_id != AE_NONE &&
        ae_is_const(ae_node(ae, mask_id))) {
      const AeNode *sh = ae_node(ae, shl_id);
      if (w == ae_type_width(ae_type(sh)) &&
          sh->a != AE_NONE && sh->b != AE_NONE &&
          ae_is_const(ae_node(ae, sh->b)) &&
          ae_imm(ae, sh->b) == ae_imm(ae, cb)) {
        AirType narrow;
        uint64_t folded;
        if (ae_mask_shift_chain(w, (unsigned)ae_imm(ae, cb), ae_imm(ae, mask_id),
                                &narrow, &folded)) {
          uint16_t fc = ae_make_const(ae, ty, folded, line);
          if (fc != AE_NONE) {
            (*rewrites)++;
            return ae_simplify_and_intern(ae, AIR_AND, ty, sh->a, fc, AE_NONE,
                                          0, 0, line, debug_location, t, rewrites);
          }
        }
      }
    }
  }

  /* ((x << k) &| M) cmp C -> (x &| (M >> k)) cmp (C >> k) when M and C avoid
   * the shifted-out low bits. The output has no left shift, so this rule
   * cannot re-match its own result. */
  if (op == AIR_ICMP && (ae_op(na) == AIR_AND || ae_op(na) == AIR_OR) &&
      ae_is_const(nb)) {
    const AeNode *an = ae_node(ae, ca);
    uint16_t a0 = an->a, a1 = an->b;
    uint16_t shl_id = (a0 != AE_NONE && ae_op(ae_node(ae, a0)) == AIR_SHL) ? a0
                    : (a1 != AE_NONE && ae_op(ae_node(ae, a1)) == AIR_SHL) ? a1
                    : AE_NONE;
    uint16_t mask_id = shl_id == a0 ? a1 : a0;
    if (shl_id != AE_NONE && mask_id != AE_NONE &&
        ae_is_const(ae_node(ae, mask_id))) {
      const AeNode *sh = ae_node(ae, shl_id);
      uint16_t count_id = sh->b;
      if (sh->a != AE_NONE && count_id != AE_NONE &&
          ae_is_const(ae_node(ae, count_id))) {
        uint64_t folded_mask, folded_literal;
        AirType narrow;
        AirType word = ae_type(an);
        int proved = ae_op(an) == AIR_AND &&
                     ae_shl_and_commutes(word, (unsigned)ae_imm(ae, count_id),
                                         ae_imm(ae, mask_id), ae_imm(ae, cb),
                                         &folded_mask, &folded_literal, &narrow);
        if (proved) {
          (void)narrow; /* typed-result fact; the ICMP keeps its result type */
          AirType word_ty = word;
          uint16_t fm = ae_make_const(ae, word_ty, folded_mask, line);
          uint16_t fl = ae_make_const(ae, word_ty, folded_literal, line);
          if (fm != AE_NONE && fl != AE_NONE) {
            uint16_t inner = ae_simplify_and_intern(ae, ae_op(an), word_ty,
                                                   sh->a, fm, AE_NONE, 0, 0,
                                                   line, debug_location, t,
                                                   rewrites);
            if (inner != AE_NONE) {
              (*rewrites)++;
              return ae_simplify_and_intern(ae, AIR_ICMP, ty, inner, fl,
                                            AE_NONE, aux, 0, line,
                                            debug_location, t, rewrites);
            }
          }
        }
      }
    }
  }

  /* (x +- C) cmp D -> x cmp (D -+ C) for EQ/NE. The constant step is a
   * bijection at the operand width, which is not the Boolean result width.
   * Select only equal-width legalized word operands. */
  if (op == AIR_ICMP && (aux == AIR_CC_EQ || aux == AIR_CC_NE) &&
      ae_is_const(nb) && !ae_is_opaque(na) &&
      ae_type_width(ae_type(na)) == 64u && ae_type_width(ae_type(nb)) == 64u &&
      (ae_op(na) == AIR_ADD || ae_op(na) == AIR_SUB)) {
    const AeNode *an = ae_node(ae, ca);
    uint16_t arg0 = an->a, arg1 = an->b;
    uint16_t const_id = AE_NONE, value_id = AE_NONE;
    if (ae_op(an) == AIR_SUB) {
      if (arg1 != AE_NONE && ae_is_const(ae_node(ae, arg1))) {
        const_id = arg1;
        value_id = arg0;
      }
    } else {
      if (arg0 != AE_NONE && ae_is_const(ae_node(ae, arg0))) {
        const_id = arg0;
        value_id = arg1;
      } else if (arg1 != AE_NONE && ae_is_const(ae_node(ae, arg1))) {
        const_id = arg1;
        value_id = arg0;
      }
    }
    if (const_id != AE_NONE && value_id != AE_NONE &&
        ae_type_width(ae_type(ae_node(ae, const_id))) == 64u &&
        ae_type_width(ae_type(ae_node(ae, value_id))) == 64u) {
      uint64_t adjusted;
      int proved = ae_op(an) == AIR_ADD
          ? ae_add_compare_commutes(64u, (AirCc)aux, ae_imm(ae, const_id),
                                    ae_imm(ae, cb), &adjusted)
          : ae_sub_compare_commutes(64u, (AirCc)aux, ae_imm(ae, const_id),
                                    ae_imm(ae, cb), &adjusted);
      if (proved) {
        uint16_t ac = ae_make_const(ae, ae_type(nb), adjusted, line);
        if (ac != AE_NONE) {
          (*rewrites)++;
          return ae_simplify_and_intern(ae, AIR_ICMP, ty, value_id, ac,
                                        AE_NONE, aux, 0, line,
                                        debug_location, t, rewrites);
        }
      }
    }
  }

  /* (x & M) cmp C -> (x | ~M) cmp (C | ~M) for EQ/NE. The OR restores the
   * bits the AND removed, so the whole-value comparison is preserved. */
  if (op == AIR_ICMP && (aux == AIR_CC_EQ || aux == AIR_CC_NE)) {
    uint16_t and_id = AE_NONE, literal_id = AE_NONE;
    if (!ae_is_opaque(na) && ae_op(na) == AIR_AND && ae_is_const(nb)) {
      and_id = ca; literal_id = cb;
    } else if (!ae_is_opaque(nb) && ae_op(nb) == AIR_AND && ae_is_const(na)) {
      and_id = cb; literal_id = ca;
    }
    if (and_id != AE_NONE) {
      const AeNode *an = ae_node(ae, and_id);
      uint16_t mask_id = ae_is_const(ae_node(ae, an->a)) ? an->a
                       : ae_is_const(ae_node(ae, an->b)) ? an->b : AE_NONE;
      uint16_t source_id = mask_id == an->a ? an->b : an->a;
      uint64_t or_mask, or_literal;
      AirType narrow;
      /* The typed word comes from the AND operand, never from the ICMP
       * result (bool, one bit in the e-graph). */
      AirType word = ae_type(an);
      if (mask_id != AE_NONE && source_id != AE_NONE &&
          ae_mask_compare_or(word, (AirCc)aux, ae_imm(ae, mask_id),
                             ae_imm(ae, literal_id), &or_mask, &or_literal, &narrow)) {
        (void)narrow; /* typed-result fact; the ICMP keeps its result type */
        AirType word_ty = word;
        uint16_t om = ae_make_const(ae, word_ty, or_mask, line);
        uint16_t ol = ae_make_const(ae, word_ty, or_literal, line);
        if (om != AE_NONE && ol != AE_NONE) {
          uint16_t orn = ae_simplify_and_intern(ae, AIR_OR, word_ty, source_id, om,
                                               AE_NONE, 0, 0, line,
                                               debug_location, t, rewrites);
          if (orn != AE_NONE) {
            (*rewrites)++;
            return ae_simplify_and_intern(ae, AIR_ICMP, ty, orn, ol, AE_NONE,
                                          aux, 0, line, debug_location, t,
                                          rewrites);
          }
        }
      }
    }
  }

  /* (x | M) cmp C -> (x & ~M) cmp (C & ~M) for EQ/NE, exact when M is
   * already contained in C. */
  if (op == AIR_ICMP && (aux == AIR_CC_EQ || aux == AIR_CC_NE)) {
    uint16_t or_id = AE_NONE, literal_id = AE_NONE;
    if (!ae_is_opaque(na) && ae_op(na) == AIR_OR && ae_is_const(nb)) {
      or_id = ca; literal_id = cb;
    } else if (!ae_is_opaque(nb) && ae_op(nb) == AIR_OR && ae_is_const(na)) {
      or_id = cb; literal_id = ca;
    }
    if (or_id != AE_NONE) {
      const AeNode *on = ae_node(ae, or_id);
      uint16_t mask_id = ae_is_const(ae_node(ae, on->a)) ? on->a
                       : ae_is_const(ae_node(ae, on->b)) ? on->b : AE_NONE;
      uint16_t source_id = mask_id == on->a ? on->b : on->a;
      uint64_t and_mask, and_literal;
      AirType narrow;
      AirType word = ae_type(on);
      if (mask_id != AE_NONE && source_id != AE_NONE &&
          ae_mask_compare_and(word, (AirCc)aux, ae_imm(ae, mask_id),
                              ae_imm(ae, literal_id), &and_mask, &and_literal,
                              &narrow)) {
        (void)narrow; /* typed-result fact; the ICMP keeps its result type */
        AirType word_ty = word;
        uint16_t am = ae_make_const(ae, word_ty, and_mask, line);
        uint16_t al = ae_make_const(ae, word_ty, and_literal, line);
        if (am != AE_NONE && al != AE_NONE) {
          uint16_t andn = ae_simplify_and_intern(ae, AIR_AND, word_ty, source_id,
                                                am, AE_NONE, 0, 0, line,
                                                debug_location, t, rewrites);
          if (andn != AE_NONE) {
            (*rewrites)++;
            return ae_simplify_and_intern(ae, AIR_ICMP, ty, andn, al, AE_NONE,
                                          aux, 0, line, debug_location, t,
                                          rewrites);
          }
        }
      }
    }
  }

  /* Typed comparison through an extension pair. The fragment proves the
   * narrow AIR type of the pair, returns both sources (or the original
   * operands when only the predicate normalizes) and the predicate. */
  if (op == AIR_ICMP) {
    uint16_t lhs_source, rhs_source;
    AirCc predicate;
    AirType narrow;
    if (ae_zext_compare_sources(ae, ca, cb, aux, &lhs_source, &rhs_source,
                                &predicate, &narrow) ||
        ae_sext_compare_sources(ae, ca, cb, aux, &lhs_source, &rhs_source,
                                 &predicate, &narrow)) {
      (void)narrow; /* typed-result fact; the ICMP keeps its result type */
      (*rewrites)++;
      return ae_simplify_and_intern(ae, AIR_ICMP, ty, lhs_source, rhs_source,
                                    AE_NONE, (int)predicate, 0, line,
                                    debug_location, t, rewrites);
    }
  }

  /* Comparison folding across extensions: when both operands are the same
   * extension at one byte width and their sources are canonical at that
   * width, compare the sources. The fragment also normalizes signed order to
   * unsigned when both sources are nonnegative. */
  if (op == AIR_ICMP) {
    uint16_t lhs_source, rhs_source;
    AirCc predicate;
    if (ae_icmp_extension_sources(ae, ca, cb, aux, &lhs_source, &rhs_source,
                                  &predicate)) {
      (*rewrites)++;
      return ae_simplify_and_intern(ae, AIR_ICMP, ty, lhs_source, rhs_source,
                                    AE_NONE, (int)predicate, 0, line,
                                    debug_location, t, rewrites);
    }
  }

  /* Compare of equal truncations: both operands masked by one full n-byte
   * mask, so the comparison is unsigned at the narrow type. */
  if (op == AIR_ICMP) {
    uint16_t lm = ae_and_mask(ae, ca), rm = ae_and_mask(ae, cb);
    AirType narrow;
    AirCc adjusted;
    if (lm != AE_NONE && lm == rm &&
        ae_type(ae_node(ae, ca)) == ae_type(ae_node(ae, cb)) &&
        ae_masked_compare_type(ae_type_width(ae_type(ae_node(ae, ca))),
                               ae_imm(ae, lm), (AirCc)aux, &narrow, &adjusted)) {
      (void)narrow; /* typed-result fact; the ICMP keeps its result type */
      (*rewrites)++;
      return ae_simplify_and_intern(ae, AIR_ICMP, ty, ca, cb, AE_NONE,
                                    (int)adjusted, 0, line, debug_location, t,
                                    rewrites);
    }
  }

  /* Compare of two logical right shifts by one count. */
  if (op == AIR_ICMP) {
    uint16_t lk = ae_shift_count(ae, ca, AIR_SHR), rk = ae_shift_count(ae, cb, AIR_SHR);
    AirType narrow;
    AirCc adjusted;
    if (lk != AE_NONE && lk == rk &&
        ae_shr_compare_type(ae_type_width(ae_type(ae_node(ae, ca))),
                            ae_imm(ae, lk), (AirCc)aux, &narrow, &adjusted)) {
      (void)narrow; /* typed-result fact; the ICMP keeps its result type */
      (*rewrites)++;
      return ae_simplify_and_intern(ae, AIR_ICMP, ty, ca, cb, AE_NONE,
                                    (int)adjusted, 0, line, debug_location, t,
                                    rewrites);
    }
  }

  /* Compare through a canonicalizing SEXT of a narrower ZEXT chain. */
  if (op == AIR_ICMP) {
    uint16_t lhs_source, rhs_source;
    AirCc predicate;
    AirType narrow;
    if (ae_sext_zext_chain_sources(ae, ca, cb, aux, &lhs_source, &rhs_source,
                                   &predicate, &narrow)) {
      (void)narrow; /* typed-result fact; the ICMP keeps its result type */
      (*rewrites)++;
      return ae_simplify_and_intern(ae, AIR_ICMP, ty, lhs_source, rhs_source,
                                    AE_NONE, (int)predicate, 0, line,
                                    debug_location, t, rewrites);
    }
  }

  /* Equality through a mixed sign/zero extension pair at one byte width. */
  if (op == AIR_ICMP) {
    uint16_t lhs_source, rhs_source;
    AirType narrow;
    if (ae_mixed_extension_sources(ae, ca, cb, aux, &lhs_source, &rhs_source,
                                   &narrow)) {
      (void)narrow; /* typed-result fact; the ICMP keeps its result type */
      (*rewrites)++;
      return ae_simplify_and_intern(ae, AIR_ICMP, ty, lhs_source, rhs_source,
                                    AE_NONE, aux, 0, line, debug_location, t,
                                    rewrites);
    }
  }

  /* Canonicalize commutative constant to RHS (and ICMP constant LHS -> swap). */
  if (op == AIR_ICMP && ae_is_const(na) && !ae_is_const(nb)) {
    uint16_t tmp = ca; ca = cb; cb = tmp;
    na = ae_node(ae, ca); nb = ae_node(ae, cb);
    aw = ae_type_width(ae_type(na)); bw = ae_type_width(ae_type(nb));
    aux = (int)ae_swap_icmp((AirCc)aux);
  } else if (ae_is_comm(op, aux) && ae_is_const(na) && !ae_is_const(nb)) {
    uint16_t tmp = ca; ca = cb; cb = tmp;
    na = ae_node(ae, ca); nb = ae_node(ae, cb);
    aw = ae_type_width(ae_type(na)); bw = ae_type_width(ae_type(nb));
  }

  /* Sealed arithmetic reassociation/cancellation/factoring. Each generated
   * block proves one identity on the canonicalized operands above and builds
   * exactly one replacement through this same simplifier. */
#define AIR_INTEGER_ARITH_FOLD
#if defined(AIR_USE_GENERATED_REWRITE_RULES) && AIR_USE_GENERATED_REWRITE_RULES
#include <air/rules/rewrite_expr.inc>
#else
#include "air/bootstrap/rewrite_expr.inc"
#endif
#undef AIR_INTEGER_ARITH_FOLD

  /* LHS constant for non-commutative ops */
  if (ae_is_const(na) && !ae_is_const(nb) && bw == w) {
    uint64_t cv = ae_imm(ae, ca) & mask;
    if (cv == 0) {
      switch (air_integer_zero_lhs_rewrite(op, bw, w)) {
      case AIR_ZERO_LHS_ZERO:
        (*rewrites)++;
        return ae_make_const(ae, ty, 0, line);
      case AIR_ZERO_LHS_NEG_RHS:
        (*rewrites)++;
        return ae_simplify_and_intern(ae, AIR_NEG, ty, cb, AE_NONE, AE_NONE,
                                      0, 0, line, debug_location, t, rewrites);
      case AIR_ZERO_LHS_NO_RULE: break;
      }
    }
  }

  /* RHS constant identities, annihilators, strength reduction, and reassociation */
  if (ae_is_const(nb) && aw == w) {
    uint64_t cv = ae_imm(ae, cb) & mask;
    if (op == AIR_ICMP) {
      if (cv == 0 && ae_is_boolean_node(na) && ae_type(na) == ty) {
        if ((AirCc)aux == AIR_CC_NE) {
          (*rewrites)++;
          return ca;
        }
        if ((AirCc)aux == AIR_CC_EQ && !ae_is_opaque(na) && ae_op(na) == AIR_ICMP &&
            na->a != AE_NONE && na->b != AE_NONE) {
          (*rewrites)++;
          return ae_simplify_and_intern(
              ae, AIR_ICMP, ty, na->a, na->b, AE_NONE,
              (int)air_invert_icmp((AirCc)ae_aux(na)), 0, line, debug_location,
              t, rewrites);
        }
      }
    } else {
      AirIntegerRhsRewrite rhs_rule = air_integer_rhs_rewrite(op, cv, mask);
      switch (rhs_rule) {
      case AIR_RHS_LHS:
        if (ae_same_carrier(ae_type(na), ty)) {
          (*rewrites)++;
          return ca;
        }
        break;
      case AIR_RHS_ZERO:
        (*rewrites)++;
        return ae_make_const(ae, ty, 0, line);
      case AIR_RHS_ALL_BITS: {
        uint64_t ones = (ty == AIR_I32) ? UINT64_MAX : mask;
        (*rewrites)++;
        return ae_make_const(ae, ty, ones, line);
      }
      case AIR_RHS_NOT_LHS: case AIR_RHS_NEG_LHS:
        /* Retain the evaluated value and result type. Signed/unsigned
         * 64-bit operands carry identical bits, but a narrower immediate
         * must not be interpreted as a full word. */
        if (bw == w) {
          (*rewrites)++;
          return ae_simplify_and_intern(
              ae, rhs_rule == AIR_RHS_NOT_LHS ? AIR_BNOT : AIR_NEG, ty,
              ca, AE_NONE, AE_NONE, 0, 0, line, debug_location, t, rewrites);
        }
        break;
      case AIR_RHS_NO_RULE: break;
      }
      if (op == AIR_MUL) {
        unsigned sh = air_integer_mul_pow2_shift(cv, w);
        if (sh != 0) {
          uint16_t shc = ae_make_const(ae, ty, sh, line);
          if (shc != AE_NONE) {
            (*rewrites)++;
            return ae_simplify_and_intern(ae, AIR_SHL, ty, ca, shc, AE_NONE,
                                          0, 0, line, debug_location, t, rewrites);
          }
        }
      }
      /* Non-pow2 shift-add reduction for high-latency mul targets (e.g. RV64/E2K). */
      if (op == AIR_MUL && (t->prefer_latency || t->lat_mul > 3u) &&
          (cv == 3ULL || cv == 5ULL || cv == 9ULL)) {
        unsigned sh = cv == 3ULL ? 1u : cv == 5ULL ? 2u : 3u;
        uint16_t shc = ae_make_const(ae, ty, sh, line);
        if (shc != AE_NONE) {
          uint16_t shn = ae_simplify_and_intern(ae, AIR_SHL, ty, ca, shc,
                                                AE_NONE, 0, 0, line,
                                                debug_location, t, rewrites);
          if (shn != AE_NONE) {
            (*rewrites)++;
            return ae_simplify_and_intern(ae, AIR_ADD, ty, shn, ca, AE_NONE,
                                          0, 0, line, debug_location, t,
                                          rewrites);
          }
        }
      }
      /* O(1) associative constant reassociation: OP(OP(x, c1), c2) -> OP(x, c1 op c2). */
      if (!ae_is_opaque(na) && ae_type(na) == ty && na->a != AE_NONE &&
          na->b != AE_NONE && ae_is_const(ae_node(ae, na->b)) &&
          ae_type_width(ae_type(ae_node(ae, na->a))) == w) {
        uint64_t c1 = ae_imm(ae, na->b);
        if (ae_is_assoc(op) && ae_op(na) == op) {
          uint64_t folded = 0;
          uint64_t c2 = ae_imm(ae, cb);
          int combined = op == AIR_ADD ? ae_fold_nested_add(ty, c1, c2, &folded)
                                      : ae_fold_bin_typed(op, ty, c1, c2, &folded);
          if (combined) {
            uint16_t kc = ae_make_const(ae, ty, folded, line);
            if (kc != AE_NONE) {
              (*rewrites)++;
              return ae_simplify_and_intern(ae, op, ty, na->a, kc, AE_NONE,
                                            0, 0, line, debug_location, t,
                                            rewrites);
            }
          }
        } else if ((op == AIR_ADD && ae_op(na) == AIR_SUB) ||
                   (op == AIR_SUB && (ae_op(na) == AIR_ADD || ae_op(na) == AIR_SUB))) {
          /* AIR integer offsets are bit patterns, including the sign bit alone.
           * Do both operations modulo 2^64 before truncating to the AIR width. */
          uint64_t delta = ae_op(na) == AIR_SUB ? UINT64_C(0) - c1 : c1;
          uint64_t sum = (op == AIR_SUB ? delta - ae_imm(ae, cb)
                                        : delta + ae_imm(ae, cb)) & mask;
          if (ty == AIR_I32 && (sum & 0x80000000ULL)) sum |= ~0xffffffffULL;
          uint16_t kc = ae_make_const(ae, ty, sum, line);
          if (kc != AE_NONE) {
            (*rewrites)++;
            return ae_simplify_and_intern(ae, AIR_ADD, ty, na->a, kc, AE_NONE,
                                          0, 0, line, debug_location, t,
                                          rewrites);
          }
        } else if ((op == AIR_SHL || op == AIR_SHR) && ae_op(na) == op &&
                   c1 < w && (ae_imm(ae, cb) & mask) < w) {
          uint64_t tot = c1 + (ae_imm(ae, cb) & mask);
          if (tot >= w) {
            (*rewrites)++;
            return ae_make_const(ae, ty, 0, line);
          }
          uint16_t kc = ae_make_const(ae, ty, tot, line);
          if (kc != AE_NONE) {
            (*rewrites)++;
            return ae_simplify_and_intern(ae, op, ty, na->a, kc, AE_NONE,
                                          0, 0, line, debug_location, t,
                                          rewrites);
          }
        }
      }
    }
  }

  int hit = 0;
  uint16_t id = ae_intern(ae, op, ty, ca, cb, AE_NONE, aux, 0, line,
                          debug_location, &hit);
  if (hit) (*rewrites)++;
  return id;
}

typedef struct {
  AirValue *out_v;
  unsigned nout, cap;
  uint16_t node_to_out[AE_MAX_NODES];
  uint8_t visiting[AE_MAX_NODES];
  uint8_t ershov[AE_MAX_NODES];
  unsigned imm_reuse_win;
  int failed;
} AeExtractCtx;

/* Compute Sethi-Ullman / Ershov register-need bottom-up so ae_emit_node()
 * emits the higher-pressure subtree first, minimizing peak live registers
 * across every target architecture. */
static uint8_t ae_compute_ershov(const AeGraph *ae, uint16_t id,
                                 AeExtractCtx *ctx) {
  if (id == AE_NONE || id >= ae->nnodes) return 0;
  if (ctx->ershov[id] != 0xffu) return ctx->ershov[id];
  const AeNode *n = ae_node(ae, id);
  if (ae_is_opaque(n)) return (ctx->ershov[id] = 1u);
  if (ae_is_const(n)) return (ctx->ershov[id] = 0u);
  if (ctx->visiting[id]) return 1u;
  ctx->visiting[id] = 1;
  uint8_t ea = n->a != AE_NONE ? ae_compute_ershov(ae, n->a, ctx) : 0;
  uint8_t eb = n->b != AE_NONE ? ae_compute_ershov(ae, n->b, ctx) : 0;
  uint8_t ec = n->c != AE_NONE ? ae_compute_ershov(ae, n->c, ctx) : 0;
  ctx->visiting[id] = 0;
  uint8_t need;
  if (n->b == AE_NONE) {
    need = ea ? ea : 1u;
  } else if (n->c == AE_NONE) {
    need = (ea == eb) ? (uint8_t)(ea + 1u) : (ea > eb ? ea : eb);
    if (!need) need = 1u;
  } else {
    uint8_t mx = ea > eb ? ea : eb;
    if (ec > mx) mx = ec;
    need = (uint8_t)(mx + 1u);
  }
  if (need > 64u) need = 64u;
  return (ctx->ershov[id] = need);
}

static unsigned ae_emit_node(const AeGraph *ae, uint16_t id, unsigned win_lo,
                             unsigned *orig_to_out, AeExtractCtx *ctx) {
  if (id == AE_NONE || id >= ae->nnodes || ctx->failed) {
    ctx->failed = 1;
    return 0;
  }
  const AeNode *n = ae_node(ae, id);
  if (ae_is_opaque(n)) {
    unsigned ref = ae_payload(ae, id)->loc.ref;
    if (ref & AE_EXT) return ref & ~AE_EXT;
    if (orig_to_out[ref] != SCHED_NONE) return win_lo + orig_to_out[ref];
    ctx->failed = 1;
    return 0;
  }
  /* Rematerialize AIR_IMM locally (unless emitted very recently or tight on space)
   * so constant live ranges stay short and never force extra spills. */
  if (ae_is_const(n) && ctx->node_to_out[id] != AE_NONE) {
    unsigned prev_pos = ctx->node_to_out[id];
    if (ctx->nout - prev_pos <= ctx->imm_reuse_win || ctx->nout + 2u >= ctx->cap)
      return win_lo + prev_pos;
  } else if (!ae_is_const(n) && ctx->node_to_out[id] != AE_NONE) {
    return win_lo + ctx->node_to_out[id];
  }
  if (ctx->visiting[id]) {
    ctx->failed = 1;
    return 0;
  }
  ctx->visiting[id] = 1;

  unsigned ea = 0, eb = 0, ec = 0;
  /* Pure subtrees can be emitted in Sethi-Ullman order (heavier register-need
   * subtree first) to keep peak register pressure minimal. */
  if (n->c == AE_NONE && n->a != AE_NONE && n->b != AE_NONE) {
    uint8_t na = ctx->ershov[n->a] != 0xffu ? ctx->ershov[n->a] : 1u;
    uint8_t nb = ctx->ershov[n->b] != 0xffu ? ctx->ershov[n->b] : 1u;
    if (nb > na) {
      eb = ae_emit_node(ae, n->b, win_lo, orig_to_out, ctx);
      ea = ae_emit_node(ae, n->a, win_lo, orig_to_out, ctx);
    } else {
      ea = ae_emit_node(ae, n->a, win_lo, orig_to_out, ctx);
      eb = ae_emit_node(ae, n->b, win_lo, orig_to_out, ctx);
    }
  } else {
    if (n->a != AE_NONE) ea = ae_emit_node(ae, n->a, win_lo, orig_to_out, ctx);
    if (n->b != AE_NONE) eb = ae_emit_node(ae, n->b, win_lo, orig_to_out, ctx);
    if (n->c != AE_NONE) ec = ae_emit_node(ae, n->c, win_lo, orig_to_out, ctx);
  }
  if (ctx->failed || ctx->nout >= ctx->cap) {
    ctx->visiting[id] = 0;
    ctx->failed = 1;
    return 0;
  }

  unsigned idx = ctx->nout++;
  int ar = air_arity(ae_op(n));
  const AePayload *p = ae_payload(ae, id);
  ctx->out_v[idx] = (AirValue){
    .op = ae_op(n), .type = ae_type(n),
    .a = ar >= 1 ? ea : 0,
    .b = ar >= 2 ? eb : 0,
    .c = ar >= 3 ? ec : 0,
    .aux = ae_aux(n), .imm = p->imm, .line = p->loc.code.line,
    .debug_location = p->loc.code.debug_location
  };
  ctx->node_to_out[id] = (uint16_t)idx;
  ctx->visiting[id] = 0;
  return win_lo + idx;
}

/* Measure exact peak GPR/FPR live count across a contiguous window of
 * AirValues in O(len) so AEGraph extraction never widens live ranges into
 * register spills on tight register files (Win64/s390x/SysV). */
static void ae_window_peak_pressure(const AirValue *vals, unsigned len,
                                    unsigned win_lo, const uint8_t *live_out,
                                    int *peak_g_out, int *peak_f_out) {
  unsigned lu[SCHED_WINDOW_FULL];
  uint8_t die_g[SCHED_WINDOW_FULL] = {0}, die_f[SCHED_WINDOW_FULL] = {0};
  for (unsigned i = 0; i < len; i++) lu[i] = live_out && live_out[i] ? len + 1u : 0u;
  for (unsigned i = 0; i < len; i++) {
    const AirValue *v = &vals[i];
    if (v->op == AIR_CALL || v->op == AIR_NOP) continue;
    int ar = air_arity(v->op);
    if (ar >= 1 && v->a >= win_lo && v->a < win_lo + len && lu[v->a - win_lo] < i + 1u)
      lu[v->a - win_lo] = i + 1u;
    if (ar >= 2 && v->b >= win_lo && v->b < win_lo + len && lu[v->b - win_lo] < i + 1u)
      lu[v->b - win_lo] = i + 1u;
    if (ar == 3 && v->c >= win_lo && v->c < win_lo + len && lu[v->c - win_lo] < i + 1u)
      lu[v->c - win_lo] = i + 1u;
  }
  int lg = 0, lf = 0, pg = 0, pf = 0;
  for (unsigned i = 0; i < len; i++) {
    uint8_t rc = value_reg_class(&vals[i], lu[i] != 0);
    if (rc == RC_GPR) {
      if (++lg > pg) pg = lg;
      if (lu[i] > i + 1u && lu[i] <= len) die_g[lu[i] - 1u]++;
    } else if (rc == RC_FPR) {
      if (++lf > pf) pf = lf;
      if (lu[i] > i + 1u && lu[i] <= len) die_f[lu[i] - 1u]++;
    }
    lg -= die_g[i];
    lf -= die_f[i];
  }
  *peak_g_out = pg;
  *peak_f_out = pf;
}

static int air_value_sem_equal(const AirFunction *f, const AirValue *x,
                               const AirValue *y) {
  if (x->op != y->op || x->type != y->type || x->aux != y->aux ||
      x->imm != y->imm || x->line != y->line ||
      x->debug_location != y->debug_location)
    return 0;
  if (x->op == AIR_CALL) {
    if ((unsigned)x->aux >= f->ncalls) return 1;
    const AirCall *c = &f->calls[x->aux];
    return c->is_short || x->a == y->a;
  }
  int ar = air_arity(x->op);
  if (ar >= 1 && x->a != y->a) return 0;
  if (ar >= 2 && x->b != y->b) return 0;
  if (ar == 3 && x->c != y->c) return 0;
  return 1;
}

/* Entries in [lo,hi) map to absolute value IDs; entries beyond the
 * replaced interval slide left by delta. A pure block slide uses lo=hi=0. */
static inline unsigned sched_remap_id(unsigned id, unsigned lo, unsigned hi,
                                      unsigned delta, const unsigned *map) {
  if (id < lo) return id;
  if (id < hi) return map[id - lo] != SCHED_NONE ? map[id - lo] : id;
  return id >= delta ? id - delta : id;
}

/* AIR_CALL descriptors and argument ranges may be shared. Mark side-table
 * IDs while processing all their uses, then unmark them before returning.
 * Valid value IDs are strictly below AIR_MAX_VALUES (a power of two). */
_Static_assert((AIR_MAX_VALUES & (AIR_MAX_VALUES - 1)) == 0,
               "AIR_MAX_VALUES must leave a free operand mark bit");
static inline void sched_remap_shared(unsigned *id, unsigned lo, unsigned hi,
                                      unsigned delta, const unsigned *map) {
  if (*id < AIR_MAX_VALUES)
    *id = sched_remap_id(*id, lo, hi, delta, map) | AIR_MAX_VALUES;
}

static void sched_remap_operands(AirFunction *f, unsigned begin, unsigned end,
                                 unsigned lo, unsigned hi, unsigned delta,
                                 const unsigned *map) {
  int marked = 0;
  for (unsigned gid = begin; gid < end; gid++) {
    AirValue *v = &f->v[gid];
    if (v->op == AIR_CALL) {
      if ((unsigned)v->aux >= f->ncalls) continue;
      AirCall *c = &f->calls[v->aux];
      if (!c->is_short) v->a = sched_remap_id(v->a, lo, hi, delta, map);
      if (c->arg_start <= f->ncall_args && c->nargs <= f->ncall_args - c->arg_start)
        for (unsigned j = 0; j < c->nargs; j++)
          sched_remap_shared(&f->call_args[c->arg_start + j].val, lo, hi, delta, map);
      if (c->has_vargc_val)
        sched_remap_shared(&c->vargc_val, lo, hi, delta, map);
      marked |= c->has_vargc_val || c->nargs;
      continue;
    }
    int ar = air_arity(v->op);
    if (ar >= 1) v->a = sched_remap_id(v->a, lo, hi, delta, map);
    if (ar >= 2) v->b = sched_remap_id(v->b, lo, hi, delta, map);
    if (ar == 3) v->c = sched_remap_id(v->c, lo, hi, delta, map);
  }
  if (!marked) return;
  for (unsigned gid = begin; gid < end; gid++) {
    const AirValue *v = &f->v[gid];
    if (v->op != AIR_CALL || (unsigned)v->aux >= f->ncalls) continue;
    AirCall *c = &f->calls[v->aux];
    if (c->arg_start <= f->ncall_args && c->nargs <= f->ncall_args - c->arg_start)
      for (unsigned j = 0; j < c->nargs; j++)
        f->call_args[c->arg_start + j].val &= ~AIR_MAX_VALUES;
    if (c->has_vargc_val) c->vargc_val &= ~AIR_MAX_VALUES;
  }
}

/* A rewrite only creates space at the end of its own block: AIR value IDs,
 * including call operands and exit results, are block-local. Move a later
 * block into the accumulated gap once, just before it is visited. The suffix
 * not yet visited remains in its original coordinates. */
static void eg_slide_block(AirFunction *f, AirBlock *b, AirAllocation *alloc,
                           unsigned delta) {
  unsigned start = b->start, end = b->end;
  b->start -= delta;
  b->end -= delta;
  memmove(f->v + b->start, f->v + start, (size_t)(end - start) * sizeof *f->v);
  if (air_exit_has_value(b->exit)) b->result -= delta;
  sched_remap_operands(f, b->start, b->end, 0, 0, delta, NULL);
  if (alloc && alloc->last) {
    for (unsigned gid = start; gid < end; gid++) {
      unsigned lv = alloc->last[gid];
      alloc->last[gid - delta] = lv > delta ? lv - delta : 0;
      if (alloc->uses) alloc->uses[gid - delta] = alloc->uses[gid];
    }
  }
}

static uint16_t ae_resolve_operand(AeGraph *ae, const AirFunction *f,
                                   unsigned op_gid, unsigned win_lo,
                                   unsigned win_hi,
                                   const uint16_t *local_to_node,
                                   uint32_t *ext_gids, uint16_t *ext_nodes,
                                   unsigned *next) {
  if (op_gid >= win_lo && op_gid < win_hi)
    return local_to_node[op_gid - win_lo];
  for (unsigned j = 0; j < *next; j++) {
    if (ext_gids[j] == op_gid) return ext_nodes[j];
  }
  if (ae->nnodes >= AE_MAX_NODES || *next >= 128u) return AE_NONE;
  uint16_t id = ae->nnodes++;
  ae_store_opaque(ae, id, &f->v[op_gid], op_gid | AE_EXT);
  ext_gids[*next] = op_gid;
  ext_nodes[*next] = id;
  (*next)++;
  return id;
}

/* Single-pass O(N) Acyclic E-Graph (AEGraph) optimization on [win_lo, win_hi).
 * Opaque/side-effecting ops remain in original relative order; pure integer
 * ops are hashconsed and rewritten on construction. Returns 1 if rewritten,
 * 0 if unchanged, -1 on allocation failure. */
static int aegraph_optimize_region(AirFunction *f,
                                   unsigned block_idx,
                                   unsigned win_lo, unsigned win_hi,
                                   const AirSchedTarget *t,
                                   const unsigned *window_last_use, unsigned snapshot_hi,
                                   AeGraph **ae_scratch,
                                   unsigned *saved_out,
                                   AirSchedStats *stats) {
  *saved_out = 0;
  unsigned n = win_hi - win_lo;
  if (n < 4 || n > SCHED_WINDOW_FULL) return 0;

  unsigned pure_non_imm = 0;
  for (unsigned i = 0; i < n; i++) {
    const AirValue *v = &f->v[win_lo + i];
    if (ae_is_pure_rewritable(v) && v->op != AIR_IMM) pure_non_imm++;
  }
  if (pure_non_imm < 2 && !(pure_non_imm == 1 && f->v[win_lo].op == AIR_COPY)) {
    int has_copy = 0;
    for (unsigned i = 0; i < n; i++) {
      if (f->v[win_lo + i].op == AIR_COPY) { has_copy = 1; break; }
    }
    if (!has_copy && pure_non_imm < 2) return 0;
  }

  AeGraph *ae = *ae_scratch;
  if (!ae) {
    ae = (AeGraph *)malloc(sizeof *ae);
    if (!ae) return -1;
    memset(ae->ht, 0xff, sizeof ae->ht);
    ae->nht_used = 0;
    *ae_scratch = ae;
  }
  ae->nnodes = 0;
  for (unsigned i = 0; i < ae->nht_used; i++) ae->ht[ae->ht_used[i]] = 0xffffu;
  ae->nht_used = 0;

  uint16_t local_to_node[SCHED_WINDOW_FULL];
  uint8_t is_opaque[SCHED_WINDOW_FULL];
  uint32_t ext_gids[128];
  uint16_t ext_nodes[128];
  unsigned next = 0;
  unsigned rewrites = 0;

  for (unsigned i = 0; i < n; i++) {
    const AirValue *v = &f->v[win_lo + i];
    int ar = (v->op == AIR_CALL) ? 0 : air_arity(v->op);
    int pure = ae_is_pure_rewritable(v) && ar <= 3;
    if (pure && ae_narrow_width(v->type)) {
      /* Mixed-type operations remain opaque, as do narrow operands of the
       * pre-existing wide rule domain below. */
      if (ar >= 1 && f->v[v->a].type != v->type) pure = 0;
      if (ar >= 2 && f->v[v->b].type != v->type) pure = 0;
      if (ar >= 3 && f->v[v->c].type != v->type) pure = 0;
    } else {
      if (pure && ar >= 1 && (air_is_float_type(f->v[v->a].type) || !ae_type_width(f->v[v->a].type)))
        pure = 0;
      if (pure && ar >= 2 && (air_is_float_type(f->v[v->b].type) || !ae_type_width(f->v[v->b].type)))
        pure = 0;
      if (pure && ar >= 3 && (air_is_float_type(f->v[v->c].type) || !ae_type_width(f->v[v->c].type)))
        pure = 0;
    }

    if (pure) {
      uint16_t ca = AE_NONE, cb = AE_NONE, cc = AE_NONE;
      if (ar >= 1) {
        ca = ae_resolve_operand(ae, f, v->a, win_lo, win_hi, local_to_node,
                                ext_gids, ext_nodes, &next);
        if (ca == AE_NONE) return 0;
      }
      if (ar >= 2) {
        cb = ae_resolve_operand(ae, f, v->b, win_lo, win_hi, local_to_node,
                                ext_gids, ext_nodes, &next);
        if (cb == AE_NONE) return 0;
      }
      if (ar >= 3) {
        cc = ae_resolve_operand(ae, f, v->c, win_lo, win_hi, local_to_node,
                                ext_gids, ext_nodes, &next);
        if (cc == AE_NONE) return 0;
      }
      uint16_t cls = ae_simplify_and_intern(
          ae, v->op, v->type, ca, cb, cc, v->aux, v->imm, v->line,
          v->debug_location, t, &rewrites);
      if (cls == AE_NONE) return 0;
      local_to_node[i] = cls;
      is_opaque[i] = 0;
    } else {
      if (ae->nnodes >= AE_MAX_NODES) return 0;
      uint16_t id = ae->nnodes++;
      ae_store_opaque(ae, id, v, i);
      local_to_node[i] = id;
      is_opaque[i] = 1;
    }
  }

  if (rewrites == 0) return 0;

  AirBlock *b = &f->block[block_idx];
  uint8_t needed_out[SCHED_WINDOW_FULL];
  for (unsigned i = 0; i < n; i++)
    needed_out[i] = window_last_use[i] > snapshot_hi;

  AirValue out_v[SCHED_WINDOW_FULL];
  unsigned orig_to_out[SCHED_WINDOW_FULL];
  for (unsigned i = 0; i < n; i++) orig_to_out[i] = SCHED_NONE;

  AeExtractCtx ctx;
  ctx.out_v = out_v;
  ctx.nout = 0;
  ctx.cap = n;
  ctx.imm_reuse_win = t->gpr_limit <= 5u ? 3u : 6u;
  ctx.failed = 0;
  for (unsigned i = 0; i < ae->nnodes; i++) {
    ctx.node_to_out[i] = AE_NONE;
    ctx.visiting[i] = 0;
    ctx.ershov[i] = 0xffu;
  }
  for (unsigned i = 0; i < ae->nnodes; i++)
    (void)ae_compute_ershov(ae, (uint16_t)i, &ctx);

  for (unsigned i = 0; i < n && !ctx.failed; i++) {
    if (!is_opaque[i]) continue;
    AirValue v = f->v[win_lo + i];
    if (v.op != AIR_CALL) {
      int ar = air_arity(v.op);
      if (ar >= 1 && v.a >= win_lo && v.a < win_hi)
        v.a = ae_emit_node(ae, local_to_node[v.a - win_lo], win_lo, orig_to_out, &ctx);
      if (ar >= 2 && v.b >= win_lo && v.b < win_hi)
        v.b = ae_emit_node(ae, local_to_node[v.b - win_lo], win_lo, orig_to_out, &ctx);
      if (ar == 3 && v.c >= win_lo && v.c < win_hi)
        v.c = ae_emit_node(ae, local_to_node[v.c - win_lo], win_lo, orig_to_out, &ctx);
    }
    if (ctx.failed || ctx.nout >= ctx.cap) { ctx.failed = 1; break; }
    unsigned out_idx = ctx.nout++;
    ctx.out_v[out_idx] = v;
    orig_to_out[i] = out_idx;
  }

  for (unsigned i = 0; i < n && !ctx.failed; i++) {
    if (!needed_out[i] || orig_to_out[i] != SCHED_NONE) continue;
    unsigned gid = ae_emit_node(ae, local_to_node[i], win_lo, orig_to_out, &ctx);
    if (ctx.failed || gid < win_lo || gid >= win_lo + ctx.nout) {
      ctx.failed = 1;
      break;
    }
    orig_to_out[i] = gid - win_lo;
  }

  if (ctx.failed || ctx.nout > n) return 0;
  for (unsigned i = 0; i < n; i++) {
    if (needed_out[i] && orig_to_out[i] == SCHED_NONE) return 0;
  }

  unsigned saved = n - ctx.nout;
  int diff = (saved != 0);
  if (!diff) {
    for (unsigned i = 0; i < n; i++) {
      if (!air_value_sem_equal(f, &f->v[win_lo + i], &ctx.out_v[i])) {
        diff = 1;
        break;
      }
    }
  }
  if (!diff) return 0;

  /* Regalloc-aware acceptance gate: reject zero-saving rewrites that push
   * peak live registers above the target's register pool, or multi-spill
   * regressions on tight OoO register files. Wide register files (e.g. E2K
   * 32 GPR / 32 FPR) have zero excess and keep full ILP widening. */
  {
    uint8_t out_live[SCHED_WINDOW_FULL] = {0};
    for (unsigned i = 0; i < n; i++)
      if (needed_out[i] && orig_to_out[i] < ctx.nout)
        out_live[orig_to_out[i]] = 1;
    int pg0 = 0, pf0 = 0, pg1 = 0, pf1 = 0;
    ae_window_peak_pressure(&f->v[win_lo], n, win_lo, needed_out, &pg0, &pf0);
    ae_window_peak_pressure(ctx.out_v, ctx.nout, win_lo, out_live, &pg1, &pf1);
    int ex0 = (pg0 > (int)t->gpr_limit ? pg0 - (int)t->gpr_limit : 0) +
              (pf0 > (int)t->fpr_limit ? pf0 - (int)t->fpr_limit : 0);
    int ex1 = (pg1 > (int)t->gpr_limit ? pg1 - (int)t->gpr_limit : 0) +
              (pf1 > (int)t->fpr_limit ? pf1 - (int)t->fpr_limit : 0);
    if (ex1 > ex0 && (saved == 0 || (!t->prefer_latency && ex1 - ex0 >= 2 && saved <= 1)))
      return 0;
  }

  memcpy(&f->v[win_lo], ctx.out_v, ctx.nout * sizeof(AirValue));
  if (saved) {
    memmove(f->v + win_hi - saved, f->v + win_hi,
            (size_t)(b->end - win_hi) * sizeof *f->v);
    b->end -= saved;
  }
  for (unsigned i = 0; i < n; i++)
    if (orig_to_out[i] != SCHED_NONE) orig_to_out[i] += win_lo;
  sched_remap_operands(f, win_hi - saved, b->end, win_lo, win_hi, saved, orig_to_out);
  if (air_exit_has_value(b->exit))
    b->result = sched_remap_id(b->result, win_lo, win_hi, saved, orig_to_out);

  *saved_out = saved;
  if (stats) {
    stats->egraph_rewrites += rewrites;
    stats->egraph_nodes_saved += saved;
  }
  return 1;
}

/* ============================================================================
 * PART 2: Hybrid Apter-64 Columnar Bitmask (N <= 64) & CSR (N > 64) Scheduler
 * ============================================================================ */

typedef struct {
  unsigned stack[32];
  unsigned *data;
  unsigned n;
  unsigned cap;
} SchedOpBuf;

static void op_buf_init(SchedOpBuf *b) {
  b->data = b->stack;
  b->n = 0;
  b->cap = 32;
}

static void op_buf_free(SchedOpBuf *b) {
  if (b->data != b->stack) free(b->data);
  b->data = b->stack;
  b->n = 0;
  b->cap = 32;
}

static int op_buf_push_unique(SchedOpBuf *b, unsigned loc) {
  for (unsigned i = 0; i < b->n; i++) {
    if (b->data[i] == loc) return 1;
  }
  if (b->n == b->cap) {
    unsigned ncap = b->cap <= UINT32_MAX / 2 ? b->cap * 2 : 0;
    if (!ncap) return 0;
    unsigned *nd;
    if (b->data == b->stack) {
      nd = (unsigned *)malloc((size_t)ncap * sizeof *nd);
      if (!nd) return 0;
      memcpy(nd, b->stack, b->n * sizeof *nd);
    } else {
      nd = (unsigned *)realloc(b->data, (size_t)ncap * sizeof *nd);
      if (!nd) return 0;
    }
    b->data = nd;
    b->cap = ncap;
  }
  b->data[b->n++] = loc;
  return 1;
}

/* Collect unique SSA operands of global instruction `gid` in [win_lo, win_hi).
 * Handles AIR_CALL separately because air_arity(AIR_CALL) == 0. Never silently
 * truncates past 32 operands; grows dynamically and returns 0 only on OOM. */
static int collect_window_ops(const AirFunction *f, unsigned gid,
                              unsigned win_lo, unsigned win_hi,
                              SchedOpBuf *out) {
  const AirValue *v = &f->v[gid];
  out->n = 0;
  if (v->op == AIR_CALL) {
    if ((unsigned)v->aux >= f->ncalls) return 1;
    const AirCall *c = &f->calls[v->aux];
    if (!c->is_short && v->a >= win_lo && v->a < win_hi) {
      if (!op_buf_push_unique(out, v->a - win_lo)) return 0;
    }
    if (c->arg_start <= f->ncall_args && c->nargs <= f->ncall_args - c->arg_start) {
      for (unsigned j = 0; j < c->nargs; j++) {
        unsigned op = f->call_args[c->arg_start + j].val;
        if (op >= win_lo && op < win_hi) {
          if (!op_buf_push_unique(out, op - win_lo)) return 0;
        }
      }
    }
    if (c->has_vargc_val && c->vargc_val >= win_lo && c->vargc_val < win_hi) {
      if (!op_buf_push_unique(out, c->vargc_val - win_lo)) return 0;
    }
    return 1;
  }

  unsigned raw[3];
  int arity = air_arity(v->op);
  if (arity >= 1) raw[0] = v->a;
  if (arity >= 2) raw[1] = v->b;
  if (arity == 3) raw[2] = v->c;
  for (int i = 0; i < arity; i++) {
    unsigned op = raw[i];
    if (op >= win_lo && op < win_hi) {
      if (!op_buf_push_unique(out, op - win_lo)) return 0;
    }
  }
  return 1;
}

typedef struct {
  unsigned node;
  int at_top;
  int valid;
  int excess_delta;
  int critical_delta;
  int max_delta;
  unsigned stall;
  int unit_free;
  int fold_defer; /* 1 when hoisting early breaks x64 memory/address folding */
  unsigned crit_path;
  unsigned slack;
} SchedCand;

typedef struct {
  unsigned cyc;
  unsigned issued;
  unsigned unit[3];
} SchedIssueState;

/* Immutable per-window copy of the target's issue resources. Building it once
 * keeps the port-capacity loads out of every issue advance (once per node per
 * order evaluation). */
typedef struct {
  unsigned width;
  unsigned cap[3];
} SchedIssueModel;

static inline SchedIssueModel sched_issue_model(const AirSchedTarget *t) {
  return (SchedIssueModel){t->issue_width,
                           {t->alu_units, t->fp_units, t->mem_units}};
}

static inline void sched_issue_advance_uops(SchedIssueState *st, unsigned ready_cyc,
                                            unsigned u_kind, unsigned uops,
                                            const SchedIssueModel *m) {
  if (!uops) uops = 1u;
  if (uops > m->width) uops = m->width;
  if (ready_cyc > st->cyc) {
    st->cyc = ready_cyc;
    st->issued = 0;
    st->unit[0] = st->unit[1] = st->unit[2] = 0;
  } else if (st->issued + uops > m->width ||
             (m->cap[u_kind] > 0 && st->unit[u_kind] >= m->cap[u_kind])) {
    st->cyc++;
    st->issued = 0;
    st->unit[0] = st->unit[1] = st->unit[2] = 0;
  }
  st->issued += uops;
  st->unit[u_kind]++;
}

static inline void sched_issue_advance(SchedIssueState *st, unsigned ready_cyc,
                                       unsigned u_kind, const SchedIssueModel *m) {
  sched_issue_advance_uops(st, ready_cyc, u_kind, 1u, m);
}

static inline unsigned op_uops(const AirValue *v, const AirSchedTarget *t) {
  if (t && t->op_costs && t->op_costs[v->op].lat)
    return t->op_costs[v->op].uops ? (unsigned)t->op_costs[v->op].uops : 1u;
  return 1u;
}

/* True when x86-64 can fold `load_v` (single-use load/vget or addressing add)
 * directly into consumer `use_v` as a memory operand or SIB/disp addressing
 * mode when kept adjacent. Hoisting it early breaks the fold and adds +1 reg. */
static inline int x64_foldable_mem_pair(const AirValue *load_v, const AirValue *use_v) {
  if (load_v->op == AIR_LOAD || load_v->op == AIR_VGET) {
    switch (use_v->op) {
    case AIR_FADD: case AIR_FSUB: case AIR_FMUL: case AIR_FDIV:
    case AIR_ADD: case AIR_SUB: case AIR_AND: case AIR_OR: case AIR_XOR:
    case AIR_ICMP:
      return 1;
    default: return 0;
    }
  }
  if (load_v->op == AIR_ADD && (use_v->op == AIR_LOAD || use_v->op == AIR_STORE))
    return 1;
  return 0;
}

static int rp_excess(int gpr, int fpr, const AirSchedTarget *t) {
  int eg = gpr > (int)t->gpr_limit ? gpr - (int)t->gpr_limit : 0;
  int ef = fpr > (int)t->fpr_limit ? fpr - (int)t->fpr_limit : 0;
  return eg + ef;
}

static int rp_critical_limit(unsigned limit) {
  return limit > 2 ? (int)limit - 2 : 0;
}

static int rp_critical(int gpr, int fpr, const AirSchedTarget *t) {
  int cg_lim = rp_critical_limit(t->gpr_limit);
  int cf_lim = rp_critical_limit(t->fpr_limit);
  int cg = gpr > cg_lim ? gpr - cg_lim : 0;
  int cf = fpr > cf_lim ? fpr - cf_lim : 0;
  return cg + cf;
}

/* The current frontier's pressure terms are step-invariant: every candidate in
 * one scan shares them. Snapshot them once, including whether they already
 * exceed the critical limit, so the per-candidate code keeps its short-circuit
 * and only pays for the new side when pressure is actually in play. */
typedef struct {
  int crit_g, crit_f;
  int pressure;
  int excess, critical;
} SchedStepPressure;

static inline SchedStepPressure sched_step_pressure(int gpr, int fpr,
                                                    const AirSchedTarget *t) {
  SchedStepPressure p;
  p.crit_g = rp_critical_limit(t->gpr_limit);
  p.crit_f = rp_critical_limit(t->fpr_limit);
  p.pressure = gpr > p.crit_g || fpr > p.crit_f;
  p.excess = rp_excess(gpr, fpr, t);
  p.critical = rp_critical(gpr, fpr, t);
  return p;
}

static inline SchedCand make_sched_cand(unsigned u, int at_top,
                                        const SchedStepPressure *cur,
                                        int new_gpr, int new_fpr,
                                        int max_gpr, int max_fpr,
                                        unsigned ready_cyc, unsigned cur_cyc,
                                        unsigned unit_used, unsigned unit_cap,
                                        unsigned crit_path, unsigned slack,
                                        const AirSchedTarget *t) {
  int pressure = cur->pressure || new_gpr > cur->crit_g || new_fpr > cur->crit_f;
  int excess = pressure ? rp_excess(new_gpr, new_fpr, t) - cur->excess : 0;
  int critical = pressure ? rp_critical(new_gpr, new_fpr, t) - cur->critical : 0;
  return (SchedCand){
    .node = u, .at_top = at_top, .valid = 1,
    .excess_delta = excess,
    .critical_delta = critical,
    .max_delta = (new_gpr > max_gpr ? new_gpr - max_gpr : 0) +
                 (new_fpr > max_fpr ? new_fpr - max_fpr : 0),
    .stall = ready_cyc > cur_cyc ? ready_cyc - cur_cyc : 0,
    .unit_free = unit_cap == 0 || unit_used < unit_cap,
    .crit_path = crit_path,
    .slack = slack
  };
}

static int cand_better_tail(const SchedCand *try_c, const SchedCand *best) {
  int same_boundary = (try_c->at_top == best->at_top);
  if (same_boundary && try_c->stall != best->stall)
    return try_c->stall < best->stall;
  if (try_c->max_delta != best->max_delta)
    return try_c->max_delta < best->max_delta;
  if (same_boundary) {
    if (try_c->fold_defer != best->fold_defer)
      return try_c->fold_defer < best->fold_defer;
    if (try_c->unit_free != best->unit_free)
      return try_c->unit_free > best->unit_free;
    if (try_c->crit_path != best->crit_path)
      return try_c->crit_path > best->crit_path;
    if (try_c->slack != best->slack)
      return try_c->slack < best->slack;
    return try_c->at_top ? (try_c->node < best->node)
                         : (try_c->node > best->node);
  }
  if (try_c->stall != best->stall)
    return try_c->stall < best->stall;
  if (try_c->crit_path != best->crit_path)
    return try_c->crit_path > best->crit_path;
  return try_c->at_top && !best->at_top;
}
/* The two leading keys reject most candidates without a call. */
static inline int cand_better(const SchedCand *try_c, const SchedCand *best) {
  if (!best->valid) return 1;
  /* Compare the two priorities as signed fields: packing them into one
   * shifted key made the ordering depend on implementation-defined casts
   * (and was undefined while shifting a negative excess). */
  if (try_c->excess_delta != best->excess_delta)
    return try_c->excess_delta < best->excess_delta;
  if (try_c->critical_delta != best->critical_delta)
    return try_c->critical_delta < best->critical_delta;
  return cand_better_tail(try_c, best);
}

/* Keep the scheduled order only when it does not raise the pressure excess and
 * is not both slower and no lighter; otherwise restore source order. Returns
 * the cycle count of the order left in order_out, so callers need not replay
 * it a third time just to report the final estimate. */
static unsigned sched_accept_or_revert(unsigned *order_out, unsigned n,
                                       unsigned before_gpr, unsigned before_fpr,
                                       unsigned before_cyc,
                                       unsigned after_gpr, unsigned after_fpr,
                                       unsigned after_cyc,
                                       const AirSchedTarget *t,
                                       int is_apter64, AirSchedStats *stats) {
  int ex_before = rp_excess((int)before_gpr, (int)before_fpr, t);
  int ex_after = rp_excess((int)after_gpr, (int)after_fpr, t);
  /* On OoO targets with zero excess pressure, prefer identity on exact ties
   * unless latency or pressure strictly improves; on in-order targets keep the
   * latency-ordered tie-break so FULL vs FAST modes remain distinct. */
  int revert = ex_after > ex_before ||
               (ex_after == ex_before && after_cyc > before_cyc &&
                (after_gpr + after_fpr) >= (before_gpr + before_fpr));
  if (!revert && !t->prefer_latency && ex_after == ex_before &&
      after_cyc == before_cyc &&
      (after_gpr + after_fpr) >= (before_gpr + before_fpr))
    revert = 1;
  if (revert) {
    for (unsigned i = 0; i < n; i++) order_out[i] = i;
    after_gpr = before_gpr;
    after_fpr = before_fpr;
    after_cyc = before_cyc;
  }
  if (stats) {
    if (is_apter64) stats->apter64_regions++;
    else stats->csr_regions++;
    if (before_gpr > stats->peak_gpr_before) stats->peak_gpr_before = before_gpr;
    if (after_gpr > stats->peak_gpr_after) stats->peak_gpr_after = after_gpr;
    if (before_fpr > stats->peak_fpr_before) stats->peak_fpr_before = before_fpr;
    if (after_fpr > stats->peak_fpr_after) stats->peak_fpr_after = after_fpr;
    stats->crit_cycles_before += before_cyc;
    stats->crit_cycles_after += after_cyc;
  }
  return after_cyc;
}

/* Keep a conservative alias edge unless a shared-CIR certificate proves the
 * two AIR values independent; count each released edge once. */
static inline int sched_keep_alias_edge(const AirCirHazardCertificate *cert,
                                        const AirFunction *f,
                                        unsigned from, unsigned to,
                                        AirSchedStats *stats) {
  if (!cert || from >= f->nv || to >= f->nv ||
      !air_cir_certificate_proves_independent(cert, from, to))
    return 1;
  /* Revalidate: the values must still be the ones the certificate proved
   * about after any AIR optimization between production and scheduling. */
  int sf = -1, st = -1;
  for (uint32_t i = 0; i < cert->count; ++i) {
    if (cert->air_ids[i] == from) sf = (int)i;
    if (cert->air_ids[i] == to) st = (int)i;
  }
  if (sf < 0 || st < 0 ||
      cert->air_fps[sf] != air_value_fingerprint(&f->v[from]) ||
      cert->air_fps[st] != air_value_fingerprint(&f->v[to]))
    return 1;
  if (stats) stats->cert_edges_skipped++;
  return 0;
}

/* ---- Apter-64 Columnar Bitmask Fast Path (N <= 64, L1d-resident) ---- */
/* Per-edge latency matches CSR identically: SSA RAW uses lat[u], AirVar/Mem
 * RAW/WAW and trap ordering edges use 1, and WAR anti-dependences use 0. */
static inline unsigned edge_lat_apter64(unsigned u, unsigned v,
                                        const uint64_t *operands,
                                        const uint64_t *lat1_succs,
                                        const uint8_t *lat) {
  unsigned l = (operands[v] & (UINT64_C(1) << u)) ? lat[u] : 0;
  if ((lat1_succs[u] & (UINT64_C(1) << v)) && l < 1) l = 1;
  return l;
}

static void eval_order_apter64(const uint64_t *operands, const uint64_t *succs,
                               const uint64_t *lat1_succs,
                               const uint8_t *rc, const uint8_t *unit,
                               const uint8_t *lat, const uint8_t *uops,
                               const unsigned *init_rem, const unsigned *order,
                               unsigned n, const AirSchedTarget *t,
                               unsigned *peak_gpr_out, unsigned *peak_fpr_out,
                               unsigned *cycles_out) {
  unsigned rem[SCHED_APTER_MAX];
  unsigned ready_cyc[SCHED_APTER_MAX];
  for (unsigned i = 0; i < n; i++) {
    rem[i] = init_rem[i];
    ready_cyc[i] = 0;
  }
  int gpr = 0, fpr = 0;
  unsigned peak_g = 0, peak_f = 0;
  SchedIssueState iss = {0, 0, {0, 0, 0}};
  SchedIssueModel im = sched_issue_model(t);
  for (unsigned p = 0; p < n; p++) {
    unsigned u = order[p];
    sched_issue_advance_uops(&iss, ready_cyc[u], unit[u], uops[u], &im);
    if (rc[u] == RC_GPR && rem[u] > 0) gpr++;
    else if (rc[u] == RC_FPR && rem[u] > 0) fpr++;
    if (gpr > (int)peak_g) peak_g = (unsigned)gpr;
    if (fpr > (int)peak_f) peak_f = (unsigned)fpr;

    uint64_t inputs = operands[u];
    while (inputs) {
      unsigned op = (unsigned)__builtin_ctzll(inputs);
      inputs &= inputs - 1;
      if (rem[op] > 0 && --rem[op] == 0) {
        if (rc[op] == RC_GPR && gpr > 0) gpr--;
        else if (rc[op] == RC_FPR && fpr > 0) fpr--;
      }
    }
    uint64_t s = succs[u];
    while (s) {
      unsigned v = (unsigned)__builtin_ctzll(s);
      s &= s - 1;
      unsigned arr = iss.cyc + edge_lat_apter64(u, v, operands, lat1_succs, lat);
      if (arr > ready_cyc[v]) ready_cyc[v] = arr;
    }
  }
  *peak_gpr_out = peak_g;
  *peak_fpr_out = peak_f;
  *cycles_out = iss.cyc + 1;
}

/* Reusable per-function scratch for AirVar dependency tracking across
 * scheduling windows (eliminates per-window malloc/calloc/free cycles). */
typedef struct {
  unsigned *var_last;
  uint64_t *var_readers;
  unsigned *var_reader_head;
  unsigned cap;
  unsigned var_last_buf[64];
  uint64_t var_readers_buf[64];
  unsigned var_reader_head_buf[64];
} SchedVarScratch;

static void sched_var_scratch_init(SchedVarScratch *s) {
  s->var_last = s->var_last_buf;
  s->var_readers = s->var_readers_buf;
  s->var_reader_head = s->var_reader_head_buf;
  s->cap = 64;
}

static int sched_var_scratch_ensure(SchedVarScratch *s, unsigned nvars) {
  if (nvars <= s->cap) return 1;
  unsigned *nl = (unsigned *)malloc(nvars * sizeof *nl);
  uint64_t *nr = (uint64_t *)malloc(nvars * sizeof *nr);
  unsigned *nh = (unsigned *)malloc(nvars * sizeof *nh);
  if (!nl || !nr || !nh) {
    free(nl); free(nr); free(nh);
    return 0;
  }
  if (s->var_last != s->var_last_buf) free(s->var_last);
  if (s->var_readers != s->var_readers_buf) free(s->var_readers);
  if (s->var_reader_head != s->var_reader_head_buf) free(s->var_reader_head);
  s->var_last = nl;
  s->var_readers = nr;
  s->var_reader_head = nh;
  s->cap = nvars;
  return 1;
}

static void sched_var_scratch_free(SchedVarScratch *s) {
  if (s->var_last != s->var_last_buf) free(s->var_last);
  if (s->var_readers != s->var_readers_buf) free(s->var_readers);
  if (s->var_reader_head != s->var_reader_head_buf) free(s->var_reader_head);
}

static int schedule_window_apter64(const AirFunction *f,
                                   const AirAllocation *alloc,
                                   const AirAaFacts *aa,
                                   unsigned block_idx, unsigned win_lo,
                                   unsigned win_hi, const AirSchedTarget *t,
                                   const unsigned *block_last_use,
                                   int bidirectional, int boost_exit,
                                   SchedVarScratch *vs,
                                   unsigned *order_out, AirSchedStats *stats,
                                   unsigned *cycles_out) {
  unsigned n = win_hi - win_lo;
  /* Only [0,n) is used; clearing that prefix instead of the whole
   * SCHED_APTER_MAX arrays matters because most windows are small. */
  uint64_t preds[SCHED_APTER_MAX];
  uint64_t succs[SCHED_APTER_MAX];
  uint64_t lat1_succs[SCHED_APTER_MAX];
  uint64_t operands[SCHED_APTER_MAX];
  uint16_t depth[SCHED_APTER_MAX];
  uint16_t height[SCHED_APTER_MAX];
  uint16_t slack[SCHED_APTER_MAX];
  unsigned top_ready_cyc[SCHED_APTER_MAX];
  unsigned bot_ready_cyc[SCHED_APTER_MAX];
  unsigned init_rem[SCHED_APTER_MAX];
  uint8_t rc[SCHED_APTER_MAX];
  uint8_t uops[SCHED_APTER_MAX];
  uint8_t unit[SCHED_APTER_MAX];
  uint8_t lat[SCHED_APTER_MAX];
  uint8_t live_out[SCHED_APTER_MAX];
  const AirBlock *b = &f->block[block_idx];
  unsigned win_blk_off = win_lo - b->start;
  /* Optional shared-CIR certificate for this block: memory pairs it proves
   * independent skip the conservative alias edge below. */
  const AirCirHazardCertificate *cert =
      (t->hazard_certs && block_idx < t->nhazard_certs)
          ? &t->hazard_certs[block_idx] : NULL;

  unsigned min_v = f->nvars, max_v = 0;
  for (unsigned i = 0; i < n; i++) {
    unsigned gid = win_lo + i;
    const AirValue *v = &f->v[gid];
    preds[i] = succs[i] = lat1_succs[i] = 0;
    depth[i] = height[i] = slack[i] = 0;
    top_ready_cyc[i] = bot_ready_cyc[i] = 0;
    init_rem[i] = 0;
    live_out[i] = 0;
    if ((v->op == AIR_VGET || v->op == AIR_VSET) && f->nvars) {
      unsigned vid = (unsigned)v->imm;
      if (vid < min_v) min_v = vid;
      if (vid >= max_v) max_v = vid + 1u;
    }
    int live = !alloc || !alloc->last || alloc->last[gid] != 0;
    rc[i] = value_reg_class(v, live);
    unit[i] = (uint8_t)op_unit(v, t);
    lat[i] = (uint8_t)op_latency(v, t);
    uops[i] = (uint8_t)op_uops(v, t);
    if (block_last_use[win_blk_off + i] > win_hi) {
      live_out[i] = 1;
      init_rem[i] = 1;
    }
  }

  unsigned *var_last = NULL;
  uint64_t *var_readers = NULL;
  if (min_v < max_v) {
    if (!sched_var_scratch_ensure(vs, f->nvars)) return 0;
    var_last = vs->var_last;
    var_readers = vs->var_readers;
    memset(var_readers + min_v, 0, (max_v - min_v) * sizeof *var_readers);
    for (unsigned v = min_v; v < max_v; v++) var_last[v] = SCHED_NONE;
  }

  SchedOpBuf op_buf;
  op_buf_init(&op_buf);

  MemAccess loads[SCHED_APTER_MAX];
  MemAccess stores[SCHED_APTER_MAX];
  unsigned nloads = 0, nstores = 0;
  unsigned last_trap = SCHED_NONE, last_arg = SCHED_NONE;

#define APTER_ADD_EDGE(from_, to_, is_lat1_, is_war_) do { \
    unsigned f__ = (from_), t__ = (to_); \
    if (f__ != SCHED_NONE && f__ != t__) { \
      preds[t__] |= (UINT64_C(1) << f__); \
      succs[f__] |= (UINT64_C(1) << t__); \
      if (is_lat1_) lat1_succs[f__] |= (UINT64_C(1) << t__); \
      (void)(is_war_); \
    } \
  } while (0)

  for (unsigned i = 0; i < n; i++) {
    unsigned gid = win_lo + i;
    const AirValue *v = &f->v[gid];

    if (!collect_window_ops(f, gid, win_lo, win_hi, &op_buf)) {
      op_buf_free(&op_buf);
      if (f->nvars > 64) { free(var_last); free(var_readers); }
      return 0;
    }
    for (unsigned j = 0; j < op_buf.n; j++) {
      unsigned op = op_buf.data[j];
      init_rem[op]++;
      APTER_ADD_EDGE(op, i, 0, 0);
    }
    /* Only SSA edges consume registers. Snapshot them before adding
     * variable, memory, trap, and ABI-arg ordering constraints to this row. */
    operands[i] = preds[i];

    /* Incoming AIR_ARG reads live ABI parameter registers before any later
     * fixed-register clobbers (div/shift/alloc); never sink AIR_ARG below them. */
    if (last_arg != SCHED_NONE) APTER_ADD_EDGE(last_arg, i, 0, 0);
    if (v->op == AIR_ARG) last_arg = i;

    if (v->op == AIR_VGET && f->nvars) {
      unsigned vid = (unsigned)v->imm;
      APTER_ADD_EDGE(var_last[vid], i, 1, 0);
      var_readers[vid] |= (UINT64_C(1) << i);
    } else if (v->op == AIR_VSET && f->nvars) {
      unsigned vid = (unsigned)v->imm;
      APTER_ADD_EDGE(var_last[vid], i, 1, 0);
      uint64_t rm = var_readers[vid];
      while (rm) {
        unsigned r = (unsigned)__builtin_ctzll(rm);
        rm &= rm - 1;
        APTER_ADD_EDGE(r, i, 0, 1);
      }
      var_readers[vid] = 0;
      var_last[vid] = i;
    }

    MemKind mk = classify_mem(f, v);
    if (mk == MEM_LOAD) {
      MemAccess ma = make_mem_access(f, aa, gid, i);
      /* Arbitrary pointer loads may fault and must stay ordered after prior
       * traps; direct frame-slot loads are guaranteed non-faulting. */
      if (!ma.is_frame) APTER_ADD_EDGE(last_trap, i, 1, 0);
      for (unsigned s = 0; s < nstores; s++)
        if (mem_may_alias_counted(aa, &ma, &stores[s], stats) &&
            sched_keep_alias_edge(cert, f, win_lo + stores[s].node, win_lo + i, stats))
          APTER_ADD_EDGE(stores[s].node, i,
                         (t->prefer_latency || mem_must_alias(aa, &ma, &stores[s])) ? 1 : 0, 0);
      if (nloads < SCHED_APTER_MAX) loads[nloads++] = ma;
    } else if (mk == MEM_STORE) {
      MemAccess ma = make_mem_access(f, aa, gid, i);
      APTER_ADD_EDGE(last_trap, i, 1, 0);
      for (unsigned s = 0; s < nstores; s++)
        if (mem_may_alias_counted(aa, &ma, &stores[s], stats) &&
            sched_keep_alias_edge(cert, f, win_lo + stores[s].node, win_lo + i, stats))
          APTER_ADD_EDGE(stores[s].node, i,
                         (t->prefer_latency || mem_must_alias(aa, &ma, &stores[s])) ? 1 : 0, 0);
      for (unsigned l = 0; l < nloads; l++)
        if (mem_may_alias_counted(aa, &ma, &loads[l], stats) &&
            sched_keep_alias_edge(cert, f, win_lo + loads[l].node, win_lo + i, stats))
          APTER_ADD_EDGE(loads[l].node, i, 0, 1);
      /* Transitive collapse is only sound when this store cannot be proven
       * disjoint from ANY prior or future access:
       *  - !cert && !ma.is_frame
       *  - no AirAaFacts, or (!aa->frame_no_escape && !aa->obj_frame_private &&
       *    !ma.acc.frame.known && !ma.acc.root && !ma.acc.type_tag && !ma.tbaa_tag).
       * When aa->frame_no_escape or aa->obj_frame_private is set, an opaque
       * non-frame store is disjoint from private-frame entries and must not
       * evict them (otherwise a later store to that same private slot loses
       * its WAR/WAW edge). */
      if (!cert && !ma.is_frame &&
          (!aa || (!aa->frame_no_escape && !aa->obj_frame_private &&
                   !ma.acc.frame.known && !ma.acc.root &&
                   !ma.acc.type_tag && !ma.tbaa_tag))) {
        nloads = 0;
        nstores = 0;
        stores[nstores++] = ma;
      } else {
        /* Same exact frame range overwrites the prior store's transitive edge. */
        int replaced = 0;
        if (ma.is_frame && !cert) {
          for (unsigned s = 0; s < nstores; s++) {
            if (stores[s].is_frame && stores[s].off == ma.off &&
                stores[s].width == ma.width) {
              stores[s] = ma;
              replaced = 1;
              break;
            }
          }
        }
        if (!replaced && nstores < SCHED_APTER_MAX) stores[nstores++] = ma;
      }
    } else if (mk == MEM_RMW) {
      AirAaAccess wrds[3], wwr = {0};
      unsigned wnrd = 0;
      int whw = 0;
      int wide_ok = aa &&
          air_aa_wide_op_accesses(aa, f, win_lo + i, wrds, &wnrd, &wwr, &whw) &&
          nstores + (unsigned)whw <= SCHED_APTER_MAX &&
          nloads + wnrd <= SCHED_APTER_MAX;
      if (wide_ok) {
        APTER_ADD_EDGE(last_trap, i, 1, 0);
        for (unsigned s = 0; s < nstores; s++) {
          int may = (whw && !air_aa_access_disjoint(&stores[s].acc, &wwr));
          for (unsigned r = 0; !may && r < wnrd; r++)
            if (!air_aa_access_disjoint(&stores[s].acc, &wrds[r])) may = 1;
          if (may) APTER_ADD_EDGE(stores[s].node, i, 1, 0);
          else if (stats) stats->aa_edges_skipped++;
        }
        if (whw) {
          for (unsigned l = 0; l < nloads; l++) {
            if (!air_aa_access_disjoint(&loads[l].acc, &wwr))
              APTER_ADD_EDGE(loads[l].node, i, 0, 1);
            else if (stats)
              stats->aa_edges_skipped++;
          }
          MemAccess wma = {.node = i, .is_frame = (uint8_t)wwr.frame.known,
                           .width = (uint8_t)wwr.width,
                           .off = wwr.frame.offset, .acc = wwr};
          stores[nstores++] = wma;
        }
        for (unsigned r = 0; r < wnrd; r++) {
          MemAccess rma = {.node = i, .is_frame = (uint8_t)wrds[r].frame.known,
                           .width = (uint8_t)wrds[r].width,
                           .off = wrds[r].frame.offset, .acc = wrds[r]};
          loads[nloads++] = rma;
        }
      } else {
        MemAccess ma = {0};
        ma.node = i;
        APTER_ADD_EDGE(last_trap, i, 1, 0);
        for (unsigned s = 0; s < nstores; s++) APTER_ADD_EDGE(stores[s].node, i, 1, 0);
        for (unsigned l = 0; l < nloads; l++) APTER_ADD_EDGE(loads[l].node, i, 0, 1);
        nloads = 0; nstores = 0;
        stores[nstores++] = ma;
      }
    } else if (mk == MEM_TRAP) {
      APTER_ADD_EDGE(last_trap, i, 1, 0);
      for (unsigned s = 0; s < nstores; s++) APTER_ADD_EDGE(stores[s].node, i, 1, 0);
      for (unsigned l = 0; l < nloads; l++)
        if (!loads[l].is_frame) APTER_ADD_EDGE(loads[l].node, i, 1, 0);
      last_trap = i;
    }
  }
#undef APTER_ADD_EDGE

  op_buf_free(&op_buf);

  unsigned max_path = 0;
  for (unsigned i = 0; i < n; i++) {
    uint16_t dep = 0;
    uint64_t pm = preds[i];
    while (pm) {
      unsigned p = (unsigned)__builtin_ctzll(pm);
      pm &= pm - 1;
      uint16_t c = (uint16_t)(depth[p] + edge_lat_apter64(p, i, operands, lat1_succs, lat));
      if (c > dep) dep = c;
    }
    depth[i] = dep;
  }
  for (unsigned idx = n; idx > 0; idx--) {
    unsigned i = idx - 1;
    uint16_t h = lat[i];
    if (boost_exit && air_exit_has_value(b->exit) && b->result == win_lo + i)
      h = (uint16_t)(h + 4);
    uint64_t sm = succs[i];
    while (sm) {
      unsigned v = (unsigned)__builtin_ctzll(sm);
      sm &= sm - 1;
      uint16_t c = (uint16_t)(height[v] + edge_lat_apter64(i, v, operands, lat1_succs, lat));
      if (c > h) h = c;
    }
    height[i] = h;
    if ((unsigned)depth[i] + h > max_path) max_path = (unsigned)depth[i] + h;
  }
  for (unsigned i = 0; i < n; i++) {
    unsigned tot = (unsigned)depth[i] + height[i];
    slack[i] = (uint16_t)(max_path > tot ? max_path - tot : 0);
  }

  uint64_t top_done = 0, bot_done = 0, sched_mask = 0;
  uint64_t top_ready = 0, bot_ready = 0;
  /* Shape is already a 64-bit Apter mask. Track just the live pressure
   * transitions: top inputs consumed for the last time and bottom inputs
   * not already live. Constants/effect-only defs are never registers.
   * Keep the original iteration order, candidate comparator and DAG. */
  uint64_t single_use=0, bot_live_mask=0, gpr_mask=0, fpr_mask=0;
  unsigned rem_top[SCHED_APTER_MAX];
  uint8_t live_bot[SCHED_APTER_MAX];
  int top_gpr = 0, top_fpr = 0, top_max_g = 0, top_max_f = 0;
  int bot_gpr = 0, bot_fpr = 0, bot_max_g = 0, bot_max_f = 0;

  for (unsigned i = 0; i < n; i++) {
    rem_top[i] = init_rem[i];
    uint64_t bit=UINT64_C(1)<<i;
    if(rc[i]==RC_GPR)gpr_mask|=bit;
    else if(rc[i]==RC_FPR)fpr_mask|=bit;
    if(rem_top[i]==1)single_use|=bit;
    if (preds[i] == 0) top_ready |= (UINT64_C(1) << i);
    /* The bottom frontier is only read by the bidirectional fold. */
    if (!bidirectional) continue;
    live_bot[i] = live_out[i];
    if (live_bot[i]) {
      bot_live_mask|=bit;
      if (rc[i] == RC_GPR) bot_gpr++;
      else if (rc[i] == RC_FPR) bot_fpr++;
    }
    if (succs[i] == 0) bot_ready |= (UINT64_C(1) << i);
  }
  bot_max_g = bot_gpr;
  bot_max_f = bot_fpr;

  unsigned top_pos = 0, bot_pos = n;
  SchedIssueState top_iss = {0, 0, {0, 0, 0}};
  SchedIssueState bot_iss = {0, 0, {0, 0, 0}};
  SchedIssueModel im = sched_issue_model(t);
  /* Top candidates are always compared first with other top candidates.
   * Their in-boundary ordering is lexicographic. A bottom pick leaves all
   * top scores and the top frontier unchanged except for removing itself.
   * Cache only the winner, recomputing when that winner is consumed. Do
   * not reduce or reorder the bottom fold: its first comparison may be
   * against a top candidate and uses different cross-boundary priorities. */
  SchedCand top_best = {.valid = 0}, bot_cache[SCHED_APTER_MAX];
  int bot_dirty = 1;

  while (top_pos < bot_pos) {
    uint64_t tr0 = top_ready & ~sched_mask;
    if (!bidirectional && tr0 && !(tr0 & (tr0 - 1))) {
      top_best = (SchedCand){.valid = 1, .at_top = 1, .node = (unsigned)__builtin_ctzll(tr0)};
    } else if (!top_best.valid || (sched_mask & (UINT64_C(1) << top_best.node))) {
      top_best.valid = 0;
      SchedStepPressure top_step = sched_step_pressure(top_gpr, top_fpr, t);
      uint64_t tr = tr0;
      while (tr) {
        unsigned u = (unsigned)__builtin_ctzll(tr);
        tr &= tr - 1;
        int dg = 0, df = 0;
        if (rc[u] == RC_GPR && rem_top[u] > 0) dg++;
        else if (rc[u] == RC_FPR && rem_top[u] > 0) df++;
        uint64_t dying = operands[u] & single_use;
        if (dying) {
          dg -= __builtin_popcountll(dying & gpr_mask);
          df -= __builtin_popcountll(dying & fpr_mask);
        }
        SchedCand c = make_sched_cand(u, 1, &top_step,
                            top_gpr + dg, top_fpr + df,
                            top_max_g, top_max_f, top_ready_cyc[u], top_iss.cyc,
                            top_iss.unit[unit[u]], im.cap[unit[u]],
                            height[u], slack[u], t);
        /* Target-specific x86-64 addressing/mem-operand folding preservation:
         * defer hoisting a single-use foldable load/addr while its sole
         * consumer still has other unscheduled operands, keeping it adjacent. */
        if (t->op_costs == agner_x64 && (single_use & (UINT64_C(1) << u))) {
          uint64_t sm = succs[u];
          if (sm && !(sm & (sm - 1))) {
            unsigned sv = (unsigned)__builtin_ctzll(sm);
            if ((operands[sv] & (UINT64_C(1) << u)) &&
                ((operands[sv] & ~sched_mask) != (UINT64_C(1) << u)) &&
                x64_foldable_mem_pair(&f->v[win_lo + u], &f->v[win_lo + sv]))
              c.fold_defer = 1;
          }
        }
        if (cand_better(&c, &top_best)) top_best = c;
      }
    }
    SchedCand best = top_best;

    if (bidirectional) {
      SchedStepPressure bot_step = sched_step_pressure(bot_gpr, bot_fpr, t);
      uint64_t br = bot_ready & ~sched_mask;
      while (br) {
        unsigned u = (unsigned)__builtin_ctzll(br);
        br &= br - 1;
        SchedCand c;
        if (bot_dirty) {
          int dg = 0, df = 0;
          if (live_bot[u]) {
            if (rc[u] == RC_GPR) dg--;
            else if (rc[u] == RC_FPR) df--;
          }
          uint64_t born = operands[u] & ~bot_live_mask;
          if (born) {
            dg += __builtin_popcountll(born & gpr_mask);
            df += __builtin_popcountll(born & fpr_mask);
          }
          c = make_sched_cand(u, 0, &bot_step,
                              bot_gpr + dg, bot_fpr + df,
                              bot_max_g, bot_max_f, bot_ready_cyc[u], bot_iss.cyc,
                              bot_iss.unit[unit[u]], im.cap[unit[u]],
                              depth[u], slack[u], t);
          bot_cache[u] = c;
        } else {
          c = bot_cache[u];
        }
        if (cand_better(&c, &best)) best = c;
      }
      bot_dirty = 0;
    }

    if (!best.valid) {
      for (unsigned i = 0; i < n; i++) order_out[i] = i;
      return 1;
    }

    unsigned u = best.node;
    uint64_t ubit = UINT64_C(1) << u;
    sched_mask |= ubit;

    if (best.at_top) {
      order_out[top_pos++] = u;
      top_best.valid = 0;
      top_done |= ubit;
      sched_issue_advance_uops(&top_iss, top_ready_cyc[u], unit[u], uops[u], &im);
      if (rc[u] == RC_GPR && rem_top[u] > 0) top_gpr++;
      else if (rc[u] == RC_FPR && rem_top[u] > 0) top_fpr++;
      if (top_gpr > top_max_g) top_max_g = top_gpr;
      if (top_fpr > top_max_f) top_max_f = top_fpr;
      uint64_t inputs = operands[u];
      while (inputs) {
        unsigned op = (unsigned)__builtin_ctzll(inputs);
        inputs &= inputs - 1;
        if (rem_top[op] > 0) {
          uint64_t bit=UINT64_C(1)<<op;
          if(--rem_top[op] == 0) {
            single_use &= ~bit;
            if (rc[op] == RC_GPR && top_gpr > 0) top_gpr--;
            else if (rc[op] == RC_FPR && top_fpr > 0) top_fpr--;
          } else if(rem_top[op]==1)single_use|=bit;
        }
      }
      uint64_t sm = succs[u] & ~sched_mask;
      while (sm) {
        unsigned v = (unsigned)__builtin_ctzll(sm);
        sm &= sm - 1;
        unsigned arr = top_iss.cyc + edge_lat_apter64(u, v, operands, lat1_succs, lat);
        if (arr > top_ready_cyc[v]) top_ready_cyc[v] = arr;
        if ((preds[v] & ~top_done) == 0) top_ready |= (UINT64_C(1) << v);
      }
    } else {
      order_out[--bot_pos] = u;
      bot_dirty = 1;
      bot_done |= ubit;
      sched_issue_advance_uops(&bot_iss, bot_ready_cyc[u], unit[u], uops[u], &im);
      if (live_bot[u]) {
        live_bot[u] = 0;
        bot_live_mask &= ~ubit;
        if (rc[u] == RC_GPR && bot_gpr > 0) bot_gpr--;
        else if (rc[u] == RC_FPR && bot_fpr > 0) bot_fpr--;
      }
      uint64_t inputs = operands[u];
      while (inputs) {
        unsigned op = (unsigned)__builtin_ctzll(inputs);
        inputs &= inputs - 1;
        if (!live_bot[op]) {
          live_bot[op] = 1;
          bot_live_mask |= UINT64_C(1)<<op;
          if (rc[op] == RC_GPR) bot_gpr++;
          else if (rc[op] == RC_FPR) bot_fpr++;
        }
      }
      if (bot_gpr > bot_max_g) bot_max_g = bot_gpr;
      if (bot_fpr > bot_max_f) bot_max_f = bot_fpr;
      uint64_t pm = preds[u] & ~sched_mask;
      while (pm) {
        unsigned p = (unsigned)__builtin_ctzll(pm);
        pm &= pm - 1;
        unsigned arr = bot_iss.cyc + edge_lat_apter64(p, u, operands, lat1_succs, lat);
        if (arr > bot_ready_cyc[p]) bot_ready_cyc[p] = arr;
        if ((succs[p] & ~bot_done) == 0) bot_ready |= (UINT64_C(1) << p);
      }
    }
  }

  int identity = 1;
  for (unsigned i = 0; i < n; i++)
    if (order_out[i] != i) { identity = 0; break; }
  /* Skip both eval_order_apter64 replays when nothing moved and caller
   * neither requests stats nor needs a cycle count for cert comparison. */
  if (identity && !stats && !cycles_out) return 1;
  unsigned orig_order[SCHED_APTER_MAX];
  for (unsigned i = 0; i < n; i++) orig_order[i] = i;
  unsigned before_gpr = 0, before_fpr = 0, before_cyc = 0;
  eval_order_apter64(operands, succs, lat1_succs, rc, unit, lat, uops, init_rem,
                     orig_order, n, t, &before_gpr, &before_fpr, &before_cyc);
  unsigned after_gpr = before_gpr, after_fpr = before_fpr, after_cyc = before_cyc;
  if (!identity)
    eval_order_apter64(operands, succs, lat1_succs, rc, unit, lat, uops, init_rem,
                       order_out, n, t, &after_gpr, &after_fpr, &after_cyc);
  unsigned final_cyc = sched_accept_or_revert(
      order_out, n, before_gpr, before_fpr, before_cyc,
      after_gpr, after_fpr, after_cyc, t, 1, stats);
  if (cycles_out) *cycles_out = final_cyc;
  return 1;
}

/* ---- CSR Fallback for Large Regions (64 < N <= 256) ---- */
typedef struct { unsigned to, next; uint8_t lat; } SchedEdge;
typedef struct {
  unsigned out_head, in_head, preds_left, succs_left;
  unsigned depth, height, slack, top_ready_cyc, bot_ready_cyc, rem_uses;
  uint8_t rc, unit, lat, live_out, scheduled;
} SchedNode;
typedef struct {
  unsigned n;
  SchedNode *nodes;
  SchedEdge *out_edges, *in_edges;
  unsigned nedge, ecap;
} SchedDag;

static int dag_add_edge(SchedDag *d, unsigned from, unsigned to, unsigned lat) {
  if (from == SCHED_NONE || from == to) return 1;
  for (unsigned e = d->nodes[from].out_head; e != SCHED_NONE; e = d->out_edges[e].next) {
    if (d->out_edges[e].to == to) {
      if (lat > d->out_edges[e].lat) {
        d->out_edges[e].lat = (uint8_t)lat;
        for (unsigned r = d->nodes[to].in_head; r != SCHED_NONE; r = d->in_edges[r].next) {
          if (d->in_edges[r].to == from) { d->in_edges[r].lat = (uint8_t)lat; break; }
        }
      }
      return 1;
    }
  }
  if (d->nedge == d->ecap) {
    size_t cap = d->ecap ? (size_t)d->ecap * 2 : (size_t)d->n * 4 + 16;
    if (cap > UINT32_MAX / 2) return 0;
    SchedEdge *oe = (SchedEdge *)realloc(d->out_edges, cap * sizeof *oe);
    if (!oe) return 0;
    d->out_edges = oe;
    SchedEdge *ie = (SchedEdge *)realloc(d->in_edges, cap * sizeof *ie);
    if (!ie) return 0;
    d->in_edges = ie;
    d->ecap = (unsigned)cap;
  }
  unsigned idx = d->nedge++;
  uint8_t l8 = lat > 255 ? 255 : (uint8_t)lat;
  d->out_edges[idx] = (SchedEdge){to, d->nodes[from].out_head, l8};
  d->nodes[from].out_head = idx;
  d->in_edges[idx] = (SchedEdge){from, d->nodes[to].in_head, l8};
  d->nodes[to].in_head = idx;
  d->nodes[to].preds_left++;
  d->nodes[from].succs_left++;
  return 1;
}

/* Memory and variable ordering edges are also in the DAG, so they cannot
   stand in for the SSA operand list when tracking register pressure. Keep
   each instruction's unique in-window operand list once per window without
   capping per-instruction operand counts. */
_Static_assert(SCHED_WINDOW_FULL <= UINT8_MAX + 1,
               "CSR window operands must fit in a byte");

/* Keep insertion order, but walk only live entries.  Candidate tie-breaking
 * can compare across the two ends of the window, so do not sort by node ID
 * or swap with the last entry when a node is selected. */
typedef struct {
  uint64_t active[(SCHED_WINDOW_FULL + 63) / 64];
  unsigned groups, count;
  uint8_t node[SCHED_WINDOW_FULL];
  uint16_t pos[SCHED_WINDOW_FULL];
} SchedReady;
static inline void ready_push(SchedReady *q, unsigned node) {
  unsigned i = q->count++;
  q->node[i] = (uint8_t)node;
  q->pos[node] = (uint16_t)i;
  q->active[i / 64] |= UINT64_C(1) << (i % 64);
  q->groups |= 1u << (i / 64);
}
static inline void ready_remove(SchedReady *q, unsigned node) {
  unsigned i = q->pos[node];
  if (i == SCHED_WINDOW_FULL) return;
  unsigned group = i / 64;
  q->active[group] &= ~(UINT64_C(1) << (i % 64));
  if (!q->active[group]) q->groups &= ~(1u << group);
}



typedef struct {
  uint8_t stack[512];
  uint8_t *data;
  unsigned n;
  unsigned cap;
  unsigned off[SCHED_WINDOW_FULL];
  unsigned cnt[SCHED_WINDOW_FULL];
} SchedWinOps;

static void win_ops_init(SchedWinOps *w) {
  w->data = w->stack;
  w->n = 0;
  w->cap = (unsigned)(sizeof w->stack);
}

static void win_ops_free(SchedWinOps *w) {
  if (w->data != w->stack) free(w->data);
  w->data = w->stack;
  w->n = 0;
  w->cap = (unsigned)(sizeof w->stack);
}

static int win_ops_record(SchedWinOps *w, unsigned node, const SchedOpBuf *buf) {
  w->off[node] = w->n;
  w->cnt[node] = buf->n;
  if (!buf->n) return 1;
  if (buf->n > UINT32_MAX - w->n) return 0;
  unsigned need = w->n + buf->n;
  if (need > w->cap) {
    unsigned ncap = w->cap;
    while (ncap < need) {
      if (ncap > UINT32_MAX / 2) return 0;
      ncap *= 2;
    }
    uint8_t *nd;
    if (w->data == w->stack) {
      nd = (uint8_t *)malloc(ncap);
      if (!nd) return 0;
      memcpy(nd, w->stack, w->n);
    } else {
      nd = (uint8_t *)realloc(w->data, ncap);
      if (!nd) return 0;
    }
    w->data = nd;
    w->cap = ncap;
  }
  for (unsigned j = 0; j < buf->n; j++) w->data[w->n++] = (uint8_t)buf->data[j];
  return 1;
}

static void eval_order_csr(const SchedDag *d, const SchedWinOps *win_ops,
                           const unsigned *order, unsigned n,
                           const AirSchedTarget *t,
                           unsigned *peak_gpr_out, unsigned *peak_fpr_out,
                           unsigned *cycles_out) {
  unsigned rem[SCHED_WINDOW_FULL], ready_cyc[SCHED_WINDOW_FULL];
  for (unsigned i = 0; i < n; i++) {
    rem[i] = d->nodes[i].rem_uses;
    ready_cyc[i] = 0;
  }
  int gpr = 0, fpr = 0;
  unsigned peak_g = 0, peak_f = 0;
  SchedIssueState iss = {0, 0, {0, 0, 0}};
  SchedIssueModel im = sched_issue_model(t);
  for (unsigned p = 0; p < n; p++) {
    unsigned u = order[p];
    sched_issue_advance(&iss, ready_cyc[u], d->nodes[u].unit, &im);
    if (d->nodes[u].rc == RC_GPR && rem[u] > 0) gpr++;
    else if (d->nodes[u].rc == RC_FPR && rem[u] > 0) fpr++;
    if (gpr > (int)peak_g) peak_g = (unsigned)gpr;
    if (fpr > (int)peak_f) peak_f = (unsigned)fpr;
    const uint8_t *ops = win_ops->data + win_ops->off[u];
    unsigned nops = win_ops->cnt[u];
    for (unsigned j = 0; j < nops; j++) {
      unsigned op = ops[j];
      if (rem[op] > 0 && --rem[op] == 0) {
        if (d->nodes[op].rc == RC_GPR && gpr > 0) gpr--;
        else if (d->nodes[op].rc == RC_FPR && fpr > 0) fpr--;
      }
    }
    for (unsigned e = d->nodes[u].out_head; e != SCHED_NONE; e = d->out_edges[e].next) {
      unsigned v = d->out_edges[e].to;
      unsigned arr = iss.cyc + d->out_edges[e].lat;
      if (arr > ready_cyc[v]) ready_cyc[v] = arr;
    }
  }
  *peak_gpr_out = peak_g;
  *peak_fpr_out = peak_f;
  *cycles_out = iss.cyc + 1;
}

typedef struct {
  SchedNode nodes[SCHED_WINDOW_FULL];
  unsigned var_reader_next[SCHED_WINDOW_FULL];
  MemAccess loads[SCHED_MEM_TRACK_MAX];
  MemAccess stores[SCHED_MEM_TRACK_MAX];
  unsigned orig_order[SCHED_WINDOW_FULL];
  SchedReady top_ready;
  SchedReady bot_ready;
  unsigned rem_top[SCHED_WINDOW_FULL];
  uint8_t live_bot[SCHED_WINDOW_FULL];
} SchedCsrWorkspace;

static int schedule_window_csr(const AirFunction *f, const AirAllocation *alloc,
                               const AirAaFacts *aa,
                               unsigned block_idx, unsigned win_lo,
                               unsigned win_hi, const AirSchedTarget *t,
                               const unsigned *block_last_use,
                               int bidirectional, int boost_exit,
                               SchedVarScratch *vs,
                               unsigned *order_out, AirSchedStats *stats,
                               unsigned *cycles_out) {
  unsigned n = win_hi - win_lo;
  SchedCsrWorkspace *ws = (SchedCsrWorkspace *)calloc(1, sizeof *ws);
  if (!ws) return 0;
  SchedNode *nodes = ws->nodes;
  SchedDag d = {n, nodes, NULL, NULL, 0, 0};
  const AirBlock *b = &f->block[block_idx];
  unsigned win_blk_off = win_lo - b->start;
  /* Optional shared-CIR certificate for this block: memory pairs it proves
   * independent skip the conservative alias edge below. */
  const AirCirHazardCertificate *cert =
      (t->hazard_certs && block_idx < t->nhazard_certs)
          ? &t->hazard_certs[block_idx] : NULL;

  unsigned min_v = f->nvars, max_v = 0;
  for (unsigned i = 0; i < n; i++) {
    unsigned gid = win_lo + i;
    const AirValue *v = &f->v[gid];
    if ((v->op == AIR_VGET || v->op == AIR_VSET) && f->nvars) {
      unsigned vid = (unsigned)v->imm;
      if (vid < min_v) min_v = vid;
      if (vid >= max_v) max_v = vid + 1u;
    }
    int live = !alloc || !alloc->last || alloc->last[gid] != 0;
    uint8_t lo = block_last_use[win_blk_off + i] > win_hi;
    nodes[i] = (SchedNode){
      .out_head = SCHED_NONE, .in_head = SCHED_NONE,
      .rem_uses = lo ? 1u : 0u,
      .rc = value_reg_class(v, live), .unit = (uint8_t)op_unit(v, t),
      .lat = (uint8_t)op_latency(v, t), .live_out = lo
    };
  }

  unsigned *var_reader_next = ws->var_reader_next;
  unsigned *var_last_set = NULL, *var_reader_head = NULL;
  if (min_v < max_v) {
    if (!sched_var_scratch_ensure(vs, f->nvars)) { free(ws); return 0; }
    var_last_set = vs->var_last;
    var_reader_head = vs->var_reader_head;
    for (unsigned v = min_v; v < max_v; v++) {
      var_last_set[v] = SCHED_NONE;
      var_reader_head[v] = SCHED_NONE;
    }
    for (unsigned i = 0; i < n; i++) var_reader_next[i] = SCHED_NONE;
  }

  SchedOpBuf op_buf;
  op_buf_init(&op_buf);
  SchedWinOps win_ops;
  win_ops_init(&win_ops);

  MemAccess *loads = ws->loads, *stores = ws->stores;
  unsigned nloads = 0, nstores = 0, last_trap = SCHED_NONE, last_arg = SCHED_NONE;
  int ok = 1;

  for (unsigned i = 0; i < n && ok; i++) {
    unsigned gid = win_lo + i;
    const AirValue *v = &f->v[gid];
    if (!collect_window_ops(f, gid, win_lo, win_hi, &op_buf) ||
        !win_ops_record(&win_ops, i, &op_buf)) { ok = 0; break; }
    for (unsigned j = 0; j < op_buf.n && ok; j++) {
      unsigned op = op_buf.data[j];
      nodes[op].rem_uses++;
      ok = dag_add_edge(&d, op, i, nodes[op].lat);
    }
    if (ok && last_arg != SCHED_NONE) ok = dag_add_edge(&d, last_arg, i, 0);
    if (v->op == AIR_ARG) last_arg = i;
    if (v->op == AIR_VGET && var_last_set) {
      unsigned vid = (unsigned)v->imm;
      if (var_last_set[vid] != SCHED_NONE) ok = dag_add_edge(&d, var_last_set[vid], i, 1);
      var_reader_next[i] = var_reader_head[vid];
      var_reader_head[vid] = i;
    } else if (v->op == AIR_VSET && var_last_set) {
      unsigned vid = (unsigned)v->imm;
      if (var_last_set[vid] != SCHED_NONE) ok = dag_add_edge(&d, var_last_set[vid], i, 1);
      for (unsigned r = var_reader_head[vid]; r != SCHED_NONE && ok; r = var_reader_next[r])
        ok = dag_add_edge(&d, r, i, 0);
      var_reader_head[vid] = SCHED_NONE;
      var_last_set[vid] = i;
    }
    MemKind mk = classify_mem(f, v);
    if (mk == MEM_LOAD) {
      MemAccess ma = make_mem_access(f, aa, gid, i);
      if (!ma.is_frame && last_trap != SCHED_NONE)
        ok = dag_add_edge(&d, last_trap, i, 1);
      for (unsigned s = 0; s < nstores && ok; s++)
        if (mem_may_alias_counted(aa, &ma, &stores[s], stats) &&
            sched_keep_alias_edge(cert, f, win_lo + stores[s].node, win_lo + i, stats))
          ok = dag_add_edge(&d, stores[s].node, i,
                            (t->prefer_latency || mem_must_alias(aa, &ma, &stores[s])) ? 1 : 0);
      if (nloads < SCHED_MEM_TRACK_MAX) loads[nloads++] = ma;
    } else if (mk == MEM_STORE) {
      MemAccess ma = make_mem_access(f, aa, gid, i);
      if (last_trap != SCHED_NONE) ok = dag_add_edge(&d, last_trap, i, 1);
      for (unsigned s = 0; s < nstores && ok; s++)
        if (mem_may_alias_counted(aa, &ma, &stores[s], stats) &&
            sched_keep_alias_edge(cert, f, win_lo + stores[s].node, win_lo + i, stats))
          ok = dag_add_edge(&d, stores[s].node, i,
                            (t->prefer_latency || mem_must_alias(aa, &ma, &stores[s])) ? 1 : 0);
      for (unsigned l = 0; l < nloads && ok; l++)
        if (mem_may_alias_counted(aa, &ma, &loads[l], stats) &&
            sched_keep_alias_edge(cert, f, win_lo + loads[l].node, win_lo + i, stats))
          ok = dag_add_edge(&d, loads[l].node, i, 0);
      /* Transitive collapse is only sound when this store cannot be proven
       * disjoint from ANY prior or future access (see Apter-64 comment). */
      if (!cert && !ma.is_frame &&
          (!aa || (!aa->frame_no_escape && !aa->obj_frame_private &&
                   !ma.acc.frame.known && !ma.acc.root &&
                   !ma.acc.type_tag && !ma.tbaa_tag))) {
        nloads = 0;
        nstores = 0;
        stores[nstores++] = ma;
      } else {
        int replaced = 0;
        if (ma.is_frame && !cert) {
          for (unsigned s = 0; s < nstores; s++) {
            if (stores[s].is_frame && stores[s].off == ma.off &&
                stores[s].width == ma.width) {
              stores[s] = ma;
              replaced = 1;
              break;
            }
          }
        }
        if (!replaced && nstores < SCHED_MEM_TRACK_MAX) stores[nstores++] = ma;
      }
    } else if (mk == MEM_RMW) {
      AirAaAccess wrds[3], wwr = {0};
      unsigned wnrd = 0;
      int whw = 0;
      int wide_ok = aa &&
          air_aa_wide_op_accesses(aa, f, win_lo + i, wrds, &wnrd, &wwr, &whw) &&
          nstores + (unsigned)whw <= SCHED_MEM_TRACK_MAX &&
          nloads + wnrd <= SCHED_MEM_TRACK_MAX;
      if (wide_ok) {
        if (last_trap != SCHED_NONE) ok = dag_add_edge(&d, last_trap, i, 1);
        for (unsigned s = 0; s < nstores && ok; s++) {
          int may = (whw && !air_aa_access_disjoint(&stores[s].acc, &wwr));
          for (unsigned r = 0; !may && r < wnrd; r++)
            if (!air_aa_access_disjoint(&stores[s].acc, &wrds[r])) may = 1;
          if (may) ok = dag_add_edge(&d, stores[s].node, i, 1);
          else if (stats) stats->aa_edges_skipped++;
        }
        if (whw) {
          for (unsigned l = 0; l < nloads && ok; l++) {
            if (!air_aa_access_disjoint(&loads[l].acc, &wwr))
              ok = dag_add_edge(&d, loads[l].node, i, 0);
            else if (stats)
              stats->aa_edges_skipped++;
          }
          MemAccess wma = {.node = i, .is_frame = (uint8_t)wwr.frame.known,
                           .width = (uint8_t)wwr.width,
                           .off = wwr.frame.offset, .acc = wwr};
          stores[nstores++] = wma;
        }
        for (unsigned r = 0; r < wnrd; r++) {
          MemAccess rma = {.node = i, .is_frame = (uint8_t)wrds[r].frame.known,
                           .width = (uint8_t)wrds[r].width,
                           .off = wrds[r].frame.offset, .acc = wrds[r]};
          loads[nloads++] = rma;
        }
      } else {
        MemAccess ma = {0};
        ma.node = i;
        if (last_trap != SCHED_NONE) ok = dag_add_edge(&d, last_trap, i, 1);
        for (unsigned s = 0; s < nstores && ok; s++) ok = dag_add_edge(&d, stores[s].node, i, 1);
        for (unsigned l = 0; l < nloads && ok; l++) ok = dag_add_edge(&d, loads[l].node, i, 0);
        nloads = 0; nstores = 0; stores[nstores++] = ma;
      }
    } else if (mk == MEM_TRAP) {
      if (last_trap != SCHED_NONE) ok = dag_add_edge(&d, last_trap, i, 1);
      for (unsigned s = 0; s < nstores && ok; s++) ok = dag_add_edge(&d, stores[s].node, i, 1);
      for (unsigned l = 0; l < nloads && ok; l++)
        if (!loads[l].is_frame) ok = dag_add_edge(&d, loads[l].node, i, 1);
      last_trap = i;
    }
  }
  op_buf_free(&op_buf);
  if (!ok) {
    win_ops_free(&win_ops);
    free(d.out_edges); free(d.in_edges);
    free(ws);
    return 0;
  }

  unsigned max_path = 0;
  for (unsigned i = 0; i < n; i++) {
    unsigned dep = 0;
    for (unsigned e = nodes[i].in_head; e != SCHED_NONE; e = d.in_edges[e].next) {
      unsigned c = nodes[d.in_edges[e].to].depth + d.in_edges[e].lat;
      if (c > dep) dep = c;
    }
    nodes[i].depth = dep;
  }
  for (unsigned idx = n; idx > 0; idx--) {
    unsigned i = idx - 1;
    unsigned h = nodes[i].lat;
    if (boost_exit && air_exit_has_value(b->exit) && b->result == win_lo + i) h += 4;
    for (unsigned e = nodes[i].out_head; e != SCHED_NONE; e = d.out_edges[e].next) {
      unsigned c = nodes[d.out_edges[e].to].height + d.out_edges[e].lat;
      if (c > h) h = c;
    }
    nodes[i].height = h;
    if (nodes[i].depth + h > max_path) max_path = nodes[i].depth + h;
  }
  for (unsigned i = 0; i < n; i++) {
    unsigned tot = nodes[i].depth + nodes[i].height;
    nodes[i].slack = max_path > tot ? max_path - tot : 0;
  }

  unsigned *orig_order = ws->orig_order;
  for (unsigned i = 0; i < n; i++) orig_order[i] = i;
  unsigned before_gpr = 0, before_fpr = 0, before_cyc = 0;
  eval_order_csr(&d, &win_ops, orig_order, n, t,
                 &before_gpr, &before_fpr, &before_cyc);

  SchedReady *top_ready = &ws->top_ready;
  SchedReady *bot_ready = &ws->bot_ready;
  unsigned *rem_top = ws->rem_top;
  uint8_t *live_bot = ws->live_bot;
  int top_gpr = 0, top_fpr = 0, top_max_g = 0, top_max_f = 0;
  int bot_gpr = 0, bot_fpr = 0, bot_max_g = 0, bot_max_f = 0;
  for (unsigned i = 0; i < n; i++) {
    rem_top[i] = nodes[i].rem_uses;
    live_bot[i] = nodes[i].live_out;
    if (live_bot[i]) {
      if (nodes[i].rc == RC_GPR) bot_gpr++;
      else if (nodes[i].rc == RC_FPR) bot_fpr++;
    }
    top_ready->pos[i] = bot_ready->pos[i] = SCHED_WINDOW_FULL;
    if (nodes[i].preds_left == 0) ready_push(top_ready, i);
    if (nodes[i].succs_left == 0) ready_push(bot_ready, i);
  }
  bot_max_g = bot_gpr; bot_max_f = bot_fpr;
  unsigned top_pos = 0, bot_pos = n;
  SchedIssueState top_iss = {0, 0, {0, 0, 0}};
  SchedIssueState bot_iss = {0, 0, {0, 0, 0}};
  SchedIssueModel im = sched_issue_model(t);

  while (top_pos < bot_pos) {
    SchedCand best = {.valid = 0};
    SchedStepPressure top_step = sched_step_pressure(top_gpr, top_fpr, t);
    for (unsigned groups = top_ready->groups; groups; groups &= groups - 1) {
      unsigned group = (unsigned)__builtin_ctz(groups);
      for (uint64_t active = top_ready->active[group]; active; active &= active - 1) {
        unsigned r = group * 64 + (unsigned)__builtin_ctzll(active);
        unsigned u = top_ready->node[r];
        int dg = 0, df = 0;
        if (nodes[u].rc == RC_GPR && rem_top[u] > 0) dg++;
        else if (nodes[u].rc == RC_FPR && rem_top[u] > 0) df++;
        const uint8_t *ops = win_ops.data + win_ops.off[u];
        unsigned nops = win_ops.cnt[u];
        for (unsigned j = 0; j < nops; j++) {
          unsigned op = ops[j];
          if (rem_top[op] == 1) {
            if (nodes[op].rc == RC_GPR) dg--;
            else if (nodes[op].rc == RC_FPR) df--;
          }
        }
        SchedCand c = make_sched_cand(u, 1, &top_step,
                                      top_gpr + dg, top_fpr + df,
                                      top_max_g, top_max_f, nodes[u].top_ready_cyc, top_iss.cyc,
                                      top_iss.unit[nodes[u].unit], im.cap[nodes[u].unit],
                                      nodes[u].height, nodes[u].slack, t);
        if (cand_better(&c, &best)) best = c;
      }
    }
    if (bidirectional) {
      SchedStepPressure bot_step = sched_step_pressure(bot_gpr, bot_fpr, t);
      for (unsigned groups = bot_ready->groups; groups; groups &= groups - 1) {
        unsigned group = (unsigned)__builtin_ctz(groups);
        for (uint64_t active = bot_ready->active[group]; active; active &= active - 1) {
          unsigned r = group * 64 + (unsigned)__builtin_ctzll(active);
          unsigned u = bot_ready->node[r];
          int dg = 0, df = 0;
          if (live_bot[u]) {
            if (nodes[u].rc == RC_GPR) dg--;
            else if (nodes[u].rc == RC_FPR) df--;
          }
          const uint8_t *ops = win_ops.data + win_ops.off[u];
          unsigned nops = win_ops.cnt[u];
          for (unsigned j = 0; j < nops; j++) {
            unsigned op = ops[j];
            if (!live_bot[op]) {
              if (nodes[op].rc == RC_GPR) dg++;
              else if (nodes[op].rc == RC_FPR) df++;
            }
          }
          SchedCand c = make_sched_cand(u, 0, &bot_step,
                                        bot_gpr + dg, bot_fpr + df,
                                        bot_max_g, bot_max_f, nodes[u].bot_ready_cyc, bot_iss.cyc,
                                        bot_iss.unit[nodes[u].unit], im.cap[nodes[u].unit],
                                        nodes[u].depth, nodes[u].slack, t);
          if (cand_better(&c, &best)) best = c;
        }
      }
    }
    if (!best.valid) {
      for (unsigned i = 0; i < n; i++) order_out[i] = i;
      win_ops_free(&win_ops);
      free(d.out_edges); free(d.in_edges);
      free(ws);
      return 1;
    }
    unsigned u = best.node;
    nodes[u].scheduled = 1;
    ready_remove(top_ready, u);
    ready_remove(bot_ready, u);
    if (best.at_top) {
      order_out[top_pos++] = u;
      sched_issue_advance(&top_iss, nodes[u].top_ready_cyc, nodes[u].unit, &im);
      if (nodes[u].rc == RC_GPR && rem_top[u] > 0) top_gpr++;
      else if (nodes[u].rc == RC_FPR && rem_top[u] > 0) top_fpr++;
      if (top_gpr > top_max_g) top_max_g = top_gpr;
      if (top_fpr > top_max_f) top_max_f = top_fpr;
      const uint8_t *ops = win_ops.data + win_ops.off[u];
      unsigned nops = win_ops.cnt[u];
      for (unsigned j = 0; j < nops; j++) {
        unsigned op = ops[j];
        if (rem_top[op] > 0 && --rem_top[op] == 0) {
          if (nodes[op].rc == RC_GPR && top_gpr > 0) top_gpr--;
          else if (nodes[op].rc == RC_FPR && top_fpr > 0) top_fpr--;
        }
      }
      for (unsigned e = nodes[u].out_head; e != SCHED_NONE; e = d.out_edges[e].next) {
        unsigned v = d.out_edges[e].to;
        unsigned arr = top_iss.cyc + d.out_edges[e].lat;
        if (arr > nodes[v].top_ready_cyc) nodes[v].top_ready_cyc = arr;
        if (nodes[v].preds_left > 0 && --nodes[v].preds_left == 0 && !nodes[v].scheduled)
          ready_push(top_ready, v);
      }
    } else {
      order_out[--bot_pos] = u;
      sched_issue_advance(&bot_iss, nodes[u].bot_ready_cyc, nodes[u].unit, &im);
      if (live_bot[u]) {
        live_bot[u] = 0;
        if (nodes[u].rc == RC_GPR && bot_gpr > 0) bot_gpr--;
        else if (nodes[u].rc == RC_FPR && bot_fpr > 0) bot_fpr--;
      }
      const uint8_t *ops = win_ops.data + win_ops.off[u];
      unsigned nops = win_ops.cnt[u];
      for (unsigned j = 0; j < nops; j++) {
        unsigned op = ops[j];
        if (!live_bot[op]) {
          live_bot[op] = 1;
          if (nodes[op].rc == RC_GPR) bot_gpr++;
          else if (nodes[op].rc == RC_FPR) bot_fpr++;
        }
      }
      if (bot_gpr > bot_max_g) bot_max_g = bot_gpr;
      if (bot_fpr > bot_max_f) bot_max_f = bot_fpr;
      for (unsigned e = nodes[u].in_head; e != SCHED_NONE; e = d.in_edges[e].next) {
        unsigned p = d.in_edges[e].to;
        unsigned arr = bot_iss.cyc + d.in_edges[e].lat;
        if (arr > nodes[p].bot_ready_cyc) nodes[p].bot_ready_cyc = arr;
        if (nodes[p].succs_left > 0 && --nodes[p].succs_left == 0 && !nodes[p].scheduled)
          ready_push(bot_ready, p);
      }
    }
  }

  unsigned after_gpr = before_gpr, after_fpr = before_fpr, after_cyc = before_cyc;
  int identity = 1;
  for (unsigned i = 0; i < n; i++)
    if (order_out[i] != i) { identity = 0; break; }
  if (!identity)
    eval_order_csr(&d, &win_ops, order_out, n, t,
                   &after_gpr, &after_fpr, &after_cyc);
  unsigned final_cyc = sched_accept_or_revert(
      order_out, n, before_gpr, before_fpr, before_cyc,
      after_gpr, after_fpr, after_cyc, t, 0, stats);
  if (cycles_out) *cycles_out = final_cyc;
  win_ops_free(&win_ops);
  free(d.out_edges); free(d.in_edges);
  free(ws);
  return 1;
}

int air_schedule_with_residency(AirFunction *f, AirAllocation *alloc,
                                 const AirSchedTarget *tgt, AirSchedMode mode,
                                 AirSchedStats *stats,const uint8_t *loop_hint,const AirSchedResidency *pressure) {
  if (stats) memset(stats, 0, sizeof *stats);
  if (!f || !tgt || mode == AIR_SCHED_MODE_OFF) return 1;
  if (!air_sched_target_valid(tgt)) return 0;
  int label_sched=0;
  if (!air_can_schedule(f)) {
    if(!(f->x64_opt_flags&AIR_X64_OPT_LABEL_SCHED)||f->npins||f->has_setjmp||
       f->x64_gnu_setjmp||f->x64_debug||f->x64_cfi||f->bc_fail_fn||
       f->ncir_hazard_certs||tgt->nhazard_certs||!air_valid(f)||
       !air_closed_elf_labels_after_valid(f,NULL)) {
      /* Even when full instruction scheduling declines due to closed computed-goto
       * ELF label marks, still run same-block store-to-load forwarding & RLE
       * (in-place, preserving all label anchors and instruction order). */
      if ((f->x64_opt_flags & AIR_X64_OPT_STRICT_ALIAS) && f->nb && f->nv &&
          !f->npins && !f->has_setjmp && !f->x64_gnu_setjmp && !f->bc_fail_fn &&
          (f->skip_verify || air_valid(f)) &&
          air_closed_elf_labels_after_valid(f, NULL)) {
        AirAaFacts aa_facts = {0};
        const AirAaFacts *aa = air_aa_facts_build(f, &aa_facts) ? &aa_facts : NULL;
        unsigned forwarded = 0;
        int ok_rle = air_aa_eliminate_redundant_loads(f, aa, &forwarded);
        air_aa_facts_dispose(&aa_facts);
        if (!ok_rle) return 0;
        if (stats) stats->aa_loads_forwarded = forwarded;
        if (forwarded && alloc && alloc->last)
          for (unsigned k = 0; k < f->nb; k++) air_liveness_block(f, alloc, &f->block[k]);
      }
      return 1;
    }
    label_sched=1;
  }
  if (!f->nb || !f->nv) return 1;

  /* A copy is transparent only for bits present in both its source and
   * result. Retargeting extends the source's lifetime and can kill the
   * copy; refresh the caller's snapshot even if no scheduling window runs. */
  AirPassState *ps = tgt->pass_state && tgt->pass_state->f == f ? tgt->pass_state : NULL;
  int peeled = 0;
  for (unsigned k = 0; k < f->nb; ++k) {
    const AirBlock *b = &f->block[k];
    int changed = 0;
    for (unsigned i = b->start; i < b->end; ++i) {
      AirValue *v = &f->v[i];
      if ((v->op != AIR_SEXT && v->op != AIR_ZEXT) || v->a < b->start || v->a >= i)
        continue;
      const AirValue *copy = &f->v[v->a];
      if (copy->op != AIR_COPY || copy->a < b->start || copy->a >= v->a ||
          (v->aux != 1 && v->aux != 2 && v->aux != 4))
        continue;
      unsigned bits = (unsigned)v->aux * 8u;
      if (air_int_width(copy->type) < bits || air_int_width(f->v[copy->a].type) < bits)
        continue;
      v->a = copy->a;
      changed = 1;
    }
    if (changed) {
      peeled = 1;
      if (alloc && alloc->last) air_liveness_block(f, alloc, b);
    }
  }
  if (peeled) air_pass_invalidate(ps, AIR_MUT_VALUES);

  uint8_t in_loop_buf[256];
  uint8_t *in_loop = loop_hint ? NULL : f->nb <= sizeof in_loop_buf ? in_loop_buf : (uint8_t *)malloc(f->nb);
  if (!loop_hint&&!in_loop) return 0;
  const uint8_t *loops=loop_hint?loop_hint:in_loop;
  /* Reverse suffix-min computes the exact backward-edge loop span mask
   * (exists k >= i with backward JMP/JNZ target[k] <= i) plus max_blk_len
   * in Theta(B) time and O(1) extra space instead of O(B^2). */
  unsigned max_blk_len = 0, min_tgt = f->nb;
  for (unsigned k = f->nb; k-- > 0;) {
    const AirBlock *b = &f->block[k];
    unsigned len = b->end - b->start;
    if (len > max_blk_len) max_blk_len = len;
    if(!loop_hint) {
      if ((b->exit == AIR_JMP || b->exit == AIR_JNZ) &&
          b->target <= k && b->target < min_tgt) min_tgt = b->target;
      if (b->exit == AIR_JNZ) {
        unsigned ft = air_jnz_false(b, k);
        if (ft <= k && ft < min_tgt) min_tgt = ft;
      }
      in_loop[k] = min_tgt <= k;
    }
  }
  if (max_blk_len < 4) { if (in_loop&&in_loop!=in_loop_buf) free(in_loop); return 1; }

  /* Opt-in pointer-root facts: restrict-root disambiguation in the memory
   * dependence edges and redundant-load elimination. Without the knob the
   * scheduler keeps its historical conservative answer. The facts builder
   * yields an empty set (all roots unknown) when there is no restrict info. */
  AirAaFacts aa_facts = {0};
  const AirAaFacts *aa = NULL;
  int strict_alias = !label_sched && (f->x64_opt_flags & AIR_X64_OPT_STRICT_ALIAS) != 0;
  if (strict_alias) {
    if (ps) aa = air_ps_aa(ps);
    else if (air_aa_facts_build(f, &aa_facts)) aa = &aa_facts;
  }
  unsigned rle_forwarded = 0;
  if (strict_alias) {
    unsigned forwarded = 0;
    if (!air_aa_eliminate_redundant_loads(f, aa, &forwarded)) {
      if (in_loop&&in_loop!=in_loop_buf) free(in_loop);
      air_aa_facts_dispose(&aa_facts);
      return 0;
    }
    rle_forwarded = forwarded;
    if (stats) stats->aa_loads_forwarded = forwarded;
    /* Forwarding adds uses to earlier values and removes the later load, so
     * any caller liveness snapshot is stale. Recompute it per block; a
     * missing snapshot stays missing (the scheduler only uses it for
     * pressure estimates). */
    if (forwarded && alloc && alloc->last)
      for (unsigned k = 0; k < f->nb; k++) air_liveness_block(f, alloc, &f->block[k]);
  }

  unsigned old_to_new_buf[128], last_use_buf[128];
  AirValue tmp_v_buf[128];
  unsigned *old_to_new = max_blk_len <= 128 ? old_to_new_buf : (unsigned *)malloc(max_blk_len * sizeof *old_to_new);
  AirValue *tmp_v = max_blk_len <= 128 ? tmp_v_buf : (AirValue *)malloc(max_blk_len * sizeof *tmp_v);
  unsigned *last_use = max_blk_len <= 128 ? last_use_buf : (unsigned *)malloc(max_blk_len * sizeof *last_use);
  if (!old_to_new || !tmp_v || !last_use) {
    if (in_loop&&in_loop!=in_loop_buf) free(in_loop);
    if (old_to_new != old_to_new_buf) free(old_to_new);
    if (tmp_v != tmp_v_buf) free(tmp_v);
    if (last_use != last_use_buf) free(last_use);
    air_aa_facts_dispose(&aa_facts);
    return 0;
  }

  AeGraph *eg_scratch = NULL;
  SchedVarScratch var_scratch;
  sched_var_scratch_init(&var_scratch);
  int ok = 1;
  unsigned compacted = 0;
  int any_reordered = 0, any_egraph = 0;
  for (unsigned k = 0; k < f->nb; k++) {
    AirBlock *b = &f->block[k];
    if (compacted) eg_slide_block(f, b, alloc, compacted);
    /* Finish closing earlier gaps even when later scratch allocation fails. */
    if (!ok) {
      if (!compacted) break;
      continue;
    }
    unsigned len = b->end - b->start;
    if (len < 4) continue;
    if (stats) stats->blocks_considered++;

    AirSchedTarget effective=*tgt;
    if(pressure){
      unsigned g=pressure[k].gpr,h=pressure[k].fpr;
      effective.gpr_limit=g<effective.gpr_limit?effective.gpr_limit-g:1;
      effective.fpr_limit=h<effective.fpr_limit?effective.fpr_limit-h:1;
    }
    const AirSchedTarget *window_target=&effective;
    int is_hot = 0;
    if (f->block_counts) {
      uint32_t entry_cnt = f->block_counts[0];
      uint32_t cnt = f->block_counts[k];
      if (entry_cnt > 0 && cnt == 0) {
        if (stats) stats->blocks_pgo_skipped++;
        continue;
      }
      is_hot = (cnt > entry_cnt) || (cnt >= 4 && loops[k]) || (cnt >= 16);
    } else {
      /* Decouple loop hotness from f->is_aot in EGRAPH mode so cold AOT
       * setup/error blocks still get AEGraph peepholes but skip O(n^2) list
       * scheduling on OoO targets; AIR_SCHED_MODE_FULL keeps explicit full AOT. */
      is_hot = pressure ? pressure[k].hot : (loops[k] || (f->is_aot && mode == AIR_SCHED_MODE_FULL));
    }

    if (mode == AIR_SCHED_MODE_FAST && !is_hot && len > 64) {
      if (stats) stats->blocks_pgo_skipped++;
      continue;
    }

    if (stats) {
      stats->blocks_scheduled++;
      if (is_hot) stats->blocks_hot++;
    }

    int use_egraph = (mode == AIR_SCHED_MODE_EGRAPH) && (is_hot || f->is_aot);
    int bidir = (mode >= AIR_SCHED_MODE_FULL && is_hot);
    unsigned win_max = bidir ? SCHED_WINDOW_FULL : SCHED_WINDOW_FAST;
    unsigned eg_win_max = (is_hot || f->is_aot) ? SCHED_WINDOW_FULL : win_max;
    int boost_exit = (b->exit == AIR_JNZ && !air_pgo_branch_biased(f, k));

    compute_block_last_use(f, b, last_use);

    int egraph_changed = 0;
    /* Partition at MEM_BARRIER instructions (calls, atomics, volatile
     * accesses, bounds checks). E-graph and scheduling still optimize the
     * surrounding regions independently. Never move an access or trap across. */
    if (use_egraph) {
      /* Edits only shrink or reorder the already-visited prefix. Definitions
       * in the unvisited suffix and all of their later users (including call
       * operands and the block exit) shift left by the same amount. Compare
       * both IDs in the initial snapshot's coordinates; rebuild liveness
       * once below before list scheduling the rewritten block. */
      const unsigned snapshot_len = len;
      unsigned pos_in_blk = 0;
      while (pos_in_blk < len && ok) {
        if (classify_mem(f, &f->v[b->start + pos_in_blk]) == MEM_BARRIER) {
          pos_in_blk++;
          continue;
        }
        unsigned reg_end = pos_in_blk + 1;
        while (reg_end < len &&
               classify_mem(f, &f->v[b->start + reg_end]) != MEM_BARRIER)
          reg_end++;
        for (unsigned ws = pos_in_blk; ws < reg_end && ok; ) {
          unsigned we = ws + eg_win_max < reg_end ? ws + eg_win_max : reg_end;
          unsigned saved = 0;
          if (we - ws >= 4) {
            unsigned shift = snapshot_len - len;
            int eg_rc = aegraph_optimize_region(f, k,
                                               b->start + ws, b->start + we,
                                               window_target, last_use + ws + shift,
                                               b->start + we + shift, &eg_scratch,
                                               &saved, stats);
            if (eg_rc < 0) { ok = 0; break; }
            if (eg_rc > 0) {
              egraph_changed = 1;
              if (saved > 0) {
                compacted += saved;
                len -= saved;
                reg_end -= saved;
              }
            }
          }
          ws = we - saved;
        }
        pos_in_blk = reg_end;
      }
      if (egraph_changed) {
        any_egraph = 1;
        if (alloc && alloc->last) air_liveness_block(f, alloc, b);
        if (len >= 4) compute_block_last_use(f, b, last_use);
      }
    }

    if (!ok || len < 4) continue;

    /* The identity copies are only needed once some window actually
     * reorders; most blocks keep their order and would pay a full
     * AirValue copy for nothing. */
    int tmp_ready = 0;
    int changed = 0;
    unsigned order[SCHED_WINDOW_FULL];
    unsigned pos_in_blk = 0;
    while (pos_in_blk < len && ok) {
      if (classify_mem(f, &f->v[b->start + pos_in_blk]) == MEM_BARRIER) {
        pos_in_blk++;
        continue;
      }
      unsigned reg_end = pos_in_blk + 1;
      while (reg_end < len &&
             classify_mem(f, &f->v[b->start + reg_end]) != MEM_BARRIER)
        reg_end++;
      for (unsigned ws = pos_in_blk; ws < reg_end && ok; ws += win_max) {
        unsigned we = ws + win_max < reg_end ? ws + win_max : reg_end;
        unsigned wlen = we - ws;
        if (wlen < 4) continue;
        /* On OoO targets in EGRAPH mode, cold non-loop blocks already got
         * AA/RLE and AEGraph peepholes above; skip the O(n^2) list scheduler
         * on cold setup/error blocks (keeps hot loops + in-order + FULL). */
        if (!window_target->prefer_latency && mode == AIR_SCHED_MODE_EGRAPH && !is_hot)
          continue;
        if ((mode == AIR_SCHED_MODE_FAST ||
             (!window_target->prefer_latency && mode == AIR_SCHED_MODE_EGRAPH)) &&
            wlen <= SCHED_WINDOW_FULL && !window_target->hazard_certs) {
          /* Compute peak live GPR/FPR pressure across this window in O(wlen).
           * On OoO superscalar targets (!prefer_latency: x86-64, AArch64, s390x),
           * hardware register renaming and the ROB already hide multi-cycle
           * load/mul latency dynamically; O(N^2) pre-RA list scheduling only pays
           * off when live pressure actually exceeds the register pool and would
           * cause spills. Skipping low-pressure windows saves compile time AND
           * preserves producer-consumer adjacency for x64 addressing-mode folding.
           * In-order / VLIW targets (prefer_latency: RV64, E2K) still schedule
           * whenever multi-cycle ops are present. */
          int has_multi_cycle = 0;
          uint8_t die_g[SCHED_WINDOW_FULL] = {0}, die_f[SCHED_WINDOW_FULL] = {0};
          int live_g = 0, live_f = 0, peak_g = 0, peak_f = 0;
          unsigned wlo = b->start + ws, whi = b->start + we;
          for (unsigned idx = 0; idx < wlen; idx++) {
            unsigned gid = wlo + idx;
            const AirValue *wv = &f->v[gid];
            if (window_target->prefer_latency && op_latency(wv, window_target) > window_target->lat_alu) {
              has_multi_cycle = 1;
              break;
            }
            int live = !alloc || !alloc->last || alloc->last[gid] != 0;
            uint8_t wrc = value_reg_class(wv, live);
            if (wrc == RC_GPR) {
              if (++live_g > peak_g) peak_g = live_g;
              unsigned lu = last_use[(wlo - b->start) + idx];
              if (lu > gid + 1 && lu - 1 < whi) die_g[lu - 1 - wlo]++;
            } else if (wrc == RC_FPR) {
              if (++live_f > peak_f) peak_f = live_f;
              unsigned lu = last_use[(wlo - b->start) + idx];
              if (lu > gid + 1 && lu - 1 < whi) die_f[lu - 1 - wlo]++;
            }
            /* An operand whose last use is at `idx` stays live through the
             * definition of `idx`, so release dying registers after recording
             * the peak. */
            live_g -= die_g[idx];
            live_f -= die_f[idx];
          }
          int ooo_under_budget = !window_target->prefer_latency &&
                                 peak_g <= (int)window_target->gpr_limit &&
                                 peak_f <= (int)window_target->fpr_limit;
          int ino_trivial = window_target->prefer_latency && !has_multi_cycle &&
                            peak_g + 3 < (int)window_target->gpr_limit &&
                            peak_f + 3 < (int)window_target->fpr_limit;
          if (ooo_under_budget || ino_trivial) {
            if (stats) {
              if ((unsigned)peak_g > stats->peak_gpr_before)
                stats->peak_gpr_before = (unsigned)peak_g;
              if ((unsigned)peak_g > stats->peak_gpr_after)
                stats->peak_gpr_after = (unsigned)peak_g;
              if ((unsigned)peak_f > stats->peak_fpr_before)
                stats->peak_fpr_before = (unsigned)peak_f;
              if ((unsigned)peak_f > stats->peak_fpr_after)
                stats->peak_fpr_after = (unsigned)peak_f;
            }
            continue;
          }
        }
        unsigned skipped_before = stats ? stats->cert_edges_skipped : 0;
        unsigned cyc = 0;
        unsigned *cyc_ptr = (window_target->hazard_certs && k < window_target->nhazard_certs) ? &cyc : NULL;
        if (wlen <= SCHED_APTER_MAX) {
          ok = schedule_window_apter64(f, alloc, aa, k, b->start + ws, b->start + we,
                                       window_target, last_use, bidir, boost_exit,
                                       &var_scratch, order, stats, cyc_ptr);
        } else {
          ok = schedule_window_csr(f, alloc, aa, k, b->start + ws, b->start + we,
                                   window_target, last_use, bidir, boost_exit,
                                   &var_scratch, order, stats, cyc_ptr);
        }
        /* A released edge is only kept when the final evaluated schedule is
         * strictly better than the one the conservative DAG would produce. */
        if (ok && window_target->hazard_certs && k < window_target->nhazard_certs &&
            (!stats || stats->cert_edges_skipped > skipped_before)) {
          unsigned order_alt[SCHED_WINDOW_FULL], cyc_alt = 0;
          AirSchedTarget base = *window_target;
          base.hazard_certs = NULL;
          base.nhazard_certs = 0;
          if (wlen <= SCHED_APTER_MAX)
            ok = schedule_window_apter64(f, alloc, aa, k, b->start + ws, b->start + we,
                                         &base, last_use, bidir, boost_exit,
                                         &var_scratch, order_alt, NULL, &cyc_alt);
          else
            ok = schedule_window_csr(f, alloc, aa, k, b->start + ws, b->start + we,
                                     &base, last_use, bidir, boost_exit,
                                     &var_scratch, order_alt, NULL, &cyc_alt);
          if (ok && cyc_alt <= cyc)
            memcpy(order, order_alt, wlen * sizeof *order);
        }
        if (!ok) break;
        int ident = 1;
        for (unsigned pos = 0; pos < wlen; pos++)
          if (order[pos] != pos) { ident = 0; break; }
        if (!ident) {
          if (!tmp_ready) {
            for (unsigned i = 0; i < len; i++) {
              old_to_new[i] = b->start + i;
              tmp_v[i] = f->v[b->start + i];
            }
            tmp_ready = 1;
          }
          changed = 1;
          for (unsigned pos = 0; pos < wlen; pos++) {
            old_to_new[ws + order[pos]] = b->start + ws + pos;
            tmp_v[ws + pos] = f->v[b->start + ws + order[pos]];
          }
        }
      }
      pos_in_blk = reg_end;
    }

    if (ok && changed) {
      any_reordered = 1;
      if (stats) stats->blocks_reordered++;
      /* AirSwitch/AirSwitchCase and AirRawAsm carry no AirValue indices.
       * Certified ELF labels remain block-leading memory barriers. */
      memcpy(f->v + b->start, tmp_v, len * sizeof *tmp_v);
      sched_remap_operands(f, b->start, b->end, b->start, b->end, 0, old_to_new);
      if (air_exit_has_value(b->exit))
        b->result = sched_remap_id(b->result, b->start, b->end, 0, old_to_new);
      if (alloc && alloc->last)
        air_liveness_block(f, alloc, b);
    }
  }

  if (compacted) {
    f->nv -= compacted;
    if (alloc && alloc->last) {
      memset(alloc->last + f->nv, 0, (size_t)compacted * sizeof *alloc->last);
      if (alloc->uses)
        memset(alloc->uses + f->nv, 0, (size_t)compacted * sizeof *alloc->uses);
    }
  }
  sched_var_scratch_free(&var_scratch);
  free(eg_scratch);
  if (in_loop&&in_loop!=in_loop_buf) free(in_loop);
  if (old_to_new != old_to_new_buf) free(old_to_new);
  if (tmp_v != tmp_v_buf) free(tmp_v);
  if (last_use != last_use_buf) free(last_use);
  air_aa_facts_dispose(&aa_facts);
  if (ps) {
    if (any_reordered || any_egraph || compacted)
      air_pass_invalidate(ps, AIR_MUT_VALUES | AIR_MUT_MEM);
    else if (rle_forwarded)
      air_pass_invalidate(ps, AIR_MUT_VALUES);
  }
  if(ok&&label_sched)ok=air_valid(f)&&air_closed_elf_labels_after_valid(f,NULL);
  return ok;
}

int air_schedule_with_loop_hints(AirFunction *f, AirAllocation *a,const AirSchedTarget *t,
                                 AirSchedMode m,AirSchedStats *s,const uint8_t *h) {
  return air_schedule_with_residency(f,a,t,m,s,h,NULL);
}

int air_schedule_with_target(AirFunction *f, AirAllocation *alloc,
                             const AirSchedTarget *tgt, AirSchedMode mode,
                             AirSchedStats *stats) {
  return air_schedule_with_loop_hints(f,alloc,tgt,mode,stats,NULL);
}

int air_schedule(AirFunction *f, AirAllocation *alloc, AirTarget target,
                 AirSchedMode mode, AirSchedStats *stats) {
  AirSchedTarget t = air_sched_target_default(target);
  return air_schedule_with_target(f, alloc, &t, mode, stats);
}
