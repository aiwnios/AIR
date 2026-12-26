#include "cir_full_lto.h"
#include "air/sort.h"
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
/* Same order as namecmp: (owner,name). Duplicates are rejected below. */
static inline int full_name_less(Name a,Name b){
  if(a.owner!=b.owner)return a.owner<b.owner;
  return strcmp(a.name,b.name)<0;
}
AIR_DEFINE_SORT(full_name_sort,Name,full_name_less)
/* Same order as publiccmp: name only. Equal names are rejected below. */
static inline int full_public_less(Name *a,Name *b){return strcmp(a->name,b->name)<0;}
AIR_DEFINE_SORT(full_public_sort,Name *,full_public_less)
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
enum { MAX_BODY=256, MAX_IMPORTS=16, MAX_BLOCKS=64, MAX_HOME=16 };
static bool importable_sig(const CirFn *from,const CirInst *site,unsigned sig){
  if(!from||from->noipa||from->has_alloca||from->gnu_setjmp||from->ms_abi||from->variadic||
     from->x64_isa||!from->len||from->len>MAX_BLOCKS||
     !from->next_id||!from->lto_sig||
     (site->call_flags&&site->call_flags!=CIR_CALL_LTO_CANDIDATE)||
     from->lto_sig!=sig||
     !eqtype(from->result,site->type)||!site->id||from->nparams!=cir_nargs(site))return false;
  const CirType *at=cir_arg_types(site);
  for(size_t n=0;n<from->nparams;n++)if(!at||!eqtype(from->params[n],at[n]))return false;
  size_t total=0,returns=0;
  for(size_t j=0;j<from->len;j++){
    if(!from->blocks[j].len)return false;
    total+=from->blocks[j].len;
  }
  if(!total||total>MAX_BODY||from->next_id>MAX_BODY+from->nparams+1)return false;
  bool seen[MAX_BODY+8]={false},home[MAX_BODY+8]={false},homeptr[MAX_BODY+8]={false};
  for(size_t j=0;j<from->len;j++){
    const CirBlock *b=&from->blocks[j];
    for(size_t n=0;n<b->len;n++){
      const CirInst *i=&b->inst[n];
      if(i->id>=from->next_id||i->a>=from->next_id||i->b>=from->next_id||
         (i->a&&!seen[i->a])||(i->b&&!seen[i->b])||(i->id&&seen[i->id]))return false;
      /* Don't export a callee stack object's identity or lifetime into the
       * caller. Address arithmetic, aggregate copies and the sret return may
       * use a home while it stays private to this region. */
      if(i->op==CIR_CALL&&i->call)
        for(unsigned z=0;z<i->call->nargs;z++)
          if(home[i->call->args[z]]||homeptr[i->call->args[z]])return false;
      bool derive=(i->op==CIR_ADD||i->op==CIR_SUB||i->op==CIR_PTRADD||i->op==CIR_CAST);
      bool from_home=false;
      for(int o=0;o<2;o++){
        unsigned v=o?i->b:i->a;
        if(!v||!(home[v]||homeptr[v]))continue;
        if(!o&&(i->op==CIR_LOAD||i->op==CIR_STORE||i->op==CIR_COPY||i->op==CIR_RETURN))continue;
        if(derive){from_home=true;continue;}
        return false;
      }
      if(i->op==CIR_STORE&&(home[i->b]||homeptr[i->b]))return false;
      if(from_home&&i->id)homeptr[i->id]=true;
      switch(i->op){
      case CIR_PARAM:
        if(j||i->imm>=from->nparams||!eqtype(i->type,from->params[i->imm]))return false;break;
      case CIR_LOCAL:if(i->imm>MAX_HOME||i->hi>MAX_HOME)return false;home[i->id]=true;break;
      case CIR_RETURN:if(!i->a||n+1!=b->len)return false;returns++;break;
      case CIR_JUMP:
        if(n+1!=b->len||!i->yes||i->yes>from->len||i->a||i->b)return false;break;
      case CIR_BRANCH:
        if(n+1!=b->len||!i->yes||i->yes>from->len||
           !i->no||i->no>from->len||!i->a||i->b)return false;break;
      case CIR_CALL:
        /* Direct calls only, with exact ABI types, no variadic/ms_abi/
         * returns-twice, and no direct self-recursion (the outer loop bounds
         * nested imports by MAX_IMPORTS). */
        if(!i->sym||i->a||i->b)return false;
        if(i->call_flags&(CIR_CALL_VARIADIC|CIR_CALL_MS_ABI|CIR_CALL_RETURNS_TWICE))return false;
        if(!strcmp(i->sym,from->name))return false;
        if(i->call){
          if(!i->call->arg_types||i->call->nargs>8)return false;
          for(unsigned z=0;z<i->call->nargs;z++)
            if(i->call->args[z]>=from->next_id||!seen[i->call->args[z]])return false;
        }
        break;
      case CIR_SYMBOL:case CIR_TLS_ADDR:case CIR_LOAD:case CIR_STORE:case CIR_COPY:
      case CIR_CONST:case CIR_FCONST:case CIR_CAST:case CIR_ADD:case CIR_SUB:case CIR_MUL:
      case CIR_DIV:case CIR_MOD:case CIR_SHL:case CIR_SHR:case CIR_AND:
      case CIR_OR:case CIR_XOR:case CIR_NEG:case CIR_BNOT:case CIR_EQ:
      case CIR_NE:case CIR_LT:case CIR_LE:case CIR_GT:case CIR_GE:case CIR_PTRADD:break;
      default:return false;
      }
      if(i->type.kind==CIR_AGG&&i->op!=CIR_PARAM&&i->op!=CIR_RETURN&&
         i->op!=CIR_CAST&&i->op!=CIR_LOAD&&i->op!=CIR_STORE&&i->op!=CIR_COPY&&
         i->op!=CIR_CALL)return false;
      if(i->id)seen[i->id]=true;
    }
  }
  /* Multiple returns go through one private return slot, so the result type
   * must be storable in a bounded caller local. */
  if(!returns)return false;
  if(returns>1&&(site->type.kind==CIR_AGG||site->type.kind==CIR_VOID||
                 !site->type.size||site->type.size>MAX_HOME))return false;
  return true;
}
static bool importable(const CirFn *from,const CirInst *site){
  return importable_sig(from,site,(unsigned)(site->subop|(site->lto_sig_hi<<8)));
}
/* Splice a whole callee CFG into the caller: the call's block keeps its prefix
 * and jumps to the copied entry, callee block targets are remapped, the single
 * return casts to the call type and jumps to a continuation block that holds
 * the caller's tail. Existing block indices never move (new blocks append). */
static size_t inline_one(CirFn *to,size_t bidx,size_t pos,const CirFn *from){
  if(!to||bidx>=to->len||pos>=to->blocks[bidx].len)return 0;
  const CirInst call=to->blocks[bidx].inst[pos];
  if(to->next_id>UINT_MAX-MAX_BODY-from->nparams)return 0;
  const size_t old_blocks=to->len,ncallee=from->len,suffix=old_blocks+ncallee;
  if(ncallee>SIZE_MAX-old_blocks-1)return 0;
  if(old_blocks+ncallee+1>to->cap){
    size_t cap=to->cap?to->cap:4;
    while(cap<old_blocks+ncallee+1){
      if(cap>SIZE_MAX/2/sizeof *to->blocks)return 0;
      cap*=2;
    }
    CirBlock *grown=realloc(to->blocks,cap*sizeof *grown);
    if(!grown)return 0;
    to->blocks=grown;to->cap=cap;
  }
  memset(to->blocks+old_blocks,0,(ncallee+1)*sizeof *to->blocks);
  to->len=old_blocks+ncallee+1;
  size_t returns=0;
  for(size_t j=0;j<ncallee;j++)for(size_t n=0;n<from->blocks[j].len;n++)
    if(from->blocks[j].inst[n].op==CIR_RETURN)returns++;
  /* Several returns need one result: each stores into a private caller
   * local and the continuation loads it into the call's ID. */
  const int slot=returns>1;
  CirId slot_id=0;
  if(slot){
    slot_id=to->next_id++;
    CirBlock *pb=&to->blocks[bidx];
    if(pos+2>pb->cap){
      size_t cap=pb->cap?pb->cap:4;
      while(cap<pos+2){
        if(cap>SIZE_MAX/2/sizeof *pb->inst)return 0;
        cap*=2;
      }
      CirInst *grown=realloc(pb->inst,cap*sizeof *grown);
      if(!grown)return 0;
      pb->inst=grown;pb->cap=cap;
    }
  }
  CirId ids[MAX_BODY+8]={0};
  /* Map callee ids to fresh caller ids; parameters become call arguments. */
  for(size_t j=0;j<ncallee;j++)for(size_t n=0;n<from->blocks[j].len;n++){
    const CirInst *i=&from->blocks[j].inst[n];
    if(i->op==CIR_PARAM){ids[i->id]=cir_arg(&call,(size_t)i->imm);continue;}
    if(i->op==CIR_RETURN)continue;
    if(i->id)ids[i->id]=to->next_id++;
  }
  CirBlock *b=&to->blocks[bidx];
  CirBlock *cont=&to->blocks[suffix];
  size_t tail=b->len-pos-1;
  cont->inst=array(tail+(slot?1:0)+(!tail&&!slot?1:0),sizeof *cont->inst);
  size_t cused=0;
  if(slot)cont->inst[cused++]=(CirInst){.op=CIR_LOAD,.id=call.id,.type=call.type,
                                        .a=slot_id,.loc=call.loc};
  if(tail)memcpy(cont->inst+cused,b->inst+pos+1,tail*sizeof *cont->inst);
  cont->len=cont->cap=cused+tail;
  if(slot){
    b->inst[pos]=(CirInst){.op=CIR_LOCAL,.id=slot_id,.type=(CirType){
      .kind=CIR_PTR,.bits=64,.size=8,.align=8},
      .imm=call.type.size,.hi=call.type.align?call.type.align:call.type.size,
      .loc=call.loc};
    b->inst[pos+1]=(CirInst){.op=CIR_JUMP,.yes=(CirId)(old_blocks+1),.loc=call.loc};
    b->len=pos+2;
  } else {
    b->inst[pos]=(CirInst){.op=CIR_JUMP,.yes=(CirId)(old_blocks+1),.loc=call.loc};
    b->len=pos+1;
  }
  for(size_t j=0;j<ncallee;j++){
    const CirBlock *src=&from->blocks[j];
    CirBlock *dst=&to->blocks[old_blocks+j];
    dst->inst=array(src->len+2,sizeof *dst->inst);
    size_t used=0;
    for(size_t n=0;n<src->len;n++){
      CirInst i=src->inst[n];
      if(i.op==CIR_PARAM)continue;
      if(i.op==CIR_RETURN){
        if(slot)
          dst->inst[used++]=(CirInst){.op=CIR_STORE,.a=slot_id,.b=ids[i.a],
                                      .type=call.type,.loc=call.loc};
        else
          dst->inst[used++]=(CirInst){.op=CIR_CAST,.id=call.id,.a=ids[i.a],
                                      .type=call.type,.loc=call.loc};
        dst->inst[used++]=(CirInst){.op=CIR_JUMP,.yes=(CirId)(suffix+1),.loc=call.loc};
        continue;
      }
      if(i.op==CIR_JUMP)i.yes=(CirId)(old_blocks+i.yes);
      else if(i.op==CIR_BRANCH){i.yes=(CirId)(old_blocks+i.yes);i.no=(CirId)(old_blocks+i.no);}
      else if(i.op==CIR_CALL&&i.call&&i.call->nargs){
        /* Source-only zero-argument descriptors have no IDs to remap. */
        CirCall *nc=cir_call_alloc(i.call->nargs,i.call->nfixed,i.call->arg_types!=NULL);
        if(!nc)return 0;
        nc->nargs=i.call->nargs;nc->nfixed=i.call->nfixed;nc->source_cold=i.call->source_cold;
        for(unsigned z=0;z<i.call->nargs;z++){
          nc->args[z]=ids[i.call->args[z]];
          if(i.call->arg_types)nc->arg_types[z]=i.call->arg_types[z];
        }
        i.call=nc;
      }
      i.a=ids[i.a];i.b=ids[i.b];if(i.id)i.id=ids[i.id];
      dst->inst[used++]=i;
    }
    dst->len=dst->cap=used;
  }
  return 1;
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
  full_name_sort(ns.a,ns.n);
  for(size_t j=0;j<ns.n;j++){
    Name *n=ns.a+j;
    if(j&&!namecmp(n-1,n)){why="duplicate definition in CIR module";goto done;}
    if(!n->local)public[npublic++]=n;
  }
  full_public_sort(public,npublic);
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
  /* Profitability gate: count call sites once so a callee that is imported
   * at exactly one site is preferred even when it is not tiny. */
  unsigned *call_count=calloc(npublic?npublic:1,sizeof *call_count);
  if(!call_count){why="cannot allocate AIR LTO call counts";goto done;}
  for(size_t n=0;n<m.len;n++){
    const CirFn *f=m.fns[n];
    for(size_t j=0;j<f->len;j++)for(size_t k=0;k<f->blocks[j].len;k++){
      const CirInst *i=&f->blocks[j].inst[k];
      if(i->op!=CIR_CALL||!i->sym)continue;
      Name key={.name=i->sym};Name *kp=&key;
      Name **found=bsearch(&kp,public,npublic,sizeof *public,publiccmp);
      if(found)call_count[found-public]++;
    }
  }
  if(prevails&&m.inline_small&&m.lto)for(size_t n=0;n<m.len;n++){
    CirFn *f=m.fns[n];unsigned imports=0;
    if(f->gnu_setjmp||f->ms_abi||f->noipa)continue;
    for(size_t j=0;j<f->len&&imports<MAX_IMPORTS;j++){
      /* inline_one appends blocks and may reallocate f->blocks, so index by
       * j/k instead of holding a CirBlock pointer across the call. */
      for(size_t k=0;k<f->blocks[j].len&&imports<MAX_IMPORTS;k++){
        CirInst *i=&f->blocks[j].inst[k];
        if(i->op!=CIR_CALL||!i->sym)continue;
        unsigned sig=(unsigned)(i->subop|(i->lto_sig_hi<<8));
        int recomputed=0;
        if(i->call_flags!=CIR_CALL_LTO_CANDIDATE){
          /* A call spliced in from another unit was intra-unit where it came
           * from, so it has no summary signature. Recompute it from the
           * call's own types and only import when the prevailing definition
           * agrees - otherwise leave the call alone. */
          if(i->call_flags||!i->call||!i->call->arg_types)continue;
          sig=cir_lto_word_signature(i->type,i->call->arg_types,i->call->nargs);
          if(!sig)continue;
          recomputed=1;
        }
        Name key={.name=i->sym};Name *kp=&key;Name **found=bsearch(&kp,public,npublic,sizeof *public,publiccmp);
        if(!found||!application_symbol(i->sym)||(*found)->owner==owners[n])continue;
        if(recomputed&&(*found)->fn->lto_sig!=sig)continue;
        if(!importable_sig((*found)->fn,i,sig)||!prevails(i->sym,ctx))continue;
        /* Inline only when the callee is small, the site is hot (block counts
         * would come from a profile; CIR has none, so this is false here), or
         * the callee has exactly one call site in this link. */
        const CirFn *callee=(*found)->fn;
        size_t callee_inst=0;
        for(size_t z=0;z<callee->len;z++)callee_inst+=callee->blocks[z].len;
        bool small=callee_inst<=32&&callee->len<=4;
        bool single=call_count[found-public]==1;
        bool hot=false; /* no CIR-level block counts */
        if(!small&&!single&&!hot)continue;
        if(inline_one(f,j,k,callee)){imports++;total++;}
      }
    }

  }
  free(call_count);
  free(owners);cir_verify(&m);*out=m;if(inlined)*inlined=total;
done:
  free(ns.a);free(public);return why;
}
