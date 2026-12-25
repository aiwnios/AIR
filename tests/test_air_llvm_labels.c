#include <assert.h>
#include <stdlib.h>
#include <string.h>
#include "air/llvm_emit.h"
int main(void){
  AirValue v[]={
    {.op=AIR_LADDR,.type=AIR_U64,.aux=1},
    {.op=AIR_IMM,.type=AIR_I64,.imm=7}
  };
  AirBlock b[]={
    {.start=0,.end=1,.exit=AIR_JMPI,.result=0},
    {.start=1,.end=2,.exit=AIR_RET,.result=1}
  };
  AirFunction f={.v=v,.nv=2,.block=b,.nb=2};
  AirLlvmOptions opt={.fn_name="label_test"};
  unsigned target=1;
  AirLlvmCSignature sig={.result=AIR_LLVM_C_I64,.indirect_targets=&target,.nindirect_targets=1};
  char *out=NULL;size_t len=0;
  assert(!air_emit_llvm_c_fn_str(&out,&len,&f,&opt,NULL,&sig,NULL,NULL));
  assert(strstr(out,"blockaddress(@label_test, %b1)"));
  assert(strstr(out,"indirectbr ptr %jptr0, [label %b1]"));
  free(out);out=NULL;
  target=0;
  assert(air_emit_llvm_c_fn_str(&out,&len,&f,&opt,NULL,&sig,NULL,NULL)&&!out);
  target=2;
  assert(air_emit_llvm_c_fn_str(&out,&len,&f,&opt,NULL,&sig,NULL,NULL)&&!out);
  target=1;sig.nindirect_targets=0;
  assert(air_emit_llvm_c_fn_str(&out,&len,&f,&opt,NULL,&sig,NULL,NULL)&&!out);
  sig.indirect_targets=NULL;
  assert(air_emit_llvm_c_fn_str(&out,&len,&f,&opt,NULL,&sig,NULL,NULL)&&!out);
  sig.indirect_targets=&target;sig.nindirect_targets=1;v[0].aux=0;
  assert(air_emit_llvm_c_fn_str(&out,&len,&f,&opt,NULL,&sig,NULL,NULL)&&!out);
  v[0].aux=1;
  /* Generic AIR still has no source label target contract. */
  assert(air_emit_llvm_fn_str(&out,&len,&f,&opt,NULL)&&!out);
}
