#include "private.h"
#include "air/risc64_layout.h"

int air_compile_risc(int rv, AirFunction *f, AirMachineCode *out, AirRelocs *relocs) {
  /* Narrow scalar floating-point is currently x86-64 only. */
  for (unsigned i=0;i<f->nv;i++)
    if (f->v[i].type == AIR_F32 || f->v[i].op == AIR_FCONVERT) return 0;
  for (unsigned i=0;i<f->nvars;i++)
    if (f->vars[i].type == AIR_F32) return 0;
  AirAllocation a = {0};
  AirOffsets off = {0};
  AirRiscCode code = {.rv = rv};
  const char *reason = NULL;
  int ok = air_optimize(f, &a) && risc_generate(f, &a, &off, &code, &reason) &&
           air_begin_relocs(relocs,f,off.nblob_refs);
  if (ok && relocs) {
    for (unsigned i=0;i<off.nblob_refs;i++) {
      const AirRiscBlobRef *r = &off.blob_refs[i];
      relocs->items[relocs->count++] = (AirReloc){
        rv ? AIR_RELOC_RV64_REL : AIR_RELOC_AARCH64_REL,r->site,(unsigned)r->data_idx,r->extra,0};
    }
  }
  air_release_allocation(&a);
  free(off.value);
  free(off.end);
  free(off.block);
  free(off.blob_refs);
  if (!ok) {
    free(code.bytes);
    return 0;
  }
  *out = (AirMachineCode){code.bytes, code.len};
  return 1;
}
