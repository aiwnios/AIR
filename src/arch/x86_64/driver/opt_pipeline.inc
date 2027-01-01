/* Generic native callers already own the AIR homes; no frontend identity
 * reconstruction or extra IR is needed for either residency policy. */
static int x64ra_synth_request(const AirFunction *f, AirCrossRequest *req,
                              AirCrossSource **owned, int leaf_only) {
  AirCrossSource *srcs=NULL;
  if(f->nvars){
    srcs=(AirCrossSource*)calloc(f->nvars,sizeof *srcs);
    if(!srcs)return 0;
    for(unsigned vi=0;vi<f->nvars;vi++){
      AirType vt=f->vars[vi].type;
      if(vt==AIR_I64||vt==AIR_U64||vt==AIR_I32||vt==AIR_U32||vt==AIR_F64||
         vt==AIR_F32||vt==AIR_BOOL||vt==AIR_SVEC)
        srcs[vi]=(AirCrossSource){.cir=vi+1u,.type=vt,.local=1,
          .bits=vt==AIR_BOOL?1u:(vt==AIR_I32||vt==AIR_U32||vt==AIR_F32)?32u:64u,
          .is_unsigned=vt==AIR_U64||vt==AIR_U32||vt==AIR_BOOL};
    }
  }
  *owned=srcs;
  *req=(AirCrossRequest){.source=srcs,.count=f->nvars,.allocate=1,
    .native_scalar_residency=1,
    .use_loop_invariants=!leaf_only&&(f->x64_opt_flags&
        (AIR_X64_OPT_VIRTUAL_LICM|AIR_X64_OPT_PRIVATE_SCALE_LICM))!=0};
  return 1;
}

static int x64_entry_core(AirFunction *f, AirMachineCode *out, AirRelocs *relocs,
                          AirCompileError *error, AirCrossRequest *cross, int simd,
                          const AirSsaOptStats *canon_stats, int skip_legacy_ssa,
                          AirPassState *pre_ps, const AirCrossSourceView *view) {
  if (!x64_validate_fn(f, error)) return 0;
#if AIR_EXPERIMENTAL_DEMAND_BITS
  /* Resolve once; no getenv on every function. Off liveness dispatches to
     the constant-specialized baseline transfer, not the summary worker. */
  static int db_init;
  if (!__atomic_load_n(&db_init,__ATOMIC_ACQUIRE)) {
    const char *q = getenv("AIR_EXPERIMENT_DEMANDED_BITS");
    int mode = q && q[0] == 't' ? 1 : q && q[0] == '1' ? 2 : q
        && q[0] == 'a' ? 3 : 0;
    __atomic_store_n(&air_db_policy,mode,__ATOMIC_RELAXED);
    __atomic_store_n(&db_init,1,__ATOMIC_RELEASE);
  }
  int db_mode = __atomic_load_n(&air_db_policy,__ATOMIC_RELAXED);
#endif
  if (simd && (!air_flow_safe(f) || !air_cross_vectors(f))) return 0;
  if (!canon_stats && !pre_ps)(void)air_rewrite_loop_idioms(f);
  AirAllocation a = {0};
  AirPassState ps;
  if (pre_ps && pre_ps->f == f) {
    ps = *pre_ps;
    *pre_ps = (AirPassState){0};
  } else {
    air_pass_state_init(&ps, f);
  }
  AirTarget sched_target = AIR_X64_WIN64
      ? AIR_TARGET_X64_WIN64 : AIR_TARGET_X64_SYSV;
  AirSchedMode sched_mode = air_native_sched_mode(f, sched_target);
  unsigned nb_pre_opt = f->nb;
  int ok = air_optimize(f, &a);
  if (ok && pre_ps) {
    /* air_optimize may rewrite values/terminators in place; force flow_values_dirty
     * so air_ps_flow_targets re-checks edges and refreshes block[] without full rebuild. */
    if (f->nb != nb_pre_opt) air_pass_invalidate(&ps, AIR_MUT_CFG);
    else air_pass_invalidate(&ps, AIR_MUT_VALUES | AIR_MUT_MEM);
  }
  if (f->x64_opt_stats) {
    *f->x64_opt_stats = (AirX64OptStats){0};
    if (canon_stats) {
      f->x64_opt_stats->ssa_folds =
          canon_stats->sccp_consts + canon_stats->sccp_phis +
      canon_stats->gvn_reused + canon_stats->gvn_identities +
      canon_stats->mem_loads_fwd;
      f->x64_opt_stats->licm_hoists = canon_stats->licm_hoists;
    }
  }
  if (ok && !skip_legacy_ssa &&
      (!cross || (!simd && (f->nb <= AIR_CFG_MAX_BLOCKS || air_flow_sparse_dispatch(f)))) &&
      (f->x64_opt_flags & AIR_X64_OPT_VIRTUAL_SSA)) {
    AirSsaStats ssa = cross ? air_global_ssa_wide_ps(f,&a,0,0,1,&ps) : air_global_ssa_policy(f, &a, 0);
    if (f->x64_opt_stats) {
      f->x64_opt_stats->ssa_slots += ssa.slots;
      f->x64_opt_stats->ssa_folds += ssa.folds;
      f->x64_opt_stats->ssa_dead += ssa.dead;
    }
    if (ssa.folds || ssa.dead) {
      unsigned nb_pre = f->nb;
      ok = X64_INTERNAL_VALID(f) && air_optimize(f, &a);
      air_pass_invalidate(&ps, f->nb != nb_pre ? AIR_MUT_CFG : (AIR_MUT_VALUES | AIR_MUT_SLOTS));
    }
  }
  if (ok && air_function_vector_ssa_enabled(f)) {
    AirVSsaStats vs = air_vector_ssa_policy(f, &a);
    if (f->x64_opt_stats) {
      f->x64_opt_stats->vssa_homes = vs.homes;
      f->x64_opt_stats->vssa_forwards = vs.forwards;
      f->x64_opt_stats->vssa_copies_dead = vs.copies_dead;
      f->x64_opt_stats->vssa_reg_phis = vs.reg_phis;
    }
    if (vs.forwards || vs.copies_dead || vs.reg_phis) {
      unsigned nb_pre = f->nb;
      ok = X64_INTERNAL_VALID(f) && air_optimize(f, &a);
      air_pass_invalidate(&ps, f->nb != nb_pre ? AIR_MUT_CFG : (AIR_MUT_VALUES | AIR_MUT_MEM));
    }
  }
  int replace_licm = cross && cross->allocate && cross->use_loop_invariants
      && !simd && x64ra_requested(f,cross);
  if (ok && !replace_licm && (f->x64_opt_flags & AIR_X64_OPT_VIRTUAL_LICM)) {
    /* One bounded hoist, and no speculation of C memory (even private
       frame storage). The opt-in wide path admits calls and switches. */
    unsigned hoisted = air_licm_policy_ps(f, &a, 1, 0, 0, &ps) != 0;
    if (f->x64_opt_stats) f->x64_opt_stats->licm_hoists += hoisted;
    if (hoisted) {
      unsigned nb_pre = f->nb;
      ok = X64_INTERNAL_VALID(f) && air_optimize(f, &a);
      air_pass_invalidate(&ps, f->nb != nb_pre ? AIR_MUT_CFG : (AIR_MUT_VALUES | AIR_MUT_SLOTS));
    }
  }
  if (ok && !replace_licm && (f->x64_opt_flags & AIR_X64_OPT_PRIVATE_SCALE_LICM)) {
    /* The C adapter proved that all promoted locals have private homes.
     * Speculate only compiler-owned slot reads and pure integer arithmetic;
     * a frame slot or arbitrary pointee is never eligible. */
    unsigned hoisted = 0;
    while (ok && hoisted<4 && air_licm_policy_ps(f,&a,2,0,1,&ps)) {
      hoisted++;
      /* Inserting the cloned values renumbers everything after the cut.
       * The next invariant proof must not consult last[] at old indices:
       * it could treat a loop-carried VSET as dead. Rebuild before rescanning. */
      unsigned nb_pre = f->nb;
      ok = X64_INTERNAL_VALID(f) && air_optimize(f, &a);
      air_pass_invalidate(&ps, f->nb != nb_pre ? AIR_MUT_CFG : (AIR_MUT_VALUES | AIR_MUT_SLOTS));
    }
    if (f->x64_opt_stats)f->x64_opt_stats->licm_hoists += hoisted;
  }
  if (ok) {
    unsigned nb_pre = f->nb, nv_pre = f->nv;
    air_rewrite_slot_branches(f, &a);
    if (f->nb != nb_pre) air_pass_invalidate(&ps, AIR_MUT_CFG);
    else if (f->nv != nv_pre) air_pass_invalidate(&ps, AIR_MUT_VALUES | AIR_MUT_CFG);
  }
  if (ok && (f->x64_opt_flags & AIR_X64_OPT_CFG_THREAD)) {
    /* Bounded extra threading after all IR rewrites: retarget forwarder
       edges (including switch case maps) and drop emptied trampolines. */
    unsigned pruned = 0;
    unsigned threaded = air_cfg_thread_jumps_ps(f, 64, &pruned, &ps);
    if (f->x64_opt_stats) {
      f->x64_opt_stats->cfg_threads = threaded;
      f->x64_opt_stats->cfg_blocks = pruned;
    }
    if (threaded && !X64_INTERNAL_VALID(f)) ok = 0;
  }
  /* Slot-branch rewriting above can leave whole blocks unreachable after the
   * shared optimizer's own cleanup already ran; drop them before scheduling. */
  if (ok && air_remove_unreachable_blocks(f, &a))
  air_pass_invalidate(&ps, AIR_MUT_CFG);
  AirFunction *orig_f = f;
  AirFunction loop_copy = {0};
  int loop_copied = 0;
  if (ok && f->is_aot && !simd && !f->x64_cfi &&
      !f->block_counts && !f->branch_prob && !f->cir_hazard_certs &&
      !f->nasms && !f->npins && !f->has_setjmp && !f->x64_gnu_setjmp &&
      !f->is_vararg && !f->x64_place_raw && !f->bc_fail_fn && !f->e2k_blocks &&
      f->nb >= 2u && f->nb <= AIR_UNSWITCH_MAX_BLOCKS && f->nv <= AIR_UNSWITCH_MAX_VALUES) {
    int has_back = 0, has_jmpi = 0;
    for (unsigned k = 0; k < f->nb; ++k) {
      if (f->block[k].exit == AIR_JMPI) {
        has_jmpi = 1;
        break;
      }
      if (air_block_has_backedge(&f->block[k], k)) has_back = 1;
    }
    if (has_back && !has_jmpi) {
      /* Reuse cached AirFlow + AirLoopInfo from AirPassState to skip copying
       * functions with no eligible innermost loops and avoid redundant builds. */
      AirFlow *lg = air_ps_flow_mode(&ps, 0);
      const AirLoopInfo *lli = lg ? air_ps_loops(&ps) : NULL;
      int any_eligible = 0;
      if (lli && lli->nloops) {
        for (uint32_t lid = 0; lid < lli->nloops; ++lid) {
          const AirLoop *lp = &lli->loops[lid];
          if (lp->first_child == AIR_FLOW_NONE && !lp->irreducible &&
              lp->preheader != AIR_FLOW_NONE && lp->pre_edge != AIR_FLOW_NONE &&
              lp->block_cnt <= AIR_UNSWITCH_MAX_LOOP_BLOCKS) {
            any_eligible = 1;
            break;
          }
        }
      }
      if (any_eligible && air_loop_opt_copy_begin(f, &loop_copy)) {
        int lc_changed = 0;
        if (air_loop_unswitch_borrowed(&loop_copy, lg, lli, NULL)) {
          lc_changed = 1;
          ok = X64_INTERNAL_VALID(&loop_copy) && air_optimize(&loop_copy, &a);
          if (ok)(void)air_remove_unreachable_blocks(&loop_copy, &a);
        }
        if (ok && !f->x64_debug &&
            air_iv_sr_borrowed(&loop_copy,
                               lc_changed ? NULL : lg,
                               lc_changed ? NULL : lli, NULL)) {
          lc_changed = 1;
          ok = X64_INTERNAL_VALID(&loop_copy) && air_optimize(&loop_copy, &a);
        }
        if (ok && lc_changed) {
          f = &loop_copy;
          loop_copied = 1;
          air_pass_state_rebind(&ps, f);
        } else {
          air_loop_opt_copy_end(&loop_copy);
          if (!ok) ok = air_optimize(f, &a);
        }
      }
    }
  }
  /* Honor frontend CIR hazard certificates like the RISC scheduler does. */
  AirSchedTarget tgt = air_sched_target_default(sched_target);
  /* Pressure-aware scheduling budget: compute the actual local GPR and XMM
   * pool left after cross-block AirVars claim callee-saved GPRs and XMM homes,
   * so high-pressure blocks trigger live-range shortening before allocation. */
  int synth_residency = !cross && !simd && f->nb >= 2 &&
  (f->x64_opt_flags &(AIR_X64_OPT_GLOBAL_REGALLOC | AIR_X64_OPT_GRAPH_REGALLOC))
      != 0 &&
  (!(f->x64_opt_flags & AIR_OPT_FEATURES) ||
      (air_function_feature_enabled(f, AIR_OPT_FEATURE_CROSS_SSA) &&
       air_function_feature_enabled(f, AIR_OPT_FEATURE_CROSS_ALLOC))) &&
  x64ra_can_run_ex(f, 1);
  int leaf_synth=!AIR_X64_WIN64&&!cross&&!simd&&f->nvars&&
    air_x64_leaf_linear_requested(f)&&x64ra_can_run_ex(f,1);
  /* A cheap-tier explicit leaf trial doesn't repeat the scheduler or build
   * a residency pressure plan. Existing hot/AOT trials retain theirs. */
  int cheap_leaf=leaf_synth&&!synth_residency&&!f->is_aot;
  int want_residency = (cross && cross->allocate && !simd && x64ra_requested(f, cross))
      || synth_residency || (leaf_synth&&!cheap_leaf);
  if (f->x64_opt_flags & AIR_X64_OPT_GLOBAL_REGALLOC) {
    unsigned n_gpr_vars = 0, n_xmm_vars = 0;
    for (unsigned vi = 0; vi < f->nvars; vi++) {
      if (!f->vars[vi].uses) continue;
      if (air_is_xmm_type(f->vars[vi].type)) n_xmm_vars++;
      else n_gpr_vars++;
    }
    unsigned cs_total = AIR_X64_WIN64 ? 7u : 5u;
    unsigned cs_free = n_gpr_vars >= cs_total ? 0u : (cs_total - n_gpr_vars);
    unsigned base_g = AIR_X64_WIN64 ? 4u : 5u;
    unsigned lim_g = base_g + cs_free;
    if (lim_g > (AIR_X64_WIN64 ? 8u : 10u)) lim_g = AIR_X64_WIN64 ? 8u : 10u;
    tgt.gpr_limit = lim_g;
    if (!AIR_X64_WIN64 && n_xmm_vars > 0) {
      unsigned xmm_used = n_xmm_vars > 8u ? 8u : n_xmm_vars;
      tgt.fpr_limit = 12u - xmm_used;
    }
  }
  tgt.hazard_certs = f->cir_hazard_certs;
  tgt.nhazard_certs = f->ncir_hazard_certs;
  tgt.pass_state = &ps;
#if !AIR_X64_WIN64
  AirFunction guarded = {0};
  if (ok && !simd && !AIR_X64_WIN64 && f->is_aot && f->enable_unroll &&
      (f->x64_opt_flags&AIR_X64_OPT_GLOBAL_REGALLOC)) {
    AirUnrollCaps caps = air_unroll_caps_default();
    AirUnrollStats stats;
    if (air_unroll_guarded_rotated(f,&guarded,&caps,&stats)) {
      AirAllocation ga = {0};
      if (air_optimize(&guarded,&ga) && X64_INTERNAL_VALID(&guarded)) {
        air_release_allocation(&a);
        a = ga;
        f = &guarded;
        air_pass_state_rebind(&ps, f);
      } else air_release_allocation(&ga);
    }
  }
#endif
#if AIR_EXPERIMENTAL_DEMAND_BITS
  /* Read-only census and mutation use the same proof; disabled by default.
     Late enough to exclude already optimized-away local masks. */
  if (ok&&f->is_aot&&!simd&&!f->x64_debug&&!f->x64_cfi&&db_mode) {
    AirDemandBitsStats ds = air_demand_bits(f,&a,db_mode==1?1:2);
    if (ds.seeds&&db_mode!=2)fprintf(stderr,"AIR_DB seeds=%u blocks=%u ext=%u mask=%u removed=%u oversize=%u fn=%s\n",
                        ds.seeds,ds.blocks,ds.ext,ds.mask,ds.removed,ds.oversize,
                        cross&&cross->trace_name?cross->trace_name:"?");
    if (ds.removed)ok = X64_INTERNAL_VALID(f);
  }
#endif
  /* Trace only: avoid forcing extra score replays in normal builds. */
  AirSchedStats tbaa_stats = {0};
  static int tbaa_trace_init = -1;
  int tbaa_trace = __atomic_load_n(&tbaa_trace_init, __ATOMIC_ACQUIRE);
  if (tbaa_trace < 0) {
    tbaa_trace = getenv("AIR_TBAA_TRACE") != NULL ? 1 : 0;
    __atomic_store_n(&tbaa_trace_init, tbaa_trace, __ATOMIC_RELEASE);
  }
  if (ok && want_residency) {
    AirCrossRequest synth = {0};
    AirCrossSource *srcs = NULL;
    AirCrossRequest *use_req = cross;
    int ready = 1;
    if(!use_req){
      ready=x64ra_synth_request(f,&synth,&srcs,leaf_synth&&!synth_residency);
      use_req=&synth;
    }
    int done = ready && x64_trial_schedule(f, &a, &tgt, sched_mode, use_req, out, relocs, tbaa_trace, &ps, view);
    free(srcs);
    if (done) {
      air_ps_trace_summary(&ps, "x64");
      air_pass_state_dispose(&ps);
      air_release_allocation(&a);
      if (f != orig_f) {
        orig_f->x64_frame_base_disp = f->x64_frame_base_disp;
        orig_f->x64_clob_valid = f->x64_clob_valid;
        orig_f->x64_clob_gpr = f->x64_clob_gpr;
        orig_f->x64_clob_xmm = f->x64_clob_xmm;
      }
#if !AIR_X64_WIN64
      free(guarded.v);
      free(guarded.block);
#endif
      if (loop_copied) air_loop_opt_copy_end(&loop_copy);
      return 1;
    }
  }
  ok = ok && air_schedule_with_residency(f,&a,&tgt,sched_mode,tbaa_trace?&tbaa_stats:NULL,NULL,NULL);
  if (tbaa_trace)x64_trace_sched(f,tbaa_stats,&ps);
  if(ok&&cheap_leaf&&air_x64_leaf_linear_requested(f)){
    AirCrossRequest req={0};AirCrossSource *srcs=NULL;
    int done=x64ra_synth_request(f,&req,&srcs,1)&&x64_cross_try(f,&req,out,relocs,0,&ps,view);
    free(srcs);
    if(done){
      air_ps_trace_summary(&ps,"x64");
      air_pass_state_dispose(&ps);
      air_release_allocation(&a);
      if(f!=orig_f){
        orig_f->x64_frame_base_disp=f->x64_frame_base_disp;
        orig_f->x64_clob_valid=f->x64_clob_valid;
        orig_f->x64_clob_gpr=f->x64_clob_gpr;
        orig_f->x64_clob_xmm=f->x64_clob_xmm;
      }
#if !AIR_X64_WIN64
      free(guarded.v);free(guarded.block);
#endif
      if(loop_copied)air_loop_opt_copy_end(&loop_copy);
      return 1;
    }
  }
  /* No renumbering between constructing SSA and destroying it for RA.
   * Keep the scheduled function intact on any unsupported input or OOM. */
  AirCrossLower lowered = {0};
  AirFunction *scheduled = f;
  if (ok && cross && f->is_aot && (simd || f->nb > AIR_CFG_MAX_BLOCKS)) {
    /* Local rewrites can kill a float or vector instruction by replacing
     * only its opcode. NOP defines no value, but stale result types fail
     * the F32 or concrete-width checks. Canonicalize on the private trial
     * before revalidating. Any use of a NOP still fails verification. */
    if (simd)
    for (unsigned i = 0; i < f->nv; ++i)
    if (f->v[i].op == AIR_NOP)
    air_make_nop(&f->v[i]);
    if (cross->allocate && x64_cross_try(f, cross, out, relocs, simd, &ps, view)) {
      air_ps_trace_summary(&ps, "x64");
      air_pass_state_dispose(&ps);
      air_release_allocation(&a);
      if (f != orig_f) {
        orig_f->x64_frame_base_disp = f->x64_frame_base_disp;
        orig_f->x64_clob_valid = f->x64_clob_valid;
        orig_f->x64_clob_gpr = f->x64_clob_gpr;
        orig_f->x64_clob_xmm = f->x64_clob_xmm;
      }
#if !AIR_X64_WIN64
      free(guarded.v);
      free(guarded.block);
#endif
      if (loop_copied) air_loop_opt_copy_end(&loop_copy);
      return 1;
    }
    if (simd) {
      air_ps_trace_summary(&ps, "x64");
      air_pass_state_dispose(&ps);
      air_release_allocation(&a);
#if !AIR_X64_WIN64
      free(guarded.v);
      free(guarded.block);
#endif
      if (loop_copied) air_loop_opt_copy_end(&loop_copy);
      return 0; /* The caller owns a pristine pre-vectorization retry. */
    }
    AirCross x = {.source_view = view};
    if (air_cross_build(&x, f, cross) && air_cross_lower(&x, &lowered) &&
        air_reserve_values(&lowered.out, &a)) {
      f = &lowered.out;
      for (unsigned b = 0; b < f->nb; b++) air_liveness_block(f, &a, f->block+b);
      cross->applied = 1;
    }
    air_cross_free(&x);
  }
  if (ok && f->ncalls)(void)air_mark_sibling_tail_calls(f);
  if (ok) ok = x64_codegen_assigned_ps(f, &a, out, relocs, error, NULL, 0, NULL, &ps);
  else air_compile_fail(error, "x86-64 optimization or scheduling failed", 0);
  air_ps_trace_summary(&ps, "x64");
  air_pass_state_dispose(&ps);
  if (f != scheduled) {
    scheduled->x64_frame_base_disp = f->x64_frame_base_disp;
    scheduled->x64_clob_valid = f->x64_clob_valid;
    scheduled->x64_clob_gpr = f->x64_clob_gpr;
    scheduled->x64_clob_xmm = f->x64_clob_xmm;
    f = scheduled;
  }
  air_cross_dispose(&lowered);
  air_release_allocation(&a);
  if (ok && f != orig_f) {
    orig_f->x64_frame_base_disp = f->x64_frame_base_disp;
    orig_f->x64_clob_valid = f->x64_clob_valid;
    orig_f->x64_clob_gpr = f->x64_clob_gpr;
    orig_f->x64_clob_xmm = f->x64_clob_xmm;
  }
#if !AIR_X64_WIN64
  free(guarded.v);
  free(guarded.block);
#endif
  if (loop_copied) air_loop_opt_copy_end(&loop_copy);
  return ok;
}
