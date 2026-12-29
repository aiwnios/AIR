/* Included by block_cross_ssa.h after the renamer. No separate IR: immutable
 * scheduled instructions and typed SSA IDs stay in place. The existing
 * root field is a monotone union; ordinary pruning handles effect roots. */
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
static __attribute__((noinline)) void air_cross_fixedpoint(AirCross *x) {
  const AirFunction *f=x->f;
  if(!x->request->native_scalar_residency||x->request->gvn||x->request->pre||
     x->indirect_entry||f->x64_debug||f->x64_cfi||f->nv>65536||
     getenv("AIR_NO_SSA_FIXEDPOINT"))return;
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
    if(!air_cross_fp_candidate(x,i))continue;
    ++candidates;
    const AirCrossValue *d=x->value+i;
    capacity+=d->phi?x->phi[d->phi].count:2;
    if(seeds<min_seeds&&air_cross_fp_replacement_mode(x,i,min_seeds==1)) {
      if(!seeds)first=i;
      ++seeds;
    }
  }
  if(min_seeds>1&&seeds&&getenv("AIR_TRACE_SSA_FIXEDPOINT"))
    fprintf(stderr,"ssa_fixedpoint_admission seeds=%u need=%u roots=%u candidates=%u function=%s\n",
            seeds,min_seeds,n,candidates,
            x->request->trace_name?x->request->trace_name:"(anon)");
  if(seeds<min_seeds||capacity>=AIR_CROSS_FP_QUEUED)return;
  unsigned qcap=candidates+1;
  size_t bytes=((size_t)n+1+qcap)*sizeof(uint32_t)+((size_t)capacity+1)*sizeof(AirCrossLink);
  uint32_t *head=malloc(bytes);
  if(!head)return;
  uint32_t *queue=head+n+1;
  AirCrossLink *links=(AirCrossLink *)(queue+qcap);
  /* Queue entries and edges are initialized only when appended. */
  memset(head,0,((size_t)n+1)*sizeof *head);
  unsigned used=0,tail=0,front=0,rewrites=0,phis=0,visits=0;
  for(unsigned i=1;i<=n;i++){
    if(!air_cross_fp_candidate(x,i))continue;
    const AirCrossValue *d=x->value+i;
    if(d->phi){
      const AirCrossPhi *p=x->phi+d->phi;
      for(unsigned j=0;j<p->count;j++)air_cross_fp_link(x,head,links,&used,x->input[p->first+j].value,i);
    }else{
      const AirValue *v=f->v+i-1;
      air_cross_fp_link(x,head,links,&used,v->a+1,i);
      air_cross_fp_link(x,head,links,&used,v->b+1,i);
    }
    if(i>=first&&air_cross_fp_replacement(x,i))air_cross_fp_enqueue(queue,head,&tail,qcap,i);
  }
  /* Each successful replacement erases one root permanently. Follow only
   * affected users; splice the old reverse-use list onto the surviving
   * root. Stop on bounded fuel, retaining the already valid aliases. */
  unsigned fuel=4*(n+used+1);
  while(front!=tail&&fuel) {
    unsigned id=queue[front];
    if(++front==qcap)front=0;
    head[id]&=AIR_CROSS_FP_INDEX;--fuel;++visits;
    unsigned r=air_cross_fp_replacement(x,id);
    if(!r)continue;
    x->value[id].root=r;++rewrites;phis+=!!x->value[id].phi;
    unsigned link=head[id]&AIR_CROSS_FP_INDEX, start=link;
    head[id]=0;
    if(link) {
      for(;;){
        air_cross_fp_enqueue(queue,head,&tail,qcap,links[link].to);
        if(fuel)--fuel;
        if(!links[link].next)break;
        link=links[link].next;
      }
      links[link].next=head[r]&AIR_CROSS_FP_INDEX;
      head[r]=(head[r]&AIR_CROSS_FP_QUEUED)|start;
    }
  }
  /* All root consumers (including calls, exits, and phi edges) see the
   * canonical value. Congruence consumers are disabled on this path. */
  for(unsigned i=1;i<=n;i++)if(x->value[i].root) {
    unsigned root=air_cross_fp_root(x,i);
    x->value[i].name=x->value[root].name;
  }
  for(unsigned j=0;j<x->ni;j++)x->input[j].value=air_cross_fp_root(x,x->input[j].value);
  if(rewrites&&getenv("AIR_TRACE_SSA_FIXEDPOINT")) {
    fprintf(stderr,"ssa_fixedpoint merges=%u phis=%u visits=%u function=%s\n",rewrites,phis,visits,
            x->request->trace_name?x->request->trace_name:"(anon)");
    fprintf(stderr,"ssa_fixedpoint_scratch bytes=%zu roots=%u candidates=%u used=%u capacity=%u fuel=%u\n",
            bytes,n,candidates,used,capacity,fuel);
  }
  free(head);
}
#undef AIR_CROSS_FP_QUEUED
#undef AIR_CROSS_FP_INDEX
