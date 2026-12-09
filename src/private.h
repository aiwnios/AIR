#pragma once
#include "air/air.h"
#include "air/block_ir.h"

int air_compile_x64_sysv(AirFunction *f, AirMachineCode *out);
int air_compile_x64_win64(AirFunction *f, AirMachineCode *out);
int air_compile_risc(int rv, AirFunction *f, AirMachineCode *out);

static inline void air_release_allocation(AirAllocation *a) {
  free(a->last);
  free(a->reg);
  free(a->spill);
  free(a->var_reg);
  free(a->var_slot);
}
