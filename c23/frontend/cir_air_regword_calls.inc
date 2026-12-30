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

/* Private by-value C objects are stable SSA snapshots, not addresses.
 * Check every use of the entry allocation and its zero-offset aliases.
 * Reject capture, volatile/partial writes and unproved incoming values.
 * The first access must define the whole word; preserve 1/2/4/8-byte
 * external copy reads and stores at their original sequence points. */
typedef struct {
  const unsigned *pred;
  unsigned block,writer;
  uint64_t cval;
  uint8_t width,read,bad,record,zero,is_const,cross;
  uint8_t packed_sub,packed_full,packed_bad,packed_write,packed_record;
  uint8_t can_prove,unproven;
} RegwordUse;
static void regword_note(RegwordUse *p,unsigned b,int valid,int write,int record){
  if(!p->width||p->bad)return;
  ++b; /* CIR block IDs are one-based. */
  if(!valid){p->bad=1;return;}
  if(p->block&&p->block!=b)p->cross=1;
  p->block=b;
  if(write)p->writer=b;
  else{
    /* Accept only a preceding full definition in this block or on a
       bounded chain of sole predecessors. A join, a label, or a writer
       later in traversal order simply misses the optimization. */
    unsigned v=b;
    for(unsigned n=0;n<12&&v&&v!=p->writer;n++)v=p->pred[v];
    if(!v||v!=p->writer){
      if(p->can_prove)p->unproven=1;else p->bad=1;
    }
  }
  p->read|=!write;p->record|=record;
}
/* The linear predecessor fast path cannot prove a private record at a
 * join even when every predecessor initializes it. Only revisit exact
 * full-width, nonescaping objects rejected by that path. Collect first
 * accesses in one CIR scan; then apply the dispatch must-def proof
 * in reverse from reads, avoiding unrelated opcode handlers.
 * Do not change escape, alias, partial-store or ABI admissibility. */
static void prove_regword_joins(Fn *s,RegwordUse *u,RegwordLocal *out){
  enum { MAX_CANDS=512,MAX_CELLS=1u<<23,WORK=1u<<22 };
  const CirFn *f=s->src;
  if(!f->len||f->len>16384||f->next_id>262144)return;
  unsigned ids[MAX_CANDS],n=0;
  for(CirId id=1;id<f->next_id;id++)if(u[id].width&&u[id].read&&u[id].record&&
      u[id].unproven&&!u[id].bad){
    if(n==MAX_CANDS||((size_t)n+1)*f->len>MAX_CELLS)break;
    ids[n++]=id;
  }
  if(!n)return;
  DispatchPredGraph graph={0};
  uint16_t *idx=calloc(f->next_id,sizeof *idx);
  uint8_t *first=calloc((size_t)n*f->len,1),*targets=calloc(f->len,1),*seen=malloc(f->len);
  unsigned *q=malloc(f->len*sizeof *q);
  if(!idx||!first||!targets||!seen||!q)goto done;
  for(unsigned j=0;j<n;j++)idx[ids[j]]=j+1;
  unsigned nt=0;
  /* A source label embedded in a block has another entry position. Such
   * a function is not eligible regardless of the previous planner. */
  for(unsigned b=0;b<f->len;b++)for(size_t k=0;k<f->blocks[b].len;k++){
    const CirInst *i=f->blocks[b].inst+k;
    if(i->op!=CIR_LABEL_MARK&&i->op!=CIR_LABEL_ADDR)continue;
    if((i->op==CIR_LABEL_MARK&&k)||(i->op==CIR_LABEL_ADDR&&(!i->yes||i->yes>f->len)))goto done;
    unsigned t=i->op==CIR_LABEL_MARK?b:i->yes-1;
    if(!targets[t])targets[t]=1,++nt;
  }
  if(!nt||!dispatch_pred_build(f,&graph))goto done;
  /* Record the same access order as regword_note, including the read
   * before the write in a self-copy and aggregate call arguments. */
  for(unsigned b=0;b<f->len;b++)for(size_t k=0;k<f->blocks[b].len;k++){
    const CirInst *i=f->blocks[b].inst+k;
    if(i->id&&out[i->id].root)continue;
#define REGWORD_FIRST(id_,kind_) do { \
      CirId raw=(id_); unsigned j=raw<f->next_id?idx[regword_root(out,raw)]:0; \
      if(j){uint8_t *v=first+(size_t)(j-1)*f->len+b;if(!*v)*v=(kind_);} \
    } while(0)
    if(i->b)REGWORD_FIRST(i->b,2);
    if(i->a)REGWORD_FIRST(i->a,(i->op==CIR_STORE||i->op==CIR_COPY)?1:2);
    for(size_t arg=0;arg<cir_nargs(i);arg++)REGWORD_FIRST(cir_arg(i,arg),2);
#undef REGWORD_FIRST
  }
  unsigned budget=WORK,accepted=0;
  for(unsigned j=0;j<n&&budget;j++){
    if(dispatch_reads_defined(&graph,first+(size_t)j*f->len,targets,seen,q,&budget)){
      u[ids[j]].unproven=0;++accepted;
    }
  }
  if(getenv("AIR_REGWORD_JOIN_TRACE"))fprintf(stderr,"regword join candidates=%u accepted=%u budget=%u\n",n,accepted,budget);
done:
  dispatch_pred_free(&graph);free(idx);free(first);free(targets);free(seen);free(q);
}
static void plan_regword_locals(Fn *s){
  const CirFn *f=s->src;
  bool join_trial=s->dispatch_cfg&&s->dispatch_indirect&&!s->f.x64_cfi&&
                  getenv("AIR_REGWORD_JOIN_TRIAL")!=NULL;
  RegwordUse *u=calloc(f->next_id,sizeof *u);
  RegwordLocal *out=calloc(f->next_id,sizeof *out);
  unsigned *pred=calloc(f->len+1,sizeof *pred);
  if(!u||!out||!pred)goto done;
  /* Every computed-goto destination is a label. Never infer a unique
     predecessor there, even when there is also a direct edge. */
  for(unsigned b=0;b<f->len;b++){
    const CirBlock *bb=f->blocks+b;
    const CirInst *t=bb->inst+bb->len-1;
    if(t->op==CIR_BRANCH||t->op==CIR_JUMP)pred[t->yes]=pred[t->yes]?UINT_MAX:b+1;
    if(t->op==CIR_BRANCH)pred[t->no]=pred[t->no]?UINT_MAX:b+1;
    if(t->op==CIR_SWITCH){
      pred[t->dispatch->fallback]=UINT_MAX;
      for(size_t j=0;j<t->dispatch->count;j++)pred[t->dispatch->cases[j].target]=UINT_MAX;
    }
    for(size_t j=0;j<bb->len;j++){
      const CirInst *i=bb->inst+j;
      if(i->op==CIR_LABEL_MARK)pred[b+1]=UINT_MAX;
      if(i->op==CIR_LABEL_ADDR)pred[i->yes]=UINT_MAX;
      if(cir_opaque_memory_barrier(i)||cir_returns_twice(i)||
         (i->op==CIR_FRAME_ADDRESS&&cir_frame_address_escapes(f)))goto done;
    }
  }
  pred[1]=0;
  for(unsigned b=1;b<=f->len;b++)if(pred[b]==UINT_MAX)pred[b]=0;
  for(unsigned b=0;b<f->len;b++)for(size_t k=0;k<f->blocks[b].len;k++){
    const CirInst *i=f->blocks[b].inst+k;
    if(i->op!=CIR_LOCAL||!i->id||i->hi>8||(i->imm!=1&&i->imm!=2&&i->imm!=4&&i->imm!=8))continue;
    const Value *v=&s->values[i->id];
    if(i->id!=s->return_local&&!v->virtual_local&&!v->scalar_writer&&!v->block_value&&
       (!s->dispatch_word||!s->dispatch_word[i->id].value)){
      u[i->id].width=i->imm;
      u[i->id].pred=pred;
      u[i->id].can_prove=join_trial;
    }
  }
  /* Track constant-offset field pointers (including chained PTRADD(PTRADD(loc,0),off)
     for union/struct members) and aggregate retags. Two passes handle out-of-order blocks. */
  for(unsigned pass=0;pass<2;pass++)
  for(unsigned b=0;b<f->len;b++)for(size_t k=0;k<f->blocks[b].len;k++){
    const CirInst *i=f->blocks[b].inst+k;
    if(!i->id)continue;
    if(i->op==CIR_CONST&&i->type.kind==CIR_INT&&!i->hi){
      u[i->id].is_const=1;u[i->id].cval=i->imm;
      if(!i->imm)u[i->id].zero=1;
      continue;
    }
    if(i->op==CIR_CAST&&i->a&&u[i->a].is_const&&i->type.kind==CIR_INT){
      u[i->id].is_const=1;u[i->id].cval=u[i->a].cval;
      if(!u[i->a].cval)u[i->id].zero=1;
      continue;
    }
    if(out[i->id].root)continue;
    CirId r=regword_root(out,i->a);
    if(!r||!u[r].width)continue;
    uint8_t base_off=out[i->a].root?out[i->a].byte_off:0;
    if(i->op==CIR_PTRADD&&u[i->b].is_const&&i->type.kind==CIR_PTR&&!i->type.flags&&
       u[i->b].cval<u[r].width&&base_off+u[i->b].cval<u[r].width){
      out[i->id].root=r;
      out[i->id].byte_off=(uint8_t)(base_off+u[i->b].cval);
    }else if(i->op==CIR_CAST&&!base_off&&
             ((dispatch_integer_aggregate(i->type)&&i->type.size==u[r].width)||
              (i->type.kind==CIR_PTR&&!i->type.flags))){
      out[i->id].root=r;
      out[i->id].byte_off=0;
    }
  }
  for(unsigned b=0;b<f->len;b++)for(size_t k=0;k<f->blocks[b].len;k++){
    const CirInst *i=f->blocks[b].inst+k;
    if(i->id&&out[i->id].root)continue;
    CirId ra=regword_root(out,i->a),rb=regword_root(out,i->b);
    uint8_t oa=out[i->a].root?out[i->a].byte_off:0;
    uint8_t ob=out[i->b].root?out[i->b].byte_off:0;
    RegwordUse *a=u+ra,*v=u+rb;
    /* A self-copy still observes the preexisting source state. */
    if(v->width){
      bool ok_copy=!i->id&&i->op==CIR_COPY&&!ob&&dispatch_integer_aggregate(i->type)&&
                   i->type.size==v->width;
      bool ok_packed_copy=!i->id&&i->op==CIR_COPY&&!ob&&i->type.kind==CIR_AGG&&
                          !i->type.flags&&i->type.size==v->width;
      regword_note(v,b,ok_copy,0,1);
      if(ok_packed_copy){v->read=1;v->packed_full=1;if(ok_copy)v->packed_record=1;}else v->packed_bad=1;
    }
    if(a->width){
      if(i->op==CIR_COPY){
        bool ok=!i->id&&!oa&&dispatch_integer_aggregate(i->type)&&i->type.size==a->width;
        bool ok_packed=!i->id&&!oa&&i->type.kind==CIR_AGG&&!i->type.flags&&i->type.size==a->width;
        regword_note(a,b,ok,1,1);
        if(ok_packed){a->packed_full=1;a->packed_write=1;if(ok)a->packed_record=1;}else a->packed_bad=1;
      }else if(i->op==CIR_STORE){
        bool type_ok=!i->id&&forwarded_type(i->type)&&i->type.kind!=CIR_FLOAT&&
                     !(i->type.flags&CIR_BOOL)&&!i->type.abi&&
                     same_forwarded_type(i->type,s->values[i->b].type);
        bool full_ok=type_ok&&!oa&&i->type.size==a->width;
        bool sub_ok=type_ok&&i->type.size>0&&(unsigned)oa+i->type.size<=a->width;
        regword_note(a,b,full_ok,1,0);
        if(sub_ok){
          a->packed_write=1;
          if(oa||i->type.size<a->width)a->packed_sub=1;else a->packed_full=1;
        }else a->packed_bad=1;
      }else if(i->op==CIR_LOAD){
        bool type_ok=forwarded_type(i->type)&&i->type.kind!=CIR_FLOAT&&
                     !(i->type.flags&CIR_BOOL)&&!i->type.abi;
        bool zero_ok=type_ok&&!oa&&i->type.size<=a->width;
        bool sub_ok=type_ok&&i->type.size>0&&(unsigned)oa+i->type.size<=a->width;
        regword_note(a,b,zero_ok,0,0);
        if(sub_ok){
          a->read=1;
          if(oa||i->type.size<a->width)a->packed_sub=1;else a->packed_full=1;
        }else a->packed_bad=1;
      }else if(i->op==CIR_RETURN){
        bool ok=!oa&&s->scalar_record_result&&a->width==f->result.size;
        regword_note(a,b,ok,0,1);
        if(ok){a->read=1;a->packed_full=1;a->packed_record=1;}else a->packed_bad=1;
      }else{a->bad=1;a->packed_bad=1;}
    }
    if(i->op==CIR_SELECT){
      CirId ry=regword_root(out,i->yes);
      u[ry].bad=1;u[ry].packed_bad=1;
    }
    const CirAsm *ca=cir_assembly(i);
    if(ca)for(size_t n=0;n<ca->nops;n++){
      CirId r1=regword_root(out,ca->ops[n].address),r2=regword_root(out,ca->ops[n].value);
      u[r1].bad=1;u[r1].packed_bad=1;u[r2].bad=1;u[r2].packed_bad=1;
    }
    AbiBank bank={.gp=bymemory(i->type)&&!air_x87_result_slots(i->type.abi)};
    const CirType *types=cir_arg_types(i);
    for(size_t n=0;n<cir_nargs(i);n++){
      CirId raw_arg=cir_arg(i,n);
      CirId arg=regword_root(out,raw_arg);
      uint8_t oarg=out[raw_arg].root?out[raw_arg].byte_off:0;
      unsigned abi=i->op==CIR_CALL&&types?alloc_regabi(&bank,types[n]):0;
      if(u[arg].width){
        bool ok=!oarg&&i->op==CIR_CALL&&!cir_ms_abi(i)&&!cir_variadic(i)&&
          !cir_returns_twice(i)&&!(i->call_flags&(CIR_CALL_NO_PROTOTYPE|CIR_CALL_PRESERVE_NONE|CIR_CALL_MUSTTAIL))&&types&&abi==AIR_ABI_INTEGER&&
          dispatch_integer_aggregate(types[n])&&types[n].size==u[arg].width;
        regword_note(&u[arg],b,ok,0,1);
        if(ok){u[arg].read=1;u[arg].packed_full=1;u[arg].packed_record=1;}else u[arg].packed_bad=1;
      }
    }
  }
  if(join_trial)prove_regword_joins(s,u,out);
  for(CirId id=1;id<f->next_id;id++){
    bool orig_ok=u[id].width&&u[id].read&&u[id].record&&!u[id].bad&&!u[id].unproven;
    /* Promote non-escaping 2/4/8-byte unions/packed structs that mix sub-field
       and full-word accesses (e.g. RGBA unions) into a zero-initialized AirVar
       to eliminate partial-store-to-full-load forwarding stalls. */
    bool packed_ok=!orig_ok&&!f->ms_abi&&!s->debug&&u[id].width>=2&&u[id].read&&
                   u[id].packed_sub&&u[id].packed_full&&!u[id].packed_bad;
    /* Promote non-escaping 1/2/4/8-byte full-word integer aggregates across
       joins (e.g. _PyStackRef locals conditionally updated before a by-value
       call) into a zero-initialized AirVar so x64ra keeps them in registers. */
    bool join_ok=!orig_ok&&!packed_ok&&!f->ms_abi&&s->dispatch_cfg&&u[id].width&&u[id].read&&
                 u[id].packed_write&&u[id].packed_record&&u[id].packed_full&&
                 !u[id].packed_sub&&!u[id].packed_bad;
    if(!orig_ok&&!packed_ok&&!join_ok)continue;
    Value *v=&s->values[id];v->fixed_frame=v->exported=false;v->private_bytes=0;
    if(packed_ok||join_ok||u[id].cross){v->virtual_local=true;out[id].slot=id;}
    if(packed_ok||join_ok)out[id].init_zero=1;
    out[id].width=u[id].width;++s->raw_locals;
  }
  for(CirId id=1;id<f->next_id;id++)if(out[id].root){
    if(out[out[id].root].width)s->values[id].exported=false;
    else { out[id].root=0; out[id].byte_off=0; }
  }
  if(s->raw_locals){s->regword_local=out;out=NULL;}
done:
  free(pred);free(out);free(u);
}
