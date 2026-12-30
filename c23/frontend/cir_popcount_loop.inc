/* A source-native CIR AIRRule for the closed Kernighan while-loop:
 * two private local cells, an unsigned word, and a zero-initialized i32
 * counter. Keep the original entry test and both final cell values. */
typedef struct {
  CirId head, body, done, pre, word, count, input, promoted_id;
  const CirInst *clear, *increment;
  bool clear_first;
  unsigned bits;
} CirPopcountLoop;

typedef struct {
  const CirCopyFacts *facts;
  const CirBlock *blk;
  CirId owner;
  uint32_t used;
} CirPopcountSlice;

/* All calls use a checked block length of at most 32. Each expression is
 * local to its matched block; no effect or unused statement is dropped. */
static const CirInst *pc_value(CirPopcountSlice *s,CirId id){
  if(!id||id>=COPY_MAX_IDS||s->facts->owner[id]!=s->owner)return NULL;
  const CirInst *i=s->facts->defs[id];
  s->used|=UINT32_C(1)<<(i-s->blk->inst);
  return i;
}

static bool pc_full(const CirPopcountSlice *s){
  return s->used==(UINT32_MAX>>(32-s->blk->len));
}

static bool pc_scalar(const CirInst *i){
  if(!i)return false;
  unsigned n=i->type.bits;
  return (n==8||n==16||n==32||n==64)&&
         copy_int(i,n,i->type.flags==CIR_UNSIGNED);
}

static bool pc_literal(CirPopcountSlice *s,CirId id,uint64_t n){
  /* The only permitted literals, 0 and 1, fit every integer here. */
  for(unsigned steps=0;steps<4;steps++){
    const CirInst *i=pc_value(s,id);
    if(!pc_scalar(i))return false;
    if(i->op==CIR_CONST)return i->imm==n;
    if(i->op!=CIR_CAST)return false;
    id=i->a;
  }
  return false;
}

static const CirInst *pc_load(CirPopcountSlice *s,CirId id){
  const CirInst *i=pc_value(s,id);
  for(unsigned steps=0;steps<4&&pc_scalar(i);steps++){
    if(i->op==CIR_LOAD)return i;
    if(i->op!=CIR_CAST)return NULL;
    const CirInst *from=pc_value(s,i->a);
    if(!pc_scalar(from)||from->type.bits>i->type.bits||
       (from->type.flags!=i->type.flags&&
        !(from->type.flags==CIR_UNSIGNED&&from->type.bits<i->type.bits)))
      return NULL;
    i=from;
  }
  return NULL;
}

static bool pc_head(CirPopcountSlice *s,const CirInst *branch,CirPopcountLoop *p){
  const CirInst *truth=pc_value(s,branch->a);
  if(!truth)return false;
  const CirInst *v=truth;
  if(truth->op==CIR_CAST&&truth->type.kind==CIR_INT&&
     truth->type.bits==1&&truth->type.size==1&&
     truth->type.flags==(CIR_UNSIGNED|CIR_BOOL)) {
    v=pc_value(s,truth->a);
    if(!v)return false;
  }else if(truth->op!=CIR_NE||!copy_int(truth,32,false)) {
    /* Native O3 may branch directly on the C int comparison's 0/1 result.
     * Only admit the same != zero pattern proved below without its bool cast. */
    return false;
  }
  const CirInst *load;
  if(v->op==CIR_NE&&copy_int(v,32,false)){
    CirPopcountSlice trial=*s;
    if(pc_literal(&trial,v->b,0)) {
      load=pc_load(&trial,v->a);
    }else{
      trial=*s;
      if(!pc_literal(&trial,v->a,0))return false;
      load=pc_load(&trial,v->b);
    }
    *s=trial;
  }else{
    load=pc_load(s,v->id);
  }
  if(!load||!copy_int(load,load->type.bits,true)||!pc_full(s))return false;
  p->word=load->a;p->bits=load->type.bits;p->input=load->id;
  return copy_local(s->facts,p->word,p->bits/8,true);
}

static bool pc_clear(CirPopcountSlice *s,const CirInst *store,unsigned bits,
                     CirId *promoted_id){
  if(!copy_int(store,bits,true))return false;
  unsigned width=bits<32?32:bits;
  bool uns=bits>=32;
  const CirInst *value=pc_value(s,store->b);
  if(bits<32){
    if(!value||value->op!=CIR_CAST||!copy_int(value,bits,true))return false;
    value=pc_value(s,value->a);
    if(value)*promoted_id=value->id;
  }
  if(!value||value->op!=CIR_AND||!copy_int(value,width,uns))return false;
  const CirInst *a=pc_value(s,value->a),*b=pc_value(s,value->b);
  if(!a||!b||!copy_int(a,width,uns)||!copy_int(b,width,uns))return false;
  const CirInst *sub=b;
  if(a->op==CIR_SUB){sub=a;a=b;}
  if(sub->op!=CIR_SUB)return false;
  const CirInst *lhs=pc_value(s,sub->a),*rhs=pc_value(s,sub->b);
  if(!lhs||!rhs||!copy_int(lhs,width,uns)||!copy_int(rhs,width,uns)||
     !pc_literal(s,rhs->id,1))return false;
  const CirInst *load1=pc_load(s,a->id),*load2=pc_load(s,lhs->id);
  return load1&&load2&&load1->a==store->a&&load2->a==store->a&&
         copy_int(load1,bits,true)&&copy_int(load2,bits,true);
}

static bool pc_increment(CirPopcountSlice *s,const CirInst *store){
  const CirInst *add=pc_value(s,store->b);
  if(!copy_int(store,32,false)||!add||
     add->op!=CIR_ADD||!copy_int(add,32,false))return false;
  const CirInst *a=pc_value(s,add->a),*b=pc_value(s,add->b);
  if(!a||!b||!copy_int(a,32,false)||!copy_int(b,32,false))return false;
  if(b->op==CIR_LOAD){const CirInst *tmp=a;a=b;b=tmp;}
  return a->op==CIR_LOAD&&a->a==store->a&&pc_literal(s,b->id,1);
}

static bool cir_match_popcount_loop(const CirFn *f,const CirCopyFacts *g,
                                   CirId head,CirPopcountLoop *out){
  if(head==1||!(g->reachable&copy_bit(head)))return false;
  const CirBlock *h=&f->blocks[head-1];
  if(h->len<3||h->len>32)return false;
  const CirInst *test=&h->inst[h->len-1];
  if(test->op!=CIR_BRANCH)return false;
  CirId body=test->yes,done=test->no;
  if(body==head||body==done||done==head||g->pred[body-1]!=copy_bit(head))
    return false;
  uint64_t back=copy_bit(body),ext=g->pred[head-1]&~back;
  if(!(g->pred[head-1]&back)||!ext||(ext&(ext-1))||!(ext&g->reachable))
    return false;
  CirId pre=copy_first(ext);
  if(pre==done||pre==head)return false;
  const CirBlock *b=&f->blocks[body-1],*e=&f->blocks[pre-1];
  if(b->len<6||b->len>32||e->len<2)return false;
  const CirInst *latch=&b->inst[b->len-1],*entry=&e->inst[e->len-1];
  if(latch->op!=CIR_JUMP||latch->yes!=head||
     entry->op!=CIR_JUMP||entry->yes!=head)return false;
  CirPopcountLoop p={.head=head,.body=body,.done=done,.pre=pre};
  CirPopcountSlice hs={g,h,head,UINT32_C(1)<<(h->len-1)};
  if(!pc_head(&hs,test,&p))return false;
  CirPopcountSlice bs={g,b,body,UINT32_C(1)<<(b->len-1)};
  for(size_t k=0;k<b->len-1;k++){
    const CirInst *i=&b->inst[k];
    if(i->op!=CIR_STORE)continue;
    bs.used|=UINT32_C(1)<<k;
    if(i->a==p.word){
      if(p.clear||!pc_clear(&bs,i,p.bits,&p.promoted_id))return false;
      p.clear=i;p.clear_first=p.increment==NULL;
    }else{
      if(p.increment||!pc_increment(&bs,i))return false;
      p.increment=i;p.count=i->a;
    }
  }
  if(!p.clear||!p.increment||!pc_full(&bs)||!copy_local(g,p.count,4,true))
    return false;
  *out=p;
  return true;
}

static bool cir_prove_popcount_loop(const CirFn *f,const CirCopyFacts *g,
                                   const CirPopcountLoop *p){
  const CirBlock *pre=&f->blocks[p->pre-1];
  const CirInst *init=&pre->inst[pre->len-2];
  if(init->op!=CIR_STORE||init->a!=p->count||!copy_int(init,32,false)||
     !init->b||init->b>=COPY_MAX_IDS||g->owner[init->b]!=p->pre||
     !copy_const(g->defs[init->b],32,false,0))return false;
  /* Retained exits can still read the final cells. All cell addresses
   * must be private direct loads/stores; no removed value may escape. */
  for(unsigned b=1;b<=f->len;b++)for(size_t k=0;k<f->blocks[b-1].len;k++){
    const CirInst *i=&f->blocks[b-1].inst[k];
    int n=copy_operands(i);
    const CirId a[]={i->a,i->b};
    for(int q=0;q<n;q++){
      CirId id=a[q];
      if(!id&&i->op==CIR_RETURN)continue;
      if(!id||id>=f->next_id||!g->defs[id]||
         (b!=p->body&&g->owner[id]==p->body))return false;
      if((id==p->word||id==p->count)&&
         (q||(i->op!=CIR_LOAD&&i->op!=CIR_STORE)||
          !copy_int(i,id==p->word?p->bits:32,id==p->word)))return false;
    }
  }
  return true;
}

static void cir_commit_popcount_loop(CirFn *f,const CirPopcountLoop *p){
  CirBlock *body=&f->blocks[p->body-1];
  /* All captured store inputs are body SSA definitions with no outside
   * uses. Reuse those IDs; a third body definition is needed for promotion. */
  const CirInst clear=*p->clear,inc=*p->increment;
  CirId v=p->input,z=clear.b,n=inc.b;
  size_t used=0;
  if(p->bits<32){
    v=p->promoted_id; /* The original AND, distinct from CAST and ADD. */
    body->inst[used++]=(CirInst){.id=v,.op=CIR_CAST,
      .type={.kind=CIR_INT,.bits=32,.size=4,.align=4,.flags=CIR_UNSIGNED},
      .loc=clear.loc,.a=p->input};
  }
  body->inst[used++]=(CirInst){.id=z,.op=CIR_CONST,.type=clear.type,.loc=clear.loc};
  body->inst[used++]=(CirInst){.id=n,.op=CIR_BIT_INTRINSIC,.type=inc.type,
                               .loc=inc.loc,.a=v,.imm=FE_BIT_POPCOUNT};
  body->inst[used++]=p->clear_first?clear:inc;
  body->inst[used++]=p->clear_first?inc:clear;
  body->inst[used++]=(CirInst){.op=CIR_JUMP,.yes=p->done,.loc=clear.loc};
  body->len=used;
}

#if defined(AIR_USE_GENERATED_REWRITE_RULES) && AIR_USE_GENERATED_REWRITE_RULES
#include <air/rules/rewrite_cir_popcount.h>
#else
#include "air/bootstrap/rewrite_cir_popcount.h"
#endif

static bool cir_popcount_loop(CirFn *f){
  /* Do not inventory typical acyclic functions. This is just a cheap
   * candidate filter; the sealed proof checks actual predecessor edges. */
  bool candidate=false;
  for(size_t b=0;b<f->len;b++){
    CirBlock *bb=&f->blocks[b];
    if(bb->len&&bb->inst[bb->len-1].op==CIR_BRANCH&&bb->inst[bb->len-1].yes<=b){
      candidate=true;break;
    }
  }
  if(!candidate)return false;
  CirCopyFacts facts={0};
  if(!copy_facts(f,&facts))return false;
  for(unsigned head=2;head<=f->len;head++)
    if(cir_rewrite_popcount_loop(f,&facts,head))return true;
  return false; /* Immutable proof only: no reuse after a commit. */
}
