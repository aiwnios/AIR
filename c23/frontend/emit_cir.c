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
  const Stmt *stmt; const char *label; CV mark;
  struct CRegion *parent,*next;
} CRegion;
typedef struct CDim { const Expr *expr; CV bound; struct CDim *next; } CDim;
typedef struct CTypeEval { const Expr *expr; struct CTypeEval *next; } CTypeEval;
typedef struct CHome {const Var *var;CV ptr,value;bool value_only,has_const;int64_t const_val;struct CHome *next;} CHome;
enum { C_HOME_INLINE=16,C_HOME_BLOCK=128 };
typedef struct CHomeBlock {struct CHomeBlock *next;CHome nodes[C_HOME_BLOCK];} CHomeBlock;
typedef struct {uintptr_t key;CHome *home;} CHomeEntry;
static inline int chome_less(CHomeEntry a,CHomeEntry b){return a.key<b.key;}
AIR_DEFINE_SORT(chome_sort,CHomeEntry,chome_less)
typedef struct CLabel {const char *name;CB block;bool defined;struct CLabel *next;} CLabel;
typedef struct CCase {const Stmt *s;CB block;bool shared_return;struct CCase *next;} CCase;
typedef struct CNamedControl {
  const Stmt *stmt; CB br,cont; CRegion *scope; struct CNamedControl *outer;
} CNamedControl;
typedef struct CAsmLink CAsmLink;
typedef struct CCallbacks CCallbacks;
enum { C_BYTE_MAP_LIMIT=8 };
typedef struct {const Var *fn;const char *name;} CByteMap;
typedef struct CSwitch {struct CSwitch *prev;CCase *cases,*def;} CSwitch;
typedef struct {
  CB end;
  CV slot;
  Type *type,*call_type;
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
  CirModule *m;CirFn *f;const Var *fn;CB block,brk,cont;bool ended;
  uint32_t cur_scope,san_break_scope,san_continue_scope;
  bool san_scope;
  CRegion *regions,*active,*breakregion,*contregion;CDim *dims;CTypeEval *typeofs;
  CNamedControl *named;
  const CInlineReturn *inline_return;
  const CInlineActive *inline_active;
  CCallbacks *callbacks;
  CByteMap *maps;
  unsigned inline_budget,dispatch_cost,inline_leaf_cost;
  CAsmLink *crossasm;CV cross_home[16];bool cross_named;
  unsigned unroll_budget,unroll_max_trip,peel_budget,trace_budget;
  CV frame,parent_frame;
  const Expr *allowed_setjmp;
  const Var *unroll_index;
  int64_t unroll_value;
  unsigned *asmserial;Type *i64,*u64,*u8,*ptr,*boolean,*sint;CHome *homes;CLabel *labels;CSwitch *sw;
  CHome *home_inline;
  CHomeBlock *home_blocks;
  unsigned home_inline_used,home_used;
  bool fn_escape_barrier;
  bool omit_zero_bitfield_bytes;
  const char *trace_zero_bitfield_bytes;
  size_t home_count,home_capacity,home_sorted;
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

static const char *linkname(const Var *v){const char *an=fe_var_asm_name(v);return an?an:v->name;}
/* Treat this definition and its call sites as opaque to each other. AIR
   does not clone/merge functions; the body-sensitive alternatives and
   private call-site facts below are the native IPA that needs a barrier. */
static bool csource_noipa(const Var *v){const FeAttrs *a=fe_var_attrs(v);return a&&a->noipa;}
static bool ctail_boundary(const Var *v){return (v->rare&&v->rare->has_musttail)||
  (v->kind==V_FUNCTION&&v->type->preserve_none);}
static bool cnoipa(const Var *v){return csource_noipa(v)||ctail_boundary(v);}
static CV ci(CL *c,CirInst i){
  if(c->ended)fe_error(i.loc,"internal: instruction after C IR terminator");
  if(c->block&&c->block<=c->f->len&&i.op!=CIR_JUMP&&i.op!=CIR_LABEL_MARK){
    CirBlock *b=&c->f->blocks[c->block-1];
    if(b->scope==UINT32_MAX){
      b->scope=c->cur_scope;
    }else if(b->scope!=c->cur_scope){
      b->scope=cir_scope_lca(c->f,b->scope,c->cur_scope);
      b->scope_mixed=1;
    }
  }
  return cir_push(c->f,c->block,i);
}
static CB cblock(CL *c){return cir_block(c->f);}
static void cplace(CL *c,CB b,SrcLoc at){
  if(!c->ended&&c->block)fe_error(at,"internal: C IR block lacks a terminator");
  c->block=b;c->ended=false;
}
static void cjump(CL *c,CB b,SrcLoc l){if(!c->ended){ci(c,(CirInst){.op=CIR_JUMP,.yes=b,.loc=l});c->ended=true;}}
static void cbranch(CL *c,CV v,CB yes,CB no,SrcLoc l){ci(c,(CirInst){.op=CIR_BRANCH,.a=v,.yes=yes,.no=no,.loc=l});c->ended=true;}
static void cret(CL *c,CV v,SrcLoc l){ci(c,(CirInst){.op=CIR_RETURN,.a=v,.loc=l});c->ended=true;}
static void ctrap(CL *c,SrcLoc l){ci(c,(CirInst){.op=CIR_UNREACHABLE,.loc=l});c->ended=true;}
static CV cv(CL *c,CirOp op,Type *t,CV a,CV b,SrcLoc at){
  CirType type=cir_type(t);
  if((op==CIR_LOAD||op==CIR_STORE||op==CIR_COPY)&&t->address_space)
    type.flags|=t->address_space==FE_ADDR_GS?CIR_SEG_GS:CIR_SEG_FS;
  return ci(c,(CirInst){.op=op,.type=type,.a=a,.b=b,.loc=at});
}
/* Defined with the shared AST reachability walk below. */
static bool live_may_emit_asm_stmt(const Stmt *s);
static bool cstmt_has_label(const Stmt *s){
  for(;s;s=s->next){
    if(s->kind==S_LABEL||s->kind==S_CASE||s->kind==S_DEFAULT||s->has_named_control||fe_stmt_label(s))return true;
    if(cstmt_has_label(fe_stmt_initial(s))||cstmt_has_label(s->body)||cstmt_has_label(fe_stmt_other(s)))return true;
  }
  return false;
}
/* Evaluate pure compile-time constant integer expressions using inlined
 * constant parameter bindings (CHome.has_const). Never evaluates any
 * expression with side effects, memory loads, or non-constant variables. */
static bool cstatic_eval_const_d(CL *c,const Expr *e,int64_t *out,unsigned depth){
  if(!e||!depth||!e->type||!fe_is_integer(e->type)||e->type->bits>64)return false;
  switch(e->kind){
  case X_INT:
    *out=(!e->type->uns&&e->type->bits==32)?(int32_t)e->integer:(int64_t)e->integer;
    return true;
  case X_VAR:{
    if(!e->var||!e->var->local)return false;
    CHome *h=cfind_home(c,e->var);
    if(!h||!h->has_const)return false;
    *out=h->const_val;
    return true;
  }
  case X_CAST:{
    int64_t a=0;
    if(!cstatic_eval_const_d(c,e->a,&a,depth-1))return false;
    if(fe_is_bool(e->type))*out=a!=0;
    else if(e->type->bits==32)*out=e->type->uns?(int64_t)(uint32_t)a:(int64_t)(int32_t)a;
    else if(e->type->bits==16)*out=e->type->uns?(int64_t)(uint16_t)a:(int64_t)(int16_t)a;
    else if(e->type->bits==8)*out=e->type->uns?(int64_t)(uint8_t)a:(int64_t)(int8_t)a;
    else *out=a;
    return true;
  }
  case X_NOT:{
    int64_t a=0;
    if(!cstatic_eval_const_d(c,e->a,&a,depth-1))return false;
    *out=!a;return true;
  }
  case X_EQ:case X_NE:case X_LT:case X_LE:case X_GT:case X_GE:
  case X_AND:case X_OR:case X_XOR:case X_ADD:case X_SUB:{
    int64_t a=0,b=0;
    if(!cstatic_eval_const_d(c,e->a,&a,depth-1)||!cstatic_eval_const_d(c,e->b,&b,depth-1))return false;
    bool u=e->a->type->uns||e->b->type->uns;
    switch(e->kind){
    case X_EQ:*out=a==b;break;
    case X_NE:*out=a!=b;break;
    case X_LT:*out=u?((uint64_t)a<(uint64_t)b):(a<b);break;
    case X_LE:*out=u?((uint64_t)a<=(uint64_t)b):(a<=b);break;
    case X_GT:*out=u?((uint64_t)a>(uint64_t)b):(a>b);break;
    case X_GE:*out=u?((uint64_t)a>=(uint64_t)b):(a>=b);break;
    case X_AND:*out=a&b;break;
    case X_OR:*out=a|b;break;
    case X_XOR:*out=a^b;break;
    case X_ADD:*out=(int64_t)((uint64_t)a+(uint64_t)b);break;
    case X_SUB:*out=(int64_t)((uint64_t)a-(uint64_t)b);break;
    default:return false;
    }
    return true;
  }
  case X_LAND:case X_LOR:{
    int64_t a=0,b=0;
    if(!cstatic_eval_const_d(c,e->a,&a,depth-1))return false;
    if(e->kind==X_LAND&&!a){*out=0;return true;}
    if(e->kind==X_LOR&&a){*out=1;return true;}
    if(!cstatic_eval_const_d(c,e->b,&b,depth-1))return false;
    *out=b!=0;return true;
  }
  case X_COND:{
    int64_t cond=0;
    if(!cstatic_eval_const_d(c,e->a,&cond,depth-1))return false;
    return cstatic_eval_const_d(c,cond?e->b:e->c,out,depth-1);
  }
  default:return false;
  }
}
static bool cstatic_eval_const(CL *c,const Expr *e,int64_t *out){
  return cstatic_eval_const_d(c,e,out,8);
}
static bool cconst_u64(CL *c,const Expr *e,CV v,uint64_t *out){
  if(e&&p_is_ice((Expr*)e)){*out=p_const(NULL,(Expr*)e);return true;}
  if(!v||!c->block)return false;
  const CirBlock *b=&c->f->blocks[c->block-1];
  for(unsigned hops=0;hops<3;hops++){
    bool found=false;
    for(size_t k=b->len;k>0&&b->len-k<32;){
      const CirInst *ins=&b->inst[--k];
      if(ins->id!=v)continue;
      if(ins->op==CIR_CONST){*out=ins->imm;return true;}
      if(ins->op==CIR_CAST&&ins->a){v=ins->a;found=true;break;}
      return false;
    }
    if(!found)break;
  }
  return false;
}
static CV cint(CL *c,Type *t,uint64_t n,SrcLoc at){return ci(c,(CirInst){.op=CIR_CONST,.type=cir_type(t),.imm=n,.loc=at});}
static CV cfloat(CL *c,Type *t,long double x,SrcLoc at){
  CirInst ins={.op=CIR_FCONST,.type=cir_type(t),.loc=at};
  if(t->bits==16){
    if(x!=0&&x!=1)fe_error(at,"unsupported synthesized binary16 constant");
    ins.imm=x==1?(t->float_family==FE_FLOAT_BF16?0x3f80:0x3c00):0;
  }else if(t->bits==32){
    float v=(float)x;uint32_t u=0;memcpy(&u,&v,4);ins.imm=u;
  }else if(t->bits==64){
    double v=(double)x;memcpy(&ins.imm,&v,8);
  }else if(t->bits==128){
    /* All synthesized floating constants here are the exact integers 0/1. */
    if(x!=0&&x!=1)fe_error(at,"unsupported synthesized binary128 constant");
    ins.hi=x==1?UINT64_C(0x3fff000000000000):0;
  }else{
    memcpy(&ins.imm,&x,8);
    uint16_t exp=0;memcpy(&exp,(const char *)&x+8,2);ins.hi=exp;
  }
  return ci(c,ins);
}
static CV ccast(CL *c,Type *s,CV v,Type *t,SrcLoc at){
  if(t->kind==TY_VOID)return 0;
  if(s->kind==TY_COMPLEX&&fe_is_bool(t))return ccomplex_truth(c,s,v,t,at);
  if(s->kind==TY_POSIT||t->kind==TY_POSIT)return cposit_cast(c,s,v,t,at);
  if(s==t||((s->kind==TY_ARRAY||s->kind==TY_FN||s->kind==TY_PTR)&&t->kind==TY_PTR)||(crecord(s)&&crecord(t)))return v;
  CirType a=cir_type(s),b=cir_type(t);if(a.kind==b.kind&&a.bits==b.bits&&a.flags==b.flags)return v;
  return cv(c,CIR_CAST,t,v,0,at);
}
static unsigned fn_vector_features(unsigned base,const FeAttrs *a);
static void check_vector_width(const Type *t,unsigned features,SrcLoc at);
static void check_vector_value(CL *c,const Type *t,SrcLoc at){
  if(t->kind==TY_VECTOR&&t->size>16)
    check_vector_width(t,fn_vector_features(c->m->x64_vector_base,fe_var_attrs(c->fn)),at);
}
static CV cload(CL *c,Type *t,CV ptr,SrcLoc at){
  check_vector_value(c,t,at);
  return cv(c,CIR_LOAD,t,ptr,0,at);
}
/* The shared marker describes a scalar access with a fixed width. Do not
   pass an entire volatile struct/union to ordinary CIR_COPY (which may
   choose SIMD or a libc memmove). Complex and vector semantics have their
   own lowering paths and are not changed here. */
static bool cvolatile_record(const Type *t){
  return t->is_volatile&&(t->kind==TY_STRUCT||t->kind==TY_UNION);
}
static void cstore(CL *c,Type *t,CV p,CV v,SrcLoc at){
  check_vector_value(c,t,at);
  if(cvolatile_record(t))fe_error(at,"whole volatile struct/union stores are not implemented");
  cv(c,crecord(t)||t->kind==TY_ARRAY?CIR_COPY:CIR_STORE,t,p,v,at);
}
static CV cptroff(CL *c,CV p,CV n,SrcLoc l){return cv(c,CIR_PTRADD,c->ptr,p,n,l);}
/* CIR_COPY carries top-level qualifiers only. Bound the member walk and
 * stop at pointers, whose pointees are outside the copied representation. */
static bool cplain_snapshot_type(const Type *t,unsigned *budget){
  if(!t||!*budget||t->incomplete||t->address_space||t->is_volatile||t->is_atomic)
    return false;
  --*budget;
  if(t->kind==TY_ARRAY)return cplain_snapshot_type(t->base,budget);
  if(t->kind==TY_STRUCT||t->kind==TY_UNION)
    for(const Field *f=t->fields;f;f=f->next)
      if(!cplain_snapshot_type(f->type,budget))return false;
  return true;
}
static CV ctmp(CL *c,Type *t,SrcLoc l){
  if(t->incomplete)fe_error(l,"incomplete type in fixed C IR local");
  size_t align=fe_vector_preferred_alignment(t);
  /* Apply the SysV array-variable minimum before the LLVM path erases
     automatic storage to bytes. Other emitters retain their old layout. */
  if(c->m->llvm_source_name&&t->kind==TY_ARRAY&&t->size>=16&&align<16)align=16;
  CirInst loc_inst={.op=CIR_LOCAL,.type=cir_type(c->ptr),.imm=t->size?t->size:1,.hi=align,.loc=l};
  if(t->kind==TY_STRUCT&&align==8&&
     ((c->m->sroa_record_snapshot&&t->size==24)||
      (c->m->pair_leaves&&t->size==16&&!c->inline_active&&!c->fn_escape_barrier))){
    unsigned budget=32;
    if(cplain_snapshot_type(t,&budget))loc_inst.subop|=CIR_LOCAL_PLAIN_RECORD;
  }
  if(c->m->sroa_word_copy_out&&!c->inline_active&&!c->fn_escape_barrier&&
     t->kind==TY_STRUCT&&
     ((t->size>=16&&t->size<=32&&align>=8)||
      (t->size==12&&align==4&&c->m->sroa_small_partitions))){
    unsigned budget=32;
    if(cplain_snapshot_type(t,&budget))loc_inst.subop|=CIR_LOCAL_PLAIN_WORD_RECORD;
  }
  CV id=(c->block>1&&!c->m->llvm_source_name)?cir_push_entry_local(c->f,loc_inst):ci(c,loc_inst);
  if(c->cur_scope&&!c->fn->has_nested)cir_set_local_scope(c->f,id,c->cur_scope);
  return id;
}
/* A private frame contains its parent link followed by addresses, not
   copies, of the enclosing automatic objects a nested body can use. */
static CV cframe_for(CL *c,const Var *owner,SrcLoc at){
  if(owner==c->fn&&c->frame)return c->frame;
  CV frame=c->parent_frame;
  for(const Var *f=fe_var_lexical_owner(c->fn);f&&frame;f=fe_var_lexical_owner(f)){
    if(f==owner)return frame;
    frame=cload(c,c->ptr,frame,at);
  }
  fe_error(at,"nested function's enclosing frame is not active");
}
static CV cframe_slot(CL *c,CV frame,unsigned slot,SrcLoc at){
  return cptroff(c,frame,cint(c,c->u64,(uint64_t)slot*c->ptr->size,at),at);
}
/* The authoritative stack retains binding lifetime and scope order, while
   the large-context index stores contiguous pointer-key/entry pairs.
   Compare uintptr_t keys (not relational comparisons on unrelated C
   pointers), and check exact Var identity when returning a binding.
   Equal keys are newest-first. The pending suffix is oldest-first and
   receives appended bindings without sorting until a lookup needs them. */
enum { C_HOME_VECTOR_THRESHOLD=64,C_HOME_SMALL_BATCH=8 };
static size_t chome_lower_bound(const CHomeEntry *entries,size_t n,uintptr_t key){
  size_t lo=0,hi=n;
  while(lo<hi){
    size_t i=lo+(hi-lo)/2;
    if(entries[i].key<key)lo=i+1;else hi=i;
  }
  return lo;
}
static void chome_reserve(CL *c,size_t n){
  if(n<=c->home_capacity)return;
  size_t cap=c->home_capacity?c->home_capacity:C_HOME_VECTOR_THRESHOLD*2;
  while(cap<n){
    if(cap>SIZE_MAX/2/sizeof(CHomeEntry))
      fe_error(c->fn->loc,"too many C IR home bindings");
    cap*=2;
  }
  CHomeEntry *p=realloc(c->home_entries,cap*sizeof(*p));
  if(!p)fe_error(c->fn->loc,"out of memory");
  c->home_entries=p;c->home_capacity=cap;
}
static void chome_activate(CL *c){
  chome_reserve(c,c->home_count);
  size_t i=0;
  /* AIR_SORT is stable: gather newest-to-oldest so equal keys preserve
     lexical binding precedence, including inline shadow bindings. */
  for(CHome *h=c->homes;h;h=h->next)
    c->home_entries[i++]=(CHomeEntry){(uintptr_t)h->var,h};
  chome_sort(c->home_entries,c->home_count);
  c->home_sorted=c->home_count;
}
static void chome_append(CL *c,CHome *h){
  ++c->home_count;
  if(!c->home_entries)return;
  chome_reserve(c,c->home_count);
  c->home_entries[c->home_count-1]=(CHomeEntry){(uintptr_t)h->var,h};
}
static void chome_flush(CL *c){
  size_t prefix=c->home_sorted,n=c->home_count;
  if(prefix==n)return;
  CHomeEntry *entries=c->home_entries;
  size_t tail=n-prefix;
  if(tail<=C_HOME_SMALL_BATCH){
    /* Incremental insertion of oldest-to-newest entries puts each new
       binding before any earlier equal key and leaves the pending suffix
       unchanged beyond the inserted entry. */
    for(size_t i=prefix;i<n;i++){
      CHomeEntry entry=entries[i];
      size_t at=chome_lower_bound(entries,i,entry.key);
      memmove(entries+at+1,entries+at,(i-at)*sizeof(*entries));
      entries[at]=entry;
    }
  }else{
    /* Sort only the append batch (newest-first for equal keys). Merge
       backward into the full vector, using scratch for the short suffix.
       On ties take the old prefix first at the back, preserving newest
       binding at the front. Prefix entries left over need not move. */
    for(size_t i=prefix,j=n-1;i<j;++i,--j){
      CHomeEntry tmp=entries[i];entries[i]=entries[j];entries[j]=tmp;
    }
    chome_sort(entries+prefix,tail);
    CHomeEntry small[64];
    CHomeEntry *scratch=tail<=64?small:malloc(tail*sizeof(*scratch));
    if(!scratch)fe_error(c->fn->loc,"out of memory");
    memcpy(scratch,entries+prefix,tail*sizeof(*scratch));
    size_t i=prefix,j=tail,k=n;
    while(j){
      if(i&&entries[i-1].key>=scratch[j-1].key)entries[--k]=entries[--i];
      else entries[--k]=scratch[--j];
    }
    if(scratch!=small)free(scratch);
  }
  c->home_sorted=n;
}
static void chome_restore(CL *c,CHome *outer,size_t outer_count){
  if(c->home_entries){
    size_t n=c->home_count;
    for(CHome *h=c->homes;h!=outer;h=h->next){
      if(n>c->home_sorted){
        /* Unsearched new entries are still in insertion order. */
        if(c->home_entries[n-1].home!=h)
          fe_error(c->fn->loc,"internal: C IR home append scope mismatch");
        --n;continue;
      }
      size_t at=chome_lower_bound(c->home_entries,n,(uintptr_t)h->var);
      if(at==n||c->home_entries[at].home!=h)
        fe_error(c->fn->loc,"internal: C IR home vector scope mismatch");
      memmove(c->home_entries+at,c->home_entries+at+1,(n-at-1)*sizeof(*c->home_entries));
      --n;--c->home_sorted;
    }
  }
  c->homes=outer;c->home_count=outer_count;
}
static CHome *cfind_home(CL *c,const Var *v){
  if(!c->home_entries&&c->home_count>=C_HOME_VECTOR_THRESHOLD)
    chome_activate(c);
  if(c->home_entries){
    chome_flush(c);
    size_t at=chome_lower_bound(c->home_entries,c->home_count,(uintptr_t)v);
    if(at<c->home_count&&c->home_entries[at].home->var==v)
      return c->home_entries[at].home;
    return NULL;
  }
  for(CHome *h=c->homes;h;h=h->next)if(h->var==v)return h;
  return NULL;
}
/* A NULL lookup result is meaningful: captured locals may live in a parent
   frame. Never retain this binding across a change to the inline scope. */
static CV chome_resolved(CL *c,const Var *v,const CHome *h){
  if(v->kind==V_GLOBAL_RSP)fe_error(v->loc,"reserved stack register has no object address");
  if(v->kind==V_FUNCTION&&fe_var_lexical_owner(v))
    fe_error(v->loc,"nested function '%s' can only be called directly",v->name);
  if(v->local){
    if(h){if(h->value_only)fe_error(v->loc,"internal: address requested for inline value");return h->ptr;}
    unsigned cslot=fe_var_capture_slot(v);
    if(cslot&&v->lexical_owner&&v->lexical_owner!=c->fn){
      CV frame=cframe_for(c,v->lexical_owner,v->loc);
      return cload(c,c->ptr,cframe_slot(c,frame,cslot,v->loc),v->loc);
    }
    fe_error(v->loc,"use of undeclared C IR local '%s'",v->name?v->name:"<unnamed>");
  }
  const FeAttrs *attrs=fe_var_attrs(v);
  uint8_t sym_subop=0;
  if(v->tls){
    bool vis_local=attrs&&(attrs->visibility==FE_VIS_HIDDEN||attrs->visibility==FE_VIS_INTERNAL);
    bool is_weak=attrs&&attrs->weak;
    bool custom_sec=attrs&&attrs->section;
    if(!is_weak&&!custom_sec&&(v->internal||v->defined||!v->external||vis_local))
      sym_subop=CIR_TLS_LOCAL_DEF;
  }else if(v->kind==V_FUNCTION&&v->type&&v->type->kind==TY_FN&&
           !v->type->vararg&&!v->type->ms_abi&&!v->type->preserve_none&&
           !(attrs&&(attrs->weak||attrs->returns_twice))){
    sym_subop=CIR_SYM_FUNC;
  }
  return ci(c,(CirInst){.op=v->tls?CIR_TLS_ADDR:CIR_SYMBOL,.type=cir_type(c->ptr),
                      .subop=sym_subop,.sym=linkname(v),.loc=v->loc});
}
static CV chome(CL *c,const Var *v){
  return chome_resolved(c,v,v->local?cfind_home(c,v):NULL);
}
static CHome *chome_alloc(CL *c){
  if(c->home_inline_used<C_HOME_INLINE)return &c->home_inline[c->home_inline_used++];
  if(!c->home_blocks||c->home_used==C_HOME_BLOCK){
    CHomeBlock *block=malloc(sizeof *block);
    if(!block)fe_error(c->fn->loc,"out of memory");
    block->next=c->home_blocks;c->home_blocks=block;c->home_used=0;
  }
  return &c->home_blocks->nodes[c->home_used++];
}
static void chome_dispose(CL *c){
  /* The authoritative binding stack and optional sorted index are private
     to this one lowering context. CIR stores the resolved IDs, not homes. */
  while(c->home_blocks){
    CHomeBlock *next=c->home_blocks->next;
    free(c->home_blocks);c->home_blocks=next;
  }
}
static void cbind_at(CL *c,Var *v,CV ptr){
  CHome *h=chome_alloc(c);*h=(CHome){.var=v,.ptr=ptr,.next=c->homes};c->homes=h;
  chome_append(c,h);
}
static void cbind_value(CL *c,Var *v,CV value){
  cbind_at(c,v,0);c->homes->value_only=true;c->homes->value=value;
}
static void cbind(CL *c,Var *v){
  CV ptr=ctmp(c,v->type,v->loc);cbind_at(c,v,ptr);
  if(!c->inline_active&&!c->fn_escape_barrier&&c->f&&c->f->len>0){
    /* Stamp declaration-level escape/scalar classification directly onto
     * CIR_LOCAL.subop so SROA, scoped_mem2reg, and AIR AA inherit it once.
     * Only pure non-aggregate scalars (ints, ptrs, floats) can safely carry
     * CIR_LOCAL_NO_ESCAPE: arrays decay implicitly and structs/unions can
     * escape without X_ADDR via array-member decay, CIR_BY_MEMORY call args,
     * sret slots, or CIR_COPY. */
    uint8_t flags=0;
    bool special=v->rare&&(v->rare->capture_slot||v->rare->register_name||
       v->rare->cleanup_fn||(v->rare->attrs&&v->rare->attrs->has_cleanup));
    if(v->cir_addr_taken||special){
      flags=CIR_LOCAL_ADDR_TAKEN;
    }else if(v->type&&(cdirect_scalar_type(v->type)||
             (v->type->kind==TY_FLOAT&&!v->type->is_volatile&&!v->type->is_atomic))){
      flags=CIR_LOCAL_NO_ESCAPE;
      if(cdirect_scalar_type(v->type)&&!v->type->is_volatile&&!v->type->is_atomic)
        flags|=CIR_LOCAL_SCALAR;
      if(!v->cir_mutated_or_addr)flags|=CIR_LOCAL_SINGLE_DEF;
    }
    CirBlock *eb=&c->f->blocks[0];
    for(size_t k=eb->len;k-->0;){
      if(eb->inst[k].id==ptr&&eb->inst[k].op==CIR_LOCAL){
        eb->inst[k].subop|=flags;
        if(special)eb->inst[k].subop&=~CIR_LOCAL_PLAIN_WORD_RECORD;
        break;
      }
    }
  }
  if(c->inline_active&&c->inline_active->callback_origin&&c->m->inline_residency){
    CirFn *f=c->f;
    if(f->ninline_homes==f->inline_home_cap){
      /* Inline node budgets bound this source-only list. Arena ownership
         matches the other transient frontend definition metadata. */
      size_t cap=f->inline_home_cap?2*f->inline_home_cap:8;
      if(cap>2048)return; /* optional provenance never changes lowering */
      CirId *ids=fe_alloc(cap*sizeof *ids);
      if(f->ninline_homes)memcpy(ids,f->inline_homes,f->ninline_homes*sizeof *ids);
      f->inline_homes=ids;f->inline_home_cap=cap;
    }
    f->inline_homes[f->ninline_homes++]=ptr;
  }
}
static void cbuild_frame(CL *c,const Type *ft){
  if(!c->fn->has_nested)return;
  SrcLoc at=c->fn->loc;
  c->frame=ci(c,(CirInst){.op=CIR_LOCAL,.type=cir_type(c->ptr),
    .imm=((uint64_t)fe_var_capture_count(c->fn)+1)*c->ptr->size,.hi=c->ptr->align,.loc=at});
  CV parent=c->parent_frame?c->parent_frame:cint(c,c->ptr,0,at);
  cstore(c,c->ptr,c->frame,parent,at);
  const Var *lists[]={ft->params,c->fn->locals};
  for(unsigned i=0;i<2;i++)for(const Var *v=lists[i];v;v=v->next){
    unsigned cslot=fe_var_capture_slot(v);
    if(cslot)
      cstore(c,c->ptr,cframe_slot(c,c->frame,cslot,at),chome(c,v),at);
  }
}

static CV cstring(CL *c,const Expr *e){
  return ci(c,(CirInst){.op=CIR_SYMBOL,.type=cir_type(c->ptr),.sym=cir_string_literal(c->m,e),.loc=e->loc});
}
static CV cbinary(CL *c,ExprKind k,Type *t,CV a,CV b,SrcLoc at){
  static const CirOp ops[]={[X_ADD]=CIR_ADD,[X_SUB]=CIR_SUB,[X_MUL]=CIR_MUL,[X_DIV]=CIR_DIV,
    [X_MOD]=CIR_MOD,[X_SHL]=CIR_SHL,[X_SHR]=CIR_SHR,[X_AND]=CIR_AND,[X_XOR]=CIR_XOR,[X_OR]=CIR_OR,
    [X_LT]=CIR_LT,[X_LE]=CIR_LE,[X_GT]=CIR_GT,[X_GE]=CIR_GE,[X_EQ]=CIR_EQ,[X_NE]=CIR_NE};
  if(k<X_ADD||k>X_NE)fe_error(at,"invalid binary C operation");
  return cv(c,ops[k],k>=X_LT?c->sint:t,a,b,at);
}
static CV cminus(CL *c,Type *t,CV a,CV b,SrcLoc l){return cbinary(c,X_SUB,t,a,b,l);}
static CV cequal(CL *c,Type *t,CV a,CV b,SrcLoc l){return cbinary(c,X_EQ,t,a,b,l);}
static CV cunary(CL *c,ExprKind k,Type *src,CV a,Type *t,SrcLoc l){
  if(k==X_NOT){CV truth=ccast(c,src,a,c->boolean,l);return cequal(c,c->boolean,truth,cint(c,c->boolean,0,l),l);}
  return cv(c,k==X_NEG?CIR_NEG:CIR_BNOT,t,a,0,l);
}
#include "emit_cir_inline.inc"
#include "emit_cir_callbacks.inc"
static CV calloca(CL *c,const Expr *n,SrcLoc at){
  c->f->has_alloca=true;
  CV bytes=ccast(c,n->type,cexpr(c,n),c->u64,at);
  return ci(c,(CirInst){.op=CIR_ALLOCA,.type=cir_type(c->ptr),.a=bytes,.loc=at});
}
/* SysV packs complex float in one SSE lane, complex double in two,
   and complex x87 in memory on input and ST0/ST1 on output. */
static bool complex_abi_supported(Type *t,Type *fn){
  if(t->kind!=TY_COMPLEX)return true;
  if(fn->ms_abi||!fn->prototype||fn->vararg)return false;
  Type *base=t->base;
  return (base->bits==32&&base->size==4)||(base->bits==64&&base->size==8)||
         (base->bits==80&&base->size==16);
}
static bool contains_vector128(const Type *t){
  if(t->kind==TY_VECTOR)return true;
  if(t->kind==TY_ARRAY)return contains_vector128(t->base);
  if(t->kind==TY_STRUCT||t->kind==TY_UNION)
    for(const Field *f=t->fields;f;f=f->next)
      if(contains_vector128(f->type))return true;
  return false;
}
/* A vector passed in registers is an ABI edge, unlike a local temporary or
 * a pointer. Refuse mismatched baseline/AVX/AVX512 call boundaries instead
 * of silently passing in YMM/ZMM where GCC would use a stack argument. */
static unsigned fn_vector_features(unsigned base,const FeAttrs *a){
  return a?(base&~a->vector_off)|a->vector_on:base;
}
static void check_vector_width(const Type *t,unsigned features,SrcLoc at){
  if(t->kind==TY_ARRAY){check_vector_width(t->base,features,at);return;}
  if(t->kind==TY_STRUCT||t->kind==TY_UNION){
    for(const Field *f=t->fields;f;f=f->next)check_vector_width(f->type,features,at);
    return;
  }
  if(t->kind!=TY_VECTOR)return;
  if((t->size==64&&!(features&(1u<<FE_XF_AVX512F)))||
     (t->size==32&&!(features&(1u<<FE_XF_AVX))))
    fe_error(at,"wide vector ABI requires %s on both sides of the call",t->size==64?"AVX512F":"AVX");
}
static void check_vector_abi(const Type *t,const Type *fn,bool result,bool llvm,SrcLoc at){
  if(!contains_vector128(t))return;
  if(!fn->prototype)fe_error(at,"native vectors require a fixed prototype");
  if(!fn->ms_abi)return;
  /* Raw vectors are indirect parameters under the default MS convention;
     this is not __vectorcall. GCC and Clang disagree on wide direct results
     for the Linux ms_abi attribute. Do not silently choose an incompatible
     shape. Packed aggregates and variadic MS calls need separate contracts. */
  if(llvm||fn->vararg||t->kind!=TY_VECTOR||
     (t->size!=16&&t->size!=32&&t->size!=64))
    fe_error(at,"native ms_abi vector edges require fixed raw-vector parameters");
  if(result&&t->size!=16)
    fe_error(at,"wide ms_abi vector return ABI differs between GCC and Clang");
}
/* A same-TU no-op can be called with the addresses of linker symbols
   which only exist when its configured body uses them. Do not treat
   interposable definitions or parameter-bound evaluation as no-ops. */
static bool cempty_call(CL *c,const Var *v,Type *ft,const Expr *args){
  const FeAttrs *va=fe_var_attrs(v);
  if(!v->body||v->inline_only||fe_var_link_alias(v)||cnoipa(v)||
     (!v->internal&&!c->m->kernel_image)||
     (va&&(va->weak||va->alias||va->returns_twice))||
     !ft->prototype||ft->vararg||ft->base->kind!=TY_VOID||
     !fe_types_compatible(ft,v->type,true))return false;
  if(v->body->kind!=S_BLOCK||v->body->body||v->body->next)return false;
  for(Var *p=v->type->params;p;p=p->next)
    if(!cinline_scalar(p->type)||p->type->is_volatile||p->type->is_atomic||
       p_is_vm(fe_var_declared_param_type(p)))return false;
  /* Admit only literals and simple address expressions. Any other input
     (including calls, volatile reads or VLA casts) keeps the whole call. */
  for(const Expr *arg=args;arg;arg=arg->next){
    const Expr *a=arg;
    while(a->kind==X_CAST&&(a->type->kind==TY_PTR||fe_is_integer(a->type))&&
          (!a->of_type||!p_is_vm(a->of_type)))a=a->a;
    if(a->kind==X_INT||a->kind==X_STRING)continue;
    if(a->kind==X_ADDR&&a->a->kind==X_VAR)continue;
    if(a->kind==X_VAR&&(a->type->kind==TY_ARRAY||a->type->kind==TY_FN))continue;
    return false;
  }
  return true;
}
static CV ccall(CL *c,const Expr *e){
  Type *ft=e->a->type;if(ft->kind==TY_PTR)ft=ft->base;
  if(ft->kind!=TY_FN)fe_error(e->loc,"call of a non-function in C IR");
  if(!complex_abi_supported(e->type,ft))fe_error(e->loc,"native complex function result ABI is not implemented");
  for(const Expr *p=e->b;p;p=p->next)if(!complex_abi_supported(p->type,ft))
    fe_error(p->loc,"native complex parameter ABI is not implemented");
  check_vector_abi(e->type,ft,true,!!c->m->llvm_source_name,e->loc);
  for(const Expr *p=e->b;p;p=p->next)check_vector_abi(p->type,ft,false,!!c->m->llvm_source_name,p->loc);
  const Expr *target=e->a;while(target->kind==X_CAST||target->kind==X_ADDR)target=target->a;
  const Var *direct=target->kind==X_VAR&&target->var->kind==V_FUNCTION?target->var:NULL;
  bool callback=false;
  if(!direct&&e->a->kind==X_VAR&&!c->inline_active&&ft->prototype&&!ft->vararg&&!ft->ms_abi){
    CCallback *p=ccallback_slot(c->callbacks,e->a->var);
    if(p&&p->target&&p->param->lexical_owner==c->fn&&
       fe_types_compatible(ft,fe_var_definition_type(p->target),false)){
      direct=p->target;callback=true;
    }
  }
  unsigned missing=direct?(direct->x64_isa&~c->fn->x64_isa):0;
  const FeAttrs *da=direct?fe_var_attrs(direct):NULL;
  const FeAttrs *caller=fe_var_attrs(c->fn);
  unsigned base=c->m->x64_vector_base;
  unsigned given=fn_vector_features(base,caller);
  unsigned want=fn_vector_features(base,da);
  if(!ft->ms_abi){
    unsigned shared=direct?(given&want):given;
    check_vector_width(e->type,shared,e->loc);
    for(const Expr *arg=e->b;arg;arg=arg->next)check_vector_width(arg->type,shared,arg->loc);
  }
  bool vector_mismatch=(want&~given)!=0;
  if(vector_mismatch&&direct&&direct->body&&da&&da->always_inline)fe_error(e->loc,"cannot inline '%s' into a function without its x86 target features",direct->name);
  if(missing&&direct->body&&da&&da->always_inline)
    fe_error(e->loc,"cannot inline '%s' into a function without the %s target option",direct->name,
             (missing&FE_X64_AES)?"aes":(missing&FE_X64_PCLMUL)?"pclmul":
             (missing&FE_X64_CRC32)?"crc32":(missing&FE_X64_BMI)?"bmi":(missing&FE_X64_FMA)?"fma":"bmi2");
  CInlinePlan inl;
  if(!ft->preserve_none&&!missing&&!vector_mismatch&&(cinline_plan(e,&inl)||cinline_native_plan(c,e,direct,callback,&inl)||
     ((c->m->inline_small||(c->m->kernel_image&&c->m->prune_orphan_statics&&c->f->section))&&
      cinline_forward_plan(e,&inl,c->m->inline_small))))return cinline_lower(c,e,&inl);
  CirInst i={.op=CIR_CALL,.type=cir_type(e->type),.loc=e->loc};
  if(ft->vararg||!ft->prototype)i.call_flags|=CIR_CALL_VARIADIC;
  if(c->m->llvm_source_name&&!ft->prototype)i.call_flags|=CIR_CALL_NO_PROTOTYPE;
  if(ft->ms_abi)i.call_flags|=CIR_CALL_MS_ABI;
  if(ft->preserve_none)i.call_flags|=CIR_CALL_PRESERVE_NONE;
  const Var *lexical_owner=NULL;
  size_t nfixed=0;
  if(cir_variadic(&i) && ft->prototype)
    for(const Var *param=ft->params;param;param=param->next)++nfixed;
  if(direct){
    const Var *callee=direct;
    lexical_owner=fe_var_lexical_owner(callee);
    if(!lexical_owner&&cempty_call(c,callee,ft,e->b))return 0;
    if(e->ordinary_alloca&&!callee->defined&&!callee->internal&&!fe_var_asm_name(callee)&&
       !(da&&(da->weak||da->alias)))
      return calloca(c,e->b,e->loc);
    i.sym=linkname(callee);
    if((da&&da->returns_twice)||cir_setjmp_symbol_arity(i.sym))
      i.call_flags|=CIR_CALL_RETURNS_TWICE;
    if(!lexical_owner&&callee->internal&&callee->body&&!cnoipa(callee)&&
       !(da&&(da->weak||da->alias))&&
       fe_types_compatible(ft,callee->type,true))
      i.call_flags|=CIR_CALL_PRIVATE_DIRECT;
  }
  else i.a=cexpr(c,e->a);
  size_t nargs=lexical_owner?1:0;
  for(const Expr *p=e->b;p;p=p->next)++nargs;
  if(direct&&!lexical_owner&&!c->m->freestanding_memory&&c->m->inline_small&&
     !direct->defined&&!direct->internal&&!fe_var_asm_name(direct)&&
     !(da&&(da->weak||da->alias))&&
     i.sym&&!strcmp(i.sym,"memcpy")&&nargs==3&&!cir_variadic(&i)){
    const Expr *e0=e->b,*e1=e0->next,*e2=e1->next;
    if(e0->type->kind==TY_PTR&&e1->type->kind==TY_PTR&&fe_is_integer(e2->type)){
      CV a=cexpr(c,e0),b=cexpr(c,e1),n=cexpr(c,e2);
      uint64_t sz=0;
      if(cconst_u64(c,e2,n,&sz)&&sz<=64){
        if(sz){
          CirType bytes={.kind=CIR_AGG,.size=(unsigned)sz,.align=1};
          ci(c,(CirInst){.op=CIR_COPY,.type=bytes,.a=a,.b=b,.loc=e->loc});
        }
        return e->type->kind==TY_VOID?0:ccast(c,e0->type,a,e->type,e->loc);
      }
      /* Size was not a compile-time constant: emit the ordinary memcpy call
         using the already-evaluated argument values. */
      CirCall *call=cir_call_alloc(3,0,true);
      call->args[0]=a;call->arg_types[0]=cir_type(e0->type);
      call->args[1]=b;call->arg_types[1]=cir_type(e1->type);
      call->args[2]=n;call->arg_types[2]=cir_type(e2->type);
      i.call=call;
      return ci(c,i);
    }
  }
  if(i.sym && (!strcmp(i.sym,"__air_va_start") || !strcmp(i.sym,"__air_va_copy") || !strcmp(i.sym,"__air_va_end"))){
    CirOp op=!strcmp(i.sym,"__air_va_start")?CIR_VA_START:
             !strcmp(i.sym,"__air_va_copy")?CIR_VA_COPY:CIR_VA_END;
    if(nargs!=(op==CIR_VA_COPY?2u:1u))fe_error(i.loc,"invalid number of va_list operands");
    /* Keep source argument evaluation order; CIR depends on the side effects. */
    CV a0=cexpr(c,e->b);
    CV b0=0;
    if(op==CIR_VA_COPY)b0=cexpr(c,e->b->next);
    return ci(c,(CirInst){.op=op,.loc=i.loc,.a=a0,.b=b0});
  }
  CirCall *call=cir_call_alloc(nargs,nfixed,true);
  size_t n=0;
  if(lexical_owner){call->args[n]=cframe_for(c,lexical_owner,i.loc);call->arg_types[n++]=cir_type(c->ptr);}
  for(const Expr *p=e->b;p;p=p->next){
    CV value=cexpr(c,p);
    if(ft->ms_abi&&p->type->kind==TY_VECTOR){
      /* MS specifies a pointer to a private argument, not a pointer to the
         source object. An unaligned-qualified source still needs a naturally
         aligned copy before a foreign callee can issue an aligned load. */
      Type natural=*p->type;natural.align=natural.size;
      CV home=ctmp(c,&natural,p->loc);
      cstore(c,p->type,home,value,p->loc);
      call->args[n]=home;call->arg_types[n++]=cir_type(c->ptr);
    }else{call->args[n]=value;call->arg_types[n++]=cir_type(p->type);}
  }
  if(c->m->llvm_source_name){
    bool aggregate=i.type.kind==CIR_AGG;
    for(size_t j=0;j<nargs;j++)aggregate|=call->arg_types[j].kind==CIR_AGG;
    if(aggregate){
      if(!call)call=fe_alloc(sizeof *call);
      uint32_t *shape=fe_alloc((nargs+1)*sizeof *shape);
      shape[0]=cir_llvm_shape(e->type);
      size_t j=lexical_owner?2:1;
      for(const Expr *p=e->b;p;p=p->next)shape[j++]=cir_llvm_shape(p->type);
      call->llvm_shape_index=cir_llvm_call_shapes(c->m,shape,nargs+1);
      free(shape);
    }
  }
  if(direct&&da&&da->heat==FE_HEAT_COLD){
    if(!call)call=fe_alloc(sizeof *call); /* annotated zero-argument call only */
    call->source_cold=true;
  }
  if(call)call->native_ieee_fma=direct&&direct->ieee_fma_builtin&&!callback&&ft==direct->type;
  i.call=call;
  return ci(c,i);
}
/* A known truth value does not imply the expression can be discarded:
   x() && 0, volatile_load || 1, and comma expressions still evaluate. */
static int cstatic_truth_depth(const Expr *e,unsigned calls){
  if(!e)return -1;
  if(e->kind==X_VAR&&e->var->native_truth)return e->var->native_truth==2;
  if(e->kind==X_COMMA)return cstatic_truth_depth(e->b,calls);
  if(e->kind==X_NOT){int a=cstatic_truth_depth(e->a,calls);return a<0?a:!a;}
  /* Widening integer conversions preserve zero/nonzero; narrowing may not. */
  if(e->kind==X_CAST&&fe_is_integer(e->type)&&fe_is_integer(e->a->type)&&
     (fe_is_bool(e->type)||e->type->bits>=e->a->type->bits))
    return cstatic_truth_depth(e->a,calls);
  if((e->kind==X_EQ||e->kind==X_NE)&&fe_is_integer(e->a->type)&&fe_is_integer(e->b->type)){
    /* Integer zero is unique after the usual arithmetic conversions.
       Two nonzero predicates alone do not prove their values equal. */
    int a=cstatic_truth_depth(e->a,calls),b=cstatic_truth_depth(e->b,calls);
    if(a>=0&&b>=0&&(!a||!b))return (e->kind==X_EQ)==(a==b);
  }
  if(e->kind==X_AND||e->kind==X_OR){
    /* Both operands still execute. A zero mask disables the result even
       when the masked value is volatile; a nonzero OR bit sets it. */
    int result=e->kind==X_OR;
    if(cstatic_truth_depth(e->b,calls)==result||
       cstatic_truth_depth(e->a,calls)==result)return result;
  }
  if(e->kind==X_LAND||e->kind==X_LOR){
    int stop=e->kind==X_LOR,a=cstatic_truth_depth(e->a,calls);
    if(a==stop)return stop;
    int b=cstatic_truth_depth(e->b,calls);
    return a>=0||b==stop?b:-1;
  }
  if(e->kind==X_COND){
    int a=cstatic_truth_depth(e->a,calls);
    if(a>=0)return a&&e->integer?1:cstatic_truth_depth(a?e->b:e->c,calls);
  }
  /* A call still runs, including its arguments and any variably modified
     parameters. Only its successor can be chosen here. Never infer a
     result from an interposable definition or an indirect/casted call. */
  if(calls&&e->kind==X_CALL&&fe_is_integer(e->type)){
    const Expr *target=e->a;
    if((target->kind==X_CAST||target->kind==X_ADDR)&&target->type->kind==TY_PTR&&
       target->a->type==target->type->base)target=target->a;
    if(target->kind==X_VAR&&target->var->kind==V_FUNCTION){
      const Var *v=target->var;
      const Stmt *r=v->body&&v->body->kind==S_BLOCK?v->body->body:NULL;
      const FeAttrs *va=fe_var_attrs(v);
      if(v->internal&&v->inline_hint&&!fe_var_link_alias(v)&&!cnoipa(v)&&
         !(va&&(va->weak||va->alias))&&r&&
         fe_types_compatible(e->type,v->type->base,false)){
        /* A selected entry guard may return before any remaining statements.
           We infer only the return's truth; evaluate the complete call (and
           therefore guard side effects) as usual. */
        if(r->kind==S_IF){
          int branch=cstatic_truth_depth(r->expr,calls-1);
          if(branch<0)return -1;
          r=branch?r->body:r->other;
          if(r&&r->kind==S_BLOCK)r=r->body;
        }
        if(r&&r->kind==S_RETURN&&!r->next)
          return cstatic_truth_depth(r->expr,calls-1);
      }
    }
  }
  bool result;
  return p_try_integer_truth((Expr*)e,&result)?result:-1;
}
static int cstatic_truth(const Expr *e){return cstatic_truth_depth(e,4);}
static void ctest_known(CL *c,const Expr *e,CV value,CB yes,CB no,SrcLoc at){
  int truth=cstatic_truth(e);
  /* The comparison was already evaluated. Only select its successor,
     including when it is one operand of a short-circuit expression. */
  if(truth<0&&c->m->inline_constant_dispatch&&c->inline_active&&
     c->inline_active->plan->native&&!c->inline_active->callback_origin&&
     (e->kind==X_EQ||e->kind==X_NE)){
    uint32_t a,b;
    if(cinline_dispatch_key(c,e->a,&a)&&cinline_dispatch_key(c,e->b,&b)){
      truth=(a==b)==(e->kind==X_EQ);
      c->f->constant_tests++;
    }
  }
  if(truth>=0)cjump(c,truth?yes:no,at);
  else {
    /* Only follow casts which preserve zero versus nonzero. No arithmetic
       inference and no additional evaluation of the controlling expression. */
    const Expr *q=e;
    while(!q->source_truth&&q->kind==X_CAST&&fe_is_integer(q->a->type)&&
          fe_is_integer(q->type)&&(q->type->kind==TY_BOOL||q->type->bits>=q->a->type->bits))q=q->a;
    /* Scalar C comparisons produce int 0 or 1, including floating and
       pointer predicates. Branch on the evaluated result itself rather than
       building a second comparison against zero to materialize _Bool.
       Keep the normal conversion for every other source expression. */
    bool compared=c->m->logical_value_chains && e->type->kind==TY_INT &&
      e->type->bits==32 && e->kind>=X_LT && e->kind<=X_NE;
    ci(c,(CirInst){.op=CIR_BRANCH,.a=compared?value:ccast(c,e->type,value,c->boolean,at),
       .yes=yes,.no=no,.source_truth=q->source_truth,.loc=at});c->ended=true;
  }
}
#include "emit_cir_vla.inc"
#include "emit_cir_expr.inc"
static void czero_widths(CL *c,Type *t,CV p,SrcLoc at,bool vol){
  for(unsigned i=0;i<t->size;){
    unsigned z=t->size-i;z=z>=8?8:z>=4?4:z>=2?2:1;
    Type *word=fe_integer(z*8,true,3);
    if(vol){Type *q=fe_alloc(sizeof(*q));*q=*word;q->is_volatile=true;word=q;}
    CV q=i?cptroff(c,p,cint(c,c->i64,i,at),at):p;
    cstore(c,word,q,cint(c,word,0,at),at);i+=z;
  }
}
static void czero(CL *c,Type *t,CV p,SrcLoc at){czero_widths(c,t,p,at,false);}
typedef struct CInitOnce {
  const Expr *expr;CV value;struct CInitOnce *next;
} CInitOnce;
static void cinit_inner(CL *,Type *,CV,const Expr *,CInitOnce **);
static CV cinit_value(CL *c,Type *t,const Expr *e,CInitOnce **cache){
  const Expr *key=fe_expr_range_init(e);
  if(!key)return cexpr(c,e);
  for(CInitOnce *a=*cache;a;a=a->next)if(a->expr==key)return a->value;
  CV value;
  if(t->kind==TY_ARRAY||crecord(t)){
    /* Snapshot the semantic value, not a pointer to an authored object
       which a different initializer expression could still mutate. */
    value=ctmp(c,t,key->loc);
    cinit_inner(c,t,value,key,cache);
  }else value=cexpr(c,key);
  CInitOnce *entry=fe_alloc(sizeof(*entry));
  *entry=(CInitOnce){key,value,*cache};*cache=entry;
  return value;
}
static void cinit_inner(CL *c,Type *t,CV p,const Expr *e,CInitOnce **cache){
  if(e->has_range_init){cstore(c,t,p,cinit_value(c,t,e,cache),e->loc);return;}
  /* A local string-initialized array compound literal has its own
     writable object. The AST's object wrapper contains a whole-array
     string payload with the exact array type, not an element initializer. */
  if(t->kind==TY_ARRAY&&e->kind==X_INIT_LIST&&e->a&&fe_expr_index(e->a)==0&&
     e->a->kind==X_STRING&&!e->a->next&&e->a->type==t)e=e->a;
  if(e->kind==X_STRING&&t->kind==TY_ARRAY){czero(c,t,p,e->loc);
    for(size_t j=0;j<t->size&&j<e->len;j++){
      CV dst_p=cptroff(c,p,cint(c,c->i64,j,e->loc),e->loc);
      CV val_b=cint(c,c->u8,(unsigned char)e->str_bytes[j],e->loc);
      cstore(c,c->u8,dst_p,val_b,e->loc);
    }return;}
  /* The destination is already the by-value join: don't allocate a
     second record just to copy it here after both source arms meet. */
  if(csmall_record_cond(c,t,e)){
    CB yes=cblock(c),no=cblock(c),end=cblock(c);
    ccondition(c,e->a,yes,no,e->loc);cplace(c,yes,e->b->loc);
    cstore(c,t,p,cexpr(c,e->b),e->b->loc);cjump(c,end,e->loc);
    cplace(c,no,e->c->loc);cstore(c,t,p,cexpr(c,e->c),e->c->loc);
    cjump(c,end,e->loc);cplace(c,end,e->loc);return;
  }
  if(e->kind!=X_INIT_LIST){cstore(c,t,p,cexpr(c,e),e->loc);return;}
  if(t->kind==TY_COMPLEX){
    if(e->a)cinit_inner(c,t,p,e->a,cache);
    else czero(c,t,p,e->loc);
    return;
  }
  if(t->kind!=TY_ARRAY&&!crecord(t)){
    if(!e->a){
      /* Zero-initialized float subobjects carry their float literal op, not
         integer CONST with an f32/f64/f80 type (important for x87 legalization). */
      CV zero=t->kind==TY_FLOAT?cfloat(c,t,0,e->loc):cint(c,t,0,e->loc);
      cstore(c,t,p,zero,e->loc);
    }
    else cinit_inner(c,t,p,e->a,cache);
    return;
  }
  czero(c,t,p,e->loc);
  for(const Expr *x=e->a;x;x=x->next){
    size_t xi=fe_expr_index(x);
    if(t->kind==TY_ARRAY||t->kind==TY_VECTOR){CV dst=cptroff(c,p,cint(c,c->i64,xi*t->base->size,x->loc),x->loc);
      cinit_inner(c,t->base,dst,x,cache);}
    else{
      Field *f;
      if(t->kind==TY_UNION){
        f=e->field;
        if(!f){f=t->fields;while(f&&fe_field_is_padding(f))f=f->next;}
      }else{
        f=t->fields;
        for(size_t k=0;k<xi&&f;k++)f=f->next;
      }
      if(!f)fe_error(x->loc,"excess record initializer");
      if(fe_field_is_padding(f))continue;
      CV dst=cptroff(c,p,cint(c,c->i64,f->offset,x->loc),x->loc);
      if(f->bit_width){Expr lhs={.kind=X_FIELD,.type=f->type,.field=f,.loc=x->loc};cwrite(c,&lhs,dst,cinit_value(c,f->type,x,cache));}
      else cinit_inner(c,f->type,dst,x,cache);
    }
  }
}
static void cinit(CL *c,Type *t,CV p,const Expr *e){
  CInitOnce *cache=NULL;
  cinit_inner(c,t,p,e,&cache);
}
static bool cvolatile_storage(Type *t){
  if(t->is_volatile)return true;
  if(t->kind==TY_ARRAY)return cvolatile_storage(t->base);
  if(crecord(t))for(Field *f=t->fields;f;f=f->next)if(cvolatile_storage(f->type))return true;
  return false;
}
static void cauto_clear(CL *c,CV p,CV bytes,bool vol,SrcLoc at){
  CB done=cblock(c);
  cmemloop(c,p,cint(c,c->u8,0,at),bytes,true,false,vol,at,done);
  cplace(c,done,at);
}
/* Only source scopes without arbitrary labels/entries participate. Mark
   after cleanup effects, and reopen on each ordinary declaration execution. */
static void csan_scope_leave(CL *c,uint32_t target,SrcLoc l){
  if(!c->san_scope||c->ended)return;
  for(uint32_t scope=c->cur_scope;scope&&scope!=target;scope=c->f->scope_parent[scope]){
    size_t n=c->f->blocks[0].len;
    for(size_t k=0;k<n;++k){const CirInst i=c->f->blocks[0].inst[k];
      if(i.op==CIR_LOCAL&&(i.subop&CIR_LOCAL_SAN_SCOPE)&&i.id<c->f->local_scope_cap&&c->f->local_scope[i.id]==scope)
        cir_asan_scope_marker(c->f,c->block,i.id,i.imm,true,l);
    }
  }
}
static void cdecl(CL *c,const Stmt *s){
  Var *v=s->var;if(!v||v->native_immediate_alias)return;
  /* Explicit declarator bounds precede the initializer. Inferred pointers
     get their bounds from the expression, whose own scope can contain the
     declarations that compute and capture those bounds. */
  if(!v->inferred_vm)ccapture(c,v->type);
  if(!v->local||v->kind!=V_OBJECT)return;
  CHome *home=(c->inline_active||v->cir_direct_scalar)?cfind_home(c,v):NULL;
  if(home&&home->value_only){
    CV value=cexpr(c,v->initializer);
    home->value=ccast(c,v->initializer->type,value,v->type,v->loc);
    return;
  }
  if(cvla(v->type)){
    CV bytes,object=cvla_object(c,s,v->type,&bytes);
    cbind_at(c,v,object);
    if(v->initializer&&(v->initializer->kind!=X_INIT_LIST||v->initializer->a))
      fe_error(v->loc,"variable length arrays require an empty initializer");
    if(v->initializer||v->auto_zero)cauto_clear(c,object,bytes,cvolatile_storage(v->type),v->loc);
  }else{
    if(c->cur_scope&&!c->fn->has_nested&&!(v->rare&&v->rare->capture_slot)){
      CV ptr=chome(c,v);
      if(ptr){cir_set_local_scope(c->f,ptr,c->cur_scope);
        if(c->san_scope&&v->type->size){
          for(size_t k=0;k<c->f->blocks[0].len;++k){CirInst *i=&c->f->blocks[0].inst[k];
            if(i->op==CIR_LOCAL&&i->id==ptr){i->subop|=CIR_LOCAL_SAN_SCOPE;cir_asan_scope_marker(c->f,c->block,ptr,v->type->size,false,v->loc);break;}
          }
        }
      }
    }
    if(v->initializer){
      cinit(c,v->type,chome(c,v),v->initializer);
      if(v->inferred_vm)ccapture(c,v->type);
    }else if(v->auto_zero&&v->type->size){
      CV object=chome(c,v);bool vol=cvolatile_storage(v->type);
      if(v->type->size<=128)czero_widths(c,v->type,object,v->loc,vol);
      else cauto_clear(c,object,cint(c,c->u64,v->type->size,v->loc),vol,v->loc);
    }
  }
  if(fe_var_cleanup_fn(v)&&!cvla(v->type))(void)center_lifetime(c,s);
}
static bool clvalue(const Expr *e){
  switch(e->kind){case X_VAR:case X_DEREF:case X_INDEX:case X_FIELD:case X_INIT_LIST:return true;default:return false;}
}
static bool casm_decays_input(const char *constraint){
  /* Register/address values and tied input values undergo ordinary C
     array and function conversion. Pure memory constraints still name
     the original object, not memory holding a temporary pointer. */
  return (*constraint>='0'&&*constraint<='9')||*constraint=='['||
         strpbrk(constraint,"rqQabcdSDpg")!=NULL;
}
static bool casm_gpr_only(const char *constraint){
  return *constraint&&constraint[strspn(constraint,"rqQabcdSD")]=='\0';
}
static bool casm_ordinary_storage(const Type *t){
  if(t->is_volatile||t->is_atomic||t->address_space)return false;
  if(t->kind==TY_ARRAY)return casm_ordinary_storage(t->base);
  if(t->kind==TY_STRUCT||t->kind==TY_UNION)
    for(const Field *f=t->fields;f;f=f->next)
      if(!casm_ordinary_storage(f->type))return false;
  return true;
}
static bool casm_ordinary_record_value(const Expr *e){
  if(!casm_ordinary_storage(e->type))return false;
  /* A record rvalue can still denote its source storage in CIR even if
     its result type no longer carries the source lvalue's qualifiers. */
  switch(e->kind){
  case X_FIELD:case X_CAST:case X_STMT_EXPR:return !e->a||casm_ordinary_record_value(e->a);
  case X_ASSIGN:case X_COMMA:return casm_ordinary_record_value(e->b);
  case X_COND:return casm_ordinary_record_value(e->b)&&casm_ordinary_record_value(e->c);
  default:return true;
  }
}
static const char *const cross_regs[]={
  "rax","rcx","rdx","rbx","rsp","rbp","rsi","rdi",
  "r8","r9","r10","r11","r12","r13","r14","r15"
};
static CV casm_full(CL *c,const Stmt *s,const CInlinePlan *inl,const char *text,
                    unsigned inputs,unsigned outputs,unsigned writes){
  const FeAsm *a=s->assembly;CirAsm *o=fe_alloc(sizeof(*o));
  *o=(CirAsm){.text=text?text:a->text,.extended=a->extended,.is_volatile=a->is_volatile,.clobbers=a->clobbers,.labels=a->labels,
    .label_spellings=a->label_spellings,.serial=++*c->asmserial};
  for(FeAsmArg *p=a->outputs;p;p=p->next)++o->nops;
  for(FeAsmArg *p=a->inputs;p;p=p->next)++o->nops;
  unsigned state=inputs|outputs;
  for(unsigned r=0;r<16;r++)if(state&(1u<<r))o->nops++;
  o->ops=o->nops?fe_alloc(sizeof(*o->ops)*o->nops):NULL;size_t j=0;
  for(int isout=1;isout>=0;--isout)for(FeAsmArg *p=isout?a->outputs:a->inputs;p;p=p->next){
    const Expr *e=p->expr;
    if(!isout&&casm_decays_input(p->constraint))e=p_value((Expr*)e);
    CirAsmOperand *item=&o->ops[j++];
    *item=(CirAsmOperand){.name=p->name,.constraint=p->constraint,.type=cir_type(e->type),.output=!!isout,
      .fixed_register=e->kind==X_VAR?fe_var_register_name(e->var):NULL};
    if(!isout&&casm_gpr_only(item->constraint)&&
       (e->type->kind==TY_STRUCT||e->type->kind==TY_UNION)){
      /* GCC's small record inputs use one integer register containing
         the object's bytes, regardless of its SysV call classification.
         CIR record expressions already yield their storage address, so
         stage a single unsigned load of exactly the object size. */
      unsigned n=e->type->size;
      if(n!=1&&n!=2&&n!=4&&n!=8)
        fe_error(e->loc,"asm register input record must be 1, 2, 4, or 8 bytes");
      if(!casm_ordinary_record_value(p->expr))
        fe_error(e->loc,"volatile, atomic, or named-address-space record asm register inputs are unsupported");
      item->type=cir_type(fe_integer(n*8,true,n==8?4:n==4?3:n==2?2:1));
      item->address=cexpr(c,e);
      continue;
    }
    if(e->kind==X_VAR&&e->var->kind==V_GLOBAL_RSP){
      item->fixed_register=NULL;
      item->stack_pointer=true;
      continue;
    }
    if(inl && inl->immediate[j-1]){
      Expr *constant=inl->immediate[j-1];
      if(!strcmp(item->constraint,"i")&&
         cir_static_asm_address(c->m,constant,&item->symbol,&item->addend))continue;
      item->integer_const=true;item->imm=p_const(NULL,constant);
      continue;
    }
    if(e->kind==X_FIELD && e->field->bit_width && isout)fe_error(e->loc,"asm output bit-fields not implemented");
    if(!isout&&!strcmp(item->constraint,"i")&&
       cir_static_asm_address(c->m,(Expr*)e,&item->symbol,&item->addend))continue;
    if(!isout&&p_is_ice((Expr*)e)){item->integer_const=true;item->imm=p_const(NULL,(Expr*)e);}
    if(clvalue(e)&&!(e->kind==X_FIELD&&e->field->bit_width))item->address=caddr(c,e);
    else if(!isout&&fe_is_integer(e->type)&&e->type->bits>64&&!strcmp(item->constraint,"g")){
      /* The generic constraint permits a memory operand; this wide
         rvalue cannot use an x86 GPR or a native-width immediate. */
      CV value=cexpr(c,e);
      item->address=ctmp(c,e->type,e->loc);
      cstore(c,e->type,item->address,value,e->loc);
    }
    else if(!isout)item->value=cexpr(c,e);
    else fe_error(e->loc,"asm output must designate an object");
  }
  if(writes&~state){
    o->clobbers=(Strs){0};
    for(size_t n=0;n<a->clobbers.len;n++)fe_strpush(&o->clobbers,a->clobbers.data[n]);
    for(unsigned r=0;r<16;r++)if((writes&~state)&(1u<<r))fe_strpush(&o->clobbers,cross_regs[r]);
  }
  for(unsigned r=0;r<16;r++)if(state&(1u<<r)){
    unsigned mask=1u<<r;
    bool read=(inputs&mask)!=0,write=(outputs&mask)!=0;
    CirAsmOperand *op=&o->ops[j++];
    *op=(CirAsmOperand){.constraint=write?(read?"+r":"=r"):"r",.fixed_register=cross_regs[r],
      .type=cir_type(c->u64),.output=write,.address=c->cross_home[r]};
  }
  CirType selector=o->labels.len?cir_type(fe_integer(32,true,3)):(CirType){0};
  return ci(c,(CirInst){.op=CIR_ASM,.type=selector,.asm_data=o,.loc=s->loc});
}
static CV casm_with_immediates(CL *c,const Stmt *s,const CInlinePlan *inl){
  return casm_full(c,s,inl,NULL,0,0,0);
}
static CV casm(CL *c,const Stmt *s){return casm_with_immediates(c,s,NULL);}
#include "emit_cir_cross_asm.inc"
#include "emit_cir_stmt.inc"

#include "emit_cir_local_truth.inc"
#include "emit_cir_live.inc"
static void cdead_mark(bool *live,CB *queue,size_t *tail,CB id){
  if(!live[id]){live[id]=true;queue[(*tail)++]=id;}
}
/* A sequence of ordinary extended-asm instructions cannot define an ELF
   symbol, switch sections or supply an alternate entry. Inspect each complete
   statement: never let one recognized mnemonic bless a following directive,
   label, assembler macro or branch. Only used for CFG-proven dead blocks. */
static bool cdiscardable_dead_asm(const CirAsm *a){
  if(!a||a->labels.len)return false;
  /* A standalone x86 trap has no operands, labels or object-level side
     effects. In particular, debug macros often use the basic asm spelling.
     Match the entire fragment; "int3; .pushsection ..." is still opaque. */
  if(!a->nops){
    const char *p=a->text+strspn(a->text," \t\r\n");
    size_t n=strcspn(p," \t\r\n"),end=n+strspn(p+n," \t\r\n");
    if(!p[end]&&((n==4&&!memcmp(p,"int3",4))||(n==3&&!memcmp(p,"ud2",3))))return true;
  }
  if(!a->extended)return false;
  static const char *const ops[]={"lea","mov","add","sub","sbb","and","or","xor","cmp","test"};
  const char *p=a->text;
  for(;;){
    p+=strspn(p," \t;\n");
    if(!*p)return true; /* also handles an unreachable compiler barrier */
    size_t n=strspn(p,"abcdefghijklmnopqrstuvwxyz");
    if(!n||(p[n]!=' '&&p[n]!='\t'))return false;
    bool known=false;
    for(size_t i=0;i<sizeof(ops)/sizeof(*ops);i++){
      size_t k=strlen(ops[i]);
      if((n==k||(n==k+1&&strchr("bwlq",p[k])))&&!memcmp(p,ops[i],k)){known=true;break;}
    }
    if(!known)return false;
    p+=n;
    p+=strspn(p,"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789_%.$,+-()[]* \t");
    if(*p&&*p!=';'&&*p!='\n')return false;
  }
}
static CB cdead_root(CB *parent,CB x){
  while(parent[x]!=x){parent[x]=parent[parent[x]];x=parent[x];}
  return x;
}
static void cdead_join(CB *parent,CB a,CB b){
  if(a&&b&&parent[a]&&parent[b])parent[cdead_root(parent,a)]=cdead_root(parent,b);
}
static void cdead_dep(CB *parent,bool *seed,CB *producer,CB user,CV operand){
  CB def=producer[operand];
  if(!def||!parent[def])return;
  if(parent[user])cdead_join(parent,user,def);else seed[def]=true;
}
/* Treat opaque asm as an object-level root, not as evidence that *every*
   dead path is externally reachable. Keep its whole dead component, including
   predecessors, successors and shared CIR value definitions. A return/join
   in live code does not connect two otherwise independent dead regions. */
static void ckeep_asm_components(CirFn *f,bool *live){
  CB *parent=fe_alloc((f->len+1)*sizeof(*parent));
  CB *producer=fe_alloc(f->next_id*sizeof(*producer));
  bool *seed=fe_alloc((f->len+1)*sizeof(*seed));
  for(CB j=1;j<=f->len;j++){
    if(!live[j])parent[j]=j;
    CirBlock *b=&f->blocks[j-1];
    for(size_t k=0;k<b->len;k++)if(b->inst[k].id)producer[b->inst[k].id]=j;
  }
  for(CB j=1;j<=f->len;j++){
    CirBlock *b=&f->blocks[j-1];
    for(size_t k=0;k<b->len;k++){
      const CirInst *i=&b->inst[k];
      if(i->op==CIR_JUMP||i->op==CIR_BRANCH)cdead_join(parent,j,i->yes);
      if(i->op==CIR_BRANCH)cdead_join(parent,j,i->no);
      if(i->op==CIR_SWITCH){
        const CirSwitch *d=i->dispatch;
        cdead_join(parent,j,d->fallback);
        for(size_t n=0;n<d->count;n++)cdead_join(parent,j,d->cases[n].target);
      }
      cdead_dep(parent,seed,producer,j,i->a);cdead_dep(parent,seed,producer,j,i->b);
      for(size_t n=0;n<cir_nargs(i);n++)cdead_dep(parent,seed,producer,j,cir_arg(i,n));
      if(i->op==CIR_ASM){
        if(!live[j]&&!cdiscardable_dead_asm(i->asm_data))seed[j]=true;
        for(size_t n=0;n<i->asm_data->nops;n++){
          cdead_dep(parent,seed,producer,j,i->asm_data->ops[n].address);
          cdead_dep(parent,seed,producer,j,i->asm_data->ops[n].value);
        }
      }
    }
  }
  for(CB j=1;j<=f->len;j++)if(seed[j])seed[cdead_root(parent,j)]=true;
  for(CB j=1;j<=f->len;j++)if(parent[j]&&seed[cdead_root(parent,j)])live[j]=true;
  free(parent);free(producer);free(seed);
}
static void cprune_unreachable(CirFn *f){
  bool *live=fe_alloc((f->len+1)*sizeof(*live));
  CB *queue=fe_alloc((f->len+1)*sizeof(*queue));
  size_t head=0,tail=0;
  cdead_mark(live,queue,&tail,1);
  /* Computed gotos may enter address-taken labels independently of a
     structured predecessor. Keep their entire reachable continuation. */
  for(size_t j=0;j<f->len;j++)if(f->blocks[j].len&&f->blocks[j].inst[0].op==CIR_LABEL_MARK)
    cdead_mark(live,queue,&tail,(CB)j+1);
  while(head<tail){
    const CirBlock *b=&f->blocks[queue[head++]-1];
    if(!b->len){free(live);free(queue);return;} /* malformed CIR diagnosed by its normal verifier */
    const CirInst *term=&b->inst[b->len-1];
    if(term->op==CIR_JUMP||term->op==CIR_BRANCH)cdead_mark(live,queue,&tail,term->yes);
    if(term->op==CIR_BRANCH)cdead_mark(live,queue,&tail,term->no);
    if(term->op==CIR_SWITCH){
      const CirSwitch *d=term->dispatch;
      cdead_mark(live,queue,&tail,d->fallback);
      for(size_t n=0;n<d->count;n++)cdead_mark(live,queue,&tail,d->cases[n].target);
    }
  }
  /* Naked assembly can leave symbols/sections needed by other fragments.
     Do not infer the absence of that contract from ordinary CFG edges. */
  bool opaque=false;
  for(size_t j=0;j<f->len&&!opaque;j++)if(!live[j+1])for(size_t k=0;k<f->blocks[j].len;k++)
    if(f->blocks[j].inst[k].op==CIR_ASM&&
       !cdiscardable_dead_asm(f->blocks[j].inst[k].asm_data)){opaque=true;break;}
  if(opaque)ckeep_asm_components(f,live);
  for(size_t j=0;j<f->len;j++)if(!live[j+1]){
    CirBlock *b=&f->blocks[j];
    if(!b->len)continue;
    b->inst[0]=(CirInst){.op=CIR_UNREACHABLE,.loc=b->inst[0].loc};b->len=1;
  }
  free(live);free(queue);
}
#include "emit_cir_terminal_return.inc"
#include "emit_cir_link_live.inc"
#include "emit_cir_private_bool.inc"
#include "emit_cir_init_sections.inc"
#include "emit_cir_const_bytes.inc"
/* Only source definitions can supply this fact. It says nothing about
   arbitrary derived pointers or other contexts the function can call. */
static bool crestrict_byte_param(const Var *v,bool read){
  const Type *t=fe_var_declared_param_type(v);
  if(!t||t!=v->type||t->kind!=TY_PTR||!t->is_restrict||t->is_const||
     t->is_volatile||t->is_atomic||t->address_space)return false;
  t=t->base;
  return t&&t->kind==TY_INT&&t->bits==8&&t->size==1&&t->rank==1&&t->uns&&
         !t->is_plain_char&&!t->is_volatile&&!t->is_atomic&&!t->address_space&&
         (read||!t->is_const);
}
static bool crestrict_byte_pair(const Var *v,const Type *ft){
  if(fe_var_lexical_owner(v)||ft->old_style||ft->vararg||ft->base->kind!=TY_VOID)return false;
  const Stmt *body=v->body&&v->body->kind==S_BLOCK?v->body->body:NULL;
  if(!body||body->kind!=S_FOR)return false;
  if(body->next&&(body->next->kind!=S_RETURN||body->next->expr||body->next->next))
    return false;
  const Var *d=ft->params,*r=d?d->next:NULL;
  return r&&!r->next&&crestrict_byte_param(d,false)&&crestrict_byte_param(r,true);
}

static void cstartup_entry(CirModule *m,const Var *v,unsigned encoded,bool fini,unsigned id){
  if(!encoded)return;
  unsigned priority=encoded-1;
  char *name=fe_alloc(48);
  snprintf(name,48,".c23.startup.%u",id);
  const char *section=fini?".fini_array":".init_array";
  if(priority!=65535){
    char *custom=fe_alloc(32);
    snprintf(custom,32,"%s.%05u",section,priority);
    section=custom;
  }
  CirReloc *reloc=fe_alloc(sizeof(*reloc));
  *reloc=(CirReloc){.width=8,.symbol=linkname(v)};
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
  uint64_t params_rej_mut_addr, params_rej_type, params_rej_qual, params_rej_barrier;
  uint64_t locals_total, locals_readonly_scalar, locals_direct;
} CMemOriginCensus;

static bool cdirect_scalar_type(Type *t){
  if(!t)return false;
  if(t->kind==TY_PTR)return true;
  if(t->kind==TY_FLOAT)return t->bits==32||t->bits==64;
  return fe_is_integer(t)&&(t->bits==1||t->bits==8||t->bits==16||t->bits==32||t->bits==64);
}

static void cscan_mark_lvalue(const Expr *e,bool addr_taken){
  while(e){
    if(e->kind==X_VAR){
      if(e->var){
        e->var->cir_mutated_or_addr=true;
        if(addr_taken)e->var->cir_addr_taken=true;
      }
      return;
    }
    if(e->kind==X_FIELD||e->kind==X_CAST||e->kind==X_INDEX){e=e->a;continue;}
    if(e->kind==X_COMMA){e=e->b;continue;}
    if(e->kind==X_COND){
      cscan_mark_lvalue(e->b,addr_taken);
      e=fe_expr_c(e);
      continue;
    }
    return;
  }
}

/* Source escape facts use the declared C name, not a linker alias. */
static bool csource_returns_twice(const Var *v){
  const FeAttrs *a=fe_var_attrs(v);
  return (a&&a->returns_twice)||cir_setjmp_symbol_arity(v->name);
}
static void cscan_type_mut(const Type *t,bool *has_barrier,bool *locals_barrier);
static void cscan_stmt_mut(const Stmt *s,bool *has_barrier,bool *locals_barrier);
static void cscan_expr_mut(const Expr *e,bool *has_barrier,bool *locals_barrier){
  for(;e;e=e->next){
    if(e->has_range_init)cscan_expr_mut(fe_expr_range_init(e),has_barrier,locals_barrier);
    if(fe_expr_of_type(e))cscan_type_mut(fe_expr_of_type(e),has_barrier,locals_barrier);
    switch((ExprKind)e->kind){
    case X_VAR:
      break;
    case X_INDEX:
      cscan_expr_mut(e->a,has_barrier,locals_barrier);
      cscan_expr_mut(e->b,has_barrier,locals_barrier);
      break;
    case X_ADDR:
      cscan_mark_lvalue(e->a,true);
      cscan_expr_mut(e->a,has_barrier,locals_barrier);
      break;
    case X_ASSIGN:
    case X_PREINC:case X_PREDEC:case X_POSTINC:case X_POSTDEC:
      cscan_mark_lvalue(e->a,false);
      cscan_expr_mut(e->a,has_barrier,locals_barrier);
      cscan_expr_mut(e->b,has_barrier,locals_barrier);
      cscan_expr_mut(fe_expr_c(e),has_barrier,locals_barrier);
      break;
    case X_VA_START:case X_VA_COPY:case X_VA_END:case X_VA_ARG:
    case X_CLEAR_PADDING:case X_ATOMIC:
      cscan_mark_lvalue(e->a,true);
      cscan_mark_lvalue(e->b,true);
      cscan_expr_mut(e->a,has_barrier,locals_barrier);
      cscan_expr_mut(e->b,has_barrier,locals_barrier);
      cscan_expr_mut(fe_expr_c(e),has_barrier,locals_barrier);
      break;
    case X_GNU_SETJMP:case X_GNU_LONGJMP:case X_LABEL_ADDR:
    case X_FRAME_ADDRESS:case X_RETURN_ADDRESS:case X_ALLOCA:
      *has_barrier=true;
      cscan_expr_mut(e->a,has_barrier,locals_barrier);
      cscan_expr_mut(e->b,has_barrier,locals_barrier);
      break;
    case X_CALL:{
      const Expr *target=e->a;
      if(target&&target->kind==X_VAR&&target->var){
        /* An ordinary named call is the same target for both checks. */
        if(csource_returns_twice(target->var)){
          *has_barrier=true;if(locals_barrier)*locals_barrier=true;
        }
      }else if(locals_barrier&&!*locals_barrier){
        /* Only the local-home proof unwraps casts/address-of. */
        while(target&&(target->kind==X_CAST||target->kind==X_ADDR))target=target->a;
        if(target&&target->kind==X_VAR&&target->var&&csource_returns_twice(target->var))
          *locals_barrier=true;
      }
      cscan_expr_mut(e->a,has_barrier,locals_barrier);
      cscan_expr_mut(e->b,has_barrier,locals_barrier);
      break;
    }
    case X_STMT_EXPR:
      cscan_stmt_mut(fe_expr_statements(e),has_barrier,locals_barrier);
      break;
    default:
      cscan_expr_mut(e->a,has_barrier,locals_barrier);
      cscan_expr_mut(e->b,has_barrier,locals_barrier);
      cscan_expr_mut(fe_expr_c(e),has_barrier,locals_barrier);
      break;
    }
  }
}

static void cscan_stmt_mut(const Stmt *s,bool *has_barrier,bool *locals_barrier){
  for(;s;s=s->next){
    if(s->kind==S_ASM){*has_barrier=true;continue;}
    /* A static label table can hide label-address expressions outside the
     * function AST. Computed goto still acts as a local-binding barrier.
     * Keep this separate from existing parameter and escape classification
     * so opt-out behavior stays byte-identical. */
    if(locals_barrier&&s->kind==S_GOTO&&s->expr)*locals_barrier=true;
    if(s->kind==S_DECL&&s->var&&s->var->initializer)
      cscan_expr_mut(s->var->initializer,has_barrier,locals_barrier);
    if(s->expr)cscan_expr_mut(s->expr,has_barrier,locals_barrier);
    if(fe_stmt_step(s))cscan_expr_mut(fe_stmt_step(s),has_barrier,locals_barrier);
    if(fe_stmt_initial(s))cscan_stmt_mut(fe_stmt_initial(s),has_barrier,locals_barrier);
    if(s->body)cscan_stmt_mut(s->body,has_barrier,locals_barrier);
    if(fe_stmt_other(s))cscan_stmt_mut(fe_stmt_other(s),has_barrier,locals_barrier);
  }
}

static void cscan_type_mut(const Type *t,bool *has_barrier,bool *locals_barrier){
  for(;t&&(t->kind==TY_ARRAY||t->kind==TY_PTR||t->kind==TY_FN);t=t->base){
    Expr *vc=fe_type_vla_count(t),*to=fe_type_typeof_operand(t);
    if(vc)cscan_expr_mut(vc,has_barrier,locals_barrier);
    if(to)cscan_expr_mut(to,has_barrier,locals_barrier);
  }
}

static bool cbyte_loop_wrapper_candidate(const CirModule *m,const Var *fn,const Type *ft){
  if(!m->native_byte_loops||ft->old_style||ft->vararg||ft->base->kind!=TY_VOID||fe_var_lexical_owner(fn))
    return false;
  unsigned np=0;
  for(const Var *p=ft->params;p;p=p->next){
    if(p->type->kind!=TY_PTR)return false;
    if(++np>2)return false;
  }
  if(!np)return false;
  const Stmt *outer=fn->body&&fn->body->kind==S_BLOCK?fn->body->body:NULL;
  return outer&&outer->kind==S_FOR&&
         (!outer->next||(outer->next->kind==S_RETURN&&!outer->next->expr&&!outer->next->next));
}

/* The initial local pilot needs no new CFG or escape reconstruction.
 * Only declarations in the uninterrupted entry prefix qualify. Every
 * preceding initializer must be an ordinary expression that cannot jump
 * into/out of a statement expression or evaluate a variably modified type.
 * Ordinary direct calls are allowed, except returns-twice/nonlocal forms.
 * The existing whole-function mutation/address walk provides the other
 * proof; don't infer addresslessness from a const qualifier. */
static bool croot_init_ok(const Expr *e,const Var *v,unsigned *budget){
  for(;e;e=e->next){
    if(!*budget)return false;
    --*budget;
    if(e->has_range_init||!e->type||p_is_vm(e->type))return false;
    switch((ExprKind)e->kind){
    case X_VAR:if(e->var==v)return false;break;
    case X_INT:case X_FLOAT:case X_STRING:break;
    case X_CAST:if(e->of_type)return false;break;
    case X_ADDR:case X_DEREF:case X_FIELD:case X_INDEX:
    case X_NEG:case X_BNOT:case X_NOT:case X_ADD:case X_SUB:case X_MUL:
    case X_DIV:case X_MOD:case X_SHL:case X_SHR:case X_AND:case X_XOR:case X_OR:
    case X_LT:case X_LE:case X_GT:case X_GE:case X_EQ:case X_NE:
    case X_LAND:case X_LOR:case X_COMMA:case X_COND:case X_BRANCHLESS_CHOICE:
    case X_ASSIGN:case X_PREINC:case X_PREDEC:case X_POSTINC:case X_POSTDEC:break;
    case X_CALL:{
      const Expr *target=e->a;
      while(target&&(target->kind==X_CAST||target->kind==X_ADDR)){
        if(target->kind==X_CAST&&target->of_type)return false;
        target=target->a;
      }
      if(!target||target->kind!=X_VAR||!target->var||
         target->var->kind!=V_FUNCTION)return false;
      if(csource_returns_twice(target->var))return false;
      break;
    }
    default:return false;
    }
    if(!croot_init_ok(e->a,v,budget)||!croot_init_ok(e->b,v,budget)||
       !croot_init_ok(fe_expr_c(e),v,budget))return false;
  }
  return true;
}
static bool cmark_entry_locals(const Stmt *s,CMemOriginCensus *census,unsigned *budget){
  for(;s;s=s->next){
    if(!*budget)return false;
    --*budget;
    if(s->kind==S_EMPTY)continue;
    if(s->kind==S_BLOCK&&!s->lexical_scope){
      if(!cmark_entry_locals(s->body,census,budget))return false;
      continue;
    }
    if(s->kind!=S_DECL||!s->var)return false;
    Var *v=s->var;
    if(v->kind!=V_OBJECT||!v->local||p_is_vm(v->type)||v->inferred_vm||
       fe_var_cleanup_fn(v)||(fe_var_attrs(v)&&fe_var_attrs(v)->has_cleanup))return false;
    unsigned init_budget=128;
    if(v->initializer&&!croot_init_ok(v->initializer,v,&init_budget))return false;
    if(!v->initializer||v->native_immediate_alias||v->cir_mutated_or_addr||
       !cdirect_scalar_type(v->type)||v->type->is_volatile||v->type->is_atomic||
       v->type->address_space||fe_var_capture_slot(v)||fe_var_register_name(v))continue;
    v->cir_direct_scalar=true;
    if(census)census->locals_direct++;
  }
  return true;
}

static bool cclassify_direct_scalars(const CirModule *m,const Var *fn,const Type *ft,
                                     bool enable_direct,CMemOriginCensus *census){
  for(Var *p=ft->params;p;p=p->next){p->cir_addr_taken=false;p->cir_mutated_or_addr=false;p->cir_direct_scalar=false;}
  for(Var *l=fn->locals;l;l=l->next){l->cir_addr_taken=false;l->cir_mutated_or_addr=false;l->cir_direct_scalar=false;}
  bool fn_barrier=ft->vararg||fn->has_nested||
                  cbyte_loop_wrapper_candidate(m,fn,ft);
  bool local_barrier=false;
  bool *local_barrier_out=enable_direct&&m->direct_scalar_locals?&local_barrier:NULL;
  if(!fn_barrier||census){
    for(const Var *p=ft->params;p;p=p->next){
      cscan_type_mut(fe_var_declared_param_type(p),&fn_barrier,local_barrier_out);
    }
    for(const Var *l=fn->locals;l;l=l->next)cscan_type_mut(l->type,&fn_barrier,local_barrier_out);
    cscan_stmt_mut(fn->body,&fn_barrier,local_barrier_out);
  }
  for(Var *p=ft->params;p;p=p->next){
    if(census)census->params_total++;
    if(fn_barrier){if(census)census->params_rej_barrier++;continue;}
    if(p->type->transparent_union||!cdirect_scalar_type(p->type)){
      if(census)census->params_rej_type++;
      continue;
    }
    if(p->type->is_volatile||p->type->is_atomic||
       (p->rare&&(p->rare->capture_slot||p->rare->register_name||p->rare->cleanup_fn||
                  (p->rare->attrs&&p->rare->attrs->has_cleanup)))){
      if(census)census->params_rej_qual++;
      continue;
    }
    if(p->cir_mutated_or_addr){
      if(census)census->params_rej_mut_addr++;
      continue;
    }
    if(enable_direct){
      p->cir_direct_scalar=true;
      if(census)census->params_direct++;
    }
  }
  if(enable_direct&&m->direct_scalar_locals&&!fn_barrier&&!local_barrier&&fn->body&&fn->body->kind==S_BLOCK){
    unsigned budget=128;
    (void)cmark_entry_locals(fn->body->body,census,&budget);
  }
  if(census){
    for(Var *l=fn->locals;l;l=l->next){
      if(l->kind!=V_OBJECT||!l->local)continue;
      census->locals_total++;
      if(!fn_barrier&&!l->cir_mutated_or_addr&&cdirect_scalar_type(l->type)&&
         !l->type->is_volatile&&!l->type->is_atomic&&!fe_var_capture_slot(l)&&!fe_var_cleanup_fn(l))
        census->locals_readonly_scalar++;
    }
  }
  return fn_barrier;
}

void fe_lower_cir(CirModule *m,Var *globals,FeVisibility default_visibility){
  const char *zero_mask=getenv("AIR_C23_EXPERIMENT_BITFIELD_ZERO_MASK");
  bool omit_zero_bitfield_bytes=zero_mask&&!strcmp(zero_mask,"1")&&
      !m->kernel_image&&!m->llvm_source_name;
  const char *trace_zero_bitfield_bytes=getenv("AIR_C23_TRACE_BITFIELD_ZERO_MASK");
  bool direct_scalar_opt = m->direct_scalar_params;
  CMemOriginCensus census = {0};
  CMemOriginCensus *census_ptr = m->mem_origin_census ? &census : NULL;
  CByteMap maps[C_BYTE_MAP_LIMIT]={0};
  CirLiteralIndex literal_index={0};
  m->literal_index=&literal_index;
  if(m->constant_byte_order!=CIR_BYTES_UNKNOWN)
    for(Var *v=globals;v;v=v->next)
      if(v->kind==V_FUNCTION)cfold_const_bytes(v,m->constant_byte_order);
  live_definitions(globals);
  CCallbacks *callbacks=m->inline_small?ccallbacks(globals):NULL;
  unsigned asmserial=0,startup=0;cir_static_objects(m,globals);
  for(const Var *v=globals;v;v=v->next){
    /* The later native CIR byte rules decline modules with file assembly. */
    if(v->kind==V_MODULE_ASM)m->native_byte_loops=false;
    const FeAttrs *va=fe_var_attrs(v);
    if((v->kind==V_FUNCTION||v->kind==V_OBJECT)&&!v->internal){
      FeVisibility visibility=va?va->visibility:FE_VIS_NONE;
      /* GCC's TU default applies to emitted definitions, including tentative
         object definitions and aliases. It does NOT turn unrelated external
         declarations into local-binding references. A C inline-only body is
         likewise not an ELF definition. Explicit declaration attributes win
         even when the default is hidden. Keep them distinct from the option
         for source attribute queries. */
      if(visibility==FE_VIS_NONE&&default_visibility!=FE_VIS_DEFAULT&&
         default_visibility!=FE_VIS_NONE&&
         (fe_var_link_alias(v)||(v->defined&&!v->external&&!v->inline_only)))
        visibility=default_visibility;
      if(visibility!=FE_VIS_NONE)
        cir_add_visibility(m,(CirVisibility){linkname(v),visibility,
          va&&va->weak&&!v->defined},v->loc);
    }
  }
  for(const Var *v=globals;v;v=v->next){
    fe_reflect_declaration(v);
    if(v->kind==V_MODULE_ASM){fe_strpush(&m->file_asm,v->initializer->str_bytes);continue;}
    const FeAttrs *va=fe_var_attrs(v);
    const Var *la=fe_var_link_alias(v);
    if(la || (va&&va->weak&&!v->defined)){
      cir_add_link(m,(CirLink){.name=linkname(v),.target=la?linkname(la):NULL,
                             .internal=v->internal,.weak=va&&va->weak});
    }
    if(v->kind==V_FUNCTION&&(v->native_live||la)&&va){
      if(va->ctor_priority)cstartup_entry(m,v,va->ctor_priority,false,startup++);
      if(va->dtor_priority)cstartup_entry(m,v,va->dtor_priority,true,startup++);
    }
    if(v->kind!=V_FUNCTION||!v->native_live)continue;
    Type *ft=fe_var_definition_type(v);
    const Var *vowner=fe_var_lexical_owner(v);
    if(!complex_abi_supported(ft->base,ft))fe_error(v->loc,"native complex function result ABI is not implemented");
    for(Var *p=ft->params;p;p=p->next)if(!complex_abi_supported(p->type,ft))
      fe_error(p->loc,"native complex parameter ABI is not implemented");
    if(!ft->ms_abi){
      unsigned feats=fn_vector_features(m->x64_vector_base,va);
      check_vector_width(ft->base,feats,v->loc);
      for(const Var *arg=ft->params;arg;arg=arg->next)check_vector_width(arg->type,feats,arg->loc);
    }
    check_vector_abi(ft->base,ft,true,!!m->llvm_source_name,v->loc);
    for(const Var *p=ft->params;p;p=p->next)check_vector_abi(p->type,ft,false,!!m->llvm_source_name,p->loc);
    Type *pointer=fe_ptr(fe_basic(TY_VOID,0));
    size_t n=vowner?1:0;for(Var *p=ft->params;p;p=p->next)++n;
    CirType *params=n?fe_alloc(n*sizeof(*params)):NULL;size_t j=0;
    if(vowner)params[j++]=cir_type(pointer);
    for(Var *p=ft->params;p;p=p->next)params[j++]=cir_type(ft->ms_abi&&p->type->kind==TY_VECTOR?pointer:p->type->transparent_union?p->type->fields->type:
        ft->old_style?fe_default_arg_type(p->type):p->type);
    CHome inline_homes[C_HOME_INLINE];
    CL c={.maps=maps,.home_inline=inline_homes,.m=m,.fn=v,.callbacks=callbacks,.inline_budget=m->inline_small?4096u:512u,.asmserial=&asmserial,.i64=fe_integer(64,false,4),.u64=fe_integer(64,true,4),
      .u8=fe_integer(8,true,1),.ptr=pointer,.boolean=fe_basic(TY_BOOL,1),.sint=fe_integer(32,false,3)};
    c.omit_zero_bitfield_bytes=omit_zero_bitfield_bytes;
    c.trace_zero_bitfield_bytes=trace_zero_bitfield_bytes;
    c.unroll_budget=m->unroll_loops&&cunroll_eligible(v->body)?
      (m->unroll_budget?m->unroll_budget:96):0;
    c.unroll_max_trip=m->unroll_max_trip?m->unroll_max_trip:8;
    c.peel_budget=m->peel_loops?64:0;
    c.trace_budget=m->trace_tails?24:0;
    c.f=cir_function(m,linkname(v),cir_type(ft->base),params,n,v->internal,ft->vararg);
    if(m->llvm_source_name){
      bool aggregate=c.f->result.kind==CIR_AGG;
      for(size_t j=0;j<n;j++)aggregate|=params[j].kind==CIR_AGG;
      if(aggregate){
        uint32_t *shape=fe_alloc((n+1)*sizeof *shape);shape[0]=cir_llvm_shape(ft->base);
        size_t j=vowner?2:1;
        for(Var *p=ft->params;p;p=p->next)shape[j++]=cir_llvm_shape(p->type);
        c.f->llvm_shapes=shape;
      }
    }

    c.f->x64_isa=v->x64_isa;
    {const FeAttrs *xf=fe_var_attrs(v);if(xf){c.f->x64_vector_on=xf->vector_on;c.f->x64_vector_off=xf->vector_off;}}
    c.f->source_restrict_byte_pair=crestrict_byte_pair(v,ft);
    /* Keep source `restrict` qualifiers on pointer parameters. This is a
       native-source hint only: the CIR type/ABI is unchanged and no wire
       format transports it, so consumers must treat absence as "unknown". */
    if(n){
      c.f->param_restrict=fe_alloc(n);
      memset(c.f->param_restrict,0,n);
      size_t rj=vowner?1:0;
      for(Var *p=ft->params;p;p=p->next,++rj)
        c.f->param_restrict[rj]=p->type->kind==TY_PTR&&p->type->is_restrict;
    }
    c.f->loc=v->loc;
    c.f->ms_abi=ft->ms_abi;
    c.f->preserve_none=ft->preserve_none;
    c.f->section=va?va->section:NULL;
    c.f->source_heat=va?va->heat:FE_HEAT_NONE;
    c.f->retain=va&&va->retain;
    /* Keep debug-visible ordinary functions unless optimized and the source
       actually referenced them. A prior caller may disappear after folding. */
    /* A mandatory handler cannot be inlined into a caller whose own return
       continuation differs. It may still inline its private callees and
       optimize its own locals: the guaranteed outgoing instruction carries
       its own marker through CIR and native emission. */
    c.f->has_musttail=v->rare&&v->rare->has_musttail;
    c.f->noipa=csource_noipa(v);
    c.f->noinline=(va&&va->noinline)||ctail_boundary(v);
    c.f->always_inline=(va&&va->always_inline)&&!c.f->noinline;
    c.f->inline_hint=(v->inline_hint||c.f->always_inline)&&!c.f->noinline;
    const char *van=fe_var_asm_name(v);
    c.f->private_unplaced=v->internal&&!van&&!la&&!c.f->noipa&&
      !(va&&(va->used||va->retain||va->weak||va->section||va->alias));
    c.f->maybe_unused_private=v->internal&&(v->inline_hint||
      (m->prune_orphan_statics&&v->referenced&&!van))&&
      !(va&&(va->used||va->retain||va->section));
    c.f->weak=va&&va->weak;
    unsigned vla=fe_var_link_alignment(v);
    c.f->alignment=vla>ft->align?vla:ft->align;
    c.block=cblock(&c);
    c.san_scope=(m->sanitizer&AIR_SAN_ADDRESS)&&m->sanitizer_scope&&!v->has_nested&&!cstmt_has_label(v->body);
    c.fn_escape_barrier=cclassify_direct_scalars(m,v,ft,direct_scalar_opt!=0,census_ptr);
    c.f->has_escape_facts=!c.fn_escape_barrier;
    j=0;
    if(vowner){
      c.parent_frame=ci(&c,(CirInst){.op=CIR_PARAM,.type=params[j],.imm=j,.loc=v->loc});
      ++j;
    }
    for(Var *p=ft->params;p;p=p->next,++j){
      bool member=p->type->transparent_union;
      bool byval=!member&&m->conserve_stack&&crecord(p->type);
      bool direct=!member&&!byval&&p->cir_direct_scalar;
      /* Spill homes precede PARAM in CIR; direct and by-value bindings
         use the incoming SSA value without creating a local. */
      if(!byval&&!direct)cbind(&c,p);
      CV a=ci(&c,(CirInst){.op=CIR_PARAM,.type=params[j],.imm=j,.loc=p->loc});
      if(member)cstore(&c,p->type->fields->type,chome(&c,p),a,p->loc);
      else if(byval)cbind_at(&c,p,a);
      else{
        if(ft->old_style)a=ccast(&c,fe_default_arg_type(p->type),a,p->type,p->loc);
        if(direct)cbind_value(&c,p,a);
        else cstore(&c,p->type,chome(&c,p),a,p->loc);
      }
    }
    for(Var *l=v->locals;l;l=l->next)if(!l->native_immediate_alias&&!cvla(l->type)){
      if(l->cir_direct_scalar)cbind_value(&c,l,0); /* initialized by its entry-prefix cdecl */
      else cbind(&c,l);
    }
    cbuild_frame(&c,ft);
    for(Var *p=ft->params;p;p=p->next)ccapture(&c,fe_var_declared_param_type(p));
    cscanregions(&c,v->body,NULL);
    cplan_cross_asm(&c,v->body,globals);
    cstmt(&c,v->body);
    if(!c.ended){Type *r=ft->base;
      if(r->kind==TY_VOID)cret(&c,0,v->loc);
      else if(crecord(r)){CV tmp=ctmp(&c,r,v->loc);cret(&c,tmp,v->loc);}
      else{CV zero=r->kind==TY_FLOAT?cfloat(&c,r,0,v->loc):cint(&c,r,0,v->loc);cret(&c,zero,v->loc);}}
    cprune_unreachable(c.f);
    for(CLabel *l=c.labels;l;l=l->next)if(!l->defined)fe_error(v->loc,"undefined label %s",l->name);
    free(c.home_entries);
    chome_dispose(&c);
  }
  free(callbacks);
  if(census_ptr)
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
  m->literal_index=NULL;
  free(literal_index.slots);
}
