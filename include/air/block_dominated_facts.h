/* Small scalar leaves, before local optimization. AIR values are block-local.
 * Only a word argument and immutable entry copies of it share an identity. */
#pragma once
#include "block_loop_cache.h"

enum { AIR_DF_SLOTS=64, AIR_DF_VALUES=512, AIR_DF_FIELDS=2, AIR_DF_TRIES=16 };
typedef struct {
  uint64_t dom[AIR_CFG_MAX_BLOCKS], loops;
  unsigned arg[AIR_DF_SLOTS]; /* argument + 1, zero for an unknown slot */
  uint64_t fold, taken;
} AirDominatedFacts;

static inline unsigned air_df_arg(const AirFunction *f,const AirDominatedFacts *d,
                                  unsigned id) {
  const AirValue *v=&f->v[id];
  if(v->aux||v->symbol_kind||air_int_width(v->type)!=64)return 0;
  if(v->op==AIR_VGET && v->imm<AIR_DF_SLOTS && f->vars[v->imm].type==v->type)
    return d->arg[v->imm];
  if(v->op!=AIR_ARG || (f->param_f64&&f->param_f64[v->imm]) ||
     (f->param_stack&&f->param_stack[v->imm].size))return 0;
  return (unsigned)v->imm+1;
}

/* The C adapter wraps truth values in ZERO and comparisons with numeric
 * zero, including inverted branches for fallthrough. Peel only those. */
static inline unsigned air_df_unwrap(const AirFunction *f,
                                   unsigned id,unsigned *inverted) {
  *inverted=0;
  for(unsigned depth=0;depth<6;depth++){
    const AirValue *v=&f->v[id];
    if(air_int_width(v->type)!=64||v->symbol_kind)break;
    if(v->op==AIR_ZERO){id=v->a;*inverted^=1;continue;}
    if(v->op!=AIR_ICMP||v->aux>AIR_CC_NE)break;
    unsigned z=v->b,other=v->a;
    if(f->v[z].op!=AIR_IMM){z=v->a;other=v->b;}
    if(!aa_numeric_imm(&f->v[z])||f->v[z].imm||air_int_width(f->v[z].type)!=64)break;
    id=other;
    *inverted^=v->aux==AIR_CC_EQ;
  }
  return id;
}

static inline int air_df_analyze(const AirFunction *f,AirDominatedFacts *d){
  if(!f||f->nb<3||f->nb>AIR_CFG_MAX_BLOCKS||f->nv>AIR_DF_VALUES||
     f->nvars>AIR_DF_SLOTS-AIR_DF_FIELDS||!f->argc||f->argc>64||
     f->ncalls||f->ncall_args||f->nasms||f->nswitches||f->x64_place_raw||
     !air_flow_safe(f))return 0;
  *d=(AirDominatedFacts){0};
  uint64_t seen=0;
  for(unsigned i=0;i<f->nv;i++){
    const AirValue *v=&f->v[i];
    if(v->debug_location||(!air_lc_pure(v->op)&&
       (!air_is_scalar_memory(v->op)||air_mem_is_volatile(v)||air_mem_has_unknown_mode(v))))
      return 0;
    if(v->op==AIR_VSET||v->op==AIR_VGET){
      unsigned slot=(unsigned)v->imm;
      uint64_t bit=UINT64_C(1)<<slot;
      if(v->op==AIR_VSET){
        /* An earlier read, a second definition or a non-entry writer
         * precludes a stable argument identity, even on a backedge. */
        d->arg[slot]=!(seen&bit)&&i<f->block[0].end&&!v->aux&&
            f->v[v->a].op==AIR_ARG&&f->v[v->a].type==f->vars[slot].type&&
            v->type==f->vars[slot].type?air_df_arg(f,d,v->a):0;
      }
      seen|=bit;
    }
  }
  AirCfg cfg;
  uint64_t pred[AIR_CFG_MAX_BLOCKS];
  if(!air_cfg_analyze_predecessors(f,&cfg,pred)||pred[0])return 0;
  for(uint64_t h=cfg.headers;h;)d->loops|=cfg.members[air_cfg_take(&h)];
  unsigned arg[AIR_CFG_MAX_BLOCKS]={0},inv[AIR_CFG_MAX_BLOCKS]={0};
  for(uint64_t s=cfg.reachable;s;){
    unsigned k=air_cfg_take(&s);
    const AirBlock *b=&f->block[k];
    d->dom[k]=air_cfg_dominator_chain(&cfg,k);
    if(b->exit==AIR_JNZ&&b->target!=k+1)
      arg[k]=air_df_arg(f,d,air_df_unwrap(f,b->result,&inv[k]));
  }
  /* A dominating block alone doesn't name an arm. Require a dominating
   * successor with just that incoming edge. Never infer facts from derefs. */
  for(unsigned k=1;k<f->nb;k++)if(arg[k]){
    for(unsigned child=k;child;child=cfg.idom[child]){
      unsigned p=cfg.idom[child];
      AirCfgEdgeFact edge;
      if(arg[p]!=arg[k]||pred[child]!=air_cfg_bit(p)||
         !air_cfg_query_edge(f,&cfg,p,child,&edge))continue;
      d->fold|=air_cfg_bit(k);
      if((edge.kind==AIR_CFG_EDGE_TAKEN)^inv[p]^inv[k])d->taken|=air_cfg_bit(k);
      break;
    }
  }
  return d->fold||d->loops;
}

/* Reuse the loop cache's address parser and write-through materializer.
 * A real, dominating load initializes each home. All stores must use the
 * same stable base and either miss the bytes or update all eight exactly.
 * Distinct parameters can alias. Neither TBAA nor pointer inequality helps. */
static inline int air_df_field(const AirFunction *f,const AirDominatedFacts *d,
                               unsigned block,unsigned seed,AirLoopCache *plan){
  const AirValue *ld=&f->v[seed];
  AirLcAddr key;
  if(!air_lc_addr(f,ld->a,&key))return 0;
  unsigned arg=air_df_arg(f,d,key.pos);
  if(!arg)return 0;
  *plan=(AirLoopCache){.seed=seed,.load=seed,.key=key};
  int in_loop=0;
  for(unsigned k=0;k<f->nb;k++){
    int dominated=k!=block&&(d->dom[k]&air_cfg_bit(block));
    for(unsigned i=f->block[k].start;i<f->block[k].end;i++){
      const AirValue *v=&f->v[i];
      AirLcAddr a;
      if(v->op==AIR_STORE){
        unsigned w=(unsigned)v->aux&15u;
        if((w!=1&&w!=2&&w!=4&&w!=8)||!air_lc_store(f,v,w)||
           !air_lc_addr(f,v->a,&a)||air_df_arg(f,d,a.pos)!=arg)return 0;
        /* Both modular distances must clear the opposite byte range. */
        if(a.off-key.off>=8 && key.off-a.off>=w)continue;
        if(a.off!=key.off||w!=8||f->v[v->b].type!=ld->type)return 0;
        plan->site[i]=2;plan->writes++;
      }else if(dominated&&air_lc_load(v)&&v->type==ld->type&&v->aux==ld->aux&&
               air_lc_addr(f,v->a,&a)&&a.off==key.off&&air_df_arg(f,d,a.pos)==arg){
        plan->site[i]=1;plan->reads++;
        if(d->loops&air_cfg_bit(k))in_loop=1;
      }
    }
  }
  /* Keep the live-home cost bounded. A single syntactic reuse can
   * crowd out a field consumed by both the loop and the exit. */
  return in_loop&&plan->reads>=2;
}

static inline int air_df_find(const AirFunction *f,const AirDominatedFacts *d,
                              AirLoopCache *plan,unsigned *tries){
  if(!d->loops||f->nv>AIR_LC_VALUES)return 0;
  for(unsigned k=0;k<f->nb;k++)if(d->dom[k]&&!(d->loops&air_cfg_bit(k))){
    for(unsigned i=f->block[k].start;i<f->block[k].end;i++){
      if(!air_lc_load(&f->v[i])||f->v[i].aux!=8)continue;
      if(!*tries)return 0;
      --*tries;
      if(air_df_field(f,d,k,i,plan))return 1;
    }
  }
  return 0;
}

/* A comparison can read either the newly cached word or its original
 * load, immediately saved by the materializer. Require the exact value
 * still in that home at the branch. */
static inline unsigned air_df_home(const AirFunction *f,const AirBlock *b,
                                   unsigned i,unsigned first){
  const AirValue *v=&f->v[i];
  if(v->op==AIR_ADD&&aa_numeric_imm(&f->v[v->b])&&!f->v[v->b].imm&&
     air_int_width(v->type)==64&&air_int_width(f->v[v->b].type)==64){
    i=v->a;
    v=&f->v[i];
  }
  if(v->op==AIR_LOAD&&i+1<b->end&&f->v[i+1].op==AIR_VSET&&f->v[i+1].a==i)
    v=&f->v[++i];
  else if(v->op!=AIR_VGET)return 0;
  if(v->imm<first||air_int_width(v->type)!=64||
     !air_edge_slot_unchanged(f,i+1,b->end,v->imm))return 0;
  return (unsigned)v->imm+1;
}

typedef struct {unsigned lhs,rhs; AirEdgeTest test;} AirDfPair;

static inline int air_df_pair(const AirFunction *f,unsigned k,unsigned first,AirDfPair *p){
  const AirBlock *b=&f->block[k];
  if(b->exit!=AIR_JNZ||b->target==k+1)return 0;
  unsigned inv,id=air_df_unwrap(f,b->result,&inv);
  const AirValue *v=&f->v[id];
  if(v->op!=AIR_ICMP||air_int_width(v->type)!=64)return 0;
  p->lhs=air_df_home(f,b,v->a,first);
  p->rhs=air_df_home(f,b,v->b,first);
  p->test=(AirEdgeTest){id,(unsigned)air_local_cc_mask(v->aux)^(inv?7u:0u),
                        air_local_cc_family(v->aux),0};
  return p->lhs&&p->rhs&&p->lhs!=p->rhs;
}

/* Thread one explicit edge through a pure repeated comparison. A loop
 * latch may see different values, so never change the shared test itself.
 * Rebuild predecessors after each shortcut. No implicit fallthrough edit. */
static inline int air_df_thread(AirFunction *f,unsigned first){
  AirCfg cfg;
  uint64_t pred[AIR_CFG_MAX_BLOCKS];
  if(!air_cfg_analyze_predecessors(f,&cfg,pred))return 0;
  for(uint64_t s=cfg.reachable;s;){
    /* Try downstream exits before opening a second path into a body. */
    unsigned k=63u-(unsigned)__builtin_clzll(s);
    s&=~air_cfg_bit(k);
    AirBlock *b=&f->block[k];
    if(b->exit!=AIR_JMP&&(b->exit!=AIR_JNZ||b->target==k+1))continue;
    unsigned t=b->target;
    AirDfPair query;
    for(unsigned hops=0;hops<4;hops++){
      const AirBlock *q=&f->block[t];
      unsigned i=q->start;
      while(i<q->end&&air_edge_pure(f->v[i].op)&&!air_is_float_type(f->v[i].type))i++;
      if(i!=q->end)break;
      if(q->exit==AIR_NEXT){t++;continue;}
      if(q->exit==AIR_JMP){t=q->target;continue;}
      if(!air_df_pair(f,t,first,&query))break;
      unsigned from=k,to=b->target;
      for(unsigned depth=0;depth<4;depth++){
        const AirBlock *a=&f->block[from];
        AirCfgEdgeFact edge;
        AirDfPair fact;
        if(!air_cfg_query_edge(f,&cfg,from,to,&edge))break;
        if(air_df_pair(f,from,first,&fact)&&fact.lhs==query.lhs&&fact.rhs==query.rhs){
          if(edge.kind==AIR_CFG_EDGE_NOT_TAKEN)fact.test.mask^=7;
          unsigned outcomes=air_edge_outcomes(&fact.test,&query.test);
          unsigned hits=outcomes&query.test.mask;
          if(hits&&hits!=outcomes)break;
          unsigned dest=hits?q->target:t+1;
          if(!dest||dest==k||dest==b->target||(b->exit==AIR_JNZ&&dest==k+1))break;
          b->target=dest;
          return 1;
        }
        if(!from||!pred[from]||(pred[from]&(pred[from]-1))||
           !air_edge_slot_unchanged(f,a->start,a->end,query.lhs-1)||
           !air_edge_slot_unchanged(f,a->start,a->end,query.rhs-1))break;
        to=from;from=(unsigned)__builtin_ctzll(pred[from]);
      }
      break;
    }
  }
  return 0;
}

/* Only on a private trial. Removing edges preserves the original dominance
 * proofs until the final threading step, which takes fresh CFG snapshots.
 * Recompute value indices after each successful home insertion. */
static inline int air_df_apply(AirFunction *f,const AirDominatedFacts *d,
                               unsigned *fields,unsigned *reads,unsigned *threads){
  for(uint64_t s=d->fold;s;){
    unsigned k=air_cfg_take(&s);
    AirBlock *b=&f->block[k];
    b->exit=(d->taken&air_cfg_bit(k))?AIR_JMP:AIR_NEXT;
    if(b->exit==AIR_NEXT)b->target=0;
    b->result=0;
  }
  unsigned tries=AIR_DF_TRIES;
  *fields=*reads=0;
  AirLoopCache plan;
  while(*fields<AIR_DF_FIELDS&&air_df_find(f,d,&plan,&tries)){
    if(!air_loop_cache_apply(f,&plan))return 0;
    ++*fields;*reads+=plan.reads;
  }
  *threads=0;
  if(*fields>=2)while(*threads<4&&air_df_thread(f,f->nvars-*fields))++*threads;
  AirCfg cfg;
  return (d->fold||*fields)&&air_valid(f)&&(!*threads||air_cfg_analyze(f,&cfg));
}
