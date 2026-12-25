#undef NDEBUG
#include <assert.h>
#include <stdio.h>
#include "air/block_gvn.h"
#include "air/interpret.h"

/* Params snapshotted in addressless slots; on the second arm multiply
   reversed operands and compare against an independent unsigned oracle. */
#define V(OP,A,B,I) (AirValue){.op=AIR_##OP,.type=AIR_U64,.a=A,.b=B,.imm=I}
static void check_indirect_gvn(unsigned variant){
  AirValue v[]={
    V(ARG,0,0,0),V(ARG,0,0,1),V(VSET,0,0,0),V(VSET,1,0,1),
    V(MUL,0,1,0),V(VSET,4,0,2),
    {.op=AIR_LADDR,.type=AIR_U64,.aux=1},{.op=AIR_LADDR,.type=AIR_U64,.aux=2},
    {.op=AIR_SELECT,.type=AIR_U64,.a=0,.b=6,.c=7},
    V(IMM,0,0,7),
    V(VGET,0,0,1),V(VGET,0,0,0),V(MUL,10,11,0)};
  AirBlock b[]={{.end=9,.exit=AIR_JMPI,.result=8},
                {.start=9,.end=10,.exit=AIR_RET,.result=9},
                {.start=10,.end=13,.exit=AIR_RET,.result=12}};
  AirVar vars[]={{AIR_U64,2},{AIR_U64,2},{AIR_U64,1}};
  AirFunction f={.v=v,.nv=13,.block=b,.nb=3,.vars=vars,.nvars=3,.argc=2,.is_aot=1};
  if(variant==1)v[6].aux=0; /* entry executes on a cycle; no once-defined carrier */
  if(variant==2)b[0].result=0; /* unproved jump */
  assert(air_valid(&f));
  assert(!air_gvn_existing_slots(&f));
  assert(air_gvn_indirect_existing_slots(&f)==(variant==0));
  assert(air_valid(&f));
  assert(v[12].op==(variant?AIR_MUL:AIR_VGET));
}

int main(void) {
  for(unsigned i=0;i<3;i++)check_indirect_gvn(i);
  AirValue original[]={
    V(ARG,0,0,0),V(ARG,0,0,1),V(VSET,0,0,0),V(VSET,1,0,1),
    V(MUL,0,1,0),V(VSET,4,0,2),
    V(IMM,0,0,7),
    V(VGET,0,0,1),V(VGET,0,0,0),V(MUL,7,8,0)};
  AirBlock blocks[]={{.start=0,.end=6,.result=0,.target=2,.exit=AIR_JNZ},
                     {.start=6,.end=7,.result=6,.exit=AIR_RET},
                     {.start=7,.end=10,.result=9,.exit=AIR_RET}};
  AirVar vars[]={{AIR_U64,2},{AIR_U64,2},{AIR_U64,1}};
  uint8_t param_f64[2]={0};
  for(unsigned test=0;test<7;test++) {
    AirValue v[10];memcpy(v,original,sizeof v);
    AirVar homes[3];memcpy(homes,vars,sizeof homes);
    AirBlock bb[3];memcpy(bb,blocks,sizeof bb);
    AirFunction f={.v=v,.nv=10,.vars=homes,.nvars=3,.block=bb,.nb=3,
      .argc=2,.param_f64=param_f64,.is_aot=1};
    if(test==1)v[9].op=AIR_SUB; /* distinct operation */
    if(test==2)v[9].type=AIR_I64; /* distinct result type */
    if(test==3){v[4].op=v[9].op=AIR_SUB;} /* operand order matters */
    if(test==4){bb[0].end=4;bb[1].start=4;
      v[4]=V(IMM,0,0,6);v[5]=V(VSET,4,0,2);} /* no dominating store */
    if(test==5){bb[0].end=5;bb[1].start=5;v[5]=V(IMM,0,0,7);
      v[6]=V(VSET,5,0,2);bb[1].result=5;}
    if(test==6){bb[0].end=7;bb[1].start=bb[1].end=7;
      v[6]=V(VSET,1,0,2);bb[1].exit=AIR_TRAP;} /* carrier overwritten */
    assert(air_valid(&f));
    unsigned before=f.nv, slots=f.nvars;
    assert(air_gvn_existing_slots(&f)==(test==0));
    assert(f.nv==before && f.nvars==slots && air_valid(&f));
    if(test==0){
      assert(v[9].op==AIR_VGET && v[9].imm==2 && homes[2].uses==2);
      assert(!air_gvn_existing_slots(&f));
      for(uint64_t a=0;a<513;a++){
        uint64_t args[]={a,a*UINT64_C(0x9e3779b97f4a7c15)+1},out=0;
        assert(air_interpret_scalar(&f,args,2,100,&out)==AIR_INTERPRET_OK);
        assert(out==(a?args[0]*args[1]:7));
      }
    }
  }
  puts("dom-GVN: 7 IR controls, 513 independent unsigned outputs");
}
