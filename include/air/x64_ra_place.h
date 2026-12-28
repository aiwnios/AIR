/* Sparse occupancy, shared by ordinary SSA values, opaque homes and proved
 * private frame words. No virtual/virtual interference graph: each assigned
 * segment belongs to exactly one physical register's disjoint interval tree.
 * Coordinates are half-open. None of the routines knows about AirVars. */
#pragma once
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <limits.h>
typedef struct {
  unsigned start,end,obj,next,left,right,prio;
} X64RaSeg;
typedef struct {
  uint64_t benefit;               /* dynamic memory alternative, non-negative */
  unsigned first,origin,parent,aff,aff_w,save_at,split_allowed;
  uint16_t mask,bridge_mask;
  uint8_t cls,kind,evicted,bridge;
  int color,slot;
} X64RaObj;
typedef struct {
  X64RaObj *obj; X64RaSeg *seg;
  unsigned n,ns,cap,tree[2][16];
  uint16_t saved,opened;
  uint64_t budget,open_cost,exchanges;
} X64RaBank;
enum { X64_RA_MAX_VICTIMS=8 };
static inline unsigned x64ra_hash(unsigned a) {
  a^=a>>16;a*=0x7feb352du;a^=a>>15;a*=0x846ca68bu;return a^(a>>16);
}
static inline int x64ra_seg(X64RaBank *p,unsigned id,unsigned start,unsigned end) {
  if(!id||id>p->n||start>=end||p->ns>=262144u)return 0;
  if(p->ns+1>=p->cap){
    unsigned cap=p->cap?p->cap*2u:256u;
    X64RaSeg *s=(X64RaSeg*)realloc(p->seg,(size_t)cap*sizeof *s);
    if(!s)return 0;
    p->seg=s;p->cap=cap;
  }
  unsigned k=++p->ns;
  p->seg[k]=(X64RaSeg){start,end,id,p->obj[id].first,0,0,x64ra_hash(k)};
  p->obj[id].first=k;
  return 1;
}
static inline unsigned x64ra_join(X64RaSeg *s,unsigned a,unsigned b) {
  if(!a||!b)return a?a:b;
  if(s[a].prio>s[b].prio){s[a].right=x64ra_join(s,s[a].right,b);return a;}
  s[b].left=x64ra_join(s,a,s[b].left);return b;
}
static inline unsigned x64ra_insert(X64RaSeg *s,unsigned root,unsigned k) {
  if(!root){s[k].left=s[k].right=0;return k;}
  if(s[k].start<s[root].start) {
    unsigned l=s[root].left=x64ra_insert(s,s[root].left,k);
    if(s[l].prio>s[root].prio){s[root].left=s[l].right;s[l].right=root;return l;}
  }else{
    unsigned r=s[root].right=x64ra_insert(s,s[root].right,k);
    if(s[r].prio>s[root].prio){s[root].right=s[r].left;s[r].left=root;return r;}
  }
  return root;
}
static inline unsigned x64ra_erase(X64RaSeg *s,unsigned root,unsigned k) {
  if(!root)return 0;
  if(root==k)return x64ra_join(s,s[k].left,s[k].right);
  if(s[k].start<s[root].start)s[root].left=x64ra_erase(s,s[root].left,k);
  else s[root].right=x64ra_erase(s,s[root].right,k);
  return root;
}
typedef struct { unsigned ids[X64_RA_MAX_VICTIMS],n;uint64_t cost; } X64RaVictims;
static inline int x64ra_query(X64RaBank *p,unsigned r,unsigned lo,unsigned hi,
                            X64RaVictims *v,uint64_t limit) {
  if(!r)return 1;
  if(!p->budget)return 0;
  --p->budget;
  const X64RaSeg *s=p->seg+r;
  if(lo<s->start && !x64ra_query(p,s->left,lo,hi,v,limit))return 0;
  if(lo<s->end && hi>s->start) {
    unsigned q=0;while(q<v->n && v->ids[q]!=s->obj)++q;
    if(q==v->n){
      if(v->n==X64_RA_MAX_VICTIMS || p->obj[s->obj].evicted)return 0;
      v->ids[v->n++]=s->obj;
      v->cost+=p->obj[s->obj].benefit;
      if(v->cost>=limit)return 0;
    }
  }
  return hi<=s->end||x64ra_query(p,s->right,lo,hi,v,limit);
}
static inline void x64ra_color(X64RaBank *p,unsigned id,int r) {
  X64RaObj *o=p->obj+id;
  unsigned *tree=&p->tree[o->cls][r<0?o->color:r];
  for(unsigned k=o->first;k;k=p->seg[k].next)
    *tree=r<0?x64ra_erase(p->seg,*tree,k):x64ra_insert(p->seg,*tree,k);
  o->color=r;
  if(r>=0&&!o->cls&&(p->saved&(1u<<r)))p->opened|=1u<<r;
}
typedef struct {uint64_t benefit;unsigned id;} X64RaPriority;
static inline int x64ra_priority(const void *pa,const void *pb) {
  const X64RaPriority *a=(const X64RaPriority*)pa,*b=(const X64RaPriority*)pb;
  return a->benefit!=b->benefit?(a->benefit>b->benefit?-1:1):
         (a->id>b->id)-(a->id<b->id);
}
static inline void x64ra_affinity(X64RaBank *p,unsigned a,unsigned b,unsigned weight) {
  if(!a||!b||a==b||a>p->n||b>p->n||p->obj[a].cls!=p->obj[b].cls)return;
  if(weight>p->obj[a].aff_w){p->obj[a].aff=b;p->obj[a].aff_w=weight;}
  if(weight>p->obj[b].aff_w){p->obj[b].aff=a;p->obj[b].aff_w=weight;}
}
static inline int x64ra_place_range(X64RaBank *p,unsigned first,int exchange) {
  X64RaPriority *q=malloc((size_t)(p->n+1)*sizeof *q);
  if(!q)return 0;
  unsigned n=0;
  for(unsigned id=first;id<=p->n;id++){
    X64RaObj *o=p->obj+id;o->color=o->slot=-1;
    if(o->first&&o->benefit)q[n++]=(X64RaPriority){o->benefit,id};
  }
  qsort(q,n,sizeof *q,x64ra_priority);
  for(unsigned pass=0;pass<2 && p->budget;pass++)for(unsigned i=0;i<n&&p->budget;i++){
    unsigned id=q[i].id;X64RaObj *o=p->obj+id;
    if(o->color>=0 || (pass&&!o->evicted))continue;
    int best=-1;unsigned bridge=0;uint64_t best_gain=0;X64RaVictims best_v={0};
    for(unsigned m=o->mask|o->bridge_mask;m;m&=m-1u) {
      unsigned r=__builtin_ctz(m);X64RaVictims v={0};
      unsigned need_bridge=!(o->mask&(1u<<r));
      uint64_t gain=o->benefit;
      if(o->aff&&p->obj[o->aff].color==(int)r)gain+=o->aff_w;
      uint64_t cost=(!o->cls && (p->saved&~p->opened&(1u<<r)))?p->open_cost:0;
      if(need_bridge)cost+=o->split_allowed;
      if(cost>=gain)continue;
      int ok=1;
      for(unsigned k=o->first;k&&ok;k=p->seg[k].next)
        ok=x64ra_query(p,p->tree[o->cls][r],p->seg[k].start,p->seg[k].end,
                      &v,gain-cost);
      if(!ok||cost+v.cost>=gain||((pass||!exchange)&&v.n))continue;
      gain-=cost+v.cost;
      if(gain>best_gain){best_gain=gain;best=(int)r;best_v=v;bridge=need_bridge;}
    }
    if(best<0)continue;
    for(unsigned k=0;k<best_v.n;k++){
      unsigned u=best_v.ids[k];x64ra_color(p,u,-1);p->obj[u].evicted=1;p->exchanges++;
    }
    x64ra_color(p,id,best);o->bridge=(uint8_t)bridge;
  }
  free(q);return 1;
}

static inline int x64ra_place_all(X64RaBank *p){return x64ra_place_range(p,1,1);}
