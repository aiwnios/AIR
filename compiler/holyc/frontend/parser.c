#include <stddef.h>
#include <stdlib.h>
#if defined(__APPLE__)
#  include <libkern/OSCacheControl.h>
#endif
#include <stdint.h>
extern int64_t DoNothing(void);
#include "aiwn_arch.h"
#include "aiwn_asm.h"
#include "aiwn_backend.h"
#include "aiwn_except.h"
#include "runtime/fs/aiwn_fs.h"
#include "runtime/core/aiwn_hash.h"
#include "aiwn_lexparser.h"
#include "aiwn_mem.h"
#include "air/expr.h"
#include "aiwn_multic.h"
#include "aiwn_sort.h"
#include "hc_ir_mirror.h"
/* Matches the internal suffix bits set by frontend/lex.c. */
#define LEXF_POSIT32 (INT64_C(1) << 16)
#define LEXF_POSIT64 (INT64_C(1) << 17)
#if defined(AIWN_HAVE_HOLYC_POSIT)
#  include "air/posit_math.h"
#endif
/* The shared reflection description lives in AIR's public headers. An older
   compatible AIR source override need not supply it. */
#if defined(__has_include)
#  if __has_include("air/scalar_storage.h")
#    include "air/scalar_storage.h"
#    define AIWN_HOLYC_SHARED_REFLECT 1
#  endif
#endif
#ifndef AIWN_HOLYC_SHARED_REFLECT
#  define AIWN_HOLYC_SHARED_REFLECT 0
#endif
#if AIWN_ARCH_E2K
#include "runtime/platform/e2k/e2k_runtime.h"
#endif
#include <assert.h>
#include <limits.h>
#include <stdarg.h>
#include <string.h>
#if defined(AIWN_EXPERIMENTAL_SEED_PRIVATE_F32)
/* One C-owned boot-override unit with two private declarations.
 * The current unfinished definition and live entries are tracked separately.
 * This metadata is reset by the C seed, never read through a packed HolyC class. */
#define SEED_SCALAR_LIMIT 2u
typedef struct SeedScalarBinding {
  CHashFun *decl;
  void *entry;
} SeedScalarBinding;
static _Thread_local struct {
  CCmpCtrl *owner;
  CHashTable *table;
  SeedScalarBinding bindings[SEED_SCALAR_LIMIT];
  unsigned count;
  int raw;
} seed_scalar;

static SeedScalarBinding *seed_scalar_find(const void *symbol) {
  if (symbol)
    for (unsigned i=0;i<seed_scalar.count;++i)
      if (symbol==seed_scalar.bindings[i].decl) return &seed_scalar.bindings[i];
  return NULL;
}

void AiwnSeedScalarScope(CCmpCtrl *owner, int raw) {
  if (seed_scalar.table)
    for (unsigned i=seed_scalar.count;i>0;--i)
      HashRemove(&seed_scalar.bindings[i-1].decl->base.base,seed_scalar.table);
  memset(&seed_scalar,0,sizeof seed_scalar);
  seed_scalar.owner=owner;
  seed_scalar.table=owner ? Fs->hash_table : NULL;
  seed_scalar.raw=owner ? raw : RT_UNDEF;
}

static int seed_scalar_unit(const CCmpCtrl *owner) {
  return owner && owner==seed_scalar.owner && seed_scalar.table==Fs->hash_table &&
         !owner->backend_user_data4 &&
         !(owner->flags&CCF_AOT_COMPILE);
}

static int AiwnSeedScalarBody(const CCmpCtrl *owner) {
  if (!seed_scalar_unit(owner)) return RT_UNDEF;
  const SeedScalarBinding *binding=seed_scalar_find(owner->cur_fun);
  return binding && !binding->entry ? seed_scalar.raw : RT_UNDEF;
}

static int seed_scalar_signature(const CHashFun *f) {
  const CMemberLst *m=f->base.members_lst;
  const int bytes=seed_scalar.raw==RT_P64 ? 8 : 4;
  if (f->argc<1 || f->argc>AIWN_SEED_SCALAR_MAX_ARGS || f->base.member_cnt!=f->argc || f->base.flags ||
      f->return_class->raw_type!=seed_scalar.raw || f->return_class->ptr_star_cnt ||
      f->return_class->sz!=bytes) return 0;
  for (int i=0;i<f->argc;++i,m=m->next)
    if (!m || m->dim.next || m->fun_ptr || m->flags || m->reg!=REG_NONE ||
        m->member_class->raw_type!=seed_scalar.raw || m->member_class->ptr_star_cnt ||
        m->member_class->sz!=bytes) return 0;
  return !m;
}

int AiwnSeedScalarEmission(const CCmpCtrl *owner, unsigned *nargs) {
  const int raw=AiwnSeedScalarBody(owner);
  if (raw==RT_UNDEF) return raw;
  const CHashFun *f=owner->cur_fun;
  /* PrsDecl marks its exact declaration external only during Compile(). */
  if (f->base.base.type!=(HTT_FUN|HTF_EXTERN) || f->fun_ptr!=DoNothing || f->orig_fun_ptr ||
      HashFind(f->base.base.str,Fs->hash_table,HTT_FUN,1)!=(const void *)f ||
      !seed_scalar_signature(f)) return RT_UNDEF;
  *nargs=(unsigned)f->argc;
  return raw;
}

void *AiwnSeedScalarEntry(const CCmpCtrl *owner, const void *symbol, const void *signature, int raw, int nargs) {
  if (raw!=seed_scalar.raw || !seed_scalar_unit(owner) || !owner->cur_fun ||
      symbol!=signature) return NULL;
  const SeedScalarBinding *binding=seed_scalar_find(symbol);
  if (!binding || !binding->entry) return NULL;
  const CHashFun *f=binding->decl;
  if (f->base.base.type!=HTT_FUN || f->fun_ptr!=binding->entry || f->orig_fun_ptr ||
      HashFind(f->base.base.str,Fs->hash_table,HTT_FUN,1)!=(const void *)f ||
      !seed_scalar_signature(f) || (nargs>=0 && nargs!=f->argc)) return NULL;
  return binding->entry;
}

static const char *seed_scalar_name(void) {
  return seed_scalar.raw==RT_P64 ? "P64" : seed_scalar.raw==RT_P32 ? "P32" : "F32";
}
#endif

CCodeCtrl *CodeCtrlPush(CCmpCtrl *ccmp) {
  CCodeCtrl *cctrl;
  cctrl = A_CALLOC(sizeof(CCodeCtrl), ccmp->hc);
  *cctrl = (CCodeCtrl){
      .hc = ccmp->hc,
      .next = ccmp->code_ctrl,
      .ir_head_idx = 0,
      .code_misc = A_CALLOC(sizeof(CQue), cctrl->hc),
  };
  CIR_Init(cctrl);
  CIR_AT(cctrl->ir, CIR_HEAD)->op = IC_NOP; // C-side sentinel op
  QueInit(cctrl->code_misc);
  ccmp->code_ctrl = cctrl;
  return cctrl;
}

CCodeCtrl *CodeCtrlPopNoFree(CCmpCtrl *cc) {
  CCodeCtrl *ctrl = cc->code_ctrl;
  cc->code_ctrl = ctrl->next;
  return ctrl;
}

void CodeCtrlAppend(CCmpCtrl *ccmp, CCodeCtrl *ct) {
  CCodeCtrl *parent = ccmp->code_ctrl;
  CIRArray *pa = parent->ir, *ca = ct->ir;
  if (ca && ca->n) {
    int32_t base = pa->n, i;
    // Nodes live inside the chunk arenas now: grow the parent by whole chunks
    // and copy the node structs (pointers stay valid because chunks never
    // move).
    CIR_Reserve(parent, ca->n + 1);
    for (i = 1; i <= ca->n; i++) {
      CIRNode *src = CIR_AT(ca, i);
      CIRNode *n = CIR_AT(pa, base + i);
      *n = *src;
      if (n->prev)
        n->prev += base;
      if (n->next)
        n->next += base;
      if (n->fwd)
        n->fwd += base;
      if (n->arg1)
        n->arg1 += base;
      if (n->arg2)
        n->arg2 += base;
      if (n->callee)
        n->callee += base;
      n->idx = base + i;
      if (n->order_pos >= 0)
        n->order_pos = 1; // keep emitted marker for CIR_RebuildOrder
    }
    pa->n += ca->n;
    // splice the moved chain in right after the parent sentinel
    int32_t first = CIR_AT(ca, 0)->next ? CIR_AT(ca, 0)->next + base : 0;
    int32_t last = CIR_AT(ca, 0)->prev ? CIR_AT(ca, 0)->prev + base : 0;
    int32_t nx = CIR_AT(pa, 0)->next;
    if (first) {
      CIR_AT(pa, 0)->next = first;
      CIR_AT(pa, last)->next = nx;
      CIR_AT(pa, first)->prev = 0;
      CIR_AT(pa, nx)->prev = last;
    }
    ca->n = 0;
  }

  CQue *head = ccmp->code_ctrl->code_misc, *next;
  // Splice ct's misc queue in once.  The old verbatim second copy re-linked
  // ct->last to ct->first and orphaned the parent's original first misc.
  next = head->next;
  if (ct->code_misc->next != ct->code_misc->last) {
    head->next = ct->code_misc->next;
    next->last = ct->code_misc->last;
    ct->code_misc->last->next = next;
    ct->code_misc->next->last = head;
  }
  // Transfer "ownership" of the code-miscs (the IR array was merged above).
  QueInit(ct->code_misc);
}
static void ArrayDimDel(CArrayDim *dim) {
  if (dim->next)
    ArrayDimDel(dim->next);
  A_FREE(dim);
}
static void HashFunDel(CHashFun *fun);
CHashClass *PrsType(CCmpCtrl *ccmp, CHashClass *base, char **name,
                    CHashFun **fun, CArrayDim *dim);
static void MemberLstDel(CMemberLst *lst) {
  A_FREE(lst->str);
  if (lst->next)
    MemberLstDel(lst->next);
  if (lst->fun_ptr)
    HashFunDel(lst->fun_ptr);
  // Dont free ->dim as it is not MAlloc'ed(it is a member)
  if (lst->dim.next)
    ArrayDimDel(lst->dim.next);
  A_FREE(lst);
}

static void HashFunDel(CHashFun *fun) {
  A_FREE(fun->fun_ptr);
  if (fun->base.members_lst)
    MemberLstDel(fun->base.members_lst);
  A_FREE(fun->import_name);
  A_FREE(fun->base.base.str);
  A_FREE(fun);
}
void CodeCtrlDel(CCodeCtrl *ctrl) {
  CCodeMisc *misc;
  for (misc = (CCodeMisc *)ctrl->code_misc->next;
       &misc->base != ctrl->code_misc; misc = (CCodeMisc *)misc->base.next) {
    switch (misc->type) {
    case CMT_STRING:
      if (!(misc->flags & CMF_STR_STOLEN))
        A_FREE(misc->str);
      break;
    case CMT_RELOC_U64:
    case CMT_LABEL:
    case CMT_STATIC_DATA:
      A_FREE(misc->str);
      break;
    case CMT_JMP_TAB:
      A_FREE(misc->jmp_tab);
      break;
    }
  }
  CIR_Del(ctrl);
  QueDel(ctrl->code_misc);
  A_FREE(ctrl);
}

CCodeMisc *CodeMiscNew(CCmpCtrl *ccmp, int64_t type) {
  CCodeMisc *misc = A_CALLOC(sizeof(CCodeMisc), ccmp->hc);
  misc->type = type;
  QueIns(&misc->base, ccmp->code_ctrl->code_misc->last);
  return misc;
}

CCodeCtrl *CodeCtrlPop(CCmpCtrl *ccmp) {
  CCodeCtrl *next = ccmp->code_ctrl->next, *c = ccmp->code_ctrl;
  CodeCtrlDel(c);
  ccmp->code_ctrl = next;
  return next;
}

int64_t PrsKw(CCmpCtrl *ccmp, int64_t);
int64_t PrsStmt(CCmpCtrl *ccmp);
int64_t PrsIf(CCmpCtrl *ccmp);     // YES
int64_t PrsDo(CCmpCtrl *ccmp);     // YES
int64_t PrsWhile(CCmpCtrl *ccmp);  // YES
int64_t PrsFor(CCmpCtrl *ccmp);    // YES
int64_t PrsSwitch(CCmpCtrl *ccmp); // YES
int64_t PrsScope(CCmpCtrl *ccmp);
int64_t PrsLabel(CCmpCtrl *ccmp);
int64_t PrsGoto(CCmpCtrl *ccmp);
int64_t PrsReturn(CCmpCtrl *ccmp);
AIWN_NORETURN int64_t ParseErr(CCmpCtrl *ctrl, char *fmt, ...);
int64_t PrsTry(CCmpCtrl *cctrl); // YES
int64_t PrsDecl(CCmpCtrl *ccmp, CHashClass *base, CHashClass *add_to,
                int64_t *is_func_decl, int64_t flags, char *import_name);
int64_t PrsSwitch(CCmpCtrl *cctrl);
CHashClass *PrsClass(CCmpCtrl *cctrl, int64_t flags);
CMemberLst *MemberFind(char *needle, CHashClass *cls);
CCmpCtrl *CmpCtrlDel(CCmpCtrl *d) {
  HeapCtrlDel(d->hc);
  A_FREE(d);
  return NULL;
}
// Register one STAR_CNT-variant class for a C frontend internal raw type.
static void AddRawTypeClass(char *name, int64_t rt, int64_t sz) {
  CHashClass *cls = A_CALLOC(sizeof(CHashClass) * STAR_CNT, NULL);
  for (int64_t i = 0; i != STAR_CNT; i++) {
    cls[i].base.str = A_STRDUP(name, NULL);
    cls[i].base.type = HTT_CLASS;
    if (!i) {
      cls[i].raw_type = rt;
      cls[i].sz = sz;
    } else {
      cls[i].raw_type = RT_PTR;
      cls[i].sz = sizeof(void *);
    }
    cls[i].ptr_star_cnt = i;
    cls[i].use_cnt++;
  }
  HashAdd(&cls->base, Fs->hash_table);
}

CCmpCtrl *CmpCtrlNew(CLexer *lex) {
  int64_t idx;
  CCmpCtrl *ccmp;
  *(ccmp = A_MALLOC(sizeof(CCmpCtrl), NULL)) = (CCmpCtrl){
      .lex = lex, .hc = HeapCtrlInit(NULL, Fs, 0), .final_hc = Fs->code_heap};
  struct {
    char *name;
    int64_t rt;
    int64_t sz;
  } static raw_types[] = {
      {"U0", RT_U0, 0},     {"U8i", RT_U8i, 1},   {"I8i", RT_I8i, 1},
      {"U16i", RT_U16i, 2}, {"I16i", RT_I16i, 2}, {"U32i", RT_U32i, 4},
      {"I32i", RT_I32i, 4}, {"U64i", RT_U64i, 8}, {"I64i", RT_I64i, 8},
      {"F64", RT_F64, 8},
#if defined(AIWN_NATIVE_HOLYC_F32)
      {"F32", RT_F32, 4},
#endif
#if defined(AIWN_HAVE_HOLYC_POSIT)
      {"P32", RT_P32, 4}, {"P64", RT_P64, 8},
#endif
  };
  for (idx = 0; idx != sizeof(raw_types) / sizeof(*raw_types); idx++) {
    if (!HashFind(raw_types[idx].name, Fs->hash_table, HTT_CLASS, 1)) {
      // Two distinct entries per raw type are intentional (inst=2 reaches the
      // earlier declaration); build each with the same helper.
      AddRawTypeClass(raw_types[idx].name, raw_types[idx].rt,
                      raw_types[idx].sz);
      AddRawTypeClass(raw_types[idx].name, raw_types[idx].rt,
                      raw_types[idx].sz);
    }
  }
  return ccmp;
}
// Forward the RPN cursor past a node's operands using the flat arity LUT.
CIRNode *ICFwd(CCodeCtrl *cc, CIRNode *rpn) {
  CIRArray *a = cc->ir;
  CIRNode *head = CIR_HEAD_NODE(cc);
  int64_t pending = 1;
  while (pending != 0) {
    if (!rpn || rpn == head)
      return head;
    pending += CIR_OpArityDelta(rpn);
    rpn = cir_node(a, rpn->next);
  }
  return rpn;
}

static char *PrsString(CCmpCtrl *ccmp, int64_t *sz) {
  char *ret = NULL, *tmp;
  int64_t len = 0;
  while (ccmp->lex->cur_tok == TK_STR) {
    len += ccmp->lex->str_len;
    tmp = A_CALLOC(len + 1, NULL);
    if (ret)
      memcpy(tmp, ret, len - ccmp->lex->str_len);
    A_FREE(ret);
    ret = tmp;
    memcpy(ret + (len - ccmp->lex->str_len), ccmp->lex->string,
           ccmp->lex->str_len);
    Lex(ccmp->lex);
    ret[len] = 0;
  }
  if (sz)
    *sz = len + 1;
  return ret;
}

CIRNode *ICArgN(CCodeCtrl *cc, CIRNode *rpn, int64_t n) {
  CIRNode *head = CIR_HEAD_NODE(cc);
  if (!rpn || rpn == head)
    return head;
  if (n == 1 && rpn->arg1)
    return CIR_AT(cc->ir, rpn->arg1);
  if (n == 2 && rpn->arg2)
    return CIR_AT(cc->ir, rpn->arg2);
  rpn = CIR_AT(cc->ir, CIR_AT(cc->ir, (rpn)->idx)->next);
  while (--n >= 0) {
    if (!rpn || rpn == head)
      return head;
    rpn = ICFwd(cc, rpn);
  }
  return rpn;
}
static void DumpRPNDim(CArrayDim *dim) {
  if (dim->next)
    DumpRPNDim(dim->next);
  printf("[%ld]", dim->cnt);
}
static void DumpRPNType(CCodeCtrl *cc, CIRNode *rpn) {
  int64_t stars;
  if (CIR_Class(rpn)) {
    stars = CIR_ClassStars(cc, rpn);
    if (CIR_ClassRaw(cc, rpn) != RT_FUNC)
      printf("%s", CIR_Class(rpn)[-stars].base.str);
    while (--stars >= 0)
      printf("*");
  }
  if (CIR_Dim(rpn))
    DumpRPNDim(CIR_Dim(rpn));
  switch (rpn->raw) {
    break;
  case RT_UNDEF:
    break;
  case RT_F64:
    printf("(RT_F64)");
    break;
  case RT_FUNC:
    printf("(RT_FUNC)");
    break;
  case RT_U0:
    printf("(RT_U0)");
    break;
  case RT_I8i:
    printf("(RT_I8i)");
    break;
  case RT_I16i:
    printf("(RT_I16i)");
    break;
  case RT_I32i:
    printf("(RT_I32i)");
    break;
  case RT_I64i:
    printf("(RT_I64i)");
    break;
  case RT_U8i:
    printf("(RT_U8i)");
    break;
  case RT_U16i:
    printf("(RT_U16i)");
    break;
  case RT_U32i:
    printf("(RT_U32i)");
    break;
  case RT_U64i:
    printf("(RT_U64i)");
    break;
  case RT_PTR:
    printf("(RT_PTR)");
  }
}

CIRNode *ParserDumpIR(CCodeCtrl *cc, CIRNode *rpn, int64_t indent) {
  int64_t idx;
  CIRNode *orig_rpn = rpn;
#define INDENT                                                                 \
  for (idx = 0; idx != indent; idx++)                                          \
    printf("  ");
  INDENT;
  switch (rpn->op) {
  case IC_MAX_F64:
    printf("MAX_F64:\n");
    goto binop;
  case IC_MAX_I64:
    printf("MAX_I64:\n");
    goto binop;
  case IC_MAX_U64:
    printf("MAX_U64:\n");
    goto binop;
  case IC_MIN_F64:
    printf("MIN_F64:\n");
    goto binop;
  case IC_MIN_I64:
    printf("MIN_I64:\n");
    goto binop;
  case IC_MIN_U64:
    printf("MIN_U64:\n");
    goto binop;
  case IC_LOCK:
    printf("IC_LOCK:\n");
    ParserDumpIR(cc, CIR_AT(cc->ir, CIR_AT(cc->ir, (rpn)->idx)->next),
                 indent + 1);
    goto ret;
  case IC_RAW_BYTES:
    printf("RAW_BYTES:%lld\n", (long long)rpn->length);
    goto ret;
  case __IC_STATICS_SIZE:
    printf("STATICS_SZ:%ld\n", rpn->integer);
    goto ret;
    break;
  case __IC_SET_STATIC_DATA:
    printf("SET_STATIC_DATA:%ld(%ld)\n", rpn->misc->integer,
           rpn->misc->str_len);
    goto ret;
    break;
  case __IC_STATIC_REF:
    printf("SET_STATIC_REF:(%ld)", rpn->integer);
    DumpRPNType(cc, rpn);
    printf("\n");
    goto ret;
  case IC_SHORT_ADDR:
    printf("SHORT_ADDR:%s\n", rpn->misc->str);
    return ICFwd(cc, rpn);
  case IC_RELOC:
    printf("RELOC:%s\n", rpn->misc->str);
    return ICFwd(cc, rpn);
  case IC_TO_BOOL:
    printf("TO_BOOL\n");
    goto unop;
  case IC_GET_VARGS_PTR:
    printf("GET_VARGS_PTR:\n");
    return ParserDumpIR(cc, 
        CIR_AT(cc->ir, CIR_AT(cc->ir, (rpn)->idx)->next),
        indent + 1);
  case __IC_VARGS:
    printf("VARGS:%d\n", rpn->length);
    rpn = CIR_AT(cc->ir, CIR_AT(cc->ir, (rpn)->idx)->next);
    for (idx = 0; idx != orig_rpn->length; idx++) {
      ParserDumpIR(cc, rpn, indent + 1);
      rpn = ICFwd(cc, rpn);
    }
    return rpn;
  case IC_GOTO_IF:
    printf("GOTO_IF:%p\n", rpn->misc);
    goto unop;
    break;
  case __IC_SET_FRAME_SIZE:
    printf("SET_FRAME_SIZE: %p\n", (void *)(uintptr_t)rpn->integer);
    return CIR_AT(cc->ir, CIR_AT(cc->ir, (rpn)->idx)->next);
  case __IC_ARG:
    printf("ARG %p\n", (void *)(uintptr_t)rpn->integer);
    goto unop;
  case IC_STATIC:
    printf("STATIC %p ", (void *)(uintptr_t)rpn->integer);
    DumpRPNType(cc, rpn);
    printf("\n");
    goto ret;
  case IC_TYPECAST:
    printf("TYPECAST");
    DumpRPNType(cc, rpn);
    printf("\n");
    ParserDumpIR(cc, CIR_AT(cc->ir, CIR_AT(cc->ir, (rpn)->idx)->next),
                 indent + 1);
    goto ret;
    break;
  case IC_SUB_RET:
    printf("IC_SUB_RET\n");
    goto ret;
    break;
  case IC_SUB_PROLOG:
    printf("IC_SUB_PROLOG\n");
    goto ret;
    break;
  case IC_SUB_CALL:
    printf("IC_SUB_CALL\n");
    goto ret;
    break;
  case IC_UNBOUNDED_SWITCH:
    printf("SWITCH[]");
  swit:
    ParserDumpIR(cc, ICArgN(cc, rpn, 0), indent + 1);
    goto ret;
    break;
  case IC_TO_I64:
    printf("TOI64");
    goto unop;
  case IC_TO_F64:
    printf("TOF64");
    goto unop;
    break;
  case IC_BOUNDED_SWITCH:
    printf("SWITCH()\n");
    goto swit;
    break;
  case IC_GS:
    printf("GS:%p\n", (void *)(uintptr_t)rpn->integer);
    goto unop;
  case IC_FS:
    printf("FS:%p\n", (void *)(uintptr_t)rpn->integer);
    goto unop;
  case __IC_CALL:
  case IC_CALL:
    rpn = CIR_AT(cc->ir, CIR_AT(cc->ir, (rpn)->idx)->next);
    printf("CALL");
    DumpRPNType(cc, orig_rpn);
    printf("\n");
    for (idx = 0; idx != orig_rpn->length; idx++) {
      ParserDumpIR(cc, rpn, indent + 1);
      rpn = ICFwd(cc, rpn);
    }
    ParserDumpIR(cc, rpn, indent + 1);
    goto ret;
    break;
  case IC_COMMA:
    printf(",");
    DumpRPNType(cc, orig_rpn);
    goto binop;
    break;
  case IC_BT:
    printf("BT");
    goto binop;
  case IC_BTR:
    printf("BTR");
    goto binop;
  case IC_BTS:
    printf("BTS");
    goto binop;
  case IC_BTC:
    printf("BTC");
    goto binop;
  case IC_LBTR:
    printf("LBTR");
    goto binop;
  case IC_LBTS:
    printf("LBTS");
    goto binop;
  case IC_LBTC:
    printf("LBTC");
    goto binop;
  case IC_BASE_PTR:
    printf("FRAME(%ld)", rpn->integer);
    DumpRPNType(cc, orig_rpn);
    printf("\n");
    goto ret;
    break;
  case IC_IREG:
    printf("IREG(%ld)", rpn->integer);
    DumpRPNType(cc, orig_rpn);
    printf("\n");
    goto ret;
    break;
  case IC_FREG:
    printf("FREG(%ld)", rpn->integer);
    DumpRPNType(cc, orig_rpn);
    printf("\n");
    goto ret;
    break;
  case IC_LOAD:
    printf("IC_LOAD\n");
    goto binop;
    break;
  case IC_STORE:
    printf("IC_STORE\n");
    goto binop;
    break;
  case IC_RET:
    printf("RETURN\n");
    ParserDumpIR(cc, CIR_AT(cc->ir, CIR_AT(cc->ir, (rpn)->idx)->next),
                 indent + 1);
    goto ret;
    break;
  case IC_GOTO:
    if (rpn->misc)
      printf("GOTO:%s\n", rpn->misc->str);
    else
      printf("GOTO??\n");
    goto ret;
    break;
  case IC_LABEL:
    printf("LABEL:%p\n", rpn->misc);
    goto ret;
    break;
  case IC_GLOBAL:
    printf("GLOBAL:%s", rpn->global->base.str);
    DumpRPNType(cc, rpn);
    printf("\n");
    goto ret;
    break;
  case IC_LOCAL:
    printf("LOCAL:%s", rpn->local_mem->str);
    DumpRPNType(cc, rpn);
    printf("\n");
    goto ret;
    break;
  case IC_NOP:
    printf("NOP\n");
    goto ret;
    break;
  case IC_NAME:
    printf("NAME:%s\n", rpn->str);
    goto ret;
    break;
  case IC_POW:
    printf("`");
    goto binop;
    break;
  case IC_ADD:
    printf("+");
    goto binop;
    break;
  case IC_EQ:
    printf("=");
    goto binop;
    break;
  case IC_SUB:
    printf("-");
    goto binop;
    break;
  case IC_DIV:
    printf("/");
    goto binop;
    break;
  case IC_MUL:
    printf("*");
    goto binop;
    break;
  case IC_DEREF:
    printf("DEREF");
    goto unop;
    break;
  case IC_AND:
    printf("&");
    goto binop;
    break;
  case IC_ADDR_OF:
    printf("ADDR_OF");
    goto unop;
    break;
  case IC_XOR:
    printf("^");
    goto binop;
    break;
  case IC_MOD:
    printf("%%");
    goto binop;
    break;
  case IC_OR:
    printf("|");
    goto binop;
    break;
  case IC_LT:
    printf("<");
    goto binop;
    break;
  case IC_GT:
    printf(">");
    goto binop;
    break;
  case IC_LNOT:
    printf("!");
    goto unop;
    break;
  case IC_BNOT:
    printf("~");
    goto unop;
    break;
  case IC_POST_INC:
    printf("x++");
    goto unop;
    break;
  case IC_POST_DEC:
    printf("x--");
    goto unop;
    break;
  case IC_PRE_INC:
    printf("++x");
    goto unop;
    break;
  case IC_PRE_DEC:
    printf("--x");
    goto unop;
    break;
  case IC_AND_AND:
    printf("&&");
    goto binop;
    break;
  case IC_OR_OR:
    printf("||");
    goto binop;
    break;
  case IC_XOR_XOR:
    printf("^^");
    goto binop;
    break;
  case IC_EQ_EQ:
    printf("==");
    goto binop;
    break;
  case IC_NE:
    printf("!=");
    goto binop;
    break;
  case IC_LE:
    printf("<=");
    goto binop;
    break;
  case IC_GE:
    printf(">=");
    goto binop;
    break;
  case IC_LSH:
    printf("<<");
    goto binop;
    break;
  case IC_RSH:
    printf(">>");
    goto binop;
    break;
  case IC_ADD_EQ:
    printf("+=");
    goto binop;
    break;
  case IC_SUB_EQ:
    printf("-=");
    goto binop;
    break;
  case IC_MUL_EQ:
    printf("*=");
    goto binop;
    break;
  case IC_DIV_EQ:
    printf("/=");
    goto binop;
    break;
  case IC_LSH_EQ:
    printf("<<=");
    goto binop;
    break;
  case IC_RSH_EQ:
    printf(">>=");
    goto binop;
    break;
  case IC_AND_EQ:
    printf("&=");
    goto binop;
    break;
  case IC_OR_EQ:
    printf("|=");
    goto binop;
    break;
  case IC_XOR_EQ:
    printf("^=");
    goto binop;
    break;
  case IC_DOT:
    printf(".%s", rpn->local_mem->str);
  member:
    printf(" ");
    DumpRPNType(cc, rpn);
    ParserDumpIR(cc, CIR_AT(cc->ir, CIR_AT(cc->ir, (rpn)->idx)->next),
                 indent + 1);
    goto ret;
  case IC_ARROW:
    printf("->%s", rpn->local_mem->str);
    goto member;
  case IC_MOD_EQ:
    printf("%%=");
    goto binop;
  case IC_I64:
    printf("I64:%lld\n", (long long)rpn->integer);
    goto ret;
  case IC_STR:
    printf("STR:%s\n", rpn->misc->str);
    goto ret;
  case IC_CHR: {
    char chs[8];
    for (int i = 0; i < 8; i++)
      chs[i] = (char)(((uint64_t)rpn->integer >> (i * 8)) & 0xffu);
    printf("CHR:%.8s\n", chs);
    goto ret;
  }
  case IC_F64:
    printf("F64:%lf\n", rpn->flt);
    goto ret;
  case IC_ARRAY_ACC:
    printf("[]");
  binop:
    printf(" ");
    DumpRPNType(cc, rpn);
    printf("\n");
    rpn = ParserDumpIR(cc, 
        CIR_AT(cc->ir, CIR_AT(cc->ir, (rpn)->idx)->next),
        indent + 1);
    rpn = ParserDumpIR(cc, rpn, indent + 1);
    goto ret;
    break;
  case IC_SQRT:
    printf("SQRT");
    goto unop;
    break;
  case IC_NEG:
    printf("-");
    goto unop;
  case IC_POS:
    printf("+");
  unop:
    DumpRPNType(cc, rpn);
    printf("\n");
    ParserDumpIR(cc, CIR_AT(cc->ir, CIR_AT(cc->ir, (rpn)->idx)->next),
                 indent + 1);
    goto ret;
  default:
    printf("%lld\n", (long long)rpn->op);
    abort();
  }
  //???
  __builtin_unreachable();
ret:
  return ICFwd(cc, orig_rpn);
}
static int64_t AddBytes(char *to, int64_t len, char *fmt, ...) {
  va_list va;
  va_start(va, fmt);
  if (to)
    len += vsnprintf(to + len, 1 << 16, fmt, va);
  else
    len += vsnprintf(NULL, 0, fmt, va);
  va_end(va);
  return len;
}
static int64_t DolDocDumpDim(char *to, int64_t len, CArrayDim *dim) {
  if (dim->next)
    len = DolDocDumpDim(to, len, dim->next);
  len = AddBytes(to, len, "[%ld]", dim->cnt);
  return len;
}

static int64_t DolDocDumpType(CCodeCtrl *cc, char *to, int64_t len, CIRNode *rpn) {
  int64_t stars;
  len = AddBytes(to, len, "$LTBLUE$");
  if (CIR_Class(rpn)) {
    stars = CIR_ClassStars(cc, rpn);
    if (CIR_ClassRaw(cc, rpn) != RT_FUNC)
      len = AddBytes(to, len, "%s", CIR_Class(rpn)[-stars].base.str);
    while (--stars >= 0)
      len = AddBytes(to, len, "*");
  }
  if (CIR_Dim(rpn))
    len = DolDocDumpDim(to, len, CIR_Dim(rpn));
  switch (rpn->raw) {
    break;
  case RT_UNDEF:
    break;
  case RT_F64:
    len = AddBytes(to, len, "(RT_F64)");
    break;
  case RT_FUNC:
    len = AddBytes(to, len, "(RT_FUNC)");
    break;
  case RT_U0:
    len = AddBytes(to, len, "(RT_U0)");
    break;
  case RT_I8i:
    len = AddBytes(to, len, "(RT_I8i)");
    break;
  case RT_I16i:
    len = AddBytes(to, len, "(RT_I16i)");
    break;
  case RT_I32i:
    len = AddBytes(to, len, "(RT_I32i)");
    break;
  case RT_I64i:
    len = AddBytes(to, len, "(RT_I64i)");
    break;
  case RT_U8i:
    len = AddBytes(to, len, "(RT_U8i)");
    break;
  case RT_U16i:
    len = AddBytes(to, len, "(RT_U16i)");
    break;
  case RT_U32i:
    len = AddBytes(to, len, "(RT_U32i)");
    break;
  case RT_U64i:
    len = AddBytes(to, len, "(RT_U64i)");
    break;
  case RT_PTR:
    len = AddBytes(to, len, "(RT_PTR)");
  }
  len = AddBytes(to, len, "$FD$\n");
  return len;
}
static int64_t DolDocUnMacro(char *to, int64_t len, CIRNode *rpn) {
  // start_ptr/end_ptr were vestigial and never assigned.
  (void)rpn;
  return len;
}

int64_t DolDocDumpIR(CCodeCtrl *cc, char *to, int64_t len, CIRNode *rpn) {
  int64_t idx;
  CIRNode *orig_rpn = rpn;
  switch (rpn->op) {
  case IC_MAX_F64:
    len = AddBytes(to, len, "$PURPLE$MAX_F64\"$\n");
    goto binop;
  case IC_MAX_I64:
    len = AddBytes(to, len, "$PURPLE$MAX_I64:$FD$\n");
    goto binop;
  case IC_MAX_U64:
    len = AddBytes(to, len, "$PURPLE$MAX_U64:$FD$\n");
    goto binop;
  case IC_MIN_F64:
    len = AddBytes(to, len, "$PURPLE$MIN_F64:$FD$\n");
    goto binop;
  case IC_MIN_I64:
    len = AddBytes(to, len, "$PURPLE$MIN_I64:$FD$\n");
    goto binop;
  case IC_MIN_U64:
    len = AddBytes(to, len, "$PURPLE$MIN_I64:$FD$\n");
    goto binop;
  case IC_LOCK:
    len = AddBytes(to, len, "$PURPLE$LOCK:$FD$\t");
    goto unop;
  case IC_RAW_BYTES:
    len = AddBytes(to, len, "$PURPLE$RAW_BYTES:(%p)$FD$\n", rpn->length);
    len = DolDocUnMacro(to, len, rpn);
  bytes:
    len = AddBytes(to, len, "$ID,2$\n");
    for (idx = 0; idx != rpn->length; idx++) {
      len = AddBytes(to, len, "%02X,", ((unsigned char *)rpn->ptr)[idx]);
    }
    len = AddBytes(to, len, "$ID,-2$");
    goto ret;
  case __IC_STATICS_SIZE:
    len = AddBytes(to, len, "$PURPLE$STATICS_SIZE(%p)$FD$\n", rpn->integer);
    goto ret;
    break;
  case __IC_SET_STATIC_DATA:
    len = AddBytes(to, len, "$PURPLE$SET_STATIC_DATA(%p) at %p:$FD$\n",
                   rpn->misc->str_len, rpn->misc->integer);
    goto bytes;
    break;
  case __IC_STATIC_REF:
    len = AddBytes(to, len, "$PURPLE$STATIC_REF:$FD$\n");
    goto ret;
  case IC_SHORT_ADDR:
    len = AddBytes(to, len, "$PURPLE$SHORT_ADDR(%s):$FD$\n", rpn->misc->str);
    len = DolDocUnMacro(to, len, rpn);
    return len;
  case IC_RELOC:
    len = AddBytes(to, len, "$PURPLE$RELOC(%s):$FD$\n", rpn->misc->str);
    len = DolDocUnMacro(to, len, rpn);
    return len;
  case IC_TO_BOOL:
    len = AddBytes(to, len, "$PURPLE$TO_BOOL$FD$\n");
    goto unop;
  case IC_GET_VARGS_PTR:
    len = AddBytes(to, len, "$PURPLE$GET_VARGS_PTR$FD$\n");
    return len;
  case __IC_VARGS:
    len = AddBytes(to, len, "$PURPLE$VARGS$FD$\n");
    len = DolDocUnMacro(to, len, rpn);
    len = AddBytes(to, len, "$ID,2$");
    rpn = CIR_AT(cc->ir, CIR_AT(cc->ir, (rpn)->idx)->next);
    for (idx = 0; idx != orig_rpn->length; idx++) {
      len = DolDocDumpIR(cc, to, len, rpn);
      rpn = ICFwd(cc, rpn);
    }
    len = AddBytes(to, len, "$ID,-2$");
    return len;
  case IC_GOTO_IF:
    len = AddBytes(to, len, "$PURPLE$GOTO_IF:(%p)$FD$\n", rpn->misc);
    goto unop;
    break;
  case __IC_SET_FRAME_SIZE:
    len = AddBytes(to, len, "$PURPLE$FRAME_SIZE(%p)$FD$\n", rpn->integer);
    return len;
    break;
  case __IC_ARG:
    len = AddBytes(to, len, "$PURPLE$ARG(%p)$FD$\n", rpn->integer);
    len = DolDocDumpType(cc, to, len, rpn);
    return len;
    break;
  case IC_STATIC:
    len = AddBytes(to, len, "$PURPLE$STATIC(%p)$FD$\n", rpn->integer);
    len = DolDocDumpType(cc, to, len, rpn);
    return len;
  case IC_TYPECAST:
    len = AddBytes(to, len, "$PURPLE$TYPECAST$FD$\n", rpn->integer);
    len = DolDocDumpType(cc, to, len, rpn);
    len = DolDocUnMacro(to, len, rpn);
    len = AddBytes(to, len, "$ID,2$");
    len = DolDocDumpIR(cc, 
        to, len,
        CIR_AT(cc->ir, CIR_AT(cc->ir, (rpn)->idx)->next));
    len = AddBytes(to, len, "$ID,-2$");
    goto ret;
    break;
  case IC_SUB_RET:
    len = AddBytes(to, len, "$PURPLE$SUB_RET$FD$\n", rpn->integer);
    len = DolDocUnMacro(to, len, rpn);
    goto ret;
    break;
  case IC_SUB_PROLOG:
    len = AddBytes(to, len, "$PURPLE$SUB_PROLOG$FD$\n", rpn->integer);
    len = DolDocUnMacro(to, len, rpn);
    goto ret;
    break;
  case IC_SUB_CALL:
    len = AddBytes(to, len, "$PURPLE$SUB_CALL$FD$\n", rpn->integer);
    len = DolDocUnMacro(to, len, rpn);
    goto ret;
    break;
  case IC_UNBOUNDED_SWITCH:
    len = AddBytes(to, len, "$PURPLE$Switch[]$FD$\n", rpn->integer);
  swit:
    len = DolDocUnMacro(to, len, rpn);
    len = AddBytes(to, len, "$ID,2$");
    len = DolDocDumpIR(cc, 
        to, len,
        CIR_AT(cc->ir, CIR_AT(cc->ir, (rpn)->idx)->next));
    len = AddBytes(to, len, "$ID,-2$");
    goto ret;
    break;
  case IC_TO_I64:
    len = AddBytes(to, len, "$PURPLE$TO_I64$FD$\n");
    goto unop;
  case IC_TO_F64:
    len = AddBytes(to, len, "$PURPLE$TO_F64$FD$\n");
    goto unop;
    break;
  case IC_BOUNDED_SWITCH:
    len = AddBytes(to, len, "$PURPLE$SWITCH$FD$\n");
    goto swit;
    break;
  case IC_GS:
    len = AddBytes(to, len, "$PURPLE$GS:$FD$\n");
    goto unop;
  case IC_FS:
    len = AddBytes(to, len, "$PURPLE$FS:$FD$\n");
    goto unop;
  case __IC_CALL:
  case IC_CALL:
    len = AddBytes(to, len, "$PURPLE$CALL:$FD$\n");
    len = DolDocUnMacro(to, len, rpn);
    len = DolDocDumpType(cc, to, len, rpn);
    len = AddBytes(to, len, "$ID,2$");
    rpn = CIR_AT(cc->ir, CIR_AT(cc->ir, (rpn)->idx)->next);
    for (idx = 0; idx != orig_rpn->length; idx++) {
      len = DolDocDumpIR(cc, to, len, rpn);
      rpn = ICFwd(cc, rpn);
    }
    len = DolDocDumpIR(cc, to, len, rpn);
    len = AddBytes(to, len, "$ID,-2$");
    goto ret;
    break;
  case IC_COMMA:
    len = AddBytes(to, len, "$PURPLE$,$FD$\n");
    goto binop;
    break;
  case IC_BT:
    len = AddBytes(to, len, "$PURPLE$BT$FD$\n");
    goto binop;
  case IC_BTR:
    len = AddBytes(to, len, "$PURPLE$BTR$FD$\n");
    goto binop;
  case IC_BTS:
    len = AddBytes(to, len, "$PURPLE$BTS$FD$\n");
    goto binop;
  case IC_BTC:
    len = AddBytes(to, len, "$PURPLE$BTC$FD$\n");
    goto binop;
  case IC_LBTR:
    len = AddBytes(to, len, "$PURPLE$LBTR$FD$\n");
    goto binop;
  case IC_LBTS:
    len = AddBytes(to, len, "$PURPLE$LBTS$FD$\n");
    goto binop;
  case IC_LBTC:
    len = AddBytes(to, len, "$PURPLE$LBTC$FD$\n");
    goto binop;
  case IC_BASE_PTR:
    len = AddBytes(to, len, "$PURPLE$FRAME(%p)$FD$\n", rpn->integer);
    len = DolDocDumpType(cc, to, len, rpn);
    goto ret;
    break;
  case IC_IREG:
    len = AddBytes(to, len, "$PURPLE$IREG(%p)$FD$\n", rpn->integer);
    len = DolDocDumpType(cc, to, len, rpn);
    goto ret;
    break;
  case IC_FREG:
    len = AddBytes(to, len, "$PURPLE$FREG(%p)$FD$\n", rpn->integer);
    len = DolDocDumpType(cc, to, len, rpn);
    goto ret;
    break;
  case IC_RET:
    len = AddBytes(to, len, "$PURPLE$RETURN$FD$\n");
    goto unop;
    break;
  case IC_GOTO:
    len = AddBytes(to, len, "$PURPLE$GOTO(%p):$FD$\n", rpn->misc);
    len = DolDocUnMacro(to, len, rpn);
    goto ret;
    break;
  case IC_LABEL:
    len = AddBytes(to, len, "$PURPLE$LABEL(%p):$FD$\n", rpn->misc);
    goto ret;
    break;
  case IC_GLOBAL:
    len = AddBytes(to, len, "$PURPLE$GLOBAL(%p):$FD$\n", rpn->global->base.str);
    len = DolDocUnMacro(to, len, rpn);
    goto ret;
    break;
  case IC_LOCAL:
    len = AddBytes(to, len, "$PURPLE$LOCAL(%p):$FD$\n", rpn->local_mem->str);
    len = DolDocUnMacro(to, len, rpn);
    goto ret;
    break;
  case IC_NOP:
    goto ret;
    break;
  case IC_NAME:
    goto ret;
    break;
  case IC_POW:
    len = AddBytes(to, len, "$PURPLE$`$FD$\n");
    goto binop;
    break;
  case IC_ADD:
    len = AddBytes(to, len, "$PURPLE$+$FD$\n");
    goto binop;
    break;
  case IC_EQ:
    len = AddBytes(to, len, "$PURPLE$=$FD$\n");
    goto binop;
    break;
  case IC_SUB:
    len = AddBytes(to, len, "$PURPLE$-$FD$\n");
    goto binop;
    break;
  case IC_DIV:
    len = AddBytes(to, len, "$PURPLE$/$FD$\n");
    goto binop;
    break;
  case IC_MUL:
    len = AddBytes(to, len, "$PURPLE$*$FD$\n");
    goto binop;
    break;
  case IC_DEREF:
    len = AddBytes(to, len, "$PURPLE$*ptr$FD$\n");
    goto unop;
    break;
  case IC_AND:
    len = AddBytes(to, len, "$PURPLE$&$FD$\n");
    goto binop;
    break;
  case IC_ADDR_OF:
    len = AddBytes(to, len, "$PURPLE$&addr$FD$\n");
    goto unop;
    break;
  case IC_XOR:
    len = AddBytes(to, len, "$PURPLE$%$FD$\n");
    goto binop;
    break;
  case IC_MOD:
    len = AddBytes(to, len, "$PURPLE$%%$FD$\n");
    goto binop;
    break;
  case IC_OR:
    len = AddBytes(to, len, "$PURPLE$|$FD$\n");
    goto binop;
    break;
  case IC_LT:
    len = AddBytes(to, len, "$PURPLE$<$FD$\n");
    goto binop;
    break;
  case IC_GT:
    len = AddBytes(to, len, "$PURPLE$>$FD$\n");
    goto binop;
    break;
  case IC_LNOT:
    len = AddBytes(to, len, "$PURPLE$!$FD$\n");
    goto unop;
    break;
  case IC_BNOT:
    len = AddBytes(to, len, "$PURPLE$~$FD$\n");
    goto unop;
    break;
  case IC_POST_INC:
    len = AddBytes(to, len, "$PURPLE$x++$FD$\n");
    goto unop;
    break;
  case IC_POST_DEC:
    len = AddBytes(to, len, "$PURPLE$x--$FD$\n");
    goto unop;
    break;
  case IC_PRE_INC:
    len = AddBytes(to, len, "$PURPLE$++x$FD$\n");
    goto unop;
    break;
  case IC_PRE_DEC:
    len = AddBytes(to, len, "$PURPLE$--x$FD$\n");
    goto unop;
    break;
  case IC_AND_AND:
    len = AddBytes(to, len, "$PURPLE$&&$FD$\n");
    goto binop;
    break;
  case IC_OR_OR:
    len = AddBytes(to, len, "$PURPLE$||$FD$\n");
    goto binop;
    break;
  case IC_XOR_XOR:
    len = AddBytes(to, len, "$PURPLE$^^$FD$\n");
    goto binop;
    break;
  case IC_EQ_EQ:
    len = AddBytes(to, len, "$PURPLE$==$FD$\n");
    goto binop;
    break;
  case IC_NE:
    len = AddBytes(to, len, "$PURPLE$!=$FD$\n");
    goto binop;
    break;
  case IC_LE:
    len = AddBytes(to, len, "$PURPLE$<=$FD$\n");
    goto binop;
    break;
  case IC_GE:
    len = AddBytes(to, len, "$PURPLE$>=$FD$\n");
    goto binop;
    break;
  case IC_LSH:
    len = AddBytes(to, len, "$PURPLE$<<$FD$\n");
    goto binop;
    break;
  case IC_RSH:
    len = AddBytes(to, len, "$PURPLE$>>$FD$\n");
    goto binop;
    break;
  case IC_ADD_EQ:
    len = AddBytes(to, len, "$PURPLE$+=$FD$\n");
    goto binop;
    break;
  case IC_SUB_EQ:
    len = AddBytes(to, len, "$PURPLE$-=$FD$\n");
    goto binop;
    break;
  case IC_MUL_EQ:
    len = AddBytes(to, len, "$PURPLE$*=$FD$\n");
    goto binop;
    break;
  case IC_DIV_EQ:
    len = AddBytes(to, len, "$PURPLE$/=$FD$\n");
    goto binop;
    break;
  case IC_LSH_EQ:
    len = AddBytes(to, len, "$PURPLE$<<=$FD$\n");
    goto binop;
    break;
  case IC_RSH_EQ:
    len = AddBytes(to, len, "$PURPLE$>>=$FD$\n");
    goto binop;
    break;
  case IC_AND_EQ:
    len = AddBytes(to, len, "$PURPLE$&=$FD$\n");
    goto binop;
    break;
  case IC_OR_EQ:
    len = AddBytes(to, len, "$PURPLE$|=$FD$\n");
    goto binop;
    break;
  case IC_XOR_EQ:
    len = AddBytes(to, len, "$PURPLE$^=$FD$\n");
    goto binop;
    break;
  case IC_DOT:
    goto ret;
  case IC_ARROW:
    goto ret;
  case IC_MOD_EQ:
    len = AddBytes(to, len, "$PURPLE$%%=$FD$\n");
    goto binop;
  case IC_I64:
    len = AddBytes(to, len, "$PURPLE$INT($LK,\"0x%llx\",A=\"AD:%lld\"$)$FD$\n",
                   rpn->integer, rpn->integer);
    goto ret;
  case IC_STR:
    len = AddBytes(to, len, "$PURPLE$STRING(%p)$FD$\n", rpn->misc->str);
    goto bytes;
  case IC_CHR:
    len = AddBytes(to, len, "$PURPLE$CHAR(%02x)$FD$\n", rpn->integer);
    goto ret;
  case IC_F64:
    len = AddBytes(to, len, "$PURPLE$FLOAT(%lf)$FD$\n", rpn->flt);
    goto ret;
  case IC_ARRAY_ACC:
  binop:
    len = DolDocUnMacro(to, len, rpn);
    len = DolDocDumpType(cc, to, len, rpn);
    len = AddBytes(to, len, "$ID,2$");
    rpn = CIR_AT(cc->ir, CIR_AT(cc->ir, (rpn)->idx)->next);
    for (idx = 0; idx != 2; idx++) {
      len = DolDocDumpIR(cc, to, len, rpn);
      rpn = ICFwd(cc, rpn);
    }
    len = AddBytes(to, len, "$ID,-2$");
    goto ret;
  case IC_SQRT:
    len = AddBytes(to, len, "$PURPLE$SQRT$FD$\n");
    goto unop;
    break;
  case IC_SQR:
    len = AddBytes(to, len, "$PURPLE$SQR$FD$\n");
    goto unop;
    break;
  case IC_NEG:
    len = AddBytes(to, len, "$PURPLE$-a$FD$\n");
    goto unop;
  case IC_POS:
    len = AddBytes(to, len, "$PURPLE$+a$FD$\n");
  unop:
    len = DolDocUnMacro(to, len, rpn);
    len = DolDocDumpType(cc, to, len, rpn);
    len = AddBytes(to, len, "$ID,2$");
    rpn = CIR_AT(cc->ir, CIR_AT(cc->ir, (rpn)->idx)->next);
    len = DolDocDumpIR(cc, to, len, rpn);
    len = AddBytes(to, len, "$ID,-2$");
    goto ret;
  default:
    printf("%lld\n", (long long)rpn->op);
    abort();
  }
  //???
  __builtin_unreachable();
ret:
  return len;
}

static int64_t IsRightAssoc(int64_t ic) {
  switch (ic) {
  case IC_PRE_DEC:
  case IC_PRE_INC:
  case IC_ADDR_OF:
  case IC_DEREF:
  case IC_BNOT:
  case IC_LNOT:
  case IC_POS:
  case IC_NEG:
  case IC_SQRT:
  case IC_EQ:
  case IC_ADD_EQ:
  case IC_SUB_EQ:
  case IC_MUL_EQ:
  case IC_DIV_EQ:
  case IC_LSH_EQ:
  case IC_RSH_EQ:
  case IC_AND_EQ:
  case IC_OR_EQ:
  case IC_XOR_EQ:
  case IC_MOD_EQ:
    return 1;
  }
  return 0;
}

/* ---- Statement-expression scopes ----------------------------------------
 * ({ ... }) is an expression whose value is its last expression statement.
 * Locals declared inside belong to the block: a later declaration shadows
 * an outer one and every inner name disappears at the closing brace.  The
 * members stay in the function's member list (frame placement still sees
 * every node the CIR references); a private flag removes them from name
 * lookup, and the scope records what to hide and unhide at the exit.
 */
#define MLF_HC_SCOPE_HIDDEN 0x10000
typedef struct HcScopeMember {
  CMemberLst *m;
  struct HcScopeMember *next;
} HcScopeMember;
typedef struct HcScope {
  struct HcScope *outer;
  HcScopeMember *declared, *shadowed;
} HcScope;
static _Thread_local HcScope *hc_scope;
static _Thread_local CIRNode *hc_stmt_expr_value;
static _Thread_local int64_t hc_stmt_expr_level; /* stmt_lvl to record at, 0 off */
static _Thread_local int64_t hc_stmt_expr_goto; /* a goto was parsed inside */

static int HcScopeMemberListed(HcScopeMember *lst, CMemberLst *m) {
  for (; lst; lst = lst->next)
    if (lst->m == m)
      return 1;
  return 0;
}
static void HcScopePush(HcScope *s, CMemberLst *m, int shadowed) {
  HcScopeMember *e = A_CALLOC(sizeof *e, NULL);
  e->m = m;
  if (shadowed) {
    e->next = s->shadowed;
    s->shadowed = e;
  } else {
    e->next = s->declared;
    s->declared = e;
  }
}
/* A local was just added inside the block: hide the outer name it shadows.
 * `owner` is the function/class the member was added to. */
static void HcScopeDeclared(CMemberLst *m, CHashClass *owner) {
  if (!hc_scope)
    return;
  CMemberLst *outer = MemberFind(m->str, owner);
  if (outer && outer != m) {
    outer->flags |= MLF_HC_SCOPE_HIDDEN;
    HcScopePush(hc_scope, outer, 1);
  }
  HcScopePush(hc_scope, m, 0);
}
/* Close a block: inner names vanish, shadowed outer names come back. */
static void HcScopeLeave(HcScope *s) {
  for (HcScopeMember *e = s->declared; e; e = e->next)
    e->m->flags |= MLF_HC_SCOPE_HIDDEN;
  for (HcScopeMember *e = s->shadowed; e; e = e->next)
    if (!HcScopeMemberListed(s->declared, e->m))
      e->m->flags &= ~MLF_HC_SCOPE_HIDDEN;
}

CMemberLst *MemberFind(char *needle, CHashClass *cls) {
  CMemberLst *lst;
  if (!cls)
    return NULL;
  for (lst = cls->members_lst; lst; lst = lst->next)
    if (lst->str && !(lst->flags & MLF_HC_SCOPE_HIDDEN))
      if (!strcmp(needle, lst->str))
        return lst;
  if (cls->base_class)
    return MemberFind(needle, cls->base_class);
  if (cls->fwd_class)
    return MemberFind(needle, cls->fwd_class);
  return NULL;
}

#if AIWN_BIG_ENDIAN
// Built-in sub-word unions (I16/U16/I32/U32/I64/U64) expose .u8[k], .i16[k],
// .u32[k] in little-endian lane order across HolyC.  Return element count W/E
// when indexing one of those union array members so big-endian lowers k to
// (W/E - 1) - k transparently without modifying class or hash layouts.
static int64_t BeSubwordElemCount(CHashClass *parent, CMemberLst *mem) {
  if (!parent || !mem || !mem->member_class)
    return 0;
  if (!mem->dim.next || mem->dim.next->next || mem->member_class->ptr_star_cnt)
    return 0;
  int64_t w = (int64_t)parent->sz;
  int64_t e = (int64_t)mem->member_class->sz;
  if ((w != 2 && w != 4 && w != 8) || (e != 1 && e != 2 && e != 4) || e >= w)
    return 0;
  if (mem->dim.total_cnt != w / e)
    return 0;
  CHashClass *c = parent;
  while (c && (int64_t)c->sz == w) {
    const char *n = c->base.str;
    if (n && (!strcmp(n, "U16") || !strcmp(n, "I16") || !strcmp(n, "U16i") ||
              !strcmp(n, "I16i") || !strcmp(n, "U32") || !strcmp(n, "I32") ||
              !strcmp(n, "U32i") || !strcmp(n, "I32i") || !strcmp(n, "U64") ||
              !strcmp(n, "I64") || !strcmp(n, "U64i") || !strcmp(n, "I64i")))
      return w / e;
    c = c->base_class;
  }
  return 0;
}
#endif
//
// This does not mirror TempleOS's exactly,what I do
// just fill in the ->address with the needed ptr
//
void SysSymImportsResolve(char *sym, int64_t flags) {
  CHashImport *imp;
  CHash *thing = HashFind(sym, Fs->hash_table, HTT_FUN | HTT_GLBL_VAR, 1);
  void *with = NULL;
  if (thing->type & HTT_FUN) {
    with = aiwn_publish_code_ptr(((CHashFun *)thing)->fun_ptr);
  } else if (thing->type & HTT_GLBL_VAR) {
    with = ((CHashGlblVar *)thing)->data_addr;
  } else
    throw(*(int64_t *)"Resolve");
  if (!with)
    return;
  while ((imp = (CHashImport *)HashSingleTableFind(
              sym, Fs->hash_table, HTT_IMPORT_SYS_SYM, 1)) != NULL) {
    if (AiwnClDebugCached())
      fprintf(stderr, "resolve %s -> %p at %p\n", sym, with, imp->address);
    // CL_FinalizeRelocEx publishes the EXEC address in the hash entry
    // (the AOT writer and backends need that spelling), so a JIT import slot
    // must be written through its RW alias on OpenBSD/NetBSD's W^X mapping.
    void *slot = MemGetWritePtr(imp->address);
    int old = SetWriteNP(0);
    *(void **)slot = with; // TODO make TempleOS like
    SetWriteNP(old);
#if defined(__APPLE__)
    sys_icache_invalidate(imp->address, 8);
#else
    AIWN_CLEAR_CACHE(MemGetExecPtr(slot),
                            (char *)MemGetExecPtr(slot) + 8);
#endif
    HashRemove(&imp->base, Fs->hash_table);
    imp->base.type = HTT_INVALID;
  }
}
static int64_t SetIncAmt(CCmpCtrl *ccmp, CIRNode *target) {
  CIRNode *next;
  int64_t a = 1;
  AssignRawTypeToNode(
      ccmp,
      next = CIR_AT(ccmp->code_ctrl->ir, CIR_AT(ccmp->code_ctrl->ir, (target)->idx)->next));
  CHashClass *cls = CIR_Class(next);
  if (cls && (CIR_Dim(next) || CIR_ClassStars(ccmp->code_ctrl, next))) {
    if (CIR_Dim(next)) {
      a *= CIR_Dim(next)->total_cnt;
      a *= cls->sz;
    } else
      a = cls[-1].sz;
  }
  target->integer = a;
  return 0;
}
/* Deterministic structural dump of the raw CIR a statement/expression
 * produced, taken before PrepareCIR types or optimizes it.  AIWN_DUMP_PARSE_IR
 * enables it and AIWN_DUMP_IR_FN filters by function name, like AIWN_DUMP_IR.
 * The expression-parser parity fixtures diff this text against golden files.
 * Payloads that are allocation addresses (labels) are renumbered in first-use
 * order so two runs of the same parser agree. */
static uint32_t ParseIRDumpStrHash(const char *s, int64_t len) {
  uint32_t h = 2166136261u;
  for (int64_t i = 0; i < len; i++) {
    h ^= (unsigned char)s[i];
    h *= 16777619u;
  }
  return h;
}
static int ParseIRDumpLabel(void *p, void **seen, int *nseen) {
  for (int i = 0; i < *nseen; i++)
    if (seen[i] == p)
      return i;
  if (*nseen < 512)
    seen[(*nseen)++] = p;
  return *nseen - 1;
}
/* Read the canonical packed HolyC mirror, not the C seed's CHashFun. */
static const char *ParseIRDumpHandoffName(const HcCHashFun *fun) {
  return fun ? (const char *)fun->base.base.base.str : NULL;
}
void ParseIRDump(CCmpCtrl *cc) {
  static int enabled = -1;
  if (enabled < 0)
    enabled = getenv("AIWN_DUMP_PARSE_IR") != NULL;
  if (!enabled)
    return;
  const char *only = AiwnDumpIRFnCached();
  /* A self-hosted compile reaches Compile() through the direct handoff,
   * where the function is carried in backend_user_data4 instead of
   * cur_fun.  Use it so AIWN_DUMP_IR_FN can select function bodies from
   * both frontends by the same name. */
  const char *name = cc->cur_fun && cc->cur_fun->base.base.str
                         ? cc->cur_fun->base.base.str
                         : ParseIRDumpHandoffName(
                               (const HcCHashFun *)(uintptr_t)cc->backend_user_data4);
  if (!name)
    name = "anon";
  if (only && strcmp(only, "*") && strcmp(only, name))
    return;
  CIRArray *ir = cc->code_ctrl->ir;
  CIRNode *head = CIR_HEAD_NODE(cc->code_ctrl);
  void *labels[512];
  int nlabels = 0;
  fprintf(stderr, "PARSEIR[%s]:", name);
  for (CIRNode *q = CIR_AT(ir, head->next); q != head; q = CIR_AT(ir, q->next)) {
    fprintf(stderr, " %d", q->op);
    switch (q->op) {
    case IC_I64:
    case IC_CHR:
    case IC_PRE_INC:
    case IC_PRE_DEC:
    case IC_POST_INC:
    case IC_POST_DEC:
    case IC_BASE_PTR:
    case IC_IREG:
    case IC_FREG:
    case __IC_ARG:
    case __IC_SET_FRAME_SIZE:
      fprintf(stderr, "(%lld)", (long long)q->integer);
      break;
    case IC_F64:
      fprintf(stderr, "(%a)", q->flt);
      break;
    case IC_CALL:
    case __IC_CALL:
      fprintf(stderr, "[%d]", q->length);
      break;
    case IC_GLOBAL:
      fprintf(stderr, "{%s}", q->global && q->global->base.str ? q->global->base.str : "?");
      break;
    case IC_LOCAL:
    case IC_DOT:
    case IC_ARROW:
      fprintf(stderr, "{%s}", q->local_mem && q->local_mem->str ? q->local_mem->str : "?");
      break;
    case IC_TYPECAST:
      fprintf(stderr, "{%s}", CIR_Class(q) && CIR_Class(q)->base.str ? CIR_Class(q)->base.str : "?");
      break;
    case IC_STR:
      fprintf(stderr, "[%ld:%08x]", (long)q->misc->str_len,
              ParseIRDumpStrHash(q->misc->str, q->misc->str_len));
      break;
    case IC_LABEL:
      fprintf(stderr, "{L%d}", ParseIRDumpLabel(q->misc, labels, &nlabels));
      break;
    case IC_RELOC:
    case IC_SHORT_ADDR:
      fprintf(stderr, "{%s}", q->misc && q->misc->str ? q->misc->str : "?");
      break;
    case IC_RAW_BYTES:
      fprintf(stderr, "[%d]", q->length);
      break;
    }
  }
  fprintf(stderr, "\n");
}
// https://en.wikipedia.org/wiki/Shunting_yard_algorithm
#define PEF_NO_COMMA 1
#if defined(AIWN_HAVE_SHARED_HOLYC_WORD_INTRINSICS)
static int seed_word_opcode(const char *name) {
  if(!strcmp(name,"AirByteSwap16Bits"))return IC_BSWAP16_BITS;
  if(!strcmp(name,"AirByteSwap32Bits"))return IC_BSWAP32_BITS;
  if(!strcmp(name,"AirByteSwap64Bits"))return IC_BSWAP64_BITS;
  if(!strcmp(name,"AirPopCount32Bits"))return IC_POPCNT32_BITS;
  if(!strcmp(name,"AirPopCount64Bits"))return IC_POPCNT64_BITS;
  if(!strcmp(name,"AirLeadingZeros32Bits"))return IC_CLZ32_BITS;
  if(!strcmp(name,"AirLeadingZeros64Bits"))return IC_CLZ64_BITS;
  if(!strcmp(name,"AirTrailingZeros32Bits"))return IC_CTZ32_BITS;
  if(!strcmp(name,"AirTrailingZeros64Bits"))return IC_CTZ64_BITS;
  if(!strcmp(name,"AirParity32Bits"))return IC_PARITY32_BITS;
  if(!strcmp(name,"AirParity64Bits"))return IC_PARITY64_BITS;
  return 0;
}

static void seed_word_call(CCmpCtrl *cc,CIRNode *node,int op) {
  const char *what=op>=IC_POPCNT32_BITS?"bit-count":"byte-swap";
  if(Lex(cc->lex)!='(')ParseErr(cc,"Expected '(' for a %s intrinsic.",what);
  Lex(cc->lex);
  if(!ParseExpr(cc,PEF_NO_COMMA))ParseErr(cc,"Expected one %s operand.",what);
  CIRNode *value=CIR_AT(cc->code_ctrl->ir,CIR_HEAD_NODE(cc->code_ctrl)->next);
  int64_t raw=AssignRawTypeToNode(cc,value);
  if(CIR_Dim(value)||CIR_ClassStars(cc->code_ctrl,value)||raw<RT_I8i||raw>RT_U64i)
    ParseErr(cc,"%s intrinsic requires a scalar integer operand.",what);
  if(cc->lex->cur_tok!=')')ParseErr(cc,"Expected one %s operand.",what);
  Lex(cc->lex);
  node->op=op;
  node->raw=op==IC_BSWAP16_BITS?RT_U16i:(op==IC_BSWAP32_BITS||op>=IC_POPCNT32_BITS)?RT_U32i:RT_U64i;
  const char *class_name=node->raw==RT_U16i?"U16i":node->raw==RT_U32i?"U32i":"U64i";
  CIR_SetClass(node,(CHashClass *)HashFind(class_name,Fs->hash_table,HTT_CLASS,1));
  CirInsTail(cc->code_ctrl,node);
}
#endif
#if defined(AIWN_EXPERIMENTAL_HOLYC_F32_BITS)
static int seed_f32_bits_opcode(const char *name) {
  static const char *const names[]={
      "F32Pack","F32Unpack","F32AddBits","F32SubBits","F32MulBits","F32DivBits",
  };
  for(unsigned i=0;i<sizeof names/sizeof *names;i++)
    if(!strcmp(name,names[i]))return IC_F32_PACK_BITS+(int)i;
  return 0;
}

static void seed_f32_bits_call(CCmpCtrl *cc,CIRNode *node,int op) {
  if(Lex(cc->lex)!='(')ParseErr(cc,"Expected '(' for a binary32 bits intrinsic.");
  const int count=op>=IC_F32_ADD_BITS?2:1;
  for(int n=0;n<count;n++){
    Lex(cc->lex); /* consume open parenthesis or comma */
    if(!ParseExpr(cc,PEF_NO_COMMA))ParseErr(cc,"Expected a binary32 bits operand.");
    CIRNode *value=CIR_AT(cc->code_ctrl->ir,CIR_HEAD_NODE(cc->code_ctrl)->next);
    int64_t raw=AssignRawTypeToNode(cc,value);
    if(CIR_Dim(value)||CIR_ClassStars(cc->code_ctrl,value)||
       (op==IC_F32_PACK_BITS?raw!=RT_F64:(raw<RT_I8i||raw>RT_U64i)))
      ParseErr(cc,"Binary32 bits intrinsic requires scalar operands of the declared kind.");
    if(cc->lex->cur_tok!=(n+1==count?')':','))
      ParseErr(cc,"Wrong number of binary32 bits operands.");
  }
  Lex(cc->lex);
  node->op=op;
  node->raw=op==IC_F32_UNPACK_BITS?RT_F64:RT_U32i;
  CIR_SetClass(node,(CHashClass *)HashFind(node->raw==RT_F64?"F64":"U32i",
                                          Fs->hash_table,HTT_CLASS,1));
  CirInsTail(cc->code_ctrl,node);
}
#endif

/* ---- Pratt expression parser -------------------------------------------
 * air/expr.h owns the prefix/infix/postfix control flow.  This dialect
 * supplies HolyC's operator table and the CIR-building actions that were
 * previously the switch cases of a shunting-yard loop.  HolyC numbers its
 * precedence the other way round (comma is the largest number and unary
 * operators the smallest), so the descriptor sets smaller_binds_tighter.
 */
typedef struct HcExprCtx {
  CCmpCtrl *cc;
  int64_t flags;
  const AirExprDialect *dialect;
  const AirExprHooks *hooks;
  /* Prefix operators whose operand is still being parsed.  The old operator
   * stack was consulted for IC_ADDR_OF while a name or cast was read; a
   * Pratt parser applies the prefix after its operand, so the pending list
   * keeps that look-behind available. */
  int64_t pending[0x100];
  int64_t npending;
} HcExprCtx;

static CIRNode *HcExprLast(CCmpCtrl *ccmp) {
  return CIR_AT(ccmp->code_ctrl->ir, CIR_HEAD_NODE(ccmp->code_ctrl)->next);
}
/* Dialect-private operator ids (never emitted as CIR opcodes). */
#define HC_EXPR_QUESTION 0x7F01u

static CIRNode *HcExprEmit(CCmpCtrl *ccmp, int32_t op) {
  CIRNode *n = CirNew(ccmp->code_ctrl);
  n->op = op;
  CirInsTail(ccmp->code_ctrl, n);
  return n;
}
static CIRNode *HcExprEmitLocal(CCmpCtrl *ccmp, CMemberLst *m) {
  CIRNode *n = CirNew(ccmp->code_ctrl);
  n->op = IC_LOCAL;
  n->local_mem = m;
  CirInsTail(ccmp->code_ctrl, n);
  return n;
}
/* A hidden local for the value of a conditional expression.  It is a normal
 * function member (memory home, appended after the declared locals) so the
 * existing placement pass gives it a frame slot. */
static CIRNode *HcExprStoreEq(CCmpCtrl *ccmp, CMemberLst *tmp,
                              CIRNode *value, CIRNode **local_out);
static CMemberLst *HcExprTempLocal(CCmpCtrl *ccmp, CHashClass *cls) {
  static int64_t serial;
  CMemberLst *lst = A_CALLOC(sizeof(CMemberLst), NULL);
  char name[48];
  snprintf(name, sizeof name, "__hc_expr_tmp_%lld", (long long)++serial);
  lst->str = A_STRDUP(name, NULL);
  lst->member_class = cls;
  lst->reg = REG_NONE;
  cls->use_cnt++;
  CMemberLst **ptr = &ccmp->cur_fun->base.members_lst, *last = NULL;
  while (*ptr) {
    last = *ptr;
    ptr = &(*ptr)->next;
  }
  *ptr = lst;
  lst->last = last;
  ccmp->cur_fun->base.member_cnt++;
  return lst;
}
static int64_t HcExprClassRaw(CCodeCtrl *ct, CHashClass *c) {
  if (!c)
    return RT_UNDEF;
  if (HcClassIsHoly(ct, c))
    return ((HcCHashClass *)c)->raw_type;
  return c->raw_type;
}
/* Usual-ish conversion for the two arms of a conditional expression. */
static CHashClass *HcExprMergeClass(CCmpCtrl *ccmp, CHashClass *a,
                                   CHashClass *b) {
  if (!a)
    return b;
  if (!b)
    return a;
  if (a == b)
    return a;
  int64_t ra = HcExprClassRaw(ccmp->code_ctrl, a),
          rb = HcExprClassRaw(ccmp->code_ctrl, b);
  if (ra == rb)
    return a;
  if (ra == RT_F64 || rb == RT_F64)
    return (CHashClass *)HashFind("F64", Fs->hash_table, HTT_CLASS, 1);
  if (ra == RT_PTR)
    return a;
  if (rb == RT_PTR)
    return b;
  return ra > rb ? a : b;
}
static int64_t HcExprStackTop(const HcExprCtx *e) {
  return e->npending ? e->pending[e->npending - 1] : 0;
}
static void HcExprPushPending(HcExprCtx *e, int64_t id) {
  if (e->npending < (int64_t)(sizeof e->pending / sizeof e->pending[0]))
    e->pending[e->npending++] = id;
}
static const AirToken *HcExprCurrent(void *ctx) {
  HcExprCtx *e = ctx;
  int64_t tok = e->cc->lex->cur_tok;
  if (!tok || tok == '\n')
    return NULL;
  return &e->cc->lex->tok;
}
static void HcExprAdvance(void *ctx, const AirToken *t) {
  (void)t;
  Lex(((HcExprCtx *)ctx)->cc->lex);
}

/* Operand-position classification.  The precedence numbers are HolyC's
 * historical ones, preserved exactly so the parser's binding matches the
 * shunting-yard it replaces. */
static int HcExprPrefixClass(void *ctx, const AirToken *t, AirExprOp *out) {
  HcExprCtx *e = ctx;
  switch (t->code) {
  case '+': *out = (AirExprOp){.prec = 0, .right_assoc = true, .id = IC_POS}; break;
  case '-': *out = (AirExprOp){.prec = 0, .right_assoc = true, .id = IC_NEG}; break;
  case '*': *out = (AirExprOp){.prec = 0, .right_assoc = true, .id = IC_DEREF}; break;
  case '&': *out = (AirExprOp){.prec = 0, .right_assoc = true, .id = IC_ADDR_OF}; break;
  case '~': *out = (AirExprOp){.prec = 1, .right_assoc = true, .id = IC_BNOT}; break;
  case '!': *out = (AirExprOp){.prec = 2, .right_assoc = true, .id = IC_LNOT}; break;
  case TK_INC_INC: *out = (AirExprOp){.prec = 0, .right_assoc = true, .id = IC_PRE_INC}; break;
  case TK_DEC_DEC: *out = (AirExprOp){.prec = 0, .right_assoc = true, .id = IC_PRE_DEC}; break;
  default: return 0;
  }
  HcExprPushPending(e, out->id);
  return 1;
}

#define HC_INFIX(P, I)                                                         \
  do {                                                                         \
    *out = (AirExprOp){.prec = (P), .id = (I)};                                 \
    return 1;                                                                  \
  } while (0)
#define HC_INFIX_RA(P, I)                                                      \
  do {                                                                         \
    *out = (AirExprOp){.prec = (P), .right_assoc = true, .id = (I)};            \
    return 1;                                                                  \
  } while (0)
#define HC_POSTFIX(P, I)                                                       \
  do {                                                                         \
    *out = (AirExprOp){.prec = (P), .postfix = true, .id = (I)};                \
    return 1;                                                                  \
  } while (0)

/* Operator-position classification (infix and postfix). */
static int HcExprInfixClass(void *ctx, const AirToken *t, AirExprOp *out) {
  HcExprCtx *e = ctx;
  switch (t->code) {
  case '`': HC_INFIX(1, IC_POW);
  case '/': HC_INFIX(2, IC_DIV);
  case '*': HC_INFIX(2, IC_MUL);
  case '%': HC_INFIX(2, IC_MOD);
  case '&': HC_INFIX(3, IC_AND);
  case '^': HC_INFIX(4, IC_XOR);
  case '|': HC_INFIX(5, IC_OR);
  case '+': HC_INFIX(6, IC_ADD);
  case '-': HC_INFIX(6, IC_SUB);
  case '<': HC_INFIX(7, IC_LT);
  case '>': HC_INFIX(7, IC_GT);
  case TK_LE: HC_INFIX(7, IC_LE);
  case TK_GE: HC_INFIX(7, IC_GE);
  case TK_EQ_EQ: HC_INFIX(8, IC_EQ_EQ);
  case TK_NE: HC_INFIX(8, IC_NE);
  case TK_AND_AND: HC_INFIX(9, IC_AND_AND);
  case TK_XOR_XOR: HC_INFIX(10, IC_XOR_XOR);
  case TK_OR_OR: HC_INFIX(11, IC_OR_OR);
  case '=': HC_INFIX_RA(12, IC_EQ);
  case TK_ADD_EQ: HC_INFIX_RA(12, IC_ADD_EQ);
  case TK_SUB_EQ: HC_INFIX_RA(12, IC_SUB_EQ);
  case TK_MUL_EQ: HC_INFIX_RA(12, IC_MUL_EQ);
  case TK_DIV_EQ: HC_INFIX_RA(12, IC_DIV_EQ);
  case TK_LSH_EQ: HC_INFIX_RA(12, IC_LSH_EQ);
  case TK_RSH_EQ: HC_INFIX_RA(12, IC_RSH_EQ);
  case TK_AND_EQ: HC_INFIX_RA(12, IC_AND_EQ);
  case TK_OR_EQ: HC_INFIX_RA(12, IC_OR_EQ);
  case TK_XOR_EQ: HC_INFIX_RA(12, IC_XOR_EQ);
  case TK_MOD_EQ: HC_INFIX_RA(12, IC_MOD_EQ);
  case ',':
    if (e->flags & PEF_NO_COMMA)
      return 0;
    HC_INFIX(13, IC_COMMA);
  case TK_LSH: HC_INFIX(1, IC_LSH);
  case TK_RSH: HC_INFIX(1, IC_RSH);
  /* In operator position these still consume the following operand; the
   * shunting yard pushed them like any operator, so keep the same binding. */
  case '~': HC_INFIX_RA(1, IC_BNOT);
  case '!': HC_INFIX_RA(2, IC_LNOT);
  case TK_INC_INC: HC_POSTFIX(0, IC_POST_INC);
  case TK_DEC_DEC: HC_POSTFIX(0, IC_POST_DEC);
  /* The conditional hook parses its own arms (the middle one may contain a
   * comma, the last one stops at assignment), so it is a postfix operator. */
  case '?': HC_POSTFIX(11, HC_EXPR_QUESTION);
  case '(': HC_POSTFIX(-1, IC_PAREN);
  case '[': HC_POSTFIX(-1, IC_ARRAY_ACC);
  case '.': HC_POSTFIX(0, IC_DOT);
  case TK_ARROW: HC_POSTFIX(0, IC_ARROW);
  default: return 0;
  }
}
#undef HC_INFIX
#undef HC_INFIX_RA
#undef HC_POSTFIX

/* Is the current token the contextual decltype keyword?  A local, global or
 * class with that spelling wins, exactly as for any other identifier. */
static int HcExprAtDeclType(CCmpCtrl *ccmp) {
  if (ccmp->lex->cur_tok != TK_NAME || strcmp(ccmp->lex->string, "decltype"))
    return 0;
  if (ccmp->cur_fun &&
      MemberFind(ccmp->lex->string, &ccmp->cur_fun->base))
    return 0;
  if (HashFind(ccmp->lex->string, Fs->hash_table,
               HTT_GLBL_VAR | HTT_FUN | HTT_CLASS, 1))
    return 0;
  return 1;
}

/* decltype in expression position.  The operand is inspected for its type and
 * never emitted, so no code runs and no side effect happens.  Accepted forms:
 * decltype(object), decltype(zero_argument_function()) and
 * decltype((expression)).  Returns the type of the operand. */
static CHashClass *HcExprDeclTypeQuery(HcExprCtx *e) {
  CCmpCtrl *ccmp = e->cc;
  CHashClass *cls = NULL;
  CHash *sym;
  CMemberLst *mem;
  CHashGlblVar *g;
  CHashFun *fn;
  if (!HcExprAtDeclType(ccmp))
    ParseErr(ccmp, "Expected 'decltype'.");
  Lex(ccmp->lex);
  if (ccmp->lex->cur_tok != '(')
    ParseErr(ccmp, "Expected '(' after decltype.");
  Lex(ccmp->lex);
  if (ccmp->lex->cur_tok == TK_NAME) {
    mem = ccmp->cur_fun ? MemberFind(ccmp->lex->string, &ccmp->cur_fun->base)
                        : NULL;
    sym = HashFind(ccmp->lex->string, Fs->hash_table, HTT_GLBL_VAR | HTT_FUN, 1);
    Lex(ccmp->lex);
    if (mem) {
      if (ccmp->lex->cur_tok == '(') {
        Lex(ccmp->lex);
        if (ccmp->lex->cur_tok != ')')
          ParseErr(ccmp, "Expected decltype(name) or decltype(function()).");
        Lex(ccmp->lex);
        if ((mem->flags & HC_MLF_FUN) && mem->fun_ptr && !mem->fun_ptr->argc)
          cls = mem->fun_ptr->return_class;
      } else if (!mem->dim.next) {
        if (mem->flags & HC_MLF_FUN)
          cls = (CHashClass *)mem->fun_ptr;
        else
          cls = mem->member_class;
      }
    } else if (sym && (sym->type & HTT_GLBL_VAR)) {
      g = (CHashGlblVar *)sym;
      if (ccmp->lex->cur_tok == '(')
        ParseErr(ccmp, "Expected decltype(name) or decltype(function()).");
      if (!g->dim.next && !g->fun_ptr)
        cls = g->var_class;
    } else if (sym && (sym->type & HTT_FUN)) {
      fn = (CHashFun *)sym;
      if (ccmp->lex->cur_tok != '(')
        ParseErr(ccmp, "Expected decltype(name) or decltype(function()).");
      Lex(ccmp->lex);
      if (ccmp->lex->cur_tok != ')')
        ParseErr(ccmp, "Expected decltype(name) or decltype(function()).");
      Lex(ccmp->lex);
      if (!fn->argc &&
          !(fn->base.flags & (CLSF_VARGS | CLSF_FUNPTR | CLSF_CIMPORT)))
        cls = fn->return_class;
    } else
      ParseErr(ccmp, "decltype needs a declared object or function name.");
  } else if (ccmp->lex->cur_tok == '(') {
    /* Parse the parenthesized expression into a scratch code control and
     * keep only its type.  The control is dropped, so nothing is emitted. */
    HcExprCtx scratch;
    AirExprDialect sd;
    AirExprId inner;
    CIRNode *last;
    Lex(ccmp->lex);
    CodeCtrlPush(ccmp);
    scratch = *e;
    scratch.npending = 0;
    sd = *e->dialect;
    sd.ctx = &scratch;
    scratch.dialect = &sd;
    if (!air_expr_parse(&sd, e->hooks,
                        air_expr_min_all(sd.smaller_binds_tighter), &inner)) {
      CodeCtrlPop(ccmp);
      ParseErr(ccmp, "Expected an expression in decltype.");
    }
    last = HcExprLast(ccmp);
    if (!CIR_Class(last))
      AssignRawTypeToNode(ccmp, last);
    cls = CIR_Class(last);
    CodeCtrlPop(ccmp);
    if (ccmp->lex->cur_tok != ')')
      ParseErr(ccmp, "Expected ')' in decltype.");
    Lex(ccmp->lex);
  } else
    ParseErr(ccmp,
             "Expected decltype(name), decltype(function()) or "
             "decltype((expression)).");
  if (ccmp->lex->cur_tok != ')')
    ParseErr(ccmp, "Expected ')' after decltype.");
  Lex(ccmp->lex);
  if (!cls ||
      (!cls->ptr_star_cnt &&
       (cls->raw_type < RT_I8i ||
        (cls->raw_type > RT_U64i && cls->raw_type != RT_F64))))
    ParseErr(ccmp,
             "decltype needs a declared scalar/pointer object or "
             "zero-argument function of that type.");
  return cls;
}

/* sizeof(...) / sizeof name: the type is measured, never an expression. */
static int HcExprSizeof(HcExprCtx *e, AirExprId *out) {
  CCmpCtrl *ccmp = e->cc;
  int64_t arg;
  CIRNode *ic;
  CHashClass *tc_class;
  CArrayDim dummy_dim;
  if (ccmp->lex->cur_tok == '(') {
    Lex(ccmp->lex);
    if (HcExprAtDeclType(ccmp)) {
      tc_class = HcExprDeclTypeQuery(e);
      arg = tc_class->sz;
      (ic = CirNew(ccmp->code_ctrl))->op = IC_I64;
      ic->integer = arg;
      CirInsTail(ccmp->code_ctrl, ic);
      if (ccmp->lex->cur_tok != ')')
        ParseErr(ccmp, "Expected a ')'.");
      Lex(ccmp->lex);
      goto sizeof_done;
    }
    if (ccmp->lex->cur_tok != TK_NAME)
      ParseErr(ccmp, "Expected a typename.");
    if (!(tc_class = (CHashClass *)HashFind(ccmp->lex->string, Fs->hash_table,
                                            HTT_CLASS | HC_HTT_INTERNAL_TYPE, 1)))
      ParseErr(ccmp, "Expected a typename.");
    Lex(ccmp->lex);
    tc_class = PrsType(ccmp, tc_class, NULL, NULL, &dummy_dim);
    arg = tc_class->sz * dummy_dim.total_cnt;
    if (dummy_dim.next)
      ArrayDimDel(dummy_dim.next);
    (ic = CirNew(ccmp->code_ctrl))->op = IC_I64;
    ic->integer = arg;
    CirInsTail(ccmp->code_ctrl, ic);
    if (ccmp->lex->cur_tok != ')')
      ParseErr(ccmp, "Expected a ')'.");
    Lex(ccmp->lex);
  } else if (ccmp->lex->cur_tok == TK_NAME) {
    if (!(tc_class = (CHashClass *)HashFind(ccmp->lex->string, Fs->hash_table,
                                            HTT_CLASS | HC_HTT_INTERNAL_TYPE, 1)))
      ParseErr(ccmp, "Expected a typename.");
    arg = tc_class->sz;
    Lex(ccmp->lex);
    (ic = CirNew(ccmp->code_ctrl))->op = IC_I64;
    ic->integer = arg;
    CirInsTail(ccmp->code_ctrl, ic);
  } else
    ParseErr(ccmp, "Expected a typename.");
sizeof_done:
  *out = (AirExprId)(intptr_t)HcExprLast(ccmp);
  return 1;
}

/* offset(Class.member): a compile-time byte offset. */
static int HcExprOffsetOf(HcExprCtx *e, AirExprId *out) {
  CCmpCtrl *ccmp = e->cc;
  CIRNode *ic;
  CHashClass *tc_class;
  if (ccmp->lex->cur_tok != '(')
    ParseErr(ccmp, "Expected a '('.");
  Lex(ccmp->lex);
  if (ccmp->lex->cur_tok != TK_NAME)
    ParseErr(ccmp, "Expected a 'typename'.");
  tc_class =
      (CHashClass *)HashFind(ccmp->lex->string, Fs->hash_table, HTT_CLASS, 1);
  if (!tc_class)
    ParseErr(ccmp, "Expected a 'typename'.");
  Lex(ccmp->lex);
  if (ccmp->lex->cur_tok != '.')
    ParseErr(ccmp, "Expected a '.'.");
  Lex(ccmp->lex);
  if (ccmp->lex->cur_tok != TK_NAME)
    ParseErr(ccmp, "Expected a 'member'.");
  CMemberLst *off_mem = MemberFind(ccmp->lex->string, tc_class);
  if (!off_mem)
    ParseErr(ccmp, "Class '%s' is missing member '%s'.", tc_class->base.str,
             ccmp->lex->string);
  Lex(ccmp->lex);
  if (ccmp->lex->cur_tok != ')')
    ParseErr(ccmp, "Expected a ')'.");
  Lex(ccmp->lex);
  CirSet(ic = CirNew(ccmp->code_ctrl), (CIRNode){
                                           .op = IC_I64,
                                           .integer = off_mem->off,
                                       });
  CirInsTail(ccmp->code_ctrl, ic);
  *out = (AirExprId)(intptr_t)HcExprLast(ccmp);
  return 1;
}

/* True for a token that starts another operand.  The shunting yard simply
 * emitted such a token when it appeared in operator position, leaving the
 * operator stack untouched; parsing it as a continuation of the previous
 * primary reproduces that, including the order of the emitted nodes. */
static int HcExprStartsOperand(int64_t tok) {
  switch (tok) {
  case TK_I64:
  case TK_F64:
  case TK_STR:
  case TK_CHR:
  case TK_NAME:
  case TK_KW_SIZEOF:
  case TK_KW_OFFSET:
    return 1;
  default:
    return 0;
  }
}

/* Operand-position constructs that are not prefix operators: literals,
 * names, strings, characters, sizeof/offset and parenthesized expressions. */
static int HcExprPrimaryAtom(void *ctx, AirExprId *out) {
  HcExprCtx *e = ctx;
  CCmpCtrl *ccmp = e->cc;
  CIRNode *ic, *ic2;
  int64_t str_len;
  char *string;
  CMemberLst *local;
  CHashGlblVar *global_var;
  CCodeMisc *misc;
  switch (ccmp->lex->cur_tok) {
  case 0:
  case '\n':
    return 0;
  case TK_KW_OFFSET:
    Lex(ccmp->lex);
    return HcExprOffsetOf(e, out);
  case TK_KW_SIZEOF:
    Lex(ccmp->lex);
    return HcExprSizeof(e, out);
  case '(': {
    AirExprId inner;
    Lex(ccmp->lex);
    CHashClass *cast_class;
    if (HcExprAtDeclType(ccmp)) {
      /* (decltype(operand))value: the query is a type, never a value. */
      CHashClass *dt_class = HcExprDeclTypeQuery(e);
      CIRNode *cast = CirNew(ccmp->code_ctrl);
      CirSet(cast, (CIRNode){
                       .op = IC_TYPECAST,
                       .misc4 = (void *)(A_CALLOC(sizeof(CArrayDim), NULL)),
                   });
      *CIR_Dim(cast) = (CArrayDim){.total_cnt = INT_MIN, .cnt = 1};
      CIR_SetClass(cast, dt_class);
      if (!CIR_Dim(cast)->next) {
        A_FREE(CIR_Dim(cast));
        CIR_SetDim(cast, NULL);
      }
      CirInsTail(ccmp->code_ctrl, cast);
      if (ccmp->lex->cur_tok != ')')
        ParseErr(ccmp, "Expected a ')'.");
      Lex(ccmp->lex);
      if (!air_expr_parse(e->dialect, e->hooks, 0, &inner))
        ParseErr(ccmp, "Expected an operand after a cast.");
      *out = inner;
      return 1;
    }
    if (ccmp->lex->cur_tok == TK_NAME &&
        (cast_class = (CHashClass *)HashFind(ccmp->lex->string, Fs->hash_table,
                                             HTT_CLASS | HC_HTT_INTERNAL_TYPE, 1)) != NULL) {
      /* Prefix cast (Type)operand. It binds like a unary operator, so parse
         only an operand; HolyC's table gives postfix/unary precedence <= 0. */
      CIRNode *cast = CirNew(ccmp->code_ctrl);
      CirSet(cast, (CIRNode){
                       .op = IC_TYPECAST,
                       .misc4 = (void *)(A_CALLOC(sizeof(CArrayDim), NULL)),
                   });
      *CIR_Dim(cast) = (CArrayDim){.total_cnt = INT_MIN, .cnt = 1};
      Lex(ccmp->lex);
      CIR_SetClass(cast, PrsType(ccmp, cast_class, NULL, CIR_FunAddr(cast), CIR_Dim(cast)));
      if (!CIR_Dim(cast)->next) {
        A_FREE(CIR_Dim(cast));
        CIR_SetDim(cast, NULL);
      }
      CirInsTail(ccmp->code_ctrl, cast);
      if (ccmp->lex->cur_tok != ')')
        ParseErr(ccmp, "Expected a ')'.");
      Lex(ccmp->lex);
      if (!air_expr_parse(e->dialect, e->hooks, 0, &inner))
        ParseErr(ccmp, "Expected an operand after a cast.");
      *out = inner;
      return 1;
    }
    if (ccmp->lex->cur_tok == '{') {
      /* Statement expression: a block whose value is its last direct
       * expression statement.  Its locals are scoped to the block. */
      HcScope scope = {0};
      CIRNode *value;
      CMemberLst *tmp;
      CHashClass *cls;
      int64_t saved_level = hc_stmt_expr_level;
      CIRNode *saved_value = hc_stmt_expr_value;
      int64_t saved_goto = hc_stmt_expr_goto;
      CCodeMisc *anchor, *join;
      scope.outer = hc_scope;
      hc_scope = &scope;
      hc_stmt_expr_level = ccmp->stmt_lvl + 1;
      hc_stmt_expr_value = NULL;
      hc_stmt_expr_goto = 0;
      /* A never-taken branch snapshots the operand stack at the block
       * entry; the join label restores it and discards the values the
       * block's declarations left behind. */
      (HcExprEmit(ccmp, IC_I64))->integer = 0;
      anchor = CodeMiscNew(ccmp, CMT_LABEL);
      anchor->flags |= CMF_TERNARY_MERGE;
      anchor->integer = (int64_t)(uintptr_t)anchor;
      HcExprEmit(ccmp, IC_GOTO_IF)->misc = anchor;
      HcExprEmit(ccmp, IC_LABEL)->misc = anchor;
      Lex(ccmp->lex); /* '{' */
      while (ccmp->lex->cur_tok != '}') {
        if (!PrsStmt(ccmp))
          ParseErr(ccmp, "Expected a statement in a statement expression.");
      }
      Lex(ccmp->lex); /* '}' */
      value = hc_stmt_expr_value;
      HcScopeLeave(&scope);
      hc_scope = scope.outer;
      hc_stmt_expr_level = saved_level;
      hc_stmt_expr_value = saved_value;
      if (hc_stmt_expr_goto)
        ParseErr(ccmp,
                 "goto inside a statement expression is not supported.");
      hc_stmt_expr_goto = saved_goto;
      if (!value)
        ParseErr(ccmp,
                 "A statement expression must end with an expression.");
      AssignRawTypeToNode(ccmp, value);
      cls = CIR_Class(value);
      if (!cls)
        cls = (CHashClass *)HashFind("I64i", Fs->hash_table, HTT_CLASS, 1);
      tmp = HcExprTempLocal(ccmp, cls);
      HcExprStoreEq(ccmp, tmp, value, NULL);
      join = CodeMiscNew(ccmp, CMT_LABEL);
      join->flags |= CMF_TERNARY_MERGE;
      join->integer = (int64_t)(uintptr_t)anchor;
      HcExprEmit(ccmp, IC_LABEL)->misc = join;
      if (ccmp->lex->cur_tok != ')')
        ParseErr(ccmp, "Expected a ')'.");
      Lex(ccmp->lex);
      HcExprEmitLocal(ccmp, tmp);
      *out = (AirExprId)(intptr_t)HcExprLast(ccmp);
      return 1;
    }
    /* The shunting yard kept the grouping marker on its operator stack, so
     * look-behind checks for a pending '&' saw IC_PAREN, not IC_ADDR_OF.
     * Keep a marker in the pending list for the same behavior. */
    HcExprPushPending(e, IC_PAREN);
    if (!air_expr_parse(e->dialect, e->hooks,
                        air_expr_min_all(e->dialect->smaller_binds_tighter),
                        &inner))
      ParseErr(ccmp, "Unclosed '(' or '['.");
    if (ccmp->lex->cur_tok != ')')
      ParseErr(ccmp, "Unclosed '(' or '['.");
    Lex(ccmp->lex);
    if (e->npending)
      e->npending--;
    *out = inner;
    return 1;
  }
  case TK_I64:
    ic = CirNew(ccmp->code_ctrl);
    ic->op = IC_I64;
#if defined(AIWN_HAVE_HOLYC_POSIT)
    if (ccmp->lex->flags & LEXF_POSIT32) {
      ccmp->lex->flags &= ~LEXF_POSIT32;
      ic->integer = (int64_t)air_posit32_from_i64(ccmp->lex->integer);
      ic->raw = RT_P32;
      CIR_SetClass(ic,
                   (CHashClass *)HashFind("P32", Fs->hash_table, HTT_CLASS, 1));
    } else if (ccmp->lex->flags & LEXF_POSIT64) {
      ccmp->lex->flags &= ~LEXF_POSIT64;
      ic->integer = (int64_t)air_posit64_from_i64(ccmp->lex->integer);
      ic->raw = RT_P64;
      CIR_SetClass(ic,
                   (CHashClass *)HashFind("P64", Fs->hash_table, HTT_CLASS, 1));
    } else
#endif
      ic->integer = ccmp->lex->integer;
    CirInsTail(ccmp->code_ctrl, ic);
    Lex(ccmp->lex);
    *out = (AirExprId)(intptr_t)HcExprLast(ccmp);
    return 1;
  case TK_F64:
    ic = CirNew(ccmp->code_ctrl);
#if defined(AIWN_HAVE_HOLYC_POSIT)
    if (ccmp->lex->flags & LEXF_POSIT32) {
      ccmp->lex->flags &= ~LEXF_POSIT32;
      ic->op = IC_I64;
      ic->integer = (int64_t)air_posit32_from_f64(ccmp->lex->flt);
      ic->raw = RT_P32;
      CIR_SetClass(ic,
                   (CHashClass *)HashFind("P32", Fs->hash_table, HTT_CLASS, 1));
    } else if (ccmp->lex->flags & LEXF_POSIT64) {
      ccmp->lex->flags &= ~LEXF_POSIT64;
      ic->op = IC_I64;
      ic->integer = (int64_t)air_posit64_from_f64(ccmp->lex->flt);
      ic->raw = RT_P64;
      CIR_SetClass(ic,
                   (CHashClass *)HashFind("P64", Fs->hash_table, HTT_CLASS, 1));
    } else {
      ic->op = IC_F64;
      ic->flt = ccmp->lex->flt;
    }
#else
    ic->op = IC_F64;
    ic->flt = ccmp->lex->flt;
#endif
    CirInsTail(ccmp->code_ctrl, ic);
    Lex(ccmp->lex);
    *out = (AirExprId)(intptr_t)HcExprLast(ccmp);
    return 1;
  case TK_STR:
    string = PrsString(ccmp, &str_len);
    ic = CirNew(ccmp->code_ctrl);
    ic->op = IC_STR;
    for (misc = (CCodeMisc *)ccmp->code_ctrl->code_misc->next;
         ccmp->code_ctrl->code_misc != &misc->base;
         misc = (CCodeMisc *)misc->base.next) {
      if (misc->type == CMT_STRING)
        if (misc->str_len == str_len)
          if (0 == memcmp(misc->str, string, (size_t)str_len)) {
            ic->misc = misc;
            A_FREE(string);
            goto found_str;
          }
    }
    misc = CodeMiscNew(ccmp, CMT_STRING);
    misc->str_len = str_len;
    misc->str = string;
    ic->misc = misc;
  found_str:
    CirInsTail(ccmp->code_ctrl, ic);
    *out = (AirExprId)(intptr_t)HcExprLast(ccmp);
    return 1;
  case TK_CHR:
    ic = CirNew(ccmp->code_ctrl);
    ic->op = IC_CHR;
    ic->integer = ccmp->lex->integer;
    CirInsTail(ccmp->code_ctrl, ic);
    Lex(ccmp->lex);
    *out = (AirExprId)(intptr_t)HcExprLast(ccmp);
    return 1;
  case TK_NAME:
    if (PrsKw(ccmp, TK_KW_SIZEOF))
      return HcExprSizeof(e, out);
    if (PrsKw(ccmp, TK_KW_OFFSET))
      return HcExprOffsetOf(e, out);
    ic = CirNew(ccmp->code_ctrl);
    if (ccmp->cur_fun) {
      if ((local = MemberFind(ccmp->lex->string, &ccmp->cur_fun->base)) != NULL) {
        ic->op = IC_LOCAL;
        ic->local_mem = local;
        goto name_pass;
      }
    }
    if ((global_var = (CHashGlblVar *)HashFind(ccmp->lex->string,
                                               Fs->hash_table,
                                               HTT_GLBL_VAR | HTT_FUN, 1)) !=
        NULL) {
      if (global_var->base.type & HTT_GLBL_VAR) {
        ic->op = IC_GLOBAL;
        ic->global = global_var;
        goto name_pass;
      }
#if defined(AIWN_EXPERIMENTAL_SEED_PRIVATE_F32)
      if (seed_scalar_find(global_var)) {
        if ((e->npending && HcExprStackTop(e) == IC_ADDR_OF) ||
            HcExprLast(ccmp)->op == IC_ADDR_OF)
          ParseErr(ccmp, "Cannot take the address of a private seed %s function.",
                   seed_scalar_name());
        if (!AiwnSeedScalarEntry(ccmp, global_var, global_var, seed_scalar.raw,
                                 -1))
          ParseErr(ccmp,
                   "Private seed %s requires an already-compiled declaration "
                   "inside a function.",
                   seed_scalar_name());
        /* Consume only the name. The ordinary call parser still handles
         * the argument list, and the typed identity is checked again. */
        Lex(ccmp->lex);
        if (ccmp->lex->cur_tok != '(')
          ParseErr(ccmp,
                   "Private seed %s requires the proven direct declaration "
                   "followed by an argument list.",
                   seed_scalar_name());
        ic->op = IC_GLOBAL;
        ic->global = global_var;
        CirInsTail(ccmp->code_ctrl, ic);
        *out = (AirExprId)(intptr_t)HcExprLast(ccmp);
        return 1;
      }
#endif
      if (HcExprLast(ccmp)->op == IC_ADDR_OF) {
        ic->op = IC_GLOBAL;
        ic->global = global_var;
        goto name_pass;
      } else {
        Lex(ccmp->lex);
        ic->op = IC_GLOBAL;
        ic->global = global_var;
        if (ccmp->lex->cur_tok != '(') {
          // If IC_ADDR_OF comes before,dont do an implicit call
          if (e->npending && HcExprStackTop(e) == IC_ADDR_OF) {
            // Do nothing
            if (ic->global->base.type & HTF_EXTERN)
              ParseWarn(ccmp, "Can't address of extern symbol");
          } else if (ic->global->base.type & HTT_FUN) {
            CirInsTail(ccmp->code_ctrl, ic);
            ic2 = ic;
            (ic = CirNewTail(ccmp->code_ctrl))->op = IC_CALL;
            CirInsBefore(ccmp->code_ctrl, ic, ic2);
            *out = (AirExprId)(intptr_t)HcExprLast(ccmp);
            return 1;
          }
        }
        CirInsTail(ccmp->code_ctrl, ic);
        *out = (AirExprId)(intptr_t)HcExprLast(ccmp);
        return 1;
      }
    } else {
#if defined(AIWN_HAVE_SHARED_HOLYC_WORD_INTRINSICS)
      /* Locals/globals resolved above always win over an intrinsic spelling. */
      int word_op = seed_word_opcode(ccmp->lex->string);
      if (word_op) {
        if (e->npending && HcExprStackTop(e) == IC_ADDR_OF)
          ParseErr(ccmp, "Cannot take the address of a %s intrinsic.",
                   word_op >= IC_POPCNT32_BITS ? "bit-count" : "byte-swap");
        seed_word_call(ccmp, ic, word_op);
        *out = (AirExprId)(intptr_t)HcExprLast(ccmp);
        return 1;
      }
#endif
#if defined(AIWN_EXPERIMENTAL_HOLYC_F32_BITS)
      /* Never intercept an already resolved seed local/global. */
      int f32op = seed_f32_bits_opcode(ccmp->lex->string);
      if (f32op) {
        if (e->npending && HcExprStackTop(e) == IC_ADDR_OF)
          ParseErr(ccmp, "Cannot take the address of a binary32 bits intrinsic.");
        seed_f32_bits_call(ccmp, ic, f32op);
        *out = (AirExprId)(intptr_t)HcExprLast(ccmp);
        return 1;
      }
#endif
      /* CIR nodes are slots in the chunked CIRArray arena, not individual
         heap allocations; the arena reclaims them with its code control. */
      ParseErr(ccmp, "Unknown symbol '%s'.", ccmp->lex->string);
      return 0;
    }
  name_pass:
    Lex(ccmp->lex);
    CirInsTail(ccmp->code_ctrl, ic);
    *out = (AirExprId)(intptr_t)HcExprLast(ccmp);
    return 1;
  default:
    return 0;
  }
}

static int HcExprPrimary(void *ctx, AirExprId *out) {
  HcExprCtx *e = ctx;
  int r = HcExprPrimaryAtom(ctx, out);
  while (r && HcExprStartsOperand(e->cc->lex->cur_tok))
    r = HcExprPrimaryAtom(ctx, out);
  return r;
}

/* Apply a prefix operator to its already-parsed operand. */
static int HcExprPrefixApply(void *ctx, const AirExprOp *op, const AirToken *at,
                             AirExprId operand, AirExprId *out) {
  HcExprCtx *e = ctx;
  CCmpCtrl *ccmp = e->cc;
  CIRNode *ic;
  (void)at;
  (void)operand;
  if (e->npending)
    e->npending--;
  ic = CirNew(ccmp->code_ctrl);
  ic->op = (int32_t)op->id;
  CirInsTail(ccmp->code_ctrl, ic);
  AssignRawTypeToNode(ccmp, ic);
  if (ic->op == IC_PRE_DEC || ic->op == IC_PRE_INC)
    SetIncAmt(ccmp, ic);
  *out = (AirExprId)(intptr_t)HcExprLast(ccmp);
  return 1;
}

/* Apply a binary (or the operand-position spelling of '~'/'!') operator. */
static int HcExprInfixApply(void *ctx, const AirExprOp *op, const AirToken *at,
                           AirExprId lhs, AirExprId rhs, AirExprId *out) {
  HcExprCtx *e = ctx;
  CCmpCtrl *ccmp = e->cc;
  CIRNode *ic;
  (void)at;
  (void)lhs;
  (void)rhs;
  ic = CirNew(ccmp->code_ctrl);
  ic->op = (int32_t)op->id;
  CirInsTail(ccmp->code_ctrl, ic);
  AssignRawTypeToNode(ccmp, ic);
  *out = (AirExprId)(intptr_t)HcExprLast(ccmp);
  return 1;
}

/* Emit `tmp = value` with the local as the left operand.  The value has
 * already been emitted, so the IC_LOCAL is spliced into the physical chain
 * just past the value's subtree: execution order is the reverse of that
 * chain, which puts the local before the value. */
static CIRNode *HcExprStoreEq(CCmpCtrl *ccmp, CMemberLst *tmp, CIRNode *value,
                              CIRNode **local_out) {
  CIRNode *local = CirNew(ccmp->code_ctrl);
  local->op = IC_LOCAL;
  local->local_mem = tmp;
  CIRNode *after = ICFwd(ccmp->code_ctrl, value);
  CIRNode *oldest = value;
  while (oldest->next > 0 &&
         CIR_AT(ccmp->code_ctrl->ir, oldest->next) != after)
    oldest = CIR_AT(ccmp->code_ctrl->ir, oldest->next);
  CirPhysMoveAfter(ccmp->code_ctrl, local, oldest);
  CIR_Emit(ccmp->code_ctrl, local);
  CIRNode *store = CirNew(ccmp->code_ctrl);
  store->op = IC_EQ;
  CirInsTail(ccmp->code_ctrl, store);
  AssignRawTypeToNode(ccmp, store);
  if (local_out)
    *local_out = local;
  return store;
}

/* Apply a postfix operator: call/cast, index, member and ++/--. */

static int HcExprPostfixApply(void *ctx, const AirExprOp *op, const AirToken *at,
                             AirExprId operand, AirExprId *out) {
  HcExprCtx *e = ctx;
  CCmpCtrl *ccmp = e->cc;
  CIRNode *ic, *ic2;
  int64_t arg;
  CHashClass *tc_class;
  (void)at;
  switch ((int64_t)op->id) {
  case HC_EXPR_QUESTION: {
    /* a ? b : c and a ?: b.  Arms are parsed one at a time between control
     * flow, and the value crosses the merge in a hidden local. */
    CCodeMisc *else_label = CodeMiscNew(ccmp, CMT_LABEL);
    CCodeMisc *join_label = CodeMiscNew(ccmp, CMT_LABEL);
    CMemberLst *tmp;
    CIRNode *home1 = NULL, *home2 = NULL, *eq1 = NULL, *eq2 = NULL, *arm;
    CHashClass *cls1 = NULL, *cls2, *merged;
    AirExprId branch;
    int elvis = ccmp->lex->cur_tok == ':';
    if (!ccmp->cur_fun)
      ParseErr(ccmp, "The '?' operator requires a function body.");
    /* Tell the AIR backend to preserve the operand stack across the merge;
     * both labels key off the else label. */
    else_label->flags |= CMF_TERNARY_MERGE;
    join_label->flags |= CMF_TERNARY_MERGE;
    else_label->integer = (int64_t)(uintptr_t)else_label;
    join_label->integer = (int64_t)(uintptr_t)else_label;
    if (elvis) {
      /* a ?: b: evaluate a once, keep it when true. */
      AssignRawTypeToNode(ccmp, arm = (CIRNode *)(intptr_t)operand);
      cls1 = CIR_Class(arm);
      if (!cls1)
        cls1 = (CHashClass *)HashFind("I64i", Fs->hash_table, HTT_CLASS, 1);
      tmp = HcExprTempLocal(ccmp, cls1);
      eq1 = HcExprStoreEq(ccmp, tmp, arm, &home1);
      HcExprEmitLocal(ccmp, tmp);
      HcExprEmit(ccmp, IC_LNOT);
      HcExprEmit(ccmp, IC_GOTO_IF)->misc = else_label;
      HcExprEmit(ccmp, IC_GOTO)->misc = join_label;
      HcExprEmit(ccmp, IC_LABEL)->misc = else_label;
      Lex(ccmp->lex); /* ':' */
      if (!air_expr_parse(e->dialect, e->hooks, 11, &branch))
        ParseErr(ccmp, "Expected an expression after '?:'.");
    } else {
      HcExprEmit(ccmp, IC_LNOT);
      HcExprEmit(ccmp, IC_GOTO_IF)->misc = else_label;
      if (!air_expr_parse(e->dialect, e->hooks,
                          air_expr_min_all(e->dialect->smaller_binds_tighter),
                          &branch))
        ParseErr(ccmp, "Expected an expression after '?'.");
      AssignRawTypeToNode(ccmp, arm = (CIRNode *)(intptr_t)branch);
      cls1 = CIR_Class(arm);
      if (!cls1)
        cls1 = (CHashClass *)HashFind("I64i", Fs->hash_table, HTT_CLASS, 1);
      tmp = HcExprTempLocal(ccmp, cls1);
      eq1 = HcExprStoreEq(ccmp, tmp, arm, &home1);
      HcExprEmit(ccmp, IC_GOTO)->misc = join_label;
      HcExprEmit(ccmp, IC_LABEL)->misc = else_label;
      if (ccmp->lex->cur_tok != ':')
        ParseErr(ccmp, "Expected a ':' in a conditional expression.");
      Lex(ccmp->lex);
      if (!air_expr_parse(e->dialect, e->hooks, 11, &branch))
        ParseErr(ccmp, "Expected an expression after ':'.");
    }
    AssignRawTypeToNode(ccmp, arm = (CIRNode *)(intptr_t)branch);
    cls2 = CIR_Class(arm);
    if (!cls2)
      cls2 = (CHashClass *)HashFind("I64i", Fs->hash_table, HTT_CLASS, 1);
    eq2 = HcExprStoreEq(ccmp, tmp, arm, &home2);
    merged = HcExprMergeClass(ccmp, cls1, cls2);
    if (merged && merged != tmp->member_class) {
      tmp->member_class = merged;
      if (home1) {
        home1->raw = 0;
        CIR_SetClass(home1, merged);
      }
      if (home2) {
        home2->raw = 0;
        CIR_SetClass(home2, merged);
      }
      if (eq1) {
        eq1->raw = 0;
        AssignRawTypeToNode(ccmp, eq1);
      }
      if (eq2) {
        eq2->raw = 0;
        AssignRawTypeToNode(ccmp, eq2);
      }
    }
    HcExprEmit(ccmp, IC_LABEL)->misc = join_label;
    HcExprEmitLocal(ccmp, tmp);
    break;
  }
  case IC_POST_INC:
  case IC_POST_DEC:
    ic = CirNew(ccmp->code_ctrl);
    ic->op = (int32_t)op->id;
    CirInsTail(ccmp->code_ctrl, ic);
    AssignRawTypeToNode(ccmp, ic);
    SetIncAmt(ccmp, ic);
    break;
  case IC_DOT:
  case IC_ARROW:
    AssignRawTypeToNode(ccmp, ic2 = HcExprLast(ccmp));
    if (ccmp->lex->cur_tok != TK_NAME)
      ParseErr(ccmp, "Expected a name.");
    if (op->id == IC_DOT) {
      if (!CIR_Class(ic2))
        ParseErr(ccmp, "Can't get member of untyped expression.");
      if (!MemberFind(ccmp->lex->string, CIR_Class(ic2)))
        ParseErr(ccmp, "Class '%s' is missing member '%s'\n",
                 CIR_Class(ic2)->base.str, ccmp->lex->string);
      CirSet(ic = CirNew(ccmp->code_ctrl),
             (CIRNode){
                 .op = IC_DOT,
                 .local_mem = MemberFind(ccmp->lex->string, CIR_Class(ic2)),
             });
      CirInsTail(ccmp->code_ctrl, ic);
    } else {
      if (!CIR_Class(ic2) || !CIR_ClassStars(ccmp->code_ctrl, ic2))
        ParseErr(ccmp, "Can't get member of non-pointer/array.");
      if (!MemberFind(ccmp->lex->string, CIR_Class(ic2) - 1))
        ParseErr(ccmp, "Class '%s' is missing member '%s'\n",
                 CIR_Class(ic2)[-1].base.str, ccmp->lex->string);
      CirSet(ic = CirNew(ccmp->code_ctrl),
             (CIRNode){
                 .op = IC_ARROW,
                 .local_mem = MemberFind(ccmp->lex->string, CIR_Class(ic2) - 1),
             });
      CirInsTail(ccmp->code_ctrl, ic);
      CIR_SetFun(ic, ic->local_mem->fun_ptr);
    }
    Lex(ccmp->lex);
    break;
  case IC_ARRAY_ACC: {
    AirExprId inner;
    HcExprPushPending(e, IC_ARRAY_ACC);
    if (!air_expr_parse(e->dialect, e->hooks,
                        air_expr_min_all(e->dialect->smaller_binds_tighter),
                        &inner))
      ParseErr(ccmp, "Unclosed '(' or '['.");
    if (ccmp->lex->cur_tok != ']')
      ParseErr(ccmp, "Unclosed '(' or '['.");
    Lex(ccmp->lex);
    if (e->npending)
      e->npending--;
#if AIWN_BIG_ENDIAN
    {
      CIRNode *idx_node = HcExprLast(ccmp);
      CIRNode *base_node = ICFwd(ccmp->code_ctrl, idx_node);
      if (base_node &&
          (base_node->op == IC_DOT || base_node->op == IC_ARROW) &&
          base_node->local_mem) {
        AssignRawTypeToNode(ccmp, base_node);
        CIRNode *obj_node =
            CIR_AT(ccmp->code_ctrl->ir,
                   CIR_AT(ccmp->code_ctrl->ir, base_node->idx)->next);
        CHashClass *parent =
            base_node->op == IC_DOT
                ? CIR_Class(obj_node)
                : (CIR_Class(obj_node) &&
                           CIR_ClassStars(ccmp->code_ctrl, obj_node)
                       ? CIR_Class(obj_node) - 1
                       : NULL);
        int64_t sw_cnt = BeSubwordElemCount(parent, base_node->local_mem);
        if (sw_cnt > 1) {
          if (idx_node->op == IC_I64) {
            idx_node->integer = (sw_cnt - 1) - idx_node->integer;
          } else {
            AssignRawTypeToNode(ccmp, idx_node);
            if (idx_node->raw == RT_F64) {
              CIRNode *toi = CirNew(ccmp->code_ctrl);
              toi->op = IC_TO_I64;
              CirInsTail(ccmp->code_ctrl, toi);
              AssignRawTypeToNode(ccmp, toi);
            }
            CIRNode *neg = CirNew(ccmp->code_ctrl);
            neg->op = IC_NEG;
            CirInsTail(ccmp->code_ctrl, neg);
            AssignRawTypeToNode(ccmp, neg);
            CIRNode *bias = CirNew(ccmp->code_ctrl);
            bias->op = IC_I64;
            bias->integer = sw_cnt - 1;
            CirInsTail(ccmp->code_ctrl, bias);
            AssignRawTypeToNode(ccmp, bias);
            CIRNode *add = CirNew(ccmp->code_ctrl);
            add->op = IC_ADD;
            CirInsTail(ccmp->code_ctrl, add);
            AssignRawTypeToNode(ccmp, add);
          }
        }
      }
    }
#endif
    (ic = CirNew(ccmp->code_ctrl))->op = IC_ARRAY_ACC;
    CirInsTail(ccmp->code_ctrl, ic);
    AssignRawTypeToNode(ccmp, ic);
    break;
  }
  case IC_PAREN:
    if (ccmp->lex->cur_tok == TK_NAME &&
        (tc_class = (CHashClass *)HashFind(ccmp->lex->string, Fs->hash_table,
                                           HTT_CLASS | HC_HTT_INTERNAL_TYPE, 1)) != NULL) {
      /* Postfix cast x(Type); a function symbol before it is invoked
       * implicitly unless its address was taken. */
      ic2 = HcExprLast(ccmp);
      if (ic2->op == IC_GLOBAL) {
        if (ic2->global->base.type & HTT_FUN) {
          (ic = CirNewTail(ccmp->code_ctrl))->op = IC_CALL;
          CirInsTail(ccmp->code_ctrl, ic);
          AssignRawTypeToNode(ccmp, ic);
        }
      }
      ic2 = HcExprLast(ccmp);
      CirSet(ic = CirNew(ccmp->code_ctrl),
             (CIRNode){
                 .op = IC_TYPECAST,
                 .misc4 = (void *)(A_CALLOC(sizeof(CArrayDim), NULL)),
             });
      *CIR_Dim(ic) = (CArrayDim){
          .total_cnt = INT_MIN, // If still negative,we didint get a dim
          .cnt = 1,
      };
      Lex(ccmp->lex);
      CIR_SetClass(ic, PrsType(ccmp, tc_class, NULL, CIR_FunAddr(ic), CIR_Dim(ic)));
      if (!CIR_Dim(ic)->next) {
        A_FREE(CIR_Dim(ic));
        CIR_SetDim(ic, NULL);
      }
      CirInsTail(ccmp->code_ctrl, ic);
      if (ccmp->lex->cur_tok != ')')
        ParseErr(ccmp, "Expected a ')'.");
      Lex(ccmp->lex);
      /* If the operand is a function symbol (not taken with `&`), invoke it
       * implicitly before applying the postfix typecast. */
      if (ic2->op == IC_GLOBAL) {
        if (HcExprStackTop(e) == IC_ADDR_OF) {
          if (ic2->global->base.type & HTF_EXTERN)
            ParseErr(ccmp, "Can't address of extern symbol");
        } else if (ic2->global->base.type & HTT_FUN) {
          (ic = CirNewTail(ccmp->code_ctrl))->op = IC_CALL;
          CirInsBefore(ccmp->code_ctrl, ic, ic2);
        }
      }
    } else if (HcExprLast(ccmp)->op == IC_TYPECAST) {
      /* (Type)(expr): the parentheses hold the cast's operand, so do not
         form a call of the cast. */
      ParseExpr(ccmp, 0);
      if (ccmp->lex->cur_tok != ')')
        ParseErr(ccmp, "Expected a ')'.");
      Lex(ccmp->lex);
    } else {
      /* Argument list: the call node is deferred until the arguments have
       * been emitted, then moved in front of them. */
      (ic = CirNewTail(ccmp->code_ctrl))->op = IC_CALL;
      for (arg = 0;;) {
        ic2 = HcExprLast(ccmp);
        ParseExpr(ccmp, PEF_NO_COMMA);
        if (ic2 != HcExprLast(ccmp))
          arg++;
        if (ccmp->lex->cur_tok == ')') {
          Lex(ccmp->lex);
          break;
        }
        if (ic2 == HcExprLast(ccmp)) {
          // Found no argument so make a IC_NOP
          (ic2 = CirNew(ccmp->code_ctrl))->op = IC_NOP;
          CirInsTail(ccmp->code_ctrl, ic2);
          arg++;
        }
        if (ccmp->lex->cur_tok == ',') {
          Lex(ccmp->lex);
        } else
          ParseErr(ccmp, "Expected a ')'.");
      }
      ic->length = arg;
      CirInsTail(ccmp->code_ctrl, ic);
      AssignRawTypeToNode(ccmp, ic);
    }
    break;
  default:
    return 0;
  }
  *out = (AirExprId)(intptr_t)HcExprLast(ccmp);
  return 1;
}

int64_t ParseExpr(CCmpCtrl *ccmp, int64_t flags) {
  CIRNode *orig = HcExprLast(ccmp);
  HcExprCtx ctx = {.cc = ccmp, .flags = flags};
  AirExprDialect dialect = {
      .ctx = &ctx,
      .smaller_binds_tighter = true,
      .current = HcExprCurrent,
      .advance = HcExprAdvance,
      .prefix = HcExprPrefixClass,
      .infix = HcExprInfixClass,
  };
  AirExprHooks hooks = {
      .primary = HcExprPrimary,
      .prefix = HcExprPrefixApply,
      .infix = HcExprInfixApply,
      .postfix = HcExprPostfixApply,
  };
  AirExprId out = 0;
  ctx.dialect = &dialect;
  ctx.hooks = &hooks;
  if (!air_expr_parse(&dialect, &hooks,
                      air_expr_min_all(dialect.smaller_binds_tighter), &out))
    return 0;
  if (ccmp->is_lock_expr && orig) {
    // Stamp every node produced by this expression (the head is the
    // sentinel).  The backend only acts on the flag for RMW-capable ops.
    CIRNode *walk = HcExprLast(ccmp);
    while (walk && walk != orig) {
      walk->flags |= ICF_LOCK_EXPR;
      walk = CIR_AT(ccmp->code_ctrl->ir, CIR_AT(ccmp->code_ctrl->ir, walk->idx)->next);
    }
    if (walk)
      walk->flags |= ICF_LOCK_EXPR;
  }
  return orig != HcExprLast(ccmp);
}

int64_t ParseWarn(CCmpCtrl *ctrl, char *fmt, ...) {
  va_list lst;
  va_start(lst, fmt);
  char buf[STR_LEN];
  vsnprintf(buf, sizeof(buf), fmt, lst);
  va_end(lst);
  const char *fn = (ctrl->lex && ctrl->lex->file) ? ctrl->lex->file->filename : "<eof>";
  int ln = (ctrl->lex && ctrl->lex->file) ? (int)ctrl->lex->file->ln + 1 : 0;
  int col = (ctrl->lex && ctrl->lex->file) ? (int)ctrl->lex->file->col + 1 : 0;
  return fprintf(AIWNIOS_OSTREAM, "WARN:%s:%d:%d %s\n", fn, ln, col, buf);
}

int64_t ParseErr(CCmpCtrl *ctrl, char *fmt, ...) {
  va_list lst;
  va_start(lst, fmt);
  char buf[STR_LEN];
  vsnprintf(buf, sizeof(buf), fmt, lst);
  va_end(lst);
  const char *fn = (ctrl->lex && ctrl->lex->file) ? ctrl->lex->file->filename : "<eof>";
  int ln = (ctrl->lex && ctrl->lex->file) ? (int)ctrl->lex->file->ln + 1 : 0;
  int col = (ctrl->lex && ctrl->lex->file) ? (int)ctrl->lex->file->col + 1 : 0;
  fprintf(AIWNIOS_OSTREAM, "ERR:%s:%d:%d %s\n", fn, ln, col, buf);
  int64_t code = 0;
  memcpy(&code, "Prs", 3);
  throw(code);
  __builtin_trap();
}

/* Resolve the current TK_NAME token's keyword ID at most once per token.
 * Statement/declaration parsing probes 10-15 keywords sequentially on the
 * same identifier; caching on CLexer eliminates repeat HTT_KEYWORD probes. */
static inline int32_t LexCurKw(CLexer *lex) {
  if (lex->cur_tok != TK_NAME)
    return -1;
  if (!lex->cur_kw_valid) {
    CHashKeyword *kw =
        (CHashKeyword *)HashFind(lex->string, Fs->hash_table, HTT_KEYWORD, 1);
    lex->cur_kw = kw ? (int32_t)kw->tk : -1;
    lex->cur_kw_valid = 1;
  }
  return lex->cur_kw;
}

int64_t PrsKw(CCmpCtrl *ccmp, int64_t kwt) {
  if (LexCurKw(ccmp->lex) == (int32_t)kwt) {
    Lex(ccmp->lex);
    return 1;
  }
  return 0;
}
static int64_t PeekKw(CCmpCtrl *ccmp, int64_t kwt) {
  return LexCurKw(ccmp->lex) == (int32_t)kwt;
}

#if AIWN_ARCH_E2K
// Test grammar positions, not token spelling in Lex(): CMemberLst.reg and
// other class members named after a keyword remain valid on e2k.
static void CheckE2kKeyword(CCmpCtrl *ccmp) {
  int32_t kw = LexCurKw(ccmp->lex);
  if (kw < 0)
    return;
  if (kw == TK_KW_ASM)
    ParseErr(ccmp, "Inline assembly is unavailable on e2k.");
  if (kw == TK_KW_REG || kw == TK_KW_NOREG)
    ParseErr(ccmp, "Explicit reg/noreg variables are unavailable on e2k.");
}
#endif

int64_t PrsGoto(CCmpCtrl *ccmp) {
  CIRNode *rpn;
  CCodeMisc *misc;
  if (PrsKw(ccmp, TK_KW_GOTO)) {
    if (hc_stmt_expr_level)
      hc_stmt_expr_goto = 1;
    if (ccmp->lex->cur_tok != TK_NAME) {
      ParseErr(ccmp, "Expected a name.");
      return 0;
    }
    rpn = CirNew(ccmp->code_ctrl);
    rpn->op = IC_GOTO;
    for (misc = (CCodeMisc *)ccmp->code_ctrl->code_misc->next;
         &misc->base != ccmp->code_ctrl->code_misc;
         misc = (CCodeMisc *)misc->base.next) {
      if (misc->type == CMT_LABEL)
        if (misc->str)
          if (!strcmp(misc->str, ccmp->lex->string)) {
            rpn->misc = misc;
            goto found;
          }
    }
    rpn->misc = CodeMiscNew(ccmp, CMT_LABEL);
    rpn->misc->str = A_CALLOC(ccmp->lex->str_len + 1, NULL);
    memcpy(rpn->misc->str, ccmp->lex->string, ccmp->lex->str_len + 1);
  found:
    CirInsTail(ccmp->code_ctrl, rpn);
    Lex(ccmp->lex);
    if (ccmp->lex->cur_tok != ';') {
      ParseErr(ccmp, "Expected a ';'.");
      return 0;
    }
    Lex(ccmp->lex);
    return 1;
  }
  return 0;
}
#ifdef AIWN_EXPERIMENTAL_HOLYC_DECLTYPE
#include "decltype_shape.h"

static CHashClass *PrsDeclTypeQuery(CCmpCtrl *ccmp) {
  int state=AIWN_DT_OPEN;
  CHash *sym=NULL;
  CHashClass *cls=NULL;
  Lex(ccmp->lex); /* contextual decltype */
  while (state<AIWN_DT_OBJECT) {
    int64_t raw=ccmp->lex->cur_tok;
    unsigned token=raw==TK_NAME ? AIWN_DT_IDENT :
                   (raw=='(' || raw==')') ? (unsigned)raw : 0;
    if (state==AIWN_DT_NAME && token==AIWN_DT_IDENT)
      sym=HashFind(ccmp->lex->string,Fs->hash_table,HTT_GLBL_VAR|HTT_FUN,1);
    state=AiwnHolyCDeclTypeStep((unsigned)state,token);
    if (state==AIWN_DT_INVALID)
      ParseErr(ccmp,"Expected decltype(name) or decltype(function()).");
    Lex(ccmp->lex);
  }
  if (sym && state==AIWN_DT_OBJECT && (sym->type&HTT_GLBL_VAR)) {
    CHashGlblVar *g=(CHashGlblVar *)sym;
    if (!g->dim.next && !g->fun_ptr) cls=g->var_class;
  } else if (sym && state==AIWN_DT_RESULT && (sym->type&HTT_FUN)) {
    CHashFun *fun=(CHashFun *)sym;
    if (!fun->argc && !(fun->base.flags&(CLSF_VARGS|CLSF_FUNPTR|CLSF_CIMPORT)))
      cls=fun->return_class;
  }
  if (!cls || (!cls->ptr_star_cnt && (cls->raw_type<RT_I8i ||
        (cls->raw_type>RT_U64i && cls->raw_type!=RT_F64))))
    ParseErr(ccmp,"decltype needs a declared scalar/pointer object or zero-argument function of that type.");
  return cls;
}
#endif

int64_t _PrsStmt(CCmpCtrl *ccmp) {
  CHashClass *cls, *cls2;
  CIRNode *rpn;
  CCodeMisc *misc;
  int64_t is_func = 0, flags = 0;
  int64_t found_label = 0;
  char *import_name = NULL, *string;
  int64_t str_len, argc;
  // Check for label if not a function,global or local
  if (ccmp->lex->cur_tok == TK_NAME) {
    if (ccmp->cur_fun)
      if (MemberFind(ccmp->lex->string, &ccmp->cur_fun->base))
        goto not_label;
    if (HashFind(
            ccmp->lex->string, Fs->hash_table,
            HTT_GLBL_VAR | HTT_GLBL_VAR | HTT_CLASS | HTT_KEYWORD | HTT_FUN, 1))
      goto not_label;
#ifdef AIWN_EXPERIMENTAL_HOLYC_DECLTYPE
    if (!strcmp(ccmp->lex->string,"decltype")) {
      if (ccmp->cur_fun) ParseErr(ccmp,"decltype declarations currently require file scope.");
      cls=PrsDeclTypeQuery(ccmp);
      goto prs_global_loop;
    }
#endif
#if defined(AIWN_HAVE_SHARED_HOLYC_WORD_INTRINSICS)
    if(seed_word_opcode(ccmp->lex->string))goto not_label;
#endif
#if defined(AIWN_EXPERIMENTAL_HOLYC_F32_BITS)
    if(seed_f32_bits_opcode(ccmp->lex->string))goto not_label;
#endif
    rpn = CirNew(ccmp->code_ctrl);
    rpn->op = IC_LABEL;
    found_label = 1;
    for (misc = (CCodeMisc *)ccmp->code_ctrl->code_misc->next;
         &misc->base != ccmp->code_ctrl->code_misc;
         misc = (CCodeMisc *)misc->base.next) {
      if (misc->type == CMT_LABEL && misc->str)
        if (!strcmp(misc->str, ccmp->lex->string)) {
          rpn->misc = misc;
          goto label_fin;
        }
    }
    rpn->misc = CodeMiscNew(ccmp, CMT_LABEL);
    rpn->misc->str = A_STRDUP(ccmp->lex->string, NULL);
  label_fin:
    if (rpn->misc->flags & CMF_DEFINED)
      ParseErr(ccmp, "Redefinition of label '%s'.", rpn->misc->str);
    rpn->misc->flags |= CMF_DEFINED;
    Lex(ccmp->lex);
    if (ccmp->lex->cur_tok != ':') {
      ParseErr(ccmp, "Expected a ':'.");
      return 0;
    }
    Lex(ccmp->lex);
  }
not_label:
  if (found_label) {
    CirInsTail(ccmp->code_ctrl, rpn);
    if (!PrsStmt(ccmp)) {
      ParseErr(ccmp, "Expected a statement for a label.");
    }
    return 1;
  }
#if AIWN_ARCH_E2K
  CheckE2kKeyword(ccmp);
#endif
  // `lock EXPRESSION;` / `lock { ... }` â the prefix applies to every
  // read-modify-write expression in the following statement.  ParseExpr()
  // stamps ICF_LOCK_EXPR on the nodes it creates while is_lock_expr is set;
  // the Rust backend lowers those nodes to atomic_rmw.
  if (PrsKw(ccmp, TK_KW_LOCK)) {
    int64_t ret;
    ccmp->is_lock_expr++;
    ret = PrsStmt(ccmp);
    ccmp->is_lock_expr--;
    return ret;
  }
  if (PrsKw(ccmp, TK_KW_BREAK)) {
    if (!ccmp->code_ctrl->break_to) {
      ParseErr(ccmp, "Unexpected break.");
      return 0;
    }
    if (ccmp->lex->cur_tok != ';') {
      ParseErr(ccmp, "Expected a ';'.");
      return 0;
    }
    Lex(ccmp->lex);
    if (ccmp->flags & CCF_IN_SUBSWITCH_START_BLOCK) {
      rpn = CirNew(ccmp->code_ctrl);
      rpn->op = IC_SUB_RET;
      CirInsTail(ccmp->code_ctrl, rpn);
    } else {
      rpn = CirNew(ccmp->code_ctrl);
      rpn->op = IC_GOTO;
      rpn->misc = ccmp->code_ctrl->break_to;
      CirInsTail(ccmp->code_ctrl, rpn);
    }
    return 1;
  }
  if (PrsTry(ccmp))
    return 1;
  if (PrsGoto(ccmp))
    return 1;
  if (PrsReturn(ccmp))
    return 1;
  if (PrsScope(ccmp))
    return 1;
  if (PrsIf(ccmp))
    return 1;
  if (PrsFor(ccmp))
    return 1;
  if (PrsSwitch(ccmp))
    return 1;
  if (PrsWhile(ccmp))
    return 1;
  if (PrsDo(ccmp))
    return 1;
  if (PrsKw(ccmp, TK_KW_EXTERN)) {
    flags = PRSF_EXTERN;
  prs_global:
    if (ccmp->lex->cur_tok != TK_NAME)
      ParseErr(ccmp, "Expected a type name.");
    if ((cls = (CHashClass *)HashFind(ccmp->lex->string, Fs->hash_table,
                                      HTT_CLASS, 1)) != NULL) {
      Lex(ccmp->lex);
    } else if (!(cls = PrsClass(ccmp, flags)))
      ParseErr(ccmp, "Expected a type name.");
    else { // cls was declared if we reach here
      // Don't whine about class declaration without variable declared also
      if (ccmp->lex->cur_tok == ';') {
        Lex(ccmp->lex);
        return 1;
      }
    }
  prs_global_loop:
    PrsDecl(ccmp, cls, NULL, &is_func, flags, import_name);
    if (is_func) {
      return 1;
    } else if (ccmp->lex->cur_tok == ',') {
      Lex(ccmp->lex);
      goto prs_global_loop;
    }
    if (ccmp->lex->cur_tok != ';' && !is_func) {
      ParseErr(ccmp, "Expected ';'");
      return 0;
    }
    if (import_name)
      A_FREE(import_name);
  } else if (PrsKw(ccmp, TK_KW__EXTERN)) {
    flags = PRSF__EXTERN;
    if (ccmp->lex->cur_tok != TK_NAME)
      ParseErr(ccmp, "Expected a extern name.");
    import_name = A_STRDUP(ccmp->lex->string, NULL);
    goto prs_global;
  } else if (PrsKw(ccmp, TK_KW_IMPORT)) {
    flags = PRSF_IMPORT;
    goto prs_global;
  } else if (PrsKw(ccmp, TK_KW__IMPORT)) {
    flags = PRSF__IMPORT;
    if (ccmp->lex->cur_tok != TK_NAME)
      ParseErr(ccmp, "Expected a import name.");
    import_name = A_STRDUP(ccmp->lex->string, NULL);
    goto prs_global;
  }
  if (PrsKw(ccmp, TK_KW_STATIC)) {
    flags |= PRSF_STATIC;
  }
  if (ccmp->lex->cur_tok == TK_NAME) {
    if ((cls = PrsClass(ccmp, flags)) != NULL)
      goto mloop;
    if ((cls = (CHashClass *)HashFind(ccmp->lex->string, Fs->hash_table,
                                      HTT_CLASS, 1)) != NULL) {
      Lex(ccmp->lex);
      // Here's the deal,TempleOS lets you put a fallback type a class/union
      // Time to rock like kanYe West
      if (PeekKw(ccmp, TK_KW_CLASS)) {
      ye:
        cls2 = PrsClass(ccmp, 0);
        if (!cls2)
          ParseErr(ccmp, "Expected a class.");
        cls2->fwd_class = cls;
        cls2->raw_type = cls->raw_type;
        cls = cls2;
      } else if (PeekKw(ccmp, TK_KW_UNION)) {
        goto ye;
      }
    mloop:
      if (ccmp->cur_fun) {
        PrsDecl(ccmp, cls, &ccmp->cur_fun->base, NULL, flags, NULL);
      } else
        goto prs_global_loop;
      if (is_func)
        return 1;
      if (ccmp->lex->cur_tok == ',') {
        Lex(ccmp->lex);
        goto mloop;
      }
      if (ccmp->lex->cur_tok != ';' && !is_func) {
        ParseErr(ccmp, "Expected ';'");
        return 0;
      }
      Lex(ccmp->lex);
      return 1;
    }
  }
  if (ccmp->lex->cur_tok == TK_STR) {
    string = PrsString(ccmp, &str_len);
    CirSet(rpn = CirNew(ccmp->code_ctrl),
           (CIRNode){
               .op = IC_GLOBAL,
               .global = (CHashGlblVar *)HashFind("Print", Fs->hash_table,
                                                  HTT_FUN, 1),
           });
    if (!rpn->global)
      ParseErr(ccmp, "'Print' function doesnt exist yet.");
    CirInsTail(ccmp->code_ctrl, rpn);
    (rpn = CirNew(ccmp->code_ctrl))->op = IC_STR;
    for (misc = (CCodeMisc *)ccmp->code_ctrl->code_misc->next;
         ccmp->code_ctrl->code_misc != &misc->base;
         misc = (CCodeMisc *)misc->base.next) {
      if (misc->type == CMT_STRING)
        if (misc->str_len == str_len)
          if (0 == memcmp(misc->str, string, (size_t)str_len)) {
            A_FREE(string);
            goto found_str;
          }
    }
    misc = CodeMiscNew(ccmp, CMT_STRING);
    misc->str_len = str_len;
    misc->str = string;
  found_str:
    rpn->misc = misc;
    argc = 1;
    CirInsTail(ccmp->code_ctrl, rpn);
    for (;;) {
      switch (ccmp->lex->cur_tok) {
        break;
      case ',':
        Lex(ccmp->lex);
        if (!ParseExpr(ccmp, PEF_NO_COMMA)) {
          ParseErr(ccmp, "Expected an expression,");
        }
        argc++;
        break;
      case ';':
        Lex(ccmp->lex);
        goto fin_str;
        break;
      default:
        ParseErr(ccmp, "Expected an argument.");
      }
    }
  fin_str:
    CirSet(rpn = CirNew(ccmp->code_ctrl), (CIRNode){
                               .op = IC_CALL,
                               .length = argc,
                           });
    CirInsTail(ccmp->code_ctrl, rpn);
    if (ccmp->stmt_lvl == 1 && ccmp->cur_fun)
      ccmp->fun_last_exp =
          CIR_AT(ccmp->code_ctrl->ir, CIR_HEAD_NODE(ccmp->code_ctrl)->next);
    return 1;
  }
  if (ccmp->lex->cur_tok == ';') {
    Lex(ccmp->lex);
    (rpn = CirNew(ccmp->code_ctrl))->op = IC_NOP;
    CirInsTail(ccmp->code_ctrl, rpn);
    return 1;
  }
  if (ParseExpr(ccmp, 0)) {
    if (ccmp->lex->cur_tok != ';')
      ParseErr(ccmp, "Expected a ';'.");
    Lex(ccmp->lex);
    if (ccmp->stmt_lvl == 1 && ccmp->cur_fun)
      ccmp->fun_last_exp =
          CIR_AT(ccmp->code_ctrl->ir, CIR_HEAD_NODE(ccmp->code_ctrl)->next);
    /* Only statements directly in the statement-expression block supply its
     * value; an expression inside a nested if/loop does not. */
    if (hc_stmt_expr_level && ccmp->stmt_lvl == hc_stmt_expr_level &&
        ccmp->cur_fun)
      hc_stmt_expr_value =
          CIR_AT(ccmp->code_ctrl->ir, CIR_HEAD_NODE(ccmp->code_ctrl)->next);
    return 1;
  }
  return 0;
}

int64_t PrsStmt(CCmpCtrl *ccmp) {
  if (!ccmp || !ccmp->code_ctrl)
    return 0;
  CIRNode *old = CIR_AT(ccmp->code_ctrl->ir, CIR_HEAD_NODE(ccmp->code_ctrl)->next), *cur;
  // Nested statements (if/while bodies, blocks) must not supply the
  // function's implicit return value: only a top-level expression statement
  // may leave its value in RAX.
  if (ccmp->stmt_lvl == 0 && ccmp->cur_fun)
    ccmp->fun_last_exp = NULL;
  ccmp->stmt_lvl++;
  char ret = _PrsStmt(ccmp);
  ccmp->stmt_lvl--;
  if (old == CIR_AT(ccmp->code_ctrl->ir, CIR_HEAD_NODE(ccmp->code_ctrl)->next)) {
    (old = CirNew(ccmp->code_ctrl))->op = IC_NOP;
    CirInsTail(ccmp->code_ctrl, old);
  } else if (ICFwd(ccmp->code_ctrl, cur = CIR_AT(ccmp->code_ctrl->ir,
                                CIR_HEAD_NODE(ccmp->code_ctrl)->next)) != old) {
  }
  return ret;
}
int64_t PrsScope(CCmpCtrl *ccmp) { // YES
  if (ccmp->lex->cur_tok == '{') {
    Lex(ccmp->lex);
    while (ccmp->lex->cur_tok != '}') {
      if (!PrsStmt(ccmp)) {
        ParseErr(ccmp, "Expected an expression.");
        return 0;
      }
    }
    Lex(ccmp->lex);
    return 1;
  }
  return 0;
}

void OptPassConstFold(CCmpCtrl *cctrl);

// Try to evaluate a parsed constant expression without a full JIT compile.
// After AssignRawTypeToNode + OptPassConstFold, a pure constant expression is
// reduced to a single IC_I64/IC_F64 node followed by IC_RET.  Expressions that
// still reference symbols fall back to Compile().
static bool PrsTryConstEval(CCmpCtrl *ccmp, int64_t *out_i, double *out_f,
                            bool *is_f64) {
  CIRArray *a = ccmp->code_ctrl->ir;
  CIRNode *head = CIR_AT(a, 0), *r, *only = NULL;
  int64_t cnt = 0;
  for (r = CIR_AT(a, CIR_AT(a, 0)->next); r != head;
       r = CIR_AT(a, CIR_AT(a, (r)->idx)->next)) {
    AssignRawTypeToNode(ccmp, r);
  }
  OptPassConstFold(ccmp);
  for (r = CIR_AT(a, CIR_AT(a, 0)->next); r != head;
       r = CIR_AT(a, CIR_AT(a, (r)->idx)->next)) {
    if (r->op == IC_RET || r->op == IC_NOP)
      continue;
    cnt++;
    only = r;
  }
  if (cnt != 1 || !only)
    return false;
  if (only->op == IC_I64) {
    *out_i = only->integer;
    *is_f64 = false;
    return true;
  }
  if (only->op == IC_F64) {
    *out_f = only->flt;
    *is_f64 = true;
    return true;
  }
  // With strings on the heap the Rust backend lowers IC_STR to iconst(m->str)
  // directly in the backend.  Return that address here so
  // string tables like x86_op_name[] skip a full JIT compile per element.
  // Without the flag IC_STR is a symbol/reloc, so it must not be folded.
  if (only->op == IC_STR && (ccmp->flags & CCF_STRINGS_ON_HEAP) && only->misc) {
    CCodeMisc *m = (CCodeMisc *)only->misc;
    if (!m->str)
      return false;
    *out_i = (int64_t)m->str;
    // The normal IC_STR lowering marks the string stolen so CodeCtrlDel() does
    // not free it; do the same here while preserving m->str for any
    // deduplicated IC_STR sharing this misc.
    m->flags |= CMF_STR_STOLEN;
    *is_f64 = false;
    return true;
  }
  return false;
}

int64_t PrsI64(CCmpCtrl *ccmp) {
  int64_t res;
  int64_t (*bin)(void);
  union {
    int64_t i;
    double f;
  } _if;
  CIRNode *ret;
  CHashFun *fun = ccmp->cur_fun;
  ccmp->cur_fun = NULL;
  CodeCtrlPush(ccmp);
  ParseExpr(ccmp, PEF_NO_COMMA);
  ret = CirNewTail(ccmp->code_ctrl);
  ret->op = IC_RET;
  CirInsTail(ccmp->code_ctrl, ret);
  {
    int64_t ci = 0;
    double cf = 0;
    bool isf = false;
    if (PrsTryConstEval(ccmp, &ci, &cf, &isf)) {
      CodeCtrlPop(ccmp);
      ccmp->cur_fun = fun;
      return isf ? (int64_t)cf : ci;
    }
  }
  bin = (int64_t (*)(void))Compile(ccmp, NULL, NULL, ccmp->final_hc);
  int old = SetWriteNP(1);
  if (AssignRawTypeToNode(
          ccmp, CIR_AT(ccmp->code_ctrl->ir,
                       CIR_AT(ccmp->code_ctrl->ir, (CIR_HEAD_NODE(ccmp->code_ctrl))->idx)
                           ->next)) != RT_F64) {
    res = FFI_CALL_TOS_0(bin);
  } else {
    _if.i = FFI_CALL_TOS_0(bin);
    res = _if.f;
  }
  SetWriteNP(old);
  CodeCtrlPop(ccmp);
  ccmp->cur_fun = fun; // Restore
  return res;
}

double PrsF64(CCmpCtrl *ccmp) {
  double res;
  int64_t (*bin)(void);
  union {
    int64_t i;
    double f;
  } _if;
  CIRNode *ret;
  CHashFun *fun = ccmp->cur_fun;
  ccmp->cur_fun = NULL;
  CodeCtrlPush(ccmp);
  ParseExpr(ccmp, PEF_NO_COMMA);
  ret = CirNewTail(ccmp->code_ctrl);
  ret->op = IC_RET;
  CirInsTail(ccmp->code_ctrl, ret);
  {
    int64_t ci = 0;
    double cf = 0;
    bool isf = false;
    if (PrsTryConstEval(ccmp, &ci, &cf, &isf)) {
      CodeCtrlPop(ccmp);
      ccmp->cur_fun = fun;
      return isf ? cf : (double)ci;
    }
  }
  bin = (int64_t (*)(void))Compile(ccmp, NULL, NULL, ccmp->final_hc);
  int old = SetWriteNP(1);
  if (AssignRawTypeToNode(
          ccmp, CIR_AT(ccmp->code_ctrl->ir,
                       CIR_AT(ccmp->code_ctrl->ir, (CIR_HEAD_NODE(ccmp->code_ctrl))->idx)
                           ->next)) != RT_F64) {
    res = FFI_CALL_TOS_0(bin);
  } else {
    _if.i = FFI_CALL_TOS_0(bin);
    res = _if.f;
  }
  SetWriteNP(old);
  CodeCtrlPop(ccmp);
  ccmp->cur_fun = fun;
  return res;
}

int64_t PrsArrayDim(CCmpCtrl *ccmp, CArrayDim *to) {
  int64_t dim;
  // CDimArray.next!=NULL if array
  to->total_cnt = 1;
  to->next = NULL;
  if (ccmp->lex->cur_tok == '[') {
    Lex(ccmp->lex);
    dim = PrsI64(ccmp);
    if (ccmp->lex->cur_tok != ']') {
      ParseErr(ccmp, "Expected a ']'.");
      return 0;
    } else
      Lex(ccmp->lex);
    to->next = A_CALLOC(sizeof(CArrayDim), NULL);
    to->next->total_cnt = 1;
    to->next->cnt = dim;
    to->total_cnt *= dim;
    if (PrsArrayDim(ccmp, to->next))
      to->total_cnt *= to->next->total_cnt;
    return 1;
  }
  return 0;
}

// Be sure to assign members
static void MemberAdd(CCmpCtrl *ccmp, CMemberLst *lst, CHashClass *cls) {
  CMemberLst **ptr = &cls->members_lst;
  CMemberLst *last = cls->members_lst;
  while (*ptr) {
    last = *ptr;
    ptr = &ptr[0]->next;
  }
  *ptr = lst;
  lst->last = last;
  cls->member_cnt++;
}
int64_t PrsFunArgs(CCmpCtrl *ccmp, CHashFun *fun) {
  CMemberLst *bungis;
  CHashClass *cls;
  if (ccmp->lex->cur_tok != '(') {
    ParseErr(ccmp, "Expected a '('.");
    return 0;
  } else
    Lex(ccmp->lex);
  while (ccmp->lex->cur_tok != ')') {
#if AIWN_ARCH_E2K
    CheckE2kKeyword(ccmp);
#endif
    if (ccmp->lex->cur_tok == TK_NAME) {
      if (!(cls = (CHashClass *)HashFind(ccmp->lex->string, Fs->hash_table,
                                         HTT_CLASS, 1))) {
        ParseErr(ccmp, "Expected a type name.");
        return 0;
      }
      Lex(ccmp->lex);
      PrsDecl(ccmp, cls, &fun->base, NULL, PRSF_FUN_ARGS, NULL);
      fun->argc++;
      if (ccmp->lex->cur_tok == ',') {
        Lex(ccmp->lex);
        continue;
      } else if (ccmp->lex->cur_tok == ')') {
        break;
      } else
        goto func_err;
    } else if (ccmp->lex->cur_tok == TK_DOT_DOT_DOT) {
      fun->base.flags |= CLSF_VARGS;
      bungis = A_CALLOC(sizeof(CMemberLst), NULL);
      bungis->dim.total_cnt = 1;
      bungis->reg = REG_MAYBE;
      bungis->member_class =
          (CHashClass *)HashFind("I64i", Fs->hash_table, HTT_CLASS, 1);
      assert(bungis->member_class);
      bungis->str = A_STRDUP("argc", NULL);
      MemberAdd(ccmp, bungis, &fun->base);
      bungis = A_CALLOC(sizeof(CMemberLst), NULL);
      bungis->reg = REG_MAYBE;
      bungis->member_class =
          (CHashClass *)HashFind("I64i", Fs->hash_table, HTT_CLASS, 1);
      assert(bungis->member_class);
      bungis->member_class++;
      bungis->str = A_STRDUP("argv", NULL);
      MemberAdd(ccmp, bungis, &fun->base);
      bungis->dim.total_cnt = 1;
      Lex(ccmp->lex);
      fun->argc += 2;
      if (ccmp->lex->cur_tok == ')') {
        break;
      }
      goto func_err;
    } else {
    func_err:
      ParseErr(ccmp, "Expected ')'.");
      return 0;
    }
  }
  Lex(ccmp->lex);
  return 1;
}
CHashClass *PrsType(CCmpCtrl *ccmp, CHashClass *base, char **name,
                    CHashFun **fun, CArrayDim *dim) {
  int64_t star_cnt = 0, star_cnt2 = 0;
  int64_t is_func_ptr = 0;
  if (name)
    *name = NULL;
  if (fun)
    *fun = NULL;
  if (dim) {
    memset(dim, 0, sizeof(CArrayDim));
    dim->total_cnt = 1;
  }
  while (ccmp->lex->cur_tok == '*')
    Lex(ccmp->lex), star_cnt++;
  if (star_cnt >= STAR_CNT)
    ParseErr(ccmp, "Too many pointer stars!");
  is_func_ptr = ccmp->lex->cur_tok == '(';
  if (is_func_ptr) {
    Lex(ccmp->lex);
    star_cnt2 = 0;
    while (ccmp->lex->cur_tok == '*')
      Lex(ccmp->lex), star_cnt2++;
    if (star_cnt2 >= STAR_CNT)
      ParseErr(ccmp, "Too many pointer stars!");
  }
  if (ccmp->lex->cur_tok == TK_NAME) {
    if (name)
      *name = A_STRDUP(ccmp->lex->string, NULL);
    Lex(ccmp->lex);
  }
  PrsArrayDim(ccmp, dim);
  if (is_func_ptr) {
    if (ccmp->lex->cur_tok != ')') {
      ParseErr(ccmp, "Expected a ')'!");
    } else
      Lex(ccmp->lex);
    assert(fun);
    fun[0] = A_CALLOC(sizeof(CHashFun), NULL);
    fun[0]->base.flags |= CLSF_FUNPTR;
    fun[0]->return_class = base + star_cnt;
    fun[0]->base.raw_type = RT_FUNC;
    fun[0]->base.sz = sizeof(void *);
    fun[0]->base.ptr_star_cnt = star_cnt2;
    PrsFunArgs(ccmp, *fun);
    return &(*fun)->base;
  }
  return base + star_cnt;
}
//
// Array declarations within functions are not permited in TempleOS,so we just
// write into the
//  array's data directy
//
char *PrsArray(CCmpCtrl *ccmp, CHashClass *base, CArrayDim *dim,
               char *write_to) {
  CMemberLst *cur_mem;
  int64_t i, cap, ptr_width = base->sz;
  char *string;
  if (dim)
    if (dim->next)
      ptr_width *= dim->next->total_cnt;
  if (ccmp->lex->cur_tok != '{') {
    if (dim) {
      if (base->raw_type == RT_U8i && ccmp->lex->cur_tok == TK_STR) {
        cap = dim->cnt;
        string = PrsString(ccmp, &i);
        if (i > cap) {
          ParseWarn(ccmp, "String excedes array dim.");
          memcpy(write_to, string, (size_t)cap);
        } else {
          memcpy(write_to, string, (size_t)i);
        }
        i = cap;
        A_FREE(string);
        return write_to + i;
      }
      ParseErr(ccmp, "Expected a value for array.");
    }
    if (base->raw_type == RT_F64) {
      double d = PrsF64(ccmp);
      memcpy(write_to, &d, sizeof(d));
    } else if (base->raw_type == RT_F32) {
      float f = (float)PrsF64(ccmp);
      memcpy(write_to, &f, sizeof(f));
    } else {
      i = PrsI64(ccmp);
      switch (ptr_width) {
      case 1: {
        int8_t v = (int8_t)i;
        memcpy(write_to, &v, sizeof(v));
        break;
      }
      case 2: {
        int16_t v = (int16_t)i;
        memcpy(write_to, &v, sizeof(v));
        break;
      }
      case 4: {
        int32_t v = (int32_t)i;
        memcpy(write_to, &v, sizeof(v));
        break;
      }
      case 8: {
        int64_t v = i;
        memcpy(write_to, &v, sizeof(v));
        break;
      }
      }
    }
    return write_to + ptr_width;
  } else
    Lex(ccmp->lex);
  if (dim) {
    cap = dim->cnt;
    for (i = 0; i != cap; i++) {
      write_to = PrsArray(ccmp, base, dim->next, write_to);
      if (ccmp->lex->cur_tok != ',') {
        if (i + 1 == cap) {
          // I64 arr[3]={1,2,3,};
          // All is good,not expecting other item
        } else
          ParseErr(ccmp, "Expected another array element.");
      } else
        Lex(ccmp->lex);
    }
  } else {
    for (cur_mem = base->members_lst; cur_mem; cur_mem = cur_mem->next) {
      PrsArray(ccmp, cur_mem->member_class, cur_mem->dim.next,
               write_to + cur_mem->off);
      if (ccmp->lex->cur_tok != ',') {
        if (!cur_mem->next) {
          // class {I64 a,b,c;}={1,2,3,};
          // All is good,not expecting other item
        } else
          ParseErr(ccmp, "Expected another member element.");
      } else
        Lex(ccmp->lex);
    }
    write_to += base->sz;
  }
  if (ccmp->lex->cur_tok != '}')
    ParseErr(ccmp, "Expected a '}'.");
  Lex(ccmp->lex);
  return write_to;
}
int64_t PrsDecl(CCmpCtrl *ccmp, CHashClass *base, CHashClass *add_to,
                int64_t *is_func_decl, int64_t flags, char *import_name) {
  if (is_func_decl)
    *is_func_decl = 0;
  int64_t reg = REG_MAYBE, is_fun = 0, used = 0, tmpi;
  CArrayDim dim;
  CHashClass *cls;
  CMemberLst *lst;
  CHashFun *fun, *extern_fun;
  CHashGlblVar *glbl_var, *import_var, *extern_glbl;
  CIRNode *rpn;
  char *name;
  double tmpf;
  if (!(flags & PRSF_CLASS)) {
#if AIWN_ARCH_E2K
    CheckE2kKeyword(ccmp);
#else
    if (PrsKw(ccmp, TK_KW_NOREG))
      reg = REG_NONE;
    else if (PrsKw(ccmp, TK_KW_REG)) {
      reg = REG_ALLOC;
      if (ccmp->lex->cur_tok == TK_I64) {
        reg = ccmp->lex->integer;
        Lex(ccmp->lex);
      }
    }
#endif
  }
  cls = PrsType(ccmp, base, &name, &fun, &dim);
#if defined(AIWN_EXPERIMENTAL_SEED_PRIVATE_F32)
  SeedScalarBinding *private_binding=NULL;
  const int private_unit_top=seed_scalar_unit(ccmp) && !ccmp->cur_fun;
  if (private_unit_top && name)
    for (unsigned i=0;i<seed_scalar.count;++i)
      if (!strcmp(name,seed_scalar.bindings[i].decl->base.base.str))
        ParseErr(ccmp,"Private seed %s declaration cannot be redeclared.",seed_scalar_name());
  int private_scalar=private_unit_top && seed_scalar.count<SEED_SCALAR_LIMIT &&
      flags==PRSF_STATIC && name && cls->raw_type==seed_scalar.raw &&
      !cls->ptr_star_cnt && !fun && !dim.next && ccmp->lex->cur_tok=='(' &&
      !HashFind(name,Fs->hash_table,HTT_FUN|HTT_GLBL_VAR,1);
  int private_scalar_arg=AiwnSeedScalarBody(ccmp)!=RT_UNDEF && flags==PRSF_FUN_ARGS && name &&
      cls->raw_type==seed_scalar.raw && !cls->ptr_star_cnt && !fun && !dim.next;
#endif

#if defined(AIWN_NATIVE_HOLYC_F32)
  /* F32 is a first-class four-byte scalar: it uses ordinary HolyC storage,
   * declaration and calling-convention rules. It is transported at call
   * boundaries as a same-width signed integer carrier, never as an F64. */
  if ((cls - cls->ptr_star_cnt)->raw_type == RT_F32)
    reg = REG_NONE;
#endif
#if defined(AIWN_HAVE_HOLYC_POSIT)
  #if defined(AIWN_EXPERIMENTAL_SEED_PRIVATE_F32)
  if ((base->raw_type == RT_P32 || base->raw_type == RT_P64) &&
      (private_scalar || private_scalar_arg)) {
    if (reg!=REG_MAYBE && reg!=REG_NONE)
      ParseErr(ccmp,"Private seed %s cannot use an explicit register.",seed_scalar_name());
    reg=REG_NONE;
  } else
#endif
  if ((base->raw_type == RT_P32 || base->raw_type == RT_P64) &&
      (!add_to || dim.next || cls->ptr_star_cnt || fun ||
       (flags & (PRSF_FUN_ARGS | PRSF_STATIC | PRSF_CLASS)) ||
       (ccmp->flags & CCF_AOT_COMPILE))) {
    ParseErr(ccmp, "Posit declarations require local native-JIT storage.");
    return 0;
  }
#endif
  lst = A_CALLOC(sizeof(CMemberLst), NULL);
  lst->reg = reg;
  if (name)
    lst->str = name;
  lst->member_class = cls;
  lst->dim = dim;
  lst->member_class->use_cnt++;
  lst->fun_ptr = fun;
  if (ccmp->lex->cur_tok == '(') {
    if (ccmp->cur_fun) {
      ParseErr(ccmp, "No nested functions!!!");
      return 0;
    }
    *(fun = ccmp->cur_fun = A_CALLOC(sizeof(CHashFun), NULL)) =
        (CHashFun){.base =
                       {
                           .base =
                               {
                                   .str = A_STRDUP(name, NULL),
                                   .type = HTT_FUN,
                               },
                           .raw_type = RT_FUNC,
                       },
                   .fun_ptr = DoNothing,
                   .return_class = cls};
    HashAdd(&fun->base.base, Fs->hash_table);
    if (flags & (PRSF_EXTERN | PRSF__EXTERN)) {
      fun->base.base.type |= HTF_EXTERN;
    } else if (flags & (PRSF_IMPORT | PRSF__IMPORT)) {
      fun->base.base.type |= HTF_IMPORT;
    }
    if (flags & (PRSF__EXTERN | PRSF__IMPORT)) {
      fun->import_name = A_STRDUP(import_name, NULL);
    }
    is_fun = 1;
#if defined(AIWN_EXPERIMENTAL_SEED_PRIVATE_F32)
    if (private_scalar) {
      private_binding=&seed_scalar.bindings[seed_scalar.count++];
      *private_binding=(SeedScalarBinding){.decl=fun};
    }
#endif
    PrsFunArgs(ccmp, fun);
#if defined(AIWN_EXPERIMENTAL_SEED_PRIVATE_F32)
    if (private_scalar && !seed_scalar_signature(fun))
      ParseErr(ccmp,"Private seed %s requires one to three %s parameters.",seed_scalar_name(),seed_scalar_name());
#endif
  }
  if (is_fun) {
    if (fun->base.base.type & (HTF_EXTERN | HTF_IMPORT)) {
      if (ccmp->lex->cur_tok == '{') {
        ParseErr(ccmp, "Function body on a extern/import.");
        return 0;
      }
      if (fun->base.base.str) {
        CHashExport *exp = (CHashExport *)HashFind(
            fun->base.base.str, Fs->hash_table, HTT_EXPORT_SYS_SYM, 1);
        if (exp && exp->oval) {
          if (fun->argc != exp->cimport_arity)
            abort();
          fun->base.base.type &= ~HTF_EXTERN;
          fun->orig_fun_ptr = exp->oval;
          fun->fun_ptr = exp->val;
          fun->base.flags |= exp->cimport_naked
                                 ? (CLSF_CIMPORT | CLSF_CIMPORT_NAKED)
                                 : CLSF_CIMPORT;
#if AIWN_ARCH_E2K
          fun->ffi_text_bytes = exp->ffi_text_bytes;
#endif
          SysSymImportsResolve(fun->base.base.str, 0);
        }
      }
      if (is_func_decl)
        *is_func_decl = 1;
      ccmp->cur_fun = NULL;
      goto ret;
    } else {
      // TempleOS doesn't allow C style forward declarations and will fill a
      // function Will an "empty" body,AIWN will force function bodies during
      // the Bootstraping phase
      if (ccmp->lex->cur_tok != '{') {
        ParseErr(ccmp, "Expected a function body.");
        return 0;
      }
    }
    CodeCtrlPush(ccmp);
    ccmp->fun_last_exp = NULL;
    ccmp->has_return = 0;
#if defined(AIWN_EXPERIMENTAL_SEED_PRIVATE_F32)
    if (private_scalar) {
      Lex(ccmp->lex); /* opening brace: exactly one explicit return */
      if (!PrsReturn(ccmp) || ccmp->lex->cur_tok!='}')
        ParseErr(ccmp,"Private seed %s requires one explicit return statement.",seed_scalar_name());
      Lex(ccmp->lex);
    } else
#endif
    PrsScope(ccmp);
    // TempleOS leaves the value of the last expression statement in
    // RAX even for U0 functions.  The backend zeroes RAX on a fallthrough
    // and DCEs an unused expression, so make that value an explicit return.
    if (ccmp->fun_last_exp && !ccmp->has_return
#if defined(AIWN_NATIVE_HOLYC_F32)
        && AssignRawTypeToNode(ccmp, ccmp->fun_last_exp) != RT_F32
#endif
    ) {
      CIRNode *ret = CirNewTail(ccmp->code_ctrl);
      ret->op = IC_RET;
      CirInsTail(ccmp->code_ctrl, ret);
    }
    //
    // Here's the deal. The function will stay "extern" so if it call's
    // itself a CMT_RELOC_U64 will be made and the function address will be
    // filled in later
    //
    ccmp->cur_fun->base.base.type |= HTF_EXTERN;
    ccmp->cur_fun->fun_ptr = Compile(ccmp, NULL, NULL, ccmp->final_hc);
    if (!ccmp->cur_fun->fun_ptr && CL_HolyCAggregateAbi(NULL))
      ParseErr(ccmp, "Compilation failed in HolyC SysV aggregate mode");
#if defined(AIWN_NATIVE_HOLYC_F32)
    if (!ccmp->cur_fun->fun_ptr) {
      CIRNode *head = CIR_HEAD_NODE(ccmp->code_ctrl);
      for (CIRNode *q = CIR_AT(ccmp->code_ctrl->ir, head->next); q != head;
           q = CIR_AT(ccmp->code_ctrl->ir, q->next))
        if (q->raw == RT_F32) ParseErr(ccmp, "F32 compilation failed");
    }
#endif
    ccmp->cur_fun->base.base.type &= ~HTF_EXTERN;
#if defined(AIWN_EXPERIMENTAL_SEED_PRIVATE_F32)
    if (private_binding) {
      if (!fun->fun_ptr) ParseErr(ccmp,"Private seed %s lowering failed.",seed_scalar_name());
      private_binding->entry=fun->fun_ptr;
      /* Private entries are never offered to the ordinary import resolver. */
    } else
#endif
    {
      if ((extern_fun = (CHashFun *)HashFind(name, Fs->hash_table, HTT_FUN,
                                             2)) != NULL) { // Pick 2nd EXTERN(?) function
        extern_fun->fun_ptr = ccmp->cur_fun->fun_ptr;
      }
      if (ccmp->cur_fun->base.base.str)
        SysSymImportsResolve(ccmp->cur_fun->base.base.str, 0);
    }
    CodeCtrlPop(ccmp);
    ccmp->cur_fun = NULL;
    if (is_func_decl)
      *is_func_decl = 1;
    goto ret;
  }
  if (add_to) {
    if (flags & PRSF_STATIC)
      lst->flags |= MLF_STATIC;
    MemberAdd(ccmp, lst, add_to);
    HcScopeDeclared(lst, add_to);
    used = 1;
  }
  if (ccmp->lex->cur_tok == '=') {
    //
    // Here's the Donald Trump deal. I will handle global assigns later
    //
    if ((flags & PRSF_FUN_ARGS) || (flags & PRSF_STATIC)) {
      Lex(ccmp->lex);
      lst->flags |= MLF_DFT_AVAILABLE;
      if (!lst->dim.next) {
        switch (lst->member_class->raw_type) {
          break;
        case RT_U8i:
        case RT_I8i:
        case RT_U16i:
        case RT_I16i:
        case RT_U32i:
        case RT_I32i:
        case RT_U64i:
        case RT_I64i:
        case RT_PTR:
        case RT_FUNC: // func ptr
          tmpi = lst->dft_val = PrsI64(ccmp);
          if (flags & PRSF_STATIC) {
            lst->static_bytes = A_CALLOC(8, NULL);
            switch (lst->member_class->sz) {
            case 1: *(int8_t *)lst->static_bytes = (int8_t)tmpi; break;
            case 2: *(int16_t *)lst->static_bytes = (int16_t)tmpi; break;
            case 4: *(int32_t *)lst->static_bytes = (int32_t)tmpi; break;
            default: *(int64_t *)lst->static_bytes = tmpi; break;
            }
          }
          break;
        case RT_F64:
          tmpf = lst->dft_val_flt = PrsF64(ccmp);
          if (flags & PRSF_STATIC) {
            lst->static_bytes = A_CALLOC(lst->member_class->sz, NULL);
            *(double *)lst->static_bytes = tmpf;
          }
          break;
        case RT_F32: {
          float tmpf32 = (float)PrsF64(ccmp);
          lst->dft_val_flt = tmpf32;
          if (flags & PRSF_STATIC) {
            lst->static_bytes = A_CALLOC(lst->member_class->sz, NULL);
            memcpy(lst->static_bytes, &tmpf32, sizeof tmpf32);
          }
          break;
        }
        default:
          if (flags & PRSF_STATIC)
            goto static_array;
        }
      } else {
      static_array: // Also applies to classes
        lst->static_bytes =
            A_CALLOC(lst->dim.total_cnt * lst->member_class->sz, NULL);
        PrsArray(ccmp, lst->member_class, lst->dim.next, lst->static_bytes);
      }
    } else if (add_to) { // TODO is a local???
      Lex(ccmp->lex);
      CirSet(rpn = CirNew(ccmp->code_ctrl), (CIRNode){
                                 .op = IC_LOCAL,
                                 .local_mem = lst,
                             });
      CirInsTail(ccmp->code_ctrl, rpn);
      ParseExpr(ccmp, PEF_NO_COMMA);
      (rpn = CirNew(ccmp->code_ctrl))->op = IC_EQ;
      CirInsTail(ccmp->code_ctrl, rpn);
    }
  }
  if (!add_to && lst->str) {
    // Is a global?
    glbl_var = A_CALLOC(sizeof(CHashGlblVar), NULL);
    glbl_var->base.str = lst->str; // we "steal" this from lst;
    lst->str = NULL;
    glbl_var->base.type = HTT_GLBL_VAR;
    glbl_var->var_class = lst->member_class;
    glbl_var->dim = lst->dim;
    lst->dim.next = NULL; // We steal this
    glbl_var->fun_ptr = lst->fun_ptr;
    lst->fun_ptr = NULL; // We steal this
    // lst will be Free'd at ret
    if (!(flags & PRSF_EXTERN))
      glbl_var->data_addr =
          A_CALLOC(glbl_var->var_class->sz * glbl_var->dim.total_cnt, NULL);
    if (flags & PRSF_IMPORT) {
      glbl_var->base.type |= HTF_IMPORT;
      goto set_import_name;
    } else if (flags & PRSF__IMPORT) {
      glbl_var->base.type |= HTF_IMPORT;
    set_import_name:
      // Ensure the import exists
      if ((import_var = (CHashGlblVar *)HashFind(
               import_name, Fs->hash_table, HTT_FUN | HTT_GLBL_VAR, 1)) != NULL) {
      } else {
        ParseErr(ccmp, "Can't import;missing symbol '%s'.", import_name);
        return 0;
      }
      //
      if (glbl_var->base.type & HTT_GLBL_VAR) {
        glbl_var->import_name = A_STRDUP(import_name, NULL);
      } else if (glbl_var->base.type & HTT_FUN) {
        ((CHashFun *)glbl_var)->import_name = A_STRDUP(import_name, NULL);
      }
    } else if (flags & PRSF_EXTERN) {
      glbl_var->base.type |= HTF_EXTERN;
    } else if (flags & PRSF__EXTERN) {
      glbl_var->base.type |= HTF_EXTERN;
      if (glbl_var->base.type & HTT_GLBL_VAR) {
        glbl_var->import_name = A_STRDUP(import_name, NULL);
      } else if (glbl_var->base.type & HTT_FUN) {
        ((CHashFun *)glbl_var)->import_name = A_STRDUP(import_name, NULL);
      }
    }
    HashAdd(&glbl_var->base, Fs->hash_table);
    if (flags & PRSF_EXTERN) {
      CHashGlblVar *prev_glbl = (CHashGlblVar *)HashFind(
          glbl_var->base.str, Fs->hash_table, HTT_GLBL_VAR, 2);
      if (prev_glbl && prev_glbl->data_addr) {
        glbl_var->data_addr = prev_glbl->data_addr;
        glbl_var->base.type &= ~HTF_EXTERN;
      }
    } else {
      if ((extern_glbl = (CHashGlblVar *)HashFind(
               glbl_var->base.str, Fs->hash_table, HTT_GLBL_VAR, 2)) != NULL) { // Pick 2nd EXTERN(?) Var
        extern_glbl->data_addr = glbl_var->data_addr;
      }
    }
    if (!(flags & PRSF_EXTERN))
      SysSymImportsResolve(glbl_var->base.str, 0);
    if (ccmp->lex->cur_tok == '=') {
      Lex(ccmp->lex);
      if (ccmp->lex->cur_tok == '{') {
        PrsArray(ccmp, glbl_var->var_class, glbl_var->dim.next,
                 glbl_var->data_addr);
      } else {
        CirSet(rpn = CirNew(ccmp->code_ctrl), (CIRNode){
                                   .op = IC_GLOBAL,
                                   .global = glbl_var,
                               });
        CirInsTail(ccmp->code_ctrl, rpn);
        ParseExpr(ccmp, PEF_NO_COMMA);
        (rpn = CirNew(ccmp->code_ctrl))->op = IC_EQ;
        CirInsTail(ccmp->code_ctrl, rpn);
      }
    }
    goto ret;
  }
ret:
  if (!used)
    MemberLstDel(lst);
  return 1;
}

int64_t PrsWhile(CCmpCtrl *ccmp) { // YES
  CIRNode *ic;
  CCodeMisc *old_break_to, *break_to, *enter_label;
  if (PrsKw(ccmp, TK_KW_WHILE)) {
    old_break_to = ccmp->code_ctrl->break_to; // Restored
    break_to = ccmp->code_ctrl->break_to = CodeMiscNew(ccmp, CMT_LABEL);
    enter_label = CodeMiscNew(ccmp, CMT_LABEL);
    CirSet(ic = CirNew(ccmp->code_ctrl), (CIRNode){
                              .op = IC_LABEL,
                              .misc = enter_label,
                          });
    CirInsTail(ccmp->code_ctrl, ic);
    if (ccmp->lex->cur_tok != '(')
      ParseErr(ccmp, "Expected a '('.");
    Lex(ccmp->lex);
    if (!ParseExpr(ccmp, 0))
      ParseErr(ccmp, "Expected expression.");
    (ic = CirNew(ccmp->code_ctrl))->op = IC_LNOT;
    CirInsTail(ccmp->code_ctrl, ic);
    CirSet(ic = CirNew(ccmp->code_ctrl), (CIRNode){
                              .op = IC_GOTO_IF,
                              .misc = break_to,
                          });
    CirInsTail(ccmp->code_ctrl, ic);
    if (ccmp->lex->cur_tok != ')')
      ParseErr(ccmp, "Expected a ')'.");
    Lex(ccmp->lex);
    if (!PrsStmt(ccmp)) {
      ParseErr(ccmp, "Expected expression.");
    }
    CirSet(ic = CirNew(ccmp->code_ctrl), (CIRNode){
                              .op = IC_GOTO,
                              .misc = enter_label,
                          });
    CirInsTail(ccmp->code_ctrl, ic);
    CirSet(ic = CirNew(ccmp->code_ctrl), (CIRNode){
                              .op = IC_LABEL,
                              .misc = break_to,
                          });
    CirInsTail(ccmp->code_ctrl, ic);
    ccmp->code_ctrl->break_to = old_break_to;
    return 1;
  }
  return 0;
}

int64_t PrsDo(CCmpCtrl *ccmp) {
  CIRNode *ic;
  CCodeMisc *old_break_to, *enter_label;
  if (PrsKw(ccmp, TK_KW_DO)) {
    enter_label = CodeMiscNew(ccmp, CMT_LABEL);
    old_break_to = ccmp->code_ctrl->break_to; // Restored
    CirSet(ic = CirNew(ccmp->code_ctrl), (CIRNode){
                              .op = IC_LABEL,
                              .misc = enter_label,
                          });
    CirInsTail(ccmp->code_ctrl, ic);
    ccmp->code_ctrl->break_to = CodeMiscNew(ccmp, CMT_LABEL);
    PrsStmt(ccmp);
    if (!PrsKw(ccmp, TK_KW_WHILE))
      ParseErr(ccmp, "Expected a 'while'.");
    if (ccmp->lex->cur_tok != '(')
      ParseErr(ccmp, "Expected a '('.");
    Lex(ccmp->lex);
    if (!ParseExpr(ccmp, 0))
      ParseErr(ccmp, "Expected expression.");
    if (ccmp->lex->cur_tok != ')')
      ParseErr(ccmp, "Expected a ')'.");
    Lex(ccmp->lex);
    if (ccmp->lex->cur_tok != ';')
      ParseErr(ccmp, "Expected a ';'.");
    Lex(ccmp->lex);
    CirSet(ic = CirNew(ccmp->code_ctrl), (CIRNode){
                              .op = IC_GOTO_IF,
                              .misc = enter_label,
                          });
    CirInsTail(ccmp->code_ctrl, ic);
    CirSet(ic = CirNew(ccmp->code_ctrl), (CIRNode){
                              .op = IC_LABEL,
                              .misc = ccmp->code_ctrl->break_to,
                          });
    CirInsTail(ccmp->code_ctrl, ic);
    ccmp->code_ctrl->break_to = old_break_to;
    return 1;
  }
  return 0;
}

int64_t PrsFor(CCmpCtrl *ccmp) { // YES
  CIRNode *ic;
  CCodeMisc *break_to, *old_break_to, *enter_label;
  CCodeCtrl *cctrl = NULL;
  if (PrsKw(ccmp, TK_KW_FOR)) {
    old_break_to = ccmp->code_ctrl->break_to; //.Restored
    break_to = CodeMiscNew(ccmp, CMT_LABEL);
    ccmp->code_ctrl->break_to = break_to;
    if (ccmp->lex->cur_tok != '(')
      ParseErr(ccmp, "Expected a '('.");
    Lex(ccmp->lex);
    if (!ParseExpr(ccmp, 0)) {
      // Do nothing
    }
    if (ccmp->lex->cur_tok != ';')
      ParseErr(ccmp, "Expected a ';'.");
    Lex(ccmp->lex);
    enter_label = CodeMiscNew(ccmp, CMT_LABEL);
    CirSet(ic = CirNew(ccmp->code_ctrl), (CIRNode){
                              .op = IC_LABEL,
                              .misc = enter_label,
                          });
    CirInsTail(ccmp->code_ctrl, ic);
    if (!ParseExpr(ccmp, 0)) {
      ParseErr(ccmp, "Expected a condition.");
    }
    (ic = CirNew(ccmp->code_ctrl))->op = IC_LNOT;
    CirInsTail(ccmp->code_ctrl, ic);
    CirSet(ic = CirNew(ccmp->code_ctrl), (CIRNode){
                              .op = IC_GOTO_IF,
                              .misc = break_to,
                          });
    CirInsTail(ccmp->code_ctrl, ic);
    if (ccmp->lex->cur_tok != ';')
      ParseErr(ccmp, "Expected a ';'.");
    Lex(ccmp->lex);
    if (ccmp->lex->cur_tok != ')') {
      CodeCtrlPush(ccmp);
      ParseExpr(ccmp, 0);
      cctrl = CodeCtrlPopNoFree(ccmp);
    }
    if (ccmp->lex->cur_tok != ')')
      ParseErr(ccmp, "Expected a ')'.");
    Lex(ccmp->lex);
    PrsStmt(ccmp);
    if (cctrl) {
      CodeCtrlAppend(ccmp, cctrl);
      CodeCtrlDel(cctrl);
    }
    CirSet(ic = CirNew(ccmp->code_ctrl), (CIRNode){
                              .op = IC_GOTO,
                              .misc = enter_label,
                          });
    CirInsTail(ccmp->code_ctrl, ic);
    CirSet(ic = CirNew(ccmp->code_ctrl), (CIRNode){
                              .op = IC_LABEL,
                              .misc = break_to,
                          });
    CirInsTail(ccmp->code_ctrl, ic);
    ccmp->code_ctrl->break_to = old_break_to;
    return 1;
  }
  return 0;
}

int64_t PrsIf(CCmpCtrl *ccmp) {
  CIRNode *ic;
  CCodeMisc *misc, *misc2;
  if (PrsKw(ccmp, TK_KW_IF)) {
    if (ccmp->lex->cur_tok != '(')
      ParseErr(ccmp, "Expected a '('.");
    Lex(ccmp->lex);
    ParseExpr(ccmp, 0);
    (ic = CirNew(ccmp->code_ctrl))->op = IC_LNOT;
    CirInsTail(ccmp->code_ctrl, ic);
    (ic = CirNew(ccmp->code_ctrl))->op = IC_GOTO_IF;
    CirInsTail(ccmp->code_ctrl, ic);
    misc = CodeMiscNew(ccmp, CMT_LABEL);
    ic->misc = misc;
    if (ccmp->lex->cur_tok != ')')
      ParseErr(ccmp, "Expected a ')'.");
    Lex(ccmp->lex);
    PrsStmt(ccmp);
    if (PrsKw(ccmp, TK_KW_ELSE)) {
      misc2 = CodeMiscNew(ccmp, CMT_LABEL);
      CirSet(ic = CirNew(ccmp->code_ctrl), (CIRNode){
                                .op = IC_GOTO,
                                .misc = misc2,
                            });
      CirInsTail(ccmp->code_ctrl, ic);
      CirSet(ic = CirNew(ccmp->code_ctrl), (CIRNode){
                                .op = IC_LABEL,
                                .misc = misc,
                            });
      CirInsTail(ccmp->code_ctrl, ic);
      PrsStmt(ccmp);
      CirSet(ic = CirNew(ccmp->code_ctrl), (CIRNode){
                                .op = IC_LABEL,
                                .misc = misc2,
                            });
      CirInsTail(ccmp->code_ctrl, ic);
    } else {
      CirSet(ic = CirNew(ccmp->code_ctrl), (CIRNode){
                                .op = IC_LABEL,
                                .misc = misc,
                            });
      CirInsTail(ccmp->code_ctrl, ic);
    }
    return 1;
  }
  return 0;
}

#define BETWEEN(a, min, max)                                                   \
  ({                                                                           \
    __typeof__(a) _aiwn_bv = (a);                                              \
    (_aiwn_bv >= (min)) && (_aiwn_bv <= (max));                                \
  })
/* Per-thread cache of built-in primitive CHashClass pointers so
 * AssignRawTypeToNodeDepth avoids repeated HashFind("I64i"/"F64"/...)
 * probes on every CIR expression node. Keyed by Fs->hash_table. */
typedef struct {
  CHashTable *ht;
  CHashClass *i64i, *u64i, *f64, *u8i;
} PrsPrimCache;
static _Thread_local PrsPrimCache prs_prim_cache;

static inline PrsPrimCache *PrsGetPrimCache(void) {
  CHashTable *ht = Fs->hash_table;
  if (__builtin_expect(prs_prim_cache.ht != ht || !prs_prim_cache.i64i, 0)) {
    prs_prim_cache.ht = ht;
    prs_prim_cache.i64i = (CHashClass *)HashFind("I64i", ht, HTT_CLASS, 1);
    prs_prim_cache.u64i = (CHashClass *)HashFind("U64i", ht, HTT_CLASS, 1);
    prs_prim_cache.f64  = (CHashClass *)HashFind("F64",  ht, HTT_CLASS, 1);
    prs_prim_cache.u8i  = (CHashClass *)HashFind("U8i",  ht, HTT_CLASS, 1);
  }
  return &prs_prim_cache;
}

/* Raw tags are wire IDs, not a rank for F32/F64 promotion. */
static int64_t ArithRawType(int op, int64_t a, int64_t b) {
  if ((a == RT_F32 && b == RT_F64) || (b == RT_F32 && a == RT_F64))
    if (op == IC_ADD || op == IC_SUB || op == IC_MUL || op == IC_DIV || op == IC_MOD)
      return RT_F64;
  return a > b ? a : b;
}

static int64_t AssignRawTypeToNodeDepth(CCmpCtrl *ccmp, CIRNode *rpn,
                                        int depth) {
  int64_t a, b, arg;
  CMemberLst *mlst;
  CHashFun *fun;
  char *name;
  CIRNode *orig_rpn = rpn;
  if (!rpn || rpn == CIR_HEAD_NODE(ccmp->code_ctrl))
    ParseErr(ccmp, "Malformed expression.");
  if (depth > 256)
    ParseErr(ccmp, "Expression too deeply nested.");
  if (rpn->raw)
    return rpn->raw;
  PrsPrimCache *pc = PrsGetPrimCache();
#define AssignRawTypeToNode(c, r) AssignRawTypeToNodeDepth((c), (r), depth + 1)
  switch (rpn->op) {
  case IC_SQRT:
    AssignRawTypeToNode(ccmp, ICArgN(ccmp->code_ctrl, rpn, 0));
    CIR_SetClass(rpn, pc->f64);
    return rpn->raw = RT_F64;
    break;
  case IC_MAX_I64:
  case IC_MIN_I64:
    AssignRawTypeToNode(ccmp, ICArgN(ccmp->code_ctrl, rpn, 0));
    AssignRawTypeToNode(ccmp, ICArgN(ccmp->code_ctrl, rpn, 1));
    CIR_SetClass(rpn, pc->i64i);
    return rpn->raw = RT_I64i;
    break;
  case IC_MIN_U64:
  case IC_MAX_U64:
    AssignRawTypeToNode(ccmp, ICArgN(ccmp->code_ctrl, rpn, 0));
    AssignRawTypeToNode(ccmp, ICArgN(ccmp->code_ctrl, rpn, 1));
    CIR_SetClass(rpn, pc->u64i);
    return rpn->raw = RT_U64i;
    break;
  case IC_MIN_F64:
  case IC_MAX_F64:
    AssignRawTypeToNode(ccmp, ICArgN(ccmp->code_ctrl, rpn, 0));
    AssignRawTypeToNode(ccmp, ICArgN(ccmp->code_ctrl, rpn, 1));
    CIR_SetClass(rpn, pc->f64);
    return rpn->raw = RT_F64;
    break;
  case IC_FS:
  case IC_GS:
    CIR_SetClass(rpn, pc->i64i);
    return rpn->raw = RT_I64i;
    break;
  case IC_LOCK: // Lock means "lock *ptr++;",it operates on expressions as a
                // whole
    AssignRawTypeToNode(ccmp, ICArgN(ccmp->code_ctrl, rpn, 0));
    return rpn->raw = RT_U0; // dummy
    break;
  case IC_BT:
  case IC_BTR:
  case IC_BTS:
  case IC_BTC:
  case IC_LBTR:
  case IC_LBTS:
  case IC_LBTC:
    AssignRawTypeToNode(ccmp, ICArgN(ccmp->code_ctrl, rpn, 1));
    AssignRawTypeToNode(ccmp, ICArgN(ccmp->code_ctrl, rpn, 0));
    CIR_SetClass(rpn, pc->i64i);
    return rpn->raw = RT_I64i;
    break;
  case IC_SHORT_ADDR:
  case IC_RELOC:
    CIR_SetClass(rpn, pc->u8i + 1);
    return rpn->raw = RT_PTR;
    break;
  case __IC_VARGS:
    CIR_SetClass(rpn, pc->i64i);
    return rpn->raw = RT_I64i;
    break;
  case IC_TO_BOOL:
    AssignRawTypeToNode(
        ccmp, CIR_AT(ccmp->code_ctrl->ir, CIR_AT(ccmp->code_ctrl->ir, (rpn)->idx)->next));
  case IC_TO_I64:
    CIR_SetClass(rpn, pc->i64i);
    return rpn->raw = RT_I64i;
    break;
  case IC_TO_F64:
    CIR_SetClass(rpn, pc->f64);
    return rpn->raw = RT_F64;
    break;
  case IC_TO_F32:
    CIR_SetClass(rpn, (CHashClass *)HashFind("F32", Fs->hash_table, HTT_CLASS, 1));
    return rpn->raw = RT_F32;
    break;
  case IC_TYPECAST:
    return rpn->raw = CIR_ClassRaw(ccmp->code_ctrl, rpn);
    break;
  case __IC_CALL:
    rpn = CIR_AT(ccmp->code_ctrl->ir, CIR_AT(ccmp->code_ctrl->ir, (orig_rpn)->idx)->next);
    for (arg = 0; arg != orig_rpn->length + 1; arg++) {
      if (rpn->op != IC_NOP)
        AssignRawTypeToNode(ccmp, rpn);
      rpn = ICFwd(ccmp->code_ctrl, rpn);
    }
    orig_rpn->callee = (rpn)->idx;
    return orig_rpn->raw = (int32_t)(uintptr_t)CIR_Class(orig_rpn);
  case IC_CALL:
    rpn = CIR_AT(ccmp->code_ctrl->ir, CIR_AT(ccmp->code_ctrl->ir, (orig_rpn)->idx)->next);
    for (arg = 0; arg != orig_rpn->length; arg++) {
      if (rpn->op != IC_NOP)
        AssignRawTypeToNode(ccmp, rpn);
      rpn = ICFwd(ccmp->code_ctrl, rpn);
    }
    if (RT_PTR == AssignRawTypeToNode(ccmp, rpn)) {
      if (CIR_ClassStars(ccmp->code_ctrl, rpn) > 1)
        ParseErr(ccmp, "Can't call this pointer."); // TODO add type name
    }
    orig_rpn->callee = (rpn)->idx;
    fun = CIR_Fun(rpn);
    if (!fun)
      ParseErr(ccmp, "Invalid type to call."); // TODO add type name
#if defined(AIWN_EXPERIMENTAL_SEED_PRIVATE_F32)
    if (seed_scalar_find(fun)) {
      if (rpn->op!=IC_GLOBAL ||
          !AiwnSeedScalarEntry(ccmp,rpn->global,fun,seed_scalar.raw,orig_rpn->length))
        ParseErr(ccmp,"Private seed %s requires the proven direct declaration and exact arity.",seed_scalar_name());
      for (int i=0;i<orig_rpn->length;++i) {
        CIRNode *value=ICArgN(ccmp->code_ctrl,orig_rpn,i);
        if (value->op==IC_TYPECAST || value->op==IC_NOP || CIR_Dim(value) ||
            CIR_ClassStars(ccmp->code_ctrl,value) || value->raw!=seed_scalar.raw)
          ParseErr(ccmp,"Private seed %s requires an already-typed scalar %s argument.",seed_scalar_name(),seed_scalar_name());
      }
    }
#endif
    if (arg > fun->argc && !(fun->base.flags & CLSF_VARGS)) {
      ParseErr(ccmp, "Excess arguments for function");
    }
    mlst = fun->base.members_lst;
    rpn = CIR_AT(ccmp->code_ctrl->ir, CIR_AT(ccmp->code_ctrl->ir, (orig_rpn)->idx)->next);
    for (arg = 0; arg != orig_rpn->length; arg++) {
      if (arg >= fun->argc)
        break;
      rpn = ICArgN(ccmp->code_ctrl, orig_rpn, orig_rpn->length - arg - 1);
      if (rpn->op == IC_NOP)
        if (!(mlst->flags & MLF_DFT_AVAILABLE)) {
          ParseErr(ccmp, "No default value for argument %d.", arg);
        }
      mlst = mlst->next;
    }
    for (; arg < fun->argc; arg++) {
      if (fun->base.flags & CLSF_VARGS && arg >= fun->argc - 2)
        break;
      if (!(mlst->flags & MLF_DFT_AVAILABLE)) {
        ParseErr(ccmp, "No default value for argument %d.", arg);
      }
      mlst = mlst->next;
    }
    CIR_SetClass(orig_rpn, fun->return_class);
    CIR_SetDim(orig_rpn, NULL);
    orig_rpn->raw = CIR_ClassRaw(ccmp->code_ctrl, orig_rpn);
    break;
  case IC_COMMA:
    AssignRawTypeToNode(
        ccmp, CIR_AT(ccmp->code_ctrl->ir, CIR_AT(ccmp->code_ctrl->ir, (rpn)->idx)->next));
    AssignRawTypeToNode(
        ccmp,
        ICFwd(ccmp->code_ctrl, CIR_AT(ccmp->code_ctrl->ir, CIR_AT(ccmp->code_ctrl->ir, (rpn)->idx)->next)));
    CIR_SetClass(rpn,
                 CIR_Class(CIR_AT(ccmp->code_ctrl->ir,
                                  CIR_AT(ccmp->code_ctrl->ir, (rpn)->idx)->next)));
    CIR_SetDim(rpn, CIR_Dim(CIR_AT(ccmp->code_ctrl->ir,
                                   CIR_AT(ccmp->code_ctrl->ir, (rpn)->idx)->next)));
    CIR_SetFun(rpn, CIR_Fun(CIR_AT(ccmp->code_ctrl->ir,
                                   CIR_AT(ccmp->code_ctrl->ir, (rpn)->idx)->next)));
    return rpn->raw =
               CIR_AT(ccmp->code_ctrl->ir, CIR_AT(ccmp->code_ctrl->ir, (rpn)->idx)->next)
                   ->raw;
    break;
  case IC_GLOBAL:
    if (rpn->global->base.type & HTT_GLBL_VAR) {
      CIR_SetClass(rpn, rpn->global->var_class);
      CIR_SetDim(rpn, rpn->global->dim.next);
      CIR_SetFun(rpn, rpn->global->fun_ptr);
      return rpn->raw = CIR_ClassRaw(ccmp->code_ctrl, rpn);
    } else if (rpn->global->base.type & HTT_FUN) {
      fun = (CHashFun *)rpn->global;
      CIR_SetClass(rpn, &fun->base);
      CIR_SetDim(rpn, NULL);
      CIR_SetFun(rpn, fun);
      return RT_FUNC;
    }
    abort();
    break;
  case IC_LOCAL:
    CIR_SetClass(rpn, rpn->local_mem->member_class);
    CIR_SetDim(rpn, rpn->local_mem->dim.next);
    CIR_SetFun(rpn, rpn->local_mem->fun_ptr);
    return rpn->raw = CIR_ClassRaw(ccmp->code_ctrl, rpn);
    break;
  case IC_NEG:
  unop:
    AssignRawTypeToNode(
        ccmp, CIR_AT(ccmp->code_ctrl->ir, CIR_AT(ccmp->code_ctrl->ir, (rpn)->idx)->next));
    if (BETWEEN(
            CIR_AT(ccmp->code_ctrl->ir, CIR_AT(ccmp->code_ctrl->ir, (rpn)->idx)->next)->raw,
            RT_I8i, RT_U32i)) {
      // Promote to 64bit
      rpn->raw = RT_I64i;
    } else {
      rpn->raw =
          CIR_AT(ccmp->code_ctrl->ir, CIR_AT(ccmp->code_ctrl->ir, (rpn)->idx)->next)->raw;
      CIR_SetClass(rpn,
                   CIR_Class(CIR_AT(ccmp->code_ctrl->ir,
                                    CIR_AT(ccmp->code_ctrl->ir, (rpn)->idx)->next)));
      CIR_SetFun(rpn, CIR_Fun(CIR_AT(ccmp->code_ctrl->ir,
                                     CIR_AT(ccmp->code_ctrl->ir, (rpn)->idx)->next)));
      CIR_SetDim(rpn, NULL);
    }
    goto ret;
    break;
  case IC_POS:
    goto unop;
    break;
  case IC_NAME:
    abort();
    break;
  case IC_STR:
    rpn->raw = RT_PTR;
    goto ret;
    break;
  case IC_CHR:
    rpn->raw = RT_U64i;
    goto ret;
    break;
  case IC_POW: {
    CIRNode *pa1 =
        CIR_AT(ccmp->code_ctrl->ir, CIR_AT(ccmp->code_ctrl->ir, rpn->idx)->next);
    CIRNode *pa2 = ICFwd(ccmp->code_ctrl, pa1);
    int64_t pt1 = AssignRawTypeToNodeDepth(ccmp, pa1, depth + 1);
    int64_t pt2 = AssignRawTypeToNodeDepth(ccmp, pa2, depth + 1);
#if defined(AIWN_HAVE_HOLYC_POSIT)
    if (pt1 == RT_P32 && pt2 == RT_P32) {
      CIR_SetClass(rpn, (CHashClass *)HashFind("P32", Fs->hash_table, HTT_CLASS, 1));
      return rpn->raw = RT_P32;
    }
    if (pt1 == RT_P64 && pt2 == RT_P64) {
      CIR_SetClass(rpn, (CHashClass *)HashFind("P64", Fs->hash_table, HTT_CLASS, 1));
      return rpn->raw = RT_P64;
    }
#endif
    if ((pt1 == RT_F32 || pt2 == RT_F32) && pt1 != RT_F64 && pt2 != RT_F64) {
      CIR_SetClass(rpn, (CHashClass *)HashFind("F32", Fs->hash_table, HTT_CLASS, 1));
      return rpn->raw = RT_F32;
    }
    CIR_SetClass(rpn, pc->f64);
    return rpn->raw = RT_F64;
  }
    break;
  case IC_ADD:
    a = AssignRawTypeToNode(
        ccmp,
        ICFwd(ccmp->code_ctrl, CIR_AT(ccmp->code_ctrl->ir, CIR_AT(ccmp->code_ctrl->ir, (rpn)->idx)->next)));
    b = AssignRawTypeToNode(
        ccmp, CIR_AT(ccmp->code_ctrl->ir, CIR_AT(ccmp->code_ctrl->ir, (rpn)->idx)->next));
    if (a == RT_PTR || b == RT_PTR) {
      if (a == RT_PTR) {
        rpn->raw = RT_PTR;
        CIR_SetClass(
            rpn, CIR_Class(ICFwd(ccmp->code_ctrl, CIR_AT(
                     ccmp->code_ctrl->ir, CIR_AT(ccmp->code_ctrl->ir, (rpn)->idx)->next))));
        CIR_SetDim(
            rpn, CIR_Dim(ICFwd(ccmp->code_ctrl, CIR_AT(
                     ccmp->code_ctrl->ir, CIR_AT(ccmp->code_ctrl->ir, (rpn)->idx)->next))));
        CIR_SetFun(
            rpn, CIR_Fun(ICFwd(ccmp->code_ctrl, CIR_AT(
                     ccmp->code_ctrl->ir, CIR_AT(ccmp->code_ctrl->ir, (rpn)->idx)->next))));
      } else {
        rpn->raw = RT_PTR;
        CIR_SetClass(
            rpn, CIR_Class(CIR_AT(ccmp->code_ctrl->ir,
                                  CIR_AT(ccmp->code_ctrl->ir, (rpn)->idx)->next)));
        CIR_SetFun(rpn,
                   CIR_Fun(CIR_AT(ccmp->code_ctrl->ir,
                                  CIR_AT(ccmp->code_ctrl->ir, (rpn)->idx)->next)));
        CIR_SetDim(rpn,
                   CIR_Dim(CIR_AT(ccmp->code_ctrl->ir,
                                  CIR_AT(ccmp->code_ctrl->ir, (rpn)->idx)->next)));
      }
      return rpn->raw;
    } else if (BETWEEN(a, RT_I8i, RT_U32i) && BETWEEN(b, RT_I8i, RT_U32i)) {
      // Promote to I64i
      a = RT_I64i;
    }
    rpn->raw = ArithRawType(rpn->op,a,b);
    goto ret;
    break;
  case IC_EQ:
    goto abinop;
    break;
  case IC_SUB:
    a = AssignRawTypeToNode(
        ccmp,
        ICFwd(ccmp->code_ctrl, CIR_AT(ccmp->code_ctrl->ir, CIR_AT(ccmp->code_ctrl->ir, (rpn)->idx)->next)));
    b = AssignRawTypeToNode(
        ccmp, CIR_AT(ccmp->code_ctrl->ir, CIR_AT(ccmp->code_ctrl->ir, (rpn)->idx)->next));
    // PTR-idx
    if (a == RT_PTR) {
      rpn->raw = RT_PTR;
      CIR_SetClass(
          rpn, CIR_Class(ICFwd(ccmp->code_ctrl, CIR_AT(
                   ccmp->code_ctrl->ir, CIR_AT(ccmp->code_ctrl->ir, (rpn)->idx)->next))));
      CIR_SetDim(
          rpn, CIR_Dim(ICFwd(ccmp->code_ctrl, CIR_AT(ccmp->code_ctrl->ir,
                                    CIR_AT(ccmp->code_ctrl->ir, (rpn)->idx)->next))));
      CIR_SetFun(
          rpn, CIR_Fun(ICFwd(ccmp->code_ctrl, CIR_AT(ccmp->code_ctrl->ir,
                                    CIR_AT(ccmp->code_ctrl->ir, (rpn)->idx)->next))));
      return rpn->raw;
    } else if (BETWEEN(a, RT_I8i, RT_U32i) && BETWEEN(b, RT_I8i, RT_U32i)) {
      // Promote to I64i
      a = RT_I64i;
    }
    rpn->raw = ArithRawType(rpn->op,a,b);
    goto ret;
    break;
  case IC_DIV:
  binop:
    a = AssignRawTypeToNode(
        ccmp,
        ICFwd(ccmp->code_ctrl, CIR_AT(ccmp->code_ctrl->ir, CIR_AT(ccmp->code_ctrl->ir, (rpn)->idx)->next)));
    b = AssignRawTypeToNode(
        ccmp, CIR_AT(ccmp->code_ctrl->ir, CIR_AT(ccmp->code_ctrl->ir, (rpn)->idx)->next));
    if (BETWEEN(a, RT_I8i, RT_U32i) && BETWEEN(b, RT_I8i, RT_U32i)) {
      // Promote to I64i
      a = RT_I64i;
    }
    rpn->raw = ArithRawType(rpn->op,a,b);
    goto ret;
    break;
  case IC_MUL:
    goto binop;
    break;
  case IC_DEREF: {
    CIRNode *operand =
        CIR_AT(ccmp->code_ctrl->ir, CIR_AT(ccmp->code_ctrl->ir, (rpn)->idx)->next);
    AssignRawTypeToNode(ccmp, operand);
#if defined(AIWN_EXPERIMENTAL_SEED_PRIVATE_F32)
    if (seed_scalar_find(CIR_Fun(operand)) ||
        (operand->op==IC_GLOBAL && seed_scalar_find(operand->global)))
      ParseErr(ccmp,"Cannot take the address of a private seed %s function.",seed_scalar_name());
#endif
    CHashClass *cls = CIR_Class(operand);
    /* Untyped/empty operands (e.g., IC_NOP from malformed syntax) lack a
     * CHashClass; reject before reading ptr_star_cnt or stepping cls - 1. */
    if (!cls || !cls->ptr_star_cnt) {
      ParseErr(ccmp, "Can't derefernce a non-pointer/array.");
      return 0;
    }
    CIR_SetDim(rpn, CIR_Dim(operand));
    CIR_SetFun(rpn, CIR_Fun(operand));
    if (!CIR_Dim(rpn))
      goto no_dim;
    if (!CIR_Dim(rpn)->next) {
    no_dim:
      CIR_SetClass(rpn, cls - 1);
    } else {
      CIR_SetDim(rpn, CIR_Dim(rpn)->next);
    }
    rpn->raw = CIR_ClassRaw(ccmp->code_ctrl, rpn);
    return rpn->raw;
  } break;
  case IC_AND:
    goto binop;
    break;
  case IC_SQR:
    AssignRawTypeToNode(
        ccmp, CIR_AT(ccmp->code_ctrl->ir, CIR_AT(ccmp->code_ctrl->ir, (rpn)->idx)->next));
    CIR_SetClass(rpn, pc->f64);
    return rpn->raw = CIR_ClassRaw(ccmp->code_ctrl, rpn);
    break;
  case IC_DOT: {
    CIRNode *operand =
        CIR_AT(ccmp->code_ctrl->ir, CIR_AT(ccmp->code_ctrl->ir, (rpn)->idx)->next);
    AssignRawTypeToNode(ccmp, operand);
    CHashClass *cls = CIR_Class(operand);
    if (!cls || cls->ptr_star_cnt || CIR_Dim(operand)) {
      ParseErr(ccmp, "Must not be a pointer to use a '.' operator.");
      return 0;
    }
    CIR_SetClass(rpn, rpn->local_mem->member_class);
    CIR_SetDim(rpn, rpn->local_mem->dim.next);
    CIR_SetFun(rpn, rpn->local_mem->fun_ptr);
    return rpn->raw = CIR_ClassRaw(ccmp->code_ctrl, rpn);
  } break;
  case IC_ADDR_OF: {
    CIRNode *operand =
        CIR_AT(ccmp->code_ctrl->ir, CIR_AT(ccmp->code_ctrl->ir, (rpn)->idx)->next);
    AssignRawTypeToNode(ccmp, operand);
    CHashClass *cls = CIR_Class(operand);
    /* Malformed/empty operands (e.g., an IC_NOP left by a stray ';') carry no
     * CHashClass; bail out instead of dereferencing or offsetting NULL. */
    if (!cls) {
      ParseErr(ccmp, "Can't take address of untyped expression.");
      return 0;
    }
    if (cls->ptr_star_cnt >= STAR_CNT) {
      ParseErr(ccmp, "Too many pointer stars.");
      return 0;
    }
    if (CIR_Dim(operand)) {
      CIR_SetClass(rpn, cls);
      CIR_SetDim(rpn, CIR_Dim(operand));
    } else {
      CIR_SetClass(rpn, cls);
      if (CIR_ClassRaw(ccmp->code_ctrl, rpn) == RT_FUNC)
        CIR_SetClass(rpn, pc->u8i);
      if (CIR_Class(rpn))
        CIR_SetClass(rpn, CIR_Class(rpn) + 1);
    }
    CIR_SetFun(rpn, CIR_Fun(operand));
    return rpn->raw = RT_PTR;
  } break;
  // Binary arithmetic/logical ops share binop's two-operand promotion.
  case IC_XOR:
  case IC_MOD:
  case IC_OR:
  case IC_LSH:
  case IC_RSH:
    goto binop;
    break;
  // Comparisons and logical-not always yield I64i.
  case IC_LT:
  case IC_GT:
  case IC_LNOT:
    rpn->raw = RT_I64i;
    goto ret;
    break;
  // Unary bit-not and pre/post inc/dec share unop's operand walk.
  case IC_BNOT:
  case IC_POST_INC:
  case IC_POST_DEC:
  case IC_PRE_INC:
  case IC_PRE_DEC:
    goto unop;
    break;
  case IC_AND_AND:
  cmp:
    rpn->raw = RT_I64i;
    goto ret;
    break;
  case IC_OR_OR:
  case IC_XOR_XOR:
  case IC_EQ_EQ:
  case IC_NE:
  case IC_LE:
  case IC_GE:
    goto cmp;
    break;
  case IC_ADD_EQ:
  abinop:
    AssignRawTypeToNode(
        ccmp, CIR_AT(ccmp->code_ctrl->ir, CIR_AT(ccmp->code_ctrl->ir, (rpn)->idx)->next));
    AssignRawTypeToNode(
        ccmp,
        ICFwd(ccmp->code_ctrl, CIR_AT(ccmp->code_ctrl->ir, CIR_AT(ccmp->code_ctrl->ir, (rpn)->idx)->next)));
    CIR_SetClass(
        rpn, CIR_Class(ICFwd(ccmp->code_ctrl, CIR_AT(ccmp->code_ctrl->ir,
                                    CIR_AT(ccmp->code_ctrl->ir, (rpn)->idx)->next))));
    CIR_SetFun(rpn,
               CIR_Fun(ICFwd(ccmp->code_ctrl, CIR_AT(ccmp->code_ctrl->ir,
                                    CIR_AT(ccmp->code_ctrl->ir, (rpn)->idx)->next))));
    CIR_SetDim(rpn,
               CIR_Dim(ICFwd(ccmp->code_ctrl, CIR_AT(ccmp->code_ctrl->ir,
                                    CIR_AT(ccmp->code_ctrl->ir, (rpn)->idx)->next))));
    rpn->raw = CIR_ClassRaw(ccmp->code_ctrl, rpn);
    return rpn->raw;
    break;
  // Compound assignments share abinop's operand/class walk.
  case IC_SUB_EQ:
  case IC_MUL_EQ:
  case IC_DIV_EQ:
  case IC_LSH_EQ:
  case IC_RSH_EQ:
  case IC_AND_EQ:
  case IC_OR_EQ:
  case IC_XOR_EQ:
    goto abinop;
    break;
  case IC_ARROW:
    AssignRawTypeToNode(
        ccmp, CIR_AT(ccmp->code_ctrl->ir, CIR_AT(ccmp->code_ctrl->ir, (rpn)->idx)->next));
    CIR_SetClass(rpn, rpn->local_mem->member_class);
    CIR_SetFun(rpn, rpn->local_mem->fun_ptr);
    CIR_SetDim(rpn, rpn->local_mem->dim.next);
    rpn->raw = CIR_ClassRaw(ccmp->code_ctrl, rpn);
    return rpn->raw;
    break;
  case IC_MOD_EQ:
    goto abinop;
    break;
  case IC_I64:
    rpn->raw = RT_I64i;
    goto ret;
    break;
  case IC_F64:
    rpn->raw = RT_F64;
    goto ret;
    break;
  case IC_ARRAY_ACC: {
    CIRNode *idx_node =
        CIR_AT(ccmp->code_ctrl->ir, CIR_AT(ccmp->code_ctrl->ir, (rpn)->idx)->next);
    b = AssignRawTypeToNode(ccmp, idx_node);
    CIRNode *base = ICFwd(ccmp->code_ctrl, idx_node);
    a = AssignRawTypeToNode(ccmp, base);
    CHashClass *cls = CIR_Class(base);
    if (!cls || (cls->ptr_star_cnt == 0 && !CIR_Dim(base))) {
      ParseErr(ccmp, "Expected a pointer or array type for array access.");
      return 0;
    }
    if (CIR_Dim(base)) {
      CIR_SetClass(rpn, cls);
      CIR_SetDim(rpn, CIR_Dim(base)->next);
    } else
      CIR_SetClass(rpn, cls - 1);
    CIR_SetFun(rpn, CIR_Fun(base));
    return rpn->raw = CIR_ClassRaw(ccmp->code_ctrl, rpn);
  }
  }
ret:
  switch (rpn->raw) {
    break;
  case RT_U0:
    name = "U0";
    break;
  case RT_I8i:
    name = "I8i";
    break;
  case RT_U8i:
    name = "U8i";
    break;
  case RT_I16i:
    name = "I16i";
    break;
  case RT_U16i:
    name = "U16i";
    break;
  case RT_I32i:
    name = "I32i";
    break;
  case RT_U32i:
    name = "U32i";
    break;
  case RT_I64i:
    name = "I64i";
    break;
  case RT_U64i:
    name = "U64i";
    break;
  case RT_F32:
    name = "F32";
    break;
#if defined(AIWN_HAVE_HOLYC_POSIT)
  case RT_P32: name = "P32"; break;
  case RT_P64: name = "P64"; break;
#endif
  case RT_F64:
    name = "F64";
    break;
  case RT_PTR:
    if (CIR_Class(rpn))
      return rpn->raw;
    else
      name = "U8i";
    break;
  default:
    return 0;
  }
  CIR_SetClass(rpn, (CHashClass *)HashFind(name, Fs->hash_table, HTT_CLASS, 1));
  if (rpn->raw == RT_PTR && CIR_Class(rpn))
    CIR_SetClass(rpn, CIR_Class(rpn) + 1);
  return rpn->raw;
#undef AssignRawTypeToNode
}

int64_t AssignRawTypeToNode(CCmpCtrl *ccmp, CIRNode *rpn) {
  return AssignRawTypeToNodeDepth(ccmp, rpn, 0);
}

CHashClass *PrsClassNew(void) {
  int64_t idx2 = 0;
  CHashClass *cls = A_CALLOC((STAR_CNT + 1) * sizeof(CHashClass), NULL);
  for (idx2 = 0; idx2 != STAR_CNT; idx2++) {
    cls[idx2].base.str = NULL;
    cls[idx2].raw_type = RT_PTR;
    cls[idx2].ptr_star_cnt = idx2;
    if (idx2)
      cls[idx2].sz = 8;
    cls[idx2].use_cnt++;
  }
  return cls;
}

static void PrsMembers(CCmpCtrl *cctrl, CHashClass *bungis, int64_t flags,
                       int64_t *off) {
  int64_t is_func, union_end;
  CMemberLst *last_m;
  CHashClass *base_class;
  union_end = *off;
  if (cctrl->lex->cur_tok == '{') {
    Lex(cctrl->lex);
    while (cctrl->lex->cur_tok != '}') {
      if (cctrl->lex->cur_tok == ';') {
        Lex(cctrl->lex);
      } else if (PrsKw(cctrl, TK_KW_UNION)) {
        if (cctrl->lex->cur_tok == '{') {
          int64_t sub_off = *off;
          PrsMembers(cctrl, bungis, flags | PRSF_UNION, &sub_off);
          if (!(flags & PRSF_UNION))
            *off = sub_off;
          else if (union_end < sub_off)
            union_end = sub_off;
        }
      } else if (PrsKw(cctrl, TK_KW_CLASS)) {
        /* Anonymous nested class inside a union (e.g., big-endian sub-byte
         * padding so CDocEntryBase.type_u8 aliases the LSB of U32 type). */
        if (cctrl->lex->cur_tok == '{') {
          int64_t sub_off = *off;
          PrsMembers(cctrl, bungis, flags & ~PRSF_UNION, &sub_off);
          if (!(flags & PRSF_UNION))
            *off = sub_off;
          else if (union_end < sub_off)
            union_end = sub_off;
        }
      } else if (cctrl->lex->cur_tok == TK_NAME) {
        base_class = (CHashClass *)HashFind(cctrl->lex->string, Fs->hash_table,
                                            HTT_CLASS, 1);
        if (!base_class)
          goto exp_member;
        //
        // Here's the deal,I store the last member in last_m,once I find the
        // members I assign their offsets
        //
        for (last_m = bungis->members_lst; last_m; last_m = last_m->next)
          if (!last_m->next)
            break;
        do {
          Lex(cctrl->lex);
          PrsDecl(cctrl, base_class, bungis, &is_func, PRSF_CLASS, NULL);
        next_meta:
          if (cctrl->lex->cur_tok == TK_NAME) {
            // Nroot will parse the meta data but do nothing with it
            switch (Lex(cctrl->lex)) {
            case TK_STR:
              while (Lex(cctrl->lex) == TK_STR)
                ;
              if (cctrl->lex->cur_tok == ',')
                break;
              else
                goto next_meta;
            case TK_I64:
            case TK_CHR:

              Lex(cctrl->lex);
              if (cctrl->lex->cur_tok == ',')
                break;
              else
                goto next_meta;
              break;
            default:
              ParseErr(cctrl, "Unexpected meta-data!!!");
            }
          }
        } while (cctrl->lex->cur_tok == ',');
        if (last_m)
          last_m = last_m->next;
        else
          last_m = bungis->members_lst;
        for (; last_m; last_m = last_m->next) {
          last_m->off = *off;
          if (!(flags & PRSF_UNION)) {
            *off += last_m->member_class->sz * last_m->dim.total_cnt;
          } else {
            if (union_end <
                *off + last_m->member_class->sz * last_m->dim.total_cnt) {
              union_end =
                  *off + last_m->member_class->sz * last_m->dim.total_cnt;
            }
          }
        }
        if (is_func)
          goto exp_member;
      } else {
      exp_member:
        ParseErr(cctrl, "Expected a member.");
        return;
      }
    }
    Lex(cctrl->lex);
  }
  if (flags & PRSF_UNION)
    *off = union_end;
}

#if AIWN_HOLYC_SHARED_REFLECT
/* One array dimension list is stored outermost-first. Wrap the element type
   from the innermost dimension outwards so the result describes the same
   storage order as the declaration. */
static int PrsReflectArrayDims(const CArrayDim *d, AirReflectType element,
                               AirReflectType *out) {
  if (!d || !out) return 0;
  if (d->next) {
    AirReflectType inner;
    if (!PrsReflectArrayDims(d->next, element, &inner)) return 0;
    element = inner;
  }
  AirReflectType *copy = A_CALLOC(sizeof *copy, NULL);
  if (!copy) return 0;
  *copy = element;
  memset(out, 0, sizeof *out);
  out->kind = AIR_REFLECT_ARRAY;
  out->storage = AIR_STORAGE_AGGREGATE;
  out->element = copy;
  out->align = copy->align ? copy->align : 1;
  out->natural_align = copy->natural_align ? copy->natural_align : out->align;
  out->flags = copy->flags & AIR_REFLECT_PACKED;
  out->stride = copy->size;
  if (d->cnt <= 0 || (uint64_t)d->cnt > 0xffffffffu ||
      (copy->size && (uint64_t)d->cnt > 0xffffffffu / copy->size)) {
    out->flags |= AIR_REFLECT_INCOMPLETE | AIR_REFLECT_FLEXIBLE;
    return 1;
  }
  out->count = (size_t)d->cnt;
  out->size = (unsigned)((uint64_t)d->cnt * copy->size);
  out->bits = out->size * 8;
  return 1;
}

/* Copy one already resolved HolyC class into the shared reflection
 * description. HolyC packs members consecutively and lets union members
 * overlap, so records are described as packed. Bit-field members have no
 * offset/width in this frontend's member record and are omitted rather than
 * invented. Returns 1 when described, 0 when not describable. */
static unsigned PrsReflectPow2Floor(unsigned n) {
  unsigned a = 1;
  while (a <= n / 2) a <<= 1;
  return n ? a : 1;
}

static int PrsReflectClassType(CHashClass *cls, AirReflectType *out,
                               unsigned depth) {
  if (!cls || !out || depth > 32) return 0;
  memset(out, 0, sizeof *out);
  out->align = 1;
  out->natural_align = 1;
  if (cls->ptr_star_cnt) {
    /* Keep the declared pointer depth without following the pointee: a
       record may contain a pointer back to itself. */
    AirReflectType *tail = out;
    tail->kind = AIR_REFLECT_POINTER;
    tail->storage = AIR_STORAGE_POINTER;
    tail->size = 8; tail->align = 8; tail->bits = 64;
    tail->natural_align = 8;
    for (int64_t i = 1; i < cls->ptr_star_cnt; ++i) {
      AirReflectType *next = A_CALLOC(sizeof *next, NULL);
      if (!next) return 0;
      next->kind = AIR_REFLECT_POINTER;
      next->storage = AIR_STORAGE_POINTER;
      next->size = 8; next->align = 8; next->bits = 64;
      next->natural_align = 8;
      tail->element = next;
      tail = next;
    }
    return 1;
  }
  const int64_t raw = cls->raw_type, sz = cls->sz;
  if (sz < 0 || (uint64_t)sz > 0xffffffffu) return 0;
  switch (raw) {
  case RT_U0: case RT_I0:
    out->kind = AIR_REFLECT_VOID;
    out->storage = AIR_STORAGE_VOID;
    return 1;
  case RT_F32: case RT_F64:
    out->kind = AIR_REFLECT_FLOAT;
    out->storage = AIR_STORAGE_FLOAT;
    out->size = (unsigned)sz;
    out->align = out->size ? PrsReflectPow2Floor(out->size) : 1;
    out->natural_align = out->align;
    out->bits = out->size * 8;
    return 1;
  case RT_FUNC: case RT_PTR:
    out->kind = raw == RT_FUNC ? AIR_REFLECT_FUNCTION : AIR_REFLECT_POINTER;
    out->storage = AIR_STORAGE_POINTER;
    out->size = 8; out->align = 8; out->bits = 64; out->natural_align = 8;
    return 1;
  case RT_P32: case RT_P64:
    /* Posit representation belongs to its own lane; record layout only. */
    out->kind = AIR_REFLECT_INTEGER;
    out->storage = AIR_STORAGE_UNSUPPORTED;
    out->size = (unsigned)sz;
    out->align = out->size ? PrsReflectPow2Floor(out->size) : 1;
    out->natural_align = out->align;
    out->bits = out->size * 8;
    return 1;
  default: break;
  }
  if (raw >= RT_I8i && raw <= RT_U64i) {
    const unsigned bytes = 1u << ((unsigned)(raw - 1) / 2);
    AirIntegerStorage storage;
    out->kind = AIR_REFLECT_INTEGER;
    out->size = (unsigned)sz;
    out->align = bytes;
    out->natural_align = bytes;
    out->bits = 8 * bytes;
    if (!(raw & 1)) out->flags |= AIR_REFLECT_UNSIGNED;
    out->storage = air_query_integer_storage(
        (raw & 1) ? AIR_STORAGE_SIGNED_INTEGER : AIR_STORAGE_UNSIGNED_INTEGER,
        out->bits, bytes, bytes, &storage) ? storage.kind : AIR_STORAGE_INTEGER;
    return 1;
  }
  out->kind = AIR_REFLECT_STRUCT;
  out->storage = AIR_STORAGE_AGGREGATE;
  out->size = (unsigned)sz;
  out->bits = out->size * 8;
  if (!cls->members_lst) return 1; /* opaque declaration */
  if (cls->member_cnt < 0 || cls->member_cnt > 0xffffffffu) return 0;
  const unsigned cap = (unsigned)cls->member_cnt;
  AirReflectField *fields = cap ? A_CALLOC(cap * sizeof *fields, NULL) : NULL;
  if (cap && !fields) return 0;
  unsigned n = 0, max_align = 1, packed = 0;
  for (CMemberLst *m = cls->members_lst; m && n < cap; m = m->next) {
    if (m->off < 0) continue; /* function arguments are not record storage */
    AirReflectType mt;
    if (!PrsReflectClassType(m->member_class, &mt, depth + 1)) return 0;
    AirReflectField field = {.name = (const char *)m->str,
                             .offset = (uint64_t)m->off};
    if (m->flags & 256u /* MLF_BITFIELD */) {
      /* The HolyC frontend keeps (bit_offset << 8) | bit_width in the
         otherwise unused argument-default slot of a bit-field member. */
      const unsigned meta = (unsigned)m->dft_val;
      field.type = mt;
      field.bit_offset = meta >> 8;
      field.bit_width = meta & 0xffu;
      field.flags = AIR_REFLECT_FIELD_BITFIELD;
      if (!field.bit_width) return 0;
    } else {
      if (m->dim.next && !PrsReflectArrayDims(m->dim.next, mt, &mt)) return 0;
      field.type = mt;
    }
    if (mt.align && field.offset % mt.align) packed = 1;
    if (mt.align > max_align) max_align = mt.align;
    fields[n++] = field;
  }
  out->fields = fields;
  out->nfields = n;
  /* HolyC lays members consecutively. A record is only "packed" when that
     order actually defeats a member's alignment; otherwise keep the natural
     aggregate alignment. natural_align always records the member maximum. */
  out->natural_align = max_align;
  if (out->size % max_align) packed = 1;
  out->align = packed ? 1 : max_align;
  if (packed) out->flags |= AIR_REFLECT_PACKED;
  return 1;
}

/* 1 valid, 0 not describable, -1 described but inconsistent. */
static int PrsReflectClass(CHashClass *cls) {
  AirReflectType t;
  if (!PrsReflectClassType(cls, &t, 0)) return 0;
  return air_reflect_type_valid(&t) ? 1 : -1;
}
#endif

CHashClass *PrsClass(CCmpCtrl *cctrl, int64_t _flags) {
  CHashClass *bungis, *base_class;
  CMemberLst *last_m;
  int64_t flags = PRSF_CLASS;
  int64_t off = 0, add = 0;
  if (!PrsKw(cctrl, TK_KW_CLASS)) {
    if (PrsKw(cctrl, TK_KW_UNION))
      flags |= PRSF_UNION;
    else
      return NULL;
  }
  if (cctrl->lex->cur_tok == TK_NAME) {
    if ((bungis = (CHashClass *)HashSingleTableFind(
             cctrl->lex->string, Fs->hash_table, HTT_CLASS, 1)) != NULL) {
      if (bungis->base.type & HTF_EXTERN) {
        // We can fill in the extern class
      } else {
        bungis = NULL;
      }
    }
    if (!bungis) {
      bungis = PrsClassNew();
      add = 1;
    }
    if (!bungis->base.str)
      bungis->base.str = A_STRDUP(cctrl->lex->string, NULL);
    bungis->base.type = HTT_CLASS;
    if (_flags & PRSF_EXTERN)
      bungis->base.type |= HTF_EXTERN;
    bungis->src_link = LexSrcLink(cctrl->lex, NULL);
    Lex(cctrl->lex);
  } else {
    ParseErr(cctrl, "Expected a class name.");
  }
  if (cctrl->lex->cur_tok == ':') {
    Lex(cctrl->lex);
    if (cctrl->lex->cur_tok != TK_NAME) {
    want_inher:
      ParseErr(cctrl, "Expected a class to inherit from.");
      return NULL;
    } else if (!(base_class = (CHashClass *)HashFind(
                     cctrl->lex->string, Fs->hash_table, HTT_CLASS, 1)))
      goto want_inher;
    bungis->base_class = base_class;
    off = bungis->sz += base_class->sz;
    Lex(cctrl->lex);
  }
  // `add` is set exactly when we created a fresh class above, i.e. when it
  // is not in the table yet.  This replaces the old `!CIR_AT(cctrl->code_ctrl->ir,
  // CIR_AT(cctrl->code_ctrl->ir, (bungis)->idx)->next)` test (the hash table no longer
  // keeps a `next` chain in CHash).
  if (bungis && add && bungis->base.str)
    HashAdd(&bungis->base, Fs->hash_table);
  PrsMembers(cctrl, bungis, flags, &off); // This consumes '{'
  // Compute size
  for (last_m = bungis->members_lst; last_m; last_m = last_m->next) {
    if (bungis->sz < (off = last_m->off +
                            last_m->member_class->sz * last_m->dim.total_cnt)) {
      bungis->sz = off;
    }
  }
#if AIWN_HOLYC_SHARED_REFLECT
  {
    int reflected = PrsReflectClass(bungis);
    if (reflected < 0)
      ParseErr(cctrl, "Shared reflection metadata rejected class '%s'.",
               bungis->base.str ? (char *)bungis->base.str : "<anonymous>");
  }
#endif
  return bungis;
}

void ICFree(CCodeCtrl *cc, CIRNode *ic) {
  // CIR_Del frees every node in the array; just unlink/tombstone here so no
  // dangling pointer is left in CIR_AT(cc->ir, ).
  CirRem(cc, ic);
}

int64_t PrsReturn(CCmpCtrl *ccmp) { // YES
  if (!PrsKw(ccmp, TK_KW_RETURN))
    return 0;
  ccmp->has_return = 1;
  CIRNode *ret = CirNewTail(ccmp->code_ctrl), *ic;
  ret->op = IC_RET;
  if (!ccmp->cur_fun)
    ParseErr(ccmp, "Unexpected return(not in function).");
  if (ccmp->lex->cur_tok == ';') {
#if defined(AIWN_EXPERIMENTAL_SEED_PRIVATE_F32)
    if (AiwnSeedScalarBody(ccmp)!=RT_UNDEF) ParseErr(ccmp,"Private seed %s requires a typed return.",seed_scalar_name());
#endif
    if (ccmp->cur_fun->return_class->raw_type != RT_U0)
      ParseWarn(ccmp, "Empty return in non-U0 function.");
    CirSet(ic = CirNew(ccmp->code_ctrl), (CIRNode){
                              .op = IC_I64,
                              .integer = 0,
                          });
    CirInsTail(ccmp->code_ctrl, ic);
    CirInsTail(ccmp->code_ctrl, ret);
    Lex(ccmp->lex);
    return 1;
  }
  ParseExpr(ccmp, 0);
#if defined(AIWN_EXPERIMENTAL_SEED_PRIVATE_F32)
  if (AiwnSeedScalarBody(ccmp)!=RT_UNDEF) {
    CIRNode *value=CIR_AT(ccmp->code_ctrl->ir,CIR_HEAD_NODE(ccmp->code_ctrl)->next);
    if (AssignRawTypeToNode(ccmp,value)!=seed_scalar.raw || CIR_Dim(value) ||
        CIR_ClassStars(ccmp->code_ctrl,value) || value->op==IC_TYPECAST)
      ParseErr(ccmp,"Private seed %s return requires an already-typed %s value.",seed_scalar_name(),seed_scalar_name());
  }
#endif
  // Convert the result to the declared return type.  F32 stays a
  // same-width signed integer carrier at the ABI boundary.
  {
    int64_t er = AssignRawTypeToNode(
        ccmp, CIR_AT(ccmp->code_ctrl->ir, CIR_HEAD_NODE(ccmp->code_ctrl)->next));
    int64_t tr = ccmp->cur_fun->return_class->raw_type;
    int64_t conv = 0;
    if (tr == RT_F32) {
      if (er != RT_F32) conv = IC_TO_F32;
    } else if (er == RT_F32) {
      conv = tr == RT_F64 ? IC_TO_F64 : IC_TO_I64;
    } else if (er == RT_F64) {
      if (tr != RT_F64) conv = IC_TO_I64;
    } else if (tr == RT_F64) {
      conv = IC_TO_F64;
    }
    if (conv) {
      (ic = CirNew(ccmp->code_ctrl))->op = conv;
      CirInsTail(ccmp->code_ctrl, ic);
    }
  }
  CirInsTail(ccmp->code_ctrl, ret);
  if (ccmp->lex->cur_tok != ';')
    ParseErr(ccmp, "Expected a ';'");
  Lex(ccmp->lex);
  return 1;
}
typedef struct CSubSwitch {
  CQue base;
  CCodeMisc *lb_start, *lb_exit;
  CCodeMisc *prev_break_to;
} CSubSwitch;
typedef struct CSwitchCase {
  struct CSwitchCase *next;
  CSwitchRange range;
} CSwitchCase;

#define SWITCH_RANGE_LESS(a, b) ((a).lo < (b).lo)
AIWN_DEFINE_SORT(SortSwitchRanges, CSwitchRange, SWITCH_RANGE_LESS)

int64_t PrsSwitch(CCmpCtrl *cctrl) {
  if (!PrsKw(cctrl, TK_KW_SWITCH))
    return 0;
  int64_t old_flags = cctrl->flags;
  CIRNode *tmpir, *label, *switch_ir;
  CSwitchCase *header = NULL, *tmps;
  CSubSwitch subs, *tmpss;
  CCodeMisc *lb_dft = CodeMiscNew(cctrl, CMT_LABEL),
            *lb_exit = CodeMiscNew(cctrl, CMT_LABEL), *old_break_to, *jmp_tab;
  int64_t last = 0, count = 0;
  int exhausted = 0;
  old_break_to = cctrl->code_ctrl->break_to;
  cctrl->code_ctrl->break_to = lb_exit;
  //
  // When we encounter the start: block,we enter a secret function call
  // So when we `break` or we implictly break by hitting the first sub-switch
  // case,we return
  //
  // in_start_code is set when he enter a a subswitch,and is set until we hit
  // the first case while in_start_code,break's will trigger a return(so will
  // hitting the first case)
  //
  //
  QueInit(&subs.base);
  if (cctrl->lex->cur_tok == '[') {
    Lex(cctrl->lex);
    //
    // Eat your wheaties because you are playing with the power of
    // unbounded switches
    //
    if (!ParseExpr(cctrl, 0)) {
      ParseErr(cctrl, "Expected an expression.");
      return 0;
    }
    (switch_ir = CirNew(cctrl->code_ctrl))->op = IC_UNBOUNDED_SWITCH;
    CirInsTail(cctrl->code_ctrl, switch_ir);
    if (cctrl->lex->cur_tok != ']') {
      ParseErr(cctrl, "Expected a ']'.");
      return 0;
    } else
      Lex(cctrl->lex);
  } else if (cctrl->lex->cur_tok == '(') {
    Lex(cctrl->lex);
    if (!ParseExpr(cctrl, 0)) {
      ParseErr(cctrl, "Expected an expression.");
      return 0;
    }
    (switch_ir = CirNew(cctrl->code_ctrl))->op = IC_BOUNDED_SWITCH;
    CirInsTail(cctrl->code_ctrl, switch_ir);
    // IR will be in reverse polish notation
    // start,(cond),end,BOUNDED_SWITCH
    if (cctrl->lex->cur_tok != ')') {
      ParseErr(cctrl, "Expected a ')'.");
      return 0;
    } else
      Lex(cctrl->lex);
  } else {
    ParseErr(cctrl, "Expected '(' or '['.");
  }
  if (cctrl->lex->cur_tok != '{') {
    ParseErr(cctrl, "Expected a '{'.");
    return 0;
  } else
    Lex(cctrl->lex);
  while (cctrl->lex->cur_tok != '}') {
    if (PrsKw(cctrl, TK_KW_CASE)) {
      //
      // Subswitchs IC_SUB_CALL the CSubSwitch.lb_start label,
      // If are IN the start block,we IC_SUB_RET to return back to
      // the case
      //
      // start:
      // (IC_SUB_PROLOG) <===== ((CSubSwitch*)subs.base.last)->code_misc;
      //    START-BLOCK
      // (IC_SUB_RET)
      // case 0xb00bie5: //My holy ears were burning,ok
      // (IC_SUB_CALL) ->code_misc=((CSubSwitch*)subs.base.last)->code_misc
      //
      if (cctrl->flags & CCF_IN_SUBSWITCH_START_BLOCK) {
        (tmpir = CirNew(cctrl->code_ctrl))->op = IC_SUB_RET;
        CirInsTail(cctrl->code_ctrl, tmpir);
        switch_ir->length++;
        cctrl->flags &= ~CCF_IN_SUBSWITCH_START_BLOCK;
      }

      // Make a label
      CirSet(label = CirNew(cctrl->code_ctrl), (CIRNode){
                                   .op = IC_LABEL,
                                   .misc = CodeMiscNew(cctrl, CMT_LABEL),
                               });
      CirInsTail(cctrl->code_ctrl, label);
      // There is a subswitch if the last item in the CQue doesnt point to
      // itself
      if (&subs.base != (CQue *)(tmpss = (CSubSwitch *)subs.base.last)) {
        CirSet(tmpir = CirNew(cctrl->code_ctrl), (CIRNode){
                                     .op = IC_SUB_CALL,
                                     .misc = tmpss->lb_start,
                                 });
        CirInsTail(cctrl->code_ctrl, tmpir);
      }
      int64_t lo, hi;
      if (cctrl->lex->cur_tok == ':') {
        if (exhausted) ParseErr(cctrl, "Implicit switch case overflows I64.");
        lo = hi = last;
      } else {
        lo = hi = PrsI64(cctrl);
        if (cctrl->lex->cur_tok == TK_DOT_DOT_DOT) {
          Lex(cctrl->lex);
          hi = PrsI64(cctrl);
          if (hi < lo) { int64_t t = lo; lo = hi; hi = t; }
        }
      }
      if (cctrl->lex->cur_tok != ':') ParseErr(cctrl, "Expected a ':'.");
      Lex(cctrl->lex);
      exhausted = hi == INT64_MAX;
      if (!exhausted) last = hi + 1;
      tmps = A_CALLOC(sizeof(CSwitchCase), NULL);
      tmps->range = (CSwitchRange){lo, hi, (uintptr_t)label->misc};
      tmps->next = header;
      header = tmps;
      count++;
      goto add_stmt;
    } else if (PrsKw(cctrl, TK_KW_DEFUALT)) {
      if (lb_dft->flags & CMF_DEFINED) {
        ParseErr(cctrl, "Repeat default in switch!");
      }
      if (cctrl->lex->cur_tok != ':') {
        ParseErr(cctrl, "Expected a ':'.");
        return 0;
      }
      lb_dft->flags |= CMF_DEFINED;
      Lex(cctrl->lex);
      // We provide a IC_NOP as label's consume a statemnet
      (tmpir = CirNew(cctrl->code_ctrl))->op = IC_NOP;
      CirInsTail(cctrl->code_ctrl, tmpir);
      // Make a start label(IC_LABEL consumed the next ir)
      CirSet(label = CirNew(cctrl->code_ctrl), (CIRNode){
                                   .op = IC_LABEL,
                                   .misc = lb_dft, // See me
                               });
      CirInsTail(cctrl->code_ctrl, label);
      goto add_stmt;
    } else if (PrsKw(cctrl, TK_KW_START)) {
      if (cctrl->lex->cur_tok != ':') {
        ParseErr(cctrl, "Expected a ':'.");
        return 0;
      } else
        Lex(cctrl->lex);
      cctrl->flags |= CCF_IN_SUBSWITCH_START_BLOCK;
      *(tmpss = A_CALLOC(sizeof(CSubSwitch), NULL)) = (CSubSwitch){
          .prev_break_to = cctrl->code_ctrl->break_to,
          .lb_exit = CodeMiscNew(cctrl, CMT_LABEL),
      };
      QueIns(&tmpss->base, subs.base.last);
      // Make a start label(IC_LABEL consumed the next ir)
      (label = CirNew(cctrl->code_ctrl))->op = IC_LABEL;
      tmpss->lb_start = label->misc = CodeMiscNew(cctrl, CMT_LABEL);
      CirInsTail(cctrl->code_ctrl, label);
      // set cctrl->code_ctrl->break_to to the exit of the subswitch
      cctrl->code_ctrl->break_to = tmpss->lb_exit;
      (tmpir = CirNew(cctrl->code_ctrl))->op = IC_SUB_PROLOG;
      CirInsTail(cctrl->code_ctrl, tmpir);
    add_stmt:
      switch_ir->length++;
      continue;
    } else if (PrsKw(cctrl, TK_KW_END)) {
      if (subs.base.last == &subs.base) {
        ParseErr(cctrl, "Unexpected 'end' statement.");
        return 0;
      }
      tmpss = (CSubSwitch *)subs.base.last;
      QueRem(&tmpss->base);
      // We provide a IC_NOP as label's consume a statemnet
      (tmpir = CirNew(cctrl->code_ctrl))->op = IC_NOP;
      CirInsTail(cctrl->code_ctrl, tmpir);
      // Make a end label
      CirSet(label = CirNew(cctrl->code_ctrl), (CIRNode){
                                   .op = IC_LABEL,
                                   .misc = tmpss->lb_exit,
                               });
      CirInsTail(cctrl->code_ctrl, label);
      cctrl->code_ctrl->break_to = tmpss->prev_break_to;
      A_FREE(tmpss);
      if (cctrl->lex->cur_tok != ':') {
        ParseErr(cctrl, "Expected a ':'.");
        return 0;
      } else
        Lex(cctrl->lex);
      goto add_stmt;
    } else if (PrsStmt(cctrl)) {
      goto add_stmt;
    } else {
      ParseErr(cctrl, "Expected a statement.");
      return 0;
    }
  }
  if (!(lb_dft->flags & CMF_DEFINED)) {
    // Make a end label
    CirSet(label = CirNew(cctrl->code_ctrl), (CIRNode){
                                 .op = IC_LABEL,
                                 .misc = lb_dft = CodeMiscNew(cctrl, CMT_LABEL),
                             });
    CirInsTail(cctrl->code_ctrl, label);
    ++switch_ir->length;
  }
  // Define lb_exit
  // Make a end label
  CirSet(label = CirNew(cctrl->code_ctrl), (CIRNode){
                               .op = IC_LABEL,
                               .misc = lb_exit,
                           });
  CirInsTail(cctrl->code_ctrl, label);
  ++switch_ir->length;

  Lex(cctrl->lex);
  cctrl->code_ctrl->break_to = old_break_to;
  jmp_tab = CodeMiscNew(cctrl, CMT_JMP_TAB);
  jmp_tab->flags |= CMF_SWITCH_RANGES;
  jmp_tab->dft_lab = lb_dft;
  CSwitchRangeTable *table = A_CALLOC(sizeof(*table) + (size_t)count * sizeof(CSwitchRange), NULL);
  jmp_tab->jmp_tab = (void *)table;
  table->count = count;
  for (int64_t i = 0; header; i++) {
    tmps = header->next;
    table->ranges[i] = header->range;
    A_FREE(header);
    header = tmps;
  }
  SortSwitchRanges(table->ranges, (size_t)count);
  for (int64_t i = 1; i < count; i++)
    if (table->ranges[i - 1].hi >= table->ranges[i].lo)
      ParseErr(cctrl, "Overlapping switch cases.");
  switch_ir->misc = jmp_tab;
  cctrl->flags = old_flags;
  return 1;
}
static void __PrsBindCSymbol(char *name, void *ptr, int64_t naked,
                             int64_t arity) {
  CHashFun *fun;
  CHashGlblVar *glbl;
  CHashExport *exp;
  void *bound_thunk = NULL;
#if AIWN_ARCH_E2K
  int64_t bound_thunk_bytes = 0;
#endif
  CHash *found = HashFind(name, Fs->hash_table, HTT_FUN | HTT_GLBL_VAR, 1);
  if (found) {
    glbl = (CHashGlblVar *)found;
    fun = (CHashFun *)found;
    if (glbl->base.type & HTT_GLBL_VAR) {
      glbl->base.type &= ~HTF_EXTERN;
      glbl->data_addr = ptr;
    } else if (glbl->base.type & HTT_FUN) {
      if (fun->argc != arity) {
        abort();
      }
      if (!fun->fun_ptr || fun->fun_ptr == &DoNothing ||
          fun->fun_ptr == INVALID_PTR) {
        fun->base.base.type &= ~HTF_EXTERN;
        fun->orig_fun_ptr = ptr;
        fun->base.flags |=
            naked ? CLSF_CIMPORT | CLSF_CIMPORT_NAKED : CLSF_CIMPORT;
        //
        // Boot-time bindings (`PrsAddSymbol` runs before any CCmpCtrl exists),
        // so there is no heap to hand down: NULL means Fs->code_heap.
        //
#if AIWN_ARCH_E2K
        fun->fun_ptr = AiwnE2kBindImport(NULL, ptr, arity, naked,
                                         &fun->ffi_text_bytes);
        bound_thunk_bytes = fun->ffi_text_bytes;
#else
        if (naked)
          fun->fun_ptr = GenFFIBindingNaked(NULL, ptr, arity);
        else
          fun->fun_ptr = GenFFIBinding(NULL, ptr, arity);
#endif
        bound_thunk = fun->fun_ptr;
      }
    }
    SysSymImportsResolve(name, 0);
  }
  if (!HashFind(name, Fs->hash_table, HTT_EXPORT_SYS_SYM, 1)) {
    // Exported symbols are resolved by the AOT loader via HTT_EXPORT_SYS_SYM.
    // Reuse the FFI thunk just generated for fun->fun_ptr instead of emitting
    // an identical duplicate thunk per C symbol.
    *(exp = A_CALLOC(sizeof(CHashExport), NULL)) =
        (CHashExport){.base =
                          {
                              .str = A_STRDUP(name, NULL),
                              .type = HTT_EXPORT_SYS_SYM,
                          },
#if !AIWN_ARCH_E2K
                      .val = bound_thunk ? bound_thunk
                                         : (naked ? GenFFIBindingNaked(NULL, ptr, arity)
                                                  : GenFFIBinding(NULL, ptr, arity)),
#endif
                      .oval = ptr,
                      .cimport_arity = arity,
                      .cimport_naked = (uint8_t)(naked != 0)};
#if AIWN_ARCH_E2K
    if (bound_thunk) {
      exp->val = bound_thunk;
      exp->ffi_text_bytes = bound_thunk_bytes;
    } else {
      exp->val = AiwnE2kBindImport(NULL, ptr, arity, naked, &exp->ffi_text_bytes);
    }
#endif
    HashAdd(&exp->base, Fs->hash_table);
  }
}

void PrsBindCSymbol(char *name, void *ptr, int64_t arity) {
  __PrsBindCSymbol(name, ptr, 0, arity);
}

void PrsBindCSymbolNaked(char *name, void *ptr, int64_t arity) {
  __PrsBindCSymbol(name, ptr, 1, arity);
}

int64_t PrsTry(CCmpCtrl *cctrl) {
  CIRNode *rpn;
  // PrsTry is called for every statement; only allocate the two labels once
  // we know this really is a `try`, otherwise they leak into the code_misc
  // list and slow down every linear misc scan in the compiler.
  CCodeMisc *catch_misc, *exit_misc;
  if (!PrsKw(cctrl, TK_KW_TRY))
    return 0;
  catch_misc = CodeMiscNew(cctrl, CMT_LABEL);
  exit_misc = CodeMiscNew(cctrl, CMT_LABEL);
  // AIWNIOS_SetJmp(SysTry())
  CirSet(rpn = CirNew(cctrl->code_ctrl),
         (CIRNode){
             .op = IC_GLOBAL,
             .global = (CHashGlblVar *)HashFind("AIWNIOS_SetJmp",
                                                Fs->hash_table, HTT_FUN, 1),
         });
  CirInsTail(cctrl->code_ctrl, rpn);
  CirSet(rpn = CirNew(cctrl->code_ctrl),
         (CIRNode){
             .op = IC_GLOBAL,
             .global = (CHashGlblVar *)HashFind("SysTry", Fs->hash_table,
                                                HTT_FUN, 1),
         });
  CirInsTail(cctrl->code_ctrl, rpn);
  (rpn = CirNewTail(cctrl->code_ctrl))->op = IC_CALL;
  CirInsTail(cctrl->code_ctrl, rpn);
  CirSet(rpn = CirNew(cctrl->code_ctrl), (CIRNode){
                             .op = IC_CALL,
                             .length = 1,
                         });
  CirInsTail(cctrl->code_ctrl, rpn);
  CirSet(rpn = CirNew(cctrl->code_ctrl), (CIRNode){
                             .op = IC_GOTO_IF,
                             .misc = catch_misc,
                         });
  CirInsTail(cctrl->code_ctrl, rpn);
  // See below note
  PrsStmt(cctrl);
  // We will call SysUntry if we succesful got through the try block
  CirSet(rpn = CirNew(cctrl->code_ctrl),
         (CIRNode){
             .op = IC_GLOBAL,
             .global = (CHashGlblVar *)HashFind("SysUntry", Fs->hash_table,
                                                HTT_FUN, 1),
         });
  CirInsTail(cctrl->code_ctrl, rpn);
  (rpn = CirNewTail(cctrl->code_ctrl))->op = IC_CALL;
  CirInsTail(cctrl->code_ctrl, rpn);
  CirSet(rpn = CirNew(cctrl->code_ctrl), (CIRNode){
                             .op = IC_GOTO,
                             .misc = exit_misc,
                         });
  CirInsTail(cctrl->code_ctrl, rpn);
  //
  if (!PrsKw(cctrl, TK_KW_CATCH))
    ParseErr(cctrl, "Expected 'catch'.");
  // Catch label is here
  CirSet(rpn = CirNew(cctrl->code_ctrl), (CIRNode){
                             .op = IC_LABEL,
                             .misc = catch_misc,
                         });
  CirInsTail(cctrl->code_ctrl, rpn);
  // Our catch block
  PrsStmt(cctrl);
  // Call EndCatch
  CirSet(rpn = CirNew(cctrl->code_ctrl),
         (CIRNode){
             .op = IC_GLOBAL,
             .global = (CHashGlblVar *)HashFind("EndCatch", Fs->hash_table,
                                                HTT_FUN, 1),
         });
  CirInsTail(cctrl->code_ctrl, rpn);
  (rpn = CirNewTail(cctrl->code_ctrl))->op = IC_CALL;
  CirInsTail(cctrl->code_ctrl, rpn);
  // Exit label is here
  CirSet(rpn = CirNew(cctrl->code_ctrl), (CIRNode){
                             .op = IC_LABEL,
                             .misc = exit_misc,
                         });
  CirInsTail(cctrl->code_ctrl, rpn);
  return 1;
}
//





CCmpCtrl *__HC_CmpCtrlNew(void) {
  return CmpCtrlNew(NULL);
}
CCodeCtrl *__HC_CodeCtrlPush(CCmpCtrl *ccmp) {
  return CodeCtrlPush(ccmp);
}
CCodeCtrl *__HC_CodeCtrlPop(CCmpCtrl *ccmp) {
  return CodeCtrlPop(ccmp);
}
char *__HC_Compile(CCmpCtrl *ccmp, int64_t *sz, char **dbg_info, CHeapCtrl *h) {
  if (AiwnClDebugCached()) {
    // statement/expression compiles have no cur_fun.  Name them by the
    // lexer's current source line so debug logs are useful without touching
    // the generated code.
    const char *fn = (ccmp->cur_fun && ccmp->cur_fun->base.base.str)
                         ? ccmp->cur_fun->base.base.str
                         : NULL;
    if (fn)
      fprintf(stderr, "__HC_Compile '%s' cc=%p flags=%llx aot=%d\n", fn,
              (void *)ccmp, (unsigned long long)ccmp->flags,
              !!(ccmp->flags & CCF_AOT_COMPILE));
    else
      fprintf(stderr, "__HC_Compile '__stmt_%lld' cc=%p flags=%llx aot=%d\n",
              (long long)(ccmp->cur_rpn ? ccmp->cur_rpn->line
                                        : (ccmp->lex && ccmp->lex->file
                                               ? ccmp->lex->file->ln
                                               : 0)),
              (void *)ccmp, (unsigned long long)ccmp->flags,
              !!(ccmp->flags & CCF_AOT_COMPILE));
  }
  return Compile(ccmp, sz, dbg_info, h);
}
CCodeMisc *__HC_CodeMiscLabelNew(CCmpCtrl *ccmp, void **patch_addr) {
  CCodeMisc *misc;
  (misc = CodeMiscNew(ccmp, CMT_LABEL))->patch_addr = patch_addr;
  return misc;
}
CCodeMisc *__HC_CodeMiscStrNew(CCmpCtrl *ccmp, char *str, int64_t sz) {
  CCodeMisc *misc;
  (misc = CodeMiscNew(ccmp, CMT_STRING))->str = A_CALLOC(sz + 1, NULL);
  memcpy(misc->str, str, sz);
  misc->str_len = sz;
  return misc;
}
CCodeMisc *__HC_CodeMiscJmpTableNew(CCmpCtrl *ccmp, CCodeMisc *labels,
                                    void **table_address, int64_t hi) {
  CCodeMisc *misc = CodeMiscNew(ccmp, CMT_JMP_TAB);
  misc->jmp_tab = A_CALLOC((hi - 0) * 8, NULL);
  memcpy(misc->jmp_tab, labels, (hi - 0) * 8);
  misc->hi = hi - 1;
  misc->lo = 0;
  misc->patch_addr = table_address;
  return misc;
}




// ---- asm relocation handoff ------------------------------------------------
// The HolyC assembler runs while a function is parsed, long before the C IR is
// emitted.  It registers a flat CAsmRelocArray keyed by the blob's data
// pointer; __HC_ICAdd_RawBytesEx consumes the entry when it builds the IR node.
typedef struct CAsmRelocEntry {
  char *key;
  CAsmRelocArray *array;
} CAsmRelocEntry;
static _Thread_local CAsmRelocEntry *asm_reloc_reg;
static _Thread_local int asm_reloc_reg_n, asm_reloc_reg_cap;

void __HC_AsmRelocRegister(char *bytes, CAsmReloc *relocs, int64_t nreloc) {
  if (!bytes || !relocs || nreloc <= 0)
    return;
  if (asm_reloc_reg_n == asm_reloc_reg_cap) {
    int cap = asm_reloc_reg_cap ? asm_reloc_reg_cap * 2 : 16;
    CAsmRelocEntry *p = realloc(asm_reloc_reg, (size_t)cap * sizeof *p);
    if (!p)
      return;
    asm_reloc_reg = p;
    asm_reloc_reg_cap = cap;
  }
  CAsmRelocArray *a =
      malloc(sizeof(CAsmRelocArray) + (size_t)nreloc * sizeof(CAsmReloc));
  if (!a)
    return;
  a->n = (int32_t)nreloc;
  memcpy(a->v, relocs, (size_t)nreloc * sizeof(CAsmReloc));
  asm_reloc_reg[asm_reloc_reg_n].key = bytes;
  asm_reloc_reg[asm_reloc_reg_n].array = a;
  asm_reloc_reg_n++;
}

CAsmRelocArray *asm_reloc_take(char *bytes) {
  for (int i = 0; i < asm_reloc_reg_n; i++) {
    if (asm_reloc_reg[i].key == bytes) {
      CAsmRelocArray *a = asm_reloc_reg[i].array;
      asm_reloc_reg[i] = asm_reloc_reg[--asm_reloc_reg_n];
      asm_reloc_reg[asm_reloc_reg_n].key = NULL;
      asm_reloc_reg[asm_reloc_reg_n].array = NULL;
      return a;
    }
  }
  return NULL;
}





CCodeMisc *AddRelocMisc(CCmpCtrl *cctrl, char *name) {
  CQue *head = cctrl->code_ctrl->code_misc;
  for (CCodeMisc *reloc = (CCodeMisc *)head->next; &reloc->base != head;
       reloc = (CCodeMisc *)reloc->base.next) {
    if (reloc->type == CMT_RELOC_U64) {
      if (!strcmp(reloc->str, name))
        return reloc;
    }
  }
  CCodeMisc *reloc = CodeMiscNew(cctrl, CMT_RELOC_U64);
  reloc->str = A_STRDUP(name, cctrl->hc);
  return reloc;
}
void __HC_ICSetLine(CIRNode *r, int64_t ln) {
  r->line = ln;
}



// Sets how many bytes before function start a symbol starts at
// Symbol    <=====RIP-off
// some...code
// Fun Start <==== RIP
void __HC_SetAOTRelocBeforeRIP(CIRNode *r, int64_t off) {
  r->misc->aot_before_hint = off;
}

int64_t __HC_CodeMiscIsUsed(CCodeMisc *cm) {
  return cm->use_cnt != 0;
}




void __HC_NoteBadNode(void *p, int64_t ty) {
  void *caller = Misc_Caller(0);
  fprintf(stderr, "BADNODE:%p type=%lld from %p\n", p, (long long)ty, caller);
}
void __HC_CmpCtrl_SetAOT(CCmpCtrl *cc) {
  if (AiwnClDebugCached())
    fprintf(stderr, "SET_AOT cc=%p\n", (void *)cc);
  cc->flags |= CCF_AOT_COMPILE;
}
/* one C CCmpCtrl is reused for every compile issued by a HolyC
   CCmpCtrl.  AOT-ness is a property of the *current* compilation, but
   __HC_CmpCtrl_SetAOT only ever sets it, so a compile-time-evaluation
   expression (default argument values, assembler immediates, LexExpression)
   that runs after an AOT compile inherited a latched AOT bit, emitted its body
   into the image bundle and returned a bundle index the build process then
   tried to call.  Mirror the HolyC side on every compile. */
void __HC_CmpCtrl_ClearAOT(CCmpCtrl *cc) {
  cc->flags &= ~CCF_AOT_COMPILE;
}


CCodeMiscRef *CodeMiscAddRef(CCodeMisc *misc, int32_t *addr) {
  CCodeMiscRef *ref;
  *(ref = A_CALLOC(sizeof(CCodeMiscRef), NULL)) = (CCodeMiscRef){
      .add_to = addr,
      .next = misc->refs,
  };
  misc->refs = ref;
  return ref;
}
void __HC_ICSetLock(CIRNode *l) {
  l->flags |= ICF_LOCK_EXPR;
}


void __HC_CodeMiscInterateThroughRefs(CCodeMisc *cm,
                                      void (*fptr)(void *addr, void *user_data),
                                      void *user_data) {
  CCodeMiscRef *refs = cm->refs;
  int old = SetWriteNP(1);
  while (refs) {
    FFI_CALL_TOS_2(fptr,
                   (int64_t)(uintptr_t)aiwn_publish_code_ptr(refs->add_to),
                   (int64_t)(uintptr_t)user_data);
    refs = refs->next;
  }
  SetWriteNP(old);
}
