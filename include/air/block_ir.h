/* Shared optimizer and storage used by the target encoders. */
#pragma once
#include "ir.h"
#include "memory_ops.h"
#include "op_meta.h"
#include "simd.h"
#include "canonicalize.h"
#include "x64_bmi.h"
#include <limits.h>
#include <stdlib.h>
#include <string.h>

/* One contiguous piece of a value's live interval with a single home.
 * Values without segment records have exactly one implicit segment: the
 * whole-reg/spill entry in AirAllocation. */
typedef struct {
  unsigned start, end; /* value positions [start, end) covered by the home */
  int reg;             /* physical register, -1 when spilled */
  int spill;           /* spill slot when reg < 0 */
} AirSegment;

/* A home change at a position: save a register into its slot or reload it.
 * Saves run before reloads at the same position. */
typedef struct {
  unsigned value;
  int reg, slot;
  uint8_t load;
} AirSegMove;

/* Per-block summary flags populated by air_liveness_block for O(1) pass gating. */
enum {
  AIR_BLK_HAS_CALL       = 1u << 0,
  AIR_BLK_HAS_BARRIER    = 1u << 1, /* RAW_ASM, BOUNDS_CHECK, PAUSE, WASM_TRY/LONGJMP/YIELD */
  AIR_BLK_HAS_ADDR_OP    = 1u << 2, /* ADD, SUB, SHL, MUL, FRAME_ADDR */
  AIR_BLK_HAS_DIV        = 1u << 3, /* SDIV, UDIV, SMOD, UMOD, UMULHI */
  AIR_BLK_HAS_VAR_SHIFT  = 1u << 4, /* SHL/SHR/SAR with non-IMM shift count */
  AIR_BLK_HAS_VSET       = 1u << 5, /* AIR_VSET */
  AIR_BLK_HAS_SVEC       = 1u << 6, /* type == AIR_SVEC */
  AIR_BLK_HAS_PIN        = 1u << 7, /* PIN_GET, PIN_SET, PIN_ADDR */
  AIR_BLK_HAS_FMA        = 1u << 8, /* AIR_FMA */
  AIR_BLK_HAS_DYN_STACK  = 1u << 9, /* STACK_ALLOC, STACK_RESTORE */
  AIR_BLK_HAS_VA_START   = 1u << 10, /* AIR_SYSV_VA_START */
  AIR_BLK_HAS_LOAD_STORE = 1u << 11, /* AIR_LOAD, AIR_STORE */
  AIR_BLK_HAS_FRAME_ADDR = 1u << 12, /* AIR_FRAME_ADDR */
  AIR_BLK_HAS_DBIT_SEED = 1u << 13, /* extension/constant bitwise candidate summary */
  AIR_BLK_VALID          = 1u << 15  /* block_flags & uses populated by air_liveness_block */
};

typedef struct {
  unsigned *last;   /* 0 denotes dead definition; slab also backs uses & block_flags */
  int *reg;         /* physical target register, -1 if spilled/imm */
  int *spill;       /* spill slot index if reg == -1 */
  int *var_reg;     /* callee-saved physical reg for AirVar, -1 if stack slot */
  int *var_slot;    /* stack slot index for AirVar if var_reg == -1 */
  uint16_t *uses;        /* exact saturating intra-block use counts (owned by last slab) */
  uint16_t *block_flags; /* per-block AIR_BLK_HAS_* bitmask (owned by last slab) */
  unsigned cap, var_cap, bcap;
  unsigned slots;       /* spill slots for block-local SSA values */
  unsigned var_slots;   /* stack slots for unpromoted AirVars */
  uint16_t saved_gprs;  /* bitmask of callee-saved GPRs used by this function */
  uint16_t saved_xmms;  /* bitmask of callee-saved XMMs used (Win64 XMM6..15) */
  int has_calls;
  /* Whole-function allocation records. seg_off has nv+1 entries; value i
   * owns segments[seg_off[i]..seg_off[i+1]). move_off likewise groups the
   * home changes by value position. Both are NULL for the per-block scan. */
  AirSegment *segments;
  unsigned *seg_off;
  unsigned seg_count, seg_cap;
  AirSegMove *seg_moves;
  unsigned *move_off;
  unsigned nmoves, move_cap;
} AirAllocation;

static inline void air_allocation_segments_dispose(AirAllocation *a) {
  free(a->segments);
  free(a->seg_off);
  free(a->seg_moves);
  free(a->move_off);
  a->segments = NULL;
  a->seg_off = NULL;
  a->seg_moves = NULL;
  a->move_off = NULL;
  a->seg_count = a->seg_cap = a->nmoves = a->move_cap = 0;
}

/* Home of value id at value position pos. Without segment records this is
 * the classic single reg/spill entry. Returns 1 when a segment matched. */
static inline int air_home_at(const AirAllocation *a, unsigned id, unsigned pos,
                              int *reg, int *spill) {
  if (a->seg_off && a->seg_off[id] < a->seg_off[id + 1]) {
    unsigned lo = a->seg_off[id], hi = a->seg_off[id + 1];
    while (lo < hi) {
      unsigned mid = (lo + hi) / 2;
      const AirSegment *sg = &a->segments[mid];
      if (pos < sg->start) {
        hi = mid;
      } else if (pos >= sg->end) {
        lo = mid + 1;
      } else {
        *reg = sg->reg;
        *spill = sg->spill;
        return 1;
      }
    }
    /* Positions outside every segment have no use; clamp to the nearest
       home so a lookup during prologue/exit bookkeeping stays defined. */
    const AirSegment *first = &a->segments[a->seg_off[id]];
    const AirSegment *last = &a->segments[a->seg_off[id + 1] - 1];
    const AirSegment *sg = pos < first->start ? first : last;
    *reg = sg->reg;
    *spill = sg->spill;
    return 0;
  }
  *reg = a->reg[id];
  *spill = a->spill[id];
  return 0;
}

/*@ assigns \nothing;
    ensures -1 <= \result <= 3;
*/
static inline int air_mode_arity(AirOp op, int aux) {
  switch (op) {
  case AIR_MEMORY:
  case AIR_MEMCHR:
  case AIR_STRLEN: {
    const AirMemoryContract *m = air_memory_contract(op, aux);
    return m ? m->arity : -1;
  }
  case AIR_NOP:
  case AIR_ARG:
  case AIR_IMM:
  case AIR_VGET:
  case AIR_STACK_SAVE:
  case AIR_FRAME_ADDR:
  case AIR_PIN_GET:
  case AIR_PIN_ADDR:
  case AIR_X64_ABS_ADDR32:
  case AIR_DATA_ADDR:
  case AIR_SHORT_ADDR:
  case AIR_LADDR:
  case AIR_SEG_LOAD:
  case AIR_RAW_ASM:
  case AIR_X64_PAUSE:
  case AIR_SVEC_VL:
  case AIR_PHI:
  case AIR_FENCE:
    return 0;
  case AIR_RESULT:
  case AIR_ABS:
  case AIR_TRUNC:
  case AIR_STACK_ALLOC:
  case AIR_SYSV_VA_START:
  case AIR_C_REG_GUARD:
  case AIR_VA_ARG:
  case AIR_VA_END:
  case AIR_F80_LITERAL:case AIR_F80_TO:case AIR_I128_TO:
  case AIR_STACK_RESTORE:
  case AIR_COPY:
  case AIR_VSET:
  case AIR_PIN_SET:
  case AIR_ZERO:
  case AIR_NEG:
  case AIR_BNOT:
  case AIR_WORD_BUILTIN:
  case AIR_SEXT:
  case AIR_ZEXT:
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
  case AIR_LOAD:
  case AIR_PREFETCH:
  case AIR_X64_SEG_LOAD:
  case AIR_X64_ATOMIC_LOAD:
  case AIR_X64_V128_MOVEMASK:
  case AIR_X64_V256_MOVEMASK:
  case AIR_V128_LOAD:
  case AIR_V128_SPLAT_RR:
  case AIR_SVEC_SETVL:
  case AIR_SVEC_LOAD:
  case AIR_SVEC_SPLAT:
  case AIR_SVEC_REDUCE:
  case AIR_BOUNDS_CHECK:
  case AIR_WASM_TRY:
  case AIR_WASM_LONGJMP:
    return 1;
  case AIR_ADD:
  case AIR_SUB:
  case AIR_MUL:
  case AIR_UMULHI:
  case AIR_X64_CRC32:case AIR_X64_BMI:
  case AIR_SDIV:
  case AIR_UDIV:
  case AIR_SMOD:
  case AIR_UMOD:
  case AIR_AND:
  case AIR_OR:
  case AIR_XOR:
  case AIR_SHL:
  case AIR_SHR:
  case AIR_SAR:
  case AIR_ICMP:
  case AIR_FADD:
  case AIR_FSUB:
  case AIR_FMUL:
  case AIR_FDIV:
  case AIR_FCMP:
  case AIR_STORE:
  case AIR_X64_SEG_STORE:
  case AIR_X64_ATOMIC_EXCHANGE:
  case AIR_X64_V128_SHR_BYTES:
  case AIR_X64_V128_MOVNTDQ:
  case AIR_ATOMIC_RMW:
  case AIR_BITOP:
  case AIR_VA_COPY:
  case AIR_F80_FROM:case AIR_F80_CMP:case AIR_I128_FROM:case AIR_I128_CMP:
  case AIR_GF2P8AFFINE:
  case AIR_CLMUL:
  case AIR_STRCPY:
  case AIR_BYTE_SCAN_LUT:
  case AIR_V128_STORE:
  case AIR_V128_LANE_RR:
  case AIR_VEC_CMP_MASK:
  case AIR_SVEC_STORE:
  case AIR_SVEC_LANE:
  case AIR_SVEC_CMP_MASK:
  case AIR_SVEC_EXTRACT:
  case AIR_WASM_AOT_YIELD:
  case AIR_MULWIDE:
  case AIR_DIVREM:
  case AIR_MIN:
  case AIR_MAX:
  case AIR_ANDN:
  case AIR_ROT:
  case AIR_TEST:
  case AIR_CMP3:
  case AIR_ADDR_INDEX:
    return 2;
  case AIR_FIELD:
    return aux == AIR_FIELD_INSERT ? 2 : 1;
  case AIR_MEMLOGIC:
    return 3;
  case AIR_ADDC:
  case AIR_SUBB:
  case AIR_SELECT:
  case AIR_FMA:
  case AIR_F80_BIN:case AIR_I128_BIN:case AIR_I128_SHIFT:
  case AIR_BYTE_XLAT:
  case AIR_CUSE:
  case AIR_BLIT_KEY8:
  case AIR_V128_BIN_MEM:
  case AIR_V128_LANE_MEM:
  case AIR_V128_FMA_ACCUM_MEM:
  case AIR_V256_LANE_MEM:
  case AIR_V128_BIN_RR:
  case AIR_V256_FMADD_RR:
  case AIR_SVEC_FMADD:
#if AIR_EXPERIMENTAL_E2K_PACKED
  case AIR_V128_ARITH_MEM:
#endif
  case AIR_ATOMIC_CAS:
    return 3;
  case AIR_CALL:
    return 0; /* operands tracked in AirCall */
  default:
    return -1;
  }
}

#include "block_store.h"

/*@ assigns \nothing;
    ensures \result == 0 || \result == 1;
*/
static inline int air_mode_has_side_effect(AirOp op, int aux) {
  switch (op) {
  case AIR_MEMORY:
  case AIR_MEMCHR:
  case AIR_STRLEN: {
    const AirMemoryContract *m = air_memory_contract(op, aux);
    return !m || m->write_mask;
  }
  case AIR_I128_BIN:case AIR_I128_SHIFT:case AIR_I128_FROM:case AIR_I128_TO:case AIR_I128_CMP:
  case AIR_F80_LITERAL:case AIR_F80_BIN:case AIR_F80_FROM:case AIR_F80_TO:case AIR_F80_CMP:
  case AIR_FMA: /* May update the floating-point environment. */
  case AIR_STACK_ALLOC:
  case AIR_SYSV_VA_START:
  case AIR_C_REG_GUARD:
  case AIR_VA_ARG:
  case AIR_VA_COPY:
  case AIR_VA_END:
  case AIR_STACK_SAVE:
  case AIR_STACK_RESTORE:
  case AIR_VSET:
  case AIR_PIN_GET:
  case AIR_PIN_SET:
  case AIR_LOAD:
  case AIR_STORE:
  case AIR_V128_STORE:
  case AIR_SVEC_STORE:
  case AIR_SEG_LOAD:
  case AIR_X64_SEG_LOAD:
  case AIR_X64_SEG_STORE:
  case AIR_X64_ATOMIC_EXCHANGE:
  case AIR_X64_ATOMIC_LOAD:
  case AIR_ATOMIC_RMW:
  case AIR_ATOMIC_CAS:
  case AIR_BITOP:
  case AIR_BYTE_XLAT:
  case AIR_STRCPY:
  case AIR_BLIT_KEY8:
  case AIR_V128_BIN_MEM:
  case AIR_V128_LANE_MEM:
  case AIR_V128_FMA_ACCUM_MEM:
  case AIR_V256_LANE_MEM:
  case AIR_V128_BIN_RR:
  case AIR_V256_FMADD_RR:
  case AIR_SVEC_FMADD:
  case AIR_X64_V128_MOVEMASK:
  case AIR_X64_V128_SHR_BYTES:
  case AIR_X64_V128_MOVNTDQ:
#if AIR_EXPERIMENTAL_E2K_PACKED
  case AIR_V128_ARITH_MEM:
#endif
  case AIR_BOUNDS_CHECK:
  case AIR_WASM_TRY:
  case AIR_WASM_LONGJMP:
  case AIR_WASM_AOT_YIELD:
  case AIR_CALL:
  case AIR_RAW_ASM:
  case AIR_PREFETCH:
  case AIR_X64_PAUSE:
  case AIR_FENCE:
  case AIR_MEMLOGIC:
  case AIR_DIVREM:
  case AIR_SDIV:
  case AIR_UDIV:
  case AIR_SMOD:
  case AIR_UMOD:
    return 1;
  default:
    return 0;
  }
}

/* Whether a value must be treated as an opaque memory barrier. A raw asm
 * with a checked contract that declares no memory effects is transparent to
 * memory motion; volatile/atomic accesses and asm that declares memory stay
 * barriers. The asm can still be opaque to register motion, which is why the
 * scheduler keeps its separate nasms bypass. */
static inline int air_value_memory_barrier(const AirFunction *f, const AirValue *v) {
  if (v->op == AIR_RAW_ASM) {
    if (!f || !f->asms || (unsigned)v->aux >= f->nasms) return 1;
    const AirRawAsm *ra = &f->asms[v->aux];
    return !ra->contract || ra->memory != 0;
  }
  if (v->op == AIR_PREFETCH) return 0;
  return air_mode_has_side_effect(v->op, v->aux);
}

/* Frame reasoning is only valid across asm blocks whose contracts promise
 * no memory access at all; anything else stays opaque. */
static inline int air_function_asm_memory_transparent(const AirFunction *f) {
  if (!f->nasms) return 1;
  if (!f->asms) return 0;
  for (unsigned i = 0; i < f->nasms; i++)
    if (!f->asms[i].contract || f->asms[i].memory != 0) return 0;
  return 1;
}

static inline int air_is_f64_type(AirType t) { return t == AIR_F64; }
static inline int air_is_float_type(AirType t) { return t == AIR_F64 || t == AIR_F32; }
static inline int air_is_xmm_type(AirType t) { return air_is_float_type(t) || t == AIR_SVEC; }

/*@ assigns \nothing;
    ensures \result != 0 ==> lo <= id < use <= AIR_MAX_VALUES;
*/
static int air_operand(unsigned lo, unsigned use, unsigned id) {
  return lo <= id && id < use && use <= AIR_MAX_VALUES;
}

/* Whether a value record defines an SSA result an operand may name.
 * Effect-only records (NOP, VSET, STORE, VA_COPY/VA_END, PREFETCH) define nothing.
 * This is the same
 * contract the scalar interpreters and AIRBC enforce on operands and
 * block results; the validator must not admit IR they reject. */
static inline int air_value_has_result(const AirValue *v) {
  return v->op != AIR_NOP && v->op != AIR_VSET && v->op != AIR_STORE &&
         v->op != AIR_V128_STORE && v->op != AIR_SVEC_STORE &&
         v->op != AIR_VA_COPY && v->op != AIR_VA_END && v->op != AIR_PREFETCH;
}

/* Operand range plus a real definition at the referenced id.
 * In unified SSA mode (f->ssa_mode != 0), operands may reference dominating
 * definitions in earlier blocks (checked by air_ssa_fn_verify). */
static inline int air_operand_defined(const AirFunction *f, unsigned lo,
                                      unsigned use, unsigned id) {
  if (f->ssa_mode)
    return id < f->nv && air_value_has_result(&f->v[id]);
  return air_operand(lo, use, id) && air_value_has_result(&f->v[id]);
}

static int air_f32_operands_valid(const AirFunction *f, const AirValue *v, int arity) {
  AirType a = arity >= 1 ? f->v[v->a].type : AIR_U64;
  AirType b = arity >= 2 ? f->v[v->b].type : AIR_U64;
  AirType c = arity >= 3 ? f->v[v->c].type : AIR_U64;
  int single = v->type == AIR_F32;
  if (v->op == AIR_FMA)
    return air_is_float_type(v->type) && a == v->type && b == v->type &&
           c == v->type && !v->aux && v->imm <= AIR_FMA_ALLOW_PACK;
  if (v->op == AIR_FCONVERT)
    return (a == AIR_F32 && v->type == AIR_F64) || (a == AIR_F64 && single);
  if ((v->op == AIR_VSET || v->op == AIR_VGET) &&
      f->vars[v->imm].type == AIR_F32)
    return v->op == AIR_VSET ? a == AIR_F32 : single;
  if (!single && a != AIR_F32 && b != AIR_F32 && c != AIR_F32)
    return 1;
  switch (v->op) {
  case AIR_F80_FROM: return !single && air_int_width(a)==64 && b==AIR_F32 && v->aux==AIR_F80_FLOAT;
  case AIR_F80_TO: return single && air_int_width(a)==64 && v->aux==AIR_F80_FLOAT;
  case AIR_I128_FROM: return !single && air_int_width(a)==64 && b==AIR_F32 &&
      (v->aux==AIR_I128_FP_SIGNED||v->aux==AIR_I128_FP_UNSIGNED);
  case AIR_I128_TO: return single && air_int_width(a)==64 &&
      (v->aux==AIR_I128_FP_SIGNED||v->aux==AIR_I128_FP_UNSIGNED);
  case AIR_IMM: return single && v->imm <= UINT32_MAX;
  case AIR_ARG: return single && f->param_f64 && f->param_f64[v->imm];
  case AIR_CALL: return single && f->calls[v->aux].ret_f64;
  case AIR_COPY: case AIR_FNEG: case AIR_FABS: case AIR_FSQRT:
    return single && a == AIR_F32;
  case AIR_FADD: case AIR_FSUB: case AIR_FMUL: case AIR_FDIV:
    return single && a == AIR_F32 && b == AIR_F32;
  case AIR_FCMP: return !air_is_float_type(v->type) && a == AIR_F32 && b == AIR_F32;
  case AIR_SELECT: return single && !air_is_float_type(a) && b == AIR_F32 && c == AIR_F32;
  case AIR_LOAD: return single && !air_is_float_type(a) && (v->aux & ~AIR_MEM_VOLATILE) == (32|4);
  case AIR_STORE: return !single && !air_is_float_type(a) && b == AIR_F32 && (v->aux & ~AIR_MEM_VOLATILE) == (32|4);
  case AIR_I2F: case AIR_U2F: case AIR_BITCAST_I2F: return single && !air_is_float_type(a);
  case AIR_F2I: case AIR_F2U: case AIR_BITCAST_F2I:
    return !air_is_float_type(v->type) && a == AIR_F32;
  case AIR_V128_SPLAT_RR:
    return v->type == AIR_SVEC && a == AIR_F32 && v->imm == 4 && v->aux == 0;
  case AIR_SVEC_SPLAT:
    return v->type == AIR_SVEC && a == AIR_F32 && v->imm == (uint64_t)AIR_F32 && v->aux == 0;
  case AIR_SVEC_REDUCE:
    return single && a == AIR_SVEC && v->imm == (uint64_t)AIR_F32;
  case AIR_SVEC_EXTRACT:
    return single && a == AIR_SVEC && air_int_width(b) == 64 && v->imm == (uint64_t)AIR_F32;
  default: return 0;
  }
}

#include "switch.h"

static int air_vec_abi_permitted(const AirFunction *f,unsigned bytes){
  if(bytes && f->x64_no_sse)return 0;
  if(bytes>=32 && !f->use_avx)return 0;
  return bytes!=64 || (f->target_features&AIR_FEATURE_AVX512F);
}
static int air_sysv_ret_valid(unsigned abi, int floating) {
  if(!abi)return 1;
  if(floating)return 0;
  if(air_x87_result_slots(abi)||air_x64_vec_abi_bytes(abi))return 1;
  return abi<=15 && (abi&3) && (abi&3)!=3 && (abi>>2)!=3;
}

/* Sentinel short_data_idx value used by non-short call descriptors. */
enum { AIR_SHORT_NONE = -1 };

/* Intrinsic field domains of one AirCall descriptor. Context checks such as
 * argument spans and operand indices stay in air_valid(). This is the
 * fail-loud boundary for a calls array grown with realloc: a flag byte that
 * was never written is heap garbage, not a request. */
static int air_call_descriptor_valid(const AirCall *c) {
  if (!c) return 0;
  if (c->ret_f64 > 1 || c->is_vararg > 1 || c->is_short > 2 ||
      c->has_vargc_val > 1 || c->frame_read_only > 1 || c->mem_read_only > 1 ||
      c->is_self_tail > 1 || c->is_sibling_tail > 1 ||
      c->x64_skip_rax_setup > 1 || c->x64_ms_abi > 1 || c->x64_tls_gd > 1)
    return 0;
  if (!air_sysv_ret_valid(c->sysv_ret_abi, c->ret_f64)) return 0;
  if(c->x64_ms_abi&&c->sysv_ret_abi&&c->sysv_ret_abi!=AIR_ABI_SSE128)return 0;
  /* The padded result home only exists for a register result ABI. */
  if (!c->sysv_ret_abi && c->sysv_ret_offset) return 0;
  /* The x64 argument-count immediate is encoded in one byte. */
  if (c->vargc_imm < 0 || c->vargc_imm > 255) return 0;
  /* A short call names a data/blob entry; -1 is the "none" spelling used by
   * non-short producers. */
  if (c->short_data_idx < (c->is_short ? 0 : AIR_SHORT_NONE)) return 0;
  if (c->tls_gd_data_idx < 0) return 0;
  if (c->x64_tls_gd && (!c->is_short || c->ret_f64 || c->nargs ||
                        c->is_vararg || c->has_vargc_val))
    return 0;
  return 1;
}

/* Intrinsic field domains of one AirRawAsm descriptor. Byte/relocation
 * consistency stays in the compile entry, which reports the specific
 * diagnostic for each malformed fragment. `index` is its position in
 * AirFunction.asms. */
static int air_raw_asm_descriptor_valid(const AirRawAsm *a, unsigned index) {
  (void)index;
  if (!a) return 0;
  if (a->x64_fragment > AIR_X64_FRAGMENT_ELF_LABEL) return 0;
  if (a->contract > AIR_ASM_CONTRACT_GPR_ONLY ||
      (a->contract == AIR_ASM_CONTRACT_GPR_ONLY && !air_raw_asm_gpr_only(a))) return 0;
  if (a->memory & ~AIR_ASM_MEMORY_MASK) return 0;
  return 1;
}

/* Domains of scalar AirFunction descriptor fields a producer can leave as
   heap garbage. Runs before air_valid() indexes any of the parallel arrays. */
static int air_function_descriptor_valid(const AirFunction *f) {
  if (!f) return 0;
  /* A non-zero count with a missing array is the crash case in every
   * consumer, including this validator. */
  if ((f->nv && !f->v) || (f->nb && !f->block) || (f->nvars && !f->vars) ||
      (f->param_stack && f->argc && !f->param_f64) ||
      (f->ncalls && !f->calls) ||
      (f->ncall_args && !f->call_args) || (f->nasms && !f->asms) ||
      (f->ncir_hazard_certs && !f->cir_hazard_certs))
    return 0;
  if (f->nvars > AIR_MAX_VALUES || f->argc > AIR_MAX_VALUES ||
      f->ncalls > AIR_MAX_VALUES || f->ncall_args > AIR_MAX_VALUES ||
      f->nasms > AIR_MAX_VALUES || f->nswitches > AIR_MAX_VALUES ||
      f->nswitch_cases > AIR_MAX_VALUES)
    return 0;
  /* A declared capacity below the live count means a later append writes
   * past the array the producer actually owns. Zero means "borrowed fixed
   * array" (AIR_LITERAL); a non-zero capacity must cover the count. */
  if ((f->vcap && f->vcap < f->nv) || (f->bcap && f->bcap < f->nb) ||
      (f->switchcap && f->switchcap < f->nswitches) ||
      (f->switch_casecap && f->switch_casecap < f->nswitch_cases) ||
      (f->varcap && f->varcap < f->nvars) ||
      (f->callcap && f->callcap < f->ncalls) ||
      (f->call_argcap && f->call_argcap < f->ncall_args) ||
      (f->asmcap && f->asmcap < f->nasms) ||
      (f->param_cap && f->param_cap < f->argc))
    return 0;
  /* Flags are 0/1 by contract; a larger byte is an unwritten heap slot. */
  if (f->ret_f64 > 1 || f->is_vararg > 1 || f->is_aot > 1 || f->use_avx > 1 ||
      f->enable_unroll > 1 || f->heavy_opt > 1 || f->loop_idioms > 1 ||
      f->march_explicit > 1 || (f->loop_vectorize != 0 && f->loop_vectorize != 1 && f->loop_vectorize != 3) ||
      f->x64_skip_rax_setup > 1 || f->native_schedule_full > 1 ||
      f->x64_gnu_setjmp > 1 || f->x64_realign_rsp > 1 ||
      f->x64_no_sse > 1 || f->x64_no_x87 > 1 || f->use_cfg_analysis > 1 ||
      f->has_setjmp > 1 || f->skip_verify > 1)
    return 0;
  if ((f->x64_opt_flags & AIR_X64_OPT_ICACHE_ELF_ENTRY) &&
      (!(f->x64_opt_flags & AIR_X64_OPT_ICACHE_LAYOUT) ||
       !f->x64_icache_entry_align || f->x64_icache_entry_align > 64 ||
       (f->x64_icache_entry_align & (f->x64_icache_entry_align - 1)))) return 0;
  if ((f->x64_opt_flags & AIR_X64_OPT_ICACHE_SELECTIVE16) &&
      (!(f->x64_opt_flags & AIR_X64_OPT_ICACHE_ELF_ENTRY) ||
       f->x64_icache_entry_align != 16 || f->x64_cfi || f->x64_debug)) return 0;
  if ((f->x64_opt_flags & AIR_X64_OPT_ICACHE_SWITCH) &&
      (!(f->x64_opt_flags & AIR_X64_OPT_ICACHE_ELF_ENTRY) || f->x64_cfi || f->x64_debug)) return 0;
  if ((f->x64_opt_flags & AIR_X64_OPT_ICACHE_COLD16) &&
      !(f->x64_opt_flags & AIR_X64_OPT_ICACHE_SELECTIVE16)) return 0;
  if (f->x64_select & ~(AIR_X64_SELECT_GRAPH_LEAF_REMAT |
                        AIR_X64_SELECT_LABEL_MASK | AIR_X64_SELECT_PAIR_KEEP_X |
                        AIR_X64_SELECT_PAIR_TILE))
    return 0;
  if (f->x64_opt_flags & ~(uint32_t)AIR_X64_OPT_KNOWN_MASK) return 0;
  if ((f->x64_opt_flags & AIR_OPT_FEATURES) &&
      (!air_features_valid(&f->features) ||
       (air_features_test(&f->features,AIR_OPT_FEATURE_ICACHE_TUNING) &&
        !air_x64_icache_tuning_valid(f->x64_icache_tuning)))) return 0;
  if (f->target_features & ~(uint32_t)AIR_FEATURE_KNOWN_MASK) return 0;
  if (!air_sysv_ret_valid(f->sysv_ret_abi, f->ret_f64) || !air_vec_abi_permitted(f,air_x64_vec_abi_bytes(f->sysv_ret_abi))) return 0;
  if (f->npins < 0 || f->npins > 32) return 0;
  for (int i = 0; i < f->npins; i++)
    if (f->pin_regs[i] < 0 || f->pin_regs[i] > 31) return 0;
  /* Frame areas are byte counts. Reject negatives and values that could
   * overflow when added to a displacement. */
  if (f->frame_size < 0 || f->neg_span < 0 || f->extra_frame < 0 ||
      f->frame_size > INT_MAX / 4 || f->neg_span > INT_MAX / 4 ||
      f->extra_frame > INT_MAX / 4)
    return 0;
  if (f->e2k_code_page_offset >= 4096 || (f->e2k_code_page_offset & 7)) return 0;
  if (f->param_f64)
    for (unsigned j = 0; j < f->argc; j++)
      if (f->param_f64[j] > AIR_ARG_ZMM512 || !air_vec_abi_permitted(f,air_x64_vec_arg_bytes(f->param_f64[j]))) return 0;
  if (f->param_restrict)
    for (unsigned j = 0; j < f->argc; j++)
      if (f->param_restrict[j] > 1) return 0;
  for (unsigned j = 0; j < f->nvars; j++)
    if ((unsigned)f->vars[j].type >= AIR_TYPE_COUNT) return 0;
  if (f->abi_profile && !air_abi_profile_shape_valid(f->abi_profile)) return 0;
  return 1;
}

static inline int air_x64_segment_mode_valid(const AirValue *v) {
  unsigned width=(unsigned)v->aux&15;
  return (width==1||width==2||width==4||width==8) && v->imm<=1 &&
         !((unsigned)v->aux&~(v->op==AIR_X64_SEG_STORE?15u:31u));
}

static inline int air_x64_atomic_mode_valid(const AirValue *v) {
  return (v->aux==1||v->aux==2||v->aux==4||v->aux==8) && !v->imm;
}

static inline int air_x64_bmi_mode_valid(const AirValue *v) {
  unsigned mode=(unsigned)v->aux,width=air_x64_bmi_width(mode),op=air_x64_bmi_operation(mode);
  if(v->imm)return 0;
  return (width==4||width==8)&&op>=AIR_BMI_BEXTR&&op<=AIR_BMI_PEXT;
}
static inline int air_volatile_mode_valid(const AirFunction *f, const AirValue *v) {
  unsigned width = (unsigned)v->aux & 15u;
  unsigned mode = (unsigned)v->aux & (16u | 32u);
  AirType type = v->op == AIR_LOAD ? v->type : f->v[v->b].type;
  if ((width != 1 && width != 2 && width != 4 && width != 8) ||
      air_int_width(f->v[v->a].type) != 64 || v->imm ||
      (v->op == AIR_STORE && (mode & 16))) return 0;
  if (mode & 32)
    return mode == 32 && ((type == AIR_F32 && width == 4) ||
                          (type == AIR_F64 && width == 8));
  return !air_is_float_type(type);
}

/* Mode defense for native emitters that can be used after trusted, unchecked
 * lowering. This does not replace full block/SSA validation. */
static inline int air_native_mem_mode_valid(const AirFunction *f, unsigned i) {
  const AirValue *v = &f->v[i];
  return !air_mem_has_unknown_mode(v) &&
      (!air_mem_is_volatile(v) ||
       (v->a < i && (v->op != AIR_STORE || v->b < i) && air_volatile_mode_valid(f, v)));
}

static int air_valid(const AirFunction *f) {
  if (!f || !air_function_descriptor_valid(f)) return 0;
  if (!f->nb || f->nb > AIR_MAX_BLOCKS || f->nv > AIR_MAX_VALUES)
    return 0;
  /* Every descriptor is checked, including entries no AirValue references:
   * inline/TCO/PGO passes walk the whole arrays, so an unreferenced entry is
   * still live input. Shared metadata indices must point into this function
   * even when no AIR_CALL names the descriptor. */
  for (unsigned j = 0; j < f->ncalls; j++) {
    const AirCall *c = &f->calls[j];
    if (!air_call_descriptor_valid(c) || !air_vec_abi_permitted(f,air_x64_vec_abi_bytes(c->sysv_ret_abi))) return 0;
    /* This optional C AOT certificate occupies former descriptor padding;
       legacy producers that never request the feature need not initialize it. */
    if(air_function_feature_enabled(f,AIR_OPT_FEATURE_X64_ABI_TRANSFER)&&
       (c->x64_private_return>1||(c->x64_private_return&&!c->sysv_ret_abi)))return 0;
    if (c->arg_start > f->ncall_args ||
        c->nargs > f->ncall_args - c->arg_start ||
        c->vararg_fixed > c->nargs || (!c->is_vararg && c->vararg_fixed))
      return 0;
    if (c->has_vargc_val && c->vargc_val >= f->nv) return 0;
    for (unsigned a = 0; a < c->nargs; a++) {
      const AirCallArg *arg = &f->call_args[c->arg_start + a];
      if (arg->val >= f->nv || arg->is_f64 > AIR_ARG_ZMM512 || !air_vec_abi_permitted(f,air_x64_vec_arg_bytes(arg->is_f64))) return 0;
      if (arg->on_stack.size &&
          (arg->is_f64 || !air_sysv_stack_arg_valid(arg->on_stack)))
        return 0;
    }
  }
  for (unsigned j = 0; j < f->nasms; j++)
    if (!air_raw_asm_descriptor_valid(&f->asms[j], j)) return 0;
  /* Stack-area offsets are signed displacements. Reject impossible input
     bounds before adding the frame bytes or rounding individual objects. */
  unsigned mem_params=0;
  if(f->param_stack)for(unsigned j=0;j<f->argc;j++) {
    AirStackArg a=f->param_stack[j];
    if(!a.size)continue;
    if(f->param_f64[j] || !air_sysv_stack_arg_budget(a,&mem_params)) return 0;
  }
  /* air_f32_operands_valid() rejects only values whose result, operands or
   * accessed variable is F32.  Scan for any F32 once (sequential, cheap)
   * instead of loading three operand types per value in the common
   * all-integer function. */
  int has_f32 = 0;
  for (unsigned i = 0; i < f->nv && !has_f32; i++)
    has_f32 = f->v[i].type == AIR_F32;
  for (unsigned j = 0; j < f->nvars && !has_f32; j++)
    has_f32 = f->vars[j].type == AIR_F32;
  unsigned end = 0, switch_budget = AIR_MAX_VALUES;
  for (unsigned k = 0; k < f->nb; k++) {
    const AirBlock *b = &f->block[k];
    unsigned ps = air_block_param_start(b);
    if (ps != end || b->start < ps || b->end < b->start || b->end > f->nv)
      return 0;
    for (unsigned i = ps; i < b->start; i++) {
      if (f->v[i].op != AIR_PHI && f->v[i].op != AIR_NOP) return 0;
    }
    for (unsigned i = b->start; i < b->end; i++) {
      const AirValue *v = &f->v[i];
      int arity = v->form ? air_val_inline_arity(v) : air_mode_arity(v->op, v->aux);
      if (arity < 0 || (unsigned)v->type >= AIR_TYPE_COUNT || !air_op_mode_valid(v) ||
          !air_val_access_valid(f, v))
        return 0;
      if (v->op == AIR_X64_ABS_ADDR32 && v->type!=AIR_I64 && v->type!=AIR_U64) return 0;
      if (v->op == AIR_SYSV_VA_START && !f->is_vararg) return 0;
      if(v->op==AIR_C_REG_GUARD &&
         (v->a>=i||air_int_width(f->v[v->a].type)!=64||v->type!=AIR_U64||
          (v->aux!=32&&v->aux!=64)||v->imm>1||v->b||v->c))return 0;
      if (v->op == AIR_VA_ARG || v->op == AIR_VA_COPY || v->op == AIR_VA_END) {
        if (v->a >= i || air_int_width(f->v[v->a].type) != 64 || v->imm)
          return 0;
        if (v->op == AIR_VA_ARG) {
          if (v->aux < AIR_VA_I32 || v->aux > AIR_VA_F64 || v->b || v->c ||
              v->type != (v->aux == AIR_VA_F64 ? AIR_F64 :
                           v->aux == AIR_VA_I32 || v->aux == AIR_VA_I64 ? AIR_I64 : AIR_U64))
            return 0;
        } else if (v->aux || v->type != AIR_U64 || v->c ||
                   (v->op == AIR_VA_END ? v->b != 0 :
                    v->b >= i || air_int_width(f->v[v->b].type) != 64))
          return 0;
      }
      if (v->op == AIR_STACK_ALLOC &&
          (v->aux <= 0 || (v->aux & (v->aux-1)) || v->type != AIR_U64)) return 0;
      if (v->op == AIR_ARG && v->imm >= f->argc)
        return 0;
      if(v->op==AIR_ARG&&f->param_f64&&air_x64_vec_arg_bytes(f->param_f64[v->imm])&&v->type!=AIR_U64)
        return 0;
      if ((v->op == AIR_ICMP && (unsigned)v->aux > AIR_CC_UGE) ||
          (v->op == AIR_FCMP && (unsigned)v->aux >= AIR_CC_ULT))
        return 0;
      if ((v->op == AIR_VGET || v->op == AIR_VSET) && v->imm >= f->nvars)
        return 0;
      if (v->op == AIR_LADDR && (unsigned)v->aux >= f->nb)
        return 0;
      /* Keep symbolic provenance only on its explicit representation: an
       * AIR_IMM symbol identity or sealed native GOT address load. */
      if (v->symbol_kind == AIR_SYMBOL_X64_GOTPCRELX) {
        if (v->op != AIR_X64_ABS_ADDR32 || v->type != AIR_U64 ||
            !f->is_aot || v->imm) return 0;
      }
      /* The native C TLS producer uses an address-relocation opcode for
       * ELF LE/IE offsets, not a literal. Admit the exact AOT descriptor
       * through shared flow/SSA; the linker symbol identity stays opaque. */
      else if (v->symbol_kind == AIR_SYMBOL_X64_TLS_TPOFF ||
          v->symbol_kind == AIR_SYMBOL_X64_TLS_GOTTPOFF) {
        if (v->op != AIR_X64_ABS_ADDR32 || v->type != AIR_U64 ||
            !f->is_aot || v->imm || v->aux < 0 || v->symbol_id ||
            v->a || v->b || v->c) return 0;
      } else if (v->symbol_kind == AIR_SYMBOL_WASM_TABLE) {
        if (v->op != AIR_IMM || (v->type != AIR_I64 && v->type != AIR_U64))
          return 0;
      } else if (v->symbol_kind != AIR_SYMBOL_NONE)
        return 0;
      if (arity >= 1 && !air_operand_defined(f, b->start, i, v->a))
        return 0;
      if (arity >= 2 && !air_operand_defined(f, b->start, i, v->b))
        return 0;
      if (arity == 3 && !air_operand_defined(f, b->start, i, v->c))
        return 0;
      /* All opcode-specific constraints below are disjoint. Dispatch once
       * rather than comparing every ordinary scalar value against every
       * native, vector, call, and semantic opcode. Keep the common operand,
       * flag and F32 checks on both the default and specialized paths. */
      switch (v->op) {
      case AIR_I128_BIN:
      case AIR_I128_SHIFT:
      case AIR_I128_FROM:
      case AIR_I128_TO:
      case AIR_I128_CMP:
        if (air_is_i128_semantic(v->op)) {
          if (air_int_width(f->v[v->a].type)!=64 || v->imm ||
              (v->op!=AIR_I128_TO&&v->type!=AIR_U64) ||
              (arity<2&&v->b)||(arity<3&&v->c)) return 0;
          switch(v->op){
          case AIR_I128_BIN:
            if((unsigned)v->aux>AIR_I128_NOT||air_int_width(f->v[v->b].type)!=64||
               air_int_width(f->v[v->c].type)!=64||(v->aux>=AIR_I128_NEG&&v->b!=v->c))return 0;
            break;
          case AIR_I128_SHIFT:
            if((unsigned)(v->aux&~AIR_I128_SHIFT_WORD)>AIR_I128_ASHR||
               air_int_width(f->v[v->b].type)!=64||air_int_width(f->v[v->c].type)!=64)return 0;
            break;
          case AIR_I128_FROM:
            if((unsigned)v->aux>AIR_I128_FP_UNSIGNED||
               (v->aux>=AIR_I128_FP_SIGNED?!air_is_float_type(f->v[v->b].type):air_int_width(f->v[v->b].type)!=64))return 0;
            break;
          case AIR_I128_TO:
            if((unsigned)v->aux<AIR_I128_FP_SIGNED||(unsigned)v->aux>AIR_I128_TRUNC||
               (v->aux<=AIR_I128_FP_UNSIGNED?!air_is_float_type(v->type):air_int_width(v->type)!=64))return 0;
            break;
          case AIR_I128_CMP:
            if((unsigned)v->aux>AIR_CC_UGE||air_int_width(f->v[v->b].type)!=64)return 0;
            break;
          default:return 0;
          }
        }
        break;
      case AIR_F80_LITERAL:
      case AIR_F80_BIN:
      case AIR_F80_FROM:
      case AIR_F80_TO:
      case AIR_F80_CMP:
        if (air_is_f80_semantic(v->op)) {
          if (air_int_width(f->v[v->a].type)!=64 ||
              (v->op!=AIR_F80_TO&&v->type!=AIR_U64) ||
              (v->op!=AIR_F80_LITERAL&&v->imm) ||
              (arity<2&&v->b) || (arity<3&&v->c)) return 0;
          switch(v->op){
          case AIR_F80_LITERAL:if((unsigned)v->aux>65535)return 0;break;
          case AIR_F80_BIN:if((unsigned)v->aux>AIR_F80_NEG||air_int_width(f->v[v->b].type)!=64||air_int_width(f->v[v->c].type)!=64||(v->aux==AIR_F80_NEG&&v->b!=v->c))return 0;break;
          case AIR_F80_FROM:if((unsigned)v->aux>AIR_F80_FLOAT||(v->aux==AIR_F80_FLOAT?!air_is_float_type(f->v[v->b].type):air_int_width(f->v[v->b].type)!=64))return 0;break;
          case AIR_F80_TO:if((unsigned)v->aux>AIR_F80_TRUTH||(v->aux==AIR_F80_FLOAT?!air_is_float_type(v->type):v->type!=(v->aux==AIR_F80_SIGNED?AIR_I64:AIR_U64)))return 0;break;
          case AIR_F80_CMP:if((unsigned)v->aux>AIR_CC_SGE||air_int_width(f->v[v->b].type)!=64)return 0;break;
          default:return 0;
          }
        }
        break;
      case AIR_LOAD:
      case AIR_STORE:
        if (air_mem_has_unknown_mode(v) ||
            (air_mem_is_volatile(v) && !air_volatile_mode_valid(f, v))) return 0;
        break;
      case AIR_X64_SEG_LOAD:
      case AIR_X64_SEG_STORE:
        if (v->op == AIR_X64_SEG_LOAD || v->op == AIR_X64_SEG_STORE) {
          if (!air_x64_segment_mode_valid(v) || air_int_width(v->type)!=64 ||
              air_int_width(f->v[v->a].type)!=64 ||
              (v->op==AIR_X64_SEG_STORE && air_int_width(f->v[v->b].type)!=64)) return 0;
        }
        break;
      case AIR_X64_ATOMIC_EXCHANGE:
      case AIR_X64_ATOMIC_LOAD:
        if ((v->op==AIR_X64_ATOMIC_EXCHANGE || v->op==AIR_X64_ATOMIC_LOAD) &&
            (!air_x64_atomic_mode_valid(v) || air_int_width(v->type)!=64 ||
             air_int_width(f->v[v->a].type)!=64 ||
             (v->op==AIR_X64_ATOMIC_EXCHANGE && air_int_width(f->v[v->b].type)!=64))) return 0;
        break;
      case AIR_WORD_BUILTIN:
        if (!air_word_builtin_mode_valid(v->aux) || v->imm ||
            air_int_width(f->v[v->a].type)!=64 ||
            (air_word_builtin_kind(v->aux)==AIR_WORD_OP_POPCNT ?
             air_int_width(v->type)!=64 : v->type!=AIR_U64)) return 0;
        break;
      case AIR_ZEXT:
      case AIR_SEXT:
        /* Extension amount is a byte count. The text format and the
         * interpreter accept 1/2/4 only; air_fold_un has no case for 8 and
         * would silently treat it as a 32-bit truncation. */
        if ((v->op == AIR_ZEXT || v->op == AIR_SEXT) &&
            (v->aux != 1 && v->aux != 2 && v->aux != 4))
          return 0;
        break;
      case AIR_X64_CRC32:
        if (v->op == AIR_X64_CRC32 && (!air_x64_atomic_mode_valid(v) || v->type!=AIR_U64 ||
            air_int_width(f->v[v->a].type)!=64 || air_int_width(f->v[v->b].type)!=64)) return 0;
        break;
      case AIR_X64_BMI:
        if (!air_x64_bmi_mode_valid(v)||v->type!=AIR_U64||air_int_width(f->v[v->a].type)!=64||
            air_int_width(f->v[v->b].type)!=64) return 0;
        break;
      case AIR_MEMORY:
        if (!air_memory_fixed_size(v, air_memory_contract(v->op, v->aux))) return 0;
        break;
      case AIR_MEMCHR:
        if (v->op == AIR_MEMCHR &&
            (v->type != AIR_U64 || air_int_width(f->v[v->a].type) != 64 ||
             air_int_width(f->v[v->c].type) != 64 ||
             !air_int_width(f->v[v->b].type))) return 0;
        break;
      case AIR_STRLEN:
        if (v->op == AIR_STRLEN &&
            (v->type != AIR_U64 || air_int_width(f->v[v->a].type) != 64)) return 0;
        break;
      case AIR_GF2P8AFFINE:
        if (v->op == AIR_GF2P8AFFINE &&
            (air_int_width(v->type) != 64 || air_int_width(f->v[v->a].type) != 64 ||
             air_int_width(f->v[v->b].type) != 64 || v->imm > 255u))
          return 0;
        break;
      case AIR_BYTE_XLAT:
        if (v->op == AIR_BYTE_XLAT &&
            (air_int_width(v->type) != 64 || air_int_width(f->v[v->a].type) != 64 ||
             air_int_width(f->v[v->b].type) != 64 || air_int_width(f->v[v->c].type) != 64))
          return 0;
        break;
      case AIR_CLMUL:
        if (v->op == AIR_CLMUL &&
            (air_int_width(v->type) != 64 || air_int_width(f->v[v->a].type) != 64 ||
             air_int_width(f->v[v->b].type) != 64 || (v->aux != 0 && v->aux != 1)))
          return 0;
        break;
      case AIR_CUSE:
        if (v->op == AIR_CUSE &&
            (air_int_width(v->type) != 64 || air_int_width(f->v[v->a].type) != 64 ||
             air_int_width(f->v[v->b].type) != 64 || air_int_width(f->v[v->c].type) != 64 ||
             v->imm < 1u || v->imm > 255u))
          return 0;
        break;
      case AIR_STRCPY:
        if (v->op == AIR_STRCPY &&
            (air_int_width(v->type) != 64 || air_int_width(f->v[v->a].type) != 64 ||
             air_int_width(f->v[v->b].type) != 64))
          return 0;
        break;
      case AIR_BLIT_KEY8:
        if (v->op == AIR_BLIT_KEY8 &&
            (air_int_width(v->type) != 64 || air_int_width(f->v[v->a].type) != 64 ||
             air_int_width(f->v[v->b].type) != 64 || air_int_width(f->v[v->c].type) != 64 ||
             v->imm > 255u))
          return 0;
        break;
      case AIR_BYTE_SCAN_LUT:
        if (v->op == AIR_BYTE_SCAN_LUT &&
            (air_int_width(v->type) != 64 || air_int_width(f->v[v->a].type) != 64 ||
             air_int_width(f->v[v->b].type) != 64))
          return 0;
        break;
      case AIR_V128_BIN_MEM:
        if (v->op == AIR_V128_BIN_MEM &&
            ((unsigned)v->aux > AIR_VEC_XOR || v->type != AIR_U64 ||
             air_int_width(f->v[v->a].type) != 64 ||
             air_int_width(f->v[v->b].type) != 64 ||
             air_int_width(f->v[v->c].type) != 64))
          return 0;
        break;
      case AIR_V128_FMA_ACCUM_MEM:
        if (v->op == AIR_V128_FMA_ACCUM_MEM &&
            (v->type != AIR_U64 || (v->imm & ~UINT64_C(33)) ||
             (v->aux != 4 && v->aux != 8) ||
             air_int_width(f->v[v->a].type)!=64 ||
             air_int_width(f->v[v->b].type)!=64 ||
             air_int_width(f->v[v->c].type)!=64)) return 0;
        break;
      case AIR_V128_LANE_MEM:
      case AIR_V256_LANE_MEM:
        if (v->op == AIR_V128_LANE_MEM || v->op == AIR_V256_LANE_MEM) {
          unsigned lane = air_lane_mem_kind((unsigned)v->aux);
          if (air_lane_mem_le((unsigned)v->aux) &
              (((v->aux & AIR_LANE_ACCUMULATE) != 0) |
               ((lane != AIR_LANE_CMPEQ) & (lane != AIR_LANE_CMPSGE) & (lane != AIR_LANE_CMPSGT)) |
               ((lane != AIR_LANE_CMPEQ) & (v->imm == 8)))) return 0;
          int is_conv = lane == AIR_LANE_WIDEN_Z || lane == AIR_LANE_WIDEN_S ||
                        lane == AIR_LANE_NARROW;
          int is_fp_ext = (lane == AIR_LANE_FMIN || lane == AIR_LANE_FMAX ||
                           lane == AIR_LANE_FSQRT);
          if ((lane > AIR_LANE_PAIR_MUL32 && !is_fp_ext) || v->type != AIR_U64 ||
              air_int_width(f->v[v->a].type) != 64 ||
              air_int_width(f->v[v->b].type) != 64 ||
              air_int_width(f->v[v->c].type) != 64)
            return 0;
          if (is_fp_ext) {
            if (v->op != AIR_V128_LANE_MEM ||
                ((unsigned)v->aux & AIR_LANE_ACCUMULATE) ||
                (v->imm != 4 && v->imm != 8))
              return 0;
          } else if (lane == AIR_LANE_PAIR_ADD64 || lane == AIR_LANE_PAIR_MUL32) {
            if (v->op != AIR_V128_LANE_MEM || v->imm != 8 ||
                !(v->aux & AIR_LANE_ACCUMULATE)) return 0;
          } else if (is_conv) {
            unsigned sw = (unsigned)(v->imm & 15u), dw = (unsigned)((v->imm >> 4) & 15u);
            unsigned vb = v->op == AIR_V256_LANE_MEM ? 32u : 16u;
            if (((unsigned)v->aux & AIR_LANE_ACCUMULATE) || (v->imm & ~UINT64_C(0xff)) ||
                (sw != 1 && sw != 2 && sw != 4 && sw != 8) ||
                (dw != 1 && dw != 2 && dw != 4 && dw != 8))
              return 0;
            if (lane == AIR_LANE_NARROW) {
              if (sw <= dw || (16u / sw) * dw < 4) return 0;
            } else {
              if (sw >= dw || (vb / dw) * sw < 4) return 0;
            }
          } else {
            if ((v->imm != 1 && v->imm != 2 && v->imm != 4 && v->imm != 8) ||
                ((unsigned)v->aux & AIR_LANE_ACCUMULATE &&
                 !(lane == AIR_LANE_AND || lane == AIR_LANE_OR || lane == AIR_LANE_XOR ||
                   lane == AIR_LANE_ADD || lane == AIR_LANE_SUB ||
                   lane == AIR_LANE_FADD || lane == AIR_LANE_ADDW32_LO ||
                   lane == AIR_LANE_ADDW32_HI || lane == AIR_LANE_MADDW_LO ||
                   lane == AIR_LANE_MADDW_HI ||
                   (lane >= AIR_LANE_MIN_S && lane <= AIR_LANE_MAX_U))))
              return 0;
            if (lane == AIR_LANE_SUBUS && (v->imm != 1 && v->imm != 2))
              return 0;
            if (lane >= AIR_LANE_FADD && lane <= AIR_LANE_FDIV &&
                (v->imm != 4 && v->imm != 8))
              return 0;
            if ((lane == AIR_LANE_ADDW32_LO || lane == AIR_LANE_ADDW32_HI) &&
                (!((unsigned)v->aux & AIR_LANE_ACCUMULATE) || v->imm != 4))
              return 0;
            if ((lane == AIR_LANE_MADDW_LO || lane == AIR_LANE_MADDW_HI) &&
                (!((unsigned)v->aux & AIR_LANE_ACCUMULATE) || v->imm != 2))
              return 0;
          }
        }
        break;
      case AIR_V128_LOAD:
        if (v->op == AIR_V128_LOAD &&
            (!air_is_xmm_type(v->type) || air_int_width(f->v[v->a].type) != 64 ||
             (v->aux != 0 && v->aux != AIR_VEC_MEM_ALIGNED &&
              ((air_val_vec_bytes(v) != 16u && air_val_vec_bytes(v) != 32u) ||
               (unsigned)v->aux > 6u))))
          return 0;
        break;
      case AIR_V128_STORE:
        if (v->op == AIR_V128_STORE &&
            (air_int_width(f->v[v->a].type) != 64 ||
             !air_is_xmm_type(f->v[v->b].type)))
          return 0;
        break;
      case AIR_V128_BIN_RR:
        if (v->op == AIR_V128_BIN_RR &&
            ((unsigned)v->aux > AIR_VEC_XOR ||
             !air_is_xmm_type(f->v[v->b].type) ||
             !air_is_xmm_type(f->v[v->c].type) ||
             air_int_width(f->v[v->a].type) != 64))
          return 0;
        break;
      case AIR_V128_LANE_RR:
        if (v->op == AIR_V128_LANE_RR) {
          unsigned vb = air_val_vec_bytes(v);
          if (v->type != AIR_SVEC || (vb != 16u && vb != 32u && vb != 64u) ||
              f->v[v->a].type != AIR_SVEC || f->v[v->b].type != AIR_SVEC ||
              air_val_vec_bytes(&f->v[v->a]) != vb || air_val_vec_bytes(&f->v[v->b]) != vb ||
              !air_simd_lane_rr_valid((unsigned)v->aux, vb, v->imm, v->vec_bytes))
            return 0;
        }
        break;
      case AIR_V128_SPLAT_RR:
        if (v->op == AIR_V128_SPLAT_RR) {
          unsigned vb = air_val_vec_bytes(v);
          if (v->type != AIR_SVEC || v->aux != 0 ||
              !air_simd_splat_rr_valid(vb, v->imm, f->v[v->a].type))
            return 0;
        }
        break;
      case AIR_V256_FMADD_RR:
        if (v->op == AIR_V256_FMADD_RR) {
          unsigned vb = air_val_vec_bytes(v);
          if (v->type != AIR_SVEC || (vb != 16u && vb != 32u && vb != 64u) ||
              f->v[v->a].type != AIR_SVEC || f->v[v->b].type != AIR_SVEC ||
              f->v[v->c].type != AIR_SVEC ||
              air_val_vec_bytes(&f->v[v->a]) != vb ||
              air_val_vec_bytes(&f->v[v->b]) != vb ||
              air_val_vec_bytes(&f->v[v->c]) != vb ||
              (v->aux != 0 && (v->aux != AIR_LANE_BLENDV || vb != 32u) &&
               (v->aux != AIR_LANE_FMA_EXACT || (vb != 16u && vb != 32u))) ||
              (v->imm != 4 && v->imm != 8))
            return 0;
        }
        break;
      case AIR_VEC_CMP_MASK:
        if (v->op == AIR_VEC_CMP_MASK) {
          AirType vt = f->v[v->a].type;
          unsigned cc = (unsigned)v->aux & 15u;
          int is_fp = ((unsigned)v->aux & (unsigned)AIR_CMP_MASK_FP) != 0;
          /* Accept either register-SSA AIR_SVEC (16/32/64B) or Wasm/MEM_V128 frame addresses (I64/U64). */
          int is_reg_vec = (vt == AIR_SVEC);
          unsigned vb = is_reg_vec ? air_val_vec_bytes(&f->v[v->a]) : 0u;
          int is_mem_vec = (air_int_width(vt) == 64 && air_int_width(f->v[v->b].type) == 64);
          if ((!is_reg_vec && !is_mem_vec) ||
              (is_reg_vec && (f->v[v->b].type != AIR_SVEC ||
                              air_val_vec_bytes(&f->v[v->b]) != vb ||
                              (vb != 16u && vb != 32u && vb != 64u))) ||
              air_int_width(v->type) != 64 ||
              ((unsigned)v->aux & ~(15u | (unsigned)AIR_CMP_MASK_FP)) ||
              cc > AIR_CC_SGE)
            return 0;
          if (is_fp) {
            if (v->imm != 4 && v->imm != 8) return 0;
          } else {
            if (v->imm != 1 && v->imm != 2 && v->imm != 4 && v->imm != 8)
              return 0;
            if (vb == 64u && v->imm < 4) return 0;
          }
        }
        break;
      case AIR_SVEC_VL:
      case AIR_SVEC_SETVL:
      case AIR_SVEC_LOAD:
      case AIR_SVEC_STORE:
      case AIR_SVEC_SPLAT:
      case AIR_SVEC_LANE:
      case AIR_SVEC_FMADD:
      case AIR_SVEC_CMP_MASK:
      case AIR_SVEC_REDUCE:
      case AIR_SVEC_EXTRACT:
        if (v->op >= AIR_SVEC_VL && v->op <= AIR_SVEC_EXTRACT) {
          if (v->imm >= AIR_TYPE_COUNT) return 0;
          AirType et = (AirType)v->imm;
          unsigned eb = air_svec_elem_bytes(et);
          if (!eb) return 0;
          if (v->op == AIR_SVEC_VL) {
            if (air_int_width(v->type) != 64 || v->aux != 0) return 0;
          } else if (v->op == AIR_SVEC_SETVL) {
            if (air_int_width(v->type) != 64 || air_int_width(f->v[v->a].type) != 64 ||
                v->aux != 0)
              return 0;
          } else if (v->op == AIR_SVEC_LOAD) {
            if (v->type != AIR_SVEC || air_int_width(f->v[v->a].type) != 64)
              return 0;
            /* aux==0: dense load; aux 1..6: widening load (I8/I16/U8/U16->I32, I32/U32->I64). */
            if (v->aux != 0) {
              if ((unsigned)v->aux > 6u || air_is_float_type(et)) return 0;
              unsigned req_eb = (v->aux == 3 || v->aux == 6) ? 8u : 4u;
              if (eb != req_eb) return 0;
            }
          } else if (v->op == AIR_SVEC_STORE) {
            if (air_int_width(f->v[v->a].type) != 64 || f->v[v->b].type != AIR_SVEC || v->aux != 0)
              return 0;
          } else if (v->op == AIR_SVEC_SPLAT) {
            AirType st = f->v[v->a].type;
            if (v->type != AIR_SVEC || v->aux != 0) return 0;
            if (air_is_float_type(et)) { if (st != et) return 0; }
            else { if (air_int_width(st) == 0) return 0; }
          } else if (v->op == AIR_SVEC_LANE) {
            if (v->type != AIR_SVEC || f->v[v->a].type != AIR_SVEC ||
                f->v[v->b].type != AIR_SVEC ||
                !air_simd_svec_lane_valid((unsigned)v->aux, et))
              return 0;
          } else if (v->op == AIR_SVEC_FMADD) {
            if (v->type != AIR_SVEC || f->v[v->a].type != AIR_SVEC ||
                f->v[v->b].type != AIR_SVEC || f->v[v->c].type != AIR_SVEC ||
                !air_is_float_type(et) || v->aux != 0)
              return 0;
          } else if (v->op == AIR_SVEC_CMP_MASK) {
            if (air_int_width(v->type) != 64 || f->v[v->a].type != AIR_SVEC ||
                f->v[v->b].type != AIR_SVEC || (unsigned)v->aux > AIR_CC_SGE)
              return 0;
          } else if (v->op == AIR_SVEC_REDUCE) {
            unsigned lane = (unsigned)v->aux;
            if (f->v[v->a].type != AIR_SVEC) return 0;
            if (air_is_float_type(et)) {
              if (v->type != et) return 0;
              if (lane != AIR_LANE_FADD && lane != AIR_LANE_FMUL &&
                  lane != AIR_LANE_FMIN && lane != AIR_LANE_FMAX)
                return 0;
            } else {
              if (air_int_width(v->type) < eb * 8u) return 0;
              if (lane != AIR_LANE_ADD && lane != AIR_LANE_MUL &&
                  lane != AIR_LANE_MIN_S && lane != AIR_LANE_MAX_S &&
                  lane != AIR_LANE_AND && lane != AIR_LANE_OR && lane != AIR_LANE_XOR)
                return 0;
            }
          } else if (v->op == AIR_SVEC_EXTRACT) {
            if (f->v[v->a].type != AIR_SVEC || air_int_width(f->v[v->b].type) != 64 ||
                v->aux != 0)
              return 0;
            if (air_is_float_type(et)) { if (v->type != et) return 0; }
            else { if (air_int_width(v->type) < eb * 8u) return 0; }
          }
        }
        break;
      case AIR_X64_V256_MOVEMASK:
        if (v->op == AIR_X64_V256_MOVEMASK &&
            (v->type != AIR_U64 || v->aux ||
             air_int_width(f->v[v->a].type) != 64))
          return 0;
        break;
      case AIR_X64_V128_MOVEMASK:
      case AIR_X64_V128_SHR_BYTES:
      case AIR_X64_V128_MOVNTDQ:
        if (v->op>=AIR_X64_V128_MOVEMASK && v->op<=AIR_X64_V128_MOVNTDQ &&
            (v->type!=AIR_U64 || air_int_width(f->v[v->a].type)!=64 ||
             (arity>=2 && air_int_width(f->v[v->b].type)!=64) ||
             (arity==3 && air_int_width(f->v[v->c].type)!=64) ||
             (v->op==AIR_X64_V128_MOVEMASK && (unsigned)v->aux>1) ||
             (v->op==AIR_X64_V128_MOVNTDQ && v->aux) ||
             (v->op==AIR_X64_V128_SHR_BYTES && (unsigned)v->aux>255))) return 0;
        break;
#if AIR_EXPERIMENTAL_E2K_PACKED
      case AIR_V128_ARITH_MEM:
        if (v->op == AIR_V128_ARITH_MEM &&
            ((unsigned)v->aux > AIR_VEC_SUB64 ||
             (v->imm && v->imm != 16 &&
              !(air_e2k_qp_burst(v->imm) && f->is_aot && f->e2k_packed_private &&
                !f->e2k_blocks)) ||
             v->type != AIR_U64 || air_int_width(f->v[v->a].type) != 64 ||
             air_int_width(f->v[v->b].type) != 64 || air_int_width(f->v[v->c].type) != 64))
          return 0;
        break;
#endif
      case AIR_ATOMIC_CAS:
        if (v->op == AIR_ATOMIC_CAS &&
            ((v->aux != 1 && v->aux != 2 && v->aux != 4 && v->aux != 8) ||
             v->type != AIR_U64 || air_int_width(f->v[v->a].type) != 64 ||
             air_int_width(f->v[v->b].type) < (unsigned)v->aux * 8 ||
             air_int_width(f->v[v->c].type) < (unsigned)v->aux * 8))
          return 0;
        break;
      case AIR_CALL:
        if (v->op == AIR_CALL) {
          if ((unsigned)v->aux >= f->ncalls)
            return 0;
          const AirCall *c = &f->calls[v->aux];
          if(c->x64_tls_gd && (c->nargs || c->is_self_tail || v->type!=AIR_U64 ||
                              f->npins))
            return 0;
          int home_size=(int)air_x64_result_home_bytes(c->sysv_ret_abi);
          if(c->sysv_ret_abi && (c->sysv_ret_offset>-home_size ||
                                -(int64_t)c->sysv_ret_offset>f->frame_size))return 0;
          if (!c->is_short && !air_operand_defined(f, b->start, i, v->a))
            return 0;
          if (c->arg_start > f->ncall_args || c->nargs > f->ncall_args-c->arg_start ||
              c->vararg_fixed>c->nargs || (!c->is_vararg && c->vararg_fixed))
            return 0;
          unsigned mem_args=0;
          for (unsigned j = 0; j < c->nargs; j++) {
            const AirCallArg *arg = &f->call_args[c->arg_start + j];
            AirStackArg a=arg->on_stack;
            if(a.size){
              if(arg->is_f64 || !air_sysv_stack_arg_budget(a,&mem_args)) return 0;
            }
            if (!air_operand_defined(f, b->start, i, arg->val))
              return 0;
            if(air_x64_vec_arg_bytes(arg->is_f64)&&air_int_width(f->v[arg->val].type)!=64)
              return 0;
            if (f->v[arg->val].type == AIR_F32 &&
                (!arg->is_f64 || (c->is_vararg && j>=c->vararg_fixed)))
              return 0; /* C variadic callers must promote float explicitly. */
          }
          if (c->has_vargc_val && !air_operand_defined(f, b->start, i, c->vargc_val))
            return 0;
        }
        break;
      case AIR_PREFETCH:
        if (v->op == AIR_PREFETCH && (v->type != AIR_U64 || v->b || v->c ||
                                     v->imm || (unsigned)v->aux > 7 ||
                                     air_int_width(f->v[v->a].type) != 64)) return 0;
        break;
      case AIR_X64_PAUSE:
        if (v->op == AIR_X64_PAUSE && (v->type != AIR_U64 || v->a || v->b || v->c ||
                                          v->aux || v->imm)) return 0;
        break;
      case AIR_RAW_ASM:
        if (v->op == AIR_RAW_ASM && (unsigned)v->aux >= f->nasms)
          return 0;
        break;
      default:
        break;
      }
      if (v->flags) {
        AirOpMeta om = air_op_meta(v->op);
        uint8_t allowed = f->ssa_mode ? om.valid_flags
            : (uint8_t)(om.valid_flags & AIR_VALUE_KNOWN_FLAGS);
        if ((v->flags & (uint8_t)~allowed) != 0)
          return 0;
        if ((v->flags & AIR_VALUE_KNOWN_FLAGS) && v->op != AIR_NOP &&
            (!air_op_allows_wrap_flags(v->op) || !air_int_width(v->type)))
          return 0;
      }
      if (has_f32 && !air_f32_operands_valid(f,v,arity))
        return 0;
    }
    if ((unsigned)b->exit >= AIR_EXIT_COUNT)
      return 0;
    if (air_exit_has_value(b->exit) &&
        !air_operand_defined(f, b->start, b->end, b->result))
      return 0;
    if (b->exit==AIR_RET && air_x87_result_slots(f->sysv_ret_abi) &&
        air_int_width(f->v[b->result].type)!=64)
      return 0;
    if (air_exit_has_value(b->exit) &&
        f->v[b->result].type == AIR_F32 && (b->exit != AIR_RET || !f->ret_f64))
      return 0;
    if (b->exit == AIR_SWITCH && !air_switch_valid(f, b, &switch_budget))
      return 0;
    if ((b->exit == AIR_JMP || b->exit == AIR_JNZ) && b->target >= f->nb)
      return 0;
    if (b->exit == AIR_JNZ) {
      uint16_t allowed_bf = AIR_BLOCK_EXPLICIT_FALSE |
          (f->ssa_mode ? (AIR_BLOCK_HAS_PARAMS | AIR_BLOCK_HAS_EDGES) : 0u);
      if (b->flags & (uint16_t)~allowed_bf)
        return 0;
      if (!(b->flags & AIR_BLOCK_EXPLICIT_FALSE) && b->target_false)
        return 0;
      if (air_jnz_false(b, k) >= f->nb)
        return 0;
    }
    if (b->exit == AIR_NEXT && k + 1 >= f->nb)
      return 0;
    end = b->end;
  }
  return end == f->nv;
}

/*@ logic integer air_extended_bits(integer op, integer x, integer mask) =
      (op == AIR_SEXT && (x & mask) > mask / 2)
        ? ((0xffffffffffffffff - mask) | (x & mask)) : (x & mask);
*/
/*@ requires \valid(out);
    assigns *out;
    ensures \result == 0 || \result == 1;
    ensures (op == AIR_SEXT || op == AIR_ZEXT) ==> \result == 1;
    ensures (op == AIR_SEXT || op == AIR_ZEXT) && aux == 1 ==>
        *out == air_extended_bits(op, val, 0xff);
    ensures (op == AIR_SEXT || op == AIR_ZEXT) && aux == 2 ==>
        *out == air_extended_bits(op, val, 0xffff);
    ensures (op == AIR_SEXT || op == AIR_ZEXT) && aux == 4 ==>
        *out == air_extended_bits(op, val, 0xffffffff);
*/
static int air_fold_un(AirOp op, int aux, uint64_t val, uint64_t *out) {
  if (op == AIR_COPY) return 0;
  if ((op == AIR_SEXT || op == AIR_ZEXT) && aux != 1 && aux != 2) aux = 4;
  return air_eval_un(op, aux, val, out);
}

/* Exact IEEE-754 power-of-two divisor reciprocal check for F32 and F64.
 * Requires both d = +/-2^k and 1/d = +/-2^-k to be normal IEEE-754 floats
 * (F64: 1 <= exp <= 2045 i.e. |k| <= 1022; F32: 1 <= exp <= 253 i.e. |k| <= 126).
 * Excluding exp = 2046 (2^1023, whose reciprocal 2^-1023 is subnormal) keeps
 * x / d == x * (1/d) bit-exact for all finite, subnormal, +/-0, +/-inf, and
 * NaN inputs in all rounding modes and even under FTZ/DAZ. */
static inline int air_fp_pow2_recip(AirType ty, uint64_t bits, uint64_t *recip_out) {
  if (ty == AIR_F64) {
    uint64_t sign = bits & (UINT64_C(1) << 63);
    uint64_t exp = (bits >> 52) & 0x7ffu;
    uint64_t mant = bits & ((UINT64_C(1) << 52) - 1u);
    if (mant != 0 || exp < 1u || exp > 2045u) return 0;
    *recip_out = sign | ((2046u - exp) << 52);
    return 1;
  }
  if (ty == AIR_F32) {
    uint32_t b32 = (uint32_t)bits;
    uint32_t sign = b32 & (UINT32_C(1) << 31);
    uint32_t exp = (b32 >> 23) & 0xffu;
    uint32_t mant = b32 & ((UINT32_C(1) << 23) - 1u);
    if (mant != 0 || exp < 1u || exp > 253u) return 0;
    *recip_out = (uint64_t)(sign | ((254u - exp) << 23));
    return 1;
  }
  return 0;
}

static int air_fold_fp_un(AirOp op, AirType dst_ty, AirType src_ty,
                          uint64_t val, uint64_t *out) {
  switch (op) {
  case AIR_FABS:
    if (!air_is_float_type(dst_ty) || src_ty != dst_ty) return 0;
    *out = dst_ty == AIR_F32 ? (val & 0x7fffffffULL) : (val & 0x7fffffffffffffffULL);
    return 1;
  case AIR_FNEG:
    if (!air_is_float_type(dst_ty) || src_ty != dst_ty) return 0;
    *out = val ^ (dst_ty == AIR_F32 ? (UINT64_C(1) << 31) : (UINT64_C(1) << 63));
    return 1;
  case AIR_I2F:
  case AIR_U2F: {
    if (air_is_float_type(src_ty) || !air_is_float_type(dst_ty)) return 0;
    unsigned w = air_int_width(src_ty);
    if (!w) return 0;
    if (w < 64) {
      uint64_t mask = (UINT64_C(1) << w) - 1u;
      val &= mask;
      if (op == AIR_I2F && (val & (UINT64_C(1) << (w - 1u))))
        val |= ~mask;
    }
    if (dst_ty == AIR_F64) {
      double d = op == AIR_I2F ? (double)(int64_t)val : (double)val;
      uint64_t bits = 0;
      memcpy(&bits, &d, 8);
      *out = bits;
      return 1;
    }
    float flt = op == AIR_I2F ? (float)(int64_t)val : (float)val;
    uint32_t bits = 0;
    memcpy(&bits, &flt, 4);
    *out = (uint64_t)bits;
    return 1;
  }
  case AIR_F2I:
  case AIR_F2U: {
    if (!air_is_float_type(src_ty) || air_int_width(dst_ty) != 64) return 0;
    double d = 0.0;
    if (src_ty == AIR_F32) {
      uint32_t b32 = (uint32_t)val;
      float flt = 0.0f;
      memcpy(&flt, &b32, 4);
      d = (double)flt;
    } else {
      memcpy(&d, &val, 8);
    }
    if (op == AIR_F2I) {
      if (!(d == d)) *out = 0;
      else if (d >= 9223372036854775808.0) *out = (uint64_t)INT64_MAX;
      else if (d <= -9223372036854775808.0) *out = (uint64_t)INT64_MIN;
      else *out = (uint64_t)(int64_t)d;
    } else {
      if (!(d == d) || d < 0.0) *out = 0;
      else if (d >= 18446744073709551616.0) *out = UINT64_MAX;
      else *out = (uint64_t)d;
    }
    return 1;
  }
  case AIR_BITCAST_I2F:
    if (air_is_float_type(src_ty) || !air_is_float_type(dst_ty)) return 0;
    *out = dst_ty == AIR_F32 ? (val & 0xffffffffULL) : val;
    return 1;
  case AIR_BITCAST_F2I:
    if (!air_is_float_type(src_ty) || air_is_float_type(dst_ty)) return 0;
    *out = src_ty == AIR_F32 ? (val & 0xffffffffULL) : val;
    return 1;
  case AIR_FCONVERT:
    if (src_ty == AIR_F32 && dst_ty == AIR_F64) {
      uint32_t b32 = (uint32_t)val;
      if ((b32 & 0x7fffffffu) > 0x7f800000u) return 0;
      float flt = 0.0f;
      memcpy(&flt, &b32, 4);
      double d = (double)flt;
      uint64_t bits = 0;
      memcpy(&bits, &d, 8);
      *out = bits;
      return 1;
    }
    if (src_ty == AIR_F64 && dst_ty == AIR_F32) {
      if ((val & 0x7fffffffffffffffULL) > 0x7ff0000000000000ULL) return 0;
      double d = 0.0;
      memcpy(&d, &val, 8);
      float flt = (float)d;
      uint32_t bits = 0;
      memcpy(&bits, &flt, 4);
      *out = (uint64_t)bits;
      return 1;
    }
    return 0;
  default:
    return 0;
  }
}

/*@ assigns \nothing;
    ensures op == AIR_ADD ==> \result == (uint64_t)(lhs + rhs);
    ensures op == AIR_SUB ==> \result == (uint64_t)(lhs - rhs);
    ensures op == AIR_MUL ==> \result == (uint64_t)(lhs * rhs);
    ensures op == AIR_AND ==> \result == (uint64_t)(lhs & rhs);
    ensures op == AIR_OR ==> \result == (uint64_t)(lhs | rhs);
    ensures op == AIR_XOR ==> \result == (uint64_t)(lhs ^ rhs);
*/
static uint64_t air_fold_bin(AirOp op, uint64_t lhs, uint64_t rhs) {
  uint64_t out = 0;
  return air_eval_bin_width(op, 64u, lhs, rhs, 0, &out) ? out : 0;
}

/*@ assigns \nothing;
    ensures \result == 0 || \result == 1;
*/
static uint64_t air_fold_icmp(AirCc cc, uint64_t a, uint64_t b) {
  return air_eval_icmp_width(cc, 64u, a, b);
}

/*@ requires \valid(shift_out);
    assigns *shift_out;
    ensures \result == 0 || \result == 1;
    ensures \result != 0 ==> *shift_out < 64;
*/
static inline int air_is_pow2(uint64_t x, unsigned *shift_out) {
  if (!x || (x & (x - 1u))) return 0;
  unsigned s = 0;
  /*@ loop invariant 0 <= s < 64;
      loop assigns s;
      loop variant 64 - s;
  */
  while (s < 63u && (x >> s) > 1u) s++;
  *shift_out = s;
  return 1;
}

/*@ assigns \nothing;
    ensures \result == 0 || \result == 1;
*/
static int air_is_identity_rhs(AirOp op, AirType type, uint64_t rhs_imm) {
  if (rhs_imm == 0 &&
      (op == AIR_ADD || op == AIR_SUB || op == AIR_OR || op == AIR_XOR ||
       op == AIR_SHL || op == AIR_SHR || op == AIR_SAR))
    return 1;
  if (rhs_imm == 1 && (op == AIR_MUL || op == AIR_SDIV || op == AIR_UDIV))
    return 1;
  /* AND with every bit of the value's width is the value itself. The
   * carrier may hold sign/zero bits above that width, so compare only the
   * bits the type actually defines. Unknown widths keep the full-word
   * spelling. */
  if (op == AIR_AND) {
    unsigned w = air_int_width(type);
    uint64_t mask = w && w < 64 ? (UINT64_C(1) << w) - 1 : UINT64_MAX;
    if ((rhs_imm & mask) == mask) return 1;
  }
  return 0;
}

/*@ assigns \nothing;
    ensures \result == 0 || \result == 1;
*/
static int air_is_zero_rhs(AirOp op, uint64_t rhs_imm) {
  if (op == AIR_MUL || op == AIR_AND) return rhs_imm == 0;
  /* The high half of a multiply by zero or one is zero, and any posit
   * remainder by one is zero. */
  if (op == AIR_UMULHI) return rhs_imm == 0 || rhs_imm == 1;
  if (op == AIR_UMOD || op == AIR_SMOD) return rhs_imm == 1;
  return 0;
}

/* Cheap bitwise folds now live in AIRRules/local combine. */

static int air_is_boolean(const AirValue *v) {
  return v->op == AIR_ICMP || v->op == AIR_FCMP || v->op == AIR_ZERO;
}

static AirCc air_invert_icmp(AirCc cc) {
  static const AirCc inverse[] = {
    [AIR_CC_EQ] = AIR_CC_NE, [AIR_CC_NE] = AIR_CC_EQ,
    [AIR_CC_SLT] = AIR_CC_SGE, [AIR_CC_SLE] = AIR_CC_SGT,
    [AIR_CC_SGT] = AIR_CC_SLE, [AIR_CC_SGE] = AIR_CC_SLT,
    [AIR_CC_ULT] = AIR_CC_UGE, [AIR_CC_ULE] = AIR_CC_UGT,
    [AIR_CC_UGT] = AIR_CC_ULE, [AIR_CC_UGE] = AIR_CC_ULT,
  };
  return inverse[cc];
}

/* Literal remainder traps only for zero or signed MIN / -1. */
static int air_rem_is_nontrapping(const AirFunction *f, const AirValue *v) {
  if (v->op != AIR_UMOD && v->op != AIR_SMOD) return 0;
  const AirValue *d = &f->v[v->b];
  return d->op == AIR_IMM && d->imm &&
         (v->op == AIR_UMOD || d->imm != UINT64_MAX);
}

static void air_mark_use(AirAllocation *alloc, unsigned id, unsigned at) {
  if (alloc->last[id] < at) alloc->last[id] = at;
}

static inline void air_liveness_use(AirAllocation *alloc, unsigned id, unsigned at) {
  if (alloc->last[id] < at) alloc->last[id] = at;
  if (alloc->uses && alloc->uses[id] < UINT16_MAX) alloc->uses[id]++;
}

#if AIR_EXPERIMENTAL_DEMAND_BITS
#include "block_demand_bits_seed.h"
/* Constant-specialized workers: the disabled path compiles the original
 * liveness transfer without any per-value demanded-bit work. */
static inline __attribute__((always_inline)) void air_liveness_block_mode(
    const AirFunction *f, AirAllocation *alloc,const AirBlock *b,int db) {
#else
static void air_liveness_block(const AirFunction *f, AirAllocation *alloc,
                               const AirBlock *b) {
#endif
  if (b->end > b->start) {
    memset(alloc->last + b->start, 0, (b->end - b->start) * sizeof *alloc->last);
    if (alloc->uses)
      memset(alloc->uses + b->start, 0, (b->end - b->start) * sizeof *alloc->uses);
  }
  if (air_exit_has_value(b->exit))
    air_liveness_use(alloc, b->result, b->end + 1);
  uint16_t bf = 0;
  for (unsigned i = b->end; i-- > b->start;) {
    const AirValue *v = &f->v[i];
    if (!alloc->last[i] && air_mode_has_side_effect(v->op, v->aux) &&
        !air_rem_is_nontrapping(f, v))
      alloc->last[i] = i + 1;
    if (!alloc->last[i]) continue;
    if (v->type == AIR_SVEC) bf |= AIR_BLK_HAS_SVEC;
    switch (v->op) {
#if AIR_EXPERIMENTAL_DEMAND_BITS
    case AIR_ZEXT:case AIR_SEXT:case AIR_AND:case AIR_OR:case AIR_XOR:
      /* The existing opcode dispatch is the sparse seed filter: never call
       * the seed predicate for any other kind of value. */
      if(db&&!(bf&AIR_BLK_HAS_DBIT_SEED)){
        unsigned src;uint64_t changed;
        if(air_db_seed(f,i,&src,&changed))bf|=AIR_BLK_HAS_DBIT_SEED;
      }
      break;
#endif
    case AIR_CALL: {
      bf |= AIR_BLK_HAS_CALL;
      const AirCall *c = &f->calls[v->aux];
      if (!c->is_short) air_liveness_use(alloc, v->a, i + 1);
      for (unsigned j = 0; j < c->nargs; j++)
        air_liveness_use(alloc, f->call_args[c->arg_start + j].val, i + 1);
      if (c->has_vargc_val) air_liveness_use(alloc, c->vargc_val, i + 1);
      continue;
    }
    case AIR_RAW_ASM: case AIR_BOUNDS_CHECK: case AIR_X64_PAUSE: case AIR_FENCE:
    case AIR_WASM_TRY: case AIR_WASM_LONGJMP: case AIR_WASM_AOT_YIELD:
      bf |= AIR_BLK_HAS_BARRIER; break;
    case AIR_ADD: case AIR_SUB: case AIR_MUL:
      bf |= AIR_BLK_HAS_ADDR_OP; break;
    case AIR_FRAME_ADDR:
      bf |= AIR_BLK_HAS_ADDR_OP | AIR_BLK_HAS_FRAME_ADDR; break;
    case AIR_SHL: case AIR_SHR: case AIR_SAR:
      if (v->op == AIR_SHL) bf |= AIR_BLK_HAS_ADDR_OP;
      if (v->b < f->nv && f->v[v->b].op != AIR_IMM) bf |= AIR_BLK_HAS_VAR_SHIFT;
      break;
    case AIR_SDIV: case AIR_UDIV: case AIR_SMOD: case AIR_UMOD: case AIR_UMULHI:
      bf |= AIR_BLK_HAS_DIV; break;
    case AIR_VSET:
      bf |= AIR_BLK_HAS_VSET; break;
    case AIR_PIN_GET: case AIR_PIN_SET: case AIR_PIN_ADDR:
      bf |= AIR_BLK_HAS_PIN; break;
    case AIR_FMA:
      bf |= AIR_BLK_HAS_FMA; break;
    case AIR_STACK_ALLOC: case AIR_STACK_RESTORE:
      bf |= AIR_BLK_HAS_DYN_STACK; break;
    case AIR_SYSV_VA_START:
      bf |= AIR_BLK_HAS_VA_START; break;
    case AIR_LOAD: case AIR_STORE:
      bf |= AIR_BLK_HAS_LOAD_STORE; break;
    default: break;
    }
    int n = air_mode_arity(v->op, v->aux);
    if (n >= 1) air_liveness_use(alloc, v->a, i + 1);
    if (n >= 2) air_liveness_use(alloc, v->b, i + 1);
    if (n == 3) air_liveness_use(alloc, v->c, i + 1);
  }
  if (alloc->block_flags && f->block && b >= f->block) {
    size_t idx = (size_t)(b - f->block);
    if (idx < alloc->bcap) alloc->block_flags[idx] = bf | AIR_BLK_VALID;
  }
}

#if AIR_EXPERIMENTAL_DEMAND_BITS
static void air_liveness_block(const AirFunction *f,AirAllocation *alloc,const AirBlock *b) {
  if(__atomic_load_n(&air_db_policy,__ATOMIC_RELAXED)>0)
    air_liveness_block_mode(f,alloc,b,1);
  else air_liveness_block_mode(f,alloc,b,0);
}
#endif

static unsigned air_follow_empty(const unsigned *empty_next, unsigned target) {
  for (unsigned hops = 0; hops < 16; hops++) {
    unsigned next = empty_next[target];
    if (next == UINT32_MAX || next == target) break;
    target = next;
  }
  return target;
}

/* The CFG rule specializes the ordinary direct-jump path below. The
 * fallback serves raw-header/bootstrapping users with no build generator. */
#include <air/rules/rewrite_cfg.h>

/* A relocation names a linker-resolved value, not its numeric placeholder. */
static inline int air_cfg_plain_imm(const AirValue *v) {
  return v->op == AIR_IMM && v->symbol_kind == AIR_SYMBOL_NONE;
}

static int air_eval_vget_expr(const AirFunction *f, unsigned id,
                              unsigned var_id, uint64_t imm_val,
                              unsigned depth, uint64_t *out) {
  if (depth > 4) return 0;
  const AirValue *v = &f->v[id];
  if (air_is_float_type(v->type)) return 0;
  if (air_cfg_plain_imm(v)) { *out = v->imm; return 1; }
  if (v->op == AIR_VGET) {
    if ((unsigned)v->imm != var_id) return 0;
    *out = imm_val;
    return 1;
  }
  if (v->op == AIR_COPY) {
    AirType st = f->v[v->a].type, dt = v->type;
    unsigned sw = air_int_width(st), dw = air_int_width(dt);
    if (v->aux || !air_eval_vget_expr(f, v->a, var_id, imm_val, depth + 1, out))
      return 0;
    /* This is a numeric-value proof, not just a truth-identity proof: an
     * enclosing comparison can observe both the truncation and the sign
     * of a previously truncated value widened back to a word. */
    if (dw == 32u && (sw == 32u || sw == 64u))
      return air_eval_un(air_int_signed(dt) ? AIR_SEXT : AIR_ZEXT, 4, *out, out);
    if (dw == 64u && sw == 32u)
      return air_eval_un(air_int_signed(st) ? AIR_SEXT : AIR_ZEXT, 4, *out, out);
    return (dw == 64u && sw == 64u) || dt == st;
  }
  if (v->op == AIR_ZERO) {
    uint64_t x = 0;
    unsigned w = air_int_width(f->v[v->a].type);
    if (!w || !air_eval_vget_expr(f, v->a, var_id, imm_val, depth + 1, &x)) return 0;
    *out = !(x & air_width_mask(w));
    return 1;
  }
  if (v->op == AIR_ICMP) {
    uint64_t x = 0, y = 0;
    unsigned w = air_int_width(f->v[v->a].type);
    if (!w || w != air_int_width(f->v[v->b].type) ||
        !air_eval_vget_expr(f, v->a, var_id, imm_val, depth + 1, &x) ||
        !air_eval_vget_expr(f, v->b, var_id, imm_val, depth + 1, &y))
      return 0;
    *out = air_eval_icmp_width((AirCc)v->aux, w, x, y);
    return 1;
  }
  return 0;
}

/* True iff block blk_idx has no side-effecting live ops and its AIR_JNZ
 * condition depends solely on var_id (and constants). */
static int air_eval_pure_vget_branch(const AirFunction *f,
                                     const AirAllocation *alloc,
                                     unsigned blk_idx, unsigned var_id,
                                     uint64_t imm_val, int *taken_out) {
  const AirBlock *t = &f->block[blk_idx];
  if (t->exit != AIR_JNZ) return 0;
  for (unsigned i = t->start; i < t->end; i++) {
    if (alloc->last[i] && air_mode_has_side_effect(f->v[i].op, f->v[i].aux))
      return 0;
  }
  uint64_t res = 0;
  if (!air_eval_vget_expr(f, t->result, var_id, imm_val, 0, &res))
    return 0;
  *taken_out = res != 0;
  return 1;
}

/* Bounded empty-block forwarding and pure single-var jump threading.
 * Never deletes/renumbers blocks or rewrites AIR_LADDR / AIR_JMPI targets. */
static void air_thread_jumps(AirFunction *f, AirAllocation *alloc,
                             const unsigned *exit_var,
                             const uint64_t *exit_imm,
                             unsigned *empty_next) {
  if (f->nb <= 1) return;
  for (unsigned k = 0; k < f->nb; k++) {
    const AirBlock *b = &f->block[k];
    empty_next[k] = UINT32_MAX;
    if (b->exit != AIR_JMP && b->exit != AIR_NEXT) continue;
    int has_live = 0;
    for (unsigned i = b->start; i < b->end; i++) {
      if (alloc->last[i]) { has_live = 1; break; }
    }
    if (!has_live)
      empty_next[k] = b->exit == AIR_JMP ? b->target : k + 1;
  }

  for (unsigned k = 0; k < f->nb; k++) {
    AirBlock *b = &f->block[k];
    if (b->exit == AIR_JMP) {
      unsigned t = air_rewrite_forward_empty_target(b, empty_next);
      if (exit_var[k] != UINT32_MAX) {
        for (unsigned h = 0; h < 8; h++) {
          int taken = 0;
          if (!air_eval_pure_vget_branch(f, alloc, t, exit_var[k], exit_imm[k], &taken))
            break;
          unsigned next = air_follow_empty(empty_next, taken ? f->block[t].target : air_jnz_false(&f->block[t], t));
          if (next == t) break;
          t = next;
        }
      }
      air_rewrite_commit_direct_jump(f, k, b, t);
    } else if (b->exit == AIR_JNZ) {
      unsigned orig_ft = air_jnz_false(b, k);
      unsigned t = air_follow_empty(empty_next, b->target);
      unsigned ft = air_follow_empty(empty_next, orig_ft);
      b->target = t;
      if (t == ft) {
        if (ft == k + 1) {
          b->exit = AIR_NEXT;
          b->target = 0;
        } else {
          b->exit = AIR_JMP;
          b->target = ft;
        }
        b->result = 0;
        air_block_clear_jnz_false(b);
        air_liveness_block(f, alloc, b);
      } else if ((b->flags & AIR_BLOCK_EXPLICIT_FALSE) && ft != orig_ft) {
        if (ft == k + 1u) air_block_clear_jnz_false(b);
        else air_block_set_jnz_false(b, ft);
      }
    } else if (b->exit == AIR_NEXT && exit_var[k] != UINT32_MAX) {
      unsigned t = air_follow_empty(empty_next, k + 1);
      int taken = 0;
      if (air_eval_pure_vget_branch(f, alloc, t, exit_var[k], exit_imm[k], &taken)) {
        unsigned dest = air_follow_empty(empty_next, taken ? f->block[t].target : air_jnz_false(&f->block[t], t));
        for (unsigned h = 0; h < 7; h++) {
          if (!air_eval_pure_vget_branch(f, alloc, dest, exit_var[k], exit_imm[k], &taken))
            break;
          unsigned next = air_follow_empty(empty_next, taken ? f->block[dest].target : air_jnz_false(&f->block[dest], dest));
          if (next == dest) break;
          dest = next;
        }
        if (dest != k + 1) {
          b->exit = AIR_JMP;
          b->target = dest;
        }
      }
    }
  }
}

/* Local folding and copy propagation can leave the same return in blocks
 * with quite different dead instructions. Only the result may still be live:
 * liveness also roots stores, calls, volatile accesses and possible traps.
 * Keep implicit fallthrough destinations in place and use them preferentially
 * as representatives. Other incoming edges are explicit and can be remapped. */
static uint64_t air_shared_returns(const AirFunction *f, const AirAllocation *a,
                                   uint64_t returns, uint64_t fallthrough,
                                   unsigned *redirect) {
  unsigned char slots[64] = {0}; /* block + 1, zero for an empty bucket */
  uint64_t merged = 0;
  while (returns) {
    uint64_t fixed = returns & fallthrough;
    unsigned k = (unsigned)__builtin_ctzll(fixed ? fixed : returns);
    uint64_t bit = UINT64_C(1) << k;
    returns &= ~bit;
    const AirBlock *b = &f->block[k];
    const AirValue *v = &f->v[b->result];
    if ((v->op != AIR_IMM && v->op != AIR_ARG && v->op != AIR_VGET) ||
        (!air_int_width(v->type) && v->type != AIR_BOOL) ||
        v->symbol_kind != AIR_SYMBOL_NONE) continue;
    unsigned i = b->start;
    while (i < b->end && (i == b->result || !a->last[i])) ++i;
    if (i != b->end) continue;

    /* A collision can only miss a merge. Folded immediates may still have
     * operand indices or aux bits from the original arithmetic operation. */
    unsigned slot = (unsigned)(v->imm ^ (v->imm >> 32) ^ (v->op * 17u)) & 63;
    if (slots[slot] && !fixed) {
      unsigned other = slots[slot] - 1;
      const AirValue *r = &f->v[f->block[other].result];
      if (v->op == r->op && v->type == r->type && v->imm == r->imm &&
          (v->op == AIR_IMM || v->aux == r->aux)) {
        redirect[k] = other;
        merged |= bit;
        continue;
      }
    }
    slots[slot] = (unsigned char)(k + 1);
  }
  return merged;
}

/* Compact reachable blocks in order and renumber every block/value reference
 * via AirBlockStore (single O(nv + nb) pass, no 128-block hard cliff).
 * Only the shared optimizer supplies up-to-date liveness for return merging.
 * LADDR keeps labelled blocks rooted, JMPI and raw asm have unknown edges. */
static unsigned air_compact_blocks(AirFunction *f, AirAllocation *alloc,
                                    unsigned cap, int merge_returns) {
  enum { AIR_UNREACH_STACK = 128 };
  if (!f->block || f->nb <= 1 || !cap || f->nb > cap || f->nb > AIR_MAX_BLOCKS ||
      f->nasms || (f->nswitches && !f->switches) ||
      (f->nswitch_cases && !f->switch_cases) ||
      f->x64_gnu_setjmp || f->block_counts || f->branch_prob ||
      f->ncir_hazard_certs || f->e2k_blocks ||
      (f->x64_opt_flags & AIR_X64_OPT_NO_CFG_CLEANUP))
    return 0;
  for (unsigned k = 0; k < f->nb; k++)
    if (f->block[k].exit == AIR_JMPI) return 0;
  merge_returns = merge_returns && f->nb <= 64 && !f->has_setjmp &&
      !f->x64_debug && !f->x64_cfi && !f->cir_hazard_certs &&
      !f->sysv_ret_abi && !f->ret_f64 && alloc && alloc->last;
  uint64_t returns = 0, fallthrough = 0;
  unsigned old_nb = f->nb;
  unsigned nwords = (old_nb + 63u) >> 6;
  uint64_t reach_buf[2] = {0, 0};
  unsigned stack_buf[AIR_UNREACH_STACK];
  uint32_t bmap_buf[AIR_UNREACH_STACK];
  uint64_t *reach = old_nb <= AIR_UNREACH_STACK
                        ? reach_buf
                        : (uint64_t *)calloc(nwords, sizeof *reach);
  unsigned *stack = old_nb <= AIR_UNREACH_STACK
                        ? stack_buf
                        : (unsigned *)malloc((size_t)old_nb * sizeof *stack);
  uint32_t *bmap = old_nb <= AIR_UNREACH_STACK
                       ? bmap_buf
                       : (uint32_t *)malloc((size_t)old_nb * sizeof *bmap);
  if (!reach || !stack || !bmap) {
    if (reach != reach_buf) free(reach);
    if (stack != stack_buf) free(stack);
    if (bmap != bmap_buf) free(bmap);
    return 0;
  }
  unsigned depth = 0;
#define AIR_UNREACH_MARK(i) do { unsigned _i = (i); \
    if (_i < old_nb && !(reach[_i >> 6] & (UINT64_C(1) << (_i & 63)))) { \
      reach[_i >> 6] |= UINT64_C(1) << (_i & 63); stack[depth++] = _i; } } while (0)
  AIR_UNREACH_MARK(0);
  for (unsigned i = 0; i < f->nv; i++) {
    if (f->v[i].op == AIR_LADDR) {
      AIR_UNREACH_MARK((unsigned)f->v[i].aux);
      merge_returns = 0;
    }
    if (f->v[i].op == AIR_WASM_TRY) merge_returns = 0;
  }
  while (depth) {
    unsigned k = stack[--depth];
    const AirBlock *b = &f->block[k];
    switch (b->exit) {
    case AIR_JMP: AIR_UNREACH_MARK(b->target); break;
    case AIR_JNZ: {
      unsigned ft = air_jnz_false(b, k);
      AIR_UNREACH_MARK(b->target);
      AIR_UNREACH_MARK(ft);
      if (merge_returns && !(b->flags & AIR_BLOCK_EXPLICIT_FALSE))
        fallthrough |= UINT64_C(1) << ft;
      break;
    }
    case AIR_NEXT:
      AIR_UNREACH_MARK(k + 1);
      if (merge_returns) fallthrough |= UINT64_C(1) << (k + 1);
      break;
    case AIR_RET:
      if (merge_returns) returns |= UINT64_C(1) << k;
      break;
    case AIR_SWITCH: {
      const AirSwitch *sw = &f->switches[b->target];
      AIR_UNREACH_MARK(sw->default_block);
      for (unsigned j = 0; j < sw->count; j++)
        AIR_UNREACH_MARK(f->switch_cases[sw->start + j].block);
      break;
    }
    default: break; /* TRAP */
    }
  }
#undef AIR_UNREACH_MARK
  /* The traversal stack is now free for the old-to-representative map. */
  uint64_t merged = 0;
  if (returns & (returns - 1)) {
    merged = air_shared_returns(f, alloc, returns, fallthrough, stack);
    reach[0] &= ~merged;
  }
  unsigned keep = 0;
  for (unsigned w0 = 0; w0 < nwords; w0++)
    keep += (unsigned)__builtin_popcountll(reach[w0]);
  if (keep == old_nb) {
    if (reach != reach_buf) free(reach);
    if (stack != stack_buf) free(stack);
    if (bmap != bmap_buf) free(bmap);
    return 0;
  }

  unsigned newnb = 0;
  int has_values = 0;
  for (unsigned k = 0; k < old_nb; k++) {
    bmap[k] = (reach[k >> 6] & (UINT64_C(1) << (k & 63))) ? newnb++ : AIR_BSTORE_NONE;
    if (bmap[k] != AIR_BSTORE_NONE && f->block[k].start != f->block[k].end) has_values = 1;
  }
  /* Even unused call descriptors must name valid values. If only empty
     blocks survive there is no value to stand in for a removed operand. */
  if (!has_values && f->ncalls) {
    if (reach != reach_buf) free(reach);
    if (stack != stack_buf) free(stack);
    if (bmap != bmap_buf) free(bmap);
    return 0;
  }
  uint64_t merged_mask = merged;
  while (merged_mask) {
    unsigned k = (unsigned)__builtin_ctzll(merged_mask);
    bmap[k] = bmap[stack[k]];
    merged_mask &= merged_mask - 1;
  }

  AirBlockStore bs;
  int committed = 0;
  if (air_bstore_from_fn(&bs, f)) {
    /* Mark merged duplicate return blocks dead so the canonical survivor owns
     * the emitted body in air_bstore_commit_ex(). */
    uint64_t mm = merged;
    while (mm) {
      unsigned k = (unsigned)__builtin_ctzll(mm);
      bs.blocks[k].dead = 1;
      mm &= mm - 1;
    }
    committed = air_bstore_commit_ex(&bs, f, bmap, newnb, NULL);
    air_bstore_free(&bs);
  }
  if (reach != reach_buf) free(reach);
  if (stack != stack_buf) free(stack);
  if (bmap != bmap_buf) free(bmap);
  if (!committed) return 0;

  if (merge_returns) {
    for (unsigned k = 0; k < f->nb; k++) {
      AirBlock *nbk = &f->block[k];
      if (nbk->exit == AIR_JNZ) {
        unsigned ft = air_jnz_false(nbk, k);
        if (nbk->target == ft) {
          if (ft == k + 1u) {
            nbk->exit = AIR_NEXT;
            nbk->target = 0;
          } else {
            nbk->exit = AIR_JMP;
            nbk->target = ft;
          }
          nbk->result = 0;
          air_block_clear_jnz_false(nbk);
        }
      }
    }
  }
  if (alloc && alloc->last) {
    memset(alloc->last, 0, (size_t)f->nv * sizeof *alloc->last);
    for (unsigned k = 0; k < f->nb; k++) air_liveness_block(f, alloc, &f->block[k]);
  }
  return old_nb - newnb;
}

/* Legacy callers retain the original 64-block policy. Only source-owned
 * early normalization after explicit UB-edge proofs may request 128. */
static inline unsigned air_remove_unreachable_blocks_policy(AirFunction *f, AirAllocation *alloc,
                                                             unsigned cap) {
  return air_compact_blocks(f,alloc,cap,0);
}
static inline unsigned air_remove_unreachable_blocks(AirFunction *f, AirAllocation *alloc) {
  return air_remove_unreachable_blocks_policy(f,alloc,64);
}

/* Shared conservative integer-effect whitelist for frame reload and CFG
 * proofs. It is independent of the retired expression placement pass. */
static inline int air_edge_pure(AirOp op) {
  switch (op) {
  case AIR_NOP: case AIR_ARG: case AIR_IMM: case AIR_VGET: case AIR_COPY:
  case AIR_ZERO: case AIR_NEG: case AIR_BNOT: case AIR_SEXT: case AIR_ZEXT:
  case AIR_ADD: case AIR_SUB: case AIR_MUL: case AIR_UMULHI:
  case AIR_AND: case AIR_OR: case AIR_XOR: case AIR_SHL: case AIR_SHR:
  case AIR_SAR: case AIR_ICMP: case AIR_SELECT: return 1;
  default: return 0; /* In particular: loads, div/rem, calls and FP. */
  }
}

#include "frame_reload.h"
#include "closed_elf_labels.h"
#include "local_combine.h"

/* Canonical integer logical negation. Generated combines can introduce ZERO
 * after the normal unary fold has already run for this row. Keep both paths
 * on the same inverse predicate, without starting another optimizer pass.
 * Do not invert FCMP: NaNs make ordered-predicate inversion different. */
static inline void air_canonical_zero_icmp(AirFunction *f, AirLocalUses *uses,
                                          AirValue *v) {
  const AirValue *cmp=&f->v[v->a];
  v->op=AIR_ICMP;
  v->aux=air_invert_icmp((AirCc)cmp->aux);
  v->a=cmp->a;
  v->b=cmp->b;
  air_local_new_use(uses,v->a);
  air_local_new_use(uses,v->b);
}

#ifndef AIR_ENABLE_LOCAL_COMBINE
#define AIR_ENABLE_LOCAL_COMBINE 1
#endif
#ifndef AIR_ENABLE_FRAME_RELOAD
#define AIR_ENABLE_FRAME_RELOAD 1
#endif

typedef struct {
  unsigned *source;
  uint64_t *exit_imm;
  size_t source_cap, exit_cap;
} AirOptimizerScratch;

static inline void air_optimizer_scratch_dispose(AirOptimizerScratch *s) {
  free(s->source);
  free(s->exit_imm);
  *s=(AirOptimizerScratch){0};
}

static int air_optimizer_reserve(AirOptimizerScratch *s, size_t words,
                                 size_t exits) {
  if (words>s->source_cap) {
    unsigned *p=(unsigned *)realloc(s->source,words*sizeof *p);
    if (!p) return 0;
    s->source=p; s->source_cap=words;
  }
  if (exits>s->exit_cap) {
    uint64_t *p=(uint64_t *)realloc(s->exit_imm,exits*sizeof *p);
    if (!p) return 0;
    s->exit_imm=p; s->exit_cap=exits;
  }
  return 1;
}

static inline int air_diamond_pure_op(AirOp op) {
  switch (op) {
  case AIR_NOP: case AIR_VGET: case AIR_IMM: case AIR_ARG: case AIR_COPY:
  case AIR_ADD: case AIR_SUB: case AIR_MUL: case AIR_AND: case AIR_OR:
  case AIR_XOR: case AIR_SHL: case AIR_SHR: case AIR_SAR: case AIR_NEG:
  case AIR_BNOT: case AIR_ZERO: case AIR_SEXT: case AIR_ZEXT:
  case AIR_ICMP: case AIR_SELECT:
  case AIR_FADD: case AIR_FSUB: case AIR_FMUL: case AIR_FNEG: case AIR_FABS:
  case AIR_FCMP:
    return 1;
  default:
    return 0;
  }
}

static inline int air_slot_diamond_shape(const AirFunction *f, unsigned k) {
  const AirBlock *b = &f->block[k];
  return f->nvars && b->exit == AIR_JNZ && air_jnz_false(b, k) < f->nb;
}

/* Recover an already evaluated SSA value, not a speculative slot read. A
 * VSET/VGET slot has no address in AIR. Only accept a nearby reaching
 * definition with an exact full-width integer type and an effect-free suffix.
 * Do not read through calls, frame memory, raw/pinned state, or other effects. */
static unsigned air_diamond_saved_value(const AirFunction *f, const AirBlock *head,
                                        const AirValue *read) {
  if (read->op != AIR_VGET || read->aux || read->imm >= f->nvars || f->vars[read->imm].type != read->type)
    return UINT32_MAX;
  for (unsigned j=head->end, n=0; j>head->start && n<16; n++) {
    const AirValue *v=&f->v[--j];
    switch (v->op) {
    case AIR_VSET:
      if (v->imm != read->imm) break;
      if (v->aux || v->type != read->type || v->a < head->start || v->a >= j ||
          f->v[v->a].type != read->type)
        return UINT32_MAX;
      /* Reuse a plain, nontrapping scalar definition in place. Never
       * introduce a use of an effectful, constrained or memory definition. */
      const AirValue *def = &f->v[v->a];
      if (def->aux) return UINT32_MAX;
      switch (def->op) {
      case AIR_ARG: case AIR_IMM: case AIR_COPY: case AIR_ADD: case AIR_SUB:
      case AIR_AND: case AIR_OR: case AIR_XOR:
        return v->a;
      default:
        return UINT32_MAX;
      }
    case AIR_NOP: case AIR_ARG: case AIR_IMM: case AIR_COPY: case AIR_ICMP:
    case AIR_ADD: case AIR_SUB: case AIR_AND: case AIR_OR: case AIR_XOR:
      break;
    default:
      return UINT32_MAX;
    }
  }
  return UINT32_MAX;
}

typedef struct { unsigned yes, no, fall; int fall_tramp; } AirDiamondArms;

/* Shared admission for the non-adjacent pure slot/return diamonds. Each
 * caller still checks its own arm exits, values and allocation constraints. */
static inline int air_find_pure_diamond_arms(const AirFunction *f,
                                            const unsigned *pred, unsigned k,
                                            AirDiamondArms *arms) {
  const AirBlock *head = &f->block[k];
  if (head->exit != AIR_JNZ ||
      air_pgo_branch_biased(f, k) ||
      air_is_float_type(f->v[head->result].type))
    return 0;
  unsigned yes_k = head->target;
  unsigned fall_k = air_jnz_false(head, k);
  if (fall_k >= f->nb) return 0;
  unsigned no_k = fall_k;
  int fall_tramp = 0;
  if (fall_k < f->nb && pred[fall_k] == 1 &&
      f->block[fall_k].start == f->block[fall_k].end &&
      f->block[fall_k].exit == AIR_JMP) {
    no_k = f->block[fall_k].target;
    fall_tramp = 1;
  }
  if (yes_k >= f->nb || no_k >= f->nb || yes_k == no_k ||
      yes_k == k || no_k == k || pred[yes_k] != 1 || pred[no_k] != 1)
    return 0;
  *arms = (AirDiamondArms){yes_k, no_k, fall_k, fall_tramp};
  return 1;
}

static inline int air_find_pure_diamond_arms_bs(const AirBlockStore *bs,
                                                const unsigned *pred, unsigned k,
                                                AirDiamondArms *arms) {
  const AirBlockSlot *head = &bs->blocks[k];
  unsigned fall_k = air_bstore_jnz_false(head, k);
  if (head->exit != AIR_JNZ || fall_k >= bs->nb || head->target >= bs->nb)
    return 0;
  if (air_is_float_type(bs->v[head->result].type))
    return 0;
  unsigned yes_k = head->target, no_k = fall_k;
  int fall_tramp = 0;
  if (pred[fall_k] == 1 && fall_k != k && fall_k != yes_k &&
      bs->blocks[fall_k].len == 0 &&
      bs->blocks[fall_k].exit == AIR_JMP) {
    no_k = bs->blocks[fall_k].target;
    fall_tramp = 1;
  }
  if (yes_k >= bs->nb || no_k >= bs->nb || yes_k == no_k ||
      yes_k == k || no_k == k || pred[yes_k] != 1 || pred[no_k] != 1)
    return 0;
  *arms = (AirDiamondArms){yes_k, no_k, fall_k, fall_tramp};
  return 1;
}

/* Convert a private, forward diamond with two simple assignments to one
 * virtual slot. Reuse its four instruction positions; do not grow the IR
 * or renumber blocks. Exact incoming edge counts exclude alternate entry. */
/* Decompose an intra-block address into (base_key, idx_key, scale, byte_off)
 * so diamond if-conversion can prove a speculative load lies strictly inside
 * an already-loaded [min_off, max_end) span of the same object (fault-free). */
static int air_diamond_key(const AirFunction *f, const AirBlock *b, unsigned id,
                           unsigned *key_out) {
  for (unsigned d = 0; d < 4 && id >= b->start && id < b->end; d++) {
    const AirValue *v = &f->v[id];
    if (v->op == AIR_COPY || v->op == AIR_ZEXT || v->op == AIR_SEXT) {
      id = v->a;
      continue;
    }
    if (v->op == AIR_VGET && v->imm < 0x10000000u) {
      *key_out = 0x80000000u | (unsigned)v->imm;
      return 1;
    }
    if (v->op == AIR_ARG && v->imm < 0x10000000u) {
      *key_out = 0x40000000u | (unsigned)v->imm;
      return 1;
    }
    return 0;
  }
  return 0;
}

static int air_diamond_addr(const AirFunction *f, const AirBlock *b, unsigned id,
                            unsigned depth, unsigned *base_k, unsigned *idx_k,
                            uint64_t *scale, int64_t *off) {
  if (depth > 5 || id < b->start || id >= b->end) return 0;
  const AirValue *v = &f->v[id];
  if (v->op == AIR_COPY)
    return air_diamond_addr(f, b, v->a, depth + 1, base_k, idx_k, scale, off);
  if (v->op == AIR_FRAME_ADDR) {
    *base_k = 0x20000000u; *idx_k = UINT_MAX; *scale = 0; *off = (int64_t)v->imm;
    return 1;
  }
  if (v->op == AIR_ADD || v->op == AIR_SUB) {
    unsigned a = v->a, rb = v->b;
    if (rb >= b->start && rb < b->end && f->v[rb].op == AIR_IMM) {
      if (!air_diamond_addr(f, b, a, depth + 1, base_k, idx_k, scale, off)) return 0;
      *off += (v->op == AIR_ADD) ? (int64_t)f->v[rb].imm : -(int64_t)f->v[rb].imm;
      return 1;
    }
    if (v->op == AIR_ADD && a >= b->start && a < b->end && f->v[a].op == AIR_IMM) {
      if (!air_diamond_addr(f, b, rb, depth + 1, base_k, idx_k, scale, off)) return 0;
      *off += (int64_t)f->v[a].imm;
      return 1;
    }
    if (v->op == AIR_ADD) {
      for (int sw = 0; sw < 2; sw++) {
        unsigned bid = sw ? rb : a, sid = sw ? a : rb;
        if (sid < b->start || sid >= b->end) continue;
        const AirValue *sh = &f->v[sid];
        uint64_t sc = 0;
        unsigned inner = sid;
        if (sh->op == AIR_SHL && sh->b >= b->start && sh->b < b->end &&
            f->v[sh->b].op == AIR_IMM && f->v[sh->b].imm <= 6u) {
          sc = UINT64_C(1) << f->v[sh->b].imm; inner = sh->a;
        } else if (sh->op == AIR_MUL && sh->b >= b->start && sh->b < b->end &&
                   f->v[sh->b].op == AIR_IMM && f->v[sh->b].imm && f->v[sh->b].imm <= 64u) {
          sc = f->v[sh->b].imm; inner = sh->a;
        } else {
          sc = 1;
        }
        unsigned ik = 0;
        if (!air_diamond_key(f, b, inner, &ik)) continue;
        if (!air_diamond_addr(f, b, bid, depth + 1, base_k, idx_k, scale, off)) continue;
        if (*idx_k != UINT_MAX) continue;
        *idx_k = ik; *scale = sc;
        return 1;
      }
    }
  }
  unsigned bk = 0;
  if (air_diamond_key(f, b, id, &bk)) {
    *base_k = bk; *idx_k = UINT_MAX; *scale = 0; *off = 0;
    return 1;
  }
  return 0;
}

static int air_diamond_load_safe(const AirFunction *f, const unsigned *pred,
                                 unsigned head_k, const AirBlock *arm_b, unsigned ld_id) {
  const AirValue *ld = &f->v[ld_id];
  if (ld->op != AIR_LOAD || (ld->type != AIR_U64 && ld->type != AIR_I64)) return 0;
  if (ld->aux & (32 | 64)) return 0; /* no float or volatile */
  unsigned lw = (unsigned)ld->aux & 15u;
  if (lw != 1 && lw != 2 && lw != 4 && lw != 8) return 0;
  unsigned bk = 0, ik = UINT_MAX;
  uint64_t sc = 0;
  int64_t loff = 0;
  if (!air_diamond_addr(f, arm_b, ld->a, 0, &bk, &ik, &sc, &loff)) return 0;
  unsigned bslot = (bk & 0x80000000u) ? (bk & 0x0fffffffu) : UINT_MAX;
  unsigned islot = (ik != UINT_MAX && (ik & 0x80000000u)) ? (ik & 0x0fffffffu) : UINT_MAX;

  int have = 0;
  int64_t min_off = 0, max_end = 0;
  unsigned cur = head_k;
  for (unsigned hop = 0; hop < 6 && cur < f->nb; hop++) {
    const AirBlock *cb = &f->block[cur];
    int killed = 0;
    for (unsigned j = cb->end; j-- > cb->start;) {
      const AirValue *u = &f->v[j];
      if (u->op == AIR_CALL || u->op == AIR_RAW_ASM) { killed = 1; break; }
      if (u->op == AIR_VSET && ((unsigned)u->imm == bslot || (unsigned)u->imm == islot)) {
        killed = 1;
        break;
      }
      if (u->op == AIR_LOAD && !(u->aux & 64)) {
        unsigned uw = (unsigned)u->aux & 15u;
        if (uw == 1 || uw == 2 || uw == 4 || uw == 8) {
          unsigned ubk = 0, uik = UINT_MAX;
          uint64_t usc = 0;
          int64_t uoff = 0;
          if (air_diamond_addr(f, cb, u->a, 0, &ubk, &uik, &usc, &uoff) &&
              ubk == bk && uik == ik && usc == sc) {
            if (!have) { min_off = uoff; max_end = uoff + (int64_t)uw; have = 1; }
            else {
              if (uoff < min_off) min_off = uoff;
              if (uoff + (int64_t)uw > max_end) max_end = uoff + (int64_t)uw;
            }
          }
        }
      }
    }
    if (have && min_off <= loff && loff + (int64_t)lw <= max_end && max_end - min_off <= 128)
      return 1;
    if (killed || !cur || pred[cur] != 1) break;
    /* Find the unique predecessor of cur. */
    unsigned pblk = UINT_MAX;
    for (unsigned p = 0; p < f->nb; p++) {
      const AirBlock *pb = &f->block[p];
      if ((pb->exit == AIR_JMP && pb->target == cur) ||
          (pb->exit == AIR_NEXT && p + 1u == cur) ||
          (pb->exit == AIR_JNZ && (pb->target == cur || air_jnz_false(pb, p) == cur))) {
        pblk = p;
        break;
      }
    }
    if (pblk == UINT_MAX || pblk == cur) break;
    cur = pblk;
  }
  return 0;
}

static void air_convert_slot_diamonds(AirFunction *f, AirAllocation *a,
                                         unsigned *pred, unsigned *exit_var) {
  if (f->nasms) return;
  for (unsigned i = 0; i < f->nv; i++)
    if (f->v[i].op == AIR_LADDR) return;
  memset(pred, 0, f->nb * sizeof *pred);
  for (unsigned k = 0; k < f->nb; k++) {
    const AirBlock *b = &f->block[k];
    if (b->exit == AIR_JMPI) return;
    if (b->exit == AIR_SWITCH) air_switch_count_preds(f, b, pred);
    if (b->exit == AIR_JMP || b->exit == AIR_JNZ) pred[b->target]++;
    if (b->exit == AIR_NEXT) pred[k + 1]++;
    else if (b->exit == AIR_JNZ) pred[air_jnz_false(b, k)]++;
  }
  for (unsigned k = 0; k + 3 < f->nb; k++) {
    if (f->block[k].exit != AIR_JNZ || f->block[k].target != k + 2 ||
        air_jnz_false(&f->block[k], k) != k + 1 ||
        pred[k + 1] != 1 || pred[k + 2] != 1)
      continue;
    AirBlock *head = &f->block[k], *no = &f->block[k + 1], *yes = &f->block[k + 2];
    if (no->exit != AIR_JMP || no->target != k + 3 ||
        (yes->exit != AIR_NEXT && !(yes->exit == AIR_JMP && yes->target == k + 3)) ||
        f->block[k + 3].exit == AIR_JNZ || air_is_float_type(f->v[head->result].type))
      continue; /* Leave constant-arm jump threading opportunities alone. */
    if (no->end != yes->start) continue;
    unsigned n1 = no->end - no->start, n2 = yes->end - yes->start;
    if (n1 < 2 || n1 > 12 || n2 < 2 || n2 > 12) continue;
    const AirValue *vset_no = &f->v[no->end - 1];
    const AirValue *vset_yes = &f->v[yes->end - 1];
    if (vset_no->op != AIR_VSET || vset_yes->op != AIR_VSET ||
        vset_no->imm != vset_yes->imm || vset_no->aux || vset_yes->aux)
      continue;
    AirType stype = f->vars[vset_no->imm].type;
    if (air_is_float_type(stype) ||
        f->v[vset_no->a].type != stype || f->v[vset_yes->a].type != stype)
      continue;
    if (n1 == 2 && n2 == 2) {
      unsigned p = no->start;
      AirValue *v = f->v + p;
      if (v[1].a != p || v[3].a != p + 2 || v[0].type != v[2].type)
        continue;
      if (v[0].op != AIR_IMM || v[2].op != AIR_IMM) {
        /* Unlike literal selection, never lengthen live ranges for profiled
         * branches or constrained functions. No arm instructions are hoisted. */
        if (f->npins || f->block_counts || f->branch_prob ||
            (v[0].type != AIR_I64 && v[0].type != AIR_U64) ||
            v[1].type != v[0].type || v[3].type != v[0].type)
          continue;
        unsigned lhs = v[0].op == AIR_IMM && !v[0].aux ? p :
                       air_diamond_saved_value(f, head, &v[0]);
        unsigned rhs = v[2].op == AIR_IMM && !v[2].aux ? p+1 :
                       air_diamond_saved_value(f, head, &v[2]);
        if (lhs == UINT32_MAX || rhs == UINT32_MAX) continue;
        if (lhs != p) v[0].op = AIR_NOP;
        if (rhs == p+1) v[1] = v[2]; else v[1].op = AIR_NOP;
        v[2] = (AirValue){.op=AIR_SELECT, .type=v[3].type, .a=head->result,
                          .b=rhs, .c=lhs, .line=air_block_line(f, k)};
        v[3].a = p+2;
      } else if (v[0].imm == v[2].imm) {
        v[1].op = v[2].op = AIR_NOP;
        v[3].a = p;
      } else {
        v[1] = v[2];
        v[2] = (AirValue){.op = AIR_SELECT, .type = v[0].type, .a = head->result,
                          .b = p + 1, .c = p, .line = air_block_line(f, k)};
        v[3].a = p + 2;
      }
    } else {
      /* General pure multi-op 2-arm diamond -> branchless AIR_SELECT in place.
       * Why: unpredictable data-dependent branches (e.g. if (x & 1) s += ...;
       * else s ^= ...;) pay ~15 cycles/mispredict on OoO CPUs; evaluating two
       * short pure ALU arms and selecting via cmov/csel/select eliminates
       * branch mispredictions across every AIR target with zero IR growth. */
      if (f->npins || air_pgo_branch_biased(f, k) ||
          !(f->x64_opt_flags & AIR_X64_OPT_CFG_THREAD) ||
          (stype != AIR_I64 && stype != AIR_U64))
        continue;
      int pure = 1;
      for (unsigned j = no->start; j + 1 < no->end && pure; j++)
        if (!air_diamond_pure_op(f->v[j].op)) pure = 0;
      for (unsigned j = yes->start; j + 1 < yes->end && pure; j++)
        if (!air_diamond_pure_op(f->v[j].op)) pure = 0;
      if (!pure) continue;
      unsigned val_no = vset_no->a;
      unsigned val_yes = vset_yes->a;
      uint64_t slot = vset_no->imm;
      /* Shift yes[0..n2-2] down by 1 into the freed vset_no slot so
       * yes->end - 2 holds AIR_SELECT and yes->end - 1 holds AIR_VSET. */
      unsigned y_lo = yes->start, y_hi = yes->end - 1;
      for (unsigned j = y_lo; j < y_hi; j++) {
        AirValue mv = f->v[j];
        int ar = air_mode_arity(mv.op, mv.aux);
        if (ar >= 1 && mv.a >= y_lo) mv.a--;
        if (ar >= 2 && mv.b >= y_lo) mv.b--;
        if (ar == 3 && mv.c >= y_lo) mv.c--;
        f->v[j - 1] = mv;
      }
      if (val_yes >= y_lo) val_yes--;
      unsigned sel_id = y_hi - 1;
      f->v[sel_id] = (AirValue){.op = AIR_SELECT, .type = stype,
                                .a = head->result, .b = val_yes, .c = val_no,
                                .line = air_block_line(f, k)};
      f->v[y_hi] = (AirValue){.op = AIR_VSET, .type = stype,
                              .a = sel_id, .imm = slot, .line = air_block_line(f, k)};
    }
    head->end = no->start = no->end = yes->start = yes->end;
    head->exit = no->exit = yes->exit = AIR_NEXT;
    head->result = head->target = no->target = yes->target = 0;
    air_block_clear_jnz_false(head);
    air_block_clear_jnz_false(no);
    air_block_clear_jnz_false(yes);
    for (unsigned j = k; j < k + 3; j++) exit_var[j] = UINT32_MAX;
    air_liveness_block(f, a, head);
    /* The only changed predecessor counts are these consumed arms and
     * their join (two edges become one). The join can't be another arm:
     * it has an incoming edge from inside the region we just consumed. */
    pred[k + 3]--;
    k += 2;
  }

  /* General non-adjacent pure 2-arm diamond if-conversion (e.g. C/HolyC
   * if/else inside loops where the arms sit after the loop header/latch).
   * Edits blocks in-place via AirBlockStore (stable IDs, zero O(nv) copies
   * per diamond) and commits once in O(nv). */
  if (f->npins || f->nasms || !f->nv ||
      !(f->x64_opt_flags & AIR_X64_OPT_CFG_THREAD)) return;
  uint8_t touched_buf[128];
  uint8_t *touched = f->nb <= 128u ? (memset(touched_buf, 0, f->nb), touched_buf)
                                   : (uint8_t *)calloc(f->nb, 1);
  if (!touched) return;
  AirBlockStore bs;
  int bs_init = 0;
  int any_converted = 0;
  for (unsigned k = 0; k < f->nb; k++) {
    if (touched[k]) continue;
    AirBlock *head = &f->block[k];
    AirDiamondArms arms;
    if (!air_find_pure_diamond_arms(f, pred, k, &arms)) continue;
    unsigned yes_k = arms.yes, no_k = arms.no, fall_k = arms.fall;
    int fall_tramp = arms.fall_tramp;
    if (touched[yes_k] || touched[no_k] || (fall_tramp && touched[fall_k])) continue;
    AirBlock *yes = &f->block[yes_k], *no = &f->block[no_k];
    unsigned n1 = no->end - no->start, n2 = yes->end - yes->start;
    if (n1 < 2 || n1 > 12 || n2 < 2 || n2 > 12) continue;
    unsigned join_no = no->exit == AIR_JMP ? no->target
                     : no->exit == AIR_NEXT ? no_k + 1 : UINT32_MAX;
    unsigned join_yes = yes->exit == AIR_JMP ? yes->target
                      : yes->exit == AIR_NEXT ? yes_k + 1 : UINT32_MAX;
    if (join_no == UINT32_MAX || join_no != join_yes || join_no >= f->nb ||
        join_no == k || join_no == yes_k || join_no == no_k)
      continue;
    const AirValue *vset_no = &f->v[no->end - 1];
    const AirValue *vset_yes = &f->v[yes->end - 1];
    if (vset_no->op != AIR_VSET || vset_yes->op != AIR_VSET ||
        vset_no->imm != vset_yes->imm || vset_no->aux || vset_yes->aux)
      continue;
    AirType stype = f->vars[vset_no->imm].type;
    if ((stype != AIR_I64 && stype != AIR_U64) ||
        f->v[vset_no->a].type != stype || f->v[vset_yes->a].type != stype)
      continue;
    int pure = 1;
    unsigned loads = 0;
    for (unsigned j = no->start; j + 1 < no->end && pure; j++) {
      if (air_diamond_pure_op(f->v[j].op)) continue;
      if (loads < 2 && air_diamond_load_safe(f, pred, k, no, j)) { loads++; continue; }
      pure = 0;
    }
    for (unsigned j = yes->start; j + 1 < yes->end && pure; j++) {
      if (air_diamond_pure_op(f->v[j].op)) continue;
      if (loads < 2 && air_diamond_load_safe(f, pred, k, yes, j)) { loads++; continue; }
      pure = 0;
    }
    if (!pure) continue;

    if (!bs_init) {
      if (!air_bstore_from_fn(&bs, f)) break;
      bs_init = 1;
    }
    uint64_t slot = vset_no->imm;
    uint32_t cond_id = bs.blocks[k].result;
    uint32_t val_no_id = vset_no->a, val_yes_id = vset_yes->a;
    int line = air_block_line(f, k);
    /* Move arm ops (excluding their trailing VSETs) directly onto head in O(n1+n2). */
    int ok = 1;
    for (unsigned j = 0; j + 1 < n1 && ok; j++)
      ok = air_bstore_append_id(&bs, k, no->start + j);
    for (unsigned j = 0; j + 1 < n2 && ok; j++)
      ok = air_bstore_append_id(&bs, k, yes->start + j);
    uint32_t sel_id = ok ? air_bstore_append(&bs, k, (AirValue){
        .op = AIR_SELECT, .type = stype,
        .a = cond_id, .b = val_yes_id, .c = val_no_id, .line = line}) : AIR_BSTORE_NONE;
    uint32_t vset_id = sel_id != AIR_BSTORE_NONE ? air_bstore_append(&bs, k, (AirValue){
        .op = AIR_VSET, .type = stype, .a = sel_id, .imm = slot, .line = line}) : AIR_BSTORE_NONE;
    if (vset_id == AIR_BSTORE_NONE) break;
    bs.blocks[k].exit = AIR_JMP;
    bs.blocks[k].target = join_no;
    bs.blocks[k].result = 0;
    air_bstore_clear_jnz_false(&bs.blocks[k]);
    air_bstore_clear_block(&bs, no_k, AIR_TRAP);
    air_bstore_clear_block(&bs, yes_k, AIR_TRAP);
    if (fall_tramp) {
      air_bstore_clear_block(&bs, fall_k, AIR_TRAP);
      pred[fall_k] = 0;
      touched[fall_k] = 1;
    }
    touched[k] = touched[no_k] = touched[yes_k] = 1;
    exit_var[k] = exit_var[no_k] = exit_var[yes_k] = UINT32_MAX;
    pred[no_k] = 0; pred[yes_k] = 0;
    pred[join_no]--;
    any_converted = 1;
  }
  if (bs_init) {
    if (any_converted && air_bstore_commit_to_fn(&bs, f)) {
      for (unsigned b = 0; b < f->nb; b++)
        air_liveness_block(f, a, &f->block[b]);
    }
    air_bstore_free(&bs);
  }
  if (touched != touched_buf) free(touched);
}

/* Relocate references in one moved block range, including the out-of-line
 * call operands. Only references into [old_lo, old_hi) move; short-call
 * symbols and operands outside the range retain their representation. */
static inline AirValue air_relocate_block_value(AirFunction *f, AirValue mv,
                                                  unsigned old_lo, unsigned old_hi,
                                                  unsigned new_lo) {
  if (mv.op == AIR_CALL && f->calls && mv.aux >= 0 && (unsigned)mv.aux < f->ncalls) {
    AirCall *c = &f->calls[(unsigned)mv.aux];
    if (!c->is_short && mv.a >= old_lo && mv.a < old_hi)
      mv.a = new_lo + (mv.a - old_lo);
    if (c->has_vargc_val && c->vargc_val >= old_lo && c->vargc_val < old_hi)
      c->vargc_val = new_lo + (c->vargc_val - old_lo);
    for (unsigned ci = 0; ci < c->nargs; ci++) {
      unsigned *av = &f->call_args[c->arg_start + ci].val;
      if (*av >= old_lo && *av < old_hi) *av = new_lo + (*av - old_lo);
    }
  } else {
    int ar = air_mode_arity(mv.op, mv.aux);
    if (ar >= 1 && mv.a >= old_lo && mv.a < old_hi) mv.a = new_lo + (mv.a - old_lo);
    if (ar >= 2 && mv.b >= old_lo && mv.b < old_hi) mv.b = new_lo + (mv.b - old_lo);
    if (ar == 3 && mv.c >= old_lo && mv.c < old_hi) mv.c = new_lo + (mv.c - old_lo);
  }
  return mv;
}

/* Merge unconditional single-predecessor block edges (A -> B with pred[B] == 1)
 * into a single basic block via AirBlockStore: splices across all 4 rounds run
 * in O(merged_ops) with ZERO per-round f->v[] copies or manual call_args[]
 * relocation, followed by one O(nv) commit + liveness remap. */
static void air_merge_single_pred_blocks_policy(AirFunction *f, AirAllocation *a,
                                                unsigned *pred, int enabled) {
  if (!f || f->nb < 2 || f->nasms || !f->nv ||
      !enabled ||
      f->block_counts || f->branch_prob || f->cir_hazard_certs ||
      f->x64_gnu_setjmp || f->has_setjmp || f->x64_debug || f->x64_cfi)
    return;
  if (f->x64_opt_flags & AIR_X64_OPT_NO_CFG_CLEANUP) return;
  for (unsigned i = 0; i < f->nv; i++)
    if (f->v[i].op == AIR_LADDR || f->v[i].op == AIR_WASM_TRY) return;
  for (unsigned k = 0; k < f->nb; k++)
    if (f->block[k].exit == AIR_JMPI) return;

  unsigned merge_buf[64];
  uint8_t absorbed_buf[64], ever_merged_buf[64];
  unsigned *merge_dst = f->nb <= 64 ? merge_buf
                                    : (unsigned *)malloc((size_t)f->nb * sizeof *merge_dst);
  uint8_t *absorbed = f->nb <= 64 ? absorbed_buf
                                  : (uint8_t *)malloc((size_t)f->nb * sizeof *absorbed);
  uint8_t *ever_merged = f->nb <= 64 ? (memset(ever_merged_buf, 0, f->nb), ever_merged_buf)
                                     : (uint8_t *)calloc(f->nb, 1);
  if (!merge_dst || !absorbed || !ever_merged) goto cleanup;

  AirBlockStore bs;
  int bs_init = 0;
  unsigned total_merges = 0;

  for (unsigned round = 0; round < 4u; round++) {
    memset(pred, 0, f->nb * sizeof *pred);
    pred[0] = 1; /* Keep entry block 0 as a distinct root. */
    for (unsigned k = 0; k < f->nb; k++) {
      AirExit ex = bs_init ? bs.blocks[k].exit : f->block[k].exit;
      unsigned tgt = bs_init ? bs.blocks[k].target : f->block[k].target;
      if (ex == AIR_SWITCH) {
        const AirSwitch *sw = &f->switches[tgt];
        if (sw->default_block < f->nb) pred[sw->default_block]++;
        for (unsigned j = 0; j < sw->count; j++) {
          unsigned tb = f->switch_cases[sw->start + j].block;
          if (tb < f->nb) pred[tb]++;
        }
      }
      if ((ex == AIR_JMP || ex == AIR_JNZ) && tgt < f->nb)
        pred[tgt]++;
      if (ex == AIR_NEXT && k + 1 < f->nb)
        pred[k + 1]++;
      else if (ex == AIR_JNZ) {
        unsigned ft = bs_init ? air_bstore_jnz_false(&bs.blocks[k], k)
                              : air_jnz_false(&f->block[k], k);
        if (ft < f->nb) pred[ft]++;
      }
    }
    for (unsigned k = 0; k < f->nb; k++) { merge_dst[k] = UINT32_MAX; absorbed[k] = 0; }
    unsigned nmerges = 0;
    for (unsigned k = 0; k < f->nb; k++) {
      if (absorbed[k]) continue;
      AirExit bk_ex = bs_init ? bs.blocks[k].exit : f->block[k].exit;
      unsigned bk_tgt = bs_init ? bs.blocks[k].target : f->block[k].target;
      unsigned bk_len = bs_init ? bs.blocks[k].len : (f->block[k].end - f->block[k].start);
      unsigned t = bk_ex == AIR_JMP ? bk_tgt
                 : bk_ex == AIR_NEXT ? k + 1 : UINT32_MAX;
      if (t >= f->nb || t == k || pred[t] != 1 || absorbed[t] ||
          merge_dst[t] != UINT32_MAX) continue;
      AirExit bt_ex = bs_init ? bs.blocks[t].exit : f->block[t].exit;
      unsigned bt_len = bs_init ? bs.blocks[t].len : (f->block[t].end - f->block[t].start);
      if (bt_ex == AIR_JNZ || (bt_ex == AIR_TRAP && !bt_len)) continue;
      if (bk_len + bt_len > 256u) continue;
      merge_dst[k] = t;
      absorbed[t] = 1;
      nmerges++;
    }
    if (!nmerges) break;
    if (!bs_init) {
      if (!air_bstore_from_fn(&bs, f)) break;
      bs_init = 1;
    }
    for (unsigned b = 0; b < f->nb; b++) {
      unsigned dk = merge_dst[b];
      if (dk == UINT32_MAX) continue;
      AirExit dst_exit = bs.blocks[dk].exit;
      uint32_t dst_target = bs.blocks[dk].target;
      uint32_t dst_res = bs.blocks[dk].result;
      if (dst_exit == AIR_NEXT && dk + 1u < f->nb) {
        dst_exit = AIR_JMP;
        dst_target = dk + 1u;
      }
      if (!air_bstore_splice_block(&bs, b, dk)) goto commit;
      bs.blocks[b].exit = dst_exit;
      bs.blocks[b].target = dst_target;
      bs.blocks[b].result = air_exit_has_value(dst_exit) ? dst_res : 0;
      air_bstore_clear_jnz_false(&bs.blocks[b]);
      air_bstore_clear_block(&bs, dk, AIR_TRAP);
      ever_merged[b] = 1;
      ever_merged[dk] = 2; /* emptied */
      total_merges++;
    }
  }

commit:
  if (bs_init && total_merges) {
    unsigned old_nv = f->nv;
    uint32_t vmap_buf[256];
    unsigned last_buf[256];
    uint16_t uses_buf[256];
    uint32_t *vmap = bs.nv <= 256u ? vmap_buf
                                   : (uint32_t *)malloc((size_t)bs.nv * sizeof *vmap);
    unsigned *out_last = old_nv <= 256u ? last_buf
                                        : (unsigned *)malloc((size_t)old_nv * sizeof *out_last);
    uint16_t *out_uses = !a->uses ? NULL
                       : old_nv <= 256u ? uses_buf
                                        : (uint16_t *)malloc((size_t)old_nv * sizeof *out_uses);
    if (vmap && out_last && (!a->uses || out_uses) &&
        air_bstore_commit_ex(&bs, f, NULL, 0, vmap)) {
      /* Preserve liveness on untouched blocks via O(nv) remap, then refresh
       * only merged blocks (and clear flags on emptied blocks). */
      memset(out_last, 0, (size_t)f->nv * sizeof *out_last);
      if (out_uses) memset(out_uses, 0, (size_t)f->nv * sizeof *out_uses);
      for (unsigned i = 0; i < old_nv; i++) {
        uint32_t ni = vmap[i];
        if (ni == AIR_BSTORE_NONE || ni >= f->nv) continue;
        unsigned lv = a->last[i];
        if (lv) {
          /* lv is 1-based; map by block-local offset delta (ni - i). */
          out_last[ni] = (unsigned)((int64_t)lv + (int64_t)ni - (int64_t)i);
        }
        if (out_uses) out_uses[ni] = a->uses[i];
      }
      memcpy(a->last, out_last, (size_t)f->nv * sizeof *a->last);
      if (out_uses) memcpy(a->uses, out_uses, (size_t)f->nv * sizeof *a->uses);
      for (unsigned b = 0; b < f->nb; b++) {
        if (ever_merged[b] == 1)
          air_liveness_block(f, a, &f->block[b]);
        else if (ever_merged[b] == 2 && a->block_flags && b < a->bcap)
          a->block_flags[b] = AIR_BLK_VALID;
      }
    }
    if (vmap && vmap != vmap_buf) free(vmap);
    if (out_last && out_last != last_buf) free(out_last);
    if (out_uses && out_uses != uses_buf) free(out_uses);
  }
  if (bs_init) air_bstore_free(&bs);

cleanup:
  if (merge_dst && merge_dst != merge_buf) free(merge_dst);
  if (absorbed && absorbed != absorbed_buf) free(absorbed);
  if (ever_merged && ever_merged != ever_merged_buf) free(ever_merged);
}

static inline int air_reserve_values(const AirFunction *f, AirAllocation *alloc);

/* Load reuse needs a stronger proof than "no known scalar store". Only
 * admit operations whose memory behaviour is understood here; vector memory
 * arithmetic, atomics, semantic ops on address-carried homes and new opcodes
 * are opaque. VSET updates a private virtual slot, not addressable memory. */
static inline int air_ret_load_transparent(const AirValue *v) {
  if (v->op == AIR_LOAD)
    return !air_mem_is_volatile(v) && !air_mem_has_unknown_mode(v);
  return v->op == AIR_VSET || air_diamond_pure_op(v->op);
}

static inline int air_ret_scalar_arg(const AirFunction *f, const AirValue *v) {
  return v->op == AIR_ARG && air_int_width(v->type) == 64 && !v->aux &&
         v->imm < f->argc && (!f->param_f64 || !f->param_f64[v->imm]) &&
         (!f->param_stack || !f->param_stack[v->imm].size);
}

static inline int air_ret_plain_disp(const AirValue *v) {
  return v->op == AIR_IMM && air_int_width(v->type) == 64 && !v->aux &&
         v->symbol_kind == AIR_SYMBOL_NONE;
}

static inline int air_ret_load_key(const AirFunction *f, unsigned ld_id,
                                   const int *arg_of_var, unsigned n_arg_vars,
                                   unsigned *arg_out, int64_t *disp_out) {
  const AirValue *v = &f->v[ld_id];
  if (v->op != AIR_LOAD || air_mem_is_volatile(v) || air_mem_has_unknown_mode(v))
    return 0;
  unsigned addr = v->a;
  int64_t disp = 0;
  const AirValue *address = &f->v[addr];
  if (air_int_width(address->type) != 64) return 0;
  if (address->op == AIR_ADD) {
    if (address->aux && address->aux != AIR_ADD_FIELD_HINT) return 0;
    if (air_ret_plain_disp(&f->v[address->b])) {
      disp = (int64_t)f->v[address->b].imm;
      addr = address->a;
    } else if (air_ret_plain_disp(&f->v[address->a])) {
      disp = (int64_t)f->v[address->a].imm;
      addr = address->b;
    }
  }
  const AirValue *base = &f->v[addr];
  if (air_ret_scalar_arg(f, base)) {
    *arg_out = (unsigned)base->imm;
    *disp_out = disp;
    return 1;
  }
  if (base->op == AIR_VGET && !base->aux && air_int_width(base->type) == 64 &&
      base->imm < n_arg_vars && base->type == f->vars[base->imm].type &&
      arg_of_var[base->imm] >= 0) {
    *arg_out = (unsigned)arg_of_var[base->imm];
    *disp_out = disp;
    return 1;
  }
  return 0;
}

/* Pure 2-arm AIR_RET if-conversion (e.g. min/max/clamp/3-way comparators:
 * `if (a < b) return -1; if (a > b) return 1; return 0;`, including struct
 * field comparators whose second branch reloads an already-loaded field in a
 * store-free, call-free leaf). Uses AirBlockStore so chained comparators fold
 * across up to 4 bottom-up passes with ZERO per-fold f->v[] rebuilds, lifting
 * the old 64-block / 256-value / call-free function cliffs. */
static unsigned air_convert_ret_diamonds(AirFunction *f, AirAllocation *a) {
  if (!f->vcap || f->nb < 3 || f->nb > 512 || f->nv > 4096 ||
      f->npins || f->nasms || f->ret_f64 ||
      f->has_setjmp || f->x64_gnu_setjmp ||
      !(f->x64_opt_flags & AIR_X64_OPT_CFG_THREAD))
    return 0;
  int no_writes = f->ncalls == 0;
  int arg_of_var[64];
  unsigned n_arg_vars = f->nvars < 64u ? f->nvars : 64u;
  for (unsigned v = 0; v < n_arg_vars; v++) arg_of_var[v] = -1;
  for (unsigned i = 0; i < f->nv; i++) {
    AirOp op = f->v[i].op;
    if (op == AIR_LADDR) return 0;
    const AirValue *v = &f->v[i];
    if (!air_ret_load_transparent(v)) no_writes = 0;
    if (op == AIR_VSET && v->imm < n_arg_vars) {
      unsigned slot = (unsigned)v->imm;
      const AirValue *arg = &f->v[v->a];
      if (i < f->block[0].end && !v->aux && arg_of_var[slot] == -1 &&
          air_ret_scalar_arg(f, arg) && v->type == arg->type &&
          v->type == f->vars[slot].type)
        arg_of_var[slot] = (int)arg->imm;
      else
        arg_of_var[slot] = -2;
    } else if (op == AIR_VGET && v->imm < n_arg_vars &&
               i < f->block[0].end && arg_of_var[v->imm] == -1) {
      /* Do not equate an entry read before initialization with the argument. */
      arg_of_var[v->imm] = -2;
    }
  }
  unsigned pred_buf[64];
  unsigned *pred = f->nb <= 64u ? (memset(pred_buf, 0, f->nb * sizeof *pred_buf), pred_buf)
                                : (unsigned *)calloc(f->nb, sizeof *pred);
  if (!pred) return 0;
  pred[0] = 1; /* Entry has an implicit predecessor. */
  for (unsigned k = 0; k < f->nb; k++) {
    const AirBlock *b = &f->block[k];
    if (b->exit == AIR_JMPI || b->exit == AIR_SWITCH) {
      if (pred != pred_buf) free(pred);
      return 0;
    }
    if (b->exit == AIR_JMP || b->exit == AIR_JNZ) pred[b->target]++;
    if (b->exit == AIR_NEXT) pred[k + 1]++;
    else if (b->exit == AIR_JNZ) pred[air_jnz_false(b, k)]++;
  }

  AirBlockStore bs;
  int bs_init = 0;
  unsigned folded = 0;
  for (unsigned pass = 0; pass < 4; pass++) {
    int did = 0;
    for (unsigned k = f->nb; k-- > 0;) {
      AirExit h_ex = bs_init ? bs.blocks[k].exit : f->block[k].exit;
      unsigned h_res = bs_init ? bs.blocks[k].result : f->block[k].result;
      const AirValue *hv = bs_init ? bs.v : f->v;
      unsigned h_nv = bs_init ? bs.nv : f->nv;
      /* Leave multi-predecessor join blocks testing a slot against an
       * immediate for air_rewrite_repeated_test_join / loop_test, which can
       * eliminate the comparison completely instead of lowering it to CMOV. */
      if (pred[k] > 1 && h_ex == AIR_JNZ && h_res < h_nv) {
        const AirValue *cv = &hv[h_res];
        if (cv->op == AIR_VGET ||
            (cv->op == AIR_ZERO && cv->a < h_nv && hv[cv->a].op == AIR_VGET) ||
            (cv->op == AIR_ICMP && cv->a < h_nv && cv->b < h_nv &&
             ((hv[cv->a].op == AIR_VGET && hv[cv->b].op == AIR_IMM) ||
              (hv[cv->b].op == AIR_VGET && hv[cv->a].op == AIR_IMM))))
          continue;
      }
      AirDiamondArms arms;
      if (bs_init) {
        if (!air_find_pure_diamond_arms_bs(&bs, pred, k, &arms)) continue;
      } else {
        if (!air_find_pure_diamond_arms(f, pred, k, &arms)) continue;
      }
      unsigned yes_k = arms.yes, no_k = arms.no, fall_k = arms.fall;
      int fall_tramp = arms.fall_tramp;
      AirExit yes_ex = bs_init ? bs.blocks[yes_k].exit : f->block[yes_k].exit;
      AirExit no_ex = bs_init ? bs.blocks[no_k].exit : f->block[no_k].exit;
      if (yes_ex != AIR_RET || no_ex != AIR_RET) continue;
      unsigned n1 = bs_init ? bs.blocks[no_k].len : (f->block[no_k].end - f->block[no_k].start);
      unsigned n2 = bs_init ? bs.blocks[yes_k].len : (f->block[yes_k].end - f->block[yes_k].start);
      if (n1 < 1 || n1 > 16 || n2 < 1 || n2 > 16) continue;
      if ((bs_init ? bs.nv : f->nv) + 1u > AIR_MAX_VALUES) continue;

      AirFunction view = *f;
      if (bs_init) { view.v = bs.v; view.nv = bs.nv; }
      unsigned no_res = bs_init ? bs.blocks[no_k].result : f->block[no_k].result;
      unsigned yes_res = bs_init ? bs.blocks[yes_k].result : f->block[yes_k].result;
      AirType rtype = view.v[no_res].type;
      if ((rtype != AIR_I64 && rtype != AIR_U64) ||
          view.v[yes_res].type != rtype)
        continue;

      /* Collect non-volatile arg-based loads already executed in `head`. */
      unsigned hld_id[8], hld_arg[8], nhld = 0;
      int64_t hld_disp[8];
      if (no_writes) {
        unsigned hlen = bs_init ? bs.blocks[k].len : (f->block[k].end - f->block[k].start);
        const uint32_t *hids = bs_init ? air_bslot_ids_const(&bs.blocks[k]) : NULL;
        for (unsigned j = 0; j < hlen && nhld < 8u; j++) {
          unsigned id = bs_init ? hids[j] : (f->block[k].start + j);
          if (air_ret_load_key(&view, id, arg_of_var, n_arg_vars,
                               &hld_arg[nhld], &hld_disp[nhld])) {
            hld_id[nhld++] = id;
          }
        }
      }
      uint32_t no_cse[16], yes_cse[16];
      const uint32_t *nids = bs_init ? air_bslot_ids_const(&bs.blocks[no_k]) : NULL;
      const uint32_t *yids = bs_init ? air_bslot_ids_const(&bs.blocks[yes_k]) : NULL;
      int pure = 1;
      for (unsigned j = 0; j < n1 && pure; j++) {
        no_cse[j] = AIR_BSTORE_NONE;
        unsigned id = bs_init ? nids[j] : (f->block[no_k].start + j);
        AirOp op = view.v[id].op;
        if (air_diamond_pure_op(op) && op != AIR_ARG) continue;
        unsigned la; int64_t ld;
        if (no_writes && nhld && air_ret_load_key(&view, id, arg_of_var, n_arg_vars, &la, &ld)) {
          for (unsigned h = 0; h < nhld; h++) {
            const AirValue *hv = &view.v[hld_id[h]];
            if (hld_arg[h] == la && hld_disp[h] == ld &&
                hv->aux == view.v[id].aux && hv->type == view.v[id].type) {
              no_cse[j] = hld_id[h];
              break;
            }
          }
        }
        if (no_cse[j] == AIR_BSTORE_NONE) pure = 0;
      }
      for (unsigned j = 0; j < n2 && pure; j++) {
        yes_cse[j] = AIR_BSTORE_NONE;
        unsigned id = bs_init ? yids[j] : (f->block[yes_k].start + j);
        AirOp op = view.v[id].op;
        if (air_diamond_pure_op(op) && op != AIR_ARG) continue;
        unsigned la; int64_t ld;
        if (no_writes && nhld && air_ret_load_key(&view, id, arg_of_var, n_arg_vars, &la, &ld)) {
          for (unsigned h = 0; h < nhld; h++) {
            const AirValue *hv = &view.v[hld_id[h]];
            if (hld_arg[h] == la && hld_disp[h] == ld &&
                hv->aux == view.v[id].aux && hv->type == view.v[id].type) {
              yes_cse[j] = hld_id[h];
              break;
            }
          }
        }
        if (yes_cse[j] == AIR_BSTORE_NONE) pure = 0;
      }
      if (!pure) continue;

      if (!bs_init) {
        if (!air_bstore_from_fn(&bs, f)) goto finish;
        bs_init = 1;
      }
      int line = bs.blocks[k].line;
      uint32_t cond_id = bs.blocks[k].result;
      /* Replace CSE'd loads in-place (preserving their stable IDs!) and splice
       * both arms onto head in O(n1 + n2). */
      const uint32_t *no_ids = air_bslot_ids_const(&bs.blocks[no_k]);
      for (unsigned j = 0; j < n1; j++) {
        if (no_cse[j] != AIR_BSTORE_NONE) {
          uint32_t id = no_ids[j];
          bs.v[id] = (AirValue){.op = AIR_COPY, .type = bs.v[id].type,
                                .a = no_cse[j], .line = line};
        }
      }
      const uint32_t *yes_ids = air_bslot_ids_const(&bs.blocks[yes_k]);
      for (unsigned j = 0; j < n2; j++) {
        if (yes_cse[j] != AIR_BSTORE_NONE) {
          uint32_t id = yes_ids[j];
          bs.v[id] = (AirValue){.op = AIR_COPY, .type = bs.v[id].type,
                                .a = yes_cse[j], .line = line};
        }
      }
      if (!air_bstore_splice_block(&bs, k, no_k) ||
          !air_bstore_splice_block(&bs, k, yes_k))
        goto finish;
      uint32_t sel_id = air_bstore_append(&bs, k, (AirValue){
          .op = AIR_SELECT, .type = rtype,
          .a = cond_id, .b = yes_res, .c = no_res, .line = line});
      if (sel_id == AIR_BSTORE_NONE) goto finish;
      bs.blocks[k].exit = AIR_RET;
      bs.blocks[k].target = 0;
      bs.blocks[k].result = sel_id;
      air_bstore_clear_jnz_false(&bs.blocks[k]);
      air_bstore_clear_block(&bs, no_k, AIR_TRAP);
      air_bstore_clear_block(&bs, yes_k, AIR_TRAP);
      if (fall_tramp) {
        air_bstore_clear_block(&bs, fall_k, AIR_TRAP);
        pred[fall_k] = 0;
      }
      pred[no_k] = 0;
      pred[yes_k] = 0;
      folded++;
      did = 1;
    }
    if (!did) break;
  }
finish:
  if (bs_init) {
    if (folded) {
      AirFunction required = *f;
      required.nv = bs.nv;
      if (air_reserve_values(&required, a) && air_bstore_commit_to_fn(&bs, f)) {
        memset(a->last, 0, (size_t)f->nv * sizeof *a->last);
        for (unsigned b = 0; b < f->nb; b++)
          air_liveness_block(f, a, &f->block[b]);
      } else {
        folded = 0;
      }
    }
    air_bstore_free(&bs);
  }
  if (pred != pred_buf) free(pred);
  return folded;
}

static void air_merge_single_pred_blocks(AirFunction *f, AirAllocation *a,
                                         unsigned *pred) {
  air_merge_single_pred_blocks_policy(f,a,pred,f&&(f->x64_opt_flags&AIR_X64_OPT_CFG_THREAD));
}

/* AIR values are block-local. The only cross-block identities used here
 * are reads of the same virtual slot with no intervening write. */
typedef struct {
  unsigned id;
  unsigned mask; /* lt, eq, gt */
  int family;    /* equality, signed, unsigned */
  uint64_t imm;
  uint8_t width; /* operand bit width (32 or 64; 0 defaults to 64) */
} AirEdgeTest;

static inline int air_edge_test(const AirFunction *f, const AirBlock *b,
                                AirEdgeTest *t) {
  const AirValue *cmp = &f->v[b->result];
  if (cmp->op == AIR_VGET || cmp->op == AIR_ZERO) {
    unsigned id = cmp->op == AIR_VGET ? b->result : cmp->a;
    const AirValue *v = &f->v[id];
    unsigned vw = air_int_width(v->type);
    if (v->op != AIR_VGET || !vw) return 0;
    *t = (AirEdgeTest){id, cmp->op == AIR_ZERO ? 2u : 5u, 0, 0, (uint8_t)vw};
    return 1;
  }
  if (cmp->op != AIR_ICMP) return 0;
  unsigned id = cmp->a, lit = cmp->b;
  unsigned mask = (unsigned)air_local_cc_mask(cmp->aux);
  if (f->v[lit].op != AIR_IMM) {
    id = cmp->b;
    lit = cmp->a;
    mask = ((mask & 1u) << 2) | (mask & 2u) | ((mask & 4u) >> 2);
  }
  const AirValue *v = &f->v[id], *c = &f->v[lit];
  unsigned vw = air_int_width(v->type);
  if (v->op != AIR_VGET || !air_cfg_plain_imm(c) ||
      (vw != 32 && vw != 64) || air_int_width(c->type) != vw)
    return 0;
  int fam = air_local_cc_family(cmp->aux);
  uint64_t imm = vw == 32 ? (c->imm & UINT32_MAX) : c->imm;
  *t = (AirEdgeTest){id, mask, fam, imm, (uint8_t)vw};
  return 1;
}

static int air_edge_slot_unchanged(const AirFunction *f, unsigned from,
                                   unsigned end, uint64_t slot) {
  if (end - from > 32) return 0;
  for (; from < end; from++) {
    const AirValue *v = &f->v[from];
    if ((v->op == AIR_VSET && v->imm == slot) || v->op == AIR_CALL ||
        v->op == AIR_PIN_SET || v->op == AIR_PIN_ADDR)
      return 0;
  }
  return 1;
}

/* Return possible outcomes of x vs query given the observed comparison
 * against bound. A strict ordering only answers as much as the bounds
 * prove; deliberately don't infer adjacency or interval endpoints. */
static inline unsigned air_edge_outcomes(const AirEdgeTest *fact,
                                         const AirEdgeTest *query) {
  unsigned fw = fact->width ? fact->width : 64u;
  unsigned qw = query->width ? query->width : 64u;
  if (fw != qw) return 7;
  int is_signed = (fact->family == 1 || query->family == 1);
  uint64_t fi = fact->imm, qi = query->imm;
  if (fw == 32u) {
    fi = is_signed ? (uint64_t)(int64_t)(int32_t)(uint32_t)fi : (fi & UINT32_MAX);
    qi = is_signed ? (uint64_t)(int64_t)(int32_t)(uint32_t)qi : (qi & UINT32_MAX);
  }
  if (fi == qi) {
    if (!fact->family || !query->family || fact->family == query->family)
      return fact->mask;
    return (fact->mask & 2u) | ((fact->mask & 5u) ? 5u : 0u);
  }
  if (!fact->family && !query->family)
    return fact->mask == 2 ? 5 : 7;
  if (fact->family && query->family && fact->family != query->family)
    return 7;
  const uint64_t bias = is_signed ? UINT64_C(1) << 63 : 0;
  if ((fi ^ bias) < (qi ^ bias))
    return ((fact->mask & 3u) ? 1u : 0u) | ((fact->mask & 4u) ? 7u : 0u);
  return ((fact->mask & 6u) ? 4u : 0u) | ((fact->mask & 1u) ? 7u : 0u);
}

#ifndef AIR_EXPERIMENTAL_BACKWARD_LAYOUT_TEST
#define AIR_EXPERIMENTAL_BACKWARD_LAYOUT_TEST 0
#endif

/* Fold only a direct successor's branch, not its computations. Count
 * incoming edges once on the current CFG. We remove edges, never add
 * any, so the snapshot stays conservative. No loop walk or fixpoint. */
static void air_fold_edge_branches(AirFunction *f, AirAllocation *a,
                                   unsigned *pred) {
  memset(pred, 0, f->nb * sizeof *pred);
  for (unsigned k = 0; k < f->nb; k++) {
    const AirBlock *b = &f->block[k];
    if (b->exit == AIR_SWITCH) air_switch_count_preds(f, b, pred);
    if (b->exit == AIR_JMP || b->exit == AIR_JNZ) pred[b->target]++;
    if (b->exit == AIR_NEXT) pred[k + 1]++;
    else if (b->exit == AIR_JNZ) pred[air_jnz_false(b, k)]++;
  }
  for (unsigned k = 0; k < f->nb; k++) {
    const AirBlock *head = &f->block[k];
    AirEdgeTest fact;
    unsigned head_ft = air_jnz_false(head, k);
    if (head->exit != AIR_JNZ || head->target == head_ft ||
        !air_edge_test(f, head, &fact))
      continue;
    for (unsigned taken = 0; taken <= 1; taken++) {
      unsigned dst = taken ? head->target : head_ft;
      AirBlock *b = &f->block[dst];
      AirEdgeTest query;
      if (!dst || dst==k || (dst <= k && !(AIR_EXPERIMENTAL_BACKWARD_LAYOUT_TEST && f->is_aot && (f->x64_opt_flags&AIR_X64_OPT_GLOBAL_REGALLOC))) || pred[dst] != 1 || b->exit != AIR_JNZ ||
          !air_edge_test(f, b, &query))
        continue;
      const AirValue *v = &f->v[fact.id], *q = &f->v[query.id];
      if (v->imm != q->imm || v->type != q->type) continue;
      AirEdgeTest observed = fact;
      if (!taken) observed.mask ^= 7;
      unsigned outcomes = air_edge_outcomes(&observed, &query);
      unsigned hits = outcomes & query.mask;
      if (hits && hits != outcomes) continue;
      if (!air_edge_slot_unchanged(f, fact.id + 1, head->end, v->imm) ||
          !air_edge_slot_unchanged(f, b->start, query.id, v->imm))
        continue;
      unsigned chosen = hits ? b->target : air_jnz_false(b, dst);
      b->exit = chosen != dst + 1 ? AIR_JMP : AIR_NEXT;
      b->target = b->exit == AIR_NEXT ? 0 : chosen;
      b->result = 0;
      air_block_clear_jnz_false(b);
      air_liveness_block(f, a, b);
    }
  }
}

/* Small switch leaves can receive special ABI treatment in the emitters. */
enum { AIR_SWITCH_LEAF_VALUES = 96, AIR_SWITCH_LEAF_SLOTS = 8, AIR_SWITCH_LEAF_BLOCKS = 16 };

static inline int air_small_switch_leaf(const AirFunction *f) {
  return f->nswitches && f->nb <= AIR_SWITCH_LEAF_BLOCKS &&
         f->nv <= AIR_SWITCH_LEAF_VALUES && f->nvars <= AIR_SWITCH_LEAF_SLOTS &&
         !f->ncalls && !f->nasms && !f->npins && !f->bc_fail_fn && !f->is_vararg;
}

/* Mutable AIR slots have no address, unlike AIR_FRAME_ADDR memory. Calls can
 * read them only through an explicit operand (whose VGET is marked live).
 * Include every block, even one invisible to static control flow. Preserve
 * a VSET that is itself an SSA operand. Inlined vector and scalar records
 * can put a function above one mask word even with few live fields. */
enum { AIR_PRUNE_MAX_SLOTS = 512 };
static void air_prune_unread_slot_writes(AirFunction *f, AirAllocation *a) {
  uint64_t reads[AIR_PRUNE_MAX_SLOTS / 64] = {0};
  if (!f->nvars || f->nvars > AIR_PRUNE_MAX_SLOTS) return;
  for (unsigned i = 0; i < f->nv; i++) {
    if (!a->last[i]) continue;
    const AirValue *v=&f->v[i];
    /* Liveness treats memcmp as pure; do not make a possibly trapping
     * read newly dead just because it fed an otherwise unread slot. */
    if (air_memory_is(v->op, v->aux, AIR_MEM_COMPARE_DIFFERENT) || v->op==AIR_MEMCHR || v->op==AIR_STRLEN ||
        v->op==AIR_BYTE_SCAN_LUT || v->op==AIR_CUSE || v->op==AIR_STRCPY || v->op==AIR_BLIT_KEY8) return;
    if (v->op==AIR_VGET) reads[v->imm / 64] |= UINT64_C(1) << (v->imm % 64);
  }
  if (f->nvars <= 64 && reads[0] == (UINT64_MAX >> (64-f->nvars))) return;
  for (unsigned v = 0; v < f->nvars; v++)
    if (!(reads[v / 64] & (UINT64_C(1) << (v % 64)))) f->vars[v].uses = 0;
  for (unsigned k = 0; k < f->nb; k++) {
    const AirBlock *b = &f->block[k];
    int changed = 0;
    for (unsigned i = b->start; i < b->end; i++) {
      AirValue *v = &f->v[i];
      if (v->op == AIR_VSET && a->last[i] == i+1 &&
          !(reads[v->imm / 64] & (UINT64_C(1) << (v->imm % 64)))) {
        v->op = AIR_NOP;
        changed = 1;
      }
    }
    if (changed) air_liveness_block(f, a, b);
  }
}

/* Coalesce virtual copies before register allocation. AIR's virtual slots
 * already represent values crossing block edges. Prove that two slots can
 * share a home using CFG liveness, without introducing cross-block SSA IDs.
 * Bounded and allocation-free; no changes if the analysis exceeds budget.
 * The wider limits (64 blocks, 64 slots, 1024 values) cover loop-shaped
 * interpreter bodies where every trivial rename previously cost two moves. */
/* Kept for the small-leaf x64 home policy, which intentionally stays narrow. */
enum { AIR_COPY_BLOCKS = 16, AIR_COPY_SLOTS = 16, AIR_COPY_VALUES = 192 };
enum { AIR_COALESCE_BLOCKS = 64, AIR_COALESCE_SLOTS = 64, AIR_COALESCE_VALUES = 1024 };
static int air_coalesce_slot_copies(AirFunction *f, AirAllocation *a) {
  if (f->nb < 2 || f->nb > AIR_COALESCE_BLOCKS || f->nvars < 2 ||
      f->nvars > AIR_COALESCE_SLOTS || f->nv > AIR_COALESCE_VALUES ||
      f->nasms || f->npins || f->nswitches || f->bc_fail_fn) return 0;
  int backedge = 0;
  for (unsigned k = 0; k < f->nb; k++) {
    const AirBlock *b = &f->block[k];
    backedge |= air_block_has_backedge(b, k);
  }
  if (!backedge) return 0;
  unsigned short copies[AIR_COALESCE_VALUES] = {0};
  uint64_t succ[AIR_COALESCE_BLOCKS] = {0}, use[AIR_COALESCE_BLOCKS] = {0};
  uint64_t def[AIR_COALESCE_BLOCKS] = {0}, in[AIR_COALESCE_BLOCKS] = {0};
  uint64_t conflict[AIR_COALESCE_SLOTS] = {0}, parent[AIR_COALESCE_SLOTS];
  uint64_t copied = 0, read = 0;
  for (unsigned k = 0; k < f->nb; k++) {
    const AirBlock *b = &f->block[k];
    switch (b->exit) {
    case AIR_JNZ: succ[k] = (UINT64_C(1) << air_jnz_false(b, k)) | (UINT64_C(1) << b->target);
      break;
    case AIR_JMP: succ[k] = UINT64_C(1) << b->target; break;
    case AIR_NEXT: succ[k] = UINT64_C(1) << (k + 1); break;
    case AIR_RET: case AIR_TRAP: succ[k] = 0; break;
    default: return 0;
    }
    unsigned written[AIR_COALESCE_SLOTS] = {0};
    for (unsigned i = b->start; i < b->end; i++) {
      if (!a->last[i]) continue;
      const AirValue *v = &f->v[i];
      if (v->op == AIR_LADDR) return 0;
      if (v->op == AIR_VGET) {
        uint64_t bit = UINT64_C(1) << v->imm;
        read |= bit;
        use[k] |= bit & ~def[k];
      } else if (v->op == AIR_VSET) {
        const AirValue *src = &f->v[v->a];
        if (src->op == AIR_VGET && src->imm != v->imm &&
            f->vars[src->imm].type == f->vars[v->imm].type &&
            written[src->imm] <= v->a) {
          copies[i] = (unsigned short)(src->imm + 1);
          use[k] |= (UINT64_C(1) << src->imm) & ~def[k];
          copied |= UINT64_C(1) << v->imm;
        }
        def[k] |= UINT64_C(1) << v->imm;
        written[v->imm] = i + 1;
      }
    }
  }
  if (!(copied & read)) return 0;
  int changed;
  unsigned budget = 32;
  do {
    changed = 0;
    for (unsigned k = f->nb; k--;) {
      uint64_t out = 0;
      for (uint64_t edges = succ[k]; edges; edges &= edges - 1)
        out |= in[__builtin_ctzll(edges)];
      uint64_t live = use[k] | (out & ~def[k]);
      changed |= in[k] != live;
      in[k] = live;
    }
  } while (changed && --budget);
  if (changed) return 0;
  for (unsigned k = 0; k < f->nb; k++) {
    const AirBlock *b = &f->block[k];
    uint64_t live = 0;
    for (uint64_t edges = succ[k]; edges; edges &= edges - 1)
      live |= in[__builtin_ctzll(edges)];
    for (unsigned i = b->end; i-- > b->start;) {
      if (!a->last[i]) continue;
      const AirValue *v = &f->v[i];
      if (v->op == AIR_VGET) {
        live |= UINT64_C(1) << v->imm;
      } else if (v->op == AIR_VSET) {
        uint64_t self = UINT64_C(1) << v->imm;
        uint64_t other = live & ~self;
        if (copies[i]) other &= ~(UINT64_C(1) << (copies[i] - 1));
        conflict[v->imm] |= other;
        for (; other; other &= other - 1)
          conflict[__builtin_ctzll(other)] |= self;
        live &= ~self;
        if (copies[i]) live |= UINT64_C(1) << (copies[i] - 1);
      }
    }
  }
  for (unsigned j = 0; j < f->nvars; j++) parent[j] = j;
  unsigned merged = 0;
  for (unsigned i = 0; i < f->nv; i++) {
    if (!copies[i] || !(read & (UINT64_C(1) << f->v[i].imm))) continue;
    unsigned src = (unsigned)parent[copies[i] - 1], dst = (unsigned)parent[f->v[i].imm];
    if (src == dst || (conflict[src] & (UINT64_C(1) << dst))) continue;
    /* Use the lowest slot as the stable representative. */
    unsigned lo = src < dst ? src : dst, hi = src < dst ? dst : src;
    uint64_t edges = conflict[lo] | conflict[hi];
    conflict[lo] = edges;
    for (unsigned j = 0; j < f->nvars; j++) {
      if (parent[j] == hi) parent[j] = lo;
      if (edges & (UINT64_C(1) << j)) conflict[j] |= UINT64_C(1) << lo;
    }
    merged = 1;
  }
  if (!merged) return 0;
  for (unsigned i = 0; i < f->nv; i++) {
    AirValue *v = &f->v[i];
    if (v->op == AIR_VGET || v->op == AIR_VSET) v->imm = (int)parent[v->imm];
    if (copies[i] && parent[copies[i] - 1] == (uint64_t)v->imm) v->op = AIR_NOP;
  }
  for (unsigned k = 0; k < f->nb; k++)
    air_liveness_block(f, a, &f->block[k]);
  return 1;
}

/* First increment of block-local slot promotion (tests/test_air_local_slots.c).
 * A private frame slot whose every access is a direct
 * 8-byte LOAD/STORE in one block, with at least two accesses and no call,
 * raw asm, bounds check or indirect jump in that block, is rewritten to SSA
 * inside the block: stores disappear and later loads alias the stored value.
 * The slot is block-local, so no writeback is needed. Returns the number of
 * promoted slots. Gated by AIR_X64_OPT_LOCAL_SLOTS. */
enum { AIR_LOCAL_SLOT_MAX = 256, AIR_LOCAL_SPAN_MAX = 512 };
typedef struct {
  int64_t off;
  unsigned block, count;
  int blocked, has_type;
  AirType type;
  unsigned vset_var, vset_pos;
} AirLocalSlot;

static int air_promote_block_local_slots(AirFunction *f, AirAllocation *a) {
  if (!(f->x64_opt_flags & AIR_X64_OPT_LOCAL_SLOTS) || f->nasms || f->npins ||
      f->bc_fail_fn || f->has_setjmp || f->x64_gnu_setjmp || f->is_vararg ||
      !f->frame_size) return 0;
  typedef struct { int64_t lo, hi; } AirLocalSpan;
  AirLocalSlot slots[AIR_LOCAL_SLOT_MAX];
  AirLocalSpan spans[AIR_LOCAL_SPAN_MAX];
  unsigned nslots = 0, nspans = 0;
  for (unsigned k = 0; k < f->nb; k++) {
    const AirBlock *b = &f->block[k];
    if (air_exit_has_value(b->exit) && f->v[b->result].op == AIR_FRAME_ADDR)
      return 0;
    for (unsigned i = b->start; i < b->end; i++) {
      if (!a->last[i]) continue;
      const AirValue *v = &f->v[i];
      if (v->op == AIR_CALL) {
        const AirCall *c = &f->calls[v->aux];
        if (!c->is_short && f->v[v->a].op == AIR_FRAME_ADDR) return 0;
        if (c->has_vargc_val && f->v[c->vargc_val].op == AIR_FRAME_ADDR) return 0;
        for (unsigned j = 0; j < c->nargs; j++)
          if (f->v[f->call_args[c->arg_start + j].val].op == AIR_FRAME_ADDR)
            return 0;
      }
      int n = air_mode_arity(v->op, v->aux);
      unsigned src[3] = {v->a, v->b, v->c};
      for (int j = 0; j < n; j++) {
        if (f->v[src[j]].op != AIR_FRAME_ADDR) continue;
        int64_t off = (int64_t)f->v[src[j]].imm;
        if (j == 0 && (v->op == AIR_LOAD || v->op == AIR_STORE)) {
          unsigned w = (unsigned)(v->aux & 15u);
          if (!w) w = 8u;
          if (nspans == AIR_LOCAL_SPAN_MAX) return 0;
          spans[nspans++] = (AirLocalSpan){off, off + (int64_t)w};
          unsigned si = 0;
          while (si < nslots && slots[si].off != off) si++;
          if (si == nslots) {
            if (nslots == AIR_LOCAL_SLOT_MAX) return 0;
            slots[nslots++] = (AirLocalSlot){.off = off, .vset_var = UINT32_MAX};
          }
          AirLocalSlot *e = &slots[si];
          AirType ty = v->op == AIR_LOAD ? v->type : f->v[v->b].type;
          int ok8 = !air_mem_is_volatile(v) && !air_mem_has_unknown_mode(v) &&
                    w == 8u && !(v->aux & 32u) && (off & 7) == 0 &&
                    off < 0 && off >= -(int64_t)f->frame_size &&
                    air_int_width(ty) == 64;
          if (!ok8) {
            e->blocked = 1;
          } else {
            if ((e->count || e->vset_var != UINT32_MAX) && e->block != k)
              e->blocked = 1;
            else if (e->has_type && e->type != ty)
              e->blocked = 1;
            else {
              e->block = k;
              e->type = ty;
              e->has_type = 1;
              e->count++;
            }
          }
        } else if (v->op == AIR_VSET && j == 0) {
          /* A slot address stored into a virtual slot must stay strictly
             block-local and feed only direct LOAD/STORE addresses; otherwise
             the frame escapes and we fail closed for the whole function. */
          if ((off & 7) != 0 || off >= 0 || off < -(int64_t)f->frame_size)
            return 0;
          unsigned si = 0;
          while (si < nslots && slots[si].off != off) si++;
          if (si == nslots) {
            if (nslots == AIR_LOCAL_SLOT_MAX) return 0;
            slots[nslots++] = (AirLocalSlot){.off = off, .vset_var = UINT32_MAX};
          }
          AirLocalSlot *e = &slots[si];
          if (e->vset_var != UINT32_MAX || (e->count && e->block != k))
            return 0;
          e->block = k;
          e->vset_var = (unsigned)v->imm;
          e->vset_pos = i;
        } else {
          /* Any other use of AIR_FRAME_ADDR (pointer arithmetic, storing the
             address to memory, small bulk ops, atomics, etc.) may alias any
             frame slot; fail closed. */
          return 0;
        }
      }
    }
  }
  /* Validate every VSET-held frame address across the whole function. If any
     such address escapes or is read outside its defining block, fail closed. */
  for (unsigned si = 0; si < nslots; si++) {
    AirLocalSlot *e = &slots[si];
    if (e->vset_var == UINT32_MAX) continue;
    AirBlock *b = &f->block[e->block];
    unsigned var = e->vset_var, via = 0;
    for (unsigned bk = 0; bk < f->nb; bk++) {
      const AirBlock *bb = &f->block[bk];
      for (unsigned i = bb->start; i < bb->end; i++) {
        if (!a->last[i]) continue;
        const AirValue *v = &f->v[i];
        if (v->op == AIR_VSET && (unsigned)v->imm == var && i != e->vset_pos)
          return 0;
        if (v->op != AIR_VGET || (unsigned)v->imm != var) continue;
        if (bk != e->block || i < e->vset_pos) return 0;
        if (air_exit_has_value(b->exit) && b->result == i) return 0;
        for (unsigned u = b->start; u < b->end; u++) {
          if (!a->last[u]) continue;
          const AirValue *uv = &f->v[u];
          if (uv->op == AIR_CALL) {
            const AirCall *c = &f->calls[uv->aux];
            if ((!c->is_short && uv->a == i) ||
                (c->has_vargc_val && c->vargc_val == i))
              return 0;
            for (unsigned j = 0; j < c->nargs; j++)
              if (f->call_args[c->arg_start + j].val == i) return 0;
          }
          int n = air_mode_arity(uv->op, uv->aux);
          unsigned usrc[3] = {uv->a, uv->b, uv->c};
          for (int j = 0; j < n; j++) {
            if (usrc[j] != i) continue;
            if (j != 0 || (uv->op != AIR_LOAD && uv->op != AIR_STORE))
              return 0;
            unsigned w = (unsigned)(uv->aux & 15u);
            if (!w) w = 8u;
            if (nspans == AIR_LOCAL_SPAN_MAX) return 0;
            spans[nspans++] = (AirLocalSpan){e->off, e->off + (int64_t)w};
            AirType ty = uv->op == AIR_LOAD ? uv->type : f->v[uv->b].type;
            int ok8 = !air_mem_is_volatile(uv) && !air_mem_has_unknown_mode(uv) &&
                      w == 8u && !(uv->aux & 32u) && air_int_width(ty) == 64;
            if (!ok8 || (e->has_type && e->type != ty)) {
              e->blocked = 1;
            } else {
              e->type = ty;
              e->has_type = 1;
              via++;
            }
          }
        }
      }
    }
    e->count += via;
  }
  /* Reject any slot overlapped by a non-identical frame access span. */
  for (unsigned si = 0; si < nslots; si++) {
    AirLocalSlot *e = &slots[si];
    if (e->blocked) continue;
    for (unsigned sp = 0; sp < nspans; sp++) {
      if (spans[sp].lo < e->off + 8 && spans[sp].hi > e->off &&
          !(spans[sp].lo == e->off && spans[sp].hi == e->off + 8)) {
        e->blocked = 1;
        break;
      }
    }
  }
  unsigned alias_buf[256];
  unsigned *alias = NULL;
  unsigned alias_cap = 0;
  unsigned promoted = 0;
  for (unsigned si = 0; si < nslots; si++) {
    AirLocalSlot *e = &slots[si];
    if (e->blocked || !e->has_type || e->count < 2) continue;
    AirBlock *b = &f->block[e->block];
    int forbidden = b->exit == AIR_JMPI || b->exit == AIR_SWITCH;
    for (unsigned i = b->start; i < b->end && !forbidden; i++)
      switch (f->v[i].op) {
      case AIR_CALL: case AIR_RAW_ASM: case AIR_BOUNDS_CHECK:
      case AIR_STACK_ALLOC: case AIR_WASM_TRY: case AIR_WASM_LONGJMP:
        forbidden = 1; break;
      default: break;
      }
    if (forbidden) continue;
    /* Without writeback, the block must initialize the slot with a STORE
       before any LOAD can observe it (prevents losing loop-carried or
       predecessor-initialized values). */
    int first_is_store = 0, seen_access = 0, vset_preflight = 0;
    for (unsigned i = b->start; i < b->end; i++) {
      if (!a->last[i]) continue;
      const AirValue *v = &f->v[i];
      if (v->op == AIR_VSET && e->vset_var != UINT32_MAX &&
          (unsigned)v->imm == e->vset_var && f->v[v->a].op == AIR_FRAME_ADDR &&
          (int64_t)f->v[v->a].imm == e->off) {
        vset_preflight = 1;
        continue;
      }
      int via = e->vset_var != UINT32_MAX && vset_preflight &&
                (v->op == AIR_LOAD || v->op == AIR_STORE) &&
                f->v[v->a].op == AIR_VGET && (unsigned)f->v[v->a].imm == e->vset_var;
      int direct = (v->op == AIR_LOAD || v->op == AIR_STORE) &&
                   f->v[v->a].op == AIR_FRAME_ADDR &&
                   (int64_t)f->v[v->a].imm == e->off;
      if (direct || via) {
        first_is_store = (v->op == AIR_STORE);
        seen_access = 1;
        break;
      }
    }
    if (!seen_access || !first_is_store) continue;
    unsigned blen = b->end - b->start;
    if (blen <= 256u) {
      if (alias != alias_buf) { free(alias); alias = alias_buf; alias_cap = 256u; }
    } else if (blen > alias_cap) {
      unsigned *na = (unsigned *)malloc((size_t)blen * sizeof *na);
      if (!na) { if (alias && alias != alias_buf) free(alias); return (int)promoted; }
      if (alias && alias != alias_buf) free(alias);
      alias = na;
      alias_cap = blen;
    }
    for (unsigned j = 0; j < blen; j++) alias[j] = b->start + j;
    unsigned current = UINT32_MAX, vset_seen = UINT32_MAX;
    for (unsigned i = b->start; i < b->end; i++) {
      AirValue *v = &f->v[i];
      int n = air_mode_arity(v->op, v->aux);
      if (n >= 1 && v->a >= b->start && v->a < b->end) v->a = alias[v->a - b->start];
      if (n >= 2 && v->b >= b->start && v->b < b->end) v->b = alias[v->b - b->start];
      if (n == 3 && v->c >= b->start && v->c < b->end) v->c = alias[v->c - b->start];
      if (v->op == AIR_VSET && e->vset_var != UINT32_MAX &&
          (unsigned)v->imm == e->vset_var && f->v[v->a].op == AIR_FRAME_ADDR &&
          (int64_t)f->v[v->a].imm == e->off) {
        vset_seen = i;
        air_make_nop(v);
        continue;
      }
      int via = e->vset_var != UINT32_MAX && vset_seen != UINT32_MAX &&
                (v->op == AIR_LOAD || v->op == AIR_STORE) &&
                f->v[v->a].op == AIR_VGET && (unsigned)f->v[v->a].imm == e->vset_var;
      int direct = (v->op == AIR_LOAD || v->op == AIR_STORE) &&
                   f->v[v->a].op == AIR_FRAME_ADDR &&
                   (int64_t)f->v[v->a].imm == e->off;
      if (v->op == AIR_LOAD && (direct || via)) {
        alias[i - b->start] = current;
        air_make_nop(v);
      } else if (v->op == AIR_STORE && (direct || via)) {
        current = v->b;
        air_make_nop(v);
      }
    }
    if (e->vset_var != UINT32_MAX && vset_seen != UINT32_MAX) {
      for (unsigned i = vset_seen + 1; i < b->end; i++) {
        if (f->v[i].op == AIR_VGET && (unsigned)f->v[i].imm == e->vset_var)
          air_make_nop(&f->v[i]);
      }
    }
    if (air_exit_has_value(b->exit) && b->result >= b->start && b->result < b->end)
      b->result = alias[b->result - b->start];
    air_liveness_block(f, a, b);
    promoted++;
  }
  if (alias && alias != alias_buf) free(alias);
  return (int)promoted;
}

static inline int air_reserve_values(const AirFunction *f, AirAllocation *alloc) {
  if (f->nv>AIR_MAX_VALUES || f->nb>AIR_MAX_BLOCKS) return 0;
  /* Legacy callers can lend preallocated value arrays with no summary slab.
   * Keep those buffers when capacity suffices. The cache is optional. */
  if (alloc->last && !alloc->uses && f->nv <= alloc->cap) return 1;
  int need_val = f->nv > alloc->cap || !alloc->last;
  int need_blk = f->nb > alloc->bcap || !alloc->block_flags;
  if (need_val || need_blk) {
    unsigned nc = need_val ? (f->nv < 256 ? 256 : f->nv * 2) : alloc->cap;
    if (nc < 256) nc = 256;
    unsigned nbc = need_blk ? (f->nb < 64 ? 64 : f->nb * 2) : alloc->bcap;
    if (nbc < 64) nbc = 64;
    size_t slab_bytes = (size_t)nc * sizeof(unsigned) +
                        ((size_t)nc + (size_t)nbc) * sizeof(uint16_t);
    unsigned *last = (unsigned *)malloc(slab_bytes);
    int *reg = need_val ? (int *)malloc(nc * sizeof *reg) : alloc->reg;
    int *spill = need_val ? (int *)malloc(nc * sizeof *spill) : alloc->spill;
    if (!last || !reg || !spill) {
      free(last);
      if (need_val) { free(reg); free(spill); }
      return 0;
    }
    free(alloc->last);
    if (need_val) {
      free(alloc->reg);
      free(alloc->spill);
      alloc->reg = reg;
      alloc->spill = spill;
    }
    alloc->last = last;
    alloc->uses = (uint16_t *)(last + nc);
    alloc->block_flags = alloc->uses + nc;
    memset(alloc->block_flags, 0, (size_t)nbc * sizeof *alloc->block_flags);
    alloc->cap = nc;
    alloc->bcap = nbc;
  }
  return 1;
}

/* Cheap per-block optimization pass:
 * 1. Copy & identity propagation (x+0, x-0, x*1, x|0, x^0, x&-1, COPY).
 * 2. Integer constant folding and same-SSA-value identities.
 * 3. Local virtual-variable forwarding and constant branch folding.
 * 4. Backward liveness walk (dead pure definitions get last[i] == 0).
 * 5. Fold branches on single-entry edges, then thread jumps. */
static int air_optimize_target_scratch(AirFunction *f, AirAllocation *alloc,
                                       int allow_frame_reload, AirOptimizerScratch *scratch) {
  /* Only the formerly gated block-local integer identities are admitted.
     Do not change the default scheduler, alias, or CFG gates. */
  int label_combine=(f->x64_opt_flags&AIR_X64_OPT_LABEL_COMBINE) &&
    !f->npins&&!f->has_setjmp&&!f->x64_gnu_setjmp&&!f->x64_debug&&!f->x64_cfi&&
    !f->bc_fail_fn&&!f->ncir_hazard_certs&&air_valid(f)&&
    air_closed_elf_labels_after_valid(f,NULL);
  int reload=AIR_ENABLE_FRAME_RELOAD && allow_frame_reload && air_reload_frame_enabled(f);
  int reload_extended=reload && !air_reload_may_loop(f);
  if (reload && !reload_extended) reload=air_reload_private_frame(f);
  /* Reuse the now-dead copy/virtual maps for the jump-threading work
     after all blocks are processed; keep the exit facts separate. */
  size_t prefix = (size_t)f->nv + f->nvars;
  if (prefix<f->nb) prefix=f->nb;
  size_t words = prefix + f->nb;
  if (words > SIZE_MAX / sizeof(unsigned)) return 0;
  AirOptimizerScratch temporary={0};
  AirOptimizerScratch *buffer=scratch?scratch:&temporary;
  if (!air_optimizer_reserve(buffer,words?words:1,f->nb>1?f->nb:0)) {
    air_optimizer_scratch_dispose(&temporary);
    return 0;
  }
  /* Complete preflight before modifying the caller's liveness/inputs.
     In particular PGO may be optimizing a tentative IR splice. */
  if (!air_reserve_values(f, alloc)) {
    air_optimizer_scratch_dispose(&temporary);
    return 0;
  }
  if (f->nv) memset(alloc->last, 0, f->nv * sizeof *alloc->last);
  unsigned *source=buffer->source;
  uint64_t *exit_imm=buffer->exit_imm;
  unsigned *last_set = source + f->nv;
  unsigned *exit_var = source + prefix;
  for (unsigned j = 0; j < f->nvars; ++j) last_set[j] = UINT32_MAX;

  /* Track AirVars initialized in entry block before any read whose every
     write in the function guarantees narrow zero- or sign-extension.
     Store the exact 6-bit KnownBits zext/sext projection (512B vs 12KB)
     and skip re-evaluating slots already proven non-narrow. */
  enum { AIR_VAR_EXT_CAP = 512 };
  uint8_t var_init[AIR_VAR_EXT_CAP];
  uint8_t var_seen_set[AIR_VAR_EXT_CAP];
  uint8_t var_ext_mask[AIR_VAR_EXT_CAP];
  unsigned tracked_vars = f->nvars <= AIR_VAR_EXT_CAP ? f->nvars : 0;
  if (tracked_vars) {
    uint8_t var_seen_get[AIR_VAR_EXT_CAP];
    memset(var_init, 0, tracked_vars);
    memset(var_seen_get, 0, tracked_vars);
    memset(var_seen_set, 0, tracked_vars);
    /* Walk the dominating entry spine (block 0 plus any unique continuation
     * after immediate-exit early-return guards) so locals initialized after
     * null/bounds checks still prove definite extension across the function. */
    unsigned spine = 0, spine_steps = 0;
    uint64_t spine_seen = 0;
    while (spine < f->nb && spine_steps++ < 32) {
      if (spine < 64) {
        if (spine_seen & (UINT64_C(1) << spine)) break;
        spine_seen |= UINT64_C(1) << spine;
      }
      const AirBlock *sb = &f->block[spine];
      for (unsigned i = sb->start; i < sb->end; i++) {
        const AirValue *v = &f->v[i];
        if (v->op == AIR_VGET) var_seen_get[v->imm] = 1;
        else if (v->op == AIR_VSET && !var_seen_get[v->imm])
          var_init[v->imm] = 1;
      }
      if (f->nasms) break;
      if (sb->exit == AIR_JMP && sb->target < f->nb) {
        spine = sb->target;
      } else if (sb->exit == AIR_JNZ && sb->target < f->nb && air_jnz_false(sb, spine) < f->nb) {
        unsigned a_blk = sb->target, b_blk = air_jnz_false(sb, spine);
        int a_ret = f->block[a_blk].exit == AIR_RET || f->block[a_blk].exit == AIR_TRAP;
        int b_ret = f->block[b_blk].exit == AIR_RET || f->block[b_blk].exit == AIR_TRAP;
        if (a_ret == b_ret) break;
        unsigned exit_blk = a_ret ? a_blk : b_blk;
        unsigned cont_blk = a_ret ? b_blk : a_blk;
        /* Any VGET in the early-exit arm could read before initialization on that arm. */
        for (unsigned i = f->block[exit_blk].start; i < f->block[exit_blk].end; i++)
          if (f->v[i].op == AIR_VGET) var_seen_get[f->v[i].imm] = 1;
        spine = cont_blk;
      } else {
        break;
      }
    }
    for (unsigned i = 0; i < f->nv; i++) {
      const AirValue *v = &f->v[i];
      if (v->op != AIR_VSET || !var_init[v->imm]) continue;
      unsigned slot = (unsigned)v->imm;
      if (var_seen_set[slot] && !var_ext_mask[slot]) continue;
      /* Self-copy VSET(slot, VGET(slot)) preserves slot's extension invariant. */
      if (f->v[v->a].op == AIR_VGET && f->v[v->a].imm == slot) continue;
      uint8_t mask = (air_int_width(f->v[v->a].type) == 64 &&
                      air_int_width(f->vars[slot].type) == 64)
                         ? air_kb_ext_mask(air_kb_value(f, v->a, NULL, 0, 3))
                         : 0u;
      var_ext_mask[slot] = var_seen_set[slot] ? (uint8_t)(var_ext_mask[slot] & mask) : mask;
      var_seen_set[slot] = 1;
    }
  }
  alloc->has_calls = 0;
  int slot_diamond = 0, edge_candidate = 0;
  int opaque_edges = f->nasms != 0;
  /* Zero-heap O(1)-clear intra-block CSE table for pure SSA ops.
   * Why: Tier-1 / AOT x86-64 bypass heavy AEGraph saturation, so a tiny
   * generation-stamped 128-slot hash table eliminates duplicate address math,
   * shifts, and compares in O(N) across every target without heap churn. */
  enum { AIR_CSE_SLOTS = 128, AIR_CSE_MASK = AIR_CSE_SLOTS - 1 };
  unsigned cse_id[AIR_CSE_SLOTS];
  uint16_t cse_gen[AIR_CSE_SLOTS];
  uint16_t cse_epoch = 0;
  memset(cse_gen, 0, sizeof cse_gen);
  for (unsigned k = 0; k < f->nb; k++) {
    AirBlock *b = &f->block[k];
    unsigned forward_from = b->start;
    unsigned block_last_vset = UINT32_MAX;
    AirReloadCache cache;
    AirLocalUses local={alloc->reg,b->start,b->end,0,label_combine};
    cache.count=cache.next=0;
    if (++cse_epoch == 0) {
      memset(cse_gen, 0, sizeof cse_gen);
      cse_epoch = 1;
    }
    for (unsigned i = b->start; i < b->end; i++) {
      AirValue *v = &f->v[i];
      source[i] = i;
      /* Keep the store itself, including writes observed by successor
         blocks. Don't reason through calls, inline asm or physical pins. */
      if (v->op == AIR_VGET) {
        unsigned set = last_set[v->imm];
        if (set >= forward_from && set < i) {
          unsigned value = f->v[set].op == AIR_VGET ? set : f->v[set].a;
          if (f->v[value].type == v->type) source[i] = value;
        } else if (v->type != AIR_SVEC && f->is_aot &&
                   (f->x64_opt_flags & AIR_X64_OPT_VIRTUAL_SSA) &&
                   !f->nasms && !f->npins) {
          /* A repeated read before the first local assignment also sees
           * a single immutable version. Calls restart the window above. */
          last_set[v->imm] = i;
        }
        continue;
      }
      if (v->op == AIR_VSET) {
        v->a = source[v->a];
        if (AIR_ENABLE_LOCAL_COMBINE && local.ready)
          air_local_note_use(&local,v->a,i);
        last_set[v->imm] = i;
        block_last_vset = i;
        continue;
      }
      if (v->op == AIR_CALL || v->op == AIR_RAW_ASM || v->op == AIR_X64_PAUSE || v->op == AIR_FENCE ||
          v->op == AIR_PIN_SET || v->op == AIR_PIN_ADDR) {
        forward_from = i + 1;
        block_last_vset = UINT32_MAX;
      }
      if (v->op == AIR_CALL) {
        if (reload) cache.count=0;
        alloc->has_calls = 1;
        AirCall *c = &f->calls[v->aux];
        if (!c->is_short) v->a = source[v->a];
        for (unsigned j = 0; j < c->nargs; j++) {
          unsigned arg = f->call_args[c->arg_start + j].val;
          f->call_args[c->arg_start + j].val = source[arg];
        }
        if (c->has_vargc_val) c->vargc_val = source[c->vargc_val];
        if (AIR_ENABLE_LOCAL_COMBINE && local.ready) {
          if (!c->is_short) air_local_note_use(&local,v->a,i);
          for (unsigned j=0;j<c->nargs;j++)
            air_local_note_use(&local,f->call_args[c->arg_start+j].val,i);
          if (c->has_vargc_val) air_local_note_use(&local,c->vargc_val,i);
        }
        continue;
      }
      int arity = air_mode_arity(v->op, v->aux);
      if (arity <= 0) {
        if (reload && air_mode_has_side_effect(v->op, v->aux) && v->op!=AIR_VSET &&
            air_value_memory_barrier(f, v))
          cache.count=0;
        continue;
      }
      v->a = source[v->a];
      if (arity >= 2) v->b = source[v->b];
      if (arity == 3) v->c = source[v->c];
      /* Narrow integer stores observe only the low sw bytes. Strip a
       * full-width extension or a bitwise operation preserving stored bits.
       * Only remove a private mask: reusing the original value alongside
       * a still-live result can extend its lifetime and add a register move. */
      if (v->op == AIR_STORE && !(v->aux & 32)) {
        unsigned sw = (unsigned)v->aux & 15u;
        const AirValue *sv = &f->v[v->b];
        if ((sw == 1 || sw == 2 || sw == 4) &&
            (sv->op == AIR_ZEXT || sv->op == AIR_SEXT) &&
            (unsigned)sv->aux >= sw &&
            air_int_width(f->v[sv->a].type) == 64) {
          v->b = sv->a;
        } else if ((sw == 1 || sw == 2 || sw == 4) &&
                   (sv->op == AIR_AND || sv->op == AIR_OR || sv->op == AIR_XOR) &&
                   air_int_width(sv->type) == 64) {
          unsigned replacement = v->b;
          const uint64_t low = (UINT64_C(1) << (sw * 8u)) - 1;
          const AirValue *ma = &f->v[sv->a], *mb = &f->v[sv->b];
          const uint64_t keep = sv->op == AIR_AND ? low : 0;
          if (ma->op == AIR_IMM && (ma->imm & low) == keep &&
              air_int_width(mb->type) == 64)
            replacement = sv->b;
          else if (mb->op == AIR_IMM && (mb->imm & low) == keep &&
                   air_int_width(ma->type) == 64)
            replacement = sv->a;
          if (replacement != v->b &&
              air_local_only_user(&local, f, b, v->b, i)) {
            v->b = replacement;
            air_local_new_use(&local, replacement);
          }
        }
      }
      if (reload && (v->op==AIR_LOAD || cache.count || (reload_extended && v->op==AIR_STORE))) {
        unsigned previous=air_reload_step(&cache,f,i,reload_extended);
        if (previous!=i) {
          source[i]=previous;
          v->op=AIR_COPY; v->a=previous;
          air_local_new_use(&local,previous);
          continue;
        }
      }
      if (AIR_ENABLE_LOCAL_COMBINE && local.ready) {
        air_local_note_use(&local,v->a,i);
        if (arity>=2) air_local_note_use(&local,v->b,i);
        if (arity==3) air_local_note_use(&local,v->c,i);
      }
      const AirValue *a = &f->v[v->a];
      const AirValue *rhs = arity >= 2 ? &f->v[v->b] : a;

      if (v->op == AIR_COPY) {
        if (a->type == v->type ||
            (air_int_width(a->type) == 64 && air_int_width(v->type) == 64)) {
          source[i] = v->a;
          continue;
        }
        if (a->op == AIR_IMM && !a->symbol_kind &&
            air_int_width(v->type) == 32 && air_int_width(a->type) >= 32) {
          v->op = AIR_IMM;
          v->a = 0;
          v->b = 0;
          v->c = 0;
          v->aux = 0;
          v->imm = (v->type == AIR_I32)
              ? (uint64_t)(int64_t)(int32_t)a->imm
              : (uint64_t)(uint32_t)a->imm;
          v->flags = 0;
          continue;
        }
      }
      /* Canonical commutative operand ordering: place IMM on RHS so all
       * downstream identities, compares, and local combines see one shape. */
      if (arity == 2 && a->op == AIR_IMM && rhs->op != AIR_IMM) {
        if (v->op == AIR_ICMP) {
          unsigned tmp = v->a; v->a = v->b; v->b = tmp;
          v->aux = (int)air_swap_icmp((AirCc)v->aux);
          a = &f->v[v->a]; rhs = &f->v[v->b];
        } else if (air_op_commutes(v->op, v->aux) &&
                   v->op != AIR_V128_LANE_RR && v->op != AIR_SVEC_LANE &&
                   v->op != AIR_FCMP && !air_is_float_type(v->type)) {
          unsigned tmp = v->a; v->a = v->b; v->b = tmp;
          a = &f->v[v->a]; rhs = &f->v[v->b];
        }
      }
      /* HolyC boolifies conditions before negating them. Keep one integer
       * compare so a target can branch on flags or the original operands. */
      if (v->op == AIR_ICMP && rhs->op == AIR_IMM && !rhs->imm &&
          air_is_boolean(a) && (v->aux == AIR_CC_EQ || v->aux == AIR_CC_NE)) {
        if (v->aux == AIR_CC_NE) {
          source[i] = v->a;
          continue;
        }
        v->op = AIR_ZERO;
        arity = 1;
      }
      if (v->op == AIR_ZERO && a->op == AIR_ICMP) {
        air_canonical_zero_icmp(f,&local,v);
        continue;
      }
      /* These conversions reinterpret all 64 bits, including NaN payloads
       * and the sign bit of zero. Numeric conversions are separate opcodes. */
      if ((v->op == AIR_BITCAST_I2F || v->op == AIR_BITCAST_F2I) &&
          ((v->op == AIR_BITCAST_I2F && a->op == AIR_BITCAST_F2I) ||
           (v->op == AIR_BITCAST_F2I && a->op == AIR_BITCAST_I2F)) &&
          f->v[a->a].type == v->type) {
        source[i] = a->a;
        continue;
      }
      if (v->op == AIR_ZEXT || v->op == AIR_SEXT) {
        if (AIR_ENABLE_LOCAL_COMBINE && a->op == v->op && a->type == v->type &&
            (v->aux == 1 || v->aux == 2 || v->aux == 4) &&
            (a->aux == 1 || a->aux == 2 || a->aux == 4)) {
          unsigned width = air_int_width(v->type);
          int proved = v->op == AIR_ZEXT
                           ? air_local_redundant_zext(width, (unsigned)a->aux, (unsigned)v->aux)
                           : air_local_redundant_sext(width, (unsigned)a->aux, (unsigned)v->aux);
          if (proved) {
            source[i] = v->a;
            continue;
          }
        }
        if (a->op == AIR_VGET && tracked_vars &&
            air_int_width(v->type) == 64 && air_int_width(a->type) == 64 &&
            var_init[a->imm] && var_seen_set[a->imm]) {
          int redundant = air_kb_ext_mask_has(var_ext_mask[a->imm],
                                              v->op == AIR_SEXT, (unsigned)v->aux);
          if (redundant) {
            source[i] = v->a;
            continue;
          }
        }
        /* NSW32 SEXT(4) elision using tracked AirVar sign-extension proofs:
         * e.g. loop IV `i` proven sext32 -> `SEXT(ADD.nsw32(VGET(i), 1), 4)`
         * equals `ADD.nsw32(VGET(i), 1)` with zero movsxd in the loop. */
        if (v->op == AIR_SEXT && v->aux == 4 && tracked_vars &&
            air_int_width(v->type) == 64 && air_int_width(a->type) == 64 &&
            air_val_has_nsw32(a) && !a->aux && !a->symbol_kind) {
          unsigned oa = a->a, ob = a->b;
          int a_ok = air_kb_ext_mask_has(air_kb_ext_mask(air_kb_value(f, oa, NULL, 0, 3)), 1, 4);
          if (!a_ok && f->v[oa].op == AIR_VGET && air_int_width(f->v[oa].type) == 64 &&
              var_init[f->v[oa].imm] && var_seen_set[f->v[oa].imm])
            a_ok = air_kb_ext_mask_has(var_ext_mask[f->v[oa].imm], 1, 4);
          if (a->op == AIR_NEG && a_ok) {
            source[i] = v->a;
            continue;
          }
          if ((a->op == AIR_ADD || a->op == AIR_SUB || a->op == AIR_MUL) && a_ok) {
            int b_ok = air_kb_ext_mask_has(air_kb_ext_mask(air_kb_value(f, ob, NULL, 0, 3)), 1, 4);
            if (!b_ok && f->v[ob].op == AIR_VGET && air_int_width(f->v[ob].type) == 64 &&
                var_init[f->v[ob].imm] && var_seen_set[f->v[ob].imm])
              b_ok = air_kb_ext_mask_has(var_ext_mask[f->v[ob].imm], 1, 4);
            if (b_ok) {
              source[i] = v->a;
              continue;
            }
          }
        }
        if (AIR_ENABLE_LOCAL_COMBINE) {
          unsigned kept = air_local_extend(f, b, &local, &cache, i);
          if (kept != i) { source[i] = kept; continue; }
          if (v->op != AIR_ZEXT && v->op != AIR_SEXT) {
            arity = air_mode_arity(v->op, v->aux);
            a = &f->v[v->a];
            rhs = arity >= 2 ? &f->v[v->b] : a;
          }
        }
        /* Truncation composition across extensions. */
        if ((v->op == AIR_ZEXT || v->op == AIR_SEXT) &&
            (a->op == AIR_ZEXT || a->op == AIR_SEXT) &&
            (v->aux == 1 || v->aux == 2 || v->aux == 4) &&
            (a->aux == 1 || a->aux == 2 || a->aux == 4)) {
          if (a->type == v->type && v->aux >= a->aux &&
              (v->op == a->op || (a->op == AIR_ZEXT && v->aux > a->aux))) {
            source[i] = v->a;
            continue;
          }
          if (v->aux <= a->aux) {
            v->a = a->a;
            a = &f->v[v->a];
          }
        }
      }
      /* fneg is a sign-bit operation, so cancelling two preserves -0 and
       * every NaN payload. Constant fneg folds below via air_fold_fp_un. */
      if (v->op == AIR_FNEG && a->op == AIR_FNEG && f->v[a->a].type == v->type) {
        source[i] = a->a;
        continue;
      }
      if (v->op == AIR_FABS && a->op == AIR_FABS && f->v[a->a].type == v->type) {
        source[i] = v->a;
        continue;
      }
      /* Two's-complement negation and bitwise complement are involutions at
       * every integer width; the inner value keeps its other users. */
      if ((v->op == AIR_NEG || v->op == AIR_BNOT) && a->op == v->op &&
          f->v[a->a].type == v->type) {
        unsigned width = air_int_width(v->type);
        int proved = v->op == AIR_NEG ? air_local_double_neg(width)
                                     : air_local_double_not(width);
        if (proved) {
          source[i] = a->a;
          continue;
        }
      }
      if (arity == 1 && a->op == AIR_IMM) {
        uint64_t folded = 0;
        unsigned aw = air_int_width(a->type);
        uint64_t aimm = (v->op == AIR_ZERO && aw) ? (a->imm & air_width_mask(aw)) : a->imm;
        if (air_fold_un(v->op, v->aux, aimm, &folded) ||
            air_fold_fp_un(v->op, v->type, a->type, a->imm, &folded)) {
          unsigned vw = air_int_width(v->type);
          if (vw && vw < 64) folded &= air_width_mask(vw);
          v->op = AIR_IMM;
          v->imm = folded;
          v->flags = 0;
          continue;
        }
      }
      if (v->op == AIR_FDIV && rhs->op == AIR_IMM && v->type == rhs->type &&
          v->a != v->b) {
        uint64_t recip_bits = 0;
        if (air_fp_pow2_recip(v->type, rhs->imm, &recip_bits)) {
          if (air_local_only_user(&local, f, b, v->b, i)) {
            f->v[v->b].imm = recip_bits;
            v->op = AIR_FMUL;
            continue;
          } else if (!(air_exit_has_value(b->exit) && b->result == v->b)) {
            /* Safe when every consumer of this IMM in block b is FDIV(?, v->b). */
            int all_fdiv = 1;
            for (unsigned j = v->b + 1; j < b->end; j++) {
              const AirValue *u = &f->v[j];
              int uar = air_mode_arity(u->op, u->aux);
              if (u->op == AIR_CALL) {
                const AirCall *uc = &f->calls[u->aux];
                if ((!uc->is_short && u->a == v->b) ||
                    (uc->has_vargc_val && uc->vargc_val == v->b)) {
                  all_fdiv = 0; break;
                }
                for (unsigned jj = 0; jj < uc->nargs; jj++)
                  if (f->call_args[uc->arg_start + jj].val == v->b) { all_fdiv = 0; break; }
                if (!all_fdiv) break;
              } else if (uar >= 1) {
                if (u->a == v->b || (uar == 3 && u->c == v->b)) { all_fdiv = 0; break; }
                if (uar >= 2 && u->b == v->b &&
                    !(u->op == AIR_FDIV && u->type == v->type && u->a != v->b)) {
                  all_fdiv = 0; break;
                }
              }
            }
            if (all_fdiv) {
              f->v[v->b].imm = recip_bits;
              for (unsigned j = v->b + 1; j < b->end; j++) {
                AirValue *u = &f->v[j];
                if (u->op == AIR_FDIV && u->b == v->b) u->op = AIR_FMUL;
              }
              continue;
            }
          }
        }
      }
      if (arity == 2 && !air_is_float_type(v->type)) {
        if (v->a == v->b && !air_is_float_type(a->type)) {
          if (v->op == AIR_AND || v->op == AIR_OR) {
            source[i] = v->a;
            continue;
          }
          if (v->op == AIR_SUB || v->op == AIR_XOR || v->op == AIR_ICMP) {
            v->imm = v->op == AIR_ICMP
                         ? air_fold_icmp((AirCc)v->aux, 0, 0) : 0;
            v->op = AIR_IMM;
            v->flags = 0;
            continue;
          }
        }
        if (rhs->op == AIR_IMM) {
          if (air_is_identity_rhs(v->op, v->type, rhs->imm)) {
            source[i] = v->a;
            continue;
          }
          if (air_is_zero_rhs(v->op, rhs->imm)) {
            v->op = AIR_IMM;
            v->imm = 0;
            v->flags = 0;
            continue;
          }
        }
        if (a->op == AIR_IMM && rhs->op == AIR_IMM) {
          if (v->op == AIR_ADD || v->op == AIR_SUB || v->op == AIR_MUL ||
              v->op == AIR_AND || v->op == AIR_OR || v->op == AIR_XOR ||
              v->op == AIR_SHL || v->op == AIR_SHR || v->op == AIR_SAR) {
            unsigned vw = air_int_width(v->type);
            uint64_t folded = 0;
            if (vw && air_eval_bin_width(v->op, vw, a->imm, rhs->imm, 0, &folded)) {
              v->imm = folded;
              v->op = AIR_IMM;
              v->flags = 0;
              continue;
            }
          }
          if (v->op == AIR_ICMP) {
            unsigned cw = air_int_width(a->type);
            if (cw && cw == air_int_width(rhs->type)) {
              v->imm = air_eval_icmp_width((AirCc)v->aux, cw, a->imm, rhs->imm);
              v->op = AIR_IMM;
              v->flags = 0;
              continue;
            }
          }
        }

      }
      /* Unified register-SSA vector lane canonicalization (shares scalar
       * algebraic rules via air_lane_op_to_scalar & air_vec_splat_imm). */
      if ((v->op == AIR_V128_LANE_RR || v->op == AIR_SVEC_LANE) &&
          v->type == AIR_SVEC) {
        unsigned lane = (unsigned)v->aux;
        uint64_t la = 0, lb = 0;
        unsigned lba = 0, lbb = 0;
        int ha = air_vec_splat_imm(f, v->a, &la, &lba);
        int hb = air_vec_splat_imm(f, v->b, &lb, &lbb);
        if (air_lane_op_commutes(lane) && ha && !hb) {
          unsigned tmp = v->a; v->a = v->b; v->b = tmp;
          a = &f->v[v->a]; rhs = &f->v[v->b];
          int ht = ha; ha = hb; hb = ht;
          uint64_t lt = la; la = lb; lb = lt;
          unsigned bt = lba; lba = lbb; lbb = bt;
        }
        if (v->a == v->b &&
            (lane == AIR_LANE_AND || lane == AIR_LANE_OR ||
             lane == AIR_LANE_MIN_S || lane == AIR_LANE_MIN_U ||
             lane == AIR_LANE_MAX_S || lane == AIR_LANE_MAX_U)) {
          source[i] = v->a;
          continue;
        }
        AirOp sop = air_lane_op_to_scalar(lane);
        if (hb && sop != AIR_NOP && !air_lane_op_is_fp(lane)) {
          unsigned expected_lb = v->op == AIR_SVEC_LANE
                                     ? air_svec_elem_bytes((AirType)v->imm) * 8u
                                     : (unsigned)v->imm * 8u;
          if (lbb == expected_lb) {
            AirType lane_ty = air_simd_elem_from_width(lbb / 8u, 0, 0);
            if (air_is_identity_rhs(sop, lane_ty, lb)) {
              source[i] = v->a;
              continue;
            }
            if (air_is_zero_rhs(sop, lb)) {
              source[i] = v->b; /* v & splat(0) or v * splat(0) -> splat(0) */
              continue;
            }
            uint64_t folded = 0;
            if (ha && lba == expected_lb &&
                air_eval_bin_width(sop, expected_lb, la, lb, 1, &folded)) {
              if (folded == la) { source[i] = v->a; continue; }
              if (folded == lb) { source[i] = v->b; continue; }
            }
          }
        }
      }
      /* Run the extra patterns only on survivors of the cheap identities.
         No need to rerun local folding: downstream users see the new form. */
      if (AIR_ENABLE_LOCAL_COMBINE &&
          (v->op==AIR_SELECT ||
           (arity==2 && air_local_candidate(v->op,a->op,rhs->op)))) {
        source[i]=air_local_combine(f,b,&local,i);
        /* Keep a shared compare materialized for other users. Only the new
         * private boolean needs the same shape as source-authored !cmp. */
        if(source[i]==i && v->op==AIR_ZERO && !air_is_float_type(v->type) &&
           f->v[v->a].op==AIR_ICMP && air_local_only_user(&local,f,b,v->a,i))
          air_canonical_zero_icmp(f,&local,v);
      }
      if (allow_frame_reload && source[i] == i) {
        AirOp cop = v->op;
        int cse_arity = 0, cse_comm = 0;
        switch (cop) {
        case AIR_NEG: case AIR_BNOT: case AIR_ZERO: case AIR_SEXT:
        case AIR_ZEXT: case AIR_FNEG: case AIR_FABS: case AIR_BITCAST_I2F:
        case AIR_BITCAST_F2I: case AIR_I2F: case AIR_U2F: case AIR_FCONVERT:
        case AIR_V128_SPLAT_RR: case AIR_SVEC_SPLAT:
          cse_arity = 1;
          break;
        case AIR_ADD: case AIR_MUL: case AIR_AND: case AIR_OR: case AIR_XOR:
        case AIR_FADD: case AIR_FMUL:
          cse_arity = 2; cse_comm = 1;
          break;
        case AIR_ICMP:
        case AIR_V128_LANE_RR:
        case AIR_SVEC_LANE:
          cse_arity = 2;
          cse_comm = air_op_commutes(cop, v->aux);
          break;
        case AIR_SUB: case AIR_SHL: case AIR_SHR: case AIR_SAR:
        case AIR_FCMP: case AIR_FSUB:
          cse_arity = 2;
          break;
        default:
          break;
        }
        if (cse_arity) {
          unsigned oa = v->a;
          unsigned ob = cse_arity == 2 ? v->b : 0u;
          if (cse_comm && oa > ob) { unsigned t = oa; oa = ob; ob = t; }
          uint32_t h = (uint32_t)cop * 2654435761u ^
                       (uint32_t)v->type * 2246822519u ^
                       (uint32_t)v->aux * 3266489917u ^
                       (uint32_t)v->vec_bytes * 1597334677u ^
                       (uint32_t)v->imm * 2869860233u ^
                       oa * 668265263u ^ ob * 374761393u;
          h ^= h >> 16;
          unsigned hit = UINT32_MAX;
          for (unsigned probe = 0; probe < 4u; probe++) {
            unsigned slot = (h + probe) & AIR_CSE_MASK;
            if (cse_gen[slot] != cse_epoch) {
              cse_gen[slot] = cse_epoch;
              cse_id[slot] = i;
              break;
            }
            unsigned cand = cse_id[slot];
            const AirValue *cv = &f->v[cand];
            if (cv->op == cop && cv->type == v->type && cv->aux == v->aux &&
                cv->vec_bytes == v->vec_bytes && cv->imm == v->imm) {
              unsigned ca = cv->a;
              unsigned cb = cse_arity == 2 ? cv->b : 0u;
              if (cse_comm && ca > cb) { unsigned t = ca; ca = cb; cb = t; }
              if (ca == oa && cb == ob) { hit = cand; break; }
            }
          }
          if (hit != UINT32_MAX) {
            source[i] = hit;
            v->op = AIR_COPY;
            v->a = hit;
            v->flags = 0;
            air_local_new_use(&local, hit);
          }
        }
      }
    }

    exit_var[k] = UINT32_MAX;
    if (f->nb > 1 && block_last_vset != UINT32_MAX) {
      const AirValue *sv = &f->v[block_last_vset];
      const AirValue *rv = &f->v[sv->a];
      if (air_cfg_plain_imm(rv) && !air_is_float_type(rv->type)) {
        exit_var[k] = (unsigned)sv->imm;
        exit_imm[k] = rv->imm;
      }
    }

    if (air_exit_has_value(b->exit)) {
      b->result = source[b->result];
      const AirValue *r = &f->v[b->result];
      if (b->exit == AIR_SWITCH && air_cfg_plain_imm(r)) {
        b->target = air_switch_find(f, &f->switches[b->target], r->imm);
        b->exit = AIR_JMP;
        b->result = 0;
      } else if (b->exit == AIR_JNZ && air_cfg_plain_imm(r) && !air_is_float_type(r->type)) {
        unsigned dst = r->imm ? b->target : air_jnz_false(b, k);
        b->exit = dst != k + 1 ? AIR_JMP : AIR_NEXT;
        b->target = b->exit == AIR_NEXT ? 0 : dst;
        b->result = 0;
        air_block_clear_jnz_false(b);
      } else if (b->exit == AIR_JMPI && r->op == AIR_LADDR) {
        /* The only address a computed jump can name here is a block label,
         * so the edge is direct. Other JMPI forms stay opaque. */
        b->target = (unsigned)r->aux;
        b->exit = AIR_JMP;
        b->result = 0;
      }
    }

    if (!slot_diamond && air_slot_diamond_shape(f, k)) slot_diamond = 1;
    opaque_edges |= b->exit == AIR_JMPI;
    if (!edge_candidate && !opaque_edges && f->nvars && b->exit == AIR_JNZ) {
      unsigned ft = air_jnz_false(b, k);
      int bwd = AIR_EXPERIMENTAL_BACKWARD_LAYOUT_TEST && f->is_aot &&
                (f->x64_opt_flags & AIR_X64_OPT_GLOBAL_REGALLOC);
      if (((ft > k || bwd) && f->block[ft].exit == AIR_JNZ) ||
          ((b->target > k || bwd) && f->block[b->target].exit == AIR_JNZ)) {
        AirEdgeTest test;
        edge_candidate = air_edge_test(f, b, &test);
      }
    }
    air_liveness_block(f, alloc, b);
  }
  /* A GNU returns-twice receiver starts inside a raw block after arbitrary
     intervening blocks and calls. Do not reuse interblock edge facts or
     alias memory homes on the assumption every edge is an ordinary jump. */
  if (f->x64_gnu_setjmp) {
    air_optimizer_scratch_dispose(&temporary);
    return 1;
  }
  if (f->x64_opt_flags & AIR_X64_OPT_LOCAL_SLOTS)
    (void)air_promote_block_local_slots(f, alloc);
  if (edge_candidate && !opaque_edges) {
    for (unsigned i = 0; i < f->nv; i++) {
      if (f->v[i].op != AIR_LADDR) continue;
      opaque_edges = 1;
      break;
    }
    if (!opaque_edges) air_fold_edge_branches(f, alloc, source);
  }
  if (slot_diamond) air_convert_slot_diamonds(f, alloc, source, exit_var);
  if (f->nb > 1)
    air_thread_jumps(f, alloc, exit_var, exit_imm, source);
  if (air_coalesce_slot_copies(f, alloc)) {
    air_prune_unread_slot_writes(f, alloc);
    for (unsigned k = 0; k < f->nb; k++) exit_var[k] = UINT32_MAX;
    air_thread_jumps(f, alloc, exit_var, exit_imm, source);
  }
  if (f->nvars && f->nvars <= AIR_PRUNE_MAX_SLOTS && f->nb <= 256 && f->nv <= 4096 &&
      !f->nasms && !f->npins && !f->bc_fail_fn && !f->is_vararg)
    air_prune_unread_slot_writes(f, alloc);
  if (f->nb > 1)
    air_merge_single_pred_blocks(f, alloc, source);
  if (air_convert_ret_diamonds(f, alloc)) {
    (void)air_compact_blocks(f, alloc, 64, 1);
    air_optimizer_scratch_dispose(&temporary);
    return air_optimize_target_scratch(f, alloc, allow_frame_reload, scratch);
  }
  (void)air_compact_blocks(f,alloc,64,1);
  air_optimizer_scratch_dispose(&temporary);
  return 1;
}

static inline int air_optimize_target(AirFunction *f, AirAllocation *alloc,
                                      int allow_frame_reload) {
  return air_optimize_target_scratch(f,alloc,allow_frame_reload,NULL);
}

static inline int air_optimize(AirFunction *f, AirAllocation *alloc) {
  return air_optimize_target(f,alloc,1);
}

enum { AIR_FRAME_FOLDED = -2, AIR_CMP_SELECT_FUSED = -5 };

#include "masked_branch.h"

/* Sink a single-use comparison to an integer select, without mutating AIR
 * or allocating a use-count table. The small window also limits added live
 * ranges. Check even dead intervening ops: an earlier matched select could
 * have sunk one of their operands and made it live at a new position. */
static inline void air_try_fuse_integer_select(const AirFunction *f,
                                               AirAllocation *a, unsigned i) {
  const AirValue *v = &f->v[i], *cmp = &f->v[v->a];
  if (cmp->op != AIR_ICMP || i - v->a > 64 || a->last[v->a] != i + 1 ||
      (a->uses && a->uses[v->a] != 1) ||
      v->b == v->a || v->c == v->a ||
      air_is_float_type(v->type) || air_is_float_type(cmp->type) ||
      air_is_float_type(f->v[v->b].type) || air_is_float_type(f->v[v->c].type) ||
      air_is_float_type(f->v[cmp->a].type) || air_is_float_type(f->v[cmp->b].type))
    return;
  /* Bound the fusion window by live intervening ops (not dead NOP/COPY slots
   * left by if-conversion) so added live ranges stay bounded while allowing
   * chained return-diamond comparators to fuse ICMP -> SELECT cleanly. */
  if (v->a + 1u < i) {
    unsigned live_gap = 0;
    for (unsigned j = v->a + 1; j < i; j++) {
      const AirValue *u = &f->v[j];
      if (u->op == AIR_CALL || u->op == AIR_RAW_ASM || u->op == AIR_X64_PAUSE || u->op == AIR_FENCE || u->op == AIR_BOUNDS_CHECK)
        return;
      int n = air_mode_arity(u->op, u->aux);
      if ((n >= 1 && u->a == v->a) || (n >= 2 && u->b == v->a) ||
          (n == 3 && u->c == v->a)) return;
      if (a->last[j] && u->op != AIR_NOP && u->op != AIR_IMM) {
        if (++live_gap > 12) return;
      }
    }
  }
  a->last[v->a] = 0;
  if (a->uses) a->uses[v->a] = 0;
  a->spill[v->a] = AIR_CMP_SELECT_FUSED;
  air_mark_use(a, cmp->a, i + 1);
  air_mark_use(a, cmp->b, i + 1);
}

/* A frame address used only as a memory base needs no materialized SSA value.
 * Native backends also discover compare-select pairs in this existing walk. */
static void air_plan_native_operands(const AirFunction *f, AirAllocation *a,
                                      int fuse_selects) {
  for (unsigned i = 0; i < f->nv; i++)
    a->spill[i] = f->v[i].op == AIR_FRAME_ADDR ? AIR_FRAME_FOLDED : -1;
  for (unsigned i = 0; i < f->nv; i++) {
    if (!a->last[i]) continue;
    const AirValue *v = &f->v[i];
    int n = air_mode_arity(v->op, v->aux);
    if (n >= 1 && v->op != AIR_LOAD && v->op != AIR_STORE) a->spill[v->a] = -1;
    if (n >= 2) a->spill[v->b] = -1;
    if (n == 3) a->spill[v->c] = -1;
    if (fuse_selects && v->op == AIR_SELECT)
      air_try_fuse_integer_select(f, a, i);
    if (v->op == AIR_CALL) {
      const AirCall *c = &f->calls[v->aux];
      if (!c->is_short) a->spill[v->a] = -1;
      if (c->has_vargc_val) a->spill[c->vargc_val] = -1;
      for (unsigned j = 0; j < c->nargs; j++)
        a->spill[f->call_args[c->arg_start + j].val] = -1;
    }
  }
  for (unsigned k = 0; k < f->nb; k++) {
    const AirBlock *b = &f->block[k];
    if (air_exit_has_value(b->exit))
      a->spill[b->result] = -1;
  }
}

static inline void air_fold_frame_addresses(const AirFunction *f, AirAllocation *a) {
  air_plan_native_operands(f, a, 0);
}

/* Caller must run air_plan_native_operands first. */
static inline int air_native_frame_address_escapes(const AirFunction *f,
                                                    const AirAllocation *a,
                                                    unsigned id) {
  return f->v[id].op == AIR_FRAME_ADDR && a->spill[id] != AIR_FRAME_FOLDED;
}

typedef struct {
  int64_t offset;
  int fp;
} AirScalarFrameSlot;

/* Find full-width, disjoint frame slots when no address derived from this
 * frame escapes. A call may change arbitrary memory, but it has no pointer
 * to these slots. Inline asm, pinned registers and bounds-check slow paths
 * can expose frame state outside this analysis. */
static inline unsigned air_collect_scalar_frame_slots(
    const AirFunction *f, const AirAllocation *a, AirScalarFrameSlot *slots,
    unsigned capacity, int include_arg_homes) {
  if (f->nasms || f->npins || f->bc_fail_fn) return 0;
  unsigned count = 0;
  for (unsigned i = 0; i < f->nv; i++) {
    if (!a->last[i]) continue;
    const AirValue *v = &f->v[i];
    if (air_native_frame_address_escapes(f, a, i)) return 0;
    if (!air_is_scalar_memory(v->op)) continue;
    if (air_mem_is_volatile(v) || air_mem_has_unknown_mode(v)) return 0;
    const AirValue *address = &f->v[v->a];
    if (address->op != AIR_FRAME_ADDR) continue;
    int64_t offset = (int64_t)address->imm;
    int local = offset < 0 && offset >= -(int64_t)f->frame_size;
    int arg_home = include_arg_homes && offset >= 16 && offset <= f->neg_span;
    if ((v->aux & 15) != 8 || (offset & 7) || !(local || arg_home)) return 0;
    unsigned slot = 0;
    while (slot < count && slots[slot].offset != offset) slot++;
    if (slot != count) {
      slots[slot].fp &= v->type == AIR_F64;
      continue;
    }
    if (count == capacity) return 0;
    slots[count++] = (AirScalarFrameSlot){offset, v->type == AIR_F64};
  }
  return count;
}

/* Partial scalar frame-slot collector: like air_collect_scalar_frame_slots,
 * fails closed if any AIR_FRAME_ADDR escapes pointer arithmetic or calls, but
 * does NOT abort the whole function when one slot uses sub-word (e.g. U8 or
 * z.i32[1]) or vector accesses. Every returned 8-byte aligned slot [S, S+8)
 * is provably disjoint from all other frame accesses in the function. */
static inline unsigned air_collect_partial_scalar_frame_slots(
    const AirFunction *f, const AirAllocation *a, AirScalarFrameSlot *slots,
    unsigned capacity, int include_arg_homes, int *all_covered_out) {
  if (all_covered_out) *all_covered_out = 0;
  if (!air_function_asm_memory_transparent(f) || f->npins || f->bc_fail_fn) return 0;
  typedef struct { int64_t lo, hi; uint8_t ok8, is_f64; } FrameSpan;
  FrameSpan spans[256];
  unsigned nspans = 0;
  int all_cov = 1;
  for (unsigned i = 0; i < f->nv; i++) {
    if (!a->last[i]) continue;
    const AirValue *v = &f->v[i];
    if (air_native_frame_address_escapes(f, a, i)) return 0;
    if (air_is_scalar_memory(v->op)) {
      const AirValue *address = &f->v[v->a];
      if (address->op != AIR_FRAME_ADDR) continue;
      int64_t off = (int64_t)address->imm;
      unsigned w = (unsigned)(v->aux & 15u);
      if (!w) w = 8u;
      int local = off < 0 && off >= -(int64_t)f->frame_size;
      int arg_home = include_arg_homes && off >= 16 && off <= f->neg_span;
      int is_f32 = (v->type == AIR_F32) ||
                   (v->op == AIR_STORE && f->v[v->b].type == AIR_F32);
      int is_f64 = (v->op == AIR_LOAD) ? (v->type == AIR_F64)
                                       : (f->v[v->b].type == AIR_F64);
      int ok8 = !air_mem_is_volatile(v) && !air_mem_has_unknown_mode(v) &&
                w == 8u && (off & 7) == 0 && (local || arg_home) && !is_f32;
      if (!ok8) all_cov = 0;
      int64_t hi = off + (int64_t)w;
      unsigned dup = nspans;
      for (unsigned s = 0; s < nspans; s++) {
        if (spans[s].lo == off && spans[s].hi == hi && spans[s].ok8 == (uint8_t)ok8) {
          dup = s;
          break;
        }
      }
      if (dup < nspans) {
        spans[dup].is_f64 &= (uint8_t)is_f64;
      } else {
        if (nspans >= 256u) return 0;
        spans[nspans++] = (FrameSpan){off, hi, (uint8_t)ok8, (uint8_t)is_f64};
      }
    } else if (v->op != AIR_FRAME_ADDR) {
      unsigned ar = air_mode_arity(v->op, v->aux);
      for (unsigned k = 0; k < ar; k++) {
        unsigned opnd = k == 0 ? v->a : k == 1 ? v->b : v->c;
        if (f->v[opnd].op == AIR_FRAME_ADDR) {
          int64_t off = (int64_t)f->v[opnd].imm;
          int64_t span = 16;
          if ((v->op == AIR_MEMORY))
            span = (int64_t)(v->imm ? v->imm : 16);
          all_cov = 0;
          int64_t hi = off + span;
          unsigned dup = nspans;
          for (unsigned s = 0; s < nspans; s++) {
            if (spans[s].lo == off && spans[s].hi == hi && spans[s].ok8 == 0) {
              dup = s;
              break;
            }
          }
          if (dup == nspans) {
            if (nspans >= 256u) return 0;
            spans[nspans++] = (FrameSpan){off, hi, 0, 0};
          }
        }
      }
    }
  }
  unsigned count = 0;
  for (unsigned i = 0; i < nspans; i++) {
    if (!spans[i].ok8) continue;
    int64_t off = spans[i].lo;
    unsigned slot = 0;
    while (slot < count && slots[slot].offset != off) slot++;
    if (slot != count) continue;
    int disjoint = 1;
    uint8_t fp = 1;
    for (unsigned j = 0; j < nspans; j++) {
      if (spans[j].lo < off + 8 && spans[j].hi > off) {
        if (!spans[j].ok8 || spans[j].lo != off || spans[j].hi != off + 8) {
          disjoint = 0;
          break;
        }
        fp &= spans[j].is_f64;
      }
    }
    if (!disjoint) { all_cov = 0; continue; }
    if (count == capacity) { all_cov = 0; break; }
    slots[count++] = (AirScalarFrameSlot){off, fp};
  }
  if (all_covered_out) *all_covered_out = all_cov && count > 0;
  return count;
}

/* Promote disjoint, non-escaping, uniform-type 8-byte local frame slots into
 * AIR_VGET / AIR_VSET variables in place. Running this before counted-loop
 * VPlan vectorization and bounded unrolling exposes HolyC/C local induction
 * variables and array base pointers that were lowered to frame homes.
 * Requires heap-owned f->vars (f->varcap >= f->nvars or f->nvars == 0).
 * Returns the number of promoted frame slots (0 if unchanged). */
static inline unsigned air_promote_scalar_frame_slots(AirFunction *f) {
  if (!f || !f->frame_size || f->has_setjmp || f->npins || f->bc_fail_fn ||
      f->is_vararg || !f->nv || f->nv > AIR_MAX_VALUES || !f->nb ||
      !air_function_asm_memory_transparent(f))
    return 0;
  if (f->nvars && f->varcap < f->nvars) return 0;

  AirAllocation a = {0};
  a.last = (unsigned *)calloc(f->nv, sizeof *a.last);
  a.spill = (int *)calloc(f->nv, sizeof *a.spill);
  if (!a.last || !a.spill) {
    free(a.last); free(a.spill);
    return 0;
  }
  for (unsigned k = 0; k < f->nb; k++)
    air_liveness_block(f, &a, &f->block[k]);
  air_fold_frame_addresses(f, &a);

  AirScalarFrameSlot fslots[64];
  int all_cov = 0;
  unsigned cnt = air_collect_partial_scalar_frame_slots(f, &a, fslots, 64, 0, &all_cov);
  if (!cnt) {
    free(a.last); free(a.spill);
    return 0;
  }

  /* Ensure every promoted slot has uniform 64-bit integer or F64 type and at
   * least one load and one store (avoid touching uninitialized read-only homes). */
  uint8_t seen_i64[64] = {0}, seen_f64[64] = {0}, seen_store[64] = {0};
  for (unsigned i = 0; i < f->nv; i++) {
    if (!a.last[i]) continue;
    const AirValue *v = &f->v[i];
    if ((v->op == AIR_LOAD || v->op == AIR_STORE) &&
        f->v[v->a].op == AIR_FRAME_ADDR) {
      int64_t off = (int64_t)f->v[v->a].imm;
      int fs = -1;
      for (unsigned s = 0; s < cnt; s++)
        if (fslots[s].offset == off) { fs = (int)s; break; }
      if (fs < 0) continue;
      if (v->op == AIR_STORE) seen_store[fs] = 1;
      AirType ty = (v->op == AIR_LOAD) ? v->type : f->v[v->b].type;
      if (ty == AIR_F64) seen_f64[fs] = 1;
      else if (ty == AIR_I64 || ty == AIR_U64) seen_i64[fs] = 1;
      else { seen_i64[fs] = 1; seen_f64[fs] = 1; }
    }
  }
  unsigned clean = 0;
  for (unsigned s = 0; s < cnt; s++) {
    if (seen_store[s] && (seen_i64[s] ^ seen_f64[s])) {
      fslots[clean] = fslots[s];
      fslots[clean].fp = seen_f64[s];
      clean++;
    }
  }
  cnt = clean;
  if (!cnt) {
    free(a.last); free(a.spill);
    return 0;
  }

  unsigned need = f->nvars + cnt;
  if (need > f->varcap) {
    unsigned ncap = f->varcap ? f->varcap * 2u : 32u;
    while (ncap < need) ncap *= 2u;
    AirVar *nv = (AirVar *)realloc(f->vars, (size_t)ncap * sizeof *nv);
    if (!nv) {
      free(a.last); free(a.spill);
      return 0;
    }
    f->vars = nv;
    f->varcap = ncap;
  }
  unsigned base_var = f->nvars;
  for (unsigned s = 0; s < cnt; s++)
    f->vars[base_var + s] = (AirVar){.type = fslots[s].fp ? AIR_F64 : AIR_I64, .uses = 0};
  f->nvars = need;

  for (unsigned i = 0; i < f->nv; i++) {
    if (!a.last[i]) continue;
    AirValue *v = &f->v[i];
    if ((v->op == AIR_LOAD || v->op == AIR_STORE) &&
        f->v[v->a].op == AIR_FRAME_ADDR) {
      int64_t off = (int64_t)f->v[v->a].imm;
      int fs = -1;
      for (unsigned s = 0; s < cnt; s++)
        if (fslots[s].offset == off) { fs = (int)s; break; }
      if (fs < 0) continue;
      unsigned vid = base_var + (unsigned)fs;
      f->vars[vid].uses++;
      if (v->op == AIR_LOAD) {
        AirType orig_ty = v->type;
        v->op = AIR_VGET;
        v->a = 0; v->b = 0; v->c = 0; v->aux = 0;
        v->imm = vid;
        v->type = fslots[fs].fp ? AIR_F64 : (orig_ty == AIR_U64 ? AIR_U64 : AIR_I64);
      } else {
        v->op = AIR_VSET;
        v->a = v->b; v->b = 0; v->c = 0; v->aux = 0;
        v->imm = vid;
        v->type = f->v[v->a].type;
      }
    }
  }
  /* If every live consumer of AIR_FRAME_ADDR was promoted (and no inline asm,
   * extra frame, aggregate sret, or dynamic stack allocation needs the frame),
   * drop dead AIR_FRAME_ADDR ops and clear frame_size + neg_span so call-free
   * leaves stay frameless and eligible for caller-saved leaf var homes. */
  if (!f->nasms && !f->extra_frame) {
    int frame_live = 0;
    for (unsigned i = 0; i < f->nv && !frame_live; i++) {
      const AirValue *v = &f->v[i];
      if (v->op == AIR_STACK_ALLOC || v->op == AIR_STACK_SAVE ||
          v->op == AIR_STACK_RESTORE || v->op == AIR_SYSV_VA_START ||
          v->op == AIR_WASM_TRY || v->op == AIR_WASM_LONGJMP) {
        frame_live = 1;
        break;
      }
      int ar = air_mode_arity(v->op, v->aux);
      if (ar >= 1 && f->v[v->a].op == AIR_FRAME_ADDR) frame_live = 1;
      if (ar >= 2 && f->v[v->b].op == AIR_FRAME_ADDR) frame_live = 1;
      if (ar == 3 && f->v[v->c].op == AIR_FRAME_ADDR) frame_live = 1;
      if (v->op == AIR_CALL && f->calls && v->aux >= 0 && (unsigned)v->aux < f->ncalls) {
        const AirCall *c = &f->calls[v->aux];
        if (c->sysv_ret_abi) frame_live = 1;
        if (!c->is_short && f->v[v->a].op == AIR_FRAME_ADDR) frame_live = 1;
        for (unsigned j = 0; j < c->nargs && !frame_live; j++)
          if (f->v[f->call_args[c->arg_start + j].val].op == AIR_FRAME_ADDR)
            frame_live = 1;
      }
    }
    for (unsigned k = 0; k < f->nb && !frame_live; k++) {
      const AirBlock *b = &f->block[k];
      if (air_exit_has_value(b->exit) && f->v[b->result].op == AIR_FRAME_ADDR)
        frame_live = 1;
    }
    if (!frame_live) {
      for (unsigned i = 0; i < f->nv; i++) {
        if (f->v[i].op == AIR_FRAME_ADDR)
          f->v[i] = (AirValue){.op = AIR_NOP, .type = AIR_I64, .line = f->v[i].line};
      }
      f->frame_size = 0;
      f->neg_span = 0;
    }
  }
  free(a.last); free(a.spill);
  return cnt;
}
