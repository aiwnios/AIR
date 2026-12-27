/* Differential check of the actual C23 frontend's source-heat estimator.
 * This is the interval definition, not an independent implementation of
 * the reverse sweep. Missing, forward, switch and empty exits don't count. */
#include "../../c23/frontend/cir_spec_depths.h"
#include <assert.h>
#include <stdint.h>
#include <stdio.h>

static uint32_t rng=0x2189adb3u;
static uint32_t draw(void){rng^=rng<<13;rng^=rng>>17;rng^=rng<<5;return rng;}

static uint64_t reference(const CirFn *f,uint8_t *depths){
  uint64_t visits=0;
  memset(depths,0,f->len);
  for(size_t b=0;b<f->len;b++){
    const CirBlock *bb=&f->blocks[b];
    if(!bb->len)continue;
    const CirInst *i=&bb->inst[bb->len-1];
    if(i->op!=CIR_JUMP&&i->op!=CIR_BRANCH)continue;
    unsigned n=i->op==CIR_JUMP?1:2;
    for(unsigned j=0;j<n;j++){
      CirId t=j?i->no:i->yes;
      if(t==0||t-1u>b)continue;
      for(size_t k=t-1u;k<=b;k++){
        visits++;
        if(depths[k]!=3)depths[k]++;
      }
    }
  }
  return visits;
}

enum { N=4096 };
static CirBlock blocks[N];
static CirInst terms[N];
static uint8_t want[N+2],got[N+2];
static uint64_t compare(size_t n){
  CirFn f={.blocks=blocks,.len=n};
  memset(got,0xbd,n+2);memset(want,0xbd,n+2);
  uint64_t visits=reference(&f,want+1);
  cir_spec_block_depths(&f,got+1);
  assert(!memcmp(want,got,n+2)); /* includes both output canaries */
  return visits;
}
int main(void){
  for(size_t j=0;j<N;j++)blocks[j].inst=terms+j;
  compare(0);
  for(unsigned seed=0;seed<2048;seed++){
    size_t n=1u+draw()%127u;
    for(size_t j=0;j<n;j++){
      const CirOp ops[]={CIR_RETURN,CIR_SWITCH,CIR_JUMP,CIR_BRANCH};
      blocks[j].len=(draw()%13u)!=0;
      terms[j].op=ops[draw()%4u];
      terms[j].yes=draw()%(n+3u);
      terms[j].no=draw()%4u?draw()%(n+3u):terms[j].yes;
    }
    compare(n);
  }
  for(size_t j=0;j<N;j++){
    blocks[j].len=1;
    terms[j]=(CirInst){.op=CIR_BRANCH,.yes=1,.no=1};
  }
  uint64_t visits=compare(N);
  assert(visits==(uint64_t)N*(N+1));
  assert(got[N]==2&&got[N-1]==3);
  printf("specialization depths: 2048 randomized CFGs and %u overlapping branches, "
         "%llu reference interval visits\n",N,(unsigned long long)visits);
  return 0;
}
