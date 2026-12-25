#include "air/air.h"
#include "air/block_ir.h"
#include "air/llvm_emit.h"
#include "air/bc_vm.h"
#include "air/bytecode.h"
#include "air/jvm.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
int main(void){
 AirValue vals[]={
   {.op=AIR_FRAME_ADDR,.type=AIR_U64,.imm=(uint64_t)-16},
   {.op=AIR_F80_LITERAL,.type=AIR_U64,.a=0,.aux=0x3fff,.imm=UINT64_C(0x8000000000000001)},
   {.op=AIR_F80_TO,.type=AIR_U64,.a=1,.aux=AIR_F80_UNSIGNED}
 };
 AirBlock blocks[]={{.start=0,.end=3,.exit=AIR_RET,.result=2}};
 AirFunction f={AIR_LITERAL(vals,blocks),.frame_size=16};
 assert(air_valid(&f));
 for(AirOp op=AIR_F80_LITERAL;op<=AIR_F80_CMP;op++)assert(air_has_side_effect(op));
 AirLlvmOptions opt={.fn_name="extended"};
 AirLlvmCSignature sig={.result=AIR_LLVM_C_U64};
 char *ir=NULL;size_t len=0;
 assert(!air_emit_llvm_c_fn_str(&ir,&len,&f,&opt,NULL,&sig,NULL,NULL));
 assert(strstr(ir,"0xK3FFF8000000000000001")&&strstr(ir,"fptoui x86_fp80"));free(ir);ir=NULL;
 assert(air_emit_llvm_fn_str(&ir,&len,&f,&opt,NULL)&&!ir);
 vals[1].aux=65536;assert(!air_valid(&f));
 assert(air_emit_llvm_c_fn_str(&ir,&len,&f,&opt,NULL,&sig,NULL,NULL)&&!ir);
 vals[1].aux=0x3fff;vals[2].aux=AIR_F80_FLOAT;assert(!air_valid(&f));
 vals[2].aux=AIR_F80_UNSIGNED;assert(air_valid(&f));
 AirMachineCode mc={0};AirCompileError ce={0};
 for(AirTarget t=AIR_TARGET_X64_SYSV;t<=AIR_TARGET_S390X;t++){
  assert(!air_compile_detailed(t,&f,&mc,NULL,&ce)&&!mc.bytes);
 }
 assert(!air_compile_wasm_module(&f,1,&mc,NULL,&ce,NULL)&&!mc.bytes);
 assert(!air_compile_jvm_unsafe(&f,"Extended","f",&mc,&ce)&&!mc.bytes);
 AirBytecodeBuffer bc={0};AirBytecodeError be={0};
 assert(air_bytecode_encode(&f,&bc,&be)!=AIR_BYTECODE_OK);air_bytecode_buffer_dispose(&bc);
 AirVmConfig cfg={.mode=AIR_VM_MODE_INTERPRET};AirInterpretStatus ve;
 AirBcVm *vm=air_vm_create(&cfg,&ve);assert(vm&&ve==AIR_INTERPRET_OK);
 unsigned i;
 assert(air_vm_add_function(vm,&f,"f80",NULL,AIR_U64,&i)==AIR_INTERPRET_UNSUPPORTED);
 assert(air_vm_find_function(vm,"f80")<0);air_vm_free(vm);
 puts("typed F80 AIR: exact literal, validator, unsupported backends and wire refusal");
}
