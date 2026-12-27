#ifndef AIR_C23_CIR_SPEC_DEPTHS_H
#define AIR_C23_CIR_SPEC_DEPTHS_H

#include "cir.h"

/* A backward edge ending at tail contributes once throughout [head,tail].
 * In a reverse sweep all tails seen so far reach at least the current block.
 * Thus its saturated depth is exactly the number of the three smallest seen
 * heads that reach this block. Larger heads can never change a later answer.
 * Keep equal heads: the original estimate counts both arms of a branch. */
static inline void cir_spec_depth_edge(CirId target,size_t tail,size_t low[3]){
  if(!target)return;
  size_t head=(size_t)(target-1u);
  if(head>tail||head>=low[2])return;
  if(head<low[0]){low[2]=low[1];low[1]=low[0];low[0]=head;}
  else if(head<low[1]){low[2]=low[1];low[1]=head;}
  else low[2]=head;
}

static inline void cir_spec_block_depths(const CirFn *f,uint8_t *depths){
  size_t low[3]={SIZE_MAX,SIZE_MAX,SIZE_MAX};
  memset(depths,0,f->len);
  for(size_t b=f->len;b-- > 0;){
    const CirBlock *bb=&f->blocks[b];
    if(bb->len){
      const CirInst *term=&bb->inst[bb->len-1u];
      if(term->op==CIR_BRANCH||term->op==CIR_JUMP)cir_spec_depth_edge(term->yes,b,low);
      if(term->op==CIR_BRANCH)cir_spec_depth_edge(term->no,b,low);
    }
    if(low[0]<=b)depths[b]=low[1]>b?1:low[2]>b?2:3;
  }
}

#endif
