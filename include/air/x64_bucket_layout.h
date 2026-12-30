/* Included by x64_icache_layout.h after its shared CFG/size helpers.
 * Explicit experimental bucket/DSU placement. No new codegen retry or padding.
 * All scores are dimensionless model costs, not instruction-fetch measurements.
 * Unknown prologue length requires testing every 64B phase (not just the four
 * symbol phases). Circular difference arrays make that guard O(B+E+64). */
#pragma once
typedef struct {
  unsigned next,pred,root,rank,link;
  double weight,seed,prob;
  unsigned body,offset;
} AirX64BucketNode;
typedef struct { unsigned u,v,next; } AirX64BucketEdge;
typedef struct { double dif[65],taken; uint64_t bytes; } AirX64BucketCost;
enum { AIR_X64_BUCKET_N=64, AIR_X64_BUCKET_MAX_BLOCKS=1024 };
#define AIR_X64_BUCKET_NONE UINT32_MAX

static inline unsigned air_x64_bucket_id(double w,double scale) {
  if (!(w>0) || !(scale>0)) return 0;
  int exp=0;
  double r=w/scale;
  if(!(r>0))return 0;
  double m=frexp(r,&exp);
  int b=63+4*exp+(int)((m-.5)*8)-4;
  return b<0?0:b>63?63:(unsigned)b;
}
static inline unsigned air_x64_bucket_root(AirX64BucketNode *n,unsigned u) {
  while(n[u].root!=u) {
    n[u].root=n[n[u].root].root;u=n[u].root;
  }
  return u;
}
static inline void air_x64_bucket_union(AirX64BucketNode *n,unsigned u,unsigned v) {
  u=air_x64_bucket_root(n,u);v=air_x64_bucket_root(n,v);
  if(n[u].rank<n[v].rank){unsigned t=u;u=v;v=t;}
  n[v].root=u;
  if(n[u].rank==n[v].rank) n[u].rank++;
}
static inline void air_x64_bucket_append(unsigned *head,unsigned *tail,
    AirX64BucketEdge *e,unsigned b,unsigned id) {
  e[id].next=AIR_X64_BUCKET_NONE;
  if(head[b]==AIR_X64_BUCKET_NONE)head[b]=id;
  else e[tail[b]].next=id;
  tail[b]=id;
}
/* Add w to len consecutive residues beginning at start (mod 64). */
static inline void air_x64_bucket_range(double *d,unsigned start,unsigned len,double w) {
  if(!len)return;
  start &= 63;
  unsigned end=start+len;
  d[start]+=w;
  if(end<=64)d[end]-=w;
  else {d[64]-=w;d[0]+=w;d[end-64]-=w;}
}
static inline void air_x64_bucket_lines(AirX64BucketCost *c,unsigned start,
    unsigned size,double w) {
  if(!size||!w)return;
  unsigned last=size-1;
  c->dif[0]+=w*(1u+(last>>6));
  unsigned r=last&63;
  if(r)air_x64_bucket_range(c->dif,64-r-(start&63),r,w);
}
/* Discount a shared source terminal/destination header line; the destination
 * body will account for its own fetch. */
static inline void air_x64_bucket_share(AirX64BucketCost *c,unsigned a,unsigned b,double w) {
  unsigned lo=a<b?a:b,hi=a<b?b:a;
  unsigned gap=hi-lo;
  if(gap<64)air_x64_bucket_range(c->dif,0u-(lo&63),64-gap,-w);
}
static inline double air_x64_bucket_taken_weight(const AirFunction *f,
    const AirX64BucketNode *n,unsigned u) {
  return f->block[u].target==u+1?n[u].weight:n[u].weight*n[u].prob;
}
/* Real emitter has near Jcc (6 bytes) and JMP (5). AIR's model body is
 * separated from those terminators. Conditional inversion follows the same
 * successor weight rule. A separate cold out-of-line branch gets its own
 * executed JMP only on the not-taken path. */
static inline unsigned air_x64_bucket_term(const AirFunction *f,
    const AirX64BucketNode *n,unsigned u,unsigned next,unsigned *fall,unsigned *taken) {
  const AirBlock *b=&f->block[u];
  *fall=*taken=AIR_X64_BUCKET_NONE;
  if(b->exit==AIR_NEXT||b->exit==AIR_JMP) {
    *fall=b->exit==AIR_NEXT?u+1:b->target;
    return *fall==next?0:5;
  }
  if(b->exit==AIR_JNZ) {
    *fall=air_jnz_false(b,u);*taken=b->target;
    if(*taken!=*fall&&next==*taken&&n[*taken].weight>n[*fall].weight) {
      unsigned t=*fall;*fall=*taken;*taken=t;
    }
    return 6+5*(*fall!=next);
  }
  return 0;
}
static inline void air_x64_bucket_path(AirX64BucketCost *c,
    const AirX64BucketNode *n,unsigned u,unsigned v,unsigned len,double w,int taken) {
  air_x64_bucket_lines(c,n[u].offset,len,w);
  if(len)air_x64_bucket_share(c,n[u].offset+len-1,n[v].offset,w);
  if(taken)c->taken+=w;
}
static inline int air_x64_bucket_cost(const AirFunction *f,AirX64BucketNode *n,
    const unsigned *order,AirX64BucketCost *c) {
  memset(c,0,sizeof *c);
  for(unsigned i=0;i<f->nb;i++) {
    unsigned u=order?order[i]:i,next=i+1<f->nb?(order?order[i+1]:i+1):AIR_X64_BUCKET_NONE;
    unsigned fall,taken;
    n[u].offset=(unsigned)c->bytes;
    c->bytes+=n[u].body+air_x64_bucket_term(f,n,u,next,&fall,&taken);
    if(c->bytes>AIR_MAX_BYTES)return 0;
  }
  for(unsigned i=0;i<f->nb;i++) {
    unsigned u=order?order[i]:i,next=i+1<f->nb?(order?order[i+1]:i+1):AIR_X64_BUCKET_NONE;
    unsigned fall,taken,term=air_x64_bucket_term(f,n,u,next,&fall,&taken);
    if(taken!=AIR_X64_BUCKET_NONE) {
      double wt=air_x64_bucket_taken_weight(f,n,u);
      if(f->block[u].target!=taken)wt=n[u].weight-wt;
      if(fall==taken) {
        /* Degenerate JNZ is excluded in plan eligibility. */
        return 0;
      }
      air_x64_bucket_path(c,n,u,taken,n[u].body+6,wt,1);
      air_x64_bucket_path(c,n,u,fall,n[u].body+term,n[u].weight-wt,fall!=next);
    } else if(fall!=AIR_X64_BUCKET_NONE) {
      air_x64_bucket_path(c,n,u,fall,n[u].body+term,n[u].weight,fall!=next);
    } else {
      air_x64_bucket_lines(c,n[u].offset,n[u].body,n[u].weight);
    }
  }
  return 1;
}
static inline int air_x64_bucket_admit(const AirX64BucketCost *old,
    const AirX64BucketCost *now,double weight,double *oldmean,double *newmean) {
  double a=old->taken,b=now->taken,eps=(weight>1?weight:1)*1e-10;
  *oldmean=*newmean=0;
  if(now->bytes>old->bytes||now->taken>old->taken+eps)return 0;
  for(unsigned i=0;i<64;i++) {
    a+=old->dif[i];b+=now->dif[i];
    if(b>a+eps)return 0;
    *oldmean+=a/64;*newmean+=b/64;
  }
  return 1;
}
/* RPO two-sweep cheap static weight estimate: one forward pass accumulates
 * back-edge seed mass, then a second forward pass propagates it. No expensive
 * natural-loop/dominance computation or O(64 * CFG) steady-state iteration.
 * Use attached PGO count/probability instead whenever nonempty. */
static inline int air_x64_bucket_weights(const AirFunction *f,AirX64BucketNode *n,
    unsigned *rpo,unsigned *rank) {
  unsigned nrpo=air_x64_icache_rpo(f,rpo,rank,NULL);
  if(!nrpo)return 0;
  double sum=0;
  if(f->block_counts)for(unsigned i=0;i<f->nb;i++)sum+=f->block_counts[i];
  for(unsigned u=0;u<f->nb;u++) {
    const AirBlock *b=&f->block[u];
    if(b->exit==AIR_JNZ) {
      if(sum&&!f->branch_prob) {
        double t=f->block_counts[b->target],a=f->block_counts[air_jnz_false(b,u)]+t;
        n[u].prob=a>0?t/a:.5;
      } else n[u].prob=air_x64_icache_jnz_prob(f,u,rank[b->target]<=rank[u]);
      if(!(n[u].prob>=0&&n[u].prob<=1))return 0;
    }
    if(sum)n[u].weight=f->block_counts[u];
  }
  if(sum)return f->block_counts[0]!=0;
  n[0].weight=1;
  for(unsigned sweep=0;sweep<2;sweep++) {
    for(unsigned i=0;i<nrpo;i++) {
      unsigned u=rpo[i],sv[2],ns=air_x64_icache_succs(f,u,sv);
      for(unsigned j=0;j<ns;j++) {
        unsigned v=sv[j];
        double w=n[u].weight*(ns==2?(j?n[u].prob:1-n[u].prob):1);
        if(rank[v]>rank[u])n[v].weight+=w;
        else if(!sweep)n[v].seed+=4*w;
      }
    }
    if(!sweep)for(unsigned i=0;i<f->nb;i++)n[i].weight=n[i].seed+(i==0);
  }
  return 1;
}
static inline int air_x64_bucket_plan_build(const AirFunction *f,AirX64IcachePlan *out) {
  memset(out,0,sizeof *out);
  if(!f||f->nb<3||f->nb>AIR_X64_BUCKET_MAX_BLOCKS||f->nasms||f->nswitches||
     f->x64_cfi||f->x64_debug||f->has_setjmp||f->x64_gnu_setjmp||f->bc_fail_fn||
     (f->x64_opt_flags&AIR_X64_OPT_SHARED_EPILOGUE))return 0;
  unsigned nb=f->nb,ne=0;
  for(unsigned k=0;k<nb;k++) {
    const AirBlock *b=&f->block[k];
    if((b->exit!=AIR_NEXT&&b->exit!=AIR_JNZ&&b->exit!=AIR_JMP&&
        b->exit!=AIR_RET&&b->exit!=AIR_TRAP)||
       (b->exit==AIR_NEXT&&k+1>=nb)||
       (b->exit==AIR_JNZ&&(air_jnz_false(b,k)>=nb||b->target==air_jnz_false(b,k)))||
       ((b->exit==AIR_JNZ||b->exit==AIR_JMP)&&b->target>=nb))return 0;
  }
  /* Opaque label address uses are left to the existing complete planner. */
  for(unsigned i=0;i<f->nv;i++)if(f->v[i].op==AIR_LADDR)return 0;
  AirX64BucketNode *n=(AirX64BucketNode*)calloc(nb,sizeof *n);
  AirX64BucketEdge *e=(AirX64BucketEdge*)malloc((size_t)2*nb*sizeof *e);
  unsigned *rpo=(unsigned*)malloc(nb*sizeof *rpo),*rank=(unsigned*)malloc(nb*sizeof *rank);
  unsigned *order=(unsigned*)malloc(nb*sizeof *order);
  double *weight=(double*)malloc(nb*sizeof *weight);
  int ok=0;
  if(!n||!e||!rpo||!rank||!order||!weight)goto done;
  for(unsigned i=0;i<nb;i++) {
    n[i].root=i;n[i].next=n[i].pred=n[i].link=AIR_X64_BUCKET_NONE;
    const AirBlock *b=&f->block[i];
    uint64_t body=b->exit==AIR_JNZ?2:b->exit==AIR_RET?10:b->exit==AIR_TRAP?2:0;
    for(unsigned j=b->start;j<b->end;j++) {
      body+=air_x64_icache_value_bytes(f,&f->v[j]);
      if(body>AIR_MAX_BYTES)goto done;
    }
    /* The shared estimator uses 1 byte for a completely empty NEXT block. */
    n[i].body=(unsigned)(!body&&b->exit==AIR_NEXT?1:body);
  }
  if(!air_x64_bucket_weights(f,n,rpo,rank))goto done;
  unsigned head[64],tail[64];
  for(unsigned i=0;i<64;i++)head[i]=tail[i]=AIR_X64_BUCKET_NONE;
  double total=0;
  for(unsigned u=0;u<nb;u++) {
    if(!isfinite(n[u].weight)||n[u].weight<0)goto done;
    total+=n[u].weight;weight[u]=n[u].weight;
  }
  if(!(total>0)||!isfinite(total))goto done;
  for(unsigned u=0;u<nb;u++) {
    unsigned sv[2],ns=air_x64_icache_succs(f,u,sv);
    for(unsigned j=0;j<ns;j++) {
      unsigned v=sv[j];double w=n[u].weight*(ns==2?(j?n[u].prob:1-n[u].prob):1);
      if(u==v||v==0||!(w>0)||!(n[v].weight>0))continue;
      e[ne]=(AirX64BucketEdge){u,v,AIR_X64_BUCKET_NONE};
      air_x64_bucket_append(head,tail,e,air_x64_bucket_id(w,total),ne++);
    }
  }
  for(unsigned i=64;i--;)for(unsigned x=head[i];x!=AIR_X64_BUCKET_NONE;x=e[x].next) {
    unsigned u=e[x].u,v=e[x].v;
    if(n[u].next!=AIR_X64_BUCKET_NONE||n[v].pred!=AIR_X64_BUCKET_NONE||
       air_x64_bucket_root(n,u)==air_x64_bucket_root(n,v))continue;
    n[u].next=v;n[v].pred=u;air_x64_bucket_union(n,u,v);
  }
  for(unsigned i=0;i<64;i++)head[i]=tail[i]=AIR_X64_BUCKET_NONE;
  unsigned at=0;
  for(unsigned u=0;u<nb;u++) {
    if(n[u].pred!=AIR_X64_BUCKET_NONE)continue;
    double sum=0;
    for(unsigned v=u;v!=AIR_X64_BUCKET_NONE;v=n[v].next)sum+=weight[v];
    if(u==0)for(unsigned v=u;v!=AIR_X64_BUCKET_NONE;v=n[v].next)order[at++]=v;
    else {
      unsigned l=air_x64_bucket_id(sum,total);
      if(head[l]==AIR_X64_BUCKET_NONE)head[l]=u;
      else n[tail[l]].link=u;
      tail[l]=u;
    }
  }
  for(unsigned i=64;i--;)for(unsigned c=head[i];c!=AIR_X64_BUCKET_NONE;c=n[c].link)
    for(unsigned u=c;u!=AIR_X64_BUCKET_NONE;u=n[u].next)order[at++]=u;
  if(at!=nb||order[0])goto done;
  unsigned moved=0;for(unsigned i=0;i<nb;i++)moved|=order[i]!=i;
  if(!moved)goto done;
  AirX64BucketCost base,alt;
  if(!air_x64_bucket_cost(f,n,NULL,&base)||!air_x64_bucket_cost(f,n,order,&alt)||
     !air_x64_bucket_admit(&base,&alt,total,&out->line_cost_before,&out->line_cost))goto done;
  out->nb=nb;out->order=order;out->weight=weight;order=NULL;weight=NULL;
  out->fallthroughs=air_x64_icache_fallthroughs(f,out->order);
  for(unsigned k=0;k<nb;k++) {
    if(k+1<nb)out->fallthroughs_before+=air_x64_icache_falls(f,k,k+1);
    if(out->weight[k]>0)out->hot_blocks++;else out->cold_blocks++;
  }
  ok=1;
done:
  free(n);free(e);free(rpo);free(rank);free(order);free(weight);
  if(!ok)air_x64_icache_plan_dispose(out);
  return ok;
}
#undef AIR_X64_BUCKET_NONE
