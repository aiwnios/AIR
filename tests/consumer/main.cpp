#include <air/air.h>
#include <air/text.h>

int main() {
  constexpr char text[] =
    "air 2\n.func .s64 inc(.s64 %x) {\nadd.s64 %x, %x, 1;\nret %x;\n}\n";
  AirTextError error = {};
  AirTextProgram *p = air_text_parse(text, sizeof(text) - 1, &error);
  if (!p) return 1;
  AirMachineCode code = {};
  int ok = air_compile(AIR_TARGET_X64_SYSV, air_text_function(p), &code);
  air_text_free(p);
  if (!ok || !code.size) return 1;
  air_machine_code_dispose(&code);
  return 0;
}
