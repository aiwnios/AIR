#include "private.h"
#include <stdio.h>
#include "air/block_sched.h"
#include "air/block_cross_ssa.h"
#include "air/block_loop_info.h"
#include "air/block_licm.h"
#include "air/block_loop_unswitch.h"
#include "air/block_iv_sr.h"
#include "air/block_ssa_opt.h"
#include "air/pass_state.h"
#include "air/risc64_layout.h"
#include "cfg_slot_branches.inc"

static int risc_codegen_mode(int rv, AirFunction *f, AirAllocation *a, AirMachineCode *out,
                             AirRelocs *relocs, AirCompileError *error, int cross) {
  AirOffsets off = {0};
  AirRiscCode code = {.rv = rv};
  const char *reason = NULL;
  int ok = risc_generate_trial(f, a, &off, &code, &reason, 1, 0, cross) &&
           air_begin_relocs(relocs,f,off.nblob_refs);
  if (ok && relocs) {
    for (unsigned i=0;i<off.nblob_refs;i++) {
      const AirRiscBlobRef *r = &off.blob_refs[i];
      relocs->items[relocs->count++] = (AirReloc){
        rv ? AIR_RELOC_RV64_REL : AIR_RELOC_AARCH64_REL,r->site,(unsigned)r->data_idx,r->extra,0};
    }
  }
  free(off.value);
  free(off.end);
  free(off.block);
  free(off.blob_refs);
  free(off.labels);
  if (!ok) {
    free(code.bytes);
    return air_compile_fail(error,reason ? reason : "RISC code generation or relocation failed",
                            code.rejected_line);
  }
  *out = (AirMachineCode){code.bytes, code.len};
  return 1;
}

int air_codegen_risc(int rv, AirFunction *f, AirAllocation *a, AirMachineCode *out,
                     AirRelocs *relocs, AirCompileError *error) {
  return risc_codegen_mode(rv, f, a, out, relocs, error, 0);
}

/* AirCross operates on the scheduled private slots. Its edge adapter reads
 * every input before writing any phi destination. The RISC graph then colors
 * the resulting SSA locations together, with block-local snapshots handled
 * by the ordinary temporaries and spill allocator. Keep the emitted baseline
 * and its relocations intact until the entire candidate has succeeded. */
static void risc_cross_try_mode(int rv, const AirFunction *f, const AirAllocation *base,
                                AirMachineCode *out, AirRelocs *relocs, int force,
                                AirPassState *ps,AirCsrRequestFlags csr_flags) {
  if (!f->nvars || f->nb < 2 || f->nb > 2048 || f->nvars > 1024)
    return;
  if (!force && (!f->is_aot || !air_native_cross_enabled(f,AIR_OPT_FEATURE_CROSS_SSA,"AIR_CROSS_SSA") ||
                 !air_native_cross_enabled(f,AIR_OPT_FEATURE_CROSS_ALLOC,"AIR_CROSS_SSA_ALLOC")))
    return;
  int simd = 0;
  for (unsigned i = 0; i < f->nvars; ++i) {
    const AirVar *v = f->vars + i;
    if (v->type == AIR_SVEC) {
      if (rv || v->vec_bytes != 16) return;
      simd = 1;
    } else if (v->type != AIR_U64 && v->type != AIR_I64 &&
               v->type != AIR_U32 && v->type != AIR_I32 &&
               v->type != AIR_F64 && v->type != AIR_BOOL) return;
  }
  if (simd && !force && !air_native_cross_enabled(f,AIR_OPT_FEATURE_CROSS_SIMD,"AIR_CROSS_SSA_SIMD")) return;
  for (unsigned i = 0; i < f->nv; ++i) {
    const AirValue *v = f->v + i;
    if (v->type == AIR_SVEC && (!simd || v->vec_bytes != 16)) return;
    if (v->op == AIR_V128_LOAD && v->aux) return;
    if (v->op == AIR_VGET || v->op == AIR_VSET) {
      if (v->aux || v->symbol_kind || v->type != f->vars[v->imm].type) return;
      /* Mixed signed/unsigned word stores may survive legalization. Keep
       * that slot opaque in AirCross and retain its original writes. */
      if (v->op == AIR_VSET && f->v[v->a].type != v->type &&
          !(air_int_width(f->v[v->a].type) == air_int_width(v->type) &&
            (air_int_width(v->type) == 64 || air_int_width(v->type) == 32)))
        return;
    }
  }

  AirCrossRequest request = {.allocate = 1};
  AirCross x = {0};
  AirCrossLower l = {.reuse_snapshots = air_cross_snapshot_enabled(f)};
  AirAllocation a = {0};
  AirMachineCode code = {0};
  AirRelocs refs = {0};
  /* The scheduler already consumed these block-indexed certificates.
   * Edge splitting invalidates their indices. No trial pass reschedules
   * instructions or borrows the certificates from the caller. */
  AirFunction scheduled = *f;
  scheduled.cir_hazard_certs = NULL;
  scheduled.ncir_hazard_certs = 0;
  int borrowed_graph = 0;
  if (ps && ps->f == f && !air_flow_sparse_dispatch(&scheduled) &&
      air_flow_safe(&scheduled) && !scheduled.nasms &&
      (!simd || air_cross_vectors(&scheduled))) {
    int direct = 1;
    for (unsigned i = 0; i < scheduled.nv; ++i)
      if (scheduled.v[i].op == AIR_LADDR || scheduled.v[i].op == AIR_RAW_ASM) {
        direct = 0;
        break;
      }
    if (direct) {
      AirFlow *pg = air_ps_flow_mode(ps, 1);
      if (pg && pg->idom) {
        x.graph = *pg;
        borrowed_graph = 1;
      }
    }
  }
  if (!air_cross_build_slots_flags(&x,&scheduled,&request,simd,1,csr_flags)) goto done;
  if (!air_cross_lower(&x, &l) || !l.out.nvars || l.out.nvars > 1024 ||
      l.out.nb > 2048 || !air_reserve_values(&l.out, &a)) goto done;
  for (unsigned b = 0; b < l.out.nb; ++b)
    air_liveness_block(&l.out, &a, l.out.block + b);
  if (!risc_codegen_mode(rv, &l.out, &a, &code, relocs ? &refs : NULL, NULL, 1)) goto done;
  unsigned gp = 0, fp = 0, neon = 0, phis = 0, spilled = 0;
  for (unsigned i = 1; i <= x.max_id; ++i) {
    const AirCrossValue *d = x.value + i;
    if (!d->home) continue;
    if (a.var_reg[d->home - 1] < 0) { ++spilled; continue; }
    if (d->type == AIR_SVEC) ++neon;
    else if (d->type == AIR_F64) ++fp;
    else ++gp;
    phis += !!d->phi;
  }
  unsigned before = base->slots + base->var_slots, after = a.slots + a.var_slots;
  if (l.snapshots && getenv("AIR_CROSS_SSA_TRACE"))
    fprintf(stderr, "cross-snapshot %s blocks=%u reads=%u reused=%u values=%u->%u\n",
            rv ? "rv64" : "a64", f->nb, l.snapshot_reads, l.snapshot_reuses, f->nv, l.out.nv);
  /* Account for actual edge code, saves and spills. Require a strict
   * improvement in one measure without growing the other. */
  if ((!gp && !fp && !neon) || code.size > out->size || after > before ||
      (code.size == out->size && after == before)) goto done;
  if (getenv("AIR_CROSS_SSA_TRACE"))
    fprintf(stderr, "cross-%s blocks=%u phis=%u resident_phis=%u splits=%u gp=%u fp=%u neon=%u "
                    "spilled=%u slots=%u->%u bytes=%zu->%zu\n",
            rv ? "rv64" : "a64", f->nb, request.phis, phis, request.splits, gp, fp, neon, spilled,
            before, after, (size_t)out->size, (size_t)code.size);
  air_machine_code_dispose(out);
  *out = code;
  code = (AirMachineCode){0};
  if (relocs) {
    air_relocs_dispose(relocs);
    *relocs = refs;
    refs = (AirRelocs){0};
  }
done:
  air_machine_code_dispose(&code);
  air_relocs_dispose(&refs);
  air_release_allocation(&a);
  air_cross_dispose(&l);
  if (borrowed_graph) {
    if (x.graph.queued) memset(x.graph.queued, 0, x.graph.n);
    x.graph = (AirFlow){0};
  }
  air_cross_free(&x);
}

static void risc_cross_try(int rv, const AirFunction *f, const AirAllocation *base,
                           AirMachineCode *out, AirRelocs *relocs, AirPassState *ps,AirCsrRequestFlags csr_flags) {
  risc_cross_try_mode(rv, f, base, out, relocs, 0, ps,csr_flags);
}

/* AirLoopInfo-backed LICM for AArch64 and RV64 (scales beyond 64 blocks).
 * Walks natural loops innermost-to-outermost and hoists pure loop-invariant
 * expressions out of loop headers into dedicated preheaders. */
static unsigned risc_licm_pass(AirFunction *f, AirAllocation *a) {
  if (!f || !f->vcap || !f->bcap || !f->varcap || f->nb < 2 || !f->nvars ||
      f->nasms || f->has_setjmp || f->nv > 8192u || f->nb > 2048u)
    return 0;
  for (unsigned k = 0; k < f->nb; k++)
    if (f->block[k].exit == AIR_JMPI) return 0;

  unsigned hoisted = 0;
  for (unsigned round = 0; round < 4; round++) {
    AirFlow g = {0};
    AirLoopInfo li = {0};
    if (!air_flow_build(f, &g, NULL, 0) || !air_flow_index(&g) ||
        !air_loop_info_build(f, &g, &li) || !li.nloops) {
      air_loop_info_free(&li);
      air_flow_free(&g);
      break;
    }
    unsigned char *stable = (unsigned char *)malloc(f->nvars);
    int did = 0;
    if (stable) {
      for (uint32_t lidx = li.nloops; lidx-- > 0 && !did;) {
        const AirLoop *lp = &li.loops[lidx];
        AirBlockId pre = lp->preheader;
        if (lp->irreducible || pre == AIR_FLOW_NONE || pre >= f->nb ||
            !lp->preheader_dedicated || pre == lp->header)
          continue;
        const AirBlock *pb = &f->block[pre];
        if (pb->exit != AIR_NEXT && pb->exit != AIR_JMP) continue;
        memset(stable, 1, f->nvars);
        const AirBlockId *lblocks = li.blocks + lp->block_off;
        for (uint32_t j = 0; j < lp->block_cnt; j++) {
          const AirBlock *lb = &f->block[lblocks[j]];
          for (unsigned i = lb->start; i < lb->end; i++) {
            if (a->last[i] && f->v[i].op == AIR_VSET && f->v[i].imm < f->nvars)
              stable[f->v[i].imm] = 0;
          }
        }
        /* Header executes unconditionally on every loop entry: hoisting pure
         * invariant expressions from header to dedicated preheader is exact. */
        const AirBlock *hb = &f->block[lp->header];
        for (unsigned i = hb->end; i-- > hb->start;) {
          if (!a->last[i] || air_licm_cost(f, &f->v[i], 1) <= 0 ||
              air_is_float_type(f->v[i].type))
            continue;
          AirLicmExpr e = {
            .f = f, .stable_var = stable, .start = hb->start, .level = 1, .budget = 32
          };
          if (air_licm_collect(&e, i) && e.reads && e.cost >= 2) {
            AirBlockStore bs;
            unsigned orig_nvars = f->nvars;
            if (air_bstore_from_fn(&bs, f)) {
              if (air_licm_rewrite_bs(&bs, f, pre, lp->header, &e) &&
                  air_bstore_commit_to_fn(&bs, f)) {
                did = 1;
                hoisted++;
              } else {
                f->nvars = orig_nvars;
              }
              air_bstore_free(&bs);
            }
            if (did) break;
          }
        }
      }
      free(stable);
    }
    air_loop_info_free(&li);
    air_flow_free(&g);
    if (!did) break;
    if (!air_optimize(f, a)) break;
  }
  return hoisted;
}

int air_codegen_risc_cross(AirFunction *f, AirAllocation *a, AirMachineCode *out,
                           AirRelocs *relocs, AirCompileError *error) {
  /* Tier-2/3 SSA/LICM rewrites can replace dead vector/FP ops with AIR_NOP
   * while leaving stale result types; canonicalize on this private tier copy
   * so risc_cross_try_mode validates cleanly (matching x64_entry_impl). */
  for (unsigned i = 0; i < f->nv; ++i)
    if (f->v[i].op == AIR_NOP)
      air_make_nop(&f->v[i]);
  int ok = air_codegen_risc(0, f, a, out, relocs, error);
  if (ok) risc_cross_try_mode(0, f, a, out, relocs, 1, NULL,air_csr_request_flags());
  return ok;
}

int air_compile_risc(int rv, AirFunction *f, AirMachineCode *out, AirRelocs *relocs, AirCompileError *error,AirCsrRequestFlags csr_flags) {
  (void)air_rewrite_loop_idioms(f);
  AirFunction canon_fn = {0};
  int have_canon = 0;
  if (f->is_aot) {
    AirSsaOptConfig cfg = air_ssa_opt_config_default();
    if (air_ssa_run_canonical_mapped_flags(f,&cfg,NULL,NULL,&canon_fn,NULL,NULL,NULL,csr_flags)) {
      f = &canon_fn;
      have_canon = 1;
    }
  }
  AirAllocation a = {0};
  AirPassState ps;
  air_pass_state_init(&ps, f);
  AirTarget sched_target = rv ? AIR_TARGET_RV64 : AIR_TARGET_AARCH64;
  AirSchedMode sched_mode = air_native_sched_mode(f, sched_target);
  int ok = air_optimize(f, &a);
  if (ok && f->is_aot && (f->heavy_opt || (f->x64_opt_flags & AIR_X64_OPT_VIRTUAL_SSA)) &&
      f->nvars && !f->nasms && !f->has_setjmp) {
    AirSsaStats ssa = air_global_ssa_policy(f, &a, 0);
    if (ssa.folds || ssa.dead) {
      ok = air_optimize(f, &a);
      air_pass_invalidate(&ps, AIR_MUT_CFG);
    }
  }
  if (ok && f->is_aot && (f->heavy_opt || (f->x64_opt_flags & AIR_X64_OPT_VIRTUAL_LICM))) {
    if (risc_licm_pass(f, &a))
      air_pass_invalidate(&ps, AIR_MUT_CFG);
  }
  if (ok) {
    unsigned nb_pre = f->nb, nv_pre = f->nv;
    air_rewrite_slot_branches(f, &a);
    if (f->nb != nb_pre || f->nv != nv_pre) air_pass_invalidate(&ps, AIR_MUT_CFG);
  }
  /* Same as x64: slot-branch rewriting can strand blocks after the shared
   * optimizer's cleanup, so drop them before scheduling and emission. */
  if (ok && air_remove_unreachable_blocks(f, &a))
    air_pass_invalidate(&ps, AIR_MUT_CFG);
  AirFunction loop_copy = {0};
  int loop_copied = 0;
  if (ok && f->is_aot && !f->x64_debug && !f->x64_cfi &&
      !f->block_counts && !f->branch_prob && !f->cir_hazard_certs) {
    int has_back = 0;
    for (unsigned k = 0; k < f->nb; ++k)
      if (air_block_has_backedge(&f->block[k], k)) { has_back = 1; break; }
    if (has_back && air_loop_opt_copy_begin(f, &loop_copy)) {
      int lc_changed = 0;
      if (air_loop_unswitch(&loop_copy, NULL)) {
        lc_changed = 1;
        ok = (loop_copy.skip_verify || air_valid(&loop_copy)) &&
             air_optimize(&loop_copy, &a);
        if (ok) (void)air_remove_unreachable_blocks(&loop_copy, &a);
      }
      if (ok && air_iv_sr(&loop_copy, NULL)) {
        lc_changed = 1;
        ok = (loop_copy.skip_verify || air_valid(&loop_copy)) &&
             air_optimize(&loop_copy, &a);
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
  AirSchedTarget tgt = air_sched_target_default(sched_target);
  tgt.hazard_certs = f->cir_hazard_certs;
  tgt.nhazard_certs = f->ncir_hazard_certs;
  tgt.pass_state = &ps;
  /* Read once per process: this runs for every RISC compile. */
  static int cir_trace = -1;
  int trace = __atomic_load_n(&cir_trace, __ATOMIC_RELAXED);
  if (trace < 0) {
    trace = getenv("AIR_SHARED_CIR_TRACE") != NULL;
    __atomic_store_n(&cir_trace, trace, __ATOMIC_RELAXED);
  }
  AirSchedStats stats = {0};
  ok = ok && air_schedule_with_target(f, &a, &tgt, sched_mode,
                                      trace ? &stats : NULL);
  if (trace)
    fprintf(stderr, "risc-sched: cert_edges_skipped=%u blocks=%u reordered=%u\n",
            stats.cert_edges_skipped, stats.blocks_scheduled, stats.blocks_reordered);
  if (ok) ok = air_codegen_risc(rv, f, &a, out, relocs, error);
  else air_compile_fail(error, "RISC optimization or scheduling failed", 0);
  if (ok) risc_cross_try(rv, f, &a, out, relocs, &ps,csr_flags);
  air_ps_trace_summary(&ps, "risc");
  air_pass_state_dispose(&ps);
  if (loop_copied) air_loop_opt_copy_end(&loop_copy);
  air_release_allocation(&a);
  if (have_canon) air_ssa_destroy_free(&canon_fn);
  return ok;
}
