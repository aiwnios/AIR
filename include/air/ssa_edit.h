/* Shared Cheap Deletion, Use Replacement, PHI Column Erasure, and Compaction
 * directly on AirFunction SSA graphs.
 *
 * Tombstone invariant:
 *   - Dead rows in f->v[] are scrubbed in-place with air_make_nop(&f->v[id]).
 *   - Erased PHI columns keep their physical hole in [param_start..start) as
 *     AIR_NOP AND set edge_args[edge_arg_off[e] + col] = UINT32_MAX on every
 *     incoming edge in the same edit, preserving relative order of live PHIs.
 *   - Value IDs never shift until air_ssa_compact() packs live rows and live
 *     edge tuples with one shared remap (updating calls, switches, LADDR,
 *     block ranges, block_lines, profiles, and returning optional remaps). */
#pragma once
#include "ssa_builder.h"
#include "block_store.h"
#include <stdlib.h>
#include <string.h>

typedef struct {
  uint32_t old_id;
  uint32_t new_id;
  uint32_t count;
} AirSsaReplaceCtx;

static inline void air_ssa_replace_use_cb(uint32_t *slot, AirOperandRole role, void *ctx) {
  AirSsaReplaceCtx *rc = (AirSsaReplaceCtx *)ctx;
  (void)role;
  if (*slot == rc->old_id) {
    *slot = rc->new_id;
    rc->count++;
  }
}

static inline void air_ssa_count_use_cb(uint32_t *slot, AirOperandRole role, void *ctx) {
  AirSsaReplaceCtx *rc = (AirSsaReplaceCtx *)ctx;
  (void)role;
  if (*slot == rc->old_id) rc->count++;
}

/* Count every live reference to `id` across instructions, calls, exits, and edge tuples. */
static inline uint32_t air_ssa_count_uses(const AirFunction *f, uint32_t id) {
  if (!f || id >= f->nv) return 0;
  AirSsaReplaceCtx rc = {.old_id = id, .new_id = id, .count = 0};
  for (uint32_t k = 0; k < f->nb; k++) {
    const AirBlock *b = &f->block[k];
    for (uint32_t i = b->start; i < b->end; i++) {
      if (f->v[i].op == AIR_NOP) continue;
      air_val_walk_uses_mut((AirFunction *)f, i, air_ssa_count_use_cb, &rc);
    }
    if (air_exit_has_value(b->exit) && b->result == id) rc.count++;
  }
  if (f->edge_args && f->nedge_args) {
    for (uint32_t i = 0; i < f->nedge_args; i++)
      if (f->edge_args[i] == id) rc.count++;
  }
  return rc.count;
}

/* Find owning block of value `id` in O(log nb) binary search. */
static inline uint32_t air_ssa_owner_block(const AirFunction *f, uint32_t id) {
  if (!f || !f->nb || id >= f->nv) return AIR_SSA_NONE;
  uint32_t lo = 0, hi = f->nb;
  while (lo < hi) {
    uint32_t mid = lo + (hi - lo) / 2u;
    uint32_t ps = air_block_param_start(&f->block[mid]);
    if (id < ps) hi = mid;
    else if (id >= f->block[mid].end) lo = mid + 1u;
    else return mid;
  }
  return AIR_SSA_NONE;
}

/* Replace all uses of `old_id` with `new_id` across the entire AirFunction:
 * instructions, calls, addresses, RESULTs, block exits, and edge tuples.
 * Checks type/width identity and dominance (when `flow` is provided) before mutating.
 * Returns 1 on success (including 0 uses), 0 if illegal. */
static inline int air_ssa_replace_uses(AirFunction *f, const AirFlow *flow,
                                       uint32_t old_id, uint32_t new_id) {
  if (!f || old_id >= f->nv || new_id >= f->nv || old_id == new_id) return 0;
  const AirValue *ov = &f->v[old_id];
  const AirValue *nv = &f->v[new_id];
  if (ov->op == AIR_NOP || nv->op == AIR_NOP) return 0;
  if (ov->type != nv->type) return 0;
  if (ov->type == AIR_SVEC && ov->vec_bytes != nv->vec_bytes) return 0;

  /* Verify dominance: new_id must dominate old_id (or precede it in the same block). */
  uint32_t ob = air_ssa_owner_block(f, old_id);
  uint32_t nb = air_ssa_owner_block(f, new_id);
  if (ob == AIR_SSA_NONE || nb == AIR_SSA_NONE) return 0;
  if (nb == ob) {
    if (new_id > old_id) return 0;
  } else if (flow && flow->idom) {
    if (!air_flow_dominates(flow, nb, ob)) return 0;
  }

  AirSsaReplaceCtx rc = {.old_id = old_id, .new_id = new_id, .count = 0};
  for (uint32_t k = 0; k < f->nb; k++) {
    AirBlock *b = &f->block[k];
    for (uint32_t i = b->start; i < b->end; i++) {
      if (f->v[i].op == AIR_NOP) continue;
      air_val_walk_uses_mut(f, i, air_ssa_replace_use_cb, &rc);
    }
    if (air_exit_has_value(b->exit) && b->result == old_id) {
      b->result = new_id;
      rc.count++;
    }
  }
  if (f->edge_args && f->nedge_args) {
    for (uint32_t i = 0; i < f->nedge_args; i++) {
      if (f->edge_args[i] == old_id) {
        f->edge_args[i] = new_id;
        rc.count++;
      }
    }
  }
  return 1;
}

/* Erase instruction `id` in-place with canonical AIR_NOP tombstone.
 * Requires zero remaining uses AND proof that removing effects is legal
 * (pure op, or caller passes `allow_effect_removal=1` with external proof).
 * Dropping a RESULT of a CAS never deletes the CAS. */
static inline int air_ssa_erase_ex(AirFunction *f, uint32_t id, int allow_effect_removal) {
  if (!f || id >= f->nv) return 0;
  AirValue *v = &f->v[id];
  if (v->op == AIR_NOP) return 1;
  if (v->op == AIR_PHI) return 0; /* use air_ssa_erase_phi() */
  if (!allow_effect_removal && air_val_has_effect(v)) return 0;
  if (air_ssa_count_uses(f, id) != 0) return 0;
  air_make_nop(v);
  return 1;
}

static inline int air_ssa_erase(AirFunction *f, uint32_t id) {
  return air_ssa_erase_ex(f, id, 0);
}

/* ---------------------------------------------------------------------------
 * Linear-time O(V + E) Flat Def-Use Index & Dynamic Use Counts
 *
 * Eliminates O(V^2) full-function scans during GVN, MemOpt, and DCE.
 * Each value v has a flat singly-linked list (head[v], next[]) over a single
 * preallocated AirUseSite pool plus a live use count uses[v]:
 *   - air_ssa_du_build()         : O(V + E)
 *   - air_ssa_du_replace_uses()  : O(uses(old)) with O(uses(old)) list splice
 *   - air_ssa_du_erase()         : O(arity)   (O(1) zero-use check)
 *   - air_ssa_du_erase_phi()     : O(in_degree(blk))
 * ------------------------------------------------------------------------- */
typedef enum {
  AIR_USE_INST_A = 0,
  AIR_USE_INST_B,
  AIR_USE_INST_C,
  AIR_USE_CALL_ARG,
  AIR_USE_CALL_VARGC,
  AIR_USE_EXIT,
  AIR_USE_EDGE_ARG
} AirUseSiteKind;

typedef struct {
  uint32_t index;
  uint8_t kind;
} AirUseSite;

typedef struct {
  uint32_t *head;    /* [nv] first site index or AIR_SSA_NONE */
  uint32_t *uses;    /* [nv] current live use count */
  uint32_t *next;    /* [site_cap] next site index or AIR_SSA_NONE */
  AirUseSite *sites; /* [site_cap] flat pool of use sites */
  uint32_t nv;
  uint32_t nsites;
  uint32_t site_cap;
} AirSsaDefUse;

static inline void air_ssa_du_free(AirSsaDefUse *du) {
  if (!du) return;
  free(du->head); free(du->uses); free(du->next); free(du->sites);
  memset(du, 0, sizeof *du);
}

static inline int air_ssa_du_push(AirSsaDefUse *du, uint32_t val, uint8_t kind, uint32_t index) {
  if (val >= du->nv) return 1;
  if (du->nsites >= du->site_cap) {
    uint32_t nc = du->site_cap ? du->site_cap * 2u : 64u;
    AirUseSite *ns = (AirUseSite *)realloc(du->sites, nc * sizeof *ns);
    if (!ns) return 0;
    du->sites = ns;
    uint32_t *nn = (uint32_t *)realloc(du->next, nc * sizeof *nn);
    if (!nn) return 0;
    du->next = nn;
    du->site_cap = nc;
  }
  uint32_t si = du->nsites++;
  du->sites[si] = (AirUseSite){.index = index, .kind = kind};
  du->next[si] = du->head[val];
  du->head[val] = si;
  du->uses[val]++;
  return 1;
}

static inline int air_ssa_du_build(const AirFunction *f, AirSsaDefUse *du) {
  memset(du, 0, sizeof *du);
  if (!f || !f->nv) return 1;
  uint32_t nv = f->nv;
  du->nv = nv;
  du->head = (uint32_t *)malloc(nv * sizeof(uint32_t));
  du->uses = (uint32_t *)calloc(nv, sizeof(uint32_t));
  du->site_cap = nv * 2u + f->nedge_args + f->ncall_args + 32u;
  du->next = (uint32_t *)malloc(du->site_cap * sizeof(uint32_t));
  du->sites = (AirUseSite *)malloc(du->site_cap * sizeof *du->sites);
  if (!du->head || !du->uses || !du->next || !du->sites) { air_ssa_du_free(du); return 0; }
  for (uint32_t i = 0; i < nv; i++) du->head[i] = AIR_SSA_NONE;

  for (uint32_t k = 0; k < f->nb; k++) {
    const AirBlock *b = &f->block[k];
    for (uint32_t i = b->start; i < b->end; i++) {
      const AirValue *v = &f->v[i];
      if (v->op == AIR_NOP) continue;
      if (v->op == AIR_CALL && f->calls && (unsigned)v->aux < f->ncalls) {
        const AirCall *c = &f->calls[v->aux];
        if (!c->is_short && !air_ssa_du_push(du, v->a, AIR_USE_INST_A, i)) goto fail;
        for (unsigned j = 0; j < c->nargs; j++) {
          uint32_t ca = c->arg_start + j;
          if (!air_ssa_du_push(du, f->call_args[ca].val, AIR_USE_CALL_ARG, ca)) goto fail;
        }
        if (c->has_vargc_val && !air_ssa_du_push(du, c->vargc_val, AIR_USE_CALL_VARGC, (uint32_t)v->aux))
          goto fail;
        continue;
      }
      int ar = air_val_inline_arity(v);
      if (ar >= 1 && !air_ssa_du_push(du, v->a, AIR_USE_INST_A, i)) goto fail;
      if (ar >= 2 && !air_ssa_du_push(du, v->b, AIR_USE_INST_B, i)) goto fail;
      if (ar >= 3 && !air_ssa_du_push(du, v->c, AIR_USE_INST_C, i)) goto fail;
    }
    if (air_exit_has_value(b->exit) && !air_ssa_du_push(du, b->result, AIR_USE_EXIT, k))
      goto fail;
  }
  if (f->edge_args && f->nedge_args) {
    for (uint32_t i = 0; i < f->nedge_args; i++) {
      if (f->edge_args[i] != AIR_SSA_NONE &&
          !air_ssa_du_push(du, f->edge_args[i], AIR_USE_EDGE_ARG, i))
        goto fail;
    }
  }
  return 1;
fail:
  air_ssa_du_free(du);
  return 0;
}

static inline uint32_t *air_ssa_du_site_slot(AirFunction *f, AirUseSite s) {
  switch ((AirUseSiteKind)s.kind) {
    case AIR_USE_INST_A: return (f->v[s.index].op == AIR_NOP) ? NULL : &f->v[s.index].a;
    case AIR_USE_INST_B: return (f->v[s.index].op == AIR_NOP) ? NULL : &f->v[s.index].b;
    case AIR_USE_INST_C: return (f->v[s.index].op == AIR_NOP) ? NULL : &f->v[s.index].c;
    case AIR_USE_CALL_ARG: return &f->call_args[s.index].val;
    case AIR_USE_CALL_VARGC: return &f->calls[s.index].vargc_val;
    case AIR_USE_EXIT: return air_exit_has_value(f->block[s.index].exit) ? &f->block[s.index].result : NULL;
    case AIR_USE_EDGE_ARG: return &f->edge_args[s.index];
  }
  return NULL;
}

static inline void air_ssa_du_dec_op_cb(uint32_t *slot, AirOperandRole role, void *ctx) {
  AirSsaDefUse *du = (AirSsaDefUse *)ctx;
  (void)role;
  if (*slot < du->nv && du->uses[*slot] > 0) du->uses[*slot]--;
}

/* O(uses(old)) replacement using AirSsaDefUse; splices sites onto new_id for chained edits. */
static inline int air_ssa_du_replace_uses(AirFunction *f, const AirFlow *flow,
                                          AirSsaDefUse *du, uint32_t old_id, uint32_t new_id) {
  if (!f || !du || old_id >= du->nv || new_id >= du->nv || old_id == new_id) return 0;
  const AirValue *ov = &f->v[old_id];
  const AirValue *nv = &f->v[new_id];
  if (ov->op == AIR_NOP || nv->op == AIR_NOP) return 0;
  if (ov->type != nv->type) return 0;
  if (ov->type == AIR_SVEC && ov->vec_bytes != nv->vec_bytes) return 0;

  uint32_t ob = air_ssa_owner_block(f, old_id);
  uint32_t nb = air_ssa_owner_block(f, new_id);
  if (ob == AIR_SSA_NONE || nb == AIR_SSA_NONE) return 0;
  if (nb == ob) {
    if (new_id > old_id) return 0;
  } else if (flow && flow->idom) {
    if (!air_flow_dominates(flow, nb, ob)) return 0;
  }

  uint32_t cur = du->head[old_id];
  du->head[old_id] = AIR_SSA_NONE;
  uint32_t moved = 0;
  while (cur != AIR_SSA_NONE) {
    uint32_t nxt = du->next[cur];
    uint32_t *slot = air_ssa_du_site_slot(f, du->sites[cur]);
    if (slot && *slot == old_id) {
      *slot = new_id;
      du->next[cur] = du->head[new_id];
      du->head[new_id] = cur;
      moved++;
    }
    cur = nxt;
  }
  du->uses[old_id] = 0;
  du->uses[new_id] += moved;
  return 1;
}

/* O(arity) tombstone erase using maintained use counts (updates operand use counts!). */
static inline int air_ssa_du_erase_ex(AirFunction *f, AirSsaDefUse *du,
                                      uint32_t id, int allow_effect_removal) {
  if (!f || !du || id >= du->nv) return 0;
  AirValue *v = &f->v[id];
  if (v->op == AIR_NOP) return 0;
  if (v->op == AIR_PHI) return 0;
  if (!allow_effect_removal && air_val_has_effect(v)) return 0;
  if (du->uses[id] != 0) return 0;
  air_val_walk_uses_mut(f, id, air_ssa_du_dec_op_cb, du);
  air_make_nop(v);
  return 1;
}

/* O(in-degree) PHI column erasure using AirFlow predecessors and maintained use counts. */
static inline int air_ssa_du_erase_phi(AirFunction *f, const AirFlow *flow, AirSsaDefUse *du,
                                       uint32_t blk, uint32_t col) {
  if (!f || !du || blk >= f->nb) return 0;
  const AirBlock *b = &f->block[blk];
  uint32_t nparams = air_block_nparams(b);
  if (col >= nparams) return 0;
  uint32_t pid = air_block_param_start(b) + col;
  if (f->v[pid].op == AIR_NOP) return 0;
  if (f->v[pid].op != AIR_PHI) return 0;
  if (du->uses[pid] != 0) return 0;

  air_make_nop(&f->v[pid]);
  if (f->edge_arg_off && f->edge_args) {
    if (flow && flow->roff && flow->from) {
      uint32_t p0 = flow->roff[blk], p1 = flow->roff[blk + 1u];
      uint32_t last_p = AIR_SSA_NONE;
      for (uint32_t pi = p0; pi < p1; pi++) {
        uint32_t p = flow->from[pi];
        if (p == last_p || p >= f->nb) continue;
        last_p = p;
        const AirBlock *pb = &f->block[p];
        uint32_t ef = air_block_edge_first(pb);
        if (ef == AIR_SSA_NONE) continue;
        unsigned ned = 0;
        if (!air_flow_edge_count(f, p, 0, 0, &ned)) continue;
        for (unsigned j = 0; j < ned; j++) {
          if (air_flow_edge_at(f, p, j, NULL, 0) != blk) continue;
          uint32_t e = ef + j;
          if (e < f->nedges) {
            uint32_t a0 = f->edge_arg_off[e], a1 = f->edge_arg_off[e + 1u];
            if (col < a1 - a0) {
              uint32_t arg = f->edge_args[a0 + col];
              if (arg < du->nv && du->uses[arg] > 0) du->uses[arg]--;
              f->edge_args[a0 + col] = AIR_SSA_NONE;
            }
          }
        }
      }
    } else {
      for (uint32_t p = 0; p < f->nb; p++) {
        const AirBlock *pb = &f->block[p];
        uint32_t ef = air_block_edge_first(pb);
        if (ef == AIR_SSA_NONE) continue;
        unsigned ned = 0;
        if (!air_flow_edge_count(f, p, 0, 0, &ned)) continue;
        for (unsigned j = 0; j < ned; j++) {
          if (air_flow_edge_at(f, p, j, NULL, 0) != blk) continue;
          uint32_t e = ef + j;
          if (e < f->nedges) {
            uint32_t a0 = f->edge_arg_off[e], a1 = f->edge_arg_off[e + 1u];
            if (col < a1 - a0) {
              uint32_t arg = f->edge_args[a0 + col];
              if (arg < du->nv && du->uses[arg] > 0) du->uses[arg]--;
              f->edge_args[a0 + col] = AIR_SSA_NONE;
            }
          }
        }
      }
    }
  }
  return 1;
}

/* Erase PHI column `col` of `blk` and remove that column from EVERY incoming edge
 * in the same edit. Leaves physical holes (AIR_NOP in f->v[], UINT32_MAX in
 * edge_args[]) until air_ssa_compact(), keeping all live PHIs in relative order. */
static inline int air_ssa_erase_phi(AirFunction *f, uint32_t blk, uint32_t col) {
  if (!f || blk >= f->nb) return 0;
  const AirBlock *b = &f->block[blk];
  uint32_t nparams = air_block_nparams(b);
  if (col >= nparams) return 0;
  uint32_t pid = air_block_param_start(b) + col;
  if (f->v[pid].op == AIR_NOP) return 1;
  if (f->v[pid].op != AIR_PHI) return 0;
  if (air_ssa_count_uses(f, pid) != 0) return 0;

  /* Scrub the PHI row and tombstone column `col` on every physical incoming edge. */
  air_make_nop(&f->v[pid]);
  if (f->edge_arg_off && f->edge_args) {
    for (uint32_t p = 0; p < f->nb; p++) {
      const AirBlock *pb = &f->block[p];
      uint32_t ef = air_block_edge_first(pb);
      if (ef == AIR_SSA_NONE) continue;
      unsigned ned = 0;
      if (!air_flow_edge_count(f, p, 0, 0, &ned)) continue;
      for (unsigned j = 0; j < ned; j++) {
        unsigned dst = air_flow_edge_at(f, p, j, NULL, 0);
        if (dst != blk) continue;
        uint32_t e = ef + j;
        if (e < f->nedges) {
          uint32_t a0 = f->edge_arg_off[e], a1 = f->edge_arg_off[e + 1u];
          if (col < a1 - a0) f->edge_args[a0 + col] = AIR_SSA_NONE;
        }
      }
    }
  }
  return 1;
}

typedef struct {
  const uint32_t *vmap;
  uint32_t old_nv;
  int ok;
} AirSsaRemapCtx;

static inline void air_ssa_remap_use_cb(uint32_t *slot, AirOperandRole role, void *ctx) {
  AirSsaRemapCtx *rm = (AirSsaRemapCtx *)ctx;
  (void)role;
  if (!rm->ok) return;
  if (*slot >= rm->old_nv || rm->vmap[*slot] == AIR_SSA_NONE) {
    rm->ok = 0;
    return;
  }
  *slot = rm->vmap[*slot];
}

/* Pack live values (removing AIR_NOP tombstones in both param and inst ranges),
 * live blocks (optionally dropping dead/unreachable blocks when `dead_blk` is
 * supplied), and live edge argument tuples (removing UINT32_MAX holes) with ONE
 * shared remap. Updates calls, call_args, switches, LADDR, block_lines, and
 * optional out_vmap[old_nv] / out_bmap[old_nb]. */
static inline int air_ssa_compact_ex(AirFunction *f, const uint8_t *dead_blk,
                                     const uint8_t *drop_val,
                                     uint32_t *out_vmap, uint32_t *out_bmap) {
  if (!f || !f->nb || !f->block || (f->nv && !f->v)) return 0;
  uint32_t old_nv = f->nv, old_nb = f->nb;
  uint32_t *vmap = (uint32_t *)malloc((old_nv ? old_nv : 1u) * sizeof(uint32_t));
  uint32_t *bmap = (uint32_t *)malloc((size_t)old_nb * sizeof(uint32_t));
  AirValue *new_v = (AirValue *)malloc((old_nv ? old_nv : 1u) * sizeof *new_v);
  AirBlock *new_b = (AirBlock *)calloc(old_nb, sizeof *new_b);
  int *new_lines = f->block_lines ? (int *)calloc(old_nb, sizeof(int)) : NULL;
  if (!vmap || !bmap || !new_v || !new_b || (f->block_lines && !new_lines)) {
    free(vmap); free(bmap); free(new_v); free(new_b); free(new_lines);
    return 0;
  }
  for (uint32_t i = 0; i < old_nv; i++) vmap[i] = AIR_SSA_NONE;

  /* 1. Assign compacted block IDs and pack live PHIs + live instructions. */
  uint32_t new_nb = 0, new_nv = 0;
  for (uint32_t k = 0; k < old_nb; k++) {
    if (dead_blk && dead_blk[k]) { bmap[k] = AIR_SSA_NONE; continue; }
    bmap[k] = new_nb++;
  }
  if (!new_nb) goto fail;

  for (uint32_t k = 0; k < old_nb; k++) {
    if (bmap[k] == AIR_SSA_NONE) continue;
    uint32_t nk = bmap[k];
    const AirBlock *ob = &f->block[k];
    uint32_t old_ps = air_block_param_start(ob);
    uint32_t new_ps = new_nv;
    uint32_t live_col = 0;
    for (uint32_t i = old_ps; i < ob->start; i++) {
      if (drop_val ? drop_val[i] : (f->v[i].op == AIR_NOP)) continue;
      vmap[i] = new_nv;
      AirValue pv = f->v[i];
      pv.aux = (int)(live_col++);
      new_v[new_nv++] = pv;
    }
    uint32_t new_start = new_nv;
    for (uint32_t i = ob->start; i < ob->end; i++) {
      if (drop_val ? drop_val[i] : (f->v[i].op == AIR_NOP)) continue;
      vmap[i] = new_nv;
      new_v[new_nv++] = f->v[i];
    }
    AirBlock nbk = *ob;
    nbk.param_start = new_ps;
    nbk.start = new_start;
    nbk.end = new_nv;
    if (new_start > new_ps) nbk.flags |= AIR_BLOCK_HAS_PARAMS;
    else nbk.flags &= (uint16_t)~AIR_BLOCK_HAS_PARAMS;
    new_b[nk] = nbk;
    if (new_lines) new_lines[nk] = f->block_lines[k];
  }

  /* 2. Pack live edge tuples (skipping dead blocks & UINT32_MAX holes) and remap targets. */
  uint32_t *new_eoff = NULL, *new_eargs = NULL;
  uint32_t new_nedges = 0, new_nargs = 0;
  if (f->edge_arg_off && f->nedges) {
    new_eoff = (uint32_t *)malloc(((size_t)f->nedges + 1u) * sizeof(uint32_t));
    new_eargs = (uint32_t *)malloc((f->nedge_args ? f->nedge_args : 1u) * sizeof(uint32_t));
    if (!new_eoff || !new_eargs) {
      free(new_eoff); free(new_eargs);
      goto fail;
    }
    new_eoff[0] = 0u;
    for (uint32_t k = 0; k < old_nb; k++) {
      if (bmap[k] == AIR_SSA_NONE) continue;
      uint32_t nk = bmap[k];
      const AirBlock *ob = &f->block[k];
      uint32_t ef = air_block_edge_first(ob);
      if (ef == AIR_SSA_NONE) {
        new_b[nk].edge_first = AIR_SSA_NONE;
        new_b[nk].flags &= (uint16_t)~AIR_BLOCK_HAS_EDGES;
        continue;
      }
      unsigned ned = 0;
      if (!air_flow_edge_count(f, k, 0, 0, &ned)) {
        free(new_eoff); free(new_eargs);
        goto fail;
      }
      new_b[nk].edge_first = new_nedges;
      new_b[nk].flags |= AIR_BLOCK_HAS_EDGES;
      for (unsigned j = 0; j < ned; j++) {
        uint32_t oe = ef + j;
        if (oe >= f->nedges) { free(new_eoff); free(new_eargs); goto fail; }
        uint32_t a0 = f->edge_arg_off[oe], a1 = f->edge_arg_off[oe + 1u];
        for (uint32_t ai = a0; ai < a1; ai++) {
          uint32_t val = f->edge_args[ai];
          if (val == AIR_SSA_NONE) continue; /* erased PHI column */
          if (val >= old_nv || vmap[val] == AIR_SSA_NONE) {
            free(new_eoff); free(new_eargs);
            goto fail;
          }
          new_eargs[new_nargs++] = vmap[val];
        }
        new_eoff[++new_nedges] = new_nargs;
      }
    }
  }

  /* 3. Remap block targets & terminators, and all instruction operands (including LADDR). */
  for (uint32_t old_k = 0; old_k < old_nb; old_k++) {
    uint32_t nk = bmap[old_k];
    if (nk == AIR_SSA_NONE) continue;
    AirBlock *nbk = &new_b[nk];
    if (air_exit_has_value(nbk->exit)) {
      if (nbk->result >= old_nv || vmap[nbk->result] == AIR_SSA_NONE) {
        free(new_eoff); free(new_eargs);
        goto fail;
      }
      nbk->result = vmap[nbk->result];
    }
    if (nbk->exit == AIR_JMP) {
      if (nbk->target >= old_nb || bmap[nbk->target] == AIR_SSA_NONE) {
        free(new_eoff); free(new_eargs);
        goto fail;
      }
      nbk->target = bmap[nbk->target];
    } else if (nbk->exit == AIR_JNZ) {
      if (nbk->target >= old_nb || bmap[nbk->target] == AIR_SSA_NONE) {
        free(new_eoff); free(new_eargs);
        goto fail;
      }
      uint32_t old_f = air_jnz_false(&f->block[old_k], old_k);
      if (old_f >= old_nb || bmap[old_f] == AIR_SSA_NONE) {
        free(new_eoff); free(new_eargs);
        goto fail;
      }
      air_block_set_jnz(nbk, nbk->result, bmap[nbk->target], bmap[old_f]);
    } else if (nbk->exit == AIR_NEXT) {
      uint32_t next_b = old_k + 1u;
      if (next_b >= old_nb || bmap[next_b] == AIR_SSA_NONE) {
        free(new_eoff); free(new_eargs);
        goto fail;
      }
      if (bmap[next_b] != nk + 1u) {
        nbk->exit = AIR_JMP;
        nbk->target = bmap[next_b];
      }
    }
  }

  AirFunction tmp = *f;
  tmp.v = new_v; tmp.nv = new_nv;
  tmp.block = new_b; tmp.nb = new_nb;
  AirSsaRemapCtx rm = {vmap, old_nv, 1};
  for (uint32_t nk = 0; nk < new_nb; nk++) {
    for (uint32_t i = new_b[nk].start; i < new_b[nk].end; i++) {
      AirValue *v = &new_v[i];
      if (v->op == AIR_LADDR) {
        if ((uint32_t)v->aux >= old_nb || bmap[v->aux] == AIR_SSA_NONE) {
          free(new_eoff); free(new_eargs);
          goto fail;
        }
        v->aux = (int)bmap[v->aux];
      } else if (v->op == AIR_CALL) {
        if (f->calls && (unsigned)v->aux < f->ncalls && !f->calls[v->aux].is_short) {
          if (v->a >= old_nv || vmap[v->a] == AIR_SSA_NONE) {
            free(new_eoff); free(new_eargs);
            goto fail;
          }
          v->a = vmap[v->a];
        }
      } else {
        air_val_walk_uses_mut(&tmp, i, air_ssa_remap_use_cb, &rm);
        if (!rm.ok) { free(new_eoff); free(new_eargs); goto fail; }
      }
    }
  }

  /* 4. Commit atomically: remap call_args, calls[].vargc_val, switches, switch_cases. */
  for (unsigned j = 0; j < f->ncall_args; j++) {
    uint32_t ov = f->call_args[j].val;
    if (ov < old_nv && vmap[ov] != AIR_SSA_NONE) f->call_args[j].val = vmap[ov];
  }
  for (unsigned j = 0; j < f->ncalls; j++) {
    if (f->calls[j].has_vargc_val && f->calls[j].vargc_val < old_nv &&
        vmap[f->calls[j].vargc_val] != AIR_SSA_NONE)
      f->calls[j].vargc_val = vmap[f->calls[j].vargc_val];
  }
  for (unsigned s = 0; s < f->nswitches; s++) {
    unsigned t = f->switches[s].default_block;
    if (t < old_nb && bmap[t] != AIR_SSA_NONE) f->switches[s].default_block = bmap[t];
  }
  for (unsigned s = 0; s < f->nswitch_cases; s++) {
    unsigned t = f->switch_cases[s].block;
    if (t < old_nb && bmap[t] != AIR_SSA_NONE) f->switch_cases[s].block = bmap[t];
  }

  if (!f->vcap || new_nv <= f->vcap) {
    if (new_nv) memcpy(f->v, new_v, (size_t)new_nv * sizeof *new_v);
    free(new_v);
  } else {
    free(f->v); f->v = new_v; f->vcap = new_nv;
  }
  f->nv = new_nv;

  if (!f->bcap || new_nb <= f->bcap) {
    memcpy(f->block, new_b, (size_t)new_nb * sizeof *new_b);
    free(new_b);
  } else {
    free(f->block); f->block = new_b; f->bcap = new_nb;
  }
  f->nb = new_nb;

  if (new_eoff) {
    free(f->edge_arg_off); f->edge_arg_off = new_eoff; f->nedges = new_nedges; f->edge_cap = f->nedges + 1u;
    free(f->edge_args); f->edge_args = new_eargs; f->nedge_args = new_nargs; f->edge_arg_cap = new_nargs ? new_nargs : 1u;
  }
  if (new_lines) {
    if (!f->block_line_cap || new_nb <= f->block_line_cap) {
      if (new_nb) memcpy(f->block_lines, new_lines, (size_t)new_nb * sizeof(int));
      free(new_lines);
    } else {
      free(f->block_lines); f->block_lines = new_lines; f->block_line_cap = new_nb;
    }
  }
  if (out_vmap && old_nv) memcpy(out_vmap, vmap, (size_t)old_nv * sizeof *vmap);
  if (out_bmap && old_nb) memcpy(out_bmap, bmap, (size_t)old_nb * sizeof *bmap);
  free(vmap);
  free(bmap);
  return 1;
fail:
  free(vmap);
  free(bmap);
  free(new_v);
  free(new_b);
  free(new_lines);
  return 0;
}

static inline int air_ssa_compact(AirFunction *f) {
  return air_ssa_compact_ex(f, NULL, NULL, NULL, NULL);
}

/* Batch-hoist pure values to the end of dominating target blocks (e.g. LICM).
 * hoist_dst[i] == target_blk moves value i into target_blk; AIR_SSA_NONE keeps
 * it in place. Preserves relative order of hoisted values so def-use chains
 * hoisted together remain in valid topological order. */
static inline int air_ssa_apply_hoists(AirFunction *f, const uint32_t *hoist_dst) {
  if (!f || !f->nb || !f->nv || !hoist_dst) return 0;
  unsigned any = 0;
  for (uint32_t i = 0; i < f->nv; i++)
    if (hoist_dst[i] != AIR_SSA_NONE && hoist_dst[i] < f->nb) any++;
  if (!any) return 0;

  uint32_t *vmap = (uint32_t *)malloc(f->nv * sizeof(uint32_t));
  AirValue *new_v = (AirValue *)malloc(f->nv * sizeof(AirValue));
  AirBlock *new_b = (AirBlock *)malloc(f->nb * sizeof(AirBlock));
  if (!vmap || !new_v || !new_b) {
    free(vmap); free(new_v); free(new_b);
    return 0;
  }
  /* Bucket moves in reverse so each destination receives them in ID
   * order. Reuse the output block and map storage until it is filled. */
  for (uint32_t k = 0; k < f->nb; k++) new_b[k].end = AIR_SSA_NONE;
  for (uint32_t i = f->nv; i-- > 0;) {
    uint32_t dst = hoist_dst[i];
    vmap[i] = AIR_SSA_NONE;
    if (dst >= f->nb) continue;
    if (f->v[i].op == AIR_PHI) {
      free(vmap); free(new_v); free(new_b);
      return 0;
    }
    vmap[i] = new_b[dst].end;
    new_b[dst].end = i;
  }

  uint32_t new_nv = 0;
  for (uint32_t k = 0; k < f->nb; k++) {
    const AirBlock *ob = &f->block[k];
    uint32_t ps = air_block_param_start(ob);
    uint32_t new_ps = new_nv;
    for (uint32_t i = ps; i < ob->start; i++) {
      vmap[i] = new_nv;
      new_v[new_nv++] = f->v[i];
    }
    uint32_t new_start = new_nv;
    for (uint32_t i = ob->start; i < ob->end; i++) {
      if (hoist_dst[i] != AIR_SSA_NONE && hoist_dst[i] < f->nb) continue;
      vmap[i] = new_nv;
      new_v[new_nv++] = f->v[i];
    }
    /* Append hoisted values targeting block k in original ID order. */
    for (uint32_t i = new_b[k].end; i != AIR_SSA_NONE;) {
      uint32_t next = vmap[i];
      vmap[i] = new_nv;
      new_v[new_nv++] = f->v[i];
      i = next;
    }
    AirBlock nbk = *ob;
    nbk.param_start = new_ps;
    nbk.start = new_start;
    nbk.end = new_nv;
    new_b[k] = nbk;
  }
  if (new_nv != f->nv) {
    free(vmap); free(new_v); free(new_b);
    return 0;
  }

  /* Remap all operand references across values, terminators, edges, and calls. */
  for (uint32_t i = 0; i < new_nv; i++) {
    AirValue *v = &new_v[i];
    if (v->op == AIR_NOP || v->op == AIR_PHI) continue;
    if (v->op == AIR_CALL) {
      if (f->calls && (unsigned)v->aux < f->ncalls && !f->calls[v->aux].is_short &&
          v->a < f->nv && vmap[v->a] != AIR_SSA_NONE)
        v->a = vmap[v->a];
      continue;
    }
    int ar = air_val_inline_arity(v);
    if (ar >= 1 && v->a < f->nv && vmap[v->a] != AIR_SSA_NONE) v->a = vmap[v->a];
    if (ar >= 2 && v->b < f->nv && vmap[v->b] != AIR_SSA_NONE) v->b = vmap[v->b];
    if (ar >= 3 && v->c < f->nv && vmap[v->c] != AIR_SSA_NONE) v->c = vmap[v->c];
  }
  for (uint32_t k = 0; k < f->nb; k++) {
    if (air_exit_has_value(new_b[k].exit) && new_b[k].result < f->nv)
      new_b[k].result = vmap[new_b[k].result];
  }
  if (f->edge_args && f->nedge_args) {
    for (uint32_t a = 0; a < f->nedge_args; a++) {
      uint32_t val = f->edge_args[a];
      if (val != AIR_SSA_NONE && val < f->nv && vmap[val] != AIR_SSA_NONE)
        f->edge_args[a] = vmap[val];
    }
  }
  for (uint32_t ci = 0; ci < f->ncalls; ci++) {
    AirCall *c = &f->calls[ci];
    if (c->has_vargc_val && c->vargc_val < f->nv) c->vargc_val = vmap[c->vargc_val];
    for (uint32_t a = 0; a < c->nargs; a++) {
      uint32_t *vp = &f->call_args[c->arg_start + a].val;
      if (*vp < f->nv) *vp = vmap[*vp];
    }
  }

  memcpy(f->v, new_v, (size_t)new_nv * sizeof(AirValue));
  memcpy(f->block, new_b, (size_t)f->nb * sizeof(AirBlock));
  free(vmap); free(new_v); free(new_b);
  return 1;
}
