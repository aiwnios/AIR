#include "cir.h"
#include "air/scalar_storage.h"
#include "air/x64_bmi.h"
#include <limits.h>
#include <stdlib.h>
#include <string.h>

static void *grow(void *old, size_t *cap, size_t count, size_t width) {
  if (count < *cap) return old;
  if (*cap > SIZE_MAX / 2 || !width) fe_error((SrcLoc){0}, "CIR: vector capacity overflow");
  size_t n = *cap ? *cap * 2 : 8;
  if (n > SIZE_MAX / width) fe_error((SrcLoc){0}, "CIR: vector size overflow");
  void *p = realloc(old, n * width);
  if (!p) fe_error((SrcLoc){0}, "CIR: out of memory");
  *cap = n;
  return p;
}

CirType cir_type(const Type *t) {
  if (!t) return (CirType){.kind=CIR_VOID,.bits=0,.size=0,.align=1,.flags=0};
  CirKind k;
  if (t->kind == TY_VOID) k = CIR_VOID;
  else if (t->kind == TY_FLOAT) k = CIR_FLOAT;
  else if (t->kind == TY_PTR || t->kind == TY_NULLPTR || t->kind == TY_FN) k = CIR_PTR;
  else if (t->kind == TY_INT || t->kind == TY_ENUM || t->kind == TY_BOOL || t->kind == TY_POSIT) k = CIR_INT;
  else k = CIR_AGG;
  /* The parser has already checked posit semantics and kept the ABI local.
     Only its opaque register/storage representation enters native CIR. */
  unsigned lanes[2]={0};
  bool by_memory=false;
  if(k==CIR_AGG){
    bool abi_ok=fe_reflect_abi(t,lanes);
    by_memory=fe_reflect_abi_memory(t)||!abi_ok;
  }
  bool sse128=lanes[0]==AIR_REFLECT_ABI_SSE&&lanes[1]==AIR_REFLECT_ABI_SSEUP;
  /* A union can merge the low eightbyte with an INTEGER alternative.
     An orphan SSEUP then gets its own SSE slot (psABI post-merge cleanup). */
  if(lanes[1]==AIR_REFLECT_ABI_SSEUP)lanes[1]=AIR_REFLECT_ABI_SSE;
  bool x87=lanes[0]==AIR_REFLECT_ABI_X87&&lanes[1]==AIR_REFLECT_ABI_X87UP;
  bool complex_x87=t->kind==TY_COMPLEX&&t->base->bits==80&&t->base->size==16;
  /* Only a top-level complex x87 value gets the two-register result.
     A struct/union containing one is a normal memory-class aggregate. */
  if(!x87&&(lanes[0]>=AIR_REFLECT_ABI_X87||lanes[1]>=AIR_REFLECT_ABI_X87))by_memory=true;
  /* A complete X87/X87UP pair is passed on the stack, but returned in ST0.
     CIR_ABI_X87 encodes that whole result, not a packed per-lane class. */
  unsigned abi=complex_x87?CIR_ABI_COMPLEX_X87:by_memory?0:x87?CIR_ABI_X87:sse128?CIR_ABI_SSE128:lanes[0]|(lanes[1]<<2);
  return (CirType){
    .kind = (uint8_t)k,
    .flags = (uint8_t)(((t->uns || t->kind==TY_POSIT) ? CIR_UNSIGNED : 0) | (t->is_volatile ? CIR_VOLATILE : 0) |
                       (t->is_atomic ? CIR_ATOMIC : 0) | (fe_is_bool(t) ? CIR_BOOL : 0) |
                       (by_memory||x87 ? CIR_BY_MEMORY : 0) |
                       (k==CIR_FLOAT&&t->float_family==FE_FLOAT_BF16 ? CIR_BFLOAT16 : 0)),
    .abi = (uint8_t)abi,
    .bits = k == CIR_PTR ? fe_pointer_width() : t->bits,
    .size = k == CIR_PTR ? fe_pointer_width() / 8 : t->size,
    .align = k == CIR_PTR ? fe_pointer_width() / 8 : t->align};
}
CirFn *cir_function(CirModule *m, const char *name, CirType result,
                    const CirType *params, size_t nparams, bool internal, bool variadic) {
  CirFn *f = fe_alloc(sizeof *f);
  *f = (CirFn){.name=name, .result=result, .nparams=nparams,
    .internal=internal, .variadic=variadic, .next_id=1};
  if (nparams > SIZE_MAX / sizeof *params) fe_error((SrcLoc){0},"CIR: too many parameters");
  if (nparams) {
    f->params=fe_alloc(nparams * sizeof *params);
    memcpy(f->params,params,nparams * sizeof *params);
  }
  m->fns=grow(m->fns,&m->cap,m->len,sizeof *m->fns);
  m->fns[m->len++]=f;
  return f;
}
CirId cir_block(CirFn *f) {
  if (f->len >= UINT_MAX) fe_error((SrcLoc){0}, "CIR: too many blocks");
  f->blocks=grow(f->blocks,&f->cap,f->len,sizeof *f->blocks);
  f->blocks[f->len++]=(CirBlock){0};
  return (CirId)f->len;
}
static bool terminator(CirOp op) {
  return (op>=CIR_JUMP&&op<=CIR_UNREACHABLE)||op==CIR_INDIRECT_JUMP||op==CIR_SWITCH||op==CIR_SOURCE_UNREACHABLE;
}
/* A block which starts with a terminator is already closed; only entry
   locals may be inserted before an existing terminator. Load/local-leading
   blocks usually grow beyond four instructions on real C translation units.
   Keep the old small reserve for other shapes. */
static size_t first_block_capacity(CirId block,CirOp first){
  if(block!=1&&terminator(first))return 1;
  return first==CIR_LOAD||first==CIR_LOCAL?8:4;
}

/* Narrow exact source coercions, not inferred from CirType. Two ordinary
 * named fields at offsets 0/8; no bitfields, nested/packed/qualified layouts.
 * Size/alignment/class are rechecked at the LLVM adapter boundary. */
unsigned char cir_llvm_shape(const Type *t) {
  if(!t||t->kind!=TY_STRUCT||t->incomplete||t->size!=16||t->align!=8||
     t->is_volatile||t->is_atomic||t->address_space||t->transparent_union||
     (t->tag_attrs&&t->tag_attrs->packed))return CIR_LLVM_SHAPE_NONE;
  const Field *a=t->fields,*b=a?a->next:NULL;
  if(!a||!b||b->next||!a->name||!b->name||a->offset||b->offset!=8||
     a->pending.bit||b->pending.bit||a->bit_width||b->bit_width||
     a->bit_offset||b->bit_offset||a->pending.packed||b->pending.packed)return CIR_LLVM_SHAPE_NONE;
  const Type *x=a->type,*y=b->type;
  if(x->is_volatile||x->is_atomic||x->address_space||y->is_volatile||y->is_atomic||y->address_space)
    return CIR_LLVM_SHAPE_NONE;
  bool xi=x->kind==TY_INT&&x->size==8&&x->bits==64&&x->align==8;
  bool yi=y->kind==TY_INT&&y->size==8&&y->bits==64&&y->align==8;
  bool y32=y->kind==TY_INT&&y->size==4&&y->bits==32&&y->align==4;
  if(xi&&yi)return CIR_LLVM_SHAPE_PAIR;
  if(xi&&y32)return CIR_LLVM_SHAPE_I64_I32;
  if(x->kind==TY_PTR&&x->size==8&&x->align==8&&y32)return CIR_LLVM_SHAPE_PTR_I32;
  return CIR_LLVM_SHAPE_NONE;
}
uint32_t cir_llvm_call_shapes(CirModule *m,const unsigned char *shapes,size_t n) {
  if(m->llvm_ncall_shapes>=UINT32_MAX)fe_error((SrcLoc){0},"too many LLVM call ABI descriptors");
  unsigned char *copy=fe_alloc(n);memcpy(copy,shapes,n);
  m->llvm_call_shapes=grow(m->llvm_call_shapes,&m->llvm_call_shape_cap,m->llvm_ncall_shapes,sizeof *m->llvm_call_shapes);
  m->llvm_call_shapes[m->llvm_ncall_shapes++]=(CirLLVMCallShape){copy,n};
  return (uint32_t)m->llvm_ncall_shapes;
}
CirCall *cir_call_alloc(size_t nargs, size_t nfixed, bool with_types) {
  if (nargs > UINT32_MAX || nfixed > nargs) fe_error((SrcLoc){0}, "CIR: too many call arguments");
  if (!nargs) return NULL;
  /* Pack CirCall header, optional CirType array, and CirId array into one allocation. */
  if (with_types && nargs > SIZE_MAX / sizeof(CirType))
    fe_error((SrcLoc){0}, "CIR: call argument table overflow");
  size_t types_bytes = with_types ? nargs * sizeof(CirType) : 0;
  if (types_bytes > SIZE_MAX - sizeof(CirCall) ||
      nargs > (SIZE_MAX - sizeof(CirCall) - types_bytes) / sizeof(CirId))
    fe_error((SrcLoc){0}, "CIR: call argument table overflow");
  size_t total = sizeof(CirCall) + types_bytes + nargs * sizeof(CirId);
  char *raw = fe_alloc(total);
  CirCall *c = (CirCall *)raw;
  char *p = raw + sizeof(CirCall);
  if (with_types) {
    c->arg_types = (CirType *)p;
    p += types_bytes;
  }
  c->args = (CirId *)p;
  c->nargs = (unsigned)nargs;
  c->nfixed = (unsigned)nfixed;
  c->native_ieee_fma = false;
  c->contracted_expression = false;
  return c;
}
CirId cir_push(CirFn *f, CirId block, CirInst inst) {
  if (!block || block>f->len) fe_error(inst.loc,"CIR: invalid block");
  CirBlock *b=&f->blocks[block-1];
  if (b->len && terminator(b->inst[b->len-1].op))
    fe_error(inst.loc,"CIR: instruction after terminator");
  bool value=inst.type.kind!=CIR_VOID && inst.op!=CIR_STORE && inst.op!=CIR_COPY && !terminator(inst.op);
  if (value && f->next_id==UINT_MAX) fe_error(inst.loc,"CIR: too many values");
  inst.id=value ? f->next_id++ : 0;
  if(b->len==b->cap){
    size_t n=b->cap?b->cap*2:first_block_capacity(block,inst.op);
    if(b->cap>SIZE_MAX/2||n>SIZE_MAX/sizeof *b->inst)fe_error(inst.loc,"CIR: vector size overflow");
    void *p=realloc(b->inst,n*sizeof *b->inst);
    if(!p)fe_error(inst.loc,"CIR: out of memory");
    b->inst=p;b->cap=n;
  }
  b->inst[b->len++]=inst;
  return inst.id;
}
/* Hoist fixed-size CIR_LOCAL allocations into entry block 1 (before its
 * terminator, if already closed) so locals from inlined helpers and inner
 * blocks qualify for entry-block mem2reg (promote_entry_locals) and frame
 * rematerialization instead of staying pinned to stack memory in loops. */
CirId cir_push_entry_local(CirFn *f, CirInst inst) {
  if (!f->len) fe_error(inst.loc,"CIR: invalid entry block");
  CirBlock *b=&f->blocks[0];
  if (f->next_id==UINT_MAX) fe_error(inst.loc,"CIR: too many values");
  inst.id=f->next_id++;
  if(b->len==b->cap){
    size_t n=b->cap?b->cap*2:first_block_capacity(1,inst.op);
    if(b->cap>SIZE_MAX/2||n>SIZE_MAX/sizeof *b->inst)fe_error(inst.loc,"CIR: vector size overflow");
    void *p=realloc(b->inst,n*sizeof *b->inst);
    if(!p)fe_error(inst.loc,"CIR: out of memory");
    b->inst=p;b->cap=n;
  }
  if (b->len && terminator(b->inst[b->len-1].op)) {
    b->inst[b->len]=b->inst[b->len-1];
    b->inst[b->len-1]=inst;
    b->len++;
  } else {
    b->inst[b->len++]=inst;
  }
  return inst.id;
}
/* Reuse the existing branch/forwarder discovery for explicitly marked
 * source UB. Legacy CIR used CIR_UNREACHABLE for both traps and source UB;
 * retain that legacy policy only when the distinct source option is off.
 * In source-only mode, a real CIR_UNREACHABLE trap can never authorize a fold.
 * Keep the original label/indirect-jump restrictions and condition values. */
static void cir_optimize_unreachable_branches_policy(CirModule *m,bool source_only) {
  for (size_t fi=0; fi<m->len; fi++) {
    CirFn *f=m->fns[fi];
    if (!f || f->len<2) continue;
    bool skip=false;
    for (size_t b=0; b<f->len && !skip; b++) {
      const CirBlock *blk=&f->blocks[b];
      for (size_t k=0; k<blk->len; k++)
        if (blk->inst[k].op==CIR_LABEL_MARK || blk->inst[k].op==CIR_INDIRECT_JUMP)
          { skip=true; break; }
    }
    if (skip) continue;
    unsigned char *trap=calloc(f->len, 1);
    if (!trap) continue;
    for (size_t b=0; b<f->len; b++) {
      const CirBlock *blk=&f->blocks[b];
      /* Preserve upstream explicit-trap subop when using the legacy path;
       * experimental source-only folding consumes exclusively the typed marker. */
      if (blk->len==1 && (source_only?blk->inst[0].op==CIR_SOURCE_UNREACHABLE:
          blk->inst[0].op==CIR_UNREACHABLE && !blk->inst[0].subop)) trap[b]=1;
    }
    for (int pass=0; pass<3; pass++) {
      bool prop=false;
      for (size_t b=0; b<f->len; b++) {
        if (trap[b]) continue;
        const CirBlock *blk=&f->blocks[b];
        if (blk->len==1 && blk->inst[0].op==CIR_JUMP &&
            blk->inst[0].yes>=1 && blk->inst[0].yes<=f->len &&
            trap[blk->inst[0].yes-1]) {
          trap[b]=1; prop=true;
        }
      }
      if (!prop) break;
    }
    for (size_t b=0; b<f->len; b++) {
      CirBlock *blk=&f->blocks[b];
      if (!blk->len) continue;
      CirInst *t=&blk->inst[blk->len-1];
      if (t->op!=CIR_BRANCH) continue;
      bool y=t->yes>=1 && t->yes<=f->len && trap[t->yes-1];
      bool n=t->no>=1 && t->no<=f->len && trap[t->no-1];
      if (y && !n) {
        t->op=CIR_JUMP; t->yes=t->no; t->no=0; t->a=0;
        if(source_only)f->early_source_assumes++;
      } else if (n && !y) {
        t->op=CIR_JUMP; t->no=0; t->a=0;
        if(source_only)f->early_source_assumes++;
      }
    }
    free(trap);
  }
}
void cir_optimize_unreachable_branches(CirModule *m){cir_optimize_unreachable_branches_policy(m,false);}
void cir_optimize_source_unreachable_branches(CirModule *m){cir_optimize_unreachable_branches_policy(m,true);}
void cir_add_data(CirModule *m, CirData data) {
  m->data=grow(m->data,&m->datacap,m->ndata,sizeof *m->data);
  m->data[m->ndata++]=data;
}
void cir_add_link(CirModule *m, CirLink link) {
  m->links=grow(m->links,&m->linkcap,m->nlinks,sizeof *m->links);
  m->links[m->nlinks++]=link;
}
const CirVisibility *cir_symbol_visibility(const CirModule *m,const char *name) {
  for(size_t i=0;i<m->nvisibility;i++)if(!strcmp(m->visibility[i].name,name))return &m->visibility[i];
  return NULL;
}
void cir_add_visibility(CirModule *m,CirVisibility attr,SrcLoc loc) {
  for(size_t i=0;i<m->nvisibility;i++)if(!strcmp(m->visibility[i].name,attr.name)){
    if(m->visibility[i].visibility!=attr.visibility)
      fe_error(loc,"conflicting visibility for ELF symbol '%s'",attr.name);
    m->visibility[i].weak_undefined|=attr.weak_undefined;
    return;
  }
  m->visibility=grow(m->visibility,&m->visibilitycap,m->nvisibility,sizeof *m->visibility);
  m->visibility[m->nvisibility++]=attr;
}
static const char *const cir_op_names[]={
    "param","const","fconst","local","symbol","load","store","copy","cast",
    "add","sub","mul","div","mod","shl","shr","and","or","xor","neg","bnot",
    "eq","ne","lt","le","gt","ge","ptradd","call","jump","branch","return","unreachable","asm","bit_intrinsic","va_start","va_copy","va_end","va_arg",
    "stack_save","stack_restore","vla_alloc","atomic","tls_addr","overflow","label_mark","label_addr","indirect_jump","frame_address","return_address","alloca","switch",
    "vector_cmp","vector_movemask","vector_shr_bytes","x64_crc32","gnu_setjmp","gnu_longjmp","vector_bitwise","x64_bmi","vector_movntdq","x64_pause","source_unreachable"};

/* CIR has dense, stable opcode IDs. Retain the entire accepted range without
   fetching an unrelated diagnostic string for every verified instruction. */
enum { CIR_OP_NAMES = sizeof cir_op_names / sizeof *cir_op_names };
_Static_assert(CIR_OP_NAMES == CIR_SOURCE_UNREACHABLE + 1, "CIR opcode names lost wire order");
static bool cir_op_known(CirOp op) {
  return (unsigned)op < CIR_OP_NAMES;
}
static const char *opname(CirOp op) {
  return cir_op_known(op) ? cir_op_names[op] : NULL;
}
static void check_value(const CirFn *f, CirId id, const CirInst *i) {
  if (!id || id >= f->next_id) fe_error(i->loc,"CIR: invalid value %u",id);
}
static void check_target(const CirFn *f, CirId id, const CirInst *i) {
  if (!id || id > f->len) fe_error(i->loc,"CIR: invalid branch target %u",id);
}
static bool ms_entry_cir_scalar(CirType t,bool result){
  if(t.kind==CIR_VOID)return result;
  if(t.kind==CIR_PTR)return t.bits==64&&t.size==8;
  if(t.kind==CIR_FLOAT)return (t.bits==32&&t.size==4)||(t.bits==64&&t.size==8);
  if(t.kind!=CIR_INT)return false;
  if(t.flags&CIR_BOOL)return t.size==1;
  return t.bits==8*t.size&&(t.size==1||t.size==2||t.size==4||t.size==8);
}

void cir_verify_function(const CirFn *f) {
  if(f->ms_abi){
    if(f->variadic||f->nparams>64||!ms_entry_cir_scalar(f->result,true))
      fe_error(f->loc,"unsupported ms_abi function signature");
    for(size_t p=0;p<f->nparams;p++)if(!ms_entry_cir_scalar(f->params[p],false))
      fe_error(f->loc,"unsupported ms_abi parameter ABI");
  }
  if (!f->len) fe_error((SrcLoc){0},"CIR: missing entry block in %s",f->name);
  bool gnu_setjmp=false;
  for (size_t n=0;n<f->len;++n) {
    const CirBlock *b=&f->blocks[n];
    if (!b->len || !terminator(b->inst[b->len-1].op))
      fe_error((SrcLoc){0},"CIR: unterminated block %zu in %s",n+1,f->name);
    for (size_t k=0;k<b->len;++k) {
      const CirInst *i=&b->inst[k];
      if (!cir_op_known(i->op)) fe_error(i->loc,"CIR: invalid opcode");
      if(i->op==CIR_SOURCE_UNREACHABLE&&(i->type.kind!=CIR_VOID||
         i->id||i->a||i->b||i->imm||i->hi||i->call_flags))
        fe_error(i->loc,"CIR: malformed source unreachable terminator");
      if(f->ms_abi&&(i->op==CIR_RETURN_ADDRESS||
                     (i->op==CIR_FRAME_ADDRESS&&i->imm)||
                     i->op==CIR_GNU_SETJMP||
                     (i->op==CIR_CALL&&cir_returns_twice(i))))
        fe_error(i->loc,"ms_abi definition does not support caller-frame, return-address or returns-twice introspection");
      if(i->op==CIR_GNU_SETJMP||i->op==CIR_GNU_LONGJMP){
        bool capture=i->op==CIR_GNU_SETJMP;
        gnu_setjmp|=capture;
        if(!i->a||i->b||i->imm||i->hi||
           cir_returns_twice(i)!=capture||
           (capture?(i->type.kind!=CIR_INT||i->type.bits!=32||k||n==0||
                     b->len!=2||b->inst[1].op!=CIR_JUMP):
                    (i->type.kind!=CIR_VOID||k+2!=b->len||
                     b->inst[k+1].op!=CIR_UNREACHABLE)))
          fe_error(i->loc,"CIR: malformed GNU non-local jump");
      }
      if(f->gnu_setjmp&&i->op==CIR_VLA_ALLOC)
        fe_error(i->loc,"GNU __builtin_setjmp is not supported in a function with a VLA");
      if(i->type.flags&CIR_SEG_MASK){
        CirType t=i->type;
        if((i->op!=CIR_LOAD&&i->op!=CIR_STORE) ||
           (t.flags&CIR_SEG_MASK)==CIR_SEG_MASK || (t.flags&CIR_ATOMIC) ||
           (t.kind!=CIR_INT&&t.kind!=CIR_PTR&&t.kind!=CIR_FLOAT) ||
           (t.size!=1&&t.size!=2&&t.size!=4&&t.size!=8) ||
           (t.kind==CIR_FLOAT&&t.size!=4&&t.size!=8) ||
           !i->a || (i->op==CIR_STORE&&!i->b))
          fe_error(i->loc,"CIR: malformed x86 named address space memory operation");
      }
      if (i->a) check_value(f,i->a,i);
      if (i->b) check_value(f,i->b,i);
      if(i->op==CIR_VECTOR_CMP||i->op==CIR_VECTOR_MOVEMASK||
         i->op==CIR_VECTOR_SHR_BYTES||i->op==CIR_VECTOR_BITWISE){
        bool mask=i->op==CIR_VECTOR_MOVEMASK,cmp=i->op==CIR_VECTOR_CMP;
        bool bit=i->op==CIR_VECTOR_BITWISE;
        if(!i->a||!!i->b!=(cmp||bit)||
           (mask?(i->type.kind!=CIR_INT||i->type.bits!=32||i->imm):
                 (i->type.kind!=CIR_AGG||i->type.size!=16||i->imm>(bit?2:cmp?5:255))))
          fe_error(i->loc,"CIR: malformed native vector operation");
      }
      if(i->op==CIR_VECTOR_MOVNTDQ&&
         (!i->a||!i->b||i->type.kind!=CIR_VOID||i->imm||i->hi))
        fe_error(i->loc,"CIR: malformed native non-temporal vector store");
      if(i->op==CIR_X64_CRC32&&(!(f->x64_isa&FE_X64_CRC32)||!i->a||!i->b||i->type.kind!=CIR_INT||
          !(i->type.flags&CIR_UNSIGNED)||i->type.bits!=(i->imm==8?64:32)||
          (i->imm!=1&&i->imm!=2&&i->imm!=4&&i->imm!=8)))
        fe_error(i->loc,"CIR: malformed or unguarded x86 crc32 operation");
      if(i->op==CIR_X64_PAUSE&&(i->type.kind!=CIR_VOID||i->id||i->a||i->b||
                               i->imm||i->hi||i->call_flags))
        fe_error(i->loc,"CIR: malformed x86 pause operation");
      if(i->op==CIR_X64_BMI){
        unsigned width=air_x64_bmi_width((unsigned)i->imm),op=air_x64_bmi_operation((unsigned)i->imm);
        bool unary=op==AIR_BMI_TZCNT;
        if(i->imm>255||op<AIR_BMI_TZCNT||op>AIR_BMI_PEXT||
           !(f->x64_isa&(op<=AIR_BMI_BEXTR?FE_X64_BMI:FE_X64_BMI2))||
           !i->a||!!i->b==unary||i->type.kind!=CIR_INT||!(i->type.flags&CIR_UNSIGNED)||
           i->type.bits!=width*8||(width!=4&&width!=8&&!(unary&&width==2)))
          fe_error(i->loc,"CIR: malformed or unguarded x86 bmi operation");
      }
      if (i->op==CIR_PARAM && i->imm>=f->nparams) fe_error(i->loc,"CIR: invalid parameter");
      if (i->op==CIR_JUMP || i->op==CIR_BRANCH) check_target(f,i->yes,i);
      if (i->op==CIR_BRANCH) { check_value(f,i->a,i); check_target(f,i->no,i); }
      if(i->op==CIR_LABEL_MARK){
        const char *sym=i->sym;
        if(k||i->id||i->type.kind!=CIR_VOID||!sym||strncmp(sym,".Lc23_label.",12)||
           sym[strspn(sym,".Lc23_label0123456789abcdef")])
          fe_error(i->loc,"CIR: malformed assembler label marker");
      }
      if(i->op==CIR_LABEL_ADDR){
        check_target(f,i->yes,i);
        if(i->type.kind!=CIR_PTR)fe_error(i->loc,"CIR: malformed label address");
      }
      if(i->op==CIR_INDIRECT_JUMP)check_value(f,i->a,i);
      if(i->op==CIR_SWITCH){
        check_value(f,i->a,i);
        const CirSwitch *d=i->dispatch;
        if(!d||!d->cases||!d->count||i->b)
          fe_error(i->loc,"CIR: malformed switch");
        check_target(f,d->fallback,i);
        uint64_t prev=0;
        for(size_t n=0;n<d->count;n++){
          const CirSwitchCase *cs=d->cases+n;
          uint64_t start=cir_switch_order(cs->key);
          if(cs->span>UINT64_MAX-start||(n&&start<=prev))
            fe_error(i->loc,"CIR: unordered or overlapping switch cases");
          prev=start+cs->span;
          check_target(f,cs->target,i);
        }
      }
      if((i->op==CIR_FRAME_ADDRESS||i->op==CIR_RETURN_ADDRESS)&&(i->type.kind!=CIR_PTR||i->a||i->b||i->imm>UINT_MAX))
        fe_error(i->loc,"CIR: malformed frame address operation");
      if (i->op==CIR_RETURN && (i->a!=0)!=(f->result.kind!=CIR_VOID))
        fe_error(i->loc,"CIR: inconsistent return value");
      if (i->op==CIR_BIT_INTRINSIC) {
        check_value(f,i->a,i);
        if(i->imm<FE_BIT_CTZ||i->imm>FE_BIT_BSR64||i->type.kind!=CIR_INT||i->b)
          fe_error(i->loc,"CIR: malformed bit intrinsic");
      }
      if(i->op==CIR_VA_ARG){
        check_value(f,i->a,i);
        if(i->type.kind!=CIR_PTR||!i->va_type||i->va_type->kind==CIR_VOID)
          fe_error(i->loc,"CIR: malformed va_arg");
      }
      if (i->op==CIR_VA_START||i->op==CIR_VA_COPY||i->op==CIR_VA_END) {
        check_value(f,i->a,i);
        if(i->op==CIR_VA_COPY)check_value(f,i->b,i);
        if(i->op==CIR_VA_START&&!f->variadic)fe_error(i->loc,"va_start in non-variadic function");
      }
      if (i->op==CIR_TLS_ADDR && (!i->sym||i->type.kind!=CIR_PTR||i->a||i->b))
        fe_error(i->loc,"CIR: malformed TLS address");
      if (i->op==CIR_STACK_SAVE && (i->type.kind!=CIR_PTR||i->a||i->b))
        fe_error(i->loc,"CIR: malformed dynamic stack mark");
      if (i->op==CIR_STACK_RESTORE && (i->type.kind!=CIR_VOID||!i->a||i->b))
        fe_error(i->loc,"CIR: malformed dynamic stack restore");
      if (i->op==CIR_VLA_ALLOC &&
          (i->type.kind!=CIR_PTR||!i->a||i->b||!i->hi||(i->hi&(i->hi-1))||i->hi>INT_MAX))
        fe_error(i->loc,"CIR: malformed variable local");
      if(i->op==CIR_ALLOCA&&(i->type.kind!=CIR_PTR||!i->a||i->b||!f->has_alloca))
        fe_error(i->loc,"CIR: malformed function-lifetime stack allocation");
      if(i->op==CIR_OVERFLOW){
        const CirCall *oc=i->call;
        if(!i->a||!i->b||!oc||oc->nargs!=1||!oc->args||!oc->arg_types||
           oc->arg_types[0].kind!=CIR_INT||!oc->arg_types[0].bits||oc->arg_types[0].bits>128||
           !(i->type.flags&CIR_BOOL)||i->subop>C_OV_MUL)
          fe_error(i->loc,"CIR: malformed integer overflow operation");
        check_value(f,oc->args[0],i);
      }
      if (i->op==CIR_ATOMIC_OP) {
        bool fence=i->imm==C_ATOMIC_THREAD_FENCE||i->imm==C_ATOMIC_SIGNAL_FENCE;
        if(i->imm>C_ATOMIC_SIGNAL_FENCE || (!!i->hi != (i->imm==C_ATOMIC_COMPARE)) ||
           (!fence&&!i->a) || (fence&&(i->type.kind!=CIR_VOID||i->a||i->b)) ||
           (!fence&&((i->imm==C_ATOMIC_LOAD)==!!i->b)))
          fe_error(i->loc,"CIR: malformed atomic operation");
        if(i->hi)check_value(f,(CirId)i->hi,i);
      }
      if (i->op==CIR_ASM) {
        const CirAsm *a=i->asm_data;
        if (!a || !a->text || a->nops>30 || (a->nops && !a->ops) ||
            a->labels.len>30 || a->label_spellings.len!=a->labels.len)
          fe_error(i->loc,"CIR: malformed inline assembler");
        if(a->labels.len ? (!a->extended || !i->id || i->type.kind!=CIR_INT ||
                            i->type.bits!=32 || !(i->type.flags&CIR_UNSIGNED))
                         : (i->id || i->type.kind!=CIR_VOID))
          fe_error(i->loc,"CIR: malformed inline assembler successor selector");
        bool saw_input=false;
        for (size_t j=0;j<a->nops;j++) {
          const CirAsmOperand *op=a->ops+j;
          if (!op->constraint || !*op->constraint || (op->output && (saw_input || (!op->address&&!op->stack_pointer))))
            fe_error(i->loc,"CIR: invalid asm operand");
          saw_input|=!op->output;
          if(op->stack_pointer){
            if(op->type.bits!=64||op->address||op->value||op->integer_const||op->fixed_register||
               strcmp(op->constraint,op->output?"+r":"r"))
              fe_error(i->loc,"CIR: invalid architectural stack pointer operand");
            continue;
          }
          if (op->address) check_value(f,op->address,i);
          if (op->value) check_value(f,op->value,i);
          if(op->symbol&&(op->output||op->fixed_register||op->address||op->value||
             op->integer_const||strcmp(op->constraint,"i")))
            fe_error(i->loc,"CIR: malformed symbolic asm operand");
          if (!op->address && !op->value && !op->integer_const && !op->symbol)
            fe_error(i->loc,"CIR: asm operand has no value or address");
        }
      }
      if (i->op==CIR_CALL) {
        size_t nargs=cir_nargs(i), nfixed=cir_nfixed(i);
        if(nfixed>nargs||(!cir_variadic(i)&&nfixed))
          fe_error(i->loc,"CIR: invalid fixed arguments on variadic call");
        if (!i->sym) check_value(f,i->a,i);
        for (size_t a=0;a<nargs;++a) check_value(f,i->call->args[a],i);
      }
    }
  }
  if(gnu_setjmp!=f->gnu_setjmp)fe_error(f->loc,"CIR: inconsistent GNU setjmp metadata");
}
void cir_verify(const CirModule *m) {
  for(size_t j=0;j<m->nvisibility;j++){
    const CirVisibility *v=&m->visibility[j];
    if(!v->name||!*v->name||v->visibility<=FE_VIS_NONE||v->visibility>FE_VIS_PROTECTED)
      fe_error((SrcLoc){0},"CIR: malformed ELF symbol visibility");
  }
  for(size_t j=0;j<m->nlinks;j++){
    const CirLink *l=&m->links[j];
    if(!l->name||!*l->name||(l->internal&&l->weak)||
       (l->target?(!*l->target||!strcmp(l->name,l->target)):!l->weak))
      fe_error((SrcLoc){0},"CIR: malformed ELF linkage declaration");
  }
  for (size_t j=0;j<m->ndata;++j) {
    const CirData *d=&m->data[j];
    if (!d->name || !d->align || (d->align & (d->align-1)))
      fe_error((SrcLoc){0},"CIR: malformed global object");
    for (size_t n=0;n<d->nrelocs;++n) {
      const CirReloc *r=&d->relocs[n];
      if (!r->symbol || (r->width!=1 && r->width!=2 && r->width!=4 && r->width!=8) ||
          r->offset>d->size || r->width>d->size-r->offset)
        fe_error((SrcLoc){0},"CIR: malformed relocation in %s",d->name);
    }
  }
  for (size_t j=0;j<m->len;++j)
    cir_verify_function(m->fns[j]);
}
static void print_type(FILE *out,CirType t) {
  switch (t.kind) {
  case CIR_VOID: fputs("void",out); break;
  case CIR_INT: fprintf(out,"%c%u",t.flags&CIR_UNSIGNED?'u':'i',t.bits); break;
  case CIR_FLOAT: fprintf(out,"f%u",t.bits); break;
  case CIR_PTR: fprintf(out,"ptr%u",t.bits); break;
  case CIR_AGG: fprintf(out,"aggregate[%u,%u]",t.size,t.align); break;
  }
  if (t.flags&CIR_VOLATILE) fputs(" volatile",out);
  if (t.flags&CIR_ATOMIC) fputs(" atomic",out);
  if (t.flags&CIR_SEG_FS) fputs(" __seg_fs",out);
  if (t.flags&CIR_SEG_GS) fputs(" __seg_gs",out);
}
void cir_dump(FILE *out,const CirModule *m) {
  fputs("c23-cir 1\n",out);
  static const char *const visibility[]={NULL,"default","hidden","internal","protected"};
  for(size_t j=0;j<m->nvisibility;j++){
    const CirVisibility *v=&m->visibility[j];
    fprintf(out,"visibility @%s %s%s\n",v->name,visibility[v->visibility],
      v->weak_undefined?" weak_undefined":"");
  }
  for(size_t j=0;j<m->nlinks;j++){
    const CirLink *l=&m->links[j];
    if(l->target)fprintf(out,"%salias @%s = @%s\n",l->weak?"weak ":"",l->name,l->target);
    else fprintf(out,"weak_declare @%s\n",l->name);
  }
  for(size_t j=0;j<m->file_asm.len;j++)fprintf(out,"file_asm bytes=%zu\n",strlen(m->file_asm.data[j]));
  for (size_t j=0;j<m->ndata;++j) {
    const CirData *d=&m->data[j];
    if(d->section)fprintf(out,"# object section: %s\n",d->section);
    fprintf(out,"%sobject @%s size=%zu align=%zu relocations=%zu\n",d->weak?"weak ":"",d->name,d->size,d->align,d->nrelocs);
  }
  for (size_t j=0;j<m->len;++j) {
    const CirFn *f=m->fns[j];
    if(f->section)fprintf(out,"# function section: %s\n",f->section);
    fprintf(out,"%sfunction @%s(",f->weak?"weak ":"",f->name);
    for (size_t p=0;p<f->nparams;++p) {
      if (p) fputs(", ",out);
      print_type(out,f->params[p]);
    }
    if (f->variadic) fputs(f->nparams?", ...":"...",out);
    fputs(") -> ",out); print_type(out,f->result); fputs(" {\n",out);
    for (size_t n=0;n<f->len;++n) {
      const CirBlock *b=&f->blocks[n];
      fprintf(out,"bb%zu:\n",n+1);
      for (size_t k=0;k<b->len;++k) {
        const CirInst *i=&b->inst[k];
        fputs("  ",out);
        if (i->id) fprintf(out,"%%%u = ",i->id);
        fputs(opname(i->op),out);
        if (i->type.kind!=CIR_VOID) { fputc(' ',out); print_type(out,i->type); }
        if(i->op==CIR_VA_ARG){fputs(" of ",out);print_type(out,*i->va_type);}
        if (cir_symbol(i)) fprintf(out," @%s",cir_symbol(i));
        if (i->a) fprintf(out," %%%u",i->a);
        if (i->b) fprintf(out," %%%u",i->b);
        if(i->op==CIR_SWITCH){
          const CirSwitch *d=i->dispatch;
          fprintf(out," default=bb%u",d->fallback);
          for(size_t j=0;j<d->count;j++){
            const CirSwitchCase *cs=d->cases+j;
            fprintf(out," [0x%jx+0x%jx:bb%u]",(uintmax_t)cs->key,(uintmax_t)cs->span,cs->target);
          }
        }
        if (i->op==CIR_LOCAL)
          fprintf(out," bytes=%llu align=%llu",(unsigned long long)i->imm,(unsigned long long)i->hi);
        if (i->op==CIR_VLA_ALLOC) fprintf(out," align=%llu",(unsigned long long)i->hi);
        if (i->op==CIR_CONST || i->op==CIR_PARAM) {
          if (i->hi) fprintf(out," 0x%llx%016llx",(unsigned long long)i->hi,(unsigned long long)i->imm);
          else fprintf(out," 0x%llx",(unsigned long long)i->imm);
        }
        if (i->op==CIR_VA_START||i->op==CIR_VA_COPY||i->op==CIR_VA_END) {
          check_value(f,i->a,i);
          if(i->op==CIR_VA_COPY)check_value(f,i->b,i);
          if(i->op==CIR_VA_START&&!f->variadic)fe_error(i->loc,"va_start in non-variadic function");
        }
        if (i->op==CIR_ASM) {
          const CirAsm *a=i->asm_data;
          fprintf(out," %s operands=%zu",a->is_volatile?"volatile":"ordinary",a->nops);
          for (size_t j=0;j<a->nops;j++) {
            const CirAsmOperand *op=a->ops+j;
            fprintf(out," [%s",op->constraint);
            if(op->fixed_register)fprintf(out," register=%s",op->fixed_register);
            if(op->symbol)fprintf(out," symbol=@%s%+lld",op->symbol,(long long)op->addend);
            if (op->address) fprintf(out," addr=%%%u",op->address);
            if (op->value) fprintf(out," val=%%%u",op->value);
            if (op->integer_const) fprintf(out," imm=0x%llx",(unsigned long long)op->imm);
            fputc(']',out);
          }
        }
        if (i->op==CIR_BIT_INTRINSIC) {
          static const char *const names[]={NULL,"ctz","clz","popcount","bswap","ffs","parity","clrsb","bsr32","bsr64"};
          fprintf(out," %s",names[i->imm]);
        }
        if(i->op==CIR_X64_BMI)fprintf(out," mode=%llu",(unsigned long long)i->imm);
        if(i->op==CIR_X64_CRC32)fprintf(out," width=%llu",(unsigned long long)i->imm);
        if (i->op==CIR_ATOMIC_OP) fprintf(out," kind=%llu",(unsigned long long)i->imm);
        if (i->op==CIR_FCONST)
          fprintf(out," bits=0x%jx:0x%jx",(uintmax_t)i->hi,(uintmax_t)i->imm);
        if (i->op==CIR_FRAME_ADDRESS||i->op==CIR_RETURN_ADDRESS)fprintf(out," depth=%u",(unsigned)i->imm);
        for (size_t a=0;a<cir_nargs(i);++a) fprintf(out," %%%u",cir_arg(i,a));
        if (i->op==CIR_JUMP||i->op==CIR_BRANCH||i->op==CIR_LABEL_ADDR) {
          if (i->yes) fprintf(out," bb%u",i->yes);
          if (i->op==CIR_BRANCH && i->no) fprintf(out," bb%u",i->no);
        }
        fputc('\n',out);
      }
    }
    fputs("}\n",out);
  }
}
