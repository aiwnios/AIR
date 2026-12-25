/* Source label identity and provenance for typed LLVM computed goto.
 * LLVM indirectbr requires every destination to derive from an actual
 * blockaddress in this function. Do not infer labels from arbitrary words. */
static CLLabel *cl_label_find(CLModule *x,const char *name){
  if(name)for(size_t n=0;n<x->nlabels;n++)if(!strcmp(name,x->labels[n].name))return x->labels+n;
  return NULL;
}
static CLLabelTable *cl_label_table(CLModule *x,const char *name){
  if(name)for(size_t n=0;n<x->ntables;n++)if(!strcmp(name,x->tables[n].data->name))return x->tables+n;
  return NULL;
}
static const char *cl_collect_labels(CLModule *x){
  const CirModule *m=x->m;
  for(size_t n=0;n<m->len;n++){
    const CirFn *f=m->fns[n];
    for(size_t b=0;b<f->len;b++)for(size_t k=0;k<f->blocks[b].len;k++){
      const CirInst *i=f->blocks[b].inst+k;
      if(i->op!=CIR_LABEL_MARK)continue;
      bool local;
      if(k||!b||!i->sym||i->a||i->b||i->id||cl_label_find(x,i->sym)||
         cl_find(x,i->sym)||cl_data(m,i->sym,&local)||x->nlabels>=CL_MAX_SYMBOLS)
        return "invalid, duplicate or conflicting source label identity";
      CLLabel *p=realloc(x->labels,(x->nlabels+1)*sizeof(*p));
      if(!p)return "out of memory collecting source labels";
      x->labels=p;x->labels[x->nlabels++]=(CLLabel){i->sym,f,(CirId)b+1,UINT_MAX};
    }
  }
  if(!x->nlabels)return NULL;
  /* Complete immutable private pointer slots, all with the same owner.
   * No offsets, differences, holes or ordinary object/function pointers. */
  for(size_t n=0;n<m->ndata;n++){
    const CirData *d=m->data+n;const CirFn *owner=NULL;
    for(size_t k=0;k<d->nrelocs;k++){
      const CirReloc *r=d->relocs+k;CLLabel *l=cl_label_find(x,r->symbol);
      if(cl_label_find(x,r->subtract))return "unsupported source label difference relocation";
      if(l){if(owner&&owner!=l->owner)return "mixed source label owners";owner=l->owner;}
    }
    if(!owner)continue;
    if(!d->internal||!d->readonly||d->align<8||!d->size||d->size%8||d->nrelocs!=d->size/8||x->ntables>=CL_MAX_SYMBOLS)
      return "source label table must be immutable private complete pointer slots";
    for(size_t k=0;k<d->nrelocs;k++){
      const CirReloc *r=d->relocs+k;CLLabel *l=cl_label_find(x,r->symbol);
      if(!l||l->owner!=owner||r->width!=8||r->offset!=8*k||r->addend||r->subtract)
        return "invalid source label table relocation";
    }
    CLLabelTable *p=realloc(x->tables,(x->ntables+1)*sizeof(*p));
    if(!p)return "out of memory collecting source label tables";
    x->tables=p;x->tables[x->ntables++]=(CLLabelTable){d,owner};
  }
  for(size_t n=0;n<m->ndata;n++)for(size_t k=0;k<m->data[n].nrelocs;k++){
    const CirReloc *r=m->data[n].relocs+k;
    if(cl_label_table(x,r->symbol)||cl_label_table(x,r->subtract))
      return "source label table address escapes through static relocation";
  }
  return NULL;
}
static bool cl_label_resolve(void *ctx,const char *name,char *fn,size_t cap,unsigned *block){
  CLModule *x=ctx;CLLabel *l=cl_label_find(x,name);
  if(!l||l->air_block==UINT_MAX||!cl_name(l->owner->name,l->owner->internal,fn,cap))return false;
  *block=l->air_block;return true;
}

typedef struct {
  CLModule *x;const CirFn *f;const CirInst **defs;CirId *blocks;
  unsigned char *label,*table,*home;
  unsigned n_homes;
} CLLabelProof;
static const CirInst *cl_label_def(const CLLabelProof *p,CirId id){
  return id&&id<p->f->next_id?p->defs[id]:NULL;
}
static bool cl_label_ptr(CirType t){return t.kind==CIR_PTR&&t.bits==64&&t.size==8&&!t.abi&&!(t.flags&~CIR_UNSIGNED);}
/* Whole-slot alignment is a low-bit property; defined C accesses must
 * remain within the original object. Never claim OOB indexing is valid. */
static bool cl_slot_offset(CLLabelProof *p,CirId id,unsigned depth,unsigned *budget){
  if(!*budget)return false;
  --*budget;
  const CirInst *i=cl_label_def(p,id);
  if(!i||depth>32||i->type.kind!=CIR_INT||i->type.bits<3||i->type.bits>64)return false;
  switch(i->op){
  case CIR_CONST:return !(i->imm&7);
  case CIR_CAST:return cl_slot_offset(p,i->a,depth+1,budget);
  case CIR_MUL:return cl_slot_offset(p,i->a,depth+1,budget)||cl_slot_offset(p,i->b,depth+1,budget);
  case CIR_ADD:case CIR_SUB:return cl_slot_offset(p,i->a,depth+1,budget)&&cl_slot_offset(p,i->b,depth+1,budget);
  case CIR_SHL:{const CirInst *n=cl_label_def(p,i->b);return n&&n->op==CIR_CONST&&n->imm>=3&&n->imm<i->type.bits;}
  default:return false;
  }
}
/* 0 unseen, 1 active (reject cycles), 2 proven, 3 rejected. */
static bool cl_table_ptr(CLLabelProof *p,CirId id,unsigned depth){
  const CirInst *i=cl_label_def(p,id);
  if(!i||depth>64||!cl_label_ptr(i->type))return false;
  unsigned char *state=p->table+id;if(*state)return *state==2;*state=1;
  bool yes=false;
  if(i->op==CIR_SYMBOL){CLLabelTable *t=cl_label_table(p->x,i->sym);yes=t&&t->owner==p->f;}
  else if(i->op==CIR_PTRADD){unsigned budget=128;yes=cl_table_ptr(p,i->a,depth+1)&&cl_slot_offset(p,i->b,0,&budget);}
  else if(i->op==CIR_CAST)yes=cl_table_ptr(p,i->a,depth+1);
  *state=yes?2:3;return yes;
}
static bool cl_label_value(CLLabelProof *p,CirId id,unsigned depth);
/* Walk paths on which a private entry home is still uninitialized. Indirect
 * edges conservatively reach all address-taken labels in this function. */
static bool cl_home_initialized(CLLabelProof *p,CirId id){
  const CirFn *f=p->f;unsigned char seen[CL_MAX_BLOCKS+1]={0};CirId queue[CL_MAX_BLOCKS+1];
  size_t head=0,tail=0;seen[1]=1;queue[tail++]=1;
  #define CL_ENQUEUE(d) do{CirId q=(d);if(!q||q>f->len)return false;if(!seen[q]){seen[q]=1;queue[tail++]=q;}}while(0)
  while(head<tail){
    const CirBlock *b=&f->blocks[queue[head++]-1];bool written=false;
    for(size_t k=0;k<b->len;k++){
      const CirInst *i=b->inst+k;
      if(i->a==id&&i->op==CIR_LOAD)return false;
      if(i->a==id&&i->op==CIR_STORE){written=true;break;}
    }
    if(written)continue;
    const CirInst *t=b->inst+b->len-1;
    if(t->op==CIR_JUMP||t->op==CIR_BRANCH){CL_ENQUEUE(t->yes);if(t->op==CIR_BRANCH)CL_ENQUEUE(t->no);}
    else if(t->op==CIR_SWITCH){CL_ENQUEUE(t->dispatch->fallback);for(size_t k=0;k<t->dispatch->count;k++)CL_ENQUEUE(t->dispatch->cases[k].target);}
    else if(t->op==CIR_INDIRECT_JUMP)for(size_t k=0;k<p->x->nlabels;k++)if(p->x->labels[k].owner==f)CL_ENQUEUE(p->x->labels[k].block);
  }
  #undef CL_ENQUEUE
  return true;
}
static bool cl_label_home(CLLabelProof *p,CirId id,unsigned depth){
  const CirInst *d=cl_label_def(p,id);
  if(!d||depth>64||d->op!=CIR_LOCAL||d->imm!=8||d->hi<8||p->blocks[id]!=1)return false;
  unsigned char *state=p->home+id;if(*state)return *state==2;*state=1;
  if(++p->n_homes>128){*state=3;return false;}
  bool yes=true,stored=false;
  for(size_t b=0;b<p->f->len&&yes;b++)for(size_t k=0;k<p->f->blocks[b].len;k++){
    const CirInst *i=p->f->blocks[b].inst+k;
    if(i->b==id){yes=false;break;}
    for(size_t n=0;n<cir_nargs(i);n++)if(cir_arg(i,n)==id){yes=false;break;}
    if(i->a==id){
      if(!cl_label_ptr(i->type)||(i->op!=CIR_LOAD&&i->op!=CIR_STORE)){yes=false;break;}
      if(i->op==CIR_STORE){stored=true;if(!cl_label_value(p,i->b,depth+1)){yes=false;break;}}
    }
  }
  yes=yes&&stored&&cl_home_initialized(p,id);*state=yes?2:3;return yes;
}
static bool cl_label_value(CLLabelProof *p,CirId id,unsigned depth){
  const CirInst *i=cl_label_def(p,id);
  if(!i||depth>64||!cl_label_ptr(i->type))return false;
  unsigned char *state=p->label+id;if(*state)return *state==2;*state=1;
  bool yes=false;
  if(i->op==CIR_LABEL_ADDR)yes=i->yes>1&&i->yes<=p->f->len&&p->f->blocks[i->yes-1].len&&p->f->blocks[i->yes-1].inst[0].op==CIR_LABEL_MARK;
  else if(i->op==CIR_LOAD)yes=cl_table_ptr(p,i->a,depth+1)||cl_label_home(p,i->a,depth+1);
  else if(i->op==CIR_CAST)yes=cl_label_value(p,i->a,depth+1);
  *state=yes?2:3;return yes;
}
static bool cl_label_use(CLLabelProof *p,const CirInst *i,CirId id,bool first){
  if(!id)return true;
  if(cl_label_value(p,id,0)){
    if(first&&i->op==CIR_INDIRECT_JUMP)return true;
    if(first&&i->op==CIR_CAST&&cl_label_value(p,i->id,0))return true;
    if(!first&&i->op==CIR_STORE&&cl_label_home(p,i->a,0))return true;
    return false; /* Do not inspect, compare, call, return or escape label bits. */
  }
  if(cl_table_ptr(p,id,0)){
    if(!first)return false;
    if((i->op==CIR_PTRADD||i->op==CIR_CAST)&&cl_table_ptr(p,i->id,0))return true;
    if(i->op==CIR_LOAD&&cl_label_value(p,i->id,0))return true;
    return false;
  }
  return true;
}
static const char *cl_validate_label_flow(CLModule *x,const CirFn *f){
  bool uses=false;
  for(size_t b=0;b<f->len&&!uses;b++)for(size_t k=0;k<f->blocks[b].len;k++){
    const CirInst *i=f->blocks[b].inst+k;
    if(i->op==CIR_LABEL_MARK||i->op==CIR_LABEL_ADDR||i->op==CIR_INDIRECT_JUMP||
       (i->op==CIR_SYMBOL&&cl_label_table(x,i->sym))){uses=true;break;}
  }
  if(!uses)return NULL;
  CLLabelProof p={.x=x,.f=f};size_t n=f->next_id;
  p.defs=calloc(n,sizeof(*p.defs));p.blocks=calloc(n,sizeof(*p.blocks));
  p.label=calloc(n,1);p.table=calloc(n,1);p.home=calloc(n,1);
  const char *why=NULL;
  if(!p.defs||!p.blocks||!p.label||!p.table||!p.home){why="out of memory proving source label flow";goto done;}
  for(size_t b=0;b<f->len&&!why;b++)for(size_t k=0;k<f->blocks[b].len;k++){
    const CirInst *i=f->blocks[b].inst+k;
    if(i->id){if(i->id>=n||p.defs[i->id]){why="invalid source label-flow value ID";break;}p.defs[i->id]=i;p.blocks[i->id]=(CirId)b+1;}
  }
  /* Prove the actual dispatch operands first, then all label/table uses. */
  for(size_t b=0;b<f->len&&!why;b++)for(size_t k=0;k<f->blocks[b].len;k++){
    const CirInst *i=f->blocks[b].inst+k;
    if(i->op==CIR_LABEL_ADDR&&!cl_label_value(&p,i->id,0)){why="invalid source label address";break;}
    if(i->op==CIR_SYMBOL&&cl_label_table(x,i->sym)&&!cl_table_ptr(&p,i->id,0)){why="foreign source label table reference";break;}
    if(i->op==CIR_INDIRECT_JUMP&&!cl_label_value(&p,i->a,0)){why="computed goto lacks a proven same-function label value";break;}
  }
  if(!why)for(size_t b=0;b<f->len&&!why;b++)for(size_t k=0;k<f->blocks[b].len;k++){
    const CirInst *i=f->blocks[b].inst+k;
    if(!cl_label_use(&p,i,i->a,true)||!cl_label_use(&p,i,i->b,false)){
      why="source label value or table address escapes or is inspected";break;
    }
    for(size_t j=0;j<cir_nargs(i);j++)if(cl_label_value(&p,cir_arg(i,j),0)||cl_table_ptr(&p,cir_arg(i,j),0)){
      why="source label value or table address passed to call";break;
    }
  }
done:
  free(p.defs);free(p.blocks);free(p.label);free(p.table);free(p.home);return why;
}
