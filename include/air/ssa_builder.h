/* Unified SSA Producer API & Structural/Dominance Verifier for AirFunction.
 *
 * Producer lifecycle:
 *   air_ssa_b_init(&b, &fn)
 *     -> air_ssa_b_block(&b, param_types, nparams, &param_ids)
 *     -> air_ssa_b_emit(&b, op, mode, type, form, a, b_op, c, aux, imm)
 *     -> air_ssa_b_result(&b, producer_id, ordinal, result_type)
 *     -> air_ssa_b_end_*(...)   // JNZ edge 0 = false, edge 1 = true
 *     -> air_ssa_b_seal(&b)     // seals CSR edge tables, marks ssa_mode=1, verifies
 *
 * Edge arguments:
 *   Every physical outgoing edge e of block k carries a tuple
 *   edge_args[edge_arg_off[e] .. edge_arg_off[e+1]) matching the destination
 *   block's parameter prefix (live AIR_PHI nodes, with UINT32_MAX holes for
 *   erased PHIs prior to compaction). */
#pragma once
#include "ir.h"
#include "op_meta.h"
#include "block_flow.h"
#include <stdlib.h>
#include <string.h>

enum { AIR_SSA_NONE = UINT32_MAX };

typedef struct {
  AirFunction *f;
  uint32_t cur_block;
  int in_block;
  int failed;
} AirSsaBuilder;

static inline void air_ssa_b_init(AirSsaBuilder *b, AirFunction *f) {
  if (!b) return;
  *b = (AirSsaBuilder){.f = f, .cur_block = AIR_SSA_NONE, .in_block = 0, .failed = 0};
  if (f) {
    f->ssa_mode = 1;
  }
}

static inline int air_ssa_b_reserve_v(AirFunction *f, uint32_t need) {
  if (need > AIR_MAX_VALUES) return 0;
  if (need <= f->vcap) return 1;
  uint32_t nc = f->vcap ? f->vcap : 64u;
  while (nc < need) nc = nc < (AIR_MAX_VALUES / 2u) ? nc * 2u : AIR_MAX_VALUES;
  AirValue *nv = (AirValue *)realloc(f->v, (size_t)nc * sizeof *nv);
  if (!nv) return 0;
  f->v = nv;
  f->vcap = nc;
  return 1;
}

static inline int air_ssa_b_reserve_b(AirFunction *f, uint32_t need) {
  if (need > AIR_MAX_BLOCKS) return 0;
  if (need <= f->bcap) return 1;
  uint32_t nc = f->bcap ? f->bcap : 16u;
  while (nc < need) nc = nc < (AIR_MAX_BLOCKS / 2u) ? nc * 2u : AIR_MAX_BLOCKS;
  AirBlock *nb = (AirBlock *)realloc(f->block, (size_t)nc * sizeof *nb);
  if (!nb) return 0;
  f->block = nb;
  f->bcap = nc;
  return 1;
}

static inline int air_ssa_b_reserve_edges(AirFunction *f, uint32_t need_edges,
                                          uint32_t need_args) {
  if (need_edges > AIR_FLOW_EDGE_LIMIT || need_args > AIR_MAX_VALUES) return 0;
  if (need_edges + 1u > f->edge_cap) {
    uint32_t nc = f->edge_cap ? f->edge_cap : 32u;
    while (nc < need_edges + 1u) nc *= 2u;
    uint32_t *p = (uint32_t *)realloc(f->edge_arg_off, (size_t)nc * sizeof *p);
    if (!p) return 0;
    if (!f->edge_cap) p[0] = 0u;
    f->edge_arg_off = p;
    f->edge_cap = nc;
  }
  if (need_args > f->edge_arg_cap) {
    uint32_t nc = f->edge_arg_cap ? f->edge_arg_cap : 64u;
    while (nc < need_args) nc *= 2u;
    uint32_t *p = (uint32_t *)realloc(f->edge_args, (size_t)nc * sizeof *p);
    if (!p) return 0;
    f->edge_args = p;
    f->edge_arg_cap = nc;
  }
  return 1;
}

/* Pre-declare a block ID so forward branches can target it before its body is emitted. */
static inline uint32_t air_ssa_b_reserve_block_id(AirSsaBuilder *b) {
  if (!b || !b->f || b->failed) return AIR_SSA_NONE;
  AirFunction *f = b->f;
  if (!air_ssa_b_reserve_b(f, f->nb + 1u)) { b->failed = 1; return AIR_SSA_NONE; }
  uint32_t id = f->nb++;
  f->block[id] = (AirBlock){.edge_first = AIR_SSA_NONE};
  return id;
}

/* Begin emitting block `blk_id` (or allocate a fresh block if AIR_SSA_NONE) with
 * `nparams` typed block parameters (AIR_PHI). Returns block ID or AIR_SSA_NONE. */
static inline uint32_t air_ssa_b_begin_block_id(AirSsaBuilder *b, uint32_t blk_id,
                                                const AirType *param_types,
                                                const uint8_t *param_vec_bytes,
                                                uint32_t nparams,
                                                uint32_t *out_param_ids,
                                                int line) {
  if (!b || !b->f || b->failed || b->in_block) return AIR_SSA_NONE;
  AirFunction *f = b->f;
  if (blk_id == AIR_SSA_NONE) {
    blk_id = air_ssa_b_reserve_block_id(b);
    if (blk_id == AIR_SSA_NONE) return AIR_SSA_NONE;
  } else if (blk_id >= f->nb) {
    b->failed = 1;
    return AIR_SSA_NONE;
  }
  if (nparams && !air_ssa_b_reserve_v(f, f->nv + nparams)) {
    b->failed = 1;
    return AIR_SSA_NONE;
  }
  uint32_t pstart = f->nv;
  for (uint32_t i = 0; i < nparams; i++) {
    uint32_t pid = f->nv++;
    f->v[pid] = (AirValue){
      .op = AIR_PHI,
      .type = param_types ? param_types[i] : AIR_U64,
      .vec_bytes = param_vec_bytes ? param_vec_bytes[i] : 0,
      .aux = (int)i,
      .line = line
    };
    if (out_param_ids) out_param_ids[i] = pid;
  }
  AirBlock *blk = &f->block[blk_id];
  blk->param_start = pstart;
  blk->start = f->nv;
  blk->end = f->nv;
  blk->edge_first = AIR_SSA_NONE;
  blk->flags = nparams ? AIR_BLOCK_HAS_PARAMS : 0u;
  if (line) air_block_set_line(f, blk_id, line);
  b->cur_block = blk_id;
  b->in_block = 1;
  return blk_id;
}

static inline uint32_t air_ssa_b_block(AirSsaBuilder *b, const AirType *param_types,
                                       uint32_t nparams, uint32_t *out_param_ids) {
  return air_ssa_b_begin_block_id(b, AIR_SSA_NONE, param_types, NULL, nparams, out_param_ids, 0);
}

/* Emit one instruction into the current open block. */
static inline uint32_t air_ssa_b_emit_val(AirSsaBuilder *b, AirValue v) {
  if (!b || !b->f || b->failed || !b->in_block) return AIR_SSA_NONE;
  AirFunction *f = b->f;
  if (!air_ssa_b_reserve_v(f, f->nv + 1u)) { b->failed = 1; return AIR_SSA_NONE; }
  uint32_t id = f->nv++;
  f->v[id] = v;
  f->block[b->cur_block].end = f->nv;
  return id;
}

static inline uint32_t air_ssa_b_emit(AirSsaBuilder *b, AirOp op, uint16_t mode,
                                      AirType type, uint16_t form,
                                      uint32_t a, uint32_t b_op, uint32_t c,
                                      int aux, uint64_t imm) {
  return air_ssa_b_emit_val(b, (AirValue){
    .op = op, .type = type, .a = a, .b = b_op, .c = c,
    .aux = aux, .imm = imm, .mode = mode, .form = form
  });
}

/* Extract extra result ordinal `k >= 1` from a multi-result producer in the same block. */
static inline uint32_t air_ssa_b_result(AirSsaBuilder *b, uint32_t producer,
                                        uint32_t ordinal, AirType type) {
  if (!b || !b->f || b->failed || !b->in_block || ordinal == 0) return AIR_SSA_NONE;
  return air_ssa_b_emit_val(b, (AirValue){
    .op = AIR_RESULT, .type = type, .a = producer, .aux = (int)ordinal
  });
}

/* Indexed memory helpers (form encodes scale + index extension; imm carries disp). */
static inline uint32_t air_ssa_b_load_indexed(AirSsaBuilder *b, AirType res_type,
                                              uint32_t base, uint32_t index,
                                              unsigned scale_log2, AirIdxExt idx_ext,
                                              int32_t disp, AirMemAccess access) {
  if (!b || !b->f || b->failed) return AIR_SSA_NONE;
  if (scale_log2 > 3 || (unsigned)idx_ext > AIR_IDX_EXT_ZEXT16) {
    b->failed = 1;
    return AIR_SSA_NONE;
  }
  uint16_t aid = air_intern_access(b->f, access);
  if (!aid) { b->failed = 1; return AIR_SSA_NONE; }
  int has_idx = (index != AIR_SSA_NONE);
  uint16_t form = air_form_pack(has_idx ? AIR_FORM_INDEXED : AIR_FORM_BASE_DISP,
                                scale_log2, idx_ext, has_idx);
  int aux = (int)(access.width & 15u) |
            ((access.flags & AIR_ACCESS_SIGNED) ? 16 : 0) |
            ((access.flags & AIR_ACCESS_FLOAT) ? 32 : 0) |
            ((access.flags & AIR_ACCESS_VOLATILE) ? AIR_MEM_VOLATILE : 0);
  AirValue v = {.op = AIR_LOAD, .type = res_type, .a = base,
                .b = has_idx ? index : 0u, .aux = aux, .form = form, .access_id = aid};
  air_val_set_disp(&v, disp);
  return air_ssa_b_emit_val(b, v);
}

static inline uint32_t air_ssa_b_store_indexed(AirSsaBuilder *b, uint32_t base,
                                               uint32_t index, uint32_t data,
                                               unsigned scale_log2, AirIdxExt idx_ext,
                                               int32_t disp, AirMemAccess access) {
  if (!b || !b->f || b->failed) return AIR_SSA_NONE;
  if (scale_log2 > 3 || (unsigned)idx_ext > AIR_IDX_EXT_ZEXT16) {
    b->failed = 1;
    return AIR_SSA_NONE;
  }
  uint16_t aid = air_intern_access(b->f, access);
  if (!aid) { b->failed = 1; return AIR_SSA_NONE; }
  int has_idx = (index != AIR_SSA_NONE);
  uint16_t form = air_form_pack(has_idx ? AIR_FORM_INDEXED : AIR_FORM_BASE_DISP,
                                scale_log2, idx_ext, has_idx);
  int aux = (int)(access.width & 15u) |
            ((access.flags & AIR_ACCESS_FLOAT) ? 32 : 0) |
            ((access.flags & AIR_ACCESS_VOLATILE) ? AIR_MEM_VOLATILE : 0);
  AirValue v = {.op = AIR_STORE, .type = AIR_U64, .a = base,
                .b = has_idx ? index : data,
                .c = has_idx ? data : 0u,
                .aux = aux, .form = form, .access_id = aid};
  air_val_set_disp(&v, disp);
  return air_ssa_b_emit_val(b, v);
}

/* Append one outgoing edge's argument tuple and return its physical edge index. */
static inline uint32_t air_ssa_b_push_edge_args(AirSsaBuilder *b,
                                                const uint32_t *args,
                                                uint32_t nargs) {
  AirFunction *f = b->f;
  if (!air_ssa_b_reserve_edges(f, f->nedges + 1u, f->nedge_args + nargs)) {
    b->failed = 1;
    return AIR_SSA_NONE;
  }
  uint32_t e = f->nedges++;
  if (e == 0) f->edge_arg_off[0] = 0u;
  uint32_t off = f->edge_arg_off[e];
  for (uint32_t i = 0; i < nargs; i++)
    f->edge_args[off + i] = args[i];
  f->nedge_args = off + nargs;
  f->edge_arg_off[e + 1u] = f->nedge_args;
  return e;
}

static inline int air_ssa_b_end_jmp(AirSsaBuilder *b, uint32_t target,
                                    const uint32_t *args, uint32_t nargs) {
  if (!b || !b->f || b->failed || !b->in_block) return 0;
  AirBlock *blk = &b->f->block[b->cur_block];
  blk->end = b->f->nv;
  blk->exit = AIR_JMP;
  blk->target = target;
  blk->result = 0;
  uint32_t e = air_ssa_b_push_edge_args(b, args, nargs);
  if (e == AIR_SSA_NONE) return 0;
  blk->edge_first = e;
  blk->flags |= AIR_BLOCK_HAS_EDGES;
  b->in_block = 0;
  b->cur_block = AIR_SSA_NONE;
  return 1;
}

/* JNZ terminator: false arm first (edge 0), true arm second (edge 1).
 * Matches air_flow_edge_at(f, k, 0) == false, air_flow_edge_at(f, k, 1) == true. */
static inline int air_ssa_b_end_jnz(AirSsaBuilder *b, uint32_t cond,
                                    uint32_t false_target, const uint32_t *false_args, uint32_t nfalse,
                                    uint32_t true_target, const uint32_t *true_args, uint32_t ntrue) {
  if (!b || !b->f || b->failed || !b->in_block) return 0;
  AirBlock *blk = &b->f->block[b->cur_block];
  blk->end = b->f->nv;
  air_block_set_jnz(blk, cond, true_target, false_target);
  uint32_t e0 = air_ssa_b_push_edge_args(b, false_args, nfalse);
  uint32_t e1 = air_ssa_b_push_edge_args(b, true_args, ntrue);
  if (e0 == AIR_SSA_NONE || e1 == AIR_SSA_NONE) return 0;
  blk->edge_first = e0;
  blk->flags |= AIR_BLOCK_HAS_EDGES;
  b->in_block = 0;
  b->cur_block = AIR_SSA_NONE;
  return 1;
}

static inline int air_ssa_b_end_ret(AirSsaBuilder *b, uint32_t val) {
  if (!b || !b->f || b->failed || !b->in_block) return 0;
  AirBlock *blk = &b->f->block[b->cur_block];
  blk->end = b->f->nv;
  blk->exit = AIR_RET;
  blk->result = val;
  blk->target = 0;
  blk->edge_first = AIR_SSA_NONE;
  b->in_block = 0;
  b->cur_block = AIR_SSA_NONE;
  return 1;
}

static inline int air_ssa_b_end_trap(AirSsaBuilder *b) {
  if (!b || !b->f || b->failed || !b->in_block) return 0;
  AirBlock *blk = &b->f->block[b->cur_block];
  blk->end = b->f->nv;
  blk->exit = AIR_TRAP;
  blk->result = 0;
  blk->target = 0;
  blk->edge_first = AIR_SSA_NONE;
  b->in_block = 0;
  b->cur_block = AIR_SSA_NONE;
  return 1;
}

/* ---------------------------------------------------------------------------
 * Unified SSA Verifier directly on AirFunction
 *
 * Checks:
 *  1. Block parameter/instruction ranges partition f->v[] cleanly.
 *  2. Parameter region [param_start..start) holds only AIR_PHI or AIR_NOP.
 *  3. Instruction region [start..end) holds no AIR_PHI; modes/forms valid.
 *  4. Zero live references to AIR_NOP tombstones anywhere (insts, calls,
 *     terminators, edge tuples).
 *  5. Dominance at every instruction/call/terminator use AND at predecessor
 *     exit for every incoming edge argument.
 *  6. Exact physical edge coverage, tuple arity, and parameter type match.
 * ------------------------------------------------------------------------- */

typedef struct {
  const AirFunction *f;
  const AirFlow *flow;
  const uint32_t *val_blk;
  uint32_t cur_blk;
  uint32_t cur_id;
  int ok;
} AirSsaVerifyCtx;

static inline int air_ssa_def_dominates_use(const AirFunction *f, const AirFlow *flow,
                                            const uint32_t *val_blk,
                                            uint32_t def_id, uint32_t use_blk,
                                            uint32_t use_id) {
  if (def_id >= f->nv) return 0;
  if (f->v[def_id].op == AIR_NOP) return 0; /* reject live ref to tombstone */
  uint32_t db = val_blk[def_id];
  if (db == AIR_SSA_NONE || db >= f->nb) return 0;
  if (db == use_blk) {
    return use_id == AIR_SSA_NONE ? 1 : (def_id < use_id);
  }
  return flow && flow->idom && air_flow_dominates(flow, db, use_blk);
}

static inline void air_ssa_verify_use_cb(uint32_t *slot, AirOperandRole role, void *ctx) {
  AirSsaVerifyCtx *vc = (AirSsaVerifyCtx *)ctx;
  (void)role;
  if (!vc->ok) return;
  if (!air_ssa_def_dominates_use(vc->f, vc->flow, vc->val_blk,
                                 *slot, vc->cur_blk, vc->cur_id))
    vc->ok = 0;
}

static inline int air_ssa_fn_verify_flow(const AirFunction *f, const AirFlow *opt_flow) {
  if (!f || !f->nb || !f->block || (f->nv && !f->v)) return 0;
  AirFlow owned = {0};
  const AirFlow *flow = opt_flow;
  uint32_t *val_blk = (uint32_t *)malloc((f->nv ? f->nv : 1u) * sizeof(uint32_t));
  if (!val_blk) return 0;
  for (uint32_t i = 0; i < f->nv; i++) val_blk[i] = AIR_SSA_NONE;

  /* 1. Validate block ranges & assign owning block to every parameter and inst. */
  for (uint32_t k = 0; k < f->nb; k++) {
    const AirBlock *b = &f->block[k];
    uint32_t ps = air_block_param_start(b);
    if (ps > b->start || b->start > b->end || b->end > f->nv) goto fail;
    for (uint32_t i = ps; i < b->start; i++) {
      if (f->v[i].op != AIR_PHI && f->v[i].op != AIR_NOP) goto fail;
      if (val_blk[i] != AIR_SSA_NONE) goto fail;
      val_blk[i] = k;
    }
    for (uint32_t i = b->start; i < b->end; i++) {
      if (f->v[i].op == AIR_PHI) goto fail;
      if (!air_op_mode_valid(&f->v[i]) || !air_val_access_valid(f, &f->v[i])) goto fail;
      if (val_blk[i] != AIR_SSA_NONE) goto fail;
      val_blk[i] = k;
    }
  }

  /* Build dominators if caller did not supply an indexed AirFlow. */
  if (!flow || !flow->idom) {
    /* Build AirFlow manually honoring param_start..end blocks cleanly. */
    if (!air_flow_build_mode(f, &owned, NULL, 0, 0)) {
      /* air_flow_build_mode requires contiguous start==prev_end; for blocks with
       * params [param_start..start), check edge topology directly if needed. */
      air_flow_free(&owned);
      /* Construct an AirFlow over block topology directly. */
      AirFunction tmp = *f;
      AirBlock *tb = (AirBlock *)malloc((size_t)f->nb * sizeof *tb);
      if (!tb) goto fail;
      for (uint32_t k = 0; k < f->nb; k++) {
        tb[k] = f->block[k];
        tb[k].start = air_block_param_start(&f->block[k]);
      }
      tmp.block = tb;
      int built = air_flow_build_mode(&tmp, &owned, NULL, 0, 0) &&
                  air_flow_index(&owned);
      free(tb);
      if (!built) goto fail;
    } else if (!air_flow_index(&owned)) {
      goto fail;
    }
    flow = &owned;
  }

  /* 2. Check dominance, RESULT pairing, and non-tombstone uses in every reachable block. */
  for (uint32_t k = 0; k < f->nb; k++) {
    if (!flow->reachable[k]) continue;
    const AirBlock *b = &f->block[k];
    for (uint32_t i = b->start; i < b->end; i++) {
      const AirValue *v = &f->v[i];
      if (v->op == AIR_NOP) continue;
      if (v->op == AIR_RESULT) {
        if (v->a >= i || val_blk[v->a] != k) goto fail;
        AirOpMeta pm = air_op_meta(f->v[v->a].op);
        if (!(pm.effects & AIR_EFF_MULTI_RES) ||
            v->aux < 1 || (unsigned)v->aux >= pm.nresults)
          goto fail;
      }
      AirSsaVerifyCtx vc = {f, flow, val_blk, k, i, 1};
      air_val_walk_uses_mut((AirFunction *)f, i, air_ssa_verify_use_cb, &vc);
      if (!vc.ok) goto fail;
    }
    if (air_exit_has_value(b->exit)) {
      if (!air_ssa_def_dominates_use(f, flow, val_blk, b->result, k, AIR_SSA_NONE))
        goto fail;
    }
  }

  /* 3. Verify outgoing physical edges & argument tuples against destination PHIs,
   *    and enforce global uniqueness of physical edge IDs across all blocks. */
  uint8_t *edge_seen = f->nedges ? (uint8_t *)calloc(f->nedges, 1) : NULL;
  if (f->nedges && !edge_seen) goto fail;
  for (uint32_t k = 0; k < f->nb; k++) {
    const AirBlock *b = &f->block[k];
    unsigned ned = 0;
    if (!air_flow_edge_count(f, k, 0, 0, &ned)) { free(edge_seen); goto fail; }
    uint32_t ef = air_block_edge_first(b);
    if (ef != AIR_SSA_NONE) {
      if (!f->edge_arg_off || ef > f->nedges || ned > f->nedges - ef) {
        free(edge_seen); goto fail;
      }
      for (unsigned j = 0; j < ned; j++) {
        uint32_t e = ef + j;
        if (edge_seen[e]) { free(edge_seen); goto fail; } /* duplicate physical edge ID */
        edge_seen[e] = 1;
      }
    }
    if (!flow->reachable[k]) continue;
    for (unsigned j = 0; j < ned; j++) {
      unsigned dst = air_flow_edge_at(f, k, j, NULL, 0);
      if (dst >= f->nb) { free(edge_seen); goto fail; }
      const AirBlock *db = &f->block[dst];
      uint32_t dparams = air_block_nparams(db);
      if (ef != AIR_SSA_NONE) {
        uint32_t e = ef + j;
        uint32_t a0 = f->edge_arg_off[e], a1 = f->edge_arg_off[e + 1u];
        if (a1 < a0 || a1 > f->nedge_args) { free(edge_seen); goto fail; }
        uint32_t nargs = a1 - a0;
        if (nargs != dparams) { free(edge_seen); goto fail; }
        uint32_t dps = air_block_param_start(db);
        for (uint32_t p = 0; p < dparams; p++) {
          const AirValue *pv = &f->v[dps + p];
          uint32_t arg = f->edge_args[a0 + p];
          if (pv->op == AIR_NOP) {
            if (arg != AIR_SSA_NONE) { free(edge_seen); goto fail; } /* erased PHI column must be tombstoned */
            continue;
          }
          if (arg == AIR_SSA_NONE ||
              !air_ssa_def_dominates_use(f, flow, val_blk, arg, k, AIR_SSA_NONE)) {
            free(edge_seen); goto fail;
          }
          if (f->v[arg].type != pv->type) { free(edge_seen); goto fail; }
          if (pv->type == AIR_SVEC && f->v[arg].vec_bytes != pv->vec_bytes) {
            free(edge_seen); goto fail;
          }
        }
      } else {
        /* Blocks without HAS_EDGES may only jump to parameter-free blocks. */
        if (dparams != 0) { free(edge_seen); goto fail; }
      }
    }
  }
  free(edge_seen);

  free(val_blk);
  air_flow_free(&owned);
  return 1;
fail:
  free(val_blk);
  air_flow_free(&owned);
  return 0;
}

static inline int air_ssa_fn_verify(const AirFunction *f) {
  return air_ssa_fn_verify_flow(f, NULL);
}

static inline int air_ssa_b_seal(AirSsaBuilder *b) {
  if (!b || !b->f || b->failed || b->in_block) return 0;
  b->f->ssa_mode = 1;
  return air_ssa_fn_verify(b->f);
}
