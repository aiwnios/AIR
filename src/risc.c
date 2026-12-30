#include "private.h"
#include <stdio.h>
#include "air/block_sched.h"
#include "air/block_cross_ssa.h"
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
static void arm_cross_try_mode(const AirFunction *f, const AirAllocation *base,
                               AirMachineCode *out, AirRelocs *relocs, int force) {
  if (!f->nvars || f->nb < 2 || f->nb > 512 || f->nvars > 256)
    return;
  if (!force && (!f->is_aot || !air_native_cross_enabled(f,AIR_OPT_FEATURE_CROSS_SSA,"AIR_CROSS_SSA") ||
                 !air_native_cross_enabled(f,AIR_OPT_FEATURE_CROSS_ALLOC,"AIR_CROSS_SSA_ALLOC")))
    return;
  int simd = 0;
  for (unsigned i = 0; i < f->nvars; ++i) {
    const AirVar *v = f->vars + i;
    if (v->type == AIR_SVEC) {
      if (v->vec_bytes != 16) return;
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
  if (!air_cross_build_slots(&x, &scheduled, &request, simd, 1)) goto done;
  if (!air_cross_lower(&x, &l) || !l.out.nvars || l.out.nvars > 256 ||
      l.out.nb > 512 || !air_reserve_values(&l.out, &a)) goto done;
  for (unsigned b = 0; b < l.out.nb; ++b)
    air_liveness_block(&l.out, &a, l.out.block + b);
  if (!risc_codegen_mode(0, &l.out, &a, &code, relocs ? &refs : NULL, NULL, 1)) goto done;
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
    fprintf(stderr, "cross-snapshot a64 blocks=%u reads=%u reused=%u values=%u->%u\n",
            f->nb, l.snapshot_reads, l.snapshot_reuses, f->nv, l.out.nv);
  /* Account for actual edge code, saves and spills. Require a strict
   * improvement in one measure without growing the other. */
  if ((!gp && !fp && !neon) || code.size > out->size || after > before ||
      (code.size == out->size && after == before)) goto done;
  if (getenv("AIR_CROSS_SSA_TRACE"))
    fprintf(stderr, "cross-a64 blocks=%u phis=%u resident_phis=%u splits=%u gp=%u fp=%u neon=%u "
                    "spilled=%u slots=%u->%u bytes=%zu->%zu\n",
            f->nb, request.phis, phis, request.splits, gp, fp, neon, spilled,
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
  air_cross_free(&x);
}

static void arm_cross_try(const AirFunction *f, const AirAllocation *base,
                          AirMachineCode *out, AirRelocs *relocs) {
  arm_cross_try_mode(f, base, out, relocs, 0);
}

int air_codegen_risc_cross(AirFunction *f, AirAllocation *a, AirMachineCode *out,
                           AirRelocs *relocs, AirCompileError *error) {
  /* Tier-2/3 SSA/LICM rewrites can replace dead vector/FP ops with AIR_NOP
   * while leaving stale result types; canonicalize on this private tier copy
   * so arm_cross_try_mode validates cleanly (matching x64_entry_impl). */
  for (unsigned i = 0; i < f->nv; ++i)
    if (f->v[i].op == AIR_NOP)
      air_make_nop(&f->v[i]);
  int ok = air_codegen_risc(0, f, a, out, relocs, error);
  if (ok) arm_cross_try_mode(f, a, out, relocs, 1);
  return ok;
}

int air_compile_risc(int rv, AirFunction *f, AirMachineCode *out, AirRelocs *relocs, AirCompileError *error) {
  AirAllocation a = {0};
  AirTarget sched_target = rv ? AIR_TARGET_RV64 : AIR_TARGET_AARCH64;
  AirSchedMode sched_mode = air_native_sched_mode(f, sched_target);
  (void)air_rewrite_loop_idioms(f);
  int ok = air_optimize(f, &a);
  if (ok) air_rewrite_slot_branches(f, &a);
  /* Same as x64: slot-branch rewriting can strand blocks after the shared
   * optimizer's cleanup, so drop them before scheduling and emission. */
  if (ok) (void)air_remove_unreachable_blocks(f, &a);
  AirSchedTarget tgt = air_sched_target_default(sched_target);
  tgt.hazard_certs = f->cir_hazard_certs;
  tgt.nhazard_certs = f->ncir_hazard_certs;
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
  if (ok && !rv) arm_cross_try(f, &a, out, relocs);
  air_release_allocation(&a);
  return ok;
}
