#include "private.h"

static int compile_inputs_valid(const AirFunction *f, const AirMachineCode *out) {
  return f && out && !out->bytes && !out->size && f->block &&
    (!f->nv || f->v) && (!f->nvars || f->vars) &&
    (!f->argc || f->param_f64) && (!f->ncalls || f->calls) &&
    (!f->ncall_args || f->call_args) && !f->nasms && !f->bc_fail_fn;
}

int air_compile(AirTarget target, AirFunction *f, AirMachineCode *out) {
  if (!compile_inputs_valid(f, out) || !air_valid(f)) return 0;
  switch (target) {
  case AIR_TARGET_X64_SYSV: return air_compile_x64_sysv(f, out);
  case AIR_TARGET_X64_WIN64: return air_compile_x64_win64(f, out);
  case AIR_TARGET_AARCH64: return air_compile_risc(0, f, out);
  case AIR_TARGET_RV64: return air_compile_risc(1, f, out);
  default: return 0;
  }
}

static void *copy_array(const void *src, size_t count, size_t stride) {
  if (!count || count > SIZE_MAX / stride) return NULL;
  size_t bytes = count * stride;
  void *p = malloc(bytes);
  if (p) memcpy(p, src, bytes);
  return p;
}

int air_compile_copy(AirTarget target, const AirFunction *f, AirMachineCode *out) {
  if (!compile_inputs_valid(f, out) || !air_valid(f)) return 0;
  AirFunction w = *f;
  w.v = copy_array(f->v, f->nv, sizeof *f->v);
  w.block = copy_array(f->block, f->nb, sizeof *f->block);
  w.vars = copy_array(f->vars, f->nvars, sizeof *f->vars);
  w.calls = copy_array(f->calls, f->ncalls, sizeof *f->calls);
  w.call_args = copy_array(f->call_args, f->ncall_args, sizeof *f->call_args);
  w.vcap = w.nv;
  w.bcap = w.nb;
  w.varcap = w.nvars;
  w.callcap = w.ncalls;
  w.call_argcap = w.ncall_args;
  /* The baseline optimizer doesn't grow these arrays. If allocation failed,
   * air_compile rejects the missing arrays before they can be accessed. */
  int ok = air_compile(target, &w, out);
  free(w.v); free(w.block); free(w.vars); free(w.calls); free(w.call_args);
  return ok;
}

void air_machine_code_dispose(AirMachineCode *out) {
  free(out->bytes);
  *out = (AirMachineCode){0};
}
