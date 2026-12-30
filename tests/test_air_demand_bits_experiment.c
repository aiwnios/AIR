#undef NDEBUG
#define AIR_EXPERIMENTAL_DEMAND_BITS 1
#include "air/block_demand_bits.h"
#include "air/interpret.h"
#include <assert.h>
#include <stdio.h>

#define V(OP,...) (AirValue){.op=AIR_##OP,.type=AIR_U64,__VA_ARGS__}
static uint64_t mix(uint64_t *s){*s^=*s<<13;*s^=*s>>7;*s^=*s<<17;return *s;}
int main(void){
  air_db_policy=2;
  unsigned cases=0,proven=0;uint64_t rng=UINT64_C(0xe4f916e34a565f76);
  for(unsigned seed=0;seed<5;seed++)for(unsigned method=0;method<14;method++){
    AirValue v[11]={V(ARG,.imm=0),V(ARG,.imm=1),V(IMM,.imm=UINT64_MAX^255),V(IMM,.imm=255),V(IMM,.imm=7),V(IMM,.imm=0)};
    switch(seed){
    case 0:v[6]=V(ZEXT,.a=0,.aux=1);break;
    case 1:v[6]=V(SEXT,.a=0,.aux=1);break;
    case 2:v[6]=V(AND,.a=0,.b=3);break;
    case 3:v[6]=V(OR,.a=0,.b=2);break;
    case 4:v[6]=V(XOR,.a=0,.b=2);break;
    }
    unsigned n=9,result=8;int expect=1;
    switch(method){
    case 0:v[7]=V(ADD,.a=6,.b=1);break;
    case 1:v[7]=V(SUB,.a=1,.b=6);break;
    case 2:v[7]=V(MUL,.a=6,.b=1);break;
    case 3:v[7]=V(NEG,.a=6);break;
    case 4:v[7]=V(BNOT,.a=6);break;
    case 5:v[7]=V(SHL,.a=6,.b=4);break;
    case 6:v[7]=V(SHR,.a=6,.b=4);expect=0;break;
    case 7:v[7]=V(SAR,.a=6,.b=4);expect=0;break;
    case 8:v[7]=V(SHL,.a=6,.b=1);expect=0;break;
    case 9:v[7]=V(UDIV,.a=6,.b=4);expect=0;break;
    case 10:v[7]=V(ICMP,.a=6,.b=1,.aux=AIR_CC_EQ);v[7].type=AIR_BOOL;expect=0;break;
    case 11:v[7]=V(ADD,.a=6,.b=1);break;
    case 12:v[7]=V(COPY,.a=6);expect=0;break;
    case 13:v[7]=V(ADD,.a=6,.b=1);expect=0;break;
    }
    v[8]=V(AND,.a=7,.b=3);
    if(method==10||method==12){result=7;v[8]=V(NOP,.a=0);}
    if(method==11||method==13){v[8]=V(STORE,.a=5,.b=7,.aux=method==11?1:8);v[9]=V(LOAD,.a=5,.aux=method==11?1:8);n=10;result=9;}
    AirValue old[11];memcpy(old,v,sizeof old);
    AirBlock block={.start=0,.end=n,.exit=AIR_RET,.result=result};AirFunction f={.v=v,.nv=n,.block=&block,.nb=1,.argc=2};AirFunction ref=f;ref.v=old;
    AirAllocation a={0};assert(air_valid(&f)&&air_reserve_values(&f,&a));air_liveness_block(&f,&a,&block);
    AirDemandBitsStats census=air_demand_bits(&f,&a,1);assert(!census.removed&&memcmp(v,old,sizeof v)==0);
    AirDemandBitsStats opt=air_demand_bits(&f,&a,2);assert(opt.removed==census.ext+census.mask);assert(air_valid(&f));
    if(expect){assert(v[6].op==AIR_NOP);proven++;}else assert(v[6].op==old[6].op);
    for(unsigned i=0;i<256;i++){
      uint64_t args[]={mix(&rng),mix(&rng)},r1=0,r2=0;
      if(i<16)args[0]=i&1?UINT64_MAX:UINT64_C(1)<<(4*i);
      assert(air_interpret_memory(&ref,args,2,100,16,&r1)==AIR_INTERPRET_OK);
      assert(air_interpret_memory(&f,args,2,100,16,&r2)==AIR_INTERPRET_OK);assert(r1==r2);cases++;
    }
    free(a.last);free(a.reg);free(a.spill);
  }
  /* A second full observer vetoes a producer even when another user consumes
     only the low byte. Backedge VSET/VGET are opaque, not guessed phis. */
  for(unsigned test=0;test<3;test++){
    AirValue v[]={V(ARG,.imm=0),V(ZEXT,.a=0,.aux=1),V(IMM,.imm=255),V(AND,.a=1,.b=2),V(ADD,.a=1,.b=3),V(VGET,.imm=0)};
    AirBlock blocks[]={{.start=0,.end=5,.exit=AIR_RET,.result=4},{.start=5,.end=6,.exit=AIR_RET,.result=5}};
    AirVar vars[]={{.type=AIR_U64}};
    AirCallArg args[]={{.val=1}};AirCall call={.arg_start=0,.nargs=1,.is_short=1};
    AirFunction f={.v=v,.nv=5,.block=blocks,.nb=1,.argc=1};
    if(test==1){v[4]=V(VSET,.a=1,.imm=0);blocks[0].exit=AIR_NEXT;blocks[0].result=0;f.nv=6;f.nb=2;f.vars=vars;f.nvars=1;}
    if(test==2){v[4]=V(CALL,.aux=0);f.calls=&call;f.ncalls=1;f.call_args=args;f.ncall_args=1;}
    AirAllocation a={0};assert(air_valid(&f)&&air_reserve_values(&f,&a));for(unsigned k=0;k<f.nb;k++)air_liveness_block(&f,&a,blocks+k);
    (void)air_demand_bits(&f,&a,2);assert(v[1].op==AIR_ZEXT&&air_valid(&f));free(a.last);free(a.reg);free(a.spill);
  }
  /* Two chained candidate masks both remove; no references to a killed ID
     survive, no sign bit or narrow store semantics are silently changed. */
  {
    AirValue v[]={V(ARG,.imm=0),V(ZEXT,.a=0,.aux=1),V(SEXT,.a=1,.aux=1),V(IMM,.imm=255),V(AND,.a=2,.b=3)};
    AirBlock b={.start=0,.end=5,.exit=AIR_RET,.result=4};AirFunction f={.v=v,.nv=5,.block=&b,.nb=1,.argc=1};AirAllocation a={0};assert(air_valid(&f)&&air_reserve_values(&f,&a));air_liveness_block(&f,&a,&b);AirDemandBitsStats r=air_demand_bits(&f,&a,2);assert(r.removed==2&&v[1].op==AIR_NOP&&v[2].op==AIR_NOP&&v[4].a==0&&air_valid(&f));free(a.last);free(a.reg);free(a.spill);
  }
  printf("%u differential cases; %u positive graph shapes; 3 multiuse/ABI/slot negatives; 1 chained positive\n",cases,proven);return 0;
}
