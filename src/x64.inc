#include "private.h"
#include "air/block_cross_ssa.h"
#if AIR_EXPERIMENTAL_DEMAND_BITS
#  include "air/block_demand_bits.h"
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
#include "air/ssa_opt.h"
#include "air/ssa_lower_ops.h"
#include "air/block_licm.h"
#include "air/block_loop_unswitch.h"
#include "air/block_iv_sr.h"
#include "air/ssa_iv_sr.h"
#include "air/block_tco.h"
#include "cfg_slot_branches.inc"
#if !AIR_X64_WIN64
#  include "air/block_unroll.h"
#endif

#include "arch/x86_64/driver/allocated_codegen.inc"
#include "arch/x86_64/driver/ssa_guards.inc"

int AIR_X64_CODEGEN(AirFunction *f, AirAllocation *a, AirMachineCode *out,
                    AirRelocs *relocs, AirCompileError *error) {
  return x64_codegen_assigned(f, a, out, relocs, error, NULL, 0, NULL);
}

#include "arch/x86_64/driver/cross_trial.inc"

#define X64_INTERNAL_VALID(fn) ((fn)->skip_verify || air_valid(fn))

#include "arch/x86_64/driver/schedule_trial.inc"
#include "arch/x86_64/driver/opt_pipeline.inc"

typedef struct {
  AirPassState ps;
  AirSsaOptConfig cfg;
  AirFlow *bg;
  const AirAaFacts *bfa;
  int active;
} X64CanonicalPrep;

static int x64_canonical_prepare(AirFunction *f,AirCompileError *error,
                                 AirCrossRequest *cross,int simd,X64CanonicalPrep *p) {
  p->active=0;p->bg=NULL;p->bfa=NULL;
  if(simd||!f->is_aot||!x64_validate_fn(f,error))return 0;
  p->active=1;
  (void)air_rewrite_loop_idioms(f);
  air_pass_state_init(&p->ps,f);
  p->cfg=air_ssa_opt_config_default();
  const char *spl_trial=getenv("AIR_SSA_SPL_MEM_PRE_TRIAL");
  p->cfg.enable_spl_mem_pre=spl_trial&&!strcmp(spl_trial,"1")&&
      !(f->x64_opt_flags&AIR_X64_OPT_NO_CFG_CLEANUP);
#if !AIR_X64_WIN64
  const char *lc_trial=getenv("AIR_SSA_FRAME_LOOP_CELLS_TRIAL");
  int lc_enabled=lc_trial?!strcmp(lc_trial,"1"):f->heavy_opt&&(f->x64_opt_flags&AIR_OPT_FEATURES);
  p->cfg.enable_frame_loop_cells=lc_enabled&&cross&&cross->native_scalar_residency&&
      !f->x64_cfi&&!f->x64_place_raw;
#endif
  if(f->x64_opt_flags&AIR_X64_OPT_NO_CFG_CLEANUP){
    p->cfg.enable_sccp=0;p->cfg.enable_licm=0;
  }else if(cross){
    p->cfg.enable_licm=cross->use_loop_invariants?1:0;
    p->cfg.enable_licm_loads=cross->use_loop_invariants?1:0;
  }else if(!(f->x64_opt_flags&(AIR_X64_OPT_VIRTUAL_LICM|AIR_X64_OPT_PRIVATE_SCALE_LICM))){
    p->cfg.enable_licm=0;
  }
  if(f->nb>=2u&&f->nb<=4096u&&f->nv<=32768u&&air_ssa_can_build(f)){
    int worth=f->nvars>0;
    if(!worth)for(unsigned i=0;i<f->nv;++i){
      AirOp op=f->v[i].op;
      if(op==AIR_LOAD||op==AIR_STORE){worth=1;break;}
    }
    if(worth){
      p->bg=air_ps_flow_mode(&p->ps,0);
      if(p->bg&&(p->cfg.enable_mem_opt||p->cfg.enable_licm_loads))p->bfa=air_ps_aa(&p->ps);
    }
  }
  return 1;
}

static int x64_entry_after_canonical(AirFunction *f,AirMachineCode *out,AirRelocs *relocs,
                                      AirCompileError *error,AirCrossRequest *cross,int simd,
                                      X64CanonicalPrep *p,int changed,AirFunction *canon_fn,
                                      AirSsaOptStats *cst,AirSsaLowering *lower,AirCsrRequestFlags csr_flags) {
  if(changed){
    AirFlowPending pending={&lower->owned,&lower->cfg};
    air_ps_defer_lowering(&p->ps,canon_fn,&pending);
    AirCrossRequest canon_req={0};
    AirCrossRequest *use_cross=cross;
    AirCrossSourceView view={canon_fn->nvars,lower->nopaque,lower->opaque_orig};
    if(cross){
      canon_req=*cross;
      canon_req.source=lower->nopaque?cross->source:NULL;
      canon_req.count=canon_req.source?cross->count:0;
      use_cross=&canon_req;
    }
    int ok=x64_entry_core(canon_fn,out,relocs,error,use_cross,simd,cst,
                         canon_fn->nvars==0,&p->ps,cross?&view:NULL,csr_flags);
    air_pass_state_dispose(&p->ps);
    if(ok){
      f->x64_frame_base_disp=canon_fn->x64_frame_base_disp;
      f->x64_clob_valid=canon_fn->x64_clob_valid;
      f->x64_clob_gpr=canon_fn->x64_clob_gpr;
      f->x64_clob_xmm=canon_fn->x64_clob_xmm;
      if(cross&&use_cross==&canon_req){
        const AirCrossSource *orig_src=cross->source;
        unsigned orig_cnt=cross->count;
        *cross=canon_req;cross->source=orig_src;cross->count=orig_cnt;
        cross->reused+=cst->gvn_reused;
        cross->licm_hoists+=cst->licm_hoists;cross->licm_loads+=cst->licm_loads;
      }
    }
    air_ssa_lowering_free(lower);air_ssa_destroy_free(canon_fn);
    return ok;
  }
  int ok=x64_entry_core(f,out,relocs,error,cross,simd,NULL,0,p->active?&p->ps:NULL,NULL,csr_flags);
  if(p->active)air_pass_state_dispose(&p->ps);
  return ok;
}

static int x64_entry_impl(AirFunction *f,AirMachineCode *out,AirRelocs *relocs,
                          AirCompileError *error,AirCrossRequest *cross,int simd,AirCsrRequestFlags csr_flags) {
  if (f && f->ssa_mode) {
    /* Unified SSA fast path: optimize directly on AirFunction SSA (zero AirSsa
     * build / destroy), then feed directly into AX (zero CrossSSA rebuild). */
    AirPassState ssa_ps;
    air_pass_state_init(&ssa_ps, f);
    x64_ssa_guards(f, &ssa_ps);
    AirDirectSsaOptStats dst = {0};
    AirCrossRequest direct_req = cross ? *cross : (AirCrossRequest){.allocate = 1, .native_scalar_residency = 1};
    int allow_ax = direct_req.allocate &&
                   air_native_cross_enabled(f, AIR_OPT_FEATURE_CROSS_SSA, "AIR_CROSS_SSA") &&
                   air_native_cross_enabled(f, AIR_OPT_FEATURE_CROSS_ALLOC, "AIR_CROSS_SSA_ALLOC");
    int ax_licm = cross && allow_ax && cross->use_loop_invariants;
    int licm = !(f->x64_opt_flags & AIR_X64_OPT_NO_CFG_CLEANUP) &&
               (ax_licm || (f->x64_opt_flags &
                   (AIR_X64_OPT_VIRTUAL_LICM | AIR_X64_OPT_PRIVATE_SCALE_LICM)));
    (void)air_direct_ssa_optimize_ex(f, &ssa_ps, &dst, licm);
    if (!simd && f->is_aot && !(f->x64_opt_flags & AIR_X64_OPT_NO_CFG_CLEANUP))
      air_ssa_iv_sr(f, &ssa_ps);
    if (!simd && allow_ax && !f->x64_gnu_setjmp && !f->abi_profile && !f->bc_fail_fn &&
        x64_cross_try_mode(f, &direct_req, out, relocs, 0, &ssa_ps, NULL, csr_flags)) {
      if (cross) {
        *cross = direct_req;
        cross->reused += dst.gvn_reused;
        if (ax_licm) cross->licm_hoists += dst.licm_hoists;
      }
      if (f->x64_opt_stats) {
        f->x64_opt_stats->ssa_folds += dst.sccp_consts + dst.gvn_reused +
                                      dst.gvn_identities + dst.mem_forwarded;
        f->x64_opt_stats->ssa_dead += dst.dce_erased + dst.phis_erased;
        f->x64_opt_stats->licm_hoists += dst.licm_hoists;
      }
      air_pass_state_dispose(&ssa_ps);
      return 1;
    }
    air_pass_state_dispose(&ssa_ps);
    /* Fallback for opt-out / exotic ABI / setjmp / raw_asm: expand SSA edges cleanly and emit. */
    if (!air_ssa_expand_edges(f))
      return air_compile_fail(error, "SSA edge expansion failed", 0);
  }
  X64CanonicalPrep p;
  if(!x64_canonical_prepare(f,error,cross,simd,&p))
    return x64_entry_core(f,out,relocs,error,cross,simd,NULL,0,NULL,NULL,csr_flags);
  AirFunction canon_fn={0};AirSsaOptStats cst={0};AirSsaLowering lower={0};
  int all_promoted=0;
  int changed=p.bg&&air_ssa_run_canonical_mapped_flags(f,&p.cfg,p.bg,p.bfa,
                                               &canon_fn,&cst,&all_promoted,&lower,csr_flags);
  return x64_entry_after_canonical(f,out,relocs,error,cross,simd,&p,changed,&canon_fn,&cst,&lower,csr_flags);
}

#if !AIR_X64_WIN64
typedef struct {
  X64CanonicalPrep prep;
  AirSsa ssa;
  AirSsaBuildPending pending;
  AirCsrPlacementRows rows;
  unsigned active_slots,group_key;
  int begun,bound;
} X64ReadyEntry;

int air_compile_x64_sysv_ready_cohort(AirNativeReady *items,unsigned count,AirCsrRequestFlags csr_flags) {
  if(!items||!count||count>AIR_NATIVE_READY_MAX)return 0;
  if(count==1)return x64_entry_impl(items[0].f,items[0].out,items[0].relocs,
                                   items[0].error,items[0].cross,0,csr_flags);
  X64ReadyEntry entry[AIR_NATIVE_READY_MAX]={0};
  void *slabs[AIR_NATIVE_READY_MAX]={0};
  unsigned nslabs=0;
  /* Pointers in each build remain at these stable addresses until ordered
   * consumption. No function is transformed after row generation. */
  for(unsigned i=0;i<count;++i){
    AirNativeReady *it=&items[i];X64ReadyEntry *x=&entry[i];
    if(!x64_canonical_prepare(it->f,it->error,it->cross,0,&x->prep)||!x->prep.bg)continue;
    x->begun=air_ssa_build_prepare_flags(it->f,x->prep.bg,&x->ssa,&x->pending,csr_flags);
    if(!x->begun)continue;
    x->active_slots=air_ssa_pending_active(&x->pending);
    if(x->active_slots){
      unsigned n=it->f->nb,nw=(it->f->nvars+63u)>>6;
      x->group_key=nw*4u+(n<=64u?1u:n<=256u?2u:3u);
    }
  }
  unsigned handled=0;unsigned cohort_count=0,cohort_functions=0;
  for(unsigned i=0;i<count;++i){
    if(!entry[i].group_key||(handled&(1u<<i)))continue;
    unsigned ids[AIR_NATIVE_READY_MAX],ng=0,blocks=0;size_t words=0;
    for(unsigned j=i;j<count;++j)if(entry[j].group_key==entry[i].group_key){
      handled|=1u<<j;ids[ng++]=j;
      words+=air_csr_rows_words(items[j].f,&entry[j].ssa.flow);blocks+=items[j].f->nb;
    }
    if(ng<2u)continue; /* tiny/divergent groups retain the same serial path */
    size_t row_words=3u*words;
#ifdef AIR_CSR_PHASE_TRACE
    int measure=(csr_flags&AIR_CSR_PHASE)!=0;
    uint64_t wall=0,cpu=0;
    if(measure){wall=air_csr_phase_ns(CLOCK_MONOTONIC);cpu=air_csr_phase_ns(CLOCK_THREAD_CPUTIME_ID);}
#endif
    uint64_t *slab=calloc(1,row_words*sizeof *slab+(size_t)blocks*sizeof(uint32_t));
    if(!slab)continue;
    slabs[nslabs++]=slab;
    AirCsrPlacementRows *tasks[AIR_NATIVE_READY_MAX];
    size_t off=0;
    for(unsigned k=0;k<ng;++k){
      unsigned j=ids[k];X64ReadyEntry *x=&entry[j];const AirFunction *f=items[j].f;
      uint32_t *front=x->pending.buf+f->nb,*link=x->pending.buf+6u*f->nb,*access=link+f->nv;
      x->bound=air_csr_rows_bind(&x->rows,f,&x->ssa.flow,front,x->pending.df,x->ssa.budget,
                                 slab+off,&x->pending,0);
      if(!x->bound)break;
      off+=3u*x->rows.words;tasks[k]=&x->rows;
      for(unsigned a=0;a<f->nvars;++a)if(x->ssa.eligible[a]&&access[a])
        air_csr_rows_add_slot(&x->rows,a,access[a],link);
    }
    if(off!=row_words){for(unsigned k=0;k<ng;++k)entry[ids[k]].bound=0;continue;}
    AirCsrRowQueue q={.ids=(uint32_t*)(slab+row_words),.cap=blocks,.fifo=1};
    air_csr_rows_solve_tasks(tasks,ng,&q,1);
#ifdef AIR_CSR_PHASE_TRACE
    if(measure){
      cpu=air_csr_phase_ns(CLOCK_THREAD_CPUTIME_ID)-cpu;
      wall=air_csr_phase_ns(CLOCK_MONOTONIC)-wall;
      fprintf(stderr,"NATIVE_CSR_PHASE width=%u blocks=%u row_words=%zu cpu_ns=%llu wall_ns=%llu\n",
              ng,blocks,words,(unsigned long long)cpu,(unsigned long long)wall);
    }
#endif
    ++cohort_count;cohort_functions+=ng;
    if((csr_flags&AIR_CSR_COHORT_TRACE)){
      unsigned ok=0;for(unsigned k=0;k<ng;++k)ok+=!tasks[k]->failed;
      fprintf(stderr,"NATIVE_CSR_COHORT width=%u solved=%u blocks=%u row_words=%zu\n",ng,ok,blocks,words);
    }
  }
  int all_ok=1;
  for(unsigned i=0;i<count;++i){
    AirNativeReady *it=&items[i];X64ReadyEntry *x=&entry[i];
    AirFunction canon_fn={0};AirSsaOptStats cst={0};AirSsaLowering lower={0};int all_promoted=0;
    int changed=x->begun&&air_ssa_build_finish(&x->pending,x->bound?&x->rows:NULL)&&
      air_ssa_finish_canonical_mapped(it->f,&x->prep.cfg,&x->ssa,x->prep.bfa,
                                      &canon_fn,&cst,&all_promoted,&lower);
    if(!x64_entry_after_canonical(it->f,it->out,it->relocs,it->error,it->cross,0,
                                   &x->prep,changed,&canon_fn,&cst,&lower,csr_flags))all_ok=0;
  }
  for(unsigned i=0;i<nslabs;++i)free(slabs[i]);
  if((csr_flags&AIR_CSR_COHORT_TRACE))
    fprintf(stderr,"NATIVE_CSR_READY width=%u cohorts=%u staged=%u\n",count,cohort_count,cohort_functions);
  return all_ok;
}
#endif

int AIR_X64_ENTRY(AirFunction *f, AirMachineCode *out, AirRelocs *relocs, AirCompileError *error,AirCsrRequestFlags csr_flags) {
  return x64_entry_impl(f, out, relocs, error, NULL, 0,csr_flags);
}
int AIR_X64_CROSS_ENTRY(AirFunction *f, AirMachineCode *out, AirRelocs *relocs,
                        AirCompileError *error, AirCrossRequest *cross, int simd,AirCsrRequestFlags csr_flags) {
  return x64_entry_impl(f, out, relocs, error, cross, simd,csr_flags);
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
    if (f->vars[i].type == AIR_SVEC) {
      has_svec = 1;
      break;
    }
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
              .bits = (vt == AIR_BOOL) ? 1u : (vt == AIR_I32
                  || vt == AIR_U32) ? 32u : 64u,
              .is_unsigned = (vt == AIR_U64 || vt == AIR_U32
                  || vt == AIR_BOOL) ? 1u : 0u
            };
          }
        }
        int use_res = tier_res > 0;
        AirCrossRequest req = {
          .source = srcs, .count = f->nvars, .allocate = 1,
          .native_scalar_residency = use_res,
          .use_loop_invariants = tier_res >= 2 && !simd
        };
        int ok = 0;
        AirPassState ps;
        air_pass_state_init(&ps, f);
        if (tier_res > 0) {
          AirFlow *pg = NULL;
          if (x64_cross_prepare_ps(&ps, f, simd, 1, &pg)) {
            const X64RegionFreq *prf = air_ps_freq_mode(&ps, 1);
            if (prf && prf->consistent)
            ok = x64_cross_try_mode(f, &req, out, relocs, simd, &ps, NULL,air_csr_request_flags());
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
