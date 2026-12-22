/* Generate an AIR-only test image. Link .s output with stack_host.c. */
#include "air/air.h"
#include <stdio.h>
int main(void) {
  /* int probe(size, SysV fn); work array is 256-aligned and live across a
     10-argument C callback. Restore the exact previous stack on return. */
  AirValue v[32]={0}; unsigned n=0;
#define E(opc,av,bv,ax,im) (v[n]=(AirValue){.op=(opc),.type=AIR_U64,.a=(av),.b=(bv),.aux=(ax),.imm=(im)},n++)
  unsigned bytes=E(AIR_ARG,0,0,0,0),cb=E(AIR_ARG,0,0,0,1),mark=E(AIR_STACK_SAVE,0,0,0,0);
  unsigned ptr=E(AIR_STACK_ALLOC,bytes,0,256,0),tag=E(AIR_IMM,0,0,0,0xee);
  E(AIR_STORE,ptr,tag,1,0);AirCallArg args[10]={{ptr,0}};
  for(unsigned j=1;j<10;j++){unsigned k=E(AIR_IMM,0,0,0,j);args[j]=(AirCallArg){k,0};}
  unsigned r=E(AIR_CALL,cb,0,0,0),keep=E(AIR_LOAD,ptr,0,1,0);
  unsigned wrong=E(AIR_ICMP,keep,tag,AIR_CC_NE,0),rc=E(AIR_OR,wrong,r,0,0);
  E(AIR_STACK_RESTORE,mark,0,0,0);
  AirBlock b={.end=n,.exit=AIR_RET,.result=rc};
  uint8_t abi[2]={0,0};AirCall call={.nargs=10};
  AirFunction f={.v=v,.nv=n,.block=&b,.nb=1,.argc=2,.param_f64=abi,.calls=&call,.ncalls=1,.call_args=args,.ncall_args=10};
  AirMachineCode code={0};
  if(!air_compile(AIR_TARGET_X64_SYSV,&f,&code))return 1;
  puts(".text\n.globl probe\nprobe:");
  for(size_t j=0;j<code.size;j++)printf(".byte %u\n",code.bytes[j]);
  puts(".section .note.GNU-stack,\"\",@progbits");air_machine_code_dispose(&code);
}
