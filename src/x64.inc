#include "private.h"
#include "air/x64_layout.h"

int AIR_X64_ENTRY(AirFunction *f, AirMachineCode *out) {
  AirAllocation a = {0};
  X64Layout layout = {0};
  AirOffsets off = {0};
  X64Stream code = {0};
  int ok = air_optimize(f, &a) && x64_allocate(f, &a, &layout) &&
           x64_generate(f, &a, &layout, &off, &code) && !off.nblob_refs;
  air_release_allocation(&a);
  free(layout.arg_is_reg);
  free(layout.arg_loc);
  free(off.value);
  free(off.end);
  free(off.block);
  free(off.blob_refs);
  free(off.laddr_refs);
  if (!ok) {
    free(code.bytes);
    return 0;
  }
  *out = (AirMachineCode){code.bytes, code.len};
  return 1;
}
