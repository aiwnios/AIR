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
static void literal_policy(AirFunction *f,int on){
  AirFeatures features=f->features;
  air_features_set(&features,AIR_OPT_FEATURE_CROSS_FIXEDPOINT_LITERALS,on);
  air_function_set_features(f,features);
}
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
/* Real materialization at a stable ID re-enqueues its consumers. The
 * original scheduled function must be restored byte-for-byte on either
 * successful lowering or an abandoned trial. */
static void literal_worklist(void) {
  enum {N=19};
  AirValue v[N],before[N];
  v[0]=V(IMM,0,0,7);v[1]=V(IMM,0,0,13);v[2]=V(IMM,0,0,3);
  for(unsigned i=3;i<11;i++)v[i]=V(ADD,0,1,0);
  v[11]=V(MUL,10,2,0);v[12]=V(SUB,11,11,0);
  v[13]=V(ADD,11,12,0);v[14]=V(XOR,13,1,0);v[15]=V(ADD,14,2,0);
  v[16]=V(ICMP,15,0,0);v[16].type=AIR_BOOL;v[16].aux=AIR_CC_UGT;
  v[17]=V(SELECT,16,15,0);v[17].c=0;v[18]=V(ADD,17,2,0);
  memcpy(before,v,sizeof v);
  AirBlock b[]={{.end=N,.exit=AIR_RET,.result=N-1}};
  AirFunction f={.v=v,.nv=N,.block=b,.nb=1,.is_aot=1};
  for(unsigned on=0;on<2;on++) {
    literal_policy(&f,on);
    AirCrossRequest rq={.native_scalar_residency=1};AirCross x={0};AirCrossLower l={0};
    x.fp_mutable=v;
    assert(air_cross_build(&x,&f,&rq));
    if(on) {
      assert(x.fp_undo&&x.f==&f&&x.f->v[11].op==AIR_IMM&&x.f->v[11].imm==60);
      assert(x.f->v[12].op==AIR_IMM&&x.f->v[12].imm==0);
      assert(x.value[14].root==12); /* after dirty zero propagation */
      assert(x.f->v[15].op==AIR_IMM&&x.f->v[15].imm==(60^13)+3);
      assert(x.f->v[16].op==AIR_IMM&&x.f->v[16].imm==1);
      assert(x.value[18].root==16&&x.f->v[18].op==AIR_IMM);
      assert(!x.live[1]&&!x.live[2]&&!x.live[3]); /* final DCE prunes dependencies */
    } else assert(!x.fp_undo&&x.f==&f&&!memcmp(v,before,sizeof v));
    X64Ra ra={0};assert(x64ra_prepare(&ra,&x,&l)&&air_cross_lower(&x,&l));
    uint64_t raw,lower;
    AirFunction original=f;original.v=before;
    assert(air_interpret_scalar(&original,NULL,0,100,&raw)==AIR_INTERPRET_OK);
    assert(air_interpret_scalar(&l.out,NULL,0,100,&lower)==AIR_INTERPRET_OK);
    assert(raw==lower&&raw==(60^13)+6);
    x64ra_free(&ra);air_cross_dispose(&l);air_cross_free(&x);
    assert(!memcmp(v,before,sizeof v));
  }
  /* A read-only builder cannot borrow mutable instructions implicitly. */
  AirCrossRequest rq={.native_scalar_residency=1};AirCross x={0};
  literal_policy(&f,1);
  assert(air_cross_build(&x,&f,&rq)&&!x.fp_undo&&!memcmp(v,before,sizeof v));
  air_cross_free(&x);
  /* A native trial may be declined before lowering. Restore on disposal. */
  x.fp_mutable=v;assert(air_cross_build(&x,&f,&rq)&&x.fp_nundo);
  air_cross_free(&x);assert(!memcmp(v,before,sizeof v));

}
/* Annihilating an SSA value is not permission to remove evaluation of a
 * potentially trapping load. The ordinary effect-root sweep must still
 * retain the load after the new literal mutation and rollback. */
static void literal_effect(void){
  enum {N=13}; AirValue v[N],before[N];
  v[0]=V(ARG,0,0,0);v[1]=V(LOAD,0,0,0);v[1].aux=8;
  v[2]=V(IMM,0,0,3);v[3]=V(IMM,0,0,5);
  for(unsigned i=4;i<12;i++)v[i]=V(ADD,2,3,0);
  v[12]=V(XOR,1,1,0);memcpy(before,v,sizeof v);
  AirBlock b[]={{.end=N,.exit=AIR_RET,.result=N-1}};
  AirFunction f={.v=v,.nv=N,.block=b,.nb=1,.argc=1,.is_aot=1,.param_f64=(uint8_t[]){0}};
  AirCrossRequest rq={.native_scalar_residency=1};AirCross x={.fp_mutable=v};
  literal_policy(&f,1);
  assert(air_cross_build(&x,&f,&rq)&&v[12].op==AIR_IMM&&v[12].imm==0);
  assert(x.live[2]&AIR_CROSS_USE);
  air_cross_free(&x);assert(!memcmp(v,before,sizeof v));

}
/* A constant comparison can make a branch eligible for a later topology
 * repair. This phase only discovers it; CFG and phi edge indexing remain
 * unchanged until a separate, certified CFG transaction. */
static void literal_exit_census(void){
  enum {N=13}; AirValue v[N],before[N];
  v[0]=V(IMM,0,0,7);v[1]=V(IMM,0,0,13);
  for(unsigned i=2;i<10;i++)v[i]=V(ADD,0,1,0);
  v[10]=V(ICMP,9,1,0);v[10].type=AIR_BOOL;v[10].aux=AIR_CC_UGT;
  v[11]=V(IMM,0,0,10);v[12]=V(IMM,0,0,20);memcpy(before,v,sizeof v);
  AirBlock b[]={{.end=11,.exit=AIR_JNZ,.result=10,.target=2},
    {.start=11,.end=12,.exit=AIR_RET,.result=11},{.start=12,.end=13,.exit=AIR_RET,.result=12}};
  AirBlock old[3];memcpy(old,b,sizeof b);
  AirFunction f={.v=v,.nv=N,.block=b,.nb=3,.is_aot=1};
  for(unsigned on=0;on<2;on++){
    literal_policy(&f,on);
    AirCrossRequest rq={.native_scalar_residency=1};AirCross x={.fp_mutable=v};
    assert(air_cross_build(&x,&f,&rq));unsigned jnz,sw;air_cross_fp_const_exits(&x,&jnz,&sw);
    assert(jnz==on&&!sw&&!memcmp(b,old,sizeof b));
    AirCrossLower l={0};X64Ra ra={0};assert(x64ra_prepare(&ra,&x,&l)&&air_cross_lower(&x,&l));
    uint64_t result;assert(air_interpret_scalar(&l.out,NULL,0,100,&result)==AIR_INTERPRET_OK&&result==20);
    x64ra_free(&ra);air_cross_dispose(&l);air_cross_free(&x);
    assert(!memcmp(v,before,sizeof v)&&!memcmp(b,old,sizeof b));
  }

}
/* Equal constants on distinct predecessor definitions are facts, not a
 * fabricated dominating definition. The fact flows to extension, shift and
 * predicate consumers. Different predecessors must never be merged. */
static void literal_phi_facts(void){
  enum {N=21};
  for(unsigned same=0;same<2;same++){
    AirValue v[N],before[N];v[0]=V(ARG,0,0,0);
    v[1]=V(IMM,0,0,7);v[2]=V(IMM,0,0,13);
    for(unsigned i=3;i<11;i++)v[i]=V(ADD,1,2,0);
    v[11]=V(IMM,0,0,0x80);v[12]=V(VSET,11,0,0);
    v[13]=V(IMM,0,0,same?0x80:0x81);v[14]=V(VSET,13,0,0);
    v[15]=V(VGET,0,0,0);v[16]=V(SEXT,15,0,0);v[16].aux=1;
    v[17]=V(IMM,0,0,1);v[18]=V(SHL,16,17,0);
    v[19]=V(IMM,0,0,UINT64_MAX-255);v[20]=V(ICMP,18,19,0);
    v[20].type=AIR_BOOL;v[20].aux=AIR_CC_EQ;memcpy(before,v,sizeof v);
    AirBlock b[]={{.end=11,.exit=AIR_JNZ,.result=0,.target=2},
      {.start=11,.end=13,.exit=AIR_JMP,.target=3},{.start=13,.end=15,.exit=AIR_NEXT},
      {.start=15,.end=N,.exit=AIR_RET,.result=N-1}};
    AirVar vars[]={{AIR_U64,3}};AirCrossSource src[]={{1,42,AIR_U64,1,64,1}};
    AirFunction f={.argc=1,.param_f64=(uint8_t[]){0},.is_aot=1,.block=b,.nb=4,.v=v,.nv=N,.nvars=1,.vars=vars};
    AirCrossRequest rq={.source=src,.count=1,.native_scalar_residency=1};AirCross x={.fp_mutable=v};
    literal_policy(&f,1);
    assert(air_cross_build(&x,&f,&rq));
    if(same){
      assert(x.fp_phi_bits&&x.fp_phi_n>=2&&air_cross_fp_phi_known(&x)[1]&&x.fp_phi_bits[1]==0x80);
      assert(v[16].op==AIR_IMM&&v[16].imm==UINT64_MAX-127);
      assert(v[18].op==AIR_IMM&&v[18].imm==UINT64_MAX-255);
      assert(v[20].op==AIR_IMM&&v[20].imm==1&&!x.np);
    }else assert(!x.fp_phi_bits&&v[16].op==AIR_SEXT&&v[18].op==AIR_SHL&&x.np==1);
    AirCrossLower l={0};X64Ra ra={0};assert(x64ra_prepare(&ra,&x,&l)&&air_cross_lower(&x,&l));
    AirFunction orig=f;orig.v=before;
    for(uint64_t a=0;a<2;a++){
      uint64_t raw,lower;assert(air_interpret_scalar(&orig,&a,1,100,&raw)==AIR_INTERPRET_OK);
      assert(air_interpret_scalar(&l.out,&a,1,100,&lower)==AIR_INTERPRET_OK&&raw==lower);
      assert(raw==(same||!a));
    }
    x64ra_free(&ra);air_cross_dispose(&l);air_cross_free(&x);assert(!memcmp(v,before,sizeof v));
  }

}
static void literal_shift_legality(void){
  AirValue v[]={V(IMM,0,0,UINT64_C(0x8000000000000000)),V(IMM,0,0,64),V(SHR,0,1,0)};
  AirFunction f={.v=v,.nv=3};AirCrossValue d[4]={{0},{.root=1,.type=AIR_U64},{.root=2,.type=AIR_U64},{.root=3,.type=AIR_U64}};
  uint8_t reachable[]={1};AirCross x={.f=&f,.value=d,.graph={.reachable=reachable}};uint64_t bits;
  assert(!air_cross_fp_constant_mode(&x,3,0,&bits));v[1].imm=63;
  assert(air_cross_fp_constant_mode(&x,3,0,&bits)&&bits==1);
  v[0].symbol_kind=1;assert(!air_cross_fp_constant_mode(&x,3,0,&bits));
}
int main(void){loops();legality();effect_root();queue_stress();seed_boundary();literal_worklist();literal_effect();literal_exit_census();literal_phi_facts();literal_shift_legality();return 0;}
