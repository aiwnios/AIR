/* Native source AIRRules: a fully proven scalar wrapper, not general
 * alias analysis, a new CIR opcode, or a call to libc. */
#include <air/small_fill.h>

typedef struct {
  CirId dst,word,offset,ptr,done;
  unsigned bytes;
  uint8_t byte;
} CirByteFillRange;

static bool fill_cast(const CirInst *i,CirId a,unsigned bits,bool uns){
  return i->op==CIR_CAST&&i->a==a&&copy_int(i,bits,uns);
}
static bool cir_prove_fixed_byte_fill(const CirFn *f,CirId head,CirByteFillRange *out){
  if(f->len!=5||f->nparams!=1||f->result.kind!=CIR_VOID||f->variadic||
     f->has_alloca||f->gnu_setjmp||head<=1||head>f->len)return false;
  const CirBlock *pre=&f->blocks[0],*h=&f->blocks[head-1];
  if(pre->len!=8||h->len!=6)return false;
  const CirInst *p=pre->inst,*v=h->inst;
  CirId cell=p[3].id;
  if(!copy_param_home(p,0)||p[3].op!=CIR_LOCAL||!copy_ptr(p+3)||p[3].imm!=8||
     !copy_const(p+4,32,false,0)||!fill_cast(p+5,p[4].id,64,true)||
     !copy_store(p+6,cell,p[5].id,64)||p[7].op!=CIR_JUMP||p[7].yes!=head)
    return false;
  if(!copy_load(v,cell,64)||v[1].op!=CIR_CONST||!copy_int(v+1,32,false)||
     (v[1].imm!=8&&v[1].imm!=16)||!fill_cast(v+2,v[1].id,64,true)||
     v[3].op!=CIR_LT||!copy_int(v+3,32,false)||v[3].a!=v[0].id||v[3].b!=v[2].id||
     v[4].op!=CIR_CAST||v[4].a!=v[3].id||v[4].type.kind!=CIR_INT||
     v[4].type.bits!=1||v[4].type.size!=1||!(v[4].type.flags&CIR_BOOL)||
     (v[4].type.flags&~(CIR_BOOL|CIR_UNSIGNED))||
     v[5].op!=CIR_BRANCH||v[5].a!=v[4].id)return false;
  CirId body=v[5].yes,done=v[5].no;
  if(body<=1||body>f->len||done<=1||done>f->len||body==head||done==head||body==done)
    return false;
  const CirBlock *b=&f->blocks[body-1],*exit=&f->blocks[done-1];
  if(b->len!=10||exit->len!=1||exit->inst[0].op!=CIR_RETURN||exit->inst[0].a)return false;
  const CirInst *w=b->inst;
  if(!copy_ptr_load(w,p[0].id)||!copy_load(w+1,cell,64)||
     !fill_cast(w+2,w[1].id,64,false)||!copy_const(w+3,64,false,1)||
     w[4].op!=CIR_MUL||!copy_int(w+4,64,false)||w[4].a!=w[2].id||w[4].b!=w[3].id||
     w[5].op!=CIR_PTRADD||!copy_ptr(w+5)||w[5].a!=w[0].id||w[5].b!=w[4].id||
     w[6].op!=CIR_CONST||!copy_int(w+6,32,false)||!fill_cast(w+7,w[6].id,8,true)||
     !copy_store(w+8,w[5].id,w[7].id,8)||w[9].op!=CIR_JUMP)return false;
  CirId latch=w[9].yes;
  if(latch<=1||latch>f->len||latch==body||latch==head||latch==done)return false;
  const CirBlock *l=&f->blocks[latch-1];
  if(l->len!=5)return false;
  const CirInst *x=l->inst;
  if(!copy_const(x,64,true,1)||!copy_load(x+1,cell,64)||
     x[2].op!=CIR_ADD||!copy_int(x+2,64,true)||x[2].a!=x[1].id||x[2].b!=x[0].id||
     !copy_store(x+3,cell,x[2].id,64)||x[4].op!=CIR_JUMP||x[4].yes!=head)return false;
  /* Every block and instruction is checked. The destination home is written
   * only at entry and neither home nor the counter escapes. The original
   * loop has exactly N byte stores, without volatile, atomic or segmented
   * effects, at offsets [0,N). There are no users of the retired IDs. */
  *out=(CirByteFillRange){.dst=p[1].id,.word=p[4].id,.offset=p[5].id,.ptr=w[5].id,
                         .done=done,.bytes=(unsigned)v[1].imm,.byte=(uint8_t)w[6].imm};
  return true;
}

/* Probe first so a merely similar wrapper doesn't cause a second module
 * verification. The generated adapter re-proves before changing anything. */
static CirId cir_fixed_byte_fill_head(const CirFn *f){
  if(f->len!=5||f->nparams!=1||f->blocks[0].len!=8)return 0;
  CirId head=f->blocks[0].inst[7].yes;
  CirByteFillRange plan;
  return cir_prove_fixed_byte_fill(f,head,&plan)?head:0;
}

static void cir_commit_fixed_byte_fill(CirFn *f,const CirByteFillRange *q){
  CirBlock *entry=&f->blocks[0];
  CirInst dst=entry->inst[1],ret=f->blocks[q->done-1].inst[0];
  SrcLoc loc=entry->inst[6].loc;
  CirType word={.kind=CIR_INT,.flags=CIR_UNSIGNED,.bits=64,.size=8,.align=8};
  CirType access=word;access.align=1;
  entry->inst[0]=dst;
  entry->inst[1]=(CirInst){.op=CIR_CONST,.type=word,.id=q->word,
                          .imm=air_small_fill_word(q->byte),.loc=loc};
  entry->inst[2]=(CirInst){.op=CIR_STORE,.type=access,.a=q->dst,.b=q->word,.loc=loc};
  size_t end=3;
  if(q->bytes==16){
    entry->inst[3]=(CirInst){.op=CIR_CONST,.type=word,.id=q->offset,.imm=8,.loc=loc};
    entry->inst[4]=(CirInst){.op=CIR_PTRADD,.type=dst.type,.id=q->ptr,
                            .a=q->dst,.b=q->offset,.loc=loc};
    entry->inst[5]=(CirInst){.op=CIR_STORE,.type=access,.a=q->ptr,.b=q->word,.loc=loc};
    end=6;
  }
  entry->inst[end]=ret;
  entry->len=end+1;
  cir_finish_sealed_byte_wrapper(f);
}
