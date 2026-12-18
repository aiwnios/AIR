#include "private.h"
#include "air/block_sched.h"
#include "air/risc64_layout.h"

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
  AirSchedMode sched_mode = f->is_aot ? AIR_SCHED_MODE_EGRAPH : AIR_SCHED_MODE_FAST;
  int ok = air_optimize(f, &a) &&
           air_schedule(f, &a, sched_target, sched_mode, NULL);
  if (ok) ok = air_codegen_risc(rv, f, &a, out, relocs, error);
  else air_compile_fail(error, "RISC optimization or scheduling failed", 0);
  air_release_allocation(&a);
  return ok;
}
