/* Dominated/alias load forwarding and redundant store elimination over
 * canonical AirSsa (`block_ssa_ir.h`) using AirAaFacts (`block_aa.h`) and
 * AirFlow dominators.
 *
 * Soundness invariants:
 *  - Cross-block forwarding from dominating block B_def to B_use requires
 *    an explicit CFG path-clobber proof: every intermediate block on any path
 *    from B_def to entry of B_use (including loop backedges re-entering B_use)
 *    must be proven not to alias the tracked memory key.
 *  - Volatile loads/stores, atomics, opaque calls, and unknown memory barriers
 *    block all forwarding and store elimination across them.
 *  - Narrow store-to-load forwarding (< 8B integer) emits an explicit
 *    AIR_ZEXT/AIR_SEXT unless the stored value is already width-normalized.
 */
#pragma once

#include "block_aa.h"
#include "block_ssa_ir.h"

typedef struct {
  unsigned loads_forwarded;
  unsigned store_to_load;
  unsigned redundant_stores;
  unsigned dead_stores;
} AirMemOptStats;

typedef enum {
  AIR_MEM_BASE_NONE  = 0,
  AIR_MEM_BASE_FRAME = 1, /* AIR_FRAME_ADDR + off */
  AIR_MEM_BASE_DATA  = 2, /* AIR_DATA_ADDR(aux) + off */
  AIR_MEM_BASE_VALUE = 3  /* arbitrary canonical SSA pointer + off */
} AirMemBaseKind;

typedef struct {
  uint8_t base_kind;  /* AirMemBaseKind */
  uint8_t width;      /* 1, 2, 4, or 8 */
  uint8_t is_signed;  /* (aux & 16) != 0 */
  uint8_t is_float;   /* (aux & 32) != 0 */
  AirValueId base_id; /* canonical SSA ID (VALUE) or data aux (DATA) or 0 (FRAME) */
  int64_t offset;
  uint32_t type_tag;
  AirType type;
} AirMemKey;

static inline int air_mem_add_i64_safe(int64_t *sum, int64_t delta, int sub) {
  if (sub) {
    if (delta == INT64_MIN) return 0;
    delta = -delta;
  }
  if ((delta > 0 && *sum > INT64_MAX - delta) ||
      (delta < 0 && *sum < INT64_MIN - delta))
    return 0;
  *sum += delta;
  return 1;
}

/* Decompose an SSA pointer expression into (base_kind, base_id, offset). */
static inline int air_mem_decompose_addr(const AirSsa *ssa, AirValueId addr_id,
                                         AirMemKey *out) {
  int64_t off = 0;
  AirValueId cur = air_ssa_root_const(ssa, addr_id);
  for (unsigned depth = 0; depth < 12u; depth++) {
    if (!cur || cur > ssa->nvals) return 0;
    const AirSsaVal *v = &ssa->vals[cur];
    if (v->dead) return 0;
    if (v->kind == AIR_SSA_KIND_PHI) {
      out->base_kind = AIR_MEM_BASE_VALUE;
      out->base_id = cur;
      out->offset = off;
      return 1;
    }
    if (v->op == AIR_COPY && !v->aux && v->symbol_kind == AIR_SYMBOL_NONE) {
      cur = air_ssa_root_const(ssa, v->a);
      continue;
    }
    if (v->op == AIR_FRAME_ADDR && v->symbol_kind == AIR_SYMBOL_NONE && !v->aux) {
      if (!air_mem_add_i64_safe(&off, (int64_t)v->imm, 0)) return 0;
      out->base_kind = AIR_MEM_BASE_FRAME;
      out->base_id = 0;
      out->offset = off;
      return 1;
    }
    if (v->op == AIR_DATA_ADDR && v->symbol_kind == AIR_SYMBOL_NONE) {
      if (!air_mem_add_i64_safe(&off, (int64_t)v->imm, 0)) return 0;
      out->base_kind = AIR_MEM_BASE_DATA;
      out->base_id = (AirValueId)(unsigned)v->aux;
      out->offset = off;
      return 1;
    }
    if ((v->op == AIR_ADD || v->op == AIR_SUB) && !v->aux &&
        v->symbol_kind == AIR_SYMBOL_NONE && air_int_width(v->type) == 64u) {
      uint64_t c = 0;
      if (air_ssa_is_const_i64(ssa, v->b, &c)) {
        if (!air_mem_add_i64_safe(&off, (int64_t)c, v->op == AIR_SUB)) return 0;
        cur = air_ssa_root_const(ssa, v->a);
        continue;
      }
      if (v->op == AIR_ADD && air_ssa_is_const_i64(ssa, v->a, &c)) {
        if (!air_mem_add_i64_safe(&off, (int64_t)c, 0)) return 0;
        cur = air_ssa_root_const(ssa, v->b);
        continue;
      }
    }
    out->base_kind = AIR_MEM_BASE_VALUE;
    out->base_id = cur;
    out->offset = off;
    return 1;
  }
  out->base_kind = AIR_MEM_BASE_VALUE;
  out->base_id = cur;
  out->offset = off;
  return 1;
}

static inline int air_mem_build_key(const AirSsa *ssa, const AirSsaVal *v,
                                    AirMemKey *out) {
  if (!v || (v->op != AIR_LOAD && v->op != AIR_STORE)) return 0;
  if (air_ssa_is_volatile(v) || ((unsigned)v->aux & ~(63u | AIR_MEM_VOLATILE)) != 0)
    return 0;
  unsigned w = (unsigned)v->aux & 15u;
  if (w != 1u && w != 2u && w != 4u && w != 8u) return 0;
  memset(out, 0, sizeof *out);
  if (!air_mem_decompose_addr(ssa, v->a, out)) return 0;
  out->width = (uint8_t)w;
  out->is_signed = (uint8_t)((v->aux & 16) != 0);
  out->is_float = (uint8_t)((v->aux & 32) != 0);
  out->type_tag = (uint32_t)v->imm;
  if (v->op == AIR_LOAD) {
    out->type = v->type;
  } else {
    AirValueId sv = air_ssa_root_const(ssa, v->b);
    if (!sv) return 0;
    out->type = ssa->vals[sv].type;
  }
  return 1;
}

static inline int air_mem_ranges_disjoint(int64_t off_a, unsigned w_a,
                                          int64_t off_b, unsigned w_b) {
  return !air_aa_ranges_overlap((AirFrameRange){off_a, w_a, 1},
                                (AirFrameRange){off_b, w_b, 1});
}

static inline int air_mem_may_alias(const AirSsa *ssa, const AirAaFacts *fa,
                                    const AirMemKey *a, uint32_t a_orig,
                                    const AirMemKey *b, uint32_t b_orig) {
  if (a->base_kind == b->base_kind && a->base_id == b->base_id) {
    if (air_mem_ranges_disjoint(a->offset, a->width, b->offset, b->width))
      return 0;
    return 1;
  }
  if ((a->base_kind == AIR_MEM_BASE_FRAME && b->base_kind == AIR_MEM_BASE_DATA) ||
      (a->base_kind == AIR_MEM_BASE_DATA && b->base_kind == AIR_MEM_BASE_FRAME))
    return 0;
  if (fa && fa->frame_no_escape) {
    if ((a->base_kind == AIR_MEM_BASE_FRAME && b->base_kind != AIR_MEM_BASE_FRAME) ||
        (b->base_kind == AIR_MEM_BASE_FRAME && a->base_kind != AIR_MEM_BASE_FRAME))
      return 0;
  }
  if (fa && a_orig && b_orig && ssa->src &&
      a_orig <= ssa->src->nv && b_orig <= ssa->src->nv) {
    AirAaAccess aa, ba;
    if (air_aa_access(fa, ssa->src, a_orig - 1u, &aa) &&
        air_aa_access(fa, ssa->src, b_orig - 1u, &ba) &&
        !air_aa_access_may_alias(fa, &aa, &ba))
      return 0;
  }
  return 1;
}

static inline int air_mem_inst_is_barrier(const AirSsa *ssa, const AirSsaVal *v) {
  if (air_ssa_is_volatile(v)) return 1;
  switch (v->op) {
  case AIR_LOAD:
  case AIR_STORE:
  case AIR_VGET:
  case AIR_VSET:
  case AIR_PREFETCH:
  case AIR_SDIV:
  case AIR_UDIV:
  case AIR_SMOD:
  case AIR_UMOD:
    return 0;
  case AIR_CALL: {
    const AirSsaCall *c = &ssa->calls[v->call_idx];
    return !c->desc.mem_read_only;
  }
  default:
    return air_has_side_effect(v->op) || air_simd_op_is_vec_store(v->op) ||
           v->op == AIR_MEMCPY_SMALL || v->op == AIR_MEMSET_SMALL ||
           v->op == AIR_X64_PAUSE;
  }
}

/* ---------------------------------------------------------------------------
 * Per-Block Memory Effect Summary & Path-Clobber Proof
 * ------------------------------------------------------------------------- */

typedef struct {
  AirMemKey key;
  uint32_t orig_id;
} AirMemStoreRec;

typedef struct {
  uint8_t *clobber_all;     /* nb: 1 if block has opaque memory barrier / overflow */
  uint8_t *clobber_nonframe;/* nb: 1 if block has non-frame-only call barrier */
  uint32_t *st_off;         /* nb + 1 */
  AirMemStoreRec *stores;
  uint32_t nstores;
  uint8_t nloads; /* saturated at 2 */
  uint8_t has_store;
  /* Scratch for backward path-clobber BFS. */
  uint32_t *vis_stamp;      /* nb */
  AirBlockId *vis_queue;    /* nb */
  uint32_t epoch;
  /* Consecutive inherited memory entries usually share the same defining
   * block. Reuse only the key-independent path shape, never alias answers. */
  AirBlockId path_def, path_use;
  unsigned path_count;
  uint8_t path_valid, path_ok;
} AirMemSummary;

static inline void air_mem_summary_free(AirMemSummary *ms) {
  free(ms->clobber_all);
  free(ms->clobber_nonframe);
  free(ms->st_off);
  free(ms->stores);
  free(ms->vis_stamp);
  free(ms->vis_queue);
  *ms = (AirMemSummary){0};
}

static inline int air_mem_summary_build(const AirSsa *ssa, const AirAaFacts *fa,
                                        AirMemSummary *ms) {
  *ms = (AirMemSummary){0};
  unsigned nb = ssa->nb;
  ms->clobber_all = (uint8_t *)calloc(nb, 1);
  ms->clobber_nonframe = (uint8_t *)calloc(nb, 1);
  ms->st_off = (uint32_t *)calloc((size_t)nb + 1u, sizeof *ms->st_off);
  ms->vis_stamp = (uint32_t *)calloc(nb, sizeof *ms->vis_stamp);
  ms->vis_queue = (AirBlockId *)malloc((size_t)nb * sizeof *ms->vis_queue);
  if (!ms->clobber_all || !ms->clobber_nonframe || !ms->st_off ||
      !ms->vis_stamp || !ms->vis_queue) {
    air_mem_summary_free(ms);
    return 0;
  }

  uint32_t total = 0, scap = 0;
  for (unsigned b = 0; b < nb; b++) {
    ms->st_off[b] = total;
    if (!ssa->flow.reachable[b]) continue;
    unsigned bcnt = 0;
    for (AirValueId id = ssa->blocks[b].first_inst; id; id = ssa->vals[id].next) {
      const AirSsaVal *v = &ssa->vals[id];
      if (v->dead) continue;
      if (v->op == AIR_LOAD) {
        if (ms->nloads < 2u) ms->nloads++;
      } else if (v->op == AIR_STORE) {
        ms->has_store = 1;
        AirMemKey k;
        if (bcnt >= 32u || !air_mem_build_key(ssa, v, &k)) {
          ms->clobber_all[b] = 1;
        } else {
          if (total == scap) {
            uint32_t nc = scap ? scap * 2u : 64u;
            AirMemStoreRec *ns = (AirMemStoreRec *)realloc(ms->stores, (size_t)nc * sizeof *ns);
            if (!ns) { air_mem_summary_free(ms); return 0; }
            ms->stores = ns;
            scap = nc;
          }
          ms->stores[total++] = (AirMemStoreRec){.key = k, .orig_id = v->orig_id};
          bcnt++;
        }
      } else if (v->op == AIR_CALL) {
        const AirSsaCall *c = &ssa->calls[v->call_idx];
        if (!c->desc.mem_read_only) {
          if (c->desc.frame_read_only && !c->desc.sysv_ret_abi &&
              fa && fa->frame_no_escape)
            ms->clobber_nonframe[b] = 1;
          else
            ms->clobber_all[b] = 1;
        } else if (c->desc.sysv_ret_abi) {
          ms->clobber_all[b] = 1;
        }
      } else if (air_mem_inst_is_barrier(ssa, v)) {
        ms->clobber_all[b] = 1;
      }
    }
  }
  ms->st_off[nb] = total;
  ms->nstores = total;
  return 1;
}

static inline int air_mem_block_clobbers(const AirSsa *ssa, const AirAaFacts *fa,
                                         const AirMemSummary *ms, AirBlockId b,
                                         const AirMemKey *key, uint32_t orig_id) {
  if (ms->clobber_all[b]) return 1;
  if (ms->clobber_nonframe[b] && key->base_kind != AIR_MEM_BASE_FRAME) return 1;
  for (uint32_t i = ms->st_off[b]; i < ms->st_off[b + 1u]; i++) {
    if (air_mem_may_alias(ssa, fa, key, orig_id, &ms->stores[i].key,
                          ms->stores[i].orig_id))
      return 1;
  }
  return 0;
}

/* Sound CFG path-clobber check: returns 1 iff NO block on ANY path from the
 * end of `def_blk` (which strictly dominates `use_blk`) to entry of `use_blk`
 * can clobber `key`. Any backedge cycle re-entering `use_blk` without passing
 * through `def_blk` visits `use_blk` itself and checks its stores/barriers. */
static inline int air_mem_path_unclobbered(const AirSsa *ssa,
                                           const AirAaFacts *fa,
                                           AirMemSummary *ms,
                                           AirBlockId def_blk,
                                           AirBlockId use_blk,
                                           const AirMemKey *key,
                                           uint32_t orig_id) {
  if (def_blk == use_blk) return 1;
  if (!ms->path_valid || ms->path_def != def_blk || ms->path_use != use_blk) {
    ms->path_valid = 1;
    ms->path_ok = 0;
    ms->path_def = def_blk;
    ms->path_use = use_blk;
    const AirFlow *g = &ssa->flow;
    if (!air_flow_dominates(g, def_blk, use_blk)) return 0;

    /* Bounded backward BFS. The exact same 64-block budget applies to
     * the unfiltered path, not just memory-effect blocks. A path that
     * exceeds it or crosses an unconditional barrier fails for every key. */
    uint32_t ep = ++ms->epoch;
    if (!ep) {
      memset(ms->vis_stamp, 0, (size_t)ssa->nb * sizeof *ms->vis_stamp);
      ep = ++ms->epoch;
    }
    unsigned qh = 0, qt = 0, effects = 0;
    for (unsigned j = g->roff[use_blk]; j < g->roff[use_blk + 1u]; j++) {
      AirBlockId p = g->from[j];
      if (!g->reachable[p] || p == def_blk || ms->vis_stamp[p] == ep) continue;
      if (qt == 64u) return 0;
      ms->vis_stamp[p] = ep;
      ms->vis_queue[qt++] = p;
    }
    while (qh < qt) {
      AirBlockId m = ms->vis_queue[qh++];
      if (ms->clobber_all[m]) return 0;
      /* Compact the already visited prefix; future queue entries are
       * untouched. Empty-effect blocks need not repeat alias work. */
      if (ms->clobber_nonframe[m] || ms->st_off[m] != ms->st_off[m + 1u])
        ms->vis_queue[effects++] = m;
      for (unsigned j = g->roff[m]; j < g->roff[m + 1u]; j++) {
        AirBlockId p = g->from[j];
        if (!g->reachable[p] || p == def_blk || ms->vis_stamp[p] == ep) continue;
        if (qt == 64u) return 0;
        ms->vis_stamp[p] = ep;
        ms->vis_queue[qt++] = p;
      }
    }
    ms->path_count = effects;
    ms->path_ok = 1;
  }
  if (!ms->path_ok) return 0;
  for (unsigned i = 0; i < ms->path_count; i++)
    if (air_mem_block_clobbers(ssa, fa, ms, ms->vis_queue[i], key, orig_id)) return 0;
  return 1;
}

/* ---------------------------------------------------------------------------
 * Dominator-Tree Available Memory Forwarding + Redundant/Dead Store Removal
 * ------------------------------------------------------------------------- */

enum { AIR_MEM_AVAIL_CAP = 64 };

typedef struct {
  AirMemKey key;
  AirValueId val;     /* SSA value known to be in memory */
  AirBlockId def_blk; /* block where this entry was established */
  uint32_t orig_id;   /* orig_id of defining load/store */
  uint8_t is_store;   /* 1 if established by AIR_STORE, 0 if by AIR_LOAD */
} AirMemEntry;

static inline int air_mem_val_already_extended(const AirSsa *ssa, AirValueId id,
                                               unsigned width, int is_signed) {
  id = air_ssa_root_const(ssa, id);
  if (!id) return 0;
  const AirSsaVal *v = &ssa->vals[id];
  if (v->kind != AIR_SSA_KIND_INST) return 0;
  if (v->op == AIR_IMM && v->symbol_kind == AIR_SYMBOL_NONE && !v->aux) {
    uint64_t norm = 0;
    if (air_eval_un(is_signed ? AIR_SEXT : AIR_ZEXT, (int)width, v->imm, &norm))
      return norm == v->imm;
  }
  if (!is_signed && v->op == AIR_ZEXT && (unsigned)v->aux <= width) return 1;
  if (is_signed && v->op == AIR_SEXT && (unsigned)v->aux <= width) return 1;
  if (v->op == AIR_LOAD && !air_ssa_is_volatile(v) && !(v->aux & 32)) {
    unsigned lw = (unsigned)v->aux & 15u;
    int ls = (v->aux & 16) != 0;
    if (lw == width && ls == is_signed) return 1;
  }
  return 0;
}

static inline int air_mem_same_location(const AirMemKey *a, const AirMemKey *b) {
  return a->base_kind == b->base_kind && a->base_id == b->base_id &&
         a->offset == b->offset && a->width == b->width;
}

/* Intra-block overwrite DSE: remove non-volatile stores overwritten by a later
 * covering store to the same (base, off) with no intervening aliasing read/barrier. */
static inline unsigned air_mem_dse_block_overwrites(AirSsa *ssa,
                                                    const AirAaFacts *fa) {
  unsigned removed = 0;
  for (unsigned b = 0; b < ssa->nb; b++) {
    if (!ssa->flow.reachable[b]) continue;
    AirMemStoreRec killed[32];
    unsigned nkilled = 0;
    for (AirValueId id = ssa->blocks[b].last_inst; id;) {
      AirValueId prev = ssa->vals[id].prev;
      AirSsaVal *v = &ssa->vals[id];
      /* Until an overwrite is recorded, a load/barrier can only remove
       * entries from an empty set. Do not construct alias keys for it. */
      if (v->dead || (!nkilled && v->op != AIR_STORE)) { id = prev; continue; }
      if (v->op == AIR_STORE) {
        AirMemKey k;
        if (!air_mem_build_key(ssa, v, &k)) {
          nkilled = 0;
          id = prev;
          continue;
        }
        int covered = 0;
        for (unsigned j = 0; j < nkilled; j++) {
          if (killed[j].key.base_kind == k.base_kind &&
              killed[j].key.base_id == k.base_id &&
              air_aa_ranges_contains(
                  (AirFrameRange){killed[j].key.offset, killed[j].key.width, 1},
                  (AirFrameRange){k.offset, k.width, 1})) {
            covered = 1;
            break;
          }
        }
        if (covered) {
          air_ssa_unlink_inst(ssa, id);
          v->dead = 1;
          ssa->uses_valid = 0;
          removed++;
          id = prev;
          continue;
        }
        if (nkilled < 32u)
          killed[nkilled++] = (AirMemStoreRec){.key = k, .orig_id = v->orig_id};
      } else if (v->op == AIR_LOAD) {
        AirMemKey lk;
        if (!air_mem_build_key(ssa, v, &lk)) {
          nkilled = 0;
        } else {
          unsigned keep = 0;
          for (unsigned j = 0; j < nkilled; j++) {
            if (!air_mem_may_alias(ssa, fa, &lk, v->orig_id,
                                   &killed[j].key, killed[j].orig_id))
              killed[keep++] = killed[j];
          }
          nkilled = keep;
        }
      } else if (air_mem_inst_is_barrier(ssa, v) || v->op == AIR_CALL ||
                 v->op == AIR_SDIV || v->op == AIR_UDIV ||
                 v->op == AIR_SMOD || v->op == AIR_UMOD) {
        /* Calls/traps/barriers may observe prior stores before overwriting. */
        nkilled = 0;
      }
      id = prev;
    }
  }
  return removed;
}

/* Whole-function private-frame dead-store elimination when frame_no_escape holds:
 * drop non-volatile stores to negative frame offsets whose byte range is never
 * read by any live load or wide memory op anywhere in the function. */
static inline unsigned air_mem_dse_private_frame(AirSsa *ssa,
                                                 const AirAaFacts *fa) {
  if (!fa || !fa->frame_no_escape) return 0;
  AirFrameRange reads[128];
  unsigned nreads = 0;
  for (unsigned b = 0; b < ssa->nb; b++) {
    if (!ssa->flow.reachable[b]) continue;
    for (AirValueId id = ssa->blocks[b].first_inst; id; id = ssa->vals[id].next) {
      const AirSsaVal *v = &ssa->vals[id];
      if (v->dead) continue;
      if (v->op == AIR_LOAD) {
        AirMemKey lk;
        if (!air_mem_build_key(ssa, v, &lk)) return 0;
        if (lk.base_kind == AIR_MEM_BASE_FRAME) {
          if (nreads >= 128u) return 0;
          reads[nreads++] = (AirFrameRange){lk.offset, lk.width, 1};
        }
        continue;
      }
      if (v->op == AIR_CALL) {
        const AirSsaCall *c = &ssa->calls[v->call_idx];
        if (!c->desc.frame_read_only && !c->desc.mem_read_only) {
          /* Non-escaping frame cannot be read by callee unless passed, which
           * frame_no_escape already ruled out; sysv_ret_abi only writes. */
        }
        continue;
      }
      if (v->op == AIR_MEMCPY_SMALL || v->op == AIR_MEMCMP_SMALL ||
          v->op == AIR_MEMCHR || v->op == AIR_STRLEN ||
          v->op == AIR_BYTE_XLAT || v->op == AIR_BYTE_SCAN_LUT || v->op == AIR_CUSE || v->op == AIR_STRCPY ||
          v->op == AIR_ATOMIC_RMW || v->op == AIR_ATOMIC_CAS ||
          v->op == AIR_V128_LOAD || v->op == AIR_V128_BIN_MEM ||
          v->op == AIR_V128_LANE_MEM || v->op == AIR_V256_LANE_MEM ||
          v->op == AIR_V128_FMA_ACCUM_MEM || v->op == AIR_X64_V256_CMP ||
          (v->op >= AIR_X64_V128_CMP && v->op <= AIR_X64_V128_MOVNTDQ) ||
          v->op == AIR_SVEC_LOAD) {
        return 0; /* conservative bailout on wide/special reads */
      }
    }
  }
  unsigned removed = 0;
  for (unsigned b = 0; b < ssa->nb; b++) {
    if (!ssa->flow.reachable[b]) continue;
    for (AirValueId id = ssa->blocks[b].first_inst; id;) {
      AirValueId nxt = ssa->vals[id].next;
      AirSsaVal *v = &ssa->vals[id];
      if (!v->dead && v->op == AIR_STORE) {
        AirMemKey sk;
        if (air_mem_build_key(ssa, v, &sk) &&
            sk.base_kind == AIR_MEM_BASE_FRAME && sk.offset < 0) {
          AirFrameRange sr = {sk.offset, sk.width, 1};
          int observed = 0;
          for (unsigned r = 0; r < nreads; r++) {
            if (air_aa_ranges_overlap(sr, reads[r])) { observed = 1; break; }
          }
          if (!observed) {
            air_ssa_unlink_inst(ssa, id);
            v->dead = 1;
            ssa->uses_valid = 0;
            removed++;
          }
        }
      }
      id = nxt;
    }
  }
  return removed;
}

static inline int air_mem_opt_ssa(AirSsa *ssa, const AirAaFacts *fa,
                                  AirMemOptStats *stats_out) {
  AirMemOptStats st = {0};
  if (!ssa || !ssa->flow.idom || !ssa->nb) {
    if (stats_out) *stats_out = st;
    return 0;
  }

  AirMemSummary ms;
  if (!air_mem_summary_build(ssa, fa, &ms)) {
    if (stats_out) *stats_out = st;
    return 0;
  }
  if ((!ms.has_store && ms.nloads < 2u) || (!ms.nloads && ms.nstores < 2u)) {
    air_mem_summary_free(&ms);
    if (stats_out) *stats_out = st;
    return 0;
  }

  /* Iterative dominator-tree walk with per-level saved available-memory table. */
  typedef struct {
    AirBlockId block;
    AirBlockId next_child;
    unsigned navail;
    AirMemEntry avail[AIR_MEM_AVAIL_CAP];
  } AirMemFrame;

  unsigned nb = ssa->nb;
  unsigned stack_cap = nb < 32u ? nb : 32u;
  AirMemFrame *stack = (AirMemFrame *)malloc((size_t)stack_cap * sizeof *stack);
  if (!stack) {
    air_mem_summary_free(&ms);
    if (stats_out) *stats_out = st;
    return 0;
  }

  const AirFlow *g = &ssa->flow;
  unsigned sp = 0;
  stack[sp++] = (AirMemFrame){.block = 0, .next_child = g->child[0], .navail = 0};

  /* Process block on entry, then descend to dom children. */
  unsigned processed_top = 0;
  while (sp) {
    AirMemFrame *fr = &stack[sp - 1u];
    if (processed_top < sp) {
      processed_top = sp;
      AirBlockId b = fr->block;
      AirMemEntry *avail = fr->avail;
      unsigned navail = fr->navail;

      /* Filter inherited entries from dominating ancestors against CFG path clobbers.
       * By induction on the dominator tree, every inherited entry in `avail` is
       * already proven unclobbered at exit of `parent = idom[b]`, and every path
       * from entry to `b` passes through `parent`. Therefore a SINGLE backward BFS
       * from `b`'s predecessors stopping at `parent` captures every intermediate
       * block (including backedge cycles re-entering `b`) for ALL entries at once! */
      if (b != 0 && navail) {
        AirBlockId parent_blk = g->idom[b];
        AirBlockId sole_pred = AIR_FLOW_NONE;
        unsigned rpreds = 0;
        for (unsigned j = g->roff[b]; j < g->roff[b + 1u]; j++) {
          AirBlockId p = g->from[j];
          if (!g->reachable[p]) continue;
          if (p != sole_pred) {
            sole_pred = p;
            rpreds++;
          }
        }
        if (!(rpreds == 1u && sole_pred == parent_blk)) {
          uint32_t ep = ++ms.epoch;
          if (!ep) {
            memset(ms.vis_stamp, 0, (size_t)nb * sizeof *ms.vis_stamp);
            ep = ++ms.epoch;
          }
          unsigned qh = 0, qt = 0, budget = 64u;
          int clob_all = 0, clob_nonframe = 0, overflow = 0;
          for (unsigned j = g->roff[b]; j < g->roff[b + 1u]; j++) {
            AirBlockId p = g->from[j];
            if (!g->reachable[p] || p == parent_blk || ms.vis_stamp[p] == ep) continue;
            ms.vis_stamp[p] = ep;
            ms.vis_queue[qt++] = p;
          }
          while (qh < qt) {
            if (!budget--) { overflow = 1; break; }
            AirBlockId m = ms.vis_queue[qh++];
            if (ms.clobber_all[m]) { clob_all = 1; break; }
            if (ms.clobber_nonframe[m]) clob_nonframe = 1;
            for (unsigned j = g->roff[m]; j < g->roff[m + 1u]; j++) {
              AirBlockId p = g->from[j];
              if (!g->reachable[p] || p == parent_blk || ms.vis_stamp[p] == ep) continue;
              ms.vis_stamp[p] = ep;
              ms.vis_queue[qt++] = p;
            }
          }
          if (overflow || clob_all) {
            navail = 0;
          } else {
            unsigned kept = 0;
            for (unsigned j = 0; j < navail; j++) {
              if (clob_nonframe && avail[j].key.base_kind != AIR_MEM_BASE_FRAME)
                continue;
              int clob = 0;
              for (unsigned mi = 0; mi < qt && !clob; mi++) {
                AirBlockId m = ms.vis_queue[mi];
                for (uint32_t si = ms.st_off[m]; si < ms.st_off[m + 1u]; si++) {
                  if (air_mem_may_alias(ssa, fa, &avail[j].key, avail[j].orig_id,
                                        &ms.stores[si].key, ms.stores[si].orig_id)) {
                    clob = 1;
                    break;
                  }
                }
              }
              if (!clob) avail[kept++] = avail[j];
            }
            navail = kept;
          }
        }
      }

      for (AirValueId id = ssa->blocks[b].first_inst; id;) {
        AirValueId nxt = ssa->vals[id].next;
        AirSsaVal *v = &ssa->vals[id];
        if (v->dead) { id = nxt; continue; }

        if (v->op == AIR_LOAD) {
          AirMemKey lk;
          if (!air_mem_build_key(ssa, v, &lk)) {
            if (air_ssa_is_volatile(v)) navail = 0;
            id = nxt;
            continue;
          }
          int hit_idx = -1;
          for (int j = (int)navail - 1; j >= 0; j--) {
            const AirMemEntry *e = &avail[j];
            if (!air_mem_same_location(&e->key, &lk)) continue;
            if (e->key.is_float != lk.is_float) continue;
            int same_type = (e->key.type == lk.type);
            int store32_fwd = (e->is_store && lk.width == 4u &&
                               air_int_width(e->key.type) == 32u &&
                               (air_int_width(lk.type) == 32u ||
                                air_int_width(lk.type) == 64u));
            if (!same_type && !store32_fwd) continue;
            if (!e->is_store && e->key.is_signed != lk.is_signed) continue;
            hit_idx = j;
            break;
          }
          if (hit_idx >= 0) {
            AirMemEntry e = avail[hit_idx];
            AirValueId rep = air_ssa_root(ssa, e.val);
            if (rep && !ssa->vals[rep].dead &&
                ssa->vals[rep].vec_bytes == v->vec_bytes) {
              if (ssa->vals[rep].type == v->type) {
                if (!e.is_store || lk.width == 8u || lk.is_float ||
                    (air_int_width(v->type) == 32u && lk.width == 4u) ||
                    air_mem_val_already_extended(ssa, rep, lk.width, lk.is_signed)) {
                  air_ssa_replace_with(ssa, id, rep);
                  st.loads_forwarded++;
                  if (e.is_store) st.store_to_load++;
                  id = nxt;
                  continue;
                }
                if (air_int_width(v->type) == 64u &&
                    air_int_width(ssa->vals[rep].type) == 64u &&
                    (lk.width == 1u || lk.width == 2u || lk.width == 4u)) {
                  /* Turn narrow store->load into register ZEXT/SEXT in place! */
                  v->op = lk.is_signed ? AIR_SEXT : AIR_ZEXT;
                  v->a = rep;
                  v->b = v->c = 0;
                  v->aux = (int)lk.width;
                  v->imm = 0;
                  v->orig_id = 0;
                  v->debug_location = 0;
                  ssa->uses_valid = 0;
                  st.loads_forwarded++;
                  st.store_to_load++;
                  id = nxt;
                  continue;
                }
              } else if (e.is_store && lk.width == 4u &&
                         air_int_width(ssa->vals[rep].type) == 32u) {
                if (air_int_width(v->type) == 64u) {
                  /* Forward 4-byte I32/U32 store to 4-byte I64/U64 load via SEXT/ZEXT! */
                  v->op = lk.is_signed ? AIR_SEXT : AIR_ZEXT;
                  v->a = rep;
                  v->b = v->c = 0;
                  v->aux = 4;
                  v->imm = 0;
                  v->orig_id = 0;
                  v->debug_location = 0;
                  ssa->uses_valid = 0;
                  st.loads_forwarded++;
                  st.store_to_load++;
                  id = nxt;
                  continue;
                } else if (air_int_width(v->type) == 32u) {
                  /* Forward 4-byte I32<->U32 store to load via register COPY. */
                  v->op = AIR_COPY;
                  v->a = rep;
                  v->b = v->c = 0;
                  v->aux = 0;
                  v->imm = 0;
                  v->orig_id = 0;
                  v->debug_location = 0;
                  ssa->uses_valid = 0;
                  st.loads_forwarded++;
                  st.store_to_load++;
                  id = nxt;
                  continue;
                }
              }
            }
          }
          if (navail == AIR_MEM_AVAIL_CAP) {
            memmove(avail, avail + 1, (AIR_MEM_AVAIL_CAP - 1u) * sizeof *avail);
            navail--;
          }
          avail[navail++] = (AirMemEntry){
              .key = lk, .val = id, .def_blk = b, .orig_id = v->orig_id, .is_store = 0};
        } else if (v->op == AIR_STORE) {
          AirMemKey sk;
          if (!air_mem_build_key(ssa, v, &sk)) {
            navail = 0;
            id = nxt;
            continue;
          }
          AirValueId sval = air_ssa_root(ssa, v->b);
          /* Redundant same-value store elimination: memory already holds exact sval! */
          int same_val = 0;
          uint64_t sc = 0;
          int sval_is_c = air_ssa_is_const_i64(ssa, sval, &sc);
          for (int j = (int)navail - 1; j >= 0; j--) {
            const AirMemEntry *e = &avail[j];
            if (!air_mem_same_location(&e->key, &sk)) continue;
            if (e->key.is_float != sk.is_float) continue;
            AirValueId ev = air_ssa_root(ssa, e->val);
            uint64_t ec = 0;
            if (ev == sval ||
                (sval_is_c && air_ssa_is_const_i64(ssa, ev, &ec) && ec == sc)) {
              same_val = 1;
              break;
            }
          }
          if (same_val) {
            air_ssa_unlink_inst(ssa, id);
            v->dead = 1;
            ssa->uses_valid = 0;
            st.redundant_stores++;
            id = nxt;
            continue;
          }
          /* Invalidate any may-alias entries, then install this store. */
          unsigned kept = 0;
          for (unsigned j = 0; j < navail; j++) {
            if (!air_mem_may_alias(ssa, fa, &avail[j].key, avail[j].orig_id,
                                   &sk, v->orig_id))
              avail[kept++] = avail[j];
          }
          navail = kept;
          if (navail == AIR_MEM_AVAIL_CAP) {
            memmove(avail, avail + 1, (AIR_MEM_AVAIL_CAP - 1u) * sizeof *avail);
            navail--;
          }
          avail[navail++] = (AirMemEntry){
              .key = sk, .val = sval, .def_blk = b, .orig_id = v->orig_id, .is_store = 1};
        } else if (v->op == AIR_CALL) {
          const AirSsaCall *c = &ssa->calls[v->call_idx];
          if (!c->desc.mem_read_only) {
            if (c->desc.frame_read_only && !c->desc.sysv_ret_abi &&
                fa && fa->frame_no_escape) {
              unsigned kept = 0;
              for (unsigned j = 0; j < navail; j++)
                if (avail[j].key.base_kind == AIR_MEM_BASE_FRAME)
                  avail[kept++] = avail[j];
              navail = kept;
            } else {
              navail = 0;
            }
          } else if (c->desc.sysv_ret_abi) {
            unsigned kept = 0;
            for (unsigned j = 0; j < navail; j++) {
              AirFrameRange frr = avail[j].key.base_kind == AIR_MEM_BASE_FRAME
                                      ? (AirFrameRange){avail[j].key.offset,
                                                        avail[j].key.width, 1}
                                      : air_aa_unknown();
              if (!aa_call_writes_home(&c->desc, frr))
                avail[kept++] = avail[j];
            }
            navail = kept;
          }
        } else if (navail && air_mem_inst_is_barrier(ssa, v)) {
          navail = 0;
        }
        id = nxt;
      }
      fr->navail = navail;
    }

    AirBlockId child = fr->next_child;
    if (child != AIR_FLOW_NONE) {
      fr->next_child = g->next[child];
      if (sp < nb) {
        if (sp == stack_cap) {
          unsigned nc = stack_cap * 2u;
          if (nc > nb) nc = nb;
          AirMemFrame *ns = (AirMemFrame *)realloc(stack, (size_t)nc * sizeof *ns);
          if (!ns) { sp--; if (processed_top > sp) processed_top = sp; continue; }
          stack = ns;
          stack_cap = nc;
          fr = &stack[sp - 1u];
        }
        AirMemFrame *cf = &stack[sp++];
        cf->block = child;
        cf->next_child = g->child[child];
        cf->navail = fr->navail;
        if (fr->navail)
          memcpy(cf->avail, fr->avail, fr->navail * sizeof *cf->avail);
      }
    } else {
      sp--;
      if (processed_top > sp) processed_top = sp;
    }
  }

  free(stack);
  int had_store = ms.has_store;
  air_mem_summary_free(&ms);

  /* Follow-up dead-store passes (exposed by forwarding). */
  if (had_store) {
    st.dead_stores += air_mem_dse_block_overwrites(ssa, fa);
    st.dead_stores += air_mem_dse_private_frame(ssa, fa);
  }

  if (stats_out) *stats_out = st;
  return (st.loads_forwarded + st.redundant_stores + st.dead_stores) != 0;
}
