/* Target legalization for unified SSA AirFunction:
 *   1. air_ssa_lower_cisc_ops(): lowers multi-result & CISC semantic ops
 *      (ADDC, SUBB, MULWIDE, DIVREM, ABS, MIN, MAX, ANDN, ROT, FIELD, TRUNC,
 *      TEST, CMP3, ADDR_INDEX, MEM.copy_forward, MEM.compare_lex, MEMLOGIC,
 *      FENCE, CAS+RESULT, indexed LOAD/STORE) into primitives for targets
 *      that do not directly emit them, while preserving native ops on targets
 *      that do (e.g. s390x MVC/CLC/NC/OC/XC, x64 indexed addressing).
 *   2. air_ssa_expand_edges(): expands direct SSA AIR_PHI + edge tuples into
 *      parallel copies (breaking swap cycles and splitting duplicate/critical
 *      edges with unequal tuples) for backends that do not consume SSA
 *      directly (non-AX backends). */
#pragma once
#include "ssa_edit.h"
#include "air.h"
#include <stdlib.h>
#include <string.h>

static inline uint32_t air_ssa_buf_push(AirValue **buf, uint32_t *len,
                                        uint32_t *cap, int *oom, AirValue val) {
  if (*oom || *len >= AIR_MAX_VALUES) { *oom = 1; return 0u; }
  if (*len >= *cap) {
    uint32_t nc = *cap ? *cap * 2u : 64u;
    AirValue *p = (AirValue *)realloc(*buf, (size_t)nc * sizeof *p);
    if (!p) { *oom = 1; return 0u; }
    *buf = p;
    *cap = nc;
  }
  uint32_t id = (*len)++;
  (*buf)[id] = val;
  return id;
}

/* A dominator can be stored after its users. Keep unresolved inputs
 * outside the emitted ID domain until all expanded definitions exist. */
static inline uint32_t air_ssa_lower_input(const uint32_t *map, uint32_t n,
                                            uint32_t id, int *pending) {
  if (id >= n) return id;
  if (map[id] != AIR_SSA_NONE) return map[id];
  *pending = 1;
  return AIR_MAX_VALUES + id;
}

static inline int air_ssa_lower_fixups(const AirFunction *f, AirValue *rows, uint32_t count,
                                        uint32_t *map) {
  /* Identity address operations may have forwarded a later definition. */
  for (uint32_t i = f->nv; i-- > 0;) {
    if (map[i] < AIR_MAX_VALUES) continue;
    uint32_t src = map[i] - AIR_MAX_VALUES;
    if (src >= f->nv || map[src] >= count) return 0;
    map[i] = map[src];
  }
  for (uint32_t i = 0; i < count; i++) {
    AirValue *v = &rows[i];
    int ar = air_val_inline_arity(v);
    if (v->op == AIR_CALL && (unsigned)v->aux < f->ncalls && !f->calls[v->aux].is_short)
      ar = 1;
    uint32_t *slot[] = {&v->a, &v->b, &v->c};
    for (int j = 0; j < ar; j++) {
      if (*slot[j] < AIR_MAX_VALUES) continue;
      uint32_t src = *slot[j] - AIR_MAX_VALUES;
      if (src >= f->nv || map[src] >= count) return 0;
      *slot[j] = map[src];
    }
  }
  return 1;
}

static inline int air_ssa_needs_cisc_lowering(const AirFunction *f) {
  for (uint32_t i = 0; i < f->nv; i++) {
    const AirValue *v = &f->v[i];
    if (v->op >= AIR_RESULT || (v->form != 0 && v->op != AIR_IMM) ||
        air_memory_is(v->op, v->aux, AIR_MEM_COPY_FORWARD) ||
        air_memory_is(v->op, v->aux, AIR_MEM_COMPARE_LEX)) return 1;
  }
  return 0;
}

static inline int air_ssa_lower_cisc_ops(AirTarget target, AirFunction *f) {
  if (!f || !f->nb || !f->block || !f->nv || !f->v || !air_ssa_needs_cisc_lowering(f))
    return 1;

  int is_s390x = (target == AIR_TARGET_S390X);
  /* Build in AirBlockStore-style flat rebuild preserving SSA param_start & edge_args. */
  uint32_t old_nv = f->nv;
  uint32_t cap = old_nv * 4u + 64u;
  AirValue *nv = (AirValue *)calloc(cap, sizeof *nv);
  uint32_t *vmap = (uint32_t *)malloc((size_t)old_nv * sizeof(uint32_t));
  /* Extra result IDs for multi-result producers (indexed by old producer ID). */
  uint32_t *res1 = (uint32_t *)malloc((size_t)old_nv * sizeof(uint32_t));
  AirBlock *nb = NULL;
  if (!nv || !vmap || !res1) {
    free(nv); free(vmap); free(res1);
    return 0;
  }
  for (uint32_t i = 0; i < old_nv; i++) { vmap[i] = AIR_SSA_NONE; res1[i] = AIR_SSA_NONE; }

  uint32_t cur = 0;
  int oom = 0, pending = 0;
#define LOWER_EMIT(val_expr) air_ssa_buf_push(&nv, &cur, &cap, &oom, (val_expr))

  nb = (AirBlock *)malloc((size_t)f->nb * sizeof *nb);
  if (!nb) goto fail;
  memcpy(nb, f->block, (size_t)f->nb * sizeof *nb);

  for (uint32_t k = 0; k < f->nb; k++) {
    const AirBlock *ob = &f->block[k];
    uint32_t old_ps = air_block_param_start(ob);
    uint32_t new_ps = cur;
    for (uint32_t i = old_ps; i < ob->start; i++) {
      vmap[i] = LOWER_EMIT(f->v[i]);
    }
    uint32_t new_start = cur;
    for (uint32_t i = ob->start; i < ob->end; i++) {
      AirValue v = f->v[i];
      if (v.op == AIR_NOP) { vmap[i] = LOWER_EMIT(v); continue; }
      int ln = v.line;
      AirType ty = v.type;
      unsigned wbits = air_int_width(ty);
      if (!wbits) wbits = 64u;
      AirType uty = (wbits == 32u) ? AIR_U32 : AIR_U64;

      if (v.op == AIR_RESULT) {
        if (v.a < old_nv && res1[v.a] != AIR_SSA_NONE && v.aux == 1) {
          vmap[i] = res1[v.a];
          continue;
        }
        goto fail;
      }

      int arity = air_val_inline_arity(&v);
      if (v.op == AIR_CALL && (unsigned)v.aux < f->ncalls && !f->calls[v.aux].is_short)
        arity = 1;
      uint32_t ma = arity >= 1 ? air_ssa_lower_input(vmap, old_nv, v.a, &pending) : v.a;
      uint32_t mb = arity >= 2 ? air_ssa_lower_input(vmap, old_nv, v.b, &pending) : v.b;
      uint32_t mc = arity >= 3 ? air_ssa_lower_input(vmap, old_nv, v.c, &pending) : v.c;

      /* Indexed / base+disp LOAD or STORE -> explicit address calculation + flat LOAD/STORE. */
      if ((v.op == AIR_LOAD || v.op == AIR_STORE) &&
          (air_form_kind(v.form) == AIR_FORM_BASE_DISP ||
           air_form_kind(v.form) == AIR_FORM_INDEXED)) {
        uint32_t addr = ma;
        if (air_form_kind(v.form) == AIR_FORM_INDEXED && air_form_has_index(v.form)) {
          uint32_t idx = mb;
          AirIdxExt ext = air_form_idx_ext(v.form);
          if (ext == AIR_IDX_EXT_ZEXT32)
            idx = LOWER_EMIT(((AirValue){.op = AIR_ZEXT, .type = AIR_U64, .a = idx, .aux = 4, .line = ln}));
          else if (ext == AIR_IDX_EXT_SEXT32)
            idx = LOWER_EMIT(((AirValue){.op = AIR_SEXT, .type = AIR_I64, .a = idx, .aux = 4, .line = ln}));
          else if (ext == AIR_IDX_EXT_ZEXT16)
            idx = LOWER_EMIT(((AirValue){.op = AIR_ZEXT, .type = AIR_U64, .a = idx, .aux = 2, .line = ln}));
          unsigned sc = air_form_scale_log2(v.form);
          if (sc) {
            uint32_t sh = LOWER_EMIT(((AirValue){.op = AIR_IMM, .type = AIR_U64, .imm = sc, .line = ln}));
            idx = LOWER_EMIT(((AirValue){.op = AIR_SHL, .type = AIR_U64, .a = idx, .b = sh, .line = ln}));
          }
          addr = LOWER_EMIT(((AirValue){.op = AIR_ADD, .type = AIR_U64, .a = addr, .b = idx, .line = ln}));
        }
        int32_t disp = air_val_disp(&v);
        if (disp != 0) {
          uint32_t dv = LOWER_EMIT(((AirValue){.op = AIR_IMM, .type = AIR_U64,
                                               .imm = (uint64_t)(int64_t)disp, .line = ln}));
          addr = LOWER_EMIT(((AirValue){.op = AIR_ADD, .type = AIR_U64, .a = addr, .b = dv, .line = ln}));
        }
        AirValue flat = v;
        flat.form = 0;
        flat.imm = v.imm & UINT64_C(0xffffffff00000000);
        flat.a = addr;
        if (v.op == AIR_STORE) {
          flat.b = (air_form_kind(v.form) == AIR_FORM_INDEXED && air_form_has_index(v.form)) ? mc : mb;
          flat.c = 0;
        } else {
          flat.b = 0;
          flat.c = 0;
        }
        vmap[i] = LOWER_EMIT(flat);
        continue;
      }

      switch (v.op) {
      case AIR_ADDR_INDEX: {
        uint32_t addr = ma;
        if (!(air_form_kind(v.form) == AIR_FORM_BASE_DISP && !air_form_has_index(v.form))) {
          uint32_t idx = mb;
          AirIdxExt ext = air_form_idx_ext(v.form);
          if (ext == AIR_IDX_EXT_ZEXT32)
            idx = LOWER_EMIT(((AirValue){.op = AIR_ZEXT, .type = AIR_U64, .a = idx, .aux = 4, .line = ln}));
          else if (ext == AIR_IDX_EXT_SEXT32)
            idx = LOWER_EMIT(((AirValue){.op = AIR_SEXT, .type = AIR_I64, .a = idx, .aux = 4, .line = ln}));
          else if (ext == AIR_IDX_EXT_ZEXT16)
            idx = LOWER_EMIT(((AirValue){.op = AIR_ZEXT, .type = AIR_U64, .a = idx, .aux = 2, .line = ln}));
          unsigned sc = air_form_scale_log2(v.form);
          if (sc) {
            uint32_t sh = LOWER_EMIT(((AirValue){.op = AIR_IMM, .type = AIR_U64, .imm = sc, .line = ln}));
            idx = LOWER_EMIT(((AirValue){.op = AIR_SHL, .type = AIR_U64, .a = idx, .b = sh, .line = ln}));
          }
          addr = LOWER_EMIT(((AirValue){.op = AIR_ADD, .type = ty, .a = addr, .b = idx, .line = ln}));
        }
        int32_t disp = air_val_disp(&v);
        if (disp != 0) {
          uint32_t dv = LOWER_EMIT(((AirValue){.op = AIR_IMM, .type = ty,
                                               .imm = (uint64_t)(int64_t)disp, .line = ln}));
          addr = LOWER_EMIT(((AirValue){.op = AIR_ADD, .type = ty, .a = addr, .b = dv, .line = ln}));
        }
        vmap[i] = addr;
        break;
      }
      case AIR_ADDC: {
        /* sum = a + b + carry_in; cout = (a+b < a) | (sum < carry_in) */
        uint32_t s1 = LOWER_EMIT(((AirValue){.op = AIR_ADD, .type = ty, .a = ma, .b = mb, .line = ln}));
        uint32_t c1 = LOWER_EMIT(((AirValue){.op = AIR_ICMP, .type = AIR_BOOL, .a = s1, .b = ma, .aux = AIR_CC_ULT, .line = ln}));
        uint32_t s2 = LOWER_EMIT(((AirValue){.op = AIR_ADD, .type = ty, .a = s1, .b = mc, .line = ln}));
        uint32_t c2 = LOWER_EMIT(((AirValue){.op = AIR_ICMP, .type = AIR_BOOL, .a = s2, .b = s1, .aux = AIR_CC_ULT, .line = ln}));
        uint32_t co = LOWER_EMIT(((AirValue){.op = AIR_OR, .type = AIR_BOOL, .a = c1, .b = c2, .line = ln}));
        vmap[i] = s2;
        res1[i] = co;
        break;
      }
      case AIR_SUBB: {
        /* diff = a - b - borrow_in; bout = (a < b) | (s1 < borrow_in) */
        uint32_t s1 = LOWER_EMIT(((AirValue){.op = AIR_SUB, .type = ty, .a = ma, .b = mb, .line = ln}));
        uint32_t b1 = LOWER_EMIT(((AirValue){.op = AIR_ICMP, .type = AIR_BOOL, .a = ma, .b = mb, .aux = AIR_CC_ULT, .line = ln}));
        uint32_t s2 = LOWER_EMIT(((AirValue){.op = AIR_SUB, .type = ty, .a = s1, .b = mc, .line = ln}));
        uint32_t b2 = LOWER_EMIT(((AirValue){.op = AIR_ICMP, .type = AIR_BOOL, .a = s1, .b = mc, .aux = AIR_CC_ULT, .line = ln}));
        uint32_t bo = LOWER_EMIT(((AirValue){.op = AIR_OR, .type = AIR_BOOL, .a = b1, .b = b2, .line = ln}));
        vmap[i] = s2;
        res1[i] = bo;
        break;
      }
      case AIR_MULWIDE: {
        uint32_t lo = LOWER_EMIT(((AirValue){.op = AIR_MUL, .type = ty, .a = ma, .b = mb, .line = ln}));
        /* UMULHI is the high half of a 64x64 product. For narrower
         * inputs the full product fits in one widened register. */
        if (wbits == 32 || wbits == 16 || wbits == 8) {
          AirOp ext = v.mode == AIR_MODE_SIGNED ? AIR_SEXT : AIR_ZEXT;
          uint32_t x = LOWER_EMIT(((AirValue){.op=ext, .type=AIR_U64, .a=ma, .aux=(int)wbits/8, .line=ln}));
          uint32_t y = LOWER_EMIT(((AirValue){.op=ext, .type=AIR_U64, .a=mb, .aux=(int)wbits/8, .line=ln}));
          uint32_t prod = LOWER_EMIT(((AirValue){.op=AIR_MUL, .type=AIR_U64, .a=x, .b=y, .line=ln}));
          uint32_t sh = LOWER_EMIT(((AirValue){.op=AIR_IMM, .type=AIR_U64, .imm=wbits, .line=ln}));
          uint32_t high = LOWER_EMIT(((AirValue){.op=AIR_SHR, .type=AIR_U64, .a=prod, .b=sh, .line=ln}));
          res1[i] = LOWER_EMIT(((AirValue){.op=AIR_COPY, .type=ty, .a=high, .line=ln}));
          vmap[i] = lo;
          break;
        }
        uint32_t hi = LOWER_EMIT(((AirValue){.op = AIR_UMULHI, .type = uty, .a = ma, .b = mb, .line = ln}));
        if (v.mode == AIR_MODE_SIGNED) {
          /* smulhi(a, b) = umulhi(a, b) - ((a < 0) ? b : 0) - ((b < 0) ? a : 0) */
          uint32_t z = LOWER_EMIT(((AirValue){.op = AIR_IMM, .type = AIR_I64, .imm = 0, .line = ln}));
          uint32_t na = LOWER_EMIT(((AirValue){.op = AIR_ICMP, .type = AIR_BOOL, .a = ma, .b = z, .aux = AIR_CC_SLT, .line = ln}));
          uint32_t nb2 = LOWER_EMIT(((AirValue){.op = AIR_ICMP, .type = AIR_BOOL, .a = mb, .b = z, .aux = AIR_CC_SLT, .line = ln}));
          uint32_t sa = LOWER_EMIT(((AirValue){.op = AIR_SELECT, .type = AIR_U64, .a = na, .b = mb, .c = z, .line = ln}));
          uint32_t sb = LOWER_EMIT(((AirValue){.op = AIR_SELECT, .type = AIR_U64, .a = nb2, .b = ma, .c = z, .line = ln}));
          uint32_t h1 = LOWER_EMIT(((AirValue){.op = AIR_SUB, .type = AIR_U64, .a = hi, .b = sa, .line = ln}));
          hi = LOWER_EMIT(((AirValue){.op = AIR_SUB, .type = AIR_I64, .a = h1, .b = sb, .line = ln}));
        }
        vmap[i] = lo;
        res1[i] = hi;
        break;
      }
      case AIR_DIVREM: {
        AirOp qop = (v.mode == AIR_MODE_SIGNED) ? AIR_SDIV : AIR_UDIV;
        AirOp rop = (v.mode == AIR_MODE_SIGNED) ? AIR_SMOD : AIR_UMOD;
        uint32_t q = LOWER_EMIT(((AirValue){.op = qop, .type = ty, .a = ma, .b = mb, .line = ln}));
        uint32_t r = LOWER_EMIT(((AirValue){.op = rop, .type = ty, .a = ma, .b = mb, .line = ln}));
        vmap[i] = q;
        res1[i] = r;
        break;
      }
      case AIR_ATOMIC_CAS: {
        /* Preserve CAS as primary result (old value); derive ok = (old == expected) for RESULT(1). */
        AirValue cas = v;
        cas.a = ma; cas.b = mb; cas.c = mc;
        uint32_t oldv = LOWER_EMIT(cas);
        uint32_t okv = LOWER_EMIT(((AirValue){.op = AIR_ICMP, .type = AIR_BOOL,
                                              .a = oldv, .b = mb, .aux = AIR_CC_EQ, .line = ln}));
        vmap[i] = oldv;
        res1[i] = okv;
        break;
      }
      case AIR_ABS: {
        uint32_t z = LOWER_EMIT(((AirValue){.op = AIR_IMM, .type = ty, .imm = 0, .line = ln}));
        uint32_t neg = LOWER_EMIT(((AirValue){.op = AIR_NEG, .type = ty, .a = ma, .line = ln}));
        uint32_t lt = LOWER_EMIT(((AirValue){.op = AIR_ICMP, .type = AIR_BOOL, .a = ma, .b = z, .aux = AIR_CC_SLT, .line = ln}));
        vmap[i] = LOWER_EMIT(((AirValue){.op = AIR_SELECT, .type = ty, .a = lt, .b = neg, .c = ma, .line = ln}));
        break;
      }
      case AIR_MIN:
      case AIR_MAX: {
        AirCc cc = (v.op == AIR_MIN)
            ? (v.mode == AIR_MODE_SIGNED ? AIR_CC_SLT : AIR_CC_ULT)
            : (v.mode == AIR_MODE_SIGNED ? AIR_CC_SGT : AIR_CC_UGT);
        uint32_t c = LOWER_EMIT(((AirValue){.op = AIR_ICMP, .type = AIR_BOOL, .a = ma, .b = mb, .aux = cc, .line = ln}));
        vmap[i] = LOWER_EMIT(((AirValue){.op = AIR_SELECT, .type = ty, .a = c, .b = ma, .c = mb, .line = ln}));
        break;
      }
      case AIR_ANDN: {
        uint32_t na = LOWER_EMIT(((AirValue){.op = AIR_BNOT, .type = ty, .a = ma, .line = ln}));
        vmap[i] = LOWER_EMIT(((AirValue){.op = AIR_AND, .type = ty, .a = na, .b = mb, .line = ln}));
        break;
      }
      case AIR_ROT: {
        /* Safe masked rotate: (a << (r & (W-1))) | (a >> ((-r) & (W-1))) */
        uint32_t mask = LOWER_EMIT(((AirValue){.op = AIR_IMM, .type = ty, .imm = wbits - 1u, .line = ln}));
        uint32_t r1 = LOWER_EMIT(((AirValue){.op = AIR_AND, .type = ty, .a = mb, .b = mask, .line = ln}));
        uint32_t nr = LOWER_EMIT(((AirValue){.op = AIR_NEG, .type = ty, .a = mb, .line = ln}));
        uint32_t r2 = LOWER_EMIT(((AirValue){.op = AIR_AND, .type = ty, .a = nr, .b = mask, .line = ln}));
        AirOp o1 = (v.mode == AIR_ROT_LEFT) ? AIR_SHL : AIR_SHR;
        AirOp o2 = (v.mode == AIR_ROT_LEFT) ? AIR_SHR : AIR_SHL;
        uint32_t p1 = LOWER_EMIT(((AirValue){.op = o1, .type = ty, .a = ma, .b = r1, .line = ln}));
        uint32_t p2 = LOWER_EMIT(((AirValue){.op = o2, .type = ty, .a = ma, .b = r2, .line = ln}));
        vmap[i] = LOWER_EMIT(((AirValue){.op = AIR_OR, .type = ty, .a = p1, .b = p2, .line = ln}));
        break;
      }
      case AIR_FIELD: {
        unsigned off = (unsigned)(v.imm & 0xffu);
        unsigned wid = (unsigned)((v.imm >> 8) & 0xffu);
        if (!wid || off + wid > wbits || wbits > 64) goto fail;
        if (v.mode == AIR_FIELD_EXTRACT_U) {
          uint32_t x = ma;
          if (off) {
            uint32_t s = LOWER_EMIT(((AirValue){.op = AIR_IMM, .type = ty, .imm = off, .line = ln}));
            x = LOWER_EMIT(((AirValue){.op = AIR_SHR, .type = ty, .a = x, .b = s, .line = ln}));
          }
          if (wid < wbits) {
            uint64_t m = (wid == 64u) ? UINT64_MAX : ((UINT64_C(1) << wid) - 1u);
            uint32_t mv = LOWER_EMIT(((AirValue){.op = AIR_IMM, .type = ty, .imm = m, .line = ln}));
            x = LOWER_EMIT(((AirValue){.op = AIR_AND, .type = ty, .a = x, .b = mv, .line = ln}));
          }
          vmap[i] = x;
        } else if (v.mode == AIR_FIELD_EXTRACT_S) {
          unsigned lsh = wbits - (off + wid);
          unsigned rsh = wbits - wid;
          uint32_t x = ma;
          if (lsh) {
            uint32_t s = LOWER_EMIT(((AirValue){.op = AIR_IMM, .type = ty, .imm = lsh, .line = ln}));
            x = LOWER_EMIT(((AirValue){.op = AIR_SHL, .type = ty, .a = x, .b = s, .line = ln}));
          }
          if (rsh) {
            uint32_t s = LOWER_EMIT(((AirValue){.op = AIR_IMM, .type = ty, .imm = rsh, .line = ln}));
            x = LOWER_EMIT(((AirValue){.op = AIR_SAR, .type = ty, .a = x, .b = s, .line = ln}));
          }
          vmap[i] = x;
        } else {
          /* AIR_FIELD_INSERT: (a & ~(mask<<off)) | ((b & mask) << off) */
          uint64_t m = (wid >= 64u) ? UINT64_MAX : ((UINT64_C(1) << wid) - 1u);
          uint32_t mv = LOWER_EMIT(((AirValue){.op = AIR_IMM, .type = ty, .imm = m, .line = ln}));
          uint32_t cl = LOWER_EMIT(((AirValue){.op = AIR_IMM, .type = ty, .imm = ~(m << off), .line = ln}));
          uint32_t hi = LOWER_EMIT(((AirValue){.op = AIR_AND, .type = ty, .a = ma, .b = cl, .line = ln}));
          uint32_t ins = LOWER_EMIT(((AirValue){.op = AIR_AND, .type = ty, .a = mb, .b = mv, .line = ln}));
          if (off) {
            uint32_t s = LOWER_EMIT(((AirValue){.op = AIR_IMM, .type = ty, .imm = off, .line = ln}));
            ins = LOWER_EMIT(((AirValue){.op = AIR_SHL, .type = ty, .a = ins, .b = s, .line = ln}));
          }
          vmap[i] = LOWER_EMIT(((AirValue){.op = AIR_OR, .type = ty, .a = hi, .b = ins, .line = ln}));
        }
        break;
      }
      case AIR_TRUNC: {
        uint64_t m = (wbits >= 64u) ? UINT64_MAX : ((UINT64_C(1) << wbits) - 1u);
        uint32_t mv = LOWER_EMIT(((AirValue){.op = AIR_IMM, .type = AIR_U64, .imm = m, .line = ln}));
        uint32_t masked = LOWER_EMIT(((AirValue){.op = AIR_AND, .type = AIR_U64, .a = ma, .b = mv, .line = ln}));
        vmap[i] = LOWER_EMIT(((AirValue){.op = AIR_COPY, .type = ty, .a = masked, .line = ln}));
        break;
      }
      case AIR_TEST: {
        uint32_t andv = LOWER_EMIT(((AirValue){.op = AIR_AND, .type = AIR_U64, .a = ma, .b = mb, .line = ln}));
        uint32_t z = LOWER_EMIT(((AirValue){.op = AIR_IMM, .type = AIR_U64, .imm = 0, .line = ln}));
        if (v.mode == AIR_TEST_ANY)
          vmap[i] = LOWER_EMIT(((AirValue){.op = AIR_ICMP, .type = AIR_BOOL, .a = andv, .b = z, .aux = AIR_CC_NE, .line = ln}));
        else if (v.mode == AIR_TEST_NONE)
          vmap[i] = LOWER_EMIT(((AirValue){.op = AIR_ICMP, .type = AIR_BOOL, .a = andv, .b = z, .aux = AIR_CC_EQ, .line = ln}));
        else
          vmap[i] = LOWER_EMIT(((AirValue){.op = AIR_ICMP, .type = AIR_BOOL, .a = andv, .b = mb, .aux = AIR_CC_EQ, .line = ln}));
        break;
      }
      case AIR_CMP3: {
        AirCc lt_cc = (v.mode == AIR_MODE_SIGNED) ? AIR_CC_SLT : AIR_CC_ULT;
        AirCc gt_cc = (v.mode == AIR_MODE_SIGNED) ? AIR_CC_SGT : AIR_CC_UGT;
        uint32_t lt = LOWER_EMIT(((AirValue){.op = AIR_ICMP, .type = AIR_BOOL, .a = ma, .b = mb, .aux = lt_cc, .line = ln}));
        uint32_t gt = LOWER_EMIT(((AirValue){.op = AIR_ICMP, .type = AIR_BOOL, .a = ma, .b = mb, .aux = gt_cc, .line = ln}));
        uint32_t z  = LOWER_EMIT(((AirValue){.op = AIR_IMM, .type = ty, .imm = 0, .line = ln}));
        uint32_t p1 = LOWER_EMIT(((AirValue){.op = AIR_IMM, .type = ty, .imm = 1, .line = ln}));
        uint32_t m1 = LOWER_EMIT(((AirValue){.op = AIR_IMM, .type = ty, .imm = (uint64_t)-1, .line = ln}));
        uint32_t hi = LOWER_EMIT(((AirValue){.op = AIR_SELECT, .type = ty, .a = gt, .b = p1, .c = z, .line = ln}));
        vmap[i] = LOWER_EMIT(((AirValue){.op = AIR_SELECT, .type = ty, .a = lt, .b = m1, .c = hi, .line = ln}));
        break;
      }
      case AIR_FENCE:
        if (target == AIR_TARGET_X64_SYSV || target == AIR_TARGET_X64_WIN64 ||
            target == AIR_TARGET_AARCH64 || target == AIR_TARGET_RV64 ||
            target == AIR_TARGET_S390X) {
          /* Native hardware/compiler memory fence on x64, AArch64, RV64, s390x. */
          vmap[i] = LOWER_EMIT(v);
        } else {
          vmap[i] = LOWER_EMIT(v);
        }
        break;
      case AIR_MEMLOGIC:
        if (is_s390x) {
          v.a = ma; v.b = mb; v.c = mc;
          vmap[i] = LOWER_EMIT(v);
        } else if (v.imm > 0 && v.imm <= 64u) {
          /* Byte-exact portable lowering for fixed-size MEMLOGIC.and/or/xor. */
          AirOp bop = v.mode == AIR_MEMLOGIC_AND ? AIR_AND :
                      v.mode == AIR_MEMLOGIC_OR  ? AIR_OR  : AIR_XOR;
          for (uint64_t off = 0; off < v.imm; ) {
            unsigned chunk = (v.imm - off >= 8u) ? 8u : (v.imm - off >= 4u) ? 4u :
                             (v.imm - off >= 2u) ? 2u : 1u;
            uint32_t da = ma, sa = mb;
            if (off) {
              uint32_t ov = LOWER_EMIT(((AirValue){.op = AIR_IMM, .type = AIR_U64, .imm = off, .line = ln}));
              da = LOWER_EMIT(((AirValue){.op = AIR_ADD, .type = AIR_U64, .a = ma, .b = ov, .line = ln}));
              sa = LOWER_EMIT(((AirValue){.op = AIR_ADD, .type = AIR_U64, .a = mb, .b = ov, .line = ln}));
            }
            uint32_t ld1 = LOWER_EMIT(((AirValue){.op = AIR_LOAD, .type = AIR_U64, .a = da, .aux = (int)chunk, .line = ln}));
            uint32_t ld2 = LOWER_EMIT(((AirValue){.op = AIR_LOAD, .type = AIR_U64, .a = sa, .aux = (int)chunk, .line = ln}));
            uint32_t res = LOWER_EMIT(((AirValue){.op = bop, .type = AIR_U64, .a = ld1, .b = ld2, .line = ln}));
            LOWER_EMIT(((AirValue){.op = AIR_STORE, .type = AIR_U64, .a = da, .b = res, .aux = (int)chunk, .line = ln}));
            off += chunk;
          }
          vmap[i] = ma;
        } else {
          v.a = ma; v.b = mb; v.c = mc;
          vmap[i] = LOWER_EMIT(v);
        }
        break;
      case AIR_MEMORY:
        if (!is_s390x && air_memory_is(v.op, v.aux, AIR_MEM_COPY_FORWARD) && v.imm > 0 && v.imm <= 128u) {
          /* Exact forward byte propagation (handles overlapping dst = src + 1 like Z MVC!). */
          for (uint64_t off = 0; off < v.imm; off++) {
            uint32_t da = ma, sa = mb;
            if (off) {
              uint32_t ov = LOWER_EMIT(((AirValue){.op = AIR_IMM, .type = AIR_U64, .imm = off, .line = ln}));
              da = LOWER_EMIT(((AirValue){.op = AIR_ADD, .type = AIR_U64, .a = ma, .b = ov, .line = ln}));
              sa = LOWER_EMIT(((AirValue){.op = AIR_ADD, .type = AIR_U64, .a = mb, .b = ov, .line = ln}));
            }
            uint32_t by = LOWER_EMIT(((AirValue){.op = AIR_LOAD, .type = AIR_U64, .a = sa, .aux = 1, .line = ln}));
            LOWER_EMIT(((AirValue){.op = AIR_STORE, .type = AIR_U64, .a = da, .b = by, .aux = 1, .line = ln}));
          }
          vmap[i] = ma;
        } else if (!is_s390x && air_memory_is(v.op, v.aux, AIR_MEM_COMPARE_LEX) && v.imm > 0 && v.imm <= 128u) {
          /* Exact unsigned lexicographic byte ordering: first mismatching byte (a[k] - b[k]). */
          uint32_t acc = LOWER_EMIT(((AirValue){.op = AIR_IMM, .type = AIR_I64, .imm = 0, .line = ln}));
          uint32_t zero = acc;
          for (uint64_t off = 0; off < v.imm; off++) {
            uint32_t la = ma, ra = mb;
            if (off) {
              uint32_t ov = LOWER_EMIT(((AirValue){.op = AIR_IMM, .type = AIR_U64, .imm = off, .line = ln}));
              la = LOWER_EMIT(((AirValue){.op = AIR_ADD, .type = AIR_U64, .a = ma, .b = ov, .line = ln}));
              ra = LOWER_EMIT(((AirValue){.op = AIR_ADD, .type = AIR_U64, .a = mb, .b = ov, .line = ln}));
            }
            uint32_t b1 = LOWER_EMIT(((AirValue){.op = AIR_LOAD, .type = AIR_I64, .a = la, .aux = 1, .line = ln}));
            uint32_t b2 = LOWER_EMIT(((AirValue){.op = AIR_LOAD, .type = AIR_I64, .a = ra, .aux = 1, .line = ln}));
            uint32_t diff = LOWER_EMIT(((AirValue){.op = AIR_SUB, .type = AIR_I64, .a = b1, .b = b2, .line = ln}));
            uint32_t still0 = LOWER_EMIT(((AirValue){.op = AIR_ICMP, .type = AIR_BOOL, .a = acc, .b = zero, .aux = AIR_CC_EQ, .line = ln}));
            acc = LOWER_EMIT(((AirValue){.op = AIR_SELECT, .type = AIR_I64, .a = still0, .b = diff, .c = acc, .line = ln}));
          }
          vmap[i] = acc;
        } else {
          v.a = ma; v.b = mb; v.c = mc;
          vmap[i] = LOWER_EMIT(v);
        }
        break;
      default: {
        int ar = air_val_inline_arity(&v);
        if (v.op == AIR_CALL && f->calls && (unsigned)v.aux < f->ncalls && !f->calls[v.aux].is_short)
          v.a = ma;
        else {
          if (ar >= 1) v.a = ma;
          if (ar >= 2) v.b = mb;
          if (ar >= 3) v.c = mc;
        }
        vmap[i] = LOWER_EMIT(v);
        break;
      }
      }
    }
    nb[k].param_start = new_ps;
    nb[k].start = new_start;
    nb[k].end = cur;
  }

  if (oom || (pending && !air_ssa_lower_fixups(f, nv, cur, vmap))) goto fail;
  /* Remap terminators, calls, and edge_args. */
  for (uint32_t k = 0; k < f->nb; k++) {
    if (air_exit_has_value(nb[k].exit) && nb[k].result < old_nv && vmap[nb[k].result] != AIR_SSA_NONE)
      nb[k].result = vmap[nb[k].result];
  }
  for (unsigned j = 0; j < f->ncall_args; j++)
    if (f->call_args[j].val < old_nv && vmap[f->call_args[j].val] != AIR_SSA_NONE)
      f->call_args[j].val = vmap[f->call_args[j].val];
  for (unsigned j = 0; j < f->ncalls; j++)
    if (f->calls[j].has_vargc_val && f->calls[j].vargc_val < old_nv &&
        vmap[f->calls[j].vargc_val] != AIR_SSA_NONE)
      f->calls[j].vargc_val = vmap[f->calls[j].vargc_val];
  if (f->edge_args) {
    for (uint32_t j = 0; j < f->nedge_args; j++)
      if (f->edge_args[j] < old_nv && vmap[f->edge_args[j]] != AIR_SSA_NONE)
        f->edge_args[j] = vmap[f->edge_args[j]];
  }

  if (f->vcap) free(f->v);
  f->v = nv; f->nv = cur; f->vcap = cap;
  if (f->bcap) free(f->block);
  f->block = nb; f->bcap = f->nb;
  free(vmap);
  free(res1);
  return 1;
fail:
  free(nv);
  free(nb);
  free(vmap);
  free(res1);
  return 0;
#undef LOWER_EMIT
}

/* Lower span-predicated AIR_SVEC_LOAD / AIR_SVEC_STORE (AIR_FORM_SPAN) into
 * fault-safe counted scalar lane loops over an aligned private stack vector
 * slot. Skips memory entirely when active == 0, clamps active to VL_MAX,
 * zeroes inactive lanes on load, and writes ONLY lanes [0..active-1] on store.
 * Preserves SSA form (f->ssa_mode == 1) and RPO block order. */
static inline int air_ssa_lower_svec_spans(AirFunction *f, unsigned vbytes) {
  if (!f || !f->nb || !f->nv) return 1;
  if (!f->ssa_mode) {
    /* Non-SSA functions should not emit unguarded full-width accesses for SPAN. */
    for (uint32_t i = 0; i < f->nv; i++)
      if ((f->v[i].op == AIR_SVEC_LOAD || f->v[i].op == AIR_SVEC_STORE) &&
          air_form_kind(f->v[i].form) == AIR_FORM_SPAN)
        return 0;
    return 1;
  }

  for (;;) {
    uint32_t hit_blk = AIR_SSA_NONE, hit_pos = AIR_SSA_NONE;
    for (uint32_t k = 0; k < f->nb && hit_blk == AIR_SSA_NONE; k++) {
      for (uint32_t i = f->block[k].start; i < f->block[k].end; i++) {
        if ((f->v[i].op == AIR_SVEC_LOAD || f->v[i].op == AIR_SVEC_STORE) &&
            air_form_kind(f->v[i].form) == AIR_FORM_SPAN) {
          hit_blk = k; hit_pos = i; break;
        }
      }
    }
    if (hit_blk == AIR_SSA_NONE) return 1;

    AirValue orig = f->v[hit_pos];
    int is_load = (orig.op == AIR_SVEC_LOAD);
    AirType elem_ty = (AirType)orig.imm;
    unsigned eb = (elem_ty == AIR_I8 || elem_ty == AIR_U8 || elem_ty == AIR_BOOL) ? 1u
                : (elem_ty == AIR_I16 || elem_ty == AIR_U16) ? 2u
                : (elem_ty == AIR_I32 || elem_ty == AIR_U32 || elem_ty == AIR_F32) ? 4u : 8u;
    unsigned slot_bytes = vbytes >= 16u ? vbytes : 16u;
    unsigned vl = vbytes ? (vbytes / eb) : 1u;
    if (vl == 0) vl = 1u;

    /* Reserve aligned private vector scratch slot on stack frame. */
    int align = (slot_bytes > 32u) ? 63 : 31;
    int fs = ((f->frame_size + align) & ~align) + (int)slot_bytes;
    int64_t slot_off = -(int64_t)fs;

    uint32_t old_nv = f->nv, old_nb = f->nb;
    uint32_t new_nb = old_nb + 2u;
    uint32_t vcap = old_nv + 64u;
    AirValue *nv = (AirValue *)malloc(vcap * sizeof *nv);
    AirBlock *nb = (AirBlock *)calloc(new_nb, sizeof *nb);
    uint32_t *vmap = (uint32_t *)malloc((old_nv ? old_nv : 1u) * sizeof(uint32_t));
    uint32_t *bmap = (uint32_t *)malloc(old_nb * sizeof(uint32_t));
    int *new_lines = f->block_lines ? (int *)calloc(new_nb, sizeof(int)) : NULL;
    uint32_t ecap = f->nedges + 8u;
    uint32_t eacap = f->nedge_args + 8u;
    uint32_t *new_eoff = (uint32_t *)malloc((ecap + 1u) * sizeof(uint32_t));
    uint32_t *new_eargs = (uint32_t *)malloc(eacap * sizeof(uint32_t));
    if (!nv || !nb || !vmap || !bmap || (f->block_lines && !new_lines) || !new_eoff || !new_eargs) {
      free(nv); free(nb); free(vmap); free(bmap); free(new_lines); free(new_eoff); free(new_eargs);
      return 0;
    }
    for (uint32_t i = 0; i < old_nv; i++) vmap[i] = AIR_SSA_NONE;
    for (uint32_t k = 0; k < old_nb; k++) bmap[k] = (k <= hit_blk) ? k : k + 2u;

    uint32_t cur = 0, nedges_out = 0, neargs_out = 0;
    int oom = 0, pending = 0;
#define SPAN_EMIT(val_expr) ({                                                     \
      uint32_t _id = cur;                                                          \
      if (cur >= vcap) {                                                           \
        uint32_t _nc = vcap * 2u;                                                  \
        AirValue *_t = (AirValue *)realloc(nv, _nc * sizeof *nv);                  \
        if (!_t) { oom = 1; _id = 0; } else { nv = _t; vcap = _nc; }               \
      }                                                                            \
      if (!oom) { nv[cur] = (val_expr); _id = cur++; }                             \
      _id;                                                                         \
    })
#define SPAN_PUSH_EDGE(args_ptr, nargs_val) do {                                   \
      if (nedges_out >= ecap) {                                                    \
        uint32_t _nc = ecap * 2u;                                                  \
        uint32_t *_t = (uint32_t *)realloc(new_eoff, (_nc + 1u) * sizeof(uint32_t)); \
        if (!_t) oom = 1; else { new_eoff = _t; ecap = _nc; }                      \
      }                                                                            \
      if (!oom && neargs_out + (nargs_val) > eacap) {                              \
        uint32_t _nc = (neargs_out + (nargs_val)) * 2u;                            \
        uint32_t *_t = (uint32_t *)realloc(new_eargs, _nc * sizeof(uint32_t));     \
        if (!_t) oom = 1; else { new_eargs = _t; eacap = _nc; }                    \
      }                                                                            \
      if (!oom) {                                                                  \
        new_eoff[nedges_out++] = neargs_out;                                       \
        for (uint32_t _ai = 0; _ai < (nargs_val); _ai++)                           \
          new_eargs[neargs_out++] = (args_ptr)[_ai];                               \
      }                                                                            \
    } while (0)

    uint32_t ln = orig.line;
    uint32_t old_blk_line = air_block_line(f, hit_blk);
    uint32_t k_head = hit_blk, k_loop = hit_blk + 1u, k_cont = hit_blk + 2u;

    /* Helper macro to copy an instruction (remapping operands later in one pass). */
    for (uint32_t k = 0; k < old_nb && !oom; k++) {
      const AirBlock *ob = &f->block[k];
      uint32_t ps = air_block_param_start(ob);
      if (k != hit_blk) {
        uint32_t dk = bmap[k];
        nb[dk] = *ob;
        if (new_lines) new_lines[dk] = air_block_line(f, k);
        nb[dk].param_start = cur;
        for (uint32_t i = ps; i < ob->start; i++) vmap[i] = SPAN_EMIT(f->v[i]);
        nb[dk].start = cur;
        for (uint32_t i = ob->start; i < ob->end; i++) vmap[i] = SPAN_EMIT(f->v[i]);
        nb[dk].end = cur;
        continue;
      }

      /* 1. k_head: PHIs + [start..hit_pos-1] + scratch init + active clamp + JNZ */
      nb[k_head] = *ob;
      if (new_lines) new_lines[k_head] = old_blk_line;
      nb[k_head].param_start = cur;
      for (uint32_t i = ps; i < ob->start; i++) vmap[i] = SPAN_EMIT(f->v[i]);
      nb[k_head].start = cur;
      for (uint32_t i = ob->start; i < hit_pos; i++) vmap[i] = SPAN_EMIT(f->v[i]);

      uint32_t addr_id = air_ssa_lower_input(vmap, old_nv, orig.a, &pending);
      uint32_t active_id = air_ssa_lower_input(vmap, old_nv, is_load ? orig.b : orig.c, &pending);
      uint32_t vec_id = is_load ? 0u : air_ssa_lower_input(vmap, old_nv, orig.b, &pending);

      uint32_t fa = SPAN_EMIT(((AirValue){.op = AIR_FRAME_ADDR, .type = AIR_U64,
                                          .imm = (uint64_t)slot_off, .line = ln}));
      if (is_load) {
        uint32_t z64 = SPAN_EMIT(((AirValue){.op = AIR_IMM, .type = AIR_U64, .imm = 0, .line = ln}));
        for (unsigned off = 0; off < slot_bytes; off += 8u) {
          uint32_t za = fa;
          if (off) {
            uint32_t ov = SPAN_EMIT(((AirValue){.op = AIR_IMM, .type = AIR_U64, .imm = off, .line = ln}));
            za = SPAN_EMIT(((AirValue){.op = AIR_ADD, .type = AIR_U64, .a = fa, .b = ov, .line = ln}));
          }
          SPAN_EMIT(((AirValue){.op = AIR_STORE, .type = AIR_U64, .a = za, .b = z64, .aux = 8, .line = ln}));
        }
      } else {
        SPAN_EMIT(((AirValue){.op = AIR_SVEC_STORE, .type = AIR_U64, .a = fa, .b = vec_id,
                              .imm = (uint64_t)elem_ty, .line = ln}));
      }
      uint32_t vl_imm = SPAN_EMIT(((AirValue){.op = AIR_IMM, .type = AIR_U64, .imm = vl, .line = ln}));
      uint32_t lt_vl = SPAN_EMIT(((AirValue){.op = AIR_ICMP, .type = AIR_BOOL,
                                             .a = active_id, .b = vl_imm, .aux = AIR_CC_ULT, .line = ln}));
      uint32_t clamped = SPAN_EMIT(((AirValue){.op = AIR_SELECT, .type = AIR_U64,
                                               .a = lt_vl, .b = active_id, .c = vl_imm, .line = ln}));
      uint32_t z0 = SPAN_EMIT(((AirValue){.op = AIR_IMM, .type = AIR_U64, .imm = 0, .line = ln}));
      uint32_t nz = SPAN_EMIT(((AirValue){.op = AIR_ICMP, .type = AIR_BOOL,
                                          .a = clamped, .b = z0, .aux = AIR_CC_NE, .line = ln}));
      nb[k_head].end = cur;
      nb[k_head].exit = AIR_JNZ;
      nb[k_head].result = nz;
      nb[k_head].target = k_loop; /* edge 1 = true (active > 0) */
      air_block_clear_jnz_false(&nb[k_head]);
      nb[k_head].flags &= ~AIR_BLOCK_HAS_EDGES;
      air_block_set_jnz_false(&nb[k_head], k_cont); /* edge 0 = false (active == 0) */
      nb[k_head].edge_first = AIR_SSA_NONE;

      /* 2. k_loop(idx: u64): copy 1 lane per iteration for idx in [0..clamped-1] */
      if (new_lines) new_lines[k_loop] = old_blk_line;
      nb[k_loop].param_start = cur;
      uint32_t idx = SPAN_EMIT(((AirValue){.op = AIR_PHI, .type = AIR_U64, .aux = 0, .line = ln}));
      nb[k_loop].start = cur;
      nb[k_loop].flags = AIR_BLOCK_HAS_PARAMS;
      uint32_t eb_imm = SPAN_EMIT(((AirValue){.op = AIR_IMM, .type = AIR_U64, .imm = eb, .line = ln}));
      uint32_t off_v = SPAN_EMIT(((AirValue){.op = AIR_MUL, .type = AIR_U64, .a = idx, .b = eb_imm, .line = ln}));
      uint32_t mem_a = SPAN_EMIT(((AirValue){.op = AIR_ADD, .type = AIR_U64, .a = addr_id, .b = off_v, .line = ln}));
      uint32_t frm_a = SPAN_EMIT(((AirValue){.op = AIR_ADD, .type = AIR_U64, .a = fa, .b = off_v, .line = ln}));
      if (is_load) {
        uint32_t ld = SPAN_EMIT(((AirValue){.op = AIR_LOAD, .type = AIR_U64, .a = mem_a, .aux = (int)eb, .line = ln}));
        SPAN_EMIT(((AirValue){.op = AIR_STORE, .type = AIR_U64, .a = frm_a, .b = ld, .aux = (int)eb, .line = ln}));
      } else {
        uint32_t ld = SPAN_EMIT(((AirValue){.op = AIR_LOAD, .type = AIR_U64, .a = frm_a, .aux = (int)eb, .line = ln}));
        SPAN_EMIT(((AirValue){.op = AIR_STORE, .type = AIR_U64, .a = mem_a, .b = ld, .aux = (int)eb, .line = ln}));
      }
      uint32_t one = SPAN_EMIT(((AirValue){.op = AIR_IMM, .type = AIR_U64, .imm = 1, .line = ln}));
      uint32_t idx1 = SPAN_EMIT(((AirValue){.op = AIR_ADD, .type = AIR_U64, .a = idx, .b = one, .line = ln}));
      uint32_t more = SPAN_EMIT(((AirValue){.op = AIR_ICMP, .type = AIR_BOOL,
                                            .a = idx1, .b = clamped, .aux = AIR_CC_ULT, .line = ln}));
      nb[k_loop].end = cur;
      nb[k_loop].exit = AIR_JNZ;
      nb[k_loop].result = more;
      nb[k_loop].target = k_loop; /* edge 1 = true */
      air_block_set_jnz_false(&nb[k_loop], k_cont); /* edge 0 = false */
      nb[k_loop].edge_first = AIR_SSA_NONE;

      /* 3. k_cont(): load filled vector (if SVEC_LOAD) + remainder of original block */
      nb[k_cont] = *ob;
      if (new_lines) new_lines[k_cont] = old_blk_line;
      nb[k_cont].flags &= ~AIR_BLOCK_HAS_PARAMS;
      nb[k_cont].param_start = cur;
      nb[k_cont].start = cur;
      if (is_load) {
        vmap[hit_pos] = SPAN_EMIT(((AirValue){.op = AIR_SVEC_LOAD, .type = AIR_SVEC,
                                              .a = fa, .aux = orig.aux,
                                              .imm = (uint64_t)elem_ty, .line = ln}));
      } else {
        vmap[hit_pos] = fa;
      }
      for (uint32_t i = hit_pos + 1u; i < ob->end; i++) vmap[i] = SPAN_EMIT(f->v[i]);
      nb[k_cont].end = cur;

      /* Stash loop entry/backedge PHI args in scratch slots for edge rebuild below. */
      (void)idx;
      /* Record edge args for k_head and k_loop right after remapping original instructions. */
      nb[k_head].edge_first = z0;   /* temp stash for k_head -> k_loop arg */
      nb[k_loop].edge_first = idx1; /* temp stash for k_loop -> k_loop arg */
    }

    if (oom) goto span_fail;

    /* Remap operands in all copied original instructions (skip newly synthesized ones). */
    for (uint32_t k = 0; k < old_nb; k++) {
      const AirBlock *ob = &f->block[k];
      uint32_t range_s[2], range_e[2], nrg = 0;
      if (k != hit_blk) {
        range_s[0] = ob->start; range_e[0] = ob->end; nrg = 1;
      } else {
        range_s[0] = ob->start; range_e[0] = hit_pos;
        range_s[1] = hit_pos + 1u; range_e[1] = ob->end; nrg = 2;
      }
      for (uint32_t r = 0; r < nrg; r++) {
        for (uint32_t i = range_s[r]; i < range_e[r]; i++) {
          uint32_t ni = vmap[i];
          if (ni == AIR_SSA_NONE || nv[ni].op == AIR_NOP) continue;
          AirValue *v = &nv[ni];
          int ar = air_val_inline_arity(v);
          if (v->op == AIR_CALL && f->calls && (unsigned)v->aux < f->ncalls) {
            if (!f->calls[v->aux].is_short && v->a < old_nv) v->a = vmap[v->a];
          } else {
            if (ar >= 1 && v->a < old_nv) v->a = vmap[v->a];
            if (ar >= 2 && v->b < old_nv) v->b = vmap[v->b];
            if (ar >= 3 && v->c < old_nv) v->c = vmap[v->c];
          }
          if (v->op == AIR_LADDR && v->imm < old_nb) v->imm = bmap[v->imm];
        }
      }
    }

    if (cur > AIR_MAX_VALUES || (pending && !air_ssa_lower_fixups(f, nv, cur, vmap)))
      goto span_fail;

    for (uint32_t dk = 0; dk < new_nb && !oom; dk++) {
      if (dk == k_head || dk == k_loop) {
        uint32_t loop_arg = nb[dk].edge_first;
        nb[dk].edge_first = nedges_out;
        nb[dk].flags |= AIR_BLOCK_HAS_EDGES;
        /* edge 0 = false -> k_cont (0 args); edge 1 = true -> k_loop (1 arg) */
        SPAN_PUSH_EDGE(&loop_arg, 0u);
        SPAN_PUSH_EDGE(&loop_arg, 1u);
        continue;
      }
      uint32_t ok = (dk < hit_blk) ? dk : (dk == k_cont ? hit_blk : dk - 2u);
      const AirBlock *ob = &f->block[ok];
      AirBlock *db = &nb[dk];
      if (air_exit_has_value(db->exit) && db->result < old_nv && vmap[db->result] != AIR_SSA_NONE)
        db->result = vmap[db->result];
      if (db->exit == AIR_JMP || db->exit == AIR_JNZ) {
        if (db->target < old_nb) db->target = bmap[db->target];
      }
      if (db->exit == AIR_JNZ) {
        uint32_t fls = air_jnz_false(ob, ok);
        if (fls < old_nb) air_block_set_jnz_false(db, bmap[fls]);
      }
      unsigned ned = 0;
      if (!air_flow_edge_count(f, ok, 0, 0, &ned)) { oom = 1; break; }
      uint32_t oef = air_block_edge_first(ob);
      if (ned > 0 && oef != AIR_SSA_NONE && f->edge_arg_off && f->edge_args) {
        db->edge_first = nedges_out;
        db->flags |= AIR_BLOCK_HAS_EDGES;
        for (unsigned j = 0; j < ned && !oom; j++) {
          uint32_t a0 = f->edge_arg_off[oef + j], a1 = f->edge_arg_off[oef + j + 1u];
          uint32_t nargs = a1 - a0;
          if (nedges_out >= ecap) {
            uint32_t _nc = ecap * 2u;
            uint32_t *_t = (uint32_t *)realloc(new_eoff, (_nc + 1u) * sizeof(uint32_t));
            if (!_t) { oom = 1; break; }
            new_eoff = _t; ecap = _nc;
          }
          if (neargs_out + nargs > eacap) {
            uint32_t _nc = (neargs_out + nargs) * 2u;
            uint32_t *_t = (uint32_t *)realloc(new_eargs, _nc * sizeof(uint32_t));
            if (!_t) { oom = 1; break; }
            new_eargs = _t; eacap = _nc;
          }
          new_eoff[nedges_out++] = neargs_out;
          for (uint32_t a = a0; a < a1; a++) {
            uint32_t u = f->edge_args[a];
            new_eargs[neargs_out++] = (u == AIR_SSA_NONE) ? AIR_SSA_NONE : vmap[u];
          }
        }
      } else {
        db->flags &= ~AIR_BLOCK_HAS_EDGES;
        db->edge_first = AIR_SSA_NONE;
      }
    }
    if (oom) goto span_fail;
    new_eoff[nedges_out] = neargs_out;

    /* Commit side tables only after the new edge tuples are complete. */
    f->frame_size = fs;
    f->block_counts = NULL;
    f->branch_prob = NULL;
    for (uint32_t j = 0; j < f->ncall_args; j++)
      if (f->call_args[j].val < old_nv && vmap[f->call_args[j].val] != AIR_SSA_NONE)
        f->call_args[j].val = vmap[f->call_args[j].val];
    for (uint32_t j = 0; j < f->ncalls; j++)
      if (f->calls[j].has_vargc_val && f->calls[j].vargc_val < old_nv &&
          vmap[f->calls[j].vargc_val] != AIR_SSA_NONE)
        f->calls[j].vargc_val = vmap[f->calls[j].vargc_val];
    for (uint32_t j = 0; j < f->nswitches; j++)
      if (f->switches[j].default_block < old_nb)
        f->switches[j].default_block = bmap[f->switches[j].default_block];
    for (uint32_t j = 0; j < f->nswitch_cases; j++)
      if (f->switch_cases[j].block < old_nb)
        f->switch_cases[j].block = bmap[f->switch_cases[j].block];

    if (f->vcap) free(f->v);
    f->v = nv; f->nv = cur; f->vcap = vcap;
    if (f->bcap) free(f->block);
    f->block = nb; f->nb = new_nb; f->bcap = new_nb;
    if (new_lines) {
      free(f->block_lines);
      f->block_lines = new_lines;
      f->block_line_cap = new_nb;
    }
    free(f->edge_arg_off);
    free(f->edge_args);
    f->edge_arg_off = new_eoff;
    f->edge_args = new_eargs;
    f->nedges = nedges_out;
    f->edge_cap = ecap;
    f->nedge_args = neargs_out;
    f->edge_arg_cap = eacap;
    free(vmap);
    free(bmap);
    continue;

  span_fail:
    free(nv); free(nb); free(vmap); free(bmap); free(new_lines); free(new_eoff); free(new_eargs);
    return 0;
#undef SPAN_EMIT
#undef SPAN_PUSH_EDGE
  }
}

/* Expand direct SSA AirFunction (f->ssa_mode == 1) into parallel-copy lowered
 * block-local AirFunction for backends that do not directly consume SSA PHIs.
 * Resolves parallel PHI swaps simultaneously (breaking cycles via temporary
 * home) and splits critical / duplicate edges with unequal argument tuples. */
static inline int air_ssa_expand_edges(AirFunction *f) {
  if (!f || !f->ssa_mode) return 1;
  if (!air_ssa_compact(f)) return 0;

  uint32_t old_nv = f->nv, old_nb = f->nb;
  uint32_t *val_blk = (uint32_t *)malloc((old_nv ? old_nv : 1u) * sizeof(uint32_t));
  uint32_t *val_slot = (uint32_t *)malloc((old_nv ? old_nv : 1u) * sizeof(uint32_t));
  if (!val_blk || !val_slot) { free(val_blk); free(val_slot); return 0; }
  for (uint32_t i = 0; i < old_nv; i++) { val_blk[i] = AIR_SSA_NONE; val_slot[i] = AIR_SSA_NONE; }
  for (uint32_t k = 0; k < old_nb; k++) {
    uint32_t ps = air_block_param_start(&f->block[k]);
    for (uint32_t i = ps; i < f->block[k].end; i++) val_blk[i] = k;
  }

  /* Pure literal IMMs and constant FRAME_ADDRs can be rematerialized cheaply in
   * any using block instead of allocating an AirVar slot (VSET/VGET), preserving
   * constant and private-frame-slot visibility for VPlan and AA! */
#define EXP_IS_REMAT_IMM(id_) ( \
  (id_) < old_nv && ( \
    (f->v[(id_)].op == AIR_IMM && f->v[(id_)].symbol_kind == AIR_SYMBOL_NONE && \
     !f->v[(id_)].aux && f->v[(id_)].type != AIR_SVEC) || \
    f->v[(id_)].op == AIR_FRAME_ADDR))

  /* 1. Assign AirVar slots ONLY to PHIs and non-remat values with cross-block uses. */
  uint32_t base_vars = f->nvars;
  uint32_t extra_vars = 0;
  for (uint32_t k = 0; k < old_nb; k++) {
    uint32_t ps = air_block_param_start(&f->block[k]);
    for (uint32_t i = ps; i < f->block[k].start; i++)
      val_slot[i] = base_vars + extra_vars++;
  }
  /* Mark any instruction used in another block or in an edge tuple from another block. */
  for (uint32_t k = 0; k < old_nb; k++) {
    const AirBlock *b = &f->block[k];
    for (uint32_t i = b->start; i < b->end; i++) {
      const AirValue *v = &f->v[i];
      if (v->op == AIR_CALL && f->calls && (unsigned)v->aux < f->ncalls) {
        const AirCall *c = &f->calls[v->aux];
        if (!c->is_short && v->a < old_nv && val_blk[v->a] != k && !EXP_IS_REMAT_IMM(v->a) &&
            val_slot[v->a] == AIR_SSA_NONE)
          val_slot[v->a] = base_vars + extra_vars++;
        for (unsigned j = 0; j < c->nargs; j++) {
          uint32_t u = f->call_args[c->arg_start + j].val;
          if (u < old_nv && val_blk[u] != k && !EXP_IS_REMAT_IMM(u) && val_slot[u] == AIR_SSA_NONE)
            val_slot[u] = base_vars + extra_vars++;
        }
        if (c->has_vargc_val && c->vargc_val < old_nv && val_blk[c->vargc_val] != k &&
            !EXP_IS_REMAT_IMM(c->vargc_val) && val_slot[c->vargc_val] == AIR_SSA_NONE)
          val_slot[c->vargc_val] = base_vars + extra_vars++;
        continue;
      }
      int ar = air_val_inline_arity(v);
      uint32_t ops[3] = {v->a, v->b, v->c};
      for (int j = 0; j < ar; j++) {
        uint32_t u = ops[j];
        if (u < old_nv && val_blk[u] != k && !EXP_IS_REMAT_IMM(u) && val_slot[u] == AIR_SSA_NONE)
          val_slot[u] = base_vars + extra_vars++;
      }
    }
    if (air_exit_has_value(b->exit) && b->result < old_nv &&
        val_blk[b->result] != k && !EXP_IS_REMAT_IMM(b->result) && val_slot[b->result] == AIR_SSA_NONE)
      val_slot[b->result] = base_vars + extra_vars++;
    uint32_t ef = air_block_edge_first(b);
    if (ef != AIR_SSA_NONE && f->edge_arg_off && f->edge_args) {
      unsigned ned = 0;
      if (air_flow_edge_count(f, k, 0, 0, &ned)) {
        for (unsigned j = 0; j < ned; j++) {
          uint32_t e = ef + j;
          for (uint32_t ai = f->edge_arg_off[e]; ai < f->edge_arg_off[e + 1u]; ai++) {
            uint32_t u = f->edge_args[ai];
            /* Multi-successor edges with args split into new blocks, so even
             * defs from block k itself must have a slot home to reach the split! */
            if (u < old_nv && (ned > 1u || val_blk[u] != k) && !EXP_IS_REMAT_IMM(u) &&
                val_slot[u] == AIR_SSA_NONE)
              val_slot[u] = base_vars + extra_vars++;
          }
        }
      }
    }
  }

  /* Coalesce single-use edge-arg defs directly into their destination PHI slot
   * when the PHI has no later uses in the defining block (eliminates redundant
   * copy slots on counted-loop Body -> Latch -> Header paths!). */
  uint32_t *xb_uses = (uint32_t *)calloc(old_nv ? old_nv : 1u, sizeof(uint32_t));
  uint32_t *xb_phi  = (uint32_t *)malloc((old_nv ? old_nv : 1u) * sizeof(uint32_t));
  if (xb_uses && xb_phi) {
    for (uint32_t i = 0; i < old_nv; i++) xb_phi[i] = AIR_SSA_NONE;
    for (uint32_t k = 0; k < old_nb; k++) {
      const AirBlock *b = &f->block[k];
      for (uint32_t i = b->start; i < b->end; i++) {
        const AirValue *v = &f->v[i];
        if (v->op == AIR_CALL && f->calls && (unsigned)v->aux < f->ncalls) {
          const AirCall *c = &f->calls[v->aux];
          if (!c->is_short && v->a < old_nv && val_blk[v->a] != k) xb_uses[v->a] += 2u;
          for (unsigned j = 0; j < c->nargs; j++) {
            uint32_t u = f->call_args[c->arg_start + j].val;
            if (u < old_nv && val_blk[u] != k) xb_uses[u] += 2u;
          }
          if (c->has_vargc_val && c->vargc_val < old_nv && val_blk[c->vargc_val] != k)
            xb_uses[c->vargc_val] += 2u;
          continue;
        }
        int ar = air_val_inline_arity(v);
        uint32_t ops[3] = {v->a, v->b, v->c};
        for (int j = 0; j < ar; j++)
          if (ops[j] < old_nv && val_blk[ops[j]] != k) xb_uses[ops[j]] += 2u;
      }
      if (air_exit_has_value(b->exit) && b->result < old_nv && val_blk[b->result] != k)
        xb_uses[b->result] += 2u;
      uint32_t ef = air_block_edge_first(b);
      unsigned ned = 0;
      if (ef != AIR_SSA_NONE && f->edge_arg_off && f->edge_args &&
          air_flow_edge_count(f, k, 0, 0, &ned)) {
        for (unsigned j = 0; j < ned; j++) {
          unsigned dst = air_flow_edge_at(f, k, j, NULL, 0);
          uint32_t dps = air_block_param_start(&f->block[dst]);
          uint32_t e = ef + j;
          uint32_t a0 = f->edge_arg_off[e], a1 = f->edge_arg_off[e + 1u];
          for (uint32_t p = 0; p < a1 - a0; p++) {
            uint32_t u = f->edge_args[a0 + p];
            if (u < old_nv && (ned > 1u || val_blk[u] != k)) {
              xb_uses[u]++;
              xb_phi[u] = (xb_phi[u] == AIR_SSA_NONE) ? (dps + p) : AIR_SSA_NONE - 1u;
            }
          }
        }
      }
    }
    for (uint32_t u = 0; u < old_nv; u++) {
      if (f->v[u].op == AIR_PHI || val_slot[u] == AIR_SSA_NONE) continue;
      if (xb_uses[u] != 1u || xb_phi[u] >= old_nv) continue;
      uint32_t pid = xb_phi[u];
      if (val_slot[pid] == AIR_SSA_NONE || f->v[u].type != f->v[pid].type ||
          f->v[u].vec_bytes != f->v[pid].vec_bytes) continue;
      /* A coalesced definition overwrites the old PHI before parallel
       * copies run. Require the exact two-jump path to its header and
       * check both outgoing tuples as well as ordinary instructions. */
      uint32_t ub = val_blk[u];
      if (ub >= old_nb || f->block[ub].exit != AIR_JMP) continue;
      uint32_t next_b = f->block[ub].target;
      if (next_b >= old_nb || f->block[next_b].exit != AIR_JMP) continue;
      if (f->block[next_b].target != val_blk[pid] || air_block_nparams(&f->block[next_b]))
        continue;
      uint32_t edge = air_block_edge_first(&f->block[next_b]);
      if (edge >= f->nedges) continue;
      uint32_t col = pid - air_block_param_start(&f->block[val_blk[pid]]);
      uint32_t lo = f->edge_arg_off[edge], hi = f->edge_arg_off[edge + 1u];
      if (col >= hi - lo || f->edge_args[lo + col] != u) continue;
      int conflict = 0;
      for (uint32_t j = lo; j < hi; j++)
        if (f->edge_args[j] == pid) conflict = 1;
      for (uint32_t i = u + 1u; i < f->block[ub].end && !conflict; i++) {
        const AirValue *v = &f->v[i];
        int ar = air_val_inline_arity(v);
        if ((ar >= 1 && v->a == pid) || (ar >= 2 && v->b == pid) || (ar >= 3 && v->c == pid))
          conflict = 1;
        if (v->op == AIR_CALL) conflict = 1;
      }
      for (uint32_t i = f->block[next_b].start; i < f->block[next_b].end && !conflict; i++) {
        const AirValue *v = &f->v[i];
        int ar = air_val_inline_arity(v);
        if ((ar >= 1 && v->a == pid) || (ar >= 2 && v->b == pid) || (ar >= 3 && v->c == pid))
          conflict = 1;
        if (v->op == AIR_CALL) conflict = 1;
      }
      if (!conflict) val_slot[u] = val_slot[pid];
    }
  }
  free(xb_phi);
  /* A second increment on another path cannot share this same home. */
  if (xb_uses) memset(xb_uses, 0, old_nv * sizeof(*xb_uses));

  /* A recurrence can update its PHI home when every read of the old
   * value is local to the update block. EXP_READ snapshots that value
   * before the update. A live-out or another edge argument forbids reuse. */
  AirSsaDefUse du;
  if (xb_uses && f->nedge_args && air_ssa_du_build(f, &du)) {
    for (uint32_t k = 0; k < old_nb; k++) {
      const AirBlock *b = &f->block[k];
      uint32_t ef = air_block_edge_first(b);
      if ((b->exit != AIR_JNZ && b->exit != AIR_JMP) || ef == AIR_SSA_NONE) continue;
      unsigned arms = b->exit == AIR_JNZ ? 2u : 1u;
      for (unsigned j = 0; j < arms; j++) {
        uint32_t h = air_flow_edge_at(f, k, j, NULL, 0);
        if (h >= old_nb) continue;
        uint32_t other = arms == 2 ? air_flow_edge_at(f, k, j ^ 1u, NULL, 0) : AIR_SSA_NONE;
        uint32_t a0 = f->edge_arg_off[ef + j], a1 = f->edge_arg_off[ef + j + 1u];
        for (uint32_t ai = a0; ai < a1; ai++) {
          uint32_t pid = air_block_param_start(&f->block[h]) + (ai - a0);
          uint32_t u = f->edge_args[ai];
          if (u >= old_nv || pid >= old_nv || val_slot[u] == AIR_SSA_NONE ||
              (val_blk[u] != h && val_blk[u] != k)) continue;
          const AirValue *v = &f->v[u];
          if ((v->op != AIR_ADD && v->op != AIR_SUB) || v->a != pid ||
              v->form != AIR_FORM_REG || f->v[v->b].op != AIR_IMM ||
              v->type != f->v[pid].type || v->vec_bytes) continue;
          if (xb_uses[pid] || (val_blk[u] != h && arms == 2 &&
              (other >= old_nb || f->block[other].exit != AIR_RET))) continue;
          int local = 1;
          for (uint32_t si = du.head[pid]; si != AIR_SSA_NONE; si = du.next[si]) {
            AirUseSite site = du.sites[si];
            if (site.kind > AIR_USE_INST_C || val_blk[site.index] != val_blk[u]) {
              local = 0;
              break;
            }
          }
          if (local) {
            val_slot[u] = val_slot[pid];
            xb_uses[pid] = 1;
          }
        }
      }
    }
    air_ssa_du_free(&du);
  }

  free(xb_uses);

  /* Grow f->vars for the allocated SSA slots. */
  uint32_t new_nvars = base_vars + extra_vars;
  if (extra_vars) {
    AirVar *nvars = (AirVar *)calloc(new_nvars, sizeof *nvars);
    if (!nvars) { free(val_blk); free(val_slot); return 0; }
    if (base_vars && f->vars) memcpy(nvars, f->vars, (size_t)base_vars * sizeof *nvars);
    for (uint32_t i = 0; i < old_nv; i++) {
      if (val_slot[i] >= base_vars && val_slot[i] < new_nvars) {
        nvars[val_slot[i]] = (AirVar){.type = f->v[i].type, .uses = 1, .vec_bytes = f->v[i].vec_bytes};
      }
    }
    if (f->varcap) free(f->vars);
    f->vars = nvars; f->nvars = new_nvars; f->varcap = new_nvars;
  }

  /* 2. Count edge splits needed (for multi-successor blocks with non-empty edge tuples). */
  uint32_t max_edges = f->nedges ? f->nedges : 1u;
  uint32_t *edge_split = (uint32_t *)calloc(max_edges, sizeof(uint32_t));
  uint32_t *split_src = (uint32_t *)malloc((size_t)max_edges * sizeof(uint32_t));
  uint32_t *split_dst = (uint32_t *)malloc((size_t)max_edges * sizeof(uint32_t));
  uint32_t *split_edge = (uint32_t *)malloc((size_t)max_edges * sizeof(uint32_t));
  uint32_t nsplits = 0;
  if (!edge_split || !split_src || !split_dst || !split_edge) {
    free(val_blk); free(val_slot);
    free(edge_split); free(split_src); free(split_dst); free(split_edge);
    return 0;
  }
  for (uint32_t k = 0; k < old_nb; k++) {
    const AirBlock *b = &f->block[k];
    uint32_t ef = air_block_edge_first(b);
    if (ef == AIR_SSA_NONE || !f->edge_arg_off) continue;
    unsigned ned = 0;
    if (!air_flow_edge_count(f, k, 0, 0, &ned)) continue;
    if (ned <= 1u) continue; /* single-successor block emits edge copies in-block! */
    for (unsigned j = 0; j < ned; j++) {
      uint32_t e = ef + j;
      if (e < f->nedges && f->edge_arg_off[e + 1u] > f->edge_arg_off[e]) {
        unsigned dst = air_flow_edge_at(f, k, j, NULL, 0);
        uint32_t first = f->edge_arg_off[e], end = f->edge_arg_off[e + 1u];
        uint32_t ps = air_block_param_start(&f->block[dst]);
        uint32_t ai = first;
        while (ai < end && val_slot[f->edge_args[ai]] == val_slot[ps + (ai - first)]) ai++;
        if (ai == end) continue;
        edge_split[e] = old_nb + nsplits + 1u;
        split_src[nsplits] = k;
        split_dst[nsplits] = dst;
        split_edge[nsplits] = e;
        nsplits++;
      }
    }
  }

  /* 3. Emit lowered blocks + parallel-copy edge blocks. */
  uint32_t new_nb = old_nb + nsplits;
  uint32_t vcap = old_nv * 3u + f->nedge_args * 3u + 64u;
  AirValue *nv = (AirValue *)calloc(vcap, sizeof *nv);
  AirBlock *nb = (AirBlock *)calloc(new_nb, sizeof *nb);
  uint32_t *local_id = (uint32_t *)malloc((old_nv ? old_nv : 1u) * sizeof(uint32_t));
  uint32_t *local_epoch = (uint32_t *)calloc(old_nv ? old_nv : 1u, sizeof(uint32_t));
  if (!nv || !nb || !local_id || !local_epoch) {
    free(val_blk); free(val_slot); free(edge_split); free(split_src);
    free(split_dst); free(split_edge); free(nv); free(nb); free(local_id); free(local_epoch);
    return 0;
  }
  uint32_t cur = 0;
  int oom = 0;
#define EXP_EMIT(val_expr) air_ssa_buf_push(&nv, &cur, &vcap, &oom, (val_expr))
#define EXP_READ(orig_id, ep) ( \
  (local_epoch[(orig_id)] == (ep)) ? local_id[(orig_id)] : \
  (local_epoch[(orig_id)] = (ep), \
   local_id[(orig_id)] = EXP_IS_REMAT_IMM(orig_id) ? EXP_EMIT(f->v[(orig_id)]) : \
   EXP_EMIT(((AirValue){ \
     .op = AIR_VGET, .type = f->v[(orig_id)].type, \
     .vec_bytes = f->v[(orig_id)].vec_bytes, .imm = val_slot[(orig_id)]}))))

  /* Helper: emit parallel edge copies for edge `e` targeting `dst` using simultaneous
   * reads before writes (naturally breaks all swap cycles (a,b)=(b,a) without clobber!). */
#define EXP_EMIT_EDGE(edge_id, dst_blk, ep) do { \
  uint32_t a0_ = f->edge_arg_off[(edge_id)], a1_ = f->edge_arg_off[(edge_id) + 1u]; \
  uint32_t np_ = a1_ - a0_; \
  uint32_t dps_ = air_block_param_start(&f->block[(dst_blk)]); \
  if (np_ > 0) { \
    uint32_t *srcs_ = (uint32_t *)malloc((size_t)np_ * sizeof(uint32_t)); \
    if (!srcs_) goto fail; \
    /* Phase 1: snapshot EVERY incoming SSA operand BEFORE any PHI slot is written. */ \
    for (uint32_t pi_ = 0; pi_ < np_; pi_++) { \
      uint32_t av_ = f->edge_args[a0_ + pi_]; \
      uint32_t pid_ = dps_ + pi_; \
      if (val_slot[av_] != AIR_SSA_NONE && val_slot[av_] == val_slot[pid_] && \
          local_epoch[av_] != (ep)) { \
        srcs_[pi_] = AIR_SSA_NONE; /* already coalesced into dst PHI slot! */ \
      } else { \
        srcs_[pi_] = EXP_READ(av_, (ep)); \
      } \
    } \
    /* Phase 2: write EVERY destination PHI slot from its snapshotted local value. */ \
    for (uint32_t pi_ = 0; pi_ < np_; pi_++) { \
      if (srcs_[pi_] == AIR_SSA_NONE) continue; \
      uint32_t pid_ = dps_ + pi_; \
      uint32_t pslot_ = val_slot[pid_]; \
      EXP_EMIT(((AirValue){.op = AIR_VSET, .type = f->v[pid_].type, \
                           .vec_bytes = f->v[pid_].vec_bytes, \
                           .a = srcs_[pi_], .imm = pslot_})); \
    } \
    free(srcs_); \
  } \
} while (0)

  for (uint32_t k = 0; k < old_nb; k++) {
    const AirBlock *ob = &f->block[k];
    uint32_t ep = k + 1u;
    nb[k] = *ob;
    nb[k].start = cur;
    nb[k].param_start = cur;
    nb[k].edge_first = AIR_SSA_NONE;
    nb[k].flags &= (uint16_t)~(AIR_BLOCK_HAS_PARAMS | AIR_BLOCK_HAS_EDGES);

    /* Materialize leading AIR_ARG prefix first so ARGs stay contiguous at block 0 start. */
    uint32_t i_start = ob->start;
    if (k == 0) {
      uint32_t arg_end = i_start;
      while (arg_end < ob->end && f->v[arg_end].op == AIR_ARG) {
        uint32_t nid = EXP_EMIT(f->v[arg_end]);
        local_id[arg_end] = nid;
        local_epoch[arg_end] = ep;
        arg_end++;
      }
      for (uint32_t ai = i_start; ai < arg_end; ai++) {
        if (val_slot[ai] != AIR_SSA_NONE) {
          EXP_EMIT(((AirValue){.op = AIR_VSET, .type = f->v[ai].type,
                               .vec_bytes = f->v[ai].vec_bytes,
                               .a = local_id[ai], .imm = val_slot[ai], .line = f->v[ai].line}));
        }
      }
      i_start = arg_end;
    }

    /* Materialize block's instructions; record VSETs for cross-block live defs. */
    for (uint32_t i = i_start; i < ob->end; i++) {
      AirValue v = f->v[i];
      if (v.op == AIR_CALL && f->calls && (unsigned)v.aux < f->ncalls) {
        AirCall *c = &f->calls[v.aux];
        if (!c->is_short) v.a = EXP_READ(v.a, ep);
        for (unsigned j = 0; j < c->nargs; j++)
          f->call_args[c->arg_start + j].val = EXP_READ(f->call_args[c->arg_start + j].val, ep);
        if (c->has_vargc_val) c->vargc_val = EXP_READ(c->vargc_val, ep);
      } else {
        int ar = air_val_inline_arity(&v);
        if (ar >= 1) v.a = EXP_READ(v.a, ep);
        if (ar >= 2) v.b = EXP_READ(v.b, ep);
        if (ar >= 3) v.c = EXP_READ(v.c, ep);
      }
      uint32_t nid = EXP_EMIT(v);
      local_id[i] = nid;
      local_epoch[i] = ep;
      if (val_slot[i] != AIR_SSA_NONE) {
        EXP_EMIT(((AirValue){.op = AIR_VSET, .type = v.type, .vec_bytes = v.vec_bytes,
                             .a = nid, .imm = val_slot[i], .line = v.line}));
      }
    }
    if (air_exit_has_value(ob->exit))
      nb[k].result = EXP_READ(ob->result, ep);

    /* Single-successor edge emits parallel copies right before terminator. */
    uint32_t ef = air_block_edge_first(ob);
    unsigned ned = 0;
    if (ef != AIR_SSA_NONE && f->edge_arg_off && air_flow_edge_count(f, k, 0, 0, &ned)) {
      if (ned == 1u) {
        unsigned dst = air_flow_edge_at(f, k, 0, NULL, 0);
        EXP_EMIT_EDGE(ef, dst, ep);
      } else if (ob->exit == AIR_JNZ) {
        unsigned e0 = ef, e1 = ef + 1u;
        unsigned nf = edge_split[e0] ? (edge_split[e0] - 1u) : air_jnz_false(ob, k);
        unsigned nt = edge_split[e1] ? (edge_split[e1] - 1u) : ob->target;
        air_block_set_jnz(&nb[k], nb[k].result, nt, nf);
      } else if (ob->exit == AIR_SWITCH && f->switches && ob->target < f->nswitches) {
        AirSwitch *sw = &f->switches[ob->target];
        if (edge_split[ef]) sw->default_block = edge_split[ef] - 1u;
        for (unsigned j = 0; j < sw->count; j++) {
          if (edge_split[ef + 1u + j])
            f->switch_cases[sw->start + j].block = edge_split[ef + 1u + j] - 1u;
        }
      }
    }
    nb[k].end = cur;
  }

  /* Emit split edge blocks for multi-successor branches with non-empty tuples. */
  for (uint32_t si = 0; si < nsplits; si++) {
    uint32_t bk = old_nb + si;
    uint32_t ep = bk + 1u;
    nb[bk] = (AirBlock){
      .start = cur, .param_start = cur,
      .exit = AIR_JMP, .target = split_dst[si], .edge_first = AIR_SSA_NONE
    };
    EXP_EMIT_EDGE(split_edge[si], split_dst[si], ep);
    nb[bk].end = cur;
  }

  if (oom) goto fail;
  if (f->block_lines && new_nb > f->block_line_cap) {
    int *nl = (int *)calloc(new_nb, sizeof(int));
    if (!nl) goto fail;
    unsigned copy_n = old_nb < f->block_line_cap ? old_nb : f->block_line_cap;
    if (copy_n) memcpy(nl, f->block_lines, (size_t)copy_n * sizeof(int));
    free(f->block_lines);
    f->block_lines = nl;
    f->block_line_cap = new_nb;
  }
  if (f->vcap) free(f->v);
  f->v = nv; f->nv = cur; f->vcap = vcap;
  if (f->bcap) free(f->block);
  f->block = nb; f->nb = new_nb; f->bcap = new_nb;
  free(f->edge_arg_off); f->edge_arg_off = NULL; f->nedges = f->edge_cap = 0;
  free(f->edge_args); f->edge_args = NULL; f->nedge_args = f->edge_arg_cap = 0;
  f->ssa_mode = 0;
  free(val_blk); free(val_slot); free(edge_split); free(split_src);
  free(split_dst); free(split_edge); free(local_id); free(local_epoch);
  return 1;
fail:
  free(val_blk); free(val_slot); free(edge_split); free(split_src);
  free(split_dst); free(split_edge); free(nv); free(nb); free(local_id); free(local_epoch);
  return 0;
#undef EXP_EMIT
#undef EXP_READ
#undef EXP_EMIT_EDGE
#undef EXP_IS_REMAT_IMM
}
