#undef NDEBUG
#include <assert.h>
#include <stdio.h>
#include <math.h>
#include "air/x64_icache_layout.h"
static void check_diffs(void) {
  unsigned n=0;
  for(unsigned s=0;s<128;s++)
  for(unsigned len=0;len<130;len++)
  for(unsigned gap=0;gap<66;gap++) {
    AirX64BucketCost c={0};
    air_x64_bucket_lines(&c,s,len,3);
    if(len)air_x64_bucket_share(&c,s+len-1,s+len-1+gap,3);
    double v=0;
    for(unsigned ph=0;ph<64;ph++) {
      v+=c.dif[ph];
      double expected=0;
      if(len) {
        expected=3.0*((s+len-1+ph)/64-(s+ph)/64+1);
        expected-=3.0*((s+len-1+ph)/64==(s+len-1+gap+ph)/64);
      }
      assert(v==expected);
    }
    n++;
  }
  printf("phase difference oracle: %u exact span/transition cases\n",n);
}
static uint32_t rng=123;
static uint32_t rnd(void){rng=rng*1664525u+1013904223u;return rng;}
/* Direct scalar independent per-phase oracle, separate from the circular
 * accumulator. This also verifies actual terminator path and extra JMP cost. */
static void check_cost(const AirFunction *f, AirX64BucketNode *n, const unsigned *o) {
  AirX64BucketCost c;assert(air_x64_bucket_cost(f,n,o,&c));
  unsigned offsets[16],sz=0;
  unsigned next[16],term[16],ft[16],tk[16];
  double turn=0;
  for(unsigned i=0;i<f->nb;i++){
    unsigned u=o?o[i]:i;
    next[u]=i+1<f->nb?(o?o[i+1]:i+1):UINT32_MAX;
    offsets[u]=sz;
    ft[u]=tk[u]=UINT32_MAX;
    const AirBlock *b=&f->block[u];
    switch(b->exit){
      case AIR_JNZ:
        ft[u]=u+1;tk[u]=b->target;
        if(next[u]==tk[u]&&n[tk[u]].weight>n[ft[u]].weight){unsigned t=ft[u];ft[u]=tk[u];tk[u]=t;}
        term[u]=6+(ft[u]!=next[u]?5:0);break;
      case AIR_NEXT: case AIR_JMP:
        ft[u]=b->exit==AIR_NEXT?u+1:b->target;term[u]=ft[u]==next[u]?0:5;break;
      default:term[u]=0;break;
    }
    sz+=n[u].body+term[u];
  }
  assert(c.bytes==sz);
  for(unsigned u=0;u<f->nb;u++){
    double w=n[u].weight;
    if(tk[u]!=UINT32_MAX){
      double q=n[u].prob;
      if(tk[u]!=f->block[u].target)q=1-q;
      turn+=w*(q+(ft[u]==next[u]?0:1-q));
    }else if(ft[u]!=UINT32_MAX&&ft[u]!=next[u])turn+=w;
  }
  assert(fabs(c.taken-turn)<1e-6);
  double actual=0;
  for(unsigned phase=0;phase<64;phase++){
    actual+=c.dif[phase];
    double want=0;
    for(unsigned u=0;u<f->nb;u++){
      unsigned lo=offsets[u]+phase;
      double w=n[u].weight,wt=0;
      if(tk[u]!=UINT32_MAX){
        unsigned end=lo+n[u].body+6-1;
        double q=n[u].prob;if(tk[u]!=f->block[u].target)q=1-q;
        wt=q*w;
        want+=wt*((end/64-lo/64+1)-((offsets[tk[u]]+phase)/64==end/64));
      }
      unsigned len=n[u].body+term[u];
      if(len){
        unsigned end=lo+len-1;
        unsigned share=ft[u]!=UINT32_MAX&&(offsets[ft[u]]+phase)/64==end/64;
        want+=(w-wt)*(end/64-lo/64+1-share);
      }
    }
    assert(fabs(want-actual)<1e-5);
  }
}
static void check_cfg(void) {
  unsigned accepted=0;
  for(unsigned trial=0;trial<10000;trial++) {
    unsigned nb=3+rnd()%14;
    AirBlock b[16]={0};
    uint32_t counts[16]={0};
    uint16_t probs[16]={0};
    for(unsigned u=0;u+1<nb;u++) {
      b[u].exit=rnd()%2?AIR_JMP:AIR_JNZ;b[u].target=rnd()%nb;
      if(b[u].exit==AIR_JNZ&&b[u].target==u+1)b[u].exit=AIR_NEXT;
      counts[u]=1+rnd()%500;probs[u]=(uint16_t)rnd();
    }
    b[nb-1].exit=AIR_RET;counts[nb-1]=1+rnd()%500;
    AirFunction f={.block=b,.nb=nb,.block_counts=trial&1?counts:NULL,.branch_prob=trial%3?NULL:probs};
    AirX64IcachePlan p,q;
    int a=air_x64_bucket_plan_build(&f,&p);
    int z=air_x64_bucket_plan_build(&f,&q);
    assert(a==z);
    if(a) {
      AirX64BucketNode n[16]={0};unsigned rpo[16],rank[16];
      assert(air_x64_bucket_weights(&f,n,rpo,rank));
      for(unsigned u=0;u<nb;u++){
        unsigned term=b[u].exit==AIR_JNZ?6:b[u].exit==AIR_JMP?5:0;
        n[u].body=air_x64_icache_block_bytes(&f,u)-term;
      }
      check_cost(&f,n,NULL);check_cost(&f,n,p.order);
      accepted++;unsigned seen[16]={0};assert(p.nb==nb&&p.order[0]==0&&!p.align_log2);
      for(unsigned u=0;u<nb;u++){assert(p.order[u]<nb&&!seen[p.order[u]]++);assert(p.order[u]==q.order[u]);}
      assert(p.line_cost<=p.line_cost_before+1e-6);
    }
    air_x64_icache_plan_dispose(&p);air_x64_icache_plan_dispose(&q);
    f.nswitches=1;assert(!air_x64_bucket_plan_build(&f,&p));
    f.nswitches=0;f.nasms=1;assert(!air_x64_bucket_plan_build(&f,&p));
    f.nasms=0;f.has_setjmp=1;assert(!air_x64_bucket_plan_build(&f,&p));
    f.has_setjmp=0;f.x64_opt_flags=AIR_X64_OPT_SHARED_EPILOGUE;assert(!air_x64_bucket_plan_build(&f,&p));
  }
  assert(accepted);
  printf("deterministic CFG admission: %u/10000\n",accepted);
}
static void check_source_priority(void) {
  AirBlock b[3]={{.exit=AIR_JNZ,.target=2},{.exit=AIR_RET},{.exit=AIR_RET}};
  int blines[3]={17,0,0};
  AirSourceEdge e[3]={{.target=2,.line=17,.taken=901}};
  AirSourceHints h={3,e};
  AirFunction f={.block=b,.nb=3,.source_hints=&h,.block_lines=blines,.block_line_cap=3};
  AirFeatures features={0};air_features_set(&features,AIR_OPT_FEATURE_SOURCE_HINTS,1);
  air_function_set_features(&f,features);
  AirX64BucketNode n[3];unsigned rpo[3],rank[3];
  memset(n,0,sizeof n);assert(air_x64_bucket_weights(&f,n,rpo,rank)&&fabs(n[0].prob-.9)<1e-10);
  e[0].target=1;memset(n,0,sizeof n);
  assert(air_x64_bucket_weights(&f,n,rpo,rank)&&fabs(n[0].prob-.2)<1e-10);
  e[0].target=2;
  uint32_t counts[3]={100,90,10};uint16_t observed[3]={6554};
  f.block_counts=counts;memset(n,0,sizeof n);
  assert(air_x64_bucket_weights(&f,n,rpo,rank)&&fabs(n[0].prob-.1)<1e-10);
  f.branch_prob=observed;memset(n,0,sizeof n);
  assert(air_x64_bucket_weights(&f,n,rpo,rank)&&n[0].prob==(double)observed[0]/65536);
}
int main(void){check_diffs();check_cfg();check_source_priority();puts("source/PGO priority and stale hint veto OK");return 0;}
