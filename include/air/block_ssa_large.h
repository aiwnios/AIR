/* Sparse, heap-sized virtual-slot analysis for functions outside the small
 * bitset path. The graph and instruction-to-block index are shared by slots.
 * No frame alias assumptions; indirect control requires a finite target proof. */
#include <limits.h>
#include <stdio.h>
#include "block_flow.h"
#include "pass_state.h"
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
static inline int air_flow_dispatch_cfg_ex(const AirFunction *f,AirFlow *g,int indirect,int physical,int allow_meta){
  if(!air_flow_sparse_dispatch(f)||!air_flow_safe_ex(f,1,allow_meta))return 0;
  if(g->off||g->idom)return 0; /* only a fresh, consumer-owned graph */
  unsigned *targets=NULL,nt=0;
  if(!air_ssa_indirect_targets(f,&targets,&nt))return 0;
  int ok=0;
  if(indirect!=!!nt)goto done;
  if(!nt)for(unsigned i=0;i<f->nv;i++)if(f->v[i].op==AIR_RAW_ASM||f->v[i].op==AIR_LADDR)goto done;
  if(physical&&nt){
    unsigned nj=0;
    for(unsigned b=0;b<f->nb;b++)nj+=f->block[b].exit==AIR_JMPI;
    if(nj>262144u/nt)goto done;
  }
  ok=air_flow_build_mode(f,g,targets,nt,!physical)&&air_flow_index(g);
done:
  free(targets);return ok;
}
static inline int air_flow_dispatch_cfg(const AirFunction *f,AirFlow *g,int indirect,int physical){
  return air_flow_dispatch_cfg_ex(f,g,indirect,physical,0);
}

typedef struct {
  void *slab;
  AirFlow graph;
  unsigned *head, *link, *order, *writes;
  uint8_t *read, *write, *live, *exposed;
  /* One payload per known last writer; edge transport needs only a
   * representative. A fixed writer's payload is frozen before rewrites. */
  AirSsaFact *payload;
  unsigned *rep; uint8_t *out_kind;
  unsigned local_queries; /* whole-function completion bound permits a reverse demand solve */
  unsigned varying_work; /* exact forward queue charge, shared by every all-varying slot */
} AirSsaWide;

static void air_ssa_wide_free(AirSsaWide *w) {
  air_flow_free(&w->graph); free(w->slab);
}
/* Value at entry to a single exposed read block. Walk backward only until
 * last writes (including a loop-carried write in the read block itself).
 * A reachable path without a write is VARYING, never an initialized value. */
static AirSsaFact air_ssa_wide_incoming(const AirFunction *f, AirSsaWide *w,
                                        unsigned read_block) {
  const AirSsaFact uncertain={.kind=AIR_SSA_VARYING};
  if(!read_block)return uncertain;
  AirFlow *g=&w->graph; unsigned top=0; AirSsaFact meet={0};
  g->queue[top++]=read_block;g->queued[read_block]=1;
  while(top){
    unsigned b=g->queue[--top];
    for(unsigned e=g->roff[b];e<g->roff[b+1];e++){
      unsigned pred=g->from[e];
      if(!g->reachable[pred])continue;
      if(g->tail[pred]){
        AirSsaFact v=air_ssa_fact_indexed(f,AIR_SSA_DEF_BASE+g->tail[pred]-1,NULL,0,w->writes);
        meet=air_ssa_meet(meet,v);
        if(meet.kind==AIR_SSA_VARYING)return meet;
      }else if(!pred)return uncertain;
      else if(!g->queued[pred]) {g->queued[pred]=1;g->queue[top++]=pred;}
    }
  }
  return meet;
}
static int air_ssa_wide_slot(AirFunction *f, AirAllocation *a, AirSsaWide *w,
                             unsigned slot, unsigned *budget, AirSsaStats *stats) {
  unsigned n=w->graph.n, count=0, top=0, exposed=UINT_MAX;
  int sparse=air_flow_sparse_dispatch(f),has_fact=0;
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
  memset(w->graph.tail,0,n*sizeof *w->graph.tail); memset(w->graph.queued,0,n);
  for(unsigned p=w->head[slot];p;p=w->link[p-1]) {
    unsigned i=p-1,k=w->graph.block[i];
    if (!air_flow_charge(budget,1)) return 0;
    if(!w->graph.reachable[k]) continue;
    w->order[count++]=i;
    if(f->v[i].op==AIR_VSET){
      w->graph.tail[k]=p;
      if(!has_fact)has_fact=air_ssa_fact_indexed(f,AIR_SSA_DEF_BASE+i,NULL,0,w->writes).kind==AIR_SSA_KNOWN;
    } else if (w->local_queries && !w->graph.tail[k] && exposed!=k) {
      exposed=exposed==UINT_MAX?k:UINT_MAX-1u;
    }
  }
  if (!count) return 1;
  /* With no known reaching definition, every reachable block has VARYING
   * input/output in the ordinary forward solver. Each is popped once:
   * PENDING changes to VARYING exactly once, including on loop backedges.
   * Reuse the graph's exact work charge across slots rather than rebuilding
   * identical in/out vectors. On budget shortage run the original traversal
   * to preserve its intermediate charge and failure behavior. Sparse dispatch
   * already has a distinct no-fact fast path; keep that policy unchanged. */
  int all_varying=0;
  if(!sparse&&!has_fact){
    if(!w->varying_work)
      for(unsigned k=0;k<n;k++)if(w->graph.reachable[k])
        w->varying_work+=1u+w->graph.off[k+1]-w->graph.off[k];
    all_varying=air_flow_charge(budget,w->varying_work);
  }
  enum { PENDING=0, VARYING=1, DEFINED=2 };
  AirSsaFact direct={.kind=AIR_SSA_VARYING};
  int one=has_fact && exposed<n;
  if(one){
    /* Both the old forward worklist and the reversed read query fit this
     * precharged allowance; the admission proof covers ALL other slots. */
    if(!air_flow_charge(budget,2u*(n+w->graph.off[n])))return 0;
    direct=air_ssa_wide_incoming(f,w,exposed);
  }
  if(!all_varying&&!one){
    memset(w->rep,0,n*sizeof *w->rep); memset(w->out_kind,0,n);
    w->rep[0]=VARYING;
    if(has_fact||!sparse)air_flow_push(&w->graph,&top,0);
  }
  while(top) {
    unsigned k=w->graph.queue[--top]; w->graph.queued[k]=0;
    if(!air_flow_charge(budget,1+w->graph.off[k+1]-w->graph.off[k])) return 0;
    unsigned token=w->rep[k];
    if(w->graph.tail[k]){
      if(w->out_kind[k]) continue; /* invariant transfer; already propagated */
      AirSsaFact fct=air_ssa_fact_indexed(f,AIR_SSA_DEF_BASE+w->graph.tail[k]-1,NULL,0,w->writes);
      token=VARYING;
      if(fct.kind==AIR_SSA_KNOWN){w->payload[k]=fct;token=DEFINED+k;}
    }
    unsigned kind=token>=DEFINED?AIR_SSA_KNOWN:token==VARYING?AIR_SSA_VARYING:AIR_SSA_PENDING;
    if(kind==w->out_kind[k])continue;
    w->out_kind[k]=(uint8_t)kind;
    for(unsigned p=w->graph.off[k];p<w->graph.off[k+1];p++){
      unsigned t=w->graph.to[p],old=w->rep[t];
      if(old==VARYING||old==token||token==PENDING)continue;
      unsigned next=token;
      if(old!=PENDING){
        /* Distinct defining blocks may carry the same typed payload. A
         * token is a fast identity proof, never a proof of inequality. */
        if(token>=DEFINED && air_ssa_meet(w->payload[old-DEFINED],
             w->payload[token-DEFINED]).kind==AIR_SSA_KNOWN)continue;
        next=VARYING;
      }
      w->rep[t]=next; air_flow_push(&w->graph,&top,t);
    }
  }
  /* Reserve the remaining linear passes before mutating this slot. */
  if (!air_flow_charge(budget, n+count*2+w->graph.off[n])) return 0;
  unsigned prev=UINT_MAX; int seen_store=0; AirSsaFact cur={0};
  /* The first scan already collected the exact last reachable store in
   * each block. This rewrite changes only reads, not stores. Track whether
   * the current block has seen its first store locally and keep the original
   * tail map for backwards liveness. The sorted access list visits blocks
   * in physical order, so enqueue each exposed block on its first read in
   * exactly the old ascending-block order without a second full graph scan. */
  memset(w->live,0,n);
  stats->slots++;
  for(unsigned p=0;p<count;p++) {
    unsigned i=w->order[p],k=w->graph.block[i]; AirValue *v=&f->v[i];
    if(k!=prev) {
      unsigned tok=all_varying||one?VARYING:w->rep[k];
      cur=tok>=DEFINED?w->payload[tok-DEFINED]:(AirSsaFact){.kind=tok?AIR_SSA_VARYING:AIR_SSA_PENDING};
      if(one && k==exposed)cur=direct;
      prev=k;seen_store=0;
    }
    if(v->op==AIR_VSET) {
      cur=air_ssa_fact_indexed(f,AIR_SSA_DEF_BASE+i,NULL,0,w->writes);seen_store=1;
    } else if(v->op==AIR_VGET) {
      if(cur.kind==AIR_SSA_KNOWN && cur.type==v->type &&
         (cur.root!=AIR_VGET ||
          (f->vars[cur.imm].type==v->type && f->vars[cur.imm].vec_bytes==v->vec_bytes))) {
        *v=(AirValue){.op=cur.root,.aux=cur.aux,.type=v->type,.imm=cur.imm,
                      .line=v->line,.debug_location=v->debug_location,.vec_bytes=v->vec_bytes};
        stats->folds++;
      } else if(!seen_store&&!w->live[k]) {w->live[k]=1;w->graph.queue[top++]=k;}
    }
  }
  /* Pruned live-in propagation. If budget runs out, retain every store. */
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
/* Every write of a compiler-owned slot may guarantee the same extension
 * even if its first store is not in block zero. Keep the existing KnownBits
 * projection, but prove definite initialization on the actual conservative
 * CFG, including the shared GNU-label target hub. No C memory facts.
 * Only consider slots with a potentially removable observed extension. */
static unsigned air_ssa_dispatch_extensions_ps(AirFunction *f, AirSsaWide *w, AirPassState *ps){
  enum { MAX_PICK=12, EXT_WORK=1u<<22 };
  unsigned m=f->nv,s=f->nvars,n=w->graph.n,budget=EXT_WORK,folds=0;
  if(!air_flow_sparse_dispatch(f)||!m||!s||m>262144||s>8192||n>16385||
     f->npins||f->has_setjmp||f->x64_gnu_setjmp||f->bc_fail_fn||f->is_vararg||
     f->x64_cfi||f->block_counts||f->branch_prob||f->ncir_hazard_certs)return 0;
  if(!air_flow_charge(&budget,3*m+(MAX_PICK+3)*s))return 0;
  const AirKnownState *ks = ps ? air_ps_known(ps) : NULL;
  memset(w->head,0,s*sizeof *w->head);memset(w->writes,0,s*sizeof *w->writes);
  memset(w->read,0,s);memset(w->write,0,s);
  for(unsigned i=m;i--;){
    const AirValue *v=f->v+i;if(v->op!=AIR_VSET&&v->op!=AIR_VGET)continue;
    if(v->imm>=s)return 0;
    unsigned slot=(unsigned)v->imm;
    w->link[i]=w->head[slot];w->head[slot]=i+1;
    if(v->op!=AIR_VSET||(w->write[slot]&&!w->read[slot]))continue;
    if(v->a>=m||!air_flow_charge(&budget,32))return 0;
    uint8_t mask=!v->symbol_kind&&!f->v[v->a].symbol_kind&&
      air_int_width(f->vars[slot].type)==64&&air_int_width(f->v[v->a].type)==64?
      (ks ? (uint8_t)(air_ps_known_flags(ks, v->a) & 63u)
          : air_kb_ext_mask(air_kb_value(f,v->a,NULL,0,3))):0;
    w->read[slot]=w->write[slot]?(uint8_t)(w->read[slot]&mask):mask;w->write[slot]=1;
  }
  for(unsigned i=0;i<m;i++){
    const AirValue *v=f->v+i;
    if((v->op!=AIR_SEXT&&v->op!=AIR_ZEXT)||v->symbol_kind||air_int_width(v->type)!=64)continue;
    if(v->a>=m)return 0;
    const AirValue *g=f->v+v->a;
    if(g->op==AIR_VGET&&!g->symbol_kind&&air_int_width(g->type)==64&&w->write[g->imm]&&
       air_kb_ext_mask_has(w->read[g->imm],v->op==AIR_SEXT,(unsigned)v->aux))++w->writes[g->imm];
  }
  for(unsigned pick=0;pick<MAX_PICK;pick++){
    unsigned at=0;for(unsigned j=1;j<s;j++)if(w->writes[j]>w->writes[at])at=j;
    if(!w->writes[at]||!air_flow_charge(&budget,2*n))break;
    w->writes[at]=0;
    memset(w->exposed,0,n);memset(w->graph.queued,0,n);
    for(unsigned p=w->head[at];p;p=w->link[p-1]){
      if(!air_flow_charge(&budget,1))goto apply;
      unsigned b=w->graph.block[p-1];
      if(!w->exposed[b])w->exposed[b]=f->v[p-1].op==AIR_VSET?1:2;
    }
    unsigned top=1;w->graph.queue[0]=0;w->graph.queued[0]=1;int ok=1;
    while(top){
      unsigned b=w->graph.queue[--top];if(w->exposed[b]==2){ok=0;break;}if(w->exposed[b]==1)continue;
      if(!air_flow_charge(&budget,1+w->graph.off[b+1]-w->graph.off[b]))goto apply;
      for(unsigned e=w->graph.off[b];e<w->graph.off[b+1];e++){
        unsigned t=w->graph.to[e];if(!w->graph.queued[t]){w->graph.queued[t]=1;w->graph.queue[top++]=t;}
      }
    }
    if(ok)w->write[at]|=2;
  }
apply:
  for(unsigned i=0;i<m;i++){
    AirValue *v=f->v+i;
    if((v->op!=AIR_SEXT&&v->op!=AIR_ZEXT)||v->symbol_kind||air_int_width(v->type)!=64)continue;
    const AirValue *g=f->v+v->a;
    if(g->op!=AIR_VGET||g->symbol_kind||air_int_width(g->type)!=64||!(w->write[g->imm]&2)||
       !air_kb_ext_mask_has(w->read[g->imm],v->op==AIR_SEXT,(unsigned)v->aux))continue;
    *v=(AirValue){.op=AIR_COPY,.type=v->type,.a=v->a,.line=v->line,.debug_location=v->debug_location};
    ++folds;
  }
  if(getenv("AIR_SSA_EXT_TRACE"))fprintf(stderr,"AIR dispatch known-bits: blocks=%u slots=%u folds=%u\n",f->nb,s,folds);
  return folds;
}

static AirSsaStats air_global_ssa_wide_ps(AirFunction *f, AirAllocation *a,
                                      unsigned max_slots,unsigned work_budget,int keep_ids,
                                      AirPassState *ps) {
  AirSsaStats stats={0}; AirSsaWide w={0};
  int borrowed_graph = 0;
  unsigned n=f->nb,m=f->nv,s=f->nvars,budget=work_budget ? work_budget : AIR_SSA_WIDE_WORK;
  if(!n || n>AIR_MAX_BLOCKS || m>AIR_MAX_VALUES || !s || s>AIR_MAX_VALUES)return stats;
  if((m>AIR_SSA_WIDE_LIMIT || s>AIR_SSA_WIDE_LIMIT)&&!air_flow_sparse_dispatch(f)&&!air_flow_enabled())return stats;
  unsigned *targets=NULL,nt=0;
  if(!air_ssa_indirect_targets(f,&targets,&nt))return stats;
  if(ps) {
    int physical = !(air_flow_sparse_dispatch(f) || air_flow_enabled());
    AirFlow *g = air_ps_flow_targets(ps, targets, nt, physical);
    if(!g) goto done;
    w.graph = *g;
    borrowed_graph = 1;
  } else {
    if(!air_flow_build(f,&w.graph,targets,nt))goto done;
  }
  n=w.graph.n;
  /* Each reachable block is popped at most twice in the forward lattice
   * and once in backward liveness. All slot access lists together contain
   * <= m values; include the sparse preliminary single-write test. This
   * sufficient bound means a different work order cannot change which
   * slots finish under the caller's budget. Omit demand queries otherwise. */
  w.local_queries=f->is_aot && n>=16u &&
      (uint64_t)s*(5ull*n+4ull*w.graph.off[n])+4ull*m<=budget;

  /* Pack slot scratch arrays into one zeroed slab ordered by
   * alignment (AirSsaFact -> unsigned -> uint8_t). */
  size_t c_fact = n;
  size_t c_u32  = (size_t)m * 2u + 2u*s + n;
  size_t c_u8   = (size_t)n * 3u + (size_t)s * 2u;
  size_t bytes  = c_fact * sizeof(AirSsaFact) + c_u32 * sizeof(unsigned) + c_u8;
  w.slab = calloc(1, bytes ? bytes : 1u);
  if (!w.slab) goto done;
  {
    unsigned char *cur = (unsigned char *)w.slab;
    w.payload = (AirSsaFact *)cur; cur += (size_t)n * sizeof *w.payload;
    w.rep = (unsigned *)cur; cur += (size_t)n * sizeof *w.rep;
    w.writes = (unsigned *)cur; cur += (size_t)s * sizeof(unsigned);
    w.head  = (unsigned *)cur; cur += (size_t)s * sizeof(unsigned);
    w.link  = (unsigned *)cur; cur += (size_t)m * sizeof(unsigned);
    w.order = (unsigned *)cur; cur += (size_t)m * sizeof(unsigned);
    w.read      = cur; cur += s;
    w.write     = cur; cur += s;
    w.live      = cur; cur += n;
    w.out_kind  = cur; cur += n;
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
  if(!max_slots&&(!work_budget||work_budget==AIR_SSA_WIDE_WORK))
    stats.folds+=air_ssa_dispatch_extensions_ps(f,&w,ps);
  if(stats.folds||stats.dead) {
    if(!keep_ids)air_ssa_compact_vars_buf(f,w.head);
    else{
      /* A later physical-SSA request indexes these exact source slots.
         Count remaining accesses without renumbering their identities. */
      for(unsigned j=0;j<s;j++)f->vars[j].uses=0;
      for(unsigned i=0;i<m;i++)if(f->v[i].op==AIR_VSET||f->v[i].op==AIR_VGET)
        ++f->vars[f->v[i].imm].uses;
    }
    if(ps) air_pass_invalidate(ps, AIR_MUT_VALUES | AIR_MUT_SLOTS);
  }
done:
  free(targets);
  if(borrowed_graph) {
    if(w.graph.queued) memset(w.graph.queued, 0, w.graph.n);
    w.graph = (AirFlow){0};
  }
  air_ssa_wide_free(&w); return stats;
}
static inline AirSsaStats air_global_ssa_wide_mode(AirFunction *f, AirAllocation *a,
                                      unsigned max_slots,unsigned work_budget,int keep_ids) {
  return air_global_ssa_wide_ps(f,a,max_slots,work_budget,keep_ids,NULL);
}
static inline AirSsaStats air_global_ssa_wide_caps(AirFunction *f,AirAllocation *a,
                                                    unsigned max_slots,unsigned work_budget){
  return air_global_ssa_wide_mode(f,a,max_slots,work_budget,0);
}
static inline AirSsaStats air_global_ssa_wide(AirFunction *f,AirAllocation *a) {
  return air_global_ssa_wide_caps(f, a, 0, AIR_SSA_WIDE_WORK);
}
