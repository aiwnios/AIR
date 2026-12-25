/* The AST intentionally overapproximates reachability before CFG lowering,
   especially in functions with inline asm. Once unreachable CIR blocks
   have been pruned, follow the remaining ELF references from the roots.
   Only private candidates explicitly permitted by the frontend can go. */
typedef struct { const char *name; size_t index; } CLinkFn;
typedef struct {
  CLinkFn *names;
  size_t count,*queue,tail;
  bool *marked;
} CLinkLive;

static int clink_name_order(const void *a,const void *b){
  return strcmp(((const CLinkFn*)a)->name,((const CLinkFn*)b)->name);
}
/* clink_index binary-searches by name. Names are normally unique; with a
 * duplicate the stable sort keeps the first source-order index, whereas qsort
 * could return either. */
#include "air/sort.h"
static inline int clink_name_less(CLinkFn a,CLinkFn b){return clink_name_order(&a,&b)<0;}
AIR_DEFINE_SORT(clink_name_sort,CLinkFn,clink_name_less)
static size_t clink_index(const CLinkLive *l,const char *name){
  size_t lo=0,hi=l->count;
  while(lo<hi){
    size_t i=lo+(hi-lo)/2;
    int c=strcmp(name,l->names[i].name);
    if(!c)return l->names[i].index;
    if(c>0)lo=i+1;else hi=i;
  }
  return (size_t)-1;
}
static void clink_mark(CLinkLive *l,size_t j){
  if(l->marked[j])return;
  l->marked[j]=true;l->queue[l->tail++]=j;
}
static void clink_symbol(CLinkLive *l,const char *name){
  if(!name)return;
  size_t lo=0,hi=l->count;
  while(lo<hi){
    size_t i=lo+(hi-lo)/2;
    if(strcmp(l->names[i].name,name)<0)lo=i+1;else hi=i;
  }
  for(size_t i=lo;i<l->count&&!strcmp(l->names[i].name,name);i++)
    clink_mark(l,l->names[i].index);
}
static void clink_asm(CLinkLive *l,const char *text){
  if(!text||!*text)return;
  bool all=asm_synthesizes_names(text);
  for(size_t i=0;i<l->count;i++){
    size_t j=l->names[i].index;
    if(!l->marked[j]&&(all||asm_spells_name(text,l->names[i].name)))clink_mark(l,j);
  }
}
static CLinkLive clink_create(size_t n){
  return (CLinkLive){.names=fe_alloc(n*sizeof(CLinkFn)),.queue=fe_alloc(n*sizeof(size_t)),
                     .marked=fe_alloc(n*sizeof(bool))};
}
static void clink_free(CLinkLive *l){
  free(l->names);free(l->queue);free(l->marked);
}
static void clink_relocs(CLinkLive *l,const CirData *d){
  for(size_t k=0;k<d->nrelocs;k++){
    clink_symbol(l,d->relocs[k].symbol);
    clink_symbol(l,d->relocs[k].subtract);
  }
}
static void clink_function_roots(CLinkLive *l,const CirModule *m){
  clink_name_sort(l->names,l->count);
  for(size_t j=0;j<m->file_asm.len;j++)clink_asm(l,m->file_asm.data[j]);
  for(size_t j=0;j<m->nlinks;j++)clink_symbol(l,m->links[j].target);
  for(size_t j=0;j<m->ndata;j++)clink_relocs(l,&m->data[j]);
}
static void clink_inline_asm(CLinkLive *l,const CirAsm *a){
  clink_asm(l,a->text);
  for(size_t k=0;k<a->nops;k++)clink_symbol(l,a->ops[k].symbol);
}
static void clink_function_refs(CLinkLive *l,const CirFn *f){
  for(size_t b=0;b<f->len;b++)for(size_t k=0;k<f->blocks[b].len;k++){
    const CirInst *in=&f->blocks[b].inst[k];
    clink_symbol(l,cir_symbol(in));
    if(in->op==CIR_ASM)clink_inline_asm(l,in->asm_data);
  }
}
static void cprune_unused_private_definitions(CirModule *m){
  if(!m->len)return;
  CLinkLive l=clink_create(m->len);
  for(size_t j=0;j<m->len;j++){
    const CirFn *f=m->fns[j];
    if(!f->maybe_unused_private){clink_mark(&l,j);continue;}
    /* Keep opaque assembler definitions and functions with addressable
       labels: assembly/data can enter the body without naming the function. */
    bool alternate_entry=false;
    for(size_t b=0;b<f->len&&!alternate_entry;b++)for(size_t i=0;i<f->blocks[b].len;i++){
      const CirInst *in=&f->blocks[b].inst[i];
      if(in->op==CIR_LABEL_MARK||(in->op==CIR_ASM&&!cdiscardable_dead_asm(in->asm_data))){
        alternate_entry=true;break;
      }
    }
    if(alternate_entry)clink_mark(&l,j);
    else l.names[l.count++]=(CLinkFn){f->name,j};
  }
  if(!l.count){clink_free(&l);return;}
  clink_function_roots(&l,m);
  for(size_t head=0;head<l.tail;head++)clink_function_refs(&l,m->fns[l.queue[head]]);
  size_t out=0;
  for(size_t j=0;j<m->len;j++)if(l.marked[j])m->fns[out++]=m->fns[j];
  m->len=out;
  clink_free(&l);
}

/* Same liveness contract as the function prune above, applied to global data:
   a private object survives only when code, assembler text, another surviving
   object or module metadata can still name it. Storage with an externally
   visible identity is never a candidate. Runs after functions so definitions
   dropped there no longer keep their data alive. */
static void cprune_unused_private_data(CirModule *m,const Var *globals){
  if(!m->prune_orphan_statics||!m->ndata)return;
  CLinkLive l=clink_create(m->ndata);
  for(size_t j=0;j<m->ndata;j++){
    const CirData *d=&m->data[j];
    bool private_candidate=d->internal&&!d->retain&&!d->weak&&!d->section&&!d->tls;
    if(!private_candidate){clink_mark(&l,j);continue;}
    l.names[l.count++]=(CLinkFn){d->name,j};
  }
  if(!l.count){clink_free(&l);return;}
  clink_name_sort(l.names,l.count);
  /* Pins, explicit metadata and asm spellings root storage even when no C
     instruction names it. */
  for(const Var *v=globals;v;v=v->next){
    if(!v->rare)continue;
    const FeAttrs *va=v->rare->attrs;
    if(va&&(va->used||va->retain||va->section||
                  va->weak||va->alias||va->visibility))
      clink_symbol(&l,linkname(v));
    if(v->rare->register_name)clink_symbol(&l,linkname(v));
    if(v->rare->asm_name)clink_symbol(&l,v->rare->asm_name);
    if(v->rare->link_alias){clink_symbol(&l,linkname(v));clink_symbol(&l,linkname(v->rare->link_alias));}
  }
  for(size_t j=0;j<m->file_asm.len;j++)clink_asm(&l,m->file_asm.data[j]);
  for(size_t j=0;j<m->nlinks;j++){
    clink_symbol(&l,m->links[j].name);clink_symbol(&l,m->links[j].target);
  }
  for(size_t j=0;j<m->nvisibility;j++)clink_symbol(&l,m->visibility[j].name);
  for(size_t j=0;j<m->llvm_external_objects.len;j++)clink_symbol(&l,m->llvm_external_objects.data[j]);
  for(size_t j=0;j<m->llvm_nprototypes;j++)clink_symbol(&l,m->llvm_prototypes[j].name);
  for(size_t j=0;j<m->len;j++)clink_function_refs(&l,m->fns[j]);
  for(size_t head=0;head<l.tail;head++)clink_relocs(&l,&m->data[l.queue[head]]);
  size_t out=0;
  for(size_t j=0;j<m->ndata;j++)if(l.marked[j])m->data[out++]=m->data[j];
  m->ndata=out;
  clink_free(&l);
}
