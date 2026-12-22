#include "air/cir_loop_slot.h"
#include <stdlib.h>

#define CHECK(x) do { if (!(x)) abort(); } while (0)

static AirCirLoopSlot source(void){
  return (AirCirLoopSlot){
    .part={ {1,5,1,{AIR_CIR_LOOP_TEST,0}}, {10,14,2,{AIR_CIR_LOOP_BODY,AIR_CIR_LOOP_OUT}},
            {6,9,1,{AIR_CIR_LOOP_TEST,0}}, {15,19,0,{0,0}} },
    .write={ {4,43,3,AIR_CIR_LOOP_PRE}, {8,47,7,AIR_CIR_LOOP_BODY} },
    .read={ {6,46,6,AIR_CIR_LOOP_BODY}, {12,51,12,AIR_CIR_LOOP_TEST},
            {16,52,16,AIR_CIR_LOOP_OUT}, {18,53,18,AIR_CIR_LOOP_OUT} },
    .home=13,.nread=4
  };
}

static void binding_results(const AirCirLoopSlot *p,int reject){
  AirFunction f={0};AirVar var={AIR_I64,2};
  AirBlock blocks[]={ {.start=1,.end=3,.exit=AIR_JMP,.target=2},
                      {.start=3,.end=6,.exit=AIR_JMP,.target=2},
                      {.start=6,.end=8,.exit=AIR_JNZ,.target=1,.result=7},
                      {.start=8,.end=10,.exit=AIR_RET,.result=9} };
  AirValue v[]={ {0}, {.op=AIR_IMM,.type=AIR_I64}, {.op=AIR_VSET,.type=AIR_I64,.a=1},
    {.op=AIR_LOAD,.type=AIR_I64,.a=1,.aux=24}, {.op=AIR_ADD,.type=AIR_I64,.a=3,.b=1},
    {.op=AIR_VSET,.type=AIR_I64,.a=4}, {.op=AIR_LOAD,.type=AIR_I64,.a=1,.aux=24},
    {.op=AIR_ZERO,.type=AIR_I64,.a=6}, {.op=AIR_LOAD,.type=AIR_I64,.a=1,.aux=24},
    {.op=AIR_LOAD,.type=AIR_I64,.a=1,.aux=24,.line=37} };
  f.block=blocks;f.nb=4;f.v=v;f.nv=10;f.vars=&var;f.nvars=1;
  AirCirLoopBindings b;
  air_cir_loop_bind_begin(&b,0);
  air_cir_loop_bind_site(&b,p,1,0,0,2,1);
  air_cir_loop_bind_site(&b,p,1,1,1,5,1);
  air_cir_loop_bind_site(&b,p,0,0,1,3,0);
  air_cir_loop_bind_site(&b,p,0,1,2,6,0);
  air_cir_loop_bind_site(&b,p,0,2,3,8,0);
  if(reject!=1)air_cir_loop_bind_site(&b,p,0,3,3,9,0);
  if(reject==2)blocks[1].target=3;
  if(reject==3)v[9].aux=4;
  if(reject==4)b.get[3]=b.get[2];
  if(reject==5)b.get[0]=5; /* same block, but no read before the store */
  if(reject==6)air_cir_loop_bind_site(&b,p,1,1,1,4,0); /* cannot replace the first binding */
  CHECK(air_cir_loop_publish(&f,p,&b)==!reject);
  CHECK(v[3].op==(reject?AIR_LOAD:AIR_VGET));
  CHECK(v[6].op==(reject?AIR_LOAD:AIR_VGET));
  CHECK(v[8].op==(reject?AIR_LOAD:AIR_VGET));
  CHECK(v[9].op==(reject?AIR_LOAD:AIR_VGET)&&v[9].line==37);
  CHECK(v[2].op==(reject?AIR_NOP:AIR_VSET)&&v[5].op==(reject?AIR_NOP:AIR_VSET));
  CHECK(var.uses==(reject?0:6));
}

int main(void){
  AirCirLoopSlot p=source();
  CHECK(air_cir_loop_finish(&p));
  CHECK(!air_cir_loop_finish(&p));
  CHECK(air_cir_loop_site(&p,0,13,16,52)==2);
  CHECK(air_cir_loop_site(&p,0,13,16,999)==-1);
  CHECK(air_cir_loop_site(&p,1,13,8,47)==1);
  for(int n=0;n<7;n++)binding_results(&p,n);
  for(unsigned n=0;n<8;n++){
    p=source();
    switch(n){
    case 0:p.part[AIR_CIR_LOOP_BODY].succ[0]=AIR_CIR_LOOP_OUT;break;
    case 1:p.part[AIR_CIR_LOOP_TEST].succ[0]=AIR_CIR_LOOP_OUT;break;
    case 2:p.part[AIR_CIR_LOOP_PRE].last=6;break;
    case 3:p.write[1].definition=p.write[1].position;break;
    case 4:p.read[0].position=p.read[0].definition=9;break;
    case 5:p.read[1].part=AIR_CIR_LOOP_PRE;break;
    case 6:p.read[3].value=p.read[2].value;break;
    case 7:p.nread=19;break;
    }
    CHECK(!air_cir_loop_finish(&p)&&!p.ready);
  }
  return 0;
}
