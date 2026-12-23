/* The whole-function global allocator is an x86-64 backend option.
 *
 * AIR_X64_OPT_GLOBAL_REGALLOC must be accepted on both x64 targets and
 * rejected for every other target before its codegen runs, so a host that
 * sets the bit unconditionally can never change E2K (or any other) codegen.
 */
#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "air/air.h"

int main(void) {
  AirValue v[] = {{.op = AIR_IMM, .type = AIR_U64, .imm = 42}};
  AirBlock b[] = {{.start = 0, .end = 1, .exit = AIR_RET, .result = 0}};
  AirFunction f = {.v = v, .nv = 1, .vcap = 1, .block = b, .nb = 1, .bcap = 1};
  AirMachineCode code = {0};
  AirCompileError err = {0};

  const AirTarget x64[] = {AIR_TARGET_X64_SYSV, AIR_TARGET_X64_WIN64};
  for (unsigned i = 0; i < sizeof x64 / sizeof x64[0]; i++) {
    f.x64_opt_flags = AIR_X64_OPT_GLOBAL_REGALLOC;
    assert(air_compile_detailed(x64[i], &f, &code, NULL, &err));
    assert(code.bytes && code.size);
    air_machine_code_dispose(&code);
    f.x64_opt_flags = 0;
  }

  const struct { AirTarget target; const char *name; } others[] = {
    {AIR_TARGET_AARCH64, "aarch64"},
    {AIR_TARGET_RV64, "rv64"},
    {AIR_TARGET_S390X, "s390x"},
#if !defined(AIR_NO_WASM) || !AIR_NO_WASM
    {AIR_TARGET_WASM64, "wasm64"},
#endif
    {AIR_TARGET_E2K, "e2k"},
  };
  for (unsigned i = 0; i < sizeof others / sizeof others[0]; i++) {
    f.x64_opt_flags = AIR_X64_OPT_GLOBAL_REGALLOC;
    assert(!air_compile_detailed(others[i].target, &f, &code, NULL, &err));
    assert(err.message && strstr(err.message, "global-regalloc is an x86-64 option"));
    assert(!code.bytes && !code.size);
    f.x64_opt_flags = 0;
    /* Without the bit the target behaves exactly as before. */
    int ok = air_compile_detailed(others[i].target, &f, &code, NULL, &err);
    if (others[i].target == AIR_TARGET_E2K) {
#if defined(AIR_ENABLE_E2K_BACKEND) && AIR_ENABLE_E2K_BACKEND
      assert(ok && code.bytes && code.size);
#else
      assert(!ok && err.message && strstr(err.message, "e2k backend"));
#endif
    } else {
      assert(ok && code.bytes && code.size);
    }
    air_machine_code_dispose(&code);
  }
  puts("global-regalloc bit rejected on every non-x64 target; other targets unaffected");
  return 0;
}
