#define AIR_COPROC_STRONG_SLOT 1
#include "private.h"
#include "air/ready_admission.h"
#include "air/integer_lowering.h"
#include "air/block_svec.h"
#include "air/block_vectorize.h"
#include "air/block_unroll.h"
#include "air/block_ssa_ir.h"
#include "air/block_vectorize_counted.h"
#include "air/block_slp_f32.h"
#include "air/tier.h"
#include "air/coproc.h"
#include "air/ssa_opt.h"
#include "air/ssa_lower_ops.h"
#include "air/ssa_vplan.h"
#include "air/cfg_loop_idiom.h"
#include "air/block_loop_unswitch.h"
#if !defined(__wasm__) && (!defined(AIR_E2K_ONLY) || !AIR_E2K_ONLY) && (!defined(AIR_NO_X64_SYSV) || !AIR_NO_X64_SYSV)
#include "unroll_jam.inc"
#endif

typedef enum {
  AIR_CLONE_SYNC,      /* Synchronous compile: caller observer context remains live. */
  AIR_CLONE_DEFERRED   /* Snapshot: outlives the original compilation frame. */
} AirCloneLifetime;

static int air_function_clone_owned(const AirFunction *src, AirFunction *dst,
                                    AirCloneLifetime lifetime);

/* Slot-based counted-loop matchers expect a positive test on the body
 * edge. Normalize only the trial after VPlan, where all uses are local and
 * the last compare has no consumer other than this terminator. */
static void air_trial_positive_tests(AirFunction *f) {
  if (f->branch_prob) return;
  for (uint32_t k = 0; k < f->nb; k++) {
    AirBlock *b = &f->block[k];
    if (b->exit != AIR_JNZ || b->result + 1u != b->end) continue;
    AirValue *cmp = &f->v[b->result];
    if (cmp->op == AIR_ZERO && cmp->form == AIR_FORM_REG && !cmp->mode &&
        air_int_width(f->v[cmp->a].type)) {
      air_block_set_jnz(b, cmp->a, air_jnz_false(b, k), b->target);
      continue;
    }
    if (cmp->op != AIR_ICMP || cmp->form != AIR_FORM_REG || cmp->mode ||
        (unsigned)cmp->aux > AIR_CC_UGE) continue;
    int inverse = (int)air_scev_invert_cc((AirCc)cmp->aux);
    /* Recover an existing predicate when CIR emitted its negation solely
     * for fallthrough. This also covers equality and reverse countdowns. */
    unsigned id = b->result;
    for (unsigned j = b->start; j < b->result; j++) {
      const AirValue *v = &f->v[j];
      if (v->op == AIR_ICMP && v->form == AIR_FORM_REG && !v->mode &&
          v->a == cmp->a && v->b == cmp->b && v->aux == inverse) {
        id = j;
        break;
      }
    }
    if (id == b->result) {
      if (cmp->aux != AIR_CC_SGE && cmp->aux != AIR_CC_UGE && cmp->aux != AIR_CC_ULE)
        continue;
      cmp->aux = inverse;
    }
    air_block_set_jnz(b, id, air_jnz_false(b, k), b->target);
  }
}

/* Assert builds re-run air_valid() on the output of internal transforms that
 * pass input_verified=1 (they already validated once, so this is a cheap
 * consistency assert, not a second policy). Define AIR_DEBUG_VERIFY=1 to
 * force it in a release build or 0 to opt out. */
#ifndef AIR_DEBUG_VERIFY
#ifdef NDEBUG
#define AIR_DEBUG_VERIFY 0
#else
#define AIR_DEBUG_VERIFY 1
#endif
#endif

static int compile_inputs_valid(const AirFunction *f, const AirMachineCode *out, int low_level) {
  return f && out && !out->bytes && !out->size && f->block &&
    (!f->nv || f->v) && (!f->nvars || f->vars) &&
    (!f->argc || f->param_f64) && (!f->ncalls || f->calls) &&
    (!f->ncall_args || f->call_args) && f->npins >= 0 && f->npins <= 32 &&
    (low_level ? !f->nasms || f->asms : !f->nasms && !f->bc_fail_fn);
}

int air_abi_resolve_for_function(const AirFunction *f, AirAbiProfile *out) {
  if (!out) return 0;
  if (f && f->abi_profile) { *out = *f->abi_profile; return 1; }
  if (f && air_abi_resolve_function(f, out)) return 1;
  if (air_abi_profile_depth()) {
    *out = *air_abi_current_profile();
    return 1;
  }
  return 0;
}

/* input_verified: the caller produced f with a transform that already ran
   air_valid on its output, so the entry re-validation is redundant. */
static int air_target_no_sse(const AirFunction *f, AirTarget target) {
  return f->x64_no_sse &&
         (target == AIR_TARGET_X64_SYSV || target == AIR_TARGET_X64_WIN64);
}

typedef struct {
  AirNativeReady items[AIR_NATIVE_READY_MAX];
  unsigned count;
  int all_ok;
  AirCsrRequestFlags csr_flags;
} AirNativeReadyQueue;

/* Only homogeneous finalized groups will solve together. A cheap raw bound
 * can skip staging an entire producer batch with fewer than two potential
 * row functions; small independent terminal items in an admitted batch need
 * not force an artificial boundary between its larger candidates. */
static inline int air_native_ready_bound(const AirFunction *f) {
  return air_ready_native_rejections(f)==0;
}

static inline void air_native_ready_flush(AirNativeReadyQueue *q) {
  if(!q||!q->count)return;
#if (!defined(AIR_E2K_ONLY) || !AIR_E2K_ONLY) && (!defined(AIR_NO_X64_SYSV) || !AIR_NO_X64_SYSV)
  if(!air_compile_x64_sysv_ready_cohort(q->items,q->count,q->csr_flags))q->all_ok=0;
#else
  q->all_ok=0; /* no native terminal can have enqueued on such builds */
#endif
  q->count=0;
}

static int compile_impl_prepare(AirTarget target,AirFunction *f,AirMachineCode *out,
               AirRelocs *relocs,AirCompileError *error,int legalize,int vectorize,
               int input_verified,AirCrossRequest *cross,int simd,AirCsrRequestFlags csr_flags,AirNativeReadyQueue *ready);
static int compile_impl(AirTarget target,AirFunction *f,AirMachineCode *out,
               AirRelocs *relocs,AirCompileError *error,int legalize,int vectorize,
               int input_verified,AirCrossRequest *cross,int simd) {
  return compile_impl_prepare(target,f,out,relocs,error,legalize,vectorize,
                              input_verified,cross,simd,air_csr_request_flags(),NULL);
}
/* Recursive transform trials need actual codegen success to decide rollback.
 * Finish older ready functions before such a serial trial; never retain its
 * private stack/copy state or speculate its result. */
static inline int compile_impl_trial(AirNativeReadyQueue *ready,AirCsrRequestFlags csr_flags,AirTarget target,
               AirFunction *f,AirMachineCode *out,AirRelocs *relocs,AirCompileError *error,
               int legalize,int vectorize,int input_verified,AirCrossRequest *cross,int simd) {
  air_native_ready_flush(ready);
  return compile_impl_prepare(target,f,out,relocs,error,legalize,vectorize,input_verified,cross,simd,csr_flags,NULL);
}
static int compile_impl_prepare(AirTarget target, AirFunction *f, AirMachineCode *out,
                        AirRelocs *relocs, AirCompileError *error, int legalize, int vectorize,
                        int input_verified, AirCrossRequest *cross, int simd, AirCsrRequestFlags csr_flags,AirNativeReadyQueue *ready) {
  (void)cross;
  if (!compile_inputs_valid(f,out,relocs != NULL)) return air_compile_fail(error,"invalid compile inputs",0);
  if (f->abi_profile) {
    char why[192];
    if (air_abi_profile_validate(f->abi_profile, why, sizeof why))
      return air_compile_fail(error,"invalid ABI profile",0);
  }
  if ((f->param_stack||f->sysv_ret_abi) && target!=AIR_TARGET_X64_SYSV)
    return air_compile_fail(error,"stack-by-value parameters or special return ABI requires x86-64 SysV",0);
  if(target!=AIR_TARGET_X64_SYSV){
    for(unsigned j=0;j<f->argc;j++)if(air_x64_vec_arg_bytes(f->param_f64[j]))
      return air_compile_fail(error,"XMM128 parameter requires x86-64 SysV",0);
    for(unsigned j=0;j<f->ncall_args;j++)if(f->call_args[j].on_stack.size||air_x64_vec_arg_bytes(f->call_args[j].is_f64))
      return air_compile_fail(error,"stack-by-value or XMM128 call ABI requires x86-64 SysV",0);
    for(unsigned j=0;j<f->ncalls;j++)if(f->calls[j].sysv_ret_abi)
      return air_compile_fail(error,"special call return ABI requires x86-64 SysV",0);
  }
  /* The whole-function global allocator is an x86-64 backend option. Other
   * backends (notably E2K) have their own allocation, so reject the bit
   * instead of silently carrying an x64-only policy into their codegen. */
  if ((f->x64_opt_flags & AIR_X64_OPT_GLOBAL_REGALLOC) &&
      target != AIR_TARGET_X64_SYSV && target != AIR_TARGET_X64_WIN64)
    return air_compile_fail(error, "global-regalloc is an x86-64 option", 0);
  if (!input_verified && !f->skip_verify && !air_valid(f)) return air_compile_fail(error,"invalid AIR function",0);
  if (f->ssa_mode) {
    if (!input_verified && !f->skip_verify && !air_ssa_fn_verify(f))
      return air_compile_fail(error, "invalid SSA AIR function", 0);
    if (vectorize && f->loop_vectorize) {
      AirPassState vp_ps;
      air_pass_state_init(&vp_ps, f);
      const AirLoopInfo *vp_li = air_ps_loops(&vp_ps);
      const AirAaFacts *vp_aa = air_ps_aa(&vp_ps);
      AirSsaVpPlan vp_plan;
      if (vp_li && air_ssavp_analyze(f, vp_li, vp_aa, target, &vp_plan) &&
          vp_plan.prefer_storage_op) {
        (void)air_ssavp_execute_storage_fill(f, &vp_plan);
      }
      air_pass_state_dispose(&vp_ps);
    }
    /* x64 runs scalar optimization at AX entry. Until then keep the original
     * affine expressions available to VPlan. Optimize early only if the
     * target needs to expand the graph before that point. */
    int lower_cisc = air_ssa_needs_cisc_lowering(f);
    if (lower_cisc || air_has_svec(f) ||
        (target != AIR_TARGET_X64_SYSV && target != AIR_TARGET_X64_WIN64)) {
      /* On x64 the AX entry owns LICM policy, including user opt-outs. */
      (void)air_direct_ssa_optimize_ex(f, NULL, NULL,
          target != AIR_TARGET_X64_SYSV && target != AIR_TARGET_X64_WIN64);
      if (lower_cisc && !air_ssa_lower_cisc_ops(target, f))
        return air_compile_fail(error, "SSA CISC op lowering failed", 0);
    } else if (vectorize && f->loop_vectorize && f->nb > 1) {
      AirPassState ps;
      air_pass_state_init(&ps, f);
      const AirFlow *flow = air_ps_flow_mode(&ps, 0);
      if (flow && flow->idom) air_dssa_dce_and_phis(f, flow, NULL);
      air_pass_state_dispose(&ps);
    }
    if (air_has_svec(f)) {
      AirSvecMode sm = air_svec_target_mode(target, f);
      unsigned svb = (sm == AIR_SVEC_MODE_X64_V512) ? 64u
                   : (sm == AIR_SVEC_MODE_X64_V256) ? 32u
                   : (sm == AIR_SVEC_MODE_X64_V128 || sm == AIR_SVEC_MODE_MEM_V128 ||
                      sm == AIR_SVEC_MODE_A64_NEON) ? 16u : 0u;
      if (!air_ssa_lower_svec_spans(f, svb))
        return air_compile_fail(error, "SSA SVEC span tail lowering failed", 0);
    }
    if (target != AIR_TARGET_X64_SYSV && target != AIR_TARGET_X64_WIN64) {
      if (!air_ssa_expand_edges(f))
        return air_compile_fail(error, "SSA edge expansion failed", 0);
    }
  } else {
    if (!air_ssa_lower_cisc_ops(target, f))
      return air_compile_fail(error, "CISC op lowering failed", 0);
  }
#if AIR_DEBUG_VERIFY
  /* A transform that handed us input_verified=1 claims its output is valid.
   * Check the claim in assert builds instead of trusting it. */
  if (input_verified && !f->skip_verify && !air_valid(f))
    return air_compile_fail(error,"invalid AIR function after internal transform",0);
#endif
  for (unsigned i=0;i<f->nv;++i) {
    if(f->v[i].op==AIR_C_REG_GUARD)
      return air_compile_fail(error,"semantic C register guard requires typed LLVM lowering",
                              (unsigned)f->v[i].line);
    if (air_is_i128_semantic(f->v[i].op))
      return air_compile_fail(error,"semantic i128 requires typed LLVM lowering",(unsigned)f->v[i].line);
    if (air_is_f80_semantic(f->v[i].op))
      return air_compile_fail(error,"semantic F80 requires typed LLVM lowering",(unsigned)f->v[i].line);
    if (f->v[i].op==AIR_VA_ARG || f->v[i].op==AIR_VA_COPY || f->v[i].op==AIR_VA_END)
      return air_compile_fail(error,"semantic C variadic traversal requires typed ABI lowering",
                              (unsigned)f->v[i].line);
    if (f->v[i].op==AIR_FMA &&
        target!=AIR_TARGET_AARCH64 && target!=AIR_TARGET_RV64 && target!=AIR_TARGET_S390X &&
        !(target==AIR_TARGET_X64_SYSV && relocs && (f->target_features & AIR_FEATURE_X64_FMA3_AOT) && !f->x64_no_sse))
      return air_compile_fail(error,"explicit IEEE FMA requires AArch64, RV64GC, s390x or x64 SysV FMA3 AOT target",
                              (unsigned)f->v[i].line);
  }
  for(unsigned i=0;i<f->nv;++i)
    if(f->v[i].op==AIR_V128_FMA_ACCUM_MEM) {
      int strict=(f->v[i].imm & 1u)!=0;
      int wide=(f->v[i].imm & 32u)!=0;
      int x64_ok=(target==AIR_TARGET_X64_SYSV || target==AIR_TARGET_X64_WIN64) &&
                 !f->x64_no_sse &&
                 (!wide || (f->target_features & AIR_FEATURE_AVX2)) &&
                 (strict || (f->target_features & (AIR_FEATURE_X64_FMA3_AOT | AIR_FEATURE_FMA3)));
      int arm_ok=(target==AIR_TARGET_AARCH64) && !wide;
      int rv_ok=(target==AIR_TARGET_RV64) && (f->target_features & AIR_FEATURE_RV_V) && !wide;
      int z_ok=(target==AIR_TARGET_S390X) && (f->target_features & AIR_FEATURE_S390_VX) && !wide &&
               (f->v[i].aux == 8 || (f->target_features & AIR_FEATURE_S390_VXE));
      int wasm_ok=(target==AIR_TARGET_WASM64 || target==AIR_TARGET_WASM32) &&
                  (f->target_features & AIR_FEATURE_RELAXED_SIMD) && !f->v[i].imm;
      if(!x64_ok && !arm_ok && !rv_ok && !z_ok && !wasm_ok)
        return air_compile_fail(error,"packed FMA/mul-add accumulation unsupported on target",
                                (unsigned)f->v[i].line);
    }
  for(unsigned i=0;i<f->nv;++i) {
    unsigned vb = air_val_vec_bytes(&f->v[i]);
    if (f->v[i].op==AIR_V128_STORE && f->v[i].b<f->nv) vb = air_val_vec_bytes(&f->v[f->v[i].b]);
    else if (f->v[i].op==AIR_VEC_CMP_MASK && f->v[i].a<f->nv) vb = air_val_vec_bytes(&f->v[f->v[i].a]);
    if(f->v[i].op==AIR_V256_FMADD_RR && f->v[i].aux==AIR_LANE_FMA_EXACT) {
      if(target!=AIR_TARGET_X64_SYSV || !relocs || f->x64_no_sse ||
         !(f->target_features&AIR_FEATURE_X64_FMA3_AOT) ||
         !(f->target_features&AIR_FEATURE_FMA3) ||
         (vb==32u && !(f->target_features&AIR_FEATURE_AVX2)))
        return air_compile_fail(error,"exact vector FMA requires x64 SysV FMA3 AOT target",
                                (unsigned)f->v[i].line);
    } else if(vb == 64u) {
      if ((target!=AIR_TARGET_X64_SYSV && target!=AIR_TARGET_X64_WIN64) ||
          f->x64_no_sse || !(f->target_features & AIR_FEATURE_AVX512F))
        return air_compile_fail(error,"512-bit register-SSA vector op requires x86-64 AVX-512F",
                                (unsigned)f->v[i].line);
    } else if(vb == 32u ||
              (f->v[i].op==AIR_V256_FMADD_RR &&
               !(vb == 16u && target == AIR_TARGET_AARCH64))) {
      if ((target!=AIR_TARGET_X64_SYSV && target!=AIR_TARGET_X64_WIN64) ||
          f->x64_no_sse || !(f->target_features & AIR_FEATURE_AVX2))
        return air_compile_fail(error,"256-bit register-SSA vector op requires x86-64 AVX2",
                                (unsigned)f->v[i].line);
    }
    if (f->v[i].op == AIR_V128_LANE_RR &&
        (f->v[i].aux == AIR_LANE_PAIR_ADD64 || f->v[i].aux == AIR_LANE_PAIR_MUL32) &&
        ((target != AIR_TARGET_X64_SYSV && target != AIR_TARGET_X64_WIN64) ||
         f->x64_no_sse || f->v[i].vec_bytes != 16 || f->v[i].imm != 8))
      return air_compile_fail(error, "paired register contribution requires x86-64 SSE2 and 2 x u64",
                              (unsigned)f->v[i].line);
    if(f->v[i].op==AIR_V128_LANE_MEM &&
       ((air_lane_mem_kind((unsigned)f->v[i].aux))==AIR_LANE_PAIR_ADD64 || (air_lane_mem_kind((unsigned)f->v[i].aux))==AIR_LANE_PAIR_MUL32) &&
       ((target!=AIR_TARGET_X64_SYSV && target!=AIR_TARGET_X64_WIN64)||f->x64_no_sse))
      return air_compile_fail(error,"paired qword reduction requires x86-64 SSE2",(unsigned)f->v[i].line);
  }
  for(unsigned j=0;j<f->ncalls;j++)if(f->calls[j].x64_tls_gd &&
      (target!=AIR_TARGET_X64_SYSV || !relocs))
    return air_compile_fail(error,"ELF TLS access requires relocatable x86-64 SysV output",0);
  if (target != AIR_TARGET_X64_SYSV && target != AIR_TARGET_X64_WIN64)
    for (unsigned i=0;i<f->nv;++i) {
      if (air_mem_is_volatile(&f->v[i])) {
        if (target != AIR_TARGET_AARCH64 && target != AIR_TARGET_RV64 && target != AIR_TARGET_S390X
#if defined(AIR_ENABLE_E2K_BACKEND) && AIR_ENABLE_E2K_BACKEND && AIR_EXPERIMENTAL_E2K_VOLATILE
            && target != AIR_TARGET_E2K
#endif
           )
          return air_compile_fail(error,"volatile AIR memory is unsupported on this target",
                                  (unsigned)f->v[i].line);
        if (f->skip_verify && !air_native_mem_mode_valid(f,i))
          return air_compile_fail(error,"invalid AIR memory mode",(unsigned)f->v[i].line);
      }
      if (air_mem_has_unknown_mode(&f->v[i]))
        return air_compile_fail(error,"unknown AIR memory mode",(unsigned)f->v[i].line);
      if (f->v[i].op==AIR_X64_SEG_LOAD || f->v[i].op==AIR_X64_SEG_STORE)
        return air_compile_fail(error,"explicit segment access requires x86-64",(unsigned)f->v[i].line);
      if (f->v[i].op==AIR_X64_ATOMIC_EXCHANGE)
        return air_compile_fail(error,"x64 atomic exchange requires x86-64",(unsigned)f->v[i].line);
      if (f->v[i].op==AIR_X64_ATOMIC_LOAD)
        return air_compile_fail(error,"x64 atomic load requires x86-64",(unsigned)f->v[i].line);
      if (((f->v[i].op==AIR_V128_LANE_MEM) | (f->v[i].op==AIR_V256_LANE_MEM)) &
          air_lane_mem_le((unsigned)f->v[i].aux))
        return air_compile_fail(error,"explicit little-endian vector comparison requires x86-64",(unsigned)f->v[i].line);
      if (f->v[i].op>=AIR_X64_V128_MOVEMASK && f->v[i].op<=AIR_X64_V128_MOVNTDQ &&
          !(target==AIR_TARGET_AARCH64 && f->v[i].op==AIR_X64_V128_MOVEMASK && f->v[i].aux==1))
        return air_compile_fail(error,"x64 SSE2 vector operation requires x86-64",(unsigned)f->v[i].line);
    }
  if (relocs && (relocs->items || relocs->count))
    return air_compile_fail(error,"relocation output must be empty",0);
  int typed = 0;
  if (simd && vectorize)
    for (unsigned i = 0; i < f->nvars; ++i)
      typed |= f->vars[i].type == AIR_SVEC;
  /* Portable input always specializes first. Private VPlan and retained
   * REDUCE nodes re-enter with concrete widths checked by the typed backend. */
  if ((!simd || vectorize) && air_has_svec(f)) {
    AirFunction lowered;
    if (!air_lower_svec_copy_mode(target, f, &lowered, typed))
      return air_compile_fail(error, "scalable SIMD legalization failed", 0);
    if (typed && air_has_svec(&lowered)) vectorize = 0;
    int ok = compile_impl_trial(ready,csr_flags,target, &lowered, out, relocs, error, legalize,
                          vectorize, 0, simd ? cross : NULL, simd);
    if (ok) f->x64_frame_base_disp = lowered.x64_frame_base_disp;
    air_free_svec_copy(&lowered);
    return ok;
  }
  if (simd && vectorize) {
    /* The trial's AirVars are private. Reserve bounded space once for all
     * selected plans; subsequent VPlan copies borrow this same array. */
    if (!typed) {
      if (!f->loop_vectorize) return 0;
      AirFunction ssa_exp = {0};
      AirFunction *vp_src = f;
      if (f->ssa_mode) {
        /* Try VPlan-lite SIMD on a temporary expanded copy without mutating
         * the unified SSA AirFunction; on decline, caller keeps direct SSA! */
        if (!air_function_clone_owned(f, &ssa_exp, AIR_CLONE_SYNC)) return 0;
        if (!air_ssa_expand_edges(&ssa_exp)) {
          air_function_free(&ssa_exp);
          return 0;
        }
        vp_src = &ssa_exp;
      }
      if (vp_src->nvars > AIR_MAX_VALUES - AIR_VP_TRIAL_SLOTS) {
        if (vp_src == &ssa_exp) air_function_free(&ssa_exp);
        return 0;
      }
      AirVar *vars = realloc(vp_src->vars, (vp_src->nvars + AIR_VP_TRIAL_SLOTS) * sizeof *vars);
      if (!vars) {
        if (vp_src == &ssa_exp) air_function_free(&ssa_exp);
        return 0;
      }
      vp_src->vars = vars;
      vp_src->varcap = vp_src->nvars + AIR_VP_TRIAL_SLOTS;
      AirFunction widened;
      AirVpTrial trial = {.count = 0};
      if (!air_cv_counted_mode(vp_src, &widened, target, &trial)) {
        if (vp_src == &ssa_exp) air_function_free(&ssa_exp);
        return 0;
      }
      int ok = widened.nvars > vp_src->nvars &&
          compile_impl_trial(ready,csr_flags,target, &widened, out, relocs, error, legalize, 0, 1, cross, 1);
      if (ok) {
        f->x64_frame_base_disp = widened.x64_frame_base_disp;
        for (unsigned i = 0; i < trial.count; ++i) fputs(trial.lines[i], stderr);
      }
      air_vectorize_dispose(vp_src, &widened);
      if (vp_src == &ssa_exp) air_function_free(&ssa_exp);
      return ok;
    }
    vectorize = 0;
  }
  /* For direct-SSA functions with loops, try counted-loop vectorization,
   * unroll-and-jam, bounded unroll, and F32 SLP on a temporary trial copy;
   * if none apply, fall straight through with the untouched SSA AirFunction! */
  if (f->ssa_mode && vectorize && f->is_aot && f->nb >= 2 &&
      (f->loop_vectorize || f->enable_unroll || f->loop_idioms)) {
    int has_loop_edge = 0;
    for (unsigned k = 0; k < f->nb && !has_loop_edge; k++) {
      const AirBlock *bk = &f->block[k];
      if ((bk->exit == AIR_JMP || bk->exit == AIR_JNZ) && bk->target <= k) has_loop_edge = 1;
      if (bk->exit == AIR_JNZ && air_jnz_false(bk, k) <= k) has_loop_edge = 1;
    }
    if (has_loop_edge) {
      AirFunction trial_src = {0};
      if (air_function_clone_owned(f, &trial_src, AIR_CLONE_SYNC) && air_ssa_expand_edges(&trial_src)) {
        int handled = 0;
        if (trial_src.loop_vectorize && !air_target_no_sse(&trial_src, target)) {
          AirFunction widened;
          if (air_vectorize_counted_loop(&trial_src, &widened, target)) {
            AirFunction packed;
            int use_packed = widened.is_aot && air_slp_f32_pack(&widened, &packed, target);
            int ok = compile_impl_trial(ready, csr_flags, target, use_packed ? &packed : &widened,
                                        out, relocs, error, legalize, 0, 1, NULL, 0);
            if (use_packed) {
              if (packed.vars != widened.vars) free((void *)packed.vars);
              free(packed.v); free(packed.block); free(packed.block_lines);
            }
            air_vectorize_dispose(&trial_src, &widened);
            if (ok) { f->x64_frame_base_disp = use_packed ? packed.x64_frame_base_disp : widened.x64_frame_base_disp; handled = 1; }
            else if (error) *error = (AirCompileError){0};
          }
        }
        if (!handled) air_trial_positive_tests(&trial_src);
#if !defined(__wasm__) && (!defined(AIR_E2K_ONLY) || !AIR_E2K_ONLY) && (!defined(AIR_NO_X64_SYSV) || !AIR_NO_X64_SYSV)
        if (!handled && trial_src.enable_unroll && target == AIR_TARGET_X64_SYSV && relocs && !simd &&
            (trial_src.x64_opt_flags & AIR_X64_OPT_AGGRESSIVE_AOT) &&
            air_function_feature_enabled(&trial_src, AIR_OPT_FEATURE_UNROLL_JAM)) {
          AirFunction jtrial;
          if (jam_copy(&trial_src, &jtrial)) {
            AirX64OptStats stats = {0};
            if (f->x64_opt_stats) stats = *f->x64_opt_stats;
            AirMachineCode code = {0}; AirRelocs patches = {0};
            int ok = compile_impl_trial(ready, csr_flags, target, &jtrial, &code, &patches, NULL, legalize, 0, 1, NULL, 0);
            if (ok) f->x64_frame_base_disp = jtrial.x64_frame_base_disp;
            air_function_free(&jtrial);
            if (ok) { *out = code; *relocs = patches; handled = 1; }
            else {
              air_machine_code_dispose(&code); air_relocs_dispose(&patches);
              if (f->x64_opt_stats) *f->x64_opt_stats = stats;
            }
          }
        }
#endif
        if (!handled && trial_src.enable_unroll) {
          AirFunction unrolled;
          AirUnrollCaps caps = trial_src.heavy_opt ? air_unroll_caps_aggressive() : air_unroll_caps_default();
          AirUnrollStats ust;
          if (air_unroll_loop(&trial_src, &unrolled, &caps, &ust)) {
            int ok = compile_impl_trial(ready, csr_flags, target, &unrolled, out, relocs, error, legalize, 0, 1, NULL, 0);
            free(unrolled.v); free(unrolled.block); free(unrolled.block_lines);
            if (ok) { f->x64_frame_base_disp = unrolled.x64_frame_base_disp; handled = 1; }
            else if (error) *error = (AirCompileError){0};
          }
        }
        if (!handled && trial_src.loop_vectorize && !air_target_no_sse(&trial_src, target)) {
          AirFunction packed;
          if (air_slp_f32_pack(&trial_src, &packed, target)) {
            int ok = compile_impl_trial(ready, csr_flags, target, &packed, out, relocs, error, legalize, 0, 1, NULL, 0);
            if (packed.vars != trial_src.vars) free((void *)packed.vars);
            free(packed.v); free(packed.block); free(packed.block_lines);
            if (ok) { f->x64_frame_base_disp = packed.x64_frame_base_disp; handled = 1; }
            else if (error) *error = (AirCompileError){0};
          }
        }
        if (!handled && !simd &&
            (air_rewrite_loop_idioms(&trial_src) ||
             (target == AIR_TARGET_X64_SYSV && air_loop_unswitch(&trial_src, NULL)))) {
          handled = compile_impl_trial(ready, csr_flags, target, &trial_src, out, relocs,
                                       error, legalize, 0, 0, NULL, 0);
          if (handled) {
            f->x64_frame_base_disp = trial_src.x64_frame_base_disp;
            f->x64_clob_valid = trial_src.x64_clob_valid;
            f->x64_clob_gpr = trial_src.x64_clob_gpr;
            f->x64_clob_xmm = trial_src.x64_clob_xmm;
          } else if (error) *error = (AirCompileError){0};
        }
        air_function_free(&trial_src);
        if (handled) return 1;
      } else {
        air_function_free(&trial_src);
      }
    }
  }
  /* Counted-loop vectorization runs before scalar unroll so vectorizable
   * counted loops get SIMD widening rather than being shadowed by scalar
   * unrolling; non-vectorizable constant-trip loops still unroll below. */
  if (!f->ssa_mode && vectorize && f->loop_vectorize && !air_target_no_sse(f, target)) {
    AirFunction widened;
    if (air_vectorize_counted_loop(f,&widened,target)) {
      AirFunction packed;
      int use_packed = widened.is_aot && air_slp_f32_pack(&widened, &packed, target);
      int ok=compile_impl_trial(ready,csr_flags,target, use_packed ? &packed : &widened,out,relocs,error,legalize,0,1,NULL,0);
      if (use_packed) {
        if (packed.vars != widened.vars) free((void *)packed.vars);
        free(packed.v);
        free(packed.block);
        free(packed.block_lines);
      }
      air_vectorize_dispose(f, &widened);
      if (ok) {
        f->x64_frame_base_disp = use_packed ? packed.x64_frame_base_disp : widened.x64_frame_base_disp;
        return 1;
      }
      static int cv_rej_trace = -1;
      if (cv_rej_trace < 0) cv_rej_trace = getenv("AIR_CV_REJECT_TRACE") != NULL;
      if (cv_rej_trace)
        fprintf(stderr, "AIR_CV_ROLLBACK err=%s\n",
                (error && error->message) ? error->message : "(null)");
      if (error) *error=(AirCompileError){0}; /* Optional opt-in transform. */
    }
  }
  /* Heavy AOT policy: bounded known-trip unroll over the original function.
   * The optional transform compiles a private copy; on failure the ordinary
   * path below runs unchanged. Recursive calls set vectorize=0 so a function
   * is unrolled at most once per compile. */
  if (!f->ssa_mode && vectorize && f->enable_unroll) {
#if !defined(__wasm__) && (!defined(AIR_E2K_ONLY) || !AIR_E2K_ONLY) && (!defined(AIR_NO_X64_SYSV) || !AIR_NO_X64_SYSV)
    if (target == AIR_TARGET_X64_SYSV && relocs && !simd && f->is_aot &&
        (f->x64_opt_flags & AIR_X64_OPT_AGGRESSIVE_AOT) &&
        air_function_feature_enabled(f, AIR_OPT_FEATURE_UNROLL_JAM)) {
      AirFunction trial;
      if (jam_copy(f, &trial)) {
        AirX64OptStats stats = {0};
        if (f->x64_opt_stats) stats = *f->x64_opt_stats;
        AirMachineCode code = {0};
        AirRelocs patches = {0};
        int ok = compile_impl_trial(ready,csr_flags,target, &trial, &code, &patches, NULL, legalize, 0, 1, NULL, 0);
        if (ok) f->x64_frame_base_disp = trial.x64_frame_base_disp;
        air_function_free(&trial);
        if (ok) {
          *out = code;
          *relocs = patches;
          return 1;
        }
        air_machine_code_dispose(&code);
        air_relocs_dispose(&patches);
        if (f->x64_opt_stats) *f->x64_opt_stats = stats;
      }
    }
#endif
    AirFunction unrolled;
    AirUnrollCaps caps = f->heavy_opt ? air_unroll_caps_aggressive()
                                      : air_unroll_caps_default();
    AirUnrollStats stats;
    if (air_unroll_loop(f, &unrolled, &caps, &stats)) {
      int ok = compile_impl_trial(ready,csr_flags,target, &unrolled, out, relocs, error, legalize, 0, 1,NULL,0);
      free(unrolled.v);
      free(unrolled.block);
      if (ok) {
        f->x64_frame_base_disp = unrolled.x64_frame_base_disp;
        return 1;
      }
      if (error) *error = (AirCompileError){0};
    }
  }
#if AIR_EXPERIMENTAL_E2K_PACKED
  if (vectorize && target==AIR_TARGET_E2K && f->is_aot && f->use_cfg_analysis &&
      !f->e2k_blocks && (f->target_features & AIR_FEATURE_E2K_QP)
     ) {
    AirFunction widened;
    if (air_vectorize_frame_copy_policy(f,&widened,1)) {
      int ok=compile_impl_trial(ready,csr_flags,target,&widened,out,relocs,error,legalize,0,1,NULL,0);
      free(widened.v);
      free(widened.block);
      if (ok) {
        f->x64_frame_base_disp=widened.x64_frame_base_disp;
        return 1;
      }
      if (error) *error=(AirCompileError){0};
    }
  }
#endif
  if (!f->ssa_mode && vectorize && f->is_aot && f->use_cfg_analysis && !air_target_no_sse(f, target) &&
      (target==AIR_TARGET_X64_SYSV || target==AIR_TARGET_X64_WIN64 || target==AIR_TARGET_AARCH64)) {
    AirFunction widened;
    if (air_vectorize_frame_copy(f,&widened)) {
      int ok=compile_impl_trial(ready,csr_flags,target,&widened,out,relocs,error,legalize,0,1,NULL,0);
      free(widened.v);
      free(widened.block);
      if (ok) {
        f->x64_frame_base_disp=widened.x64_frame_base_disp;
        return 1;
      }
      if (error) *error=(AirCompileError){0}; /* Optional AOT transform. */
    }
  }
  /* Multi-arch 4-lane F32 SLP (x64 SSE2/AVX, AArch64 NEON, Wasm SIMD128)
   * using air_aa_access_disjoint() for alias proofs. Runs in-place on a
   * private copy without shifting value/block indices. */
  if (!f->ssa_mode && vectorize && f->is_aot && f->loop_vectorize && !air_target_no_sse(f, target)) {
    AirFunction packed;
    if (air_slp_f32_pack(f, &packed, target)) {
      int ok = compile_impl_trial(ready,csr_flags,target, &packed, out, relocs, error, legalize, 0, 1,NULL,0);
      if (packed.vars != f->vars) free((void *)packed.vars);
      free(packed.v);
      free(packed.block);
      free(packed.block_lines);
      if (ok) {
        f->x64_frame_base_disp = packed.x64_frame_base_disp;
        return 1;
      }
      if (error) *error = (AirCompileError){0};
    }
  }
  if (legalize && air_needs_integer_lowering_for(target, f)) {
    AirFunction legalized;
    if (air_lower_integer_copy(target,f,&legalized)) {
      int ok=compile_impl_trial(ready,csr_flags,target,&legalized,out,relocs,error,0,0,1,cross,simd);
      /* The machine bytes use this finalized frame layout, not the copy's
         initial input state. Native frame-backed asm relocations still
         reference the original function after the temporary copy is freed. */
      if (ok)f->x64_frame_base_disp=legalized.x64_frame_base_disp;
      air_free_integer_copy(&legalized);
      return ok;
    }
    air_free_integer_copy(&legalized);
    /* Expansion is optional for word-only IR. */
    if (air_has_narrow_integers_for(target, f))
      return air_compile_fail(error,"integer legalization failed",0);
  }
  if (f->nasms) {
    for (unsigned i=0;i<f->nasms;i++) {
      AirRawAsm *a = &f->asms[i];
      if (a->x64_fragment){
        if(target!=AIR_TARGET_X64_SYSV || a->x64_fragment>AIR_X64_FRAGMENT_ELF_LABEL)
          return air_compile_fail(error,"native fragment requires supported x86-64 SysV lowering",0);
        if(a->x64_fragment==AIR_X64_FRAGMENT_ELF_LABEL){
          if(!air_x64_elf_label(a) || a->reloc_start!=i)
            return air_compile_fail(error,"native ELF label requires its own relocation and no bytes",0);
        }else if(a->bytes || a->len || a->reloc_start || a->nrelocs)
          return air_compile_fail(error,"native fragment cannot carry raw bytes or relocations",0);
      }else if(a->len && !a->bytes) return air_compile_fail(error,"missing raw assembly bytes",0);
      a->emit_off = UINT_MAX;
    }
    for (unsigned i=0;i<f->nv;i++) {
      const AirValue *v = &f->v[i];
      if (v->op == AIR_RAW_ASM && f->asms[v->aux].nrelocs) {
        AirRawAsm *a=&f->asms[v->aux];
        if (a->emit_off != UINT_MAX)
          return air_compile_fail(error,"raw assembly relocation used more than once",(unsigned)v->line);
        a->emit_off=0;
      }
    }
    for (unsigned i=0;i<f->nasms;i++) f->asms[i].emit_off=UINT_MAX;
  }
  switch (target) {
#if !defined(AIR_E2K_ONLY) || !AIR_E2K_ONLY
#if !defined(AIR_NO_X64_SYSV) || !AIR_NO_X64_SYSV
  case AIR_TARGET_X64_SYSV:
    if(ready&&!simd&&relocs&&air_native_ready_bound(f)){
      /* Exact terminal input: all top-level legalization/trial decisions
       * above have completed without retaining an owned temporary. */
      ready->items[ready->count++]=(AirNativeReady){f,out,relocs,error,cross};
      if(ready->count==AIR_NATIVE_READY_MAX)air_native_ready_flush(ready);
      return 2; /* private prepared status; only the batch caller observes it */
    }
    air_native_ready_flush(ready);
    if (cross) return air_compile_x64_sysv_cross(f,out,relocs,error,cross,simd,csr_flags);
    return air_compile_x64_sysv(f,out,relocs,error,csr_flags);
#else
  case AIR_TARGET_X64_SYSV:
    return air_compile_fail(error,"x64_sysv backend was not enabled in this build",0);
#endif
#if !defined(AIR_NO_X64_WIN64) || !AIR_NO_X64_WIN64
  case AIR_TARGET_X64_WIN64:
    if (cross) return air_compile_x64_win64_cross(f,out,relocs,error,cross,simd,csr_flags);
    return air_compile_x64_win64(f,out,relocs,error,csr_flags);
#else
  case AIR_TARGET_X64_WIN64:
    return air_compile_fail(error,"x64_win64 backend was not enabled in this build",0);
#endif
#if !defined(AIR_NO_RISC) || !AIR_NO_RISC
  case AIR_TARGET_AARCH64: return air_compile_risc(0,f,out,relocs,error,csr_flags);
  case AIR_TARGET_RV64: return air_compile_risc(1,f,out,relocs,error,csr_flags);
#else
  case AIR_TARGET_AARCH64:
  case AIR_TARGET_RV64:
    return air_compile_fail(error,"risc backend was not enabled in this build",0);
#endif
#if !defined(AIR_NO_WASM) || !AIR_NO_WASM
  case AIR_TARGET_WASM64: return air_compile_wasm(1,0,f,out,relocs,error);
  case AIR_TARGET_WASM32: return air_compile_wasm(0,0,f,out,relocs,error);
  case AIR_TARGET_WASM64_AUX: return air_compile_wasm(1,1,f,out,relocs,error);
#else
  case AIR_TARGET_WASM64:
  case AIR_TARGET_WASM32:
  case AIR_TARGET_WASM64_AUX:
    return air_compile_fail(error,"wasm backend was not enabled in this build",0);
#endif
#if !defined(AIR_NO_S390X) || !AIR_NO_S390X
  case AIR_TARGET_S390X: return air_compile_s390x(f,out,relocs,error);
#else
  case AIR_TARGET_S390X:
    return air_compile_fail(error,"s390x backend was not enabled in this build",0);
#endif
#endif
  case AIR_TARGET_E2K:
#if defined(AIR_ENABLE_E2K_BACKEND) && AIR_ENABLE_E2K_BACKEND
    if (f->e2k_code_page_offset >= 4096 || (f->e2k_code_page_offset & 7))
      return air_compile_fail(error,"invalid e2k code page offset",0);
    return air_compile_e2k(f,out,relocs,error);
#else
    return air_compile_fail(error,"e2k backend was not enabled in this build",0);
#endif
  default: return air_compile_fail(error,"unknown AIR target",0);
  }
}

static int compile(AirTarget target, AirFunction *f, AirMachineCode *out,
                   AirRelocs *relocs, AirCompileError *error) {
  return compile_impl(target,f,out,relocs,error,1,1,0,NULL,0);
}

int air_compile(AirTarget target, AirFunction *f, AirMachineCode *out) {
  return compile(target,f,out,NULL,NULL);
}

int air_compile_relocatable(AirTarget target, AirFunction *f, AirMachineCode *out, AirRelocs *relocs) {
  return relocs && compile(target,f,out,relocs,NULL);
}

int air_compile_cross_target(AirTarget target, AirFunction *f, AirMachineCode *out,
                             AirRelocs *relocs, AirCompileError *error, AirCrossRequest *cross) {
  if (error) *error=(AirCompileError){0};
  return compile_impl(target,f,out,relocs,error,1,1,0,cross,0);
}

int air_compile_cross(AirFunction *f, AirMachineCode *out, AirRelocs *relocs,
                      AirCompileError *error, AirCrossRequest *cross) {
  return air_compile_cross_target(AIR_TARGET_X64_SYSV,f,out,relocs,error,cross);
}

static int air_compile_cross_simd_flags(AirFunction *f, AirMachineCode *out, AirRelocs *relocs,
                           AirCompileError *error, AirCrossRequest *cross,AirCsrRequestFlags csr_flags) {
  AirFunction w;
  if (error) *error = (AirCompileError){0};
  if (compile_inputs_valid(f, out, relocs != NULL) && f->is_aot && !f->x64_no_sse &&
      !f->nasms && (!cross || cross->allocate) && air_flow_safe(f) &&
      air_function_clone(f, &w)) {
    /* Scheduling, optimization and vectorization may all mutate the input.
     * Retain the observer identity and restore its counters on rejection. */
    AirX64OptStats saved = {0};
    w.x64_opt_flags = f->x64_opt_flags;
    w.x64_icache_entry_align = f->x64_icache_entry_align;
    air_function_restore_trial_features(&w,f);
    w.x64_opt_stats = f->x64_opt_stats;
    if (w.x64_opt_stats) saved = *w.x64_opt_stats;
    AirCrossRequest trial = cross ? *cross : (AirCrossRequest){.allocate = 1};
    int ok = compile_impl_prepare(AIR_TARGET_X64_SYSV,&w,out,relocs,NULL,1,1,0,&trial,1,csr_flags,NULL);
    if (ok) {
      f->x64_frame_base_disp = w.x64_frame_base_disp;
      if (cross) *cross = trial;
    } else if (f->x64_opt_stats) *f->x64_opt_stats = saved;
    air_function_free(&w);
    if (ok) return 1;
  }
  return compile_impl_prepare(AIR_TARGET_X64_SYSV,f,out,relocs,error,1,1,0,cross,0,csr_flags,NULL);
}

int air_compile_cross_simd(AirFunction *f,AirMachineCode *out,AirRelocs *relocs,
                           AirCompileError *error,AirCrossRequest *cross) {
  return air_compile_cross_simd_flags(f,out,relocs,error,cross,air_csr_request_flags());
}

int air_compile_detailed(AirTarget target, AirFunction *f, AirMachineCode *out,
                         AirRelocs *relocs, AirCompileError *error) {
  if (error) *error=(AirCompileError){0};
  return compile(target,f,out,relocs,error);
}

typedef struct {
  unsigned cap;
  const AirFunction **efns;
  const AirAllocation **eals;
  const uint16_t **eidoms;
  uint16_t *idom_pool;
  unsigned *envs;
  unsigned *eidx;
  uint64_t (**ptrs)[4];
  uint64_t (*host_slab)[4];
  size_t host_slab_rows;
  uint64_t (*ssa_host_slab)[4];
  size_t ssa_host_slab_rows;
} AirBatchCoprocScratch;

static int air_batch_scratch_ensure(AirBatchCoprocScratch *sc, unsigned need) {
  if (sc->cap >= need) return 1;
  unsigned nc = sc->cap ? sc->cap * 2u : 256u;
  while (nc < need) nc *= 2u;
  const AirFunction **nfns = (const AirFunction **)realloc((void *)sc->efns, (size_t)nc * sizeof *nfns);
  const AirAllocation **nals = (const AirAllocation **)realloc((void *)sc->eals, (size_t)nc * sizeof *nals);
  const uint16_t **nidoms = (const uint16_t **)realloc((void *)sc->eidoms, (size_t)nc * sizeof *nidoms);
  uint16_t *npool = (uint16_t *)realloc(sc->idom_pool, (size_t)nc * 256u * sizeof *npool);
  unsigned *nenvs = (unsigned *)realloc(sc->envs, (size_t)nc * sizeof *nenvs);
  unsigned *neidx = (unsigned *)realloc(sc->eidx, (size_t)nc * sizeof *neidx);
  uint64_t (**nptrs)[4] = (uint64_t (**)[4])realloc(sc->ptrs, (size_t)nc * sizeof *nptrs);
  if (!nfns || !nals || !nidoms || !npool || !nenvs || !neidx || !nptrs) {
    if (nfns) sc->efns = nfns;
    if (nals) sc->eals = nals;
    if (nidoms) sc->eidoms = nidoms;
    if (npool) sc->idom_pool = npool;
    if (nenvs) sc->envs = nenvs;
    if (neidx) sc->eidx = neidx;
    if (nptrs) sc->ptrs = nptrs;
    return 0;
  }
  sc->efns = nfns;
  sc->eals = nals;
  sc->eidoms = nidoms;
  sc->idom_pool = npool;
  sc->envs = nenvs;
  sc->eidx = neidx;
  sc->ptrs = nptrs;
  sc->cap = nc;
  return 1;
}

static uint64_t (*air_batch_host_slab_ensure(AirBatchCoprocScratch *sc, size_t rows))[4] {
  if (sc->host_slab_rows >= rows) return sc->host_slab;
  size_t nr = sc->host_slab_rows ? sc->host_slab_rows * 2u : 4096u;
  while (nr < rows) nr *= 2u;
  uint64_t (*ns)[4] = (uint64_t (*)[4])realloc(sc->host_slab, nr * sizeof *ns);
  if (!ns) return NULL;
  sc->host_slab = ns;
  sc->host_slab_rows = nr;
  return ns;
}

static uint64_t (*air_batch_ssa_slab_ensure(AirBatchCoprocScratch *sc, size_t rows))[4] {
  if (sc->ssa_host_slab_rows >= rows) return sc->ssa_host_slab;
  size_t nr = sc->ssa_host_slab_rows ? sc->ssa_host_slab_rows * 2u : 4096u;
  while (nr < rows) nr *= 2u;
  uint64_t (*ns)[4] = (uint64_t (*)[4])realloc(sc->ssa_host_slab, nr * sizeof *ns);
  if (!ns) return NULL;
  sc->ssa_host_slab = ns;
  sc->ssa_host_slab_rows = nr;
  return ns;
}

/* Zero-malloc, stack-resident Cooper-Harvey-Kennedy RPO immediate dominator
 * solver for `2 <= nb <= 256` (replaces ~10x/fn `AirFlow` `calloc`/`free`s!). */
static int air_fast_idom_256(const AirFunction *f, uint16_t *out_idom) {
  unsigned nb = f->nb;
  if (nb < 2u || nb > 256u) return 0;
  uint16_t s_off[257], s_to[2048];
  uint16_t p_deg[256], p_off[257], p_to[2048];
  memset(p_deg, 0, nb * sizeof(uint16_t));
  unsigned ned = 0;
  for (unsigned k = 0; k < nb; k++) {
    s_off[k] = (uint16_t)ned;
    const AirBlock *b = &f->block[k];
    if (b->exit == AIR_JMPI) return 0;
    if (b->exit == AIR_NEXT) {
      if (k + 1u < nb) {
        if (ned >= 2048u) return 0;
        s_to[ned++] = (uint16_t)(k + 1u);
        p_deg[k + 1u]++;
      }
    } else if (b->exit == AIR_JMP) {
      if (b->target < nb) {
        if (ned >= 2048u) return 0;
        s_to[ned++] = (uint16_t)b->target;
        p_deg[b->target]++;
      }
    } else if (b->exit == AIR_JNZ) {
      unsigned t0 = b->target, t1 = air_jnz_false(b, k);
      if (t0 < nb) {
        if (ned >= 2048u) return 0;
        s_to[ned++] = (uint16_t)t0;
        p_deg[t0]++;
      }
      if (t1 < nb && t1 != t0) {
        if (ned >= 2048u) return 0;
        s_to[ned++] = (uint16_t)t1;
        p_deg[t1]++;
      }
    } else if (b->exit == AIR_SWITCH && f->switches && b->target < f->nswitches) {
      const AirSwitch *sw = &f->switches[b->target];
      unsigned e_base = ned;
      if (sw->default_block < nb) {
        if (ned >= 2048u) return 0;
        s_to[ned++] = (uint16_t)sw->default_block;
        p_deg[sw->default_block]++;
      }
      for (unsigned ci = 0; ci < sw->count; ci++) {
        unsigned t = f->switch_cases[sw->start + ci].block;
        if (t >= nb) continue;
        int dup = 0;
        for (unsigned j = e_base; j < ned; j++)
          if (s_to[j] == (uint16_t)t) { dup = 1; break; }
        if (!dup) {
          if (ned >= 2048u) return 0;
          s_to[ned++] = (uint16_t)t;
          p_deg[t]++;
        }
      }
    }
  }
  s_off[nb] = (uint16_t)ned;

  unsigned acc = 0;
  for (unsigned k = 0; k < nb; k++) {
    p_off[k] = (uint16_t)acc;
    acc += p_deg[k];
    p_deg[k] = 0;
  }
  p_off[nb] = (uint16_t)acc;
  for (unsigned k = 0; k < nb; k++) {
    for (unsigned ei = s_off[k]; ei < s_off[k + 1u]; ei++) {
      unsigned t = s_to[ei];
      p_to[p_off[t] + p_deg[t]++] = (uint16_t)k;
    }
  }

  /* Iterative postorder DFS from entry block 0 -> reverse postorder (RPO). */
  uint8_t vis[256];
  memset(vis, 0, nb);
  uint16_t dfs_b[256], dfs_e[256], post[256], rpo[256], rpo_pos[256];
  for (unsigned k = 0; k < nb; k++) rpo_pos[k] = 0xFFFFu;
  unsigned sp = 1u, npost = 0u;
  dfs_b[0] = 0u;
  dfs_e[0] = s_off[0];
  vis[0] = 1u;
  while (sp > 0u) {
    unsigned top = sp - 1u;
    unsigned b = dfs_b[top];
    unsigned ei = dfs_e[top];
    if (ei < s_off[b + 1u]) {
      dfs_e[top] = (uint16_t)(ei + 1u);
      unsigned nxt = s_to[ei];
      if (!vis[nxt]) {
        vis[nxt] = 1u;
        dfs_b[sp] = (uint16_t)nxt;
        dfs_e[sp] = s_off[nxt];
        sp++;
      }
    } else {
      post[npost++] = (uint16_t)b;
      sp--;
    }
  }
  for (unsigned i = 0; i < npost; i++) {
    unsigned b = post[npost - 1u - i];
    rpo[i] = (uint16_t)b;
    rpo_pos[b] = (uint16_t)i;
  }
  /* Entry block 0 must not have reachable backedges for pruned SSA entry rule. */
  for (unsigned ei = p_off[0]; ei < p_off[1]; ei++)
    if (rpo_pos[p_to[ei]] < npost) return 0;

  uint16_t idom_rpo[256];
  for (unsigned i = 0; i < npost; i++) idom_rpo[i] = 0xFFFFu;
  idom_rpo[0] = 0u;
  int chg = 1;
  while (chg) {
    chg = 0;
    for (unsigned ri = 1u; ri < npost; ri++) {
      unsigned b = rpo[ri];
      unsigned new_id = 0xFFFFu;
      for (unsigned ei = p_off[b]; ei < p_off[b + 1u]; ei++) {
        unsigned pr = rpo_pos[p_to[ei]];
        if (pr >= npost || idom_rpo[pr] == 0xFFFFu) continue;
        if (new_id == 0xFFFFu) {
          new_id = pr;
        } else {
          unsigned f1 = pr, f2 = new_id;
          while (f1 != f2) {
            while (f1 > f2) f1 = idom_rpo[f1];
            while (f2 > f1) f2 = idom_rpo[f2];
          }
          new_id = f1;
        }
      }
      if (idom_rpo[ri] != (uint16_t)new_id) {
        idom_rpo[ri] = (uint16_t)new_id;
        chg = 1;
      }
    }
  }
  for (unsigned k = 0; k < nb; k++) {
    unsigned ri = rpo_pos[k];
    out_idom[k] = (k == 0u) ? 0u : (ri < npost ? rpo[idom_rpo[ri]] : 0xFFFFu);
  }
  return 1;
}

static _Thread_local AirBatchCoprocScratch g_air_batch_sc;

static void air_batch_solve_ssa_coproc(const AirCoprocOps *cop, unsigned count,
                                       AirFunction *const *fns,
                                       void **ssa_slab_out) {
  if (ssa_slab_out) *ssa_slab_out = NULL;
  if (!cop || !cop->batch_ssa_phi_solve || count < 2u || !ssa_slab_out) return;
  AirBatchCoprocScratch *sc = &g_air_batch_sc;
  if (!air_batch_scratch_ensure(sc, count)) return;
  unsigned ne = 0;
  size_t tot_rows = 0;
  /* Two-bucket 1x1-stick (`nb <= 32 && nv <= 64`) grouping so IBM z17 `E4=32`
   * 4D NNPA SSA waves stay dense 4KB/fn tiles instead of inflating to outliers! */
  for (unsigned bucket = 0; bucket < 2u; bucket++) {
    for (unsigned i = 0; i < count; i++) {
      AirFunction *f = fns[i];
      if (!f || !air_ssa_can_build(f)) continue;
      if (f->nb < 2u || f->nb > 256u || f->nvars < 1u || f->nvars > 256u)
        continue;
      unsigned is_large = (f->nb > 32u || f->nvars > 64u) ? 1u : 0u;
      if (is_large != bucket) continue;
      unsigned est_aux = 0;
      for (unsigned k = 0; k < f->nb; k++) {
        if (f->block[k].exit == AIR_SWITCH && f->switches &&
            f->block[k].target < f->nswitches) {
          unsigned deg = 1u + f->switches[f->block[k].target].count;
          if (deg > 4u) est_aux += (deg - 2u) / 3u;
        }
      }
      if (f->nb + est_aux > 256u) continue;
      uint16_t *dst_id = sc->idom_pool + (size_t)ne * 256u;
      if (!air_fast_idom_256(f, dst_id)) continue;
      sc->efns[ne]   = f;
      sc->eidoms[ne] = dst_id;
      sc->envs[ne]   = f->nvars;
      sc->eidx[ne]   = i;
      tot_rows      += (size_t)(f->nb + 1u);
      ne++;
    }
  }
  if (ne >= 2u && tot_rows > 0) {
#if !defined(__s390x__)
    /* Zero-copy pinned output path (CUDA `ssa_ar` arena: 0 `malloc`, 0 `memcpy`!). */
    sc->ptrs[0] = NULL;
    if (cop->batch_ssa_phi_solve(ne, sc->ptrs, sc->efns, sc->eidoms, sc->envs)) {
      for (unsigned j = 0; j < ne; j++) {
        AirFunction *tf = fns[sc->eidx[j]];
        tf->precomputed_ssa    = sc->ptrs[j];
        tf->precomputed_ssa_nb = tf->nb;
        tf->precomputed_ssa_nv = sc->envs[j];
      }
      return;
    }
#endif
    /* Persistent thread-local SSA slab for IBM z17 `E4<=32` 4D NNPA waves! */
    uint64_t (*slab)[4] = air_batch_ssa_slab_ensure(sc, tot_rows);
    if (!slab) return;
    size_t off = 0;
    for (unsigned j = 0; j < ne; j++) {
      sc->ptrs[j] = slab + off;
      off += (size_t)(sc->efns[j]->nb + 1u);
    }
    if (cop->batch_ssa_phi_solve(ne, sc->ptrs, sc->efns, sc->eidoms, sc->envs)) {
      for (unsigned j = 0; j < ne; j++) {
        AirFunction *tf = fns[sc->eidx[j]];
        tf->precomputed_ssa    = sc->ptrs[j];
        tf->precomputed_ssa_nb = tf->nb;
        tf->precomputed_ssa_nv = sc->envs[j];
      }
    } else if (ne > 32u) {
      for (unsigned j0 = 0; j0 < ne; j0 += 32u) {
        unsigned chunk = (ne - j0 < 32u) ? (ne - j0) : 32u;
        if (cop->batch_ssa_phi_solve(chunk, sc->ptrs + j0,
                                     sc->efns + j0, sc->eidoms + j0,
                                     sc->envs + j0)) {
          for (unsigned k = 0; k < chunk; k++) {
            AirFunction *tf = fns[sc->eidx[j0 + k]];
            tf->precomputed_ssa    = sc->ptrs[j0 + k];
            tf->precomputed_ssa_nb = tf->nb;
            tf->precomputed_ssa_nv = sc->envs[j0 + k];
          }
        }
      }
    }
  }
}

static void air_batch_solve_coproc(const AirCoprocOps *cop, unsigned count,
                                   AirFunction *const *fns,
                                   const AirAllocation *alloc_arr,
                                   const AirAllocation *const *alloc_ptrs,
                                   int exact_post_sched,
                                   uint64_t (**slab_out)[4]) {
  *slab_out = NULL;
  if (!cop || !cop->batch_liveness_and_interference || count < 2u) return;
  AirBatchCoprocScratch *sc = &g_air_batch_sc;
  if (!air_batch_scratch_ensure(sc, count)) return;
  unsigned ne = 0;
  size_t tot_rows = 0;
  /* Partition eligible functions into two tile buckets:
   *  Bucket 0: `nb <= 32 && nv <= 64` (1x1 AIU 4KB stick tile = 92%+ of functions!)
   *  Bucket 1: `32 < nb <= 256 || 64 < nv <= 256`
   * Grouping 1x1-stick functions together prevents a single 200-block outlier
   * from inflating all 32 functions in an IBM z17 `E4=32` NNPA wave (or CUDA
   * warp group) to 36x larger stick pages! */
  for (unsigned bucket = 0; bucket < 2u; bucket++) {
    for (unsigned i = 0; i < count; i++) {
      AirFunction *f = fns[i];
      if (!f) continue;
      if (!exact_post_sched && (f->use_cfg_analysis || f->loop_vectorize || f->enable_unroll))
        continue;
      unsigned nv = f->nvars < 256u ? f->nvars : 256u;
      if (f->nb < 2u || f->nb > 256u || nv < 1u || f->nasms || f->has_setjmp)
        continue;
      unsigned is_large = (f->nb > 32u || nv > 64u) ? 1u : 0u;
      if (is_large != bucket) continue;
      unsigned est_aux = 0;
      int bad_cfg = 0;
      for (unsigned k = 0; k < f->nb; k++) {
        AirExit ex = f->block[k].exit;
        if (ex == AIR_JMPI) { bad_cfg = 1; break; }
        if (ex == AIR_SWITCH && f->switches && f->block[k].target < f->nswitches) {
          unsigned deg = 1u + f->switches[f->block[k].target].count;
          if (deg > 4u) est_aux += (deg - 2u) / 3u;
        }
      }
      if (bad_cfg || f->nb + est_aux > 256u) continue;
      sc->efns[ne] = f;
      sc->eals[ne] = alloc_ptrs ? alloc_ptrs[i] : (alloc_arr ? &alloc_arr[i] : NULL);
      sc->envs[ne] = nv;
      sc->eidx[ne] = i;
      tot_rows += nv;
      ne++;
    }
  }
  if (ne >= 2u && tot_rows > 0) {
#if !defined(__s390x__)
    /* Zero-copy pinned output path (CUDA `bar` arena: 0 `malloc`, 0 `memcpy`!). */
    sc->ptrs[0] = NULL;
    if (cop->batch_liveness_and_interference(ne, sc->ptrs, sc->efns, sc->eals, sc->envs)) {
      for (unsigned j = 0; j < ne; j++) {
        fns[sc->eidx[j]]->precomputed_interf = sc->ptrs[j];
        fns[sc->eidx[j]]->precomputed_interf_nv =
            sc->envs[j] | (exact_post_sched ? 0x80000000u : 0u);
      }
      return;
    }
#endif
    /* Persistent thread-local slab for coprocessors that unpack into caller
     * memory (e.g. IBM z17 `E4<=32` NNPA waves) — 0 per-batch `malloc`/`free`! */
    uint64_t (*slab)[4] = air_batch_host_slab_ensure(sc, tot_rows);
    if (!slab) return;
    size_t off = 0;
    for (unsigned j = 0; j < ne; j++) {
      sc->ptrs[j] = slab + off;
      off += sc->envs[j];
    }
    if (cop->batch_liveness_and_interference(ne, sc->ptrs, sc->efns, sc->eals, sc->envs)) {
      for (unsigned j = 0; j < ne; j++) {
        fns[sc->eidx[j]]->precomputed_interf = sc->ptrs[j];
        fns[sc->eidx[j]]->precomputed_interf_nv =
            sc->envs[j] | (exact_post_sched ? 0x80000000u : 0u);
      }
    } else if (ne > 32u) {
      for (unsigned j0 = 0; j0 + 2u <= ne; j0 += 32u) {
        unsigned chunk = (ne - j0 < 32u) ? (ne - j0) : 32u;
        if (cop->batch_liveness_and_interference(chunk, sc->ptrs + j0,
                                                 sc->efns + j0, sc->eals + j0,
                                                 sc->envs + j0)) {
          for (unsigned k = 0; k < chunk; k++) {
            fns[sc->eidx[j0 + k]]->precomputed_interf = sc->ptrs[j0 + k];
            fns[sc->eidx[j0 + k]]->precomputed_interf_nv =
                sc->envs[j0 + k] | (exact_post_sched ? 0x80000000u : 0u);
          }
        }
      }
    }
  }
}

void air_compile_batch_ssa_precompute(AirFunction *const *fns, unsigned count,
                                      void **ssa_slab_out) {
  if (ssa_slab_out) *ssa_slab_out = NULL;
  if (!fns || count < 2u || !ssa_slab_out) return;
  air_batch_solve_ssa_coproc(air_get_coproc_ops(), count, fns, ssa_slab_out);
}

void air_compile_batch_precompute(AirTarget target, AirFunction *const *fns,
                                  const void *const *allocs,
                                  unsigned count, int exact_post_sched,
                                  void **slab_out) {
  (void)target;
  if (slab_out) *slab_out = NULL;
  if (!fns || count < 2u || !slab_out) return;
  uint64_t (*slab)[4] = NULL;
  air_batch_solve_coproc(air_get_coproc_ops(), count, fns, NULL,
                         (const AirAllocation *const *)allocs,
                         exact_post_sched, &slab);
  *slab_out = slab;
}

void air_compile_batch_clear(AirFunction *const *fns, unsigned count,
                             void *slab) {
  if (fns) {
    for (unsigned i = 0; i < count; i++) {
      if (fns[i]) {
        fns[i]->precomputed_interf = NULL;
        fns[i]->precomputed_interf_nv = 0;
        fns[i]->precomputed_ssa = NULL;
        fns[i]->precomputed_ssa_nb = 0;
        fns[i]->precomputed_ssa_nv = 0;
      }
    }
  }
  free(slab);
}

int air_compile_batch(AirTarget target, AirFunction *const *fns,
                      const AirBatchNativeRequest *native,
                      AirMachineCode *codes, AirRelocs *relocs,
                      AirCompileError *errors, unsigned count) {
  if (!fns || !codes || !count) return 0;
  AirCsrRequestFlags csr_flags=air_csr_request_flags();
  if (native) {
    /* Reject stale/borrowed rows by construction rather than inferring an
     * epoch from dimensions. No cohort borrow is live while a canonical
     * consumer or optional trial performs a single-function solve. */
    air_compile_batch_clear(fns, count, NULL);
    int staged=target==AIR_TARGET_X64_SYSV&&count>=2u&&(csr_flags&AIR_CSR_TRUE_COHORT)&&
        (csr_flags&AIR_CSR_CANONICAL);
    if(staged){
      unsigned potential=0;
      if(relocs)for(unsigned i=0;i<count;++i)
        if(native[i].ready_cohort==1u&&!native[i].simd&&air_native_ready_bound(fns[i])&&
           fns[i]->nb>=16u&&fns[i]->nvars>=16u)++potential;
      staged=potential>=2u;
    }
    AirNativeReadyQueue ready={.all_ok=1,.csr_flags=csr_flags};
    int all_ok = 1;
    for (unsigned i = 0; i < count; i++) {
      AirCompileError *err = errors ? &errors[i] : NULL;
      AirRelocs *rel = relocs ? &relocs[i] : NULL;
      int ok;
      if(staged&&native[i].ready_cohort==1u&&!native[i].simd){
        if(err)*err=(AirCompileError){0};
        ok=compile_impl_prepare(target,fns[i],&codes[i],rel,err,1,1,0,native[i].cross,0,csr_flags,&ready);
        if(ok==2)continue;
        if(!ok){air_native_ready_flush(&ready);all_ok=0;}
        continue;
      }
      air_native_ready_flush(&ready);
      if (native[i].simd > 1u ||
          (native[i].simd && target != AIR_TARGET_X64_SYSV) ||
          (native[i].cross && target != AIR_TARGET_X64_SYSV &&
           target != AIR_TARGET_X64_WIN64))
        ok = air_compile_fail(err, "invalid native batch mode for target", 0);
      else if (native[i].simd)
        ok = air_compile_cross_simd_flags(fns[i],&codes[i],rel,err,native[i].cross,csr_flags);
      else {
        if(err)*err=(AirCompileError){0};
        ok = compile_impl_prepare(target,fns[i],&codes[i],rel,err,1,1,0,native[i].cross,0,csr_flags,NULL);
      }
      if (!ok) all_ok = 0;
    }
    air_native_ready_flush(&ready);
    return all_ok&&ready.all_ok;
  }
  const AirCoprocOps *cop = (count >= 2u) ? air_get_coproc_ops() : NULL;
  uint64_t (*slab)[4] = NULL;
  void *ssa_slab = NULL;
  air_batch_solve_ssa_coproc(cop, count, fns, &ssa_slab);

#if !defined(AIR_E2K_ONLY) || !AIR_E2K_ONLY
#if !defined(AIR_NO_S390X) || !AIR_NO_S390X
  /* Two-stage post-SSA/post-LICM/post-schedule batch pipeline on s390x so
   * E4=32 NNPA (and SIMT-1024 CUDA) solves exact scheduled AirAllocations
   * even when use_cfg_analysis=1! */
  if (cop && target == AIR_TARGET_S390X) {
    int can_2stage = 1;
    for (unsigned i = 0; i < count; i++) {
      const AirFunction *f = fns[i];
      if (!f || !compile_inputs_valid(f, &codes[i], relocs != NULL) ||
          f->loop_vectorize || f->enable_unroll || air_has_svec(f) ||
          (!f->skip_verify && !air_valid(f))) {
        can_2stage = 0;
        break;
      }
    }
    if (can_2stage) {
      AirAllocation *als = (AirAllocation *)calloc(count, sizeof *als);
      uint8_t *prep_ok = (uint8_t *)calloc(count, 1);
      AirFunction **pfns = (AirFunction **)calloc(count, sizeof *pfns);
      if (als && prep_ok && pfns) {
        int all_ok = 1;
        for (unsigned i = 0; i < count; i++) {
          if (errors) errors[i] = (AirCompileError){0};
          if (air_lower_integers_owned(target, fns[i]) &&
              air_s390x_prepare(fns[i], &als[i], errors ? &errors[i] : NULL)) {
            prep_ok[i] = 1;
            pfns[i] = fns[i];
          } else {
            all_ok = 0;
          }
        }
        air_batch_solve_coproc(cop, count, pfns, als, NULL, 1, &slab);
        for (unsigned i = 0; i < count; i++) {
          if (prep_ok[i]) {
            if (!air_codegen_s390x(fns[i], &als[i], &codes[i],
                                   relocs ? &relocs[i] : NULL,
                                   errors ? &errors[i] : NULL))
              all_ok = 0;
          }
          fns[i]->precomputed_interf = NULL;
          fns[i]->precomputed_interf_nv = 0;
          fns[i]->precomputed_ssa = NULL;
          fns[i]->precomputed_ssa_nb = 0;
          fns[i]->precomputed_ssa_nv = 0;
          air_release_allocation(&als[i]);
        }
        free(slab);
        free(ssa_slab);
        free(pfns);
        free(prep_ok);
        free(als);
        return all_ok;
      }
      free(pfns);
      free(prep_ok);
      free(als);
    }
  }
#endif
#endif

  air_batch_solve_coproc(cop, count, fns, NULL, NULL, 0, &slab);
  int all_ok = 1;
  for (unsigned i = 0; i < count; i++) {
    AirCompileError *err=errors?&errors[i]:NULL;
    if(err)*err=(AirCompileError){0};
    int ok=compile_impl_prepare(target,fns[i],&codes[i],relocs?&relocs[i]:NULL,
                                err,1,1,0,NULL,0,csr_flags,NULL);
    if (fns[i]) {
      fns[i]->precomputed_interf = NULL;
      fns[i]->precomputed_interf_nv = 0;
      fns[i]->precomputed_ssa = NULL;
      fns[i]->precomputed_ssa_nb = 0;
      fns[i]->precomputed_ssa_nv = 0;
    }
    if (!ok) all_ok = 0;
  }
  free(slab);
  free(ssa_slab);
  return all_ok;
}

void air_relocs_dispose(AirRelocs *relocs) {
  if (!relocs) return;
  free(relocs->items);
  *relocs = (AirRelocs){0};
}

void air_function_free(AirFunction *f) {
  if (!f) return;
  free(f->v);
  free(f->block);
  free(f->switches);
  free(f->switch_cases);
  free(f->vars);
  free(f->calls);
  free(f->call_args);
  if (f->asms) {
    for (unsigned i = 0; i < f->nasms; i++)
      free((void *)f->asms[i].bytes);
    free(f->asms);
  }
  free(f->param_f64);
  free(f->param_restrict);
  free((void *)f->param_stack);
  free(f->obj_facts);
  free(f->call_effects);
  free(f->edge_arg_off);
  free(f->edge_args);
  free(f->block_lines);
  free(f->accesses);
  memset(f, 0, sizeof *f);
}

static void *copy_array(const void *src, size_t count, size_t stride) {
  if (!count || !src || count > SIZE_MAX / stride) return NULL;
  size_t bytes = count * stride;
  void *p = malloc(bytes);
  if (p) memcpy(p, src, bytes);
  return p;
}

/* One owner for every cloned array and its failure cleanup.  Deferred clones
 * drop scoped callbacks/analysis; same-call clones retain live observers.
 * A new function owner cannot inherit a provider's generation-scoped rows,
 * even when its value and block counts happen to match. */
static int air_function_clone_owned(const AirFunction *src, AirFunction *dst,
                                    AirCloneLifetime lifetime) {
  if (!src || !dst || src == dst) return 0;
  AirFunction w = *src;
  w.v = NULL; w.vcap = 0;
  w.block = NULL; w.bcap = 0;
  w.switches = NULL; w.switchcap = 0;
  w.switch_cases = NULL; w.switch_casecap = 0;
  w.vars = NULL; w.varcap = 0;
  w.calls = NULL; w.callcap = 0;
  w.call_args = NULL; w.call_argcap = 0;
  w.asms = NULL; w.asmcap = 0;
  w.param_f64 = NULL; w.param_cap = 0;
  w.param_restrict = NULL;
  w.param_stack = NULL;
  w.obj_facts = NULL; w.obj_fact_cap = 0;
  w.call_effects = NULL; w.call_effect_cap = 0;
  w.edge_arg_off = NULL; w.edge_args = NULL;
  w.edge_cap = 0; w.edge_arg_cap = 0;
  w.block_lines = NULL; w.block_line_cap = 0;
  w.accesses = NULL; w.access_cap = 0;
  w.precomputed_interf = NULL; w.precomputed_interf_nv = 0;
  w.precomputed_ssa = NULL; w.precomputed_ssa_nb = 0; w.precomputed_ssa_nv = 0;
  if (lifetime == AIR_CLONE_DEFERRED) {
    /* Non-owning frontend callbacks, stats, and PGO pointers must not outlive
     * the initial compilation frame across deferred Tier 1 / Tier 2 compiles. */
    w.x64_opt_stats = NULL;
    /* A deferred compilation has a new code address, not the C ELF entry. */
    w.x64_opt_flags &= ~(uint32_t)(AIR_OPT_FEATURES | AIR_X64_OPT_ICACHE_ELF_ENTRY | AIR_X64_OPT_ICACHE_SELECTIVE16 | AIR_X64_OPT_ICACHE_COLD16 | AIR_X64_OPT_ICACHE_SWITCH | AIR_X64_OPT_LABEL_SCHED | AIR_X64_OPT_LABEL_COMBINE | AIR_OPT_CROSS_SNAPSHOTS);
    w.x64_icache_entry_align = 0;
    w.features=(AirFeatures){0};
    w.source_hints=NULL; /* borrowed only during synchronous native compilation */
    w.x64_icache_tuning=(AirX64IcacheTuning){0};
    w.c_void_result=0;
    w.c_fp_literals=0;
    w.x64_cfi = NULL;
    w.x64_cfi_context = NULL;
    w.x64_debug = NULL;
    w.x64_debug_context = NULL;
    w.x64_place_raw = NULL;
    w.x64_place_raw_context = NULL;
    w.e2k_stats = NULL;
    w.e2k_blocks = NULL;
    w.block_counts = NULL;
    w.branch_prob = NULL;
    /* Certificate storage is caller-owned host memory that RISC scheduling
     * dereferences; a deferred Tier-1/Tier-2 compile must not reach it after
     * the frontend context is gone.  (bc_base/bc_span/bc_shadow/bc_fail_fn are
     * guest addresses embedded in generated code, not host pointers, so they
     * are copied and remain the caller's responsibility.) */
    w.cir_hazard_certs = NULL;
    w.ncir_hazard_certs = 0;
    /* abi_profile is intentionally retained, unlike the borrowed pointers
     * above: it is explicit calling-convention state (argument registers and
     * stack slots) that tier installs/snapshots and link-index clones rely on,
     * and it takes precedence over the TLS and target-native ABI defaults. */
  }

#define AIR_CLONE_ARRAY(field, count, cap) do { \
  if (w.count) { \
    w.field = copy_array(src->field, w.count, sizeof *w.field); \
    if (!w.field) goto fail; \
    w.cap = w.count; \
  } \
} while (0)
  AIR_CLONE_ARRAY(v, nv, vcap);
  AIR_CLONE_ARRAY(block, nb, bcap);
  AIR_CLONE_ARRAY(switches, nswitches, switchcap);
  AIR_CLONE_ARRAY(switch_cases, nswitch_cases, switch_casecap);
  AIR_CLONE_ARRAY(vars, nvars, varcap);
  AIR_CLONE_ARRAY(calls, ncalls, callcap);
  AIR_CLONE_ARRAY(call_args, ncall_args, call_argcap);
  AIR_CLONE_ARRAY(asms, nasms, asmcap);
  if (w.asms) {
    /* Clear each descriptor before any byte copy can fail. */
    for (unsigned i = 0; i < w.nasms; i++) w.asms[i].bytes = NULL;
    for (unsigned i = 0; i < w.nasms; i++) {
      if (!src->asms[i].len) continue;
      w.asms[i].bytes = copy_array(src->asms[i].bytes, src->asms[i].len, 1);
      if (!w.asms[i].bytes) goto fail;
    }
  }
  if (src->param_f64) AIR_CLONE_ARRAY(param_f64, argc, param_cap);
  if (w.argc && src->param_restrict) {
    w.param_restrict = copy_array(src->param_restrict, w.argc, sizeof *w.param_restrict);
    if (!w.param_restrict) goto fail;
  }
  if (w.argc && src->param_stack) {
    w.param_stack = copy_array(src->param_stack, w.argc, sizeof *w.param_stack);
    if (!w.param_stack) goto fail;
  }
  if (!src->obj_facts) w.nobj_facts = 0;
  if (!src->call_effects) w.ncall_effects = 0;
  AIR_CLONE_ARRAY(obj_facts, nobj_facts, obj_fact_cap);
  AIR_CLONE_ARRAY(call_effects, ncall_effects, call_effect_cap);
  if (src->nedges && src->edge_arg_off) {
    w.edge_arg_off = copy_array(src->edge_arg_off, (size_t)src->nedges + 1u, sizeof *w.edge_arg_off);
    if (!w.edge_arg_off) goto fail;
    w.edge_cap = src->nedges + 1u;
  } else {
    w.nedges = 0;
  }
  if (src->nedge_args && src->edge_args) {
    w.edge_args = copy_array(src->edge_args, src->nedge_args, sizeof *w.edge_args);
    if (!w.edge_args) goto fail;
    w.edge_arg_cap = src->nedge_args;
  } else {
    w.nedge_args = 0;
  }
  if (src->block_lines && src->nb) {
    w.block_lines = copy_array(src->block_lines, src->nb, sizeof *w.block_lines);
    if (!w.block_lines) goto fail;
    w.block_line_cap = src->nb;
  }
  if (src->naccesses && src->accesses) {
    w.accesses = copy_array(src->accesses, (size_t)src->naccesses + 1u, sizeof *w.accesses);
    if (!w.accesses) goto fail;
    w.access_cap = src->naccesses + 1u;
  } else {
    w.naccesses = 0;
  }
#undef AIR_CLONE_ARRAY
  *dst = w;
  return 1;
fail:
  air_function_free(&w);
  *dst = (AirFunction){0};
  return 0;
}

int air_function_clone(const AirFunction *src, AirFunction *dst) {
  return air_function_clone_owned(src, dst, AIR_CLONE_DEFERRED);
}

int air_compile_copy(AirTarget target, const AirFunction *f, AirMachineCode *out) {
  if (!compile_inputs_valid(f, out, 0) || (!f->skip_verify && !air_valid(f))) return 0;
  AirFunction w;
  if (!air_function_clone_owned(f, &w, AIR_CLONE_SYNC)) return 0;
  int ok = air_compile(target, &w, out);
  air_function_free(&w);
  return ok;
}

void air_machine_code_dispose(AirMachineCode *out) {
  if (!out) return;
  free(out->bytes);
  *out = (AirMachineCode){0};
}

/* An observer is scoped to one synchronous compile, not retained on the IR.
 * The matching stats pointer follows AIR-owned IR clones. Saving the previous
 * observer also permits nested compilations in the callback. */
#include "air/x64_observe.h"
typedef struct { AirX64OptStats *owner; AirX64LayoutObserver fn; void *ctx; } LayoutObserver;
static _Thread_local LayoutObserver current_layout_observer;
void air_x64_notify_layout(const AirFunction *f, const AirAllocation *a, int32_t var_base,
    const unsigned *blocks, const unsigned *terms, const uint8_t *code, size_t size) {
  LayoutObserver current=current_layout_observer;
  if (current.fn && current.owner==f->x64_opt_stats) {
    current_layout_observer=(LayoutObserver){0};
    current.fn(current.ctx,f,a,var_base,blocks,terms,code,size);
    current_layout_observer=current;
  }
}
int air_compile_x64_observed(AirTarget target, AirFunction *f, AirMachineCode *code,
    AirRelocs *relocs, AirCompileError *error, AirX64LayoutObserver observer, void *ctx) {
  if (!f || !observer || (target!=AIR_TARGET_X64_SYSV && target!=AIR_TARGET_X64_WIN64))
    return air_compile_fail(error, "x64 layout observer requires an x64 target, function and observer", 0);
  AirX64OptStats *saved=f->x64_opt_stats;
  AirX64OptStats temporary={0};
  if (!saved) f->x64_opt_stats=&temporary;
  LayoutObserver previous=current_layout_observer;
  current_layout_observer=(LayoutObserver){f->x64_opt_stats,observer,ctx};
  int ok=air_compile_detailed(target,f,code,relocs,error);
  current_layout_observer=previous;
  f->x64_opt_stats=saved;
  return ok;
}

/* Private allocated-codegen entry used by tier.c. Do not rerun optimizers
 * while collecting the exact generation's offsets. */
int air_x64_emit_observed(AirTarget target, AirFunction *f, AirAllocation *a,
    AirMachineCode *code, AirRelocs *relocs, AirCompileError *error,
    AirX64LayoutObserver observer, void *ctx) {
#if !defined(AIR_E2K_ONLY) || !AIR_E2K_ONLY
  AirX64OptStats *saved=f->x64_opt_stats;
  AirX64OptStats temporary={0};
  if (!saved) f->x64_opt_stats=&temporary;
  LayoutObserver previous=current_layout_observer;
  current_layout_observer=(LayoutObserver){f->x64_opt_stats,observer,ctx};
  int ok = 0;
#if !defined(AIR_NO_X64_SYSV) || !AIR_NO_X64_SYSV
  if (target == AIR_TARGET_X64_SYSV)
    ok = air_codegen_x64_sysv(f,a,code,relocs,error);
#endif
#if !defined(AIR_NO_X64_WIN64) || !AIR_NO_X64_WIN64
  if (target == AIR_TARGET_X64_WIN64)
    ok = air_codegen_x64_win64(f,a,code,relocs,error);
#endif
  current_layout_observer=previous;
  f->x64_opt_stats=saved;
  return ok;
#else
  (void)target; (void)f; (void)a; (void)code; (void)relocs;
  (void)error; (void)observer; (void)ctx;
  return 0;
#endif
}
