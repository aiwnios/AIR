#include "cir.h"
#include <stdio.h>
int main(void){
 CirModule m={0};CirType I={CIR_INT,32,4,4,0},P={CIR_PTR,64,8,8,0},V={CIR_VOID,0,0,1,0},F={CIR_FLOAT,64,8,8,0};
 CirFn *f=cir_function(&m,"trial",I,&I,1,0,0);unsigned b=cir_block(f),a=cir_block(f),z=cir_block(f);
 unsigned x=cir_push(f,b,(CirInst){.op=CIR_PARAM,.type=I});
 unsigned local=cir_push(f,b,(CirInst){.op=CIR_LOCAL,.type=P,.imm=4,.hi=4});
 cir_push(f,b,(CirInst){.op=CIR_STORE,.type=I,.a=local,.b=x});
 unsigned v=cir_push(f,b,(CirInst){.op=CIR_LOAD,.type=I,.a=local});
 cir_push(f,b,(CirInst){.op=CIR_BRANCH,.a=v,.yes=a,.no=z});
 unsigned c=cir_push(f,a,(CirInst){.op=CIR_CONST,.type=I,.imm=3});
 unsigned n=cir_push(f,a,(CirInst){.op=CIR_MUL,.type=I,.a=x,.b=c});CirId ids[]={n};
 unsigned r=cir_push(f,a,(CirInst){.op=CIR_CALL,.symbol="ext",.args=ids,.nargs=1,.type=I});
 cir_push(f,a,(CirInst){.op=CIR_RETURN,.type=V,.a=r});
 unsigned adr=cir_push(f,z,(CirInst){.op=CIR_SYMBOL,.type=P,.symbol="global"});
 unsigned val=cir_push(f,z,(CirInst){.op=CIR_LOAD,.type=I,.a=adr});
 cir_push(f,z,(CirInst){.op=CIR_RETURN,.type=V,.a=val});
 CirFn *g=cir_function(&m,"sq",F,&F,1,0,0);b=cir_block(g);x=cir_push(g,b,(CirInst){.op=CIR_PARAM,.type=F});
 v=cir_push(g,b,(CirInst){.op=CIR_MUL,.type=F,.a=x,.b=x});cir_push(g,b,(CirInst){.op=CIR_RETURN,.a=v});
 cir_emit_air(stdout,&m,NULL);
}
