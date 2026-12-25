#include "cir_llvm.h"
#include "air/sort.h"
#include <inttypes.h>
#include <stdlib.h>
#include <string.h>

/* CIR objects are erased, byte-exact SysV storage, not LLVM source-language
 * types. Keep their size and alignment and don't invent TBAA, unnamed_addr,
 * dso_local, or COMDAT. A packed struct leaves each address relocation at
 * the original offset, even in a packed/unaligned C aggregate. */
static bool data_name(const char *name) {
  if(!name||!*name||!strncmp(name,"llvm.",5))return false;
  for(const unsigned char *p=(const unsigned char *)name;*p;++p)
    if(*p<32||*p>126)return false;
  return true;
}
typedef struct {const char *name;const CirData *definition;bool referenced;} DataSymbol;

static int name_order(const void *p,const void *q) {
  return strcmp(((const DataSymbol *)p)->name,((const DataSymbol *)q)->name);
}
/* Duplicate names are merged below (and double definitions rejected), so a
 * stable tie order does not change the index contents. */
static inline int data_symbol_less(DataSymbol a,DataSymbol b){return strcmp(a.name,b.name)<0;}
AIR_DEFINE_SORT(data_symbol_sort,DataSymbol,data_symbol_less)
static DataSymbol *find_data(DataSymbol *symbols,size_t count,const char *name) {
  if(!name||!count)return NULL;
  DataSymbol key={.name=name};
  return bsearch(&key,symbols,count,sizeof(*symbols),name_order);
}
static const char *build_index(const CirModule *m,DataSymbol **symbols,size_t *count) {
  if(m->ndata>SIZE_MAX-m->llvm_external_objects.len)return "too many AIR LLVM data symbols";
  size_t n=m->ndata+m->llvm_external_objects.len;
  if(!n)return NULL;
  if(n>SIZE_MAX/sizeof(**symbols))return "too many AIR LLVM data symbols";
  DataSymbol *s=malloc(n*sizeof(*s));
  if(!s)return "cannot allocate AIR LLVM data symbol index";
  *symbols=s;
  for(size_t j=0;j<m->ndata;++j){
    const CirData *d=&m->data[j];
    if(!data_name(d->name))return "AIR LLVM IR does not support this data symbol name";
    s[j]=(DataSymbol){.name=d->name,.definition=d};
  }
  for(size_t j=0;j<m->llvm_external_objects.len;++j){
    const char *name=m->llvm_external_objects.data[j];
    if(!name)return "invalid AIR LLVM external data declaration";
    s[m->ndata+j]=(DataSymbol){.name=name};
  }
  if(n>1)data_symbol_sort(s,n);
  for(size_t j=0;j<n;++j){
    if(*count&&!name_order(s+*count-1,s+j)){
      DataSymbol *prev=&s[*count-1];
      if(prev->definition&&s[j].definition)return "AIR LLVM IR has duplicate data symbols";
      if(s[j].definition)prev->definition=s[j].definition;
    }else s[(*count)++]=s[j];
  }
  return NULL;
}
static const char *data_visibility(const CirModule *m,const char *name) {
  const CirVisibility *v=cir_symbol_visibility(m,name);
  if(!v)return "";
  switch(v->visibility){
  case FE_VIS_DEFAULT:case FE_VIS_NONE:return "";
  case FE_VIS_HIDDEN:return "hidden ";
  case FE_VIS_PROTECTED:return "protected ";
  default:return NULL; /* LLVM has no ELF STV_INTERNAL spelling. */
  }
}
static bool known_target(const CirModule *m,DataSymbol *symbols,size_t n,const char *name) {
  if(!data_name(name))return false;
  DataSymbol *d=find_data(symbols,n,name);
  if(!d)return cir_llvm_function_name(m,name);
  if(!data_visibility(m,name))return false;
  d->referenced=true;
  return true;
}
static const char *check_globals(const CirModule *m,DataSymbol *symbols,size_t n,CirLLVMResolveLabel label,void *ctx) {
  if(m->nlinks)return "AIR LLVM IR does not support ELF aliases or weak undefined symbols";
  if(m->file_asm.len)return "AIR LLVM IR does not support file-scope assembly";
  for(size_t j=0;j<m->ndata;++j){
    const CirData *d=&m->data[j];
    if(!d->align||d->align>(1u<<20)||(d->align&(d->align-1)))
      return "AIR LLVM IR does not support this data alignment";
    if(d->tls)return "AIR LLVM IR does not support ELF thread-local data";
    if(d->section||d->retain)return "AIR LLVM IR does not support explicit data sections or retained data";
    const char *vis=data_visibility(m,d->name);
    if(!vis||(d->internal&&(*vis||d->weak)))
      return "AIR LLVM IR does not support this data symbol visibility or linkage";
  }
  for(size_t j=0;j<m->ndata;++j){
    const CirData *d=&m->data[j];
    size_t cursor=0;
    for(size_t k=0;k<d->nrelocs;++k){
      const CirReloc *r=&d->relocs[k];
      if(r->width!=8||r->subtract||!data_name(r->symbol))
        return "AIR LLVM IR requires full-width single-symbol data relocations";
      if(r->offset<cursor||r->offset>d->size||r->width>d->size-r->offset)
        return "invalid AIR LLVM IR data relocation range";
      char fn[192];unsigned block;
      if(label&&label(ctx,r->symbol,fn,sizeof fn,&block)){
        if(r->addend)return "unsupported nonzero source label relocation addend";
      }else if(!known_target(m,symbols,n,r->symbol))
        return "AIR LLVM IR cannot classify an external data relocation target";
      cursor=r->offset+r->width;
    }
  }
  for(size_t j=0;j<m->len;++j){
    const CirFn *f=m->fns[j];
    if(find_data(symbols,n,f->name))return "AIR LLVM IR has conflicting data and function symbols";
    for(size_t k=0;k<f->len;++k)for(size_t h=0;h<f->blocks[k].len;++h){
      const CirInst *i=&f->blocks[k].inst[h];
      if(i->op==CIR_TLS_ADDR)return "AIR LLVM IR does not support ELF TLS addresses";
      if(i->op==CIR_SYMBOL&&!known_target(m,symbols,n,i->sym))
        return "AIR LLVM IR cannot classify an external symbol address";
      if(i->op==CIR_CALL&&find_data(symbols,n,i->sym))
        return "AIR LLVM IR has conflicting data and function symbols";
    }
  }
  return NULL;
}

static void byte_type(FILE *out,size_t n) { fprintf(out,"[%zu x i8]",n); }
static void byte_init(FILE *out,const unsigned char *bytes,size_t n) {
  bool zero=true;
  for(size_t i=0;bytes&&i<n;++i)if(bytes[i]){zero=false;break;}
  if(zero){fputs("zeroinitializer",out);return;}
  fputs("c\"",out);
  for(size_t i=0;i<n;++i){
    unsigned b=bytes[i];
    if(b>=32&&b<127&&b!='"'&&b!='\\')fputc((int)b,out);
    else fprintf(out,"\\%02X",b);
  }
  fputc('"',out);
}
static void field(FILE *out,size_t *count) { if((*count)++)fputs(", ",out); }
static void byte_field(FILE *out,size_t *count,const unsigned char *p,size_t a,size_t b,bool init) {
  if(b==a)return;
  field(out,count);byte_type(out,b-a);
  if(init){fputc(' ',out);byte_init(out,p?p+a:NULL,b-a);}
}
static void packed(FILE *out,const CirData *d,bool init,CirLLVMResolveLabel label,void *ctx) {
  size_t cursor=0,count=0;
  fputs("<{ ",out);
  for(size_t j=0;j<d->nrelocs;++j){
    const CirReloc *r=&d->relocs[j];
    byte_field(out,&count,d->bytes,cursor,r->offset,init);
    field(out,&count);fputs("ptr",out);
    if(init){
      char fn[192];unsigned block;
      if(label&&label(ctx,r->symbol,fn,sizeof fn,&block))
        fprintf(out," blockaddress(@%s, %%b%u)",fn,block);
      else{
        if(r->addend)fputs(" getelementptr (i8, ptr ",out);
        else fputc(' ',out);
        cir_llvm_print_symbol(out,r->symbol);
        if(r->addend)fprintf(out,", i64 %" PRId64 ")",r->addend);
      }
    }
    cursor=r->offset+r->width;
  }
  byte_field(out,&count,d->bytes,cursor,d->size,init);
  fputs(" }>",out);
}
const char *cir_llvm_globals(FILE *out,const CirModule *m,CirLLVMResolveLabel label,void *ctx) {
  DataSymbol *symbols=NULL;
  size_t count=0;
  const char *why=build_index(m,&symbols,&count);
  if(!why)why=check_globals(m,symbols,count,label,ctx);
  if(why){free(symbols);return why;}
  for(size_t j=0;j<count;++j)if(!symbols[j].definition&&symbols[j].referenced){
    const char *name=symbols[j].name;
    cir_llvm_print_symbol(out,name);
    /* With opaque LLVM pointers the load/store types describe the accesses.
     * The declaration does not provide storage or assert an alignment. */
    fprintf(out," = external %sglobal i8\n",data_visibility(m,name));
  }
  free(symbols);
  for(size_t j=0;j<m->ndata;++j){
    const CirData *d=&m->data[j];
    cir_llvm_print_symbol(out,d->name);fputs(" = ",out);
    if(d->internal)fputs("internal ",out);
    else if(d->weak)fputs("weak ",out);
    fputs(data_visibility(m,d->name),out);
    fputs(d->readonly?"constant ":"global ",out);
    if(d->nrelocs){packed(out,d,false,label,ctx);fputc(' ',out);packed(out,d,true,label,ctx);}
    else{byte_type(out,d->size);fputc(' ',out);byte_init(out,d->bytes,d->size);}
    /* The SysV AMD64 ABI gives array variables of at least 16 bytes
     * 16-byte alignment. The erased LLVM storage type cannot distinguish
     * such arrays from packed structs or other naturally byte-aligned data. */
    size_t align=d->array_object&&d->size>=16&&d->align<16?16:d->align;
    fprintf(out,", align %zu\n",align);
  }
  if(m->ndata)fputc('\n',out);
  return ferror(out)?"cannot write AIR LLVM global definitions":NULL;
}
