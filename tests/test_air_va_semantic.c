#include "air/air.h"
#include "air/block_ir.h"
#include "air/llvm_emit.h"
#include "air/bc_vm.h"
#include "air/bytecode.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int main(void) {
  AirValue val[]={
    {.op=AIR_FRAME_ADDR,.type=AIR_U64,.imm=(uint64_t)-24},
    {.op=AIR_SYSV_VA_START,.type=AIR_U64,.a=0},
    {.op=AIR_VA_ARG,.type=AIR_I64,.a=0,.aux=AIR_VA_I32},
    {.op=AIR_VA_END,.type=AIR_U64,.a=0},
  };
  AirBlock blk[]={{.start=0,.end=4,.result=2,.exit=AIR_RET}};
  AirFunction f={AIR_LITERAL(val,blk),.frame_size=24,.is_vararg=1};
  assert(air_valid(&f) && air_mode_has_side_effect(AIR_VA_ARG, 0));
  assert(air_mode_has_side_effect(AIR_VA_COPY, 0) && air_mode_has_side_effect(AIR_VA_END, 0));
  assert(air_mode_arity(AIR_VA_ARG, 0)==1 && air_mode_arity(AIR_VA_COPY, 0)==2 && air_mode_arity(AIR_VA_END, 0)==1);
  AirLlvmOptions opt={.fn_name="variadic"};
  AirLlvmCSignature sig={.result=AIR_LLVM_C_I32,.variadic=1};
  char *out=NULL;size_t len=0;
  assert(!air_emit_llvm_c_fn_str(&out,&len,&f,&opt,NULL,&sig,NULL,NULL));
  assert(strstr(out,"define i32 @variadic(...)") && strstr(out," = va_arg ptr ") &&
         strstr(out,"@llvm.va_start.p0(") && strstr(out,"@llvm.va_end.p0("));
  free(out);
  out=(char*)"untouched";len=123;
  assert(air_emit_llvm_fn_str(&out,&len,&f,&opt,NULL) && !strcmp(out,"untouched") && len==123);
  val[2].aux=0;
  assert(!air_valid(&f));
  assert(air_emit_llvm_c_fn_str(&out,&len,&f,&opt,NULL,&sig,NULL,NULL) && len==123);
  val[2].aux=AIR_VA_F64;
  assert(!air_valid(&f));
  val[2].aux=AIR_VA_I32;
  blk[0].result=3;
  assert(!air_valid(&f));
  blk[0].result=2;
  sig.variadic=0;
  assert(air_emit_llvm_c_fn_str(&out,&len,&f,&opt,NULL,&sig,NULL,NULL) && len==123);
  sig.variadic=1;
  AirMachineCode mc={0};AirCompileError ce={0};
  assert(!air_compile_detailed(AIR_TARGET_X64_SYSV,&f,&mc,NULL,&ce));
  assert(!mc.bytes);
  AirBytecodeBuffer bc={0};AirBytecodeError be={0};
  assert(air_bytecode_encode(&f,&bc,&be)!=AIR_BYTECODE_OK);
  air_bytecode_buffer_dispose(&bc);
  AirVmConfig cfg={.mode=AIR_VM_MODE_INTERPRET};
  AirInterpretStatus ve;
  AirBcVm *vm=air_vm_create(&cfg,&ve);
  assert(vm && ve==AIR_INTERPRET_OK);
  unsigned idx;
  assert(air_vm_add_function(vm,&f,"semantic",NULL,AIR_I64,&idx)==AIR_INTERPRET_UNSUPPORTED);
  assert(air_vm_find_function(vm,"semantic")<0);
  air_vm_free(vm);
  puts("semantic C variadic AIR validation, typed emission, legacy/native/BC refusal: OK");
  return 0;
}
