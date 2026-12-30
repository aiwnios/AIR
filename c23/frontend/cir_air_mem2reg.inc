/* C-only, opt-in. A proven scalar object becomes a compiler-owned virtual
 * slot. AIR's existing allocation handles cross-block values; there is no
 * physical frame aliasing assumption or change to AIR's ABI. */
static void plan_scalar_mem2reg(Fn *s) {
  enum { LIMIT=64 };
  const CirFn *c=s->src;
  if(!c->len||c->len>LIMIT||c->next_id>4096)return;
  Value *values=s->values;
  Value *locals[LIMIT];
  CirType types[LIMIT]={{0}};
  unsigned count=0;
  for(unsigned id=1;id<c->next_id;++id) {
    Value *v=&values[id];
    if(!v->private_bytes||v->scalar_writer||v->block!=1)continue;
    if(count==LIMIT)return;
    v->var=count;
    locals[count++]=v;
  }
  if(!count)return;
  uint64_t all=count==64?UINT64_MAX:((UINT64_C(1)<<count)-1);
  uint64_t candidates=all, reads=0;
  uint64_t pred[LIMIT]={0}, succ[LIMIT]={0}, defs[LIMIT]={0}, needs[LIMIT]={0};

  for(unsigned b=0;b<c->len;++b){
    const CirBlock *block=&c->blocks[b];
    const CirInst *term=&block->inst[block->len-1];
    if(term->op==CIR_BRANCH||term->op==CIR_JUMP){
      succ[b]|=UINT64_C(1)<<(term->yes-1);
      if(term->op==CIR_BRANCH)succ[b]|=UINT64_C(1)<<(term->no-1);
    }else if(term->op!=CIR_RETURN&&term->op!=CIR_UNREACHABLE&&term->op!=CIR_SOURCE_UNREACHABLE)
      return; /* No indirect, exceptional, or switch edges in this tier. */
    for(uint64_t e=succ[b];e;e&=e-1)
      pred[__builtin_ctzll(e)]|=UINT64_C(1)<<b;
    for(size_t j=0;j<block->len;++j){
      const CirInst *i=&block->inst[j];
      /* An ordinary private direct call does not receive a candidate's
       * address: local_use checked *every* CIR operand, including call
       * arguments. AIR virtual slots have function-local identity, and
       * AIR's x64 allocator owns their call-preserved homes. Never infer
       * this guarantee for interposable, indirect or returns-twice calls. */
      /* Verified AIRBC calls are internal and word-only. No callee can
         access a promoted local or the caller's separate VM frame. */
      if((i->op==CIR_CALL&&((s->target!=CIR_TARGET_AIRBC&&!cir_private_direct_call(i))||
                            cir_returns_twice(i)))||
         (i->op==CIR_TLS_ADDR&&!s->tls_exec_mode))return;
      if(i->op!=CIR_LOAD&&i->op!=CIR_STORE)continue;
      Value *v=&values[i->a];
      if(!v->private_bytes||v->block!=1||v->scalar_writer)continue;
      unsigned k=v->var;
      uint64_t bit=UINT64_C(1)<<k;
      if(!(candidates&bit))continue;
      if((types[k].kind&&!same_forwarded_type(types[k],i->type))||
         (i->op==CIR_STORE&&!same_forwarded_type(i->type,values[i->b].type))){
        candidates&=~bit;
        continue;
      }
      types[k]=i->type;
      if(i->op==CIR_STORE)defs[b]|=bit;
      else {
        reads|=bit;
        if(!(defs[b]&bit))needs[b]|=bit;
      }
    }
  }

  /* Definite assignment: an incoming value must be available on every
   * reachable predecessor. In particular a loop backedge cannot supply the
   * first iteration's initializer. Unreachable block loads stay in memory. */
  uint64_t reached=0, work=1;
  while(work){
    unsigned b=(unsigned)__builtin_ctzll(work);
    uint64_t bit=UINT64_C(1)<<b;
    reached|=bit;
    work=((work&~bit)|succ[b])&~reached;
  }
  uint64_t in[LIMIT]={0}, out[LIMIT];
  for(unsigned b=0;b<c->len;++b)out[b]=b?all:defs[b];
  bool changed=true;
  for(unsigned pass=0;changed&&pass<=c->len;++pass){
    changed=false;
    for(unsigned b=1;b<c->len;++b){
      if(!(reached&(UINT64_C(1)<<b)))continue;
      uint64_t both=all;
      for(uint64_t e=pred[b]&reached;e;e&=e-1)both&=out[__builtin_ctzll(e)];
      in[b]=both;
      both|=defs[b];
      changed|=out[b]!=both;
      out[b]=both;
    }
  }
  if(changed)return;
  for(unsigned b=0;b<c->len;++b)
    candidates&=~(needs[b]&~in[b]);
  candidates&=reads;
  for(uint64_t bits=candidates;bits;bits&=bits-1){
    unsigned k=(unsigned)__builtin_ctzll(bits);
    Value *v=locals[k];
    v->type=types[k]; /* The only remaining uses consume the object value. */
    v->exported=false;
    v->virtual_local=true;
    s->promoted_locals++;
  }
}
