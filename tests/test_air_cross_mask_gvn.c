#undef NDEBUG
#include <assert.h>
#include <stdio.h>
#include "air/block_cross_ssa.h"
#include "air/interpret.h"
#define V(o,A,B,I,X) (AirValue){.op=AIR_##o,.type=AIR_U64,.a=A,.b=B,.imm=I,.aux=X}
static uint64_t interpret(AirFunction *f,uint64_t x){uint64_t o=0;assert(air_interpret_scalar(f,&x,1,1000,&o)==AIR_INTERPRET_OK);return o;}
static unsigned random_state=17;
static unsigned next(void){random_state=random_state*1664525u+1013904223u;return random_state;}
int main(void){
  unsigned cases=0;
  for(unsigned k=0;k<256;k++)for(unsigned on=0;on<2;on++)for(unsigned mismatch=0;mismatch<2;mismatch++)for(unsigned signedness=0;signedness<2;signedness++){
    uint64_t mask=((uint64_t)next()<<32)|next();
    const int tags[]={0,1,2,4,8};int tag1=tags[k%5],tag2=tags[(k/5)%5];
    AirValue v[]={V(ARG,0,0,0,0),V(VSET,0,0,0,0),V(IMM,0,0,mask,tag1),V(AND,0,2,0,0),V(VGET,0,0,0,0),V(IMM,0,0,mask^mismatch,tag2),V(AND,4,5,0,0),V(VGET,0,0,0,0),V(IMM,0,0,mask,tag2),V(AND,7,8,0,0)};
    AirBlock b[]={{.end=4,.exit=AIR_JNZ,.result=3,.target=2},{.start=4,.end=7,.exit=AIR_RET,.result=6},{.start=7,.end=10,.exit=AIR_RET,.result=9}};
    AirVar vars[]={{AIR_U64,3}}; AirCrossSource source[]={{1,1,AIR_U64,1,64,1}};
    if(signedness){for(unsigned j=0;j<10;j++)v[j].type=AIR_I64;vars[0].type=AIR_I64;source[0].type=AIR_I64;source[0].is_unsigned=0;}
    AirFunction f={.block=b,.nb=3,.v=v,.nv=10,.argc=1,.vars=vars,.nvars=1,.is_aot=1};
    AirCross x={.native_mask_gvn=on}; AirCrossRequest r={.source=source,.count=1}; AirCrossLower l={0};
    assert(air_valid(&f));assert(air_cross_build(&x,&f,&r));
    assert(x.value[7].root==(on&&!mismatch?4:7));assert(x.value[10].root==(on?4:10));
    assert(air_cross_lower(&x,&l));
    for(unsigned j=0;j<16;j++){uint64_t in=((uint64_t)next()<<32)|next();assert(interpret(&l.out,in)==(in&(in&mask?mask:mask^mismatch)));}
    air_cross_dispose(&l);air_cross_free(&x);cases+=16;
  }
  /* Tagged numeric width exact, symbolic/relocation, bad aux, wrong width,
   * and wrap flags are never admitted by the new predicate. */
  AirValue x=V(IMM,0,0,UINT64_MAX,4);assert(air_cross_mask_literal(&x));
  x.symbol_kind=AIR_SYMBOL_X64_GOTPCRELX;assert(!air_cross_mask_literal(&x));x.symbol_kind=0;
  x.aux=3;assert(!air_cross_mask_literal(&x));x.aux=4;x.type=AIR_U32;assert(!air_cross_mask_literal(&x));x.type=AIR_I64;
  x.flags=AIR_FLAG_NSW;assert(!air_cross_mask_literal(&x));x.flags=0;assert(air_cross_mask_literal(&x));
  AirValue n[]={V(ARG,0,0,0,0),V(VSET,0,0,0,0),V(VGET,0,0,0,0),V(IMM,0,0,~1ULL,4),V(AND,2,3,0,0),V(VGET,0,0,0,0),V(IMM,0,0,~1ULL,4),V(AND,5,6,0,0)};
  AirBlock nb[]={{.end=2,.exit=AIR_JNZ,.result=0,.target=2},{.start=2,.end=5,.exit=AIR_RET,.result=4},{.start=5,.end=8,.exit=AIR_RET,.result=7}};
  AirVar vars[]={{AIR_U64,3}};AirCrossSource source[]={{1,1,AIR_U64,1,64,1}};
  AirFunction f={.block=nb,.nb=3,.v=n,.nv=8,.argc=1,.vars=vars,.nvars=1,.is_aot=1};
  AirCross c={.native_mask_gvn=1};AirCrossRequest req={.source=source,.count=1};assert(air_valid(&f)&&air_cross_build(&c,&f,&req));assert(c.value[5].root==5&&c.value[8].root==8);air_cross_free(&c);
  printf("%u independent native mask semantics, typed and sibling negatives pass\n",cases);
}
