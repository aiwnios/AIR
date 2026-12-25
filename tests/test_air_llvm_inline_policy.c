#undef NDEBUG
#include "air/llvm_emit.h"
#include "air/block_ir.h"
#include <assert.h>
#include <stdlib.h>
#include <string.h>
int main(void){
  AirValue v[]={{.op=AIR_ARG,.type=AIR_U64}};
  AirBlock b={.start=0,.end=1,.exit=AIR_RET,.result=0};
  AirFunction f={.v=v,.nv=1,.block=&b,.nb=1,.argc=1};
  AirLlvmOptions o={.fn_name="id"};
  AirLlvmCType arg=AIR_LLVM_C_U64;
  AirLlvmCSignature sig={.result=AIR_LLVM_C_U64,.params=&arg,.argc=1};
  char *ir=NULL;size_t len=0;
  assert(air_valid(&f));
  assert(!air_emit_llvm_c_fn_str(&ir,&len,&f,&o,NULL,&sig,NULL,NULL));
  assert(!strstr(ir,"alwaysinline")&&!strstr(ir,"noinline"));free(ir);
  sig.inline_policy=AIR_LLVM_C_INLINE_ALWAYS;
  assert(!air_emit_llvm_c_fn_str(&ir,&len,&f,&o,NULL,&sig,NULL,NULL));
  assert(strstr(ir," alwaysinline")&&!strstr(ir," noinline"));free(ir);
  sig.inline_policy=AIR_LLVM_C_INLINE_NEVER;
  assert(!air_emit_llvm_c_fn_str(&ir,&len,&f,&o,NULL,&sig,NULL,NULL));
  assert(!strstr(ir," alwaysinline")&&strstr(ir," noinline"));free(ir);
  sig.inline_policy=(AirLlvmCInlinePolicy)99;ir=(char *)"sentinel";len=42;
  assert(air_emit_llvm_c_fn_str(&ir,&len,&f,&o,NULL,&sig,NULL,NULL));
  assert(!strcmp(ir,"sentinel")&&len==42);
  /* The generic API and descriptor are unchanged. */
  assert(!air_emit_llvm_fn_str(&ir,&len,&f,&o,NULL));
  assert(!strstr(ir,"alwaysinline")&&!strstr(ir,"noinline"));free(ir);
  return 0;
}
