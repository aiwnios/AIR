#pragma once
#include "air/air.h"
#include "air/block_ir.h"
#include <limits.h>

int air_compile_x64_sysv(AirFunction *f, AirMachineCode *out, AirRelocs *relocs, AirCompileError *error);
int air_compile_x64_win64(AirFunction *f, AirMachineCode *out, AirRelocs *relocs, AirCompileError *error);
int air_compile_e2k(AirFunction *f, AirMachineCode *out, AirRelocs *relocs, AirCompileError *error);
int air_compile_risc(int rv, AirFunction *f, AirMachineCode *out, AirRelocs *relocs, AirCompileError *error);
int air_compile_s390x(AirFunction *f, AirMachineCode *out, AirRelocs *relocs, AirCompileError *error);

/* Backend codegen entry points for pre-optimized/pre-scheduled IR (used by tiering). */
int air_codegen_x64_sysv(AirFunction *f, AirAllocation *a, AirMachineCode *out, AirRelocs *relocs, AirCompileError *error);
int air_codegen_x64_win64(AirFunction *f, AirAllocation *a, AirMachineCode *out, AirRelocs *relocs, AirCompileError *error);
int air_codegen_risc(int rv, AirFunction *f, AirAllocation *a, AirMachineCode *out, AirRelocs *relocs, AirCompileError *error);
int air_codegen_s390x(AirFunction *f, AirAllocation *a, AirMachineCode *out, AirRelocs *relocs, AirCompileError *error);

int air_compile_wasm(int memory64, int aux, AirFunction *f, AirMachineCode *out, AirRelocs *relocs, AirCompileError *error);

static inline int air_compile_fail(AirCompileError *error,const char *message,unsigned line) {
  if (error) *error=(AirCompileError){message,line};
  return 0;
}

static inline int air_begin_relocs(AirRelocs *relocs, const AirFunction *f,
                                   unsigned references) {
  size_t n = references;
  for (unsigned i=0;i<f->nasms;i++)
    n += f->asms[i].nrelocs && f->asms[i].emit_off != UINT_MAX;
  if (!relocs) return n == 0;
  if (n && !(relocs->items = calloc(n,sizeof *relocs->items))) return 0;
  for (unsigned i=0;i<f->nasms;i++) {
    const AirRawAsm *a = &f->asms[i];
    if (a->nrelocs && a->emit_off != UINT_MAX)
      relocs->items[relocs->count++] =
        (AirReloc){AIR_RELOC_RAW,a->emit_off,a->reloc_start,0,a->nrelocs};
  }
  return 1;
}

static inline void air_release_allocation(AirAllocation *a) {
  free(a->last);
  free(a->reg);
  free(a->spill);
  free(a->var_reg);
  free(a->var_slot);
}
