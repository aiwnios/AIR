/* Independent word occupancy, ABI charges and realized edge ledger. */
#include "air/x64_ra_place.h"
#include <assert.h>

static unsigned seed=22073;
static unsigned sample(unsigned max){
  seed=seed*1664525u+1013904223u;
  return (seed>>8)%max;
}
static int64_t ledger(const X64RaBank *b){
  int64_t score=0;
  unsigned saved=0,occ[2][4][144]={0};
  for(unsigned i=1;i<=b->n;i++){
    const X64RaObj *o=&b->obj[i];
    int r=o->color;
    if(r<0)continue;
    assert(r<4&&((o->bridge?o->bridge_mask:o->mask)&(1u<<r)));
    if(!o->cls)saved|=b->saved&(1u<<r);
    score+=o->benefit;
    if(o->bridge)score-=o->split_allowed;
    for(unsigned k=o->fixed;k;k=b->fixed[k].next)
      if((int)b->fixed[k].peer==r)score+=b->fixed[k].weight;
    for(unsigned k=o->first;k;k=b->seg[k].next)
      for(unsigned j=b->seg[k].start;j<b->seg[k].end;j++){
        assert(!occ[o->cls][r][j]);
        occ[o->cls][r][j]=i;
      }
  }
  assert(saved==b->opened);
  for(unsigned c=0;c<2;c++)for(unsigned r=0;r<4;r++)for(unsigned j=0;j<144;j++){
    unsigned root=b->tree[c][r];
    while(root){
      X64RaSeg s=b->seg[root];
      if(j<s.start)root=s.left;
      else if(j>=s.end)root=s.right;
      else break;
    }
    assert((root?b->seg[root].obj:0)==occ[c][r][j]);
  }
  for(unsigned k=1;k<=b->nlink;k+=2){
    int r=b->obj[b->link[k].peer].color;
    if(r>=0&&r==b->obj[b->link[k+1].peer].color)score+=b->link[k].weight;
  }
  return score-(int64_t)__builtin_popcount(saved)*b->open_cost;
}
/* One two-color flip preserves a high-value match and a second one
 * appears. Neither a singleton move nor moving only the pair works. */
static void witness(void){
  X64RaObj o[5]={0};
  X64RaBank b={.obj=o,.n=4,.budget=50000,.occ_ready=1};
  const unsigned lo[]={0,1,4,3,6},hi[]={0,3,6,5,7};
  for(unsigned j=1;j<=4;j++){
    o[j]=(X64RaObj){.mask=3,.benefit=100,.color=-1,.span=x64ra_seg_bits(lo[j],hi[j],0)};
    assert(x64ra_seg(&b,j,lo[j],hi[j]));
    x64ra_color(&b,j,j>=3);
  }
  assert(x64ra_affinity(&b,1,2,90)&&x64ra_affinity(&b,1,4,40));
  int64_t start=ledger(&b);
  o[3].mask=2;
  assert(!x64ra_flip(&b,1,1));
  assert(ledger(&b)==start);
  for(unsigned j=1;j<=4;j++)assert(o[j].color==(j>=3));
  o[3].mask=3;
  assert(x64ra_flip(&b,1,1));
  assert(ledger(&b)==start+40);
  assert(o[1].color==1&&o[2].color==1&&o[3].color==0&&o[4].color==1);
  free(b.link);free(b.seg);
}

int main(void){
  witness();
  assert(x64ra_repair_mode(4,1)==X64RA_REPAIR_FORWARD);
  assert(x64ra_repair_mode(16,0)==X64RA_REPAIR_FORWARD);
  assert(x64ra_repair_mode(5,1)==X64RA_REPAIR_GLOBAL);
  assert(x64ra_repair_mode(17,0)==X64RA_REPAIR_GLOBAL);
  unsigned improved=0;
  for(unsigned i=0;i<8192;i++){
    X64RaObj o[29]={0};
    X64RaBank b={.obj=o,.n=28,.saved=12,.open_cost=65,.budget=50000};
    for(unsigned j=1;j<=b.n;j++){
      unsigned lo=sample(40),cls=sample(4)==0;
      o[j]=(X64RaObj){.mask=1+sample(15),.benefit=1+sample(230),.cls=cls,
                     .split_allowed=30+sample(91)};
      if(sample(2))o[j].bridge_mask=(~o[j].mask)&15u;
      assert(x64ra_seg(&b,j,lo,lo+sample(13)+1));
      if(sample(3)==0)assert(x64ra_seg(&b,j,lo+80,lo+81+sample(15)));
      if(sample(3)==0)assert(x64ra_fixed(&b,j,sample(4),1+sample(95)));
    }
    for(unsigned j=0;j<46;j++)assert(x64ra_affinity(&b,1+sample(b.n),1+sample(b.n),1+sample(45)));
    assert(x64ra_place_all(&b));
    int64_t before=ledger(&b);
    unsigned opened=b.opened;
    b.repair_mode=x64ra_repair_mode(i&1u?5u:4u,1);
    if(!(i%7))b.budget=sample(140);
    x64ra_repair(&b);
    int64_t after=ledger(&b);
    assert(after>=before&&!(b.opened&~opened));
    improved+=after>before;
    free(b.fixed);free(b.link);free(b.seg);
  }
  assert(improved>0);
  printf("8192 banks verified, %u strict improvements\n",improved);
}
