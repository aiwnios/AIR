#include "private.h"
#include "air/block_licm.h"
#include "air/block_sched.h"
#include "air/block_ssa.h"
#include "air/s390x_layout.h"
#include "air/cfg_loop_idiom.h"

int air_codegen_s390x(AirFunction *f, AirAllocation *a, AirMachineCode *out,
                      AirRelocs *relocs, AirCompileError *error) {
  AirS390xOffsets off = {0};
  AirS390xCode code = {0};
  const char *reason = NULL;
  int ok = s390x_generate_mode(f, a, &off, &code, &reason, 1, 0) &&
           air_begin_relocs(relocs, f, off.nblob_refs);
  if (ok && relocs) {
    for (unsigned i = 0; i < off.nblob_refs; i++) {
      const AirS390xBlobRef *r = &off.blob_refs[i];
      relocs->items[relocs->count++] = (AirReloc){
        r->plt ? AIR_RELOC_S390X_PLT : AIR_RELOC_S390X_REL,
        r->site, (unsigned)r->data_idx, r->extra, 6
      };
    }
  }
  free(off.value);
  free(off.end);
  free(off.block);
  free(off.blob_refs);
  free(off.labels);
  if (!ok) {
    free(code.bytes);
    return air_compile_fail(
        error, reason ? reason : "s390x code generation or relocation failed",
        code.rejected_line);
  }
  *out = (AirMachineCode){code.bytes, code.len};
  return 1;
}

int air_s390x_prepare(AirFunction *f, AirAllocation *a, AirCompileError *error) {
  AirSchedMode sched_mode = air_native_sched_mode(f, AIR_TARGET_S390X);
  if (air_rewrite_loop_idioms(f)) {
    f->precomputed_interf = NULL;
    f->precomputed_interf_nv = 0;
  }
  AirSchedTarget tgt = air_sched_target_default(AIR_TARGET_S390X);
  tgt.hazard_certs = f->cir_hazard_certs;
  tgt.nhazard_certs = f->ncir_hazard_certs;
  int ok = air_optimize(f, a);
  if (ok && !f->nasms && !f->has_setjmp) {
    AirSsaStats ssa = air_global_ssa_policy(f, a, 0);
    if (ssa.folds || ssa.dead) {
      f->precomputed_interf = NULL;
      f->precomputed_interf_nv = 0;
      ok = air_optimize(f, a);
    }
    if (ok && f->use_cfg_analysis) {
      for (unsigned round = 0; ok && round < 2 && air_licm(f, a, 1); round++) {
        f->precomputed_interf = NULL;
        f->precomputed_interf_nv = 0;
        ok = air_optimize(f, a);
      }
    }
  }
  if (ok) ok = air_schedule_with_target(f, a, &tgt, sched_mode, NULL);
  if (!ok) air_compile_fail(error, "s390x optimization or scheduling failed", 0);
  return ok;
}

int air_compile_s390x(AirFunction *f, AirMachineCode *out, AirRelocs *relocs,
                      AirCompileError *error) {
  AirAllocation a = {0};
  int ok = air_s390x_prepare(f, &a, error) &&
           air_codegen_s390x(f, &a, out, relocs, error);
  air_release_allocation(&a);
  return ok;
}
