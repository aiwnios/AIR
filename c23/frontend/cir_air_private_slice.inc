/* A representation byte of an already physical private unsigned word in a
 * switch arm. Use source CIR types and the existing, finished escape/home
 * proof: this pass never puts a register value into memory. Little-endian
 * x64 only. All other targets retain the ordinary typed shift/and sequence. */
typedef struct { CirId pred, stored; } SliceBlock;
typedef struct { SliceBlock *blocks; uint8_t *uses; } SlicePlan;
static bool slice_word(CirType t){
  return t.kind==CIR_INT&&t.bits==32&&t.size==4&&!t.abi&&t.flags==CIR_UNSIGNED;
}
static void slice_use(uint8_t *uses,CirId id){if(id&&uses[id]<2)++uses[id];}
static void slice_free(SlicePlan *p){free(p->blocks);free(p->uses);*p=(SlicePlan){0};}
static void slice_plan(Fn *s,SlicePlan *p){
  const CirFn *c=s->src;
  if(s->target!=CIR_TARGET_X86_64||!s->module||s->module->constant_byte_order!=CIR_BYTES_LITTLE||
     !s->rematerialize_frame||!s->forward_local_stores||
     s->debug||c->ms_abi||c->gnu_setjmp||c->has_alloca||c->noipa||
     c->len<2||c->len>2048||c->next_id>65536)return;
  bool any=false;
  for(unsigned j=0;j<c->len;j++){
    const CirBlock *b=&c->blocks[j];
    if(b->inst[b->len-1].op==CIR_SWITCH){any=true;break;}
  }
  if(!any)return;
  p->blocks=calloc(c->len+1,sizeof *p->blocks);
  p->uses=calloc(c->next_id,sizeof *p->uses);
  if(!p->blocks||!p->uses){slice_free(p);return;}
  for(unsigned j=1;j<=c->len;j++){
    const CirBlock *b=&c->blocks[j-1];const CirInst *t=&b->inst[b->len-1];
    size_t ne=0;
    if(t->op==CIR_SWITCH){if(!t->dispatch)goto reject;ne=t->dispatch->count+1;}
    else if(t->op==CIR_BRANCH)ne=2;
    else if(t->op==CIR_JUMP)ne=1;
    else if(t->op!=CIR_RETURN&&t->op!=CIR_UNREACHABLE&&t->op!=CIR_SOURCE_UNREACHABLE)goto reject;
    for(size_t e=0;e<ne;e++){
      CirId dst=t->op==CIR_SWITCH?(e?t->dispatch->cases[e-1].target:t->dispatch->fallback):
                                 (e?t->no:t->yes);
      if(!dst||dst>c->len)goto reject;
      CirId *pred=&p->blocks[dst].pred;
      if(*pred!=j)*pred=*pred?UINT_MAX:j;
    }
    for(size_t k=0;k<b->len;k++){
      const CirInst *i=&b->inst[k];
      if(cir_opaque_memory_barrier(i)||cir_returns_twice(i)||i->op==CIR_STACK_SAVE||
         i->op==CIR_STACK_RESTORE||i->op==CIR_RETURN_ADDRESS||i->op==CIR_FRAME_ADDRESS||
         i->op==CIR_LABEL_MARK||i->op==CIR_LABEL_ADDR)goto reject;
      slice_use(p->uses,i->a);slice_use(p->uses,i->b);
      for(size_t n=0;n<cir_nargs(i);n++)slice_use(p->uses,cir_arg(i,n));
      if(t->op==CIR_SWITCH&&i->op==CIR_STORE&&slice_word(i->type)&&
         slice_word(s->values[i->b].type)){
        const Value *v=&s->values[i->a];
        if(v->block==1&&v->fixed_frame&&v->private_bytes==4&&!v->virtual_local&&!v->scalar_writer)
          p->blocks[j].stored=i->a;
      }
    }
  }
  return;
reject:
  slice_free(p);
}

/* Interpret only the constant u32 mask and (small nonnegative) shift-position
 * expression, never arbitrary C. No source effect may occur within the proof.
 * Each intermediate has exactly one use in this expression and in the whole
 * verified CIR, including terminators and call side operands. */
static unsigned slice_match(const CirInst *r,size_t n,const uint8_t *uses,unsigned *byte){
  enum { CONST,WORD,SHIFTED,LIMIT=32 };
  uint8_t kind[LIMIT]={WORD};uint32_t val[LIMIT]={0},used=0;
  if(!n||r[0].op!=CIR_LOAD||!slice_word(r[0].type))return 0;
  for(unsigned j=1;j<n&&j<LIMIT;j++){
    const CirInst *i=&r[j];
    if(!r[0].id||i->id!=r[0].id+j||uses[r[j-1].id]!=1||
       i->type.kind!=CIR_INT||i->type.bits!=32||i->type.size!=4||i->type.abi||
       (i->type.flags&~CIR_UNSIGNED))return 0;
    unsigned a=0,b=0;
    if(i->a){a=i->a-r[0].id;if(a>=j)return 0;used|=UINT32_C(1)<<a;}
    if(i->b){b=i->b-r[0].id;if(b>=j)return 0;used|=UINT32_C(1)<<b;}
    if(i->op==CIR_SHR&&i->a&&i->b&&kind[a]==WORD&&kind[b]==CONST&&
       slice_word(i->type)&&(val[b]==16||val[b]==24)){
      kind[j]=SHIFTED;val[j]=val[b]/8;continue;
    }
    if(i->op==CIR_AND&&i->a&&i->b&&kind[a]==SHIFTED&&kind[b]==CONST&&
       slice_word(i->type)&&val[b]==255&&used==((UINT32_C(1)<<j)-1)&&uses[i->id]==1){
      *byte=val[a];return j+1;
    }
    if((i->a&&kind[a]!=CONST)||(i->b&&kind[b]!=CONST))return 0;
    switch(i->op){
    case CIR_CONST:
      if(i->a||i->b||i->imm>UINT32_MAX||(!i->type.flags&&i->imm>INT32_MAX))return 0;
      val[j]=(uint32_t)i->imm;break;
    case CIR_CAST:
      if(!i->a||i->b||(!(i->type.flags&CIR_UNSIGNED)&&val[a]>INT32_MAX))return 0;
      val[j]=val[a];break;
    case CIR_BNOT:
      if(!i->a||i->b||!slice_word(i->type))return 0;
      val[j]=~val[a];break;
    case CIR_ADD:
      if(!i->a||!i->b||val[a]>INT32_MAX||val[b]>(uint32_t)INT32_MAX-val[a])return 0;
      val[j]=val[a]+val[b];break;
    case CIR_SHL:
      if(!i->a||!i->b||!slice_word(i->type)||val[b]>=32)return 0;
      val[j]=val[a]<<val[b];break;
    default:return 0;
    }
  }
  return 0;
}
static unsigned slice_lower(Fn *s,const SlicePlan *p,CirId home,const CirInst *r,size_t n){
  if(!home||r->op!=CIR_LOAD||r->a!=home||s->stored_local==home)return 0;
  unsigned byte=0,count=slice_match(r,n,p->uses,&byte);
  if(!count)return 0;
  const Value *v=&s->values[home];
  if(v->fixed_frame_offset>-4||v->fixed_frame_offset < -s->f.frame_size)return 0;
  /* The unique switch predecessor made a full typed store. The entry
   * object is fixed, nonescaped and permits only ordinary full-width
   * accesses. This replaces one original read at its original program
   * point, with no reread or memory access for any other consumer. */
  unsigned addr=put(s,AIR_FRAME_ADDR,AIR_U64,0,0,0,(uint64_t)((int64_t)v->fixed_frame_offset+byte));
  unsigned result=put(s,AIR_LOAD,AIR_U64,addr,0,1,0);
  s->stored_local=0;
  save(s,r[count-1].id,result);
  return count;
}
