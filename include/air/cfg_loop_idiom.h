/* Classical loop-idiom recognition for canonical counted AIR loops.
 *
 * One entry preheader and no other outside edge into a member are required
 * in every family. Admitted shapes:
 *  - top-tested indexed loop (header test, body, latch);
 *  - bottom-tested indexed loop (test in the latch after the increment);
 *  - pointer-increment loop (the body advances pointer slots and the test
 *    decrements a count slot);
 *  - reverse indexed loop (the header tests the old counter and decrements);
 *  - two-way unrolled indexed loop (elements at counter offsets 0 and 1);
 *  - early-exit compare loop (mismatch return 0, success return 1);
 *  - early-exit search loop and __builtin_memchr's cmemsearch shape;
 *  - strlen loop.
 *
 * Only exact, local facts are used. No alias assumption is made and no
 * source provenance is reconstructed from a frame offset. AIR_MEMCPY_SMALL
 * is overlap-safe (memmove), but a forward byte loop is not memmove when
 * dst > src and the ranges overlap, so a copy needs a static direction
 * proof: equal/common-value bases, or frame offsets that are ordered or
 * disjoint (mirrored for reverse loops). The rewrite replaces the body by
 * one memory intrinsic and retires the remaining loop blocks; the ordinary
 * optimizer then removes the dead values.
 */
#pragma once
#include <limits.h>
#include <stdbool.h>
#include "block_loop_info.h"

enum {
  AIR_LOOP_IDIOM_MAX_VALUES = 1024,
  AIR_LOOP_IDIOM_MAX_BLOCKS = 1024,
  AIR_LOOP_IDIOM_MAX_MEMBERS = 16
};

typedef struct {
  unsigned ids[AIR_LOOP_IDIOM_MAX_MEMBERS];
  unsigned count;
} AirLidMembers;

static inline int air_lid_has_member(const AirLidMembers *m, unsigned b) {
  for (unsigned i = 0; i < m->count; i++)
    if (m->ids[i] == b) return 1;
  return 0;
}

static inline int air_lid_members_equal(const AirLidMembers *a,
                                        const AirLidMembers *b) {
  if (a->count != b->count) return 0;
  for (unsigned i = 0; i < a->count; i++)
    if (!air_lid_has_member(b, a->ids[i])) return 0;
  return 1;
}

static inline int air_lid_members_from_loop(const AirLoopInfo *li,
                                            uint32_t lid,
                                            AirLidMembers *out) {
  const AirLoop *lp = &li->loops[lid];
  if (!lp->block_cnt || lp->block_cnt > AIR_LOOP_IDIOM_MAX_MEMBERS) return 0;
  out->count = lp->block_cnt;
  for (unsigned i = 0; i < lp->block_cnt; i++)
    out->ids[i] = li->blocks[lp->block_off + i];
  return 1;
}

typedef enum { AIR_LOOP_IDIOM_COPY, AIR_LOOP_IDIOM_FILL, AIR_LOOP_IDIOM_COMPARE,
               AIR_LOOP_IDIOM_SEARCH, AIR_LOOP_IDIOM_STRLEN,
               AIR_LOOP_IDIOM_SEARCH_RESULT, AIR_LOOP_IDIOM_DIFF } AirLoopIdiomKind;

typedef struct {
  AirLoopIdiomKind kind;
  unsigned header, preheader, body, latch, exit;
  unsigned index_slot, count_slot, result_slot;
  unsigned dst_slot, src_slot; /* UINT_MAX when the base is a direct value. */
  unsigned dst_base, src_base; /* Address base value ids. */
  unsigned count;             /* Elements, not bytes. */
  unsigned width;             /* Bytes per element. */
  unsigned bytes;             /* count * width, at most 128. */
  unsigned fill;              /* Fill byte. */
  unsigned success, fail;     /* Compare exits: equal return and mismatch return. */
  unsigned reverse;           /* Body visits the range from high to low. */
  AirLidMembers members;
} AirLoopIdiom;

/* One bounded set of marked value ids. nv is capped at 1024 by supported(). */
typedef struct { uint64_t bits[AIR_LOOP_IDIOM_MAX_VALUES / 64]; } AirLoopIdiomUsed;

static inline void air_lid_use(AirLoopIdiomUsed *u, unsigned id) {
  u->bits[id >> 6] |= UINT64_C(1) << (id & 63);
}
static inline int air_lid_used(const AirLoopIdiomUsed *u, unsigned id) {
  return (int)((u->bits[id >> 6] >> (id & 63)) & 1);
}

/* A literal through copies, integer extensions and pure constant
 * arithmetic. Any slot read or non-constant producer is refused, so a bound
 * or pointer step is never a runtime value. Optionally marks the whole
 * expression, which is what the loop allowlists consume. */
static inline int air_lid_const_mark(const AirFunction *f, unsigned id,
                                     uint64_t *out, AirLoopIdiomUsed *used,
                                     unsigned depth) {
  if (id >= f->nv || depth > 12) return 0;
  const AirValue *v = &f->v[id];
  uint64_t x = 0, y = 0;
  switch (v->op) {
  case AIR_IMM:
    *out = v->imm;
    break;
  case AIR_COPY:
    if (!air_lid_const_mark(f, v->a, out, used, depth + 1)) return 0;
    break;
  case AIR_ZEXT: case AIR_SEXT: {
    unsigned bits = (unsigned)v->aux * 8;
    if (!bits || bits > 64 ||
        !air_lid_const_mark(f, v->a, &x, used, depth + 1))
      return 0;
    uint64_t mask = bits == 64 ? UINT64_MAX : (UINT64_C(1) << bits) - 1;
    if (v->op == AIR_ZEXT) x &= mask;
    else if (x & (UINT64_C(1) << (bits - 1))) x |= ~mask;
    else x &= mask;
    *out = x;
    break;
  }
  case AIR_ADD: case AIR_SUB: case AIR_MUL: case AIR_SHL: case AIR_SHR:
  case AIR_AND: case AIR_OR: case AIR_XOR:
    if (!air_lid_const_mark(f, v->a, &x, used, depth + 1) ||
        !air_lid_const_mark(f, v->b, &y, used, depth + 1))
      return 0;
    switch (v->op) {
    case AIR_ADD: x += y; break;
    case AIR_SUB: x -= y; break;
    case AIR_MUL: x *= y; break;
    case AIR_SHL: x <<= (unsigned)(y % 64u); break;
    case AIR_SHR: x >>= (unsigned)(y % 64u); break;
    case AIR_AND: x &= y; break;
    case AIR_OR: x |= y; break;
    default: x ^= y; break;
    }
    *out = x;
    break;
  default:
    return 0;
  }
  if (used) air_lid_use(used, id);
  return 1;
}
static inline int air_lid_const(const AirFunction *f, unsigned id, uint64_t *out) {
  return air_lid_const_mark(f, id, out, NULL, 0);
}

/* Mark a literal/normalization chain, rejecting every other producer. */
static inline int air_lid_mark_depth(const AirFunction *f, unsigned id,
                                     AirLoopIdiomUsed *used, unsigned depth) {
  if (id >= f->nv || depth > 16) return 0;
  if (air_lid_used(used, id)) return 1;
  air_lid_use(used, id);
  const AirValue *v = &f->v[id];
  switch (v->op) {
  case AIR_IMM: case AIR_VGET: case AIR_FRAME_ADDR:
    return 1;
  case AIR_COPY: case AIR_ZEXT: case AIR_SEXT:
    return air_lid_mark_depth(f, v->a, used, depth + 1);
  default:
    return 0;
  }
}
static inline int air_lid_mark(const AirFunction *f, unsigned id,
                               AirLoopIdiomUsed *used) {
  return air_lid_mark_depth(f, id, used, 0);
}

/* Every value must be consumed by a checked chain. A dead literal is
   inert: it has no operand and no effect, so it cannot observe an address. */
static inline int air_lid_block_marked(const AirFunction *f, const AirBlock *b,
                                       const AirLoopIdiomUsed *used) {
  for (unsigned i = b->start; i < b->end; i++)
    if (!air_lid_used(used, i) && air_has_side_effect(f->v[i].op)) return 0;
  return 1;
}

static inline int air_lid_vget(const AirFunction *f, unsigned id, unsigned *slot) {
  if (f->v[id].op != AIR_VGET) return 0;
  *slot = f->v[id].imm;
  return 1;
}

/* Walk copies/extensions down to an ADD, marking the walked chain. */
static inline int air_lid_mark_to_add(const AirFunction *f, unsigned id,
                                      AirLoopIdiomUsed *used, unsigned *add) {
  for (unsigned steps = 0; steps < 16; steps++) {
    if (id >= f->nv) return 0;
    air_lid_use(used, id);
    const AirValue *v = &f->v[id];
    if (v->op == AIR_ADD) { *add = id; return 1; }
    if (v->op != AIR_COPY && v->op != AIR_ZEXT && v->op != AIR_SEXT) return 0;
    id = v->a;
  }
  return 0;
}

/* Index expression: the counter, or counter + literal k, through copies and
 * extensions. Marks every consumed value and returns k. */
static inline int air_lid_index(const AirFunction *f, unsigned id, unsigned iv,
                                AirLoopIdiomUsed *used, unsigned *offset) {
  for (unsigned steps = 0; steps < 16; steps++) {
    if (id >= f->nv) return 0;
    air_lid_use(used, id);
    const AirValue *v = &f->v[id];
    if (v->op == AIR_VGET) {
      if (v->imm != iv) return 0;
      *offset = 0;
      return 1;
    }
    if (v->op == AIR_ADD) {
      unsigned sides[2] = {v->a, v->b};
      for (unsigned k = 0; k < 2; k++) {
        uint64_t add;
        unsigned slot;
        if (air_lid_vget(f, sides[k], &slot) && slot == iv &&
            air_lid_const_mark(f, sides[1-k], &add, used, 0) && add < 8) {
          air_lid_use(used, sides[k]);
          *offset = (unsigned)add;
          return 1;
        }
      }
      return 0;
    }
    if (v->op != AIR_COPY && v->op != AIR_ZEXT && v->op != AIR_SEXT) return 0;
    id = v->a;
  }
  return 0;
}

/* (counter + offset) * stride at stride 1, 2, 4 or 8. */
static inline int air_lid_scale(const AirFunction *f, unsigned id, unsigned iv,
                                AirLoopIdiomUsed *used, unsigned *stride,
                                unsigned *offset) {
  if (id >= f->nv) return 0;
  const AirValue *v = &f->v[id];
  uint64_t k;
  if (v->op == AIR_MUL) {
    if (air_lid_const_mark(f, v->b, &k, used, 0) &&
        air_lid_index(f, v->a, iv, used, offset)) {
      air_lid_use(used, id);
      if (k && k <= 8 && !(k & (k - 1))) { *stride = (unsigned)k; return 1; }
      return 0;
    }
    if (air_lid_const_mark(f, v->a, &k, used, 0) &&
        air_lid_index(f, v->b, iv, used, offset)) {
      air_lid_use(used, id);
      if (k && k <= 8 && !(k & (k - 1))) { *stride = (unsigned)k; return 1; }
      return 0;
    }
    return 0;
  }
  if (v->op == AIR_SHL) {
    if (air_lid_const_mark(f, v->b, &k, used, 0) && k < 4 &&
        air_lid_index(f, v->a, iv, used, offset)) {
      air_lid_use(used, id);
      *stride = 1u << k;
      return 1;
    }
    return 0;
  }
  if (air_lid_index(f, id, iv, used, offset)) { *stride = 1; return 1; }
  return 0;
}

/* base + (counter + offset) * stride. The base is one slot read or one frame
 * address; any other pointer arithmetic (a second add, a phi-like slot update,
 * a subtraction) is not this idiom. Marks every consumed value. */
static inline int air_lid_addr(const AirFunction *f, unsigned id, unsigned iv,
                               AirLoopIdiomUsed *used, unsigned *base_slot,
                               unsigned *base_value, unsigned *stride,
                               unsigned *offset) {
  if (id >= f->nv || f->v[id].op != AIR_ADD) return 0;
  const AirValue *v = &f->v[id];
  unsigned pair[2] = {v->a, v->b};
  for (unsigned which = 0; which < 2; which++) {
    unsigned base = pair[which], scaled = pair[1 - which], slot = UINT_MAX;
    const AirValue *bv = &f->v[base];
    if (bv->op == AIR_VGET) slot = bv->imm;
    else if (bv->op != AIR_FRAME_ADDR) continue;
    if (!air_lid_scale(f, scaled, iv, used, stride, offset)) continue;
    air_lid_use(used, id);
    if (!air_lid_mark(f, base, used)) return 0;
    *base_slot = slot;
    *base_value = base;
    return 1;
  }
  return 0;
}

/* A bound is a constant expression, or one slot whose only write in the
 * function is a constant in the preheader. The latter covers `n = 32` spelled
 * as a variable without pretending a runtime value is known. */
static inline int air_lid_bound(const AirFunction *f, unsigned id, unsigned pre,
                                uint64_t *out, AirLoopIdiomUsed *used) {
  if (air_lid_const_mark(f, id, out, used, 0)) return 1;
  unsigned slot;
  if (!air_lid_vget(f, id, &slot)) return 0;
  air_lid_use(used, id);
  unsigned set = UINT_MAX;
  for (unsigned k = 0; k < f->nb; k++) {
    const AirBlock *b = &f->block[k];
    for (unsigned i = b->start; i < b->end; i++)
      if (f->v[i].op == AIR_VSET && f->v[i].imm == slot) {
        if (set != UINT_MAX || k != pre) return 0;
        set = i;
      }
  }
  return set != UINT_MAX && air_lid_const_mark(f, f->v[set].a, out, used, 0);
}

/* The loop test. Only `iv < N`, `iv <= N` and `iv != N` are accepted, with
 * the taken arm entering the body. Returns the exact trip count. */
static inline int air_lid_test(const AirFunction *f, unsigned result, unsigned pre,
                               unsigned *iv, uint64_t *count,
                               AirLoopIdiomUsed *used) {
  if (result >= f->nv) return 0;
  air_lid_use(used, result);
  unsigned test = result;
  const AirValue *v = &f->v[test];
  if (v->op == AIR_ICMP && v->aux == AIR_CC_NE) {
    uint64_t zero;
    if (!air_lid_bound(f, v->b, pre, &zero, used) || zero) return 0;
    test = v->a;
    if (test >= f->nv) return 0;
    air_lid_use(used, test);
    v = &f->v[test];
  }
  if (v->op != AIR_ICMP) return 0;
  AirCc cc = (AirCc)v->aux;
  if (cc != AIR_CC_ULT && cc != AIR_CC_ULE && cc != AIR_CC_NE) return 0;
  unsigned slot;
  uint64_t bound;
  if (!air_lid_vget(f, v->a, &slot) ||
      !air_lid_bound(f, v->b, pre, &bound, used))
    return 0;
  if (!air_lid_mark(f, v->a, used)) return 0;
  if (cc == AIR_CC_ULE) {
    if (bound == UINT64_MAX) return 0;
    bound++;
  }
  if (!bound || bound > 128) return 0;
  *iv = slot;
  *count = bound;
  return 1;
}

typedef enum { AIR_LID_ORIGIN_NONE, AIR_LID_ORIGIN_FRAME, AIR_LID_ORIGIN_VALUE } AirLidOriginKind;

typedef struct {
  AirLidOriginKind kind;
  int64_t offset;  /* Frame offset when kind is FRAME. */
  unsigned value;  /* Defining value id when kind is VALUE. */
} AirLidOrigin;

/* Resolve a base value, and for a slot read its last preheader write. Only a
   frame address, or frame address plus a literal, yields an address origin. */
static inline AirLidOrigin air_lid_origin(const AirFunction *f,
                                          const AirFlow *flow,
                                          unsigned base_slot, unsigned base_value,
                                          unsigned pre,
                                          const AirLidMembers *members) {
  AirLidOrigin none = {AIR_LID_ORIGIN_NONE, 0, UINT_MAX};
  const AirValue *v = &f->v[base_value];
  if (v->op == AIR_FRAME_ADDR)
    return (AirLidOrigin){AIR_LID_ORIGIN_FRAME, (int64_t)v->imm, base_value};
  unsigned def = UINT_MAX, owner = UINT_MAX;
  if (base_slot != UINT_MAX) {
    for (unsigned k = 0; k < f->nb; k++) {
      if (air_lid_has_member(members, k)) continue; /* Entry value, before the loop. */
      const AirBlock *b = &f->block[k];
      for (unsigned i = b->start; i < b->end; i++)
        if (f->v[i].op == AIR_VSET && f->v[i].imm == base_slot) {
          if (def != UINT_MAX) return none; /* Ambiguous reaching definition. */
          def = f->v[i].a; owner = k;
        }
    }
    if (owner != UINT_MAX && !air_flow_dominates(flow, owner, pre))
      return none;
  }
  if (def == UINT_MAX) return none;
  v = &f->v[def];
  if (v->op == AIR_FRAME_ADDR)
    return (AirLidOrigin){AIR_LID_ORIGIN_FRAME, (int64_t)v->imm, def};
  if (v->op == AIR_ADD) {
    unsigned sides[2] = {v->a, v->b};
    for (unsigned k = 0; k < 2; k++) {
      uint64_t off;
      if (f->v[sides[k]].op == AIR_FRAME_ADDR &&
          air_lid_const(f, sides[1 - k], &off))
        return (AirLidOrigin){AIR_LID_ORIGIN_FRAME,
                              (int64_t)f->v[sides[k]].imm + (int64_t)off, def};
    }
  }
  return (AirLidOrigin){AIR_LID_ORIGIN_VALUE, 0, def};
}

/* A forward byte loop is exact when dst <= src (writes stay behind the reads)
   or when the ranges are disjoint (dst >= src + bytes). Equal bases are both. */
static inline int air_lid_copy_safe(const AirFunction *f, const AirFlow *flow,
                                    const AirLoopIdiom *p) {
  if (p->dst_base == p->src_base) return 1;
  AirLidOrigin d = air_lid_origin(f, flow, p->dst_slot, p->dst_base, p->preheader,
                                 &p->members);
  AirLidOrigin s = air_lid_origin(f, flow, p->src_slot, p->src_base, p->preheader,
                                 &p->members);
  if (d.kind == AIR_LID_ORIGIN_VALUE && s.kind == AIR_LID_ORIGIN_VALUE &&
      d.value != UINT_MAX && d.value == s.value) return 1;
  if (d.kind != AIR_LID_ORIGIN_FRAME || s.kind != AIR_LID_ORIGIN_FRAME) return 0;
  if (p->reverse)
    return d.offset >= s.offset ||
           d.offset + (int64_t)p->bytes <= s.offset;
  return d.offset <= s.offset ||
         d.offset >= s.offset + (int64_t)p->bytes;
}

/* Single-slot liveness on arbitrary-nb AirFlow. The idiom retires the latch
   increment, so the counter must be dead on the loop exit; earlier unrelated
   uses of the same reused AIR slot do not matter. */
static inline int air_lid_slot_live_in(const AirFunction *f, const AirFlow *flow,
                                       unsigned exit, unsigned slot) {
  if (exit >= f->nb || exit >= flow->n) return 1;
  unsigned qh = 0, qt = 0;
  int live = 0;
  flow->queued[exit] = 1;
  flow->queue[qt++] = exit;
  while (qh < qt) {
    unsigned k = flow->queue[qh++];
    int killed = 0;
    const AirBlock *b = &f->block[k];
    for (unsigned i = b->start; i < b->end; i++) {
      const AirValue *v = &f->v[i];
      if (v->op == AIR_VGET && v->imm == slot) { live = 1; break; }
      if (v->op == AIR_VSET && v->imm == slot) { killed = 1; break; }
    }
    if (live) break;
    if (killed) continue;
    for (unsigned e = flow->off[k]; e < flow->off[k + 1]; e++) {
      unsigned dst = flow->to[e];
      if (dst < flow->n && !flow->queued[dst]) {
        flow->queued[dst] = 1;
        flow->queue[qt++] = dst;
      }
    }
  }
  for (unsigned i = 0; i < qt; i++) flow->queued[flow->queue[i]] = 0;
  return live;
}

static inline int air_lid_equal(const AirLoopIdiom *a, const AirLoopIdiom *b) {
  return a->kind == b->kind && a->header == b->header &&
         a->preheader == b->preheader && a->body == b->body &&
         a->latch == b->latch && a->exit == b->exit &&
         a->index_slot == b->index_slot && a->count_slot == b->count_slot &&
         a->result_slot == b->result_slot &&
         a->dst_slot == b->dst_slot &&
         a->src_slot == b->src_slot && a->dst_base == b->dst_base &&
         a->src_base == b->src_base && a->count == b->count &&
         a->width == b->width && a->bytes == b->bytes &&
         a->fill == b->fill && a->success == b->success &&
         a->fail == b->fail && a->reverse == b->reverse &&
         air_lid_members_equal(&a->members, &b->members);
}

typedef struct {
  AirFlow flow;
  AirLoopInfo li;
} AirLidCfgProof;

static inline void air_lid_free_cfg(AirLidCfgProof *proof) {
  if (!proof) return;
  air_loop_info_free(&proof->li);
  air_flow_free(&proof->flow);
}

static inline int air_lid_prepare_cfg(const AirFunction *f,
                                      AirLidCfgProof *proof) {
  if (!proof) return 0;
  *proof = (AirLidCfgProof){0};
  if (!f || !f->block || !f->v || !f->vars ||
      f->nb < 3 || f->nb > AIR_LOOP_IDIOM_MAX_BLOCKS ||
      f->nv > AIR_LOOP_IDIOM_MAX_VALUES || (!f->skip_verify && !air_valid(f)))
    return 0;
  for (unsigned k = 0; k < f->nb; k++)
    if (f->block[k].exit == AIR_JMPI) return 0;
  if (!air_flow_build(f, &proof->flow, NULL, 0) ||
      !air_flow_index(&proof->flow) ||
      !air_loop_info_build(f, &proof->flow, &proof->li)) {
    air_lid_free_cfg(proof);
    return 0;
  }
  return 1;
}

static inline int32_t air_lid_loop_for_header(const AirLidCfgProof *proof,
                                              unsigned header) {
  if (!proof || !proof->li.is_header || header >= proof->li.nb ||
      !proof->li.is_header[header])
    return -1;
  int32_t lid = air_loop_of(&proof->li, header);
  return (lid >= 0 && proof->li.loops[lid].header == header) ? lid : -1;
}

static inline int air_lid_pred_is1(const AirFlow *flow, unsigned b, unsigned p0) {
  int saw = 0;
  for (unsigned e = flow->roff[b]; e < flow->roff[b + 1]; e++) {
    unsigned pr = flow->from[e];
    if (!flow->reachable[pr]) continue;
    if (pr != p0) return 0;
    saw = 1;
  }
  return saw;
}

static inline int air_lid_pred_is2(const AirFlow *flow, unsigned b,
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

static inline unsigned air_lid_pred_count(const AirFlow *flow, unsigned b) {
  unsigned uniq[4], n = 0;
  for (unsigned e = flow->roff[b]; e < flow->roff[b + 1]; e++) {
    unsigned pr = flow->from[e];
    if (!flow->reachable[pr]) continue;
    int dup = 0;
    for (unsigned j = 0; j < n && j < 4; j++)
      if (uniq[j] == pr) { dup = 1; break; }
    if (dup) continue;
    if (n < 4) uniq[n] = pr;
    n++;
  }
  return n;
}

static inline int air_lid_succ_single(const AirFlow *flow, unsigned b,
                                      unsigned *dst_out) {
  unsigned first = UINT_MAX;
  for (unsigned e = flow->off[b]; e < flow->off[b + 1]; e++) {
    unsigned t = flow->to[e];
    if (first == UINT_MAX) first = t;
    else if (t != first) return 0;
  }
  if (first == UINT_MAX) return 0;
  *dst_out = first;
  return 1;
}

typedef struct {
  AirLidMembers members;
  unsigned pre, body, exit, latch;
} AirLidCountedShape;

static inline int air_lid_counted_shape(const AirFunction *f, unsigned header,
                                       const AirLidCfgProof *proof,
                                       AirLidCountedShape *shape) {
  int32_t lid = air_lid_loop_for_header(proof, header);
  if (lid < 0) return 0;
  const AirLoop *lp = &proof->li.loops[lid];
  if (lp->irreducible || lp->block_cnt != 3u ||
      lp->preheader == AIR_FLOW_NONE || !lp->preheader_dedicated)
    return 0;
  AirLidMembers members;
  if (!air_lid_members_from_loop(&proof->li, (uint32_t)lid, &members)) return 0;
  unsigned pre = lp->preheader;
  const AirBlock *h = &f->block[header];
  if (h->exit != AIR_JNZ || h->target >= f->nb || h->target == header) return 0;
  unsigned body = h->target, exit = air_jnz_false(h, header);
  if (!air_lid_has_member(&members, body) || exit >= f->nb ||
      air_lid_has_member(&members, exit) || pre == exit)
    return 0;
  unsigned latch = UINT_MAX;
  for (unsigned i = 0; i < members.count; i++) {
    unsigned m = members.ids[i];
    if (m != header && m != body) { latch = m; break; }
  }
  if (latch == UINT_MAX) return 0;
  if (f->block[body].exit != AIR_JMP || f->block[body].target != latch ||
      f->block[latch].exit != AIR_JMP || f->block[latch].target != header)
    return 0;
  if (!air_lid_pred_is2(&proof->flow, header, pre, latch) ||
      !air_lid_pred_is1(&proof->flow, body, header) ||
      !air_lid_pred_is1(&proof->flow, latch, body))
    return 0;
  if (f->block[pre].exit != AIR_JMP && f->block[pre].exit != AIR_NEXT) return 0;
  if (f->block[pre].exit == AIR_JMP && f->block[pre].target != header) return 0;
  *shape = (AirLidCountedShape){members, pre, body, exit, latch};
  return 1;
}

typedef struct {
  AirLidMembers members;
  unsigned pre, body, exit, test;
} AirLidBottomShape;

static inline int air_lid_bottom_shape(const AirFunction *f, unsigned header,
                                      const AirLidCfgProof *proof,
                                      AirLidBottomShape *shape) {
  int32_t lid = air_lid_loop_for_header(proof, header);
  if (lid < 0) return 0;
  const AirLoop *lp = &proof->li.loops[lid];
  if (lp->irreducible || lp->block_cnt != 2u ||
      lp->preheader == AIR_FLOW_NONE || !lp->preheader_dedicated)
    return 0;
  AirLidMembers members;
  if (!air_lid_members_from_loop(&proof->li, (uint32_t)lid, &members)) return 0;
  unsigned pre = lp->preheader;
  unsigned other = (members.ids[0] == header) ? members.ids[1] : members.ids[0];
  unsigned test, body;
  if (f->block[header].exit == AIR_JNZ) { test = header; body = other; }
  else if (f->block[other].exit == AIR_JNZ) { test = other; body = header; }
  else return 0;
  const AirBlock *tb = &f->block[test];
  if (tb->target != body) return 0;
  unsigned exit = air_jnz_false(tb, test);
  if (exit >= f->nb || air_lid_has_member(&members, exit) ||
      !air_lid_pred_is2(&proof->flow, header, pre, other) ||
      !air_lid_pred_is1(&proof->flow, other, header))
    return 0;
  if (f->block[pre].exit != AIR_JMP && f->block[pre].exit != AIR_NEXT) return 0;
  if (f->block[pre].exit == AIR_JMP && f->block[pre].target != header) return 0;
  *shape = (AirLidBottomShape){members, pre, body, exit, test};
  return 1;
}

/* Prove the same fill-byte or load/store identity without conflating the
   caller's distinct induction, latch and overlap obligations. */
static inline int air_lid_prove_fill_copy(const AirFunction *f, AirLoopIdiom *p,
                                         AirLoopIdiomUsed *used, unsigned store,
                                         unsigned nloads, const unsigned *loads,
                                         const unsigned *lwidth, const unsigned *lstride,
                                         const unsigned *lbase_slot, const unsigned *lbase) {
  const AirValue *st = &f->v[store];
  if (nloads == 0) {
    uint64_t fill;
    if (!air_lid_mark(f, st->b, used) || !air_lid_const(f, st->b, &fill))
      return 0;
    unsigned byte = (unsigned)fill & 0xffu;
    for (unsigned j = 0; j < p->width; j++)
      if (((fill >> (8 * j)) & 0xffu) != byte) return 0;
    p->kind = AIR_LOOP_IDIOM_FILL;
    p->fill = byte;
  } else {
    if (lwidth[0] != p->width || lstride[0] != p->width ||
        air_int_width(f->v[loads[0]].type) < p->width * 8)
      return 0;
    unsigned root = st->b;
    for (unsigned steps = 0; steps < 16; steps++) {
      if (root >= f->nv || !air_lid_mark(f, root, used)) return 0;
      const AirValue *v = &f->v[root];
      if (v->op == AIR_COPY || v->op == AIR_ZEXT || v->op == AIR_SEXT) {
        root = v->a;
        continue;
      }
      break;
    }
    if (root != loads[0]) return 0;
    p->kind = AIR_LOOP_IDIOM_COPY;
    p->src_slot = lbase_slot[0];
    p->src_base = lbase[0];
  }
  return 1;
}

/* Exact structural and value proof. Never edits the function. */
static inline int air_lid_match_memory_cfg(const AirFunction *f, unsigned header,
                                           const AirLidCfgProof *proof,
                                           AirLoopIdiom *out) {
  if (!f || !out || !proof || header == 0 || header >= f->nb || f->nb < 4) return 0;
  AirLidCountedShape shape;
  if (!air_lid_counted_shape(f, header, proof, &shape)) return 0;
  const AirLidMembers members = shape.members;
  unsigned pre = shape.pre, body = shape.body, exit = shape.exit, latch = shape.latch;
  const AirBlock *h = &f->block[header];

  AirLoopIdiomUsed used = {{0}};
  unsigned iv;
  uint64_t count;
  if (!air_lid_test(f, h->result, pre, &iv, &count, &used) || iv >= f->nvars)
    return 0;
  if (!air_lid_block_marked(f, h, &used)) return 0;

  /* Counter initialization: exactly one preheader write of literal zero and
     no other read or write outside the loop. A live final counter is refused. */
  unsigned init = UINT_MAX;
  const AirBlock *pb = &f->block[pre];
  for (unsigned i = pb->start; i < pb->end; i++) {
    const AirValue *v = &f->v[i];
    if (v->op == AIR_VGET && v->imm == iv) return 0;
    if (v->op == AIR_VSET && v->imm == iv) {
      if (init != UINT_MAX) return 0;
      init = i;
    }
  }
  if (init == UINT_MAX) return 0;
  uint64_t zero;
  if (!air_lid_const(f, f->v[init].a, &zero) || zero) return 0;
  if (air_lid_slot_live_in(f, &proof->flow, exit, iv)) return 0;

  /* Latch increment: one write of counter + literal one. */
  AirLoopIdiomUsed inced = {{0}};
  unsigned bump = UINT_MAX;
  for (unsigned i = f->block[latch].start; i < f->block[latch].end; i++) {
    const AirValue *v = &f->v[i];
    if (v->op == AIR_VSET && v->imm == iv) {
      if (bump != UINT_MAX) return 0;
      bump = i;
    }
  }
  if (bump == UINT_MAX) return 0;
  unsigned add;
  air_lid_use(&inced, bump);
  if (!air_lid_mark_to_add(f, f->v[bump].a, &inced, &add)) return 0;
  const AirValue *av = &f->v[add];
  unsigned islot, iside, cside;
  uint64_t step, latch_step = 0;
  if (air_lid_vget(f, av->a, &islot) && islot == iv) { iside = av->a; cside = av->b; }
  else if (air_lid_vget(f, av->b, &islot) && islot == iv) { iside = av->b; cside = av->a; }
  else return 0;
  if (!air_lid_mark(f, iside, &inced) ||
      !air_lid_const(f, cside, &step) || step < 1 || step > 2)
    return 0;
  latch_step = step;
  if (!air_lid_mark(f, cside, &inced) ||
      !air_lid_block_marked(f, &f->block[latch], &inced))
    return 0;
  /* Nothing else may write the counter inside the loop. */
  for (unsigned mi = 0; mi < members.count; mi++) {
    unsigned k = members.ids[mi];
    const AirBlock *b = &f->block[k];
    for (unsigned i = b->start; i < b->end; i++)
      if (f->v[i].op == AIR_VSET && f->v[i].imm == iv && i != bump) return 0;
  }

  AirLoopIdiom p = {0};
  p.header = header; p.preheader = pre; p.body = body; p.latch = latch;
  p.exit = exit; p.index_slot = iv; p.count = (unsigned)count;
  p.dst_slot = p.src_slot = UINT_MAX;
  p.dst_base = p.src_base = UINT_MAX;
  p.members = members;

  AirLoopIdiomUsed bused = {{0}};
  unsigned loads[2], stores[2], lbase_slot[2], lbase[2], lwidth[2], loff[2];
  unsigned soff[2], sbase_slot = UINT_MAX, sbase = UINT_MAX, sstride = 0;
  unsigned nloads = 0, nstores = 0;
  for (unsigned mi = 0; mi < members.count; mi++) {
    unsigned k = members.ids[mi];
    const AirBlock *b = &f->block[k];
    for (unsigned i = b->start; i < b->end; i++) {
      const AirValue *v = &f->v[i];
      if (v->op != AIR_LOAD && v->op != AIR_STORE) continue;
      if (k != body || air_mem_is_volatile(v) || air_mem_has_unknown_mode(v) ||
          air_is_float_type(v->type))
        return 0;
      unsigned width = (unsigned)v->aux & 15;
      if (!width || v->aux != (int)width) return 0;
      unsigned slot, base, stride, offset;
      if (!air_lid_addr(f, v->a, iv, &bused, &slot, &base, &stride, &offset) ||
          stride != width || slot == iv || (slot != UINT_MAX && slot >= f->nvars))
        return 0;
      air_lid_use(&bused, i);
      if (v->op == AIR_LOAD) {
        if (nloads == 2) return 0;
        loads[nloads] = i; lbase_slot[nloads] = slot; lbase[nloads] = base;
        lwidth[nloads] = width; loff[nloads] = offset; nloads++;
      } else {
        if (nstores == 2) return 0;
        if (nstores && (slot != sbase_slot || width != sstride)) return 0;
        stores[nstores] = i; sbase_slot = slot; sbase = base;
        sstride = width; soff[nstores] = offset; nstores++;
      }
    }
  }
  p.width = sstride;
  p.dst_slot = sbase_slot;
  p.dst_base = sbase;
  if (!p.width) return 0;

  /* One element per trip, or two elements at offsets {0, 1}. */
  unsigned factor;
  if (nstores == 1 && nloads <= 1) {
    factor = 1;
    if (soff[0] || (nloads && loff[0])) return 0;
  } else if (nstores == 2 && (nloads == 0 || nloads == 2)) {
    factor = 2;
    if (soff[0] == soff[1] || soff[0] + soff[1] != 1) return 0;
    if (nloads && (loff[0] == loff[1] || loff[0] + loff[1] != 1 ||
                   lwidth[0] != p.width || lwidth[1] != p.width ||
                   lbase_slot[0] != lbase_slot[1]))
      return 0;
  } else {
    return 0;
  }
  if (latch_step != factor) return 0;
  p.bytes = factor == 1 ? p.count * p.width
                        : 2 * ((p.count + 1) / 2) * p.width;
  if (p.bytes > 128) return 0;

  if (nloads == 0) {
    unsigned byte = UINT_MAX;
    for (unsigned j = 0; j < nstores; j++) {
      uint64_t fill;
      if (!air_lid_mark(f, f->v[stores[j]].b, &bused) ||
          !air_lid_const(f, f->v[stores[j]].b, &fill))
        return 0;
      unsigned b = (unsigned)fill & 0xffu;
      for (unsigned q = 0; q < p.width; q++)
        if (((fill >> (8 * q)) & 0xffu) != b) return 0;
      if (byte != UINT_MAX && byte != b) return 0;
      byte = b;
    }
    p.kind = AIR_LOOP_IDIOM_FILL;
    p.fill = byte;
  } else {
    p.src_slot = lbase_slot[0];
    p.src_base = lbase[0];
    for (unsigned j = 0; j < nloads; j++)
      if (air_int_width(f->v[loads[j]].type) < p.width * 8) return 0;
    for (unsigned j = 0; j < nstores; j++) {
      unsigned want = UINT_MAX;
      for (unsigned q = 0; q < nloads; q++)
        if (loff[q] == soff[j]) want = loads[q];
      if (want == UINT_MAX) return 0;
      unsigned root = f->v[stores[j]].b;
      for (unsigned steps = 0; steps < 16; steps++) {
        if (root >= f->nv || !air_lid_mark(f, root, &bused)) return 0;
        const AirValue *v = &f->v[root];
        if (v->op == AIR_COPY || v->op == AIR_ZEXT || v->op == AIR_SEXT) {
          root = v->a;
          continue;
        }
        break;
      }
      if (root != want) return 0;
    }
    p.kind = AIR_LOOP_IDIOM_COPY;
  }
  if (!air_lid_block_marked(f, &f->block[body], &bused)) return 0;
  /* Base slots must be loop invariants. */
  for (unsigned mi = 0; mi < members.count; mi++) {
    unsigned k = members.ids[mi];
    const AirBlock *b = &f->block[k];
    for (unsigned i = b->start; i < b->end; i++) {
      const AirValue *v = &f->v[i];
      if (v->op != AIR_VSET) continue;
      if (v->imm == p.dst_slot || (p.kind == AIR_LOOP_IDIOM_COPY && v->imm == p.src_slot))
        return 0;
    }
  }
  if (p.kind == AIR_LOOP_IDIOM_COPY && !air_lid_copy_safe(f, &proof->flow, &p)) return 0;
  *out = p;
  return 1;
}

/* An empty forwarding block: no values, one explicit successor. */
static inline int air_lid_empty_block(const AirFunction *f, unsigned k) {
  if (k >= f->nb) return 0;
  const AirBlock *b = &f->block[k];
  if (b->start != b->end) return 0;
  if (b->exit == AIR_JMP) return b->target < f->nb;
  if (b->exit == AIR_NEXT) return k + 1 < f->nb;
  return 0;
}

/* Root of one copy/extension chain, marking every visited value including
   the terminal producer. Used to relate two loads to their comparison. */
static inline int air_lid_root(const AirFunction *f, unsigned id,
                               AirLoopIdiomUsed *used, unsigned *root) {
  for (unsigned steps = 0; steps < 16; steps++) {
    if (id >= f->nv) return 0;
    air_lid_use(used, id);
    const AirValue *v = &f->v[id];
    if (v->op == AIR_COPY || v->op == AIR_ZEXT || v->op == AIR_SEXT) {
      id = v->a;
      continue;
    }
    *root = id;
    return 1;
  }
  return 0;
}

/* Mark one literal chain and return its value. */
static inline int air_lid_mark_const(const AirFunction *f, unsigned id,
                                     AirLoopIdiomUsed *used, uint64_t *out) {
  return air_lid_const(f, id, out) && air_lid_mark(f, id, used);
}

/* Counter initialization: exactly one preheader write of literal zero and no
   preheader read. A final counter live on any exit is checked separately. */
static inline int air_lid_counter_init(const AirFunction *f, unsigned pre,
                                       unsigned iv, unsigned *init_out) {
  unsigned init = UINT_MAX;
  const AirBlock *pb = &f->block[pre];
  for (unsigned i = pb->start; i < pb->end; i++) {
    const AirValue *v = &f->v[i];
    if (v->op == AIR_VGET && v->imm == iv) return 0;
    if (v->op == AIR_VSET && v->imm == iv) {
      if (init != UINT_MAX) return 0;
      init = i;
    }
  }
  if (init == UINT_MAX) return 0;
  uint64_t zero;
  if (!air_lid_const(f, f->v[init].a, &zero) || zero) return 0;
  *init_out = init;
  return 1;
}

/* Exactly one latch write of counter + literal one, with every value of the
   latch consumed by the increment chain or inert. */
static inline int air_lid_latch_increment(const AirFunction *f, unsigned latch,
                                          unsigned iv, unsigned *bump_out) {
  AirLoopIdiomUsed inced = {{0}};
  unsigned bump = UINT_MAX;
  for (unsigned i = f->block[latch].start; i < f->block[latch].end; i++) {
    const AirValue *v = &f->v[i];
    if (v->op == AIR_VSET && v->imm == iv) {
      if (bump != UINT_MAX) return 0;
      bump = i;
    }
  }
  if (bump == UINT_MAX) return 0;
  unsigned add;
  air_lid_use(&inced, bump);
  if (!air_lid_mark_to_add(f, f->v[bump].a, &inced, &add)) return 0;
  const AirValue *av = &f->v[add];
  unsigned islot, iside, cside;
  uint64_t step;
  if (air_lid_vget(f, av->a, &islot) && islot == iv) { iside = av->a; cside = av->b; }
  else if (air_lid_vget(f, av->b, &islot) && islot == iv) { iside = av->b; cside = av->a; }
  else return 0;
  if (!air_lid_mark(f, iside, &inced) ||
      !air_lid_const(f, cside, &step) || step != 1 ||
      !air_lid_mark(f, cside, &inced) ||
      !air_lid_block_marked(f, &f->block[latch], &inced))
    return 0;
  *bump_out = bump;
  return 1;
}

static inline int air_lid_counter_unique(const AirFunction *f,
                                         const AirLidMembers *members,
                                         unsigned iv, unsigned bump) {
  for (unsigned mi = 0; mi < members->count; mi++) {
    unsigned k = members->ids[mi];
    const AirBlock *b = &f->block[k];
    for (unsigned i = b->start; i < b->end; i++)
      if (f->v[i].op == AIR_VSET && f->v[i].imm == iv && i != bump) return 0;
  }
  return 1;
}

/* Early-exit equality loop: header test, body mismatch branch, one success
   return and one mismatch return. Bridge blocks must be empty forwards. */
static inline int air_lid_match_compare_cfg(const AirFunction *f, unsigned header,
                                            const AirLidCfgProof *proof,
                                            AirLoopIdiom *out) {
  if (!f || !out || !proof || header == 0 || header >= f->nb || f->nb < 4) return 0;
  int32_t lid = air_lid_loop_for_header(proof, header);
  if (lid < 0) return 0;
  const AirLoop *lp = &proof->li.loops[lid];
  if (lp->irreducible || lp->preheader == AIR_FLOW_NONE || !lp->preheader_dedicated)
    return 0;
  AirLidMembers members;
  if (!air_lid_members_from_loop(&proof->li, (uint32_t)lid, &members)) return 0;
  unsigned pre = lp->preheader;
  const AirBlock *h = &f->block[header];
  if (h->exit != AIR_JNZ || h->target >= f->nb || h->target == header) return 0;
  unsigned body = h->target, success = air_jnz_false(h, header);
  if (success >= f->nb || air_lid_has_member(&members, success) ||
      !air_lid_has_member(&members, body) ||
      !air_lid_pred_is1(&proof->flow, body, header) ||
      !air_lid_pred_is1(&proof->flow, success, header))
    return 0;

  /* Forward bridge chain from the body's fallthrough to the latch. */
  AirLidMembers expect = {.ids = {header, body}, .count = 2};
  unsigned k = f->block[body].exit == AIR_JNZ ? air_jnz_false(&f->block[body], body) : body + 1;
  unsigned latch = UINT_MAX;
  for (unsigned steps = 0; steps <= f->nb; steps++) {
    if (k >= f->nb || k == header) return 0;
    if (f->block[k].exit == AIR_JMP && f->block[k].target == header) {
      latch = k;
      break;
    }
    if (!air_lid_empty_block(f, k) || air_lid_pred_count(&proof->flow, k) != 1u)
      return 0;
    if (!air_lid_has_member(&expect, k)) {
      if (expect.count >= AIR_LOOP_IDIOM_MAX_MEMBERS) return 0;
      expect.ids[expect.count++] = k;
    }
    unsigned next = 0;
    if (!air_lid_succ_single(&proof->flow, k, &next)) return 0;
    k = next;
  }
  if (latch == UINT_MAX) return 0;
  if (!air_lid_has_member(&expect, latch)) {
    if (expect.count >= AIR_LOOP_IDIOM_MAX_MEMBERS) return 0;
    expect.ids[expect.count++] = latch;
  }
  if (!air_lid_members_equal(&expect, &members)) return 0;
  if (!air_lid_pred_is2(&proof->flow, header, pre, latch)) return 0;
  if (f->block[pre].exit != AIR_JMP && f->block[pre].exit != AIR_NEXT) return 0;
  if (f->block[pre].exit == AIR_JMP && f->block[pre].target != header) return 0;

  AirLoopIdiomUsed used = {{0}};
  unsigned iv;
  uint64_t count;
  if (!air_lid_test(f, h->result, pre, &iv, &count, &used) || iv >= f->nvars) return 0;
  if (!air_lid_block_marked(f, h, &used)) return 0;
  unsigned init, bump;
  if (!air_lid_counter_init(f, pre, iv, &init) ||
      !air_lid_latch_increment(f, latch, iv, &bump) ||
      !air_lid_counter_unique(f, &members, iv, bump))
    return 0;
  if (air_lid_slot_live_in(f, &proof->flow, success, iv)) return 0;

  /* Body: exactly two loads of the same width, and a mismatch branch. */
  AirLoopIdiomUsed bused = {{0}};
  unsigned loads[2], lslot[2], lbase[2], lwidth[2], nl = 0;
  for (unsigned i = f->block[body].start; i < f->block[body].end; i++) {
    const AirValue *v = &f->v[i];
    if (v->op != AIR_LOAD && v->op != AIR_STORE) continue;
    if (v->op == AIR_STORE || air_mem_is_volatile(v) ||
        air_mem_has_unknown_mode(v) || air_is_float_type(v->type) || nl == 2)
      return 0;
    unsigned width = (unsigned)v->aux & 15;
    if (!width || v->aux != (int)width) return 0;
    unsigned slot, base, stride, offset;
    if (!air_lid_addr(f, v->a, iv, &bused, &slot, &base, &stride, &offset) ||
        stride != width || offset || slot == iv || (slot != UINT_MAX && slot >= f->nvars))
      return 0;
    air_lid_use(&bused, i);
    loads[nl] = i; lslot[nl] = slot; lbase[nl] = base; lwidth[nl] = width;
    nl++;
  }
  if (nl != 2 || lwidth[0] != lwidth[1]) return 0;
  unsigned width = lwidth[0];
  if ((uint64_t)count * width > 128) return 0;

  const AirBlock *bb = &f->block[body];
  if (bb->exit != AIR_JNZ || bb->result >= f->nv) return 0;
  unsigned cond = bb->result;
  air_lid_use(&bused, cond);
  const AirValue *cv = &f->v[cond];
  int invert = 0;
  if (cv->op == AIR_ICMP && (cv->aux == AIR_CC_EQ || cv->aux == AIR_CC_NE)) {
    uint64_t zero;
    unsigned other = UINT_MAX;
    if (air_lid_const(f, cv->b, &zero) && zero == 0) other = cv->a;
    else if (air_lid_const(f, cv->a, &zero) && zero == 0) other = cv->b;
    if (other != UINT_MAX) {
      if (!air_lid_mark(f, other == cv->a ? cv->b : cv->a, &bused))
        return 0;
      air_lid_use(&bused, other);
      invert = cv->aux == AIR_CC_EQ;
      cond = other;
      if (cond >= f->nv) return 0;
      air_lid_use(&bused, cond);
      cv = &f->v[cond];
    }
  }
  if (cv->op != AIR_ICMP || (cv->aux != AIR_CC_EQ && cv->aux != AIR_CC_NE))
    return 0;
  unsigned ra, rb;
  if (!air_lid_root(f, cv->a, &bused, &ra) ||
      !air_lid_root(f, cv->b, &bused, &rb))
    return 0;
  int mismatch = cv->aux == AIR_CC_NE;
  if (invert) mismatch = !mismatch;
  if (!mismatch ||
      !((ra == loads[0] && rb == loads[1]) ||
        (ra == loads[1] && rb == loads[0])))
    return 0;
  if (!air_lid_block_marked(f, bb, &bused)) return 0;

  /* Both exits are literal returns: 1 on equality, 0 on mismatch. */
  const AirBlock *sb = &f->block[success];
  if (sb->exit != AIR_RET) return 0;
  AirLoopIdiomUsed sused = {{0}};
  uint64_t sv;
  if (!air_lid_mark_const(f, sb->result, &sused, &sv) || sv != 1 ||
      !air_lid_block_marked(f, sb, &sused))
    return 0;
  unsigned fail = bb->target;
  if (fail >= f->nb || fail == success || air_lid_has_member(&members, fail) ||
      !air_lid_pred_is1(&proof->flow, fail, body))
    return 0;
  if (air_lid_slot_live_in(f, &proof->flow, fail, iv)) return 0;
  const AirBlock *fb = &f->block[fail];
  if (fb->exit != AIR_RET) return 0;
  AirLoopIdiomUsed fused = {{0}};
  uint64_t fv;
  if (!air_lid_mark_const(f, fb->result, &fused, &fv) || fv != 0 ||
      !air_lid_block_marked(f, fb, &fused))
    return 0;

  AirLoopIdiom p = {0};
  p.kind = AIR_LOOP_IDIOM_COMPARE;
  p.header = header; p.preheader = pre; p.body = body; p.latch = latch;
  p.exit = success; p.success = success; p.fail = fail;
  p.index_slot = iv; p.count = (unsigned)count; p.width = width;
  p.bytes = p.count * width;
  p.dst_slot = lslot[0]; p.src_slot = lslot[1];
  p.dst_base = lbase[0]; p.src_base = lbase[1];
  p.members = members;
  for (unsigned mi = 0; mi < members.count; mi++) {
    unsigned k = members.ids[mi];
    const AirBlock *b = &f->block[k];
    for (unsigned i = b->start; i < b->end; i++) {
      const AirValue *v = &f->v[i];
      if (v->op != AIR_VSET) continue;
      if (v->imm == p.dst_slot || v->imm == p.src_slot) return 0;
    }
  }
  *out = p;
  return 1;
}

/* Bottom-tested counted loop: the counter is incremented in the body and the
   single JNZ test sits in the latch. It runs exactly N times for N >= 1. */
static inline int air_lid_match_do_while_cfg(const AirFunction *f, unsigned header,
                                             const AirLidCfgProof *proof,
                                             AirLoopIdiom *out) {
  if (!f || !out || !proof || header == 0 || header >= f->nb || f->nb < 3) return 0;
  AirLidBottomShape shape;
  if (!air_lid_bottom_shape(f, header, proof, &shape)) return 0;
  const AirLidMembers members = shape.members;
  unsigned pre = shape.pre, body = shape.body, exit = shape.exit, test = shape.test;
  const AirBlock *tb = &f->block[test];

  AirLoopIdiomUsed tused = {{0}};
  unsigned iv;
  uint64_t count;
  if (!air_lid_test(f, tb->result, pre, &iv, &count, &tused) || iv >= f->nvars) return 0;
  if (!air_lid_block_marked(f, tb, &tused)) return 0;
  unsigned init;
  if (!air_lid_counter_init(f, pre, iv, &init)) return 0;
  if (air_lid_slot_live_in(f, &proof->flow, exit, iv)) return 0;

  AirLoopIdiomUsed bused = {{0}};
  unsigned loads[2], stores[2], lbase_slot[2], lbase[2], lstride[2], lwidth[2];
  unsigned nloads = 0, nstores = 0, sbase_slot = UINT_MAX, sbase = UINT_MAX, sstride = 0;
  for (unsigned i = f->block[body].start; i < f->block[body].end; i++) {
    const AirValue *v = &f->v[i];
    if (v->op != AIR_LOAD && v->op != AIR_STORE) continue;
    if (air_mem_is_volatile(v) || air_mem_has_unknown_mode(v) ||
        air_is_float_type(v->type))
      return 0;
    unsigned width = (unsigned)v->aux & 15;
    if (!width || v->aux != (int)width) return 0;
    unsigned slot, base, stride, offset;
    if (!air_lid_addr(f, v->a, iv, &bused, &slot, &base, &stride, &offset) ||
        stride != width || offset || slot == iv || (slot != UINT_MAX && slot >= f->nvars))
      return 0;
    air_lid_use(&bused, i);
    if (v->op == AIR_LOAD) {
      if (nloads == 2) return 0;
      loads[nloads] = i; lbase_slot[nloads] = slot; lbase[nloads] = base;
      lstride[nloads] = stride; lwidth[nloads] = width; nloads++;
    } else {
      if (nstores == 1) return 0;
      stores[nstores] = i; sbase_slot = slot; sbase = base;
      sstride = stride; nstores++;
    }
  }
  if (nstores != 1 || nloads > 1) return 0;

  /* The body also advances the counter exactly once. */
  unsigned bump = UINT_MAX;
  for (unsigned i = f->block[body].start; i < f->block[body].end; i++)
    if (f->v[i].op == AIR_VSET && f->v[i].imm == iv) {
      if (bump != UINT_MAX) return 0;
      bump = i;
    }
  if (bump == UINT_MAX) return 0;
  unsigned add;
  air_lid_use(&bused, bump);
  if (!air_lid_mark_to_add(f, f->v[bump].a, &bused, &add)) return 0;
  const AirValue *av = &f->v[add];
  unsigned islot, iside, cside;
  uint64_t step;
  if (air_lid_vget(f, av->a, &islot) && islot == iv) { iside = av->a; cside = av->b; }
  else if (air_lid_vget(f, av->b, &islot) && islot == iv) { iside = av->b; cside = av->a; }
  else return 0;
  if (!air_lid_mark(f, iside, &bused) ||
      !air_lid_const(f, cside, &step) || step != 1 ||
      !air_lid_mark(f, cside, &bused) ||
      !air_lid_counter_unique(f, &members, iv, bump))
    return 0;

  AirLoopIdiom p = {0};
  p.header = header; p.preheader = pre; p.body = body; p.latch = test;
  p.exit = exit; p.index_slot = iv; p.count = (unsigned)count;
  p.dst_slot = p.src_slot = UINT_MAX;
  p.dst_base = p.src_base = UINT_MAX;
  p.members = members;
  p.width = sstride;
  p.dst_slot = sbase_slot;
  p.dst_base = sbase;
  p.bytes = p.count * p.width;
  if (!p.width || p.bytes > 128) return 0;

  if (!air_lid_prove_fill_copy(f, &p, &bused, stores[0], nloads, loads,
                               lwidth, lstride, lbase_slot, lbase)) return 0;
  if (!air_lid_block_marked(f, &f->block[body], &bused)) return 0;
  for (unsigned mi = 0; mi < members.count; mi++) {
    unsigned k = members.ids[mi];
    const AirBlock *b = &f->block[k];
    for (unsigned i = b->start; i < b->end; i++) {
      const AirValue *v = &f->v[i];
      if (v->op != AIR_VSET) continue;
      if (v->imm == p.dst_slot ||
          (p.kind == AIR_LOOP_IDIOM_COPY && v->imm == p.src_slot))
        return 0;
    }
  }
  if (p.kind == AIR_LOOP_IDIOM_COPY && !air_lid_copy_safe(f, &proof->flow, &p)) return 0;
  *out = p;
  return 1;
}

/* Pointer-increment loop: the body copies through two advancing pointer slots
   (or fills through one) and the single test decrements a count slot. The
   entry count must be one literal so the bulk intrinsic has an exact size. */
static inline int air_lid_match_pointer_cfg(const AirFunction *f, unsigned header,
                                            const AirLidCfgProof *proof,
                                            AirLoopIdiom *out) {
  if (!f || !out || !proof || header == 0 || header >= f->nb || f->nb < 3) return 0;
  AirLidBottomShape shape;
  if (!air_lid_bottom_shape(f, header, proof, &shape)) return 0;
  const AirLidMembers members = shape.members;
  unsigned pre = shape.pre, body = shape.body, exit = shape.exit, test = shape.test;
  const AirBlock *tb = &f->block[test];
  if (f->block[body].exit != AIR_JMP || f->block[body].target != test) return 0;

  /* Test: old count nonzero, then one decrement by a literal one. */
  AirLoopIdiomUsed tused = {{0}};
  unsigned cond = tb->result, tested = UINT_MAX, count_slot = UINT_MAX;
  if (cond >= f->nv) return 0;
  air_lid_use(&tused, cond);
  const AirValue *cv = &f->v[cond];
  if (air_lid_vget(f, cond, &count_slot)) {
    tested = cond;
    if (count_slot >= f->nvars || !air_lid_mark(f, tested, &tused))
      return 0;
  } else {
    if (cv->op != AIR_ICMP || cv->aux != AIR_CC_NE) return 0;
    uint64_t zero;
    if (air_lid_vget(f, cv->a, &count_slot) && air_lid_const(f, cv->b, &zero) && !zero)
      tested = cv->a;
    else if (air_lid_vget(f, cv->b, &count_slot) && air_lid_const(f, cv->a, &zero) && !zero)
      tested = cv->b;
    else return 0;
    if (count_slot >= f->nvars ||
        !air_lid_mark(f, tested, &tused) ||
        !air_lid_mark(f, tested == cv->a ? cv->b : cv->a, &tused))
      return 0;
  }

  unsigned bump = UINT_MAX;
  for (unsigned i = tb->start; i < tb->end; i++)
    if (f->v[i].op == AIR_VSET && f->v[i].imm == count_slot) {
      if (bump != UINT_MAX) return 0;
      bump = i;
    }
  if (bump == UINT_MAX) return 0;
  air_lid_use(&tused, bump);
  unsigned sub = UINT_MAX, id = f->v[bump].a;
  for (unsigned steps = 0; steps < 16; steps++) {
    if (id >= f->nv) return 0;
    air_lid_use(&tused, id);
    const AirValue *v = &f->v[id];
    if (v->op == AIR_SUB) { sub = id; break; }
    if (v->op != AIR_COPY && v->op != AIR_ZEXT && v->op != AIR_SEXT) return 0;
    id = v->a;
  }
  uint64_t one;
  if (sub == UINT_MAX || f->v[sub].a != tested ||
      !air_lid_const(f, f->v[sub].b, &one) || one != 1 ||
      !air_lid_mark(f, f->v[sub].b, &tused) ||
      !air_lid_block_marked(f, tb, &tused))
    return 0;

  /* Entry count: one preheader write of a literal. */
  unsigned init = UINT_MAX;
  const AirBlock *pb = &f->block[pre];
  for (unsigned i = pb->start; i < pb->end; i++) {
    const AirValue *v = &f->v[i];
    if (v->op == AIR_VSET && v->imm == count_slot) {
      if (init != UINT_MAX) return 0;
      init = i;
    }
  }
  if (init == UINT_MAX) return 0;
  uint64_t trips;
  if (!air_lid_const(f, f->v[init].a, &trips) || !trips || trips > 128) return 0;
  if (air_lid_slot_live_in(f, &proof->flow, exit, count_slot)) return 0;

  /* Body: one advancing pointer per memory side, addressed directly. */
  AirLoopIdiomUsed bused = {{0}};
  unsigned base_slot[2] = {UINT_MAX, UINT_MAX}, base_val[2] = {0, 0};
  unsigned width = 0, nloads = 0, nstores = 0, load_id = UINT_MAX, store_id = UINT_MAX;
  for (unsigned i = f->block[body].start; i < f->block[body].end; i++) {
    const AirValue *v = &f->v[i];
    if (v->op != AIR_LOAD && v->op != AIR_STORE) continue;
    if (air_mem_is_volatile(v) || air_mem_has_unknown_mode(v) ||
        air_is_float_type(v->type))
      return 0;
    unsigned w = (unsigned)v->aux & 15;
    if (!w || v->aux != (int)w || (width && w != width)) return 0;
    width = w;
    unsigned slot;
    if (!air_lid_vget(f, v->a, &slot) || slot >= f->nvars) return 0;
    air_lid_use(&bused, v->a);
    air_lid_use(&bused, i);
    unsigned which = v->op == AIR_LOAD ? 0 : 1;
    if (v->op == AIR_LOAD) { if (nloads++) return 0; load_id = i; }
    else { if (nstores++) return 0; store_id = i; }
    base_slot[which] = slot;
    base_val[which] = v->a;
  }
  if (nstores != 1 || nloads > 1) return 0;

  /* The body advances each used pointer by exactly one element width. */
  for (unsigned which = 0; which < 2; which++) {
    if (which == 0 && !nloads) continue;
    if (base_slot[which] == UINT_MAX) return 0;
    unsigned vb = UINT_MAX;
    for (unsigned i = f->block[body].start; i < f->block[body].end; i++)
      if (f->v[i].op == AIR_VSET && f->v[i].imm == base_slot[which]) {
        if (vb != UINT_MAX) return 0;
        vb = i;
      }
    if (vb == UINT_MAX || base_val[which] >= vb) return 0;
    unsigned add;
    air_lid_use(&bused, vb);
    if (!air_lid_mark_to_add(f, f->v[vb].a, &bused, &add)) return 0;
    const AirValue *av = &f->v[add];
    unsigned side, step_side;
    if (av->a == base_val[which]) side = av->a, step_side = av->b;
    else if (av->b == base_val[which]) side = av->b, step_side = av->a;
    else return 0;
    uint64_t step;
    if (!air_lid_const_mark(f, step_side, &step, &bused, 0) || step != width ||
        !air_lid_mark(f, side, &bused))
      return 0;
  }
  if (base_slot[0] == base_slot[1] && nloads) return 0;
  for (unsigned mi = 0; mi < members.count; mi++) {
    unsigned k = members.ids[mi];
    const AirBlock *b = &f->block[k];
    for (unsigned i = b->start; i < b->end; i++) {
      const AirValue *v = &f->v[i];
      if (v->op != AIR_VSET) continue;
      if (v->imm == base_slot[1] || (nloads && v->imm == base_slot[0]))
        continue; /* Checked pointer advance above. */
      if (v->imm != count_slot || k != test) return 0;
    }
  }

  AirLoopIdiom p = {0};
  p.header = header; p.preheader = pre; p.body = body; p.latch = test;
  p.exit = exit; p.index_slot = count_slot; p.count = (unsigned)trips;
  p.width = width; p.bytes = p.count * width;
  p.dst_slot = base_slot[1];
  p.src_slot = nloads ? base_slot[0] : UINT_MAX;
  p.dst_base = base_val[1];
  p.src_base = nloads ? base_val[0] : UINT_MAX;
  p.members = members;
  p.kind = nloads ? AIR_LOOP_IDIOM_COPY : AIR_LOOP_IDIOM_FILL;
  if (!p.width || p.bytes > 128 || store_id == UINT_MAX) return 0;
  const AirValue *st = &f->v[store_id];
  if (p.kind == AIR_LOOP_IDIOM_FILL) {
    uint64_t fill;
    if (!air_lid_mark(f, st->b, &bused) || !air_lid_const(f, st->b, &fill))
      return 0;
    unsigned byte = (unsigned)fill & 0xffu;
    for (unsigned j = 0; j < p.width; j++)
      if (((fill >> (8 * j)) & 0xffu) != byte) return 0;
    p.fill = byte;
  } else {
    unsigned root = st->b;
    for (unsigned steps = 0; steps < 16; steps++) {
      if (root >= f->nv || !air_lid_mark(f, root, &bused)) return 0;
      const AirValue *v = &f->v[root];
      if (v->op == AIR_COPY || v->op == AIR_ZEXT || v->op == AIR_SEXT) {
        root = v->a;
        continue;
      }
      break;
    }
    if (root != load_id) return 0;
  }
  if (!air_lid_block_marked(f, &f->block[body], &bused)) return 0;
  if (air_lid_slot_live_in(f, &proof->flow, exit, base_slot[0]) ||
      (nloads && air_lid_slot_live_in(f, &proof->flow, exit, base_slot[1])))
    return 0;
  if (p.kind == AIR_LOOP_IDIOM_COPY && !air_lid_copy_safe(f, &proof->flow, &p)) return 0;
  *out = p;
  return 1;
}

/* Reverse counted loop: the header test decrements the counter and branches
   while the old value is nonzero, so the body visits [0, N) high to low. */
static inline int air_lid_match_reverse_cfg(const AirFunction *f, unsigned header,
                                            const AirLidCfgProof *proof,
                                            AirLoopIdiom *out) {
  if (!f || !out || !proof || header == 0 || header >= f->nb || f->nb < 4) return 0;
  AirLidCountedShape shape;
  if (!air_lid_counted_shape(f, header, proof, &shape)) return 0;
  const AirLidMembers members = shape.members;
  unsigned pre = shape.pre, body = shape.body, exit = shape.exit, latch = shape.latch;
  const AirBlock *h = &f->block[header];

  /* Test on the old counter, then one decrement by a literal one. */
  AirLoopIdiomUsed tused = {{0}};
  unsigned cond = h->result, tested = UINT_MAX, iv = UINT_MAX;
  if (cond >= f->nv) return 0;
  air_lid_use(&tused, cond);
  const AirValue *cv = &f->v[cond];
  /* Strip the usual `icmp ne (test, 0)` wrapper; `eq` would invert the arm. */
  if (cv->op == AIR_ICMP && cv->aux == AIR_CC_NE) {
    uint64_t z;
    if (air_lid_const_mark(f, cv->b, &z, &tused, 0) && !z) {
      cond = cv->a;
      if (cond >= f->nv) return 0;
      air_lid_use(&tused, cond);
      cv = &f->v[cond];
    }
  }
  if (air_lid_vget(f, cond, &iv)) {
    tested = cond;
  } else {
    if (cv->op != AIR_ICMP || (cv->aux != AIR_CC_NE && cv->aux != AIR_CC_UGT))
      return 0;
    uint64_t z;
    if (air_lid_vget(f, cv->a, &iv) && air_lid_const_mark(f, cv->b, &z, &tused, 0) && !z)
      tested = cv->a;
    else if (air_lid_vget(f, cv->b, &iv) && air_lid_const_mark(f, cv->a, &z, &tused, 0) && !z)
      tested = cv->b;
    else return 0;
  }
  if (!air_lid_mark(f, tested, &tused) || iv >= f->nvars) return 0;

  unsigned bump = UINT_MAX;
  for (unsigned i = h->start; i < h->end; i++)
    if (f->v[i].op == AIR_VSET && f->v[i].imm == iv) {
      if (bump != UINT_MAX) return 0;
      bump = i;
    }
  if (bump == UINT_MAX) return 0;
  air_lid_use(&tused, bump);
  unsigned sub = UINT_MAX, id = f->v[bump].a;
  for (unsigned steps = 0; steps < 16; steps++) {
    if (id >= f->nv) return 0;
    air_lid_use(&tused, id);
    const AirValue *v = &f->v[id];
    if (v->op == AIR_SUB) { sub = id; break; }
    if (v->op != AIR_COPY && v->op != AIR_ZEXT && v->op != AIR_SEXT) return 0;
    id = v->a;
  }
  uint64_t one;
  if (sub == UINT_MAX || f->v[sub].a != tested ||
      !air_lid_const(f, f->v[sub].b, &one) || one != 1 ||
      !air_lid_mark(f, f->v[sub].b, &tused) ||
      !air_lid_block_marked(f, h, &tused))
    return 0;

  /* Entry counter: one preheader write of a literal. */
  unsigned init = UINT_MAX;
  const AirBlock *pb = &f->block[pre];
  for (unsigned i = pb->start; i < pb->end; i++) {
    const AirValue *v = &f->v[i];
    if (v->op == AIR_VSET && v->imm == iv) {
      if (init != UINT_MAX) return 0;
      init = i;
    }
  }
  if (init == UINT_MAX) return 0;
  uint64_t trips;
  if (!air_lid_const(f, f->v[init].a, &trips) || !trips || trips > 128) return 0;
  if (air_lid_slot_live_in(f, &proof->flow, exit, iv)) return 0;

  AirLoopIdiomUsed bused = {{0}};
  unsigned loads[2], stores[2], lbase_slot[2], lbase[2], lstride[2], lwidth[2];
  unsigned nloads = 0, nstores = 0, sbase_slot = UINT_MAX, sbase = UINT_MAX, sstride = 0;
  for (unsigned i = f->block[body].start; i < f->block[body].end; i++) {
    const AirValue *v = &f->v[i];
    if (v->op != AIR_LOAD && v->op != AIR_STORE) continue;
    if (air_mem_is_volatile(v) || air_mem_has_unknown_mode(v) ||
        air_is_float_type(v->type))
      return 0;
    unsigned width = (unsigned)v->aux & 15;
    if (!width || v->aux != (int)width) return 0;
    unsigned slot, base, stride, offset;
    if (!air_lid_addr(f, v->a, iv, &bused, &slot, &base, &stride, &offset) ||
        stride != width || offset || slot == iv || (slot != UINT_MAX && slot >= f->nvars))
      return 0;
    air_lid_use(&bused, i);
    if (v->op == AIR_LOAD) {
      if (nloads == 2) return 0;
      loads[nloads] = i; lbase_slot[nloads] = slot; lbase[nloads] = base;
      lstride[nloads] = stride; lwidth[nloads] = width; nloads++;
    } else {
      if (nstores == 1) return 0;
      stores[nstores] = i; sbase_slot = slot; sbase = base;
      sstride = stride; nstores++;
    }
  }
  if (nstores != 1 || nloads > 1) return 0;

  AirLoopIdiom p = {0};
  p.header = header; p.preheader = pre; p.body = body; p.latch = latch;
  p.exit = exit; p.index_slot = iv; p.count = (unsigned)trips;
  p.dst_slot = p.src_slot = UINT_MAX;
  p.dst_base = p.src_base = UINT_MAX;
  p.members = members;
  p.reverse = 1;
  p.width = sstride;
  p.dst_slot = sbase_slot;
  p.dst_base = sbase;
  p.bytes = p.count * p.width;
  if (!p.width || p.bytes > 128) return 0;

  if (!air_lid_prove_fill_copy(f, &p, &bused, stores[0], nloads, loads,
                               lwidth, lstride, lbase_slot, lbase)) return 0;
  if (!air_lid_block_marked(f, &f->block[body], &bused)) return 0;
  AirLoopIdiomUsed lused = {{0}};
  if (!air_lid_block_marked(f, &f->block[latch], &lused)) return 0;
  for (unsigned mi = 0; mi < members.count; mi++) {
    unsigned k = members.ids[mi];
    const AirBlock *b = &f->block[k];
    for (unsigned i = b->start; i < b->end; i++) {
      const AirValue *v = &f->v[i];
      if (v->op != AIR_VSET) continue;
      if (v->imm == p.dst_slot ||
          (p.kind == AIR_LOOP_IDIOM_COPY && v->imm == p.src_slot))
        return 0;
    }
  }
  if (p.kind == AIR_LOOP_IDIOM_COPY && !air_lid_copy_safe(f, &proof->flow, &p)) return 0;
  *out = p;
  return 1;
}

/* Search loop: `for (i = 0; i < n; i++) if (src[i] == needle) return src + i;
   return 0;` lowered to one AIR_MEMCHR. The count stays dynamic; only the
   first-match semantics and the exact address form are proved. */
static inline int air_lid_match_search_cfg(const AirFunction *f, unsigned header,
                                           const AirLidCfgProof *proof,
                                           AirLoopIdiom *out) {
  if (!f || !out || !proof || header == 0 || header >= f->nb || f->nb < 4) return 0;
  int32_t lid = air_lid_loop_for_header(proof, header);
  if (lid < 0) return 0;
  const AirLoop *lp = &proof->li.loops[lid];
  if (lp->irreducible || lp->preheader == AIR_FLOW_NONE || !lp->preheader_dedicated)
    return 0;
  AirLidMembers members;
  if (!air_lid_members_from_loop(&proof->li, (uint32_t)lid, &members)) return 0;
  unsigned pre = lp->preheader;
  const AirBlock *h = &f->block[header];
  if (h->exit != AIR_JNZ || h->target >= f->nb || h->target == header) return 0;
  unsigned body = h->target, success = air_jnz_false(h, header);
  if (success >= f->nb || air_lid_has_member(&members, success) ||
      !air_lid_has_member(&members, body) ||
      !air_lid_pred_is1(&proof->flow, body, header))
    return 0;

  AirLidMembers expect = {.ids = {header, body}, .count = 2};
  unsigned k = f->block[body].exit == AIR_JNZ ? air_jnz_false(&f->block[body], body) : body + 1;
  unsigned latch = UINT_MAX;
  for (unsigned steps = 0; steps <= f->nb; steps++) {
    if (k >= f->nb || k == header) return 0;
    if (f->block[k].exit == AIR_JMP && f->block[k].target == header) { latch = k; break; }
    if (!air_lid_empty_block(f, k) || air_lid_pred_count(&proof->flow, k) != 1u) return 0;
    if (!air_lid_has_member(&expect, k)) {
      if (expect.count >= AIR_LOOP_IDIOM_MAX_MEMBERS) return 0;
      expect.ids[expect.count++] = k;
    }
    unsigned next = 0;
    if (!air_lid_succ_single(&proof->flow, k, &next)) return 0;
    k = next;
  }
  if (latch == UINT_MAX) return 0;
  if (!air_lid_has_member(&expect, latch)) {
    if (expect.count >= AIR_LOOP_IDIOM_MAX_MEMBERS) return 0;
    expect.ids[expect.count++] = latch;
  }
  if (!air_lid_members_equal(&expect, &members)) return 0;
  if (!air_lid_pred_is2(&proof->flow, header, pre, latch)) return 0;
  if (f->block[pre].exit != AIR_JMP && f->block[pre].exit != AIR_NEXT) return 0;
  if (f->block[pre].exit == AIR_JMP && f->block[pre].target != header) return 0;

  /* Header test: counter < count, count is a slot (dynamic is the point). */
  AirLoopIdiomUsed used = {{0}};
  unsigned cond = h->result, iv = UINT_MAX, count_slot = UINT_MAX;
  if (cond >= f->nv) return 0;
  air_lid_use(&used, cond);
  const AirValue *cv = &f->v[cond];
  if (cv->op == AIR_ICMP && cv->aux == AIR_CC_NE) {
    uint64_t z;
    if (!air_lid_const_mark(f, cv->b, &z, &used, 0) || z) return 0;
    cond = cv->a;
    if (cond >= f->nv) return 0;
    air_lid_use(&used, cond);
    cv = &f->v[cond];
  }
  if (cv->op != AIR_ICMP || cv->aux != AIR_CC_ULT) return 0;
  unsigned ia, ib;
  if (!air_lid_root(f, cv->a, &used, &ia) ||
      !air_lid_root(f, cv->b, &used, &ib))
    return 0;
  if (f->v[ia].op != AIR_VGET || f->v[ib].op != AIR_VGET) return 0;
  iv = f->v[ia].imm;
  count_slot = f->v[ib].imm;
  if (iv >= f->nvars || count_slot >= f->nvars || iv == count_slot) return 0;
  if (!air_lid_block_marked(f, h, &used)) return 0;

  unsigned init;
  if (!air_lid_counter_init(f, pre, iv, &init)) return 0;
  if (air_lid_slot_live_in(f, &proof->flow, success, iv)) return 0;
  unsigned bump;
  if (!air_lid_latch_increment(f, latch, iv, &bump) ||
      !air_lid_counter_unique(f, &members, iv, bump))
    return 0;

  /* Body: one byte load at src + i, compared equal to the needle slot. */
  AirLoopIdiomUsed bused = {{0}};
  unsigned load = UINT_MAX, load_slot = UINT_MAX, load_base = UINT_MAX;
  for (unsigned i = f->block[body].start; i < f->block[body].end; i++) {
    const AirValue *v = &f->v[i];
    if (v->op != AIR_LOAD) continue;
    if (load != UINT_MAX || air_mem_is_volatile(v) || air_mem_has_unknown_mode(v) ||
        air_is_float_type(v->type) || (v->aux & 15) != 1 || v->aux != 1)
      return 0;
    unsigned slot, base, stride, offset;
    if (!air_lid_addr(f, v->a, iv, &bused, &slot, &base, &stride, &offset) ||
        stride != 1 || offset || slot == iv || (slot != UINT_MAX && slot >= f->nvars))
      return 0;
    air_lid_use(&bused, i);
    load = i; load_slot = slot; load_base = base;
  }
  if (load == UINT_MAX || load_slot == UINT_MAX) return 0;

  const AirBlock *bb = &f->block[body];
  if (bb->exit != AIR_JNZ || bb->result >= f->nv) return 0;
  unsigned bcond = bb->result;
  air_lid_use(&bused, bcond);
  cv = &f->v[bcond];
  if (cv->op == AIR_ICMP && cv->aux == AIR_CC_NE) {
    uint64_t z;
    if (!air_lid_const_mark(f, cv->b, &z, &bused, 0) || z) return 0;
    bcond = cv->a;
    if (bcond >= f->nv) return 0;
    air_lid_use(&bused, bcond);
    cv = &f->v[bcond];
  }
  if (cv->op != AIR_ICMP || cv->aux != AIR_CC_EQ) return 0;
  unsigned ra, rb, needle_slot = UINT_MAX;
  if (!air_lid_root(f, cv->a, &bused, &ra) ||
      !air_lid_root(f, cv->b, &bused, &rb))
    return 0;
  if (ra == load) needle_slot = rb < f->nv && f->v[rb].op == AIR_VGET ? f->v[rb].imm : UINT_MAX;
  else if (rb == load) needle_slot = ra < f->nv && f->v[ra].op == AIR_VGET ? f->v[ra].imm : UINT_MAX;
  else return 0;
  if (needle_slot == UINT_MAX || needle_slot >= f->nvars ||
      needle_slot == iv || needle_slot == load_slot)
    return 0;
  if (!air_lid_block_marked(f, bb, &bused)) return 0;

  unsigned found = bb->target;
  if (found >= f->nb || found == success || air_lid_has_member(&members, found) ||
      !air_lid_pred_is1(&proof->flow, found, body))
    return 0;

  /* Not-found exit: literal zero. */
  const AirBlock *sb = &f->block[success];
  AirLoopIdiomUsed sused = {{0}};
  uint64_t sv;
  if (sb->exit != AIR_RET || !air_lid_pred_is1(&proof->flow, success, header) ||
      !air_lid_mark_const(f, sb->result, &sused, &sv) || sv != 0 ||
      !air_lid_block_marked(f, sb, &sused))
    return 0;

  /* Found exit: returns exactly src + i, which becomes the memchr result. */
  const AirBlock *fb = &f->block[found];
  AirLoopIdiomUsed fused = {{0}};
  if (fb->exit != AIR_RET) return 0;
  unsigned faddr = fb->result, fslot, fbase, fstride, foff;
  if (!air_lid_addr(f, faddr, iv, &fused, &fslot, &fbase, &fstride, &foff) ||
      fstride != 1 || foff || fslot != load_slot)
    return 0;
  if (!air_lid_block_marked(f, fb, &fused)) return 0;

  /* Source/needle/count slots are loop invariants. */
  for (unsigned mi = 0; mi < members.count; mi++) {
    unsigned j = members.ids[mi];
    const AirBlock *b = &f->block[j];
    for (unsigned i = b->start; i < b->end; i++) {
      const AirValue *v = &f->v[i];
      if (v->op != AIR_VSET) continue;
      if (v->imm == load_slot || v->imm == needle_slot || v->imm == count_slot)
        return 0;
    }
  }

  AirLoopIdiom p = {0};
  p.kind = AIR_LOOP_IDIOM_SEARCH;
  p.header = header; p.preheader = pre; p.body = body; p.latch = latch;
  p.exit = success; p.success = success; p.fail = found;
  p.index_slot = iv; p.dst_slot = load_slot; p.src_slot = needle_slot;
  p.dst_base = load_base; p.count = 0; p.width = 1; p.count_slot = count_slot;
  p.members = members;
  *out = p;
  return 1;
}

/* strlen loop: the header loads src[i] and branches while it is nonzero; the
   body advances i. Lowered to one AIR_STRLEN, which keeps the final index
   equal to the original exit value. */
static inline int air_lid_match_strlen_cfg(const AirFunction *f, unsigned header,
                                           const AirLidCfgProof *proof,
                                           AirLoopIdiom *out) {
  if (!f || !out || !proof || header == 0 || header >= f->nb || f->nb < 3) return 0;
  AirLidBottomShape shape;
  if (!air_lid_bottom_shape(f, header, proof, &shape)) return 0;
  const AirLidMembers members = shape.members;
  unsigned pre = shape.pre, body = shape.body, exit = shape.exit, test = shape.test;
  const AirBlock *tb = &f->block[test];
  if (f->block[body].exit != AIR_JMP || f->block[body].target != test) return 0;

  /* The body's single slot write names the counter read by the test. */
  unsigned iv = UINT_MAX;
  for (unsigned i = f->block[body].start; i < f->block[body].end; i++)
    if (f->v[i].op == AIR_VSET) {
      if (iv != UINT_MAX) return 0;
      iv = f->v[i].imm;
    }
  if (iv == UINT_MAX || iv >= f->nvars) return 0;

  AirLoopIdiomUsed used = {{0}};
  unsigned cond = tb->result;
  if (cond >= f->nv) return 0;
  air_lid_use(&used, cond);
  const AirValue *cv = &f->v[cond];
  if (cv->op == AIR_ICMP && cv->aux == AIR_CC_NE && cv->a < f->nv &&
      f->v[cv->a].op == AIR_ICMP) {
    uint64_t z;
    if (!air_lid_const_mark(f, cv->b, &z, &used, 0) || z) return 0;
    cond = cv->a;
    air_lid_use(&used, cond);
    cv = &f->v[cond];
  }
  unsigned load = UINT_MAX;
  if (cv->op == AIR_ICMP && cv->aux == AIR_CC_NE) {
    unsigned ra, rb;
    if (!air_lid_root(f, cv->a, &used, &ra) ||
        !air_lid_root(f, cv->b, &used, &rb))
      return 0;
    if (f->v[ra].op == AIR_LOAD) load = ra;
    else if (f->v[rb].op == AIR_LOAD) load = rb;
    else return 0;
    uint64_t zero;
    if (!air_lid_mark_const(f, load == ra ? rb : ra, &used, &zero) || zero)
      return 0;
  } else {
    unsigned ra;
    if (!air_lid_root(f, cond, &used, &ra) || f->v[ra].op != AIR_LOAD)
      return 0;
    load = ra;
  }
  const AirValue *lv = &f->v[load];
  if (air_mem_is_volatile(lv) || air_mem_has_unknown_mode(lv) ||
      air_is_float_type(lv->type) || (lv->aux & 15) != 1 || lv->aux != 1)
    return 0;
  unsigned base_slot, base_value, stride, offset;
  if (!air_lid_addr(f, lv->a, iv, &used, &base_slot, &base_value, &stride, &offset) ||
      stride != 1 || offset || base_slot == UINT_MAX || base_slot == iv ||
      base_slot >= f->nvars)
    return 0;
  if (!air_lid_block_marked(f, tb, &used)) return 0;

  unsigned init;
  if (!air_lid_counter_init(f, pre, iv, &init)) return 0;
  unsigned bump;
  if (!air_lid_latch_increment(f, body, iv, &bump) ||
      !air_lid_counter_unique(f, &members, iv, bump))
    return 0;

  /* The exit returns the counter: after the rewrite it is the string length,
     which is exactly the value the original loop leaves when it sees NUL. */
  const AirBlock *xb = &f->block[exit];
  AirLoopIdiomUsed xused = {{0}};
  if (xb->exit != AIR_RET) return 0;
  unsigned root;
  if (!air_lid_root(f, xb->result, &xused, &root) ||
      f->v[root].op != AIR_VGET || f->v[root].imm != iv)
    return 0;

  AirLoopIdiom p = {0};
  p.kind = AIR_LOOP_IDIOM_STRLEN;
  p.header = header; p.preheader = pre; p.body = body; p.latch = test;
  p.exit = exit; p.index_slot = iv; p.dst_slot = base_slot;
  p.dst_base = base_value; p.width = 1;
  p.members = members;
  *out = p;
  return 1;
}

/* cmemsearch shape: an induction-copy slot carries the index, the header exits
   on the taken arm when `i >= n`, the body records the address, and a found
   block publishes it into a result slot the done block returns. */
static inline int air_lid_match_search_copy_cfg(const AirFunction *f, unsigned header,
                                                const AirLidCfgProof *proof,
                                                AirLoopIdiom *out) {
  if (!f || !out || !proof || header == 0 || header >= f->nb || f->nb < 4) return 0;
  int32_t lid = air_lid_loop_for_header(proof, header);
  if (lid < 0) return 0;
  const AirLoop *lp = &proof->li.loops[lid];
  if (lp->irreducible || lp->block_cnt != 3u ||
      lp->preheader == AIR_FLOW_NONE || !lp->preheader_dedicated)
    return 0;
  AirLidMembers members;
  if (!air_lid_members_from_loop(&proof->li, (uint32_t)lid, &members)) return 0;
  unsigned pre = lp->preheader;
  const AirBlock *h = &f->block[header];
  if (h->exit != AIR_JNZ || h->target >= f->nb) return 0;
  unsigned done = h->target, body = air_jnz_false(h, header);
  if (body >= f->nb || air_lid_has_member(&members, done) || !air_lid_has_member(&members, body) ||
      !air_lid_pred_is1(&proof->flow, body, header))
    return 0;
  unsigned latch = UINT_MAX;
  for (unsigned i = 0; i < members.count; i++) {
    unsigned m = members.ids[i];
    if (m != header && m != body) { latch = m; break; }
  }
  if (latch == UINT_MAX) return 0;
  if (f->block[latch].exit != AIR_JMP || f->block[latch].target != header ||
      !air_lid_pred_is2(&proof->flow, header, pre, latch) ||
      !air_lid_pred_is1(&proof->flow, latch, body))
    return 0;
  if (f->block[pre].exit != AIR_JMP && f->block[pre].exit != AIR_NEXT) return 0;
  if (f->block[pre].exit == AIR_JMP && f->block[pre].target != header) return 0;
  const AirBlock *bb = &f->block[body];
  if (bb->exit != AIR_JNZ || bb->target >= f->nb) return 0;
  unsigned found = bb->target;
  if (air_lid_has_member(&members, found) || found == done ||
      !air_lid_pred_is1(&proof->flow, found, body))
    return 0;

  /* Header: copy the index, then leave when !(i < n). */
  AirLoopIdiomUsed used = {{0}};
  unsigned cond = h->result, iv = UINT_MAX, count_slot = UINT_MAX, copy_slot = UINT_MAX;
  if (cond >= f->nv) return 0;
  air_lid_use(&used, cond);
  const AirValue *cv = &f->v[cond];
  if (cv->op == AIR_ZERO) {
    unsigned cmp = cv->a;
    air_lid_use(&used, cmp);
    if (cmp >= f->nv) return 0;
    cv = &f->v[cmp];
    if (cv->op != AIR_ICMP || cv->aux != AIR_CC_ULT) return 0;
  } else if (cv->op != AIR_ICMP || cv->aux != AIR_CC_UGE) {
    return 0;
  }
  unsigned ra, rb;
  if (!air_lid_root(f, cv->a, &used, &ra) ||
      !air_lid_root(f, cv->b, &used, &rb))
    return 0;
  if (f->v[ra].op != AIR_VGET || f->v[rb].op != AIR_VGET) return 0;
  iv = f->v[ra].imm;
  count_slot = f->v[rb].imm;
  if (iv >= f->nvars || count_slot >= f->nvars || iv == count_slot) return 0;
  for (unsigned i = f->block[header].start; i < f->block[header].end; i++) {
    const AirValue *v = &f->v[i];
    if (v->op != AIR_VSET) continue;
    unsigned src;
    if (v->imm == iv || copy_slot != UINT_MAX ||
        !air_lid_vget(f, v->a, &src) || src != iv)
      return 0;
    copy_slot = v->imm;
    air_lid_use(&used, i);
    air_lid_use(&used, v->a);
  }
  if (copy_slot == UINT_MAX) return 0;
  if (!air_lid_block_marked(f, h, &used)) return 0;

  unsigned init;
  if (!air_lid_counter_init(f, pre, iv, &init)) return 0;

  /* Latch: i = copy + 1. */
  AirLoopIdiomUsed lused = {{0}};
  unsigned lbump = UINT_MAX;
  for (unsigned i = f->block[latch].start; i < f->block[latch].end; i++)
    if (f->v[i].op == AIR_VSET) {
      if (lbump != UINT_MAX || f->v[i].imm != iv) return 0;
      lbump = i;
    }
  if (lbump == UINT_MAX) return 0;
  air_lid_use(&lused, lbump);
  unsigned add;
  if (!air_lid_mark_to_add(f, f->v[lbump].a, &lused, &add)) return 0;
  unsigned islot, iside, cside;
  uint64_t step;
  if (!air_lid_vget(f, f->v[add].a, &islot) || islot != copy_slot) return 0;
  iside = f->v[add].a;
  cside = f->v[add].b;
  if (!air_lid_mark(f, iside, &lused) ||
      !air_lid_const(f, cside, &step) || step != 1 ||
      !air_lid_mark(f, cside, &lused) ||
      !air_lid_block_marked(f, &f->block[latch], &lused))
    return 0;

  /* Body: address = src + copy, saved to an address slot, byte compared to
     the needle slot. */
  AirLoopIdiomUsed bused = {{0}};
  unsigned load = UINT_MAX, addr_set = UINT_MAX;
  unsigned base_slot = UINT_MAX, base_value = UINT_MAX, needle_slot = UINT_MAX;
  for (unsigned i = bb->start; i < bb->end; i++) {
    const AirValue *v = &f->v[i];
    if (v->op == AIR_LOAD) {
      if (load != UINT_MAX || air_mem_is_volatile(v) ||
          air_mem_has_unknown_mode(v) || air_is_float_type(v->type) ||
          (v->aux & 15) != 1 || v->aux != 1)
        return 0;
      unsigned slot, base, stride, offset;
      if (!air_lid_addr(f, v->a, copy_slot, &bused, &slot, &base, &stride, &offset) ||
          stride != 1 || offset || slot == UINT_MAX || slot >= f->nvars)
        return 0;
      air_lid_use(&bused, i);
      load = i; base_slot = slot; base_value = base;
    } else if (v->op == AIR_VSET) {
      if (addr_set != UINT_MAX) return 0;
      addr_set = i;
      air_lid_use(&bused, i);
    }
  }
  if (load == UINT_MAX || addr_set == UINT_MAX) return 0;
  if (f->v[addr_set].a != f->v[load].a) return 0;
  if (!air_lid_mark(f, f->v[addr_set].a, &bused)) return 0;

  /* Final compare: loaded byte == needle slot. */
  unsigned bcond = bb->result;
  if (bcond >= f->nv) return 0;
  air_lid_use(&bused, bcond);
  cv = &f->v[bcond];
  if (cv->op != AIR_ICMP || cv->aux != AIR_CC_EQ) return 0;
  unsigned rl, rn;
  if (!air_lid_root(f, cv->a, &bused, &rl) ||
      !air_lid_root(f, cv->b, &bused, &rn))
    return 0;
  if (rl == load) needle_slot = f->v[rn].op == AIR_VGET ? f->v[rn].imm : UINT_MAX;
  else if (rn == load) needle_slot = f->v[rl].op == AIR_VGET ? f->v[rl].imm : UINT_MAX;
  else return 0;
  if (needle_slot == UINT_MAX || needle_slot >= f->nvars ||
      needle_slot == iv || needle_slot == copy_slot)
    return 0;
  if (!air_lid_block_marked(f, bb, &bused)) return 0;

  /* Found: result = address, then jump to done. Done: return result. */
  const AirBlock *fb = &f->block[found];
  if (fb->exit != AIR_JMP || fb->target != done) return 0;
  AirLoopIdiomUsed fused = {{0}};
  unsigned result_slot = UINT_MAX;
  for (unsigned i = fb->start; i < fb->end; i++) {
    const AirValue *v = &f->v[i];
    if (v->op == AIR_VSET) {
      if (result_slot != UINT_MAX) return 0;
      result_slot = v->imm;
      air_lid_use(&fused, i);
      air_lid_use(&fused, v->a);
    }
  }
  if (result_slot == UINT_MAX || result_slot == iv || result_slot == copy_slot ||
      !air_lid_block_marked(f, fb, &fused))
    return 0;
  const AirBlock *db = &f->block[done];
  AirLoopIdiomUsed dused = {{0}};
  unsigned root;
  if (db->exit != AIR_RET ||
      !air_lid_root(f, db->result, &dused, &root) ||
      f->v[root].op != AIR_VGET || f->v[root].imm != result_slot)
    return 0;
  if (air_lid_slot_live_in(f, &proof->flow, done, iv) ||
      air_lid_slot_live_in(f, &proof->flow, done, copy_slot))
    return 0;

  /* Invariant slots. */
  for (unsigned mi = 0; mi < members.count; mi++) {
    unsigned j = members.ids[mi];
    const AirBlock *b = &f->block[j];
    for (unsigned i = b->start; i < b->end; i++) {
      const AirValue *v = &f->v[i];
      if (v->op != AIR_VSET) continue;
      if (v->imm == base_slot || v->imm == needle_slot || v->imm == count_slot ||
          (v->imm == copy_slot && j != header))
        return 0;
    }
  }

  AirLoopIdiom p = {0};
  p.kind = AIR_LOOP_IDIOM_SEARCH_RESULT;
  p.header = header; p.preheader = pre; p.body = body; p.latch = latch;
  p.exit = done; p.success = done; p.fail = found;
  p.index_slot = iv; p.count_slot = count_slot;
  p.dst_slot = base_slot; p.src_slot = needle_slot;
  p.dst_base = base_value; p.width = 1; p.result_slot = result_slot;
  p.members = members;
  *out = p;
  return 1;
}

/* Difference reduction: `diff |= a[i] ^ b[i]` over a counted range, then the
   exit returns `diff == 0` (or `diff != 0`). One AIR_MEMCMP_SMALL replaces the
   loop and the accumulator holds its 0/1 result, so the same zero test keeps
   its truth value. */
static inline int air_lid_match_diff_cfg(const AirFunction *f, unsigned header,
                                         const AirLidCfgProof *proof,
                                         AirLoopIdiom *out) {
  if (!f || !out || !proof || header == 0 || header >= f->nb || f->nb < 4) return 0;
  AirLidCountedShape shape;
  if (!air_lid_counted_shape(f, header, proof, &shape)) return 0;
  const AirLidMembers members = shape.members;
  unsigned pre = shape.pre, body = shape.body, exit = shape.exit, latch = shape.latch;
  const AirBlock *h = &f->block[header];

  AirLoopIdiomUsed used = {{0}};
  unsigned iv;
  uint64_t count;
  if (!air_lid_test(f, h->result, pre, &iv, &count, &used) || iv >= f->nvars)
    return 0;
  if (!air_lid_block_marked(f, h, &used)) return 0;
  unsigned init;
  if (!air_lid_counter_init(f, pre, iv, &init)) return 0;
  if (air_lid_slot_live_in(f, &proof->flow, exit, iv)) return 0;
  unsigned bump;
  if (!air_lid_latch_increment(f, latch, iv, &bump) ||
      !air_lid_counter_unique(f, &members, iv, bump))
    return 0;

  /* Body: two loads at the same index, XOR, OR into one accumulator. */
  AirLoopIdiomUsed bused = {{0}};
  unsigned loads[2], lslot[2], lbase[2], lwidth[2], nl = 0;
  unsigned acc = UINT_MAX, acc_set = UINT_MAX;
  for (unsigned i = f->block[body].start; i < f->block[body].end; i++) {
    const AirValue *v = &f->v[i];
    if (v->op == AIR_LOAD) {
      if (nl == 2 || air_mem_is_volatile(v) || air_mem_has_unknown_mode(v) ||
          air_is_float_type(v->type) || (v->aux & 15) == 0 || v->aux != (v->aux & 15))
        return 0;
      unsigned slot, base, stride, offset;
      if (!air_lid_addr(f, v->a, iv, &bused, &slot, &base, &stride, &offset) ||
          stride != (unsigned)v->aux || offset || slot == iv ||
          (slot != UINT_MAX && slot >= f->nvars))
        return 0;
      air_lid_use(&bused, i);
      loads[nl] = i; lslot[nl] = slot; lbase[nl] = base;
      lwidth[nl] = (unsigned)v->aux; nl++;
    } else if (v->op == AIR_VSET) {
      if (acc_set != UINT_MAX) return 0;
      acc_set = i; acc = v->imm;
      air_lid_use(&bused, i);
    }
  }
  if (nl != 2 || lwidth[0] != lwidth[1] || acc_set == UINT_MAX ||
      acc == iv || acc >= f->nvars)
    return 0;
  unsigned width = lwidth[0];
  uint64_t bytes = count * width;
  if (!bytes || bytes > 128) return 0;

  /* The accumulator update: or(acc, xor(load0, load1)). */
  unsigned orv, xorv;
  if (!air_lid_root(f, f->v[acc_set].a, &bused, &orv) ||
      f->v[orv].op != AIR_OR)
    return 0;
  unsigned ox = f->v[orv].a, oy = f->v[orv].b;
  unsigned acc_read = UINT_MAX;
  if (f->v[oy].op == AIR_VGET && f->v[oy].imm == acc) acc_read = oy, xorv = ox;
  else if (f->v[ox].op == AIR_VGET && f->v[ox].imm == acc) acc_read = ox, xorv = oy;
  else return 0;
  air_lid_use(&bused, acc_read);
  unsigned xr;
  if (!air_lid_root(f, xorv, &bused, &xr) || f->v[xr].op != AIR_XOR) return 0;
  unsigned la, lb;
  if (!air_lid_root(f, f->v[xr].a, &bused, &la) ||
      !air_lid_root(f, f->v[xr].b, &bused, &lb))
    return 0;
  if (!((la == loads[0] && lb == loads[1]) || (la == loads[1] && lb == loads[0])))
    return 0;
  if (!air_lid_block_marked(f, &f->block[body], &bused)) return 0;

  /* Accumulator initialized to zero in the preheader, and the only later use
     is the exit's zero test. */
  unsigned acc_init = UINT_MAX;
  const AirBlock *pb = &f->block[pre];
  for (unsigned i = pb->start; i < pb->end; i++)
    if (f->v[i].op == AIR_VSET && f->v[i].imm == acc) {
      if (acc_init != UINT_MAX) return 0;
      acc_init = i;
    }
  uint64_t zero;
  if (acc_init == UINT_MAX || !air_lid_const(f, f->v[acc_init].a, &zero) || zero)
    return 0;
  const AirBlock *xb = &f->block[exit];
  if (!air_lid_pred_is1(&proof->flow, exit, header) || xb->exit != AIR_RET) return 0;
  AirLoopIdiomUsed xused = {{0}};
  unsigned root;
  if (!air_lid_root(f, xb->result, &xused, &root) || root >= f->nv ||
      f->v[root].op != AIR_ICMP ||
      (f->v[root].aux != AIR_CC_EQ && f->v[root].aux != AIR_CC_NE))
    return 0;
  unsigned xa, xb2, tested_slot = UINT_MAX, other = UINT_MAX;
  if (!air_lid_root(f, f->v[root].a, &xused, &xa) ||
      !air_lid_root(f, f->v[root].b, &xused, &xb2))
    return 0;
  if (f->v[xa].op == AIR_VGET) tested_slot = f->v[xa].imm, other = xb2;
  else if (f->v[xb2].op == AIR_VGET) tested_slot = f->v[xb2].imm, other = xa;
  if (tested_slot != acc || !air_lid_mark_const(f, other, &xused, &zero) || zero)
    return 0;
  if (!air_lid_block_marked(f, xb, &xused)) return 0;
  /* No other outside read of the accumulator (call args and exits included). */
  for (unsigned k = 0; k < f->nb; k++) {
    if (air_lid_has_member(&members, k)) continue;
    const AirBlock *b = &f->block[k];
    for (unsigned i = b->start; i < b->end; i++) {
      const AirValue *v = &f->v[i];
      int n = air_arity(v->op);
      unsigned ops[3] = {v->a, v->b, v->c};
      if (v->op == AIR_VSET && v->imm == acc && i != acc_init) return 0;
      for (int j = 0; j < n && j < 3; j++)
        if (ops[j] < f->nv && f->v[ops[j]].op == AIR_VGET &&
            f->v[ops[j]].imm == acc && i != root)
          return 0;
      if (v->op == AIR_CALL) {
        const AirCall *c = &f->calls[v->aux];
        for (unsigned j = 0; j < c->nargs; j++)
          if (f->call_args[c->arg_start + j].val < f->nv &&
              f->v[f->call_args[c->arg_start + j].val].op == AIR_VGET &&
              f->v[f->call_args[c->arg_start + j].val].imm == acc)
            return 0;
      }
    }
    if (air_exit_has_value(b->exit) && f->v[b->result].op == AIR_VGET &&
        f->v[b->result].imm == acc && k != exit)
      return 0;
  }

  AirLoopIdiom p = {0};
  p.kind = AIR_LOOP_IDIOM_DIFF;
  p.header = header; p.preheader = pre; p.body = body; p.latch = latch;
  p.exit = exit; p.index_slot = iv; p.count = (unsigned)count;
  p.width = width; p.bytes = (unsigned)bytes;
  p.dst_slot = lslot[0]; p.src_slot = lslot[1];
  p.dst_base = lbase[0]; p.src_base = lbase[1];
  p.result_slot = acc;
  p.members = members;
  *out = p;
  return 1;
}

static inline int air_loop_idiom_match_cfg(const AirFunction *f, unsigned header,
                                           const AirLidCfgProof *proof,
                                           AirLoopIdiom *out) {
  if (!f || !out || header == 0 || header >= f->nb) return 0;
  AirLidCfgProof local = {0};
  int owned = 0;
  if (!proof) {
    if (!air_lid_prepare_cfg(f, &local)) return 0;
    proof = &local;
    owned = 1;
  }
  int matched = 0;
  int32_t lid = air_lid_loop_for_header(proof, header);
  if (lid >= 0) {
    unsigned nmem = proof->li.loops[lid].block_cnt;
    if (nmem == 3 && air_lid_match_memory_cfg(f, header, proof, out)) matched = 1;
    else if (air_lid_match_compare_cfg(f, header, proof, out)) matched = 1;
    else if (nmem == 2 && air_lid_match_do_while_cfg(f, header, proof, out)) matched = 1;
    else if (nmem == 2 && air_lid_match_pointer_cfg(f, header, proof, out)) matched = 1;
    else if (nmem == 3 && air_lid_match_reverse_cfg(f, header, proof, out)) matched = 1;
    else if (air_lid_match_search_cfg(f, header, proof, out)) matched = 1;
    else if (nmem == 3 && air_lid_match_search_copy_cfg(f, header, proof, out)) matched = 1;
    else if (nmem == 2 && air_lid_match_strlen_cfg(f, header, proof, out)) matched = 1;
    else if (nmem == 3 && air_lid_match_diff_cfg(f, header, proof, out)) matched = 1;
  }
  if (owned) air_lid_free_cfg(&local);
  return matched;
}

static inline int air_loop_idiom_match(const AirFunction *f, unsigned header,
                                       AirLoopIdiom *out) {
  return air_loop_idiom_match_cfg(f, header, NULL, out);
}
static inline int air_lid_dead(const AirLoopIdiom *p, unsigned k) {
  if (p->kind == AIR_LOOP_IDIOM_COMPARE && k == p->fail) return 1;
  if (p->kind == AIR_LOOP_IDIOM_SEARCH && k == p->success) return 1;
  if (p->kind == AIR_LOOP_IDIOM_SEARCH_RESULT && k == p->fail) return 1;
  return k != p->body && air_lid_has_member(&p->members, k);
}

/* Can control fall through from `from` to `to` after dead blocks become NEXT? */
static inline int air_lid_fallthrough(const AirLoopIdiom *p, unsigned from, unsigned to,
                                      unsigned nb) {
  if (from == to) return 1;
  if (to <= from) return 0;
  unsigned k = from;
  while (k < to && k < nb && air_lid_dead(p, k)) k++;
  return k == to;
}

/* All committing idioms retire the same proved-dead members. Preserve
 * the original block IDs of surviving code and truncate only trailing dead
 * ranges; callers still prove each individual intrinsic before editing. */
static inline void air_lid_retire_dead_blocks(AirFunction *f,
                                               const AirLoopIdiom *p) {
  for (unsigned k = 0; k < f->nb; k++) {
    if (!air_lid_dead(p, k)) continue;
    AirBlock *b = &f->block[k];
    for (unsigned i = b->start; i < b->end; i++)
      air_make_nop(&f->v[i]);
  }
  while (f->nb > 1 && air_lid_dead(p, f->nb - 1)) {
    f->nb--;
    f->nv = f->block[f->nb].start;
  }
  for (unsigned k = 0; k + 1 < f->nb; k++) {
    if (!air_lid_dead(p, k)) continue;
    f->block[k].exit = AIR_NEXT;
    f->block[k].target = 0;
    f->block[k].result = 0;
    air_block_clear_jnz_false(&f->block[k]);
  }
}

/* The body becomes one memcmp, the mismatch exit dies, and the success exit
   returns `memcmp(...) == 0`. The counter slot carries that one value because
   it is proven dead on both exits. */
static inline int air_lid_commit_compare(AirFunction *f, const AirLoopIdiom *p) {
  AirBlock *body = &f->block[p->body];
  if (body->end - body->start < 7) return 0;
  if (p->dst_slot == UINT_MAX || p->src_slot == UINT_MAX ||
      air_int_width(f->vars[p->dst_slot].type) != 64 ||
      air_int_width(f->vars[p->src_slot].type) != 64 ||
      air_int_width(f->vars[p->index_slot].type) < 32)
    return 0;
  if (f->block[p->success].end <= f->block[p->success].start) return 0;

  air_lid_retire_dead_blocks(f, p);

  unsigned at = body->start;
  f->v[at] = (AirValue){.op = AIR_VGET, .type = f->vars[p->dst_slot].type,
                        .imm = p->dst_slot};
  f->v[at + 1] = (AirValue){.op = AIR_VGET, .type = f->vars[p->src_slot].type,
                            .imm = p->src_slot};
  f->v[at + 2] = (AirValue){.op = AIR_IMM, .type = AIR_U64, .imm = p->bytes};
  f->v[at + 3] = (AirValue){.op = AIR_MEMCMP_SMALL, .type = AIR_U64,
                            .a = at, .b = at + 1, .imm = p->bytes};
  f->v[at + 4] = (AirValue){.op = AIR_IMM, .type = AIR_U64, .imm = 0};
  f->v[at + 5] = (AirValue){.op = AIR_ICMP, .type = f->vars[p->index_slot].type, .a = at + 3,
                            .b = at + 4, .aux = AIR_CC_EQ};
  f->v[at + 6] = (AirValue){.op = AIR_VSET, .type = f->vars[p->index_slot].type,
                            .a = at + 5, .imm = p->index_slot};
  for (unsigned i = at + 7; i < body->end; i++)
    air_make_nop(&f->v[i]);

  AirBlock *pre = &f->block[p->preheader];
  pre->exit = p->preheader + 1 == p->body ? AIR_NEXT : AIR_JMP;
  pre->target = pre->exit == AIR_NEXT ? 0 : p->body;
  pre->result = 0;
  air_block_clear_jnz_false(pre);

  unsigned chain = p->body + 1;
  while (chain < f->nb && chain < p->success && air_lid_dead(p, chain)) chain++;
  body = &f->block[p->body];
  body->exit = chain == p->success ? AIR_NEXT : AIR_JMP;
  body->target = body->exit == AIR_NEXT ? 0 : p->success;
  body->result = 0;
  air_block_clear_jnz_false(body);

  AirBlock *sb = &f->block[p->success];
  f->v[sb->start] = (AirValue){.op = AIR_VGET,
                               .type = f->vars[p->index_slot].type,
                               .imm = p->index_slot};
  for (unsigned i = sb->start + 1; i < sb->end; i++)
    air_make_nop(&f->v[i]);
  sb->exit = AIR_RET;
  sb->target = 0;
  sb->result = sb->start;
  return 1;
}

/* cmemsearch commit: the body computes one memchr into the result slot that
   the done block already returns. */
static inline int air_lid_commit_search_result(AirFunction *f, const AirLoopIdiom *p) {
  AirBlock *body = &f->block[p->body];
  if (p->dst_slot == UINT_MAX || p->src_slot == UINT_MAX ||
      p->count_slot == UINT_MAX || p->result_slot == UINT_MAX ||
      air_int_width(f->vars[p->dst_slot].type) != 64 ||
      air_int_width(f->vars[p->src_slot].type) < 32 ||
      air_int_width(f->vars[p->count_slot].type) < 32 ||
      air_int_width(f->vars[p->result_slot].type) != 64)
    return 0;
  int widen_cnt = air_int_width(f->vars[p->count_slot].type) == 32;
  unsigned need = widen_cnt ? 6u : 5u;
  if (body->end - body->start < need) return 0;
  air_lid_retire_dead_blocks(f, p);

  unsigned at = body->start;
  f->v[at] = (AirValue){.op = AIR_VGET, .type = f->vars[p->dst_slot].type,
                        .imm = p->dst_slot};
  f->v[at + 1] = (AirValue){.op = AIR_VGET, .type = f->vars[p->src_slot].type,
                            .imm = p->src_slot};
  f->v[at + 2] = (AirValue){.op = AIR_VGET, .type = f->vars[p->count_slot].type,
                            .imm = p->count_slot};
  unsigned cnt_id = at + 2, cur = at + 3;
  if (widen_cnt) {
    f->v[cur] = (AirValue){.op = AIR_COPY, .type = AIR_U64, .a = cnt_id};
    cnt_id = cur++;
  }
  f->v[cur] = (AirValue){.op = AIR_MEMCHR, .type = AIR_U64,
                         .a = at, .b = at + 1, .c = cnt_id};
  f->v[cur + 1] = (AirValue){.op = AIR_VSET, .type = f->vars[p->result_slot].type,
                             .a = cur, .imm = p->result_slot};
  for (unsigned i = cur + 2; i < body->end; i++)
    air_make_nop(&f->v[i]);

  AirBlock *pre = &f->block[p->preheader];
  pre->exit = p->preheader + 1 == p->body ? AIR_NEXT : AIR_JMP;
  pre->target = pre->exit == AIR_NEXT ? 0 : p->body;
  pre->result = 0;
  air_block_clear_jnz_false(pre);

  body = &f->block[p->body];
  body->exit = air_lid_fallthrough(p, p->body + 1, p->exit, f->nb) ? AIR_NEXT : AIR_JMP;
  body->target = body->exit == AIR_NEXT ? 0 : p->exit;
  body->result = 0;
  air_block_clear_jnz_false(body);
  return 1;
}

/* strlen commit: the body becomes one AIR_STRLEN into the counter slot. */
static inline int air_lid_commit_strlen(AirFunction *f, const AirLoopIdiom *p) {
  AirBlock *body = &f->block[p->body];
  if (p->dst_slot == UINT_MAX ||
      air_int_width(f->vars[p->dst_slot].type) != 64 ||
      air_int_width(f->vars[p->index_slot].type) < 32)
    return 0;
  int narrow_idx = air_int_width(f->vars[p->index_slot].type) == 32;
  if (body->end - body->start < (narrow_idx ? 4u : 3u)) return 0;
  air_lid_retire_dead_blocks(f, p);

  unsigned at = body->start;
  f->v[at] = (AirValue){.op = AIR_VGET, .type = f->vars[p->dst_slot].type,
                        .imm = p->dst_slot};
  f->v[at + 1] = (AirValue){.op = AIR_STRLEN, .type = AIR_U64, .a = at};
  unsigned len_id = at + 1, cur = at + 2;
  if (narrow_idx) {
    f->v[cur] = (AirValue){.op = AIR_COPY, .type = f->vars[p->index_slot].type,
                           .a = len_id};
    len_id = cur++;
  }
  f->v[cur] = (AirValue){.op = AIR_VSET, .type = f->vars[p->index_slot].type,
                         .a = len_id, .imm = p->index_slot};
  for (unsigned i = cur + 1; i < body->end; i++)
    air_make_nop(&f->v[i]);

  AirBlock *pre = &f->block[p->preheader];
  pre->exit = p->preheader + 1 == p->body ? AIR_NEXT : AIR_JMP;
  pre->target = pre->exit == AIR_NEXT ? 0 : p->body;
  pre->result = 0;
  air_block_clear_jnz_false(pre);

  body = &f->block[p->body];
  body->exit = air_lid_fallthrough(p, p->body + 1, p->exit, f->nb) ? AIR_NEXT : AIR_JMP;
  body->target = body->exit == AIR_NEXT ? 0 : p->exit;
  body->result = 0;
  air_block_clear_jnz_false(body);
  return 1;
}

/* Search commit: the body computes one memchr into the counter slot, the
   found exit returns it, and the not-found exit is retired. */
static inline int air_lid_commit_search(AirFunction *f, const AirLoopIdiom *p) {
  AirBlock *body = &f->block[p->body];
  if (p->dst_slot == UINT_MAX || p->src_slot == UINT_MAX ||
      p->count_slot == UINT_MAX ||
      air_int_width(f->vars[p->dst_slot].type) != 64 ||
      air_int_width(f->vars[p->src_slot].type) < 32 ||
      air_int_width(f->vars[p->count_slot].type) < 32 ||
      air_int_width(f->vars[p->index_slot].type) < 32)
    return 0;
  int widen_cnt = air_int_width(f->vars[p->count_slot].type) == 32;
  if (body->end - body->start < (widen_cnt ? 6u : 5u)) return 0;
  if (f->block[p->fail].end <= f->block[p->fail].start) return 0;
  /* Reuse the 64-bit pointer slot when the loop counter is 32-bit: fail
   * immediately returns the memchr pointer, so dst_slot is dead on exit. */
  unsigned out_slot = air_int_width(f->vars[p->index_slot].type) == 64
      ? p->index_slot : p->dst_slot;

  air_lid_retire_dead_blocks(f, p);

  unsigned at = body->start;
  f->v[at] = (AirValue){.op = AIR_VGET, .type = f->vars[p->dst_slot].type,
                        .imm = p->dst_slot};
  f->v[at + 1] = (AirValue){.op = AIR_VGET, .type = f->vars[p->src_slot].type,
                            .imm = p->src_slot};
  f->v[at + 2] = (AirValue){.op = AIR_VGET, .type = f->vars[p->count_slot].type,
                            .imm = p->count_slot};
  unsigned cnt_id = at + 2, cur = at + 3;
  if (widen_cnt) {
    f->v[cur] = (AirValue){.op = AIR_COPY, .type = AIR_U64, .a = cnt_id};
    cnt_id = cur++;
  }
  f->v[cur] = (AirValue){.op = AIR_MEMCHR, .type = AIR_U64,
                         .a = at, .b = at + 1, .c = cnt_id};
  f->v[cur + 1] = (AirValue){.op = AIR_VSET, .type = f->vars[out_slot].type,
                             .a = cur, .imm = out_slot};
  for (unsigned i = cur + 2; i < body->end; i++)
    air_make_nop(&f->v[i]);

  AirBlock *pre = &f->block[p->preheader];
  pre->exit = p->preheader + 1 == p->body ? AIR_NEXT : AIR_JMP;
  pre->target = pre->exit == AIR_NEXT ? 0 : p->body;
  pre->result = 0;
  air_block_clear_jnz_false(pre);

  body = &f->block[p->body];
  body->exit = air_lid_fallthrough(p, p->body + 1, p->fail, f->nb) ? AIR_NEXT : AIR_JMP;
  body->target = body->exit == AIR_NEXT ? 0 : p->fail;
  body->result = 0;
  air_block_clear_jnz_false(body);

  AirBlock *fb = &f->block[p->fail];
  f->v[fb->start] = (AirValue){.op = AIR_VGET,
                               .type = f->vars[out_slot].type,
                               .imm = out_slot};
  for (unsigned i = fb->start + 1; i < fb->end; i++)
    air_make_nop(&f->v[i]);
  fb->exit = AIR_RET;
  fb->target = 0;
  fb->result = fb->start;
  return 1;
}

/* Difference-reduction commit: the body becomes one memcmp into the
   accumulator slot, whose later use is only the zero test. */
static inline int air_lid_commit_diff(AirFunction *f, const AirLoopIdiom *p) {
  AirBlock *body = &f->block[p->body];
  if (body->end - body->start < 5) return 0;
  if (p->dst_slot == UINT_MAX || p->src_slot == UINT_MAX ||
      air_int_width(f->vars[p->dst_slot].type) != 64 ||
      air_int_width(f->vars[p->src_slot].type) != 64)
    return 0;
  air_lid_retire_dead_blocks(f, p);

  unsigned at = body->start;
  f->v[at] = (AirValue){.op = AIR_VGET, .type = f->vars[p->dst_slot].type,
                        .imm = p->dst_slot};
  f->v[at + 1] = (AirValue){.op = AIR_VGET, .type = f->vars[p->src_slot].type,
                            .imm = p->src_slot};
  f->v[at + 2] = (AirValue){.op = AIR_IMM, .type = AIR_U64, .imm = p->bytes};
  f->v[at + 3] = (AirValue){.op = AIR_MEMCMP_SMALL, .type = AIR_U64,
                            .a = at, .b = at + 1, .imm = p->bytes};
  f->v[at + 4] = (AirValue){.op = AIR_VSET, .type = AIR_U64,
                            .a = at + 3, .imm = p->result_slot};
  for (unsigned i = at + 5; i < body->end; i++)
    air_make_nop(&f->v[i]);

  AirBlock *pre = &f->block[p->preheader];
  pre->exit = p->preheader + 1 == p->body ? AIR_NEXT : AIR_JMP;
  pre->target = pre->exit == AIR_NEXT ? 0 : p->body;
  pre->result = 0;
  air_block_clear_jnz_false(pre);

  body = &f->block[p->body];
  body->exit = air_lid_fallthrough(p, p->body + 1, p->exit, f->nb) ? AIR_NEXT : AIR_JMP;
  body->target = body->exit == AIR_NEXT ? 0 : p->exit;
  body->result = 0;
  air_block_clear_jnz_false(body);
  return 1;
}

/* Re-prove and edit in place. The body becomes one memory intrinsic; the
   other loop members become empty fallthrough blocks and are truncated when
   they are the trailing blocks. Existing block IDs of live code are kept. */
static inline int air_loop_idiom_commit(AirFunction *f, const AirLoopIdiom *want) {
  AirLoopIdiom now;
  if (!f || !want || !air_loop_idiom_match(f, want->header, &now) ||
      !air_lid_equal(&now, want))
    return 0;
  if (now.kind == AIR_LOOP_IDIOM_COMPARE)
    return air_lid_commit_compare(f, &now);
  if (now.kind == AIR_LOOP_IDIOM_SEARCH)
    return air_lid_commit_search(f, &now);
  if (now.kind == AIR_LOOP_IDIOM_SEARCH_RESULT)
    return air_lid_commit_search_result(f, &now);
  if (now.kind == AIR_LOOP_IDIOM_STRLEN)
    return air_lid_commit_strlen(f, &now);
  if (now.kind == AIR_LOOP_IDIOM_DIFF)
    return air_lid_commit_diff(f, &now);
  AirBlock *body = &f->block[now.body];
  unsigned need = now.kind == AIR_LOOP_IDIOM_COPY ? 4u : 3u;
  if (body->end - body->start < need) return 0;
  if (now.dst_slot != UINT_MAX && air_int_width(f->vars[now.dst_slot].type) != 64)
    return 0;
  if (now.kind == AIR_LOOP_IDIOM_COPY && now.src_slot != UINT_MAX &&
      air_int_width(f->vars[now.src_slot].type) != 64)
    return 0;

  unsigned at = body->start;
  f->v[at] = now.dst_slot == UINT_MAX
      ? (AirValue){.op = AIR_FRAME_ADDR, .type = AIR_U64, .imm = f->v[now.dst_base].imm}
      : (AirValue){.op = AIR_VGET, .type = f->vars[now.dst_slot].type,
                   .imm = now.dst_slot};
  unsigned src = 0, lit = at + 1;
  if (now.kind == AIR_LOOP_IDIOM_COPY) {
    f->v[lit++] = now.src_slot == UINT_MAX
        ? (AirValue){.op = AIR_FRAME_ADDR, .type = AIR_U64, .imm = f->v[now.src_base].imm}
        : (AirValue){.op = AIR_VGET, .type = f->vars[now.src_slot].type,
                     .imm = now.src_slot};
    src = at + 1;
  }
  f->v[lit] = (AirValue){.op = AIR_IMM, .type = AIR_U64, .imm = now.bytes};
  unsigned op = lit + 1;
  f->v[op] = (AirValue){.op = now.kind == AIR_LOOP_IDIOM_COPY ? AIR_MEMCPY_SMALL
                                                             : AIR_MEMSET_SMALL,
                        .type = AIR_U64, .a = at, .b = src, .imm = now.bytes,
                        .aux = (int)now.fill};
  for (unsigned i = op + 1; i < body->end; i++)
    air_make_nop(&f->v[i]);

  /* Retire every other member. Values become NOP; trailing members are cut. */
  for (unsigned k = 0; k < f->nb; k++) {
    if (!air_lid_dead(&now, k)) continue;
    AirBlock *b = &f->block[k];
    for (unsigned i = b->start; i < b->end; i++)
      air_make_nop(&f->v[i]);
  }
  while (f->nb > 1 && air_lid_dead(&now, f->nb - 1)) {
    f->nb--;
    f->nv = f->block[f->nb].start;
  }
  for (unsigned k = 0; k + 1 < f->nb; k++) {
    if (!air_lid_dead(&now, k)) continue;
    f->block[k].exit = AIR_NEXT;
    f->block[k].target = 0;
    f->block[k].result = 0;
    air_block_clear_jnz_false(&f->block[k]);
  }

  AirBlock *pre = &f->block[now.preheader];
  pre->exit = now.preheader + 1 == now.body ? AIR_NEXT : AIR_JMP;
  pre->target = pre->exit == AIR_NEXT ? 0 : now.body;
  pre->result = 0;
  air_block_clear_jnz_false(pre);

  unsigned chain = now.body + 1;
  while (chain < now.exit && air_lid_dead(&now, chain)) chain++;
  body = &f->block[now.body];
  body->exit = chain == now.exit ? AIR_NEXT : AIR_JMP;
  body->target = body->exit == AIR_NEXT ? 0 : now.exit;
  body->result = 0;
  air_block_clear_jnz_false(body);
  return 1;
}

#define AIR_REWRITE_CFG_MEMORY_LOOP 1
#if defined(AIR_USE_GENERATED_REWRITE_RULES) && AIR_USE_GENERATED_REWRITE_RULES
#include <air/rules/rewrite_cfg_optin.h>
#else
#include "bootstrap/rewrite_cfg_optin.h"
#endif
#undef AIR_REWRITE_CFG_MEMORY_LOOP

/* Automatic hardware-intrinsic loop recognizers:
 * 1. Kernighan popcount loop: while (x != 0) { x &= x - 1; cnt++; } -> AIR_POPCNT.
 * 2. 256-byte LUT scan loop:  while (!lut[*p]) p++;                -> AIR_BYTE_SCAN_LUT. */
static inline int air_lid_try_popcnt_loop(AirFunction *f, unsigned header,
                                          const AirLidCfgProof *proof) {
  AirLidBottomShape shape;
  if (!air_lid_bottom_shape(f, header, proof, &shape)) return 0;
  unsigned body = shape.body, exit = shape.exit, test = shape.test;
  if (f->block[body].exit != AIR_JMP || f->block[body].target != test) return 0;
  const AirBlock *tb = &f->block[test];
  const AirBlock *bb = &f->block[body];

  /* Header tests x != 0 (either directly JNZ(VGET(x)) or ICMP_NE(VGET(x), 0)). */
  unsigned x_slot = UINT_MAX;
  {
    AirLoopIdiomUsed u = {{0}};
    unsigned cond = tb->result;
    if (cond >= f->nv) return 0;
    air_lid_use(&u, cond);
    const AirValue *cv = &f->v[cond];
    if (cv->op == AIR_ICMP && cv->aux == AIR_CC_NE) {
      unsigned ra, rb;
      if (!air_lid_root(f, cv->a, &u, &ra) || !air_lid_root(f, cv->b, &u, &rb))
        return 0;
      uint64_t z = 1;
      if (f->v[ra].op == AIR_VGET && air_lid_mark_const(f, rb, &u, &z) && z == 0)
        x_slot = (unsigned)f->v[ra].imm;
      else if (f->v[rb].op == AIR_VGET && air_lid_mark_const(f, ra, &u, &z) && z == 0)
        x_slot = (unsigned)f->v[rb].imm;
      else return 0;
    } else if (cv->op == AIR_VGET) {
      x_slot = (unsigned)cv->imm;
    } else return 0;
    if (x_slot >= f->nvars || air_int_width(f->vars[x_slot].type) != 64) return 0;
    if (!air_lid_block_marked(f, tb, &u)) return 0;
  }

  /* Body writes exactly two AirVars: x = x & (x - 1) and cnt = cnt + 1. */
  unsigned x_set = UINT_MAX, c_set = UINT_MAX, c_slot = UINT_MAX;
  for (unsigned i = bb->start; i < bb->end; i++) {
    const AirValue *v = &f->v[i];
    if (v->op == AIR_VSET) {
      if ((unsigned)v->imm == x_slot) {
        if (x_set != UINT_MAX) return 0;
        x_set = i;
      } else {
        if (c_set != UINT_MAX) return 0;
        c_set = i;
        c_slot = (unsigned)v->imm;
      }
    } else if (air_has_side_effect(v->op)) {
      return 0;
    }
  }
  if (x_set == UINT_MAX || c_set == UINT_MAX || c_slot >= f->nvars ||
      air_int_width(f->vars[c_slot].type) != 64) return 0;

  /* Verify x_set computes x & (x - 1). */
  const AirValue *xv = &f->v[f->v[x_set].a];
  if (xv->op != AIR_AND) return 0;
  unsigned xa = xv->a, xb = xv->b;
  if (f->v[xb].op == AIR_VGET && (unsigned)f->v[xb].imm == x_slot) {
    unsigned t = xa; xa = xb; xb = t;
  }
  if (f->v[xa].op != AIR_VGET || (unsigned)f->v[xa].imm != x_slot) return 0;
  const AirValue *dm = &f->v[xb];
  int ok_dec = 0;
  if (dm->op == AIR_SUB && f->v[dm->a].op == AIR_VGET &&
      (unsigned)f->v[dm->a].imm == x_slot && f->v[dm->b].op == AIR_IMM &&
      f->v[dm->b].imm == 1u)
    ok_dec = 1;
  else if (dm->op == AIR_ADD) {
    unsigned da = dm->a, db = dm->b;
    if (f->v[da].op == AIR_IMM) { unsigned t = da; da = db; db = t; }
    if (f->v[da].op == AIR_VGET && (unsigned)f->v[da].imm == x_slot &&
        f->v[db].op == AIR_IMM && f->v[db].imm == UINT64_MAX)
      ok_dec = 1;
  }
  if (!ok_dec) return 0;

  /* Verify c_set computes cnt + 1. */
  const AirValue *cv = &f->v[f->v[c_set].a];
  if (cv->op != AIR_ADD) return 0;
  unsigned ca = cv->a, cb = cv->b;
  if (f->v[ca].op == AIR_IMM) { unsigned t = ca; ca = cb; cb = t; }
  if (f->v[ca].op != AIR_VGET || (unsigned)f->v[ca].imm != c_slot ||
      f->v[cb].op != AIR_IMM || f->v[cb].imm != 1u)
    return 0;

  /* Ensure body has space for 6 ops: VGET(x), POPCNT, VGET(c), ADD, VSET(c), IMM(0), VSET(x). */
  if (bb->end - bb->start < 7u) return 0;
  unsigned at = bb->start;
  AirType xt = f->vars[x_slot].type, ct = f->vars[c_slot].type;
  f->v[at + 0] = (AirValue){.op = AIR_VGET, .type = xt, .imm = x_slot};
  f->v[at + 1] = (AirValue){.op = AIR_POPCNT, .type = AIR_U64, .a = at + 0};
  f->v[at + 2] = (AirValue){.op = AIR_VGET, .type = ct, .imm = c_slot};
  f->v[at + 3] = (AirValue){.op = AIR_ADD, .type = ct, .a = at + 2, .b = at + 1};
  f->v[at + 4] = (AirValue){.op = AIR_VSET, .type = ct, .a = at + 3, .imm = c_slot};
  f->v[at + 5] = (AirValue){.op = AIR_IMM, .type = xt, .imm = 0};
  f->v[at + 6] = (AirValue){.op = AIR_VSET, .type = xt, .a = at + 5, .imm = x_slot};
  for (unsigned i = at + 7u; i < bb->end; i++) air_make_nop(&f->v[i]);
  f->block[body].exit = AIR_JMP;
  f->block[body].target = exit;
  air_block_clear_jnz_false(&f->block[body]);
  return 1;
}

static inline int air_lid_try_byte_scan_lut_loop(AirFunction *f, unsigned header,
                                                 const AirLidCfgProof *proof) {
  AirLidBottomShape shape;
  if (!air_lid_bottom_shape(f, header, proof, &shape)) return 0;
  unsigned body = shape.body, exit = shape.exit, test = shape.test;
  if (f->block[body].exit != AIR_JMP || f->block[body].target != test) return 0;
  const AirBlock *tb = &f->block[test];
  const AirBlock *bb = &f->block[body];

  /* Body only increments pointer slot p = p + 1. */
  unsigned p_slot = UINT_MAX, p_set = UINT_MAX;
  for (unsigned i = bb->start; i < bb->end; i++) {
    const AirValue *v = &f->v[i];
    if (v->op == AIR_VSET) {
      if (p_slot != UINT_MAX) return 0;
      p_slot = (unsigned)v->imm;
      p_set = i;
    } else if (air_has_side_effect(v->op)) {
      return 0;
    }
  }
  if (p_slot == UINT_MAX || p_slot >= f->nvars ||
      air_int_width(f->vars[p_slot].type) != 64) return 0;
  const AirValue *pv = &f->v[f->v[p_set].a];
  if (pv->op != AIR_ADD) return 0;
  unsigned pa = pv->a, pb = pv->b;
  if (f->v[pa].op == AIR_IMM) { unsigned t = pa; pa = pb; pb = t; }
  if (f->v[pa].op != AIR_VGET || (unsigned)f->v[pa].imm != p_slot ||
      f->v[pb].op != AIR_IMM || f->v[pb].imm != 1u)
    return 0;

  /* Test block tests LOAD1(lut + LOAD1(p)) == 0 (via AIR_ZERO or ICMP_EQ(...,0)). */
  AirLoopIdiomUsed u = {{0}};
  unsigned cond = tb->result;
  if (cond >= f->nv) return 0;
  air_lid_use(&u, cond);
  const AirValue *cv = &f->v[cond];
  unsigned l2_id = UINT_MAX;
  if (cv->op == AIR_ZERO) {
    if (!air_lid_root(f, cv->a, &u, &l2_id)) return 0;
  } else if (cv->op == AIR_ICMP && cv->aux == AIR_CC_EQ) {
    unsigned ra, rb;
    if (!air_lid_root(f, cv->a, &u, &ra) || !air_lid_root(f, cv->b, &u, &rb))
      return 0;
    uint64_t z = 1;
    if (f->v[ra].op == AIR_LOAD && air_lid_mark_const(f, rb, &u, &z) && z == 0) l2_id = ra;
    else if (f->v[rb].op == AIR_LOAD && air_lid_mark_const(f, ra, &u, &z) && z == 0) l2_id = rb;
    else return 0;
  } else return 0;
  const AirValue *l2 = &f->v[l2_id];
  if (l2->op != AIR_LOAD || air_mem_is_volatile(l2) || (l2->aux & 15) != 1)
    return 0;
  /* l2->a must be ADD(VGET(lut_slot), LOAD1(VGET(p_slot))). */
  unsigned add_id;
  if (!air_lid_root(f, l2->a, &u, &add_id) || f->v[add_id].op != AIR_ADD) return 0;
  unsigned aa = f->v[add_id].a, ab = f->v[add_id].b;
  unsigned ra, rb;
  if (!air_lid_root(f, aa, &u, &ra) || !air_lid_root(f, ab, &u, &rb)) return 0;
  unsigned lut_slot = UINT_MAX, l1_id = UINT_MAX;
  if (f->v[ra].op == AIR_VGET && f->v[rb].op == AIR_LOAD) {
    lut_slot = (unsigned)f->v[ra].imm; l1_id = rb;
  } else if (f->v[rb].op == AIR_VGET && f->v[ra].op == AIR_LOAD) {
    lut_slot = (unsigned)f->v[rb].imm; l1_id = ra;
  } else return 0;
  if (lut_slot >= f->nvars || lut_slot == p_slot ||
      air_int_width(f->vars[lut_slot].type) != 64) return 0;
  const AirValue *l1 = &f->v[l1_id];
  if (air_mem_is_volatile(l1) || l1->aux != 1) return 0; /* unsigned 1B load */
  unsigned p_get;
  if (!air_lid_root(f, l1->a, &u, &p_get) || f->v[p_get].op != AIR_VGET ||
      (unsigned)f->v[p_get].imm != p_slot) return 0;
  if (!air_lid_block_marked(f, tb, &u)) return 0;

  /* Rewrite test block directly to: p = AIR_BYTE_SCAN_LUT(p, lut); jmp exit! */
  if (tb->end - tb->start < 4u) return 0;
  unsigned at = tb->start;
  AirType pt = f->vars[p_slot].type, lt = f->vars[lut_slot].type;
  f->v[at + 0] = (AirValue){.op = AIR_VGET, .type = pt, .imm = p_slot};
  f->v[at + 1] = (AirValue){.op = AIR_VGET, .type = lt, .imm = lut_slot};
  f->v[at + 2] = (AirValue){.op = AIR_BYTE_SCAN_LUT, .type = AIR_U64, .a = at + 0, .b = at + 1};
  f->v[at + 3] = (AirValue){.op = AIR_VSET, .type = pt, .a = at + 2, .imm = p_slot};
  for (unsigned i = at + 4u; i < tb->end; i++) air_make_nop(&f->v[i]);
  f->block[test].exit = AIR_JMP;
  f->block[test].target = exit;
  air_block_clear_jnz_false(&f->block[test]);
  return 1;
}

/* Bounded scan: at most four idioms per function, sharing one CFG+predecessor
   proof across all headers and matchers until a rewrite actually mutates f.
   The AIRRules adapter re-proves every fact before editing. */
static inline unsigned air_rewrite_loop_idioms(AirFunction *f) {
  if (!f || !f->loop_idioms) return 0;
  unsigned rewritten = 0;
  while (rewritten < 4) {
    AirLidCfgProof proof = {0};
    if (!air_lid_prepare_cfg(f, &proof)) break;
    int changed = 0;
    for (uint32_t lid = 0; lid < proof.li.nloops; lid++) {
      unsigned h = proof.li.loops[lid].header;
      if (h == 0) continue;
      if (air_lid_try_popcnt_loop(f, h, &proof) ||
          air_lid_try_byte_scan_lut_loop(f, h, &proof)) {
        rewritten++;
        changed = 1;
        break;
      }
      AirLoopIdiom match;
      if (!air_loop_idiom_match_cfg(f, h, &proof, &match)) continue;
      if (!air_rewrite_memory_idiom(f, h)) continue;
      rewritten++;
      changed = 1;
      break;
    }
    air_lid_free_cfg(&proof);
    if (!changed) break;
  }
  return rewritten;
}
