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
#include "air.h"
#include "block_aa.h"
#include "cpu.h"

enum {
  AIR_CV_MAX_BODY = 96,
  AIR_CV_MAX_FUNCTION = 8192,
  AIR_CV_MAX_NEW_VALUES = 4096,
  AIR_CV_MIN_CHUNKS = 2,
  /* Independent chunks per vector iteration amortize the loop-carried
   * index/test work. The scalar remainder loop peels up to unroll*lanes-1. */
  AIR_CV_UNROLL = 4
};

typedef enum { AIR_CV_MAP, AIR_CV_FILL, AIR_CV_REDUCE, AIR_CV_MASK, AIR_CV_SEARCH } AirCvKind;

typedef struct {
  unsigned head, body, latch, pre, index;
  int index_frame;
  unsigned width, vector_bytes, lanes, step, unroll;
  int wide;                /* 32-byte AVX2 chunk instead of 16-byte SSE2. */
  AirCvKind kind;
  unsigned limit_id;       /* Re-emittable header limit value. */
  unsigned dst, lhs, rhs;  /* Base value ids; UINT_MAX means private scratch. */
  unsigned broadcast;      /* Value stored into scratch, or UINT_MAX. */
  unsigned acc_slot;       /* Reduction accumulator slot. */
  AirVecBitOp bit;         /* BIN_MEM operation when lane < 0. */
  int lane;                /* AirVecLaneOp, or -1 for BIN_MEM. */
  int red_signed;
  int mask_any, mask_ne; /* any/all and inverted compare */
  int widen_sum;          /* 32-bit elements accumulated in 64-bit lanes */
  int madd;               /* PMADDWD dot product with proved 15-bit operands */
  int hreduce;            /* Vector horizontal fold is supported (x86-64). */
  int sse41;              /* Runtime CPUID proved SSE4.1. */
  unsigned search_flip;   /* XOR applied to the movemask before ctz */
  int needs_scratch;
  unsigned scratch_bytes;  /* Unroll accumulators, or one broadcast block. */
  unsigned max_new_values; /* Per-function code-growth cap. */
  int64_t scratch;         /* Frame offset of the private scratch. */
} AirCvPlan;

typedef struct {
  unsigned unroll;         /* Independent chunks per vector iteration. */
  unsigned max_new_values; /* Reject one transform that grows the IR more. */
  unsigned max_loops;      /* Vectorize at most this many loops per function. */
  unsigned max_total_values; /* Per-function code-growth budget. */
} AirCvPolicy;

static int air_cv_width(const AirValue *v) {
  return v->op == AIR_IMM && air_int_width(v->type) == 64;
}

static int air_cv_imm(const AirFunction *f, unsigned id, uint64_t imm) {
  const AirValue *v = &f->v[id];
  return air_cv_width(v) && v->imm == imm;
}

/* Peel the copy-like wrappers the C frontend puts around values. */
static unsigned air_cv_core(const AirFunction *f, unsigned id) {
  for (unsigned k = 0; k < 8; ++k) {
    const AirValue *v = &f->v[id];
    if (v->op == AIR_SEXT || v->op == AIR_ZEXT || v->op == AIR_COPY) {
      id = v->a;
      continue;
    }
    break;
  }
  return id;
}

/* Values that can be re-emitted in a new block without moving their
 * definition: AIR operands are block-local, so cross-block reuse has to go
 * through a root, a slot read or a pure wrapper of one. */
static int air_cv_cloneable(const AirFunction *f, unsigned id,
                            const AirCvPlan *p, unsigned depth) {
  if (depth > 8) return 0;
  const AirValue *v = &f->v[id];
  switch (v->op) {
  case AIR_FRAME_ADDR: case AIR_ARG: case AIR_IMM:
  case AIR_DATA_ADDR: case AIR_SHORT_ADDR: case AIR_PIN_GET: case AIR_PIN_ADDR:
    return air_int_width(v->type) == 64;
  case AIR_VGET:
    return (p->index_frame || v->imm != p->index) && air_int_width(v->type) == 64;
  case AIR_SEXT: case AIR_ZEXT: case AIR_COPY:
    return air_cv_cloneable(f, v->a, p, depth + 1);
  default:
    return 0;
  }
}

/* Re-emit an invariant expression in the current block. Returns UINT_MAX if
 * the expression is not cloneable (the matcher already proved it is). */
static unsigned air_cv_clone(AirFunction *w, const AirFunction *f, unsigned id,
                             const AirCvPlan *p, unsigned depth) {
  if (depth > 8) return UINT_MAX;
  const AirValue *v = &f->v[id];
  switch (v->op) {
  case AIR_FRAME_ADDR: case AIR_ARG: case AIR_IMM:
  case AIR_DATA_ADDR: case AIR_SHORT_ADDR: case AIR_PIN_GET: case AIR_PIN_ADDR:
    return air_vec_emit(w, *v);
  case AIR_VGET:
    if (!p->index_frame && v->imm == p->index) return UINT_MAX;
    return air_vec_emit(w, *v);
  case AIR_SEXT: case AIR_ZEXT: case AIR_COPY: {
    unsigned a = air_cv_clone(w, f, v->a, p, depth + 1);
    if (a == UINT_MAX) return UINT_MAX;
    AirValue out = *v;
    out.a = a;
    return air_vec_emit(w, out);
  }
  default:
    return UINT_MAX;
  }
}

static int air_cv_const(const AirFunction *f, unsigned id, uint64_t *imm) {
  id = air_cv_core(f, id);
  const AirValue *v = &f->v[id];
  if (v->op != AIR_IMM) return 0;
  *imm = v->imm;
  return 1;
}

static int air_cv_is_index(const AirFunction *f, unsigned id, unsigned index) {
  id = air_cv_core(f, id);
  const AirValue *v = &f->v[id];
  return v->op == AIR_VGET && v->imm == index;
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
                          unsigned width, const AirCvPlan *plan, unsigned *base) {
  const AirValue *addr = &f->v[id];
  if (addr->op != AIR_ADD || air_int_width(addr->type) != 64) return 0;
  for (unsigned swap = 0; swap < 2; ++swap) {
    unsigned scaled = swap ? addr->b : addr->a;
    unsigned root = swap ? addr->a : addr->b;
    if (!air_cv_scaled_index(f, scaled, index, width)) continue;
    if (!air_cv_cloneable(f, root, plan, 0)) continue;
    *base = root;
    return 1;
  }
  return 0;
}

/* Peel ZERO and EQ/NE-against-zero wrappers around a relational compare.
 * invert reports how often the sense was flipped. */
static int air_cv_relation(const AirFunction *f, unsigned result,
                           unsigned *rel, int *invert) {
  unsigned id = result;
  *invert = 0;
  for (unsigned pass = 0; pass < 4; ++pass) {
    const AirValue *v = &f->v[id];
    if (v->op == AIR_ZERO) { id = v->a; *invert ^= 1; continue; }
    if (v->op == AIR_ICMP && (v->aux == AIR_CC_EQ || v->aux == AIR_CC_NE)) {
      unsigned other;
      const AirValue *z = air_vec_immediate_operand(f, v, &other);
      uint64_t zv;
      if (!z || !air_cv_const(f, (unsigned)(z - f->v), &zv) || zv != 0) break;
      *invert ^= v->aux == AIR_CC_EQ;
      id = other;
      continue;
    }
    break;
  }
  const AirValue *v = &f->v[id];
  if (v->op != AIR_ICMP) return 0;
  *rel = id;
  return 1;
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
  /* The C frontend usually spells the loop test as a relational compare
   * wrapped in a zero test or an EQ/NE against zero. Peel those and remember
   * whether the edge polarity was inverted. */
  unsigned rel_id = h->result;
  int invert = 0;
  for (unsigned pass = 0; pass < 4; ++pass) {
    const AirValue *v = &f->v[rel_id];
    if (v->op == AIR_ZERO) { rel_id = v->a; invert ^= 1; continue; }
    if (v->op == AIR_ICMP && (v->aux == AIR_CC_EQ || v->aux == AIR_CC_NE)) {
      unsigned other;
      const AirValue *z = air_vec_immediate_operand(f, v, &other);
      uint64_t zv;
      if (!z || !air_cv_const(f, (unsigned)(z - f->v), &zv) || zv != 0) break;
      invert ^= v->aux == AIR_CC_EQ;
      rel_id = other;
      continue;
    }
    break;
  }
  const AirValue *cmp = &f->v[rel_id];
  if (cmp->op != AIR_ICMP || (cmp->type != AIR_BOOL && air_int_width(cmp->type) != 64))
    return 0;
  unsigned body;
  switch (cmp->aux) {
  case AIR_CC_SLT: case AIR_CC_ULT: body = h->target; break;
  case AIR_CC_SGE: case AIR_CC_UGE: body = head + 1; break;
  default: return 0;
  }
  if (invert) body = body == h->target ? head + 1 : h->target;
  if (!body || body == head || pred[body] != air_cfg_bit(head)) return 0;
  uint64_t members = cfg->members[head];
  if (!members) members = air_cfg_bit(head) | air_cfg_bit(body);
  if (!(members & air_cfg_bit(body))) return 0;
  /* The only backedge may come from a separate latch block (rotated loop)
   * or from the body itself (canonical while shape). */
  unsigned latch = UINT_MAX;
  for (uint64_t rest = members & ~air_cfg_bit(head); rest;) {
    unsigned k = air_cfg_take(&rest);
    const AirBlock *q = &f->block[k];
    if (q->exit == AIR_JMP && q->target == head) {
      if (latch != UINT_MAX) return 0;
      latch = k;
    }
  }
  if (latch == UINT_MAX) return 0;
  if (members != (air_cfg_bit(head) | air_cfg_bit(body) | air_cfg_bit(latch)))
    return 0;
  const AirBlock *b = &f->block[body], *lb = &f->block[latch];
  if (b->end - b->start > AIR_CV_MAX_BODY || lb->end - lb->start > AIR_CV_MAX_BODY)
    return 0;
  int cond_body = 0;
  if (latch == body) {
    if (b->exit != AIR_JMP || b->target != head) return 0;
  } else {
    int to_latch = (b->exit == AIR_JMP && b->target == latch) ||
                   (b->exit == AIR_JNZ && (b->target == latch || body + 1 == latch));
    if (!to_latch || pred[latch] != air_cfg_bit(body)) return 0;
    cond_body = b->exit == AIR_JNZ;
  }
  uint64_t pre_set = pred[head] & ~air_cfg_bit(latch);
  if (!pre_set || (pre_set & (pre_set - 1))) return 0;
  unsigned pre = air_cfg_take(&pre_set);
  if (pre == head || !(air_cfg_dominator_chain(cfg, head) & air_cfg_bit(pre)))
    return 0;
  const AirValue *index = &f->v[cmp->a];
  if (index->op != AIR_VGET || air_int_width(index->type) != 64 ||
      air_int_width(f->vars[index->imm].type) != 64) return 0;
  unsigned slot = index->imm;
  const unsigned init = air_vec_find_set(f, pre, slot);
  uint64_t iv0;
  if (init == UINT_MAX || !air_cv_const(f, init, &iv0) || iv0 != 0) return 0;
  unsigned limit_core = air_cv_core(f, cmp->b);
  const AirValue *limit = &f->v[limit_core];
  if (air_int_width(f->v[cmp->b].type) != 64 ||
      !air_cv_cloneable(f, cmp->b, &(AirCvPlan){.index = slot}, 0)) return 0;
  if (limit->op == AIR_VGET) {
    if (limit->imm == slot) return 0;
    unsigned set = UINT_MAX;
    for (unsigned k = 0; k < f->nb; ++k) {
      const AirBlock *q = &f->block[k];
      int in_loop = k == body || k == head || k == latch;
      for (unsigned i = q->start; i < q->end; ++i)
        if (f->v[i].op == AIR_VSET && f->v[i].imm == limit->imm) {
          if (in_loop || set != UINT_MAX) return 0;
          set = i;
        }
    }
    if (set == UINT_MAX || !(air_cfg_dominator_chain(cfg, head) &
                            air_cfg_bit(air_cv_block_of(f, set)))) return 0;
  } else if (limit->op != AIR_IMM && limit->op != AIR_ARG) {
    return 0;
  }

  /* Classify the body. Pure address/arithmetic values are allowed; memory
   * effects and slot writes are counted and then checked per shape. The
   * latch may only carry the induction update. */
  unsigned loads[4], stores[4], sets[8];
  unsigned nloads = 0, nstores = 0, nsets = 0;
  for (unsigned i = b->start; i < b->end; ++i) {
    const AirValue *v = &f->v[i];
    switch (v->op) {
    case AIR_NOP: case AIR_VGET: case AIR_IMM: case AIR_FRAME_ADDR:
    case AIR_ARG: case AIR_ADD: case AIR_MUL: case AIR_SHL:
    case AIR_SHR: case AIR_SAR:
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
      if (nsets == 8) return 0;
      sets[nsets++] = i;
      break;
    default:
      return 0;
    }
  }
  if (latch != body)
    for (unsigned i = lb->start; i < lb->end; ++i) {
      const AirValue *v = &f->v[i];
      switch (v->op) {
      case AIR_NOP: case AIR_VGET: case AIR_IMM: case AIR_FRAME_ADDR:
      case AIR_ARG: case AIR_ADD: case AIR_MUL: case AIR_SHL:
      case AIR_SHR: case AIR_SAR:
      case AIR_AND: case AIR_OR: case AIR_XOR: case AIR_SUB:
      case AIR_COPY: case AIR_ICMP: case AIR_SELECT:
      case AIR_ZEXT: case AIR_SEXT:
        break;
      case AIR_VSET:
        if (nsets == 8) return 0;
        sets[nsets++] = i;
        break;
      default:
        return 0;
      }
    }

  /* The induction update must be i = i + 1, possibly wrapped in copies. */
  unsigned iv_set = UINT_MAX;
  for (unsigned j = 0; j < nsets; ++j) {
    const AirValue *st = &f->v[sets[j]];
    if (st->imm != slot) continue;
    if (iv_set != UINT_MAX) return 0;
    iv_set = sets[j];
  }
  if (iv_set == UINT_MAX) return 0;
  {
    const AirValue *inc = &f->v[air_cv_core(f, f->v[iv_set].a)];
    if (inc->op != AIR_ADD || air_int_width(inc->type) != 64) return 0;
    unsigned other = UINT_MAX, one = UINT_MAX;
    if (air_cv_is_index(f, inc->a, slot)) { other = inc->a; one = inc->b; }
    else if (air_cv_is_index(f, inc->b, slot)) { other = inc->b; one = inc->a; }
    else return 0;
    (void)other;
    uint64_t step;
    if (!air_cv_const(f, one, &step) || step != 1) return 0;
  }
  /* Drop the induction write; the shapes below count data writes only. */
  unsigned data_sets[8], ndata = 0;
  for (unsigned j = 0; j < nsets; ++j)
    if (sets[j] != iv_set) data_sets[ndata++] = sets[j];

  p->head = head; p->body = body; p->latch = latch; p->pre = pre; p->index = slot;
  p->index_frame = 0;
  p->limit_id = cmp->b;
  p->lane = -1; p->red_signed = 0; p->mask_any = p->mask_ne = 0; p->madd = 0; p->widen_sum = 0;
  p->hreduce = 0; p->sse41 = 0;
  p->search_flip = 0;
  p->needs_scratch = 0; p->scratch_bytes = 0; p->scratch = 0; p->acc_slot = UINT_MAX;
  p->dst = p->lhs = p->rhs = p->broadcast = UINT_MAX;

  if (nstores == 1 && nloads <= 2) {
    if (cond_body) return 0;
    const AirValue *st = &f->v[stores[0]];
    unsigned width = (unsigned)st->aux;
    if (width != 1 && width != 2 && width != 4 && width != 8) return 0;
    unsigned val = st->b;
    if (!air_cv_address(f, st->a, slot, width, p, &p->dst)) return 0;
    if (nloads == 0) {
      if (!air_cv_cloneable(f, val, p, 0)) return 0;
      p->kind = AIR_CV_FILL; p->width = width;
      p->broadcast = val; p->needs_scratch = 1;
      if (ndata != 0) return 0;
      return 1;
    }
    for (unsigned j = 0; j < nloads; ++j) {
      const AirValue *l = &f->v[loads[j]];
      if (((unsigned)l->aux & 15u) != width || air_mem_is_volatile(l) ||
          air_mem_has_unknown_mode(l)) return 0;
    }
    if (nloads == 1) {
      unsigned base;
      if (!air_cv_address(f, f->v[loads[0]].a, slot, width, p, &base)) return 0;
      unsigned vc = air_cv_core(f, val);
      const AirValue *bin = vc == loads[0] ? NULL : &f->v[vc];
      p->kind = AIR_CV_MAP; p->width = width;
      p->lhs = base;
      if (!bin) { /* a[i] = b[i]: OR with itself is a copy. */
        p->rhs = base; p->bit = AIR_VEC_OR;
      } else {
        if (bin->op != AIR_AND && bin->op != AIR_OR && bin->op != AIR_XOR &&
            bin->op != AIR_ADD && bin->op != AIR_SUB && bin->op != AIR_SHL &&
            bin->op != AIR_SHR && bin->op != AIR_SAR) return 0;
        unsigned other = UINT_MAX;
        if (bin->op == AIR_SUB) {
          if (air_cv_core(f, bin->a) != loads[0] ||
              !air_cv_cloneable(f, bin->b, p, 0)) return 0;
          other = bin->b;
        } else if (air_cv_core(f, bin->a) == loads[0] && air_cv_cloneable(f, bin->b, p, 0)) {
          other = bin->b;
        } else if (air_cv_core(f, bin->b) == loads[0] && air_cv_cloneable(f, bin->a, p, 0)) {
          other = bin->a;
        } else return 0;
        if (other != UINT_MAX) { /* Invariant operand: broadcast it once. */
          p->broadcast = other; p->rhs = UINT_MAX; p->needs_scratch = 1;
        } else {
          p->rhs = base;
        }
        if (bin->op == AIR_ADD || bin->op == AIR_SUB) {
          p->lane = bin->op == AIR_ADD ? AIR_LANE_ADD : AIR_LANE_SUB;
        } else if (bin->op == AIR_SHL || bin->op == AIR_SHR || bin->op == AIR_SAR) {
          if (width == 1) return 0;
          /* Lane SAR is an arithmetic shift of the w-bit lane, matching the
           * scalar 64-bit shift only when the load sign-extends. */
          if (bin->op == AIR_SAR && !((unsigned)f->v[loads[0]].aux & 16u)) return 0;
          p->lane = bin->op == AIR_SHL ? AIR_LANE_SHL :
                    bin->op == AIR_SHR ? AIR_LANE_SHR : AIR_LANE_SAR;
        } else {
          p->bit = bin->op == AIR_AND ? AIR_VEC_AND :
                   bin->op == AIR_OR ? AIR_VEC_OR : AIR_VEC_XOR;
        }
      }
      if (ndata != 0) return 0;
      return 1;
    }
    /* Two loads: a[i] = b[i] OP c[i]. */
    const AirValue *bin = &f->v[air_cv_core(f, val)];
    if (bin->op != AIR_AND && bin->op != AIR_OR && bin->op != AIR_XOR &&
        bin->op != AIR_ADD && bin->op != AIR_SUB && bin->op != AIR_MUL) return 0;
    unsigned x = air_cv_core(f, bin->a), y = air_cv_core(f, bin->b);
    if (!((x == loads[0] && y == loads[1]) || (x == loads[1] && y == loads[0])))
      return 0;
    unsigned bx, by;
    if (!air_cv_address(f, f->v[x].a, slot, width, p, &bx) ||
        !air_cv_address(f, f->v[y].a, slot, width, p, &by)) return 0;
    p->lhs = bx; p->rhs = by;
    p->kind = AIR_CV_MAP; p->width = width;
    if (bin->op == AIR_ADD || bin->op == AIR_SUB) {
      p->lane = bin->op == AIR_ADD ? AIR_LANE_ADD : AIR_LANE_SUB;
    } else if (bin->op == AIR_MUL) {
      p->lane = AIR_LANE_MUL;
    } else {
      p->bit = bin->op == AIR_AND ? AIR_VEC_AND :
               bin->op == AIR_OR ? AIR_VEC_OR : AIR_VEC_XOR;
    }
    if (ndata != 0) return 0;
    return 1;
  }

  if (nstores == 0 && nloads == 2) {
    /* PMADDWD dot product: acc64 += (a[i] & 0x7fff) * (b[i] & 0x7fff).
     * The mask proves both operands are in [0,0x7fff], so every pair sum
     * fits int32 and the 64-bit accumulator is exact. */
    if (cond_body) return 0;
    for (unsigned j = 0; j < 2; ++j)
      if (((unsigned)f->v[loads[j]].aux & 15u) != 2) return 0;
    unsigned base_a, base_b;
    if (!air_cv_address(f, f->v[loads[0]].a, slot, 2, p, &base_a) ||
        !air_cv_address(f, f->v[loads[1]].a, slot, 2, p, &base_b)) return 0;
    unsigned acc_set = UINT_MAX, acc_slot = UINT_MAX;
    for (unsigned j = 0; j < ndata; ++j) {
      if (acc_set != UINT_MAX) return 0;
      acc_set = data_sets[j];
      acc_slot = f->v[data_sets[j]].imm;
    }
    if (acc_set == UINT_MAX || acc_slot == slot ||
        air_int_width(f->vars[acc_slot].type) != 64) return 0;
    unsigned acc_read = UINT_MAX;
    for (unsigned i = f->v[acc_set].a; i-- > b->start;)
      if (f->v[i].op == AIR_VGET && f->v[i].imm == acc_slot) { acc_read = i; break; }
    if (acc_read == UINT_MAX) return 0;
    const AirValue *sum = &f->v[air_cv_core(f, f->v[acc_set].a)];
    if (sum->op != AIR_ADD) return 0;
    unsigned prod_id;
    if (air_cv_core(f, sum->a) == acc_read) prod_id = sum->b;
    else if (air_cv_core(f, sum->b) == acc_read) prod_id = sum->a;
    else return 0;
    const AirValue *prod = &f->v[air_cv_core(f, prod_id)];
    if (prod->op != AIR_MUL) return 0;
    unsigned mul[2] = {prod->a, prod->b}, seen[2] = {0, 0};
    for (unsigned j = 0; j < 2; ++j) {
      const AirValue *andv = &f->v[air_cv_core(f, mul[j])];
      if (andv->op != AIR_AND) return 0;
      unsigned loadside = UINT_MAX, maskid = UINT_MAX;
      for (unsigned k = 0; k < 2; ++k) {
        if (air_cv_core(f, andv->a) == loads[k]) { loadside = k; maskid = andv->b; }
        else if (air_cv_core(f, andv->b) == loads[k]) { loadside = k; maskid = andv->a; }
      }
      uint64_t mask;
      if (loadside == UINT_MAX || !air_cv_const(f, maskid, &mask) ||
          !mask || mask > 0x7fffu || seen[loadside]) return 0;
      seen[loadside] = 1;
    }
    if (!seen[0] || !seen[1]) return 0;
    p->kind = AIR_CV_REDUCE; p->width = 2; p->lhs = base_a; p->rhs = base_b;
    p->acc_slot = acc_slot; p->madd = 1; p->lane = AIR_LANE_MADDW_LO;
    p->needs_scratch = 1;
    return 1;
  }

  if (nstores == 0 && nloads == 1) {
    const AirValue *ld = &f->v[loads[0]];
    unsigned width = (unsigned)ld->aux & 15u;
    int load_signed = ((unsigned)ld->aux & 16u) != 0;
    if (width != 1 && width != 2 && width != 4 && width != 8) { return 0; }
    unsigned base;
    if (!air_cv_address(f, ld->a, slot, width, p, &base)) return 0;
    if (ndata == 0 && cond_body) {
      unsigned rel;
      int inv;
      if (width == 8 || !air_cv_relation(f, b->result, &rel, &inv)) return 0;
      const AirValue *sc = &f->v[rel];
      if (sc->op != AIR_ICMP ||
          (sc->aux != AIR_CC_EQ && sc->aux != AIR_CC_NE)) return 0;
      unsigned other = UINT_MAX;
      if (air_cv_core(f, sc->a) == loads[0]) other = sc->b;
      else if (air_cv_core(f, sc->b) == loads[0]) other = sc->a;
      if (other == UINT_MAX || !air_cv_cloneable(f, other, p, 0)) return 0;
      /* JNZ exits when the relational result is true unless the taken edge
       * stays in the loop. Convert that polarity into a movemask XOR. */
      int exit_false = (members & air_cfg_bit(b->target)) != 0;
      p->kind = AIR_CV_SEARCH; p->width = width; p->lhs = base;
      p->broadcast = other;
      p->search_flip = (unsigned)((sc->aux == AIR_CC_NE) ^ (inv ^ exit_false));
      p->needs_scratch = 1;
      return 1;
    }
    unsigned acc_slot = UINT_MAX, acc_set = UINT_MAX;
    for (unsigned j = 0; j < ndata; ++j) {
      if (acc_set != UINT_MAX) return 0;
      acc_set = data_sets[j];
      acc_slot = f->v[data_sets[j]].imm;
    }
    if (acc_set == UINT_MAX || acc_slot == slot) { return 0; }
    unsigned acc_read = UINT_MAX;
    for (unsigned i = f->v[acc_set].a; i-- > b->start;)
      if (f->v[i].op == AIR_VGET && f->v[i].imm == acc_slot) { acc_read = i; break; }
    if (acc_read == UINT_MAX) { return 0; }
    {
      const AirValue *raw = &f->v[air_cv_core(f, f->v[acc_set].a)];
      if ((raw->op == AIR_OR || raw->op == AIR_AND) && width != 8) {
        unsigned cid = UINT_MAX;
        if (air_cv_core(f, raw->a) == acc_read) cid = raw->b;
        else if (air_cv_core(f, raw->b) == acc_read) cid = raw->a;
        if (cid != UINT_MAX) {
          const AirValue *cond = &f->v[air_cv_core(f, cid)];
          if (cond->op == AIR_ICMP &&
              (cond->aux == AIR_CC_EQ || cond->aux == AIR_CC_NE)) {
            unsigned other = UINT_MAX;
            if (air_cv_core(f, cond->a) == loads[0]) other = cond->b;
            else if (air_cv_core(f, cond->b) == loads[0]) other = cond->a;
            if (other != UINT_MAX && air_cv_cloneable(f, other, p, 0)) {
              p->kind = AIR_CV_MASK; p->width = width;
              p->lhs = base; p->acc_slot = acc_slot; p->broadcast = other;
              p->mask_any = raw->op == AIR_OR;
              p->mask_ne = cond->aux == AIR_CC_NE;
              p->needs_scratch = 1;
              return 1;
            }
          }
        }
      }
    }
    const AirValue *x = &f->v[f->v[acc_set].a];
    int lane = -1;
    if (x->op == AIR_XOR || x->op == AIR_ADD) {
      if (!((x->a == loads[0] && x->b == acc_read) ||
            (x->b == loads[0] && x->a == acc_read))) return 0;
      lane = x->op == AIR_ADD ? AIR_LANE_ADD : AIR_LANE_XOR;
      if (x->op == AIR_ADD && width != 8) {
        /* Zero-extended 32-bit elements fit exactly in 64-bit lanes. */
        if (width != 4 || load_signed) return 0;
        p->widen_sum = 1;
        lane = AIR_LANE_ADDW32_LO;
      }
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
    p->kind = AIR_CV_REDUCE; p->width = width;
    p->lhs = base; p->acc_slot = acc_slot; p->lane = lane;
    p->needs_scratch = 1;
    return 1;
  }
  return 0;
}

static int air_cv_lane_supported(AirTarget target, const AirCvPlan *p) {
  int x64 = target == AIR_TARGET_X64_SYSV || target == AIR_TARGET_X64_WIN64;
  if (p->kind == AIR_CV_MASK || p->kind == AIR_CV_SEARCH)
    return x64; /* V128/V256 compare + PMOVMSKB are x86-64 only */
  if (p->wide) { /* 32-byte path needs OS-enabled AVX2 on x86-64 */
    if (!x64) return 0;
    switch (p->lane) {
    case -1: /* bitwise map/fill/xor reduce selects a lane form */
    case AIR_LANE_ADD: case AIR_LANE_SUB:
    case AIR_LANE_XOR: case AIR_LANE_AND: case AIR_LANE_OR:
      return 1;
    case AIR_LANE_SHL: case AIR_LANE_SHR: case AIR_LANE_SAR:
      return p->width > 1 && (p->lane != AIR_LANE_SAR || p->width < 8);
    case AIR_LANE_ADDW32_LO: case AIR_LANE_ADDW32_HI:
      return p->width == 4;
    case AIR_LANE_MADDW_LO: case AIR_LANE_MADDW_HI:
      return 0; /* 128-bit PMADDWD only in this increment */
    case AIR_LANE_MUL:
      return p->width == 2 || (p->width == 4 && p->sse41);
    case AIR_LANE_MIN_U: case AIR_LANE_MAX_U:
      return p->width == 1;
    case AIR_LANE_MIN_S: case AIR_LANE_MAX_S:
      return p->width == 2 || p->width == 4;
    default:
      return 0;
    }
  }
  if (p->lane < 0) return 1; /* BIN_MEM is lowered by every vector target. */
  if (!x64) return 0;
  switch (p->lane) {
  case AIR_LANE_ADD: case AIR_LANE_SUB:
  case AIR_LANE_XOR: case AIR_LANE_AND: case AIR_LANE_OR:
    return 1;
  case AIR_LANE_SHL: case AIR_LANE_SHR: case AIR_LANE_SAR:
    return p->width > 1 && (p->lane != AIR_LANE_SAR || p->width < 8);
  case AIR_LANE_ADDW32_LO: case AIR_LANE_ADDW32_HI:
    return p->width == 4;
  case AIR_LANE_MADDW_LO: case AIR_LANE_MADDW_HI:
    return 1;
  case AIR_LANE_MUL:
    return p->width == 2 || (p->width == 4 && p->sse41);
  case AIR_LANE_MIN_U: case AIR_LANE_MAX_U:
    return p->width == 1;
  case AIR_LANE_MIN_S: case AIR_LANE_MAX_S:
    return p->width == 2 || p->width == 4;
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

/* Describe an address value for the shared alias query. Frame accesses use
 * the whole logical frame as their extent so a disjoint answer can never be
 * narrower than the loop's real span; pointer roots need only nonzero width. */
static AirAaAccess air_cv_aa_access(const AirAaFacts *facts, const AirFunction *f,
                                    unsigned addr, int store) {
  AirAaAccess acc = {.frame = air_aa_unknown(), .width = 1, .is_store = store};
  int64_t off;
  if (air_aa_frame_offset(f, addr, &off)) {
    unsigned width = f->frame_size > 0 ? (unsigned)f->frame_size : 16u;
    acc.frame = (AirFrameRange){off, width, 1};
    acc.width = width;
  }
  acc.root = air_aa_facts_root(facts, addr);
  acc.exact = air_aa_facts_exact(facts, addr);
  acc.offset = air_aa_facts_offset(facts, addr);
  acc.root_clean = air_aa_facts_clean(facts, acc.root);
  return acc;
}

/* Emit the guard block: trip-count, overflow and overlap checks. */
static void air_cv_emit_guard(AirFunction *w, const AirFunction *f,
                             const AirCvPlan *p, unsigned *fail_out) {
  AirAaFacts aa_facts;
  int have_aa = air_aa_facts_build(f, &aa_facts);
  int forced = 0;
  unsigned n = air_cv_clone(w, f, p->limit_id, p, 0);
  if (n == UINT_MAX) { n = air_vec_emit(w, (AirValue){.op = AIR_IMM, .type = AIR_U64}); forced = 1; }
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
  unsigned cond = f->block[p->head].result;
  for (unsigned pass = 0; pass < 4; ++pass) {
    const AirValue *v = &f->v[cond];
    if (v->op == AIR_ZERO) { cond = v->a; continue; }
    if (v->op == AIR_ICMP && (v->aux == AIR_CC_EQ || v->aux == AIR_CC_NE)) {
      unsigned other;
      const AirValue *z = air_vec_immediate_operand(f, v, &other);
      uint64_t zv;
      if (!z || !air_cv_const(f, (unsigned)(z - f->v), &zv) || zv != 0) break;
      cond = other;
      continue;
    }
    break;
  }
  const int cc = f->v[cond].op == AIR_ICMP ? f->v[cond].aux : -1;
  const int signed_cc = cc == AIR_CC_SLT || cc == AIR_CC_SLE ||
                        cc == AIR_CC_SGT || cc == AIR_CC_SGE;
  /* A negative signed limit is a huge unsigned bit pattern. Reject it
   * explicitly: the unsigned range checks below can admit values such as
   * INT64_MIN, and the byte-extent overflow test alone does not prove the
   * loop body may run at all (the scalar header is false immediately). */
  if (signed_cc)
    CV_OR_FAIL(air_vec_emit(w, (AirValue){.op = AIR_ICMP, .type = AIR_BOOL,
        .a = n, .b = air_vec_emit(w, (AirValue){.op = AIR_IMM, .type = AIR_U64}),
        .aux = AIR_CC_SLT}));
  uint64_t max_count = UINT64_MAX / p->width;
  if (signed_cc && max_count > INT64_MAX)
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
    if (j < nroots) { base = air_cv_clone(w, f, roots[j], p, 0);
      if (base == UINT_MAX) { base = air_vec_emit(w, (AirValue){.op = AIR_IMM, .type = AIR_U64}); forced = 1; } }
    else if (p->needs_scratch)
      base = air_vec_emit(w, (AirValue){.op = AIR_FRAME_ADDR, .type = AIR_U64,
                                        .imm = (uint64_t)p->scratch});
    else break;
    CV_OR_FAIL(air_vec_emit(w, (AirValue){.op = AIR_ICMP, .type = AIR_BOOL,
        .a = base, .b = hi, .aux = AIR_CC_UGT}));
    /* 32-bit min/max lowering uses aligned SSE2 memory operands. */
    if ((p->lane == AIR_LANE_MIN_S || p->lane == AIR_LANE_MAX_S) &&
        p->width == 4) {
      unsigned low = air_vec_emit(w, (AirValue){.op = AIR_AND, .type = AIR_U64,
          .a = base, .b = air_vec_emit(w, (AirValue){.op = AIR_IMM, .type = AIR_U64,
                                                     .imm = 15})});
      CV_OR_FAIL(air_vec_emit(w, (AirValue){.op = AIR_ICMP, .type = AIR_BOOL,
          .a = low, .b = air_vec_emit(w, (AirValue){.op = AIR_IMM, .type = AIR_U64}),
          .aux = AIR_CC_NE}));
    }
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
      if (wa != UINT_MAX && ra != UINT_MAX && have_aa) {
        AirAaAccess wacc = air_cv_aa_access(&aa_facts, f, wa, 1);
        AirAaAccess racc = air_cv_aa_access(&aa_facts, f, ra, 0);
        if (air_aa_access_disjoint(&wacc, &racc)) continue;
      }
      unsigned wv = wa == UINT_MAX
          ? air_vec_emit(w, (AirValue){.op = AIR_FRAME_ADDR, .type = AIR_U64,
                                       .imm = (uint64_t)p->scratch})
          : air_cv_clone(w, f, wa, p, 0);
      if (wv == UINT_MAX) { wv = air_vec_emit(w, (AirValue){.op = AIR_IMM, .type = AIR_U64}); forced = 1; }
      unsigned rv = ra == UINT_MAX
          ? air_vec_emit(w, (AirValue){.op = AIR_FRAME_ADDR, .type = AIR_U64,
                                       .imm = (uint64_t)p->scratch})
          : air_cv_clone(w, f, ra, p, 0);
      if (rv == UINT_MAX) { rv = air_vec_emit(w, (AirValue){.op = AIR_IMM, .type = AIR_U64}); forced = 1; }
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
  if (have_aa) air_aa_facts_dispose(&aa_facts);
  if (forced) fail = air_vec_emit(w, (AirValue){.op = AIR_IMM, .type = AIR_U64, .imm = 1});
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

static unsigned air_cv_zero_bytes(const AirCvPlan *p) {
  return p->wide ? 32 : 16;
}

static unsigned air_cv_acc_bytes(const AirCvPlan *p) {
  return p->wide ? 32 : 16;
}

static int air_cv_emit_init(AirFunction *w, const AirFunction *f,
                            const AirCvPlan *p) {
  if (p->widen_sum || p->madd) {
    for (unsigned off = 0; off < p->scratch_bytes; off += 8) {
      unsigned addr = air_vec_emit(w, (AirValue){.op = AIR_FRAME_ADDR,
          .type = AIR_U64, .imm = (uint64_t)(p->scratch + (int64_t)off)});
      air_vec_emit(w, (AirValue){.op = AIR_STORE, .type = AIR_U64, .a = addr,
          .b = air_vec_emit(w, (AirValue){.op = AIR_IMM, .type = AIR_U64}),
          .aux = 8});
    }
    return 1;
  }
  unsigned blocks = p->kind == AIR_CV_REDUCE ? p->unroll : 1;
  if (p->lane == AIR_LANE_SHL || p->lane == AIR_LANE_SHR ||
      p->lane == AIR_LANE_SAR) {
    /* Packed shifts read the count from the low 64 bits of the count
     * operand, so only the first lane may be nonzero. */
    unsigned addr = air_vec_emit(w, (AirValue){.op = AIR_FRAME_ADDR,
        .type = AIR_U64, .imm = (uint64_t)p->scratch});
    air_vec_emit(w, (AirValue){.op = AIR_STORE, .type = AIR_U64, .a = addr,
        .b = air_vec_emit(w, (AirValue){.op = AIR_IMM, .type = AIR_U64}),
        .aux = 8});
    unsigned val = air_cv_clone(w, f, p->broadcast, p, 0);
    if (val == UINT_MAX) return 0;
    air_vec_emit(w, (AirValue){.op = AIR_STORE, .type = AIR_U64, .a = addr,
                               .b = val, .aux = (int)p->width});
    return 1;
  }
  for (unsigned j = 0; j < p->lanes * blocks; ++j) {
    unsigned addr = air_vec_emit(w, (AirValue){.op = AIR_FRAME_ADDR, .type = AIR_U64,
        .imm = (uint64_t)(p->scratch + (int64_t)j * p->width)});
    unsigned val;
    if (p->broadcast != UINT_MAX) {
      val = air_cv_clone(w, f, p->broadcast, p, 0);
      if (val == UINT_MAX) return 0;
    } else val = air_vec_emit(w, (AirValue){.op = AIR_IMM, .type = AIR_U64,
                                         .imm = air_cv_identity(p)});
    air_vec_emit(w, (AirValue){.op = AIR_STORE, .type = AIR_U64, .a = addr,
                               .b = val, .aux = (int)p->width});
  }
  return 1;
}

static unsigned air_cv_scaled(AirFunction *w, unsigned i, unsigned width) {
  if (width == 1) return i;
  unsigned k = air_vec_emit(w, (AirValue){.op = AIR_IMM, .type = AIR_U64,
                                          .imm = (unsigned)__builtin_ctz(width)});
  return air_vec_emit(w, (AirValue){.op = AIR_SHL, .type = AIR_U64, .a = i, .b = k});
}

static unsigned air_cv_addr(AirFunction *w, const AirFunction *f, unsigned base,
                            unsigned offset, const AirCvPlan *p) {
  unsigned b = air_cv_clone(w, f, base, p, 0);
  if (b == UINT_MAX) return UINT_MAX;
  return air_vec_emit(w, (AirValue){.op = AIR_ADD, .type = AIR_U64, .a = b, .b = offset});
}

static unsigned air_cv_scratch(AirFunction *w, const AirCvPlan *p) {
  return air_vec_emit(w, (AirValue){.op = AIR_FRAME_ADDR, .type = AIR_U64,
                                    .imm = (uint64_t)p->scratch});
}

static int air_cv_lane_of_bit(AirVecBitOp bit) {
  return bit == AIR_VEC_AND ? AIR_LANE_AND :
         bit == AIR_VEC_OR ? AIR_LANE_OR : AIR_LANE_XOR;
}

/* Emit one vector group and the induction bump; returns the new index. */
static unsigned air_cv_emit_chunk(AirFunction *w, const AirFunction *f,
                                 const AirCvPlan *p) {
  unsigned i = air_vec_emit(w, (AirValue){.op = AIR_VGET, .type = AIR_U64,
                                          .imm = p->index});
  unsigned off0 = air_cv_scaled(w, i, p->width);
  for (unsigned u = 0; u < p->unroll; ++u) {
    unsigned off = off0;
    if (u) {
      unsigned delta = air_vec_emit(w, (AirValue){.op = AIR_IMM, .type = AIR_U64,
                                                 .imm = (uint64_t)u * p->vector_bytes});
      off = air_vec_emit(w, (AirValue){.op = AIR_ADD, .type = AIR_U64,
                                       .a = off0, .b = delta});
    }
    if (p->kind == AIR_CV_MASK) {
      unsigned src = air_cv_addr(w, f, p->lhs, off, p);
      if (src == UINT_MAX) return UINT_MAX;
      unsigned broadcast = air_vec_emit(w, (AirValue){.op = AIR_FRAME_ADDR,
          .type = AIR_U64, .imm = (uint64_t)p->scratch});
      unsigned full = p->wide ? 0xffffffffu : 0xffffu;
      unsigned maskaddr = air_vec_emit(w, (AirValue){.op = AIR_FRAME_ADDR,
          .type = AIR_U64, .imm = (uint64_t)(p->scratch + p->vector_bytes +
                                            (int64_t)u * p->vector_bytes)});
      unsigned aux = (unsigned)__builtin_ctz(p->width);
      air_vec_emit(w, (AirValue){.op = p->wide ? AIR_X64_V256_CMP : AIR_X64_V128_CMP,
                                 .type = AIR_U64, .a = maskaddr, .b = src,
                                 .c = broadcast, .aux = (int)aux});
      unsigned mm = air_vec_emit(w, (AirValue){
          .op = p->wide ? AIR_X64_V256_MOVEMASK : AIR_X64_V128_MOVEMASK,
          .type = AIR_U64, .a = maskaddr});
      if (p->mask_ne)
        mm = air_vec_emit(w, (AirValue){.op = AIR_XOR, .type = AIR_U64,
                                        .a = mm, .b = air_vec_emit(w, (AirValue){
                                            .op = AIR_IMM, .type = AIR_U64,
                                            .imm = full})});
      unsigned zero = air_vec_emit(w, (AirValue){.op = AIR_IMM, .type = AIR_U64});
      unsigned cond = p->mask_any
          ? air_vec_emit(w, (AirValue){.op = AIR_ICMP, .type = AIR_BOOL,
                                       .a = mm, .b = zero, .aux = AIR_CC_NE})
          : air_vec_emit(w, (AirValue){.op = AIR_ICMP, .type = AIR_BOOL,
                                       .a = mm, .b = air_vec_emit(w, (AirValue){
                                           .op = AIR_IMM, .type = AIR_U64,
                                           .imm = full}), .aux = AIR_CC_EQ});
      unsigned acc = air_vec_emit(w, (AirValue){.op = AIR_VGET, .type = AIR_U64,
                                                .imm = p->acc_slot});
      unsigned merged = air_vec_emit(w, (AirValue){
          .op = p->mask_any ? AIR_OR : AIR_AND, .type = AIR_U64,
          .a = acc, .b = cond});
      air_vec_emit(w, (AirValue){.op = AIR_VSET, .type = AIR_U64,
                                 .a = merged, .imm = p->acc_slot});
      continue;
    }
    if (p->kind == AIR_CV_REDUCE) {
      unsigned src = air_cv_addr(w, f, p->lhs, off, p);
      if (src == UINT_MAX) return UINT_MAX;
      if (p->madd) {
        unsigned src_a = air_cv_addr(w, f, p->lhs, off, p);
        unsigned src_b = air_cv_addr(w, f, p->rhs, off, p);
        if (src_a == UINT_MAX || src_b == UINT_MAX) return UINT_MAX;
        for (unsigned half = 0; half < 2; ++half) {
          unsigned acc = air_vec_emit(w, (AirValue){.op = AIR_FRAME_ADDR,
              .type = AIR_U64, .imm = (uint64_t)(p->scratch + (int64_t)u * 32 +
                                                (int64_t)half * 16)});
          unsigned aux = (unsigned)(half ? AIR_LANE_MADDW_HI : AIR_LANE_MADDW_LO) |
                         AIR_LANE_ACCUMULATE;
          air_vec_emit(w, (AirValue){.op = AIR_V128_LANE_MEM, .type = AIR_U64,
                                     .a = acc, .b = src_a, .c = src_b,
                                     .aux = (int)aux, .imm = 2});
        }
        continue;
      }
      if (p->widen_sum) {
        unsigned zb = air_cv_zero_bytes(p), ab = air_cv_acc_bytes(p);
        unsigned zero = air_vec_emit(w, (AirValue){.op = AIR_FRAME_ADDR,
            .type = AIR_U64, .imm = (uint64_t)p->scratch});
        for (unsigned half = 0; half < 2; ++half) {
          unsigned acc = air_vec_emit(w, (AirValue){.op = AIR_FRAME_ADDR,
              .type = AIR_U64, .imm = (uint64_t)(p->scratch + (int64_t)zb +
                  (int64_t)u * 2 * ab + (int64_t)half * ab)});
          unsigned aux = (unsigned)(half ? AIR_LANE_ADDW32_HI : AIR_LANE_ADDW32_LO) |
                         AIR_LANE_ACCUMULATE;
          air_vec_emit(w, (AirValue){.op = p->wide ? AIR_V256_LANE_MEM : AIR_V128_LANE_MEM,
                                     .type = AIR_U64, .a = acc, .b = src, .c = zero,
                                     .aux = (int)aux, .imm = 4});
        }
        continue;
      }
      unsigned acc = air_vec_emit(w, (AirValue){.op = AIR_FRAME_ADDR, .type = AIR_U64,
          .imm = (uint64_t)(p->scratch + (int64_t)u * p->vector_bytes)});
      if (p->wide) {
        unsigned aux = (unsigned)p->lane | AIR_LANE_ACCUMULATE;
        air_vec_emit(w, (AirValue){.op = AIR_V256_LANE_MEM, .type = AIR_U64,
                                   .a = acc, .b = src, .c = src, .aux = (int)aux,
                                   .imm = p->width});
      } else if (p->lane == AIR_LANE_XOR) {
        air_vec_emit(w, (AirValue){.op = AIR_V128_BIN_MEM, .type = AIR_U64,
                                   .a = acc, .b = acc, .c = src, .aux = AIR_VEC_XOR});
      } else {
        unsigned aux = (unsigned)p->lane | AIR_LANE_ACCUMULATE;
        air_vec_emit(w, (AirValue){.op = AIR_V128_LANE_MEM, .type = AIR_U64,
                                   .a = acc, .b = src, .c = src, .aux = (int)aux,
                                   .imm = p->width});
      }
    } else {
      unsigned dst = air_cv_addr(w, f, p->dst, off, p);
      if (dst == UINT_MAX) return UINT_MAX;
      if (p->kind == AIR_CV_FILL) {
        unsigned sc = air_cv_scratch(w, p);
        if (p->wide) {
          air_vec_emit(w, (AirValue){.op = AIR_V256_LANE_MEM, .type = AIR_U64,
                                     .a = dst, .b = sc, .c = sc, .aux = AIR_LANE_OR,
                                     .imm = p->width});
        } else {
          air_vec_emit(w, (AirValue){.op = AIR_V128_BIN_MEM, .type = AIR_U64,
                                     .a = dst, .b = sc, .c = sc, .aux = AIR_VEC_OR});
        }
      } else {
        unsigned lhs = air_cv_addr(w, f, p->lhs, off, p);
        unsigned rhs = p->rhs == UINT_MAX ? air_cv_scratch(w, p)
                                          : air_cv_addr(w, f, p->rhs, off, p);
        if (lhs == UINT_MAX || rhs == UINT_MAX) return UINT_MAX;
        int lane = p->lane < 0 ? air_cv_lane_of_bit(p->bit) : p->lane;
        if (p->wide) {
          air_vec_emit(w, (AirValue){.op = AIR_V256_LANE_MEM, .type = AIR_U64,
                                     .a = dst, .b = lhs, .c = rhs, .aux = lane,
                                     .imm = p->width});
        } else if (p->lane < 0) {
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

/* Emit one search chunk. On return *has is nonzero when the chunk contains
 * an element satisfying the matched predicate and the index slot already
 * points at the first such element; otherwise it points past the chunk. */
static unsigned air_cv_emit_search_chunk(AirFunction *w, const AirFunction *f,
                                        const AirCvPlan *p, unsigned *has) {
  unsigned i = air_vec_emit(w, (AirValue){.op = AIR_VGET, .type = AIR_U64,
                                          .imm = p->index});
  unsigned off = air_cv_scaled(w, i, p->width);
  unsigned src = air_cv_addr(w, f, p->lhs, off, p);
  if (src == UINT_MAX) return UINT_MAX;
  unsigned broadcast = air_vec_emit(w, (AirValue){.op = AIR_FRAME_ADDR,
      .type = AIR_U64, .imm = (uint64_t)p->scratch});
  unsigned maskaddr = air_vec_emit(w, (AirValue){.op = AIR_FRAME_ADDR,
      .type = AIR_U64, .imm = (uint64_t)(p->scratch + p->vector_bytes)});
  air_vec_emit(w, (AirValue){.op = p->wide ? AIR_X64_V256_CMP : AIR_X64_V128_CMP,
                             .type = AIR_U64, .a = maskaddr, .b = src,
                             .c = broadcast, .aux = (int)__builtin_ctz(p->width)});
  unsigned mm = air_vec_emit(w, (AirValue){
      .op = p->wide ? AIR_X64_V256_MOVEMASK : AIR_X64_V128_MOVEMASK,
      .type = AIR_U64, .a = maskaddr});
  unsigned bits = mm;
  if (p->search_flip)
    bits = air_vec_emit(w, (AirValue){.op = AIR_XOR, .type = AIR_U64, .a = mm,
        .b = air_vec_emit(w, (AirValue){.op = AIR_IMM, .type = AIR_U64,
            .imm = p->wide ? 0xffffffffu : 0xffffu})});
  *has = air_vec_emit(w, (AirValue){.op = AIR_ICMP, .type = AIR_BOOL, .a = bits,
      .b = air_vec_emit(w, (AirValue){.op = AIR_IMM, .type = AIR_U64}),
      .aux = AIR_CC_NE});
  unsigned tz = air_vec_emit(w, (AirValue){.op = AIR_X64_CTZ, .type = AIR_U64,
                                           .a = bits, .aux = 8});
  unsigned laneoff = tz;
  if (p->width > 1)
    laneoff = air_vec_emit(w, (AirValue){.op = AIR_SHR, .type = AIR_U64, .a = tz,
        .b = air_vec_emit(w, (AirValue){.op = AIR_IMM, .type = AIR_U64,
                                        .imm = (unsigned)__builtin_ctz(p->width)})});
  unsigned first = air_vec_emit(w, (AirValue){.op = AIR_ADD, .type = AIR_U64,
                                              .a = i, .b = laneoff});
  unsigned next = air_vec_emit(w, (AirValue){.op = AIR_ADD, .type = AIR_U64, .a = i,
      .b = air_vec_emit(w, (AirValue){.op = AIR_IMM, .type = AIR_U64,
                                      .imm = p->lanes})});
  unsigned chosen = air_vec_emit(w, (AirValue){.op = AIR_SELECT, .type = AIR_U64,
      .a = *has, .b = first, .c = next});
  air_vec_emit(w, (AirValue){.op = AIR_VSET, .type = AIR_U64, .a = chosen,
                             .imm = p->index});
  return next;
}

static void air_cv_emit_fold_scalar(AirFunction *w, const AirCvPlan *p) {
  unsigned acc = air_vec_emit(w, (AirValue){.op = AIR_VGET, .type = AIR_U64,
                                            .imm = p->acc_slot});
  if (p->madd) {
    for (unsigned off = 0; off + 8 <= p->scratch_bytes - 32; off += 8) {
      unsigned addr = air_vec_emit(w, (AirValue){.op = AIR_FRAME_ADDR,
          .type = AIR_U64, .imm = (uint64_t)(p->scratch + (int64_t)off)});
      unsigned lane = air_vec_emit(w, (AirValue){.op = AIR_LOAD, .type = AIR_U64,
                                                 .a = addr, .aux = 8});
      acc = air_vec_emit(w, (AirValue){.op = AIR_ADD, .type = AIR_U64,
                                       .a = acc, .b = lane});
    }
  } else if (p->widen_sum) {
    unsigned end = p->scratch_bytes;
    for (unsigned off = p->wide ? 32 : 16; off < end; off += 8) {
      unsigned addr = air_vec_emit(w, (AirValue){.op = AIR_FRAME_ADDR,
          .type = AIR_U64, .imm = (uint64_t)(p->scratch + (int64_t)off)});
      unsigned lane = air_vec_emit(w, (AirValue){.op = AIR_LOAD, .type = AIR_U64,
                                                 .a = addr, .aux = 8});
      acc = air_vec_emit(w, (AirValue){.op = AIR_ADD, .type = AIR_U64,
                                       .a = acc, .b = lane});
    }
  } else {
    for (unsigned j = 0; j < p->lanes * p->unroll; ++j) {
      unsigned addr = air_vec_emit(w, (AirValue){.op = AIR_FRAME_ADDR,
          .type = AIR_U64, .imm = (uint64_t)(p->scratch + (int64_t)j * p->width)});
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
  }
  air_vec_emit(w, (AirValue){.op = AIR_VSET, .type = AIR_U64, .a = acc,
                             .imm = p->acc_slot});
}

static void air_cv_emit_fold(AirFunction *w, const AirCvPlan *p) {
  /* The 32-bit min/max SSE2 sequence uses memory operands, which require
   * 16-byte alignment; the halving buffer is deliberately unaligned. */
  int aligned_mem_ops = (p->lane == AIR_LANE_MIN_S || p->lane == AIR_LANE_MAX_S) &&
                        p->width == 4;
  if (!p->hreduce || p->madd || aligned_mem_ops || p->kind == AIR_CV_MASK ||
      p->kind == AIR_CV_SEARCH) {
    air_cv_emit_fold_scalar(w, p);
    return;
  }
  unsigned acc = air_vec_emit(w, (AirValue){.op = AIR_VGET, .type = AIR_U64,
                                            .imm = p->acc_slot});
  int64_t fold = (int64_t)p->scratch + (int64_t)p->scratch_bytes - 32;
  unsigned identity = air_cv_identity(p);
  uint64_t repeated = 0;
  for (unsigned k = 0; k < 8; k += p->width) repeated |= (uint64_t)identity << (k * 8);
  for (unsigned j = 0; j < 2; ++j) {
    unsigned addr = air_vec_emit(w, (AirValue){.op = AIR_FRAME_ADDR, .type = AIR_U64,
        .imm = (uint64_t)(fold + 16 + j * 8)});
    air_vec_emit(w, (AirValue){.op = AIR_STORE, .type = AIR_U64, .a = addr,
        .b = air_vec_emit(w, (AirValue){.op = AIR_IMM, .type = AIR_U64,
                                        .imm = repeated}), .aux = 8});
  }
  /* Block list: each 16-byte vector accumulator to fold. */
  int64_t blocks[64];
  unsigned nblocks = 0;
  if (p->widen_sum) {
    unsigned zero = p->wide ? 32 : 16, ab = p->wide ? 32 : 16;
    for (unsigned u = 0; u < p->unroll; ++u)
      for (unsigned half = 0; half < 2; ++half)
        for (unsigned sub = 0; sub < ab / 16; ++sub)
          blocks[nblocks++] = (int64_t)p->scratch + (int64_t)zero +
              (int64_t)u * 2 * ab + (int64_t)half * ab + (int64_t)sub * 16;
  } else {
    for (unsigned u = 0; u < p->unroll; ++u)
      for (unsigned sub = 0; sub < p->vector_bytes / 16; ++sub)
        blocks[nblocks++] = (int64_t)p->scratch + (int64_t)u * p->vector_bytes +
                            (int64_t)sub * 16;
  }
  unsigned width = p->widen_sum ? 8 : p->width;
  unsigned lane = p->widen_sum ? AIR_LANE_ADD : (unsigned)p->lane;
  for (unsigned j = 0; j < nblocks; ++j) {
    unsigned fold_addr = air_vec_emit(w, (AirValue){.op = AIR_FRAME_ADDR,
        .type = AIR_U64, .imm = (uint64_t)fold});
    unsigned acc_addr = air_vec_emit(w, (AirValue){.op = AIR_FRAME_ADDR,
        .type = AIR_U64, .imm = (uint64_t)blocks[j]});
    air_vec_emit(w, (AirValue){.op = AIR_V128_BIN_MEM, .type = AIR_U64,
                               .a = fold_addr, .b = acc_addr, .c = acc_addr,
                               .aux = AIR_VEC_OR});
    for (unsigned step = 8; step >= width; step /= 2) {
      unsigned other = air_vec_emit(w, (AirValue){.op = AIR_FRAME_ADDR,
          .type = AIR_U64, .imm = (uint64_t)(fold + (int64_t)step)});
      unsigned dst = air_vec_emit(w, (AirValue){.op = AIR_FRAME_ADDR,
          .type = AIR_U64, .imm = (uint64_t)fold});
      air_vec_emit(w, (AirValue){.op = AIR_V128_LANE_MEM, .type = AIR_U64,
                                 .a = dst, .b = dst, .c = other, .aux = (int)lane,
                                 .imm = width});
      if (step == width) break;
    }
    unsigned addr = air_vec_emit(w, (AirValue){.op = AIR_FRAME_ADDR,
        .type = AIR_U64, .imm = (uint64_t)fold});
    unsigned v = air_vec_emit(w, (AirValue){.op = AIR_LOAD, .type = AIR_U64, .a = addr,
        .aux = (int)width | (p->red_signed ? 16 : 0)});
    if (lane == AIR_LANE_XOR) {
      acc = air_vec_emit(w, (AirValue){.op = AIR_XOR, .type = AIR_U64, .a = acc, .b = v});
    } else if (lane == AIR_LANE_ADD) {
      acc = air_vec_emit(w, (AirValue){.op = AIR_ADD, .type = AIR_U64, .a = acc, .b = v});
    } else {
      int cc = lane == AIR_LANE_MIN_S ? AIR_CC_SLT :
               lane == AIR_LANE_MAX_S ? AIR_CC_SGT :
               lane == AIR_LANE_MIN_U ? AIR_CC_ULT : AIR_CC_UGT;
      unsigned cmp = air_vec_emit(w, (AirValue){.op = AIR_ICMP, .type = AIR_BOOL,
                                                .a = acc, .b = v, .aux = cc});
      acc = air_vec_emit(w, (AirValue){.op = AIR_SELECT, .type = AIR_U64,
                                       .a = cmp, .b = acc, .c = v});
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
                      (p->kind == AIR_CV_SEARCH ? 1 : 0) +
                      (p->needs_scratch ? 1 : 0);
  /* guard [init] vector [cont] [fold] */
  *w = *f;
  if (p->lane == AIR_LANE_MUL && p->width == 4 && p->sse41)
    w->target_features |= AIR_FEATURE_SSE4_1;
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
  unsigned cont = vec + 1;
  unsigned fold = p->kind == AIR_CV_REDUCE ? vec + 1 + (p->kind == AIR_CV_SEARCH) : 0;

  for (unsigned k = 0; k < f->nb; ++k) {
    if (k == p->head) {
      unsigned start = w->nv;
      unsigned fail;
      air_cv_emit_guard(w, f, p, &fail);
      w->block[w->nb++] = (AirBlock){start, w->nv, fail, scalar_header, AIR_JNZ, 0};
      if (p->needs_scratch) {
        start = w->nv;
        if (!air_cv_emit_init(w, f, p)) goto fail;
        w->block[w->nb++] = (AirBlock){start, w->nv, 0, vec, AIR_JMP, 0};
      }
      start = w->nv;
      if (p->kind == AIR_CV_SEARCH) {
        unsigned has;
        unsigned next = air_cv_emit_search_chunk(w, f, p, &has);
        if (next == UINT_MAX) goto fail;
        w->block[w->nb++] = (AirBlock){start, w->nv, has, scalar_header, AIR_JNZ, 0};
        start = w->nv;
        unsigned j = air_vec_emit(w, (AirValue){.op = AIR_VGET, .type = AIR_U64,
                                                .imm = p->index});
        unsigned n = air_cv_clone(w, f, p->limit_id, p, 0);
        if (n == UINT_MAX) n = air_vec_emit(w, (AirValue){.op = AIR_IMM, .type = AIR_U64});
        unsigned mask = air_vec_emit(w, (AirValue){.op = AIR_IMM, .type = AIR_U64,
            .imm = ~((uint64_t)p->step - 1)});
        unsigned bulk = air_vec_emit(w, (AirValue){.op = AIR_AND, .type = AIR_U64,
                                                   .a = n, .b = mask});
        unsigned cond = air_vec_emit(w, (AirValue){.op = AIR_ICMP, .type = AIR_BOOL,
                                                   .a = j, .b = bulk, .aux = AIR_CC_ULT});
        w->block[w->nb++] = (AirBlock){start, w->nv, cond, vec, AIR_JNZ, 0};
      } else {
        unsigned next = air_cv_emit_chunk(w, f, p);
        if (next == UINT_MAX) goto fail;
        unsigned n = air_cv_clone(w, f, p->limit_id, p, 0);
        if (n == UINT_MAX) n = air_vec_emit(w, (AirValue){.op = AIR_IMM, .type = AIR_U64});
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
  if (w->nb != w->bcap || w->nv > w->vcap || w->nv - f->nv > p->max_new_values)
    goto fail;
  if (air_valid(w)) return 1;
fail:
  free(w->v);
  free(w->block);
  *w = (AirFunction){0};
  return 0;
}

/* Opt-in entry point with an explicit ISA mask (tests simulate AVX2).
 * On success w owns v/block only and borrows everything else from f. */
static int air_cv_try_one(const AirFunction *f, AirFunction *w,
                          AirTarget target, unsigned features,
                          const AirCvPolicy *policy) {
  if (!f || !w || !f->loop_vectorize) return 0;
  if (target != AIR_TARGET_X64_SYSV && target != AIR_TARGET_X64_WIN64 &&
      target != AIR_TARGET_AARCH64 && target != AIR_TARGET_WASM32 &&
      target != AIR_TARGET_WASM64) return 0;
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
    /* 32-byte chunks only on x86-64 with OS-enabled AVX2; SSE2 stays the
     * always-safe fallback. */
    p.hreduce = target == AIR_TARGET_X64_SYSV || target == AIR_TARGET_X64_WIN64;
    p.sse41 = (features & AIR_CPU_SSE4_1) != 0;
    p.wide = (target == AIR_TARGET_X64_SYSV || target == AIR_TARGET_X64_WIN64) &&
             (features & AIR_CPU_AVX2) && !p.madd;
    p.vector_bytes = p.wide ? 32 : 16;
    p.lanes = p.vector_bytes / p.width;
    p.unroll = p.kind == AIR_CV_SEARCH ? 1 : policy->unroll;
    p.max_new_values = policy->max_new_values;
    p.step = p.lanes * p.unroll;
    if (!air_cv_lane_supported(target, &p)) continue;
    if (p.needs_scratch) {
      if (p.kind == AIR_CV_REDUCE) {
        if (p.madd) {
          p.scratch_bytes = 32 * p.unroll;
        } else if (p.widen_sum) {
          unsigned zero = p.wide ? 32 : 16, acc = p.wide ? 32 : 16;
          p.scratch_bytes = zero + 2 * acc * p.unroll;
        } else {
          p.scratch_bytes = p.vector_bytes * p.unroll;
        }
        if (p.hreduce) p.scratch_bytes += 32; /* horizontal fold buffer */
      }
      else if (p.kind == AIR_CV_MASK) p.scratch_bytes = p.vector_bytes * (p.unroll + 1);
      else if (p.kind == AIR_CV_SEARCH) p.scratch_bytes = 2 * p.vector_bytes;
      else p.scratch_bytes = p.vector_bytes;
    }
    if (f->v[p.limit_id].op == AIR_IMM &&
        f->v[p.limit_id].imm < (uint64_t)p.step * AIR_CV_MIN_CHUNKS) continue;
    if (p.needs_scratch) p.scratch = -(int64_t)(f->frame_size + (int)p.scratch_bytes);
    if (air_cv_transform(f, w, &p)) return 1;
  }
  return 0;
}

static inline int air_vectorize_counted_loop_policy(const AirFunction *f,
                                                    AirFunction *w,
                                                    AirTarget target,
                                                    unsigned features,
                                                    const AirCvPolicy *policy) {
  AirFunction cur = *f;
  int owned = 0;
  unsigned budget = policy->max_loops ? policy->max_loops : 1;
  unsigned total = 0;
  for (unsigned round = 0; round < budget; ++round) {
    AirFunction next;
    if (!air_cv_try_one(&cur, &next, target, features, policy)) break;
    unsigned grew = next.nv > cur.nv ? next.nv - cur.nv : 0;
    if (owned) { free(cur.v); free(cur.block); }
    cur = next;
    owned = 1;
    total += grew;
    if (policy->max_total_values && total >= policy->max_total_values) break;
  }
  if (!owned) return 0;
  *w = cur;
  return 1;
}

/* Target features for a given compilation. JIT uses the host probe; AOT
 * uses the configured target and -march selection, never the build host. */
static inline unsigned air_cv_target_features(const AirFunction *f,
                                              AirTarget target) {
  if (target == AIR_TARGET_WASM32 || target == AIR_TARGET_WASM64)
    return AIR_CPU_SIMD128;
  if (target == AIR_TARGET_AARCH64) return AIR_CPU_ASIMD;
  if (target != AIR_TARGET_X64_SYSV && target != AIR_TARGET_X64_WIN64)
    return 0;
  if (!f->is_aot) return air_cpu_features();
  unsigned features = AIR_CPU_SSE2;
  if (f->march_explicit) {
    if (f->target_features & AIR_FEATURE_SSE4_1) features |= AIR_CPU_SSE4_1;
    if (f->target_features & AIR_FEATURE_AVX2) features |= AIR_CPU_AVX | AIR_CPU_AVX2;
  }
  return features;
}

static inline int air_vectorize_counted_loop_features(const AirFunction *f,
                                                      AirFunction *w,
                                                      AirTarget target,
                                                      unsigned features) {
  AirCvPolicy policy = {AIR_CV_UNROLL, AIR_CV_MAX_NEW_VALUES, 4, 8192};
  return air_vectorize_counted_loop_policy(f, w, target, features, &policy);
}

static inline int air_vectorize_counted_loop(const AirFunction *f, AirFunction *w,
                                             AirTarget target) {
  unsigned features = air_cv_target_features(f, target);
  AirCvPolicy policy = {
    f->loop_vectorize_unroll ? f->loop_vectorize_unroll : AIR_CV_UNROLL,
    f->loop_vectorize_max_values ? f->loop_vectorize_max_values : AIR_CV_MAX_NEW_VALUES,
    f->loop_vectorize_max_loops ? f->loop_vectorize_max_loops : 4,
    f->loop_vectorize_max_total ? f->loop_vectorize_max_total : 8192
  };
  return air_vectorize_counted_loop_policy(f, w, target, features, &policy);
}
