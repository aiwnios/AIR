/* Legalize extended precision after C-IR validation on x86-64 SysV.
 * AIR lacks an x87 scalar. A live extended value therefore has its own
 * 10-byte payload in frame storage, never a rounded binary64 surrogate.
 * Native helpers below are emitted only for operations actually present. */
#define _POSIX_C_SOURCE 200809L
#include "cir.h"
#include <float.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
  CirModule *m;
  CirFn *f;
  CirId block;
  SrcLoc at;
  CirType *types;
  unsigned *serial;
  Strs *emitted;
} XL;
static const CirType pt = {
  .kind = CIR_PTR, .bits = 64, .size = 8, .align = 8, .flags = CIR_UNSIGNED
};
static const CirType vo = {.kind = CIR_VOID, .align = 1};
static const CirType boolean = {
  .kind = CIR_INT, .bits = 1, .size = 1, .align = 1,
  .flags = CIR_BOOL | CIR_UNSIGNED
};
static const CirType blob = {
  .kind = CIR_AGG, .bits = 80, .size = 10, .align = 1
};
static bool ext(CirType t) {
  return t.kind == CIR_FLOAT && t.bits == 80;
}
static char *format(const char *fmt,...) {
  va_list a, b;
  va_start(a,fmt);
  va_copy(b,a);
  int n = vsnprintf(NULL,0,fmt,b);
  va_end(b);
  if (n<0)abort();
  char *s = fe_alloc((size_t)n+1);
  vsnprintf(s,(size_t)n+1,fmt,a);
  va_end(a);
  return s;
}
static void asmline(XL *x,const char *s) {
  /* Earlier file-scope asm may have chosen Intel syntax. */
  fe_strpush(&x->m->file_asm,format(".text\n.code64\n.att_syntax prefix\n%s",s));
}
static const char *freshname(XL *x,const char *base) {
  return format(".Lc23_x87_%s_%u",base,++*x->serial);
}
static bool once(XL *x,const char *s) {
  for (size_t j=0;j<x->emitted->len;j++)if (!strcmp(s,x->emitted->data[j]))return false;
  fe_strpush(x->emitted,s);
  return true;
}
static CirId push(XL *x,CirInst i,CirId keep) {
  i.loc = x->at;
  CirId id = cir_push(x->f,x->block,i);
  if (keep) {
    CirBlock *b = &x->f->blocks[x->block-1];
    if (!id)fe_error(x->at,"x87 legalization dropped result %u",keep);
    b->inst[b->len-1].id = keep;
    --x->f->next_id;
    return keep;
  }
  return id;
}
static CirId local(XL *x,unsigned size,CirId id) {
  return push(x,(CirInst){.op=CIR_LOCAL,.type=pt,.imm=size,.hi=16},id);
}
static void copy(XL *x,CirId dst,CirId src,uint16_t flags) {
  CirType t = blob;
  t.flags |= (flags&CIR_VOLATILE);
  push(x,(CirInst){.op=CIR_COPY,.type=t,.a=dst,.b=src},0);
}
static CirId call_typed(XL *x,const char *s,CirType t,const CirId *args,
                        const CirType *arg_types,size_t count,CirId id) {
  CirCall *c = arg_types ? cir_call_typed_args(args,arg_types,count) :
  cir_call_uniform_args(args,pt,count);
  return push(x,(CirInst){.op=CIR_CALL,.type=t,.sym=s,.call=c},id);
}
static CirId call(XL *x,const char *s,CirType t,const CirId *args,size_t count,CirId id) {
  return call_typed(x,s,t,args,NULL,count,id);
}
static bool more64(CirType t) {
  return t.kind != CIR_FLOAT && t.bits > 64;
}
static void scalar_only(XL *x,CirType t) {
  if (t.kind==CIR_AGG||more64(t)||(t.kind==CIR_FLOAT&&!ext(t)&&t.bits!=32&&t.bits!=64))
  fe_error(x->at,"x87 ABI: unsupported argument/return kind %d (%u bits)",t.kind,t.bits);
}
static const char *basic(XL *x,const char *key,const char *body) {
  const char *name = format(".Lc23_x87_%s",key);
  if (once(x,name))asmline(x,format(".text\n.p2align 3\n%s:\n%s\nret\n",name,body));
  return name;
}
static const char *pow2(XL *x,int p) {
  const char *n = format(".Lc23_x87_pow2_%d",p);
  if (once(x,n))asmline(x,format(".pushsection .rodata\n.p2align 4\n%s:\n.quad 0x8000000000000000\n.short %u\n.zero 6\n.popsection",n,16383+p));
  return n;
}
#include "cir_x87_wide.inc"
static const char *from_scalar(XL *x,CirType t) {
  scalar_only(x,t);
  if (t.kind==CIR_FLOAT) {
    if (t.bits==32)return basic(x,"from_f32","sub $8,%rsp\nmovss %xmm0,(%rsp)\nflds (%rsp)\nfstpt (%rdi)\nadd $8,%rsp");
    return basic(x,"from_f64","sub $8,%rsp\nmovsd %xmm0,(%rsp)\nfldl (%rsp)\nfstpt (%rdi)\nadd $8,%rsp");
  }
  if (t.kind!=CIR_INT)fe_error(x->at,"x87 conversion from nonnumeric value");
  if ((t.flags&CIR_UNSIGNED)&&t.bits==64)
  return basic(x,"from_u64",format("push %%rsi\nfildq (%%rsp)\ntest %%rsi,%%rsi\njns 1f\nfldt %s(%%rip)\nfaddp\n1: fstpt (%%rdi)\nadd $8,%%rsp",pow2(x,64)));
  if (!(t.flags&CIR_BOOL)&&t.bits==32)
  return (t.flags&CIR_UNSIGNED)
      ? basic(x,"from_u32","mov %esi,%esi\npush %rsi\nfildq (%rsp)\nfstpt (%rdi)\nadd $8,%rsp")
  : basic(x,"from_i32","movslq %esi,%rsi\npush %rsi\nfildq (%rsp)\nfstpt (%rdi)\nadd $8,%rsp");
  return basic(x,"from_i64","push %rsi\nfildq (%rsp)\nfstpt (%rdi)\nadd $8,%rsp");
}
/* The x86-64 baseline predates SSE3 FISTTP. Use only the original x87
   conversion, temporarily controlling rounding and restoring it afterwards. */
static const char trunc_qword[] =
    "sub $16,%rsp\nfnstcw 8(%rsp)\nmovzwl 8(%rsp),%eax\n"
"or $0x0c00,%eax\nmovw %ax,10(%rsp)\nfldcw 10(%rsp)\n"
"fistpq (%rsp)\nfldcw 8(%rsp)\nmov (%rsp),%rax\nadd $16,%rsp";
static const char *to_scalar(XL *x,CirType t) {
  scalar_only(x,t);
  if (t.kind==CIR_FLOAT) {
    if (t.bits==32)return basic(x,"to_f32","sub $8,%rsp\nfldt (%rdi)\nfstps (%rsp)\nmovss (%rsp),%xmm0\nadd $8,%rsp");
    return basic(x,"to_f64","sub $8,%rsp\nfldt (%rdi)\nfstpl (%rsp)\nmovsd (%rsp),%xmm0\nadd $8,%rsp");
  }
  if (t.kind!=CIR_INT)fe_error(x->at,"x87 conversion to nonnumeric value");
  if (t.flags&CIR_BOOL)return basic(x,"truth","fldz\nfldt (%rdi)\nfucomip %st(1),%st\nfstp %st(0)\nsetne %al\nsetp %dl\norb %dl,%al\nmovzbl %al,%eax");
  if ((t.flags&CIR_UNSIGNED)&&t.bits==64) {
    const char *n = pow2(x,63);
    return basic(x,"to_u64",format(
      "xor %%edx,%%edx\nfldt (%%rdi)\nfldt %s(%%rip)\nfucomip %%st(1),%%st\nja 1f\n"
      "fldt %s(%%rip)\nfsubrp %%st,%%st(1)\nmovabs $0x8000000000000000,%%rdx\n"
      "1:\n%s\nor %%rdx,%%rax",n,n,trunc_qword));
  }
  return basic(x,"to_i64",format("fldt (%%rdi)\n%s",trunc_qword));
}
static const char *arithmetic(XL *x,CirOp op) {
  const char *name = op == CIR_ADD ? "add" : op == CIR_SUB
      ? "sub" : op == CIR_MUL ? "mul" : "div";
  const char *ins = op == CIR_ADD ? "faddp" : op == CIR_SUB
      ? "fsubrp" : op == CIR_MUL ? "fmulp" : "fdivrp";
  return basic(x,name,format("fldt (%%rsi)\nfldt (%%rdx)\n%s %%st,%%st(1)\nfstpt (%%rdi)",ins));
}
static const char *comparison(XL *x,CirOp op) {
  const char *cc = op == CIR_EQ ? "e" : op == CIR_NE ? "ne" : op == CIR_LT
      ? "b" : op == CIR_LE ? "be" : op == CIR_GT ? "a" : "ae";
  const char *nan = op == CIR_NE
      ? "setp %dl\norb %dl,%al" : "setnp %dl\nandb %dl,%al";
  return basic(x,format("cmp_%s",cc),format("fldt (%%rsi)\nfldt (%%rdi)\nfucomip %%st(1),%%st\nfstp %%st(0)\nset%s %%al\n%s\nmovzbl %%al,%%eax",cc,nan));
}
static void constant(XL *x,const CirInst *i) {
#if LDBL_MANT_DIG == 64 && defined(__x86_64__)
  unsigned char *b = fe_alloc(16);
  memset(b,0,16);
  memcpy(b,&i->imm,8);
  memcpy(b+8,&i->hi,2);
  const char *name = freshname(x,"literal");
  cir_add_data(x->m,(CirData){.name=name,.size=16,.align=16,.internal=true,.readonly=true,.bytes=b});
  push(x,(CirInst){.op=CIR_SYMBOL,.type=pt,.sym=name},i->id);
#else
  fe_error(i->loc,"native extended literal encoding needs the x87 host format");
#endif
}
/* This is an address-carried value in legalized CIR, not in C. The same
 * ABI classifier used for other AIR parameters handles its aligned memory
 * slot alongside integer/SSE/register pairs and optional sret pointers. */
static const CirType x87_abi = {
  .kind = CIR_AGG, .bits = 80, .size = 16, .align = 16,
  .flags = CIR_BY_MEMORY, .abi = CIR_ABI_X87
};

#include "cir_quad.inc"

static void boundary_call(XL *x,const CirInst *i) {
  CirInst legal = *i;
  size_t nargs = cir_nargs(i);
  const CirId *args = cir_args(i);
  const CirType *arg_types = cir_arg_types(i);
  bool any = false;
  for (size_t n=0;n<nargs&&!any;n++) {
    CirType t = arg_types ? arg_types[n] : x->types[args[n]];
    any = soft(t);
  }
  if (any) {
    CirCall *nc = cir_call_alloc(nargs,cir_nfixed(i),true);
    memcpy(nc->args,args,nargs*sizeof(*nc->args));
    for (size_t n=0;n<nargs;n++) {
      CirType t = arg_types ? arg_types[n] : x->types[args[n]];
      nc->arg_types[n] = abi_type(t);
    }
    legal.call = nc;
  }
  legal.type = abi_type(i->type);
  push(x,legal,i->id);
}

static void rewrite(XL *x,const CirInst *i) {
  x->at = i->loc;
  CirType t = i->type, a = i->a ? x->types[i->a] : vo;
  if (i->op==CIR_PARAM&&soft(t)) {
    CirInst param = *i;
    param.type = abi_type(t);
    push(x,param,i->id);
    return;
  }
  if (i->op==CIR_RETURN) {
    push(x,*i,0);
    return;
  }
  if (i->op==CIR_CALL) {
    boundary_call(x,i);
    return;
  }
  if (quad_rewrite(x,i,a))return;
  if (i->op==CIR_FCONST&&ext(t)) {
    constant(x,i);
    return;
  }
  if (ext(t)&&(t.flags&CIR_ATOMIC)&&(i->op==CIR_LOAD||i->op==CIR_STORE))
  fe_error(x->at,"atomic long double requires 16-byte atomic object lowering");
  if (i->op==CIR_LOAD&&ext(t)) {
    CirId dst = local(x,16,i->id);
    copy(x,dst,i->a,t.flags);
    return;
  }
  if (i->op==CIR_STORE&&ext(t)) {
    copy(x,i->a,i->b,t.flags);
    return;
  }
  if (i->op==CIR_CAST&&ext(t)) {
    CirId dst = local(x,16,i->id);
    if (ext(a))copy(x,dst,i->a,0);
    else if (xwide(a))xwide_cast_to_ext(x,dst,i->a,a);
    else call_typed(x,from_scalar(x,a),vo,(CirId[]){dst,i->a},(CirType[]){pt,a},2,0);
    return;
  }
  if (i->op==CIR_CAST&&ext(a)) {
    if (xwide(t))xwide_cast_from_ext(x,i->a,t,i->id);
    else call(x,to_scalar(x,t),t,(CirId[]){i->a},1,i->id);
    return;
  }
  if (ext(t)&&(i->op==CIR_ADD||i->op==CIR_SUB||i->op==CIR_MUL||i->op==CIR_DIV)) {
    CirId dst = local(x,16,i->id);
    call(x,arithmetic(x,i->op),vo,(CirId[]){dst,i->a,i->b},3,0);
    return;
  }
  if (ext(t)&&i->op==CIR_NEG) {
    CirId dst = local(x,16,i->id);
    call(x,basic(x,"neg","fldt (%rsi)\nfchs\nfstpt (%rdi)"),vo,(CirId[]){dst,i->a},2,0);
    return;
  }
  if (ext(a)&&i->op>=CIR_EQ&&i->op<=CIR_GE) {
    call(x,comparison(x,i->op),t,(CirId[]){i->a,i->b},2,i->id);
    return;
  }
  if (i->op==CIR_BRANCH&&ext(a)) {
    CirInst br = *i;
    br.a = call(x,to_scalar(x,boolean),boolean,(CirId[]){i->a},1,0);
    push(x,br,0);
    return;
  }
  if (ext(t)||ext(a))fe_error(x->at,"unsupported x87 CIR operation %u",i->op);
  push(x,*i,i->id);
}
bool cir_lower_x87(CirModule *m, bool *touched) {
  bool rewritten = false;
  unsigned serial = 0;
  Strs helpers = {0};
  for (size_t k=0;k<m->len;k++) {
    CirFn *f = m->fns[k];
    bool need = soft(f->result);
    for (size_t j=0;j<f->nparams;j++)if (soft(f->params[j]))need = true;
    for (size_t j=0;j<f->len&&!need;j++)for (size_t n=0;n<f->blocks[j].len;n++)if (soft(f->blocks[j].inst[n].type)||(f->blocks[j].inst[n].op==CIR_VA_ARG&&soft(*f->blocks[j].inst[n].va_type)))need =
        true;
    if (!need)continue;
    rewritten = true;
    if (touched)touched[k] = true;
    CirFn old = *f;
    CirType *types = fe_alloc(old.next_id*sizeof(*types));
    memset(types,0,old.next_id*sizeof(*types));
    for (size_t j=0;j<old.len;j++)for (size_t n=0;n<old.blocks[j].len;n++) {
      CirInst *i = &old.blocks[j].inst[n];
      if (i->id)types[i->id] = i->type;
    }
    XL x = {
      .m = m, .f = f, .types = types, .serial = &serial, .emitted = &helpers,
      .at = old.len
      && old.blocks[0].len ? old.blocks[0].inst[0].loc : (SrcLoc){0}
    };
    f->blocks = NULL;
    f->cap = f->len = 0;
    for (size_t j=0;j<old.len;j++)cir_block(f);
    f->result = abi_type(f->result);
    for (size_t j=0;j<f->nparams;j++)f->params[j] = abi_type(f->params[j]);
    for (size_t j=0;j<old.len;j++) {
      x.block = (CirId)j+1;
      for (size_t n=0;n<old.blocks[j].len;n++)rewrite(&x,&old.blocks[j].inst[n]);
      free(old.blocks[j].inst);
    }
    free(old.blocks);
    free(types);
  }
  free(helpers.data);
  return rewritten;
}
