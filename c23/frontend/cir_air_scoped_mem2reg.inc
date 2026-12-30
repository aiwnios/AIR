/* Experimental bounded C object promotion. Only private, full-width entry
 * locals with a definition on every reachable read path are considered.
 * Ordinary call-live values require explicit admission below.
 * Opaque control, debug/unwind and unsupported source ops are filtered before
 * this planner. No mutations to Fn until all allocation/CFG checks succeed. */
static void plan_scoped_mem2reg(Fn *s, bool large_dispatch,const unsigned char *verified) {
  enum { DISPATCH_CASES=64, HOT_ACCESSES=64, MAX_VALUES=262144, MAX_SLOTS=4096,
         MAX_PASSES=64, WORDS=MAX_SLOTS/64 };
  typedef uint64_t Bits[WORDS];
  typedef struct { unsigned from, to, next_out, next_in; } Edge;
  typedef struct {
    unsigned succ, pred;
    bool reached;
    uint64_t *defs,*needs,*out,*live;
  } BlockInfo;
  typedef struct {
    Value *v;
    CirType type;
    uint32_t first_access,writer; /* bounded block and CIR value IDs */
    uint8_t accesses;
    bool crosses_blocks,decl_seen,writer_veto;
  } Slot;
  const CirFn *c=s->src;
  /* Large dispatch loops often mix address-taken objects with private
     scalars. Keep the existing per-object proof and scale only its CFG
     budget for direct SysV x64 switches and computed-goto dispatchers. */
  bool wide=large_dispatch&&c->len>1024;
  unsigned max_edges=verified?65536:wide?32768:8192;
  if(c->len<2||c->len>(verified?16384:wide?8192:2048)||c->next_id>MAX_VALUES)return;
  /* Enumerate precisely the same entry-first cohort before acquiring any
     scratch. No private candidate means no planner allocations at all. */
  uint32_t ids[MAX_SLOTS];
  unsigned count=0,nedges=0,nindirect=0;
  for(unsigned id=1;id<c->next_id;++id){
    Value *v=&s->values[id];
    if((verified?!verified[id]:!v->private_bytes)||v->scalar_writer||(verified&&v->virtual_local)||v->block!=1)continue;
    if(count==MAX_SLOTS)break;
    ids[count++]=(uint32_t)id;
  }
  unsigned entry_count=count;
  if(!verified&&(s->inner_mem2reg||s->inline_local))
    for(unsigned id=1;id<c->next_id&&count<MAX_SLOTS;++id){
      Value *v=&s->values[id];
      if(!v->private_bytes||v->scalar_writer||v->block<=1||
         (!s->inner_mem2reg&&!s->inline_local[id]))continue;
      ids[count++]=(uint32_t)id;
    }
  if(!count)return;
  unsigned edge_capacity=0;
  for(unsigned b=0;b<c->len;++b){
    const CirBlock *cb=&c->blocks[b];
    if(!cb->len)return;
    const CirInst *term=&cb->inst[cb->len-1];
    unsigned n=0;
    if(term->op==CIR_BRANCH)n=2;
    else if(term->op==CIR_JUMP)n=1;
    else if(term->op==CIR_SWITCH){
      if(!term->dispatch||term->dispatch->count>=max_edges)return;
      n=(unsigned)term->dispatch->count+1;
    }else if(term->op==CIR_INDIRECT_JUMP){
      if(!s->indirect_mem2reg)return;
    }else if(term->op!=CIR_RETURN&&term->op!=CIR_UNREACHABLE&&term->op!=CIR_SOURCE_UNREACHABLE)return;
    if(n>max_edges-edge_capacity)return;
    edge_capacity+=n;
  }
  unsigned stride=(count+63)/64;
  /* All extents are bounded above by the existing planner limits. Align
     each region explicitly; one zeroed allocation covers all mandatory
     scratch, including the liveness worklist. In the common <=64-slot
     case each block now needs four words rather than 4*MAX_SLOTS/64. */
  size_t size=0;
#define SCOPED_REGION(type,name,n) \
  size=(size+_Alignof(type)-1)/_Alignof(type)*_Alignof(type); \
  size_t name##_off=size;size+=(size_t)(n)*sizeof(type)
  SCOPED_REGION(BlockInfo,blocks,c->len);
  SCOPED_REGION(Edge,edges,edge_capacity+1);
  SCOPED_REGION(Slot,slots,count+1);
  SCOPED_REGION(uint64_t,bits,c->len*stride*4);
  SCOPED_REGION(uint16_t,by_id,c->next_id);
  SCOPED_REGION(unsigned,queue,c->len);
  SCOPED_REGION(unsigned,wq,c->len);
  SCOPED_REGION(bool,queued,c->len);
  SCOPED_REGION(unsigned,indirect_src,c->len);
  SCOPED_REGION(uint8_t,indirect_dst,c->len);
#undef SCOPED_REGION
  unsigned char *scratch=calloc(1,size);
  if(!scratch)return;
  BlockInfo *blocks=(BlockInfo *)(scratch+blocks_off);
  Edge *edges=(Edge *)(scratch+edges_off);
  Slot *slots=(Slot *)(scratch+slots_off);
  uint64_t *bits=(uint64_t *)(scratch+bits_off);
  uint16_t *by_id=(uint16_t *)(scratch+by_id_off);
  unsigned *queue=(unsigned *)(scratch+queue_off),*wq=(unsigned *)(scratch+wq_off);
  bool *queued=(bool *)(scratch+queued_off);
  for(unsigned b=0;b<c->len;++b){
    blocks[b].defs=bits+(size_t)b*stride*4;
    blocks[b].needs=blocks[b].defs+stride;
    blocks[b].out=blocks[b].needs+stride;
    blocks[b].live=blocks[b].out+stride;
  }
  bool dispatch=false;
  unsigned *indirect_src=(unsigned *)(scratch+indirect_src_off);
  uint8_t *indirect_dst=scratch+indirect_dst_off;
  unsigned ntargets=0;
  Bits candidates={0},reads={0},inner={0};
  uint64_t *birth=NULL;bool labelled=false;
  for(unsigned i=0;i<count;++i){
    unsigned id=ids[i];
    slots[i+1].v=&s->values[id];by_id[id]=(uint16_t)(i+1);
    unsigned w=i/64;uint64_t bit=UINT64_C(1)<<(i%64);
    candidates[w]|=bit;
    if(i>=entry_count)inner[w]|=bit;
  }
  if(count!=entry_count){
    birth=calloc((size_t)c->len*stride,sizeof *birth);
    if(!birth){
      /* Fail closed for optional homes; preserve entry-home planning.
         The already allocated stride remains a safe upper bound. */
      for(unsigned i=entry_count;i<count;++i)by_id[ids[i]]=0;
      count=entry_count;
      for(unsigned w=0;w<WORDS;w++){candidates[w]&=~inner[w];inner[w]=0;}
    }
  }
  if(!count)goto done;
  unsigned words=(count+63)/64;
  bool can_be_precise=true;
  for(unsigned b=0;b<c->len;++b){
    const CirBlock *cb=&c->blocks[b];
    const CirInst *term=&cb->inst[cb->len-1];
    unsigned n=0;
    if(term->op==CIR_BRANCH)n=2;
    else if(term->op==CIR_JUMP)n=1;
    else if(term->op==CIR_SWITCH){
      if(!term->dispatch||term->dispatch->count>=max_edges)goto done;
      /* Prefer high fan-out dispatch inside the body. An entry switch
         runs only once per invocation and rarely amortizes extra saves. */
      if(s->dispatch_homes && b && term->dispatch->count>=DISPATCH_CASES)dispatch=true;
      n=(unsigned)term->dispatch->count+1;
    }else if(term->op==CIR_INDIRECT_JUMP){
      /* A computed goto can enter any labelled block. Keep the explicit
         edge list small and carry the unknown edges as one intersection
         of the must-def state at every indirect source below. */
      if(!s->indirect_mem2reg)goto done;
      indirect_src[nindirect++]=b;
    }else if(term->op!=CIR_RETURN&&term->op!=CIR_UNREACHABLE&&term->op!=CIR_SOURCE_UNREACHABLE)goto done;
    if(n>edge_capacity-nedges)goto done;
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
      if((verified||s->indirect_ssa||s->indirect_mem2reg)&&(i->op==CIR_LABEL_MARK||i->op==CIR_LABEL_ADDR)){
        /* Native C's block-leading label marks and explicit label addresses
           exhaust well-defined same-function computed-goto destinations. */
        if(i->op==CIR_LABEL_MARK&&j){
          if(verified||s->indirect_ssa)goto done;
          can_be_precise=false;
        } else if(i->op==CIR_LABEL_ADDR&&(!i->yes||i->yes>c->len)){
          if(verified||s->indirect_ssa)goto done;
          can_be_precise=false;
        } else {
          unsigned target=i->op==CIR_LABEL_MARK?b:i->yes-1;
          if(!indirect_dst[target]){indirect_dst[target]=1;++ntargets;}
        }
      }
      if(birth){
        if(i->op==CIR_LABEL_MARK||i->op==CIR_LABEL_ADDR)labelled=true;
        if(i->op==CIR_LOCAL&&by_id[i->id]>entry_count)
          slots[by_id[i->id]].decl_seen=true;
      }
      if(i->op!=CIR_LOAD&&i->op!=CIR_STORE)continue;
      unsigned sidx=by_id[i->a];if(!sidx)continue;
      Slot *slot=&slots[sidx];
      unsigned word=(sidx-1)/64;uint64_t bit=UINT64_C(1)<<((sidx-1)%64);
      if(!(candidates[word]&bit))continue;
      if((slot->type.kind&&!same_forwarded_type(slot->type,i->type))||
         (i->op==CIR_STORE&&!same_forwarded_type(i->type,s->values[i->b].type))){
        candidates[word]&=~bit;continue;
      }
      if(sidx>entry_count){
        if(i->type.abi||(i->op==CIR_STORE&&s->values[i->b].type.abi)){
          candidates[word]&=~bit;continue;
        }
        if(b+1==slot->v->block&&!(birth[(size_t)b*stride+word]&bit)){
          if(!slot->decl_seen||i->op!=CIR_STORE){candidates[word]&=~bit;continue;}
          birth[(size_t)b*stride+word]|=bit;
        }
      }
      if(s->dispatch_homes && slot->accesses<HOT_ACCESSES)++slot->accesses;
      slot->type=i->type;
      if(!slot->first_access)slot->first_access=b+1;
      else slot->crosses_blocks|=slot->first_access!=b+1;
      if(i->op==CIR_STORE){
        blocks[b].defs[word]|=bit;
        if(slot->v->sroa_copy_out){
          /* The operand and store execute together, or the operand is
             invocation-invariant because its entry block runs only once.
             An operand from another loop block could get a newer version
             along a path skipping this store. Likewise a prior read in this
             block could see the old version. */
          unsigned def=s->values[i->b].block;
          if(slot->writer||!b||(def!=b+1&&def!=1)||
             (blocks[b].needs[word]&bit)||i->type.abi||s->values[i->b].type.abi)
            slot->writer_veto=true;
          else slot->writer=i->b;
        }
      }else { reads[word]|=bit; blocks[b].needs[word]|=bit&~blocks[b].defs[word]; }
    }
  }
  /* Candidate reads, shape and address facts have already been collected.
     All later dataflow can only remove candidates; it cannot invent one.
     Filter impossible homes before either CFG fixed point. */
  int relax=nindirect&&s->indirect_mem2reg;
  if(!verified&&birth&&(nindirect||labelled))
    for(unsigned w=0;w<words;w++)candidates[w]&=~inner[w];
  for(unsigned i=1;i<=count;++i)
    if((verified&&!slots[i].crosses_blocks)||
       (!verified&&!relax&&!slots[i].crosses_blocks&&(i>entry_count||slots[i].accesses<2)))
      candidates[(i-1)/64]&=~(UINT64_C(1)<<((i-1)%64));
  bool any=false;
  for(unsigned w=0;w<words;++w){candidates[w]&=reads[w];any|=candidates[w]!=0;}
  if(!any)goto done;
  bool precise=can_be_precise&&(verified||s->indirect_ssa||s->indirect_mem2reg)&&nindirect&&ntargets;
  if(verified&&nindirect&&!precise)goto done;
  unsigned nqueue=1;blocks[0].reached=true;
  bool indirect_reached=false;
  for(unsigned q=0;q<nqueue;++q){
    unsigned b=queue[q];
    for(unsigned e=blocks[b].succ;e;e=edges[e].next_out){
      unsigned t=edges[e].to;
      if(!blocks[t].reached){ blocks[t].reached=true;queue[nqueue++]=t; }
    }
    if(precise&&!indirect_reached&&c->blocks[b].inst[c->blocks[b].len-1].op==CIR_INDIRECT_JUMP){
      indirect_reached=true;
      for(unsigned t=0;t<c->len;t++)if(indirect_dst[t]&&!blocks[t].reached){
        blocks[t].reached=true;queue[nqueue++]=t;
      }
    }
  }
  if(nindirect&&!precise){
    /* Unknown targets: every block is reachable, in index order. */
    nqueue=0;
    bool can_be_precise=true;
  for(unsigned b=0;b<c->len;++b){ blocks[b].reached=true;queue[nqueue++]=b; }
  }
  /* Start with the greatest must-def lattice value; the real entry has no
   * incoming values even if a backedge happens to point at the entry. */
  for(unsigned b=0;b<c->len;++b)
    for(unsigned w=0;w<words;++w)
      blocks[b].out[w]=!b?(blocks[b].defs[w]&~inner[w]):UINT64_MAX;
  /* Bound complete bitset sweeps, not just the number of source blocks.
     The cost includes predecessor edges and the shared indirect meet. */
  unsigned pass_limit=MAX_PASSES;
  if(verified){
    size_t units=(size_t)(nedges+nindirect+2*c->len)*words;
    if(units) {size_t quota=(1u<<24)/units;if(quota<pass_limit)pass_limit=(unsigned)quota;}
  }
  bool changed=true;
  for(unsigned pass=0;changed&&pass<pass_limit;++pass){
    changed=false;
    Bits indirect={0};
    for(unsigned w=0;w<words;++w){
      indirect[w]=UINT64_MAX;
      for(unsigned j=0;j<nindirect;++j)
        if(!precise||blocks[indirect_src[j]].reached)indirect[w]&=blocks[indirect_src[j]].out[w];
    }
    for(unsigned q=1;q<nqueue;++q){
      BlockInfo *g=&blocks[queue[q]];
      for(unsigned w=0;w<words;++w){
        uint64_t in=UINT64_MAX;
        for(unsigned e=g->pred;e;e=edges[e].next_in)
          if(blocks[edges[e].from].reached)in&=blocks[edges[e].from].out[w];
        if(nindirect&&(!precise||(indirect_reached&&indirect_dst[queue[q]])))in&=indirect[w];
        /* Entry homes use normal must-definition. For an inner home
           only its full initializer in the declaring block starts the
           lifetime. A different store cannot justify a bypassed entry. */
        uint64_t gen=g->defs[w];
        if(birth)gen=(gen&~inner[w])|birth[(size_t)queue[q]*stride+w];
        uint64_t out=in|gen;changed|=out!=g->out[w];g->out[w]=out;
      }
    }
  }
  if(changed)goto done;
  Bits indirect_in={0};
  if(precise&&indirect_reached)for(unsigned w=0;w<words;w++){
    indirect_in[w]=UINT64_MAX;
    for(unsigned j=0;j<nindirect;j++)if(blocks[indirect_src[j]].reached)
      indirect_in[w]&=blocks[indirect_src[j]].out[w];
  }
  for(unsigned b=0;b<c->len;++b)
    for(unsigned w=0;w<words;++w){
      uint64_t in=b&&blocks[b].reached?UINT64_MAX:0;
      if(in)for(unsigned e=blocks[b].pred;e;e=edges[e].next_in)
        if(blocks[edges[e].from].reached)in&=blocks[edges[e].from].out[w];
      if(precise&&indirect_reached&&b&&indirect_dst[b])in&=indirect_in[w];
      uint64_t needs=blocks[b].needs[w];
      if(birth)needs|=inner[w]&blocks[b].defs[w]&~birth[(size_t)b*stride+w];
      candidates[w]&=~((needs&~in)|(!blocks[b].reached?blocks[b].defs[w]:0));
    }
  /* The caller supplied only full-width, unescaped, entry-owned scalars
     accessed in multiple blocks. SysV already permits call-live homes:
     real predecessor stores implement nontrivial phis. No block-local
     temporaries, frame-private facts or call-clobber assumptions needed. */
  if(verified){
    for(unsigned i=1;i<=entry_count;i++){
      unsigned w=(i-1)/64;uint64_t bit=UINT64_C(1)<<((i-1)%64);
      if(!(bit&reads[w]&candidates[w])||!slots[i].crosses_blocks)continue;
      Value *v=slots[i].v;
      v->type=slots[i].type;v->fixed_frame=v->exported=false;v->virtual_local=true;
      ++s->promoted_locals;++s->dispatch_scoped;
    }
    goto done;
  }
  /* Only MS ABI admission and the large-dispatch profitability selector
     consume call-live information. The ordinary SysV private-slot proof
     above is complete: no escaped address can be modified by a call.
     Skip both backward analyses whenever their results cannot be used. */
  int relax_calls=relax||!s->src->ms_abi;
  Bits call_live={0};
  if(!relax_calls||dispatch){
    /* Least liveness solution. Only original candidates are analyzed; a
     * store kills liveness for the previous value, not for the new value. */
    /* Keep the same least liveness solution over reachable blocks, but enqueue
     * only predecessors of changed blocks. Retain the original upper bound on
     * block visits; failing to converge disables promotion for this function. */
    Bits jump_live={0};
    {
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
          if(precise&&c->blocks[b].inst[c->blocks[b].len-1].op==CIR_INDIRECT_JUMP)out|=jump_live[w];
          uint64_t live=(g->needs[w]|(out&~g->defs[w]))&candidates[w];
          gch|=live!=g->live[w];g->live[w]=live;
        }
        if(gch){
          for(unsigned e=g->pred;e;e=edges[e].next_in){
            unsigned p=edges[e].from;
            if(blocks[p].reached&&!queued[p])queued[p]=true,wq[nw++]=p;
          }
          if(precise&&indirect_dst[b]){
            bool changed_jump=false;
            for(unsigned w=0;w<words;w++){
              uint64_t next=jump_live[w]|g->live[w];
              changed_jump|=next!=jump_live[w];jump_live[w]=next;
            }
            if(changed_jump)for(unsigned j=0;j<nindirect;j++){
              unsigned p=indirect_src[j];
              if(blocks[p].reached&&!queued[p])queued[p]=true,wq[nw++]=p;
            }
          }
        }
      }
      if(nw)goto done;
    }
    /* With computed gotos or any non-ms_abi target, the must-def closure above
       already proves a value is defined at every read and local_use rejected
       every escape/partial/volatile use. Promoting all call-live entry locals
       lets the backend keep them in registers inside call-free inner loops and
       assign callee-saved homes or private spill slots across cold calls. */
    for(unsigned q=0;q<nqueue;++q){
      unsigned b=queue[q]; const CirBlock *cb=&c->blocks[b]; Bits live={0};
      for(unsigned e=blocks[b].succ;e;e=edges[e].next_out)
        for(unsigned w=0;w<words;++w)live[w]|=blocks[edges[e].to].live[w];
      if(precise&&cb->inst[cb->len-1].op==CIR_INDIRECT_JUMP)
        for(unsigned w=0;w<words;w++)live[w]|=jump_live[w];
      for(size_t j=cb->len;j--;){
        const CirInst *i=&cb->inst[j];
        /* Large aggregate copies lower to memmove, an ordinary ABI call. */
        if(i->op==CIR_CALL||(i->op==CIR_COPY&&i->type.size>128)){
          /* Dispatch still needs a call-live census even when ordinary SysV
             promotion no longer vetoes these locals. */
          if(!relax_calls||dispatch)for(unsigned w=0;w<words;++w)call_live[w]|=live[w];
          continue;
        }
        if(i->op!=CIR_LOAD&&i->op!=CIR_STORE)continue;
        unsigned k=by_id[i->a];if(!k)continue;
        unsigned w=(k-1)/64;uint64_t bit=UINT64_C(1)<<((k-1)%64);
        if(i->op==CIR_STORE)live[w]&=~bit;else live[w]|=bit&candidates[w];
      }
    }
  } /* call-live information needed */
  /* A large switch alone does not justify reserving a persistent home.
     Require a frequently accessed entry object live through an ordinary
     call. The use count is only a cost heuristic. local_use rejected every
     escape, partial access and volatile use, and the must-def solve above
     proves a full definition on every read path. A call can modify the
     pointee but cannot reach the slot. SysV VSET/VGET preserve it in a
     nonvolatile home or a private spill slot even if coloring declines. */
  for(unsigned i=1;dispatch && i<=entry_count;++i){
    unsigned w=(i-1)/64;
    uint64_t bit=UINT64_C(1)<<((i-1)%64);
    if((bit&candidates[w]&call_live[w]) && slots[i].accesses>=HOT_ACCESSES){
      s->block_provenance=true;
      s->f.x64_opt_flags|=AIR_X64_OPT_VAR_HOME_REUSE;
      ++s->dispatch_promoted;
      call_live[w]&=~bit;
    }
  }
  for(unsigned i=1;i<=count;++i){
    unsigned w=(i-1)/64;uint64_t bit=UINT64_C(1)<<((i-1)%64);
    if(!(bit&candidates[w])||(!relax_calls&&(bit&call_live[w])))continue;
    Value *v=slots[i].v;
    if(i>entry_count){
      if(!birth||!(birth[(size_t)(v->block-1)*stride+w]&bit)||!slots[i].crosses_blocks||
         !blocks[v->block-1].reached)continue;
      ++s->inner_promoted;
    }
    CirId writer=slots[i].writer;
    if(!nindirect&&!blocks[0].pred&&!dispatch&&i<=entry_count&&writer&&!slots[i].writer_veto){
      /* Must-def just proved this unique store reaches every read. Consume
         the existing immutable CIR value path, not a second mutable home.
         Multi-definition or unproved slices retain ordinary scoped SSA. */
      v->scalar_writer=writer;
      if(v->exported)s->values[writer].exported=true;
      v->fixed_frame=v->exported=false;
      ++s->sroa_immutable;
    }else{
      v->type=slots[i].type;v->exported=false;v->virtual_local=true;
      s->promoted_locals++;
    }
  }
done:
  free(birth);free(scratch);
}
