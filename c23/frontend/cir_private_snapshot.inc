/* Lower private 1/2/4/8-byte struct/union locals whose copies are all
 * full-width non-volatile CIR_COPY into direct scalar CIR_LOAD + CIR_STORE
 * pairs so scoped mem2reg, dispatch homes, and local store forwarding can
 * promote them (e.g. CPython _PyStackRef and _Py_BackoffCounter) to registers. */
static unsigned cir_scalarize_word_copies(CirFn *fn) {
  typedef struct { CirType ty; uint8_t bytes, bad, has_ty, has_copy; } WSlot;
  if(!fn||!fn->len||fn->len>8192||fn->next_id<=1||fn->next_id>262144||
     fn->ms_abi||fn->has_alloca||fn->gnu_setjmp||fn->has_musttail||
     fn->noipa||fn->preserve_none) return 0;
  bool any_copy=false;
  for(size_t b=0;b<fn->len;b++)for(size_t k=0;k<fn->blocks[b].len;k++){
    const CirInst *i=fn->blocks[b].inst+k;
    if(i->op==CIR_ASM||i->op==CIR_RETURN_ADDRESS||
       i->op==CIR_GNU_LONGJMP||cir_returns_twice(i))return 0;
    if(i->op==CIR_COPY&&(i->type.size==1||i->type.size==2||i->type.size==4||i->type.size==8))
      any_copy=true;
  }
  if(!any_copy||cir_frame_address_escapes(fn))return 0;
  CirId max_id=fn->next_id;
  WSlot *s=calloc(max_id,sizeof *s);
  CirId *root=calloc(max_id,sizeof *root);
  uint8_t *is_zero=calloc(max_id,1);
  if(!s||!root||!is_zero){free(s);free(root);free(is_zero);return 0;}
  for(size_t j=0;j<fn->ninline_homes;j++){
    CirId id=fn->inline_homes[j];if(id<max_id)s[id].bad=1;
  }
  for(size_t b=0;b<fn->len;b++)for(size_t k=0;k<fn->blocks[b].len;k++){
    const CirInst *i=fn->blocks[b].inst+k;
    if(!i->id||i->id>=max_id)continue;
    if(i->op==CIR_LOCAL&&i->hi<=8&&(i->imm==1||i->imm==2||i->imm==4||i->imm==8)){
      s[i->id].bytes=(uint8_t)i->imm;root[i->id]=i->id;
    }else if(i->op==CIR_CONST&&i->imm==0&&i->type.kind==CIR_INT){
      is_zero[i->id]=1;
    }
  }
  for(unsigned pass=0;pass<2;pass++){
    bool progress=false;
    for(size_t b=0;b<fn->len;b++)for(size_t k=0;k<fn->blocks[b].len;k++){
      const CirInst *i=fn->blocks[b].inst+k;
      if(!i->id||i->id>=max_id||root[i->id])continue;
      if(i->op==CIR_PTRADD&&i->a<max_id&&root[i->a]&&i->b<max_id&&is_zero[i->b]){
        root[i->id]=root[i->a];progress=true;
      }else if(i->op==CIR_CAST&&(i->type.kind==CIR_PTR||i->type.kind==CIR_AGG)&&
               i->a<max_id&&root[i->a]){
        root[i->id]=root[i->a];progress=true;
      }
    }
    if(!progress)break;
  }
#define WS_BAD(id_) do{CirId q_=(id_);if(q_&&q_<max_id&&root[q_])s[root[q_]].bad=1;}while(0)
  for(size_t b=0;b<fn->len;b++)for(size_t k=0;k<fn->blocks[b].len;k++){
    const CirInst *i=fn->blocks[b].inst+k;
    if(i->op==CIR_LOCAL)continue;
    if((i->op==CIR_PTRADD||i->op==CIR_CAST)&&i->id&&i->id<max_id&&root[i->id]){
      WS_BAD(i->b);continue;
    }
    if(i->op==CIR_LOAD||i->op==CIR_STORE){
      if(i->op==CIR_STORE)WS_BAD(i->b);
      CirId r=(i->a&&i->a<max_id)?root[i->a]:0;
      if(r&&!s[r].bad){
        if((i->op==CIR_LOAD&&!i->id)||
           (i->type.flags&(CIR_VOLATILE|CIR_ATOMIC|CIR_SEG_MASK))||
           !forwarded_type(i->type)||i->type.abi||i->type.kind==CIR_FLOAT||
           i->type.size!=s[r].bytes){
          s[r].bad=1;
        }else if(!s[r].has_ty){
          s[r].ty=i->type;s[r].has_ty=1;
        }else if(!same_forwarded_type(s[r].ty,i->type)){
          s[r].bad=1;
        }
      }
      continue;
    }
    if(i->op==CIR_COPY){
      CirId ra=(i->a&&i->a<max_id)?root[i->a]:0;
      CirId rb=(i->b&&i->b<max_id)?root[i->b]:0;
      if(!ra&&!rb)continue;
      bool ok=!i->id&&i->type.kind==CIR_AGG&&!(i->type.flags&(CIR_VOLATILE|CIR_ATOMIC|CIR_SEG_MASK));
      if(ra){
        if(!ok||i->type.size!=s[ra].bytes)s[ra].bad=1;
        else if(!s[ra].bad)s[ra].has_copy=1;
      }
      if(rb){
        if(!ok||i->type.size!=s[rb].bytes)s[rb].bad=1;
        else if(!s[rb].bad)s[rb].has_copy=1;
      }
      continue;
    }
    WS_BAD(i->a);WS_BAD(i->b);
    if(i->op==CIR_SELECT)WS_BAD(i->yes);
    for(size_t j=0;j<cir_nargs(i);j++)WS_BAD(cir_arg(i,j));
    const CirAsm *ca=cir_assembly(i);
    if(ca)for(size_t j=0;j<ca->nops;j++){WS_BAD(ca->ops[j].address);WS_BAD(ca->ops[j].value);}
  }
#undef WS_BAD
  for(CirId id=1;id<max_id;id++){
    if(s[id].bytes&&!s[id].bad&&s[id].has_copy&&!s[id].has_ty){
      unsigned w=s[id].bytes;
      s[id].ty=(CirType){.kind=CIR_INT,.flags=CIR_UNSIGNED,.bits=w*8u,.size=w,.align=w};
      s[id].has_ty=1;
    }
  }
  /* Reject copy-between-candidates with mismatched scalar types. */
  for(size_t b=0;b<fn->len;b++)for(size_t k=0;k<fn->blocks[b].len;k++){
    const CirInst *i=fn->blocks[b].inst+k;
    if(i->op!=CIR_COPY)continue;
    CirId ra=(i->a&&i->a<max_id)?root[i->a]:0;
    CirId rb=(i->b&&i->b<max_id)?root[i->b]:0;
    bool aa=ra&&!s[ra].bad&&s[ra].has_copy;
    bool ab=rb&&!s[rb].bad&&s[rb].has_copy;
    if(aa&&ab&&ra!=rb&&!same_forwarded_type(s[ra].ty,s[rb].ty)){
      s[ra].bad=1;s[rb].bad=1;
    }
  }
  unsigned admitted=0;
  for(CirId id=1;id<max_id;id++)
    if(s[id].bytes&&!s[id].bad&&s[id].has_copy)admitted++;
  if(!admitted){free(s);free(root);free(is_zero);return 0;}

  size_t *extra=calloc(fn->len,sizeof *extra);
  if(!extra){free(s);free(root);free(is_zero);return 0;}
  size_t total_extra=0;
  for(size_t b=0;b<fn->len;b++){
    const CirBlock *bb=&fn->blocks[b];
    for(size_t k=0;k<bb->len;k++){
      const CirInst *i=bb->inst+k;
      if(i->op!=CIR_COPY)continue;
      CirId ra=(i->a&&i->a<max_id)?root[i->a]:0;
      CirId rb=(i->b&&i->b<max_id)?root[i->b]:0;
      bool aa=ra&&!s[ra].bad&&s[ra].has_copy;
      bool ab=rb&&!s[rb].bad&&s[rb].has_copy;
      if((aa||ab)&&!(aa&&ab&&ra==rb)){extra[b]++;total_extra++;}
    }
  }
  if(total_extra>UINT32_MAX-fn->next_id){
    free(extra);free(s);free(root);free(is_zero);return 0;
  }
  for(size_t b=0;b<fn->len;b++){
    if(extra[b]&&!cir_sroa_reserve(&fn->blocks[b],extra[b])){
      free(extra);free(s);free(root);free(is_zero);return 0;
    }
  }
  for(size_t b=0;b<fn->len;b++){
    CirBlock *bb=&fn->blocks[b];
    size_t ex=extra[b];
    if(ex)memmove(bb->inst+ex,bb->inst,bb->len*sizeof *bb->inst);
    size_t out=0;
    for(size_t k=0;k<bb->len;k++){
      CirInst v=bb->inst[ex+k];
      if(v.op==CIR_LOCAL&&v.id&&v.id<max_id&&!s[v.id].bad&&s[v.id].has_copy){
        v.subop=(uint8_t)((v.subop&~CIR_LOCAL_ADDR_TAKEN)|CIR_LOCAL_NO_ESCAPE|CIR_LOCAL_SCALAR);
        bb->inst[out++]=v;continue;
      }
      if((v.op==CIR_PTRADD||v.op==CIR_CAST)&&v.id&&v.id<max_id&&
         root[v.id]&&root[v.id]!=v.id&&!s[root[v.id]].bad&&s[root[v.id]].has_copy){
        continue;
      }
      if((v.op==CIR_LOAD||v.op==CIR_STORE)&&v.a&&v.a<max_id&&
         root[v.a]&&!s[root[v.a]].bad&&s[root[v.a]].has_copy){
        v.a=root[v.a];
        bb->inst[out++]=v;continue;
      }
      if(v.op==CIR_COPY){
        CirId ra=(v.a&&v.a<max_id)?root[v.a]:0;
        CirId rb=(v.b&&v.b<max_id)?root[v.b]:0;
        bool aa=ra&&!s[ra].bad&&s[ra].has_copy;
        bool ab=rb&&!s[rb].bad&&s[rb].has_copy;
        if(aa||ab){
          if(aa&&ab&&ra==rb)continue;
          CirType ty=aa?s[ra].ty:s[rb].ty;
          CirType lty=ty; if(!ab)lty.align=1;
          CirType sty=ty; if(!aa)sty.align=1;
          CirId tid=fn->next_id++;
          bb->inst[out++]=(CirInst){.op=CIR_LOAD,.id=tid,.type=lty,.a=ab?rb:v.b,.loc=v.loc};
          bb->inst[out++]=(CirInst){.op=CIR_STORE,.type=sty,.a=aa?ra:v.a,.b=tid,.loc=v.loc};
          continue;
        }
      }
      bb->inst[out++]=v;
    }
    bb->len=out;
  }
  free(extra);free(s);free(root);free(is_zero);
  return admitted;
}

/* Replace a private memcpy temporary followed by an integer read with the
 * snapshot itself. Read the source AT THE COPY, not at the later use:
 * arbitrary intervening stores/calls may change the source bytes. We do not
 * assume alignment, effective type or a no-alias relationship at the source. */
static unsigned cir_private_snapshot(CirFn *fn) {
  typedef struct { unsigned block, read_id; uint8_t bytes, bad; CirInst *copy,*load; } Slot;
  if(!fn||!fn->len||fn->len>8192||fn->next_id>262144||fn->ms_abi||fn->has_alloca||
     fn->gnu_setjmp||fn->has_musttail||fn->noipa||fn->preserve_none) return 0;
  bool any=false;
  for(size_t b=0;b<fn->len&&!any;b++)for(size_t k=0;k<fn->blocks[b].len;k++){
    const CirInst *i=fn->blocks[b].inst+k;
    if(i->op==CIR_COPY&&i->type.size<=8){any=true;break;}
  }
  if(!any||cir_frame_address_escapes(fn))return 0;
  Slot *s=calloc(fn->next_id,sizeof *s);
  if(!s)return 0;
  unsigned admitted=0;
  for(size_t j=0;j<fn->ninline_homes;j++){
    CirId id=fn->inline_homes[j];if(id<fn->next_id)s[id].bad=1;
  }
  for(size_t b=0;b<fn->len;b++)for(size_t k=0;k<fn->blocks[b].len;k++){
    const CirInst *i=fn->blocks[b].inst+k;
    if(i->op==CIR_ASM||i->op==CIR_RETURN_ADDRESS||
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
