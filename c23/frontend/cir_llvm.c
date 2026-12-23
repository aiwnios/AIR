#include "cir_llvm.h"
#include "air/sort.h"
#include <inttypes.h>
#include <stdarg.h>
#include <stdlib.h>

/* A first strict CIR backend, not an LLVM ABI translator. Target-dependent
 * metadata absent from CIR must be guarded by the frontend mode. */
enum { BLOCKS=256, IDS=32768, ARGS=256, SYMBOLS=8192, FRAME=1024*1024 };
typedef struct {
  const char *name;
  const CirFn *def;
  const CirInst *decl;
  const CirLLVMPrototype *prototype;
} Symbol;
typedef struct { CirType type;unsigned block;size_t pos; } Value;
typedef struct { uint64_t bits[BLOCKS/64]; } Set;
typedef struct { unsigned cls[2], n_gp, n_sse, stack_align; } VaRecord;
static bool va_record(CirType t,VaRecord *r);
typedef struct {
  FILE *out;const CirFn *f;Value *v;Set dom[BLOCKS];unsigned tmp;
} Writer;
static const char *fail(const CirFn *fn,const char *fmt,...){
  static _Thread_local char message[768];size_t at=0;
  if(fn&&fn->name)at=(size_t)snprintf(message,sizeof message,"LLVM IR in '%.*s': ",400,fn->name);
  va_list ap;va_start(ap,fmt);vsnprintf(message+at,sizeof message-at,fmt,ap);va_end(ap);return message;
}
/* On ELF, .L symbols are assembler temporaries. ThinLTO may promote an
 * internal CIR symbol into a hidden cross-object definition; once promoted,
 * its spelling must not still cause the assembler to omit it. */
#define AIR_LLVM_PROMOTABLE_PREFIX ".air.llvm.local."
static bool gas_temporary(const char *name){return name&&!strncmp(name,".L",2);}
static bool llvm_reserved_local(const char *name){
  return name&&!strncmp(name,AIR_LLVM_PROMOTABLE_PREFIX,sizeof AIR_LLVM_PROMOTABLE_PREFIX-1);
}
static void llvm_quoted_prefixed(FILE *out,const char *name,const char *prefix){
  fputc(34,out);
  if(prefix)fputs(prefix,out);
  for(const unsigned char *p=(const unsigned char *)name;*p;p++){
    if(*p<32||*p>126||*p=='"'||*p=='\\')fprintf(out,"\\%02X",(unsigned)*p);
    else fputc(*p,out);
  }
  fputc('"',out);
}
static void llvm_quoted(FILE *out,const char *name){llvm_quoted_prefixed(out,name,NULL);}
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
  for(size_t j=0;j<m->len;j++)for(size_t b=0;b<m->fns[j]->len;b++){
    const CirBlock *blk=&m->fns[j]->blocks[b];
    for(size_t k=0;k<blk->len;k++){
      const CirInst *i=&blk->inst[k];
      if(i->op==CIR_CALL&&i->sym&&!strcmp(i->sym,name))return true;
    }
  }
  return false;
}
static bool nameok(const char *n){
  if(!n||!*n||!strncmp(n,"llvm.",5)||llvm_reserved_local(n)||!strcmp(n,CIR_X64_CLEAR_CACHE))return false;
  for(const unsigned char *p=(const unsigned char *)n;*p;p++)if(*p<32||*p==127)return false;
  return true;
}
static bool power2(uint64_t a){return a&&!(a&(a-1));}
static bool isfloat(CirType t){return t.kind==CIR_FLOAT;}
static bool isbool(CirType t){return t.kind==CIR_INT&&(t.flags&CIR_BOOL);}
static bool isunsigned(CirType t){return t.kind==CIR_PTR||isbool(t)||(t.flags&CIR_UNSIGNED);}
static bool valid_type(CirType t,bool voidok){
  if(t.abi||(t.flags&~(CIR_UNSIGNED|CIR_VOLATILE|CIR_ATOMIC|CIR_BOOL)))return false;
  /* Atomic floating-point accesses stay outside this emitter's contract. */
  if((t.flags&CIR_ATOMIC)&&t.kind!=CIR_INT)return false;
  if(t.kind==CIR_VOID)return voidok&&!t.flags&&!t.bits&&!t.size&&t.align<=1;
  if(t.kind==CIR_PTR)return t.bits==64&&t.size==8&&t.align==8&&!(t.flags&CIR_BOOL);
  if(isfloat(t))return !(t.flags&(CIR_UNSIGNED|CIR_BOOL))&&
    (t.bits==32||t.bits==64)&&t.size==t.bits/8&&t.align==t.size;
  if(t.kind!=CIR_INT||t.align!=t.size)return false;
  if(isbool(t))return t.bits==1&&t.size==1;
  return (t.bits==8||t.bits==16||t.bits==32||t.bits==64||t.bits==128)&&t.bits==8*t.size;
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
  return strcmp(a.name,b.name)<0;
}
AIR_DEFINE_SORT(llvm_proto_sort,CirLLVMPrototype,llvm_proto_less)
static const char *prototype_types(CirLLVMPrototype *p,const Var *v){
  const Type *t=v->type;
  if(!t||t->kind!=TY_FN||!t->prototype||t->old_style)return "requires a C function prototype";
  p->variadic=t->vararg;
  if(t->ms_abi||v->x64_isa||v->lexical_owner)return "has an unsupported calling convention or target ABI";
  if(v->link_alias||(v->attrs&&(v->attrs->alias||v->attrs->weak||v->attrs->returns_twice)))
    return "has unsupported weak, alias or returns-twice linkage";
  p->result=cir_type(t->base);
  if(!valid_type(p->result,true)||t->base->address_space)return "has an unsupported function result type";
  for(const Var *v=t->params;v;v=v->next)
    if(++p->nparams>ARGS)return "exceeds the LLVM argument count limit";
  if(!p->nparams)return NULL;
  CirType *params=fe_alloc(p->nparams*sizeof *params);p->params=params;
  size_t j=0;
  for(const Var *v=t->params;v;v=v->next){
    CirType t=cir_type(v->type);VaRecord record;
    if(v->type->transparent_union||v->type->address_space||
       (!valid_type(t,false)&&!(t.kind==CIR_AGG&&va_record(t,&record))))
      return "has an unsupported function argument type";
    params[j++]=t;
  }
  return NULL;
}
void cir_llvm_collect_prototypes(CirModule *m,const Var *globals){
  size_t n=0;
  for(const Var *v=globals;v;v=v->next)if(external_fn(v))n++;
  if(!n)return;
  if(n>SIZE_MAX/sizeof(CirLLVMPrototype))fe_error((SrcLoc){0},"too many LLVM function declarations");
  CirLLVMPrototype *p=fe_alloc(n*sizeof *p);m->llvm_prototypes=p;m->llvm_nprototypes=n;
  for(const Var *v=globals;v;v=v->next)if(external_fn(v)){
    p->name=v->asm_name?v->asm_name:v->name;p->unsupported=prototype_types(p,v);p++;
  }
  llvm_proto_sort(m->llvm_prototypes,n);
}
static bool sametype(CirType a,CirType b){return a.kind==b.kind&&a.bits==b.bits;}
static bool small_int(CirType t){return t.kind==CIR_INT&&t.bits<32;}
static bool sameabi(CirType a,CirType b){return sametype(a,b)&&(!small_int(a)||isunsigned(a)==isunsigned(b));}
static void ty(FILE *o,CirType t){
  if(t.kind==CIR_VOID)fputs("void",o);
  else if(t.kind==CIR_PTR)fputs("ptr",o);
  else if(isfloat(t))fputs(t.bits==32?"float":"double",o);
  else fprintf(o,"i%u",t.bits);
}
static const char *extension(CirType t){return !small_int(t)?"":isunsigned(t)||isbool(t)?"zeroext":"signext";}
static void result_ty(FILE *o,CirType t){
  const char *a=extension(t);if(*a)fprintf(o,"%s ",a);ty(o,t);
}
static void param_ty(FILE *o,CirType t){
  ty(o,t);const char *a=extension(t);if(*a)fprintf(o," %s",a);
}
static FeVisibility visibility(const CirModule *m,const char *name){
  const CirVisibility *v=cir_symbol_visibility(m,name);
  return v?v->visibility:FE_VIS_DEFAULT;
}
static void put_visibility(FILE *o,FeVisibility v){
  if(v==FE_VIS_HIDDEN)fputs("hidden ",o);
  if(v==FE_VIS_PROTECTED)fputs("protected ",o);
}
static const char *check_fn(const CirFn *f){
  if(!nameok(f->name)||(gas_temporary(f->name)&&!f->internal)||f->weak||f->noipa||f->section||f->retain||f->has_alloca||
     f->gnu_setjmp||f->ms_abi||f->x64_isa)
    return fail(f,"unsupported function linkage, attribute or ABI");
  if(f->alignment&&(!power2(f->alignment)||f->alignment>4096))return fail(f,"unsupported function alignment");
  if(!f->len||f->len>BLOCKS||!f->next_id||f->next_id>IDS+1||f->nparams>ARGS)
    return fail(f,"function exceeds LLVM IR profile bounds");
  if(!valid_type(f->result,true))return fail(f,"unsupported result type");
  for(size_t p=0;p<f->nparams;p++){
    VaRecord r;
    if(!valid_type(f->params[p],false)&&
       !(f->params[p].kind==CIR_AGG&&va_record(f->params[p],&r)))
      return fail(f,"unsupported parameter type");
  }
  return NULL;
}
static Symbol *find(Symbol *names,size_t n,const char *name){
  for(size_t j=0;j<n;j++)if(!strcmp(names[j].name,name))return names+j;
  return NULL;
}
/* C lowering has already performed the default argument promotions.
 * Fixed arguments keep their scalar C ABI. An unnamed argument may also
 * use the CIR record's preclassified SysV INTEGER/SSE/MEMORY layout. */
static bool va_scalar(CirType t){
  return valid_type(t,false)&&(t.kind==CIR_PTR||
         (t.kind==CIR_INT&&(t.bits==32||t.bits==64||t.bits==128))||
         (t.kind==CIR_FLOAT&&t.bits==64));
}
enum { VA_GP=1, VA_SSE=2, VA_GP_REGS=6, VA_SSE_REGS=8, VA_GP_END=48, VA_SSE_END=176 };
static bool copy_type(CirType t){
  return t.kind==CIR_AGG&&!(t.flags&~(CIR_BY_MEMORY|CIR_VOLATILE))&&
         t.size<=FRAME&&power2(t.align)&&t.align<=4096;
}
static bool va_record(CirType t,VaRecord *r){
  *r=(VaRecord){0};
  if(!copy_type(t)||!t.size||t.align>16||(t.flags&CIR_VOLATILE))return false;
  r->stack_align=t.align>8?t.align:8;
  if(t.flags&CIR_BY_MEMORY)return t.abi==0; /* Not x87 or complex x87. */
  if(!t.abi||t.abi>15||t.size>16)return false; /* Excludes SSEUP vectors. */
  for(unsigned n=0;n<2;++n){
    unsigned c=(t.abi>>(2*n))&3;
    if(c>VA_SSE||(c&&t.size<=8*n))return false;
    r->cls[n]=c;r->n_gp+=c==VA_GP;r->n_sse+=c==VA_SSE;
  }
  return r->n_gp||r->n_sse;
}
static unsigned lane_bytes(CirType t,unsigned lane){
  unsigned n=t.size-8*lane;return n>8?8:n;
}
typedef struct { unsigned gp,sse; } VaBanks;
/* LLVM sees only the lowered carriers. Make the SysV all-or-stack choice
 * here so two scalar carriers never get split by LLVM's argument assignment
 * and the bank that did fit remains available to later arguments. */
static bool va_stack(CirType t,VaRecord r,VaBanks *left){
  if(t.kind!=CIR_AGG){
    if(isfloat(t)){if(left->sse)--left->sse;}
    else {unsigned n=t.size>8?2u:1u;if(left->gp>=n)left->gp-=n;}
    return false;
  }
  if((!r.n_gp&&!r.n_sse)||r.n_gp>left->gp||r.n_sse>left->sse)return true;
  left->gp-=r.n_gp;left->sse-=r.n_sse;return false;
}
static bool frame_reserve(size_t *frame,unsigned size){
  if(size>FRAME-*frame)return false;
  *frame+=size;return true;
}
static size_t call_fixed(const CirInst *i){return cir_variadic(i)?cir_nfixed(i):cir_nargs(i);}
static const char *check_call(const CirFn *f,const CirInst *i){
  if(i->call_flags&CIR_CALL_NO_PROTOTYPE)return fail(f,"LLVM calls require a C function prototype");
  unsigned allowed=CIR_CALL_VARIADIC|(i->sym?CIR_CALL_PRIVATE_DIRECT:0);
  if((i->call_flags&~allowed)||(i->sym?(!nameok(i->sym)||i->a):!i->a)||
     i->b||!valid_type(i->type,true))
    return fail(f,"unsupported LLVM call ABI");
  size_t n=cir_nargs(i),fixed=call_fixed(i);const CirType *pt=cir_arg_types(i);
  if(n>ARGS||fixed>n||(n&&(!pt||!cir_args(i)))||(!cir_variadic(i)&&cir_nfixed(i)))
    return fail(f,"unsupported call argument table");
  for(size_t j=0;j<n;++j){
    VaRecord r;
    if(j>=fixed&&!va_scalar(pt[j])&&!va_record(pt[j],&r))
      return fail(f,"unsupported promoted LLVM variadic argument type");
    if(j<fixed&&!valid_type(pt[j],false)&&
       !(pt[j].kind==CIR_AGG&&va_record(pt[j],&r)))
      return fail(f,"unsupported call argument type");
  }
  return NULL;
}
static bool same_signature(CirType a,const CirType *ap,size_t an,
                           CirType b,const CirType *bp,size_t bn){
  if(!sameabi(a,b)||an!=bn)return false;
  for(size_t j=0;j<an;j++)if(!sameabi(ap[j],bp[j]))return false;
  return true;
}
static bool matches(const Symbol *s,const CirInst *i){
  CirType result;const CirType *params;size_t n;bool variadic;
  if(s->def){
    result=s->def->result;params=s->def->params;n=s->def->nparams;variadic=s->def->variadic;
  }else if(s->prototype){
    result=s->prototype->result;params=s->prototype->params;n=s->prototype->nparams;variadic=s->prototype->variadic;
  }else{
    result=s->decl->type;params=cir_arg_types(s->decl);n=call_fixed(s->decl);variadic=cir_variadic(s->decl);
  }
  return variadic==cir_variadic(i)&&same_signature(result,params,n,i->type,cir_arg_types(i),call_fixed(i));
}
static const char *check_prototype(const CirModule *m,const CirLLVMPrototype *p,const CirFn *f,const Symbol *s){
  const CirLLVMPrototype *end=m->llvm_prototypes+m->llvm_nprototypes;
  for(const CirLLVMPrototype *q=p;q<end&&!strcmp(q->name,p->name);q++){
    if(q->unsupported)return fail(f,"external function '%s' %s",p->name,q->unsupported);
    if(q!=p&&(p->variadic!=q->variadic||
       !same_signature(p->result,p->params,p->nparams,q->result,q->params,q->nparams)))
      return fail(f,"inconsistent C prototypes for '%s'",p->name);
  }
  if(s&&s->def&&(p->variadic!=s->def->variadic||s->def->internal||
     !same_signature(p->result,p->params,p->nparams,s->def->result,s->def->params,s->def->nparams)))
    return fail(f,"inconsistent function definition for '%s'",p->name);
  return NULL;
}
/* A source prototype classifies an address-only symbol as a function. Do
 * not create either a guessed function type or an i8 global for it. */
static const char *reference(const CirModule *m,Symbol *names,size_t *count,
                             const CirFn *f,const char *name,const CirInst *call){
  if(!name)return NULL;
  Symbol *s=find(names,*count,name);
  const CirLLVMPrototype *p=prototype(m,name);
  if(!call&&!p)return NULL; /* locals and data are classified by the globals pass */
  if(!s&&gas_temporary(name))return fail(f,"external reference to ELF temporary symbol");
  if(!s||(!s->prototype&&p)){
    if(!nameok(name)||visibility(m,name)==FE_VIS_INTERNAL)return fail(f,"unsupported external function name or visibility: '%s'",name);
    for(size_t j=0;j<m->ndata;j++)if(!strcmp(m->data[j].name,name))return fail(f,"function names a data object: '%s'",name);
    for(size_t j=0;j<m->llvm_external_objects.len;j++)if(!strcmp(m->llvm_external_objects.data[j],name))
      return fail(f,"function names an external data object: '%s'",name);
    if(p){const char *why=check_prototype(m,p,f,s);if(why)return why;}
    if(!s){
      if(*count==SYMBOLS)return fail(f,"too many function symbols");
      s=names+(*count)++;*s=(Symbol){.name=name,.decl=call};
    }
    s->prototype=p;
  }
  if(call&&!matches(s,call))return fail(f,"inconsistent function signature for '%s'",name);
  return NULL;
}
static const char *symbols(const CirModule *m,Symbol *names,size_t *count){
  for(size_t j=0;j<m->len;j++){
    const CirFn *f=m->fns[j];const char *why=check_fn(f);if(why)return why;
    if(find(names,*count,f->name))return fail(f,"duplicate function name");
    if(visibility(m,f->name)==FE_VIS_INTERNAL)return fail(f,"ELF internal visibility is unsupported");
    names[(*count)++]=(Symbol){.name=f->name,.def=f};
  }
  for(size_t j=0;j<m->ndata;j++)for(size_t k=0;k<m->data[j].nrelocs;k++){
    const char *why=reference(m,names,count,NULL,m->data[j].relocs[k].symbol,NULL);
    if(why)return why;
  }
  for(size_t j=0;j<m->len;j++){
    const CirFn *f=m->fns[j];
    for(size_t b=0;b<f->len;b++){
      const CirBlock *blk=&f->blocks[b];
      for(size_t k=0;k<blk->len;k++){
        const CirInst *i=&blk->inst[k];const char *why=NULL;
        if(i->op==CIR_CALL){
          why=check_call(f,i);if(why)return why;
          why=reference(m,names,count,f,i->sym,i);
        }else if(i->op==CIR_SYMBOL)why=reference(m,names,count,f,i->sym,NULL);
        if(why)return why;
      }
    }
  }
  return NULL;
}
static bool terminal(CirOp op){return op==CIR_JUMP||op==CIR_BRANCH||op==CIR_RETURN||op==CIR_UNREACHABLE||op==CIR_SWITCH;}
static void set(Set *s,unsigned b){s->bits[b/64]|=UINT64_C(1)<<(b%64);}
static bool has(const Set *s,unsigned b){return (s->bits[b/64]>>(b%64))&1;}
static void intersection(Set *a,const Set *b){
  for(size_t k=0;k<BLOCKS/64;k++)a->bits[k]&=b->bits[k];
}
static bool cfg_edge(unsigned f,unsigned t,size_t n,Set *pred,bool *live,unsigned *queue,size_t *used){
  if(!t||t>n)return false;
  set(&pred[t-1],f-1);
  if(!live[t-1]){live[t-1]=true;queue[(*used)++]=t;}
  return true;
}
static const char *prepare(Writer *w){
  const CirFn *f=w->f;size_t frame=0,total=0;
  for(size_t b=0;b<f->len;b++){
    const CirBlock *bl=&f->blocks[b];
    if(!bl->len||bl->len>IDS-total)return fail(f,"missing terminator or too many instructions");
    total+=bl->len;
    for(size_t k=0;k<bl->len;k++){
      const CirInst *i=&bl->inst[k];bool end=terminal(i->op);
      CirType value_type=i->type;
      /* Alignment is a property of the C object, not the LLVM scalar value.
       * Loads/stores already avoid promising alignment for packed addresses.
       * Function ABI types are independently checked in check_fn/check_call. */
      if(value_type.kind==CIR_INT||value_type.kind==CIR_FLOAT)value_type.align=value_type.size;
      /* LLVM permits atomic loads/stores of floating-point values, but CIR's
         atomic exchange/compare/fetch set is integer-only in this emitter
         (atomicrmw has no floating xchg), so one _Atomic float object could
         not be used consistently. Reject the whole family explicitly. */
      if((value_type.flags&CIR_ATOMIC)&&value_type.kind!=CIR_INT)
        return fail(f,"atomic floating-point access is unsupported by the LLVM emitter (op %u)",i->op);
      bool aggregate_param=i->op==CIR_PARAM&&value_type.kind==CIR_AGG;
      if(aggregate_param){VaRecord r;if(!va_record(value_type,&r))return fail(f,"unsupported aggregate parameter layout");}
      if(end!=(k+1==bl->len)||(i->op==CIR_COPY?!copy_type(i->type):
         (!valid_type(value_type,true)&&!aggregate_param)))
        return fail(f,"unsupported instruction type or terminator (op %u, type %u/%u/%u, align %u, flags %u)",
                    i->op,i->type.kind,i->type.bits,i->type.size,i->type.align,i->type.flags);
      bool result=!end&&i->op!=CIR_STORE&&i->op!=CIR_COPY&&i->type.kind!=CIR_VOID;
      if(result!=!!i->id||i->id>=f->next_id||(i->id&&w->v[i->id].block))return fail(f,"invalid or duplicate CIR definition");
      if(i->id)w->v[i->id]=(Value){i->type,(unsigned)b+1,k};
      if(i->op==CIR_PARAM&&b)return fail(f,"parameter binding not in the CIR entry");
      if(i->op==CIR_LOCAL){
        if(!i->imm||i->imm>FRAME-frame||!power2(i->hi)||i->hi>4096)return fail(f,"unsupported local frame size/alignment");
        frame+=(size_t)i->imm;
      }
      if(i->op==CIR_CALL&&cir_variadic(i)){
        VaBanks left={VA_GP_REGS,VA_SSE_REGS};
        const CirType *types=cir_arg_types(i);
        for(size_t a=0;a<cir_nargs(i);++a){
          VaRecord r={0};
          if(types[a].kind==CIR_AGG&&!va_record(types[a],&r))
            return fail(f,"unsupported LLVM variadic aggregate");
          if(va_stack(types[a],r,&left)&&!frame_reserve(&frame,types[a].size))
            return fail(f,"variadic stack copies exceed LLVM frame bounds");
        }
      }
      if(i->op==CIR_VA_ARG&&i->va_type&&i->va_type->kind==CIR_AGG){
        VaRecord r;
        if(!va_record(*i->va_type,&r))return fail(f,"unsupported LLVM va_arg aggregate layout");
        if((r.n_gp||r.n_sse)&&!frame_reserve(&frame,i->va_type->size))
          return fail(f,"variadic register copies exceed LLVM frame bounds");
      }
    }
  }
  unsigned q[BLOCKS]={1};bool live[BLOCKS]={true};Set pred[BLOCKS]={0},all={0};size_t n=1;
  for(size_t j=0;j<n;j++){
    unsigned b=q[j];set(&all,b-1);
    const CirBlock *bl=&f->blocks[b-1];const CirInst *end=&bl->inst[bl->len-1];
    if(end->op==CIR_JUMP||end->op==CIR_BRANCH){
      if(!cfg_edge(b,end->yes,f->len,pred,live,q,&n)||
         (end->op==CIR_BRANCH&&!cfg_edge(b,end->no,f->len,pred,live,q,&n)))return fail(f,"invalid branch target");
    }else if(end->op==CIR_SWITCH){
      const CirSwitch *d=end->dispatch;
      if(!d||!d->cases||!d->count||d->count>256||!cfg_edge(b,d->fallback,f->len,pred,live,q,&n))
        return fail(f,"unsupported switch table or target");
      for(size_t k=0;k<d->count;k++)
        if(d->cases[k].span||!cfg_edge(b,d->cases[k].target,f->len,pred,live,q,&n))return fail(f,"unsupported switch range or target");
    }
  }
  for(size_t b=0;b<f->len;b++)if(!live[b]&&
       (f->blocks[b].len!=1||f->blocks[b].inst[0].op!=CIR_UNREACHABLE))
    return fail(f,"unsupported disconnected CIR block");
  set(&w->dom[0],0);
  for(size_t j=1;j<n;j++)w->dom[q[j]-1]=all;
  bool changed=true;
  for(size_t pass=0;changed&&pass<n;pass++){
    changed=false;
    for(size_t j=1;j<n;j++){
      unsigned b=q[j]-1;Set fresh=all;
      for(size_t p=0;p<n;p++)if(has(&pred[b],q[p]-1))intersection(&fresh,&w->dom[q[p]-1]);
      set(&fresh,b);
      if(memcmp(&fresh,&w->dom[b],sizeof fresh)){changed=true;w->dom[b]=fresh;}
    }
  }
  if(changed)return fail(f,"CFG validation exceeds LLVM IR profile");
  return NULL;
}
static bool use(const Writer *w,CirId v,unsigned block,size_t pos){
  if(!v)return true;
  if(v>=w->f->next_id)return false;
  const Value *d=w->v+v;
  return d->block&&(d->block==block?d->pos<pos:has(&w->dom[block-1],d->block-1));
}
static uint64_t mask(CirType t,uint64_t v){return t.bits>=64?v:v&((UINT64_C(1)<<t.bits)-1);}
static void prefix(FILE *o,CirId v){if(v)fprintf(o,"  %%v%u = ",v);else fputs("  ",o);}
static void truth_value(FILE *o,CirId v,CirType from){
  /* A NaN is true in a C conditional, and either signed zero is false. */
  fputs(isfloat(from)?"fcmp une ":"icmp ne ",o);ty(o,from);
  fprintf(o," %%v%u, %s\n",v,isfloat(from)?"0.0":from.kind==CIR_PTR?"null":"0");
}
static void truth(Writer *w,CirId v,unsigned t){
  fprintf(w->out,"  %%t%u = ",t);truth_value(w->out,v,w->v[v].type);
}
static void fp_identity(FILE *o,CirType t,char src,uint64_t idx){
  /* Don't use fadd +0: that would change -0 and can quiet a NaN. */
  fputs("select i1 true, ",o);ty(o,t);fprintf(o," %%%c%" PRIu64 ", ",src,idx);
  ty(o,t);fputs(" poison\n",o);
}
static bool cast(Writer *w,CirId id,CirType to,CirId a,CirType from){
  if(to.kind==CIR_VOID||from.kind==CIR_VOID||
     (isfloat(to)&&from.kind==CIR_PTR)||(isfloat(from)&&to.kind==CIR_PTR))return false;
  FILE *o=w->out;prefix(o,id);
  if(isbool(to)&&!isbool(from)){
    truth_value(o,a,from);return true;
  }
  if(sametype(to,from)){
    if(isfloat(to))fp_identity(o,to,'v',a);
    else if(to.kind==CIR_PTR)fprintf(o,"getelementptr i8, ptr %%v%u, i64 0\n",a);
    else fprintf(o,"add i%u %%v%u, 0\n",to.bits,a);
    return true;
  }
  const char *op;
  if(isfloat(from)&&isfloat(to))op=to.bits<from.bits?"fptrunc":"fpext";
  else if(isfloat(from))op=isunsigned(to)?"fptoui":"fptosi";
  else if(isfloat(to))op=isunsigned(from)?"uitofp":"sitofp";
  else op=from.kind==CIR_PTR?"ptrtoint":to.kind==CIR_PTR?"inttoptr":
    to.bits<from.bits?"trunc":isunsigned(from)?"zext":"sext";
  fprintf(o,"%s ",op);ty(o,from);fprintf(o," %%v%u to ",a);ty(o,to);fputc('\n',o);
  return true;
}
/* An X86-64 SysV va_list has two independent register cursors. CIR's
 * VA_ARG returns an address rather than a loaded value. Select that address
 * before the caller loads it, so exhausting a register bank never causes
 * a discarded read from its register-save area. Overflow arguments advance
 * the stack cursor by their rounded-up size (8 for ordinary scalars, 16 for
 * 128-bit integers). */
static void va_address(Writer *w,CirId id,CirId list,CirType arg){
  FILE *o=w->out;bool fp=arg.kind==CIR_FLOAT;
  /* A 128-bit integer occupies two GP eightbytes, so it needs both slots. */
  unsigned step=fp?16:(arg.size>8?16:8), limit=fp?160:(48-step);
  unsigned stack_step=(arg.size+7)&~7u;
  unsigned bank=++w->tmp,offset=++w->tmp,hasreg=++w->tmp;
  unsigned area=++w->tmp,registers=++w->tmp,wideoffset=++w->tmp,regarg=++w->tmp;
  unsigned stackslot=++w->tmp,stack=++w->tmp,newbank=++w->tmp,keepbank=++w->tmp;
  unsigned newstack=++w->tmp,keepstack=++w->tmp;
  fprintf(o,"  %%t%u = getelementptr i8, ptr %%v%u, i64 %u\n",bank,list,fp?4:0);
  fprintf(o,"  %%t%u = load i32, ptr %%t%u, align 1\n",offset,bank);
  fprintf(o,"  %%t%u = icmp ule i32 %%t%u, %u\n",hasreg,offset,limit);
  fprintf(o,"  %%t%u = getelementptr i8, ptr %%v%u, i64 16\n",area,list);
  fprintf(o,"  %%t%u = load ptr, ptr %%t%u, align 1\n",registers,area);
  fprintf(o,"  %%t%u = zext i32 %%t%u to i64\n",wideoffset,offset);
  fprintf(o,"  %%t%u = getelementptr i8, ptr %%t%u, i64 %%t%u\n",regarg,registers,wideoffset);
  fprintf(o,"  %%t%u = getelementptr i8, ptr %%v%u, i64 8\n",stackslot,list);
  fprintf(o,"  %%t%u = load ptr, ptr %%t%u, align 1\n",stack,stackslot);
  fprintf(o,"  %%t%u = add i32 %%t%u, %u\n",newbank,offset,step);
  fprintf(o,"  %%t%u = select i1 %%t%u, i32 %%t%u, i32 %%t%u\n",keepbank,hasreg,newbank,offset);
  fprintf(o,"  store i32 %%t%u, ptr %%t%u, align 1\n",keepbank,bank);
  fprintf(o,"  %%t%u = getelementptr i8, ptr %%t%u, i64 %u\n",newstack,stack,stack_step);
  fprintf(o,"  %%t%u = select i1 %%t%u, ptr %%t%u, ptr %%t%u\n",keepstack,hasreg,stack,newstack);
  fprintf(o,"  store ptr %%t%u, ptr %%t%u, align 1\n",keepstack,stackslot);
  fprintf(o,"  %%v%u = select i1 %%t%u, ptr %%t%u, ptr %%t%u\n",id,hasreg,regarg,stack);
}
static unsigned va_overflow(Writer *w,CirId list,CirType arg,VaRecord r){
  FILE *o=w->out;
  unsigned field=++w->tmp,stack=++w->tmp;
  fprintf(o,"  %%t%u = getelementptr i8, ptr %%v%u, i64 8\n",field,list);
  fprintf(o,"  %%t%u = load ptr, ptr %%t%u, align 1\n",stack,field);
  if(r.stack_align>8){
    unsigned raw=++w->tmp,top=++w->tmp,aligned=++w->tmp;
    fprintf(o,"  %%t%u = ptrtoint ptr %%t%u to i64\n",raw,stack);
    fprintf(o,"  %%t%u = add i64 %%t%u, %u\n",top,raw,r.stack_align-1);
    fprintf(o,"  %%t%u = and i64 %%t%u, -%u\n",aligned,top,r.stack_align);
    stack=++w->tmp;
    fprintf(o,"  %%t%u = inttoptr i64 %%t%u to ptr\n",stack,aligned);
  }
  unsigned next=++w->tmp;
  fprintf(o,"  %%t%u = getelementptr i8, ptr %%t%u, i64 %u\n",next,stack,(arg.size+7)&~7u);
  fprintf(o,"  store ptr %%t%u, ptr %%t%u, align 1\n",next,field);
  return stack;
}
static void va_record_address(Writer *w,CirId id,CirId list,CirType arg,VaRecord r){
  FILE *o=w->out;
  if(!r.n_gp&&!r.n_sse){
    unsigned stack=va_overflow(w,list,arg,r);
    fprintf(o,"  %%v%u = getelementptr i8, ptr %%t%u, i64 0\n",id,stack);
    return;
  }
  unsigned bank[3]={0},offset[3]={0},fit[3]={0};
  for(unsigned c=VA_GP;c<=VA_SSE;++c){
    unsigned n=c==VA_GP?r.n_gp:r.n_sse, stride=c==VA_GP?8:16;
    if(!n)continue;
    bank[c]=++w->tmp;offset[c]=++w->tmp;fit[c]=++w->tmp;
    fprintf(o,"  %%t%u = getelementptr i8, ptr %%v%u, i64 %u\n",bank[c],list,c==VA_GP?0:4);
    fprintf(o,"  %%t%u = load i32, ptr %%t%u, align 1\n",offset[c],bank[c]);
    fprintf(o,"  %%t%u = icmp ule i32 %%t%u, %u\n",fit[c],offset[c],
            (c==VA_GP?VA_GP_END:VA_SSE_END)-n*stride);
  }
  unsigned fits=fit[VA_GP]?fit[VA_GP]:fit[VA_SSE];
  if(fit[VA_GP]&&fit[VA_SSE]){
    fits=++w->tmp;
    fprintf(o,"  %%t%u = and i1 %%t%u, %%t%u\n",fits,fit[VA_GP],fit[VA_SSE]);
  }
  /* Do not even derive register lane addresses on the overflow path.
   * In particular, if one bank was exhausted the other cursor is untouched. */
  fprintf(o,"  br i1 %%t%u, label %%va.reg.%u, label %%va.stack.%u\nva.reg.%u:\n",fits,id,id,id);
  unsigned save_field=++w->tmp,save=++w->tmp;
  fprintf(o,"  %%t%u = getelementptr i8, ptr %%v%u, i64 16\n",save_field,list);
  fprintf(o,"  %%t%u = load ptr, ptr %%t%u, align 1\n",save,save_field);
  unsigned seen[3]={0};
  for(unsigned n=0;n<2;++n){
    unsigned c=r.cls[n];
    if(!c)continue; /* An ABI NO_CLASS eightbyte is only padding. */
    unsigned stride=c==VA_GP?8:16;
    unsigned adjusted=++w->tmp,index=++w->tmp,from=++w->tmp,to=++w->tmp;
    fprintf(o,"  %%t%u = add i32 %%t%u, %u\n",adjusted,offset[c],seen[c]++*stride);
    fprintf(o,"  %%t%u = zext i32 %%t%u to i64\n",index,adjusted);
    fprintf(o,"  %%t%u = getelementptr i8, ptr %%t%u, i64 %%t%u\n",from,save,index);
    fprintf(o,"  %%t%u = getelementptr i8, ptr %%va.home.%u, i64 %u\n",to,id,n*8);
    fprintf(o,"  call void @llvm.memmove.p0.p0.i64(ptr %%t%u, ptr %%t%u, i64 %u, i1 false)\n",
            to,from,lane_bytes(arg,n));
  }
  for(unsigned c=VA_GP;c<=VA_SSE;++c)if(seen[c]){
    unsigned next=++w->tmp;
    fprintf(o,"  %%t%u = add i32 %%t%u, %u\n",next,offset[c],seen[c]*(c==VA_GP?8:16));
    fprintf(o,"  store i32 %%t%u, ptr %%t%u, align 1\n",next,bank[c]);
  }
  fprintf(o,"  br label %%va.done.%u\nva.stack.%u:\n",id,id);
  unsigned stack=va_overflow(w,list,arg,r);
  fprintf(o,"  br label %%va.done.%u\nva.done.%u:\n",id,id);
  fprintf(o,"  %%v%u = phi ptr [ %%va.home.%u, %%va.reg.%u ], [ %%t%u, %%va.stack.%u ]\n",
          id,id,id,stack,id);
}
static unsigned va_carrier(Writer *w,CirId addr,CirType arg,unsigned lane,unsigned cls){
  FILE *o=w->out;
  unsigned n=lane_bytes(arg,lane),p=++w->tmp,v=++w->tmp;
  fprintf(o,"  %%t%u = getelementptr i8, ptr %%v%u, i64 %u\n",p,addr,lane*8);
  if(cls==VA_GP){
    fprintf(o,"  %%t%u = load i%u, ptr %%t%u, align 1\n",v,8*n,p);
    return v;
  }
  /* LLVM's float and double carriers place the same low bits in an XMM
   * register as Clang's scalar/vector coercions. Do no FP arithmetic. */
  unsigned width=n<=4?32:64;
  if(n*8==width){
    fprintf(o,"  %%t%u = load %s, ptr %%t%u, align 1\n",v,width==32?"float":"double",p);
    return v;
  }
  unsigned ext=++w->tmp,fp=++w->tmp;
  fprintf(o,"  %%t%u = load i%u, ptr %%t%u, align 1\n",v,n*8,p);
  fprintf(o,"  %%t%u = zext i%u %%t%u to i%u\n",ext,n*8,v,width);
  fprintf(o,"  %%t%u = bitcast i%u %%t%u to %s\n",fp,width,ext,width==32?"float":"double");
  return fp;
}
static void va_carrier_ty(FILE *o,CirType arg,unsigned lane,unsigned cls){
  unsigned n=lane_bytes(arg,lane);
  if(cls==VA_GP)fprintf(o,"i%u",n*8);else fputs(n<=4?"float":"double",o);
}
/* Aggregates need explicit SysV lane classification even when the call is
   not variadic; scalar fixed arguments can stay with LLVM's own assignment. */
static bool call_classifies_args(const CirInst *i){
  if(cir_variadic(i))return true;
  const CirType *p=cir_arg_types(i);
  for(size_t j=0;p&&j<cir_nargs(i);++j)if(p[j].kind==CIR_AGG)return true;
  return false;
}
static const char *inst(Writer *w,const CirInst *i,unsigned b,size_t at){
  FILE *o=w->out;const CirFn *f=w->f;CirType t=i->type;CirId a=i->a,c=i->b,id=i->id;
  if(!use(w,a,b,at)||!use(w,c,b,at))return fail(f,"operand does not dominate its use");
  CirType ta=w->v[a].type,tc=w->v[c].type;
  unsigned tmp=0;const char *op=NULL;
  switch(i->op){
    case CIR_PARAM:{
      if(a||c||!id||i->imm>=f->nparams||!sameabi(t,f->params[i->imm]))break;
      VaRecord r;
      if(t.kind==CIR_AGG&&va_record(t,&r)){
        if(!r.n_gp&&!r.n_sse){
          /* Memory class: the byval pointer is already a private copy. */
          fprintf(o,"  %%v%u = getelementptr i8, ptr %%p%" PRIu64 ", i64 0\n",id,i->imm);
          return NULL;
        }
        /* Register class: the signature carries one scalar per eightbyte;
           materialize them into the aggregate's home. */
        fprintf(o,"  %%v%u = alloca i8, i64 %u, align %u\n",id,t.size,t.align);
        for(unsigned lane=0;lane<2;++lane)if(r.cls[lane]){
          unsigned slot=++w->tmp;
          fprintf(o,"  %%t%u = getelementptr i8, ptr %%v%u, i64 %u\n",slot,id,lane*8);
          if(r.cls[lane]==VA_SSE)
            fprintf(o,"  store %s %%p%" PRIu64 ".%u, ptr %%t%u, align 1\n",
                    lane_bytes(t,lane)<=4?"float":"double",i->imm,lane,slot);
          else
            fprintf(o,"  store i%u %%p%" PRIu64 ".%u, ptr %%t%u, align 1\n",
                    lane_bytes(t,lane)*8,i->imm,lane,slot);
        }
        return NULL;
      }
      prefix(o,id);
      if(t.kind==CIR_PTR)fprintf(o,"getelementptr i8, ptr %%p%" PRIu64 ", i64 0\n",i->imm);
      else if(isfloat(t))fp_identity(o,t,'p',i->imm);
      else fprintf(o,"add i%u %%p%" PRIu64 ", 0\n",t.bits,i->imm);
      return NULL;
    }
    case CIR_LOCAL:
      if(!a&&!c&&id&&t.kind==CIR_PTR)return NULL; /* allocated once in LLVM entry */
      break;
    case CIR_CONST:
      if(a||c||!id||(t.kind!=CIR_INT&&t.kind!=CIR_PTR))break;
      if(t.kind!=CIR_PTR&&t.bits==128){
        /* LLVM has no 128-bit C literal to print: build the pair. */
        unsigned hi=++w->tmp,shifted=++w->tmp,lo=++w->tmp;
        fprintf(o,"  %%t%u = zext i64 %" PRIu64 " to i128\n",hi,i->hi);
        fprintf(o,"  %%t%u = shl i128 %%t%u, 64\n",shifted,hi);
        fprintf(o,"  %%t%u = zext i64 %" PRIu64 " to i128\n",lo,i->imm);
        fprintf(o,"  %%v%u = or i128 %%t%u, %%t%u\n",id,shifted,lo);
        return NULL;
      }
      prefix(o,id);
      if(t.kind==CIR_PTR)fprintf(o,"inttoptr i64 %" PRIu64 " to ptr\n",i->imm);
      else fprintf(o,"add i%u 0, %" PRIu64 "\n",t.bits,mask(t,i->imm));
      return NULL;
    case CIR_FCONST:
      if(a||c||!id||!isfloat(t)||i->hi||(t.bits==32&&i->imm>UINT32_MAX))break;
      /* CIR carries the IEEE bit pattern. Avoid decimal parsing/rounding and
         preserve negative zero and NaN bits without host FP conversion. */
      prefix(o,id);fprintf(o,"bitcast i%u %" PRIu64 " to ",t.bits,i->imm);
      ty(o,t);fputc('\n',o);return NULL;
    case CIR_SYMBOL:
      if(a||c||!id||t.kind!=CIR_PTR||!nameok(i->sym))break;
      prefix(o,id);fputs("getelementptr i8, ptr ",o);cir_llvm_print_symbol(o,i->sym);
      fprintf(o,", i64 %" PRIu64 "\n",i->sym_imm);return NULL;
    case CIR_CAST:
      if(!a||c||!id||!cast(w,id,t,a,ta))break;
      return NULL;
    case CIR_LOAD:
      if(!a||c||!id||ta.kind!=CIR_PTR)break;
      if(isbool(t)){tmp=++w->tmp;fprintf(o,"  %%t%u = ",tmp);}
      else prefix(o,id);
      bool atomic=t.flags&CIR_ATOMIC;
      fprintf(o,"load %s",atomic?"atomic ":t.flags&CIR_VOLATILE?"volatile ":"");
      if(tmp)fputs("i8",o);else ty(o,t);
      fprintf(o,", ptr %%v%u",a);
      if(atomic)fprintf(o," seq_cst, align %u\n",t.align?t.align:t.size);
      else fputs(", align 1\n",o);
      if(tmp)fprintf(o,"  %%v%u = icmp ne i8 %%t%u, 0\n",id,tmp);
      return NULL;
    case CIR_STORE:
      if(!a||!c||id||ta.kind!=CIR_PTR||!sametype(t,tc))break;
      if(isbool(t)){tmp=++w->tmp;fprintf(o,"  %%t%u = zext i1 %%v%u to i8\n",tmp,c);}
      bool satomic=t.flags&CIR_ATOMIC;
      fprintf(o,"  store %s",satomic?"atomic ":t.flags&CIR_VOLATILE?"volatile ":"");
      if(tmp)fprintf(o,"i8 %%t%u",tmp);else{ty(o,t);fprintf(o," %%v%u",c);}
      fprintf(o,", ptr %%v%u",a);
      if(satomic)fprintf(o," seq_cst, align %u\n",t.align?t.align:t.size);
      else fputs(", align 1\n",o);
      return NULL;
    case CIR_COPY:{
      /* Aggregate CIR values are addresses of their storage in this
         emitter, so a parameter or temporary may carry an aggregate type
         while the underlying AIR value is a pointer. */
      bool ap=ta.kind==CIR_PTR||(ta.kind==CIR_AGG&&copy_type(ta));
      bool cp=tc.kind==CIR_PTR||(tc.kind==CIR_AGG&&copy_type(tc));
      if(id||!a||!c||!ap||!cp)break;
      if(t.size)fprintf(o,"  call void @llvm.memmove.p0.p0.i64(ptr %%v%u, ptr %%v%u, i64 %u, i1 %s)\n",
                        a,c,t.size,t.flags&CIR_VOLATILE?"true":"false");
      return NULL;
    }
    case CIR_VA_START:case CIR_VA_COPY:case CIR_VA_END:{
      bool copy=i->op==CIR_VA_COPY;
      if(id||t.kind!=CIR_VOID||!a||ta.kind!=CIR_PTR||copy!=!!c||
         (copy&&tc.kind!=CIR_PTR)||(i->op==CIR_VA_START&&!f->variadic))break;
      const char *action=i->op==CIR_VA_START?"start":copy?"copy":"end";
      fprintf(o,"  call void @llvm.va_%s.p0(ptr %%v%u",action,a);
      if(copy)fprintf(o,", ptr %%v%u",c);
      fputs(")\n",o);return NULL;
    }
    case CIR_VA_ARG:{
      if(!id||t.kind!=CIR_PTR||!a||ta.kind!=CIR_PTR||c||!i->va_type)break;
      CirType arg=*i->va_type;VaRecord r;
      if(va_scalar(arg))va_address(w,id,a,arg);
      else if(va_record(arg,&r))va_record_address(w,id,a,arg,r);
      else return fail(f,"unsupported LLVM va_arg type or aggregate layout");
      return NULL;
    }
    case CIR_CALL:{
      size_t n=cir_nargs(i);const CirType *p=cir_arg_types(i);
      for(size_t j=0;j<n;j++){
        CirId v=cir_arg(i,j);
        if(!v||!use(w,v,b,at)||(p[j].kind==CIR_AGG?w->v[v].type.kind!=CIR_PTR:
           !sameabi(w->v[v].type,p[j])))return fail(f,"invalid LLVM call argument");
      }
      if(!i->sym&&ta.kind!=CIR_PTR)return fail(f,"indirect callee must be a pointer");
      unsigned carrier[ARGS][2]={0};
      VaRecord records[ARGS]={0};bool stack[ARGS]={0};
      if(call_classifies_args(i)){
        VaBanks left={VA_GP_REGS,VA_SSE_REGS};
        for(size_t j=0;j<n;++j){
          VaRecord *r=records+j;
          if(p[j].kind==CIR_AGG&&!va_record(p[j],r))return fail(f,"invalid LLVM aggregate argument");
          stack[j]=va_stack(p[j],*r,&left);
          if(stack[j]){
            /* byval align describes the source pointer as well as the outgoing
             * copy. A packed/borrowed object need not have that alignment. */
            fprintf(o,"  call void @llvm.memmove.p0.p0.i64(ptr %%va.arg.%u.%zu.%zu, ptr %%v%u, i64 %u, i1 false)\n",
                    b,at,j,cir_arg(i,j),p[j].size);
          }else if(p[j].kind==CIR_AGG){
            for(unsigned lane=0;lane<2;++lane)if(r->cls[lane])
              carrier[j][lane]=va_carrier(w,cir_arg(i,j),p[j],lane,r->cls[lane]);
          }
        }
      }
      prefix(o,id);fputs("call ",o);result_ty(o,t);fputc(' ',o);
      if(cir_variadic(i)){
        /* The IR call-site function type is significant, even for an
         * indirect call through an opaque ptr: x86-64 uses AL for SSE args. */
        fputc('(',o);
        for(size_t j=0;j<cir_nfixed(i);j++){ty(o,p[j]);fputs(", ",o);}
        fputs("...) ",o);
      }
      if(i->sym)cir_llvm_print_symbol(o,i->sym);else fprintf(o,"%%v%u",a);
      fputc('(',o);
      bool comma=false;
      for(size_t j=0;j<n;j++){
        if(p[j].kind!=CIR_AGG){
          if(comma)fputs(", ",o);
          param_ty(o,p[j]);fprintf(o," %%v%u",cir_arg(i,j));comma=true;
        }else if(stack[j]){
          if(comma)fputs(", ",o);
          fprintf(o,"ptr byval([%u x i8]) align %u %%va.arg.%u.%zu.%zu",
                  p[j].size,records[j].stack_align,b,at,j);comma=true;
        }else for(unsigned lane=0;lane<2;++lane)if(carrier[j][lane]){
          if(comma)fputs(", ",o);
          va_carrier_ty(o,p[j],lane,records[j].cls[lane]);
          fprintf(o," %%t%u",carrier[j][lane]);comma=true;
        }
      }
      fputs(")\n",o);return NULL;
    }
    case CIR_PTRADD:
      if(!a||!c||!id||ta.kind!=CIR_PTR||tc.kind!=CIR_INT||t.kind!=CIR_PTR)break;
      if(tc.bits!=64){tmp=++w->tmp;fprintf(o,"  %%t%u = %s i%u %%v%u to i64\n",tmp,isunsigned(tc)?"zext":"sext",tc.bits,c);}
      fprintf(o,"  %%v%u = getelementptr i8, ptr %%v%u, i64 %%%c%u\n",id,a,tmp?'t':'v',tmp?tmp:c);return NULL;
    case CIR_EQ:case CIR_NE:case CIR_LT:case CIR_LE:case CIR_GT:case CIR_GE:{
      if(!a||!c||!id||!sametype(ta,tc)||t.kind!=CIR_INT)break;
      static const char *const cmp[][2]={{"eq","eq"},{"ne","ne"},{"slt","ult"},{"sle","ule"},{"sgt","ugt"},{"sge","uge"}};
      if(t.bits==1)prefix(o,id);else{tmp=++w->tmp;fprintf(o,"  %%t%u = ",tmp);}
      static const char *const fcmp[]={"oeq","une","olt","ole","ogt","oge"};
      if(isfloat(ta))fprintf(o,"fcmp %s ",fcmp[i->op-CIR_EQ]);
      else fprintf(o,"icmp %s ",cmp[i->op-CIR_EQ][isunsigned(ta)]);
      ty(o,ta);fprintf(o," %%v%u, %%v%u\n",a,c);
      if(tmp)fprintf(o,"  %%v%u = zext i1 %%t%u to i%u\n",id,tmp,t.bits);
      return NULL;
    }
    case CIR_NEG:case CIR_BNOT:
      if(!a||c||!id||!sametype(t,ta))break;
      if(isfloat(t)&&i->op==CIR_NEG){
        prefix(o,id);fputs("fneg ",o);ty(o,t);fprintf(o," %%v%u\n",a);return NULL;
      }
      if(t.kind!=CIR_INT)break;
      if(i->op==CIR_NEG)fprintf(o,"  %%v%u = sub i%u 0, %%v%u\n",id,t.bits,a);
      else fprintf(o,"  %%v%u = xor i%u %%v%u, -1\n",id,t.bits,a);
      return NULL;
    case CIR_ADD:op=isfloat(t)?"fadd":"add";goto binary;
    case CIR_SUB:op=isfloat(t)?"fsub":"sub";goto binary;
    case CIR_MUL:op=isfloat(t)?"fmul":"mul";goto binary;
    case CIR_DIV:op=isfloat(t)?"fdiv":isunsigned(t)?"udiv":"sdiv";goto binary;
    case CIR_MOD:op=isunsigned(t)?"urem":"srem";goto binary;
    case CIR_AND:op="and";goto binary;
    case CIR_OR:op="or";goto binary;
    case CIR_XOR:op="xor";goto binary;
    case CIR_SHL:op="shl";goto shift;
    case CIR_SHR:op=isunsigned(t)?"lshr":"ashr";
    shift:
      if(!a||!c||!id||t.kind!=CIR_INT||!sametype(t,ta)||tc.kind!=CIR_INT)break;
      if(t.bits!=tc.bits){
        tmp=++w->tmp;fprintf(o,"  %%t%u = %s i%u %%v%u to i%u\n",tmp,t.bits>tc.bits?"zext":"trunc",tc.bits,c,t.bits);
      }
      fprintf(o,"  %%v%u = %s i%u %%v%u, %%%c%u\n",id,op,t.bits,a,tmp?'t':'v',tmp?tmp:c);return NULL;
    binary:
      if(!a||!c||!id||(t.kind!=CIR_INT&&(!isfloat(t)||*op!='f'))||
         !sametype(t,ta)||!sametype(ta,tc))break;
      prefix(o,id);fprintf(o,"%s ",op);ty(o,t);fprintf(o," %%v%u, %%v%u\n",a,c);return NULL;
    case CIR_ATOMIC_OP:{
      /* CIR strengthens every atomic to sequential consistency. LLVM's
       * atomic instructions accept i128 and let the target lower them to
       * cmpxchg16b or a libatomic call, so no size special case is needed. */
      if(i->imm==C_ATOMIC_THREAD_FENCE||i->imm==C_ATOMIC_SIGNAL_FENCE){
        if(a||c||t.kind!=CIR_VOID)break;
        fputs("  fence seq_cst\n",o);return NULL;
      }
      if(!a||!id||t.kind!=CIR_INT||w->v[a].type.kind!=CIR_PTR)break;
      unsigned align=t.align?t.align:(t.bits+7)/8;
      if(i->imm==C_ATOMIC_LOAD){
        if(c)break;
        prefix(o,id);fprintf(o,"load atomic i%u, ptr %%v%u seq_cst, align %u\n",t.bits,a,align);
        return NULL;
      }
      if(!b||!sametype(t,w->v[b].type))break;
      if(i->imm==C_ATOMIC_EXCHANGE){
        if(c)break;
        fprintf(o,"  %%v%u = atomicrmw xchg ptr %%v%u, i%u %%v%u seq_cst\n",id,a,t.bits,b);
        return NULL;
      }
      if(i->imm==C_ATOMIC_COMPARE){
        CirId desired=(CirId)i->hi;
        if(!desired||!use(w,desired,b,at)||!sametype(t,w->v[desired].type))break;
        unsigned pair=++w->tmp;
        fprintf(o,"  %%t%u = cmpxchg ptr %%v%u, i%u %%v%u, i%u %%v%u seq_cst seq_cst\n",
                pair,a,t.bits,b,t.bits,desired);
        fprintf(o,"  %%v%u = extractvalue { i%u, i1 } %%t%u, 0\n",id,t.bits,pair);
        return NULL;
      }
      const char *rmw=i->imm==C_ATOMIC_ADD?"add":i->imm==C_ATOMIC_SUB?"sub":
                      i->imm==C_ATOMIC_AND?"and":i->imm==C_ATOMIC_OR?"or":
                      i->imm==C_ATOMIC_XOR?"xor":NULL;
      if(!rmw||c)break;
      fprintf(o,"  %%v%u = atomicrmw %s ptr %%v%u, i%u %%v%u seq_cst\n",id,rmw,a,t.bits,b);
      return NULL;
    }
    case CIR_JUMP:
      if(!a&&!c&&t.kind==CIR_VOID){fprintf(o,"  br label %%bb%u\n",i->yes);return NULL;}
      break;
    case CIR_BRANCH:
      if(!a||c||t.kind!=CIR_VOID)break;
      if(isbool(ta))fprintf(o,"  br i1 %%v%u",a);
      else{tmp=++w->tmp;truth(w,a,tmp);fprintf(o,"  br i1 %%t%u",tmp);}
      fprintf(o,", label %%bb%u, label %%bb%u\n",i->yes,i->no);return NULL;
    case CIR_SWITCH:{
      if(!a||c||t.kind!=CIR_VOID||ta.kind!=CIR_INT)break;
      const CirSwitch *d=i->dispatch;
      fprintf(o,"  switch i%u %%v%u, label %%bb%u [\n",ta.bits,a,d->fallback);
      for(size_t j=0;j<d->count;j++){
        uint64_t v=mask(ta,d->cases[j].key);
        for(size_t k=0;k<j;k++)if(mask(ta,d->cases[k].key)==v)return fail(f,"duplicate switch value");
        fprintf(o,"    i%u %" PRIu64 ", label %%bb%u\n",ta.bits,v,d->cases[j].target);
      }
      fputs("  ]\n",o);return NULL;
    }
    case CIR_RETURN:
      if(c||t.kind!=CIR_VOID||!!a!=(f->result.kind!=CIR_VOID)||(a&&!sametype(ta,f->result)))break;
      fputs("  ret ",o);ty(o,f->result);if(a)fprintf(o," %%v%u",a);fputc('\n',o);return NULL;
    case CIR_UNREACHABLE:
      if(!a&&!c&&t.kind==CIR_VOID){fputs("  unreachable\n",o);return NULL;}
      break;
    default:return fail(f,"unsupported CIR opcode %u",i->op);
  }
  return fail(f,"invalid operands for CIR opcode %u",i->op);
}
static const char *function(FILE *o,const CirModule *m,const CirFn *f){
  Writer w={.out=o,.f=f,.v=calloc(f->next_id,sizeof(Value))};
  if(!w.v)return fail(f,"out of memory validating CIR");
  const char *why=prepare(&w);if(why){free(w.v);return why;}
  fputs("define ",o);
  if(f->internal)fputs("internal ",o);
  else put_visibility(o,visibility(m,f->name));
  result_ty(o,f->result);fputc(' ',o);cir_llvm_print_symbol(o,f->name);fputc('(',o);
  bool comma=false;
  for(size_t p=0;p<f->nparams;p++){
    CirType t=f->params[p];VaRecord r;
    if(t.kind==CIR_AGG&&va_record(t,&r)){
      if(!r.n_gp&&!r.n_sse){
        if(comma)fputs(", ",o);
        fprintf(o,"ptr byval([%u x i8]) align %u %%p%zu",t.size,r.stack_align,p);
        comma=true;
      }else for(unsigned lane=0;lane<2;++lane)if(r.cls[lane]){
        if(comma)fputs(", ",o);
        va_carrier_ty(o,t,lane,r.cls[lane]);
        fprintf(o," %%p%zu.%u",p,lane);comma=true;
      }
    }else{
      if(comma)fputs(", ",o);
      param_ty(o,t);fprintf(o," %%p%zu",p);comma=true;
    }
  }
  if(f->variadic)fputs(comma?", ...":"...",o);
  fputc(')',o);if(f->alignment>1)fprintf(o," align %u",f->alignment);
  fputs(" {\nentry:\n",o);
  for(size_t b=0;b<f->len;b++)for(size_t k=0;k<f->blocks[b].len;k++){
    const CirInst *i=&f->blocks[b].inst[k];
    if(i->op==CIR_LOCAL)fprintf(o,"  %%v%u = alloca i8, i64 %" PRIu64 ", align %" PRIu64 "\n",i->id,i->imm,i->hi);
    if(i->op==CIR_VA_ARG&&i->va_type&&i->va_type->kind==CIR_AGG){
      VaRecord r;CirType t=*i->va_type;
      if(va_record(t,&r)&&(r.n_gp||r.n_sse))
        fprintf(o,"  %%va.home.%u = alloca i8, i64 %u, align %u\n",i->id,t.size,t.align);
    }
    if(i->op==CIR_CALL&&call_classifies_args(i)){
      VaBanks left={VA_GP_REGS,VA_SSE_REGS};const CirType *pt=cir_arg_types(i);
      for(size_t a=0;a<cir_nargs(i);++a){
        VaRecord r={0};
        if(pt[a].kind==CIR_AGG)va_record(pt[a],&r);
        if(va_stack(pt[a],r,&left))
          fprintf(o,"  %%va.arg.%zu.%zu.%zu = alloca i8, i64 %u, align %u\n",b+1,k,a,
                  pt[a].size,r.stack_align);
      }
    }
  }
  fputs("  br label %bb1\n",o);
  for(size_t b=0;b<f->len&&!why;b++){
    fprintf(o,"bb%zu:\n",b+1);
    for(size_t k=0;k<f->blocks[b].len&&!why;k++)why=inst(&w,&f->blocks[b].inst[k],(unsigned)b+1,k);
  }
  free(w.v);if(why)return why;
  fputs("}\n\n",o);return NULL;
}
static void va_declarations(FILE *o,const CirModule *m){
  bool start=false,copy=false,end=false,move=false;
  for(size_t j=0;j<m->len;++j){
    const CirFn *f=m->fns[j];
    for(size_t b=0;b<f->len;++b)for(size_t k=0;k<f->blocks[b].len;++k){
      const CirInst *i=&f->blocks[b].inst[k]; unsigned op=i->op;
      start|=op==CIR_VA_START;copy|=op==CIR_VA_COPY;end|=op==CIR_VA_END;
      move|=op==CIR_COPY||(op==CIR_VA_ARG&&i->va_type&&i->va_type->kind==CIR_AGG);
      if(op==CIR_CALL&&!move){
        const CirType *pt=cir_arg_types(i);
        for(size_t a=0;a<cir_nargs(i);++a)if(pt[a].kind==CIR_AGG){move=true;break;}
      }
    }
  }
  if(start)fputs("declare void @llvm.va_start.p0(ptr)\n",o);
  if(copy)fputs("declare void @llvm.va_copy.p0(ptr, ptr)\n",o);
  if(end)fputs("declare void @llvm.va_end.p0(ptr)\n",o);
  if(move)fputs("declare void @llvm.memmove.p0.p0.i64(ptr, ptr, i64, i1 immarg)\n",o);
  if(start||copy||end||move)fputc('\n',o);
}
const char *cir_emit_llvm(FILE *o,const CirModule *m){
  if(!o||!m||m->len>SYMBOLS)return "missing or oversized LLVM CIR module";
  if(m->kernel_image||m->file_asm.len||m->nlinks)
    return "LLVM CIR backend does not support kernel mode, file assembly, weak references or aliases";
  for(size_t j=0;j<m->ndata;j++){
    const CirData *d=&m->data[j];
    if(llvm_reserved_local(d->name)||(gas_temporary(d->name)&&!d->internal))
      return "LLVM CIR backend cannot preserve this ELF data symbol spelling";
  }
  for(size_t j=0;j<m->llvm_external_objects.len;j++){
    const char *name=m->llvm_external_objects.data[j];
    if(llvm_reserved_local(name)||gas_temporary(name))
      return "LLVM CIR backend cannot preserve this external ELF symbol spelling";
  }
  Symbol *ns=calloc(SYMBOLS,sizeof *ns);size_t n=0;
  if(!ns)return "out of memory collecting LLVM symbols";
  const char *why=symbols(m,ns,&n);
  if(!why){
    fputs("source_filename = ",o);
    llvm_quoted(o,m->llvm_source_name?m->llvm_source_name:"<air>");
    fputs("\ntarget datalayout = \"e-m:e-p270:32:32-p271:32:32-p272:64:64-i64:64-i128:128-f80:128-n8:16:32:64-S128\"\n",o);
    fputs("target triple = \"x86_64-unknown-linux-gnu\"\n\n",o);
    why=cir_llvm_globals(o,m);
  }
  if(!why)for(size_t j=0;j<n;j++){
    const Symbol *s=ns+j;if(s->def)continue;
    const CirLLVMPrototype *p=s->prototype;const CirInst *i=s->decl;
    CirType ret=p?p->result:i->type;
    const CirType *params=p?p->params:cir_arg_types(i);size_t nparams=p?p->nparams:call_fixed(i);
    bool variadic=p?p->variadic:cir_variadic(i);
    fputs("declare ",o);put_visibility(o,visibility(m,s->name));result_ty(o,ret);fputc(' ',o);cir_llvm_print_symbol(o,s->name);fputc('(',o);
    for(size_t k=0;k<nparams;k++){if(k)fputs(", ",o);param_ty(o,params[k]);}
    if(variadic)fputs(nparams?", ...":"...",o);
    fputs(")\n",o);
  }
  free(ns);
  if(!why)va_declarations(o,m);
  if(!why)for(size_t j=0;j<m->len&&!why;j++)why=function(o,m,m->fns[j]);
  return why?why:ferror(o)?"cannot write LLVM IR":NULL;
}
