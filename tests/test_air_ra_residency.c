/* Independent concrete-word oracle and sparse occupancy regressions. */
#include "air/x64_ra_transfer.h"
#include "air/x64_ra_place.h"
#include <stdio.h>
#define CHECK(e) do{if(!(e)){fprintf(stderr,"%s:%d: %s\n",__FILE__,__LINE__,#e); return 1;}}while(0)
static unsigned rng=167;
static unsigned sample(void){rng=rng*1664525u+1013904223u;return rng;}
static X64RaPlace loc(unsigned i){
  return i<8?(X64RaPlace){X64_RA_GPR,i}:i<16?(X64RaPlace){X64_RA_XMM,i-8}:
         (X64RaPlace){X64_RA_SLOT,i-16};
}
static uint64_t *at(uint64_t *state,X64RaPlace a){
  return &state[a.kind==X64_RA_GPR?a.id:a.kind==X64_RA_XMM?16+a.id:32+a.id];
}
static uint64_t value(uint64_t *state,X64RaPlace a){return a.kind==X64_RA_CONST?a.id:*at(state,a);}
static int64_t transport_score(const X64RaBank *b){
  int64_t s=0;unsigned opened=0;
  for(unsigned i=1;i<=b->n;i++){
    const X64RaObj *o=b->obj+i;int r=o->color;if(r<0)continue;
    s+=(int64_t)o->benefit;
    if(!(o->mask&(1u<<r)))s-=x64ra_bridge_cost(b,o,(unsigned)r);
    if(!o->cls)opened|=b->saved&(1u<<r);
    for(unsigned k=o->fixed;k;k=b->fixed[k].next)if(b->fixed[k].peer==(unsigned)r)s+=b->fixed[k].weight;
  }
  for(unsigned j=1;j<=b->nlink;j+=2){
    int r=b->obj[b->link[j].peer].color;
    if(r>=0&&r==b->obj[b->link[j+1].peer].color)s+=b->link[j].weight;
  }
  return s-(int64_t)__builtin_popcount(opened)*b->open_cost;
}
static int leaf_linear_oracle(int cheap){
  /* Start-order really differs from density order even when both fit. */
  X64RaObj ao[4]={0},bo[4]={0};
  X64RaBank a={.obj=ao,.n=2,.budget=50000},b={.obj=bo,.n=2,.budget=50000};
  ao[1]=bo[1]=(X64RaObj){.mask=6,.benefit=100};
  ao[2]=bo[2]=(X64RaObj){.mask=6,.benefit=1000};
  CHECK(x64ra_seg(&a,1,1,20)&&x64ra_seg(&b,1,1,20)&&
        x64ra_seg(&a,2,2,5)&&x64ra_seg(&b,2,2,5));
  CHECK(x64ra_place_range(&a,1,0)&&x64ra_place_all_leaf_linear_mode(&b,cheap));
  CHECK(ao[1].color==2&&ao[2].color==1&&bo[1].color==1&&bo[2].color==2&&b.linear_sweeps==1);
  free(a.seg);free(b.seg);memset(bo,0,sizeof bo);
  b=(X64RaBank){.obj=bo,.n=2,.budget=50000};
  bo[1]=(X64RaObj){.mask=2,.benefit=100};bo[2]=(X64RaObj){.mask=2,.benefit=1000};
  CHECK(x64ra_seg(&b,1,1,20)&&x64ra_seg(&b,2,2,5));
  CHECK(x64ra_place_all_leaf_linear_mode(&b,cheap));
  CHECK(cheap?(bo[1].color==1&&bo[2].color<0):(bo[1].color<0&&bo[2].color==1));
  CHECK(b.linear_sweeps>=(cheap?1u:2u)&&b.linear_sweeps<=(cheap?2u:4u)&&x64ra_check_colors(&b));
  free(b.seg);memset(bo,0,sizeof bo);b=(X64RaBank){.obj=bo,.n=2,.budget=50000};
  /* True holes, including oversized exact-bitmap fallback, never flatten. */
  bo[1]=(X64RaObj){.mask=2,.benefit=100};bo[2]=(X64RaObj){.mask=2,.benefit=1000};
  CHECK(x64ra_seg(&b,1,1,5)&&x64ra_seg(&b,1,8193,8194)&&x64ra_seg(&b,2,5,8193));
  CHECK(x64ra_place_all_leaf_linear_mode(&b,cheap)&&bo[1].color==1&&bo[2].color==1&&b.linear_sweeps==1);
  bo[2].color=16;CHECK(!x64ra_check_colors(&b));bo[2].color=1;
  free(b.seg);
  if(cheap){
    /* Neither actor individually covers the saved-register opening cost;
     * two disjoint actors pay for exactly one save in the second sweep. */
    memset(bo,0,sizeof bo);b=(X64RaBank){.obj=bo,.n=2,.budget=50000,.saved=2,.open_cost=11};
    bo[1]=bo[2]=(X64RaObj){.mask=2,.benefit=8};
    CHECK(x64ra_seg(&b,1,1,5)&&x64ra_seg(&b,2,5,9));
    CHECK(x64ra_place_all_leaf_linear_mode(&b,1)&&b.linear_sweeps==2&&bo[1].color==1&&bo[2].color==1&&x64ra_check_colors(&b));
    free(b.seg);
  }
  unsigned sweeps[5]={0};
  for(unsigned run=0;run<2048;run++){
    X64RaObj o[13]={0};b=(X64RaBank){.obj=o,.n=12,.saved=12,.open_cost=11,.budget=50000};
    for(unsigned i=1;i<=b.n;i++){
      unsigned lo=sample()%96,hi=lo+1u+sample()%8;
      o[i]=(X64RaObj){.mask=(uint16_t)(1u+(sample()%15)),.benefit=40u+sample()%101u,
                      .split_allowed=13,.cls=sample()&1u};
      o[i].bridge_mask=15&~o[i].mask;
      CHECK(x64ra_seg(&b,i,lo,hi)&&x64ra_fixed(&b,i,sample()%4,1u+sample()%24));
      if(i&1u)CHECK(x64ra_seg(&b,i,hi+1u,hi+1u+sample()%9+1u));
    }
    for(unsigned i=0;i<24;i++)CHECK(x64ra_affinity(&b,1u+sample()%12,1u+sample()%12,1u+sample()%28));
    CHECK(x64ra_place_all_leaf_linear_mode(&b,cheap)&&x64ra_check_colors(&b));
    CHECK(b.linear_sweeps>=1&&b.linear_sweeps<=(cheap?2u:4u));sweeps[b.linear_sweeps]++;
    free(b.seg);free(b.link);free(b.fixed);
  }
  printf("2048 segmented leaf banks legal, cheap=%d sweeps 1=%u 2=%u 3=%u 4=%u\n",
         cheap,sweeps[1],sweeps[2],sweeps[3],sweeps[4]);return 0;
}
static int transfer_oracle(void){
  unsigned better=0;
  for(unsigned run=0;run<2048;run++){
    X64RaObj o[11]={0};X64RaBank b={.obj=o,.n=10,.saved=12,.open_cost=11,.budget=50000};
    for(unsigned i=1;i<=b.n;i++){
      unsigned lo=sample()%24,hi=lo+1u+sample()%7;
      o[i]=(X64RaObj){.mask=(uint16_t)(1u+(sample()%15)),.benefit=40u+sample()%101u,.split_allowed=13};
      o[i].bridge_mask=15&~o[i].mask;
      CHECK(x64ra_seg(&b,i,lo,hi)&&x64ra_fixed(&b,i,sample()%4,1u+sample()%24));
    }
    for(unsigned i=0;i<20;i++){unsigned a=1u+sample()%10u,c=1u+sample()%10u;
      CHECK(x64ra_affinity(&b,a,c,1u+sample()%28));}
    CHECK(x64ra_place_range(&b,1,1)&&x64ra_refine(&b));int64_t before=transport_score(&b);
    CHECK(x64ra_transport_refine(&b));int64_t after=transport_score(&b);
    CHECK(after>=before);better+=(after>before);
    for(unsigned a=1;a<=b.n;a++)for(unsigned c=1;c<a;c++)if(o[a].color>=0&&o[a].color==o[c].color){
      X64RaSeg x=b.seg[o[a].first],y=b.seg[o[c].first];CHECK(x.end<=y.start||y.end<=x.start);}
    free(b.seg);free(b.link);free(b.fixed);
  }
  CHECK(better>0);printf("2048 exact transport placements: %u strictly improved\n",better);return 0;
}
/* A monotone priority sequence forces a spine longer than 64 nodes.
 * Split through it, join it again, and check both ends of each interval. */
static int deep_occupancy(void){
  X64RaSeg s[100]={0};
  unsigned root=0;
  for(unsigned i=1;i<=96;i++){
    s[i]=(X64RaSeg){.start=4*i,.end=4*i+2,.prio=100-i};
    root=x64ra_insert(s,root,i);
  }
  s[97]=(X64RaSeg){.start=322,.end=324,.prio=101};
  root=x64ra_insert(s,root,97);
  CHECK(root==97&&s[root].left==1&&s[root].right==81&&s[root].max_end==386);
  CHECK(!s[root].parent&&s[1].parent==root&&s[81].parent==root);
  for(unsigned i=1;i<=96;i++)CHECK(s[i].max_end==(i<=80?322u:386u));
  root=x64ra_erase(s,root,97);
  CHECK(root==1&&!s[root].parent&&s[81].parent==80);
  for(unsigned i=96;i;i--){
    CHECK(s[i].right==0&&s[root].max_end==s[i].end);
    root=x64ra_erase(s,root,i);
  }
  CHECK(!root);
  /* A join can descend into the right tree before taking a left node.
   * The latter inherits the remaining subtree's maximum, not the root's. */
  s[1]=(X64RaSeg){.start=0,.end=1,.prio=2};
  s[2]=(X64RaSeg){.start=1,.end=2,.prio=4};
  s[3]=(X64RaSeg){.start=2,.end=3,.prio=1};
  s[4]=(X64RaSeg){.start=3,.end=4,.prio=3};
  for(unsigned i=1;i<=4;i++)root=x64ra_insert(s,root,i);
  root=x64ra_erase(s,root,2);
  CHECK(root==4&&s[4].left==1&&s[1].right==3&&s[1].max_end==3);
  CHECK(!s[4].parent&&s[1].parent==4&&s[3].parent==1);
  /* The search budget is shared with later placement decisions. A gap
   * costs three visits here, and a pruned left subtree costs none. */
  X64RaObj obj[5]={0};
  X64RaBank bank={.obj=obj,.seg=s,.budget=3};
  unsigned ids[3];
  X64RaVictims v={.ids=ids,.cap=3};
  for(unsigned i=1;i<=4;i++)s[i].obj=i;
  CHECK(x64ra_clear_seg(&bank,root,1,2)&&bank.budget==0);
  bank.budget=1;
  CHECK(x64ra_query(&bank,root,3,4,&v,UINT64_MAX));
  CHECK(!bank.budget&&v.n==1&&ids[0]==4);
  v.n=0;bank.budget=2;
  CHECK(!x64ra_query(&bank,root,0,4,&v,UINT64_MAX));
  CHECK(!bank.budget&&v.n==1&&ids[0]==1);
  v.n=0;bank.budget=3;
  CHECK(x64ra_query(&bank,root,0,4,&v,UINT64_MAX));
  CHECK(!bank.budget&&v.n==3&&ids[0]==1&&ids[1]==3&&ids[2]==4);
  return 0;
}
/* A single segment already has an exact bucket mask. A bucket hit
 * still needs an interval query, even when the candidate would be free.
 * Compare bridge refunds and saved-register opening costs in tier order. */
static int rehome_cost(void){
  X64RaSeg seg[3]={{0},{.start=2,.end=4},{.start=3,.end=5,.max_end=5}};
  X64RaObj obj[2]={{0},{.first=1,.nseg=1,.span=1,.color=0,.mask=3,
    .bridge_mask=4,.bridge=1,.price=1}};
  uint32_t prices[2][16]={{0},{7,0,9}};
  X64RaBank b={.seg=seg,.obj=obj,.n=1,.saved=4,.open_cost=11,.prices=prices,
    .occ_ready=1,.occ_shift=3,.budget=1};
  b.tree[0][1]=2;b.occ[0][1]=1;
  uint64_t hits[16]={15,8,3},price=40;
  unsigned split=0;
  CHECK(x64ra_rehome(&b,1,0,&price,&split,hits)==2);
  CHECK(!b.budget&&price==25&&split);
  /* Same bucket, disjoint half-open segments. A zero-cost caller-saved
   * alternative must stop before touching a second occupied register. */
  seg[2].start=4;b.budget=2;b.tree[0][2]=2;b.occ[0][2]=1;
  CHECK(x64ra_rehome(&b,1,0,&price,&split,hits)==1);
  CHECK(b.budget==1&&!price&&!split);
  return 0;
}
int main(void){
  CHECK(!leaf_linear_oracle(0));
  CHECK(!leaf_linear_oracle(1));
  CHECK(!deep_occupancy());
  CHECK(!rehome_cost());
  CHECK(!transfer_oracle());
  {X64RaObj z[2]={0};X64RaBank b={.obj=z,.n=1};
   CHECK(x64ra_fixed(&b,1,7,0)&&!b.nfixed&&!b.fixed&&!z[1].fixed&&!z[1].fixed_w);
   CHECK(!x64ra_fixed(&b,0,7,0)&&!x64ra_fixed(&b,1,16,0)&&!x64ra_fixed(&b,2,7,0));
   CHECK(x64ra_fixed(&b,1,7,23)&&x64ra_fixed(&b,1,7,0)&&b.nfixed==1&&z[1].fixed_w==23);
   free(b.fixed);}
  X64RaPlace t={X64_RA_GPR,15};X64RaProgram p;X64RaCopy c[32];uint64_t before[64],after[64];
  for(unsigned test=0;test<2048;test++){
    unsigned n=1+sample()%32;
    for(unsigned i=0;i<64;i++)before[i]=((uint64_t)sample()<<32)|sample();
    memcpy(after,before,sizeof after);
    for(unsigned i=0;i<n;i++)c[i]=(X64RaCopy){loc(i),sample()%8?loc(sample()%32):(X64RaPlace){X64_RA_CONST,sample()}};
    CHECK(x64ra_parallel(c,n,t,&p));CHECK(x64ra_check_program(c,n,&p,t));
    for(unsigned i=0;i<p.n;i++)*at(after,p.step[i].dst)=value(after,p.step[i].src);
    for(unsigned i=0;i<32;i++)CHECK(value(after,loc(i))==(i<n?value(before,c[i].src):value(before,loc(i))));
  }
  c[0]=(X64RaCopy){loc(16),loc(1)};c[1]=(X64RaCopy){loc(1),loc(2)};
  CHECK(x64ra_parallel(c,2,t,&p)&&p.n==2);c[2]=(X64RaCopy){loc(2),loc(2)};
  CHECK(x64ra_check_program(c,3,&p,t));p.step[p.n++]=(X64RaCopy){loc(2),t};
  CHECK(!x64ra_check_program(c,3,&p,t));c[1].dst=c[0].dst;CHECK(!x64ra_parallel(c,2,t,&p));
  X64RaObj obj[6]={0};X64RaBank b={.obj=obj,.n=5,.budget=50000,.saved=4,.open_cost=40};
  obj[1]=(X64RaObj){.mask=2,.benefit=100};obj[2]=(X64RaObj){.mask=2,.benefit=80};
  obj[3]=(X64RaObj){.mask=2,.benefit=75};obj[4]=(X64RaObj){.bridge_mask=4,.benefit=50,.split_allowed=12};
  obj[5]=(X64RaObj){.bridge_mask=4,.benefit=85,.split_allowed=10};
  CHECK(x64ra_seg(&b,1,1,5)&&x64ra_seg(&b,1,9,10)&&x64ra_seg(&b,2,5,9)&&x64ra_seg(&b,3,7,10));
  CHECK(x64ra_seg(&b,4,0,9)&&x64ra_seg(&b,5,0,9));CHECK(x64ra_place_all(&b));
  CHECK(obj[1].color==1&&obj[2].color==1&&obj[3].color==-1&&obj[4].color==-1&&obj[5].color==2&&obj[5].bridge);
  free(b.seg);memset(obj,0,sizeof obj);b=(X64RaBank){.obj=obj,.n=2,.budget=50000};
  obj[1]=(X64RaObj){.mask=6,.benefit=200};obj[2]=(X64RaObj){.mask=2,.benefit=100};
  CHECK(x64ra_seg(&b,1,1,20)&&x64ra_seg(&b,2,2,5)&&x64ra_place_all(&b));
  CHECK(obj[1].color==2&&obj[2].color==1&&b.relocations==1);
  free(b.seg);memset(obj,0,sizeof obj);
  uint32_t prices[2][16]={{0}};prices[1][1]=75;prices[1][2]=16;
  b=(X64RaBank){.obj=obj,.n=1,.budget=50000,.prices=prices,.nprice=1};
  obj[1]=(X64RaObj){.bridge_mask=6,.benefit=100,.price=1};
  CHECK(x64ra_seg(&b,1,1,100)&&x64ra_place_all(&b));
  CHECK(obj[1].color==2&&obj[1].bridge&&x64ra_bridge_cost(&b,&obj[1],2)==16);
  free(b.seg);memset(obj,0,sizeof obj);b=(X64RaBank){.obj=obj,.n=3,.budget=50000};
  /* Two disjoint real entries that prefer color 2 together outweigh one
   * stronger single suggestion for color 1. Parallel assignments remain
   * separately checked above. */
  obj[1]=(X64RaObj){.mask=2,.benefit=1000};
  obj[2]=(X64RaObj){.mask=4,.benefit=900};
  obj[3]=(X64RaObj){.mask=6,.benefit=800};
  CHECK(x64ra_seg(&b,1,1,5)&&x64ra_seg(&b,2,2,4)&&x64ra_seg(&b,3,7,9));
  CHECK(x64ra_affinity(&b,1,3,60)&&x64ra_affinity(&b,2,3,35)&&x64ra_affinity(&b,2,3,35));
  CHECK(x64ra_place_all(&b)&&obj[3].color==2);free(b.link);free(b.seg);return 0;
}
