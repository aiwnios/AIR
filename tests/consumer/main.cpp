#include <air/air.h>

int main() {
  AirValue v[1] = {};
  v[0].op = AIR_IMM;
  v[0].imm = 42;
  AirBlock b[1] = {};
  b[0].end = 1;
  b[0].exit = AIR_RET;
  AirFunction f = {};
  f.v = v; f.nv = 1;
  f.block = b; f.nb = 1;
  AirMachineCode code = {};
  if (!air_compile(AIR_TARGET_X64_SYSV, &f, &code) || !code.size) return 1;
  air_machine_code_dispose(&code);
  return 0;
}
