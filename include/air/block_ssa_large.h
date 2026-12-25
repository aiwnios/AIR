/* Sparse, heap-sized virtual-slot analysis for functions outside the small
 * bitset path. The graph and instruction-to-block index are shared by slots.
 * No frame alias assumptions; indirect control requires a finite target proof. */
#include <limits.h>
#define AIR_SSA_WIDE_LIMIT 65536u
#define AIR_SSA_WIDE_EDGE_LIMIT (1u<<20)
#define AIR_SSA_WIDE_WORK (1u<<23)

typedef struct {
  void *slab;
  unsigned *off, *to, *roff, *from, *block;
  unsigned *head, *link, *order, *queue, *tail;
  uint8_t *queued, *reachable, *read, *write, *live, *exposed;
  AirSsaFact *in, *out;
} AirSsaWide;

static void air_ssa_wide_free(AirSsaWide *w) {
  free(w->to); free(w->from); free(w->slab);
}
static int air_ssa_wide_graph(const AirFunction *f, AirSsaWide *w,
                              const unsigned *targets,unsigned nt) {
  unsigned n = f->nb, edges = 0;
  for (unsigned k=0;k<n;k++) {
    const AirBlock *b=&f->block[k];
    unsigned add=0;
    switch (b->exit) {
    case AIR_RET: case AIR_TRAP: break;
    case AIR_JNZ: add=2; break;
    case AIR_NEXT: case AIR_JMP: add=1; break;
    case AIR_JMPI: if(!nt)return 0; add=nt; break;
    case AIR_SWITCH:
      if (b->target>=f->nswitches) return 0;
      if (f->switches[b->target].count>=AIR_SSA_WIDE_EDGE_LIMIT) return 0;
      add=f->switches[b->target].count+1; break;
    default: return 0;
    }
    if (add>AIR_SSA_WIDE_EDGE_LIMIT-edges) return 0;
    w->off[k]=edges; edges+=add;
    for (unsigned i=b->start;i<b->end;i++) w->block[i]=k;
  }
  w->off[n]=edges;
  w->to=calloc(edges?edges:1,sizeof *w->to);
  w->from=calloc(edges?edges:1,sizeof *w->from);
  if (!w->to || !w->from) return 0;
  for (unsigned k=0;k<n;k++) {
    const AirBlock *b=&f->block[k]; unsigned j=w->off[k];
    switch (b->exit) {
    case AIR_JNZ: w->to[j++]=k+1; w->to[j++]=b->target; break;
    case AIR_NEXT: w->to[j++]=k+1; break;
    case AIR_JMP: w->to[j++]=b->target; break;
    case AIR_JMPI: memcpy(w->to+j,targets,(size_t)nt*sizeof *targets); j+=nt; break;
    case AIR_SWITCH: {
      const AirSwitch *s=&f->switches[b->target];
      if (s->start>f->nswitch_cases || s->count>f->nswitch_cases-s->start) return 0;
      w->to[j++]=s->default_block;
      for(unsigned p=0;p<s->count;p++) w->to[j++]=f->switch_cases[s->start+p].block;
      break;
    }
    default:break;
    }
    for (j=w->off[k];j<w->off[k+1];j++) {
      if(w->to[j]>=n) return 0;
      w->roff[w->to[j]+1]++;
    }
  }
  for(unsigned k=1;k<=n;k++) w->roff[k]+=w->roff[k-1];
  memcpy(w->tail,w->roff,n*sizeof *w->tail);
  for(unsigned k=0;k<n;k++) for(unsigned j=w->off[k];j<w->off[k+1];j++)
    w->from[w->tail[w->to[j]]++]=k;
  unsigned top=0; w->queue[top++]=0; w->reachable[0]=1;
  while(top) {
    unsigned k=w->queue[--top];
    for(unsigned j=w->off[k];j<w->off[k+1];j++) {
      unsigned t=w->to[j]; if(!w->reachable[t]) {w->reachable[t]=1; w->queue[top++]=t;}
    }
  }
  return 1;
}
static int air_ssa_wide_charge(unsigned *budget, unsigned cost) {
  if (cost>*budget) return 0;
  *budget-=cost; return 1;
}
static void air_ssa_wide_push(AirSsaWide *w, unsigned *top, unsigned k) {
  if (!w->queued[k]) { w->queued[k]=1; w->queue[(*top)++]=k; }
}
static int air_ssa_wide_slot(AirFunction *f, AirAllocation *a, AirSsaWide *w,
                             unsigned slot, unsigned *budget, AirSsaStats *stats) {
  unsigned n=f->nb, count=0, top=0;
  if(!air_ssa_wide_charge(budget,n)) return 0;
  memset(w->tail,0,n*sizeof *w->tail); memset(w->in,0,n*sizeof *w->in);
  memset(w->out,0,n*sizeof *w->out); memset(w->queued,0,n);
  for(unsigned p=w->head[slot];p;p=w->link[p-1]) {
    unsigned i=p-1,k=w->block[i];
    if (!air_ssa_wide_charge(budget,1)) return 0;
    if(!w->reachable[k]) continue;
    w->order[count++]=i;
    if(f->v[i].op==AIR_VSET) w->tail[k]=p;
  }
  if (!count) return 1;
  w->in[0].kind=AIR_SSA_VARYING;
  air_ssa_wide_push(w,&top,0);
  while(top) {
    unsigned k=w->queue[--top]; w->queued[k]=0;
    if(!air_ssa_wide_charge(budget,1+w->off[k+1]-w->off[k])) return 0;
    AirSsaFact fact=w->tail[k]?air_ssa_fact(f,AIR_SSA_DEF_BASE+w->tail[k]-1,NULL,0):w->in[k];
    if(fact.kind==w->out[k].kind) continue;
    w->out[k]=fact;
    for(unsigned p=w->off[k];p<w->off[k+1];p++) {
      unsigned t=w->to[p]; AirSsaFact next=air_ssa_meet(w->in[t],fact);
      if(next.kind!=w->in[t].kind) {w->in[t]=next; air_ssa_wide_push(w,&top,t);}
    }
  }
  /* Reserve the remaining linear passes before mutating this slot. */
  if (!air_ssa_wide_charge(budget, n+count*2+w->off[n])) return 0;
  unsigned prev=UINT_MAX; AirSsaFact cur={0};
  memset(w->live,0,n); memset(w->exposed,0,n); memset(w->tail,0,n*sizeof *w->tail);
  stats->slots++;
  for(unsigned p=0;p<count;p++) {
    unsigned i=w->order[p],k=w->block[i]; AirValue *v=&f->v[i];
    if(k!=prev) {cur=w->in[k]; prev=k;}
    if(v->op==AIR_VSET) {
      cur=air_ssa_fact(f,AIR_SSA_DEF_BASE+i,NULL,0); w->tail[k]=i+1;
    } else if(v->op==AIR_VGET) {
      if(cur.kind==AIR_SSA_KNOWN && cur.type==v->type &&
         (cur.root!=AIR_VGET || f->vars[cur.imm].type==v->type)) {
        *v=(AirValue){.op=cur.root,.aux=cur.aux,.type=v->type,.imm=cur.imm,.line=v->line};
        stats->folds++;
      } else if(!w->tail[k]) {w->exposed[k]=1;}
    }
  }
  /* Pruned live-in propagation. If budget runs out, retain every store. */
  for(unsigned k=0;k<n;k++) if(w->exposed[k]) {w->live[k]=1; w->queue[top++]=k;}
  while(top) {
    unsigned k=w->queue[--top];
    if(!air_ssa_wide_charge(budget,1+w->roff[k+1]-w->roff[k])) return 0;
    for(unsigned p=w->roff[k];p<w->roff[k+1];p++) {
      unsigned t=w->from[p];
      if(w->reachable[t] && !w->tail[t] && !w->live[t]) {w->live[t]=1;w->queue[top++]=t;}
    }
  }
  prev=UINT_MAX; int needed=0;
  while(count) {
    unsigned i=w->order[--count],k=w->block[i]; AirValue *v=&f->v[i];
    if(k!=prev) {
      needed=0; prev=k;
      for(unsigned p=w->off[k];p<w->off[k+1];p++) needed|=w->live[w->to[p]];
    }
    if(v->op==AIR_VGET) needed=1;
    else if(v->op==AIR_VSET) {
      if(!needed && a->last[i]==i+1) {v->op=AIR_NOP; stats->dead++;}
      needed=0;
    }
  }
  return 1;
}
static AirSsaStats air_global_ssa_wide_caps(AirFunction *f, AirAllocation *a,
                                            unsigned max_slots, unsigned work_budget) {
  AirSsaStats stats={0}; AirSsaWide w={0};
  unsigned n=f->nb,m=f->nv,s=f->nvars,budget=work_budget ? work_budget : AIR_SSA_WIDE_WORK;
  if(n>AIR_SSA_WIDE_LIMIT || m>AIR_SSA_WIDE_LIMIT || s>AIR_SSA_WIDE_LIMIT || !s) return stats;
  unsigned *targets=NULL,nt=0;
  if(!air_ssa_indirect_targets(f,&targets,&nt))return stats;
  /* Pack all 16 per-function scratch arrays into one zeroed slab ordered by
   * alignment (AirSsaFact -> unsigned -> uint8_t), cutting 16 allocs/frees to 1. */
  size_t c_fact = (size_t)n * 2u;
  size_t c_u32  = (size_t)(n + 1u) * 2u + (size_t)m * 3u + (size_t)s + (size_t)n * 2u;
  size_t c_u8   = (size_t)n * 4u + (size_t)s * 2u;
  size_t bytes  = c_fact * sizeof(AirSsaFact) + c_u32 * sizeof(unsigned) + c_u8;
  w.slab = calloc(1, bytes ? bytes : 1u);
  if (!w.slab) goto done;
  {
    unsigned char *cur = (unsigned char *)w.slab;
    w.in  = (AirSsaFact *)cur; cur += (size_t)n * sizeof(AirSsaFact);
    w.out = (AirSsaFact *)cur; cur += (size_t)n * sizeof(AirSsaFact);
    w.off   = (unsigned *)cur; cur += (size_t)(n + 1u) * sizeof(unsigned);
    w.roff  = (unsigned *)cur; cur += (size_t)(n + 1u) * sizeof(unsigned);
    w.block = (unsigned *)cur; cur += (size_t)m * sizeof(unsigned);
    w.head  = (unsigned *)cur; cur += (size_t)s * sizeof(unsigned);
    w.link  = (unsigned *)cur; cur += (size_t)m * sizeof(unsigned);
    w.order = (unsigned *)cur; cur += (size_t)m * sizeof(unsigned);
    w.queue = (unsigned *)cur; cur += (size_t)n * sizeof(unsigned);
    w.tail  = (unsigned *)cur; cur += (size_t)n * sizeof(unsigned);
    w.queued    = cur; cur += n;
    w.reachable = cur; cur += n;
    w.read      = cur; cur += s;
    w.write     = cur; cur += s;
    w.live      = cur; cur += n;
    w.exposed   = cur;
  }
  for(unsigned i=m;i--;) {
    const AirValue *v=&f->v[i];
    if((!nt&&v->op==AIR_LADDR) || v->op==AIR_WASM_TRY || v->op==AIR_WASM_LONGJMP || v->op==AIR_WASM_AOT_YIELD) goto done;
    if(!a->last[i] || (v->op!=AIR_VGET && v->op!=AIR_VSET)) continue;
    if(v->imm>=s) goto done;
    if(v->op==AIR_VGET) w.read[v->imm]=1; else w.write[v->imm]=1;
    w.link[i]=w.head[v->imm]; w.head[v->imm]=i+1;
  }
  if(!air_ssa_wide_graph(f,&w,targets,nt)) goto done;
  unsigned done_slots = 0;
  for(unsigned slot=0;slot<s;slot++) if(w.read[slot]&&w.write[slot]) {
    if(max_slots && done_slots >= max_slots) break;
    done_slots++;
    if(!air_ssa_wide_slot(f,a,&w,slot,&budget,&stats)) break;
  }
  /* Reuse the now-dead index arrays to compact virtual variables. */
  if(stats.folds||stats.dead) {
    memset(w.head,0,s*sizeof *w.head);
    for(unsigned i=0;i<m;i++) if(f->v[i].op==AIR_VGET||f->v[i].op==AIR_VSET) w.head[f->v[i].imm]++;
    unsigned count=0;
    for(unsigned i=0;i<s;i++) if(w.head[i]) {unsigned uses=w.head[i];w.head[i]=count;f->vars[count++]=(AirVar){.type=f->vars[i].type,.uses=uses,.vec_bytes=f->vars[i].vec_bytes};}
    for(unsigned i=0;i<m;i++) if(f->v[i].op==AIR_VGET||f->v[i].op==AIR_VSET) f->v[i].imm=w.head[f->v[i].imm];
    f->nvars=count;
  }
done:
  free(targets); air_ssa_wide_free(&w); return stats;
}
static inline AirSsaStats air_global_ssa_wide(AirFunction *f,AirAllocation *a) {
  return air_global_ssa_wide_caps(f, a, 0, AIR_SSA_WIDE_WORK);
}
