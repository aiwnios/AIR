/* Independent conservation and closed-form checks on published rates. */
#include <limits.h>
#include "air/x64_region_freq.h"
#include <stdio.h>
#define REQUIRE(c) do{if(!(c)){fprintf(stderr,"%s:%d: %s\n",__FILE__,__LINE__,#c);exit(1);}}while(0)
static int near(double a,double b){return fabs(a-b)<2e-5*(1+fabs(b));}
static X64RegionFreq model(AirFunction *f,AirFlow *g) {
  X64RegionFreq r={0};REQUIRE(air_flow_build(f,g,NULL,0)&&air_flow_index(g));
  REQUIRE(x64_region_freq_build_mode(f,g,&r,1)&&r.consistent);
  double *in=calloc(g->n,sizeof *in);REQUIRE(in);in[0]=1;
  for(unsigned b=0;b<g->n;b++){
    double out=r.sink[b];
    for(unsigned e=g->off[b];e<g->off[b+1];e++){
      double z=x64_region_edge_ordinal_freq(g,&r,b,e);REQUIRE(z>=0&&isfinite(z));
      out+=z;in[g->to[e]]+=z;
    }
    if(g->off[b]!=g->off[b+1])REQUIRE(near(out,r.freq[b]));
  }
  for(unsigned b=0;b<g->n;b++)REQUIRE(near(in[b],r.freq[b]));
  free(in);return r;
}
static void release(AirFlow *g,X64RegionFreq *r){x64_region_freq_free(r);air_flow_free(g);}
int main(void) {
  AirFlow g={0};
  AirBlock d[]={{.exit=AIR_JNZ,.target=2},{.exit=AIR_JMP,.target=3},
                {.exit=AIR_JMP,.target=3},{.exit=AIR_RET},{.exit=AIR_RET}};
  AirFunction f={.block=d,.nb=5};X64RegionFreq r=model(&f,&g);
  REQUIRE(near(r.freq[0],1)&&near(r.freq[1],.5)&&near(r.freq[2],.5)&&near(r.freq[3],1)&&r.freq[4]==0);
  release(&g,&r);
  AirSourceEdge se[5]={[0]={2,17,901}};AirSourceHints sh={5,se};int dl[5]={17};f.block_lines=dl;f.block_line_cap=5;
  f.source_hints=&sh;f.x64_opt_flags|=AIR_OPT_FEATURES;air_features_set(&f.features,AIR_OPT_FEATURE_SOURCE_HINTS,1);
  r=model(&f,&g);REQUIRE(near(r.freq[2],.9)&&!r.measured);release(&g,&r);
  se[0].line++;r=model(&f,&g);REQUIRE(near(r.freq[2],.5));release(&g,&r);se[0].line--;
  uint32_t count[]={10,10,0,10,0};uint16_t take[]={0,0,0,0,0};
  f.block_counts=count;f.branch_prob=take;r=model(&f,&g);
  REQUIRE(r.measured&&r.freq[2]==0&&x64_region_edge_ordinal_freq(&g,&r,0,1)==0);
  release(&g,&r);f.branch_prob=NULL;count[1]=7;count[2]=3;r=model(&f,&g);
  REQUIRE(near(r.edge_share[0],.7)&&near(r.edge_share[1],.3));release(&g,&r);
  /* Neither split has a unique successor. Fixed block marginals still
   * determine aggregate incoming traffic; fit it without inventing edge
   * counters or changing any measured count. */
  AirBlock amb[]={{.exit=AIR_JNZ,.target=2},{.exit=AIR_SWITCH,.target=0},
    {.exit=AIR_SWITCH,.target=0},{.exit=AIR_RET},{.exit=AIR_RET}};
  AirSwitch as={.count=1,.default_block=3};AirSwitchCase ac={.block=4};
  uint32_t mc[]={10,3,7,9,1};
  f=(AirFunction){.block=amb,.nb=5,.switches=&as,.nswitches=1,.switch_cases=&ac,.nswitch_cases=1,.block_counts=mc};
  r=model(&f,&g);REQUIRE(r.profile_residual<1e-7&&near(r.freq[3],.9)&&near(r.edge_share[g.off[2]],.9));release(&g,&r);
  AirSwitch dup={.count=2,.default_block=1};AirSwitchCase ds[]={{.block=1},{.block=2}};
  AirBlock terms[]={{.exit=AIR_SWITCH,.target=0},{.exit=AIR_RET},{.exit=AIR_RET}};
  f=(AirFunction){.block=terms,.nb=3,.switches=&dup,.nswitches=1,.switch_cases=ds,.nswitch_cases=2};
  r=model(&f,&g);REQUIRE(near(r.freq[1],.5)&&near(r.freq[2],.5)&&near(r.edge_share[0],.25));release(&g,&r);
  /* Multi-entry/multi-exit irreducible SCC; no acyclic-order repair may
   * assign a dead handler more visits than its dispatch predecessors. */
  AirBlock irr[]={{.exit=AIR_JNZ,.target=2},{.exit=AIR_JNZ,.target=3},
       {.exit=AIR_JNZ,.target=1},{.exit=AIR_JNZ,.target=2},{.exit=AIR_RET}};
  f=(AirFunction){.block=irr,.nb=5};r=model(&f,&g);
  REQUIRE(near(r.freq[4],1)&&r.freq[2]>1&&r.freq[3]>1&&r.sink[2]==0);release(&g,&r);
  AirBlock closed[]={{.exit=AIR_JNZ,.target=2},{.exit=AIR_JMP,.target=1},{.exit=AIR_RET}};
  f=(AirFunction){.block=closed,.nb=3};r=model(&f,&g);
  REQUIRE(r.freq[1]>1&&near(r.sink[1]+r.freq[2],1)&&r.sink[1]>0);release(&g,&r);
  /* Thousands of latches share a single exit decision and a duplicate
   * body; body probability is not multiplied by its number of case keys. */
  enum{N=2048};AirBlock *blocks=calloc(N+2,sizeof *blocks);
  AirSwitchCase *cases=calloc(N+2,sizeof *cases);REQUIRE(blocks&&cases);
  AirSwitch sw={.count=N+2,.default_block=N+1};
  for(unsigned j=0;j<N;j++){cases[j].block=j+1;blocks[j+1]=(AirBlock){.exit=AIR_JMP,.target=0};}
  cases[N].block=cases[N+1].block=1;blocks[0].exit=AIR_SWITCH;blocks[N+1].exit=AIR_RET;
  f=(AirFunction){.block=blocks,.nb=N+2,.switches=&sw,.nswitches=1,.switch_cases=cases,.nswitch_cases=N+2};
  r=model(&f,&g);REQUIRE(near(r.freq[0],8)&&near(r.freq[N+1],1)&&near(r.freq[1],7./N));
  REQUIRE(near(3*r.edge_share[1],r.edge_share[2])&&near(r.freq[1],r.freq[N])&&r.tail_mass<1e-8);
  release(&g,&r);free(blocks);free(cases);return 0;
}
