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
  /* Store an index, not a pointer. Adding later ranges can realloc seg.
   * Keep hot traversal fields packed at the front of the struct. */
  unsigned start,end,max_end,left,right,prio,obj,next,parent;
} X64RaSeg;
typedef struct {
  uint64_t benefit;               /* dynamic memory alternative, non-negative */
  uint64_t span;                  /* 64-bucket coarse occupancy footprint */
  unsigned first,origin,parent,aff,aff_w,price,split_allowed,degree,nseg; /* aff heads all incident copy events */
  unsigned fixed,fixed_w;
  uint16_t mask,bridge_mask;
  uint8_t cls,kind,evicted,bridge,vec_bytes,fp_gpr;
  int color,slot;
} X64RaObj;
typedef struct {unsigned peer,next,weight;} X64RaLink;
typedef struct {
  X64RaLink *fixed;unsigned nfixed,cfixed,chain_moves;
  X64RaLink *link; unsigned nlink,link_cap,open_count[16],pair_moves;
  X64RaObj *obj; X64RaSeg *seg;
  uint32_t (*prices)[16]; unsigned nprice,price_cap;
  unsigned n,ns,cap,seg_limit,tree[2][16];
  uint64_t occ[2][16];
  uint32_t bcnt[2][16][64];
  uint64_t *occ_fine; /* [2][16][fine_words], monotonic conservative bitmap */
  uint8_t occ_shift,occ_ready,fine_shift,fine_words,fine_exact,linear_sweeps;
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
enum { X64RA_FINE_MAX_WORDS = 32u, X64RA_EXACT_MAX_WORDS = 128u };
static inline uint64_t *x64ra_fine_row(X64RaBank *p,unsigned cls,unsigned r) {
  return p->occ_fine+(((size_t)cls*16u+r)*(size_t)p->fine_words);
}
static inline const uint64_t *x64ra_fine_row_c(const X64RaBank *p,unsigned cls,unsigned r) {
  return p->occ_fine+(((size_t)cls*16u+r)*(size_t)p->fine_words);
}
static inline void x64ra_fine_mark_seg(uint64_t *row,unsigned start,unsigned end,
                                       unsigned fsh,unsigned fmax) {
  unsigned b0=start>>fsh,b1=(end-1u)>>fsh;
  if(b0>fmax)b0=fmax;
  if(b1>fmax)b1=fmax;
  unsigned w0=b0>>6,w1=b1>>6;
  uint64_t lo_m=~UINT64_C(0)<<(b0&63u);
  uint64_t hi_m=((b1&63u)==63u)?~UINT64_C(0):((UINT64_C(1)<<((b1&63u)+1u))-1u);
  if(w0==w1){
    row[w0]|=(lo_m&hi_m);
  }else{
    row[w0]|=lo_m;
    for(unsigned w=w0+1u;w<w1;w++)row[w]=~UINT64_C(0);
    row[w1]|=hi_m;
  }
}
/* Exact rows are disjoint physical occupancy. Removing an interval may
 * clear its bits only in the uncompressed, exact-coordinate mode. */
static inline void x64ra_exact_unmark_seg(uint64_t *row,unsigned start,unsigned end) {
  unsigned b0=start>>6,b1=(end-1u)>>6;
  uint64_t lo=~UINT64_C(0)<<(start&63u);
  uint64_t hi=((end&63u)==0)?~UINT64_C(0):((UINT64_C(1)<<(end&63u))-1u);
  if(b0==b1)row[b0]&=~(lo&hi);
  else{
    row[b0]&=~lo;
    for(unsigned w=b0+1u;w<b1;w++)row[w]=0;
    row[b1]&=~hi;
  }
}
static inline int x64ra_fine_seg_free(const uint64_t *row,unsigned start,unsigned end,
                                      unsigned fsh,unsigned fmax) {
  unsigned b0=start>>fsh,b1=(end-1u)>>fsh;
  if(b0>fmax)b0=fmax;
  if(b1>fmax)b1=fmax;
  unsigned w0=b0>>6,w1=b1>>6;
  uint64_t lo_m=~UINT64_C(0)<<(b0&63u);
  uint64_t hi_m=((b1&63u)==63u)?~UINT64_C(0):((UINT64_C(1)<<((b1&63u)+1u))-1u);
  if(w0==w1)return (row[w0]&(lo_m&hi_m))==0;
  if(row[w0]&lo_m)return 0;
  for(unsigned w=w0+1u;w<w1;w++)if(row[w])return 0;
  return (row[w1]&hi_m)==0;
}
static inline uint64_t x64ra_bridge_cost(const X64RaBank *p,const X64RaObj *o,unsigned r) {
  return o->price?p->prices[o->price][r]:o->split_allowed;
}
enum { X64_RA_MAX_VICTIMS=32 };
static inline unsigned x64ra_hash(unsigned a) {
  a^=a>>16;a*=0x7feb352du;a^=a>>15;a*=0x846ca68bu;return a^(a>>16);
}
static inline int x64ra_seg(X64RaBank *p,unsigned id,unsigned start,unsigned end) {
  unsigned limit=p->seg_limit?p->seg_limit:262144u;
  if(!id||id>p->n||start>=end||p->ns>=limit)return 0;
  if(p->ns+1>=p->cap){
    unsigned cap=p->cap?p->cap*2u:256u;
    if(cap>limit+1u)cap=limit+1u;
    X64RaSeg *s=(X64RaSeg*)realloc(p->seg,(size_t)cap*sizeof *s);
    if(!s)return 0;
    p->seg=s;p->cap=cap;
  }
  unsigned k=++p->ns;
  p->seg[k]=(X64RaSeg){start,end,end,0,0,x64ra_hash(k),id,p->obj[id].first,0};
  p->obj[id].first=k;++p->obj[id].nseg;
  return 1;
}
/* Each physical tree holds disjoint intervals. Its maximum end is the end
 * of its rightmost node, so a join only updates nodes taken from the left
 * tree. Priorities and the resulting shape matter to the query budget. */
static inline unsigned x64ra_join(X64RaSeg *s,unsigned a,unsigned b) {
  if(!a||!b)return a?a:b;
  unsigned head,*cur=&head,up=0;
  while(a&&b){
    X64RaSeg *x=s+a,*y=s+b;
    if(x->prio>y->prio){
      x->max_end=y->max_end;
      x->parent=up;up=a;
      *cur=a;cur=&x->right;a=*cur;
    }else{
      y->parent=up;up=b;
      *cur=b;cur=&y->left;b=*cur;
    }
  }
  *cur=a?a:b;s[*cur].parent=up;
  return head;
}
/* Split at start. Only the right spine of the left half can lose
 * its old maximum. Stop before any untouched subtree. */
static inline void x64ra_split(X64RaSeg *s,unsigned k,unsigned u) {
  X64RaSeg *item=s+k;
  unsigned start=item->start,lp=k,rp=k;
  unsigned *left=&item->left,*right=&item->right;
  while(u){
    X64RaSeg *node=s+u;
    if(node->start<start){
      node->parent=lp;lp=u;
      *left=u;left=&node->right;u=*left;
    }else{
      node->parent=rp;rp=u;
      *right=u;right=&node->left;u=*right;
    }
  }
  *left=*right=0;
  if(lp!=k){
    unsigned hi=s[lp].end;
    for(u=item->left;u;){
      X64RaSeg *node=s+u;
      node->max_end=hi;u=node->right;
    }
  }
}
static inline unsigned x64ra_insert(X64RaSeg *s,unsigned root,unsigned k) {
  X64RaSeg *item=s+k;
  unsigned u=root,start=item->start,end=item->end,prio=item->prio,up=0;
  while(u){
    X64RaSeg *node=s+u;
    if(node->prio<prio)break;
    up=u;
    /* Disjoint intervals: going left cannot extend the maximum. */
    if(start<node->start)u=node->left;
    else{
      if(end>node->max_end)node->max_end=end;
      u=node->right;
    }
  }
  /* Do not take the address of the root local. All descended links
   * belong to the segment array; only the last parent needs updating. */
  if(up){
    X64RaSeg *parent=s+up;
    if(start<parent->start)parent->left=k;
    else parent->right=k;
  }else root=k;
  item->parent=up;
  item->max_end=end;
  if(u){
    unsigned hi=s[u].max_end;
    if(hi>end)item->max_end=hi;
    x64ra_split(s,k,u);
  }else item->left=item->right=0;
  return root;
}
static inline unsigned x64ra_erase(X64RaSeg *s,unsigned root,unsigned k) {
  /* The caller owns a colored segment. Its parent gives the incoming
   * link directly. When k has no right child, only consecutive right
   * edges above k can lose their maximum. */
  X64RaSeg *item=s+k;
  unsigned up=item->parent,right=item->right;
  unsigned rep=x64ra_join(s,item->left,right);
  if(rep)s[rep].parent=up;
  if(!up)return rep;
  X64RaSeg *node=s+up;
  if(node->left==k)node->left=rep;
  else{
    node->right=rep;
    if(!right){
      unsigned hi=rep?s[rep].max_end:node->end;
      do{
        node->max_end=hi;
        k=up;up=node->parent;
        if(!up)break;
        node=s+up;
      }while(node->right==k);
    }
  }
  return root;
}
typedef struct {
  unsigned *ids,cap,n;
  unsigned *seen,stamp;
  uint64_t cost;
} X64RaVictims;
static inline unsigned x64ra_clear_seg_hit(X64RaBank *p,unsigned r,unsigned lo,unsigned hi) {
  const X64RaSeg *seg=p->seg;
  uint64_t budget=p->budget;
  while(r){
    const X64RaSeg *s=seg+r;
    if(s->max_end<=lo){p->budget=budget;return 0;}
    if(!budget){p->budget=0;return UINT_MAX;}
    --budget;
    if(lo>=s->end)r=s->right;
    else if(hi<=s->start)r=s->left;
    else{p->budget=budget;return r;}
  }
  p->budget=budget;
  return 0;
}
static inline int x64ra_clear_seg(X64RaBank *p,unsigned r,unsigned lo,unsigned hi) {
  return x64ra_clear_seg_hit(p,r,lo,hi)==0;
}
static inline int x64ra_query(X64RaBank *p,unsigned r,unsigned lo,unsigned hi,
                            X64RaVictims *v,uint64_t limit) {
  /* Descend iteratively until the query straddles a segment. Only
   * straddling queries need to return here after visiting the left side.
   * Keep the original in-order victim list and one budget tick per node. */
  const X64RaSeg *seg=p->seg;
  uint64_t budget=p->budget;
  while(r){
    const X64RaSeg *s=seg+r;
    if(s->max_end<=lo){p->budget=budget;return 1;}
    if(!budget){p->budget=0;return 0;}
    --budget;
    if(lo>=s->end){r=s->right;continue;}
    if(hi<=s->start){r=s->left;continue;}
    if(lo<s->start && s->left){
      p->budget=budget;
      if(!x64ra_query(p,s->left,lo,hi,v,limit))return 0;
      budget=p->budget;
    }
    int fresh=1;
    if(v->seen){
      if(v->seen[s->obj]==v->stamp)fresh=0;
    }else{
      for(unsigned q=0;q<v->n;q++)if(v->ids[q]==s->obj){fresh=0;break;}
    }
    if(fresh){
      if(v->n>=v->cap || p->obj[s->obj].evicted>=2u){p->budget=budget;return 0;}
      if(v->seen)v->seen[s->obj]=v->stamp;
      v->ids[v->n++]=s->obj;
      v->cost+=p->obj[s->obj].benefit;
      if(v->n>1 && v->cost>=limit){p->budget=budget;return 0;}
    }
    if(hi<=s->end){p->budget=budget;return 1;}
    r=s->right;
  }
  p->budget=budget;
  return 1;
}
static inline void x64ra_color(X64RaBank *p,unsigned id,int r) {
  X64RaObj *o=p->obj+id;
  unsigned *tree=&p->tree[o->cls][r<0?o->color:r];
  X64RaSeg *seg=p->seg;
  unsigned root=*tree;
  /* Segment edits never change the bank's segment allocation or inspect
   * the tree root slot. Keep it in a value and dispatch only once. */
  if(r<0){
    for(unsigned k=o->first;k;k=seg[k].next)root=x64ra_erase(seg,root,k);
  }else{
    for(unsigned k=o->first;k;k=seg[k].next)root=x64ra_insert(seg,root,k);
  }
  *tree=root;
  if(p->occ_ready&&o->span){
    unsigned c=o->cls;
    if(r<0){
      unsigned old=(unsigned)o->color;
      uint32_t *cnt=p->bcnt[c][old];uint64_t mask=p->occ[c][old];
      for(uint64_t m=o->span;m;m&=m-1u){
        unsigned b=(unsigned)__builtin_ctzll(m);
        if(!--cnt[b])mask&=~(UINT64_C(1)<<b);
      }
      p->occ[c][old]=mask;
    }else{
      uint32_t *cnt=p->bcnt[c][r];uint64_t mask=p->occ[c][r];
      for(uint64_t m=o->span;m;m&=m-1u){
        unsigned b=(unsigned)__builtin_ctzll(m);
        if(!cnt[b]++)mask|=UINT64_C(1)<<b;
      }
      p->occ[c][r]=mask;
    }
  }
  if(r<0&&p->fine_exact&&p->occ_fine&&p->fine_words){
    uint64_t *frow=x64ra_fine_row(p,o->cls,(unsigned)o->color);
    for(unsigned k=o->first;k;k=seg[k].next)
      x64ra_exact_unmark_seg(frow,seg[k].start,seg[k].end);
  }
  if(r>=0&&p->occ_fine&&p->fine_words){
    uint64_t *frow=x64ra_fine_row(p,o->cls,(unsigned)r);
    unsigned fsh=p->fine_shift,fmax=(unsigned)p->fine_words*64u-1u;
    for(unsigned k=o->first;k;k=p->seg[k].next)
      x64ra_fine_mark_seg(frow,p->seg[k].start,p->seg[k].end,fsh,fmax);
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
static inline int x64ra_clear(X64RaBank *p,unsigned id,unsigned r){
  const X64RaObj *o=p->obj+id;
  uint64_t rocc=p->occ[o->cls][r];
  if(p->occ_ready&&!(o->span&rocc))return 1;
  unsigned root=p->tree[o->cls][r],sh=p->occ_shift;
  const uint64_t *frow=(p->occ_fine&&p->fine_words)?x64ra_fine_row_c(p,o->cls,r):NULL;
  unsigned fsh=p->fine_shift,fmax=frow?((unsigned)p->fine_words*64u-1u):0u;
  if(o->nseg==1u){
    const X64RaSeg *sg=p->seg+o->first;
    if(frow){
      if(x64ra_fine_seg_free(frow,sg->start,sg->end,fsh,fmax))return 1;
      if(p->fine_exact)return 0;
    }
    return x64ra_clear_seg(p,root,sg->start,sg->end);
  }
  for(unsigned k=o->first;k;k=p->seg[k].next){
    const X64RaSeg *sg=p->seg+k;
    if(p->occ_ready&&!(x64ra_seg_bits(sg->start,sg->end,sh)&rocc))continue;
    if(frow){
      if(x64ra_fine_seg_free(frow,sg->start,sg->end,fsh,fmax))continue;
      if(p->fine_exact)return 0;
    }
    if(!x64ra_clear_seg(p,root,sg->start,sg->end))return 0;
  }
  return 1;
}
/* Stay on the ordinary fast path only for tiny 1-3 segment pairs.
 * Probing resident segments via filtered queries avoids erasing and
 * reinserting both endpoints on every rejected refinement trial.
 * This threshold affects cost, never eligibility. */
static inline int x64ra_long_recolor(const X64RaBank *p,const X64RaObj *a,const X64RaObj *b){
  (void)p;
  return a->nseg+b->nseg>=4u;
}
/* Answer interference with a selected object still resident. only=0 ignores
 * the named object (temporarily omit it); only=1 tests that object's actual
 * intervals exclusively. Testing the live, disjoint physical tree preserves
 * holes, half-open endpoints and work limits without rebuilding long ranges. */
static inline int x64ra_clear_selected(X64RaBank *p,unsigned root,unsigned lo,
                                      unsigned hi,unsigned id,int only){
  const X64RaSeg *seg=p->seg;
  uint64_t budget=p->budget;
  while(root){
    const X64RaSeg *s=seg+root;
    if(s->max_end<=lo){p->budget=budget;return 1;}
    if(!budget){p->budget=0;return 0;}
    --budget;
    if(lo>=s->end){root=s->right;continue;}
    if(hi<=s->start){root=s->left;continue;}
    if((s->obj==id)==only){p->budget=budget;return 0;}
    if(lo<s->start && s->left){
      p->budget=budget;
      if(!x64ra_clear_selected(p,s->left,lo,hi,id,only))return 0;
      budget=p->budget;
    }
    if(hi<=s->end){p->budget=budget;return 1;}
    root=s->right;
  }
  p->budget=budget;
  return 1;
}
static inline int x64ra_clear_peer(X64RaBank *p,unsigned moving,unsigned reg,
                                  unsigned peer,int only){
  const X64RaObj *o=p->obj+moving;
  uint64_t footprint=only?p->obj[peer].span:p->occ[o->cls][reg];
  if(p->occ_ready&&!(o->span&footprint))return 1;
  unsigned root=p->tree[o->cls][reg];
  const uint64_t *frow=(!only&&p->occ_fine&&p->fine_words)?x64ra_fine_row_c(p,o->cls,reg):NULL;
  unsigned fsh=p->fine_shift,fmax=frow?((unsigned)p->fine_words*64u-1u):0u;
  if(o->nseg==1u){
    const X64RaSeg *s=p->seg+o->first;
    if(frow&&x64ra_fine_seg_free(frow,s->start,s->end,fsh,fmax))return 1;
    return x64ra_clear_selected(p,root,s->start,s->end,peer,only);
  }
  unsigned sh=p->occ_shift;
  for(unsigned k=o->first;k;k=p->seg[k].next){
    const X64RaSeg *s=p->seg+k;
    if(p->occ_ready&&!(x64ra_seg_bits(s->start,s->end,sh)&footprint))continue;
    if(frow&&x64ra_fine_seg_free(frow,s->start,s->end,fsh,fmax))continue;
    if(!x64ra_clear_selected(p,root,s->start,s->end,peer,only))return 0;
  }
  return 1;
}
/* One-hop recoloring classifies a clash with an alternative as a move,
 * not a full spill. No recursive eviction. The old and replacement masks
 * include their own call-bridge costs and callee-open costs. Sets
 * *all_occupied=1 iff every legal alternative was physically occupied
 * (never skipped due to price), so callers can memoize until an eviction. */
static inline int x64ra_rehome_ex(X64RaBank *p,unsigned id,unsigned avoid,
                                 uint64_t *price,unsigned *bridge,const uint64_t hits[16],
                                 int *all_occupied) {
  X64RaObj *o=p->obj+id; int prior=o->color,pick=-1;
  int blocked_by_price=0;
  unsigned all_m=(o->mask|o->bridge_mask)&~(1u<<avoid);
  unsigned saved=o->cls?0u:p->saved;
  uint64_t debit=hits[prior],refund=o->bridge?x64ra_bridge_cost(p,o,(unsigned)prior):0;
  for(unsigned t=0;t<2;t++)for(unsigned m=all_m&(t?saved:~saved);m;m&=m-1u){
    unsigned r=__builtin_ctz(m),split=!(o->mask&(1u<<r));
    uint64_t cost=split?x64ra_bridge_cost(p,o,r):0;
    if(saved&~p->opened&(1u<<r))cost+=p->open_cost;
    cost+=debit;uint64_t credit=hits[r];cost=cost>credit?cost-credit:0;
    cost=cost>refund?cost-refund:0;
    if(cost>=*price){blocked_by_price=1;continue;}
    if(!x64ra_clear(p,id,r))continue;
    pick=(int)r;*price=cost;*bridge=split;if(!cost){if(all_occupied)*all_occupied=0;return pick;}
  }
  if(all_occupied)*all_occupied=(pick<0&&!blocked_by_price&&p->budget>0);
  return pick;
}
static inline int x64ra_rehome(X64RaBank *p,unsigned id,unsigned avoid,
                              uint64_t *price,unsigned *bridge,const uint64_t hits[16]) {
  return x64ra_rehome_ex(p,id,avoid,price,bridge,hits,NULL);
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
  if(denom>10240ull)denom=10240ull;
  uint64_t prio=(o->benefit<=(UINT64_MAX>>10))?((o->benefit<<10)/denom):(o->benefit/denom);
  return prio?prio:1ull;
}
static inline int x64ra_place_range_mode(X64RaBank *p,unsigned first,int exchange,int linear) {
  unsigned max_end=1u;
  if(first==1||!p->occ_ready){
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
          uint32_t *cnt=p->bcnt[o->cls][o->color];uint64_t mask=p->occ[o->cls][o->color];
          for(uint64_t m=sp;m;m&=m-1u){unsigned b=(unsigned)__builtin_ctzll(m);if(!cnt[b]++)mask|=UINT64_C(1)<<b;}
          p->occ[o->cls][o->color]=mask;
        }
      }
    }
    /* Set up L1-resident monotonic fine occupancy bitmap once on first==1. */
    if(first==1 && p->fine_exact && p->occ_fine){
      /* Exact mode owns a zeroed row for every physical register and class.
       * No shift, and end-exclusive coordinates fit the allocated words. */
      memset(p->occ_fine,0,(size_t)2u*16u*p->fine_words*sizeof(uint64_t));
      p->fine_shift=0;
    }else if(first==1 && p->occ_shift>0 && p->occ_fine){
      unsigned fw=4u;
      while(fw<X64RA_FINE_MAX_WORDS && max_end>fw*64u)fw<<=1;
      unsigned fsh=0,fbits=fw*64u;
      while((max_end>>fsh)>=fbits)++fsh;
      p->fine_words=(uint8_t)fw;p->fine_shift=(uint8_t)fsh;
      memset(p->occ_fine,0,(size_t)2u*16u*fw*sizeof(uint64_t));
    }
  }
  unsigned span_n=(first<=p->n)?(p->n-first+1u):0u;
  if(!span_n)return 1;
  X64RaPriority q_stk[32];
  X64RaPriority *q=(span_n<=32u)?q_stk:malloc((size_t)span_n*sizeof *q);
  unsigned *vids=NULL,*best_ids=NULL,*vseen=NULL,*unrehome=NULL,vstamp=0;
  int use_vseen=(exchange && span_n>4u);
  size_t need_u=(size_t)(p->n+1u)*(use_vseen?2u:0u);
  unsigned *vbuf_m=exchange&&!linear?malloc(2ull*(p->n+1u)*sizeof *vbuf_m):NULL;
  unsigned *vbuf_z=need_u&&!linear?calloc(need_u,sizeof *vbuf_z):NULL;
  if(!q||(!linear&&exchange&&!vbuf_m)||(!linear&&need_u&&!vbuf_z)){
    if(q!=q_stk)free(q);free(vbuf_m);free(vbuf_z);return 0;
  }
  if(vbuf_m){vids=vbuf_m;best_ids=vbuf_m+(p->n+1u);}
  if(vbuf_z){vseen=vbuf_z;unrehome=vbuf_z+(p->n+1u);}
  unsigned n=0,sh=p->occ_shift;
  int use_fine=(p->occ_fine!=NULL && p->fine_words!=0);
  unsigned fsh=p->fine_shift,fmax=use_fine?((unsigned)p->fine_words*64u-1u):0u;
  for(unsigned id=first;id<=p->n;id++){
    X64RaObj *o=p->obj+id;o->color=o->slot=-1;
    uint64_t sp=0;unsigned start=UINT_MAX;
    for(unsigned k=o->first;k;k=p->seg[k].next){
      sp|=x64ra_seg_bits(p->seg[k].start,p->seg[k].end,sh);
      if(linear&&p->seg[k].start<start)start=p->seg[k].start;
    }
    o->span=sp;
    if(o->first&&o->benefit){
      uint64_t density=x64ra_density(p,id);
      uint64_t key=linear?(((uint64_t)(UINT_MAX-start)<<32)|
          (density>UINT_MAX?UINT_MAX:density)):density;
      q[n++]=(X64RaPriority){key,id};
    }
  }
  x64ra_sort_prio(q,n);
  unsigned max_pass=exchange?2u:1u;
  for(unsigned pass=0;pass<max_pass && p->budget;pass++){
    int no_evict=(!exchange||(linear?pass==0u:pass!=0u));
    if(linear){
      ++p->linear_sweeps;
      if(!no_evict){
        vbuf_m=malloc(2ull*(p->n+1u)*sizeof *vbuf_m);
        if(need_u)vbuf_z=calloc(need_u,sizeof *vbuf_z);
        if(!vbuf_m||(need_u&&!vbuf_z)){
          free(vbuf_m);free(vbuf_z);if(q!=q_stk)free(q);
          return 0;
        }
        vids=vbuf_m;best_ids=vbuf_m+(p->n+1u);
        if(vbuf_z){vseen=vbuf_z;unrehome=vbuf_z+(p->n+1u);}
        /* Subsequent bounded weighted repair uses the existing priority and
         * exact eviction/rehome pricing, but only unplaced actors bid. */
        for(unsigned j=0;j<n;j++)q[j].benefit=x64ra_density(p,q[j].id);
        x64ra_sort_prio(q,n);
      }
    }
    unsigned placed=0,unplaced=0;
    for(unsigned i=0;i<n&&p->budget;i++){
    unsigned id=q[i].id;X64RaObj *o=p->obj+id;
    if(o->color>=0)continue;
    int best=-1,alt=-1;unsigned bridge=0,alt_bridge=0,best_nv=0;uint64_t best_gain=0,best_cost=0;
    uint64_t hits[16]={0};if(o->fixed||o->aff)x64ra_scores(p,id,hits);
    /* Try caller-saved registers before callee-saved registers so
     * non-call-crossing values leave preserved registers free. */
    unsigned all_m=o->mask|o->bridge_mask;
    unsigned tiers[2]={o->cls?all_m:(all_m&~p->saved),o->cls?0u:(all_m&p->saved)};
    int single_seg=(o->nseg==1u);
    int no_hits=(!o->fixed&&!o->aff);
    unsigned fw0=0,fw1=0;uint64_t flm=0,fhm=0;
    if(use_fine && single_seg){
      const X64RaSeg *sg=p->seg+o->first;
      unsigned b0=sg->start>>fsh,b1=(sg->end-1u)>>fsh;
      if(b0>fmax)b0=fmax;
      if(b1>fmax)b1=fmax;
      fw0=b0>>6;fw1=b1>>6;
      flm=~UINT64_C(0)<<(b0&63u);
      fhm=((b1&63u)==63u)?~UINT64_C(0):((UINT64_C(1)<<((b1&63u)+1u))-1u);
      if(fw0==fw1)flm&=fhm;
    }
    /* Single-pass register scan in strict tier/reg order, preserving exact
     * placement/rehome tie-breaking while accelerating free-register checks
     * via O(1) coarse/fine occupancy bitmaps and skipping redundant scans
     * once the maximum achievable gain is reached. */
    for(unsigned tier=0;tier<2;tier++)for(unsigned m=tiers[tier];m&&p->budget;m&=m-1u) {
      unsigned r=__builtin_ctz(m);
      unsigned need_bridge=!(o->mask&(1u<<r));
      uint64_t gain=o->benefit+hits[r];
      uint64_t cost=(!o->cls && (p->saved&~p->opened&(1u<<r)))?p->open_cost:0;
      if(need_bridge)cost+=x64ra_bridge_cost(p,o,r);
      if(cost>=gain||gain-cost<=best_gain)continue;
      uint64_t rocc=p->occ[o->cls][r];
      int is_free=!(o->span&rocc);
      const uint64_t *frow=use_fine?x64ra_fine_row_c(p,o->cls,r):NULL;
      if(!is_free && frow){
        if(single_seg){
          if(fw0==fw1)is_free=(frow[fw0]&flm)==0;
          else{
            is_free=!(frow[fw0]&flm)&&!(frow[fw1]&fhm);
            for(unsigned w=fw0+1u;is_free&&w<fw1;w++)if(frow[w])is_free=0;
          }
        }else if(o->nseg<=8u||p->fine_exact){
          is_free=1;
          for(unsigned k=o->first;k;k=p->seg[k].next){
            const X64RaSeg *sg=p->seg+k;
            if(!x64ra_fine_seg_free(frow,sg->start,sg->end,fsh,fmax)){is_free=0;break;}
          }
        }
      }
      if(is_free){
        best_gain=gain-cost;best=(int)r;best_nv=0;bridge=need_bridge;alt=-1;alt_bridge=0;best_cost=cost;
        if(no_hits && best_gain==o->benefit)goto place_commit;
        continue;
      }
      if(no_evict){
        if(p->fine_exact&&frow)continue; /* exact occupied row */
        int ok=1;
        if(single_seg){
          const X64RaSeg *sg=p->seg+o->first;
          ok=x64ra_clear_seg(p,p->tree[o->cls][r],sg->start,sg->end);
        }else for(unsigned k=o->first;k&&ok;k=p->seg[k].next){
          const X64RaSeg *sg=p->seg+k;
          if(!(x64ra_seg_bits(sg->start,sg->end,sh)&rocc))continue;
          if(frow&&x64ra_fine_seg_free(frow,sg->start,sg->end,fsh,fmax))continue;
          ok=x64ra_clear_seg(p,p->tree[o->cls][r],sg->start,sg->end);
        }
        if(!ok)continue;
        best_gain=gain-cost;best=(int)r;best_nv=0;bridge=need_bridge;alt=-1;alt_bridge=0;best_cost=cost;
        if(no_hits && best_gain==o->benefit)goto place_commit;
        continue;
      }
      if(vseen){
        if(++vstamp==0){memset(vseen,0,(size_t)(p->n+1u)*sizeof *vseen);vstamp=1;}
      }
      X64RaVictims v={.ids=vids,.cap=p->n+1u,.seen=vseen,.stamp=vstamp};
      int ok=1;
      if(single_seg){
        const X64RaSeg *sg=p->seg+o->first;
        ok=x64ra_query(p,p->tree[o->cls][r],sg->start,sg->end,&v,gain-cost-best_gain);
      }else for(unsigned k=o->first;k&&ok;k=p->seg[k].next){
        const X64RaSeg *sg=p->seg+k;
        if(!(x64ra_seg_bits(sg->start,sg->end,sh)&rocc))continue;
        if(frow&&x64ra_fine_seg_free(frow,sg->start,sg->end,fsh,fmax))continue;
        ok=x64ra_query(p,p->tree[o->cls][r],sg->start,sg->end,
                      &v,gain-cost-best_gain);
      }
      if(!ok)continue;
      /* A victim cannot continue to pay the actor's affinity at a color
       * it vacates. Preserve its other real matches when costing a spill. */
      int rehome=-1;unsigned rebridge=0;
      for(unsigned j=0;j<v.n;j++){
        unsigned peer=v.ids[j];
        const X64RaObj *po=p->obj+peer;
        uint64_t vh[16]={0};
        if(po->fixed||po->aff)x64ra_scores(p,peer,vh);
        if(o->aff&&po->aff)gain-=x64ra_pair_weight(p,id,peer);
        uint64_t refund=po->bridge?x64ra_bridge_cost(p,po,r):0;
        v.cost+=vh[r];if(refund<v.cost)v.cost-=refund;else v.cost=0;
        /* No color changes between pricing and rehoming the sole victim. */
        if(v.n==1 && p->budget){
          uint64_t afford=gain>cost+best_gain?gain-cost-best_gain:0;
          uint64_t cap=v.cost<afford?v.cost:afford;
          unsigned ex_tag=(unsigned)(p->exchanges+1u);
          if(cap && (!unrehome || unrehome[peer]!=ex_tag)){
            int all_occ=0;
            rehome=x64ra_rehome_ex(p,peer,r,&cap,&rebridge,vh,&all_occ);
            if(rehome>=0)v.cost=cap;
            else if(all_occ && unrehome)unrehome[peer]=ex_tag;
          }
        }
      }
      if(cost+v.cost>=gain)continue;
      gain-=cost+v.cost;
      if(gain>best_gain){best_gain=gain;best=(int)r;best_nv=v.n;
        if(v.n)memcpy(best_ids,v.ids,(size_t)v.n*sizeof *best_ids);
        bridge=need_bridge;alt=rehome;alt_bridge=rebridge;best_cost=cost+v.cost;
        if(no_hits && best_gain==o->benefit)goto place_commit;}
    }
    place_commit:
    if(p->trace>1)fprintf(stderr,"ssa-bid id=%u class=%u weight=%llu legal=%x bridges=%x pick=%d gain=%llu opportunity=%llu conflicts=%u alt=%d remaining=%llu\n",
       id,o->cls,(unsigned long long)o->benefit,o->mask,o->bridge_mask,best,
       (unsigned long long)best_gain,(unsigned long long)best_cost,best_nv,alt,(unsigned long long)p->budget);
    if(best<0){if(!linear||all_m)++unplaced;continue;}
    for(unsigned k=0;k<best_nv;k++){
      unsigned u=best_ids[k];x64ra_color(p,u,-1);++p->obj[u].evicted;p->exchanges++;
      if(alt>=0){x64ra_color(p,u,alt);p->obj[u].bridge=(uint8_t)alt_bridge;p->relocations++;}
      else ++unplaced;
    }
    x64ra_color(p,id,best);o->bridge=(uint8_t)bridge;++placed;
  }
    if(linear&&p->trace>1)
      fprintf(stderr,"ssa-leaf-linear sweep=%u placed=%u unplaced=%u budget=%llu\n",
              p->linear_sweeps,placed,unplaced,(unsigned long long)p->budget);
    if(!placed||!unplaced)break;
  }
  free(vbuf_z);free(vbuf_m);if(q!=q_stk)free(q);
  return 1;
}

static inline int x64ra_place_range(X64RaBank *p,unsigned first,int exchange) {
  return x64ra_place_range_mode(p,first,exchange,0);
}

/* A strictly positive two-endpoint recolor can satisfy a copy where neither
 * endpoint individually has incentive to choose an empty third register.
 * Exact pair occupancy (including inter-endpoint interference) is queried
 * on the physical trees, not a speculative virtual union. */
static inline int64_t x64ra_return(const X64RaBank *p,unsigned id,int r,const uint64_t h[16]){
  const X64RaObj *o=p->obj+id;if(r<0)return 0;
  return (int64_t)o->benefit+(int64_t)h[r]-(int64_t)((o->mask&(1u<<r))?0:x64ra_bridge_cost(p,o,r));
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
    /* The trial physical insertion of a many-block endpoint is expensive even
     * when the move loses. If one endpoint is already resident, its existing
     * tree proves pair interference; use filtered queries only where a
     * resident would otherwise have to be removed. Commit only the winner. */
    if(x64ra_long_recolor(p,x,y) && (ra>=0||rb>=0)){
      int choice=-1;
      for(unsigned m=cand_mask;m&&p->budget;m&=m-1u){
        unsigned r=__builtin_ctz(m);
        int64_t val=x64ra_return(p,a,r,hx)+x64ra_return(p,b,r,hy)+(int64_t)w;
        if(!x->cls&&(p->saved&~opened_after&(1u<<r)))val-=p->open_cost;
        if(val<=threshold)continue;
        if(ra==(int)r){if(!x64ra_clear_peer(p,b,r,a,0))continue;}
        else if(rb==(int)r){if(!x64ra_clear_peer(p,a,r,b,0))continue;}
        else if(!x64ra_clear(p,a,r)||!x64ra_clear(p,b,r))continue;
        if(choice<0){
          int disjoint=(ra>=0&&(rb<0||y->nseg<=x->nseg))?
            x64ra_clear_peer(p,b,(unsigned)ra,a,1):x64ra_clear_peer(p,a,(unsigned)rb,b,1);
          if(!disjoint)break;
        }
        choice=(int)r;threshold=val;
      }
      if(choice>=0){
        if(ra>=0&&ra!=choice)x64ra_color(p,a,-1);
        if(rb>=0&&rb!=choice)x64ra_color(p,b,-1);
        if(ra!=choice)x64ra_color(p,a,choice);
        if(rb!=choice)x64ra_color(p,b,choice);
        x->bridge=!(x->mask&(1u<<choice));y->bridge=!(y->mask&(1u<<choice));++p->pair_moves;
      }
      continue;
    }
    /* Leave each endpoint in its own tree until a probe needs that
     * register. Other registers see exactly the same occupancy, and
     * opened_after already prices the hypothetical removals. */
    int choice=-1,ab_disjoint=-1;
    for(unsigned m=cand_mask;m&&p->budget;m&=m-1u){
      unsigned r=__builtin_ctz(m);
      int64_t val=x64ra_return(p,a,r,hx)+x64ra_return(p,b,r,hy)+(int64_t)w;
      if(!x->cls&&(p->saved&~opened_after&(1u<<r)))val-=p->open_cost;
      if(val<=threshold)continue;
      if(x->color==(int)r)x64ra_color(p,a,-1);
      if(y->color==(int)r)x64ra_color(p,b,-1);
      if(!x64ra_clear(p,a,r)||!x64ra_clear(p,b,r))continue;
      if(ab_disjoint<0){
        if(x->color>=0)x64ra_color(p,a,-1);
        x64ra_color(p,a,r);ab_disjoint=x64ra_clear(p,b,r);x64ra_color(p,a,-1);
      }
      if(!ab_disjoint)break;
      choice=(int)r;threshold=val;
    }
    if(choice>=0){ra=rb=choice;++p->pair_moves;
      x->bridge=!(x->mask&(1u<<ra));y->bridge=!(y->mask&(1u<<rb));}
    if(y->color>=0&&y->color!=rb)x64ra_color(p,b,-1);
    if(ra>=0&&x->color<0)x64ra_color(p,a,ra);
    if(rb>=0&&y->color<0)x64ra_color(p,b,rb);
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
  if(x64ra_long_recolor(p,a,b)){
    /* v proved that b is the sole clash at target. Price the exchange with
     * both endpoints absent, without disturbing either occupancy tree. */
    uint64_t ah[16]={0},bh[16]={0},w=x64ra_pair_weight(p,id,peer);
    x64ra_scores(p,id,ah);x64ra_scores(p,peer,bh);ah[target]-=w;bh[old]-=w;
    unsigned closed=0;
    if(!a->cls){
      if((p->saved&(1u<<old))&&p->open_count[old]==1u)closed|=1u<<old;
      if((p->saved&(1u<<target))&&p->open_count[target]==1u)closed|=1u<<target;
    }
    unsigned unpaid=(a->cls?0u:p->saved)&~(p->opened&~closed);
    int64_t prior=x64ra_return(p,id,old,ah)+x64ra_return(p,peer,(int)target,bh)
      -(int64_t)__builtin_popcount(closed)*p->open_cost;
    int64_t actor=x64ra_return(p,id,(int)target,ah)-((unpaid&(1u<<target))?(int64_t)p->open_cost:0);
    int pick=-1;
    for(unsigned m=(b->mask|b->bridge_mask)&~(1u<<target);m&&p->budget;m&=m-1u){
      unsigned r=__builtin_ctz(m);
      int64_t val=actor+x64ra_return(p,peer,(int)r,bh)-((unpaid&(1u<<r))?(int64_t)p->open_cost:0);
      if(val>prior && (r==(unsigned)old?x64ra_clear_peer(p,peer,r,id,0):x64ra_clear(p,peer,r))){
        pick=(int)r;prior=val;
      }
    }
    if(pick>=0){
      x64ra_color(p,id,-1);x64ra_color(p,peer,-1);
      x64ra_color(p,id,(int)target);x64ra_color(p,peer,pick);
      a->bridge=!(a->mask&(1u<<target));b->bridge=!(b->mask&(1u<<pick));++p->chain_moves;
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
    /* The peer only probes other registers. Charge a new save here
     * without inserting and immediately removing the actor at target. */
    int64_t actor=x64ra_return(p,id,(int)target,ah)-
      (int64_t)(!a->cls&&(p->saved&(1u<<target))&&p->open_count[target]==0u)*p->open_cost;
    for(unsigned m=(b->mask|b->bridge_mask)&~(1u<<target);m&&p->budget;m&=m-1u){
      unsigned r=__builtin_ctz(m);
      int64_t val=actor+x64ra_return(p,peer,(int)r,bh);
      if(!b->cls&&(p->saved&~p->opened&(1u<<r)))val-=p->open_cost;
      if(val>prior&&x64ra_clear(p,peer,r)){pick=(int)r;prior=val;accept=1;}
    }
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
/* Group-open unopened callee-saved GPRs when multiple disjoint spilled or
 * call-bridged objects (or a true spill in a function that already opens a
 * callee-saved register) jointly amortize the save/restore cost. */
static inline int x64ra_objs_disjoint_trial(const X64RaBank *p,unsigned a,unsigned b,
                                            uint64_t *budget){
  const X64RaObj *oa=p->obj+a,*ob=p->obj+b;
  if(p->occ_ready&&!(oa->span&ob->span))return 1;
  for(unsigned ka=oa->first;ka;ka=p->seg[ka].next){
    unsigned as=p->seg[ka].start,ae=p->seg[ka].end;
    for(unsigned kb=ob->first;kb;kb=p->seg[kb].next){
      if(!*budget)return 0;
      --(*budget);
      if(as<p->seg[kb].end&&p->seg[kb].start<ae)return 0;
    }
  }
  return 1;
}
static inline int x64ra_group_open(X64RaBank *p){
  unsigned unopened=p->saved&~p->opened;
  if(!unopened||!p->budget)return 1;
  unsigned n=0;
  for(unsigned id=1;id<=p->n;id++){
    const X64RaObj *o=p->obj+id;
    if(o->cls||!o->first||!o->benefit||!(o->mask&unopened))continue;
    if(o->color<0||o->bridge)++n;
  }
  if(!n)return 1;
  X64RaPriority *q=malloc((size_t)n*sizeof *q);
  unsigned *picked=malloc((size_t)n*sizeof *picked);
  if(!q||!picked){free(q);free(picked);return 0;}
  unsigned m_cnt=0;
  for(unsigned id=1;id<=p->n;id++){
    const X64RaObj *o=p->obj+id;
    if(o->cls||!o->first||!o->benefit||!(o->mask&unopened))continue;
    if(o->color<0){
      q[m_cnt++]=(X64RaPriority){o->benefit,id};
    }else if(o->bridge){
      uint64_t bc=x64ra_bridge_cost(p,o,(unsigned)o->color);
      if(bc)q[m_cnt++]=(X64RaPriority){bc,id};
    }
  }
  if(!m_cnt){free(q);free(picked);return 1;}
  x64ra_sort_prio(q,m_cnt);
  if(m_cnt>256u)m_cnt=256u;
  uint64_t work=8192u;
  unsigned *peers=malloc((size_t)(m_cnt+16u)*sizeof *peers);
  if(!peers){free(picked);free(q);return 0;}
  for(unsigned um=unopened;um&&p->budget&&work;um&=um-1u){
    unsigned r=__builtin_ctz(um);
    if(p->tree[0][r])continue;
    uint64_t total_gain=0,trial_occ=0;
    unsigned np=0,npeers=0;
    int has_spill=0;
    for(unsigned i=0;i<m_cnt&&work;i++){
      unsigned id=q[i].id;
      X64RaObj *o=p->obj+id;
      if(o->color>=0&&!o->bridge)continue;
      if(!(o->mask&(1u<<r)))continue;
      int ok=1;
      if(!p->occ_ready||(o->span&trial_occ)){
        for(unsigned j=0;j<np;j++){
          if(!x64ra_objs_disjoint_trial(p,id,picked[j],&work)){ok=0;break;}
        }
        for(unsigned j=0;ok&&j<npeers;j++){
          if(!x64ra_objs_disjoint_trial(p,id,peers[j],&work)){ok=0;break;}
        }
      }
      if(!ok)continue;
      uint64_t hits[16]={0};
      if(o->fixed||o->aff)x64ra_scores(p,id,hits);
      uint64_t g;
      unsigned peer_mark=npeers;
      if(o->color<0){
        g=o->benefit+hits[r];
      }else{
        unsigned old_c=(unsigned)o->color;
        uint64_t bc=x64ra_bridge_cost(p,o,old_c);
        uint64_t old_h=hits[old_c];
        /* Refund affinity to unbridged peers at old_c that can move cleanly
         * into r alongside this bridged object (e.g. post-merge phi web). */
        uint64_t refund=0;
        for(unsigned lk=o->aff;lk;lk=p->link[lk].next){
          unsigned peer=p->link[lk].peer;
          const X64RaObj *po=p->obj+peer;
          if(po->cls||po->color!=(int)old_c||po->bridge||!(po->mask&(1u<<r)))continue;
          int already=0;
          for(unsigned j=0;j<npeers;j++)if(peers[j]==peer){already=1;break;}
          if(already){refund+=p->link[lk].weight;continue;}
          if(npeers>=m_cnt+16u)continue;
          int pok=x64ra_objs_disjoint_trial(p,peer,id,&work);
          for(unsigned j=0;pok&&j<np;j++)
            if(!x64ra_objs_disjoint_trial(p,peer,picked[j],&work))pok=0;
          for(unsigned j=0;pok&&j<npeers;j++)
            if(!x64ra_objs_disjoint_trial(p,peer,peers[j],&work))pok=0;
          if(!pok)continue;
          uint64_t ph[16]={0};
          if(po->fixed||po->aff)x64ra_scores(p,peer,ph);
          /* Peer's external fixed/aff loss at old_c (excluding its edge to id)
           * must be <= the edge weight we keep by moving peer with id. */
          uint64_t ext_loss=ph[old_c]>p->link[lk].weight?ph[old_c]-p->link[lk].weight:0;
          if(ext_loss<=ph[r]+p->link[lk].weight){
            peers[npeers++]=peer;
            refund+=p->link[lk].weight;
            if(ext_loss>ph[r])old_h+=ext_loss-ph[r];
          }
        }
        old_h=old_h>refund?old_h-refund:0;
        if(bc+hits[r]<=old_h){npeers=peer_mark;continue;}
        g=bc+hits[r]-old_h;
      }
      if(!g){npeers=peer_mark;continue;}
      picked[np++]=id;
      trial_occ|=o->span;
      for(unsigned j=peer_mark;j<npeers;j++)trial_occ|=p->obj[peers[j]].span;
      total_gain+=g;
      if(o->color<0)has_spill=1;
    }
    uint64_t thresh=p->open_cost;
    if(p->opened)thresh=has_spill?((p->open_cost*3u)>>3):(p->open_cost>>1);
    if(np&&total_gain>thresh){
      for(unsigned j=0;j<np;j++){
        unsigned id=picked[j];X64RaObj *o=p->obj+id;
        if(o->color>=0)x64ra_color(p,id,-1);
        x64ra_color(p,id,(int)r);
        o->bridge=0;
      }
      for(unsigned j=0;j<npeers;j++){
        unsigned peer=peers[j];X64RaObj *po=p->obj+peer;
        if(po->color>=0)x64ra_color(p,peer,-1);
        x64ra_color(p,peer,(int)r);
        po->bridge=0;
      }
    }
  }
  free(peers);free(picked);free(q);return 1;
}
static inline int x64ra_place_all(X64RaBank *p){
  uint64_t fine_buf[2u*16u*X64RA_FINE_MAX_WORDS];
  int owns_fine=(p->occ_fine==NULL);
  if(owns_fine){p->occ_fine=fine_buf;p->fine_words=0;p->fine_exact=0;}
  int ok=x64ra_place_range(p,1,1)&&x64ra_refine(p)&&x64ra_transport_refine(p)&&x64ra_group_open(p)&&x64ra_fill_free(p);
  if(owns_fine){p->occ_fine=NULL;p->fine_words=0;}
  return ok;
}

/* Independent post-color legality, no query of the placement index. */
typedef struct {unsigned bank,start,end;} X64RaColorCheck;
#define X64RA_COLOR_CHECK_LESS(a,b) ((a).bank!=(b).bank?(a).bank<(b).bank:(a).start<(b).start)
AIR_DEFINE_SORT(x64ra_sort_color_check,X64RaColorCheck,X64RA_COLOR_CHECK_LESS)
static inline int x64ra_check_colors(const X64RaBank *p) {
  X64RaColorCheck *q=malloc((size_t)(p->ns?p->ns:1u)*sizeof *q);
  if(!q)return 0;
  unsigned n=0;
  for(unsigned k=1;k<=p->ns;k++){
    const X64RaSeg *s=p->seg+k;
    if(!s->obj||s->obj>p->n){free(q);return 0;}
    const X64RaObj *o=p->obj+s->obj;
    if(o->color<0)continue;
    if(o->cls>1||o->color>=16||s->start>=s->end||
       !((o->bridge?o->bridge_mask:o->mask)&(1u<<o->color))){free(q);return 0;}
    q[n++]=(X64RaColorCheck){16u*o->cls+(unsigned)o->color,s->start,s->end};
  }
  x64ra_sort_color_check(q,n);
  for(unsigned i=1;i<n;i++)if(q[i-1].bank==q[i].bank&&q[i-1].end>q[i].start){
    free(q);return 0;
  }
  free(q);return 1;
}

/* A cheap quality gate counts candidate spills and whether they could use an
 * unopened save. These are profitability hints, never legal-color proofs. */
static inline unsigned x64ra_linear_spills(const X64RaBank *p,int *want_save){
  unsigned n=0;*want_save=0;
  for(unsigned i=1;i<=p->n;i++){
    const X64RaObj *o=p->obj+i;
    if(!o->first||!o->benefit||o->color>=0||!(o->mask|o->bridge_mask))continue;
    ++n;if(!o->cls&&(o->mask&p->saved&~p->opened))*want_save=1;
  }
  return n;
}
static inline int x64ra_linear_misses(const X64RaBank *p){
  for(unsigned j=1;j<=p->nlink;j+=2){
    const X64RaObj *a=p->obj+p->link[j].peer,*b=p->obj+p->link[j+1].peer;
    if(a->first&&b->first&&((a->mask|a->bridge_mask)&(b->mask|b->bridge_mask))&&
       (a->color<0||a->color!=b->color))return 1;
  }
  for(unsigned i=1;i<=p->n;i++){
    const X64RaObj *o=p->obj+i;
    for(unsigned k=o->fixed;k;k=p->fixed[k].next)
      if(o->first&&(o->mask|o->bridge_mask)&(1u<<p->fixed[k].peer))
        if(o->color!=(int)p->fixed[k].peer)return 1;
  }
  return 0;
}

/* At most four existing-data placement/refinement stages. Initial true
 * start-order segmented scan, weighted repair only under spill pressure,
 * optional save-opening/fill and bounded affinity repair. No second SSA or
 * virtual interference graph. Large banks use existing sparse trees when
 * exact-coordinate occupancy does not fit the bounded bitmap. */
static inline int x64ra_place_all_leaf_linear_mode(X64RaBank *p,int cheap){
  uint64_t fine_buf[2u*16u*X64RA_FINE_MAX_WORDS];
  uint64_t *heap=NULL;
  if(p->occ_fine||p->occ_ready)return 0; /* must start with the actual fresh bank */
  p->occ_fine=fine_buf;p->fine_words=0;p->fine_exact=0;p->linear_sweeps=0;
  unsigned max_end=1u;
  for(unsigned k=1;k<=p->ns;k++)if(p->seg[k].end>max_end)max_end=p->seg[k].end;
  if(max_end<=X64RA_EXACT_MAX_WORDS*64u){
    unsigned words=(max_end+63u)/64u;
    if(words>X64RA_FINE_MAX_WORDS)heap=malloc((size_t)2u*16u*words*sizeof *heap);
    if(words<=X64RA_FINE_MAX_WORDS||heap){
      if(heap)p->occ_fine=heap;
      p->fine_exact=1;p->fine_words=(uint8_t)words;
    }
  }
  /* Bound placement work even on expensive leaves. Later native verification,
   * bridge/home/phi proofs and region allocation are unmodified. */
  uint64_t cap=(cheap?24ull:128ull)*((uint64_t)p->ns+p->n+32u);
  if(p->budget>cap)p->budget=cap;
  int ok=x64ra_place_range_mode(p,1,!cheap,1),save=0;
  unsigned spills=ok?x64ra_linear_spills(p,&save):0;
  if(ok&&spills&&(!cheap||save)&&p->linear_sweeps<3u&&p->budget){
    ++p->linear_sweeps;
    ok=save?x64ra_group_open(p):x64ra_fill_free(p);
    spills=ok?x64ra_linear_spills(p,&save):0;
  }
  /* In the no-pressure case a feasible affinity miss can profit from the
   * pair pass before transport. Under pressure keep the fourth pass for
   * exact weighted transport, not another whole auction. */
  if(ok&&!cheap&&!spills&&p->nlink&&p->linear_sweeps<3u&&p->budget&&x64ra_linear_misses(p)){
    ++p->linear_sweeps;ok=x64ra_refine(p);
  }
  if(ok&&!cheap&&p->linear_sweeps<4u&&p->budget&&x64ra_linear_misses(p)){
    ++p->linear_sweeps;ok=x64ra_transport_refine(p);
  }
  if(ok)ok=x64ra_check_colors(p);
  if(p->trace)fprintf(stderr,"ssa-leaf-linear result=%d sweeps=%u spills=%u exact=%u objects=%u segments=%u\n",
      ok,p->linear_sweeps,x64ra_linear_spills(p,&save),p->fine_exact,p->n,p->ns);
  p->occ_fine=NULL;p->fine_words=0;p->fine_exact=0;free(heap);
  return ok;
}

static inline int x64ra_place_all_leaf_linear(X64RaBank *p){return x64ra_place_all_leaf_linear_mode(p,0);}
