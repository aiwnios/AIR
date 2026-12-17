#include "private.h"
#include "air/block_sched.h"
#include "air/x64_layout.h"

int AIR_X64_ENTRY(AirFunction *f, AirMachineCode *out, AirRelocs *relocs, AirCompileError *error) {
  for (int i=0;i<f->npins;i++)
    if ((unsigned)f->pin_regs[i] >= 16 || f->pin_regs[i] == 4 || f->pin_regs[i] == 5)
      return air_compile_fail(error,"invalid x86-64 register pin",0);
  if (AIR_X64_WIN64) {
    for (unsigned i=0;i<f->nv;i++)
      if (f->v[i].op == AIR_CALL && f->calls[f->v[i].aux].is_short)
        return air_compile_fail(error,"short-table calls are not implemented on Win64",(unsigned)f->v[i].line);
  }
  AirAllocation a = {0};
  X64Layout layout = {0};
  AirOffsets off = {0};
  X64Stream code = {0};
  AirTarget sched_target = AIR_X64_WIN64 ? AIR_TARGET_X64_WIN64 : AIR_TARGET_X64_SYSV;
  AirSchedMode sched_mode = f->is_aot ? AIR_SCHED_MODE_EGRAPH : AIR_SCHED_MODE_FAST;
  int ok = air_optimize(f, &a) &&
           air_schedule(f, &a, sched_target, sched_mode, NULL) &&
           x64_allocate(f, &a, &layout) &&
           x64_generate_mode(f, &a, &layout, &off, &code, 0) &&
           air_begin_relocs(relocs,f,off.nblob_refs);
  if (ok && relocs) {
    for (unsigned i=0;i<off.nblob_refs;i++) {
      const X64BlobRef *r = &off.blob_refs[i];
      AirRelocKind k = r->is_short==2 ? AIR_RELOC_X64_SHORT_CALL :
                      r->is_short==1 ? AIR_RELOC_X64_SHORT_ADDR : AIR_RELOC_X64_DATA;
      relocs->items[relocs->count++] = (AirReloc){k,r->site,(unsigned)r->data_idx,r->extra,0};
    }
  }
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
    return air_compile_fail(error,code.unsupported ? "AIR opcode is not implemented on x86-64"
                                                   : "x86-64 code generation or relocation failed",
                            code.rejected_line);
  }
  *out = (AirMachineCode){code.bytes, code.len};
  return 1;
}
