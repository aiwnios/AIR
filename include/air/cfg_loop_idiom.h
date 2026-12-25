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
#include "block_cfg.h"

enum { AIR_LOOP_IDIOM_MAX_VALUES = 1024 };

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
  uint64_t members;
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
static inline AirLidOrigin air_lid_origin(const AirFunction *f, const AirCfg *cfg,
                                          unsigned base_slot, unsigned base_value,
                                          unsigned pre, uint64_t members) {
  AirLidOrigin none = {AIR_LID_ORIGIN_NONE, 0, UINT_MAX};
  const AirValue *v = &f->v[base_value];
  if (v->op == AIR_FRAME_ADDR)
    return (AirLidOrigin){AIR_LID_ORIGIN_FRAME, (int64_t)v->imm, base_value};
  unsigned def = UINT_MAX, owner = AIR_CFG_NO_BLOCK;
  if (base_slot != UINT_MAX) {
    for (unsigned k = 0; k < f->nb; k++) {
      if (members & air_cfg_bit(k)) continue; /* Entry value, before the loop. */
      const AirBlock *b = &f->block[k];
      for (unsigned i = b->start; i < b->end; i++)
        if (f->v[i].op == AIR_VSET && f->v[i].imm == base_slot) {
          if (def != UINT_MAX) return none; /* Ambiguous reaching definition. */
          def = f->v[i].a; owner = k;
        }
    }
    if (owner != AIR_CFG_NO_BLOCK &&
        !(air_cfg_dominator_chain(cfg, pre) & air_cfg_bit(owner)))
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
static inline int air_lid_copy_safe(const AirFunction *f, const AirCfg *cfg,
                                    const AirLoopIdiom *p) {
  if (p->dst_base == p->src_base) return 1;
  AirLidOrigin d = air_lid_origin(f, cfg, p->dst_slot, p->dst_base, p->preheader,
                                 p->members);
  AirLidOrigin s = air_lid_origin(f, cfg, p->src_slot, p->src_base, p->preheader,
                                 p->members);
  if (d.kind == AIR_LID_ORIGIN_VALUE && s.kind == AIR_LID_ORIGIN_VALUE &&
      d.value != UINT_MAX && d.value == s.value) return 1;
  if (d.kind != AIR_LID_ORIGIN_FRAME || s.kind != AIR_LID_ORIGIN_FRAME) return 0;
  if (p->reverse)
    return d.offset >= s.offset ||
           d.offset + (int64_t)p->bytes <= s.offset;
  return d.offset <= s.offset ||
         d.offset >= s.offset + (int64_t)p->bytes;
}

/* Single-slot liveness. The idiom retires the latch increment, so the
   counter must be dead on the loop exit; earlier unrelated uses of the same
   reused AIR slot do not matter. */
static inline int air_lid_slot_live_in(const AirFunction *f, const AirCfg *cfg,
                                       unsigned exit, unsigned slot) {
  uint64_t use[AIR_CFG_MAX_BLOCKS] = {0}, kill[AIR_CFG_MAX_BLOCKS] = {0};
  uint64_t live_in[AIR_CFG_MAX_BLOCKS] = {0}, live_out[AIR_CFG_MAX_BLOCKS] = {0};
  for (unsigned k = 0; k < f->nb; k++) {
    if (!(cfg->reachable & air_cfg_bit(k))) continue;
    int defined = 0;
    const AirBlock *b = &f->block[k];
    for (unsigned i = b->start; i < b->end; i++) {
      const AirValue *v = &f->v[i];
      if (v->op == AIR_VGET && v->imm == slot && !defined)
        use[k] = 1;
      if (v->op == AIR_VSET && v->imm == slot)
        defined = 1, kill[k] = 1;
    }
  }
  int changed = 1;
  while (changed) {
    changed = 0;
    for (unsigned k = f->nb; k-- > 0;) {
      if (!(cfg->reachable & air_cfg_bit(k))) continue;
      uint64_t succ = 0, out = 0;
      if (!air_cfg_successors(f, k, &succ)) return 1;
      while (succ) out |= live_in[air_cfg_take(&succ)];
      uint64_t in = use[k] | (kill[k] ? 0 : out);
      if (out != live_out[k] || in != live_in[k]) {
        live_out[k] = out; live_in[k] = in; changed = 1;
      }
    }
  }
  return exit < f->nb && (live_in[exit] & 1) != 0;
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
         a->members == b->members;
}

typedef struct {
  AirCfg cfg;
  uint64_t pred[AIR_CFG_MAX_BLOCKS];
} AirLidCfgProof;

static inline int air_lid_prepare_cfg(const AirFunction *f,
                                      AirLidCfgProof *proof) {
  if (!f || !f->block || !f->v || !f->vars || !proof ||
      f->nb < 3 || f->nb > AIR_CFG_MAX_BLOCKS ||
      f->nv > AIR_LOOP_IDIOM_MAX_VALUES || (!f->skip_verify && !air_valid(f)))
    return 0;
  return air_cfg_analyze_predecessors(f, &proof->cfg, proof->pred);
}

/* Exact structural and value proof. Never edits the function. */
static inline int air_lid_match_memory_cfg(const AirFunction *f, unsigned header,
                                           const AirLidCfgProof *proof,
                                           AirLoopIdiom *out) {
  if (!f || !f->block || !f->v || !f->vars || !out || header == 0 ||
      header >= f->nb || f->nb < 4 || f->nb > AIR_CFG_MAX_BLOCKS ||
      f->nv > AIR_LOOP_IDIOM_MAX_VALUES)
    return 0;
  AirLidCfgProof local;
  if (!proof) {
    if ((!f->skip_verify && !air_valid(f)) ||
        !air_cfg_analyze_predecessors(f, &local.cfg, local.pred))
      return 0;
    proof = &local;
  }
  const AirCfg cfg = proof->cfg;
  const uint64_t *pred = proof->pred;
  uint64_t hb = air_cfg_bit(header);
  if (!(cfg.headers & hb)) return 0;
  uint64_t members = cfg.members[header];
  if (__builtin_popcountll(members) != 3) return 0;
  unsigned pre = cfg.entry_pred[header];
  if (pre == AIR_CFG_NO_BLOCK || !(cfg.dedicated_preheaders & hb)) return 0;
  const AirBlock *h = &f->block[header];
  if (h->exit != AIR_JNZ || h->target >= f->nb || h->target == header) return 0;
  unsigned body = h->target, exit = header + 1;
  if (!(members & air_cfg_bit(body)) || exit >= f->nb ||
      (members & air_cfg_bit(exit)) || pre == exit)
    return 0;
  uint64_t rest = members & ~(hb | air_cfg_bit(body));
  if (__builtin_popcountll(rest) != 1) return 0;
  unsigned latch = air_cfg_take(&rest);
  if (f->block[body].exit != AIR_JMP || f->block[body].target != latch ||
      f->block[latch].exit != AIR_JMP || f->block[latch].target != header)
    return 0;
  if (pred[header] != (air_cfg_bit(pre) | air_cfg_bit(latch)) ||
      pred[body] != hb || pred[latch] != air_cfg_bit(body))
    return 0;
  if (f->block[pre].exit != AIR_JMP && f->block[pre].exit != AIR_NEXT) return 0;
  if (f->block[pre].exit == AIR_JMP && f->block[pre].target != header) return 0;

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
  if (air_lid_slot_live_in(f, &cfg, exit, iv)) return 0;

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
  for (unsigned k = 0; k < f->nb; k++) {
    if (!(members & air_cfg_bit(k))) continue;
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
  for (unsigned k = 0; k < f->nb; k++) {
    if (!(members & air_cfg_bit(k))) continue;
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
  for (unsigned k = 0; k < f->nb; k++) {
    if (!(members & air_cfg_bit(k))) continue;
    const AirBlock *b = &f->block[k];
    for (unsigned i = b->start; i < b->end; i++) {
      const AirValue *v = &f->v[i];
      if (v->op != AIR_VSET) continue;
      if (v->imm == p.dst_slot || (p.kind == AIR_LOOP_IDIOM_COPY && v->imm == p.src_slot))
        return 0;
    }
  }
  if (p.kind == AIR_LOOP_IDIOM_COPY && !air_lid_copy_safe(f, &cfg, &p)) return 0;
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

static inline int air_lid_counter_unique(const AirFunction *f, uint64_t members,
                                         unsigned iv, unsigned bump) {
  for (unsigned k = 0; k < f->nb; k++) {
    if (!(members & air_cfg_bit(k))) continue;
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
  if (!f || !f->block || !f->v || !f->vars || !out || header == 0 ||
      header >= f->nb || f->nb < 4 || f->nb > AIR_CFG_MAX_BLOCKS ||
      f->nv > AIR_LOOP_IDIOM_MAX_VALUES)
    return 0;
  AirLidCfgProof local;
  if (!proof) {
    if ((!f->skip_verify && !air_valid(f)) ||
        !air_cfg_analyze_predecessors(f, &local.cfg, local.pred))
      return 0;
    proof = &local;
  }
  const AirCfg cfg = proof->cfg;
  const uint64_t *pred = proof->pred;
  uint64_t hb = air_cfg_bit(header);
  if (!(cfg.headers & hb)) return 0;
  uint64_t members = cfg.members[header];
  unsigned pre = cfg.entry_pred[header];
  if (pre == AIR_CFG_NO_BLOCK || !(cfg.dedicated_preheaders & hb)) return 0;
  const AirBlock *h = &f->block[header];
  if (h->exit != AIR_JNZ || h->target >= f->nb || h->target == header) return 0;
  unsigned body = h->target, success = header + 1;
  if (success >= f->nb || (members & air_cfg_bit(success)) ||
      !(members & air_cfg_bit(body)) || pred[body] != hb ||
      pred[success] != hb)
    return 0;

  /* Forward bridge chain from the body's fallthrough to the latch. */
  uint64_t expect = hb | air_cfg_bit(body);
  unsigned k = body + 1, latch = UINT_MAX;
  for (unsigned steps = 0; steps <= f->nb; steps++) {
    if (k >= f->nb || k == header) return 0;
    if (f->block[k].exit == AIR_JMP && f->block[k].target == header) {
      latch = k;
      break;
    }
    if (!air_lid_empty_block(f, k) || __builtin_popcountll(pred[k]) != 1)
      return 0;
    expect |= air_cfg_bit(k);
    uint64_t succ;
    if (!air_cfg_successors(f, k, &succ) || __builtin_popcountll(succ) != 1)
      return 0;
    k = air_cfg_take(&succ);
  }
  if (latch == UINT_MAX) return 0;
  expect |= air_cfg_bit(latch);
  if (expect != members) return 0;
  if (pred[header] != (air_cfg_bit(pre) | air_cfg_bit(latch))) return 0;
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
      !air_lid_counter_unique(f, members, iv, bump))
    return 0;
  if (air_lid_slot_live_in(f, &cfg, success, iv)) return 0;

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
  if (fail >= f->nb || fail == success || (members & air_cfg_bit(fail)) ||
      pred[fail] != air_cfg_bit(body))
    return 0;
  if (air_lid_slot_live_in(f, &cfg, fail, iv)) return 0;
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
  for (unsigned k = 0; k < f->nb; k++) {
    if (!(members & air_cfg_bit(k))) continue;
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
/* Bottom-tested counted loop: the counter is incremented in the body and the
   single JNZ test sits in the latch. It runs exactly N times for N >= 1. */
static inline int air_lid_match_do_while_cfg(const AirFunction *f, unsigned header,
                                             const AirLidCfgProof *proof,
                                             AirLoopIdiom *out) {
  if (!f || !f->block || !f->v || !f->vars || !out || header == 0 ||
      header >= f->nb || f->nb < 3 || f->nb > AIR_CFG_MAX_BLOCKS ||
      f->nv > AIR_LOOP_IDIOM_MAX_VALUES)
    return 0;
  AirLidCfgProof local;
  if (!proof) {
    if ((!f->skip_verify && !air_valid(f)) ||
        !air_cfg_analyze_predecessors(f, &local.cfg, local.pred))
      return 0;
    proof = &local;
  }
  const AirCfg cfg = proof->cfg;
  const uint64_t *pred = proof->pred;
  uint64_t hb = air_cfg_bit(header);
  if (!(cfg.headers & hb)) return 0;
  uint64_t members = cfg.members[header];
  if (__builtin_popcountll(members) != 2) return 0;
  unsigned pre = cfg.entry_pred[header];
  if (pre == AIR_CFG_NO_BLOCK || !(cfg.dedicated_preheaders & hb)) return 0;
  uint64_t rest = members & ~hb;
  unsigned other = air_cfg_take(&rest), test, body;
  if (f->block[header].exit == AIR_JNZ) { test = header; body = other; }
  else if (f->block[other].exit == AIR_JNZ) { test = other; body = header; }
  else return 0;
  const AirBlock *tb = &f->block[test];
  if (tb->target != body) return 0;
  unsigned exit = test + 1;
  if (exit >= f->nb || (members & air_cfg_bit(exit)) ||
      pred[header] != (air_cfg_bit(pre) | air_cfg_bit(other)) ||
      pred[other] != hb)
    return 0;
  if (f->block[pre].exit != AIR_JMP && f->block[pre].exit != AIR_NEXT) return 0;
  if (f->block[pre].exit == AIR_JMP && f->block[pre].target != header) return 0;

  AirLoopIdiomUsed tused = {{0}};
  unsigned iv;
  uint64_t count;
  if (!air_lid_test(f, tb->result, pre, &iv, &count, &tused) || iv >= f->nvars) return 0;
  if (!air_lid_block_marked(f, tb, &tused)) return 0;
  unsigned init;
  if (!air_lid_counter_init(f, pre, iv, &init)) return 0;
  if (air_lid_slot_live_in(f, &cfg, exit, iv)) return 0;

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
      !air_lid_counter_unique(f, members, iv, bump))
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

  const AirValue *st = &f->v[stores[0]];
  if (nloads == 0) {
    uint64_t fill;
    if (!air_lid_mark(f, st->b, &bused) || !air_lid_const(f, st->b, &fill))
      return 0;
    unsigned byte = (unsigned)fill & 0xffu;
    for (unsigned j = 0; j < p.width; j++)
      if (((fill >> (8 * j)) & 0xffu) != byte) return 0;
    p.kind = AIR_LOOP_IDIOM_FILL;
    p.fill = byte;
  } else {
    if (lwidth[0] != p.width || lstride[0] != p.width ||
        air_int_width(f->v[loads[0]].type) < p.width * 8)
      return 0;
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
    if (root != loads[0]) return 0;
    p.kind = AIR_LOOP_IDIOM_COPY;
    p.src_slot = lbase_slot[0];
    p.src_base = lbase[0];
  }
  if (!air_lid_block_marked(f, &f->block[body], &bused)) return 0;
  for (unsigned k = 0; k < f->nb; k++) {
    if (!(members & air_cfg_bit(k))) continue;
    const AirBlock *b = &f->block[k];
    for (unsigned i = b->start; i < b->end; i++) {
      const AirValue *v = &f->v[i];
      if (v->op != AIR_VSET) continue;
      if (v->imm == p.dst_slot ||
          (p.kind == AIR_LOOP_IDIOM_COPY && v->imm == p.src_slot))
        return 0;
    }
  }
  if (p.kind == AIR_LOOP_IDIOM_COPY && !air_lid_copy_safe(f, &cfg, &p)) return 0;
  *out = p;
  return 1;
}

/* Pointer-increment loop: the body copies through two advancing pointer slots
   (or fills through one) and the single test decrements a count slot. The
   entry count must be one literal so the bulk intrinsic has an exact size. */
static inline int air_lid_match_pointer_cfg(const AirFunction *f, unsigned header,
                                            const AirLidCfgProof *proof,
                                            AirLoopIdiom *out) {
  if (!f || !f->block || !f->v || !f->vars || !out || header == 0 ||
      header >= f->nb || f->nb < 3 || f->nb > AIR_CFG_MAX_BLOCKS ||
      f->nv > AIR_LOOP_IDIOM_MAX_VALUES)
    return 0;
  AirLidCfgProof local;
  if (!proof) {
    if ((!f->skip_verify && !air_valid(f)) ||
        !air_cfg_analyze_predecessors(f, &local.cfg, local.pred))
      return 0;
    proof = &local;
  }
  const AirCfg cfg = proof->cfg;
  const uint64_t *pred = proof->pred;
  uint64_t hb = air_cfg_bit(header);
  if (!(cfg.headers & hb)) return 0;
  uint64_t members = cfg.members[header];
  if (__builtin_popcountll(members) != 2) return 0;
  unsigned pre = cfg.entry_pred[header];
  if (pre == AIR_CFG_NO_BLOCK || !(cfg.dedicated_preheaders & hb)) return 0;
  uint64_t rest = members & ~hb;
  unsigned other = air_cfg_take(&rest), test, body;
  if (f->block[header].exit == AIR_JNZ) { test = header; body = other; }
  else if (f->block[other].exit == AIR_JNZ) { test = other; body = header; }
  else return 0;
  const AirBlock *tb = &f->block[test];
  if (tb->target != body) return 0;
  unsigned exit = test + 1;
  if (exit >= f->nb || (members & air_cfg_bit(exit)) ||
      pred[header] != (air_cfg_bit(pre) | air_cfg_bit(other)) ||
      pred[other] != hb)
    return 0;
  if (f->block[pre].exit != AIR_JMP && f->block[pre].exit != AIR_NEXT) return 0;
  if (f->block[pre].exit == AIR_JMP && f->block[pre].target != header) return 0;
  if (f->block[body].exit != AIR_JMP || f->block[body].target != test) return 0;

  /* Test: old count nonzero, then one decrement by a literal one. */
  AirLoopIdiomUsed tused = {{0}};
  unsigned cond = tb->result, tested = UINT_MAX, count_slot = UINT_MAX;
  if (cond >= f->nv) return 0;
  air_lid_use(&tused, cond);
  const AirValue *cv = &f->v[cond];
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
  if (air_lid_slot_live_in(f, &cfg, exit, count_slot)) return 0;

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
  for (unsigned k = 0; k < f->nb; k++) {
    if (!(members & air_cfg_bit(k))) continue;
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
  if (air_lid_slot_live_in(f, &cfg, exit, base_slot[0]) ||
      (nloads && air_lid_slot_live_in(f, &cfg, exit, base_slot[1])))
    return 0;
  if (p.kind == AIR_LOOP_IDIOM_COPY && !air_lid_copy_safe(f, &cfg, &p)) return 0;
  *out = p;
  return 1;
}

/* Reverse counted loop: the header test decrements the counter and branches
   while the old value is nonzero, so the body visits [0, N) high to low. */
static inline int air_lid_match_reverse_cfg(const AirFunction *f, unsigned header,
                                            const AirLidCfgProof *proof,
                                            AirLoopIdiom *out) {
  if (!f || !f->block || !f->v || !f->vars || !out || header == 0 ||
      header >= f->nb || f->nb < 4 || f->nb > AIR_CFG_MAX_BLOCKS ||
      f->nv > AIR_LOOP_IDIOM_MAX_VALUES)
    return 0;
  AirLidCfgProof local;
  if (!proof) {
    if ((!f->skip_verify && !air_valid(f)) ||
        !air_cfg_analyze_predecessors(f, &local.cfg, local.pred))
      return 0;
    proof = &local;
  }
  const AirCfg cfg = proof->cfg;
  const uint64_t *pred = proof->pred;
  uint64_t hb = air_cfg_bit(header);
  if (!(cfg.headers & hb)) return 0;
  uint64_t members = cfg.members[header];
  if (__builtin_popcountll(members) != 3) return 0;
  unsigned pre = cfg.entry_pred[header];
  if (pre == AIR_CFG_NO_BLOCK || !(cfg.dedicated_preheaders & hb)) return 0;
  const AirBlock *h = &f->block[header];
  if (h->exit != AIR_JNZ || h->target >= f->nb || h->target == header) return 0;
  unsigned body = h->target, exit = header + 1;
  if (!(members & air_cfg_bit(body)) || exit >= f->nb ||
      (members & air_cfg_bit(exit)) || pre == exit)
    return 0;
  uint64_t rest = members & ~(hb | air_cfg_bit(body));
  if (__builtin_popcountll(rest) != 1) return 0;
  unsigned latch = air_cfg_take(&rest);
  if (f->block[body].exit != AIR_JMP || f->block[body].target != latch ||
      f->block[latch].exit != AIR_JMP || f->block[latch].target != header)
    return 0;
  if (pred[header] != (air_cfg_bit(pre) | air_cfg_bit(latch)) ||
      pred[body] != hb || pred[latch] != air_cfg_bit(body))
    return 0;
  if (f->block[pre].exit != AIR_JMP && f->block[pre].exit != AIR_NEXT) return 0;
  if (f->block[pre].exit == AIR_JMP && f->block[pre].target != header) return 0;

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
  if (cv->op != AIR_ICMP || (cv->aux != AIR_CC_NE && cv->aux != AIR_CC_UGT))
    return 0;
  uint64_t z;
  if (air_lid_vget(f, cv->a, &iv) && air_lid_const_mark(f, cv->b, &z, &tused, 0) && !z)
    tested = cv->a;
  else if (air_lid_vget(f, cv->b, &iv) && air_lid_const_mark(f, cv->a, &z, &tused, 0) && !z)
    tested = cv->b;
  else return 0;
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
  if (air_lid_slot_live_in(f, &cfg, exit, iv)) return 0;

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

  const AirValue *st = &f->v[stores[0]];
  if (nloads == 0) {
    uint64_t fill;
    if (!air_lid_mark(f, st->b, &bused) || !air_lid_const(f, st->b, &fill))
      return 0;
    unsigned byte = (unsigned)fill & 0xffu;
    for (unsigned j = 0; j < p.width; j++)
      if (((fill >> (8 * j)) & 0xffu) != byte) return 0;
    p.kind = AIR_LOOP_IDIOM_FILL;
    p.fill = byte;
  } else {
    if (lwidth[0] != p.width || lstride[0] != p.width ||
        air_int_width(f->v[loads[0]].type) < p.width * 8)
      return 0;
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
    if (root != loads[0]) return 0;
    p.kind = AIR_LOOP_IDIOM_COPY;
    p.src_slot = lbase_slot[0];
    p.src_base = lbase[0];
  }
  if (!air_lid_block_marked(f, &f->block[body], &bused)) return 0;
  AirLoopIdiomUsed lused = {{0}};
  if (!air_lid_block_marked(f, &f->block[latch], &lused)) return 0;
  for (unsigned k = 0; k < f->nb; k++) {
    if (!(members & air_cfg_bit(k))) continue;
    const AirBlock *b = &f->block[k];
    for (unsigned i = b->start; i < b->end; i++) {
      const AirValue *v = &f->v[i];
      if (v->op != AIR_VSET) continue;
      if (v->imm == p.dst_slot ||
          (p.kind == AIR_LOOP_IDIOM_COPY && v->imm == p.src_slot))
        return 0;
    }
  }
  if (p.kind == AIR_LOOP_IDIOM_COPY && !air_lid_copy_safe(f, &cfg, &p)) return 0;
  *out = p;
  return 1;
}

/* Search loop: `for (i = 0; i < n; i++) if (src[i] == needle) return src + i;
   return 0;` lowered to one AIR_MEMCHR. The count stays dynamic; only the
   first-match semantics and the exact address form are proved. */
static inline int air_lid_match_search_cfg(const AirFunction *f, unsigned header,
                                           const AirLidCfgProof *proof,
                                           AirLoopIdiom *out) {
  if (!f || !f->block || !f->v || !f->vars || !out || header == 0 ||
      header >= f->nb || f->nb < 4 || f->nb > AIR_CFG_MAX_BLOCKS ||
      f->nv > AIR_LOOP_IDIOM_MAX_VALUES)
    return 0;
  AirLidCfgProof local;
  if (!proof) {
    if ((!f->skip_verify && !air_valid(f)) ||
        !air_cfg_analyze_predecessors(f, &local.cfg, local.pred))
      return 0;
    proof = &local;
  }
  const AirCfg cfg = proof->cfg;
  const uint64_t *pred = proof->pred;
  uint64_t hb = air_cfg_bit(header);
  if (!(cfg.headers & hb)) return 0;
  uint64_t members = cfg.members[header];
  unsigned pre = cfg.entry_pred[header];
  if (pre == AIR_CFG_NO_BLOCK || !(cfg.dedicated_preheaders & hb)) return 0;
  const AirBlock *h = &f->block[header];
  if (h->exit != AIR_JNZ || h->target >= f->nb || h->target == header) return 0;
  unsigned body = h->target, success = header + 1;
  if (success >= f->nb || (members & air_cfg_bit(success)) ||
      !(members & air_cfg_bit(body)) || pred[body] != hb)
    return 0;

  uint64_t expect = hb | air_cfg_bit(body);
  unsigned k = body + 1, latch = UINT_MAX;
  for (unsigned steps = 0; steps <= f->nb; steps++) {
    if (k >= f->nb || k == header) return 0;
    if (f->block[k].exit == AIR_JMP && f->block[k].target == header) { latch = k; break; }
    if (!air_lid_empty_block(f, k) || __builtin_popcountll(pred[k]) != 1) return 0;
    expect |= air_cfg_bit(k);
    uint64_t succ;
    if (!air_cfg_successors(f, k, &succ) || __builtin_popcountll(succ) != 1) return 0;
    k = air_cfg_take(&succ);
  }
  if (latch == UINT_MAX) return 0;
  expect |= air_cfg_bit(latch);
  if (expect != members) return 0;
  if (pred[header] != (air_cfg_bit(pre) | air_cfg_bit(latch))) return 0;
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
  if (air_lid_slot_live_in(f, &cfg, success, iv)) return 0;
  unsigned bump;
  if (!air_lid_latch_increment(f, latch, iv, &bump) ||
      !air_lid_counter_unique(f, members, iv, bump))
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
  if (found >= f->nb || found == success || (members & air_cfg_bit(found)) ||
      pred[found] != air_cfg_bit(body))
    return 0;

  /* Not-found exit: literal zero. */
  const AirBlock *sb = &f->block[success];
  AirLoopIdiomUsed sused = {{0}};
  uint64_t sv;
  if (sb->exit != AIR_RET || pred[success] != hb ||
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
  for (unsigned j = 0; j < f->nb; j++) {
    if (!(members & air_cfg_bit(j))) continue;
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
  if (!f || !f->block || !f->v || !f->vars || !out || header == 0 ||
      header >= f->nb || f->nb < 3 || f->nb > AIR_CFG_MAX_BLOCKS ||
      f->nv > AIR_LOOP_IDIOM_MAX_VALUES)
    return 0;
  AirLidCfgProof local;
  if (!proof) {
    if ((!f->skip_verify && !air_valid(f)) ||
        !air_cfg_analyze_predecessors(f, &local.cfg, local.pred))
      return 0;
    proof = &local;
  }
  const AirCfg cfg = proof->cfg;
  const uint64_t *pred = proof->pred;
  uint64_t hb = air_cfg_bit(header);
  if (!(cfg.headers & hb)) return 0;
  uint64_t members = cfg.members[header];
  if (__builtin_popcountll(members) != 2) return 0;
  unsigned pre = cfg.entry_pred[header];
  if (pre == AIR_CFG_NO_BLOCK || !(cfg.dedicated_preheaders & hb)) return 0;
  uint64_t rest = members & ~hb;
  unsigned other = air_cfg_take(&rest), test, body;
  if (f->block[header].exit == AIR_JNZ) { test = header; body = other; }
  else if (f->block[other].exit == AIR_JNZ) { test = other; body = header; }
  else return 0;
  const AirBlock *tb = &f->block[test];
  if (tb->target != body) return 0;
  unsigned exit = test + 1;
  if (exit >= f->nb || (members & air_cfg_bit(exit)) ||
      pred[header] != (air_cfg_bit(pre) | air_cfg_bit(other)) ||
      pred[other] != hb)
    return 0;
  if (f->block[pre].exit != AIR_JMP && f->block[pre].exit != AIR_NEXT) return 0;
  if (f->block[pre].exit == AIR_JMP && f->block[pre].target != header) return 0;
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
  if (cv->op != AIR_ICMP || cv->aux != AIR_CC_NE) return 0;
  unsigned ra, rb;
  if (!air_lid_root(f, cv->a, &used, &ra) ||
      !air_lid_root(f, cv->b, &used, &rb))
    return 0;
  unsigned load = UINT_MAX;
  if (f->v[ra].op == AIR_LOAD) load = ra;
  else if (f->v[rb].op == AIR_LOAD) load = rb;
  else return 0;
  uint64_t zero;
  if (!air_lid_mark_const(f, load == ra ? rb : ra, &used, &zero) || zero)
    return 0;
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
      !air_lid_counter_unique(f, members, iv, bump))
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
  if (!f || !f->block || !f->v || !f->vars || !out || header == 0 ||
      header >= f->nb || f->nb < 4 || f->nb > AIR_CFG_MAX_BLOCKS ||
      f->nv > AIR_LOOP_IDIOM_MAX_VALUES)
    return 0;
  AirLidCfgProof local;
  if (!proof) {
    if ((!f->skip_verify && !air_valid(f)) ||
        !air_cfg_analyze_predecessors(f, &local.cfg, local.pred))
      return 0;
    proof = &local;
  }
  const AirCfg cfg = proof->cfg;
  const uint64_t *pred = proof->pred;
  uint64_t hb = air_cfg_bit(header);
  if (!(cfg.headers & hb)) return 0;
  uint64_t members = cfg.members[header];
  if (__builtin_popcountll(members) != 3) return 0;
  unsigned pre = cfg.entry_pred[header];
  if (pre == AIR_CFG_NO_BLOCK || !(cfg.dedicated_preheaders & hb)) return 0;
  const AirBlock *h = &f->block[header];
  if (h->exit != AIR_JNZ || h->target >= f->nb) return 0;
  unsigned done = h->target, body = header + 1;
  if ((members & air_cfg_bit(done)) || !(members & air_cfg_bit(body)) ||
      pred[body] != hb)
    return 0;
  uint64_t rest = members & ~(hb | air_cfg_bit(body));
  if (__builtin_popcountll(rest) != 1) return 0;
  unsigned latch = air_cfg_take(&rest);
  if (f->block[latch].exit != AIR_JMP || f->block[latch].target != header ||
      pred[header] != (air_cfg_bit(pre) | air_cfg_bit(latch)) ||
      pred[latch] != air_cfg_bit(body))
    return 0;
  if (f->block[pre].exit != AIR_JMP && f->block[pre].exit != AIR_NEXT) return 0;
  if (f->block[pre].exit == AIR_JMP && f->block[pre].target != header) return 0;
  const AirBlock *bb = &f->block[body];
  if (bb->exit != AIR_JNZ || bb->target >= f->nb) return 0;
  unsigned found = bb->target;
  if ((members & air_cfg_bit(found)) || found == done ||
      pred[found] != air_cfg_bit(body))
    return 0;

  /* Header: copy the index, then leave when !(i < n). */
  AirLoopIdiomUsed used = {{0}};
  unsigned cond = h->result, iv = UINT_MAX, count_slot = UINT_MAX, copy_slot = UINT_MAX;
  if (cond >= f->nv) return 0;
  air_lid_use(&used, cond);
  const AirValue *cv = &f->v[cond];
  if (cv->op != AIR_ZERO) return 0;
  unsigned cmp = cv->a;
  air_lid_use(&used, cmp);
  if (cmp >= f->nv) return 0;
  cv = &f->v[cmp];
  if (cv->op != AIR_ICMP || cv->aux != AIR_CC_ULT) return 0;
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
  if (air_lid_slot_live_in(f, &cfg, done, iv) ||
      air_lid_slot_live_in(f, &cfg, done, copy_slot))
    return 0;

  /* Invariant slots. */
  for (unsigned j = 0; j < f->nb; j++) {
    if (!(members & air_cfg_bit(j))) continue;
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
  if (!f || !f->block || !f->v || !f->vars || !out || header == 0 ||
      header >= f->nb || f->nb < 4 || f->nb > AIR_CFG_MAX_BLOCKS ||
      f->nv > AIR_LOOP_IDIOM_MAX_VALUES)
    return 0;
  AirLidCfgProof local;
  if (!proof) {
    if ((!f->skip_verify && !air_valid(f)) ||
        !air_cfg_analyze_predecessors(f, &local.cfg, local.pred))
      return 0;
    proof = &local;
  }
  const AirCfg cfg = proof->cfg;
  const uint64_t *pred = proof->pred;
  uint64_t hb = air_cfg_bit(header);
  if (!(cfg.headers & hb)) return 0;
  uint64_t members = cfg.members[header];
  if (__builtin_popcountll(members) != 3) return 0;
  unsigned pre = cfg.entry_pred[header];
  if (pre == AIR_CFG_NO_BLOCK || !(cfg.dedicated_preheaders & hb)) return 0;
  const AirBlock *h = &f->block[header];
  if (h->exit != AIR_JNZ || h->target >= f->nb || h->target == header) return 0;
  unsigned body = h->target, exit = header + 1;
  if (!(members & air_cfg_bit(body)) || exit >= f->nb ||
      (members & air_cfg_bit(exit)) || pre == exit)
    return 0;
  uint64_t rest = members & ~(hb | air_cfg_bit(body));
  if (__builtin_popcountll(rest) != 1) return 0;
  unsigned latch = air_cfg_take(&rest);
  if (f->block[body].exit != AIR_JMP || f->block[body].target != latch ||
      f->block[latch].exit != AIR_JMP || f->block[latch].target != header)
    return 0;
  if (pred[header] != (air_cfg_bit(pre) | air_cfg_bit(latch)) ||
      pred[body] != hb || pred[latch] != air_cfg_bit(body))
    return 0;
  if (f->block[pre].exit != AIR_JMP && f->block[pre].exit != AIR_NEXT) return 0;
  if (f->block[pre].exit == AIR_JMP && f->block[pre].target != header) return 0;

  AirLoopIdiomUsed used = {{0}};
  unsigned iv;
  uint64_t count;
  if (!air_lid_test(f, h->result, pre, &iv, &count, &used) || iv >= f->nvars)
    return 0;
  if (!air_lid_block_marked(f, h, &used)) return 0;
  unsigned init;
  if (!air_lid_counter_init(f, pre, iv, &init)) return 0;
  if (air_lid_slot_live_in(f, &cfg, exit, iv)) return 0;
  unsigned bump;
  if (!air_lid_latch_increment(f, latch, iv, &bump) ||
      !air_lid_counter_unique(f, members, iv, bump))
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
  if (pred[exit] != hb || xb->exit != AIR_RET) return 0;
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
    if (members & air_cfg_bit(k)) continue;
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

static inline int air_lid_match_memory(const AirFunction *f, unsigned header, AirLoopIdiom *out) {
  return air_lid_match_memory_cfg(f, header, NULL, out);
}
static inline int air_lid_match_compare(const AirFunction *f, unsigned header, AirLoopIdiom *out) {
  return air_lid_match_compare_cfg(f, header, NULL, out);
}
static inline int air_lid_match_do_while(const AirFunction *f, unsigned header, AirLoopIdiom *out) {
  return air_lid_match_do_while_cfg(f, header, NULL, out);
}
static inline int air_lid_match_pointer(const AirFunction *f, unsigned header, AirLoopIdiom *out) {
  return air_lid_match_pointer_cfg(f, header, NULL, out);
}
static inline int air_lid_match_reverse(const AirFunction *f, unsigned header, AirLoopIdiom *out) {
  return air_lid_match_reverse_cfg(f, header, NULL, out);
}
static inline int air_lid_match_search(const AirFunction *f, unsigned header, AirLoopIdiom *out) {
  return air_lid_match_search_cfg(f, header, NULL, out);
}
static inline int air_lid_match_strlen(const AirFunction *f, unsigned header, AirLoopIdiom *out) {
  return air_lid_match_strlen_cfg(f, header, NULL, out);
}
static inline int air_lid_match_search_copy(const AirFunction *f, unsigned header, AirLoopIdiom *out) {
  return air_lid_match_search_copy_cfg(f, header, NULL, out);
}
static inline int air_lid_match_diff(const AirFunction *f, unsigned header, AirLoopIdiom *out) {
  return air_lid_match_diff_cfg(f, header, NULL, out);
}

static inline int air_loop_idiom_match_cfg(const AirFunction *f, unsigned header,
                                           const AirLidCfgProof *proof,
                                           AirLoopIdiom *out) {
  if (!f || !out || header == 0 || header >= f->nb) return 0;
  AirLidCfgProof local;
  if (!proof) {
    if (!air_lid_prepare_cfg(f, &local)) return 0;
    proof = &local;
  }
  uint64_t hb = air_cfg_bit(header);
  if (!(proof->cfg.headers & hb)) return 0;
  unsigned nmem = (unsigned)__builtin_popcountll(proof->cfg.members[header]);
  if (nmem == 3 && air_lid_match_memory_cfg(f, header, proof, out)) return 1;
  if (air_lid_match_compare_cfg(f, header, proof, out)) return 1;
  if (nmem == 2 && air_lid_match_do_while_cfg(f, header, proof, out)) return 1;
  if (nmem == 2 && air_lid_match_pointer_cfg(f, header, proof, out)) return 1;
  if (nmem == 3 && air_lid_match_reverse_cfg(f, header, proof, out)) return 1;
  if (air_lid_match_search_cfg(f, header, proof, out)) return 1;
  if (nmem == 3 && air_lid_match_search_copy_cfg(f, header, proof, out)) return 1;
  if (nmem == 2 && air_lid_match_strlen_cfg(f, header, proof, out)) return 1;
  if (nmem == 3 && air_lid_match_diff_cfg(f, header, proof, out)) return 1;
  return 0;
}

static inline int air_loop_idiom_match(const AirFunction *f, unsigned header,
                                       AirLoopIdiom *out) {
  return air_loop_idiom_match_cfg(f, header, NULL, out);
}
static inline int air_lid_dead(const AirLoopIdiom *p, unsigned k) {
  if (p->kind == AIR_LOOP_IDIOM_COMPARE && k == p->fail) return 1;
  if (p->kind == AIR_LOOP_IDIOM_SEARCH && k == p->success) return 1;
  if (p->kind == AIR_LOOP_IDIOM_SEARCH_RESULT && k == p->fail) return 1;
  return k != p->body && (p->members & air_cfg_bit(k)) != 0;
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

/* The body becomes one memcmp, the mismatch exit dies, and the success exit
   returns `memcmp(...) == 0`. The counter slot carries that one value because
   it is proven dead on both exits. */
static inline int air_lid_commit_compare(AirFunction *f, const AirLoopIdiom *p) {
  AirBlock *body = &f->block[p->body];
  if (body->end - body->start < 7) return 0;
  if (p->dst_slot == UINT_MAX || p->src_slot == UINT_MAX ||
      air_int_width(f->vars[p->dst_slot].type) != 64 ||
      air_int_width(f->vars[p->src_slot].type) != 64 ||
      air_int_width(f->vars[p->index_slot].type) != 64)
    return 0;
  if (f->block[p->success].end <= f->block[p->success].start) return 0;

  for (unsigned k = 0; k < f->nb; k++) {
    if (!air_lid_dead(p, k)) continue;
    AirBlock *b = &f->block[k];
    for (unsigned i = b->start; i < b->end; i++)
      f->v[i] = (AirValue){.op = AIR_NOP, .type = AIR_U64};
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
  }

  unsigned at = body->start;
  f->v[at] = (AirValue){.op = AIR_VGET, .type = f->vars[p->dst_slot].type,
                        .imm = p->dst_slot};
  f->v[at + 1] = (AirValue){.op = AIR_VGET, .type = f->vars[p->src_slot].type,
                            .imm = p->src_slot};
  f->v[at + 2] = (AirValue){.op = AIR_IMM, .type = AIR_U64, .imm = p->bytes};
  f->v[at + 3] = (AirValue){.op = AIR_MEMCMP_SMALL, .type = AIR_U64,
                            .a = at, .b = at + 1, .imm = p->bytes};
  f->v[at + 4] = (AirValue){.op = AIR_IMM, .type = AIR_U64, .imm = 0};
  f->v[at + 5] = (AirValue){.op = AIR_ICMP, .type = AIR_U64, .a = at + 3,
                            .b = at + 4, .aux = AIR_CC_EQ};
  f->v[at + 6] = (AirValue){.op = AIR_VSET, .type = f->vars[p->index_slot].type,
                            .a = at + 5, .imm = p->index_slot};
  for (unsigned i = at + 7; i < body->end; i++)
    f->v[i] = (AirValue){.op = AIR_NOP, .type = AIR_U64};

  AirBlock *pre = &f->block[p->preheader];
  pre->exit = p->preheader + 1 == p->body ? AIR_NEXT : AIR_JMP;
  pre->target = pre->exit == AIR_NEXT ? 0 : p->body;
  pre->result = 0;

  unsigned chain = p->body + 1;
  while (chain < f->nb && chain < p->success && air_lid_dead(p, chain)) chain++;
  body = &f->block[p->body];
  body->exit = chain == p->success ? AIR_NEXT : AIR_JMP;
  body->target = body->exit == AIR_NEXT ? 0 : p->success;
  body->result = 0;

  AirBlock *sb = &f->block[p->success];
  f->v[sb->start] = (AirValue){.op = AIR_VGET,
                               .type = f->vars[p->index_slot].type,
                               .imm = p->index_slot};
  for (unsigned i = sb->start + 1; i < sb->end; i++)
    f->v[i] = (AirValue){.op = AIR_NOP, .type = AIR_U64};
  sb->exit = AIR_RET;
  sb->target = 0;
  sb->result = sb->start;
  return 1;
}

/* cmemsearch commit: the body computes one memchr into the result slot that
   the done block already returns. */
static inline int air_lid_commit_search_result(AirFunction *f, const AirLoopIdiom *p) {
  AirBlock *body = &f->block[p->body];
  if (body->end - body->start < 5) return 0;
  if (p->dst_slot == UINT_MAX || p->src_slot == UINT_MAX ||
      p->count_slot == UINT_MAX || p->result_slot == UINT_MAX ||
      air_int_width(f->vars[p->dst_slot].type) != 64 ||
      air_int_width(f->vars[p->src_slot].type) != 64 ||
      air_int_width(f->vars[p->count_slot].type) != 64 ||
      air_int_width(f->vars[p->result_slot].type) != 64)
    return 0;
  for (unsigned k = 0; k < f->nb; k++) {
    if (!air_lid_dead(p, k)) continue;
    AirBlock *b = &f->block[k];
    for (unsigned i = b->start; i < b->end; i++)
      f->v[i] = (AirValue){.op = AIR_NOP, .type = AIR_U64};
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
  }

  unsigned at = body->start;
  f->v[at] = (AirValue){.op = AIR_VGET, .type = f->vars[p->dst_slot].type,
                        .imm = p->dst_slot};
  f->v[at + 1] = (AirValue){.op = AIR_VGET, .type = f->vars[p->src_slot].type,
                            .imm = p->src_slot};
  f->v[at + 2] = (AirValue){.op = AIR_VGET, .type = f->vars[p->count_slot].type,
                            .imm = p->count_slot};
  f->v[at + 3] = (AirValue){.op = AIR_MEMCHR, .type = AIR_U64,
                            .a = at, .b = at + 1, .c = at + 2};
  f->v[at + 4] = (AirValue){.op = AIR_VSET, .type = f->vars[p->result_slot].type,
                            .a = at + 3, .imm = p->result_slot};
  for (unsigned i = at + 5; i < body->end; i++)
    f->v[i] = (AirValue){.op = AIR_NOP, .type = AIR_U64};

  AirBlock *pre = &f->block[p->preheader];
  pre->exit = p->preheader + 1 == p->body ? AIR_NEXT : AIR_JMP;
  pre->target = pre->exit == AIR_NEXT ? 0 : p->body;
  pre->result = 0;

  body = &f->block[p->body];
  body->exit = air_lid_fallthrough(p, p->body + 1, p->exit, f->nb) ? AIR_NEXT : AIR_JMP;
  body->target = body->exit == AIR_NEXT ? 0 : p->exit;
  body->result = 0;
  return 1;
}

/* strlen commit: the body becomes one AIR_STRLEN into the counter slot. */
static inline int air_lid_commit_strlen(AirFunction *f, const AirLoopIdiom *p) {
  AirBlock *body = &f->block[p->body];
  if (body->end - body->start < 3) return 0;
  if (p->dst_slot == UINT_MAX ||
      air_int_width(f->vars[p->dst_slot].type) != 64 ||
      air_int_width(f->vars[p->index_slot].type) != 64)
    return 0;
  for (unsigned k = 0; k < f->nb; k++) {
    if (!air_lid_dead(p, k)) continue;
    AirBlock *b = &f->block[k];
    for (unsigned i = b->start; i < b->end; i++)
      f->v[i] = (AirValue){.op = AIR_NOP, .type = AIR_U64};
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
  }

  unsigned at = body->start;
  f->v[at] = (AirValue){.op = AIR_VGET, .type = f->vars[p->dst_slot].type,
                        .imm = p->dst_slot};
  f->v[at + 1] = (AirValue){.op = AIR_STRLEN, .type = AIR_U64, .a = at};
  f->v[at + 2] = (AirValue){.op = AIR_VSET, .type = f->vars[p->index_slot].type,
                            .a = at + 1, .imm = p->index_slot};
  for (unsigned i = at + 3; i < body->end; i++)
    f->v[i] = (AirValue){.op = AIR_NOP, .type = AIR_U64};

  AirBlock *pre = &f->block[p->preheader];
  pre->exit = p->preheader + 1 == p->body ? AIR_NEXT : AIR_JMP;
  pre->target = pre->exit == AIR_NEXT ? 0 : p->body;
  pre->result = 0;

  body = &f->block[p->body];
  body->exit = air_lid_fallthrough(p, p->body + 1, p->exit, f->nb) ? AIR_NEXT : AIR_JMP;
  body->target = body->exit == AIR_NEXT ? 0 : p->exit;
  body->result = 0;
  return 1;
}

/* Search commit: the body computes one memchr into the counter slot, the
   found exit returns it, and the not-found exit is retired. */
static inline int air_lid_commit_search(AirFunction *f, const AirLoopIdiom *p) {
  AirBlock *body = &f->block[p->body];
  if (body->end - body->start < 5) return 0;
  if (p->dst_slot == UINT_MAX || p->src_slot == UINT_MAX ||
      p->count_slot == UINT_MAX ||
      air_int_width(f->vars[p->dst_slot].type) != 64 ||
      air_int_width(f->vars[p->src_slot].type) != 64 ||
      air_int_width(f->vars[p->count_slot].type) != 64 ||
      air_int_width(f->vars[p->index_slot].type) != 64)
    return 0;
  if (f->block[p->fail].end <= f->block[p->fail].start) return 0;

  for (unsigned k = 0; k < f->nb; k++) {
    if (!air_lid_dead(p, k)) continue;
    AirBlock *b = &f->block[k];
    for (unsigned i = b->start; i < b->end; i++)
      f->v[i] = (AirValue){.op = AIR_NOP, .type = AIR_U64};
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
  }

  unsigned at = body->start;
  f->v[at] = (AirValue){.op = AIR_VGET, .type = f->vars[p->dst_slot].type,
                        .imm = p->dst_slot};
  f->v[at + 1] = (AirValue){.op = AIR_VGET, .type = f->vars[p->src_slot].type,
                            .imm = p->src_slot};
  f->v[at + 2] = (AirValue){.op = AIR_VGET, .type = f->vars[p->count_slot].type,
                            .imm = p->count_slot};
  f->v[at + 3] = (AirValue){.op = AIR_MEMCHR, .type = AIR_U64,
                            .a = at, .b = at + 1, .c = at + 2};
  f->v[at + 4] = (AirValue){.op = AIR_VSET, .type = f->vars[p->index_slot].type,
                            .a = at + 3, .imm = p->index_slot};
  for (unsigned i = at + 5; i < body->end; i++)
    f->v[i] = (AirValue){.op = AIR_NOP, .type = AIR_U64};

  AirBlock *pre = &f->block[p->preheader];
  pre->exit = p->preheader + 1 == p->body ? AIR_NEXT : AIR_JMP;
  pre->target = pre->exit == AIR_NEXT ? 0 : p->body;
  pre->result = 0;

  body = &f->block[p->body];
  body->exit = air_lid_fallthrough(p, p->body + 1, p->fail, f->nb) ? AIR_NEXT : AIR_JMP;
  body->target = body->exit == AIR_NEXT ? 0 : p->fail;
  body->result = 0;

  AirBlock *fb = &f->block[p->fail];
  f->v[fb->start] = (AirValue){.op = AIR_VGET,
                               .type = f->vars[p->index_slot].type,
                               .imm = p->index_slot};
  for (unsigned i = fb->start + 1; i < fb->end; i++)
    f->v[i] = (AirValue){.op = AIR_NOP, .type = AIR_U64};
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
  for (unsigned k = 0; k < f->nb; k++) {
    if (!air_lid_dead(p, k)) continue;
    AirBlock *b = &f->block[k];
    for (unsigned i = b->start; i < b->end; i++)
      f->v[i] = (AirValue){.op = AIR_NOP, .type = AIR_U64};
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
  }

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
    f->v[i] = (AirValue){.op = AIR_NOP, .type = AIR_U64};

  AirBlock *pre = &f->block[p->preheader];
  pre->exit = p->preheader + 1 == p->body ? AIR_NEXT : AIR_JMP;
  pre->target = pre->exit == AIR_NEXT ? 0 : p->body;
  pre->result = 0;

  body = &f->block[p->body];
  body->exit = air_lid_fallthrough(p, p->body + 1, p->exit, f->nb) ? AIR_NEXT : AIR_JMP;
  body->target = body->exit == AIR_NEXT ? 0 : p->exit;
  body->result = 0;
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
    f->v[i] = (AirValue){.op = AIR_NOP, .type = AIR_U64};

  /* Retire every other member. Values become NOP; trailing members are cut. */
  for (unsigned k = 0; k < f->nb; k++) {
    if (!air_lid_dead(&now, k)) continue;
    AirBlock *b = &f->block[k];
    for (unsigned i = b->start; i < b->end; i++)
      f->v[i] = (AirValue){.op = AIR_NOP, .type = AIR_U64};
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
  }

  AirBlock *pre = &f->block[now.preheader];
  pre->exit = now.preheader + 1 == now.body ? AIR_NEXT : AIR_JMP;
  pre->target = pre->exit == AIR_NEXT ? 0 : now.body;
  pre->result = 0;

  unsigned chain = now.body + 1;
  while (chain < now.exit && air_lid_dead(&now, chain)) chain++;
  body = &f->block[now.body];
  body->exit = chain == now.exit ? AIR_NEXT : AIR_JMP;
  body->target = body->exit == AIR_NEXT ? 0 : now.exit;
  body->result = 0;
  return 1;
}

#define AIR_REWRITE_CFG_MEMORY_LOOP 1
#if defined(AIR_USE_GENERATED_REWRITE_RULES) && AIR_USE_GENERATED_REWRITE_RULES
#include <air/rules/rewrite_cfg_optin.h>
#else
#include "bootstrap/rewrite_cfg_optin.h"
#endif
#undef AIR_REWRITE_CFG_MEMORY_LOOP

/* Bounded scan: at most four idioms per function, sharing one CFG+predecessor
   proof across all headers and matchers until a rewrite actually mutates f.
   The AIRRules adapter re-proves every fact before editing. */
static inline unsigned air_rewrite_loop_idioms(AirFunction *f) {
  if (!f || !f->loop_idioms) return 0;
  unsigned rewritten = 0;
  while (rewritten < 4) {
    AirLidCfgProof proof;
    if (!air_lid_prepare_cfg(f, &proof)) break;
    uint64_t headers = proof.cfg.headers;
    int changed = 0;
    while (headers) {
      unsigned h = air_cfg_take(&headers);
      AirLoopIdiom match;
      if (!air_loop_idiom_match_cfg(f, h, &proof, &match)) continue;
      if (!air_rewrite_memory_idiom(f, h)) continue;
      rewritten++;
      changed = 1;
      break;
    }
    if (!changed) break;
  }
  return rewritten;
}
