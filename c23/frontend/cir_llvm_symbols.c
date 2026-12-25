#include "cir_llvm.h"
#include "air/sort.h"
#include <stdlib.h>
#include <string.h>

/* C-source metadata for the sole CIR -> AIR LLVM module path.  LLVM
 * instructions, ABI boundary carriers and function bodies are emitted
 * by the common AIR LLVM backend, never here. */
enum { LLVM_SOURCE_ARGS=256 };
/* On ELF, .L symbols are assembler temporaries. ThinLTO may promote an
 * internal CIR symbol into a hidden cross-object definition; once promoted,
 * its spelling must not still cause the assembler to omit it. */
#define AIR_LLVM_PROMOTABLE_PREFIX ".air.llvm.local."
static bool gas_temporary(const char *name){return name&&!strncmp(name,".L",2);}
static void llvm_quoted_prefixed(FILE *out,const char *name,const char *prefix){
  fputc(34,out);
  if(prefix)fputs(prefix,out);
  for(const unsigned char *p=(const unsigned char *)name;*p;p++){
    if(*p<32||*p>126||*p=='"'||*p=='\\')fprintf(out,"\\%02X",(unsigned)*p);
    else fputc(*p,out);
  }
  fputc('"',out);
}
void cir_llvm_print_symbol(FILE *out,const char *name){
  fputc('@',out);
  llvm_quoted_prefixed(out,name,gas_temporary(name)?AIR_LLVM_PROMOTABLE_PREFIX:NULL);
}
static const CirLLVMPrototype *prototype(const CirModule *m,const char *name){
  size_t lo=0,hi=m->llvm_nprototypes;
  while(lo<hi){
    size_t mid=lo+(hi-lo)/2;
    if(strcmp(m->llvm_prototypes[mid].name,name)<0)lo=mid+1;else hi=mid;
  }
  return lo<m->llvm_nprototypes&&!strcmp(m->llvm_prototypes[lo].name,name)?m->llvm_prototypes+lo:NULL;
}
bool cir_llvm_function_name(const CirModule *m,const char *name){
  if(!name)return false;
  if(prototype(m,name))return true;
  for(size_t j=0;j<m->len;j++)if(!strcmp(m->fns[j]->name,name))return true;
  return false;
}
static bool external_fn(const Var *v){
  return v->kind==V_FUNCTION&&v->name&&!v->internal&&(!v->defined||v->inline_only);
}
static int proto_order(const void *p,const void *q){
  return strcmp(((const CirLLVMPrototype *)p)->name,((const CirLLVMPrototype *)q)->name);
}
/* Prototype names are normally unique; if a duplicate external declaration
 * exists, the stable sort keeps its source order instead of qsort's arbitrary
 * permutation. The emitted set of names is unchanged. */
static inline int llvm_proto_less(CirLLVMPrototype a,CirLLVMPrototype b){
  return proto_order(&a,&b)<0;
}
AIR_DEFINE_SORT(llvm_proto_sort,CirLLVMPrototype,llvm_proto_less)
/* Glibc may omit returns_twice from its setjmp declaration. Match the
 * compiler's existing CIR known-symbol classification and validate the
 * exact hosted scalar ABI instead of guessing at LLVM emission. */
static bool rt_i32(CirType t){
  return t.kind==CIR_INT&&t.bits==32&&t.size==4&&t.align==4&&!t.flags&&!t.abi;
}
static bool rt_ptr(CirType t){
  return t.kind==CIR_PTR&&t.bits==64&&t.size==8&&t.align==8&&
         !(t.flags&~CIR_UNSIGNED)&&!t.abi;
}
static const char *prototype_types(CirLLVMPrototype *p,const Var *v,bool hosted){
  const Type *t=v->type;
  if(!t||t->kind!=TY_FN||!t->prototype||t->old_style)return "requires a C function prototype";
  p->variadic=t->vararg;
  const FeAttrs *va=fe_var_attrs(v);
  if(t->ms_abi||v->x64_isa||fe_var_lexical_owner(v))return "has an unsupported calling convention or target ABI";
  if(fe_var_link_alias(v)||(va&&(va->alias||va->weak)))
    return "has unsupported weak or alias linkage";
  unsigned known=cir_setjmp_symbol_arity(p->name);
  p->returns_twice=known||(va&&va->returns_twice);
  if(p->returns_twice&&(!hosted||p->variadic))
    return "unsupported non-hosted or variadic returns-twice declaration";
  p->result=cir_type(t->base);
  if(t->base->address_space)return "has an unsupported function result address space";
  for(const Var *v=t->params;v;v=v->next)
    if(++p->nparams>LLVM_SOURCE_ARGS)return "exceeds the LLVM argument count limit";
  uint32_t *shape=fe_alloc((p->nparams+1)*sizeof *shape);p->llvm_shapes=shape;
  shape[0]=cir_llvm_shape(t->base);
  if(!p->nparams)return known?"unsupported hosted setjmp prototype":NULL;
  CirType *params=fe_alloc(p->nparams*sizeof *params);p->params=params;
  size_t j=0;
  for(const Var *v=t->params;v;v=v->next){
    if(v->type->transparent_union||v->type->address_space)
      return "has an unsupported function argument ABI";
    /* Keep actual parsed type metadata; the AIR typed ABI adapter owns
       scalar/aggregate/variadic capability validation, not this collector. */
    shape[j+1]=cir_llvm_shape(v->type);params[j++]=cir_type(v->type);
  }
  if(known&&(p->nparams!=known||!rt_i32(p->result)||!rt_ptr(params[0])||
             (known==2&&!rt_i32(params[1]))))
    return "unsupported hosted setjmp prototype";
  return NULL;
}
void cir_llvm_collect_prototypes(CirModule *m,const Var *globals,bool hosted){
  size_t n=0;
  for(const Var *v=globals;v;v=v->next)if(external_fn(v))n++;
  if(!n)return;
  if(n>SIZE_MAX/sizeof(CirLLVMPrototype))fe_error((SrcLoc){0},"too many LLVM function declarations");
  CirLLVMPrototype *p=fe_alloc(n*sizeof *p);m->llvm_prototypes=p;m->llvm_nprototypes=n;
  for(const Var *v=globals;v;v=v->next)if(external_fn(v)){
    const char *an=fe_var_asm_name(v);
    p->name=an?an:v->name;p->unsupported=prototype_types(p,v,hosted);p++;
  }
  llvm_proto_sort(m->llvm_prototypes,n);
}
