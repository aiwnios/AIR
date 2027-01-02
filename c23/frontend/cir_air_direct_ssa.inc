/* Direct CIR -> Unified SSA AirFunction importer.
 *
 * CIR already knows every immutable cross-block value and every private
 * promoted scalar local (`virtual_local`) with definite assignment. Instead
 * of emitting AIR_VGET / AIR_VSET, building AirSsa, destroying SSA, and
 * reconstructing AirCross, this module:
 *   1. Computes CIR CFG dominators & IDF PHI sites once directly over CirFn.
 *   2. Emits typed AIR_PHI block parameters into block[k].param_start..start.
 *   3. Reuses immutable cross-block CIR value IDs directly (zero VGET/VSET).
 *   4. Tracks reaching SSA values per virtual_local (zero VGET/VSET).
 *   5. Populates f->edge_arg_off[] / f->edge_args[] matching AirFlow physical
 *      edges (JNZ edge 0 = false, edge 1 = true), sets f->ssa_mode = 1, and
 *      verifies dominance, edge arity, and types via air_ssa_fn_verify(). */

#include "air/ssa_builder.h"

static inline int cir_direct_ssa_env_enabled(void) {
  static int cached = -1;
  int v = __atomic_load_n(&cached, __ATOMIC_ACQUIRE);
  if (__builtin_expect(v >= 0, 1)) return v;
  const char *e = getenv("AIR_DIRECT_SSA");
  v = (e && !strcmp(e, "0")) ? 0 : 1;
  __atomic_store_n(&cached, v, __ATOMIC_RELEASE);
  return v;
}

static inline int cir_direct_ssa_trace_enabled(void) {
  static int cached = -1;
  int v = __atomic_load_n(&cached, __ATOMIC_ACQUIRE);
  if (__builtin_expect(v >= 0, 1)) return v;
  const char *e = getenv("AIR_DIRECT_SSA_TRACE");
  v = (e && !strcmp(e, "1")) ? 1 : 0;
  __atomic_store_n(&cached, v, __ATOMIC_RELEASE);
  return v;
}

static bool cir_direct_ssa_dom(const CirDirectSsa *ds, unsigned a, unsigned b) {
  if (a == b) return true;
  if (!ds->reach[a] || !ds->reach[b]) return false;
  unsigned cur = b, guard = 0;
  while (cur != a && cur != 0 && guard++ < ds->nb) {
    unsigned p = ds->idom[cur];
    if (p == cur || p >= ds->nb) return false;
    cur = p;
  }
  return cur == a;
}

static bool cir_direct_ssa_reject(const Fn *s, const char *why) {
  if (cir_direct_ssa_trace_enabled())
    fprintf(stderr, "direct-ssa-skip %s: %s\n", s->src ? s->src->name : "?", why);
  return false;
}

/* Plan direct SSA emission on CIR before AirFunction blocks are emitted.
 * Returns true if the entire function can be emitted directly into unified
 * SSA AirFunction with zero VGET/VSET for promoted scalars & exports. */
static bool cir_direct_ssa_plan(Fn *s, CirDirectSsa *ds) {
  *ds = (CirDirectSsa){0};
  const CirFn *c = s->src;
  if (!cir_direct_ssa_env_enabled()) return false;
  if (s->target != CIR_TARGET_X86_64 || !s->f.is_aot) return cir_direct_ssa_reject(s, "target/aot");
  if (!c || c->len < 2 || c->len > CIR_DSSA_MAX_BLOCKS) return cir_direct_ssa_reject(s, "nb");
  if (c->has_alloca || c->gnu_setjmp || c->variadic || c->ms_abi || c->preserve_none)
    return cir_direct_ssa_reject(s, "abi/special");
  if (s->placement || s->pair || s->regword_local || s->memret || s->f.sysv_ret_abi ||
      s->f.x64_debug || s->f.nasms || s->f.npins || s->f.bc_fail_fn || s->pgo_mode ||
      s->has_vector_ops || s->dispatch_word || s->tail_source ||
      s->has_wide_int || s->dispatch_raw_call || s->vmem)
    return cir_direct_ssa_reject(s, "lowering-feature");

  unsigned nb = (unsigned)c->len;
  if (s->f.nb != nb) return cir_direct_ssa_reject(s, "f-nb-mismatch");
  ds->nb = nb;

  /* 1. Check CFG simplicity (only JUMP/BRANCH/RETURN/UNREACHABLE, no ASM/LADDR/JMPI). */
  uint16_t succ_cnt[CIR_DSSA_MAX_BLOCKS] = {0};
  uint16_t succ[CIR_DSSA_MAX_BLOCKS][2];
  uint16_t pred_cnt[CIR_DSSA_MAX_BLOCKS] = {0};
  uint16_t pred[CIR_DSSA_MAX_BLOCKS][16];

  for (unsigned b = 0; b < nb; b++) {
    const CirBlock *cb = &c->blocks[b];
    if (!cb->len) return cir_direct_ssa_reject(s, "empty-block");
    for (size_t k = 0; k < cb->len; k++) {
      CirOp op = cb->inst[k].op;
      if (op == CIR_ASM || op == CIR_INDIRECT_JUMP || op == CIR_SWITCH ||
          op == CIR_LABEL_ADDR || op == CIR_LABEL_MARK || op == CIR_ALLOCA ||
          op == CIR_VLA_ALLOC || op == CIR_STACK_SAVE || op == CIR_STACK_RESTORE ||
          op == CIR_VA_START || op == CIR_VA_ARG || op == CIR_VA_COPY || op == CIR_VA_END ||
          op == CIR_GNU_SETJMP || op == CIR_GNU_LONGJMP || op == CIR_TLS_ADDR)
        return cir_direct_ssa_reject(s, "special-op");
    }
    const CirInst *term = &cb->inst[cb->len - 1];
    if (term->op == CIR_JUMP) {
      unsigned t = term->yes - 1u;
      if (t >= nb) return cir_direct_ssa_reject(s, "jump-target");
      succ[b][0] = (uint16_t)t; succ_cnt[b] = 1;
    } else if (term->op == CIR_BRANCH) {
      unsigned t0 = term->no - 1u, t1 = term->yes - 1u;
      if (t0 >= nb || t1 >= nb) return cir_direct_ssa_reject(s, "branch-target");
      succ[b][0] = (uint16_t)t0;
      succ[b][1] = (uint16_t)t1;
      succ_cnt[b] = 2;
    } else if (term->op != CIR_RETURN && term->op != CIR_UNREACHABLE &&
               term->op != CIR_SOURCE_UNREACHABLE) {
      return cir_direct_ssa_reject(s, "term-op");
    }
  }

  /* 2. Reachability & predecessor lists (reject entry backedges & >16 preds). */
  uint16_t rpo[CIR_DSSA_MAX_BLOCKS], rpo_pos[CIR_DSSA_MAX_BLOCKS];
  uint16_t post[CIR_DSSA_MAX_BLOCKS];
  uint16_t dfs_b[CIR_DSSA_MAX_BLOCKS], dfs_e[CIR_DSSA_MAX_BLOCKS];
  uint8_t vis[CIR_DSSA_MAX_BLOCKS] = {0};
  for (unsigned b = 0; b < nb; b++) rpo_pos[b] = 0xffffu;
  unsigned sp = 1, npost = 0;
  dfs_b[0] = 0; dfs_e[0] = 0; vis[0] = 1;
  while (sp) {
    unsigned top = sp - 1u;
    unsigned b = dfs_b[top];
    if (dfs_e[top] < succ_cnt[b]) {
      unsigned nxt = succ[b][dfs_e[top]++];
      if (!vis[nxt]) {
        vis[nxt] = 1;
        dfs_b[sp] = (uint16_t)nxt;
        dfs_e[sp] = 0;
        sp++;
      }
    } else {
      post[npost++] = (uint16_t)b;
      sp--;
    }
  }
  if (npost != nb) return cir_direct_ssa_reject(s, "unreach-blocks"); /* require all blocks reachable (clean CFG) */
  for (unsigned i = 0; i < npost; i++) {
    unsigned b = post[npost - 1u - i];
    rpo[i] = (uint16_t)b;
    rpo_pos[b] = (uint16_t)i;
    ds->reach[b] = 1;
  }
  for (unsigned b = 0; b < nb; b++) {
    for (unsigned j = 0; j < succ_cnt[b]; j++) {
      unsigned t = succ[b][j];
      if (t == 0) return false; /* no backedge into entry block */
      if (pred_cnt[t] >= 16u) return false;
      pred[t][pred_cnt[t]++] = (uint16_t)b;
    }
  }

  /* 3. Compute immediate dominators (Cooper-Harvey-Kennedy) in RPO index space. */
  uint16_t idom_rpo[CIR_DSSA_MAX_BLOCKS];
  for (unsigned i = 0; i < npost; i++) idom_rpo[i] = 0xffffu;
  idom_rpo[0] = 0;
  int chg = 1;
  while (chg) {
    chg = 0;
    for (unsigned ri = 1; ri < npost; ri++) {
      unsigned b = rpo[ri];
      unsigned nid = 0xffffu;
      for (unsigned pi = 0; pi < pred_cnt[b]; pi++) {
        unsigned pr = rpo_pos[pred[b][pi]];
        if (idom_rpo[pr] == 0xffffu) continue;
        if (nid == 0xffffu) nid = pr;
        else {
          unsigned f1 = pr, f2 = nid;
          while (f1 != f2) {
            while (f1 > f2) f1 = idom_rpo[f1];
            while (f2 > f1) f2 = idom_rpo[f2];
          }
          nid = f1;
        }
      }
      if (idom_rpo[ri] != (uint16_t)nid) { idom_rpo[ri] = (uint16_t)nid; chg = 1; }
    }
  }
  /* Keep the producer's layout whenever it already places every
   * dominator before its descendants. RPO is the fallback for forward
   * references. PHI operands are sealed after all blocks in either order. */
  bool ordered = true;
  for (unsigned ri = 1; ri < nb; ri++)
    if (rpo[idom_rpo[ri]] >= rpo[ri]) ordered = false;
  if (ordered) {
    for (unsigned ri = 0; ri < nb; ri++) ds->idom[rpo[ri]] = rpo[idom_rpo[ri]];
    for (unsigned ri = 0; ri < nb; ri++) rpo[ri] = rpo_pos[ri] = (uint16_t)ri;
  } else {
    for (unsigned ri = 0; ri < nb; ri++) ds->idom[ri] = idom_rpo[ri];
  }
  for (unsigned ri = 0; ri < nb; ri++) ds->rpo[ri] = rpo[ri];

  /* 4. Check all exported / virtual_local values without mutating s->values[] yet. */
  unsigned nslots = 0;
  CirId slot_cir_id[CIR_DSSA_MAX_SLOTS];
  for (unsigned id = 1; id < c->next_id; id++) {
    Value *v = &s->values[id];
    if (v->vec_local || v->is_vec_val || v->vec_capture) return cir_direct_ssa_reject(s, "vec-val");
    if (v->virtual_local) {
      if (nslots >= CIR_DSSA_MAX_SLOTS) return cir_direct_ssa_reject(s, "slot-limit");
      AirType ty = word(s, v->type);
      if (ty != AIR_I64 && ty != AIR_U64 && ty != AIR_I32 && ty != AIR_U32 &&
          ty != AIR_F64 && ty != AIR_F32 && ty != AIR_BOOL)
        return cir_direct_ssa_reject(s, "slot-type");
      slot_cir_id[nslots] = id;
      ds->slot_type[nslots++] = ty;
    } else if (v->exported) {
      if (!v->block || v->block > nb) return cir_direct_ssa_reject(s, "export-block");
      if (v->type.kind == CIR_AGG) return cir_direct_ssa_reject(s, "export-agg");
    }
  }
  ds->nslots = nslots;

  /* Verify every cross-block exported value use is dominated by its def block (in RPO). */
  for (unsigned b = 0; b < nb; b++) {
    unsigned bri = rpo_pos[b];
    const CirBlock *cb = &c->blocks[b];
    for (size_t k = 0; k < cb->len; k++) {
      const CirInst *ins = &cb->inst[k];
      CirId ops[3] = {ins->a, ins->b, 0};
      if (ins->op == CIR_LOAD && ins->a && ins->a < c->next_id &&
          s->values[ins->a].scalar_writer)
        ops[2] = s->values[ins->a].scalar_writer;
      for (int oi = 0; oi < 3; oi++) {
        CirId u = ops[oi];
        if (!u || u >= c->next_id) continue;
        const Value *uv = &s->values[u];
        if (!uv->exported || uv->virtual_local || uv->fixed_frame) continue;
        unsigned dri = rpo_pos[uv->block - 1u];
        if (dri != bri && !cir_direct_ssa_dom(ds, dri, bri)) return cir_direct_ssa_reject(s, "export-dom");
      }
      if (ins->op == CIR_CALL && ins->call) {
        for (unsigned ai = 0; ai < ins->call->nargs; ai++) {
          CirId u = ins->call->args[ai];
          if (!u || u >= c->next_id) continue;
          const Value *uv = &s->values[u];
          if (!uv->exported || uv->virtual_local || uv->fixed_frame) continue;
          unsigned dri = rpo_pos[uv->block - 1u];
          if (dri != bri && !cir_direct_ssa_dom(ds, dri, bri)) return cir_direct_ssa_reject(s, "export-dom");
        }
      }
    }
  }

  /* Pruned SSA. One word covers all promoted slots. A read before
   * the first store makes the incoming value live, even on a backedge. */
  if (nslots > 0) {
    uint64_t defs[CIR_DSSA_MAX_BLOCKS] = {0};
    uint64_t live[CIR_DSSA_MAX_BLOCKS] = {0};
    uint64_t phis[CIR_DSSA_MAX_BLOCKS] = {0};
    for (unsigned ri = 0; ri < nb; ri++) {
      const CirBlock *cb = &c->blocks[rpo[ri]];
      for (size_t k = 0; k < cb->len; k++) {
        const CirInst *ins = &cb->inst[k];
        if ((ins->op != CIR_STORE && ins->op != CIR_LOAD) ||
            !ins->a || ins->a >= c->next_id || !s->values[ins->a].virtual_local) continue;
        for (unsigned sl = 0; sl < nslots; sl++) {
          if (slot_cir_id[sl] != ins->a) continue;
          uint64_t bit = UINT64_C(1) << sl;
          if (ins->op == CIR_STORE) defs[ri] |= bit;
          else live[ri] |= bit & ~defs[ri];
          break;
        }
      }
    }
    do {
      chg = 0;
      for (unsigned ri = nb; ri-- > 0;) {
        unsigned b = rpo[ri];
        uint64_t out = 0;
        for (unsigned j = 0; j < succ_cnt[b]; j++)
          out |= live[rpo_pos[succ[b][j]]];
        uint64_t added = out & ~(defs[ri] | live[ri]);
        if (added) { live[ri] |= added; chg = 1; }
      }
    } while (chg);

    /* Sparse DF matrix in RPO space: df_bits[a_ri] has bit b_ri set iff b_ri in DF(a_ri). */
    uint64_t df_bits[CIR_DSSA_MAX_BLOCKS][4];
    memset(df_bits, 0, sizeof df_bits);
    for (unsigned bri = 0; bri < nb; bri++) {
      unsigned b = rpo[bri];
      if (pred_cnt[b] < 2u) continue;
      for (unsigned pi = 0; pi < pred_cnt[b]; pi++) {
        unsigned r = rpo_pos[pred[b][pi]];
        unsigned guard = 0;
        while (r != ds->idom[bri] && guard++ < nb) {
          df_bits[r][bri >> 6] |= UINT64_C(1) << (bri & 63u);
          r = ds->idom[r];
        }
      }
    }

    /* IDF worklist per slot in RPO space. */
    for (unsigned sl = 0; sl < nslots; sl++) {
      uint16_t wl[CIR_DSSA_MAX_BLOCKS];
      uint8_t in_wl[CIR_DSSA_MAX_BLOCKS] = {0};
      unsigned wtop = 0;
      for (unsigned ri = 0; ri < nb; ri++) {
        if (defs[ri] & (UINT64_C(1) << sl)) {
          wl[wtop++] = (uint16_t)ri;
          in_wl[ri] = 1;
        }
      }
      while (wtop) {
        unsigned a = wl[--wtop];
        for (unsigned w = 0; w < 4u; w++) {
          uint64_t bits = df_bits[a][w];
          while (bits) {
            unsigned bit = (unsigned)__builtin_ctzll(bits);
            bits &= bits - 1u;
            unsigned y = (w << 6) | bit;
            uint64_t slot = UINT64_C(1) << sl;
            if (y >= nb || !(live[y] & slot)) continue;
            if (!(phis[y] & slot)) {
              phis[y] |= slot;
              if (!in_wl[y]) { in_wl[y] = 1; wl[wtop++] = (uint16_t)y; }
            }
          }
        }
      }
    }

    /* Record ordered PHI slots per AIR block (= RPO index ri). */
    for (unsigned ri = 0; ri < nb; ri++) {
      for (unsigned sl = 0; sl < nslots; sl++) {
        if (phis[ri] & (UINT64_C(1) << sl))
          ds->phi_slot[ri][ds->phi_cnt[ri]++] = (uint8_t)sl;
      }
    }
    for (unsigned sl = 0; sl < nslots; sl++)
      ds->need_entry_zero[sl] = (uint8_t)((live[0] >> sl) & 1u);
  }

  /* All checks passed — remap CIR blocks into RPO AIR blocks and commit dense slots. */
  for (unsigned ri = 0; ri < nb; ri++) s->blockmap[rpo[ri] + 1u] = ri;
  for (unsigned sl = 0; sl < nslots; sl++)
    s->values[slot_cir_id[sl]].var = sl;
  /* Count the planned homes eliminated by importing definitions directly.
   * The pass policy and diagnostics still need the original problem size. */
  s->ssa_homes = s->f.nvars;
  s->f.nvars = 0;

  for (unsigned b = 0; b < nb; b++)
    for (unsigned sl = 0; sl < nslots; sl++)
      ds->out_val[b][sl] = AIR_SSA_NONE;
  for (unsigned sl = 0; sl < nslots; sl++)
    ds->cur_val[sl] = AIR_SSA_NONE;

  ds->active = 1;
  return true;
}

static void cir_direct_ssa_begin_block(Fn *s, CirDirectSsa *ds, unsigned bi, int line) {
  AirFunction *f = &s->f;
  AirBlock *out = &f->block[bi];
  /* Initialize cur_val[] from immediate dominator's exit snapshot. */
  if (bi == 0) {
    for (unsigned sl = 0; sl < ds->nslots; sl++) ds->cur_val[sl] = AIR_SSA_NONE;
  } else {
    unsigned id = ds->idom[bi];
    for (unsigned sl = 0; sl < ds->nslots; sl++) ds->cur_val[sl] = ds->out_val[id][sl];
  }
  out->param_start = f->nv;
  unsigned nphi = ds->phi_cnt[bi];
  for (unsigned col = 0; col < nphi; col++) {
    unsigned sl = ds->phi_slot[bi][col];
    unsigned pid = put(s, AIR_PHI, ds->slot_type[sl], 0, 0, (int)col, 0);
    f->v[pid].line = line;
    ds->cur_val[sl] = pid;
  }
  out->start = f->nv;
  if (nphi) out->flags |= AIR_BLOCK_HAS_PARAMS;
  else out->flags &= (uint16_t)~AIR_BLOCK_HAS_PARAMS;
}

static void cir_direct_ssa_init_entry_zeros(Fn *s, CirDirectSsa *ds) {
  for (unsigned sl = 0; sl < ds->nslots; sl++) {
    if (ds->need_entry_zero[sl]) {
      ds->cur_val[sl] = put(s, AIR_IMM, ds->slot_type[sl], 0, 0, 0, 0);
    }
  }
}

static void cir_direct_ssa_end_block(CirDirectSsa *ds, unsigned bi) {
  for (unsigned sl = 0; sl < ds->nslots; sl++)
    ds->out_val[bi][sl] = ds->cur_val[sl];
}

/* Seal f->edge_arg_off[] and f->edge_args[] from the emitted CFG & out_val[][],
 * set f->ssa_mode = 1, and verify with air_ssa_fn_verify(). */
static bool cir_direct_ssa_seal(Fn *s, const CirDirectSsa *ds) {
  AirFunction *f = &s->f;
  unsigned total_edges = 0, total_args = 0;
  for (unsigned k = 0; k < f->nb; k++) {
    unsigned ned = 0;
    if (!air_flow_edge_count(f, k, 0, 0, &ned)) return false;
    total_edges += ned;
    for (unsigned j = 0; j < ned; j++) {
      unsigned dst = air_flow_edge_at(f, k, j, NULL, 0);
      if (dst >= f->nb) return false;
      total_args += ds->phi_cnt[dst];
    }
  }
  f->edge_arg_off = (uint32_t *)calloc((size_t)total_edges + 1u, sizeof(uint32_t));
  f->edge_args = (uint32_t *)malloc((total_args ? total_args : 1u) * sizeof(uint32_t));
  if (!f->edge_arg_off || !f->edge_args) return false;
  f->edge_cap = total_edges + 1u;
  f->edge_arg_cap = total_args ? total_args : 1u;

  unsigned e = 0, a = 0;
  for (unsigned k = 0; k < f->nb; k++) {
    AirBlock *b = &f->block[k];
    unsigned ned = 0;
    (void)air_flow_edge_count(f, k, 0, 0, &ned);
    if (ned) {
      b->edge_first = e;
      b->flags |= AIR_BLOCK_HAS_EDGES;
    } else {
      b->edge_first = AIR_SSA_NONE;
      b->flags &= (uint16_t)~AIR_BLOCK_HAS_EDGES;
    }
    for (unsigned j = 0; j < ned; j++) {
      unsigned dst = air_flow_edge_at(f, k, j, NULL, 0);
      unsigned nphi = ds->phi_cnt[dst];
      f->edge_arg_off[e] = a;
      for (unsigned col = 0; col < nphi; col++) {
        unsigned sl = ds->phi_slot[dst][col];
        uint32_t val = ds->out_val[k][sl];
        if (val == AIR_SSA_NONE || val >= f->nv) return false;
        f->edge_args[a++] = val;
      }
      e++;
    }
  }
  f->edge_arg_off[e] = a;
  f->nedges = e;
  f->nedge_args = a;
  f->ssa_mode = 1;

  if (!air_ssa_fn_verify(f)) return false;

  if (cir_direct_ssa_trace_enabled()) {
    unsigned nphi_tot = 0, nvget = 0, nvset = 0;
    for (unsigned i = 0; i < f->nv; i++) {
      nphi_tot += (f->v[i].op == AIR_PHI);
      nvget += (f->v[i].op == AIR_VGET);
      nvset += (f->v[i].op == AIR_VSET);
    }
    fprintf(stderr, "direct-ssa %s blocks=%u vals=%u phis=%u edge_args=%u nvars=%u vget=%u vset=%u\n",
            s->src->name, f->nb, f->nv, nphi_tot, f->nedge_args, f->nvars, nvget, nvset);
  }
  return true;
}
