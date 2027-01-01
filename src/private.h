#pragma once
#include "air/air.h"
#include "air/cross_source.h"
#include "air/block_ir.h"
#include "air/csr_request.h"
#include <limits.h>

/* Non-CMake embedders get the same default if they explicitly build E2K. */
#ifndef AIR_EXPERIMENTAL_E2K_VOLATILE
#define AIR_EXPERIMENTAL_E2K_VOLATILE 1
#endif

/* Closed standalone Wasm32 module. Each call target is a prelinked function
 * index; functions may be optimized in place by the backend. */
typedef struct {
  AirFunction *body;
  const char *export_name;
  const unsigned *call_targets;
} AirWasmLinkedFunction;
int air_compile_wasm_linked(const AirWasmLinkedFunction *funcs, unsigned count,
                            AirMachineCode *out);

/* Private terminal-native request. Input arrays and observer context are
 * owned by the caller until ordered backend completion. */
enum { AIR_NATIVE_READY_MAX = 4 };
typedef struct {
  AirFunction *f;
  AirMachineCode *out;
  AirRelocs *relocs;
  AirCompileError *error;
  AirCrossRequest *cross;
} AirNativeReady;
int air_compile_x64_sysv_ready_cohort(AirNativeReady *items,unsigned count,AirCsrRequestFlags csr_flags);
int air_compile_x64_sysv_cross(AirFunction *, AirMachineCode *, AirRelocs *, AirCompileError *, AirCrossRequest *, int, AirCsrRequestFlags);
int air_compile_x64_win64_cross(AirFunction *, AirMachineCode *, AirRelocs *, AirCompileError *, AirCrossRequest *, int, AirCsrRequestFlags);
int air_compile_x64_sysv(AirFunction *f, AirMachineCode *out, AirRelocs *relocs, AirCompileError *error,AirCsrRequestFlags csr_flags);
int air_compile_x64_win64(AirFunction *f, AirMachineCode *out, AirRelocs *relocs, AirCompileError *error,AirCsrRequestFlags csr_flags);
int air_compile_e2k(AirFunction *f, AirMachineCode *out, AirRelocs *relocs, AirCompileError *error);
int air_compile_risc(int rv, AirFunction *f, AirMachineCode *out, AirRelocs *relocs, AirCompileError *error,AirCsrRequestFlags csr_flags);
int air_s390x_prepare(AirFunction *f, AirAllocation *a, AirCompileError *error);
int air_codegen_s390x(AirFunction *f, AirAllocation *a, AirMachineCode *out, AirRelocs *relocs, AirCompileError *error);
int air_compile_s390x(AirFunction *f, AirMachineCode *out, AirRelocs *relocs, AirCompileError *error);

/* Backend codegen entry points for pre-optimized/pre-scheduled IR (used by tiering). */
int air_codegen_x64_sysv(AirFunction *f, AirAllocation *a, AirMachineCode *out, AirRelocs *relocs, AirCompileError *error);
int air_codegen_x64_sysv_cross(AirFunction *f, AirAllocation *a, AirMachineCode *out, AirRelocs *relocs, AirCompileError *error);
int air_codegen_x64_win64(AirFunction *f, AirAllocation *a, AirMachineCode *out, AirRelocs *relocs, AirCompileError *error);
int air_codegen_risc(int rv, AirFunction *f, AirAllocation *a, AirMachineCode *out, AirRelocs *relocs, AirCompileError *error);
int air_codegen_risc_cross(AirFunction *f, AirAllocation *a, AirMachineCode *out, AirRelocs *relocs, AirCompileError *error);
int air_codegen_s390x(AirFunction *f, AirAllocation *a, AirMachineCode *out, AirRelocs *relocs, AirCompileError *error);

int air_compile_wasm(int memory64, int aux, AirFunction *f, AirMachineCode *out, AirRelocs *relocs, AirCompileError *error);

static inline int air_compile_fail(AirCompileError *error,const char *message,unsigned line) {
  if (error) *error=(AirCompileError){message,line};
  return 0;
}

/* Direct/bypassing emitters must not interpret a marked operation as
 * ordinary memory merely because they mask aux to get the width. */
static inline int air_nonvolatile_target(const AirFunction *f, AirCompileError *error) {
  for (unsigned i=0; i<f->nv; ++i)
    if (air_mem_is_volatile(&f->v[i]) || air_mem_has_unknown_mode(&f->v[i]))
      return air_compile_fail(error,"unsupported AIR memory mode on this target", (unsigned)f->v[i].line);
  return 1;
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
  air_allocation_segments_dispose(a);
}
