#define _POSIX_C_SOURCE 200809L
#include "air/air_aa.h"
#include "air/pgo.h"
/* Translate the C frontend's storage-and-CFG IR directly into AIR. No AST,
   external IR, or external C frontend participates in this pass. */
#include "air/slp.h"
#include "air/block_gvn.h"
#include "air/block_dominated_facts.h"
#include "air/block_loop_forward.h"
#include "air/ssa_lower_ops.h"
#include "air/tier.h"
#include "air/cross_source.h"
#include "air/block_sccp.h"
#include "air/block_vplan_early.h"
#include "cir.h"
#include "cir_ready_admission.h"
#include "cir_llvm.h"
#include "air/llvm_emit.h"
#include "cir_object_stream.h"
#include "wasm_module.h"
#include "air/air.h"
#include "air/bytecode.h"
#include "air/posit.h"
#include "air/word_intrinsic.h"
#include "air/small_copy.h"
#include "air/block_slp.h"
#include "air/block_tco.h"
#include "air/cir_scalar_columns.h"
#include "air/cir_cfg_diamond.h"
#include "air/cir_cfg_phi.h"
#include "air/function_layout.h"
#include "air/sort.h"
#include "../posit_runtime.h"
#include "air/cuda_coproc.h"

typedef struct {
  uint8_t shared_phi_trace, shared_cfg_trace, shared_loop_trace, shared_cir_trace;
  uint8_t priv_dbg_trace, priv_dbg_mode; /* 0=unset, 1=0, 2=profit, 3=broad */
  uint8_t pgo_trace, got_request;
  uint8_t vplan_early_trace, tbaa_trace, loop_fwd_trace, cross_ssa_trace;
  uint8_t ipra_trace, sroa_trace, scrub_mode /* 0=unset, 1=off, 2=on */, post_cleanup_trace;
  uint8_t direct_obj_off, direct_obj_trace, vector_transport_off;
  const char *opt_report_path;
} CirAirEnv;

static inline const CirAirEnv *cir_air_env(void) {
  static CirAirEnv e;
  static int ready = 0;
  if (__builtin_expect(__atomic_load_n(&ready, __ATOMIC_ACQUIRE), 1)) return &e;
  CirAirEnv t = {0};
  t.shared_phi_trace = getenv("AIWN_SHARED_CIR_PHI_TRACE") != NULL;
  t.shared_cfg_trace = getenv("AIWN_SHARED_CIR_CFG_TRACE") != NULL;
  t.shared_loop_trace = getenv("AIWN_SHARED_CIR_LOOP_TRACE") != NULL;
  t.shared_cir_trace = getenv("AIR_SHARED_CIR_TRACE") != NULL;
  t.priv_dbg_trace = getenv("AIR_PRIVATE_DEBUG_HOMES_TRACE") != NULL;
  const char *pd = getenv("AIR_PRIVATE_DEBUG_HOMES_TRIAL");
  t.priv_dbg_mode = !pd ? 0 : (!strcmp(pd, "0") ? 1 : (!strcmp(pd, "profit") ? 2 : 3));
  t.pgo_trace = getenv("AIR_PGO_TRACE") != NULL;
  const char *rp = getenv("AIR_OPT_REPORT");
  t.opt_report_path = (rp && *rp) ? rp : NULL;
  const char *gp = getenv("AIR_EXPERIMENTAL_C_GOTPCRELX");
  t.got_request = (gp && !strcmp(gp, "1")) ? 1 : 0;
  t.vplan_early_trace = getenv("AIR_VPLAN_EARLY_TRACE") != NULL;
  t.tbaa_trace = getenv("AIR_TBAA_TRACE") != NULL;
  t.loop_fwd_trace = getenv("AIR_LOOP_FORWARD_TRACE") != NULL;
  t.cross_ssa_trace = getenv("AIR_CROSS_SSA_TRACE") != NULL;
  t.ipra_trace = getenv("AIR_IPRA_TRACE") != NULL;
  t.sroa_trace = getenv("AIR_SROA_TRACE") != NULL;
  const char *sc = getenv("AIR_C23_EXPERIMENT_SCRUB_UNREACHABLE");
  t.scrub_mode = !sc ? 0 : (!strcmp(sc, "1") ? 2 : 1);
  t.post_cleanup_trace = getenv("AIR_C23_POST_CLEANUP_TRACE") != NULL;
  const char *do_env = getenv("AIRCC_DIRECT_OBJECT");
  t.direct_obj_off = (do_env && !strcmp(do_env, "0")) ? 1 : 0;
  t.direct_obj_trace = getenv("AIRCC_DIRECT_OBJECT_TRACE") != NULL;
  const char *vt = getenv("AIR_C23_VECTOR_TRANSPORT");
  t.vector_transport_off = vt && !strcmp(vt, "0");
  e = t;
  __atomic_store_n(&ready, 1, __ATOMIC_RELEASE);
  return &e;
}
#ifndef AIR_EXPERIMENTAL_SHARED_CIR_LOOP
#define AIR_EXPERIMENTAL_SHARED_CIR_LOOP 0
#endif
#if AIR_EXPERIMENTAL_SHARED_CIR_LOOP
#include "air/cir_loop_slot.h"
#endif
#include "air/scalar_storage.h"
#include "air/shift_rotate.h"
#include <errno.h>
#include <limits.h>
#include <ctype.h>
#include <stdlib.h>
#include <string.h>
#include "cir_air_pre.inc"
#include "cir_name_index.h"
#include "cir_callee_effects.inc"

#if defined(__GNUC__)
/* Supplied by the AIRcc SLP lane when that patch is linked. An undefined
 * weak symbol reads as NULL, so this file keeps building without it. */
extern unsigned aircc_slp(AirFunction *, const AirSlpCaps *,
                          const AirSlpCertificate *) __attribute__((weak));
#endif

/* Native and LLVM lowering own the same core AirFunction arrays; their
   front-end state, assembler and ABI-specific extras are disposed separately. */
static void cir_air_free_lowered_core(AirFunction *f) {
  free(f->v);free(f->block);free(f->vars);free(f->calls);free(f->call_args);
  free(f->param_f64);free(f->param_restrict);free((void *)f->param_stack);
  free(f->switches);free(f->switch_cases);
  free(f->obj_facts);free(f->call_effects);
}

static void cir_air_add_obj_fact(AirFunction *f, AirObjFact fact) {
  if (f->nobj_facts >= f->obj_fact_cap) {
    unsigned ncap = f->obj_fact_cap ? f->obj_fact_cap * 2u : 8u;
    AirObjFact *p = realloc(f->obj_facts, (size_t)ncap * sizeof *p);
    if (!p) return;
    f->obj_facts = p;
    f->obj_fact_cap = ncap;
  }
  f->obj_facts[f->nobj_facts++] = fact;
}

static void cir_air_set_call_effect(AirFunction *f, unsigned ci, AirCallEffect eff) {
  if (ci >= f->call_effect_cap) {
    unsigned ncap = f->call_effect_cap ? f->call_effect_cap * 2u : 8u;
    while (ncap <= ci) ncap *= 2u;
    AirCallEffect *p = realloc(f->call_effects, (size_t)ncap * sizeof *p);
    if (!p) return;
    memset(p + f->call_effect_cap, 0, (size_t)(ncap - f->call_effect_cap) * sizeof *p);
    f->call_effects = p;
    f->call_effect_cap = ncap;
  }
  if (ci >= f->ncall_effects) f->ncall_effects = ci + 1u;
  f->call_effects[ci] = eff;
}


typedef struct { const char *name; uint32_t hash; bool cell; } Sym;
typedef struct {size_t at;int reg,offset;} Cfi;
typedef struct {size_t at;unsigned id;} DebugRow;
typedef struct {FILE *out; Strs paths;} DebugFiles;
typedef struct {
  Sym *data; unsigned len,cap; unsigned *slots; size_t nslots;
  const char **local_data; size_t nlocal;
} Names;

/* Only definitions that this module emits with ELF local binding qualify.
 * Skip file-level assembler (it can change binding), weak declarations, TLS,
 * aliases and data with named sections. Like explicit sections, retain can
 * put a local definition outside the usual signed RIP-relative range.
 * Never infer linkage from a spelling. */
static int cmp_local_name(const void *p,const void *q) {
  return strcmp(*(const char *const *)p,*(const char *const *)q);
}
/* The binary search below only needs a name-ordered array; duplicate names
 * are indistinguishable to it, so stability does not matter. */
static inline int local_name_less(const char *a,const char *b){return cmp_local_name(&a,&b)<0;}
AIR_DEFINE_SORT(cir_local_name_sort,const char *,local_name_less)
static void index_local_data(Names *s,const CirModule *m) {
  if(!m->ndata)return;
  s->local_data=fe_alloc(m->ndata*sizeof *s->local_data);
  for(size_t j=0;j<m->ndata;j++){
    const CirData *d=&m->data[j];
    if(!d->internal || d->weak || d->tls || d->section || d->retain)continue;
    bool bound=true;
    for(size_t k=0;k<m->nlinks;k++)
      if(!strcmp(d->name,m->links[k].name)){bound=false;break;}
    if(bound)s->local_data[s->nlocal++]=d->name;
  }
  if(s->nlocal>1)cir_local_name_sort(s->local_data,s->nlocal);
}
static bool is_local_data(const Names *s,const char *name) {
  size_t lo=0,hi=s->nlocal;
  while(lo<hi){
    size_t i=lo+(hi-lo)/2; int cmp=strcmp(name,s->local_data[i]);
    if(!cmp)return true;
    if(cmp<0)hi=i;else lo=i+1;
  }
  return false;
}
typedef struct {
  unsigned block,av,var;
  CirId scalar_writer, sret_dest;
  int fixed_frame_offset, colored_frame_offset;
  union {unsigned materialized_block;int32_t block_def_node;}; /* disjoint home policies */
  int32_t shared_node;
  uint32_t shared_home;
  bool fixed_frame;
  bool exported,entry_candidate,entry_read,virtual_local;
  uint8_t private_bytes,vec_bytes;
  bool vec_local:1,is_vec_val:1,vec_local_cand:1,vec_touched:1,vec_capture:1;
  bool reg_ret_candidate:1,align_call_result:1,sroa_copy_out:1,dead_local:1,shared_frame_slot:1;
  bool tls_direct_only:1,tls_le:1,wide_param_home:1;
  unsigned tls_sym_idx;
  bool entry_pointer, reject_pointer, block_value;
  CirType type;
} Value;
struct AsmPlacement;
typedef struct PlacementMark {
  struct PlacementMark *next;
  unsigned raw,serial,len;
  SrcLoc loc;
  unsigned alignment,phase;
} PlacementMark;
struct RawPhase;
typedef struct {CirId value;uint8_t shift;} DispatchWord;
typedef struct {CirId root;int32_t off;} VAddr;
typedef struct {
  VAddr address,held;unsigned writer,stores;
  int32_t imm;uint8_t local_size,closed,ptr_only,scalar_only,imm_known;
  uint8_t cast,snapshot,read,used,literal_word;unsigned write_block;
} VKey;
typedef struct {VAddr key;unsigned value;} VEntry;
typedef struct {unsigned count,block;VEntry entries[12];VKey key[];} VecMem;
typedef struct {unsigned value;CirId root,slot,stamp;uint8_t width,byte_off,init_zero;} RegwordLocal;
enum {
  CIR_DSSA_MAX_BLOCKS = 256,
  CIR_DSSA_MAX_SLOTS  = 64
};

typedef struct CirDirectSsa {
  int active;
  unsigned nb;
  unsigned nslots;
  uint16_t rpo[CIR_DSSA_MAX_BLOCKS];
  uint16_t idom[CIR_DSSA_MAX_BLOCKS];
  uint8_t reach[CIR_DSSA_MAX_BLOCKS];
  uint8_t phi_cnt[CIR_DSSA_MAX_BLOCKS];
  uint8_t phi_slot[CIR_DSSA_MAX_BLOCKS][CIR_DSSA_MAX_SLOTS];
  AirType slot_type[CIR_DSSA_MAX_SLOTS];
  uint8_t need_entry_zero[CIR_DSSA_MAX_SLOTS];
  uint32_t out_val[CIR_DSSA_MAX_BLOCKS][CIR_DSSA_MAX_SLOTS];
  uint32_t cur_val[CIR_DSSA_MAX_SLOTS];
} CirDirectSsa;

typedef struct FrameAsmRef {struct FrameAsmRef *next;unsigned raw_index;const char *symbol;int64_t offset;} FrameAsmRef;
typedef struct {
  AirFunction f; const CirFn *src; Names *symbols; Value *values;
  VecMem *vmem;bool vector_transport;
  unsigned fresh_abi_home,fresh_abi_call_plus1,nabi_homes;
  struct {unsigned raw,root;int limit;} abi_homes[16];
  const char *wide_div_helper; /* TU-local scalar helper, native SysV only. */
  CirId *tail_source;uint8_t *tail_shift,*tail_no_store;
  unsigned tail_word_objects;bool tail_word_requested;
  unsigned direct_frame_offsets, colored_frame_saved;
  bool private_record_copy; /* native ordinary two-word record snapshots */
  bool direct_risc_frame_offsets; /* opt-in shared typed PTRADD normalization */
  unsigned *blockmap,*args,cur; SrcLoc at; const CirModule *module;
  const char **raw_text;unsigned raw_cap;FrameAsmRef *frame_asm_refs;
  struct RawPhase *raw_phases;
  const struct AsmPlacement *placement;
  PlacementMark *placement_marks,**asm_proof;
  CirId return_local;
  unsigned retbuf,alloca_floor;bool memret,prefer_c_fallthrough;
  bool has_vector_ops;
  bool has_wide_int,has_overaligned_register_return,has_result_home_candidate; /* necessary typed admission facts */
  bool forward_local_stores,promote_entry_locals,scalar_mem2reg,scoped_mem2reg,indirect_mem2reg,indirect_ssa;
  bool pn_private_entry_homes,private_debug_homes_trial;
  unsigned promoted_locals,block_homes,block_reads,block_writes,sroa_immutable;
  const CirCalleeEffects *callee_effects;
  bool block_provenance, dispatch_only_provenance, dispatch_homes;
  unsigned dispatch_scoped,dispatch_promoted,hot_dispatch_promoted,dispatch_words;
  DispatchWord *dispatch_word;
  struct PairPlan *pair;
  RegwordLocal *regword_local;unsigned raw_locals;
  uint8_t *dispatch_raw_call;unsigned raw_calls;uint64_t raw_param_mask;
  bool scalar_abi_carriers,scalar_record_result;
  bool large_dispatch_slots,full_dispatch_scope,allow_closed_dispatch,dispatch_cfg,dispatch_indirect,direct_scalar_homes;
  unsigned inner_promoted,inline_epochs;
  uint8_t *inline_local;
  bool inner_mem2reg,rotate_idioms,lowbits_operands,lowbits_guard_loops;
  unsigned lowbits_edges;
  bool rematerialize_frame, has_frame_address;
  bool llvm_module; /* LLVM owns symbol addresses, not native ELF GOT cells. */
  const CirInst **llvm_calls; unsigned llvm_call_cap;
  bool wasm_table; /* function address taken or indirect call lowered */
  bool wasm_object; /* relocatable Wasm object output */
  AirIasStream *object; /* binary sink for this function, or NULL for assembly */
  CirId stored_local;
  unsigned stored_value;
  CirType stored_type;
  CirCodeModel code_model;
  bool x64_gotpcrelx;
  uint8_t tls_exec_mode;
  CirTarget target;
  unsigned fn_align;bool verbose_asm,function_sections,cold_text,hot_text,source_heat_hints,wrapv;
  uint8_t *cold_blocks; /* only for O1+ callers with a direct cold call; CIR block IDs */
  AirSourceEdge *source_edges;
  AirSourceHints source_hints;
  unsigned *param_slot,*param_abi;
  Cfi *cfi;unsigned ncfi,cficap;
  DebugFiles *debug;
  SrcLoc *debug_locs;unsigned ndebug_locs,debug_loc_cap;
  DebugRow *debug_rows;unsigned ndebug_rows,debug_row_cap;
  AirCirArena *shared_cir;
  struct CirDirectSsa *direct_ssa;
  unsigned ssa_homes, ssa_forwarded;
  bool pgo_mode;
  bool cross,retain_private_values,retain_exports;
  unsigned retained_reads,retained_exports;
  const AirCirNode *cur_shared_node;
  int32_t cur_shared_id;      /* CIR node currently being lowered, 0 outside */
  unsigned shared_mem_tag;    /* transient source scalar LOAD/STORE class */
  int32_t *shared_air_ids;     /* CIR node id -> first AIR value id, or -1 */
  uint32_t *shared_map;       /* full-staged RISC flat-position map */
  uint32_t shared_lazy_flat, shared_lazy_node; /* x64 consumes CIR in one monotone visit */
  uint32_t shared_lowered_count;
#if AIR_EXPERIMENTAL_SHARED_CIR_COLUMNS
  AirCirScalarColumns *shared_columns;
  uint32_t shared_order;
#endif
} Fn;

static void *more(void *base,unsigned *cap,unsigned need,size_t size) {
  if(need<=*cap)return base;
  unsigned n=*cap?*cap:16;
  while(n<need){if(n>UINT_MAX/2)fe_error((SrcLoc){0},"CIR backend capacity overflow");n*=2;}
  if(n>SIZE_MAX/size)fe_error((SrcLoc){0},"CIR backend storage overflow");
  base=realloc(base,n*size);if(!base)fe_error((SrcLoc){0},"out of memory compiling CIR");
  *cap=n;return base;
}
/* Keep first-seen IDs (and the assembly/relocation order) in data. The
 * optional lookup index contains IDs plus one, never movable Sym pointers. */
static void grow_symbols(Names *s) {
  if(s->nslots>SIZE_MAX/2/sizeof *s->slots)
    fe_error((SrcLoc){0},"CIR backend symbol index overflow");
  size_t cap=s->nslots?2*s->nslots:32;
  unsigned *slots=fe_alloc(cap*sizeof *slots);
  for(unsigned i=0;i<s->len;i++) {
    size_t at=s->data[i].hash&(cap-1);
    while(slots[at])at=(at+1)&(cap-1);
    slots[at]=i+1;
  }
  free(s->slots);s->slots=slots;s->nslots=cap;
}
static unsigned symbol(Names *s,const char *name,bool cell) {
  uint32_t hash=fe_name_hash(name)^(cell?UINT32_C(0x9e3779b9):0);
  size_t at=0;
  if(s->slots) {
    at=hash&(s->nslots-1);
    while(s->slots[at]) {
      unsigned i=s->slots[at]-1;
      if(s->data[i].hash==hash && s->data[i].cell==cell && !strcmp(s->data[i].name,name))return i;
      at=(at+1)&(s->nslots-1);
    }
  } else {
    for(unsigned i=0;i<s->len;i++)
      if(s->data[i].hash==hash && s->data[i].cell==cell && !strcmp(s->data[i].name,name))return i;
  }
  if(s->len==INT_MAX)fe_error((SrcLoc){0},"CIR backend symbol ID overflow");
  if((!s->slots && s->len==16) || (s->slots && s->len>=s->nslots-s->nslots/4)) {
    grow_symbols(s);
    at=hash&(s->nslots-1);
    while(s->slots[at])at=(at+1)&(s->nslots-1);
  }
  unsigned id=s->len;
  s->data=more(s->data,&s->cap,id+1,sizeof *s->data);
  s->data[s->len++]=(Sym){name,hash,cell};
  if(s->slots)s->slots[at]=id+1;
  return id;
}
static CirType ptr_type(void){
  unsigned bits=fe_pointer_width();
  return (CirType){.kind=CIR_PTR,.bits=bits,.size=bits/8,.align=bits/8};
}
static bool empty_abi(CirType t){return t.kind==CIR_AGG&&!t.size;}
static bool bymemory(CirType t){return t.kind==CIR_AGG && (t.flags&CIR_BY_MEMORY);}
static bool awide(CirType t);
static unsigned reg_abi(CirType t){
  return t.kind==CIR_AGG?t.abi:awide(t)?AIR_ABI_INTEGER|(AIR_ABI_INTEGER<<2):0;
}
static bool byref(CirType t){return bymemory(t)||reg_abi(t);}
typedef struct {unsigned gp,sse;} AbiBank;
static unsigned alloc_regabi(AbiBank *b,CirType t){
  if(empty_abi(t))return 0;
  unsigned abi=reg_abi(t),gp=0,sse=0;
  if(air_x87_result_slots(abi))return 0; /* x87 values use memory on input. */
  if(air_x64_vec_abi_bytes(abi)){if(b->sse==8)return 0;b->sse++;return abi;}
  if(abi){
    for(unsigned a=abi;a;a>>=2){gp+=(a&3)==AIR_ABI_INTEGER;sse+=(a&3)==AIR_ABI_SSE;}
    if(b->gp+gp>6||b->sse+sse>8)return 0; /* rollback the complete object */
    b->gp+=gp;b->sse+=sse;return abi;
  }
  if(!bymemory(t)){
    if(t.kind==CIR_FLOAT){if(b->sse<8)b->sse++;}
    else if(b->gp<6)b->gp++;
  }
  return 0;
}
static bool fp(CirType t){return t.kind==CIR_FLOAT;}
static bool uns(CirType t){return t.kind==CIR_PTR || (t.flags&CIR_UNSIGNED);}
static bool llvm_ext_type(CirType t){return t.kind==CIR_FLOAT&&t.bits==80&&t.size==16&&t.align==16&&!t.abi&&!t.flags;}
static bool use_native_i32(const Fn *s){
  if(s->llvm_module)return false;
  switch(s->target){
  case CIR_TARGET_X86_64:  return air_target_native_i32(AIR_TARGET_X64_SYSV)!=0;
  case CIR_TARGET_AARCH64: return air_target_native_i32(AIR_TARGET_AARCH64)!=0;
  case CIR_TARGET_RV64:    return air_target_native_i32(AIR_TARGET_RV64)!=0;
  case CIR_TARGET_WASM32:  return air_target_native_i32(AIR_TARGET_WASM32)!=0;
  case CIR_TARGET_WASM64:  return air_target_native_i32(AIR_TARGET_WASM64)!=0;
  case CIR_TARGET_S390X:   return air_target_native_i32(AIR_TARGET_S390X)!=0;
  case CIR_TARGET_E2K:     return air_target_native_i32(AIR_TARGET_E2K)!=0;
  default: return false;
  }
}
static bool is_native_i32_type(const Fn *s,CirType t){
  return use_native_i32(s) && t.kind==CIR_INT && !(t.flags&CIR_BOOL) &&
         t.bits==32 && t.size==4;
}
static AirType word(Fn *s,CirType t) {
  if(s->llvm_module&&llvm_ext_type(t))return AIR_U64;
  if(awide(t))return AIR_U64; /* private address of the full two-limb value */
  if(fp(t)){if(t.bits==32)return AIR_F32;if(t.bits==64)return AIR_F64;}
  else if(t.kind==CIR_VOID)return AIR_U64;
  else if(is_native_i32_type(s,t))return uns(t)?AIR_U32:AIR_I32;
  else if(t.kind==CIR_PTR || byref(t) || empty_abi(t) || (t.kind==CIR_INT && t.bits && t.bits<=64))return uns(t)?AIR_U64:AIR_I64;
  fe_error(s->at,"CIR backend: unsupported scalar ABI in %s (kind %u, %u bits)",s->src->name,t.kind,t.bits);
}
static unsigned debug_location(Fn *s){
  if(!s->debug||!s->at.path||!s->at.line)return 0;
  if(s->ndebug_locs){
    SrcLoc prev=s->debug_locs[s->ndebug_locs-1];
    if(prev.path==s->at.path&&prev.line==s->at.line&&prev.column==s->at.column)
      return s->ndebug_locs;
  }
  s->debug_locs=more(s->debug_locs,&s->debug_loc_cap,
                     s->ndebug_locs+1,sizeof *s->debug_locs);
  s->debug_locs[s->ndebug_locs++]=s->at;
  return s->ndebug_locs;
}
/* Wasm objects reserve high immediate bit patterns for table relocations.
   Keep the serialized Wasm and AIRBC producers on their existing forms. */
static bool native_numeric_literals(const Fn *s){
  return s->target==CIR_TARGET_X86_64||s->target==CIR_TARGET_AARCH64||
         s->target==CIR_TARGET_RV64||s->target==CIR_TARGET_S390X;
}
static unsigned put(Fn *s,AirOp op,AirType type,unsigned a,unsigned b,int aux,uint64_t imm) {
  AirFunction *f=&s->f;
  /* Preserve the conversion's result carrier and source location. A
     previously emitted constant may have other users: never edit it. */
  if((op==AIR_ZEXT||op==AIR_SEXT)&&(aux==1||aux==2||aux==4)&&
     air_int_width(type)==64&&a<f->nv&&f->v[a].op==AIR_IMM&&
     air_int_width(f->v[a].type)>=32&&native_numeric_literals(s)){
    air_fold_un(op,aux,f->v[a].imm,&imm);
    op=AIR_IMM;a=b=0;aux=0;
  }
  if(f->nv==AIR_MAX_VALUES)fe_error(s->at,"AIR value limit exceeded in %s",s->src->name);
  f->v=more(f->v,&f->vcap,f->nv+1,sizeof *f->v);
  f->v[f->nv]=(AirValue){.op=op,.type=type,.a=a,.b=b,.aux=aux,.imm=imm,.line=(int)s->at.line,.debug_location=debug_location(s)};return f->nv++;
}
static unsigned rawimm(Fn *s,uint64_t n){return put(s,AIR_IMM,AIR_U64,0,0,0,n);}
static unsigned cir_emit_scalar(void *ctx,AirValue v) {
  Fn *s=ctx;
  if(s->shared_mem_tag&&(v.op==AIR_LOAD||v.op==AIR_STORE))v.imm=s->shared_mem_tag;
  unsigned id=put(s,v.op,v.type,v.a,v.b,v.aux,v.imm);
  s->f.v[id].flags=v.flags;
  /* First emitted value of a shared node is its memory/result op; keep it
     for the scheduler hazard certificate (0 is a valid AIR value id). */
  if(s->cur_shared_id>0&&s->shared_air_ids&&s->shared_air_ids[s->cur_shared_id]<0)
    s->shared_air_ids[s->cur_shared_id]=(int32_t)id;
  return id;
}
static unsigned truth(Fn *s,unsigned a,CirType t){
  if(s->llvm_module&&llvm_ext_type(t))return put(s,AIR_F80_TO,AIR_U64,a,0,AIR_F80_TRUTH,0);
  return air_lower_scalar_truth(s,cir_emit_scalar,word(s,t),AIR_U64,a);
}
static unsigned widen_to_64(Fn *s,unsigned a,CirType from){
  if(air_int_width(s->f.v[a].type)!=32)return a;
  return put(s,uns(from)?AIR_ZEXT:AIR_SEXT,uns(from)?AIR_U64:AIR_I64,a,0,4,0);
}
/* Integer temporaries are canonical sign/zero-extended words, except on
   targets with native 32-bit integer carriers (AIR_I32/AIR_U32). This also
   covers non-power-of-two _BitInt widths, which cannot use a byte extension. */
static unsigned normalize(Fn *s,unsigned a,CirType t) {
  if(t.kind!=CIR_INT||t.bits>=64)return a;
  if(t.flags&CIR_BOOL)return air_lower_scalar_truth(s,cir_emit_scalar,AIR_U64,AIR_U64,a);
  if(is_native_i32_type(s,t)){
    AirType want=word(s,t);
    return s->f.v[a].type==want?a:put(s,AIR_COPY,want,a,0,0,0);
  }
  if(t.bits==8||t.bits==16||t.bits==32){
    AirValue ext=air_integer_extend_bytes(a,t.bits/8,!uns(t),word(s,t));
    return put(s,ext.op,ext.type,ext.a,0,ext.aux,0);
  }
  if(uns(t))return put(s,AIR_AND,AIR_U64,a,rawimm(s,(UINT64_C(1)<<t.bits)-1),0,0);
  unsigned shift=rawimm(s,64-t.bits);unsigned left=put(s,AIR_SHL,AIR_I64,a,shift,0,0);
  return put(s,AIR_SAR,AIR_I64,left,shift,0,0);
}
/* A SysV _Bool argument/return uses bit 0; bits 1..7 are zero and the
   remaining carrier bits are unspecified. A C truth conversion, unlike
   this ABI canonicalization, must look at the whole original value. */
static unsigned normalize_abi(Fn *s,unsigned a,CirType t) {
  if(t.flags&CIR_BOOL)return put(s,AIR_AND,AIR_U64,a,rawimm(s,1),0,0);
  return normalize(s,a,t);
}
/* Keep the concrete width on stores as well as values. Alias analysis
   can query a store's footprint before it can inspect the stored operand. */
static unsigned put_vec(Fn *s,AirOp op,unsigned vb,unsigned a,unsigned b,int aux,uint64_t imm){
  if(vb==32u&&!(s->f.target_features&AIR_FEATURE_AVX2))
    fe_error(s->at,"256-bit register SIMD requires AVX2");
  if(vb==64u&&!(s->f.target_features&AIR_FEATURE_AVX512F))
    fe_error(s->at,"512-bit register SIMD requires AVX512F");
  unsigned id=put(s,op,AIR_SVEC,a,b,aux,imm);
  s->f.v[id].vec_bytes=(uint8_t)vb;
  return id;
}
static unsigned get(Fn *s,CirId id);
static unsigned get_svec(Fn *s,CirId id){
  Value *v=&s->values[id];
  if(v->block==s->cur)return v->av;
  if(v->exported&&v->materialized_block==s->cur)return v->av;
  s->f.vars[v->var].uses++;
  unsigned av=put_vec(s,AIR_VGET,v->vec_bytes,0,0,0,v->var);
  v->av=av;v->materialized_block=s->cur;
  return av;
}
#include "cir_vector_transport.inc"
static unsigned get_vec(Fn *s,CirId id,unsigned vb){
  if(!id||id>=s->src->next_id||!s->values[id].block)
    fe_error(s->at,"CIR backend: undefined vector value %u",id);
  Value *v=&s->values[id];
  if(v->vec_capture&&v->vec_bytes==vb) {
    if(v->materialized_block!=s->cur)fe_error(s->at,"CIR backend: uninitialized vector snapshot");
    return v->av;
  }
  if(v->vec_local&&v->vec_bytes==vb){
    s->f.vars[v->var].uses++;
    return put_vec(s,AIR_VGET,vb,0,0,0,v->var);
  }
  if(v->is_vec_val&&v->vec_bytes==vb)return get_svec(s,id);
  if(vb==32&&s->vmem) {
    unsigned hit=vt_lookup(s,id);if(hit!=UINT_MAX)return hit;
    unsigned val=put_vec(s,AIR_V128_LOAD,vb,get(s,id),0,0,0);
    vt_record(s,id,val);return val;
  }
  return put_vec(s,AIR_V128_LOAD,vb,get(s,id),0,0,0);
}
static void plan_wide_divmod_params(Fn *s);
static unsigned frame(Fn *s,uint64_t size,uint64_t align);
static unsigned get(Fn *s,CirId id) {
  if(!id||id>=s->src->next_id||!s->values[id].block)fe_error(s->at,"CIR backend: undefined value %u",id);
  Value *v=&s->values[id];
  if(v->vec_local||v->is_vec_val){
    unsigned vb=v->vec_bytes;
    unsigned sv=get_vec(s,id,vb);
    unsigned home=frame(s,vb,vb);
    put_vec(s,AIR_V128_STORE,vb,home,sv,0,0);
    return home;
  }
  if(v->block==s->cur)return v->av;
  if(v->fixed_frame) {
    /* Fixed entry objects keep their RBP-relative identity through calls
       and branches. Recreate this address instead of giving it a vreg
       home and loading that pointer before each dereference. */
    if(v->materialized_block!=s->cur) {
      v->av=put(s,AIR_FRAME_ADDR,AIR_U64,0,0,0,(uint64_t)(int64_t)v->fixed_frame_offset);
      v->materialized_block=s->cur;
    }
    return v->av;
  }
  if(s->direct_ssa && s->direct_ssa->active && v->exported && !v->virtual_local) {
    ++s->ssa_forwarded;
    return v->av;
  }
  /* save() assigned this immutable CIR result its own compiler slot.
     Keep one local read per consuming block, not one per operand.
     A memory load's result is a snapshot, never a reusable memory read. */
  if(s->retain_exports && v->exported && !v->virtual_local && !v->block_value &&
     !v->scalar_writer && v->type.kind==CIR_INT && v->type.bits==64 && v->type.size==8 &&
     !v->type.abi && !(v->type.flags&~CIR_UNSIGNED)){
    if(v->materialized_block==s->cur){++s->retained_exports;return v->av;}
    ++s->f.vars[v->var].uses;
    v->av=put(s,AIR_VGET,word(s,v->type),0,0,0,v->var);
    v->materialized_block=s->cur;
    return v->av;
  }
  s->f.vars[v->var].uses++;
  return put(s,AIR_VGET,word(s,v->type),0,0,0,v->var);
}
static void save(Fn *s,CirId id,unsigned a){
  if(!id)return;
  Value *v=&s->values[id];v->av=a;
  if(s->direct_ssa && s->direct_ssa->active)return;
  if(v->exported){
    s->f.vars[v->var].uses++;
    if(v->is_vec_val)put_vec(s,AIR_VSET,v->vec_bytes,a,0,0,v->var);
    else put(s,AIR_VSET,word(s,v->type),a,0,0,v->var);
  }
}
static void export_if(Fn *s,unsigned from,CirId id) {
  if(!id)return;
  Value *v=&s->values[id];if(v->block!=from)v->exported=true;
}
/* Complete ordinary integer/pointer and IEEE f32/f64 loads and stores are
   candidates. Odd-width integers, _Bool, atomics, x87/f16 floats, and
   aggregate slot pieces use other storage/normalization contracts. */
static bool forwarded_type(CirType t){
  if((t.kind==CIR_INT||t.kind==CIR_PTR)&&!(t.flags&~CIR_UNSIGNED)&&
     (t.bits==8||t.bits==16||t.bits==32||t.bits==64)&&t.size==t.bits/8)
    return true;
  if(t.kind==CIR_INT&&!(t.flags&~(CIR_UNSIGNED|CIR_BOOL))&&(t.flags&CIR_BOOL)&&
     (t.bits==1||t.bits==8)&&t.size==1&&!t.abi)
    return true;
  return t.kind==CIR_FLOAT&&!t.flags&&(t.bits==32||t.bits==64)&&t.size==t.bits/8;
}
static bool same_forwarded_type(CirType a,CirType b){
  return a.kind==b.kind&&a.bits==b.bits&&a.size==b.size&&a.flags==b.flags;
}
/* A single ordinary store in the entry block can supply immutable SSA,
   including across loops/joins. Do not copy the slot address into AIR:
   export the *value* through the ordinary CIR-value path instead. */
static void entry_local_use(Fn *s,unsigned block,const CirInst *i){
  if(i->a&&s->values[i->a].entry_candidate){
    Value *v=&s->values[i->a];
    if(!v->private_bytes)v->entry_candidate=false;
    else if(i->op==CIR_STORE){
      if(block!=1||v->scalar_writer||!same_forwarded_type(i->type,s->values[i->b].type))
        v->entry_candidate=false;
      else v->scalar_writer=i->b;
    }else if(!v->scalar_writer||
             !same_forwarded_type(i->type,s->values[v->scalar_writer].type))
      v->entry_candidate=false;
    else v->entry_read=true;
  }
}
/* A private pointer initialized in the entry block has a reaching
   definition on every path, even if later stores change it. Unlike the
   single-writer entry optimization, keep those stores as AIR_VSETs.
   local_use separately rejects every escape, partial or volatile use. */
static void dispatch_pointer_use(Fn *s,bool entry,const CirInst *i){
  if(i->op!=CIR_LOAD&&i->op!=CIR_STORE)return;
  Value *v=&s->values[i->a];
  if(!v->fixed_frame||!v->private_bytes||v->reject_pointer)return;
  if(i->type.kind!=CIR_PTR||!same_forwarded_type(v->type,i->type)||
     (i->op==CIR_STORE&&!same_forwarded_type(i->type,s->values[i->b].type))||
     (!v->entry_pointer&&(!entry||i->op!=CIR_STORE)))
    v->reject_pointer=true;
  else v->entry_pointer=true;
}
static void local_use(Fn *s,const CirInst *i){
  /* Slot identity is a CIR_LOCAL definition, not an address that happens
     to compare equal after a cast. Reject any capture/derived use, or a
     direct access with a partial, volatile, or otherwise different size. */
  if(i->a){
    Value *v=&s->values[i->a];
    if((i->op!=CIR_LOAD&&i->op!=CIR_STORE)||
       !forwarded_type(i->type)||v->private_bytes!=i->type.size)v->private_bytes=0;
  }
  if(i->b)s->values[i->b].private_bytes=0;
  if(i->op==CIR_SELECT&&i->yes)s->values[i->yes].private_bytes=0;
  for(size_t n=0;n<cir_nargs(i);n++)s->values[cir_arg(i,n)].private_bytes=0;
  const CirAsm *ca=cir_assembly(i);
  if(ca)for(size_t n=0;n<ca->nops;n++){
    s->values[ca->ops[n].address].private_bytes=0;
    s->values[ca->ops[n].value].private_bytes=0;
  }
}
static void call_result_use(Fn *s,const CirInst *i){
  /* Register-returned aggregates spill into an 8-byte-aligned private home.
     Copy into a naturally aligned home if any use can expose or require the
     object's address (such as decaying an array member inside a returned
     vector wrapper), while keeping ordinary value-only returns zero-copy. */
  if(i->a&&s->values[i->a].reg_ret_candidate&&
     !(i->op==CIR_RETURN&&byref(s->src->result)))
    s->values[i->a].align_call_result=true;
  if(i->b&&s->values[i->b].reg_ret_candidate&&i->op!=CIR_COPY)
    s->values[i->b].align_call_result=true;
  const CirType *ctypes=cir_arg_types(i);
  for(size_t n=0;n<cir_nargs(i);n++){
    CirId id=cir_arg(i,n);
    if(!id||!s->values[id].reg_ret_candidate)continue;
    CirType at=ctypes?ctypes[n]:s->values[id].type;
    if(i->op!=CIR_CALL||!byref(at))
      s->values[id].align_call_result=true;
  }
  const CirAsm *ca=cir_assembly(i);
  if(ca)for(size_t n=0;n<ca->nops;n++){
    const CirAsmOperand *o=ca->ops+n;
    if(o->address&&s->values[o->address].reg_ret_candidate)
      s->values[o->address].align_call_result=true;
    if(o->value&&s->values[o->value].reg_ret_candidate){
      bool vec_in=!s->f.x64_no_sse&&!o->output&&!o->address&&
        !strcmp(o->constraint,"x")&&o->type.kind==CIR_AGG&&
        air_x64_vec_abi_bytes(o->type.abi)==o->type.size&&
        (o->type.size==16||(o->type.size==32&&s->f.use_avx))&&
        !(o->type.flags&(CIR_VOLATILE|CIR_ATOMIC|CIR_SEG_MASK));
      if(!vec_in)s->values[o->value].align_call_result=true;
    }
  }
}
static unsigned frame_at(Fn *s,int offset,uint64_t align) {
  unsigned addr=put(s,AIR_FRAME_ADDR,AIR_U64,0,0,0,(uint64_t)(int64_t)offset);
  if(align>8){
    addr=put(s,AIR_ADD,AIR_U64,addr,rawimm(s,align-1),0,0);
    addr=put(s,AIR_AND,AIR_U64,addr,rawimm(s,-align),0,0);
  }
  return addr;
}
static unsigned frame(Fn *s,uint64_t size,uint64_t align) {
  if(!align)align=1;
  if((align&(align-1))||align>INT_MAX||size>INT_MAX)fe_error(s->at,"CIR backend: invalid stack object");
  /* AIR's frame base is guaranteed word-aligned, but may be 8 mod 16.
     Overallocate larger-alignment locals and round their addresses at runtime. */
  uint64_t need=(unsigned)s->f.frame_size+size+(align>8?align-1:0);
  need=(need+7)&~UINT64_C(7);
  if(need>INT_MAX/2)fe_error(s->at,"CIR backend: stack frame too large");
  int prior=s->f.frame_size;unsigned raw=s->f.nv;
  s->f.frame_size=(int)need;
  unsigned addr=frame_at(s,-(int)need,align);
  if(size==16&&align<=16&&s->src->len==1&&addr<256&&s->nabi_homes<16&&
     air_function_feature_enabled(&s->f,AIR_OPT_FEATURE_X64_ABI_TRANSFER)){
    unsigned j=s->nabi_homes++;s->abi_homes[j].raw=raw;s->abi_homes[j].root=addr;s->abi_homes[j].limit=-prior;
  }
  return addr;
}
static unsigned cast(Fn *s,unsigned a,CirType from,CirType to) {
  if(to.flags&CIR_BOOL)return truth(s,a,from);
  AirType t=word(s,to);
  if(fp(to)&&fp(from))return to.bits==from.bits?a:put(s,AIR_FCONVERT,t,a,0,0,0);
  if(fp(to))return put(s,uns(from)?AIR_U2F:AIR_I2F,t,a,0,0,0);
  if(fp(from))a=put(s,uns(to)?AIR_F2U:AIR_F2I,t,a,0,0,0);
  else if(air_int_width(s->f.v[a].type)==32&&air_int_width(t)==64){
    if(to.kind==CIR_PTR||to.bits>=64)
      return put(s,uns(from)?AIR_ZEXT:AIR_SEXT,t,a,0,4,0);
    if(to.bits>32)a=widen_to_64(s,a,from);
  }
  return normalize(s,a,to);
}
static AirStackArg memory_arg(Fn *s,CirType t){
  if(air_x64_vec_abi_bytes(t.abi))t.align=air_x64_vec_abi_bytes(t.abi);
  if(!t.size || !air_sysv_stack_arg_valid((AirStackArg){.size=t.size,.align=t.align}) ||
     (t.align>16 && (s->target!=CIR_TARGET_X86_64 || s->llvm_module)))fe_error(s->at,"unsupported alignment or size for SysV memory argument");
  /* Even typedefs with reduced object alignment need a full aligned
     SSEUP carrier when no XMM register is available. */
  return (AirStackArg){.size=t.size,.align=t.abi==AIR_ABI_SSE128?16:t.align};
}
static unsigned byte_offset(Fn *s,unsigned base,unsigned off){
  return off?put(s,AIR_ADD,AIR_U64,base,rawimm(s,off),0,0):base;
}
static unsigned read_abi_word(Fn *s,unsigned addr,unsigned off,unsigned n,unsigned cls){
  if(n>8)n=8;
  unsigned val=0;
  for(unsigned j=0;j<n;){
    unsigned rem=n-j,w=rem>=8?8:rem>=4?4:rem>=2?2:1;
    unsigned x=put(s,AIR_LOAD,AIR_U64,byte_offset(s,addr,off+j),0,(int)w,0);
    if(j){
      x=put(s,AIR_SHL,AIR_U64,x,rawimm(s,j*8),0,0);
      val=put(s,AIR_OR,AIR_U64,val,x,0,0);
    }else val=x;
    j+=w;
  }
  return cls==AIR_ABI_SSE?put(s,AIR_BITCAST_I2F,AIR_F64,val,0,0,0):val;
}
static void arg_push(Fn *s,AirCallArg arg){
  AirFunction *f=&s->f;
  f->call_args=more(f->call_args,&f->call_argcap,f->ncall_args+1,sizeof *f->call_args);
  f->call_args[f->ncall_args++]=arg;
}

/* Exact Posit identities that remove a runtime call. They are valid for
 * every encoding, including NaR and zero, and never round: they either
 * return an operand, a constant, or the exact two's-complement negation.
 * The general add/sub/mul/div stay with the reference kernel: a fully
 * inlined AIR recipe was measured 2-5x slower (see tests/posit/README.md). */
enum { POSIT_RT_ADD, POSIT_RT_SUB, POSIT_RT_MUL, POSIT_RT_DIV };
typedef struct { const char *name; unsigned width, op; } PositRuntimeName;
static const PositRuntimeName posit_runtime_names[] = {
  {C23_POSIT_RT_SYMBOL(32,add),32,POSIT_RT_ADD},
  {C23_POSIT_RT_SYMBOL(32,sub),32,POSIT_RT_SUB},
  {C23_POSIT_RT_SYMBOL(32,mul),32,POSIT_RT_MUL},
  {C23_POSIT_RT_SYMBOL(32,div),32,POSIT_RT_DIV},
  {C23_POSIT_RT_SYMBOL(64,add),64,POSIT_RT_ADD},
  {C23_POSIT_RT_SYMBOL(64,sub),64,POSIT_RT_SUB},
  {C23_POSIT_RT_SYMBOL(64,mul),64,POSIT_RT_MUL},
  {C23_POSIT_RT_SYMBOL(64,div),64,POSIT_RT_DIV},
};
static const PositRuntimeName *posit_runtime_name(const char *sym){
  if(!sym)return NULL;
  for(unsigned i=0;i<sizeof posit_runtime_names/sizeof *posit_runtime_names;i++)
    if(!strcmp(sym,posit_runtime_names[i].name))return &posit_runtime_names[i];
  return NULL;
}
/* Peel the word-width normalization around a literal carrier. */
static int posit_constant(const AirFunction *f,unsigned id,uint64_t mask,uint64_t *out){
  const AirValue *v=&f->v[id];
  if(v->op==AIR_COPY)return posit_constant(f,v->a,mask,out);
  if(v->op==AIR_IMM){*out=v->imm&mask;return 1;}
  if((v->op==AIR_ZEXT||v->op==AIR_SEXT)&&v->aux==4){
    uint64_t x;
    if(!posit_constant(f,v->a,UINT32_MAX,&x))return 0;
    if(v->op==AIR_SEXT&&(x>>31))x|=UINT64_C(0xffffffff00000000);
    *out=x&mask;return 1;
  }
  return 0;
}
static unsigned posit_negate(Fn *s,unsigned v){
  return put(s,AIR_SUB,AIR_U64,rawimm(s,0),v,0,0);
}
static int posit_runtime_fold(Fn *s,const PositRuntimeName *rt,unsigned *args,
                              size_t argc,unsigned *out){
  if(argc!=2)return 0;
  AirFunction *f=&s->f;
  uint64_t sign=UINT64_C(1)<<(rt->width-1), mask=(sign<<1)-1, one=sign>>1;
  uint64_t neg_one=(0-one)&mask;
  unsigned av=args[0],bv=args[1];
  uint64_t ai=0,bi=0;
  int ac=posit_constant(f,av,mask,&ai), bc=posit_constant(f,bv,mask,&bi);
  /* NaR is absorbing for all four operations. */
  if((ac&&ai==sign)||(bc&&bi==sign)){*out=rawimm(s,sign);return 1;}
  if(ac&&bc){
    uint64_t r;
    if(rt->width==32){
      uint32_t x=(uint32_t)ai,y=(uint32_t)bi;
      r=rt->op==POSIT_RT_ADD?air_posit32_add(x,y):rt->op==POSIT_RT_SUB?air_posit32_sub(x,y)
       :rt->op==POSIT_RT_MUL?air_posit32_mul(x,y):air_posit32_div(x,y);
    }else{
      r=rt->op==POSIT_RT_ADD?air_posit64_add(ai,bi):rt->op==POSIT_RT_SUB?air_posit64_sub(ai,bi)
       :rt->op==POSIT_RT_MUL?air_posit64_mul(ai,bi):air_posit64_div(ai,bi);
    }
    *out=rawimm(s,r);return 1;
  }
  switch(rt->op){
  case POSIT_RT_ADD:
    if(bc&&!bi){*out=av;return 1;}
    if(ac&&!ai){*out=bv;return 1;}
    break;
  case POSIT_RT_SUB:
    if(bc&&!bi){*out=av;return 1;}
    /* Unary minus is exact two's-complement negation: zero and NaR map
     * to themselves. Emit it as ordinary AIR so the scheduler can see it. */
    if(ac&&!ai){*out=posit_negate(s,bv);return 1;}
    break;
  case POSIT_RT_MUL:
    if(ac&&ai==one){*out=bv;return 1;}
    if(bc&&bi==one){*out=av;return 1;}
    if(ac&&ai==neg_one){*out=posit_negate(s,bv);return 1;}
    if(bc&&bi==neg_one){*out=posit_negate(s,av);return 1;}
    break;
  case POSIT_RT_DIV:
    if(bc&&!bi){*out=rawimm(s,sign);return 1;}
    if(bc&&bi==one){*out=av;return 1;}
    /* x / (-1) is exact negation; (-1) / x still rounds a reciprocal. */
    if(bc&&bi==neg_one){*out=posit_negate(s,av);return 1;}
    break;
  }
  return 0;
}
static unsigned rv64_abi_extend(Fn *s,unsigned v,CirType t){
  /* RISC-V LP64D psABI requires 32-bit unsigned integers in registers/stack
     to be sign-extended to 64 bits (sext.w / addiw rd, rs1, 0). */
  if(s->target==CIR_TARGET_RV64&&t.kind==CIR_INT&&!(t.flags&CIR_BOOL)&&t.bits==32&&uns(t))
    return put(s,AIR_SEXT,AIR_I64,v,0,4,0);
  return v;
}
static void require_risc_abi_type(Fn *s,CirType t,bool allow_void,const char *what){
  if(s->target==CIR_TARGET_X86_64)return;
  if(t.kind==CIR_VOID){
    if(!allow_void)fe_error(s->at,"%s: invalid void ABI type",what);
    return;
  }
  if(t.kind==CIR_AGG)
    fe_error(s->at,"%s: by-value aggregate ABI is not supported for this target",what);
  if(awide(t))
    fe_error(s->at,"%s: wide (>64-bit) integer ABI is not supported for this target",what);
  if(t.kind==CIR_FLOAT&&t.bits>64)
    fe_error(s->at,"%s: long double ABI is not supported for this target",what);
}
static unsigned return_buffer(Fn *s) {
  if(s->src->len==1)return s->retbuf;
  ++s->f.vars[s->retbuf].uses;
  return put(s,AIR_VGET,AIR_U64,0,0,0,s->retbuf);
}
static unsigned call_result(Fn *s,CirId dest,const char *sym,unsigned addr,unsigned *args,CirType *types,size_t argc,CirType ret,bool variadic,size_t nfixed) {
  AirFunction *f=&s->f;
  const PositRuntimeName *posit=posit_runtime_name(sym);
  if(posit){
    unsigned folded;
    if(posit_runtime_fold(s,posit,args,argc,&folded))return normalize_abi(s,folded,ret);
  }
  require_risc_abi_type(s,ret,true,"call return");
  for(size_t i=0;i<argc;i++)require_risc_abi_type(s,types[i],false,"call argument");
  bool hidden=bymemory(ret)&&!air_x87_result_slots(ret.abi),empty_ret=empty_abi(ret);
  unsigned start=f->ncall_args,abi=reg_abi(ret);
  AbiBank bank={.gp=hidden};
  unsigned result=0;
  int32_t result_slot=0;
  if(hidden){
    unsigned dst=dest==UINT_MAX?return_buffer(s):dest?get(s,dest):frame(s,ret.size,ret.align);
    arg_push(s,(AirCallArg){.val=dst});ret=ptr_type();
  }else if(abi){
    /* The ABI spill uses the raw frame displacement. x87 loads/stores
       do not require a 16-byte aligned temporary. */
    if(dest){
      result_slot=s->values[dest].fixed_frame_offset;
      result=put(s,AIR_FRAME_ADDR,AIR_U64,0,0,0,(uint64_t)(int64_t)result_slot);
    }else{
      result=frame(s,air_x64_result_home_bytes(abi),8);
      result_slot=(int32_t)f->v[result].imm;
    }
    ret=ptr_type();
  }
  unsigned fixed_slots=f->ncall_args-start; /* implicit sret is a fixed pointer */
  for(size_t i=0;i<argc;i++){
    /* Evaluation already happened in CIR; zero-sized values use no ABI slot. */
    if(empty_abi(types[i]))continue;
    (void)word(s,types[i]);unsigned a=variadic&&i>=nfixed&&air_x64_vec_abi_bytes(types[i].abi)>16?0:alloc_regabi(&bank,types[i]);
    if(air_x64_vec_abi_bytes(a)){
      arg_push(s,(AirCallArg){.val=args[i],.is_f64=air_x64_vec_arg_class(a)});
    }else if(a){
      for(unsigned j=0;a;a>>=2,j++)if(a&3){
        unsigned x=read_abi_word(s,args[i],8*j,types[i].size-8*j,a&3);
        arg_push(s,(AirCallArg){.val=x,.is_f64=(a&3)==AIR_ABI_SSE});
      }
    }else {
      unsigned arg_val=rv64_abi_extend(s,args[i],types[i]);
      AirCallArg a1={.val=arg_val,.is_f64=fp(types[i])};
      if(byref(types[i]))a1.on_stack=memory_arg(s,types[i]);
      arg_push(s,a1);
    }
    if(i<nfixed)fixed_slots=f->ncall_args-start;
  }
  /* Wasm emission uses AIR's late-link ABI: direct calls are addressed by
     the callee's symbol slot so the Wasm bundle emitter can turn them into
     plain `call` instructions. Indirect calls keep the function-pointer
     value, which the module maps to a table index. */
  bool wasm_direct=false;
  if((s->target==CIR_TARGET_WASM64||s->target==CIR_TARGET_WASM32)&&sym){
    unsigned sid=symbol(s->symbols,sym,false);
    addr=put(s,AIR_IMM,AIR_U64,0,0,0,
             (uint64_t)AIR_WASM_GUEST_ADDR_BASE+(uint64_t)sid);
    wasm_direct=true;
  }else if((s->target==CIR_TARGET_WASM64&&!sym)){
    s->wasm_table=true;
  }
  f->calls=more(f->calls,&f->callcap,f->ncalls+1,sizeof *f->calls);
  unsigned ci=f->ncalls++;
  f->calls[ci]=(AirCall){.arg_start=start,.nargs=f->ncall_args-start,.ret_f64=fp(ret),
    /* On AArch64 and RV64, is_short==2 requests a direct PC-relative call
       (BL / R_AARCH64_CALL26 or AUIPC+JALR / R_RISCV_CALL_PLT) instead of
       loading through a JIT pointer cell. */
    .is_short=wasm_direct?0:(sym?(s->target!=CIR_TARGET_X86_64?2:1):0),
    .short_data_idx=sym?(int)symbol(s->symbols,sym,false):0,.is_vararg=variadic,.vararg_fixed=variadic?fixed_slots:0,
    .sysv_ret_abi=(uint8_t)abi,.sysv_ret_offset=result_slot};
  unsigned value=put(s,AIR_CALL,word(s,ret),addr,0,(int)ci,0);
  if(abi&&!dest&&air_function_feature_enabled(f,AIR_OPT_FEATURE_X64_ABI_TRANSFER)){
    s->fresh_abi_home=result;s->fresh_abi_call_plus1=value+1;
  }
  return abi?result:empty_ret?frame(s,1,ret.align):normalize_abi(s,value,ret);
}
static unsigned call(Fn *s,const char *sym,unsigned addr,unsigned *args,CirType *types,size_t argc,CirType ret,bool variadic,size_t nfixed) {
  return call_result(s,0,sym,addr,args,types,argc,ret,variadic,nfixed);
}
static unsigned copy_object(Fn *s,CirType t,unsigned dst,unsigned src) {
  unsigned result;
  if(air_lower_small_copy(s,cir_emit_scalar,AIR_U64,dst,src,t.size,&result))
    return result;
  CirType st={.kind=CIR_INT,.bits=64,.size=8,.align=8,.flags=CIR_UNSIGNED};
  unsigned vals[]={dst,src,rawimm(s,t.size)};CirType ty[]={ptr_type(),ptr_type(),st};
  return call(s,"memmove",0,vals,ty,3,ptr_type(),false,0);
}
static unsigned mem_width(Fn *s,CirType t) {
  unsigned n=t.size;
  if(n!=1&&n!=2&&n!=4&&n!=8)fe_error(s->at,"CIR backend: unsupported scalar memory width %u",n);
  return n;
}
static unsigned scalar_mem_aux(CirType t,unsigned width,bool load) {
  AirIntegerStorage storage;
  /* These facts describe the access, not nominal types or bit-field layout.
   * Keep volatile, atomic, segmented and noninteger forms on their old path. */
  if(t.kind==CIR_INT&&!(t.flags&~CIR_UNSIGNED)&&
     air_query_integer_storage((t.flags&CIR_UNSIGNED)?
       AIR_STORAGE_UNSIGNED_INTEGER:AIR_STORAGE_SIGNED_INTEGER,t.bits,width,t.align,&storage))
    return load?air_integer_storage_load_aux(storage):air_integer_storage_store_aux(storage);
  return width|(fp(t)?32:load&&!uns(t)?16:0);
}
#include "cir_air_asm_placement.inc"
#include "cir_air_asm_proof.inc"
#include "cir_air_asm.inc"
#include "cir_air_bit_intrinsics.inc"
#include "cir_air_wide.inc"
#include "cir_air_va.inc"
#include "cir_air_overflow.inc"
#include "cir_air_atomic.inc"
#include "cir_air_shared.inc"
static unsigned cir_block_succs(const CirFn *, unsigned, unsigned *, unsigned);
#include "cir_sroa.inc"
#include "cir_air_pair.inc"
static unsigned widen_abi(Fn *s,unsigned p,CirType t){
  if(awide(t))return whome(s,wnorm(s,wread(s,p),t),t);
  return p;
}
/* Publish the ELF spelling at exactly the native block offset selected by
   AIR. A marker consumes no instruction bytes and never reassembles code. */
static void mark_elf_label(Fn *s,const char *sym){
  AirFunction *f=&s->f;unsigned idx=f->nasms;
  f->asms=more(f->asms,&f->asmcap,idx+1,sizeof *f->asms);
  s->raw_text=more(s->raw_text,&s->raw_cap,idx+1,sizeof *s->raw_text);
  size_t n=strlen(sym);char *text=fe_alloc(n+2);
  memcpy(text,sym,n);text[n]=':';
  s->raw_text[idx]=text;
  f->asms[idx]=(AirRawAsm){.reloc_start=idx,.nrelocs=1,.x64_fragment=AIR_X64_FRAGMENT_ELF_LABEL};
  f->nasms++;put(s,AIR_RAW_ASM,AIR_U64,0,0,(int)idx,0);
}
#if AIR_EXPERIMENTAL_SHARED_CIR_SCALAR || AIR_EXPERIMENTAL_SHARED_CIR_CFG || AIR_EXPERIMENTAL_SHARED_CIR_LOOP
static bool cir_shared_i64(CirType t){
  return t.kind==CIR_INT&&t.bits==64&&t.size==8&&!t.flags&&!t.abi;
}
#endif
#if AIR_EXPERIMENTAL_SHARED_CIR_SCALAR
static bool cir_classify_scalar(const Fn *s,const CirInst *i,AirCirScalarBinaryOp *op){
  switch(i->op){
  case CIR_ADD: *op=AIR_CIR_SCALAR_ADD; break;
  case CIR_SUB: *op=AIR_CIR_SCALAR_SUB; break;
  case CIR_MUL: *op=AIR_CIR_SCALAR_MUL; break;
  case CIR_AND: *op=AIR_CIR_SCALAR_AND; break;
  case CIR_OR:  *op=AIR_CIR_SCALAR_OR; break;
  case CIR_XOR: *op=AIR_CIR_SCALAR_XOR; break;
  default: return false;
  }
  if(!i->a||!i->b||!cir_shared_i64(i->type)||
     !cir_shared_i64(s->values[i->a].type)||!cir_shared_i64(s->values[i->b].type))return false;
  return true;
}
static bool cir_try_shared_binary(Fn *s,const CirInst *i,unsigned a,unsigned b,
                                  unsigned *result){
  AirValue v;
  AirCirScalarBinaryOp op;
#if AIR_EXPERIMENTAL_SHARED_CIR_COLUMNS
  unsigned slot=air_cir_columns_lower(s->shared_columns,s->shared_order,i->id,AIR_I64,AIR_I64,a,b,&v);
  if(!slot)return false;
  op=(AirCirScalarBinaryOp)s->shared_columns->ops[slot-1];
#if AIR_EXPERIMENTAL_SHARED_CIR_SCALAR >= 2
  fprintf(stderr,"shared-cir-column: C23 %s %u %u\n",s->src->name,slot,(unsigned)op);
#endif
#else
  if(!cir_classify_scalar(s,i,&op)||
     !air_cir_lower_scalar_binary((AirCirScalarBinary){op,AIR_I64,AIR_I64,AIR_I64,a,b},&v))return false;
#endif
  (void)op;
#if AIR_EXPERIMENTAL_SHARED_CIR_SCALAR >= 2
  fprintf(stderr,"shared-cir: C23 %s %u\n",s->src->name,(unsigned)op);
#endif
  *result=normalize(s,put(s,v.op,v.type,v.a,v.b,v.aux,v.imm),i->type);
  return true;
}
#endif
/* Select from typed CIR before allocation, not from already-assigned x86
 * registers. Bound search to 16 preceding same-block instructions. Other
 * users of either shift/input remain valid; ordinary DCE removes dead legs. */
static const CirInst *rotate_def(const CirBlock *b,size_t k,CirId id){
  if(!id)return NULL;
  size_t end=k>16?k-16:0;
  for(size_t n=k;n>end;){--n;if(b->inst[n].id==id)return &b->inst[n];}
  return NULL;
}
static bool rotate_word(CirType t,unsigned w){
  return t.kind==CIR_INT&&t.flags==CIR_UNSIGNED&&t.bits==w&&t.size==w/8;
}
static bool rotate_count(const CirBlock *b,size_t k,CirId id,unsigned w,unsigned *n){
  const CirInst *d=rotate_def(b,k,id);
  if(d&&d->op==CIR_CAST&&rotate_word(d->type,w))d=rotate_def(b,(size_t)(d-b->inst),d->a);
  if(!d||d->op!=CIR_CONST||d->type.kind!=CIR_INT||!d->type.bits||d->type.bits>64||
     d->type.flags&~CIR_UNSIGNED||!d->imm||d->imm>=w||
     (d->type.bits<64&&d->imm>=(UINT64_C(1)<<d->type.bits))||
     (!(d->type.flags&CIR_UNSIGNED)&&d->imm>=(UINT64_C(1)<<(d->type.bits-1))))return false;
  *n=(unsigned)d->imm;return true;
}
static bool rotate_input(Fn *s,const CirBlock *b,size_t k,CirId a,CirId z,unsigned w){
  if(!rotate_word(s->values[a].type,w)||!rotate_word(s->values[z].type,w))return false;
  if(a==z)return true; /* immutable typed SSA value, including ordinary reads */
  const CirInst *l=rotate_def(b,k,a),*r=rotate_def(b,k,z);
  if(!l||!r||l->op!=CIR_LOAD||r->op!=CIR_LOAD||l->a!=r->a||
     s->values[l->a].private_bytes!=w/8)return false;
  /* Distinct loads must be of the very same private, full-width local.
     Do not cross effects, memory writes, calls or opaque operations. */
  if(l>r){const CirInst *tmp=l;l=r;r=tmp;}
  for(const CirInst *p=l+1;p<r;++p)
    switch(p->op){
      case CIR_CONST:case CIR_CAST:case CIR_SHL:case CIR_SHR:break;
      default:return false;
    }
  return true;
}
static bool lower_rotate(Fn *s,const CirBlock *b,size_t k,unsigned *out){
  const CirInst *i=&b->inst[k];
  unsigned w=i->type.bits;
  if(!s->rotate_idioms||i->op!=CIR_OR||(w!=32&&w!=64)||!rotate_word(i->type,w))return false;
  const CirInst *r=rotate_def(b,k,i->a),*l=rotate_def(b,k,i->b);
  if(!r||!l)return false;
  if(r->op==CIR_SHL){const CirInst *p=r;r=l;l=p;}
  if(r->op!=CIR_SHR||l->op!=CIR_SHL||!rotate_word(r->type,w)||!rotate_word(l->type,w))return false;
  unsigned rc,lc;
  if(!rotate_count(b,(size_t)(r-b->inst),r->b,w,&rc)||
     !rotate_count(b,(size_t)(l-b->inst),l->b,w,&lc)||rc+lc!=w||
     !rotate_input(s,b,k,r->a,l->a,w))return false;
  s->stored_local=0;
  unsigned rsrc=get(s,r->a);
  if(air_int_width(s->f.v[rsrc].type)==32)rsrc=put(s,AIR_ZEXT,AIR_U64,rsrc,0,4,0);
  unsigned ror=put(s,AIR_WORD_BUILTIN,AIR_U64,rsrc,0,air_word_builtin_mode(AIR_WORD_OP_ROR,w/8,rc),0);
  *out=normalize(s,ror,i->type);
  return true;
}
/* Narrow wrapping arithmetic observes only its low result-width bits from
   each input. A sign/zero extension retaining at least those bits can be
   bypassed on this use without changing its other, full-width consumers.
   Do not move or repeat its source (which may be an observable load/call).
   The result's usual signed/unsigned normalization remains in place. */
static unsigned lowbits_operand(Fn *s,unsigned id,unsigned bytes){
  for(unsigned n=0;n<4;n++){
    const AirValue *v=&s->f.v[id];
    if((v->op!=AIR_ZEXT&&v->op!=AIR_SEXT)||(v->aux!=1&&v->aux!=2&&v->aux!=4)||
       (unsigned)v->aux<bytes||v->a>=id||
       air_int_width(v->type)!=64||air_int_width(s->f.v[v->a].type)!=64)break;
    id=v->a;
    if(s->verbose_asm)s->lowbits_edges++;
  }
  return id;
}
/* Source va_arg is typed; only default-promoted scalar ABI forms are
 * admitted to the initial semantic AIR consumer. The CIR address result
 * is a private temporary, not a byte-offset guess into the ABI register image. */
static AirVaArgKind cir_va_scalar_kind(CirType t){
  if(t.abi || t.flags&~CIR_UNSIGNED || t.align!=t.size)return 0;
  if(t.kind==CIR_PTR&&t.bits==64&&t.size==8)return AIR_VA_PTR;
  if(t.kind==CIR_FLOAT&&t.bits==64&&t.size==8&&!t.flags)return AIR_VA_F64;
  if(t.kind==CIR_INT&&t.bits==32&&t.size==4)return uns(t)?AIR_VA_U32:AIR_VA_I32;
  if(t.kind==CIR_INT&&t.bits==64&&t.size==8)return uns(t)?AIR_VA_U64:AIR_VA_I64;
  return 0;
}
static unsigned lower_llvm_va_arg(Fn *s,unsigned cursor,CirType t){
  AirVaArgKind k=cir_va_scalar_kind(t);
  if(!k)fe_error(s->at,"unsupported semantic scalar va_arg");
  unsigned result=put(s,AIR_VA_ARG,word(s,t),cursor,0,k,0);
  unsigned dst=frame(s,t.size,t.align);
  put(s,AIR_STORE,AIR_U64,dst,result,(int)scalar_mem_aux(t,t.size,false),0);
  return dst;
}
/* Only the exact empty gcc-compatible tied +r compiler guard is
 * admitted by typed LLVM. Do not reuse native pin/raw assembly state. */
static bool cir_llvm_reg_guard(const CirInst *i){
  const CirAsm *a=i->asm_data;
  if(!a||!a->extended||!a->text||*a->text||a->nops!=1||!a->ops||
     a->clobbers.len||a->labels.len||a->label_spellings.len||i->a||i->b||i->id)
    return false;
  const CirAsmOperand *o=a->ops;CirType t=o->type;
  return o->output&&o->address&&!o->value&&!o->fixed_register&&!o->symbol&&
    !o->stack_pointer&&!o->integer_const&&o->constraint&&!strcmp(o->constraint,"+r")&&
    !t.abi&&!(t.flags&~CIR_UNSIGNED)&&
    ((t.kind==CIR_PTR&&t.bits==64&&t.size==8)||
     (t.kind==CIR_INT&&(t.bits==32||t.bits==64)&&t.size==t.bits/8));
}
static unsigned lower_llvm_reg_guard(Fn *s,const CirInst *i){
  if(!cir_llvm_reg_guard(i))fe_error(i->loc,"unsupported typed LLVM inline assembler");
  const CirAsmOperand *o=i->asm_data->ops;CirType t=o->type;
  unsigned addr=get(s,o->address),n=t.size;
  unsigned in=put(s,AIR_LOAD,AIR_U64,addr,0,(int)scalar_mem_aux(t,n,true),0);
  unsigned out=put(s,AIR_C_REG_GUARD,AIR_U64,in,0,(int)t.bits,i->asm_data->is_volatile);
  put(s,AIR_STORE,AIR_U64,addr,out,(int)scalar_mem_aux(t,n,false),0);
  return 0;
}
/* UINT_MAX is outside the AIR value range. A handled store returns zero. */
static unsigned lower_vector(Fn *s,const CirInst *i){
  if(s->target!=CIR_TARGET_X86_64||s->f.x64_no_sse)
    fe_error(i->loc,"native vector intrinsic requires x86-64 SSE2");
  /* imm=0 is the legacy memory-form 128-bit builtin. The typed wide
     variant uses the existing vector-to-scalar comparison-mask operation:
     a signed byte is negative exactly when its high bit is set. */
  if(i->op==CIR_VECTOR_MOVEMASK&&i->imm==32){
    unsigned a=get_vec(s,i->a,32u);
    unsigned z=put_vec(s,AIR_V128_SPLAT_RR,32u,rawimm(s,0),0,0,1);
    return normalize(s,put(s,AIR_VEC_CMP_MASK,AIR_U64,a,z,AIR_CC_SLT,1),i->type);
  }
  if(i->op==CIR_VECTOR_LANE){
    unsigned vb=i->type.size;
    unsigned va=get_vec(s,i->a,vb);
    unsigned vb_id=i->b?get_vec(s,i->b,vb):va;
    return put_vec(s,AIR_V128_LANE_RR,vb,va,vb_id,(int)i->imm,i->hi);
  }
  if(i->op==CIR_VECTOR_BLENDV){
    unsigned va=get_vec(s,i->a,32u);
    unsigned vb=get_vec(s,i->b,32u);
    unsigned vm=get_vec(s,cir_arg(i,0),32u);
    unsigned out=put_vec(s,AIR_V256_FMADD_RR,32u,va,vb,AIR_LANE_BLENDV,i->subop);
    s->f.v[out].c=vm;
    return out;
  }
  if(i->op==CIR_VECTOR_SPLAT){
    unsigned vb=i->type.size;
    unsigned sc=get(s,i->a);
    if(air_int_width(s->f.v[sc].type)==32)sc=put(s,AIR_ZEXT,AIR_U64,sc,0,4,0);
    return put_vec(s,AIR_V128_SPLAT_RR,vb,sc,0,0,i->imm);
  }
  if(i->op==CIR_VECTOR_MEM){
    unsigned ptr=get(s,i->a);
    int aux=i->imm?AIR_VEC_MEM_ALIGNED:0;
    if(i->id){
      if(s->vmem&&i->type.size==32&&!i->imm){
        unsigned hit=vt_lookup(s,i->a);if(hit!=UINT_MAX)return hit;
      }
      unsigned val=put_vec(s,AIR_V128_LOAD,i->type.size,ptr,0,aux,0);
      if(s->vmem&&i->type.size==32)vt_record(s,i->a,val);
      return val;
    }
    unsigned sv=get_vec(s,i->b,(unsigned)i->hi);
    put_vec(s,AIR_V128_STORE,(unsigned)i->hi,ptr,sv,aux,0);
    if(s->vmem)vt_after_store(s,i->a,(unsigned)i->hi,sv);
    return 0;
  }
  if(i->op==CIR_COPY&&i->a&&s->values[i->a].vec_capture) {
    Value *dst=&s->values[i->a];unsigned snapshot=get_vec(s,i->b,dst->vec_bytes);
    dst->av=snapshot;dst->materialized_block=s->cur;return 0;
  }
  if(i->op==CIR_COPY&&i->a&&s->values[i->a].vec_local&&
     i->type.size==s->values[i->a].vec_bytes){
    Value *dv=&s->values[i->a];
    unsigned sv=get_vec(s,i->b,dv->vec_bytes);
    ++s->f.vars[dv->var].uses;
    put_vec(s,AIR_VSET,dv->vec_bytes,sv,0,0,dv->var);
    return 0;
  }
  if(i->op==CIR_COPY&&i->b&&!(i->type.flags&(CIR_VOLATILE|CIR_ATOMIC|CIR_SEG_MASK))){
    Value *src=&s->values[i->b];
    if ((s->vmem&&vt_vec32(i->type))||((src->vec_local||src->is_vec_val||src->vec_capture)&&
         src->vec_bytes==i->type.size)){
      unsigned dst=get(s,i->a), sv=get_vec(s,i->b,(unsigned)i->type.size);
      put_vec(s,AIR_V128_STORE,(unsigned)i->type.size,dst,sv,0,0);
      if (s->vmem)vt_after_store(s,i->a,(unsigned)i->type.size,sv);
      return dst;
    }
  }
  if(i->op==CIR_CAST&&i->id&&s->values[i->id].is_vec_val){
    return get_vec(s,i->a,s->values[i->id].vec_bytes);
  }
  return UINT_MAX;
}

static CirId regword_root(const RegwordLocal *locals,CirId id){
  return locals[id].root?locals[id].root:id;
}
static RegwordLocal *regword(Fn *s,CirId id){
  return s->regword_local+regword_root(s->regword_local,id);
}
/* A CIR value is local to one AIR block. Transport a snapshot across
 * blocks through its virtual slot, retaining repeated reads locally. */
static unsigned regword_read(Fn *s,RegwordLocal *p){
  if(p->slot&&p->stamp!=s->cur){
    unsigned var=s->values[p->slot].var;
    ++s->f.vars[var].uses;
    p->value=put(s,AIR_VGET,AIR_U64,0,0,0,var);p->stamp=s->cur;
  }
  return p->value;
}
static void regword_write(Fn *s,RegwordLocal *p,unsigned v){
  if(p->slot){
    unsigned var=s->values[p->slot].var;
    ++s->f.vars[var].uses;
    put(s,AIR_VSET,AIR_U64,v,0,0,var);p->stamp=s->cur;
  }
  p->value=v;
}
static unsigned lower(Fn *s,const CirInst *i) {

  if(s->tail_source){
    if(i->op==CIR_STORE&&s->tail_no_store[i->a])return 0;
    if(i->op==CIR_LOAD&&s->tail_source[i->id]){
      unsigned a=get(s,s->tail_source[i->id]);
      if(s->tail_shift[i->id])a=put(s,AIR_SHR,AIR_U64,a,rawimm(s,s->tail_shift[i->id]),0,0);
      return normalize(s,a,i->type);
    }
  }

  if(s->stored_local){
    bool forward=i->op==CIR_LOAD&&s->stored_local==i->a&&same_forwarded_type(s->stored_type,i->type);
    /* One immediately following access at a time; don't cross a call,
       inline asm, another memory use, or any other instruction. */
    s->stored_local=0;
    if(forward)return normalize(s,s->stored_value,i->type);
  }
  if(s->dispatch_word){
    if(((i->op==CIR_LOCAL||i->op==CIR_PTRADD)&&s->dispatch_word[i->id].value==UINT_MAX)||
       (i->op==CIR_STORE&&s->dispatch_word[i->a].value==UINT_MAX))return 0;
    if(i->op==CIR_LOAD&&s->dispatch_word[i->id].value){
      DispatchWord w=s->dispatch_word[i->id];
      unsigned v=get(s,w.value);
      if(w.shift)v=put(s,AIR_SHR,AIR_U64,v,rawimm(s,w.shift),0,0);
      return normalize(s,v,i->type);
    }
  }
  if(s->pair){
    if(i->op==CIR_LOAD){
      unsigned off=s->pair->value[i->a].offset;
      unsigned v=pair_word(s,i->a,off/8);
      if(off&7)v=put(s,AIR_SHR,AIR_U64,v,rawimm(s,(off&7)*8),0,0);
      return normalize(s,v,i->type);
    }
    if(i->op==CIR_STORE||i->op==CIR_COPY||s->pair->value[i->id].root)return 0;
  }
  if(s->regword_local){
    if(i->id&&s->regword_local[i->id].root)return 0;
    RegwordLocal *a=regword(s,i->a),*b=regword(s,i->b);
    if(i->op==CIR_LOCAL&&s->regword_local[i->id].width)return 0;
    if(i->op==CIR_COPY&&(a->width||b->width)){
      unsigned v=b->width?regword_read(s,b):s->dispatch_raw_call&&s->dispatch_raw_call[i->b]?
          get(s,i->b):put(s,AIR_LOAD,AIR_U64,get(s,i->b),0,(int)i->type.size,0);
      if(a->width)regword_write(s,a,v);else put(s,AIR_STORE,AIR_U64,get(s,i->a),v,(int)i->type.size,0);
      return 0;
    }
    if(i->op==CIR_STORE&&a->width){
      uint8_t off=s->regword_local[i->a].byte_off;
      unsigned sz=(unsigned)i->type.size;
      unsigned val=get(s,i->b);
      if(air_int_width(s->f.v[val].type)==32)val=put(s,AIR_ZEXT,AIR_U64,val,0,4,0);
      if(!off&&sz==a->width){
        if(sz<8)val=put(s,AIR_ZEXT,AIR_U64,val,0,(int)sz,0);
        regword_write(s,a,val);
      }else{
        unsigned cur=regword_read(s,a);
        uint64_t fmask=sz>=8?UINT64_MAX:((UINT64_C(1)<<(sz*8u))-1u);
        unsigned vbits=sz<8?put(s,AIR_AND,AIR_U64,val,rawimm(s,fmask),0,0):val;
        if(off)vbits=put(s,AIR_SHL,AIR_U64,vbits,rawimm(s,(uint64_t)off*8u),0,0);
        unsigned keep=put(s,AIR_AND,AIR_U64,cur,rawimm(s,~(fmask<<((uint64_t)off*8u))),0,0);
        regword_write(s,a,put(s,AIR_OR,AIR_U64,keep,vbits,0,0));
      }
      return 0;
    }
    if(i->op==CIR_LOAD&&a->width){
      uint8_t off=s->regword_local[i->a].byte_off;
      unsigned v=regword_read(s,a);
      if(off)v=put(s,AIR_SHR,AIR_U64,v,rawimm(s,(uint64_t)off*8u),0,0);
      return normalize(s,v,i->type);
    }
  }
  if(s->dispatch_raw_call){
    /* SSA carrier of a non-address-observable, one-INTEGER-eightbyte
       SysV return. A copy remains a write at the original program point. */
    if(i->op==CIR_COPY&&s->dispatch_raw_call[i->b]){
      unsigned dst_a=get(s,i->a),src_b=get(s,i->b);
      put(s,AIR_STORE,AIR_U64,dst_a,src_b,(int)i->type.size,0);
      return 0;
    }
    if(i->op==CIR_LOAD&&s->dispatch_raw_call[i->a])return normalize(s,get(s,i->a),i->type);
  }
  if(i->op==CIR_COPY&&s->values[i->b].sret_dest==i->a)return 0;
  if(i->op==CIR_LOCAL&&i->id==s->return_local)return return_buffer(s);
  if(s->block_homes){
    if(i->op==CIR_LOCAL&&s->values[i->id].block_value)return 0;
    if((i->op==CIR_LOAD||i->op==CIR_STORE)&&s->values[i->a].block_value){
      /* Every access block starts with a full typed store (single-block
         proof or a private inline-origin closed epoch). Keep the AIR value
         produced at the most recent store, not an address or AirVar. */
      Value *home=&s->values[i->a];
      if(i->op==CIR_LOAD){++s->block_reads;return home->av;}
      ++s->block_writes;
      home->av=normalize(s,get(s,i->b),i->type);
      return 0;
    }
  }
  if(i->op==CIR_LOCAL&&(s->values[i->id].virtual_local||s->values[i->id].vec_capture))return 0;
  if((i->op==CIR_LOAD||i->op==CIR_STORE)&&s->values[i->a].virtual_local){
    Value *v=&s->values[i->a];
    AirType type=word(s,v->type);
    if(s->direct_ssa && s->direct_ssa->active){
      unsigned sl=v->var;
      if(i->op==CIR_LOAD){
        ++s->ssa_forwarded;
        return s->direct_ssa->cur_val[sl];
      }
      unsigned value=normalize(s,get(s,i->b),v->type);
      if(s->f.v[value].type!=type)value=put(s,AIR_COPY,type,value,0,0,0);
      s->direct_ssa->cur_val[sl]=value;
      return 0;
    }
    /* Only an addressless, fully private scalar selected by the existing
       planner. The stamp is a CIR block ID (starts at one); the remembered
       AIR value can be zero. Fixed-frame and block_value metadata never
       apply to a virtual local. Do not transport AIR IDs across blocks. */
    bool retain=s->retain_private_values && v->private_bytes==8 &&
      v->type.kind==CIR_INT && v->type.bits==64 && !v->type.abi &&
      !(v->type.flags&~CIR_UNSIGNED);
    if(i->op==CIR_LOAD){
      if(retain && v->materialized_block==s->cur){++s->retained_reads;return v->av;}
      ++s->f.vars[v->var].uses;
      unsigned a=put(s,AIR_VGET,type,0,0,0,v->var);
      if(retain){v->materialized_block=s->cur;v->av=a;}
      return a;
    }
    unsigned value=normalize(s,get(s,i->b),v->type);
    if(retain){v->materialized_block=s->cur;v->av=value;}
    ++s->f.vars[v->var].uses;
    put(s,AIR_VSET,type,value,0,0,v->var);
    return 0;
  }
  if(i->op==CIR_LOCAL&&s->values[i->id].scalar_writer)return 0;
  if((i->op==CIR_LOAD||i->op==CIR_STORE)&&s->values[i->a].scalar_writer)
    return i->op==CIR_LOAD?normalize(s,get(s,s->values[i->a].scalar_writer),i->type):0;
  if(s->has_vector_ops){
    unsigned result=lower_vector(s,i);
    if(result!=UINT_MAX)return result;
  }
  if(i->op==CIR_OVERFLOW){
    unsigned a=get(s,i->a),b=get(s,i->b);return lower_overflow(s,i,a,b);
  }
  /* prepare() sees every CIR type, including memory stores with no ID.
     Operands of wide integer operations are typed CIR definitions. */
  unsigned wide_result=0;
  if(s->has_wide_int&&(wllvm(s,i,&wide_result)||wlower(s,i,&wide_result)))return wide_result;
  CirType t=i->type,l=i->a?s->values[i->a].type:(CirType){0};
  if((i->op==CIR_LOAD||i->op==CIR_STORE)&&i->a&&s->values[i->a].tls_direct_only){
    Value *tv=&s->values[i->a];
    unsigned n=mem_width(s,t);
    unsigned off=put(s,AIR_X64_ABS_ADDR32,AIR_U64,0,0,(int)tv->tls_sym_idx,0);
    s->f.v[off].symbol_kind=tv->tls_le?AIR_SYMBOL_X64_TLS_TPOFF:AIR_SYMBOL_X64_TLS_GOTTPOFF;
    if(i->op==CIR_LOAD){
      unsigned bits=put(s,AIR_X64_SEG_LOAD,AIR_U64,off,0,(int)(n|(!fp(t)&&!uns(t)?16:0)),0);
      return fp(t)?put(s,AIR_BITCAST_I2F,word(s,t),bits,0,0,0):normalize(s,bits,t);
    }
    unsigned bv=get(s,i->b);
    if(fp(t))bv=put(s,AIR_BITCAST_F2I,AIR_U64,bv,0,0,0);
    else if(air_int_width(s->f.v[bv].type)==32)bv=put(s,AIR_ZEXT,AIR_U64,bv,0,4,0);
    put(s,AIR_X64_SEG_STORE,AIR_U64,off,bv,(int)n,0);
    return 0;
  }
  unsigned a=i->a?get(s,i->a):0,b=i->b?get(s,i->b):0;
  if(s->llvm_module&&(llvm_ext_type(t)||llvm_ext_type(l))){
    const bool dst_ext=llvm_ext_type(t),src_ext=llvm_ext_type(l);
    if(dst_ext&&i->op==CIR_STORE){put(s,AIR_MEMORY,AIR_U64,a,b,air_memory_aux(AIR_MEM_COPY_SNAPSHOT,0),10);return 0;}
    if(dst_ext&&i->op==CIR_LOAD){unsigned d=frame(s,16,16);return put(s,AIR_MEMORY,AIR_U64,d,a,air_memory_aux(AIR_MEM_COPY_SNAPSHOT,0),10);}
    if(dst_ext&&i->op==CIR_FCONST){unsigned d=frame(s,16,16);return put(s,AIR_F80_LITERAL,AIR_U64,d,0,(int)i->hi,i->imm);}
    if(i->op==CIR_CAST){
      if(dst_ext){unsigned d=frame(s,16,16);
        if(src_ext)return put(s,AIR_MEMORY,AIR_U64,d,a,air_memory_aux(AIR_MEM_COPY_SNAPSHOT,0),10);
        return put(s,AIR_F80_FROM,AIR_U64,d,a,fp(l)?AIR_F80_FLOAT:uns(l)?AIR_F80_UNSIGNED:AIR_F80_SIGNED,0);
      }
      return normalize(s,put(s,AIR_F80_TO,(t.flags&CIR_BOOL)?AIR_U64:word(s,t),a,0,
                        (t.flags&CIR_BOOL)?AIR_F80_TRUTH:fp(t)?AIR_F80_FLOAT:uns(t)?AIR_F80_UNSIGNED:AIR_F80_SIGNED,0),t);
    }
    if(dst_ext&&(i->op==CIR_ADD||i->op==CIR_SUB||i->op==CIR_MUL||i->op==CIR_DIV||i->op==CIR_NEG)){
      unsigned d=frame(s,16,16),v=put(s,AIR_F80_BIN,AIR_U64,d,a,
            i->op==CIR_ADD?AIR_F80_ADD:i->op==CIR_SUB?AIR_F80_SUB:i->op==CIR_MUL?AIR_F80_MUL:i->op==CIR_DIV?AIR_F80_DIV:AIR_F80_NEG,0);
      s->f.v[v].c=i->op==CIR_NEG?a:b;return v;
    }
    if(src_ext&&i->op>=CIR_EQ&&i->op<=CIR_GE)
      return put(s,AIR_F80_CMP,AIR_U64,a,b,i->op==CIR_EQ?AIR_CC_EQ:i->op==CIR_NE?AIR_CC_NE:AIR_CC_SLT+(int)(i->op-CIR_LT),0);
    fe_error(i->loc,"unsupported typed F80 CIR operation");
  }
  if(s->lowbits_operands&&t.kind==CIR_INT&&!(t.flags&~CIR_UNSIGNED)&&
     (t.bits==8||t.bits==16||t.bits==32)&&t.size==t.bits/8&&
     (i->op==CIR_ADD||i->op==CIR_SUB||i->op==CIR_MUL||
      i->op==CIR_AND||i->op==CIR_OR||i->op==CIR_XOR)){
    a=lowbits_operand(s,a,t.size);b=lowbits_operand(s,b,t.size);
  }
  /* Retain a direct frame operand for constant interior offsets. Otherwise
   * the native allocator sees a general pointer expression and cannot fold
   * the load/store into a single frame-relative access. The original memory
   * op, with its width, volatility and ordering, is untouched. */
  if(i->op==CIR_PTRADD&&s->target==CIR_TARGET_X86_64&&
     t.kind==CIR_PTR&&t.size==8&&!(t.flags&CIR_SEG_MASK)&&
     s->f.v[a].op==AIR_FRAME_ADDR&&s->f.v[a].type==AIR_U64&&
     s->f.v[b].op==AIR_IMM&&air_int_width(s->f.v[b].type)==64){
    uint64_t limit=(unsigned)s->f.frame_size,min=UINT64_C(0)-limit;
    uint64_t base=s->f.v[a].imm,off=s->f.v[b].imm;
    if(base&&base>=min&&(off<=limit||off>=min)){
      /* Unsigned carrier arithmetic preserves a negative displacement
       * without host signed overflow. Leave one-past/base-exterior forms
       * and all unknown or nonlocal bases on the original pointer path. */
      uint64_t sum=base+off;
      if(sum&&sum>=min){
        if(!off)return a;
        if(s->verbose_asm)s->direct_frame_offsets++;
        return put(s,AIR_FRAME_ADDR,AIR_U64,0,0,0,sum);
      }
    }
  }
  if(i->op==CIR_PTRADD && i->b && air_int_width(s->f.v[b].type)==32)
    b=widen_to_64(s,b,s->values[i->b].type);
#if AIR_EXPERIMENTAL_SHARED_CIR_SCALAR
  unsigned shared_result;
  if(cir_try_shared_binary(s,i,a,b,&shared_result))return shared_result;
#endif
  unsigned shared_apter_result=0;
  if(cir_try_lower_shared_apter(s,i,a,b,&shared_apter_result))return shared_apter_result;
  AirType at=(i->op==CIR_COPY)?AIR_U64:word(s,t);
  AirOp op=AIR_NOP;
  switch(i->op) {
  case CIR_ASM:
    if(s->llvm_module)return lower_llvm_reg_guard(s,i);
    if(s->target!=CIR_TARGET_X86_64)fe_error(i->loc,"inline assembly is not supported for this target");
    return lower_asm(s,i);
  case CIR_SELECT: {
    unsigned cond = get(s, i->yes);
    /* The explicit intrinsic stays guaranteed branchless.  A source-proved
     * ordinary select owns already evaluated values, not a branch policy. */
    unsigned sel = put(s, AIR_SELECT, at, cond, a,
                       i->subop==CIR_SELECT_BRANCHLESS, 0);
    s->f.v[sel].c = b;
    return sel;
  }
  case CIR_PREFETCH:
    /* On targets without a baseline hint instruction or with a different
       emitter, dropping the hint is legal; the address expression was
       evaluated above and any observable effects of that evaluation remain. */
    if(!s->llvm_module&&(s->target==CIR_TARGET_X86_64||s->target==CIR_TARGET_AARCH64))
      put(s,AIR_PREFETCH,AIR_U64,a,0,(int)i->imm,0);
    return 0;
  case CIR_X64_PAUSE:
    if(s->target!=CIR_TARGET_X86_64)fe_error(i->loc,"x86-64 pause intrinsic is not supported for this target");
    put(s,AIR_X64_PAUSE,AIR_U64,0,0,0,0);return 0;
  case CIR_GNU_SETJMP:case CIR_GNU_LONGJMP:
    if(s->target!=CIR_TARGET_X86_64)fe_error(i->loc,"__builtin_setjmp/__builtin_longjmp is not supported for this target");
    return lower_gnu_jump(s,i,a);
  case CIR_VECTOR_MOVEMASK:
    if(s->target!=CIR_TARGET_X86_64)fe_error(i->loc,"x86-64 SIMD intrinsic is not supported for this target");
    return put(s,AIR_X64_V128_MOVEMASK,AIR_U64,a,0,0,0);
  case CIR_X64_BMI: {
    if(s->target!=CIR_TARGET_X86_64)fe_error(i->loc,"x86-64 BMI intrinsic is not supported for this target");
    if(air_int_width(s->f.v[a].type)==32)a=put(s,AIR_ZEXT,AIR_U64,a,0,4,0);
    if(i->b&&air_int_width(s->f.v[b].type)==32)b=put(s,AIR_ZEXT,AIR_U64,b,0,4,0);
    unsigned res=air_x64_bmi_operation((unsigned)i->imm)==AIR_BMI_TZCNT
        ? put(s,AIR_WORD_BUILTIN,AIR_U64,a,0,air_word_builtin_mode(AIR_WORD_OP_CTZ,air_x64_bmi_width((unsigned)i->imm),0)|AIR_WORD_BUILTIN_REQUIRE_BMI,0)
        : put(s,AIR_X64_BMI,AIR_U64,a,b,(int)i->imm,0);
    return normalize(s,res,t);
  }
  case CIR_X64_CRC32: {
    if(s->target!=CIR_TARGET_X86_64)fe_error(i->loc,"x86-64 CRC32 intrinsic is not supported for this target");
    if(air_int_width(s->f.v[a].type)==32)a=put(s,AIR_ZEXT,AIR_U64,a,0,4,0);
    if(air_int_width(s->f.v[b].type)==32)b=put(s,AIR_ZEXT,AIR_U64,b,0,4,0);
    return normalize(s,put(s,AIR_X64_CRC32,AIR_U64,a,b,(int)i->imm,0),t);
  }
  case CIR_VECTOR_MOVNTDQ:{
    if(s->target!=CIR_TARGET_X86_64)fe_error(i->loc,"x86-64 SIMD intrinsic is not supported for this target");
    CirType src=s->values[i->b].type;
    if(l.kind!=CIR_PTR||(src.kind!=CIR_PTR&&(src.kind!=CIR_AGG||src.abi!=AIR_ABI_SSE128)))
      fe_error(i->loc,"CIR: invalid non-temporal vector store operands");
    put(s,AIR_X64_V128_MOVNTDQ,AIR_U64,a,b,0,0);return 0;
  }
  case CIR_VECTOR_BITWISE:{
    if(s->target!=CIR_TARGET_X86_64)fe_error(i->loc,"vector SIMD operations are not supported for this target");
    unsigned dst=frame(s,16,16);
    unsigned out=put(s,AIR_V128_BIN_MEM,AIR_U64,dst,a,
      i->imm==0?AIR_VEC_AND:i->imm==1?AIR_VEC_OR:AIR_VEC_XOR,0);
    s->f.v[out].c=b;return out;
  }
  case CIR_VECTOR_CMP:case CIR_VECTOR_SHR_BYTES:{
    if(s->target!=CIR_TARGET_X86_64)fe_error(i->loc,"x86-64 SIMD intrinsic is not supported for this target");
    unsigned dst=frame(s,16,16);
    unsigned out=put(s,i->op==CIR_VECTOR_CMP?AIR_V128_LANE_MEM:AIR_X64_V128_SHR_BYTES,
                     AIR_U64,dst,a,i->op==CIR_VECTOR_CMP?
                       (int)(air_lane_compare_kind((unsigned)i->imm)|AIR_LANE_MEM_LE):(int)i->imm,
                     i->op==CIR_VECTOR_CMP?air_lane_compare_width((unsigned)i->imm):0);
    if(i->op==CIR_VECTOR_CMP)s->f.v[out].c=b;
    return out;
  }
  case CIR_LABEL_MARK:if(!s->llvm_module)mark_elf_label(s,i->sym);return 0;
  case CIR_LABEL_ADDR:return put(s,AIR_LADDR,AIR_U64,0,0,(int)s->blockmap[i->yes],0);
  case CIR_RETURN_ADDRESS:case CIR_FRAME_ADDRESS:{
    if(s->target!=CIR_TARGET_X86_64)fe_error(i->loc,"__builtin_return_address/__builtin_frame_address is not supported for this target");
    if(i->imm>=AIR_MAX_VALUES)fe_error(s->at,"frame address depth exceeds native instruction budget");
    /* A physical x86-64 SysV frame is different from AIR's logical object
       base. RBP is reserved by the x64 layout; for level zero make sure
       even a leaf establishes it. Outer callers must have kept their
       frame-pointer chain live (e.g. with -fno-omit-frame-pointer). */
    if(s->f.extra_frame<8)s->f.extra_frame=8;
    unsigned fp=put(s,AIR_PIN_GET,AIR_U64,0,0,5 /* rbp */,0);
    for(unsigned n=0;n<i->imm;n++)fp=put(s,AIR_LOAD,AIR_U64,fp,0,8,0);
    /* SysV CALL saves the continuation one word above saved RBP. Never
       walk an outer frame for depth zero, even for an unframed caller. */
    if(i->op==CIR_RETURN_ADDRESS)
      return put(s,AIR_LOAD,AIR_U64,wop(s,AIR_ADD,fp,rawimm(s,8)),0,8,0);
    return fp;
  }
  case CIR_BIT_INTRINSIC:return normalize(s,bit_word(s,(FeBitOp)i->imm,a,l),t);
  case CIR_VA_START:
    if(s->target!=CIR_TARGET_X86_64&&s->target!=CIR_TARGET_AARCH64&&s->target!=CIR_TARGET_RV64)fe_error(i->loc,"va_start/stdarg is not supported for this target");
    put(s,AIR_SYSV_VA_START,AIR_U64,a,0,0,0);return 0;
  case CIR_VA_COPY:
    if(s->llvm_module){put(s,AIR_VA_COPY,AIR_U64,a,b,0,0);return 0;}
    if(s->target!=CIR_TARGET_X86_64&&s->target!=CIR_TARGET_AARCH64&&s->target!=CIR_TARGET_RV64)fe_error(i->loc,"va_copy/stdarg is not supported for this target");
    put(s,AIR_MEMORY,AIR_U64,a,b,air_memory_aux(AIR_MEM_COPY_SNAPSHOT,0),
        s->target==CIR_TARGET_AARCH64?32:s->target==CIR_TARGET_RV64?8:24);return 0;
  case CIR_VA_END:
    if(s->llvm_module){put(s,AIR_VA_END,AIR_U64,a,0,0,0);return 0;}
    if(s->target!=CIR_TARGET_X86_64&&s->target!=CIR_TARGET_AARCH64&&s->target!=CIR_TARGET_RV64)fe_error(i->loc,"va_end/stdarg is not supported for this target");
    return 0;
  case CIR_VA_ARG:
    if(s->llvm_module)return lower_llvm_va_arg(s,a,*i->va_type);
    if(s->target!=CIR_TARGET_X86_64)fe_error(i->loc,"direct __builtin_va_arg is not supported for this target; use va_arg from <stdarg.h>");
    return va_arg_address(s,a,*i->va_type);
  case CIR_PARAM:
    /* The register-to-frame ABI adapter already populated a fresh aligned
       128-bit private pair; this exact-width snapshot needs no second copy. */
    if(s->values[i->id].wide_param_home&&t.bits==128&&s->param_abi[i->imm]&&
       !(i->imm<64&&(s->raw_param_mask&(UINT64_C(1)<<i->imm))))return s->args[i->imm];
    return awide(t)?widen_abi(s,s->args[i->imm],t):normalize_abi(s,s->args[i->imm],t);
  case CIR_STACK_SAVE:
    if(s->target!=CIR_TARGET_X86_64)fe_error(i->loc,"dynamic stack allocation (alloca/VLA) is not supported for this target");
    return put(s,AIR_STACK_SAVE,AIR_U64,0,0,0,0);
  case CIR_STACK_RESTORE:
    if(s->target!=CIR_TARGET_X86_64)fe_error(i->loc,"dynamic stack allocation (alloca/VLA) is not supported for this target");
    if(s->src->has_alloca){
      /* A scope may release its VLAs only above the most recent alloca.
         The recorded floor is actual RSP, including outgoing argument space. */
      s->f.vars[s->alloca_floor].uses++;
      unsigned floor=put(s,AIR_VGET,AIR_U64,0,0,0,s->alloca_floor);
      unsigned cond=put(s,AIR_ICMP,AIR_U64,a,floor,AIR_CC_ULT,0);
      unsigned selected=put(s,AIR_SELECT,AIR_U64,cond,a,0,0);
      s->f.v[selected].c=floor;a=selected;
    }
    if(i->subop){
      unsigned low=put(s,AIR_STACK_SAVE,AIR_U64,0,0,0,0);
      unsigned args[]={low,a};CirType ts[]={ptr_type(),ptr_type()};
      (void)call_result(s,0,"__asan_allocas_unpoison",0,args,ts,2,(CirType){.kind=CIR_VOID},false,0);
    }
    put(s,AIR_STACK_RESTORE,AIR_U64,a,0,0,0);return 0;
  case CIR_ALLOCA:{
    if(s->target!=CIR_TARGET_X86_64)fe_error(i->loc,"alloca is not supported for this target");
    unsigned p=put(s,AIR_STACK_ALLOC,AIR_U64,a,0,16,0);
    unsigned rsp=put(s,AIR_STACK_SAVE,AIR_U64,0,0,0,0);
    s->f.vars[s->alloca_floor].uses++;
    put(s,AIR_VSET,AIR_U64,rsp,0,0,s->alloca_floor);return p;
  }
  case CIR_VLA_ALLOC:
    if(s->target!=CIR_TARGET_X86_64)fe_error(i->loc,"VLA dynamic stack allocation is not supported for this target");
    return put(s,AIR_STACK_ALLOC,AIR_U64,a,0,(int)i->hi,0);
  case CIR_CONST:
    /* Do not materialize an unused raw constant before its normalization. */
    if(is_native_i32_type(s,t))
      return put(s,AIR_IMM,at,0,0,0,i->imm&UINT32_MAX);
    if(t.kind==CIR_INT&&!(t.flags&CIR_BOOL)&&(t.bits==8||t.bits==16||t.bits==32)&&
       native_numeric_literals(s)){
      uint64_t bits;
      air_fold_un(uns(t)?AIR_ZEXT:AIR_SEXT,t.bits/8,i->imm,&bits);
      return put(s,AIR_IMM,at,0,0,0,bits);
    }
    return normalize(s,put(s,AIR_IMM,at,0,0,0,i->imm),t);
  case CIR_FCONST:return put(s,AIR_IMM,at,0,0,0,i->imm);
  case CIR_LOCAL:{
    Value *v=&s->values[i->id];
    if(v->dead_local)return 0;
    unsigned addr=v->colored_frame_offset
      ? frame_at(s,v->colored_frame_offset,i->hi?i->hi:1)
      : frame(s,i->imm,i->hi);
    int local_off=v->colored_frame_offset?v->colored_frame_offset:-s->f.frame_size;
    if(v->fixed_frame||(i->imm==16&&(i->subop&CIR_LOCAL_PLAIN_RECORD)))
      v->fixed_frame_offset=local_off;
    /* Colored slots in non-root scopes may share bytes with locals of sibling
     * scopes (including escaped ones), so only emit AIR_OBJ_NON_ESCAPED when
     * this frame slot is dedicated and never overlapped by another scope. */
    if(!v->shared_frame_slot&&s->src->has_escape_facts&&!s->has_frame_address&&
       (i->subop&(CIR_LOCAL_NO_ESCAPE|CIR_LOCAL_SCALAR))==(CIR_LOCAL_NO_ESCAPE|CIR_LOCAL_SCALAR)&&
       !(i->subop&CIR_LOCAL_ADDR_TAKEN)&&
       !s->src->has_alloca&&!s->src->gnu_setjmp&&!s->src->variadic&&
       i->hi<=8&&i->imm>0&&i->imm<=8&&s->f.frame_size>0&&local_off<0){
      cir_air_add_obj_fact(&s->f,(AirObjFact){
        .offset=local_off,.size=(uint32_t)i->imm,
        .kind=AIR_OBJ_FRAME,.flags=AIR_OBJ_NON_ESCAPED});
    }
    return addr;
  }
  case CIR_TLS_ADDR:{
    if(s->target!=CIR_TARGET_X86_64)
      fe_error(s->at,"thread-local storage is not supported for this target");
    AirFunction *f=&s->f;
    if(s->code_model==CIR_ABSOLUTE_KERNEL)
      fe_error(s->at,"ELF TLS addresses are unsupported with the kernel code model");
    if(s->values[i->id].tls_direct_only)return 0;
    if(s->tls_exec_mode&&!s->src->ms_abi){
      unsigned sym_idx=symbol(s->symbols,i->sym,false);
      bool is_le=(s->tls_exec_mode==2)||((i->subop&CIR_TLS_LOCAL_DEF)!=0);
      unsigned off=put(s,AIR_X64_ABS_ADDR32,AIR_U64,0,0,(int)sym_idx,0);
      s->f.v[off].symbol_kind=is_le?AIR_SYMBOL_X64_TLS_TPOFF:AIR_SYMBOL_X64_TLS_GOTTPOFF;
      unsigned tp=put(s,AIR_X64_SEG_LOAD,AIR_U64,rawimm(s,0),0,8,0);
      return put(s,AIR_ADD,AIR_U64,tp,off,0,0);
    }
    f->calls=more(f->calls,&f->callcap,f->ncalls+1,sizeof *f->calls);
    unsigned idx=f->ncalls++;
    f->calls[idx]=(AirCall){.is_short=1,.x64_tls_gd=1,
      .short_data_idx=(int)symbol(s->symbols,"__tls_get_addr",false),
      .tls_gd_data_idx=(int)symbol(s->symbols,i->sym,false)};
    return put(s,AIR_CALL,AIR_U64,0,0,(int)idx,0);
  }
  case CIR_SYMBOL:{
    if(s->llvm_module)
      return put(s,AIR_DATA_ADDR,AIR_U64,0,0,(int)symbol(s->symbols,i->sym,false),i->sym_imm);
    if(s->target==CIR_TARGET_WASM64||s->target==CIR_TARGET_WASM32){
      unsigned sid=symbol(s->symbols,i->sym,false);
      for(size_t j=0;j<s->module->len;j++)
        if(!strcmp(s->module->fns[j]->name,i->sym)){
          s->wasm_table=true;
          if(s->wasm_object){
            /* Tag the provenance instead of letting the numeric encoding
               alone mean "symbol": any i64 immediate may be large. */
            unsigned v=put(s,AIR_IMM,AIR_U64,0,0,0,
                           AIR_WASM_TABLE_ADDR_BASE+(uint64_t)sid);
            s->f.v[v].symbol_kind=AIR_SYMBOL_WASM_TABLE;
            s->f.v[v].symbol_id=sid;
            return v;
          }
          return put(s,AIR_IMM,AIR_U64,0,0,0,(uint64_t)AIR_WASM_TABLE_BASE+(uint64_t)sid);
        }
      return put(s,AIR_DATA_ADDR,AIR_U64,0,0,(int)sid,i->sym_imm);
    }
    if(s->target==CIR_TARGET_X86_64&&s->code_model!=CIR_PIC)
      return put(s,AIR_X64_ABS_ADDR32,s->code_model==CIR_ABSOLUTE_KERNEL?AIR_I64:AIR_U64,
                 0,0,(int)symbol(s->symbols,i->sym,false),i->sym_imm);
    const CirVisibility *vis=cir_symbol_visibility(s->module,i->sym);
    /* A required hidden definition binds within the output ELF image.
       Address it at the use site, without an absolute pointer slot. An
       undefined weak reference can resolve to the absolute zero address
       and needs the ordinary ELF slot path even when it is hidden. */
    if((vis&&!vis->weak_undefined&&
        (vis->visibility==FE_VIS_HIDDEN||vis->visibility==FE_VIS_INTERNAL)) ||
       (!vis&&is_local_data(s->symbols,i->sym)))
      return put(s,AIR_DATA_ADDR,AIR_U64,0,0,(int)symbol(s->symbols,i->sym,false),i->sym_imm);
    if(s->x64_gotpcrelx&&!i->sym_imm){
      /* Preserve ELF interposition, undefined weak symbols and address
       * identity. Emit a real GOT slot reference, not a TU-local pointer
       * cell. The linker may relax the MOV into LEA in executables. */
      unsigned v=put(s,AIR_X64_ABS_ADDR32,AIR_U64,0,0,(int)symbol(s->symbols,i->sym,false),0);
      s->f.v[v].symbol_kind=AIR_SYMBOL_X64_GOTPCRELX;
      return v;
    }
    /* An explicit read-only address slot gives the linker a PIC-compatible
       reference even for preemptible or undefined ELF objects/functions. */
    unsigned addr=put(s,AIR_DATA_ADDR,AIR_U64,0,0,(int)symbol(s->symbols,i->sym,true),0);
    return put(s,AIR_LOAD,AIR_U64,addr,0,8,0);
  }
  case CIR_ATOMIC_OP:return lower_atomic(s,i,a,b);
  case CIR_LOAD:{
    if(t.flags&CIR_SEG_MASK){
      if(s->target!=CIR_TARGET_X86_64)fe_error(i->loc,"named address-space segments are only supported on x86-64");
      unsigned n=mem_width(s,t);
      unsigned bits=put(s,AIR_X64_SEG_LOAD,AIR_U64,a,0,(int)(n|(!fp(t)&&!uns(t)?16:0)),(t.flags&CIR_SEG_GS)!=0);
      return fp(t)?put(s,AIR_BITCAST_I2F,at,bits,0,0,0):normalize(s,bits,t);
    }
    if(t.flags&CIR_ATOMIC)return aload(s,t,a);
    unsigned n=mem_width(s,t);
    unsigned mode=scalar_mem_aux(t,n,true);
    if(t.flags&CIR_VOLATILE)mode|=AIR_MEM_VOLATILE;
    a=put(s,AIR_LOAD,at,a,0,(int)mode,i->imm);
    /* The native x64 load already extends its entire integer storage.
       Keep the explicit normalize for padded _BitInt, _Bool, special
       address spaces and accesses with observable memory effects. */
    if(s->target==CIR_TARGET_X86_64&&t.kind==CIR_INT&&!(t.flags&~CIR_UNSIGNED)&&
       (n==1||n==2||n==4)&&t.bits==8*n)return a;
    return normalize(s,a,t);
  }
  case CIR_STORE:{
    unsigned n=mem_width(s,t);
    if(t.flags&CIR_SEG_MASK){
      if(s->target!=CIR_TARGET_X86_64)fe_error(i->loc,"named address-space segments are only supported on x86-64");
      if(fp(t))b=put(s,AIR_BITCAST_F2I,AIR_U64,b,0,0,0);
      else if(air_int_width(s->f.v[b].type)==32)b=put(s,AIR_ZEXT,AIR_U64,b,0,4,0);
      put(s,AIR_X64_SEG_STORE,AIR_U64,a,b,(int)n,(t.flags&CIR_SEG_GS)!=0);
      return 0;
    }
    if(t.flags&CIR_ATOMIC){axchg(s,t,a,b);return 0;}
    unsigned mode=scalar_mem_aux(t,n,false);
    if(t.flags&CIR_VOLATILE)mode|=AIR_MEM_VOLATILE;
    put(s,AIR_STORE,AIR_U64,a,b,(int)mode,i->imm);
    if(s->forward_local_stores&&(s->values[i->a].private_bytes||s->values[i->a].fixed_frame)&&
       !(t.flags&(CIR_VOLATILE|CIR_ATOMIC|CIR_SEG_MASK))&&
       forwarded_type(t)&&same_forwarded_type(t,s->values[i->b].type)){
      s->stored_local=i->a;s->stored_value=b;s->stored_type=t;
    }
    return 0;
  }
  case CIR_COPY:{
    /* Read the complete original object before any write. This is a
     * bytewise snapshot even when src and dst alias; exact-width accesses
     * preserve padding without touching a byte beyond either object. */
    if(s->private_record_copy&&t.kind==CIR_AGG&&!t.flags&&t.align<=8&&
       t.size==s->src->result.size&&t.abi==s->src->result.abi){
      unsigned tail=(unsigned)t.size-8u;
      unsigned lo=put(s,AIR_LOAD,AIR_U64,b,0,8,0);
      unsigned hi=put(s,AIR_LOAD,AIR_U64,byte_offset(s,b,8),0,(int)tail,0);
      put(s,AIR_STORE,AIR_U64,a,lo,8,0);
      put(s,AIR_STORE,AIR_U64,byte_offset(s,a,8),hi,(int)tail,0);
      return a;
    }
    unsigned before=s->f.ncalls;
    unsigned result=copy_object(s,t,a,b);
    /* Record only the single compiler-synthesized call produced by this
     * validated ordinary CIR_COPY, with exact pointer operands and size.
     * Aggregate-return copies or any other synthesized calls remain outside
     * this boundary; matching a symbol spelling is never sufficient. */
    if(s->llvm_module&&t.size>AIR_SMALL_COPY_MAX&&t.size<=AIR_LLVM_C_MEMMOVE_MAX&&
       s->f.ncalls==before+1&&before<s->llvm_call_cap){
      const AirCall *c=s->f.calls+before;
      if(c->nargs==3&&c->arg_start<=s->f.ncall_args&&s->f.ncall_args-c->arg_start>=3){
        const AirCallArg *args=s->f.call_args+c->arg_start;
        if(args[0].val==a&&args[1].val==b&&args[2].val<s->f.nv&&
           s->f.v[args[2].val].op==AIR_IMM&&s->f.v[args[2].val].imm==t.size)
          s->llvm_calls[before]=i;
      }
    }
    return result;
  }
  case CIR_CAST:return cast(s,a,l,t);
  case CIR_ADD: case CIR_PTRADD:op=fp(t)?AIR_FADD:AIR_ADD;break;
  case CIR_SUB:op=fp(t)?AIR_FSUB:AIR_SUB;break;
  case CIR_MUL:op=fp(t)?AIR_FMUL:AIR_MUL;break;
  case CIR_DIV:op=fp(t)?AIR_FDIV:uns(t)?AIR_UDIV:AIR_SDIV;break;
  case CIR_MOD:op=uns(t)?AIR_UMOD:AIR_SMOD;break;
  case CIR_SHL:
  case CIR_SHR:{
    /* Route integer shifts through the shared typed AIR shift/rotate contract
       so width, signedness, and narrow normalization stay aligned with HolyC. */
    unsigned out=0;
    bool is_signed=!uns(t);
    AirShiftRotateDesc desc={
      .op=i->op==CIR_SHL?AIR_SHIFT_SHL:is_signed?AIR_SHIFT_SAR:AIR_SHIFT_SHR,
      .bits=t.bits,
      .is_signed=is_signed,
      .carrier=at,
      .mask_mode=AIR_SHIFT_MASK_NONE,
      .normalize_result=!is_native_i32_type(s,t),
    };
    if(!air_lower_shift_rotate(s,cir_emit_scalar,desc,a,b,&out))
      fe_error(s->at,"CIR backend: invalid integer shift descriptor (width %u)",t.bits);
    return out;
  }
  case CIR_AND:op=AIR_AND;break;
  case CIR_OR:op=AIR_OR;break;
  case CIR_XOR:op=AIR_XOR;break;
  case CIR_NEG:op=fp(t)?AIR_FNEG:AIR_NEG;break;
  case CIR_BNOT:op=AIR_BNOT;break;
  case CIR_EQ:case CIR_NE:case CIR_LT:case CIR_LE:case CIR_GT:case CIR_GE:{
    int cc=i->op==CIR_EQ?AIR_CC_EQ:i->op==CIR_NE?AIR_CC_NE:
      (int)(uns(l)?AIR_CC_ULT:AIR_CC_SLT)+(int)(i->op-CIR_LT);
    return put(s,fp(l)?AIR_FCMP:AIR_ICMP,AIR_U64,a,b,cc,0);
  }
  case CIR_CALL:{
    unsigned llvm_before=s->f.ncalls;
    size_t nargs=cir_nargs(i);
    const CirId *cargs=cir_args(i);
    if(s->target==CIR_TARGET_AIRBC){
      /* All direct call targets and prototypes were verified before lowering;
         preseeded symbol IDs are function IDs, never native relocations. */
      AirFunction *f=&s->f;
      if(f->ncalls==AIR_SCALAR_BUNDLE_MAX_CALLS||
         nargs>AIR_SCALAR_BUNDLE_MAX_CALL_ARGS-f->ncall_args)
        fe_error(i->loc,"C23 AIRBC direct call record limit exceeded");
      unsigned first=f->ncall_args;
      for(size_t n=0;n<nargs;n++)arg_push(s,(AirCallArg){.val=get(s,cargs[n])});
      f->calls=more(f->calls,&f->callcap,f->ncalls+1,sizeof *f->calls);
      unsigned ci=f->ncalls++;
      f->calls[ci]=(AirCall){.arg_start=first,.nargs=(unsigned)nargs,.is_short=1,
        .short_data_idx=(int)symbol(s->symbols,i->sym,false)};
      return put(s,AIR_CALL,AIR_U64,0,0,(int)ci,0);
    }
    const CirType *ctypes=cir_arg_types(i);
    unsigned args_buf[16];CirType types_buf[16];
    unsigned *args=nargs>16?fe_alloc(nargs*sizeof *args):args_buf;
    CirType *types=nargs>16?fe_alloc(nargs*sizeof *types):types_buf;
    for(size_t n=0;n<nargs;n++){
      RegwordLocal *local=s->regword_local?regword(s,cargs[n]):NULL;
      args[n]=local&&local->width?regword_read(s,local):get(s,cargs[n]);
      types[n]=ctypes?ctypes[n]:s->values[cargs[n]].type;
    }
    bool raw_return=s->dispatch_raw_call&&s->dispatch_raw_call[i->id],raw_args=false;
    for(size_t n=0;n<nargs;n++)if((s->dispatch_raw_call&&s->dispatch_raw_call[cargs[n]])||
                                 (s->regword_local&&regword(s,cargs[n])->width)){
      unsigned bytes=types[n].size;
      types[n]=(CirType){.kind=CIR_INT,.flags=CIR_UNSIGNED,.size=bytes,.bits=8*bytes,.align=bytes};
      raw_args=true;
    }
    CirType call_ret=raw_return?(CirType){.kind=CIR_INT,.flags=CIR_UNSIGNED,
       .size=t.size,.bits=8*t.size,.align=t.size}:t;
    if(i->call&&i->call->native_ieee_fma&&
       (s->target==CIR_TARGET_AARCH64||s->target==CIR_TARGET_RV64||
        (s->target==CIR_TARGET_X86_64&&(s->f.target_features&AIR_FEATURE_X64_FMA3_AOT)))&&
       i->sym&&!i->a&&!i->call_flags&&nargs==3&&
       t.kind==CIR_FLOAT&&(t.bits==32||t.bits==64)&&
       !strcmp(i->sym,t.bits==32?"fmaf":"fma")&&
       types[0].kind==CIR_FLOAT&&types[0].bits==t.bits&&
       types[1].kind==CIR_FLOAT&&types[1].bits==t.bits&&
       types[2].kind==CIR_FLOAT&&types[2].bits==t.bits) {
      unsigned fused=put(s,AIR_FMA,word(s,t),args[0],args[1],0,
        i->call->contracted_expression&&s->module->fp_contract_vector&&!s->src->ms_abi?AIR_FMA_ALLOW_PACK:0);
      s->f.v[fused].c=args[2];
      return fused;
    }
    if(i->call&&i->call->contracted_expression)
      fe_error(i->loc,"CIR backend lost the required native FMA target");
    unsigned out;
    if(cir_ms_abi(i)){
      if(s->target!=CIR_TARGET_X86_64)
        fe_error(i->loc,"ms_abi calls are only supported on x86-64");
      bool xmm_result=t.kind==CIR_AGG&&t.size==16&&t.abi==CIR_ABI_SSE128;
      if(cir_variadic(i)||!(xmm_result||t.kind==CIR_VOID||t.kind==CIR_PTR||(t.kind==CIR_INT&&t.bits<=64)))
        fe_error(i->loc,"ms_abi calls require a fixed prototype and scalar integer/pointer result");
      AirFunction *f=&s->f;unsigned start=f->ncall_args;
      for(size_t n=0;n<nargs;n++){
        if(!(types[n].kind==CIR_PTR||(types[n].kind==CIR_INT&&types[n].bits<=64)))
          fe_error(i->loc,"unsupported ms_abi argument: only scalar integers and pointers are implemented");
        arg_push(s,(AirCallArg){.val=args[n]});
      }
      f->calls=more(f->calls,&f->callcap,f->ncalls+1,sizeof *f->calls);
      unsigned ci=f->ncalls++;
      f->calls[ci]=(AirCall){.arg_start=start,.nargs=f->ncall_args-start,.is_short=!!i->sym,
        .short_data_idx=i->sym?(int)symbol(s->symbols,i->sym,false):0,.x64_ms_abi=1};
      if(xmm_result){
        unsigned home=frame(s,t.size,8);
        f->calls[ci].sysv_ret_abi=AIR_ABI_SSE128; /* XMM0, like SysV */
        f->calls[ci].sysv_ret_offset=(int32_t)f->v[home].imm;
        (void)put(s,AIR_CALL,AIR_U64,a,0,(int)ci,0);
        out=home;
        if(s->values[i->id].align_call_result)out=copy_object(s,t,frame(s,t.size,t.align),home);
      }else{
        unsigned result=put(s,AIR_CALL,word(s,t),a,0,(int)ci,0);
        if(t.flags&CIR_BOOL)result=put(s,AIR_ZEXT,AIR_U64,result,0,1,0);
        out=normalize(s,result,t);
      }
    }else{
      unsigned x, ncalls_before=s->f.ncalls;
      AirCirLowerPolicy pol=s->target==CIR_TARGET_X86_64
          ?air_cir_policy_c23_x64():air_cir_policy_c23_generic();
      pol.emit_call=cir_emit_shared_call;
      CirId dest=s->values[i->id].sret_dest;
      /* Keep the copy if the entry local did not get a physical home. */
      if(dest&&dest!=UINT_MAX&&reg_abi(call_ret)&&!s->values[dest].fixed_frame_offset)
        dest=s->values[i->id].sret_dest=0;
      if(raw_return||raw_args||dest||!(s->cur_shared_node&&air_cir_lower_call(s->shared_cir,s,&pol,
            s->cur_shared_node,a,args,&x))){
        x=call_result(s,dest,i->sym,a,args,types,nargs,call_ret,cir_variadic(i),cir_nfixed(i));
        if(s->f.x64_skip_rax_setup&&cir_variadic(i)&&cir_private_direct_call(i))
          s->f.calls[s->f.ncalls-1].x64_skip_rax_setup=1;
        if(awide(t)){
          const CirBlock *b=&s->src->blocks[s->cur-1];
          /* Only the immediate, full-width return consumes the padded slot;
             nobody can observe its address or require natural alignment. */
          if(!(t.bits==128&&s->fresh_abi_call_plus1==s->f.nv&&x==s->fresh_abi_home&&
               b->len>=2&&i==&b->inst[b->len-2]&&b->inst[b->len-1].op==CIR_RETURN&&
               b->inst[b->len-1].a==i->id))x=widen_abi(s,x,t);
        }
      }
      if(!dest&&s->f.ncalls==ncalls_before+1&&cir_private_direct_call(i)&&i->sym&&
         !(bymemory(call_ret)&&!air_x87_result_slots(call_ret.abi))){
        uint32_t eff_flags=cir_callee_effect_flags(s->callee_effects,i->sym);
        if(eff_flags){
          unsigned ci=s->f.ncalls-1;
          s->f.calls[ci].mem_read_only=(eff_flags&AIR_CALL_EFF_READONLY)!=0;
          s->f.calls[ci].frame_read_only=(eff_flags&AIR_CALL_EFF_NO_FRAME_WRITE)!=0;
          /* Memory permissions already reside on the call descriptor.
           * Allocate the optional argument-effect table only for a
           * noncapture fact, not a second copy of both memory flags. */
          if((eff_flags&AIR_CALL_EFF_NOCAPTURE)&&s->f.calls[ci].nargs)
            cir_air_set_call_effect(&s->f,ci,(AirCallEffect){.flags=AIR_CALL_EFF_NOCAPTURE});
        }
      }
      if(s->values[i->id].align_call_result){
        unsigned aligned=frame(s,t.size,t.align);
        x=copy_object(s,t,aligned,x);
      }
      out=x;
    }
    if(i->call_flags&CIR_CALL_PRESERVE_NONE){
      if(s->target!=CIR_TARGET_X86_64||s->llvm_module||s->f.ncalls!=llvm_before+1)
        fe_error(i->loc,"preserve_none requires a native SysV call");
      s->f.calls[llvm_before].x64_preserve_none=s->src->preserve_none?2:1;
    }
    if(i->call_flags&CIR_CALL_MUSTTAIL){
      if(s->target!=CIR_TARGET_X86_64||s->llvm_module||s->f.ncalls!=llvm_before+1)
        fe_error(i->loc,"musttail cannot lower this call to native SysV");
      s->f.calls[llvm_before].musttail=1;
    }
    if(s->llvm_module&&s->f.ncalls==llvm_before+1&&llvm_before<s->llvm_call_cap)
      s->llvm_calls[llvm_before]=i;
    if(nargs>16){free(args);free(types);}
    return out;
  }
  default:fe_error(s->at,"CIR backend: no value lowering for opcode %u",i->op);
  }
  unsigned id=put(s,op,at,a,b,0,0);
  if(!s->wrapv&&t.kind==CIR_INT&&!(t.flags&(CIR_UNSIGNED|CIR_BOOL))&&
     air_op_allows_wrap_flags(op)){
    if(t.bits==32)s->f.v[id].flags|=(uint8_t)(AIR_FLAG_NSW|AIR_FLAG_NSW32);
    else if(t.bits==64)s->f.v[id].flags|=AIR_FLAG_NSW;
  }
  if(i->op==CIR_ADD&&i->subop==CIR_ADD_GUARDED_U32_NUW&&
     t.kind==CIR_INT&&t.bits==32&&t.flags==CIR_UNSIGNED&&at==AIR_U32)
    s->f.v[id].flags|=AIR_FLAG_NUW;
  return normalize(s,id,t);
}
/* A value returned through an inlined int helper is often converted
 * back to _Bool and negated before the branch. Peel only tests of zero
 * and extensions of known booleans. Keep the original edge polarity for
 * block numbering and probability metadata, and never invert an FP
 * predicate (NaNs). Only the branch use changes. */
static unsigned branch_truth(Fn *s,unsigned cond,bool negate){
  if(s->f.is_aot||(s->prefer_c_fallthrough&&(s->direct_scalar_homes||s->dispatch_cfg||s->pn_private_entry_homes))){
    const AirValue *v=s->f.v;
    for(unsigned n=0;n<16;n++){
      const AirValue *x=v+cond;
      if(x->op==AIR_ZERO)negate=!negate;
      else if(x->op==AIR_ICMP&&(x->aux==AIR_CC_EQ||x->aux==AIR_CC_NE)&&
              v[x->b].op==AIR_IMM&&!v[x->b].symbol_kind&&!v[x->b].imm)
        negate^=x->aux==AIR_CC_EQ;
      else if(x->op==AIR_COPY||x->op==AIR_ZEXT||x->op==AIR_SEXT){
        unsigned r=x->a;
        for(unsigned m=0;m<8&&(v[r].op==AIR_COPY||v[r].op==AIR_ZEXT||v[r].op==AIR_SEXT);m++)r=v[r].a;
        AirOp op=v[r].op;
        bool ok=(op==AIR_ZERO||op==AIR_ICMP||op==AIR_FCMP);
        if(!ok&&r==x->a){
          if(x->op==AIR_COPY&&air_int_width(x->type)&&air_int_width(x->type)==air_int_width(v[r].type))
            ok=true;
          else if(op==AIR_AND){
            uint64_t lim=0;
            if(x->op==AIR_ZEXT&&x->aux>=1&&x->aux<=4)
              lim=(x->aux==4)?0xffffffffull:((UINT64_C(1)<<(8*x->aux))-1u);
            else if(x->op==AIR_COPY&&air_int_width(x->type)==32)
              lim=0xffffffffull;
            else if(x->op==AIR_COPY&&air_int_width(x->type)==64)
              lim=UINT64_MAX;
            if(lim){
              const AirValue *av=v+r;
              if((v[av->b].op==AIR_IMM&&!v[av->b].symbol_kind&&v[av->b].imm<=lim)||
                 (v[av->a].op==AIR_IMM&&!v[av->a].symbol_kind&&v[av->a].imm<=lim))
                ok=true;
            }
          }
        }
        if(!ok)break;
      }else break;
      cond=x->a;
    }
    if(negate&&v[cond].op==AIR_ICMP){
      const AirValue *x=v+cond;
      AirCc inv=(AirCc)x->aux;
      switch(inv){
        case AIR_CC_EQ:  inv=AIR_CC_NE;  break;
        case AIR_CC_NE:  inv=AIR_CC_EQ;  break;
        case AIR_CC_SLT: inv=AIR_CC_SGE; break;
        case AIR_CC_SGE: inv=AIR_CC_SLT; break;
        case AIR_CC_SLE: inv=AIR_CC_SGT; break;
        case AIR_CC_SGT: inv=AIR_CC_SLE; break;
        case AIR_CC_ULT: inv=AIR_CC_UGE; break;
        case AIR_CC_UGE: inv=AIR_CC_ULT; break;
        case AIR_CC_ULE: inv=AIR_CC_UGT; break;
        case AIR_CC_UGT: inv=AIR_CC_ULE; break;
        default: return put(s,AIR_ZERO,AIR_U64,cond,0,0,0);
      }
      AirType ty=x->type;unsigned xa=x->a,xb=x->b;
      return put(s,AIR_ICMP,ty,xa,xb,inv,0);
    }
  }
  return negate?put(s,AIR_ZERO,AIR_U64,cond,0,0,0):cond;
}
static bool invert_for_fallthrough(const Fn *s,const CirInst *term,CirId next){
  /* Both edges still lead to the same original CIR blocks. Only omit the
     adapter's private jump block; no source or switch target is threaded. */
  return s->prefer_c_fallthrough&&term->yes==next&&term->no!=next;
}
#include "cir_air_mem2reg.inc"
/* The packed CIR planner deliberately bounds its block and slot sets.
 * Recover remaining entry-initialized scalars without another CFG solve.
 * local_use already excluded every escape, partial access and qualifier.
 * A full store before the first read in entry dominates all other reads. */
static void cross_entry_locals(Fn *s){
  typedef struct { CirType type; bool reject,read,crosses; } Candidate;
  const CirFn *c=s->src;
  Candidate *plan=calloc(c->next_id,sizeof *plan);
  if(!plan)return;
  for(size_t b=0;b<c->len;b++){
    const CirBlock *block=&c->blocks[b];
    for(size_t k=0;k<block->len;k++){
      const CirInst *i=&block->inst[k];
      if(i->op!=CIR_LOAD&&i->op!=CIR_STORE)continue;
      Value *v=&s->values[i->a];
      if(v->block!=1||!v->private_bytes||v->virtual_local||v->scalar_writer)continue;
      Candidate *p=plan+i->a;
      if(!p->type.kind){
        if(b||i->op!=CIR_STORE)p->reject=true;
        p->type=i->type;
      }
      if(!same_forwarded_type(p->type,i->type)||i->type.abi||
         (i->op==CIR_STORE&&!same_forwarded_type(i->type,s->values[i->b].type)))
        p->reject=true;
      p->read|=i->op==CIR_LOAD;
      p->crosses|=b!=0;
    }
  }
  for(unsigned id=1;id<c->next_id;id++){
    Candidate *p=plan+id;
    if(p->reject||!p->read||!p->crosses)continue;
    Value *v=s->values+id;
    v->type=p->type;v->virtual_local=true;v->exported=false;
    ++s->promoted_locals;
  }
  free(plan);
}

#include "cir_air_scoped_mem2reg.inc"
#include "cir_air_dispatch_slots.inc"
#include "cir_air_regword_calls.inc"
#include "cir_air_frame_color.inc"

/* Typed block-local reaching definitions. The whole-function use walk in
 * local_use already revoked private_bytes on every pointer escape, partial
 * access, volatile/atomic access, argument, asm operand, and derived pointer.
 * One single-entry block therefore suffices: calls and other ordinary memory
 * operations cannot access this unexposed C object. No CFG PHIs, stack-slot
 * guesses, serialized facts, or changes to the immutable CIR are needed. */
static void plan_block_provenance(Fn *s){
  typedef struct {unsigned block,store_epoch;CirId first_value;bool read;} Home;
  const CirFn *c=s->src;
#if AIR_EXPERIMENTAL_SHARED_CIR_LOOP || AIR_EXPERIMENTAL_SHARED_CIR_PHI
  /* These independent compile-time experiments may bypass lower(). */
  return;
#endif
  /* The source-line sink never receives mutable slot IDs. For closed, exact
     scalar words in a vector region use this existing definition proof
     without relaxing frame rematerialization, unwind or CFG admission. */
  bool classic=(s->block_provenance||s->inline_local||s->scoped_mem2reg)&&
               s->forward_local_stores&&s->rematerialize_frame;
  if((!s->vmem&&!classic)||c->next_id>262144)return;
  Home *homes=calloc(c->next_id,sizeof *homes);
  if(!homes)return;
  for(unsigned b=0;b<c->len;b++){
    const CirBlock *cb=&c->blocks[b];unsigned call_epoch=0;
    for(size_t k=0;k<cb->len;k++){
      const CirInst *i=&cb->inst[k];
      /* Do not assume the block has one entry for an interior asm label. */
      if((i->op==CIR_LABEL_MARK&&k)||i->op==CIR_STACK_SAVE||
         i->op==CIR_STACK_RESTORE||i->op==CIR_VLA_ALLOC||i->op==CIR_ALLOCA||
         i->op==CIR_GNU_SETJMP||i->op==CIR_GNU_LONGJMP)goto done;
      if(i->op==CIR_CALL||(i->op==CIR_COPY&&i->type.size>128))++call_epoch;
      if(i->op!=CIR_LOAD&&i->op!=CIR_STORE)continue;
      Value *v=&s->values[i->a];
      bool epoch=s->inline_local&&s->inline_local[i->a];
      bool closed_word=s->vmem&&s->vmem->key[i->a].closed&&s->vmem->key[i->a].scalar_only;
      if((!closed_word&&(!classic||!v->private_bytes))||v->scalar_writer)continue;
      if(!closed_word&&!s->block_provenance&&!epoch){
        /* A private pointer temporary in a return block cannot be
           loop-carried. Keep its value even if this join is laid out
           before the branches that reach it. Pointee accesses stay real. */
        bool return_pointer=s->dispatch_only_provenance&&s->target==CIR_TARGET_X86_64&&
          !c->ms_abi&&i->type.kind==CIR_PTR&&cb->inst[cb->len-1].op==CIR_RETURN;
        if(!s->scoped_mem2reg||(i->type.kind!=CIR_FLOAT&&!return_pointer)){
          homes[i->a].block=UINT_MAX;
          continue;
        }
      }
      Home *h=&homes[i->a];
      if(h->block==UINT_MAX)continue;
      if(!h->block){
        if(i->op!=CIR_STORE){h->block=UINT_MAX;continue;}
        h->block=b+1;h->first_value=i->b;
      }
      /* A different block begins a new closed epoch only for an inline
       * home and only with a full store before its first read. A sibling
       * edge or loop backedge can never read a previous epoch's value. */
      if(h->block!=b+1&&epoch&&i->op==CIR_STORE)h->block=b+1;
      if(h->block!=b+1||i->type.abi||
         (epoch&&i->op==CIR_LOAD&&h->store_epoch!=call_epoch)||
         !same_forwarded_type(s->values[h->first_value].type,i->type)||
         (i->op==CIR_STORE&&(s->values[i->b].type.abi||
                             !same_forwarded_type(i->type,s->values[i->b].type))))
        h->block=UINT_MAX;
      else if(i->op==CIR_LOAD)h->read=true;
      else h->store_epoch=call_epoch;
    }
  }
  for(unsigned id=1;id<c->next_id;id++){
    if(!homes[id].block||homes[id].block==UINT_MAX)continue;
    if(!homes[id].read){
      /* A never-read, never-addressed word with one literal write has no
         effectful RHS to keep live. Other apparently unused definitions may
         still raise FP exceptions; do not expose them to ordinary DCE. */
      VKey *k=s->vmem?s->vmem->key+id:NULL;
      if(!k||!k->closed||!k->scalar_only||k->stores!=1||
         !s->vmem->key[homes[id].first_value].literal_word)continue;
    }
    Value *v=&s->values[id];
    if(v->virtual_local)--s->promoted_locals;
    v->fixed_frame=v->exported=v->virtual_local=false;
    v->block_value=true;v->type=s->values[homes[id].first_value].type;++s->block_homes;
    if(s->inline_local&&s->inline_local[id])++s->inline_epochs;
  }
done:
  free(homes);
}

static bool vector_object(CirType t,unsigned bytes){
  return t.kind==CIR_AGG&&t.size==bytes&&
         !(t.flags&(CIR_VOLATILE|CIR_ATOMIC|CIR_SEG_MASK));
}

/* A promoted local denotes a mutable vector slot. Its value-only casts
   (including inlined returns) are immutable snapshots. Reject the entire
   chain if an access needs an address, observes part of it or writes via
   an alias. Calls may still consume a complete by-value copy. */
static void vector_local_use(Fn *s,const CirInst *i,CirId *root){
  Value *values=s->values;
  if(i->op==CIR_CAST&&i->id&&i->a){
    Value *src=&values[i->a],*dst=&values[i->id];
    if(src->is_vec_val&&vector_object(i->type,src->vec_bytes)){
      dst->is_vec_val=true;
      dst->vec_bytes=src->vec_bytes;
    }
  }
  for(unsigned side=0;side<2;side++){
    CirId id=side?i->b:i->a;
    if(!id)continue;
    Value *v=&values[root[id]?root[id]:id];
    if(!v->vec_local_cand)continue;
    unsigned bytes=v->vec_bytes;
    if(i->op==CIR_CAST&&!side&&vector_object(i->type,bytes)){
      root[i->id]=root[id]?root[id]:id;
    }else if(i->op==CIR_COPY&&(side||!root[id])&&vector_object(i->type,bytes)){
      Value *other=&values[side?i->a:i->b];
      if(other->vec_local_cand||other->is_vec_val)v->vec_touched=true;
    }else if(((i->op==CIR_VECTOR_LANE||i->op==CIR_VECTOR_BLENDV)&&i->type.size==bytes)||
             (i->op==CIR_VECTOR_MEM&&side&&!i->id&&i->hi==bytes)||
             (i->op==CIR_RETURN&&vector_object(s->src->result,bytes)&&
              air_x64_vec_abi_bytes(reg_abi(s->src->result))==bytes)){
      v->vec_touched=true;
    }else v->vec_local_cand=false;
  }
  const CirType *types=cir_arg_types(i);
  for(size_t n=0;n<cir_nargs(i);n++){
    CirId id=cir_arg(i,n);
    Value *v=&values[root[id]?root[id]:id];
    if(!v->vec_local_cand)continue;
    if((i->op!=CIR_CALL&&i->op!=CIR_VECTOR_BLENDV)||!types||
       !vector_object(types[n],v->vec_bytes))v->vec_local_cand=false;
    else if(i->op==CIR_VECTOR_BLENDV)v->vec_touched=true;
  }
  const CirAsm *ca=cir_assembly(i);
  if(ca)for(size_t n=0;n<ca->nops;n++){
    CirId a=ca->ops[n].address,b=ca->ops[n].value;
    if(a)values[root[a]?root[a]:a].vec_local_cand=false;
    if(b)values[root[b]?root[b]:b].vec_local_cand=false;
  }
}

#include "cir_air_sret.inc"

#include "cir_tail_word_extract.inc"
static void prepare(Fn *s) {
  tail_word_plan(s);
  const CirFn *c=s->src;AirFunction *f=&s->f;
  bool private_frame_only=false,large_switch=false;
  unsigned vector_lanes=0;
  s->vector_transport=s->vector_transport && s->target==CIR_TARGET_X86_64 &&
    s->f.is_aot && s->f.use_avx && !s->f.x64_no_sse && (s->f.target_features&AIR_FEATURE_AVX2) &&
    !s->llvm_module && !s->module->sanitizer && !s->placement && !s->f.x64_cfi &&
    !s->f.abi_profile && !s->f.npins && !s->f.has_setjmp && s->code_model!=CIR_ABSOLUTE_KERNEL &&
    !c->noipa && !c->ms_abi && !c->preserve_none && !c->gnu_setjmp && !c->variadic &&
    !c->has_alloca && !c->has_musttail && c->next_id<=131072 &&
    !AIR_EXPERIMENTAL_SHARED_CIR_LOOP && !AIR_EXPERIMENTAL_SHARED_CIR_PHI;
  /* Beyond the small CFG limit, exporting each entry address can cost
     a stack slot and a pointer reload per block. Even with debug lines,
     the offset of a fixed object is independent of its contents. */
  const bool large_frame=c->len>AIR_CFG_MAX_BLOCKS&&s->target==CIR_TARGET_X86_64&&
    !s->llvm_module&&!c->ms_abi&&s->forward_local_stores&&!f->x64_cfi&&
    !c->gnu_setjmp&&!c->variadic&&!c->has_alloca&&!c->noipa;
  if(large_frame)s->rematerialize_frame=true;
  unsigned label_blocks=0;
  /* The result-home planner handles hidden buffers and direct INTEGER pair
     calls. Do not elide the whole-function privacy proof for either route. */
  s->has_result_home_candidate=bymemory(c->result);
  bool indirect_dispatch=false,lowbits_may_cycle=false;
  const bool guard_lowbits=s->lowbits_operands&&
    (f->loop_vectorize||s->lowbits_guard_loops);
  s->at=c->loc;
  if(s->target!=CIR_TARGET_X86_64){
    if(c->variadic&&!(s->target==CIR_TARGET_AARCH64||s->target==CIR_TARGET_RV64))fe_error(c->loc,"variadic function definitions are not supported for this target");
    if(c->gnu_setjmp)fe_error(c->loc,"__builtin_setjmp is not supported for this target");
    require_risc_abi_type(s,c->result,true,"function return");
    for(size_t p=0;p<c->nparams;p++)require_risc_abi_type(s,c->params[p],false,"function parameter");
  }
  if(c->gnu_setjmp){
    f->has_setjmp=f->x64_gnu_setjmp=1;
    s->forward_local_stores=s->rematerialize_frame=false;
  }
  s->promote_entry_locals=s->forward_local_stores&&(!f->extra_frame||((s->direct_scalar_homes||s->pn_private_entry_homes||s->private_debug_homes_trial||(s->scoped_mem2reg&&s->indirect_mem2reg&&c->len>AIR_CFG_MAX_BLOCKS))&&f->extra_frame==8))&&
    !f->x64_cfi&&!c->variadic&&!c->has_alloca;
  s->values=calloc(c->next_id,sizeof *s->values);s->blockmap=calloc(c->len+1,sizeof *s->blockmap);
  if(!s->values||!s->blockmap)fe_error(s->at,"out of memory");
  bool all_locals_no_escape=c->has_escape_facts&&!c->has_alloca&&!c->gnu_setjmp&&
                            !c->variadic&&!byref(c->result);
  const bool frame_addr_escapes=cir_frame_address_escapes(c);
  for(size_t p=0;p<c->nparams&&all_locals_no_escape;p++)
    if(byref(c->params[p]))all_locals_no_escape=false;
  for(size_t j=0;j<c->len;j++){
    const CirBlock *b=&c->blocks[j];s->blockmap[j+1]=f->nb++;
    const CirInst *term=&b->inst[b->len-1];
    /* Keep normalized producer shapes intact when they may feed a counted
       loop matcher. This is a profitability veto, not an arithmetic proof.
       An ELF-marked computed-goto body is already ineligible for counted-loop SIMD. */
    if(guard_lowbits&&!lowbits_may_cycle){
      unsigned id=(unsigned)j+1;
      if(term->op==CIR_INDIRECT_JUMP||
         (term->op==CIR_JUMP&&term->yes<=id)||
         (term->op==CIR_BRANCH&&(term->yes<=id||term->no<=id)))
        lowbits_may_cycle=true;
      if(term->op==CIR_SWITCH){
        if(!term->dispatch||term->dispatch->fallback<=id)lowbits_may_cycle=true;
        else for(size_t n=0;n<term->dispatch->count;n++)
          if(term->dispatch->cases[n].target<=id){lowbits_may_cycle=true;break;}
      }
    }
    /* Shape is a profitability selector, not evidence about indirect edges.
       plan_block_provenance still verifies the actual uses and label positions. */
    label_blocks += b->len && b->inst[0].op==CIR_LABEL_MARK;
    indirect_dispatch |= term->op==CIR_INDIRECT_JUMP;
    /* Above the x64 small-switch tree limit, keeping a cursor in a
       callee-saved register can avoid a reload at each dispatch. */
    if(term->op==CIR_SWITCH&&term->dispatch->count>16)large_switch=true;
    /* AIRBC v1.2 requires adjacent JNZ fallthrough; all other targets emit
       explicit 2-target AIR_JNZ directly without a synthetic jump block. */
    if(s->target==CIR_TARGET_AIRBC&&term->op==CIR_BRANCH&&term->no!=j+2&&!invert_for_fallthrough(s,term,j+2))f->nb++;
    for(size_t k=0;k<b->len;k++){const CirInst *i=&b->inst[k];
      if (s->vector_transport) {
        if (i->op==CIR_VECTOR_LANE && i->type.size==32) ++vector_lanes;
        if (cir_opaque_memory_barrier(i)||cir_returns_twice(i)||i->op==CIR_FRAME_ADDRESS||
            i->op==CIR_RETURN_ADDRESS||i->op==CIR_ALLOCA||i->op==CIR_STACK_SAVE||
            i->op==CIR_STACK_RESTORE||i->op==CIR_VLA_ALLOC||i->op==CIR_LABEL_ADDR||
            i->op==CIR_LABEL_MARK||i->op==CIR_INDIRECT_JUMP) s->vector_transport=false;
      }
      if(awide(i->type))s->has_wide_int=true;
      if(!s->has_result_home_candidate&&i->op==CIR_CALL&&
         (bymemory(i->type)||pair_result_call(s,i)))
        s->has_result_home_candidate=true;
      if(i->id){
        Value *v=&s->values[i->id];
        *v=(Value){.type=i->type,.block=(unsigned)j+1};
        v->fixed_frame=s->rematerialize_frame&&!j&&i->op==CIR_LOCAL&&i->hi<=8&&
                       (large_frame||i->imm<=8);
        if(i->op==CIR_LOCAL&&(!(i->subop&CIR_LOCAL_NO_ESCAPE)||i->hi>8))
          all_locals_no_escape=false;
        if(s->forward_local_stores&&i->op==CIR_LOCAL&&
           (i->imm==1||i->imm==2||i->imm==4||i->imm==8)&&
           !(i->subop&CIR_LOCAL_ADDR_TAKEN)){
          v->private_bytes=(uint8_t)i->imm;
          v->entry_candidate=j==0&&s->promote_entry_locals;
          v->sroa_copy_out=(i->subop&CIR_LOCAL_SROA_COPY_OUT)!=0;
        }
        if(i->op==CIR_VECTOR_LANE||i->op==CIR_VECTOR_SPLAT||
           i->op==CIR_VECTOR_BLENDV||(i->op==CIR_VECTOR_MEM&&i->id)){
          s->has_vector_ops=true;
          v->is_vec_val=true;
          v->vec_bytes=(uint8_t)i->type.size;
        }
        if(i->op==CIR_LOCAL&&j==0&&!s->llvm_module&&!s->debug&&
           s->target==CIR_TARGET_X86_64&&!f->x64_no_sse&&!c->has_alloca&&
           !c->gnu_setjmp&&!c->variadic&&!f->x64_cfi&&
           !(i->subop&CIR_LOCAL_ADDR_TAKEN)&&
           (i->imm==16||(i->imm==32&&(f->target_features&AIR_FEATURE_AVX2)))){
          v->vec_local_cand=true;
          v->vec_bytes=(uint8_t)i->imm;
        }
        if(i->op==CIR_CALL&&!cir_ms_abi(i)&&s->target!=CIR_TARGET_AIRBC&&
           i->type.kind==CIR_AGG&&reg_abi(i->type)&&i->type.align>8){
          v->reg_ret_candidate=true;
          s->has_overaligned_register_return=true;
        }
      }
      if(i->op==CIR_VECTOR_MEM||(i->op==CIR_VECTOR_MOVEMASK&&i->imm==32))s->has_vector_ops=true;
      if(i->op==CIR_CALL&&s->source_heat_hints&&i->sym&&i->call&&i->call->source_cold){
        if(!s->cold_blocks)s->cold_blocks=fe_alloc(c->len+1);
        s->cold_blocks[j+1]=1;
      }
      if((large_frame||(s->debug&&s->scalar_abi_carriers))&&
         (i->op==CIR_STACK_SAVE||i->op==CIR_STACK_RESTORE||
          i->op==CIR_VLA_ALLOC||i->op==CIR_ALLOCA||(i->op==CIR_LABEL_MARK&&k)))
        s->rematerialize_frame=false;
      /* Physical frame introspection exposes addresses not expressed in CIR,
       * unless __builtin_frame_address(0) is only used for non-escaping stack-limit checks. */
      if(i->op==CIR_FRAME_ADDRESS&&frame_addr_escapes){s->forward_local_stores=false;s->has_frame_address=true;all_locals_no_escape=false;}
      if(!s->llvm_module&&cir_returns_twice(i))s->f.has_setjmp=1;
      if(cir_returns_twice(i)||cir_opaque_memory_barrier(i)||(i->op==CIR_FRAME_ADDRESS&&frame_addr_escapes)||
         i->op==CIR_RETURN_ADDRESS||i->op==CIR_ALLOCA||i->op==CIR_VLA_ALLOC||
         i->op==CIR_STACK_SAVE||i->op==CIR_STACK_RESTORE||
         i->op==CIR_COPY||
         i->op==CIR_LABEL_MARK||i->op==CIR_LABEL_ADDR||i->op==CIR_INDIRECT_JUMP){
        if((i->op==CIR_FRAME_ADDRESS&&frame_addr_escapes)||i->op==CIR_RETURN_ADDRESS||
           cir_returns_twice(i)||cir_opaque_memory_barrier(i))
          s->rematerialize_frame=false;
        all_locals_no_escape=false;
      }
      if(all_locals_no_escape&&i->op==CIR_CALL){
        if(byref(i->type)||empty_abi(i->type))all_locals_no_escape=false;
        else if(i->call){
          for(size_t a=0;a<i->call->nargs;a++)
            if(byref(i->call->arg_types[a])){all_locals_no_escape=false;break;}
        }
      }
      /* A computed goto can change which store reaches a load, but the
         address of a fixed entry slot is the same at every target.
         Require private slots here and keep value promotion disabled
         below: no successor or dominance information is needed. */
      if(i->op==CIR_LABEL_MARK||i->op==CIR_LABEL_ADDR||i->op==CIR_INDIRECT_JUMP)
        private_frame_only=true;
      /* Keep the pre-existing frontend frame proof strict. Scalar AIR
         loads/stores carry volatility, but copies, wide values and
         address exposure do not use that scalar access contract. */
      if((i->type.flags&CIR_VOLATILE)&&
         (i->op==CIR_LOAD||i->op==CIR_STORE||i->op==CIR_COPY))
        private_frame_only=true;
      if(!s->forward_local_stores||cir_opaque_memory_barrier(i)||i->op==CIR_RETURN_ADDRESS||
         ((i->op==CIR_LABEL_MARK||i->op==CIR_LABEL_ADDR||i->op==CIR_INDIRECT_JUMP)&&
          !s->indirect_mem2reg)||
         i->op==CIR_STACK_SAVE||i->op==CIR_STACK_RESTORE||i->op==CIR_VLA_ALLOC||
         /* The scoped planner proves full-width, unescaped storage and
            reaching definitions. An ordinary indirect call has the same
            clobbers as a direct call, including writes through pointers. */
         (i->op==CIR_CALL&&(cir_returns_twice(i)||
          (!i->sym&&((!s->scoped_mem2reg&&!s->direct_scalar_homes&&!s->private_debug_homes_trial)||s->target!=CIR_TARGET_X86_64||
                     c->ms_abi||cir_ms_abi(i))))))
        s->promote_entry_locals=false;
    }
  }
  /* Only a single-entry direct successor predicts this particular branch.
     A cold callee in a shared join gives no evidence about which edge led
     there. The second pass is paid only by functions calling a cold symbol.
     Unknown or many-way predecessor sets simply forgo this secondary hint. */
  if(s->cold_blocks)for(size_t j=0;j<c->len;j++){
    const CirBlock *b=&c->blocks[j];const CirInst *t=&b->inst[b->len-1];
    if(t->op==CIR_INDIRECT_JUMP||t->op==CIR_SWITCH){
      free(s->cold_blocks);s->cold_blocks=NULL;break;
    }
    CirId ids[2];unsigned n=0;
    if(t->op==CIR_BRANCH||t->op==CIR_JUMP)ids[n++]=t->yes;
    if(t->op==CIR_BRANCH)ids[n++]=t->no;
    for(unsigned a=0;a<n;a++)if(s->cold_blocks[ids[a]]&&s->cold_blocks[ids[a]]<3)
      ++s->cold_blocks[ids[a]];
  }
  if(all_locals_no_escape)f->cir_frame_private=1;
  if(guard_lowbits&&lowbits_may_cycle&&!(label_blocks&&indirect_dispatch))
    s->lowbits_operands=false;
  if(f->nb>AIR_MAX_BLOCKS)fe_error(s->at,"AIR block limit exceeded");
  f->block=calloc(f->nb,sizeof *f->block); f->bcap=f->nb;
  CirId *vec_cast_src=NULL;
  /* Only functions using register intrinsics need the additional escape
     analysis. Ordinary aggregates and AVX-only TUs retain their ABI homes. */
  if(s->has_vector_ops&&!private_frame_only&&!s->llvm_module&&!s->debug&&
     s->target==CIR_TARGET_X86_64&&!f->x64_no_sse)
    vec_cast_src=calloc(c->next_id,sizeof *vec_cast_src);
  if (s->vector_transport && vector_lanes>=8 && !private_frame_only && !s->has_frame_address)
    s->vmem=calloc(1,sizeof(VecMem)+(size_t)c->next_id*sizeof(VKey));
  for(size_t j=0;j<c->len;j++)for(size_t k=0;k<c->blocks[j].len;k++){
    const CirInst *i=&c->blocks[j].inst[k];export_if(s,j+1,i->a);export_if(s,j+1,i->b);
    if(s->has_overaligned_register_return)
      call_result_use(s,i);
    if(s->forward_local_stores)local_use(s,i);
    if(large_switch&&s->scoped_mem2reg)dispatch_pointer_use(s,j==0,i);
    if(s->promote_entry_locals)entry_local_use(s,j+1,i);
    if(vec_cast_src)vector_local_use(s,i,vec_cast_src);
    if(s->vmem)vt_note_use(s,i,(unsigned)j+1,!vec_cast_src);
    for(size_t n=0;n<cir_nargs(i);n++)export_if(s,j+1,cir_arg(i,n));
    const CirAsm *ca=cir_assembly(i);
    if(ca)for(size_t n=0;n<ca->nops;n++){
      export_if(s,j+1,ca->ops[n].address);export_if(s,j+1,ca->ops[n].value);
    }
  }
  if(s->has_result_home_candidate)
    plan_sret(s);
  if(s->vmem)vt_finish(s);
  if(vec_cast_src){
    for(unsigned n=1;n<c->next_id;n++){
      Value *v=&s->values[n];
      if(v->vec_local_cand&&(v->vec_touched||v->vec_bytes==32)){
        v->vec_local=true;v->virtual_local=true;v->exported=false;v->fixed_frame=false;
      }
    }
    for(unsigned n=1;n<c->next_id;n++){
      if(vec_cast_src[n]&&s->values[vec_cast_src[n]].vec_local){
        s->values[n].is_vec_val=true;
        s->values[n].vec_bytes=s->values[vec_cast_src[n]].vec_bytes;
      }
    }
    free(vec_cast_src);
  }
  if(s->promote_entry_locals){
    /* Retain the single private scalar writer for an unread home. The
       same complete-use proof (including hidden/derived operands) that
       admits read-bearing entry homes still applies; lowering keeps the
       RHS effects but does not allocate or write the unused address. */
    bool dead_entry=s->module&&s->module->dead_entry_homes&&
      s->target==CIR_TARGET_X86_64&&s->f.is_aot&&!s->debug&&!s->llvm_module&&
      !s->placement&&!s->has_frame_address&&!c->ms_abi&&!c->preserve_none&&
      !c->has_musttail&&!c->noipa&&c->len==1;
    for(unsigned n=1;n<c->next_id;n++){
      Value *v=&s->values[n];
      if(!v->entry_candidate||(!v->entry_read&&!dead_entry)||!v->private_bytes)v->scalar_writer=0;
      else if(v->exported){
        /* Any interblock use of the local address now consumes only the
           store operand, whose entry definition dominates the read. */
        s->values[v->scalar_writer].exported=true;v->exported=false;
      }
    }
  }
  if(c->inline_residency&&c->ninline_homes&&!private_frame_only&&s->promote_entry_locals&&s->scoped_mem2reg&&
     s->rematerialize_frame&&s->target==CIR_TARGET_X86_64&&!c->ms_abi&&c->next_id<=65536){
    s->inline_local=calloc(c->next_id,1);
    if(s->inline_local)for(size_t i=0;i<c->ninline_homes;i++){
      CirId id=c->inline_homes[i];
      if(id<c->next_id&&s->values[id].private_bytes)s->inline_local[id]=1;
    }
  }
  if(s->promote_entry_locals){
    if(s->scoped_mem2reg||s->direct_scalar_homes||s->private_debug_homes_trial)plan_scoped_mem2reg(s,
        (large_switch||(indirect_dispatch&&label_blocks>16))&&
        s->target==CIR_TARGET_X86_64&&!c->ms_abi,NULL);
    else if(s->scalar_mem2reg)plan_scalar_mem2reg(s);
    if(s->cross)cross_entry_locals(s);
  }
  plan_hot_dispatch_homes(s);
  s->scalar_record_result=s->direct_scalar_homes&&s->scalar_abi_carriers&&dispatch_integer_aggregate(c->result);
  if(s->scalar_abi_carriers&&(s->direct_scalar_homes||s->dispatch_cfg)){
    plan_dispatch_raw_returns(s);plan_regword_locals(s);
  }else if((s->pn_private_entry_homes||
            (s->promote_entry_locals&&s->target==CIR_TARGET_X86_64&&!c->ms_abi))&&
           s->scoped_mem2reg){
    /* Preserve the handler ABI. Only private local copies may disappear. */
    plan_regword_locals(s);
  }
  for(unsigned n=1;n<c->next_id;n++){
    Value *v=&s->values[n];
    if(!s->rematerialize_frame||!v->exported||v->virtual_local||v->scalar_writer||
       n==s->return_local||(private_frame_only&&!large_frame&&!v->private_bytes))
      v->fixed_frame=false;
    if(v->fixed_frame){
      v->exported=false;
      if(v->private_bytes&&v->entry_pointer&&!v->reject_pointer){
        v->virtual_local=true;v->fixed_frame=false;s->promoted_locals++;
      }
    }
  }
  if(s->dispatch_only_provenance && !large_switch &&
     !(indirect_dispatch && label_blocks>16))s->block_provenance=false;
  plan_block_provenance(s);
#if !AIR_EXPERIMENTAL_SHARED_CIR_LOOP && !AIR_EXPERIMENTAL_SHARED_CIR_PHI
  if(s->module&&s->module->pair_leaves&&s->target==CIR_TARGET_X86_64&&
     !s->llvm_module&&!s->placement&&!s->module->lto)s->pair=pair_plan(s);
#endif
  if(s->wide_div_helper&&s->has_wide_int)plan_wide_divmod_params(s);
  plan_frame_coloring(s, large_frame, private_frame_only);
  if(s->tls_exec_mode&&s->target==CIR_TARGET_X86_64&&
     s->code_model!=CIR_ABSOLUTE_KERNEL&&!c->ms_abi){
    bool any_tls=false;
    for(size_t b=0;b<c->len;b++){
      const CirBlock *bb=&c->blocks[b];
      for(size_t k=0;k<bb->len;k++){
        const CirInst *i=&bb->inst[k];
        if(i->op==CIR_TLS_ADDR&&i->id&&i->id<c->next_id){
          Value *tv=&s->values[i->id];
          tv->tls_direct_only=1;
          tv->tls_le=(s->tls_exec_mode==2)||((i->subop&CIR_TLS_LOCAL_DEF)!=0);
          tv->tls_sym_idx=symbol(s->symbols,i->sym,false);
          any_tls=true;
        }
      }
    }
    if(any_tls){
      for(size_t b=0;b<c->len;b++){
        const CirBlock *bb=&c->blocks[b];
        for(size_t k=0;k<bb->len;k++){
          const CirInst *i=&bb->inst[k];
          if(i->a&&i->a<c->next_id&&s->values[i->a].tls_direct_only){
            bool ok=(i->op==CIR_LOAD||i->op==CIR_STORE)&&
                    !(i->type.flags&(CIR_SEG_MASK|CIR_ATOMIC|CIR_VOLATILE))&&
                    i->type.kind!=CIR_AGG&&!awide(i->type)&&
                    !(i->type.kind==CIR_FLOAT&&i->type.bits>64)&&
                    (i->type.size==1||i->type.size==2||i->type.size==4||i->type.size==8);
            if(!ok)s->values[i->a].tls_direct_only=0;
          }
          if(i->b&&i->b<c->next_id&&s->values[i->b].tls_direct_only)
            s->values[i->b].tls_direct_only=0;
          if(i->op==CIR_SELECT&&i->yes&&i->yes<c->next_id&&s->values[i->yes].tls_direct_only)
            s->values[i->yes].tls_direct_only=0;
          for(size_t z=0;z<cir_nargs(i);z++){
            CirId arg=cir_arg(i,z);
            if(arg&&arg<c->next_id&&s->values[arg].tls_direct_only)
              s->values[arg].tls_direct_only=0;
          }
          const CirAsm *ca=cir_assembly(i);
          if(ca)for(size_t z=0;z<ca->nops;z++){
            if(ca->ops[z].address&&ca->ops[z].address<c->next_id)
              s->values[ca->ops[z].address].tls_direct_only=0;
            if(ca->ops[z].value&&ca->ops[z].value<c->next_id)
              s->values[ca->ops[z].value].tls_direct_only=0;
          }
        }
      }
      for(unsigned n=1;n<c->next_id;n++)
        if(s->values[n].tls_direct_only)s->values[n].exported=false;
    }
  }
  for(unsigned n=1;n<c->next_id;n++)if(s->values[n].exported||s->values[n].virtual_local)s->values[n].var=f->nvars++;
  if(s->pair){s->pair->first_var=f->nvars;f->nvars+=2*c->nparams;}
  f->vars=calloc(f->nvars?f->nvars:1,sizeof *f->vars); f->varcap=f->nvars;
  if(!f->vars||!f->block)fe_error(s->at,"out of memory");
  for(unsigned n=1;n<c->next_id;n++)if(s->values[n].exported||s->values[n].virtual_local){
    if(s->values[n].vec_local||s->values[n].is_vec_val){
      f->vars[s->values[n].var].type=AIR_SVEC;
      f->vars[s->values[n].var].vec_bytes=s->values[n].vec_bytes;
    }else f->vars[s->values[n].var].type=word(s,s->values[n].type);
  }
  if(c->nparams>UINT_MAX/2-1)fe_error(s->at,"too many parameters");
  s->memret=bymemory(c->result)&&!air_x87_result_slots(c->result.abi);f->sysv_ret_abi=s->scalar_record_result?0:(uint8_t)reg_abi(c->result);
  (void)word(s,c->result);
  size_t cap=c->nparams*2+1;
  f->argc=s->memret;f->param_cap=(unsigned)cap;
  f->param_f64=calloc(cap,1);f->param_restrict=calloc(cap,1);s->args=calloc(c->nparams?c->nparams:1,sizeof *s->args);
  s->param_slot=calloc(c->nparams?c->nparams:1,sizeof *s->param_slot);
  s->param_abi=calloc(c->nparams?c->nparams:1,sizeof *s->param_abi);
  if(!f->param_f64||!f->param_restrict||!s->args||!s->param_slot||!s->param_abi)fe_error(s->at,"out of memory");
  AirStackArg *mem=NULL;AbiBank bank={.gp=s->memret};
  for(size_t p=0;p<c->nparams;p++){
    CirType t=c->params[p];if(empty_abi(t))continue;
    unsigned abi=alloc_regabi(&bank,t);
    s->param_slot[p]=f->argc;s->param_abi[p]=abi;
    if(air_x64_vec_abi_bytes(abi)){
      f->param_f64[f->argc++]=air_x64_vec_arg_class(abi);
    }else if(abi){
      for(unsigned a=abi;a;a>>=2)if(a&3)f->param_f64[f->argc++]=(a&3)==AIR_ABI_SSE;
    }else{
      if(byref(t)){if(!mem)mem=fe_alloc(cap*sizeof *mem);mem[f->argc]=memory_arg(s,t);}
      /* A restrict-qualified pointer parameter is one GP word; record the
         source permission on its AIR_ARG slot. It is not a proof. */
      uint8_t is_r=c->param_restrict?c->param_restrict[p]:0;
      f->param_restrict[f->argc]=is_r;
      if(is_r)
        cir_air_add_obj_fact(f,(AirObjFact){
          .offset=0,.size=f->argc,.kind=AIR_OBJ_PARAM,.flags=AIR_OBJ_NOALIAS});
      f->param_f64[f->argc++]=fp(t);
    }
  }
  f->param_stack=mem;
  f->ret_f64=fp(c->result);f->is_vararg=c->variadic;
  /* Mode 2 delegates the incoming shuffle to the native emitter, where
     the allocated destinations and the need for snapshots are known. */
  f->c_preserve_none=s->pn_private_entry_homes?2:(uint8_t)c->preserve_none;
}
#if AIR_EXPERIMENTAL_SHARED_CIR_CFG
/* Copy only a bounded scalar diamond from source CIR. The original C
 * IR still owns instructions, locals and ABI lowering. */
static void cir_cfg_stage(const CirFn *c,AirCirCfgDiamond *g){
  if(c->len!=AIR_CIR_CFG_BLOCKS||c->nparams>6||c->variadic||c->ms_abi||
     c->has_alloca||c->gnu_setjmp||!cir_shared_i64(c->result))return;
  for(size_t p=0;p<c->nparams;p++)if(!cir_shared_i64(c->params[p]))return;
  uint32_t first=1;
  for(unsigned j=1;j<=AIR_CIR_CFG_BLOCKS;j++){
    const CirBlock *b=&c->blocks[j-1];
    if(!b->len||b->len>64||first+b->len>65)return;
    const CirInst *t=&b->inst[b->len-1];
    unsigned value=0,yes=0,no=0;
    AirCirCfgOp op;
    switch(t->op){
    case CIR_BRANCH:op=AIR_CIR_CFG_BRANCH;yes=t->yes;no=t->no;break;
    case CIR_JUMP:op=AIR_CIR_CFG_JUMP;yes=t->yes;break;
    case CIR_RETURN:op=AIR_CIR_CFG_RETURN;break;
    default:return;
    }
    for(unsigned k=0;k+1<b->len;k++){
      const CirInst *i=&b->inst[k];
      switch(i->op){
      case CIR_PARAM:case CIR_CONST:case CIR_LOCAL:case CIR_LOAD:case CIR_STORE:
      case CIR_CAST:case CIR_ADD:case CIR_SUB:case CIR_MUL:
      case CIR_AND:case CIR_OR:case CIR_XOR:case CIR_EQ:case CIR_NE:
      case CIR_LT:case CIR_LE:case CIR_GT:case CIR_GE:
        break;
      default:return;
      }
      if(i->type.flags&(CIR_VOLATILE|CIR_ATOMIC|CIR_SEG_MASK))return;
      if(!t->a||t->a!=i->id)continue;
      if(op==AIR_CIR_CFG_BRANCH){
        if(i->type.kind!=CIR_INT||!(i->type.flags&CIR_BOOL)||i->type.abi)return;
        value=air_cir_cfg_value(g,j,i->id,first+k,AIR_CIR_CFG_TRUTH);
      }else if(op==AIR_CIR_CFG_RETURN){
        if(!cir_shared_i64(i->type))return;
        value=air_cir_cfg_value(g,j,i->id,first+k,AIR_CIR_CFG_I64);
      }
    }
    if(!air_cir_cfg_block(g,j,first,first+(uint32_t)b->len-1,op,value,yes,no))return;
    first+=(uint32_t)b->len;
  }
  (void)air_cir_cfg_finish(g);
}
#endif

#if AIR_EXPERIMENTAL_SHARED_CIR_PHI
static uint8_t cir_phi_integer_kind(CirType t){
  if(t.kind!=CIR_INT||(t.flags&~CIR_UNSIGNED)||t.abi||t.size>8||t.bits!=8*t.size)return 0;
  return air_cir_phi_integer_kind(t.size,!(t.flags&CIR_UNSIGNED));
}
static const CirInst *cir_phi_local(const CirFn *c,CirId id,unsigned bytes){
  const CirBlock *b=&c->blocks[0];
  for(size_t k=0;k+1<b->len;k++){
    const CirInst *i=&b->inst[k];
    if(i->id==id&&i->op==CIR_LOCAL&&i->type.kind==CIR_PTR&&
       !i->type.flags&&i->imm==bytes&&i->hi==bytes)return i;
  }
  return NULL;
}
static void cir_phi_stage(const CirFn *c,const AirCirCfgDiamond *g,AirCirPhiGroup *p){
  if(!g->finished)return;
  /* Admit other reads only from distinct, definitely initialized signed
     parameter homes. A scalar from an uninitialized local is not a phi input. */
  CirId param_home[6]={0};
  uint32_t param_init[6]={0};
  const CirBlock *entry=&c->blocks[0];
  for(unsigned k=1;k+1<entry->len;k++){
    const CirInst *i=&entry->inst[k],*prev=&entry->inst[k-1];
    if(i->op!=CIR_STORE||prev->op!=CIR_PARAM||prev->id!=i->b||
       prev->imm>=c->nparams||!cir_shared_i64(prev->type)||!cir_shared_i64(i->type)||
       !cir_phi_local(c,i->a,8))continue;
    unsigned arg=(unsigned)prev->imm;
    if(param_home[arg])return;
    for(unsigned a=0;a<c->nparams;a++)if(param_home[a]==i->a)return;
    param_home[arg]=i->a;
    param_init[arg]=k;
  }
  AirCirPhiInput in[AIR_CIR_PHI_MAX_HOMES]={0};
  unsigned nhome=0;
  const CirBlock *join=&c->blocks[g->join-1];
  for(unsigned k=0;k+1<join->len;k++){
    const CirInst *i=&join->inst[k];
    if(i->op!=CIR_LOAD)continue;
    uint8_t kind=cir_phi_integer_kind(i->type);
    if(!i->a||!kind||!cir_phi_local(c,i->a,air_cir_phi_storage_bytes(kind)))return;
    unsigned arg=0,h=0;
    while(arg<c->nparams&&param_home[arg]!=i->a)arg++;
    if(arg<c->nparams)continue;
    while(h<nhome&&in[h].home!=i->a)h++;
    if(h==nhome){
      if(nhome==AIR_CIR_PHI_MAX_HOMES)return;
      in[nhome++].home=i->a;
    }
    uint32_t order=g->first[g->join-1]+k;
    if(!air_cir_phi_input_read(&in[h],(AirCirPhiRef){i->id,order,order,g->join,kind}))
      return;
  }
  if(!nhome)return;
  for(unsigned j=1;j<=AIR_CIR_CFG_BLOCKS;j++){
    const CirBlock *b=&c->blocks[j-1];
    unsigned arm=j==g->yes[0]?0:j==g->no[0]?1:2;
    for(unsigned k=0;k<b->len;k++){
      const CirInst *i=&b->inst[k];
      unsigned h=0;
      for(unsigned u=0;u<nhome;u++)if(i->b==in[u].home)return;
      while(h<nhome&&in[h].home!=i->a)h++;
      if(h==nhome){
        /* Unrecognized memory is never part of the proof. In particular a
           neighboring frame object is not automatically an admitted home. */
        if(i->op!=CIR_LOAD&&i->op!=CIR_STORE)continue;
        if(!i->a||!cir_shared_i64(i->type))return;
        unsigned arg=0;
        while(arg<c->nparams&&param_home[arg]!=i->a)arg++;
        if(arg==c->nparams)return;
        if(i->op==CIR_STORE){
          if(j!=g->entry||k!=param_init[arg])return;
        }else if(j==g->entry&&k<=param_init[arg])return;
        continue;
      }
      uint8_t kind=in[h].result.type;
      if(cir_phi_integer_kind(i->type)!=kind)return;
      /* Every direct join read was recorded above; other reads still
         bypass the proof, including reads before both definitions. */
      if(i->op==CIR_LOAD&&j==g->join)continue;
      if(i->op!=CIR_STORE||arm>=2||in[h].in[arm].value||!i->b)return;
      for(unsigned d=0;d<k;d++){
        const CirInst *def=&b->inst[d];
        if(def->id!=i->b)continue;
        if(cir_phi_integer_kind(def->type)!=kind)return;
        in[h].in[arm]=(AirCirPhiRef){def->id,g->first[j-1]+d,g->first[j-1]+k,
                                    (uint8_t)j,kind};
        break;
      }
      if(!in[h].in[arm].value)return;
    }
  }
  (void)air_cir_phi_group_build(p,g,in,nhome);
}

static unsigned cir_phi_lower(Fn *s,const CirInst *i,const AirCirPhiGroup *p,
                              const unsigned *slots,uint32_t order){
  AirCirPhiAccess plan;
  unsigned h;
  if((i->op!=CIR_STORE&&i->op!=CIR_LOAD)||
     !air_cir_phi_group_access(p,s->cur,i->a,order,i->op==CIR_STORE?i->b:i->id,&h,&plan)||
     cir_phi_integer_kind(i->type)!=plan.kind)
    return lower(s,i);
  Value *home=&s->values[p->phi[h].home];
  unsigned slot=slots[h];
  unsigned result=0;
  if(plan.op==AIR_VSET){
    /* Keep an existing native home write for compatibility. If baseline C
       mem2reg has already made this home virtual, reuse its slot. */
    unsigned value=get(s,plan.source);
    result=lower(s,i);
    if(!home->virtual_local){
      s->f.vars[slot].uses++;
      /* A physical narrow store truncates; capture exactly what its
         typed reload would see, never the pre-storage carrier. */
      put(s,plan.op,plan.type,normalize(s,value,i->type),0,0,slot);
    }
  }else{
    s->stored_local=0;
    s->f.vars[slot].uses++;
    result=put(s,plan.op,plan.type,0,0,0,slot);
  }
  if(cir_air_env()->shared_phi_trace)
    fprintf(stderr,"shared-cir-phi: C23 %s block=%u value=%u op=%s\n",
            s->src->name,s->cur,plan.identity,plan.op==AIR_VSET?"vset":"vget");
  return result;
}
#endif

#if AIR_EXPERIMENTAL_SHARED_CIR_LOOP
#include "cir_air_loop.inc"
#endif

/* Recognize ordered min/max diamonds and a conditional update of a
 * private accumulator. Reuse the comparison's exact operands. Never
 * speculate a memory load or turn a conditional memory store into a write. */
static CirId lower_fp_choice(Fn *s, const CirBlock *b) {
  AirFunction *f = &s->f;
  if (s->direct_ssa && s->direct_ssa->active) return 0;
  if (!f->use_avx || !s->scoped_mem2reg || s->debug || s->llvm_module ||
      s->target != CIR_TARGET_X86_64 || b->len < 3) return 0;
  const CirInst *br = b->inst + b->len-1, *cast = br-1, *cmp = br-2;
  if (br->source_truth || br->yes == br->no || cast->op != CIR_CAST ||
      !(cast->type.flags & CIR_BOOL) || cast->type.bits != 1 || cast->id != br->a || cmp->id != cast->a ||
      (cmp->op != CIR_LT && cmp->op != CIR_GT)) return 0;
  unsigned id = s->values[cmp->id].av;
  if (id >= f->nv || f->v[id].op != AIR_FCMP) return 0;
  const CirBlock *yes = s->src->blocks + br->yes-1, *no = s->src->blocks + br->no-1;
  const CirInst *y = yes->inst, *n = no->inst;
  CirId join, home;
  bool reverse;
  if (yes->len == 2 && no->len == 2 && y->op == CIR_STORE && n->op == CIR_STORE &&
      y->a == n->a && y[1].op == CIR_JUMP && n[1].op == CIR_JUMP && y[1].yes == n[1].yes) {
    home = y->a;
    join = y[1].yes;
    reverse = y->b == cmp->b && n->b == cmp->a;
    if (!reverse && (y->b != cmp->a || n->b != cmp->b)) return 0;
  } else if (b->len >= 5 && yes->len == 3 && y->op == CIR_LOAD &&
             !s->values[y->id].exported && s->values[y->a].virtual_local &&
             y[1].op == CIR_STORE && y[1].b == y->id &&
             y[2].op == CIR_JUMP && y[2].yes == br->no) {
    const CirInst *l = cmp-2, *r = cmp-1;
    if (l->op != CIR_LOAD || r->op != CIR_LOAD ||
        l->id != cmp->a || r->id != cmp->b) return 0;
    home = y[1].a;
    join = br->no;
    reverse = y->a == r->a && home == l->a;
    if (!reverse && (y->a != l->a || home != r->a)) return 0;
  } else return 0;
  Value *v = s->values + home;
  if (!v->virtual_local || !fp(v->type)) return 0;
  unsigned lhs = f->v[id].a, rhs = f->v[id].b;
  AirType type = word(s,v->type);
  if (type != f->v[lhs].type || type != f->v[rhs].type) return 0;
  unsigned sel = put(s,AIR_SELECT,type,id,reverse ? rhs : lhs,0,0);
  f->v[sel].c = reverse ? lhs : rhs;
  ++f->vars[v->var].uses;
  put(s,AIR_VSET,type,sel,0,0,v->var);
  return join;
}

/* Coalesce consecutive integer zero stores after promotion. Recognize
 * only the contiguous constant-offset run emitted for initializers. Keep
 * all intermediate definitions, which may have other uses. */
static size_t lower_zero_run(Fn *s, const CirBlock *b, size_t k) {
  const CirInst *head = b->inst+k;
  if (!k || s->target != CIR_TARGET_X86_64 || s->llvm_module || s->debug ||
      !s->scoped_mem2reg || s->f.x64_no_sse || head->id ||
      head->type.kind != CIR_INT || head->type.size != 8 || head->type.bits != 64 ||
      head->type.flags != CIR_UNSIGNED || head[-1].op != CIR_CONST ||
      head[-1].imm || head[-1].id != head->b) return 0;
  size_t end = k+1, bytes = 8;
  while (end+4 <= b->len && bytes < 128) {
    const CirInst *p = b->inst+end;
    if (p->op != CIR_CONST || p->imm != bytes || p->type.bits != 64 ||
        p[1].op != CIR_PTRADD || p[1].a != head->a || p[1].b != p->id ||
        p[2].op != CIR_CONST || p[2].imm ||
        p[3].op != CIR_STORE || p[3].id || p[3].a != p[1].id || p[3].b != p[2].id ||
        p[3].type.kind != CIR_INT || p[3].type.flags != CIR_UNSIGNED ||
        p[3].type.size != 8 || p[3].type.bits != 64) break;
    bytes += 8;
    end += 4;
  }
  if (bytes < 32) return 0;
  s->stored_local = 0;
  put(s,AIR_MEMORY,AIR_U64,get(s,head->a),0,air_memory_aux(AIR_MEM_FILL_BYTE,0),bytes);
  return end;
}

#include "cir_air_direct_ssa.inc"

static void translate(Fn *s) {
  const CirFn *c=s->src;AirFunction *f=&s->f;prepare(s);
  CirDirectSsa *direct_ssa_plan=(CirDirectSsa *)calloc(1,sizeof *direct_ssa_plan);
  if(direct_ssa_plan && cir_direct_ssa_plan(s,direct_ssa_plan))s->direct_ssa=direct_ssa_plan;
  else {free(direct_ssa_plan);direct_ssa_plan=NULL;s->direct_ssa=NULL;}
  cir_stage_shared_function(s);
  size_t shared_cursor=0;
#if AIR_EXPERIMENTAL_SHARED_CIR_LOOP
  AirCirLoopSlot loop={0};
  AirCirLoopBindings loop_bind={0};
  uint32_t loop_pos=1;
  if(!s->debug)cir_loop_stage(c,&loop);
  if(loop.ready){
    const Value *home=&s->values[loop.home];
    if(home->scalar_writer||(home->virtual_local&&
       (home->var>=f->nvars||!cir_shared_i64(home->type)||f->vars[home->var].type!=AIR_I64)))
      loop.ready=0;
    else{
      unsigned slot=home->var;
      if(!home->virtual_local){
        f->vars=more(f->vars,&f->varcap,f->nvars+1,sizeof *f->vars);
        slot=f->nvars++;f->vars[slot]=(AirVar){.type=AIR_I64};
      }
      air_cir_loop_bind_begin(&loop_bind,slot);
    }
  }
#endif
#if AIR_EXPERIMENTAL_SHARED_CIR_CFG
  AirCirCfgDiamond cfg={0};
  uint32_t cfg_first=1;
  cir_cfg_stage(c,&cfg);
#endif
#if AIR_EXPERIMENTAL_SHARED_CIR_PHI
  AirCirPhiGroup phi={0};
  unsigned phi_slots[AIR_CIR_PHI_MAX_HOMES];
  if(!s->debug)cir_phi_stage(c,&cfg,&phi);
  /* Check every home before creating slots. The C layout can visit the join
     before an arm, so validation must not depend on lowering visit order. */
  for(unsigned h=0;h<phi.count;h++){
    const Value *home=&s->values[phi.phi[h].home];
    unsigned kind=phi.phi[h].refs[2].type;
    if(home->scalar_writer||(home->virtual_local&&
       (home->var>=f->nvars||f->vars[home->var].type!=air_cir_phi_air_word(kind)||
        cir_phi_integer_kind(home->type)!=kind)))phi.count=0;
  }
  for(unsigned h=0;h<phi.count;h++){
    const Value *home=&s->values[phi.phi[h].home];
    if(home->virtual_local)phi_slots[h]=home->var;
    else{
      f->vars=more(f->vars,&f->varcap,f->nvars+1,sizeof *f->vars);
      phi_slots[h]=f->nvars++;
      f->vars[phi_slots[h]]=(AirVar){.type=air_cir_phi_air_word(phi.phi[h].refs[2].type)};
    }
  }
#endif
  for(unsigned ri=0;ri<c->len;ri++) {
    unsigned j=(s->direct_ssa&&s->direct_ssa->active)?(unsigned)s->direct_ssa->rpo[ri]+1u:ri+1u;
    unsigned bi=s->blockmap[j];AirBlock *out=&f->block[bi];const CirBlock *b=&c->blocks[j-1];s->cur=j;
    s->at=b->inst[0].loc;s->stored_local=0;
    if(s->direct_ssa&&s->direct_ssa->active)cir_direct_ssa_begin_block(s,s->direct_ssa,bi,(int)s->at.line);
    else out->start=f->nv;
    if(j==1) {
      if(s->memret)s->retbuf=put(s,AIR_ARG,AIR_U64,0,0,0,0);
      /* Capture physical parameter registers before reconstructing any
         aggregate homes. All AIR_ARG instructions precede setters/loads. */
      unsigned words_buf[16];
      unsigned *words=f->argc>16?fe_alloc(f->argc*sizeof *words):words_buf;
      for(size_t p=0;p<c->nparams;p++){
        if(empty_abi(c->params[p]))continue;
        unsigned abi=s->param_abi[p],slot=s->param_slot[p];
        if(air_x64_vec_abi_bytes(abi)){
          s->args[p]=put(s,AIR_ARG,AIR_U64,0,0,0,slot);
        }else if(abi){
          for(unsigned a=abi;a;a>>=2)if(a&3){
            words[slot]=put(s,AIR_ARG,(a&3)==AIR_ABI_SSE?AIR_F64:AIR_U64,0,0,0,slot);slot++;
          }
        }else s->args[p]=put(s,AIR_ARG,word(s,c->params[p]),0,0,0,slot);
      }
      for(size_t p=0;p<c->nparams;p++)if(empty_abi(c->params[p])) {
        s->args[p]=frame(s,1,c->params[p].align);
      }else if(s->pair){
        for(unsigned lane=0;lane<2;lane++){
          unsigned var=s->pair->first_var+2*p+lane;
          f->vars[var]=(AirVar){AIR_U64,1};
          put(s,AIR_VSET,AIR_U64,words[s->param_slot[p]+lane],0,0,var);
        }
      }else if(p<64&&(s->raw_param_mask&(UINT64_C(1)<<p))){
        s->args[p]=words[s->param_slot[p]];
      }else if(s->param_abi[p]&&!air_x64_vec_abi_bytes(s->param_abi[p])){
        unsigned abi=s->param_abi[p],slot=s->param_slot[p];
        unsigned home=frame(s,16,c->params[p].align>8?c->params[p].align:8);
        for(unsigned j=0;abi;abi>>=2,j++)if(abi&3){
          unsigned x=words[slot++];
          put(s,AIR_STORE,AIR_U64,byte_offset(s,home,j*8),x,(abi&3)==AIR_ABI_SSE?40:8,0);
        }
        s->args[p]=home;
      }
      if(f->argc>16)free(words);
      if(s->memret && c->len>1){
        f->vars=more(f->vars,&f->varcap,f->nvars+1,sizeof *f->vars);
        unsigned id=f->nvars++;f->vars[id]=(AirVar){AIR_U64,1};
        put(s,AIR_VSET,AIR_U64,s->retbuf,0,0,id);s->retbuf=id;
      }
      if(c->has_alloca){
        f->vars=more(f->vars,&f->varcap,f->nvars+1,sizeof *f->vars);
        s->alloca_floor=f->nvars++;
        f->vars[s->alloca_floor]=(AirVar){AIR_U64,1};
        put(s,AIR_VSET,AIR_U64,rawimm(s,UINT64_MAX),0,0,s->alloca_floor);
      }
      if(s->regword_local){
        for(CirId id=1;id<c->next_id;id++)
          if(s->regword_local[id].init_zero)
            regword_write(s,&s->regword_local[id],rawimm(s,0));
      }
      if(s->direct_ssa&&s->direct_ssa->active)cir_direct_ssa_init_entry_zeros(s,s->direct_ssa);
    }
#if AIR_EXPERIMENTAL_SHARED_CIR_COLUMNS
    AirCirScalarColumns columns;
    air_cir_columns_init(&columns);
    s->shared_columns=&columns;
    for(size_t k=0;k+1<b->len&&columns.count<AIR_CIR_SCALAR_COLUMN_CAP;k++){
      const CirInst *i=&b->inst[k]; AirCirScalarBinaryOp op;
      if(cir_classify_scalar(s,i,&op))
        air_cir_columns_stage(&columns,(uint32_t)k+1,i->id,op,AIR_I64);
    }
#endif
    size_t zero_end=0;
    for(size_t k=0;k+1<b->len;k++){
      const CirInst *i=&b->inst[k];s->at=i->loc;
      /* Observe source memory effects before *any* lowering fast path. A
         fused zero run skips lower() for its stores, but each original
         write still invalidates overlapping vector snapshots. Its only
         intervening instructions are integer constants and pointer adds. */
      if(s->vmem)vt_visit(s,i);
      if(i->op==CIR_STORE){
        if(k<zero_end)continue;
        zero_end=lower_zero_run(s,b,k);
        if(zero_end)continue;
      }
      s->cur_shared_node=s->shared_cir
        ?shared_node_at(s,i,(shared_cursor+k)+1,(uint32_t)(j+1)):NULL;
#if AIR_EXPERIMENTAL_SHARED_CIR_COLUMNS
      s->shared_order=(uint32_t)k+1;
#endif
      if(i->op==CIR_PARAM&&j!=1)fe_error(i->loc,"CIR backend: parameter binding must be in entry");
#if AIR_EXPERIMENTAL_SHARED_CIR_LOOP
      if(loop.ready){
        save(s,i->id,cir_loop_lower(s,i,&loop,&loop_bind,loop_pos+(uint32_t)k,bi));
        continue;
      }
#endif
      unsigned rotated;
      if(lower_rotate(s,b,k,&rotated)){save(s,i->id,rotated);continue;}
#if AIR_EXPERIMENTAL_SHARED_CIR_PHI
      unsigned lowered=phi.count?cir_phi_lower(s,i,&phi,phi_slots,cfg_first+(uint32_t)k):lower(s,i);
      save(s,i->id,lowered);
#else
      save(s,i->id,lower(s,i));
#endif
    }
#if AIR_EXPERIMENTAL_SHARED_CIR_COLUMNS
    s->shared_columns=NULL;
#endif
    s->cur_shared_node=NULL;
    shared_cursor+=b->len;
    const CirInst *term=&b->inst[b->len-1];s->at=term->loc;air_block_set_line(f,bi,(int)term->loc.line);
    CirId term_value=term->a;
    const bool direct=term->op==CIR_JUMP||term->op==CIR_BRANCH;
    CirId term_yes=direct?term->yes:0,term_no=term->op==CIR_BRANCH?term->no:0;
    AirExit term_exit=term->op==CIR_BRANCH?AIR_JNZ:term->op==CIR_JUMP?AIR_JMP:AIR_RET;
#if AIR_EXPERIMENTAL_SHARED_CIR_CFG
    if(cfg.finished){
      AirCirCfgExit x;
      AirCirCfgOp op=term->op==CIR_BRANCH?AIR_CIR_CFG_BRANCH:
                       term->op==CIR_RETURN?AIR_CIR_CFG_RETURN:AIR_CIR_CFG_JUMP;
      if(air_cir_cfg_exit(&cfg,j,cfg_first+(uint32_t)b->len-1,op,term->a,&x)){
        term_value=x.source;
        term_yes=x.yes;
        term_no=x.no;
        term_exit=x.lower_exit;
        if(cir_air_env()->shared_cfg_trace)
          fprintf(stderr,"shared-cir-cfg: C23 %s block=%u op=%u value=%u yes=%u no=%u join=%u\n",
                  c->name,x.block,(unsigned)op,x.value,x.yes,x.no,(unsigned)cfg.join);
      }
      cfg_first+=(uint32_t)b->len;
    }
#endif
    /* Multi-way terminators lower from the shared typed switch table when
       staging captured one; otherwise the legacy CIR dispatch below runs. */
    bool term_shared=false;
    unsigned sw_val=term->op==CIR_SWITCH
        ?widen_to_64(s,get(s,term->a),s->values[term->a].type):0;
    if(term->op==CIR_SWITCH&&s->shared_cir&&shared_cursor>0){
      const AirCirNode *sn=shared_node_at(s,term,shared_cursor,(uint32_t)(j+1));
      CirSharedSwitchCtx swx={s,out};
      AirCirLowerPolicy pol=s->target==CIR_TARGET_X86_64
          ?air_cir_policy_c23_x64():air_cir_policy_c23_generic();
      pol.emit_switch=cir_emit_shared_switch;
      if(sn)term_shared=air_cir_lower_terminator(s->shared_cir,&swx,&pol,sn,sw_val);
    }
    if(!term_shared)switch(term->op){
    case CIR_JUMP:out->exit=term_exit;out->target=s->blockmap[term_yes];break;
    case CIR_INDIRECT_JUMP:out->exit=AIR_JMPI;out->result=get(s,term->a);break;
    case CIR_SWITCH:{
      const CirSwitch *d=term->dispatch;
      unsigned start=f->nswitch_cases;
      if(d->count>AIR_MAX_VALUES-start||
         !air_switch_reserve(f,f->nswitches+1,start+(unsigned)d->count))
        fe_error(term->loc,"CIR to AIR: cannot allocate switch in %s",c->name);
      out->exit=AIR_SWITCH;out->target=f->nswitches++;out->result=sw_val;
      f->switches[out->target]=(AirSwitch){start,(unsigned)d->count,s->blockmap[d->fallback]};
      for(size_t n=0;n<d->count;n++){
        const CirSwitchCase *cs=d->cases+n;
        f->switch_cases[f->nswitch_cases++]=(AirSwitchCase){cs->key,s->blockmap[cs->target],cs->span};
      }
      break;
    }
    case CIR_BRANCH:{
      unsigned next_j=(s->direct_ssa&&s->direct_ssa->active)
        ?(ri+1u<c->len?(unsigned)s->direct_ssa->rpo[ri+1u]+1u:0u):(j+1u);
      bool invert=invert_for_fallthrough(s,term,next_j);
      bool need_trampoline=(s->target==CIR_TARGET_AIRBC)&&!invert&&term_no!=j+1;
      CirId join=lower_fp_choice(s,b);
      if(join){
        out->exit=AIR_JMP;out->target=s->blockmap[join];
        if(need_trampoline){
          f->block[bi+1]=(AirBlock){.start=f->nv,.end=f->nv,.exit=AIR_JMP,
            .target=s->blockmap[term_no]};
          air_block_set_line(f,bi+1,(int)s->at.line);
        }
        break;
      }
      unsigned cond=get(s,term_value);CirType t=s->values[term_value].type;
      cond=awide(t)?wtruth(s,cond):fp(t)?truth(s,cond,t):cond;
      /* Negate the evaluated truth, not a floating comparison: ordered
         comparisons and their complements differ for NaN. AIR folds an
         integer comparison followed by ZERO directly to inverse flags. */
      unsigned cond_val=branch_truth(s,cond,invert);
      unsigned true_blk=s->blockmap[invert?term_no:term_yes];
      unsigned false_blk=s->blockmap[invert?term_yes:term_no];
      if(term_exit==AIR_JNZ&&!need_trampoline&&false_blk!=bi+1u){
        air_block_set_jnz(out,cond_val,true_blk,false_blk);
      }else{
        out->exit=term_exit;out->target=true_blk;out->result=cond_val;
        air_block_clear_jnz_false(out);
      }
      unsigned source=term->source_truth;
      if(!source&&s->cold_blocks){
        bool y=s->cold_blocks[term_yes]==2,n=s->cold_blocks[term_no]==2;
        if(y!=n)source=y?101:901;
      }
      if(s->source_heat_hints&&source&&term_yes!=term_no){
        /* CIR records P(yes); AIR records P(taken). A folded branch is never
           an observation. Preexisting AIR optimizers may drop these facts. */
        if(!s->source_edges){
          s->source_edges=calloc(f->nb,sizeof *s->source_edges);
          if(!s->source_edges)fe_error(s->at,"out of memory compiling branch hints");
          s->source_hints=(AirSourceHints){f->nb,s->source_edges};f->source_hints=&s->source_hints;
          air_features_set(&f->features,AIR_OPT_FEATURE_SOURCE_HINTS,1);
        }
        s->source_edges[bi]=(AirSourceEdge){out->target,air_block_line(f,bi),invert?1002-source:source};
      }
      if(need_trampoline){
        f->block[bi+1]=(AirBlock){.start=f->nv,.end=f->nv,.exit=AIR_JMP,
          .target=s->blockmap[term_no]};
        air_block_set_line(f,bi+1,(int)s->at.line);
      }
      break;
    }
    case CIR_RETURN:
      out->exit=term_exit;
      if(s->pair){
        out->result=pair_result(s,term_value);
      }else if(term_value&&!empty_abi(c->result)&&
         (s->values[term_value].vec_local||s->values[term_value].is_vec_val)&&
         air_x64_vec_abi_bytes(f->sysv_ret_abi)&&
         s->values[term_value].vec_bytes==c->result.size){
        unsigned sv=get_vec(s,term_value,c->result.size);
        unsigned dst=frame(s,air_x64_result_home_bytes(f->sysv_ret_abi),8);
        put_vec(s,AIR_V128_STORE,c->result.size,dst,sv,0,0);
        out->result=dst;
      }else{
        bool local_record=term_value&&s->regword_local&&regword(s,term_value)->width;
        out->result=local_record?regword_read(s,regword(s,term_value)):
          term_value&&!empty_abi(c->result)?get(s,term_value):rawimm(s,0);
        /* The caller receives the low object bytes in RAX, not the
           address of our temporary. Load exactly the declared width at
           the original return point; never read padding past the object. */
        if(s->scalar_record_result){
          if(!local_record&&(!s->dispatch_raw_call||!s->dispatch_raw_call[term_value]))
            out->result=put(s,AIR_LOAD,AIR_U64,out->result,0,(int)c->result.size,0);
        }else if(f->sysv_ret_abi&&!air_x87_result_slots(f->sysv_ret_abi)){
          /* A fresh register-result home immediately returned by identity
             already contains both ABI lanes. Never use a caller-chosen
             destination, a partial object, or anything across a block. */
          const unsigned last=f->nv-1;
          if(s->fresh_abi_call_plus1==f->nv&&out->start<=last&&
             out->result==s->fresh_abi_home&&f->v[last].op==AIR_CALL&&
             c->result.size==16&&f->sysv_ret_abi<16&&(f->sysv_ret_abi>>2)&&
             f->calls[f->v[last].aux].sysv_ret_abi==f->sysv_ret_abi){
            f->calls[f->v[last].aux].x64_private_return=1;
          }else{
            unsigned dst=frame(s,air_x64_result_home_bytes(f->sysv_ret_abi),8);
            out->result=copy_object(s,c->result,dst,out->result);
          }
        }else if(s->memret){
          if(term_value!=s->return_local&&s->values[term_value].sret_dest!=UINT_MAX)
            out->result=copy_object(s,c->result,return_buffer(s),out->result);
        }else if(term_value&&!empty_abi(c->result)){
          out->result=rv64_abi_extend(s,out->result,c->result);
        }
      }
      break;
    /* Until a proof consumes the source-specific code, all targets retain
       the conservative trap fallback. No AIR/bytecode wire opcode added. */
    case CIR_SOURCE_UNREACHABLE:case CIR_UNREACHABLE:out->exit=AIR_TRAP;break;
    default:fe_error(term->loc,"CIR backend: unterminated block");
    }
    if(s->direct_ssa&&s->direct_ssa->active)cir_direct_ssa_end_block(s->direct_ssa,bi);
    out->end=f->nv;
#if AIR_EXPERIMENTAL_SHARED_CIR_LOOP
    if(loop.ready)loop_pos+=(uint32_t)b->len;
#endif
  }
  if(s->direct_ssa&&s->direct_ssa->active){
    if(!cir_direct_ssa_seal(s,s->direct_ssa))
      fe_error(s->at,"CIR direct SSA sealing failed in %s",c->name);
    s->direct_ssa=NULL;
  }
  free(direct_ssa_plan);
#if AIR_EXPERIMENTAL_SHARED_CIR_LOOP
  if(loop.ready&&air_cir_loop_publish(f,&loop,&loop_bind)&&cir_air_env()->shared_loop_trace)
    fprintf(stderr,"shared-cir-loop: C23 %s stores=2 reads=%u\n",c->name,loop.nread);
#endif
  if(s->shared_cir&&cir_air_env()->shared_cir_trace)
    fprintf(stderr,"shared-apter-cir: C23 %s nodes=%d homes=%u hazards=%u lowered=%u\n",
            c->name,s->shared_cir->n,s->shared_cir->nhomes,
            s->shared_cir->nhazards,s->shared_lowered_count);
}
#include "cir_air_abi_transfer.inc"
#include "cir_air_llvm_module.inc"

static void quoted(FILE *out,const char *sym){
  fputc('"',out);for(const char *p=sym;*p;p++){
    unsigned char c=(unsigned char)*p;if(c<' '||c==127)fe_error((SrcLoc){0},"invalid assembler symbol");
    if(*p=='"'||*p=='\\')fputc('\\',out);
    fputc(*p,out);
  }fputc('"',out);
}
static void byte_run(FILE *out,AirIasStream *stream,const uint8_t *p,size_t n) {
  if(stream){cir_object_bytes(out,stream,p,n);return;}
  static const char hex[]="0123456789abcdef";
  /* GAS rows have at most 16 bytes. Format a whole row before writing so
     emitting raw instructions doesn't call the printf machinery per byte. */
  char line[sizeof "\t.byte "-1 + 16*5]="\t.byte ";
  while(n){
    size_t count=n<16?n:16;
    char *dst=line+(sizeof "\t.byte "-1);
    for(size_t i=0;i<count;i++){
      unsigned byte=p[i];
      *dst++='0';*dst++='x';
      *dst++=hex[byte>>4];*dst++=hex[byte&15];
      *dst++=',';
    }
    dst[-1]='\n';
    size_t len=(size_t)(dst-line);
    if(fwrite(line,1,len,out)!=len)fe_error((SrcLoc){0},"output write failed");
    p+=count;
    n-=count;
  }
}
static int by_site(const void *p,const void *q) {
  const AirReloc *a=p,*b=q;
  if(a->site!=b->site)return (a->site>b->site)-(a->site<b->site);
  /* Zero-byte native labels precede any source bytes at the same offset. */
  if(a->kind==AIR_RELOC_RAW&&b->kind==AIR_RELOC_RAW)return (a->id>b->id)-(a->id<b->id);
  return (b->kind==AIR_RELOC_RAW)-(a->kind==AIR_RELOC_RAW);
}
/* by_site leaves two non-raw relocations at the same site tied. qsort was
 * unstable; the generated sort is stable and keeps their append order, which
 * is the only deterministic tie order available. */
static inline int reloc_less(AirReloc a,AirReloc b){return by_site(&a,&b)<0;}
AIR_DEFINE_SORT(cir_reloc_sort,AirReloc,reloc_less)
static void record_cfi(void *ctx,size_t at,int reg,int offset){
  Fn *s=ctx;
  if(at==SIZE_MAX){s->ncfi=0;return;}
  s->cfi=more(s->cfi,&s->cficap,s->ncfi+1,sizeof *s->cfi);
  s->cfi[s->ncfi++]=(Cfi){at,reg,offset};
}
static void record_debug(void *ctx,size_t at,unsigned id){
  Fn *s=ctx;
  if(at==SIZE_MAX){s->ndebug_rows=0;return;}
  if(s->ndebug_rows&&s->debug_rows[s->ndebug_rows-1].id==id)return;
  s->debug_rows=more(s->debug_rows,&s->debug_row_cap,
                     s->ndebug_rows+1,sizeof *s->debug_rows);
  s->debug_rows[s->ndebug_rows++]=(DebugRow){at,id};
}
static size_t debug_file(DebugFiles *d,const char *path){
  for(size_t j=0;j<d->paths.len;j++)
    if(!strcmp(d->paths.data[j],path))return j+1;
  fe_strpush(&d->paths,path);
  fprintf(d->out,"\t.file %zu \"",d->paths.len);
  for(const unsigned char *p=(const unsigned char *)path;*p;++p){
    if(*p<' '||*p==127)fprintf(d->out,"\\%03o",(unsigned)*p);
    else {
      if(*p=='"'||*p=='\\')fputc('\\',d->out);
      fputc(*p,d->out);
    }
  }
  fputs("\"\n",d->out);
  return d->paths.len;
}
static void emit_debug_loc(DebugFiles *d,SrcLoc at){
  if(!d||!at.path||!at.line)return;
  size_t file=debug_file(d,at.path);
  /* AIR writes encoded instructions as .byte/.long, which GAS does not
     treat as instruction boundaries. An explicit view commits at this PC
     rather than deferring until the next .loc after those raw bytes. */
  fprintf(d->out,"\t.loc %zu %u %u view -0\n",file,at.line,at.column);
}
static void emit_marks_until(FILE *out,const Fn *s,const AirMachineCode *code,size_t stop,
                             size_t *used,unsigned *next,unsigned *debug_next){
  static const char *const regs[]={"rax","rcx","rdx","rbx","rsp","rbp","rsi","rdi",
    "r8","r9","r10","r11","r12","r13","r14","r15"};
  while(*next<s->ncfi||*debug_next<s->ndebug_rows){
    size_t a=*next<s->ncfi?s->cfi[*next].at:SIZE_MAX;
    size_t b=*debug_next<s->ndebug_rows?s->debug_rows[*debug_next].at:SIZE_MAX;
    size_t at=a<b?a:b;
    if(at>stop)break;
    if(a<=b){
      if(at<*used)fe_error(s->at,"unwind state overlaps inline assembly or relocation");
      byte_run(out,s->object,code->bytes+*used,at-*used);*used=at;
      Cfi row=s->cfi[(*next)++];
      if(row.reg==AIR_X64_CFI_REMEMBER)fputs("\t.cfi_remember_state\n",out);
      else if(row.reg==AIR_X64_CFI_UNDEFINED_RETURN)fputs("\t.cfi_undefined 16\n",out);
      else if(row.reg==AIR_X64_CFI_RESTORE_STATE)fputs("\t.cfi_restore_state\n",out);
      else if(row.reg<0)fprintf(out,"\t.cfi_def_cfa %%%s, %d\n",row.reg==-3?"rbp":"rsp",row.reg==-1?8:16);
      else if(row.offset)fprintf(out,"\t.cfi_offset %%%s, %d\n",regs[row.reg],row.offset);
      else fprintf(out,"\t.cfi_restore %%%s\n",regs[row.reg]);
    }else{
      DebugRow row=s->debug_rows[(*debug_next)++];
      if(at<*used||at==code->size)continue;
      byte_run(out,s->object,code->bytes+*used,at-*used);*used=at;
      emit_debug_loc(s->debug,s->debug_locs[row.id-1]);
    }
  }
}
#include "cir_air_ms_entry.inc"

static void function_output(FILE *out,Fn *s,AirMachineCode *code,AirRelocs *relocs,size_t serial) {
  const CirFn *c=s->src;Names *symbols=s->symbols;
  fputc('\n',out);
  if(c->section){
    fputs("\t.section ",out);quoted(out,c->section);
    fprintf(out,",\"ax%s\",@progbits\n",cir_retains_section(s->module,c->section)?"R":"");
  }else if(c->retain||s->function_sections){
    size_t n=strlen(c->name)+7;char *name=fe_alloc(n);
    snprintf(name,n,".text.%s",c->name);
    fputs("\t.section ",out);quoted(out,name);
    fputs(c->retain?",\"axR\",@progbits\n":",\"ax\",@progbits\n",out);
  }
  else if(s->hot_text)
    fputs("\t.section .text.hot,\"ax\",@progbits\n",out);
  else if(s->cold_text)
    fputs("\t.section .text.unlikely,\"ax\",@progbits\n",out);
  else fputs("\t.text\n",out);
  if(s->target==CIR_TARGET_RV64)fputs("\t.option push\n\t.option norelax\n\t.option norvc\n",out);
  fprintf(out,"\t.p2align %u\n",s->fn_align);
  if(c->alignment>1)fprintf(out,"\t.balign %u\n",c->alignment);
  if(s->verbose_asm)fprintf(out,"\t%s AIR native function: %zu bytes, %zu CIR blocks, %zu ELF relocation(s)\n",
                            (s->target==CIR_TARGET_X86_64||s->target==CIR_TARGET_S390X)?"#":"//",
                            code->size,c->len,relocs->count);
  fputs(c->weak?"\t.weak ":c->internal?"\t.local ":"\t.globl ",out);
  quoted(out,c->name);fputc('\n',out);
  cir_emit_symbol_visibility(out,s->module,c->name);
  fputs("\t.type ",out);quoted(out,c->name);fputs(",@function\n",out);quoted(out,c->name);fputs(":\n",out);
  /* The first six integer/pointer parameters use r12-r15,rdi,rsi in
   * both GCC and Clang. Leave stack and return address untouched, and
   * only move parameters declared by this fixed prototype. The native
   * body can now use its usual SysV register allocator. */
  if(c->preserve_none&&s->f.c_preserve_none!=2){
    static const char *move[]={"mov %r12,%rdi","mov %r13,%rsi","mov %r14,%rdx","mov %r15,%rcx"};
    if(c->nparams>4)fputs("\tmov %rdi,%r8\n",out);
    if(c->nparams>5)fputs("\tmov %rsi,%r9\n",out);
    for(size_t n=0;n<c->nparams&&n<4;++n)fprintf(out,"\t%s\n",move[n]);
  }
  if(c->ms_abi){
    emit_ms_entry(out,c,serial,s->f.x64_cfi!=NULL,!s->f.x64_no_sse);
    fputs("\t.size ",out);quoted(out,c->name);fputs(",.-",out);quoted(out,c->name);fputc('\n',out);
    fprintf(out,"\t.p2align %u\n\t.type .Lair_ms_body_%zu,@function\n.Lair_ms_body_%zu:\n",
            s->fn_align,serial,serial);
  }
  if(relocs->count)cir_reloc_sort(relocs->items,relocs->count);
  size_t used=0;unsigned next_cfi=0,next_debug=0;
  emit_debug_loc(s->debug,c->loc);
  if(s->f.x64_cfi)fputs("\t.cfi_startproc\n",out);
  for(size_t k=0;k<relocs->count;k++){
    AirReloc r=relocs->items[k];
    if(r.site<used||r.site>code->size)fe_error((SrcLoc){0},"CIR backend: relocation outside code");
    emit_marks_until(out,s,code,r.site,&used,&next_cfi,&next_debug);
    byte_run(out,s->object,code->bytes+used,r.site-used);
    if(r.kind==AIR_RELOC_RAW){used=r.site+emit_raw_text(out,s,&r,code->bytes,code->size);continue;}
    if(r.kind==AIR_RELOC_S390X_REL||r.kind==AIR_RELOC_S390X_PLT){
      /* 6-byte larl/brasl/jg: 2-byte opcode then a 32-bit signed halfword
         displacement. The relocation is defined against the displacement
         field, so the linker applies S + A - P and halves it. Calls name a
         function target and use the PLT relocation so a preemptible callee
         can be redirected. */
      if(r.id>=symbols->len||code->size-r.site<6)
        fe_error((SrcLoc){0},"CIR backend: invalid s390x relocation");
      const Sym *sym=&symbols->data[r.id];
      byte_run(out,s->object,code->bytes+r.site,2);
      fprintf(out,"\t.reloc ., %s, ",
              r.kind==AIR_RELOC_S390X_PLT?"R_390_PLT32DBL":"R_390_PC32DBL");
      if(sym->cell)fprintf(out,".Lair_cir_slot_%u",r.id);else quoted(out,sym->name);
      /* R_390_PC32DBL is defined against the field address (instruction+2)
         while larl adds 2*halfwords to the instruction address, so the
         standard ELF addend is the AIR addend plus 2. */
      fprintf(out,"%+lld\n",(long long)(r.addend+2));
      uint32_t disp=((uint32_t)code->bytes[r.site+2]<<24)|
                    ((uint32_t)code->bytes[r.site+3]<<16)|
                    ((uint32_t)code->bytes[r.site+4]<<8)|
                    (uint32_t)code->bytes[r.site+5];
      fprintf(out,"\t.long 0x%08x\n",disp);
      used=r.site+6;
      continue;
    }
    if(r.kind==AIR_RELOC_E2K_LITERAL64){
      /* 8-byte E2K literal: LE high word followed by LE low word of the
         target address. No E2K assembler exists in the C23 toolchain, so the
         bytes are emitted with a self-describing relocation annotation that
         an E2K ELF writer can consume. */
      if(r.id>=symbols->len||code->size-r.site<8||(r.site&3))
        fe_error((SrcLoc){0},"CIR backend: invalid e2k literal relocation");
      const Sym *sym=&symbols->data[r.id];
      byte_run(out,s->object,code->bytes+r.site,8);
      fputs("\t# air-reloc E2K_LITERAL64 ",out);
      if(sym->cell)fprintf(out,".Lair_cir_slot_%u",r.id);else quoted(out,sym->name);
      fprintf(out,"%+lld\n",(long long)r.addend);
      used=r.site+8;
      continue;
    }
    if(r.id>=symbols->len||code->size-r.site<4)fe_error((SrcLoc){0},"CIR backend: invalid machine relocation");
    if(r.kind==AIR_RELOC_AARCH64_REL){
      /* Decode the 4-byte placeholder emitted by risc64_layout.h so ELF
         relocations match the exact instruction class (BL, B, or ADR). */
      uint32_t word=(uint32_t)code->bytes[r.site]|((uint32_t)code->bytes[r.site+1]<<8)|
                    ((uint32_t)code->bytes[r.site+2]<<16)|((uint32_t)code->bytes[r.site+3]<<24);
      const char *rk=NULL;
      if(word==0x94000000u)rk="R_AARCH64_CALL26";
      else if(word==0x14000000u)rk="R_AARCH64_JUMP26";
      else if((word&0x9f000000u)==0x10000000u)rk="R_AARCH64_ADR_PREL_LO21";
      else fe_error((SrcLoc){0},"CIR backend: unexpected AArch64 relocation word 0x%08x",word);
      const Sym *sym=&symbols->data[r.id];
      fprintf(out,"\t.reloc ., %s, ",rk);
      if(sym->cell)fprintf(out,".Lair_cir_slot_%u",r.id);else quoted(out,sym->name);
      fprintf(out,"%+lld\n\t.long 0x%08x\n",(long long)r.addend,word);
      used=r.site+4;
      continue;
    }
    if(r.kind==AIR_RELOC_RV64_REL){
      /* Decode the 8-byte placeholder pair emitted by risc64_layout.h:
         auipc ra,0; jalr ra,0(ra) or auipc t1,0; jalr zero,0(t1) -> R_RISCV_CALL_PLT, or
         auipc rd,0; addi rd,rd,0  -> R_RISCV_PCREL_HI20 + R_RISCV_PCREL_LO12_I. */
      if(code->size-r.site<8)fe_error((SrcLoc){0},"CIR backend: truncated RV64 relocation pair");
      uint32_t w0=(uint32_t)code->bytes[r.site]|((uint32_t)code->bytes[r.site+1]<<8)|
                  ((uint32_t)code->bytes[r.site+2]<<16)|((uint32_t)code->bytes[r.site+3]<<24);
      uint32_t w1=(uint32_t)code->bytes[r.site+4]|((uint32_t)code->bytes[r.site+5]<<8)|
                  ((uint32_t)code->bytes[r.site+6]<<16)|((uint32_t)code->bytes[r.site+7]<<24);
      const Sym *sym=&symbols->data[r.id];
      if((w0==0x00000097u&&w1==0x000080e7u)|| /* call: auipc ra; jalr ra */
         (w0==0x00000317u&&w1==0x00030067u)){ /* tail: auipc t1; jalr zero */
        fprintf(out,"\t.reloc ., R_RISCV_CALL_PLT, ");
        if(sym->cell)fprintf(out,".Lair_cir_slot_%u",r.id);else quoted(out,sym->name);
        fprintf(out,"%+lld\n\t.long 0x%08x\n\t.long 0x%08x\n",(long long)r.addend,w0,w1);
      }else if((w0&0x7fu)==0x17u&&(w1&0x707fu)==0x0013u){
        unsigned rd=(w0>>7)&31u;
        if(((w1>>7)&31u)!=rd||((w1>>15)&31u)!=rd)
          fe_error((SrcLoc){0},"CIR backend: mismatched RV64 auipc/addi registers 0x%08x 0x%08x",w0,w1);
        fprintf(out,"1:\n\tauipc x%u, %%pcrel_hi(",rd);
        if(sym->cell)fprintf(out,".Lair_cir_slot_%u",r.id);else quoted(out,sym->name);
        fprintf(out,"%+lld)\n\taddi x%u, x%u, %%pcrel_lo(1b)\n",(long long)r.addend,rd,rd);
      }else{
        fe_error((SrcLoc){0},"CIR backend: unexpected RV64 relocation pair 0x%08x 0x%08x",w0,w1);
      }
      used=r.site+8;
      continue;
    }
    bool abs=r.kind==AIR_RELOC_X64_ABS32||r.kind==AIR_RELOC_X64_ABS32S||r.kind==AIR_RELOC_X64_TPOFF32;
    bool tls=r.kind==AIR_RELOC_X64_TLSGD||r.kind==AIR_RELOC_X64_TPOFF32||r.kind==AIR_RELOC_X64_GOTTPOFF;
    if(!abs&&!tls&&r.kind!=AIR_RELOC_X64_REX_GOTPCRELX&&r.kind!=AIR_RELOC_X64_DATA&&r.kind!=AIR_RELOC_X64_SHORT_ADDR&&r.kind!=AIR_RELOC_X64_SHORT_CALL)
      fe_error((SrcLoc){0},"CIR backend: unsupported relocation %u",r.kind);
    const Sym *sym=&symbols->data[r.id];
    if(tls){
      fputs("\t.type ",out);quoted(out,sym->name);fputs(",@tls_object\n",out);
    }
    AirIasReloc32 rk=r.kind==AIR_RELOC_X64_REX_GOTPCRELX?AIR_IAS_REX_GOTPCRELX:
      r.kind==AIR_RELOC_X64_TLSGD?AIR_IAS_TLSGD:
      r.kind==AIR_RELOC_X64_TPOFF32?AIR_IAS_TPOFF32:
      r.kind==AIR_RELOC_X64_GOTTPOFF?AIR_IAS_GOTTPOFF:
      r.kind==AIR_RELOC_X64_ABS32?AIR_IAS_ABS32:
      r.kind==AIR_RELOC_X64_ABS32S?AIR_IAS_ABS32S:
      r.kind==AIR_RELOC_X64_SHORT_CALL?AIR_IAS_PLT32:AIR_IAS_PC32;
    int64_t addend=(int64_t)((uint64_t)r.addend-(abs?0u:4u));
    char cell[48];const char *name=sym->name;
    if(sym->cell){snprintf(cell,sizeof cell,".Lair_cir_slot_%u",r.id);name=cell;}
    if(s->object){
      if(!air_ias_stream_reloc32(s->object,cir_object_pos(out),rk,name,addend))
        fe_error(s->at,"cannot buffer native object fixup");
    }else{
      static const char *const kind[]={NULL,"R_X86_64_PC32","R_X86_64_PLT32",
          "R_X86_64_32","R_X86_64_32S","R_X86_64_TLSGD",
          "R_X86_64_TPOFF32","R_X86_64_GOTTPOFF","R_X86_64_REX_GOTPCRELX"};
      fprintf(out,"\t.reloc ., %s, ",kind[rk]);
      if(sym->cell)fputs(name,out);else quoted(out,name);
      fprintf(out,"%+lld\n\t.long 0\n",(long long)addend);
    }
    used=r.site+4;
  }
  emit_marks_until(out,s,code,code->size,&used,&next_cfi,&next_debug);
  byte_run(out,s->object,code->bytes+used,code->size-used);
  if(s->f.x64_cfi)fputs("\t.cfi_endproc\n",out);
  if(c->ms_abi)fprintf(out,"\t.size .Lair_ms_body_%zu,.-.Lair_ms_body_%zu\n",serial,serial);
  else{
    fputs("\t.size ",out);quoted(out,c->name);
    fputs(",.-",out);quoted(out,c->name);fputc('\n',out);
  }
  if(s->target==CIR_TARGET_RV64)fputs("\t.option pop\n",out);
}
/* A ready cohort owns the original lowered arrays, never a cloned IR.
 * The only self-referential native pointers admitted here are rebound when
 * transferring the small owning descriptor. */
enum { CIR_READY_WIDTH = 4 };
typedef struct {
  Fn fn;
  AirCrossRequest cross;
  AirCrossSource *sources;
  size_t serial;
  FILE *stream;
  bool simd;
} CirReadyFunction;
typedef struct {
  const uint8_t *eligible;
  uint8_t *valid;
  uint16_t *gpr,*xmm;
  unsigned *recorded;
} CirReadyIpra;
static void cir_dispose_lowered_fn(Fn *s) {
  cir_air_free_lowered_core(&s->f);
  free(s->f.edge_arg_off);free(s->f.edge_args);free(s->f.block_lines);free(s->f.accesses);
  free(s->pair);free(s->debug_locs);free(s->debug_rows);
  free(s->tail_source);free(s->tail_shift);free(s->tail_no_store);
  free(s->cold_blocks);free(s->source_edges);free(s->cfi);free(s->inline_local);
  free(s->dispatch_word);free(s->dispatch_raw_call);free(s->regword_local);
  free(s->vmem);free(s->values);free(s->blockmap);free(s->args);free(s->param_slot);
  free(s->param_abi);free(s->raw_text);free(s->f.asms);
  free(s->shared_air_ids);free(s->shared_map);
}
static void cir_flush_ready(CirReadyFunction *ready,unsigned *count,bool trace,const CirReadyIpra *ipra) {
  unsigned n=*count;
  if(!n)return;
  AirFunction *fns[CIR_READY_WIDTH];
  AirBatchNativeRequest modes[CIR_READY_WIDTH];
  AirMachineCode codes[CIR_READY_WIDTH]={0};
  AirRelocs rels[CIR_READY_WIDTH]={0};
  AirCompileError errs[CIR_READY_WIDTH]={0};
  for(unsigned i=0;i<n;++i){
    fns[i]=&ready[i].fn.f;
    modes[i]=(AirBatchNativeRequest){.cross=ready[i].sources?&ready[i].cross:NULL,.simd=ready[i].simd,.ready_cohort=1};
  }
  int ok=air_compile_batch(AIR_TARGET_X64_SYSV,fns,modes,codes,rels,errs,n);
  if(!ok){
    for(unsigned i=0;i<n;++i)if(!codes[i].bytes){
      Fn *s=&ready[i].fn;SrcLoc l=s->at;if(errs[i].line)l.line=errs[i].line;
      fe_error(l,"CIR to AIR: %s: %s",s->src->name,errs[i].message?errs[i].message:"backend failure");
    }
    fe_error((SrcLoc){0},"CIR to AIR: ready cohort backend failure");
  }
  if(trace)fprintf(stderr,"AIR_READY_BATCH width=%u\n",n);
  for(unsigned i=0;i<n;++i){
    size_t j=ready[i].serial;
    Fn *s=&ready[i].fn;
    if(ipra->eligible&&ipra->eligible[j]&&s->f.x64_clob_valid){
      ipra->valid[j]=1;
      ipra->gpr[j]=s->f.x64_clob_gpr;
      ipra->xmm[j]=s->f.x64_clob_xmm;
      ++*ipra->recorded;
    }
    function_output(ready[i].stream,s,&codes[i],&rels[i],j);
    if(ipra->eligible&&fclose(ready[i].stream))
      fe_error((SrcLoc){0},"cannot finish IPRA function assembly stream");
    air_machine_code_dispose(&codes[i]);air_relocs_dispose(&rels[i]);
    free(ready[i].sources);cir_dispose_lowered_fn(&ready[i].fn);
  }
  *count=0;
}
/* Start with unambiguous direct integer/pointer SysV edges. Do not select
 * jumps from users of alternate calling conventions, floating return homes,
 * frame introspection, or manual/dynamic stack state. The AIR pass also
 * proves no local address escapes and rejects stack arguments and asm. */
/* Prove frame lifetime before backend variable/SSA homes disguise compiler
 * private addresses as cross-block escapes. Reading a scalar local does
 * not export its address. Reject a published frame-derived value or one
 * crossing the mandatory transfer; earlier ordinary calls run while the
 * current frame is still alive and may use out-parameters normally.
 * By-value aggregate call operands name their private copy, not an
 * escaping C pointer. No iteration limit may turn an unknown into safe. */
/* Track sets of private object roots rather than conflating two distinct
 * stack objects with an escaping pointer. In particular copying a struct
 * through a conditional choice of two private temporaries copies their
 * contents, not either temporary's address. */
static bool c23_tail_union(uint64_t *to,const uint64_t *from,size_t nw){
  bool changed=false;for(size_t w=0;w<nw;w++){uint64_t v=to[w]|from[w];changed|=v!=to[w];to[w]=v;}
  return changed;
}
static bool c23_tail_any(const uint64_t *v,size_t nw){
  for(size_t w=0;w<nw;w++)if(v[w])return true;
  return false;
}
static bool c23_tail_cells(uint64_t *cells,const uint64_t *addr,uint64_t *v,size_t nw,bool write){
  bool changed=false;
  for(size_t w=0;w<nw;w++)for(uint64_t bits=addr[w];bits;bits&=bits-1){
    size_t r=w*64u+(unsigned)__builtin_ctzll(bits);
    uint64_t *cell=cells+r*nw;
    changed|=write?c23_tail_union(cell,v,nw):c23_tail_union(v,cell,nw);
  }
  return changed;
}
static void c23_require_tail_frame(const CirFn *src){
  size_t nloc=0;
  for(size_t b=0;b<src->len;b++)for(size_t n=0;n<src->blocks[b].len;n++){
    const CirInst *i=&src->blocks[b].inst[n];
    if(cir_returns_twice(i)||i->op==CIR_GNU_SETJMP||i->op==CIR_STACK_SAVE||
       i->op==CIR_ALLOCA||i->op==CIR_VLA_ALLOC||i->op==CIR_FRAME_ADDRESS||i->op==CIR_RETURN_ADDRESS)
      fe_error(i->loc,"musttail cannot discard dynamic or inspected frame state");
    nloc+=i->op==CIR_LOCAL;
  }
  if(!nloc)return;
  size_t nw=(nloc+63)/64;
  if((size_t)src->next_id+nloc+1>(16u<<20)/sizeof(uint64_t)/nw)
    fe_error(src->loc,"musttail frame proof exceeds its working-set limit");
  uint64_t *value=fe_alloc(((size_t)src->next_id+nloc+1)*nw*sizeof *value);
  uint64_t *cells=value+(size_t)src->next_id*nw,*tmp=cells+nloc*nw;
  nloc=0;
  for(size_t b=0;b<src->len;b++)for(size_t n=0;n<src->blocks[b].len;n++){
    const CirInst *i=&src->blocks[b].inst[n];
    if(i->op==CIR_LOCAL){value[(size_t)i->id*nw+nloc/64]|=UINT64_C(1)<<(nloc%64);++nloc;}
  }
  bool changed;unsigned passes=0;
  do{
    changed=false;
    if(++passes>512)fe_error(src->loc,"musttail frame proof did not converge within its budget");
    for(size_t b=0;b<src->len;b++)for(size_t n=0;n<src->blocks[b].len;n++){
      const CirInst *i=&src->blocks[b].inst[n];
      uint64_t *a=value+(size_t)i->a*nw,*bv=value+(size_t)i->b*nw,*out=value+(size_t)i->id*nw;
      switch(i->op){
      case CIR_STORE:changed|=c23_tail_cells(cells,a,bv,nw,true);break;
      case CIR_COPY:memset(tmp,0,nw*sizeof *tmp);c23_tail_cells(cells,bv,tmp,nw,false);
        changed|=c23_tail_cells(cells,a,tmp,nw,true);break;
      case CIR_LOAD:changed|=c23_tail_cells(cells,a,out,nw,false);break;
      case CIR_LOCAL:case CIR_CALL:case CIR_PARAM:case CIR_SYMBOL:case CIR_TLS_ADDR:case CIR_LABEL_ADDR:
      case CIR_CONST:case CIR_FCONST:case CIR_EQ:case CIR_NE:case CIR_LT:case CIR_LE:
      case CIR_GT:case CIR_GE:break;
      default:if(i->id){changed|=c23_tail_union(out,a,nw);changed|=c23_tail_union(out,bv,nw);}break;
      }
    }
  }while(changed);
  for(size_t b=0;b<src->len;b++)for(size_t n=0;n<src->blocks[b].len;n++){
    const CirInst *i=&src->blocks[b].inst[n];
    uint64_t *a=value+(size_t)i->a*nw,*bv=value+(size_t)i->b*nw;
    if((i->op==CIR_STORE||i->op==CIR_COPY)&&!c23_tail_any(a,nw)){
      if(i->op==CIR_COPY){memset(tmp,0,nw*sizeof *tmp);c23_tail_cells(cells,bv,tmp,nw,false);bv=tmp;}
      if(c23_tail_any(bv,nw))fe_error(i->loc,"musttail cannot discard a frame whose address escapes private storage");
    }
    if(i->op==CIR_CALL&&(i->call_flags&CIR_CALL_MUSTTAIL)){
      const CirId *args=cir_args(i);
      if(c23_tail_any(a,nw))fe_error(i->loc,"musttail cannot use a frame-derived call target");
      for(size_t j=0;j<cir_nargs(i);j++)if(c23_tail_any(value+(size_t)args[j]*nw,nw))
        fe_error(i->loc,"musttail cannot pass a local address to its tail callee");
    }
  }
  free(value);
}
static void c23_require_tail_calls(Fn *s){
  AirFunction *f=&s->f;
  bool checked=false;
  for(unsigned k=0;k<f->nb;++k){
    AirBlock *b=&f->block[k];
    for(unsigned j=b->start;j<b->end;++j){
      AirValue *v=&f->v[j];
      if(v->op!=AIR_CALL||!f->calls[v->aux].musttail)continue;
      if(!checked){
        if(f->has_setjmp||f->npins||f->nasms||s->src->has_alloca||f->x64_realign_rsp||f->is_vararg||f->sysv_ret_abi)
          fe_error(s->src->loc,"musttail cannot discard an escaping or unsupported frame in '%s'",s->src->name);
        c23_require_tail_frame(s->src);
        checked=true;
      }
      /* Internal scalar returns can normalize the very same call's result.
       * Removing that extension is ABI-correct because prototypes match. */
      unsigned r=b->result;
      if(b->exit!=AIR_RET||r>=f->nv)fe_error(s->src->loc,"musttail did not reach return");
      while(r>j&&(f->v[r].op==AIR_COPY||f->v[r].op==AIR_ZEXT||f->v[r].op==AIR_SEXT))
        r=f->v[r].a;
      bool void_zero=s->src->result.kind==CIR_VOID&&f->v[r].op==AIR_IMM&&!f->v[r].imm;
      if(r!=j&&!void_zero)fe_error(s->src->loc,"musttail would require work after the call");
      for(unsigned n=j+1;n<b->end;++n){
        AirOp op=f->v[n].op;
        if(op!=AIR_NOP&&op!=AIR_COPY&&op!=AIR_SEXT&&op!=AIR_ZEXT&&!(void_zero&&n==r))
          fe_error(s->src->loc,"musttail would require post-call instructions");
        f->v[n].op=AIR_NOP;
      }
      b->result=j;f->calls[v->aux].is_sibling_tail=1;
    }
  }
}
static void c23_sibling_calls(Fn *s){
  AirFunction *f=&s->f;
  const bool risc=s->target==CIR_TARGET_AARCH64||s->target==CIR_TARGET_RV64;
  /* Start with one full integer register or pointer on these two ABIs.
     Do not peel narrow returns: in particular, RV64's ABI extends even
     unsigned 32-bit results differently from internal C expressions. */
  if(risc){
    CirType t=s->src->result;
    if((t.kind!=CIR_PTR&&(t.kind!=CIR_INT||t.bits!=64))||s->src->nparams>8)return;
    for(size_t j=0;j<s->src->nparams;++j)
      if(s->src->params[j].kind!=CIR_PTR&&s->src->params[j].kind!=CIR_INT)return;
  }
  if(f->ret_f64||(f->extra_frame&&(f->extra_frame!=8||s->has_frame_address))||f->x64_realign_rsp)return;
  for(size_t j=0;j<s->src->len;++j)
    for(size_t k=0;k<s->src->blocks[j].len;++k)
      if(cir_returns_twice(&s->src->blocks[j].inst[k]))return;
  for(unsigned j=0;j<f->ncalls;++j){
    const AirCall *c=&f->calls[j];
    if(c->is_vararg||c->ret_f64||c->x64_ms_abi||c->x64_tls_gd||
       (risc&&(!c->is_short||c->is_short!=2||c->nargs>8)))return;
  }
  for(unsigned j=0;j<f->ncall_args;++j)if(f->call_args[j].is_f64)return;
  for(unsigned j=0;j<f->nv;++j){
    AirOp op=f->v[j].op;
    if(op==AIR_STACK_SAVE||op==AIR_STACK_RESTORE||op==AIR_STACK_ALLOC||
       op==AIR_PIN_GET||op==AIR_PIN_SET)return;
  }
  /* CIR integer results are normally extended for internal users. A tail
     jump preserves the external ABI when the same narrow type is returned
     directly: the caller only observes the declared low bits. Try peeling
     just the call's own extension; restore it on every unmarked edge. */
  unsigned *original=fe_alloc(f->nb*sizeof(*original));
  uint8_t *orig_exit=fe_alloc(f->nb);
  unsigned *orig_target=fe_alloc(f->nb*sizeof(*orig_target));
  CirType rt=s->src->result;
  if(rt.kind==CIR_VOID){
    for(size_t j=0;j<s->src->len;++j){
      const CirBlock *b=&s->src->blocks[j];
      if(b->len<2)continue;
      const CirInst *term=&b->inst[b->len-1],*call=&b->inst[b->len-2];
      if(call->op!=CIR_CALL||
         (call->type.kind!=CIR_VOID&&call->type.kind!=CIR_INT&&call->type.kind!=CIR_PTR))continue;
      unsigned bi=s->blockmap[j+1];
      if(bi>=f->nb)continue;
      if(term->op==CIR_RETURN&&!term->a){
        if(f->block[bi].exit!=AIR_RET)continue;
        unsigned r=f->block[bi].result;
        if(r>=f->nv||f->v[r].op!=AIR_IMM||f->v[r].imm)continue;
        unsigned cid=UINT32_MAX;
        for(unsigned vi=f->block[bi].end;vi-- > f->block[bi].start;){
          if(f->v[vi].op==AIR_CALL){cid=vi;break;}
          if(f->v[vi].op!=AIR_NOP&&f->v[vi].op!=AIR_IMM)break;
        }
        if(cid==UINT32_MAX)continue;
        original[bi]=r;f->block[bi].result=cid;
      }else if(term->op==CIR_JUMP&&term->yes>=1&&term->yes<=s->src->len){
        const CirBlock *tb=&s->src->blocks[term->yes-1];
        if(tb->len!=1||tb->inst[0].op!=CIR_RETURN||tb->inst[0].a)continue;
        if(f->block[bi].exit!=AIR_JMP&&f->block[bi].exit!=AIR_NEXT)continue;
        unsigned tbi=f->block[bi].exit==AIR_JMP?f->block[bi].target:bi+1u;
        if(tbi>=f->nb||f->block[tbi].exit!=AIR_RET)continue;
        unsigned tr=f->block[tbi].result;
        if(tr>=f->nv||f->v[tr].op!=AIR_IMM||f->v[tr].imm)continue;
        bool pure_ret=true;
        for(unsigned vi=f->block[tbi].start;vi<f->block[tbi].end;vi++)
          if(f->v[vi].op!=AIR_NOP&&f->v[vi].op!=AIR_IMM){pure_ret=false;break;}
        if(!pure_ret)continue;
        unsigned cid=UINT32_MAX;
        for(unsigned vi=f->block[bi].end;vi-- > f->block[bi].start;){
          if(f->v[vi].op==AIR_CALL){cid=vi;break;}
          if(f->v[vi].op!=AIR_NOP&&f->v[vi].op!=AIR_IMM)break;
        }
        if(cid==UINT32_MAX)continue;
        orig_exit[bi]=(uint8_t)(f->block[bi].exit+1u);
        orig_target[bi]=f->block[bi].target;
        original[bi]=f->block[bi].result;
        f->block[bi].exit=AIR_RET;
        f->block[bi].result=cid;
      }
    }
  }else if(rt.kind==CIR_INT&&!(rt.flags&CIR_BOOL)&&(rt.bits==8||rt.bits==16||rt.bits==32)){
    for(size_t j=0;j<s->src->len;++j){
      const CirBlock *b=&s->src->blocks[j];
      if(b->len<2)continue;
      const CirInst *term=&b->inst[b->len-1],*call=&b->inst[b->len-2];
      if(term->op!=CIR_RETURN||call->op!=CIR_CALL||term->a!=call->id||
         call->type.kind!=rt.kind||call->type.bits!=rt.bits||call->type.flags!=rt.flags)continue;
      unsigned bi=s->blockmap[j+1];
      unsigned v=f->block[bi].result;
      const AirValue *e=&f->v[v];
      if(e->op!=(uns(rt)?AIR_ZEXT:AIR_SEXT)||f->v[e->a].op!=AIR_CALL)continue;
      original[bi]=v;f->block[bi].result=e->a;
    }
  }
  air_mark_sibling_tail_calls(f);
  for(unsigned j=0;j<f->nb;++j){
    if(orig_exit[j]){
      unsigned cid=f->block[j].result;
      if(cid>=f->nv||f->v[cid].op!=AIR_CALL||!f->calls[f->v[cid].aux].is_sibling_tail){
        f->block[j].exit=(AirExit)(orig_exit[j]-1u);
        f->block[j].target=orig_target[j];
        f->block[j].result=original[j];
      }
    }else if(original[j]&&f->v[original[j]].op!=AIR_NOP){
      f->block[j].result=original[j];
    }
  }
  free(orig_exit);free(orig_target);free(original);
}
/* These machine passes operate on compiler-owned virtual slots,
   never C storage. Keep the first use independent of opaque control paths
   and of debug/unwind emission until their individual oracles exist. */
#include "cir_air_regleaf.inc"
/* -fno-omit-frame-pointer reserves an otherwise unused eight-byte frame
 * minimum. It does NOT make a local's address observable, and source
 * line tables do not describe an address for an optimized-out local.
 * Reuse the normal whole-use, full-width and must-definition checks on
 * ordinary direct native C functions, without enabling CFG transforms. */
/* The dispatch and scalar-carrier proofs use the ordinary SysV register
 * bank. Keep mandatory tail handlers and cross-convention call edges on
 * their separately validated lowering, even if a global feature is enabled. */
static bool c23_dispatch_ordinary_abi(const CirFn *f){
  if(f->preserve_none||f->has_musttail)return false;
  for(size_t b=0;b<f->len;b++)for(size_t k=0;k<f->blocks[b].len;k++){
    const CirInst *i=f->blocks[b].inst+k;
    if(i->op==CIR_CALL&&(i->call_flags&(CIR_CALL_PRESERVE_NONE|CIR_CALL_MUSTTAIL)))return false;
  }
  return true;
}
static bool c23_direct_scalar_shape(const CirFn *f,const CirOptions *o){
  if(!f->len||f->len>1024||f->next_id>16384||f->variadic||f->gnu_setjmp||f->has_alloca||
     f->ms_abi||f->preserve_none||f->has_musttail||f->noipa||o->async_unwind||o->schedule==CIR_SCHEDULE_FAST||
     o->code_model==CIR_ABSOLUTE_KERNEL||f->nparams>12||
     (byref(f->result)&&!regleaf_record(f->result)))return false;
  /* These objects keep their normal ABI and normal addressable homes.
     Only independent scalar CIR_LOCALs that pass the existing full-use
     proof are promoted. Decline stack-passed aggregate parameters. */
  AbiBank bank={0};
  for(size_t p=0;p<f->nparams;p++){
    CirType t=f->params[p];unsigned abi=alloc_regabi(&bank,t);
    if(byref(t)&&(!regleaf_record(t)||abi!=AIR_ABI_INTEGER))return false;
  }
  size_t ops=0;bool private=false;
  for(size_t b=0;b<f->len;b++){
    const CirBlock *bb=&f->blocks[b];if(!bb->len||bb->len>16384-ops)return false;ops+=bb->len;
    for(size_t j=0;j<bb->len;j++){
      const CirInst *i=bb->inst+j;
      if(cir_opaque_memory_barrier(i)||cir_returns_twice(i)||
         (i->type.flags&(CIR_VOLATILE|CIR_SEG_MASK))||
         ((i->type.flags&CIR_ATOMIC)&&i->op!=CIR_ATOMIC_OP))return false;
      switch(i->op){
      case CIR_LOCAL:
        if(i->hi<=8)private|=!b&&i->imm<=8&&!(i->subop&CIR_LOCAL_ADDR_TAKEN);
        break;
      case CIR_CALL:
        if(cir_ms_abi(i)||(i->call_flags&(CIR_CALL_NO_PROTOTYPE|CIR_CALL_PRESERVE_NONE|CIR_CALL_MUSTTAIL))||
           (!i->sym&&!i->a))return false;
        break;
      case CIR_FRAME_ADDRESS:case CIR_RETURN_ADDRESS:case CIR_GNU_SETJMP:case CIR_GNU_LONGJMP:
      case CIR_LABEL_MARK:case CIR_LABEL_ADDR:case CIR_INDIRECT_JUMP:
      case CIR_STACK_SAVE:case CIR_STACK_RESTORE:case CIR_VLA_ALLOC:case CIR_ALLOCA:
      case CIR_VA_START:case CIR_VA_ARG:case CIR_VA_COPY:case CIR_VA_END:return false;
      case CIR_SWITCH:
        if(f->len>=64&&i->dispatch&&i->dispatch->count>=32)return false;
        break;
      case CIR_TLS_ADDR:break;
      case CIR_ATOMIC_OP:
        if(i->imm!=C_ATOMIC_LOAD)return false;
        break;
      default:break;
      }
    }
  }
  return private;
}
static bool c23_passes_safe(const CirFn *f,const CirOptions *o,bool scoped,
                             bool virtual_only){
  if(o->code_model==CIR_ABSOLUTE_KERNEL||o->debug_input||o->async_unwind||
     f->variadic||f->has_alloca||f->noipa)return false;
  bool scoped_only=scoped&&!virtual_only;
  for(size_t j=0;j<f->len;j++)for(size_t k=0;k<f->blocks[j].len;k++){
    const CirInst *i=&f->blocks[j].inst[k];
    if(cir_returns_twice(i)||(!scoped_only&&(i->type.flags&CIR_ATOMIC)))return false;
    if(i->type.flags&CIR_VOLATILE){
      if(!scoped&&!virtual_only)return false;
      /* C assignment may leave the lvalue qualifier on its scalar RHS
         conversion. That cast reads/writes no C object itself. */
      bool access=i->op==CIR_LOAD||i->op==CIR_STORE;
      if(!access&&i->op!=CIR_CAST)return false;
      if(virtual_only||!access){
        unsigned w=i->type.size;
        if((i->type.flags&CIR_SEG_MASK)||i->type.kind==CIR_AGG||
           (w!=1&&w!=2&&w!=4&&w!=8))return false;
      }
    }
    if(scoped&&virtual_only&&i->op==CIR_TLS_ADDR&&!o->tls_exec_mode)return false;
    switch(i->op){
    case CIR_ATOMIC_OP:
      if(!scoped_only)return false;
      break;
    case CIR_FRAME_ADDRESS:
      if(cir_frame_address_escapes(f))return false;
      break;
    case CIR_ASM:case CIR_X64_PAUSE:case CIR_RETURN_ADDRESS:
    case CIR_GNU_SETJMP:case CIR_GNU_LONGJMP:
    case CIR_STACK_SAVE:case CIR_STACK_RESTORE:case CIR_VLA_ALLOC:case CIR_ALLOCA:
    case CIR_VA_START:case CIR_VA_ARG:case CIR_VA_COPY:case CIR_VA_END:
      return false;
    case CIR_LABEL_MARK:case CIR_LABEL_ADDR:case CIR_INDIRECT_JUMP:
      /* The scoped planner models computed-goto targets as an intersection
         over every indirect source; other passes still decline. */
      if(!scoped&&!(virtual_only&&o->indirect_ssa))return false;
      break;
    default:break;
    }
  }
  return true;
}
/* Debug line tables and a forced frame chain do not expose independent
 * local objects. The direct scalar ABI admission deliberately rejects
 * many mixed-call functions (e.g. ordinary varargs errors). For private
 * storage only, reuse the existing scoped proof; never enable its ABI
 * carrier or raw-result transforms here. */
static bool c23_private_debug_shape(const CirFn *f,const CirOptions *o,bool profitable){
  if(!f->len||f->len>128||f->next_id>2048||f->ms_abi||f->has_musttail||
     f->preserve_none||f->gnu_setjmp||f->nparams>16||o->schedule==CIR_SCHEDULE_FAST)return false;
  CirOptions local=*o;local.debug_input=false;
  if(!c23_passes_safe(f,&local,true,false))return false;
  size_t ops=0;
  bool private=false;
  /* A cheap profitability witness, not a legality check. Prefer call-bearing
   * functions whose private scalar homes are read in multiple blocks. The
   * existing scoped planner still proves every actual promotion. */
  /* Zero means not eligible, 255 marks an eligible unread home, 254 marks
   * a home read in multiple blocks; other values are the first block+1. */
  uint8_t reads[2048];
  if(profitable)memset(reads,0,f->next_id);
  unsigned calls=0,cross_homes=0;
  for(size_t b=0;b<f->len;b++){
    const CirBlock *bb=&f->blocks[b];if(!bb->len||bb->len>4096-ops)return false;
    ops+=bb->len;
    for(size_t j=0;j<bb->len;j++){
      const CirInst *i=bb->inst+j;
      if(i->op==CIR_LABEL_MARK||i->op==CIR_LABEL_ADDR||i->op==CIR_INDIRECT_JUMP||
         (i->op==CIR_CALL&&(cir_ms_abi(i)||(i->call_flags&(CIR_CALL_NO_PROTOTYPE|CIR_CALL_PRESERVE_NONE|CIR_CALL_MUSTTAIL)))))return false;
      bool cell=!b&&i->op==CIR_LOCAL&&i->hi<=8&&(i->imm==1||i->imm==2||i->imm==4||i->imm==8)&&
                !(i->subop&CIR_LOCAL_ADDR_TAKEN);
      private|=cell;
      if(profitable){
        if(cell&&i->id<f->next_id)reads[i->id]=UINT8_MAX;
        else if(i->op==CIR_CALL)calls++;
        else if(i->op==CIR_LOAD&&i->a<f->next_id&&reads[i->a]&&reads[i->a]!=UINT8_MAX-1){
          if(reads[i->a]==UINT8_MAX)reads[i->a]=(uint8_t)(b+1u);
          else if(reads[i->a]!=b+1u){reads[i->a]=UINT8_MAX-1;cross_homes++;}
        }
      }
    }
  }
  if(profitable&&cir_air_env()->priv_dbg_trace)
    fprintf(stderr,"private debug profit %s: calls=%u cross_homes=%u admit=%d\n",f->name,calls,cross_homes,private&&calls>=2&&cross_homes>=2);
  return private&&(!profitable||(calls>=2&&cross_homes>=2));
}

static bool c23_cross_safe(const CirFn *f,const CirOptions *o){
  if(o->code_model==CIR_ABSOLUTE_KERNEL||f->noipa)return false;
  for(size_t j=0;j<f->len;j++)for(size_t k=0;k<f->blocks[j].len;k++){
    const CirInst *i=&f->blocks[j].inst[k];
    if(i->type.flags&CIR_VOLATILE)return false;
    switch(i->op){
    case CIR_FRAME_ADDRESS:case CIR_RETURN_ADDRESS:
    case CIR_GNU_SETJMP:case CIR_GNU_LONGJMP:
    case CIR_LABEL_MARK:case CIR_LABEL_ADDR:case CIR_INDIRECT_JUMP:
      return false;
    default:break;
    }
  }
  return true;
}
/* Keep the builtin an opaque, ordinary call so neither code stores nor
   following execution can move across it. COMDAT gives all translation
   units one callable implementation, including address-taken uses. */
static bool clear_cache_symbol(const char *s){return s&&!strcmp(s,CIR_X64_CLEAR_CACHE);}
static bool uses_clear_cache(const CirModule *m){
  for(size_t j=0;j<m->ndata;j++)
    for(size_t n=0;n<m->data[j].nrelocs;n++)
      if(clear_cache_symbol(m->data[j].relocs[n].symbol))return true;
  for(size_t j=0;j<m->len;j++)
    for(size_t b=0;b<m->fns[j]->len;b++)
      for(size_t n=0;n<m->fns[j]->blocks[b].len;n++)
        if(clear_cache_symbol(cir_symbol(&m->fns[j]->blocks[b].inst[n])))return true;
  return false;
}
static void emit_clear_cache(FILE *out){
  fputs("\t.pushsection .text." CIR_X64_CLEAR_CACHE
        ",\"axG\",@progbits," CIR_X64_CLEAR_CACHE ",comdat\n"
        "\t.weak " CIR_X64_CLEAR_CACHE "\n"
        "\t.hidden " CIR_X64_CLEAR_CACHE "\n"
        "\t.type " CIR_X64_CLEAR_CACHE ",@function\n"
        "\t.p2align 4\n"
        CIR_X64_CLEAR_CACHE ":\n",out);
  /* Keep the coalesced helper and its unwind description identical in all TUs. */
  fputs("\t.cfi_startproc\n",out);
  fputs("\tpushq %rbx\n",out);
  fputs("\t.cfi_adjust_cfa_offset 8\n\t.cfi_offset %rbx,-16\n",out);
  /* x86 instruction/data coherence does not require per-line eviction.
     CPUID serializes this core after the stores (Intel SDM 10.1.3). */
  fputs("\txorl %eax,%eax\n\txorl %ecx,%ecx\n\tcpuid\n\tpopq %rbx\n",out);
  fputs("\t.cfi_restore %rbx\n\t.cfi_adjust_cfa_offset -8\n",out);
  fputs("\tret\n",out);
  fputs("\t.cfi_endproc\n",out);
  fputs("\t.size " CIR_X64_CLEAR_CACHE ",.-" CIR_X64_CLEAR_CACHE "\n"
        "\t.popsection\n",out);
}

/* Static data layout for the Wasm64 output path: one contiguous image in
 * linear memory, with intra-image pointer relocations patched. */
typedef struct {
  const CirModule *m;
  Names *names;
  uint64_t base;
  uint64_t *offset;
  uint8_t *image;
  size_t image_size;
  uint64_t end;
  int table; /* a data relocation holds a function address */
} WasmDataLayout;

/* One lowered Wasm function kept until every TU signature is known. */
typedef struct {
  AirFunction f;
  const char *name;
  SrcLoc at;
  int table;
  int internal; /* C internal linkage: not exported */
  int memory32;
} RetainedWasmFn;

/* Per-call signature resolution for the Wasm output path. */
typedef struct {
  Names *names;
  const RetainedWasmFn *fns;
  unsigned nfns;
  AirType params[16];
} WasmSigCtx;

static AirType wasm_ret_type(const AirFunction *f){
  for(unsigned k=0;k<f->nb;k++)
    if(f->block[k].exit==AIR_RET)return f->v[f->block[k].result].type;
  return f->ret_f64?AIR_F64:AIR_I64;
}

static const RetainedWasmFn *wasm_find_retained(const RetainedWasmFn *fns,
                                                unsigned n,const char *name){
  for(unsigned i=0;i<n;i++)if(!strcmp(fns[i].name,name))return &fns[i];
  return NULL;
}

/* Resolve one call site: the AIR call argument words already encode the ABI
 * expansion, so the wasm signature is (arg words) -> result type. A direct
 * call must exactly match the callee's lowered signature; that equality is
 * the per-type ABI-home proof. */
static int wasm_call_signature(void *ctx,const AirFunction *f,unsigned vid,
                               const AirCall *call,AirWasmCallSig *out){
  WasmSigCtx *c=(WasmSigCtx *)ctx;
  if(call->nargs>16)return 0;
  for(unsigned j=0;j<call->nargs;j++){
    const AirCallArg *arg=&f->call_args[call->arg_start+j];
    if(arg->is_f64>1)return 0; /* 128-bit lane argument: unsupported */
    c->params[j]=arg->is_f64?AIR_F64:AIR_I64;
  }
  AirType ret=f->v[vid].type;
  const AirValue *callee=f->v[vid].a<f->nv?&f->v[f->v[vid].a]:NULL;
  if(callee&&callee->op==AIR_IMM&&callee->imm>=(uint64_t)AIR_WASM_GUEST_ADDR_BASE){
    unsigned tsid=(unsigned)(callee->imm-AIR_WASM_GUEST_ADDR_BASE);
    const char *tname=tsid<c->names->len?c->names->data[tsid].name:"?";
    const RetainedWasmFn *t=wasm_find_retained(c->fns,c->nfns,tname);
    if(t){
      if(t->f.argc!=call->nargs)
        fe_error((SrcLoc){0},"C23 to Wasm: call to %s passes %u words, callee takes %u",
                 tname,call->nargs,t->f.argc);
      for(unsigned j=0;j<call->nargs;j++){
        AirType want=(t->f.param_f64&&t->f.param_f64[j])?AIR_F64:AIR_I64;
        if(c->params[j]!=want)
          fe_error((SrcLoc){0},"C23 to Wasm: argument %u of call to %s is %s, callee expects %s",
                   j,tname,c->params[j]==AIR_F64?"f64":"i64",want==AIR_F64?"f64":"i64");
      }
      AirType trem=wasm_ret_type(&t->f);
      if(ret!=trem)
        fe_error((SrcLoc){0},"C23 to Wasm: call to %s returns a different type than its signature",
                 tname);
      ret=trem;
    }
  }
  out->nparams=call->nargs;
  out->params=c->params;
  out->ret=ret;
  return 1;
}

/* Wasm valtype class: mirrors the AIR Wasm emitter (all integers are i64). */
static unsigned wasm_type_key(AirType t){
  return t==AIR_F32?1u:t==AIR_F64?2u:3u;
}

/* Index of a signature in the module type list, or UINT_MAX. */
static unsigned wasm_type_find(const AirWasmCallSig *list,unsigned n,
                               const AirWasmCallSig *sig){
  for(unsigned i=0;i<n;i++){
    if(list[i].nparams!=sig->nparams||
       wasm_type_key(list[i].ret)!=wasm_type_key(sig->ret))continue;
    int same=1;
    for(unsigned j=0;j<sig->nparams;j++)
      if(wasm_type_key(list[i].params[j])!=wasm_type_key(sig->params[j])){same=0;break;}
    if(same)return i;
  }
  return UINT_MAX;
}

/* Append a signature to the module type list (deduped by wasm type). */
static unsigned wasm_type_add(AirWasmCallSig **list,unsigned *n,unsigned *cap,
                              const AirWasmCallSig *sig){
  for(unsigned i=0;i<*n;i++){
    if((*list)[i].nparams!=sig->nparams||
       wasm_type_key((*list)[i].ret)!=wasm_type_key(sig->ret))continue;
    int same=1;
    for(unsigned j=0;j<sig->nparams;j++)
      if(wasm_type_key((*list)[i].params[j])!=wasm_type_key(sig->params[j])){same=0;break;}
    if(same)return i;
  }
  if(*n>=*cap){
    *cap=*cap?*cap*2:16;
    *list=realloc(*list,(size_t)*cap*sizeof **list);
    if(!*list)fe_error((SrcLoc){0},"C23 to Wasm: out of memory for module types");
  }
  AirType *params=sig->nparams?malloc(sig->nparams*sizeof *params):NULL;
  if(sig->nparams&&!params)fe_error((SrcLoc){0},"C23 to Wasm: out of memory for module types");
  for(unsigned j=0;j<sig->nparams;j++)params[j]=sig->params[j];
  (*list)[*n]=(AirWasmCallSig){sig->nparams,params,sig->ret};
  return (*n)++;
}

static uint64_t wasm_align_up(uint64_t v,uint64_t a){return a>1?((v+a-1)/a)*a:v;}

static const CirData *wasm_find_data(const CirModule *m,const char *name){
  for(size_t j=0;j<m->ndata;j++)if(!strcmp(m->data[j].name,name))return &m->data[j];
  return NULL;
}

static uint64_t wasm_data_addr(const WasmDataLayout *wd,const char *name){
  const CirData *d=wasm_find_data(wd->m,name);
  if(d) return wd->offset[(size_t)(d-wd->m->data)];
  for(size_t j=0;j<wd->m->len;j++)
    if(!strcmp(wd->m->fns[j]->name,name))
      return (uint64_t)AIR_WASM_TABLE_BASE+(uint64_t)symbol(wd->names,name,false);
  fe_error((SrcLoc){0},"Wasm emission: static data references undefined symbol '%s'",name);
}

static void wasm_data_build(WasmDataLayout *wd,Names *names,const CirModule *m,uint64_t base){
  memset(wd,0,sizeof *wd);
  wd->m=m;wd->names=names;wd->base=base;
  wd->offset=m->ndata?fe_alloc(m->ndata*sizeof *wd->offset):NULL;
  uint64_t cursor=base;
  for(size_t j=0;j<m->ndata;j++){
    const CirData *d=&m->data[j];
    if(d->tls)fe_error((SrcLoc){0},"Wasm emission does not support thread-local data '%s'",d->name);
    cursor=wasm_align_up(cursor,d->align?d->align:1);
    wd->offset[j]=cursor;
    cursor+=d->size;
  }
  wd->end=cursor;
  wd->image_size=(size_t)(cursor-base);
  wd->image=wd->image_size?calloc(1,wd->image_size):NULL;
  if(wd->image_size&&!wd->image)fe_error((SrcLoc){0},"Wasm emission: out of memory for static data");
  for(size_t j=0;j<m->ndata;j++){
    const CirData *d=&m->data[j];
    if(d->bytes&&d->size)memcpy(wd->image+wd->offset[j]-base,d->bytes,d->size);
  }
  for(size_t j=0;j<m->ndata;j++){
    const CirData *d=&m->data[j];
    size_t delta=(size_t)(wd->offset[j]-base);
    for(size_t k=0;k<d->nrelocs;k++){
      const CirReloc *r=&d->relocs[k];
      if(delta+r->offset+r->width>wd->image_size)
        fe_error((SrcLoc){0},"Wasm emission: data relocation outside '%s'",d->name);
      for(size_t q=0;q<wd->m->len;q++)
        if(!strcmp(wd->m->fns[q]->name,r->symbol))wd->table=1;
      uint64_t value=wasm_data_addr(wd,r->symbol)+(uint64_t)r->addend;
      if(r->subtract)value-=wasm_data_addr(wd,r->subtract);
      uint8_t *at=wd->image+delta+r->offset;
      for(unsigned q=0;q<r->width;q++)at[q]=(uint8_t)(value>>(8*q));
    }
  }
}

/* Overwrite the fixed 10-byte i64.const LEB placeholder at site. */
static void wasm_patch_i64_const(uint8_t *code,size_t size,size_t site,
                                 uint64_t value,const char *fn){
  if(site<1||site+10>size||code[site-1]!=0x42)
    fe_error((SrcLoc){0},"C23 to Wasm: %s: malformed i64.const relocation",fn);
  int64_t v=(int64_t)value;
  for(int i=0;i<10;i++){
    unsigned b=(unsigned)(v&0x7f);v>>=7;
    code[site+(size_t)i]=(uint8_t)(i<9?(b|0x80):b);
  }
}

/* Compile one retained AirFunction into the Wasm module. */
static void wasm_emit_body(RetainedWasmFn *u,AirWasmModule *wm,WasmDataLayout *wd,
                           Names *names,int wasi,int object,WasmSigCtx *ctx,
                           const AirWasmCallSig *types,unsigned ntypes,
                           unsigned nimports,const unsigned *import_of_sym){
  AirFunction *f=&u->f;
  AirWasmRuntimeProfile wprof={0};
  wprof.fixed_word_argc=(unsigned)f->argc;
  wprof.plain_calls=1;
  /* WASI adds one imported function before the reserved bundle slots. */
  /* The object layout has one reserved slot before the guests; the finished
     module keeps the legacy five-slot layout (frame cell at index 3). */
  wprof.bundle_import_base=object?(nimports+(wasi?1u:0u)+1u):(wasi?6u:5u);
  wprof.call_signature=wasm_call_signature;
  wprof.call_signature_ctx=ctx;
  wprof.call_types=types;
  wprof.ncall_types=ntypes;
  wprof.memory32=u->memory32;
  if(object){
    wprof.object_relocs=1;
    wprof.frame_cell_symbol=symbol(names,"__air_frame_cell",false);
  }
  if(u->table)air_wasm_module_need_table(wm);
  AirMachineCode body={0};AirRelocs brel={0};AirCompileError berr={0};
  if(!air_compile_wasm_bundle_body_ex(f,&body,&brel,&berr,&wprof,
                                     (uint64_t)AIR_WASM_GUEST_ADDR_BASE)){
    SrcLoc l=u->at;if(berr.line)l.line=berr.line;
    fe_error(l,"C23 to Wasm: %s: %s",u->name,berr.message?berr.message:"backend failure");
  }
  AirReloc *object_relocs = (object && brel.count)
      ? malloc(brel.count * sizeof *object_relocs) : NULL;
  if (object && brel.count && !object_relocs)
    fe_error((SrcLoc){0},"C23 to Wasm: out of memory for object relocations");
  unsigned nobject_relocs=0;
  for(size_t r=0;r<brel.count;r++){
    AirReloc *rr=&brel.items[r];
    if(rr->kind==AIR_RELOC_WASM_FUNC&&object){
      /* Record the final symbol-table index: undefined imports first, then
         the defined slots (3 is the frame allocator). */
      unsigned frame_sym=symbol(names,"__air_frame_cell",false);
      unsigned sym;
      unsigned leading=nimports+(wasi?1u:0u); /* function imports */
      if(rr->id==frame_sym) { sym=leading+0u; air_wasm_module_need_frame(wm); }
      else if(import_of_sym&&rr->id<names->len&&import_of_sym[rr->id]!=UINT_MAX)
        sym=import_of_sym[rr->id];
      else sym=leading+1u+rr->id;
      object_relocs[nobject_relocs]=(AirReloc){rr->kind,rr->site,
        sym,rr->addend,rr->count};
      nobject_relocs++;
      continue;
    }
    if(object&&(rr->kind==AIR_RELOC_WASM_TABLE||rr->kind==AIR_RELOC_WASM_TYPE)){
      unsigned target=rr->id;
      if(rr->kind==AIR_RELOC_WASM_TABLE){
        unsigned leading=nimports+(wasi?1u:0u);
        target=(import_of_sym&&rr->id<names->len&&import_of_sym[rr->id]!=UINT_MAX)
          ?import_of_sym[rr->id]:leading+1u+rr->id;
      }
      object_relocs[nobject_relocs++]=(AirReloc){rr->kind,rr->site,target,0,rr->count};
      continue;
    }
    if(rr->kind!=AIR_RELOC_WASM_I64)
      fe_error((SrcLoc){0},"C23 to Wasm: %s: unsupported relocation kind %u",
               u->name,(unsigned)rr->kind);
    const char *sym=rr->id<names->len?names->data[rr->id].name:"?";
    if(object){
      const CirData *d=wasm_find_data(wd->m,sym);
      unsigned di;
      if(d) di=(unsigned)(d-wd->m->data);
      else {
        int idx=air_wasm_module_add_data_symbol(wm,sym,0,0,0);
        if(!idx)
          fe_error((SrcLoc){0},"C23 to Wasm: cannot retain external data symbol '%s'",sym);
        di=(unsigned)idx-1u;
      }
      object_relocs[nobject_relocs++]=(AirReloc){AIR_RELOC_WASM_MEMADDR,rr->site,
        di,rr->addend,rr->count};
      continue;
    }
    uint64_t addr=wasm_data_addr(wd,sym)+(uint64_t)rr->addend;
    wasm_patch_i64_const(body.bytes,body.size,rr->site,addr,u->name);
  }
  unsigned sid=symbol(names,u->name,false);
  AirType own_params[16];
  if(f->argc>16)fe_error((SrcLoc){0},"C23 to Wasm: %s has too many parameters",u->name);
  for(unsigned j=0;j<(unsigned)f->argc;j++)own_params[j]=(f->param_f64&&f->param_f64[j])?AIR_F64:AIR_I64;
  unsigned tindex=air_wasm_module_type_index(wm,(unsigned)f->argc,own_params,wasm_ret_type(f));
  if(tindex==UINT32_MAX)
    fe_error((SrcLoc){0},"C23 to Wasm: %s signature is missing from the module type list",u->name);
  if(!air_wasm_module_add_function(wm,u->name,sid,tindex,!u->internal,
                                  body.bytes,body.size,object_relocs,nobject_relocs))
    fe_error((SrcLoc){0},"C23 to Wasm: cannot retain function %s",u->name);
  free(object_relocs);
  for(unsigned q=0;q<f->nv;q++)if(f->v[q].op==AIR_CALL){
    unsigned aux=f->v[q].aux,a=f->v[q].a;
    if(aux<f->ncalls&&a<f->nv&&f->v[a].op==AIR_IMM&&
       f->v[a].imm>=(uint64_t)AIR_WASM_GUEST_ADDR_BASE){
      unsigned tsid=(unsigned)(f->v[a].imm-AIR_WASM_GUEST_ADDR_BASE);
      const char *tname=tsid<names->len?names->data[tsid].name:"?";
      /* Undefined targets are imports in object mode, not call targets. */
      if(object&&!wasm_find_retained(ctx->fns,ctx->nfns,tname))continue;
      if(!air_wasm_module_note_target(wm,tsid,tname))
        fe_error((SrcLoc){0},"C23 to Wasm: cannot record call target");
    }
  }
  air_machine_code_dispose(&body);air_relocs_dispose(&brel);
}

/* ---- function-level layout (AirFnLayoutPlan) ---- */

/* Successors of one CIR block (1-based ids). The terminator is the last
 * instruction; a block without one falls through. `out` may be NULL to count.
 * Switch cases are successors too: a loop can be entered through a case. */
static unsigned cir_block_succs(const CirFn *fn,unsigned j,unsigned *out,unsigned cap){
  const CirBlock *b=&fn->blocks[j-1];
  unsigned n=0;
#define FN_SUCC(x) do{if(out&&n<cap)out[n]=(unsigned)(x);n++;}while(0)
  if(!b->len){if(j<fn->len)FN_SUCC(j+1);return n;}
  const CirInst *t=&b->inst[b->len-1];
  switch(t->op){
  case CIR_JUMP: FN_SUCC(t->yes); break;
  case CIR_BRANCH: FN_SUCC(t->yes); FN_SUCC(t->no); break;
  case CIR_SWITCH:
    FN_SUCC(t->dispatch->fallback);
    for(size_t k=0;k<t->dispatch->count;k++)FN_SUCC(t->dispatch->cases[k].target);
    break;
  case CIR_RETURN: case CIR_SOURCE_UNREACHABLE: case CIR_UNREACHABLE: case CIR_INDIRECT_JUMP: case CIR_GNU_LONGJMP:
    break;
  default: if(j<fn->len)FN_SUCC(j+1); break;
  }
#undef FN_SUCC
  return n;
}

/* Natural-loop nesting depth of every CIR block, indexed by 1-based id (entry
 * 0 is unused). A DFS finds back edges; each loop header then marks its body
 * once through predecessor walks, so a loop with two back edges still counts
 * as one enclosing loop. A call site's weight multiplier is 2^depth: a call
 * two loops deep runs about four times per function invocation. */
static unsigned *cir_block_loop_depth(const CirFn *fn){
  unsigned n=(unsigned)fn->len;
  if(!n)return NULL;
  unsigned *depth=calloc(n+1,sizeof *depth);
  unsigned *off=malloc((n+2)*sizeof *off);
  unsigned *pred_off=malloc((n+2)*sizeof *pred_off);
  unsigned *succ=NULL,*pred=NULL,*fill=NULL;
  unsigned *stack=malloc(n*sizeof *stack),*it=calloc(n+1,sizeof *it);
  unsigned char *state=calloc(n+1,1);
  unsigned *seen=calloc(n+1,sizeof *seen),*loop_stamp=calloc(n+1,sizeof *loop_stamp);
  unsigned *work=malloc(n*sizeof *work);
  int ok=depth&&off&&pred_off&&stack&&it&&state&&seen&&loop_stamp&&work;
  unsigned long budget=8000000;
  if(ok){
    off[1]=0;
    for(unsigned j=1;j<=n;j++)off[j+1]=off[j]+cir_block_succs(fn,j,NULL,0);
    if(off[n+1]){succ=malloc(off[n+1]*sizeof *succ);fill=calloc(n+1,sizeof *fill);ok=succ&&fill;}
    for(unsigned j=1;ok&&j<=n;j++)cir_block_succs(fn,j,succ+off[j],off[j+1]-off[j]);
    if(ok){
      /* pred_off is indexed by target: it needs in-degrees, not the source
       * out-degrees the successor array is laid out by. */
      unsigned *indeg=calloc(n+2,sizeof *indeg);
      ok=indeg!=NULL;
      for(unsigned u=1;ok&&u<=n;u++)
        for(unsigned k=off[u];k<off[u+1];k++){unsigned v=succ[k];if(v>=1&&v<=n)indeg[v]++;}
      pred_off[1]=0;
      for(unsigned j=1;ok&&j<=n;j++)pred_off[j+1]=pred_off[j]+indeg[j];
      pred=malloc((pred_off[n+1]?pred_off[n+1]:1)*sizeof *pred);
      unsigned *pf=calloc(n+1,sizeof *pf);
      ok=ok&&pred&&pf;
      for(unsigned u=1;ok&&u<=n;u++)
        for(unsigned k=off[u];k<off[u+1];k++){unsigned v=succ[k];if(v>=1&&v<=n)pred[pred_off[v]+pf[v]++]=u;}
      free(pf);free(indeg);
    }
  }
  unsigned stamp=0;
  if(ok&&n){
    unsigned sp=0;
    state[1]=1;stack[sp++]=1;
    while(sp){
      unsigned u=stack[sp-1];
      if(off[u]+it[u]<off[u+1]){
        unsigned v=succ[off[u]+it[u]++];
        if(v<1||v>n)continue;
        if(!state[v]){state[v]=1;stack[sp++]=v;}
        else if(state[v]==1){
          if(!loop_stamp[v])loop_stamp[v]=++stamp;
          unsigned s=loop_stamp[v],wp=0;
          if(seen[v]!=s){seen[v]=s;depth[v]++;}
          if(u!=v&&seen[u]!=s){seen[u]=s;depth[u]++;work[wp++]=u;}
          while(wp&&budget){
            unsigned x=work[--wp];budget--;
            for(unsigned k=pred_off[x];k<pred_off[x+1];k++){
              unsigned p=pred[k];
              if(seen[p]==s)continue;
              seen[p]=s;depth[p]++;
              if(wp<n)work[wp++]=p;
            }
          }
        }
      }else{state[u]=2;sp--;}
    }
  }
  free(off);free(pred_off);free(succ);free(pred);free(fill);free(stack);free(it);
  free(state);free(seen);free(loop_stamp);free(work);
  return depth;
}

typedef struct{unsigned caller,callee;double factor;} FnCallSite;

static uint32_t fn_layout_hash(const char *s){
  uint32_t h=2166136261u;
  for(;*s;s++){h^=(unsigned char)*s;h*=16777619u;}
  return h;
}

/* Rough emitted size from the CIR shape; the planner uses it only for the
 * density ordering, never for a correctness decision. */
static unsigned cir_fn_size_estimate(const CirFn *fn){
  size_t bytes=16;
  for(size_t b=0;b<fn->len;b++)bytes+=8+fn->blocks[b].len*5;
  return bytes>UINT_MAX?UINT_MAX:(unsigned)bytes;
}

/* Plan the physical order of the module's functions. When a PGO profile is
 * loaded, measured entry counts and per-block call counts drive call-edge
 * affinity directly (falling back to static 2^loop_depth for unmatched
 * functions; unknown is never treated as zero). Returns 1 when a plan was built. */
static int fn_layout_plan_module(const CirModule *m,const AirPgoProfile *pgo,
                                 const CirOptions *options,AirFnLayoutPlan *plan){
  unsigned n=(unsigned)m->len;
  if(n<2)return 0;
  unsigned cap=16;
  while(cap<2*n)cap<<=1;
  unsigned *slots=calloc(cap,sizeof *slots);
  double *base=calloc(n,sizeof *base),*outf=calloc(n,sizeof *outf);
  double *w=malloc(n*sizeof *w),*nw=malloc(n*sizeof *nw);
  uint8_t *has_pgo=calloc(n,1);
  FnCallSite *sites=NULL;
  unsigned nsites=0,csites=0;
  AirFnLayoutEdge *edges=NULL;
  AirFnLayoutNode *nodes=NULL;
  uint64_t *pgo_blk=pgo?malloc(AIR_PGO_MAX_INSTRUMENT_BLOCKS*sizeof *pgo_blk):NULL;
  int ok=slots&&base&&outf&&w&&nw&&has_pgo&&(!pgo||pgo_blk);
  if(ok){
    for(unsigned j=0;j<n;j++){
      const char *name=m->fns[j]->name;
      unsigned at=fn_layout_hash(name)&(cap-1);
      while(slots[at]&&strcmp(m->fns[slots[at]-1]->name,name))at=(at+1)&(cap-1);
      slots[at]=j+1;
    }
  }
  unsigned pgo_hits=0;
  for(unsigned j=0;ok&&j<n;j++){
    const CirFn *f=m->fns[j];
    unsigned *depth=cir_block_loop_depth(f);
    uint64_t pgo_entry=0;
    unsigned pgo_nb=0;
    if(pgo&&air_pgo_profile_find_by_name(pgo,f->name,&pgo_entry,&pgo_nb,
                                         pgo_blk,AIR_PGO_MAX_INSTRUMENT_BLOCKS)){
      has_pgo[j]=1;
      pgo_hits++;
      base[j]=(double)pgo_entry;
    }else{
      base[j]=(!f->internal||!strcmp(f->name,"main"))?1.0:0.0;
    }
    for(size_t b=0;b<f->len&&ok;b++)
      for(size_t k=0;k<f->blocks[b].len;k++){
        const CirInst *in=&f->blocks[b].inst[k];
        if(in->op!=CIR_CALL)continue;
        unsigned d=depth?(depth[b+1]>6?6:depth[b+1]):0;
        double factor;
        if(has_pgo[j]){
          if(b<pgo_nb)factor=(double)pgo_blk[b];
          else factor=(double)pgo_entry*(double)(1u<<d);
        }else{
          factor=(double)(1u<<d);
        }
        outf[j]+=factor;
        const char *sym=in->sym;
        if(!sym)continue;
        unsigned at=fn_layout_hash(sym)&(cap-1);
        while(slots[at]&&strcmp(m->fns[slots[at]-1]->name,sym))at=(at+1)&(cap-1);
        if(!slots[at])continue;
        unsigned g=slots[at]-1;
        if(g==j)continue;
        if(nsites==csites){
          unsigned nc=csites?csites*2:64;
          FnCallSite *ns=realloc(sites,nc*sizeof *ns);
          if(!ns){ok=0;break;}
          sites=ns;csites=nc;
        }
        sites[nsites++]=(FnCallSite){j,g,factor};
      }
    free(depth);
  }
  /* Propagate call flow from entry points (or keep measured PGO entry weights
   * directly when most functions carry real counts). */
  if(ok){
    for(unsigned j=0;j<n;j++)w[j]=base[j];
    if(!pgo_hits){
      for(unsigned iter=0;iter<8;iter++){
        memcpy(nw,base,n*sizeof *nw);
        for(unsigned k=0;k<nsites;k++){
          const FnCallSite *s=&sites[k];
          if(outf[s->caller]>0)
            nw[s->callee]+=0.85*w[s->caller]*s->factor/outf[s->caller];
        }
        double *tmp=w;w=nw;nw=tmp;
      }
    }
  }
  if(ok){
    edges=nsites?malloc(nsites*sizeof *edges):NULL;
    nodes=malloc(n*sizeof *nodes);
    ok=nodes&&(nsites==0||edges);
  }
  if(ok){
    for(unsigned k=0;k<nsites;k++){
      const FnCallSite *s=&sites[k];
      double flow=has_pgo[s->caller]?s->factor:
                  (outf[s->caller]>0?w[s->caller]*s->factor/outf[s->caller]:0);
      edges[k]=(AirFnLayoutEdge){s->caller,s->callee,flow};
    }
    for(unsigned j=0;j<n;j++)nodes[j]=(AirFnLayoutNode){w[j],cir_fn_size_estimate(m->fns[j])};
    unsigned align=options->fn_layout_align_log2?options->fn_layout_align_log2-1:6;
    double cold=options->fn_layout_cold_set?options->fn_layout_cold_percent:1.0;
    ok=air_fn_layout_plan(nodes,n,edges,nsites,align,pgo?0.0:cold,plan);
  }
  free(slots);free(base);free(outf);free(w);free(nw);free(has_pgo);
  free(pgo_blk);free(sites);free(edges);free(nodes);
  return ok;
}

typedef struct {
  const char *name;
  const char *cnt_sym;
  uint64_t cfg_hash;
  unsigned nblocks;
} CirPgoRec;

typedef struct {
  unsigned cnt_sym_id;
} CirPgoEmitCtx;

static unsigned cir_pgo_emit_counter_ptr(void *ctx, AirFunction *f, unsigned block_idx) {
  const CirPgoEmitCtx *p = (const CirPgoEmitCtx *)ctx;
  return air_pgo_emit_value(f, (AirValue){
      .op = AIR_DATA_ADDR,
      .type = AIR_U64,
      .aux = (int)p->cnt_sym_id,
      .imm = (uint64_t)block_idx * 8u,
  });
}

static void cir_emit_pgo_cstr(FILE *out, const char *s) {
  size_t len = strlen(s) + 1u;
  for (size_t i = 0; i < len; i++) {
    if (i % 16u == 0) fputs("\t.byte ", out);
    else fputc(',', out);
    fprintf(out, "%u", (unsigned)(unsigned char)s[i]);
    if (i % 16u == 15u || i + 1u == len) fputc('\n', out);
  }
}

/* A fixed mnemonic with no operands or substitutions cannot introduce an
   assembler directive, macro, or conditional. The instruction itself still
   goes through ordinary assembly and all existing placement proofs. */
static bool object_neutral_template(const char *p){
  while(*p==' '||*p=='\t')++p;
  while((*p>='a'&&*p<='z')||(*p>='A'&&*p<='Z')||(*p>='0'&&*p<='9'))++p;
  while(*p==' '||*p=='\t')++p;
  return !*p;
}

#include "cir_air_wide_divmod.inc"

static void emit_verified_air(FILE *out,const CirModule *m,const CirOptions *options,
                              bool no_source_file_asm,PlacementMark **direct_proof, AirIasStream *object){
  if(options&&options->target==CIR_TARGET_AIRBC)
    fe_error((SrcLoc){0},"CIR backend: use the checked bundle emitter for AIRBC");
  const char *wide_helper=NULL;
  bool want_wide=options&&options->compact_wide_div&&options->target==CIR_TARGET_X86_64&&
                 no_source_file_asm&&!m->lto&&!m->file_asm.len, need_wide=false;
  AsmPlacement **placement=m->len?fe_alloc(m->len*sizeof(*placement)):NULL;
  bool verify_placement=false;
  const CirAirEnv *cenv=cir_air_env();
  /* CUDA coprocessor is default DISABLED in aircc unless --air-cuda-coproc is passed. */
  air_cuda_coproc_set_mode((options && options->cuda_coproc > 0) ? 1 : 0);
  if(!no_source_file_asm)object=NULL;
  bool local_pic=no_source_file_asm&&options&&options->code_model==CIR_PIC;
  for(size_t j=0;j<m->len;j++){
    placement[j]=construct_placement(m->fns[j]);
    verify_placement|=placement[j]&&placement[j]->requires_verification;
    bool check_wide=want_wide&&!need_wide&&wide_divmod_eligible(m->fns[j]);
    for(size_t k=0;(!verify_placement||local_pic||object||check_wide)&&k<m->fns[j]->len;k++)
      for(size_t i=0;(!verify_placement||local_pic||object||check_wide)&&i<m->fns[j]->blocks[k].len;i++){
        const CirInst *in=&m->fns[j]->blocks[k].inst[i];
        if(check_wide&&(in->op==CIR_DIV||in->op==CIR_MOD)&&awide(in->type)){
          need_wide=true;check_wide=false;
        }
        if(in->op!=CIR_ASM)continue;
        const char *p=in->asm_data->text;
        /* An assembler directive can change binding; plain instructions
           cannot. Fail closed even for a dot in a comment. */
        if(object&&!object_neutral_template(p))object=NULL;
        if(local_pic&&strchr(p,'.'))local_pic=false;
        verify_placement=true;
      }
  }
  if(need_wide)wide_helper=wide_divmod_symbol(m);
  FILE *destination=out;
  char *verified_text=NULL;size_t verified_len=0;
  PlacementMark *proof=NULL;
  if(verify_placement&&!direct_proof){
    out=open_memstream(&verified_text,&verified_len);
    if(!out)fe_error((SrcLoc){0},"cannot buffer assembly for inline placement verification");
  }
  DebugFiles debug_files={.out=out};
  if(options&&options->debug_input)debug_file(&debug_files,options->debug_input);
  CirTarget mod_target=options?options->target:CIR_TARGET_X86_64;
  if(mod_target!=CIR_TARGET_X86_64&&m->file_asm.len)
    fe_error((SrcLoc){0},"file-scope inline assembly is not supported for this target");
  bool wasm_target=mod_target==CIR_TARGET_WASM64||mod_target==CIR_TARGET_WASM32;
  bool wasm_object=wasm_target&&options&&options->wasm_object;
  bool wasm_wasi=false;
  for(size_t j=0;wasm_target&&j<m->len;j++)
    if(!strcmp(m->fns[j]->name,"main"))wasm_wasi=true;
  AirWasmModule wasm_module;
  WasmDataLayout wasm_data;
  memset(&wasm_data,0,sizeof wasm_data);
  if(wasm_target){
    if(verify_placement)
      fe_error((SrcLoc){0},"inline assembler placement is not supported for Wasm output");
    air_wasm_module_init(&wasm_module,mod_target==CIR_TARGET_WASM64);
    if(wasm_wasi)air_wasm_module_enable_wasi(&wasm_module);
  }
  if(!wasm_target)
    cir_emit_data_stream(out,m,options?options->code_model:CIR_PIC,options&&options->data_sections,
                  mod_target==CIR_TARGET_S390X?2u:1u,object);
  if(uses_clear_cache(m)){
    if(mod_target!=CIR_TARGET_X86_64)
      fe_error((SrcLoc){0},"__builtin___clear_cache is only supported on x86-64");
    emit_clear_cache(out);
  }
  Names names={0};
  if(local_pic)index_local_data(&names,m);
  if(wasm_target){
    wasm_data_build(&wasm_data,&names,m,1024);
    if(!air_wasm_module_set_data(&wasm_module,wasm_data.base,wasm_data.image,wasm_data.image_size))
      fe_error((SrcLoc){0},"Wasm emission: cannot retain static data");
    if(wasm_data.table)air_wasm_module_need_table(&wasm_module);
    if(wasm_object){
      for(size_t j=0;j<m->ndata;j++){
        const CirData *d=&m->data[j];
        if(d->size>UINT_MAX||wasm_data.offset[j]-wasm_data.base>UINT_MAX)
          fe_error((SrcLoc){0},"Wasm emission: static data exceeds object limits");
        if(!air_wasm_module_add_data_symbol(&wasm_module,d->name,
                                           (unsigned)(wasm_data.offset[j]-wasm_data.base),
                                           (unsigned)d->size,1))
          fe_error((SrcLoc){0},"Wasm emission: cannot retain data symbol");
        for(size_t k=0;k<d->nrelocs;k++){
          const CirReloc *r=&d->relocs[k];
          if(r->subtract)
            fe_error((SrcLoc){0},"Wasm object output does not support subtracted data relocations yet");
          const CirData *t=wasm_find_data(m,r->symbol);
          if(!t)
            fe_error((SrcLoc){0},"Wasm object output does not support function pointers in static data yet");
          unsigned ti=(unsigned)(t-m->data);
          unsigned off=(unsigned)(wasm_data.offset[j]-wasm_data.base+r->offset);
          if(!air_wasm_module_add_data_reloc(&wasm_module,off,ti,(int)r->addend,r->width))
            fe_error((SrcLoc){0},"Wasm emission: cannot retain data relocation");
        }
      }
    }
    free(wasm_data.image);wasm_data.image=NULL;
  }
  AirCirArena shared_cir;
  air_cir_init(&shared_cir,AIR_CIR_DIALECT_C23);
  CirCalleeEffects callee_eff={0};
  if(options&&options->scoped_mem2reg&&!options->async_unwind&&!wasm_target)
    cir_callee_effects_build(m,&callee_eff);
  AirPgoProfile pgo_prof;
  air_pgo_profile_init(&pgo_prof);
  bool pgo_use_loaded=false;
  if(options&&options->pgo_use_path&&!wasm_target){
    pgo_use_loaded=air_pgo_profile_load(&pgo_prof,options->pgo_use_path)!=0;
    if(!pgo_use_loaded)
      fprintf(stderr,"aircc: warning: could not load PGO profile '%s'\n",options->pgo_use_path);
    else if(options->pgo_build_id&&pgo_prof.build_id&&pgo_prof.build_id!=options->pgo_build_id)
      fprintf(stderr,"aircc: warning: PGO profile '%s' build_id mismatch (profile=%#llx, build=%#llx)\n",
              options->pgo_use_path,(unsigned long long)pgo_prof.build_id,
              (unsigned long long)options->pgo_build_id);
  }
  bool pgo_trace=cenv->pgo_trace!=0;
  const char *opt_report_path=cenv->opt_report_path;
  FILE *opt_report_fp=NULL;
  if(opt_report_path){
    opt_report_fp=!strcmp(opt_report_path,"-")?stderr:fopen(opt_report_path,"a");
  }
  /* Resolve TU policy once. In particular a generic option/feature record
   * may request the load selector, but cannot certify a void result. */
  AirFeatures native_features=options?options->features:(AirFeatures){0};
  /* Frontend lowering consumes this request; never leak a C-only policy
   * bit into the generated AIR function or the backend's policy record. */
  bool record_copy_request=air_features_test(&native_features,AIR_OPT_FEATURE_C_PRIVATE_RECORD_COPY);
  air_features_set(&native_features,AIR_OPT_FEATURE_C_PRIVATE_RECORD_COPY,0);
  bool scalar_sinks=options&&options->features_valid&&options->aggressive_aot&&
      mod_target==CIR_TARGET_X86_64&&!m->lto&&local_pic&&m->nlinks<=32&&!verify_placement;
  bool void_request=scalar_sinks&&options->x64_void_return;
  bool got_request=cenv->got_request&&options&&options->features_valid&&
      options->schedule!=CIR_SCHEDULE_FAST&&mod_target==CIR_TARGET_X86_64&&
      !m->lto&&local_pic&&!verify_placement;
  bool narrow_request=scalar_sinks&&air_features_test(&native_features,AIR_OPT_FEATURE_NARROW_STORE_LOAD);
  /* This policy belongs to C lowering, not the backend or a serialized IR. */
  air_features_set(&native_features,AIR_OPT_FEATURE_C_DIRECT_SCALAR_HOMES,0);
  air_features_set(&native_features,AIR_OPT_FEATURE_X64_KEEP_FRAME_CHAIN,0);
  air_features_set(&native_features,AIR_OPT_FEATURE_SOURCE_HINTS,0);
  air_features_set(&native_features,AIR_OPT_FEATURE_VOID_RETURN,0);
  air_features_set(&native_features,AIR_OPT_FEATURE_NARROW_STORE_LOAD,0);
  bool loop_candidate=options&&options->features_valid&&options->global_regalloc&&
      !m->lto&&!options->pgo_gen_path&&!options->pgo_use_path&&!verify_placement&&
      options->schedule!=CIR_SCHEDULE_FAST&&mod_target==CIR_TARGET_X86_64&&!wasm_target;
  bool loop_forward=loop_candidate&&air_features_test(&options->features,AIR_OPT_FEATURE_LOOP_FORWARD);
  /* Explicit dominated-facts uses the same native O2+ candidate gate as
   * loop forwarding; ordinary O2/O3 need no aggressive-tier side effects. */
  bool dominated_facts=loop_candidate&&
      air_features_test(&options->features,AIR_OPT_FEATURE_DOMINATED_FACTS);
  const bool sched_hazard_cert=mod_target!=CIR_TARGET_X86_64&&
      !(options&&air_features_test(&options->features,AIR_OPT_FEATURE_NO_SCHED_HAZARD_CERT));
  bool retain_values=options&&options->aggressive_aot&&!m->lto&&
    !verify_placement&&!wasm_target&&mod_target==CIR_TARGET_X86_64&&
    options->schedule!=CIR_SCHEDULE_FAST&&!options->pgo_gen_path&&!options->pgo_use_path;
  bool retain_trace=cenv->shared_cir_trace!=0;
  unsigned pgo_matched=0,pgo_missed=0,pgo_sw_enabled=0;
  CirPgoRec *pgo_recs=NULL;
  unsigned npgo_recs=0,cap_pgo_recs=0;
  RetainedWasmFn *wasm_fns=NULL;
  unsigned wasm_nfns=0,wasm_capfns=0;
  /* Function-level layout needs whole functions in one plain .text stream.
   * Explicit sections, -ffunction-sections, debug line tables (file numbers
   * would cross reordered buffers) and placement proofs keep source order. */
  AirFnLayoutPlan fnplan;
  memset(&fnplan,0,sizeof fnplan);
  bool fn_layout=options&&(options->air_fn_layout||pgo_use_loaded)&&
    mod_target==CIR_TARGET_X86_64&&
    !wasm_target&&!verify_placement&&!options->debug_input&&m->len>1;
  for(size_t j=0;fn_layout&&j<m->len;j++)
    if(m->fns[j]->section||m->fns[j]->retain||options->function_sections)fn_layout=false;
  if(fn_layout&&!fn_layout_plan_module(m,pgo_use_loaded?&pgo_prof:NULL,options,&fnplan))fn_layout=false;

  /* Interprocedural register allocation (IPRA): compile TU-internal SysV
   * functions bottom-up (leaves first) so callers exploit exact physical
   * clobber bitmasks of private callees, while buffering per-function assembly
   * so final emission preserves fn_layout / source order identically. */
  bool ipra_active=mod_target==CIR_TARGET_X86_64&&options&&options->global_regalloc&&
    !m->lto&&no_source_file_asm&&!verify_placement&&!wasm_target&&
    !options->pgo_gen_path&&!options->debug_input&&m->len>1;
  size_t *ipra_order=NULL;
  int *ipra_htab=NULL;
  size_t ipra_hcap=0;
  uint8_t *ipra_elig=NULL, *ipra_valid=NULL;
  uint16_t *ipra_gpr=NULL, *ipra_xmm=NULL;
  char **ipra_bufs=NULL;
  size_t *ipra_lens=NULL;
  unsigned ipra_attached=0, ipra_recorded=0;
  if(ipra_active){
    ipra_hcap=16;
    while(ipra_hcap<m->len*2u)ipra_hcap*=2u;
    ipra_order=fe_alloc(m->len*sizeof *ipra_order);
    ipra_htab=malloc(ipra_hcap*sizeof *ipra_htab);
    ipra_elig=fe_alloc(m->len);
    ipra_valid=fe_alloc(m->len);
    ipra_gpr=fe_alloc(m->len*sizeof *ipra_gpr);
    ipra_xmm=fe_alloc(m->len*sizeof *ipra_xmm);
    ipra_bufs=fe_alloc(m->len*sizeof *ipra_bufs);
    ipra_lens=fe_alloc(m->len*sizeof *ipra_lens);
    if(!ipra_htab){
      ipra_active=false;
    }else{
      for(size_t i=0;i<ipra_hcap;i++)ipra_htab[i]=-1;
      for(size_t j=0;j<m->len;j++){
        const CirFn *fn=m->fns[j];
        if(!fn||!fn->name||!fn->internal||fn->weak||fn->noipa||fn->variadic||
           fn->ms_abi||fn->gnu_setjmp||fn->section||fn->retain)continue;
        bool aliased=false;
        for(size_t l=0;l<m->nlinks;l++)
          if((m->links[l].name&&!strcmp(m->links[l].name,fn->name))||
             (m->links[l].target&&!strcmp(m->links[l].target,fn->name))){aliased=true;break;}
        if(aliased)continue;
        ipra_elig[j]=1;
        cir_name_index_insert(ipra_htab,ipra_hcap,fn->name,(int)j);
      }
      /* Build bottom-up post-order DFS over direct private calls. */
      uint8_t *vis=fe_alloc(m->len);
      size_t *stk_fn=fe_alloc(m->len*sizeof *stk_fn);
      size_t *stk_b=fe_alloc(m->len*sizeof *stk_b);
      size_t *stk_k=fe_alloc(m->len*sizeof *stk_k);
      size_t out_pos=0;
      for(size_t root=0;root<m->len;root++){
        if(vis[root])continue;
        size_t top=0;
        vis[root]=1; stk_fn[top]=root; stk_b[top]=0; stk_k[top]=0; top++;
        while(top){
          size_t u=stk_fn[top-1];
          const CirFn *uf=m->fns[u];
          bool pushed=false;
          while(uf&&stk_b[top-1]<uf->len&&!pushed){
            const CirBlock *bb=&uf->blocks[stk_b[top-1]];
            while(stk_k[top-1]<bb->len){
              const CirInst *ci=&bb->inst[stk_k[top-1]++];
              if(ci->op!=CIR_CALL||!ci->sym||ci->a||!cir_private_direct_call(ci))continue;
              int callee=cir_name_index_lookup(m,ipra_htab,ipra_hcap,ci->sym);
              if(callee>=0&&!vis[callee]){
                vis[callee]=1;
                stk_fn[top]=(size_t)callee; stk_b[top]=0; stk_k[top]=0; top++;
                pushed=true;
                break;
              }
            }
            if(!pushed){stk_b[top-1]++;stk_k[top-1]=0;}
          }
          if(!pushed){
            ipra_order[out_pos++]=u;
            top--;
          }
        }
      }
      free(vis);free(stk_fn);free(stk_b);free(stk_k);
    }
  }
  AirIasStream *parts=ipra_active&&object?fe_alloc(m->len*sizeof *parts):NULL;
  FILE *saved_out=out;
  const char *ready_switch=getenv("AIR_C23_AOT_READY_BATCH");
  uint32_t ready_module_reject=cir_ready_module_rejections(
    ready_switch?strcmp(ready_switch,"1")==0:false,mod_target,options,
    fn_layout,verify_placement,no_source_file_asm,m->lto,opt_report_fp!=NULL,cenv->cross_ssa_trace);
  CirReadyFunction *ready=ready_module_reject?NULL:calloc(CIR_READY_WIDTH,sizeof *ready);
  bool ready_enabled=ready!=NULL; /* optional; ordinary path on allocation failure */
  bool ready_trace=ready_enabled?getenv("AIR_C23_AOT_READY_BATCH_TRACE")!=NULL:false;
  CirReadyIpra ready_ipra={ipra_active?ipra_elig:NULL,ipra_valid,ipra_gpr,ipra_xmm,&ipra_recorded};
  unsigned nready=0;

  for(size_t oi=0;oi<m->len;oi++) {
    size_t j=ipra_active?ipra_order[oi]:(fn_layout?fnplan.order[oi]:oi);
    if(ipra_active){
      out=open_memstream(&ipra_bufs[j],&ipra_lens[j]);
      if(!out)fe_error((SrcLoc){0},"cannot buffer function assembly for IPRA");
    }
    CirTarget fn_target=mod_target;
    Fn s={.object=parts?&parts[j]:object,.src=m->fns[j],.symbols=&names,.module=m,
      .wide_div_helper=wide_divmod_eligible(m->fns[j])?wide_helper:NULL,
      .target=fn_target,.fn_align=fn_target!=CIR_TARGET_X86_64?2:4,
      .vector_transport=options && m->inline_small && !m->lto && !cenv->vector_transport_off &&
        !options->pgo_gen_path && !options->pgo_use_path && !options->async_unwind,
      .placement=placement[j],.asm_proof=&proof,.shared_cir=&shared_cir,
      .callee_effects=callee_eff.htab?&callee_eff:NULL,
      .direct_risc_frame_offsets=options&&
        (options->features_valid?air_features_test(&options->features,AIR_OPT_FEATURE_DIRECT_RISC_FRAME):
                                options->direct_risc_frame_offsets)&&
        (fn_target==CIR_TARGET_AARCH64||fn_target==CIR_TARGET_RV64)&&
        !options->pgo_gen_path&&!options->pgo_use_path&&!options->debug_input&&
        options->code_model!=CIR_ABSOLUTE_KERNEL,
      .wasm_object=wasm_object};
    if(fn_layout){
      s.cold_text=fnplan.cold[j]!=0;
      if(s.cold_text)s.fn_align=0;
      else if(fnplan.align_log2[j]>s.fn_align)s.fn_align=fnplan.align_log2[j];
    }
    s.source_heat_hints=options&&options->features_valid&&options->source_heat_hints&&fn_target==CIR_TARGET_X86_64&&
      !s.src->ms_abi&&!s.placement&&!options->pgo_gen_path;
    if(s.source_heat_hints&&s.src->source_heat==FE_HEAT_HOT){s.hot_text=true;s.cold_text=false;}
    if(s.source_heat_hints&&s.src->source_heat==FE_HEAT_COLD)s.cold_text=true;
    if(options && fn_target==CIR_TARGET_X86_64 && !s.src->ms_abi)
      s.f.x64_select=options->x64_select;
    s.f.loop_idioms=options&&options->loop_idioms;
    s.f.loop_vectorize=options&&options->loop_vectorize;
    if(s.f.loop_vectorize&&options->vplan_paired_reduce&&fn_target==CIR_TARGET_X86_64)
      s.f.loop_vectorize|=2;
    if(options&&!options->air_cfg_cleanup)s.f.x64_opt_flags|=AIR_X64_OPT_NO_CFG_CLEANUP;
    /* Unmarked clients still use the historic library descriptor bits. */
    if(options&&!options->features_valid&&options->cross_snapshots&&!s.src->ms_abi&&
       (fn_target==CIR_TARGET_X86_64||fn_target==CIR_TARGET_AARCH64))
      s.f.x64_opt_flags|=AIR_OPT_CROSS_SNAPSHOTS;
    if(options&&!options->features_valid&&s.target==CIR_TARGET_X86_64&&options->vector_ssa)
      s.f.x64_opt_flags|=AIR_X64_OPT_VECTOR_SSA;
    if(options){s.f.target_features|=options->target_features;if(options->use_avx)s.f.use_avx=1;if(options->march_explicit)s.f.march_explicit=1;}
    if(fn_target==CIR_TARGET_X86_64&&s.src->x64_isa_valid){
      /* Source metadata contains the effective pragma/attribute state,
         including target("no-pclmul") overriding the TU architecture.
         Non-source CIR still owns its explicit native options. */
      s.f.target_features&=~(uint32_t)AIR_FEATURE_X64_PCLMUL;
      if((s.src->x64_isa&FE_X64_PCLMUL)&&(!options||!options->no_sse))
        s.f.target_features|=AIR_FEATURE_X64_PCLMUL;
    }
    if(fn_target==CIR_TARGET_X86_64&&(s.src->x64_vector_on||s.src->x64_vector_off)){
      static const struct { unsigned fi,air; } flags[]={{FE_XF_SSE4_1,AIR_FEATURE_SSE4_1},
        {FE_XF_AVX2,AIR_FEATURE_AVX2},{FE_XF_AVX512F,AIR_FEATURE_AVX512F},{FE_XF_FMA,AIR_FEATURE_FMA3}};
      for(unsigned k=0;k<sizeof flags/sizeof *flags;k++){
        if(s.src->x64_vector_on&(1u<<flags[k].fi))s.f.target_features|=flags[k].air;
        if(s.src->x64_vector_off&(1u<<flags[k].fi))s.f.target_features&=~flags[k].air;
      }
      if(s.src->x64_vector_on&(1u<<FE_XF_AVX))s.f.use_avx=1;
      if(s.src->x64_vector_off&(1u<<FE_XF_AVX))s.f.use_avx=0;
      s.f.march_explicit=1;
    }
    if(options) {
      if(options->features_valid&&
         (s.target==CIR_TARGET_X86_64||s.target==CIR_TARGET_AARCH64)) {
        AirFeatures features=native_features;
        /* Keep the general copy operation for non-native, special ABI, debug
         * and ordinary unrelated functions. No assumptions about aliasing. */
        const unsigned two_int=AIR_ABI_INTEGER|(AIR_ABI_INTEGER<<2);
        CirType res=s.src->result;
        s.private_record_copy=record_copy_request&&
          s.target==CIR_TARGET_X86_64&&!s.llvm_module&&!s.placement&&no_source_file_asm&&
          s.src->internal&&s.src->inline_hint&&!s.src->noinline&&!s.src->noipa&&
          !s.src->ms_abi&&!s.src->preserve_none&&!s.src->gnu_setjmp&&!s.src->variadic&&
          !s.src->has_alloca&&!s.src->has_musttail&&res.kind==CIR_AGG&&!res.flags&&
          res.abi==two_int&&res.align<=8&&
          (res.size==9||res.size==10||res.size==12||res.size==16);
        if(s.src->ms_abi||s.src->preserve_none||s.src->gnu_setjmp||s.src->variadic||
           s.src->has_alloca||s.src->has_musttail||s.placement||m->lto||verify_placement||
           s.target!=CIR_TARGET_X86_64||!no_source_file_asm)
          air_features_set(&features,AIR_OPT_FEATURE_X64_ABI_TRANSFER,0);
        s.allow_closed_dispatch=air_features_test(&features,AIR_OPT_FEATURE_WIDE_FLOW);
        air_features_set(&features,AIR_OPT_FEATURE_WIDE_FLOW,0);
        if(s.src->ms_abi||m->lto||verify_placement){
          air_features_set(&features,AIR_OPT_FEATURE_X64_SCALAR_FP_MEM,0);
          air_features_set(&features,AIR_OPT_FEATURE_X64_ZEXT32,0);
        }
        if((void_request||narrow_request)&&!s.src->ms_abi&&!s.src->variadic&&!s.src->weak){
          bool scalar=s.src->result.kind==CIR_VOID||s.src->result.kind==CIR_PTR||
                      (s.src->result.kind==CIR_INT&&s.src->result.bits<=64);
          /* local_pic distinguishes compiler-owned x87 helpers from any
           * source assembly that can redefine symbol binding. Only a link
           * involving this definition precludes its source-type proof. */
          for(size_t k=0;scalar&&k<m->nlinks;k++){
            const CirLink *link=&m->links[k];
            if(!strcmp(link->name,s.src->name)||(link->target&&!strcmp(link->target,s.src->name)))scalar=false;
          }
          for(size_t p=0;scalar&&p<s.src->nparams;p++){
            CirType t=s.src->params[p];
            if(t.kind!=CIR_PTR&&(t.kind!=CIR_INT||t.bits>64))scalar=false;
          }
          if(scalar){
            /* Never drop an integer or sret result. Only the native selector
             * consumes this certificate; shared AIR_RET remains unchanged. */
            s.f.c_void_result=(uint8_t)(void_request&&s.src->result.kind==CIR_VOID);
            air_features_set(&features,AIR_OPT_FEATURE_VOID_RETURN,s.f.c_void_result);
            air_features_set(&features,AIR_OPT_FEATURE_NARROW_STORE_LOAD,narrow_request);
          }
        }
        air_function_set_features(&s.f,features);
        /* Per-function ms_abi is not admitted for these two native SysV
           selector requests, matching the prior x64_select gating. */
        if(s.src->ms_abi){
          air_features_set(&s.f.features,AIR_OPT_FEATURE_KEEP_X,0);
          air_features_set(&s.f.features,AIR_OPT_FEATURE_STRIPE_TILE,0);
          air_features_set(&s.f.features,AIR_OPT_FEATURE_CROSS_SNAPSHOTS,0);
        }
        if(air_features_test(&options->features,AIR_OPT_FEATURE_ICACHE_TUNING))
          s.f.x64_icache_tuning=options->x64_icache_tuning;
      }
      s.code_model=options->code_model;
      s.x64_gotpcrelx=got_request&&s.target==CIR_TARGET_X86_64&&!s.src->ms_abi;
      s.tls_exec_mode=options->tls_exec_mode;
      s.function_sections=options->function_sections;
      if(s.src->ms_abi&&(options->kernel_stack8||s.code_model==CIR_ABSOLUTE_KERNEL||s.target!=CIR_TARGET_X86_64))
        fe_error(s.src->loc,"ms_abi definitions require standard x86-64 stack alignment");
      if(s.src->ms_abi&&options->no_sse)require_ms_entry_gpr_body(s.src);
      /* Native line rows do not describe source variables. Only relax the
         debug exclusion on existing local-storage proofs, not on the debug
         writer, the prologue, or pass/producer policy. All ordinary alias,
         volatile, ABI, CFG and use checks remain in force. */
      CirOptions local_proof;const CirOptions *homes_options=options;
      bool debug_tail=false;
      if(options->tail_handler_homes&&options->debug_input&&s.target==CIR_TARGET_X86_64&&
         options->scoped_mem2reg&&s.src->has_musttail&&s.src->preserve_none&&
         s.src->nparams<=6&&s.src->len<=512&&s.src->next_id<=8192&&
         !s.placement&&!m->lto&&!options->pgo_gen_path&&!options->pgo_use_path){
        local_proof=*options;local_proof.debug_input=false;
        if(c23_passes_safe(s.src,&local_proof,false,false)){
          homes_options=&local_proof;debug_tail=true;
        }
      }
      /* Native C uses exactly eight reserved bytes to force this frame
         chain. Keep the reservation and prologue; it does not make an
         otherwise proven private scalar address externally observable.
         This permission does NOT enable any ordinary-SysV carrier/entry
         conversion or discard user-requested scratch. */
      s.pn_private_entry_homes=debug_tail&&options->tail_framed_locals&&options->frame_pointer;
      if(debug_tail&&options->verbose_asm)fprintf(out,"\t# AIR tail-local proof %s\n",s.src->name);
      s.tail_word_requested=options->tail_word_forward;
      s.forward_local_stores=options->forward_local_stores&&s.code_model!=CIR_ABSOLUTE_KERNEL;
      s.scalar_mem2reg=options->scalar_mem2reg&&c23_passes_safe(s.src,homes_options,false,false);
      s.dispatch_only_provenance=options->block_provenance==CIR_HOME_BLOCK_DISPATCH;
#if !(AIR_EXPERIMENTAL_SHARED_CIR_LOOP || AIR_EXPERIMENTAL_SHARED_CIR_PHI)
      /* Other experimental translators can emit slot operations outside lower(). */
      bool retain_private=options->features_valid?
        air_features_test(&options->features,AIR_OPT_FEATURE_RETAINED_PRIVATE):!options->no_retain_values;
      bool retain_exports=options->features_valid?
        air_features_test(&options->features,AIR_OPT_FEATURE_IMMUTABLE_EXPORTS):!options->no_retain_exports;
      if(retain_values&&(retain_private||retain_exports)&&
         s.forward_local_stores&&!s.src->ms_abi&&
         (s.scalar_mem2reg||c23_passes_safe(s.src,homes_options,false,false))){
        s.retain_private_values=retain_private;
        s.retain_exports=retain_exports;
      }
#else
      (void)retain_values;
#endif
      if(s.target==CIR_TARGET_X86_64&&options->schedule!=CIR_SCHEDULE_FAST&&
         s.src->len>=2&&!s.src->ms_abi){
        s.cross=air_native_cross_enabled(&s.f,AIR_OPT_FEATURE_CROSS_SSA,"AIR_CROSS_SSA")&&
                c23_cross_safe(s.src,options);
      }
      s.scalar_abi_carriers=air_features_test(&options->features,AIR_OPT_FEATURE_C_DIRECT_SCALAR_HOMES);
      bool ordinary_dispatch_abi=!(s.scalar_abi_carriers||options->large_dispatch_slots)||
        c23_dispatch_ordinary_abi(s.src);
      s.scalar_abi_carriers&=ordinary_dispatch_abi;
      /* Native line tables do not pin addresses in registers. Recreate
         fixed entry addresses at each use block under the same SysV policy
         as scalar homes. prepare() still rejects frame observers, opaque
         control and dynamic storage. */
      bool debug_frame=s.scalar_abi_carriers&&!s.src->ms_abi&&!m->lto&&!s.placement&&
        options->schedule!=CIR_SCHEDULE_FAST;
      CirOptions scoped_proof;const CirOptions *scoped_options=homes_options;
      if(debug_frame&&options->debug_input&&s.target==CIR_TARGET_X86_64&&
         !options->async_unwind&&s.src->len>512){
        scoped_proof=*options;scoped_proof.debug_input=false;
        scoped_options=&scoped_proof;
      }
      s.scoped_mem2reg=options->scoped_mem2reg&&c23_passes_safe(s.src,scoped_options,true,false);
      s.direct_scalar_homes=ordinary_dispatch_abi&&s.target==CIR_TARGET_X86_64&&!m->lto&&!s.placement&&
        options->scoped_mem2reg&&air_features_test(&options->features,AIR_OPT_FEATURE_C_DIRECT_SCALAR_HOMES)&&
        c23_direct_scalar_shape(s.src,options);
      bool private_debug_eligible=ordinary_dispatch_abi&&!s.direct_scalar_homes&&
        s.scalar_abi_carriers&&s.target==CIR_TARGET_X86_64&&!m->lto&&!s.placement&&
        options->scoped_mem2reg&&options->debug_input&&options->frame_pointer&&
        !options->pgo_gen_path&&!options->pgo_use_path;
      if(private_debug_eligible){
        uint8_t pm=cenv->priv_dbg_mode;
        bool profitable=pm?(pm==2):(options->heavy&&options->graph_regalloc);
        bool broad=(pm==3);
        s.private_debug_homes_trial=(profitable||broad)&&c23_private_debug_shape(s.src,options,profitable);
      }
      if(s.private_debug_homes_trial&&cenv->priv_dbg_trace)
        fprintf(stderr,"private debug proof %s: blocks=%zu ids=%u\n",s.src->name,s.src->len,s.src->next_id);
#if AIR_EXPERIMENTAL_SHARED_CIR_LOOP || AIR_EXPERIMENTAL_SHARED_CIR_PHI
      /* Alternative experimental translators may consume the original
         address directly outside lower(); never publish a carrier there. */
      s.scalar_abi_carriers=s.direct_scalar_homes=s.private_debug_homes_trial=false;
#endif
      s.large_dispatch_slots=ordinary_dispatch_abi&&options->large_dispatch_slots&&options->schedule!=CIR_SCHEDULE_FAST;
      s.full_dispatch_scope=options->large_dispatch_slots==2||
        air_function_feature_enabled(&s.f,AIR_OPT_FEATURE_CROSS_SSA);
      s.dispatch_homes=options->dispatch_homes&&s.target==CIR_TARGET_X86_64&&!s.src->ms_abi;
      s.block_provenance=options->block_provenance&&s.target==CIR_TARGET_X86_64&&!s.src->ms_abi;
      /* Operand use-edge changes neither source locations nor evaluation
         order. Keep optimized -g and -g0 function bytes in parity. */
      s.lowbits_operands=options->lowbits_operands&&s.target==CIR_TARGET_X86_64&&!s.src->ms_abi&&
        !options->async_unwind&&!s.src->noipa&&s.code_model!=CIR_ABSOLUTE_KERNEL;
      s.lowbits_guard_loops=options->lowbits_guard_loops;
      s.rotate_idioms=options->rotate_idioms&&s.target==CIR_TARGET_X86_64&&!s.src->ms_abi&&
        !options->debug_input&&!options->async_unwind&&!s.src->noipa&&!(options->loop_vectorize&&options->use_avx);
      s.inner_mem2reg=options->inner_mem2reg&&s.target==CIR_TARGET_X86_64&&!s.src->ms_abi;
      s.indirect_mem2reg=options->indirect_mem2reg;
      s.indirect_ssa=options->indirect_ssa&&s.target==CIR_TARGET_X86_64&&!s.src->ms_abi&&
        !options->debug_input&&!options->async_unwind&&!s.src->noipa;
      s.rematerialize_frame=s.forward_local_stores&&(!options->debug_input||debug_tail||debug_frame)&&
        !options->async_unwind&&!s.src->variadic&&!s.src->has_alloca&&!s.src->noipa;
      s.prefer_c_fallthrough=options->prefer_c_fallthrough&&s.code_model!=CIR_ABSOLUTE_KERNEL;
      if(options->fn_align_log2)s.fn_align=options->fn_align_log2-1;
      /* function_output emits .p2align s.fn_align before the symbol. Do not
       * impose a stronger alignment, override user flags, or transfer this
       * guarantee to another producer or to an MS entry thunk. */
      bool default_icache=options->x64_icache_layout_default&&
        s.target==CIR_TARGET_X86_64&&!s.src->ms_abi&&!s.src->section&&
        !s.src->retain&&!s.src->noipa&&!s.placement;
      if(options->x64_icache_elf_entry && !s.src->ms_abi && !s.src->section &&
         !s.src->retain && !s.placement && (options->air_icache_layout||default_icache)) {
        s.f.x64_opt_flags |= AIR_X64_OPT_ICACHE_ELF_ENTRY;
        if(options->x64_icache_switch)s.f.x64_opt_flags |= AIR_X64_OPT_ICACHE_SWITCH;
        s.f.x64_icache_entry_align=(uint8_t)(1u<<(s.fn_align<6?s.fn_align:6));
        if(options->x64_icache_selective16 && s.f.x64_icache_entry_align==16) {
          s.f.x64_opt_flags |= AIR_X64_OPT_ICACHE_SELECTIVE16;
          if(options->x64_icache_cold16)s.f.x64_opt_flags |= AIR_X64_OPT_ICACHE_COLD16;
        }
      }
      s.verbose_asm=options->verbose_asm;
      s.pgo_mode=options->pgo_gen_path!=NULL || options->pgo_use_path!=NULL;
      s.wrapv=options->wrapv;
      if(s.target==CIR_TARGET_X86_64){
        if(options->debug_input){
          s.debug=&debug_files;s.f.x64_debug=record_debug;s.f.x64_debug_context=&s;
        }
        if(options->async_unwind){s.f.x64_cfi=record_cfi;s.f.x64_cfi_context=&s;}
        s.f.x64_no_sse=options->no_sse;s.f.x64_no_x87=options->no_x87;
        if(!options->no_sse&&(s.src->x64_isa&FE_X64_FMA)&&!(s.src->x64_vector_off&(1u<<FE_XF_FMA)))
          s.f.target_features|=AIR_FEATURE_X64_FMA3_AOT;
        s.f.x64_realign_rsp=options->kernel_stack8;
        s.f.x64_skip_rax_setup=options->skip_rax_setup;
        /* Reserve a word to keep RBP materialized even for a trivial leaf. */
        if(options->frame_pointer)s.f.extra_frame=8;
      }
      s.f.is_aot=options->schedule!=CIR_SCHEDULE_FAST;
      if(options->schedule==CIR_SCHEDULE_FULL&&(s.target==CIR_TARGET_X86_64||
         s.target==CIR_TARGET_AARCH64||s.target==CIR_TARGET_RV64||s.target==CIR_TARGET_S390X))
        s.f.native_schedule_full=1;
      s.f.enable_unroll=options->air_unroll;
      s.f.heavy_opt=options->heavy;
      if(options->aggressive_aot&&s.f.is_aot&&s.target==CIR_TARGET_X86_64&&!s.src->ms_abi)
        s.f.x64_opt_flags|=AIR_X64_OPT_AGGRESSIVE_AOT;
      /* The remaining AIR_X64_OPT_* policy bits are consumed by x86-64
       * codegen only; do not set them for other targets. LOCAL_SLOTS is
       * implemented in the shared optimizer and stays target-independent. */
      if(options->air_multi_address&&s.target==CIR_TARGET_X86_64)s.f.x64_opt_flags|=AIR_X64_OPT_MULTI_ADDRESS;
      if(options->air_remat&&s.target==CIR_TARGET_X86_64)s.f.x64_opt_flags|=AIR_X64_OPT_REMAT;
      if(options->air_cfg_thread&&s.target==CIR_TARGET_X86_64)s.f.x64_opt_flags|=AIR_X64_OPT_CFG_THREAD;
      if(options->air_cmov&&s.target==CIR_TARGET_X86_64)s.f.x64_opt_flags|=AIR_X64_OPT_CMOV_COST;
      if(options->air_local_slots)s.f.x64_opt_flags|=AIR_X64_OPT_LOCAL_SLOTS;
      if(options->air_shared_epilogue&&s.target==CIR_TARGET_X86_64)s.f.x64_opt_flags|=AIR_X64_OPT_SHARED_EPILOGUE;
      if((options->air_icache_layout||default_icache)&&s.target==CIR_TARGET_X86_64)
        s.f.x64_opt_flags|=AIR_X64_OPT_ICACHE_LAYOUT;
      if(options->vector_aa&&s.target==CIR_TARGET_X86_64)s.f.x64_opt_flags|=AIR_X64_OPT_VECTOR_AA;
      if(options->air_strict_aliasing)s.f.x64_opt_flags|=AIR_X64_OPT_STRICT_ALIAS;
      if(options->air_skip_verify)s.f.skip_verify=1;
      if(s.verbose_asm)
        fprintf(out,"\t# AIR AOT policy %s: bounded-unroll=%u certified-slp-request=%u heavy=%u aggressive=%u vector-ssa=%u\n",
                s.src->name,(unsigned)s.f.enable_unroll,(unsigned)options->slp,
                (unsigned)s.f.heavy_opt,!!(s.f.x64_opt_flags&AIR_X64_OPT_AGGRESSIVE_AOT),
                air_function_vector_ssa_enabled(&s.f));
    }
    RegLeafView regleaf={0};
    if(s.scalar_abi_carriers&&options&&s.target==CIR_TARGET_X86_64&&!m->lto&&!s.placement&&
       regleaf_view(s.src,&regleaf)){
      if(s.verbose_asm)fprintf(out,"\t# AIR scalar ABI leaf %s: %zu->%zu instructions\n",
                               s.src->name,s.src->blocks[0].len,regleaf.block.len);
      s.src=&regleaf.fn;
    }
    translate(&s);
    forward_abi_transfers(&s);
    if(s.pair&&s.verbose_asm)fprintf(out,"\t# AIR pair ABI leaf %s: params=%zu\n",s.src->name,s.src->nparams);
    if(s.verbose_asm&&s.pn_private_entry_homes)fprintf(out,"\t# AIR tail framed locals %s: promoted=%u\n",s.src->name,s.promoted_locals);
    /* Previously a dummy 8-byte reservation forced rbp, costing at least
       32 bytes of actual frame growth in an otherwise register-only leaf.
       This typed request only *forces* a frame chain; no backend consumer
       is permitted to ignore a real caller-supplied scratch reservation. */
    if(options&&options->frame_pointer&&options->features_valid&&
       air_features_test(&options->features,AIR_OPT_FEATURE_X64_KEEP_FRAME_CHAIN)&&
       (s.direct_scalar_homes||regleaf.inst)&&s.f.is_aot&&s.target==CIR_TARGET_X86_64&&
       !s.src->ms_abi&&!s.src->preserve_none&&!s.src->has_musttail&&
       s.f.extra_frame==8&&!s.f.frame_size&&!s.f.neg_span&&
       !s.f.ncalls&&!s.f.nasms&&!s.f.npins&&!s.f.has_setjmp&&!s.f.x64_gnu_setjmp&&
       !s.f.x64_realign_rsp&&!s.f.is_vararg&&!s.f.x64_cfi&&!s.f.abi_profile&&
       !s.f.param_stack&&s.f.argc<=6&&!s.f.sysv_ret_abi&&!s.f.bc_fail_fn){
      int user_frame=0;
      for(unsigned vi=0;vi<s.f.nv;vi++)switch(s.f.v[vi].op){
        case AIR_FRAME_ADDR:case AIR_PIN_GET:case AIR_PIN_SET:case AIR_PIN_ADDR:
        case AIR_STACK_ALLOC:case AIR_STACK_SAVE:case AIR_STACK_RESTORE:user_frame=1;break;
        default:break;
      }
      if(!user_frame){
        s.f.extra_frame=0;
        air_features_set(&s.f.features,AIR_OPT_FEATURE_X64_KEEP_FRAME_CHAIN,1);
        if(s.verbose_asm)fprintf(out,"\t# AIR frame chain %s: no dummy scratch\n",s.src->name);
      }
    }
    /* The exact physical-frame observer leaf needs a saved RBP anchor,
       but no scratch storage. Its only AIR value returns the current
       frame address; no other stack or physical-register observation
       exists. Keep the existing frame-chain feature and its veto. */
    if(options&&options->frame_pointer&&options->features_valid&&
       air_features_test(&options->features,AIR_OPT_FEATURE_X64_KEEP_FRAME_CHAIN)&&
       s.f.is_aot&&s.target==CIR_TARGET_X86_64&&
       !s.src->ms_abi&&!s.src->preserve_none&&!s.src->has_musttail&&
       s.f.extra_frame==8&&!s.f.frame_size&&!s.f.neg_span&&!s.f.nvars&&
       !s.f.ncalls&&!s.f.nasms&&!s.f.npins&&!s.f.has_setjmp&&!s.f.x64_gnu_setjmp&&
       !s.f.x64_realign_rsp&&!s.f.is_vararg&&!s.f.x64_cfi&&!s.f.abi_profile&&
       !s.f.param_stack&&!s.f.argc&&!s.f.sysv_ret_abi&&!s.f.bc_fail_fn&&
       s.f.nb==1&&s.f.nv==1&&s.f.block[0].start==0&&s.f.block[0].end==1&&
       s.f.block[0].exit==AIR_RET&&s.f.block[0].result==0&&
       s.f.v[0].op==AIR_PIN_GET&&s.f.v[0].type==AIR_U64&&s.f.v[0].aux==5){
      s.f.extra_frame=0;
      air_features_set(&s.f.features,AIR_OPT_FEATURE_X64_KEEP_FRAME_CHAIN,1);
      if(s.verbose_asm)fprintf(out,"\t# AIR physical frame observer %s: no dummy scratch\n",s.src->name);
    }
    if(s.verbose_asm&&s.tail_word_objects)fprintf(out,"\t# AIR tail-word extract %s: objects=%u\n",s.src->name,s.tail_word_objects);
    if(retain_trace){
      unsigned reads=0,writes=0;
      for(unsigned vi=0;vi<s.f.nv;vi++){reads+=s.f.v[vi].op==AIR_VGET;writes+=s.f.v[vi].op==AIR_VSET;}
      fprintf(stderr,"retain-values %s enabled=%u retained=%u vget=%u vset=%u vars=%u nv=%u exports_retained=%u\n",
              s.src->name,(unsigned)s.retain_private_values,s.retained_reads,reads,writes,s.f.nvars,s.f.nv,s.retained_exports);
    }
    if(s.verbose_asm&&s.target==CIR_TARGET_X86_64)
      fprintf(out,"\t# AIR lowered %s: values=%u\n",s.src->name,s.f.nv);
    if(s.verbose_asm&&s.lowbits_edges)fprintf(out,"\t# AIR low-bits operands %s: bypassed=%u\n",s.src->name,s.lowbits_edges);
    if(s.direct_frame_offsets)
      fprintf(out,"\t# AIR direct frame offsets %s: %u\n",s.src->name,s.direct_frame_offsets);
    if(s.src->ms_abi&&s.f.x64_no_sse)require_ms_entry_gpr_body(s.src);
    /* Project the shared hazard graph onto AIR value ids for the pre-RA
       scheduler (used by RISC targets; x86-64 never runs it). */
    AirCirHazardCertificate *hazard_certs=NULL;
    if(sched_hazard_cert&&s.shared_cir&&s.shared_air_ids&&
       air_cir_analyze_hazards(s.shared_cir)){
      hazard_certs=calloc(s.f.nb,sizeof *hazard_certs);
      if(hazard_certs){
        for(unsigned jb=1;jb<=s.src->len;jb++){
          unsigned bi=s.blockmap[jb];
          if(bi>=s.f.nb)continue;
          if(!air_cir_build_hazard_certificate(s.shared_cir,jb,s.shared_air_ids,&s.f,&hazard_certs[bi]))
            hazard_certs[bi].count=0;
        }
        s.f.cir_hazard_certs=hazard_certs;
        s.f.ncir_hazard_certs=s.f.nb;
        if(cenv->shared_cir_trace){
          unsigned live=0;
          for(unsigned bi=0;bi<s.f.nb;bi++)if(hazard_certs[bi].count)live++;
          fprintf(stderr,"shared-cir-cert: C23 %s blocks=%u\n",s.src->name,live);
        }
      }
    }
    if(s.src->ms_abi&&s.f.x64_no_sse)require_ms_entry_gpr_lowering(&s);
    /* Keep unwind-bearing functions as ordinary calls until the combined
       tail-edge and unwind transitions have an independent runtime oracle. */
    if(s.src->has_musttail)c23_require_tail_calls(&s);
    if(options&&options->sibling_calls&&!options->async_unwind&&!s.src->ms_abi&&
       (s.target==CIR_TARGET_X86_64||
        ((s.target==CIR_TARGET_AARCH64||s.target==CIR_TARGET_RV64)&&
         !options->debug_input&&options->code_model!=CIR_ABSOLUTE_KERNEL)))c23_sibling_calls(&s);
    if(options&&options->frame_pointer&&options->features_valid&&
       air_features_test(&options->features,AIR_OPT_FEATURE_X64_KEEP_FRAME_CHAIN)&&
       (s.direct_scalar_homes||regleaf.inst)&&s.f.is_aot&&s.target==CIR_TARGET_X86_64&&
       !s.src->ms_abi&&!s.src->preserve_none&&!s.src->has_musttail&&
       s.f.extra_frame==8&&!s.f.frame_size&&!s.f.neg_span&&!s.has_frame_address&&
       s.f.ncalls&&!s.f.nasms&&!s.f.npins&&!s.f.has_setjmp&&!s.f.x64_gnu_setjmp&&
       !s.f.x64_realign_rsp&&!s.f.is_vararg&&!s.f.x64_cfi&&!s.f.abi_profile&&
       !s.f.param_stack&&s.f.argc<=6&&!s.f.sysv_ret_abi&&!s.f.bc_fail_fn){
      int user_frame=0;
      for(unsigned vi=0;vi<s.f.nv;vi++)switch(s.f.v[vi].op){
        case AIR_FRAME_ADDR:case AIR_PIN_GET:case AIR_PIN_SET:case AIR_PIN_ADDR:
        case AIR_STACK_ALLOC:case AIR_STACK_SAVE:case AIR_STACK_RESTORE:user_frame=1;break;
        default:break;
      }
      if(!user_frame){
        s.f.extra_frame=0;
        air_features_set(&s.f.features,AIR_OPT_FEATURE_X64_KEEP_FRAME_CHAIN,1);
      }
    }
    if(options && options->warn_frame_gt!=UINT32_MAX &&
       (unsigned)s.f.frame_size>options->warn_frame_gt)
      fe_warn(s.src->blocks[0].inst[0].loc,"local frame for %s is at least %d bytes (limit %u)",
              s.src->name,s.f.frame_size,options->warn_frame_gt);
    if(s.verbose_asm&&s.dispatch_scoped)fprintf(out,"\t# AIR dispatch scoped mem2reg %s: %u\n",s.src->name,s.dispatch_scoped);
    if((s.raw_param_mask||s.scalar_record_result)&&(s.verbose_asm||options->opt_stats))
      fprintf(out,"\t# AIR scalar ABI interfaces %s: args=%u result=%u\n",
                  s.src->name,(unsigned)__builtin_popcountll(s.raw_param_mask),s.scalar_record_result);
    if(s.raw_locals&&(s.verbose_asm||options->opt_stats))
      fprintf(out,"\t# AIR private record snapshots %s: %u\n",s.src->name,s.raw_locals);
    if(s.raw_calls&&(s.verbose_asm||options->opt_stats))
      fprintf(out,"\t# AIR scalar ABI call results %s: %u\n",s.src->name,s.raw_calls);
    if(s.direct_scalar_homes&&(s.verbose_asm||options->opt_stats)){
      unsigned immutable=0;
      for(CirId id=1;id<s.src->next_id;id++)immutable+=!!s.values[id].scalar_writer;
      fprintf(out,"\t# AIR direct scalar homes %s: immutable=%u mutable=%u\n",
                  s.src->name,immutable,s.promoted_locals);
    }
    if(s.verbose_asm&&s.dispatch_words)fprintf(out,"\t# AIR dispatch packed words %s: %u\n",s.src->name,s.dispatch_words);
    if(s.verbose_asm&&s.hot_dispatch_promoted)fprintf(out,"\t# AIR large dispatch slots %s: %u\n",s.src->name,s.hot_dispatch_promoted);
    if(s.verbose_asm&&s.dispatch_promoted)
      fprintf(out,"\t# AIR C dispatch homes %s: call-live=%u\n",s.src->name,s.dispatch_promoted);
    if(s.verbose_asm&&(s.block_provenance||(s.dispatch_only_provenance&&s.block_homes)))
      fprintf(out,"\t# AIR C block provenance %s: homes=%u reads=%u writes=%u\n",
              s.src->name,s.block_homes,s.block_reads,s.block_writes);
    if(s.verbose_asm&&s.inline_local)
      fprintf(out,"\t# AIR C inline residency %s: inner=%u epochs=%u\n",
              s.src->name,s.inner_promoted,s.inline_epochs);
    if(s.verbose_asm&&s.inner_mem2reg)
      fprintf(out,"\t# AIR C nonentry initialization %s: homes=%u\n",s.src->name,s.inner_promoted);
    if(s.sroa_immutable&&(s.verbose_asm||options->opt_stats))
      fprintf(out,"\t# AIR SROA SSA %s: immutable=%u\n",s.src->name,s.sroa_immutable);
    if(s.verbose_asm&&s.scoped_mem2reg)
      fprintf(out,"\t%s AIR scoped C mem2reg %s: locals=%u\n",
              s.target==CIR_TARGET_X86_64?"#":"//",s.src->name,s.promoted_locals);
    /* Profile fingerprints are taken later. Keep new transforms out of
       both generation and use, including a failed profile lookup. */
    if(s.dispatch_cfg&&air_native_cross_enabled(&s.f,AIR_OPT_FEATURE_CROSS_SSA,"AIR_CROSS_SSA")){
      /* The physical-edge cross allocator does not use a synthetic hub. */
      unsigned j=0;for(unsigned b=0;b<s.f.nb;b++)j+=s.f.block[b].exit==AIR_JMPI;
      if(!j||(s.f.nasms&&j<=262144u/s.f.nasms))s.cross=true;
    }
    s.cross=s.cross&&s.f.is_aot&&s.f.nb>=2;
    AirFlow pass_flow={0};
    AirFlow *wide_flow=options&&!options->pgo_gen_path&&!options->pgo_use_path&&
        !s.src->ms_abi?&pass_flow:NULL;
    if(!s.f.ssa_mode&&!s.cross&&options&&options->dom_gvn&&s.f.is_aot&&s.target==CIR_TARGET_X86_64&&
       (!options->debug_input||(s.dispatch_cfg&&!s.dispatch_indirect))&&!options->async_unwind&&!s.src->noipa&&
       s.code_model!=CIR_ABSOLUTE_KERNEL) {
      unsigned reused=air_gvn_cached(&s.f,0,wide_flow);
      if(s.verbose_asm)fprintf(out,"\t# AIR dom-GVN %s: reused=%u\n",s.src->name,reused);
    }
    if(!s.f.ssa_mode&&!s.cross&&options&&options->simple_pre&&s.target==CIR_TARGET_X86_64&&s.f.is_aot&&
       !options->async_unwind&&!options->debug_input&&!s.src->ms_abi&&
       !s.src->noipa&&s.code_model!=CIR_ABSOLUTE_KERNEL){
      CirAirPre plan;
      if(cir_air_simple_pre(&s.f,&plan,wide_flow)&&s.verbose_asm)
        fprintf(out,"\t# AIR simple PRE %s: saved=bb%u inserted=bb%u join=bb%u slot=%u\n",
          s.src->name,plan.present,plan.missing,plan.entry,s.f.nvars-1);
    }
    air_flow_free(&pass_flow);
    AirX64OptStats shared_stats={0};
    /* V128 memory-home SSA can be requested without shared SSA/LICM. Attach
       the same borrowed stats block so its counters are reported below. */
    if(s.target==CIR_TARGET_X86_64&&options&&air_function_vector_ssa_enabled(&s.f)&&
       (s.verbose_asm||options->opt_stats))s.f.x64_opt_stats=&shared_stats;
    if(s.target==CIR_TARGET_X86_64&&options&&options->global_regalloc)
      s.f.x64_opt_flags|=AIR_X64_OPT_GLOBAL_REGALLOC;
    /* This wide virtual-slot pass only rewrites values in place. It
       preserves blocks, zero-byte label anchors, and original source rows.
       Surviving phis keep their AirVar stores on each concrete edge. Never
       extend this admission to frame SSA, LICM, or other CFG mutators. */
    if(s.dispatch_cfg&&options&&options->shared_ssa&&s.f.nvars&&
       (!s.f.nasms||s.dispatch_indirect)){
      s.f.x64_opt_flags|=AIR_X64_OPT_VIRTUAL_SSA;
      if(s.verbose_asm||options->opt_stats)s.f.x64_opt_stats=&shared_stats;
    }
    if(s.dispatch_cfg&&(!s.cross||s.dispatch_indirect)&&options->large_dispatch_slots==2&&
       options->shared_licm&&s.f.nvars){
      s.f.x64_opt_flags|=AIR_X64_OPT_VIRTUAL_LICM;
      if(s.verbose_asm||options->opt_stats)s.f.x64_opt_stats=&shared_stats;
    }
    int indirect_ssa=0;
    if(s.indirect_ssa&&s.f.is_aot&&options&&options->shared_ssa&&
       c23_passes_safe(s.src,options,false,true))
      for(unsigned k=0;k<s.f.nb;k++)if(s.f.block[k].exit==AIR_JMPI){indirect_ssa=1;break;}
    unsigned scalar_homes=s.f.ssa_mode?s.ssa_homes:s.f.nvars;
    if(s.target==CIR_TARGET_X86_64&&options&&(options->shared_ssa||options->shared_licm)&&scalar_homes&&
       c23_passes_safe(s.src,options,false,true)&&
       (!s.f.nasms||indirect_ssa)){
      /* -O1 limits the shared dataflow solve to small generated leaves.
         A call or an over-budget function still gets normal local optimization. */
      if(options->shared_ssa&&(!options->leaf_ssa||
         (!s.f.ncalls&&s.f.nb<=12&&s.f.nv<=192&&scalar_homes<=24)))
        s.f.x64_opt_flags|=AIR_X64_OPT_VIRTUAL_SSA;
      if(options->shared_licm&&(!s.f.nswitches||(wide_flow&&air_flow_enabled()))&&!indirect_ssa) {
        if(s.promoted_locals&&s.f.ncalls&&!s.scoped_mem2reg)
          s.f.x64_opt_flags|=AIR_X64_OPT_PRIVATE_SCALE_LICM;
        else if(!s.f.ncalls)
          s.f.x64_opt_flags|=AIR_X64_OPT_VIRTUAL_LICM;
      }
      if((s.verbose_asm&&s.f.x64_opt_flags)||options->opt_stats)s.f.x64_opt_stats=&shared_stats;
    }
    int label_sched=0,label_combine=0,indirect_sccp=0,indirect_gvn=0;
    if(s.target==CIR_TARGET_X86_64&&options&&s.f.is_aot&&
       (options->label_sched||options->label_combine||options->indirect_sccp||options->indirect_gvn)&&
       !s.src->ms_abi&&c23_passes_safe(s.src,options,true,true)){
      for(unsigned k=0;k<s.f.nb;k++)if(s.f.block[k].exit==AIR_JMPI){
        label_sched=options->label_sched&&s.f.nasms;
        label_combine=options->label_combine&&s.f.nasms;
        indirect_sccp=options->indirect_sccp;indirect_gvn=options->indirect_gvn;break;
      }
      if(label_sched)s.f.x64_opt_flags|=AIR_X64_OPT_LABEL_SCHED;
      if(label_combine)s.f.x64_opt_flags|=AIR_X64_OPT_LABEL_COMBINE;
    }
    /* The scalar allocator otherwise keeps one permanent GPR per slot.
     * Share saved homes in mixed-class functions under register pressure.
     * The explicit option remains necessary for GNU label dispatch. */
    if(options&&options->var_home_reuse==2&&s.target==CIR_TARGET_X86_64&&
       !s.src->ms_abi&&!s.f.nasms&&s.f.nvars>10&&s.f.nb>1&&
       (s.f.x64_opt_flags&AIR_X64_OPT_VIRTUAL_SSA)){
      for(unsigned v=0;v<s.f.nvars;v++)if(air_is_xmm_type(s.f.vars[v].type)){
        s.f.x64_opt_flags|=AIR_X64_OPT_VAR_HOME_REUSE;
        break;
      }
    }
    /* S_LABEL lowers each address-taken GNU C label to a verifier-checked
     * block-leading CIR_LABEL_MARK. An otherwise well-defined goto *p can
     * only enter a label in this function; the backend also includes LADDR.
     * Raw assembly is not covered by this promise and is rejected there. */
    if(s.target==CIR_TARGET_X86_64&&options&&!s.src->ms_abi&&
       (s.dispatch_indirect||options->var_home_reuse==1||options->graph_labels||indirect_ssa||label_sched||label_combine||indirect_sccp||indirect_gvn)){
      if(options->var_home_reuse==1)s.f.x64_opt_flags|=AIR_X64_OPT_VAR_HOME_REUSE;
      /* Keep the native label-shaped graph experiment independent of named
       * homes. Reuse this zero-byte marker's otherwise unused immediate;
       * no AirFunction layout, flag budget or wire version changes. */
      uint64_t mark=options->graph_labels?
        ((s.dispatch_indirect||options->var_home_reuse==1||indirect_ssa||label_sched||label_combine||indirect_sccp||indirect_gvn)?AIR_X64_CLOSED_GRAPH_LABEL_MARK:AIR_X64_GRAPH_LABEL_MARK):
        AIR_X64_CLOSED_LABEL_MARK;
      for(unsigned vi=0;vi<s.f.nv;vi++){
        AirValue *v=&s.f.v[vi];
        if(v->op==AIR_RAW_ASM && air_x64_elf_label(&s.f.asms[v->aux]))
          v->imm=mark;
      }
      if(s.verbose_asm||options->opt_stats)s.f.x64_opt_stats=&shared_stats;
    }
    if(s.dispatch_indirect){
      indirect_sccp|=options->indirect_sccp;indirect_gvn|=options->indirect_gvn||options->dom_gvn;
    }
    if(!s.f.ssa_mode&&indirect_sccp){
      AirSccpStats st=s.dispatch_indirect?air_sccp_wide(&s.f,1):air_sccp_indirect(&s.f);
      if(s.verbose_asm)fprintf(out,"\t# AIR indirect SCCP %s: folds=%u branches=%u blocks=%u\n",s.src->name,st.folds,st.branches,st.blocks);
    }
    if(!s.f.ssa_mode&&indirect_gvn){
      unsigned reused=air_gvn_indirect_existing_slots(&s.f);
      if(s.verbose_asm)fprintf(out,"\t# AIR indirect GVN %s: reused=%u\n",s.src->name,reused);
    }
    if(s.target==CIR_TARGET_X86_64&&options&&options->call_affinity&&!s.src->ms_abi)
      s.f.x64_opt_flags|=AIR_X64_OPT_CALL_AFFINITY;
    if(s.target==CIR_TARGET_X86_64&&options&&options->graph_regalloc&&!s.src->ms_abi){
      s.f.x64_opt_flags|=AIR_X64_OPT_GRAPH_REGALLOC;
      if(!s.f.is_aot)s.f.x64_opt_flags|=AIR_X64_OPT_GRAPH_FAST_AOT;
      if(s.verbose_asm)s.f.x64_opt_stats=&shared_stats;
    }
    if(!s.f.ssa_mode&&s.target==CIR_TARGET_X86_64&&options&&options->frame_slp){
      /* The typed C producer must certify plain private-frame accesses.
       * Require ordinary frame semantics and decline observable effects;
       * the shared pass independently proves addresses, ranges and uses. */
      bool plain=s.f.nv<=4096&&s.f.nb<=128&&!s.src->variadic&&!s.src->has_alloca&&
        !s.src->ms_abi&&!s.f.x64_no_sse&&!options->async_unwind&&!options->debug_input&&
        !s.src->noipa&&s.code_model!=CIR_ABSOLUTE_KERNEL;
      for(size_t bi=0;plain&&bi<s.src->len;++bi)
        for(size_t vi=0;vi<s.src->blocks[bi].len;++vi){
          const CirInst *n=&s.src->blocks[bi].inst[vi];
          if((n->type.flags&(CIR_VOLATILE|CIR_ATOMIC|CIR_SEG_MASK))||
             n->op==CIR_ATOMIC_OP||n->op==CIR_ASM||n->op==CIR_FRAME_ADDRESS||
             n->op==CIR_RETURN_ADDRESS||n->op==CIR_GNU_SETJMP||n->op==CIR_GNU_LONGJMP){
            plain=false;break;
          }
        }
      unsigned packs=plain?air_slp_pack_frame(AIR_TARGET_X64_SYSV,&s.f,
                       AIR_SLP_PLAIN_FRAME|AIR_SLP_LANE_ARITH|
                       (options->fma_frame_slp?AIR_SLP_FMA_NONTRAPPING:0)):0;
      if(s.verbose_asm)fprintf(out,"\t# AIR frame SLP %s: packs=%u\n",s.src->name,packs);
    }
    if(options&&options->slp&&options->slp_certificate){
#if defined(__GNUC__)
      if(aircc_slp){
        AirSlpCaps caps=air_slp_caps_default();
        unsigned widened=aircc_slp(&s.f,&caps,options->slp_certificate);
        if(s.verbose_asm&&widened)
          fprintf(out,"\t# AIR SLP %s: widenings=%u\n",s.src->name,widened);
      }
#endif
    }
    if(!s.f.ssa_mode&&options&&options->vplan_early_canonicalize&&s.f.loop_vectorize&&
       s.target!=CIR_TARGET_WASM32&&s.target!=CIR_TARGET_WASM64){
      AirVpEarlyStats es=air_vp_early_canonicalize_policy(&s.f,s.src->early_source_assumes!=0);
      if((es.constants||es.branches||es.blocks_removed)&&!air_valid(&s.f))fe_error(s.at,"pre-VPlan canonicalization produced invalid AIR");
      if(cenv->vplan_early_trace)
        fprintf(stderr,"VPLAN_EARLY %s source_edges=%u constants=%u branches=%u blocks=%u nv=%u nb=%u\n",
                s.src->name,s.src->early_source_assumes,es.constants,es.branches,es.blocks_removed,s.f.nv,s.f.nb);
    }
    if(cenv->tbaa_trace){
      unsigned loads=0,stores=0,ints=0,floats=0;
      for(unsigned vi=0;vi<s.f.nv;vi++){
        const AirValue *v=&s.f.v[vi];
        if((v->op!=AIR_LOAD&&v->op!=AIR_STORE)||!v->imm)continue;
        if(v->op==AIR_LOAD)loads++;else stores++;
        unsigned cls=(unsigned)v->imm&~(AIR_AA_C_SCALAR_TAG|AIR_AA_C_DECLARED);
        if(cls>=AIR_AA_C_INT16&&cls<=AIR_AA_C_INT64)ints++;
        else if(cls==AIR_AA_C_FLOAT32||cls==AIR_AA_C_FLOAT64)floats++;
      }
      fprintf(stderr,"TBAA %s loads=%u stores=%u integer=%u float=%u\n",
              s.src->name,loads,stores,ints,floats);
    }
    if(wasm_target){
      /* Two-pass lowering: retain the AirFunction so every signature in the
         TU is known before any body is compiled. */
      wasm_fns=more(wasm_fns,&wasm_capfns,wasm_nfns+1,sizeof *wasm_fns);
      wasm_fns[wasm_nfns].f=s.f;
      wasm_fns[wasm_nfns].name=s.src->name;
      wasm_fns[wasm_nfns].at=s.at;
      wasm_fns[wasm_nfns].table=s.wasm_table;
      wasm_fns[wasm_nfns].internal=s.src->internal;
      wasm_fns[wasm_nfns].memory32=wasm_target&&options->target==CIR_TARGET_WASM32;
      ++wasm_nfns;
      memset(&s.f,0,sizeof s.f); /* ownership moved */
    } else {
    AirMachineCode code={0};AirRelocs rel={0};AirCompileError err={0};
    AirPgoHints pgo_hints={0};
    bool pgo_pop_sym=false,fn_pgo_matched=false,fn_pgo_sw_auto=false;
    uint64_t fn_pgo_entry=0;
    if(opt_report_fp&&!s.f.x64_opt_stats)s.f.x64_opt_stats=&shared_stats;
    if(pgo_use_loaded){
      if(air_pgo_attach(&s.f,&pgo_prof,s.src->name,&pgo_hints)){
        pgo_matched++;
        fn_pgo_matched=true;
        /* A matching observation supersedes source section intent. The
           measured policy below sinks zero-entry definitions as before. */
        if(s.source_heat_hints&&(s.src->source_heat==FE_HEAT_HOT||s.src->source_heat==FE_HEAT_COLD)){
          s.hot_text=false;s.cold_text=fn_layout&&fnplan.cold[j];
        }
        fn_pgo_entry=pgo_hints.block_counts?pgo_hints.block_counts[0]:0;
        /* Proven cold function (0 entry executions in matching profile):
         * move to .text.unlikely so hot functions pack densely in L1i. */
        if(pgo_hints.block_counts&&pgo_hints.block_counts[0]==0&&
           !s.src->section&&!s.function_sections&&!options->debug_input){
          s.cold_text=true;
          s.fn_align=0;
        }
        /* Profile-driven i-cache layout & automatic switch layout on non-E2K
         * small-icache ISAs when measured counts are present. */
        if(s.target==CIR_TARGET_X86_64&&!s.src->ms_abi&&!s.src->section&&
           !options->x64_icache_layout_explicit_off&&
           !s.f.x64_cfi&&!s.f.x64_debug&&s.fn_align>=4&&s.fn_align<=6){
          s.f.x64_opt_flags|=AIR_X64_OPT_ICACHE_LAYOUT|AIR_X64_OPT_ICACHE_ELF_ENTRY;
          s.f.x64_icache_entry_align=(uint8_t)(1u<<s.fn_align);
          if(s.f.nswitches>0&&!options->x64_icache_switch_explicit_off){
            s.f.x64_opt_flags|=AIR_X64_OPT_ICACHE_SWITCH;
            pgo_sw_enabled++;
            fn_pgo_sw_auto=true;
          }
        }
      }else{
        pgo_missed++;
      }
    }else if(options&&options->pgo_gen_path&&s.f.nb>0&&
             s.f.nb<=AIR_PGO_MAX_INSTRUMENT_BLOCKS&&!s.f.nasms&&!s.src->ms_abi&&
             s.target!=CIR_TARGET_E2K){
      uint64_t fp=air_pgo_fn_fingerprint(&s.f,s.src->name,options->pgo_build_id);
      char cnt_buf[48];
      snprintf(cnt_buf,sizeof cnt_buf,".Lair_pgo_cnt_%u",npgo_recs);
      const char *cnt_name=fe_copy(cnt_buf,strlen(cnt_buf));
      /* Append transient counter symbol outside names.slots and pop after
       * function_output so subsequent functions keep identical symbol IDs. */
      unsigned cnt_sym=s.symbols->len;
      s.symbols->data=more(s.symbols->data,&s.symbols->cap,cnt_sym+1,sizeof *s.symbols->data);
      s.symbols->data[s.symbols->len++]=(Sym){cnt_name,0,false};
      pgo_pop_sym=true;
      CirPgoEmitCtx pctx={cnt_sym};
      unsigned orig_nb=s.f.nb;
      if(air_pgo_instrument_cb(&s.f,cir_pgo_emit_counter_ptr,&pctx)){
        pgo_recs=more(pgo_recs,&cap_pgo_recs,npgo_recs+1,sizeof *pgo_recs);
        pgo_recs[npgo_recs++]=(CirPgoRec){s.src->name,cnt_name,fp,orig_nb};
      }
    }
    /* Like inline switch tables, literals require readable native text.
     * Certify the actual .p2align after layout. Never raise user alignment. */
    if(air_function_feature_enabled(&s.f,AIR_OPT_FEATURE_X64_SCALAR_FP_MEM)&&
       s.target==CIR_TARGET_X86_64&&s.fn_align>=3&&!s.src->section&&!s.src->retain&&
       !s.placement&&!s.src->ms_abi&&!s.f.x64_debug&&!s.f.x64_cfi)
      s.f.c_fp_literals=1;
    if(air_function_feature_enabled(&s.f,AIR_OPT_FEATURE_X64_BUCKET_LAYOUT)){
      /* Resolve after PGO's source section/entry alignment decisions; do
       * not claim ownership of explicit placement or alter the old pass. */
      if(s.target==CIR_TARGET_X86_64&&!s.src->ms_abi&&!s.src->section&&
         !s.src->retain&&!s.placement&&!s.f.x64_debug&&!s.f.x64_cfi){
        s.f.x64_icache_entry_align=(uint8_t)(1u<<(s.fn_align<6?s.fn_align:6));
        if(options&&options->opt_stats)s.f.x64_opt_stats=&shared_stats;
      }else air_features_set(&s.f.features,AIR_OPT_FEATURE_X64_BUCKET_LAYOUT,0);
    }
    AirTarget air_target;
    switch(s.target){
      case CIR_TARGET_X86_64: air_target=AIR_TARGET_X64_SYSV;break;
      case CIR_TARGET_AARCH64: air_target=AIR_TARGET_AARCH64;break;
      case CIR_TARGET_RV64: air_target=AIR_TARGET_RV64;break;
      case CIR_TARGET_S390X: air_target=AIR_TARGET_S390X;break;
      case CIR_TARGET_E2K: air_target=AIR_TARGET_E2K;break;
      /* Never fall back to the host target: emitting x86-64 code for a
         different requested target is a silent miscompile. */
      default: fe_error((SrcLoc){0},"CIR backend: no AIR target for this CIR target");air_target=AIR_TARGET_X64_SYSV;break;
    }
    /* Do not insert an implicit layout request when the legacy I-cache
       planner cannot admit this body. Besides saving its setup, this keeps
       the previous source/PGO block-order path and cross-edge behavior.
       An explicit layout request retains its historical fallback. */
    if(options&&options->x64_icache_layout_default&&!options->air_icache_layout&&
       (s.f.nb<2||s.f.nasms||(s.f.nswitches&&
        (!(s.f.x64_opt_flags&AIR_X64_OPT_ICACHE_SWITCH)||
         !(s.f.x64_opt_flags&AIR_X64_OPT_ICACHE_ELF_ENTRY)||s.f.x64_cfi||s.f.x64_debug)))){
      s.f.x64_opt_flags&=~(uint32_t)(AIR_X64_OPT_ICACHE_LAYOUT|AIR_X64_OPT_ICACHE_ELF_ENTRY|
        AIR_X64_OPT_ICACHE_SWITCH|AIR_X64_OPT_ICACHE_SELECTIVE16|AIR_X64_OPT_ICACHE_COLD16);
      s.f.x64_icache_entry_align=0;
    }
    AirCrossRequest request={0};
    AirCrossSource *sources=NULL;
    if(s.cross){
      sources=calloc(s.f.nvars?s.f.nvars:1,sizeof *sources);
      if(sources){
        for(unsigned id=1;id<s.src->next_id;id++){
          Value *v=&s.values[id];
          if((v->virtual_local||v->exported)&&v->var<s.f.nvars)
            sources[v->var]=(AirCrossSource){id,(uint32_t)v->shared_node,
                                              word(&s,v->type),v->virtual_local,
                                              v->type.bits,!!(v->type.flags&CIR_UNSIGNED)};
        }

        int allocate=air_native_cross_enabled(&s.f,AIR_OPT_FEATURE_CROSS_ALLOC,"AIR_CROSS_SSA_ALLOC");
        /* O3 augments the existing certified scalar path. Retain the old
         * private-slot LICM wherever it is already requested, including if
         * the cross-SSA trial would decline; never do both by default. */
        bool legacy_licm=(s.f.x64_opt_flags&AIR_X64_OPT_PRIVATE_SCALE_LICM)!=0 ||
                         ((s.f.x64_opt_flags&AIR_X64_OPT_VIRTUAL_LICM)!=0 && s.dispatch_indirect);
        bool cross_licm=options->cross_licm_o3&&!legacy_licm;
        request=(AirCrossRequest){.source=sources,.count=s.f.nvars,.native_scalar_residency=1,.trace_name=s.src->name,
                                  .allocate=allocate,
                                  .gvn=options->dom_gvn,.pre=options->simple_pre,
                                  .use_loop_invariants=allocate&&cross_licm&&options->shared_licm,
                                  .use_direct_exports=air_function_feature_or_legacy(&s.f,AIR_OPT_FEATURE_CROSS_DIRECT_EXPORTS,
                                                                                    options->cross_direct_exports)};
      }
    }
    bool simd=false;
    if (air_target==AIR_TARGET_X64_SYSV && s.f.is_aot && s.f.loop_vectorize &&
        !s.src->ms_abi && !options->pgo_gen_path && !options->pgo_use_path) {
      simd=air_native_cross_enabled(&s.f,AIR_OPT_FEATURE_CROSS_SIMD,"AIR_CROSS_SSA_SIMD")&&
           air_native_cross_enabled(&s.f,AIR_OPT_FEATURE_CROSS_SSA,"AIR_CROSS_SSA")&&
           air_native_cross_enabled(&s.f,AIR_OPT_FEATURE_CROSS_ALLOC,"AIR_CROSS_SSA_ALLOC")&&
           c23_passes_safe(s.src,options,false,false);
    }
    if(ipra_active&&s.target==CIR_TARGET_X86_64&&!s.src->ms_abi&&s.f.ncalls){
      for(unsigned ci=0;ci<s.f.ncalls;ci++){
        AirCall *c=&s.f.calls[ci];
        if(!c->is_short||c->x64_tls_gd||c->x64_ms_abi||c->x64_preserve_none||c->is_vararg||
           c->short_data_idx<0||(unsigned)c->short_data_idx>=s.symbols->len)
          continue;
        const char *cname=s.symbols->data[c->short_data_idx].name;
        if(!cname)continue;
        int callee=cir_name_index_lookup(m,ipra_htab,ipra_hcap,cname);
        /* Exact lowered direct-call dependency, not source-name similarity.
         * The original DFS order is unchanged. Publish any earlier queued
         * callee's clobbers before the original attachment reads them. */
        if(callee>=0&&nready)
          for(unsigned qi=0;qi<nready;++qi)if(ready[qi].serial==(size_t)callee){
            if(ready_trace)fprintf(stderr,"AIR_READY_BATCH dependency=1\n");
            cir_flush_ready(ready,&nready,ready_trace,&ready_ipra);
            break;
          }
        if(callee>=0&&ipra_valid[callee]){
          c->ipra_valid=1;
          c->ipra_clob_gpr=ipra_gpr[callee];
          c->ipra_clob_xmm=ipra_xmm[callee];
          ipra_attached++;
        }
      }
    }
    int compiled=0;
    if((loop_forward||(dominated_facts&&!s.f.ncalls&&s.f.nb>=3&&s.f.nb<=AIR_CFG_MAX_BLOCKS&&s.f.nv<=AIR_DF_VALUES))&&!s.src->ms_abi&&s.f.is_aot&&
       s.f.nb<=AIR_LF_MAX_BLOCKS-2&&s.f.nv<=AIR_LF_VALUES&&
       c23_passes_safe(s.src,options,false,false)){
      if(nready)cir_flush_ready(ready,&nready,ready_trace,&ready_ipra);
      AirLoopForward lfplan; AirFunction trial;
      AirDominatedFacts facts;
      unsigned fields=0,reads=0,threads=0;
      /* These two matchers still use slot identities. Analyze an isolated
       * copy and keep the original SSA graph for every declined trial. */
      bool direct=s.f.ssa_mode;
      bool cloned=direct&&air_function_clone(&s.f,&trial);
      const AirFunction *input=direct?(cloned&&air_ssa_expand_edges(&trial)?&trial:NULL):&s.f;
      bool dominated=input&&dominated_facts&&air_df_analyze(input,&facts);
      bool forward=input&&!dominated&&loop_forward&&air_loop_forward_plan(input,&lfplan);
      if((forward||dominated)&&(cloned||air_function_clone(&s.f,&trial))){
        trial.x64_opt_flags=s.f.x64_opt_flags;
        trial.x64_icache_entry_align=s.f.x64_icache_entry_align;
        air_function_restore_trial_features(&trial,&s.f);
        trial.x64_opt_stats=s.f.x64_opt_stats;
        AirX64OptStats saved={0};
        if(trial.x64_opt_stats)saved=*trial.x64_opt_stats;
        if(forward?air_loop_forward_apply(&trial,&lfplan):air_df_apply(&trial,&facts,&fields,&reads,&threads)){
          AirMachineCode tc={0};AirRelocs tr={0};
          /* For small functions the C adapter uses its existing virtual-home
           * allocator. Do not invent a source identity or change the global
           * AirCross size gate to force experimental allocator activation. */
          AirCrossRequest trial_req=request;
          compiled=simd?air_compile_cross_simd(&trial,&tc,&tr,NULL,sources?&trial_req:NULL):
                   sources?air_compile_cross(&trial,&tc,&tr,NULL,&trial_req):
                           air_compile_detailed(air_target,&trial,&tc,&tr,NULL);
          if(compiled&&sources)request=trial_req;
          if(compiled){
            code=tc;rel=tr;s.f.x64_frame_base_disp=trial.x64_frame_base_disp;
            s.f.x64_clob_valid=trial.x64_clob_valid;
            s.f.x64_clob_gpr=trial.x64_clob_gpr;
            s.f.x64_clob_xmm=trial.x64_clob_xmm;
            if(dominated&&options->opt_stats)
              fprintf(out,"\t# AIR dominated facts %s: branches=%u fields=%u loads=%u threads=%u\n",
                  s.src->name,(unsigned)__builtin_popcountll(facts.fold),fields,reads,threads);
            if(forward&&cenv->loop_fwd_trace)
              fprintf(stderr,"loop-forward %s header=%u body=%u width=%u step=%lld reads=%u sext4=%d\n",
                  s.src->name,lfplan.head,lfplan.body_entry,lfplan.width,
                  (long long)lfplan.iv_step,lfplan.nreads,lfplan.iv_sext4);
          }else{air_machine_code_dispose(&tc);air_relocs_dispose(&tr);}
        }
        if(!compiled&&trial.x64_opt_stats)*trial.x64_opt_stats=saved;
        air_function_free(&trial);
      }else if(cloned)air_function_free(&trial);
    }
    uint32_t ready_reject=ready_enabled?cir_ready_function_rejections(
      ready_enabled,compiled,&s.f,s.src,s.placement!=NULL,regleaf.inst!=NULL,
      hazard_certs!=NULL,&s.source_hints,&s):CIR_READY_QUEUE_DISABLED;
    if(!ready_reject){
      CirReadyFunction *q=&ready[nready++];
      *q=(CirReadyFunction){.fn=s,.cross=request,.sources=sources,.serial=j,.stream=out,.simd=simd};
      if(s.f.source_hints)q->fn.f.source_hints=&q->fn.source_hints;
      if(s.f.x64_cfi)q->fn.f.x64_cfi_context=&q->fn;
      q->fn.shared_cir=NULL; /* lowering has completed; arena may be reset */
      q->fn.cur_shared_node=NULL;
      if(nready==CIR_READY_WIDTH)cir_flush_ready(ready,&nready,ready_trace,&ready_ipra);
      if(ipra_active)out=saved_out;
      continue; /* sole ownership of every lowered array moved into q */
    }
    if(nready)cir_flush_ready(ready,&nready,ready_trace,&ready_ipra);
    if(!compiled)compiled=simd?air_compile_cross_simd(&s.f,&code,&rel,&err,sources?&request:NULL):
                 sources?air_compile_cross(&s.f,&code,&rel,&err,&request):
                         air_compile_detailed(air_target,&s.f,&code,&rel,&err);
    if(sources&&cenv->cross_ssa_trace)
      fprintf(stderr,"cross %s applied=%d locals=%u phis=%u inputs=%u gvn=%u pre=%u licm=%u loads=%u splits=%u\n",
              s.src->name,request.applied,request.promoted,request.phis,request.inputs,
              request.reused,request.partial,request.licm_hoists,request.licm_loads,request.splits);
    if(sources&&cenv->cross_ssa_trace)
      fprintf(stderr,"cross-placement %s applied=%d exports=%u reads=%u rejected=%u steps=%u\n",
              s.src->name,request.applied,request.direct_exports,request.direct_reads,
              request.direct_rejected,request.placement_steps);
    if(sources&&request.allocate&&cenv->cross_ssa_trace)
      fprintf(stderr,"cross-alloc %s allocated=%d trivial=%u ranges=%u residents=%u merged=%u stack=%u copies=%u local=%u segments=%u frames=%u vars=%u\n",
              s.src->name,request.allocated,request.trivial,request.ranges,request.residents,
              request.merged,request.stack,request.copies,request.hole_local,
              request.hole_segments,request.hole_frames,request.hole_vars);
    free(sources);
    if(!compiled){
      air_pgo_hints_free(&pgo_hints);
      SrcLoc l=s.at;if(err.line)l.line=err.line;
      for(unsigned cn=0;cn<s.f.ncalls;++cn)
        if(s.f.calls[cn].musttail)fe_error(l,"musttail transfer in '%s' was not emitted: %s",s.src->name,err.message?err.message:"backend failure");
      fe_error(l,"CIR to AIR: %s: %s",s.src->name,err.message?err.message:"backend failure");
    }
    air_pgo_hints_free(&pgo_hints);
    if(options && options->opt_stats && s.target==CIR_TARGET_X86_64){
      fprintf(out,"\t# AIR x64 target %s: features=0x%08x\n",
              s.src->name,(unsigned)s.f.target_features);
      if(s.src->constant_dispatches||s.src->constant_tests)
        fprintf(out,"\t# AIR constant dispatch %s: sites=%u tests=%u\n",
                s.src->name,s.src->constant_dispatches,s.src->constant_tests);
      unsigned requested=s.f.x64_select;
      if(air_function_pair_keep_x_enabled(&s.f))requested|=AIR_X64_SELECT_PAIR_KEEP_X;
      if(air_function_pair_tile_enabled(&s.f))requested|=AIR_X64_SELECT_PAIR_TILE;
      fprintf(out,"\t# AIR x64 selectors %s: requested=0x%x\n",s.src->name,requested);
    }
    if(s.dispatch_cfg&&(s.verbose_asm||options->opt_stats))
      fprintf(out,"\t# AIR dispatch CFG %s: blocks=%u values=%u vars=%u marks=%u\n",
                  s.src->name,s.f.nb,s.f.nv,s.f.nvars,s.f.nasms);
    if(s.f.x64_opt_stats){
      if(s.f.x64_opt_flags&AIR_X64_OPT_VIRTUAL_SSA)
        fprintf(out,"\t# AIR SSA %s: slots=%u folds=%u dead=%u\n",
                s.src->name,shared_stats.ssa_slots+s.ssa_homes,
                shared_stats.ssa_folds+s.ssa_forwarded,shared_stats.ssa_dead);
      if((s.f.x64_opt_flags&(AIR_X64_OPT_VIRTUAL_LICM|AIR_X64_OPT_PRIVATE_SCALE_LICM))||
         shared_stats.licm_hoists)
        fprintf(out,"\t# AIR LICM %s: hoists=%u\n",s.src->name,shared_stats.licm_hoists);
      if(air_function_vector_ssa_enabled(&s.f))
        fprintf(out,"\t# AIR vector-ssa %s: homes=%u forwards=%u dead=%u reg-phis=%u\n",
                s.src->name,shared_stats.vssa_homes,shared_stats.vssa_forwards,
                shared_stats.vssa_copies_dead,shared_stats.vssa_reg_phis);
      if(s.f.x64_opt_flags&AIR_X64_OPT_VAR_HOME_REUSE)
        fprintf(out,"\t# AIR var-home-reuse %s: additional=%u indirect-sources=%u candidate-targets=%u\n",
                s.src->name,shared_stats.home_reused,shared_stats.home_indirect_sources,
                shared_stats.home_indirect_targets);
      if(s.f.x64_opt_flags&AIR_X64_OPT_GRAPH_REGALLOC)
        fprintf(out,"\t# AIR graph-regalloc %s: %s (%u of %u functions) merges=%u home-defs=%u call-splits=%u max-degree=%u\n",
                s.src->name,
                shared_stats.graph_regalloc_done?"colored":"declined",
                shared_stats.graph_regalloc_done,shared_stats.graph_regalloc_tried,
                shared_stats.graph_merges,shared_stats.graph_home_defs,
                shared_stats.graph_call_splits,shared_stats.graph_max_degree);
      if(s.f.x64_opt_flags&AIR_X64_OPT_MULTI_ADDRESS)
        fprintf(out,"\t# AIR x64 multi-address %s: groups=%u uses=%u\n",s.src->name,
                shared_stats.multi_address_groups,shared_stats.multi_address_uses);
      if(s.f.x64_opt_flags&AIR_X64_OPT_REMAT)
        fprintf(out,"\t# AIR remat %s: values=%u spill_slots=%u\n",s.src->name,
                shared_stats.remat_values,shared_stats.spill_slots);
      if(s.f.x64_opt_flags&AIR_X64_OPT_CFG_THREAD)
        fprintf(out,"\t# AIR cfg-thread %s: edges=%u blocks=%u\n",s.src->name,
                shared_stats.cfg_threads,shared_stats.cfg_blocks);
      if(shared_stats.source_blocks_moved&&options->opt_stats)
        fprintf(out,"\t# AIR source heat %s: moved=%u inverted=%u\n",s.src->name,
                shared_stats.source_blocks_moved,shared_stats.source_inverted);
      if(((s.f.x64_opt_flags&AIR_X64_OPT_ICACHE_LAYOUT)||
          air_function_feature_enabled(&s.f,AIR_OPT_FEATURE_X64_BUCKET_LAYOUT))&&options->opt_stats)
        fprintf(out,"\t# AIR icache %s: moved=%u aligned=%u pad_bytes=%u fallthroughs=%u->%u"
                " lines=%.1f->%.1f btb=%u->%u moves=%u extra_jmps=%u inverted=%u\n",
                s.src->name,shared_stats.pgo_blocks_moved,shared_stats.icache_aligned,
                shared_stats.icache_pad_bytes,shared_stats.icache_fallthroughs_before,
                shared_stats.icache_fallthroughs,shared_stats.icache_line_cost_before,
                shared_stats.icache_line_cost,shared_stats.icache_btb_before,
                shared_stats.icache_btb,shared_stats.icache_btb_moves,
                shared_stats.pgo_extra_jmps,shared_stats.pgo_branch_inverted);
      if(options->opt_stats)
        fprintf(out,"\t# AIR x64 %s: spill_slots=%u remat_values=%u\n",s.src->name,
                shared_stats.spill_slots,shared_stats.remat_values);
    }
    if(opt_report_fp){
      fprintf(opt_report_fp,
              "{\"fn\":\"%s\",\"blocks\":%u,\"values\":%u,\"code_bytes\":%u,"
              "\"spills\":%u,\"remats\":%u,\"pgo_matched\":%d,\"pgo_entry\":%llu,"
              "\"pgo_switch_auto\":%d,\"cold_section\":%d,"
              "\"icache_aligned\":%u,\"icache_pad\":%u}\n",
              s.src->name,s.f.nb,s.f.nv,(unsigned)code.size,
              shared_stats.spill_slots,shared_stats.remat_values,
              fn_pgo_matched?1:0,(unsigned long long)fn_pgo_entry,
              fn_pgo_sw_auto?1:0,s.cold_text?1:0,
              shared_stats.icache_aligned,shared_stats.icache_pad_bytes);
    }
    if(ipra_active&&ipra_elig[j]&&s.f.x64_clob_valid){
      ipra_valid[j]=1;
      ipra_gpr[j]=s.f.x64_clob_gpr;
      ipra_xmm[j]=s.f.x64_clob_xmm;
      ipra_recorded++;
    }
    function_output(out,&s,&code,&rel,j);
    if(pgo_pop_sym)s.symbols->len--;
    air_machine_code_dispose(&code);air_relocs_dispose(&rel);
    }
    if(ipra_active){
      if(fclose(out))fe_error((SrcLoc){0},"cannot finish IPRA function assembly stream");
      out=saved_out;
    }
    cir_dispose_lowered_fn(&s);
    free(regleaf.inst);
    if(hazard_certs){
      for(unsigned bi=0;bi<s.f.nb;bi++)air_cir_hazard_certificate_dispose(&hazard_certs[bi]);
      free(hazard_certs);
    }
  }
  if(nready)cir_flush_ready(ready,&nready,ready_trace,&ready_ipra);
  free(ready);
  if(ipra_active){
    for(size_t oi=0;oi<m->len;oi++){
      size_t j=fn_layout?fnplan.order[oi]:oi;
      if(parts){
        if(!air_ias_stream_join(object,cir_object_pos(out),&parts[j]))
          fe_error((SrcLoc){0},"cannot flush IPRA object fragments");
        air_ias_stream_dispose(&parts[j]);
      }
      if(ipra_bufs[j]&&ipra_lens[j]){
        if(fwrite(ipra_bufs[j],1,ipra_lens[j],out)!=ipra_lens[j])
          fe_error((SrcLoc){0},"cannot flush IPRA function assembly");
      }
      free(ipra_bufs[j]);
    }
    if(cenv->ipra_trace&&(ipra_recorded||ipra_attached))
      fprintf(stderr,"AIR_IPRA_TRACE recorded=%u attached=%u\n",ipra_recorded,ipra_attached);
  }
  free(parts);free(ipra_order);free(ipra_htab);free(ipra_elig);free(ipra_valid);
  free(ipra_gpr);free(ipra_xmm);free(ipra_bufs);free(ipra_lens);
  if(opt_report_fp&&opt_report_fp!=stderr)fclose(opt_report_fp);
  if(fn_layout)air_fn_layout_plan_dispose(&fnplan);
  cir_callee_effects_dispose(&callee_eff);
  air_cir_free(&shared_cir);
  if(wasm_target){
    WasmSigCtx ctx={.names=&names,.fns=wasm_fns,.nfns=wasm_nfns};
    AirWasmCallSig *types=NULL;
    unsigned ntypes=0, captypes=0;
    /* Every function signature first, then every call signature, so the
       emitter can dedupe against the same list the module writes. */
    for(unsigned u=0;u<wasm_nfns;u++){
      AirFunction *f=&wasm_fns[u].f;
      AirType params[16];
      if(f->argc>16)fe_error((SrcLoc){0},"C23 to Wasm: %s has too many parameters",wasm_fns[u].name);
      for(unsigned j=0;j<(unsigned)f->argc;j++)params[j]=(f->param_f64&&f->param_f64[j])?AIR_F64:AIR_I64;
          AirWasmCallSig sig={(unsigned)f->argc,params,wasm_ret_type(f)};
      wasm_type_add(&types,&ntypes,&captypes,&sig);
    }
    for(unsigned u=0;u<wasm_nfns;u++){
      AirFunction *f=&wasm_fns[u].f;
      for(unsigned q=0;q<f->nv;q++)if(f->v[q].op==AIR_CALL){
        AirWasmCallSig sig={0};
        if(wasm_call_signature(&ctx,f,q,&f->calls[f->v[q].aux],&sig))
          wasm_type_add(&types,&ntypes,&captypes,&sig);
      }
    }
    if(!air_wasm_module_set_types(&wasm_module,types,ntypes))
      fe_error((SrcLoc){0},"C23 to Wasm: cannot retain module types");
    /* Every call target that is not defined in this TU becomes a function
       import; its symbol index precedes the defined slots. */
    unsigned frame_sym=symbol(&names,"__air_frame_cell",false);
    (void)frame_sym;
    unsigned *import_of_sym=names.len?malloc(names.len*sizeof *import_of_sym):NULL;
    if(names.len&&!import_of_sym)
      fe_error((SrcLoc){0},"C23 to Wasm: out of memory for imports");
    for(unsigned i=0;i<names.len;i++)import_of_sym[i]=UINT_MAX;
    unsigned nimports=0;
    for(unsigned u=0;u<wasm_nfns;u++){
      AirFunction *f=&wasm_fns[u].f;
      for(unsigned q=0;q<f->nv;q++)if(f->v[q].op==AIR_CALL){
        unsigned a=f->v[q].a;
        if(a>=f->nv||f->v[a].op!=AIR_IMM||f->v[a].imm<(uint64_t)AIR_WASM_GUEST_ADDR_BASE)continue;
        unsigned sid=(unsigned)(f->v[a].imm-AIR_WASM_GUEST_ADDR_BASE);
        if(sid>=names.len||import_of_sym[sid]!=UINT_MAX)continue;
        if(wasm_find_retained(wasm_fns,wasm_nfns,names.data[sid].name))continue;
        AirWasmCallSig sig={0};
        if(!wasm_call_signature(&ctx,f,q,&f->calls[f->v[q].aux],&sig))continue;
        unsigned ti=wasm_type_find(types,ntypes,&sig);
        if(ti==UINT_MAX)
          fe_error((SrcLoc){0},"C23 to Wasm: import signature is missing from the module type list");
        unsigned imp=air_wasm_module_add_import(&wasm_module,"env",names.data[sid].name,ti);
        if(imp==UINT32_MAX)
          fe_error((SrcLoc){0},"C23 to Wasm: cannot add function import");
        import_of_sym[sid]=imp;
        nimports++;
      }
    }
    if(wasm_object){
      unsigned leading=nimports+(wasm_wasi?1u:0u);
      for(unsigned u=0;u<wasm_nfns;u++){
        AirFunction *f=&wasm_fns[u].f;
        for(unsigned q=0;q<f->nv;q++)
          if(f->v[q].op==AIR_IMM&&f->v[q].symbol_kind==AIR_SYMBOL_WASM_TABLE){
            unsigned sid=f->v[q].symbol_id;
            if(!air_wasm_module_add_table_func(&wasm_module,leading+1u+sid))
              fe_error((SrcLoc){0},"C23 to Wasm: cannot retain table function");
          }
      }
    }
    for(unsigned u=0;u<wasm_nfns;u++)
      wasm_emit_body(&wasm_fns[u],&wasm_module,&wasm_data,&names,wasm_wasi,
                     wasm_object,&ctx,types,ntypes,nimports,import_of_sym);
    free(import_of_sym);
    /* Bodies stay alive until every call is resolved (a later caller reads
       an earlier callee's signature). */
    for(unsigned u=0;u<wasm_nfns;u++){
      AirFunction *wf=&wasm_fns[u].f;
      free(wf->v);free(wf->block);free(wf->vars);free(wf->calls);free(wf->call_args);
      free(wf->param_f64);free(wf->param_restrict);free((void *)wf->param_stack);free(wf->switches);
      free(wf->switch_cases);free(wf->asms);free(wf->obj_facts);free(wf->call_effects);
    }
    for(unsigned t=0;t<ntypes;t++)free((void *)types[t].params);
    free(types);
  }
  free(wasm_fns);
  if(wasm_target){
    const char *werr=wasm_object?air_wasm_module_finish_object(&wasm_module,out)
                                :air_wasm_module_finish(&wasm_module,out);
    if(werr)fe_error((SrcLoc){0},"%s",werr);
    air_wasm_module_free(&wasm_module);
    free(names.local_data);free(names.slots);free(names.data);free(debug_files.paths.data);
    return;
  }
  for(unsigned i=0;i<names.len;i++)cir_emit_symbol_visibility(out,m,names.data[i].name);
  for(unsigned i=0;i<names.len;i++)if(names.data[i].cell) {
    if(options&&options->data_sections)
      fprintf(out,"\t.section .data.rel.ro.local.air.%u,\"aw\",@progbits\n",i);
    else fputs("\t.section .data.rel.ro.local,\"aw\",@progbits\n",out);
    fprintf(out,"\t.p2align 3\n.Lair_cir_slot_%u:\n\t.quad ",i);
    quoted(out,names.data[i].name);fputc('\n',out);
  }
  if(pgo_trace&&(pgo_use_loaded||npgo_recs))
    fprintf(stderr,"AIR_PGO_TRACE gen=%u matched=%u missed=%u icache_switch_auto=%u\n",
            npgo_recs,pgo_matched,pgo_missed,pgo_sw_enabled);
  if(npgo_recs>0&&!wasm_target){
    fputs("\t.bss\n\t.p2align 3\n",out);
    for(unsigned pi=0;pi<npgo_recs;pi++)
      fprintf(out,"%s:\n\t.zero %zu\n",pgo_recs[pi].cnt_sym,(size_t)pgo_recs[pi].nblocks*8u);
    fputs("\t.section .rodata\n",out);
    fputs(".Lair_pgo_path:\n",out);
    cir_emit_pgo_cstr(out,options->pgo_gen_path);
    for(unsigned pi=0;pi<npgo_recs;pi++){
      fprintf(out,".Lair_pgo_str_%u:\n",pi);
      cir_emit_pgo_cstr(out,pgo_recs[pi].name);
    }
    fputs("\t.section __air_pgo_recs,\"aw\",@progbits\n\t.p2align 3\n",out);
    for(unsigned pi=0;pi<npgo_recs;pi++){
      fprintf(out,"\t.quad .Lair_pgo_str_%u\n"
                  "\t.quad %llu\n"
                  "\t.quad %u\n"
                  "\t.quad %s\n"
                  "\t.quad %llu\n"
                  "\t.quad .Lair_pgo_path\n",
              pi,(unsigned long long)pgo_recs[pi].cfg_hash,
              pgo_recs[pi].nblocks,pgo_recs[pi].cnt_sym,
              (unsigned long long)options->pgo_build_id);
    }
  }
  free(pgo_recs);
  air_pgo_profile_free(&pgo_prof);
  if(wide_helper)emit_wide_divmod(out,options->async_unwind);
  cir_emit_links(out,m);
  fputs("\t.section .note.GNU-stack,\"\",@progbits\n",out);free(names.local_data);free(names.slots);free(names.data);free(debug_files.paths.data);
  if(direct_proof)*direct_proof=proof;
  else if(verify_placement){
    if(fclose(out))fe_error((SrcLoc){0},"cannot finish assembly placement stream");
    if(proof)verify_placement_stream(verified_text,verified_len,proof);
    if(fwrite(verified_text,1,verified_len,destination)!=verified_len)
      fe_error((SrcLoc){0},"cannot write verified assembly");
    free(verified_text);
  }else if(proof)fe_error(proof->loc,"inline assembler placement was not staged for verification");
}

/* --air-skip-verify trusts the shape of compiler-produced CIR; it does not
   authorize unsupported source ABI semantics. The function verifier also
   enforces MS entry introspection and GNU setjmp/variably-sized-frame
   restrictions. Keep these rare functions checked before emission without
   requiring an instruction scan of ordinary trusted functions. */
static void verify_cir_for_air(const CirModule *m,const CirOptions *options){
  if(!options||!options->air_skip_verify){
    cir_verify(m);
    return;
  }
  for(size_t j=0;j<m->len;j++){
    const CirFn *f=m->fns[j];
    if(f->ms_abi||f->gnu_setjmp)cir_verify_function(f);
  }
}

void cir_emit_air(FILE *out,const CirModule *m,const CirOptions *options){
  verify_cir_for_air(m,options);
  /* Direct callers did not pass through the raw translator. In particular,
     we cannot distinguish user file asm from generated x87 helpers here. */
  emit_verified_air(out,m,options,false,NULL,NULL);
}

static bool requires_sysv_short_quad(CirType t){
  return t.kind==CIR_FLOAT&&(t.bits==16||t.bits==128);
}

#include "cir_specialize.inc"
#include "cir_inline.inc"
#include "cir_scrub_unreachable.inc"
#include "cir_private_snapshot.inc"
#if AIR_EXPERIMENTAL_C_OUTPUT_INLINE
#include "cir_output_inline.inc"
#endif

static bool prepare_cir_for_air(CirModule *m,const CirOptions *options,bool *no_source_file_asm,bool **touched_out){
  verify_cir_for_air(m,options);
  bool *touched=m->len?fe_alloc(m->len*sizeof(*touched)):NULL;
  *touched_out=touched;
  if(options->target!=CIR_TARGET_X86_64||options->no_sse)
    for(size_t f=0;f<m->len;f++){
      const CirFn *fn=m->fns[f];
      if(requires_sysv_short_quad(fn->result))
        fe_error(fn->loc,"16-bit floating and binary128 returns require native x86-64 SysV SSE");
      for(size_t p=0;p<fn->nparams;p++)if(requires_sysv_short_quad(fn->params[p]))
        fe_error(fn->loc,"16-bit floating and binary128 arguments require native x86-64 SysV SSE");
      for(size_t b=0;b<fn->len;b++)for(size_t n=0;n<fn->blocks[b].len;n++){
        const CirInst *i=&fn->blocks[b].inst[n];
        if(requires_sysv_short_quad(i->type)||
           (i->op==CIR_VA_ARG&&i->va_type&&requires_sysv_short_quad(*i->va_type)))
          fe_error(i->loc,"16-bit floating and binary128 operations require native x86-64 SysV SSE");
        const CirType *at=cir_arg_types(i);
        if(at)for(size_t a=0;a<cir_nargs(i);a++)if(requires_sysv_short_quad(at[a]))
          fe_error(i->loc,"16-bit floating and binary128 arguments require native x86-64 SysV SSE");
      }
    }
  if(options->no_x87)for(size_t f=0;f<m->len;f++){
    CirFn *fn=m->fns[f];
    bool non_x64=options->target!=CIR_TARGET_X86_64;
    if(fn->result.kind==CIR_FLOAT&&fn->result.bits==80)
      fe_error((SrcLoc){0},non_x64?"long double return is not supported for this target (%s)":"x87 return disabled for %s",fn->name);
    for(size_t p=0;p<fn->nparams;p++)if(fn->params[p].kind==CIR_FLOAT&&fn->params[p].bits==80)
      fe_error((SrcLoc){0},non_x64?"long double argument is not supported for this target (%s)":"x87 argument disabled for %s",fn->name);
    for(size_t b=0;b<fn->len;b++)for(size_t j=0;j<fn->blocks[b].len;j++){
      const CirInst *i=&fn->blocks[b].inst[j];
      if(i->type.kind==CIR_FLOAT&&i->type.bits==80)
        fe_error(i->loc,non_x64?"long double operation is not supported for this target":"x87 operation requires a disabled register file");
      const CirType *at=cir_arg_types(i);
      if(at)for(size_t n=0;n<cir_nargs(i);n++)if(at[n].kind==CIR_FLOAT&&at[n].bits==80)
        fe_error(i->loc,non_x64?"long double argument is not supported for this target":"x87 argument requires a disabled register file");
    }
  }
  /* Capture the raw module's assembler presence before x87 adds trusted
     helper text. Do not expose this attestation in the direct API. */
  *no_source_file_asm=!m->file_asm.len;
  bool changed=false;
  bool is_wasm=options&&(options->target==CIR_TARGET_WASM32||options->target==CIR_TARGET_WASM64);
  if(options&&options->scoped_mem2reg&&!options->async_unwind){
    if(!is_wasm&&options->target==CIR_TARGET_X86_64&&!m->lto&&!m->file_asm.len){
#if AIR_EXPERIMENTAL_C_OUTPUT_INLINE
      changed|=cir_specialize_module(m,&touched,options);
#else
      changed|=cir_specialize_module(m,&touched);
#endif
      *touched_out=touched;
    }
    const AirFeatures *sroa=!is_wasm&&options->features_valid&&options->target==CIR_TARGET_X86_64&&!m->lto
      ? &options->features : NULL;
    bool inlined=false;
    if(m->inline_small){
      bool allow_local_global=!is_wasm&&options->target==CIR_TARGET_X86_64&&
                              !m->lto&&!m->file_asm.len&&options->tls_exec_mode>=1;
      inlined=cir_inline_module(m,touched,options->large_dispatch_leaves,
        options->schedule!=CIR_SCHEDULE_FAST&&air_features_test(sroa,AIR_OPT_FEATURE_C_DIRECT_SCALAR_HOMES),
        options->target==CIR_TARGET_WASM32?32u:64u,allow_local_global);
      changed|=inlined;
    }
    if(options->target==CIR_TARGET_X86_64 && !m->lto &&
       !m->file_asm.len && !options->pgo_gen_path && !options->pgo_use_path &&
       options->schedule!=CIR_SCHEDULE_FAST)
      for(size_t j=0;j<m->len;j++){
        unsigned n=cir_scalarize_word_copies(m->fns[j]);
        if(options->private_scalar_snapshot)n+=cir_private_snapshot(m->fns[j]);
        if(n){changed=true;if(touched)touched[j]=true;
          if(cir_air_env()->sroa_trace)fprintf(stderr,"private-snapshot %s n=%u\n",m->fns[j]->name,n);}
      }
    /* Inlining helper calls like f(&p) can eliminate the only address-taken use
     * of a caller local, leaving pure full-width direct loads/stores. Clear
     * stale AST CIR_LOCAL_ADDR_TAKEN flags so mem2reg and store forwarding see it. */
    for(size_t fi=0;fi<m->len;fi++){
      CirFn *fn=m->fns[fi];
      if(!fn||!fn->len||!fn->next_id||fn->next_id>262144)continue;
      bool any_taken=false;
      if(cir_frame_address_escapes(fn))continue;
      for(size_t b=0;b<fn->len;b++){
        const CirBlock *bb=&fn->blocks[b];
        for(size_t k=0;k<bb->len;k++){
          const CirInst *i=&bb->inst[k];
          if(i->op==CIR_LOCAL&&(i->subop&CIR_LOCAL_ADDR_TAKEN)&&
             (i->imm==1||i->imm==2||i->imm==4||i->imm==8))
            any_taken=true;
        }
      }
      if(!any_taken)continue;
      size_t n=(size_t)fn->next_id+1u;
      uint8_t *lsize=calloc(n,1);
      if(!lsize)continue;
      for(size_t b=0;b<fn->len;b++){
        const CirBlock *bb=&fn->blocks[b];
        for(size_t k=0;k<bb->len;k++){
          const CirInst *i=&bb->inst[k];
          if(i->op==CIR_LOCAL&&i->id&&i->id<n&&(i->subop&CIR_LOCAL_ADDR_TAKEN)&&
             (i->imm==1||i->imm==2||i->imm==4||i->imm==8))
            lsize[i->id]=(uint8_t)i->imm;
        }
      }
      for(size_t b=0;b<fn->len;b++){
        const CirBlock *bb=&fn->blocks[b];
        for(size_t k=0;k<bb->len;k++){
          const CirInst *i=&bb->inst[k];
          if(i->a&&i->a<n&&lsize[i->a]){
            if((i->op!=CIR_LOAD&&i->op!=CIR_STORE)||
               (i->type.flags&(CIR_VOLATILE|CIR_ATOMIC|CIR_SEG_MASK))||
               i->type.size!=lsize[i->a])
              lsize[i->a]=0;
          }
          if(i->b&&i->b<n)lsize[i->b]=0;
          if(i->op==CIR_SELECT&&i->yes&&i->yes<n)lsize[i->yes]=0;
          for(size_t a=0;a<cir_nargs(i);a++){
            CirId arg=cir_arg(i,a);
            if(arg&&arg<n)lsize[arg]=0;
          }
          const CirAsm *ca=cir_assembly(i);
          if(ca)for(size_t a=0;a<ca->nops;a++){
            if(ca->ops[a].address&&ca->ops[a].address<n)lsize[ca->ops[a].address]=0;
            if(ca->ops[a].value&&ca->ops[a].value<n)lsize[ca->ops[a].value]=0;
          }
        }
      }
      for(size_t b=0;b<fn->len;b++){
        CirBlock *bb=&fn->blocks[b];
        for(size_t k=0;k<bb->len;k++){
          CirInst *i=&bb->inst[k];
          if(i->op==CIR_LOCAL&&i->id&&i->id<n&&lsize[i->id]){
            i->subop=(uint8_t)((i->subop&~CIR_LOCAL_ADDR_TAKEN)|CIR_LOCAL_NO_ESCAPE);
          }
        }
      }
      free(lsize);
    }
    /* Fold constant args/branches exposed by inlining across all targets and
     * -O2/-O3, plus dominating load forwarding at -O3 on native targets. */
    if(inlined||(options&&options->heavy&&!is_wasm)){
      bool want_dom_loads=!is_wasm&&options&&options->heavy&&!options->aggressive_aot;
      for(size_t fi=0;fi<m->len;fi++){
        CirFn *fn=m->fns[fi];
        if(!fn||fn->noipa||!fn->len||!fn->next_id||fn->next_id>65536)continue;
        bool do_fold=(inlined&&touched&&touched[fi]&&fn->len<=4096)||
                     (!is_wasm&&options->heavy&&fn->len>=2&&fn->len<=1024);
        if(do_fold&&cir_spec_fold_fn(fn)){
          changed=true;
          if(touched&&fi<m->len)touched[fi]=true;
        }
        if(want_dom_loads&&fn->len>=2&&fn->len<=1024&&cir_spec_forward_dom_loads(fn)){
          changed=true;
          if(touched&&fi<m->len)touched[fi]=true;
        }
      }
    }
    if(!is_wasm)
      changed|=cir_sroa_module(m,touched,
        air_features_test(sroa,AIR_OPT_FEATURE_C_SROA_COPY_OUT),
        air_features_test(sroa,AIR_OPT_FEATURE_C_SROA_SNAPSHOT),
        options->large_dispatch_slots&&options->indirect_mem2reg&&
          air_features_test(sroa,AIR_OPT_FEATURE_WIDE_FLOW),options->sroa_ssa_copy_out);
  }
  if(changed&&touched&&options->target==CIR_TARGET_X86_64&&!m->lto&&!m->file_asm.len&&
     !options->debug_input&&!options->async_unwind&&!options->pgo_gen_path&&!options->pgo_use_path){
    uint8_t sm=cir_air_env()->scrub_mode;
    if(sm?(sm==2):air_features_test(&options->features,AIR_OPT_FEATURE_C_SCRUB_UNREACHABLE)){
      unsigned blocks=0;
      for(size_t k=0;k<m->len;k++)if(touched[k])blocks+=cir_scrub_unreachable(m->fns[k]);
      if(cir_air_env()->post_cleanup_trace)fprintf(stderr,"POST_SCRUB blocks=%u\n",blocks);
    }
  }
  changed|=cir_lower_x87(m,touched);
  return changed;
}

/* Failed emission must not leave a truncated artifact. The exit-time hook
   covers fe_error() raised deep inside an emitter; every successful return
   clears the path after flushing the stream. */
static const char *pending_output;
static void discard_pending_output(void){ if(pending_output) remove(pending_output); }
static void begin_output(const char *path){
  static int registered;
  if(!registered){
    if(atexit(discard_pending_output))
      fe_error((SrcLoc){0},"cannot register output cleanup");
    registered=1;
  }
  pending_output=path;
}
static void finish_output(void){ pending_output=NULL; }
static void fail_output(FILE *out,const char *path){
  if(out&&out!=stdout)fclose(out);
  if(strcmp(path,"-")!=0)remove(path);
  pending_output=NULL;
}

static void recheck_rewritten(const CirModule *m,const CirOptions *options,bool rewritten,bool *touched){
  /* The passes leave module tables intact. When available, use the change
     set to verify only rewritten functions. */
  if(rewritten){
    if(touched){
      if(!options->air_skip_verify)
        for(size_t k=0;k<m->len;k++)if(touched[k])cir_verify_function(m->fns[k]);
    }else cir_verify(m);
  }
  free(touched);
}

static FILE *emit_prepared_file(FILE *out,const char *path,const CirModule *m,
                                const CirOptions *options,bool no_source_file_asm){
  if(out!=stdout)begin_output(path);
  emit_verified_air(out,m,options,no_source_file_asm,NULL,NULL);
  if(out!=stdout){
    if(fflush(out)){ fail_output(out,path); fe_error((SrcLoc){0},"output write failed"); }
    finish_output();
  }
  return out;
}

FILE *cir_compile_air(CirModule *m,const CirOptions *options,const char *path){
  bool no_source_file_asm=false;
  bool *touched=NULL;
  bool rewritten=prepare_cir_for_air(m,options,&no_source_file_asm,&touched);
  FILE *out=fe_open_output(path);
  recheck_rewritten(m,options,rewritten,touched);
  return emit_prepared_file(out,path,m,options,no_source_file_asm);
}

/* The scalar wire format has a numbered word-argument ABI, with neither
 * linker symbols nor native addresses. Admit only code whose C storage
 * can be represented by the existing proven private-local promotion. */
static bool airbc_scalar_type(CirType t){
  return t.kind==CIR_INT&&t.bits&&t.bits<=64&&!(t.flags&~(CIR_UNSIGNED|CIR_BOOL));
}
static bool airbc_scalar_word(CirType t){
  return airbc_scalar_type(t)&&t.bits==64;
}
static bool airbc_same_word(CirType a,CirType b){
  return airbc_scalar_word(a)&&airbc_scalar_word(b)&&uns(a)==uns(b);
}
static size_t airbc_find_function(const CirModule *m,const char *name){
  for(size_t i=0;i<m->len;i++)if(!strcmp(m->fns[i]->name,name))return i;
  return m->len;
}
static bool validate_airbc_cir(const CirModule *m,const CirFn *f){
  bool has_calls=false;
  if(f->variadic||f->has_alloca||f->gnu_setjmp||f->ms_abi||f->x64_isa||f->x64_vector_on||f->x64_vector_off||
     f->section||f->weak||f->retain)
    fe_error(f->loc,"C23 AIRBC requires a fixed scalar function without target attributes");
  if(!airbc_scalar_word(f->result))
    fe_error(f->loc,"C23 AIRBC requires a signed or unsigned 64-bit integer return");
  for(size_t p=0;p<f->nparams;p++)
    if(!airbc_scalar_word(f->params[p]))
      fe_error(f->loc,"C23 AIRBC requires signed or unsigned 64-bit integer parameters");
  for(size_t j=0;j<f->len;j++)for(size_t k=0;k<f->blocks[j].len;k++){
    const CirInst *i=&f->blocks[j].inst[k];
    switch(i->op){
    case CIR_LOCAL:case CIR_JUMP:case CIR_BRANCH:case CIR_RETURN:case CIR_UNREACHABLE:
      continue;
    case CIR_PARAM:case CIR_CONST:case CIR_LOAD:case CIR_STORE:case CIR_CAST:
    case CIR_ADD:case CIR_SUB:case CIR_MUL:case CIR_DIV:case CIR_MOD:
    case CIR_SHL:case CIR_SHR:case CIR_AND:case CIR_OR:case CIR_XOR:case CIR_NEG:case CIR_BNOT:
    case CIR_EQ:case CIR_NE:case CIR_LT:case CIR_LE:case CIR_GT:case CIR_GE:
      if(airbc_scalar_type(i->type))continue;
      fe_error(i->loc,"C23 AIRBC supports only plain scalar integer operations");
    case CIR_CALL:{
      if(!i->sym||i->a||cir_returns_twice(i)||cir_variadic(i)||cir_ms_abi(i)||
         (i->call_flags&CIR_CALL_NO_PROTOTYPE))
        fe_error(i->loc,"C23 AIRBC requires direct calls with fixed word prototypes");
      size_t which=airbc_find_function(m,i->sym);
      if(which==m->len)fe_error(i->loc,"C23 AIRBC unresolved internal function: %s",i->sym);
      const CirFn *to=m->fns[which];
      size_t nargs=cir_nargs(i);
      if(nargs!=to->nparams||!airbc_same_word(i->type,to->result))
        fe_error(i->loc,"C23 AIRBC call does not match the fixed prototype of %s",i->sym);
      const CirType *types=cir_arg_types(i);
      for(size_t n=0;n<nargs;n++)if(!types||!airbc_same_word(types[n],to->params[n]))
        fe_error(i->loc,"C23 AIRBC call does not match the fixed prototype of %s",i->sym);
      has_calls=true;
      continue;
    }
    default:
      fe_error(i->loc,"C23 AIRBC scalar output cannot represent this C operation");
    }
  }
  return has_calls;
}

static AirFunction lower_airbc_function(const CirModule *m,const CirFn *f,Names *names){
  /* Lifting unaliased C locals is required for the portable ABI at every
     optimization level. Do not initialize unproven locals or emit a host
     frame as a fallback. The bytecode encoder validates the final AIR. */
  Fn s={.src=f,.module=m,.target=CIR_TARGET_AIRBC,.symbols=names,
    .forward_local_stores=true,.scalar_mem2reg=true,.rematerialize_frame=true};
  translate(&s);
  if(s.f.frame_size)
    fe_error(f->loc,"C23 AIRBC cannot promote all local storage in %s to portable slots",f->name);
  /* CIR lowering may reuse a signed word as an unsigned one (e.g. C's
     zero literal stored in an unsigned local). The wire ABI has only word
     arguments. Recategorize both as the same word type after lowering:
     signed comparison, shift, division and extensions live on the ops. */
  for(unsigned i=0;i<s.f.nvars;i++)
    if(s.f.vars[i].type==AIR_I64)s.f.vars[i].type=AIR_U64;
  for(unsigned i=0;i<s.f.nv;i++)
    if(s.f.v[i].type==AIR_I64)s.f.v[i].type=AIR_U64;
  free(s.inline_local);free(s.dispatch_word);free(s.dispatch_raw_call);free(s.regword_local);free(s.vmem);free(s.values);free(s.blockmap);free(s.args);free(s.param_slot);free(s.param_abi);
  return s.f;
}
static void free_airbc_function(AirFunction *f){
  free(f->v);free(f->block);free(f->vars);free(f->param_f64);free(f->param_restrict);
  free(f->calls);free(f->call_args);free(f->obj_facts);free(f->call_effects);
}
static int cmp_airbc_fn(const void *a,const void *b){
  return strcmp((*(const CirFn *const *)a)->name,(*(const CirFn *const *)b)->name);
}
/* Duplicate names are rejected right after this sort, so ties are irrelevant. */
static inline int airbc_fn_less(const CirFn *a,const CirFn *b){
  return cmp_airbc_fn(&a,&b)<0;
}
AIR_DEFINE_SORT(cir_airbc_fn_sort,const CirFn *,airbc_fn_less)

FILE *cir_compile_airbc(const CirModule *m,const char *entry,const char *path){
  cir_verify(m);
  if(!m->len||m->len>AIR_SCALAR_BUNDLE_MAX_FUNCS||m->ndata||m->nlinks||m->file_asm.len)
    fe_error((SrcLoc){0},"C23 AIRBC requires 1..%u emitted functions, no global data, aliases, or file assembly",
      (unsigned)AIR_SCALAR_BUNDLE_MAX_FUNCS);
  if(m->len>1&&!entry)
    fe_error((SrcLoc){0},"select one emitted function with --airbc-entry=NAME");
  size_t pick=entry?airbc_find_function(m,entry):0;
  if(pick==m->len)fe_error((SrcLoc){0},"C23 AIRBC entry function not emitted: %s",entry);
  const CirFn *ordered[AIR_SCALAR_BUNDLE_MAX_FUNCS];
  ordered[0]=m->fns[pick];
  size_t count=1;
  bool use_bundle=m->len>1;
  for(size_t j=0;j<m->len;j++){
    if(j!=pick)ordered[count++]=m->fns[j];
    if(validate_airbc_cir(m,m->fns[j]))use_bundle=true;
  }
  if(count>1)cir_airbc_fn_sort(ordered+1,count-1);
  Names names={0};
  for(size_t j=0;j<count;j++)
    if(symbol(&names,ordered[j]->name,false)!=j)
      fe_error(ordered[j]->loc,"duplicate C23 AIRBC function: %s",ordered[j]->name);

  AirBytecodeBuffer buf={0};AirBytecodeError err={0};
  AirBytecodeStatus status;
  if(!use_bundle){
    AirFunction f=lower_airbc_function(m,ordered[0],&names);
    status=air_bytecode_encode(&f,&buf,&err);
    free_airbc_function(&f);
  }else{
    AirFunction *lowered=fe_alloc(count*sizeof *lowered);
    AirScalarBundleFn fns[AIR_SCALAR_BUNDLE_MAX_FUNCS];
    AirType params[AIR_SCALAR_BUNDLE_MAX_ARGS];
    for(size_t n=0;n<AIR_SCALAR_BUNDLE_MAX_ARGS;n++)params[n]=AIR_U64;
    size_t records=0;
    for(size_t j=0;j<count;j++){
      if(ordered[j]->nparams>AIR_SCALAR_BUNDLE_MAX_ARGS)
        fe_error(ordered[j]->loc,"C23 AIRBC bundle argument limit exceeded");
      AirFunction *f=&lowered[j];*f=lower_airbc_function(m,ordered[j],&names);
      records+=(size_t)f->nv+f->nb+f->nvars+f->ncalls+f->ncall_args+f->argc;
      if(records>AIR_SCALAR_BUNDLE_MAX_RECORDS)
        fe_error(ordered[j]->loc,"C23 AIRBC bundle record limit exceeded");
      fns[j]=(AirScalarBundleFn){.function=f,.arg_types=params,.ret_type=AIR_U64};
    }
    AirInterpretStatus why;
    AirScalarBundle *bundle=air_scalar_bundle_create(fns,count,&why);
    for(size_t j=0;j<count;j++)free_airbc_function(&lowered[j]);
    free(lowered);
    if(!bundle)fe_error(ordered[0]->loc,"C23 AIRBC bundle: %s",air_interpret_status_name(why));
    status=air_bytecode_bundle_encode(bundle,&buf,&err);
    air_scalar_bundle_free(bundle);
  }
  free(names.slots);free(names.data);
  if(status!=AIR_BYTECODE_OK)
    fe_error(ordered[0]->loc,"C23 AIRBC: %s: %s",ordered[0]->name,err.message?err.message:"bytecode encoding failed");
  FILE *out=!strcmp(path,"-")?stdout:fopen(path,"wb");
  if(!out)fe_error(ordered[0]->loc,"%s: %s",path,strerror(errno));
  if(out!=stdout)begin_output(path);
  if(fwrite(buf.bytes,1,buf.size,out)!=buf.size||(out!=stdout&&fflush(out))){
    air_bytecode_buffer_dispose(&buf);
    fail_output(out,path);
    fe_error(ordered[0]->loc,"cannot write AIRBC output: %s",path);
  }
  if(out!=stdout)finish_output();
  air_bytecode_buffer_dispose(&buf);
  return out;
}

FILE *cir_compile_air_object(CirModule *m,const CirOptions *options,
                             const char *input_name,const char *path){
  bool no_source_file_asm=false, *touched=NULL;
  bool rewritten=prepare_cir_for_air(m,options,&no_source_file_asm,&touched);
  recheck_rewritten(m,options,rewritten,touched);
  char *asm_text=NULL;size_t asm_len=0;
  FILE *asm_mem=open_memstream(&asm_text,&asm_len);
  if(!asm_mem)fe_error((SrcLoc){0},"cannot buffer AIR assembly for integrated assembler");
  PlacementMark *proof=NULL;
  AirIasStream stream={0};
  bool typed=options&&options->target==CIR_TARGET_X86_64&&!cir_air_env()->direct_obj_off;
  emit_verified_air(asm_mem,m,options,no_source_file_asm,&proof,typed?&stream:NULL);
  if(fclose(asm_mem)){free(asm_text);fe_error((SrcLoc){0},"cannot finalize AIR assembly buffer");}
  FILE *asm_in=fmemopen(asm_text,asm_len,"rb");
  if(!asm_in){free(asm_text);fe_error((SrcLoc){0},"cannot read AIR assembly buffer");}
  FILE *out=!strcmp(path,"-")?stdout:fopen(path,"wb");
  if(!out){fclose(asm_in);free(asm_text);fe_error((SrcLoc){0},"%s: %s",path,strerror(errno));}
  if(out!=stdout)begin_output(path);
  char reason[512]={0};
  const char *src_name=input_name?input_name:"<air>";
  unsigned ias_flags = options && options->target==CIR_TARGET_AARCH64 ? AIR_IAS_TARGET_AARCH64
                     : options && options->target==CIR_TARGET_RV64 ? AIR_IAS_TARGET_RV64 : 0;
  size_t count=0;
  for(PlacementMark *p=proof;p;p=p->next)++count;
  AirIasSpanProof *checks=count?fe_alloc(count*sizeof(*checks)):NULL;
  size_t i=0;
  for(PlacementMark *p=proof;p;p=p->next)
    checks[i++]=(AirIasSpanProof){p->serial,p->len,p->alignment,p->phase};
  int status=air_ias_assemble_stream(asm_in,stream.count?&stream:NULL,out,src_name,ias_flags,checks,count,reason,sizeof reason);
  if(cir_air_env()->direct_obj_trace)
    fprintf(stderr,"AIRCC_DIRECT_OBJECT events=%zu payload=%zu metadata=%zu\n",
            stream.count,stream.used,asm_len);
  air_ias_stream_dispose(&stream);
  fclose(asm_in);free(asm_text);
  if(status||(out!=stdout&&fflush(out))){
    fail_output(out,path);
    fe_error((SrcLoc){0},"%s: %s",
             status==1?"unsupported by the integrated assembler":"integrated assembly failed",
             *reason?reason:src_name);
  }
  if(out!=stdout)finish_output();
  return out;
}

FILE *cir_compile_wasm_module(CirModule *m,const CirOptions *options,const char *path){
  if(!options||(options->target!=CIR_TARGET_WASM64&&options->target!=CIR_TARGET_WASM32))
    fe_error((SrcLoc){0},"Wasm module output requires a Wasm target");
  bool no_source_file_asm=false, *touched=NULL;
  bool rewritten=prepare_cir_for_air(m,options,&no_source_file_asm,&touched);
  recheck_rewritten(m,options,rewritten,touched);
  FILE *out=!strcmp(path,"-")?stdout:fopen(path,"wb");
  if(!out)fe_error((SrcLoc){0},"%s: %s",path,strerror(errno));
  return emit_prepared_file(out,path,m,options,no_source_file_asm);
}
