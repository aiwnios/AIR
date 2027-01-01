/* Exact oracle is per scalar (source,dest), not a transpose implementation. */
#undef NDEBUG
#include <assert.h>
#include <stdint.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include "air/packed_relation.h"
static uint32_t rng=0x18af3c4d;
static uint32_t rnd(void){rng^=rng<<13;rng^=rng>>17;rng^=rng<<5;return rng;}
static void check(unsigned n,unsigned pad,unsigned level,unsigned trial) {
  unsigned nw=(n+63u)/64u, stride=nw+pad;
  size_t len=(size_t)n*stride;
  uint64_t *base=calloc(len,sizeof *base),*dst=calloc(len,sizeof *dst),
           *ref=calloc(len,sizeof *ref);
  assert(base&&dst&&ref);
  for(unsigned i=0;i<n;i++){
    for(unsigned j=0;j<n;j++)
      if(level==0 ? (j==n-1-i) : (rnd()&255u)<level)
        base[(size_t)i*stride+j/64]|=UINT64_C(1)<<(j%64);
    for(unsigned w=nw;w<stride;w++)base[(size_t)i*stride+w]=UINT64_C(0xbadc0ffee1edbabe);
  }
  memcpy(ref,base,len*sizeof *ref);
  for(unsigned i=0;i<n;i++)for(unsigned j=0;j<n;j++)
    if(base[(size_t)i*stride+j/64]&(UINT64_C(1)<<(j%64)))
      ref[(size_t)j*stride+i/64]|=UINT64_C(1)<<(i%64);
  for(unsigned mode=0;mode<3;mode++) {
    memcpy(dst,base,len*sizeof *dst);
    if(mode==0) air_relation_close_symmetric(dst,n,stride);
    if(mode==1) air_relation_close_sparse(dst,n,stride);
    if(mode==2) for(unsigned r=0;r<n;r+=64) for(unsigned c=r;c<n;c+=64)
      air_relation_close_dense_tile(dst,stride,r,c,n-r<64?n-r:64,n-c<64?n-c:64);
    for(size_t k=0;k<len;k++)if(dst[k]!=ref[k]) {
      fprintf(stderr,"mismatch n=%u stride=%u level=%u trial=%u mode=%u k=%zu\n",n,stride,level,trial,mode,k);
      abort();
    }
  }
  free(ref);free(dst);free(base);
}
int main(void){
  const unsigned sizes[]={1,2,7,31,32,63,64,65,91,127,128,129,195,255,256,257,511,1024};
  const unsigned levels[]={0,1,7,48,128,255,256};
  for(unsigned i=0;i<sizeof sizes/sizeof *sizes;i++)
    for(unsigned l=0;l<sizeof levels/sizeof *levels;l++)
      for(unsigned p=0;p<2;p++)check(sizes[i],2*p,levels[l],p);
  puts("packed relation: scalar oracle agrees (252 cases x 3 algorithms)");
  return 0;
}
