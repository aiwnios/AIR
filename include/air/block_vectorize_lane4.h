/* Target-independent 4-lane parallel integer accumulator vectorizer powered by
 * shared AirLoopInfo (block_loop_info.h) and register-SSA AIR_SVEC ops.
 *
 * Recognizes counted or pointer-stepping read-only natural loops updating 4
 * independent u32 or u64 scalar AirVar accumulators with isomorphic lane-wise
 * arithmetic over 4 contiguous loads (e.g. XXH32 / XXH64 / XXH3 stripe loops):
 *   v0 = rotl(v0 + p[i*4 + 0] * P2, R) * P1;
 *   v1 = rotl(v1 + p[i*4 + 1] * P2, R) * P1;
 *   v2 = rotl(v2 + p[i*4 + 2] * P2, R) * P1;
 *   v3 = rotl(v3 + p[i*4 + 3] * P2, R) * P1;
 *
 * Emits 100% register-SSA AIR_SVEC vectors (zero *_MEM vector opcodes):
 *   - 4x u32 -> 1x 16B AIR_SVEC (x86-64 SSE2/AVX2 XMM, AArch64 NEON Q)
 *   - 4x u64 -> 1x 32B AIR_SVEC (x86-64 AVX2 YMM) or 2x 16B AIR_SVEC (SSE2/NEON)
 * Packs acc[0..3] in a 1-block preheader, runs the loop entirely in SIMD
 * registers, and unpacks acc[0..3] in a 1-block exit trampoline. */
#pragma once

#include <limits.h>
#include <stdlib.h>
#include <string.h>

enum {
  AIR_L4_MAX_NODES = 32,
  AIR_L4_MAX_CONSTS = 8,
  AIR_L4_MAX_INVS = 4
};

typedef enum {
  AIR_L4_ACC = 0,
  AIR_L4_LOAD,
  AIR_L4_CONST,
  AIR_L4_INV,
  AIR_L4_BIN,
  AIR_L4_SHL,
  AIR_L4_SHR,
  AIR_L4_ROTL
} AirL4Kind;

typedef struct {
  AirL4Kind kind;
  int lane_op;      /* AirVecLaneOp for BIN */
  unsigned a, b;    /* child node indices (or const/inv index, or load group) */
  unsigned imm;     /* shift/rotate count for SHL/SHR/ROTL */
} AirL4Node;

typedef struct {
  int has_base;
  unsigned base_root;  /* normalized root SSA id or (0x80000000 | vget_slot) */
  unsigned iv_slot;    /* UINT_MAX if none */
  int64_t iv_scale;    /* byte stride per unit of iv_slot */
  int64_t byte_off;    /* constant byte offset */
} AirL4Addr;

typedef struct {
  uint32_t lid;
  unsigned head, body, pre, exit_src, exit_dst;
  unsigned width;       /* 4 (u32) or 8 (u64) */
  unsigned vec_bytes;   /* 16 or 32 */
  unsigned nvecs;       /* 1 or 2 */
  unsigned acc_slot[4];
  unsigned acc_vset[4];
  unsigned last_vset;
  unsigned load_addr0[4]; /* up to 4 distinct load groups: address id of lane 0 */
  unsigned load_addr2[4]; /* address id of lane 2 (used when nvecs == 2) */
  unsigned dead_loads[16];
  unsigned ndead_loads;
  unsigned nloads;
  uint64_t consts[AIR_L4_MAX_CONSTS];
  unsigned nconsts;
  unsigned inv_slots[AIR_L4_MAX_INVS];
  unsigned ninvs;
  AirL4Node nodes[AIR_L4_MAX_NODES];
  unsigned nnodes;
  unsigned root_node;
  unsigned nops;
} AirL4Plan;

static inline unsigned air_l4_peel(const AirFunction *f, const AirBlock *bb,
                                   unsigned id, unsigned width) {
  for (unsigned d = 0; d < 12u && id >= bb->start && id < bb->end; ++d) {
    const AirValue *v = &f->v[id];
    if (v->op == AIR_COPY && !v->aux && !v->symbol_kind) {
      id = v->a;
      continue;
    }
    if (width == 4u && v->op == AIR_ZEXT && v->aux == 4 && !v->symbol_kind) {
      id = v->a;
      continue;
    }
    if (v->op == AIR_VGET && !v->aux) {
      unsigned slot = (unsigned)v->imm;
      unsigned found_def = UINT_MAX;
      for (unsigned j = id; j-- > bb->start;) {
        if (f->v[j].op == AIR_VSET && (unsigned)f->v[j].imm == slot) {
          found_def = f->v[j].a;
          break;
        }
      }
      if (found_def != UINT_MAX) {
        id = found_def;
        continue;
      }
    }
    break;
  }
  return id;
}

static inline int air_l4_imm_rec(const AirFunction *f, const AirBlock *bb,
                                 unsigned id, uint64_t *out, unsigned depth) {
  if (depth > 6u) return 0;
  id = air_l4_peel(f, bb, id, 8u);
  if (id < bb->start || id >= bb->end) return 0;
  const AirValue *v = &f->v[id];
  if (v->op == AIR_IMM && !v->symbol_kind && !v->aux) {
    *out = v->imm;
    return 1;
  }
  if ((v->op == AIR_SEXT || v->op == AIR_ZEXT) && !v->symbol_kind &&
      (v->aux == 1 || v->aux == 2 || v->aux == 4)) {
    uint64_t x = 0;
    if (!air_l4_imm_rec(f, bb, v->a, &x, depth + 1u)) return 0;
    unsigned bits = (unsigned)v->aux * 8u;
    uint64_t mask = (UINT64_C(1) << bits) - 1u;
    x &= mask;
    if (v->op == AIR_SEXT && (x & (UINT64_C(1) << (bits - 1u)))) x |= ~mask;
    *out = x;
    return 1;
  }
  if ((v->op == AIR_ADD || v->op == AIR_SUB || v->op == AIR_MUL) &&
      !v->symbol_kind) {
    uint64_t a = 0, b = 0;
    if (!air_l4_imm_rec(f, bb, v->a, &a, depth + 1u) ||
        !air_l4_imm_rec(f, bb, v->b, &b, depth + 1u))
      return 0;
    *out = (v->op == AIR_ADD) ? (a + b) : (v->op == AIR_SUB) ? (a - b) : (a * b);
    return 1;
  }
  return 0;
}

static inline int air_l4_imm(const AirFunction *f, const AirBlock *bb,
                             unsigned id, uint64_t *out) {
  return air_l4_imm_rec(f, bb, id, out, 0);
}

/* Decompose a linear address `base + iv * scale + byte_off` inside `bb`. */
static inline int air_l4_norm_addr(const AirFunction *f, const AirBlock *bb,
                                   unsigned id, unsigned iv_slot,
                                   AirL4Addr *out, unsigned depth) {
  if (depth > 8u || id < bb->start || id >= bb->end) return 0;
  const AirValue *v = &f->v[id];
  if (v->op == AIR_COPY ||
      ((v->op == AIR_SEXT || v->op == AIR_ZEXT) && v->aux == 4))
    return air_l4_norm_addr(f, bb, v->a, iv_slot, out, depth + 1u);
  if (v->op == AIR_IMM && !v->symbol_kind && !v->aux) {
    *out = (AirL4Addr){0, 0, UINT_MAX, 0, (int64_t)v->imm};
    return 1;
  }
  if (v->op == AIR_VGET && !v->aux) {
    if ((unsigned)v->imm == iv_slot) {
      *out = (AirL4Addr){0, 0, iv_slot, 1, 0};
      return 1;
    }
    *out = (AirL4Addr){1, 0x80000000u | (unsigned)v->imm, UINT_MAX, 0, 0};
    return 1;
  }
  if (v->op == AIR_ARG || v->op == AIR_FRAME_ADDR || v->op == AIR_DATA_ADDR) {
    *out = (AirL4Addr){1, id, UINT_MAX, 0, 0};
    return 1;
  }
  if (v->op == AIR_ADD || v->op == AIR_SUB) {
    AirL4Addr la, lb;
    if (!air_l4_norm_addr(f, bb, v->a, iv_slot, &la, depth + 1u) ||
        !air_l4_norm_addr(f, bb, v->b, iv_slot, &lb, depth + 1u))
      return 0;
    if (v->op == AIR_SUB) {
      if (lb.has_base) return 0;
      lb.iv_scale = -lb.iv_scale;
      lb.byte_off = -lb.byte_off;
    }
    if (la.has_base && lb.has_base) return 0;
    if (la.iv_slot != UINT_MAX && lb.iv_slot != UINT_MAX && la.iv_slot != lb.iv_slot)
      return 0;
    out->has_base = la.has_base || lb.has_base;
    out->base_root = la.has_base ? la.base_root : lb.base_root;
    out->iv_slot = (la.iv_slot != UINT_MAX) ? la.iv_slot : lb.iv_slot;
    out->iv_scale = la.iv_scale + lb.iv_scale;
    out->byte_off = la.byte_off + lb.byte_off;
    return 1;
  }
  if (v->op == AIR_SHL || v->op == AIR_MUL) {
    uint64_t k = 0;
    unsigned inner = UINT_MAX;
    if (v->op == AIR_SHL) {
      if (!air_l4_imm(f, bb, v->b, &k) || k > 12u) return 0;
      k = UINT64_C(1) << k;
      inner = v->a;
    } else if (air_l4_imm(f, bb, v->b, &k)) {
      inner = v->a;
    } else if (air_l4_imm(f, bb, v->a, &k)) {
      inner = v->b;
    } else {
      return 0;
    }
    AirL4Addr la;
    if (!air_l4_norm_addr(f, bb, inner, iv_slot, &la, depth + 1u) || la.has_base)
      return 0;
    la.iv_scale *= (int64_t)k;
    la.byte_off *= (int64_t)k;
    *out = la;
    return 1;
  }
  return 0;
}

static inline int air_l4_slot_defined_at(const AirFunction *f, const AirFlow *g,
                                         AirBlockId pre, unsigned slot) {
  if (slot >= f->nvars || pre >= f->nb || pre >= g->n) return 0;
  int ok = 1;
  unsigned qh = 0, qt = 0;
  g->queued[pre] = 1;
  g->queue[qt++] = pre;
  while (qh < qt && ok) {
    unsigned b = g->queue[qh++];
    const AirBlock *bb = &f->block[b];
    int def = 0;
    for (unsigned i = bb->start; i < bb->end; ++i)
      if (f->v[i].op == AIR_VSET && (unsigned)f->v[i].imm == slot) { def = 1; break; }
    if (def) continue;
    if (b == 0) { ok = 0; break; }
    int any = 0;
    for (unsigned e = g->roff[b]; e < g->roff[b + 1]; ++e) {
      unsigned pr = g->from[e];
      if (!g->reachable[pr]) continue;
      any = 1;
      if (!g->queued[pr]) { g->queued[pr] = 1; g->queue[qt++] = pr; }
    }
    if (!any) ok = 0;
  }
  for (unsigned i = 0; i < qt; ++i) g->queued[g->queue[i]] = 0;
  return ok;
}

/* Match (x << r) | (x >> (W - r)) or AIR_X64_ROR_IMM on a single lane. */
static inline int air_l4_match_rotl_one(const AirFunction *f, const AirBlock *bb,
                                        unsigned id, unsigned width,
                                        unsigned *inner_out, unsigned *rot_out) {
  id = air_l4_peel(f, bb, id, width);
  if (id < bb->start || id >= bb->end) return 0;
  const AirValue *v = &f->v[id];
  unsigned W = width * 8u;
  if (v->op == AIR_X64_ROR_IMM) {
    unsigned rw = (unsigned)v->aux >> 8;
    unsigned rc = (unsigned)v->aux & 0xffu;
    if (rw == W && rc >= 1u && rc < W) {
      *inner_out = v->a;
      *rot_out = W - rc;
      return 1;
    }
    return 0;
  }
  if (v->op == AIR_OR || v->op == AIR_ADD || v->op == AIR_XOR) {
    unsigned la = air_l4_peel(f, bb, v->a, width);
    unsigned lb = air_l4_peel(f, bb, v->b, width);
    if (la < bb->start || la >= bb->end || lb < bb->start || lb >= bb->end)
      return 0;
    const AirValue *va = &f->v[la], *vb = &f->v[lb];
    const AirValue *shl = NULL, *shr = NULL;
    if (va->op == AIR_SHL && vb->op == AIR_SHR) { shl = va; shr = vb; }
    else if (vb->op == AIR_SHL && va->op == AIR_SHR) { shl = vb; shr = va; }
    else return 0;
    uint64_t r1 = 0, r2 = 0;
    if (!air_l4_imm(f, bb, shl->b, &r1) || !air_l4_imm(f, bb, shr->b, &r2))
      return 0;
    if (r1 < 1u || r1 >= W || r1 + r2 != W) return 0;
    unsigned xa = air_l4_peel(f, bb, shl->a, width);
    unsigned xb = air_l4_peel(f, bb, shr->a, width);
    if (xa != xb) {
      if (xa >= bb->start && xa < bb->end && xb >= bb->start && xb < bb->end &&
          f->v[xa].op == AIR_VGET && f->v[xb].op == AIR_VGET &&
          f->v[xa].imm == f->v[xb].imm) {
        unsigned lo = xa < xb ? xa : xb, hi = xa < xb ? xb : xa;
        int clob = 0;
        for (unsigned j = lo + 1u; j < hi; ++j)
          if (f->v[j].op == AIR_VSET && f->v[j].imm == f->v[xa].imm)
            { clob = 1; break; }
        if (clob) return 0;
      } else {
        return 0;
      }
    }
    *inner_out = xa;
    *rot_out = (unsigned)r1;
    return 1;
  }
  return 0;
}

static inline int air_l4_emit_node(AirL4Plan *p, AirL4Node n, unsigned *out) {
  if (p->nnodes >= AIR_L4_MAX_NODES) return 0;
  *out = p->nnodes;
  p->nodes[p->nnodes++] = n;
  return 1;
}

static inline int air_l4_match_tree(const AirFunction *f, const AirFlow *g,
                                    const AirBlock *bb, unsigned iv_slot,
                                    const uint8_t *slot_written,
                                    AirL4Plan *p, const unsigned ids_in[4],
                                    unsigned *node_out, unsigned depth) {
  if (depth > 14u) return 0;
  unsigned ids[4];
  for (unsigned k = 0; k < 4u; ++k) {
    ids[k] = air_l4_peel(f, bb, ids_in[k], p->width);
    if (ids[k] < bb->start || ids[k] >= bb->end) return 0;
  }
  const AirValue *v0 = &f->v[ids[0]];

  /* 1. Accumulator leaf: VGET(acc[0..3]). */
  int is_acc = 1;
  for (unsigned k = 0; k < 4u; ++k)
    if (f->v[ids[k]].op != AIR_VGET || f->v[ids[k]].imm != p->acc_slot[k])
      { is_acc = 0; break; }
  if (is_acc)
    return air_l4_emit_node(p, (AirL4Node){.kind = AIR_L4_ACC}, node_out);

  /* 2. Constant leaf: identical AIR_IMM across all 4 lanes. */
  uint64_t imm0 = 0;
  if (air_l4_imm(f, bb, ids[0], &imm0)) {
    uint64_t mask = (p->width == 4u) ? UINT32_MAX : UINT64_MAX;
    uint64_t cval = imm0 & mask;
    for (unsigned k = 1u; k < 4u; ++k) {
      uint64_t ik = 0;
      if (!air_l4_imm(f, bb, ids[k], &ik) || (ik & mask) != cval) return 0;
    }
    unsigned ci = p->nconsts;
    for (unsigned j = 0; j < p->nconsts; ++j)
      if (p->consts[j] == cval) { ci = j; break; }
    if (ci == p->nconsts) {
      if (p->nconsts >= AIR_L4_MAX_CONSTS) return 0;
      p->consts[p->nconsts++] = cval;
    }
    return air_l4_emit_node(p, (AirL4Node){.kind = AIR_L4_CONST, .a = ci}, node_out);
  }

  /* 3. Loop-invariant scalar VGET leaf (identical slot across all 4 lanes). */
  if (v0->op == AIR_VGET && !v0->aux && v0->imm < f->nvars &&
      !slot_written[v0->imm]) {
    unsigned s = (unsigned)v0->imm;
    for (unsigned k = 1u; k < 4u; ++k)
      if (f->v[ids[k]].op != AIR_VGET || (unsigned)f->v[ids[k]].imm != s)
        return 0;
    if (air_int_width(f->vars[s].type) != 64u ||
        !air_l4_slot_defined_at(f, g, p->pre, s))
      return 0;
    unsigned ii = p->ninvs;
    for (unsigned j = 0; j < p->ninvs; ++j)
      if (p->inv_slots[j] == s) { ii = j; break; }
    if (ii == p->ninvs) {
      if (p->ninvs >= AIR_L4_MAX_INVS) return 0;
      p->inv_slots[p->ninvs++] = s;
    }
    return air_l4_emit_node(p, (AirL4Node){.kind = AIR_L4_INV, .a = ii}, node_out);
  }

  /* 4. Contiguous 4-lane memory load: p[i*4 + 0..3] or p[0..3]. */
  if (v0->op == AIR_LOAD && (unsigned)v0->aux == p->width &&
      !air_mem_is_volatile(v0) && !air_mem_has_unknown_mode(v0)) {
    AirL4Addr a0;
    if (!air_l4_norm_addr(f, bb, v0->a, iv_slot, &a0, 0)) return 0;
    for (unsigned k = 1u; k < 4u; ++k) {
      const AirValue *vk = &f->v[ids[k]];
      if (vk->op != AIR_LOAD || (unsigned)vk->aux != p->width ||
          air_mem_is_volatile(vk) || air_mem_has_unknown_mode(vk))
        return 0;
      AirL4Addr ak;
      if (!air_l4_norm_addr(f, bb, vk->a, iv_slot, &ak, 0)) return 0;
      if (ak.has_base != a0.has_base || ak.base_root != a0.base_root ||
          ak.iv_slot != a0.iv_slot || ak.iv_scale != a0.iv_scale ||
          ak.byte_off != a0.byte_off + (int64_t)k * (int64_t)p->width)
        return 0;
    }
    unsigned li_idx = p->nloads;
    for (unsigned j = 0; j < p->nloads; ++j)
      if (p->load_addr0[j] == v0->a) { li_idx = j; break; }
    if (li_idx == p->nloads) {
      if (p->nloads >= 4u) return 0;
      p->load_addr0[p->nloads] = v0->a;
      p->load_addr2[p->nloads] = f->v[ids[2]].a;
      for (unsigned k = 0; k < 4u && p->ndead_loads < 16u; ++k)
        p->dead_loads[p->ndead_loads++] = ids[k];
      p->nloads++;
    }
    return air_l4_emit_node(p, (AirL4Node){.kind = AIR_L4_LOAD, .a = li_idx}, node_out);
  }

  /* 5. Rotate-left idiom: AIR_X64_ROR_IMM or (x << r) | (x >> (W - r)). */
  unsigned rot_in[4], rot0 = 0;
  if (air_l4_match_rotl_one(f, bb, ids[0], p->width, &rot_in[0], &rot0)) {
    int all_rot = 1;
    for (unsigned k = 1u; k < 4u; ++k) {
      unsigned rk = 0;
      if (!air_l4_match_rotl_one(f, bb, ids[k], p->width, &rot_in[k], &rk) ||
          rk != rot0) {
        all_rot = 0;
        break;
      }
    }
    if (all_rot) {
      unsigned child = 0;
      if (air_l4_match_tree(f, g, bb, iv_slot, slot_written, p, rot_in, &child, depth + 1u)) {
        p->nops++;
        return air_l4_emit_node(p, (AirL4Node){.kind = AIR_L4_ROTL, .a = child, .imm = rot0},
                                node_out);
      }
    }
  }

  /* 6. Constant-count lane shift (SHL / SHR). */
  if (v0->op == AIR_SHL || v0->op == AIR_SHR) {
    uint64_t sh0 = 0;
    if (air_l4_imm(f, bb, v0->b, &sh0) && sh0 < p->width * 8u) {
      unsigned sub[4] = {v0->a, 0, 0, 0};
      int ok = 1;
      for (unsigned k = 1u; k < 4u; ++k) {
        uint64_t shk = 0;
        if (f->v[ids[k]].op != v0->op ||
            !air_l4_imm(f, bb, f->v[ids[k]].b, &shk) || shk != sh0) {
          ok = 0;
          break;
        }
        sub[k] = f->v[ids[k]].a;
      }
      if (ok) {
        unsigned child = 0;
        if (air_l4_match_tree(f, g, bb, iv_slot, slot_written, p, sub, &child, depth + 1u)) {
          p->nops++;
          return air_l4_emit_node(p, (AirL4Node){
              .kind = (v0->op == AIR_SHL) ? AIR_L4_SHL : AIR_L4_SHR,
              .a = child, .imm = (unsigned)sh0}, node_out);
        }
      }
    }
  }

  /* 7. Binary lane-wise integer op: ADD, SUB, MUL, AND, OR, XOR. */
  int lane_op = -1;
  int commutes = 0;
  switch (v0->op) {
  case AIR_ADD: lane_op = AIR_LANE_ADD; commutes = 1; break;
  case AIR_SUB: lane_op = AIR_LANE_SUB; break;
  case AIR_MUL: lane_op = AIR_LANE_MUL; commutes = 1; break;
  case AIR_AND: lane_op = AIR_LANE_AND; commutes = 1; break;
  case AIR_OR:  lane_op = AIR_LANE_OR;  commutes = 1; break;
  case AIR_XOR: lane_op = AIR_LANE_XOR; commutes = 1; break;
  default: return 0;
  }
  for (unsigned k = 1u; k < 4u; ++k)
    if (f->v[ids[k]].op != v0->op) return 0;

  unsigned lhs[4], rhs[4];
  for (unsigned k = 0; k < 4u; ++k) {
    lhs[k] = f->v[ids[k]].a;
    rhs[k] = f->v[ids[k]].b;
  }
  unsigned saved_nn = p->nnodes, saved_nc = p->nconsts, saved_ni = p->ninvs;
  unsigned saved_nl = p->nloads, saved_ndl = p->ndead_loads, saved_no = p->nops;
  unsigned ca = 0, cb = 0;
  if (air_l4_match_tree(f, g, bb, iv_slot, slot_written, p, lhs, &ca, depth + 1u) &&
      air_l4_match_tree(f, g, bb, iv_slot, slot_written, p, rhs, &cb, depth + 1u)) {
    p->nops++;
    return air_l4_emit_node(p, (AirL4Node){.kind = AIR_L4_BIN, .lane_op = lane_op,
                                           .a = ca, .b = cb}, node_out);
  }
  /* Retry with per-lane operand swap for commutative ops (e.g. a+b vs b+a). */
  if (commutes) {
    for (unsigned mask = 1u; mask < 16u; ++mask) {
      p->nnodes = saved_nn; p->nconsts = saved_nc; p->ninvs = saved_ni;
      p->nloads = saved_nl; p->ndead_loads = saved_ndl; p->nops = saved_no;
      for (unsigned k = 0; k < 4u; ++k) {
        int sw = (mask >> k) & 1u;
        lhs[k] = sw ? f->v[ids[k]].b : f->v[ids[k]].a;
        rhs[k] = sw ? f->v[ids[k]].a : f->v[ids[k]].b;
      }
      if (air_l4_match_tree(f, g, bb, iv_slot, slot_written, p, lhs, &ca, depth + 1u) &&
          air_l4_match_tree(f, g, bb, iv_slot, slot_written, p, rhs, &cb, depth + 1u)) {
        p->nops++;
        return air_l4_emit_node(p, (AirL4Node){.kind = AIR_L4_BIN, .lane_op = lane_op,
                                               .a = ca, .b = cb}, node_out);
      }
    }
  }
  p->nnodes = saved_nn; p->nconsts = saved_nc; p->ninvs = saved_ni;
  p->nloads = saved_nl; p->ndead_loads = saved_ndl; p->nops = saved_no;
  return 0;
}

/* Infer the element width (4 or 8) from the first AIR_LOAD inside lane 0's tree. */
static inline unsigned air_l4_infer_width(const AirFunction *f, const AirBlock *bb,
                                          unsigned id, unsigned depth) {
  if (depth > 14u || id < bb->start || id >= bb->end) return 0;
  id = air_l4_peel(f, bb, id, 8u);
  if (id < bb->start || id >= bb->end) return 0;
  const AirValue *v = &f->v[id];
  if (v->op == AIR_LOAD) {
    unsigned lw = (unsigned)v->aux;
    return (lw == 4u || lw == 8u) ? lw : 0u;
  }
  int ar = air_arity(v->op);
  if (ar >= 1) {
    unsigned w = air_l4_infer_width(f, bb, v->a, depth + 1u);
    if (w) return w;
  }
  if (ar >= 2) {
    unsigned w = air_l4_infer_width(f, bb, v->b, depth + 1u);
    if (w) return w;
  }
  return 0;
}

/* Try to match and emit a 4-lane parallel integer accumulator loop via
 * register-SSA AIR_SVEC on x86-64 (SSE2/AVX2) and AArch64 (NEON). */
static inline int air_vp_try_lane4(const AirFunction *f, AirFunction *w,
                                   const AirVpCfg *cfg,
                                   const AirVpTargetModel *tm,
                                   AirVpTrial *trial) {
  if (!f || !w || !cfg || !tm || !f->nvars || f->nb < 3 || f->nb > AIR_VP_MAX_BLOCKS)
    return 0;
  int is_x64 = tm->is_x64 && !f->x64_no_sse;
  int is_a64 = (tm->target == AIR_TARGET_AARCH64);
  if (!is_x64 && !is_a64) return 0;
  if (f->x64_debug || f->x64_cfi || f->block_counts || f->branch_prob ||
      f->nasms || f->npins || f->has_setjmp ||
      f->x64_gnu_setjmp || f->is_vararg || f->e2k_blocks)
    return 0;

  const AirLoopInfo *li = &cfg->li;
  const AirFlow *g = &cfg->flow;
  if (!li->nloops) return 0;

  uint8_t *slot_written = (uint8_t *)calloc(f->nvars, 1);
  uint8_t *temp_slot = (uint8_t *)calloc(f->nvars, 1);
  if (!slot_written || !temp_slot) {
    free(slot_written); free(temp_slot);
    return 0;
  }

  AirL4Plan best = {0};
  int found = 0;

  for (uint32_t lid = li->nloops; lid-- > 0 && !found;) {
    const AirLoop *lp = &li->loops[lid];
    if (lp->first_child != AIR_FLOW_NONE || lp->irreducible ||
        !lp->single_latch || !lp->single_exit || lp->exit_cnt != 1u ||
        lp->preheader == AIR_FLOW_NONE || lp->pre_edge == AIR_FLOW_NONE ||
        lp->block_cnt < 2u || lp->block_cnt > 3u)
      continue;
    AirBlockId pre = lp->preheader;
    AirLoopExit ex = li->exits[lp->exit_off];
    AirBlockId exit_src = ex.exiting;
    AirBlockId exit_dst = ex.target;
    if (pre >= f->nb || exit_src >= f->nb || exit_dst >= f->nb) continue;
    const AirBlock *pb = &f->block[pre];
    if (pb->exit != AIR_JMP && pb->exit != AIR_NEXT && pb->exit != AIR_JNZ)
      continue;
    const AirBlock *eb = &f->block[exit_src];
    if (eb->exit != AIR_JNZ) continue;

    /* Scan loop blocks: forbid stores/calls/switches/asm and find the body
     * block holding the 4 accumulator VSETs. */
    memset(slot_written, 0, f->nvars);
    int bad = 0;
    AirBlockId body = AIR_FLOW_NONE;
    unsigned vset_count_body = 0;
    for (uint32_t bi = 0; bi < lp->block_cnt && !bad; ++bi) {
      AirBlockId b = li->blocks[lp->block_off + bi];
      const AirBlock *bb = &f->block[b];
      if (bb->exit == AIR_SWITCH || bb->exit == AIR_JMPI) { bad = 1; break; }
      unsigned b_vsets = 0;
      for (unsigned i = bb->start; i < bb->end; ++i) {
        const AirValue *v = &f->v[i];
        if (v->op == AIR_STORE || v->op == AIR_CALL || v->op == AIR_RAW_ASM ||
            v->op == AIR_BOUNDS_CHECK || v->op == AIR_STACK_ALLOC ||
            v->op == AIR_ATOMIC_CAS || v->op == AIR_ATOMIC_RMW ||
            v->op == AIR_V128_LOAD || v->op == AIR_V128_STORE ||
            v->op == AIR_V128_LANE_MEM || v->op == AIR_V256_LANE_MEM ||
            v->op == AIR_V128_BIN_MEM || v->op == AIR_V128_LANE_RR ||
            v->op == AIR_LADDR) {
          bad = 1;
          break;
        }
        if (v->op == AIR_VSET && v->imm < f->nvars) {
          slot_written[v->imm] = 1;
          b_vsets++;
        }
      }
      if (b_vsets >= 4u) {
        if (body != AIR_FLOW_NONE) { bad = 1; break; }
        body = b;
        vset_count_body = b_vsets;
      }
    }
    if (bad || body == AIR_FLOW_NONE || vset_count_body > 24u) continue;

    /* Identify pure body-local temp slots (written before any read in `body`
     * and never accessed in any other block of the function). */
    const AirBlock *bb = &f->block[body];
    memset(temp_slot, 0, f->nvars);
    for (unsigned s = 0; s < f->nvars; ++s) {
      if (!slot_written[s]) continue;
      int first_is_vset = 0, seen_in_body = 0;
      for (unsigned i = bb->start; i < bb->end; ++i) {
        if ((f->v[i].op == AIR_VSET || f->v[i].op == AIR_VGET) &&
            (unsigned)f->v[i].imm == s) {
          seen_in_body = 1;
          first_is_vset = (f->v[i].op == AIR_VSET);
          break;
        }
      }
      if (!seen_in_body || !first_is_vset) continue;
      int used_outside = 0;
      for (unsigned b = 0; b < f->nb && !used_outside; ++b) {
        if (b == body) continue;
        const AirBlock *ob = &f->block[b];
        for (unsigned i = ob->start; i < ob->end; ++i) {
          if ((f->v[i].op == AIR_VGET || f->v[i].op == AIR_VSET) &&
              (unsigned)f->v[i].imm == s) {
            used_outside = 1;
            break;
          }
        }
      }
      if (!used_outside) temp_slot[s] = 1;
    }

    /* Collect non-temp VSETs in `body`, separating the 4 accumulators from any IV. */
    unsigned vsets[8], nvsets = 0;
    for (unsigned i = bb->start; i < bb->end; ++i)
      if (f->v[i].op == AIR_VSET && f->v[i].imm < f->nvars &&
          !temp_slot[f->v[i].imm]) {
        if (nvsets >= 8u) { bad = 1; break; }
        vsets[nvsets++] = i;
      }
    if (bad || nvsets < 4u || nvsets > 6u) continue;

    /* Identify IV slot (updated in latch/header or in body as i+1 / p+16 / p+32). */
    unsigned iv_slot = UINT_MAX;
    for (uint32_t bi = 0; bi < lp->block_cnt; ++bi) {
      AirBlockId b = li->blocks[lp->block_off + bi];
      if (b == body) continue;
      const AirBlock *ob = &f->block[b];
      for (unsigned i = ob->start; i < ob->end; ++i) {
        if (f->v[i].op == AIR_VSET && f->v[i].imm < f->nvars) {
          if (iv_slot == UINT_MAX) iv_slot = (unsigned)f->v[i].imm;
          else if (iv_slot != (unsigned)f->v[i].imm) { bad = 1; break; }
        }
      }
    }
    if (bad) continue;

    /* Pick 4 candidate accumulator VSETs in `body` (skipping iv_slot). */
    unsigned acc_vset[4], acc_slot[4], nacc = 0;
    for (unsigned j = 0; j < nvsets; ++j) {
      unsigned s = (unsigned)f->v[vsets[j]].imm;
      if (s == iv_slot) continue;
      /* Check if this VSET is an IV update `s = s + const` when iv_slot not yet found. */
      const AirValue *rhs = &f->v[air_l4_peel(f, bb, f->v[vsets[j]].a, 8u)];
      uint64_t step_c = 0;
      if (iv_slot == UINT_MAX && rhs->op == AIR_ADD &&
          ((f->v[rhs->a].op == AIR_VGET && f->v[rhs->a].imm == s && air_l4_imm(f, bb, rhs->b, &step_c)) ||
           (f->v[rhs->b].op == AIR_VGET && f->v[rhs->b].imm == s && air_l4_imm(f, bb, rhs->a, &step_c)))) {
        iv_slot = s;
        continue;
      }
      if (nacc >= 4u) { bad = 1; break; }
      acc_vset[nacc] = vsets[j];
      acc_slot[nacc] = s;
      nacc++;
    }
    if (bad || nacc != 4u || iv_slot == UINT_MAX) continue;

    /* Verify all 4 accumulator slots are distinct, 64-bit integer AirVars,
     * defined reaching `pre`, and never accessed in other loop blocks or
     * read after their VSET in `body`. */
    for (unsigned a = 0; a < 4u && !bad; ++a) {
      if (air_int_width(f->vars[acc_slot[a]].type) != 64u) bad = 1;
      for (unsigned b2 = a + 1u; b2 < 4u; ++b2)
        if (acc_slot[a] == acc_slot[b2]) bad = 1;
      if (!air_l4_slot_defined_at(f, g, pre, acc_slot[a])) bad = 1;
      for (unsigned i = acc_vset[a] + 1u; i < bb->end; ++i)
        if ((f->v[i].op == AIR_VGET || f->v[i].op == AIR_VSET) &&
            f->v[i].imm == acc_slot[a])
          bad = 1;
    }
    for (uint32_t bi = 0; bi < lp->block_cnt && !bad; ++bi) {
      AirBlockId b = li->blocks[lp->block_off + bi];
      if (b == body) continue;
      const AirBlock *ob = &f->block[b];
      for (unsigned i = ob->start; i < ob->end; ++i)
        if (f->v[i].op == AIR_VGET || f->v[i].op == AIR_VSET)
          for (unsigned a = 0; a < 4u; ++a)
            if (f->v[i].imm == acc_slot[a]) { bad = 1; break; }
    }
    if (bad) continue;

    unsigned width = air_l4_infer_width(f, bb, f->v[acc_vset[0]].a, 0);
    if (width != 4u && width != 8u) continue;

    AirL4Plan plan = {0};
    plan.lid = lid;
    plan.head = lp->header;
    plan.body = body;
    plan.pre = pre;
    plan.exit_src = exit_src;
    plan.exit_dst = exit_dst;
    plan.width = width;
    if (width == 4u) {
      plan.vec_bytes = 16u;
      plan.nvecs = 1u;
    } else if (is_x64 && tm->has_avx2) {
      plan.vec_bytes = 32u;
      plan.nvecs = 1u;
    } else {
      plan.vec_bytes = 16u;
      plan.nvecs = 2u;
    }
    plan.last_vset = acc_vset[0];
    unsigned rhs_ids[4];
    for (unsigned k = 0; k < 4u; ++k) {
      plan.acc_slot[k] = acc_slot[k];
      plan.acc_vset[k] = acc_vset[k];
      if (acc_vset[k] > plan.last_vset) plan.last_vset = acc_vset[k];
      rhs_ids[k] = f->v[acc_vset[k]].a;
    }

    if (!air_l4_match_tree(f, g, bb, iv_slot, slot_written, &plan, rhs_ids,
                           &plan.root_node, 0)) {
      if (air_cv_reject_trace_on())
        fprintf(stderr, "AIR_CV_REJECT reason=lane4_tree head=%u width=%u body=%u\n",
                lp->header, width, body);
      continue;
    }
    if (!plan.nloads || plan.nops < 2u) continue;

    best = plan;
    found = 1;
  }

  free(slot_written);
  if (!found) {
    free(temp_slot);
    return 0;
  }

  /* Allocate new AIR_SVEC AirVars: nvecs accumulators + nconsts + ninvs. */
  unsigned n_new_vars = best.nvecs + best.nconsts + best.ninvs;
  if (f->nvars > AIR_MAX_VALUES - n_new_vars) { free(temp_slot); return 0; }
  unsigned new_nb = f->nb + 2u;
  if (new_nb > AIR_MAX_BLOCKS) { free(temp_slot); return 0; }
  unsigned est_extra_v = 48u + best.nvecs * (best.nnodes + 8u) +
                         (best.nconsts + best.ninvs) * 4u;
  if (f->nv > AIR_MAX_VALUES - est_extra_v) { free(temp_slot); return 0; }

  AirVar *nvars = NULL;
  int vars_owned = 0;
  if (trial && f->vars && f->nvars + n_new_vars <= f->varcap) {
    nvars = f->vars;
  } else {
    nvars = (AirVar *)malloc((size_t)(f->nvars + n_new_vars) * sizeof *nvars);
    if (!nvars) { free(temp_slot); return 0; }
    memcpy(nvars, f->vars, (size_t)f->nvars * sizeof *nvars);
    vars_owned = 1;
  }
  unsigned v_acc_base = f->nvars;
  unsigned v_const_base = v_acc_base + best.nvecs;
  unsigned v_inv_base = v_const_base + best.nconsts;
  for (unsigned k = 0; k < n_new_vars; ++k)
    nvars[f->nvars + k] = (AirVar){.type = AIR_SVEC, .uses = 2,
                                   .vec_bytes = (uint8_t)best.vec_bytes};

  unsigned new_vcap = f->nv + est_extra_v + 32u;
  AirValue *nv = (AirValue *)malloc((size_t)new_vcap * sizeof *nv);
  AirBlock *nb = (AirBlock *)malloc((size_t)new_nb * sizeof *nb);
  unsigned *map = (unsigned *)malloc((size_t)(f->nv ? f->nv : 1u) * sizeof *map);
  if (!nv || !nb || !map) {
    free(temp_slot);
    free(nv); free(nb); free(map);
    if (vars_owned) free(nvars);
    return 0;
  }

  /* Compute dead scalar values in `best.body` (the replaced accumulator trees,
   * dead body-local temp VSETs, and their now-unused scalar loads). */
  const AirBlock *body_blk = &f->block[best.body];
  unsigned body_len = body_blk->end - body_blk->start;
  uint8_t *body_dead = (uint8_t *)calloc(body_len ? body_len : 1u, 1);
  uint32_t *body_uses = (uint32_t *)calloc(body_len ? body_len : 1u, sizeof *body_uses);
  uint8_t *temp_live = (uint8_t *)calloc(f->nvars ? f->nvars : 1u, 1);
  if (!body_dead || !body_uses || !temp_live) {
    free(temp_slot); free(body_dead); free(body_uses); free(temp_live);
    free(nv); free(nb); free(map);
    if (vars_owned) free(nvars);
    return 0;
  }
  for (unsigned i = body_blk->start; i < body_blk->end; ++i) {
    int skip = 0;
    for (unsigned a = 0; a < 4u; ++a)
      if (i == best.acc_vset[a]) { skip = 1; break; }
    if (skip) continue;
    const AirValue *v = &f->v[i];
    int ar = air_arity(v->op);
    if (ar >= 1 && v->a >= body_blk->start && v->a < body_blk->end)
      body_uses[v->a - body_blk->start]++;
    if (ar >= 2 && v->b >= body_blk->start && v->b < body_blk->end)
      body_uses[v->b - body_blk->start]++;
    if (ar == 3 && v->c >= body_blk->start && v->c < body_blk->end)
      body_uses[v->c - body_blk->start]++;
  }
  if (air_exit_has_value(body_blk->exit) &&
      body_blk->result >= body_blk->start && body_blk->result < body_blk->end)
    body_uses[body_blk->result - body_blk->start]++;
  for (unsigned j = 0; j < best.nloads; ++j) {
    if (best.load_addr0[j] >= body_blk->start && best.load_addr0[j] < body_blk->end)
      body_uses[best.load_addr0[j] - body_blk->start]++;
    if (best.nvecs == 2u &&
        best.load_addr2[j] >= body_blk->start && best.load_addr2[j] < body_blk->end)
      body_uses[best.load_addr2[j] - body_blk->start]++;
  }
  for (unsigned off = body_len; off-- > 0;) {
    unsigned i = body_blk->start + off;
    int is_acc_vs = 0, is_dead_ld = 0;
    for (unsigned a = 0; a < 4u; ++a)
      if (i == best.acc_vset[a]) { is_acc_vs = 1; break; }
    if (is_acc_vs) continue;
    const AirValue *v = &f->v[i];
    if (v->op == AIR_VSET && v->imm < f->nvars && temp_slot[v->imm]) {
      if (temp_live[v->imm]) {
        temp_live[v->imm] = 0;
        continue;
      }
      /* No live VGET reads this body-local temp VSET: kill it. */
      body_dead[off] = 1;
      if (v->a >= body_blk->start && v->a < body_blk->end &&
          body_uses[v->a - body_blk->start])
        body_uses[v->a - body_blk->start]--;
      continue;
    }
    if (body_uses[off]) {
      if (v->op == AIR_VGET && v->imm < f->nvars && temp_slot[v->imm])
        temp_live[v->imm] = 1;
      continue;
    }
    for (unsigned d = 0; d < best.ndead_loads; ++d)
      if (i == best.dead_loads[d]) { is_dead_ld = 1; break; }
    if (!is_dead_ld &&
        (v->op == AIR_VSET || v->op == AIR_STORE || v->op == AIR_LOAD ||
         v->op == AIR_CALL || v->op == AIR_NOP))
      continue;
    body_dead[off] = 1;
    int ar = air_arity(v->op);
    if (ar >= 1 && v->a >= body_blk->start && v->a < body_blk->end &&
        body_uses[v->a - body_blk->start])
      body_uses[v->a - body_blk->start]--;
    if (ar >= 2 && v->b >= body_blk->start && v->b < body_blk->end &&
        body_uses[v->b - body_blk->start])
      body_uses[v->b - body_blk->start]--;
    if (ar == 3 && v->c >= body_blk->start && v->c < body_blk->end &&
        body_uses[v->c - body_blk->start])
      body_uses[v->c - body_blk->start]--;
  }
  free(body_uses);
  free(temp_live);
  free(temp_slot);

  int64_t fsz = ((int64_t)f->frame_size + 31) & ~(int64_t)31;
  int64_t scratch = -(fsz + 32);
  unsigned pack_bk = f->nb;
  unsigned unpack_bk = f->nb + 1u;
  unsigned pos = 0;
  uint8_t vb = (uint8_t)best.vec_bytes;

  /* 1. Copy existing blocks 0 .. f->nb - 1, rewriting body's 4 scalar VSETs
   *    into pure register-SSA AIR_SVEC chains. */
  for (unsigned k = 0; k < f->nb; ++k) {
    AirBlock b = f->block[k];
    unsigned old_start = b.start, old_end = b.end;
    b.start = pos;
    for (unsigned i = old_start; i < old_end; ++i) {
      if (k == best.body && body_dead[i - old_start]) {
        map[i] = pos;
        nv[pos++] = (AirValue){.op = AIR_NOP, .type = AIR_U64, .line = f->v[i].line};
        continue;
      }
      int is_acc_vset = 0;
      if (k == best.body) {
        for (unsigned a = 0; a < 4u; ++a)
          if (i == best.acc_vset[a]) { is_acc_vset = 1; break; }
      }
      if (is_acc_vset) {
        map[i] = pos;
        nv[pos++] = (AirValue){.op = AIR_NOP, .type = AIR_U64, .line = f->v[i].line};
        if (i == best.last_vset) {
          int line = f->v[i].line;
          for (unsigned vi = 0; vi < best.nvecs; ++vi) {
            unsigned nval[AIR_L4_MAX_NODES];
            for (unsigned ni = 0; ni < best.nnodes; ++ni) {
              const AirL4Node *nd = &best.nodes[ni];
              switch (nd->kind) {
              case AIR_L4_ACC:
                nval[ni] = pos;
                nv[pos++] = (AirValue){.op = AIR_VGET, .type = AIR_SVEC,
                    .vec_bytes = vb, .imm = v_acc_base + vi, .line = line};
                break;
              case AIR_L4_CONST:
                nval[ni] = pos;
                nv[pos++] = (AirValue){.op = AIR_VGET, .type = AIR_SVEC,
                    .vec_bytes = vb, .imm = v_const_base + nd->a, .line = line};
                break;
              case AIR_L4_INV:
                nval[ni] = pos;
                nv[pos++] = (AirValue){.op = AIR_VGET, .type = AIR_SVEC,
                    .vec_bytes = vb, .imm = v_inv_base + nd->a, .line = line};
                break;
              case AIR_L4_LOAD: {
                unsigned orig_addr = (vi == 0u) ? best.load_addr0[nd->a]
                                                : best.load_addr2[nd->a];
                nval[ni] = pos;
                nv[pos++] = (AirValue){.op = AIR_V128_LOAD, .type = AIR_SVEC,
                    .vec_bytes = vb, .a = map[orig_addr], .line = line};
                break;
              }
              case AIR_L4_BIN:
                nval[ni] = pos;
                nv[pos++] = (AirValue){.op = AIR_V128_LANE_RR, .type = AIR_SVEC,
                    .vec_bytes = vb, .a = nval[nd->a], .b = nval[nd->b],
                    .aux = nd->lane_op, .imm = best.width, .line = line};
                break;
              case AIR_L4_SHL:
              case AIR_L4_SHR:
              case AIR_L4_ROTL: {
                int lop = (nd->kind == AIR_L4_SHL) ? AIR_LANE_SHL
                        : (nd->kind == AIR_L4_SHR) ? AIR_LANE_SHR : AIR_LANE_ROTL;
                uint64_t enc = (uint64_t)best.width | ((uint64_t)nd->imm << 8);
                nval[ni] = pos;
                nv[pos++] = (AirValue){.op = AIR_V128_LANE_RR, .type = AIR_SVEC,
                    .vec_bytes = vb, .a = nval[nd->a], .b = nval[nd->a],
                    .aux = lop, .imm = enc, .line = line};
                break;
              }
              }
            }
            nv[pos++] = (AirValue){.op = AIR_VSET, .type = AIR_SVEC,
                .vec_bytes = vb, .a = nval[best.root_node],
                .imm = v_acc_base + vi, .line = line};
          }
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
    b.end = pos;
    if (air_exit_has_value(b.exit)) b.result = map[b.result];
    if (k == best.pre) {
      if (b.exit == AIR_NEXT || b.exit == AIR_JMP) {
        b.exit = AIR_JMP;
        b.target = pack_bk;
        air_block_clear_jnz_false(&b);
      } else if (b.exit == AIR_JNZ) {
        unsigned py = b.target, pn = air_jnz_false(&b, k);
        if (py == best.head) py = pack_bk;
        if (pn == best.head) pn = pack_bk;
        air_block_set_jnz(&b, b.result, py, pn);
      }
    }
    if (k == best.exit_src && b.exit == AIR_JNZ) {
      unsigned ey = b.target, en = air_jnz_false(&b, k);
      if (ey == best.exit_dst) ey = unpack_bk;
      if (en == best.exit_dst) en = unpack_bk;
      air_block_set_jnz(&b, b.result, ey, en);
    }
    nb[k] = b;
  }

  /* 2. Preheader pack block `pack_bk`: store acc[0..3] -> load AIR_SVEC
   *    v_acc[0..nvecs-1] and splat loop-invariant constants/scalars. */
  {
    int line = f->block[best.body].line;
    AirBlock pk = {.start = pos, .line = line};
    for (unsigned a = 0; a < 4u; ++a) {
      unsigned fa = pos++;
      nv[fa] = (AirValue){.op = AIR_FRAME_ADDR, .type = AIR_U64,
          .imm = (uint64_t)(scratch + (int64_t)a * (int64_t)best.width), .line = line};
      unsigned vg = pos++;
      nv[vg] = (AirValue){.op = AIR_VGET, .type = f->vars[best.acc_slot[a]].type,
          .imm = best.acc_slot[a], .line = line};
      nv[pos++] = (AirValue){.op = AIR_STORE, .type = AIR_U64,
          .a = fa, .b = vg, .aux = (int)best.width, .line = line};
    }
    for (unsigned vi = 0; vi < best.nvecs; ++vi) {
      unsigned fa = pos++;
      nv[fa] = (AirValue){.op = AIR_FRAME_ADDR, .type = AIR_U64,
          .imm = (uint64_t)(scratch + (int64_t)vi * (int64_t)best.vec_bytes), .line = line};
      unsigned lv = pos++;
      nv[lv] = (AirValue){.op = AIR_V128_LOAD, .type = AIR_SVEC,
          .vec_bytes = vb, .a = fa, .line = line};
      nv[pos++] = (AirValue){.op = AIR_VSET, .type = AIR_SVEC,
          .vec_bytes = vb, .a = lv, .imm = v_acc_base + vi, .line = line};
    }
    for (unsigned ci = 0; ci < best.nconsts; ++ci) {
      unsigned im = pos++;
      nv[im] = (AirValue){.op = AIR_IMM, .type = AIR_U64,
          .imm = best.consts[ci], .line = line};
      unsigned sp = pos++;
      nv[sp] = (AirValue){.op = AIR_V128_SPLAT_RR, .type = AIR_SVEC,
          .vec_bytes = vb, .a = im, .imm = best.width, .line = line};
      nv[pos++] = (AirValue){.op = AIR_VSET, .type = AIR_SVEC,
          .vec_bytes = vb, .a = sp, .imm = v_const_base + ci, .line = line};
    }
    for (unsigned ii = 0; ii < best.ninvs; ++ii) {
      unsigned s = best.inv_slots[ii];
      unsigned vg = pos++;
      nv[vg] = (AirValue){.op = AIR_VGET, .type = f->vars[s].type,
          .imm = s, .line = line};
      unsigned sp = pos++;
      nv[sp] = (AirValue){.op = AIR_V128_SPLAT_RR, .type = AIR_SVEC,
          .vec_bytes = vb, .a = vg, .imm = best.width, .line = line};
      nv[pos++] = (AirValue){.op = AIR_VSET, .type = AIR_SVEC,
          .vec_bytes = vb, .a = sp, .imm = v_inv_base + ii, .line = line};
    }
    pk.end = pos;
    pk.exit = AIR_JMP;
    pk.target = best.head;
    nb[pack_bk] = pk;
  }

  /* 3. Exit unpack block `unpack_bk`: store v_acc[0..nvecs-1] -> load acc[0..3]. */
  {
    int line = f->block[best.body].line;
    AirBlock up = {.start = pos, .line = line};
    for (unsigned vi = 0; vi < best.nvecs; ++vi) {
      unsigned fa = pos++;
      nv[fa] = (AirValue){.op = AIR_FRAME_ADDR, .type = AIR_U64,
          .imm = (uint64_t)(scratch + (int64_t)vi * (int64_t)best.vec_bytes), .line = line};
      unsigned vg = pos++;
      nv[vg] = (AirValue){.op = AIR_VGET, .type = AIR_SVEC,
          .vec_bytes = vb, .imm = v_acc_base + vi, .line = line};
      nv[pos++] = (AirValue){.op = AIR_V128_STORE, .type = AIR_SVEC,
          .vec_bytes = vb, .a = fa, .b = vg, .line = line};
    }
    for (unsigned a = 0; a < 4u; ++a) {
      unsigned fa = pos++;
      nv[fa] = (AirValue){.op = AIR_FRAME_ADDR, .type = AIR_U64,
          .imm = (uint64_t)(scratch + (int64_t)a * (int64_t)best.width), .line = line};
      AirType at = f->vars[best.acc_slot[a]].type;
      unsigned ld = pos++;
      nv[ld] = (AirValue){.op = AIR_LOAD, .type = at,
          .a = fa, .aux = (int)best.width, .line = line};
      nv[pos++] = (AirValue){.op = AIR_VSET, .type = at,
          .a = ld, .imm = best.acc_slot[a], .line = line};
    }
    up.end = pos;
    up.exit = AIR_JMP;
    up.target = best.exit_dst;
    nb[unpack_bk] = up;
  }

  AirFunction out = *f;
  out.v = nv;
  out.nv = pos;
  out.vcap = new_vcap;
  out.block = nb;
  out.nb = new_nb;
  out.bcap = new_nb;
  out.vars = nvars;
  out.nvars = f->nvars + n_new_vars;
  out.varcap = vars_owned ? out.nvars : f->varcap;
  out.frame_size = (unsigned)(fsz + 32);
  out.cir_hazard_certs = NULL;
  out.ncir_hazard_certs = 0;

  /* Remap call_args / calls outside the loop if any exist. */
  AirCall *ncalls = NULL;
  AirCallArg *ncall_args = NULL;
  if (f->ncalls) {
    ncalls = (AirCall *)malloc((size_t)f->ncalls * sizeof *ncalls);
    if (!ncalls) goto fail;
    memcpy(ncalls, f->calls, (size_t)f->ncalls * sizeof *ncalls);
    for (unsigned j = 0; j < f->ncalls; ++j)
      if (ncalls[j].has_vargc_val) ncalls[j].vargc_val = map[ncalls[j].vargc_val];
    out.calls = ncalls;
    out.callcap = f->ncalls;
  }
  if (f->ncall_args) {
    ncall_args = (AirCallArg *)malloc((size_t)f->ncall_args * sizeof *ncall_args);
    if (!ncall_args) goto fail;
    memcpy(ncall_args, f->call_args, (size_t)f->ncall_args * sizeof *ncall_args);
    for (unsigned j = 0; j < f->ncall_args; ++j)
      if (ncall_args[j].val < f->nv) ncall_args[j].val = map[ncall_args[j].val];
    out.call_args = ncall_args;
    out.call_argcap = f->ncall_args;
  }

  if (!air_valid(&out)) {
    if (air_cv_reject_trace_on())
      fprintf(stderr, "AIR_CV_REJECT reason=lane4_invalid head=%u\n", best.head);
    goto fail;
  }

  if (air_cv_trace_on()) {
    char line[192];
    snprintf(line, sizeof line,
             "AIR_CV_VEC shape=lane4-accum width=%u vb=%u nvecs=%u ops=%u grow=%u\n",
             best.width, best.vec_bytes, best.nvecs, best.nops, pos - f->nv);
    if (trial && trial->count < AIR_VP_TRIAL_LOOPS)
      strcpy(trial->lines[trial->count++], line);
    else
      fputs(line, stderr);
  }
  free(body_dead);
  free(map);
  *w = out;
  return 1;

fail:
  free(body_dead);
  free(ncalls);
  free(ncall_args);
  free(nv);
  free(nb);
  free(map);
  if (vars_owned) free(nvars);
  return 0;
}
