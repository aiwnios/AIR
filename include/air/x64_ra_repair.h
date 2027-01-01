/* AX post-placement two-register repair. Only a closed, profitable set of
 * legal recolorings is committed. A failed trial changes no color or tree.
 * Do not open a saved GPR or introduce a call bridge. */
#pragma once

enum { X64RA_PACK = 8 };
typedef struct {
  unsigned n, ids[X64RA_PACK], dst[X64RA_PACK];
} X64RaPack;

static inline unsigned x64ra_paid_mask(const X64RaBank *p,const X64RaObj *o){
  return o->cls ? o->mask : o->mask & ~(p->saved & ~p->opened);
}

static inline void x64ra_commit_pack(X64RaBank *p,const X64RaPack *q){
  for(unsigned i=0;i<q->n;i++)x64ra_color(p,q->ids[i],-1);
  for(unsigned i=0;i<q->n;i++){
    x64ra_color(p,q->ids[i],(int)q->dst[i]);
    p->obj[q->ids[i]].bridge=0;
  }
}

static inline int x64ra_blockers(X64RaBank *p,const X64RaObj *o,unsigned r,X64RaVictims *v){
  if(!(o->span&p->occ[o->cls][r]))return 1;
  for(unsigned k=o->first;k;k=p->seg[k].next){
    const X64RaSeg *s=p->seg+k;
    if(!x64ra_query(p,p->tree[o->cls][r],s->start,s->end,v,UINT64_MAX))return 0;
  }
  return 1;
}

/* Flip two colors on the smallest closed set that preserves every
 * existing copy match AND includes every interfering arrival. The two
 * constraints are interleaved, so a newly found blocker can bring its
 * entire matched chain. No virtual graph or undo log is needed. */
static inline int x64ra_flip(X64RaBank *p,unsigned id,unsigned target){
  const X64RaObj *seed=p->obj+id;
  int old=seed->color;
  if(old<0||old==(int)target||!(x64ra_paid_mask(p,seed)&(1u<<target)))return 0;
  X64RaPack q={.n=1,.ids={id}};
  for(unsigned i=0;i<q.n;i++){
    const X64RaObj *o=p->obj+q.ids[i];
    unsigned r=o->color==old?target:(unsigned)old;
    if(o->bridge||o->nseg>24||o->degree>16||o->evicted>=2u||
       !(x64ra_paid_mask(p,o)&(1u<<r)))return 0;
    q.dst[i]=r;
    for(unsigned k=o->aff;k;k=p->link[k].next){
      unsigned peer=p->link[k].peer;
      if(p->obj[peer].color!=o->color)continue;
      unsigned j=0;
      while(j<q.n&&q.ids[j]!=peer)++j;
      if(j==q.n){
        if(q.n==X64RA_PACK)return 0;
        q.ids[q.n++]=peer;
      }
    }
    X64RaVictims v={.ids=q.ids,.n=q.n,.cap=X64RA_PACK};
    if(!x64ra_blockers(p,o,r,&v))return 0;
    q.n=v.n;
  }
  if(q.n<2)return 0;
  int64_t gain=0;
  for(unsigned i=0;i<q.n;i++){
    const X64RaObj *o=p->obj+q.ids[i];
    for(unsigned k=o->fixed;k;k=p->fixed[k].next){
      X64RaLink e=p->fixed[k];
      if(e.peer==q.dst[i]){gain+=e.weight;}
      if(e.peer==(unsigned)o->color){gain-=e.weight;}
    }
    for(unsigned k=o->aff;k;k=p->link[k].next){
      X64RaLink e=p->link[k];
      int other=p->obj[e.peer].color;
      if(other!=(int)q.dst[i]&&other!=o->color)continue;
      unsigned j=0;
      while(j<q.n&&q.ids[j]!=e.peer)++j;
      if(j!=q.n)continue; /* internal equality is invariant under a flip */
      if(other==o->color){gain-=e.weight;}
      else {gain+=e.weight;}
    }
  }
  if(gain<=0)return 0;
  x64ra_commit_pack(p,&q);
  return 1;
}

static inline void x64ra_repair(X64RaBank *p){
  /* At least seven eighths of the remaining query budget stays reserved
   * for canonical binding, islands and allocation verification. */
  uint64_t reserve=p->budget-(p->budget>>3);
  p->budget-=reserve;
  unsigned tries=0,flipped=0;
  int backwards=p->repair_mode==X64RA_REPAIR_GLOBAL;
  for(unsigned j=1;j<=p->n&&tries<96u&&p->budget;j++){
    unsigned id=backwards?p->n+1u-j:j;
    const X64RaObj *o=p->obj+id;
    if(o->color<0||o->bridge||!o->aff||o->degree>16)continue;
    uint64_t h[16]={0},high=0;
    unsigned pick=0;
    x64ra_scores(p,id,h);
    for(unsigned m=x64ra_paid_mask(p,o)&~(1u<<o->color);m;m&=m-1u){
      unsigned r=__builtin_ctz(m);
      if(h[r]>high){pick=r;high=h[r];}
    }
    if(high){++tries;flipped+=x64ra_flip(p,id,pick);}
  }
  p->budget+=reserve;
  if(p->trace>1)fprintf(stderr,"ssa-repair flipped=%u probes=%u\n",flipped,tries);
}
