#define _GNU_SOURCE
#include "cir.h"
#include "../lto_protocol.h"
#include "air/sort.h"
#include <stdlib.h>

/* Private summaries for one source-to-executable driver invocation. This is
 * deliberately not general CIR serialization, nor an object-file format. */
static const unsigned char magic[] = AIR_C23_LTO_MAGIC, thin_magic[] = AIR_C23_THIN_MAGIC;
enum { LTO_STEPS=AIR_C23_LTO_STEPS, LTO_ARGS=4, LTO_NAME=AIR_C23_LTO_NAME, LTO_RAW_IDS=128,
       LTO_DEFS=AIR_C23_LTO_DEFS, LTO_RECIPES=AIR_C23_LTO_RECIPES, LTO_FILE=AIR_C23_LTO_FILE };
enum { LTO_I32=1, LTO_U32, LTO_I64, LTO_U64, LTO_AGG=7 };
typedef struct { uint8_t op, type, a, b; uint64_t imm; } Step;
typedef struct { uint16_t sig; uint8_t nsteps, result; Step steps[LTO_STEPS]; } Recipe;
typedef struct { const char *name; Recipe *recipe; } Definition;
typedef struct { Definition *data; size_t len, cap; } Definitions;
typedef struct { const unsigned char *p, *end; const char *path; } Reader;

static unsigned c_int_code(const Type *t) {
  /* One coarse aggregate code: Full LTO compares exact CIR types before
   * importing, and Thin LTO declines aggregate signatures below. */
  if(t&&(t->kind==TY_STRUCT||t->kind==TY_UNION))return LTO_AGG;
  /* Pointers share the AIR 64-bit word class, so calls that pass or return
   * them can use the same summary signature as u64. */
  if(t&&t->kind==TY_PTR&&t->size==8&&t->align==8&&!t->is_atomic&&!t->is_volatile&&
     !t->address_space)return LTO_U64;
  if(!t||t->kind!=TY_INT||t->rank<3||t->rank>5||t->is_atomic||t->is_volatile||
     t->address_space||t->bits!=(t->rank==3?32u:64u)||t->size!=t->bits/8||t->align!=t->size)return 0;
  return 1+2*(t->rank-3)+t->uns;
}
unsigned cir_lto_signature(const Type *ft) {
  if(!ft||ft->kind!=TY_FN||!ft->prototype||ft->old_style||ft->vararg||ft->ms_abi)return 0;
  unsigned sig=c_int_code(ft->base),n=0;
  if(!sig)return 0;
  for(const Var *v=ft->params;v;v=v->next){
    unsigned code=c_int_code(v->type);
    if(!code||++n>LTO_ARGS)return 0;
    sig|=code<<(3*n);
  }
  return sig;
}
static unsigned sig_type(unsigned sig,unsigned n) {
  unsigned code=(sig>>(3*n))&7;
  if(code==LTO_AGG)return LTO_AGG;
  return code>2 ? 3+((code-1)&1) : code;
}
static unsigned sig_params(unsigned sig) {
  unsigned n=0;
  for(sig>>=3;sig;sig>>=3)++n;
  return n;
}
static unsigned cir_code(CirType t) {
  if(t.kind==CIR_AGG)return LTO_AGG;
  /* A pointer is an AIR word; the signature model treats it as u64. */
  if(t.kind==CIR_PTR&&!t.flags&&!t.abi&&t.bits==64&&t.size==8&&t.align==8)return LTO_U64;
  if(t.kind!=CIR_INT||(t.flags&~CIR_UNSIGNED)||t.abi||
     (t.bits!=32&&t.bits!=64)||t.size!=t.bits/8||t.align!=t.size)return 0;
  return (t.bits==32?LTO_I32:LTO_I64)+!!(t.flags&CIR_UNSIGNED);
}
unsigned cir_lto_word_signature(CirType ret,const CirType *args,size_t nargs) {
  unsigned sig=cir_code(ret);
  if(!sig)return 0;
  for(size_t n=0;n<nargs;n++){
    unsigned code=args?cir_code(args[n]):0;
    if(!code||n>=4)return 0;
    sig|=code<<(3*(n+1));
  }
  return sig;
}

static CirType code_type(unsigned code) {
  if(code==LTO_AGG)return (CirType){.kind=CIR_AGG,.bits=64,.size=8,.align=8};
  unsigned size=code<=LTO_U32?4:8;
  return (CirType){.kind=CIR_INT,.flags=(code&1)?0:CIR_UNSIGNED,.bits=size*8,.size=size,.align=size};
}
static size_t symbol_length(const char *s) {
  size_t n=strlen(s);
  if(!n||n>LTO_NAME)return 0;
  for(size_t i=0;i<n;++i){
    unsigned char c=(unsigned char)s[i];
    if(c!='_'&&!(c>='a'&&c<='z')&&!(c>='A'&&c<='Z')&&!(i&&c>='0'&&c<='9'))return 0;
  }
  return n;
}
static bool default_visibility(const CirModule *m,const char *name) {
  const CirVisibility *v=cir_symbol_visibility(m,name);
  return !v||v->visibility==FE_VIS_DEFAULT;
}
static bool linker_name(const char *s) {
  static const char *const names[]={
    "_start","_init","_fini","_DYNAMIC","_GLOBAL_OFFSET_TABLE_",
    "__ehdr_start","__executable_start","__bss_start","__data_start","data_start",
    "__etext","_etext","etext","_edata","edata","_end","end",
    "__preinit_array_start","__preinit_array_end","__init_array_start","__init_array_end",
    "__fini_array_start","__fini_array_end","__rela_iplt_start","__rela_iplt_end",
    "__rel_iplt_start","__rel_iplt_end","__GNU_EH_FRAME_HDR",
    "__dso_handle","__TMC_END__","__FRAME_END__",NULL
  };
  if(!strncmp(s,"__start_",8)||!strncmp(s,"__stop_",7))return true;
  for(size_t j=0;names[j];++j)if(!strcmp(s,names[j]))return true;
  return false;
}
static unsigned arity(unsigned op) {
  switch(op){
  case CIR_CONST:return 0;
  case CIR_CAST:case CIR_NEG:case CIR_BNOT:return 1;
  case CIR_ADD:case CIR_SUB:case CIR_MUL:case CIR_AND:case CIR_OR:case CIR_XOR:return 2;
  default:return 3;
  }
}
static bool valid_step(const Step *s,const uint8_t *types,unsigned used) {
  unsigned n=arity(s->op);
  if(n>2||!s->type||s->type>LTO_AGG)return false;
  if(n==0)return !s->a&&!s->b;
  if(!s->a||s->a>used||s->imm)return false;
  if(n==1)return !s->b&&(s->op==CIR_CAST||types[s->a]==s->type);
  return s->b&&s->b<=used&&types[s->a]==s->type&&types[s->b]==s->type;
}

/* Accept only a straight-line integer expression. Any memory is a CIR
 * local touched only by matching scalar loads and stores, never observable
 * by the caller. Resolve these private homes in the recipe, not at link. */
static Recipe summarize(const CirFn *f) {
  if(!f->lto_sig||f->len!=1||f->next_id>LTO_RAW_IDS||f->blocks[0].len>LTO_RAW_IDS)return (Recipe){0};
  Recipe r={.sig=f->lto_sig};
  unsigned used=sig_params(r.sig);
  if(used!=f->nparams||sig_type(r.sig,0)!=cir_code(f->result))return (Recipe){0};
  uint8_t types[LTO_ARGS+LTO_STEPS+1]={0}, ids[LTO_RAW_IDS]={0};
  uint8_t homes[LTO_RAW_IDS]={0}, home_size[LTO_RAW_IDS]={0};
  for(unsigned n=1;n<=used;++n){
    types[n]=sig_type(r.sig,n);
    if(types[n]!=cir_code(f->params[n-1]))return (Recipe){0};
  }
  const CirBlock *b=&f->blocks[0];
  for(size_t j=0;j<b->len;++j){
    const CirInst *i=&b->inst[j];
    if(i->id>=LTO_RAW_IDS||i->a>=LTO_RAW_IDS||i->b>=LTO_RAW_IDS)return (Recipe){0};
    unsigned type=cir_code(i->type),a=ids[i->a],v=ids[i->b];
    switch(i->op){
    case CIR_PARAM:
      if(!type||!i->id||i->imm>=f->nparams||types[i->imm+1]!=type)return (Recipe){0};
      ids[i->id]=(uint8_t)(i->imm+1);break;
    case CIR_LOCAL:
      if(!i->id||(i->imm!=4&&i->imm!=8)||i->hi!=i->imm)return (Recipe){0};
      home_size[i->id]=(uint8_t)i->imm;break;
    case CIR_STORE:
      if(!type||!v||types[v]!=type||home_size[i->a]!=i->type.size)return (Recipe){0};
      homes[i->a]=(uint8_t)v;break;
    case CIR_LOAD:
      if(!i->id||!type||!homes[i->a]||types[homes[i->a]]!=type||
         home_size[i->a]!=i->type.size)return (Recipe){0};
      ids[i->id]=homes[i->a];break;
    case CIR_RETURN:
      if(!a||types[a]!=sig_type(r.sig,0)||j+1!=b->len)return (Recipe){0};
      r.result=(uint8_t)a;return r;
    default:{
      Step s={.op=i->op,.type=(uint8_t)type,.a=(uint8_t)a,.b=(uint8_t)v,
              .imm=i->op==CIR_CONST?i->imm:0};
      if(!i->id||r.nsteps==LTO_STEPS||!valid_step(&s,types,used))return (Recipe){0};
      r.steps[r.nsteps++]=s;types[++used]=s.type;ids[i->id]=(uint8_t)used;break;
    }
    }
  }
  return (Recipe){0};
}

static void check_scope(const CirModule *m) {
  if(m->nlinks)fe_error((SrcLoc){0},"AIR LTO does not support weak declarations or aliases");
  if(m->file_asm.len)fe_error((SrcLoc){0},"AIR LTO does not support file-scope assembly");
  /* User-selected sections can change which definition survives the ELF
   * link (notably .gnu.linkonce.*), including when symbol names differ. */
  for(size_t i=0;i<m->ndata;++i){
    const CirData *d=&m->data[i];
    if(d->weak)fe_error((SrcLoc){0},"AIR LTO does not support weak definitions: %s",d->name);
    if(d->section)fe_error((SrcLoc){0},"AIR LTO does not support explicit data sections: %s",d->name);
  }
  for(size_t i=0;i<m->len;++i){
    const CirFn *f=m->fns[i];
    if(f->weak)fe_error(f->loc,"AIR LTO does not support weak definitions: %s",f->name);
    if(f->section)fe_error(f->loc,"AIR LTO does not support explicit function sections: %s",f->name);
    if(f->ms_abi||f->x64_isa)fe_error(f->loc,"AIR LTO supports only the base x86-64 SysV target");
    for(size_t b=0;b<f->len;++b)for(size_t j=0;j<f->blocks[b].len;++j)
      if(cir_opaque_memory_barrier(&f->blocks[b].inst[j]))
        fe_error(f->blocks[b].inst[j].loc,"AIR LTO does not support inline assembly");
  }
}
static size_t record(FILE *out,const char *name,size_t n,const Recipe *r) {
  fputc((int)n,out);fwrite(name,1,n,out);
  unsigned sig=r?r->sig:0;
  fputc(sig&255,out);fputc(sig>>8,out);
  if(!sig)return 3+n;
  fputc(r->nsteps,out);fputc(r->result,out);
  for(unsigned j=0;j<r->nsteps;++j){
    const Step *s=&r->steps[j];
    fputc(s->op,out);fputc(s->type,out);fputc(s->a,out);fputc(s->b,out);
    for(unsigned b=0;b<8;++b)fputc((int)((s->imm>>(8*b))&255),out);
  }
  return 5+n+12u*r->nsteps;
}
static size_t export_defs(FILE *out,const CirModule *m,bool thin) {
  check_scope(m);
  fwrite(thin?thin_magic:magic,1,sizeof magic,out);
  size_t defs=0,recipes=0,bytes=sizeof magic+1;
  for(size_t j=0;j<m->ndata;++j){
    const CirData *d=&m->data[j];
    if(d->internal)continue;
    size_t n=symbol_length(d->name);
    if(!n)continue; /* Exotic symbol names are never eligible call targets. */
    if(++defs>LTO_DEFS)fe_error((SrcLoc){0},"AIR LTO summary has too many definitions");
    bytes+=record(out,d->name,n,NULL);
  }
  for(size_t j=0;j<m->len;++j){
    const CirFn *f=m->fns[j];
    if(f->internal)continue;
    size_t n=symbol_length(f->name);
    if(!n)continue;
    Recipe r=default_visibility(m,f->name)&&!linker_name(f->name)?summarize(f):(Recipe){0};
    if(++defs>LTO_DEFS||(r.sig&&++recipes>LTO_RECIPES))
      fe_error(f->loc,"AIR LTO summary has too many definitions or recipes");
    bytes+=record(out,f->name,n,&r);
  }
  fputc(0,out);
  return ferror(out)?0:bytes;
}

int cir_lto_export(FILE *out,const CirModule *m) {
  return export_defs(out,m,false)!=0;
}

static int compare_names(const void *a,const void *b) {
  return strcmp(*(const char *const *)a,*(const char *const *)b);
}
/* The hash table already deduplicated these symbols, so names are unique. */
static inline int lto_name_less(const char *a,const char *b){return compare_names(&a,&b)<0;}
AIR_DEFINE_SORT(lto_name_sort,const char *,lto_name_less)
int cir_thin_export(FILE *out,const CirModule *m) {
  size_t bytes=export_defs(out,m,true)+1;
  if(bytes==1)return 0;
  /* Record edges by symbol, not call-site count. Repeated calls to one symbol
   * cost a single slot; sort once to give the same projection in every order. */
  enum { SLOTS=2*AIR_C23_THIN_REFS };
  const char **slots=NULL,**names=NULL;
  size_t count=0;
  for(size_t j=0;j<m->len;++j){
    const CirFn *f=m->fns[j];
    if(f->noipa)continue;
    for(size_t k=0;k<f->len;++k)for(size_t h=0;h<f->blocks[k].len;++h){
      const CirInst *i=&f->blocks[k].inst[h];
      if(i->op!=CIR_CALL||i->call_flags!=CIR_CALL_LTO_CANDIDATE||!i->sym||
         !default_visibility(m,i->sym)||linker_name(i->sym)||!symbol_length(i->sym))continue;
      if(!slots){slots=fe_alloc(SLOTS*sizeof(*slots));names=fe_alloc(AIR_C23_THIN_REFS*sizeof(*names));}
      uint32_t hash=2166136261u;
      for(const unsigned char *p=(const unsigned char *)i->sym;*p;++p)hash=(hash^*p)*16777619u;
      size_t pos=hash&(SLOTS-1);
      while(slots[pos]&&strcmp(slots[pos],i->sym))pos=(pos+1)&(SLOTS-1);
      if(slots[pos])continue;
      if(count==AIR_C23_THIN_REFS)fe_error(f->loc,"AIR ThinLTO summary has too many referenced symbols");
      slots[pos]=names[count++]=i->sym;
    }
  }
  if(count>1)lto_name_sort(names,count);
  for(size_t j=0;j<count;++j){
    size_t n=strlen(names[j]);bytes+=n+1;
    if(bytes>LTO_FILE)fe_error((SrcLoc){0},"AIR ThinLTO summary exceeds the file limit");
    fputc((int)n,out);fwrite(names[j],1,n,out);
  }
  fputc(0,out);free(names);free(slots);
  return !ferror(out);
}

static _Noreturn void invalid(const char *path) {
  fe_error((SrcLoc){0},"invalid AIR LTO summary: %s",path);
}
static unsigned char *load(const char *path,size_t *len) {
  FILE *f=fopen(path,"rb");
  if(!f)fe_error((SrcLoc){0},"cannot open AIR LTO summary: %s",path);
  if(fseek(f,0,SEEK_END))invalid(path);
  long bytes=ftell(f);
  if(bytes<0||(unsigned long)bytes>LTO_FILE||fseek(f,0,SEEK_SET))invalid(path);
  *len=(size_t)bytes;
  unsigned char *buf=fe_alloc(*len+1);
  if(fread(buf,1,*len,f)!=*len||fgetc(f)!=EOF||ferror(f)||fclose(f))invalid(path);
  return buf;
}
static unsigned byte(Reader *r) {
  if(r->p==r->end)invalid(r->path);
  return *r->p++;
}
static void add(Definitions *defs,Definition d) {
  if(defs->len==defs->cap){
    size_t cap=defs->cap?defs->cap*2:32;
    void *p=realloc(defs->data,cap*sizeof *defs->data);
    if(!p)fe_error((SrcLoc){0},"cannot allocate AIR LTO definitions");
    defs->data=p;defs->cap=cap;
  }
  defs->data[defs->len++]=d;
}
static void read_summary(Definitions *defs,const char *path,const unsigned char *buf,size_t len) {
  bool thin=len>=sizeof thin_magic&&!memcmp(buf,thin_magic,sizeof thin_magic);
  if(!thin&&(len<sizeof magic||memcmp(buf,magic,sizeof magic)))invalid(path);
  Reader r={buf+sizeof magic,buf+len,path};
  size_t names=0,recipes=0;
  for(unsigned n;(n=byte(&r));){
    if(n>LTO_NAME||(size_t)(r.end-r.p)<n||++names>LTO_DEFS)invalid(path);
    const char *name=fe_copy((const char *)r.p,n);r.p+=n;
    if(symbol_length(name)!=n)invalid(path);
    unsigned sig=byte(&r);sig|=byte(&r)<<8;
    Recipe *p=NULL;
    if(sig){
      if(++recipes>LTO_RECIPES||linker_name(name)||!((sig&7)>0&&(sig&7)<7)||
         sig>>(3*(LTO_ARGS+1)))invalid(path);
      p=fe_alloc(sizeof(*p));p->sig=(uint16_t)sig;
      p->nsteps=(uint8_t)byte(&r);p->result=(uint8_t)byte(&r);
      unsigned used=sig_params(sig);
      uint8_t types[LTO_ARGS+LTO_STEPS+1]={0};
      if(p->nsteps>LTO_STEPS||!p->result||p->result>used+p->nsteps)invalid(path);
      for(unsigned j=1;j<=used;++j){
        unsigned code=(sig>>(3*j))&7;
        if(!code||code==7)invalid(path);
        types[j]=(uint8_t)sig_type(sig,j);
      }
      for(unsigned j=0;j<p->nsteps;++j){
        Step s={0};
        s.op=(uint8_t)byte(&r);s.type=(uint8_t)byte(&r);
        s.a=(uint8_t)byte(&r);s.b=(uint8_t)byte(&r);
        for(unsigned b=0;b<8;++b)s.imm|=(uint64_t)byte(&r)<<(8*b);
        if(!valid_step(&s,types,used))invalid(path);
        p->steps[j]=s;types[++used]=s.type;
      }
      if(types[p->result]!=sig_type(sig,0))invalid(path);
    }
    add(defs,(Definition){name,p});
  }
  if(thin){
    char prev[LTO_NAME+1]={0},name[LTO_NAME+1];
    size_t refs=0;
    for(unsigned n;(n=byte(&r));){
      if(n>LTO_NAME||(size_t)(r.end-r.p)<n||++refs>AIR_C23_THIN_REFS)invalid(path);
      memcpy(name,r.p,n);name[n]=0;r.p+=n;
      if(symbol_length(name)!=n||strcmp(prev,name)>=0||linker_name(name))invalid(path);
      memcpy(prev,name,n+1);
    }
  }
  if(r.p!=r.end)invalid(path);
}
static int compare_defs(const void *a,const void *b) {
  return strcmp(((const Definition *)a)->name,((const Definition *)b)->name);
}
/* Duplicate names are rejected right after this sort, before bsearch. */
static inline int lto_def_less(Definition a,Definition b){return strcmp(a.name,b.name)<0;}
AIR_DEFINE_SORT(lto_def_sort,Definition,lto_def_less)
static const Recipe *candidate(const CirModule *m,const Definitions *defs,const CirInst *i) {
  if(i->op!=CIR_CALL||!i->sym||i->call_flags!=CIR_CALL_LTO_CANDIDATE)return NULL;
  Definition key={.name=i->sym};
  const Definition *d=defs->len?bsearch(&key,defs->data,defs->len,sizeof *defs->data,compare_defs):NULL;
  /* Removing the last relocation could otherwise drop this TU's .hidden,
   * .internal, or .protected directive and change the final ELF symbol. */
  if(!d||!d->recipe||!default_visibility(m,i->sym))return NULL;
  const Recipe *r=d->recipe;
  unsigned sig=i->subop|((unsigned)i->lto_sig_hi<<8);
  for(unsigned q=0;q<=sig_params(sig);q++)
    if(sig_type(sig,q)==LTO_AGG)return NULL; /* exact aggregate ABI is Full-only */
  if(sig!=r->sig||cir_code(i->type)!=sig_type(sig,0)||cir_nargs(i)!=sig_params(sig))
    fe_error(i->loc,"AIR LTO incompatible declaration for '%s'",i->sym);
  const CirType *at=cir_arg_types(i);
  for(unsigned n=0;n<cir_nargs(i);++n)
    if(!at||cir_code(at[n])!=sig_type(sig,n+1))
      fe_error(i->loc,"AIR LTO incompatible arguments for '%s'",i->sym);
  return r;
}
static void expand_recipe(CirFn *f,CirInst **out,const CirInst *call,const Recipe *r) {
  CirId ids[LTO_ARGS+LTO_STEPS+1]={0};
  unsigned used=sig_params(r->sig);
  for(unsigned j=1;j<=used;++j)ids[j]=cir_arg(call,j-1);
  for(unsigned j=0;j<r->nsteps;++j){
    const Step *s=&r->steps[j];
    if(f->next_id==UINT32_MAX)fe_error(call->loc,"AIR LTO exceeds CIR value limit");
    CirId id=f->next_id++;
    *(*out)++=(CirInst){.id=id,.loc=call->loc,.type=code_type(s->type),
      .op=s->op,.a=ids[s->a],.b=ids[s->b],.imm=s->imm};
    ids[++used]=id;
  }
  /* Keep the caller's existing use-def IDs, including uses in later blocks. */
  *(*out)++=(CirInst){.id=call->id,.loc=call->loc,.type=call->type,
                       .op=CIR_CAST,.a=ids[r->result]};
}
static void optimize(CirModule *m,const Definitions *defs) {
  for(size_t j=0;j<m->len;++j){
    CirFn *f=m->fns[j];
    if(f->noipa)continue;
    unsigned sites=128,budget=512;
    for(size_t k=0;k<f->len&&sites;++k){
      CirBlock *b=&f->blocks[k];
      unsigned added=0,count=0;
      for(size_t n=0;n<b->len&&count<sites;++n){
        const Recipe *r=candidate(m,defs,&b->inst[n]);
        if(r&&r->nsteps<=budget-added){added+=r->nsteps;++count;}
      }
      if(!count)continue;
      if(b->len>SIZE_MAX/sizeof(CirInst)-added)fe_error(f->loc,"AIR LTO exceeds CIR block limit");
      CirInst *expanded=fe_alloc((b->len+added)*sizeof(*expanded)),*out=expanded;
      for(size_t n=0;n<b->len;++n){
        const CirInst *i=&b->inst[n];
        const Recipe *r=sites?candidate(m,defs,i):NULL;
        if(r&&r->nsteps<=budget){
          expand_recipe(f,&out,i,r);--sites;budget-=r->nsteps;
        }else *out++=*i;
      }
      free(b->inst);b->inst=expanded;b->cap=b->len=(size_t)(out-expanded);
    }
  }
}
void cir_lto_import(CirModule *m,const char *own,const Strs *peers) {
  if(!peers->len||peers->len>=AIR_C23_LTO_MAX_UNITS)
    fe_error((SrcLoc){0},"invalid AIR LTO peer count");
  size_t original_len,self_len=0;
  unsigned char *original=load(own,&original_len);
  char *self=NULL;
  FILE *mem=open_memstream(&self,&self_len);
  if(!mem)fe_error((SrcLoc){0},"cannot regenerate AIR LTO summary");
  int exported=original_len>=sizeof thin_magic&&!memcmp(original,thin_magic,sizeof thin_magic)
                 ?cir_thin_export(mem,m):cir_lto_export(mem,m);
  if(!exported||ferror(mem)||fclose(mem))fe_error((SrcLoc){0},"cannot finish AIR LTO summary");
  if(self_len!=original_len||memcmp(self,original,self_len))
    fe_error((SrcLoc){0},"AIR LTO summary changed between compilation passes: %s",own);
  Definitions defs={0};
  read_summary(&defs,own,original,original_len);
  free(original);free(self);
  /* Record own definitions for duplicate checks, but never import them. */
  for(size_t i=0;i<defs.len;++i){free(defs.data[i].recipe);defs.data[i].recipe=NULL;}
  for(size_t j=0;j<peers->len;++j){
    const char *path=peers->data[j];
    size_t len;unsigned char *buf=load(path,&len);
    read_summary(&defs,path,buf,len);free(buf);
  }
  if(defs.len>1)lto_def_sort(defs.data,defs.len);
  for(size_t j=1;j<defs.len;++j)if(!strcmp(defs.data[j-1].name,defs.data[j].name))
    fe_error((SrcLoc){0},"AIR LTO has ambiguous participating definitions of '%s'",defs.data[j].name);
  optimize(m,&defs);
  for(size_t i=0;i<defs.len;++i){free((char *)defs.data[i].name);free(defs.data[i].recipe);}
  free(defs.data);
}
