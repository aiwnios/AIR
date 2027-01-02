/* Shared conservative opcode ordering/observation classification for the
 * scheduler and dead-store proofs. AIR_OP_MEM_BARRIER means the footprint
 * is opaque or the op has a separate architectural ordering requirement.
 * Value-specific metadata (volatile, raw-asm contract, known ranges) is
 * checked by each consumer before using its more precise path. */
#pragma once
#include "ir.h"
#include "memory_ops.h"

typedef enum {
  AIR_OP_MEM_NONE = 0,
  AIR_OP_MEM_LOAD,
  AIR_OP_MEM_STORE,
  AIR_OP_MEM_RMW,
  AIR_OP_MEM_TRAP,
  AIR_OP_MEM_BARRIER
} AirOpMemClass;

static inline AirOpMemClass air_mode_mem_class(AirOp op, int aux) {
  if ((op == AIR_V128_LANE_MEM) & air_lane_mem_le((unsigned)aux))
    return AIR_OP_MEM_BARRIER;
  switch (op) {
  case AIR_MEMORY:
  case AIR_MEMCHR:
  case AIR_STRLEN:
  {
    const AirMemoryContract *m = air_memory_contract(op, aux);
    if (!m) return AIR_OP_MEM_BARRIER;
    return m->write_mask ? (m->read_mask ? AIR_OP_MEM_RMW : AIR_OP_MEM_STORE)
                         : AIR_OP_MEM_LOAD;
  }
  case AIR_LOAD:
  case AIR_SVEC_LOAD:
  case AIR_X64_V256_MOVEMASK:
  case AIR_BYTE_SCAN_LUT:
  case AIR_CUSE:
  case AIR_V128_LOAD:
    return AIR_OP_MEM_LOAD;
  case AIR_STORE:
  case AIR_SVEC_STORE:
  case AIR_V128_STORE:
    return AIR_OP_MEM_STORE;
  case AIR_V128_BIN_MEM:
  case AIR_V128_BIN_RR:
  case AIR_V128_LANE_MEM:
  case AIR_V256_LANE_MEM:
#if AIR_EXPERIMENTAL_E2K_PACKED
  case AIR_V128_ARITH_MEM:
#endif
    return AIR_OP_MEM_RMW;
  case AIR_SDIV:
  case AIR_UDIV:
  case AIR_SMOD:
  case AIR_UMOD:
    return AIR_OP_MEM_TRAP;
  case AIR_STRCPY: case AIR_BYTE_XLAT: case AIR_BLIT_KEY8: /* Dynamic, multi-address read/write footprint. */
  case AIR_V256_FMADD_RR: case AIR_SVEC_FMADD: /* Observable FP status, like AIR_FMA. */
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
  case AIR_X64_V128_MOVEMASK:
  case AIR_X64_V128_SHR_BYTES:
  case AIR_X64_V128_MOVNTDQ:
  case AIR_RAW_ASM:
  case AIR_X64_PAUSE:
  case AIR_FENCE:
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
    return AIR_OP_MEM_BARRIER;
  /* Explicitly allow motion of register/constant/address-only operations.
   * VGET/VSET carry their own slot-order edges. PREFETCH is a nonfaulting
   * hint. Do not silently schedule future opcodes before their memory and
   * trap footprints have been classified. */
  case AIR_NOP: case AIR_ARG: case AIR_IMM: case AIR_COPY:
  case AIR_VGET: case AIR_VSET: case AIR_FRAME_ADDR: case AIR_PIN_ADDR:
  case AIR_DATA_ADDR: case AIR_SHORT_ADDR: case AIR_LADDR: case AIR_X64_ABS_ADDR32:
  case AIR_ZERO: case AIR_NEG: case AIR_BNOT: case AIR_SEXT: case AIR_ZEXT:
  case AIR_ADD: case AIR_SUB: case AIR_MUL: case AIR_UMULHI:
  case AIR_AND: case AIR_OR: case AIR_XOR: case AIR_SHL: case AIR_SHR: case AIR_SAR:
  case AIR_ICMP: case AIR_SELECT: case AIR_FADD: case AIR_FSUB: case AIR_FMUL:
  case AIR_FDIV: case AIR_FNEG: case AIR_FABS: case AIR_FSQRT: case AIR_FCMP:
  case AIR_I2F: case AIR_U2F: case AIR_F2I: case AIR_F2U: case AIR_FCONVERT:
  case AIR_BITCAST_I2F: case AIR_BITCAST_F2I:
  case AIR_WORD_BUILTIN: case AIR_X64_CRC32: case AIR_X64_BMI:
  case AIR_V128_LANE_RR: case AIR_V128_SPLAT_RR: case AIR_VEC_CMP_MASK:
  case AIR_SVEC_VL: case AIR_SVEC_SETVL: case AIR_SVEC_SPLAT: case AIR_SVEC_LANE:
  case AIR_SVEC_CMP_MASK: case AIR_SVEC_REDUCE: case AIR_SVEC_EXTRACT:
  case AIR_PREFETCH: case AIR_GF2P8AFFINE: case AIR_CLMUL:
    return AIR_OP_MEM_NONE;
  default:
    return AIR_OP_MEM_BARRIER;
  }
}

/* No store can be shown dead across an unmodeled read. The register-only
 * FP and scheduling fences below order instructions without observing the
 * private frame. Ordinary GPR/FP ops and nonfaulting prefetch stay cheap;
 * an unknown opcode inherits the conservative barrier default. */
static inline int air_mode_may_read_memory(AirOp op, int aux) {
  switch (op) {
  case AIR_FMA: case AIR_V256_FMADD_RR: case AIR_SVEC_FMADD:
  case AIR_X64_PAUSE: case AIR_C_REG_GUARD: case AIR_PIN_GET: case AIR_PIN_SET:
  case AIR_STACK_SAVE: case AIR_STACK_RESTORE:
    return 0;
  default: {
    AirOpMemClass k = air_mode_mem_class(op, aux);
    return k == AIR_OP_MEM_LOAD || k == AIR_OP_MEM_RMW || k == AIR_OP_MEM_BARRIER;
  }
  }
}

static inline AirOpMemClass air_value_mem_class(const AirValue *v) {
  return air_mode_mem_class(v->op, v->aux);
}
