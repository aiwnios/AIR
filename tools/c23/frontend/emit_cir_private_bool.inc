/* A private direct-call ABI with a uniform _Bool input can choose branch
   successors without dropping any call, expression, or argument evaluation.
   Address uses, link/asm contracts, mixed or unknown calls veto the proof. */
typedef struct {
  const CirInst *def; CV store; bool escaped; unsigned writes;
} CBoolValue;
static void cbescape(CBoolValue *v,CV id){
  if(id&&v[id].def&&v[id].def->op==CIR_LOCAL)v[id].escaped=true;
}
static CBoolValue *cbvalues(const CirFn *f){
  CBoolValue *v=fe_alloc(f->next_id*sizeof *v);
  for(size_t b=0;b<f->len;b++)for(size_t n=0;n<f->blocks[b].len;n++){
    const CirInst *i=&f->blocks[b].inst[n];if(i->id)v[i->id].def=i;
  }
  for(size_t b=0;b<f->len;b++)for(size_t n=0;n<f->blocks[b].len;n++){
    const CirInst *i=&f->blocks[b].inst[n];
    if(i->op==CIR_STORE||i->op==CIR_LOAD){
      if(!(i->type.flags&CIR_BOOL)||(i->type.flags&(CIR_VOLATILE|CIR_ATOMIC)))cbescape(v,i->a);
      if(i->op==CIR_STORE){
        CBoolValue *home=&v[i->a];home->writes++;
        if(!b)home->store=i->b; /* definition in entry, not a conditional write */
      }
    }else cbescape(v,i->a);
    cbescape(v,i->b);
    for(size_t j=0;j<cir_nargs(i);j++)cbescape(v,cir_arg(i,j));
    if(i->op==CIR_ASM)for(size_t j=0;j<i->asm_data->nops;j++){
      cbescape(v,i->asm_data->ops[j].address);cbescape(v,i->asm_data->ops[j].value);
    }
  }
  return v;
}
/* Returns zero/nonzero; comparisons of two arbitrary nonzero values are
   deliberately not folded. Bound recursion even for ill-shaped value graphs. */
static int cbtruth(const CBoolValue *v,CV id,const unsigned char *params,size_t count,unsigned depth){
  if(!id||!depth)return -1;
  const CirInst *i=v[id].def;if(!i||i->type.kind!=CIR_INT)return -1;
  if(i->op==CIR_CONST)return !!(i->imm||i->hi);
  if(i->op==CIR_PARAM&&params&&i->imm<count){
    unsigned t=params[i->imm];return t==1?0:t==2?1:-1;
  }
  if(i->op==CIR_LOAD&&(i->type.flags&CIR_BOOL)){
    const CBoolValue *h=&v[i->a];
    if(h->def&&h->def->op==CIR_LOCAL&&!h->escaped&&h->writes==1&&h->store)
      return cbtruth(v,h->store,params,count,depth-1);
  }
  if(i->op==CIR_CAST&&v[i->a].def&&v[i->a].def->type.kind==CIR_INT){
    int a=cbtruth(v,i->a,params,count,depth-1);
    if(!a||(i->type.flags&CIR_BOOL)||i->type.bits>=v[i->a].def->type.bits)return a;
  }
  if(i->op==CIR_EQ||i->op==CIR_NE){
    int a=cbtruth(v,i->a,params,count,depth-1),b=cbtruth(v,i->b,params,count,depth-1);
    if(a>=0&&b>=0&&(!a||!b))return (i->op==CIR_EQ)==(a==b);
  }
  return -1;
}
static void cprivate_bool_branches(CirModule *m){
  if(!m->len)return;
  CLinkLive escape={.names=fe_alloc(m->len*sizeof *escape.names),
                    .queue=fe_alloc(m->len*sizeof *escape.queue),.marked=fe_alloc(m->len*sizeof *escape.marked)};
  unsigned char **facts=fe_alloc(m->len*sizeof *facts);
  for(size_t j=0;j<m->len;j++){
    const CirFn *f=m->fns[j];bool candidate=false;
    for(size_t k=0;k<f->nparams;k++)if(f->params[k].flags&CIR_BOOL)candidate=true;
    if(!candidate||!f->internal||f->weak||f->retain||f->section||f->variadic)continue;
    for(size_t b=0;b<f->len&&candidate;b++)for(size_t n=0;n<f->blocks[b].len;n++){
      const CirInst *i=&f->blocks[b].inst[n];
      if(cir_opaque_memory_barrier(i)||i->op==CIR_LABEL_MARK||i->op==CIR_INDIRECT_JUMP||cir_returns_twice(i))candidate=false;
    }
    if(!candidate)continue;
    escape.names[escape.count++]=(CLinkFn){f->name,j};
    facts[j]=fe_alloc(f->nparams*sizeof **facts);
  }
  if(!escape.count)goto done;
  qsort(escape.names,escape.count,sizeof *escape.names,clink_name_order);
  for(size_t j=0;j<m->nlinks;j++)clink_symbol(&escape,m->links[j].target);
  for(size_t j=0;j<m->file_asm.len;j++)clink_asm(&escape,m->file_asm.data[j]);
  for(size_t j=0;j<m->ndata;j++)for(size_t k=0;k<m->data[j].nrelocs;k++){
    const CirReloc *r=&m->data[j].relocs[k];clink_symbol(&escape,r->symbol);clink_symbol(&escape,r->subtract);
  }
  for(size_t j=0;j<m->len;j++){
    const CirFn *f=m->fns[j];CBoolValue *v=NULL;
    for(size_t b=0;b<f->len;b++)for(size_t n=0;n<f->blocks[b].len;n++){
      const CirInst *i=&f->blocks[b].inst[n];
      const char *sym=cir_symbol(i);
      if(i->op==CIR_CALL&&cir_private_direct_call(i)&&sym){
        size_t k=clink_index(&escape,sym);
        if(k!=(size_t)-1&&!escape.marked[k]){
          const CirFn *callee=m->fns[k];
          size_t nargs=cir_nargs(i);
          if(nargs!=callee->nparams){clink_mark(&escape,k);continue;}
          if(!v)v=cbvalues(f);
          const CirId *args=cir_args(i);
          const CirType *at=cir_arg_types(i);
          for(size_t z=0;z<nargs;z++)if(callee->params[z].flags&CIR_BOOL){
            int t=(at[z].flags&CIR_BOOL)?cbtruth(v,args[z],NULL,0,20):-1;
            facts[k][z]|=t<0?3:1u<<t;
          }
        }
      }else clink_symbol(&escape,sym);
      if(i->op==CIR_ASM){
        clink_asm(&escape,i->asm_data->text);
        for(size_t k=0;k<i->asm_data->nops;k++)clink_symbol(&escape,i->asm_data->ops[k].symbol);
      }
    }
    free(v);
  }
  for(size_t j=0;j<m->len;j++)if(facts[j]&&!escape.marked[j]){
    CirFn *f=m->fns[j];bool known=false,changed=false;
    for(size_t k=0;k<f->nparams;k++)if(facts[j][k]==1||facts[j][k]==2)known=true;
    if(!known)continue;
    CBoolValue *v=cbvalues(f);
    for(size_t b=0;b<f->len;b++){
      CirBlock *block=&f->blocks[b];if(!block->len)continue;
      CirInst *term=&block->inst[block->len-1];
      if(term->op!=CIR_BRANCH)continue;
      int truth=cbtruth(v,term->a,facts[j],f->nparams,20);if(truth<0)continue;
      *term=(CirInst){.op=CIR_JUMP,.yes=truth?term->yes:term->no,.loc=term->loc};changed=true;
    }
    free(v);if(changed)cprune_unreachable(f);
  }
done:
  for(size_t j=0;j<m->len;j++)free(facts[j]);
  free(facts);free(escape.names);free(escape.queue);free(escape.marked);
}
