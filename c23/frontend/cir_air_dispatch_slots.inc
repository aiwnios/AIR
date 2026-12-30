/* A bytecode fetch often copies one unsigned word to a private struct or
 * union and reads its fields as separate unsigned subwords. Remove the
 * round trip only when EVERY access is an exact, constant-offset access in
 * one block. Save the CIR source identity, not a pointer to the input; a later
 * call or aliasing source write cannot change that already evaluated value. */
typedef struct {
  const CirInst *def;
  CirId root,last,block;
  uint8_t bytes,off,bad,sub;
} DispatchAlias;

static bool dispatch_uint(CirType t){
  return t.kind==CIR_INT&&t.flags==CIR_UNSIGNED&&!t.abi&&
    (t.size==1||t.size==2||t.size==4||t.size==8)&&t.bits==8*t.size;
}

static CirId dispatch_alias(DispatchAlias *m,CirId id,unsigned depth){
  if(!id||depth>8)return 0;
  DispatchAlias *x=m+id;if(x->root)return x->root;
  const CirInst *v=x->def;
  if(!v||v->op!=CIR_PTRADD||v->type.kind!=CIR_PTR||v->type.flags)return 0;
  CirId root=dispatch_alias(m,v->a,depth+1);
  const CirInst *d=m[v->b].def;
  if(!root||!d||d->op!=CIR_CONST||d->type.kind!=CIR_INT||d->type.bits!=64||
     (d->type.flags&~CIR_UNSIGNED)||d->imm>=m[root].bytes||
     d->imm+m[v->a].off>=m[root].bytes)return 0;
  x->off=m[v->a].off+(unsigned)d->imm;
  return x->root=root;
}

static void plan_dispatch_words(Fn *s){
  const CirFn *f=s->src;
  DispatchAlias *m=calloc(f->next_id,sizeof *m);
  DispatchWord *out=calloc(f->next_id,sizeof *out);
  if(!m||!out)goto done;
  for(unsigned b=0;b<f->len;b++)for(size_t k=0;k<f->blocks[b].len;k++){
    const CirInst *i=f->blocks[b].inst+k;
    if(!i->id)continue;
    m[i->id].def=i;
    if(!b&&i->op==CIR_LOCAL&&i->id!=s->return_local&&!s->values[i->id].virtual_local&&
       !s->values[i->id].scalar_writer&&i->hi<=8&&(i->imm==2||i->imm==4||i->imm==8)){
      m[i->id].bytes=(uint8_t)i->imm;m[i->id].root=i->id;
    }
  }
  for(CirId id=1;id<f->next_id;id++)dispatch_alias(m,id,0);
  for(unsigned b=0;b<f->len;b++)for(size_t k=0;k<f->blocks[b].len;k++){
    const CirInst *i=f->blocks[b].inst+k;
    m[m[i->b].root].bad=1;
    for(size_t j=0;j<cir_nargs(i);j++)m[m[cir_arg(i,j)].root].bad=1;
    if(i->op==CIR_SELECT)m[m[i->yes].root].bad=1;
    const DispatchAlias *addr=m+i->a;CirId root=addr->root;
    if(!root||m[root].bad)continue;
    if(i->op==CIR_PTRADD&&m[i->id].root==root)continue;
    DispatchAlias *loc=m+root;
    if((i->op!=CIR_LOAD&&i->op!=CIR_STORE)||!dispatch_uint(i->type)||
       addr->off+i->type.size>loc->bytes||(loc->block&&loc->block!=b+1)){
      loc->bad=1;continue;
    }
    loc->block=b+1;
    if(i->op==CIR_STORE){
      if(addr->off||i->type.size!=loc->bytes||!same_forwarded_type(i->type,s->values[i->b].type)||
         s->values[i->b].block!=b+1){loc->bad=1;continue;}
      loc->last=i->b;
    }else{
      if(!loc->last){loc->bad=1;continue;}
      out[i->id]=(DispatchWord){loc->last,8*addr->off};
      loc->sub|=i->type.size<loc->bytes;
    }
  }
  for(CirId id=1;id<f->next_id;id++){
    if(out[id].value){
      CirId r=m[m[id].def->a].root;
      if(m[r].bad||!m[r].sub)out[id]=(DispatchWord){0};
    }else if(m[id].root&&!m[m[id].root].bad&&m[m[id].root].sub){
      out[id].value=UINT_MAX;s->values[id].exported=s->values[id].fixed_frame=false;
      if(id==m[id].root)++s->dispatch_words;
    }
  }
  if(s->dispatch_words){s->dispatch_word=out;out=NULL;}
done:
  free(out);free(m);
}

/* Same proof as plan_hot_dispatch_homes, expressed in reverse for a large
 * cohort of short-lived records. Build direct predecessor lists once.
 * Unknown source labels conservatively connect every computed-goto source
 * to every certified target, but expand that complete bipartite graph only
 * once per candidate. Walking from reads stops as soon as a full write
 * is reached, instead of revisiting all unrelated opcode handlers. */
typedef struct { unsigned source,next; } DispatchPred;
typedef struct {
  unsigned *head,*indirect;
  DispatchPred *edges;
  unsigned nedge,nindirect,nblocks;
} DispatchPredGraph;

static void dispatch_pred_free(DispatchPredGraph *g){
  free(g->head);free(g->indirect);free(g->edges);
  *g=(DispatchPredGraph){0};
}

static bool dispatch_pred_build(const CirFn *f,DispatchPredGraph *g){
  enum { MAX_EDGES=262144 };
  unsigned cap=0;
  g->nblocks=(unsigned)f->len;
  for(unsigned b=0;b<f->len;b++){
    const CirBlock *bb=f->blocks+b;
    if(!bb->len)return false;
    const CirInst *t=bb->inst+bb->len-1;
    unsigned n=0;
    switch(t->op){
    case CIR_BRANCH:n=2;break;
    case CIR_JUMP:n=1;break;
    case CIR_SWITCH:
      if(!t->dispatch||t->dispatch->count>=MAX_EDGES)return false;
      n=(unsigned)t->dispatch->count+1;break;
    case CIR_INDIRECT_JUMP:
    case CIR_RETURN:case CIR_UNREACHABLE:case CIR_SOURCE_UNREACHABLE:break;
    default:return false;
    }
    if(n>MAX_EDGES-cap)return false;
    cap+=n;
  }
  g->head=calloc(f->len,sizeof *g->head);
  g->indirect=malloc(f->len*sizeof *g->indirect);
  g->edges=malloc(((size_t)cap+1)*sizeof *g->edges);
  if(!g->head||!g->indirect||!g->edges)goto fail;
  for(unsigned b=0;b<f->len;b++){
    const CirBlock *bb=f->blocks+b;
    const CirInst *t=bb->inst+bb->len-1;
#define DEF_EDGE(v_) do{unsigned v=(v_);if(!v||v>f->len)goto fail; \
    unsigned e=++g->nedge;g->edges[e]=(DispatchPred){b,g->head[v-1]};g->head[v-1]=e;}while(0)
    switch(t->op){
    case CIR_BRANCH:DEF_EDGE(t->no); /* fall through */
    case CIR_JUMP:DEF_EDGE(t->yes);break;
    case CIR_SWITCH:
      DEF_EDGE(t->dispatch->fallback);
      for(size_t j=0;j<t->dispatch->count;j++)DEF_EDGE(t->dispatch->cases[j].target);
      break;
    case CIR_INDIRECT_JUMP:g->indirect[g->nindirect++]=b;break;
    default:break;
    }
#undef DEF_EDGE
  }
  return true;
fail:
  dispatch_pred_free(g);return false;
}

static bool dispatch_reads_defined(const DispatchPredGraph *g,const uint8_t *first,
                                   const uint8_t *targets,uint8_t *seen,
                                   unsigned *q,unsigned *budget){
  memset(seen,0,g->nblocks);
  unsigned nqueue=0;bool expanded=false;
  if(g->nblocks>*budget)return false;
  *budget-=g->nblocks;
  for(unsigned b=0;b<g->nblocks;b++)if(first[b]==2){seen[b]=1;q[nqueue++]=b;}
  for(unsigned at=0;at<nqueue;at++){
    if(!*budget)return false;
    --*budget;
    unsigned b=q[at];
    if(first[b]==1)continue;
    if(!b)return false;
#define DEF_PRED(v_) do{unsigned v=(v_);if(!seen[v]){seen[v]=1;q[nqueue++]=v;}}while(0)
    for(unsigned e=g->head[b];e;e=g->edges[e].next){
      if(!*budget)return false;
      --*budget;
      DEF_PRED(g->edges[e].source);
    }
    if(targets[b]&&!expanded){
      if(g->nindirect>*budget)return false;
      *budget-=g->nindirect;expanded=true;
      for(unsigned j=0;j<g->nindirect;j++)DEF_PRED(g->indirect[j]);
    }
#undef DEF_PRED
  }
  return true;
}

/* Large bytecode dispatchers contain many private automatic objects but only
 * a handful of very frequently accessed scalar cells. Shortlist by static
 * traffic (never by recorded execution). For each candidate walk only paths
 * on which its initial contents could still be undefined; a full store kills
 * such a path. Model an unknown indirect edge as reaching every block. */
static void plan_hot_dispatch_homes(Fn *s) {
  enum { HOT=32, PICKS=8, MAX_IDS=262144, MAX_BB=16384 };
  typedef struct { CirType type; unsigned uses,first_block; uint8_t bytes; bool bad,cross; } Slot;
  const CirFn *f=s->src;
  if(f->len<64||f->len>MAX_BB||f->next_id>MAX_IDS||!s->forward_local_stores||
     !s->large_dispatch_slots||f->gnu_setjmp||f->variadic||f->has_alloca||f->noipa||
     f->ms_abi||f->preserve_none||f->has_musttail||s->f.x64_cfi||s->llvm_module||s->placement)return;
  unsigned marks=0,jumps=0; size_t nodes=0,edges=0; bool sw=false;
  for(size_t b=0;b<f->len;b++){
    const CirBlock *bb=&f->blocks[b];if(!bb->len||bb->len>524288u-nodes)return;
    nodes+=bb->len;
    const CirInst *t=&bb->inst[bb->len-1];
    if(t->op==CIR_SWITCH&&t->dispatch){
      if(t->dispatch->count>131072u-edges)return;
      edges+=t->dispatch->count;sw|=t->dispatch->count>=32;
    }
    if(t->op==CIR_INDIRECT_JUMP)jumps++;
    if(bb->inst[0].op==CIR_LABEL_MARK)marks++;
  }
  if((jumps&&!s->indirect_mem2reg)||(!sw&&!(jumps>=4&&marks>=16)))return;
  Slot *a=calloc(f->next_id,sizeof *a);
  unsigned *q=malloc(f->len*sizeof *q);
  unsigned char *seen=malloc(f->len),*first=malloc(f->len);
  if(!a||!q||!seen||!first)goto done;
  /* Source address-taking can disappear after inlining. Prove privacy
     from the final typed IR here; never weaken escape facts globally. */
  for(size_t k=0;k<f->blocks[0].len;k++){
    const CirInst *i=f->blocks[0].inst+k;
    if(i->op==CIR_LOCAL&&i->hi<=8&&(i->imm==1||i->imm==2||i->imm==4||i->imm==8))
      a[i->id].bytes=(uint8_t)i->imm;
  }
  for(size_t b=0;b<f->len;b++)for(size_t k=0;k<f->blocks[b].len;k++){
    const CirInst *i=f->blocks[b].inst+k;
    if((i->op==CIR_CALL&&(i->call_flags&(CIR_CALL_PRESERVE_NONE|CIR_CALL_MUSTTAIL)))||
       cir_returns_twice(i)||cir_opaque_memory_barrier(i)||
       (i->op==CIR_FRAME_ADDRESS&&cir_frame_address_escapes(f))||
       i->op==CIR_RETURN_ADDRESS||i->op==CIR_GNU_SETJMP||i->op==CIR_GNU_LONGJMP||
       i->op==CIR_ALLOCA||i->op==CIR_VLA_ALLOC||i->op==CIR_STACK_SAVE||
       i->op==CIR_STACK_RESTORE||(i->op==CIR_LABEL_MARK&&k))goto done;
    if(i->b)a[i->b].bad=true;
    for(size_t n=0;n<cir_nargs(i);n++)a[cir_arg(i,n)].bad=true;
    if(i->op==CIR_SELECT)a[i->yes].bad=true;
    if(i->op!=CIR_LOAD&&i->op!=CIR_STORE){if(i->a)a[i->a].bad=true;continue;}
    Value *v=&s->values[i->a];Slot *p=a+i->a;
    if(!p->bytes||v->scalar_writer||v->virtual_local||v->block!=1||
       i->a==s->return_local||p->bad)continue;
    if(p->bytes!=i->type.size||!forwarded_type(i->type)||i->type.abi||i->type.kind==CIR_FLOAT||
       (p->uses&&!same_forwarded_type(p->type,i->type))||
       (i->op==CIR_STORE&&!same_forwarded_type(i->type,s->values[i->b].type))){p->bad=true;continue;}
    if(!p->uses){p->first_block=(unsigned)b;p->type=i->type;}
    else p->cross|=p->first_block!=b;
    p->uses++;
  }
  /* Every source label is block-leading and no instruction has an
     opaque exit. In a well-defined C computed goto, all destinations are
     thus among same-function labels; the consumer revalidates the actual
     native marks after lowering. No memory/alias facts escape this scan. */
  if(s->f.is_aot&&(!jumps||s->allow_closed_dispatch)){
    s->dispatch_cfg=true;s->dispatch_indirect=jumps!=0;
    air_features_set(&s->f.features,AIR_OPT_FEATURE_WIDE_FLOW,1);
  }
  for(unsigned n=0;n<PICKS;n++){
    unsigned best=0;
    for(unsigned id=1;id<f->next_id;id++)
      if(!a[id].bad&&a[id].cross&&a[id].uses>=HOT&&a[id].uses>a[best].uses)best=id;
    if(!best)break;
    a[best].bad=true;
    memset(first,0,f->len);memset(seen,0,f->len);
    for(size_t b=0;b<f->len;b++)for(size_t k=0;k<f->blocks[b].len;k++){
      const CirInst *i=f->blocks[b].inst+k;
      if(i->a==best&&(i->op==CIR_STORE||i->op==CIR_LOAD)){
        first[b]=i->op==CIR_STORE?1:2;break;
      }
    }
    unsigned nqueue=1;seen[0]=1;q[0]=0;
    bool ok=true,expanded=false;
    for(unsigned at=0;ok&&at<nqueue;at++){
      unsigned b=q[at];if(first[b]==2){ok=false;break;} if(first[b]==1)continue;
      const CirBlock *bb=f->blocks+b;const CirInst *t=bb->inst+bb->len-1;
#define HOT_EDGE(v_) do{unsigned v=(v_);if(!v||v>f->len){ok=false;break;}if(!seen[v-1]){seen[v-1]=1;q[nqueue++]=v-1;}}while(0)
      switch(t->op){
      case CIR_BRANCH: HOT_EDGE(t->no); /* fall through */
      case CIR_JUMP: HOT_EDGE(t->yes);break;
      case CIR_SWITCH:
        if(!t->dispatch){ok=false;break;}
        HOT_EDGE(t->dispatch->fallback);for(size_t j=0;ok&&j<t->dispatch->count;j++)HOT_EDGE(t->dispatch->cases[j].target);break;
      case CIR_INDIRECT_JUMP:
        if(!expanded){expanded=true;for(unsigned j=0;j<f->len;j++)HOT_EDGE(j+1);}
        break;
      case CIR_RETURN:case CIR_UNREACHABLE:case CIR_SOURCE_UNREACHABLE:break;
      default:ok=false;break;
      }
#undef HOT_EDGE
    }
    if(!ok)continue;
    Value *v=s->values+best;v->type=a[best].type;v->exported=v->fixed_frame=false;v->virtual_local=true;
    ++s->promoted_locals;++s->hot_dispatch_promoted;
  }
  /* The large direct-switch policy already has solid persistent homes:
     broadening it can trade faster object workloads for slower numeric
     loops. Keep that extension explicit; computed goto benefits without it. */
  if(s->dispatch_cfg&&(s->dispatch_indirect||s->full_dispatch_scope)){
    unsigned char *verified=calloc(f->next_id,1);
    if(verified){
      unsigned count=0;
      for(CirId id=1;id<f->next_id;id++)
        if(!a[id].bad&&a[id].bytes&&a[id].uses&&a[id].cross&&!s->values[id].virtual_local)
          verified[id]=1,++count;
      if(count)plan_scoped_mem2reg(s,sw,verified);
      free(verified);
    }
  }
  plan_dispatch_words(s);
done:
  free(first);free(seen);free(q);free(a);
}
