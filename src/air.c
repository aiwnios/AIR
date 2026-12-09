#include "private.h"

int air_compile(AirTarget target, AirFunction *f, AirMachineCode *out) {
  if (!f || !out || out->bytes || out->size || !f->block ||
      (f->nv && !f->v) || (f->nvars && !f->vars) ||
      (f->argc && !f->param_f64) || (f->ncalls && !f->calls) ||
      (f->ncall_args && !f->call_args) ||
      f->nasms || f->bc_fail_fn || !air_valid(f))
    return 0;
  switch (target) {
  case AIR_TARGET_X64_SYSV: return air_compile_x64_sysv(f, out);
  case AIR_TARGET_X64_WIN64: return air_compile_x64_win64(f, out);
  case AIR_TARGET_AARCH64: return air_compile_risc(0, f, out);
  case AIR_TARGET_RV64: return air_compile_risc(1, f, out);
  default: return 0;
  }
}

void air_machine_code_dispose(AirMachineCode *out) {
  free(out->bytes);
  *out = (AirMachineCode){0};
}
