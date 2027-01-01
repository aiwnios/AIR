/* Borrow a physical-edge AirFlow from AirPassState while enforcing the exact
 * admission preconditions of air_cross_prepare_flow_mode(). */
static int x64_cross_prepare_ps(AirPassState *ps, const AirFunction *f, int simd,
                                int project_hints, AirFlow **out_flow) {
  *out_flow = NULL;
  if (!ps || ps->f != f) return 0;
  int allow_meta = project_hints;
  if (air_flow_sparse_dispatch(f) && !simd) {
    if ((f->source_hints && !project_hints) || !air_flow_safe_ex(f, 1, allow_meta)) return 0;
    int indirect = 0;
    for (unsigned b = 0; b < f->nb; ++b) indirect |= f->block[b].exit
        == AIR_JMPI;
    unsigned *targets = NULL, nt = 0;
    if (!air_ssa_indirect_targets(f, &targets, &nt)) return 0;
    int ok = 0;
    if (indirect == !!nt) {
      ok = 1;
      if (!nt) {
        for (unsigned i = 0; i < f->nv; i++)
        if (f->v[i].op == AIR_RAW_ASM || f->v[i].op == AIR_LADDR) {
          ok = 0;
          break;
        }
      } else {
        unsigned nj = 0;
        for (unsigned b = 0; b < f->nb; b++) nj += f->block[b].exit == AIR_JMPI;
        if (nj > 65536u / nt) ok = 0;
      }
      if (ok) {
        *out_flow = air_ps_flow_targets(ps, targets, nt, 1);
        ok = (*out_flow != NULL && (*out_flow)->idom != NULL);
      }
    }
    free(targets);
    return ok;
  }
  if (!air_flow_safe_ex(f, allow_meta, allow_meta) || (!allow_meta && f->nasms) ||
      (simd && !air_cross_vectors(f))) return 0;
  for (unsigned i = 0; i < f->nv; i++)
  if (f->v[i].op == AIR_LADDR || (!allow_meta && f->v[i].op == AIR_RAW_ASM)) return 0;
  *out_flow = air_ps_flow_mode(ps, 1);
  return *out_flow != NULL && (*out_flow)->idom != NULL;
}

/* Cross-block lowering can turn reused variables into single-definition
 * frame bases. Prove privacy again on this private copy, including all
 * edge copies and call arguments, before calculating native liveness.
 * Keep indices stable for the edge and origin maps. */
static void x64_drop_write_only_frame(AirFunction *f) {
  if (AIR_X64_WIN64 || !f->is_aot || !f->heavy_opt || !(f->x64_opt_flags & AIR_OPT_FEATURES) ||
      !f->frame_size || f->extra_frame || f->neg_span || f->sysv_ret_abi ||
      f->nasms || f->npins || f->has_setjmp || f->x64_gnu_setjmp || f->is_vararg ||
      f->x64_debug || f->x64_cfi || f->x64_place_raw || f->bc_fail_fn) return;
  unsigned first = f->nv;
  for (unsigned i = 0; i < f->nv; ++i) {
    const AirValue *v = f->v + i;
    if (air_is_scalar_memory(v->op)) {
      if (air_mem_is_volatile(v) || air_mem_has_unknown_mode(v)) return;
      if (v->op == AIR_LOAD && f->v[v->a].op == AIR_FRAME_ADDR) return;
      if (v->op == AIR_STORE && first == f->nv) first = i;
    } else if (v->op == AIR_CALL) {
      const AirCall *c = aa_call_record(f, v);
      if (!c || c->sysv_ret_abi) return;
    } else {
      /* Only plain scalar operations. Wide memory, atomics, raw assembly,
       * dynamic stack operations and implicit memory effects veto the trial. */
      if (v->op == AIR_PIN_GET || v->op == AIR_PIN_SET || v->op == AIR_PIN_ADDR ||
          v->op == AIR_LADDR) return;
      if (v->op > AIR_BITCAST_F2I && v->op != AIR_X64_ROR_IMM &&
          v->op != AIR_X64_CTZ && v->op != AIR_POPCNT) return;
    }
  }
  if (first == f->nv) return;
  AirAaFacts facts = {0};
  aa_build_var_frame_bases(f, &facts);
  /* Only accept direct, word-sized entry definitions as tracked bases.
   * In particular, never infer a pointer through a truncating copy. */
  if (facts.var_frame_known) {
    for (unsigned i = 0; i < f->block[0].end; ++i) {
      const AirValue *v = f->v + i;
      if (v->op == AIR_VSET && v->imm < facts.nvars && facts.var_frame_known[v->imm] &&
          (f->v[v->a].op != AIR_FRAME_ADDR || air_int_width(f->vars[v->imm].type) != 64))
      goto done;
    }
  }
  if (!aa_frame_no_escape(f, &facts)) goto done;
  /* Any frame read, even an indirect or partial one, keeps every store. */
  for (unsigned i = 0; i < f->nv; ++i) {
    const AirValue *v = f->v + i;
    if (v->op == AIR_LOAD && air_aa_frame_offset_ex(&facts, f, v->a, NULL)) goto done;
  }
  AirFrameRange local = {-(int64_t)f->frame_size, f->frame_size, 1};
  for (unsigned i = first; i < f->nv; ++i) {
    AirValue *v = f->v + i;
    if (v->op != AIR_STORE) continue;
    AirFrameRange store;
    if (!air_aa_mem_range(f, i, &store)) {
      unsigned base = v->a;
      const AirValue *addr = f->v + base;
      if (addr->op == AIR_ADD && air_int_width(addr->type) == 64 &&
          f->v[addr->b].op == AIR_IMM && f->v[addr->b].imm <= INT32_MAX)
      base = addr->a;
      if (f->v[base].op != AIR_VGET || air_int_width(f->v[base].type) != 64 ||
          !air_aa_frame_offset_ex(&facts, f, v->a, &store.offset)) continue;
      store.width = (unsigned)v->aux & 15u;
      if (store.width != 1 && store.width != 2 && store.width != 4 && store.width != 8) continue;
      store.known = 1;
    }
    if (air_aa_ranges_contains(local, store)) air_make_nop(v);
  }
  done :
  air_aa_facts_dispose(&facts);
}

/* Unified x64ra cross-block SSA allocator trial (scalar + 16/32/64B SIMD,
 * SysV + Win64, AOT + tiered JIT). */
static int x64_cross_try_mode(AirFunction *f, AirCrossRequest *request, AirMachineCode *out,
                              AirRelocs *relocs, int simd, AirPassState *ps,
                              const AirCrossSourceView *view) {
  AirCrossRequest trial = *request;
  AirCross x = {.fp_mutable = !simd && f->is_aot ? f->v : NULL, .source_view = view};
#if !AIR_X64_WIN64
  const char *mask_gvn=getenv("AIR_X64_DISPATCH_MASK_GVN");
  x.native_mask_gvn=mask_gvn&&!strcmp(mask_gvn,"1")&&!simd&&f->is_aot&&
      trial.native_scalar_residency&&!trial.gvn&&!trial.pre&&air_flow_sparse_dispatch(f)&&
      !f->npins&&!f->has_setjmp&&!f->x64_gnu_setjmp&&!f->x64_cfi&&
      !f->abi_profile&&!f->x64_place_raw;
  if(x.native_mask_gvn){
    unsigned b=0;while(b<f->nb&&f->block[b].exit!=AIR_JMPI)++b;
    x.native_mask_gvn=b<f->nb;
  }
#endif
  AirCrossLower l = {
    .project_hints = 1, .reuse_snapshots = air_cross_snapshot_enabled(f)
  };
  AirAllocation a = {0};
  AirX64OptStats stats = {0};
  AirMachineCode code = {0};
  AirRelocs refs = {0};
  int ok = 0;
  int borrowed_graph = 0, borrowed_freq = 0;
  X64Ra plan = {0};
  if (ps && ps->f == f) {
    AirFlow *pg = NULL;
    if (x64_cross_prepare_ps(ps, f, simd, 1, &pg)) {
      x.graph = *pg;
      borrowed_graph = 1;
      if ((ps->valid & AIR_CACHE_FREQ) && ps->freq.consistent) {
        const X64RegionFreq *prf = air_ps_freq_mode(ps, 1);
        if (prf && prf->consistent) {
          plan.freq = *prf;
          borrowed_freq = 1;
        }
      }
    }
  }
  if (!air_cross_build_mode(&x, f, &trial, simd))
  goto done;
  if (!simd && trial.use_loop_invariants && !f->has_setjmp && !f->npins) {
    if (!plan.freq.consistent) {
      if (ps && ps->f == f && borrowed_graph) {
        const X64RegionFreq *prf = air_ps_freq_mode(ps, 1);
        if (!prf || !prf->consistent) goto done;
        plan.freq = *prf;
        borrowed_freq = 1;
      } else if (!x64_region_freq_build_mode(f, &x.graph, &plan.freq, 1)) {
        goto done;
      }
    }
    clock_t licm_start = air_x64_phase_begin();
    (void)air_cross_licm_ps(&x, &plan.freq, (ps && ps->f == f) ? ps : NULL);
    air_x64_phase_end(licm_start, "ssa-licm", trial.trace_name, f->nb, f->nv,
                      trial.licm_loads, trial.licm_hoists);
  }
  if (!x64ra_prepare(&plan, &x, &l))
  goto done;
  if (plan.freq.edge_share) l.edge_share = plan.freq.edge_share;
  if (!air_cross_lower(&x, &l) || !air_reserve_values(&l.out, &a))
  goto done;
  if (!simd && trial.native_scalar_residency) x64_drop_write_only_frame(&l.out);
  unsigned widths[3] = {0}, spills = 0, phis = 0;
  if (simd) {
    int has_vec_home = 0;
    for (unsigned i = 1; i <= x.max_id; ++i) {
      const AirCrossValue *d = x.value + i;
      if (d->bytes && d->home) {
        has_vec_home = 1;
        break;
      }
    }
    if (!has_vec_home) goto done;
  }
  /* Preserve the stats pointer used to match the layout observer. */
  if (f->x64_opt_stats) stats = *f->x64_opt_stats;
  for (unsigned b = 0; b < l.out.nb; b++)
  air_liveness_block(&l.out, &a, l.out.block + b);
  if (l.out.ncalls)(void)air_mark_sibling_tail_calls_mode(&l.out, 0);
  plan.bind.ctx = &plan;
  plan.bind.assign = x64ra_assign;
  plan.bind.trace = plan.trace;
  X64Holes holes = {
    .residency = &plan.bind, .simd = (unsigned)simd
  };
  if (!x64_codegen_assigned(&l.out, &a, &code, relocs ? &refs : NULL, NULL,
                            l.regs, l.nlocations, &holes)) {
    if (f->x64_opt_stats) *f->x64_opt_stats = stats;
    goto done;
  }
  if (simd) {
    for (unsigned i = 1; i <= x.max_id; ++i) {
      const AirCrossValue *d = x.value + i;
      if (!d->bytes || !d->home) continue;
      if (a.var_reg[d->home - 1] < 0) ++spills;
      else ++widths[d->bytes == 16 ? 0 : d->bytes == 32 ? 1 : 2];
      phis += !!d->phi;
    }
  }
  f->x64_frame_base_disp = l.out.x64_frame_base_disp;
  f->x64_clob_valid = l.out.x64_clob_valid;
  f->x64_clob_gpr = l.out.x64_clob_gpr;
  f->x64_clob_xmm = l.out.x64_clob_xmm;
  for (unsigned j = 0; j < l.nlocations; j++) {
    if (a.var_reg[j] >= 0) ++trial.residents;
    else ++trial.stack;
  }
  if (f->x64_opt_stats) {
    if (trial.licm_hoists) f->x64_opt_stats->licm_hoists += trial.licm_hoists;
    if (f->x64_opt_flags & AIR_X64_OPT_GRAPH_REGALLOC) {
      f->x64_opt_stats->graph_regalloc_tried++;
      f->x64_opt_stats->graph_regalloc_done++;
    }
  }
  trial.applied = trial.allocated = 1;
  if (plan.paired_edges && air_function_feature_enabled(f, AIR_OPT_FEATURE_CROSS_EDGE_TRANSFERS) &&
      getenv("AIR_CROSS_SSA_TRACE"))
  fprintf(stderr, "cross-edge-transfer x64 edges=%u moves=%u removed=%u machine=%u pipeline=residency\n",
            plan.paired_edges, plan.paired_moves, 2u * plan.paired_moves, plan.bind.used);
  if (l.snapshots && getenv("AIR_CROSS_SSA_TRACE"))
  fprintf(stderr, "cross-snapshot x64 blocks=%u reads=%u reused=%u values=%u->%u\n",
            f->nb, l.snapshot_reads, l.snapshot_reuses, f->nv, l.out.nv);
  if (simd && getenv("AIR_CROSS_SSA_TRACE"))
  fprintf(stderr, "cross-simd xmm=%u ymm=%u zmm=%u phis=%u spilled=%u copies=%u splits=%u\n",
            widths[0], widths[1], widths[2], phis, spills, trial.copies, trial.splits);
  *request = trial;
  *out = code;
  if (relocs) *relocs = refs;
  ok = 1;
  done :
  if (borrowed_freq) plan.freq = (X64RegionFreq){0};
  x64ra_free(&plan);
  air_release_allocation(&a);
  air_cross_dispose(&l);
  if (borrowed_graph) {
    if (x.graph.queued) memset(x.graph.queued, 0, x.graph.n);
    x.graph = (AirFlow){0};
  }
  air_cross_free(&x);
  return ok;
}

static int x64_cross_try(AirFunction *f, AirCrossRequest *request, AirMachineCode *out,
                         AirRelocs *relocs, int simd, AirPassState *ps,
                         const AirCrossSourceView *view) {
  if (simd ? !x64ra_requested_simd(f, request) : !x64ra_can_run_ex(f, 1)) return 0;
  return x64_cross_try_mode(f, request, out, relocs, simd, ps, view);
}
