#undef NDEBUG
#define _GNU_SOURCE
#define AIR_EXPERIMENT_SSA_FIXEDPOINT 1
#ifndef AIR_EXPERIMENT_SSA_FP_MIN_SEEDS
#define AIR_EXPERIMENT_SSA_FP_MIN_SEEDS 1
#endif
#include "air/air.h"
#include "air/interpret.h"
#include "air/block_cross_ssa.h"
#include "air/block_svec.h"
#include "air/tier.h"
#include "air/x64_layout.h"
#include <assert.h>
#include "air/x64_cross_alloc.h"
#include "air/block_sched.h"
#include "air/x64_ra_ssa.h"
#define V(OP,A,B,I) (AirValue){.op=AIR_##OP,.type=AIR_U64,.a=A,.b=B,.imm=I}
static void loops(void){
 for(unsigned changed=0;changed<2;changed++)for(unsigned on=0;on<2;on++){
  if(on)unsetenv("AIR_NO_SSA_FIXEDPOINT");else setenv("AIR_NO_SSA_FIXEDPOINT","1",1);
  AirValue v[]={V(ARG,0,0,0),V(VSET,0,0,1),V(ARG,0,0,1),V(VSET,2,0,0),
    V(VGET,0,0,1),                 // header
    V(VGET,0,0,0),V(IMM,0,0,0),V(OR,5,6,0), // exit
    V(VGET,0,0,0),V(VGET,0,0,0),V(AND,8,9,0),V(IMM,0,0,1),V(MUL,10,11,0),V(VSET,12,0,0),
    V(VGET,0,0,1),V(IMM,0,0,1),V(SUB,14,15,0),V(VSET,16,0,1)};
  if(changed)v[12].op=AIR_ADD;
  AirBlock b[]={{.end=4,.exit=AIR_NEXT},{.start=4,.end=5,.exit=AIR_JNZ,.result=4,.target=3},
      {.start=5,.end=8,.exit=AIR_RET,.result=7},{.start=8,.end=18,.exit=AIR_JMP,.target=1}};
  AirVar vars[]={{AIR_U64,3},{AIR_U64,4}};AirCrossSource src[]={{1,42,AIR_U64,1,64,1},{2,43,AIR_U64,1,64,1}};
  AirFunction f={.argc=2,.param_f64=(uint8_t[]){0,0},.is_aot=1,.block=b,.nb=4,.v=v,.nv=18,.nvars=2,.vars=vars};
  AirCrossRequest r={.source=src,.count=2,.native_scalar_residency=1};AirCross x={0};AirCrossLower l={0};
  assert(air_cross_build(&x,&f,&r));
  printf("changed=%u on=%u phi=%u root_exit=%u root_body=%u\n",changed,on,x.np,x.value[8].root,x.value[13].root);
  if(on&&AIR_EXPERIMENT_SSA_FP_MIN_SEEDS==1){
   // The exit OR is eliminated before the loop-stable value is resolved.
   assert(x.value[8].root!=8);
   if(!changed)assert(x.value[8].root==3&&x.value[13].root==3&&x.np==1);
   else assert(x.np==2&&x.value[13].root==13);
  }else if(AIR_EXPERIMENT_SSA_FP_MIN_SEEDS>=8||!on){
   assert(x.np==2&&x.value[8].root==8&&x.value[13].root==13);
  }
  X64Ra ra={0};
  assert(x64ra_prepare(&ra,&x,&l)&&air_cross_lower(&x,&l));
  for(uint64_t a=0;a<15;a++)for(uint64_t c=0;c<16;c++){
   uint64_t args[]={a,c*0x123456789abULL},raw,lower;
   assert(air_interpret_scalar(&f,args,2,1000,&raw)==AIR_INTERPRET_OK);
   assert(air_interpret_scalar(&l.out,args,2,1000,&lower)==AIR_INTERPRET_OK);
   assert(raw==lower&&raw==args[1]+(changed?a:0));
  }
  x64ra_free(&ra);air_cross_dispose(&l);air_cross_free(&x);
 }
}


/* Identity matching deliberately preserves all width/sign and effect
 * distinctions. No reassociation or arbitrary folding of symbolic values. */
static void legality(void) {
  AirValue v[]={V(ARG,0,0,0),V(IMM,0,0,0),V(MUL,0,1,0)};
  uint8_t reachable[]={1};
  AirFunction f={.v=v,.nv=3};
  AirCrossValue d[4]={{0},{.root=1,.type=AIR_U64},
    {.root=2,.type=AIR_U64},{.root=3,.type=AIR_U64}};
  AirCross x={.f=&f,.value=d,.graph={.reachable=reachable}};
  assert(air_cross_fp_replacement(&x,3)==2);
  v[1].symbol_kind=1;assert(!air_cross_fp_replacement(&x,3));v[1].symbol_kind=0;
  v[2].aux=1;assert(!air_cross_fp_replacement(&x,3));v[2].aux=0;
  d[1].type=AIR_I64;assert(!air_cross_fp_replacement(&x,3));
  for(unsigned i=1;i<=3;i++)d[i].type=v[i-1].type=AIR_I64;
  assert(air_cross_fp_replacement(&x,3)==2);
  for(unsigned i=1;i<=3;i++)d[i].type=v[i-1].type=AIR_U32;
  assert(!air_cross_fp_replacement(&x,3));
  for(unsigned i=1;i<=3;i++)d[i].type=v[i-1].type=AIR_F64;
  assert(!air_cross_fp_replacement(&x,3));
  for(unsigned i=1;i<=3;i++)d[i].type=v[i-1].type=AIR_U64;
  v[2].op=AIR_SHL;assert(!air_cross_fp_replacement(&x,3));
  v[2].op=AIR_LOAD;assert(!air_cross_fp_replacement(&x,3));
  v[2].op=AIR_STORE;assert(!air_cross_fp_replacement(&x,3));
}
static void effect_root(void) {
 AirValue v[]={V(ARG,0,0,0),V(LOAD,0,0,0),V(IMM,0,0,0),V(MUL,1,2,0)};
 v[1].aux=8;
 AirBlock b[]={{.end=4,.exit=AIR_RET,.result=3}};
 AirFunction f={.argc=1,.param_f64=(uint8_t[]){0},.is_aot=1,.block=b,.nb=1,.v=v,.nv=4};
 AirCrossRequest rq={.native_scalar_residency=1};AirCross x={0};
 unsetenv("AIR_NO_SSA_FIXEDPOINT");
 /* Loads that can trap remain rooted even though their data result is
  * annihilated. AIR's ordinary prune seeds them as side effects. */
 assert(air_cross_build(&x,&f,&rq));
 assert(x.value[4].root==(AIR_EXPERIMENT_SSA_FP_MIN_SEEDS==1?3u:4u) && (x.live[2]&AIR_CROSS_USE));
 air_cross_free(&x);
}
/* Every early seed is queued before the graph is complete. A subsequent
 * alias splice must preserve its survivor's queue bit; the last consumer
 * gets links from many aliases. This exercises the compact ring even if
 * the useful root never appears in the original high-ID worklist. */
static void queue_stress(void) {
 enum {N=4096};
 AirValue *v=calloc(N,sizeof *v);AirCrossValue *d=calloc(N+1,sizeof *d);
 assert(v&&d);
 v[0]=V(ARG,0,0,0);v[1]=V(IMM,0,0,0);
 for(unsigned i=2;i<N;i++) {
   /* Mix an immediately neutral subtraction with an idempotent op that
    * becomes actionable only after distinct chains merge. */
   v[i]=(i&7)==7?V(AND,i-1,i-2,0):V(SUB,i-1,1,0);
   if(i==2)v[i].a=0;
 }
 for(unsigned i=1;i<=N;i++)d[i]=(AirCrossValue){.type=AIR_U64,.root=i,.name=i};
 AirFunction f={.v=v,.nv=N};AirCrossRequest req={.native_scalar_residency=1};
 uint8_t reachable[]={1};
 AirCross x={.f=&f,.request=&req,.value=d,.graph={.reachable=reachable}};
 air_cross_fixedpoint(&x);
 for(unsigned i=3;i<=N;i++)assert(d[i].root==1);
 free(d);free(v);
}
/* Threshold rejection must not change any root or congruence name,
 * even when a read-only query traverses a deliberately chained alias.
 * The real post-rename path already has direct roots; this adversarial
 * synthetic view catches an accidental compression in the admission scan. */
static void seed_boundary(void) {
 unsigned need=AIR_EXPERIMENT_SSA_FP_MIN_SEEDS;
 for(unsigned seeds=need-1;seeds<=need;seeds++){
  unsigned n=seeds+4;
  AirValue *v=calloc(n,sizeof *v);AirCrossValue *d=calloc(n+1,sizeof *d);
  AirCrossValue *before=calloc(n+1,sizeof *before);
  assert(v&&d&&before);
  v[0]=V(ARG,0,0,0);v[1]=V(IMM,0,0,0);v[2]=V(COPY,0,0,0);v[3]=V(COPY,2,0,0);
  for(unsigned i=4;i<n;i++)v[i]=V(SUB,3,1,0);
  for(unsigned i=1;i<=n;i++)d[i]=(AirCrossValue){.type=AIR_U64,.root=i,.name=i};
  d[3].root=1;d[4].root=3;
  memcpy(before,d,(n+1)*sizeof *d);
  AirFunction f={.v=v,.nv=n};AirCrossRequest req={.native_scalar_residency=1};
  uint8_t reachable[]={1};
  AirCross x={.f=&f,.request=&req,.value=d,.graph={.reachable=reachable}};
  air_cross_fixedpoint(&x);
  if(seeds<need)assert(!memcmp(before,d,(n+1)*sizeof *d));
  else for(unsigned i=5;i<=n;i++)assert(d[i].root==1);
  free(before);free(d);free(v);
 }
}
int main(void){loops();legality();effect_root();queue_stress();seed_boundary();return 0;}
