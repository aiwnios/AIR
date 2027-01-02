#ifndef AIR_SSA_IV_SR_H
#define AIR_SSA_IV_SR_H

#include "block_iv_sr.h"
#include "ssa_edit.h"
#include "pass_state.h"

/* Append a derived byte offset column to an existing loop header. Build the
 * four affected arrays together so a failed allocation or verification leaves
 * the original function (including every physical edge ordinal) untouched. */
static inline int air_ssa_ivsr_column(AirFunction *f, uint32_t pre, uint32_t hdr,
                                      uint32_t latch, uint32_t entry, uint32_t back,
                                      uint32_t mul, uint64_t stride) {
  AirFunction t = *f;
  t.v = NULL; t.vcap = t.nv = 0;
  t.block = NULL; t.bcap = 0;
  t.edge_arg_off = t.edge_args = NULL;
  t.edge_cap = t.edge_arg_cap = t.nedge_args = 0;
  uint32_t *map = (uint32_t *)malloc(f->nv * sizeof(*map));
  if (!map || !air_ssa_b_reserve_v(&t, f->nv + 3u) ||
      !air_ssa_b_reserve_b(&t, f->nb) ||
      !air_ssa_b_reserve_edges(&t, f->nedges, f->nedge_args + 2u)) goto fail;

  AirType type = f->v[mul].type;
  uint32_t init = 0, phi = 0, next = 0;
  for (uint32_t k = 0; k < f->nb; k++) {
    const AirBlock *b = &f->block[k];
    AirBlock *d = &t.block[k];
    *d = *b;
    d->param_start = t.nv;
    for (uint32_t i = air_block_param_start(b); i < b->start; i++)
      t.v[map[i] = t.nv++] = f->v[i];
    if (k == hdr) {
      phi = t.nv++;
      t.v[phi] = (AirValue){.op=AIR_PHI, .type=type, .aux=(int)air_block_nparams(b)};
    }
    d->start = t.nv;
    for (uint32_t i = b->start; i < b->end; i++)
      if (i != mul) t.v[map[i] = t.nv++] = f->v[i];
    if (k == pre) {
      init = t.nv++;
      t.v[init] = (AirValue){.op=AIR_IMM, .type=type};
    }
    if (k == latch) {
      t.v[t.nv++] = (AirValue){.op=AIR_IMM, .type=type, .imm=stride};
      next = t.nv++;
    }
    d->end = t.nv;
  }
  map[mul] = phi;
  t.v[next] = (AirValue){.op=AIR_ADD, .type=type, .a=phi, .b=next-1u};
  AirSsaRemapCtx rm = {map, f->nv, 1};
  for (uint32_t i = 0; i < f->nv; i++)
    if (i != mul) air_val_walk_uses_mut(&t, map[i], air_ssa_remap_use_cb, &rm);
  for (uint32_t k = 0; k < t.nb; k++)
    if (air_exit_has_value(t.block[k].exit)) t.block[k].result = map[f->block[k].result];
  t.edge_arg_off[0] = 0;
  for (uint32_t e = 0; e < f->nedges; e++) {
    for (uint32_t j = f->edge_arg_off[e]; j < f->edge_arg_off[e+1]; j++) {
      uint32_t v = f->edge_args[j];
      t.edge_args[t.nedge_args++] = v == AIR_SSA_NONE ? v : map[v];
    }
    if (e == entry || e == back) t.edge_args[t.nedge_args++] = e == entry ? init : next;
    t.edge_arg_off[e+1] = t.nedge_args;
  }
  if (!rm.ok || !air_ssa_fn_verify(&t) || !air_valid(&t)) goto fail;
  free(f->v); free(f->block); free(f->edge_arg_off); free(f->edge_args);
  *f = t;
  free(map);
  return 1;
fail:
  free(map); free(t.v); free(t.block); free(t.edge_arg_off); free(t.edge_args);
  return 0;
}

static inline int air_ssa_ivsr_literal(const AirValue *v) {
  return v->op == AIR_IMM && !v->symbol_kind && !v->aux && !v->vec_bytes &&
         air_int_width(v->type);
}

/* Zero-based unit recurrences. Multiplication distributes over addition
 * modulo 2^64. Extending a 32-bit recurrence first requires a matching proof
 * on the update itself, never a flag on the scaled address. */
static inline void air_ssa_iv_sr(AirFunction *f, AirPassState *ps) {
  if (!air_ivsr_allowed(f) || f->ncalls || f->ncall_args || !f->edge_cap ||
      !f->edge_arg_cap || !f->nedge_args || f->nedge_args > UINT32_MAX-2u) return;
  for (uint32_t k = 0; k < f->nb; k++)
    if (f->block[k].exit == AIR_JMPI) return;
  const AirFlow *g = air_ps_flow_mode(ps, 0);
  const AirLoopInfo *li = g ? air_ps_loops(ps) : NULL;
  if (!li) return;
  for (uint32_t l = 0; l < li->nloops; l++) {
    const AirLoop *lp = &li->loops[l];
    if (lp->irreducible || lp->first_child != AIR_FLOW_NONE || !lp->single_latch ||
        lp->preheader == AIR_FLOW_NONE || lp->block_cnt > AIR_IVSR_MAX_LOOP_BLOCKS) continue;
    uint32_t h = lp->header, pre = lp->preheader, latch = li->latches[lp->latch_off];
    const AirBlock *hb = &f->block[h];
    if (!air_block_nparams(hb) || air_block_nparams(hb) >= 7) continue;
    if (g->roff[h+1] - g->roff[h] != 2u) continue;
    uint32_t entry = AIR_SSA_NONE, back = AIR_SSA_NONE;
    for (uint32_t p = g->roff[h]; p < g->roff[h+1]; p++) {
      uint32_t k = g->from[p];
      for (uint32_t j = g->off[k]; j < g->off[k+1]; j++) {
        if (g->to[j] != h) continue;
        uint32_t e = air_block_edge_first(&f->block[k]) + (j - g->off[k]);
        if (k == pre) entry = e;
        if (k == latch) back = e;
      }
    }
    if (entry >= f->nedges || back >= f->nedges) continue;
    for (uint32_t bi = 0; bi < lp->block_cnt; bi++) {
      const AirBlock *b = &f->block[li->blocks[lp->block_off + bi]];
      for (uint32_t i = b->start; i < b->end; i++) {
        const AirValue *m = &f->v[i];
        if (m->op != AIR_MUL || m->form != AIR_FORM_REG || m->mode || m->vec_bytes ||
            air_int_width(m->type) != 64 || !air_ssa_ivsr_literal(&f->v[m->b])) continue;
        uint64_t stride = f->v[m->b].imm;
        if (!stride || stride > INT32_MAX || air_ivsr_is_pow2_scale(stride)) continue;
        uint32_t id = m->a;
        const AirValue *x = &f->v[id];
        int ext = x->op == AIR_SEXT || x->op == AIR_ZEXT;
        if (ext && x->aux == 4 && !x->mode && x->form == AIR_FORM_REG) id = x->a;
        if (id < air_block_param_start(hb) || id >= hb->start || f->v[id].op != AIR_PHI ||
            air_int_width(f->v[id].type) != (ext ? 32 : 64)) continue;
        uint32_t col = id - air_block_param_start(hb);
        const AirValue *init = &f->v[f->edge_args[f->edge_arg_off[entry] + col]];
        if (init->op == AIR_COPY) init = &f->v[init->a];
        if (!air_ssa_ivsr_literal(init) || init->imm) continue;
        const AirValue *step = &f->v[f->edge_args[f->edge_arg_off[back] + col]];
        if (step->op != AIR_ADD || step->a != id || step->form != AIR_FORM_REG ||
            step->mode || step->type != f->v[id].type || !air_ssa_ivsr_literal(&f->v[step->b]) ||
            f->v[step->b].imm != 1) continue;
        if (ext && (x->op == AIR_ZEXT ? !(step->flags & AIR_FLAG_NUW) :
                                         !air_val_has_nsw32(step))) continue;
        if (air_ssa_ivsr_column(f, pre, h, latch, entry, back, i, stride)) {
          air_pass_invalidate(ps, AIR_MUT_ALL);
          if (getenv("AIR_IV_SR_TRACE"))
            fprintf(stderr, "iv-sr loops=1 derived_ivs=1 replaced=1 nv=%u nb=%u\n", f->nv, f->nb);
        }
        return;
      }
    }
  }
}
#endif
