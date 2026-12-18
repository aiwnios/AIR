#include "private.h"

enum { W_I64=0x7e, W_F32=0x7d, W_F64=0x7c, W_I32=0x7f, AIR_WASM_DEFAULT_ARGC=16 };
typedef struct { uint8_t *p; size_t len, cap, set_end, set_op; unsigned set_id; int failed; } Wasm;

typedef struct {
  unsigned fixed_word_argc;
  const char *import_module;
  const char *frame_cell_sym;
  const char *ffi_sym;
  const char *ffi_suspend_sym;
  const char *jit_call_sym;
  const char *memory_sym;
  const char *scratch_sym;
  const char *table_sym;
  const char *table_index_sym;
  const char *exn_tag_sym;
  unsigned bundle_import_base;
} ResolvedWasmProfile;

static ResolvedWasmProfile resolve_wasm_profile(const AirWasmJitOptions *poll) {
  const AirWasmRuntimeProfile *p = poll ? poll->profile : NULL;
  return (ResolvedWasmProfile){
    .fixed_word_argc = (p && p->fixed_word_argc) ? p->fixed_word_argc : AIR_WASM_DEFAULT_ARGC,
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
  };
}

static void put(Wasm *w, unsigned byte) {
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
static void local(Wasm *w,unsigned op,unsigned id) {
  if (op==0x20 && w->set_end && w->len==w->set_end && w->set_id==id && !w->failed) {
    w->p[w->set_op]=0x22; w->set_end=0;
    return;
  }
  size_t mark=w->len;
  put(w,op); uleb(w,id);
  if (op==0x21) { w->set_end=w->len; w->set_op=mark; w->set_id=id; }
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
static unsigned wt(AirType t) { return t==AIR_F32 ? W_F32 : t==AIR_F64 ? W_F64 : W_I64; }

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
                        unsigned max_i64,unsigned max_f32,unsigned max_f64,
                        int dispatch,int polling,unsigned scratch,
                        int framed,int cell,int has_try) {
  unsigned n=f->nvars+nframe_slots+max_i64+max_f32+max_f64+
             (unsigned)dispatch+(unsigned)polling+scratch+framed+cell+3u*has_try;
  size_t mark=w->len;
  /* Reserve the ULEB width of the worst-case number of groups. A padded
   * count avoids moving the vector when an unusually large function has
   * only a few groups. */
  uleb(w,n); size_t after=w->len;
  LocalRuns r={0};
  for (unsigned i=0;i<f->nvars;i++) local_run(w,&r,wt(f->vars[i].type));
  for (unsigned i=0;i<nframe_slots;i++) local_run(w,&r,frame_fp[i] ? W_F64 : W_I64);
  for (unsigned i=0;i<max_i64;i++) local_run(w,&r,W_I64);
  for (unsigned i=0;i<max_f32;i++) local_run(w,&r,W_F32);
  for (unsigned i=0;i<max_f64;i++) local_run(w,&r,W_F64);
  if (dispatch) local_run(w,&r,W_I32);
  if (polling) local_run(w,&r,W_I32);
  for (unsigned i=0;i<scratch+(unsigned)framed+(unsigned)cell+2u*has_try;i++)
    local_run(w,&r,W_I64);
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
/* A leaf's static frame is private to the current task. No generated
 * call can re-enter it, so the task's allocation top need not be changed.
 * That also leaves the cell untouched if a memory access traps. */
static void leaf_frame(Wasm *w,unsigned top,unsigned size,unsigned cell,int bounded,unsigned import_id) {
  local(w,0x10,import_id); /* __aiwn_frame_cell() */
  local(w,0x22,top); put(w,0x50); /* reject allocation failure/null cell */
  put(w,0x04); put(w,0x40); put(w,0); put(w,0x0b);
  if (cell!=UINT_MAX) { local(w,0x20,top); local(w,0x21,cell); }
  local(w,0x20,cell==UINT_MAX?top:cell);
  put(w,0x29); put(w,3); put(w,0); /* read the current top */
  local(w,0x22,top); iconst(w,0x42,size); put(w,0x54); /* top < frame size */
  put(w,0x04); put(w,0x40); put(w,0); put(w,0x0b);
  if (bounded) {
    local(w,0x20,top); iconst(w,0x42,size); put(w,0x7d);
    local(w,0x20,cell); iconst(w,0x42,8); put(w,0x7d);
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
static unsigned memop(int store,unsigned aux,unsigned t) {
  if (aux&~63u) return 0;
  if (t==W_F32) return aux==(32|4) ? (store?0x38:0x2a) : 0;
  if (t==W_F64) return aux==(32|8) ? (store?0x39:0x2b) : 0;
  if (aux&32) return 0;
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
  if (t==W_I64) iconst(w,0x42,v->imm);
  else {
    put(w,t==W_F32 ? 0x43 : 0x44);
    for (unsigned j=0;j<(t==W_F32?4u:8u);j++) put(w,(unsigned)(v->imm>>(j*8)));
  }
}

static void wasm_get(Wasm *w,const AirFunction *f,const unsigned *ssa_loc,unsigned id) {
  if (f->v[id].op==AIR_IMM && ssa_loc[id]==UINT_MAX)
    wasm_emit_imm(w,&f->v[id]);
  else
    local(w,0x20,ssa_loc[id]);
}

static void local_address(Wasm *w,unsigned id,int memory64) {
  if (!memory64) {
    local(w,0x20,id); iconst(w,0x42,UINT64_C(1)<<32); put(w,0x5a); /* i64.ge_u */
    put(w,0x04); put(w,0x40); put(w,0); put(w,0x0b); /* if: unreachable */
  }
  local(w,0x20,id);
  if (!memory64) put(w,0xa7); /* i32.wrap_i64 */
}

/* AIR integer SSA is still i64 on wasm32. Only addresses and bulk memory
 * lengths use i32. Prevent a high-bit address from silently aliasing page 0. */
static void address(Wasm *w,const AirFunction *f,const unsigned *ssa_loc,unsigned id,int memory64) {
  if (!memory64) {
    if (f->v[id].op==AIR_IMM && ssa_loc[id]==UINT_MAX) {
      if (f->v[id].imm>=UINT64_C(1)<<32) put(w,0); /* unreachable */
      iconst(w,0x41,(uint32_t)f->v[id].imm);
      return;
    }
    wasm_get(w,f,ssa_loc,id); iconst(w,0x42,UINT64_C(1)<<32); put(w,0x5a); /* i64.ge_u */
    put(w,0x04); put(w,0x40); put(w,0); put(w,0x0b); /* if: unreachable */
  }
  wasm_get(w,f,ssa_loc,id);
  if (!memory64) put(w,0xa7); /* i32.wrap_i64 */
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
  local(w,0x20,cell);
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
    into_word(w,wt(f->v[id].type));
  }
  for (unsigned j=call->nargs;j<fixed_argc;j++) iconst(w,0x42,0);
}

typedef struct {
  const AirWasmJitOptions *opt;
  ResolvedWasmProfile prof;
  unsigned jit, host, suspend, indirect_type;
} WasmCalls;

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
  put(w,0x11); put(w,type); put(w,0);
  if (jit_import!=UINT_MAX) {
    put(w,0x05);
    call_bridge(w,f,call,ssa_loc,id,jit_import,fixed_argc);
    put(w,0x0b);
  }
}

static void call_runtime(Wasm *w,const AirFunction *f,const AirCall *call,
                          const unsigned *ssa_loc,unsigned id,const WasmCalls *calls,int bundle) {
  const AirWasmJitOptions *opt=calls->opt;
  unsigned fixed_argc=calls->prof.fixed_word_argc;
  if (bundle && f->v[id].op==AIR_IMM && f->v[id].imm>=opt->guest_base) {
    /* Within the AOT bundle, leading imports precede bundle function 0,
     * so guest table index `addr` is static WASM function index
     * bundle_import_base + (addr - guest_base). Emitting direct `call`
     * avoids indirect dispatch and enables host-engine inlining. */
    call_args(w,f,call,ssa_loc,fixed_argc);
    local(w,0x10,(unsigned)(calls->prof.bundle_import_base+(f->v[id].imm-opt->guest_base)));
    return;
  }
  if (calls->host==UINT_MAX) {
    call_guest(w,f,call,ssa_loc,id,calls->jit,calls->indirect_type,fixed_argc);
    return;
  }
  if (f->v[id].op==AIR_IMM) {
    uint64_t addr=f->v[id].imm;
    AirWasmCallee abi=opt->classify?opt->classify(addr):
                           addr>=opt->guest_base?AIR_WASM_GUEST:AIR_WASM_HOST;
    if (abi==AIR_WASM_GUEST) call_guest(w,f,call,ssa_loc,id,calls->jit,calls->indirect_type,fixed_argc);
    else call_bridge(w,f,call,ssa_loc,id,abi==AIR_WASM_SUSPEND?calls->suspend:calls->host,fixed_argc);
    return;
  }
  wasm_get(w,f,ssa_loc,id); iconst(w,0x42,opt->guest_base); put(w,0x5a); /* ge_u */
  put(w,0x04); put(w,W_I64);
  call_guest(w,f,call,ssa_loc,id,calls->jit,calls->indirect_type,fixed_argc);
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
    int n=air_arity(v->op);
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

#define GET(j) wasm_get(w,f,ssa_loc,(j))
static int find_frame_slot(const AirScalarFrameSlot *slots,unsigned nslots,int64_t off) {
  for (unsigned k=0;k<nslots;k++) if (slots[k].offset==off) return (int)k;
  return -1;
}

static int emit_value(Wasm *w,const AirFunction *f,unsigned blk_start,unsigned i,
                      const unsigned *ssa_loc,unsigned frame_base,
                      const AirScalarFrameSlot *fslots,unsigned nfslots,const uint8_t *ffp,
                      const uint8_t *pt,int memory64,int aux,unsigned scratch,unsigned frame_top,
                      unsigned frame_cell,const WasmCalls *calls,int bundle,unsigned try_target,AirRelocs *pending) {
  const AirValue *v=&f->v[i];
  unsigned t=wt(v->type), op=0, arity=0;
  unsigned a=air_arity(v->op)>0 ? wt(f->v[v->a].type) : W_I64;
  unsigned b=air_arity(v->op)>1 ? wt(f->v[v->b].type) : W_I64;
  static const uint8_t integers[AIR_OP_COUNT]={
    [AIR_ADD]=0x7c,[AIR_SUB]=0x7d,[AIR_MUL]=0x7e,
    [AIR_SDIV]=0x7f,[AIR_UDIV]=0x80,[AIR_SMOD]=0x81,[AIR_UMOD]=0x82,
    [AIR_AND]=0x83,[AIR_OR]=0x84,[AIR_XOR]=0x85,
    [AIR_SHL]=0x86,[AIR_SAR]=0x87,[AIR_SHR]=0x88,
  };
  if ((unsigned)v->op < AIR_OP_COUNT && integers[v->op]) {
    if (a!=W_I64 || b!=W_I64 || t!=W_I64) return 0;
    GET(v->a); GET(v->b); put(w,integers[v->op]);
    goto result;
  }
  switch (v->op) {
  case AIR_NOP: return 1;
  case AIR_IMM:
    if (ssa_loc[i]==UINT_MAX) return 1;
    wasm_emit_imm(w,v);
    break;
  case AIR_ARG:
    if (pt[v->imm]!=t) return 0;
    local(w,0x20,(unsigned)v->imm);
    if (aux) from_word(w,t);
    break;
  case AIR_COPY:
    if (a!=t) return 0;
    GET(v->a); break;
  case AIR_VGET:
    if (wt(f->vars[v->imm].type)!=t) return 0;
    local(w,0x20,(aux?calls->prof.fixed_word_argc:f->argc)+(unsigned)v->imm); break;
  case AIR_VSET:
    if (wt(f->vars[v->imm].type)!=a) return 0;
    GET(v->a); local(w,0x21,(aux?calls->prof.fixed_word_argc:f->argc)+(unsigned)v->imm); return 1;
  case AIR_NEG: case AIR_BNOT: case AIR_ZERO:
    if (a!=W_I64 || t!=W_I64) return 0;
    if (v->op==AIR_NEG) { iconst(w,0x42,0); GET(v->a); put(w,0x7d); }
    else if (v->op==AIR_BNOT) { GET(v->a); iconst(w,0x42,UINT64_MAX); put(w,0x85); }
    else { GET(v->a); put(w,0x50); put(w,0xad); }
    break;
  case AIR_SEXT: case AIR_ZEXT: {
    if (a!=W_I64 || t!=W_I64 || (v->aux!=1 && v->aux!=2 && v->aux!=4)) return 0;
    GET(v->a);
    if (v->op==AIR_SEXT) put(w,v->aux==1 ? 0xc2 : v->aux==2 ? 0xc3 : 0xc4);
    else { iconst(w,0x42,(UINT64_C(1)<<(v->aux*8))-1); put(w,0x83); }
    break;
  }
  case AIR_ICMP: case AIR_FCMP: {
    static const uint8_t ic[]={0x51,0x52,0x53,0x57,0x55,0x59,0x54,0x58,0x56,0x5a};
    static const uint8_t fc[]={0,1,2,4,3,5};
    if (a!=b || t!=W_I64 || (v->op==AIR_ICMP)!=(a==W_I64)) return 0;
    GET(v->a); GET(v->b);
    put(w,a==W_I64 ? ic[v->aux] : (a==W_F32?0x5b:0x61)+fc[v->aux]);
    put(w,0xad); break;
  }
  case AIR_SELECT:
    if (a!=W_I64 || b!=t || wt(f->v[v->c].type)!=t) return 0;
    GET(v->b); GET(v->c); GET(v->a); put(w,0x50); put(w,0x45); put(w,0x1b); break;
  case AIR_LOAD: case AIR_STORE: {
    int store=v->op==AIR_STORE;
    if (a!=W_I64 || !(op=memop(store,(unsigned)v->aux,store?b:t))) return 0;
    if (nfslots && f->v[v->a].op==AIR_FRAME_ADDR) {
      int fs=find_frame_slot(fslots,nfslots,(int64_t)f->v[v->a].imm);
      if (fs>=0) {
        unsigned floc=frame_base+(unsigned)fs;
        if (store) {
          GET(v->b);
          if (ffp[fs] && b==W_I64) from_word(w,W_F64);
          else if (!ffp[fs] && b!=W_I64) into_word(w,b);
          local(w,0x21,floc);
          return 1;
        }
        local(w,0x20,floc);
        if (ffp[fs] && t==W_I64) into_word(w,W_F64);
        else if (!ffp[fs] && t!=W_I64) from_word(w,t);
        break;
      }
    }
    unsigned mem_base=v->a;
    uint32_t mem_off=0;
    wasm_match_mem_offset(f,blk_start,v->a,&mem_base,&mem_off);
    address(w,f,ssa_loc,mem_base,memory64);
    if (store) GET(v->b);
    put(w,op); put(w,0); uleb(w,mem_off); /* unaligned, folded constant offset */
    if (store) return 1;
    break;
  }
  case AIR_FRAME_ADDR:
    if (nfslots) return 1;
    if (frame_top==UINT_MAX || t!=W_I64 || !frame_access(f,i,calls->opt?0:1)) return 0;
    local(w,0x20,frame_top); iconst(w,0x42,v->imm); put(w,0x7c);
    break;
  case AIR_DATA_ADDR:
    if (!pending->items || t!=W_I64 || v->aux<0) return 0;
    put(w,0x42);
    pending->items[pending->count++]=(AirReloc){
      AIR_RELOC_WASM_I64,(unsigned)w->len,(unsigned)v->aux,(int64_t)v->imm,10
    };
    for (unsigned j=0;j<9;j++) put(w,0x80);
    put(w,0);
    break;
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
    break;
  case AIR_WASM_TRY:
    if (!calls->opt || a!=W_I64 || t!=W_I64 ||
        frame_top==UINT_MAX || try_target==UINT_MAX) return 0;
    GET(v->a); try_cookie(w,frame_top,(unsigned)f->frame_size);
    put(w,0x37); put(w,3); put(w,0); /* pad[0]: activation cookie */
    GET(v->a); iconst(w,0x42,try_target);
    put(w,0x37); put(w,3); put(w,8); /* pad[1]: catch block */
    iconst(w,0x42,0);
    break;
  case AIR_WASM_LONGJMP:
    if (!calls->opt || a!=W_I64 || t!=W_I64) return 0;
    GET(v->a); put(w,0x29); put(w,3); put(w,0);
    GET(v->a); put(w,0x29); put(w,3); put(w,8);
    put(w,0x08); put(w,0); /* throw the shared HolyC tag */
    return 1;
  case AIR_CALL: {
    if (!aux || a!=W_I64) return 0;
    const AirCall *call=&f->calls[v->aux];
    for (unsigned j=0;j<call->nargs;j++) {
      const AirCallArg *arg=&f->call_args[call->arg_start+j];
      if ((wt(f->v[arg->val].type)!=W_I64)!=!!arg->is_f64) return 0;
    }
    if (frame_cell!=UINT_MAX)
      enter_nested(w,frame_top,frame_cell,(unsigned)f->frame_size);
    call_runtime(w,f,call,ssa_loc,v->a,calls,bundle);
    from_word(w,t);
    if (frame_cell!=UINT_MAX) {
      local(w,0x21,ssa_loc[i]);
      leave_nested(w,frame_top,frame_cell);
      return 1;
    }
    break;
  }
  case AIR_UMULHI:
    if (a!=W_I64 || b!=W_I64 || t!=W_I64) return 0;
    mulhi(w,f,ssa_loc,v->a,v->b,scratch); break;
  case AIR_MEMCMP_SMALL: {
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
      break;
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
    break;
  }
  case AIR_ATOMIC_RMW: {
    const unsigned width=(unsigned)v->aux&15, rmw=((unsigned)v->aux>>4)&15;
    if (a!=W_I64 || b!=W_I64 || t!=W_I64 || rmw>4 ||
        (width!=1 && width!=2 && width!=4 && width!=8) || (unsigned)v->aux>0x148)
      return 0;
    const unsigned lane=width==8?1:width==1?4:width==2?5:6;
    const unsigned align=width==8?3:width==1?0:width==2?1:2;
    address(w,f,ssa_loc,v->a,memory64);
    GET(v->b);
    put(w,0xfe); uleb(w,0x1e + 7*rmw + lane); uleb(w,align); uleb(w,0);
    if ((v->aux&256) && width<8) put(w,0xc0+align+2); /* i64.extend{8,16,32}_s */
    break;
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
    break;
  }
  case AIR_ATOMIC_CAS: {
    const unsigned cop=v->aux==1?0x4c:v->aux==2?0x4d:v->aux==4?0x4e:0x49;
    const unsigned align=v->aux==1?0:v->aux==2?1:v->aux==4?2:3;
    address(w,f,ssa_loc,v->a,memory64);
    GET(v->b);
    GET(v->c);
    put(w,0xfe); uleb(w,cop); uleb(w,align); uleb(w,0);
    break;
  }
  case AIR_V128_BIN_MEM: {
    static const uint8_t ops[]={0x4e,0x50,0x51};
    address(w,f,ssa_loc,v->a,memory64);
    address(w,f,ssa_loc,v->b,memory64);
    put(w,0xfd); put(w,0); put(w,0); put(w,0); /* v128.load */
    address(w,f,ssa_loc,v->c,memory64);
    put(w,0xfd); put(w,0); put(w,0); put(w,0);
    put(w,0xfd); put(w,ops[v->aux]);
    put(w,0xfd); put(w,11); put(w,0); put(w,0); /* v128.store */
    GET(v->a);
    break;
  }
  case AIR_MEMCPY_SMALL: case AIR_MEMSET_SMALL:
    if (a!=W_I64 || !v->imm || v->imm>128) return 0;
    address(w,f,ssa_loc,v->a,memory64);
    if (v->op==AIR_MEMCPY_SMALL) {
      if (b!=W_I64) return 0;
      address(w,f,ssa_loc,v->b,memory64);
    } else {
      if ((unsigned)v->aux>255) return 0;
      iconst(w,0x41,(unsigned)v->aux);
    }
    iconst(w,memory64?0x42:0x41,v->imm);
    put(w,0xfc); put(w,v->op==AIR_MEMCPY_SMALL?10:11);
    put(w,0); /* memory index */
    if (v->op==AIR_MEMCPY_SMALL) put(w,0);
    return 1;
  case AIR_FADD: case AIR_FSUB: case AIR_FMUL: case AIR_FDIV:
    if (a!=t || b!=t || t==W_I64) return 0;
    arity=2;
    op=(t==W_F32?0x92:0xa0)+(v->op-AIR_FADD);
    break;
  case AIR_FABS: case AIR_FNEG: case AIR_FSQRT:
    if (a!=t || t==W_I64) return 0;
    arity=1;
    op=(t==W_F32?0x8b:0x99)+(v->op==AIR_FABS?0:v->op==AIR_FNEG?1:6);
    break;
  case AIR_FCONVERT:
    if (a==W_I64 || t==W_I64 || a==t) return 0;
    arity=1; op=t==W_F32 ? 0xb6 : 0xbb; break;
  case AIR_I2F: case AIR_U2F:
    if (a!=W_I64 || t==W_I64) return 0;
    arity=1; op=(t==W_F32?0xb4:0xb9)+(v->op==AIR_U2F); break;
  case AIR_F2I: case AIR_F2U:
    if (a==W_I64 || t!=W_I64) return 0;
    GET(v->a); put(w,0xfc); put(w,(a==W_F32?4:6)+(v->op==AIR_F2U)); break;
  case AIR_BITCAST_I2F:
    if (a!=W_I64 || t==W_I64) return 0;
    GET(v->a);
    if (t==W_F32) put(w,0xa7);
    put(w,t==W_F32?0xbe:0xbf); break;
  case AIR_BITCAST_F2I:
    if (a==W_I64 || t!=W_I64) return 0;
    GET(v->a); put(w,a==W_F32?0xbc:0xbd);
    if (a==W_F32) put(w,0xad);
    break;
  default: return 0;
  }
  if (arity) { GET(v->a); if (arity==2) GET(v->b); put(w,op); }
result:
  local(w,0x21,ssa_loc[i]);
  return 1;
}
#undef GET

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

static void wasm_switch_index(Wasm *w, unsigned sel, uint64_t first);

static void wasm_switch_tree(Wasm *w, const WasmRegion *regions,
                             const AirSwitchCase *c, unsigned n,
                             unsigned dft, unsigned sel, unsigned k, unsigned nb,
                             unsigned depth, int dispatch, unsigned pc) {
  if (n <= 3) {
    for (unsigned j = 0; j < n; j++) {
      if (c[j].span) {
        wasm_switch_index(w, sel, c[j].key);
        iconst(w, 0x42, c[j].span);
        put(w, 0x58); /* i64.le_u */
      } else {
        local(w, 0x20, sel);
        iconst(w, 0x42, c[j].key);
        put(w, 0x51); /* i64.eq */
      }
      wasm_switch_jcc(w, regions, c[j].block, k, nb, depth, dispatch, pc);
    }
    wasm_switch_jump(w, regions, dft, k, nb, depth, dispatch, pc);
    return;
  }
  unsigned mid = n / 2;
  local(w, 0x20, sel);
  iconst(w, 0x42, c[mid].key);
  put(w, 0x53); /* i64.lt_s */
  put(w, 0x04); put(w, 0x40);
  wasm_switch_tree(w, regions, c, mid, dft, sel, k, nb, depth + 1, dispatch, pc);
  put(w, 0x05);
  wasm_switch_tree(w, regions, c + mid, n - mid, dft, sel, k, nb, depth + 1, dispatch, pc);
  put(w, 0x0b);
  /* Both arms branch away. State that explicitly for the Wasm validator. */
  put(w, 0x00);
}

static void wasm_switch_index(Wasm *w, unsigned sel, uint64_t first) {
  local(w, 0x20, sel);
  if (first) { iconst(w, 0x42, 0 - first); put(w, 0x7c); }
}

static void wasm_switch_compact(Wasm *w, const WasmRegion *regions,
                                AirSwitchKind kind, const AirSwitchCompact *p,
                                unsigned dft, unsigned sel, unsigned k, unsigned nb,
                                int dispatch, unsigned pc) {
  const AirSwitchRun *r = p->runs;
  if (kind == AIR_SWITCH_BITS) {
    if (p->guarded) {
      wasm_switch_index(w, sel, r->first);
      iconst(w, 0x42, r->last - r->first);
      put(w, 0x56); /* i64.gt_u */
      wasm_switch_jcc(w, regions, dft, k, nb, 0, dispatch, pc);
    }
    iconst(w, 0x42, p->mask);
    wasm_switch_index(w, sel, r->first);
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
      iconst(w, 0x42, r->first);
      put(w, 0x51); /* i64.eq */
    } else {
      wasm_switch_index(w, sel, r->first);
      iconst(w, 0x42, r->last - r->first);
      put(w, 0x58); /* i64.le_u */
    }
    wasm_switch_jcc(w, regions, r->target, k, nb, 0, dispatch, pc);
  }
  wasm_switch_jump(w, regions, dft, k, nb, 0, dispatch, pc);
}

static void wasm_emit_switch(Wasm *w, const AirFunction *f, const WasmRegion *regions,
                             const AirBlock *b, unsigned k, unsigned nb,
                             unsigned sel, int dispatch, unsigned pc) {
  const AirSwitch *sw = &f->switches[b->target];
  unsigned dft = air_switch_case_body(f, sw->default_block);
  const AirSwitchCase *c = sw->count ? f->switch_cases + sw->start : NULL;
  AirSwitchCompact compact;
  AirSwitchKind kind = air_switch_compact(f, b, &compact);
  if (kind != AIR_SWITCH_GENERAL) {
    wasm_switch_compact(w, regions, kind, &compact, dft, sel, k, nb, dispatch, pc);
    return;
  }
  AirSwitchPlan p = air_switch_plan(f, b);
  if (!p.span || dispatch) {
    wasm_switch_tree(w, regions, c, sw->count, dft, sel, k, nb, 0, dispatch, pc);
    return;
  }
  if (p.guarded) {
    local(w, 0x20, sel);
    if (p.first) { iconst(w, 0x42, 0 - p.first); put(w, 0x7c); }
    iconst(w, 0x42, p.span);
    put(w, 0x5a); /* i64.ge_u, before narrowing */
    local(w, 0x0d, branch_depth(regions, k, dft));
  }
  local(w, 0x20, sel);
  if (p.first) { iconst(w, 0x42, 0 - p.first); put(w, 0x7c); }
  put(w, 0xa7); /* i32.wrap_i64 */
  local(w, 0x0e, p.span);
  for (unsigned i = 0, j = 0; i < p.span; i++) {
    unsigned dst = air_switch_table_target(c, sw->count, &j, p.first + i, dft);
    uleb(w, branch_depth(regions, k, dst));
  }
  uleb(w, branch_depth(regions, k, dft));
}

static int backedge(const AirFunction *f,unsigned k) {
  const AirBlock *b=&f->block[k];
  if (b->exit==AIR_JMP || b->exit==AIR_JNZ) return b->target<=k;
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
    if ((b->exit==AIR_JMP || b->exit==AIR_JNZ) && b->target<=k) {
      if (k+1>p[b->target].end) p[b->target].end=k+1;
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
    if ((b->exit==AIR_JMP || b->exit==AIR_JNZ) && b->target>k) {
      unsigned landing=p[b->target].parent;
      if (landing!=root && k<landing) goto fallback; /* side entry */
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
  if (wt(v->type) != W_I64) return 0;
  if (v->op == AIR_ZERO) {
    if (a != W_I64) return 0;
  } else {
    unsigned bty = wt(f->v[v->b].type);
    if (a != bty || (v->op == AIR_ICMP) != (a == W_I64)) return 0;
  }
  /* b->result marks alloc->last[cid] = b->end + 1 (not b->end). Ensure cid
   * has no other live users in [cid + 1, b->end) and no AIR_WASM_TRY between
   * cid and the block terminator. */
  if (alloc->last[cid] != b->end + 1) return 0;
  for (unsigned j = cid + 1; j < b->end; j++) {
    if (!alloc->last[j]) continue;
    const AirValue *u = &f->v[j];
    if (u->op == AIR_WASM_TRY) return 0;
    int n = air_arity(u->op);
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

static void wasm_cmp_condition(Wasm *w, const AirFunction *f, const unsigned *ssa_loc, unsigned cid) {
  const AirValue *v = &f->v[cid];
  if (v->op == AIR_ZERO) {
    wasm_get(w, f, ssa_loc, v->a);
    put(w, 0x50); /* i64.eqz -> i32 (1 iff v->a == 0) */
    return;
  }
  static const uint8_t ic[] = {0x51,0x52,0x53,0x57,0x55,0x59,0x54,0x58,0x56,0x5a};
  static const uint8_t fc[] = {0,1,2,4,3,5};
  unsigned a = wt(f->v[v->a].type);
  wasm_get(w, f, ssa_loc, v->a);
  wasm_get(w, f, ssa_loc, v->b);
  put(w, a == W_I64 ? ic[v->aux] : (a == W_F32 ? 0x5b : 0x61) + fc[v->aux]);
}
/* Feed an i32 directly to br_if/select, bypassing SSA locals for both
 * the masked value and its boolean. Low masks can also avoid i64.eqz. */
static void wasm_masked_condition(Wasm *w, const AirFunction *f, const unsigned *ssa_loc, AirMaskedBranch p) {
  int low = p.width <= 32 || (p.literal && p.mask <= UINT32_MAX);
  wasm_get(w, f, ssa_loc, p.a);
  if (low) put(w,0xa7); /* i32.wrap_i64 */
  if (p.literal) {
    iconst(w,low ? 0x41 : 0x42,
           low ? (uint64_t)(int64_t)(int32_t)p.mask : p.mask);
  } else {
    wasm_get(w, f, ssa_loc, p.b);
    if (low) put(w,0xa7);
  }
  put(w,low ? 0x71 : 0x83); /* and */
  if (low) {
    if (p.equal) put(w,0x45); /* i32.eqz */
  } else {
    put(w,0x50); /* i64.eqz */
    if (!p.equal) put(w,0x45);
  }
}


static int compile_wasm(int memory64, int aux, AirFunction *f, AirMachineCode *out,
                        AirRelocs *relocs, AirCompileError *error,const AirWasmJitOptions *poll, int bundle) {
  ResolvedWasmProfile prof=resolve_wasm_profile(poll);
  if ((!poll && f->is_vararg) || (!aux && f->ncalls) || f->nasms || f->npins || f->bc_fail_fn)
    return air_compile_fail(error,"wasm does not support native ABI, calls, raw code or host bounds callbacks",0);
  if ((aux && prof.fixed_word_argc>1000u) ||
      f->argc>(aux?prof.fixed_word_argc:1000u) ||
      (uint64_t)f->argc+f->nv+f->nvars>=50000 || f->nb>4096 || f->ncalls>4096)
    return air_compile_fail(error,"wasm function exceeds implementation limits",0);
  uint8_t *pt=calloc((size_t)f->argc+1,1);
  if (!pt) return air_compile_fail(error,"cannot allocate wasm signature",0);
  const char *why="unsupported wasm operation or type";
  unsigned line=0, rt=0;
  unsigned scratch_count=0;
  int framed=0, shared=0, has_try=0, needs_tag=0;
  Wasm w={0};
  AirAllocation alloc={0};
  AirRelocs pending={0};
  unsigned *try_depth=NULL;
  WasmRegion *regions=NULL;
  for (unsigned i=0;i<f->nv;i++) {
    const AirValue *v=&f->v[i];
    if (v->op==AIR_UMULHI && !scratch_count) scratch_count=1;
    if (v->op==AIR_BITOP) scratch_count=2;
    if (v->op==AIR_ATOMIC_CAS || v->op==AIR_ATOMIC_RMW ||
        (v->op==AIR_BITOP && (v->aux&1) && (v->aux>>1))) shared=1;
    if (v->op==AIR_FRAME_ADDR) framed=1;
    if (v->op==AIR_WASM_TRY) { has_try=1; needs_tag=1; }
    if (v->op==AIR_WASM_LONGJMP) needs_tag=1;
    if (v->op==AIR_CALL) {
      const AirCall *c=&f->calls[v->aux];
      unsigned t=wt(v->type);
      if (c->is_short || (!poll && (c->is_vararg || c->has_vargc_val || c->vargc_imm)) ||
          c->nargs>prof.fixed_word_argc || ((t!=W_I64)!=!!c->ret_f64)) {
        why="unsupported wasm table call signature"; line=(unsigned)v->line; goto fail;
      }
    }
    if (v->op!=AIR_ARG) continue;
    unsigned t=wt(v->type);
    if ((pt[v->imm] && pt[v->imm]!=t) || ((t!=W_I64)!=!!f->param_f64[v->imm])) {
      why="inconsistent wasm argument type"; line=(unsigned)v->line; goto fail;
    }
    pt[v->imm]=(uint8_t)t;
  }
  if (needs_tag && !poll) {
    why="HolyC exceptions require the Wasm runtime profile"; goto fail;
  }
  if (has_try && !framed) {
    framed=1;
    if (f->frame_size<16) f->frame_size=16;
  }
  if (framed) {
    if (!aux || (!poll && f->ncalls) || f->frame_size<=0 || f->frame_size>1024*1024 ||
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
      int n=air_arity(v->op);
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
        why="wasm leaf frame address escapes"; line=(unsigned)b->line; goto fail;
      }
    }
  }
  for (unsigned i=0;i<f->argc;i++) if (!pt[i]) {
    if (f->param_f64[i]) { why="unused floating wasm argument lacks a type"; goto fail; }
    pt[i]=W_I64;
  }
  for (unsigned k=0;k<f->nb;k++) if (f->block[k].exit==AIR_RET) {
    const AirBlock *b=&f->block[k];
    unsigned t=wt(f->v[b->result].type);
    if ((rt && rt!=t) || ((t!=W_I64)!=!!f->ret_f64)) {
      why="inconsistent wasm return type"; line=(unsigned)b->line; goto fail;
    }
    rt=t;
  }
  if (!rt) rt=f->ret_f64 ? W_F64 : W_I64;
  if (!air_optimize_target(f,&alloc,0)) { why="wasm shared optimization failed"; goto fail; }
  /* Recompute liveness-dependent backend requirements after DCE/folding so
   * dead AIR_FRAME_ADDR / atomics / scratch ops do not emit frame checks. */
  unsigned live_scratch=0;
  int live_framed=has_try, live_shared=0;
  for (unsigned i=0;i<f->nv;i++) if (alloc.last[i]) {
    const AirValue *v=&f->v[i];
    if (v->op==AIR_UMULHI && !live_scratch) live_scratch=1;
    if (v->op==AIR_BITOP) live_scratch=2;
    if (v->op==AIR_ATOMIC_CAS || v->op==AIR_ATOMIC_RMW ||
        (v->op==AIR_BITOP && (v->aux&1) && (v->aux>>1))) live_shared=1;
    if (v->op==AIR_FRAME_ADDR) live_framed=1;
  }
  scratch_count=live_scratch;
  shared=live_shared;
  framed=live_framed;

  /* Promote unescaped 8-byte private scalar frame slots (-8, -16, ...) to
   * typed Wasm locals instead of linear memory. In AOT bundles or pure
   * non-polling leaf functions this also eliminates __aiwn_frame_cell(). */
  AirScalarFrameSlot fslots[64];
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
    air_fold_frame_addresses(f, &alloc);
    unsigned cnt=air_collect_scalar_frame_slots(f,&alloc,fslots,64,0);
    if (cnt>0) {
      int ok_all=1;
      for (unsigned s=0;s<cnt;s++) frame_fp[s]=1;
      for (unsigned i=0;i<f->nv && ok_all;i++) if (alloc.last[i]) {
        const AirValue *v=&f->v[i];
        if ((v->op==AIR_LOAD || v->op==AIR_STORE) && f->v[v->a].op==AIR_FRAME_ADDR) {
          if (v->type==AIR_F32 || (v->op==AIR_STORE && f->v[v->b].type==AIR_F32)) {
            ok_all=0; break;
          }
          int fs=find_frame_slot(fslots,cnt,(int64_t)f->v[v->a].imm);
          if (fs<0) { ok_all=0; break; }
          int fp=(v->op==AIR_LOAD) ? (v->type==AIR_F64) : (f->v[v->b].type==AIR_F64);
          frame_fp[fs] &= (uint8_t)fp;
        }
      }
      if (ok_all) {
        nfslots=cnt;
        if (bundle || (!f->ncalls && !polling)) framed=0;
      }
    }
  }
  if (aux && relocs) {
    unsigned count=0;
    for (unsigned i=0;i<f->nv;i++) count+=(alloc.last[i] && f->v[i].op==AIR_DATA_ADDR);
    if (count && !(pending.items=calloc(count,sizeof *pending.items))) {
      why="cannot allocate wasm relocations"; goto fail;
    }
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
  if (dispatch && !has_try && (regions=structured_loops(f))) dispatch=0;
  const int jit_calls=poll && f->ncalls;
  const int host_calls=jit_calls && poll->guest_base;
  const int suspending=polling || host_calls;
  const int host_sig=suspending || jit_calls;
  unsigned import_fns=(unsigned)framed;
  WasmCalls calls={.opt=poll,.prof=prof,.jit=UINT_MAX,.host=UINT_MAX,.suspend=UINT_MAX};
  if (suspending) calls.suspend=import_fns++;
  if (jit_calls) calls.jit=import_fns++;
  if (host_calls) calls.host=import_fns++;
  if (bundle) calls=(WasmCalls){.opt=poll,.prof=prof,.jit=4,.host=0,.suspend=UINT_MAX,.indirect_type=1};
  unsigned nargs=aux?prof.fixed_word_argc:f->argc;
  unsigned tag_type=2+(unsigned)framed+(unsigned)host_sig;
  unsigned catch_type=bundle?4:tag_type+1;
  size_t mark=0, body=0;
  if (!bundle) {
    const uint8_t header[]={0,0x61,0x73,0x6d,1,0,0,0};
    for (unsigned i=0;i<sizeof header;i++) put(&w,header[i]);
    mark=section(&w,1);
    put(&w,aux?tag_type+(unsigned)needs_tag+(unsigned)has_try:1); put(&w,0x60);
    uleb(&w,nargs);
    for (unsigned i=0;i<nargs;i++) put(&w,aux?W_I64:pt[i]);
    put(&w,1); put(&w,aux?W_I64:rt);
    if (aux) { put(&w,0x60); put(&w,0); put(&w,0); }
    if (framed) { put(&w,0x60); put(&w,0); put(&w,1); put(&w,W_I64); }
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
    mark=section(&w,3); put(&w,aux?2:1); put(&w,0);
    if (aux) put(&w,1);
    size_finish(&w,mark);
    if (!aux) {
      mark=section(&w,5); put(&w,1);
      put(&w,(memory64?4:0)|(shared?3:0)); put(&w,1);
      if (shared) uleb(&w,memory64?131072:65536);
      size_finish(&w,mark);
    }
    mark=section(&w,7); put(&w,aux?1:2);
    name(&w,"run"); put(&w,0); put(&w,import_fns);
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
  unsigned *ssa_loc=f->nv ? malloc(f->nv*sizeof *ssa_loc) : NULL;
  if (f->nv && !ssa_loc) { why="cannot allocate wasm local map"; goto fail; }
  unsigned max_i64=0, max_f32=0, max_f64=0;
  unsigned *end_i64=NULL, *end_f32=NULL, *end_f64=NULL, *loc_last=NULL;
  if (f->nv) {
    end_i64=malloc(f->nv*sizeof *end_i64);
    end_f32=malloc(f->nv*sizeof *end_f32);
    end_f64=malloc(f->nv*sizeof *end_f64);
    loc_last=malloc(f->nv*sizeof *loc_last);
    if (!end_i64 || !end_f32 || !end_f64 || !loc_last) {
      free(end_i64); free(end_f32); free(end_f64); free(loc_last); free(ssa_loc);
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
            !(nfslots && f->v[v->a].op==AIR_FRAME_ADDR)) {
          unsigned mem_base=0;
          uint32_t mem_off=0;
          if (wasm_match_mem_offset(f,b->start,v->a,&mem_base,&mem_off)) {
            if (loc_last[mem_base]<i+1) loc_last[mem_base]=i+1;
            if (!(v->op==AIR_STORE && v->b==v->a) &&
                alloc.last[v->a]==i+1 &&
                wasm_value_only_used_by(f,&alloc,b,v->a,i))
              loc_last[v->a]=0;
          }
        }
      }
    }
    for (unsigned k=0;k<f->nb;k++) {
      const AirBlock *b=&f->block[k];
      unsigned cur_i64=0, cur_f32=0, cur_f64=0;
      for (unsigned i=b->start;i<b->end;i++) {
        ssa_loc[i]=UINT_MAX;
        if (!loc_last[i]) continue;
        AirOp op=f->v[i].op;
        if (op==AIR_NOP) continue;
        if (op==AIR_IMM && !(b->exit==AIR_SWITCH && b->result==i)) continue;
        if (nfslots && op==AIR_FRAME_ADDR) continue;
        unsigned ty=wt(f->v[i].type);
        unsigned *pool=(ty==W_F32) ? end_f32 : (ty==W_F64) ? end_f64 : end_i64;
        unsigned *cur=(ty==W_F32) ? &cur_f32 : (ty==W_F64) ? &cur_f64 : &cur_i64;
        unsigned *mx=(ty==W_F32) ? &max_f32 : (ty==W_F64) ? &max_f64 : &max_i64;
        unsigned slot=0;
        while (slot<*cur && pool[slot]>i) slot++;
        if (slot==*cur) (*cur)++;
        if (*cur>*mx) *mx=*cur;
        pool[slot]=loc_last[i];
        ssa_loc[i]=slot;
      }
    }
    free(end_i64); free(end_f32); free(end_f64); free(loc_last);
  }
  unsigned frame_base=nargs+f->nvars;
  unsigned i64_base=frame_base+nfslots;
  unsigned f32_base=i64_base+max_i64;
  unsigned f64_base=f32_base+max_f32;
  for (unsigned i=0;i<f->nv;i++) {
    if (ssa_loc[i]==UINT_MAX) continue;
    unsigned ty=wt(f->v[i].type);
    ssa_loc[i]+=(ty==W_F32)?f32_base:(ty==W_F64)?f64_base:i64_base;
  }
  unsigned pc=f64_base+max_f64;
  unsigned poll_ctr=pc+(unsigned)dispatch;
  unsigned scratch=poll_ctr+(unsigned)polling;
  unsigned top=framed?scratch+scratch_count:UINT_MAX;
  unsigned cell=framed && poll ? top+1 : UINT_MAX;
  unsigned cookie=has_try?cell+1:UINT_MAX, resume=cookie+1, exn=resume+1;
  emit_locals(&w,f,nfslots,frame_fp,max_i64,max_f32,max_f64,
              dispatch,polling,scratch_count,framed,cell!=UINT_MAX,has_try);
  if (framed) leaf_frame(&w,top,(unsigned)f->frame_size,cell,poll!=NULL,bundle?3:0);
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
  unsigned emitted_tries=0;
  for (unsigned k=0;k<f->nb;k++) {
    const AirBlock *b=&f->block[k];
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
          (use_cmp_branch && i==b->result)) continue;
      if (f->v[i].op==AIR_ADD) {
        unsigned mem_base;
        uint32_t mem_off;
        /* Skip emitting base+imm ADD when its sole user in block b is a folded
         * AIR_LOAD/AIR_STORE memarg.offset (saves add + local in both JIT and AOT). */
        if (alloc.last[i]>i+1 && alloc.last[i]<=b->end) {
          unsigned user=alloc.last[i]-1;
          const AirValue *uv=&f->v[user];
          if ((uv->op==AIR_LOAD || uv->op==AIR_STORE) && uv->a==i &&
              !(uv->op==AIR_STORE && uv->b==i) &&
              wasm_match_mem_offset(f,b->start,i,&mem_base,&mem_off) &&
              wasm_value_only_used_by(f,&alloc,b,i,user))
            continue;
        }
      }
      int is_try=f->v[i].op==AIR_WASM_TRY;
      unsigned target=is_try?f->nb+emitted_tries:UINT_MAX;
      if (!emit_value(&w,f,b->start,i,ssa_loc,frame_base,fslots,nfslots,frame_fp,
                      pt,memory64,aux,scratch,top,cell,&calls,bundle,target,&pending)) {
        line=(unsigned)f->v[i].line; free(ssa_loc); goto fail;
      }
      if (is_try) {
        put(&w,0x0b); /* expose the resume point after setjmp */
        emitted_tries++;
      }
    }
    /* Only the straight-line preheader executes the vector prefix. Alternate
     * entries, the original scalar backedge and tails bypass it. */
    if (memory64 && !aux && !shared && !poll && (f->target_features&AIR_FEATURE_SIMD128) &&
        k+1<f->nb && (b->exit==AIR_NEXT || (b->exit==AIR_JMP && b->target==k+1)))
      wasm_try_vector_fill(&w,f,&alloc,k+1,nargs);
    if (polling && backedge(f,k))
      poll_backedge(&w,poll,calls.suspend,top,cell,(unsigned)f->frame_size,prof.fixed_word_argc,poll_ctr);
    switch (b->exit) {
    case AIR_RET:
      wasm_get(&w,f,ssa_loc,b->result);
      if (aux) into_word(&w,rt);
      put(&w,0x0f); break;
    case AIR_TRAP: put(&w,0); break;
    case AIR_SWITCH:
      wasm_emit_switch(&w, f, regions, b, k+emitted_tries, cases, ssa_loc[b->result], dispatch, pc);
      break;
    case AIR_JNZ:
      if (wt(f->v[b->result].type)!=W_I64) { line=(unsigned)b->line; free(ssa_loc); goto fail; }
      if (!dispatch || (!has_try && b->target>k)) {
        if (b->target!=k+1) {
          if (use_mask_branch) wasm_masked_condition(&w,f,ssa_loc,mask_branch);
          else if (use_cmp_branch) wasm_cmp_condition(&w,f,ssa_loc,b->result);
          else {
            wasm_get(&w,f,ssa_loc,b->result);
            put(&w,0x50); put(&w,0x45); /* i64 nonzero -> i32 */
          }
          local(&w,0x0d,branch_depth(regions,k,b->target));
        }
        break;
      }
      if (use_mask_branch) {
        iconst(&w,0x41,b->target); iconst(&w,0x41,k+1);
        wasm_masked_condition(&w,f,ssa_loc,mask_branch);
      } else if (use_cmp_branch) {
        iconst(&w,0x41,b->target); iconst(&w,0x41,k+1);
        wasm_cmp_condition(&w,f,ssa_loc,b->result);
      } else {
        iconst(&w,0x41,k+1); iconst(&w,0x41,b->target);
        wasm_get(&w,f,ssa_loc,b->result); put(&w,0x50);
      }
      put(&w,0x1b);
      local(&w,0x21,pc); local(&w,0x0c,cases-k-emitted_tries); break;
    case AIR_NEXT: case AIR_JMP:
      if (!dispatch || (!has_try && (b->exit==AIR_NEXT || b->target>k))) {
        if (b->exit==AIR_JMP && b->target!=k+1) {
          local(&w,0x0c,branch_depth(regions,k,b->target));
        }
        break;
      }
      iconst(&w,0x41,b->exit==AIR_NEXT ? k+1 : b->target);
      local(&w,0x21,pc); local(&w,0x0c,cases-k-emitted_tries); break;
    default: why="unsupported wasm branch"; line=(unsigned)b->line; free(ssa_loc); goto fail;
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
  put(&w,0x0b);
  if (!bundle) {
    size_finish(&w,body);
    if (aux) aux_start(&w);
    size_finish(&w,mark);
  }
  if (w.failed) { why="wasm module exceeds output capacity"; free(ssa_loc); goto fail; }
  free(ssa_loc); free(pt); free(try_depth); free(regions); air_release_allocation(&alloc);
  *out=(AirMachineCode){w.p,w.len};
  if (relocs) *relocs=pending;
  return 1;
fail:
  free(w.p); free(pt); free(try_depth); free(regions); free(pending.items); air_release_allocation(&alloc);
  return air_compile_fail(error,why,line);
}


int air_compile_wasm(int memory64,int aux,AirFunction *f,AirMachineCode *out,
                     AirRelocs *relocs,AirCompileError *error) {
  return compile_wasm(memory64,aux,f,out,relocs,error,NULL,0);
}

int air_compile_wasm_jit_runtime(AirFunction *f,AirMachineCode *out,AirRelocs *relocs,
                                 AirCompileError *error,const AirWasmJitOptions *poll) {
  if (!f || !out || out->bytes || out->size || (relocs && (relocs->items || relocs->count)) ||
      (!f->skip_verify && !air_valid(f)))
    return air_compile_fail(error,"invalid Wasm JIT compile inputs",0);
  if (!poll) return air_compile_fail(error,"missing Wasm JIT options",0);
  return compile_wasm(1,1,f,out,relocs,error,poll,0);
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
      (!f->skip_verify && !air_valid(f)))
    return air_compile_fail(error,"invalid Wasm bundle body inputs",0);
  const AirWasmJitOptions opt={.guest_base=guest_base,.profile=profile};
  return compile_wasm(1,1,f,out,relocs,error,&opt,1);
}

int air_compile_wasm_bundle_body(AirFunction *f,AirMachineCode *out,
                                 AirRelocs *relocs,AirCompileError *error) {
  return air_compile_wasm_bundle_body_ex(f,out,relocs,error,NULL,UINT64_C(1048576));
}
