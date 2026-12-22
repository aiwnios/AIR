/* A kernel may discard .init.text after boot. An out-of-line private helper
   reached *only* by direct calls from that section can use the same lifetime.
   Never change an explicit placement or infer lifetime from a reference to
   init data. Ordinary consumers, address-taking and opaque roots veto it. */
typedef struct CInitEdge CInitEdge;
struct CInitEdge {size_t to;CInitEdge *next;};
static void cinit_propagate(CInitEdge **calls,unsigned char *life,size_t *q,size_t used){
  for(size_t h=0;h<used;h++){
    size_t from=q[h];
    for(CInitEdge *e=calls[from];e;e=e->next){
      unsigned add=life[from]&~life[e->to];
      if(add){life[e->to]|=add;q[used++]=e->to;}
    }
  }
}
static void cinherit_kernel_init_section(CirModule *m){
  if(!m->kernel_image||!m->len)return;
  bool any=false;for(size_t j=0;j<m->len;j++)
    if(m->fns[j]->section&&!strcmp(m->fns[j]->section,".init.text")){any=true;break;}
  if(!any)return;
  CLinkLive pin={.names=fe_alloc(m->len*sizeof *pin.names),
                 .marked=fe_alloc(m->len*sizeof *pin.marked),.queue=fe_alloc(m->len*sizeof *pin.queue)};
  CInitEdge **calls=fe_alloc(m->len*sizeof *calls);unsigned char *life=fe_alloc(m->len);
  size_t *q=fe_alloc(2*m->len*sizeof *q);
  for(size_t j=0;j<m->len;j++){
    const CirFn *f=m->fns[j];
    if(f->private_unplaced)pin.names[pin.count++]=(CLinkFn){f->name,j};
  }
  qsort(pin.names,pin.count,sizeof *pin.names,clink_name_order);
  for(size_t j=0;j<m->nlinks;j++)clink_symbol(&pin,m->links[j].target);
  for(size_t j=0;j<m->file_asm.len;j++)clink_asm(&pin,m->file_asm.data[j]);
  for(size_t j=0;j<m->ndata;j++)for(size_t k=0;k<m->data[j].nrelocs;k++){
    const CirReloc *r=&m->data[j].relocs[k];clink_symbol(&pin,r->symbol);clink_symbol(&pin,r->subtract);
  }
  for(size_t j=0;j<m->len;j++){
    const CirFn *f=m->fns[j];
    for(size_t b=0;b<f->len;b++)for(size_t n=0;n<f->blocks[b].len;n++){
      const CirInst *i=&f->blocks[b].inst[n];
      const char *sym=cir_symbol(i);
      if(i->op==CIR_CALL&&cir_private_direct_call(i)&&sym){
        size_t k=clink_index(&pin,sym);
        if(k!=(size_t)-1){CInitEdge *e=fe_alloc(sizeof *e);*e=(CInitEdge){k,calls[j]};calls[j]=e;}
      }else clink_symbol(&pin,sym);
      if(i->op==CIR_LABEL_MARK&&f->private_unplaced)clink_mark(&pin,j);
      if(i->op==CIR_ASM){
        const CirAsm *a=i->asm_data;clink_asm(&pin,a->text);
        for(size_t k=0;k<a->nops;k++)clink_symbol(&pin,a->ops[k].symbol);
        /* Opaque templates can export another entry or side-section metadata
           referring to the containing function without spelling its name. */
        if(f->private_unplaced&&!cdiscardable_dead_asm(a))clink_mark(&pin,j);
      }
    }
  }
  size_t used=0;
  for(size_t j=0;j<m->len;j++){
    const CirFn *f=m->fns[j];
    if(f->section&&!strcmp(f->section,".init.text"))life[j]=1;
    else if(!f->private_unplaced||pin.marked[j])life[j]=2;
    if(life[j])q[used++]=j;
  }
  cinit_propagate(calls,life,q,used);
  /* An emitted rootless private component stays in .text. Its outgoing
     relocations must not target helpers newly moved to discarded memory. */
  used=0;
  for(size_t j=0;j<m->len;j++)if(!life[j]){life[j]=2;q[used++]=j;}
  cinit_propagate(calls,life,q,used);
  for(size_t j=0;j<m->len;j++){
    if(m->fns[j]->private_unplaced&&life[j]==1)m->fns[j]->section=".init.text";
    while(calls[j]){CInitEdge *e=calls[j];calls[j]=e->next;free(e);}
  }
  free(q);free(life);free(calls);free(pin.names);free(pin.marked);free(pin.queue);
}
