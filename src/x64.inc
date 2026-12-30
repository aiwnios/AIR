#include "private.h"
#include "air/block_cross_ssa.h"
#if AIR_EXPERIMENTAL_DEMAND_BITS
#include "air/block_demand_bits.h"
#endif
#include "air/block_sched.h"
#include "air/block_aa.h"
#include "air/pass_state.h"
#include "air/x64_layout.h"
#include "air/x64_cross_alloc.h"
#include "air/x64_ra_licm.h"
#include "air/x64_phase.h"
#include "air/x64_ra_ssa.h"
#include "air/block_ssa.h"
#include "air/block_ssa_opt.h"
#include "air/block_licm.h"
#include "air/block_loop_unswitch.h"
#include "air/block_iv_sr.h"
#include "air/block_tco.h"
#include "cfg_slot_branches.inc"
#if !AIR_X64_WIN64
#include "air/block_unroll.h"
#endif

static int no_fp_abi(const AirFunction *f, unsigned abi, int floating) {
  if(f->x64_no_x87 && air_x87_result_slots(abi))return 0;
  if(f->x64_no_sse && (floating || air_x64_vec_abi_bytes(abi) || (!air_x87_result_slots(abi) &&
      ((abi&3)==AIR_ABI_SSE || (abi>>2)==AIR_ABI_SSE))))return 0;
  return 1;
}
static int x64_op_requires_sse(AirOp op) {
  switch (op) {
  case AIR_V128_BIN_MEM:
  case AIR_V128_LANE_MEM:
  case AIR_V128_FMA_ACCUM_MEM:
  case AIR_V256_LANE_MEM:
  case AIR_X64_V256_CMP:
  case AIR_X64_V256_MOVEMASK:
  case AIR_V128_LOAD:
  case AIR_V128_STORE:
  case AIR_V128_BIN_RR:
  case AIR_V128_LANE_RR:
  case AIR_V128_SPLAT_RR:
  case AIR_V256_FMADD_RR:
  case AIR_VEC_CMP_MASK:
    return 1;
  default:
    return op >= AIR_X64_V128_CMP && op <= AIR_X64_V128_MOVNTDQ;
  }
}

static int x64_validate_fn(const AirFunction *f, AirCompileError *error) {
  if(f->x64_gnu_setjmp&&(AIR_X64_WIN64||!f->has_setjmp||f->x64_realign_rsp))
    return air_compile_fail(error,"GNU setjmp requires the standard x86-64 SysV stack layout",0);
  if (f->skip_verify) for (unsigned i=0; i<f->nv; ++i) {
    const AirValue *v=&f->v[i];
    if (!air_native_mem_mode_valid(f,i))
      return air_compile_fail(error,"invalid AIR memory mode",(unsigned)v->line);
  }
  if(f->x64_no_sse || f->x64_no_x87) {
    if(!no_fp_abi(f,f->sysv_ret_abi,f->ret_f64))
      return air_compile_fail(error,"return value requires a disabled floating-point register",0);
    for(unsigned p=0;f->x64_no_sse && p<f->argc;p++)
      if(f->param_f64[p])return air_compile_fail(error,"parameter requires a disabled SSE register",0);
    for(unsigned i=0;i<f->nv;i++){
      const AirValue *v=&f->v[i];
      if(f->x64_no_sse && (air_is_float_type(v->type) || v->type==AIR_SVEC ||
          x64_op_requires_sse(v->op)))
        return air_compile_fail(error,"SSE instruction required but disabled",v->line);
      if(v->op==AIR_CALL){
        const AirCall *c=&f->calls[v->aux];
        if(!no_fp_abi(f,c->sysv_ret_abi,c->ret_f64))
          return air_compile_fail(error,"call result requires a disabled floating-point register",v->line);
        for(unsigned j=0;f->x64_no_sse && j<c->nargs;j++)
          if(f->call_args[c->arg_start+j].is_f64)
            return air_compile_fail(error,"call argument requires a disabled SSE register",v->line);
      }
    }
  }
  for (int i=0;i<f->npins;i++)
    if ((unsigned)f->pin_regs[i] >= 16 || air_x64_abi_reserved_gpr(&x64_abi,(unsigned)f->pin_regs[i]))
      return air_compile_fail(error,"invalid x86-64 register pin",0);
  if (AIR_X64_WIN64) {
    for (unsigned i=0;i<f->nv;i++)
      if (f->v[i].op == AIR_CALL && f->calls[f->v[i].aux].is_short)
        return air_compile_fail(error,"short-table calls are not implemented on Win64",(unsigned)f->v[i].line);
  }
  return 1;
}

static int x64_generate_allocated(AirFunction *f, AirAllocation *a, X64Layout *layout,
                                  AirMachineCode *out, AirRelocs *relocs,
                                  AirCompileError *error, X64Holes *holes) {
  AirOffsets off = {0};
  X64Stream code = {0};
  int ok = x64_generate_mode(f, a, layout, &off, &code, 0) &&
           air_begin_relocs(relocs, f, off.nblob_refs);
  if (ok && f->x64_opt_stats) {
    f->x64_opt_stats->remat_values = layout->remat_values;
    f->x64_opt_stats->spill_slots = a->slots;
  }
  if (ok && relocs) {
    for (unsigned i=0;i<off.nblob_refs;i++) {
      const X64BlobRef *r = &off.blob_refs[i];
      AirRelocKind k = r->is_short==X64_REF_TLSGD ? AIR_RELOC_X64_TLSGD :
                      r->is_short==4 ? AIR_RELOC_X64_ABS32S :
                      r->is_short==3 ? AIR_RELOC_X64_ABS32 :
                      r->is_short==2 ? AIR_RELOC_X64_SHORT_CALL :
                      r->is_short==1 ? AIR_RELOC_X64_SHORT_ADDR : AIR_RELOC_X64_DATA;
      relocs->items[relocs->count++] = (AirReloc){k,r->site,(unsigned)r->data_idx,r->extra,0};
    }
  }
  if (ok && f->x64_opt_stats) {
    extern void air_x64_notify_layout(const AirFunction *,const AirAllocation *,int32_t,
                                      const unsigned *,const unsigned *,const uint8_t *,size_t);
    air_x64_notify_layout(f,a,layout->var_base_disp,off.block,off.end,code.bytes,code.len);
  }
  if (ok) x64_compute_clobbers(f, a, layout);
  if (holes) free(holes->tree);
  free(layout->arg_is_reg);
  free(layout->arg_loc);
  x64_layout_free_plans(layout);
  free(off.value);
  free(off.end);
  free(off.block);
  free(off.blob_refs);
  free(off.laddr_refs);
  if (!ok) {
    free(code.bytes);
    return air_compile_fail(error,code.unsupported ? "AIR opcode is not implemented on x86-64"
                                                   : "x86-64 code generation or relocation failed",
                            code.rejected_line);
  }
  f->x64_frame_base_disp=layout->frame_base_disp;
  *out = (AirMachineCode){code.bytes, code.len};
  return 1;
}

static int x64_codegen_assigned_ps(AirFunction *f, AirAllocation *a, AirMachineCode *out,
                                   AirRelocs *relocs, AirCompileError *error,
                                   const int *assigned, unsigned nassigned, X64Holes *holes,
                                   AirPassState *ps) {
  if (!x64_validate_fn(f, error)) return 0;
  X64Layout layout = {0};
  layout.ps = (ps && ps->f == f) ? ps : NULL;
  if (!x64_allocate_mode(f, a, &layout, NULL, 0, assigned, nassigned, holes)) {
    if (holes) free(holes->tree);
    free(layout.arg_is_reg);
    free(layout.arg_loc);
    x64_layout_free_plans(&layout);
    return air_compile_fail(error, "x86-64 code generation or relocation failed", 0);
  }
  return x64_generate_allocated(f, a, &layout, out, relocs, error, holes);
}

static int x64_codegen_assigned(AirFunction *f, AirAllocation *a, AirMachineCode *out,
                                AirRelocs *relocs, AirCompileError *error,
                                const int *assigned, unsigned nassigned, X64Holes *holes) {
  return x64_codegen_assigned_ps(f, a, out, relocs, error, assigned, nassigned, holes, NULL);
}

int AIR_X64_CODEGEN(AirFunction *f, AirAllocation *a, AirMachineCode *out,
                    AirRelocs *relocs, AirCompileError *error) {
  return x64_codegen_assigned(f, a, out, relocs, error, NULL, 0, NULL);
}

/* Nothing borrowed from the scheduled function may remain mutated by a
 * rejected plan. SSA literal edits are journaled and restored by air_cross_free.
 * In particular sibling marking changes call records,
 * and a failed local allocation must not leave the retry stale stats. */
static int x64_cross_edge_enabled(const AirFunction *f, const AirCrossRequest *r, int simd) {
  return !AIR_X64_WIN64 && f->is_aot && !simd && r->source && r->count && r->allocate &&
      air_function_feature_enabled(f, AIR_OPT_FEATURE_CROSS_EDGE_TRANSFERS) &&
      !f->nasms && !f->npins && !f->has_setjmp && !f->x64_gnu_setjmp &&
      !f->x64_cfi && !f->x64_debug && !f->block_counts && !f->branch_prob &&
      !f->bc_fail_fn && !(f->x64_opt_flags & (AIR_X64_OPT_ICACHE_LAYOUT |
       AIR_X64_OPT_ICACHE_ELF_ENTRY | AIR_X64_OPT_LABEL_SCHED | AIR_X64_OPT_LABEL_COMBINE));
}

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
    for (unsigned b = 0; b < f->nb; ++b) indirect |= f->block[b].exit == AIR_JMPI;
    unsigned *targets = NULL, nt = 0;
    if (!air_ssa_indirect_targets(f, &targets, &nt)) return 0;
    int ok = 0;
    if (indirect == !!nt) {
      ok = 1;
      if (!nt) {
        for (unsigned i = 0; i < f->nv; i++)
          if (f->v[i].op == AIR_RAW_ASM || f->v[i].op == AIR_LADDR) { ok = 0; break; }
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

static int x64_cross_try_mode(AirFunction *f, AirCrossRequest *request, AirMachineCode *out,
                              AirRelocs *relocs, int simd, int edges, int residency,
                              AirPassState *ps, int *attempted) {
  AirCrossRequest trial = *request;
  AirCross x = {.fp_mutable=residency&&!simd&&f->is_aot?f->v:NULL};
  AirCrossLower l = {.project_hints=residency,.reuse_snapshots = air_cross_snapshot_enabled(f)};
  X64EdgePlans edge_plans = {0};
  AirAllocation a = {0};
  AirX64OptStats stats = {0};
  AirMachineCode code = {0};
  AirRelocs refs = {0};
  int ok = 0;
  int borrowed_graph = 0, borrowed_freq = 0;
  X64Ra plan={0};
  if (ps && ps->f == f) {
    AirFlow *pg = NULL;
    if (x64_cross_prepare_ps(ps, f, simd, residency, &pg)) {
      x.graph = *pg;
      borrowed_graph = 1;
      if (residency && (ps->valid & AIR_CACHE_FREQ) && ps->freq.consistent) {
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
  if (residency && !simd && trial.use_loop_invariants && !f->has_setjmp && !f->npins) {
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
  if (!(residency?x64ra_prepare(&plan,&x,&l):x64_cross_plan_ps(&x, &l, (ps && ps->f == f) ? ps : NULL)))
    goto done;
  if (residency && plan.freq.edge_share) l.edge_share = plan.freq.edge_share;
  if (!residency && edges && !l.loan_id) {
    l.direct_edge = x64_cross_edge_take;
    l.direct_edge_ctx = &edge_plans;
  }
  if (!air_cross_lower(&x, &l) || !x64_cross_edges_verify(&l, &edge_plans) ||
      !air_reserve_values(&l.out, &a))
    goto done;
  unsigned widths[3] = {0}, spills = 0, phis = 0;
  if (simd && !residency) {
    for (unsigned i = 1; i <= x.max_id; ++i) {
      const AirCrossValue *d = x.value + i;
      if (!d->bytes || !d->home) continue;
      if (l.regs[d->home - 1] < 0) ++spills;
      else ++widths[d->bytes == 16 ? 0 : d->bytes == 32 ? 1 : 2];
      phis += !!d->phi;
    }
    if (!widths[0] && !widths[1] && !widths[2] && !spills) goto done;
  } else if (simd) {
    int has_vec_home = 0;
    for (unsigned i = 1; i <= x.max_id; ++i) {
      const AirCrossValue *d = x.value + i;
      if (d->bytes && d->home) { has_vec_home = 1; break; }
    }
    if (!has_vec_home) goto done;
  }
  /* Preserve the stats pointer used to match the layout observer. */
  if (f->x64_opt_stats) stats = *f->x64_opt_stats;
  for (unsigned b = 0; b < l.out.nb; b++)
    air_liveness_block(&l.out, &a, l.out.block + b);
  if (l.out.ncalls) (void)air_mark_sibling_tail_calls_mode(&l.out, !residency);
  plan.bind.ctx=&plan;plan.bind.assign=x64ra_assign;plan.bind.trace=plan.trace;
  X64Holes holes = {.residency=residency?&plan.bind:NULL,.out = l.live_out, .simd = simd, .loan_read = l.loan_read,
                    .edge_plans = edge_plans.count ? &edge_plans : NULL,
                    .regional_splits = l.nsplits};
  if (!x64_codegen_assigned(&l.out, &a, &code, relocs ? &refs : NULL, NULL,
                            l.regs, l.nlocations, &holes)) {
    if (f->x64_opt_stats) *f->x64_opt_stats = stats;
    goto done;
  }
  if (simd && residency) {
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
  if(residency)for(unsigned j=0;j<l.nlocations;j++) {if(a.var_reg[j]>=0)++trial.residents;else ++trial.stack;}
  if(residency && f->x64_opt_stats && trial.licm_hoists)
    f->x64_opt_stats->licm_hoists += trial.licm_hoists;
  trial.hole_local = holes.local;
  trial.hole_segments = holes.segmented;
  trial.hole_frames = holes.frames;
  trial.hole_vars = holes.vars;
  trial.applied = trial.allocated = 1;
  if(residency&&plan.paired_edges&&air_function_feature_enabled(f,AIR_OPT_FEATURE_CROSS_EDGE_TRANSFERS)&&
     getenv("AIR_CROSS_SSA_TRACE"))
    fprintf(stderr,"cross-edge-transfer x64 edges=%u moves=%u removed=%u machine=%u pipeline=residency\n",
            plan.paired_edges,plan.paired_moves,2u*plan.paired_moves,plan.bind.used);
  if (edge_plans.count && getenv("AIR_CROSS_SSA_TRACE")) {
    unsigned moves=0,steps=0,cycles=0,noops=0,splits=0;
    for (unsigned k=0;k<edge_plans.count;++k) {
      const X64EdgeTransfer *e=edge_plans.edge+k;
      moves+=e->moves; steps+=e->nsteps; cycles+=e->ncycles;
      splits+=e->block!=l.block_map[e->pred];
      for(unsigned m=e->dst_mask;m;m&=m-1) {
        unsigned d=__builtin_ctz(m);noops+=e->input[d]==d+1;
      }
    }
    fprintf(stderr,"cross-edge-transfer x64 edges=%u moves=%u removed=%u machine=%u cycles=%u noops=%u splits=%u\n",
            edge_plans.count,moves,2*moves,steps,cycles,noops,splits);
  }
  if (l.nsplits && getenv("AIR_CROSS_SSA_TRACE"))
    fprintf(stderr, "cross-regional-split blocks=%u splits=%u evictions=%u reloads=%u stores=%u traffic=%.1f->%.1f\n",
            f->nb, l.nsplits, l.region_evictions, l.region_reloads, l.region_stores,
            l.weighted_spill_before, l.weighted_spill_after);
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
done:
  if (attempted) *attempted = l.direct_edge && (edge_plans.count != 0 || l.overflow);
  if (borrowed_freq) plan.freq = (X64RegionFreq){0};
  x64ra_free(&plan);
  x64_cross_edges_dispose(&edge_plans);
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
                         AirRelocs *relocs, int simd, int native_aot, AirPassState *ps) {
  int attempted = 0;
  if (simd && x64ra_requested_simd(f, request))
    return x64_cross_try_mode(f, request, out, relocs, 1, 0, 1, ps, NULL);
  int edges = native_aot && x64_cross_edge_enabled(f, request, simd);
  if (x64_cross_try_mode(f, request, out, relocs, simd, edges, 0, ps, &attempted)) return 1;
  /* A failed native-private plan must not suppress a working ordinary
   * colored trial. Reconstruct from the pristine scheduled source. */
  if (attempted) {
    if (getenv("AIR_CROSS_SSA_TRACE")) fprintf(stderr,"cross-edge-rollback x64\n");
    return x64_cross_try_mode(f, request, out, relocs, simd, 0, 0, ps, NULL);
  }
  return 0;
}

#define X64_INTERNAL_VALID(fn) ((fn)->skip_verify || air_valid(fn))

static void x64_trace_sched(AirFunction *f,AirSchedStats tbaa_stats,AirPassState *ps){
    unsigned vranges=0;
    AirAaFacts tfa_local={0};
    const AirAaFacts *tfa = NULL;
    if (f->x64_opt_flags & AIR_X64_OPT_VECTOR_AA) {
      if (ps && ps->f == f) tfa = air_ps_aa(ps);
      else if (air_aa_facts_build(f, &tfa_local)) tfa = &tfa_local;
    }
    for(unsigned vi=0;vi<f->nv;vi++){
      AirAaAccess wrds[3],wwr;unsigned wnrd=0;int whw=0;
      if(air_aa_v128_frame_access_ex(tfa,f,vi,NULL)||
         (tfa&&air_aa_wide_op_accesses(tfa,f,vi,wrds,&wnrd,&wwr,&whw)))
        vranges++;
    }
    air_aa_facts_dispose(&tfa_local);
    fprintf(stderr,"TBAA_AA forwarded=%u edges=%u regions=%u type_edges=%u vector_ranges=%u\n",
            tbaa_stats.aa_loads_forwarded,tbaa_stats.aa_edges_skipped,
            tbaa_stats.apter64_regions+tbaa_stats.csr_regions,
            tbaa_stats.tbaa_edges_skipped,vranges);
  }
/* Scheduler mutation journal. Its optimizer can compact AIR, renumber shared
 * argument tables, and forward memory into AirVar reads. Closed raw labels
 * acquire machine offsets during emission. Restore the complete write set
 * on *any* decline before running the baseline scheduler, including OOM. */
typedef struct {void *ptr;size_t len;} X64RaSlice;
static int x64_trial_schedule(AirFunction *f,AirAllocation *a,const AirSchedTarget *base,
                              AirSchedMode mode,AirCrossRequest *req,AirMachineCode *out,
                              AirRelocs *relocs,int trace,AirPassState *ps) {
  AirSchedStats stats={0};
  uint8_t *save=NULL; AirSchedResidency *pressure=NULL;int ok=0;
  if(f->nv>65536u||f->nb>4096u||f->nvars>4096u||!f->nv||f->nb<2u)goto done;
  for(unsigned j=0;j<f->nvars;j++)if(f->vars[j].type==AIR_SVEC&&!air_var_vec_bytes(&f->vars[j]))goto done;
  for(unsigned j=0;j<f->nv;j++)if(f->v[j].type==AIR_SVEC&&!air_val_vec_bytes(&f->v[j]))goto done;
  AirFlow *g = NULL;
  if(!x64_cross_prepare_ps(ps, f, 0, 1, &g))goto done;
  const X64RegionFreq *rf = air_ps_freq_mode(ps, 1);
  if(!rf || !rf->consistent)goto done;
  if(!a->last||a->cap<f->nv||a->bcap<f->nb)goto done;
  AirFunction prior=*f; AirX64OptStats prior_stats={0};
  if(f->x64_opt_stats)prior_stats=*f->x64_opt_stats;
#define X64_SLICE(p,n) {(void*)(p),(p)?sizeof *(p)*(size_t)(n):0}
  X64RaSlice slices[]={X64_SLICE(f->v,f->nv),X64_SLICE(f->block,f->nb),
    X64_SLICE(f->calls,f->ncalls),X64_SLICE(f->call_args,f->ncall_args),
    X64_SLICE(f->vars,f->nvars),X64_SLICE(f->asms,f->nasms),
    X64_SLICE(a->last,f->nv),X64_SLICE(a->uses,f->nv),X64_SLICE(a->block_flags,f->nb)};
#undef X64_SLICE
  unsigned n=sizeof slices/sizeof slices[0];size_t bytes=0;
  for(unsigned i=0;i<n;i++){if(slices[i].len>SIZE_MAX-bytes)goto done;bytes+=slices[i].len;}
  save=malloc(bytes);if(!save)goto done;
  for(size_t i=0,k=0;i<n;i++)if(slices[i].len){memcpy(save+k,slices[i].ptr,slices[i].len);k+=slices[i].len;}
  pressure=x64ra_sched_pressure(f,a,g,rf);AirSchedTarget target=*base;target.gpr_limit=11;target.fpr_limit=14;target.pass_state=ps;
  const uint8_t *mask=air_flow_schedule_mask(f,g);
  int sched=air_schedule_with_residency(f,a,&target,mode,trace?&stats:NULL,mask,pressure);
  memset(g->queued,0,g->n);
  if(sched&&air_cross_refresh_flow_mode(f,g,ps->flow_vcap,1)){
    ps->flow_values_dirty = 0;
    if(x64_cross_try_mode(f,req,out,relocs,0,0,1,ps,NULL)) {
      if(trace)x64_trace_sched(f,stats,ps);
      ok=1;
    }
  }
  if(!ok) {
    *f=prior;if(f->x64_opt_stats)*f->x64_opt_stats=prior_stats;
    for(size_t i=0,k=0;i<n;i++)if(slices[i].len){memcpy(slices[i].ptr,save+k,slices[i].len);k+=slices[i].len;}
    air_pass_invalidate(ps, AIR_MUT_VALUES | AIR_MUT_MEM);
    if(getenv("AIR_RA_TRACE"))fprintf(stderr,"ssa-schedule rollback fn=%s bytes=%zu\n",req->trace_name?req->trace_name:"?",bytes);
  }
done:free(save);free(pressure);return ok;
}
static int x64_entry_core(AirFunction *f, AirMachineCode *out, AirRelocs *relocs,
                          AirCompileError *error, AirCrossRequest *cross, int simd,
                          const AirSsaOptStats *canon_stats) {
  if (!x64_validate_fn(f, error)) return 0;
#if AIR_EXPERIMENTAL_DEMAND_BITS
  /* Resolve once; no getenv on every function. Off liveness dispatches to
     the constant-specialized baseline transfer, not the summary worker. */
  static int db_init;
  if(!__atomic_load_n(&db_init,__ATOMIC_ACQUIRE)){
    const char *q=getenv("AIR_EXPERIMENT_DEMANDED_BITS");
    int mode=q&&q[0]=='t'?1:q&&q[0]=='1'?2:q&&q[0]=='a'?3:0;
    __atomic_store_n(&air_db_policy,mode,__ATOMIC_RELAXED);
    __atomic_store_n(&db_init,1,__ATOMIC_RELEASE);
  }
  int db_mode=__atomic_load_n(&air_db_policy,__ATOMIC_RELAXED);
#endif
  if (simd && (!air_flow_safe(f) || !air_cross_vectors(f))) return 0;
  if (!canon_stats) (void)air_rewrite_loop_idioms(f);
  AirAllocation a = {0};
  AirPassState ps;
  air_pass_state_init(&ps, f);
  AirTarget sched_target = AIR_X64_WIN64 ? AIR_TARGET_X64_WIN64 : AIR_TARGET_X64_SYSV;
  AirSchedMode sched_mode = air_native_sched_mode(f, sched_target);
  int ok = air_optimize(f, &a);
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
  if (ok && (!cross || (!simd && (f->nb <= AIR_CFG_MAX_BLOCKS || air_flow_sparse_dispatch(f)))) &&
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
  int replace_licm=cross&&cross->allocate&&cross->use_loop_invariants&&!simd&&x64ra_requested(f,cross);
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
    unsigned hoisted=0;
    while (ok && hoisted<4 && air_licm_policy_ps(f,&a,2,0,1,&ps)) {
      hoisted++;
      /* Inserting the cloned values renumbers everything after the cut.
       * The next invariant proof must not consult last[] at old indices:
       * it could treat a loop-carried VSET as dead. Rebuild before rescanning. */
      unsigned nb_pre = f->nb;
      ok = X64_INTERNAL_VALID(f) && air_optimize(f, &a);
      air_pass_invalidate(&ps, f->nb != nb_pre ? AIR_MUT_CFG : (AIR_MUT_VALUES | AIR_MUT_SLOTS));
    }
    if(f->x64_opt_stats)f->x64_opt_stats->licm_hoists+=hoisted;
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
  if (ok && f->is_aot && !simd && !f->x64_debug && !f->x64_cfi &&
      !f->block_counts && !f->branch_prob && !f->cir_hazard_certs) {
    int has_back = 0;
    for (unsigned k = 0; k < f->nb; ++k)
      if (air_block_has_backedge(&f->block[k], k)) { has_back = 1; break; }
    if (has_back && air_loop_opt_copy_begin(f, &loop_copy)) {
      int lc_changed = 0;
      if (air_loop_unswitch(&loop_copy, NULL)) {
        lc_changed = 1;
        ok = X64_INTERNAL_VALID(&loop_copy) && air_optimize(&loop_copy, &a);
        if (ok) (void)air_remove_unreachable_blocks(&loop_copy, &a);
      }
      if (ok && air_iv_sr(&loop_copy, NULL)) {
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
  /* Honor frontend CIR hazard certificates like the RISC scheduler does. */
  AirSchedTarget tgt = air_sched_target_default(sched_target);
  /* Pressure-aware scheduling budget: compute the actual local GPR and XMM
   * pool left after cross-block AirVars claim callee-saved GPRs and XMM homes,
   * so high-pressure blocks trigger live-range shortening before allocation. */
  int want_residency=cross&&cross->allocate&&!simd&&x64ra_requested(f,cross);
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
  AirFunction guarded={0};
  if(ok && !simd && !AIR_X64_WIN64 && f->is_aot && f->enable_unroll &&
      (f->x64_opt_flags&AIR_X64_OPT_GLOBAL_REGALLOC)) {
    AirUnrollCaps caps=air_unroll_caps_default();
    AirUnrollStats stats;
    if(air_unroll_guarded_rotated(f,&guarded,&caps,&stats)){
      AirAllocation ga={0};
      if(air_optimize(&guarded,&ga) && X64_INTERNAL_VALID(&guarded)) {
        air_release_allocation(&a);a=ga;f=&guarded;
        air_pass_state_rebind(&ps, f);
      } else air_release_allocation(&ga);
    }
  }
#endif
#if AIR_EXPERIMENTAL_DEMAND_BITS
  /* Read-only census and mutation use the same proof; disabled by default.
     Late enough to exclude already optimized-away local masks. */
  if(ok&&f->is_aot&&!simd&&!f->x64_debug&&!f->x64_cfi&&db_mode){
    AirDemandBitsStats ds=air_demand_bits(f,&a,db_mode==1?1:2);
    if(ds.seeds&&db_mode!=2)fprintf(stderr,"AIR_DB seeds=%u blocks=%u ext=%u mask=%u removed=%u oversize=%u fn=%s\n",
                        ds.seeds,ds.blocks,ds.ext,ds.mask,ds.removed,ds.oversize,
                        cross&&cross->trace_name?cross->trace_name:"?");
    if(ds.removed)ok=X64_INTERNAL_VALID(f);
  }
#endif
  /* Trace only: avoid forcing extra score replays in normal builds. */
  AirSchedStats tbaa_stats={0};
  static int tbaa_trace_init = -1;
  int tbaa_trace = __atomic_load_n(&tbaa_trace_init, __ATOMIC_ACQUIRE);
  if (tbaa_trace < 0) {
    tbaa_trace = getenv("AIR_TBAA_TRACE") != NULL ? 1 : 0;
    __atomic_store_n(&tbaa_trace_init, tbaa_trace, __ATOMIC_RELEASE);
  }
  if(ok&&want_residency&&x64_trial_schedule(f,&a,&tgt,sched_mode,cross,out,relocs,tbaa_trace,&ps)) {
    air_ps_trace_summary(&ps, "x64");
    air_pass_state_dispose(&ps);
    air_release_allocation(&a);
    if(f!=orig_f){orig_f->x64_frame_base_disp=f->x64_frame_base_disp;
      orig_f->x64_clob_valid=f->x64_clob_valid;orig_f->x64_clob_gpr=f->x64_clob_gpr;orig_f->x64_clob_xmm=f->x64_clob_xmm;}
#if !AIR_X64_WIN64
    free(guarded.v);free(guarded.block);
#endif
    if(loop_copied)air_loop_opt_copy_end(&loop_copy);
    return 1;
  }
  ok=ok&&air_schedule_with_residency(f,&a,&tgt,sched_mode,tbaa_trace?&tbaa_stats:NULL,NULL,NULL);
  if(tbaa_trace)x64_trace_sched(f,tbaa_stats,&ps);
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
    if (cross->allocate && x64_cross_try(f, cross, out, relocs, simd, 1, &ps)) {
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
    AirCross x = {0};
    if (air_cross_build(&x, f, cross) && air_cross_lower(&x, &lowered) &&
        air_reserve_values(&lowered.out, &a)) {
      f = &lowered.out;
      for (unsigned b = 0; b < f->nb; b++) air_liveness_block(f, &a, f->block+b);
      cross->applied = 1;
    }
    air_cross_free(&x);
  }
  if (ok && f->ncalls) (void)air_mark_sibling_tail_calls(f);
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
  free(guarded.v);free(guarded.block);
#endif
  if (loop_copied) air_loop_opt_copy_end(&loop_copy);
  return ok;
}

static int x64_entry_impl(AirFunction *f, AirMachineCode *out, AirRelocs *relocs,
                          AirCompileError *error, AirCrossRequest *cross, int simd) {
  if (!simd && f->is_aot && x64_validate_fn(f, error)) {
    (void)air_rewrite_loop_idioms(f);
    AirSsaOptConfig cfg = air_ssa_opt_config_default();
    if (f->x64_opt_flags & AIR_X64_OPT_NO_CFG_CLEANUP) {
      cfg.enable_sccp = 0;
      cfg.enable_licm = 0;
    } else if (cross) {
      cfg.enable_licm = cross->use_loop_invariants ? 1 : 0;
      cfg.enable_licm_loads = cross->use_loop_invariants ? 1 : 0;
    } else if (!(f->x64_opt_flags & (AIR_X64_OPT_VIRTUAL_LICM | AIR_X64_OPT_PRIVATE_SCALE_LICM))) {
      cfg.enable_licm = 0;
    }
    AirFunction canon_fn = {0};
    AirSsaOptStats cst = {0};
    if (air_ssa_run_canonical(f, &cfg, &canon_fn, &cst)) {
      AirCrossRequest canon_req = {0};
      AirCrossSource *canon_srcs = NULL;
      AirCrossRequest *use_cross = cross;
      if (cross) {
        canon_req = *cross;
        if (canon_fn.nvars) {
          canon_srcs = (AirCrossSource *)calloc(canon_fn.nvars, sizeof *canon_srcs);
          if (canon_srcs) {
            for (unsigned v = 0; v < canon_fn.nvars; ++v) {
              AirType vt = canon_fn.vars[v].type;
              if (vt == AIR_I64 || vt == AIR_U64 || vt == AIR_F64 ||
                  vt == AIR_F32 || vt == AIR_BOOL) {
                canon_srcs[v] = (AirCrossSource){
                    .cir = v + 1u, .type = vt, .local = 1,
                    .bits = (vt == AIR_BOOL) ? 1u : 64u,
                    .is_unsigned = (vt == AIR_U64 || vt == AIR_BOOL) ? 1u : 0u};
              }
            }
            canon_req.source = canon_srcs;
            canon_req.count = canon_fn.nvars;
            use_cross = &canon_req;
          } else {
            use_cross = NULL;
          }
        } else {
          canon_req.source = NULL;
          canon_req.count = 0;
          use_cross = &canon_req;
        }
      }
      int ok = x64_entry_core(&canon_fn, out, relocs, error, use_cross, simd, &cst);
      if (ok) {
        f->x64_frame_base_disp = canon_fn.x64_frame_base_disp;
        f->x64_clob_valid = canon_fn.x64_clob_valid;
        f->x64_clob_gpr = canon_fn.x64_clob_gpr;
        f->x64_clob_xmm = canon_fn.x64_clob_xmm;
        if (cross && use_cross == &canon_req) {
          const AirCrossSource *orig_src = cross->source;
          unsigned orig_cnt = cross->count;
          *cross = canon_req;
          cross->source = orig_src;
          cross->count = orig_cnt;
          cross->reused += cst.gvn_reused;
          cross->licm_hoists += cst.licm_hoists;
          cross->licm_loads += cst.licm_loads;
        }
      }
      free(canon_srcs);
      air_ssa_destroy_free(&canon_fn);
      return ok;
    }
  }
  return x64_entry_core(f, out, relocs, error, cross, simd, NULL);
}

int AIR_X64_ENTRY(AirFunction *f, AirMachineCode *out, AirRelocs *relocs, AirCompileError *error) {
  return x64_entry_impl(f, out, relocs, error, NULL, 0);
}
int AIR_X64_CROSS_ENTRY(AirFunction *f, AirMachineCode *out, AirRelocs *relocs,
                        AirCompileError *error, AirCrossRequest *cross, int simd) {
  return x64_entry_impl(f, out, relocs, error, cross, simd);
}
#if !AIR_X64_WIN64

/* Tiered-JIT Cross-SSA codegen on already-optimized/scheduled IR: colors
 * private scalar machine-word/FP slots together with concrete 16/32/64B
 * AIR_SVEC homes without re-running optimization or scheduling, falling back
 * transparently to air_codegen_x64_sysv on any unsupported form. */
int air_codegen_x64_sysv_cross(AirFunction *f, AirAllocation *a, AirMachineCode *out,
                               AirRelocs *relocs, AirCompileError *error) {
  static int tier_res_init = -1;
  int tier_res = __atomic_load_n(&tier_res_init, __ATOMIC_ACQUIRE);
  if (tier_res < 0) {
    const char *tr = getenv("AIR_X64_TIER_RESIDENCY");
    tier_res = tr ? atoi(tr) : 2;
    __atomic_store_n(&tier_res_init, tier_res, __ATOMIC_RELEASE);
  }
  if (f && f->nvars && f->nb >= 2 && f->nb <= 512 && f->nvars <= 256 &&
      !f->nasms &&
      air_flow_safe_ex(f, tier_res > 0, tier_res > 0)) {
    for (unsigned i = 0; i < f->nv; ++i)
      if (f->v[i].op == AIR_NOP)
        f->v[i] = (AirValue){.op = AIR_NOP, .type = AIR_U64};
    int has_svec = 0;
    for (unsigned i = 0; i < f->nvars; ++i)
      if (f->vars[i].type == AIR_SVEC) { has_svec = 1; break; }
    int simd = has_svec && !f->x64_no_sse ? air_cross_vectors(f) : 0;
    if (!has_svec || simd) {
      AirCrossSource src_stack[64];
      AirCrossSource *srcs = (f->nvars <= 64u)
          ? src_stack
          : (AirCrossSource *)calloc(f->nvars, sizeof *srcs);
      if (srcs) {
        if (f->nvars <= 64u) memset(srcs, 0, f->nvars * sizeof *srcs);
        for (unsigned v = 0; v < f->nvars; ++v) {
          AirType vt = f->vars[v].type;
          if (vt == AIR_I64 || vt == AIR_U64 || vt == AIR_F64 || vt == AIR_BOOL) {
            srcs[v] = (AirCrossSource){
                .cir = v + 1u, .type = vt, .local = 1,
                .bits = (vt == AIR_BOOL) ? 1u : 64u,
                .is_unsigned = (vt == AIR_U64 || vt == AIR_BOOL) ? 1u : 0u};
          }
        }
        int use_res = tier_res > 0;
        AirCrossRequest req = {.source = srcs, .count = f->nvars, .allocate = 1,
                               .native_scalar_residency = use_res,
                               .use_loop_invariants = tier_res >= 2 && !simd};
        int ok = 0;
        AirPassState ps;
        air_pass_state_init(&ps, f);
        if (use_res) {
          AirFlow *pg = NULL;
          if (x64_cross_prepare_ps(&ps, f, simd, 1, &pg)) {
            const X64RegionFreq *prf = air_ps_freq_mode(&ps, 1);
            if (prf && prf->consistent)
              ok = x64_cross_try_mode(f, &req, out, relocs, simd, 0, 1, &ps, NULL);
          }
        } else {
          ok = x64_cross_try(f, &req, out, relocs, simd, 0, &ps);
        }
        air_ps_trace_summary(&ps, "x64-jit-cross");
        air_pass_state_dispose(&ps);
        if (srcs != src_stack) free(srcs);
        if (ok) return 1;
      }
    }
  }
  return air_codegen_x64_sysv(f, a, out, relocs, error);
}
#endif
