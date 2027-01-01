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
#include "air/block_licm.h"
#include "air/block_loop_unswitch.h"
#include "air/block_iv_sr.h"
#include "air/block_tco.h"
#include "cfg_slot_branches.inc"
#if !AIR_X64_WIN64
#  include "air/block_unroll.h"
#endif

#include "arch/x86_64/driver/allocated_codegen.inc"

int AIR_X64_CODEGEN(AirFunction *f, AirAllocation *a, AirMachineCode *out,
                    AirRelocs *relocs, AirCompileError *error) {
  return x64_codegen_assigned(f, a, out, relocs, error, NULL, 0, NULL);
}

#include "arch/x86_64/driver/cross_trial.inc"

#define X64_INTERNAL_VALID(fn) ((fn)->skip_verify || air_valid(fn))

#include "arch/x86_64/driver/schedule_trial.inc"
#include "arch/x86_64/driver/opt_pipeline.inc"

static int x64_entry_impl(AirFunction *f, AirMachineCode *out, AirRelocs *relocs,
                          AirCompileError *error, AirCrossRequest *cross, int simd) {
  int skip_legacy_ssa = 0;
  if (!simd && f->is_aot && x64_validate_fn(f, error)) {
    (void)air_rewrite_loop_idioms(f);
    AirPassState pre_ps;
    air_pass_state_init(&pre_ps, f);
    AirSsaOptConfig cfg = air_ssa_opt_config_default();
    const char *spl_trial = getenv("AIR_SSA_SPL_MEM_PRE_TRIAL");
    cfg.enable_spl_mem_pre = spl_trial && !strcmp(spl_trial, "1") &&
        !(f->x64_opt_flags & AIR_X64_OPT_NO_CFG_CLEANUP);
#if !AIR_X64_WIN64
    const char *lc_trial = getenv("AIR_SSA_FRAME_LOOP_CELLS_TRIAL");
    /* Only the marked native C O3/aggressive route defaults on.
       A literal 0 vetoes it; the original explicit trial remains available. */
    int lc_enabled = lc_trial ? !strcmp(lc_trial,"1") :
    f->heavy_opt && (f->x64_opt_flags&AIR_OPT_FEATURES);
    cfg.enable_frame_loop_cells = lc_enabled && cross
        && cross->native_scalar_residency &&
    !f->x64_cfi && !f->x64_place_raw;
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
          if (op == AIR_LOAD || op == AIR_STORE) {
            worth = 1;
            break;
          }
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
                  .bits = (vt == AIR_BOOL) ? 1u : (vt == AIR_I32
                      || vt == AIR_U32) ? 32u : 64u,
                  .is_unsigned = (vt == AIR_U64 || vt == AIR_U32
                      || vt == AIR_BOOL) ? 1u : 0u
                };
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
