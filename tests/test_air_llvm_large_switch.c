#include "air/air.h"
#include "air/block_ir.h"
#include "air/llvm_emit.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
int main(void){
 enum {N=4096};
 AirSwitchCase *cases=calloc(N,sizeof *cases);assert(cases);
 for(unsigned i=0;i<N;i++)cases[i]=(AirSwitchCase){.key=i*1024,.block=1+(i&1)};
 AirSwitch sw={.start=0,.count=1024,.default_block=2};
 AirValue v[]={{.op=AIR_ARG,.type=AIR_U64,.imm=0},{.op=AIR_IMM,.type=AIR_U64,.imm=1},{.op=AIR_IMM,.type=AIR_U64,.imm=2}};
 AirBlock b[]={{.start=0,.end=1,.exit=AIR_SWITCH,.result=0,.target=0},{.start=1,.end=2,.exit=AIR_RET,.result=1},{.start=2,.end=3,.exit=AIR_RET,.result=2}};
 uint8_t param_f64[]={0};
 AirFunction f={AIR_LITERAL(v,b),.argc=1,.param_f64=param_f64,.switches=&sw,.nswitches=1,.switch_cases=cases,.nswitch_cases=N};
 AirLlvmOptions opt={.fn_name="large_switch"};
 AirLlvmCType arg=AIR_LLVM_C_U64;AirLlvmCSignature sig={.result=AIR_LLVM_C_U64,.params=&arg,.argc=1};
 char *ir=NULL;size_t len=0;assert(air_valid(&f));
 assert(!air_emit_llvm_c_fn_str(&ir,&len,&f,&opt,NULL,&sig,NULL,NULL)&&ir);
 assert(strstr(ir,"i64 1047552, label %b2"));free(ir);ir=NULL;
 /* Invalid target, duplicate key, overlapping range, descriptor extent,
    invalid default, absent table and expanded-key resource limit. */
 #define REJECT() do{ir=(char*)"old";len=123;assert(air_emit_llvm_fn_str(&ir,&len,&f,&opt,NULL)&&!strcmp(ir,"old")&&len==123);assert(air_emit_llvm_c_fn_str(&ir,&len,&f,&opt,NULL,&sig,NULL,NULL)&&!strcmp(ir,"old")&&len==123);}while(0)
 cases[2].block=3;REJECT();cases[2].block=1;
 cases[2].key=cases[1].key;REJECT();cases[2].key=2048;
 cases[1].span=1024;REJECT();cases[1].span=0;
 sw.start=N;REJECT();sw.start=0;
 sw.count=N+1;REJECT();sw.count=1024;
 sw.default_block=3;REJECT();sw.default_block=2;
 f.switch_cases=NULL;REJECT();f.switch_cases=cases;
 cases[0].span=257;REJECT();cases[0].span=0;
 sw.count=N;for(unsigned i=0;i<N;i++)cases[i].span=256;REJECT();
 free(cases);puts("large switch validated; malformed descriptors/ranges/targets and expanded budget refused atomically");
}
