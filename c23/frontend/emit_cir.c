/* C semantic lowering. This pass constructs our frontend IR, including
 * object identity, short-circuit paths and C conversion points. It does not
 * generate AIR instructions, machine instructions or LLVM syntax. */
#include "static_image.h"
#include "float_shape.h"
#include "math_builtin.h"
#include "asm_registers.h"
#include "x64_builtin.h"
#include "memory_builtin.h"
#include "air/small_copy.h"
#include "air/air_aa.h"
#include "air/small_fill.h"
#include "../posit_runtime.h"
#include "../sanitize_contract.h"
#include "air/posit_math.h"
#include "air/sort.h"
#include <limits.h>
#include <stdlib.h>
#include <string.h>

typedef CirId CV;
typedef CirId CB;
#define CNO 0
typedef struct CRegion {
  const Stmt *stmt;
  const char *label;
  CV mark;
  struct CRegion *parent, *next;
} CRegion;
typedef struct CDim {
  const Expr *expr;
  CV bound;
  struct CDim *next;
} CDim;
typedef struct CTypeEval {
  const Expr *expr;
  struct CTypeEval *next;
} CTypeEval;
typedef struct CHome {
  const Var *var;
  CV ptr, value;
  bool value_only, has_const;
  int64_t const_val;
  struct CHome *next;
} CHome;
enum { C_HOME_INLINE = 16, C_HOME_BLOCK = 128 };
typedef struct CHomeBlock {
  struct CHomeBlock *next;
  CHome nodes[C_HOME_BLOCK];
} CHomeBlock;
typedef struct {
  uintptr_t key;
  CHome *home;
} CHomeEntry;
static inline int chome_less(CHomeEntry a,CHomeEntry b) {
  return a.key < b.key;
}
AIR_DEFINE_SORT(chome_sort,CHomeEntry,chome_less)
typedef struct CLabel {
  const char *name;
  CB block;
  bool defined;
  struct CLabel *next;
} CLabel;
typedef struct CCase {
  const Stmt *s;
  CB block;
  bool shared_return;
  struct CCase *next;
} CCase;
typedef struct CNamedControl {
  const Stmt *stmt;
  CB br, cont;
  CRegion *scope;
  struct CNamedControl *outer;
} CNamedControl;
typedef struct CAsmLink CAsmLink;
typedef struct CCallbacks CCallbacks;
enum { C_BYTE_MAP_LIMIT = 8 };
typedef struct {
  const Var *fn;
  const char *name;
} CByteMap;
typedef struct CSwitch {
  struct CSwitch *prev;
  CCase *cases, *def;
} CSwitch;
typedef struct {
  CB end;
  CV slot;
  Type *type, *call_type;
  CV *direct; /* sole trailing return, no result join */
} CInlineReturn;
typedef struct CInlineActive {
  const Var *fn;
  const struct CInlineActive *parent;
  bool callback_origin;
  uint32_t caller_scope;
  const struct CInlinePlan *plan; /* valid while lowering this call */
} CInlineActive;
typedef struct {
  CirModule *m;
  CirFn *f;
  const Var *fn;
  CB block, brk, cont;
  bool ended;
  uint32_t cur_scope, san_break_scope, san_continue_scope;
  bool san_scope;
  CRegion *regions, *active, *breakregion, *contregion;
  CDim *dims;
  CTypeEval *typeofs;
  CNamedControl *named;
  const CInlineReturn *inline_return;
  const CInlineActive *inline_active;
  CCallbacks *callbacks;
  CByteMap *maps;
  unsigned inline_budget, dispatch_cost, inline_leaf_cost;
  CAsmLink *crossasm;
  CV cross_home[16];
  bool cross_named;
  unsigned unroll_budget, unroll_max_trip, peel_budget, trace_budget;
  CV frame, parent_frame;
  const Expr *allowed_setjmp;
  const Expr *guarded_nuw_step;
  bool guarded_nuw;
  const Var *unroll_index;
  int64_t unroll_value;
  unsigned *asmserial;
  Type *i64, *u64, *u8, *ptr, *boolean, *sint;
  CHome *homes;
  CLabel *labels;
  CSwitch *sw;
  CHome *home_inline;
  CHomeBlock *home_blocks;
  unsigned home_inline_used, home_used;
  bool fn_escape_barrier;
  bool omit_zero_bitfield_bytes;
  const char *trace_zero_bitfield_bytes;
  size_t home_count, home_capacity, home_sorted;
  CHomeEntry *home_entries;
} CL;
extern const char *cir_string_literal(CirModule *,const Expr *);
extern void cir_static_objects(CirModule *,const Var *);
static bool crecord(Type *);
static CV ccomplex_truth(CL *,Type *,CV,Type *,SrcLoc);
static CV cposit_cast(CL *,Type *,CV,Type *,SrcLoc);
static CHome *cfind_home(CL *,const Var *);
static CRegion *cscanregions(CL *,const Stmt *,CRegion *);
static CV cexpr(CL *,const Expr *);
static CV caddr(CL *,const Expr *);
static void cinit(CL *,Type *,CV,const Expr *);
static void cdecl(CL *,const Stmt *);
static void cstmt(CL *,const Stmt *);
static bool cunroll_eligible(const Stmt *);
static bool cdirect_scalar_type(Type *);
static CB cuser(CL *,const char *,int,SrcLoc);

static const char *linkname(const Var *v) {
  const char *an = fe_var_asm_name(v);
  return an ? an : v->name;
}
/* Treat this definition and its call sites as opaque to each other. AIR
   does not clone/merge functions; the body-sensitive alternatives and
   private call-site facts below are the native IPA that needs a barrier. */
static bool csource_noipa(const Var *v) {
  const FeAttrs *a = fe_var_attrs(v);
  return a && a->noipa;
}
static bool ctail_boundary(const Var *v) {
  return (v->rare&&v->rare->has_musttail) ||
  (v->kind == V_FUNCTION && v->type->preserve_none);
}
static bool cnoipa(const Var *v) {
  return csource_noipa(v) || ctail_boundary(v);
}
static CV ci(CL *c,CirInst i) {
  if (c->ended)fe_error(i.loc,"internal: instruction after C IR terminator");
  if (c->block&&c->block<=c->f->len&&i.op!=CIR_JUMP&&i.op!=CIR_LABEL_MARK) {
    CirBlock *b = &c->f->blocks[c->block-1];
    if (b->scope==UINT32_MAX) {
      b->scope = c->cur_scope;
    } else if (b->scope!=c->cur_scope) {
      b->scope = cir_scope_lca(c->f,b->scope,c->cur_scope);
      b->scope_mixed = 1;
    }
  }
  return cir_push(c->f,c->block,i);
}
static CB cblock(CL *c) {
  return cir_block(c->f);
}
static void cplace(CL *c,CB b,SrcLoc at) {
  if (!c->ended&&c->block)fe_error(at,"internal: C IR block lacks a terminator");
  c->block = b;
  c->ended = false;
}
static void cjump(CL *c,CB b,SrcLoc l) {
  if (!c->ended) {
    ci(c,(CirInst){.op=CIR_JUMP,.yes=b,.loc=l});
    c->ended = true;
  }
}
static void cbranch(CL *c,CV v,CB yes,CB no,SrcLoc l) {
  ci(c,(CirInst){.op=CIR_BRANCH,.a=v,.yes=yes,.no=no,.loc=l});
  c->ended = true;
}
static void cret(CL *c,CV v,SrcLoc l) {
  ci(c,(CirInst){.op=CIR_RETURN,.a=v,.loc=l});
  c->ended = true;
}
static void ctrap(CL *c,SrcLoc l) {
  ci(c,(CirInst){.op=CIR_UNREACHABLE,.loc=l});
  c->ended = true;
}
static CV cv(CL *c,CirOp op,Type *t,CV a,CV b,SrcLoc at) {
  CirType type = cir_type(t);
  if ((op==CIR_LOAD||op==CIR_STORE||op==CIR_COPY)&&t->address_space)
  type.flags |= t->address_space == FE_ADDR_GS ? CIR_SEG_GS : CIR_SEG_FS;
  return ci(c,(CirInst){.op=op,.type=type,.a=a,.b=b,.loc=at});
}
/* Defined with the shared AST reachability walk below. */
static bool live_may_emit_asm_stmt(const Stmt *s);
static bool cstmt_has_label(const Stmt *s) {
  for (;s;s=s->next) {
    if (s->kind==S_LABEL||s->kind==S_CASE||s->kind==S_DEFAULT||s->has_named_control||fe_stmt_label(s))return true;
    if (cstmt_has_label(fe_stmt_initial(s))||cstmt_has_label(s->body)||cstmt_has_label(fe_stmt_other(s)))return true;
  }
  return false;
}
/* Evaluate pure compile-time constant integer expressions using inlined
 * constant parameter bindings (CHome.has_const). Never evaluates any
 * expression with side effects, memory loads, or non-constant variables. */
static bool cstatic_eval_const_d(CL *c,const Expr *e,int64_t *out,unsigned depth) {
  if (!e||!depth||!e->type||!fe_is_integer(e->type)||e->type->bits>64)return false;
  switch (e->kind) {
    case X_INT :
    *out = (!e->type->uns
            && e->type->bits == 32) ? (int32_t)e->integer : (int64_t)e->integer;
    return true;
    case X_VAR : {
      if (!e->var||!e->var->local)return false;
      CHome *h = cfind_home(c,e->var);
      if (!h||!h->has_const)return false;
      *out = h->const_val;
      return true;
    }
    case X_CAST : {
      int64_t a = 0;
      if (!cstatic_eval_const_d(c,e->a,&a,depth-1))return false;
      if (fe_is_bool(e->type))*out = a != 0;
      else if (e->type->bits==32)*out = e->type->uns
          ? (int64_t)(uint32_t)a : (int64_t)(int32_t)a;
      else if (e->type->bits==16)*out = e->type->uns
          ? (int64_t)(uint16_t)a : (int64_t)(int16_t)a;
      else if (e->type->bits==8)*out = e->type->uns
          ? (int64_t)(uint8_t)a : (int64_t)(int8_t)a;
      else *out = a;
      return true;
    }
    case X_NOT : {
      int64_t a = 0;
      if (!cstatic_eval_const_d(c,e->a,&a,depth-1))return false;
      *out = !a;
      return true;
    }
    case X_EQ : case X_NE : case X_LT : case X_LE : case X_GT : case X_GE :
    case X_AND : case X_OR : case X_XOR : case X_ADD : case X_SUB : {
      int64_t a = 0, b = 0;
      if (!cstatic_eval_const_d(c,e->a,&a,depth-1)||!cstatic_eval_const_d(c,e->b,&b,depth-1))return false;
      bool u = e->a->type->uns || e->b->type->uns;
      switch (e->kind) {
        case X_EQ : *out = a == b;
        break;
        case X_NE : *out = a != b;
        break;
        case X_LT : *out = u ? ((uint64_t)a < (uint64_t)b) : (a < b);
        break;
        case X_LE : *out = u ? ((uint64_t)a <= (uint64_t)b) : (a <= b);
        break;
        case X_GT : *out = u ? ((uint64_t)a > (uint64_t)b) : (a > b);
        break;
        case X_GE : *out = u ? ((uint64_t)a >= (uint64_t)b) : (a >= b);
        break;
        case X_AND : *out = a&b;
        break;
        case X_OR : *out = a | b;
        break;
        case X_XOR : *out = a ^ b;
        break;
        case X_ADD : *out = (int64_t)((uint64_t)a+(uint64_t)b);
        break;
        case X_SUB : *out = (int64_t)((uint64_t)a-(uint64_t)b);
        break;
        default : return false;
      }
      return true;
    }
    case X_LAND : case X_LOR : {
      int64_t a = 0, b = 0;
      if (!cstatic_eval_const_d(c,e->a,&a,depth-1))return false;
      if (e->kind==X_LAND&&!a) {
        *out = 0;
        return true;
      }
      if (e->kind==X_LOR&&a) {
        *out = 1;
        return true;
      }
      if (!cstatic_eval_const_d(c,e->b,&b,depth-1))return false;
      *out = b != 0;
      return true;
    }
    case X_COND : {
      int64_t cond = 0;
      if (!cstatic_eval_const_d(c,e->a,&cond,depth-1))return false;
      return cstatic_eval_const_d(c,cond?e->b:e->c,out,depth-1);
    }
    default : return false;
  }
}
static bool cstatic_eval_const(CL *c,const Expr *e,int64_t *out) {
  return cstatic_eval_const_d(c,e,out,8);
}
static bool cconst_u64(CL *c,const Expr *e,CV v,uint64_t *out) {
  if (e&&p_is_ice((Expr*)e)) {
    *out = p_const(NULL,(Expr*)e);
    return true;
  }
  if (!v||!c->block)return false;
  const CirBlock *b = &c->f->blocks[c->block-1];
  for (unsigned hops=0;hops<3;hops++) {
    bool found = false;
    for (size_t k=b->len;k>0&&b->len-k<32;) {
      const CirInst *ins = &b->inst[--k];
      if (ins->id!=v)continue;
      if (ins->op==CIR_CONST) {
        *out = ins->imm;
        return true;
      }
      if (ins->op==CIR_CAST&&ins->a) {
        v = ins->a;
        found = true;
        break;
      }
      return false;
    }
    if (!found)break;
  }
  return false;
}
static CV cint(CL *c,Type *t,uint64_t n,SrcLoc at) {
  return ci(c,(CirInst){.op=CIR_CONST,.type=cir_type(t),.imm=n,.loc=at});
}
static CV cfloat(CL *c,Type *t,long double x,SrcLoc at) {
  CirInst ins = {
    .op = CIR_FCONST, .type = cir_type(t), .loc = at
  };
  if (t->bits==16) {
    if (x!=0&&x!=1)fe_error(at,"unsupported synthesized binary16 constant");
    ins.imm = x == 1 ? (t->float_family == FE_FLOAT_BF16 ? 0x3f80 : 0x3c00) : 0;
  } else if (t->bits==32) {
    float v = (float)x;
    uint32_t u = 0;
    memcpy(&u,&v,4);
    ins.imm = u;
  } else if (t->bits==64) {
    double v = (double)x;
    memcpy(&ins.imm,&v,8);
  } else if (t->bits==128) {
    /* All synthesized floating constants here are the exact integers 0/1. */
    if (x!=0&&x!=1)fe_error(at,"unsupported synthesized binary128 constant");
    ins.hi = x == 1 ? UINT64_C(0x3fff000000000000) : 0;
  } else {
    memcpy(&ins.imm,&x,8);
    uint16_t exp = 0;
    memcpy(&exp,(const char *)&x+8,2);
    ins.hi = exp;
  }
  return ci(c,ins);
}
static CV ccast(CL *c,Type *s,CV v,Type *t,SrcLoc at) {
  if (t->kind==TY_VOID)return 0;
  if (s->kind==TY_COMPLEX&&fe_is_bool(t))return ccomplex_truth(c,s,v,t,at);
  if (s->kind==TY_POSIT||t->kind==TY_POSIT)return cposit_cast(c,s,v,t,at);
  if (s==t||((s->kind==TY_ARRAY||s->kind==TY_FN||s->kind==TY_PTR)&&t->kind==TY_PTR)||(crecord(s)&&crecord(t)))return v;
  CirType a = cir_type(s), b = cir_type(t);
  if (a.kind==b.kind&&a.bits==b.bits&&a.flags==b.flags)return v;
  return cv(c,CIR_CAST,t,v,0,at);
}
static unsigned fn_vector_features(unsigned base,const FeAttrs *a);
static void check_vector_width(const Type *t,unsigned features,SrcLoc at);
static void check_vector_value(CL *c,const Type *t,SrcLoc at) {
  if (t->kind==TY_VECTOR&&t->size>16)
  check_vector_width(t,fn_vector_features(c->m->x64_vector_base,fe_var_attrs(c->fn)),at);
}
static CV cload(CL *c,Type *t,CV ptr,SrcLoc at) {
  check_vector_value(c,t,at);
  return cv(c,CIR_LOAD,t,ptr,0,at);
}
/* The shared marker describes a scalar access with a fixed width. Do not
   pass an entire volatile struct/union to ordinary CIR_COPY (which may
   choose SIMD or a libc memmove). Complex and vector semantics have their
   own lowering paths and are not changed here. */
static bool cvolatile_record(const Type *t) {
  return t->is_volatile && (t->kind == TY_STRUCT || t->kind == TY_UNION);
}
static void cstore(CL *c,Type *t,CV p,CV v,SrcLoc at) {
  check_vector_value(c,t,at);
  if (cvolatile_record(t))fe_error(at,"whole volatile struct/union stores are not implemented");
  cv(c,crecord(t)||t->kind==TY_ARRAY?CIR_COPY:CIR_STORE,t,p,v,at);
}
static CV cptroff(CL *c,CV p,CV n,SrcLoc l) {
  return cv(c,CIR_PTRADD,c->ptr,p,n,l);
}
/* CIR_COPY carries top-level qualifiers only. Bound the member walk and
 * stop at pointers, whose pointees are outside the copied representation. */
static bool cplain_snapshot_type(const Type *t,unsigned *budget) {
  if (!t||!*budget||t->incomplete||t->address_space||t->is_volatile||t->is_atomic)
  return false;
  --*budget;
  if (t->kind==TY_ARRAY)return cplain_snapshot_type(t->base,budget);
  if (t->kind==TY_STRUCT||t->kind==TY_UNION)
  for (const Field *f=t->fields;f;f=f->next)
  if (!cplain_snapshot_type(f->type,budget))return false;
  return true;
}
static CV ctmp(CL *c,Type *t,SrcLoc l) {
  if (t->incomplete)fe_error(l,"incomplete type in fixed C IR local");
  size_t align = fe_vector_preferred_alignment(t);
  /* Apply the SysV array-variable minimum before the LLVM path erases
     automatic storage to bytes. Other emitters retain their old layout. */
  if (c->m->llvm_source_name&&t->kind==TY_ARRAY&&t->size>=16&&align<16)align =
      16;
  CirInst loc_inst = {
    .op = CIR_LOCAL, .type = cir_type(c->ptr), .imm = t->size ? t->size : 1,
    .hi = align, .loc = l
  };
  if (t->kind==TY_STRUCT&&align==8&&
     ((c->m->sroa_record_snapshot&&t->size==24)||
      (c->m->pair_leaves&&t->size==16&&!c->inline_active&&!c->fn_escape_barrier))) {
    unsigned budget = 32;
    if (cplain_snapshot_type(t,&budget))loc_inst.subop |= CIR_LOCAL_PLAIN_RECORD;
  }
  if (c->m->sroa_word_copy_out&&!c->inline_active&&!c->fn_escape_barrier&&
     t->kind==TY_STRUCT&&
     ((t->size>=16&&t->size<=32&&align>=8)||
      (t->size==12&&align==4&&c->m->sroa_small_partitions))) {
    unsigned budget = 32;
    if (cplain_snapshot_type(t,&budget))loc_inst.subop |= CIR_LOCAL_PLAIN_WORD_RECORD;
  }
  CV id = (c->block > 1 && !c->m->llvm_source_name) ? cir_push_entry_local(c->f,loc_inst) : ci(c,loc_inst);
  if (c->cur_scope&&!c->fn->has_nested)cir_set_local_scope(c->f,id,c->cur_scope);
  return id;
}
#include "emit_cir_homes.inc"
static CV cstring(CL *c,const Expr *e) {
  return ci(c,(CirInst){.op=CIR_SYMBOL,.type=cir_type(c->ptr),.sym=cir_string_literal(c->m,e),.loc=e->loc});
}
static CV cbinary(CL *c,ExprKind k,Type *t,CV a,CV b,SrcLoc at) {
  static const CirOp ops[] = {
    [X_ADD] = CIR_ADD, [X_SUB] = CIR_SUB, [X_MUL] = CIR_MUL, [X_DIV] = CIR_DIV,
    [X_MOD] = CIR_MOD, [X_SHL] = CIR_SHL, [X_SHR] = CIR_SHR, [X_AND] = CIR_AND,
    [X_XOR] = CIR_XOR, [X_OR] = CIR_OR,
    [X_LT] = CIR_LT, [X_LE] = CIR_LE, [X_GT] = CIR_GT, [X_GE] = CIR_GE,
    [X_EQ] = CIR_EQ, [X_NE] = CIR_NE
  };
  if (k<X_ADD||k>X_NE)fe_error(at,"invalid binary C operation");
  return cv(c,ops[k],k>=X_LT?c->sint:t,a,b,at);
}
static CV cminus(CL *c,Type *t,CV a,CV b,SrcLoc l) {
  return cbinary(c,X_SUB,t,a,b,l);
}
static CV cequal(CL *c,Type *t,CV a,CV b,SrcLoc l) {
  return cbinary(c,X_EQ,t,a,b,l);
}
static CV cunary(CL *c,ExprKind k,Type *src,CV a,Type *t,SrcLoc l) {
  if (k==X_NOT) {
    CV truth = ccast(c,src,a,c->boolean,l);
    return cequal(c,c->boolean,truth,cint(c,c->boolean,0,l),l);
  }
  return cv(c,k==X_NEG?CIR_NEG:CIR_BNOT,t,a,0,l);
}
#include "emit_cir_inline.inc"
#include "emit_cir_callbacks.inc"
#include "emit_cir_call.inc"
/* A known truth value does not imply the expression can be discarded:
   x() && 0, volatile_load || 1, and comma expressions still evaluate. */
static int cstatic_truth_depth(const Expr *e,unsigned calls) {
  if (!e)return -1;
  if (e->kind==X_VAR&&e->var->native_truth)return e->var->native_truth == 2;
  if (e->kind==X_COMMA)return cstatic_truth_depth(e->b,calls);
  if (e->kind==X_NOT) {
    int a = cstatic_truth_depth(e->a,calls);
    return a < 0 ? a : !a;
  }
  /* Widening integer conversions preserve zero/nonzero; narrowing may not. */
  if (e->kind==X_CAST&&fe_is_integer(e->type)&&fe_is_integer(e->a->type)&&
     (fe_is_bool(e->type)||e->type->bits>=e->a->type->bits))
  return cstatic_truth_depth(e->a,calls);
  if ((e->kind==X_EQ||e->kind==X_NE)&&fe_is_integer(e->a->type)&&fe_is_integer(e->b->type)) {
    /* Integer zero is unique after the usual arithmetic conversions.
       Two nonzero predicates alone do not prove their values equal. */
    int a = cstatic_truth_depth(e->a,calls), b = cstatic_truth_depth(e->b,calls);
    if (a>=0&&b>=0&&(!a||!b))return (e->kind==X_EQ) == (a == b);
  }
  if (e->kind==X_AND||e->kind==X_OR) {
    /* Both operands still execute. A zero mask disables the result even
       when the masked value is volatile; a nonzero OR bit sets it. */
    int result = e->kind == X_OR;
    if (cstatic_truth_depth(e->b,calls)==result||
       cstatic_truth_depth(e->a,calls)==result)return result;
  }
  if (e->kind==X_LAND||e->kind==X_LOR) {
    int stop = e->kind == X_LOR, a = cstatic_truth_depth(e->a,calls);
    if (a==stop)return stop;
    int b = cstatic_truth_depth(e->b,calls);
    return a >= 0 || b == stop ? b : -1;
  }
  if (e->kind==X_COND) {
    int a = cstatic_truth_depth(e->a,calls);
    if (a>=0)return a && e->integer ? 1 : cstatic_truth_depth(a?e->b:e->c,calls);
  }
  /* A call still runs, including its arguments and any variably modified
     parameters. Only its successor can be chosen here. Never infer a
     result from an interposable definition or an indirect/casted call. */
  if (calls&&e->kind==X_CALL&&fe_is_integer(e->type)) {
    const Expr *target = e->a;
    if ((target->kind==X_CAST||target->kind==X_ADDR)&&target->type->kind==TY_PTR&&
       target->a->type==target->type->base)target = target->a;
    if (target->kind==X_VAR&&target->var->kind==V_FUNCTION) {
      const Var *v = target->var;
      const Stmt *r = v->body
          && v->body->kind == S_BLOCK ? v->body->body : NULL;
      const FeAttrs *va = fe_var_attrs(v);
      if (v->internal&&v->inline_hint&&!fe_var_link_alias(v)&&!cnoipa(v)&&
         !(va&&(va->weak||va->alias))&&r&&
         fe_types_compatible(e->type,v->type->base,false)) {
        /* A selected entry guard may return before any remaining statements.
           We infer only the return's truth; evaluate the complete call (and
           therefore guard side effects) as usual. */
        if (r->kind==S_IF) {
          int branch = cstatic_truth_depth(r->expr,calls-1);
          if (branch<0)return -1;
          r = branch ? r->body : r->other;
          if (r&&r->kind==S_BLOCK)r = r->body;
        }
        if (r&&r->kind==S_RETURN&&!r->next)
        return cstatic_truth_depth(r->expr,calls-1);
      }
    }
  }
  bool result;
  return p_try_integer_truth((Expr*)e,&result) ? result : -1;
}
static int cstatic_truth(const Expr *e) {
  return cstatic_truth_depth(e,4);
}
static void ctest_known(CL *c,const Expr *e,CV value,CB yes,CB no,SrcLoc at) {
  int truth = cstatic_truth(e);
  /* The comparison was already evaluated. Only select its successor,
     including when it is one operand of a short-circuit expression. */
  if (truth<0&&c->m->inline_constant_dispatch&&c->inline_active&&
     c->inline_active->plan->native&&!c->inline_active->callback_origin&&
     (e->kind==X_EQ||e->kind==X_NE)) {
    uint32_t a, b;
    if (cinline_dispatch_key(c,e->a,&a)&&cinline_dispatch_key(c,e->b,&b)) {
      truth = (a == b) == (e->kind == X_EQ);
      c->f->constant_tests++;
    }
  }
  if (truth>=0)cjump(c,truth?yes:no,at);
  else {
    /* Only follow casts which preserve zero versus nonzero. No arithmetic
       inference and no additional evaluation of the controlling expression. */
    const Expr *q = e;
    while (!q->source_truth&&q->kind==X_CAST&&fe_is_integer(q->a->type)&&
          fe_is_integer(q->type)&&(q->type->kind==TY_BOOL||q->type->bits>=q->a->type->bits))q =
        q->a;
    /* Scalar C comparisons produce int 0 or 1, including floating and
       pointer predicates. Branch on the evaluated result itself rather than
       building a second comparison against zero to materialize _Bool.
       Keep the normal conversion for every other source expression. */
    bool compared = c->m->logical_value_chains && e->type->kind == TY_INT &&
    e->type->bits == 32 && e->kind >= X_LT && e->kind <= X_NE;
    ci(c,(CirInst){.op=CIR_BRANCH,.a=compared?value:ccast(c,e->type,value,c->boolean,at),
       .yes=yes,.no=no,.source_truth=q->source_truth,.loc=at});
    c->ended = true;
  }
}
#include "emit_cir_vla.inc"
#include "emit_cir_expr.inc"
#include "emit_cir_initializers.inc"
static bool clvalue(const Expr *e) {
  switch (e->kind) {
    case X_VAR : case X_DEREF : case X_INDEX : case X_FIELD : case X_INIT_LIST : return true;
    default : return false;
  }
}
static bool casm_decays_input(const char *constraint) {
  /* Register/address values and tied input values undergo ordinary C
     array and function conversion. Pure memory constraints still name
     the original object, not memory holding a temporary pointer. */
  return (*constraint>='0'&&*constraint<='9') || *constraint == '[' ||
  strpbrk(constraint,"rqQabcdSDpg") != NULL;
}
static bool casm_gpr_only(const char *constraint) {
  return *constraint && constraint[strspn(constraint,"rqQabcdSD")] == '\0';
}
static bool casm_ordinary_storage(const Type *t) {
  if (t->is_volatile||t->is_atomic||t->address_space)return false;
  if (t->kind==TY_ARRAY)return casm_ordinary_storage(t->base);
  if (t->kind==TY_STRUCT||t->kind==TY_UNION)
  for (const Field *f=t->fields;f;f=f->next)
  if (!casm_ordinary_storage(f->type))return false;
  return true;
}
static bool casm_ordinary_record_value(const Expr *e) {
  if (!casm_ordinary_storage(e->type))return false;
  /* A record rvalue can still denote its source storage in CIR even if
     its result type no longer carries the source lvalue's qualifiers. */
  switch (e->kind) {
    case X_FIELD : case X_CAST : case X_STMT_EXPR : return !e->a
        || casm_ordinary_record_value(e->a);
    case X_ASSIGN : case X_COMMA : return casm_ordinary_record_value(e->b);
    case X_COND : return casm_ordinary_record_value(e->b)
        && casm_ordinary_record_value(e->c);
    default : return true;
  }
}
static const char *const cross_regs[] = {
  "rax", "rcx", "rdx", "rbx", "rsp", "rbp", "rsi", "rdi", "r8", "r9", "r10",
  "r11", "r12", "r13", "r14", "r15"
};
static CV casm_full(CL *c,const Stmt *s,const CInlinePlan *inl,const char *text,
                    unsigned inputs,unsigned outputs,unsigned writes) {
  const FeAsm *a = s->assembly;
  CirAsm *o = fe_alloc(sizeof(*o));
  *o = (CirAsm){
    .text = text ? text : a->text, .extended = a->extended,
    .is_volatile = a->is_volatile, .clobbers = a->clobbers, .labels = a->labels,
    .label_spellings = a->label_spellings, .serial = ++*c->asmserial
  };
  for (FeAsmArg *p=a->outputs;p;p=p->next)++o->nops;
  for (FeAsmArg *p=a->inputs;p;p=p->next)++o->nops;
  unsigned state = inputs | outputs;
  for (unsigned r=0;r<16;r++)if (state&(1u<<r))o->nops++;
  o->ops = o->nops ? fe_alloc(sizeof(*o->ops)*o->nops) : NULL;
  size_t j = 0;
  for (int isout=1;isout>=0;--isout)for (FeAsmArg *p=isout?a->outputs:a->inputs;p;p=p->next) {
    const Expr *e = p->expr;
    if (!isout&&casm_decays_input(p->constraint))e = p_value((Expr*)e);
    CirAsmOperand *item = &o->ops[j++];
    *item = (CirAsmOperand){
      .name = p->name, .constraint = p->constraint, .type = cir_type(e->type),
      .output = !!isout,
      .fixed_register = e->kind == X_VAR ? fe_var_register_name(e->var) : NULL
    };
    if (!isout&&casm_gpr_only(item->constraint)&&
       (e->type->kind==TY_STRUCT||e->type->kind==TY_UNION)) {
      /* GCC's small record inputs use one integer register containing
         the object's bytes, regardless of its SysV call classification.
         CIR record expressions already yield their storage address, so
         stage a single unsigned load of exactly the object size. */
      unsigned n = e->type->size;
      if (n!=1&&n!=2&&n!=4&&n!=8)
      fe_error(e->loc,"asm register input record must be 1, 2, 4, or 8 bytes");
      if (!casm_ordinary_record_value(p->expr))
      fe_error(e->loc,"volatile, atomic, or named-address-space record asm register inputs are unsupported");
      item->type = cir_type(fe_integer(n*8,true,n==8?4:n==4?3:n==2?2:1));
      item->address = cexpr(c,e);
      continue;
    }
    if (e->kind==X_VAR&&e->var->kind==V_GLOBAL_RSP) {
      item->fixed_register = NULL;
      item->stack_pointer = true;
      continue;
    }
    if (inl && inl->immediate[j-1]) {
      Expr *constant = inl->immediate[j-1];
      if (!strcmp(item->constraint,"i")&&
         cir_static_asm_address(c->m,constant,&item->symbol,&item->addend))continue;
      item->integer_const = true;
      item->imm = p_const(NULL,constant);
      continue;
    }
    if (e->kind==X_FIELD && e->field->bit_width && isout)fe_error(e->loc,"asm output bit-fields not implemented");
    if (!isout&&!strcmp(item->constraint,"i")&&
       cir_static_asm_address(c->m,(Expr*)e,&item->symbol,&item->addend))continue;
    if (!isout&&p_is_ice((Expr*)e)) {
      item->integer_const = true;
      item->imm = p_const(NULL,(Expr*)e);
    }
    if (clvalue(e)&&!(e->kind==X_FIELD&&e->field->bit_width))item->address =
        caddr(c,e);
    else if (!isout&&fe_is_integer(e->type)&&e->type->bits>64&&!strcmp(item->constraint,"g")) {
      /* The generic constraint permits a memory operand; this wide
         rvalue cannot use an x86 GPR or a native-width immediate. */
      CV value = cexpr(c,e);
      item->address = ctmp(c,e->type,e->loc);
      cstore(c,e->type,item->address,value,e->loc);
    }
    else if (!isout)item->value = cexpr(c,e);
    else fe_error(e->loc,"asm output must designate an object");
  }
  if (writes&~state) {
    o->clobbers = (Strs){0};
    for (size_t n=0;n<a->clobbers.len;n++)fe_strpush(&o->clobbers,a->clobbers.data[n]);
    for (unsigned r=0;r<16;r++)if ((writes&~state)&(1u<<r))fe_strpush(&o->clobbers,cross_regs[r]);
  }
  for (unsigned r=0;r<16;r++)if (state&(1u<<r)) {
    unsigned mask = 1u << r;
    bool read = (inputs&mask) != 0, write = (outputs&mask) != 0;
    CirAsmOperand *op = &o->ops[j++];
    *op = (CirAsmOperand){
      .constraint = write ? (read ? "+r" : "=r") : "r",
      .fixed_register = cross_regs[r],
      .type = cir_type(c->u64), .output = write, .address = c->cross_home[r]
    };
  }
  CirType selector = o->labels.len ? cir_type(fe_integer(32,true,3)) : (CirType){0};
  return ci(c,(CirInst){.op=CIR_ASM,.type=selector,.asm_data=o,.loc=s->loc});
}
static CV casm_with_immediates(CL *c,const Stmt *s,const CInlinePlan *inl) {
  return casm_full(c,s,inl,NULL,0,0,0);
}
static CV casm(CL *c,const Stmt *s) {
  return casm_with_immediates(c,s,NULL);
}
#include "emit_cir_cross_asm.inc"
#include "emit_cir_stmt.inc"

#include "emit_cir_local_truth.inc"
#include "emit_cir_live.inc"
#include "emit_cir_dead_cfg.inc"
#include "emit_cir_terminal_return.inc"
#include "emit_cir_link_live.inc"
#include "emit_cir_private_bool.inc"
#include "emit_cir_init_sections.inc"
#include "emit_cir_const_bytes.inc"
/* Only source definitions can supply this fact. It says nothing about
   arbitrary derived pointers or other contexts the function can call. */
static bool crestrict_byte_param(const Var *v,bool read) {
  const Type *t = fe_var_declared_param_type(v);
  if (!t||t!=v->type||t->kind!=TY_PTR||!t->is_restrict||t->is_const||
     t->is_volatile||t->is_atomic||t->address_space)return false;
  t = t->base;
  return t && t->kind == TY_INT && t->bits == 8 && t->size == 1 && t->rank == 1
      && t->uns &&
  !t->is_plain_char && !t->is_volatile && !t->is_atomic && !t->address_space &&
  (read || !t->is_const);
}
static bool crestrict_byte_pair(const Var *v,const Type *ft) {
  if (fe_var_lexical_owner(v)||ft->old_style||ft->vararg||ft->base->kind!=TY_VOID)return false;
  const Stmt *body = v->body && v->body->kind == S_BLOCK ? v->body->body : NULL;
  if (!body||body->kind!=S_FOR)return false;
  if (body->next&&(body->next->kind!=S_RETURN||body->next->expr||body->next->next))
  return false;
  const Var *d = ft->params, *r = d ? d->next : NULL;
  return r && !r->next && crestrict_byte_param(d,false) && crestrict_byte_param(r,true);
}

static void cstartup_entry(CirModule *m,const Var *v,unsigned encoded,bool fini,unsigned id) {
  if (!encoded)return;
  unsigned priority = encoded-1;
  char *name = fe_alloc(48);
  snprintf(name,48,".c23.startup.%u",id);
  const char *section = fini ? ".fini_array" : ".init_array";
  if (priority!=65535) {
    char *custom = fe_alloc(32);
    snprintf(custom,32,"%s.%05u",section,priority);
    section = custom;
  }
  CirReloc *reloc = fe_alloc(sizeof(*reloc));
  *reloc = (CirReloc){.width = 8, .symbol = linkname(v)};
  cir_add_data(m,(CirData){.name=name,.size=8,.align=8,.relocs=reloc,.nrelocs=1,
                           .section=section,.internal=true});
}
/* d.txt P0/P1: declaration-level object/mutability classification and optional
 * origin census (AIR_MEM_ORIGIN_CENSUS=1; opt-out --no-air-direct-scalar).
 * Walks the function body once to identify exact-width scalar parameters whose
 * address is never taken and which are never mutated after entry, allowing
 * direct CIR_PARAM SSA binding via cbind_value() with zero CIR_LOCAL/LOAD/STORE. */
typedef struct {
  uint64_t params_total, params_direct;
  uint64_t params_rej_mut_addr, params_rej_type, params_rej_qual,
      params_rej_barrier;
  uint64_t locals_total, locals_readonly_scalar, locals_direct;
} CMemOriginCensus;

#include "emit_cir_source_facts.inc"
void fe_lower_cir(CirModule *m,Var *globals,FeVisibility default_visibility) {
  const char *nuw_trial = getenv("AIR_CIR_GUARDED_NUW_TRIAL");
  bool guarded_nuw = nuw_trial && !strcmp(nuw_trial,"1") &&
      !m->lto && !m->llvm_source_name && !m->kernel_image && !m->sanitizer;
  const char *zero_mask = getenv("AIR_C23_EXPERIMENT_BITFIELD_ZERO_MASK");
  bool omit_zero_bitfield_bytes = zero_mask && !strcmp(zero_mask,"1") &&
  !m->kernel_image && !m->llvm_source_name;
  const char *trace_zero_bitfield_bytes = getenv("AIR_C23_TRACE_BITFIELD_ZERO_MASK");
  bool direct_scalar_opt = m->direct_scalar_params;
  CMemOriginCensus census = {0};
  CMemOriginCensus *census_ptr = m->mem_origin_census ? &census : NULL;
  CByteMap maps[C_BYTE_MAP_LIMIT] = {0};
  CirLiteralIndex literal_index = {0};
  m->literal_index = &literal_index;
  if (m->constant_byte_order!=CIR_BYTES_UNKNOWN)
  for (Var *v=globals;v;v=v->next)
  if (v->kind==V_FUNCTION)cfold_const_bytes(v,m->constant_byte_order);
  live_definitions(globals);
  CCallbacks *callbacks = m->inline_small ? ccallbacks(globals) : NULL;
  unsigned asmserial = 0, startup = 0;
  cir_static_objects(m,globals);
  for (const Var *v=globals;v;v=v->next) {
    /* The later native CIR byte rules decline modules with file assembly. */
    if (v->kind==V_MODULE_ASM)m->native_byte_loops = false;
    const FeAttrs *va = fe_var_attrs(v);
    if ((v->kind==V_FUNCTION||v->kind==V_OBJECT)&&!v->internal) {
      FeVisibility visibility = va ? va->visibility : FE_VIS_NONE;
      /* GCC's TU default applies to emitted definitions, including tentative
         object definitions and aliases. It does NOT turn unrelated external
         declarations into local-binding references. A C inline-only body is
         likewise not an ELF definition. Explicit declaration attributes win
         even when the default is hidden. Keep them distinct from the option
         for source attribute queries. */
      if (visibility==FE_VIS_NONE&&default_visibility!=FE_VIS_DEFAULT&&
         default_visibility!=FE_VIS_NONE&&
         (fe_var_link_alias(v)||(v->defined&&!v->external&&!v->inline_only)))
      visibility = default_visibility;
      if (visibility!=FE_VIS_NONE)
      cir_add_visibility(m,(CirVisibility){linkname(v),visibility,
          va&&va->weak&&!v->defined},v->loc);
    }
  }
  for (const Var *v=globals;v;v=v->next) {
    fe_reflect_declaration(v);
    if (v->kind==V_MODULE_ASM) {
      fe_strpush(&m->file_asm,v->initializer->str_bytes);
      continue;
    }
    const FeAttrs *va = fe_var_attrs(v);
    const Var *la = fe_var_link_alias(v);
    if (la || (va&&va->weak&&!v->defined)) {
      cir_add_link(m,(CirLink){.name=linkname(v),.target=la?linkname(la):NULL,
                             .internal=v->internal,.weak=va&&va->weak});
    }
    if (v->kind==V_FUNCTION&&(v->native_live||la)&&va) {
      if (va->ctor_priority)cstartup_entry(m,v,va->ctor_priority,false,startup++);
      if (va->dtor_priority)cstartup_entry(m,v,va->dtor_priority,true,startup++);
    }
    if (v->kind!=V_FUNCTION||!v->native_live)continue;
    Type *ft = fe_var_definition_type(v);
    const Var *vowner = fe_var_lexical_owner(v);
    if (!complex_abi_supported(ft->base,ft))fe_error(v->loc,"native complex function result ABI is not implemented");
    for (Var *p=ft->params;p;p=p->next)if (!complex_abi_supported(p->type,ft))
    fe_error(p->loc,"native complex parameter ABI is not implemented");
    if (!ft->ms_abi) {
      unsigned feats = fn_vector_features(m->x64_vector_base,va);
      check_vector_width(ft->base,feats,v->loc);
      for (const Var *arg=ft->params;arg;arg=arg->next)check_vector_width(arg->type,feats,arg->loc);
    }
    check_vector_abi(ft->base,ft,true,!!m->llvm_source_name,v->loc);
    for (const Var *p=ft->params;p;p=p->next)check_vector_abi(p->type,ft,false,!!m->llvm_source_name,p->loc);
    Type *pointer = fe_ptr(fe_basic(TY_VOID,0));
    size_t n = vowner ? 1 : 0;
    for (Var *p=ft->params;p;p=p->next)++n;
    CirType *params = n ? fe_alloc(n*sizeof(*params)) : NULL;
    size_t j = 0;
    if (vowner)params[j++] = cir_type(pointer);
    for (Var *p=ft->params;p;p=p->next)params[j++] = cir_type(ft->ms_abi&&p->type->kind==TY_VECTOR?pointer:p->type->transparent_union?p->type->fields->type:
        ft->old_style?fe_default_arg_type(p->type):p->type);
    CHome inline_homes[C_HOME_INLINE];
    CL c = {
      .maps = maps, .home_inline = inline_homes, .m = m, .fn = v,
      .callbacks = callbacks, .inline_budget = m->inline_small ? 4096u : 512u,
      .asmserial = &asmserial, .i64 = fe_integer(64,false,4), .u64 = fe_integer(64,true,4),
      .u8 = fe_integer(8,true,1), .ptr = pointer, .boolean = fe_basic(TY_BOOL,1),
      .sint = fe_integer(32,false,3)
    };
    c.omit_zero_bitfield_bytes = omit_zero_bitfield_bytes;
    c.trace_zero_bitfield_bytes = trace_zero_bitfield_bytes;
    c.unroll_budget = m->unroll_loops && cunroll_eligible(v->body) ?
    (m->unroll_budget ? m->unroll_budget : 96) : 0;
    c.unroll_max_trip = m->unroll_max_trip ? m->unroll_max_trip : 8;
    c.peel_budget = m->peel_loops ? 64 : 0;
    c.trace_budget = m->trace_tails ? 24 : 0;
    c.f = cir_function(m,linkname(v),cir_type(ft->base),params,n,v->internal,ft->vararg);
    if (m->llvm_source_name) {
      bool aggregate = c.f->result.kind == CIR_AGG;
      for (size_t j=0;j<n;j++)aggregate |= params[j].kind == CIR_AGG;
      if (aggregate) {
        uint32_t *shape = fe_alloc((n+1)*sizeof *shape);
        shape[0] = cir_llvm_shape(ft->base);
        size_t j = vowner ? 2 : 1;
        for (Var *p=ft->params;p;p=p->next)shape[j++] = cir_llvm_shape(p->type);
        c.f->llvm_shapes = shape;
      }
    }

    c.f->x64_isa = v->x64_isa;
    c.f->x64_isa_valid = true;
    {
      const FeAttrs *xf = fe_var_attrs(v);
      if (xf) {
        c.f->x64_vector_on = xf->vector_on;
        c.f->x64_vector_off = xf->vector_off;
      }
    }
    c.f->source_restrict_byte_pair = crestrict_byte_pair(v,ft);
    /* Keep source `restrict` qualifiers on pointer parameters. This is a
       native-source hint only: the CIR type/ABI is unchanged and no wire
       format transports it, so consumers must treat absence as "unknown". */
    if (n) {
      c.f->param_restrict = fe_alloc(n);
      memset(c.f->param_restrict,0,n);
      size_t rj = vowner ? 1 : 0;
      for (Var *p=ft->params;p;p=p->next,++rj)
      c.f->param_restrict[rj] = p->type->kind == TY_PTR && p->type->is_restrict;
    }
    c.f->loc = v->loc;
    c.f->ms_abi = ft->ms_abi;
    c.f->preserve_none = ft->preserve_none;
    c.f->section = va ? va->section : NULL;
    c.f->source_heat = va ? va->heat : FE_HEAT_NONE;
    c.f->retain = va && va->retain;
    /* Keep debug-visible ordinary functions unless optimized and the source
       actually referenced them. A prior caller may disappear after folding. */
    /* A mandatory handler cannot be inlined into a caller whose own return
       continuation differs. It may still inline its private callees and
       optimize its own locals: the guaranteed outgoing instruction carries
       its own marker through CIR and native emission. */
    c.f->has_musttail = v->rare && v->rare->has_musttail;
    c.f->noipa = csource_noipa(v);
    c.f->noinline = (va && va->noinline) || ctail_boundary(v);
    c.f->always_inline = (va && va->always_inline) && !c.f->noinline;
    c.f->inline_hint = (v->inline_hint || c.f->always_inline) && !c.f->noinline;
    const char *van = fe_var_asm_name(v);
    c.f->private_unplaced = v->internal && !van && !la && !c.f->noipa &&
    !(va && (va->used || va->retain || va->weak || va->section || va->alias));
    c.f->maybe_unused_private = v->internal && (v->inline_hint ||
        (m->prune_orphan_statics && v->referenced && !van)) &&
    !(va && (va->used || va->retain || va->section));
    c.f->weak = va && va->weak;
    unsigned vla = fe_var_link_alignment(v);
    c.f->alignment = vla > ft->align ? vla : ft->align;
    c.block = cblock(&c);
    c.san_scope = (m->sanitizer&AIR_SAN_ADDRESS) && m->sanitizer_scope
        && !v->has_nested && !cstmt_has_label(v->body);
    c.fn_escape_barrier = cclassify_direct_scalars(m,v,ft,direct_scalar_opt!=0,census_ptr);
    c.f->has_escape_facts = !c.fn_escape_barrier;
    c.guarded_nuw = guarded_nuw && !c.fn_escape_barrier &&
        !ft->ms_abi && !cstmt_has_label(v->body);
    j = 0;
    if (vowner) {
      c.parent_frame = ci(&c,(CirInst){.op=CIR_PARAM,.type=params[j],.imm=j,.loc=v->loc});
      ++j;
    }
    for (Var *p=ft->params;p;p=p->next,++j) {
      bool member = p->type->transparent_union;
      bool byval = !member && m->conserve_stack && crecord(p->type);
      bool direct = !member && !byval && p->cir_direct_scalar;
      /* Spill homes precede PARAM in CIR; direct and by-value bindings
         use the incoming SSA value without creating a local. */
      if (!byval&&!direct)cbind(&c,p);
      CV a = ci(&c,(CirInst){.op=CIR_PARAM,.type=params[j],.imm=j,.loc=p->loc});
      if (member)cstore(&c,p->type->fields->type,chome(&c,p),a,p->loc);
      else if (byval)cbind_at(&c,p,a);
      else {
        if (ft->old_style)a = ccast(&c,fe_default_arg_type(p->type),a,p->type,p->loc);
        if (direct)cbind_value(&c,p,a);
        else cstore(&c,p->type,chome(&c,p),a,p->loc);
      }
    }
    for (Var *l=v->locals;l;l=l->next)if (!l->native_immediate_alias&&!cvla(l->type)) {
      if (l->cir_direct_scalar)cbind_value(&c,l,0); /* initialized by its entry-prefix cdecl */
      else cbind(&c,l);
    }
    cbuild_frame(&c,ft);
    for (Var *p=ft->params;p;p=p->next)ccapture(&c,fe_var_declared_param_type(p));
    cscanregions(&c,v->body,NULL);
    cplan_cross_asm(&c,v->body,globals);
    cstmt(&c,v->body);
    if (!c.ended) {
      Type *r = ft->base;
      if (r->kind==TY_VOID)cret(&c,0,v->loc);
      else if (crecord(r)) {
        CV tmp = ctmp(&c,r,v->loc);
        cret(&c,tmp,v->loc);
      }
      else {
        CV zero = r->kind == TY_FLOAT ? cfloat(&c,r,0,v->loc) : cint(&c,r,0,v->loc);
        cret(&c,zero,v->loc);
      }
    }
    cprune_unreachable(c.f);
    for (CLabel *l=c.labels;l;l=l->next)if (!l->defined)fe_error(v->loc,"undefined label %s",l->name);
    free(c.home_entries);
    chome_dispose(&c);
  }
  free(callbacks);
  if (census_ptr)
  fprintf(stderr,
            "AIR_MEM_ORIGIN_CENSUS params=%llu direct=%llu rej_mut_addr=%llu rej_type=%llu rej_qual=%llu rej_barrier=%llu locals=%llu locals_ro_scalar=%llu locals_direct=%llu\n",
            (unsigned long long)census.params_total,
            (unsigned long long)census.params_direct,
            (unsigned long long)census.params_rej_mut_addr,
            (unsigned long long)census.params_rej_type,
            (unsigned long long)census.params_rej_qual,
            (unsigned long long)census.params_rej_barrier,
            (unsigned long long)census.locals_total,
            (unsigned long long)census.locals_readonly_scalar,
            (unsigned long long)census.locals_direct);
  cprivate_bool_branches(m);
  cprune_unused_private_definitions(m);
  cprune_unused_private_data(m,globals);
  cinherit_kernel_init_section(m);
  m->literal_index = NULL;
  free(literal_index.slots);
}
