#undef NDEBUG
#include <assert.h>
#include "air/air.h"
#include "air/tier.h"
#include "air/block_dominated_facts.h"

#define N(x) (sizeof(x)/sizeof(*(x)))
#define V(o,x,y,l,m) {.op=AIR_##o,.type=AIR_U64,.a=x,.b=y,.imm=l,.aux=m}
#define B(s,e,t,r,j) {.start=s,.end=e,.exit=AIR_##t,.result=r,.target=j}

static void guards(void){
  AirValue v[]={V(ARG,0,0,0,0),V(VSET,0,0,0,0),V(IMM,0,0,0,0),
                V(VGET,0,0,0,0),V(ZERO,3,0,0,0),V(IMM,0,0,8,0),V(IMM,0,0,9,0)};
  AirBlock b[]={B(0,2,JNZ,0,2),B(2,3,RET,2,0),B(3,3,NEXT,0,0),
                B(3,5,JNZ,4,5),B(5,6,RET,5,0),B(6,7,RET,6,0)};
  AirVar vars[]={{.type=AIR_U64,.uses=2}};
  unsigned char abi[1]={0};
  AirFunction f={.v=v,.nv=N(v),.block=b,.nb=N(b),.vars=vars,.nvars=1,
                 .param_f64=abi,.argc=1};
  AirDominatedFacts d;
  assert(air_df_analyze(&f,&d)&&d.fold==air_cfg_bit(3)&&!d.taken);
  /* x=1<<32 takes the first edge, but the narrowed condition is false. */
  v[4]=(AirValue){.op=AIR_COPY,.type=AIR_U32,.a=3};
  assert(air_valid(&f)&&!air_df_analyze(&f,&d));
  v[4]=(AirValue)V(COPY,3,0,0,0);
  assert(air_df_analyze(&f,&d)&&d.taken==air_cfg_bit(3));
  b[3].result=3;
  assert(air_df_analyze(&f,&d)&&d.taken==air_cfg_bit(3));
  b[0].target=1; /* Same-destination arms cannot name a fact. */
  b[1]=(AirBlock)B(2,3,NEXT,0,0);
  assert(air_valid(&f)&&!air_df_analyze(&f,&d));
  b[0].target=2; /* Both outcomes join before the query. */
  assert(air_valid(&f)&&!air_df_analyze(&f,&d));
  b[1]=(AirBlock)B(2,3,RET,2,0);
  f.has_setjmp=1;
  assert(!air_df_analyze(&f,&d));
}

static void fields(void){
  /* A zero-trip exit, one seed outside the loop, a write-through
   * decrement, a second read at the exit and another potentially
   * overlapping write. No memory operation may move past the guard. */
  AirValue v[]={
    V(ARG,0,0,0,0),V(VSET,0,0,0,0),V(ARG,0,0,1,0),V(VSET,2,0,1,0),
    V(IMM,0,0,0,0),
    V(VGET,0,0,0,0),V(LOAD,5,0,0,8),
    V(VGET,0,0,0,0),V(LOAD,7,0,0,8),V(IMM,0,0,1,0),V(SUB,8,9,0,0),
    V(STORE,7,10,0,8),V(IMM,0,0,8,0),V(ADD,7,12,0,0),V(STORE,13,9,0,1),
    V(VGET,0,0,0,0),V(LOAD,15,0,0,8)
  };
  AirBlock b[]={B(0,4,JNZ,0,2),B(4,5,RET,4,0),B(5,7,NEXT,0,0),
                B(7,15,JNZ,10,3),B(15,17,RET,16,0)};
  AirVar vars[]={{.type=AIR_U64,.uses=4},{.type=AIR_U64,.uses=1}};
  unsigned char abi[2]={0};
  AirFunction f={.v=v,.nv=N(v),.block=b,.nb=N(b),.vars=vars,.nvars=N(vars),
                 .param_f64=abi,.argc=2};
  AirDominatedFacts d;
  AirDfField p;
  assert(air_df_analyze(&f,&d));
  assert(air_df_field(&f,&d,2,6,&p)&&p.reads==2&&p.writes==1);
  AirFunction trial;
  unsigned homes,reads,threads;
  assert(air_function_clone(&f,&trial));
  assert(air_df_apply(&trial,&d,&homes,&reads,&threads));
  assert(homes==1&&reads==2&&!threads&&trial.block[2].start==5);
  unsigned stores=0,loads=0;
  for(unsigned i=0;i<trial.nv;i++){
    stores+=trial.v[i].op==AIR_STORE;
    loads+=trial.v[i].op==AIR_LOAD;
  }
  assert(stores==2&&loads==1&&trial.v[6].op==AIR_LOAD);
  air_function_free(&trial);

  v[12].imm=7;
  assert(!air_df_field(&f,&d,2,6,&p));
  v[12].imm=UINT64_MAX;v[14].aux=2;
  assert(!air_df_field(&f,&d,2,6,&p));
  v[12].imm=8;v[14].aux=1;
  v[13]=(AirValue)V(VGET,0,0,1,0);
  assert(air_df_analyze(&f,&d)&&!air_df_field(&f,&d,2,6,&p));
  v[13]=(AirValue)V(ADD,7,12,0,0);
  v[11].aux=4;
  assert(!air_df_field(&f,&d,2,6,&p));
  v[11].aux=8;
  v[8].aux|=AIR_MEM_VOLATILE;
  assert(!air_df_analyze(&f,&d));
  v[8].aux=8;
  v[14]=(AirValue)V(VSET,10,0,0,0);
  assert(air_df_analyze(&f,&d)&&!d.arg[0]&&!air_df_field(&f,&d,2,6,&p));
}

int main(void){
  guards();
  fields();
  return 0;
}
