#include "cir.h"
#include <stdio.h>
int main(void){
 CirModule m={0};
 CirType I={.kind=CIR_INT,.bits=32,.size=4,.align=4};
 CirType P={.kind=CIR_PTR,.bits=64,.size=8,.align=8};
 CirType V={.kind=CIR_VOID,.bits=0,.size=0,.align=1};
 CirType F={.kind=CIR_FLOAT,.bits=64,.size=8,.align=8};
 CirFn *f=cir_function(&m,"trial",I,&I,1,0,0);unsigned b=cir_block(f),a=cir_block(f),z=cir_block(f);
 unsigned x=cir_push(f,b,(CirInst){.op=CIR_PARAM,.type=I});
 unsigned local=cir_push(f,b,(CirInst){.op=CIR_LOCAL,.type=P,.imm=4,.hi=4});
 cir_push(f,b,(CirInst){.op=CIR_STORE,.type=I,.a=local,.b=x});
 unsigned v=cir_push(f,b,(CirInst){.op=CIR_LOAD,.type=I,.a=local});
 cir_push(f,b,(CirInst){.op=CIR_BRANCH,.a=v,.yes=a,.no=z});
 unsigned c=cir_push(f,a,(CirInst){.op=CIR_CONST,.type=I,.imm=3});
 unsigned n=cir_push(f,a,(CirInst){.op=CIR_MUL,.type=I,.a=x,.b=c});
 CirCall *call=cir_call_alloc(1,0,true);call->args[0]=n;call->arg_types[0]=I;
 unsigned r=cir_push(f,a,(CirInst){.op=CIR_CALL,.sym="ext",.call=call,.type=I});
 cir_push(f,a,(CirInst){.op=CIR_RETURN,.type=V,.a=r});
 unsigned adr=cir_push(f,z,(CirInst){.op=CIR_SYMBOL,.type=P,.sym="global"});
 unsigned val=cir_push(f,z,(CirInst){.op=CIR_LOAD,.type=I,.a=adr});
 cir_push(f,z,(CirInst){.op=CIR_RETURN,.type=V,.a=val});
 CirFn *g=cir_function(&m,"sq",F,&F,1,0,0);b=cir_block(g);x=cir_push(g,b,(CirInst){.op=CIR_PARAM,.type=F});
 v=cir_push(g,b,(CirInst){.op=CIR_MUL,.type=F,.a=x,.b=x});cir_push(g,b,(CirInst){.op=CIR_RETURN,.a=v});
 cir_emit_air(stdout,&m,NULL);
}
