/* Large bytecode dispatchers contain many private automatic objects but only
 * a handful of very frequently accessed scalar cells. Shortlist by static
 * traffic (never by recorded execution). For each candidate walk only paths
 * on which its initial contents could still be undefined; a full store kills
 * such a path. Model an unknown indirect edge as reaching every block. */
static void plan_hot_dispatch_homes(Fn *s) {
  enum { HOT=32, PICKS=8, MAX_IDS=131072, MAX_BB=16384 };
  typedef struct { CirType type; unsigned uses,first_block; uint8_t bytes; bool bad,cross; } Slot;
  const CirFn *f=s->src;
  if(f->len<64||f->len>MAX_BB||f->next_id>MAX_IDS||!s->forward_local_stores||
     !s->large_dispatch_slots||f->gnu_setjmp||f->variadic||f->has_alloca||f->noipa||
     f->ms_abi||s->f.x64_cfi||s->llvm_module||s->placement)return;
  unsigned marks=0,jumps=0; size_t nodes=0,edges=0; bool sw=false;
  for(size_t b=0;b<f->len;b++){
    const CirBlock *bb=&f->blocks[b];if(!bb->len||bb->len>262144u-nodes)return;
    nodes+=bb->len;
    const CirInst *t=&bb->inst[bb->len-1];
    if(t->op==CIR_SWITCH&&t->dispatch){
      if(t->dispatch->count>65536u-edges)return;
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
    if(cir_returns_twice(i)||cir_opaque_memory_barrier(i)||i->op==CIR_FRAME_ADDRESS||
       i->op==CIR_RETURN_ADDRESS||i->op==CIR_GNU_SETJMP||i->op==CIR_GNU_LONGJMP||
       i->op==CIR_ALLOCA||i->op==CIR_VLA_ALLOC||i->op==CIR_STACK_SAVE||
       i->op==CIR_STACK_RESTORE||(i->op==CIR_LABEL_MARK&&k))goto done;
    if(i->b)a[i->b].bad=true;
    for(size_t n=0;n<cir_nargs(i);n++)a[cir_arg(i,n)].bad=true;
    if(i->op==CIR_SELECT)a[i->yes].bad=true;
    if(i->op!=CIR_LOAD&&i->op!=CIR_STORE){if(i->a)a[i->a].bad=true;continue;}
    Value *v=&s->values[i->a];Slot *p=a+i->a;
    if(!p->bytes||v->entry_writer||v->virtual_local||v->block!=1||
       i->a==s->return_local||p->bad)continue;
    if(p->bytes!=i->type.size||!forwarded_type(i->type)||i->type.abi||i->type.kind==CIR_FLOAT||
       (p->uses&&!same_forwarded_type(p->type,i->type))||
       (i->op==CIR_STORE&&!same_forwarded_type(i->type,s->values[i->b].type))){p->bad=true;continue;}
    if(!p->uses){p->first_block=(unsigned)b;p->type=i->type;}
    else p->cross|=p->first_block!=b;
    p->uses++;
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
done:
  free(first);free(seen);free(q);free(a);
}
