#include "private.h"
#include <stdio.h>
#include "air/block_sched.h"
#include "air/risc64_layout.h"
#include "cfg_slot_branches.inc"

int air_codegen_risc(int rv, AirFunction *f, AirAllocation *a, AirMachineCode *out, AirRelocs *relocs, AirCompileError *error) {
  AirOffsets off = {0};
  AirRiscCode code = {.rv = rv};
  const char *reason = NULL;
  int ok = risc_generate_mode(f, a, &off, &code, &reason, 1, 0) &&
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
  air_release_allocation(&a);
  return ok;
}
