/* Pressure-deferred alternatives for the native selector. The initial walk
 * proves exact machine users, widths, side effects, and target addressing.
 * Do not turn a missed local choice into a permanent materialized pointer:
 * another accepted recipe may already need the same IR leaf, or two recipes
 * may share its extension. Commit only a pressure-neutral union, atomically.
 * The queue is a bounded optimization; overflow never changes correctness. */
#pragma once
enum { X64_RA_ADDR_CHOICES=32, X64_RA_ADDR_USE=8, X64_RA_ADDR_KILL=16 };
typedef struct {
  X64AddrPlan plan[X64_RA_ADDR_USE];unsigned kill[X64_RA_ADDR_KILL],end[X64_RA_ADDR_KILL];
  uint16_t uses[X64_RA_ADDR_KILL];uint8_t np,nk;
} X64RaAddrChoice;
static inline void x64ra_addr_keep(X64RaAddrChoice **set,unsigned *n,
                                   const AirAllocation *a,const AirBlock *b,const uint16_t *uc,
                                   const X64AddrPlan *plan,unsigned np,const unsigned *kill,unsigned nk){
  if(*n>=X64_RA_ADDR_CHOICES||!np||!nk||np>X64_RA_ADDR_USE||nk>X64_RA_ADDR_KILL)return;
  if(!*set){*set=malloc(X64_RA_ADDR_CHOICES*sizeof **set);if(!*set)return;}
  X64RaAddrChoice *q=*set+*n;q->np=(uint8_t)np;q->nk=(uint8_t)nk;
  memcpy(q->plan,plan,np*sizeof *plan);memcpy(q->kill,kill,nk*sizeof *kill);
  for(unsigned k=0;k<nk;k++){
    if(kill[k]<b->start||kill[k]>=b->end||uc[kill[k]-b->start]==UINT16_MAX)return;
    q->end[k]=a->last[kill[k]];q->uses[k]=uc[kill[k]-b->start];
  }
  ++*n;
}
/* Do not rely on unchanged AIR use counts alone. An already-selected
 * operand is no longer an AIR use: directly protect every established
 * machine leaf and consumer in this block from a stale deferred choice. */
static inline int x64ra_addr_current(const X64RaAddrChoice *q,const AirAllocation *a,
                                     const AirBlock *b,const uint16_t *uc,const X64Layout *L,
                                     unsigned first,uint64_t *budget){
  for(unsigned j=0;j<q->nk;j++)if(a->last[q->kill[j]]!=q->end[j]||a->spill[q->kill[j]]!=-1||
    uc[q->kill[j]-b->start]!=q->uses[j])return 0;
  for(unsigned i=first;i<L->n_addr_plans;i++){
    if(*budget<q->np+q->nk)return 0;*budget-=q->np+q->nk;
    const X64AddrPlan *p=L->addr_plans+i;
    for(unsigned j=0;j<q->np;j++)if(q->plan[j].at==p->at&&q->plan[j].slot==p->slot)return 0;
    for(unsigned j=0;j<q->nk;j++)if(q->kill[j]==p->base||q->kill[j]==p->index)return 0;
  }
  return 1;
}
static inline int x64ra_addr_compatible(const AirFunction *f,const X64RaAddrChoice *a,
                                       const X64RaAddrChoice *b){
  int shared=0;
  for(unsigned i=0;i<a->np;i++)for(unsigned j=0;j<b->np;j++){
    const X64AddrPlan *x=a->plan+i,*y=b->plan+j;
    if(x->at==y->at&&x->slot==y->slot)return 0;
    shared|=(x->base<f->nv&&(x->base==y->base||x->base==y->index))||
            (x->index<f->nv&&(x->index==y->base||x->index==y->index));
  }
  if(!shared)return 0;
  for(unsigned i=0;i<a->nk;i++){
    for(unsigned j=0;j<b->nk;j++)if(a->kill[i]==b->kill[j])return 0;
    for(unsigned j=0;j<b->np;j++)
      if(a->kill[i]==b->plan[j].base||a->kill[i]==b->plan[j].index)return 0;
  }
  for(unsigned j=0;j<b->nk;j++)for(unsigned i=0;i<a->np;i++)
    if(b->kill[j]==a->plan[i].base||b->kill[j]==a->plan[i].index)return 0;
  return 1;
}
