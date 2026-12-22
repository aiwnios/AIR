/* Experimental bounded C object promotion. Only private, full-width entry
 * locals with a definition on every reachable read path and no live value
 * across any call are considered. No changes to unrelated memory operations.
 * Opaque control, debug/unwind and unsupported source ops are filtered before
 * this planner. No mutations to Fn until all allocation/CFG checks succeed. */
static void plan_scoped_mem2reg(Fn *s) {
  enum { MAX_BLOCKS=1024, MAX_VALUES=65536, MAX_SLOTS=2048, MAX_EDGES=4096,
         MAX_PASSES=64, WORDS=MAX_SLOTS/64 };
  typedef uint64_t Bits[WORDS];
  typedef struct { unsigned from, to, next_out, next_in; } Edge;
  typedef struct {
    unsigned succ, pred;
    bool reached;
    Bits defs, needs, out, live;
  } BlockInfo;
  typedef struct { Value *v; CirType type; unsigned first_access; bool crosses_blocks; } Slot;
  const CirFn *c=s->src;
  if(c->len<2||c->len>MAX_BLOCKS||c->next_id>MAX_VALUES)return;
  BlockInfo *blocks=calloc(c->len,sizeof *blocks);
  Edge *edges=calloc(MAX_EDGES+1,sizeof *edges);
  unsigned *by_id=calloc(c->next_id,sizeof *by_id), *queue=calloc(c->len,sizeof *queue);
  Slot *slots=calloc(MAX_SLOTS+1,sizeof *slots);
  unsigned count=0,nedges=0,nindirect=0;
  unsigned indirect_src[MAX_BLOCKS];
  Bits candidates={0},reads={0};
  if(!blocks||!edges||!by_id||!queue||!slots)goto done;
  for(unsigned id=1;id<c->next_id;++id){
    Value *v=&s->values[id];
    if(!v->private_bytes||v->entry_writer||v->block!=1)continue;
    if(count==MAX_SLOTS)goto done;
    slots[++count].v=v;by_id[id]=count;
    candidates[(count-1)/64]|=UINT64_C(1)<<((count-1)%64);
  }
  if(!count)goto done;
  unsigned words=(count+63)/64;
  for(unsigned b=0;b<c->len;++b){
    const CirBlock *cb=&c->blocks[b];
    const CirInst *term=&cb->inst[cb->len-1];
    unsigned n=0;
    if(term->op==CIR_BRANCH)n=2;
    else if(term->op==CIR_JUMP)n=1;
    else if(term->op==CIR_SWITCH){
      if(!term->dispatch||term->dispatch->count>=MAX_EDGES)goto done;
      n=(unsigned)term->dispatch->count+1;
    }else if(term->op==CIR_INDIRECT_JUMP){
      /* A computed goto can enter any labelled block. Keep the explicit
         edge list small and carry the unknown edges as one intersection
         of the must-def state at every indirect source below. */
      if(!s->indirect_mem2reg)goto done;
      indirect_src[nindirect++]=b;
    }else if(term->op!=CIR_RETURN&&term->op!=CIR_UNREACHABLE)goto done;
    if(n>MAX_EDGES-nedges)goto done;
    for(unsigned j=0;j<n;++j){
      unsigned target=term->op==CIR_SWITCH?(j?term->dispatch->cases[j-1].target:term->dispatch->fallback):
                      (j?term->no:term->yes);
      if(!target||target>c->len)goto done;
      --target;
      edges[++nedges]=(Edge){b,target,blocks[b].succ,blocks[target].pred};
      blocks[b].succ=blocks[target].pred=nedges;
    }
    for(size_t j=0;j<cb->len;++j){
      const CirInst *i=&cb->inst[j];
      if(i->op!=CIR_LOAD&&i->op!=CIR_STORE)continue;
      unsigned sidx=by_id[i->a];if(!sidx)continue;
      Slot *slot=&slots[sidx];
      unsigned word=(sidx-1)/64;uint64_t bit=UINT64_C(1)<<((sidx-1)%64);
      if(!(candidates[word]&bit))continue;
      if((slot->type.kind&&!same_forwarded_type(slot->type,i->type))||
         (i->op==CIR_STORE&&!same_forwarded_type(i->type,s->values[i->b].type))){
        candidates[word]&=~bit;continue;
      }
      slot->type=i->type;
      if(!slot->first_access)slot->first_access=b+1;
      else slot->crosses_blocks|=slot->first_access!=b+1;
      if(i->op==CIR_STORE)blocks[b].defs[word]|=bit;
      else { reads[word]|=bit; blocks[b].needs[word]|=bit&~blocks[b].defs[word]; }
    }
  }
  unsigned nqueue=1;blocks[0].reached=true;
  for(unsigned q=0;q<nqueue;++q)
    for(unsigned e=blocks[queue[q]].succ;e;e=edges[e].next_out){
      unsigned t=edges[e].to;
      if(!blocks[t].reached){ blocks[t].reached=true;queue[nqueue++]=t; }
    }
  if(nindirect){
    /* Unknown targets: every block is reachable, in index order. */
    nqueue=0;
    for(unsigned b=0;b<c->len;++b){ blocks[b].reached=true;queue[nqueue++]=b; }
  }
  /* Start with the greatest must-def lattice value; the real entry has no
   * incoming values even if a backedge happens to point at the entry. */
  for(unsigned b=0;b<c->len;++b)
    for(unsigned w=0;w<words;++w)
      blocks[b].out[w]=!b?blocks[b].defs[w]:UINT64_MAX;
  bool changed=true;
  for(unsigned pass=0;changed&&pass<MAX_PASSES;++pass){
    changed=false;
    Bits indirect={0};
    for(unsigned w=0;w<words;++w){
      indirect[w]=UINT64_MAX;
      for(unsigned j=0;j<nindirect;++j)indirect[w]&=blocks[indirect_src[j]].out[w];
    }
    for(unsigned q=1;q<nqueue;++q){
      BlockInfo *g=&blocks[queue[q]];
      for(unsigned w=0;w<words;++w){
        uint64_t in=UINT64_MAX;
        for(unsigned e=g->pred;e;e=edges[e].next_in)
          if(blocks[edges[e].from].reached)in&=blocks[edges[e].from].out[w];
        if(nindirect)in&=indirect[w];
        uint64_t out=in|g->defs[w];changed|=out!=g->out[w];g->out[w]=out;
      }
    }
  }
  if(changed)goto done;
  for(unsigned b=0;b<c->len;++b)
    for(unsigned w=0;w<words;++w){
      uint64_t in=b&&blocks[b].reached?UINT64_MAX:0;
      if(in)for(unsigned e=blocks[b].pred;e;e=edges[e].next_in)
        if(blocks[edges[e].from].reached)in&=blocks[edges[e].from].out[w];
      candidates[w]&=~((blocks[b].needs[w]&~in)|(!blocks[b].reached?blocks[b].defs[w]:0));
    }
  int relax=nindirect&&s->indirect_mem2reg;
  for(unsigned i=1;i<=count;++i)
    if(!relax&&!slots[i].crosses_blocks)candidates[(i-1)/64]&=~(UINT64_C(1)<<((i-1)%64));
  for(unsigned w=0;w<words;++w)candidates[w]&=reads[w];
  /* Least liveness solution. Only original candidates are analyzed; a
   * store kills liveness for the previous value, not for the new value. */
  /* Keep the same least liveness solution over reachable blocks, but enqueue
   * only predecessors of changed blocks. Retain the original upper bound on
   * block visits; failing to converge disables promotion for this function. */
  {
    unsigned *wq=malloc(nqueue*sizeof *wq);
    bool *queued=calloc(c->len,sizeof *queued);
    if(!wq||!queued){free(wq);free(queued);goto done;}
    unsigned nw=nqueue,remaining=MAX_PASSES*nqueue;
    for(unsigned q=0;q<nqueue;++q){wq[q]=queue[q];queued[queue[q]]=true;}
    while(nw&&remaining){
      --remaining;
      unsigned b=wq[--nw];queued[b]=false;
      BlockInfo *g=&blocks[b];
      bool gch=false;
      for(unsigned w=0;w<words;++w){
        uint64_t out=0;
        for(unsigned e=g->succ;e;e=edges[e].next_out)out|=blocks[edges[e].to].live[w];
        uint64_t live=(g->needs[w]|(out&~g->defs[w]))&candidates[w];
        gch|=live!=g->live[w];g->live[w]=live;
      }
      if(gch)
        for(unsigned e=g->pred;e;e=edges[e].next_in){
          unsigned p=edges[e].from;
          if(blocks[p].reached&&!queued[p])queued[p]=true,wq[nw++]=p;
        }
    }
    free(queued);free(wq);
    if(nw)goto done;
  }
  /* With computed gotos the must-def closure above already proves a value
     is defined at every possible target, so call-crossing candidates stay
     eligible: the x64 allocator gives them callee-saved homes or slots. */
  int relax_calls=relax;
  Bits call_live={0};
  for(unsigned q=0;q<nqueue;++q){
    unsigned b=queue[q]; const CirBlock *cb=&c->blocks[b]; Bits live={0};
    for(unsigned e=blocks[b].succ;e;e=edges[e].next_out)
      for(unsigned w=0;w<words;++w)live[w]|=blocks[edges[e].to].live[w];
    for(size_t j=cb->len;j--;){
      const CirInst *i=&cb->inst[j];
      /* Large aggregate copies lower to memmove, an ordinary ABI call. */
      if(i->op==CIR_CALL||(i->op==CIR_COPY&&i->type.size>128)){
        if(!relax_calls)for(unsigned w=0;w<words;++w)call_live[w]|=live[w];
        continue;
      }
      if(i->op!=CIR_LOAD&&i->op!=CIR_STORE)continue;
      unsigned k=by_id[i->a];if(!k)continue;
      unsigned w=(k-1)/64;uint64_t bit=UINT64_C(1)<<((k-1)%64);
      if(i->op==CIR_STORE)live[w]&=~bit;else live[w]|=bit&candidates[w];
    }
  }
  for(unsigned i=1;i<=count;++i){
    unsigned w=(i-1)/64;uint64_t bit=UINT64_C(1)<<((i-1)%64);
    if(!(bit&candidates[w]&~call_live[w]))continue;
    Value *v=slots[i].v;
    v->type=slots[i].type;v->exported=false;v->virtual_local=true;
    s->promoted_locals++;
  }
done:
  free(slots);free(queue);free(by_id);free(edges);free(blocks);
}
