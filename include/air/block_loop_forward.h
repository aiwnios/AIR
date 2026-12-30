/* Loop-carried store-to-load forwarding for forward, unit-stride affine
 * integer recurrences (e.g. `a[i+1] = a[i] + k`, `a[i] = a[i-1] + d[i]`,
 * `p[1] = p[0] + k; p++`).
 *
 * Transformation invariants:
 *  - Preserves every store in memory (write-through), so any other load in
 *    the loop (even an aliasing read-only stream `d == a`) observes the exact
 *    reference memory state.
 *  - Zero speculation on zero-trip loops: duplicates the pure loop-header
 *    condition into an entry guard (`h_first`) that branches to `exit` on
 *    zero trips and executes the original first load in `seed_blk` only when
 *    at least one iteration actually runs.
 *  - Declines volatile/atomic ops, unknown calls, ambiguous widths/signedness,
 *    multi-path loop bodies, non-disjoint intervening stores, and unsigned
 *    32-bit index wrap-around. */
#pragma once
#include "block_scalar_access.h"
#include "block_loop_info.h"

enum { AIR_LF_VALUES = 1024, AIR_LF_MAX_BLOCKS = 1024, AIR_LF_MAX_CHAIN = 64, AIR_LF_TRIES = 32 };

typedef struct {
  int has_base;
  AirOp base_op;     /* AIR_VGET, AIR_ARG, AIR_FRAME_ADDR, AIR_DATA_ADDR */
  unsigned base_arg; /* var slot / arg ordinal / data blob index */
  unsigned base_pos; /* original AirValue index of base node */
  uint64_t base_imm; /* original imm for FRAME_ADDR / DATA_ADDR */
  int has_iv;
  unsigned iv_slot, iv_get; /* source VGET, not the later address use */
  int iv_sext4;      /* 1 iff IV expression passed through 32-bit AIR_SEXT */
  int64_t scale;     /* byte stride per IV unit (power of 2: 1,2,4,8) */
  int64_t off;       /* constant byte offset from base + iv*scale */
} AirLfAddr;

typedef struct {
  unsigned head, pre, body_entry, exit_blk;
  unsigned chain[AIR_LF_MAX_CHAIN], nchain;
  unsigned ld, st, iv_set;
  unsigned iv_slot, width;
  int64_t iv_step;
  int iv_sext4;
  int header_exit_taken; /* 1 if head JNZ jumps to exit_blk; 0 if to body_entry */
  AirLfAddr ld_addr, st_addr;
  uint8_t fwd_loads[AIR_LF_VALUES]; /* 1 for every load replaced with carry VGET */
  unsigned nreads;
} AirLoopForward;

/* Strict allowlist for loop-header instructions cloned into h_first:
 * must be 100% pure, non-trapping, and write no variables or memory. */
static inline int air_lf_header_pure(AirOp op) {
  return op != AIR_VSET && air_scalar_pure(op);
}

/* Body allowlist: pure scalar ops, VSET, and scalar loads/stores (checked
 * individually for volatile/aliasing). Declines calls, atomics, asm, SIMD,
 * and bulk memory intrinsics. */
static inline int air_lf_body_op_ok(AirOp op) {
  if (air_lf_header_pure(op) || op == AIR_VSET || op == AIR_PREFETCH)
    return 1;
  switch (op) {
  case AIR_LOAD: case AIR_STORE:
  case AIR_SDIV: case AIR_UDIV: case AIR_SMOD: case AIR_UMOD:
  case AIR_FADD: case AIR_FSUB: case AIR_FMUL: case AIR_FDIV:
  case AIR_FNEG: case AIR_FABS: case AIR_FSQRT: case AIR_FCMP:
  case AIR_FCONVERT: case AIR_I2F: case AIR_U2F: case AIR_F2I: case AIR_F2U:
  case AIR_BITCAST_I2F: case AIR_BITCAST_F2I:
    return 1;
  default:
    return 0;
  }
}

static inline int air_lf_imm64(const AirFunction *f, unsigned id, int64_t *out) {
  const AirValue *v = &f->v[id];
  unsigned w = air_int_width(v->type);
  if (v->op != AIR_IMM || v->symbol_kind || (w != 32 && w != 64))
    return 0;
  *out = w == 32 ? (air_int_signed(v->type) ? (int64_t)(int32_t)(uint32_t)v->imm
                                            : (int64_t)(uint32_t)v->imm)
                 : (int64_t)v->imm;
  return 1;
}

/* Pointer arithmetic may wrap in AIR, but this proof uses signed byte
 * offsets. On an unrepresentable offset, decline instead of overflowing. */
static inline int air_lf_add_offset(int64_t *sum, int64_t c, int subtract) {
  if (subtract) {
    if (c == INT64_MIN) return 0;
    c = -c;
  }
  if ((c > 0 && *sum > INT64_MAX - c) || (c < 0 && *sum < INT64_MIN - c)) return 0;
  *sum += c;
  return 1;
}

/* Extract a scaled index term `iv * scale + byte_off` from `id`.
 * Accepts 64-bit IVs directly or 32-bit sign-extended IVs (AIR_SEXT aux=4),
 * declining unsigned 32-bit ZEXT over ADD to avoid wrap-around mismatches. */
static inline int air_lf_parse_scaled_iv(const AirFunction *f, unsigned id,
                                         unsigned *iv_slot, int64_t *scale_out,
                                         int64_t *byte_off_out, int *sext4_out,
                                         unsigned *iv_get_out) {
  int64_t scale = 1, byte_off = 0;
  unsigned sext_bias = 0;
  int sext4 = 0;
  unsigned cur = id;
  for (unsigned d = 0; d < 8; d++) {
    const AirValue *v = &f->v[cur];
    if (v->symbol_kind || air_int_width(v->type) < 32) return 0;
    if (v->op == AIR_COPY) {
      if (air_int_width(v->type) == 64 && f->v[v->a].type == AIR_I32) sext4 = 1;
      else if (air_int_width(v->type) == 64 && f->v[v->a].type == AIR_U32) return 0;
      cur = v->a;
      continue;
    }
    if (v->op == AIR_SHL) {
      int64_t sh = 0;
      if (!air_lf_imm64(f, v->b, &sh) || sh < 0 || sh > 3) return 0;
      if (sext4 || scale > (8 >> sh)) return 0;
      scale <<= sh;
      cur = v->a;
      continue;
    }
    if (v->op == AIR_MUL) {
      int64_t k = 0;
      if (air_lf_imm64(f, v->b, &k) && (k == 1 || k == 2 || k == 4 || k == 8)) {
        if (sext4 || scale > 8 / k) return 0;
        scale *= k; cur = v->a; continue;
      }
      if (air_lf_imm64(f, v->a, &k) && (k == 1 || k == 2 || k == 4 || k == 8)) {
        if (sext4 || scale > 8 / k) return 0;
        scale *= k; cur = v->b; continue;
      }
      return 0;
    }
    if (v->op == AIR_SEXT && v->aux == 4) {
      sext4 = 1;
      cur = v->a;
      continue;
    }
    if (v->op == AIR_ADD || v->op == AIR_SUB) {
      int64_t c = 0;
      if (air_lf_imm64(f, v->b, &c)) {
        if (c < -4096 || c > 4096) return 0;
        if (v->op == AIR_SUB) c = -c;
        cur = v->a;
      } else if (v->op == AIR_ADD && air_lf_imm64(f, v->a, &c)) {
        if (c < -4096 || c > 4096) return 0;
        cur = v->b;
      } else return 0;
      /* Walking outside-in: a constant is multiplied only by scales
       * already crossed. (i<<3)+8 and (i+8)<<3 differ by 56 bytes. */
      byte_off += scale * c; /* <=8 terms, scale<=8, |c|<=4096 */
      if (sext4) {
        /* In the proved i32 interval, only i and i+/-1 are allowed
         * beneath a cast. Do not commute a scale through truncation. */
        sext_bias += (unsigned)(c < 0 ? -c : c);
        if (sext_bias > 1) return 0;
      }
      continue;
    }
    if (v->op == AIR_VGET) {
      if (v->imm >= f->nvars || v->aux || v->type != f->vars[v->imm].type)
        return 0;
      if (scale != 1 && scale != 2 && scale != 4 && scale != 8) return 0;
      if (v->type == AIR_I32) sext4 = 1;
      *iv_slot = (unsigned)v->imm;
      *scale_out = scale;
      *byte_off_out = byte_off;
      *iv_get_out = cur;
      *sext4_out = sext4;
      return 1;
    }
    return 0;
  }
  return 0;
}

static inline int air_lf_parse_base(const AirFunction *f, unsigned id, AirLfAddr *out) {
  int64_t extra = 0;
  unsigned cur = id;
  for (unsigned d = 0; d < 8; d++) {
    const AirValue *v = &f->v[cur];
    if (v->symbol_kind || air_int_width(v->type) < 32) return 0;
    if (v->op == AIR_COPY) { cur = v->a; continue; }
    if (v->op == AIR_ADD || v->op == AIR_SUB) {
      int64_t c = 0;
      if (air_lf_imm64(f, v->b, &c)) {
        if (!air_lf_add_offset(&extra, c, v->op == AIR_SUB)) return 0;
        cur = v->a; continue;
      }
      if (v->op == AIR_ADD && air_lf_imm64(f, v->a, &c)) {
        if (!air_lf_add_offset(&extra, c, 0)) return 0;
        cur = v->b; continue;
      }
      return 0;
    }
    if (v->op == AIR_FRAME_ADDR || v->op == AIR_DATA_ADDR) {
      out->has_base = 1;
      out->base_op = v->op;
      out->base_arg = (v->op == AIR_DATA_ADDR) ? (unsigned)v->aux : 0u;
      out->base_pos = cur;
      out->base_imm = v->imm;
      return air_lf_add_offset(&out->off, extra, 0);
    }
    if (v->op == AIR_VGET) {
      if (v->imm >= f->nvars || v->aux || v->type != f->vars[v->imm].type)
        return 0;
      out->has_base = 1;
      out->base_op = AIR_VGET;
      out->base_arg = (unsigned)v->imm;
      out->base_pos = cur;
      return air_lf_add_offset(&out->off, extra, 0);
    }
    if (v->op == AIR_ARG) {
      out->has_base = 1;
      out->base_op = AIR_ARG;
      out->base_arg = (unsigned)v->imm;
      out->base_pos = cur;
      return air_lf_add_offset(&out->off, extra, 0);
    }
    return 0;
  }
  return 0;
}

/* Parse an affine loop address into either:
 *   (a) base + (iv * scale) + off   (indexed array recurrence `a[i]`/`a[i+1]`), or
 *   (b) iv + off                    (pointer-stepped recurrence `p[0]`/`p[1]`). */
static inline int air_lf_parse_addr(const AirFunction *f, unsigned id,
                                    unsigned expected_iv, int have_iv,
                                    AirLfAddr *out) {
  memset(out, 0, sizeof *out);
  int64_t off = 0;
  unsigned cur = id;
  for (unsigned d = 0; d < 8; d++) {
    const AirValue *v = &f->v[cur];
    if (v->symbol_kind || air_int_width(v->type) < 32) return 0;
    if (v->op == AIR_COPY) { cur = v->a; continue; }
    if (v->op == AIR_ADD || v->op == AIR_SUB) {
      int64_t c = 0;
      if (air_lf_imm64(f, v->b, &c)) {
        if (!air_lf_add_offset(&off, c, v->op == AIR_SUB)) return 0;
        cur = v->a; continue;
      }
      if (v->op == AIR_ADD && air_lf_imm64(f, v->a, &c)) {
        if (!air_lf_add_offset(&off, c, 0)) return 0;
        cur = v->b; continue;
      }
      if (v->op == AIR_ADD) {
        /* Try both (base + scaled_iv) and (scaled_iv + base). */
        for (int side = 0; side < 2; side++) {
          unsigned b_id = side ? v->b : v->a;
          unsigned i_id = side ? v->a : v->b;
          unsigned iv = 0, iv_get = 0;
          int64_t sc = 0, byte_off = 0;
          int sx = 0;
          if (!air_lf_parse_scaled_iv(f, i_id, &iv, &sc, &byte_off, &sx, &iv_get))
            continue;
          if (have_iv && iv != expected_iv) continue;
          AirLfAddr cand = {0};
          cand.off = off;
          if (!air_lf_add_offset(&cand.off, byte_off, 0)) continue;
          if (!air_lf_parse_base(f, b_id, &cand)) continue;
          if (cand.base_op == AIR_VGET && cand.base_arg == iv) continue;
          cand.has_iv = 1;
          cand.iv_slot = iv;
          cand.iv_get = iv_get;
          cand.scale = sc;
          cand.iv_sext4 = sx;
          *out = cand;
          return 1;
        }
      }
      return 0;
    }
    if (v->op == AIR_VGET) {
      if (v->imm >= f->nvars || v->aux || v->type != f->vars[v->imm].type)
        return 0;
      if (have_iv && (unsigned)v->imm != expected_iv) return 0;
      out->has_base = 0;
      out->has_iv = 1;
      out->iv_slot = (unsigned)v->imm;
      out->iv_get = cur;
      out->scale = 1;
      out->off = off;
      return 1;
    }
    return 0;
  }
  return 0;
}

static inline int air_lf_same_base(const AirLfAddr *a, const AirLfAddr *b) {
  if (a->has_base != b->has_base) return 0;
  if (!a->has_base) return 1;
  if (a->base_op != b->base_op || a->base_arg != b->base_arg) return 0;
  if (a->base_op == AIR_FRAME_ADDR || a->base_op == AIR_DATA_ADDR)
    return a->base_imm == b->base_imm;
  return 1;
}

static inline int air_lf_same_addr(const AirLfAddr *a, const AirLfAddr *b) {
  return air_lf_same_base(a, b) && a->has_iv == b->has_iv &&
         a->iv_slot == b->iv_slot && a->scale == b->scale && a->off == b->off &&
         a->iv_sext4 == b->iv_sext4;
}

/* Verify that `vset_id` is `VSET(iv_slot, ADD(VGET(iv_slot), IMM(step)))`
 * (optionally wrapped in `AIR_SEXT(4)` for 32-bit signed C `int` IVs). */
static inline int air_lf_parse_iv_step(const AirFunction *f, unsigned vset_id,
                                       unsigned iv_slot, int64_t *step_out,
                                       int *sext4_out) {
  const AirValue *vs = &f->v[vset_id];
  if (vs->op != AIR_VSET || vs->imm != iv_slot || vs->aux || vs->symbol_kind)
    return 0;
  unsigned cur = vs->a;
  int sext4 = vs->type == AIR_I32;
  for (unsigned d = 0; d < 4; d++) {
    const AirValue *v = &f->v[cur];
    if (v->op == AIR_COPY) { cur = v->a; continue; }
    if (v->op == AIR_SEXT && v->aux == 4) { sext4 = 1; cur = v->a; continue; }
    if (v->op == AIR_ADD) {
      int64_t step = 0;
      unsigned other = 0;
      if (air_lf_imm64(f, v->b, &step)) other = v->a;
      else if (air_lf_imm64(f, v->a, &step)) other = v->b;
      else return 0;
      if (step <= 0 || step > 8) return 0;
      while (f->v[other].op == AIR_COPY) other = f->v[other].a;
      if (f->v[other].op == AIR_VGET && f->v[other].imm == iv_slot && !f->v[other].aux) {
        *step_out = step;
        *sext4_out = sext4;
        return 1;
      }
    }
    return 0;
  }
  return 0;
}

/* Return 1 if `id` is proven to hold a signed 32-bit value (<= INT32_MAX):
 * either an explicit `AIR_SEXT(4)`, a 32-bit signed constant, or a loop-invariant
 * var whose preheader definition is itself `AIR_SEXT(4)` or a 32-bit constant. */
static inline int air_lf_val_is_i32_bound(const AirFunction *f, unsigned pre,
                                          unsigned id, const AirLoopInfo *li,
                                          uint32_t lid) {
  unsigned cur = id;
  const AirLoop *lp = &li->loops[lid];
  for (unsigned d = 0; d < 4; d++) {
    const AirValue *v = &f->v[cur];
    if (v->type == AIR_I32) return 1;
    if (v->op == AIR_COPY) { cur = v->a; continue; }
    if (v->op == AIR_SEXT && v->aux == 4) return 1;
    int64_t c = 0;
    if (air_lf_imm64(f, cur, &c))
      return c >= INT32_MIN && c <= INT32_MAX;
    if (v->op == AIR_VGET && v->imm < f->nvars && !v->aux) {
      unsigned slot = (unsigned)v->imm;
      for (uint32_t mi = 0; mi < lp->block_cnt; mi++) {
        unsigned b = li->blocks[lp->block_off + mi];
        for (unsigned k = f->block[b].start; k < f->block[b].end; k++)
          if (f->v[k].op == AIR_VSET && f->v[k].imm == slot) return 0;
      }
      const AirBlock *pb = &f->block[pre];
      for (unsigned end = pb->end; end > pb->start;) {
        unsigned idx = --end;
        if (f->v[idx].op == AIR_VSET && f->v[idx].imm == slot) {
          unsigned s = f->v[idx].a;
          while (f->v[s].op == AIR_COPY) s = f->v[s].a;
          if (f->v[s].op == AIR_SEXT && f->v[s].aux == 4) return 1;
          if (air_lf_imm64(f, s, &c))
            return c >= INT32_MIN && c <= INT32_MAX;
          return 0;
        }
      }
    }
    return 0;
  }
  return 0;
}

/* Find the unique reaching VSET for `slot` at the end of `pre` via sparse
 * backward walk over AirFlow. Rejects if any path from entry reaches `pre`
 * without defining `slot`, or if two distinct VSETs reach `pre`. */
static inline int air_lf_unique_entry_vset(const AirFunction *f,
                                           const AirFlow *flow, unsigned pre,
                                           unsigned iv_slot,
                                           unsigned *vset_out) {
  unsigned found = UINT_MAX;
  int ok = 1;
  unsigned qh = 0, qt = 0;
  flow->queued[pre] = 1;
  flow->queue[qt++] = pre;
  while (qh < qt && ok) {
    unsigned b = flow->queue[qh++];
    const AirBlock *bb = &f->block[b];
    unsigned last_set = UINT_MAX;
    for (unsigned i = bb->end; i-- > bb->start;) {
      if (f->v[i].op == AIR_VSET && (unsigned)f->v[i].imm == iv_slot) {
        last_set = i;
        break;
      }
    }
    if (last_set != UINT_MAX) {
      if (found == UINT_MAX) found = last_set;
      else if (found != last_set) ok = 0;
      continue;
    }
    if (b == 0) { ok = 0; break; }
    int any_pred = 0;
    for (unsigned e = flow->roff[b]; e < flow->roff[b + 1]; e++) {
      unsigned pr = flow->from[e];
      if (!flow->reachable[pr]) continue;
      any_pred = 1;
      if (!flow->queued[pr]) {
        flow->queued[pr] = 1;
        flow->queue[qt++] = pr;
      }
    }
    if (!any_pred) ok = 0;
  }
  for (unsigned i = 0; i < qt; i++) flow->queued[flow->queue[i]] = 0;
  if (!ok || found == UINT_MAX) return 0;
  *vset_out = found;
  return 1;
}

/* For a 32-bit signed IV (`int i`), verify the loop header guards `i` with a
 * signed upper-bound test (`i < lim` or `lim > i`) against a proven 32-bit
 * upper bound (`<= INT32_MAX`) and a nonnegative constant initial IV. The
 * caller requires step=1 and at most one unit of bias under a cast. */
static inline int air_lf_iv32_safe(const AirFunction *f, const AirLoopInfo *li,
                                   uint32_t lid, unsigned head, unsigned pre,
                                   unsigned iv_slot, int header_exit_taken,
                                   int64_t min_iv_off) {
  const AirBlock *hb = &f->block[head];
  if (hb->exit != AIR_JNZ) return 0;
  int inv_wrap = 0;
  unsigned cid = air_unwrap_bool_cond(f, hb->result, hb->start, hb->end, &inv_wrap);
  int invert = header_exit_taken ^ inv_wrap;
  const AirValue *cmp = &f->v[cid];
  if (cmp->op != AIR_ICMP) return 0;
  AirCc cc = (AirCc)cmp->aux;
  /* Normalize condition to the "stay in loop" sense. */
  if (invert) {
    if (cc == AIR_CC_SGE) cc = AIR_CC_SLT;
    else if (cc == AIR_CC_SGT) cc = AIR_CC_SLE;
    else if (cc == AIR_CC_SLE) cc = AIR_CC_SGT;
    else if (cc == AIR_CC_SLT) cc = AIR_CC_SGE;
    else return 0;
  }
  unsigned l_raw = cmp->a, r_raw = cmp->b;
  unsigned l = l_raw, r = r_raw;
  while (f->v[l].op == AIR_COPY || (f->v[l].op == AIR_SEXT && f->v[l].aux == 4))
    l = f->v[l].a;
  while (f->v[r].op == AIR_COPY || (f->v[r].op == AIR_SEXT && f->v[r].aux == 4))
    r = f->v[r].a;
  int iv_lt_bound = 0;
  unsigned bound_raw = 0;
  if (f->v[l].op == AIR_VGET && f->v[l].imm == iv_slot && cc == AIR_CC_SLT) {
    iv_lt_bound = 1;
    bound_raw = r_raw;
  } else if (f->v[r].op == AIR_VGET && f->v[r].imm == iv_slot && cc == AIR_CC_SGT) {
    iv_lt_bound = 1;
    bound_raw = l_raw;
  }
  if (!iv_lt_bound || !air_lf_val_is_i32_bound(f, pre, bound_raw, li, lid))
    return 0;

  /* A single reaching initializer may precede the immediate preheader.
   * Decline a merge even if one of its inputs looks like a valid seed. */
  unsigned init_vset = 0;
  if (!air_lf_unique_entry_vset(f, li->flow, pre, iv_slot, &init_vset))
    return 0;
  unsigned src = f->v[init_vset].a;
  while (f->v[src].op == AIR_COPY ||
         (f->v[src].op == AIR_SEXT && f->v[src].aux == 4))
    src = f->v[src].a;
  int64_t init;
  return air_lf_imm64(f, src, &init) && init >= 0 && init < INT32_MAX &&
         (min_iv_off >= 0 || (min_iv_off != INT64_MIN && init >= -min_iv_off));
}

static inline int air_lf_disjoint(const AirFunction *f,const AirAaFacts *fa,
                                  unsigned load,unsigned i) {
  AirAaAccess a,b;
  if(!air_aa_access(fa,f,load,&a)||!air_aa_access(fa,f,i,&b))return 0;
  /* Distinct TBAA labels do not establish an invariant address. Require
   * frame/root evidence for other writes even in strict-aliasing builds. */
  a.type_tag=b.type_tag=0;
  /* A shared restrict-root identity is not sufficient here: exact
   * offsets may come from pointer homes whose immutability is not proved
   * by this loop planner. Until that provenance is independently checked,
   * decline same-root offset disjointness. Known frame ranges and different
   * clean restrict roots still use the ordinary byte-range/root proof. */
  if(a.root&&a.root==b.root)a.exact=b.exact=0;
  return air_aa_access_disjoint(&a,&b);
}
static inline int air_lf_only_pred(const AirFlow *flow, unsigned b, unsigned p0) {
  int saw = 0;
  for (unsigned e = flow->roff[b]; e < flow->roff[b + 1]; e++) {
    unsigned pr = flow->from[e];
    if (!flow->reachable[pr]) continue;
    if (pr != p0) return 0;
    saw = 1;
  }
  return saw;
}

static inline int air_lf_only_preds2(const AirFlow *flow, unsigned b,
                                     unsigned p0, unsigned p1) {
  int saw0 = 0, saw1 = 0;
  for (unsigned e = flow->roff[b]; e < flow->roff[b + 1]; e++) {
    unsigned pr = flow->from[e];
    if (!flow->reachable[pr]) continue;
    if (pr == p0) saw0 = 1;
    else if (pr == p1) saw1 = 1;
    else return 0;
  }
  return saw0 && saw1;
}

static inline int air_lf_collect_chain(const AirFunction *f,
                                       const AirLoopInfo *li, uint32_t lid,
                                       AirLoopForward *p) {
  const AirLoop *lp = &li->loops[lid];
  const AirFlow *flow = li->flow;
  unsigned h = lp->header, pre = lp->preheader;
  if (lp->irreducible || !lp->single_latch || pre == AIR_FLOW_NONE ||
      !lp->preheader_dedicated)
    return 0;
  const AirBlock *pb = &f->block[pre], *hb = &f->block[h];
  /* Require unconditional preheader -> head edge so redirecting pre -> h_first
   * never needs critical edge splitting. */
  if (!((pb->exit == AIR_NEXT && pre + 1u == h) ||
        (pb->exit == AIR_JMP && pb->target == h)))
    return 0;
  if (hb->exit != AIR_JNZ) return 0;
  unsigned s_fall = air_jnz_false(hb, h), s_tgt = hb->target;
  if (s_fall >= f->nb || s_tgt >= f->nb)
    return 0;
  int fall_in = air_loop_contains(li, lid, s_fall);
  int tgt_in  = air_loop_contains(li, lid, s_tgt);
  if (fall_in == tgt_in) return 0; /* need exactly one body edge and one exit edge */
  unsigned body_entry = fall_in ? s_fall : s_tgt;
  unsigned exit_blk   = fall_in ? s_tgt  : s_fall;
  if (body_entry == h) return 0; /* single-block header-body loops deferred */

  /* Header must contain only side-effect-free pure ops (cloned into h_first). */
  for (unsigned i = hb->start; i < hb->end; i++) {
    const AirValue *v = &f->v[i];
    if (!air_lf_header_pure(v->op) || air_is_float_type(v->type) ||
        v->type == AIR_SVEC)
      return 0;
  }

  /* Walk the straight-line body chain back to header `h`. */
  unsigned nchain = 0, cur = body_entry, prev = h;
  while (cur != h) {
    if (nchain >= AIR_LF_MAX_CHAIN || !air_loop_contains(li, lid, cur))
      return 0;
    for (unsigned j = 0; j < nchain; j++)
      if (p->chain[j] == cur) return 0;
    if (!air_lf_only_pred(flow, cur, prev)) return 0;
    p->chain[nchain++] = cur;
    const AirBlock *cb = &f->block[cur];
    unsigned next = 0;
    if (cb->exit == AIR_NEXT && cur + 1u < f->nb) next = cur + 1u;
    else if (cb->exit == AIR_JMP && cb->target < f->nb) next = cb->target;
    else return 0; /* decline internal branches/switches/early returns in body */
    prev = cur;
    cur = next;
  }
  if (!nchain || nchain + 1u != lp->block_cnt) return 0;
  if (!air_lf_only_preds2(flow, h, pre, p->chain[nchain - 1]))
    return 0;

  p->head = h;
  p->pre = pre;
  p->body_entry = body_entry;
  p->exit_blk = exit_blk;
  p->nchain = nchain;
  p->header_exit_taken = fall_in ? 1 : 0;
  return 1;
}

static inline int air_lf_match_loop(const AirFunction *f, const AirAaFacts *fa,
                                    const AirLoopInfo *li, uint32_t lid,
                                    AirLoopForward *p) {
  memset(p, 0, sizeof *p);
  if (!air_lf_collect_chain(f, li, lid, p)) return 0;
  unsigned h = p->head;

  /* Flatten body chain value indices in exact execution order and verify
   * every instruction is in the safe allowlist. */
  uint16_t body_ids[AIR_LF_VALUES];
  unsigned nbody = 0;
  for (unsigned ci = 0; ci < p->nchain; ci++) {
    const AirBlock *cb = &f->block[p->chain[ci]];
    for (unsigned i = cb->start; i < cb->end; i++) {
      const AirValue *v = &f->v[i];
      if (!air_lf_body_op_ok(v->op)) return 0;
      if ((v->op == AIR_LOAD || v->op == AIR_STORE) &&
          (air_mem_is_volatile(v) || air_mem_has_unknown_mode(v)))
        return 0;
      if (nbody >= AIR_LF_VALUES) return 0;
      body_ids[nbody++] = (uint16_t)i;
    }
  }

  /* Try each scalar integer load in the body chain as the recurrence read. */
  unsigned tries = AIR_LF_TRIES;
  for (unsigned li_idx = 0; li_idx < nbody && tries; li_idx++) {
    unsigned ld_id = body_ids[li_idx];
    const AirValue *ld = &f->v[ld_id];
    if (!air_scalar_load(ld)) {
      /* The seed moves to the guard's taken edge. Keep writes, division
       * and FP effects ahead of it. Earlier ordinary loads are read-only. */
      if (!air_scalar_pure(ld->op) && ld->op != AIR_LOAD) break;
      continue;
    }
    tries--;
    unsigned w = (unsigned)ld->aux & 15u;

    AirLfAddr ld_a;
    if (!air_lf_parse_addr(f, ld->a, 0, 0, &ld_a) || !ld_a.has_iv)
      continue;
    unsigned iv_slot = ld_a.iv_slot;

    /* Base pointer (if VGET) must be loop-invariant across the entire body. */
    if (ld_a.has_base && ld_a.base_op == AIR_VGET) {
      int base_mut = 0;
      for (unsigned k = 0; k < nbody; k++) {
        const AirValue *v = &f->v[body_ids[k]];
        if (v->op == AIR_VSET && v->imm == ld_a.base_arg) { base_mut = 1; break; }
      }
      if (base_mut) continue;
    }

    /* Straight-line body chain: find the sole VSET(iv_slot) in the loop and
     * classify every body value as pre-increment (0) or post-increment (1).
     * Header is guaranteed VSET-free by air_lf_header_pure(). */
    uint8_t post_iv[AIR_LF_VALUES] = {0};
    unsigned iv_set_pos = UINT_MAX, changes = 0, next_vset = UINT_MAX;
    uint8_t cur_ver = 0;
    for (unsigned k = 0; k < nbody; k++) {
      unsigned i = body_ids[k];
      post_iv[i] = cur_ver;
      if (f->v[i].op == AIR_VSET && (unsigned)f->v[i].imm == iv_slot) {
        cur_ver = 1;
        iv_set_pos = k;
        next_vset = i;
        changes++;
      }
    }
    if (changes != 1 || post_iv[ld_a.iv_get] != 0 || iv_set_pos <= li_idx)
      continue;
    int64_t iv_step = 0;
    int iv_sext4 = 0;
    if (!air_lf_parse_iv_step(f, next_vset, iv_slot, &iv_step, &iv_sext4))
      continue;
    if (iv_step * ld_a.scale != (int64_t)w) continue; /* unit-stride forward only */

    /* Find the matching recurrence store after `ld` in the body chain. */
    unsigned st_pos = UINT_MAX;
    AirLfAddr st_a = {0};
    for (unsigned si = li_idx + 1; si < nbody; si++) {
      unsigned st_id = body_ids[si];
      const AirValue *st = &f->v[st_id];
      if (!air_scalar_store(f, st, w)) continue;
      AirLfAddr cand;
      if (!air_lf_parse_addr(f, st->a, iv_slot, 1, &cand)) continue;
      if (!air_lf_same_base(&ld_a, &cand) || cand.scale != ld_a.scale) continue;
      /* A store after the increment can still use an address formed from
       * the old IV (e.g. a[i++]=v). Compare its defining VGET in body
       * execution order, not the STORE instruction or physical block ID. */
      int64_t expected_off = ld_a.off;
      if (post_iv[cand.iv_get] == 0) {
        if (!air_lf_add_offset(&expected_off, w, 0))
          continue;
      } else if (post_iv[cand.iv_get] != 1)
        continue;
      if (cand.off != expected_off) continue;
      st_pos = si;
      st_a = cand;
      break;
    }
    if (st_pos == UINT_MAX) continue;

    /* For 32-bit signed IVs, require header signed upper-bound proof (and
     * preheader init proof when accessing negative offsets like a[i-1]). */
    if (iv_sext4 || ld_a.iv_sext4 || st_a.iv_sext4) {
      int64_t min_iv_off = (ld_a.off < st_a.off ? ld_a.off : st_a.off) / ld_a.scale;
      if (iv_step != 1 || !air_lf_iv32_safe(f, li, lid, h, p->pre, iv_slot,
                            p->header_exit_taken, min_iv_off))
        continue;
    }

    /* Verify NO other store in the body aliases `ld` or `st`. */
    unsigned st_id = body_ids[st_pos];
    int alias_bad = 0;
    for (unsigned k = 0; k < nbody; k++) {
      unsigned id = body_ids[k];
      if (id == st_id || f->v[id].op != AIR_STORE) continue;
      if (!air_lf_disjoint(f, fa, ld_id, id) || !air_lf_disjoint(f, fa, st_id, id)) {
        alias_bad = 1;
        break;
      }
    }
    if (alias_bad) continue;

    /* Collect all identical loads of `ld_addr` before `st` (and before `iv_set`). */
    memset(p->fwd_loads, 0, sizeof p->fwd_loads);
    unsigned nreads = 0;
    unsigned limit_pos = (st_pos < iv_set_pos) ? st_pos : iv_set_pos;
    for (unsigned k = 0; k < limit_pos; k++) {
      unsigned id = body_ids[k];
      const AirValue *v = &f->v[id];
      if (!air_scalar_load(v) || v->aux != ld->aux || v->type != ld->type)
        continue;
      AirLfAddr qa;
      if (air_lf_parse_addr(f, v->a, iv_slot, 1, &qa) && air_lf_same_addr(&ld_a, &qa)) {
        p->fwd_loads[id] = 1;
        nreads++;
      }
    }
    if (!nreads) continue;

    p->ld = ld_id;
    p->st = st_id;
    p->iv_set = body_ids[iv_set_pos];
    p->iv_slot = iv_slot;
    p->width = w;
    p->iv_step = iv_step;
    p->iv_sext4 = iv_sext4 || ld_a.iv_sext4 || st_a.iv_sext4;
    p->ld_addr = ld_a;
    p->st_addr = st_a;
    p->nreads = nreads;
    return 1;
  }
  return 0;
}

static inline int air_loop_forward_plan(const AirFunction *f, AirLoopForward *p) {
  if (!f || f->nb < 3 || f->nb > AIR_LF_MAX_BLOCKS - 2 || f->nv > AIR_LF_VALUES ||
      f->nvars > AIR_LF_VALUES || f->argc > 64 || f->nasms || f->nswitches ||
      f->ncall_args > AIR_LF_VALUES || f->ncalls > AIR_LF_VALUES || f->x64_place_raw || !f->block)
    return 0;
  int back = 0;
  for (unsigned k = 0; k < f->nb; k++)
    if (air_block_has_backedge(&f->block[k], k)) {
      back = 1;
      break;
    }
  if (!back || !f->v)
    return 0;
  int loads = 0, stores = 0;
  for (unsigned i = 0; i < f->nv; i++) {
    loads |= f->v[i].op == AIR_LOAD;
    stores |= f->v[i].op == AIR_STORE;
    if (f->v[i].op == AIR_LADDR)
      return 0;
  }
  if (!loads || !stores || !air_flow_safe(f))
    return 0;
  AirFlow flow = {0};
  AirLoopInfo li = {0};
  if (!air_flow_build(f, &flow, NULL, 0) || !air_flow_index(&flow) ||
      !air_loop_info_build(f, &flow, &li) || !li.nloops) {
    air_loop_info_free(&li);
    air_flow_free(&flow);
    return 0;
  }
  AirAaFacts fa = {0};
  if (!air_aa_facts_build(f, &fa)) {
    air_loop_info_free(&li);
    air_flow_free(&flow);
    return 0;
  }
  int ok = 0;
  for (uint32_t lid = 0; lid < li.nloops && !ok; lid++) {
    if (!li.loops[lid].preheader_dedicated) continue;
    ok = air_lf_match_loop(f, &fa, &li, lid, p);
  }
  air_aa_facts_dispose(&fa);
  air_loop_info_free(&li);
  air_flow_free(&flow);
  return ok;
}

/* Apply loop-carried forwarding on an owned private trial clone.
 * Appends two blocks:
 *   b_hfirst: pure copy of loop header condition entered from preheader;
 *             exits to exit_blk on zero trips, falls through to b_seed on >=1 trip.
 *   b_seed:   computes ld_addr for the initial IV, executes the exact original
 *             first load into carry_slot, and jumps directly to body_entry.
 * Inside body: replaces ld with VGET(carry_slot) and appends SEXT/ZEXT + VSET
 * right after the preserved store `st`. */
static inline int air_loop_forward_apply(AirFunction *f, const AirLoopForward *p) {
  const AirValue ld = f->v[p->ld];
  const AirBlock orig_h = f->block[p->head];
  unsigned hlen = orig_h.end - orig_h.start;
  unsigned orig_nb = f->nb, orig_nv = f->nv, slot = f->nvars;
  unsigned cap_v = orig_nv + hlen + 16u;
  unsigned cap_b = orig_nb + 2u;

  AirValue *nv = (AirValue *)malloc(cap_v * sizeof *nv);
  AirBlock *nb = (AirBlock *)malloc(cap_b * sizeof *nb);
  if (!nv || !nb) { free(nv); free(nb); return 0; }
  AirVar *vars = (AirVar *)realloc(f->vars, (slot + 1u) * sizeof *vars);
  if (!vars) { free(nv); free(nb); return 0; }
  f->vars = vars; f->varcap = f->nvars = slot + 1u;
  vars[slot] = (AirVar){.type = ld.type};

  unsigned b_hfirst = orig_nb, b_seed = orig_nb + 1u;
  unsigned n = 0, map[AIR_LF_VALUES];

  for (unsigned k = 0; k < orig_nb; k++) {
    AirBlock b = f->block[k];
    unsigned start = b.start, end = b.end;
    b.start = n;
    for (unsigned i = start; i < end; i++) {
      AirValue v = f->v[i];
      map[i] = n;
      int ar = air_arity(v.op);
      if (ar >= 1 || (v.op == AIR_CALL && !f->calls[v.aux].is_short)) v.a = map[v.a];
      if (ar >= 2) v.b = map[v.b];
      if (ar == 3) v.c = map[v.c];
      if (p->fwd_loads[i]) {
        nv[n++] = (AirValue){.op = AIR_VGET, .type = ld.type, .imm = slot, .line = v.line};
        vars[slot].uses++;
      } else {
        nv[n++] = v;
        if (i == p->st) {
          unsigned data = v.b;
          if (p->width < 8u) {
            nv[n++] = (AirValue){
                .op = (ld.aux & 16) ? AIR_SEXT : AIR_ZEXT,
                .type = ld.type, .a = data, .aux = (int)p->width, .line = v.line};
            data = n - 1u;
          }
          nv[n++] = (AirValue){
              .op = AIR_VSET, .type = ld.type, .a = data, .imm = slot, .line = v.line};
          vars[slot].uses++;
        }
      }
    }
    b.end = n;
    if (air_exit_has_value(b.exit)) b.result = map[b.result];
    if (k == p->pre) {
      /* Route preheader unconditionally to the first-trip guard b_hfirst. */
      b.exit = AIR_JMP;
      b.result = 0;
      b.target = b_hfirst;
      air_block_clear_jnz_false(&b);
    }
    nb[k] = b;
  }

  /* Block b_hfirst: pure copy of header test; jumps to exit_blk on zero trips,
   * falls through to b_seed when at least one iteration executes. */
  {
    AirBlock bh = {.start = n, .exit = AIR_JNZ};
    unsigned hmap[AIR_LF_VALUES];
    for (unsigned i = orig_h.start; i < orig_h.end; i++) {
      AirValue v = f->v[i];
      hmap[i] = n;
      int ar = air_arity(v.op);
      if (ar >= 1) v.a = (v.a >= orig_h.start && v.a < orig_h.end) ? hmap[v.a] : map[v.a];
      if (ar >= 2) v.b = (v.b >= orig_h.start && v.b < orig_h.end) ? hmap[v.b] : map[v.b];
      if (ar == 3) v.c = (v.c >= orig_h.start && v.c < orig_h.end) ? hmap[v.c] : map[v.c];
      if (v.op == AIR_VGET) vars[v.imm].uses++;
      nv[n++] = v;
    }
    unsigned cond = (orig_h.result >= orig_h.start && orig_h.result < orig_h.end)
                        ? hmap[orig_h.result] : map[orig_h.result];
    if (!p->header_exit_taken) {
      /* Original JNZ jumped to body_entry on non-zero; invert so JNZ jumps to
       * exit_blk on zero (false) and falls through to b_seed when entering! */
      nv[n++] = (AirValue){.op = AIR_ZERO, .type = AIR_I64, .a = cond};
      cond = n - 1u;
    }
    bh.end = n;
    bh.result = cond;
    bh.target = p->exit_blk;
    nb[b_hfirst] = bh;
  }

  /* Block b_seed: execute the exact original first load into carry_slot, then
   * jump directly into body_entry (skipping head since b_hfirst already passed). */
  {
    AirBlock bs = {.start = n, .exit = AIR_JMP, .target = p->body_entry};
    const AirLfAddr *la = &p->ld_addr;
    unsigned addr = 0;
    unsigned iv_v = n;
    nv[n++] = (AirValue){.op = AIR_VGET, .type = f->vars[la->iv_slot].type, .imm = la->iv_slot};
    vars[la->iv_slot].uses++;
    if (la->has_base) {
      unsigned idx = iv_v;
      if (la->iv_sext4) {
        nv[n++] = nv[idx].type == AIR_I32
            ? (AirValue){.op = AIR_COPY, .type = AIR_I64, .a = idx}
            : (AirValue){.op = AIR_SEXT, .type = AIR_I64, .a = idx, .aux = 4};
        idx = n - 1u;
      }
      if (la->scale != 1) {
        unsigned sh = (unsigned)__builtin_ctz((unsigned)la->scale);
        unsigned im = n;
        nv[n++] = (AirValue){.op = AIR_IMM, .type = AIR_I64, .imm = sh};
        nv[n++] = (AirValue){.op = AIR_SHL, .type = AIR_I64, .a = idx, .b = im};
        idx = n - 1u;
      }
      AirValue bv = f->v[la->base_pos];
      unsigned base_v = n;
      nv[n++] = bv;
      if (bv.op == AIR_VGET) vars[bv.imm].uses++;
      nv[n++] = (AirValue){.op = AIR_ADD, .type = AIR_U64, .a = base_v, .b = idx};
      addr = n - 1u;
    } else {
      addr = iv_v;
    }
    if (la->off != 0) {
      unsigned im = n;
      nv[n++] = (AirValue){.op = AIR_IMM, .type = AIR_U64, .imm = (uint64_t)la->off};
      nv[n++] = (AirValue){.op = AIR_ADD, .type = AIR_U64, .a = addr, .b = im};
      addr = n - 1u;
    }
    AirValue first_ld = ld;
    first_ld.a = addr;
    unsigned ld_v = n;
    nv[n++] = first_ld;
    nv[n++] = (AirValue){.op = AIR_VSET, .type = ld.type, .a = ld_v, .imm = slot, .line = ld.line};
    vars[slot].uses++;
    bs.end = n;
    nb[b_seed] = bs;
  }

  for (unsigned j = 0; j < f->ncall_args; j++)
    f->call_args[j].val = map[f->call_args[j].val];
  for (unsigned j = 0; j < f->ncalls; j++)
    if (f->calls[j].has_vargc_val)
      f->calls[j].vargc_val = map[f->calls[j].vargc_val];
  free(f->v); free(f->block);
  f->v = nv; f->nv = n; f->vcap = cap_v;
  f->block = nb; f->nb = cap_b; f->bcap = cap_b;
  return f->skip_verify || air_valid(f);
}
