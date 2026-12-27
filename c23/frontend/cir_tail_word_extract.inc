/* One private integer word, written in full and then read as unsigned bytes
 * from constant offsets in the same basic block. The pointer-use proof is
 * whole-function; no external memory access moves or vanishes. */
static CirId tail_word_base(const CirInst *const *defs,CirId id,unsigned *off,unsigned depth){
  if(!id||!depth)return 0;
  const CirInst *i=defs[id];if(!i||i->type.kind!=CIR_PTR)return 0;
  if(i->op==CIR_LOCAL&&(i->imm==2||i->imm==4||i->imm==8)&&i->hi<=8)return id;
  if(i->op==CIR_CAST&&i->a&&defs[i->a]&&defs[i->a]->type.kind==CIR_PTR)
    return tail_word_base(defs,i->a,off,depth-1);
  if(i->op!=CIR_PTRADD||!i->a||!i->b)return 0;
  const CirInst *k=defs[i->b];
  if(!k||k->op!=CIR_CONST||k->imm>7||*off+k->imm>7)return 0;
  *off+=(unsigned)k->imm;return tail_word_base(defs,i->a,off,depth-1);
}
static void tail_word_plan(Fn *s){
  const CirFn *f=s->src;
  if(!s->tail_word_requested||!s->forward_local_stores||!s->scoped_mem2reg||!s->rematerialize_frame||s->target!=CIR_TARGET_X86_64||
     !f->has_musttail||!f->preserve_none||s->llvm_module||f->ms_abi||f->has_alloca||f->gnu_setjmp||f->noipa||
     f->len>512||f->next_id>8192)return;
  size_t nv=f->next_id;
  const CirInst **defs=calloc(nv,sizeof *defs);CirId *root=calloc(nv,sizeof *root);
  CirId *last=calloc(nv,sizeof *last);uint8_t *off=calloc(nv,1),*bad=calloc(nv,1),*mask=calloc(nv,1);
  uint16_t *epoch=calloc(nv,sizeof *epoch);
  if(!defs||!root||!last||!off||!bad||!mask||!epoch)goto done;
  for(size_t b=0;b<f->len;b++)for(size_t n=0;n<f->blocks[b].len;n++){
    const CirInst *i=&f->blocks[b].inst[n];if(i->id)defs[i->id]=i;
    if(cir_opaque_memory_barrier(i)||cir_returns_twice(i)||i->op==CIR_FRAME_ADDRESS||
       i->op==CIR_RETURN_ADDRESS||i->op==CIR_GNU_SETJMP||i->op==CIR_GNU_LONGJMP||i->op==CIR_LABEL_ADDR||
       i->op==CIR_LABEL_MARK||i->op==CIR_INDIRECT_JUMP)goto done;
  }
  for(CirId id=1;id<nv;id++){unsigned o=0;root[id]=tail_word_base(defs,id,&o,8);off[id]=(uint8_t)o;}
  for(size_t b=0;b<f->len;b++){
    for(size_t n=0;n<f->blocks[b].len;n++){
      const CirInst *i=&f->blocks[b].inst[n];CirId a=root[i->a],v=root[i->b];
      if(v)bad[v]=1;
      if(i->op==CIR_SELECT&&root[i->yes])bad[root[i->yes]]=1;
      for(size_t j=0;j<cir_nargs(i);j++){CirId r=root[cir_arg(i,j)];if(r)bad[r]=1;}
      if(!a)continue;
      unsigned o=off[i->a],size=(unsigned)defs[a]->imm;
      if(i->op==CIR_PTRADD||i->op==CIR_CAST){if(root[i->id]!=a)bad[a]=1;continue;}
      if(i->op==CIR_STORE&&i->type.kind==CIR_INT&&i->type.flags==CIR_UNSIGNED&&
         !o&&i->type.bits==size*8&&i->b&&defs[i->b]&&defs[i->b]->type.kind==CIR_INT&&
         defs[i->b]->type.bits==i->type.bits){last[a]=i->b;epoch[a]=(uint16_t)(b+1);continue;}
      if(i->op==CIR_LOAD&&i->type.kind==CIR_INT&&i->type.flags==CIR_UNSIGNED&&
         i->type.bits==8&&o<size&&epoch[a]==b+1){mask[a]|=(uint8_t)(1u<<o);continue;}
      bad[a]=1;
    }
  }
  unsigned count=0;
  for(CirId id=1;id<nv;id++)count+=!bad[id]&&__builtin_popcount(mask[id])>=2;
  if(!count)goto done;
  s->tail_source=fe_alloc(nv*sizeof *s->tail_source);s->tail_shift=fe_alloc(nv);s->tail_no_store=fe_alloc(nv);
  for(size_t b=0;b<f->len;b++){
    for(size_t n=0;n<f->blocks[b].len;n++){
      const CirInst *i=&f->blocks[b].inst[n];CirId a=root[i->a];
      if(!a||bad[a]||__builtin_popcount(mask[a])<2)continue;
      if(i->op==CIR_STORE){last[a]=i->b;s->tail_no_store[i->a]=1;}
      if(i->op==CIR_LOAD){s->tail_source[i->id]=last[a];s->tail_shift[i->id]=(uint8_t)(8*off[i->a]);}
    }
  }
  s->tail_word_objects=count;
done:free(defs);free(root);free(last);free(off);free(bad);free(mask);free(epoch);
}
