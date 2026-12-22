/* Opt-in counted-loop vectorization over contiguous memory.
 *
 * This generalizes the bounded frame-loop widening in block_vectorize.h to
 * loops whose arrays live anywhere in memory. It recognizes unit-stride
 * counted loops with one of three shapes:
 *
 *   map     a[i] = b[i] OP c[i]   (or b[i] OP invariant, or a copy)
 *   fill    a[i] = invariant
 *   reduce  acc = acc OP a[i]     (xor/add directly, min/max through select)
 *
 * Legality is proved before any rewrite: the loop must be a natural loop with
 * one preheader, the induction variable starts at zero and steps by one, the
 * limit is loop-invariant, every address is base + i*width, and the only
 * memory effects are the recognized ones. Destination/source ranges that are
 * not statically disjoint get a one-time runtime overlap guard in the vector
 * preheader; failure branches to the untouched scalar header. The trip count
 * is split into complete 16-byte chunks plus the original scalar remainder
 * loop, so exact counts and peeled tails share one shape.
 *
 * The emitted IR stays target independent: AIR_V128_BIN_MEM for bitwise
 * shapes and AIR_V128_LANE_MEM for lane arithmetic/min/max. The backend picks
 * the instruction sequence. The pass is a no-op unless f->loop_vectorize is
 * set and is never run on the JIT path.
 */
#pragma once
#include "block_vectorize.h"

enum {
  AIR_CV_MAX_BODY = 96,
  AIR_CV_MAX_FUNCTION = 8192,
  AIR_CV_MAX_NEW_VALUES = 4096,
  AIR_CV_MIN_CHUNKS = 2,
  /* Independent chunks per vector iteration amortize the loop-carried
   * index/test work. The scalar remainder loop peels up to unroll*lanes-1. */
  AIR_CV_UNROLL = 4
};

typedef enum { AIR_CV_MAP, AIR_CV_FILL, AIR_CV_REDUCE } AirCvKind;

typedef struct {
  unsigned head, body, pre, index;
  unsigned width, lanes, step;
  AirCvKind kind;
  unsigned limit_id;       /* Re-emittable header limit value. */
  unsigned dst, lhs, rhs;  /* Base value ids; UINT_MAX means private scratch. */
  unsigned broadcast;      /* Value stored into scratch, or UINT_MAX. */
  unsigned acc_slot;       /* Reduction accumulator slot. */
  AirVecBitOp bit;         /* BIN_MEM operation when lane < 0. */
  int lane;                /* AirVecLaneOp, or -1 for BIN_MEM. */
  int red_signed;
  int needs_scratch;
  unsigned scratch_bytes;  /* Unroll accumulators, or one broadcast block. */
  int64_t scratch;         /* Frame offset of the private scratch. */
} AirCvPlan;

static int air_cv_width(const AirValue *v) {
  return v->op == AIR_IMM && air_int_width(v->type) == 64;
}

static int air_cv_imm(const AirFunction *f, unsigned id, uint64_t imm) {
  const AirValue *v = &f->v[id];
  return air_cv_width(v) && v->imm == imm;
}

/* Values that can be re-emitted in a new block without moving their
 * definition: AIR operands are block-local, so cross-block reuse has to go
 * through one of these roots or an AirVar slot. */
static int air_cv_root(const AirFunction *f, unsigned id, unsigned index) {
  const AirValue *v = &f->v[id];
  switch (v->op) {
  case AIR_FRAME_ADDR: case AIR_ARG: case AIR_IMM:
  case AIR_DATA_ADDR: case AIR_SHORT_ADDR: case AIR_PIN_GET: case AIR_PIN_ADDR:
    return air_int_width(v->type) == 64;
  case AIR_VGET:
    return v->imm != index && air_int_width(v->type) == 64;
  default:
    return 0;
  }
}

static unsigned air_cv_reemit(AirFunction *w, const AirFunction *f, unsigned id) {
  return air_vec_emit(w, f->v[id]);
}

static int air_cv_scaled_index(const AirFunction *f, unsigned id, unsigned index,
                               unsigned width) {
  const AirValue *v = &f->v[id];
  int is_index = v->op == AIR_VGET && v->imm == index;
  if (is_index) return width == 1;
  if (v->op == AIR_SHL) {
    const AirValue *base = &f->v[v->a], *n = &f->v[v->b];
    return base->op == AIR_VGET && base->imm == index && air_cv_width(n) &&
           n->imm == (unsigned)__builtin_ctz(width);
  }
  if (v->op == AIR_MUL) {
    const AirValue *a = &f->v[v->a], *b = &f->v[v->b];
    if (a->op == AIR_VGET && a->imm == index)
      return air_cv_imm(f, v->b, width);
    if (b->op == AIR_VGET && b->imm == index)
      return air_cv_imm(f, v->a, width);
  }
  return 0;
}

/* Match addr == base + i*width and report the base root. */
static int air_cv_address(const AirFunction *f, unsigned id, unsigned index,
                          unsigned width, unsigned *base) {
  const AirValue *addr = &f->v[id];
  if (addr->op != AIR_ADD || air_int_width(addr->type) != 64) return 0;
  for (unsigned swap = 0; swap < 2; ++swap) {
    unsigned scaled = swap ? addr->b : addr->a;
    unsigned root = swap ? addr->a : addr->b;
    if (!air_cv_scaled_index(f, scaled, index, width)) { continue; }
    if (!air_cv_root(f, root, index)) { continue; }
    *base = root;
    return 1;
  }
  return 0;
}

static unsigned air_cv_block_of(const AirFunction *f, unsigned id) {
  for (unsigned k = 0; k < f->nb; ++k)
    if (id >= f->block[k].start && id < f->block[k].end) return k;
  return UINT_MAX;
}

/* Match one loop and classify its body without changing anything. */
static int air_cv_match(const AirFunction *f, const AirCfg *cfg,
                        const uint64_t *pred, unsigned head, AirCvPlan *p) {
  const AirBlock *h = &f->block[head];
  if (h->exit != AIR_JNZ || h->target == head + 1 || h->end - h->start > 12)
    return 0;
  const AirValue *cmp = &f->v[h->result];
  if (cmp->op != AIR_ICMP || (cmp->type != AIR_BOOL && air_int_width(cmp->type) != 64))
    return 0;
  unsigned body;
  switch (cmp->aux) {
  case AIR_CC_SLT: case AIR_CC_ULT: body = h->target; break;
  case AIR_CC_SGE: case AIR_CC_UGE: body = head + 1; break;
  default: return 0;
  }
  if (!body || body == head || pred[body] != air_cfg_bit(head) ||
      !(pred[head] & air_cfg_bit(body))) return 0;
  uint64_t pre_set = pred[head] & ~air_cfg_bit(body);
  if (!pre_set || (pre_set & (pre_set - 1))) return 0;
  unsigned pre = air_cfg_take(&pre_set);
  if (pre == head || !(air_cfg_dominator_chain(cfg, head) & air_cfg_bit(pre)))
    return 0;
  const AirBlock *b = &f->block[body];
  if (b->exit != AIR_JMP || b->target != head ||
      b->end - b->start > AIR_CV_MAX_BODY) return 0;
  const AirValue *index = &f->v[cmp->a];
  if (index->op != AIR_VGET || air_int_width(index->type) != 64 ||
      air_int_width(f->vars[index->imm].type) != 64) return 0;
  unsigned slot = index->imm;
  const unsigned init = air_vec_find_set(f, pre, slot);
  if (init == UINT_MAX || !air_cv_imm(f, init, 0)) return 0;
  const AirValue *limit = &f->v[cmp->b];
  if (air_int_width(limit->type) != 64) return 0;
  if (limit->op == AIR_VGET) {
    if (limit->imm == slot) return 0;
    unsigned set = UINT_MAX;
    for (unsigned k = 0; k < f->nb; ++k) {
      const AirBlock *q = &f->block[k];
      if (k == body || k == head) {
        for (unsigned i = q->start; i < q->end; ++i)
          if (f->v[i].op == AIR_VSET && f->v[i].imm == limit->imm) return 0;
      }
      for (unsigned i = q->start; i < q->end; ++i)
        if (f->v[i].op == AIR_VSET && f->v[i].imm == limit->imm) {
          if (set != UINT_MAX) return 0;
          set = i;
        }
    }
    if (set == UINT_MAX || !(air_cfg_dominator_chain(cfg, head) &
                            air_cfg_bit(air_cv_block_of(f, set)))) return 0;
  } else if (limit->op != AIR_IMM && limit->op != AIR_ARG) {
    return 0;
  }

  /* Classify the body. Pure address/arithmetic values are allowed; memory
   * effects and slot writes are counted and then checked per shape. */
  unsigned loads[4], stores[4], sets[6];
  unsigned nloads = 0, nstores = 0, nsets = 0;
  for (unsigned i = b->start; i < b->end; ++i) {
    const AirValue *v = &f->v[i];
    switch (v->op) {
    case AIR_NOP: case AIR_VGET: case AIR_IMM: case AIR_FRAME_ADDR:
    case AIR_ARG: case AIR_ADD: case AIR_MUL: case AIR_SHL:
    case AIR_AND: case AIR_OR: case AIR_XOR: case AIR_SUB:
    case AIR_COPY: case AIR_ICMP: case AIR_SELECT:
    case AIR_ZEXT: case AIR_SEXT:
      break;
    case AIR_LOAD:
      if (air_mem_is_volatile(v) || air_mem_has_unknown_mode(v) ||
          nloads == 4) return 0;
      loads[nloads++] = i;
      break;
    case AIR_STORE:
      if (air_mem_is_volatile(v) || air_mem_has_unknown_mode(v) ||
          nstores == 4) return 0;
      stores[nstores++] = i;
      break;
    case AIR_VSET:
      if (nsets == 6) return 0;
      sets[nsets++] = i;
      break;
    default:
      return 0;
    }
  }

  /* The induction update must be i = i + 1. */
  unsigned iv_set = UINT_MAX;
  for (unsigned j = 0; j < nsets; ++j) {
    const AirValue *s = &f->v[sets[j]];
    if (s->imm != slot) continue;
    if (iv_set != UINT_MAX) return 0;
    iv_set = sets[j];
  }
  if (iv_set == UINT_MAX) return 0;
  const AirValue *inc = &f->v[f->v[iv_set].a];
  if (inc->op != AIR_ADD || air_int_width(inc->type) != 64) return 0;
  {
    unsigned other;
    const AirValue *one = air_vec_immediate_operand(f, inc, &other);
    if (!one || one->op != AIR_IMM || one->imm != 1 ||
        f->v[other].op != AIR_VGET || f->v[other].imm != slot) return 0;
  }

  p->head = head; p->body = body; p->pre = pre; p->index = slot;
  p->limit_id = cmp->b;
  p->lane = -1; p->red_signed = 0;
  p->needs_scratch = 0; p->scratch_bytes = 0; p->scratch = 0; p->acc_slot = UINT_MAX;
  p->dst = p->lhs = p->rhs = p->broadcast = UINT_MAX;

  if (nstores == 1 && nloads <= 2) {
    const AirValue *st = &f->v[stores[0]];
    unsigned width = (unsigned)st->aux;
    if (width != 1 && width != 2 && width != 4 && width != 8) return 0;
    unsigned val = st->b;
    if (!air_cv_address(f, st->a, slot, width, &p->dst)) return 0;
    if (nloads == 0) {
      if (!air_cv_root(f, val, slot)) return 0;
      p->kind = AIR_CV_FILL; p->width = width; p->lanes = 16 / width;
      p->broadcast = val; p->needs_scratch = 1; p->scratch_bytes = 16;
      if (nsets != 1) return 0;
      return 1;
    }
    for (unsigned j = 0; j < nloads; ++j) {
      const AirValue *l = &f->v[loads[j]];
      if (((unsigned)l->aux & 15u) != width || air_mem_is_volatile(l) ||
          air_mem_has_unknown_mode(l)) return 0;
    }
    if (nloads == 1) {
      unsigned base;
      if (!air_cv_address(f, f->v[loads[0]].a, slot, width, &base)) return 0;
      const AirValue *bin = val == loads[0] ? NULL : &f->v[val];
      p->kind = AIR_CV_MAP; p->width = width; p->lanes = 16 / width;
      p->lhs = base;
      if (!bin) { /* a[i] = b[i]: OR with itself is a copy. */
        p->rhs = base; p->bit = AIR_VEC_OR;
      } else {
        if (bin->op != AIR_AND && bin->op != AIR_OR && bin->op != AIR_XOR &&
            bin->op != AIR_ADD && bin->op != AIR_SUB) return 0;
        unsigned other = UINT_MAX;
        if (bin->op == AIR_SUB) {
          if (bin->a != loads[0] || !air_cv_root(f, bin->b, slot)) return 0;
          other = bin->b;
        } else if (bin->a == loads[0] && air_cv_root(f, bin->b, slot)) {
          other = bin->b;
        } else if (bin->b == loads[0] && air_cv_root(f, bin->a, slot)) {
          other = bin->a;
        } else return 0;
        if (other != UINT_MAX) { /* Invariant operand: broadcast it once. */
          p->broadcast = other; p->rhs = UINT_MAX; p->needs_scratch = 1;
          p->scratch_bytes = 16;
        } else {
          p->rhs = base;
        }
        if (bin->op == AIR_ADD || bin->op == AIR_SUB) {
          p->lane = bin->op == AIR_ADD ? AIR_LANE_ADD : AIR_LANE_SUB;
        } else {
          p->bit = bin->op == AIR_AND ? AIR_VEC_AND :
                   bin->op == AIR_OR ? AIR_VEC_OR : AIR_VEC_XOR;
        }
      }
      if (nsets != 1) return 0;
      return 1;
    }
    /* Two loads: a[i] = b[i] OP c[i]. */
    const AirValue *bin = &f->v[val];
    if (bin->op != AIR_AND && bin->op != AIR_OR && bin->op != AIR_XOR &&
        bin->op != AIR_ADD && bin->op != AIR_SUB) return 0;
    unsigned x = bin->a, y = bin->b;
    if (!((x == loads[0] && y == loads[1]) || (x == loads[1] && y == loads[0])))
      return 0;
    unsigned bx, by;
    if (!air_cv_address(f, f->v[x].a, slot, width, &bx) ||
        !air_cv_address(f, f->v[y].a, slot, width, &by)) return 0;
    p->lhs = bx; p->rhs = by;
    p->kind = AIR_CV_MAP; p->width = width; p->lanes = 16 / width;
    if (bin->op == AIR_ADD || bin->op == AIR_SUB) {
      p->lane = bin->op == AIR_ADD ? AIR_LANE_ADD : AIR_LANE_SUB;
    } else {
      p->bit = bin->op == AIR_AND ? AIR_VEC_AND :
               bin->op == AIR_OR ? AIR_VEC_OR : AIR_VEC_XOR;
    }
    if (nsets != 1) return 0;
    return 1;
  }

  if (nstores == 0 && nloads == 1) {
    const AirValue *ld = &f->v[loads[0]];
    unsigned width = (unsigned)ld->aux & 15u;
    int load_signed = ((unsigned)ld->aux & 16u) != 0;
    if (width != 1 && width != 2 && width != 4 && width != 8) { return 0; }
    unsigned base;
    if (!air_cv_address(f, ld->a, slot, width, &base)) { return 0; }
    unsigned acc_slot = UINT_MAX, acc_set = UINT_MAX;
    for (unsigned j = 0; j < nsets; ++j) {
      if (sets[j] == iv_set) continue;
      if (acc_set != UINT_MAX) return 0;
      acc_set = sets[j];
      acc_slot = f->v[sets[j]].imm;
    }
    if (acc_set == UINT_MAX || acc_slot == slot) { return 0; }
    unsigned acc_read = UINT_MAX;
    for (unsigned i = f->v[acc_set].a; i-- > b->start;)
      if (f->v[i].op == AIR_VGET && f->v[i].imm == acc_slot) { acc_read = i; break; }
    if (acc_read == UINT_MAX) { return 0; }
    const AirValue *x = &f->v[f->v[acc_set].a];
    int lane = -1;
    if (x->op == AIR_XOR || x->op == AIR_ADD) {
      if (!((x->a == loads[0] && x->b == acc_read) ||
            (x->b == loads[0] && x->a == acc_read))) return 0;
      lane = x->op == AIR_ADD ? AIR_LANE_ADD : AIR_LANE_XOR;
      if (x->op == AIR_ADD && width != 8) return 0; /* exact modular sum */
      if (x->op == AIR_XOR && width != 8 && load_signed) return 0;
    } else if (x->op == AIR_SELECT) {
      const AirValue *cond = &f->v[x->a];
      if (cond->op != AIR_ICMP) return 0;
      unsigned a = cond->a, b = cond->b;
      if (!((a == loads[0] && b == acc_read) || (a == acc_read && b == loads[0])))
        return 0;
      int gt = cond->aux == AIR_CC_SGT || cond->aux == AIR_CC_UGT;
      int lt = cond->aux == AIR_CC_SLT || cond->aux == AIR_CC_ULT;
      if (!gt && !lt) return 0;
      int csigned = cond->aux == AIR_CC_SGT || cond->aux == AIR_CC_SLT;
      if (width != 8 && csigned != load_signed) return 0;
      int sel_load_true = x->b == loads[0];
      int sel_acc_true = x->b == acc_read;
      if (!sel_load_true && !sel_acc_true) return 0;
      /* cond compares (a,b); true arm is x->b, false arm x->c. */
      int cond_means_first_less = lt;
      int load_is_first = a == loads[0];
      int result_is_min;
      if (sel_load_true) result_is_min = (load_is_first == cond_means_first_less);
      else result_is_min = !(load_is_first == cond_means_first_less);
      lane = result_is_min ? (csigned ? AIR_LANE_MIN_S : AIR_LANE_MIN_U)
                           : (csigned ? AIR_LANE_MAX_S : AIR_LANE_MAX_U);
      p->red_signed = csigned;
      if (csigned != load_signed && width != 8) return 0;
    } else return 0;
    p->kind = AIR_CV_REDUCE; p->width = width; p->lanes = 16 / width;
    p->lhs = base; p->acc_slot = acc_slot; p->lane = lane;
    p->needs_scratch = 1; p->scratch_bytes = 16 * AIR_CV_UNROLL;
    return 1;
  }
  return 0;
}

static int air_cv_lane_supported(AirTarget target, const AirCvPlan *p) {
  if (p->lane < 0) return 1; /* BIN_MEM is lowered by every vector target. */
  if (target != AIR_TARGET_X64_SYSV && target != AIR_TARGET_X64_WIN64) return 0;
  switch (p->lane) {
  case AIR_LANE_ADD: case AIR_LANE_SUB:
  case AIR_LANE_XOR: case AIR_LANE_AND: case AIR_LANE_OR:
    return 1;
  case AIR_LANE_MIN_U: case AIR_LANE_MAX_U:
    return p->width == 1;
  case AIR_LANE_MIN_S: case AIR_LANE_MAX_S:
    return p->width == 2;
  default:
    return 0;
  }
}

/* Two root values denote the same address when they are the same argument,
 * slot read or frame offset even if the frontend emitted them twice. */
static int air_cv_same_root(const AirFunction *f, unsigned a, unsigned b) {
  if (a == b) return 1;
  const AirValue *x = &f->v[a], *y = &f->v[b];
  if (x->op != y->op) return 0;
  switch (x->op) {
  case AIR_ARG: case AIR_VGET: case AIR_FRAME_ADDR:
    return x->imm == y->imm;
  default:
    return 0;
  }
}

static int air_cv_static_disjoint(const AirFunction *f, unsigned a, unsigned b) {
  if (air_cv_same_root(f, a, b)) return 1;
  const AirValue *x = &f->v[a], *y = &f->v[b];
  if (x->op != AIR_FRAME_ADDR || y->op != AIR_FRAME_ADDR) return 0;
  int64_t xo = -(int64_t)(UINT64_C(0) - x->imm);
  int64_t yo = -(int64_t)(UINT64_C(0) - y->imm);
  int64_t d = xo - yo;
  return d >= f->frame_size || d <= -(int64_t)f->frame_size;
}

/* Emit the guard block: trip-count, overflow and overlap checks. */
static void air_cv_emit_guard(AirFunction *w, const AirFunction *f,
                             const AirCvPlan *p, unsigned *fail_out) {
  unsigned n = air_cv_reemit(w, f, p->limit_id);
  unsigned fail;
#define CV_OR_FAIL(cond) do { \
    unsigned _c = (cond); \
    if (fail == UINT_MAX) fail = _c; \
    else fail = air_vec_emit(w, (AirValue){.op = AIR_OR, .type = AIR_BOOL, \
                                           .a = fail, .b = _c}); \
  } while (0)
  fail = UINT_MAX;
  /* The scalar header's predicate, not the AIR storage type, determines
   * signedness. The vector trip count must fit both that domain and a
   * non-wrapping byte extent. For width 1 the extent alone is not enough. */
  const int cc = f->v[f->block[p->head].result].aux;
  uint64_t max_count = UINT64_MAX / p->width;
  if ((cc == AIR_CC_SLT || cc == AIR_CC_SGE) && max_count > INT64_MAX)
    max_count = INT64_MAX;
  unsigned min = air_vec_emit(w, (AirValue){.op = AIR_IMM, .type = AIR_U64,
      .imm = (uint64_t)p->step * AIR_CV_MIN_CHUNKS});
  CV_OR_FAIL(air_vec_emit(w, (AirValue){.op = AIR_ICMP, .type = AIR_BOOL,
      .a = n, .b = min, .aux = AIR_CC_ULT}));
  unsigned maxn = air_vec_emit(w, (AirValue){.op = AIR_IMM, .type = AIR_U64,
      .imm = max_count});
  CV_OR_FAIL(air_vec_emit(w, (AirValue){.op = AIR_ICMP, .type = AIR_BOOL,
      .a = n, .b = maxn, .aux = AIR_CC_UGT}));
  unsigned widthv = air_vec_emit(w, (AirValue){.op = AIR_IMM, .type = AIR_U64,
                                               .imm = p->width});
  unsigned ext = air_vec_emit(w, (AirValue){.op = AIR_MUL, .type = AIR_U64,
                                            .a = n, .b = widthv});
  unsigned maxv = air_vec_emit(w, (AirValue){.op = AIR_IMM, .type = AIR_U64,
                                             .imm = UINT64_MAX});
  unsigned hi = air_vec_emit(w, (AirValue){.op = AIR_SUB, .type = AIR_U64,
                                           .a = maxv, .b = ext});
  unsigned bases[4] = {p->dst, p->lhs, p->rhs, UINT_MAX};
  unsigned roots[5], nroots = 0;
  for (unsigned j = 0; j < 4; ++j) {
    if (bases[j] == UINT_MAX) continue;
    unsigned k;
    for (k = 0; k < nroots && !air_cv_same_root(f, roots[k], bases[j]); ++k) {}
    if (k == nroots) roots[nroots++] = bases[j];
  }
  for (unsigned j = 0; j <= nroots; ++j) {
    unsigned base;
    if (j < nroots) base = air_cv_reemit(w, f, roots[j]);
    else if (p->needs_scratch)
      base = air_vec_emit(w, (AirValue){.op = AIR_FRAME_ADDR, .type = AIR_U64,
                                        .imm = (uint64_t)p->scratch});
    else break;
    CV_OR_FAIL(air_vec_emit(w, (AirValue){.op = AIR_ICMP, .type = AIR_BOOL,
        .a = base, .b = hi, .aux = AIR_CC_UGT}));
  }
  /* Overlap of every write range with every read range (writes are the first
   * base for map/fill and the scratch for reductions). */
  unsigned writes[2], nwrites = 0;
  if (p->kind == AIR_CV_REDUCE || p->kind == AIR_CV_FILL) {
    writes[nwrites++] = UINT_MAX; /* scratch */
  }
  if (p->kind != AIR_CV_REDUCE) writes[nwrites++] = p->dst;
  unsigned reads[2], nreads = 0;
  if (p->kind == AIR_CV_REDUCE) reads[nreads++] = p->lhs;
  if (p->kind == AIR_CV_FILL) reads[nreads++] = UINT_MAX;
  if (p->kind == AIR_CV_MAP) {
    reads[nreads++] = p->lhs;
    if (p->rhs != p->lhs) reads[nreads++] = p->rhs;
  }
  for (unsigned i = 0; i < nwrites; ++i)
    for (unsigned j = 0; j < nreads; ++j) {
      unsigned wa = writes[i], ra = reads[j];
      /* Exact element-wise in-place is safe: a chunk snapshots both reads. */
      if ((wa == UINT_MAX) == (ra == UINT_MAX) &&
          (wa == UINT_MAX || air_cv_same_root(f, wa, ra))) continue;
      if (wa != UINT_MAX && ra != UINT_MAX && air_cv_static_disjoint(f, wa, ra))
        continue;
      unsigned wv = wa == UINT_MAX
          ? air_vec_emit(w, (AirValue){.op = AIR_FRAME_ADDR, .type = AIR_U64,
                                       .imm = (uint64_t)p->scratch})
          : air_cv_reemit(w, f, wa);
      unsigned rv = ra == UINT_MAX
          ? air_vec_emit(w, (AirValue){.op = AIR_FRAME_ADDR, .type = AIR_U64,
                                       .imm = (uint64_t)p->scratch})
          : air_cv_reemit(w, f, ra);
      unsigned d1 = air_vec_emit(w, (AirValue){.op = AIR_SUB, .type = AIR_U64,
                                               .a = wv, .b = rv});
      unsigned o1 = air_vec_emit(w, (AirValue){.op = AIR_ICMP, .type = AIR_BOOL,
          .a = d1, .b = ext, .aux = AIR_CC_ULT});
      CV_OR_FAIL(o1);
      unsigned d2 = air_vec_emit(w, (AirValue){.op = AIR_SUB, .type = AIR_U64,
                                               .a = rv, .b = wv});
      unsigned o2 = air_vec_emit(w, (AirValue){.op = AIR_ICMP, .type = AIR_BOOL,
          .a = d2, .b = ext, .aux = AIR_CC_ULT});
      CV_OR_FAIL(o2);
    }
#undef CV_OR_FAIL
  *fail_out = fail;
}

static unsigned air_cv_identity(const AirCvPlan *p) {
  uint64_t mask = p->width == 8 ? ~UINT64_C(0)
                               : (UINT64_C(1) << (p->width * 8)) - 1;
  switch (p->lane) {
  case AIR_LANE_MIN_S: return (mask >> 1);
  case AIR_LANE_MAX_S: return (mask ^ (mask >> 1));
  case AIR_LANE_MIN_U: return mask;
  default: return 0;
  }
}

static void air_cv_emit_init(AirFunction *w, const AirFunction *f,
                             const AirCvPlan *p) {
  unsigned blocks = p->kind == AIR_CV_REDUCE ? AIR_CV_UNROLL : 1;
  for (unsigned j = 0; j < p->lanes * blocks; ++j) {
    unsigned addr = air_vec_emit(w, (AirValue){.op = AIR_FRAME_ADDR, .type = AIR_U64,
        .imm = (uint64_t)(p->scratch + (int64_t)j * p->width)});
    unsigned val;
    if (p->broadcast != UINT_MAX) val = air_cv_reemit(w, f, p->broadcast);
    else val = air_vec_emit(w, (AirValue){.op = AIR_IMM, .type = AIR_U64,
                                         .imm = air_cv_identity(p)});
    air_vec_emit(w, (AirValue){.op = AIR_STORE, .type = AIR_U64, .a = addr,
                               .b = val, .aux = (int)p->width});
  }
}

static unsigned air_cv_scaled(AirFunction *w, unsigned i, unsigned width) {
  if (width == 1) return i;
  unsigned k = air_vec_emit(w, (AirValue){.op = AIR_IMM, .type = AIR_U64,
                                          .imm = (unsigned)__builtin_ctz(width)});
  return air_vec_emit(w, (AirValue){.op = AIR_SHL, .type = AIR_U64, .a = i, .b = k});
}

static unsigned air_cv_addr(AirFunction *w, const AirFunction *f, unsigned base,
                            unsigned offset) {
  unsigned b = air_cv_reemit(w, f, base);
  return air_vec_emit(w, (AirValue){.op = AIR_ADD, .type = AIR_U64, .a = b, .b = offset});
}

static unsigned air_cv_scratch(AirFunction *w, const AirCvPlan *p) {
  return air_vec_emit(w, (AirValue){.op = AIR_FRAME_ADDR, .type = AIR_U64,
                                    .imm = (uint64_t)p->scratch});
}

/* Emit one 16-byte chunk and the induction bump; returns the new index value. */
static unsigned air_cv_emit_chunk(AirFunction *w, const AirFunction *f,
                                 const AirCvPlan *p) {
  unsigned i = air_vec_emit(w, (AirValue){.op = AIR_VGET, .type = AIR_U64,
                                          .imm = p->index});
  unsigned off0 = air_cv_scaled(w, i, p->width);
  for (unsigned u = 0; u < AIR_CV_UNROLL; ++u) {
  unsigned off = u ? air_vec_emit(w, (AirValue){.op = AIR_ADD, .type = AIR_U64,
      .a = off0, .b = air_vec_emit(w, (AirValue){.op = AIR_IMM, .type = AIR_U64,
                                                .imm = (uint64_t)u * 16})})
                   : off0;
  if (p->kind == AIR_CV_REDUCE) {
    unsigned src = air_cv_addr(w, f, p->lhs, off);
    unsigned acc = air_vec_emit(w, (AirValue){.op = AIR_FRAME_ADDR, .type = AIR_U64,
        .imm = (uint64_t)(p->scratch + (int64_t)u * 16)});
    if (p->lane == AIR_LANE_XOR) {
      air_vec_emit(w, (AirValue){.op = AIR_V128_BIN_MEM, .type = AIR_U64,
                                 .a = acc, .b = acc, .c = src, .aux = AIR_VEC_XOR});
    } else {
      unsigned aux = (unsigned)p->lane | AIR_LANE_ACCUMULATE;
      air_vec_emit(w, (AirValue){.op = AIR_V128_LANE_MEM, .type = AIR_U64,
                                 .a = acc, .b = src, .c = src, .aux = (int)aux,
                                 .imm = p->width});
    }
  } else {
    unsigned dst = air_cv_addr(w, f, p->dst, off);
    if (p->kind == AIR_CV_FILL) {
      unsigned sc = air_cv_scratch(w, p);
      air_vec_emit(w, (AirValue){.op = AIR_V128_BIN_MEM, .type = AIR_U64,
                                 .a = dst, .b = sc, .c = sc, .aux = AIR_VEC_OR});
    } else {
      unsigned lhs = air_cv_addr(w, f, p->lhs, off);
      unsigned rhs = p->rhs == UINT_MAX ? air_cv_scratch(w, p)
                                        : air_cv_addr(w, f, p->rhs, off);
      if (p->lane < 0) {
        air_vec_emit(w, (AirValue){.op = AIR_V128_BIN_MEM, .type = AIR_U64,
                                   .a = dst, .b = lhs, .c = rhs, .aux = p->bit});
      } else {
        air_vec_emit(w, (AirValue){.op = AIR_V128_LANE_MEM, .type = AIR_U64,
                                   .a = dst, .b = lhs, .c = rhs, .aux = p->lane,
                                   .imm = p->width});
      }
    }
  }
  }
  unsigned step = air_vec_emit(w, (AirValue){.op = AIR_IMM, .type = AIR_U64,
                                             .imm = p->step});
  unsigned next = air_vec_emit(w, (AirValue){.op = AIR_ADD, .type = AIR_U64,
                                             .a = i, .b = step});
  air_vec_emit(w, (AirValue){.op = AIR_VSET, .type = AIR_U64, .a = next,
                             .imm = p->index});
  return next;
}

static void air_cv_emit_fold(AirFunction *w, const AirCvPlan *p) {
  unsigned acc = air_vec_emit(w, (AirValue){.op = AIR_VGET, .type = AIR_U64,
                                            .imm = p->acc_slot});
  for (unsigned j = 0; j < p->lanes * AIR_CV_UNROLL; ++j) {
    unsigned addr = air_vec_emit(w, (AirValue){.op = AIR_FRAME_ADDR, .type = AIR_U64,
        .imm = (uint64_t)(p->scratch + (int64_t)j * p->width)});
    int aux = (int)p->width | (p->red_signed ? 16 : 0);
    unsigned lane = air_vec_emit(w, (AirValue){.op = AIR_LOAD, .type = AIR_U64,
                                               .a = addr, .aux = aux});
    if (p->lane == AIR_LANE_XOR) {
      acc = air_vec_emit(w, (AirValue){.op = AIR_XOR, .type = AIR_U64,
                                       .a = acc, .b = lane});
    } else if (p->lane == AIR_LANE_ADD) {
      acc = air_vec_emit(w, (AirValue){.op = AIR_ADD, .type = AIR_U64,
                                       .a = acc, .b = lane});
    } else {
      int cc = p->lane == AIR_LANE_MIN_S ? AIR_CC_SLT :
               p->lane == AIR_LANE_MAX_S ? AIR_CC_SGT :
               p->lane == AIR_LANE_MIN_U ? AIR_CC_ULT : AIR_CC_UGT;
      unsigned cmp = air_vec_emit(w, (AirValue){.op = AIR_ICMP, .type = AIR_BOOL,
                                                .a = acc, .b = lane, .aux = cc});
      acc = air_vec_emit(w, (AirValue){.op = AIR_SELECT, .type = AIR_U64,
                                       .a = cmp, .b = acc, .c = lane});
    }
  }
  air_vec_emit(w, (AirValue){.op = AIR_VSET, .type = AIR_U64, .a = acc,
                             .imm = p->acc_slot});
}

static unsigned air_cv_shift(unsigned head, unsigned k, unsigned inserted) {
  return k < head ? k : k + inserted;
}

/* Clone f into w, inserting the vector blocks before the matched header. */
static int air_cv_transform(const AirFunction *f, AirFunction *w,
                            const AirCvPlan *p) {
  unsigned inserted = 2 + (p->kind == AIR_CV_REDUCE ? 1 : 0) +
                      (p->needs_scratch ? 1 : 0);
  /* guard [init] vector [fold] */
  *w = *f;
  w->nv = w->nb = 0;
  w->vcap = f->nv + AIR_CV_MAX_NEW_VALUES;
  w->bcap = f->nb + inserted;
  w->frame_size = f->frame_size + (p->needs_scratch ? (int)p->scratch_bytes : 0);
  w->block_counts = NULL;
  w->branch_prob = NULL;
  w->v = (AirValue *)malloc(w->vcap * sizeof *w->v);
  w->block = (AirBlock *)malloc(w->bcap * sizeof *w->block);
  if (!w->v || !w->block) goto fail;

  unsigned scalar_header = p->head + inserted;
  unsigned guard = p->head;
  unsigned init = guard + 1;
  unsigned vec = init + (p->needs_scratch ? 1 : 0);
  unsigned fold = vec + 1;

  for (unsigned k = 0; k < f->nb; ++k) {
    if (k == p->head) {
      unsigned start = w->nv;
      unsigned fail;
      air_cv_emit_guard(w, f, p, &fail);
      w->block[w->nb++] = (AirBlock){start, w->nv, fail, scalar_header, AIR_JNZ, 0};
      if (p->needs_scratch) {
        start = w->nv;
        air_cv_emit_init(w, f, p);
        w->block[w->nb++] = (AirBlock){start, w->nv, 0, vec, AIR_JMP, 0};
      }
      start = w->nv;
      {
        unsigned next = air_cv_emit_chunk(w, f, p);
        unsigned n = air_cv_reemit(w, f, p->limit_id);
        unsigned mask = air_vec_emit(w, (AirValue){.op = AIR_IMM, .type = AIR_U64,
            .imm = ~((uint64_t)p->step - 1)});
        unsigned bulk = air_vec_emit(w, (AirValue){.op = AIR_AND, .type = AIR_U64,
                                                   .a = n, .b = mask});
        unsigned cond = air_vec_emit(w, (AirValue){.op = AIR_ICMP, .type = AIR_BOOL,
                                                   .a = next, .b = bulk, .aux = AIR_CC_ULT});
        w->block[w->nb++] = (AirBlock){start, w->nv, cond, vec, AIR_JNZ, 0};
      }
      if (p->kind == AIR_CV_REDUCE) {
        start = w->nv;
        air_cv_emit_fold(w, p);
        w->block[w->nb++] = (AirBlock){start, w->nv, 0, scalar_header, AIR_JMP, 0};
      }
    }
    const AirBlock *b = &f->block[k];
    unsigned start = w->nv;
    for (unsigned i = b->start; i < b->end; ++i) {
      AirValue v = f->v[i];
      int arity = air_arity(v.op);
      if (arity >= 1) v.a = start + (v.a - b->start);
      if (arity >= 2) v.b = start + (v.b - b->start);
      if (arity >= 3) v.c = start + (v.c - b->start);
      w->v[w->nv++] = v;
    }
    AirBlock out = *b;
    out.start = start;
    out.end = w->nv;
    if (air_exit_has_value(out.exit)) out.result = start + (out.result - b->start);
    if (out.exit == AIR_JMP || out.exit == AIR_JNZ) {
      if (k == p->pre && out.target == p->head) out.target = guard;
      else out.target = air_cv_shift(p->head, out.target, inserted);
    }
    w->block[w->nb++] = out;
  }
  if (w->nb != w->bcap || w->nv > w->vcap) goto fail;
  if (air_valid(w)) return 1;
fail:
  free(w->v);
  free(w->block);
  *w = (AirFunction){0};
  return 0;
}

/* Opt-in entry point. On success w owns v/block only and borrows everything
 * else from f; on failure nothing changes. */
static inline int air_vectorize_counted_loop(const AirFunction *f, AirFunction *w,
                                             AirTarget target) {
  if (!f || !w || !f->loop_vectorize || !f->is_aot)
    return 0;
  if (target != AIR_TARGET_X64_SYSV && target != AIR_TARGET_X64_WIN64 &&
      target != AIR_TARGET_AARCH64) return 0;
  if (f->nb < 4 || f->nb > AIR_CFG_MAX_BLOCKS || f->nv > AIR_CV_MAX_FUNCTION ||
      f->ncalls || f->nasms || f->npins || f->bc_fail_fn || f->nswitches ||
      f->is_vararg) return 0;
  for (unsigned i = 0; i < f->nv; ++i)
    switch (f->v[i].op) {
    case AIR_WASM_TRY: case AIR_WASM_LONGJMP: case AIR_WASM_AOT_YIELD:
    case AIR_RAW_ASM: case AIR_X64_PAUSE: case AIR_BOUNDS_CHECK: case AIR_LADDR:
      return 0;
    default:
      break;
    }
  AirCfg cfg;
  uint64_t pred[AIR_CFG_MAX_BLOCKS] = {0};
  if (!air_cfg_analyze_predecessors(f, &cfg, pred)) return 0;
  for (unsigned h = 1; h < f->nb; ++h) {
    AirCvPlan p;
    if (!air_cv_match(f, &cfg, pred, h, &p)) continue;
    if (!air_cv_lane_supported(target, &p)) continue;
    p.step = p.lanes * AIR_CV_UNROLL;
    if (f->v[p.limit_id].op == AIR_IMM &&
        f->v[p.limit_id].imm < (uint64_t)p.step * AIR_CV_MIN_CHUNKS) continue;
    if (p.needs_scratch) p.scratch = -(int64_t)(f->frame_size + (int)p.scratch_bytes);
    if (air_cv_transform(f, w, &p)) return 1;
  }
  return 0;
}
