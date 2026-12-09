#include "private.h"
#include "air/risc64_layout.h"

int air_compile_risc(int rv, AirFunction *f, AirMachineCode *out) {
  AirAllocation a = {0};
  AirOffsets off = {0};
  AirRiscCode code = {.rv = rv};
  const char *reason = NULL;
  int ok = air_optimize(f, &a) && risc_generate(f, &a, &off, &code, &reason) &&
           !off.nblob_refs;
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
