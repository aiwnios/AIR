/* Small scalar leaves, before local optimization. AIR values are block-local.
 * Only a word argument and immutable entry copies of it share an identity. */
#pragma once
#include "block_scalar_access.h"

typedef struct {
  AirOp base;
  unsigned arg, pos;
  uint64_t off;
} AirDfAddr;

static inline int air_df_addr(const AirFunction *f,unsigned id,AirDfAddr *out) {
  uint64_t off=0;
  for(unsigned depth=0;depth<8;depth++){
    const AirValue *v=&f->v[id];
    if(air_int_width(v->type)!=64 || v->symbol_kind)return 0;
    switch(v->op){
    case AIR_FRAME_ADDR:case AIR_DATA_ADDR:
      *out=(AirDfAddr){v->op,v->op==AIR_DATA_ADDR?(unsigned)v->aux:0,id,off+v->imm};return 1;
    case AIR_VGET:
      if(v->imm>=f->nvars||v->type!=f->vars[v->imm].type||v->aux)return 0;
      /* fall through */
    case AIR_ARG:
      *out=(AirDfAddr){v->op,(unsigned)v->imm,id,off};return 1;
    case AIR_COPY:id=v->a;break;
    case AIR_ADD:case AIR_SUB:
      if(aa_numeric_imm(&f->v[v->b])&&air_int_width(f->v[v->b].type)==64){
        off+=v->op==AIR_ADD?f->v[v->b].imm:-f->v[v->b].imm;id=v->a;
      }else if(v->op==AIR_ADD&&aa_numeric_imm(&f->v[v->a])&&air_int_width(f->v[v->a].type)==64){
        off+=f->v[v->a].imm;id=v->b;
      }else return 0;
      break;
    default:return 0;
    }
  }
  return 0;
}

enum { AIR_DF_SLOTS=64, AIR_DF_VALUES=512, AIR_DF_FIELDS=2, AIR_DF_TRIES=16, AIR_DF_FIELD_VALUES=1024 };
typedef struct {
  uint64_t dom[AIR_CFG_MAX_BLOCKS], loops;
  unsigned arg[AIR_DF_SLOTS]; /* argument + 1, zero for an unknown slot */
  uint64_t fold, taken;
} AirDominatedFacts;

typedef struct {
  unsigned seed, reads, writes;
  uint8_t site[AIR_DF_FIELD_VALUES]; /* 1: replace read, 2: refresh after store */
} AirDfField;

static inline unsigned air_df_arg(const AirFunction *f,const AirDominatedFacts *d,
                                  unsigned id) {
  const AirValue *v=&f->v[id];
  if(v->aux||v->symbol_kind||air_int_width(v->type)<32)return 0;
  if(v->op==AIR_VGET && v->imm<AIR_DF_SLOTS && f->vars[v->imm].type==v->type)
    return d->arg[v->imm];
  if(v->op!=AIR_ARG || (f->param_f64&&f->param_f64[v->imm]) ||
     (f->param_stack&&f->param_stack[v->imm].size))return 0;
  return (unsigned)v->imm+1;
}

/* The C adapter wraps truth values in ZERO and comparisons with numeric
 * zero, including inverted branches for fallthrough. Peel via shared helper. */
static inline unsigned air_df_unwrap(const AirFunction *f,
                                   unsigned id,unsigned *inverted) {
  int inv=0;
  unsigned out=air_unwrap_bool_cond(f,id,0,f->nv,&inv);
  *inverted=(unsigned)inv;
  return out;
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
    if(v->debug_location||(!air_scalar_pure(v->op)&&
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
    if(b->exit==AIR_JNZ&&b->target!=air_jnz_false(b,k))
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
                               unsigned block,unsigned seed,AirDfField *plan){
  const AirValue *ld=&f->v[seed];
  AirDfAddr key;
  if(!air_df_addr(f,ld->a,&key))return 0;
  unsigned arg=air_df_arg(f,d,key.pos);
  if(!arg)return 0;
  *plan=(AirDfField){.seed=seed};
  int in_loop=0;
  for(unsigned k=0;k<f->nb;k++){
    int dominated=k!=block&&(d->dom[k]&air_cfg_bit(block));
    for(unsigned i=f->block[k].start;i<f->block[k].end;i++){
      const AirValue *v=&f->v[i];
      AirDfAddr a;
      if(v->op==AIR_STORE){
        unsigned w=(unsigned)v->aux&15u;
        if((w!=1&&w!=2&&w!=4&&w!=8)||!air_scalar_store(f,v,w)||
           !air_df_addr(f,v->a,&a)||air_df_arg(f,d,a.pos)!=arg)return 0;
        /* Both modular distances must clear the opposite byte range. */
        if(a.off-key.off>=8 && key.off-a.off>=w)continue;
        if(a.off!=key.off||w!=8||f->v[v->b].type!=ld->type)return 0;
        plan->site[i]=2;plan->writes++;
      }else if(dominated&&air_scalar_load(v)&&v->type==ld->type&&v->aux==ld->aux&&
               air_df_addr(f,v->a,&a)&&a.off==key.off&&air_df_arg(f,d,a.pos)==arg){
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
                              AirDfField *plan,unsigned *tries){
  if(!d->loops||f->nv>AIR_DF_FIELD_VALUES)return 0;
  for(unsigned k=0;k<f->nb;k++)if(d->dom[k]&&!(d->loops&air_cfg_bit(k))){
    for(unsigned i=f->block[k].start;i<f->block[k].end;i++){
      if(!air_scalar_load(&f->v[i])||f->v[i].aux!=8)continue;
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
     air_int_width(v->type)>=32&&air_int_width(f->v[v->b].type)==air_int_width(v->type)){
    i=v->a;
    v=&f->v[i];
  }
  if(v->op==AIR_LOAD&&i+1<b->end&&f->v[i+1].op==AIR_VSET&&f->v[i+1].a==i)
    v=&f->v[++i];
  else if(v->op!=AIR_VGET)return 0;
  if(v->imm<first||air_int_width(v->type)<32||
     !air_edge_slot_unchanged(f,i+1,b->end,v->imm))return 0;
  return (unsigned)v->imm+1;
}

typedef struct {unsigned lhs,rhs; AirEdgeTest test;} AirDfPair;

static inline int air_df_pair(const AirFunction *f,unsigned k,unsigned first,AirDfPair *p){
  const AirBlock *b=&f->block[k];
  if(b->exit!=AIR_JNZ||b->target==air_jnz_false(b,k))return 0;
  unsigned inv,id=air_df_unwrap(f,b->result,&inv);
  const AirValue *v=&f->v[id];
  if(v->op!=AIR_ICMP||air_int_width(v->type)<32)return 0;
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
    if(b->exit!=AIR_JMP&&(b->exit!=AIR_JNZ||b->target==air_jnz_false(b,k)))continue;
    unsigned nedges=(b->exit==AIR_JNZ)?2u:1u;
    for(unsigned ei=0;ei<nedges;ei++){
      unsigned orig_edge=ei?air_jnz_false(b,k):b->target;
      unsigned other_edge=ei?b->target:air_jnz_false(b,k);
      unsigned t=orig_edge;
      AirDfPair query;
      for(unsigned hops=0;hops<4;hops++){
        const AirBlock *q=&f->block[t];
        unsigned i=q->start;
        while(i<q->end&&air_edge_pure(f->v[i].op)&&!air_is_float_type(f->v[i].type))i++;
        if(i!=q->end)break;
        if(q->exit==AIR_NEXT){t++;continue;}
        if(q->exit==AIR_JMP){t=q->target;continue;}
        if(!air_df_pair(f,t,first,&query))break;
        unsigned from=k,to=orig_edge;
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
            unsigned dest=hits?q->target:air_jnz_false(q,t);
            if(!dest||dest==k||dest==orig_edge||(b->exit==AIR_JNZ&&dest==other_edge))break;
            if(ei){
              if(dest==k+1u)air_block_clear_jnz_false(b);
              else air_block_set_jnz_false(b,dest);
            }else{
              b->target=dest;
            }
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
  }
  return 0;
}

/* The dominated-field proof admits only call-free functions and exact
 * word stores. Keep every store and initialize from the original load. */
static inline int air_df_apply_field(AirFunction *f,const AirDfField *p){
  unsigned slot=f->nvars,cap=f->nv+p->writes+1;
  AirType type=f->v[p->seed].type;
  AirValue *nv=malloc(cap*sizeof *nv);
  if(!nv)return 0;
  AirVar *vars=realloc(f->vars,(slot+1)*sizeof *vars);
  if(!vars){free(nv);return 0;}
  f->vars=vars;f->varcap=f->nvars=slot+1;
  vars[slot]=(AirVar){.type=type,.uses=p->reads+p->writes+1};
  unsigned n=0,map[AIR_DF_FIELD_VALUES];
  for(unsigned k=0;k<f->nb;k++){
    AirBlock *b=&f->block[k];unsigned start=b->start,end=b->end;b->start=n;
    for(unsigned i=start;i<end;i++){
      AirValue v=f->v[i];map[i]=n;
      int ar=air_mode_arity(v.op, v.aux);
      if(ar>=1)v.a=map[v.a];
      if(ar>=2)v.b=map[v.b];
      if(ar==3)v.c=map[v.c];
      if(p->site[i]==1)
        v=(AirValue){.op=AIR_VGET,.type=type,.imm=slot,.line=v.line};
      nv[n++]=v;
      if(p->site[i]==2||i==p->seed){
        unsigned data=i==p->seed?map[i]:v.b;
        nv[n++]=(AirValue){.op=AIR_VSET,.type=type,.a=data,.imm=slot,.line=v.line};
      }
    }
    b->end=n;
    if(air_exit_has_value(b->exit))b->result=map[b->result];
  }
  free(f->v);f->v=nv;f->nv=n;f->vcap=cap;
  return f->skip_verify || air_valid(f);
}

/* Only on a private trial. Removing edges preserves the original dominance
 * proofs until the final threading step, which takes fresh CFG snapshots.
 * Recompute value indices after each successful home insertion. */
static inline int air_df_apply(AirFunction *f,const AirDominatedFacts *d,
                               unsigned *fields,unsigned *reads,unsigned *threads){
  for(uint64_t s=d->fold;s;){
    unsigned k=air_cfg_take(&s);
    AirBlock *b=&f->block[k];
    unsigned dst=(d->taken&air_cfg_bit(k))?b->target:air_jnz_false(b,k);
    b->exit=(dst==k+1)?AIR_NEXT:AIR_JMP;
    b->target=(b->exit==AIR_NEXT)?0:dst;
    b->result=0;
    air_block_clear_jnz_false(b);
  }
  unsigned tries=AIR_DF_TRIES;
  *fields=*reads=0;
  AirDfField plan;
  while(*fields<AIR_DF_FIELDS&&air_df_find(f,d,&plan,&tries)){
    if(!air_df_apply_field(f,&plan))return 0;
    ++*fields;*reads+=plan.reads;
  }
  *threads=0;
  if(*fields>=2)while(*threads<4&&air_df_thread(f,f->nvars-*fields))++*threads;
  AirCfg cfg;
  return (d->fold||*fields)&&(f->skip_verify||air_valid(f))&&(!*threads||air_cfg_analyze(f,&cfg));
}
