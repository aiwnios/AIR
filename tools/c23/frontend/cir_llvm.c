#include "cir_llvm.h"
#include <inttypes.h>
#include <stdarg.h>
#include <stdlib.h>

/* A first strict CIR backend, not an LLVM ABI translator. Target-dependent
 * metadata absent from CIR must be guarded by the frontend mode. */
enum { BLOCKS=256, IDS=32768, ARGS=256, SYMBOLS=8192, FRAME=1024*1024 };
typedef struct { const char *name;const CirFn *def;const CirInst *decl; } Symbol;
typedef struct { CirType type;unsigned block;size_t pos; } Value;
typedef struct { uint64_t bits[BLOCKS/64]; } Set;
typedef struct {
  FILE *out;const CirFn *f;Value *v;Set dom[BLOCKS];unsigned tmp;
} Writer;
static const char *fail(const CirFn *fn,const char *fmt,...){
  static _Thread_local char message[768];size_t at=0;
  if(fn&&fn->name)at=(size_t)snprintf(message,sizeof message,"LLVM IR in '%.*s': ",400,fn->name);
  va_list ap;va_start(ap,fmt);vsnprintf(message+at,sizeof message-at,fmt,ap);va_end(ap);return message;
}
static void llvm_quoted(FILE *out,const char *name){
  fputc(34,out);
  for(const unsigned char *p=(const unsigned char *)name;*p;p++){
    if(*p<32||*p>126||*p=='"'||*p=='\\')fprintf(out,"\\%02X",(unsigned)*p);
    else fputc(*p,out);
  }
  fputc('"',out);
}
void cir_llvm_print_symbol(FILE *out,const char *name){
  fputc('@',out);llvm_quoted(out,name);
}
bool cir_llvm_function_name(const CirModule *m,const char *name){
  if(!name)return false;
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
  if(!n||!*n||!strncmp(n,"llvm.",5)||!strcmp(n,CIR_X64_CLEAR_CACHE))return false;
  for(const unsigned char *p=(const unsigned char *)n;*p;p++)if(*p<32||*p==127)return false;
  return true;
}
static bool power2(uint64_t a){return a&&!(a&(a-1));}
static bool isbool(CirType t){return t.kind==CIR_INT&&(t.flags&CIR_BOOL);}
static bool isunsigned(CirType t){return t.kind==CIR_PTR||isbool(t)||(t.flags&CIR_UNSIGNED);}
static bool valid_type(CirType t,bool voidok){
  if(t.abi||(t.flags&~(CIR_UNSIGNED|CIR_VOLATILE|CIR_BOOL)))return false;
  if(t.kind==CIR_VOID)return voidok&&!t.flags&&!t.bits&&!t.size&&t.align<=1;
  if(t.kind==CIR_PTR)return t.bits==64&&t.size==8&&t.align==8&&!(t.flags&CIR_BOOL);
  if(t.kind!=CIR_INT||t.align!=t.size)return false;
  if(isbool(t))return t.bits==1&&t.size==1;
  return (t.bits==8||t.bits==16||t.bits==32||t.bits==64)&&t.bits==8*t.size;
}
static bool sametype(CirType a,CirType b){return a.kind==b.kind&&a.bits==b.bits;}
static bool small_int(CirType t){return t.kind==CIR_INT&&t.bits<32;}
static bool sameabi(CirType a,CirType b){return sametype(a,b)&&(!small_int(a)||isunsigned(a)==isunsigned(b));}
static void ty(FILE *o,CirType t){
  if(t.kind==CIR_VOID)fputs("void",o);
  else if(t.kind==CIR_PTR)fputs("ptr",o);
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
  if(!nameok(f->name)||f->weak||f->noipa||f->section||f->retain||f->variadic||f->has_alloca||
     f->gnu_setjmp||f->ms_abi||f->x64_isa)
    return fail(f,"unsupported function linkage, attribute or ABI");
  if(f->alignment&&(!power2(f->alignment)||f->alignment>4096))return fail(f,"unsupported function alignment");
  if(!f->len||f->len>BLOCKS||!f->next_id||f->next_id>IDS+1||f->nparams>ARGS)
    return fail(f,"function exceeds LLVM IR profile bounds");
  if(!valid_type(f->result,true))return fail(f,"unsupported result type");
  for(size_t p=0;p<f->nparams;p++)if(!valid_type(f->params[p],false))return fail(f,"unsupported parameter type");
  return NULL;
}
static Symbol *find(Symbol *names,size_t n,const char *name){
  for(size_t j=0;j<n;j++)if(!strcmp(names[j].name,name))return names+j;
  return NULL;
}
static const char *check_call(const CirFn *f,const CirInst *i){
  if((i->sym?(!nameok(i->sym)||i->a||i->call_flags&~CIR_CALL_PRIVATE_DIRECT):
              (!i->a||i->call_flags))||i->b||!valid_type(i->type,true))
    return fail(f,"unsupported LLVM call ABI");
  size_t n=cir_nargs(i);const CirType *pt=cir_arg_types(i);
  if(n>ARGS||(n&&(!pt||!cir_args(i)))||cir_nfixed(i))return fail(f,"unsupported call argument table");
  for(size_t j=0;j<n;j++)if(!valid_type(pt[j],false))return fail(f,"unsupported call argument type");
  return NULL;
}
static bool matches(CirType ret,const CirType *params,size_t n,const CirInst *i){
  const CirType *p=cir_arg_types(i);
  if(!sameabi(ret,i->type)||n!=cir_nargs(i))return false;
  for(size_t j=0;j<n;j++)if(!sameabi(params[j],p[j]))return false;
  return true;
}
static const char *symbols(const CirModule *m,Symbol *names,size_t *count){
  for(size_t j=0;j<m->len;j++){
    const CirFn *f=m->fns[j];const char *why=check_fn(f);if(why)return why;
    if(find(names,*count,f->name))return fail(f,"duplicate function name");
    if(visibility(m,f->name)==FE_VIS_INTERNAL)return fail(f,"ELF internal visibility is unsupported");
    names[(*count)++]=(Symbol){.name=f->name,.def=f};
  }
  for(size_t j=0;j<m->len;j++){
    const CirFn *f=m->fns[j];
    for(size_t b=0;b<f->len;b++){
      const CirBlock *blk=&f->blocks[b];
      for(size_t k=0;k<blk->len;k++){
        const CirInst *i=&blk->inst[k];if(i->op!=CIR_CALL)continue;
        const char *why=check_call(f,i);if(why)return why;
        if(!i->sym)continue;
        Symbol *s=find(names,*count,i->sym);
        if(!s){
          if(*count==SYMBOLS)return fail(f,"too many function symbols");
          if(visibility(m,i->sym)==FE_VIS_INTERNAL)return fail(f,"ELF internal visibility is unsupported");
          for(size_t d=0;d<m->ndata;d++)if(!strcmp(m->data[d].name,i->sym))return fail(f,"call names a data object");
          names[(*count)++]=(Symbol){.name=i->sym,.decl=i};
        }else if(s->def?!matches(s->def->result,s->def->params,s->def->nparams,i):
                          !matches(s->decl->type,cir_arg_types(s->decl),cir_nargs(s->decl),i)){
          return fail(f,"inconsistent function signature for '%s'",i->sym);
        }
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
      if(end!=(k+1==bl->len)||!valid_type(i->type,true))return fail(f,"unsupported instruction type or terminator");
      bool result=!end&&i->op!=CIR_STORE&&i->type.kind!=CIR_VOID;
      if(result!=!!i->id||i->id>=f->next_id||(i->id&&w->v[i->id].block))return fail(f,"invalid or duplicate CIR definition");
      if(i->id)w->v[i->id]=(Value){i->type,(unsigned)b+1,k};
      if(i->op==CIR_PARAM&&b)return fail(f,"parameter binding not in the CIR entry");
      if(i->op==CIR_LOCAL){
        if(!i->imm||i->imm>FRAME-frame||!power2(i->hi)||i->hi>4096)return fail(f,"unsupported local frame size/alignment");
        frame+=(size_t)i->imm;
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
static uint64_t mask(CirType t,uint64_t v){return t.bits==64?v:v&((UINT64_C(1)<<t.bits)-1);}
static void prefix(FILE *o,CirId v){if(v)fprintf(o,"  %%v%u = ",v);else fputs("  ",o);}
static void truth(Writer *w,CirId v,unsigned t){
  FILE *o=w->out;CirType from=w->v[v].type;
  fprintf(o,"  %%t%u = icmp ne ",t);ty(o,from);
  fprintf(o," %%v%u, %s\n",v,from.kind==CIR_PTR?"null":"0");
}
static void cast(Writer *w,CirId id,CirType to,CirId a,CirType from){
  FILE *o=w->out;prefix(o,id);
  if(isbool(to)&&!isbool(from)){
    fputs("icmp ne ",o);ty(o,from);fprintf(o," %%v%u, %s\n",a,from.kind==CIR_PTR?"null":"0");return;
  }
  if(sametype(to,from)){
    if(to.kind==CIR_PTR)fprintf(o,"getelementptr i8, ptr %%v%u, i64 0\n",a);
    else fprintf(o,"add i%u %%v%u, 0\n",to.bits,a);
    return;
  }
  const char *op=from.kind==CIR_PTR?"ptrtoint":to.kind==CIR_PTR?"inttoptr":
    to.bits<from.bits?"trunc":isunsigned(from)?"zext":"sext";
  fprintf(o,"%s ",op);ty(o,from);fprintf(o," %%v%u to ",a);ty(o,to);fputc('\n',o);
}
static const char *inst(Writer *w,const CirInst *i,unsigned b,size_t at){
  FILE *o=w->out;const CirFn *f=w->f;CirType t=i->type;CirId a=i->a,c=i->b,id=i->id;
  if(!use(w,a,b,at)||!use(w,c,b,at))return fail(f,"operand does not dominate its use");
  CirType ta=w->v[a].type,tc=w->v[c].type;
  unsigned tmp=0;const char *op=NULL;
  switch(i->op){
    case CIR_PARAM:
      if(a||c||!id||i->imm>=f->nparams||!sameabi(t,f->params[i->imm]))break;
      prefix(o,id);
      if(t.kind==CIR_PTR)fprintf(o,"getelementptr i8, ptr %%p%" PRIu64 ", i64 0\n",i->imm);
      else fprintf(o,"add i%u %%p%" PRIu64 ", 0\n",t.bits,i->imm);
      return NULL;
    case CIR_LOCAL:
      if(!a&&!c&&id&&t.kind==CIR_PTR)return NULL; /* allocated once in LLVM entry */
      break;
    case CIR_CONST:
      if(a||c||!id)break;
      prefix(o,id);
      if(t.kind==CIR_PTR)fprintf(o,"inttoptr i64 %" PRIu64 " to ptr\n",i->imm);
      else fprintf(o,"add i%u 0, %" PRIu64 "\n",t.bits,mask(t,i->imm));
      return NULL;
    case CIR_SYMBOL:
      if(a||c||!id||t.kind!=CIR_PTR||!nameok(i->sym))break;
      prefix(o,id);fputs("getelementptr i8, ptr ",o);cir_llvm_print_symbol(o,i->sym);
      fprintf(o,", i64 %" PRIu64 "\n",i->sym_imm);return NULL;
    case CIR_CAST:
      if(!a||c||!id)break;
      cast(w,id,t,a,ta);return NULL;
    case CIR_LOAD:
      if(!a||c||!id||ta.kind!=CIR_PTR)break;
      if(isbool(t)){tmp=++w->tmp;fprintf(o,"  %%t%u = ",tmp);}
      else prefix(o,id);
      fprintf(o,"load %s",t.flags&CIR_VOLATILE?"volatile ":"");
      if(tmp)fputs("i8",o);else ty(o,t);
      fprintf(o,", ptr %%v%u, align 1\n",a);
      if(tmp)fprintf(o,"  %%v%u = icmp ne i8 %%t%u, 0\n",id,tmp);
      return NULL;
    case CIR_STORE:
      if(!a||!c||id||ta.kind!=CIR_PTR||!sametype(t,tc))break;
      if(isbool(t)){tmp=++w->tmp;fprintf(o,"  %%t%u = zext i1 %%v%u to i8\n",tmp,c);}
      fprintf(o,"  store %s",t.flags&CIR_VOLATILE?"volatile ":"");
      if(tmp)fprintf(o,"i8 %%t%u",tmp);else{ty(o,t);fprintf(o," %%v%u",c);}
      fprintf(o,", ptr %%v%u, align 1\n",a);return NULL;
    case CIR_CALL:{
      size_t n=cir_nargs(i);const CirType *p=cir_arg_types(i);
      for(size_t j=0;j<n;j++){
        CirId v=cir_arg(i,j);
        if(!v||!use(w,v,b,at)||!sameabi(w->v[v].type,p[j]))return fail(f,"invalid LLVM call argument");
      }
      if(!i->sym&&ta.kind!=CIR_PTR)return fail(f,"indirect callee must be a pointer");
      prefix(o,id);fputs("call ",o);result_ty(o,t);fputc(' ',o);
      if(i->sym)cir_llvm_print_symbol(o,i->sym);else fprintf(o,"%%v%u",a);
      fputc('(',o);
      for(size_t j=0;j<n;j++){
        if(j)fputs(", ",o);
        param_ty(o,p[j]);fprintf(o," %%v%u",cir_arg(i,j));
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
      fprintf(o,"icmp %s ",cmp[i->op-CIR_EQ][isunsigned(ta)]);ty(o,ta);fprintf(o," %%v%u, %%v%u\n",a,c);
      if(tmp)fprintf(o,"  %%v%u = zext i1 %%t%u to i%u\n",id,tmp,t.bits);
      return NULL;
    }
    case CIR_NEG:case CIR_BNOT:
      if(!a||c||!id||t.kind!=CIR_INT||!sametype(t,ta))break;
      if(i->op==CIR_NEG)fprintf(o,"  %%v%u = sub i%u 0, %%v%u\n",id,t.bits,a);
      else fprintf(o,"  %%v%u = xor i%u %%v%u, -1\n",id,t.bits,a);
      return NULL;
    case CIR_ADD:op="add";goto binary;
    case CIR_SUB:op="sub";goto binary;
    case CIR_MUL:op="mul";goto binary;
    case CIR_DIV:op=isunsigned(t)?"udiv":"sdiv";goto binary;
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
      if(!a||!c||!id||t.kind!=CIR_INT||!sametype(t,ta)||!sametype(ta,tc))break;
      fprintf(o,"  %%v%u = %s i%u %%v%u, %%v%u\n",id,op,t.bits,a,c);return NULL;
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
  for(size_t p=0;p<f->nparams;p++){
    if(p)fputs(", ",o);
    param_ty(o,f->params[p]);fprintf(o," %%p%zu",p);
  }
  fputc(')',o);if(f->alignment>1)fprintf(o," align %u",f->alignment);
  fputs(" {\nentry:\n",o);
  for(size_t b=0;b<f->len;b++)for(size_t k=0;k<f->blocks[b].len;k++){
    const CirInst *i=&f->blocks[b].inst[k];
    if(i->op==CIR_LOCAL)fprintf(o,"  %%v%u = alloca i8, i64 %" PRIu64 ", align %" PRIu64 "\n",i->id,i->imm,i->hi);
  }
  fputs("  br label %bb1\n",o);
  for(size_t b=0;b<f->len&&!why;b++){
    fprintf(o,"bb%zu:\n",b+1);
    for(size_t k=0;k<f->blocks[b].len&&!why;k++)why=inst(&w,&f->blocks[b].inst[k],(unsigned)b+1,k);
  }
  free(w.v);if(why)return why;
  fputs("}\n\n",o);return NULL;
}
const char *cir_emit_llvm(FILE *o,const CirModule *m){
  if(!o||!m||m->len>SYMBOLS)return "missing or oversized LLVM CIR module";
  if(m->kernel_image||m->file_asm.len||m->nlinks)
    return "LLVM CIR backend does not support kernel mode, file assembly, weak references or aliases";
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
    const Symbol *s=ns+j;const CirInst *i=s->decl;if(!i)continue;
    fputs("declare ",o);put_visibility(o,visibility(m,s->name));result_ty(o,i->type);fputc(' ',o);cir_llvm_print_symbol(o,s->name);fputc('(',o);
    for(size_t k=0;k<cir_nargs(i);k++){if(k)fputs(", ",o);param_ty(o,cir_arg_types(i)[k]);}
    fputs(")\n",o);
  }
  free(ns);
  if(!why)for(size_t j=0;j<m->len&&!why;j++)why=function(o,m,m->fns[j]);
  return why?why:ferror(o)?"cannot write LLVM IR":NULL;
}
