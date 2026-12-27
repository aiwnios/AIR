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
  for(unsigned b=0;b<f->len;b++)for(size_t k=0;k<f->blocks[b].len;k++){
    const CirInst *i=f->blocks[b].inst+k;
    if(i->op==CIR_CALL&&i->id&&dispatch_integer_aggregate(i->type)&&
       !cir_ms_abi(i)&&!cir_variadic(i)&&!(i->call_flags&(CIR_CALL_NO_PROTOTYPE|CIR_CALL_PRESERVE_NONE|CIR_CALL_MUSTTAIL))&&!cir_returns_twice(i)&&
       !s->values[i->id].sret_dest&&!s->values[i->id].align_call_result)
      allow[i->id]=(uint8_t)i->type.size;
  }
  for(unsigned b=0;b<f->len;b++)for(size_t k=0;k<f->blocks[b].len;k++){
    const CirInst *i=f->blocks[b].inst+k;
    if(i->a&&allow[i->a] && !(i->op==CIR_LOAD&&s->values[i->a].block==b+1&&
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
  for(CirId id=1;id<f->next_id;id++)s->raw_calls+=!!allow[id];
  if(s->raw_calls)s->dispatch_raw_call=allow;else free(allow);
}
