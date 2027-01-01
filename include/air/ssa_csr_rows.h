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
  const void *lease; /* exact pending-build owner for a borrowed cohort slab */
  unsigned owned,failed;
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
static inline size_t air_csr_rows_words(const AirFunction *f,const AirFlow *g) {
  if(!f->is_aot||g->n!=f->nb||g->n<16u||g->n>1024u||
     f->nvars<16u||f->nvars>256u)return 0;
  return (size_t)g->n*((f->nvars+63u)>>6);
}
static inline int air_csr_rows_bind(AirCsrPlacementRows *r,const AirFunction *f,
                                  AirFlow *g,const uint32_t *front,
                                  const AirPlacementDfLink *df,unsigned budget,
                                  uint64_t *storage,const void *lease,unsigned owned) {
  size_t words=air_csr_rows_words(f,g);
  if(!words||!storage)return 0;
  *r=(AirCsrPlacementRows){.f=f,.g=g,.front=front,.df=df,
    .slots=f->nvars,.nw=(f->nvars+63u)>>6,.budget=budget,.words=words,
    .def=storage,.live=storage+words,.phi=storage+2u*words,.lease=lease,.owned=owned};
  return 1;
}
static inline int air_csr_rows_open(AirCsrPlacementRows *r,const AirFunction *f,
                                  AirFlow *g,const uint32_t *front,
                                  const AirPlacementDfLink *df,unsigned budget) {
  size_t words=air_csr_rows_words(f,g);
  if(!words)return 0;
  uint64_t *rows=calloc(3u*words,sizeof *rows);
  return air_csr_rows_bind(r,f,g,front,df,budget,rows,NULL,1);
}
static inline void air_csr_rows_close(AirCsrPlacementRows *r) {
  if(r->owned)free(r->def);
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
/* One encoded work queue for a cohort of independent finalized graphs.
 * The task number is local to this lease, not an AIR block/value ID.
 * No global CFG, flattened CSR or per-task solve/replay loop. Serial keeps
 * the original LIFO scheduling; a genuine cohort uses a FIFO so work of
 * separate functions can flow through one phase together. */
typedef struct {
  uint32_t *ids;
  unsigned cap,head,count,fifo;
} AirCsrRowQueue;
static inline void air_csr_row_push(AirCsrRowQueue *q,AirFlow *g,unsigned task,unsigned b){
  if(g->queued[b])return;
  g->queued[b]=1;
  unsigned index=q->count++;
  if(q->fifo){index+=q->head;if(index>=q->cap)index-=q->cap;}
  q->ids[index]=(task<<16)|b;
}
static inline uint32_t air_csr_row_pop(AirCsrRowQueue *q){
  --q->count;
  if(!q->fifo)return q->ids[q->count];
  unsigned index=q->head;if(++q->head==q->cap)q->head=0;
  return q->ids[index];
}

static inline void air_csr_rows_solve_tasks(AirCsrPlacementRows *const *tasks,
                                            unsigned count,AirCsrRowQueue *q,
                                            int reject_entry) {
  for(unsigned k=0;k<count;++k){
    AirCsrPlacementRows *r=tasks[k];AirFlow *g=r->g;unsigned nw=r->nw;
    memset(g->queued,0,g->n);r->failed=0;
    for(unsigned b=0;b<g->n;++b){
      uint64_t any=0;for(unsigned w=0;w<nw;++w)any|=r->live[(size_t)b*nw+w];
      if(any)air_csr_row_push(q,g,k,b);
    }
  }
  while(q->count){
    uint32_t id=air_csr_row_pop(q);unsigned k=id>>16,b=id&0xffffu;
    AirCsrPlacementRows *r=tasks[k];AirFlow *g=r->g;unsigned nw=r->nw;
    g->queued[b]=0;if(r->failed)continue;
    unsigned first=g->roff[b],end=g->roff[b+1u];
    if(!air_flow_charge(&r->budget,nw*(1u+end-first))){r->failed=1;continue;}
    const uint64_t *src=r->live+(size_t)b*nw;
    for(unsigned j=first;j<end;++j){
      unsigned p=g->from[j];if(!g->reachable[p])continue;
      size_t dst=(size_t)p*nw;uint64_t change=0;
      for(unsigned w=0;w<nw;++w){
        uint64_t add=src[w]&~r->def[dst+w]&~r->live[dst+w];
        r->live[dst+w]|=add;change|=add;
      }
      if(change)air_csr_row_push(q,g,k,p);
    }
  }
  /* Every task has reached its liveness fixed point (or declined) before
   * any task starts pruned IDF. The slab remains borrowed until all
   * ordered caller materializations finish. */
  for(unsigned k=0;k<count;++k){
    AirCsrPlacementRows *r=tasks[k];AirFlow *g=r->g;unsigned n=g->n,nw=r->nw;
    if(r->failed)continue;
    if(reject_entry){
      for(unsigned w=0;w<nw;++w)r->rejected[w]=r->live[w];
      for(unsigned b=0;b<n;++b)for(unsigned w=0;w<nw;++w){
        size_t i=(size_t)b*nw+w;
        r->live[i]&=~r->rejected[w];r->def[i]&=~r->rejected[w];
      }
    }
    for(unsigned b=0;b<n;++b){
      uint64_t any=0;for(unsigned w=0;w<nw;++w)any|=r->def[(size_t)b*nw+w];
      if(any&&r->front[b])air_csr_row_push(q,g,k,b);
    }
  }
  while(q->count){
    uint32_t id=air_csr_row_pop(q);unsigned k=id>>16,b=id&0xffffu;
    AirCsrPlacementRows *r=tasks[k];AirFlow *g=r->g;unsigned nw=r->nw;
    g->queued[b]=0;if(r->failed)continue;
    size_t src=(size_t)b*nw;
    for(unsigned j=r->front[b];j;j=r->df[j].next){
      if(!air_flow_charge(&r->budget,nw)){r->failed=1;break;}
      unsigned t=r->df[j].to;size_t dst=(size_t)t*nw;
      uint64_t propagate=0;
      for(unsigned w=0;w<nw;++w){
        uint64_t add=(r->def[src+w]|r->phi[src+w])&r->live[dst+w]&~r->phi[dst+w];
        r->phi[dst+w]|=add;propagate|=add&~r->def[dst+w];
      }
      if(propagate&&r->front[t])air_csr_row_push(q,g,k,t);
    }
  }
  /* Failed tasks consumed no caller facts. Their scratch is private and
   * can be discarded while peers' solved masks remain alive. */
}
static inline int air_csr_rows_solve(AirCsrPlacementRows *r,int reject_entry) {
  AirCsrPlacementRows *tasks[]={r};
  AirCsrRowQueue q={.ids=r->g->queue,.cap=r->g->n};
  air_csr_rows_solve_tasks(tasks,1,&q,reject_entry);
  return !r->failed;
}
