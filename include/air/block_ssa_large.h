/* Sparse, heap-sized virtual-slot analysis for functions outside the small
 * bitset path. The graph and instruction-to-block index are shared by slots.
 * No frame alias assumptions; indirect control requires a finite target proof. */
#include <limits.h>
#include "block_flow.h"
#define AIR_SSA_WIDE_LIMIT 65536u
#define AIR_SSA_WIDE_EDGE_LIMIT AIR_FLOW_EDGE_LIMIT
#define AIR_SSA_WIDE_WORK (1u<<23)

/* Only clients explicitly requesting closed computed-goto analysis enter. */
static inline int air_flow_indirect(const AirFunction *f,AirFlow *g){
  unsigned *targets=NULL,nt=0;
  int ok=air_flow_safe(f)&&air_ssa_indirect_targets(f,&targets,&nt)&&nt&&
         air_flow_build(f,g,targets,nt)&&air_flow_index(g);
  free(targets);return ok;
}

/* Validated dispatch CFG for consumers which explicitly preserve line
 * origins, call metadata and all original label identities. The abstract
 * hub is suitable for analysis-only clients. Physical-edge consumers
 * request real edges and a stricter independent Cartesian cost bound. */
static inline int air_flow_dispatch_cfg(const AirFunction *f,AirFlow *g,int indirect,int physical){
  if(!air_flow_sparse_dispatch(f)||!air_flow_safe_mode(f,1))return 0;
  if(g->off||g->idom)return 0; /* only a fresh, consumer-owned graph */
  unsigned *targets=NULL,nt=0;
  if(!air_ssa_indirect_targets(f,&targets,&nt))return 0;
  int ok=0;
  if(indirect!=!!nt)goto done;
  if(!nt)for(unsigned i=0;i<f->nv;i++)if(f->v[i].op==AIR_RAW_ASM||f->v[i].op==AIR_LADDR)goto done;
  if(physical&&nt){
    unsigned nj=0;
    for(unsigned b=0;b<f->nb;b++)nj+=f->block[b].exit==AIR_JMPI;
    if(nj>65536u/nt)goto done;
  }
  ok=air_flow_build_mode(f,g,targets,nt,!physical)&&air_flow_index(g);
done:
  free(targets);return ok;
}

typedef struct {
  void *slab;
  AirFlow graph;
  unsigned *head, *link, *order, *writes;
  uint8_t *read, *write, *live, *exposed;
  AirSsaFact *in, *out;
} AirSsaWide;

static void air_ssa_wide_free(AirSsaWide *w) {
  air_flow_free(&w->graph); free(w->slab);
}
static int air_ssa_wide_slot(AirFunction *f, AirAllocation *a, AirSsaWide *w,
                             unsigned slot, unsigned *budget, AirSsaStats *stats) {
  unsigned n=w->graph.n, count=0, top=0;
  int sparse=air_flow_sparse_dispatch(f),has_fact=!sparse;
  /* A single write of an opaque result (e.g. a call or load) cannot
     rematerialize, and with an observed read its one store has no
     profitable predecessor-shadow to delete. Leaving it unchanged is safe
     regardless of reachability; avoid an entire graph solve for the many
     cold, short-lived exported results in generated interpreters. */
  if(sparse&&w->writes[slot]==1){
    for(unsigned p=w->head[slot];p;p=w->link[p-1]){
      if(!air_flow_charge(budget,1))return 0;
      if(f->v[p-1].op==AIR_VSET){
        if(air_ssa_fact_indexed(f,AIR_SSA_DEF_BASE+p-1,NULL,0,w->writes).kind!=AIR_SSA_KNOWN)return 1;
        break;
      }
    }
  }
  if(!air_flow_charge(budget,n)) return 0;
  memset(w->graph.tail,0,n*sizeof *w->graph.tail); memset(w->in,0,n*sizeof *w->in);
  memset(w->out,0,n*sizeof *w->out); memset(w->graph.queued,0,n);
  for(unsigned p=w->head[slot];p;p=w->link[p-1]) {
    unsigned i=p-1,k=w->graph.block[i];
    if (!air_flow_charge(budget,1)) return 0;
    if(!w->graph.reachable[k]) continue;
    w->order[count++]=i;
    if(f->v[i].op==AIR_VSET){
      w->graph.tail[k]=p;
      if(!has_fact)has_fact=air_ssa_fact_indexed(f,AIR_SSA_DEF_BASE+i,NULL,0,w->writes).kind==AIR_SSA_KNOWN;
    }
  }
  if (!count) return 1;
  w->in[0].kind=AIR_SSA_VARYING;
  if(has_fact)air_flow_push(&w->graph,&top,0);
  while(top) {
    unsigned k=w->graph.queue[--top]; w->graph.queued[k]=0;
    if(!air_flow_charge(budget,1+w->graph.off[k+1]-w->graph.off[k])) return 0;
    AirSsaFact fact=w->graph.tail[k]?air_ssa_fact_indexed(f,AIR_SSA_DEF_BASE+w->graph.tail[k]-1,NULL,0,w->writes):w->in[k];
    if(fact.kind==w->out[k].kind) continue;
    w->out[k]=fact;
    for(unsigned p=w->graph.off[k];p<w->graph.off[k+1];p++) {
      unsigned t=w->graph.to[p]; AirSsaFact next=air_ssa_meet(w->in[t],fact);
      if(next.kind!=w->in[t].kind) {w->in[t]=next; air_flow_push(&w->graph,&top,t);}
    }
  }
  /* Reserve the remaining linear passes before mutating this slot. */
  if (!air_flow_charge(budget, n+count*2+w->graph.off[n])) return 0;
  unsigned prev=UINT_MAX; AirSsaFact cur={0};
  memset(w->live,0,n); memset(w->exposed,0,n); memset(w->graph.tail,0,n*sizeof *w->graph.tail);
  stats->slots++;
  for(unsigned p=0;p<count;p++) {
    unsigned i=w->order[p],k=w->graph.block[i]; AirValue *v=&f->v[i];
    if(k!=prev) {cur=w->in[k]; prev=k;}
    if(v->op==AIR_VSET) {
      cur=air_ssa_fact_indexed(f,AIR_SSA_DEF_BASE+i,NULL,0,w->writes); w->graph.tail[k]=i+1;
    } else if(v->op==AIR_VGET) {
      if(cur.kind==AIR_SSA_KNOWN && cur.type==v->type &&
         (cur.root!=AIR_VGET ||
          (f->vars[cur.imm].type==v->type && f->vars[cur.imm].vec_bytes==v->vec_bytes))) {
        *v=(AirValue){.op=cur.root,.aux=cur.aux,.type=v->type,.imm=cur.imm,
                      .line=v->line,.debug_location=v->debug_location,.vec_bytes=v->vec_bytes};
        stats->folds++;
      } else if(!w->graph.tail[k]) {w->exposed[k]=1;}
    }
  }
  /* Pruned live-in propagation. If budget runs out, retain every store. */
  for(unsigned k=0;k<n;k++) if(w->exposed[k]) {w->live[k]=1; w->graph.queue[top++]=k;}
  while(top) {
    unsigned k=w->graph.queue[--top];
    if(!air_flow_charge(budget,1+w->graph.roff[k+1]-w->graph.roff[k])) return 0;
    for(unsigned p=w->graph.roff[k];p<w->graph.roff[k+1];p++) {
      unsigned t=w->graph.from[p];
      if(w->graph.reachable[t] && !w->graph.tail[t] && !w->live[t]) {w->live[t]=1;w->graph.queue[top++]=t;}
    }
  }
  prev=UINT_MAX; int needed=0;
  while(count) {
    unsigned i=w->order[--count],k=w->graph.block[i]; AirValue *v=&f->v[i];
    if(k!=prev) {
      needed=0; prev=k;
      for(unsigned p=w->graph.off[k];p<w->graph.off[k+1];p++) needed|=w->live[w->graph.to[p]];
    }
    if(v->op==AIR_VGET) needed=1;
    else if(v->op==AIR_VSET) {
      if(!needed && a->last[i]==i+1) {air_make_nop(v); w->writes[slot]--; stats->dead++;}
      needed=0;
    }
  }
  return 1;
}
static AirSsaStats air_global_ssa_wide_mode(AirFunction *f, AirAllocation *a,
                                      unsigned max_slots,unsigned work_budget,int keep_ids) {
  AirSsaStats stats={0}; AirSsaWide w={0};
  unsigned n=f->nb,m=f->nv,s=f->nvars,budget=work_budget ? work_budget : AIR_SSA_WIDE_WORK;
  if(!n || n>AIR_MAX_BLOCKS || m>AIR_MAX_VALUES || !s || s>AIR_MAX_VALUES)return stats;
  if((m>AIR_SSA_WIDE_LIMIT || s>AIR_SSA_WIDE_LIMIT)&&!air_flow_sparse_dispatch(f)&&!air_flow_enabled())return stats;
  unsigned *targets=NULL,nt=0;
  if(!air_ssa_indirect_targets(f,&targets,&nt))return stats;
  if(!air_flow_build(f,&w.graph,targets,nt))goto done;
  n=w.graph.n;
  /* Pack slot scratch arrays into one zeroed slab ordered by
   * alignment (AirSsaFact -> unsigned -> uint8_t). */
  size_t c_fact = (size_t)n * 2u;
  size_t c_u32  = (size_t)m * 2u + 2u*s;
  size_t c_u8   = (size_t)n * 2u + (size_t)s * 2u;
  size_t bytes  = c_fact * sizeof(AirSsaFact) + c_u32 * sizeof(unsigned) + c_u8;
  w.slab = calloc(1, bytes ? bytes : 1u);
  if (!w.slab) goto done;
  {
    unsigned char *cur = (unsigned char *)w.slab;
    w.in  = (AirSsaFact *)cur; cur += (size_t)n * sizeof(AirSsaFact);
    w.out = (AirSsaFact *)cur; cur += (size_t)n * sizeof(AirSsaFact);
    w.writes = (unsigned *)cur; cur += (size_t)s * sizeof(unsigned);
    w.head  = (unsigned *)cur; cur += (size_t)s * sizeof(unsigned);
    w.link  = (unsigned *)cur; cur += (size_t)m * sizeof(unsigned);
    w.order = (unsigned *)cur; cur += (size_t)m * sizeof(unsigned);
    w.read      = cur; cur += s;
    w.write     = cur; cur += s;
    w.live      = cur; cur += n;
    w.exposed   = cur;
  }
  for(unsigned i=m;i--;) {
    const AirValue *v=&f->v[i];
    if((!nt&&v->op==AIR_LADDR) || v->op==AIR_WASM_TRY || v->op==AIR_WASM_LONGJMP || v->op==AIR_WASM_AOT_YIELD) goto done;
    if(v->op!=AIR_VGET && v->op!=AIR_VSET)continue;
    if(v->imm>=s)goto done;
    /* Include dead stores until they actually become NOPs. */
    if(v->op==AIR_VSET)w.writes[v->imm]++;
    if(!a->last[i])continue;
    if(v->op==AIR_VGET) w.read[v->imm]=1; else w.write[v->imm]=1;
    w.link[i]=w.head[v->imm]; w.head[v->imm]=i+1;
  }
  unsigned done_slots = 0;
  for(unsigned slot=0;slot<s;slot++) if(w.read[slot]&&w.write[slot]) {
    if(max_slots && done_slots >= max_slots) break;
    done_slots++;
    if(!air_ssa_wide_slot(f,a,&w,slot,&budget,&stats)) break;
  }
  if(stats.folds||stats.dead) {
    if(!keep_ids)air_ssa_compact_vars_buf(f,w.head);
    else{
      /* A later physical-SSA request indexes these exact source slots.
         Count remaining accesses without renumbering their identities. */
      for(unsigned j=0;j<s;j++)f->vars[j].uses=0;
      for(unsigned i=0;i<m;i++)if(f->v[i].op==AIR_VSET||f->v[i].op==AIR_VGET)
        ++f->vars[f->v[i].imm].uses;
    }
  }
done:
  free(targets); air_ssa_wide_free(&w); return stats;
}
static inline AirSsaStats air_global_ssa_wide_caps(AirFunction *f,AirAllocation *a,
                                                    unsigned max_slots,unsigned work_budget){
  return air_global_ssa_wide_mode(f,a,max_slots,work_budget,0);
}
static inline AirSsaStats air_global_ssa_wide(AirFunction *f,AirAllocation *a) {
  return air_global_ssa_wide_caps(f, a, 0, AIR_SSA_WIDE_WORK);
}
