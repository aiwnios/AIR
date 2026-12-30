/* Profile-weighted regional live-range splitting for non-cross x86-64 SysV
 * AirVars, inspired by FTLC's funcalloc.h.
 *
 * When a function contains calls (so whole-function volatile loop homes cannot
 * hold a spilled AirVar), hot spilled AirVars are split into call-free hot CFG
 * regions (e.g., hot loops with cold calls punched out, or hot diamonds around
 * cold slowpath calls) using caller-saved GPRs backed by X64Holes, inserting
 * reloads/stores only at necessary region boundaries. */
#pragma once

#include "x64_cross_alloc.h"

typedef struct {
  unsigned var;       /* original AirVar index in f->vars */
  int reg;            /* chosen caller-saved GPR */
  uint8_t *member;    /* f->nb mask: 1 => var uses reg in block b */
  uint8_t has_write;  /* 1 => var has AIR_VSET inside member */
  float saved, xfer;
} X64VarRegionSplit;

typedef struct {
  unsigned var;
  float weight;
} X64VarRank;

static int x64_var_rank_cmp(const void *pa, const void *pb) {
  const X64VarRank *a = (const X64VarRank *)pa;
  const X64VarRank *b = (const X64VarRank *)pb;
  if (a->weight != b->weight) return a->weight > b->weight ? -1 : 1;
  return a->var < b->var ? -1 : (a->var > b->var ? 1 : 0);
}

static inline unsigned x64_vrs_emit(AirFunction *o, AirValue v, int *overflow) {
  if (o->nv >= o->vcap) {
    *overflow = 1;
    return 0;
  }
  if (v.op == AIR_VSET || v.op == AIR_VGET)
    o->vars[v.imm].uses++;
  o->v[o->nv] = v;
  return o->nv++;
}

static inline void x64_vrs_emit_edge(AirFunction *o, const AirFunction *f,
                                     const X64VarRegionSplit *splits, unsigned nsplits,
                                     const uint64_t *in_live, unsigned nw,
                                     unsigned pred, unsigned succ, int *overflow,
                                     unsigned *nreloads, unsigned *nstores) {
  /* Phase 1: region-exit saves (reg -> memory AirVar). */
  for (unsigned j = 0; j < nsplits; ++j) {
    unsigned v = splits[j].var;
    int live_s = (in_live[(size_t)succ * nw + (v >> 6)] >> (v & 63u)) & 1u;
    if (splits[j].has_write && live_s && splits[j].member[pred] && !splits[j].member[succ]) {
      AirType ty = f->vars[v].type;
      unsigned val = x64_vrs_emit(o, (AirValue){.op = AIR_VGET, .type = ty, .imm = j}, overflow);
      x64_vrs_emit(o, (AirValue){.op = AIR_VSET, .type = ty, .a = val, .imm = nsplits + v}, overflow);
      (*nstores)++;
    }
  }
  /* Phase 2: region-entry reloads (memory AirVar -> reg). */
  for (unsigned j = 0; j < nsplits; ++j) {
    unsigned v = splits[j].var;
    int live_s = (in_live[(size_t)succ * nw + (v >> 6)] >> (v & 63u)) & 1u;
    if (live_s && !splits[j].member[pred] && splits[j].member[succ]) {
      AirType ty = f->vars[v].type;
      unsigned val = x64_vrs_emit(o, (AirValue){.op = AIR_VGET, .type = ty, .imm = nsplits + v}, overflow);
      x64_vrs_emit(o, (AirValue){.op = AIR_VSET, .type = ty, .a = val, .imm = j}, overflow);
      (*nreloads)++;
    }
  }
}

static inline int x64_var_region_split_eligible(const AirFunction *f) {
  if (!f || AIR_X64_WIN64 || !f->is_aot || f->nb < 2u || f->nb > 512u ||
      f->nv == 0 || f->nv > 32768u || f->nvars <= 5u || f->nvars > 256u ||
      f->nasms || f->npins || f->has_setjmp || f->x64_gnu_setjmp ||
      f->is_vararg || f->x64_cfi || f->x64_debug || f->sysv_ret_abi ||
      f->bc_fail_fn)
    return 0;
  if (!air_native_cross_enabled(f, AIR_OPT_FEATURE_REGIONAL_SPLIT, "AIR_REGIONAL_SPLIT"))
    return 0;
  X64AbiView abi;
  x64_abi_view_init(f, &abi);
  if (abi.explicit_profile) return 0;
  for (unsigned v = 0; v < f->nvars; ++v)
    if (f->vars[v].type == AIR_SVEC) return 0;
  int has_call = 0;
  for (unsigned i = 0; i < f->nv; ++i) {
    AirOp op = f->v[i].op;
    if (f->v[i].type == AIR_SVEC) return 0;
    if (op == AIR_CALL || op == AIR_BOUNDS_CHECK) has_call = 1;
  }
  if (has_call) return 1;
  /* Also admit call-free loop functions with spilled AirVars (e.g. zlib
   * longest_match) so hot loops can borrow volatile regs used in cold blocks. */
  for (unsigned b = 0; b < f->nb; ++b) {
    const AirBlock *bb = &f->block[b];
    if (air_block_has_backedge(bb, b))
      return 1;
  }
  return 0;
}

/* Plan, materialize, and transactionally compile regional AirVar splits for a
 * scheduled non-cross x86-64 SysV function. When ba_in is non-NULL it supplies
 * the already-computed baseline allocation (avoiding a duplicate layout pass).
 * Returns 1 and populates out/relocs on success; returns 0 without mutating f
 * on decline or rejection. */
static int x64_var_region_split_try(AirFunction *f, const AirAllocation *ba_in,
                                    const AirX64OptStats *pre_stats_in,
                                    AirMachineCode *out, AirRelocs *relocs,
                                    int (*codegen_fn)(AirFunction *, AirAllocation *,
                                                      AirMachineCode *, AirRelocs *,
                                                      AirCompileError *, const int *,
                                                      unsigned, X64Holes *)) {
  if (!x64_var_region_split_eligible(f)) return 0;
  if (!f->skip_verify && !air_valid(f)) return 0;

  AirAllocation ba_local = {0};
  const AirAllocation *ba = ba_in;
  AirX64OptStats pre_stats = {0};
  if (pre_stats_in) pre_stats = *pre_stats_in;
  else if (f->x64_opt_stats) pre_stats = *f->x64_opt_stats;
  if (!ba) {
    X64Layout bl = {0};
    int have_ba = air_reserve_values(f, &ba_local);
    if (have_ba) {
      for (unsigned b = 0; b < f->nb; ++b)
        air_liveness_block(f, &ba_local, f->block + b);
      have_ba = x64_allocate_mode(f, &ba_local, &bl, NULL, 0, NULL, 0, NULL);
    }
    if (f->x64_opt_stats) *f->x64_opt_stats = pre_stats;
    free(bl.arg_is_reg);
    free(bl.arg_loc);
    x64_layout_free_plans(&bl);
    if (!have_ba) {
      air_release_allocation(&ba_local);
      return 0;
    }
    ba = &ba_local;
  }
  if (!ba->var_slots || !ba->var_reg) {
    air_release_allocation(&ba_local);
    return 0;
  }
  unsigned n_spilled_int = 0;
  unsigned ba_vol_used_mask = 0;
  for (unsigned v = 0; v < f->nvars; ++v) {
    AirType t = f->vars[v].type;
    if (ba->var_reg[v] < 0) {
      if (air_int_width(t) || t == AIR_BOOL) n_spilled_int++;
    } else if (air_int_width(t) || t == AIR_BOOL) {
      ba_vol_used_mask |= 1u << (unsigned)ba->var_reg[v];
    }
  }
  if (!n_spilled_int) {
    air_release_allocation(&ba_local);
    return 0;
  }

  AirFlow g = {0};
  X64RegionFreq rf = {0};
  if (!x64_region_flow_build(f, &g) || !x64_region_freq_build(f, &g, &rf)) {
    x64_region_freq_free(&rf);
    air_flow_free(&g);
    air_release_allocation(&ba_local);
    return 0;
  }

  unsigned n = g.n, nvars = f->nvars, nw = (nvars + 63u) / 64u, edges = g.off[n];
  size_t bw = (size_t)n * nw;
  uint64_t *sets = (uint64_t *)calloc(4u * bw, sizeof *sets);
  uint8_t *var_ok = (uint8_t *)malloc(nvars);
  uint8_t *local_pres = (uint8_t *)calloc(n, 1);
  uint8_t *vol_used = (uint8_t *)calloc(n, 1);
  uint16_t *reg_busy = (uint16_t *)calloc(n, sizeof *reg_busy);
  X64VarRank *rank = (X64VarRank *)calloc(nvars, sizeof *rank);
  uint8_t *cand_R = (uint8_t *)calloc((size_t)2u * n, 1);
  unsigned *dom_work = (unsigned *)malloc((size_t)n * sizeof *dom_work);
  int ok = 0;
  X64VarRegionSplit splits[4];
  unsigned nsplits = 0;
  unsigned *loop_mem = NULL;

  if (!sets || !var_ok || !local_pres || !vol_used || !reg_busy || !rank ||
      !cand_R || !dom_work)
    goto done;
  uint64_t *use = sets, *def = sets + bw, *in_live = sets + 2u * bw, *out_live = sets + 3u * bw;
  uint8_t *best_R = cand_R + n;

  for (unsigned v = 0; v < nvars; ++v) {
    AirType t = f->vars[v].type;
    var_ok[v] = (uint8_t)(ba->var_reg[v] < 0 && (air_int_width(t) || t == AIR_BOOL));
    rank[v] = (X64VarRank){v, 0.0f};
  }
  for (unsigned b = 0; b < n; ++b) {
    local_pres[b] = (uint8_t)x64_cross_block_local_pressure(f, b, ba->var_reg);
    uint64_t *ub = use + (size_t)b * nw;
    uint64_t *db = def + (size_t)b * nw;
    float bf = x64_rf_block_freq(&rf, b);
    for (unsigned i = f->block[b].start; i < f->block[b].end; ++i) {
      const AirValue *v = &f->v[i];
      if (v->op != AIR_VGET && v->op != AIR_VSET) continue;
      if (v->imm >= nvars) goto done;
      unsigned vi = (unsigned)v->imm;
      if (v->aux || v->symbol_kind || v->type != f->vars[vi].type ||
          (v->op == AIR_VSET && f->v[v->a].type != v->type)) {
        var_ok[vi] = 0;
        continue;
      }
      uint64_t bit = UINT64_C(1) << (vi & 63u);
      if (g.reachable[b]) rank[vi].weight += bf;
      if (v->op == AIR_VSET) db[vi >> 6] |= bit;
      else if (!(db[vi >> 6] & bit)) ub[vi >> 6] |= bit;
    }
  }

  /* Backward AirVar liveness fixpoint. */
  {
    int changed = 1;
    unsigned pass = 0;
    while (changed && pass++ <= n + 16u) {
      changed = 0;
      for (unsigned br = n; br > 0; --br) {
        unsigned b = br - 1u;
        uint64_t ot[4] = {0, 0, 0, 0};
        for (unsigned e = g.off[b]; e < g.off[b + 1u]; ++e) {
          const uint64_t *si = in_live + (size_t)g.to[e] * nw;
          for (unsigned w = 0; w < nw; ++w) ot[w] |= si[w];
        }
        uint64_t *ob = out_live + (size_t)b * nw;
        uint64_t *ib = in_live + (size_t)b * nw;
        const uint64_t *ub = use + (size_t)b * nw;
        const uint64_t *db = def + (size_t)b * nw;
        for (unsigned w = 0; w < nw; ++w) {
          uint64_t nin = ub[w] | (ot[w] & ~db[w]);
          if (ob[w] != ot[w] || ib[w] != nin) changed = 1;
          ob[w] = ot[w];
          ib[w] = nin;
        }
      }
    }
    if (changed) goto done;
    for (unsigned v = 0; v < nvars; ++v)
      if ((in_live[v >> 6] >> (v & 63u)) & 1u) var_ok[v] = 0;
  }

  /* Compute incoming argument GPR mask matching x64_layout.h. */
  static const int sysv_arg_gprs[6] = {7, 6, 2, 1, 8, 9};
  unsigned incoming_gpr = 0, gi = 0;
  for (unsigned p = 0; p < f->argc; ++p) {
    if (!f->param_f64 || !f->param_f64[p]) {
      if (gi < 6u) incoming_gpr |= 1u << (unsigned)sysv_arg_gprs[gi];
      gi++;
    }
  }
  static const int vol_order[4] = {8, 9, 2, 1};
  int vol_gprs[4];
  unsigned n_vol_gprs = 0;
  for (unsigned i = 0; i < 4u; ++i)
    if (!(ba_vol_used_mask & (1u << (unsigned)vol_order[i])))
      vol_gprs[n_vol_gprs++] = vol_order[i];
  (void)incoming_gpr;
  if (!n_vol_gprs) goto done;

  /* Precompute natural loops for loop-region splitting. */
  enum { MAX_LOOPS = 32 };
  unsigned loop_hdr[MAX_LOOPS], loop_off[MAX_LOOPS + 1];
  unsigned nloops = 0, loop_cap = 0, loop_used = 0;
  unsigned loop_budget = 8u * (n + edges + 32u);
  loop_off[0] = 0;
  for (unsigned h = 1; h < n && nloops < MAX_LOOPS && loop_budget; ++h) {
    if (!rf.header[h]) continue;
    unsigned count = 0;
    AirBlockId pre = AIR_FLOW_NONE;
    if (!air_flow_loop(&g, h, &loop_budget, &count, &pre) || count > 256u) continue;
    if (loop_used + count > loop_cap) {
      unsigned nc = loop_cap ? loop_cap * 2u : 128u;
      while (nc < loop_used + count) nc *= 2u;
      unsigned *nm = (unsigned *)realloc(loop_mem, (size_t)nc * sizeof *nm);
      if (!nm) break;
      loop_mem = nm;
      loop_cap = nc;
    }
    loop_hdr[nloops] = h;
    for (unsigned k = 0; k < count; ++k) loop_mem[loop_used++] = g.queue[k];
    loop_off[++nloops] = loop_used;
  }

  /* Split the hottest actually-spilled AirVars (ba.var_reg[v] < 0) into
   * call-free hot CFG regions. */
  qsort(rank, nvars, sizeof *rank, x64_var_rank_cmp);
  unsigned total_new_edges = 0;
  double total_saved = 0.0, total_xfer = 0.0;
  for (unsigned ri = 0; ri < nvars && nsplits < 3u && total_new_edges < 8u; ++ri) {
    unsigned v = rank[ri].var;
    if (!var_ok[v] || rank[ri].weight < 0.25f) continue;

    unsigned vw = v >> 6;
    uint64_t vbit = UINT64_C(1) << (v & 63u);

    /* In call-containing functions only split vars that cross a call block
     * (call-free live vars can use whole-function loop homes). In call-free
     * loop functions, split hot spilled vars into loops (tr >= 1). */
    int fn_has_call = 0;
    for (unsigned b = 0; b < n; ++b) if (rf.has_call[b]) { fn_has_call = 1; break; }
    int crosses_call_blk = !fn_has_call;
    for (unsigned b = 0; b < n && !crosses_call_blk; ++b) {
      if (!g.reachable[b]) continue;
      int act = (((in_live[(size_t)b * nw + vw] | out_live[(size_t)b * nw + vw] |
                   use[(size_t)b * nw + vw] | def[(size_t)b * nw + vw]) & vbit) != 0);
      if (act && rf.has_call[b]) { crosses_call_blk = 1; break; }
    }
    if (!crosses_call_blk) continue;

    float best_net = 0.0f, best_saved = 0.0f, best_xfer = 0.0f;
    int best_reg = -1;
    uint8_t best_write = 0;
    unsigned best_edges = 0;

    for (unsigned gi_r = 0; gi_r < n_vol_gprs; ++gi_r) {
      int reg = vol_gprs[gi_r];
      uint16_t rbit = (uint16_t)(1u << (unsigned)reg);
      unsigned ntrials = 1u + nloops;
      for (unsigned tr = 0; tr < ntrials; ++tr) {
        memset(cand_R, 0, n);
        unsigned rcount = 0;
        if (tr == 0) {
          /* Shape 1: all call-free active blocks of v (hot diamond / cold-call split). */
          for (unsigned b = 1; b < n; ++b) {
            if (!g.reachable[b] || rf.has_call[b] || (reg_busy[b] & rbit)) continue;
            if ((reg == 2 && rf.has_div[b]) || (reg == 1 && rf.has_vshift[b])) continue;
            if (local_pres[b] + vol_used[b] + 2u > 6u) continue;
            int act = (((in_live[(size_t)b * nw + vw] | out_live[(size_t)b * nw + vw] |
                         use[(size_t)b * nw + vw] | def[(size_t)b * nw + vw]) & vbit) != 0);
            if (act) { cand_R[b] = 1; rcount++; }
          }
        } else {
          /* Shape 2: natural loop minus cold call/illegal blocks. */
          unsigned li = tr - 1u;
          unsigned lo = loop_off[li], hi = loop_off[li + 1u];
          unsigned hdr = loop_hdr[li];
          for (unsigned k = lo; k < hi; ++k) {
            unsigned b = loop_mem[k];
            if (!b || !g.reachable[b]) continue;
            int act = (((in_live[(size_t)b * nw + vw] | out_live[(size_t)b * nw + vw] |
                         use[(size_t)b * nw + vw] | def[(size_t)b * nw + vw]) & vbit) != 0);
            if (act) { cand_R[b] = 1; rcount++; }
          }
          if (!rcount) continue;
          unsigned wtop = 0;
          for (unsigned k = lo; k < hi; ++k) {
            unsigned b = loop_mem[k];
            if (!cand_R[b]) continue;
            int bad = rf.has_call[b] || (reg_busy[b] & rbit) ||
                      (reg == 2 && rf.has_div[b]) || (reg == 1 && rf.has_vshift[b]) ||
                      local_pres[b] + vol_used[b] + 2u > 6u;
            if (bad) {
              if (b == hdr) { rcount = 0; break; }
              cand_R[b] = 0; rcount--;
              dom_work[wtop++] = b;
            }
          }
          while (rcount && wtop) {
            unsigned u = dom_work[--wtop];
            for (unsigned ch = g.child[u]; ch != AIR_FLOW_NONE; ch = g.next[ch])
              if (cand_R[ch]) { cand_R[ch] = 0; rcount--; dom_work[wtop++] = ch; }
          }
        }
        if (!rcount) continue;

        /* Compute exact dynamic access savings vs boundary transfer cost. */
        float saved = 0.0f;
        uint8_t has_write = 0;
        for (unsigned b = 1; b < n; ++b) {
          if (!cand_R[b]) continue;
          float bf = x64_rf_block_freq(&rf, b);
          for (unsigned i = f->block[b].start; i < f->block[b].end; ++i) {
            const AirValue *av = &f->v[i];
            if ((av->op == AIR_VGET || av->op == AIR_VSET) && av->imm == v) {
              saved += bf;
              if (av->op == AIR_VSET) has_write = 1;
            }
          }
        }
        float min_saved = f->block_counts ? 0.50f : 1.80f;
        if (saved < min_saved) continue;

        float xfer = 0.0f;
        float multi_pen = f->block_counts ? 0.05f : 0.35f;
        unsigned new_e = 0, static_xfers = 0;
        int bad_edge = 0;
        for (unsigned p = 0; p < n && !bad_edge; ++p) {
          if (!g.reachable[p]) continue;
          int multi = (g.off[p + 1u] - g.off[p]) > 1u;
          for (unsigned e = g.off[p]; e < g.off[p + 1u]; ++e) {
            unsigned s = g.to[e];
            int live_s = (in_live[(size_t)s * nw + vw] & vbit) != 0;
            if (!live_s) continue;
            int reload = !cand_R[p] && cand_R[s];
            int save = has_write && cand_R[p] && !cand_R[s];
            if (reload || save) {
              float ef = x64_region_edge_freq(f, &g, &rf, p, s);
              xfer += ef * (multi ? 1.35f : 1.15f) + (multi ? multi_pen : 0.0f);
              if (multi) new_e++;
              static_xfers++;
            }
          }
        }
        if (bad_edge || new_e > (f->block_counts ? 4u : 2u)) continue;
        if (static_xfers > 4u && saved < 3.0f * xfer) continue;
        float min_net = f->block_counts ? 0.20f : 1.00f;
        float net = saved - xfer;
        if (net <= min_net || saved < 1.50f * xfer) continue;
        if (net > best_net) {
          best_net = net;
          best_saved = saved;
          best_xfer = xfer;
          best_reg = reg;
          best_write = has_write;
          best_edges = new_e;
          memcpy(best_R, cand_R, n);
        }
      }
    }
    if (best_reg < 0 || total_new_edges + best_edges > 8u) continue;
    uint8_t *mem = (uint8_t *)malloc(n);
    if (!mem) break;
    memcpy(mem, best_R, n);
    uint16_t rbit = (uint16_t)(1u << (unsigned)best_reg);
    for (unsigned b = 0; b < n; ++b)
      if (mem[b]) { reg_busy[b] |= rbit; vol_used[b]++; }
    splits[nsplits++] = (X64VarRegionSplit){v, best_reg, mem, best_write, best_saved, best_xfer};
    total_new_edges += best_edges;
    total_saved += best_saved;
    total_xfer += best_xfer;
  }

  if (!nsplits || total_saved < 1.50 * total_xfer) goto done;

  /* Materialize trial AirFunction with precolored regional register AirVars
   * [0..nsplits-1] and boundary transfer blocks on multi-succ edges. */
  unsigned *edge_need = (unsigned *)calloc(edges ? edges : 1u, sizeof *edge_need);
  unsigned *block_map = (unsigned *)calloc(n, sizeof *block_map);
  unsigned *split_blk = (unsigned *)calloc(edges ? edges : 1u, sizeof *split_blk);
  uint32_t *vmap = (uint32_t *)calloc(f->nv, sizeof *vmap);
  unsigned *borders_in = (unsigned *)calloc(n, sizeof *borders_in);
  unsigned *borders_out = (unsigned *)calloc(n, sizeof *borders_out);
  AirFunction trial = {0};
  AirAllocation ta = {0};
  AirMachineCode tc = {0};
  AirRelocs tr = {0};
  unsigned *live_out_h = NULL;
  int assigned[4];
  if (!edge_need || !block_map || !split_blk || !vmap || !borders_in || !borders_out)
    goto mat_done;

  unsigned extra_vals = 0, nb_new = n;
  for (unsigned p = 0; p < n; ++p) {
    if (!g.reachable[p]) continue;
    int multi = (g.off[p + 1u] - g.off[p]) > 1u;
    for (unsigned e = g.off[p]; e < g.off[p + 1u]; ++e) {
      unsigned s = g.to[e];
      unsigned cnt = 0;
      for (unsigned j = 0; j < nsplits; ++j) {
        unsigned v = splits[j].var;
        int live_s = (in_live[(size_t)s * nw + (v >> 6)] >> (v & 63u)) & 1u;
        if (!live_s) continue;
        if (!splits[j].member[p] && splits[j].member[s]) cnt++;
        if (splits[j].has_write && splits[j].member[p] && !splits[j].member[s]) cnt++;
      }
      if (cnt) {
        edge_need[e] = cnt;
        extra_vals += 2u * cnt;
        if (multi) nb_new++;
      }
    }
  }
  if (nb_new > AIR_MAX_BLOCKS || f->nv + extra_vals > AIR_MAX_VALUES) goto mat_done;

  /* Assign block indices (placing split fallthrough right after JNZ pred). */
  unsigned next_b = 0;
  for (unsigned b = 0; b < n; ++b) {
    block_map[b] = next_b++;
    unsigned e0 = g.off[b];
    if (g.reachable[b] && f->block[b].exit == AIR_JNZ && edge_need[e0])
      split_blk[e0] = next_b++;
  }
  unsigned extra_b = next_b;
  for (unsigned b = 0; b < n; ++b)
    if (g.reachable[b] && g.off[b + 1u] - g.off[b] > 1u)
      for (unsigned e = g.off[b]; e < g.off[b + 1u]; ++e)
        if (!split_blk[e] && edge_need[e])
          split_blk[e] = extra_b++;

  /* Compute physical liveness masks for X64Holes. */
  for (unsigned b = 0; b < n; ++b) {
    for (unsigned j = 0; j < nsplits; ++j) {
      unsigned v = splits[j].var;
      unsigned bit = 1u << (unsigned)splits[j].reg;
      if (splits[j].member[b]) {
        if ((in_live[(size_t)b * nw + (v >> 6)] >> (v & 63u)) & 1u)
          borders_in[b] |= bit;
        if ((out_live[(size_t)b * nw + (v >> 6)] >> (v & 63u)) & 1u)
          borders_out[b] |= bit;
      }
    }
  }
  live_out_h = (unsigned *)calloc(nb_new, sizeof *live_out_h);
  if (!live_out_h) goto mat_done;
  for (unsigned b = 0; b < n; ++b) {
    unsigned first = g.off[b], end = g.off[b + 1u];
    live_out_h[block_map[b]] = !g.reachable[b] ? ~0u
        : (end - first == 1u ? borders_in[g.to[first]] : borders_out[b]);
    for (unsigned e = first; e < end; ++e)
      if (split_blk[e]) live_out_h[split_blk[e]] = borders_in[g.to[e]];
  }

  /* Populate trial AirFunction buffers. */
  trial = *f;
  trial.nv = 0;
  trial.nb = nb_new;
  trial.vcap = f->nv + extra_vals + 4u;
  trial.bcap = nb_new;
  trial.nvars = nsplits + nvars;
  trial.varcap = trial.nvars;
  trial.nswitch_cases = 0;
  trial.nswitches = 0;
  trial.switchcap = f->nswitches;
  trial.switch_casecap = f->nswitch_cases;
  trial.callcap = f->ncalls;
  trial.call_argcap = f->ncall_args;
  trial.block_counts = NULL; /* block count array length changed if edges split */
  trial.branch_prob = NULL;
  trial.v = (AirValue *)malloc(trial.vcap * sizeof *trial.v);
  trial.block = (AirBlock *)calloc(nb_new, sizeof *trial.block);
  trial.vars = (AirVar *)calloc(trial.varcap, sizeof *trial.vars);
  trial.switches = f->nswitches ? (AirSwitch *)calloc(f->nswitches, sizeof *trial.switches) : NULL;
  trial.switch_cases = f->nswitch_cases ? (AirSwitchCase *)calloc(f->nswitch_cases, sizeof *trial.switch_cases) : NULL;
  trial.calls = f->ncalls ? (AirCall *)malloc(f->ncalls * sizeof *trial.calls) : NULL;
  trial.call_args = f->ncall_args ? (AirCallArg *)malloc(f->ncall_args * sizeof *trial.call_args) : NULL;
  if (!trial.v || !trial.block || !trial.vars ||
      (f->nswitches && !trial.switches) || (f->nswitch_cases && !trial.switch_cases) ||
      (f->ncalls && !trial.calls) || (f->ncall_args && !trial.call_args))
    goto mat_done;

  for (unsigned j = 0; j < nsplits; ++j) {
    trial.vars[j] = (AirVar){.type = f->vars[splits[j].var].type};
    assigned[j] = splits[j].reg;
  }
  for (unsigned v = 0; v < nvars; ++v)
    trial.vars[nsplits + v] = (AirVar){.type = f->vars[v].type, .vec_bytes = f->vars[v].vec_bytes};

  int var_split_idx[256];
  for (unsigned v = 0; v < nvars; ++v) var_split_idx[v] = -1;
  for (unsigned j = 0; j < nsplits; ++j) var_split_idx[splits[j].var] = (int)j;

  int overflow = 0;
  unsigned nreloads = 0, nstores = 0;
  for (unsigned b = 0; b < n; ++b) {
    const AirBlock *old = f->block + b;
    AirBlock *bb = trial.block + block_map[b];
    *bb = *old;
    bb->start = trial.nv;
    for (unsigned i = old->start; i < old->end; ++i) {
      AirValue av = f->v[i];
      int ar = air_arity(av.op);
      if (ar >= 1 || (av.op == AIR_CALL && !f->calls[av.aux].is_short)) av.a = vmap[av.a];
      if (ar >= 2) av.b = vmap[av.b];
      if (ar == 3) av.c = vmap[av.c];
      if (av.op == AIR_VGET || av.op == AIR_VSET) {
        unsigned vi = (unsigned)av.imm;
        int sj = var_split_idx[vi];
        if (sj >= 0 && splits[sj].member[b]) av.imm = (uint64_t)sj;
        else av.imm = (uint64_t)(nsplits + vi);
      }
      vmap[i] = x64_vrs_emit(&trial, av, &overflow);
    }
    if (air_exit_has_value(bb->exit)) bb->result = vmap[old->result];
    unsigned first = g.off[b], end = g.off[b + 1u];
    if (g.reachable[b] && end - first == 1u && edge_need[first])
      x64_vrs_emit_edge(&trial, f, splits, nsplits, in_live, nw, b, g.to[first],
                        &overflow, &nreloads, &nstores);
    bb->end = trial.nv;
    if (bb->exit == AIR_SWITCH) {
      AirSwitch sw = f->switches[old->target];
      unsigned start = sw.start;
      sw.start = trial.nswitch_cases;
      sw.default_block = split_blk[first] ? split_blk[first] : block_map[g.to[first]];
      for (unsigned k = 0; k < sw.count; ++k) {
        unsigned e = first + 1u + k;
        AirSwitchCase sc = f->switch_cases[start + k];
        sc.block = split_blk[e] ? split_blk[e] : block_map[g.to[e]];
        trial.switch_cases[trial.nswitch_cases++] = sc;
      }
      bb->target = trial.nswitches;
      trial.switches[trial.nswitches++] = sw;
    } else if (bb->exit == AIR_JMP) {
      unsigned e = end - 1u;
      bb->target = split_blk[e] ? split_blk[e] : block_map[g.to[e]];
    } else if (bb->exit == AIR_JNZ) {
      unsigned e = end - 1u;
      unsigned new_ft = split_blk[first] ? split_blk[first] : block_map[g.to[first]];
      bb->target = split_blk[e] ? split_blk[e] : block_map[g.to[e]];
      if ((old->flags & AIR_BLOCK_EXPLICIT_FALSE) || new_ft != block_map[b] + 1u)
        air_block_set_jnz_false(bb, new_ft);
      else
        air_block_clear_jnz_false(bb);
    }
    if (bb->exit == AIR_JNZ && split_blk[first]) {
      AirBlock *edge = trial.block + split_blk[first];
      edge->start = trial.nv;
      x64_vrs_emit_edge(&trial, f, splits, nsplits, in_live, nw, b, g.to[first],
                        &overflow, &nreloads, &nstores);
      edge->end = trial.nv;
      edge->exit = AIR_JMP;
      edge->target = block_map[g.to[first]];
    }
  }
  for (unsigned b = 0; b < n; ++b) {
    if (!g.reachable[b] || g.off[b + 1u] - g.off[b] <= 1u) continue;
    for (unsigned e = g.off[b]; e < g.off[b + 1u]; ++e) {
      if (split_blk[e] >= next_b) {
        AirBlock *edge = trial.block + split_blk[e];
        edge->start = trial.nv;
        x64_vrs_emit_edge(&trial, f, splits, nsplits, in_live, nw, b, g.to[e],
                          &overflow, &nreloads, &nstores);
        edge->end = trial.nv;
        edge->exit = AIR_JMP;
        edge->target = block_map[g.to[e]];
      }
    }
  }
  for (unsigned i = 0; i < f->ncalls; ++i) {
    trial.calls[i] = f->calls[i];
    if (trial.calls[i].has_vargc_val) trial.calls[i].vargc_val = vmap[f->calls[i].vargc_val];
  }
  for (unsigned i = 0; i < f->ncall_args; ++i) {
    trial.call_args[i] = f->call_args[i];
    if (f->call_args[i].val < f->nv) trial.call_args[i].val = vmap[f->call_args[i].val];
  }
  if (overflow || !air_valid(&trial)) goto mat_done;
  if (!air_reserve_values(&trial, &ta)) goto mat_done;
  for (unsigned b = 0; b < trial.nb; ++b)
    air_liveness_block(&trial, &ta, trial.block + b);
  if (trial.ncalls) (void)air_mark_sibling_tail_calls(&trial);
  AirX64OptStats saved_stats = {0};
  if (f->x64_opt_stats) {
    saved_stats = *f->x64_opt_stats;
    *f->x64_opt_stats = pre_stats;
  }
  X64Holes holes = {.out = live_out_h, .regional_splits = nsplits};
  if (!codegen_fn(&trial, &ta, &tc, relocs ? &tr : NULL, NULL, assigned, nsplits, &holes)) {
    if (f->x64_opt_stats) *f->x64_opt_stats = saved_stats;
    goto mat_done;
  }
  /* Reject any plan that increases local SSA spilling, displaces any baseline
   * register-resident AirVar, fails to color a split, or incurs disproportionate
   * static transfer overhead relative to weighted spill traffic saved. */
  int regressed = (ta.slots > ba->slots) ||
                  (nreloads + nstores > 6u && total_saved < 3.0 * total_xfer);
  if (!regressed && ta.var_reg) {
    for (unsigned j = 0; j < nsplits; ++j)
      if (ta.var_reg[j] < 0) { regressed = 1; break; }
    for (unsigned w = 0; w < nvars && !regressed; ++w)
      if (ba->var_reg[w] >= 0 && ta.var_reg[nsplits + w] < 0) regressed = 1;
  }
  if (regressed) {
    if (f->x64_opt_stats) *f->x64_opt_stats = saved_stats;
    goto mat_done;
  }
  f->x64_frame_base_disp = trial.x64_frame_base_disp;
  *out = tc;
  if (relocs) *relocs = tr;
  tc = (AirMachineCode){0};
  tr = (AirRelocs){0};
  ok = 1;
  if (getenv("AIR_CROSS_SSA_TRACE"))
    fprintf(stderr, "var-regional-split blocks=%u->%u splits=%u reloads=%u stores=%u saved=%.1f xfer=%.1f\n",
            f->nb, trial.nb, nsplits, nreloads, nstores, total_saved, total_xfer);

mat_done:
  free(tc.bytes);
  air_relocs_dispose(&tr);
  air_release_allocation(&ta);
  free(trial.v);
  free(trial.block);
  free(trial.vars);
  free(trial.switches);
  free(trial.switch_cases);
  free(trial.calls);
  free(trial.call_args);
  free(live_out_h);
  free(edge_need);
  free(block_map);
  free(split_blk);
  free(vmap);
  free(borders_in);
  free(borders_out);

done:
  for (unsigned j = 0; j < nsplits; ++j) free(splits[j].member);
  free(loop_mem);
  free(sets);
  free(var_ok);
  free(local_pres);
  free(vol_used);
  free(reg_busy);
  free(rank);
  free(cand_R);
  free(dom_work);
  x64_region_freq_free(&rf);
  air_flow_free(&g);
  air_release_allocation(&ba_local);
  return ok;
}
