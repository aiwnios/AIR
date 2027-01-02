#include <assert.h>
#include "private.h"
#include "air/atomic_rmw.h"
#include "air/block_aa.h"
#include "air/block_cfg.h"
#include "air/block_licm.h"
#include "air/block_loop_info.h"
#include "air/block_sccp.h"
#include "air/block_slp_f32.h"
#include "air/block_ssa.h"
#include "air/block_vectorize_counted.h"

enum { W_V128=0x7b, W_F64=0x7c, W_F32=0x7d, W_I64=0x7e, W_I32=0x7f, AIR_WASM_DEFAULT_ARGC=16 };
/* Standalone frame arena: frames grow down from the top. */
enum { AIR_WASM_FRAME_ARENA=65536, AIR_WASM_FRAME_TOP=1048576,
       AIR_WASM_FRAME_PAGES=17 };
typedef struct {
  uint8_t *p; size_t len, cap, set_end, set_op; unsigned set_id; int failed;
  /* Local copy propagation: alias[x] is a local whose current value equals
     x's, or x itself. Any write breaks the aliases that pointed to it. */
  unsigned *alias, nalias, last_local_id, last_local_op;
  unsigned pending_id, nargs; int pending;
  size_t last_local_len;
  int memory64;        /* memory index width for frame accesses */
  AirRelocs *relocs;   /* object-mode index relocations */
  unsigned frame_sym;  /* symbol for the frame allocator, UINT_MAX if none */
  int external_frame;  /* the frame allocator maintains the stack pointer */
} Wasm;

/* The resolved profile has exactly the public layout; keep one definition. */
typedef AirWasmRuntimeProfile ResolvedWasmProfile;

static ResolvedWasmProfile resolve_wasm_profile(const AirWasmJitOptions *poll) {
  const AirWasmRuntimeProfile *p = poll ? poll->profile : NULL;
  return (ResolvedWasmProfile){
    .fixed_word_argc = (p && (p->fixed_word_argc || p->call_signature))
                           ? p->fixed_word_argc : AIR_WASM_DEFAULT_ARGC,
    .import_module = (p && p->import_module) ? p->import_module : "env",
    .frame_cell_sym = (p && p->frame_cell_sym) ? p->frame_cell_sym : "__aiwn_frame_cell",
    .ffi_sym = (p && p->ffi_sym) ? p->ffi_sym : "__aiwn_ffi",
    .ffi_suspend_sym = (p && p->ffi_suspend_sym) ? p->ffi_suspend_sym : "__aiwn_ffi_suspend",
    .jit_call_sym = (p && p->jit_call_sym) ? p->jit_call_sym : "__aiwn_jit_call",
    .memory_sym = (p && p->memory_sym) ? p->memory_sym : "memory",
    .scratch_sym = (p && p->scratch_sym) ? p->scratch_sym : "__aiwn_scratch",
    .table_sym = (p && p->table_sym) ? p->table_sym : "__indirect_function_table",
    .table_index_sym = (p && p->table_index_sym) ? p->table_index_sym : "__aiwn_table_index",
    .exn_tag_sym = (p && p->exn_tag_sym) ? p->exn_tag_sym : "__aiwn_exn_tag",
    .bundle_import_base = (p && p->bundle_import_base) ? p->bundle_import_base : 5u,
    .bundle_call_trampoline_base = p ? p->bundle_call_trampoline_base : 0u,
    .object_relocs = p ? p->object_relocs : 0,
    .frame_cell_symbol = p ? p->frame_cell_symbol : UINT_MAX,
  };
}

static void raw_put(Wasm *w, unsigned byte) {
  if (w->failed) return;
  if (w->len == w->cap) {
    size_t n=w->cap ? w->cap*2 : 256;
    if (n>AIR_MAX_BYTES) { w->failed=1; return; }
    uint8_t *p=realloc(w->p,n);
    if (!p) { w->failed=1; return; }
    w->p=p; w->cap=n;
  }
  w->p[w->len++]=(uint8_t)byte;
}
static void raw_uleb(Wasm *w, unsigned n) {
  do { unsigned b=n&127; n>>=7; raw_put(w,b|(n?128:0)); } while (n);
}
/* A local.get is held back one instruction so that a following set/tee of
 * another local can be turned into an alias instead of a copy. Any real
 * instruction byte flushes it first. */
static void flush_pending(Wasm *w) {
  if (!w->pending) return;
  unsigned id=w->pending_id;
  w->pending=0;
  raw_put(w,0x20); raw_uleb(w,id);
  w->last_local_op=0x20; w->last_local_id=id; w->last_local_len=w->len;
}
static void local_reset(Wasm *w) {
  if (!w->alias) return;
  for (unsigned i=0;i<w->nalias;i++) w->alias[i]=i;
}

static void put(Wasm *w, unsigned byte) {
  flush_pending(w);
  raw_put(w,byte);
  /* A control instruction joins or leaves paths, so linear alias facts no
     longer hold (a latch can redefine a local read at a loop header). */
  if (w->alias && (byte==0x02 || byte==0x03 || byte==0x04 || byte==0x05 || byte==0x0b))
    local_reset(w);
}
static void uleb(Wasm *w, unsigned n) {
  do { unsigned b=n&127; n>>=7; put(w,b|(n?128:0)); } while (n);
}
static void iconst(Wasm *w, unsigned op, uint64_t n) {
  put(w,op);
  for (;;) {
    unsigned b=(unsigned)n&127;
    uint64_t tail=(n>>7)|((n>>63) ? (UINT64_MAX<<57) : 0);
    int end=(tail==0 && !(b&64)) || (tail==UINT64_MAX && (b&64));
    put(w,b|(end?0:128));
    if (end) break;
    n=tail;
  }
}
static size_t size_mark(Wasm *w) {
  size_t mark=w->len;
  for (int i=0;i<5;i++) put(w,0);
  return mark;
}
static void size_finish(Wasm *w,size_t mark) {
  if (w->failed) return;
  size_t n=w->len-mark-5;
  for (unsigned i=0;i<5;i++) { w->p[mark+i]=(n&127)|(i<4?128:0); n>>=7; }
}
static size_t section(Wasm *w,unsigned id) { put(w,id); return size_mark(w); }
static void name(Wasm *w,const char *s) {
  uleb(w,(unsigned)strlen(s));
  for (;*s;s++) put(w,(unsigned char)*s);
}
/* Fold only adjacent instructions: tee stores exactly the same local and
 * leaves its value on the stack. Never look backwards through operands, raw
 * immediates, relocation slots, or control boundaries. */
static unsigned local_alias(Wasm *w,unsigned id) {
  if (!w->alias || id>=w->nalias) return id;
  unsigned root=id;
  while (w->alias[root]!=root) root=w->alias[root];
  while (w->alias[id]!=root) { unsigned next=w->alias[id]; w->alias[id]=root; id=next; }
  return root;
}

/* Record that local id now holds source's value, breaking older aliases. */
static void local_rebind(Wasm *w,unsigned id,unsigned source) {
  if (!w->alias || id>=w->nalias) return;
  for (unsigned i=0;i<w->nalias;i++)
    if (i!=id && local_alias(w,i)==id) w->alias[i]=i;
  /* An out-of-range source is untracked; keep the chain indexable. */
  w->alias[id]=source<w->nalias?source:id;
}

static void local(Wasm *w,unsigned op,unsigned id) {
  unsigned raw=id;
  if (w->alias && op==0x20) id=local_alias(w,id);
  /* Elide redundant self-copies: local.get X; local.set X -> nop;
   * local.get X; local.tee X -> local.get X. */
  if (w->pending && w->pending_id==id) {
    if (op==0x21) { w->pending=0; return; }
    if (op==0x22) { return; }
  }
  if (w->pending) flush_pending(w);
  /* Fold set X; get X into tee X (the get disappears). Only adjacent bytes. */
  if (op==0x20 && w->set_end && w->len==w->set_end && w->set_id==raw && !w->failed) {
    w->p[w->set_op]=0x22; w->set_end=0;
    w->last_local_op=0x22; w->last_local_id=raw; w->last_local_len=w->len;
    return;
  }
  if (op==0x20) { w->pending=1; w->pending_id=id; return; }
  if (op==0x21 || op==0x22) {
    int adjacent_get=w->last_local_op==0x20 && w->len==w->last_local_len;
    local_rebind(w,id,adjacent_get?w->last_local_id:id);
  }
  size_t mark=w->len;
  put(w,op); uleb(w,id);
  if (op==0x21) { w->set_end=w->len; w->set_op=mark; w->set_id=id; }
  w->last_local_op=op; w->last_local_id=id; w->last_local_len=w->len;
}
/* Late-link start ABI: table64 plus a separate memory32 scratch page,
 * with the reserved i32 table index supplied by the runtime linker. */
static void wasm_import(Wasm *w,const char *mod,const char *sym,unsigned kind) {
  name(w,mod); name(w,sym); put(w,kind);
}
static void aux_start(Wasm *w) {
  size_t mark=size_mark(w);
  put(w,1); put(w,2); put(w,W_I64); /* index, growth delta */
  local(w,0x23,0); put(w,0xad); local(w,0x21,0);
  local(w,0x20,0); iconst(w,0x42,1); put(w,0x7c);
  put(w,0xfc); put(w,16); put(w,0); /* table.size */
  put(w,0x7d); local(w,0x22,1);
  iconst(w,0x42,0); put(w,0x55); /* signed delta > 0 */
  put(w,0x04); put(w,0x40);
  put(w,0xd0); put(w,0x70); local(w,0x20,1);
  put(w,0xfc); put(w,15); put(w,0); /* table.grow */
  put(w,0x1a); put(w,0x0b);

  /* Never silently replace a different function in an occupied slot. */
  local(w,0x20,0); local(w,0x25,0); put(w,0xd1); put(w,0x45);
  put(w,0x04); put(w,0x40); put(w,0); put(w,0x0b);
  local(w,0x20,0); iconst(w,0x41,0); iconst(w,0x41,1);
  put(w,0xfc); put(w,12); put(w,0); put(w,0); /* table.init */
  put(w,0xfc); put(w,13); put(w,0); /* elem.drop */
  iconst(w,0x41,0); local(w,0x20,0); put(w,0xa7);
  put(w,0x36); put(w,0x42); put(w,1); put(w,0); /* i32.store to memory 1 */
  put(w,0x0b);
  size_finish(w,mark);
}
/* Wasm external ABI type: integers stay i64 across function boundaries so
 * JS BigInt callers and the 16-word runtime ABI remain unchanged. */
static unsigned wt_abi(AirType t) { return t==AIR_F32 ? W_F32 : t==AIR_F64 ? W_F64 : W_I64; }
/* Wasm internal local/stack type: AIR_I32/AIR_U32 stay native i32, AIR_SVEC
 * lives in native v128 locals. AIR_BOOL stays i64 so functions without i32
 * values declare no i32 locals (only dispatch pc uses i32 there). */
static unsigned wt(AirType t) {
  if (t==AIR_F32) return W_F32;
  if (t==AIR_F64) return W_F64;
  if (t==AIR_I32 || t==AIR_U32) return W_I32;
  if (t==AIR_SVEC) return W_V128;
  return W_I64;
}
static int is_int_wt(unsigned t) { return t==W_I32 || t==W_I64; }

/* A local declaration is (count, type), not one declaration per SSA value.
 * Preserve the local numbering used by the emitter and merge equal runs. */
typedef struct { unsigned type, len, groups; } LocalRuns;
static void local_run(Wasm *w,LocalRuns *r,unsigned type) {
  if (r->len && r->type!=type) {
    uleb(w,r->len); put(w,r->type); r->groups++; r->len=0;
  }
  r->type=type; r->len++;
}
static void emit_locals(Wasm *w,const AirFunction *f,
                        unsigned nframe_slots,const uint8_t *frame_fp,
                        unsigned max_i64,unsigned max_i32,unsigned max_f32,
                        unsigned max_f64,unsigned max_v128,
                        int dispatch,int polling,unsigned scratch,
                        unsigned vscratch,int framed,int cell,int has_try) {
  unsigned n=f->nvars+nframe_slots+max_i64+max_i32+max_f32+max_f64+max_v128+
             (unsigned)dispatch+(unsigned)polling+scratch+vscratch+framed+cell+3u*has_try;
  size_t mark=w->len;
  /* Reserve the ULEB width of the worst-case number of groups. A padded
   * count avoids moving the vector when an unusually large function has
   * only a few groups. */
  uleb(w,n); size_t after=w->len;
  LocalRuns r={0};
  for (unsigned i=0;i<f->nvars;i++) local_run(w,&r,wt(f->vars[i].type));
  for (unsigned i=0;i<nframe_slots;i++) local_run(w,&r,frame_fp[i] ? W_F64 : W_I64);
  for (unsigned i=0;i<max_i64;i++) local_run(w,&r,W_I64);
  for (unsigned i=0;i<max_i32;i++) local_run(w,&r,W_I32);
  for (unsigned i=0;i<max_f32;i++) local_run(w,&r,W_F32);
  for (unsigned i=0;i<max_f64;i++) local_run(w,&r,W_F64);
  for (unsigned i=0;i<max_v128;i++) local_run(w,&r,W_V128);
  if (dispatch) local_run(w,&r,W_I32);
  if (polling) local_run(w,&r,W_I32);
  for (unsigned i=0;i<scratch+(unsigned)framed+(unsigned)cell+2u*has_try;i++)
    local_run(w,&r,W_I64);
  for (unsigned i=0;i<vscratch;i++) local_run(w,&r,W_V128);
  if (has_try) local_run(w,&r,0x69);
  local_run(w,&r,0); /* flush; zero is never a value type */
  if (!w->failed) for (size_t i=mark;i<after;i++,r.groups>>=7)
    w->p[i]=(r.groups&127)|(i+1<after?128:0);
}
/* HolyC Wasm function pointers use 16 i64 words, including FP payloads. */
static void into_word(Wasm *w,unsigned t) {
  if (t==W_F32) { put(w,0xbc); put(w,0xad); }
  if (t==W_F64) put(w,0xbd);
}
static void from_word(Wasm *w,unsigned t) {
  if (t==W_F32) { put(w,0xa7); put(w,0xbe); }
  if (t==W_F64) put(w,0xbf);
}
/* Append with capacity tracking: data-address relocations are pre-reserved and
 * other kinds interleave, so an append must never shrink the array. */
static int wasm_reloc_push(AirRelocs *r,AirReloc rel) {
  if (!r) return 0;
  if (r->count>=r->cap) {
    size_t cap=r->cap?r->cap*2:4;
    AirReloc *items=realloc(r->items,cap*sizeof *items);
    if (!items) return 0;
    r->items=items;
    r->cap=cap;
  }
  r->items[r->count++]=rel;
  return 1;
}

static void wasm_record_reloc(Wasm *w,AirRelocKind kind,unsigned site,unsigned id) {
  if (!w->relocs) return;
  if (!wasm_reloc_push(w->relocs,(AirReloc){kind,site,id,0,1})) w->failed=1;
}

/* Relocated index fields are padded to the maximum LEB length so the linker
 * can rewrite them in place (same convention as padded i64.const data). */
static void wasm_uleb_pad5(Wasm *w,unsigned v) {
  for (unsigned i=0;i<4;i++) put(w,((v>>(7*i))&0x7f)|0x80);
  put(w,(v>>28)&0x7f);
}

/* Emit `call index`, recording a function-index relocation in object mode. */
static void wasm_call(Wasm *w,unsigned index,unsigned symbol) {
  put(w,0x10);
  unsigned site=(unsigned)w->len;
  if (symbol!=UINT_MAX) {
    wasm_uleb_pad5(w,index);
    wasm_record_reloc(w,AIR_RELOC_WASM_FUNC,site,symbol);
  } else uleb(w,index);
}

/* Frame-cell addresses are i64 AIR values; memory32 needs an i32 index. */
static void frame_index(Wasm *w) {
  if (!w->memory64) put(w,0xa7); /* i32.wrap_i64 */
}

/* A leaf's static frame is private to the current task. No generated
 * call can re-enter it, so the task's allocation top need not be changed.
 * That also leaves the cell untouched if a memory access traps. */
static void leaf_frame(Wasm *w,unsigned top,unsigned size,unsigned cell,int bounded,unsigned import_id,int standalone) {
  if (standalone) {
    /* Reserve the frame from an in-module stack pointer and restore it on
       return (see the AIR_RET case). No import participates. On memory32 the
       global is an i32 while AIR values stay i64, so extend/wrap at the
       boundary. */
    local(w,0x23,0);            /* global.get */
    if (!w->memory64) put(w,0xad); /* i64.extend_i32_u */
    local(w,0x21,top);          /* top = saved */
    local(w,0x20,top); iconst(w,0x42,size); put(w,0x7d);
    if (!w->memory64) put(w,0xa7); /* i32.wrap_i64 */
    local(w,0x24,0);            /* global.set = top - size */
    local(w,0x20,top); iconst(w,0x42,size); put(w,0x54); /* top < size */
    put(w,0x04); put(w,0x40); put(w,0); put(w,0x0b);
    local(w,0x20,top); iconst(w,0x42,size); put(w,0x7d);
    iconst(w,0x42,AIR_WASM_FRAME_ARENA); put(w,0x54);
    put(w,0x04); put(w,0x40); put(w,0); put(w,0x0b);
    return;
  }
  wasm_call(w,import_id,w->frame_sym); /* __aiwn_frame_cell() */
  if (w->external_frame) {
    /* The allocator reserved the frame from the shared stack pointer;
       only prove it stayed inside the stack (no cell writes). */
    local(w,0x22,top);
    local(w,0x20,top); iconst(w,0x42,size); put(w,0x54); /* top < size */
    put(w,0x04); put(w,0x40); put(w,0); put(w,0x0b);
    local(w,0x20,top); iconst(w,0x42,size); put(w,0x7d);
    iconst(w,0x42,1024); put(w,0x54);
    put(w,0x04); put(w,0x40); put(w,0); put(w,0x0b);
    return;
  }
  local(w,0x22,top); put(w,0x50); /* reject allocation failure/null cell */
  put(w,0x04); put(w,0x40); put(w,0); put(w,0x0b);
  if (cell!=UINT_MAX) { local(w,0x20,top); local(w,0x21,cell); }
  local(w,0x20,cell==UINT_MAX?top:cell); frame_index(w);
  put(w,0x29); put(w,3); put(w,0); /* read the current top */
  local(w,0x22,top); iconst(w,0x42,size); put(w,0x54); /* top < frame size */
  put(w,0x04); put(w,0x40); put(w,0); put(w,0x0b);
  if (bounded) {
    local(w,0x20,top); iconst(w,0x42,size); put(w,0x7d);
    local(w,0x20,cell); iconst(w,0x42,8); put(w,0x7d); frame_index(w);
    put(w,0x29); put(w,3); put(w,0); /* arena lower bound */
    put(w,0x54); put(w,0x04); put(w,0x40); put(w,0); put(w,0x0b);
  }
}
/* Only direct memory operands may refer to a leaf frame address. */
static int frame_access(const AirFunction *f,unsigned address,unsigned width) {
  const AirValue *v=&f->v[address];
  int64_t offset=(int64_t)v->imm;
  return offset>=-(int64_t)f->frame_size && offset<=-(int64_t)width;
}
static unsigned wasm_vec_opnd_bytes(const AirValue *v, unsigned op_idx) {
  if (v->op == AIR_V128_BIN_MEM) return 16u;
  if (v->op != AIR_V128_LANE_MEM) return 0u;
  unsigned lane = air_lane_mem_kind((unsigned)v->aux);
  if (lane == AIR_LANE_SPLAT)
    return op_idx == 0 ? 16u : (unsigned)v->imm;
  if (lane == AIR_LANE_WIDEN_Z || lane == AIR_LANE_WIDEN_S) {
    unsigned sw = (unsigned)v->imm & 15u, dw = ((unsigned)v->imm >> 4) & 15u;
    if (!sw || !dw || dw <= sw) return 0u;
    return op_idx == 0 ? 16u : (16u / dw) * sw;
  }
  if (lane == AIR_LANE_NARROW) {
    unsigned sw = (unsigned)v->imm & 15u, dw = ((unsigned)v->imm >> 4) & 15u;
    if (!sw || !dw || sw <= dw) return 0u;
    return op_idx == 0 ? (16u / sw) * dw : 16u;
  }
  if ((lane == AIR_LANE_SHL || lane == AIR_LANE_SHR || lane == AIR_LANE_SAR) && op_idx == 2)
    return 8u;
  return 16u;
}
static void wasm_simd(Wasm *w, unsigned op) {
  put(w, 0xfd);
  uleb(w, op);
}
static void wasm_simd_mem_off(Wasm *w, unsigned op, uint32_t off) {
  put(w, 0xfd);
  uleb(w, op);
  put(w, 0);
  uleb(w, off);
}
static void wasm_simd_mem(Wasm *w, unsigned op) {
  wasm_simd_mem_off(w, op, 0);
}
static unsigned memop(int store,unsigned aux,unsigned t) {
  if (aux&~63u) return 0;
  if (t==W_F32) return aux==(32|4) ? (store?0x38:0x2a) : 0;
  if (t==W_F64) return aux==(32|8) ? (store?0x39:0x2b) : 0;
  if (aux&32) return 0;
  if (t==W_I32) {
    switch (aux&15) {
    case 1: return store ? 0x3a : (aux&16 ? 0x2c : 0x2d);
    case 2: return store ? 0x3b : (aux&16 ? 0x2e : 0x2f);
    case 4: return store ? 0x36 : 0x28;
    default: return 0;
    }
  }
  switch (aux&15) {
  case 1: return store ? 0x3c : (aux&16 ? 0x30 : 0x31);
  case 2: return store ? 0x3d : (aux&16 ? 0x32 : 0x33);
  case 4: return store ? 0x3e : (aux&16 ? 0x34 : 0x35);
  case 8: return store ? 0x37 : 0x29;
  default: return 0;
  }
}

static void wasm_emit_imm(Wasm *w,const AirValue *v) {
  unsigned t=wt(v->type);
  if (v->symbol_kind==AIR_SYMBOL_WASM_TABLE) {
    /* Function address: a 10-byte padded LEB placeholder (lld rewrites
       table indices as full-width i64 LEBs) for the table-index reloc.
       The tag, not the numeric magnitude, decides this is a symbol. A
       tagged value outside object emission has no relocation channel. */
    if (t!=W_I64 || !w->relocs) { w->failed=1; return; }
    put(w,0x42);
    unsigned site=(unsigned)w->len;
    for (unsigned j=0;j<9;j++) put(w,0x80);
    put(w,0);
    wasm_record_reloc(w,AIR_RELOC_WASM_TABLE,site,v->symbol_id);
    return;
  }
  if (t==W_I32) iconst(w,0x41,(uint64_t)(int64_t)(int32_t)v->imm);
  else if (t==W_I64) iconst(w,0x42,v->imm);
  else {
    put(w,t==W_F32 ? 0x43 : 0x44);
    for (unsigned j=0;j<(t==W_F32?4u:8u);j++) put(w,(unsigned)(v->imm>>(j*8)));
  }
}

typedef struct WasmEmitCtx WasmEmitCtx;
static int emit_value_stack(WasmEmitCtx *ctx, unsigned i, unsigned try_target);

static void wasm_convert_int(Wasm *w, AirType from_type, unsigned want_wt) {
  unsigned have = wt(from_type);
  if (have == want_wt) return;
  if (have == W_I64 && want_wt == W_I32) put(w, 0xa7);
  else if (have == W_I32 && want_wt == W_I64)
    put(w, air_int_signed(from_type) ? 0xac : 0xad);
}

static void wasm_get(Wasm *w,const AirFunction *f,const unsigned *ssa_loc,unsigned id) {
  if (f->v[id].op==AIR_IMM && ssa_loc[id]==UINT_MAX)
    wasm_emit_imm(w,&f->v[id]);
  else {
    /* Every emitted local must have an assigned index; a dead value that is
       still consumed would otherwise encode local.get UINT32_MAX. */
    assert(ssa_loc[id]!=UINT_MAX && "emitted Wasm local has no assigned index");
    if (ssa_loc[id]==UINT_MAX) { w->failed=1; return; }
    local(w,0x20,ssa_loc[id]);
  }
}

static void local_address(Wasm *w,unsigned id,int memory64) {
  if (!memory64) {
    local(w,0x20,id); iconst(w,0x42,UINT64_C(1)<<32); put(w,0x5a); /* i64.ge_u */
    put(w,0x04); put(w,0x40); put(w,0); put(w,0x0b); /* if: unreachable */
  }
  local(w,0x20,id);
  if (!memory64) put(w,0xa7); /* i32.wrap_i64 */
}

/* AIR integer SSA uses native i32 for AIR_I32/AIR_U32 and i64 for 64-bit
 * values. Only addresses and bulk memory lengths use i32 on wasm32. */
static void address(Wasm *w,const AirFunction *f,const unsigned *ssa_loc,unsigned id,int memory64) {
  if (!memory64) {
    /* The target address space is 32-bit: truncate like a C pointer on an
       ILP32 machine (avoid redundant i32.wrap_i64 if already W_I32). */
    if (f->v[id].op==AIR_IMM && ssa_loc[id]==UINT_MAX)
      iconst(w,0x41,(uint32_t)f->v[id].imm);
    else {
      wasm_get(w,f,ssa_loc,id);
      if (wt(f->v[id].type)!=W_I32) put(w,0xa7); /* i32.wrap_i64 */
    }
    return;
  }
  wasm_get(w,f,ssa_loc,id);
  wasm_convert_int(w,f->v[id].type,W_I64);
}

/* 64x64 unsigned product, using four 32x32 products. Keep the low carry
 * instead of converting through f64 or calling a runtime helper. */
static void half(Wasm *w,const AirFunction *f,const unsigned *ssa_loc,unsigned id,int high) {
  wasm_get(w,f,ssa_loc,id);
  iconst(w,0x42,high ? 32 : UINT32_MAX);
  put(w,high ? 0x88 : 0x83);
}
static void mulhi(Wasm *w,const AirFunction *f,const unsigned *ssa_loc,
                  unsigned a,unsigned b,unsigned scratch) {
  half(w,f,ssa_loc,a,0); half(w,f,ssa_loc,b,0); put(w,0x7e);
  iconst(w,0x42,32); put(w,0x88);
  half(w,f,ssa_loc,a,1); half(w,f,ssa_loc,b,0); put(w,0x7e); put(w,0x7c);
  local(w,0x21,scratch); /* t = a_hi*b_lo + ((a_lo*b_lo)>>32) */

  half(w,f,ssa_loc,a,1); half(w,f,ssa_loc,b,1); put(w,0x7e);
  local(w,0x20,scratch); iconst(w,0x42,32); put(w,0x88); put(w,0x7c);
  half(w,f,ssa_loc,a,0); half(w,f,ssa_loc,b,1); put(w,0x7e);
  local(w,0x20,scratch); iconst(w,0x42,UINT32_MAX); put(w,0x83); put(w,0x7c);
  iconst(w,0x42,32); put(w,0x88); put(w,0x7c);
}
static void set_frame_top(Wasm *w,unsigned top,unsigned cell,unsigned size) {
  local(w,0x20,cell); frame_index(w);
  local(w,0x20,top);
  if (size) { iconst(w,0x42,size); put(w,0x7d); }
  put(w,0x37); put(w,3); put(w,0);
}

/* Only reserve a leaf-style frame while somebody else can allocate
 * against this task's cell. Restore it on normal return and Wasm EH unwind. */
static void enter_nested(Wasm *w,unsigned top,unsigned cell,unsigned size) {
  set_frame_top(w,top,cell,size);
  put(w,0x02); put(w,0x40); /* normal continuation */
  put(w,0x02); put(w,0x69); /* exception reference */
  put(w,0x1f); put(w,0x40); put(w,1); put(w,3); put(w,0); /* catch_all_ref */
}

static void leave_nested(Wasm *w,unsigned top,unsigned cell) {
  put(w,0x0b); /* try_table */
  set_frame_top(w,top,cell,0);
  local(w,0x0c,1);
  put(w,0x0b); /* catch target */
  set_frame_top(w,top,cell,0);
  put(w,0x0a); /* throw_ref */
  put(w,0x0b);
}

static void call_args(Wasm *w,const AirFunction *f,const AirCall *call,
                      const unsigned *ssa_loc,unsigned fixed_argc) {
  for (unsigned j=0;j<call->nargs;j++) {
    unsigned id=f->call_args[call->arg_start+j].val;
    wasm_get(w,f,ssa_loc,id);
    wasm_convert_int(w,f->v[id].type,wt_abi(f->v[id].type));
    into_word(w,wt_abi(f->v[id].type));
  }
  for (unsigned j=call->nargs;j<fixed_argc;j++) iconst(w,0x42,0);
}

/* One call_indirect signature in the type section. */
typedef struct { unsigned nparams; AirType ret; AirType *params; } WasmCallType;

typedef struct {
  const AirWasmJitOptions *opt;
  ResolvedWasmProfile prof;
  unsigned jit, host, suspend, indirect_type;
  const unsigned *call_type;   /* per call id, UINT_MAX when unresolved */
  const unsigned *call_nparams;
  const unsigned *direct; /* verified module function index for each short call */
  const WasmCallType *standard_types; /* non-NULL only for an ordinary module */
  const uint8_t *standard_params;    /* type-zero Wasm parameter kinds */
} WasmCalls;

/* Standard modules have a normal typed function table, not a HolyC
 * word-ABI table. Argument and result types are verified before emitting. */
static void call_standard(Wasm *w,const AirFunction *f,const AirCall *call,
                          const unsigned *ssa_loc,unsigned id,unsigned call_id,
                          const WasmCalls *calls) {
  unsigned type=calls->call_type[call_id];
  if (type==UINT_MAX) type=0;
  unsigned count=type ? calls->standard_types[type-1].nparams : f->argc;
  for (unsigned j=0;j<call->nargs;j++) {
    unsigned aid=f->call_args[call->arg_start+j].val;
    wasm_get(w,f,ssa_loc,aid);
    wasm_convert_int(w,f->v[aid].type,wt_abi(f->v[aid].type));
  }
  for (unsigned j=call->nargs;j<count;j++) {
    unsigned kind=type ? wt_abi(calls->standard_types[type-1].params[j]) : calls->standard_params[j];
    if (kind==W_I64) iconst(w,0x42,0);
    else {
      put(w,kind==W_F32?0x43:0x44);
      for (unsigned k=0;k<(kind==W_F32?4u:8u);k++) put(w,0);
    }
  }
  /* A standard table is table32 even if its module memory is memory64;
   * check the full AIR index before converting, rather than wrapping. */
  wasm_get(w,f,ssa_loc,id); iconst(w,0x42,UINT64_C(1)<<32); put(w,0x5a);
  put(w,0x04); put(w,0x40); put(w,0); put(w,0x0b);
  wasm_get(w,f,ssa_loc,id); put(w,0xa7);
  put(w,0x11); uleb(w,type); uleb(w,0);
}

static void call_bridge(Wasm *w,const AirFunction *f,const AirCall *call,
                         const unsigned *ssa_loc,unsigned id,unsigned import_id,unsigned fixed_argc) {
  wasm_get(w,f,ssa_loc,id);
  iconst(w,0x42,call->nargs);
  call_args(w,f,call,ssa_loc,fixed_argc);
  local(w,0x10,import_id);
}

static void call_guest(Wasm *w,const AirFunction *f,const AirCall *call,
                       const unsigned *ssa_loc,unsigned id,unsigned jit_import,unsigned type,unsigned fixed_argc) {
  if (jit_import!=UINT_MAX) {
    wasm_get(w,f,ssa_loc,id); put(w,0xfc); put(w,16); put(w,0); put(w,0x54);
    put(w,0x04); put(w,W_I32);
    wasm_get(w,f,ssa_loc,id); put(w,0x25); put(w,0); put(w,0xd1); put(w,0x45);
    put(w,0x05); iconst(w,0x41,0); put(w,0x0b);
    put(w,0x04); put(w,W_I64);
  }
  call_args(w,f,call,ssa_loc,fixed_argc);
  wasm_get(w,f,ssa_loc,id);
  put(w,0x11);
  if (w->relocs) {
    unsigned site=(unsigned)w->len;
    for (unsigned j=0;j<4;j++) put(w,0x80);
    put(w,0);
    wasm_record_reloc(w,AIR_RELOC_WASM_TYPE,site,type);
  } else put(w,type);
  put(w,0);
  if (jit_import!=UINT_MAX) {
    put(w,0x05);
    call_bridge(w,f,call,ssa_loc,id,jit_import,fixed_argc);
    put(w,0x0b);
  }
}

static void call_runtime(Wasm *w,const AirFunction *f,const AirCall *call,
                          const unsigned *ssa_loc,unsigned id,const WasmCalls *calls,
                          int bundle,unsigned call_id) {
  const AirWasmJitOptions *opt=calls->opt;
  unsigned fixed_argc=calls->prof.fixed_word_argc;
  unsigned type=calls->indirect_type;
  if (calls->call_type && call_id < (unsigned)f->ncalls &&
      calls->call_type[call_id] != UINT_MAX) {
    type=calls->call_type[call_id];
    fixed_argc=calls->call_nparams[call_id];
  }
  if (bundle && f->v[id].op==AIR_IMM && f->v[id].imm>=opt->guest_base) {
    /* Within the AOT bundle, leading imports precede bundle function 0,
     * so guest table index `addr` is static WASM function index
     * bundle_import_base + (addr - guest_base). Emitting direct `call`
     * avoids indirect dispatch and enables host-engine inlining. */
    call_args(w,f,call,ssa_loc,fixed_argc);
    wasm_call(w,(unsigned)(calls->prof.bundle_import_base+(f->v[id].imm-opt->guest_base)),
              w->relocs?(unsigned)call->short_data_idx:UINT_MAX);
    return;
  }
  if (calls->host==UINT_MAX) {
    call_guest(w,f,call,ssa_loc,id,calls->jit,type,fixed_argc);
    return;
  }
  if (f->v[id].op==AIR_IMM) {
    uint64_t addr=f->v[id].imm;
    AirWasmCallee abi=opt->classify?opt->classify(addr):
                           addr>=opt->guest_base?AIR_WASM_GUEST:AIR_WASM_HOST;
    if (abi==AIR_WASM_GUEST) call_guest(w,f,call,ssa_loc,id,calls->jit,type,fixed_argc);
    else call_bridge(w,f,call,ssa_loc,id,abi==AIR_WASM_SUSPEND?calls->suspend:calls->host,fixed_argc);
    return;
  }
  if (bundle && calls->prof.bundle_call_trampoline_base &&
      calls->host != UINT_MAX && f->v[id].op != AIR_IMM &&
      fixed_argc == calls->prof.fixed_word_argc && !opt->suspend[0]) {
    /* Factor dynamic 3-way dispatch (call_indirect / __aiwn_jit_call / __aiwn_ffi)
     * into 6 fixed in-bundle helpers (0..4 args + generic 5..16) so call sites push
     * arguments once (and omit zero padding for <=4 args) instead of 3x16 words. */
    unsigned base = calls->prof.bundle_call_trampoline_base;
    wasm_get(w, f, ssa_loc, id);
    if (call->nargs <= 4) {
      for (unsigned j = 0; j < call->nargs; j++) {
        unsigned aid = f->call_args[call->arg_start + j].val;
        wasm_get(w, f, ssa_loc, aid);
        wasm_convert_int(w, f->v[aid].type, wt_abi(f->v[aid].type));
        into_word(w, wt_abi(f->v[aid].type));
      }
      local(w, 0x10, base + call->nargs);
    } else {
      iconst(w, 0x42, call->nargs);
      call_args(w, f, call, ssa_loc, fixed_argc);
      local(w, 0x10, base + 5);
    }
    return;
  }
  wasm_get(w,f,ssa_loc,id); iconst(w,0x42,opt->guest_base); put(w,0x5a); /* ge_u */
  put(w,0x04); put(w,W_I64);
  call_guest(w,f,call,ssa_loc,id,calls->jit,type,fixed_argc);
  put(w,0x05);
  unsigned count=0;
  for (unsigned j=0;j<AIR_ARRAY_COUNT(opt->suspend);j++) if (opt->suspend[j]) {
    wasm_get(w,f,ssa_loc,id); iconst(w,0x42,opt->suspend[j]); put(w,0x51);
    if (count++) put(w,0x72); /* i32.or */
  }
  if (count) {
    put(w,0x04); put(w,W_I64);
    call_bridge(w,f,call,ssa_loc,id,calls->suspend,fixed_argc);
    put(w,0x05);
  }
  call_bridge(w,f,call,ssa_loc,id,calls->host,fixed_argc);
  if (count) put(w,0x0b);
  put(w,0x0b);
}

/* An activation with a try site always has a distinct reserved frame
 * while it calls another activation. Tag its frame base so it cannot
 * collide with MIR's plain pad-address cookie or a different task. */
static void try_cookie(Wasm *w,unsigned top,unsigned size) {
  local(w,0x20,top);
  iconst(w,0x42,size); put(w,0x7d);
  iconst(w,0x42,UINT64_C(1)<<63); put(w,0x84);
}

/* Match `addr = base + imm` within the same block so AIR_LOAD / AIR_STORE fold
 * the constant displacement directly into WASM `memarg.offset`. V8 Turboshaft
 * folds `offset <= INT32_MAX` into native `[mem_start + index + disp32]`
 * addressing and shares memory64 bounds checks across fields of a base pointer.
 *
 * Soundness on memory64: WASM computes effective address `index + offset`
 * WITHOUT 64-bit wraparound (`unsigned u64 index + u32 offset`), whereas AIR_ADD
 * wraps mod 2^64. If a base were a negative signed offset (e.g. -8) added to a
 * large constant base (e.g. 0x100000), folding that constant into memarg.offset
 * would evaluate `0xfffffff8 + 0x100000` > 4GiB and trap OOB. Therefore only fold
 * when `base` is an AIR_FRAME_ADDR (always a positive stack pointer in linear
 * memory, safe up to INT32_MAX) OR `imm < 1024` (Emscripten reserves [0, 1024) as
 * a NULL guard, so a valid struct access with small field offset < 1024 cannot
 * arise from negative-index wraparound into a valid pointer >= 1024). */
static int wasm_match_mem_offset(const AirFunction *f,unsigned blk_start,
                                 unsigned addr_id,unsigned *base_out,uint32_t *off_out) {
  if (addr_id<blk_start) return 0;
  const AirValue *va=&f->v[addr_id];
  if (va->op!=AIR_ADD || wt(va->type)!=W_I64) return 0;
  if (f->v[va->b].op==AIR_IMM && f->v[va->a].op!=AIR_IMM && wt(f->v[va->a].type)==W_I64) {
    uint64_t imm=f->v[va->b].imm;
    if ((f->v[va->a].op==AIR_FRAME_ADDR && imm<=INT32_MAX) || imm<1024) {
      *base_out=va->a;
      *off_out=(uint32_t)imm;
      return 1;
    }
  }
  if (f->v[va->a].op==AIR_IMM && f->v[va->b].op!=AIR_IMM && wt(f->v[va->b].type)==W_I64) {
    uint64_t imm=f->v[va->a].imm;
    if ((f->v[va->b].op==AIR_FRAME_ADDR && imm<=INT32_MAX) || imm<1024) {
      *base_out=va->b;
      *off_out=(uint32_t)imm;
      return 1;
    }
  }
  return 0;
}

static int wasm_value_only_used_by(const AirFunction *f,const AirAllocation *alloc,
                                   const AirBlock *b,unsigned id,unsigned user) {
  if (alloc->last[id]!=user+1) return 0;
  for (unsigned j=id+1;j<user;j++) {
    if (!alloc->last[j]) continue;
    const AirValue *v=&f->v[j];
    int n=air_mode_arity(v->op, v->aux);
    if ((n>=1 && v->a==id) || (n>=2 && v->b==id) || (n>=3 && v->c==id)) return 0;
    if (v->op==AIR_CALL) {
      const AirCall *c=&f->calls[v->aux];
      for (unsigned a=0;a<c->nargs;a++)
        if (f->call_args[c->arg_start+a].val==id) return 0;
    }
  }
  (void)b;
  return 1;
}

static int find_frame_slot(const AirScalarFrameSlot *slots,unsigned nslots,int64_t off) {
  for (unsigned k=0;k<nslots;k++) if (slots[k].offset==off) return (int)k;
  return -1;
}

static int find_frame_slot_sub(const AirScalarFrameSlot *slots,const uint8_t *fwidths,
                               unsigned nslots,int64_t off,unsigned w,unsigned *sub_off_out) {
  for (unsigned k=0;k<nslots;k++) {
    int64_t base=slots[k].offset;
    unsigned sw=fwidths ? fwidths[k] : 8u;
    if (off>=base && off+(int64_t)w<=base+(int64_t)sw) {
      if (sub_off_out) *sub_off_out=(unsigned)(off-base);
      return (int)k;
    }
  }
  return -1;
}

/* Collect disjoint, non-escaping private frame slots for Wasm local promotion.
 * Supports:
 *  - 8-byte aligned slots [S, S+8), including read-only sub-word loads at S
 *    or high-half 4-byte loads at S+4 (e.g. TempleOS fixed-point z.i32[1]).
 *  - Uniform-width 1/2/4-byte scalar slots [S, S+w) (e.g. U8 c, I32 color). */
static unsigned wasm_collect_frame_slots(const AirFunction *f,const AirAllocation *a,
                                         AirScalarFrameSlot *slots,uint8_t *widths,
                                         unsigned cap,int *all_covered_out) {
  if (all_covered_out) *all_covered_out=0;
  if (f->nasms || f->npins || f->bc_fail_fn) return 0;
  typedef struct { int64_t lo, hi; uint8_t w, is_load, ok, is_f64; } WSpan;
  WSpan spans[256];
  unsigned nspans=0;
  int all_cov=1;
  for (unsigned i=0;i<f->nv;i++) {
    if (!a->last[i]) continue;
    const AirValue *v=&f->v[i];
    if (air_native_frame_address_escapes(f,a,i)) return 0;
    if (air_is_scalar_memory(v->op)) {
      const AirValue *addr=&f->v[v->a];
      if (addr->op!=AIR_FRAME_ADDR) continue;
      int64_t off=(int64_t)addr->imm;
      unsigned w=(unsigned)(v->aux&15u);
      if (!w) w=8u;
      int local=off<0 && off>=-(int64_t)f->frame_size && off+(int64_t)w<=0;
      int is_f32=(v->type==AIR_F32)||(v->op==AIR_STORE && f->v[v->b].type==AIR_F32);
      int is_f64=(v->op==AIR_LOAD)?(v->type==AIR_F64):(f->v[v->b].type==AIR_F64);
      int ok=!air_mem_is_volatile(v) && !air_mem_has_unknown_mode(v) &&
             (w==1u||w==2u||w==4u||w==8u) && local && !is_f32;
      if (!ok) all_cov=0;
      if (nspans>=256u) return 0;
      spans[nspans++]=(WSpan){off,off+(int64_t)w,(uint8_t)w,(uint8_t)(v->op==AIR_LOAD),(uint8_t)ok,(uint8_t)is_f64};
    } else if (v->op!=AIR_FRAME_ADDR) {
      unsigned ar=air_mode_arity(v->op, v->aux);
      for (unsigned k=0;k<ar;k++) {
        unsigned opnd=k==0?v->a:k==1?v->b:v->c;
        if (f->v[opnd].op==AIR_FRAME_ADDR) {
          int64_t off=(int64_t)f->v[opnd].imm;
          int64_t span=16;
          if (air_memory_writes(v->op, v->aux)||air_memory_is(v->op, v->aux, AIR_MEM_COMPARE_DIFFERENT))
            span=(int64_t)(v->imm?v->imm:16);
          all_cov=0;
          if (nspans>=256u) return 0;
          spans[nspans++]=(WSpan){off,off+span,0,0,0,0};
        }
      }
    }
  }
  unsigned count=0;
  /* Pass 1: 8-byte aligned slots (with optional read-only sub-word loads). */
  for (unsigned i=0;i<nspans;i++) {
    if (!spans[i].ok || spans[i].w!=8u || (spans[i].lo&7)) continue;
    int64_t off=spans[i].lo;
    if (find_frame_slot(slots,count,off)>=0) continue;
    int disjoint=1;
    uint8_t fp=1;
    for (unsigned j=0;j<nspans;j++) {
      if (spans[j].lo<off+8 && spans[j].hi>off) {
        if (!spans[j].ok) { disjoint=0; break; }
        if (spans[j].lo==off && spans[j].hi==off+8) {
          fp &= spans[j].is_f64;
        } else if (spans[j].is_load && !spans[j].is_f64 &&
                   ((spans[j].lo==off && spans[j].w<8u) ||
                    (spans[j].lo==off+4 && spans[j].w==4u))) {
          fp=0;
        } else {
          disjoint=0; break;
        }
      }
    }
    if (!disjoint) { all_cov=0; continue; }
    if (count==cap) { all_cov=0; break; }
    slots[count]=(AirScalarFrameSlot){off,fp};
    widths[count]=8u;
    count++;
  }
  /* Pass 2: Uniform-width 1/2/4-byte disjoint scalar slots. */
  for (unsigned i=0;i<nspans;i++) {
    if (!spans[i].ok || spans[i].w==8u) continue;
    int64_t off=spans[i].lo;
    unsigned w=spans[i].w;
    if (find_frame_slot_sub(slots,widths,count,off,w,NULL)>=0) continue;
    int disjoint=1;
    for (unsigned j=0;j<nspans;j++) {
      if (spans[j].lo<off+(int64_t)w && spans[j].hi>off) {
        if (!spans[j].ok || spans[j].lo!=off || spans[j].w!=w || spans[j].is_f64) {
          disjoint=0; break;
        }
      }
    }
    if (!disjoint) { all_cov=0; continue; }
    if (count==cap) { all_cov=0; break; }
    slots[count]=(AirScalarFrameSlot){off,0};
    widths[count]=(uint8_t)w;
    count++;
  }
  if (all_cov && count>0) {
    for (unsigned i=0;i<nspans;i++) {
      if (!spans[i].ok || find_frame_slot_sub(slots,widths,count,spans[i].lo,spans[i].w,NULL)<0) {
        all_cov=0; break;
      }
    }
  }
  if (all_covered_out) *all_covered_out=all_cov && count>0;
  return count;
}

struct WasmEmitCtx {
  Wasm *w;
  const AirFunction *f;
  const unsigned *ssa_loc;
  const uint8_t *sunk;
  unsigned blk_start;
  unsigned frame_base;
  const AirScalarFrameSlot *fslots;
  const uint8_t *fwidths;
  unsigned nfslots;
  const uint8_t *ffp;
  const uint8_t *pt;
  int memory64, aux, bundle;
  unsigned scratch, vscratch, frame_top, frame_cell;
  const WasmCalls *calls;
  AirRelocs *pending;
  int failed;
};

static void wasm_get_ctx(WasmEmitCtx *ctx, unsigned id) {
  if (ctx->f->v[id].op==AIR_IMM && ctx->ssa_loc[id]==UINT_MAX) {
    wasm_emit_imm(ctx->w, &ctx->f->v[id]);
    return;
  }
  if (ctx->sunk && ctx->sunk[id]) {
    if (emit_value_stack(ctx, id, UINT_MAX) != 2) ctx->failed = 1;
    return;
  }
  wasm_get(ctx->w, ctx->f, ctx->ssa_loc, id);
}

static void wasm_get_as_ctx(WasmEmitCtx *ctx, unsigned id, unsigned want_wt) {
  wasm_get_ctx(ctx, id);
  wasm_convert_int(ctx->w, ctx->f->v[id].type, want_wt);
}

static void address_ctx(WasmEmitCtx *ctx, unsigned id) {
  if (!ctx->memory64) {
    if (ctx->f->v[id].op==AIR_IMM && ctx->ssa_loc[id]==UINT_MAX)
      iconst(ctx->w, 0x41, (uint32_t)ctx->f->v[id].imm);
    else {
      wasm_get_ctx(ctx, id);
      if (wt(ctx->f->v[id].type) != W_I32) put(ctx->w, 0xa7);
    }
    return;
  }
  wasm_get_as_ctx(ctx, id, W_I64);
}

static void wasm_cmp_condition_ctx(WasmEmitCtx *ctx, unsigned cid, int invert) {
  Wasm *w = ctx->w;
  const AirFunction *f = ctx->f;
  const AirValue *v = &f->v[cid];
  if (v->op == AIR_ZERO) {
    unsigned a = wt(f->v[v->a].type);
    wasm_get_ctx(ctx, v->a);
    if (a == W_I32) {
      if (!invert) put(w, 0x45); /* i32.eqz */
    } else {
      put(w, 0x50); /* i64.eqz */
      if (invert) put(w, 0x45);
    }
    return;
  }
  static const uint8_t ic64[] = {0x51,0x52,0x53,0x57,0x55,0x59,0x54,0x58,0x56,0x5a};
  static const uint8_t ic32[] = {0x46,0x47,0x48,0x4c,0x4a,0x4e,0x49,0x4d,0x4b,0x4f};
  static const uint8_t fc[] = {0,1,2,4,3,5};
  unsigned a = wt(f->v[v->a].type), b = wt(f->v[v->b].type);
  if (v->op == AIR_ICMP) {
    AirCc cc = invert ? air_invert_icmp((AirCc)v->aux) : (AirCc)v->aux;
    if (a == W_I32 && b == W_I32) {
      wasm_get_ctx(ctx, v->a);
      wasm_get_ctx(ctx, v->b);
      put(w, ic32[cc]);
    } else {
      wasm_get_as_ctx(ctx, v->a, W_I64);
      wasm_get_as_ctx(ctx, v->b, W_I64);
      put(w, ic64[cc]);
    }
    return;
  }
  wasm_get_ctx(ctx, v->a);
  wasm_get_ctx(ctx, v->b);
  put(w, (a == W_F32 ? 0x5b : 0x61) + fc[v->aux]);
  if (invert) put(w, 0x45); /* Preserve NaN semantics on inverted FP compare. */
}

static unsigned wasm_simd_lane_op(unsigned lane, unsigned sz, uint32_t tf) {
  static const uint16_t add_ops[4]    = {110, 142, 174, 206};
  static const uint16_t sub_ops[4]    = {113, 145, 177, 209};
  static const uint16_t mul_ops[4]    = {0,   149, 181, 213};
  static const uint16_t mins_ops[4]   = {118, 150, 182, 0};
  static const uint16_t minu_ops[4]   = {119, 151, 183, 0};
  static const uint16_t maxs_ops[4]   = {120, 152, 184, 0};
  static const uint16_t maxu_ops[4]   = {121, 153, 185, 0};
  static const uint16_t cmpeq_ops[4]  = {35,  45,  55,  214};
  static const uint16_t cmpsgt_ops[4] = {39,  49,  59,  217};
  static const uint16_t cmpsge_ops[4] = {43,  53,  63,  219};
  switch (lane) {
  case AIR_LANE_AND:    return 78u;
  case AIR_LANE_ANDN:   return 79u;
  case AIR_LANE_OR:     return 80u;
  case AIR_LANE_XOR:    return 81u;
  case AIR_LANE_ADD:    return add_ops[sz];
  case AIR_LANE_SUB:    return sub_ops[sz];
  case AIR_LANE_SUBUS:  return sz == 0 ? 115u : sz == 1 ? 147u : 0u;
  case AIR_LANE_MUL:    return mul_ops[sz];
  case AIR_LANE_MIN_S:  return mins_ops[sz];
  case AIR_LANE_MIN_U:  return minu_ops[sz];
  case AIR_LANE_MAX_S:  return maxs_ops[sz];
  case AIR_LANE_MAX_U:  return maxu_ops[sz];
  case AIR_LANE_FADD:   return sz == 2 ? 228u : sz == 3 ? 240u : 0u;
  case AIR_LANE_FSUB:   return sz == 2 ? 229u : sz == 3 ? 241u : 0u;
  case AIR_LANE_FMUL:   return sz == 2 ? 230u : sz == 3 ? 242u : 0u;
  case AIR_LANE_FDIV:   return sz == 2 ? 231u : sz == 3 ? 243u : 0u;
  case AIR_LANE_FMIN:
    if (tf & AIR_FEATURE_RELAXED_SIMD)
      return sz == 2 ? 0x10du : sz == 3 ? 0x10fu : 0u;
    return sz == 2 ? 232u : sz == 3 ? 244u : 0u;
  case AIR_LANE_FMAX:
    if (tf & AIR_FEATURE_RELAXED_SIMD)
      return sz == 2 ? 0x10eu : sz == 3 ? 0x110u : 0u;
    return sz == 2 ? 233u : sz == 3 ? 245u : 0u;
  case AIR_LANE_CMPEQ:  return cmpeq_ops[sz];
  case AIR_LANE_CMPSGT: return cmpsgt_ops[sz];
  case AIR_LANE_CMPSGE: return cmpsge_ops[sz];
  default: return 0u;
  }
}

static void wasm_emit_extract_lane(Wasm *w, AirType et, unsigned lane_idx, unsigned dst_wt) {
  unsigned eb = air_svec_elem_bytes(et);
  if (et == AIR_F32) { wasm_simd(w, 31u); put(w, lane_idx); return; }
  if (et == AIR_F64) { wasm_simd(w, 33u); put(w, lane_idx); return; }
  if (eb == 1u) {
    wasm_simd(w, air_int_signed(et) ? 21u : 22u); put(w, lane_idx);
    if (dst_wt == W_I64) put(w, air_int_signed(et) ? 0xac : 0xad);
  } else if (eb == 2u) {
    wasm_simd(w, air_int_signed(et) ? 24u : 25u); put(w, lane_idx);
    if (dst_wt == W_I64) put(w, air_int_signed(et) ? 0xac : 0xad);
  } else if (eb == 4u) {
    wasm_simd(w, 27u); put(w, lane_idx);
    if (dst_wt == W_I64) put(w, air_int_signed(et) ? 0xac : 0xad);
  } else {
    wasm_simd(w, 29u); put(w, lane_idx);
    if (dst_wt == W_I32) put(w, 0xa7);
  }
}

static int wasm_emit_svec_reduce(WasmEmitCtx *ctx, unsigned src_id, AirType et,
                                 unsigned lane, unsigned dst_wt) {
  Wasm *w = ctx->w;
  unsigned eb = air_svec_elem_bytes(et);
  if (!eb || ctx->vscratch == UINT_MAX) return 0;
  unsigned nlanes = 16u / eb;
  unsigned sz = (unsigned)__builtin_ctz(eb);
  wasm_get_ctx(ctx, src_id);
  if (eb == 8u && (lane == AIR_LANE_MIN_S || lane == AIR_LANE_MAX_S)) {
    local(w, 0x22, ctx->vscratch);
    wasm_simd(w, 29u); put(w, 0); /* lane 0 */
    local(w, 0x20, ctx->vscratch);
    wasm_simd(w, 29u); put(w, 1); /* lane 1 */
    local(w, 0x20, ctx->vscratch);
    wasm_simd(w, 29u); put(w, 0);
    local(w, 0x20, ctx->vscratch);
    wasm_simd(w, 29u); put(w, 1);
    put(w, lane == AIR_LANE_MIN_S ? 0x53 : 0x55); /* i64.lt_s / i64.gt_s */
    put(w, 0x1b);
    if (dst_wt == W_I32) put(w, 0xa7);
    return 1;
  }
  if (eb == 1u && lane == AIR_LANE_MUL) {
    local(w, 0x21, ctx->vscratch);
    wasm_emit_extract_lane(w, et, 0, W_I32);
    for (unsigned j = 1; j < 16u; j++) {
      local(w, 0x20, ctx->vscratch);
      wasm_emit_extract_lane(w, et, j, W_I32);
      put(w, 0x6c); /* i32.mul */
    }
    if (air_int_signed(et)) put(w, 0xc0);
    else { iconst(w, 0x41, 0xff); put(w, 0x71); }
    if (dst_wt == W_I64) put(w, air_int_signed(et) ? 0xac : 0xad);
    return 1;
  }
  unsigned sop = wasm_simd_lane_op(lane, sz, ctx->f->target_features);
  if (!sop) return 0;
  for (unsigned half = nlanes / 2u; half >= 1u; half /= 2u) {
    local(w, 0x22, ctx->vscratch);
    local(w, 0x20, ctx->vscratch);
    local(w, 0x20, ctx->vscratch);
    wasm_simd(w, 13u); /* i8x16.shuffle */
    for (unsigned j = 0; j < 16u; j++) {
      unsigned elem = j / eb, boff = j % eb;
      unsigned src_elem = elem < half ? elem + half : 0u;
      put(w, src_elem * eb + boff);
    }
    wasm_simd(w, sop);
  }
  wasm_emit_extract_lane(w, et, 0, dst_wt);
  return 1;
}

static int wasm_emit_svec_cmp_mask(WasmEmitCtx *ctx, unsigned a_id, unsigned b_id,
                                   unsigned cc, int is_fp, unsigned eb) {
  Wasm *w = ctx->w;
  if (cc > AIR_CC_SGE || (eb != 1u && eb != 2u && eb != 4u && eb != 8u)) return 0;
  unsigned sz = (unsigned)__builtin_ctz(eb);
  static const uint16_t bmask_ops[4] = {100, 132, 164, 196};
  static const uint16_t f32_cmp[6]   = {65, 66, 67, 69, 68, 70};
  static const uint16_t f64_cmp[6]   = {71, 72, 73, 75, 74, 76};
  static const uint16_t i8_cmp[6]    = {35, 36, 37, 41, 39, 43};
  static const uint16_t i16_cmp[6]   = {45, 46, 47, 51, 49, 53};
  static const uint16_t i32_cmp[6]   = {55, 56, 57, 61, 59, 63};
  static const uint16_t i64_cmp[6]   = {214, 215, 216, 218, 217, 219};
  unsigned cop = is_fp ? (sz == 2 ? f32_cmp[cc] : sz == 3 ? f64_cmp[cc] : 0u)
                       : (sz == 0 ? i8_cmp[cc] : sz == 1 ? i16_cmp[cc]
                        : sz == 2 ? i32_cmp[cc] : i64_cmp[cc]);
  if (!cop) return 0;
  wasm_get_ctx(ctx, a_id);
  wasm_get_ctx(ctx, b_id);
  wasm_simd(w, cop);
  wasm_simd(w, bmask_ops[sz]);
  put(w, 0xad); /* i64.extend_i32_u */
  return 1;
}

#define GET(j) wasm_get_ctx(ctx, (j))
#define GET_AS(j, wt_want) wasm_get_as_ctx(ctx, (j), (wt_want))

/* Returns 0 on error, 1 if void or already stored, 2 if a value is left on stack. */
static int emit_value_stack(WasmEmitCtx *ctx, unsigned i, unsigned try_target) {
  Wasm *w = ctx->w;
  const AirFunction *f = ctx->f;
  const unsigned *ssa_loc = ctx->ssa_loc;
  const unsigned blk_start = ctx->blk_start;
  const unsigned frame_base = ctx->frame_base;
  const AirScalarFrameSlot *fslots = ctx->fslots;
  const uint8_t *fwidths = ctx->fwidths;
  const unsigned nfslots = ctx->nfslots;
  const uint8_t *ffp = ctx->ffp;
  const uint8_t *pt = ctx->pt;
  const int memory64 = ctx->memory64, aux = ctx->aux, bundle = ctx->bundle;
  const unsigned scratch = ctx->scratch, frame_top = ctx->frame_top, frame_cell = ctx->frame_cell;
  const WasmCalls *calls = ctx->calls;
  AirRelocs *pending = ctx->pending;

  const AirValue *v=&f->v[i];
  unsigned t=wt(v->type), op=0, arity=0;
  unsigned a=air_mode_arity(v->op, v->aux)>0 ? wt(f->v[v->a].type) : W_I64;
  unsigned b=air_mode_arity(v->op, v->aux)>1 ? wt(f->v[v->b].type) : W_I64;
  static const uint8_t integers64[AIR_OP_COUNT]={
    [AIR_ADD]=0x7c,[AIR_SUB]=0x7d,[AIR_MUL]=0x7e,
    [AIR_SDIV]=0x7f,[AIR_UDIV]=0x80,[AIR_SMOD]=0x81,[AIR_UMOD]=0x82,
    [AIR_AND]=0x83,[AIR_OR]=0x84,[AIR_XOR]=0x85,
    [AIR_SHL]=0x86,[AIR_SAR]=0x87,[AIR_SHR]=0x88,
  };
  static const uint8_t integers32[AIR_OP_COUNT]={
    [AIR_ADD]=0x6a,[AIR_SUB]=0x6b,[AIR_MUL]=0x6c,
    [AIR_SDIV]=0x6d,[AIR_UDIV]=0x6e,[AIR_SMOD]=0x6f,[AIR_UMOD]=0x70,
    [AIR_AND]=0x71,[AIR_OR]=0x72,[AIR_XOR]=0x73,
    [AIR_SHL]=0x74,[AIR_SAR]=0x75,[AIR_SHR]=0x76,
  };
  if ((unsigned)v->op < AIR_OP_COUNT && integers64[v->op]) {
    if (!is_int_wt(a) || !is_int_wt(b) || !is_int_wt(t)) return 0;
    GET_AS(v->a, t); GET_AS(v->b, t);
    put(w, t==W_I32 ? integers32[v->op] : integers64[v->op]);
    return 2;
  }
  switch (v->op) {
  case AIR_NOP: return 1;
  case AIR_IMM:
    if (ssa_loc[i]==UINT_MAX && (!ctx->sunk || !ctx->sunk[i])) return 1;
    wasm_emit_imm(w,v);
    return 2;
  case AIR_ARG: {
    unsigned at=wt_abi(v->type);
    if (pt[v->imm]!=at || t==W_V128) return 0;
    local(w,0x20,(unsigned)v->imm);
    if (aux) from_word(w,at);
    if (t==W_I32) put(w,0xa7);
    return 2;
  }
  case AIR_COPY:
    if (a!=t) {
      if (is_int_wt(a) && is_int_wt(t)) { GET_AS(v->a, t); return 2; }
      return 0;
    }
    GET(v->a); return 2;
  case AIR_VGET: {
    unsigned vt=wt(f->vars[v->imm].type);
    if (vt!=t && !(is_int_wt(vt) && is_int_wt(t))) return 0;
    local(w,0x20,(aux?calls->prof.fixed_word_argc:f->argc)+(unsigned)v->imm);
    if (vt!=t) wasm_convert_int(w,f->vars[v->imm].type,t);
    return 2;
  }
  case AIR_VSET: {
    unsigned vt=wt(f->vars[v->imm].type);
    if (vt!=a && !(is_int_wt(vt) && is_int_wt(a))) return 0;
    GET_AS(v->a, vt);
    local(w,0x21,(aux?calls->prof.fixed_word_argc:f->argc)+(unsigned)v->imm);
    return 1;
  }
  case AIR_NEG: case AIR_BNOT: case AIR_ZERO: case AIR_WORD_BUILTIN:
    if (!is_int_wt(a) || !is_int_wt(t)) return 0;
    if (v->op==AIR_WORD_BUILTIN) {
      if(!air_word_builtin_is(v,AIR_WORD_OP_POPCNT))return 0;
      GET_AS(v->a, W_I64);
      put(w, 0x7b); /* i64.popcnt */
      if (t==W_I32) put(w, 0xa7);
      return 2;
    }
    if (v->op==AIR_NEG) {
      if (t==W_I32) { iconst(w,0x41,0); GET_AS(v->a,W_I32); put(w,0x6b); }
      else { iconst(w,0x42,0); GET_AS(v->a,W_I64); put(w,0x7d); }
    } else if (v->op==AIR_BNOT) {
      if (t==W_I32) { GET_AS(v->a,W_I32); iconst(w,0x41,(uint64_t)(int64_t)-1); put(w,0x73); }
      else { GET_AS(v->a,W_I64); iconst(w,0x42,UINT64_MAX); put(w,0x85); }
    } else {
      GET(v->a);
      put(w,a==W_I32 ? 0x45 : 0x50);
      if (t==W_I64) put(w,0xad);
    }
    return 2;
  case AIR_SEXT: case AIR_ZEXT: {
    if (!is_int_wt(a) || !is_int_wt(t) || (v->aux!=1 && v->aux!=2 && v->aux!=4)) return 0;
    if (t==W_I32) {
      GET_AS(v->a, W_I32);
      if (v->aux==1) {
        if (v->op==AIR_SEXT) put(w,0xc0);
        else { iconst(w,0x41,0xff); put(w,0x71); }
      } else if (v->aux==2) {
        if (v->op==AIR_SEXT) put(w,0xc1);
        else { iconst(w,0x41,0xffff); put(w,0x71); }
      }
      return 2;
    }
    if (a==W_I32) {
      GET(v->a);
      if (v->aux==4) put(w,v->op==AIR_SEXT ? 0xac : 0xad);
      else if (v->op==AIR_SEXT) { put(w,v->aux==1 ? 0xc0 : 0xc1); put(w,0xac); }
      else { iconst(w,0x41,v->aux==1 ? 0xff : 0xffff); put(w,0x71); put(w,0xad); }
      return 2;
    }
    GET(v->a);
    if (v->op==AIR_SEXT) put(w,v->aux==1 ? 0xc2 : v->aux==2 ? 0xc3 : 0xc4);
    else { iconst(w,0x42,(UINT64_C(1)<<(v->aux*8))-1); put(w,0x83); }
    return 2;
  }
  case AIR_ICMP: case AIR_FCMP: {
    if (!is_int_wt(t)) return 0;
    if (v->op==AIR_ICMP && (!is_int_wt(a) || !is_int_wt(b))) return 0;
    if (v->op==AIR_FCMP && (a!=b || is_int_wt(a) || a==W_V128)) return 0;
    wasm_cmp_condition_ctx(ctx, i, 0);
    if (t==W_I64) put(w,0xad);
    return 2;
  }
  case AIR_SELECT: {
    unsigned c=wt(f->v[v->c].type);
    if (!is_int_wt(a)) return 0;
    if ((b!=t && !(is_int_wt(b) && is_int_wt(t))) ||
        (c!=t && !(is_int_wt(c) && is_int_wt(t)))) return 0;
    GET_AS(v->b, t); GET_AS(v->c, t);
    if (ctx->sunk && ctx->sunk[v->a] &&
        (f->v[v->a].op==AIR_ICMP || f->v[v->a].op==AIR_FCMP || f->v[v->a].op==AIR_ZERO)) {
      wasm_cmp_condition_ctx(ctx, v->a, 0);
    } else if (a==W_I32) {
      GET(v->a);
    } else {
      GET(v->a); put(w,0x50); put(w,0x45);
    }
    if (t==W_V128) { put(w,0x1c); put(w,1); put(w,W_V128); }
    else put(w,0x1b);
    return 2;
  }
  case AIR_LOAD: case AIR_STORE: {
    int store=v->op==AIR_STORE;
    if (!is_int_wt(a) || !(op=memop(store,(unsigned)v->aux,store?b:t))) return 0;
    if (nfslots && f->v[v->a].op==AIR_FRAME_ADDR) {
      unsigned mw=(unsigned)(v->aux&15u);
      if (!mw) mw=8u;
      unsigned sub_off=0;
      int fs=find_frame_slot_sub(fslots,fwidths,nfslots,(int64_t)f->v[v->a].imm,mw,&sub_off);
      if (fs>=0) {
        unsigned floc=frame_base+(unsigned)fs;
        if (store) {
          if (sub_off!=0) return 0;
          GET(v->b);
          if (ffp[fs] && b==W_I64) from_word(w,W_F64);
          else if (!ffp[fs] && b==W_I32) wasm_convert_int(w,f->v[v->b].type,W_I64);
          else if (!ffp[fs] && b!=W_I64) into_word(w,b);
          local(w,0x21,floc);
          return 1;
        }
        local(w,0x20,floc);
        if (sub_off==4u && mw==4u) {
          iconst(w,0x42,32);
          put(w,(v->aux&16)?0x87:0x88); /* i64.shr_s / i64.shr_u */
          if (t==W_I32) put(w,0xa7);
        } else if (mw<8u) {
          if (t==W_I32) {
            put(w,0xa7);
            if (mw==1u) {
              if (v->aux&16) put(w,0xc0);
              else { iconst(w,0x41,0xff); put(w,0x71); }
            } else if (mw==2u) {
              if (v->aux&16) put(w,0xc1);
              else { iconst(w,0x41,0xffff); put(w,0x71); }
            }
          } else {
            if (v->aux&16) put(w,mw==1u?0xc2:mw==2u?0xc3:0xc4); /* i64.extend{8,16,32}_s */
            else { iconst(w,0x42,(UINT64_C(1)<<(mw*8u))-1u); put(w,0x83); }
          }
        } else {
          if (ffp[fs] && t==W_I64) into_word(w,W_F64);
          else if (!ffp[fs] && t!=W_I64) from_word(w,t);
        }
        return 2;
      }
    }
    unsigned mem_base=v->a;
    uint32_t mem_off=0;
    wasm_match_mem_offset(f,blk_start,v->a,&mem_base,&mem_off);
    address_ctx(ctx,mem_base);
    if (store) GET(v->b);
    put(w,op); put(w,0); uleb(w,mem_off); /* unaligned, folded constant offset */
    return store ? 1 : 2;
  }
  case AIR_FRAME_ADDR:
    if (nfslots && find_frame_slot_sub(fslots,fwidths,nfslots,(int64_t)v->imm,1u,NULL)>=0) return 1;
    if (frame_top==UINT_MAX || t!=W_I64 || !frame_access(f,i,calls->opt?0:1)) return 0;
    local(w,0x20,frame_top); iconst(w,0x42,v->imm); put(w,0x7c);
    return 2;
  case AIR_DATA_ADDR:
    if (!pending->items || t!=W_I64 || v->aux<0) return 0;
    put(w,0x42);
    if (!wasm_reloc_push(pending,(AirReloc){
          AIR_RELOC_WASM_I64,(unsigned)w->len,(unsigned)v->aux,(int64_t)v->imm,10
        })) return 0;
    for (unsigned j=0;j<9;j++) put(w,0x80);
    put(w,0);
    return 2;
  case AIR_WASM_AOT_YIELD:
    if (calls->indirect_type!=1 || a!=W_I64 || b!=W_I64 || t!=W_I64) return 0;
    if (frame_cell!=UINT_MAX)
      enter_nested(w,frame_top,frame_cell,(unsigned)f->frame_size);
    GET(v->a); GET(v->b);
    local(w,0x10,1); /* __aiwn_yield; directly suspends the active stack */
    if (frame_cell!=UINT_MAX) {
      local(w,0x21,ssa_loc[i]);
      leave_nested(w,frame_top,frame_cell);
      return 1;
    }
    return 2;
  case AIR_WASM_TRY:
    if (!calls->opt || a!=W_I64 || t!=W_I64 ||
        frame_top==UINT_MAX || try_target==UINT_MAX) return 0;
    GET(v->a); try_cookie(w,frame_top,(unsigned)f->frame_size);
    put(w,0x37); put(w,3); put(w,0); /* pad[0]: activation cookie */
    GET(v->a); iconst(w,0x42,try_target);
    put(w,0x37); put(w,3); put(w,8); /* pad[1]: catch block */
    iconst(w,0x42,0);
    return 2;
  case AIR_WASM_LONGJMP:
    if (!calls->opt || a!=W_I64 || t!=W_I64) return 0;
    GET(v->a); put(w,0x29); put(w,3); put(w,0);
    GET(v->a); put(w,0x29); put(w,3); put(w,8);
    put(w,0x08); put(w,0); /* throw the shared HolyC tag */
    return 1;
  case AIR_CALL: {
    if (t==W_V128) return 0;
    if (calls->direct) {
      const AirCall *call=&f->calls[v->aux];
      for (unsigned j=0;j<call->nargs;j++) {
        unsigned aid=f->call_args[call->arg_start+j].val;
        GET_AS(aid, wt_abi(f->v[aid].type));
      }
      wasm_call(w,calls->direct[v->aux],UINT_MAX);
      if (t==W_I32) put(w,0xa7);
      return 2;
    }
    if ((!aux && !(calls->opt && calls->opt->call_signature)) || a!=W_I64) return 0;
    const AirCall *call=&f->calls[v->aux];
    for (unsigned j=0;j<call->nargs;j++) {
      const AirCallArg *arg=&f->call_args[call->arg_start+j];
      if ((wt_abi(f->v[arg->val].type)!=W_I64)!=!!arg->is_f64) return 0;
    }
    if (calls->standard_types) {
      call_standard(w,f,call,ssa_loc,v->a,(unsigned)v->aux,calls);
      if (t==W_I32) put(w,0xa7);
      return 2;
    }
    if (frame_cell!=UINT_MAX)
      enter_nested(w,frame_top,frame_cell,(unsigned)f->frame_size);
    call_runtime(w,f,call,ssa_loc,v->a,calls,bundle,v->aux);
    from_word(w,wt_abi(v->type));
    if (t==W_I32) put(w,0xa7);
    if (frame_cell!=UINT_MAX) {
      local(w,0x21,ssa_loc[i]);
      leave_nested(w,frame_top,frame_cell);
      return 1;
    }
    return 2;
  }
  case AIR_UMULHI:
    if (a!=W_I64 || b!=W_I64 || t!=W_I64) return 0;
    mulhi(w,f,ssa_loc,v->a,v->b,scratch); return 2;
  case AIR_MEMORY:
    switch (air_memory_kind(v->op, v->aux)) {
    case AIR_MEM_COMPARE_DIFFERENT: {
    if (a!=W_I64 || b!=W_I64 || t!=W_I64 || !v->imm || v->imm>128) return 0;
    if ((f->target_features & AIR_FEATURE_SIMD128) && v->imm >= 16) {
      unsigned size=(unsigned)v->imm;
      for (unsigned j=0; j*16<size; j++) {
        unsigned off=air_cmp_chunk(j,size,16);
        address(w,f,ssa_loc,v->a,memory64); put(w,0xfd); put(w,0); put(w,0); uleb(w,off);
        address(w,f,ssa_loc,v->b,memory64); put(w,0xfd); put(w,0); put(w,0); uleb(w,off);
        put(w,0xfd); put(w,0x51); /* v128.xor */
        if (j) { put(w,0xfd); put(w,0x50); } /* v128.or */
      }
      put(w,0xfd); put(w,0x53); put(w,0xad); /* v128.any_true; i64.extend_i32_u */
      return 2;
    }
    iconst(w,0x42,0);
    for (unsigned j=0;j<v->imm;) {
      unsigned rem=(unsigned)v->imm-j;
      unsigned width=rem>=8?8:rem>=4?4:rem>=2?2:1;
      unsigned mop=memop(0,width,W_I64);
      address(w,f,ssa_loc,v->a,memory64); put(w,mop); put(w,0); uleb(w,j);
      address(w,f,ssa_loc,v->b,memory64); put(w,mop); put(w,0); uleb(w,j);
      put(w,0x85); put(w,0x84); /* accumulate all differing bits */
      j+=width;
    }
    put(w,0x50); put(w,0x45); put(w,0xad);
    return 2;
  }
    case AIR_MEM_COPY_SNAPSHOT: case AIR_MEM_FILL_BYTE:
    if (!is_int_wt(a) || !v->imm || v->imm>128) return 0;
    address_ctx(ctx,v->a);
    if (air_memory_is(v->op, v->aux, AIR_MEM_COPY_SNAPSHOT)) {
      if (!is_int_wt(b)) return 0;
      address_ctx(ctx,v->b);
    } else {
      iconst(w,0x41,air_memory_fill_byte(v->aux));
    }
    iconst(w,memory64?0x42:0x41,v->imm);
    put(w,0xfc); put(w,air_memory_is(v->op, v->aux, AIR_MEM_COPY_SNAPSHOT)?10:11);
    put(w,0); /* memory index */
    if (air_memory_is(v->op, v->aux, AIR_MEM_COPY_SNAPSHOT)) put(w,0);
    return 1;
    default: return 0;
    }
  case AIR_ATOMIC_RMW: {
    const AirRmw rmw=air_rmw_decode(v->aux);
    const unsigned width=rmw.bytes;
    if (!is_int_wt(a) || !is_int_wt(b) || !is_int_wt(t) || !air_rmw_op_valid(rmw.op) ||
        !air_rmw_width_valid(width) || (unsigned)v->aux>0x148)
      return 0;
    if (t==W_I32 && width<=4u) {
      const unsigned lane=width==4?0:width==1?2:3;
      const unsigned align=width==4?2:width==1?0:1;
      address_ctx(ctx,v->a);
      GET_AS(v->b,W_I32);
      put(w,0xfe); uleb(w,0x1e + 7*rmw.op + lane); uleb(w,align); uleb(w,0);
      if (rmw.signed_old && width<4u) put(w,width==1?0xc0:0xc1);
      return 2;
    }
    const unsigned lane=width==8?1:width==1?4:width==2?5:6;
    const unsigned align=width==8?3:width==1?0:width==2?1:2;
    address_ctx(ctx,v->a);
    GET_AS(v->b,W_I64);
    put(w,0xfe); uleb(w,0x1e + 7*rmw.op + lane); uleb(w,align); uleb(w,0);
    if (rmw.signed_old && width<8) put(w,0xc0+align+2); /* i64.extend{8,16,32}_s */
    if (t==W_I32) put(w,0xa7);
    return 2;
  }
  case AIR_BITOP: {
    const unsigned auxbits=(unsigned)v->aux, kind=auxbits>>1;
    const int locked=(auxbits&1) && kind;
    if (a!=W_I64 || b!=W_I64 || t!=W_I64 || kind>3) return 0;
    /* Use the containing byte as on AIR's RISC targets. The signed
     * arithmetic shift allows bit indices preceding the base address. */
    GET(v->a); GET(v->b); iconst(w,0x42,3); put(w,0x87); put(w,0x7c);
    local(w,0x21,scratch);
    iconst(w,0x42,1); GET(v->b); iconst(w,0x42,7); put(w,0x83); put(w,0x86);
    local(w,0x21,scratch+1);
    local_address(w,scratch,memory64); /* scratch is always a local */
    if (locked) {
      local(w,0x20,scratch+1);
      if (kind==2) { iconst(w,0x42,UINT64_MAX); put(w,0x85); }
      put(w,0xfe); uleb(w,kind==1?0x37:kind==2?0x30:0x3e); put(w,0); put(w,0);
    } else {
      put(w,0x31); put(w,0); put(w,0); /* i64.load8_u */
      if (kind) {
        local(w,0x21,ssa_loc[i]); /* save the old byte */
        local_address(w,scratch,memory64);
        local(w,0x20,ssa_loc[i]);
        local(w,0x20,scratch+1);
        if (kind==2) { iconst(w,0x42,UINT64_MAX); put(w,0x85); }
        put(w,kind==1?0x84:kind==2?0x83:0x85);
        put(w,0x3c); put(w,0); put(w,0); /* i64.store8 */
        local(w,0x20,ssa_loc[i]);
      }
    }
    local(w,0x20,scratch+1);
    put(w,0x83); put(w,0x50); put(w,0x45); put(w,0xad);
    return 2;
  }
  case AIR_ATOMIC_CAS: {
    if (t==W_I32 && (v->aux==1 || v->aux==2 || v->aux==4)) {
      const unsigned cop=v->aux==1?0x4a:v->aux==2?0x4b:0x48;
      const unsigned align=v->aux==1?0:v->aux==2?1:2;
      address_ctx(ctx,v->a);
      GET_AS(v->b,W_I32);
      GET_AS(v->c,W_I32);
      put(w,0xfe); uleb(w,cop); uleb(w,align); uleb(w,0);
      return 2;
    }
    const unsigned cop=v->aux==1?0x4c:v->aux==2?0x4d:v->aux==4?0x4e:0x49;
    const unsigned align=v->aux==1?0:v->aux==2?1:v->aux==4?2:3;
    address_ctx(ctx,v->a);
    GET_AS(v->b,W_I64);
    GET_AS(v->c,W_I64);
    put(w,0xfe); uleb(w,cop); uleb(w,align); uleb(w,0);
    if (t==W_I32) put(w,0xa7);
    return 2;
  }
  case AIR_V128_BIN_MEM: {
    static const uint8_t ops[]={0x4e,0x50,0x51};
    unsigned a_base=v->a, b_base=v->b, c_base=v->c;
    uint32_t a_off=0, b_off=0, c_off=0;
    wasm_match_mem_offset(f, blk_start, v->a, &a_base, &a_off);
    wasm_match_mem_offset(f, blk_start, v->b, &b_base, &b_off);
    wasm_match_mem_offset(f, blk_start, v->c, &c_base, &c_off);
    address(w,f,ssa_loc,a_base,memory64);
    address(w,f,ssa_loc,b_base,memory64);
    wasm_simd_mem_off(w, 0u, b_off); /* v128.load */
    address(w,f,ssa_loc,c_base,memory64);
    wasm_simd_mem_off(w, 0u, c_off);
    put(w,0xfd); put(w,ops[v->aux]);
    wasm_simd_mem_off(w, 11u, a_off); /* v128.store */
    if (ssa_loc[i] == UINT_MAX) return 1;
    if (a_off) { address(w,f,ssa_loc,a_base,memory64); iconst(w,0x42,a_off); put(w,0x7c); }
    else GET(v->a);
    break;
  }
  case AIR_V128_FMA_ACCUM_MEM: {
    /* Wasm relaxed_simd f32x4/f64x2.relaxed_madd lowers to single FMA3/NEON
     * instructions in V8 Turboshaft without canonical-NaN or split-mul-add overhead. */
    if (!(f->target_features & AIR_FEATURE_RELAXED_SIMD) ||
        (v->aux != 4 && v->aux != 8))
      return 0;
    unsigned a_base=v->a, b_base=v->b, c_base=v->c;
    uint32_t a_off=0, b_off=0, c_off=0;
    wasm_match_mem_offset(f, blk_start, v->a, &a_base, &a_off);
    wasm_match_mem_offset(f, blk_start, v->b, &b_base, &b_off);
    wasm_match_mem_offset(f, blk_start, v->c, &c_base, &c_off);
    address(w, f, ssa_loc, a_base, memory64);
    address(w, f, ssa_loc, b_base, memory64); wasm_simd_mem_off(w, 0u, b_off);
    address(w, f, ssa_loc, c_base, memory64); wasm_simd_mem_off(w, 0u, c_off);
    address(w, f, ssa_loc, a_base, memory64); wasm_simd_mem_off(w, 0u, a_off);
    wasm_simd(w, v->aux == 4 ? (v->imm ? 0x106u : 0x105u) : (v->imm ? 0x108u : 0x107u)); /* f32x4/f64x2.relaxed_{n}madd */
    wasm_simd_mem_off(w, 11u, a_off);
    if (ssa_loc[i] == UINT_MAX) return 1;
    if (a_off) { address(w,f,ssa_loc,a_base,memory64); iconst(w,0x42,a_off); put(w,0x7c); }
    else GET(v->a);
    break;
  }
  case AIR_V128_LANE_MEM: {
    if (air_lane_mem_le((unsigned)v->aux)) return 0;
    unsigned lane = air_lane_mem_kind((unsigned)v->aux);
    int acc = ((unsigned)v->aux & AIR_LANE_ACCUMULATE) != 0;
    unsigned width = (unsigned)v->imm;
    if (lane == AIR_LANE_SPLAT) {
      if (acc) return 0;
      unsigned sop = width == 1 ? 7u : width == 2 ? 8u : width == 4 ? 9u : width == 8 ? 10u : 0u;
      if (!sop) return 0;
      unsigned a_base = v->a, b_base = v->b;
      uint32_t a_off = 0, b_off = 0;
      wasm_match_mem_offset(f, blk_start, v->a, &a_base, &a_off);
      wasm_match_mem_offset(f, blk_start, v->b, &b_base, &b_off);
      address(w,f,ssa_loc,a_base,memory64);
      address(w,f,ssa_loc,b_base,memory64);
      wasm_simd_mem_off(w, sop, b_off);
      wasm_simd_mem_off(w, 11u, a_off);
      if (ssa_loc[i] == UINT_MAX) return 1;
      if (a_off) { address(w,f,ssa_loc,a_base,memory64); iconst(w,0x42,a_off); put(w,0x7c); }
      else GET(v->a);
      break;
    }
    if (lane == AIR_LANE_WIDEN_Z || lane == AIR_LANE_WIDEN_S) {
      if (acc) return 0;
      unsigned sw = width & 15u, dw = (width >> 4) & 15u;
      int is_s = lane == AIR_LANE_WIDEN_S;
      address(w,f,ssa_loc,v->a,memory64);
      address(w,f,ssa_loc,v->b,memory64);
      if (sw == 1u && dw == 2u) {
        wasm_simd_mem(w, is_s ? 1u : 2u);
      } else if (sw == 2u && dw == 4u) {
        wasm_simd_mem(w, is_s ? 3u : 4u);
      } else if (sw == 4u && dw == 8u) {
        wasm_simd_mem(w, is_s ? 5u : 6u);
      } else if (sw == 1u && dw == 4u) {
        wasm_simd_mem(w, 92u); /* v128.load32_zero */
        wasm_simd(w, is_s ? 135u : 137u); /* i16x8.extend_low_i8x16_s/u */
        wasm_simd(w, is_s ? 167u : 169u); /* i32x4.extend_low_i16x8_s/u */
      } else if (sw == 2u && dw == 8u) {
        wasm_simd_mem(w, 92u); /* v128.load32_zero */
        wasm_simd(w, is_s ? 167u : 169u); /* i32x4.extend_low_i16x8_s/u */
        wasm_simd(w, is_s ? 199u : 201u); /* i64x2.extend_low_i32x4_s/u */
      } else return 0;
      wasm_simd_mem(w, 11u);
      GET(v->a);
      break;
    }
    if (lane == AIR_LANE_NARROW) {
      if (acc) return 0;
      unsigned sw = width & 15u, dw = (width >> 4) & 15u;
      if (sw <= dw || (16u / sw) * dw < 4u) return 0;
      unsigned nlanes = 16u / sw, out_bytes = nlanes * dw;
      uint8_t idx[16] = {0};
      for (unsigned j = 0; j < nlanes; ++j)
        for (unsigned bb = 0; bb < dw; ++bb)
          idx[j * dw + bb] = (uint8_t)(j * sw + bb);
      address(w,f,ssa_loc,v->a,memory64);
      address(w,f,ssa_loc,v->b,memory64);
      wasm_simd_mem(w, 0u);
      address(w,f,ssa_loc,v->b,memory64);
      wasm_simd_mem(w, 0u);
      wasm_simd(w, 13u); /* i8x16.shuffle */
      for (unsigned j = 0; j < 16; ++j) put(w, idx[j]);
      if (out_bytes == 4u) { wasm_simd_mem(w, 90u); put(w, 0); }      /* v128.store32_lane 0 */
      else if (out_bytes == 8u) { wasm_simd_mem(w, 91u); put(w, 0); } /* v128.store64_lane 0 */
      else return 0;
      GET(v->a);
      break;
    }
    if (lane == AIR_LANE_ADDW32_LO || lane == AIR_LANE_ADDW32_HI) {
      if (width != 4u) return 0;
      unsigned a_base = v->a, b_base = v->b;
      uint32_t a_off = 0, b_off = 0;
      wasm_match_mem_offset(f, blk_start, v->a, &a_base, &a_off);
      wasm_match_mem_offset(f, blk_start, v->b, &b_base, &b_off);
      address(w,f,ssa_loc,a_base,memory64);
      if (acc) { address(w,f,ssa_loc,a_base,memory64); wasm_simd_mem_off(w, 0u, a_off); }
      address(w,f,ssa_loc,b_base,memory64);
      wasm_simd_mem_off(w, 0u, b_off);
      wasm_simd(w, lane == AIR_LANE_ADDW32_LO ? 201u : 202u); /* i64x2.extend_low/high_i32x4_u */
      if (acc) wasm_simd(w, 206u); /* i64x2.add */
      wasm_simd_mem_off(w, 11u, a_off);
      if (ssa_loc[i] == UINT_MAX) return 1;
      if (a_off) { address(w,f,ssa_loc,a_base,memory64); iconst(w,0x42,a_off); put(w,0x7c); }
      else GET(v->a);
      break;
    }
    if (lane == AIR_LANE_MADDW_LO || lane == AIR_LANE_MADDW_HI) {
      if (width != 2u) return 0;
      unsigned a_base = v->a, b_base = v->b, c_base = v->c;
      uint32_t a_off = 0, b_off = 0, c_off = 0;
      wasm_match_mem_offset(f, blk_start, v->a, &a_base, &a_off);
      wasm_match_mem_offset(f, blk_start, v->b, &b_base, &b_off);
      wasm_match_mem_offset(f, blk_start, v->c, &c_base, &c_off);
      address(w,f,ssa_loc,a_base,memory64);
      if (acc) { address(w,f,ssa_loc,a_base,memory64); wasm_simd_mem_off(w, 0u, a_off); }
      address(w,f,ssa_loc,b_base,memory64);
      wasm_simd_mem_off(w, 0u, b_off);
      address(w,f,ssa_loc,c_base,memory64);
      wasm_simd_mem_off(w, 0u, c_off);
      wasm_simd(w, 186u); /* i32x4.dot_i16x8_s */
      wasm_simd(w, lane == AIR_LANE_MADDW_LO ? 199u : 200u); /* i64x2.extend_low/high_i32x4_s */
      if (acc) wasm_simd(w, 206u); /* i64x2.add */
      wasm_simd_mem_off(w, 11u, a_off);
      if (ssa_loc[i] == UINT_MAX) return 1;
      if (a_off) { address(w,f,ssa_loc,a_base,memory64); iconst(w,0x42,a_off); put(w,0x7c); }
      else GET(v->a);
      break;
    }
    if (width != 1u && width != 2u && width != 4u && width != 8u) return 0;
    unsigned sz = (unsigned)__builtin_ctz(width);
    if (lane == AIR_LANE_SHL || lane == AIR_LANE_SHR || lane == AIR_LANE_SAR) {
      if (acc || width == 1u) return 0;
      static const uint16_t shl_ops[4] = {0, 139, 171, 203};
      static const uint16_t sar_ops[4] = {0, 140, 172, 204};
      static const uint16_t shr_ops[4] = {0, 141, 173, 205};
      unsigned sop = lane == AIR_LANE_SHL ? shl_ops[sz] :
                     lane == AIR_LANE_SAR ? sar_ops[sz] : shr_ops[sz];
      unsigned bits = width * 8u;
      /* Load 64-bit unsigned shift count from [rhs] into scratch. */
      address(w,f,ssa_loc,v->c,memory64);
      put(w, 0x29); put(w, 0); put(w, 0); /* i64.load */
      local(w, 0x21, scratch);
      address(w,f,ssa_loc,v->a,memory64);
      if (lane == AIR_LANE_SAR) {
        address(w,f,ssa_loc,v->b,memory64);
        wasm_simd_mem(w, 0u);
        local(w, 0x20, scratch);
        iconst(w, 0x42, bits - 1u);
        local(w, 0x20, scratch);
        iconst(w, 0x42, bits - 1u);
        put(w, 0x54); /* i64.lt_u */
        put(w, 0x1b); /* select: scratch < bits-1 ? scratch : bits-1 */
        put(w, 0xa7); /* i32.wrap_i64 */
        wasm_simd(w, sop);
      } else {
        local(w, 0x20, scratch);
        iconst(w, 0x42, bits);
        put(w, 0x54); /* i64.lt_u */
        put(w, 0x04); put(w, 0x7b); /* if (result v128) */
        address(w,f,ssa_loc,v->b,memory64);
        wasm_simd_mem(w, 0u);
        local(w, 0x20, scratch);
        put(w, 0xa7); /* i32.wrap_i64 */
        wasm_simd(w, sop);
        put(w, 0x05); /* else */
        wasm_simd(w, 12u); /* v128.const 0 */
        for (unsigned j = 0; j < 16; ++j) put(w, 0);
        put(w, 0x0b); /* end */
      }
      wasm_simd_mem(w, 11u);
      GET(v->a);
      break;
    }
    if (lane == AIR_LANE_MIN_S && sz == 3) {
      /* Wasm SIMD128 lacks i64x2.min_s; emulate via i64x2.gt_s + relaxed_laneselect
       * (single blendvpd in V8 x64) or v128.bitselect. */
      unsigned lhs_v = acc ? v->a : v->b;
      unsigned rhs_v = acc ? v->b : v->c;
      address(w,f,ssa_loc,v->a,memory64);
      address(w,f,ssa_loc,rhs_v,memory64); wasm_simd_mem(w, 0u);
      address(w,f,ssa_loc,lhs_v,memory64); wasm_simd_mem(w, 0u);
      address(w,f,ssa_loc,lhs_v,memory64); wasm_simd_mem(w, 0u);
      address(w,f,ssa_loc,rhs_v,memory64); wasm_simd_mem(w, 0u);
      wasm_simd(w, 217u); /* i64x2.gt_s: mask = (lhs > rhs) -> pick rhs else lhs */
      wasm_simd(w, (f->target_features & AIR_FEATURE_RELAXED_SIMD) ? 0x10cu : 82u);
      wasm_simd_mem(w, 11u);
      GET(v->a);
      break;
    }
    if (lane == AIR_LANE_MAX_S && sz == 3) {
      unsigned lhs_v = acc ? v->a : v->b;
      unsigned rhs_v = acc ? v->b : v->c;
      address(w,f,ssa_loc,v->a,memory64);
      address(w,f,ssa_loc,lhs_v,memory64); wasm_simd_mem(w, 0u);
      address(w,f,ssa_loc,rhs_v,memory64); wasm_simd_mem(w, 0u);
      address(w,f,ssa_loc,lhs_v,memory64); wasm_simd_mem(w, 0u);
      address(w,f,ssa_loc,rhs_v,memory64); wasm_simd_mem(w, 0u);
      wasm_simd(w, 217u); /* i64x2.gt_s: mask = (lhs > rhs) -> pick lhs else rhs */
      wasm_simd(w, (f->target_features & AIR_FEATURE_RELAXED_SIMD) ? 0x10cu : 82u);
      wasm_simd_mem(w, 11u);
      GET(v->a);
      break;
    }
    /* Binary / accumulate lane ops. */
    unsigned sop = 0;
    static const uint16_t add_ops[4]    = {110, 142, 174, 206};
    static const uint16_t sub_ops[4]    = {113, 145, 177, 209};
    static const uint16_t mins_ops[4]   = {118, 150, 182, 0};
    static const uint16_t minu_ops[4]   = {119, 151, 183, 0};
    static const uint16_t maxs_ops[4]   = {120, 152, 184, 0};
    static const uint16_t maxu_ops[4]   = {121, 153, 185, 0};
    static const uint16_t cmpeq_ops[4]  = {35,  45,  55,  214};
    static const uint16_t cmpsgt_ops[4] = {39,  49,  59,  217};
    static const uint16_t cmpsge_ops[4] = {43,  53,  63,  219};
    switch (lane) {
    case AIR_LANE_AND:    sop = 78u; break;
    case AIR_LANE_ANDN:   sop = 79u; break;
    case AIR_LANE_OR:     sop = 80u; break;
    case AIR_LANE_XOR:    sop = 81u; break;
    case AIR_LANE_ADD:    sop = add_ops[sz]; break;
    case AIR_LANE_SUB:    sop = sub_ops[sz]; break;
    case AIR_LANE_SUBUS:  sop = sz == 0 ? 115u : sz == 1 ? 147u : 0u; break;
    case AIR_LANE_MUL:    sop = sz == 1 ? 149u : sz == 2 ? 181u : sz == 3 ? 213u : 0u; break;
    case AIR_LANE_MIN_S:  sop = mins_ops[sz]; break;
    case AIR_LANE_MIN_U:  sop = minu_ops[sz]; break;
    case AIR_LANE_MAX_S:  sop = maxs_ops[sz]; break;
    case AIR_LANE_MAX_U:  sop = maxu_ops[sz]; break;
    case AIR_LANE_FADD:   sop = sz == 2 ? 228u : sz == 3 ? 240u : 0u; break;
    case AIR_LANE_FSUB:   sop = sz == 2 ? 229u : sz == 3 ? 241u : 0u; break;
    case AIR_LANE_FMUL:   sop = sz == 2 ? 230u : sz == 3 ? 242u : 0u; break;
    case AIR_LANE_FDIV:   sop = sz == 2 ? 231u : sz == 3 ? 243u : 0u; break;
    case AIR_LANE_FMIN:
      /* Relaxed f32x4/f64x2.relaxed_min lowers to single hardware minps/minpd/fminnm
       * instead of 6-instruction IEEE NaN/signed-zero canonicalization in V8. */
      if (f->target_features & AIR_FEATURE_RELAXED_SIMD)
        sop = sz == 2 ? 0x10du : sz == 3 ? 0x10fu : 0u;
      else
        sop = sz == 2 ? 232u : sz == 3 ? 244u : 0u;
      break;
    case AIR_LANE_FMAX:
      if (f->target_features & AIR_FEATURE_RELAXED_SIMD)
        sop = sz == 2 ? 0x10eu : sz == 3 ? 0x110u : 0u;
      else
        sop = sz == 2 ? 233u : sz == 3 ? 245u : 0u;
      break;
    case AIR_LANE_FSQRT: {
      if (acc || (sz != 2 && sz != 3)) return 0;
      unsigned a_base = v->a, b_base = v->b;
      uint32_t a_off = 0, b_off = 0;
      wasm_match_mem_offset(f, blk_start, v->a, &a_base, &a_off);
      wasm_match_mem_offset(f, blk_start, v->b, &b_base, &b_off);
      address(w, f, ssa_loc, a_base, memory64);
      address(w, f, ssa_loc, b_base, memory64);
      wasm_simd_mem_off(w, 0u, b_off);
      wasm_simd(w, sz == 2 ? 227u : 239u); /* f32x4.sqrt / f64x2.sqrt */
      wasm_simd_mem_off(w, 11u, a_off);
      if (ssa_loc[i] == UINT_MAX) return 1;
      if (a_off) { address(w,f,ssa_loc,a_base,memory64); iconst(w,0x42,a_off); put(w,0x7c); }
      else GET(v->a);
      goto done_simd_mem;
    }
    case AIR_LANE_CMPEQ:  sop = cmpeq_ops[sz]; break;
    case AIR_LANE_CMPSGT: sop = cmpsgt_ops[sz]; break;
    case AIR_LANE_CMPSGE: sop = cmpsge_ops[sz]; break;
    default: return 0;
    }
    if (!sop) return 0;
    unsigned lhs_v = acc ? v->a : v->b;
    unsigned rhs_v = acc ? v->b : v->c;
    unsigned a_base = v->a, l_base = lhs_v, r_base = rhs_v;
    uint32_t a_off = 0, l_off = 0, r_off = 0;
    wasm_match_mem_offset(f, blk_start, v->a, &a_base, &a_off);
    wasm_match_mem_offset(f, blk_start, lhs_v, &l_base, &l_off);
    wasm_match_mem_offset(f, blk_start, rhs_v, &r_base, &r_off);
    address(w,f,ssa_loc,a_base,memory64);
    if (lane == AIR_LANE_ANDN) {
      /* Wasm v128.andnot(a, b) = a & ~b; AIR ANDN = (~lhs) & rhs = rhs & ~lhs. */
      address(w,f,ssa_loc,r_base,memory64);
      wasm_simd_mem_off(w, 0u, r_off);
      address(w,f,ssa_loc,l_base,memory64);
      wasm_simd_mem_off(w, 0u, l_off);
    } else {
      address(w,f,ssa_loc,l_base,memory64);
      wasm_simd_mem_off(w, 0u, l_off);
      address(w,f,ssa_loc,r_base,memory64);
      wasm_simd_mem_off(w, 0u, r_off);
    }
    wasm_simd(w, sop);
    wasm_simd_mem_off(w, 11u, a_off);
    if (ssa_loc[i] == UINT_MAX) return 1;
    if (a_off) { address(w,f,ssa_loc,a_base,memory64); iconst(w,0x42,a_off); put(w,0x7c); }
    else GET(v->a);
  done_simd_mem:
    break;
  }
  case AIR_VEC_CMP_MASK: {
    unsigned cc = (unsigned)v->aux & 15u;
    int is_fp = ((unsigned)v->aux & (unsigned)AIR_CMP_MASK_FP) != 0;
    unsigned width = (unsigned)v->imm;
    if (f->v[v->a].type == AIR_SVEC) {
      if (air_val_vec_bytes(&f->v[v->a]) != 16u || f->v[v->b].type != AIR_SVEC) return 0;
      if (!wasm_emit_svec_cmp_mask(ctx, v->a, v->b, cc, is_fp, width)) return 0;
      break;
    }
    if (!(f->target_features & AIR_FEATURE_SIMD128)) return 0;
    if (cc > AIR_CC_SGE || (width != 1u && width != 2u && width != 4u && width != 8u)) return 0;
    unsigned sz = (unsigned)__builtin_ctz(width);
    static const uint16_t bmask_ops[4] = {100, 132, 164, 196};
    static const uint16_t f32_cmp[6]   = {65, 66, 67, 69, 68, 70};     /* eq,ne,lt,le,gt,ge */
    static const uint16_t f64_cmp[6]   = {71, 72, 73, 75, 74, 76};
    static const uint16_t i8_cmp[6]    = {35, 36, 37, 41, 39, 43};
    static const uint16_t i16_cmp[6]   = {45, 46, 47, 51, 49, 53};
    static const uint16_t i32_cmp[6]   = {55, 56, 57, 61, 59, 63};
    static const uint16_t i64_cmp[6]   = {214, 215, 216, 218, 217, 219};
    unsigned cop = is_fp ? (sz == 2 ? f32_cmp[cc] : sz == 3 ? f64_cmp[cc] : 0u)
                         : (sz == 0 ? i8_cmp[cc] : sz == 1 ? i16_cmp[cc]
                          : sz == 2 ? i32_cmp[cc] : i64_cmp[cc]);
    if (!cop) return 0;
    unsigned a_base = v->a, b_base = v->b;
    uint32_t a_off = 0, b_off = 0;
    wasm_match_mem_offset(f, blk_start, v->a, &a_base, &a_off);
    wasm_match_mem_offset(f, blk_start, v->b, &b_base, &b_off);
    address(w, f, ssa_loc, a_base, memory64); wasm_simd_mem_off(w, 0u, a_off);
    address(w, f, ssa_loc, b_base, memory64); wasm_simd_mem_off(w, 0u, b_off);
    wasm_simd(w, cop);
    wasm_simd(w, bmask_ops[sz]); /* i{8,16,32,64}x*.bitmask -> i32 */
    put(w, 0xad);                /* i64.extend_i32_u */
    break;
  }
  case AIR_V128_LOAD: {
    if (v->type != AIR_SVEC || (v->vec_bytes && v->vec_bytes != 16u)) return 0;
    unsigned base = v->a; uint32_t off = 0;
    wasm_match_mem_offset(f, blk_start, v->a, &base, &off);
    address_ctx(ctx, base);
    wasm_simd_mem_off(w, 0u, off);
    break;
  }
  case AIR_V128_STORE: {
    if (f->v[v->b].type != AIR_SVEC || (f->v[v->b].vec_bytes && f->v[v->b].vec_bytes != 16u)) return 0;
    unsigned base = v->a; uint32_t off = 0;
    wasm_match_mem_offset(f, blk_start, v->a, &base, &off);
    address_ctx(ctx, base);
    GET(v->b);
    wasm_simd_mem_off(w, 11u, off);
    return 1;
  }
  case AIR_V128_SPLAT_RR: {
    if (v->type != AIR_SVEC || (v->vec_bytes && v->vec_bytes != 16u)) return 0;
    unsigned eb = (unsigned)v->imm;
    if (eb != 1u && eb != 2u && eb != 4u && eb != 8u) return 0;
    if (a == W_F32 && eb == 4u) { GET(v->a); wasm_simd(w, 19u); break; }
    if (a == W_F64 && eb == 8u) { GET(v->a); wasm_simd(w, 20u); break; }
    if (!is_int_wt(a)) return 0;
    if (eb == 8u) { GET_AS(v->a, W_I64); wasm_simd(w, 18u); }
    else { GET_AS(v->a, W_I32); wasm_simd(w, eb == 1u ? 15u : eb == 2u ? 16u : 17u); }
    break;
  }
  case AIR_V128_LANE_RR: {
    if (v->type != AIR_SVEC || (v->vec_bytes && v->vec_bytes != 16u)) return 0;
    unsigned lane = (unsigned)v->aux, eb = (unsigned)v->imm;
    if (eb != 1u && eb != 2u && eb != 4u && eb != 8u) return 0;
    unsigned sz = (unsigned)__builtin_ctz(eb);
    if (lane == AIR_LANE_FSQRT) {
      if (sz != 2u && sz != 3u) return 0;
      GET(v->a); wasm_simd(w, sz == 2u ? 227u : 239u); break;
    }
    if (lane == AIR_LANE_ANDN) { GET(v->b); GET(v->a); wasm_simd(w, 79u); break; }
    unsigned sop = wasm_simd_lane_op(lane, sz, f->target_features);
    if (!sop) return 0;
    GET(v->a); GET(v->b); wasm_simd(w, sop);
    break;
  }
  case AIR_V256_FMADD_RR: {
    if (v->type != AIR_SVEC || v->vec_bytes != 16u || v->aux != 0 ||
        (v->imm != 4u && v->imm != 8u)) return 0;
    int is_f32 = v->imm == 4u;
    if (f->target_features & AIR_FEATURE_RELAXED_SIMD) {
      GET(v->a); GET(v->b); GET(v->c);
      wasm_simd(w, is_f32 ? 0x105u : 0x107u);
    } else {
      GET(v->a); GET(v->b);
      wasm_simd(w, is_f32 ? 230u : 242u);
      GET(v->c);
      wasm_simd(w, is_f32 ? 228u : 240u);
    }
    break;
  }
  case AIR_SVEC_VL: {
    unsigned eb = air_svec_elem_bytes((AirType)v->imm);
    if (!eb || !is_int_wt(t)) return 0;
    iconst(w, t == W_I32 ? 0x41 : 0x42, 16u / eb);
    break;
  }
  case AIR_SVEC_SETVL: {
    unsigned eb = air_svec_elem_bytes((AirType)v->imm);
    if (!eb || !is_int_wt(t)) return 0;
    uint64_t vl = 16u / eb;
    if (t == W_I32) {
      GET_AS(v->a, W_I32); iconst(w, 0x41, vl);
      GET_AS(v->a, W_I32); iconst(w, 0x41, vl); put(w, 0x49); /* i32.lt_u */
    } else {
      GET_AS(v->a, W_I64); iconst(w, 0x42, vl);
      GET_AS(v->a, W_I64); iconst(w, 0x42, vl); put(w, 0x54); /* i64.lt_u */
    }
    put(w, 0x1b);
    break;
  }
  case AIR_SVEC_LOAD: {
    if (v->type != AIR_SVEC || (v->vec_bytes && v->vec_bytes != 16u)) return 0;
    unsigned base = v->a; uint32_t off = 0;
    wasm_match_mem_offset(f, blk_start, v->a, &base, &off);
    address_ctx(ctx, base);
    switch (v->aux) {
    case 0: wasm_simd_mem_off(w, 0u, off); break; /* v128.load */
    case 1: /* I8 -> I32 */
      wasm_simd_mem_off(w, 92u, off); wasm_simd(w, 135u); wasm_simd(w, 167u); break;
    case 2: /* I16 -> I32 */
      wasm_simd_mem_off(w, 3u, off); break;
    case 3: /* I32 -> I64 */
      wasm_simd_mem_off(w, 5u, off); break;
    case 4: /* U8 -> I32 */
      wasm_simd_mem_off(w, 92u, off); wasm_simd(w, 137u); wasm_simd(w, 169u); break;
    case 5: /* U16 -> I32 */
      wasm_simd_mem_off(w, 4u, off); break;
    case 6: /* U32 -> I64 */
      wasm_simd_mem_off(w, 6u, off); break;
    default: return 0;
    }
    break;
  }
  case AIR_SVEC_STORE: {
    if (f->v[v->b].type != AIR_SVEC || (f->v[v->b].vec_bytes && f->v[v->b].vec_bytes != 16u)) return 0;
    unsigned base = v->a; uint32_t off = 0;
    wasm_match_mem_offset(f, blk_start, v->a, &base, &off);
    address_ctx(ctx, base);
    GET(v->b);
    wasm_simd_mem_off(w, 11u, off);
    return 1;
  }
  case AIR_SVEC_SPLAT: {
    AirType et = (AirType)v->imm;
    unsigned eb = air_svec_elem_bytes(et);
    if (!eb || v->type != AIR_SVEC) return 0;
    if (et == AIR_F32) { GET(v->a); wasm_simd(w, 19u); break; }
    if (et == AIR_F64) { GET(v->a); wasm_simd(w, 20u); break; }
    if (eb == 8u) { GET_AS(v->a, W_I64); wasm_simd(w, 18u); }
    else { GET_AS(v->a, W_I32); wasm_simd(w, eb == 1u ? 15u : eb == 2u ? 16u : 17u); }
    break;
  }
  case AIR_SVEC_LANE: {
    AirType et = (AirType)v->imm;
    unsigned eb = air_svec_elem_bytes(et), lane = (unsigned)v->aux;
    if (!eb || v->type != AIR_SVEC) return 0;
    unsigned sz = (unsigned)__builtin_ctz(eb);
    if (lane == AIR_LANE_FSQRT) {
      if (sz != 2u && sz != 3u) return 0;
      GET(v->a); wasm_simd(w, sz == 2u ? 227u : 239u); break;
    }
    if (lane == AIR_LANE_SPLAT_LAST) {
      if (ctx->vscratch == UINT_MAX) return 0;
      GET(v->a); local(w, 0x22, ctx->vscratch); local(w, 0x20, ctx->vscratch);
      wasm_simd(w, 13u);
      unsigned start = 16u - eb;
      for (unsigned j = 0; j < 16u; j++) put(w, start + (j % eb));
      break;
    }
    if (lane == AIR_LANE_SCAN_ADD && (eb == 4u || eb == 8u)) {
      if (ctx->vscratch == UINT_MAX) return 0;
      GET(v->a);
      if (eb == 8u) {
        local(w, 0x22, ctx->vscratch);
        wasm_simd(w, 12u); for (unsigned j = 0; j < 16u; j++) put(w, 0);
        local(w, 0x20, ctx->vscratch);
        wasm_simd(w, 13u);
        for (unsigned j = 0; j < 8u; j++) put(w, j);
        for (unsigned j = 0; j < 8u; j++) put(w, 16u + j);
        wasm_simd(w, 206u); /* i64x2.add */
      } else {
        local(w, 0x22, ctx->vscratch);
        wasm_simd(w, 12u); for (unsigned j = 0; j < 16u; j++) put(w, 0);
        local(w, 0x20, ctx->vscratch);
        wasm_simd(w, 13u);
        for (unsigned j = 0; j < 4u; j++) put(w, j);
        for (unsigned j = 0; j < 12u; j++) put(w, 16u + j);
        wasm_simd(w, 174u); /* i32x4.add */
        local(w, 0x22, ctx->vscratch);
        wasm_simd(w, 12u); for (unsigned j = 0; j < 16u; j++) put(w, 0);
        local(w, 0x20, ctx->vscratch);
        wasm_simd(w, 13u);
        for (unsigned j = 0; j < 8u; j++) put(w, j);
        for (unsigned j = 0; j < 8u; j++) put(w, 16u + j);
        wasm_simd(w, 174u); /* i32x4.add */
      }
      break;
    }
    if (lane == AIR_LANE_ANDN) { GET(v->b); GET(v->a); wasm_simd(w, 79u); break; }
    unsigned sop = wasm_simd_lane_op(lane, sz, f->target_features);
    if (!sop) return 0;
    GET(v->a); GET(v->b); wasm_simd(w, sop);
    break;
  }
  case AIR_SVEC_FMADD: {
    AirType et = (AirType)v->imm;
    if ((et != AIR_F32 && et != AIR_F64) || v->type != AIR_SVEC) return 0;
    int is_f32 = et == AIR_F32;
    if (f->target_features & AIR_FEATURE_RELAXED_SIMD) {
      GET(v->a); GET(v->b); GET(v->c);
      wasm_simd(w, is_f32 ? 0x105u : 0x107u);
    } else {
      GET(v->a); GET(v->b);
      wasm_simd(w, is_f32 ? 230u : 242u); /* f32x4/f64x2.mul */
      GET(v->c);
      wasm_simd(w, is_f32 ? 228u : 240u); /* f32x4/f64x2.add */
    }
    break;
  }
  case AIR_SVEC_CMP_MASK: {
    AirType et = (AirType)v->imm;
    unsigned eb = air_svec_elem_bytes(et);
    if (!wasm_emit_svec_cmp_mask(ctx, v->a, v->b, (unsigned)v->aux,
                                 air_is_float_type(et), eb)) return 0;
    if (t == W_I32) put(w, 0xa7);
    break;
  }
  case AIR_SVEC_REDUCE: {
    AirType et = (AirType)v->imm;
    if (!wasm_emit_svec_reduce(ctx, v->a, et, (unsigned)v->aux, t)) return 0;
    break;
  }
  case AIR_SVEC_EXTRACT: {
    AirType et = (AirType)v->imm;
    unsigned eb = air_svec_elem_bytes(et);
    if (!eb) return 0;
    unsigned nlanes = 16u / eb;
    if (f->v[v->b].op == AIR_IMM && f->v[v->b].imm < nlanes) {
      GET(v->a);
      wasm_emit_extract_lane(w, et, (unsigned)f->v[v->b].imm, t);
      break;
    }
    if (ctx->vscratch == UINT_MAX) return 0;
    GET(v->a); local(w, 0x21, ctx->vscratch);
    /* Dynamic lane select chain over 0..nlanes-1. */
    local(w, 0x20, ctx->vscratch);
    wasm_emit_extract_lane(w, et, 0, t);
    for (unsigned lane_i = 1; lane_i < nlanes; lane_i++) {
      local(w, 0x20, ctx->vscratch);
      wasm_emit_extract_lane(w, et, lane_i, t);
      GET_AS(v->b, W_I32); iconst(w, 0x41, lane_i); put(w, 0x46); /* i32.eq */
      /* Stack has: prev, lane_i_val, (idx == lane_i) -> select(lane_i_val, prev, eq) */
      /* Wait: select pops c, val2 (false), val1 (true), so emit lane_i_val first! */
      /* Already pushed prev first; use (idx != lane_i) so prev is chosen when != */
      put(w, 0x45); /* i32.eqz -> idx != lane_i */
      put(w, 0x1b);
    }
    break;
  }
  case AIR_FADD: case AIR_FSUB: case AIR_FMUL: case AIR_FDIV:
    if (a!=t || b!=t || is_int_wt(t) || t==W_V128) return 0;
    arity=2;
    op=(t==W_F32?0x92:0xa0)+(v->op-AIR_FADD);
    break;
  case AIR_FABS: case AIR_FNEG: case AIR_FSQRT:
    if (a!=t || is_int_wt(t) || t==W_V128) return 0;
    arity=1;
    op=(t==W_F32?0x8b:0x99)+(v->op==AIR_FABS?0:v->op==AIR_FNEG?1:6);
    break;
  case AIR_FCONVERT:
    if (is_int_wt(a) || is_int_wt(t) || a==W_V128 || t==W_V128 || a==t) return 0;
    arity=1; op=t==W_F32 ? 0xb6 : 0xbb; break;
  case AIR_I2F: case AIR_U2F:
    if (!is_int_wt(a) || is_int_wt(t) || t==W_V128) return 0;
    arity=1;
    if (a==W_I32) op=(t==W_F32?0xb2:0xb7)+(v->op==AIR_U2F);
    else op=(t==W_F32?0xb4:0xb9)+(v->op==AIR_U2F);
    break;
  case AIR_F2I: case AIR_F2U:
    if (is_int_wt(a) || a==W_V128 || !is_int_wt(t)) return 0;
    GET(v->a); put(w,0xfc);
    if (t==W_I32) put(w,(a==W_F32?0:2)+(v->op==AIR_F2U));
    else put(w,(a==W_F32?4:6)+(v->op==AIR_F2U));
    break;
  case AIR_BITCAST_I2F:
    if (!is_int_wt(a) || is_int_wt(t) || t==W_V128) return 0;
    if (t==W_F32) { GET_AS(v->a, W_I32); put(w,0xbe); }
    else { GET_AS(v->a, W_I64); put(w,0xbf); }
    break;
  case AIR_BITCAST_F2I:
    if (is_int_wt(a) || a==W_V128 || !is_int_wt(t)) return 0;
    GET(v->a); put(w,a==W_F32?0xbc:0xbd);
    if (a==W_F32 && t==W_I64) put(w,0xad);
    else if (a==W_F64 && t==W_I32) put(w,0xa7);
    break;
  default: return 0;
  }
  if (arity) { GET(v->a); if (arity==2) GET(v->b); put(w,op); }
  return 2;
}
#undef GET
#undef GET_AS

/* Each backedge to h extends one lexical loop interval [h,end). Accept a
 * forest of nested/disjoint intervals; no edge may enter an interval except
 * at its header. Structured loops are critical for V8:
 * - Liftoff only pins loop-read locals (<29) and hoists memory0 base outside
 *   the outer loop dispatch when inner loops remain nested.
 * - Turboshaft builds nested NewLoopHeader()s for LICM and memory64 bounds-check
 *   hoisting instead of flattening the entire function into a SwitchOp outer loop. */
typedef struct {
  unsigned end, parent, labels, closes;
  unsigned forward_level, loop_level, active;
} WasmRegion;

static unsigned branch_depth(const WasmRegion *p,unsigned k,unsigned dst) {
  if (!p) return dst-k-1; /* ordered CFG, or a dispatcher's direct forward edge */
  return p[k].active-(dst<=k ? p[dst].loop_level : p[dst].forward_level);
}

static void wasm_switch_jump(Wasm *w, const WasmRegion *regions,
                             unsigned dst, unsigned k, unsigned nb,
                             unsigned depth, int dispatch, unsigned pc) {
  if (dispatch) {
    iconst(w, 0x41, dst);
    local(w, 0x21, pc);
    local(w, 0x0c, nb - k + depth);
  } else local(w, 0x0c, branch_depth(regions, k, dst) + depth);
}

static void wasm_switch_jcc(Wasm *w, const WasmRegion *regions,
                            unsigned dst, unsigned k, unsigned nb,
                            unsigned depth, int dispatch, unsigned pc) {
  if (!dispatch) {
    local(w, 0x0d, branch_depth(regions, k, dst) + depth);
  } else {
    put(w, 0x04); put(w, 0x40); /* if */
    wasm_switch_jump(w, regions, dst, k, nb, depth + 1, 1, pc);
    put(w, 0x0b);
  }
}

static void wasm_switch_index(Wasm *w, unsigned sel, uint64_t first, int is32);

static void wasm_switch_tree(Wasm *w, const WasmRegion *regions,
                             const AirSwitchCase *c, unsigned n,
                             unsigned dft, unsigned sel, int is32, unsigned k, unsigned nb,
                             unsigned depth, int dispatch, unsigned pc) {
  if (n <= 3) {
    for (unsigned j = 0; j < n; j++) {
      if (c[j].span) {
        wasm_switch_index(w, sel, c[j].key, is32);
        iconst(w, is32 ? 0x41 : 0x42, is32 ? (uint64_t)(int64_t)(int32_t)c[j].span : c[j].span);
        put(w, is32 ? 0x4d : 0x58); /* i32/i64.le_u */
      } else {
        local(w, 0x20, sel);
        iconst(w, is32 ? 0x41 : 0x42, is32 ? (uint64_t)(int64_t)(int32_t)c[j].key : c[j].key);
        put(w, is32 ? 0x46 : 0x51); /* i32/i64.eq */
      }
      wasm_switch_jcc(w, regions, c[j].block, k, nb, depth, dispatch, pc);
    }
    wasm_switch_jump(w, regions, dft, k, nb, depth, dispatch, pc);
    return;
  }
  unsigned mid = n / 2;
  local(w, 0x20, sel);
  iconst(w, is32 ? 0x41 : 0x42, is32 ? (uint64_t)(int64_t)(int32_t)c[mid].key : c[mid].key);
  put(w, is32 ? 0x48 : 0x53); /* i32/i64.lt_s */
  put(w, 0x04); put(w, 0x40);
  wasm_switch_tree(w, regions, c, mid, dft, sel, is32, k, nb, depth + 1, dispatch, pc);
  put(w, 0x05);
  wasm_switch_tree(w, regions, c + mid, n - mid, dft, sel, is32, k, nb, depth + 1, dispatch, pc);
  put(w, 0x0b);
  /* Both arms branch away. State that explicitly for the Wasm validator. */
  put(w, 0x00);
}

static void wasm_switch_index(Wasm *w, unsigned sel, uint64_t first, int is32) {
  local(w, 0x20, sel);
  if (first) {
    iconst(w, is32 ? 0x41 : 0x42, is32 ? (uint64_t)(int64_t)(int32_t)(0 - first) : (0 - first));
    put(w, is32 ? 0x6a : 0x7c);
  }
}

static void wasm_switch_compact(Wasm *w, const WasmRegion *regions,
                                AirSwitchKind kind, const AirSwitchCompact *p,
                                unsigned dft, unsigned sel, int is32, unsigned k, unsigned nb,
                                int dispatch, unsigned pc) {
  const AirSwitchRun *r = p->runs;
  if (kind == AIR_SWITCH_BITS) {
    if (p->guarded) {
      wasm_switch_index(w, sel, r->first, is32);
      uint64_t d = r->last - r->first;
      iconst(w, is32 ? 0x41 : 0x42, is32 ? (uint64_t)(int64_t)(int32_t)d : d);
      put(w, is32 ? 0x4b : 0x56); /* i32/i64.gt_u */
      wasm_switch_jcc(w, regions, dft, k, nb, 0, dispatch, pc);
    }
    iconst(w, 0x42, p->mask);
    wasm_switch_index(w, sel, r->first, is32);
    if (is32) put(w, 0xad); /* i64.extend_i32_u */
    put(w, 0x88); /* i64.shr_u */
    put(w, 0xa7); /* i32.wrap_i64 */
    iconst(w, 0x41, 1);
    put(w, 0x71); /* i32.and */
    wasm_switch_jcc(w, regions, r->target, k, nb, 0, dispatch, pc);
  } else if (!p->guarded) {
    dft = r->target;
  } else for (unsigned j = 0; j < p->nruns; j++, r++) {
    if (r->first == r->last) {
      local(w, 0x20, sel);
      iconst(w, is32 ? 0x41 : 0x42, is32 ? (uint64_t)(int64_t)(int32_t)r->first : r->first);
      put(w, is32 ? 0x46 : 0x51); /* i32/i64.eq */
    } else {
      wasm_switch_index(w, sel, r->first, is32);
      uint64_t d = r->last - r->first;
      iconst(w, is32 ? 0x41 : 0x42, is32 ? (uint64_t)(int64_t)(int32_t)d : d);
      put(w, is32 ? 0x4d : 0x58); /* i32/i64.le_u */
    }
    wasm_switch_jcc(w, regions, r->target, k, nb, 0, dispatch, pc);
  }
  wasm_switch_jump(w, regions, dft, k, nb, 0, dispatch, pc);
}

static void wasm_emit_switch(Wasm *w, const AirFunction *f, const WasmRegion *regions,
                             const AirBlock *b, unsigned k, unsigned nb,
                             unsigned sel, int is32, int dispatch, unsigned pc) {
  const AirSwitch *sw = &f->switches[b->target];
  unsigned dft = air_switch_case_body(f, sw->default_block);
  const AirSwitchCase *c = sw->count ? f->switch_cases + sw->start : NULL;
  AirSwitchCompact compact;
  AirSwitchKind kind = air_switch_compact(f, b, &compact);
  if (kind != AIR_SWITCH_GENERAL) {
    wasm_switch_compact(w, regions, kind, &compact, dft, sel, is32, k, nb, dispatch, pc);
    return;
  }
  AirSwitchPlan p = air_switch_plan(f, b);
  if (!p.span || dispatch) {
    wasm_switch_tree(w, regions, c, sw->count, dft, sel, is32, k, nb, 0, dispatch, pc);
    return;
  }
  if (p.guarded && !is32) {
    local(w, 0x20, sel);
    if (p.first) { iconst(w, 0x42, 0 - p.first); put(w, 0x7c); }
    iconst(w, 0x42, p.span);
    put(w, 0x5a); /* i64.ge_u, before narrowing */
    local(w, 0x0d, branch_depth(regions, k, dft));
  }
  wasm_switch_index(w, sel, p.first, is32);
  if (!is32) put(w, 0xa7); /* i32.wrap_i64 */
  local(w, 0x0e, p.span);
  for (unsigned i = 0, j = 0; i < p.span; i++) {
    unsigned dst = air_switch_table_target(c, sw->count, &j, p.first + i, dft);
    uleb(w, branch_depth(regions, k, dst));
  }
  uleb(w, branch_depth(regions, k, dft));
}

static int backedge(const AirFunction *f,unsigned k) {
  const AirBlock *b=&f->block[k];
  if (air_block_has_backedge(b, k)) return 1;
  if (b->exit!=AIR_SWITCH) return 0;
  const AirSwitch *sw=&f->switches[b->target];
  if (sw->default_block<=k) return 1;
  for (unsigned j=0;j<sw->count;j++)
    if (f->switch_cases[sw->start+j].block<=k) return 1;
  return 0;
}

static int switch_target_ok(const WasmRegion *p,unsigned root,unsigned k,unsigned dst) {
  if (dst>k) {
    unsigned landing=p[dst].parent;
    if (landing!=root && k<landing) return 0;
  }
  return 1;
}

static WasmRegion *structured_loops(const AirFunction *f) {
  unsigned root=f->nb, owner=root;
  WasmRegion *p=calloc((size_t)root+1,sizeof *p);
  if (!p) return NULL; /* the ordinary dispatcher needs no plan */
  p[root].end=root;
  for (unsigned k=0;k<root;k++) {
    const AirBlock *b=&f->block[k];
    if (b->exit==AIR_JMP || b->exit==AIR_JNZ) {
      if (b->target<=k && k+1>p[b->target].end) p[b->target].end=k+1;
      if (b->exit==AIR_JNZ) {
        unsigned ft=air_jnz_false(b,k);
        if (ft<=k && k+1>p[ft].end) p[ft].end=k+1;
      }
    } else if (b->exit==AIR_SWITCH) {
      const AirSwitch *sw=&f->switches[b->target];
      unsigned dft=air_switch_case_body(f,sw->default_block);
      if ((sw->default_block<=k) != (dft<=k)) goto fallback;
      if (dft<=k && k+1>p[dft].end) p[dft].end=k+1;
      for (unsigned j=0;j<sw->count;j++) {
        unsigned raw=f->switch_cases[sw->start+j].block;
        unsigned body=air_switch_case_body(f,raw);
        if ((raw<=k) != (body<=k)) goto fallback;
        if (raw<=k && k+1>p[raw].end) p[raw].end=k+1;
        if (body<=k && k+1>p[body].end) p[body].end=k+1;
      }
    }
  }
  for (unsigned k=0;k<root;k++) {
    while (owner!=root && p[owner].end==k) owner=p[owner].parent;
    p[k].parent=owner; /* owner of the forward landing label, even for headers */
    if (k) p[owner].labels++;
    if (p[k].end) {
      if (p[k].end>p[owner].end) goto fallback; /* crossing intervals */
      p[p[k].end-1].closes++;
      owner=k;
    }
  }
  unsigned open=p[root].labels;
  for (unsigned k=0;k<root;k++) {
    const AirBlock *b=&f->block[k];
    if (b->exit==AIR_JMP || b->exit==AIR_JNZ) {
      if (b->target>k) {
        unsigned landing=p[b->target].parent;
        if (landing!=root && k<landing) goto fallback; /* side entry */
      }
      if (b->exit==AIR_JNZ) {
        unsigned ft=air_jnz_false(b,k);
        if (ft>k) {
          unsigned landing=p[ft].parent;
          if (landing!=root && k<landing) goto fallback; /* side entry */
        }
      }
    } else if (b->exit==AIR_SWITCH) {
      const AirSwitch *sw=&f->switches[b->target];
      unsigned dft=air_switch_case_body(f,sw->default_block);
      if (!switch_target_ok(p,root,k,sw->default_block) ||
          !switch_target_ok(p,root,k,dft))
        goto fallback;
      for (unsigned j=0;j<sw->count;j++) {
        unsigned raw=f->switch_cases[sw->start+j].block;
        unsigned body=air_switch_case_body(f,raw);
        if (!switch_target_ok(p,root,k,raw) || !switch_target_ok(p,root,k,body))
          goto fallback;
      }
    }
    if (k) p[k].forward_level=open--;
    if (p[k].end) {
      p[k].loop_level=++open;
      open+=p[k].labels;
    }
    p[k].active=open;
    open-=p[k].closes;
  }
  return p;
fallback:
  free(p); return NULL;
}

static void poll_backedge(Wasm *w,const AirWasmJitOptions *poll,unsigned ffi,
                          unsigned top,unsigned cell,unsigned size,unsigned fixed_argc,
                          unsigned poll_ctr) {
  /* Check thread-private counter first so 63/64 loop iterations avoid the
   * i32.atomic.load8_u barrier (letting V8 keep non-atomic loads in regs),
   * while checking iter 0 immediately for short-loop responsiveness. */
  local(w,0x20,poll_ctr);
  local(w,0x20,poll_ctr); iconst(w,0x41,1); put(w,0x6a);
  iconst(w,0x41,63); put(w,0x71); local(w,0x21,poll_ctr);
  put(w,0x45); /* (old_ctr & 63) == 0 */
  put(w,0x04); put(w,0x40);
  iconst(w,0x42,poll->flag);
  put(w,0xfe); put(w,0x12); put(w,0); put(w,0); /* i32.atomic.load8_u */
  put(w,0x04); put(w,0x40); /* if the shared poll flag is nonzero */
  if (cell!=UINT_MAX) enter_nested(w,top,cell,size);
  iconst(w,0x42,poll->check);
  for (unsigned i=0;i<=fixed_argc;i++) iconst(w,0x42,0); /* argc + args */
  local(w,0x10,ffi); /* suspending FFI break-check bridge */
  put(w,0x50); put(w,0x45); put(w,0x04); put(w,0x40);
  for (unsigned i=0;i<fixed_argc;i++) iconst(w,0x42,0);
  iconst(w,0x42,poll->yield);
  put(w,0x11); put(w,0); put(w,0); put(w,0x1a); /* runtime Yield; discard result */
  put(w,0x0b);
  if (cell!=UINT_MAX) leave_nested(w,top,cell);
  put(w,0x0b);
  put(w,0x0b);
}

#include "wasm_loop_fill.inc"

/* Match single-use AIR_ICMP / AIR_FCMP / AIR_ZERO feeding AIR_JNZ directly,
 * emitting raw i32 cmp/eqz into br_if/select instead of i64.extend_i32_u ->
 * local.set -> local.get -> i64.eqz -> i32.eqz (5 redundant instructions per
 * branch that V8 Liftoff does not peephole away). */
static int wasm_match_cmp_branch(const AirFunction *f, const AirAllocation *alloc,
                                 const AirBlock *b) {
  if (b->exit != AIR_JNZ || b->result < b->start || b->result >= b->end)
    return 0;
  unsigned cid = b->result;
  const AirValue *v = &f->v[cid];
  if (v->op != AIR_ICMP && v->op != AIR_FCMP && v->op != AIR_ZERO)
    return 0;
  unsigned a = wt(f->v[v->a].type);
  if (!is_int_wt(wt(v->type))) return 0;
  if (v->op == AIR_ZERO) {
    if (!is_int_wt(a)) return 0;
  } else {
    unsigned bty = wt(f->v[v->b].type);
    if (v->op == AIR_ICMP) {
      if (!is_int_wt(a) || !is_int_wt(bty)) return 0;
    } else {
      if (a != bty || is_int_wt(a) || a == W_V128) return 0;
    }
  }
  /* b->result marks alloc->last[cid] = b->end + 1 (not b->end). Ensure cid
   * has no other live users in [cid + 1, b->end) and no AIR_WASM_TRY between
   * cid and the block terminator. */
  if (alloc->last[cid] != b->end + 1) return 0;
  for (unsigned j = cid + 1; j < b->end; j++) {
    if (!alloc->last[j]) continue;
    const AirValue *u = &f->v[j];
    if (u->op == AIR_WASM_TRY) return 0;
    int n = air_mode_arity(u->op, u->aux);
    if ((n >= 1 && u->a == cid) || (n >= 2 && u->b == cid) || (n >= 3 && u->c == cid))
      return 0;
    if (u->op == AIR_CALL) {
      const AirCall *c = &f->calls[u->aux];
      for (unsigned k = 0; k < c->nargs; k++)
        if (f->call_args[c->arg_start + k].val == cid) return 0;
    }
  }
  return 1;
}

/* Feed an i32 directly to br_if/select, bypassing SSA locals for both
 * the masked value and its boolean. Low masks can also avoid i64.eqz. */
static void wasm_masked_condition_ctx(WasmEmitCtx *ctx, AirMaskedBranch p) {
  Wasm *w = ctx->w;
  int low = p.width <= 32 || (p.literal && p.mask <= UINT32_MAX);
  wasm_get_as_ctx(ctx, p.a, low ? W_I32 : W_I64);
  if (p.literal) {
    iconst(w, low ? 0x41 : 0x42,
           low ? (uint64_t)(int64_t)(int32_t)p.mask : p.mask);
  } else {
    wasm_get_as_ctx(ctx, p.b, low ? W_I32 : W_I64);
  }
  put(w, low ? 0x71 : 0x83); /* and */
  if (low) {
    if (p.equal) put(w, 0x45); /* i32.eqz */
  } else {
    put(w, 0x50); /* i64.eqz */
    if (!p.equal) put(w, 0x45);
  }
}


/* ---- AirLoopInfo-guided block relayout ----------------------------------
 * The region planner can only emit a structured loop when its blocks are
 * contiguous in emission order. Use the shared AirLoopInfo natural-loop nest
 * tree (scaling cleanly beyond 64 blocks) to reorder blocks so every natural
 * loop is contiguous, eliminating the slow br_table dispatcher on reducible
 * CFGs. The original order is restored afterwards. */
static void wasm_emit_loop_order(const AirLoopInfo *li, uint32_t lid,
                                 unsigned *order, unsigned *n, uint8_t *emitted) {
  const AirLoop *lp = &li->loops[lid];
  if (!emitted[lp->header]) {
    emitted[lp->header] = 1;
    order[(*n)++] = lp->header;
  }
  for (uint32_t i = 0; i < lp->block_cnt; ++i) {
    AirBlockId b = li->blocks[lp->block_off + i];
    if (emitted[b]) continue;
    int32_t bl = li->block_loop[b];
    if (bl == (int32_t)lid) {
      emitted[b] = 1;
      order[(*n)++] = b;
    } else if (bl >= 0 && li->is_header[b] && li->loops[bl].parent == (int32_t)lid) {
      wasm_emit_loop_order(li, (uint32_t)bl, order, n, emitted);
    }
  }
  for (uint32_t c = lp->first_child; c != AIR_FLOW_NONE; c = li->loops[c].next_sibling)
    wasm_emit_loop_order(li, c, order, n, emitted);
  for (uint32_t i = 0; i < lp->block_cnt; ++i) {
    AirBlockId b = li->blocks[lp->block_off + i];
    if (!emitted[b]) { emitted[b] = 1; order[(*n)++] = b; }
  }
}

/* Returns the remapped fallthrough block per new position, or NULL when the
 * order is unchanged or a structured plan is not possible. On success
 * f->block is a reordered copy that the caller must restore to *original. */
static unsigned *wasm_relayout(AirFunction *f, AirBlock **original) {
  unsigned nb = f->nb;
  if (nb < 2) return NULL;
  for (unsigned k = 0; k < nb; ++k) {
    AirExit e = f->block[k].exit;
    if (e == AIR_SWITCH || e == AIR_JMPI) return NULL;
  }
  for (unsigned i = 0; i < f->nv; ++i) {
    AirOp op = f->v[i].op;
    if (op == AIR_WASM_TRY || op == AIR_WASM_LONGJMP || op == AIR_WASM_AOT_YIELD)
      return NULL;
  }
  AirFlow g = {0};
  if (!air_flow_build(f, &g, NULL, 0) || !air_flow_index(&g)) {
    air_flow_free(&g);
    return NULL;
  }
  AirLoopInfo li = {0};
  if (!air_loop_info_build(f, &g, &li) || !li.nloops || li.has_irreducible || li.truncated) {
    air_loop_info_free(&li);
    air_flow_free(&g);
    return NULL;
  }
  unsigned *order = malloc(nb * sizeof *order);
  unsigned *pos = malloc(nb * sizeof *pos);
  uint8_t *emitted = calloc(nb, 1);
  if (!order || !pos || !emitted) {
    free(order); free(pos); free(emitted);
    air_loop_info_free(&li); air_flow_free(&g);
    return NULL;
  }
  unsigned n = 0;
  for (unsigned k = 0; k < nb; ++k) {
    if (emitted[k]) continue;
    int32_t lid = li.block_loop[k];
    if (lid >= 0) {
      /* Walk up to the outermost unemitted enclosing loop. */
      int32_t top = lid;
      while (li.loops[top].parent >= 0 && !emitted[li.loops[li.loops[top].parent].header])
        top = li.loops[top].parent;
      if (k == li.loops[top].header)
        wasm_emit_loop_order(&li, (uint32_t)top, order, &n, emitted);
      continue;
    }
    emitted[k] = 1;
    order[n++] = k;
  }
  for (unsigned k = 0; k < nb; ++k)
    if (!emitted[k]) { emitted[k] = 1; order[n++] = k; }
  air_loop_info_free(&li);
  air_flow_free(&g);
  free(emitted);
  int changed = 0;
  for (unsigned p = 0; p < nb; ++p) { pos[order[p]] = p; if (order[p] != p) changed = 1; }
  if (!changed || order[0] != 0) { free(order); free(pos); return NULL; }

  AirBlock *blocks = malloc(nb * sizeof *blocks);
  unsigned *fall = malloc(nb * sizeof *fall);
  if (!blocks || !fall) { free(blocks); free(fall); free(order); free(pos); return NULL; }
  for (unsigned p = 0; p < nb; ++p) {
    unsigned old = order[p];
    blocks[p] = f->block[old];
    unsigned old_fall = blocks[p].exit == AIR_JNZ ? air_jnz_false(&f->block[old], old) : old + 1;
    fall[p] = old_fall < nb ? pos[old_fall] : p + 1;
    if (blocks[p].exit == AIR_NEXT) {
      if (old_fall >= nb) { free(blocks); free(fall); free(order); free(pos); return NULL; }
      blocks[p].exit = AIR_JMP;
      blocks[p].target = fall[p];
    } else if (blocks[p].exit == AIR_JMP) {
      blocks[p].target = pos[blocks[p].target];
    } else if (blocks[p].exit == AIR_JNZ) {
      blocks[p].target = pos[blocks[p].target];
      air_block_set_jnz_false(&blocks[p], fall[p]);
    }
  }
  free(order); free(pos);
  *original = f->block;
  f->block = blocks;
  WasmRegion *plan = structured_loops(f);
  int ok = plan != NULL;
  if (ok) for (unsigned p = 0; p < nb && ok; ++p) {
    if (f->block[p].exit != AIR_JNZ || fall[p] == p + 1) continue;
    unsigned dst = fall[p];
    if (!(dst > p || plan[dst].end > p)) ok = 0;
  }
  free(plan);
  if (!ok) { f->block = *original; free(blocks); free(fall); return NULL; }
  return fall;
}

static int wasm_v128_folds_offsets(const AirValue *v, unsigned *nops_out);

/* Plan single-use block-local stack-operand forwarding (`sunk[]`).
 * Values marked sunk[id]=1 are omitted from SSA local allocation and emitted
 * directly onto the Wasm operand stack at their unique consumer, eliminating
 * redundant local.set + local.get pairs across expression trees. */
static int wasm_op_multi_emit(const AirValue *v, int has_direct) {
  switch (v->op) {
  case AIR_MEMORY: return air_memory_is(v->op, v->aux, AIR_MEM_COMPARE_DIFFERENT);
  case AIR_UMULHI: case AIR_WASM_TRY: case AIR_WASM_LONGJMP:
  case AIR_BITOP:
  case AIR_V128_BIN_MEM: case AIR_V128_FMA_ACCUM_MEM: case AIR_V128_LANE_MEM:
  case AIR_SVEC_SETVL: case AIR_SVEC_EXTRACT:
    return 1;
  case AIR_VEC_CMP_MASK:
    return 1;
  case AIR_CALL:
    return !has_direct;
  default:
    return 0;
  }
}

static int wasm_op_sink_class(const AirValue *v, int is_promoted_load) {
  /* 0 = never sink; 1 = pure non-trapping; 2 = VGET; 3 = promoted frame load;
   * 4 = non-volatile mem load / trapping integer div-rem. */
  switch (v->op) {
  case AIR_ADD: case AIR_SUB: case AIR_MUL:
  case AIR_AND: case AIR_OR: case AIR_XOR:
  case AIR_SHL: case AIR_SHR: case AIR_SAR:
  case AIR_NEG: case AIR_BNOT: case AIR_ZERO:
  case AIR_SEXT: case AIR_ZEXT: case AIR_ICMP: case AIR_FCMP:
  case AIR_SELECT: case AIR_COPY: case AIR_ARG:
  case AIR_FADD: case AIR_FSUB: case AIR_FMUL: case AIR_FDIV:
  case AIR_FABS: case AIR_FNEG: case AIR_FSQRT: case AIR_FCONVERT:
  case AIR_I2F: case AIR_U2F: case AIR_F2I: case AIR_F2U:
  case AIR_BITCAST_I2F: case AIR_BITCAST_F2I:
  case AIR_SVEC_VL: case AIR_SVEC_SPLAT: case AIR_SVEC_LANE:
  case AIR_SVEC_FMADD: case AIR_SVEC_CMP_MASK: case AIR_SVEC_REDUCE:
  case AIR_V128_SPLAT_RR: case AIR_V128_LANE_RR: case AIR_V256_FMADD_RR:
    return 1;
  case AIR_WORD_BUILTIN:return air_word_builtin_is(v,AIR_WORD_OP_POPCNT);
  case AIR_VGET:
    return 2;
  case AIR_LOAD:
    if (air_mem_is_volatile(v)) return 0;
    return is_promoted_load ? 3 : 4;
  case AIR_V128_LOAD: case AIR_SVEC_LOAD:
  case AIR_SDIV: case AIR_UDIV: case AIR_SMOD: case AIR_UMOD:
    return 4;
  default:
    return 0;
  }
}

static int wasm_op_may_trap_or_write_mem(const AirValue *v) {
  if (air_mode_has_side_effect(v->op, v->aux)) return 1;
  switch (v->op) {
  case AIR_LOAD: case AIR_V128_LOAD: case AIR_SVEC_LOAD:
  case AIR_SDIV: case AIR_UDIV: case AIR_SMOD: case AIR_UMOD:
  case AIR_MEMORY: case AIR_VEC_CMP_MASK:
    return 1;
  default:
    return 0;
  }
}

static void wasm_plan_sinking(const AirFunction *f, const AirAllocation *alloc,
                              const unsigned *wasm_fall, int has_try, int has_direct,
                              const AirScalarFrameSlot *fslots, const uint8_t *fwidths,
                              unsigned nfslots, unsigned *loc_last, uint8_t *sunk) {
  if (has_try || !f->nv) return;
  unsigned *use_cnt = calloc(f->nv, sizeof *use_cnt);
  unsigned *use_site = malloc(f->nv * sizeof *use_site);
  uint8_t *sunk_flags = calloc(f->nv, 1); /* bit0:vget, bit1:fload, bit2:mem/trap */
  uint8_t *sunk_depth = calloc(f->nv, 1);
  unsigned *eff_use = malloc(f->nv * sizeof *eff_use);
  if (!use_cnt || !use_site || !sunk_flags || !sunk_depth || !eff_use) {
    free(use_cnt); free(use_site); free(sunk_flags); free(sunk_depth); free(eff_use);
    return;
  }
  for (unsigned k = 0; k < f->nb; k++) {
    const AirBlock *b = &f->block[k];
    if (b->end <= b->start) continue;
    AirMaskedBranch mb;
    int umb = air_match_masked_branch(f, alloc, b, &mb);
    int ucb = !umb && wasm_match_cmp_branch(f, alloc, b);
    unsigned mask_imm = umb && mb.literal && mb.b + 1 == mb.and_id &&
                        alloc->last[mb.b] == mb.and_id + 1 ? mb.b : UINT_MAX;
    /* Count actual emitted operand uses in block b. */
    for (unsigned i = b->start; i < b->end; i++) {
      if (!alloc->last[i] || i == mask_imm) continue;
      if (umb && (i == mb.and_id || i == b->result)) continue;
      if (ucb && i == b->result) continue;
      if (!loc_last[i] && f->v[i].op == AIR_ADD) continue; /* folded mem offset */
      const AirValue *v = &f->v[i];
      if (v->op == AIR_CALL) {
        const AirCall *c = &f->calls[v->aux];
        if (!c->is_short && v->a >= b->start && v->a < i) {
          use_cnt[v->a]++; use_site[v->a] = i;
        }
        for (unsigned a = 0; a < c->nargs; a++) {
          unsigned arg = f->call_args[c->arg_start + a].val;
          if (arg >= b->start && arg < i) { use_cnt[arg]++; use_site[arg] = i; }
        }
        continue;
      }
      int n = air_mode_arity(v->op, v->aux);
      unsigned ops[3] = {v->a, v->b, v->c};
      if ((v->op == AIR_LOAD || v->op == AIR_STORE) &&
          !(nfslots && f->v[v->a].op == AIR_FRAME_ADDR &&
            find_frame_slot_sub(fslots, fwidths, nfslots, (int64_t)f->v[v->a].imm,
                                (unsigned)(v->aux & 15u) ? (unsigned)(v->aux & 15u) : 8u, NULL) >= 0)) {
        unsigned mem_base = v->a; uint32_t mem_off = 0;
        if (wasm_match_mem_offset(f, b->start, v->a, &mem_base, &mem_off))
          ops[0] = mem_base;
      } else if (v->op == AIR_V128_LOAD || v->op == AIR_V128_STORE ||
                 v->op == AIR_SVEC_LOAD || v->op == AIR_SVEC_STORE) {
        unsigned mem_base = v->a; uint32_t mem_off = 0;
        if (wasm_match_mem_offset(f, b->start, v->a, &mem_base, &mem_off))
          ops[0] = mem_base;
      } else {
        unsigned nops = 0;
        if (wasm_v128_folds_offsets(v, &nops)) {
          for (unsigned oi = 0; oi < nops; oi++) {
            unsigned mem_base = ops[oi]; uint32_t mem_off = 0;
            if (wasm_match_mem_offset(f, b->start, ops[oi], &mem_base, &mem_off))
              ops[oi] = mem_base;
          }
        }
      }
      for (int oi = 0; oi < n; oi++) {
        unsigned opnd = ops[oi];
        if (opnd >= b->start && opnd < i) {
          use_cnt[opnd]++; use_site[opnd] = i;
        }
      }
    }
    if (umb) {
      if (mb.a >= b->start && mb.a < b->end) { use_cnt[mb.a]++; use_site[mb.a] = b->end; }
      if (!mb.literal && mb.b >= b->start && mb.b < b->end) { use_cnt[mb.b]++; use_site[mb.b] = b->end; }
    } else if (ucb) {
      const AirValue *cv = &f->v[b->result];
      if (cv->a >= b->start && cv->a < b->end) { use_cnt[cv->a]++; use_site[cv->a] = b->end; }
      if (cv->op != AIR_ZERO && cv->b >= b->start && cv->b < b->end) { use_cnt[cv->b]++; use_site[cv->b] = b->end; }
    } else if (air_exit_has_value(b->exit) && b->result >= b->start && b->result < b->end) {
      use_cnt[b->result]++; use_site[b->result] = b->end;
    }

    int term_bad = (b->exit == AIR_SWITCH);
    if (b->exit == AIR_JNZ) {
      unsigned fall = wasm_fall ? wasm_fall[k] : air_jnz_false(b, k);
      if (b->target == fall) term_bad = 1;
    }

    for (unsigned i = b->start; i < b->end; i++) {
      if (!loc_last[i] || use_cnt[i] != 1u) continue;
      unsigned user = use_site[i];
      if (user <= i || user > b->end) continue;
      if (user == b->end) {
        if (term_bad) continue;
      } else {
        if (wasm_op_multi_emit(&f->v[user], has_direct)) continue;
      }
      const AirValue *v = &f->v[i];
      int is_fload = 0;
      if (v->op == AIR_LOAD && nfslots && f->v[v->a].op == AIR_FRAME_ADDR) {
        unsigned mw = (unsigned)(v->aux & 15u); if (!mw) mw = 8u;
        if (find_frame_slot_sub(fslots, fwidths, nfslots, (int64_t)f->v[v->a].imm, mw, NULL) >= 0)
          is_fload = 1;
      }
      int cls = wasm_op_sink_class(v, is_fload);
      if (!cls) continue;
      /* Inherit depth & hazard flags from any already-sunk operands of i. */
      uint8_t flags = (cls == 2) ? 1u : (cls == 3) ? 2u : (cls == 4) ? 4u : 0u;
      uint8_t depth = 1u;
      int n = air_mode_arity(v->op, v->aux);
      unsigned ops[3] = {v->a, v->b, v->c};
      for (int oi = 0; oi < n; oi++) {
        unsigned opnd = ops[oi];
        if (opnd >= b->start && opnd < i && sunk[opnd]) {
          flags |= sunk_flags[opnd];
          if (sunk_depth[opnd] + 1u > depth) depth = sunk_depth[opnd] + 1u;
        }
      }
      if (depth > 16u) continue;
      /* Verify no conflicting intervening op in (i, user). */
      int ok = 1;
      if (flags) {
        for (unsigned j = i + 1; j < user && ok; j++) {
          if (!alloc->last[j]) continue;
          const AirValue *mid = &f->v[j];
          if ((flags & 1u) && mid->op == AIR_VSET) {
            /* Single-var VGET can cross VSETs to other vars. */
            if (cls != 2 || (flags & ~1u) || mid->imm == v->imm) ok = 0;
          }
          if ((flags & 2u) && (mid->op == AIR_STORE || mid->op == AIR_CALL)) ok = 0;
          if ((flags & 4u) && wasm_op_may_trap_or_write_mem(mid)) ok = 0;
        }
        /* For trapping/mem-load values, only sink into user when user evaluates
         * i before any other trapping operand (first operand of user, or user is
         * a single-operand / pure terminator). */
        if (ok && (flags & 4u) && user < b->end) {
          const AirValue *uv = &f->v[user];
          if (uv->op == AIR_SELECT || uv->op == AIR_STORE || uv->op == AIR_SVEC_STORE ||
              uv->op == AIR_V128_STORE) {
            /* AIR_SELECT evaluates b, c, a; stores evaluate addr first. */
            if (uv->op == AIR_SELECT ? (uv->b != i) : (uv->a != i)) ok = 0;
          } else if (uv->a != i) {
            /* Second operand: only safe if first operand cannot trap. */
            if (uv->a >= b->start && uv->a < user && (sunk[uv->a] && (sunk_flags[uv->a] & 4u)))
              ok = 0;
          }
        }
      }
      if (!ok) continue;
      sunk[i] = 1;
      sunk_flags[i] = flags;
      sunk_depth[i] = depth;
      loc_last[i] = 0;
    }
    /* Single backward pass to extend loc_last[] for non-sunk leaves of sunk trees. */
    for (unsigned i = b->end; i-- > b->start;) {
      if (!sunk[i]) continue;
      unsigned user = use_site[i];
      unsigned eu = (user == b->end) ? (b->end + 1u)
                    : (sunk[user] ? eff_use[user] : (user + 1u));
      eff_use[i] = eu;
      const AirValue *v = &f->v[i];
      int n = air_mode_arity(v->op, v->aux);
      unsigned ops[3] = {v->a, v->b, v->c};
      if ((v->op == AIR_LOAD || v->op == AIR_V128_LOAD || v->op == AIR_SVEC_LOAD)) {
        unsigned mem_base = v->a; uint32_t mem_off = 0;
        if (wasm_match_mem_offset(f, b->start, v->a, &mem_base, &mem_off))
          ops[0] = mem_base;
      }
      for (int oi = 0; oi < n; oi++) {
        unsigned opnd = ops[oi];
        if (opnd >= b->start && opnd < i && !sunk[opnd] && loc_last[opnd] && loc_last[opnd] < eu)
          loc_last[opnd] = eu;
      }
    }
  }
  free(use_cnt); free(use_site); free(sunk_flags); free(sunk_depth); free(eff_use);
}

/* At -O0 the frontend often models a C local as an AirVar holding the frame
 * address of its home: every VSET stores the same AIR_FRAME_ADDR and every
 * access is a VGET through it. Propagate that constant into the VGETs so the
 * frame slots become ordinary direct accesses and can be promoted. Sound
 * because the var's value is the same address on every definition. */
static int wasm_propagate_frame_vars(AirFunction *f) {
  int changed = 0;
  for (unsigned var = 0; var < f->nvars; ++var) {
    unsigned addr = UINT_MAX;
    int any = 0, ok = 1;
    for (unsigned i = 0; i < f->nv; ++i) {
      const AirValue *v = &f->v[i];
      if (v->op != AIR_VSET || v->imm != (uint64_t)var) continue;
      any = 1;
      const AirValue *src = &f->v[v->a];
      if (src->op != AIR_FRAME_ADDR || src->type != f->vars[var].type ||
          (addr != UINT_MAX && f->v[addr].imm != src->imm)) { ok = 0; break; }
      addr = v->a;
    }
    if (!any || !ok || addr == UINT_MAX) continue;
    for (unsigned i = 0; i < f->nv; ++i)
      if (f->v[i].op == AIR_VGET && f->v[i].imm == (uint64_t)var) {
        f->v[i] = f->v[addr];
        changed = 1;
      }
  }
  return changed;
}

static int wasm_v128_folds_offsets(const AirValue *v, unsigned *nops_out) {
  if (v->op == AIR_V128_BIN_MEM || v->op == AIR_V128_FMA_ACCUM_MEM) {
    *nops_out = 3u;
    return 1;
  }
  if (v->op != AIR_V128_LANE_MEM) return 0;
  unsigned lane = air_lane_mem_kind((unsigned)v->aux);
  int acc = ((unsigned)v->aux & AIR_LANE_ACCUMULATE) != 0;
  switch (lane) {
  case AIR_LANE_SPLAT:
  case AIR_LANE_ADDW32_LO:
  case AIR_LANE_ADDW32_HI:
    *nops_out = 2u;
    return 1;
  case AIR_LANE_MADDW_LO:
  case AIR_LANE_MADDW_HI:
    *nops_out = 3u;
    return 1;
  case AIR_LANE_MIN_S:
  case AIR_LANE_MAX_S:
    if ((unsigned)v->imm == 8u) return 0;
    *nops_out = acc ? 2u : 3u;
    return 1;
  case AIR_LANE_AND: case AIR_LANE_ANDN: case AIR_LANE_OR: case AIR_LANE_XOR:
  case AIR_LANE_ADD: case AIR_LANE_SUB: case AIR_LANE_SUBUS: case AIR_LANE_MUL:
  case AIR_LANE_MIN_U: case AIR_LANE_MAX_U:
  case AIR_LANE_FADD: case AIR_LANE_FSUB: case AIR_LANE_FMUL: case AIR_LANE_FDIV:
  case AIR_LANE_CMPEQ: case AIR_LANE_CMPSGT: case AIR_LANE_CMPSGE:
    *nops_out = acc ? 2u : 3u;
    return 1;
  default:
    return 0;
  }
}

static int compile_wasm(int memory64, int aux, AirFunction *f, AirMachineCode *out,
                        AirRelocs *relocs, AirCompileError *error,const AirWasmJitOptions *poll,
                        int bundle, const unsigned *direct) {
  const int body_only=bundle || direct;
  const int standard_calls=!aux && !body_only && f->ncalls && poll && poll->call_signature;
  if (!air_nonvolatile_target(f,error)) return 0;
  for(unsigned i=0;i<f->nv;i++)if(f->v[i].op==AIR_C_REG_GUARD||air_is_f80_semantic(f->v[i].op)||air_is_i128_semantic(f->v[i].op))
    return air_compile_fail(error,"semantic C register guard, F80 or i128 requires typed LLVM lowering",(unsigned)f->v[i].line);
  if (f->argc && !f->param_f64)
    return air_compile_fail(error,"missing wasm argument types",0);
  ResolvedWasmProfile prof=resolve_wasm_profile(poll);
  if (((!poll || standard_calls) && f->is_vararg) ||
      (!aux && f->ncalls && !direct && !(poll && poll->call_signature)) ||
      f->nasms || f->npins || f->bc_fail_fn)
    return air_compile_fail(error,"wasm does not support native ABI, calls, raw code or host bounds callbacks",0);
  /* Wasm is a stack machine: arguments are locals and call operands are
   * pushed. A client profile may describe that model (push_all_args) but
   * cannot request a register argument file. Stack alignment is not consumed
   * because the linear-memory stack is guest-managed. */
  {
    AirAbiProfile abi;
    if (air_abi_resolve_for_function(f, &abi)) {
      const char *why_abi = air_abi_stack_machine_reject(&abi);
      if (why_abi) return air_compile_fail(error, why_abi, 0);
    }
  }
  if ((aux && prof.fixed_word_argc>1000u) ||
      f->argc>(aux?prof.fixed_word_argc:1000u) ||
      (uint64_t)f->argc+f->nv+f->nvars>=50000 || f->nb>4096 || f->ncalls>4096)
    return air_compile_fail(error,"wasm function exceeds implementation limits",0);
  uint8_t *pt=calloc((size_t)f->argc+1,1);
  if (!pt) return air_compile_fail(error,"cannot allocate wasm signature",0);
  const char *why="unsupported wasm operation or type";
  unsigned line=0, rt=0;
  unsigned scratch_count=0, vscratch_count=0;
  int framed=0, shared=0, has_try=0, needs_tag=0;
  Wasm w={0};
  AirAllocation alloc={0};
  AirRelocs pending={0};
  w.relocs = prof.object_relocs ? &pending : NULL;
  w.frame_sym = prof.object_relocs ? prof.frame_cell_symbol : UINT_MAX;
  w.external_frame = prof.object_relocs ? 1 : 0;
  unsigned *call_type=NULL, *call_nparams=NULL;
  WasmCallType *call_types=NULL;
  unsigned ncall_types=0;
  unsigned *try_depth=NULL;
  WasmRegion *regions=NULL;
  /* Diagnostic exits can run before relayout is attempted. */
  AirBlock *original_blocks=NULL;
  unsigned *wasm_fall=NULL;
  /* Owned by this function once allocated; the fail path releases it. It is
     declared here so every goto fail sees a valid pointer. */
  unsigned *ssa_loc=NULL;
  uint8_t *sunk=NULL;
  for (unsigned i=0;i<f->nv;i++) {
    const AirValue *v=&f->v[i];
    if (v->op==AIR_UMULHI && !scratch_count) scratch_count=1;
    if (v->op==AIR_V128_LANE_MEM && !scratch_count) {
      unsigned ln=air_lane_mem_kind((unsigned)v->aux);
      if (ln==AIR_LANE_SHL || ln==AIR_LANE_SHR || ln==AIR_LANE_SAR) scratch_count=1;
    }
    if (v->op==AIR_BITOP) scratch_count=2;
    if (v->op==AIR_ATOMIC_CAS || v->op==AIR_ATOMIC_RMW ||
        (v->op==AIR_BITOP && (v->aux&1) && (v->aux>>1))) shared=1;
    if (v->op==AIR_FRAME_ADDR) framed=1;
    if (v->op==AIR_WASM_TRY) { has_try=1; needs_tag=1; }
    if (v->op==AIR_WASM_LONGJMP) needs_tag=1;
    if (v->op==AIR_CALL && !direct) {
      const AirCall *c=&f->calls[v->aux];
      unsigned t=wt_abi(v->type);
      int per_call=poll && poll->call_signature;
      if (v->type==AIR_SVEC || c->is_short ||
          ((!poll || standard_calls) && (c->is_vararg || c->has_vargc_val || c->vargc_imm)) ||
          (!per_call && c->nargs>prof.fixed_word_argc) ||
          (!per_call && ((t!=W_I64)!=!!c->ret_f64))) {
        why="unsupported wasm table call signature"; line=(unsigned)v->line; goto fail;
      }
    }
    if (v->op!=AIR_ARG) continue;
    unsigned t=wt_abi(v->type);
    if (v->type==AIR_SVEC || (pt[v->imm] && pt[v->imm]!=t) || ((t!=W_I64)!=!!f->param_f64[v->imm])) {
      why="inconsistent wasm argument type"; line=(unsigned)v->line; goto fail;
    }
    pt[v->imm]=(uint8_t)t;
  }
  for (unsigned i=0;i<f->argc;i++) if (!pt[i]) {
    if (f->param_f64[i]) { why="unused floating wasm argument lacks a type"; goto fail; }
    pt[i]=W_I64;
  }
  for (unsigned k=0;k<f->nb;k++) if (f->block[k].exit==AIR_RET) {
    const AirBlock *b=&f->block[k];
    AirType rty=f->v[b->result].type;
    unsigned t=wt_abi(rty);
    if (rty==AIR_SVEC || (rt && rt!=t) || ((t!=W_I64)!=!!f->ret_f64)) {
      why="inconsistent wasm return type"; line=(unsigned)air_block_line(f,k); goto fail;
    }
    rt=t;
  }
  if (!rt) rt=f->ret_f64 ? W_F64 : W_I64;
  /* Resolve each call site's signature before the type section is written,
   * so call_indirect can reference a deduped per-signature type index. */
  if (poll && poll->call_signature) {
    size_t cap=f->ncalls?f->ncalls:1;
    unsigned provided=poll->call_types?poll->ncall_types:0;
    call_type=malloc(cap*sizeof *call_type);
    call_nparams=malloc(cap*sizeof *call_nparams);
    call_types=calloc((size_t)f->ncalls+provided+1,sizeof *call_types);
    if (!call_type || !call_nparams || !call_types) {
      why="cannot allocate wasm call types"; goto fail;
    }
    for (unsigned i=0;i<f->ncalls;i++) { call_type[i]=UINT_MAX; call_nparams[i]=0; }
    /* Seed with the caller-provided module type list, if any. */
    for (unsigned t=0;t<provided;t++) {
      const AirWasmCallSig *sig=&poll->call_types[t];
      AirType *copy=sig->nparams?malloc(sig->nparams*sizeof *copy):NULL;
      if (sig->nparams&&!copy) { why="cannot allocate wasm call types"; goto fail; }
      if (sig->nparams) memcpy(copy,sig->params,sig->nparams*sizeof *copy);
      call_types[t]=(WasmCallType){sig->nparams,sig->ret,copy};
    }
    ncall_types=provided;
    for (unsigned vi=0;vi<f->nv;vi++) {
      const AirValue *v=&f->v[vi];
      if (v->op!=AIR_CALL || v->aux<0 || (unsigned)v->aux>=f->ncalls) continue;
      AirWasmCallSig sig={0};
      const AirCall *call=&f->calls[v->aux];
      int resolved=poll->call_signature(poll->call_signature_ctx,f,vi,call,&sig);
      if (standard_calls) {
        unsigned nargs=resolved?sig.nparams:f->argc;
        unsigned rtype=resolved?wt_abi(sig.ret):rt;
        if ((resolved && nargs && !sig.params) || call->nargs>nargs ||
            wt_abi(v->type)!=rtype) {
          why="call does not match the Wasm signature"; line=(unsigned)v->line; goto fail;
        }
        for (unsigned j=0;j<call->nargs;j++) {
          unsigned actual=wt_abi(f->v[f->call_args[call->arg_start+j].val].type);
          unsigned expected=resolved?wt_abi(sig.params[j]):pt[j];
          if (actual!=expected) {
            why="call argument does not match the Wasm signature"; line=(unsigned)v->line; goto fail;
          }
        }
      }
      if (!resolved) continue;
      if (call->nargs>sig.nparams) {
        why="call pushes more arguments than the callee signature"; line=(unsigned)v->line; goto fail;
      }
      unsigned found=UINT_MAX;
      if (standard_calls && !provided && sig.nparams==f->argc && wt_abi(sig.ret)==rt) {
        int same=1;
        for (unsigned j=0;j<sig.nparams;j++) if (wt_abi(sig.params[j])!=pt[j]) { same=0; break; }
        if (same) found=0;
      }
      for (unsigned t=0;t<ncall_types && found==UINT_MAX;t++)
        if (call_types[t].nparams==sig.nparams && wt_abi(call_types[t].ret)==wt_abi(sig.ret)) {
          int same=1;
          for (unsigned j=0;j<sig.nparams;j++)
            if (wt_abi(call_types[t].params[j])!=wt_abi(sig.params[j])) { same=0; break; }
          if (same) found=t+(unsigned)standard_calls;
        }
      if (found==UINT_MAX && provided) {
        why="call signature is missing from the module type list";
        line=(unsigned)v->line; goto fail;
      }
      if (found==UINT_MAX) {
        AirType *copy=sig.nparams?malloc(sig.nparams*sizeof *copy):NULL;
        if (sig.nparams&&!copy) { why="cannot allocate wasm call types"; goto fail; }
        if (sig.nparams) memcpy(copy,sig.params,sig.nparams*sizeof *copy);
        call_types[ncall_types]=(WasmCallType){sig.nparams,sig.ret,copy};
        found=ncall_types+(unsigned)standard_calls;
        ++ncall_types;
      }
      if (call_type[v->aux]==UINT_MAX) {
        call_type[v->aux]=found;
        call_nparams[v->aux]=sig.nparams;
      }
    }
  }
  if (needs_tag && !poll) {
    why="HolyC exceptions require the Wasm runtime profile"; goto fail;
  }
  if (has_try && !framed) {
    framed=1;
    if (f->frame_size<16) f->frame_size=16;
  }
  if (framed) {
    if ((!aux && f->ncalls && !direct && !(poll && poll->call_signature)) ||
        (aux && !poll && f->ncalls) ||
        f->frame_size<=0 || f->frame_size>1024*1024 ||
        f->neg_span || f->extra_frame) {
      why="wasm frames require a reserved static leaf frame";
      for (unsigned i=0;i<f->nv;i++) if (f->v[i].op==AIR_FRAME_ADDR) {
        line=(unsigned)f->v[i].line;
        break;
      }
      goto fail;
    }
    for (unsigned i=0;i<f->nv;i++) {
      const AirValue *v=&f->v[i];
      int n=air_mode_arity(v->op, v->aux);
      if (v->op==AIR_V128_LOAD || v->op==AIR_V128_STORE ||
          v->op==AIR_SVEC_LOAD || v->op==AIR_SVEC_STORE) {
        if (f->v[v->a].op==AIR_FRAME_ADDR && !frame_access(f,v->a,16u)) {
          why="wasm frame access exceeds the frame or is unsupported";
          line=(unsigned)v->line; goto fail;
        }
        continue;
      }
      if (v->op==AIR_V128_BIN_MEM || v->op==AIR_V128_LANE_MEM ||
          v->op==AIR_V128_FMA_ACCUM_MEM || v->op==AIR_VEC_CMP_MASK) {
        unsigned ops[3]={v->a, v->b, v->c};
        unsigned nops=(v->op==AIR_VEC_CMP_MASK)?2u:3u;
        for (unsigned k=0;k<nops;k++) if (f->v[ops[k]].op==AIR_FRAME_ADDR) {
          unsigned bw=(v->op==AIR_V128_FMA_ACCUM_MEM || v->op==AIR_VEC_CMP_MASK)
                      ? 16u : wasm_vec_opnd_bytes(v,k);
          if (!bw || !frame_access(f,ops[k],bw)) {
            why="wasm frame access exceeds the frame or is unsupported";
            line=(unsigned)v->line; goto fail;
          }
        }
        continue;
      }
      int memory=v->op==AIR_LOAD || v->op==AIR_STORE ||
                 v->op==AIR_ATOMIC_RMW || v->op==AIR_ATOMIC_CAS;
      if ((n>=1 && f->v[v->a].op==AIR_FRAME_ADDR &&
           ((memory && ((v->aux&15)==0 || !frame_access(f,v->a,(unsigned)v->aux&15))) ||
            (!memory && !poll))) ||
          (!poll && ((n>=2 && f->v[v->b].op==AIR_FRAME_ADDR) ||
                     (n>=3 && f->v[v->c].op==AIR_FRAME_ADDR)))) {
        why="wasm frame access exceeds the frame or is unsupported";
        line=(unsigned)v->line; goto fail;
      }
    }
    for (unsigned k=0;!poll && k<f->nb;k++) {
      const AirBlock *b=&f->block[k];
      if (air_exit_has_value(b->exit) &&
          f->v[b->result].op==AIR_FRAME_ADDR) {
        why="wasm leaf frame address escapes"; line=(unsigned)air_block_line(f,k); goto fail;
      }
    }
  }
  wasm_propagate_frame_vars(f);
  if (!air_optimize_target(f,&alloc,0)) { why="wasm shared optimization failed"; goto fail; }
  /* Run the shared SSA/mem2reg pass before encoding so -O0 does not keep
     slot traffic the other AIR backends already remove. */
  {
    AirSsaStats ssa=air_global_ssa_policy(f,&alloc,0);
    if(ssa.folds||ssa.dead)
      if(!air_optimize_target(f,&alloc,0)) { why="wasm shared optimization failed after SSA"; goto fail; }
  }
  /* When CFG analysis is enabled (AOT bundles and hot WASM JIT), run SCCP,
   * LICM, proven-frame RLE/narrow-forwarding/DSE, and jump threading before
   * Relooper lowers the CFG. V8 Turboshaft cannot alias-analyze HolyC's
   * linear-memory frame pointer, so killing redundant frame traffic in AIR
   * directly eliminates linear-memory loads/stores and lets more slots promote
   * to typed Wasm locals below. */
  if (f->use_cfg_analysis && !has_try && !f->nasms) {
    AirSccpStats sccp = air_sccp(f);
    if (sccp.folds || sccp.branches)
      if (!air_optimize_target(f, &alloc, 0)) { why = "wasm opt failed after SCCP"; goto fail; }
    for (unsigned round = 0; round < 2 && air_licm(f, &alloc, 1); round++)
      if (!air_optimize_target(f, &alloc, 0)) { why = "wasm opt failed after LICM"; goto fail; }
    AirAaFacts aa;
    if (air_aa_facts_build(f, &aa)) {
      unsigned fwd = 0;
      if (air_aa_eliminate_redundant_loads(f, &aa, &fwd) && fwd) {
        if (!air_optimize_target(f, &alloc, 0)) {
          air_aa_facts_dispose(&aa);
          why = "wasm opt failed after AA";
          goto fail;
        }
      }
      air_aa_facts_dispose(&aa);
    }
    if (air_cfg_thread_jumps(f, 64, NULL))
      if (!air_optimize_target(f, &alloc, 0)) { why = "wasm opt failed after CFG thread"; goto fail; }
  }
  /* Recompute liveness-dependent backend requirements after DCE/folding so
   * dead AIR_FRAME_ADDR / atomics / scratch ops do not emit frame checks. */
  unsigned live_scratch=0, live_vscratch=0;
  int live_framed=has_try, live_shared=0;
  for (unsigned i=0;i<f->nv;i++) if (alloc.last[i]) {
    const AirValue *v=&f->v[i];
    if (v->op==AIR_UMULHI && !live_scratch) live_scratch=1;
    if (v->op==AIR_V128_LANE_MEM && !live_scratch) {
      unsigned ln=air_lane_mem_kind((unsigned)v->aux);
      if (ln==AIR_LANE_SHL || ln==AIR_LANE_SHR || ln==AIR_LANE_SAR) live_scratch=1;
    }
    if (v->op==AIR_BITOP) live_scratch=2;
    if (v->op==AIR_SVEC_REDUCE ||
        (v->op==AIR_SVEC_LANE && ((unsigned)v->aux==AIR_LANE_SCAN_ADD || (unsigned)v->aux==AIR_LANE_SPLAT_LAST)) ||
        (v->op==AIR_SVEC_EXTRACT && f->v[v->b].op!=AIR_IMM))
      live_vscratch=1;
    if (v->op==AIR_ATOMIC_CAS || v->op==AIR_ATOMIC_RMW ||
        (v->op==AIR_BITOP && (v->aux&1) && (v->aux>>1))) live_shared=1;
    if (v->op==AIR_FRAME_ADDR) live_framed=1;
  }
  scratch_count=live_scratch;
  vscratch_count=live_vscratch;
  shared=live_shared;
  framed=live_framed;

  /* Promote unescaped 8-byte private scalar frame slots (-8, -16, ...) to
   * typed Wasm locals instead of linear memory. In AOT bundles or pure
   * non-polling leaf functions this also eliminates __aiwn_frame_cell(). */
  AirScalarFrameSlot fslots[64];
  uint8_t fwidths[64]={0};
  uint8_t frame_fp[64]={0};
  unsigned nfslots=0;
  int polling=0;
  if (!bundle && poll)
    for (unsigned k=0;k<f->nb && !polling;k++) polling=backedge(f,k);
  if (polling && (!poll->flag || !poll->check || !poll->yield)) {
    why="missing wasm JIT poll bindings"; goto fail;
  }
  if (framed && !has_try && !f->nasms && !f->npins && !f->bc_fail_fn &&
      !f->is_vararg && (bundle || poll)) {
    /* Fold AIR_ADD(AIR_FRAME_ADDR(off), AIR_IMM(d)) into AIR_FRAME_ADDR(off+d)
     * so struct/union field accesses (e.g. z.i32[1]) do not falsely look like
     * escaping frame addresses to air_collect_partial_scalar_frame_slots. */
    int folded_any = 0;
    for (unsigned i = 0; i < f->nv; i++) {
      if (!alloc.last[i]) continue;
      AirValue *v = &f->v[i];
      if (v->op != AIR_ADD || wt(v->type) != W_I64) continue;
      int fa = f->v[v->a].op == AIR_FRAME_ADDR && f->v[v->b].op == AIR_IMM;
      int fb = f->v[v->b].op == AIR_FRAME_ADDR && f->v[v->a].op == AIR_IMM;
      if (!fa && !fb) continue;
      int64_t base_off = (int64_t)(fa ? f->v[v->a].imm : f->v[v->b].imm);
      int64_t delta = (int64_t)(fa ? f->v[v->b].imm : f->v[v->a].imm);
      int64_t sum = base_off + delta;
      if (delta > 0 && delta < 8 && base_off < 0 && sum < 0 &&
          sum >= -(int64_t)f->frame_size) {
        /* Only fold intra-slot sub-word read offsets (e.g. z.i32[1] at +4)
         * when every use is a direct scalar load; leave pointer arithmetic
         * across slots (like frame_escape +8) untouched. */
        int load_only = 1;
        for (unsigned u = i + 1; u < f->nv && load_only; u++) {
          if (!alloc.last[u]) continue;
          const AirValue *uv = &f->v[u];
          int ua = air_mode_arity(uv->op, uv->aux);
          if ((ua >= 1 && uv->a == i && uv->op != AIR_LOAD) ||
              (ua >= 2 && uv->b == i) || (ua >= 3 && uv->c == i))
            load_only = 0;
        }
        for (unsigned k = 0; k < f->nb && load_only; k++)
          if (air_exit_has_value(f->block[k].exit) && f->block[k].result == i)
            load_only = 0;
        if (load_only) {
          v->op = AIR_FRAME_ADDR;
          v->a = 0; v->b = 0; v->c = 0; v->aux = 0;
          v->imm = (uint64_t)sum;
          folded_any = 1;
        }
      }
    }
    if (folded_any) {
      memset(alloc.last, 0, f->nv * sizeof *alloc.last);
      for (unsigned k = 0; k < f->nb; k++)
        air_liveness_block(f, &alloc, &f->block[k]);
    }
    air_fold_frame_addresses(f, &alloc);
    int all_promoted=0;
    unsigned cnt=wasm_collect_frame_slots(f,&alloc,fslots,fwidths,64,&all_promoted);
    if (cnt>0) {
      for (unsigned s=0;s<cnt;s++) frame_fp[s]=(uint8_t)fslots[s].fp;
      nfslots=cnt;
      if (all_promoted && (bundle || (!f->ncalls && !polling))) framed=0;
    }
  }
  if (aux && relocs) {
    unsigned count=0;
    for (unsigned i=0;i<f->nv;i++) count+=(alloc.last[i] && f->v[i].op==AIR_DATA_ADDR);
    if (count && !(pending.items=calloc(count,sizeof *pending.items))) {
      why="cannot allocate wasm relocations"; goto fail;
    }
    pending.cap=count;
  }

  /* Every setjmp can return again immediately after its own instruction,
   * even when a store or another side effect follows it in the same block.
   * Keep the original CFG pc numbers and append the extra resume pc numbers
   * to the table; their Wasm labels are interleaved with the CFG labels. */
  unsigned cases=f->nb, ntry=0;
  if (has_try) {
    try_depth=calloc(f->nv,sizeof *try_depth);
    if (!try_depth) { why="cannot allocate wasm resume table"; goto fail; }
    for (unsigned k=0;k<f->nb;k++)
      for (unsigned i=f->block[k].start;i<f->block[k].end;i++)
        if (alloc.last[i] && f->v[i].op==AIR_WASM_TRY) {
          try_depth[ntry]=k+ntry+1;
          ntry++;
        }
    cases+=ntry;
  }
  int dispatch=has_try;
  for (unsigned k=0;k<f->nb && !dispatch;k++) dispatch=backedge(f,k);
  if (dispatch && !has_try) {
    regions=structured_loops(f);
    if (!regions) {
      wasm_fall=wasm_relayout(f,&original_blocks);
      if (wasm_fall) regions=structured_loops(f);
    }
    if (regions) dispatch=0;
  }
  const int jit_calls=poll && f->ncalls && !standard_calls;
  const int host_calls=jit_calls && poll->guest_base;
  const int suspending=polling || host_calls;
  const int host_sig=suspending || jit_calls;
  unsigned import_fns=(unsigned)framed;
  WasmCalls calls={.opt=poll,.prof=prof,.jit=UINT_MAX,.host=UINT_MAX,.suspend=UINT_MAX,
                   .call_type=call_type,.call_nparams=call_nparams,.direct=direct,
                   .standard_types=standard_calls?call_types:NULL,.standard_params=pt};
  if (suspending) calls.suspend=import_fns++;
  if (jit_calls) calls.jit=import_fns++;
  if (host_calls) calls.host=import_fns++;
  if (bundle) calls=(WasmCalls){.opt=poll,.prof=prof,
    .jit=poll->plain_indirect_calls?UINT_MAX:4,
    .host=poll->plain_indirect_calls?UINT_MAX:0,
    .suspend=UINT_MAX,.indirect_type=1,
    .call_type=call_type,.call_nparams=call_nparams};
  unsigned nargs=aux?prof.fixed_word_argc:f->argc;
  w.nargs=nargs;
  w.memory64=memory64;
  unsigned tag_type=2+(unsigned)framed+(unsigned)host_sig;
  unsigned catch_type=bundle?4:tag_type+1;
  size_t mark=0, body=0;
  int standalone_frame=framed && !aux && (!poll || standard_calls);
  if (!body_only) {
    const uint8_t header[]={0,0x61,0x73,0x6d,1,0,0,0};
    for (unsigned i=0;i<sizeof header;i++) put(&w,header[i]);
    mark=section(&w,1);
    uleb(&w,aux?tag_type+(unsigned)needs_tag+(unsigned)has_try:(1u+ncall_types)); put(&w,0x60);
    uleb(&w,nargs);
    for (unsigned i=0;i<nargs;i++) put(&w,aux?W_I64:pt[i]);
    put(&w,1); put(&w,aux?W_I64:rt);
    if (aux) { put(&w,0x60); put(&w,0); put(&w,0); }
    if (aux && framed) { put(&w,0x60); put(&w,0); put(&w,1); put(&w,W_I64); }
    if (host_sig) {
      put(&w,0x60); uleb(&w,2+prof.fixed_word_argc);
      for (unsigned i=0;i<2+prof.fixed_word_argc;i++) put(&w,W_I64);
      put(&w,1); put(&w,W_I64);
    }
    if (needs_tag) {
      put(&w,0x60); put(&w,2); put(&w,W_I64); put(&w,W_I64); put(&w,0);
    }
    if (has_try) {
      put(&w,0x60); put(&w,0); put(&w,3); put(&w,W_I64); put(&w,W_I64); put(&w,0x69);
    }
    for (unsigned t=0;t<ncall_types;t++) {
      put(&w,0x60); uleb(&w,call_types[t].nparams);
      for (unsigned j=0;j<call_types[t].nparams;j++) put(&w,wt_abi(call_types[t].params[j]));
      put(&w,1); put(&w,wt_abi(call_types[t].ret));
    }
    size_finish(&w,mark);
    if (aux) {
      mark=section(&w,2); put(&w,4+import_fns+(unsigned)needs_tag);
      if (framed) { wasm_import(&w,prof.import_module,prof.frame_cell_sym,0); put(&w,2); }
      if (suspending) { wasm_import(&w,prof.import_module,prof.ffi_suspend_sym,0); put(&w,2+(unsigned)framed); }
      if (jit_calls) { wasm_import(&w,prof.import_module,prof.jit_call_sym,0); put(&w,2+(unsigned)framed); }
      if (host_calls) { wasm_import(&w,prof.import_module,prof.ffi_sym,0); put(&w,2+(unsigned)framed); }
      wasm_import(&w,prof.import_module,prof.memory_sym,2);
      put(&w,7); put(&w,1); uleb(&w,131072); /* shared memory64, 8 GiB max */
      wasm_import(&w,prof.import_module,prof.scratch_sym,2);
      put(&w,1); put(&w,1); put(&w,1);
      wasm_import(&w,prof.import_module,prof.table_sym,1);
      put(&w,0x70); put(&w,4); put(&w,1);
      wasm_import(&w,prof.import_module,prof.table_index_sym,3);
      put(&w,W_I32); put(&w,0);
      if (needs_tag) {
        wasm_import(&w,prof.import_module,prof.exn_tag_sym,4); put(&w,0); put(&w,tag_type);
      }
      size_finish(&w,mark);
    }
    if (standard_calls) {
      mark=section(&w,2); put(&w,1);
      wasm_import(&w,prof.import_module,prof.table_sym,1);
      put(&w,0x70); put(&w,0); uleb(&w,0); /* unbounded funcref table32 */
      size_finish(&w,mark);
    }
    mark=section(&w,3); put(&w,aux?2:1); put(&w,0);
    if (aux) put(&w,1);
    size_finish(&w,mark);
    if (!aux) {
      mark=section(&w,5); put(&w,1);
      put(&w,(memory64?4:0)|(shared?3:0));
      uleb(&w,standalone_frame?(unsigned)AIR_WASM_FRAME_PAGES:1u);
      if (shared) uleb(&w,memory64?131072:65536);
      size_finish(&w,mark);
      if (standalone_frame) {
        mark=section(&w,6); put(&w,1);
        put(&w,memory64?W_I64:W_I32); put(&w,1);
        iconst(&w,memory64?0x42:0x41,AIR_WASM_FRAME_TOP); put(&w,0x0b);
        size_finish(&w,mark);
      }
    }
    mark=section(&w,7); put(&w,aux?1:2);
    name(&w,"run"); put(&w,0); put(&w,aux?import_fns:0u);
    if (!aux) { name(&w,"memory"); put(&w,2); put(&w,0); }
    size_finish(&w,mark);
    if (aux) {
      mark=section(&w,8); put(&w,1+import_fns); size_finish(&w,mark); /* start, function 1 */
      mark=section(&w,9); put(&w,1);
      put(&w,1); put(&w,0); put(&w,1); put(&w,import_fns); /* passive run element */
      size_finish(&w,mark);
    }

    mark=section(&w,10); put(&w,aux?2:1);
    body=size_mark(&w);
  }
  /* Compact block-local SSA value indices into disjoint type pools and omit
   * locals for inlineable constants, promoted frame addresses, and sunk ops.
   * Extend operand liveness to sunk emission points (LOAD/STORE memarg folding
   * and JNZ cmp/mask branches) so intervening values cannot clobber them. */
  ssa_loc=f->nv ? malloc(f->nv*sizeof *ssa_loc) : NULL;
  sunk=f->nv ? calloc(f->nv,1) : NULL;
  if (f->nv && (!ssa_loc || !sunk)) { why="cannot allocate wasm local map"; goto fail; }
  unsigned max_i64=0, max_i32=0, max_f32=0, max_f64=0, max_v128=0;
  unsigned *end_i64=NULL, *end_i32=NULL, *end_f32=NULL, *end_f64=NULL, *end_v128=NULL, *loc_last=NULL;
  if (f->nv) {
    end_i64=malloc(f->nv*sizeof *end_i64);
    end_i32=malloc(f->nv*sizeof *end_i32);
    end_f32=malloc(f->nv*sizeof *end_f32);
    end_f64=malloc(f->nv*sizeof *end_f64);
    end_v128=malloc(f->nv*sizeof *end_v128);
    loc_last=malloc(f->nv*sizeof *loc_last);
    if (!end_i64 || !end_i32 || !end_f32 || !end_f64 || !end_v128 || !loc_last) {
      free(end_i64); free(end_i32); free(end_f32); free(end_f64); free(end_v128); free(loc_last);
      why="cannot allocate wasm local liveness"; goto fail;
    }
    memcpy(loc_last, alloc.last, f->nv*sizeof *loc_last);
    for (unsigned k=0;k<f->nb;k++) {
      const AirBlock *b=&f->block[k];
      AirMaskedBranch mb;
      int umb=air_match_masked_branch(f,&alloc,b,&mb);
      int ucb=!umb && wasm_match_cmp_branch(f,&alloc,b);
      if (umb) {
        if (loc_last[mb.a]<b->end+1) loc_last[mb.a]=b->end+1;
        if (!mb.literal && loc_last[mb.b]<b->end+1) loc_last[mb.b]=b->end+1;
        loc_last[mb.and_id]=0;
        loc_last[b->result]=0;
      } else if (ucb) {
        const AirValue *cv=&f->v[b->result];
        if (loc_last[cv->a]<b->end+1) loc_last[cv->a]=b->end+1;
        if (cv->op!=AIR_ZERO && loc_last[cv->b]<b->end+1) loc_last[cv->b]=b->end+1;
        loc_last[b->result]=0;
      }
      for (unsigned i=b->start;i<b->end;i++) {
        if (!alloc.last[i]) continue;
        const AirValue *v=&f->v[i];
        if ((v->op==AIR_LOAD || v->op==AIR_STORE) &&
            !(nfslots && f->v[v->a].op==AIR_FRAME_ADDR &&
              find_frame_slot_sub(fslots,fwidths,nfslots,(int64_t)f->v[v->a].imm,
                                  (unsigned)(v->aux&15u)?(unsigned)(v->aux&15u):8u,NULL)>=0)) {
          unsigned mem_base=0;
          uint32_t mem_off=0;
          if (wasm_match_mem_offset(f,b->start,v->a,&mem_base,&mem_off)) {
            if (loc_last[mem_base]<i+1) loc_last[mem_base]=i+1;
            if (!(v->op==AIR_STORE && v->b==v->a) &&
                alloc.last[v->a]==i+1 &&
                wasm_value_only_used_by(f,&alloc,b,v->a,i))
              loc_last[v->a]=0;
          }
        } else if (v->op==AIR_V128_LOAD || v->op==AIR_V128_STORE ||
                   v->op==AIR_SVEC_LOAD || v->op==AIR_SVEC_STORE) {
          unsigned mem_base=0;
          uint32_t mem_off=0;
          if (wasm_match_mem_offset(f,b->start,v->a,&mem_base,&mem_off)) {
            if (loc_last[mem_base]<i+1) loc_last[mem_base]=i+1;
            if (alloc.last[v->a]==i+1 &&
                wasm_value_only_used_by(f,&alloc,b,v->a,i))
              loc_last[v->a]=0;
          }
        } else {
          unsigned nops = 0;
          if (wasm_v128_folds_offsets(v, &nops)) {
            unsigned ops3[3] = {v->a, v->b, v->c};
            for (unsigned oi = 0; oi < nops; oi++) {
              unsigned opnd = ops3[oi];
              unsigned mem_base = 0;
              uint32_t mem_off = 0;
              if (wasm_match_mem_offset(f, b->start, opnd, &mem_base, &mem_off)) {
                if (loc_last[mem_base] < i + 1) loc_last[mem_base] = i + 1;
                if (alloc.last[opnd] == i + 1 &&
                    wasm_value_only_used_by(f, &alloc, b, opnd, i))
                  loc_last[opnd] = 0;
              }
            }
            if (alloc.last[i] == i + 1) loc_last[i] = 0;
          }
        }
      }
    }
    wasm_plan_sinking(f, &alloc, wasm_fall, has_try, direct != NULL,
                      fslots, fwidths, nfslots, loc_last, sunk);
    for (unsigned k=0;k<f->nb;k++) {
      const AirBlock *b=&f->block[k];
      unsigned cur_i64=0, cur_i32=0, cur_f32=0, cur_f64=0, cur_v128=0;
      for (unsigned i=b->start;i<b->end;i++) {
        ssa_loc[i]=UINT_MAX;
        if (!loc_last[i]) continue;
        AirOp op=f->v[i].op;
        if (op==AIR_NOP || op==AIR_STORE || op==AIR_VSET ||
            op==AIR_SVEC_STORE || op==AIR_V128_STORE ||
            air_memory_writes(op, f->v[i].aux)) continue;
        if (op==AIR_IMM && !(b->exit==AIR_SWITCH && b->result==i)) continue;
        if (nfslots && op==AIR_FRAME_ADDR &&
            find_frame_slot_sub(fslots,fwidths,nfslots,(int64_t)f->v[i].imm,1u,NULL)>=0) continue;
        unsigned ty=wt(f->v[i].type);
        unsigned *pool=(ty==W_I32) ? end_i32 : (ty==W_F32) ? end_f32 :
                       (ty==W_F64) ? end_f64 : (ty==W_V128) ? end_v128 : end_i64;
        unsigned *cur=(ty==W_I32) ? &cur_i32 : (ty==W_F32) ? &cur_f32 :
                      (ty==W_F64) ? &cur_f64 : (ty==W_V128) ? &cur_v128 : &cur_i64;
        unsigned *mx=(ty==W_I32) ? &max_i32 : (ty==W_F32) ? &max_f32 :
                     (ty==W_F64) ? &max_f64 : (ty==W_V128) ? &max_v128 : &max_i64;
        unsigned slot=0;
        while (slot<*cur && pool[slot]>i) slot++;
        if (slot==*cur) (*cur)++;
        if (*cur>*mx) *mx=*cur;
        pool[slot]=loc_last[i];
        ssa_loc[i]=slot;
      }
    }
    free(end_i64); free(end_i32); free(end_f32); free(end_f64); free(end_v128); free(loc_last);
  }
  unsigned frame_base=nargs+f->nvars;
  unsigned i64_base=frame_base+nfslots;
  unsigned i32_base=i64_base+max_i64;
  unsigned f32_base=i32_base+max_i32;
  unsigned f64_base=f32_base+max_f32;
  unsigned v128_base=f64_base+max_f64;
  for (unsigned i=0;i<f->nv;i++) {
    if (ssa_loc[i]==UINT_MAX) continue;
    unsigned ty=wt(f->v[i].type);
    ssa_loc[i]+=(ty==W_I32)?i32_base:(ty==W_F32)?f32_base:
                (ty==W_F64)?f64_base:(ty==W_V128)?v128_base:i64_base;
  }
  unsigned pc=v128_base+max_v128;
  unsigned poll_ctr=pc+(unsigned)dispatch;
  unsigned scratch=poll_ctr+(unsigned)polling;
  unsigned top=framed?scratch+scratch_count:UINT_MAX;
  unsigned cell=framed && poll && !standard_calls ? top+1 : UINT_MAX;
  unsigned after_cell=scratch+scratch_count+(unsigned)framed+(unsigned)(cell!=UINT_MAX);
  unsigned cookie=has_try?after_cell:UINT_MAX, resume=cookie+1;
  unsigned vscratch=vscratch_count ? (after_cell+2u*has_try) : UINT_MAX;
  unsigned exn=has_try?(after_cell+2u*has_try+vscratch_count):UINT_MAX;
  emit_locals(&w,f,nfslots,frame_fp,max_i64,max_i32,max_f32,max_f64,max_v128,
              dispatch,polling,scratch_count,vscratch_count,framed,cell!=UINT_MAX,has_try);
  {
    unsigned nlocals=v128_base+max_v128+(has_try?3u:0u);
    w.nalias=nlocals;
    w.alias=nlocals?malloc(nlocals*sizeof *w.alias):NULL;
    if(nlocals&&!w.alias){ why="cannot allocate wasm local aliases"; goto fail; }
    for(unsigned i=0;i<nlocals;i++) w.alias[i]=i;
  }
  if (framed) leaf_frame(&w,top,(unsigned)f->frame_size,cell,poll!=NULL && !standard_calls,bundle?3:0,standalone_frame);
  /* Reserve the task's frame cell once in the prologue and wrap the function
   * body in a single outer catch_all_ref try_table, rather than emitting
   * enter_nested/leave_nested + try_table around every AIR_CALL site. */
  const int frame_guard = (cell != UINT_MAX && f->ncalls > 0 && !polling);
  if (frame_guard) {
    set_frame_top(&w, top, cell, (unsigned)f->frame_size);
    put(&w, 0x02); put(&w, 0x69); /* outer block (result exnref) */
    put(&w, 0x1f); put(&w, 0x40); put(&w, 1); put(&w, 3); put(&w, 0); /* try_table catch_all_ref 0 */
  }
  if (has_try) {
    put(&w,0x03); put(&w,0x40); /* exception reentry */
    put(&w,0x02); put(&w,catch_type);
    put(&w,0x1f); put(&w,0x40);
    put(&w,1); put(&w,1); put(&w,0); put(&w,0); /* catch_ref tag 0 -> block */
  }
  if (dispatch) {
    put(&w,0x03); put(&w,0x40); /* loop with i32 pc, initially zero */
    for (unsigned i=0;i<=cases;i++) { put(&w,0x02); put(&w,0x40); }
    local(&w,0x20,pc); put(&w,0x0e); uleb(&w,cases);
    unsigned extra=0;
    for (unsigned k=0;k<f->nb;k++) {
      uleb(&w,k+extra);
      while (extra<ntry && try_depth[extra]==k+extra+1) extra++;
    }
    for (unsigned i=0;i<ntry;i++) uleb(&w,try_depth[i]);
    uleb(&w,cases);
  } else {
    unsigned labels=regions ? regions[f->nb].labels : f->nb-1;
    for (unsigned j=0;j<labels;j++) {
      put(&w,0x02); put(&w,0x40);
    }
  }
  WasmEmitCtx ctx={
    .w=&w, .f=f, .ssa_loc=ssa_loc, .sunk=sunk,
    .frame_base=frame_base, .fslots=fslots, .fwidths=fwidths, .nfslots=nfslots, .ffp=frame_fp,
    .pt=pt, .memory64=memory64, .aux=aux, .bundle=bundle,
    .scratch=scratch, .vscratch=vscratch, .frame_top=top,
    .frame_cell=frame_guard?UINT_MAX:cell, .calls=&calls, .pending=&pending,
  };
  unsigned emitted_tries=0;
  for (unsigned k=0;k<f->nb;k++) {
    const AirBlock *b=&f->block[k];
    ctx.blk_start=b->start;
    local_reset(&w);
    if (dispatch) put(&w,0x0b); /* expose the next br_table case */
    if (regions && regions[k].end) {
      put(&w,0x03); put(&w,0x40);
      for (unsigned j=0;j<regions[k].labels;j++) { put(&w,0x02); put(&w,0x40); }
    }
    AirMaskedBranch mask_branch;
    int use_mask_branch=air_match_masked_branch(f,&alloc,b,&mask_branch);
    int use_cmp_branch=!use_mask_branch && wasm_match_cmp_branch(f,&alloc,b);
    unsigned mask_imm=use_mask_branch && mask_branch.literal &&
        mask_branch.b+1==mask_branch.and_id &&
        alloc.last[mask_branch.b]==mask_branch.and_id+1 ? mask_branch.b : UINT_MAX;
    for (unsigned i=b->start;i<b->end;i++) {
      if (!alloc.last[i] || i==mask_imm || (use_mask_branch &&
          (i==mask_branch.and_id || i==b->result)) ||
          (use_cmp_branch && i==b->result) ||
          (sunk && sunk[i])) continue;
      if (f->v[i].op==AIR_ADD) {
        unsigned mem_base;
        uint32_t mem_off;
        /* Skip emitting base+imm ADD when its sole user in block b is a folded
         * AIR_LOAD/AIR_STORE or AIR_V128_* memarg.offset (saves add + local). */
        if (alloc.last[i]>i+1 && alloc.last[i]<=b->end) {
          unsigned user=alloc.last[i]-1;
          const AirValue *uv=&f->v[user];
          int scalar_fold = (uv->op==AIR_LOAD || uv->op==AIR_STORE ||
                             uv->op==AIR_V128_LOAD || uv->op==AIR_V128_STORE ||
                             uv->op==AIR_SVEC_LOAD || uv->op==AIR_SVEC_STORE) && uv->a==i &&
              !(uv->op==AIR_STORE && uv->b==i);
          unsigned nops=0;
          int simd_fold = wasm_v128_folds_offsets(uv, &nops) &&
              (uv->a==i || (nops>1 && uv->b==i) || (nops>2 && uv->c==i));
          if (ssa_loc[i]==UINT_MAX && (scalar_fold || simd_fold) &&
              wasm_match_mem_offset(f,b->start,i,&mem_base,&mem_off) &&
              wasm_value_only_used_by(f,&alloc,b,i,user))
            continue;
        }
      }
      int is_try=f->v[i].op==AIR_WASM_TRY;
      unsigned target=is_try?f->nb+emitted_tries:UINT_MAX;
      int res=emit_value_stack(&ctx, i, target);
      if (!res || ctx.failed) {
        line=(unsigned)f->v[i].line; goto fail;
      }
      if (res==2) {
        if (ssa_loc[i]!=UINT_MAX) local(&w,0x21,ssa_loc[i]);
        else put(&w,0x1a);
      }
      if (is_try) {
        put(&w,0x0b); /* expose the resume point after setjmp */
        emitted_tries++;
      }
    }
    /* Only the straight-line preheader executes the vector prefix. Alternate
     * entries, the original scalar backedge and tails bypass it.
     * Safe for aux=1 (AOT bundle) because aux locals still use plain i64 args/vars. */
    if (memory64 && !shared && !poll && (f->target_features&AIR_FEATURE_SIMD128) &&
        k+1<f->nb && (b->exit==AIR_NEXT || (b->exit==AIR_JMP && b->target==k+1)))
      wasm_try_vector_fill(&w,f,&alloc,k+1,nargs);
    if (polling && backedge(f,k))
      poll_backedge(&w,poll,calls.suspend,top,cell,(unsigned)f->frame_size,prof.fixed_word_argc,poll_ctr);
    switch (b->exit) {
    case AIR_RET:
      wasm_get_as_ctx(&ctx,b->result,rt);
      if (ctx.failed) { line=(unsigned)air_block_line(f,k); goto fail; }
      if (aux) into_word(&w,rt);
      if (frame_guard) set_frame_top(&w,top,cell,0);
      if (framed && (standalone_frame || w.external_frame)) { local(&w,0x20,top); if(!w.memory64) put(&w,0xa7); local(&w,0x24,0); }
      put(&w,0x0f); break;
    case AIR_TRAP: put(&w,0); break;
    case AIR_SWITCH:
      wasm_emit_switch(&w, f, regions, b, k+emitted_tries, cases, ssa_loc[b->result],
                       wt(f->v[b->result].type)==W_I32, dispatch, pc);
      break;
    case AIR_JNZ: {
      unsigned fall = wasm_fall ? wasm_fall[k] : air_jnz_false(b, k);
      unsigned cond_wt = wt(f->v[b->result].type);
      if (!is_int_wt(cond_wt)) { line=(unsigned)air_block_line(f,k); goto fail; }
      if (!dispatch || (!has_try && b->target>k && fall>k)) {
        if (b->target==fall) {
          if (fall!=k+1) local(&w,0x0c,branch_depth(regions,k,fall));
        } else if (b->target==k+1 && fall!=k+1) {
          /* Invert condition so we emit a single br_if to `fall` and fall through to k+1. */
          if (use_mask_branch) {
            mask_branch.equal = !mask_branch.equal;
            wasm_masked_condition_ctx(&ctx, mask_branch);
          } else if (use_cmp_branch) {
            wasm_cmp_condition_ctx(&ctx, b->result, 1);
          } else {
            wasm_get_ctx(&ctx, b->result);
            put(&w, cond_wt==W_I32 ? 0x45 : 0x50);
          }
          if (ctx.failed) { line=(unsigned)air_block_line(f,k); goto fail; }
          local(&w,0x0d,branch_depth(regions,k,fall));
        } else {
          if (use_mask_branch) wasm_masked_condition_ctx(&ctx,mask_branch);
          else if (use_cmp_branch) wasm_cmp_condition_ctx(&ctx,b->result,0);
          else if (cond_wt==W_I32) wasm_get_ctx(&ctx,b->result);
          else {
            wasm_get_ctx(&ctx,b->result);
            put(&w,0x50); put(&w,0x45); /* i64 nonzero -> i32 */
          }
          if (ctx.failed) { line=(unsigned)air_block_line(f,k); goto fail; }
          local(&w,0x0d,branch_depth(regions,k,b->target));
          if (fall!=k+1) local(&w,0x0c,branch_depth(regions,k,fall));
        }
        break;
      }
      if (use_mask_branch) {
        iconst(&w,0x41,b->target); iconst(&w,0x41,fall);
        wasm_masked_condition_ctx(&ctx,mask_branch);
      } else if (use_cmp_branch) {
        iconst(&w,0x41,b->target); iconst(&w,0x41,fall);
        wasm_cmp_condition_ctx(&ctx,b->result,0);
      } else if (cond_wt==W_I32) {
        iconst(&w,0x41,b->target); iconst(&w,0x41,fall);
        wasm_get_ctx(&ctx,b->result);
      } else {
        iconst(&w,0x41,fall); iconst(&w,0x41,b->target);
        wasm_get_ctx(&ctx,b->result); put(&w,0x50);
      }
      if (ctx.failed) { line=(unsigned)air_block_line(f,k); goto fail; }
      put(&w,0x1b);
      local(&w,0x21,pc); local(&w,0x0c,cases-k-emitted_tries); break;
    }
    case AIR_NEXT: case AIR_JMP:
      if (!dispatch || (!has_try && (b->exit==AIR_NEXT || b->target>k))) {
        if (b->exit==AIR_JMP && b->target!=k+1) {
          local(&w,0x0c,branch_depth(regions,k,b->target));
        }
        break;
      }
      iconst(&w,0x41,b->exit==AIR_NEXT ? k+1 : b->target);
      local(&w,0x21,pc); local(&w,0x0c,cases-k-emitted_tries); break;
    default: why="unsupported wasm branch"; line=(unsigned)air_block_line(f,k); goto fail;
    }
    if (regions && regions[k].closes) {
      for (unsigned j=0;j<regions[k].closes;j++) put(&w,0x0b); /* loop end */
      if (k+1==f->nb) put(&w,0); /* final backedge has no fallthrough */
    }
    if (!dispatch && k+1<f->nb) put(&w,0x0b);
  }
  if (dispatch) { put(&w,0x0b); put(&w,0); put(&w,0x0b); put(&w,0); }
  if (has_try) {
    put(&w,0x0b); put(&w,0); put(&w,0x0b); /* try_table, unreachable, caught */
    local(&w,0x21,exn); local(&w,0x21,resume); local(&w,0x21,cookie);
    local(&w,0x20,cookie); try_cookie(&w,top,(unsigned)f->frame_size); put(&w,0x51);
    put(&w,0x04); put(&w,0x40);
    unsigned n=0;
    for (unsigned k=0;k<f->nb;k++) {
      const AirBlock *b=&f->block[k];
      for (unsigned i=b->start;i<b->end;i++) if (alloc.last[i] && f->v[i].op==AIR_WASM_TRY) {
        local(&w,0x20,resume); iconst(&w,0x42,f->nb+n); put(&w,0x51);
        put(&w,0x04); put(&w,0x40);
        iconst(&w,0x42,1); local(&w,0x21,ssa_loc[i]);
        iconst(&w,0x41,f->nb+n); local(&w,0x21,pc);
        local(&w,0x0c,2); /* back to exception reentry */
        put(&w,0x0b);
        n++;
      }
    }
    put(&w,0x0b);
    local(&w,0x20,exn); put(&w,0x0a); /* rethrow */
    put(&w,0x0b); put(&w,0);
  }
  if (frame_guard) {
    put(&w, 0x0b); /* end try_table */
    put(&w, 0x00); /* unreachable: normal paths exit via AIR_RET */
    put(&w, 0x0b); /* end block (result exnref): reached on catch_all_ref */
    set_frame_top(&w, top, cell, 0);
    put(&w, 0x0a); /* throw_ref */
  }
  if (framed && (standalone_frame || w.external_frame)) { local(&w,0x20,top); if(!w.memory64) put(&w,0xa7); local(&w,0x24,0); }
  put(&w,0x0b);
  if (!body_only) {
    size_finish(&w,body);
    if (aux) aux_start(&w);
    size_finish(&w,mark);
  }
  if (w.failed) { why="wasm module exceeds output capacity"; goto fail; }
  free(ssa_loc); free(sunk); free(pt); free(try_depth); free(regions); air_release_allocation(&alloc);
  free(call_type); free(call_nparams);
  for (unsigned t=0;t<ncall_types;t++) free(call_types[t].params);
  free(call_types);
  free(w.alias);
  if(wasm_fall){ AirBlock *reordered=f->block; f->block=original_blocks; free(reordered); free(wasm_fall); }
  *out=(AirMachineCode){w.p,w.len};
  if (relocs) *relocs=pending;
  return 1;
fail:
  free(ssa_loc); free(sunk);
  free(w.p); free(pt); free(try_depth); free(regions); free(pending.items); air_release_allocation(&alloc);
  free(call_type); free(call_nparams);
  for (unsigned t=0;t<ncall_types;t++) free(call_types[t].params);
  free(call_types);
  free(w.alias);
  if(wasm_fall){ AirBlock *reordered=f->block; f->block=original_blocks; free(reordered); free(wasm_fall); }
  return air_compile_fail(error,why,line);
}


int air_compile_wasm(int memory64,int aux,AirFunction *f,AirMachineCode *out,
                     AirRelocs *relocs,AirCompileError *error) {
  return compile_wasm(memory64,aux,f,out,relocs,error,NULL,0,NULL);
}

/* Promote disjoint, non-escaping 8-byte scalar frame slots into AIR_VGET /
 * AIR_VSET variables BEFORE VPlan and wasm_try_vector_fill run, so counted
 * loops whose induction variables or pointers live in frame slots (e.g. HolyC
 * parameter homes) become visible to both VPlan SIMD128 vectorization and
 * wasm_try_vector_fill. Caller frees out->v and *vars_out when returning 1. */
static int wasm_promote_frame_to_vars(const AirFunction *f, AirFunction *out,
                                      AirVar **vars_out) {
  *vars_out = NULL;
  if (!f || !f->frame_size || f->has_setjmp || f->nasms || f->npins ||
      f->bc_fail_fn || f->is_vararg || !f->nv || f->nv > AIR_MAX_VALUES)
    return 0;
  AirFunction tmp = *f;
  tmp.v = malloc(f->nv * sizeof *tmp.v);
  if (!tmp.v) return 0;
  memcpy(tmp.v, f->v, f->nv * sizeof *tmp.v);
  wasm_propagate_frame_vars(&tmp);
  AirAllocation a = {0};
  a.last = calloc(tmp.nv, sizeof *a.last);
  a.spill = calloc(tmp.nv, sizeof *a.spill);
  if (!a.last || !a.spill) { air_release_allocation(&a); free(tmp.v); return 0; }
  for (unsigned k = 0; k < tmp.nb; k++)
    air_liveness_block(&tmp, &a, &tmp.block[k]);
  int folded_any = 0;
  for (unsigned i = 0; i < tmp.nv; i++) {
    if (!a.last[i]) continue;
    AirValue *v = &tmp.v[i];
    if (v->op != AIR_ADD || wt(v->type) != W_I64) continue;
    int fa = tmp.v[v->a].op == AIR_FRAME_ADDR && tmp.v[v->b].op == AIR_IMM;
    int fb = tmp.v[v->b].op == AIR_FRAME_ADDR && tmp.v[v->a].op == AIR_IMM;
    if (!fa && !fb) continue;
    int64_t base_off = (int64_t)(fa ? tmp.v[v->a].imm : tmp.v[v->b].imm);
    int64_t delta = (int64_t)(fa ? tmp.v[v->b].imm : tmp.v[v->a].imm);
    int64_t sum = base_off + delta;
    if (base_off < 0 && sum < 0 && sum >= -(int64_t)tmp.frame_size) {
      v->op = AIR_FRAME_ADDR;
      v->a = 0; v->b = 0; v->c = 0; v->aux = 0;
      v->imm = (uint64_t)sum;
      folded_any = 1;
    }
  }
  if (folded_any) {
    memset(a.last, 0, tmp.nv * sizeof *a.last);
    for (unsigned k = 0; k < tmp.nb; k++)
      air_liveness_block(&tmp, &a, &tmp.block[k]);
  }
  air_fold_frame_addresses(&tmp, &a);
  AirScalarFrameSlot fslots[64];
  int all_cov = 0;
  unsigned cnt = air_collect_partial_scalar_frame_slots(&tmp, &a, fslots, 64, 0, &all_cov);
  if (!cnt) { air_release_allocation(&a); free(tmp.v); return 0; }
  /* Only promote slots to AIR_VGET/AIR_VSET when all accesses share one Wasm
   * type (all I64 or all F64). Mixed I64/F64 bitcast-via-slot homes stay on
   * compile_wasm's fslots[] path which inserts reinterpret ops. */
  uint8_t seen_i64[64] = {0}, seen_f64[64] = {0};
  for (unsigned i = 0; i < tmp.nv; i++) {
    if (!a.last[i]) continue;
    const AirValue *v = &tmp.v[i];
    if ((v->op == AIR_LOAD || v->op == AIR_STORE) && tmp.v[v->a].op == AIR_FRAME_ADDR) {
      int fs = find_frame_slot(fslots, cnt, (int64_t)tmp.v[v->a].imm);
      if (fs < 0) continue;
      AirType ty = (v->op == AIR_LOAD) ? v->type : tmp.v[v->b].type;
      if (wt(ty) == W_F64) seen_f64[fs] = 1;
      else if (wt(ty) == W_I64) seen_i64[fs] = 1;
      else { seen_i64[fs] = 1; seen_f64[fs] = 1; }
    }
  }
  unsigned clean = 0;
  for (unsigned s = 0; s < cnt; s++) {
    if (seen_i64[s] ^ seen_f64[s]) {
      fslots[clean] = fslots[s];
      fslots[clean].fp = seen_f64[s];
      clean++;
    }
  }
  cnt = clean;
  if (!cnt) { air_release_allocation(&a); free(tmp.v); return 0; }
  AirVar *nvars = malloc((f->nvars + cnt) * sizeof *nvars);
  if (!nvars) { air_release_allocation(&a); free(tmp.v); return 0; }
  if (f->nvars) memcpy(nvars, f->vars, f->nvars * sizeof *nvars);
  for (unsigned s = 0; s < cnt; s++)
    nvars[f->nvars + s] = (AirVar){.type = fslots[s].fp ? AIR_F64 : AIR_I64};
  unsigned rewritten = 0;
  for (unsigned i = 0; i < tmp.nv; i++) {
    if (!a.last[i]) continue;
    AirValue *v = &tmp.v[i];
    if ((v->op == AIR_LOAD || v->op == AIR_STORE) && tmp.v[v->a].op == AIR_FRAME_ADDR) {
      int fs = find_frame_slot(fslots, cnt, (int64_t)tmp.v[v->a].imm);
      if (fs < 0) continue;
      unsigned vid = f->nvars + (unsigned)fs;
      if (v->op == AIR_LOAD) {
        v->op = AIR_VGET;
        v->a = 0; v->b = 0; v->c = 0; v->aux = 0;
        v->imm = vid;
        v->type = fslots[fs].fp ? AIR_F64 : AIR_I64;
      } else {
        v->op = AIR_VSET;
        v->a = v->b; v->b = 0; v->c = 0; v->aux = 0;
        v->imm = vid;
        v->type = tmp.v[v->a].type;
      }
      rewritten++;
    }
  }
  air_release_allocation(&a);
  if (!rewritten) { free(nvars); free(tmp.v); return 0; }
  tmp.vars = nvars;
  tmp.nvars = f->nvars + cnt;
  if (!air_valid(&tmp)) { free(nvars); free(tmp.v); return 0; }
  *out = tmp;
  *vars_out = nvars;
  return 1;
}

int air_compile_wasm_jit_runtime(AirFunction *f,AirMachineCode *out,AirRelocs *relocs,
                                 AirCompileError *error,const AirWasmJitOptions *poll) {
  if (!f || !out || out->bytes || out->size || (relocs && (relocs->items || relocs->count)) ||
      (f->argc && !f->param_f64) || (!f->skip_verify && !air_valid(f)))
    return air_compile_fail(error,"invalid Wasm JIT compile inputs",0);
  if (!poll) return air_compile_fail(error,"missing Wasm JIT options",0);
  AirFunction promoted = {0};
  AirVar *pvars = NULL;
  int has_prom = f->loop_vectorize ? wasm_promote_frame_to_vars(f, &promoted, &pvars) : 0;
  AirFunction *src = has_prom ? &promoted : f;
  AirFunction widened = {0}, packed = {0};
  int has_wide = 0, has_pack = 0;
  AirFunction *cand = src;
  if (cand->loop_vectorize &&
      air_vectorize_counted_loop(cand, &widened, AIR_TARGET_WASM64)) {
    has_wide = 1;
    cand = &widened;
  }
  if ((cand->loop_vectorize || (cand->target_features & AIR_FEATURE_SIMD128)) &&
      air_slp_f32_pack(cand, &packed, AIR_TARGET_WASM64) > 0) {
    has_pack = 1;
    cand = &packed;
  }
  if (cand != src) {
    int ok = compile_wasm(1, 1, cand, out, relocs, error, poll, 0, NULL);
    if (has_pack) { free(packed.v); free(packed.block); }
    if (has_wide) air_vectorize_dispose(src, &widened);
    if (ok) { if (has_prom) { free(promoted.v); free(pvars); } return 1; }
    if (error) *error = (AirCompileError){0};
  }
  int ok = compile_wasm(1,1,src,out,relocs,error,poll,0,NULL);
  if (has_prom) { free(promoted.v); free(pvars); }
  return ok;
}

int air_compile_wasm_module(AirFunction *f, int memory64, AirMachineCode *out,
                           AirRelocs *relocs, AirCompileError *error,
                           const AirWasmJitOptions *options) {
  if (!f || !out || out->bytes || out->size || (relocs && (relocs->items || relocs->count)) ||
      (f->argc && !f->param_f64) || (!f->skip_verify && !air_valid(f)))
    return air_compile_fail(error,"invalid Wasm module compile inputs",0);
  return compile_wasm(memory64,0,f,out,relocs,error,options,0,NULL);
}


int air_compile_wasm_jit(AirFunction *f,AirMachineCode *out,AirRelocs *relocs,
                         AirCompileError *error,uint64_t flag,uint64_t check,uint64_t yield) {
  const AirWasmJitOptions poll={.flag=flag,.check=check,.yield=yield};
  return air_compile_wasm_jit_runtime(f,out,relocs,error,&poll);
}


int air_compile_wasm_bundle_body_ex(AirFunction *f,AirMachineCode *out,
                                    AirRelocs *relocs,AirCompileError *error,
                                    const AirWasmRuntimeProfile *profile,
                                    uint64_t guest_base) {
  if (!f || !out || out->bytes || out->size || (relocs && (relocs->items || relocs->count)) ||
      (f->argc && !f->param_f64) || (!f->skip_verify && !air_valid(f)))
    return air_compile_fail(error,"invalid Wasm bundle body inputs",0);
  const AirWasmJitOptions opt={.guest_base=guest_base,.profile=profile,
    .plain_indirect_calls=profile?profile->plain_calls:0,
    .call_signature=profile?profile->call_signature:NULL,
    .call_signature_ctx=profile?profile->call_signature_ctx:NULL,
    .call_types=profile?profile->call_types:NULL,
    .ncall_types=profile?profile->ncall_types:0};
  AirFunction promoted = {0};
  AirVar *pvars = NULL;
  int has_prom = f->loop_vectorize ? wasm_promote_frame_to_vars(f, &promoted, &pvars) : 0;
  AirFunction *src = has_prom ? &promoted : f;
  AirTarget wtgt = (profile && profile->memory32) ? AIR_TARGET_WASM32 : AIR_TARGET_WASM64;
  AirFunction widened = {0}, packed = {0};
  int has_wide = 0, has_pack = 0;
  AirFunction *cand = src;
  if (cand->loop_vectorize &&
      air_vectorize_counted_loop(cand, &widened, wtgt)) {
    has_wide = 1;
    cand = &widened;
  }
  if ((cand->loop_vectorize || (cand->target_features & AIR_FEATURE_SIMD128)) &&
      air_slp_f32_pack(cand, &packed, wtgt) > 0) {
    has_pack = 1;
    cand = &packed;
  }
  if (cand != src) {
    int ok = compile_wasm(profile && profile->memory32 ? 0 : 1, 1, cand,
                          out, relocs, error, &opt, 1, NULL);
    if (has_pack) { free(packed.v); free(packed.block); }
    if (has_wide) air_vectorize_dispose(src, &widened);
    if (ok) { if (has_prom) { free(promoted.v); free(pvars); } return 1; }
    if (error) *error = (AirCompileError){0};
  }
  int ok = compile_wasm(profile && profile->memory32 ? 0 : 1,1,src,out,relocs,
                        error,&opt,1,NULL);
  if (has_prom) { free(promoted.v); free(pvars); }
  return ok;
}

int air_compile_wasm_bundle_body(AirFunction *f,AirMachineCode *out,
                                 AirRelocs *relocs,AirCompileError *error) {
  return air_compile_wasm_bundle_body_ex(f,out,relocs,error,NULL,UINT64_C(1048576));
}

typedef struct {
  uint8_t *params;
  unsigned result;
} WasmLinkedType;

/* Reject addresses from the native image, runtime calls and unsupported ABI
 * state before compiling anything. Standalone frames can only be accessed
 * through their own checked scalar load/store slots. */
static int wasm_linked_signature(const AirFunction *f,WasmLinkedType *type) {
  if (!f || f->argc>1000 || f->is_vararg || f->sysv_ret_abi || f->has_setjmp ||
      f->nasms || f->npins || !air_valid(f)) return 0;
  if (f->param_stack)
    for (unsigned j=0;j<f->argc;j++) if (f->param_stack[j].size) return 0;
  type->params=calloc((size_t)f->argc+1,1);
  if (!type->params) return 0;
  for (unsigned i=0;i<f->nv;i++) {
    const AirValue *v=&f->v[i];
    if (v->op==AIR_ARG) type->params[v->imm]=(uint8_t)wt_abi(v->type);
    /* Native lowering can leave an unused SHORT_ADDR placeholder for a
     * direct call. Normal Wasm liveness omits it; a live one is rejected
     * by emit_value rather than becoming a native or table pointer. */
    switch (v->op) {
    case AIR_DATA_ADDR: case AIR_WASM_TRY: case AIR_WASM_LONGJMP:
    case AIR_ATOMIC_CAS: case AIR_ATOMIC_RMW: case AIR_BITOP:
    case AIR_MEMORY:
    case AIR_MEMCHR: case AIR_STRLEN: case AIR_BYTE_XLAT: case AIR_BYTE_SCAN_LUT: case AIR_CUSE: case AIR_STRCPY: case AIR_BLIT_KEY8:
    case AIR_V128_BIN_MEM: case AIR_V128_LANE_MEM:
    case AIR_STACK_ALLOC: case AIR_STACK_SAVE: case AIR_STACK_RESTORE:
      return 0;
    case AIR_LOAD: case AIR_STORE:
      if (f->v[v->a].op!=AIR_FRAME_ADDR) return 0;
      break;
    default: break;
    }
  }
  for (unsigned j=0;j<f->argc;j++)
    if (!type->params[j]) type->params[j]=W_I64;
  type->result=f->ret_f64?W_F64:W_I64;
  for (unsigned b=0;b<f->nb;b++) if (f->block[b].exit==AIR_RET) {
    type->result=wt_abi(f->v[f->block[b].result].type);
    break;
  }
  return 1;
}

int air_compile_wasm_linked(const AirWasmLinkedFunction *funcs,unsigned count,
                            AirMachineCode *out) {
  if (!funcs || !count || !out || out->bytes || out->size) return 0;
  WasmLinkedType *types=calloc(count,sizeof *types);
  if (!types) return 0;
  Wasm w={0};
  unsigned exports=0;
  int ok=0;
  for (unsigned i=0;i<count;i++) {
    if (!wasm_linked_signature(funcs[i].body,&types[i])) goto done;
    if (funcs[i].export_name) {
      for (unsigned j=0;j<i;j++)
        if (funcs[j].export_name && !strcmp(funcs[j].export_name,funcs[i].export_name))
          goto done;
      exports++;
    }
  }
  if (!exports) goto done;
  for (unsigned i=0;i<count;i++) {
    const AirFunction *f=funcs[i].body;
    for (unsigned vi=0;vi<f->nv;vi++) {
      const AirValue *v=&f->v[vi];
      if (v->op!=AIR_CALL) continue;
      const AirCall *call=&f->calls[v->aux];
      if (!call->is_short || call->is_vararg || call->x64_ms_abi || call->x64_tls_gd ||
          call->sysv_ret_abi || call->has_vargc_val || call->vargc_imm ||
          !funcs[i].call_targets)
        goto done;
      unsigned dst=funcs[i].call_targets[v->aux];
      if (dst>=count || call->nargs!=funcs[dst].body->argc ||
          wt_abi(v->type)!=types[dst].result) goto done;
      for (unsigned j=0;j<call->nargs;j++) {
        const AirCallArg *a=&f->call_args[call->arg_start+j];
        if (a->on_stack.size || f->v[a->val].op==AIR_FRAME_ADDR ||
            wt_abi(f->v[a->val].type)!=types[dst].params[j]) goto done;
      }
    }
  }
  static const uint8_t header[]={0,0x61,0x73,0x6d,1,0,0,0};
  for (unsigned i=0;i<sizeof header;i++) put(&w,header[i]);
  size_t mark=section(&w,1); uleb(&w,count);
  for (unsigned i=0;i<count;i++) {
    const AirFunction *f=funcs[i].body;
    put(&w,0x60); uleb(&w,f->argc);
    for (unsigned j=0;j<f->argc;j++) put(&w,types[i].params[j]);
    put(&w,1); put(&w,types[i].result);
  }
  size_finish(&w,mark);
  mark=section(&w,3); uleb(&w,count);
  for (unsigned i=0;i<count;i++) uleb(&w,i);
  size_finish(&w,mark);
  /* The normal Wasm32 frame stack works for inter-function calls too:
   * every frame reserves space below the saved top and restores it on RET. */
  mark=section(&w,5); put(&w,1); put(&w,0); uleb(&w,AIR_WASM_FRAME_PAGES);
  size_finish(&w,mark);
  mark=section(&w,6); put(&w,1); put(&w,W_I32); put(&w,1);
  iconst(&w,0x41,AIR_WASM_FRAME_TOP); put(&w,0x0b); size_finish(&w,mark);
  mark=section(&w,7); uleb(&w,exports);
  for (unsigned i=0;i<count;i++) if (funcs[i].export_name) {
    name(&w,funcs[i].export_name); put(&w,0); uleb(&w,i);
  }
  size_finish(&w,mark);
  mark=section(&w,10); uleb(&w,count);
  for (unsigned i=0;i<count;i++) {
    AirMachineCode body={0};
    unsigned no_calls=UINT_MAX;
    const unsigned *targets=funcs[i].call_targets?funcs[i].call_targets:&no_calls;
    if (!compile_wasm(0,0,funcs[i].body,&body,NULL,NULL,NULL,0,targets))
      goto done;
    uleb(&w,(unsigned)body.size);
    for (size_t j=0;j<body.size;j++) put(&w,body.bytes[j]);
    air_machine_code_dispose(&body);
    if (w.failed) goto done;
  }
  size_finish(&w,mark);
  if (!w.failed) {
    *out=(AirMachineCode){w.p,w.len};
    w.p=NULL;
    ok=1;
  }
done:
  for (unsigned i=0;i<count;i++) free(types[i].params);
  free(types);
  free(w.p);
  return ok;
}
