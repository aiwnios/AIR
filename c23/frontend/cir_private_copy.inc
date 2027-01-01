/* Explicit C23-only pilot over verified, source-native CIR. Fixed 8-bit
 * copies from distinct entry locals; AIR frame offsets are not provenance.
 * This intentionally recognizes only one exact for-loop lowering form. */
enum { COPY_MAX_BLOCKS=64, COPY_MAX_IDS=1024, COPY_MAX_INSNS=2048 };

typedef struct {
  const CirInst *defs[COPY_MAX_IDS];
  unsigned char owner[COPY_MAX_IDS]; /* One-based CIR block ID. */
  uint64_t pred[COPY_MAX_BLOCKS], succ[COPY_MAX_BLOCKS], reachable;
} CirCopyFacts;

static uint64_t copy_bit(CirId b){return UINT64_C(1)<<(b-1);}
static unsigned copy_first(uint64_t set){return (unsigned)__builtin_ctzll(set)+1;}

static bool copy_int(const CirInst *i,unsigned bits,bool uns){
  CirType t=i->type;
  return t.kind==CIR_INT&&t.bits==bits&&t.size==bits/8&&
         t.flags==(uns?CIR_UNSIGNED:0);
}
static bool copy_ptr(const CirInst *i){
  return i->type.kind==CIR_PTR&&i->type.bits==64&&i->type.size==8&&!i->type.flags;
}
static bool copy_const(const CirInst *i,unsigned bits,bool uns,uint64_t v){
  return i->op==CIR_CONST&&copy_int(i,bits,uns)&&i->imm==v;
}
static bool copy_load(const CirInst *i,CirId addr,unsigned bits){
  return i->op==CIR_LOAD&&i->a==addr&&copy_int(i,bits,true);
}
static bool copy_store(const CirInst *i,CirId addr,CirId val,unsigned bits){
  return i->op==CIR_STORE&&i->a==addr&&i->b==val&&copy_int(i,bits,true);
}
static bool copy_local(const CirCopyFacts *g,CirId id,uint64_t bytes,bool exact){
  if(!id||id>=COPY_MAX_IDS||g->owner[id]!=1)return false;
  const CirInst *i=g->defs[id];
  return i&&i->op==CIR_LOCAL&&copy_ptr(i)&&i->imm>=bytes&&(!exact||i->imm==bytes);
}

/* This allowlist is also the complete operand inventory. Decline any
 * node with hidden operands or effects (calls, ASM, segment ops, VLA,
 * atomics, labels, floating point, etc.), not just an unknown alias. */
static int copy_operands(const CirInst *i){
  switch(i->op){
  case CIR_PARAM:case CIR_CONST:case CIR_LOCAL:case CIR_JUMP:case CIR_UNREACHABLE:case CIR_SOURCE_UNREACHABLE:
    return 0;
  case CIR_LOAD:case CIR_CAST:case CIR_NEG:case CIR_BNOT:case CIR_BRANCH:case CIR_RETURN:
    return 1;
  case CIR_STORE:case CIR_ADD:case CIR_SUB:case CIR_MUL:
  case CIR_AND:case CIR_OR:case CIR_XOR:case CIR_EQ:case CIR_NE:
  case CIR_LT:case CIR_LE:case CIR_GT:case CIR_GE:case CIR_PTRADD:
    return 2;
  default:return -1;
  }
}

#ifndef AIR_CIR_ARITH_IDIOM_TRIAL
#define AIR_CIR_ARITH_IDIOM_TRIAL 0
#endif
/* Arithmetic regions share the graph builder, not the byte-copy proof.
 * Ordinary direct calls are outside the matched slice; their exact argument
 * vector is separately checked by the selected-local use proof. */
static int arith_operands(const CirInst *i) {
  int n=copy_operands(i);
  if(n>=0)return n;
  switch(i->op) {
  case CIR_SHR:case CIR_SHL:case CIR_DIV:case CIR_MOD:return 2;
  case CIR_SYMBOL:return 0;
  case CIR_CALL:
    return i->sym&&!i->a&&!i->b&&!cir_returns_twice(i)&&
           !(i->call_flags&CIR_CALL_MUSTTAIL)?0:-1;
  default:return -1;
  }
}
static bool copy_facts_mode(const CirFn *f,CirCopyFacts *g,bool arithmetic){
  if(f->len<4||f->len>COPY_MAX_BLOCKS||f->next_id>COPY_MAX_IDS||
     f->nparams>COPY_MAX_IDS||f->variadic||f->has_alloca||f->gnu_setjmp)return false;
  for(size_t p=0;p<f->nparams;p++)
    if(f->params[p].kind!=CIR_INT &&
       !(arithmetic&&f->params[p].kind==CIR_PTR))return false;
  size_t total=0;
  for(unsigned b=1;b<=f->len;b++){
    const CirBlock *bb=&f->blocks[b-1];
    if(!bb->len||bb->len>COPY_MAX_INSNS-total)return false;
    total+=bb->len;
    for(size_t k=0;k<bb->len;k++){
      const CirInst *i=&bb->inst[k];
      if((arithmetic?arith_operands(i):copy_operands(i))<0||i->type.kind==CIR_FLOAT||
         (i->type.flags&(CIR_VOLATILE|CIR_ATOMIC|CIR_SEG_MASK)))return false;
      if(i->id){
        if(i->id>=f->next_id||g->defs[i->id])return false;
        g->defs[i->id]=i;g->owner[i->id]=(unsigned char)b;
      }
    }
    const CirInst *t=&bb->inst[bb->len-1];
    if(t->op==CIR_JUMP||t->op==CIR_BRANCH){
      if(!t->yes||t->yes>f->len)return false;
      g->succ[b-1]|=copy_bit(t->yes);
      g->pred[t->yes-1]|=copy_bit(b);
      if(t->op==CIR_BRANCH){
        if(!t->no||t->no>f->len)return false;
        g->succ[b-1]|=copy_bit(t->no);
        g->pred[t->no-1]|=copy_bit(b);
      }
    }else if(t->op!=CIR_RETURN&&t->op!=CIR_UNREACHABLE&&t->op!=CIR_SOURCE_UNREACHABLE)return false;
  }
  g->reachable=1;
  uint64_t pending=1;
  while(pending){
    unsigned b=copy_first(pending);
    pending&=pending-1;
    pending|=g->succ[b-1]&~g->reachable;
    g->reachable|=g->succ[b-1];
  }
  return true;
}

static bool copy_facts(const CirFn *f,CirCopyFacts *g) {
  return copy_facts_mode(f,g,false);
}

/* Exact source lowering of base[(unsigned) i]: two casts, a multiply by
 * byte stride 1, and PTRADD. Other index/cast shapes are not guessed. */
static CirId copy_index(const CirInst *v,CirId cell,bool uns){
  if(v->op!=CIR_LOAD||v->a!=cell||!copy_int(v,32,uns)||v[1].op!=CIR_CAST||v[1].a!=v[0].id||
     !copy_int(v+1,64,false)||!copy_const(v+2,64,false,1)||
     v[3].op!=CIR_MUL||!copy_int(v+3,64,false)||
     v[3].a!=v[1].id||v[3].b!=v[2].id||
     v[4].op!=CIR_PTRADD||!copy_ptr(v+4)||v[4].b!=v[3].id)return 0;
  return v[4].a;
}

/* The private-array and sealed-wrapper forms all require exactly one
 * typed increment of their private counter followed by a jump to head. */
static bool byte_counter_latch(const CirBlock *l,CirId cell,CirId head,unsigned bits,bool uns){
  if(l->len!=5)return false;
  const CirInst *x=l->inst;
  return copy_const(x,bits,uns,1)&&x[1].op==CIR_LOAD&&x[1].a==cell&&copy_int(x+1,bits,uns)&&
         x[2].op==CIR_ADD&&copy_int(x+2,bits,uns)&&x[2].a==x[1].id&&x[2].b==x[0].id&&
         x[3].op==CIR_STORE&&copy_int(x+3,bits,uns)&&x[3].a==cell&&x[3].b==x[2].id&&
         x[4].op==CIR_JUMP&&x[4].yes==head;
}

/* A removed definition cannot be exported across an edge; the induction
 * cell cannot be observed later. Propagate private-object identity through
 * PTRADD only. Any other use than a nonvolatile byte access would either
 * escape the address or require a provenance/effect fact we don't have. */
static bool copy_private_and_dead(const CirFn *f,const CirCopyFacts *g,
                                  uint64_t removed,const CirInst *init,
                                  CirId cell,CirId src,CirId dst){
  unsigned char roots[COPY_MAX_IDS]={0};
  roots[src]=1;roots[dst]=2;
  for(CirId id=1;id<f->next_id;id++){
    const CirInst *i=g->defs[id];
    if(!i||i->op!=CIR_PTRADD)continue;
    if(!i->a||i->a>=id||!g->defs[i->a])return false; /* Emit-order SSA only. */
    roots[id]=roots[i->a];
  }
  for(unsigned b=1;b<=f->len;b++)for(size_t k=0;k<f->blocks[b-1].len;k++){
    const CirInst *i=&f->blocks[b-1].inst[k];
    int n=copy_operands(i);
    const CirId a[]={i->a,i->b};
    for(int q=0;q<n;q++){
      CirId id=a[q];
      if(!id&&i->op==CIR_RETURN)continue;
      if(!id||id>=f->next_id||!g->defs[id])return false;
      if(!(removed&copy_bit(b))&&
         ((removed&copy_bit(g->owner[id]))||(id==cell&&i!=init)))return false;
      if(!roots[id])continue;
      if(q||!(i->op==CIR_PTRADD||
              ((i->op==CIR_LOAD||i->op==CIR_STORE)&&copy_int(i,8,true))))
        return false;
    }
  }
  return true;
}

typedef struct {
  CirId head, body, latch, pre, done;
  CirId src, dst, cell;
  unsigned bytes;
} CirByteCopyRange;

static bool cir_match_private_byte_loop(const CirFn *f,const CirCopyFacts *g,
                                        CirId head,CirByteCopyRange *out){
  if(head==1||!(g->reachable&copy_bit(head)))return false;
  CirBlock *h=&f->blocks[head-1];
  if(h->len!=6)return false;
  const CirInst *v=h->inst;
  CirId cell=v[0].a;
  if(!copy_load(v,cell,32)||!copy_local(g,cell,4,true)||
     v[1].op!=CIR_CONST||!copy_int(v+1,32,false)||v[1].imm<1||v[1].imm>128||
     v[2].op!=CIR_CAST||v[2].a!=v[1].id||!copy_int(v+2,32,true)||
     v[3].op!=CIR_LT||!copy_int(v+3,32,false)||v[3].a!=v[0].id||v[3].b!=v[2].id||
     v[4].op!=CIR_CAST||v[4].a!=v[3].id||v[4].type.kind!=CIR_INT||
     v[4].type.bits!=1||v[4].type.size!=1||!(v[4].type.flags&CIR_BOOL)||
     v[5].op!=CIR_BRANCH||v[5].a!=v[4].id)return false;
  uint64_t bytes=v[1].imm;
  CirId body=v[5].yes, done=v[5].no;
  CirBlock *b=&f->blocks[body-1];
  if(body==head||body==done||b->len!=13||g->pred[body-1]!=copy_bit(head))return false;
  const CirInst *w=b->inst;
  CirId dst=copy_index(w,cell,true),src=copy_index(w+5,cell,true);
  if(!src||!dst||!copy_load(w+10,w[9].id,8)||!copy_store(w+11,w[4].id,w[10].id,8)||
     w[12].op!=CIR_JUMP)return false;
  CirId latch=w[12].yes;
  if(latch==head||latch==body||latch==done||g->pred[latch-1]!=copy_bit(body))return false;
  if(!byte_counter_latch(&f->blocks[latch-1],cell,head,32,true))return false;
  uint64_t incoming=g->pred[head-1], back=copy_bit(latch), ext=incoming&~back;
  if(!(incoming&back)||!ext||(ext&(ext-1))||!(ext&g->reachable))return false;
  CirId pre=copy_first(ext);
  uint64_t removed=copy_bit(head)|copy_bit(body)|back;
  if(removed&copy_bit(pre)||removed&copy_bit(done)||pre==done)return false;
  CirBlock *p=&f->blocks[pre-1];
  if(p->len<4)return false;
  CirInst *tail=p->inst+p->len-4;
  if(!copy_const(tail,32,false,0)||tail[1].op!=CIR_CAST||tail[1].a!=tail[0].id||
     !copy_int(tail+1,32,true)||!copy_store(tail+2,cell,tail[1].id,32)||
     tail[3].op!=CIR_JUMP||tail[3].yes!=head)return false;
  *out=(CirByteCopyRange){head,body,latch,pre,done,src,dst,cell,(unsigned)bytes};
  return true;
}

static bool cir_prove_private_byte_copy(const CirFn *f,const CirCopyFacts *g,
                                        const CirByteCopyRange *q){
  if(q->src==q->dst||q->src==q->cell||q->dst==q->cell||
     !copy_local(g,q->src,q->bytes,false)||!copy_local(g,q->dst,q->bytes,false))
    return false;
  const CirBlock *p=&f->blocks[q->pre-1];
  uint64_t removed=copy_bit(q->head)|copy_bit(q->body)|copy_bit(q->latch);
  return copy_private_and_dead(f,g,removed,p->inst+p->len-2,q->cell,q->src,q->dst);
}

static void cir_commit_private_byte_copy(CirFn *f,const CirByteCopyRange *q){
  CirBlock *p=&f->blocks[q->pre-1];
  CirInst *store=p->inst+p->len-2, *jump=store+1;
  /* The region has exactly one entry and one exit. i visits 0..N-1,
   * incrementing without overflow, with private disjoint [0,N) slices.
   * Keep block IDs and all exterior definitions; only retire the three
   * proven-dead loop blocks. No new instructions/IDs or allocation. */
  *store=(CirInst){.op=CIR_COPY,.type={.kind=CIR_AGG,.size=q->bytes,.align=1},
                   .a=q->dst,.b=q->src,.loc=store->loc};
  jump->yes=q->done;
  CirBlock *dead[]={&f->blocks[q->head-1],&f->blocks[q->body-1],&f->blocks[q->latch-1]};
  for(unsigned k=0;k<3;k++){
    dead[k]->inst[0]=(CirInst){.op=CIR_UNREACHABLE,.loc=dead[k]->inst[0].loc};
    dead[k]->len=1;
  }
}

/* A claimed source pair is not general noalias metadata. Establish its
 * exact entry homes and never emit a copy using a value derived through
 * any other store, cast, or CFG edge. */
static bool copy_param_home(const CirInst *p,unsigned index){
  return p[0].op==CIR_LOCAL&&copy_ptr(p)&&p[0].imm==8&&
         p[1].op==CIR_PARAM&&copy_ptr(p+1)&&p[1].imm==index&&
         p[2].op==CIR_STORE&&copy_ptr(p+2)&&p[2].a==p[0].id&&p[2].b==p[1].id;
}
static bool copy_ptr_load(const CirInst *i,CirId home){
  return i->op==CIR_LOAD&&copy_ptr(i)&&i->a==home;
}
/* Both sealed wrappers end the header with (index < bound), an unqualified
 * bool cast (optionally unsigned), then a branch to body or a sole void
 * return. Validate IDs before using them to index the block array. */
static const CirInst *sealed_byte_body(const CirFn *f,CirId head,const CirInst *lt,
                                        CirId index,CirId bound,size_t body_len){
  const CirInst *cast=lt+1,*br=lt+2;
  if(lt->op!=CIR_LT||!copy_int(lt,32,false)||lt->a!=index||lt->b!=bound||
     cast->op!=CIR_CAST||cast->a!=lt->id||cast->type.kind!=CIR_INT||
     cast->type.bits!=1||cast->type.size!=1||!(cast->type.flags&CIR_BOOL)||
     (cast->type.flags&~(CIR_BOOL|CIR_UNSIGNED))||br->op!=CIR_BRANCH||br->a!=cast->id)return NULL;
  CirId body=br->yes,done=br->no;
  if(body<=1||body>f->len||done<=1||done>f->len||body==head||done==head||body==done)return NULL;
  const CirBlock *b=&f->blocks[body-1],*exit=&f->blocks[done-1];
  if(b->len!=body_len||exit->len!=1||exit->inst[0].op!=CIR_RETURN||exit->inst[0].a)return NULL;
  return b->inst;
}
static bool sealed_byte_latch(const CirFn *f,CirId head,CirId body,CirId done,
                              CirId latch,CirId cell,unsigned bits,bool uns){
  return latch>1&&latch<=f->len&&latch!=head&&latch!=body&&latch!=done&&
         byte_counter_latch(&f->blocks[latch-1],cell,head,bits,uns);
}
static bool cir_prove_restrict_byte_copy(const CirFn *f,CirId head,CirByteCopyRange *out){
  if(!f->source_restrict_byte_pair||f->nparams!=2||f->len!=5||f->result.kind!=CIR_VOID||
     f->variadic||f->has_alloca||f->gnu_setjmp||head<=1||head>f->len)return false;
  const CirBlock *pre=&f->blocks[0],*h=&f->blocks[head-1];
  if(pre->len!=10||h->len!=5)return false;
  const CirInst *p=pre->inst,*v=h->inst;
  CirId cell=p[6].id;
  if(!copy_param_home(p,0)||!copy_param_home(p+3,1)||
     p[6].op!=CIR_LOCAL||!copy_ptr(p+6)||p[6].imm!=4||
     !copy_const(p+7,32,false,0)||p[8].op!=CIR_STORE||!copy_int(p+8,32,false)||
     p[8].a!=cell||p[8].b!=p[7].id||p[9].op!=CIR_JUMP||p[9].yes!=head)return false;
  if(v[0].op!=CIR_LOAD||v[0].a!=cell||!copy_int(v,32,false)||v[1].op!=CIR_CONST||
     !copy_int(v+1,32,false)||(v[1].imm!=8&&v[1].imm!=16))return false;
  const CirInst *w=sealed_byte_body(f,head,v+2,v[0].id,v[1].id,15);
  if(!w)return false;
  CirId body=v[4].yes,done=v[4].no;
  if(!copy_ptr_load(w,p[0].id)||copy_index(w+1,cell,false)!=w[0].id||
     !copy_ptr_load(w+6,p[3].id)||copy_index(w+7,cell,false)!=w[6].id||
     !copy_load(w+12,w[11].id,8)||!copy_store(w+13,w[5].id,w[12].id,8)||
     w[14].op!=CIR_JUMP)return false;
  CirId latch=w[14].yes;
  if(!sealed_byte_latch(f,head,body,done,latch,cell,32,false))return false;
  /* All five distinct blocks and all their instructions have been checked.
   * The original per-byte accesses and the copy have the same indices and
   * no alignment promise. A defined source call cannot overlap writes and
   * reads based on the two different restrict parameters (C23 6.7.3.1).
   * Commit with the original SSA parameters, not with their local homes. */
  *out=(CirByteCopyRange){head,body,latch,1,done,p[4].id,p[1].id,cell,(unsigned)v[1].imm};
  return true;
}

static void cir_finish_sealed_byte_wrapper(CirFn *f){
  for(size_t j=1;j<f->len;j++){
    free(f->blocks[j].inst);
    f->blocks[j]=(CirBlock){0};
  }
  f->len=1;
}

/* The restrict proof accounts for the complete function: no live-out,
 * addressable label or external CFG edge exists. Unlike the private-array
 * rule, there is no surrounding code to preserve. Keep the two original
 * SSA parameter definitions and exit, eliminating dead stack homes as well
 * as dead loop blocks before AIR frame and liveness analysis. */
static void cir_commit_restrict_byte_copy(CirFn *f,const CirByteCopyRange *q){
  CirBlock *entry=&f->blocks[q->pre-1];
  CirInst dst=entry->inst[1],src=entry->inst[4],ret=f->blocks[q->done-1].inst[0];
  SrcLoc loc=entry->inst[entry->len-2].loc;
  entry->inst[0]=dst;
  entry->inst[1]=src;
  entry->inst[2]=(CirInst){.op=CIR_COPY,.type={.kind=CIR_AGG,.size=q->bytes,.align=1},
                          .a=q->dst,.b=q->src,.loc=loc};
  entry->inst[3]=ret;
  entry->len=4;
  cir_finish_sealed_byte_wrapper(f);
}

#include "cir_byte_fill.inc"

#include <air/rules/rewrite_cir_copy.h>

static bool cir_private_copy_loop(CirFn *f){
  CirCopyFacts g={0};
  if(!copy_facts(f,&g))return false;
  /* At most one successful rewrite per function; no fixed point. */
  for(unsigned b=2;b<=f->len;b++)if(cir_rewrite_private_byte_copy(f,&g,b))return true;
  return false;
}

static bool cir_restrict_byte_copy_loop(CirFn *f){
  const CirBlock *entry=&f->blocks[0];
  return entry->len==10&&cir_rewrite_restrict_byte_copy(f,entry->inst[9].yes);
}
