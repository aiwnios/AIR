#undef NDEBUG
#include "air/air.h"
#include "air/text.h"
#include <assert.h>
#include <stdio.h>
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

static void check_large_air3(void) {
  enum { blocks=1300, values=9, cap=1024*1024 };
  char *source=malloc(cap);
  assert(source);
  size_t len=(size_t)snprintf(source,cap,"air 3\nfn large u64 u64\n");
  for (unsigned b=0;b<blocks;b++) {
    len+=(size_t)snprintf(source+len,cap-len,"block %u\n",b);
    for (unsigned k=0;k<values;k++)
      len+=(size_t)snprintf(source+len,cap-len,"%u = imm u64 0 0 0 0 %u\n",
                           b*values+k,k);
    if (b+1<blocks)
      len+=(size_t)snprintf(source+len,cap-len,"next\n");
    else
      len+=(size_t)snprintf(source+len,cap-len,"ret %u\n",blocks*values-1);
    assert(len<cap-512);
  }
  check(source,len);
  free(source);
}

int main(void) {
  static const char legacy[] =
    "air 1\nfn inc i64 i64\nblock 0\n0 = arg 0\n1 = const i64 1\n2 = add 0 1\nret 2";
  static const char regs[] =
    "air 3\r\nfn inc i64 i64 %x\nadd.s64 %x, %x, 1;\nret %x;\n";
  AirTextError error;
  assert(!air_text_parse(legacy,sizeof legacy-1,&error));
  assert(error.line == 1 && strstr(error.message,"air 3"));
  check(regs,sizeof regs-1);
  static const char headerless[] =
    "// no version marker\r\n\r\nfn inc i64 i64 %x\nadd.s64 %x, %x, 1;\nret %x;";
  check(headerless,sizeof headerless-1);
  check_large_air3();
  static const char broken[] = "air 3\nfn f i64\nbra nowhere;\n";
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
