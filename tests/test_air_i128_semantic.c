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
   {.op=AIR_IMM,.type=AIR_U64,.imm=123},
   {.op=AIR_I128_FROM,.type=AIR_U64,.a=0,.b=1,.aux=AIR_I128_UNSIGNED},
   {.op=AIR_FRAME_ADDR,.type=AIR_U64,.imm=(uint64_t)-32},
   {.op=AIR_IMM,.type=AIR_U64,.imm=456},
   {.op=AIR_I128_FROM,.type=AIR_U64,.a=3,.b=4,.aux=AIR_I128_UNSIGNED},
   {.op=AIR_FRAME_ADDR,.type=AIR_U64,.imm=(uint64_t)-48},
   {.op=AIR_I128_BIN,.type=AIR_U64,.a=6,.b=2,.c=5,.aux=AIR_I128_MUL},
   {.op=AIR_I128_TO,.type=AIR_U64,.a=7,.aux=AIR_I128_TRUNC}
 };
 AirBlock blocks[]={{.start=0,.end=9,.exit=AIR_RET,.result=8}};
 AirFunction f={AIR_LITERAL(vals,blocks),.frame_size=48};
 assert(air_valid(&f));
 for(AirOp op=AIR_I128_BIN;op<=AIR_I128_CMP;op++)assert(air_has_side_effect(op));
 AirLlvmOptions opt={.fn_name="wide"};
 AirLlvmCSignature sig={.result=AIR_LLVM_C_U64};
 char *ir=NULL;size_t len=0;
 assert(!air_emit_llvm_c_fn_str(&ir,&len,&f,&opt,NULL,&sig,NULL,NULL));
 assert(strstr(ir,"mul i128")&&strstr(ir,"trunc i128"));free(ir);ir=NULL;
 assert(air_emit_llvm_fn_str(&ir,&len,&f,&opt,NULL)&&!ir);
 vals[7].aux=999;assert(!air_valid(&f));
 assert(air_emit_llvm_c_fn_str(&ir,&len,&f,&opt,NULL,&sig,NULL,NULL)&&!ir);
 vals[7].aux=AIR_I128_NEG;assert(!air_valid(&f));vals[7].aux=AIR_I128_MUL;
 vals[8].aux=AIR_I128_FP_SIGNED;assert(!air_valid(&f));vals[8].aux=AIR_I128_TRUNC;
 assert(air_valid(&f));
 AirLlvmCType logical[]={AIR_LLVM_C_I64,AIR_LLVM_C_I64,AIR_LLVM_C_I64,AIR_LLVM_C_I64,AIR_LLVM_C_I64,
   AIR_LLVM_C_U128,AIR_LLVM_C_I64,AIR_LLVM_C_I128,AIR_LLVM_C_F64};
 AirLlvmCSignature lsig={.result=AIR_LLVM_C_U128,.params=logical,.argc=9},flat;AirLlvmCType physical[64];
 assert(air_llvm_c_is_i128(AIR_LLVM_C_U128)&&!air_llvm_c_is_aggregate(AIR_LLVM_C_U128));
 assert(air_llvm_c_flatten_signature(&lsig,&flat,physical)&&flat.argc==9);
 assert(physical[5]==AIR_LLVM_C_I128_STACK&&physical[6]==AIR_LLVM_C_I64&&physical[7]==AIR_LLVM_C_I128_STACK);
 assert(!strcmp(air_llvm_c_type_name(physical[5]),"ptr"));
 assert(!strcmp(air_llvm_c_ext_attr(physical[5]),"byval(i128) align 16"));
 lsig.params=logical+1;lsig.argc=8;
 assert(air_llvm_c_flatten_signature(&lsig,&flat,physical)&&flat.argc==9);
 assert(physical[4]==AIR_LLVM_C_U64&&physical[5]==AIR_LLVM_C_U64&&physical[6]==AIR_LLVM_C_I64&&physical[7]==AIR_LLVM_C_I128_STACK);
 lsig.variadic=1;lsig.fixed_argc=1;assert(!air_llvm_c_flatten_signature(&lsig,&flat,physical));
 AirMachineCode mc={0};AirCompileError ce={0};
 for(AirTarget t=AIR_TARGET_X64_SYSV;t<=AIR_TARGET_S390X;t++)
  assert(!air_compile_detailed(t,&f,&mc,NULL,&ce)&&!mc.bytes);
 assert(!air_compile_wasm_module(&f,1,&mc,NULL,&ce,NULL)&&!mc.bytes);
 assert(!air_compile_jvm_unsafe(&f,"Wide","f",&mc,&ce)&&!mc.bytes);
 AirBytecodeBuffer bc={0};AirBytecodeError be={0};
 assert(air_bytecode_encode(&f,&bc,&be)!=AIR_BYTECODE_OK);air_bytecode_buffer_dispose(&bc);
 AirVmConfig cfg={.mode=AIR_VM_MODE_INTERPRET};AirInterpretStatus ve;
 AirBcVm *vm=air_vm_create(&cfg,&ve);assert(vm&&ve==AIR_INTERPRET_OK);
 unsigned i;
 assert(air_vm_add_function(vm,&f,"wide",NULL,AIR_U64,&i)==AIR_INTERPRET_UNSUPPORTED);
 assert(air_vm_find_function(vm,"wide")<0);air_vm_free(vm);
 puts("typed i128 AIR validates exact semantic ops and GP rollback; unsupported backends/wire refuse");
}
