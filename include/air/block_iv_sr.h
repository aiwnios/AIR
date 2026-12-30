/* Target-independent Induction-Variable Strength Reduction (IV-SR) powered by
 * shared AirLoopInfo + AirScev (block_loop_info.h).
 *
 * Identifies affine loop-variant integer/pointer expressions in innermost
 * natural loops — such as:
 *   - non-power-of-two scaled indices:  iv * 12, iv * 24, base + iv * 3
 *   - shifted/offset affine indices:    (k + coeff_group - n0) * 4  (stb)
 *   - multi-op affine addresses:        base + (k + inv) * 4 + disp
 * and replaces them with a preheader-initialized derived AirVar incremented by
 * a constant stride at the loop latch, grouping sibling expressions that share
 * the same (invariant_base, stride) modulo a constant byte offset so [reg+disp]
 * addressing modes fold cleanly on x86-64, AArch64, and RV64.
 *
 * Safety & profitability invariants:
 *   - Exact 64-bit modular arithmetic equivalence; rejects 32-bit SEXT/ZEXT
 *     wrapped recurrences unless NSW/NUW is proven.
 *   - Respects loop register-pressure budgets (caps derived IVs by live AirVar
 *     count and presence of calls in the loop).
 *   - Preserves cheap target SIB addressing modes (`base + iv * {1,2,4,8}`
 *     without extra invariant offsets or non-scale multiplies).
 *   - Declines debug, CFI, PGO, hazard certificates, inline asm, pins, setjmp,
 *     varargs, indirect jumps, and non-heap-owned AirFunction storage.
 *   - Atomic commit validated by air_valid(); leaves `f` unchanged on decline. */
#pragma once

#include "block_loop_info.h"
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum {
  AIR_IVSR_MAX_BLOCKS = 2048,
  AIR_IVSR_MAX_VALUES = 32768,
  AIR_IVSR_MAX_VARS = 512,
  AIR_IVSR_MAX_LOOP_BLOCKS = 32,
  AIR_IVSR_MAX_GROUPS = 3,
  AIR_IVSR_MAX_REPLACES = 32,
  AIR_IVSR_MAX_INIT_OPS = 16
};

typedef struct {
  unsigned loops_transformed;
  unsigned derived_ivs;
  unsigned expressions_replaced;
} AirIvSrStats;

typedef struct {
  unsigned val_id;      /* original f->v[] index to replace */
  AirBlockId block;
  AirType type;
  uint32_t base_key;    /* SCEV id of invariant base with const offset stripped */
  int64_t const_off;    /* constant offset from base_key */
  int64_t step;         /* constant nonzero step per iteration */
  unsigned group;       /* assigned derived-IV group index */
  int64_t delta;        /* const_off - group_base_off */
} AirIvSrCand;

typedef struct {
  uint32_t base_key;
  int64_t base_off;     /* initial constant offset materialized into sr_slot */
  int64_t step;
  AirType type;
  unsigned init_ops;
  unsigned new_slot;    /* assigned AirVar index */
  unsigned nuses;
} AirIvSrGroup;

/* Verify `slot` is defined on all paths reaching `pre` (before the loop) and
 * has zero writes inside `loop_id`, so emitting VGET(slot) at the end of `pre`
 * reads the exact same loop-invariant value as inside the loop. */
static inline int air_ivsr_slot_defined_at(const AirFunction *f,
                                           const AirFlow *g,
                                           AirBlockId pre,
                                           unsigned slot) {
  if (slot >= f->nvars || pre >= f->nb || pre >= g->n) return 0;
  int ok = 1;
  unsigned qh = 0, qt = 0;
  g->queued[pre] = 1;
  g->queue[qt++] = pre;
  while (qh < qt && ok) {
    unsigned b = g->queue[qh++];
    const AirBlock *bb = &f->block[b];
    int def = 0;
    for (unsigned i = bb->start; i < bb->end; ++i) {
      if (f->v[i].op == AIR_VSET && (unsigned)f->v[i].imm == slot) {
        def = 1;
        break;
      }
    }
    if (def) continue;
    if (b == 0) { ok = 0; break; }
    int any_pred = 0;
    for (unsigned e = g->roff[b]; e < g->roff[b + 1]; ++e) {
      unsigned pr = g->from[e];
      if (!g->reachable[pr]) continue;
      any_pred = 1;
      if (!g->queued[pr]) {
        g->queued[pr] = 1;
        g->queue[qt++] = pr;
      }
    }
    if (!any_pred) ok = 0;
  }
  for (unsigned i = 0; i < qt; ++i) g->queued[g->queue[i]] = 0;
  return ok;
}

/* Check if there is an AirVar slot `s` holding `val_id` at the end of `pre`:
 * `VSET(s, val_id)` is the last write to `s` in `def_b = g->block[val_id]`,
 * `def_b` dominates `pre`, `s` has 64-bit integer type, and no block on any
 * path from `def_b` to `pre` (including `pre` itself) overwrites `s`. */
static inline int air_ivsr_slot_unwritten_between(const AirFunction *f,
                                                  const AirFlow *g,
                                                  AirBlockId def_b,
                                                  AirBlockId pre,
                                                  unsigned slot) {
  int ok = 1;
  unsigned qh = 0, qt = 0;
  g->queued[pre] = 1;
  g->queue[qt++] = pre;
  while (qh < qt && ok) {
    unsigned b = g->queue[qh++];
    if (b == def_b) continue;
    const AirBlock *bb = &f->block[b];
    for (unsigned i = bb->start; i < bb->end; ++i) {
      if (f->v[i].op == AIR_VSET && (unsigned)f->v[i].imm == slot) {
        ok = 0;
        break;
      }
    }
    if (!ok) break;
    if (b == 0) { ok = 0; break; }
    for (unsigned e = g->roff[b]; e < g->roff[b + 1]; ++e) {
      unsigned pr = g->from[e];
      if (!g->reachable[pr] || g->queued[pr]) continue;
      g->queued[pr] = 1;
      g->queue[qt++] = pr;
    }
  }
  for (unsigned i = 0; i < qt; ++i) g->queued[g->queue[i]] = 0;
  return ok;
}

static inline unsigned air_ivsr_find_holding_slot(const AirFunction *f,
                                                  const AirFlow *g,
                                                  AirBlockId pre,
                                                  unsigned val_id) {
  if (val_id >= f->nv || !f->nvars) return UINT32_MAX;
  AirBlockId def_b = g->block[val_id];
  if (def_b == AIR_FLOW_NONE || def_b == pre ||
      !air_flow_dominates(g, def_b, pre))
    return UINT32_MAX;
  const AirBlock *bb = &f->block[def_b];
  for (unsigned i = val_id + 1u; i < bb->end; ++i) {
    const AirValue *v = &f->v[i];
    if (v->op != AIR_VSET || v->a != val_id || v->imm >= f->nvars) continue;
    unsigned s = (unsigned)v->imm;
    if (air_int_width(f->vars[s].type) != 64u) continue;
    int overwritten_in_def = 0;
    for (unsigned j = i + 1u; j < bb->end; ++j) {
      if (f->v[j].op == AIR_VSET && (unsigned)f->v[j].imm == s) {
        overwritten_in_def = 1;
        break;
      }
    }
    if (overwritten_in_def) continue;
    if (air_ivsr_slot_unwritten_between(f, g, def_b, pre, s)) return s;
  }
  return UINT32_MAX;
}

/* Check whether a loop-invariant AirValue `val_id` can be materialized at the
 * end of `pre`: either defined directly in `pre`, a pure relocatable/const
 * leaf (IMM, FRAME_ADDR, DATA_ADDR, or VGET of a slot unchanged from def->pre),
 * or held in a dominating AirVar slot unchanged up to `pre`. */
static inline int air_ivsr_can_materialize_val(const AirFunction *f,
                                               const AirFlow *g,
                                               AirBlockId pre,
                                               unsigned val_id) {
  if (val_id >= f->nv) return 0;
  const AirValue *v = &f->v[val_id];
  if (air_int_width(v->type) != 64u) return 0;
  AirBlockId b = g->block[val_id];
  if (b == pre) return 1;
  if (v->op == AIR_IMM && !v->symbol_kind && !v->aux) return 1;
  if (v->op == AIR_FRAME_ADDR || v->op == AIR_DATA_ADDR) return 1;
  if (v->op == AIR_VGET && !v->aux && v->imm < f->nvars) {
    /* Only clone a VGET from an outside block if that slot has a single
     * definition dominating `pre` and zero other writes anywhere. */
    unsigned s = (unsigned)v->imm, nwrites = 0;
    AirBlockId def_b = AIR_FLOW_NONE;
    for (unsigned i = 0; i < f->nv; ++i) {
      if (f->v[i].op == AIR_VSET && (unsigned)f->v[i].imm == s) {
        nwrites++;
        def_b = g->block[i];
      }
    }
    return nwrites == 1u && def_b != AIR_FLOW_NONE &&
           air_flow_dominates(g, def_b, pre);
  }
  return air_ivsr_find_holding_slot(f, g, pre, val_id) != UINT32_MAX;
}

/* Check whether SCEV expression `sid` can be synthesized at the end of `pre`
 * within `AIR_IVSR_MAX_INIT_OPS` instructions. */
static inline int air_ivsr_can_emit_scev(const AirScev *sc,
                                         const AirFunction *f,
                                         const AirLoopInfo *li,
                                         uint32_t lid,
                                         AirBlockId pre,
                                         uint32_t sid,
                                         unsigned *ops,
                                         unsigned depth) {
  if (!sid || depth > 12u || *ops >= AIR_IVSR_MAX_INIT_OPS) return 0;
  const AirScevNode *n = air_scev_node(sc, sid);
  if (!n) return 0;
  switch (n->kind) {
  case AIR_SCEV_CONST:
    (*ops) += 1u;
    return *ops <= AIR_IVSR_MAX_INIT_OPS;
  case AIR_SCEV_INVARIANT:
    if (n->a & AIR_SCEV_INV_SLOT_BIT) {
      unsigned slot = n->a & ~AIR_SCEV_INV_SLOT_BIT;
      if (slot >= f->nvars || sc->slot_writes[slot] != 0 ||
          air_int_width(f->vars[slot].type) != 64u)
        return 0;
      if (!air_ivsr_slot_defined_at(f, li->flow, pre, slot)) return 0;
      (*ops) += 1u;
      return *ops <= AIR_IVSR_MAX_INIT_OPS;
    }
    if (!air_ivsr_can_materialize_val(f, li->flow, pre, n->a)) return 0;
    (*ops) += (li->flow->block[n->a] == pre) ? 0u : 1u;
    return *ops <= AIR_IVSR_MAX_INIT_OPS;
  case AIR_SCEV_ADD:
    if (!air_ivsr_can_emit_scev(sc, f, li, lid, pre, n->a, ops, depth + 1u) ||
        !air_ivsr_can_emit_scev(sc, f, li, lid, pre, n->b, ops, depth + 1u))
      return 0;
    (*ops) += 1u;
    return *ops <= AIR_IVSR_MAX_INIT_OPS;
  case AIR_SCEV_MUL_CONST:
    if (!air_ivsr_can_emit_scev(sc, f, li, lid, pre, n->a, ops, depth + 1u))
      return 0;
    (*ops) += 2u; /* IMM + MUL/SHL */
    return *ops <= AIR_IVSR_MAX_INIT_OPS;
  case AIR_SCEV_MUL_INV:
    if (!air_ivsr_can_emit_scev(sc, f, li, lid, pre, n->a, ops, depth + 1u) ||
        !air_ivsr_can_emit_scev(sc, f, li, lid, pre, n->b, ops, depth + 1u))
      return 0;
    (*ops) += 1u;
    return *ops <= AIR_IVSR_MAX_INIT_OPS;
  default:
    return 0;
  }
}

/* Emit SCEV expression `sid` into `nv[*pos]` at the end of `pre`.
 * `map[]` maps original `f->v[]` indices in `pre` to their new indices in `nv`. */
static inline unsigned air_ivsr_emit_scev(const AirScev *sc,
                                          const AirFunction *f,
                                          const AirFlow *g,
                                          AirBlockId pre,
                                          uint32_t sid,
                                          AirType ty,
                                          int line,
                                          const unsigned *map,
                                          AirValue *nv,
                                          unsigned *pos,
                                          AirVar *vars) {
  const AirScevNode *n = air_scev_node(sc, sid);
  switch (n->kind) {
  case AIR_SCEV_CONST: {
    unsigned id = (*pos)++;
    nv[id] = (AirValue){.op = AIR_IMM, .type = ty, .imm = (uint64_t)n->imm, .line = line};
    return id;
  }
  case AIR_SCEV_INVARIANT:
    if (n->a & AIR_SCEV_INV_SLOT_BIT) {
      unsigned slot = n->a & ~AIR_SCEV_INV_SLOT_BIT;
      unsigned id = (*pos)++;
      nv[id] = (AirValue){.op = AIR_VGET, .type = f->vars[slot].type,
                          .imm = slot, .line = line};
      vars[slot].uses++;
      return id;
    }
    if (g->block[n->a] == pre) return map[n->a];
    {
      AirValue cv = f->v[n->a];
      if (cv.op == AIR_IMM || cv.op == AIR_FRAME_ADDR ||
          cv.op == AIR_DATA_ADDR || cv.op == AIR_VGET) {
        cv.line = line;
        cv.debug_location = 0;
        if (cv.op == AIR_VGET) vars[cv.imm].uses++;
        unsigned id = (*pos)++;
        nv[id] = cv;
        return id;
      }
      unsigned slot = air_ivsr_find_holding_slot(f, g, pre, n->a);
      unsigned id = (*pos)++;
      nv[id] = (AirValue){.op = AIR_VGET, .type = f->vars[slot].type,
                          .imm = slot, .line = line};
      vars[slot].uses++;
      return id;
    }
  case AIR_SCEV_ADD: {
    unsigned a = air_ivsr_emit_scev(sc, f, g, pre, n->a, ty, line, map, nv, pos, vars);
    unsigned b = air_ivsr_emit_scev(sc, f, g, pre, n->b, ty, line, map, nv, pos, vars);
    unsigned id = (*pos)++;
    nv[id] = (AirValue){.op = AIR_ADD, .type = ty, .a = a, .b = b, .line = line};
    return id;
  }
  case AIR_SCEV_MUL_CONST: {
    unsigned a = air_ivsr_emit_scev(sc, f, g, pre, n->a, ty, line, map, nv, pos, vars);
    uint64_t uk = (uint64_t)n->imm;
    if (n->imm > 0 && (uk & (uk - 1u)) == 0) {
      unsigned sh = (unsigned)__builtin_ctzll(uk);
      unsigned im = (*pos)++;
      nv[im] = (AirValue){.op = AIR_IMM, .type = ty, .imm = sh, .line = line};
      unsigned id = (*pos)++;
      nv[id] = (AirValue){.op = AIR_SHL, .type = ty, .a = a, .b = im, .line = line};
      return id;
    }
    unsigned im = (*pos)++;
    nv[im] = (AirValue){.op = AIR_IMM, .type = ty, .imm = uk, .line = line};
    unsigned id = (*pos)++;
    nv[id] = (AirValue){.op = AIR_MUL, .type = ty, .a = a, .b = im, .line = line};
    return id;
  }
  case AIR_SCEV_MUL_INV: {
    unsigned a = air_ivsr_emit_scev(sc, f, g, pre, n->a, ty, line, map, nv, pos, vars);
    unsigned b = air_ivsr_emit_scev(sc, f, g, pre, n->b, ty, line, map, nv, pos, vars);
    unsigned id = (*pos)++;
    nv[id] = (AirValue){.op = AIR_MUL, .type = ty, .a = a, .b = b, .line = line};
    return id;
  }
  default:
    return 0;
  }
}

/* Measure in-loop arithmetic complexity of `val_id` inside block `b` so we
 * only strength-reduce expressions that actually save work and never break
 * cheap 1-instruction SIB addressing `[base + iv * {1,2,4,8}]`. */
typedef struct {
  unsigned ops;
  int has_non_scale_mul;
  int has_mul_or_shl;
  int has_iv_plus_inv;
  int simple_sib;
} AirIvSrCost;

static inline int air_ivsr_is_pow2_scale(int64_t k) {
  return k == 1 || k == 2 || k == 4 || k == 8;
}

static inline void air_ivsr_measure(const AirFunction *f, const AirScev *sc,
                                    uint32_t lid, AirBlockId b, unsigned id,
                                    AirIvSrCost *c, unsigned depth) {
  if (id >= f->nv || depth > 10u) return;
  const AirBlock *bb = &f->block[b];
  if (id < bb->start || id >= bb->end) return;
  const AirValue *v = &f->v[id];
  if (v->op == AIR_IMM || v->op == AIR_VGET || v->op == AIR_ARG ||
      v->op == AIR_FRAME_ADDR || v->op == AIR_DATA_ADDR)
    return;
  if (v->op == AIR_COPY) {
    air_ivsr_measure(f, sc, lid, b, v->a, c, depth + 1u);
    return;
  }
  if (v->op == AIR_MUL) {
    c->ops++;
    c->has_mul_or_shl = 1;
    int64_t k = 0;
    int has_k = 0;
    if (f->v[v->b].op == AIR_IMM && !f->v[v->b].symbol_kind) {
      k = (int64_t)f->v[v->b].imm;
      has_k = 1;
    } else if (f->v[v->a].op == AIR_IMM && !f->v[v->a].symbol_kind) {
      k = (int64_t)f->v[v->a].imm;
      has_k = 1;
    }
    if (!has_k || !air_ivsr_is_pow2_scale(k)) c->has_non_scale_mul = 1;
    air_ivsr_measure(f, sc, lid, b, v->a, c, depth + 1u);
    air_ivsr_measure(f, sc, lid, b, v->b, c, depth + 1u);
    return;
  }
  if (v->op == AIR_SHL) {
    c->ops++;
    c->has_mul_or_shl = 1;
    if (f->v[v->b].op != AIR_IMM || f->v[v->b].symbol_kind ||
        f->v[v->b].imm > 3u)
      c->has_non_scale_mul = 1;
    air_ivsr_measure(f, sc, lid, b, v->a, c, depth + 1u);
    return;
  }
  if (v->op == AIR_ADD || v->op == AIR_SUB) {
    c->ops++;
    uint32_t sa = sc->val_cache[v->a];
    uint32_t sb = sc->val_cache[v->b];
    if (sa && sa < UINT32_MAX - 1u && sb && sb < UINT32_MAX - 1u) {
      int a_rec = sc->nodes[sa].kind == AIR_SCEV_ADD_REC &&
                  sc->nodes[sa].loop_id == lid;
      int b_rec = sc->nodes[sb].kind == AIR_SCEV_ADD_REC &&
                  sc->nodes[sb].loop_id == lid;
      int a_inv = air_scev_is_invariant(sc, lid, sa) &&
                  sc->nodes[sa].kind != AIR_SCEV_CONST;
      int b_inv = air_scev_is_invariant(sc, lid, sb) &&
                  sc->nodes[sb].kind != AIR_SCEV_CONST;
      if ((a_rec && b_inv) || (b_rec && a_inv)) c->has_iv_plus_inv = 1;
    }
    air_ivsr_measure(f, sc, lid, b, v->a, c, depth + 1u);
    air_ivsr_measure(f, sc, lid, b, v->b, c, depth + 1u);
    return;
  }
  if (v->op == AIR_NEG) {
    c->ops++;
    air_ivsr_measure(f, sc, lid, b, v->a, c, depth + 1u);
  }
}

/* Detect trivial `base + iv * {1,2,4,8}` (or `base + (iv << {0..3})`, with
 * optional signed 32-bit displacement and 32->64 SEXT/ZEXT on the IV) that
 * already folds into a single target `[base + idx*scale + disp]` SIB operand. */
static inline int air_ivsr_is_sib_scaled(const AirFunction *f,
                                         const AirBlock *bb,
                                         unsigned idx_id) {
  if (idx_id < bb->start) return 0;
  const AirValue *iv = &f->v[idx_id];
  /* Peel optional `+ imm32` / `- imm32` on the scaled index. */
  if ((iv->op == AIR_ADD || iv->op == AIR_SUB) &&
      iv->a >= bb->start && iv->b >= bb->start) {
    if (f->v[iv->b].op == AIR_IMM && !f->v[iv->b].symbol_kind &&
        (int64_t)f->v[iv->b].imm >= INT32_MIN && (int64_t)f->v[iv->b].imm <= INT32_MAX) {
      idx_id = iv->a;
      iv = &f->v[idx_id];
    } else if (iv->op == AIR_ADD && f->v[iv->a].op == AIR_IMM &&
               !f->v[iv->a].symbol_kind &&
               (int64_t)f->v[iv->a].imm >= INT32_MIN && (int64_t)f->v[iv->a].imm <= INT32_MAX) {
      idx_id = iv->b;
      iv = &f->v[idx_id];
    }
  }
  unsigned raw_idx = UINT32_MAX;
  if (iv->op == AIR_SHL && iv->a >= bb->start && iv->b >= bb->start &&
      f->v[iv->b].op == AIR_IMM && !f->v[iv->b].symbol_kind &&
      f->v[iv->b].imm <= 3u) {
    raw_idx = iv->a;
  } else if (iv->op == AIR_MUL && iv->a >= bb->start && iv->b >= bb->start) {
    if (f->v[iv->b].op == AIR_IMM && !f->v[iv->b].symbol_kind &&
        air_ivsr_is_pow2_scale((int64_t)f->v[iv->b].imm))
      raw_idx = iv->a;
    else if (f->v[iv->a].op == AIR_IMM && !f->v[iv->a].symbol_kind &&
             air_ivsr_is_pow2_scale((int64_t)f->v[iv->a].imm))
      raw_idx = iv->b;
  }
  if (raw_idx == UINT32_MAX || raw_idx < bb->start) return 0;
  const AirValue *rv = &f->v[raw_idx];
  /* Peel SEXT/ZEXT(4) and NSW32 `iv +/- imm` in either order (before or after
   * SEXT-pushdown) so `[base + iv*scale + disp]` stays a single SIB operand. */
  for (unsigned step = 0; step < 3u; ++step) {
    if (rv->op == AIR_COPY && !rv->aux && rv->a >= bb->start) {
      rv = &f->v[rv->a];
    } else if ((rv->op == AIR_SEXT || rv->op == AIR_ZEXT) && rv->aux == 4 &&
               rv->a >= bb->start) {
      rv = &f->v[rv->a];
    } else if ((rv->op == AIR_ADD || rv->op == AIR_SUB) &&
               (air_val_has_nsw32(rv) || air_int_width(rv->type) == 64u) &&
               rv->a >= bb->start && rv->b >= bb->start) {
      if (f->v[rv->b].op == AIR_IMM && !f->v[rv->b].symbol_kind)
        rv = &f->v[rv->a];
      else if (rv->op == AIR_ADD && f->v[rv->a].op == AIR_IMM &&
               !f->v[rv->a].symbol_kind)
        rv = &f->v[rv->b];
      else
        break;
    } else {
      break;
    }
  }
  return rv->op == AIR_VGET;
}

static inline int air_ivsr_is_simple_sib(const AirFunction *f,
                                         const AirBlock *bb,
                                         unsigned id);

static inline int air_ivsr_is_simple_sib_addr(const AirFunction *f,
                                              const AirBlock *bb,
                                              unsigned id) {
  const AirValue *v = &f->v[id];
  if ((v->op == AIR_ADD || v->op == AIR_SUB) &&
      v->a >= bb->start && v->b >= bb->start) {
    /* Peel outer `+ imm32` / `- imm32` displacement on `(base + idx*scale)`. */
    if (f->v[v->b].op == AIR_IMM && !f->v[v->b].symbol_kind &&
        (int64_t)f->v[v->b].imm >= INT32_MIN && (int64_t)f->v[v->b].imm <= INT32_MAX) {
      id = v->a;
      v = &f->v[id];
    } else if (v->op == AIR_ADD && f->v[v->a].op == AIR_IMM &&
               !f->v[v->a].symbol_kind &&
               (int64_t)f->v[v->a].imm >= INT32_MIN && (int64_t)f->v[v->a].imm <= INT32_MAX) {
      id = v->b;
      v = &f->v[id];
    }
  }
  if (v->op != AIR_ADD) return 0;
  for (int side = 0; side < 2; ++side) {
    unsigned base_id = side ? v->b : v->a;
    unsigned idx_id = side ? v->a : v->b;
    if (base_id < bb->start || idx_id < bb->start) continue;
    const AirValue *bv = &f->v[base_id];
    if (bv->op != AIR_VGET && bv->op != AIR_FRAME_ADDR && bv->op != AIR_DATA_ADDR)
      continue;
    if (air_ivsr_is_sib_scaled(f, bb, idx_id)) return 1;
  }
  return 0;
}

static inline int air_ivsr_is_simple_sib(const AirFunction *f,
                                         const AirBlock *bb,
                                         unsigned id) {
  if (air_ivsr_is_simple_sib_addr(f, bb, id)) return 1;
  if (air_ivsr_is_sib_scaled(f, bb, id)) {
    /* Don't strength-reduce `(iv +/- imm) * {1,2,4,8}` when every in-block
     * use feeds a `[base + idx*scale + disp]` SIB addressing mode. */
    int any_use = 0, all_sib = 1;
    for (unsigned j = id + 1u; j < bb->end; ++j) {
      const AirValue *u = &f->v[j];
      int ar = air_arity(u->op);
      if ((ar >= 1 && u->a == id) || (ar >= 2 && u->b == id) || (ar >= 3 && u->c == id)) {
        any_use = 1;
        if (!air_ivsr_is_simple_sib_addr(f, bb, j)) { all_sib = 0; break; }
      }
    }
    if (any_use && all_sib) return 1;
  }
  return 0;
}

/* Mark values transitively live inside block `bb` (used by a side-effecting
 * op, call, VSET, or block exit result) so we never strength-reduce dead ops. */
static inline void air_ivsr_mark_block_live(const AirFunction *f,
                                            const AirBlock *bb,
                                            uint8_t *live) {
  if (air_exit_has_value(bb->exit) && bb->result >= bb->start &&
      bb->result < bb->end)
    live[bb->result] = 1;
  for (unsigned i = bb->end; i-- > bb->start;) {
    const AirValue *v = &f->v[i];
    int root = (air_has_side_effect(v->op) || v->op == AIR_LOAD ||
                v->op == AIR_V128_LOAD || v->op == AIR_SVEC_LOAD ||
                v->op == AIR_SDIV || v->op == AIR_UDIV ||
                v->op == AIR_SMOD || v->op == AIR_UMOD);
    if (root) live[i] = 1;
    if (!live[i]) continue;
    if (v->op == AIR_CALL) {
      const AirCall *c = &f->calls[v->aux];
      if (!c->is_short && v->a >= bb->start && v->a < i) live[v->a] = 1;
      if (c->has_vargc_val && c->vargc_val >= bb->start && c->vargc_val < i)
        live[c->vargc_val] = 1;
      for (unsigned j = 0; j < c->nargs; ++j) {
        unsigned av = f->call_args[c->arg_start + j].val;
        if (av >= bb->start && av < i) live[av] = 1;
      }
    } else {
      int ar = air_arity(v->op);
      if (ar >= 1 && v->a >= bb->start && v->a < i) live[v->a] = 1;
      if (ar >= 2 && v->b >= bb->start && v->b < i) live[v->b] = 1;
      if (ar == 3 && v->c >= bb->start && v->c < i) live[v->c] = 1;
    }
  }
}

/* Check if `id` is dead in block `b` or ONLY used by another instruction that
 * is itself a candidate (so we reduce the outermost live affine expression,
 * e.g. `base + (k + coeff_group - n0) * 4`, and never dead sub-expressions). */
static inline int air_ivsr_subsumed_in_block(const AirFunction *f,
                                             const AirBlock *bb,
                                             unsigned id,
                                             const uint8_t *is_cand,
                                             const uint8_t *live) {
  if (!live[id]) return 1;
  if (air_exit_has_value(bb->exit) && bb->result == id) return 0;
  for (unsigned i = id + 1u; i < bb->end; ++i) {
    if (!live[i]) continue;
    const AirValue *v = &f->v[i];
    int used = 0;
    if (v->op == AIR_CALL) {
      const AirCall *c = &f->calls[v->aux];
      if (!c->is_short && v->a == id) used = 1;
      if (c->has_vargc_val && c->vargc_val == id) used = 1;
      for (unsigned j = 0; j < c->nargs; ++j)
        if (f->call_args[c->arg_start + j].val == id) used = 1;
    } else {
      int ar = air_arity(v->op);
      if ((ar >= 1 && v->a == id) || (ar >= 2 && v->b == id) ||
          (ar == 3 && v->c == id))
        used = 1;
    }
    if (!used) continue;
    if (!is_cand[i]) return 0;
  }
  return 1; /* dead or every live use is subsumed by another candidate */
}

/* Apply strength reduction for one inner loop atomically via an O(nv) rebuild. */
static inline int air_ivsr_apply_loop(AirFunction *f, const AirScev *sc,
                                      const AirFlow *g, AirBlockId pre,
                                      AirBlockId latch,
                                      const AirIvSrGroup *groups,
                                      unsigned ngroups,
                                      const AirIvSrCand *cands,
                                      unsigned ncands) {
  unsigned extra_v = 0;
  for (unsigned gi = 0; gi < ngroups; ++gi)
    extra_v += groups[gi].init_ops + 6u; /* preheader init + VSET + latch VGET/IMM/ADD/VSET */
  for (unsigned ci = 0; ci < ncands; ++ci)
    extra_v += cands[ci].delta ? 3u : 1u; /* VGET [+ IMM + ADD] */
  if (f->nv > AIR_MAX_VALUES - extra_v || f->nvars > AIR_MAX_VALUES - ngroups)
    return 0;

  unsigned new_vcap = f->nv + extra_v + 16u;
  AirValue *nv = (AirValue *)malloc((size_t)new_vcap * sizeof *nv);
  unsigned *map = (unsigned *)malloc((size_t)f->nv * sizeof *map);
  int *cand_idx = (int *)malloc((size_t)f->nv * sizeof *cand_idx);
  AirBlock *nb = (AirBlock *)malloc((size_t)f->nb * sizeof *nb);
  AirVar *nvars = (AirVar *)malloc((size_t)(f->nvars + ngroups) * sizeof *nvars);
  if (!nv || !map || !cand_idx || !nb || !nvars) {
    free(nv); free(map); free(cand_idx); free(nb); free(nvars);
    return 0;
  }
  if (f->nvars) memcpy(nvars, f->vars, (size_t)f->nvars * sizeof *nvars);
  for (unsigned gi = 0; gi < ngroups; ++gi)
    nvars[f->nvars + gi] = (AirVar){.type = groups[gi].type, .uses = 0};
  for (unsigned i = 0; i < f->nv; ++i) cand_idx[i] = -1;
  for (unsigned ci = 0; ci < ncands; ++ci) cand_idx[cands[ci].val_id] = (int)ci;

  unsigned pos = 0;
  for (unsigned k = 0; k < f->nb; ++k) {
    AirBlock b = f->block[k];
    unsigned old_start = b.start, old_end = b.end;
    b.start = pos;
    for (unsigned i = old_start; i < old_end; ++i) {
      int ci = cand_idx[i];
      if (ci >= 0) {
        const AirIvSrCand *cd = &cands[ci];
        unsigned slot = groups[cd->group].new_slot;
        unsigned vg = pos++;
        nv[vg] = (AirValue){.op = AIR_VGET, .type = cd->type,
                            .imm = slot, .line = f->v[i].line};
        nvars[slot].uses++;
        if (cd->delta != 0) {
          unsigned im = pos++;
          nv[im] = (AirValue){.op = AIR_IMM, .type = cd->type,
                              .imm = (uint64_t)cd->delta, .line = f->v[i].line};
          unsigned ad = pos++;
          nv[ad] = (AirValue){.op = AIR_ADD, .type = cd->type,
                              .a = vg, .b = im, .line = f->v[i].line};
          map[i] = ad;
        } else {
          map[i] = vg;
        }
        continue;
      }
      AirValue v = f->v[i];
      int ar = air_arity(v.op);
      if (ar >= 1 || (v.op == AIR_CALL && !f->calls[v.aux].is_short))
        v.a = map[v.a];
      if (ar >= 2) v.b = map[v.b];
      if (ar == 3) v.c = map[v.c];
      map[i] = pos;
      nv[pos++] = v;
    }

    if (k == pre) {
      int pline = b.line;
      for (unsigned gi = 0; gi < ngroups; ++gi) {
        const AirIvSrGroup *gr = &groups[gi];
        unsigned init_v = 0;
        if (gr->base_key) {
          init_v = air_ivsr_emit_scev(sc, f, g, pre, gr->base_key, gr->type,
                                      pline, map, nv, &pos, nvars);
          if (gr->base_off != 0) {
            unsigned im = pos++;
            nv[im] = (AirValue){.op = AIR_IMM, .type = gr->type,
                                .imm = (uint64_t)gr->base_off, .line = pline};
            unsigned ad = pos++;
            nv[ad] = (AirValue){.op = AIR_ADD, .type = gr->type,
                                .a = init_v, .b = im, .line = pline};
            init_v = ad;
          }
        } else {
          init_v = pos++;
          nv[init_v] = (AirValue){.op = AIR_IMM, .type = gr->type,
                                  .imm = (uint64_t)gr->base_off, .line = pline};
        }
        nv[pos++] = (AirValue){.op = AIR_VSET, .type = gr->type,
                               .a = init_v, .imm = gr->new_slot, .line = pline};
        nvars[gr->new_slot].uses++;
      }
    }

    if (k == latch) {
      int lline = b.line;
      for (unsigned gi = 0; gi < ngroups; ++gi) {
        const AirIvSrGroup *gr = &groups[gi];
        unsigned vg = pos++;
        nv[vg] = (AirValue){.op = AIR_VGET, .type = gr->type,
                            .imm = gr->new_slot, .line = lline};
        unsigned im = pos++;
        nv[im] = (AirValue){.op = AIR_IMM, .type = gr->type,
                            .imm = (uint64_t)gr->step, .line = lline};
        unsigned ad = pos++;
        nv[ad] = (AirValue){.op = AIR_ADD, .type = gr->type,
                            .a = vg, .b = im, .line = lline};
        nv[pos++] = (AirValue){.op = AIR_VSET, .type = gr->type,
                               .a = ad, .imm = gr->new_slot, .line = lline};
        nvars[gr->new_slot].uses += 2u;
      }
    }

    b.end = pos;
    if (air_exit_has_value(b.exit)) b.result = map[b.result];
    nb[k] = b;
  }

  AirFunction trial = *f;
  trial.v = nv;
  trial.nv = pos;
  trial.vcap = new_vcap;
  trial.block = nb;
  trial.vars = nvars;
  trial.nvars = f->nvars + ngroups;
  trial.varcap = f->nvars + ngroups;
  AirCall *ncalls = NULL;
  AirCallArg *ncall_args = NULL;
  if (f->ncalls) {
    ncalls = (AirCall *)malloc((size_t)f->ncalls * sizeof *ncalls);
    if (!ncalls) goto fail;
    memcpy(ncalls, f->calls, (size_t)f->ncalls * sizeof *ncalls);
    for (unsigned j = 0; j < f->ncalls; ++j)
      if (ncalls[j].has_vargc_val) ncalls[j].vargc_val = map[ncalls[j].vargc_val];
    trial.calls = ncalls;
  }
  if (f->ncall_args) {
    ncall_args = (AirCallArg *)malloc((size_t)f->ncall_args * sizeof *ncall_args);
    if (!ncall_args) goto fail;
    memcpy(ncall_args, f->call_args, (size_t)f->ncall_args * sizeof *ncall_args);
    for (unsigned j = 0; j < f->ncall_args; ++j)
      if (ncall_args[j].val < f->nv) ncall_args[j].val = map[ncall_args[j].val];
    trial.call_args = ncall_args;
  }
  if (!trial.skip_verify && !air_valid(&trial)) goto fail;

  /* Commit atomically into caller-owned heap arrays. */
  free(f->v);
  f->v = nv;
  f->nv = pos;
  f->vcap = new_vcap;
  memcpy(f->block, nb, (size_t)f->nb * sizeof *nb);
  free(nb);
  free(f->vars);
  f->vars = nvars;
  f->nvars += ngroups;
  f->varcap = f->nvars;
  if (ncalls) {
    memcpy(f->calls, ncalls, (size_t)f->ncalls * sizeof *ncalls);
    free(ncalls);
  }
  if (ncall_args) {
    memcpy(f->call_args, ncall_args, (size_t)f->ncall_args * sizeof *ncall_args);
    free(ncall_args);
  }
  free(map);
  free(cand_idx);
  return 1;

fail:
  free(ncalls);
  free(ncall_args);
  free(nv);
  free(map);
  free(cand_idx);
  free(nb);
  free(nvars);
  return 0;
}

/* Run target-independent IV strength reduction on `f`.
 * Requires caller-owned heap storage (`f->vcap > 0`, `f->bcap > 0`, and
 * `f->varcap > 0` when `f->nvars > 0`). Returns 1 if any loop was transformed. */
static inline int air_iv_sr_borrowed(AirFunction *f,
                                     AirFlow *borrowed_g,
                                     const AirLoopInfo *borrowed_li,
                                     AirIvSrStats *stats) {
  if (stats) *stats = (AirIvSrStats){0};
  if (!f || !f->v || !f->block || !f->vcap || !f->bcap ||
      (f->nvars && !f->varcap) || f->nb < 2 || f->nb > AIR_IVSR_MAX_BLOCKS ||
      f->nv > AIR_IVSR_MAX_VALUES || f->nvars >= AIR_IVSR_MAX_VARS ||
      f->x64_debug || f->x64_cfi || f->block_counts || f->branch_prob ||
      f->cir_hazard_certs || f->nasms || f->npins || f->has_setjmp ||
      f->x64_gnu_setjmp || f->is_vararg || f->x64_place_raw || f->bc_fail_fn ||
      f->e2k_blocks)
    return 0;
  static int disabled = -1;
  if (disabled < 0) {
    const char *e = getenv("AIR_NO_IV_SR");
    disabled = (e && *e && strcmp(e, "0")) ? 1 : 0;
  }
  if (disabled) return 0;

  if (!borrowed_g || !borrowed_li) {
    int has_back = 0;
    for (unsigned k = 0; k < f->nb; ++k) {
      if (f->block[k].exit == AIR_JMPI) return 0;
      if (air_block_has_backedge(&f->block[k], k)) has_back = 1;
    }
    if (!has_back) return 0;
  } else {
    if (!borrowed_li->nloops) return 0;
    for (unsigned k = 0; k < f->nb; ++k)
      if (f->block[k].exit == AIR_JMPI) return 0;
  }

  AirIvSrStats total = {0};
  for (unsigned round = 0; round < 4u; ++round) {
    AirFlow g_local = {0};
    AirLoopInfo li_local = {0};
    AirScev sc = {0};
    int sc_init = 0;
    int use_borrowed = (round == 0 && borrowed_g && borrowed_li &&
                        borrowed_g->n == f->nb && borrowed_li->nb == f->nb);
    AirFlow *gp = use_borrowed ? borrowed_g : &g_local;
    const AirLoopInfo *lip = use_borrowed ? borrowed_li : &li_local;
    if (!use_borrowed) {
      if (!air_flow_build(f, &g_local, NULL, 0) || !air_flow_index(&g_local) ||
          !air_loop_info_build(f, &g_local, &li_local) || !li_local.nloops) {
        air_loop_info_free(&li_local);
        air_flow_free(&g_local);
        break;
      }
    } else if (!lip->nloops) {
      break;
    }

    int changed = 0;
    uint8_t *is_cand = NULL, *live = NULL;

    /* Process innermost natural loops first. */
    for (uint32_t lid = lip->nloops; lid-- > 0 && !changed;) {
      const AirLoop *lp = &lip->loops[lid];
      if (lp->first_child != AIR_FLOW_NONE || lp->irreducible ||
          !lp->single_latch || lp->preheader == AIR_FLOW_NONE ||
          lp->pre_edge == AIR_FLOW_NONE ||
          (!lp->preheader_dedicated && lip->block_depth[lp->preheader] != 0) ||
          lp->block_cnt > AIR_IVSR_MAX_LOOP_BLOCKS)
        continue;
      AirBlockId pre = lp->preheader;
      AirBlockId latch = lip->latches[lp->latch_off];
      if (pre >= f->nb || latch >= f->nb) continue;

      /* Estimate loop register pressure: count distinct AirVars used and calls. */
      int has_call = 0;
      uint8_t var_seen[AIR_IVSR_MAX_VARS] = {0};
      unsigned n_loop_vars = 0;
      for (uint32_t bi = 0; bi < lp->block_cnt; ++bi) {
        const AirBlock *bb = &f->block[lip->blocks[lp->block_off + bi]];
        for (unsigned i = bb->start; i < bb->end; ++i) {
          const AirValue *v = &f->v[i];
          if (v->op == AIR_CALL || v->op == AIR_BOUNDS_CHECK || v->op == AIR_MEMCHR)
            has_call = 1;
          if ((v->op == AIR_VGET || v->op == AIR_VSET) &&
              v->imm < f->nvars && v->imm < AIR_IVSR_MAX_VARS && !var_seen[v->imm]) {
            var_seen[v->imm] = 1;
            n_loop_vars++;
          }
        }
      }
      unsigned max_groups = 0;
      if (has_call) max_groups = (n_loop_vars <= 3u) ? 1u : 0u;
      else if (n_loop_vars < 7u) max_groups = 7u - n_loop_vars;
      if (max_groups > AIR_IVSR_MAX_GROUPS) max_groups = AIR_IVSR_MAX_GROUPS;
      if (!max_groups) continue;

      /* Lazily initialize AirScev and scratch only when an eligible loop exists. */
      if (!sc_init) {
        if (!air_scev_init_air(&sc, f, lip)) break;
        is_cand = (uint8_t *)calloc(f->nv, 1);
        live = (uint8_t *)calloc(f->nv, 1);
        if (!is_cand || !live) break;
        sc_init = 1;
      }

      /* Discover profitable affine ADD_REC candidates in the loop. */
      AirIvSrCand raw[AIR_IVSR_MAX_REPLACES];
      unsigned nraw = 0;
      for (uint32_t bi = 0; bi < lp->block_cnt; ++bi) {
        AirBlockId b = lip->blocks[lp->block_off + bi];
        const AirBlock *bb = &f->block[b];
        air_ivsr_mark_block_live(f, bb, live);
        for (unsigned i = bb->start; i < bb->end; ++i) {
          if (!live[i]) continue;
          const AirValue *v = &f->v[i];
          if (v->aux || v->symbol_kind ||
              (v->type != AIR_I64 && v->type != AIR_U64))
            continue;
          if (v->op != AIR_MUL && v->op != AIR_SHL &&
              v->op != AIR_ADD && v->op != AIR_SUB)
            continue;
          uint32_t sid = air_scev_get(&sc, lid, i);
          if (!sid) continue;
          const AirScevNode *sn = air_scev_node(&sc, sid);
          if (!sn || sn->kind != AIR_SCEV_ADD_REC || sn->loop_id != lid)
            continue;
          /* Exact 64-bit modular arithmetic or proven NSW/NUW only. */
          if (sn->width_bits != 64u) continue;
          if ((sn->flags & (AIR_SCEV_SEXT32 | AIR_SCEV_ZEXT32)) &&
              !(sn->flags & (AIR_SCEV_NSW | AIR_SCEV_NUW)))
            continue;
          const AirScevNode *step_n = air_scev_node(&sc, sn->b);
          if (!step_n || step_n->kind != AIR_SCEV_CONST || !step_n->imm)
            continue;
          /* Never replace the primary IV update itself feeding a VSET. */
          int feeds_iv_vset = 0;
          for (unsigned j = i + 1u; j < bb->end; ++j) {
            if (f->v[j].op == AIR_VSET && f->v[j].a == i &&
                f->v[j].imm < f->nvars && sc.slot_writes[f->v[j].imm] == 1u) {
              feeds_iv_vset = 1;
              break;
            }
          }
          if (feeds_iv_vset) continue;

          AirIvSrCost cost = {0};
          air_ivsr_measure(f, &sc, lid, b, i, &cost, 0);
          cost.simple_sib = air_ivsr_is_simple_sib(f, bb, i);
          int profitable = 0;
          if (cost.has_non_scale_mul) profitable = 1;
          else if (cost.has_mul_or_shl && cost.ops >= 2u && !cost.simple_sib)
            profitable = 1;
          else if (cost.has_iv_plus_inv && cost.ops >= 3u && !cost.simple_sib)
            profitable = 1;
          if (!profitable) continue;

          uint32_t base_key = 0;
          int64_t const_off = 0;
          air_scev_split_const_offset(&sc, sn->a, &base_key, &const_off, 0);
          unsigned init_ops = 0;
          if (base_key && !air_ivsr_can_emit_scev(&sc, f, lip, lid, pre,
                                                  base_key, &init_ops, 0))
            continue;
          if (nraw < AIR_IVSR_MAX_REPLACES) {
            is_cand[i] = 1;
            raw[nraw++] = (AirIvSrCand){
                .val_id = i,
                .block = b,
                .type = v->type,
                .base_key = base_key,
                .const_off = const_off,
                .step = step_n->imm};
          }
        }
      }
      if (!nraw) continue;

      /* Keep outermost non-subsumed candidates and group by (base_key, step). */
      AirIvSrCand kept[AIR_IVSR_MAX_REPLACES];
      AirIvSrGroup groups[AIR_IVSR_MAX_GROUPS];
      unsigned nkept = 0, ngroups = 0;
      for (unsigned r = 0; r < nraw; ++r) {
        if (air_ivsr_subsumed_in_block(f, &f->block[raw[r].block],
                                       raw[r].val_id, is_cand, live))
          continue;
        unsigned gi = ngroups;
        for (unsigned j = 0; j < ngroups; ++j) {
          if (groups[j].base_key == raw[r].base_key &&
              groups[j].step == raw[r].step &&
              groups[j].type == raw[r].type) {
            int64_t delta = (int64_t)((uint64_t)raw[r].const_off -
                                      (uint64_t)groups[j].base_off);
            if (delta >= INT32_MIN && delta <= INT32_MAX) {
              gi = j;
              break;
            }
          }
        }
        if (gi == ngroups) {
          if (ngroups >= max_groups) continue;
          unsigned init_ops = 0;
          if (raw[r].base_key &&
              !air_ivsr_can_emit_scev(&sc, f, lip, lid, pre,
                                      raw[r].base_key, &init_ops, 0))
            continue;
          groups[ngroups] = (AirIvSrGroup){
              .base_key = raw[r].base_key,
              .base_off = raw[r].const_off,
              .step = raw[r].step,
              .type = raw[r].type,
              .init_ops = init_ops + (raw[r].const_off ? 2u : 0u),
              .new_slot = f->nvars + ngroups,
              .nuses = 0};
          ngroups++;
        }
        AirIvSrCand c = raw[r];
        c.group = gi;
        c.delta = (int64_t)((uint64_t)c.const_off - (uint64_t)groups[gi].base_off);
        groups[gi].nuses++;
        kept[nkept++] = c;
      }
      /* Clear is_cand marks for this loop before moving on. */
      for (unsigned r = 0; r < nraw; ++r) is_cand[raw[r].val_id] = 0;
      if (!nkept || !ngroups) continue;

      if (air_ivsr_apply_loop(f, &sc, gp, pre, latch, groups, ngroups,
                              kept, nkept)) {
        total.loops_transformed++;
        total.derived_ivs += ngroups;
        total.expressions_replaced += nkept;
        changed = 1;
      }
    }

    free(is_cand);
    free(live);
    if (sc_init) air_scev_free(&sc);
    if (!use_borrowed) {
      air_loop_info_free(&li_local);
      air_flow_free(&g_local);
    }
    if (!changed) break;
  }

  if (stats) *stats = total;
  if (total.loops_transformed && getenv("AIR_IV_SR_TRACE"))
    fprintf(stderr, "iv-sr loops=%u derived_ivs=%u replaced=%u nv=%u nb=%u\n",
            total.loops_transformed, total.derived_ivs,
            total.expressions_replaced, f->nv, f->nb);
  return total.loops_transformed != 0;
}

static inline int air_iv_sr(AirFunction *f, AirIvSrStats *stats) {
  return air_iv_sr_borrowed(f, NULL, NULL, stats);
}
