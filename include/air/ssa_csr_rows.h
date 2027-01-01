#pragma once
#include "block_flow.h"
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

/* Finalized placement scope only. CFG/reachable/slot identities are borrowed
 * from the current analysis, never reconstructed from source or retained
 * across an IR mutation. The producer's eligibility/direct-export policy
 * determines which slots populate these rows. */
typedef struct {
  AirBlockId to;
  uint32_t next;
} AirPlacementDfLink;

typedef struct {
  const AirFunction *f;
  AirFlow *g; /* only queue/queued scratch is mutable during the solve */
  const uint32_t *front;
  const AirPlacementDfLink *df;
  unsigned slots, nw, budget;
  size_t words;
  uint64_t *def, *live, *phi;
  uint64_t rejected[4];
} AirCsrPlacementRows;

/* Mode 1 is the train-selected canonical-only trial. Mode 2 retains the
 * broader shared-kernel experiment for explicit comparison, not policy. */
static inline unsigned air_csr_rows_policy(void) {
  const char *s = getenv("AIR_NATIVE_CSR_ROWS");
  return s&&s[0]&&s[1]==0?(s[0]=='1'?1u:s[0]=='2'?2u:0u):0u;
}
#ifdef AIR_CSR_PHASE_TRACE
#include <stdio.h>
#include <time.h>
typedef struct { uint64_t wall,cpu; unsigned budget,enabled,packed,active; } AirCsrPhase;
static inline uint64_t air_csr_phase_ns(clockid_t id) {
  struct timespec t={0};clock_gettime(id,&t);
  return (uint64_t)t.tv_sec*UINT64_C(1000000000)+(uint64_t)t.tv_nsec;
}
static inline AirCsrPhase air_csr_phase_begin(unsigned n,unsigned s,unsigned budget) {
  AirCsrPhase p={.budget=budget};
  if(n>=16u&&n<=1024u&&s>=16u&&s<=256u&&getenv("AIR_NATIVE_CSR_ROWS_PHASE")){
    p.enabled=1;p.wall=air_csr_phase_ns(CLOCK_MONOTONIC);p.cpu=air_csr_phase_ns(CLOCK_THREAD_CPUTIME_ID);
  }
  return p;
}
static inline void air_csr_phase_end(AirCsrPhase *p,const char *kind,unsigned n,unsigned s,unsigned budget) {
  if(!p->enabled)return;
  uint64_t cpu=air_csr_phase_ns(CLOCK_THREAD_CPUTIME_ID)-p->cpu;
  uint64_t wall=air_csr_phase_ns(CLOCK_MONOTONIC)-p->wall;
  fprintf(stderr,"CSR_PHASE %s blocks=%u slots=%u active=%u packed=%u cpu_ns=%llu wall_ns=%llu charge=%u\n",
          kind,n,s,p->active,p->packed,(unsigned long long)cpu,(unsigned long long)wall,p->budget-budget);
}
#define AIR_CSR_PHASE_BEGIN(p,n,s,b) AirCsrPhase p=air_csr_phase_begin(n,s,b)
#define AIR_CSR_PHASE_ACTIVE(p,a) ((p).active=(a))
#define AIR_CSR_PHASE_PACKED(p) ((p).packed=1)
#define AIR_CSR_PHASE_END(p,k,n,s,b) air_csr_phase_end(&(p),k,n,s,b)
#else
#define AIR_CSR_PHASE_BEGIN(p,n,s,b) ((void)0)
#define AIR_CSR_PHASE_ACTIVE(p,a) ((void)0)
#define AIR_CSR_PHASE_PACKED(p) ((void)0)
#define AIR_CSR_PHASE_END(p,k,n,s,b) ((void)0)
#endif
static inline int air_csr_rows_open(AirCsrPlacementRows *r,const AirFunction *f,
                                  AirFlow *g,const uint32_t *front,
                                  const AirPlacementDfLink *df,unsigned budget) {
  if (!f->is_aot || g->n != f->nb || g->n < 16u || g->n > 1024u ||
      f->nvars < 16u || f->nvars > 256u)
    return 0;
  unsigned nw=(f->nvars+63u)>>6;
  size_t words=(size_t)g->n*nw;
  uint64_t *rows=calloc(3u*words,sizeof *rows);
  if (!rows) return 0;
  *r=(AirCsrPlacementRows){.f=f,.g=g,.front=front,.df=df,
    .slots=f->nvars,.nw=nw,.budget=budget,
    .words=words,.def=rows,.live=rows+words,.phi=rows+2u*words};
  return 1;
}
static inline void air_csr_rows_close(AirCsrPlacementRows *r) {
  free(r->def);
  *r=(AirCsrPlacementRows){0};
}
/* Source-ordered uses before first def seed the backward solve. The bit
 * already installed in a DEF row replaces the old per-slot block stamp. */
static inline void air_csr_rows_add_slot(AirCsrPlacementRows *r,unsigned a,
                                        unsigned first,const uint32_t *link) {
  unsigned w=a>>6;
  uint64_t bit=UINT64_C(1)<<(a&63u);
  for(unsigned k=first;k;k=link[k-1u]){
    unsigned b=r->g->block[k-1u];
    if(!r->g->reachable[b])continue;
    size_t i=(size_t)b*r->nw+w;
    if(r->def[i]&bit)continue;
    if(r->f->v[k-1u].op==AIR_VSET)r->def[i]|=bit;
    else r->live[i]|=bit;
  }
}
static inline int air_csr_rows_has(const uint64_t *rows,unsigned nw,
                                   unsigned b,unsigned a) {
  return !!(rows[(size_t)b*nw+(a>>6)]&(UINT64_C(1)<<(a&63u)));
}
/* Row-lane cohort: one queue visit propagates all active slot lanes for the
 * same finalized graph. Reuse reverse CFG and forward DF directly; no new
 * CSR graph, transpose, GEN copy, per-slot queue or serialized IR. */
static inline int air_csr_rows_solve(AirCsrPlacementRows *r,int reject_entry) {
  AirFlow *g=r->g;unsigned n=g->n,nw=r->nw,top=0;
  memset(g->queued,0,n);
  for(unsigned b=0;b<n;++b){
    uint64_t any=0;for(unsigned w=0;w<nw;++w)any|=r->live[(size_t)b*nw+w];
    if(any)air_flow_push(g,&top,b);
  }
  while(top){
    unsigned b=g->queue[--top];g->queued[b]=0;
    unsigned first=g->roff[b],end=g->roff[b+1u];
    if(!air_flow_charge(&r->budget,nw*(1u+end-first)))goto fail;
    const uint64_t *src=r->live+(size_t)b*nw;
    for(unsigned j=first;j<end;++j){
      unsigned p=g->from[j];if(!g->reachable[p])continue;
      size_t dst=(size_t)p*nw;uint64_t change=0;
      for(unsigned w=0;w<nw;++w){
        uint64_t add=src[w]&~r->def[dst+w]&~r->live[dst+w];
        r->live[dst+w]|=add;change|=add;
      }
      if(change)air_flow_push(g,&top,p);
    }
  }
  if(reject_entry){
    for(unsigned w=0;w<nw;++w)r->rejected[w]=r->live[w];
    for(unsigned b=0;b<n;++b)for(unsigned w=0;w<nw;++w){
      size_t i=(size_t)b*nw+w;
      r->live[i]&=~r->rejected[w];
      r->def[i]&=~r->rejected[w];
    }
  }
  /* W = DEF | PHI, PHI = (DF(W) & LIVE). A new phi at a block that
   * already defines that lane changes the result mask but not propagation. */
  for(unsigned b=0;b<n;++b){
    uint64_t any=0;for(unsigned w=0;w<nw;++w)any|=r->def[(size_t)b*nw+w];
    if(any&&r->front[b])air_flow_push(g,&top,b);
  }
  while(top){
    unsigned b=g->queue[--top];g->queued[b]=0;
    size_t src=(size_t)b*nw;
    for(unsigned j=r->front[b];j;j=r->df[j].next){
      if(!air_flow_charge(&r->budget,nw))goto fail;
      unsigned t=r->df[j].to;size_t dst=(size_t)t*nw;
      uint64_t propagate=0;
      for(unsigned w=0;w<nw;++w){
        uint64_t add=(r->def[src+w]|r->phi[src+w])&r->live[dst+w]&~r->phi[dst+w];
        r->phi[dst+w]|=add;propagate|=add&~r->def[dst+w];
      }
      if(propagate&&r->front[t])air_flow_push(g,&top,t);
    }
  }
  return 1;
fail:
  /* No caller slot eligibility or phi state has changed on failure. */
  memset(g->queued,0,n);
  return 0;
}
