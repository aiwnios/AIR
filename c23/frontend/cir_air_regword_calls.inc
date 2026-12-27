static bool dispatch_integer_aggregate(CirType t){
  return t.kind==CIR_AGG&&t.abi==AIR_ABI_INTEGER&&!t.flags&&
    t.align&&t.align<=8&&(t.size==1||t.size==2||t.size==4||t.size==8);
}

/* Treat only the native register carrier as a word. The CIR declaration
 * and its callee keep their aggregate ABI, including independent TUs.
 * A consumer can observe exactly the low object bytes (physical copy or
 * load), or the same one register-class, register-passed by-value argument.
 * All other uses, including pointer arguments and spills to the stack ABI,
 * still materialize the normal addressable result object. */
static void plan_dispatch_raw_returns(Fn *s){
  const CirFn *f=s->src;
  if(f->preserve_none||f->has_musttail)return;
  uint8_t *allow=calloc(f->next_id,1);
  if(!allow)return;
  /* Capture a register-class by-value parameter only when there is one
     logical CIR binding and the ABI actually assigned it to a GP register.
     Arguments overflowing the GP bank still need their stack address. */
  uint64_t register_params=0,seen_params=0,duplicate=0;
  AbiBank incoming={.gp=bymemory(f->result)&&!air_x87_result_slots(f->result.abi)};
  for(size_t p=0;p<f->nparams;p++){
    unsigned abi=alloc_regabi(&incoming,f->params[p]);
    if(p<64&&abi==AIR_ABI_INTEGER&&dispatch_integer_aggregate(f->params[p]))
      register_params|=UINT64_C(1)<<p;
  }
  for(unsigned b=0;b<f->len;b++)for(size_t k=0;k<f->blocks[b].len;k++){
    const CirInst *i=f->blocks[b].inst+k;
    if(i->op==CIR_PARAM&&i->id&&i->imm<64&&(register_params&(UINT64_C(1)<<i->imm))&&
       dispatch_integer_aggregate(i->type)&&i->type.size==f->params[i->imm].size){
      uint64_t bit=UINT64_C(1)<<i->imm;duplicate|=seen_params&bit;seen_params|=bit;
      allow[i->id]=(uint8_t)i->type.size;
    }
    if(i->op==CIR_CALL&&i->id&&dispatch_integer_aggregate(i->type)&&
       !cir_ms_abi(i)&&!cir_variadic(i)&&!(i->call_flags&(CIR_CALL_NO_PROTOTYPE|CIR_CALL_PRESERVE_NONE|CIR_CALL_MUSTTAIL))&&!cir_returns_twice(i)&&
       !s->values[i->id].sret_dest&&!s->values[i->id].align_call_result)
      allow[i->id]=(uint8_t)i->type.size;
  }
  for(unsigned b=0;b<f->len;b++)for(size_t k=0;k<f->blocks[b].len;k++){
    const CirInst *i=f->blocks[b].inst+k;
    bool forwarded_return=i->op==CIR_RETURN&&s->scalar_record_result&&i->a&&
      s->values[i->a].block==b+1&&allow[i->a]==f->result.size;
    if(i->a&&allow[i->a]&&!forwarded_return&&!(i->op==CIR_LOAD&&s->values[i->a].block==b+1&&
       forwarded_type(i->type)&&i->type.kind!=CIR_FLOAT&&!i->type.abi&&
       i->type.size<=allow[i->a]))allow[i->a]=0;
    if(i->b&&allow[i->b] && !(i->op==CIR_COPY&&s->values[i->b].block==b+1&&
       dispatch_integer_aggregate(i->type)&&i->type.size==allow[i->b]))allow[i->b]=0;
    if(i->op==CIR_SELECT)allow[i->yes]=0;
    AbiBank bank={.gp=bymemory(i->type)&&!air_x87_result_slots(i->type.abi)};
    const CirType *types=cir_arg_types(i);
    for(size_t n=0;n<cir_nargs(i);n++){
      unsigned arg=cir_arg(i,n);
      unsigned abi=i->op==CIR_CALL&&types?alloc_regabi(&bank,types[n]):0;
      if(allow[arg] && !(i->op==CIR_CALL&&!cir_ms_abi(i)&&!cir_variadic(i)&&!(i->call_flags&(CIR_CALL_NO_PROTOTYPE|CIR_CALL_PRESERVE_NONE|CIR_CALL_MUSTTAIL))&&
         !cir_returns_twice(i)&&types&&abi==AIR_ABI_INTEGER&&s->values[arg].block==b+1&&
         dispatch_integer_aggregate(types[n])&&types[n].size==allow[arg]))allow[arg]=0;
    }
  }
  for(unsigned b=0;b<f->len;b++)for(size_t k=0;k<f->blocks[b].len;k++){
    const CirInst *i=f->blocks[b].inst+k;
    if(!i->id||!allow[i->id])continue;
    if(i->op==CIR_PARAM){
      uint64_t bit=UINT64_C(1)<<i->imm;
      if(duplicate&bit)allow[i->id]=0;else s->raw_param_mask|=bit;
    }else ++s->raw_calls;
  }
  if(s->raw_calls||s->raw_param_mask)s->dispatch_raw_call=allow;else free(allow);
}

/* Block-local by-value C objects are stable SSA snapshots, not addresses.
 * Check every use of the entry allocation and its zero-offset aliases.
 * Reject capture, volatile/partial writes, and inter-block lifetimes.
 * The first access must define the whole word; preserve 1/2/4/8-byte
 * external copy reads and stores at their original sequence points. */
typedef struct {unsigned block;uint8_t width,defined,read,bad,record,zero;} RegwordUse;
static void regword_note(RegwordUse *p,unsigned b,int valid,int write,int record){
  if(!p->width||p->bad)return;
  if(!valid||(p->block&&p->block!=b+1)||(!write&&!p->defined)){p->bad=1;return;}
  p->block=b+1;p->defined|=write;p->read|=!write;p->record|=record;
}
static void plan_regword_locals(Fn *s){
  const CirFn *f=s->src;
  if(f->preserve_none||f->has_musttail)return;
  RegwordUse *u=calloc(f->next_id,sizeof *u);
  RegwordLocal *out=calloc(f->next_id,sizeof *out);
  if(!u||!out)goto done;
  for(size_t k=0;k<f->blocks[0].len;k++){
    const CirInst *i=f->blocks[0].inst+k;
    if(i->op!=CIR_LOCAL||!i->id||i->hi>8||(i->imm!=1&&i->imm!=2&&i->imm!=4&&i->imm!=8))continue;
    const Value *v=&s->values[i->id];
    if(i->id!=s->return_local&&!v->virtual_local&&!v->entry_writer&&!v->block_value&&
       (!s->dispatch_word||!s->dispatch_word[i->id].value))u[i->id].width=i->imm;
  }
  /* A first-field address and the aggregate retag of an inline return
     slot name the same bytes. Collect these before checking uses, since
     blocks need not appear in dominance order. Only follow direct roots. */
  for(unsigned b=0;b<f->len;b++)for(size_t k=0;k<f->blocks[b].len;k++){
    const CirInst *i=f->blocks[b].inst+k;
    if(i->op==CIR_CONST&&i->type.kind==CIR_INT&&!i->imm&&!i->hi)u[i->id].zero=1;
    if(!i->id||!u[i->a].width)continue;
    if((i->op==CIR_PTRADD&&u[i->b].zero&&i->type.kind==CIR_PTR&&!i->type.flags)||
       (i->op==CIR_CAST&&dispatch_integer_aggregate(i->type)&&i->type.size==u[i->a].width))
      out[i->id].root=i->a;
  }
  for(unsigned b=0;b<f->len;b++)for(size_t k=0;k<f->blocks[b].len;k++){
    const CirInst *i=f->blocks[b].inst+k;
    if(i->id&&out[i->id].root)continue;
    RegwordUse *a=u+regword_root(out,i->a),*v=u+regword_root(out,i->b);
    /* A self-copy still observes the preexisting source state. */
    if(v->width)regword_note(v,b,!i->id&&i->op==CIR_COPY&&dispatch_integer_aggregate(i->type)&&
                               i->type.size==v->width,0,1);
    if(a->width){
      if(i->op==CIR_COPY)
        regword_note(a,b,!i->id&&dispatch_integer_aggregate(i->type)&&i->type.size==a->width,1,1);
      else if(i->op==CIR_STORE)
        regword_note(a,b,!i->id&&forwarded_type(i->type)&&i->type.kind!=CIR_FLOAT&&!i->type.abi&&
                     i->type.size==a->width&&same_forwarded_type(i->type,s->values[i->b].type),1,0);
      else if(i->op==CIR_LOAD)
        regword_note(a,b,forwarded_type(i->type)&&i->type.kind!=CIR_FLOAT&&!i->type.abi&&
                     i->type.size<=a->width,0,0);
      else if(i->op==CIR_RETURN)
        regword_note(a,b,s->scalar_record_result&&a->width==f->result.size,0,1);
      else a->bad=1;
    }
    if(i->op==CIR_SELECT)u[regword_root(out,i->yes)].bad=1;
    AbiBank bank={.gp=bymemory(i->type)&&!air_x87_result_slots(i->type.abi)};
    const CirType *types=cir_arg_types(i);
    for(size_t n=0;n<cir_nargs(i);n++){
      CirId arg=regword_root(out,cir_arg(i,n));
      unsigned abi=i->op==CIR_CALL&&types?alloc_regabi(&bank,types[n]):0;
      if(u[arg].width)regword_note(&u[arg],b,i->op==CIR_CALL&&!cir_ms_abi(i)&&!cir_variadic(i)&&
        !cir_returns_twice(i)&&!(i->call_flags&(CIR_CALL_NO_PROTOTYPE|CIR_CALL_PRESERVE_NONE|CIR_CALL_MUSTTAIL))&&types&&abi==AIR_ABI_INTEGER&&
        dispatch_integer_aggregate(types[n])&&types[n].size==u[arg].width,0,1);
    }
  }
  for(CirId id=1;id<f->next_id;id++)if(u[id].width&&u[id].read&&u[id].record&&!u[id].bad){
    Value *v=&s->values[id];v->fixed_frame=v->exported=false;v->private_bytes=0;
    out[id].width=u[id].width;++s->raw_locals;
  }
  for(CirId id=1;id<f->next_id;id++)if(out[id].root){
    if(out[out[id].root].width)s->values[id].exported=false;
    else out[id].root=0;
  }
  if(s->raw_locals){s->regword_local=out;out=NULL;}
done:
  free(out);free(u);
}
