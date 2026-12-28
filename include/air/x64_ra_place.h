/* Sparse occupancy, shared by ordinary SSA values, opaque homes and proved
 * private frame words. No virtual/virtual interference graph: each assigned
 * segment belongs to exactly one physical register's disjoint interval tree.
 * Coordinates are half-open. None of the routines knows about AirVars. */
#pragma once
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <limits.h>
#include <stdio.h>
#include "sort.h"
typedef struct {
  unsigned start,end,max_end,obj,next,left,right,prio;
} X64RaSeg;
typedef struct {
  uint64_t benefit;               /* dynamic memory alternative, non-negative */
  uint64_t span;                  /* 64-bucket coarse occupancy footprint */
  unsigned first,origin,parent,aff,aff_w,price,split_allowed,degree,nseg; /* aff heads all incident copy events */
  unsigned fixed,fixed_w;
  uint16_t mask,bridge_mask;
  uint8_t cls,kind,evicted,bridge;
  int color,slot;
} X64RaObj;
typedef struct {unsigned peer,next,weight;} X64RaLink;
typedef struct {
  X64RaLink *fixed;unsigned nfixed,cfixed,chain_moves;
  X64RaLink *link; unsigned nlink,link_cap,open_count[16],pair_moves;
  X64RaObj *obj; X64RaSeg *seg;
  uint32_t (*prices)[16]; unsigned nprice,price_cap;
  unsigned n,ns,cap,tree[2][16];
  uint64_t occ[2][16];
  uint16_t bcnt[2][16][64];
  uint8_t occ_shift,occ_ready;
  uint16_t saved,opened;
  uint64_t budget,open_cost,exchanges,relocations;int trace;
} X64RaBank;
static inline uint64_t x64ra_seg_bits(unsigned start,unsigned end,unsigned shift) {
  unsigned b0=start>>shift,b1=(end-1u)>>shift;
  if(b0>=64u)b0=63u;
  if(b1>=64u)b1=63u;
  uint64_t hi=(b1==63u)?~UINT64_C(0):((UINT64_C(1)<<(b1+1u))-1u);
  return hi&(~UINT64_C(0)<<b0);
}
static inline uint64_t x64ra_bridge_cost(const X64RaBank *p,const X64RaObj *o,unsigned r) {
  return o->price?p->prices[o->price][r]:o->split_allowed;
}
enum { X64_RA_MAX_VICTIMS=32 };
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
  p->seg[k]=(X64RaSeg){start,end,end,id,p->obj[id].first,0,0,x64ra_hash(k)};
  p->obj[id].first=k;++p->obj[id].nseg;
  return 1;
}
static inline void x64ra_pull(X64RaSeg *s,unsigned u) {
  s[u].max_end=s[u].right?s[s[u].right].max_end:s[u].end;
}
static inline unsigned x64ra_join(X64RaSeg *s,unsigned a,unsigned b) {
  if(!a||!b)return a?a:b;
  unsigned head=0,*cur=&head;
  unsigned path[64],np=0;
  while(a&&b){
    if(s[a].prio>s[b].prio){
      *cur=a;if(np<64u)path[np++]=a;
      cur=&s[a].right;a=s[a].right;
    }else{
      *cur=b;
      cur=&s[b].left;b=s[b].left;
    }
  }
  *cur=a?a:b;
  if(np<64u){while(np--)x64ra_pull(s,path[np]);return head;}
  return head;
}
static inline unsigned x64ra_insert(X64RaSeg *s,unsigned root,unsigned k) {
  s[k].left=s[k].right=0;s[k].max_end=s[k].end;
  if(!root)return k;
  unsigned path[64],np=0,u=root;
  unsigned kstart=s[k].start,kprio=s[k].prio;
  while(u&&s[u].prio>=kprio){
    if(np>=64u)break;
    path[np++]=u;
    u=kstart<s[u].start?s[u].left:s[u].right;
  }
  if(np<64u){
    if(u){
      /* Split subtree rooted at u around kstart into k->left and k->right. */
      unsigned *lp=&s[k].left,*rp=&s[k].right;
      unsigned lpath[64],nl=0;
      while(u){
        if(s[u].start<kstart){
          *lp=u;if(nl<64u)lpath[nl++]=u;
          lp=&s[u].right;u=s[u].right;
        }else{
          *rp=u;
          rp=&s[u].left;u=s[u].left;
        }
      }
      *lp=0;*rp=0;
      if(nl>=64u)goto slow_ins;
      while(nl--)x64ra_pull(s,lpath[nl]);
      x64ra_pull(s,k);
    }
    if(!np)return k;
    unsigned parent=path[np-1u];
    if(kstart<s[parent].start){
      s[parent].left=k;
      return root; /* Left child never changes parent->max_end in a disjoint treap. */
    }
    s[parent].right=k;
    unsigned child=k;
    for(unsigned i=np;i--;){
      unsigned anc=path[i];
      if(s[anc].right!=child)break;
      s[anc].max_end=s[child].max_end;
      child=anc;
    }
    return root;
  }
slow_ins:
  /* Fallback recursive insert only for pathological depth >= 64. */
  if(kstart<s[root].start){
    unsigned l=s[root].left=x64ra_insert(s,s[root].left,k);
    if(s[l].prio>s[root].prio){s[root].left=s[l].right;s[l].right=root;x64ra_pull(s,root);x64ra_pull(s,l);return l;}
  }else{
    unsigned r=s[root].right=x64ra_insert(s,s[root].right,k);
    if(s[r].prio>s[root].prio){s[root].right=s[r].left;s[r].left=root;x64ra_pull(s,root);x64ra_pull(s,r);return r;}
  }
  x64ra_pull(s,root);
  return root;
}
static inline unsigned x64ra_erase(X64RaSeg *s,unsigned root,unsigned k) {
  if(!root)return 0;
  unsigned path[64],np=0,u=root,kstart=s[k].start;
  while(u&&u!=k){
    if(np>=64u)break;
    path[np++]=u;
    u=kstart<s[u].start?s[u].left:s[u].right;
  }
  if(u==k&&np<64u){
    unsigned rep=x64ra_join(s,s[k].left,s[k].right);
    if(!np)return rep;
    unsigned parent=path[np-1u];
    if(s[parent].left==k){
      s[parent].left=rep;
      return root; /* Left child never changes parent->max_end. */
    }
    s[parent].right=rep;
    x64ra_pull(s,parent);
    unsigned child=parent;
    for(unsigned i=np-1u;i--;){
      unsigned anc=path[i];
      if(s[anc].right!=child)break;
      s[anc].max_end=s[child].max_end;
      child=anc;
    }
    return root;
  }
  if(root==k)return x64ra_join(s,s[k].left,s[k].right);
  if(kstart<s[root].start)s[root].left=x64ra_erase(s,s[root].left,k);
  else s[root].right=x64ra_erase(s,s[root].right,k);
  x64ra_pull(s,root);
  return root;
}
typedef struct {
  unsigned *ids,cap,n;
  unsigned *seen,stamp;
  uint64_t cost;
} X64RaVictims;
static inline int x64ra_clear_seg(X64RaBank *p,unsigned r,unsigned lo,unsigned hi) {
  const X64RaSeg *seg=p->seg;
  while(r){
    const X64RaSeg *s=seg+r;
    if(s->max_end<=lo)return 1;
    if(!p->budget)return 0;
    --p->budget;
    if(lo<s->end&&hi>s->start)return 0;
    if(lo<s->start&&s->left&&seg[s->left].max_end>lo)r=s->left;
    else if(hi>s->end)r=s->right;
    else return 1;
  }
  return 1;
}
static inline int x64ra_query(X64RaBank *p,unsigned r,unsigned lo,unsigned hi,
                            X64RaVictims *v,uint64_t limit) {
  if(!r||p->seg[r].max_end<=lo)return 1;
  if(!p->budget)return 0;
  --p->budget;
  const X64RaSeg *s=p->seg+r;
  if(lo<s->start && s->left && p->seg[s->left].max_end>lo &&
     !x64ra_query(p,s->left,lo,hi,v,limit))return 0;
  if(lo<s->end && hi>s->start) {
    int fresh=1;
    if(v->seen){
      if(v->seen[s->obj]==v->stamp)fresh=0;
    }else{
      for(unsigned q=0;q<v->n;q++)if(v->ids[q]==s->obj){fresh=0;break;}
    }
    if(fresh){
      if(v->n>=v->cap || p->obj[s->obj].evicted>=2u)return 0;
      if(v->seen)v->seen[s->obj]=v->stamp;
      v->ids[v->n++]=s->obj;
      v->cost+=p->obj[s->obj].benefit;
      if(v->n>1 && v->cost>=limit)return 0;
    }
  }
  return hi<=s->end||!s->right||x64ra_query(p,s->right,lo,hi,v,limit);
}
static inline void x64ra_color(X64RaBank *p,unsigned id,int r) {
  X64RaObj *o=p->obj+id;
  unsigned *tree=&p->tree[o->cls][r<0?o->color:r];
  for(unsigned k=o->first;k;k=p->seg[k].next)
    *tree=r<0?x64ra_erase(p->seg,*tree,k):x64ra_insert(p->seg,*tree,k);
  if(p->occ_ready&&o->span){
    unsigned c=o->cls;
    if(r<0){
      unsigned old=(unsigned)o->color;
      uint16_t *cnt=p->bcnt[c][old];uint64_t mask=p->occ[c][old];
      for(uint64_t m=o->span;m;m&=m-1u){
        unsigned b=(unsigned)__builtin_ctzll(m);
        if(!--cnt[b])mask&=~(UINT64_C(1)<<b);
      }
      p->occ[c][old]=mask;
    }else{
      uint16_t *cnt=p->bcnt[c][r];uint64_t mask=p->occ[c][r];
      for(uint64_t m=o->span;m;m&=m-1u){
        unsigned b=(unsigned)__builtin_ctzll(m);
        if(!cnt[b]++)mask|=UINT64_C(1)<<b;
      }
      p->occ[c][r]=mask;
    }
  }
  if(!o->cls){
    if(r<0&&(p->saved&(1u<<o->color))&&!--p->open_count[o->color])p->opened&=~(1u<<o->color);
    if(r>=0&&(p->saved&(1u<<r))){++p->open_count[r];p->opened|=1u<<r;}
  }
  o->color=r;
}
/* Cost one copy exactly once at the physical boundary. A pair may have
 * several target edges and a value may participate in several unrelated
 * copy families. Grouping by current color keeps bids constant per color. */
static inline void x64ra_scores(const X64RaBank *p,unsigned id,uint64_t hits[16]){
  for(unsigned k=p->obj[id].fixed;k;k=p->fixed[k].next)hits[p->fixed[k].peer]+=p->fixed[k].weight;
  for(unsigned k=p->obj[id].aff;k;k=p->link[k].next){
    X64RaLink e=p->link[k];int r=p->obj[e.peer].color;if(r>=0)hits[r]+=e.weight;
  }
}
/* Sparse unary transfer endpoints; at most 16 prices per object. A
 * repeated argument in two lanes is two real moves, never two hits for
 * the same assignment. Unavailable lanes cannot win the legality test. */
static inline int x64ra_fixed(X64RaBank *p,unsigned id,unsigned reg,unsigned w){
  if(!id||id>p->n||reg>=16)return 0;
  /* An unreachable/profile-cold use still has a legal ABI contract but
   * contributes no placement credit. Do not reject the whole function. */
  if(!w)return 1;
  X64RaObj *o=p->obj+id;o->fixed_w=UINT_MAX-o->fixed_w<w?UINT_MAX:o->fixed_w+w;
  for(unsigned k=o->fixed;k;k=p->fixed[k].next)if(p->fixed[k].peer==reg){
    unsigned old=p->fixed[k].weight;p->fixed[k].weight=UINT_MAX-old<w?UINT_MAX:old+w;return 1;
  }
  if(p->nfixed>=131072u)return 0;
  if(p->nfixed+1u>=p->cfixed){unsigned cap=p->cfixed?2u*p->cfixed:64u;
    void *s=realloc(p->fixed,(size_t)cap*sizeof *p->fixed);if(!s)return 0;p->fixed=s;p->cfixed=cap;}
  p->fixed[++p->nfixed]=(X64RaLink){reg,o->fixed,w};o->fixed=p->nfixed;return 1;
}
static inline uint64_t x64ra_pair_weight(const X64RaBank *p,unsigned a,unsigned b){
  uint64_t w=0;for(unsigned k=p->obj[a].aff;k;k=p->link[k].next)
    if(p->link[k].peer==b)w+=p->link[k].weight;
  return w;
}
/* One-hop recoloring classifies a clash with an alternative as a move,
 * not a full spill. No recursive eviction. The old and replacement masks
 * include their own call-bridge costs and callee-open costs. */
static inline int x64ra_rehome(X64RaBank *p,unsigned id,unsigned avoid,
                              uint64_t *price,unsigned *bridge) {
  X64RaObj *o=p->obj+id; int prior=o->color,pick=-1;uint64_t hits[16]={0};
  if(o->fixed||o->aff)x64ra_scores(p,id,hits);
  unsigned all_m=(o->mask|o->bridge_mask)&~(1u<<avoid);
  unsigned tiers[2]={o->cls?all_m:(all_m&~p->saved),o->cls?0u:(all_m&p->saved)};
  for(unsigned t=0;t<2;t++)for(unsigned m=tiers[t];m;m&=m-1u){
    unsigned r=__builtin_ctz(m),split=!(o->mask&(1u<<r));
    uint64_t cost=split?x64ra_bridge_cost(p,o,r):0;
    if(!o->cls&&(p->saved&~p->opened&(1u<<r)))cost+=p->open_cost;
    cost+=hits[prior];uint64_t credit=hits[r];cost=cost>credit?cost-credit:0;
    if(o->bridge){uint64_t refund=x64ra_bridge_cost(p,o,(unsigned)prior);cost=cost>refund?cost-refund:0;}
    if(cost>=*price)continue;
    int clear=1;
    if(!p->occ_ready||(o->span&p->occ[o->cls][r])){
      uint64_t rocc=p->occ[o->cls][r];unsigned sh=p->occ_shift;
      for(unsigned k=o->first;k&&clear;k=p->seg[k].next){
        const X64RaSeg *sg=p->seg+k;
        if(p->occ_ready&&!(x64ra_seg_bits(sg->start,sg->end,sh)&rocc))continue;
        clear=x64ra_clear_seg(p,p->tree[o->cls][r],sg->start,sg->end);
      }
    }
    if(clear){pick=(int)r;*price=cost;*bridge=split;if(!cost)return pick;}
  }
  return pick;
}
typedef struct {uint64_t benefit;unsigned id;} X64RaPriority;
#define X64RA_PRIO_LESS(a,b) ((a).benefit!=(b).benefit?(a).benefit>(b).benefit:(a).id<(b).id)
AIR_DEFINE_SORT(x64ra_sort_prio,X64RaPriority,X64RA_PRIO_LESS)
static inline int x64ra_affinity(X64RaBank *p,unsigned a,unsigned b,unsigned weight) {
  if(!weight||!a||!b||a==b||a>p->n||b>p->n||p->obj[a].cls!=p->obj[b].cls)return 1;
  if(p->nlink+2>=p->link_cap){
    if(p->nlink>=524284u)return 0;
    unsigned cap=p->link_cap?p->link_cap*2u:256u;
    void *s=realloc(p->link,(size_t)cap*sizeof *p->link);if(!s)return 0;p->link=s;p->link_cap=cap;
  }
  unsigned v[2]={a,b};for(unsigned i=0;i<2;i++){
    X64RaObj *o=p->obj+v[i];
    p->link[++p->nlink]=(X64RaLink){v[1-i],o->aff,weight};o->aff=p->nlink;++o->degree;
    o->aff_w=UINT_MAX-o->aff_w<weight?UINT_MAX:o->aff_w+weight;
  }
  return 1;
}
static inline int x64ra_rebind_links(X64RaBank *p,const unsigned *alias){
  unsigned old=p->nlink;if(old&1u)return 0;
  for(unsigned i=1;i<=p->n;i++)p->obj[i].aff=p->obj[i].aff_w=p->obj[i].degree=0;
  p->nlink=0;
  for(unsigned i=1;i<=old;i+=2){
    unsigned a=p->link[i+1].peer,b=p->link[i].peer,w=p->link[i].weight;
    if(!a||!b||a>p->n||b>p->n||p->link[i+1].weight!=w)return 0;
    a=alias[a]?alias[a]:a;b=alias[b]?alias[b]:b;
    /* Collapse only one-step canonical aliases (there is no mutable
     * alias of another mutable object), not arbitrary equivalence claims. */
    if(a>p->n||b>p->n||alias[a]||alias[b]||!x64ra_affinity(p,a,b,w))return 0;
  }
  return 1;
}
static inline uint64_t x64ra_density(const X64RaBank *p,unsigned id) {
  const X64RaObj *o=p->obj+id;
  uint64_t len=0;
  for(unsigned k=o->first;k;k=p->seg[k].next)len+=(uint64_t)(p->seg[k].end-p->seg[k].start);
  uint64_t denom=(len>>1)+100ull;
  uint64_t prio=(o->benefit<=(UINT64_MAX>>10))?((o->benefit<<10)/denom):(o->benefit/denom);
  return prio?prio:1ull;
}
static inline int x64ra_place_range(X64RaBank *p,unsigned first,int exchange) {
  if(first==1||!p->occ_ready){
    unsigned max_end=1u;
    for(unsigned k=1;k<=p->ns;k++)if(p->seg[k].end>max_end)max_end=p->seg[k].end;
    unsigned sh=0;while((max_end>>sh)>=64u)++sh;
    p->occ_shift=(uint8_t)sh;p->occ_ready=1;
    memset(p->occ,0,sizeof p->occ);memset(p->bcnt,0,sizeof p->bcnt);
    if(first>1){
      for(unsigned id=1;id<first;id++){
        X64RaObj *o=p->obj+id;uint64_t sp=0;
        for(unsigned k=o->first;k;k=p->seg[k].next)
          sp|=x64ra_seg_bits(p->seg[k].start,p->seg[k].end,sh);
        o->span=sp;
        if(o->color>=0&&sp){
          uint16_t *cnt=p->bcnt[o->cls][o->color];uint64_t mask=p->occ[o->cls][o->color];
          for(uint64_t m=sp;m;m&=m-1u){unsigned b=(unsigned)__builtin_ctzll(m);if(!cnt[b]++)mask|=UINT64_C(1)<<b;}
          p->occ[o->cls][o->color]=mask;
        }
      }
    }
  }
  X64RaPriority *q=malloc((size_t)(p->n+1)*sizeof *q);
  unsigned *vbuf=calloc(3ull*(p->n+1u),sizeof *vbuf);
  if(!q||!vbuf){free(q);free(vbuf);return 0;}
  unsigned *vids=vbuf,*best_ids=vbuf+(p->n+1u),*vseen=best_ids+(p->n+1u),vstamp=0;
  unsigned n=0,sh=p->occ_shift;
  for(unsigned id=first;id<=p->n;id++){
    X64RaObj *o=p->obj+id;o->color=o->slot=-1;
    uint64_t sp=0;
    for(unsigned k=o->first;k;k=p->seg[k].next)
      sp|=x64ra_seg_bits(p->seg[k].start,p->seg[k].end,sh);
    o->span=sp;
    if(o->first&&o->benefit)q[n++]=(X64RaPriority){x64ra_density(p,id),id};
  }
  x64ra_sort_prio(q,n);
  unsigned max_pass=exchange?2u:1u;
  for(unsigned pass=0;pass<max_pass && p->budget;pass++){
    unsigned placed=0;
    for(unsigned i=0;i<n&&p->budget;i++){
    unsigned id=q[i].id;X64RaObj *o=p->obj+id;
    if(o->color>=0)continue;
    int best=-1,alt=-1;unsigned bridge=0,alt_bridge=0,best_nv=0;uint64_t best_gain=0,best_cost=0;
    uint64_t hits[16]={0};if(o->fixed||o->aff)x64ra_scores(p,id,hits);
    /* Try caller-saved registers before callee-saved registers so
     * non-call-crossing values leave preserved registers free. */
    unsigned all_m=o->mask|o->bridge_mask;
    unsigned tiers[2]={o->cls?all_m:(all_m&~p->saved),o->cls?0u:(all_m&p->saved)};
    int no_evict=(pass||!exchange),single_seg=(o->nseg==1u);
    for(unsigned tier=0;tier<2;tier++)for(unsigned m=tiers[tier];m;m&=m-1u) {
      unsigned r=__builtin_ctz(m);
      unsigned need_bridge=!(o->mask&(1u<<r));
      uint64_t gain=o->benefit+hits[r];
      uint64_t cost=(!o->cls && (p->saved&~p->opened&(1u<<r)))?p->open_cost:0;
      if(need_bridge)cost+=x64ra_bridge_cost(p,o,r);
      /* Costs are nonnegative; don't query the occupancy tree for an
       * alternative that cannot improve the deterministic current winner. */
      if(cost>=gain||gain-cost<=best_gain)continue;
      uint64_t rocc=p->occ[o->cls][r];
      if(!(o->span&rocc)){
        best_gain=gain-cost;best=(int)r;best_nv=0;bridge=need_bridge;alt=-1;alt_bridge=0;best_cost=cost;
        continue;
      }
      if(no_evict){
        int ok=1;
        if(single_seg){
          const X64RaSeg *sg=p->seg+o->first;
          ok=x64ra_clear_seg(p,p->tree[o->cls][r],sg->start,sg->end);
        }else for(unsigned k=o->first;k&&ok;k=p->seg[k].next){
          const X64RaSeg *sg=p->seg+k;
          if(!(x64ra_seg_bits(sg->start,sg->end,sh)&rocc))continue;
          ok=x64ra_clear_seg(p,p->tree[o->cls][r],sg->start,sg->end);
        }
        if(!ok)continue;
        best_gain=gain-cost;best=(int)r;best_nv=0;bridge=need_bridge;alt=-1;alt_bridge=0;best_cost=cost;
        continue;
      }
      if(++vstamp==0){memset(vseen,0,(size_t)(p->n+1u)*sizeof *vseen);vstamp=1;}
      X64RaVictims v={.ids=vids,.cap=p->n+1u,.seen=vseen,.stamp=vstamp};
      int ok=1;
      if(single_seg){
        const X64RaSeg *sg=p->seg+o->first;
        ok=x64ra_query(p,p->tree[o->cls][r],sg->start,sg->end,&v,gain-cost-best_gain);
      }else for(unsigned k=o->first;k&&ok;k=p->seg[k].next){
        const X64RaSeg *sg=p->seg+k;
        if(!(x64ra_seg_bits(sg->start,sg->end,sh)&rocc))continue;
        ok=x64ra_query(p,p->tree[o->cls][r],sg->start,sg->end,
                      &v,gain-cost-best_gain);
      }
      if(!ok)continue;
      /* A victim cannot continue to pay the actor's affinity at a color
       * it vacates. Preserve its other real matches when costing a spill. */
      for(unsigned j=0;j<v.n;j++){
        unsigned peer=v.ids[j];uint64_t vh[16]={0};x64ra_scores(p,peer,vh);
        uint64_t own=x64ra_pair_weight(p,id,peer);gain-=own;
        uint64_t refund=p->obj[peer].bridge?x64ra_bridge_cost(p,p->obj+peer,r):0;
        v.cost+=vh[r];if(refund<v.cost)v.cost-=refund;else v.cost=0;
      }
      int rehome=-1;unsigned rebridge=0;
      if(v.n==1 && p->budget)
        rehome=x64ra_rehome(p,v.ids[0],r,&v.cost,&rebridge);
      if(cost+v.cost>=gain)continue;
      gain-=cost+v.cost;
      if(gain>best_gain){best_gain=gain;best=(int)r;best_nv=v.n;
        if(v.n)memcpy(best_ids,v.ids,(size_t)v.n*sizeof *best_ids);
        bridge=need_bridge;alt=rehome;alt_bridge=rebridge;best_cost=cost+v.cost;}
    }
    if(p->trace>1)fprintf(stderr,"ssa-bid id=%u class=%u weight=%llu legal=%x bridges=%x pick=%d gain=%llu opportunity=%llu conflicts=%u alt=%d remaining=%llu\n",
       id,o->cls,(unsigned long long)o->benefit,o->mask,o->bridge_mask,best,
       (unsigned long long)best_gain,(unsigned long long)best_cost,best_nv,alt,(unsigned long long)p->budget);
    if(best<0)continue;
    for(unsigned k=0;k<best_nv;k++){
      unsigned u=best_ids[k];x64ra_color(p,u,-1);++p->obj[u].evicted;p->exchanges++;
      if(alt>=0){x64ra_color(p,u,alt);p->obj[u].bridge=(uint8_t)alt_bridge;p->relocations++;}
    }
    x64ra_color(p,id,best);o->bridge=(uint8_t)bridge;++placed;
  }
    if(!placed)break;
  }
  free(vbuf);free(q);return 1;
}

/* A strictly positive two-endpoint recolor can satisfy a copy where neither
 * endpoint individually has incentive to choose an empty third register.
 * Exact pair occupancy (including inter-endpoint interference) is queried
 * on the physical trees, not a speculative virtual union. */
static inline int64_t x64ra_return(const X64RaBank *p,unsigned id,int r,const uint64_t h[16]){
  const X64RaObj *o=p->obj+id;if(r<0)return 0;
  return (int64_t)o->benefit+(int64_t)h[r]-(int64_t)((o->mask&(1u<<r))?0:x64ra_bridge_cost(p,o,r));
}
static inline int x64ra_clear(X64RaBank *p,unsigned id,unsigned r){
  const X64RaObj *o=p->obj+id;
  if(p->occ_ready&&!(o->span&p->occ[o->cls][r]))return 1;
  unsigned root=p->tree[o->cls][r],sh=p->occ_shift;
  uint64_t rocc=p->occ[o->cls][r];
  for(unsigned k=o->first;k;k=p->seg[k].next){
    const X64RaSeg *sg=p->seg+k;
    if(p->occ_ready&&!(x64ra_seg_bits(sg->start,sg->end,sh)&rocc))continue;
    if(!x64ra_clear_seg(p,root,sg->start,sg->end))return 0;
  }
  return 1;
}
static inline int x64ra_refine(X64RaBank *p){
  unsigned n=p->nlink/2u;if(!n)return 1;
  X64RaPriority *q=malloc((size_t)n*sizeof *q);if(!q)return 0;
  for(unsigned i=0;i<n;i++)q[i]=(X64RaPriority){p->link[2*i+1].weight,2*i+1};
  x64ra_sort_prio(q,n);
  uint64_t work=8ull*(p->ns+p->nlink+1);
  for(unsigned i=0;i<n&&work&&p->budget;i++){
    unsigned k=q[i].id,a=p->link[k+1].peer,b=p->link[k].peer;
    X64RaObj *x=p->obj+a,*y=p->obj+b;int ra=x->color,rb=y->color;
    unsigned mask=(x->mask|x->bridge_mask)&(y->mask|y->bridge_mask);
    if(!mask||(!x->first)||(!y->first)||(ra==rb&&ra>=0))continue;
    unsigned size=x->nseg+y->nseg+x->degree+y->degree;
    if(work<=size)continue;work-=size;
    unsigned closed=0;
    if(!x->cls){
      if(ra>=0&&(p->saved&(1u<<ra))&&p->open_count[ra]==1u)closed|=1u<<ra;
      if(rb>=0&&(p->saved&(1u<<rb))&&p->open_count[rb]==1u)closed|=1u<<rb;
    }
    unsigned opened_after=p->opened&~closed;
    int64_t old_open=(int64_t)__builtin_popcount(closed)*p->open_cost;
    uint64_t hx[16]={0},hy[16]={0},w=x64ra_pair_weight(p,a,b);
    x64ra_scores(p,a,hx);x64ra_scores(p,b,hy);
    if(rb>=0)hx[rb]-=w;
    if(ra>=0)hy[ra]-=w;
    int64_t threshold=x64ra_return(p,a,ra,hx)+x64ra_return(p,b,rb,hy)-old_open;
    unsigned cand_mask=0;
    for(unsigned m=mask;m;m&=m-1u){
      unsigned r=__builtin_ctz(m);
      int64_t val=x64ra_return(p,a,r,hx)+x64ra_return(p,b,r,hy)+(int64_t)w;
      if(!x->cls&&(p->saved&~opened_after&(1u<<r)))val-=p->open_cost;
      if(val>threshold)cand_mask|=1u<<r;
    }
    if(!cand_mask)continue;
    if(ra>=0)x64ra_color(p,a,-1);if(rb>=0)x64ra_color(p,b,-1);
    int choice=-1,ab_disjoint=-1;
    for(unsigned m=cand_mask;m&&p->budget;m&=m-1u){
      unsigned r=__builtin_ctz(m);
      int64_t val=x64ra_return(p,a,r,hx)+x64ra_return(p,b,r,hy)+(int64_t)w;
      if(!x->cls&&(p->saved&~p->opened&(1u<<r)))val-=p->open_cost;
      if(val<=threshold||!x64ra_clear(p,a,r)||!x64ra_clear(p,b,r))continue;
      if(ab_disjoint<0){
        x64ra_color(p,a,r);ab_disjoint=x64ra_clear(p,b,r);x64ra_color(p,a,-1);
      }
      if(!ab_disjoint)break;
      choice=(int)r;threshold=val;
    }
    if(choice>=0){ra=rb=choice;++p->pair_moves;
      x->bridge=!(x->mask&(1u<<ra));y->bridge=!(y->mask&(1u<<rb));}
    if(ra>=0)x64ra_color(p,a,ra);if(rb>=0)x64ra_color(p,b,rb);
  }
  free(q);return 1;
}
/* A missed transfer may need a *physical permutation*, not a spill.
 * Try a resident at the peer's/fixed operand's color. If a distinct
 * incumbent intersects, test its old actor color AND other clear colors.
 * Recompute exact incidence of both endpoints after temporarily removing
 * them: every match is paid once, with correct bridge and callee-open
 * costs. No displacement chain or saved global coloring is constructed. */
static inline void x64ra_swap_toward(X64RaBank *p,unsigned id,unsigned target,uint64_t *work){
  X64RaObj *a=p->obj+id;int old=a->color;
  if(old<0||target==(unsigned)old||!((a->mask|a->bridge_mask)&(1u<<target)))return;
  unsigned size=1u+a->nseg+a->degree;
  if(*work<size)return;*work-=size;
  unsigned two[2];X64RaVictims v={.ids=two,.cap=2};
  if(!p->occ_ready||(a->span&p->occ[a->cls][target])){
    uint64_t rocc=p->occ[a->cls][target];unsigned sh=p->occ_shift;
    for(unsigned k=a->first;k;k=p->seg[k].next){
      const X64RaSeg *sg=p->seg+k;
      if(p->occ_ready&&!(x64ra_seg_bits(sg->start,sg->end,sh)&rocc))continue;
      if(!x64ra_query(p,p->tree[a->cls][target],sg->start,sg->end,&v,UINT64_MAX)||v.n>1)return;
    }
  }
  unsigned peer=v.n?v.ids[0]:0;X64RaObj *b=peer?p->obj+peer:NULL;
  if(b&&(*work<b->nseg+b->degree+1u||b->color!=(int)target||b->evicted))return;
  if(b)*work-=b->nseg+b->degree+1u;
  if(!b){
    uint64_t ah[16]={0};if(a->fixed||a->aff)x64ra_scores(p,id,ah);
    int64_t old_open=(!a->cls&&(p->saved&(1u<<old))&&p->open_count[old]==1u)?(int64_t)p->open_cost:0;
    int64_t new_open=(!a->cls&&(p->saved&~p->opened&(1u<<target)))?(int64_t)p->open_cost:0;
    int64_t prior=x64ra_return(p,id,old,ah)-old_open;
    int64_t actor=x64ra_return(p,id,(int)target,ah)-new_open;
    if(actor>prior){
      x64ra_color(p,id,-1);x64ra_color(p,id,(int)target);
      a->bridge=!(a->mask&(1u<<target));++p->chain_moves;
    }
    return;
  }
  unsigned opened=p->opened;x64ra_color(p,id,-1);x64ra_color(p,peer,-1);
  uint64_t ah[16]={0},bh[16]={0};
  if(a->fixed||a->aff)x64ra_scores(p,id,ah);
  if(b->fixed||b->aff)x64ra_scores(p,peer,bh);
  int64_t prior=x64ra_return(p,id,old,ah)+x64ra_return(p,peer,(int)target,bh)-
    (int64_t)__builtin_popcount(opened&~p->opened)*p->open_cost;
  int pick=-1,accept=0;
  if(x64ra_clear(p,id,target)){
    x64ra_color(p,id,(int)target);
    int64_t actor=x64ra_return(p,id,(int)target,ah)-
      (int64_t)(!a->cls&&(p->saved&(1u<<target))&&p->open_count[target]==1u)*p->open_cost;
    for(unsigned m=(b->mask|b->bridge_mask)&~(1u<<target);m&&p->budget;m&=m-1u){
      unsigned r=__builtin_ctz(m);
      int64_t val=actor+x64ra_return(p,peer,(int)r,bh);
      if(!b->cls&&(p->saved&~p->opened&(1u<<r)))val-=p->open_cost;
      if(val>prior&&x64ra_clear(p,peer,r)){pick=(int)r;prior=val;accept=1;}
    }
    x64ra_color(p,id,-1);
  }
  if(accept){old=(int)target;a->bridge=!(a->mask&(1u<<target));
    b->bridge=!(b->mask&(1u<<pick));++p->chain_moves;}
  x64ra_color(p,id,old);x64ra_color(p,peer,accept?pick:(int)target);
}
static inline int x64ra_transport_refine(X64RaBank *p){
  unsigned n=p->nlink/2u+p->nfixed;if(!n)return 1;
  X64RaPriority *q=malloc((size_t)n*sizeof *q);
  unsigned *owner=calloc((size_t)p->nfixed+1u,sizeof *owner);
  if(!q||!owner){free(q);free(owner);return 0;}
  unsigned j=0;
  for(unsigned k=1;k<=p->nlink;k+=2)q[j++]=(X64RaPriority){p->link[k].weight,k};
  for(unsigned i=1;i<=p->n;i++)for(unsigned k=p->obj[i].fixed;k;k=p->fixed[k].next){
    owner[k]=i;q[j++]=(X64RaPriority){p->fixed[k].weight,p->nlink+k};
  }
  if(j!=n){free(owner);free(q);return 0;}
  x64ra_sort_prio(q,n);
  uint64_t work=8ull*(p->ns+n+1u);
  for(unsigned i=0;i<n&&work&&p->budget;i++){
    unsigned k=q[i].id;
    if(k>p->nlink){k-=p->nlink;x64ra_swap_toward(p,owner[k],p->fixed[k].peer,&work);continue;}
    unsigned a=p->link[k+1].peer,b=p->link[k].peer;
    if(p->obj[b].color>=0)x64ra_swap_toward(p,a,(unsigned)p->obj[b].color,&work);
    if(p->obj[a].color>=0)x64ra_swap_toward(p,b,(unsigned)p->obj[a].color,&work);
  }
  free(owner);free(q);return 1;
}
static inline int x64ra_fill_free(X64RaBank *p){
  unsigned n=0;
  for(unsigned id=1;id<=p->n;id++){
    X64RaObj *o=p->obj+id;
    if(o->first&&o->benefit&&o->color<0&&(o->mask|o->bridge_mask))++n;
  }
  if(!n||!p->budget)return 1;
  X64RaPriority *q=malloc((size_t)n*sizeof *q);
  if(!q)return 0;
  unsigned j=0;
  for(unsigned id=1;id<=p->n;id++){
    X64RaObj *o=p->obj+id;
    if(o->first&&o->benefit&&o->color<0&&(o->mask|o->bridge_mask))
      q[j++]=(X64RaPriority){x64ra_density(p,id),id};
  }
  x64ra_sort_prio(q,n);
  for(unsigned i=0;i<n&&p->budget;i++){
    unsigned id=q[i].id;X64RaObj *o=p->obj+id;
    int best=-1;unsigned bridge=0;uint64_t best_gain=0;
    uint64_t hits[16]={0};if(o->fixed||o->aff)x64ra_scores(p,id,hits);
    unsigned all_m=o->mask|o->bridge_mask;
    unsigned tiers[2]={o->cls?all_m:(all_m&~p->saved),o->cls?0u:(all_m&p->saved)};
    for(unsigned tier=0;tier<2;tier++)for(unsigned m=tiers[tier];m;m&=m-1u){
      unsigned r=__builtin_ctz(m),need_bridge=!(o->mask&(1u<<r));
      uint64_t gain=o->benefit+hits[r];
      uint64_t cost=(!o->cls&&(p->saved&~p->opened&(1u<<r)))?p->open_cost:0;
      if(need_bridge)cost+=x64ra_bridge_cost(p,o,r);
      if(cost>=gain||gain-cost<=best_gain||!x64ra_clear(p,id,r))continue;
      best_gain=gain-cost;best=(int)r;bridge=need_bridge;
    }
    if(best>=0){x64ra_color(p,id,best);o->bridge=(uint8_t)bridge;}
  }
  free(q);return 1;
}
static inline int x64ra_place_all(X64RaBank *p){
  return x64ra_place_range(p,1,1)&&x64ra_refine(p)&&x64ra_transport_refine(p)&&x64ra_fill_free(p);
}
