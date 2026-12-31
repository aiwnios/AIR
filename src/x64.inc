#include "private.h"
#include "air/block_cross_ssa.h"
#if AIR_EXPERIMENTAL_DEMAND_BITS
#include "air/block_demand_bits.h"
#endif
#include "air/block_sched.h"
#include "air/block_aa.h"
#include "air/pass_state.h"
#include "air/x64_layout.h"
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
      AirRelocKind k = r->is_short==X64_REF_REX_GOTPCRELX ? AIR_RELOC_X64_REX_GOTPCRELX :
                      r->is_short==X64_REF_GOTTPOFF ? AIR_RELOC_X64_GOTTPOFF :
                      r->is_short==X64_REF_TPOFF32 ? AIR_RELOC_X64_TPOFF32 :
                      r->is_short==X64_REF_TLSGD ? AIR_RELOC_X64_TLSGD :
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
done:
  air_aa_facts_dispose(&facts);
}

/* Unified x64ra cross-block SSA allocator trial (scalar + 16/32/64B SIMD,
 * SysV + Win64, AOT + tiered JIT). */
static int x64_cross_try_mode(AirFunction *f, AirCrossRequest *request, AirMachineCode *out,
                              AirRelocs *relocs, int simd, AirPassState *ps) {
  AirCrossRequest trial = *request;
  AirCross x = {.fp_mutable = !simd && f->is_aot ? f->v : NULL};
  AirCrossLower l = {.project_hints = 1, .reuse_snapshots = air_cross_snapshot_enabled(f)};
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
      if (d->bytes && d->home) { has_vec_home = 1; break; }
    }
    if (!has_vec_home) goto done;
  }
  /* Preserve the stats pointer used to match the layout observer. */
  if (f->x64_opt_stats) stats = *f->x64_opt_stats;
  for (unsigned b = 0; b < l.out.nb; b++)
    air_liveness_block(&l.out, &a, l.out.block + b);
  if (l.out.ncalls) (void)air_mark_sibling_tail_calls_mode(&l.out, 0);
  plan.bind.ctx = &plan;
  plan.bind.assign = x64ra_assign;
  plan.bind.trace = plan.trace;
  X64Holes holes = {.residency = &plan.bind, .simd = (unsigned)simd};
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
done:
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
                         AirRelocs *relocs, int simd, AirPassState *ps) {
  if (simd ? !x64ra_requested_simd(f, request) : !x64ra_can_run_ex(f, 1)) return 0;
  return x64_cross_try_mode(f, request, out, relocs, simd, ps);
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
  if(!x64ra_fits_shape(f->nv,f->nb,f->nvars,0)||f->nb<2u)goto done;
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
  if (sched) {
    if (air_cross_refresh_flow_mode(f, g, ps->flow_vcap, 1))
      ps->flow_values_dirty = 0;
    else
      air_pass_invalidate(ps, AIR_MUT_CFG);
    if (x64_cross_try_mode(f, req, out, relocs, 0, ps)) {
      if (trace) x64_trace_sched(f, stats, ps);
      ok = 1;
    }
  }
  if (!ok) {
    *f=prior;if(f->x64_opt_stats)*f->x64_opt_stats=prior_stats;
    for(size_t i=0,k=0;i<n;i++)if(slices[i].len){memcpy(slices[i].ptr,save+k,slices[i].len);k+=slices[i].len;}
    air_pass_invalidate(ps, AIR_MUT_VALUES | AIR_MUT_MEM);
    if(getenv("AIR_RA_TRACE"))fprintf(stderr,"ssa-schedule rollback fn=%s bytes=%zu\n",req->trace_name?req->trace_name:"?",bytes);
  }
done:free(save);free(pressure);return ok;
}
static int x64_entry_core(AirFunction *f, AirMachineCode *out, AirRelocs *relocs,
                          AirCompileError *error, AirCrossRequest *cross, int simd,
                          const AirSsaOptStats *canon_stats, int skip_legacy_ssa,
                          AirPassState *pre_ps) {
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
  if (!canon_stats && !pre_ps) (void)air_rewrite_loop_idioms(f);
  AirAllocation a = {0};
  AirPassState ps;
  if (pre_ps && pre_ps->f == f) {
    ps = *pre_ps;
    *pre_ps = (AirPassState){0};
  } else {
    air_pass_state_init(&ps, f);
  }
  AirTarget sched_target = AIR_X64_WIN64 ? AIR_TARGET_X64_WIN64 : AIR_TARGET_X64_SYSV;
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
  if (ok && f->is_aot && !simd && !f->x64_cfi &&
      !f->block_counts && !f->branch_prob && !f->cir_hazard_certs &&
      !f->nasms && !f->npins && !f->has_setjmp && !f->x64_gnu_setjmp &&
      !f->is_vararg && !f->x64_place_raw && !f->bc_fail_fn && !f->e2k_blocks &&
      f->nb >= 2u && f->nb <= AIR_UNSWITCH_MAX_BLOCKS && f->nv <= AIR_UNSWITCH_MAX_VALUES) {
    int has_back = 0, has_jmpi = 0;
    for (unsigned k = 0; k < f->nb; ++k) {
      if (f->block[k].exit == AIR_JMPI) { has_jmpi = 1; break; }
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
          if (ok) (void)air_remove_unreachable_blocks(&loop_copy, &a);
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
      (f->x64_opt_flags & (AIR_X64_OPT_GLOBAL_REGALLOC | AIR_X64_OPT_GRAPH_REGALLOC)) != 0 &&
      (!(f->x64_opt_flags & AIR_OPT_FEATURES) ||
       (air_function_feature_enabled(f, AIR_OPT_FEATURE_CROSS_SSA) &&
        air_function_feature_enabled(f, AIR_OPT_FEATURE_CROSS_ALLOC))) &&
      x64ra_can_run_ex(f, 1);
  int want_residency = (cross && cross->allocate && !simd && x64ra_requested(f, cross)) ||
                       synth_residency;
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
  if (ok && want_residency) {
    AirCrossRequest synth = {0};
    AirCrossSource *srcs = NULL;
    AirCrossRequest *use_req = cross;
    int ready = 1;
    if (!use_req) {
      if (f->nvars) {
        srcs = (AirCrossSource *)calloc(f->nvars, sizeof *srcs);
        if (!srcs) ready = 0;
        else {
          for (unsigned vi = 0; vi < f->nvars; vi++) {
            AirType vt = f->vars[vi].type;
            if (vt == AIR_I64 || vt == AIR_U64 || vt == AIR_I32 || vt == AIR_U32 ||
                vt == AIR_F64 || vt == AIR_F32 || vt == AIR_BOOL || vt == AIR_SVEC)
              srcs[vi] = (AirCrossSource){
                  .cir = vi + 1u, .type = vt, .local = 1,
                  .bits = (vt == AIR_BOOL) ? 1u :
                          (vt == AIR_I32 || vt == AIR_U32 || vt == AIR_F32) ? 32u : 64u,
                  .is_unsigned = (vt == AIR_U64 || vt == AIR_U32 || vt == AIR_BOOL) ? 1u : 0u};
          }
        }
      }
      synth = (AirCrossRequest){.source = srcs, .count = f->nvars, .allocate = 1,
                                .native_scalar_residency = 1,
                                .use_loop_invariants = (f->x64_opt_flags & (AIR_X64_OPT_VIRTUAL_LICM | AIR_X64_OPT_PRIVATE_SCALE_LICM)) != 0};
      use_req = &synth;
    }
    int done = ready && x64_trial_schedule(f, &a, &tgt, sched_mode, use_req, out, relocs, tbaa_trace, &ps);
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
    if (cross->allocate && x64_cross_try(f, cross, out, relocs, simd, &ps)) {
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
  int skip_legacy_ssa = 0;
  if (!simd && f->is_aot && x64_validate_fn(f, error)) {
    (void)air_rewrite_loop_idioms(f);
    AirPassState pre_ps;
    air_pass_state_init(&pre_ps, f);
    AirSsaOptConfig cfg = air_ssa_opt_config_default();
#if !AIR_X64_WIN64
    const char *lc_trial=getenv("AIR_SSA_FRAME_LOOP_CELLS_TRIAL");
    /* Only the marked native C O3/aggressive route defaults on.
       A literal 0 vetoes it; the original explicit trial remains available. */
    int lc_enabled=lc_trial?!strcmp(lc_trial,"1"):
        f->heavy_opt&&(f->x64_opt_flags&AIR_OPT_FEATURES);
    cfg.enable_frame_loop_cells=lc_enabled&&cross&&cross->native_scalar_residency&&
        !f->x64_cfi&&!f->x64_place_raw;
#endif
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
    int all_promoted = 0;
    AirFlow *bg = NULL;
    const AirAaFacts *bfa = NULL;
    if (f->nb >= 2u && f->nb <= 4096u && f->nv <= 32768u && air_ssa_can_build(f)) {
      int worth = (f->nvars > 0);
      if (!worth) {
        for (unsigned i = 0; i < f->nv; ++i) {
          AirOp op = f->v[i].op;
          if (op == AIR_LOAD || op == AIR_STORE) { worth = 1; break; }
        }
      }
      if (worth) {
        bg = air_ps_flow_mode(&pre_ps, 0);
        if (bg && (cfg.enable_mem_opt || cfg.enable_licm_loads))
          bfa = air_ps_aa(&pre_ps);
      }
    }
    if (bg && air_ssa_run_canonical_borrowed(f, &cfg, bg, bfa, &canon_fn, &cst, &all_promoted)) {
      air_pass_state_dispose(&pre_ps);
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
              if (vt == AIR_I64 || vt == AIR_U64 || vt == AIR_I32 ||
                  vt == AIR_U32 || vt == AIR_F64 || vt == AIR_F32 ||
                  vt == AIR_BOOL) {
                canon_srcs[v] = (AirCrossSource){
                    .cir = v + 1u, .type = vt, .local = 1,
                    .bits = (vt == AIR_BOOL) ? 1u : (vt == AIR_I32 || vt == AIR_U32) ? 32u : 64u,
                    .is_unsigned = (vt == AIR_U64 || vt == AIR_U32 || vt == AIR_BOOL) ? 1u : 0u};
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
      int ok = x64_entry_core(&canon_fn, out, relocs, error, use_cross, simd, &cst, canon_fn.nvars == 0, NULL);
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
    int ok = x64_entry_core(f, out, relocs, error, cross, simd, NULL, 0, &pre_ps);
    air_pass_state_dispose(&pre_ps);
    return ok;
  }
  return x64_entry_core(f, out, relocs, error, cross, simd, NULL, skip_legacy_ssa, NULL);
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
          if (vt == AIR_I64 || vt == AIR_U64 || vt == AIR_I32 || vt == AIR_U32 ||
              vt == AIR_F64 || vt == AIR_BOOL) {
            srcs[v] = (AirCrossSource){
                .cir = v + 1u, .type = vt, .local = 1,
                .bits = (vt == AIR_BOOL) ? 1u : (vt == AIR_I32 || vt == AIR_U32) ? 32u : 64u,
                .is_unsigned = (vt == AIR_U64 || vt == AIR_U32 || vt == AIR_BOOL) ? 1u : 0u};
          }
        }
        int use_res = tier_res > 0;
        AirCrossRequest req = {.source = srcs, .count = f->nvars, .allocate = 1,
                               .native_scalar_residency = use_res,
                               .use_loop_invariants = tier_res >= 2 && !simd};
        int ok = 0;
        AirPassState ps;
        air_pass_state_init(&ps, f);
        if (tier_res > 0) {
          AirFlow *pg = NULL;
          if (x64_cross_prepare_ps(&ps, f, simd, 1, &pg)) {
            const X64RegionFreq *prf = air_ps_freq_mode(&ps, 1);
            if (prf && prf->consistent)
              ok = x64_cross_try_mode(f, &req, out, relocs, simd, &ps);
          }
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
