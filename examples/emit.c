#include <stdio.h>
#include "air/air.h"

/* Emit f(x) = x * 7 + 5. All IR arrays are borrowed, not copied. */
static int emit(const char *name, AirTarget target) {
  uint8_t param_f64[] = {0};
  AirValue values[] = {
    {.op=AIR_ARG, .type=AIR_I64},
    {.op=AIR_IMM, .type=AIR_I64, .imm=7},
    {.op=AIR_MUL, .type=AIR_I64, .a=0, .b=1},
    {.op=AIR_IMM, .type=AIR_I64, .imm=5},
    {.op=AIR_ADD, .type=AIR_I64, .a=2, .b=3},
  };
  AirBlock blocks[] = {{.end=5, .exit=AIR_RET, .result=4}};
  AirFunction f = {AIR_LITERAL(values, blocks), .argc=1, .param_f64=param_f64};
  AirMachineCode code = {0};
  if (!air_compile(target, &f, &code) || !code.size) return 0;
  printf("%s (%zu bytes):", name, code.size);
  for (size_t i=0; i<code.size; i++) printf(" %02x", (unsigned)code.bytes[i]);
  putchar('\n');
  air_machine_code_dispose(&code);
  return 1;
}

int main(void) {
  return !(emit("x86-64 SysV", AIR_TARGET_X64_SYSV) &&
           emit("x86-64 Win64", AIR_TARGET_X64_WIN64) &&
           emit("AArch64", AIR_TARGET_AARCH64) &&
           emit("RV64GC", AIR_TARGET_RV64));
}
