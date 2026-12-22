#undef NDEBUG
#include "air/jvm.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

static int emit(const char *desc, int mem, int vararg, int fixed, int pointer, const char *why) {
  uint8_t param[] = {0,0,0};
  AirValue vals[] = {
    {.op=AIR_ARG,.type=AIR_I64}, {.op=AIR_ARG,.type=AIR_I64,.imm=1},
    {.op=AIR_ARG,.type=AIR_I64,.imm=2}, {.op=AIR_FRAME_ADDR,.type=AIR_I64},
    {.op=AIR_STORE,.type=AIR_I64,.a=3,.b=1,.aux=8}, {.op=AIR_IMM,.type=AIR_I64,.imm=8},
    {.op=AIR_ADD,.type=AIR_I64,.a=3,.b=5}, {.op=AIR_STORE,.type=AIR_I64,.a=6,.b=2,.aux=8},
    {.op=AIR_CALL,.type=AIR_I64}
  };
  AirCallArg args[] = {{.val=fixed},{.val=0},{.val=pointer}};
  AirCall call = {.nargs=3,.is_short=1,.is_vararg=vararg,.has_vargc_val=vararg,.vargc_val=0};
  AirBlock block = {.end=9,.exit=AIR_RET,.result=8};
  AirFunction f = {.v=vals,.nv=9,.block=&block,.nb=1,.calls=&call,.ncalls=1,.call_args=args,
                   .ncall_args=3,.argc=3,.param_f64=param};
  AirJvmBinding b={8,1};
  AirJvmMethod method={.name="copy",.function=&f,.calls=&b,.ncalls=1};
  AirJvmImport imp={"PackedArgsOracle","collect",desc};
  AirCompileError e={0};
  AirMachineCode mc={0};
  int ok=air_compile_jvm_module_linked("PackedCall",&method,1,0,0,0,0,&imp,1,mem,&mc,&e);
  if (!why) {
    if (!ok) fprintf(stderr,"unexpected: %s\n", e.message);
    assert(ok);
    FILE *p=fopen("PackedCall.class","wb"); assert(p);
    assert(fwrite(mc.bytes,1,mc.size,p)==mc.size); assert(!fclose(p));
  } else {
    if (ok || !e.message || !strstr(e.message,why))
      fprintf(stderr,"expected %s, got %s\n",why,e.message ? e.message : "accepted");
    assert(!ok && e.message && strstr(e.message,why));
  }
  air_machine_code_dispose(&mc);
  return ok;
}
int main(void) {
  emit("(J[J)J",1,1,2,3,NULL);
  emit("(JJJ)J",1,1,2,3,"escape");
  emit("(J[J)J",1,1,3,3,"escape");
  emit("(J[J)J",1,1,2,2,"private argv");
  emit("(J[J)J",1,0,2,3,"escape");
  emit("([JJ)J",1,1,2,3,"descriptor");
  emit("(J[J)J",0,1,2,3,"frame_addr");
}
