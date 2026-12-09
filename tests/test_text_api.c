#undef NDEBUG
#include "air/air.h"
#include "air/text.h"
#include <assert.h>
#include <stdlib.h>
#include <string.h>

static void check(const char *text, size_t size) {
  /* No NUL terminator, and source storage can go away after parsing. */
  char *source = malloc(size);
  assert(source);
  memcpy(source,text,size);
  AirTextError error = {44,"stale error"};
  AirTextProgram *p = air_text_parse(source,size,&error);
  assert(p && !error.message && !error.line);
  free(source);
  AirFunction *f = air_text_function(p);
  assert(f && f->argc == 1 && f->nv && f->nb);
  AirMachineCode code = {0};
  assert(air_compile_copy(AIR_TARGET_X64_WIN64,f,&code) && code.size);
  air_machine_code_dispose(&code);
  assert(air_compile(AIR_TARGET_RV64,f,&code) && code.size);
  air_machine_code_dispose(&code);
  air_text_free(p);
}

int main(void) {
  static const char legacy[] =
    "air 1\nfn inc i64 i64\nblock 0\n0 = arg 0\n1 = const i64 1\n2 = add 0 1\nret 2";
  static const char regs[] =
    "air 2\r\n.func .s64 inc(.s64 %x) {\nadd.s64 %x, %x, 1;\nret %x;\n}";
  check(legacy,sizeof legacy-1);
  check(regs,sizeof regs-1);
  static const char broken[] = "air 2\n.func .s64 f() {\nbra nowhere;\n}\n";
  AirTextError error;
  assert(!air_text_parse(broken,sizeof broken-1,&error));
  assert(error.line == 3 && strstr(error.message,"undefined label"));
  assert(!air_text_parse("air 1\0rest",10,&error));
  assert(error.line == 1 && strstr(error.message,"NUL"));
  assert(!air_text_parse("",AIR_TEXT_MAX_BYTES+1U,&error));
  assert(!error.line && strstr(error.message,"size limit"));
  assert(!air_text_parse(NULL,0,NULL));
  assert(!air_text_function(NULL));
  air_text_free(NULL);
  return 0;
}
