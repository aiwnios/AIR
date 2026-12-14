/* Exercise nested typed catches and ordinary local values at a landing pad. */
#undef NDEBUG
#include "air/jvm.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

#define COUNT(a) (sizeof(a)/sizeof((a)[0]))
#define V(op_,...) {.op=AIR_##op_,.type=AIR_I64,__VA_ARGS__}
static AirValue values[] = {
  V(ARG,.imm=0), V(ZERO,.a=0),
  V(IMM,.imm=13), V(VSET,.a=2,.imm=0),
  V(ARG,.imm=0), V(CALL,.aux=0),
  V(ARG,.imm=0), V(CALL,.aux=1), V(VGET,.imm=0), V(ADD,.a=7,.b=8),
  V(IMM,.imm=81),
  V(IMM,.imm=19)
};
static AirBlock blocks[] = {
  {.end=4,.exit=AIR_JNZ,.result=1,.target=4},
  {.start=4,.end=6,.exit=AIR_RET,.result=5},
  {.start=6,.end=10,.exit=AIR_RET,.result=9},
  {.start=10,.end=11,.exit=AIR_RET,.result=10},
  {.start=11,.end=12,.exit=AIR_RET,.result=11}
};
static AirCall calls[] = {{.nargs=1,.is_short=1},{.arg_start=1,.nargs=1,.is_short=1}};
static AirCallArg args[] = {{.val=4},{.val=6}};
static uint8_t param[] = {0};
static AirVar vars[] = {{.type=AIR_I64}};
static AirFunction fun = {.v=values,.nv=COUNT(values),.block=blocks,.nb=COUNT(blocks),
  .calls=calls,.ncalls=COUNT(calls),.call_args=args,.ncall_args=COUNT(args),
  .vars=vars,.nvars=COUNT(vars),.argc=1,.param_f64=param};
static const AirJvmImport imports[] = {{"Hooks","run","(J)J"},{"Hooks","caught","(J)J"}};
static const AirJvmBinding bindings[] = {{5,1},{7,2}};
static AirJvmExceptionRegion regions[] = {{1,2,2,"Hooks$Guest"},{0,3,3,"Hooks$Guest"}};
int main(void) {
  AirJvmMethod method = {.name="run",.function=&fun,.calls=bindings,.ncalls=COUNT(bindings),
    .exceptions=regions,.nexceptions=COUNT(regions)};
  AirMachineCode out = {0};
  AirCompileError error = {0};
  if (!air_compile_jvm_module_linked("Exceptions", &method, 1, NULL, 0, NULL, 0,
                                    imports, COUNT(imports), 0, &out, &error)) {
    fprintf(stderr,"%s\n",error.message);
    return 1;
  }
  FILE *fp = fopen("Exceptions.class","wb");
  assert(fp && fwrite(out.bytes,1,out.size,fp)==out.size && !fclose(fp));
  air_machine_code_dispose(&out);
  regions[0].handler = regions[0].first;
  assert(!air_compile_jvm_module_linked("BadRange", &method, 1, NULL, 0, NULL, 0,
                                      imports, COUNT(imports), 0, &out, &error));
  assert(error.message && strstr(error.message,"exception region"));
}
