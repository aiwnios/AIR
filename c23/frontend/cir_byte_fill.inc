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
     (v[1].imm!=8&&v[1].imm!=16)||!fill_cast(v+2,v[1].id,64,true))return false;
  const CirInst *w=sealed_byte_body(f,head,v+3,v[0].id,v[2].id,10);
  if(!w)return false;
  CirId body=v[5].yes,done=v[5].no;
  if(!copy_ptr_load(w,p[0].id)||!copy_load(w+1,cell,64)||
     !fill_cast(w+2,w[1].id,64,false)||!copy_const(w+3,64,false,1)||
     w[4].op!=CIR_MUL||!copy_int(w+4,64,false)||w[4].a!=w[2].id||w[4].b!=w[3].id||
     w[5].op!=CIR_PTRADD||!copy_ptr(w+5)||w[5].a!=w[0].id||w[5].b!=w[4].id||
     w[6].op!=CIR_CONST||!copy_int(w+6,32,false)||!fill_cast(w+7,w[6].id,8,true)||
     !copy_store(w+8,w[5].id,w[7].id,8)||w[9].op!=CIR_JUMP)return false;
  if(!sealed_byte_latch(f,head,body,done,w[9].yes,cell,64,true))return false;
  /* Every block and instruction is checked. The destination home is written
   * only at entry and neither home nor the counter escapes. The original
   * loop has exactly N byte stores, without volatile, atomic or segmented
   * effects, at offsets [0,N). There are no users of the retired IDs. */
  *out=(CirByteFillRange){.dst=p[1].id,.word=p[4].id,.offset=p[5].id,.ptr=w[5].id,
                         .done=done,.bytes=(unsigned)v[1].imm,.byte=(uint8_t)w[6].imm};
  return true;
}

/* A merely similar wrapper must not trigger module verification. Only
 * pre-prove when it can trigger that verification or another rule can
 * change this function before the generated adapter proves and commits. */
static CirId cir_fixed_byte_fill_head(const CirFn *f,bool need_proof){
  if(f->len!=5||f->nparams!=1||f->blocks[0].len!=8)return 0;
  CirId head=f->blocks[0].inst[7].yes;
  if(!need_proof)return head;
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
