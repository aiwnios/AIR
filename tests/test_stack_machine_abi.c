/* ABI profile mapping for the stack-machine backend (Wasm). */
#undef NDEBUG
#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "air/air.h"

static AirAbiProfile parse(const char *spec) {
  AirAbiProfile p;
  char err[256] = "";
  assert(air_abi_profile_parse(spec, AIR_ARCH_X86_64, 0, &p, err, sizeof err) == 0);
  return p;
}

static void wasm_fn(AirFunction *f, AirValue v[3], AirBlock b[1]) {
  v[0] = (AirValue){.op = AIR_IMM, .type = AIR_I64, .imm = 7};
  v[1] = (AirValue){.op = AIR_IMM, .type = AIR_I64, .imm = 5};
  v[2] = (AirValue){.op = AIR_ADD, .type = AIR_I64, .a = 0, .b = 1};
  b[0] = (AirBlock){.start = 0, .end = 3, .result = 2, .exit = AIR_RET};
  *f = (AirFunction){.v = v, .nv = 3, .block = b, .nb = 1};
}

static void test_wasm(void) {
  AirValue v[3];
  AirBlock b[1];
  AirFunction f;
  AirMachineCode native = {0};

  wasm_fn(&f, v, b);
  assert(air_compile_copy(AIR_TARGET_WASM64, &f, &native));

  /* push-all-args is the Wasm model; the flag is descriptive. */
  AirAbiProfile push = parse("wasm64,push-args=1");
  assert(air_abi_push_profile(&push) == 0);
  wasm_fn(&f, v, b);
  AirMachineCode mc = {0};
  assert(air_compile_copy(AIR_TARGET_WASM64, &f, &mc));
  assert(mc.size == native.size && !memcmp(mc.bytes, native.bytes, native.size));
  air_machine_code_dispose(&mc);

  /* Stack alignment is guest-managed linear memory: not consumed here. */
  AirAbiProfile align = parse("wasm64,stack-align=32");
  assert(air_abi_push_profile(&align) == 0);
  wasm_fn(&f, v, b);
  AirMachineCode mc2 = {0};
  assert(air_compile_copy(AIR_TARGET_WASM64, &f, &mc2));
  assert(mc2.size == native.size && !memcmp(mc2.bytes, native.bytes, native.size));
  air_machine_code_dispose(&mc2);
  assert(air_abi_pop_profile() == 0);
  assert(air_abi_pop_profile() == 0);

  /* A register argument file cannot be expressed. */
  AirAbiProfile bad = parse("custom,int-args=rdi");
  assert(air_abi_push_profile(&bad) == 0);
  wasm_fn(&f, v, b);
  AirMachineCode mc3 = {0};
  AirCompileError e = {0};
  assert(!air_compile_detailed(AIR_TARGET_WASM64, &f, &mc3, NULL, &e));
  assert(e.message && strstr(e.message, "register argument file"));
  air_machine_code_dispose(&mc3);
  assert(air_abi_pop_profile() == 0);
  air_machine_code_dispose(&native);
}

int main(void) {
  test_wasm();
  printf("test_stack_machine_abi passed\n");
  return 0;
}
