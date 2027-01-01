/* Included by block_cross_ssa.h after the renamer. No separate IR: typed
 * SSA IDs stay in place, the original scheduled values are restored after
 * a native trial, and ordinary pruning handles all observable effects. */
#pragma once
static inline unsigned air_cross_fp_root_mode(AirCross *x,unsigned id,int compress) {
  while (id && x->value[id].root!=id) {
    unsigned next=x->value[id].root;
    if (!next) return 0;
    if(compress)x->value[id].root=x->value[next].root;
    id=next;
  }
  return id;
}
static inline unsigned air_cross_fp_root(AirCross *x,unsigned id) {
  return air_cross_fp_root_mode(x,id,1);
}
static inline int air_cross_fp_candidate(AirCross *x,unsigned id) {
  const AirCrossValue *d=x->value+id;
  if (d->root!=id || !x->graph.reachable[d->block] || d->bytes || (d->type!=AIR_I64&&d->type!=AIR_U64))return 0;
  if (d->phi) return x->phi[d->phi].slot!=AIR_FLOW_NONE && x->phi[d->phi].count<=8;
  return id<=x->f->nv && air_cross_binary(x->f->v+id-1);
}
static unsigned air_cross_fp_replacement_mode(AirCross *x,unsigned id,int compress) {
  if (!air_cross_fp_candidate(x,id))return 0;
  const AirCrossValue *d=x->value+id;
  unsigned a=0,b=0,result=0;
  if (d->phi) {
    const AirCrossPhi *p=x->phi+d->phi;
    for(unsigned j=0;j<p->count;j++) {
      const AirCrossInput *in=x->input+p->first+j;
      if(in->lhs)return 0;
      unsigned v=air_cross_fp_root_mode(x,in->value,compress);
      if(v==id)continue;
      if(!v||(result&&result!=v))return 0;
      result=v;
    }
  } else {
    const AirValue *v=x->f->v+id-1;
    a=air_cross_fp_root_mode(x,v->a+1,compress);b=air_cross_fp_root_mode(x,v->b+1,compress);
    if(!a||!b||x->value[a].type!=d->type||x->value[b].type!=d->type)return 0;
    /* Full-width integer operations only. No shifts, flags, FP identities,
     * overflow-result pseudo-ops, or symbolic immediates. */
    int ca=air_cross_literal(x,a),cb=air_cross_literal(x,b);
    uint64_t ia=ca?x->f->v[a-1].imm:0, ib=cb?x->f->v[b-1].imm:0;
    switch(v->op) {
    case AIR_ADD:case AIR_OR:case AIR_XOR:
      if(ca&&!ia)result=b;
      else if(cb&&!ib)result=a;
      else if(v->op==AIR_OR&&a==b)result=a;
      else if(v->op==AIR_OR&&ca&&ia==UINT64_MAX)result=a;
      else if(v->op==AIR_OR&&cb&&ib==UINT64_MAX)result=b;
      break;
    case AIR_SUB: if(cb&&!ib)result=a;break;
    case AIR_MUL:
      if(ca&&ia==1)result=b;
      else if(cb&&ib==1)result=a;
      else if(ca&&!ia)result=a;
      else if(cb&&!ib)result=b;
      break;
    case AIR_AND:
      if(a==b)result=a;
      else if(ca&&ia==UINT64_MAX)result=b;
      else if(cb&&ib==UINT64_MAX)result=a;
      else if(ca&&!ia)result=a;
      else if(cb&&!ib)result=b;
      break;
    default:break;
    }
  }
  if(!result||result==id)return 0;
  const AirCrossValue *r=x->value+result;
  if(r->type!=d->type||r->bytes)return 0;
  /* Retain strict dominance for phi replacement; unlike ordinary trivial
   * collapse, never replace a loop entry by a future definition. A local
   * instruction may alias an entry phi or an earlier same-block value. */
  if(r->block==d->block)
    return !d->phi&&(r->phi||result<id)?result:0;
  return air_flow_dominates(&x->graph,r->block,d->block)?result:0;
}
static inline unsigned air_cross_fp_replacement(AirCross *x,unsigned id) {
  return air_cross_fp_replacement_mode(x,id,1);
}
/* A value rewrite either aliases a dominating definition or proves a new
 * literal for the same stable SSA ID. Both use the same dirty-user protocol.
 * Start with the shared exact 64-bit, nontrapping integer evaluator; no
 * symbolic addresses, overflow pseudos, FP or out-of-range shifts. */
static inline int air_cross_fp_word(AirType t) { return t==AIR_I64||t==AIR_U64; }
static inline int air_cross_fp_phi_candidate(AirCross *x,unsigned id) {
  const AirCrossValue *d=x->value+id;
  return id>x->f->nv&&d->root==id&&d->phi&&!d->bytes&&
    x->graph.reachable[d->block]&&(air_cross_fp_word(d->type)||d->type==AIR_BOOL)&&
    x->phi[d->phi].slot!=AIR_FLOW_NONE&&x->phi[d->phi].count<=8;
}
static inline int air_cross_fp_more_candidate(AirCross *x,unsigned id) {
  const AirCrossValue *d=x->value+id;
  if(id>x->f->nv||d->root!=id||d->phi||d->bytes||!x->graph.reachable[d->block])return 0;
  const AirValue *v=x->f->v+id-1;
  if(v->symbol_kind)return 0;
  switch(v->op){
  case AIR_ICMP:return d->type==AIR_BOOL&&(unsigned)v->aux<=AIR_CC_UGE;
  case AIR_ZERO:return d->type==AIR_BOOL&&!v->aux;
  case AIR_NEG:case AIR_BNOT:case AIR_SHL:case AIR_SHR:case AIR_SAR:
    return air_cross_fp_word(d->type)&&!v->aux;
  case AIR_SEXT:case AIR_ZEXT:return air_cross_fp_word(d->type)&&(v->aux==1||v->aux==2||v->aux==4);
  case AIR_AND:case AIR_OR:case AIR_XOR:return d->type==AIR_BOOL&&!v->aux;
  case AIR_SELECT:return (air_cross_fp_word(d->type)||d->type==AIR_BOOL)&&!v->aux;
  default:return 0;
  }
}
static inline int air_cross_fp_candidate_mode(AirCross *x,unsigned id,int constants) {
  return air_cross_fp_candidate(x,id)||(constants&&(air_cross_fp_more_candidate(x,id)||air_cross_fp_phi_candidate(x,id)));
}
static inline uint8_t *air_cross_fp_phi_known(AirCross *x) {
  return (uint8_t *)(x->fp_phi_bits+x->fp_phi_n);
}
static inline int air_cross_fp_word_literal(AirCross *x,unsigned id,uint64_t *bits) {
  if(!id)return 0;
  AirType type=x->value[id].type;
  if(!air_cross_fp_word(type)&&type!=AIR_BOOL)return 0;
  if(air_cross_literal(x,id))*bits=x->f->v[id-1].imm;
  else if(id>x->f->nv&&x->fp_phi_bits&&id-x->f->nv<x->fp_phi_n&&
          air_cross_fp_phi_known(x)[id-x->f->nv])*bits=x->fp_phi_bits[id-x->f->nv];
  else return 0;
  return type!=AIR_BOOL||*bits<=1;
}
/* A known phi fact does not claim that one sibling definition dominates
 * the join. Keep any still-live phi and transport unchanged; consumers
 * alone may fold. Self inputs are harmless only with a real literal seed. */
static int air_cross_fp_phi_constant(AirCross *x,unsigned id,int compress,uint64_t *bits) {
  if(!air_cross_fp_phi_candidate(x,id))return 0;
  uint64_t old;if(air_cross_fp_word_literal(x,id,&old))return 0;
  const AirCrossValue *d=x->value+id;const AirCrossPhi *p=x->phi+d->phi;
  int seen=0;
  for(unsigned j=0;j<p->count;j++){
    const AirCrossInput *in=x->input+p->first+j;if(in->lhs)return 0;
    unsigned v=air_cross_fp_root_mode(x,in->value,compress);if(v==id)continue;
    uint64_t value;if(!v||x->value[v].type!=d->type||!air_cross_fp_word_literal(x,v,&value))return 0;
    if(seen&&value!=*bits)return 0;
    *bits=value;seen=1;
  }
  return seen;
}
static int air_cross_fp_publish_phi(AirCross *x,unsigned id,uint64_t bits) {
  if(!x->fp_phi_bits){
    unsigned n=x->np+1;
    x->fp_phi_bits=calloc(n,sizeof(uint64_t)+sizeof(uint8_t));
    if(!x->fp_phi_bits)return 0;
    x->fp_phi_n=n;
  }
  unsigned i=id-x->f->nv;if(!i||i>=x->fp_phi_n||air_cross_fp_phi_known(x)[i])return 0;
  x->fp_phi_bits[i]=bits;air_cross_fp_phi_known(x)[i]=1;return 1;
}
static unsigned air_cross_fp_select_mode(AirCross *x,unsigned id,int compress) {
  if(!air_cross_fp_more_candidate(x,id))return 0;
  const AirValue *v=x->f->v+id-1;
  if(v->op!=AIR_SELECT)return 0;
  const AirCrossValue *d=x->value+id;
  unsigned a=air_cross_fp_root_mode(x,v->a+1,compress);
  unsigned b=air_cross_fp_root_mode(x,v->b+1,compress);
  unsigned c=air_cross_fp_root_mode(x,v->c+1,compress);
  if(!a||!b||!c||x->value[b].type!=d->type||x->value[c].type!=d->type)return 0;
  uint64_t bits=0,other=0;unsigned result=b==c?b:air_cross_fp_word_literal(x,a,&bits)?(bits?b:c):0;
  if(!result&&air_cross_fp_word_literal(x,b,&bits)&&air_cross_fp_word_literal(x,c,&other)&&bits==other)result=b;
  if(!result||result==id)return 0;
  const AirCrossValue *r=x->value+result;
  if(r->bytes)return 0;
  if(r->block==d->block)return (r->phi||result<id)?result:0;
  return air_flow_dominates(&x->graph,r->block,d->block)?result:0;
}
static int air_cross_fp_constant_mode(AirCross *x,unsigned id,int compress,uint64_t *bits) {
  if(!air_cross_fp_candidate_mode(x,id,1))return 0;
  if(x->value[id].phi)return air_cross_fp_phi_constant(x,id,compress,bits);
  const AirCrossValue *d=x->value+id;
  const AirValue *v=x->f->v+id-1;
  unsigned a=air_cross_fp_root_mode(x,v->a+1,compress);
  if(!a)return 0;
  uint64_t av,bv;
  if(v->op==AIR_ZERO||v->op==AIR_NEG||v->op==AIR_BNOT||v->op==AIR_SEXT||v->op==AIR_ZEXT){
    if((v->op==AIR_NEG||v->op==AIR_BNOT)&&x->value[a].type!=d->type)return 0;
    return air_cross_fp_word_literal(x,a,&av)&&air_eval_un(v->op,v->aux,av,bits);
  }
  if(v->op==AIR_SELECT)return 0; /* handled as an alias, not a new value */
  unsigned b=air_cross_fp_root_mode(x,v->b+1,compress);
  if(!b)return 0;
  if(v->op==AIR_ICMP){
    AirType t=x->value[a].type;
    if(t!=x->value[b].type||(!air_cross_fp_word(t)&&
       (t!=AIR_BOOL||(v->aux!=AIR_CC_EQ&&v->aux!=AIR_CC_NE))))return 0;
    if(a==b)av=bv=0;
    else if(!air_cross_fp_word_literal(x,a,&av)||!air_cross_fp_word_literal(x,b,&bv))return 0;
    *bits=air_eval_icmp_width((AirCc)v->aux,64,av,bv);return 1;
  }
  if(v->op==AIR_SHL||v->op==AIR_SHR||v->op==AIR_SAR){
    if(x->value[a].type!=d->type||!air_cross_fp_word(x->value[b].type))return 0;
  }else if(x->value[a].type!=d->type||x->value[b].type!=d->type)return 0;
  if(a==b&&(v->op==AIR_SUB||v->op==AIR_XOR)){*bits=0;return 1;}
  if(!air_cross_fp_word_literal(x,a,&av)||!air_cross_fp_word_literal(x,b,&bv))return 0;
  return air_eval_bin_width(v->op,64,av,bv,1,bits);
}
typedef struct { unsigned alias; uint64_t bits; int literal; } AirCrossFpRewrite;
static inline AirCrossFpRewrite air_cross_fp_match(AirCross *x,unsigned id,int compress,int constants) {
  AirCrossFpRewrite r={.alias=air_cross_fp_replacement_mode(x,id,compress)};
  if(!r.alias&&constants){
    r.alias=air_cross_fp_select_mode(x,id,compress);
    if(!r.alias)r.literal=air_cross_fp_constant_mode(x,id,compress,&r.bits);
  }
  return r;
}
static inline int air_cross_fp_actionable(AirCrossFpRewrite r) { return r.alias||r.literal; }
/* The native trial owns a writable scheduled array. Journal exactly the
 * changed instructions; all lowering and allocator consumers see the same
 * SSA ID and literal witness. On OOM leave this value untouched, and on
 * success or decline restore every original instruction at disposal. */
static int air_cross_fp_materialize(AirCross *x,unsigned id,uint64_t bits) {
  if(!x->fp_mutable||x->fp_mutable!=x->f->v)return 0;
  if(x->fp_nundo==x->fp_capundo){
    unsigned cap=x->fp_capundo?2*x->fp_capundo:16;
    if(cap>x->f->nv)cap=x->f->nv;
    if(cap<=x->fp_nundo)return 0;
    AirCrossFpUndo *p=realloc(x->fp_undo,(size_t)cap*sizeof *p);
    if(!p)return 0;
    x->fp_undo=p;x->fp_capundo=cap;
  }
  AirValue *v=x->fp_mutable+id-1;
  AirCrossFpUndo *u=x->fp_undo+x->fp_nundo++;
  u->id=id;memcpy(&u->old,v,sizeof *v);
  *v=(AirValue){.op=AIR_IMM,.type=v->type,.imm=bits,.line=v->line,.debug_location=v->debug_location};
  return 1;
}
/* Edge indices are bounded far below the high bit (native functions
 * <=65536 original values, phi fan-in <=8). The head's high bit tracks
 * whether the original candidate ID is queued; next links are pure IDs. */
#define AIR_CROSS_FP_QUEUED UINT32_C(0x80000000)
#define AIR_CROSS_FP_INDEX UINT32_C(0x7fffffff)
static void air_cross_fp_link(AirCross *x,uint32_t *head,AirCrossLink *links,
                              unsigned *used,unsigned src,unsigned dst) {
  src=air_cross_fp_root(x,src);
  if(!src)return;
  links[++*used]=(AirCrossLink){dst,head[src]&AIR_CROSS_FP_INDEX};
  head[src]=(head[src]&AIR_CROSS_FP_QUEUED)|*used;
}
static void air_cross_fp_enqueue(uint32_t *queue,uint32_t *head,unsigned *tail,
                                 unsigned count,unsigned id) {
  if(head[id]&AIR_CROSS_FP_QUEUED)return;
  head[id]|=AIR_CROSS_FP_QUEUED;queue[*tail]=id;
  if(++*tail==count)*tail=0;
}
/* Return the old list tail so alias rewrites can splice it, while a
 * literal mutation retains the list and notifies the same consumers. */
static unsigned air_cross_fp_dirty_users(uint32_t *head,AirCrossLink *links,
                                          uint32_t *queue,unsigned *tail,unsigned qcap,
                                          unsigned id,unsigned *fuel) {
  unsigned link=head[id]&AIR_CROSS_FP_INDEX;
  if(link)for(;;){
    air_cross_fp_enqueue(queue,head,tail,qcap,links[link].to);
    if(*fuel)--*fuel;
    if(!links[link].next)break;
    link=links[link].next;
  }
  return link;
}
/* Read-only exit census before attempting CFG repair. These are exact
 * integer/boolean roots; indirect exits and symbolic literal addresses
 * are never topology candidates. Trace only, not a CFG rewrite. */
static void air_cross_fp_const_exits(AirCross *x,unsigned *jnz,unsigned *sw) {
  *jnz=*sw=0;
  for(unsigned b=0;b<x->f->nb;b++){
    const AirBlock *bb=x->f->block+b;
    if(!x->graph.reachable[b]||(bb->exit!=AIR_JNZ&&bb->exit!=AIR_SWITCH))continue;
    unsigned id=air_cross_fp_root_mode(x,bb->result+1,0);uint64_t bits;
    if(air_cross_fp_word_literal(x,id,&bits)){
      *jnz+=bb->exit==AIR_JNZ;*sw+=bb->exit==AIR_SWITCH;
    }
  }
}
static __attribute__((noinline)) void air_cross_fixedpoint(AirCross *x) {
  const AirFunction *f=x->f;
  if(!x->request->native_scalar_residency||x->request->gvn||x->request->pre||
     x->indirect_entry||f->nv>65536||
     getenv("AIR_NO_SSA_FIXEDPOINT"))return;
  /* Producer policy is typed; writable authority is still independently
   * checked. The base worklist policy remains unchanged. */
  int constants=x->fp_mutable&&x->fp_mutable==f->v&&
    air_function_feature_enabled(f,AIR_OPT_FEATURE_CROSS_FIXEDPOINT_LITERALS);
  unsigned n=f->nv+x->np,first=0,candidates=0,capacity=0,seeds=0;
#if defined(AIR_EXPERIMENT_SSA_FP_MIN_SEEDS)
  enum { min_seeds=AIR_EXPERIMENT_SSA_FP_MIN_SEEDS };
  _Static_assert(min_seeds>=1&&min_seeds<=64,"bounded SSA seed gate");
#else
  const unsigned min_seeds=air_function_feature_enabled(f,AIR_OPT_FEATURE_CROSS_FIXEDPOINT_DENSE)?8u:1u;
#endif
  /* The same linear admission scan also counts precisely the two-input
   * candidates and bounded phi fan-ins. Saturate the seed count at the
   * requested minimum, avoiding more root queries on high-yield functions.
   * For a raised threshold, the query is read-only: renaming has already
   * produced direct roots (GVN/PRE vetoed), and a rejected function must
   * retain its exact original SSA graph. No speculative alias mutations. */
  for(unsigned i=1;i<=n;i++) {
    if(!air_cross_fp_candidate_mode(x,i,constants))continue;
    ++candidates;
    const AirCrossValue *d=x->value+i;
    capacity+=d->phi?x->phi[d->phi].count:(unsigned)air_mode_arity(f->v[i-1].op, f->v[i-1].aux);
    if(seeds<min_seeds&&air_cross_fp_actionable(air_cross_fp_match(x,i,min_seeds==1,constants))) {
      if(!seeds)first=i;
      ++seeds;
    }
  }
  if(min_seeds>1&&seeds&&getenv("AIR_TRACE_SSA_FIXEDPOINT"))
    fprintf(stderr,"ssa_fixedpoint_admission seeds=%u need=%u roots=%u candidates=%u function=%s\n",
            seeds,min_seeds,n,candidates,
            x->request->trace_name?x->request->trace_name:"(anon)");
  if(seeds<min_seeds||capacity>=AIR_CROSS_FP_QUEUED)return;
  int trace_exits=getenv("AIR_TRACE_SSA_FIXEDPOINT")!=NULL;
  unsigned jnz_before=0,sw_before=0;
  if(trace_exits)air_cross_fp_const_exits(x,&jnz_before,&sw_before);
  unsigned qcap=candidates+1;
  size_t bytes=((size_t)n+1+qcap)*sizeof(uint32_t)+((size_t)capacity+1)*sizeof(AirCrossLink);
  uint32_t *head=malloc(bytes);
  if(!head)return;
  uint32_t *queue=head+n+1;
  AirCrossLink *links=(AirCrossLink *)(queue+qcap);
  /* Queue entries and edges are initialized only when appended. */
  memset(head,0,((size_t)n+1)*sizeof *head);
  unsigned used=0,tail=0,front=0,rewrites=0,phis=0,visits=0,folds=0,facts=0;
  for(unsigned i=1;i<=n;i++){
    if(!air_cross_fp_candidate_mode(x,i,constants))continue;
    const AirCrossValue *d=x->value+i;
    if(d->phi){
      const AirCrossPhi *p=x->phi+d->phi;
      for(unsigned j=0;j<p->count;j++)air_cross_fp_link(x,head,links,&used,x->input[p->first+j].value,i);
    }else{
      const AirValue *v=f->v+i-1;
      int ar=air_mode_arity(v->op, v->aux);
      air_cross_fp_link(x,head,links,&used,v->a+1,i);
      if(ar>=2)air_cross_fp_link(x,head,links,&used,v->b+1,i);
      if(ar>=3)air_cross_fp_link(x,head,links,&used,v->c+1,i);
    }
    if(i>=first&&air_cross_fp_actionable(air_cross_fp_match(x,i,1,constants)))air_cross_fp_enqueue(queue,head,&tail,qcap,i);
  }
  /* Each successful replacement erases one root permanently. Follow only
   * affected users; splice the old reverse-use list onto the surviving
   * root. Stop on bounded fuel, retaining the already valid aliases. */
  unsigned fuel=4*(n+used+1);
  while(front!=tail&&fuel) {
    unsigned id=queue[front];
    if(++front==qcap)front=0;
    head[id]&=AIR_CROSS_FP_INDEX;--fuel;++visits;
    AirCrossFpRewrite change=air_cross_fp_match(x,id,1,constants);
    if(change.alias) {
      unsigned r=change.alias;
      x->value[id].root=r;++rewrites;phis+=!!x->value[id].phi;
      unsigned start=head[id]&AIR_CROSS_FP_INDEX;
      unsigned last=air_cross_fp_dirty_users(head,links,queue,&tail,qcap,id,&fuel);
      head[id]&=AIR_CROSS_FP_QUEUED;
      if(last) {
        links[last].next=head[r]&AIR_CROSS_FP_INDEX;
        head[r]=(head[r]&AIR_CROSS_FP_QUEUED)|start;
      }
    } else if(change.literal) {
      int phi=x->value[id].phi!=0;
      if(phi?air_cross_fp_publish_phi(x,id,change.bits):air_cross_fp_materialize(x,id,change.bits)){
        folds+=!phi;facts+=phi;
        (void)air_cross_fp_dirty_users(head,links,queue,&tail,qcap,id,&fuel);
      }
    }
  }
  /* All root consumers (including calls, exits, and phi edges) see the
   * canonical value. Congruence consumers are disabled on this path. */
  for(unsigned i=1;i<=n;i++)if(x->value[i].root) {
    unsigned root=air_cross_fp_root(x,i);
    x->value[i].name=x->value[root].name;
  }
  for(unsigned j=0;j<x->ni;j++)x->input[j].value=air_cross_fp_root(x,x->input[j].value);
  if((rewrites||folds||facts)&&trace_exits) {
    if(facts)fprintf(stderr,"ssa_fixedpoint_phi_facts facts=%u fact_bytes=%zu function=%s\n",facts,(size_t)x->fp_phi_n*(sizeof(uint64_t)+1),x->request->trace_name?x->request->trace_name:"(anon)");
    unsigned jnz_after,sw_after;
    air_cross_fp_const_exits(x,&jnz_after,&sw_after);
    if(jnz_after!=jnz_before||sw_after!=sw_before)
      fprintf(stderr,"ssa_fixedpoint_exits jnz_before=%u jnz_after=%u switch_before=%u switch_after=%u function=%s\n",jnz_before,jnz_after,sw_before,sw_after,x->request->trace_name?x->request->trace_name:"(anon)");
    if(folds)fprintf(stderr,"ssa_fixedpoint_literals folds=%u journal_bytes=%zu function=%s\n",folds,(size_t)x->fp_capundo*sizeof(AirCrossFpUndo),x->request->trace_name?x->request->trace_name:"(anon)");
    fprintf(stderr,"ssa_fixedpoint merges=%u phis=%u visits=%u function=%s\n",rewrites,phis,visits,
            x->request->trace_name?x->request->trace_name:"(anon)");
    fprintf(stderr,"ssa_fixedpoint_scratch bytes=%zu roots=%u candidates=%u used=%u capacity=%u fuel=%u\n",
            bytes,n,candidates,used,capacity,fuel);
  }
  free(head);
}
#undef AIR_CROSS_FP_QUEUED
#undef AIR_CROSS_FP_INDEX
