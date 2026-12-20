#include "cir_full_lto.h"
#include <limits.h>
#include <stdlib.h>

/* Names are keyed by both object and spelling before combining their bodies.
 * An undefined foo in object A must never resolve to static foo in B. */
#define PRIVATE_PREFIX ".air.c23.full."
typedef struct { size_t owner; const char *name,*fresh; CirFn *fn; bool local; } Name;
typedef struct { Name *a;size_t n; } Names;

static int namecmp(const void *p,const void *q){
  const Name *a=p,*b=q;
  return a->owner!=b->owner?(a->owner<b->owner?-1:1):strcmp(a->name,b->name);
}
static int publiccmp(const void *p,const void *q){
  const Name *a=*(Name *const *)p,*b=*(Name *const *)q;
  return strcmp(a->name,b->name);
}
static Name *lookup(Names n,size_t u,const char *s){
  if(!s||!n.n)return NULL;
  Name key={.owner=u,.name=s};
  return bsearch(&key,n.a,n.n,sizeof *n.a,namecmp);
}
static const char *renamed(Names n,size_t u,const char *s){
  Name *v=lookup(n,u,s);
  return v&&v->local?v->fresh:s;
}
static bool reserved(const char *s){return s&&strncmp(s,PRIVATE_PREFIX,sizeof PRIVATE_PREFIX-1)==0;}
static void *array(size_t n,size_t size){
  if(n>SIZE_MAX/size)fe_error((SrcLoc){0},"CIR full LTO: exhausted array bounds");
  return fe_alloc(n*size);
}
static void *copy(const void *p,size_t n,size_t width){
  if(!n)return NULL;
  void *q=array(n,width);memcpy(q,p,n*width);return q;
}
static bool same_mode(const CirModule *a,const CirModule *b){
  return a->kernel_image==b->kernel_image&&a->conserve_stack==b->conserve_stack&&
    a->constant_byte_order==b->constant_byte_order&&a->inline_small==b->inline_small&&
    a->prune_orphan_statics==b->prune_orphan_statics&&a->optimize_switches==b->optimize_switches&&
    a->unroll_loops==b->unroll_loops&&a->peel_loops==b->peel_loops&&a->trace_tails==b->trace_tails&&a->lto==b->lto;
}
static const char *screen(const CirModule *m){
  if(m->file_asm.len)return "file-scope assembly requires separate assembly namespaces";
  for(size_t j=0;j<m->ndata;j++){
    const CirData *d=&m->data[j];
    if(d->weak||d->section)return "weak or explicitly sectioned data requires native object resolution";
    if(reserved(d->name))return "reserved full-LTO symbol spelling";
    for(size_t k=0;k<d->nrelocs;k++)
      if(reserved(d->relocs[k].symbol)||reserved(d->relocs[k].subtract))
        return "reserved full-LTO relocation spelling";
  }
  for(size_t j=0;j<m->nlinks;j++){
    const CirLink *l=&m->links[j];
    if(l->weak||!l->target)return "weak linkage requires native object resolution";
    if(reserved(l->name)||reserved(l->target))return "reserved full-LTO alias spelling";
  }
  for(size_t j=0;j<m->nvisibility;j++){
    const CirVisibility *v=&m->visibility[j];
    if(v->weak_undefined)return "undefined weak binding requires native object resolution";
    if(reserved(v->name))return "reserved full-LTO visibility spelling";
  }
  for(size_t j=0;j<m->len;j++){
    const CirFn *f=m->fns[j];
    if(f->weak||f->section)return "weak or explicitly sectioned function requires native object resolution";
    if(reserved(f->name))return "reserved full-LTO function spelling";
    for(size_t k=0;k<f->len;k++)for(size_t z=0;z<f->blocks[k].len;z++){
      const CirInst *i=&f->blocks[k].inst[z];
      if(i->op==CIR_ASM||i->op==CIR_LABEL_MARK)
        return "assembly or addressable assembler labels require the original assembly namespace";
      if(reserved(cir_symbol(i)))return "reserved full-LTO reference spelling";
    }
  }
  return NULL;
}
static void name_add(Names *n,size_t u,const char *s,bool local){
  n->a[n->n++]=(Name){.owner=u,.name=s,.local=local};
}
/* A standard link can synthesize these names even without a custom script.
 * Conservatively exclude every leading underscore (including __start_ /
 * __stop_ section sentinels), and non-C assembler spellings. */
static bool application_symbol(const char *s){
  if(!s||!(('a'<=*s&&*s<='z')||('A'<=*s&&*s<='Z')))return false;
  if(!strcmp(s,"etext")||!strcmp(s,"edata")||!strcmp(s,"data_start")||!strcmp(s,"end"))return false;
  for(s++;*s;s++)if(!(('a'<=*s&&*s<='z')||('A'<=*s&&*s<='Z')||
             ('0'<=*s&&*s<='9')||*s=='_'))return false;
  return true;
}
static bool eqtype(CirType a,CirType b){
  return a.kind==b.kind&&a.bits==b.bits&&a.flags==b.flags&&a.abi==b.abi&&a.align==b.align&&a.size==b.size;
}

/* This is actual CIR body import, not expression recipe substitution. Memory
 * operations (including observable global accesses) stay in source order.
 * An inlining budget is an optimizer decision, never an IR-format limit. */
enum { MAX_BODY=64, MAX_IMPORTS=16 };
static bool importable(const CirFn *from,const CirInst *site){
  if(!from||from->noipa||from->has_alloca||from->gnu_setjmp||from->ms_abi||from->variadic||
     from->x64_isa||from->len!=1||from->blocks[0].len>MAX_BODY||
     !from->next_id||from->next_id>MAX_BODY+1||!from->lto_sig||
     site->call_flags!=CIR_CALL_LTO_CANDIDATE||
     from->lto_sig!=(unsigned)(site->subop|(site->lto_sig_hi<<8))||
     !eqtype(from->result,site->type)||!site->id||from->nparams!=cir_nargs(site))return false;
  const CirType *at=cir_arg_types(site);
  for(size_t n=0;n<from->nparams;n++)if(!at||!eqtype(from->params[n],at[n]))return false;
  const CirBlock *b=&from->blocks[0];
  bool seen[MAX_BODY+1]={false},home[MAX_BODY+1]={false};
  for(size_t n=0;n<b->len;n++){
    const CirInst *i=&b->inst[n];
    if(i->id>=from->next_id||i->a>=from->next_id||i->b>=from->next_id||
       (i->a&&!seen[i->a])||(i->b&&!seen[i->b])||(i->id&&seen[i->id]))return false;
    /* Don't export a callee stack object's identity or lifetime into caller. */
    if((home[i->a]&&i->op!=CIR_LOAD&&i->op!=CIR_STORE)||home[i->b])return false;
    switch(i->op){
    case CIR_PARAM:if(i->imm>=from->nparams||!eqtype(i->type,from->params[i->imm]))return false;break;
    case CIR_LOCAL:if(i->imm>8||i->hi>8)return false;home[i->id]=true;break;
    case CIR_RETURN:if(!i->a||n+1!=b->len)return false;break;
    case CIR_SYMBOL:case CIR_TLS_ADDR:case CIR_LOAD:case CIR_STORE:
    case CIR_CONST:case CIR_CAST:case CIR_ADD:case CIR_SUB:case CIR_MUL:
    case CIR_DIV:case CIR_MOD:case CIR_SHL:case CIR_SHR:case CIR_AND:
    case CIR_OR:case CIR_XOR:case CIR_NEG:case CIR_BNOT:case CIR_EQ:
    case CIR_NE:case CIR_LT:case CIR_LE:case CIR_GT:case CIR_GE:case CIR_PTRADD:break;
    default:return false;
    }
    if(i->type.kind==CIR_AGG||i->type.kind==CIR_FLOAT)return false;
    if(i->id)seen[i->id]=true;
  }
  return b->len&&b->inst[b->len-1].op==CIR_RETURN;
}
static size_t inline_one(CirFn *to,CirBlock *b,size_t pos,const CirFn *from){
  const CirInst call=b->inst[pos];const CirBlock *src=&from->blocks[0];
  if(to->next_id>UINT_MAX-MAX_BODY||b->len>SIZE_MAX-MAX_BODY)return 0;
  CirId ids[MAX_BODY+1]={0};CirInst buf[MAX_BODY];size_t used=0;
  for(size_t n=0;n<src->len;n++){
    const CirInst *old=&src->inst[n];CirInst i=*old;
    if(i.op==CIR_PARAM){ids[i.id]=cir_arg(&call,(size_t)i.imm);continue;}
    if(i.op==CIR_RETURN){
      /* Retain the old call's result ID, including across successor blocks. */
      buf[used++]=(CirInst){.op=CIR_CAST,.id=call.id,.a=ids[i.a],.type=call.type,.loc=call.loc};
      continue;
    }
    i.a=ids[i.a];i.b=ids[i.b];if(i.id)i.id=ids[i.id]=to->next_id++;
    buf[used++]=i;
  }
  size_t len=b->len+used-1;CirInst *fresh=array(len,sizeof *fresh);
  memcpy(fresh,b->inst,pos*sizeof *fresh);memcpy(fresh+pos,buf,used*sizeof *fresh);
  memcpy(fresh+pos+used,b->inst+pos+1,(b->len-pos-1)*sizeof *fresh);
  free(b->inst);b->inst=fresh;b->len=b->cap=len;return used;
}

const char *cir_full_merge(CirModule *out,CirModule *const *units,size_t count,
                          bool (*prevails)(const char *,void *),void *ctx,size_t *inlined){
  if(!out||!units||!count)return "no CIR modules to merge";
  size_t defs=0,nf=0;
  for(size_t u=0;u<count;u++){
    const CirModule *m=units[u];
    if(!m||out==m)return "invalid CIR module input";
    if(!same_mode(units[0],m))return "translation units have different CIR lowering policies";
    const char *why=screen(m);if(why)return why;
    if(m->len>SIZE_MAX-defs||m->ndata>SIZE_MAX-defs-m->len||
       m->nlinks>SIZE_MAX-defs-m->len-m->ndata)return "too many CIR symbols";
    defs+=m->len+m->ndata+m->nlinks;nf+=m->len;
  }
  Names ns={.a=array(defs,sizeof(Name))};Name **public=array(defs,sizeof *public);
  size_t npublic=0;const char *why=NULL;
  for(size_t u=0;u<count;u++){
    const CirModule *m=units[u];
    for(size_t j=0;j<m->len;j++)name_add(&ns,u,m->fns[j]->name,m->fns[j]->internal);
    for(size_t j=0;j<m->ndata;j++)name_add(&ns,u,m->data[j].name,m->data[j].internal);
    for(size_t j=0;j<m->nlinks;j++)name_add(&ns,u,m->links[j].name,m->links[j].internal);
  }
  qsort(ns.a,ns.n,sizeof *ns.a,namecmp);
  for(size_t j=0;j<ns.n;j++){
    Name *n=ns.a+j;
    if(j&&!namecmp(n-1,n)){why="duplicate definition in CIR module";goto done;}
    if(!n->local)public[npublic++]=n;
  }
  qsort(public,npublic,sizeof *public,publiccmp);
  for(size_t j=1;j<npublic;j++)if(!publiccmp(public+j-1,public+j)){
    why="duplicate public definition requires native object resolution";goto done;
  }
  for(size_t u=0;u<count;u++)for(size_t j=0;j<units[u]->nlinks;j++)
    if(!lookup(ns,u,units[u]->links[j].target)){
      why="alias target not defined in its original object";goto done;
    }
  for(size_t u=0;u<count;u++)for(size_t j=0;j<units[u]->nvisibility;j++){
    const CirVisibility *v=&units[u]->visibility[j];const Name *def=lookup(ns,u,v->name);
    /* An unused visibility declaration produces NO symbol in its native object.
     * Moving it next to a different TU's definition would hide that definition
     * even if its own consumers never referenced it. Require a matching
     * annotation on the resolved definition or avoid the combined link. */
    if(!def&&v->visibility!=FE_VIS_DEFAULT){
      Name key={.name=v->name};Name *kp=&key;
      Name **other=bsearch(&kp,public,npublic,sizeof *public,publiccmp);
      const CirVisibility *dv=other?cir_symbol_visibility(units[(*other)->owner],v->name):NULL;
      if(!dv||dv->visibility!=v->visibility){
        why="declaration-only ELF visibility requires native object resolution";goto done;
      }
    }
    if(def&&def->local)continue;
    for(size_t p=0;p<u;p++){
      const Name *pd=lookup(ns,p,v->name);
      const CirVisibility *pv=cir_symbol_visibility(units[p],v->name);
      if((!pd||!pd->local)&&pv&&pv->visibility!=v->visibility){
        why="conflicting ELF visibility requires native object resolution";goto done;
      }
    }
  }
  for(size_t j=0;j<ns.n;j++)if(ns.a[j].local){
    char label[80];int k=snprintf(label,sizeof label,PRIVATE_PREFIX "%zu.%zu",ns.a[j].owner,j);
    ns.a[j].fresh=fe_copy(label,(size_t)k);
  }
  CirModule m=*units[0];
  m.fns=array(nf,sizeof *m.fns);m.len=0;m.cap=nf;
  m.data=NULL;m.ndata=m.datacap=0;m.links=NULL;m.nlinks=m.linkcap=0;
  m.visibility=NULL;m.nvisibility=m.visibilitycap=0;m.file_asm=(Strs){0};
  size_t *owners=array(nf,sizeof *owners);
  for(size_t u=0;u<count;u++){
    const CirModule *src=units[u];
    for(size_t j=0;j<src->len;j++){
      const CirFn *old=src->fns[j];CirFn *f=copy(old,1,sizeof *f);
      Name *nm=lookup(ns,u,old->name);nm->fn=f;if(nm->local)f->name=nm->fresh;
      f->blocks=copy(old->blocks,old->len,sizeof *f->blocks);f->cap=f->len;
      for(size_t b=0;b<f->len;b++){
        CirBlock *bl=&f->blocks[b];bl->inst=copy(bl->inst,bl->len,sizeof *bl->inst);bl->cap=bl->len;
        for(size_t k=0;k<bl->len;k++){
          CirInst *i=&bl->inst[k];if(cir_symbol(i))i->sym=renamed(ns,u,i->sym);
        }
      }
      owners[m.len]=u;m.fns[m.len++]=f;
    }
    for(size_t j=0;j<src->ndata;j++){
      CirData d=src->data[j];d.name=renamed(ns,u,d.name);
      CirReloc *r=copy(d.relocs,d.nrelocs,sizeof *r);d.relocs=r;
      for(size_t k=0;k<d.nrelocs;k++){
        r[k].symbol=renamed(ns,u,r[k].symbol);r[k].subtract=renamed(ns,u,r[k].subtract);
      }
      cir_add_data(&m,d);
    }
    for(size_t j=0;j<src->nlinks;j++){
      CirLink l=src->links[j];l.name=renamed(ns,u,l.name);l.target=renamed(ns,u,l.target);cir_add_link(&m,l);
    }
    for(size_t j=0;j<src->nvisibility;j++){
      CirVisibility v=src->visibility[j];v.name=renamed(ns,u,v.name);cir_add_visibility(&m,v,(SrcLoc){0});
    }
  }
  size_t total=0;
  if(prevails&&m.inline_small&&m.lto)for(size_t n=0;n<m.len;n++){
    CirFn *f=m.fns[n];unsigned imports=0;
    if(f->gnu_setjmp||f->ms_abi||f->noipa)continue;
    for(size_t j=0;j<f->len&&imports<MAX_IMPORTS;j++){
      CirBlock *b=&f->blocks[j];
      for(size_t k=0;k<b->len&&imports<MAX_IMPORTS;k++){
        CirInst *i=&b->inst[k];
        if(i->op!=CIR_CALL||!i->sym||i->call_flags!=CIR_CALL_LTO_CANDIDATE)continue;
        Name key={.name=i->sym};Name *kp=&key;Name **found=bsearch(&kp,public,npublic,sizeof *public,publiccmp);
        if(!found||!application_symbol(i->sym)||(*found)->owner==owners[n]||!importable((*found)->fn,i)||!prevails(i->sym,ctx))continue;
        size_t used=inline_one(f,b,k,(*found)->fn);
        if(used){k+=used-1;imports++;total++;}
      }
    }
  }
  free(owners);cir_verify(&m);*out=m;if(inlined)*inlined=total;
done:
  free(ns.a);free(public);return why;
}
