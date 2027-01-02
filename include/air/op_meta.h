/* Unified single-source-of-truth opcode & mode metadata for AIR.
 *
 * Generates operand roles, result counts, mode/flag/form validation,
 * effect classification (reads/writes/traps/ordered/barrier), and the
 * canonical value use walker from one declarative table. Target costs
 * remain separate in src/arch/.../sched_model.inc. */
#pragma once
#include "ir.h"
#include "memory_ops.h"

/* Effect and property bitmask on each opcode family. */
enum {
  AIR_EFF_NONE      = 0u,
  AIR_EFF_READ_MEM  = 1u << 0,
  AIR_EFF_WRITE_MEM = 1u << 1,
  AIR_EFF_TRAP      = 1u << 2,
  AIR_EFF_ORDERED   = 1u << 3, /* volatile / atomic / fence / call ordering */
  AIR_EFF_BARRIER   = 1u << 4, /* opaque barrier (RAW_ASM, PAUSE, STACK_RESTORE, ...) */
  AIR_EFF_CONTROL   = 1u << 5, /* non-local control (WASM_LONGJMP, CALL, ...) */
  AIR_EFF_MULTI_RES = 1u << 6, /* produces 2+ results (extra via AIR_RESULT) */
  AIR_EFF_PURE      = 1u << 7  /* value-only pure computation, safely DCE/GVN/LICM-able */
};

/* Semantic operand roles (up to 3 inline operands a, b, c). */
typedef enum {
  AIR_ROLE_NONE = 0,
  AIR_ROLE_VAL,       /* ordinary scalar/vector SSA value */
  AIR_ROLE_ADDR,      /* base memory address */
  AIR_ROLE_INDEX,     /* scaled/extended address index */
  AIR_ROLE_DATA,      /* stored value / replacement */
  AIR_ROLE_COND,      /* boolean / mask condition */
  AIR_ROLE_LEN,       /* byte / lane length */
  AIR_ROLE_PRODUCER,  /* multi-result producer (AIR_RESULT) */
  AIR_ROLE_CARRY      /* explicit carry/borrow input */
} AirOperandRole;

typedef struct {
  int8_t arity;           /* 0..3, -1 = mode/call dependent */
  uint8_t nresults;       /* 0 = void/effect-only, 1 = single, 2 = pair (first + RESULT(1)) */
  uint8_t role[3];        /* AirOperandRole for a, b, c */
  uint8_t effects;        /* AIR_EFF_* */
  uint8_t allows_form;    /* 1 if semantic AirFormKind (BASE_DISP/INDEXED/IMM/...) valid */
  uint8_t valid_flags;    /* bitmask of allowed AirValue.flags */
} AirOpMeta;

static inline AirOpMeta air_op_meta(AirOp op) {
  switch (op) {
  /* ---- SSA core ---- */
  case AIR_NOP:
    return (AirOpMeta){0, 0, {0,0,0}, AIR_EFF_NONE, 0, 0};
  case AIR_PHI:
    return (AirOpMeta){0, 1, {0,0,0}, AIR_EFF_PURE, 0, 0};
  case AIR_RESULT:
    return (AirOpMeta){1, 1, {AIR_ROLE_PRODUCER,0,0}, AIR_EFF_PURE, 0, 0};
  case AIR_IMM:
    return (AirOpMeta){0, 1, {0,0,0}, AIR_EFF_PURE, 1, 0};
  case AIR_ARG:
  case AIR_FRAME_ADDR:
  case AIR_DATA_ADDR:
  case AIR_SHORT_ADDR:
  case AIR_LADDR:
  case AIR_X64_ABS_ADDR32:
  case AIR_SVEC_VL:
    return (AirOpMeta){0, 1, {0,0,0}, AIR_EFF_PURE, 0, 0};
  case AIR_COPY:
  case AIR_ZERO:
  case AIR_BNOT:
  case AIR_SEXT:
  case AIR_ZEXT:
  case AIR_TRUNC:
  case AIR_FNEG:
  case AIR_FABS:
  case AIR_FSQRT:
  case AIR_FCONVERT:
  case AIR_I2F:
  case AIR_U2F:
  case AIR_F2I:
  case AIR_F2U:
  case AIR_BITCAST_I2F:
  case AIR_BITCAST_F2I:
  case AIR_WORD_BUILTIN:
  case AIR_V128_SPLAT_RR:
  case AIR_SVEC_SETVL:
  case AIR_SVEC_SPLAT:
  case AIR_SVEC_REDUCE:
    return (AirOpMeta){1, 1, {AIR_ROLE_VAL,0,0}, AIR_EFF_PURE, 0, 0};
  case AIR_NEG:
  case AIR_ABS:
    return (AirOpMeta){1, 1, {AIR_ROLE_VAL,0,0}, AIR_EFF_PURE, 0,
                       AIR_FLAG_NSW | AIR_FLAG_NUW | AIR_FLAG_NSW32 | AIR_FLAG_SAT};

  /* ---- Integers & Bits ---- */
  case AIR_ADD:
  case AIR_SUB:
  case AIR_MUL:
  case AIR_SHL:
    return (AirOpMeta){2, 1, {AIR_ROLE_VAL,AIR_ROLE_VAL,0}, AIR_EFF_PURE, 1,
                       AIR_FLAG_NSW | AIR_FLAG_NUW | AIR_FLAG_NSW32 | AIR_FLAG_SAT | AIR_FLAG_CHECKED};
  case AIR_ADDC:
  case AIR_SUBB:
    return (AirOpMeta){3, 2, {AIR_ROLE_VAL,AIR_ROLE_VAL,AIR_ROLE_CARRY},
                       AIR_EFF_PURE | AIR_EFF_MULTI_RES, 1,
                       AIR_FLAG_NSW | AIR_FLAG_NUW | AIR_FLAG_CHECKED};
  case AIR_MULWIDE:
    return (AirOpMeta){2, 2, {AIR_ROLE_VAL,AIR_ROLE_VAL,0},
                       AIR_EFF_PURE | AIR_EFF_MULTI_RES, 1, 0};
  case AIR_DIVREM:
    return (AirOpMeta){2, 2, {AIR_ROLE_VAL,AIR_ROLE_VAL,0},
                       AIR_EFF_TRAP | AIR_EFF_MULTI_RES, 1, AIR_FLAG_EXACT};
  case AIR_SDIV:
  case AIR_UDIV:
  case AIR_SMOD:
  case AIR_UMOD:
    return (AirOpMeta){2, 1, {AIR_ROLE_VAL,AIR_ROLE_VAL,0}, AIR_EFF_TRAP, 1, AIR_FLAG_EXACT};
  case AIR_UMULHI:
  case AIR_AND:
  case AIR_OR:
  case AIR_XOR:
  case AIR_ANDN:
  case AIR_SHR:
  case AIR_SAR:
  case AIR_ROT:
  case AIR_MIN:
  case AIR_MAX:
  case AIR_ICMP:
  case AIR_TEST:
  case AIR_CMP3:
  case AIR_FCMP:
  case AIR_FADD:
  case AIR_FSUB:
  case AIR_FMUL:
  case AIR_FDIV:
  case AIR_X64_CRC32:
  case AIR_X64_BMI:
  case AIR_V128_BIN_RR:
  case AIR_V128_LANE_RR:
  case AIR_VEC_CMP_MASK:
  case AIR_SVEC_LANE:
  case AIR_SVEC_CMP_MASK:
  case AIR_SVEC_EXTRACT:
  case AIR_GF2P8AFFINE:
  case AIR_CLMUL:
    return (AirOpMeta){2, 1, {AIR_ROLE_VAL,AIR_ROLE_VAL,0}, AIR_EFF_PURE, 1,
                       AIR_FLAG_EXACT | AIR_FLAG_CONTRACT};
  case AIR_FIELD:
    return (AirOpMeta){-1, 1, {AIR_ROLE_VAL,AIR_ROLE_VAL,0}, AIR_EFF_PURE, 0, 0};
  case AIR_SELECT:
    return (AirOpMeta){3, 1, {AIR_ROLE_COND,AIR_ROLE_VAL,AIR_ROLE_VAL}, AIR_EFF_PURE, 0, 0};
  case AIR_FMA:
  case AIR_V256_FMADD_RR:
  case AIR_SVEC_FMADD:
    return (AirOpMeta){3, 1, {AIR_ROLE_VAL,AIR_ROLE_VAL,AIR_ROLE_VAL}, AIR_EFF_PURE, 0,
                       AIR_FLAG_EXACT | AIR_FLAG_CONTRACT};

  /* ---- Addresses & Memory ---- */
  case AIR_ADDR_INDEX:
    return (AirOpMeta){2, 1, {AIR_ROLE_ADDR,AIR_ROLE_INDEX,0}, AIR_EFF_PURE, 1, 0};
  case AIR_LOAD:
    return (AirOpMeta){-1, 1, {AIR_ROLE_ADDR,AIR_ROLE_INDEX,0},
                       AIR_EFF_READ_MEM | AIR_EFF_TRAP, 1, 0};
  case AIR_STORE:
    return (AirOpMeta){-1, 0, {AIR_ROLE_ADDR,AIR_ROLE_DATA,AIR_ROLE_DATA},
                       AIR_EFF_WRITE_MEM | AIR_EFF_TRAP, 1, 0};
  case AIR_V128_LOAD:
  case AIR_SVEC_LOAD:
  case AIR_X64_SEG_LOAD:
  case AIR_X64_V128_MOVEMASK:
  case AIR_X64_V256_MOVEMASK:
    return (AirOpMeta){1, 1, {AIR_ROLE_ADDR,0,0}, AIR_EFF_READ_MEM | AIR_EFF_TRAP, 1, 0};
  case AIR_SEG_LOAD:
    return (AirOpMeta){0, 1, {0,0,0}, AIR_EFF_READ_MEM | AIR_EFF_TRAP, 0, 0};
  case AIR_V128_STORE:
  case AIR_SVEC_STORE:
  case AIR_X64_SEG_STORE:
  case AIR_X64_V128_MOVNTDQ:
    return (AirOpMeta){2, 0, {AIR_ROLE_ADDR,AIR_ROLE_DATA,0},
                       AIR_EFF_WRITE_MEM | AIR_EFF_TRAP, 1, 0};
  case AIR_PREFETCH:
    return (AirOpMeta){1, 0, {AIR_ROLE_ADDR,0,0}, AIR_EFF_NONE, 1, 0};
  case AIR_BOUNDS_CHECK:
    return (AirOpMeta){1, 0, {AIR_ROLE_ADDR,0,0}, AIR_EFF_TRAP | AIR_EFF_BARRIER, 0, 0};

  /* ---- Storage, Search, Translation ---- */
  case AIR_MEMORY:
  case AIR_MEMCHR:
  case AIR_STRLEN:
    return (AirOpMeta){-1, 1, {AIR_ROLE_ADDR,AIR_ROLE_ADDR,AIR_ROLE_LEN},
                       AIR_EFF_READ_MEM | AIR_EFF_WRITE_MEM | AIR_EFF_TRAP, 1, 0};
  case AIR_MEMLOGIC:
    return (AirOpMeta){-1, 1, {AIR_ROLE_ADDR,AIR_ROLE_ADDR,AIR_ROLE_LEN},
                       AIR_EFF_READ_MEM | AIR_EFF_WRITE_MEM | AIR_EFF_TRAP, 1, 0};
  case AIR_BYTE_XLAT:
  case AIR_CUSE:
  case AIR_BLIT_KEY8:
    return (AirOpMeta){3, 1, {AIR_ROLE_ADDR,AIR_ROLE_ADDR,AIR_ROLE_LEN},
                       AIR_EFF_READ_MEM | AIR_EFF_WRITE_MEM | AIR_EFF_TRAP, 1, 0};
  case AIR_BYTE_SCAN_LUT:
  case AIR_STRCPY:
    return (AirOpMeta){2, 1, {AIR_ROLE_ADDR,AIR_ROLE_ADDR,0},
                       AIR_EFF_READ_MEM | AIR_EFF_WRITE_MEM | AIR_EFF_TRAP, 1, 0};

  /* ---- Atomics & Fences ---- */
  case AIR_X64_ATOMIC_LOAD:
    return (AirOpMeta){1, 1, {AIR_ROLE_ADDR,0,0},
                       AIR_EFF_READ_MEM | AIR_EFF_ORDERED | AIR_EFF_TRAP, 1, 0};
  case AIR_X64_ATOMIC_EXCHANGE:
  case AIR_ATOMIC_RMW:
  case AIR_BITOP:
    return (AirOpMeta){2, 1, {AIR_ROLE_ADDR,AIR_ROLE_DATA,0},
                       AIR_EFF_READ_MEM | AIR_EFF_WRITE_MEM | AIR_EFF_ORDERED | AIR_EFF_TRAP, 1, 0};
  case AIR_ATOMIC_CAS:
    return (AirOpMeta){3, 2, {AIR_ROLE_ADDR,AIR_ROLE_VAL,AIR_ROLE_DATA},
                       AIR_EFF_READ_MEM | AIR_EFF_WRITE_MEM | AIR_EFF_ORDERED |
                       AIR_EFF_TRAP | AIR_EFF_MULTI_RES, 1, AIR_FLAG_CAS_WEAK};
  case AIR_FENCE:
    return (AirOpMeta){0, 0, {0,0,0}, AIR_EFF_ORDERED | AIR_EFF_BARRIER, 0, 0};

  /* ---- Legacy slots, pins, calls, stack, asm ---- */
  case AIR_VGET:
  case AIR_PIN_GET:
  case AIR_PIN_ADDR:
  case AIR_STACK_SAVE:
    return (AirOpMeta){0, 1, {0,0,0}, AIR_EFF_ORDERED, 0, 0};
  case AIR_VSET:
  case AIR_PIN_SET:
  case AIR_STACK_RESTORE:
  case AIR_STACK_ALLOC:
  case AIR_SYSV_VA_START:
  case AIR_VA_ARG:
  case AIR_VA_END:
  case AIR_C_REG_GUARD:
  case AIR_WASM_TRY:
  case AIR_WASM_LONGJMP:
    return (AirOpMeta){1, 1, {AIR_ROLE_VAL,0,0},
                       AIR_EFF_ORDERED | AIR_EFF_BARRIER | AIR_EFF_CONTROL, 0, 0};
  case AIR_VA_COPY:
  case AIR_WASM_AOT_YIELD:
    return (AirOpMeta){2, 0, {AIR_ROLE_ADDR,AIR_ROLE_ADDR,0},
                       AIR_EFF_READ_MEM | AIR_EFF_WRITE_MEM | AIR_EFF_ORDERED, 0, 0};
  case AIR_CALL:
    return (AirOpMeta){-1, 1, {AIR_ROLE_ADDR,0,0},
                       AIR_EFF_READ_MEM | AIR_EFF_WRITE_MEM | AIR_EFF_ORDERED | AIR_EFF_CONTROL, 0, 0};
  case AIR_RAW_ASM:
  case AIR_X64_PAUSE:
    return (AirOpMeta){0, 0, {0,0,0}, AIR_EFF_ORDERED | AIR_EFF_BARRIER, 0, 0};
  case AIR_X64_V128_SHR_BYTES:
    return (AirOpMeta){2, 1, {AIR_ROLE_ADDR,AIR_ROLE_ADDR,0},
                       AIR_EFF_READ_MEM | AIR_EFF_WRITE_MEM | AIR_EFF_TRAP, 0, 0};
  case AIR_V128_BIN_MEM:
  case AIR_V128_LANE_MEM:
  case AIR_V256_LANE_MEM:
  case AIR_V128_FMA_ACCUM_MEM:
#if AIR_EXPERIMENTAL_E2K_PACKED
  case AIR_V128_ARITH_MEM:
#endif
    return (AirOpMeta){3, 1, {AIR_ROLE_ADDR,AIR_ROLE_ADDR,AIR_ROLE_ADDR},
                       AIR_EFF_READ_MEM | AIR_EFF_WRITE_MEM | AIR_EFF_TRAP, 0, 0};
  case AIR_F80_LITERAL:
  case AIR_F80_TO:
  case AIR_I128_TO:
    return (AirOpMeta){1, 1, {AIR_ROLE_ADDR,0,0}, AIR_EFF_READ_MEM | AIR_EFF_WRITE_MEM, 0, 0};
  case AIR_F80_FROM:
  case AIR_F80_CMP:
  case AIR_I128_FROM:
  case AIR_I128_CMP:
    return (AirOpMeta){2, 1, {AIR_ROLE_ADDR,AIR_ROLE_VAL,0}, AIR_EFF_READ_MEM | AIR_EFF_WRITE_MEM, 0, 0};
  case AIR_F80_BIN:
  case AIR_I128_BIN:
  case AIR_I128_SHIFT:
    return (AirOpMeta){3, 1, {AIR_ROLE_ADDR,AIR_ROLE_ADDR,AIR_ROLE_ADDR},
                       AIR_EFF_READ_MEM | AIR_EFF_WRITE_MEM, 0, 0};
  default:
    return (AirOpMeta){-1, 0, {0,0,0}, AIR_EFF_BARRIER, 0, 0};
  }
}

/* Exact inline operand count for any AirValue (respecting indexed forms & modes). */
static inline int air_val_inline_arity(const AirValue *v) {
  if (!v) return -1;
  switch (v->op) {
  case AIR_ADDR_INDEX:
    return (air_form_kind(v->form) == AIR_FORM_BASE_DISP && !air_form_has_index(v->form)) ? 1 : 2;
  case AIR_LOAD:
    return (air_form_kind(v->form) == AIR_FORM_INDEXED && air_form_has_index(v->form)) ? 2 : 1;
  case AIR_STORE:
    return (air_form_kind(v->form) == AIR_FORM_INDEXED && air_form_has_index(v->form)) ? 3 : 2;
  case AIR_SVEC_LOAD:
    return (air_form_kind(v->form) == AIR_FORM_SPAN) ? 2 : 1;
  case AIR_SVEC_STORE:
    return (air_form_kind(v->form) == AIR_FORM_SPAN) ? 3 : 2;
  case AIR_FIELD:
    return (v->mode == AIR_FIELD_INSERT) ? 2 : 1;
  case AIR_MEMLOGIC:
    return (air_form_kind(v->form) == AIR_FORM_SPAN || v->imm == 0) ? 3 : 2;
  case AIR_MEMORY:
  case AIR_MEMCHR:
  case AIR_STRLEN: {
    const AirMemoryContract *m = air_memory_contract(v->op, v->aux);
    if (!m) return -1;
    if (v->op == AIR_MEMORY && air_form_kind(v->form) == AIR_FORM_SPAN && v->imm == 0)
      return m->arity < 3 ? m->arity + 1 : 3;
    return m->arity;
  }
  case AIR_CALL:
    return 0; /* call operands walked via f->calls[] & f->call_args[] */
  default:
    return air_op_meta(v->op).arity;
  }
}

/* Validate opcode mode, flags, and operand form from the descriptor table. */
static inline int air_op_mode_valid(const AirValue *v) {
  if (!v || (unsigned)v->op >= AIR_OP_COUNT) return 0;
  AirOpMeta m = air_op_meta(v->op);
  if (v->form && !m.allows_form) return 0;
  if (air_form_kind(v->form) > AIR_FORM_SPAN) return 0;
  switch (v->op) {
  case AIR_RESULT:
    return v->aux >= 1 && v->aux <= 3;
  case AIR_MULWIDE:
  case AIR_DIVREM:
  case AIR_MIN:
  case AIR_MAX:
  case AIR_CMP3:
    return v->mode <= AIR_MODE_SIGNED;
  case AIR_ROT:
    return v->mode <= AIR_ROT_RIGHT;
  case AIR_FIELD:
    return v->mode <= AIR_FIELD_INSERT;
  case AIR_TEST:
    return v->mode <= AIR_TEST_NONE;
  case AIR_MEMLOGIC:
    return v->mode <= AIR_MEMLOGIC_XOR;
  case AIR_FENCE:
    return (v->mode & 0xfu) <= AIR_ORD_SIGNAL;
  case AIR_MEMORY:
    return air_memory_mode_valid(v->aux);
  case AIR_WORD_BUILTIN:
    return air_word_builtin_mode_valid(v->aux);
  default:
    return 1;
  }
}

/* Indexed scalar lowering currently uses a flat address and legacy aux
 * bits. Reject contracts which would lose atomicity, segment or width. */
static inline int air_val_access_valid(const AirFunction *f, const AirValue *v) {
  if (!v->access_id) return 1;
  if (!air_is_scalar_memory(v->op) ||
      (f->access_cap && v->access_id >= f->access_cap)) return 0;
  const AirMemAccess *a = air_val_access(f, v);
  if (!a || a->addr_space > AIR_AS_GLOBAL || a->reloc_kind ||
      a->order || a->fail_order || (a->flags & AIR_ACCESS_ATOMIC) ||
      (a->align & (a->align - 1)) ||
      (a->width != 1 && a->width != 2 && a->width != 4 && a->width != 8))
    return 0;
  unsigned aux = a->width;
  if (v->op == AIR_LOAD && (a->flags & AIR_ACCESS_SIGNED)) aux |= 16;
  if (a->flags & AIR_ACCESS_FLOAT) {
    if ((aux & 16) || a->width < 4) return 0;
    aux |= 32;
  }
  if (a->flags & AIR_ACCESS_VOLATILE) aux |= AIR_MEM_VOLATILE;
  return (unsigned)v->aux == aux;
}

/* Pure/effect predicates derived directly from the descriptor table. */
static inline int air_val_is_pure(const AirValue *v) {
  if (!v || v->op == AIR_NOP) return 1;
  AirOpMeta m = air_op_meta(v->op);
  if (!(m.effects & AIR_EFF_PURE)) return 0;
  if (air_form_kind(v->form) == AIR_FORM_BASE_DISP ||
      air_form_kind(v->form) == AIR_FORM_INDEXED) {
    if (v->op != AIR_ADDR_INDEX) return 0; /* folded mem operand reads memory */
  }
  return 1;
}

static inline int air_val_may_trap(const AirValue *v) {
  if (!v || v->op == AIR_NOP) return 0;
  return (air_op_meta(v->op).effects & AIR_EFF_TRAP) != 0;
}

static inline int air_val_has_effect(const AirValue *v) {
  if (!v || v->op == AIR_NOP) return 0;
  AirOpMeta m = air_op_meta(v->op);
  return (m.effects & (AIR_EFF_WRITE_MEM | AIR_EFF_TRAP | AIR_EFF_ORDERED |
                       AIR_EFF_BARRIER | AIR_EFF_CONTROL)) != 0;
}

typedef void (*AirUseCallback)(uint32_t *use_slot, AirOperandRole role, void *ctx);

/* Canonical use walker for one instruction (inline operands + CALL operands).
 * Passes mutable pointer to each value ID slot so rewriters and verifiers
 * share the exact same operand enumeration. */
static inline void air_val_walk_uses_mut(AirFunction *f, uint32_t id,
                                         AirUseCallback cb, void *ctx) {
  if (!f || id >= f->nv || !cb) return;
  AirValue *v = &f->v[id];
  if (v->op == AIR_NOP || v->op == AIR_PHI) return;
  if (v->op == AIR_CALL) {
    if (f->calls && (unsigned)v->aux < f->ncalls) {
      AirCall *c = &f->calls[v->aux];
      if (!c->is_short) cb(&v->a, AIR_ROLE_ADDR, ctx);
      if (f->call_args && c->arg_start <= f->ncall_args &&
          c->nargs <= f->ncall_args - c->arg_start) {
        for (unsigned j = 0; j < c->nargs; j++)
          cb(&f->call_args[c->arg_start + j].val, AIR_ROLE_VAL, ctx);
      }
      if (c->has_vargc_val) cb(&c->vargc_val, AIR_ROLE_VAL, ctx);
    }
    return;
  }
  AirOpMeta m = air_op_meta(v->op);
  int ar = air_val_inline_arity(v);
  if (ar >= 1) cb(&v->a, (AirOperandRole)m.role[0], ctx);
  if (ar >= 2) cb(&v->b, (AirOperandRole)m.role[1], ctx);
  if (ar >= 3) cb(&v->c, (AirOperandRole)m.role[2], ctx);
}
