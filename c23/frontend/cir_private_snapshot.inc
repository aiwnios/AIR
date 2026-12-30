/* Replace a private memcpy temporary followed by an integer read with the
 * snapshot itself. Read the source AT THE COPY, not at the later use:
 * arbitrary intervening stores/calls may change the source bytes. We do not
 * assume alignment, effective type or a no-alias relationship at the source. */
static unsigned cir_private_snapshot(CirFn *fn) {
  typedef struct { unsigned block, read_id; uint8_t bytes, bad; CirInst *copy,*load; } Slot;
  if(!fn||!fn->len||fn->len>8192||fn->next_id>65536||fn->ms_abi||fn->has_alloca||
     fn->gnu_setjmp||fn->has_musttail||fn->noipa||fn->preserve_none) return 0;
  bool any=false;
  for(size_t b=0;b<fn->len&&!any;b++)for(size_t k=0;k<fn->blocks[b].len;k++){
    const CirInst *i=fn->blocks[b].inst+k;
    if(i->op==CIR_COPY&&i->type.size<=8){any=true;break;}
  }
  if(!any)return 0;
  Slot *s=calloc(fn->next_id,sizeof *s);
  if(!s)return 0;
  unsigned admitted=0;
  for(size_t j=0;j<fn->ninline_homes;j++){
    CirId id=fn->inline_homes[j];if(id<fn->next_id)s[id].bad=1;
  }
  for(size_t b=0;b<fn->len;b++)for(size_t k=0;k<fn->blocks[b].len;k++){
    const CirInst *i=fn->blocks[b].inst+k;
    if(i->op==CIR_ASM||i->op==CIR_FRAME_ADDRESS||i->op==CIR_RETURN_ADDRESS||
       i->op==CIR_GNU_LONGJMP||cir_returns_twice(i))goto done;
    if(i->op==CIR_LOCAL&&(i->imm==1||i->imm==2||i->imm==4||i->imm==8))
      s[i->id].bytes=(uint8_t)i->imm;
  }
  for(size_t b=0;b<fn->len;b++)for(size_t k=0;k<fn->blocks[b].len;k++){
    CirInst *i=fn->blocks[b].inst+k;
    if(i->b)s[i->b].bad=1;
    if(i->op==CIR_SELECT&&i->yes)s[i->yes].bad=1;
    for(size_t j=0;j<cir_nargs(i);j++)s[cir_arg(i,j)].bad=1;
    if(!i->a||!s[i->a].bytes)continue;
    Slot *p=s+i->a;
    if(i->op==CIR_COPY&&!i->id&&!p->copy&&i->a!=i->b&&
       i->type.kind==CIR_AGG&&!(i->type.flags&~CIR_BY_MEMORY)&&
       i->type.size==p->bytes){
      p->copy=i;p->block=b;
    }else if(i->op==CIR_LOAD&&i->id&&!p->load&&p->copy&&p->block==b&&
             i->type.kind==CIR_INT&&!(i->type.flags&~CIR_UNSIGNED)&&
             !i->type.abi&&i->type.bits==p->bytes*8u&&i->type.size==p->bytes){
      p->load=i;p->read_id=i->id;
    }else p->bad=1;
  }
  for(unsigned j=1;j<fn->next_id;j++){
    Slot *p=s+j;if(!p->bad&&p->load&&p->copy){
      CirInst *at=p->copy;CirType t=p->load->type;t.align=1;
      *at=(CirInst){.op=CIR_LOAD,.id=p->read_id,.type=t,.a=at->b,.loc=at->loc};
      p->bad=2;admitted++;
    }
  }
  if(admitted)for(size_t b=0;b<fn->len;b++){
    CirBlock *bb=fn->blocks+b;size_t out=0;
    for(size_t k=0;k<bb->len;k++){
      CirInst v=bb->inst[k];
      if((v.op==CIR_LOCAL&&s[v.id].bad==2)||
         (v.op==CIR_LOAD&&s[v.a].bad==2&&s[v.a].read_id==v.id))continue;
      bb->inst[out++]=v;
    }
    bb->len=out;
  }
done:free(s);return admitted;
}
