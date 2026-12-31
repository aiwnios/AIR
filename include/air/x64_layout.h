/* x86-64 ABI lowering (SysV + Win64), register allocation, stack layout,
 * instruction selection, and branch/relocation fixups.
 * Separated cleanly from the raw byte encoder in emitters/x86_64.h. */
#pragma once
#include "emitters/x86_64.h"
#include "x64_abi_profile.h"
#include "x64_reduce.h"
#if defined(AIR_USE_GENERATED_REWRITE_RULES) && AIR_USE_GENERATED_REWRITE_RULES
#  include <air/rules/rewrite_x64_div_roles.h>
#  include <air/rules/rewrite_target.h>
#else
#  include "bootstrap/rewrite_x64_div_roles.h"
#  include "bootstrap/rewrite_target.h"
#endif
#include <assert.h>
#include <stdio.h>
#include "abi_profile.h"
#include <limits.h>
#include <stdbool.h>
#include "x64_icache_layout.h"

/* AND with a byte/half/word mask is a zero extension. */
#ifndef AIR_COMBINE_AND_ZEXT
#define AIR_COMBINE_AND_ZEXT 1
#endif

/* Cost and availability hooks stay in this backend. The generated target
 * rules decide only the semantic form; these functions decide whether the
 * form is profitable and encodable for the actual registers. */
static inline int x64_lea_available(void) { return 1; }
static inline int x64_cost_lea_displacement(unsigned dst, unsigned lhs) {
  return dst != lhs;
}
static inline int x64_cost_lea_sum(unsigned dst, unsigned lhs, unsigned rhs) {
  /* SIB cannot encode rsp as the index; base rsp and index r12 are valid. */
  return dst != lhs && dst != rhs && rhs != 4u;
}

#ifndef AIR_X64_WIN64
#  if defined(_WIN32) || defined(_WIN64)
#    define AIR_X64_WIN64 1
#  else
#    define AIR_X64_WIN64 0
#  endif
#endif

#ifndef AIR_X64_TLS_FS_SEGMENT
#  if defined(__OpenBSD__) || defined(__NetBSD__) || defined(__HAIKU__)
#    define AIR_X64_TLS_FS_SEGMENT 1
#  else
#    define AIR_X64_TLS_FS_SEGMENT 0
#  endif
#endif

/* A fixup's site points at the four-byte displacement. Its target is an
 * emitted block boundary checked by the layout pass before calling here. */
/*@ requires \valid(s);
    requires s->cap <= AIR_MAX_BYTES;
    requires \valid(s->bytes + (0 .. s->cap - 1));
    assigns s->bytes[site .. site+3];
    ensures \result != 0 ==> 1 <= site && site+4 <= s->len <= s->cap &&
                              target < s->len;
    ensures \result != 0 ==>
      (s->bytes[site] + 256*s->bytes[site+1] + 65536*s->bytes[site+2] +
       16777216*s->bytes[site+3]) == (target - site - 4 + 4294967296) % 4294967296;
*/
static int x64_fixup(X64Stream *s, unsigned site, unsigned target) {
  if (s->failed || s->len > s->cap || s->cap > AIR_MAX_BYTES || !site ||
      site > s->len || s->len - site < 4 || target >= s->len)
    return 0;
  if (s->bytes[site - 1] != 0xe9 &&
      !(site >= 2 && s->bytes[site - 2] == 0x0f &&
        s->bytes[site - 1] >= 0x80 && s->bytes[site - 1] <= 0x8f))
    return 0;
  uint32_t disp = target - (site + 4);
  /*@ assert disp == (target - site - 4 + 4294967296) % 4294967296; */
  uint32_t b0 = disp % 256u;
  uint32_t q1 = disp / 256u;
  uint32_t b1 = q1 % 256u;
  uint32_t q2 = q1 / 256u;
  uint32_t b2 = q2 % 256u;
  uint32_t b3 = q2 / 256u;
  /*@ assert b0 + 256 * q1 == disp; */
  /*@ assert b1 + 256 * q2 == q1; */
  /*@ assert b2 + 256 * b3 == q2; */
  /*@ assert b0 < 256 && b1 < 256 && b2 < 256 && b3 < 256; */
  s->bytes[site] = (uint8_t)b0;
  s->bytes[site + 1] = (uint8_t)b1;
  s->bytes[site + 2] = (uint8_t)b2;
  s->bytes[site + 3] = (uint8_t)b3;
  return 1;
}

/* Patch a 32-bit signed displacement (used for RIP-relative LEA/CALL/LADDR). */
/*@ requires \valid(s);
    requires s->cap <= AIR_MAX_BYTES;
    requires \valid(s->bytes + (0 .. s->cap - 1));
    assigns s->bytes[site .. site+3];
    ensures \result != 0 ==> site + 4 <= s->len <= s->cap;
    ensures \result != 0 ==>
      (s->bytes[site] + 256*s->bytes[site+1] + 65536*s->bytes[site+2] +
       16777216*s->bytes[site+3]) == (disp + 4294967296) % 4294967296;
*/
static int x64_patch_rel32(X64Stream *s, unsigned site, int32_t disp) {
  if (s->failed || s->len > s->cap || s->cap > AIR_MAX_BYTES ||
      site > s->len || s->len - site < 4)
    return 0;
  uint32_t u = (uint32_t)disp;
  /*@ assert u == (disp + 4294967296) % 4294967296; */
  uint32_t b0 = u % 256u;
  uint32_t q1 = u / 256u;
  uint32_t b1 = q1 % 256u;
  uint32_t q2 = q1 / 256u;
  uint32_t b2 = q2 % 256u;
  uint32_t b3 = q2 / 256u;
  /*@ assert b0 + 256 * q1 == u; */
  /*@ assert b1 + 256 * q2 == q1; */
  /*@ assert b2 + 256 * b3 == q2; */
  /*@ assert b0 < 256 && b1 < 256 && b2 < 256 && b3 < 256; */
  s->bytes[site] = (uint8_t)b0;
  s->bytes[site + 1] = (uint8_t)b1;
  s->bytes[site + 2] = (uint8_t)b2;
  s->bytes[site + 3] = (uint8_t)b3;
  return 1;
}

enum { X64_REF_TLSGD=5, X64_REF_TPOFF32=6, X64_REF_GOTTPOFF=7, X64_REF_REX_GOTPCRELX=8 };

typedef struct {
  unsigned site;
  int data_idx;
  int64_t extra;
  int is_short; /* 0 data, 1 short addr, 2 short call, 3/4 absolute, 5 TLSGD. */
} X64BlobRef;

typedef struct {
  unsigned site;
  unsigned target_block;
} X64LabelRef;

typedef struct {
  unsigned *value;
  unsigned *end;
  unsigned *block;
  unsigned vcap, bcap;
  X64BlobRef *blob_refs;
  unsigned nblob_refs, blob_ref_cap;
  X64LabelRef *laddr_refs;
  unsigned nladdr_refs, laddr_ref_cap;
} AirOffsets;

static int x64_record_blob_ref(AirOffsets *off, unsigned site, int data_idx,
                               int64_t extra, int is_short) {
  if (off->nblob_refs == off->blob_ref_cap) {
    unsigned nc = off->blob_ref_cap ? off->blob_ref_cap * 2 : 16;
    X64BlobRef *p = (X64BlobRef *)realloc(off->blob_refs, nc * sizeof *p);
    if (!p) return 0;
    off->blob_refs = p;
    off->blob_ref_cap = nc;
  }
  off->blob_refs[off->nblob_refs].site = site;
  off->blob_refs[off->nblob_refs].data_idx = data_idx;
  off->blob_refs[off->nblob_refs].extra = extra;
  off->blob_refs[off->nblob_refs].is_short = is_short;
  off->nblob_refs++;
  return 1;
}

static int x64_record_laddr(AirOffsets *off, unsigned site, unsigned target_block) {
  if (off->nladdr_refs == off->laddr_ref_cap) {
    unsigned nc = off->laddr_ref_cap ? off->laddr_ref_cap * 2 : 16;
    X64LabelRef *p = (X64LabelRef *)realloc(off->laddr_refs, nc * sizeof *p);
    if (!p) return 0;
    off->laddr_refs = p;
    off->laddr_ref_cap = nc;
  }
  off->laddr_refs[off->nladdr_refs].site = site;
  off->laddr_refs[off->nladdr_refs].target_block = target_block;
  off->nladdr_refs++;
  return 1;
}

/* Both backend translation units still specialize a constant host ABI.
 * Do not turn register selection into an indirect lookup at runtime. */
#if AIR_X64_WIN64
#  define x64_abi air_x64_win64_profile
enum { X64_INLINE_GPR_ARGS=AIR_X64_WIN64_GPR_ARGS };
#else
#  define x64_abi air_x64_sysv_profile
enum { X64_INLINE_GPR_ARGS=AIR_X64_SYSV_GPR_ARGS };
#endif
#define x64_int_args (x64_abi.arg_gprs)
#define x64_xmm_tmp0 (x64_abi.scratch_xmms[0])
#define x64_xmm_tmp1 (x64_abi.scratch_xmms[1])
static const int x64_pn_args[6]={12,13,14,15,7,6};

/* Frame argument offsets are relative to RBP after the conventional push.
 * These are constant built-in policies, not a configurable call path. */
#define x64_stack_slot ((int)x64_abi.stack.slot_bytes)
#define x64_arg_home_bytes ((int)x64_abi.stack.home_bytes)
#define x64_arg_frame_base (2*x64_stack_slot+x64_arg_home_bytes)
#define x64_stack_align ((int)x64_abi.stack.call_alignment)
#define x64_result_gpr (x64_abi.result_gprs[0])
#define x64_result_xmm (x64_abi.result_xmms[0])

/* Per-value clobber record for the precomputed linear scan. The historical
 * summary bits in AirAllocation.reg stay authoritative; these masks name the
 * physical registers behind them so a consumer can ask about one register
 * instead of a whole class. Call-class barriers (calls, bounds checks, raw
 * asm) feed gpr_call/fpr_call, and the implicit RAX/RDX and RCX uses of
 * division and variable shifts feed gpr_fixed. */
typedef struct {
  uint32_t gpr_call, fpr_call, gpr_fixed;
  unsigned call_at;        /* nearest call-class barrier after this value */
  uint8_t stable_home;      /* no conflicting write before the last use */
  uint8_t precise_asm_only; /* every call-class barrier in range is contract asm */
  uint8_t call_barrier;     /* the historical call/raw-asm summary bit */
} X64ClobberRecord;

static inline uint32_t x64_call_clobber_gprs(void) {
  uint32_t mask = 0xffffu & ~(uint32_t)x64_abi.reserved_gprs; /* RSP/RBP */
  for (unsigned i = 0; i < x64_abi.n_saved_gprs; i++)
    mask &= ~(1u << x64_abi.saved_gprs[i]);
  return mask;
}

static inline uint32_t x64_call_clobber_fprs(void) {
  uint32_t mask = (1u << 16) - 1;
  for (unsigned i = 0; i < x64_abi.n_saved_xmms; i++)
    mask &= ~(1u << x64_abi.saved_xmms[i]);
  return mask;
}

/* Registers destroyed by one raw asm block. The checked contract describes
 * GPRs and, when the frontend declared them, XMM clobbers; an unchecked block
 * keeps the legacy call-wide barrier. */
static inline void x64_raw_asm_clobbers(const AirRawAsm *ra,
                                        uint32_t *gpr, uint32_t *fpr) {
  if (ra->contract) {
    /* A value must not occupy a register the asm destroys or reserves for one
     * of its operands. Everything else is free for the allocator. */
    *gpr = (uint32_t)ra->gpr_outputs | ra->gpr_clobbers | ra->gpr_pinned;
    *fpr = (ra->fpr_clobbers & 0xffffu) | ra->fpr_pinned;
  } else {
    *gpr = x64_call_clobber_gprs();
    *fpr = (1u << 16) - 1;
  }
}

/* Whether keeping a value in physical reg across the recorded range is
   unsafe. GPRs count both barrier and fixed-register clobbers; XMMs only the
   vector clobbers, since div/shift never touch an XMM. */
static inline int x64_clobber_blocks_reg(const X64ClobberRecord *rec,
                                         unsigned reg, int fpr) {
  if (!rec) return 0;
  if (fpr) return (rec->fpr_call & (1u << reg)) != 0;
  return ((rec->gpr_call | rec->gpr_fixed) & (1u << reg)) != 0;
}

/* Per-compilation ABI view consumed by x64 lowering. An empty profile stack
 * keeps the compile-time native descriptor byte-for-byte; an explicit
 * AirAbiProfile replaces the argument/result register files, saved sets,
 * stack alignment and shadow space. Fields the x64 emitter still treats as
 * compile-time (scratch XMM choice, Win64 stack probing, red-zone use) are
 * deliberately absent. */
typedef struct {
  unsigned char explicit_profile; /* 1 when a client AirAbiProfile is active */
#if AIR_X64_WIN64
  unsigned char mirror_variadic_fp;
#endif
  unsigned n_int_args;
  int int_args[8];
  unsigned n_fp_args;
  unsigned n_callee_gprs;
  int callee_gprs[AIR_X64_MAX_ABI_GPRS];
  unsigned n_callee_xmms;
  int callee_xmms[AIR_X64_MAX_ABI_XMMS];
  unsigned n_ret_gprs;
  int ret_gprs[2];
  unsigned n_ret_xmms;
  int ret_xmms[2];
  unsigned stack_align;
  unsigned shadow_space;
  unsigned red_zone; /* descriptive: the emitter never allocates in it */
} X64AbiView;

static void x64_abi_view_native(X64AbiView *v) {
  memset(v, 0, sizeof *v);
  for (unsigned i = 0; i < (unsigned)x64_abi.n_arg_gprs; i++)
    v->int_args[v->n_int_args++] = x64_abi.arg_gprs[i];
  for (unsigned i = 0; i < (unsigned)x64_abi.n_saved_gprs; i++)
    v->callee_gprs[v->n_callee_gprs++] = x64_abi.saved_gprs[i];
  v->n_ret_gprs = 1;
  v->ret_gprs[0] = 0;
  v->n_ret_xmms = 1;
  v->ret_xmms[0] = 0;
  v->stack_align = 16;
#if AIR_X64_WIN64
  v->mirror_variadic_fp = 1;
  v->n_fp_args = (unsigned)x64_abi.n_arg_xmms;
  for (unsigned i = 0; i < (unsigned)x64_abi.n_saved_xmms; i++)
    v->callee_xmms[v->n_callee_xmms++] = x64_abi.saved_xmms[i];
  v->shadow_space = 32;
#else
  v->n_fp_args = (unsigned)x64_abi.n_arg_xmms;
  v->ret_gprs[v->n_ret_gprs++] = 2; /* rdx */
  v->ret_xmms[v->n_ret_xmms++] = 1;
  v->red_zone = 128;
#endif
}

/* Map a client profile onto the view. Only x86-64 profiles apply here;
 * anything else keeps the native descriptor. List capacities are the
 * emitter's fixed buffers. */
static int x64_abi_view_from_profile(const AirAbiProfile *p, X64AbiView *v) {
  if (!p || p->arch != AIR_ARCH_X86_64 || !air_abi_profile_shape_valid(p)) return 0;
  memset(v, 0, sizeof *v);
  v->explicit_profile = 1;
#if AIR_X64_WIN64
  v->mirror_variadic_fp = p->variadic_fp_in_gpr;
#endif
  v->n_int_args = p->n_int_arg_regs;
  for (unsigned i = 0; i < p->n_int_arg_regs; i++)
    v->int_args[i] = p->int_arg_regs[i];
  v->n_fp_args = p->n_fp_arg_regs;
  for (uint64_t m = p->callee_saved_gpr_mask; m; m &= m - 1) {
    if (v->n_callee_gprs == AIR_X64_MAX_ABI_GPRS) break;
    v->callee_gprs[v->n_callee_gprs++] = (int)__builtin_ctzll(m);
  }
  for (uint64_t m = p->callee_saved_fp_mask; m; m &= m - 1) {
    if (v->n_callee_xmms == AIR_X64_MAX_ABI_XMMS) break;
    v->callee_xmms[v->n_callee_xmms++] = (int)__builtin_ctzll(m);
  }
  v->n_ret_gprs = p->n_int_ret_regs;
  for (unsigned i = 0; i < p->n_int_ret_regs; i++)
    v->ret_gprs[i] = p->int_ret_regs[i];
  v->n_ret_xmms = p->n_fp_ret_regs;
  for (unsigned i = 0; i < p->n_fp_ret_regs; i++)
    v->ret_xmms[i] = p->fp_ret_regs[i];
  v->stack_align = p->stack_align < 8 ? 8 : p->stack_align;
  v->shadow_space = p->shadow_space_bytes;
  v->red_zone = p->red_zone_size;
  return 1;
}

static int x64_abi_view_same(const X64AbiView *a, const X64AbiView *b) {
#if AIR_X64_WIN64
  if (a->mirror_variadic_fp != b->mirror_variadic_fp) return 0;
#endif
  if (a->n_int_args != b->n_int_args || a->n_fp_args != b->n_fp_args ||
      a->n_callee_gprs != b->n_callee_gprs ||
      a->n_callee_xmms != b->n_callee_xmms ||
      a->n_ret_gprs != b->n_ret_gprs || a->n_ret_xmms != b->n_ret_xmms ||
      a->stack_align != b->stack_align || a->shadow_space != b->shadow_space ||
      a->red_zone != b->red_zone)
    return 0;
  for (unsigned i = 0; i < a->n_int_args; i++)
    if (a->int_args[i] != b->int_args[i]) return 0;
  for (unsigned i = 0; i < a->n_callee_gprs; i++)
    if (a->callee_gprs[i] != b->callee_gprs[i]) return 0;
  for (unsigned i = 0; i < a->n_callee_xmms; i++)
    if (a->callee_xmms[i] != b->callee_xmms[i]) return 0;
  for (unsigned i = 0; i < a->n_ret_gprs; i++)
    if (a->ret_gprs[i] != b->ret_gprs[i]) return 0;
  for (unsigned i = 0; i < a->n_ret_xmms; i++)
    if (a->ret_xmms[i] != b->ret_xmms[i]) return 0;
  return 1;
}

static void x64_abi_view_init(const AirFunction *f, X64AbiView *v) {
  /* Precedence: explicit per-function attachment, the embedder's per-function
   * resolver, the thread-local scope, then the target's native descriptor.
   * A profile that resolves to the native view is treated as native so the
   * default code path (including its scratch heuristics) is untouched. */
  int mapped = 0;
  if (f && f->abi_profile && x64_abi_view_from_profile(f->abi_profile, v)) {
    mapped = 1;
  } else if (f) {
    AirAbiProfile resolved;
    if (air_abi_resolve_function(f, &resolved) &&
        x64_abi_view_from_profile(&resolved, v))
      mapped = 1;
  }
  if (!mapped && air_abi_profile_depth()) {
    const AirAbiProfile *ambient = air_abi_current_profile();
    /* The C driver leaves the translation unit's -mabi preset on the stack.
     * On the SysV backend an MS function body is emitted by the frontend, so
     * the ambient MS preset must not re-shape AIR's incoming SysV placement. */
    if (!(ambient->preset == AIR_ABI_MS && !AIR_X64_WIN64) &&
        x64_abi_view_from_profile(ambient, v))
      mapped = 1;
  }
  if (!mapped) { x64_abi_view_native(v); return; }
  X64AbiView native;
  x64_abi_view_native(&native);
  if (x64_abi_view_same(v, &native)) *v = native;
}

/*@ assigns \nothing;
    ensures \result <= 0xf;
*/
static inline unsigned x64_cc_from_air(AirCc cc) {
  switch (cc) {
  case AIR_CC_EQ:  return 0x4u;
  case AIR_CC_NE:  return 0x5u;
  case AIR_CC_SLT: return 0xcu;
  case AIR_CC_SLE: return 0xeu;
  case AIR_CC_SGT: return 0xfu;
  case AIR_CC_SGE: return 0xdu;
  case AIR_CC_ULT: return 0x2u;
  case AIR_CC_ULE: return 0x6u;
  case AIR_CC_UGT: return 0x7u;
  case AIR_CC_UGE: return 0x3u;
  default: return 0x4u;
  }
}

#include "x64_frame_promotion.h"

/* A consumer-specific effective-address recipe: [base + index*(1<<scale) + disp].
 * X64_ADDR_NONE denotes an absent base (no-base LEA) or index (disp-only).
 * X64_ADDR_FRAME_BASE denotes rbp with displacement relative to L->frame_base_disp.
 * Plans are sorted by (at, slot). Small functions stay inline; large functions grow
 * into addr_plans_heap, freed via x64_layout_free_plans. */
enum {
  X64_ADDR_NONE = UINT_MAX,
  X64_ADDR_FRAME_BASE = UINT_MAX - 1u,
  X64_ADDR_PLAN_INLINE = 64
};
typedef struct {
  unsigned at, base, index;
  uint8_t scale, slot, is_lea, is_multi;
  int32_t disp;
} X64AddrPlan;

#include "x64_ra_transfer.h"
typedef struct X64Layout X64Layout;
typedef struct {unsigned next,id,slot;uint8_t cls,reg,vec_bytes;} X64RaBridge;
typedef struct {
  void *ctx; int (*assign)(void *,const AirFunction *,AirAllocation *,X64Layout *);
  int (*loc_at)(void *,unsigned,unsigned,int,int *,int *);
  int (*var_at)(void *,unsigned,int *,int *);
  uint8_t *skip;
  int (*sole_local_read)(void *, unsigned, unsigned);
  int (*two_local_reads)(void *, unsigned, unsigned, unsigned);
  const unsigned *ids,*var_ids; unsigned *bridge_head,nbridge,cbridge;X64RaBridge *bridge;int trace;
  uint8_t has_fp_gpr;
  /* Flat indexed physical programs; the index is one plus the step offset. */
  unsigned *index,*length,*in_index,*in_length;X64RaCopy *steps;unsigned used,cap;
} X64RaBinding;
static inline int x64ra_bridge_recorded(const X64RaBinding *p,unsigned call,unsigned cls,
                                        unsigned reg,int slot) {
  if(!p||!p->bridge_head||slot<0)return 0;
  for(unsigned k=p->bridge_head[call];k;k=p->bridge[k].next){
    X64RaBridge b=p->bridge[k];
    if(b.cls==cls&&b.reg==reg&&b.slot==(unsigned)slot)return 1;
  }
  return 0;
}
typedef struct {
  X64RaBinding *residency;
  unsigned simd;
} X64Holes;

typedef struct { size_t at; int reg, offset; } X64CfiEvent;
typedef struct { size_t at; unsigned id; } X64DebugEvent;
typedef struct {
  X64CfiEvent *cfi;
  unsigned ncfi, cfi_cap;
  X64DebugEvent *dbg;
  unsigned ndbg, dbg_cap;
  int failed;
} X64MetaBuf;

struct AirPassState;

typedef struct {
  unsigned end;
  int32_t disp;
  uint8_t reg;
} X64RbpCache;

struct X64Layout {
  X64Holes *holes;
  X64MetaBuf *meta;
  struct AirPassState *ps; /* Optional borrowed per-function analysis cache. */
  X64AbiView abi; /* Active ABI: native default or a client profile. */
  uint64_t registered_frame_slots;
  uint8_t frame_regs[X64_FRAME_WORDS];
  uint8_t n_frame_slots; /* 0 = dense [-512,-8]; >0 = sparse frame_slot_offs[] */
  int32_t frame_slot_offs[X64_FRAME_WORDS];
  uint16_t pinned_mask;
  uint16_t temp_saved_mask; /* fallback temps in the callee-saved set */
  int opaque_asm; /* non-label raw assembly still vetoes parallel call setup */
  unsigned tmp0, tmp1, tmp2; /* 3 non-pinned scratch GPRs */
  int saved_gpr_list[AIR_X64_MAX_SAVED_GPRS+4]; /* classic saves four more than native SysV */
  uint16_t classic_pop;
  uint8_t void_return, narrow_store_load, scalar_fp_mem, tmp2_used; /* Resolved at native layout admission. */
  uint8_t pair_return; /* Only frame users are terminal two-word results. */
  int n_saved_gprs;
  int saved_gpr_bytes;
  int saved_xmm_list[AIR_X64_MAX_SAVED_XMMS];
  int n_saved_xmms;
  int saved_xmm_base_disp; /* negative disp from rbp for saved_xmm_list[0] (16B each) */
  int pin_base_disp;   /* negative disp from rbp for pin[0] */
  int var_base_disp;   /* negative disp from rbp for var_slot[0] */
  int fma_lit_disp;  /* private third-operand home for an unallocated literal */
  int spill_base_disp; /* negative disp from rbp for spill[0] */
  int call_tmp_disp;   /* negative disp from rbp for indirect-call fallback when all volatile regs are pinned/busy */
  int va_base_disp;   /* register-save area, zero when inactive */
  unsigned va_gp, va_sse, va_stack; /* consumed named register/stack slots */
  int extra_base_disp; /* negative disp from rbp for extra_frame */
  int frame_base_disp; /* negative disp from rbp for HolyC frame_base */
  unsigned out_align; /* strongest required alignment of the outgoing RSP */
  int out_arg_bytes;   /* outgoing stack arg + Win64 shadow space at [rsp] */
  int frame_sub;       /* total sub rsp, frame_sub after callee-saved pushes */
  unsigned graph_splits; /* opt-in call-boundary spill/reload segments */
  int dynamic_stack;  /* RSP can differ from its static-frame position on return. */
  int leaf_noframe;    /* 1 if no prologue/epilogue frame needed */
  /* Incoming parameter locations */
  int *arg_is_reg;
  int *arg_loc;        /* phys reg (GPR or XMM) if is_reg, else signed disp from rbp */
  unsigned scalar_home_mask; /* entry snapshots: GPR r, or XMM 16+r */
  int scalar_home_base;
  unsigned ymm_arg_mask, zmm_arg_mask;
  int xmm_arg_home[8]; /* full-width SysV XMM argument homes, zero if unused */
  /* Generation-time output used when a spilled value is rematerialized.
     Re-emitting an address constant records a fresh relocation at the use,
     so the emitter needs the same offsets object as ordinary definitions. */
  AirOffsets *remat_off;
  X64RbpCache *rbp_cache;
  unsigned redir_val;
  unsigned redir_reg;
  unsigned remat_values; /* values whose every use recomputes instead of loads */
  X64AddrPlan addr_plans_inline[X64_ADDR_PLAN_INLINE];
  X64AddrPlan *addr_plans;
  X64AddrPlan *addr_plans_heap;
  uint8_t *reload_from; /* physical register + 1 for a redundant VGET */
  unsigned n_addr_plans, addr_plans_cap;
};

static inline void x64_layout_free_plans(X64Layout *L) {
  if (!L) return;
  free(L->reload_from);
  L->reload_from = NULL;
  if (L->addr_plans_heap) {
    free(L->addr_plans_heap);
    L->addr_plans_heap = NULL;
    L->addr_plans = NULL;
    L->n_addr_plans = 0;
    L->addr_plans_cap = 0;
  }
}

/* AIR_ARG names an incoming parameter, not the current contents of its ABI
 * register. Keep the zero-copy entry-argument fast path; protect later
 * reads even across calls, fixed-register ops, and backedges. */
static void x64_plan_scalar_arg_homes(const AirFunction *f, const AirAllocation *a,
                                      X64Layout *l) {
  if (!f->argc || !f->nb) return;
  unsigned direct_end = f->block[0].end;
  int jmpi_cannot_hit_entry = 0;
  if (f->is_aot && !l->opaque_asm && f->nasms &&
      air_closed_elf_labels_after_valid(f, NULL)) {
    jmpi_cannot_hit_entry = 1;
    for (unsigned i = f->block[0].start; i < f->block[0].end; i++)
      if (f->v[i].op == AIR_RAW_ASM) { jmpi_cannot_hit_entry = 0; break; }
    for (unsigned i = 0; jmpi_cannot_hit_entry && i < f->nv; i++)
      if (f->v[i].op == AIR_LADDR && (unsigned)f->v[i].aux == 0u)
        jmpi_cannot_hit_entry = 0;
  }
  for (unsigned k = 0; k < f->nb && direct_end; k++) {
    const AirBlock *b = &f->block[k];
    if ((b->exit == AIR_JMPI && !jmpi_cannot_hit_entry) ||
        air_block_targets_entry(b, k))
      direct_end = 0;
    if (b->exit == AIR_SWITCH) {
      const AirSwitch *sw = &f->switches[b->target];
      if (!sw->default_block) direct_end = 0;
      for (unsigned j = 0; j < sw->count && direct_end; j++)
        if (!f->switch_cases[sw->start+j].block) direct_end = 0;
    }
  }
  for (unsigned i = 0; i < f->nv; i++) {
    if (!a->last[i]) continue;
    const AirValue *v = &f->v[i];
    if (v->op != AIR_ARG) {
      /* Entry prologue parameter-to-frame stores (AIR_FRAME_ADDR + AIR_STORE
       * into a constant frame slot from an arg/imm) emit a direct [rbp+disp]
       * store without clobbering any incoming ABI argument register. */
      int entry_frame_store =
          v->op == AIR_FRAME_ADDR ||
          (v->op == AIR_STORE && v->a < f->nv &&
           f->v[v->a].op == AIR_FRAME_ADDR && v->b < f->nv &&
           (f->v[v->b].op == AIR_ARG || f->v[v->b].op == AIR_IMM));
      if (i < direct_end && v->op != AIR_IMM && v->op != AIR_NOP &&
          v->op != AIR_VSET && !entry_frame_store)
        direct_end = i;
      continue;
    }
    unsigned arg = (unsigned)v->imm;
    if (!l->arg_is_reg[arg] || air_x64_vec_arg_bytes(f->param_f64[arg])) continue;
    unsigned reg = (unsigned)l->arg_loc[arg];
    if (i < direct_end && (f->param_f64[arg] ||
        (reg != l->tmp0 && reg != l->tmp1 && reg != l->tmp2))) continue;
    unsigned bit = reg + (f->param_f64[arg] ? 16u : 0u);
    l->scalar_home_mask |= 1u << bit;
    l->arg_is_reg[arg] = 0;
    l->arg_loc[arg] = ~(int)bit; /* filled with its frame displacement below */
  }
}

static int x64_scalar_home_disp(const X64Layout *l, unsigned bit) {
  return l->scalar_home_base + 8 * __builtin_popcount(l->scalar_home_mask & ((1u << bit)-1));
}

/* Pick three scratch GPRs that no pin reserves. Prefer the caller-saved set;
 * when pins exhaust it, fall back to callee-saved r12..r15 and record them in
 * temp_saved_mask so the prologue/epilogue preserves the ABI value. Returns
 * 0 when fewer than three GPRs remain free. */
static int x64_pick_temps(const AirFunction *f, X64Layout *L) {
  L->pinned_mask = 0;
  L->temp_saved_mask = 0;
  for (int i = 0; i < f->npins; i++)
    if (f->pin_regs[i] >= 0 && f->pin_regs[i] < 16)
      L->pinned_mask |= (uint16_t)(1u << (unsigned)f->pin_regs[i]);
  static const unsigned pref[10] = {0, 11, 10, 1, 2, 9, 8, 6, 7, 3};
  static const unsigned fallback[4] = {12, 13, 14, 15};
  unsigned picked[3] = {0, 0, 0};
  int np = 0;
  unsigned avoid = 0;
  if (L->abi.explicit_profile) {
    /* A client profile may move arguments or results into the incumbent
     * scratch registers. Keep the scratch set disjoint from it; the native
     * default path is untouched. */
    for (unsigned i = 0; i < L->abi.n_int_args; i++)
      avoid |= 1u << (unsigned)L->abi.int_args[i];
    for (unsigned i = 0; i < L->abi.n_ret_gprs; i++)
      avoid |= 1u << (unsigned)L->abi.ret_gprs[i];
    for (int i = 0; i < 10 && np < 3; i++) {
      unsigned r = pref[i];
      if (!(L->pinned_mask & (1u << r)) && !(avoid & (1u << r)))
        picked[np++] = r;
    }
    for (int i = 0; i < 10 && np < 3; i++) {
      unsigned r = pref[i];
      int dup = 0;
      for (int j = 0; j < np; j++) if (picked[j] == r) dup = 1;
      if (!dup && !(L->pinned_mask & (1u << r))) picked[np++] = r;
    }
  } else {
    for (int i = 0; i < 10 && np < 3; i++) {
      if (!(L->pinned_mask & (1u << pref[i])))
        picked[np++] = pref[i];
    }
  }
  for (int i = 0; i < 4 && np < 3; i++) {
    unsigned reg = fallback[i];
    if (L->pinned_mask & (1u << reg)) continue;
    picked[np++] = reg;
    L->temp_saved_mask |= (uint16_t)(1u << reg);
  }
  if (np < 3) return 0;
  L->tmp0 = picked[0];
  L->tmp1 = picked[1];
  L->tmp2 = picked[2];
  return 1;
}

/* Pick a non-pinned volatile GPR outside busy_mask for staging an indirect
   call target, or -1 if every volatile GPR is pinned or holds a call input. */
static inline int x64_pick_call_reg(const X64Layout *L, unsigned busy_mask) {
  static const unsigned cands[9] = {11, 10, 0, 1, 2, 9, 8, 6, 7};
  unsigned forbidden = busy_mask | L->pinned_mask;
  for (unsigned i = 0; i < 9; i++) {
    if (!(forbidden & (1u << cands[i]))) return (int)cands[i];
  }
  return -1;
}

static void x64_frame_address(X64Stream *s, unsigned dst, int64_t disp) {
  if (disp >= INT32_MIN && disp <= INT32_MAX) {
    x64_lea_disp(s, dst, 5 /* rbp */, (int32_t)disp);
  } else {
    x64_imm(s, dst, (uint64_t)disp);
    x64_rr(s, 0x03, dst, 5 /* rbp */);
  }
}

/* Optional caller-owned parameter scratch; no allocation after the
 * largest signature seen so far fits. x64_allocate retains legacy ownership. */
typedef struct {
  int *data;
  unsigned cap;
} X64ArgScratch;

static inline void x64_arg_scratch_dispose(X64ArgScratch *s) {
  free(s->data);
  *s=(X64ArgScratch){0};
}

/* A private SysV return home is redundant when every return block does
 * nothing except assemble the result from scalar homes or literals. Check
 * the final AIR after all optimizations. No address may be used elsewhere,
 * even in a non-return block. Keep the ordinary path for other layouts. */
static int x64_pair_returns(const AirFunction *f) {
  if (AIR_X64_WIN64 || f->frame_size != 16 ||
      !air_function_feature_enabled(f,AIR_OPT_FEATURE_X64_PAIR_RETURN) ||
      f->sysv_ret_abi != (AIR_ABI_INTEGER | (AIR_ABI_INTEGER << 2)) ||
      f->abi_profile || f->param_stack || f->is_vararg || f->ncalls ||
      f->nasms || f->npins || f->has_setjmp || f->x64_gnu_setjmp ||
      f->extra_frame || f->neg_span || f->x64_cfi || f->x64_debug ||
      f->nb > 48 || f->nv > 512 || f->bc_fail_fn) return 0;
  unsigned returns = 0;
  for (unsigned k = 0; k < f->nb; k++) {
    const AirBlock *b = f->block + k;
    unsigned stores = 0;
    for (unsigned i = b->start; i < b->end; i++) {
      const AirValue *v = f->v + i;
      if (b->exit != AIR_RET) {
        if (v->op == AIR_FRAME_ADDR) return 0;
        continue;
      }
      switch (v->op) {
      case AIR_NOP: case AIR_FRAME_ADDR: case AIR_IMM: case AIR_VGET: break;
      case AIR_STORE: {
        const AirValue *x = f->v + v->b, *addr = f->v + v->a;
        if (stores >= 2 || v->aux != 8 || v->imm ||
            addr->op != AIR_FRAME_ADDR || addr->imm != (uint64_t)-16 + 8*stores ||
            (!stores && b->result != v->a) || x->type != AIR_U64 ||
            (x->op != AIR_VGET && (x->op != AIR_IMM || x->symbol_kind))) return 0;
        stores++;
        break;
      }
      default: return 0;
      }
    }
    if (b->exit == AIR_RET) {
      if (stores != 2) return 0;
      returns++;
    }
  }
  return returns != 0;
}

/* Keep the scope narrow: compiler-owned integer slots in a short pure
 * leaf. Registers reserved here are unavailable to every block's SSA
 * allocator and to fixed-register instructions in this function. */
static int x64_leaf_var_homes(const AirFunction *f, const AirAllocation *a,
                             const X64Layout *l, unsigned incoming,
                             int eff_frame_size,
                             int *homes, unsigned *used_out, unsigned *reserved_out) {
  int small_switch = air_small_switch_leaf(f);
  int loop = 0;
  if (!small_switch) {
    const int small = f->nb <= AIR_COPY_BLOCKS && f->nv <= AIR_COPY_VALUES;
    /* In bounded SysV leaves (including switches, single-return diamonds, and
       small loops), keep eligible slots in caller-owned registers so call-free
       leaves stay frameless without callee-save traffic. */
    const int sysv_leaf = !AIR_X64_WIN64 && !f->has_setjmp && !f->x64_gnu_setjmp &&
                          f->nb <= 48 && f->nv <= 512;
    if ((!small && !sysv_leaf) || f->nvars > AIR_COPY_SLOTS ||
        f->ncalls || f->nasms || f->npins || f->bc_fail_fn || f->is_vararg ||
        (!sysv_leaf && f->nswitches))
      return 0;
    unsigned returns = 0;
    for (unsigned k = 0; k < f->nb; k++) {
      const AirBlock *b = &f->block[k];
      loop |= air_block_has_backedge(b, k);
      returns += b->exit == AIR_RET;
    }
    if (!sysv_leaf && loop && !small) return 0;
    if ((f->x64_opt_flags & AIR_X64_OPT_GLOBAL_REGALLOC) && !loop &&
        !f->nswitches && returns < 2 && f->nb >= 4 && f->nb <= 16) {
      int has_mem = 0;
      for (unsigned i = 0; i < f->nv; i++) {
        AirOp op = f->v[i].op;
        if (op == AIR_LOAD || op == AIR_STORE || op == AIR_DATA_ADDR || op == AIR_SHORT_ADDR) {
          has_mem = 1; break;
        }
      }
      if (!has_mem) return 0;
    }
  }
  const unsigned max_leaf_argc = !AIR_X64_WIN64 ? 6u : 4u;
  if (!f->nvars || f->ret_f64 || f->argc > max_leaf_argc ||
      eff_frame_size || f->extra_frame || f->neg_span) return 0;
  for (unsigned k = 0; k < f->nb; k++) {
    const AirBlock *b = &f->block[k];
    if (b->exit == AIR_JMPI || air_block_targets_entry(b, k))
      return 0; /* Incoming registers must not be reread on an entry backedge. */
    if (b->exit == AIR_SWITCH) {
      const AirSwitch *sw = &f->switches[b->target];
      if (!sw->default_block || sw->count > 64) return 0;
      for (unsigned j = 0; j < sw->count; j++)
        if (!f->switch_cases[sw->start + j].block) return 0;
    }
  }
  int first_set[AIR_COPY_SLOTS];
  uint8_t seen_get0[AIR_COPY_SLOTS] = {0}, set_count0[AIR_COPY_SLOTS] = {0};
  unsigned arg_last_def[6] = {0}, arg_last_use[6] = {0};
  for (unsigned k = 0; k < f->nvars; k++) first_set[k] = homes[k] = -1;
  unsigned used = 0, fixed = 0;
  for (unsigned i = 0; i < f->nv; i++) {
    if (!a->last[i]) continue;
    const AirValue *v = &f->v[i];
    if (air_is_xmm_type(v->type)) return 0;
    switch (v->op) {
    case AIR_ARG:
      if (i >= f->block[0].end || !l->arg_is_reg[v->imm] || f->param_f64[v->imm])
        return 0;
      if (v->imm < 6) {
        arg_last_def[v->imm] = i;
        if (a->last[i] > arg_last_use[v->imm]) arg_last_use[v->imm] = a->last[i];
      }
      break;
    case AIR_FRAME_ADDR:
      if (!l->pair_return) return 0;
      break;
    case AIR_VGET:
      used |= 1u << v->imm;
      if (i < f->block[0].end && v->imm < AIR_COPY_SLOTS) seen_get0[v->imm] = 1;
      break;
    case AIR_VSET:
      used |= 1u << v->imm;
      if (i < f->block[0].end && v->imm < AIR_COPY_SLOTS) {
        if (first_set[v->imm] == -1 && !seen_get0[v->imm]) first_set[v->imm] = (int)i;
        if (set_count0[v->imm] < 255) set_count0[v->imm]++;
      }
      break;
    case AIR_SHL: case AIR_SHR: case AIR_SAR:
      if (f->v[v->b].op != AIR_IMM) fixed |= 1u << 1; /* CL */
      break;
    case AIR_UMULHI: case AIR_SDIV: case AIR_UDIV: case AIR_SMOD: case AIR_UMOD:
      /* The sealed quotient packet supplies the RAX/RDX staging pair. */
      fixed |= AIR_X64_WORD_DIV_FIXED_MASK;
      break;
    case AIR_LOAD: case AIR_STORE:
    case AIR_DATA_ADDR: case AIR_SHORT_ADDR: case AIR_PREFETCH:
    case AIR_NOP: case AIR_IMM: case AIR_COPY:
    case AIR_ADD: case AIR_SUB: case AIR_MUL: case AIR_AND: case AIR_OR: case AIR_XOR:
    case AIR_NEG: case AIR_BNOT: case AIR_X64_ROR_IMM: case AIR_X64_CTZ:
    case AIR_X64_TZCNT: case AIR_X64_BMI: case AIR_X64_CRC32:
    case AIR_X64_BSR32: case AIR_X64_BSR64: case AIR_SEXT: case AIR_ZEXT:
    case AIR_ICMP: case AIR_SELECT: case AIR_ZERO:
      break;
    default: return 0;
    }
  }
  unsigned scratch = (1u << l->tmp0) | (1u << l->tmp1) | (1u << l->tmp2);
  unsigned profile_forbid = 0;
  if (l->abi.explicit_profile) {
    /* A client profile may declare registers callee-saved (or results) that
     * the native leaf pool treats as caller-owned scratch. Never hand them
     * out as leaf homes without the matching save. */
    for (unsigned i = 0; i < l->abi.n_callee_gprs; i++)
      profile_forbid |= 1u << (unsigned)l->abi.callee_gprs[i];
    for (unsigned i = 0; i < l->abi.n_ret_gprs; i++)
      profile_forbid |= 1u << (unsigned)l->abi.ret_gprs[i];
  }
  unsigned reserved = 0;
  for (unsigned k = 0; k < f->nvars; k++) {
    int pos = first_set[k];
    if (pos < 0) continue;
    unsigned src_id = f->v[pos].a;
    const AirValue *src = &f->v[src_id];
    if (src->type != f->vars[k].type) continue;
    unsigned arg_id = src_id;
    int modifies_bits = 0;
    if (src->op != AIR_ARG) {
      if ((src->op != AIR_ZEXT && src->op != AIR_SEXT && src->op != AIR_COPY) ||
          src->a >= src_id || f->v[src->a].op != AIR_ARG ||
          a->last[src->a] > src_id + 1)
        continue;
      arg_id = src->a;
      modifies_bits = (src->op == AIR_ZEXT || src->op == AIR_SEXT);
    }
    unsigned arg_idx = (unsigned)f->v[arg_id].imm;
    if (arg_idx >= 6) continue;
    /* A pure AIR_ARG/COPY write leaves the incoming register untouched, so
     * later reads of AIR_ARG(arg_idx) in block 0 remain valid as long as var k
     * is not overwritten again in block 0. ZEXT/SEXT mutates upper bits, so it
     * requires no later read of raw AIR_ARG(arg_idx). */
    if (modifies_bits || set_count0[k] > 1) {
      if (arg_last_def[arg_idx] != arg_id || arg_last_use[arg_idx] > (unsigned)pos + 1)
        continue;
    }
    unsigned reg = (unsigned)l->arg_loc[arg_idx];
    if ((fixed | scratch | profile_forbid | reserved) & (1u << reg)) continue;
    homes[k] = (int)reg;
    reserved |= 1u << reg;
  }
#if AIR_X64_WIN64
  static const uint8_t spare_order[6] = {8, 9, 10, 11, 2, 1};
  unsigned spare = (1u << 1) | (1u << 2) | (1u << 8) | (1u << 9) | (1u << 10) | (1u << 11);
#else
  static const uint8_t spare_order[8] = {8, 9, 10, 11, 2, 1, 6, 7};
  unsigned spare = (1u << 1) | (1u << 2) | (1u << 6) | (1u << 7) |
                   (1u << 8) | (1u << 9) | (1u << 10) | (1u << 11);
#endif
  spare &= ~(fixed | scratch | incoming | profile_forbid | reserved);
  /* Leave registers for block-local computations. Incoming arg regs stay in
     gpr_pool after block 0, so acyclic leaves only need 1-2 extra spare regs,
     and loop leaves can use spare regs down to 2 free pool regs when doing so
     keeps all live slots caller-saved (frameless). */
  unsigned available = (unsigned)__builtin_popcount(spare);
  unsigned rem_vars = 0;
  for (unsigned k = 0; k < f->nvars; k++)
    if ((used & (1u << k)) && homes[k] < 0) rem_vars++;
  /* Rank remaining variables by loop-weighted use frequency so hot inner-loop
   * state gets caller-owned homes ahead of cold entry/exit temporaries. */
  uint64_t var_score[AIR_COPY_SLOTS] = {0};
  unsigned max_local_pres = 0;
  if (loop && rem_vars > 0) {
    uint8_t bdepth[48] = {0};
    for (unsigned kb = 0; kb < f->nb && kb < 48; kb++) {
      const AirBlock *bb = &f->block[kb];
      if ((bb->exit == AIR_JMP || bb->exit == AIR_JNZ) && bb->target <= kb) {
        for (unsigned m = bb->target; m <= kb && m < 48; m++)
          if (bdepth[m] < 3) bdepth[m]++;
      }
      if (bb->exit == AIR_JNZ) {
        unsigned ft = air_jnz_false(bb, kb);
        if (ft <= kb && ft != bb->target) {
          for (unsigned m = ft; m <= kb && m < 48; m++)
            if (bdepth[m] < 3) bdepth[m]++;
        }
      }
    }
    for (unsigned kb = 0; kb < f->nb && kb < 48; kb++) {
      const AirBlock *bb = &f->block[kb];
      uint64_t w = f->block_counts ? (uint64_t)f->block_counts[kb]
                                   : (UINT64_C(1) << (bdepth[kb] * 2u));
      if (!w) w = 1;
      for (unsigned i = bb->start; i < bb->end; i++) {
        if (!a->last[i]) continue;
        const AirValue *v = &f->v[i];
        if ((v->op == AIR_VGET || v->op == AIR_VSET) && v->imm < f->nvars)
          var_score[v->imm] += w;
        if (v->op == AIR_NOP || v->op == AIR_IMM || v->op == AIR_VSET ||
            v->op == AIR_STORE || v->op == AIR_PREFETCH || v->op == AIR_FRAME_ADDR ||
            v->op == AIR_VGET)
          continue;
        unsigned live = 0;
        for (unsigned j = bb->start; j <= i; j++) {
          if (a->last[j] <= i) continue;
          AirOp jo = f->v[j].op;
          if (jo == AIR_NOP || jo == AIR_IMM || jo == AIR_VSET || jo == AIR_STORE ||
              jo == AIR_PREFETCH || jo == AIR_FRAME_ADDR || jo == AIR_VGET)
            continue;
          live++;
        }
        if (bdepth[kb] > 0 && live > max_local_pres) max_local_pres = live;
      }
    }
  }
  unsigned keep = small_switch ? 0u
                : (loop ? (((rem_vars > 0 && rem_vars <= available && available - rem_vars >= 2u) ||
                            (rem_vars > 0 && max_local_pres <= 2u)) ? 2u : 3u)
                        : (f->argc >= 2 ? 1u : 2u));
  unsigned oi = 0;
  while (spare && available > keep) {
    int best = -1;
    for (unsigned k = 0; k < f->nvars; k++) {
      if (!(used & (1u << k)) || homes[k] >= 0) continue;
      if (best < 0 || var_score[k] > var_score[best]) best = (int)k;
    }
    if (best < 0) break;
    while (oi < sizeof(spare_order) && !(spare & (1u << spare_order[oi]))) oi++;
    if (oi >= sizeof(spare_order)) break;
    unsigned reg = spare_order[oi++];
    homes[best] = (int)reg;
    reserved |= 1u << reg;
    spare &= ~(1u << reg);
    available--;
  }
  *used_out = used;
  *reserved_out = reserved;
  return 1;
}

enum { X64_SCALED_ADDRESS = -6, X64_INDEX_ADDRESS = -7, X64_DISP_ADDRESS = -8, X64_STRUCT_ADDRESS = -11,
       /* Spilled value replaced by recomputation at each use. All other
          negative markers name a fused operand form in the emitter. */
       X64_REMAT = -12,
       /* Former indexed-dispatch marker -13 stays reserved. */
       /* Terminal AIR_RET integer value computed directly into L->tmp0 (RAX). */
       X64_RET_RAX = X64_REMAT - 2,
       /* Callee-saved GPR home for cross-call scalar f64/f32: -32..-47 encodes GPR 0..15. */
       X64_SPILL_FP_GPR_BASE = -32 };
static inline int x64_spill_is_fp_gpr(int sp) {
  return sp <= X64_SPILL_FP_GPR_BASE && sp > X64_SPILL_FP_GPR_BASE - 16;
}
static inline unsigned x64_spill_fp_gpr(int sp) {
  return (unsigned)(X64_SPILL_FP_GPR_BASE - sp);
}

typedef struct {
  unsigned base, index, shift, scale;
} X64ScaledAddress;

/* Only full-width arithmetic has the same wraparound as an x64 address.
 * Prefer an explicit scale and don't consume a shared ADD/shift. */
static inline int x64_scaled_address(const AirFunction *f, unsigned id, X64ScaledAddress *out) {
  const AirValue *add = &f->v[id];
  if (add->op != AIR_ADD || air_int_width(add->type) != 64 || add->a == add->b)
    return 0;
  for (unsigned side = 0; side < 2; side++) {
    unsigned shift = side ? add->a : add->b;
    unsigned base = side ? add->b : add->a;
    const AirValue *v = &f->v[shift];
    if (v->op != AIR_SHL || air_int_width(v->type) != 64 ||
        f->v[v->b].op != AIR_IMM || f->v[v->b].imm > 3)
      continue;
    *out = (X64ScaledAddress){base, v->a, shift, (unsigned)f->v[v->b].imm};
    return 1;
  }
  /* The unscaled form also covers byte array indexing. */
  *out = (X64ScaledAddress){add->a, add->b, UINT32_MAX, 0};
  return 1;
}

/* A native effective address performs a full-width addition. A signed
 * disp32 represents the same 64-bit bit pattern without an ALU instruction. */
static int x64_displaced_address(const AirFunction *f, unsigned id,
                                 unsigned *base, int32_t *disp) {
  const AirValue *v = &f->v[id];
  if (air_int_width(v->type) != 64) return 0;
  if (v->op == AIR_SUB && f->v[v->b].op == AIR_IMM &&
      air_int_width(f->v[v->a].type) == 64) {
    /* base - 8 is the same effective address as base + (-8). */
    uint64_t bits = UINT64_C(0) - f->v[v->b].imm;
    int64_t d = (int64_t)bits;
    if (d < INT32_MIN || d > INT32_MAX) return 0;
    *base = v->a;
    *disp = (int32_t)d;
    return 1;
  }
  if (v->op != AIR_ADD) return 0;
  unsigned a = v->a, b = v->b;
  if (f->v[a].op == AIR_IMM) { unsigned t = a; a = b; b = t; }
  if (f->v[a].op == AIR_IMM || f->v[b].op != AIR_IMM ||
      air_int_width(f->v[a].type) != 64) return 0;
  int64_t d = (int64_t)f->v[b].imm;
  if (d < INT32_MIN || d > INT32_MAX) return 0;
  *base = a;
  *disp = (int32_t)d;
  return 1;
}


#include "sort.h"
static inline int x64_addr_plan_less(X64AddrPlan a, X64AddrPlan b) {
  return a.at != b.at ? a.at < b.at : a.slot < b.slot;
}
AIR_DEFINE_SORT(x64_sort_addr_plans, X64AddrPlan, x64_addr_plan_less)

static inline const X64AddrPlan *x64_addr_plan_at(const X64Layout *L,
                                                  unsigned at, unsigned slot) {
  unsigned lo = 0, hi = L->n_addr_plans;
  while (lo < hi) {
    unsigned m = lo + (hi - lo) / 2;
    const X64AddrPlan *p = &L->addr_plans[m];
    if (p->at < at || (p->at == at && p->slot < slot)) lo = m + 1;
    else hi = m;
  }
  if (lo < L->n_addr_plans && L->addr_plans[lo].at == at &&
      L->addr_plans[lo].slot == slot)
    return &L->addr_plans[lo];
  return NULL;
}

static int x64_addr_plan_push(X64Layout *L, X64AddrPlan plan) {
  if (L->n_addr_plans == L->addr_plans_cap) {
    unsigned nc = L->addr_plans_cap ? L->addr_plans_cap * 2 : 128;
    X64AddrPlan *p;
    if (L->addr_plans_heap) {
      p = (X64AddrPlan *)realloc(L->addr_plans_heap, nc * sizeof *p);
      if (!p) return 0;
    } else {
      p = (X64AddrPlan *)malloc(nc * sizeof *p);
      if (!p) return 0;
      if (L->n_addr_plans)
        memcpy(p, L->addr_plans, L->n_addr_plans * sizeof *p);
    }
    L->addr_plans_heap = p;
    L->addr_plans = p;
    L->addr_plans_cap = nc;
  }
  L->addr_plans[L->n_addr_plans++] = plan;
  return 1;
}

/* Forward declaration needed for frame-promotion exclusion during address planning. */
static int x64_promoted_frame_reg(const AirFunction *f, const X64Layout *L, unsigned id);

/* Extract a scaled index term: SHL(x, 1..3), MUL(x, 2|4|8), or ADD(x, x).
 * Returns 1 and sets *src and *scale (1..3) on a full 64-bit match. */
static int x64_addr_extract_scale(const AirFunction *f, unsigned id,
                                  unsigned *src, unsigned *scale) {
  const AirValue *v = &f->v[id];
  if (air_int_width(v->type) != 64) return 0;
  if (v->op == AIR_SHL && f->v[v->b].op == AIR_IMM &&
      f->v[v->b].imm >= 1 && f->v[v->b].imm <= 3 &&
      f->v[v->a].op != AIR_IMM && air_int_width(f->v[v->a].type) == 64) {
    *src = v->a;
    *scale = (unsigned)f->v[v->b].imm;
    return 1;
  }
  if (v->op == AIR_MUL) {
    unsigned a = v->a, b = v->b;
    if (f->v[a].op == AIR_IMM) { unsigned t = a; a = b; b = t; }
    if (f->v[a].op != AIR_IMM && f->v[b].op == AIR_IMM &&
        air_int_width(f->v[a].type) == 64) {
      uint64_t k = f->v[b].imm;
      if (k == 2 || k == 4 || k == 8) {
        *src = a;
        *scale = k == 2 ? 1u : k == 4 ? 2u : 3u;
        return 1;
      }
    }
  }
  if (v->op == AIR_ADD && v->a == v->b && f->v[v->a].op != AIR_IMM &&
      air_int_width(f->v[v->a].type) == 64) {
    *src = v->a;
    *scale = 1u;
    return 1;
  }
  return 0;
}

static inline int x64_addr_frame_eligible(const AirFunction *f, const X64Layout *L,
                                          unsigned id) {
  if (f->v[id].op != AIR_FRAME_ADDR) return 0;
  if (x64_promoted_frame_reg(f, L, id) >= 0) return 0;
  if (!(f->frame_size > 0 || f->neg_span > 0)) return 0;
  return f->frame_size <= 0x10000000u && f->extra_frame <= 0x10000000u &&
         f->nvars <= 65536u && f->nv <= 65536u;
}

typedef struct {
  unsigned base;       /* SSA id, X64_ADDR_FRAME_BASE, or X64_ADDR_NONE */
  unsigned index;      /* SSA id, or X64_ADDR_NONE */
  unsigned scale;      /* 0..3 */
  uint64_t udisp;      /* accumulated displacement mod 2^64 */
  int      has_frame;
  int      allow_index;
  int      allow_imm_base;
  unsigned killed[8];
  unsigned nkilled;
} X64AddrBuild;

static inline int x64_addr_kill_push(X64AddrBuild *st, unsigned id) {
  if (st->nkilled >= 8) return 0;
  st->killed[st->nkilled++] = id;
  return 1;
}

/* Recursively absorb a 64-bit additive/scaled address tree within block b.
 * Any child node added to st->killed[] has uc == 1 (sole use in this tree). */
static int x64_addr_absorb(const AirFunction *f, const AirAllocation *a,
                           const X64Layout *L, const AirBlock *b,
                           const uint16_t *uc, unsigned id, int is_root,
                           unsigned depth, X64AddrBuild *st) {
  if (id < b->start || id >= b->end || !a->last[id]) return 0;
  const AirValue *v = &f->v[id];
  if (air_int_width(v->type) != 64) return 0;

  /* Frame base: AIR_FRAME_ADDR folds directly into rbp + frame_base_disp + imm. */
  if (v->op == AIR_FRAME_ADDR) {
    if (!st->has_frame && st->base == X64_ADDR_NONE &&
        x64_addr_frame_eligible(f, L, id)) {
      if (is_root || (a->spill[id] == -1 && uc[id - b->start] == 1)) {
        if (!x64_addr_kill_push(st, id)) return 0;
      }
      st->base = X64_ADDR_FRAME_BASE;
      st->has_frame = 1;
      st->udisp += v->imm;
      return 1;
    }
    return 0;
  }

  /* Stop recursing if this is a non-root node that cannot be killed or depth exceeded. */
  int can_kill = is_root ? 0 : (a->spill[id] == -1 && uc[id - b->start] == 1 && st->nkilled < 8);
  if ((is_root || can_kill) && depth < 4) {
    /* Try scaled index term: SHL(x, 1..3), MUL(x, 2|4|8), or ADD(x, x) when index is free. */
    unsigned ssrc = 0, sscale = 0;
    if (st->allow_index && st->index == X64_ADDR_NONE &&
        x64_addr_extract_scale(f, id, &ssrc, &sscale) &&
        !(is_root && v->op == AIR_ADD && v->a == v->b && st->base == X64_ADDR_NONE)) {
      X64AddrBuild snap = *st;
      if (is_root || x64_addr_kill_push(st, id)) {
        /* Distributive fold: ((idx + c) << s) == (idx << s) + (c << s) mod 2^64.
         * Also look through SEXT(4) over an NSW32 displaced index when the base
         * index is already proven sign-extended 32-bit. */
        unsigned ibase = 0;
        int32_t idisp = 0;
        if (ssrc >= b->start && ssrc < id && a->last[ssrc] &&
            a->spill[ssrc] == -1 && uc[ssrc - b->start] == 1 &&
            x64_displaced_address(f, ssrc, &ibase, &idisp) &&
            ibase >= b->start && ibase < ssrc && a->last[ibase] &&
            a->spill[ibase] == -1 && f->v[ibase].op != AIR_IMM &&
            st->nkilled < 8) {
          int64_t scaled_c = (int64_t)idisp * (INT64_C(1) << sscale);
          if (scaled_c >= INT32_MIN && scaled_c <= INT32_MAX) {
            x64_addr_kill_push(st, ssrc);
            st->index = ibase;
            st->scale = sscale;
            st->udisp += (uint64_t)scaled_c;
            return 1;
          }
        }
        if (ssrc >= b->start && ssrc < id && a->last[ssrc] &&
            a->spill[ssrc] == -1 && uc[ssrc - b->start] == 1 &&
            f->v[ssrc].op == AIR_SEXT && f->v[ssrc].aux == 4 &&
            air_int_width(f->v[ssrc].type) == 64 && st->nkilled + 1u < 8u) {
          unsigned inner = f->v[ssrc].a;
          if (inner >= b->start && inner < ssrc && a->last[inner] &&
              a->spill[inner] == -1 && air_val_has_nsw32(&f->v[inner]) &&
              x64_displaced_address(f, inner, &ibase, &idisp) &&
              ibase >= b->start && ibase < inner && a->last[ibase] &&
              a->spill[ibase] == -1 && f->v[ibase].op != AIR_IMM &&
              air_kb_ext_mask_has(air_kb_ext_mask(air_kb_value(f, ibase, NULL, 0, 3)), 1, 4)) {
            int64_t scaled_c = (int64_t)idisp * (INT64_C(1) << sscale);
            if (scaled_c >= INT32_MIN && scaled_c <= INT32_MAX) {
              x64_addr_kill_push(st, ssrc);
              if (uc[inner - b->start] == 1 && st->nkilled < 8u)
                x64_addr_kill_push(st, inner);
              st->index = ibase;
              st->scale = sscale;
              st->udisp += (uint64_t)scaled_c;
              return 1;
            }
          }
        }
        if (ssrc >= b->start && ssrc < id && a->last[ssrc] &&
            a->spill[ssrc] == -1 && f->v[ssrc].op != AIR_IMM) {
          st->index = ssrc;
          st->scale = sscale;
          return 1;
        }
      }
      *st = snap;
    }

    /* Try SUB(x, imm32): x + (-imm). */
    if (v->op == AIR_SUB && v->b >= b->start && v->b < id &&
        f->v[v->b].op == AIR_IMM && v->a >= b->start && v->a < id &&
        air_int_width(f->v[v->a].type) == 64 && f->v[v->a].op != AIR_IMM) {
      uint64_t neg = UINT64_C(0) - f->v[v->b].imm;
      int64_t sd = (int64_t)neg;
      if (sd >= INT32_MIN && sd <= INT32_MAX) {
        X64AddrBuild snap = *st;
        if (is_root || x64_addr_kill_push(st, id)) {
          st->udisp += neg;
          if (x64_addr_absorb(f, a, L, b, uc, v->a, 0, depth + 1, st))
            return 1;
        }
        *st = snap;
      }
    }

    /* Try ADD(a, b). */
    if (v->op == AIR_ADD && v->a >= b->start && v->a < id &&
        v->b >= b->start && v->b < id &&
        air_int_width(f->v[v->a].type) == 64 &&
        air_int_width(f->v[v->b].type) == 64) {
      unsigned lhs = v->a, rhs = v->b;
      /* Case 1: One operand is AIR_IMM. */
      if (f->v[lhs].op == AIR_IMM || f->v[rhs].op == AIR_IMM) {
        if (f->v[lhs].op == AIR_IMM) { unsigned t = lhs; lhs = rhs; rhs = t; }
        if (f->v[lhs].op != AIR_IMM) {
          int64_t sd = (int64_t)f->v[rhs].imm;
          if (sd >= INT32_MIN && sd <= INT32_MAX) {
            X64AddrBuild snap = *st;
            if (is_root || x64_addr_kill_push(st, id)) {
              st->udisp += f->v[rhs].imm;
              if (x64_addr_absorb(f, a, L, b, uc, lhs, 0, depth + 1, st))
                return 1;
            }
            *st = snap;
          } else if (st->allow_imm_base && st->base == X64_ADDR_NONE &&
                     st->allow_index && st->index == X64_ADDR_NONE) {
            /* Resolved JIT 64-bit literal base + scaled index. */
            X64AddrBuild snap = *st;
            if (is_root || x64_addr_kill_push(st, id)) {
              st->base = rhs;
              if (x64_addr_absorb(f, a, L, b, uc, lhs, 0, depth + 1, st) &&
                  st->index != X64_ADDR_NONE)
                return 1;
            }
            *st = snap;
          }
        }
      } else if (lhs == rhs) {
        /* Case 2: ADD(x, x) -> [x + x*1] when base and index are both free. */
        if (st->allow_index && st->base == X64_ADDR_NONE &&
            st->index == X64_ADDR_NONE && a->last[lhs] && a->spill[lhs] == -1) {
          X64AddrBuild snap = *st;
          if (is_root || x64_addr_kill_push(st, id)) {
            st->base = lhs;
            st->index = lhs;
            st->scale = 0;
            return 1;
          }
          *st = snap;
        }
      } else {
        /* Case 3: Two non-IMM operands. Prefer absorbing scaled/frame/additive child first. */
        unsigned dummy_s, dummy_sc;
        int lhs_scaled = a->spill[lhs] == -1 && uc[lhs - b->start] == 1 &&
                         x64_addr_extract_scale(f, lhs, &dummy_s, &dummy_sc);
        int rhs_scaled = a->spill[rhs] == -1 && uc[rhs - b->start] == 1 &&
                         x64_addr_extract_scale(f, rhs, &dummy_s, &dummy_sc);
        unsigned first_op = lhs, second_op = rhs;
        if (rhs_scaled && !lhs_scaled) {
          first_op = rhs; second_op = lhs;
        } else if (!lhs_scaled && !rhs_scaled) {
          int lhs_frame = x64_addr_frame_eligible(f, L, lhs);
          int rhs_frame = x64_addr_frame_eligible(f, L, rhs);
          if (rhs_frame && !lhs_frame) {
            first_op = rhs; second_op = lhs;
          } else {
            int lhs_add = a->spill[lhs] == -1 && uc[lhs - b->start] == 1 &&
                          (f->v[lhs].op == AIR_ADD || f->v[lhs].op == AIR_SUB);
            int rhs_add = a->spill[rhs] == -1 && uc[rhs - b->start] == 1 &&
                          (f->v[rhs].op == AIR_ADD || f->v[rhs].op == AIR_SUB);
            if (rhs_add && !lhs_add) {
              first_op = rhs; second_op = lhs;
            }
          }
        }
        X64AddrBuild snap = *st;
        if (is_root || x64_addr_kill_push(st, id)) {
          if (x64_addr_absorb(f, a, L, b, uc, first_op, 0, depth + 1, st) &&
              x64_addr_absorb(f, a, L, b, uc, second_op, 0, depth + 1, st))
            return 1;
        }
        *st = snap;
        /* Fallback: if expanding first_op filled both base and index, try
         * binding first_op and second_op directly as leaves (e.g. ((a+b)+c)+d). */
        if (st->allow_index && st->base == X64_ADDR_NONE && st->index == X64_ADDR_NONE &&
            a->last[first_op] && a->spill[first_op] == -1 && f->v[first_op].op != AIR_IMM &&
            a->last[second_op] && a->spill[second_op] == -1 && f->v[second_op].op != AIR_IMM) {
          if (is_root || x64_addr_kill_push(st, id)) {
            st->base = first_op;
            st->index = second_op;
            st->scale = 0;
            return 1;
          }
          *st = snap;
        }
      }
    }
  }

  /* Leaf binding (not decomposed further). */
  if (is_root) return 0;
  if (a->spill[id] != -1 || v->op == AIR_IMM) return 0;
  if (st->base == X64_ADDR_NONE) {
    st->base = id;
    return 1;
  }
  if (st->allow_index && st->index == X64_ADDR_NONE) {
    st->index = id;
    st->scale = 0;
    return 1;
  }
  return 0;
}

/* Finalize an X64AddrBuild into a validated X64AddrPlan. */
static int x64_addr_finalize(const AirFunction *f, const AirAllocation *a,
                             const AirBlock *b, const X64AddrBuild *st,
                             int allow_no_base, X64AddrPlan *out) {
  unsigned base = st->base, index = st->index, scale = st->scale;
  if (base == X64_ADDR_NONE && index != X64_ADDR_NONE && scale == 0) {
    base = index;
    index = X64_ADDR_NONE;
  }
  if (base == X64_ADDR_NONE) {
    if (!allow_no_base || index == X64_ADDR_NONE || scale == 0) return 0;
  }
  int64_t sdisp = (int64_t)st->udisp;
  if (st->has_frame) {
    if (sdisp < -0x20000000LL || sdisp > 0x20000000LL) return 0;
  } else {
    if (sdisp < INT32_MIN || sdisp > INT32_MAX) return 0;
  }
  if (base < f->nv) {
    if (base < b->start || base >= b->end || !a->last[base] ||
        a->spill[base] != -1 || air_int_width(f->v[base].type) != 64)
      return 0;
    if (f->v[base].op == AIR_IMM && (index == X64_ADDR_NONE || !st->allow_imm_base))
      return 0;
    for (unsigned k = 0; k < st->nkilled; k++)
      if (st->killed[k] == base) return 0;
  }
  if (index < f->nv) {
    if (index < b->start || index >= b->end || !a->last[index] ||
        a->spill[index] != -1 || air_int_width(f->v[index].type) != 64 ||
        f->v[index].op == AIR_IMM)
      return 0;
    for (unsigned k = 0; k < st->nkilled; k++)
      if (st->killed[k] == index) return 0;
  }
  out->base = base;
  out->index = index;
  out->scale = (uint8_t)scale;
  out->disp = (int32_t)sdisp;
  return 1;
}

static inline int x64_addr_hard_barrier(AirOp op) {
  return air_arity(op) < 0 || op == AIR_RAW_ASM ||
         op == AIR_BOUNDS_CHECK || op == AIR_X64_PAUSE;
}

/* Check whether extending leaves[0..nl-1] to ends[0..nl-1] while deleting
 * kill[0..nk-1] keeps transient live GPR count <= 0 at every point in [first, last). */
static int x64_addr_pressure_ok(const AirAllocation *a, unsigned first, unsigned last,
                                const unsigned *leaves, const unsigned *ends, unsigned nl,
                                const unsigned *kill, unsigned nk, int max_delta) {
  for (unsigned j = first; j < last; j++) {
    int delta = 0;
    for (unsigned q = 0; q < nl; q++)
      delta += (j >= a->last[leaves[q]] && j < ends[q]);
    for (unsigned q = 0; q < nk; q++)
      delta -= (kill[q] <= j && j < a->last[kill[q]]);
    if (delta > max_delta) return 0;
  }
  return 1;
}

/* Treat saturation as unknown, never as a small exact use count. */
static inline void x64_addr_uc_add(uint16_t *count) {
  if (*count != UINT16_MAX) ++*count;
}
static inline void x64_addr_uc_drop(uint16_t *count) {
  if (*count && *count != UINT16_MAX) --*count;
}

/* Adjust block-local use counts when killing node k (which will no longer emit). */
static void x64_addr_uc_kill(const AirFunction *f, const AirBlock *b,
                             uint16_t *uc, unsigned k) {
  const AirValue *v = &f->v[k];
  int ar = air_arity(v->op);
  if (ar >= 1 && v->a >= b->start && v->a < b->end && uc[v->a - b->start])
    x64_addr_uc_drop(&uc[v->a - b->start]);
  if (ar >= 2 && v->b >= b->start && v->b < b->end && uc[v->b - b->start])
    x64_addr_uc_drop(&uc[v->b - b->start]);
  if (ar == 3 && v->c >= b->start && v->c < b->end && uc[v->c - b->start])
    x64_addr_uc_drop(&uc[v->c - b->start]);
}

static inline int x64_addr_kill_marker(const X64AddrPlan *p) {
  if (p->index == X64_ADDR_NONE) return X64_DISP_ADDRESS;
  if (p->disp != 0 || p->base == X64_ADDR_FRAME_BASE) return X64_STRUCT_ADDRESS;
  return p->scale ? X64_SCALED_ADDRESS : X64_INDEX_ADDRESS;
}

/* Can consumer m accept a multi-use folded address for operand addr?
 * Covers scalar integer & float/double LOAD/STORE (non-volatile) and
 * 16B/32B unaligned vector LOAD/STORE. */
static int x64_multi_mem_ok(const AirFunction *f, const AirAllocation *a,
                            const X64Layout *L, unsigned m, unsigned addr) {
  const AirValue *v = &f->v[m];
  if (!a->last[m] || air_mem_is_volatile(v) || air_mem_has_unknown_mode(v))
    return 0;
  if (v->op == AIR_LOAD || v->op == AIR_STORE) {
    if (x64_promoted_frame_reg(f, L, v->a) >= 0) return 0;
    unsigned w = (unsigned)v->aux & 15u;
    int is_f64 = ((unsigned)v->aux >> 5) & 1;
    if ((unsigned)v->aux & ~(unsigned)(15 | 16 | 32)) return 0;
    if (v->a != addr || (v->op == AIR_STORE && v->b == addr)) return 0;
    if (is_f64) {
      if (w != 4 && w != 8) return 0;
      return v->op == AIR_LOAD ? air_is_float_type(v->type)
                               : air_is_float_type(f->v[v->b].type);
    }
    if (w != 1 && w != 2 && w != 4 && w != 8) return 0;
    return v->op == AIR_LOAD ? (air_int_width(v->type) != 0)
                             : (air_int_width(f->v[v->b].type) != 0);
  }
  if (v->op == AIR_V128_LOAD && !v->aux && v->a == addr) {
    unsigned vb = air_val_vec_bytes(v);
    if (vb != 16u && vb != 32u) return 0;
    if (L->holes && L->holes->simd) return 0;
    return 1;
  }
  if (v->op == AIR_V128_STORE && !v->aux && v->a == addr && v->b != addr) {
    unsigned vb = air_val_vec_bytes(&f->v[v->b]);
    return vb == 16u || vb == 32u;
  }
  return 0;
}

#include "x64_ra_address.h"
static int x64_addr_commit_multi(const AirFunction *f, AirAllocation *a, X64Layout *L,
                                 const AirBlock *b, uint16_t *uc,
                                 const uint16_t *bar_ps, const uint16_t *call_ps,
                                 const X64AddrPlan *plans, unsigned np,
                                 const unsigned *kill, unsigned nk,int *pressure) {
  unsigned leaves[32], ends[32], nl = 0;
  unsigned first = UINT_MAX, last = 0;
  for (unsigned k = 0; k < nk; k++) {
    if (kill[k] < b->start || kill[k] >= b->end || !a->last[kill[k]] ||
        a->spill[kill[k]] != -1)
      return 0;
    if (kill[k] < first) first = kill[k];
  }
  int has_index = 0;
  for (unsigned j = 0; j < np; j++) {
    if (plans[j].at + 1 > last) last = plans[j].at + 1;
    if (plans[j].index != X64_ADDR_NONE) has_index = 1;
    unsigned src[2] = {plans[j].base, plans[j].index};
    for (unsigned k = 0; k < 2; k++) {
      unsigned id = src[k];
      if (id >= f->nv) continue; /* X64_ADDR_NONE or X64_ADDR_FRAME_BASE */
      if (id < b->start || id >= plans[j].at || !a->last[id] ||
          a->spill[id] != -1 || air_int_width(f->v[id].type) != 64 ||
          f->v[id].op == AIR_IMM)
        return 0;
      for (unsigned d = 0; d < nk; d++)
        if (kill[d] == id) return 0;
      unsigned q = 0;
      while (q < nl && leaves[q] != id) ++q;
      if (q == nl) {
        if (nl >= 32) return 0;
        leaves[nl] = id;
        ends[nl++] = a->last[id];
      }
      if (ends[q] < plans[j].at + 1) ends[q] = plans[j].at + 1;
    }
  }
  if (first >= last || last > b->end) return 0;
  /* Never cross hard barriers (AIR_RAW_ASM, AIR_BOUNDS_CHECK, AIR_X64_PAUSE). */
  if (bar_ps && bar_ps[last - b->start] != bar_ps[first - b->start]) return 0;
  /* Crossing AIR_CALL: only legal for displacement-only forms when no leaf is
   * newly extended across a call (base is frame pointer or already live past calls). */
  if (call_ps && call_ps[last - b->start] != call_ps[first - b->start]) {
    if (has_index) return 0;
    for (unsigned q = 0; q < nl; q++) {
      unsigned old_end = a->last[leaves[q]];
      if (old_end < ends[q] && old_end <= b->end) {
        unsigned lo = old_end > b->start ? old_end - b->start : 0;
        unsigned hi = ends[q] <= b->end ? ends[q] - b->start : b->end - b->start;
        if (call_ps[hi] != call_ps[lo]) return 0;
      }
    }
  }
  /* Also forbid crossing volatile ops for multi-address (preserves strict barrier). */
  for (unsigned j = first; j < last; j++)
    if (air_mem_is_volatile(&f->v[j])) return 0;
  if (!x64_addr_pressure_ok(a, first, last, leaves, ends, nl, kill, nk, 0)) {
    if(pressure)*pressure=1;return 0;
  }
  unsigned prev_plans=L->n_addr_plans;
  for (unsigned j = 0; j < np; j++) {
    if (!x64_addr_plan_push(L, plans[j])) { L->n_addr_plans=prev_plans; return 0; }
  }
  for (unsigned q = 0; q < nl; q++) air_mark_use(a, leaves[q], ends[q]);
  for (unsigned q = 0; q < nk; q++) {
    x64_addr_uc_kill(f, b, uc, kill[q]);
    a->last[kill[q]] = 0;
    a->spill[kill[q]] = x64_addr_kill_marker(&plans[0]);
  }
  for (unsigned j = 0; j < np; j++) {
    if (plans[j].base < f->nv) x64_addr_uc_add(&uc[plans[j].base - b->start]);
    if (plans[j].index < f->nv) x64_addr_uc_add(&uc[plans[j].index - b->start]);
  }
  if (f->x64_opt_stats) {
    f->x64_opt_stats->multi_address_groups++;
    f->x64_opt_stats->multi_address_uses += np;
  }
  return 1;
}

static void x64ra_addr_choose(const AirFunction *f,AirAllocation *a,X64Layout *L,const AirBlock *b,
                              uint16_t *uc,const uint16_t *bar,const uint16_t *call,
                              const X64AddrPlan *p,unsigned np,const unsigned *k,unsigned nk,
                              X64RaAddrChoice **set,unsigned *n){
  int pressure=0;
  if(!x64_addr_commit_multi(f,a,L,b,uc,bar,call,p,np,k,nk,&pressure)&&pressure&&L->holes&&L->holes->residency)
    x64ra_addr_keep(set,n,a,b,uc,p,np,k,nk);
}
static void x64ra_addr_complete(const AirFunction *f,AirAllocation *a,X64Layout *L,const AirBlock *b,
                               uint16_t *uc,const uint16_t *bar,const uint16_t *call,
                               X64RaAddrChoice *q,unsigned n,unsigned first){
  if(!n)return;
  unsigned singles=0,pairs=0;
  uint64_t budget=256ull*(b->end-b->start+1u);int changed;
  do{
    changed=0;
    for(unsigned i=0;i<n&&budget;i++){
      X64RaAddrChoice *x=q+i;if(!x->np)continue;--budget;
      if(!x64ra_addr_current(x,a,b,uc,L,first,&budget)){x->np=0;continue;}
      if(x64_addr_commit_multi(f,a,L,b,uc,bar,call,x->plan,x->np,x->kill,x->nk,NULL)){
        x->np=0;changed=1;++singles;continue;
      }
      for(unsigned j=i+1;j<n&&budget;j++){
        X64RaAddrChoice *y=q+j;if(!y->np)continue;
        unsigned price=(x->np+x->nk)*(y->np+y->nk);
        if(price>budget){budget=0;break;}budget-=price;
        if(!x64ra_addr_compatible(f,x,y))continue;
        if(!x64ra_addr_current(y,a,b,uc,L,first,&budget)){y->np=0;continue;}
        X64AddrPlan plans[2*X64_RA_ADDR_USE];unsigned kill[2*X64_RA_ADDR_KILL];
        memcpy(plans,x->plan,x->np*sizeof *plans);memcpy(plans+x->np,y->plan,y->np*sizeof *plans);
        memcpy(kill,x->kill,x->nk*sizeof *kill);memcpy(kill+x->nk,y->kill,y->nk*sizeof *kill);
        if(!x64_addr_commit_multi(f,a,L,b,uc,bar,call,plans,x->np+y->np,kill,x->nk+y->nk,NULL))continue;
        for(unsigned k=0;k<y->nk;k++)a->spill[y->kill[k]]=x64_addr_kill_marker(y->plan);
        x->np=y->np=0;changed=1;++pairs;break;
      }
    }
  }while(changed&&budget);
  if((singles||pairs)&&L->holes->residency->trace)
    fprintf(stderr,"ssa-address alternatives=%u singles=%u joint=%u\n",n,singles,pairs);
}

/* Unified x64 addressing-mode formation:
 *   Phase A (opt-in via AIR_X64_OPT_MULTI_ADDRESS): eliminate multi-use address
 *     and shift temporaries into their memory consumers when pressure-neutral.
 *   Phase B (always on): fold general [base + index*scale + disp] trees into
 *     scalar LOAD/STORE, vector V128_LOAD/STORE, MEMCPY_SMALL, MEMSET_SMALL,
 *     and PREFETCH operands, including rbp frame bases and call-crossing [base+disp].
 *   Phase C (always on): fold single-use predecessors into materialized 3-component
 *     or scaled LEA instructions (lea dst, [base + index*scale + disp]). */
static void x64_plan_address_modes(const AirFunction *f, AirAllocation *a, X64Layout *L) {
  int allow_multi = (f->x64_opt_flags & AIR_X64_OPT_MULTI_ADDRESS) &&
      !f->npins && !f->has_setjmp && !f->x64_gnu_setjmp &&
      (!f->x64_debug || (L->holes && L->holes->residency)) && !f->x64_cfi &&
      !L->abi.explicit_profile && !L->classic_pop;

  X64RaAddrChoice *choices=NULL;
  uint16_t uc_stk[512], bar_stk[513], call_stk[513];
  uint16_t *uc_heap = NULL, *bar_heap = NULL, *call_heap = NULL;
  unsigned heap_cap = 0;

  for (unsigned k = 0; k < f->nb; k++) {
    const AirBlock *b = &f->block[k];
    if (b->end <= b->start) continue;
    int have_bf = a->block_flags && k < a->bcap && (a->block_flags[k] & AIR_BLK_VALID);
    uint16_t bf = have_bf ? a->block_flags[k] : 0;
    if (have_bf && !(bf & AIR_BLK_HAS_ADDR_OP)) continue;
    unsigned len = b->end - b->start;
    if (len >= UINT16_MAX) continue; /* prefix counts must not wrap */
    int reuse_uses = have_bf && a->uses != NULL;
    int need_ps = !have_bf || (bf & (AIR_BLK_HAS_BARRIER | AIR_BLK_HAS_CALL)) != 0;
    uint16_t *uc, *bar_ps=NULL, *call_ps=NULL;
    if (len<=512) {
      uc=uc_stk;
      if (need_ps) { bar_ps=bar_stk; call_ps=call_stk; }
    } else {
      if (len+1>heap_cap) {
        free(uc_heap); free(bar_heap); free(call_heap);
        heap_cap=len+1;
        uc_heap=(uint16_t *)malloc(heap_cap*sizeof *uc_heap);
        bar_heap=(uint16_t *)malloc(heap_cap*sizeof *bar_heap);
        call_heap=(uint16_t *)malloc(heap_cap*sizeof *call_heap);
        if (!uc_heap || !bar_heap || !call_heap) goto done;
      }
      uc=uc_heap;
      if (need_ps) { bar_ps=bar_heap; call_ps=call_heap; }
    }
    /* Plans mutate their local count simulation, not cached IR facts. */
    if (reuse_uses) memcpy(uc,a->uses+b->start,len*sizeof *uc);
    else memset(uc,0,len*sizeof *uc);

    /* 1. Compute exact block-local use counts and O(1) barrier prefix sums only if needed. */
    if (need_ps) {
      bar_ps[0] = 0;
      call_ps[0] = 0;
    }
    if (!reuse_uses || need_ps) {
      for (unsigned j = 0; j < len; j++) {
        unsigned id = b->start + j;
        const AirValue *v = &f->v[id];
        if (need_ps) {
          bar_ps[j + 1] = bar_ps[j] + (uint16_t)x64_addr_hard_barrier(v->op);
          call_ps[j + 1] = call_ps[j] + (uint16_t)(v->op == AIR_CALL);
        }
        /* Cached liveness counted the comparison before fusion; the fallback
         * must count its two operands even though SELECT owns its emission. */
        if (reuse_uses || (!a->last[id] && a->spill[id] != AIR_CMP_SELECT_FUSED)) continue;
        if (v->op == AIR_CALL) {
          const AirCall *c = &f->calls[v->aux];
          if (!c->is_short && v->a >= b->start && v->a < b->end)
            x64_addr_uc_add(&uc[v->a - b->start]);
          for (unsigned q = 0; q < c->nargs; q++) {
            unsigned arg = f->call_args[c->arg_start + q].val;
            if (arg >= b->start && arg < b->end) x64_addr_uc_add(&uc[arg - b->start]);
          }
          if (c->has_vargc_val && c->vargc_val >= b->start && c->vargc_val < b->end)
            x64_addr_uc_add(&uc[c->vargc_val - b->start]);
        } else {
          int ar = air_arity(v->op);
          if (ar >= 1 && v->a >= b->start && v->a < b->end) x64_addr_uc_add(&uc[v->a - b->start]);
          if (ar >= 2 && v->b >= b->start && v->b < b->end) x64_addr_uc_add(&uc[v->b - b->start]);
          if (ar == 3 && v->c >= b->start && v->c < b->end) x64_addr_uc_add(&uc[v->c - b->start]);
        }
      }
      if (!reuse_uses && air_exit_has_value(b->exit) &&
          b->result >= b->start && b->result < b->end)
        x64_addr_uc_add(&uc[b->result - b->start]);
    }

    /* 2. Phase A: Multi-use address / shared-shift elimination. */
    if (allow_multi) {
      unsigned nq=0,plan_start=L->n_addr_plans;
      for (unsigned i = b->start; i < b->end; i++) {
        const AirValue *v = &f->v[i];
        if (!a->last[i] || a->spill[i] != -1 || air_int_width(v->type) != 64)
          continue;
        if (v->op != AIR_ADD && v->op != AIR_SUB && v->op != AIR_SHL && v->op != AIR_MUL)
          continue;
        unsigned n = uc[i - b->start];
        if (n < 2 || n > 8) continue;
        unsigned end = a->last[i];
        if (end <= i + 1 || end > b->end || end - i > 64) continue;
        /* Collect all n uses of i in [i+1, end). */
        unsigned uses[8], nu = 0;
        int scan_ok = 1;
        for (unsigned j = i + 1; j < end && scan_ok; j++) {
          if (!a->last[j]) continue;
          const AirValue *u = &f->v[j];
          if (u->op == AIR_CALL) {
            const AirCall *c = &f->calls[u->aux];
            if ((!c->is_short && u->a == i) || (c->has_vargc_val && c->vargc_val == i))
              { scan_ok = 0; break; }
            for (unsigned q = 0; q < c->nargs; q++)
              if (f->call_args[c->arg_start + q].val == i) { scan_ok = 0; break; }
            continue;
          }
          int ar = air_arity(u->op);
          if (ar < 0) { scan_ok = 0; break; }
          unsigned src[3] = {u->a, u->b, u->c};
          for (int s = 0; s < ar; s++) {
            if (src[s] == i) {
              if (nu >= n) { scan_ok = 0; break; }
              uses[nu++] = j;
            }
          }
        }
        if (!scan_ok || nu != n) continue;

        /* Subcase A1: Shared scaled index (SHL/MUL) feeding 2..4 distinct array accesses. */
        unsigned ssrc = 0, sscale = 0;
        if ((v->op == AIR_SHL || v->op == AIR_MUL) && n <= 4 &&
            x64_addr_extract_scale(f, i, &ssrc, &sscale)) {
          X64AddrPlan plans[4];
          unsigned kill[9], nk = 0;
          kill[nk++] = i;
          int ok = 1;
          for (unsigned q = 0; q < n; q++) {
            unsigned add_id = uses[q];
            const AirValue *av = &f->v[add_id];
            if (av->op != AIR_ADD || air_int_width(av->type) != 64 ||
                av->a == av->b || a->spill[add_id] != -1 ||
                uc[add_id - b->start] != 1 || a->last[add_id] <= add_id + 1 ||
                a->last[add_id] > b->end) { ok = 0; break; }
            unsigned base_id = (av->a == i) ? av->b : av->a;
            unsigned base_out = base_id;
            int32_t disp = 0;
            /* Check if the sole user of add_id is directly a mem op, or an outer disp ADD/SUB -> mem op. */
            unsigned u1 = a->last[add_id] - 1;
            unsigned mem_id = u1;
            if (x64_multi_mem_ok(f, a, L, u1, add_id)) {
              kill[nk++] = add_id;
            } else {
              unsigned dbase = 0;
              int32_t dval = 0;
              if (uc[u1 - b->start] == 1 && a->spill[u1] == -1 &&
                  a->last[u1] > u1 + 1 && a->last[u1] <= b->end &&
                  x64_displaced_address(f, u1, &dbase, &dval) && dbase == add_id &&
                  x64_multi_mem_ok(f, a, L, a->last[u1] - 1, u1)) {
                mem_id = a->last[u1] - 1;
                disp = dval;
                kill[nk++] = add_id;
                kill[nk++] = u1;
              } else { ok = 0; break; }
            }
            if (x64_addr_frame_eligible(f, L, base_id) && disp >= -0x10000000 && disp <= 0x10000000) {
              int64_t fd = (int64_t)f->v[base_id].imm + (int64_t)disp;
              if (fd >= -0x20000000LL && fd <= 0x20000000LL) {
                base_out = X64_ADDR_FRAME_BASE;
                disp = (int32_t)fd;
              }
            }
            plans[q] = (X64AddrPlan){mem_id, base_out, ssrc, (uint8_t)sscale, 0, 0, 1, disp};
          }
          if (ok)
            x64ra_addr_choose(f,a,L,b,uc,bar_ps,call_ps,plans,n,kill,nk,&choices,&nq);
          continue;
        }

        if (v->op != AIR_ADD && v->op != AIR_SUB) continue;

        /* Subcase A2: Multi-use ADD/SUB address feeding memory ops (directly or via +disp_k). */
        X64AddrBuild st = {.base = X64_ADDR_NONE, .index = X64_ADDR_NONE,
                           .allow_index = 1, .allow_imm_base = 0};
        if (!x64_addr_absorb(f, a, L, b, uc, i, 1, 0, &st)) continue;
        X64AddrPlan base_plan = {0};
        if (!x64_addr_finalize(f, a, b, &st, 0, &base_plan)) continue;

        X64AddrPlan plans[8];
        unsigned kill[16], nk = 0;
        kill[nk++] = i;
        for (unsigned q = 0; q < st.nkilled; q++) kill[nk++] = st.killed[q];

        int ok = 1, all_disp8 = 1;
        for (unsigned q = 0; q < n; q++) {
          unsigned u = uses[q];
          int32_t extra_disp = 0;
          unsigned mem_id = u;
          if (!x64_multi_mem_ok(f, a, L, u, i)) {
            unsigned dbase = 0;
            int32_t dval = 0;
            if (uc[u - b->start] == 1 && a->spill[u] == -1 &&
                a->last[u] > u + 1 && a->last[u] <= b->end &&
                x64_displaced_address(f, u, &dbase, &dval) && dbase == i &&
                x64_multi_mem_ok(f, a, L, a->last[u] - 1, u) && nk < 16) {
              mem_id = a->last[u] - 1;
              extra_disp = dval;
              kill[nk++] = u;
            } else { ok = 0; break; }
          }
          uint64_t ucomb = (uint64_t)(int64_t)base_plan.disp + (uint64_t)(int64_t)extra_disp;
          int64_t scomb = (int64_t)ucomb;
          if (st.has_frame) {
            if (scomb < -0x20000000LL || scomb > 0x20000000LL) { ok = 0; break; }
          } else {
            if (scomb < INT32_MIN || scomb > INT32_MAX) { ok = 0; break; }
          }
          if (scomb < -128 || scomb > 127) all_disp8 = 0;
          plans[q] = (X64AddrPlan){mem_id, base_plan.base, base_plan.index,
                                   base_plan.scale, 0, 0, 1, (int32_t)scomb};
        }
        if (!ok) continue;
        /* Respect code-size bounds: disp8 up to 8 uses, disp32 up to 4 uses, SIB up to 3 (or 4 if eliminating inner shift/add). */
        if (base_plan.index == X64_ADDR_NONE) {
          if (!all_disp8 && n > 4) continue;
        } else {
          unsigned max_sib = st.nkilled ? 4u : 3u;
          if (n > max_sib) continue;
        }
        x64ra_addr_choose(f,a,L,b,uc,bar_ps,call_ps,plans,n,kill,nk,&choices,&nq);
      }
      x64ra_addr_complete(f,a,L,b,uc,bar_ps,call_ps,choices,nq,plan_start);
    }

    /* 3. Phase B: Single-use memory operand folding (always enabled). */
    for (unsigned i = b->start; i < b->end; i++) {
      if (!a->last[i]) continue;
      const AirValue *m = &f->v[i];
      unsigned nslots = 0;
      unsigned addrs[2] = {0, 0};
      int allow_idx[2] = {0, 0};
      int allow_frame_root[2] = {0, 0};
      int64_t max_tail[2] = {0, 0};

      if (m->op == AIR_LOAD || m->op == AIR_STORE) {
        if (x64_promoted_frame_reg(f, L, m->a) >= 0) continue;
        if (m->op == AIR_STORE && m->a == m->b) continue;
        nslots = 1; addrs[0] = m->a; allow_idx[0] = 1;
        allow_frame_root[0] = (m->a >= b->start && m->a < i && a->spill[m->a] == -1);
      } else if (m->op == AIR_V128_LOAD && !m->aux) {
        unsigned vb = air_val_vec_bytes(m);
        if ((vb == 16u || vb == 32u) && !(L->holes && L->holes->simd)) {
          nslots = 1; addrs[0] = m->a; allow_idx[0] = 1; allow_frame_root[0] = 1;
        }
      } else if (m->op == AIR_V128_STORE && !m->aux) {
        unsigned vb = air_val_vec_bytes(&f->v[m->b]);
        if (vb == 16u || vb == 32u) {
          nslots = 1; addrs[0] = m->a; allow_idx[0] = 1; allow_frame_root[0] = 1;
        }
      } else if (m->op == AIR_MEMCPY_SMALL &&
                 (m->imm == 1 || m->imm == 2 || m->imm == 4 || m->imm == 8 ||
                  (!f->x64_no_sse && m->imm >= 16 && m->imm <= 32))) {
        int single_chunk = (m->imm == 1 || m->imm == 2 || m->imm == 4 || m->imm == 8 ||
                            (!f->x64_no_sse && m->imm == 16));
        nslots = 2;
        addrs[0] = m->a; allow_idx[0] = single_chunk; allow_frame_root[0] = 1; max_tail[0] = (int64_t)m->imm;
        addrs[1] = m->b; allow_idx[1] = single_chunk; allow_frame_root[1] = 1; max_tail[1] = (int64_t)m->imm;
      } else if (m->op == AIR_MEMSET_SMALL && m->imm <= 128) {
        nslots = 1;
        addrs[0] = m->a; allow_idx[0] = 0; allow_frame_root[0] = 1; max_tail[0] = (int64_t)m->imm;
      } else if (m->op == AIR_PREFETCH) {
        nslots = 1; addrs[0] = m->a; allow_idx[0] = 1; allow_frame_root[0] = 1;
      }

      for (unsigned sl = 0; sl < nslots; sl++) {
        unsigned addr = addrs[sl];
        if (addr < b->start || addr >= i || !a->last[addr]) continue;
        AirOp aop = f->v[addr].op;
        /* Multi-use AIR_FRAME_ADDR can still fold directly into rbp+disp
         * without increasing register pressure (rbp is always live). */
        if (allow_frame_root[sl] && aop == AIR_FRAME_ADDR &&
            x64_addr_frame_eligible(f, L, addr)) {
          int64_t sdisp = (int64_t)f->v[addr].imm;
          if (sdisp >= -0x20000000LL && sdisp <= 0x20000000LL &&
              (!max_tail[sl] || sdisp + max_tail[sl] <= 0x20000000LL)) {
            X64AddrPlan plan = {.at = i, .base = X64_ADDR_FRAME_BASE,
                                .index = X64_ADDR_NONE, .scale = 0,
                                .slot = (uint8_t)sl, .is_lea = 0, .is_multi = 0,
                                .disp = (int32_t)sdisp};
            if (!x64_addr_plan_push(L, plan)) goto done;
            if (a->spill[addr] == -1 && a->last[addr] <= b->end &&
                uc[addr - b->start] > 0 && uc[addr - b->start] < UINT16_MAX) {
              if (--uc[addr - b->start] == 0) {
                a->last[addr] = 0;
                a->spill[addr] = X64_DISP_ADDRESS;
              }
            }
            continue;
          }
        }
        if (a->spill[addr] != -1 || uc[addr - b->start] != 1 ||
            a->last[addr] != i + 1)
          continue;
        if (aop != AIR_ADD && aop != AIR_SUB)
          continue;

        X64AddrBuild st = {.base = X64_ADDR_NONE, .index = X64_ADDR_NONE,
                           .allow_index = allow_idx[sl],
                           .allow_imm_base = (m->op == AIR_LOAD || m->op == AIR_STORE)};
        if (!x64_addr_absorb(f, a, L, b, uc, addr, 1, 0, &st)) continue;
        X64AddrPlan plan = {.at = i, .slot = (uint8_t)sl, .is_lea = 0, .is_multi = 0};
        if (!x64_addr_finalize(f, a, b, &st, 0, &plan)) continue;
        if (max_tail[sl] && (int64_t)plan.disp + max_tail[sl] > INT32_MAX) continue;

        unsigned kill[9], nk = 0;
        kill[nk++] = addr;
        for (unsigned q = 0; q < st.nkilled; q++) {
          if (st.killed[q] != addr) kill[nk++] = st.killed[q];
        }
        unsigned first = addr;
        for (unsigned q = 0; q < nk; q++)
          if (kill[q] < first) first = kill[q];

        /* Never cross hard barriers (AIR_RAW_ASM, AIR_BOUNDS_CHECK, AIR_X64_PAUSE). */
        if (bar_ps && bar_ps[i - b->start] != bar_ps[first - b->start]) continue;

        /* Across AIR_CALL: allow single-base displacement (never turns 1 live into 2). */
        if (call_ps && call_ps[i - b->start] != call_ps[first - b->start]) {
          if (plan.index != X64_ADDR_NONE) {
            /* Retry displacement-only so we can still fold base+disp across a call. */
            X64AddrBuild st2 = {.base = X64_ADDR_NONE, .index = X64_ADDR_NONE,
                                .allow_index = 0, .allow_imm_base = 0};
            if (!x64_addr_absorb(f, a, L, b, uc, addr, 1, 0, &st2)) continue;
            if (!x64_addr_finalize(f, a, b, &st2, 0, &plan)) continue;
            if (max_tail[sl] && (int64_t)plan.disp + max_tail[sl] > INT32_MAX) continue;
            nk = 0; kill[nk++] = addr;
            for (unsigned q = 0; q < st2.nkilled; q++)
              if (st2.killed[q] != addr) kill[nk++] = st2.killed[q];
            first = addr;
            for (unsigned q = 0; q < nk; q++)
              if (kill[q] < first) first = kill[q];
            if (bar_ps && bar_ps[i - b->start] != bar_ps[first - b->start]) continue;
          }
        }

        /* Pressure guard: pressure-neutral folds work at any distance;
         * pressure-increasing SIB folds stay within a tight 16-insn window. */
        unsigned leaves[2], ends[2], nl = 0;
        if (plan.base < f->nv && f->v[plan.base].op != AIR_IMM) {
          leaves[nl] = plan.base; ends[nl++] = a->last[plan.base] < i + 1 ? i + 1 : a->last[plan.base];
        }
        if (plan.index < f->nv && plan.index != plan.base) {
          leaves[nl] = plan.index; ends[nl++] = a->last[plan.index] < i + 1 ? i + 1 : a->last[plan.index];
        }
        if (i - first > 16 &&
            !x64_addr_pressure_ok(a, first, i, leaves, ends, nl, kill, nk, 0))
          continue;

        if (!x64_addr_plan_push(L, plan)) goto done;
        if (plan.base < f->nv) {
          air_mark_use(a, plan.base, i + 1);
          x64_addr_uc_add(&uc[plan.base - b->start]);
        }
        if (plan.index < f->nv) {
          air_mark_use(a, plan.index, i + 1);
          x64_addr_uc_add(&uc[plan.index - b->start]);
        }
        int marker = x64_addr_kill_marker(&plan);
        for (unsigned q = 0; q < nk; q++) {
          x64_addr_uc_kill(f, b, uc, kill[q]);
          a->last[kill[q]] = 0;
          a->spill[kill[q]] = marker;
        }
      }
    }

    /* 4. Phase C: Materialized complex LEA formation (reverse scan to fold chains).
     * Only triggers when at least one single-use predecessor (SHL/MUL/ADD/SUB/FRAME_ADDR)
     * is eliminated, turning 2-3 instructions into 1 LEA. */
    for (unsigned i = b->end; i-- > b->start;) {
      const AirValue *v = &f->v[i];
      if (!a->last[i] || a->spill[i] != -1 || air_int_width(v->type) != 64)
        continue;
      if (v->op != AIR_ADD && v->op != AIR_SUB) continue;

      X64AddrBuild st = {.base = X64_ADDR_NONE, .index = X64_ADDR_NONE,
                         .allow_index = 1, .allow_imm_base = 0};
      if (!x64_addr_absorb(f, a, L, b, uc, i, 1, 0, &st)) continue;
      if (st.nkilled == 0 && !st.has_frame) continue; /* Must eliminate at least 1 op or fold frame base! */

      X64AddrPlan plan = {.at = i, .slot = 0, .is_lea = 1, .is_multi = 0};
      if (!x64_addr_finalize(f, a, b, &st, 1, &plan)) continue;

      unsigned first = i;
      for (unsigned q = 0; q < st.nkilled; q++)
        if (st.killed[q] < first) first = st.killed[q];
      if (bar_ps && bar_ps[i - b->start] != bar_ps[first - b->start]) continue;
      if (call_ps && call_ps[i - b->start] != call_ps[first - b->start] &&
          plan.index != X64_ADDR_NONE)
        continue;

      /* Pressure guard: keep LEA folding pressure-neutral or very short-range (<= 6). */
      unsigned leaves[2], ends[2], nl = 0;
      if (plan.base < f->nv) {
        leaves[nl] = plan.base; ends[nl++] = a->last[plan.base] < i + 1 ? i + 1 : a->last[plan.base];
      }
      if (plan.index < f->nv && plan.index != plan.base) {
        leaves[nl] = plan.index; ends[nl++] = a->last[plan.index] < i + 1 ? i + 1 : a->last[plan.index];
      }
      if (i - first > 6 &&
          !x64_addr_pressure_ok(a, first, i, leaves, ends, nl, st.killed, st.nkilled, 0))
        continue;

      if (!x64_addr_plan_push(L, plan)) goto done;
      if (plan.base < f->nv) {
        air_mark_use(a, plan.base, i + 1);
        x64_addr_uc_add(&uc[plan.base - b->start]);
      }
      if (plan.index < f->nv) {
        air_mark_use(a, plan.index, i + 1);
        x64_addr_uc_add(&uc[plan.index - b->start]);
      }
      int marker = x64_addr_kill_marker(&plan);
      for (unsigned q = 0; q < st.nkilled; q++) {
        x64_addr_uc_kill(f, b, uc, st.killed[q]);
        a->last[st.killed[q]] = 0;
        a->spill[st.killed[q]] = marker;
      }
    }
  }

done:
  free(choices);
  free(uc_heap);
  free(bar_heap);
  free(call_heap);
  if (L->n_addr_plans > 1)
    x64_sort_addr_plans(L->addr_plans, L->n_addr_plans);
}

static inline void x64_plan_scaled_addresses(const AirFunction *f, AirAllocation *a) {
  X64Layout tmp = {0};
  tmp.addr_plans = tmp.addr_plans_inline;
  tmp.addr_plans_cap = X64_ADDR_PLAN_INLINE;
  x64_plan_address_modes(f, a, &tmp);
  x64_layout_free_plans(&tmp);
}

/* The low 32 bits of IMUL do not depend on either input's high bits.
 * If the only consumer takes those bits, a 32-bit destination also does
 * the zero extension. Keep the assigned homes and exact evaluation order.
 * last[] excludes later uses, not earlier (including hidden call) uses. */
/* Narrow a 64-bit integer ALU/LEA op to 32-bit operand width when its sole
 * user is a 32-bit AIR_ZEXT in the same block: x86-64 32-bit ops implicitly
 * zero-extend into the full 64-bit destination register, eliding mov r32,r32. */
static int x64_alu_feeds_zext32(const AirFunction *f, const AirAllocation *a,
                                const X64Layout *L, const AirBlock *b,
                                unsigned op_id, unsigned ext) {
  if (f->nasms || op_id < b->start || op_id >= ext || ext >= b->end || ext - op_id > 8 ||
      !a->last[ext] || a->last[op_id] != ext + 1)
    return 0;
  if (a->spill && a->spill[op_id] < -1) return 0;
  const X64RaBinding *ra = (L && L->holes) ? L->holes->residency : NULL;
  if (ra && (ra->skip[op_id] || !ra->sole_local_read ||
             !ra->sole_local_read(ra->ctx, op_id, ext)))
    return 0;
  const AirValue *x = &f->v[op_id], *z = &f->v[ext];
  if ((x->op != AIR_ADD && x->op != AIR_SUB && x->op != AIR_MUL &&
       x->op != AIR_AND && x->op != AIR_OR && x->op != AIR_XOR) ||
      air_int_width(x->type) != 64 ||
      air_int_width(f->v[x->a].type) != 64 || air_int_width(f->v[x->b].type) != 64 ||
      z->op != AIR_ZEXT || z->aux != 4 || z->a != op_id || air_int_width(z->type) != 64)
    return 0;
  for (unsigned j = op_id + 1; j < ext; ++j) {
    if (!a->last[j]) continue;
    const AirValue *u = &f->v[j];
    int n = air_arity(u->op);
    if (n < 0 || u->op == AIR_CALL || u->op == AIR_RAW_ASM ||
        (n >= 1 && u->a == op_id) || (n >= 2 && u->b == op_id) || (n == 3 && u->c == op_id))
      return 0;
  }
  return 1;
}

enum { X64_MASK_BYTE_FRAME = -10 };

static int x64g_label_shape(const AirFunction *, const X64Layout *, int);

static void x64_plan_masked_branches(const AirFunction *f, AirAllocation *a,
                                     const X64Layout *L, int classic, int certified_labels) {
  int allow_label_mask = (f->x64_select & AIR_X64_SELECT_LABEL_MASK) != 0 ||
      ((f->x64_debug || f->x64_cfi) && L->holes && L->holes->residency &&
       (f->x64_opt_flags & AIR_X64_OPT_GLOBAL_REGALLOC) && f->heavy_opt);
  if (f->nasms && (!allow_label_mask || AIR_X64_WIN64 ||
      classic || L->opaque_asm || L->abi.explicit_profile || f->npins || f->has_setjmp ||
      f->x64_gnu_setjmp || f->bc_fail_fn)) return;
  for (unsigned k = 0; k < f->nb; k++) {
    const AirBlock *b = &f->block[k];
    AirMaskedBranch p;
    if (!air_match_masked_branch_data(f, a, b, &p)) continue;
    if (f->nasms) {
      /* Sink only a literal AND into one register TEST. No reordering or
       * elision of the operand load, no change to physical labels, and no
       * dependence on guessed liveness at an indirect target. Check the
       * verified marker shape once, only after finding a plausible site. */
      if (!p.literal || p.mask > UINT32_MAX) continue;
      if (!certified_labels && !(certified_labels = x64g_label_shape(f,L,0))) return;
      air_select_masked_branch(a, b, p);
      continue;
    }
    const AirValue *load = &f->v[p.a];
    int memory = p.literal && p.mask <= UINT8_MAX && load->op == AIR_LOAD &&
        (load->aux == 1 || load->aux == (1|16)) &&
        p.and_id-p.a <= 12 && a->last[p.a] == p.and_id+1 &&
        f->v[load->a].op == AIR_FRAME_ADDR &&
        a->spill[load->a] == AIR_FRAME_FOLDED;
    /* Don't change access width or move the read across real operations.
     * A value still available in a register uses the ordinary TEST path. */
    if (memory) {
      int64_t off=(int64_t)f->v[load->a].imm;
      memory=off<0 && off>=-(int64_t)f->frame_size &&
             f->frame_size<=0x100000 && f->extra_frame<=0x100000;
      for (unsigned j=p.a+1; memory && j<p.and_id; j++)
        if ((a->last[j] && f->v[j].op != AIR_IMM && f->v[j].op != AIR_NOP) ||
            air_has_side_effect(f->v[j].op))
          memory=0;
    }
    air_select_masked_branch(a, b, p);
    if (memory) {
      a->last[p.a]=0;
      a->spill[p.a]=X64_MASK_BYTE_FRAME;
    }
  }
}

/* The safe parallel move path uses dedicated scratch registers. Only
 * register-only integer calls qualify; Win64 variadics stay on their
 * existing path, and SysV variadics keep their register count protocol. */
static inline int x64_parallel_call_ok(const AirFunction *f, const X64Layout *L,
                                       const AirCall *c) {
  if (f->npins || L->opaque_asm || (c->is_vararg && (AIR_X64_WIN64 || c->x64_ms_abi || c->x64_tls_gd)) ||
      c->nargs > x64_abi.n_arg_gprs)
    return 0;
  /* Input parallel moves do not depend on the result being scalar. For
   * an ordinary SysV two-lane result, use the same mover and then run
   * the common ABI result delivery (spill normally, or forward). */
  if(c->sysv_ret_abi && (AIR_X64_WIN64 || air_x87_result_slots(c->sysv_ret_abi) ||
      c->sysv_ret_abi>=16 || !(c->sysv_ret_abi>>2) ||
      c->is_vararg || c->x64_ms_abi || c->x64_tls_gd || c->x64_preserve_none ||
      c->musttail || c->is_sibling_tail || L->abi.explicit_profile ||
      !air_function_feature_enabled(f,AIR_OPT_FEATURE_X64_ABI_TRANSFER)))return 0;
  for (unsigned j = 0; j < c->nargs; j++)
    if (f->call_args[c->arg_start + j].is_f64 || f->call_args[c->arg_start+j].on_stack.size) return 0;
  return 1;
}

/* This is the ordinary call mover, after special ABI/TLS dispatch. A
 * legal register-only argument pack is not proof this mover is selected.
 * The Win64 backend has no foreign-MS arm: retain its original behavior. */
static inline int x64_ordinary_call_pack(const AirCall *c,int tail){
  return !tail&&!c->x64_preserve_none&&!c->x64_tls_gd&&(AIR_X64_WIN64||!c->x64_ms_abi);
}

/* Soft preference only. The half-open last-use index identifies at most one
 * call to inspect; confirm the SSA id is really its argument (not the callee).
 * Use only the scalar SysV path whose parallel mover skips identity moves.
 * A repeated argument can eliminate one move, so prefer its first position. */
static inline int x64_outgoing_arg_reg(const AirFunction *f, const AirAllocation *a,
                                        const X64Layout *L, unsigned id) {
  unsigned end = a->last[id];
  if (AIR_X64_WIN64 ||
      L->abi.explicit_profile || L->classic_pop || !end || end > f->nv ||
      f->v[end - 1].op != AIR_CALL)
    return -1;
  const AirCall *c = &f->calls[f->v[end - 1].aux];
  if (c->x64_ms_abi || c->x64_tls_gd || c->is_vararg || c->is_sibling_tail ||
      c->nargs > L->abi.n_int_args || !x64_parallel_call_ok(f, L, c))
    return -1;
  for (unsigned j = 0; j < c->nargs; j++)
    if (f->call_args[c->arg_start + j].val == id) return L->abi.int_args[j];
  /* Indirect callee: avoid stealing arg0 (%rdi) from the call's arguments. */
  if (!c->is_short && f->v[end - 1].a == id)
    return c->nargs < L->abi.n_int_args ? L->abi.int_args[L->abi.n_int_args - 1] : 10;
  return -1;
}

static inline int x64_outgoing_arg_hint(const AirFunction *f, const AirAllocation *a,
                                        const X64Layout *L, unsigned id) {
  return (f->x64_opt_flags & AIR_X64_OPT_CALL_AFFINITY)
      ? x64_outgoing_arg_reg(f, a, L, id) : -1;
}

#include "x64_region_freq.h"
#include "pass_state.h"

/* Compute per-block loop nesting depth using CFG/dominance natural-loop
 * analysis so innermost hot loops outweigh outer loops (1 / 8 / 64 / 512 /
 * 4096) without inflating acyclic backward block indices. When PGO block
 * counts are attached, those take precedence. Only ranks already-valid
 * AirVar candidates. */
static int x64_loop_slot_weights_ps(const AirFunction *f, const AirAllocation *a,
                                    int *weights, AirPassState *ps) {
  uint8_t *depth = NULL;
  const AirLoopInfo *li = NULL;
  if (!f->block_counts) {
    if (ps && ps->f == f) {
      li = air_ps_loops(ps);
      if (!li) return 0;
      if (!li->nloops && !li->has_irreducible) return 0;
    } else {
      depth = air_loop_depths_for_fn(f, 6u);
      if (!depth) return 0;
      unsigned k = 0;
      while (k < f->nb && !depth[k]) ++k;
      if (k == f->nb) {
        free(depth);
        return 0;
      }
    }
  }
  if (f->block_counts && f->x64_opt_stats) f->x64_opt_stats->pgo_loop_weighted = 1;
  memset(weights, 0, (size_t)f->nvars * sizeof *weights);
  for (unsigned k = 0; k < f->nb; k++) {
    uint32_t pw;
    if (f->block_counts) pw = f->block_counts[k];
    else {
      unsigned d = li ? air_ps_loop_depth(li, k, 6u) : (depth ? depth[k] : 0u);
      pw = 1u << (3u * (d > 4u ? 4u : d));
    }
    int weight = pw > (uint32_t)INT_MAX ? INT_MAX : (int)pw;
    const AirBlock *b = &f->block[k];
    for (unsigned i = b->start; i < b->end; i++) {
      const AirValue *v = &f->v[i];
      if (a->last[i] && (v->op == AIR_VGET || v->op == AIR_VSET))
        weights[v->imm] = weights[v->imm] > INT_MAX - weight ? INT_MAX : weights[v->imm] + weight;
    }
  }
  free(depth);
  return 1;
}

static inline int x64_loop_slot_weights(const AirFunction *f, const AirAllocation *a,
                                        int *weights) {
  return x64_loop_slot_weights_ps(f, a, weights, NULL);
}

static int x64_promoted_frame_reg(const AirFunction *f, const X64Layout *L,
                                  unsigned id) {
  if (!L->registered_frame_slots || f->v[id].op != AIR_FRAME_ADDR) return -1;
  int64_t off = (int64_t)f->v[id].imm;
  int slot = L->n_frame_slots
      ? x64_frame_slot_sparse(L->frame_slot_offs, L->n_frame_slots, off)
      : x64_frame_slot(f, off);
  return slot >= 0 && (L->registered_frame_slots & (UINT64_C(1) << (unsigned)slot))
      ? L->frame_regs[slot] : -1;
}



/* Cost in emitted instructions to recompute value i at a use, or zero when it
 * is not a rematerialization candidate. Keep this to one flag-preserving
 * instruction: a spill costs one store plus one load per use, so a single-use
 * leaf is already profitable while a two-instruction chain is not. */
static unsigned x64_remat_cost(const AirFunction *f, unsigned i) {
  const AirValue *v = &f->v[i];
  if (air_is_float_type(v->type)) return 0;
  switch (v->op) {
  case AIR_FRAME_ADDR:
  case AIR_DATA_ADDR:
  case AIR_SHORT_ADDR:
  case AIR_LADDR:
  case AIR_X64_ABS_ADDR32:
    return v->symbol_kind == AIR_SYMBOL_NONE ? 1u : 0u;
  case AIR_PIN_ADDR:
    /* PIN_SET updates the pin's home cell; an old snapshot cannot be
       reconstructed from the current register. */
    for (unsigned j = 0; j < f->nv; j++)
      if (f->v[j].op == AIR_PIN_SET) return 0;
    return 1;
  default:
    return 0;
  }
}

/* Uses whose emission path reads a->spill directly, or emits the value twice,
 * so a recomputation marker would be mis-handled there. */
static int x64_remat_blocked(const AirFunction *f, unsigned i) {
  for (unsigned k = 0; k < f->nb; k++)
    if (f->block[k].exit == AIR_SWITCH && f->block[k].result == i)
      return 1; /* switch terminators are emitted once for layout and again for fixups */
  for (unsigned j = 0; j < f->nv; j++)
    if (f->v[j].op == AIR_CALL && f->v[j].a == i)
      return 1; /* indirect call staging inspects the spill slot directly */
  return 0;
}

static int x64_remat_eligible(const AirFunction *f, const AirAllocation *a,
                              unsigned i) {
  return (f->x64_opt_flags & AIR_X64_OPT_REMAT) && a->spill[i] == -1 &&
         x64_remat_cost(f, i) && !x64_remat_blocked(f, i);
}

/* Safe rematerialization of provably unchanged scalar AIR_LOADs.
 * Admits frame-base loads ([rbp+disp]) and stable register-resident AirVar-base
 * loads ([var_reg+disp]) whose loaded memory and address register are provably
 * unmodified throughout [i, a->last[i]). Preserves EFLAGS on re-emission.
 * When disp_out is NULL (planning before frame finalization), frame_base_disp
 * is not read; at emission time disp_out receives the final displacement. */
static int x64_remat_load_plan(const AirFunction *f, const AirAllocation *a,
                               const X64Layout *L, unsigned i,
                               unsigned *base_reg_out, int32_t *disp_out) {
  if (!f || !a || !L || i >= f->nv || !a->last || !a->var_reg) return 0;
  const AirValue *v = &f->v[i];
  if (v->op != AIR_LOAD || v->type == AIR_SVEC ||
      air_mem_is_volatile(v) || air_mem_has_unknown_mode(v))
    return 0;
  unsigned width = (unsigned)v->aux & 0xfu;
  int is_fp = (v->aux >> 5) & 1;
  if (is_fp) {
    if (!air_is_float_type(v->type) || width != (v->type == AIR_F32 ? 4u : 8u))
      return 0;
  } else {
    if (air_is_float_type(v->type) ||
        (width != 1u && width != 2u && width != 4u && width != 8u))
      return 0;
  }
  if (x64_promoted_frame_reg(f, L, v->a) >= 0) return 0;

  unsigned end = a->last[i];
  if (end <= i + 1u || end - i > 256u) return 0;
  /* Locate owning block via binary search so checks stay strictly block-local. */
  unsigned lo = 0, hi = f->nb;
  while (lo + 1u < hi) {
    unsigned mid = (lo + hi) / 2u;
    if (f->block[mid].start <= i) lo = mid;
    else hi = mid;
  }
  const AirBlock *b = &f->block[lo];
  if (i < b->start || i >= b->end || end > b->end + 1u) return 0;
  unsigned scan_end = end < b->end ? end : b->end;

  /* Determine stable base register and displacement. */
  unsigned base_reg = 0;
  unsigned base_id = 0;
  unsigned var_idx = 0;
  int32_t disp = 0;
  int is_frame = 0;
  int64_t frame_off = 0;
  const X64AddrPlan *ap = L->n_addr_plans ? x64_addr_plan_at(L, i, 0) : NULL;
  if (ap && !ap->is_lea) {
    if (ap->index != X64_ADDR_NONE) return 0;
    if (ap->base == X64_ADDR_FRAME_BASE) {
      is_frame = 1;
      frame_off = (int64_t)ap->disp;
      base_reg = 5; /* rbp */
    } else if (ap->base >= b->start && ap->base < i) {
      base_id = ap->base;
      const AirValue *bv = &f->v[base_id];
      if (bv->op != AIR_VGET || bv->aux || bv->imm >= f->nvars ||
          air_is_xmm_type(f->vars[bv->imm].type) || a->var_reg[bv->imm] < 0)
        return 0;
      var_idx = (unsigned)bv->imm;
      base_reg = (unsigned)a->var_reg[var_idx];
      disp = ap->disp;
    } else {
      return 0;
    }
  } else if (v->a < f->nv && f->v[v->a].op == AIR_FRAME_ADDR) {
    is_frame = 1;
    frame_off = (int64_t)f->v[v->a].imm;
    base_reg = 5; /* rbp */
  } else if (v->a < f->nv && a->spill[v->a] == X64_DISP_ADDRESS) {
    if (!x64_displaced_address(f, v->a, &base_id, &disp) ||
        base_id < b->start || base_id >= i)
      return 0;
    const AirValue *bv = &f->v[base_id];
    if (bv->op != AIR_VGET || bv->aux || bv->imm >= f->nvars ||
        air_is_xmm_type(f->vars[bv->imm].type) || a->var_reg[bv->imm] < 0)
      return 0;
    var_idx = (unsigned)bv->imm;
    base_reg = (unsigned)a->var_reg[var_idx];
  } else if (v->a >= b->start && v->a < i) {
    base_id = v->a;
    const AirValue *bv = &f->v[base_id];
    if (bv->op != AIR_VGET || bv->aux || bv->imm >= f->nvars ||
        air_is_xmm_type(f->vars[bv->imm].type) || a->var_reg[bv->imm] < 0)
      return 0;
    var_idx = (unsigned)bv->imm;
    base_reg = (unsigned)a->var_reg[var_idx];
    disp = 0;
  } else {
    return 0;
  }

  if (is_frame) {
    if (frame_off < -(int64_t)f->frame_size || frame_off > 0 || frame_off < -0x40000000LL)
      return 0;
    if (disp_out) {
      int64_t fd = (int64_t)L->frame_base_disp + frame_off;
      if (fd < INT32_MIN || fd > INT32_MAX) return 0;
      disp = (int32_t)fd;
    }
  } else {
    if (base_reg >= 16 || base_reg == 4 || base_reg == 5 ||
        base_reg == L->tmp0 || base_reg == L->tmp1 || base_reg == L->tmp2)
      return 0;
    /* Verify base_reg is unmodified across (base_id, scan_end).
     * Never skip !a->last[j]: AIR_VSET, AIR_CALL, AIR_STORE have last[j]==0. */
    for (unsigned j = base_id + 1u; j < scan_end; ++j) {
      const AirValue *u = &f->v[j];
      switch (u->op) {
      case AIR_VSET:
        if (u->imm == var_idx ||
            (u->imm < f->nvars && !air_is_xmm_type(f->vars[u->imm].type) &&
             a->var_reg[u->imm] == (int)base_reg))
          return 0;
        break;
      case AIR_PIN_SET:
        if ((unsigned)u->aux == base_reg) return 0;
        break;
      case AIR_SDIV: case AIR_UDIV: case AIR_SMOD: case AIR_UMOD: case AIR_UMULHI:
        if (AIR_X64_WORD_DIV_FIXED_MASK & (1u << base_reg)) return 0;
        break;
      case AIR_SHL: case AIR_SHR: case AIR_SAR:
        if (base_reg == 1 && (u->b >= f->nv || f->v[u->b].op != AIR_IMM))
          return 0;
        break;
      case AIR_CALL: case AIR_BOUNDS_CHECK: case AIR_RAW_ASM:
      case AIR_MEMCPY_SMALL: case AIR_MEMSET_SMALL: case AIR_MEMCMP_SMALL:
      case AIR_MEMCHR: case AIR_STRLEN:
      case AIR_BYTE_XLAT: case AIR_BYTE_SCAN_LUT: case AIR_CUSE: case AIR_STRCPY: case AIR_BLIT_KEY8:
        return 0;
      default:
        break;
      }
    }
  }

  /* Strict allowlist: verify no intervening store, call, atomic, or barrier in
   * (i, scan_end). Never skip !a->last[j]: stores/calls/vsets have last[j]==0. */
  for (unsigned j = i + 1u; j < scan_end; ++j) {
    const AirValue *u = &f->v[j];
    switch (u->op) {
    case AIR_NOP: case AIR_ARG: case AIR_IMM: case AIR_COPY: case AIR_VGET:
    case AIR_FRAME_ADDR: case AIR_PIN_GET: case AIR_PIN_ADDR:
    case AIR_DATA_ADDR: case AIR_SHORT_ADDR: case AIR_LADDR: case AIR_X64_ABS_ADDR32:
    case AIR_ZERO: case AIR_NEG: case AIR_BNOT: case AIR_SEXT: case AIR_ZEXT:
    case AIR_ADD: case AIR_SUB: case AIR_MUL: case AIR_UMULHI:
    case AIR_SDIV: case AIR_UDIV: case AIR_SMOD: case AIR_UMOD:
    case AIR_AND: case AIR_OR: case AIR_XOR: case AIR_SHL: case AIR_SHR: case AIR_SAR:
    case AIR_ICMP: case AIR_SELECT:
    case AIR_FADD: case AIR_FSUB: case AIR_FMUL: case AIR_FDIV:
    case AIR_FNEG: case AIR_FABS: case AIR_FSQRT: case AIR_FCMP:
    case AIR_I2F: case AIR_U2F: case AIR_F2I: case AIR_F2U:
    case AIR_BITCAST_I2F: case AIR_BITCAST_F2I: case AIR_FCONVERT: case AIR_FMA:
    case AIR_X64_CTZ: case AIR_X64_BSR32: case AIR_X64_BSR64: case AIR_X64_TZCNT:
    case AIR_X64_BMI: case AIR_X64_CRC32: case AIR_X64_ROR_IMM:
    case AIR_V128_LOAD: case AIR_V128_BIN_RR: case AIR_V128_LANE_RR:
    case AIR_V128_SPLAT_RR: case AIR_V256_FMADD_RR: case AIR_VEC_CMP_MASK:
    case AIR_PREFETCH: case AIR_VSET:
      break;
    case AIR_LOAD:
      if (air_mem_is_volatile(u)) return 0;
      break;
    case AIR_STORE:
      if (is_frame && f->cir_frame_private && !f->has_setjmp &&
          !f->nasms && !f->npins && !air_mem_is_volatile(u) &&
          u->a < f->nv && f->v[u->a].op == AIR_FRAME_ADDR) {
        int64_t so = (int64_t)f->v[u->a].imm;
        unsigned sw = (unsigned)u->aux & 0xfu;
        if (sw && (so + (int64_t)sw <= frame_off || frame_off + (int64_t)width <= so))
          break; /* provably disjoint private frame store */
      }
      return 0;
    default:
      return 0;
    }
  }
  if (base_reg_out) *base_reg_out = base_reg;
  if (disp_out) *disp_out = disp;
  return 1;
}

/* A snapshot live through a call needs the same full-width storage as
 * a pressure spill. Slot indices are in eight-byte units. */
static inline unsigned x64_spill_words(const AirValue *v) {
  return v->type == AIR_SVEC ? air_val_vec_bytes(v) / 8u : 1u;
}

/* Exact register clobber bitmask at call instruction `call_pos` (0..15).
 * When IPRA metadata is attached for a TU-internal SysV callee, returns the
 * union of the callee's physical clobbers and the call site's own outgoing
 * ABI argument/return registers; otherwise returns full conservative ABI
 * clobbers (~cs_mask for GPR, 0xffffu for XMM). */
static inline unsigned x64_call_clob_mask(const AirFunction *f, unsigned call_pos,
                                          int is_fpr, unsigned cs_mask) {
#if AIR_X64_WIN64
  (void)f; (void)call_pos;
  return is_fpr ? 0xffffu : (~cs_mask & 0xffffu);
#else
  if (!f || call_pos >= f->nv || f->v[call_pos].op != AIR_CALL || !f->calls ||
      (unsigned)f->v[call_pos].aux >= f->ncalls)
    return is_fpr ? 0xffffu : (~cs_mask & 0xffffu);
  const AirCall *c = &f->calls[(unsigned)f->v[call_pos].aux];
  if (!c->ipra_valid || c->x64_tls_gd || c->x64_ms_abi || c->x64_preserve_none || c->is_vararg ||
      f->v[call_pos].type == AIR_SVEC)
    return is_fpr ? 0xffffu : (~cs_mask & 0xffffu);
  static const uint8_t sysv_int_args[6] = {7, 6, 2, 1, 8, 9};
  unsigned mask = is_fpr ? (unsigned)c->ipra_clob_xmm : (unsigned)c->ipra_clob_gpr;
  unsigned gi = 0, xi = 0;
  for (unsigned q = 0; q < c->nargs; q++) {
    unsigned av = f->call_args[c->arg_start + q].val;
    if (av >= f->nv) return is_fpr ? 0xffffu : (~cs_mask & 0xffffu);
    AirType at = f->v[av].type;
    if (at == AIR_SVEC) return is_fpr ? 0xffffu : (~cs_mask & 0xffffu);
    if (air_is_xmm_type(at)) {
      if (xi < 8u && is_fpr) mask |= 1u << xi;
      xi++;
    } else {
      if (gi < 6u && !is_fpr) mask |= 1u << sysv_int_args[gi];
      gi++;
    }
  }
  if (!is_fpr) {
    mask |= 1u << 0; /* rax return */
    if (c->sysv_ret_abi) mask |= 1u << 2; /* rdx second eightbyte */
    mask &= ~cs_mask;
  } else {
    if (c->ret_f64 || c->sysv_ret_abi) mask |= (1u << 0) | (1u << 1);
  }
  return mask & 0xffffu;
#endif
}

/* Compute exact conservative physical clobber bitmasks for a compiled SysV
 * function so TU callers can perform interprocedural register allocation. */
static inline void x64_compute_clobbers(AirFunction *f, const AirAllocation *a,
                                        const X64Layout *L) {
  f->x64_clob_valid = 0;
  f->x64_clob_gpr = 0xffffu;
  f->x64_clob_xmm = 0xffffu;
#if AIR_X64_WIN64
  (void)a; (void)L;
  return;
#else
  if (!f || !a || !L) return;
  if (f->nasms || f->npins || f->has_setjmp || f->x64_gnu_setjmp ||
      f->is_vararg || f->bc_fail_fn || L->abi.explicit_profile ||
      L->dynamic_stack || L->va_base_disp)
    return;
  unsigned gpr = (1u << L->tmp0) | (1u << L->tmp1) | (1u << L->tmp2) | (1u << 0);
  unsigned xmm = 0;
  if (f->sysv_ret_abi) {
    gpr |= 1u << 2;
    xmm |= (1u << 0) | (1u << 1);
  }
  if (f->ret_f64) xmm |= 1u << 0;
  int touches_fp = f->ret_f64 || f->sysv_ret_abi != 0;
  int touches_ymm = 0;
  for (unsigned j = 0; j < f->argc; j++) {
    if (f->param_f64 && f->param_f64[j]) touches_fp = 1;
  }
  for (unsigned i = 0; i < f->nv; i++) {
    const AirValue *v = &f->v[i];
    if (air_is_xmm_type(v->type) || air_is_float_type(v->type)) touches_fp = 1;
    if (v->type == AIR_SVEC && air_val_vec_bytes(v) >= 32u) touches_ymm = 1;
    switch (v->op) {
    case AIR_CALL: {
      if (!f->calls || (unsigned)v->aux >= f->ncalls) return;
      const AirCall *c = &f->calls[(unsigned)v->aux];
      if (!c->ipra_valid || c->x64_tls_gd || c->x64_ms_abi || c->is_vararg)
        return;
      gpr |= x64_call_clob_mask(f, i, 0, 0);
      xmm |= x64_call_clob_mask(f, i, 1, 0);
      break;
    }
    case AIR_BOUNDS_CHECK: case AIR_RAW_ASM:
    case AIR_MEMCPY_SMALL: case AIR_MEMSET_SMALL: case AIR_MEMCMP_SMALL:
    case AIR_MEMCHR: case AIR_STRLEN: case AIR_SYSV_VA_START:
    case AIR_BYTE_XLAT: case AIR_BYTE_SCAN_LUT: case AIR_GF2P8AFFINE:
    case AIR_CLMUL: case AIR_CUSE: case AIR_STRCPY: case AIR_BLIT_KEY8:
    case AIR_STACK_SAVE: case AIR_STACK_RESTORE: case AIR_STACK_ALLOC:
      return;
    case AIR_SDIV: case AIR_UDIV: case AIR_SMOD: case AIR_UMOD: case AIR_UMULHI:
      gpr |= AIR_X64_WORD_DIV_FIXED_MASK;
      break;
    case AIR_SHL: case AIR_SHR: case AIR_SAR:
      if (v->b < f->nv && f->v[v->b].op != AIR_IMM) gpr |= 1u << 1;
      break;
    case AIR_FCMP: case AIR_I2F: case AIR_U2F: case AIR_F2I: case AIR_F2U:
    case AIR_BITCAST_I2F: case AIR_BITCAST_F2I: case AIR_FCONVERT: case AIR_FMA:
    case AIR_V128_LOAD: case AIR_V128_STORE: case AIR_V128_BIN_RR:
    case AIR_V128_LANE_RR: case AIR_V128_SPLAT_RR: case AIR_V256_FMADD_RR:
    case AIR_VEC_CMP_MASK: case AIR_V128_BIN_MEM: case AIR_V128_LANE_MEM:
    case AIR_V256_LANE_MEM: case AIR_V128_FMA_ACCUM_MEM:
    case AIR_X64_V128_CMP: case AIR_X64_V128_MOVEMASK: case AIR_X64_V128_SHR_BYTES:
    case AIR_X64_V128_MOVNTDQ: case AIR_X64_V256_CMP: case AIR_X64_V256_MOVEMASK:
      touches_fp = 1;
      break;
    case AIR_STORE:
      if ((v->aux >> 5) & 1) touches_fp = 1;
      break;
    default:
      if (air_is_f80_semantic(v->op) || air_is_i128_semantic(v->op)) return;
      break;
    }
    if (a->reg && a->reg[i] >= 0 && a->reg[i] < 16) {
      if (air_is_xmm_type(v->type)) xmm |= 1u << (unsigned)a->reg[i];
      else gpr |= 1u << (unsigned)a->reg[i];
    }
    if (a->seg_off && a->segments) {
      for (unsigned si = a->seg_off[i]; si < a->seg_off[i + 1u]; si++) {
        int sr = a->segments[si].reg;
        if (sr >= 0 && sr < 16) {
          if (air_is_xmm_type(v->type)) xmm |= 1u << (unsigned)sr;
          else gpr |= 1u << (unsigned)sr;
        }
      }
    }
    if (a->move_off && a->seg_moves) {
      for (unsigned mi = a->move_off[i]; mi < a->move_off[i + 1u]; mi++) {
        int mr = a->seg_moves[mi].reg;
        if (mr >= 0 && mr < 16) {
          if (air_is_xmm_type(f->v[a->seg_moves[mi].value].type)) xmm |= 1u << (unsigned)mr;
          else gpr |= 1u << (unsigned)mr;
        }
      }
    }
  }
  for (unsigned v = 0; v < f->nvars && a->var_reg; v++) {
    int vr = a->var_reg[v];
    if (vr >= 0 && vr < 16) {
      if (air_is_xmm_type(f->vars[v].type)) { xmm |= 1u << (unsigned)vr; touches_fp = 1; }
      else gpr |= 1u << (unsigned)vr;
    }
    if (air_var_vec_bytes(&f->vars[v]) >= 32u) touches_ymm = 1;
  }
  for (unsigned slot = 0; slot < X64_FRAME_WORDS; slot++) {
    if (L->registered_frame_slots & (UINT64_C(1) << slot))
      gpr |= 1u << L->frame_regs[slot];
  }
  if (L->holes && L->holes->residency) {
    const X64RaBinding *r = L->holes->residency;
    for (unsigned j = 0; j < r->used; j++) {
      X64RaPlace d = r->steps[j].dst;
      if (d.kind == X64_RA_GPR && d.id < 16) gpr |= 1u << (unsigned)d.id;
      else if (d.kind == X64_RA_XMM && d.id < 16) {
        xmm |= 1u << (unsigned)d.id;
        touches_fp = 1;
        if (d.width >= 32u) touches_ymm = 1;
      }
    }
  }
  if (touches_fp) xmm |= (1u << x64_xmm_tmp0) | (1u << x64_xmm_tmp1);
  if (touches_ymm) xmm = 0xffffu;
  /* Subtract registers genuinely saved and restored by prologue/epilogue. */
  for (int i = 0; i < L->n_saved_gprs; i++)
    gpr &= ~(1u << (unsigned)L->saved_gpr_list[i]);
  for (int i = 0; i < L->n_saved_xmms; i++)
    xmm &= ~(1u << (unsigned)L->saved_xmm_list[i]);
  gpr &= ~((1u << 4) | (1u << 5)); /* rsp/rbp always preserved */
  /* Defensive invariant: no SysV callee-saved GPR may appear clobbered. */
  if (gpr & ((1u << 3) | (1u << 12) | (1u << 13) | (1u << 14) | (1u << 15)))
    return;
  f->x64_clob_gpr = (uint16_t)(gpr & 0xffffu);
  f->x64_clob_xmm = (uint16_t)(xmm & 0xffffu);
  f->x64_clob_valid = 1;
#endif
}
static int x64_temp_slot(unsigned *slots, const AirValue *v) {
  unsigned n = x64_spill_words(v);
  *slots = (*slots + n - 1) & ~(n - 1);
  int slot = (int)*slots;
  *slots += n;
  return slot;
}

static inline unsigned x64g_lower_bound(const unsigned *v, unsigned n, unsigned key) {
  unsigned lo = 0, hi = n;
  while (lo < hi) {
    unsigned mid = lo + ((hi - lo) >> 1);
    if (v[mid] < key) lo = mid + 1;
    else hi = mid;
  }
  return lo;
}

static inline int x64g_skip_value(const AirFunction *f, const AirAllocation *a, unsigned i) {
  const AirValue *v = &f->v[i];
  if (a->spill[i] < -1) return 1; /* folded frame address or fused comparison */
  if (!a->last[i]) return 1;
  switch (v->op) {
  case AIR_IMM: case AIR_NOP: case AIR_VSET: case AIR_PIN_SET: case AIR_STORE:
  case AIR_V128_STORE: case AIR_MEMCPY_SMALL: case AIR_MEMSET_SMALL: case AIR_BOUNDS_CHECK:
  case AIR_RAW_ASM: case AIR_PREFETCH: case AIR_X64_PAUSE: case AIR_X64_V128_MOVNTDQ:
    return 1;
  case AIR_ATOMIC_RMW:
    return a->last[i] == i + 1 && air_rmw_op_valid(air_rmw_decode(v->aux).op);
  default:
    return 0;
  }
}

static int x64g_label_records_after_valid(const AirFunction *f, const X64Layout *L,
                                          int require_graph_mark) {
  if (!f->nasms || !f->asms || L->opaque_asm) return 0;
  for (unsigned j = 0; j < f->nasms; j++) {
    const AirRawAsm *m = &f->asms[j];
    if (!air_x64_elf_label(m) || m->reloc_start != j || m->contract ||
        m->memory || m->flags_read || m->flags_written || m->gpr_inputs ||
        m->gpr_outputs || m->gpr_clobbers || m->fpr_clobbers ||
        m->gpr_pinned || m->fpr_pinned) return 0;
  }
  unsigned labels = 0;
  for (unsigned k = 0; k < f->nb; k++) {
    const AirBlock *b = &f->block[k];
    for (unsigned i = b->start; i < b->end; i++) {
      if (f->v[i].op == AIR_RAW_ASM) {
        if (i != b->start || (require_graph_mark && f->v[i].imm != AIR_X64_GRAPH_LABEL_MARK &&
                              f->v[i].imm != AIR_X64_CLOSED_GRAPH_LABEL_MARK)) return 0;
        labels++;
      }
    }
  }
  return labels == f->nasms;
}

static int x64g_label_shape(const AirFunction *f, const X64Layout *L,
                            int require_graph_mark) {
  return f->nasms && f->asms && !L->opaque_asm && air_valid(f) &&
         x64g_label_records_after_valid(f, L, require_graph_mark);
}

/* Address plans replace the corresponding input (both inputs for LEA).
 * Count the base and index where the machine consumes them. */
static inline unsigned x64_machine_inputs(const AirValue *v, const X64Layout *L,
                                          unsigned i, unsigned ids[5]) {
  int n = air_arity(v->op);
  unsigned count = 0;
  const X64AddrPlan *p = L && L->n_addr_plans ? x64_addr_plan_at(L, i, 0) : NULL;
  if (p) {
    ids[count++] = p->base;
    ids[count++] = p->index;
    if (p->is_lea) return count;
  } else if (n >= 1) ids[count++] = v->a;
  if (n >= 2) {
    p = v->op == AIR_MEMCPY_SMALL && L && L->n_addr_plans ? x64_addr_plan_at(L, i, 1) : NULL;
    if (p) {
      ids[count++] = p->base;
      ids[count++] = p->index;
    } else ids[count++] = v->b;
  }
  if (n == 3) ids[count++] = v->c;
  return count;
}

static inline int x64_global_arg_remat(const AirFunction *f, const AirAllocation *a,
                                         const X64Layout *L, unsigned blk, unsigned id) {
  unsigned end = a->last[id];
  if (!end || end > f->block[blk].end || f->v[end - 1].op != AIR_CALL ||
      !a->block_flags || blk >= a->bcap || !(a->block_flags[blk] & AIR_BLK_VALID) ||
      !a->uses || a->uses[id] != 1) return 0;
  const AirValue *v = &f->v[end - 1];
  const AirCall *c = &f->calls[v->aux];
  if (c->x64_ms_abi || c->x64_tls_gd || c->sysv_ret_abi || c->is_sibling_tail ||
      c->has_vargc_val || (!c->is_short && v->a == id) ||
      c->nargs > AIR_X64_MAX_GPR_ARGS + AIR_X64_MAX_XMM_ARGS)
    return 0;
  unsigned gpr = 0;
  int found = 0;
  for (unsigned j = 0; j < c->nargs; j++) {
    const AirCallArg *arg = &f->call_args[c->arg_start + j];
    if (arg->on_stack.size || arg->is_f64 == AIR_ARG_XMM128) return 0;
    if (arg->val == id) {
      if (arg->is_f64 || gpr >= L->abi.n_int_args) return 0;
      found = 1;
    }
    if (!arg->is_f64) gpr++;
  }
  return found;
}

#include "x64_var_homes.h"

static inline int x64_verify_allocation(const AirFunction *f,
                                        const AirAllocation *a,
                                        const X64Layout *L);

static inline int x64_terminal_cmp(const AirFunction *,const AirAllocation *,const AirBlock *);

static int x64_allocate_mode(const AirFunction *f, AirAllocation *a,
                              X64Layout *L, X64ArgScratch *scratch, int classic,
                              const int *assigned, unsigned nassigned, X64Holes *holes) {
  air_allocation_segments_dispose(a);
  struct AirPassState *saved_ps = L->ps;
  memset(L, 0, sizeof *L);
  L->ps = saved_ps;
  L->addr_plans = L->addr_plans_inline;
  L->addr_plans_cap = X64_ADDR_PLAN_INLINE;
  L->holes = holes;
  X64RaBinding *res=holes?holes->residency:NULL;
  x64_abi_view_init(f, &L->abi);
  if (!AIR_X64_WIN64 && !classic && !assigned && !f->abi_profile && !L->abi.explicit_profile &&
      f->is_aot && (f->x64_opt_flags & AIR_X64_OPT_AGGRESSIVE_AOT) &&
      !f->is_vararg && !f->sysv_ret_abi && !f->ret_f64 && !f->npins && !f->nasms &&
      !f->has_setjmp && !f->x64_gnu_setjmp && !f->x64_cfi && !f->x64_debug && !f->bc_fail_fn) {
    L->void_return=(uint8_t)(air_function_feature_enabled(f,AIR_OPT_FEATURE_VOID_RETURN)&&f->c_void_result==1);
    L->narrow_store_load=(uint8_t)air_function_feature_enabled(f,AIR_OPT_FEATURE_NARROW_STORE_LOAD);
  }
  if (classic) {
    /* Only the bounded classic-I64 definition capture calls this mode.
     * Ordinary C/HolyC entry and call lowering stay under the native profile. */
    static const AirX64StackPolicy policy = {
      AIR_X64_WORD_BYTES, AIR_X64_WORD_BYTES, 0, 0, 32760, AIR_X64_STACK_CALLEE_FIXED,
    };
    AirX64StackPop pop;
    if (AIR_X64_WIN64 || f->argc > 8 || f->is_vararg || f->ret_f64 ||
        f->param_stack || f->sysv_ret_abi || f->ncalls || f->nasms || f->npins ||
        !air_x64_stack_pop(&policy, (uint64_t)f->argc*AIR_X64_WORD_BYTES, false, &pop))
      return 0;
    for (unsigned i = 0; i < f->argc; ++i)
      if (f->param_f64[i]) return 0;
    L->classic_pop = pop.callee_bytes;
  }
  if (!x64_pick_temps(f, L)) return 0;
  /* Keep labels as local scheduling barriers. Only their function-wide
   * veto of register-only call setup is unnecessary. */
  for (unsigned i = 0; i < f->nasms; i++)
    if (!air_x64_elf_label(&f->asms[i])) { L->opaque_asm = 1; break; }

  if (f->nvars > a->var_cap) {
    unsigned nc = f->nvars < 64 ? 64 : f->nvars * 2;
    free(a->var_reg);
    free(a->var_slot);
    a->var_reg = (int *)malloc(nc * sizeof *a->var_reg);
    a->var_slot = (int *)malloc(nc * sizeof *a->var_slot);
    if (!a->var_reg || !a->var_slot) { a->var_cap = 0; return 0; }
    a->var_cap = nc;
  }
  a->slots = 0;
  a->var_slots = 0;
  a->saved_gprs = 0;
  a->saved_xmms = 0;

  /* 2. Compute incoming ABI parameter locations. */
  if (f->argc && scratch) {
    if (f->argc>scratch->cap) {
      unsigned cap=f->argc<16?16:f->argc;
      if (cap>AIR_MAX_VALUES) return 0;
      int *p=(int *)realloc(scratch->data,(size_t)cap*2*sizeof *p);
      if (!p) return 0;
      scratch->data=p; scratch->cap=cap;
    }
    L->arg_is_reg=scratch->data;
    L->arg_loc=scratch->data+scratch->cap;
  } else if (f->argc) {
    L->arg_is_reg = (int *)malloc((size_t)f->argc * sizeof(int));
    L->arg_loc = (int *)malloc((size_t)f->argc * sizeof(int));
    if (!L->arg_is_reg || !L->arg_loc) return 0;
  }
  uint16_t incoming_gpr_mask = 0;
  uint16_t incoming_xmm_mask = 0;
#if AIR_X64_WIN64
  for (unsigned i = 0; i < f->argc; i++) {
    if (f->param_f64[i] ? (i < L->abi.n_fp_args) : (i < L->abi.n_int_args)) {
      L->arg_is_reg[i] = 1;
      L->arg_loc[i] = f->param_f64[i] ? (int)i : L->abi.int_args[i];
      if (f->param_f64[i]) incoming_xmm_mask |= (uint16_t)(1u << i);
      else incoming_gpr_mask |= (uint16_t)(1u << (unsigned)L->abi.int_args[i]);
    } else {
      L->arg_is_reg[i] = 0;
      L->arg_loc[i] = 16 + (int)L->abi.shadow_space +
                      (int)(i - L->abi.n_int_args) * 8;
    }
  }
#else
  unsigned gi = 0, xi = 0, st = 0;
  for (unsigned i = 0; i < f->argc; i++) {
    if (classic) {
      L->arg_is_reg[i] = 0;
      L->arg_loc[i] = (2+(int)i)*AIR_X64_WORD_BYTES;
    } else if(f->param_stack && f->param_stack[i].size) {
      AirStackArg m=f->param_stack[i];
      st=air_sysv_arg_slot(st,m.align);
      L->arg_is_reg[i]=0;L->arg_loc[i]=x64_arg_frame_base+(int)st*x64_stack_slot;st+=(m.size+7)/8;
    } else if (f->param_f64[i]) {
      if (xi < L->abi.n_fp_args) {
        L->arg_is_reg[i] = 1;
        L->arg_loc[i] = (int)xi;
        if(air_x64_vec_arg_bytes(f->param_f64[i]))L->xmm_arg_home[xi]=1;
        if(f->param_f64[i]==AIR_ARG_YMM256)L->ymm_arg_mask|=1u<<xi;
        if(f->param_f64[i]==AIR_ARG_ZMM512)L->zmm_arg_mask|=1u<<xi;
        incoming_xmm_mask |= (uint16_t)(1u << xi);
        xi++;
      } else {
        if(air_x64_vec_arg_bytes(f->param_f64[i])>16)return 0;
        bool vec=f->param_f64[i]==AIR_ARG_XMM128;
        if(vec)st=(st+1)&~1u;
        L->arg_is_reg[i] = 0;
        L->arg_loc[i] = x64_arg_frame_base + (int)st * x64_stack_slot;
        st+=vec?2:1;
      }
    } else {
      if (gi < L->abi.n_int_args) {
        L->arg_is_reg[i] = 1;
        L->arg_loc[i] = L->abi.int_args[gi];
        incoming_gpr_mask |= (uint16_t)(1u << (unsigned)L->abi.int_args[gi]);
        gi++;
      } else {
        L->arg_is_reg[i] = 0;
        L->arg_loc[i] = x64_arg_frame_base + (int)st * x64_stack_slot;
        st++;
      }
    }
  }
  L->va_gp=gi;L->va_sse=xi;L->va_stack=st;
#endif
  uint16_t fn_flags = 0;
  int have_fn_flags = a->block_flags && f->nb <= a->bcap;
  if (have_fn_flags) {
    for (unsigned k = 0; k < f->nb; k++) {
      uint16_t bf = a->block_flags[k];
      if (!(bf & AIR_BLK_VALID)) { have_fn_flags = 0; break; }
      fn_flags |= bf;
    }
  }
  x64_plan_scalar_arg_homes(f, a, L);
  int have_va = 0;
  if (have_fn_flags) have_va = (fn_flags & AIR_BLK_HAS_VA_START) != 0;
  else for(unsigned i=0;i<f->nv;i++)if(f->v[i].op==AIR_SYSV_VA_START){have_va=1;break;}
#if AIR_X64_WIN64
  if(have_va)return 0;
#endif

  /* A raw producer may request an actual frame (including an ABI stack
   * probe) without materializing its address. Only reclaim a declared area
   * when the frontend certified its slots as private. Debug metadata follows
   * the resulting layout; enabling it must not change function text. */
  int live_frame_ref = have_fn_flags && (fn_flags & AIR_BLK_HAS_FRAME_ADDR);
  if (!have_fn_flags)
    for (unsigned i = 0; i < f->nv && !live_frame_ref; i++)
      live_frame_ref = a->last[i] && f->v[i].op == AIR_FRAME_ADDR;
  if (live_frame_ref && !assigned && !L->holes && !L->abi.explicit_profile &&
      L->tmp0 == 0 && x64_pair_returns(f)) {
    L->pair_return = 1;
    live_frame_ref = 0;
  }
  int needs_frame_storage = live_frame_ref || (f->frame_size > 0 && !f->cir_frame_private && !L->pair_return) ||
      f->neg_span > 0 || f->extra_frame > 0 || f->nasms || f->has_setjmp || f->x64_gnu_setjmp;
  for (unsigned c = 0; !needs_frame_storage && c < f->ncalls; c++)
    if (f->calls[c].sysv_ret_abi) needs_frame_storage = 1;
  int eff_frame_size = needs_frame_storage ? f->frame_size : 0;

  /* Use a caller-saved home for small pure switches and bounded SysV leaves.
     General functions keep the existing hottest-first callee-saved assignment. */
  int homes[AIR_COPY_SLOTS];
  unsigned used = UINT32_MAX, leaf_reserved = 0;
  int leaf_vars = !assigned && x64_leaf_var_homes(f, a, L, incoming_gpr_mask, eff_frame_size, homes, &used, &leaf_reserved);
  unsigned assigned_xmm = 0;
  if (assigned) {
    if (L->abi.explicit_profile || nassigned > f->nvars) return 0;
    for (unsigned i = 0; i < nassigned; i++) {
      int r = assigned[i];
      if (r < 0) continue;
      if (r >= 16) return 0;
      if (air_is_xmm_type(f->vars[i].type)) assigned_xmm |= 1u << r;
      else a->saved_gprs |= (uint16_t)(1u << r);
    }
  }
  int avail_cs[AIR_X64_MAX_ABI_GPRS], n_cs = 0;
  /* The view may name more callee-saved registers than the native descriptor
   * (up to AIR_X64_MAX_ABI_GPRS); the array matches the view capacity. */
  for (unsigned i = 0; !res && i < L->abi.n_callee_gprs && n_cs < AIR_X64_MAX_ABI_GPRS; i++) {
    int r = L->abi.callee_gprs[i];
    if (!f->x64_gnu_setjmp && !((L->pinned_mask | a->saved_gprs) & (1u << (unsigned)r)) &&
        (unsigned)r != L->tmp0 && (unsigned)r != L->tmp1 && (unsigned)r != L->tmp2)
      avail_cs[n_cs++] = r;
  }
  for (unsigned v = 0; v < f->nvars; v++) {
    a->var_reg[v] = v < nassigned ? assigned[v] : leaf_vars ? homes[v] : -1;
    a->var_slot[v] = -1;
  }
  air_plan_native_operands(f, a, 1);
  /* Experimental shared local min/max comparator: exact same two already
   * evaluated i32 values feed one costed select and the terminal branch.
   * Keep the original operands live through the edge, never reload a
   * source-level object or remove a compare with another consumer. */
  static int mm_sel_env = -1;
  int mm_env = __atomic_load_n(&mm_sel_env, __ATOMIC_ACQUIRE);
  if (__builtin_expect(mm_env < 0, 0)) {
    mm_env = (getenv("AIR_EXPERIMENTAL_C_LOCAL_MINMAX_SELECT") != NULL ? 1 : 0) |
             (getenv("AIR_MINMAX_SHARED_TRACE") != NULL ? 2 : 0);
    __atomic_store_n(&mm_sel_env, mm_env, __ATOMIC_RELEASE);
  }
  if (!AIR_X64_WIN64 && f->is_aot && f->heavy_opt && !f->nasms && !f->x64_debug &&
      !f->has_setjmp && a->uses && (mm_env & 1))
    for (unsigned bi=0; bi<f->nb; bi++) {
      const AirBlock *bb=&f->block[bi];
      unsigned cid=bb->result;
      if (bb->exit!=AIR_JNZ || cid<bb->start || cid>=bb->end ||
          a->uses[cid]!=2 || a->last[cid]!=bb->end+1 || bb->end-cid>64) continue;
      const AirValue *cv=&f->v[cid];
      if (cv->op!=AIR_ICMP || a->spill[cid]!=-1 ||
          (cv->aux!=AIR_CC_SLT&&cv->aux!=AIR_CC_SLE&&cv->aux!=AIR_CC_SGT&&cv->aux!=AIR_CC_SGE&&
           cv->aux!=AIR_CC_ULT&&cv->aux!=AIR_CC_ULE&&cv->aux!=AIR_CC_UGT&&cv->aux!=AIR_CC_UGE) ||
          cv->a<bb->start || cv->a>=cid || cv->b<bb->start || cv->b>=cid ||
          (f->v[cv->a].type!=AIR_I32 && f->v[cv->a].type!=AIR_U32) ||
          (f->v[cv->b].type!=AIR_I32 && f->v[cv->b].type!=AIR_U32)) continue;
      unsigned select=UINT_MAX, gap=0; int valid=1;
      for (unsigned j=cid+1;j<bb->end;j++) {
        const AirValue *u=&f->v[j];
        if (u->op==AIR_CALL||u->op==AIR_RAW_ASM||u->op==AIR_X64_PAUSE||u->op==AIR_BOUNDS_CHECK) {valid=0;break;}
        int n=air_arity(u->op);
        if ((n>=1&&u->a==cid)||(n>=2&&u->b==cid)||(n==3&&u->c==cid)) {
          if (select!=UINT_MAX||u->op!=AIR_SELECT||u->aux||u->a!=cid||
              (u->type!=AIR_I32&&u->type!=AIR_U32)||
              !((u->b==cv->a&&u->c==cv->b)||(u->b==cv->b&&u->c==cv->a))) {valid=0;break;}
          select=j;
        }
        if (a->last[j]&&u->op!=AIR_NOP&&u->op!=AIR_IMM&&++gap>12) {valid=0;break;}
      }
      if (!valid||select==UINT_MAX||!a->last[select]) continue;
      a->last[cid]=0; a->uses[cid]=0; a->spill[cid]=AIR_CMP_SELECT_FUSED;
      air_mark_use(a,cv->a,bb->end+1); air_mark_use(a,cv->b,bb->end+1);
      if (mm_env & 2) fprintf(stderr,"shared minmax select=%u compare=%u block=%u\n",select,cid,bi);
    }
  unsigned frame_weights[X64_FRAME_WORDS] = {0};
  unsigned n_frame_slots = 0;
  uint64_t frame_candidates = 0;
  if (!L->pair_return && (n_cs || holes)) {
    AirFlow *cf = (L->ps && L->ps->f == f) ? air_ps_flow(L->ps) : NULL;
    if (!L->ps || L->ps->f != f || cf)
      frame_candidates = x64_frame_weights_cached(f, a, frame_weights, L->frame_slot_offs,
                                                  &n_frame_slots, cf, NULL);
  }
  L->n_frame_slots = (uint8_t)n_frame_slots;

  /* Build candidate XMM pool for AIR_F64 AirVar promotion:
   * - Win64: callee-saved xmm6..15 (survive calls; saved/restored 16B in frame).
   * - SysV: caller-saved xmm4..13 (excluding incoming arg XMMs & scratch tmps)
   *   strictly in call-free functions without setjmp/inline-asm/varargs/no-SSE. */
  int avail_xmm_vars[10], n_xmm_vars = 0;
  if (!f->has_setjmp && !f->nasms && !f->x64_no_sse && !have_va) {
#if AIR_X64_WIN64
    for (int i = 0; i < x64_abi.n_saved_xmms; i++) {
      int r = x64_abi.saved_xmms[i];
      if ((unsigned)r != x64_xmm_tmp0 && (unsigned)r != x64_xmm_tmp1)
        avail_xmm_vars[n_xmm_vars++] = r;
    }
#else
    int has_any_call = a->has_calls != 0;
    if (!has_any_call) {
      for (unsigned i = 0; i < f->nv; i++) {
        AirOp op = f->v[i].op;
        if (op == AIR_CALL || (op == AIR_BOUNDS_CHECK && f->bc_base && f->bc_fail_fn)) {
          has_any_call = 1;
          break;
        }
      }
    }
    if (!has_any_call) {
      static const int sysv_xmm_vars[10] = {4, 5, 6, 7, 8, 9, 10, 11, 12, 13};
      for (int i = 0; i < 10; i++) {
        int r = sysv_xmm_vars[i];
        if ((unsigned)r != x64_xmm_tmp0 && (unsigned)r != x64_xmm_tmp1 &&
            !((incoming_xmm_mask | assigned_xmm) & (1u << (unsigned)r)))
          avail_xmm_vars[n_xmm_vars++] = r;
      }
    }
#endif
  }

  unsigned n_f64_vars = 0;
  for (unsigned v = 0; v < f->nvars; v++)
    if (air_is_xmm_type(f->vars[v].type)) n_f64_vars++;

  if(res)n_xmm_vars=0;
  int weighted = !res && !leaf_vars &&
      (frame_candidates || f->nvars > (unsigned)n_cs ||
       (n_xmm_vars && n_f64_vars > 0)) &&
      f->nvars && (n_cs || n_xmm_vars) && !f->nasms &&
      x64_loop_slot_weights_ps(f, a, a->var_slot, L->ps);
  unsigned loop_uses[AIR_COPY_SLOTS] = {0};
  if (leaf_vars)
    for (unsigned k = 0; k < f->nb; k++) {
      uint32_t w = f->block_counts ? f->block_counts[k] : 1u;
      for (unsigned i = f->block[k].start; i < f->block[k].end; i++)
        if (a->last[i] && (f->v[i].op == AIR_VGET || f->v[i].op == AIR_VSET))
          loop_uses[f->v[i].imm] = air_pgo_add_sat(loop_uses[f->v[i].imm], w);
    }
  /* A preserve_none handler pays no prologue cost for saved registers.
   * Keep incoming words in the same position for the next tail transfer. */
  if (f->c_preserve_none == 2 && !assigned && !leaf_vars && !classic && f->nb) {
    const AirBlock *entry = f->block;
    for (unsigned i = entry->start; i < entry->end; ++i) {
      const AirValue *v = f->v + i;
      if (v->op != AIR_VSET || v->imm >= f->nvars || a->var_reg[v->imm] >= 0 ||
          air_is_xmm_type(f->vars[v->imm].type)) continue;
      const AirValue *arg = f->v + v->a;
      if (arg->op != AIR_ARG || arg->imm >= 4) continue;
      for (int c = 0; c < n_cs; ++c) {
        if (avail_cs[c] != x64_pn_args[arg->imm]) continue;
        a->var_reg[v->imm] = avail_cs[c];
        a->saved_gprs |= 1u << (unsigned)avail_cs[c];
        avail_cs[c] = avail_cs[--n_cs];
        break;
      }
    }
  }
  for (int c = 0; c < n_cs; c++) {
    int best = -1;
    unsigned best_uses = 0;
    for (unsigned v = nassigned; v < f->nvars; v++) {
      if (a->var_reg[v] >= 0 || air_is_xmm_type(f->vars[v].type) ||
          (leaf_vars && !(used & (1u << v)))) continue;
      unsigned count = leaf_vars ? loop_uses[v] : weighted ?
          (unsigned)a->var_slot[v] : f->vars[v].uses;
      if (count > best_uses) {
        best_uses = count;
        best = (int)v;
      }
    }
    /* Counterfactual for decision-level PGO reporting: which variable the
     * unweighted ranking would have promoted at this step. */
    int best_unweighted = -1;
    unsigned best_unweighted_uses = 0;
    if (weighted && f->x64_opt_stats) {
      for (unsigned v = nassigned; v < f->nvars; v++) {
        if (a->var_reg[v] >= 0 || air_is_xmm_type(f->vars[v].type)) continue;
        if (f->vars[v].uses > best_unweighted_uses) {
          best_unweighted_uses = f->vars[v].uses;
          best_unweighted = (int)v;
        }
      }
    }
    int best_frame = -1;
    for (uint64_t left = frame_candidates; left; left &= left - 1) {
      unsigned v = (unsigned)__builtin_ctzll(left);
      if (frame_weights[v] > best_uses) {
        best_uses = frame_weights[v];
        best_frame = (int)v;
      }
    }
    if (best_frame >= 0) {
      uint64_t bit = UINT64_C(1) << (unsigned)best_frame;
      frame_candidates &= ~bit;
      L->registered_frame_slots |= bit;
      L->frame_regs[best_frame] = (uint8_t)avail_cs[c];
      if (f->block_counts && f->x64_opt_stats) f->x64_opt_stats->pgo_frame_promoted++;
    } else if (best >= 0) {
      /* Opening a fresh callee-saved GPR emits a push+pop pair (2 stack ops);
       * skip promoting cold 1- or 2-use variables in non-PGO functions. */
      if (f->c_preserve_none != 2 && !leaf_vars && !f->block_counts && best_uses < 3u) break;
      a->var_reg[best] = avail_cs[c];
      if ((weighted || (leaf_vars && f->block_counts)) && f->x64_opt_stats) {
        f->x64_opt_stats->pgo_var_promoted++;
        if (best_unweighted >= 0 && best_unweighted != best)
          f->x64_opt_stats->pgo_var_choice_changed++;
      }
    } else break;
    a->saved_gprs |= (uint16_t)(1u << (unsigned)avail_cs[c]);
  }

  /* This bit lives only until this allocation returns. Allocation changes
   * homes and liveness scratch, not the scheduled values/blocks or markers. */
  int block_entry_labels = 0;
  if (((f->x64_opt_flags & AIR_X64_OPT_VAR_HOME_REUSE) ||
       ((f->x64_opt_flags & AIR_X64_OPT_GLOBAL_REGALLOC) &&
        (f->nb > 64 || f->nvars > 64))) && !classic && !leaf_vars && !assigned && !res)
    x64vh_reuse_checked(f, a, L, (f->x64_select & AIR_X64_SELECT_LABEL_MASK)
                              ? &block_entry_labels : NULL);
  /* Promote hottest AIR_F64 AirVars to XMM registers (callee-saved xmm6..15 on
   * Win64; caller-saved xmm4..13 in call-free SysV functions). */
  uint16_t xmm_var_mask = (uint16_t)assigned_xmm;
  /* When the ten call-free homes are oversubscribed, share a smaller
   * palette by liveness to leave room for expression temporaries. */
  int color_leaf = !AIR_X64_WIN64 && n_xmm_vars && n_f64_vars > 10 &&
      !leaf_vars && f->is_aot && (f->x64_opt_flags & AIR_X64_OPT_VIRTUAL_SSA) &&
      !assigned && !res && !classic && !L->abi.explicit_profile;
  int colored_xmm = 0;
  /* Reserve only registers actually colored. Keep xmm0..7 available for
   * arguments and block temporaries, xmm14..15 for emitter scratch. */
  if (!AIR_X64_WIN64 && (a->has_calls || color_leaf) && f->is_aot && n_f64_vars &&
      (f->x64_opt_flags & AIR_X64_OPT_VIRTUAL_SSA) && !assigned && !res &&
      !classic && !have_va && !f->nasms && !f->x64_no_sse) {
    unsigned palette = 0x3f00u & ~incoming_xmm_mask &
        ~((1u << x64_xmm_tmp0) | (1u << x64_xmm_tmp1));
    if (palette) x64vh_color(f, a, L, NULL, palette);
    for (unsigned v=0; v<f->nvars; ++v)
      if (a->var_reg[v]>=0 && air_is_xmm_type(f->vars[v].type))
        { xmm_var_mask |= (uint16_t)(1u << (unsigned)a->var_reg[v]); colored_xmm = 1; }
  }

  for (int c = 0; (!color_leaf || !colored_xmm) && c < n_xmm_vars; c++) {
    int best = -1;
    unsigned best_uses = 0;
    for (unsigned v = nassigned; v < f->nvars; v++) {
      if (a->var_reg[v] >= 0 || !air_is_xmm_type(f->vars[v].type) ||
          ((AIR_X64_WIN64 || L->abi.explicit_profile) &&
           air_var_vec_bytes(&f->vars[v]) >= 32u) ||
          (leaf_vars && !(used & (1u << v)))) continue;
      unsigned count = weighted ? (unsigned)a->var_slot[v] : f->vars[v].uses;
      if (count > best_uses) {
        best_uses = count;
        best = (int)v;
      }
    }
    if (best < 0) break;
    int r = avail_xmm_vars[c];
    a->var_reg[best] = r;
    xmm_var_mask |= (uint16_t)(1u << (unsigned)r);
    if (AIR_X64_WIN64 || L->abi.explicit_profile)
      a->saved_xmms |= (uint16_t)(1u << (unsigned)r);
  }

  if (!(!res && !leaf_vars && !classic && x64vh_color_slots(f, a, L))) {
    for (unsigned v = 0; v < f->nvars; v++) {
      if (a->var_reg[v] < 0 && (!leaf_vars || (used & (1u << v)))) {
        if (f->vars[v].type == AIR_SVEC) {
          /* Reserve aligned 8-byte slots matching the vector's concrete width (16/32/64B). */
          unsigned nslots = air_var_vec_bytes(&f->vars[v]) >> 3;
          while (a->var_slots & (nslots - 1u)) a->var_slots++;
          a->var_slot[v] = (int)a->var_slots;
          a->var_slots += nslots;
        } else {
          a->var_slot[v] = (int)(a->var_slots++);
        }
      } else {
        a->var_slot[v] = -1;
      }
    }
  }

  /* 3. Build caller-saved GPR & XMM pools for block-local linear scan. */
#if AIR_X64_WIN64
  static const int gpr_cands[6] = {1, 2, 8, 9, 10, 11};
  int n_gpr_cands = 6;
  static const int xmm_cands[4] = {0, 1, 2, 3};
  int n_xmm_cands = 4;
#else
  static const int gpr_cands[8] = {7, 6, 2, 1, 8, 9, 10, 11};
  int n_gpr_cands = 8;
  static const int xmm_cands[14] = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13};
  int n_xmm_cands = 14;
#endif
  int gpr_pool[16], ngpr = 0;
  for (int i = 0; i < n_gpr_cands; i++) {
    int r = gpr_cands[i];
    if (!((L->pinned_mask | leaf_reserved) & (1u << (unsigned)r)) &&
        (unsigned)r != L->tmp0 && (unsigned)r != L->tmp1 && (unsigned)r != L->tmp2)
      gpr_pool[ngpr++] = r;
  }
  int xmm_pool[16], nxmm = 0;
  for (int i = 0; i < n_xmm_cands; i++) {
    int r = xmm_cands[i];
    if ((unsigned)r != x64_xmm_tmp0 && (unsigned)r != x64_xmm_tmp1 &&
        !(xmm_var_mask & (1u << (unsigned)r)))
      xmm_pool[nxmm++] = r;
  }

  /* Callee-saved GPRs still free after AirVar/frame promotion. A block-local
   * value that has to survive a call can use one instead of spilling at every
   * tier (including Tier 0/1); leaf functions never touch cs_ssa so they pay
   * zero prologue saves. Raw asm can name arbitrary registers, so it keeps
   * the historical spill policy. */
  int cs_ssa[16], n_cs_ssa = 0;
  unsigned cs_until[16] = {0};
  uint16_t cs_ssa_used = 0;
  if (!f->nasms &&
      (f->x64_opt_flags & (AIR_X64_OPT_GLOBAL_REGALLOC | AIR_X64_OPT_CALL_AFFINITY))) {
    for (int ci = 0; ci < n_cs; ci++) {
      int r = avail_cs[ci];
      if (a->saved_gprs & (1u << (unsigned)r)) continue;
      cs_ssa[n_cs_ssa++] = r;
    }
  }

  x64_plan_address_modes(f, a, L);
  x64_plan_masked_branches(f, a, L, classic, block_entry_labels);

  int scalar_fp_mem = air_function_feature_enabled(f, AIR_OPT_FEATURE_X64_SCALAR_FP_MEM);
  int has_v128_val = 0;
  if (have_fn_flags) {
    if (fn_flags & AIR_BLK_HAS_SVEC) { has_v128_val = 1; L->void_return = L->narrow_store_load = 0; }
    if (fn_flags & AIR_BLK_HAS_PIN) scalar_fp_mem = L->void_return = L->narrow_store_load = 0;
  } else {
    for (unsigned i = 0; i < f->nv; i++) {
      if (f->v[i].type == AIR_SVEC) { has_v128_val = 1; L->void_return=L->narrow_store_load=0; break; }
      /* Raw physical register observers need not declare a pin slot. */
      if ((scalar_fp_mem||L->void_return||L->narrow_store_load) && (f->v[i].op==AIR_PIN_GET ||
          f->v[i].op==AIR_PIN_SET || f->v[i].op==AIR_PIN_ADDR))
        scalar_fp_mem=L->void_return=L->narrow_store_load=0;
    }
  }
  for (unsigned v = 0; !has_v128_val && v < f->nvars; v++) {
    if (f->vars[v].type == AIR_SVEC) has_v128_val = 1;
  }
  if ((res || (f->nb == 1 && (f->x64_opt_flags & AIR_X64_OPT_GLOBAL_REGALLOC))) &&
      !has_v128_val && scalar_fp_mem && !AIR_X64_WIN64 && !classic &&
      !f->abi_profile && !L->abi.explicit_profile && f->is_aot && !f->x64_no_sse && !f->nasms &&
      !f->is_vararg && !f->has_setjmp && !f->x64_gnu_setjmp && !f->x64_cfi &&
      (!f->x64_debug || res) && !f->bc_fail_fn)
    L->scalar_fp_mem = 1;

  int ra_done = 0;
  if (res) {
    if (!res->assign(res->ctx, f, a, L)) return 0;
    ra_done = 1;
  }
  X64ClobberRecord *clobber_records = NULL;
  if (!ra_done) {
  /* Per-value clobbers for the precomputed scan. One buffer sized by the
     longest block keeps the sweep allocation-free. */
  unsigned max_block_values = 0;
  for (unsigned k = 0; k < f->nb; k++) {
    unsigned n = f->block[k].end - f->block[k].start;
    if (n > max_block_values) max_block_values = n;
  }
  if (max_block_values >= 24) {
    clobber_records = (X64ClobberRecord *)calloc(max_block_values, sizeof *clobber_records);
    if (!clobber_records) return 0;
  }


  /* 4. Lean per-block linear scan (for 1-block leaves, -O0, Tier-0 JIT, and
     fallback when x64ra is not active). */
  for (unsigned k = 0; k < f->nb; k++) {
    const AirBlock *b = &f->block[k];
    unsigned g_until[16] = {0}, x_until[16] = {0};
    unsigned slots = 0;

    /* Only the entry prefix can still depend on uncaptured ABI registers. */
    unsigned last_arg_pos = b->start;
    if (!k) for (unsigned i = b->start; i < b->end; i++) {
      if (f->v[i].op == AIR_ARG && a->last[i] && L->arg_is_reg[f->v[i].imm] &&
          !air_x64_vec_arg_bytes(f->param_f64[f->v[i].imm])) last_arg_pos = i + 1;
    }

    /* Long blocks can have many overlapping live ranges. Record which
       fixed-register clobbers follow each value using a single sweep and
       reuse the unassigned register array until the forward scan. */
    int precomputed = b->end - b->start >= 24;
    enum { X64_STABLE_HOME = 8 };
    if (precomputed) {
      /* Only register-backed virtual slots are interesting. Track writes by
       * physical home separately for GPR and XMM register files. */
      unsigned next_write_gpr[16] = {0}, next_write_xmm[16] = {0};
      /* Nearest following clobber of each physical register, per source. The
       * sweep overwrites older entries as it moves left, so each slot always
       * names the closest event to the right of the current value. */
      unsigned next_call_gpr[16], next_call_xmm[16], next_fixed_gpr[16];
      for (unsigned r = 0; r < 16; r++)
        next_call_gpr[r] = next_call_xmm[r] = next_fixed_gpr[r] = b->end;
      unsigned next_opaque = b->end;
      unsigned call_at = b->end, div_at = b->end, shift_at = b->end;
      int call_parallel = 0;
      for (unsigned i = b->end; i-- > b->start;) {
        unsigned end = a->last[i];
        if (end > b->end) end = b->end;
        int clobbers = 0;
        if (call_at < end && !(call_parallel && call_at + 1 == a->last[i])) clobbers = 1;
        else {
          if (div_at < end) clobbers |= 2;
          if (shift_at < end) clobbers |= 4;
        }
        X64ClobberRecord *rec = &clobber_records[i - b->start];
        *rec = (X64ClobberRecord){0};
        rec->call_at = call_at;
        for (unsigned r = 0; r < 16; r++) {
          if (next_call_gpr[r] < end) rec->gpr_call |= 1u << r;
          if (next_call_xmm[r] < end) rec->fpr_call |= 1u << r;
          if (next_fixed_gpr[r] < end) rec->gpr_fixed |= 1u << r;
        }
        /* A parallel call is exempt only when it is the last use, and then no
           other call-class event can lie in that single-instruction gap. */
        rec->call_barrier = call_at < end &&
            !(call_parallel && call_at + 1 == a->last[i]);
        if (call_at < end && call_parallel && call_at + 1 == a->last[i])
          rec->gpr_call = rec->fpr_call = 0;
        rec->precise_asm_only = next_opaque >= end;
        switch (f->v[i].op) {
        case AIR_VGET: {
          unsigned vid = (unsigned)f->v[i].imm;
          int r = a->var_reg[vid];
          int vf = air_is_xmm_type(f->vars[vid].type);
          if (r >= 0 && vf == air_is_xmm_type(f->v[i].type)) {
            unsigned nw = vf ? next_write_xmm[r] : next_write_gpr[r];
            if (!nw || a->last[i] <= nw)
              rec->stable_home = 1;
          }
          break;
        }
        case AIR_VSET: {
          unsigned vid = (unsigned)f->v[i].imm;
          int r = a->var_reg[vid];
          if (r >= 0) {
            if (air_is_xmm_type(f->vars[vid].type)) next_write_xmm[r] = i;
            else next_write_gpr[r] = i;
          }
          break;
        }
        case AIR_LOAD: {
          int r = x64_promoted_frame_reg(f, L, f->v[i].a);
          if (r >= 0 && (!next_write_gpr[r] || a->last[i] <= next_write_gpr[r]))
            rec->stable_home = 1;
          break;
        }
        case AIR_STORE: {
          int r = x64_promoted_frame_reg(f, L, f->v[i].a);
          if (r >= 0) next_write_gpr[r] = i;
          break;
        }
        case AIR_CALL: {
          call_at = i;
          call_parallel = x64_parallel_call_ok(f, L, &f->calls[f->v[i].aux]);
          uint32_t g = x64_call_clobber_gprs(), x = x64_call_clobber_fprs();
          for (unsigned r = 0; r < 16; r++) {
            if ((g >> r) & 1) next_call_gpr[r] = i;
            if ((x >> r) & 1) next_call_xmm[r] = i;
          }
          break;
        }
        case AIR_RAW_ASM: case AIR_BOUNDS_CHECK: {
          uint32_t g, x;
          if (f->v[i].op == AIR_BOUNDS_CHECK) {
            g = x64_call_clobber_gprs(); x = x64_call_clobber_fprs();
            next_opaque = i;
          } else {
            x64_raw_asm_clobbers(&f->asms[f->v[i].aux], &g, &x);
            if (!f->asms[f->v[i].aux].contract) next_opaque = i;
          }
          for (unsigned r = 0; r < 16; r++) {
            if ((g >> r) & 1) next_call_gpr[r] = i;
            if ((x >> r) & 1) next_call_xmm[r] = i;
          }
          call_at = i;
          call_parallel = 0;
          break;
        }
        case AIR_UMULHI: case AIR_SDIV: case AIR_UDIV: case AIR_SMOD: case AIR_UMOD:
          div_at = i;
          for (unsigned r = 0; r < 16; r++)
            if ((AIR_X64_WORD_DIV_FIXED_MASK >> r) & 1) next_fixed_gpr[r] = i;
          break;
        case AIR_SHL: case AIR_SHR: case AIR_SAR:
          if (f->v[i].b < f->nv && f->v[f->v[i].b].op != AIR_IMM) {
            shift_at = i;
            next_fixed_gpr[1] = i; /* RCX carries the variable count */
          }
          break;
        default: break;
        }
        /* The summary bits must be exactly the projection of the masks that
         * the forward scan is about to trust. */
        int derived = 0;
        if (rec->call_barrier) derived |= 1;
        else {
          if (rec->gpr_fixed & AIR_X64_WORD_DIV_FIXED_MASK) derived |= 2;
          if (rec->gpr_fixed & (1u << 1)) derived |= 4;
        }
        if (rec->stable_home) {
          derived |= X64_STABLE_HOME;
          clobbers |= X64_STABLE_HOME;
        }
        assert(derived == clobbers);
        a->reg[i] = clobbers;
      }
    }

    int have_blk_bf = a->block_flags && k < a->bcap && (a->block_flags[k] & AIR_BLK_VALID);
    uint16_t blk_bf = have_blk_bf ? a->block_flags[k] : 0;
    int blk_has_clobber = !have_blk_bf ||
        (blk_bf & (AIR_BLK_HAS_CALL | AIR_BLK_HAS_BARRIER | AIR_BLK_HAS_DIV | AIR_BLK_HAS_VAR_SHIFT)) != 0;
    int blk_has_vset = !have_blk_bf || (blk_bf & AIR_BLK_HAS_VSET) != 0;
    int blk_has_ls = !have_blk_bf || (blk_bf & AIR_BLK_HAS_LOAD_STORE) != 0;

    for (unsigned i = b->start; i < b->end; i++) {
      const AirValue *v = &f->v[i];
      int clobbers = precomputed ? a->reg[i] : 0;
      const X64ClobberRecord *rec = precomputed ? &clobber_records[i - b->start] : NULL;
      a->reg[i] = -1;
      /* The branch consumes the comparison directly. With four argument
       * words resident, reserving a third temporary for the unmaterialized
       * boolean can be the only reason for a frame. */
      if (L->pair_return && i == b->result && x64_terminal_cmp(f,a,b) >= 0) continue;
      if (a->spill[i] == AIR_FRAME_FOLDED) continue;
      if (!a->last[i] || v->op == AIR_IMM || v->op == AIR_NOP ||
          v->op == AIR_VSET || v->op == AIR_PIN_SET || v->op == AIR_STORE ||
          v->op == AIR_MEMCPY_SMALL || v->op == AIR_MEMSET_SMALL ||
          v->op == AIR_BOUNDS_CHECK || v->op == AIR_RAW_ASM || v->op == AIR_X64_PAUSE ||
          v->op == AIR_PREFETCH || v->op == AIR_X64_V128_MOVNTDQ)
        continue;

      /* A side-effect-only RMW has no result register or spill slot. */
      if (v->op == AIR_ATOMIC_RMW && a->last[i] == i + 1 &&
          air_rmw_op_valid(air_rmw_decode(v->aux).op))
        continue;

      /* Check if value crosses a call, raw_asm, or fixed-reg clobber. The
       * precomputed record answers the call class from its register masks;
       * the summary bit remains the reference until every consumer moves. */
      int crosses_call = rec ? rec->call_barrier != 0 : (clobbers & 1) != 0;
      assert(!rec || crosses_call == !!(clobbers & 1));
      int crosses_div = rec ? !crosses_call &&
              (rec->gpr_fixed & AIR_X64_WORD_DIV_FIXED_MASK) != 0 : (clobbers & 2) != 0;
      int crosses_sh = rec ? !crosses_call && (rec->gpr_fixed & (1u << 1)) != 0
                           : (clobbers & 4) != 0;
      assert(!rec || (crosses_div == !!(clobbers & 2) && crosses_sh == !!(clobbers & 4)));
      unsigned end_use = a->last[i];
      unsigned call_pos = rec ? rec->call_at : b->end;
      if (!precomputed && blk_has_clobber) {
        for (unsigned u = i + 1; u < b->end && u < end_use; u++) {
          AirOp uop = f->v[u].op;
          if (uop == AIR_CALL || uop == AIR_RAW_ASM || uop == AIR_BOUNDS_CHECK) {
            if (!(uop == AIR_CALL && u + 1 == end_use &&
                  x64_parallel_call_ok(f, L, &f->calls[f->v[u].aux]))) {
              crosses_call = 1;
              call_pos = u;
              break;
            }
          }
          if (uop == AIR_UMULHI || uop == AIR_SDIV || uop == AIR_UDIV ||
              uop == AIR_SMOD || uop == AIR_UMOD)
            crosses_div = 1;
          if ((uop == AIR_SHL || uop == AIR_SHR || uop == AIR_SAR) &&
              f->v[u].b < f->nv && f->v[f->v[u].b].op != AIR_IMM)
            crosses_sh = 1;
        }
      }

      if (v->op == AIR_ARG && L->arg_is_reg[v->imm] && !crosses_call &&
          !air_x64_vec_arg_bytes(f->param_f64[v->imm])) {
        /* Can read incoming arg directly if not clobbered before end_use */
        int ar = L->arg_loc[v->imm];
        int is_f = air_is_xmm_type(v->type);
        int ar_ok = !((L->pinned_mask | leaf_reserved) & (1u << (unsigned)ar));
        if (!ar_ok && !(L->pinned_mask & (1u << (unsigned)ar)) &&
            (leaf_reserved & (1u << (unsigned)ar)) && k == 0) {
          ar_ok = 1;
          for (unsigned u = i + 1; u < b->end && u < end_use; u++) {
            if (f->v[u].op == AIR_VSET && f->v[u].imm < f->nvars &&
                !air_is_xmm_type(f->vars[f->v[u].imm].type) &&
                a->var_reg[f->v[u].imm] == ar && u + 1 < end_use) {
              ar_ok = 0;
              break;
            }
          }
        }
        if (!is_f && !crosses_div && !crosses_sh && ar_ok &&
            ar != (int)L->tmp0 && ar != (int)L->tmp1 && ar != (int)L->tmp2) {
          a->reg[i] = ar;
          for (int j = 0; j < ngpr; j++)
            if (gpr_pool[j] == ar && g_until[j] < end_use) g_until[j] = end_use;
          continue;
        }
        if (is_f) {
          a->reg[i] = ar;
          for (int j = 0; j < nxmm; j++)
            if (xmm_pool[j] == ar && x_until[j] < end_use) x_until[j] = end_use;
          continue;
        }
      }

      /* A stable home can supply uses directly without a copy or spill
       * (across calls only if the home is callee-saved). */
      if (!f->nasms && v->op == AIR_VGET && a->var_reg[v->imm] >= 0 &&
          air_is_xmm_type(v->type) == air_is_xmm_type(f->vars[v->imm].type)) {
        int is_f = air_is_xmm_type(v->type);
        int home = a->var_reg[v->imm];
        int home_callee_saved = is_f
            ? ((a->saved_xmms & (1u << (unsigned)home)) != 0)
            : ((a->saved_gprs & (1u << (unsigned)home)) != 0);
        if (!crosses_call || home_callee_saved) {
          int stable = precomputed ? rec->stable_home : (clobbers & X64_STABLE_HOME);
          assert(!precomputed || stable == !!(clobbers & X64_STABLE_HOME));
          if (!precomputed) {
            stable = 1;
            if (blk_has_vset) {
              for (unsigned u = i + 1; u < b->end && u < end_use; u++)
                if (f->v[u].op == AIR_VSET &&
                    air_is_xmm_type(f->vars[f->v[u].imm].type) == is_f &&
                    a->var_reg[f->v[u].imm] == home) {
                  stable = 0;
                  break;
                }
            }
          }
          if (stable) {
            a->reg[i] = home;
            continue;
          }
        }
      }
      if (!f->nasms && v->op == AIR_LOAD && !air_is_xmm_type(v->type)) {
        int home = x64_promoted_frame_reg(f, L, v->a);
        if (home >= 0) {
          int stable = precomputed ? rec->stable_home : (clobbers & X64_STABLE_HOME);
          assert(!precomputed || stable == !!(clobbers & X64_STABLE_HOME));
          if (!precomputed) {
            stable = 1;
            if (blk_has_ls) {
              for (unsigned u = i + 1; u < b->end && u < end_use; u++)
                if (f->v[u].op == AIR_STORE &&
                    x64_promoted_frame_reg(f, L, f->v[u].a) == home) {
                  stable = 0;
                  break;
                }
            }
          }
          if (stable) {
            a->reg[i] = home;
            continue;
          }
        }
      }

      /* Contract raw asm names the registers it destroys, so a value can stay
       * in any register the asm leaves alone. Opaque barriers (calls, bounds
       * checks, unchecked asm) keep the full spill; the per-register masks
       * decide GPRs and XMMs separately. */
      int precise_asm = rec && rec->precise_asm_only;
      /* Calls also have precise physical masks in long blocks. A vector
       * live across an ordinary SysV call still has no preserved XMM home;
       * route it to the full-width bridge, just as on the short-block scan. */
      int vector_call = v->type == AIR_SVEC && !AIR_X64_WIN64 && !f->nasms &&
                        call_pos < b->end && f->v[call_pos].op == AIR_CALL;
      if (crosses_call && (!precise_asm || vector_call)) {
        /* A value that is still needed after the call can stay in a free
         * callee-saved register: calls preserve it, so no spill/reload is
         * needed at either side. Values that die at the call are not worth
         * a prologue save. */
        /* A typed cross-block snapshot cannot use a saved GPR or the
         * ordinary one-word call spill, even without regional splitting. */
        if (v->type == AIR_SVEC) {
          a->spill[i] = x64_temp_slot(&slots, v);
          continue;
        }
        if ((f->x64_opt_flags & (AIR_X64_OPT_GLOBAL_REGALLOC | AIR_X64_OPT_REMAT)) ==
                (AIR_X64_OPT_GLOBAL_REGALLOC | AIR_X64_OPT_REMAT) &&
            !L->classic_pop && a->spill[i] == -1 &&
            (v->op == AIR_DATA_ADDR || v->op == AIR_FRAME_ADDR) &&
            !f->x64_debug && !f->x64_cfi &&
            x64_global_arg_remat(f, a, L, k, i)) {
          a->spill[i] = X64_REMAT;
          L->remat_values++;
          continue;
        }
        if (!air_is_float_type(v->type) && end_use > call_pos + 1) {
          int pick = -1, spare = -1;
          for (int ci = 0; ci < n_cs_ssa; ci++) {
            int cs = cs_ssa[ci];
            if (cs_until[cs] > i) continue;
            if (cs_ssa_used & (1u << cs)) { pick = cs; break; }
            if (spare < 0) spare = cs;
          }
          if (pick < 0 && (f->nb > 1 || !a->uses || a->uses[i] > 1)) pick = spare;
          if (pick >= 0) {
            a->reg[i] = pick;
            cs_until[pick] = end_use;
            cs_ssa_used |= (uint16_t)(1u << pick);
            a->saved_gprs |= (uint16_t)(1u << pick);
            continue;
          }
        }
        if (x64_remat_eligible(f, a, i)) {
          a->spill[i] = X64_REMAT;
          L->remat_values++;
        } else {
          a->spill[i] = (int)(slots++);
        }
        continue;
      }

      if (air_is_xmm_type(v->type)) {
        /* Reuse a dead operand register in-place to eliminate redundant moves. */
        int coalesced = 0;
        if (v->op == AIR_COPY || v->op == AIR_FNEG || v->op == AIR_FABS ||
            v->op == AIR_FSQRT || v->op == AIR_FCONVERT ||
            v->op == AIR_FADD || v->op == AIR_FSUB ||
            v->op == AIR_FMUL || v->op == AIR_FDIV ||
            v->op == AIR_V128_LANE_RR || v->op == AIR_V256_FMADD_RR ||
            (v->op == AIR_V128_SPLAT_RR &&
             air_is_xmm_type(f->v[v->a].type))) {
          unsigned cand = (v->op == AIR_V256_FMADD_RR && !v->aux) ? v->c : v->a;
          int r = a->reg[cand];
          if (r >= 0 && a->last[cand] == i + 1 &&
              !(precise_asm && x64_clobber_blocks_reg(rec, (unsigned)r, 1)) &&
              !(i < last_arg_pos && (incoming_xmm_mask & (1u << (unsigned)r)))) {
            for (int j = 0; j < nxmm; j++) {
              if (xmm_pool[j] == r && x_until[j] == i + 1) {
                a->reg[i] = r;
                x_until[j] = end_use;
                coalesced = 1;
                break;
              }
            }
          }
        }
        for (int j = 0; !coalesced && j < nxmm; j++) {
          int r = xmm_pool[j];
          if (i < last_arg_pos && (incoming_xmm_mask & (1u << (unsigned)r)))
            continue;
          if (precise_asm && x64_clobber_blocks_reg(rec, (unsigned)r, 1)) continue;
          if (x_until[j] <= i) {
            a->reg[i] = r;
            x_until[j] = end_use;
            break;
          }
        }
      } else {
        /* Reuse a dead input register in-place on 1/2-op ALU, extend, and load
         * instructions so x64_generate_mode skips redundant mov dst, lhs. */
        int coalesced = 0;
        int can_lhs = (v->op == AIR_COPY || v->op == AIR_NEG || v->op == AIR_BNOT ||
                       v->op == AIR_SEXT || v->op == AIR_ZEXT || v->op == AIR_ZERO ||
                       v->op == AIR_LOAD || v->op == AIR_ADD || v->op == AIR_SUB ||
                       v->op == AIR_MUL || v->op == AIR_AND || v->op == AIR_OR ||
                       v->op == AIR_XOR || v->op == AIR_SHL || v->op == AIR_SHR ||
                       v->op == AIR_SAR);
        if (can_lhs) {
          int commutes = (v->op == AIR_ADD || v->op == AIR_MUL ||
                          v->op == AIR_AND || v->op == AIR_OR || v->op == AIR_XOR);
          int var_shift = (v->op == AIR_SHL || v->op == AIR_SHR || v->op == AIR_SAR) &&
                          f->v[v->b].op != AIR_IMM;
          unsigned cands[2] = {v->a, v->b};
          int ncands = commutes ? 2 : 1;
          for (int ci = 0; ci < ncands && !coalesced; ci++) {
            unsigned cand = cands[ci];
            int r = a->reg[cand];
            if (r < 0 || a->last[cand] != i + 1) continue;
            if (var_shift && r == 1) continue;
            if (i < last_arg_pos && (incoming_gpr_mask & (1u << (unsigned)r)))
              continue;
            if (crosses_div && (AIR_X64_WORD_DIV_FIXED_MASK & (1u << (unsigned)r)))
              continue;
            if (crosses_sh && r == 1) continue;
            if (precise_asm && x64_clobber_blocks_reg(rec, (unsigned)r, 0))
              continue;
            for (int j = 0; j < ngpr; j++) {
              if (gpr_pool[j] == r && g_until[j] == i + 1) {
                a->reg[i] = r;
                g_until[j] = end_use;
                coalesced = 1;
                break;
              }
            }
          }
        }
        int hint = coalesced ? -1 : x64_outgoing_arg_hint(f, a, L, i);
        int pick = -1;
        for (int j = 0; !coalesced && j < ngpr; j++) {
          int r = gpr_pool[j];
          if (i < last_arg_pos && (incoming_gpr_mask & (1u << (unsigned)r)))
            continue;
          if (crosses_div && (AIR_X64_WORD_DIV_FIXED_MASK & (1u << (unsigned)r)))
            continue;
          if (crosses_sh && r == 1) continue;
          if (precise_asm && x64_clobber_blocks_reg(rec, (unsigned)r, 0))
            continue;
          if (g_until[j] <= i) {
            if (pick < 0) pick = j;
            if (hint < 0 || r == hint) { pick = j; break; }
          }
        }
        if (pick >= 0) {
          a->reg[i] = gpr_pool[pick];
          g_until[pick] = end_use;
        } else if (!coalesced && f->nb == 1 && !a->has_calls && !f->nasms &&
                   n_cs_ssa > 0 &&
                   (f->x64_opt_flags & AIR_X64_OPT_GLOBAL_REGALLOC)) {
          /* In 1-block leaf functions, spill to unused callee-saved GPRs
           * before creating stack temp slots (preferring already-opened CS). */
          int cpick = -1, cspare = -1;
          for (int ci = 0; ci < n_cs_ssa; ci++) {
            int cs = cs_ssa[ci];
            if (cs_until[cs] > i) continue;
            if (i < last_arg_pos && (incoming_gpr_mask & (1u << (unsigned)cs)))
              continue;
            if (crosses_div && (AIR_X64_WORD_DIV_FIXED_MASK & (1u << (unsigned)cs)))
              continue;
            if (crosses_sh && cs == 1) continue;
            if (precise_asm && x64_clobber_blocks_reg(rec, (unsigned)cs, 0))
              continue;
            if (cs_ssa_used & (1u << cs)) { cpick = cs; break; }
            if (cspare < 0) cspare = cs;
          }
          if (cpick < 0) cpick = cspare;
          if (cpick >= 0) {
            a->reg[i] = cpick;
            cs_until[cpick] = end_use;
            cs_ssa_used |= (uint16_t)(1u << cpick);
            a->saved_gprs |= (uint16_t)(1u << cpick);
          }
        }
      }
      if (a->reg[i] < 0) {
        if (x64_remat_eligible(f, a, i)) {
          a->spill[i] = X64_REMAT;
          L->remat_values++;
        } else {
          a->spill[i] = x64_temp_slot(&slots, v);
        }
      }
    }
    if (slots > a->slots) a->slots = slots;
  }
  } /* !ra_done */

  /* Compute terminal AIR_RET integer results directly into RAX (L->tmp0). */
  int resident_ret = res && !AIR_X64_WIN64 && f->is_aot && res->sole_local_read &&
      !f->has_setjmp && !f->x64_gnu_setjmp && !f->x64_debug && !f->x64_cfi &&
      air_function_feature_enabled(f, AIR_OPT_FEATURE_X64_ABI_TRANSFER);
  if ((!res || resident_ret) && !f->ret_f64 && !f->sysv_ret_abi && !f->nasms && !f->npins &&
      !L->abi.explicit_profile && L->tmp0==0) {
    for (unsigned k = 0; k < f->nb; k++) {
      const AirBlock *b = &f->block[k];
      if (b->exit != AIR_RET) continue;
      unsigned id = b->result;
      if (id < b->start || id >= b->end || a->last[id] != b->end + 1) continue;
      if (a->spill[id] < -1) continue;
      if (a->nmoves && a->move_off[id+1] != a->move_off[b->end]) continue;
      const AirValue *v = &f->v[id];
      if (air_is_xmm_type(v->type)) continue;
      int op_ok = 0;
      switch (v->op) {
      case AIR_ADD: case AIR_SUB: case AIR_MUL: case AIR_AND: case AIR_OR: case AIR_XOR:
      case AIR_NEG: case AIR_BNOT: case AIR_ZEXT: case AIR_SEXT: case AIR_COPY: case AIR_ZERO:
      case AIR_SHL: case AIR_SHR: case AIR_SAR:
      case AIR_SDIV: case AIR_UDIV:
      case AIR_ICMP: case AIR_SELECT:
      case AIR_VGET: case AIR_FRAME_ADDR: case AIR_DATA_ADDR:
      case AIR_SHORT_ADDR: case AIR_LADDR:
      case AIR_X64_ROR_IMM: case AIR_X64_CTZ: case AIR_X64_TZCNT:
      case AIR_X64_BSR32: case AIR_X64_BSR64: case AIR_X64_BMI: case AIR_X64_CRC32:
      case AIR_F2I: case AIR_F2U: case AIR_BITCAST_F2I:
        op_ok = 1; break;
      case AIR_PIN_GET:
        /* An exact current-frame observer reads reserved RBP, never
           an allocator scratch register. Return it directly in RAX. */
        op_ok = f->nb==1 && f->nv==1 && v->aux==5 &&
                v->type==AIR_U64 &&
                air_function_feature_enabled(f,AIR_OPT_FEATURE_X64_KEEP_FRAME_CHAIN);
        break;
      case AIR_LOAD:
        op_ok = !((v->aux >> 5) & 1); break;
      case AIR_CALL:
        op_ok = !L->graph_splits && !f->calls[v->aux].ret_f64 && !f->calls[v->aux].sysv_ret_abi;
        break;
      default: break;
      }
      if (!op_ok) continue;
      if (res) {
        /* Only redirect the final definition with one exit read. Loads,
         * comparisons and addresses can choose RAX without first copying
         * a destructive input there. Keep all other allocated homes. */
        if ((v->op != AIR_LOAD && v->op != AIR_ICMP && v->op != AIR_ZERO &&
             v->op != AIR_FRAME_ADDR && v->op != AIR_DATA_ADDR) || res->skip[id] ||
            (res->index && res->index[k]) || !res->sole_local_read(res->ctx, id, b->end) ||
            id + 1 != b->end || a->seg_off || a->reg[id] < 0 || a->spill[id] != -1) continue;
      }
      if (a->seg_off) {
        if (a->seg_off[id + 1] - a->seg_off[id] != 1) continue;
        if (a->move_off) {
          unsigned m_lo = a->move_off[id], m_hi = a->move_off[b->end];
          int has_mv = 0;
          for (unsigned mi = m_lo; mi < m_hi; mi++)
            if (a->seg_moves[mi].value == id) { has_mv = 1; break; }
          if (has_mv) continue;
        }
      }
      int tail_clean = 1;
      for (unsigned j = id + 1; j < b->end; j++) {
        if (!a->last[j]) continue;
        AirOp jop = f->v[j].op;
        /* Some negative markers still emit code. Only skip operations
         * known not to touch the unallocated ABI result register. */
        if (jop == AIR_NOP || jop == AIR_IMM) continue;
        tail_clean = 0;
        break;
      }
      if (!tail_clean) continue;
      a->reg[id] = -1;
      a->spill[id] = X64_RET_RAX;
      if (a->seg_off) {
        AirSegment *sg = &a->segments[a->seg_off[id]];
        sg->reg = -1;
        sg->spill = X64_RET_RAX;
      }
    }
  }

  /* 5. Compute outgoing call stack-argument space & final stack frame layout. */
  unsigned max_stack_args = 0;
  L->out_align = L->abi.stack_align < 16 ? 16 : L->abi.stack_align;
  for (unsigned c = 0; c < f->ncalls; c++) {
    const AirCall *call = &f->calls[c];
#if AIR_X64_WIN64
    unsigned sa = call->nargs > x64_abi.n_arg_gprs ? call->nargs - x64_abi.n_arg_gprs : 0;
#else
    if(call->x64_ms_abi) {
      unsigned homes=air_x64_win64_profile.stack.home_bytes / air_x64_win64_profile.stack.slot_bytes;
      unsigned sa=call->nargs<homes?homes:call->nargs;
      if(sa>max_stack_args)max_stack_args=sa;
      continue;
    }
    unsigned gi_c = 0, xi_c = 0, sa = 0;
    for (unsigned j = 0; j < call->nargs; j++) {
      const AirCallArg *arg=&f->call_args[call->arg_start+j];
      if(arg->on_stack.size) {
        sa=air_sysv_arg_slot(sa,arg->on_stack.align);
        if(arg->on_stack.align>L->out_align)L->out_align=arg->on_stack.align;
        sa+=(arg->on_stack.size+7)/8;
      } else if (arg->is_f64) {
        if (xi_c < x64_abi.n_arg_xmms) xi_c++;
        else if(air_x64_vec_arg_bytes(arg->is_f64)>16)return 0;
        else if(arg->is_f64==AIR_ARG_XMM128)sa=((sa+1)&~1u)+2;
        else sa++;
      } else {
        if (gi_c < x64_abi.n_arg_gprs) gi_c++; else sa++;
      }
    }
#endif
    if (sa > max_stack_args) max_stack_args = sa;
  }

  /* PIN_SET can update the addressable pin cell. Preserve the ABI's
     original callee-saved values separately in the regular save area. */
  L->n_saved_gprs = 0;
  /* A preserve_none entry owes no RBX/R12-R15 restoration. They remain
   * valid homes *across ordinary SysV calls*, so keep the allocator's
   * normal across-call palette; omit the entry/exit saves only. */
  for (unsigned i = 0; !f->c_preserve_none && i < L->abi.n_callee_gprs; i++) {
    int r = L->abi.callee_gprs[i];
    if (f->x64_gnu_setjmp || ((a->saved_gprs | L->pinned_mask | L->temp_saved_mask) & (1u << (unsigned)r)))
      L->saved_gpr_list[L->n_saved_gprs++] = r;
  }
  if (classic) {
    /* These registers are volatile to the shared SysV allocator but
     * nonvolatile to TempleOS. Keep existing SysV saves too (RBX is extra). */
    static const int preserved[] = {6, 7, 10, 11};
    for (unsigned j = 0; j < sizeof preserved/sizeof *preserved; ++j)
      L->saved_gpr_list[L->n_saved_gprs++] = preserved[j];
  }
  L->saved_gpr_bytes = L->n_saved_gprs * 8;

  L->n_saved_xmms = 0;
#if AIR_X64_WIN64
  for (int i = 0; i < x64_abi.n_saved_xmms; i++) {
    int r = x64_abi.saved_xmms[i];
    if (a->saved_xmms & (1u << (unsigned)r))
      L->saved_xmm_list[L->n_saved_xmms++] = r;
  }
#endif

  int off = L->saved_gpr_bytes;
  off += f->npins * 8;
  L->pin_base_disp = -off;
  if (L->n_saved_xmms > 0) {
    off = (off + 15) & ~15;
    off += L->n_saved_xmms * 16;
    L->saved_xmm_base_disp = -off;
  }
  off += (int)a->var_slots * 8;
  L->var_base_disp = -off;
  if(!res)off += (int)a->slots * 8; /* one physical spill bank in residency mode */
  L->spill_base_disp = -off;
  if (!have_fn_flags || (fn_flags & AIR_BLK_HAS_FMA)) {
    for (unsigned i = 0; i < f->nv; ++i) {
      const AirValue *v = &f->v[i];
      if (v->op == AIR_FMA && a->reg[v->c] < 0 && f->v[v->c].op == AIR_IMM) {
        off += 8;
        L->fma_lit_disp = -off;
        break;
      }
    }
  }
  if (L->pinned_mask && a->has_calls) {
    off += 8;
    L->call_tmp_disp = -off;
  }
  /* Stack alignment is a minimum: 16 is required by the internal 128-bit
   * XMM save areas even when a client profile asks for less. */
  const unsigned frame_align = L->abi.stack_align < 16 ? 16 : L->abi.stack_align;
  const int align_mask = (int)frame_align - 1;
  int ef = (f->extra_frame + align_mask) & ~align_mask;
  off += ef;
  L->extra_base_disp = -off;
  int have_xmm_home=0;
  for(unsigned j=0;j<x64_abi.n_arg_xmms;j++)if(L->xmm_arg_home[j]){
    have_xmm_home=1;
    off=(off+15)&~15;
    /* A YMM argument home can escape directly under -fconserve-stack.
     * Reserve 64 bytes (32 + 31 rounded to 16) so a runtime round-up to
     * 32 stays inside the slot while keeping `off` 16-byte aligned for
     * va_base_disp, frame_base_disp, and scalar_home_base. */
    off+=(L->zmm_arg_mask&(1u<<j))?128:(L->ymm_arg_mask&(1u<<j))?64:16;
    L->xmm_arg_home[j]=-off;
  }
  if(have_va){off=(off+15)&~15;off+=176;L->va_base_disp=-off;}
  /* HolyC frame: [frame_base - frame_size .. frame_base + neg_span + 16].
   * Omit dead frame padding when no live AIR_FRAME_ADDR / neg_span / extra_frame exists. */
  int h_neg = needs_frame_storage ? ((f->neg_span + 16 + align_mask) & ~align_mask) : 0;
  int h_pos = needs_frame_storage ? ((eff_frame_size + align_mask) & ~align_mask) : 0;
  off += h_neg;
  L->frame_base_disp = -off;
  off += h_pos;

  if (L->scalar_home_mask) {
    off += 8 * __builtin_popcount(L->scalar_home_mask);
    L->scalar_home_base = -off;
    for (unsigned j = 0; j < f->argc; j++)
      if (L->arg_loc[j] < 0)
        L->arg_loc[j] = x64_scalar_home_disp(L, (unsigned)~L->arg_loc[j]);
  }

  int out_bytes = (int)max_stack_args * 8;
  if (a->has_calls) out_bytes += (int)L->abi.shadow_space;
  int out_mask = (int)L->out_align - 1;
  L->out_arg_bytes = (out_bytes + out_mask) & ~out_mask;
  off += L->out_arg_bytes;

  /* Ensure (saved_gpr_bytes + frame_sub) is aligned to the requested stack
   * alignment (push rbp leaves rsp 16-byte aligned on entry). */
  int total_below_rbp = (off + align_mask) & ~align_mask;
  L->frame_sub = total_below_rbp - L->saved_gpr_bytes;

  int uses_stack_arg = 0;
  for (unsigned i = 0; i < f->argc; i++)
    if (!L->arg_is_reg[i]) uses_stack_arg = 1;
  int dynamic_stack = 0;
  if (have_fn_flags) dynamic_stack = (fn_flags & AIR_BLK_HAS_DYN_STACK) != 0;
  else for(unsigned i=0;i<f->nv;i++)if(f->v[i].op==AIR_STACK_ALLOC||f->v[i].op==AIR_STACK_RESTORE){dynamic_stack=1;break;}
  L->dynamic_stack = dynamic_stack;
  L->leaf_noframe = !air_function_feature_enabled(f,AIR_OPT_FEATURE_X64_KEEP_FRAME_CHAIN) &&
                    !f->x64_realign_rsp && L->abi.stack_align <= 16 &&
                    !dynamic_stack && !live_frame_ref && !have_va && !have_xmm_home && !a->has_calls && !uses_stack_arg &&
                    L->n_saved_gprs == 0 && L->n_saved_xmms == 0 &&
                    f->npins == 0 && a->var_slots == 0 && a->slots == 0 &&
                    f->extra_frame == 0 && eff_frame_size == 0 && f->neg_span == 0 &&
                    f->nasms == 0 && !L->fma_lit_disp;
  {
    static int alloc_census = -1;
    if (alloc_census < 0) alloc_census = getenv("AIR_ALLOC_CENSUS") != NULL;
    if (alloc_census)
      fprintf(stderr, "ALLOC_CENSUS kind=%s nv=%u nb=%u slots=%u remats=%u moves=%u\n",
              ra_done ? "x64ra" : "local",
              f->nv, f->nb, a->slots, L->remat_values, a->nmoves);
  }

  free(clobber_records);
  {
    static int alloc_verify_on = -1;
    if (alloc_verify_on < 0)
      alloc_verify_on = getenv("AIR_ALLOC_VERIFY") != NULL;
    if (alloc_verify_on && !x64_verify_allocation(f, a, L))
      return 0;
  }
  return 1;
}

/* Check whether a->seg_moves explicitly reloads value `v` after `call_pos`
 * (covering merged pre-call/post-call segments that share the same volatile reg
 * across a save/reload bridge). */
static inline int x64_seg_bridged_after_call(const AirFunction *f,
                                             const AirAllocation *a,
                                             unsigned v, unsigned call_pos,
                                             unsigned seg_end) {
  if (!a->nmoves || !a->move_off || !a->seg_moves) return 0;
  unsigned lim = seg_end < f->nv ? seg_end : f->nv;
  for (unsigned pos = call_pos + 1u; pos < lim; pos++) {
    for (unsigned j = a->move_off[pos]; j < a->move_off[pos + 1u]; j++) {
      if (a->seg_moves[j].value == v && a->seg_moves[j].load) return 1;
    }
  }
  return 0;
}

/* CompCert Allocation.v-style post-RA validator (opt-in via AIR_ALLOC_VERIFY=1
 * or direct unit test calls; zero overhead in normal compiles). Verifies:
 *  - Every live value has a valid register (outside rsp/rbp/scratch/pinned) or
 *    in-bounds spill slot (or valid segment entries).
 *  - No two simultaneously live values (excluding same-var stable-home VGETs)
 *    overlap in the same physical register.
 *  - No non-bridged value live strictly across an AIR_CALL resides in a
 *    caller-saved register.
 *  - No value live across DIV/MOD/UMULHI occupies RAX/RDX, nor RCX across var shift. */
static inline int x64_verify_allocation(const AirFunction *f,
                                        const AirAllocation *a,
                                        const X64Layout *L) {
  if (!f || !a || !L || !f->v || !f->block) return 0;
  uint16_t forbidden_gpr = (uint16_t)((1u << 4) | (1u << 5) |
      (1u << L->tmp0) | (1u << L->tmp1) | (L->tmp2_used ? 0u : (1u << L->tmp2)) | L->pinned_mask);
  uint16_t forbidden_xmm = (uint16_t)((1u << x64_xmm_tmp0) | (1u << x64_xmm_tmp1));
  uint16_t cs_gpr_mask = a->saved_gprs;
  uint16_t cs_xmm_mask = a->saved_xmms;
  /* Persistent var_reg/frame_reg homes may be legitimately aliased by multiple
   * simultaneous AIR_VGETs or promoted AIR_LOADs of the same stable home. */
  uint16_t home_gpr_mask = 0, home_xmm_mask = 0;
  for (unsigned vi = 0; vi < f->nvars && a->var_reg; vi++) {
    int vr = a->var_reg[vi];
    if (vr >= 0 && vr < 16) {
      if (air_is_xmm_type(f->vars[vi].type)) home_xmm_mask |= (uint16_t)(1u << (unsigned)vr);
      else home_gpr_mask |= (uint16_t)(1u << (unsigned)vr);
    }
  }
  for (unsigned s = 0; s < X64_FRAME_WORDS; s++) {
    if (L->registered_frame_slots & (UINT64_C(1) << s))
      home_gpr_mask |= (uint16_t)(1u << L->frame_regs[s]);
  }

  for (unsigned k = 0; k < f->nb; k++) {
    const AirBlock *b = &f->block[k];
    unsigned arg_last_gpr[16] = {0}, arg_last_xmm[16] = {0};
    if (k == 0 && L->arg_is_reg && L->arg_loc) {
      for (unsigned i = b->start; i < b->end; i++) {
        const AirValue *av = &f->v[i];
        if (av->op == AIR_ARG && a->last[i] && av->imm < f->argc &&
            L->arg_is_reg[av->imm] && !air_x64_vec_arg_bytes(f->param_f64[av->imm])) {
          int ar = L->arg_loc[av->imm];
          if (ar >= 0 && ar < 16) {
            if (air_is_xmm_type(av->type)) arg_last_xmm[ar] = i + 1u;
            else arg_last_gpr[ar] = i + 1u;
          }
        }
      }
    }
    unsigned call_pos[64], div_pos[64], sh_pos[64];
    unsigned ncalls = 0, ndivs = 0, nsh = 0;
    for (unsigned i = b->start; i < b->end; i++) {
      AirOp op = f->v[i].op;
      if (op == AIR_CALL || op == AIR_BOUNDS_CHECK) {
        if (ncalls < 64) call_pos[ncalls++] = i;
      } else if (op == AIR_SDIV || op == AIR_UDIV || op == AIR_SMOD ||
                 op == AIR_UMOD || op == AIR_UMULHI) {
        if (ndivs < 64) div_pos[ndivs++] = i;
      } else if ((op == AIR_SHL || op == AIR_SHR || op == AIR_SAR) &&
                 f->v[i].b < f->nv && f->v[f->v[i].b].op != AIR_IMM) {
        if (nsh < 64) sh_pos[nsh++] = i;
      }
    }

    int gpr_own[16], xmm_own[16];
    unsigned gpr_end[16], xmm_end[16];
    for (int r = 0; r < 16; r++) {
      gpr_own[r] = xmm_own[r] = -1;
      gpr_end[r] = xmm_end[r] = 0;
    }

    for (unsigned i = b->start; i < b->end; i++) {
      for (int r = 0; r < 16; r++) {
        if (gpr_own[r] >= 0 && gpr_end[r] <= i) gpr_own[r] = -1;
        if (xmm_own[r] >= 0 && xmm_end[r] <= i) xmm_own[r] = -1;
      }
      if (!a->last[i]) continue;
      const AirValue *v = &f->v[i];
      if (v->op == AIR_NOP || v->op == AIR_IMM ||
          v->op == AIR_STORE || v->op == AIR_VSET || v->op == AIR_PIN_SET ||
          v->op == AIR_RAW_ASM || v->op == AIR_X64_PAUSE || v->op == AIR_PREFETCH ||
          v->op == AIR_MEMCPY_SMALL || v->op == AIR_MEMSET_SMALL ||
          v->op == AIR_V128_STORE || v->op == AIR_V128_BIN_MEM ||
          v->op == AIR_V128_LANE_MEM || v->op == AIR_V256_LANE_MEM ||
          v->op == AIR_V128_FMA_ACCUM_MEM || v->op == AIR_X64_V128_MOVNTDQ)
        continue;
      int sp = a->spill[i];
      if (sp < -1) continue; /* Folded/remat/fused sentinel. */

      int is_xmm = air_is_xmm_type(v->type);
      if (is_xmm && a->reg[i] < 0 && sp < 0 && L->holes && L->holes->residency &&
          L->holes->residency->has_fp_gpr && L->holes->residency->loc_at) {
        int lr = -1, lsp = -1;
        if (L->holes->residency->loc_at(L->holes->residency->ctx, i, i, 2, &lr, &lsp) > 0 &&
            lr < 0 && x64_spill_is_fp_gpr(lsp)) {
          unsigned gr = x64_spill_fp_gpr(lsp);
          uint16_t gbit = (uint16_t)(1u << gr);
          if (gr >= 16 || (forbidden_gpr & gbit) || !(cs_gpr_mask & gbit)) {
            fprintf(stderr, "AIR_ALLOC_VERIFY fail: invalid fp_gpr=%u v=%u\n", gr, i);
            return 0;
          }
          continue;
        }
      }
      unsigned words = x64_spill_words(v);
      /* On Win64 even XMM6..15 preserve only the low 128 bits. */
      uint16_t preserved = is_xmm ? (words > 2 ? 0 : cs_xmm_mask) : cs_gpr_mask;
      if (sp >= 0 && ((unsigned)sp >= a->slots || !words ||
          words > a->slots - (unsigned)sp || (unsigned)sp % words)) {
        fprintf(stderr, "AIR_ALLOC_VERIFY fail: spill=%d words=%u slots=%u v=%u\n",
                sp, words, a->slots, i);
        return 0;
      }
      if (a->seg_off && a->seg_off[i] < a->seg_off[i + 1]) {
        for (unsigned si = a->seg_off[i]; si < a->seg_off[i + 1]; si++) {
          const AirSegment *sg = &a->segments[si];
          if (sg->end <= sg->start) {
            fprintf(stderr, "AIR_ALLOC_VERIFY fail: empty seg v=%u\n", i);
            return 0;
          }
          if (sg->reg >= 0) {
            if (sg->reg >= 16)
              return 0;
            uint16_t bit = (uint16_t)(1u << (unsigned)sg->reg);
            if ((is_xmm ? forbidden_xmm : forbidden_gpr) & bit) {
              fprintf(stderr, "AIR_ALLOC_VERIFY fail: forbidden seg reg=%d v=%u\n", sg->reg, i);
              return 0;
            }
            if (k == 0) {
              unsigned lim = is_xmm ? arg_last_xmm[sg->reg] : arg_last_gpr[sg->reg];
              int self_arg = sg->start == i && v->op == AIR_ARG && v->imm < f->argc &&
                             L->arg_is_reg && L->arg_is_reg[v->imm] && L->arg_loc[v->imm] == sg->reg;
              int stable_vget = sg->start == i && v->op == AIR_VGET && a->var_reg &&
                                v->imm < f->nvars && a->var_reg[v->imm] == sg->reg;
              if (sg->start < lim && !self_arg && !stable_vget) {
                fprintf(stderr, "AIR_ALLOC_VERIFY fail: seg reg=%d clobbers incoming arg v=%u\n",
                        sg->reg, i);
                return 0;
              }
            }
            {
              for (unsigned ci = 0; ci < ncalls; ci++) {
                if (sg->start < call_pos[ci] && sg->end > call_pos[ci] + 1u &&
                    !(preserved & bit) &&
                    (words > 2 || (x64_call_clob_mask(f, call_pos[ci], is_xmm, cs_gpr_mask) & bit)) &&
                    !x64_seg_bridged_after_call(f, a, i, call_pos[ci], sg->end)) {
                  fprintf(stderr, "AIR_ALLOC_VERIFY fail: seg reg=%d crosses call=%u v=%u\n", sg->reg, call_pos[ci], i);
                  return 0;
                }
              }
            }
            if (!is_xmm) {
              for (unsigned di = 0; di < ndivs; di++)
                if (sg->start < div_pos[di] && sg->end > div_pos[di] + 1u &&
                    (AIR_X64_WORD_DIV_FIXED_MASK & bit)) {
                  fprintf(stderr, "AIR_ALLOC_VERIFY fail: seg reg=%d crosses div=%u v=%u\n", sg->reg, div_pos[di], i);
                  return 0;
                }
              for (unsigned hi = 0; hi < nsh; hi++)
                if (sg->start < sh_pos[hi] && sg->end > sh_pos[hi] + 1u &&
                    sg->reg == 1) {
                  fprintf(stderr, "AIR_ALLOC_VERIFY fail: seg rcx crosses shift=%u v=%u\n", sh_pos[hi], i);
                  return 0;
                }
            }
          } else if (sg->spill >= 0 &&
                     ((unsigned)sg->spill >= a->slots || words > a->slots - (unsigned)sg->spill ||
                      ((unsigned)sg->spill % words))) {
            fprintf(stderr, "AIR_ALLOC_VERIFY fail: seg spill=%d >= slots=%u v=%u\n", sg->spill, a->slots, i);
            return 0;
          }
        }
        continue;
      }

      int r = a->reg[i];
      unsigned end = a->last[i];
      if (r >= 0) {
        if (r >= 16) return 0;
        uint16_t bit = (uint16_t)(1u << (unsigned)r);
        if ((is_xmm ? forbidden_xmm : forbidden_gpr) & bit) {
          fprintf(stderr, "AIR_ALLOC_VERIFY fail: forbidden reg=%d v=%u op=%d\n", r, i, (int)v->op);
          return 0;
        }
        if (k == 0) {
          unsigned lim = is_xmm ? arg_last_xmm[r] : arg_last_gpr[r];
          int self_arg = v->op == AIR_ARG && v->imm < f->argc &&
                         L->arg_is_reg && L->arg_is_reg[v->imm] && L->arg_loc[v->imm] == r;
          int stable_vget = v->op == AIR_VGET && a->var_reg &&
                            v->imm < f->nvars && a->var_reg[v->imm] == r;
          if (i < lim && !self_arg && !stable_vget) {
            fprintf(stderr, "AIR_ALLOC_VERIFY fail: reg=%d clobbers incoming arg v=%u op=%d\n",
                    r, i, (int)v->op);
            return 0;
          }
        }
        int is_home_alias = ((is_xmm ? home_xmm_mask : home_gpr_mask) & bit) != 0;
        if (!is_home_alias) {
          int *own = is_xmm ? xmm_own : gpr_own;
          unsigned *oend = is_xmm ? xmm_end : gpr_end;
          int same_arg = own[r] >= 0 && f->v[own[r]].op == AIR_ARG &&
                         v->op == AIR_ARG && f->v[own[r]].imm == v->imm;
          int same_ra_obj = own[r] >= 0 && L->holes && L->holes->residency &&
                            L->holes->residency->ids &&
                            L->holes->residency->ids[own[r]] != 0 &&
                            L->holes->residency->ids[own[r]] == L->holes->residency->ids[i];
          if (!same_arg && !same_ra_obj && own[r] >= 0 && oend[r] > i + 1u) {
            fprintf(stderr, "AIR_ALLOC_VERIFY fail: reg=%d overlap v1=%d(end=%u) v2=%u\n",
                    r, own[r], oend[r], i);
            return 0;
          }
          own[r] = (int)i;
          oend[r] = (same_arg && oend[r] > end) ? oend[r] : end;
        }
        {
          for (unsigned ci = 0; ci < ncalls; ci++) {
            if (i < call_pos[ci] && end > call_pos[ci] + 1u && !(preserved & bit) &&
                (words > 2 || (x64_call_clob_mask(f, call_pos[ci], is_xmm, cs_gpr_mask) & bit)) &&
                !(L->graph_splits && sp >= 0 && f->v[call_pos[ci]].op == AIR_CALL &&
                  L->holes && L->holes->residency &&
                  x64ra_bridge_recorded(L->holes->residency, call_pos[ci], is_xmm, (unsigned)r, sp))) {
              fprintf(stderr, "AIR_ALLOC_VERIFY fail: reg=%d crosses call=%u v=%u end=%u\n",
                      r, call_pos[ci], i, end);
              return 0;
            }
          }
        }
        if (!is_xmm) {
          for (unsigned di = 0; di < ndivs; di++)
            if (i < div_pos[di] && end > div_pos[di] + 1u &&
                (AIR_X64_WORD_DIV_FIXED_MASK & bit)) {
              fprintf(stderr, "AIR_ALLOC_VERIFY fail: reg=%d crosses div=%u v=%u\n", r, div_pos[di], i);
              return 0;
            }
          for (unsigned hi = 0; hi < nsh; hi++)
            if (i < sh_pos[hi] && end > sh_pos[hi] + 1u && r == 1) {
              fprintf(stderr, "AIR_ALLOC_VERIFY fail: rcx crosses shift=%u v=%u\n", sh_pos[hi], i);
              return 0;
            }
        }
      }
    }
  }
  return 1;
}

static inline int x64_allocate_with_args(const AirFunction *f, AirAllocation *a,
                                         X64Layout *L, X64ArgScratch *scratch) {
  L->ps = NULL;
  return x64_allocate_mode(f,a,L,scratch,0,NULL,0,NULL);
}

static inline int x64_allocate(const AirFunction *f, AirAllocation *a, X64Layout *L) {
  return x64_allocate_with_args(f,a,L,NULL);
}

static inline int32_t x64_spill_disp(const X64Layout *L, int slot) {
  return L->spill_base_disp + slot * 8;
}

/* Width-polymorphic vector register/memory helpers keyed by concrete byte width
 * (16 = XMM SSE2/VEX.128, 32 = YMM VEX.256, 64 = ZMM EVEX.512). */
static inline void x64_vec_mov(X64Stream *s, unsigned vb, unsigned dst, unsigned src) {
  if (vb == 64u) x64_vmovapd_zmm(s, dst, src);
  else if (vb == 32u) x64_vmovapd(s, dst, src);
  else x64_movapd(s, dst, src);
}
static inline void x64_vec_load(X64Stream *s, unsigned vb, unsigned reg,
                                unsigned base, int32_t disp) {
  if (vb == 64u) x64_zmm_load(s, reg, base, disp);
  else if (vb == 32u) x64_ymm_load(s, reg, base, disp);
  else x64_movdqu_ldst(s, reg, base, disp, 0);
}
static inline void x64_vec_load_scaled_disp(X64Stream *s, unsigned vb, unsigned reg,
                                            unsigned base, int idx, unsigned scale,
                                            int32_t disp) {
  if (idx < 0) { x64_vec_load(s, vb, reg, base, disp); return; }
  if (vb == 32u) x64_ymm_load_scaled_disp(s, reg, base, (unsigned)idx, scale, disp);
  else if (vb == 16u) x64_movdqu_ldst_scaled_disp(s, reg, base, (unsigned)idx, scale, disp, 0);
  else s->failed = 1;
}
static inline void x64_vec_store(X64Stream *s, unsigned vb, unsigned reg,
                                 unsigned base, int32_t disp) {
  if (vb == 64u) x64_zmm_store(s, reg, base, disp);
  else if (vb == 32u) x64_ymm_store(s, reg, base, disp);
  else x64_movdqu_ldst(s, reg, base, disp, 1);
}
static inline void x64_vec_store_scaled_disp(X64Stream *s, unsigned vb, unsigned reg,
                                             unsigned base, int idx, unsigned scale,
                                             int32_t disp) {
  if (idx < 0) { x64_vec_store(s, vb, reg, base, disp); return; }
  if (vb == 32u) x64_ymm_store_scaled_disp(s, reg, base, (unsigned)idx, scale, disp);
  else if (vb == 16u) x64_movdqu_ldst_scaled_disp(s, reg, base, (unsigned)idx, scale, disp, 1);
  else s->failed = 1;
}

/* Fold into the two reserved SIMD temporaries. A spill reload can alias x,
 * so read src into t first. A register-resident src may still be live. */
static inline void x64_reduce(X64Stream *s, unsigned vb, unsigned src, unsigned dst,
                              AirType elem, int is_xor) {
  unsigned x = x64_xmm_tmp0, t = x64_xmm_tmp1;
  unsigned op = is_xor ? 0xef : 0xd4; /* pxor or paddq */
  if (!is_xor && elem == AIR_U32) {
    /* REDUCE returns a full U64 sum. Pair zero-extended dwords before
     * folding qwords so carries survive until the scalar consumer. */
    if (vb == 64) {
      x64_zmm_op_imm(s, 2, t, src, 1, 1, 1, 0x73, 32); /* vpsrlq */
      x64_zmm_op_imm(s, 6, x, src, 1, 1, 1, 0x73, 32); /* vpsllq */
      x64_zmm_op_imm(s, 2, x, x, 1, 1, 1, 0x73, 32);
      x64_zmm_op(s, x, x, t, 1, 1, 1, op);
    } else if (vb == 32) {
      x64_ymm_op_imm(s, 2, t, src, 1, 0x73, 32);
      x64_ymm_op_imm(s, 6, x, src, 1, 0x73, 32);
      x64_ymm_op_imm(s, 2, x, x, 1, 0x73, 32);
      x64_ymm_op(s, x, x, t, 1, op);
    } else {
      x64_pd_op_imm(s, 0x70, t, src, 0xb1); /* swap adjacent dwords */
      x64_movapd(s, x, src);
      x64_pshift_imm(s, 0x73, 2, t, 32);
      x64_pshift_imm(s, 0x73, 2, x, 32);
      x64_pd_op(s, op, x, t);
    }
    src = x;
  }
  if (vb == 64) {
    /* AVX-512F vshufi32x4: exchange 256-bit halves, then adjacent
     * 128-bit quarters. No DQ, VL or BW requirement. */
    x64_zmm_op_imm(s, t, src, src, 1, 3, 0, 0x43, 0x4e);
    x64_zmm_op(s, x, src, t, 1, 1, 1, op);
    x64_zmm_op_imm(s, t, x, x, 1, 3, 0, 0x43, 0xb1);
    x64_zmm_op(s, x, x, t, 1, 1, 1, op);
    src = x;
  } else if (vb == 32) {
    x64_vex256_map(s, t, src, src, 1, 3);
    x64_put(s, 0x46, 1); /* vperm2i128 */
    x64_put(s, x64_modrm(t, src), 1);
    x64_put(s, 0x01, 1);
    x64_ymm_op(s, x, src, t, 1, op);
    src = x;
  }
  x64_pd_op_imm(s, 0x70, t, src, 0x4e); /* swap qwords */
  x64_pd_op(s, op, t, src);
  unsigned width = air_svec_elem_bytes(elem);
  if (is_xor && width < 8) {
    x64_pd_op_imm(s, 0x70, x, t, 0xb1);
    x64_pd_op(s, op, t, x);
    for (unsigned step = 2; step >= width; step /= 2) {
      if (vb == 32) {
        x64_ymm_op_imm(s, 2, x, t, 1, 0x73, step * 8);
      } else {
        x64_movapd(s, x, t);
        x64_pshift_imm(s, 0x73, 2, x, step * 8);
      }
      x64_pd_op(s, op, t, x);
    }
  }
  x64_movq_f2i(s, dst, t, vb > 16);
  /* Sign extension distributes over XOR, so extend just the final lane. */
  if (is_xor && width < 8) {
    if (air_int_signed(elem)) x64_sext(s, dst, dst, width);
    else x64_zext(s, dst, dst, width);
  }
}

/* Home changes scheduled for one value position: saves run before reloads. */
static unsigned x64_remat_gpr(X64Stream *s, const AirFunction *f,
                              const AirAllocation *a, const X64Layout *L,
                              unsigned id, unsigned scratch);
static unsigned x64_remat_xmm(X64Stream *s, const AirFunction *f,
                              const AirAllocation *a, const X64Layout *L,
                              unsigned id, unsigned scratch_xmm);

static inline int x64_run_seg_moves(X64Stream *s, const AirFunction *f,
                                     const AirAllocation *a, const X64Layout *L,
                                     unsigned pos) {
  if (!a->nmoves || pos>=f->nv || a->move_off[pos]==a->move_off[pos+1]) return 1;
  for (unsigned j = a->move_off[pos]; j < a->move_off[pos + 1]; j++) {
    if (!x64_ensure(s,16)) return 0;
    const AirSegMove *m = &a->seg_moves[j];
    const AirValue *mv = &f->v[m->value];
    int fpr = air_is_float_type(mv->type);
    unsigned vb = air_val_vec_bytes(mv);
    if (m->load) {
      if (m->slot == X64_REMAT) {
        if (fpr) (void)x64_remat_xmm(s, f, a, L, m->value, (unsigned)m->reg);
        else (void)x64_remat_gpr(s, f, a, L, m->value, (unsigned)m->reg);
        if (s->failed) return 0;
      } else if (vb) {
        x64_vec_load(s, vb, (unsigned)m->reg, 5 /* rbp */, x64_spill_disp(L, m->slot));
      } else if (fpr) {
        x64_movsd_load(s, (unsigned)m->reg, 5 /* rbp */, x64_spill_disp(L, m->slot));
      } else {
        x64_load_mem(s, (unsigned)m->reg, 5 /* rbp */, x64_spill_disp(L, m->slot), 8, 0);
      }
    } else {
      if (vb) x64_vec_store(s, vb, (unsigned)m->reg, 5 /* rbp */, x64_spill_disp(L, m->slot));
      else if (fpr) x64_movsd_store(s, 5 /* rbp */, x64_spill_disp(L, m->slot), (unsigned)m->reg);
      else x64_store_mem(s, 5 /* rbp */, x64_spill_disp(L, m->slot), (unsigned)m->reg, 8);
    }
  }
  return x64_ensure(s,512);
}

/* Ordinary allocations have exactly one home. A split range has both a
 * register and a spill slot, but uses the slot only while the call owns
 * that register. Split ranges have a bounded distance to that one call,
 * avoiding side arrays or whole-block rescans in the common emitter. */
static int x64_graph_call_bridge(X64Stream *s, const AirFunction *f, const AirAllocation *a,
                                 const X64Layout *l, const AirBlock *b, unsigned pos, int load) {
  (void)f; (void)a; (void)b;
  const X64RaBinding *ra=l->holes?l->holes->residency:NULL;
  if(!ra) return 1;
  /* Exact selected machine-clobber events, including values whose
   * definition and last use are in different blocks. */
  for(unsigned k=ra->bridge_head[pos];k;k=ra->bridge[k].next){
    X64RaBridge v=ra->bridge[k];int d=x64_spill_disp(l,v.slot);
    if(!x64_ensure(s,24))return 0;
    if(v.vec_bytes){if(load)x64_vec_load(s,v.vec_bytes,v.reg,5,d);else x64_vec_store(s,v.vec_bytes,v.reg,5,d);}
    else if(v.cls){if(load)x64_movsd_load(s,v.reg,5,d);else x64_movsd_store(s,5,d,v.reg);}
    else{if(load)x64_load_mem(s,v.reg,5,d,8,0);else x64_store_mem(s,5,d,v.reg,8);}
  }
  return 1;
}
static inline int32_t x64_var_disp(const X64Layout *L, int slot) {
  return L->var_base_disp + slot * 8;
}
static inline int32_t x64_pin_disp(const X64Layout *L, int idx) {
  return L->pin_base_disp + idx * 8;
}

/* Re-emit a rematerialized value into scratch. Every form here preserves
 * EFLAGS, so a use between a compare and its branch stays valid. */
static unsigned x64_remat_gpr(X64Stream *s, const AirFunction *f,
                              const AirAllocation *a, const X64Layout *L,
                              unsigned id, unsigned scratch) {
  const AirValue *v = &f->v[id];
  switch (v->op) {
  case AIR_LOAD: {
    unsigned base_reg = 0;
    int32_t disp = 0;
    if (!x64_remat_load_plan(f, a, L, id, &base_reg, &disp)) {
      s->failed = 1;
      break;
    }
    int width = v->aux & 0xf;
    int is_signed = (v->aux >> 4) & 1;
    x64_load_mem(s, scratch, base_reg, disp, width, is_signed);
    break;
  }
  case AIR_FRAME_ADDR:
    x64_frame_address(s, scratch, (int64_t)L->frame_base_disp + (int64_t)v->imm);
    break;
  case AIR_PIN_ADDR:
    x64_lea_disp(s, scratch, 5 /* rbp */, x64_pin_disp(L, v->aux));
    break;
  case AIR_DATA_ADDR: {
    unsigned site = x64_lea_rip(s, scratch);
    if (!x64_record_blob_ref(L->remat_off, site, v->aux, (int64_t)v->imm, 0)) s->failed = 1;
    break;
  }
  case AIR_SHORT_ADDR: {
    unsigned site = x64_lea_rip(s, scratch);
    if (!x64_record_blob_ref(L->remat_off, site, v->aux, 0, 1)) s->failed = 1;
    break;
  }
  case AIR_LADDR: {
    unsigned site = x64_lea_rip(s, scratch);
    if (!x64_record_laddr(L->remat_off, site, (unsigned)v->aux)) s->failed = 1;
    break;
  }
  case AIR_X64_ABS_ADDR32: {
    unsigned sign = v->type == AIR_I64;
    if (sign) {
      /* Keep the sign-extended form for the high canonical kernel image. */
      x64_put_rex_opt(s, 1, 0, 0, scratch);
      x64_put(s, 0xc7, 1);
      x64_put(s, x64_modrm(0, scratch), 1);
    } else {
      x64_put_rex_opt(s, 0, 0, 0, scratch);
      x64_put(s, 0xb8u + (scratch & 7u), 1);
    }
    unsigned site = s->len;
    x64_put(s, 0, 4);
    if (!x64_record_blob_ref(L->remat_off, site, v->aux, (int64_t)v->imm, 3 + (int)sign))
      s->failed = 1;
    break;
  }
  default:
    s->failed = 1; /* The allocator marks only the forms above. */
    break;
  }
  return scratch;
}

static unsigned x64_remat_xmm(X64Stream *s, const AirFunction *f,
                              const AirAllocation *a, const X64Layout *L,
                              unsigned id, unsigned scratch_xmm) {
  const AirValue *v = &f->v[id];
  unsigned base_reg = 0;
  int32_t disp = 0;
  if (v->op != AIR_LOAD || !x64_remat_load_plan(f, a, L, id, &base_reg, &disp)) {
    s->failed = 1;
    return scratch_xmm;
  }
  x64_scalar_load(s, scratch_xmm, base_reg, disp, v->type == AIR_F32);
  return scratch_xmm;
}

static inline void x64_selected_home(X64Stream *s,const AirAllocation *a,const X64Layout *l,
                                     unsigned id,int def,int *r,int *sp){
  const X64RaBinding *p=l->holes?l->holes->residency:NULL;
  /* The terminal marker supersedes the earlier residency assignment. */
  if (p && def && a->spill[id] == X64_RET_RAX) {
    *r = -1;
    *sp = X64_RET_RAX;
    return;
  }
  if(p&&p->loc_at){int rc=p->loc_at(p->ctx,id,s->value_pos,def,r,sp);
    if(rc>0)return;if(rc<0){s->failed=1;*r=*sp=-1;return;}}
  air_home_at(a,id,s->value_pos,r,sp);
}
static inline void x64_var_home(const AirAllocation *a,const X64Layout *L,
                                unsigned pos,unsigned vid,int *r,int *sp){
  const X64RaBinding *p=L->holes?L->holes->residency:NULL;
  if(p&&p->var_at&&p->var_at(p->ctx,pos,r,sp))return;
  *r=a->var_reg[vid];*sp=a->var_slot[vid];
}
static unsigned x64_read_gpr(X64Stream *s, const AirFunction *f,
                             const AirAllocation *a, const X64Layout *L,
                             unsigned id, unsigned scratch) {
  if (L->redir_val == id) return L->redir_reg;
  int reg, spill;
  x64_selected_home(s,a,L,id,0,&reg,&spill);
  if (reg >= 0) return (unsigned)reg;
  if (f->v[id].op == AIR_IMM) {
    uint64_t imm = f->v[id].imm;
    if (air_int_width(f->v[id].type) == 32) imm &= UINT32_MAX;
    x64_imm(s, scratch, imm);
    return scratch;
  }
  if (spill == X64_REMAT) return x64_remat_gpr(s, f, a, L, id, scratch);
  if(L->holes&&L->holes->residency&&spill<0){s->failed=1;return scratch;}
  int32_t disp = x64_spill_disp(L, spill);
  if (!L->leaf_noframe && L->rbp_cache && s->len == L->rbp_cache->end &&
      disp == L->rbp_cache->disp) {
    unsigned cached = L->rbp_cache->reg;
    if (cached != L->tmp0 && cached != L->tmp1 && cached != L->tmp2) return cached;
    x64_mov(s, scratch, cached);
    if (scratch != cached) L->rbp_cache->end = UINT_MAX;
    return scratch;
  }
  unsigned pre_len = s->len;
  x64_load_mem(s, scratch, 5 /* rbp */, disp, 8, 0);
  if (!L->leaf_noframe && L->rbp_cache && pre_len == L->rbp_cache->end &&
      scratch != L->rbp_cache->reg && disp != L->rbp_cache->disp)
    L->rbp_cache->end = s->len;
  return scratch;
}

/* Definitions keep their first home; operands of a later machine operation
 * may have moved. Fold markers are immutable selection metadata instead. */
static inline int x64_reg_at(const AirAllocation *a,unsigned id,unsigned pos) {
  if (!a->seg_off) return a->reg[id];
  int r,h; air_home_at(a,id,pos,&r,&h); return r;
}
static inline int x64_spill_at(const AirAllocation *a,unsigned id,unsigned pos) {
  if (!a->seg_off) return a->spill[id];
  int r,h; air_home_at(a,id,pos,&r,&h); return h;
}

typedef struct {
  unsigned end;
  uint64_t bits;
} X64StoreLiteral;

/* The store consumes only its declared width. Do not truncate a wide
 * constant to the sign-extended imm32 of MOVQ. Retain the smaller
 * XOR-zero/register-store sequence for zero dwords and qwords. */
static void x64_store_integer_value(X64Stream *s, const AirFunction *f, const AirAllocation *a,
                                    const X64Layout *L, X64StoreLiteral *prior,
                                    unsigned id, unsigned base, int idx,
                                    unsigned scale, int32_t disp, int width) {
  const AirValue *v = &f->v[id];
  if (v->op == AIR_IMM &&
      (air_x64_target_x64_store_immediate((uint64_t)(unsigned)width, v->imm) ||
       (v->imm == 0 && !v->symbol_kind && (width == 4 || width == 8) &&
        f->heavy_opt && (f->x64_opt_flags & AIR_X64_OPT_GLOBAL_REGALLOC)))) {
    x64_store_mem_imm(s, base, idx, scale, disp, width, v->imm);
  } else {
    /* Raw assembly can define a jump target without emitting bytes. */
    const int literal = !f->nasms && v->op == AIR_IMM && v->imm &&
                        x64_reg_at(a,id,s->value_pos) < 0 && base != L->tmp0 && idx != (int)L->tmp0;
    /* The previous store does not write its source register. Reuse its
       reserved scratch only if no code, including address formation, has
       been emitted since. The cache is reset for every block. */
    unsigned src = literal && prior->end == s->len && prior->bits == v->imm
                 ? L->tmp0 : x64_read_gpr(s, f, a, L, id, L->tmp0);
    if (idx < 0) x64_store_mem(s, base, disp, src, width);
    else x64_store_scaled_disp(s, base, (unsigned)idx, scale, src, width, disp);
    if (base == 5 && !L->leaf_noframe && idx < 0 && width == 8 && L->rbp_cache) {
      L->rbp_cache->end = s->len;
      L->rbp_cache->disp = disp;
      L->rbp_cache->reg = (uint8_t)src;
    }
    if (literal) *prior = (X64StoreLiteral){.end=s->len, .bits=v->imm};
  }
}

/* Read the select arms after CMP. In particular, zero must use MOV,
 * since the ordinary zero-idiom XOR would overwrite the comparison flags. */
static unsigned x64_read_select_arm(X64Stream *s, const AirFunction *f,
                                    const AirAllocation *a, const X64Layout *L,
                                    unsigned id, unsigned scratch, int flags_live) {
  if (flags_live && f->v[id].op == AIR_IMM && !f->v[id].imm) {
    if (scratch >= 8) x64_put(s, 0x41, 1);
    x64_put(s, 0xb8u | (scratch & 7u), 1);
    x64_put(s, 0, 4);
    return scratch;
  }
  return x64_read_gpr(s, f, a, L, id, scratch);
}

static void x64_cmp_value(X64Stream *s, const AirFunction *f,
                         const AirAllocation *a, const X64Layout *L,
                         const AirValue *cmp) {
  int wide = air_int_width(f->v[cmp->a].type) != 32;
  unsigned lhs = x64_read_gpr(s, f, a, L, cmp->a, L->tmp0);
  const AirValue *rhs = &f->v[cmp->b];
  if (rhs->op == AIR_IMM &&
      (!wide || ((int64_t)rhs->imm >= INT32_MIN &&
                 (int64_t)rhs->imm <= INT32_MAX))) {
    int32_t imm = wide ? (int32_t)(int64_t)rhs->imm
                       : (int32_t)(uint32_t)rhs->imm;
    /* The target rule selects TEST for a zero compare; this backend keeps
     * the encoding. TEST r,r sets ZF/SF/CF/OF identically in one fewer byte. */
    if (air_x64_target_x64_cmp_zero_test((uint64_t)(uint32_t)imm) && imm == 0)
      x64_test_rr_width(s, lhs, lhs, wide);
    else
      x64_alu_imm_width(s, 7 /* cmp */, lhs, imm, wide);
  } else {
    x64_cmp_rr_width(s, lhs, x64_read_gpr(s, f, a, L, cmp->b, L->tmp1), wide);
  }
}

static unsigned x64_read_xmm(X64Stream *s, const AirFunction *f,
                             const AirAllocation *a, const X64Layout *L,
                             unsigned id, unsigned scratch_xmm) {
  int reg, spill;
  x64_selected_home(s,a,L,id,0,&reg,&spill);
  if (reg >= 0) return (unsigned)reg;
  if (f->v[id].op == AIR_IMM) {
    x64_imm(s, L->tmp0, f->v[id].imm);
    x64_movq_i2f(s, scratch_xmm, L->tmp0, f->use_avx);
    return scratch_xmm;
  }
  if (spill == X64_REMAT) return x64_remat_xmm(s, f, a, L, id, scratch_xmm);
  if (x64_spill_is_fp_gpr(spill)) {
    x64_movq_i2f(s, scratch_xmm, x64_spill_fp_gpr(spill), f->use_avx);
    return scratch_xmm;
  }
  if(L->holes&&L->holes->residency&&spill<0){s->failed=1;return scratch_xmm;}
  if (f->v[id].type == AIR_SVEC) {
    x64_vec_load(s, air_val_vec_bytes(&f->v[id]), scratch_xmm, 5 /* rbp */, x64_spill_disp(L, spill));
  } else {
    x64_movsd_load(s, scratch_xmm, 5 /* rbp */, x64_spill_disp(L, spill));
  }
  return scratch_xmm;
}

static inline void x64_store_result_vec(X64Stream *s, const AirAllocation *a,
                                        const X64Layout *L, unsigned id,
                                        unsigned vb, unsigned reg) {
  int home, spill;
  x64_selected_home(s,a,L,id,1,&home,&spill);
  if (home >= 0) {
    x64_vec_mov(s, vb, (unsigned)home, reg);
  } else if (spill >= 0) {
    x64_vec_store(s, vb, reg, 5 /* rbp */, x64_spill_disp(L, spill));
  }
}

static inline void x64_store_result_gpr(X64Stream *s, const AirAllocation *a,
                                        const X64Layout *L, unsigned id, unsigned reg) {
  int home, spill;
  x64_selected_home(s,a,L,id,1,&home,&spill);
  if (home >= 0) {
    x64_mov(s, (unsigned)home, reg);
  } else if (spill >= 0) {
    int32_t disp = x64_spill_disp(L, spill);
    x64_store_mem(s, 5 /* rbp */, disp, reg, 8);
    if (!L->leaf_noframe && L->rbp_cache) {
      L->rbp_cache->end = s->len;
      L->rbp_cache->disp = disp;
      L->rbp_cache->reg = (uint8_t)reg;
    }
  } else if (spill == X64_RET_RAX) {
    x64_mov(s,L->tmp0,reg); /* no-op when the producer wrote RAX directly */
  }
}

static inline void x64_store_result_xmm(X64Stream *s, const AirAllocation *a,
                                        const X64Layout *L, unsigned id, unsigned xmm) {
  int home, spill;
  x64_selected_home(s,a,L,id,1,&home,&spill);
  if (home >= 0) {
    x64_movapd(s, (unsigned)home, xmm);
  } else if (x64_spill_is_fp_gpr(spill)) {
    x64_movq_f2i(s, x64_spill_fp_gpr(spill), xmm, s->use_vex_sse);
  } else if (spill >= 0) {
    x64_movsd_store(s, 5 /* rbp */, x64_spill_disp(L, spill), xmm);
  }
}

/* A call result that is copied home only so that the immediately following
 * SEXT can sign-extend it can be extended straight from the ABI result
 * register. Requires the extension to be the value's only use, so no other
 * reader (including the block result) observes the home location. */
static inline int x64_call_result_feeds_ext(const AirFunction *f,
                                            const AirAllocation *a,
                                            const AirBlock *b, unsigned i) {
  if (i + 1u >= b->end) return 0;
  const AirValue *call = &f->v[i];
  const AirValue *next = &f->v[i + 1u];
  if (call->op != AIR_CALL) return 0;
  if (next->op != AIR_SEXT) return 0; /* the ZEXT case keeps the home value */
  if (next->a != i) return 0;
  if (a->last[i] != i + 2u) return 0; /* the extension is the only use */
  if (air_exit_has_value(b->exit) && b->result == i) return 0;
  /* Raw asm and pinned registers can name values outside the modeled uses. */
  if (f->nasms || f->npins) return 0;
  const AirCall *c = &f->calls[call->aux];
  if (c->ret_f64 || c->sysv_ret_abi) return 0;
  return 1;
}

/* Result register for slot i of the active ABI view. */
static inline unsigned x64_ret_gpr(const X64Layout *L, unsigned i) {
  return i < L->abi.n_ret_gprs ? (unsigned)L->abi.ret_gprs[i] : 0u;
}
static inline unsigned x64_ret_xmm(const X64Layout *L, unsigned i) {
  return i < L->abi.n_ret_xmms ? (unsigned)L->abi.ret_xmms[i] : 0u;
}

static void x64_cfi_emit(const AirFunction *f, const X64Layout *L, size_t off, int reg, int offset){
  if(!f->x64_cfi)return;
  if(L && L->meta){
    X64MetaBuf *m=L->meta;
    if(off==SIZE_MAX){m->ncfi=0;return;}
    if(m->ncfi==m->cfi_cap){
      unsigned nc=m->cfi_cap?2u*m->cfi_cap:32u;
      X64CfiEvent *p=(X64CfiEvent *)realloc(m->cfi,(size_t)nc*sizeof *p);
      if(!p){m->failed=1;return;}
      m->cfi=p;m->cfi_cap=nc;
    }
    m->cfi[m->ncfi++]=(X64CfiEvent){off,reg,offset};
    return;
  }
  f->x64_cfi(f->x64_cfi_context,off,reg,offset);
}
static void x64_debug_emit(const AirFunction *f, const X64Layout *L, size_t off, unsigned id){
  if(!f->x64_debug)return;
  if(L && L->meta){
    X64MetaBuf *m=L->meta;
    if(off==SIZE_MAX){m->ndbg=0;return;}
    if(m->ndbg && m->dbg[m->ndbg-1].id==id)return;
    if(m->ndbg==m->dbg_cap){
      unsigned nc=m->dbg_cap?2u*m->dbg_cap:64u;
      X64DebugEvent *p=(X64DebugEvent *)realloc(m->dbg,(size_t)nc*sizeof *p);
      if(!p){m->failed=1;return;}
      m->dbg=p;m->dbg_cap=nc;
    }
    m->dbg[m->ndbg++]=(X64DebugEvent){off,id};
    return;
  }
  f->x64_debug(f->x64_debug_context,off,id);
}

static bool x64_abi_saved_gpr(const X64Layout *L, int reg) {
  for(unsigned j=0;j<L->abi.n_callee_gprs;j++)
    if(reg==L->abi.callee_gprs[j])return true;
  return false;
}
static void x64_emit_epilogue_body(X64Stream *s, const AirFunction *f, const X64Layout *L) {
  for (int p = 0; p < f->npins; p++) {
    if(!x64_abi_saved_gpr(L, f->pin_regs[p]))
      x64_load_mem(s, (unsigned)f->pin_regs[p], 5 /* rbp */, x64_pin_disp(L, p), 8, 0);
  }
  for (int i = 0; i < L->n_saved_xmms; i++) {
    x64_movdqu_ldst(s, (unsigned)L->saved_xmm_list[i], 5 /* rbp */,
                    L->saved_xmm_base_disp + i * 16, 0 /* load */);
  }
  if (!L->leaf_noframe) {
    if (L->frame_sub > 0 || L->dynamic_stack || f->x64_realign_rsp || L->out_align > 16)
      x64_lea_disp(s, 4 /* rsp */, 5 /* rbp */, -L->saved_gpr_bytes);
    for (int i = L->n_saved_gprs - 1; i >= 0; i--) {
      x64_pop(s, (unsigned)L->saved_gpr_list[i]);
      x64_cfi_emit(f,L,s->len,L->saved_gpr_list[i],0);
    }
    x64_pop(s, 5 /* rbp */);
    x64_cfi_emit(f,L,s->len,5,0);
    x64_cfi_emit(f,L,s->len,-1,0);
  }
}

/* ---------------------------------------------------------------------
 * x64 SELECT branch-vs-cmov cost table.
 *
 * These are static, target-class estimates in cycles for a modern OoO
 * x86-64 core (Intel Skylake through Golden Cove, AMD Zen through Zen 4).
 * They are only compared against each other, never used as a schedule or
 * a promise about a specific machine.
 *
 *   operation            latency  throughput  source
 *   cmov r32/r64            1       1-2/cycle  Intel SDM Vol.4 table,
 *   cmov r16                1       1/cycle    Agner Fog, uops.info
 *   taken/not-taken jcc     1       -          (fused compare+branch)
 *   branch mispredict       -       ~15        Intel/AMD pipeline depth
 *   L1 load                 4-5     -          (same tables)
 *   integer multiply        3       -
 *   integer divide         20       -
 *   call/return             8-10    -
 *
 * A cmov executes both arms and adds a data dependency to the condition;
 * a branch executes one arm but pays misprediction on an unbiased
 * condition. The cost model uses the PGO taken probability (Q16) when
 * present and an unbiased 50% otherwise. */
enum {
  X64_COST_CMOV_LAT = 1,      /* cmov latency, all integer widths */
  X64_COST_CMOV_DEP = 1,      /* wait for the condition + flags */
  X64_COST_BRANCH = 1,        /* fused test/jcc or cmp/jcc */
  X64_COST_MISPREDICT = 15,   /* average pipeline flush */
  X64_COST_ARM_BASE = 1,
  X64_COST_ARM_MUL = 3,
  X64_COST_ARM_LOAD = 5,      /* never speculated; used only when comparing */
  X64_COST_ARM_DIV = 20,
  X64_COST_ARM_CALL = 10
};

static unsigned x64_arm_cycles(const AirFunction *f, unsigned id) {
  switch (f->v[id].op) {
  case AIR_MUL: return X64_COST_ARM_MUL;
  case AIR_SDIV: case AIR_UDIV: case AIR_SMOD: case AIR_UMOD: case AIR_UMULHI:
    return X64_COST_ARM_DIV;
  case AIR_LOAD: case AIR_X64_ATOMIC_LOAD: case AIR_X64_SEG_LOAD:
    return X64_COST_ARM_LOAD;
  case AIR_CALL: return X64_COST_ARM_CALL;
  default: return X64_COST_ARM_BASE;
  }
}

/* An arm whose materialization has a side effect or can fault must not run
 * unconditionally behind a cmov. At AIR level both arms are already values,
 * but the emitter still declines to turn a skipped call or memory read into
 * an eagerly executed one. */
static int x64_select_arm_speculative(const AirFunction *f, unsigned id) {
  switch (f->v[id].op) {
  case AIR_LOAD:
  case AIR_CALL:
  case AIR_SDIV: case AIR_UDIV: case AIR_SMOD: case AIR_UMOD: case AIR_UMULHI:
  case AIR_BOUNDS_CHECK:
  case AIR_RAW_ASM:
  case AIR_STACK_ALLOC:
  case AIR_WASM_TRY: case AIR_WASM_LONGJMP:
  case AIR_X64_ATOMIC_LOAD: case AIR_X64_ATOMIC_EXCHANGE:
  case AIR_ATOMIC_CAS: case AIR_ATOMIC_RMW:
  case AIR_X64_SEG_LOAD: case AIR_SEG_LOAD:
    return 1;
  default:
    return 0;
  }
}

/* Choose a branch when its expected cycles are below the cmov's. Costs are
 * kept in Q16 cycles so the PGO probability participates exactly. */
static int x64_select_use_branch(const AirFunction *f, unsigned block,
                                 const AirValue *v) {
  if (x64_select_arm_speculative(f, v->b) || x64_select_arm_speculative(f, v->c))
    return 1;
  unsigned p = f->branch_prob && block < f->nb ? f->branch_prob[block] : 32768u;
  if (p > 65535u) p = 65535u;
  unsigned other = 65535u - p;
  unsigned mispredict = p < other ? p : other;
  unsigned arm_t = x64_arm_cycles(f, v->b), arm_f = x64_arm_cycles(f, v->c);
  uint64_t branch = ((uint64_t)X64_COST_BRANCH << 16) +
                    (uint64_t)mispredict * X64_COST_MISPREDICT +
                    (uint64_t)arm_t * p + (uint64_t)arm_f * other;
  uint64_t cmov = ((uint64_t)(X64_COST_CMOV_LAT + X64_COST_CMOV_DEP) << 16) +
                  ((uint64_t)(arm_t + arm_f) << 16);
  return branch < cmov;
}

static void x64_emit_epilogue(X64Stream *s, const AirFunction *f, const X64Layout *L) {
  x64_emit_epilogue_body(s, f, L);
  if (L->classic_pop) x64_ret_imm16(s,L->classic_pop);
  else x64_ret(s);
}

static void x64_emit_prologue(X64Stream *s, const AirFunction *f, const X64Layout *L) {
  if (!L->leaf_noframe) {
    x64_push(s, 5 /* rbp */);
    x64_cfi_emit(f,L,s->len,-2,0);
    x64_cfi_emit(f,L,s->len,5,-16);
    /* Use the canonical register-to-r/m MOV encoding for the ABI frame.
       Linux objtool recognizes this opcode as the CFA transition; its
       decoder treats the opposite MOV opcode only as a memory load. */
    x64_put(s, 0xe58948u, 3); /* mov %rsp, %rbp */
    x64_cfi_emit(f,L,s->len,-3,0);
    for (int i = 0; i < L->n_saved_gprs; i++) {
      x64_push(s, (unsigned)L->saved_gpr_list[i]);
      x64_cfi_emit(f,L,s->len,L->saved_gpr_list[i],-24-i*8);
    }
    if (L->frame_sub > 0) {
#if AIR_X64_WIN64
      if (L->frame_sub >= 4096) {
        int32_t rem = L->frame_sub - 8;
        int32_t rax_disp = -((L->n_saved_gprs + 1) * 8);
        x64_push(s, 0 /* rax */);
        if (rem >= 4096) {
          x64_put(s, 0xb8, 1); x64_put(s, (uint32_t)rem, 4);    /* mov eax, rem */
          x64_put(s, 0xec8148u, 3); x64_put(s, 4096u, 4);       /* sub rsp, 4096 */
          x64_put(s, 0x240485u, 3);                             /* test [rsp], eax */
          x64_put(s, 0x2d, 1); x64_put(s, 4096u, 4);            /* sub eax, 4096 */
          x64_put(s, 0x3d, 1); x64_put(s, 4096u, 4);            /* cmp eax, 4096 */
          x64_put(s, 0xea73u, 2);                               /* jae -22 */
          x64_put(s, 0xc42948u, 3);                             /* sub rsp, rax */
          x64_put(s, 0x240485u, 3);                             /* test [rsp], eax */
        } else {
          x64_alu_imm32(s, 5 /* sub */, 4 /* rsp */, rem);
          x64_put(s, 0x240485u, 3);                             /* test [rsp], eax */
        }
        x64_load_mem(s, 0 /* rax */, 5 /* rbp */, rax_disp, 8, 0);
      } else {
        x64_alu_imm32(s, 5 /* sub */, 4 /* rsp */, L->frame_sub);
      }
#else
      x64_alu_imm32(s, 5 /* sub */, 4 /* rsp */, L->frame_sub);
#endif
    }
  }
}

/* Shrink-wrapping planner (x86-64 SysV): identify a frameless entry prefix
 * (block 0 + fast early-return blocks) that touches zero callee-saved GPRs,
 * zero stack/frame/spill slots, and zero calls, funneling all slow-path
 * execution into a single slow entry block `slow_entry_out` that has no
 * predecessors outside the prefix. Returns 1 when shrink wrapping activates. */
static int x64_block_frameless_ok(const AirFunction *f, const AirAllocation *a,
                                  const X64Layout *L, unsigned k,
                                  unsigned saved_mask) {
  const AirBlock *b = &f->block[k];
  if (b->exit != AIR_NEXT && b->exit != AIR_JMP &&
      b->exit != AIR_JNZ && b->exit != AIR_RET)
    return 0;
  for (unsigned i = b->start; i < b->end; i++) {
    const AirValue *v = &f->v[i];
    switch (v->op) {
    case AIR_CALL: case AIR_BOUNDS_CHECK: case AIR_RAW_ASM:
    case AIR_FRAME_ADDR: case AIR_LADDR: case AIR_PIN_GET: case AIR_PIN_SET:
    case AIR_PIN_ADDR: case AIR_STACK_SAVE: case AIR_STACK_RESTORE:
    case AIR_STACK_ALLOC: case AIR_SYSV_VA_START: case AIR_MEMCPY_SMALL:
    case AIR_MEMSET_SMALL: case AIR_MEMCMP_SMALL: case AIR_MEMCHR: case AIR_STRLEN:
    case AIR_BYTE_XLAT: case AIR_BYTE_SCAN_LUT: case AIR_GF2P8AFFINE:
    case AIR_CLMUL: case AIR_CUSE: case AIR_STRCPY: case AIR_BLIT_KEY8:
    case AIR_ATOMIC_RMW: case AIR_ATOMIC_CAS: case AIR_X64_ATOMIC_EXCHANGE:
    case AIR_BITOP: case AIR_V128_BIN_MEM: case AIR_V128_LANE_MEM:
    case AIR_V256_LANE_MEM: case AIR_V128_FMA_ACCUM_MEM:
    case AIR_X64_V128_CMP: case AIR_X64_V128_MOVEMASK: case AIR_X64_V128_SHR_BYTES:
    case AIR_X64_V128_MOVNTDQ: case AIR_X64_V256_CMP: case AIR_X64_V256_MOVEMASK:
      return 0;
    default:
      if (air_is_f80_semantic(v->op) || air_is_i128_semantic(v->op)) return 0;
      break;
    }
    if (v->op == AIR_VGET || v->op == AIR_VSET) {
      if (v->imm >= f->nvars) return 0;
      if (a->var_slot && a->var_slot[v->imm] >= 0) return 0;
      if (a->var_reg) {
        int vr = a->var_reg[v->imm];
        if (vr < 0) return 0;
        if (!air_is_xmm_type(f->vars[v->imm].type) && (saved_mask & (1u << (unsigned)vr)))
          return 0;
      }
    }
    if (a->spill[i] >= 0 || a->spill[i] == X64_REMAT || a->spill[i] == AIR_FRAME_FOLDED)
      return 0;
    if (a->reg[i] >= 0 && !air_is_xmm_type(v->type) &&
        (saved_mask & (1u << (unsigned)a->reg[i])))
      return 0;
    if (a->seg_off && a->segments) {
      for (unsigned j = a->seg_off[i]; j < a->seg_off[i + 1u]; j++) {
        if (a->segments[j].spill >= 0 || a->segments[j].spill == X64_REMAT) return 0;
        if (a->segments[j].reg >= 0 && !air_is_xmm_type(v->type) &&
            (saved_mask & (1u << (unsigned)a->segments[j].reg)))
          return 0;
      }
    }
    if (a->move_off && a->seg_moves) {
      if (a->move_off[i + 1u] > a->move_off[i]) return 0;
    }
    if (L->n_addr_plans) {
      const X64AddrPlan *ap = x64_addr_plan_at(L, i, 0);
      if (ap && ap->base == X64_ADDR_FRAME_BASE) return 0;
    }
  }
  return 1;
}

static int x64_plan_shrink_wrap(const AirFunction *f, const AirAllocation *a,
                                const X64Layout *L, uint8_t *prefix_out,
                                unsigned *slow_entry_out) {
#if AIR_X64_WIN64
  (void)f; (void)a; (void)L; (void)prefix_out; (void)slow_entry_out;
  return 0;
#else
  if (!f || !a || !L || !prefix_out || !slow_entry_out) return 0;
  if (L->holes && L->holes->residency && L->holes->residency->has_fp_gpr) return 0;
  if (L->leaf_noframe || (L->n_saved_gprs == 0 && L->frame_sub <= 0)) return 0;
  if (air_function_feature_enabled(f,AIR_OPT_FEATURE_X64_KEEP_FRAME_CHAIN)||
      f->x64_cfi || (f->x64_debug && !(L->holes && L->holes->residency)) || f->extra_frame || f->has_setjmp ||
      f->x64_gnu_setjmp || f->nasms || f->npins || f->is_vararg ||
      f->x64_realign_rsp || f->param_stack || f->nb < 3 || f->nb > 512)
    return 0;
  if (L->dynamic_stack || L->va_base_disp || L->scalar_home_mask ||
      L->n_saved_xmms || L->out_align > 16 || L->classic_pop ||
      L->abi.explicit_profile || L->fma_lit_disp)
    return 0;
  for (unsigned j = 0; j < f->argc; j++)
    if (!L->arg_is_reg[j]) return 0;
  for (unsigned j = 0; j < 8; j++)
    if (L->xmm_arg_home[j]) return 0;

  unsigned saved_mask = 0;
  for (int i = 0; i < L->n_saved_gprs; i++)
    saved_mask |= 1u << (unsigned)L->saved_gpr_list[i];

  /* Build predecessor counts and check block 0 is frameless and not a loop target. */
  uint16_t preds[512] = {0};
  for (unsigned k = 0; k < f->nb; k++) {
    const AirBlock *b = &f->block[k];
    if (b->exit == AIR_NEXT) {
      if (k + 1u < f->nb) preds[k + 1u]++;
    } else if (b->exit == AIR_JMP) {
      if (b->target < f->nb) preds[b->target]++;
    } else if (b->exit == AIR_JNZ) {
      unsigned ft = air_jnz_false(b, k);
      if (ft < f->nb) preds[ft]++;
      if (b->target < f->nb) preds[b->target]++;
    } else if (b->exit == AIR_SWITCH && f->switches && b->target < f->nswitches) {
      const AirSwitch *sw = &f->switches[b->target];
      if (sw->default_block < f->nb) preds[sw->default_block]++;
      for (unsigned ci = 0; ci < sw->count; ci++) {
        unsigned tb = f->switch_cases[sw->start + ci].block;
        if (tb < f->nb) preds[tb]++;
      }
    } else if (b->exit == AIR_JMPI) {
      return 0;
    }
  }
  if (preds[0] != 0) return 0;
  if (!x64_block_frameless_ok(f, a, L, 0, saved_mask)) return 0;

  /* Grow an acyclic frameless prefix starting at block 0, following guard
   * branches where one side returns early and the other continues toward a
   * single slow entry block. */
  memset(prefix_out, 0, f->nb);
  uint16_t pref_preds[512] = {0};
  prefix_out[0] = 1;
  unsigned fast_rets = 0;
  unsigned cur = 0;
  unsigned slow_entry = UINT32_MAX;
  for (unsigned step = 0; step < 8; step++) {
    const AirBlock *b = &f->block[cur];
    if (b->exit == AIR_RET) {
      fast_rets++;
      break;
    }
    if (b->exit == AIR_NEXT || b->exit == AIR_JMP) {
      unsigned nxt = (b->exit == AIR_NEXT) ? cur + 1u : b->target;
      if (nxt >= f->nb || prefix_out[nxt]) return 0;
      pref_preds[nxt]++;
      if (preds[nxt] == pref_preds[nxt] &&
          x64_block_frameless_ok(f, a, L, nxt, saved_mask)) {
        prefix_out[nxt] = 1;
        cur = nxt;
        continue;
      }
      slow_entry = nxt;
      break;
    }
    if (b->exit == AIR_JNZ) {
      unsigned s0 = air_jnz_false(b, cur), s1 = b->target;
      if (s0 >= f->nb || s1 >= f->nb || s0 == s1 || prefix_out[s0] || prefix_out[s1])
        return 0;
      pref_preds[s0]++;
      pref_preds[s1]++;
      int ok0 = (preds[s0] == pref_preds[s0]) && x64_block_frameless_ok(f, a, L, s0, saved_mask);
      int ok1 = (preds[s1] == pref_preds[s1]) && x64_block_frameless_ok(f, a, L, s1, saved_mask);
      int ret0 = ok0 && f->block[s0].exit == AIR_RET;
      int ret1 = ok1 && f->block[s1].exit == AIR_RET;
      if (ret0 && !ret1) {
        prefix_out[s0] = 1;
        fast_rets++;
        if (ok1) { prefix_out[s1] = 1; cur = s1; continue; }
        slow_entry = s1;
        break;
      }
      if (ret1 && !ret0) {
        prefix_out[s1] = 1;
        fast_rets++;
        if (ok0) { prefix_out[s0] = 1; cur = s0; continue; }
        slow_entry = s0;
        break;
      }
      return 0;
    }
    return 0;
  }
  if (!fast_rets || slow_entry == UINT32_MAX || slow_entry >= f->nb) return 0;
  /* Require all predecessors of slow_entry to lie in the prefix so the prologue
   * emitted at slow_entry executes exactly once on every slow-path entry. */
  if (preds[slow_entry] != pref_preds[slow_entry]) return 0;
  *slow_entry_out = slow_entry;
  return 1;
#endif
}

/* A return is cold when PGO says the block never ran, or without a profile
 * when it sits outside every lexical loop interval. Only cold exits pay for
 * an extra jump to a shared epilogue. */
static int x64_cold_return(const AirFunction *f, unsigned k) {
  /* Without block frequency there is no proof an exit is cold, and adding a
     jump to a hot return costs more than the saved epilogue bytes. */
  return f->block_counts && f->block_counts[k] == 0;
}

static inline int x64_fcmp_swapped(AirCc cc) {
  /* LT/LE already use GT/GE on reversed inputs to reject unordered. */
  return cc == AIR_CC_SLT || cc == AIR_CC_SLE;
}

static void x64_fcmp_result(X64Stream *s, AirCc cc, unsigned dst, unsigned tmp) {
  /* UCOMIS sets ZF=1,PF=1,CF=1 on NaN. */
  if (cc == AIR_CC_SLT || cc == AIR_CC_SLE || cc == AIR_CC_SGT || cc == AIR_CC_SGE) {
    x64_setcc(s, cc == AIR_CC_SLT || cc == AIR_CC_SGT ? 0x7u /* seta */ : 0x3u /* setae */, dst);
  } else if (cc == AIR_CC_EQ) {
    x64_setcc(s, 0x4u /* sete */, dst);
    x64_setcc(s, 0xbu /* setnp */, tmp);
    x64_rr(s, 0x23, dst, tmp); /* and dst, tmp */
  } else { /* AIR_CC_NE */
    x64_setcc(s, 0x5u /* setne */, dst);
    x64_setcc(s, 0xau /* setp */, tmp);
    x64_rr(s, 0x0b, dst, tmp); /* or dst, tmp */
  }
}

/* Saturating f64 -> i64 / u64 conversion matching Cranelift & MIR semantics. */
static void x64_emit_f2i_sat(X64Stream *s, unsigned dst, unsigned src_xmm,
                             unsigned tmp_gpr, unsigned tmp_xmm, int is_unsigned,
                             int use_avx) {
  unsigned fast_done = 0;
  if (!is_unsigned) {
    /* Normal inputs with unbiased exponent below 63 fit in signed i64.
     * Classify from the exponent bits so the usual case avoids three FP
     * comparisons. Keep zero/subnormals and all exceptional values on the
     * original path, including its floating-point exception behavior. */
    x64_movq_f2i(s, tmp_gpr, src_xmm, use_avx);
    x64_shift_imm(s, 5 /* shr */, tmp_gpr, 52);
    x64_alu_imm32(s, 4 /* and */, tmp_gpr, 0x7ff);
    x64_alu_imm32(s, 5 /* sub */, tmp_gpr, 1);
    x64_alu_imm32(s, 7 /* cmp */, tmp_gpr, 1023 + 63 - 1);
    unsigned slow = x64_jcc_rel32(s, 0x3u /* jae */);
    x64_cvttsd2si(s, dst, src_xmm);
    fast_done = x64_jmp_rel32(s);
    x64_patch_rel32(s, slow, (int32_t)(s->len - (slow + 4)));
  }
  /* Check NaN: ucomisd src, src; jp nan */
  x64_ucomisd(s, src_xmm, src_xmm);
  unsigned jp_nan = x64_jcc_rel32(s, 0xau);

  if (!is_unsigned) {
    /* >= 2^63 -> INT64_MAX; <= -2^63 -> INT64_MIN */
    x64_imm(s, tmp_gpr, 0x43E0000000000000ULL);
    x64_movq_i2f(s, tmp_xmm, tmp_gpr, use_avx);
    x64_ucomisd(s, src_xmm, tmp_xmm);
    unsigned jae_hi = x64_jcc_rel32(s, 0x3u);

    x64_imm(s, tmp_gpr, 0xC3E0000000000000ULL);
    x64_movq_i2f(s, tmp_xmm, tmp_gpr, use_avx);
    x64_ucomisd(s, src_xmm, tmp_xmm);
    unsigned jbe_lo = x64_jcc_rel32(s, 0x6u);

    x64_cvttsd2si(s, dst, src_xmm);
    unsigned jmp_end1 = x64_jmp_rel32(s);

    unsigned hi_pc = s->len;
    x64_patch_rel32(s, jae_hi, (int32_t)(hi_pc - (jae_hi + 4)));
    x64_imm(s, dst, (uint64_t)INT64_MAX);
    unsigned jmp_end2 = x64_jmp_rel32(s);

    unsigned lo_pc = s->len;
    x64_patch_rel32(s, jbe_lo, (int32_t)(lo_pc - (jbe_lo + 4)));
    x64_imm(s, dst, (uint64_t)INT64_MIN);
    unsigned jmp_end3 = x64_jmp_rel32(s);

    unsigned nan_pc = s->len;
    x64_patch_rel32(s, jp_nan, (int32_t)(nan_pc - (jp_nan + 4)));
    x64_zero(s, dst);

    unsigned end_pc = s->len;
    x64_patch_rel32(s, jmp_end1, (int32_t)(end_pc - (jmp_end1 + 4)));
    x64_patch_rel32(s, jmp_end2, (int32_t)(end_pc - (jmp_end2 + 4)));
    x64_patch_rel32(s, jmp_end3, (int32_t)(end_pc - (jmp_end3 + 4)));
    x64_patch_rel32(s, fast_done, (int32_t)(end_pc - (fast_done + 4)));
  } else {
    /* < 0.0 -> 0; >= 2^64 -> UINT64_MAX; >= 2^63 -> cvttsd2si(src - 2^63) + INT64_MIN */
    x64_pd_op(s, 0x57, tmp_xmm, tmp_xmm); /* xorpd tmp, tmp (0.0) */
    x64_ucomisd(s, src_xmm, tmp_xmm);
    unsigned jb_zero = x64_jcc_rel32(s, 0x2u);

    x64_imm(s, tmp_gpr, 0x43F0000000000000ULL); /* 2^64 */
    x64_movq_i2f(s, tmp_xmm, tmp_gpr, use_avx);
    x64_ucomisd(s, src_xmm, tmp_xmm);
    unsigned jae_max = x64_jcc_rel32(s, 0x3u);

    x64_imm(s, tmp_gpr, 0x43E0000000000000ULL); /* 2^63 */
    x64_movq_i2f(s, tmp_xmm, tmp_gpr, use_avx);
    x64_ucomisd(s, src_xmm, tmp_xmm);
    unsigned jae_big = x64_jcc_rel32(s, 0x3u);

    x64_cvttsd2si(s, dst, src_xmm);
    unsigned jmp_end1 = x64_jmp_rel32(s);

    unsigned big_pc = s->len;
    x64_patch_rel32(s, jae_big, (int32_t)(big_pc - (jae_big + 4)));
    {
      unsigned other_xmm = (tmp_xmm == x64_xmm_tmp0) ? x64_xmm_tmp1 : x64_xmm_tmp0;
      x64_movapd(s, other_xmm, src_xmm);
      x64_sd_op(s, 0x5c, other_xmm, tmp_xmm); /* subsd other_xmm, 2^63 */
      x64_cvttsd2si(s, dst, other_xmm);
      x64_imm(s, tmp_gpr, (uint64_t)INT64_MIN);
      x64_rr(s, 0x03, dst, tmp_gpr);
    }
    unsigned jmp_end2 = x64_jmp_rel32(s);

    unsigned max_pc = s->len;
    x64_patch_rel32(s, jae_max, (int32_t)(max_pc - (jae_max + 4)));
    x64_imm(s, dst, UINT64_MAX);
    unsigned jmp_end3 = x64_jmp_rel32(s);

    unsigned zero_pc = s->len;
    x64_patch_rel32(s, jp_nan, (int32_t)(zero_pc - (jp_nan + 4)));
    x64_patch_rel32(s, jb_zero, (int32_t)(zero_pc - (jb_zero + 4)));
    x64_zero(s, dst);

    unsigned end_pc = s->len;
    x64_patch_rel32(s, jmp_end1, (int32_t)(end_pc - (jmp_end1 + 4)));
    x64_patch_rel32(s, jmp_end2, (int32_t)(end_pc - (jmp_end2 + 4)));
    x64_patch_rel32(s, jmp_end3, (int32_t)(end_pc - (jmp_end3 + 4)));
  }
}

/* Switch fixups may point beyond the current emission cursor in pass two. */
static inline int x64_switch_rel32(X64Stream *s, unsigned site, unsigned target) {
  return x64_patch_rel32(s, site, (int32_t)((int64_t)target - site - 4));
}

static void x64_switch_cmp(X64Stream *s, unsigned sel, unsigned tmp, uint64_t imm) {
  if (!imm)
    x64_test_rr(s, sel, sel);
  else if (imm <= INT32_MAX || imm >= UINT64_MAX - INT32_MAX)
    x64_alu_imm32(s, 7, sel, (int32_t)imm);
  else {
    x64_imm(s, tmp, imm);
    x64_cmp_rr(s, sel, tmp);
  }
}

static void x64_switch_index(X64Stream *s, unsigned index, unsigned sel,
                             unsigned tmp, uint64_t first);

/* Emit a balanced comparison tree for x86-64 switch dispatch. Single-key
 * pivots reuse the equality flag from the ordering compare before branching
 * left, and the leftmost leaf elides the trailing jump when falling through. */
static int x64_switch_tree(X64Stream *s, unsigned sel, unsigned tmp, unsigned idx,
                           const AirSwitchCase *c, unsigned n, unsigned dft,
                           unsigned next, const unsigned *offs) {
  if (!x64_ensure(s, 160)) return 0;
  if (n <= 3) {
    for (unsigned j = 0; j < n; j++) {
      unsigned cc = 4;
      if (c[j].span) {
        x64_switch_index(s, idx, sel, tmp, c[j].key);
        x64_switch_cmp(s, idx, tmp, c[j].span);
        cc = 6; /* unsigned <= */
      } else {
        x64_switch_cmp(s, sel, tmp, c[j].key);
      }
      unsigned site = x64_jcc_rel32(s, cc);
      if (offs && !x64_switch_rel32(s, site, offs[c[j].block])) return 0;
    }
    if (dft == next) return !s->failed;
    unsigned site = x64_jmp_rel32(s);
    return !offs || x64_switch_rel32(s, site, offs[dft]);
  }
  unsigned mid = n / 2;
  x64_switch_cmp(s, sel, tmp, c[mid].key);
  if (!c[mid].span) {
    /* Neither je nor jl alters EFLAGS, so one compare resolves ==, <, and >. */
    unsigned eq = x64_jcc_rel32(s, 4);
    if (offs && !x64_switch_rel32(s, eq, offs[c[mid].block])) return 0;
  }
  unsigned left = x64_jcc_rel32(s, 12); /* signed lt */
  const AirSwitchCase *rc = c[mid].span ? c + mid : c + mid + 1;
  unsigned rn = c[mid].span ? n - mid : n - mid - 1;
  if (!x64_switch_tree(s, sel, tmp, idx, rc, rn, dft, UINT32_MAX, offs) ||
      !x64_switch_rel32(s, left, s->len)) return 0;
  return x64_switch_tree(s, sel, tmp, idx, c, mid, dft, next, offs);
}

static void x64_switch_index(X64Stream *s, unsigned index, unsigned sel,
                             unsigned tmp, uint64_t first) {
  x64_mov(s, index, sel);
  if (!first) return;
  if (first <= INT32_MAX || first >= UINT64_MAX - INT32_MAX)
    x64_alu_imm32(s, 5, index, (int32_t)first);
  else {
    x64_imm(s, tmp, first);
    x64_rr(s, 0x2b, index, tmp);
  }
}

static int x64_switch_compact(X64Stream *s, const X64Layout *l, unsigned x,
                              AirSwitchKind kind, const AirSwitchCompact *p,
                              unsigned dft, unsigned next, const unsigned *offs) {
  const AirSwitchRun *r = p->runs;
  if (kind == AIR_SWITCH_BITS) {
    unsigned idx = l->tmp2, mask = l->tmp1;
    x64_switch_index(s, idx, x, mask, r->first);
    x64_imm(s, mask, p->mask);
    if (p->guarded) {
      /* Register BT wraps its index, so zero the mask for an out-of-range
       * selector. This combines the guard and membership in one branch. */
      x64_zero(s, l->tmp0);
      x64_alu_imm32(s, 7, idx, (int32_t)(r->last - r->first));
      x64_cmovcc(s, 7, mask, l->tmp0); /* unsigned above */
    }
    x64_put(s, x64_rex(idx, mask), 1);
    x64_put(s, 0xa30f, 2); /* bt mask, idx */
    x64_put(s, x64_modrm(idx, mask), 1);
    unsigned dst = r->target;
    int fall_into_hit = dst == next;
    unsigned site = x64_jcc_rel32(s, fall_into_hit ? 3 : 2);
    if (fall_into_hit) dst = dft;
    if (offs && !x64_switch_rel32(s, site, offs[dst])) return 0;
    if (fall_into_hit) return !s->failed;
  } else if (!p->guarded) {
    dft = r->target;
  } else for (unsigned j = 0; j < p->nruns; j++, r++) {
    unsigned cc = 4;
    if (r->first == r->last) {
      x64_switch_cmp(s, x, l->tmp1, r->first);
    } else {
      x64_switch_index(s, l->tmp2, x, l->tmp1, r->first);
      x64_switch_cmp(s, l->tmp2, l->tmp1, r->last - r->first);
      cc = 6; /* unsigned below or equal */
    }
    unsigned site = x64_jcc_rel32(s, cc);
    if (offs && !x64_switch_rel32(s, site, offs[r->target])) return 0;
  }
  if (dft == next) return !s->failed;
  unsigned site = x64_jmp_rel32(s);
  return !offs || x64_switch_rel32(s, site, offs[dft]);
}

static int x64_emit_switch_table(X64Stream *s, unsigned index, unsigned base, unsigned target,
                                 const AirSwitchCase *c, unsigned count, AirSwitchPlan p,
                                 unsigned dft, const unsigned *offs) {
  unsigned address = x64_lea_rip(s, base);
  x64_put(s, x64_rex_w(1, target, index, base), 1);
  x64_put(s, 0x63, 1); /* movsxd target, [base + index*4] */
  x64_put(s, ((base & 7) == 5 ? 0x44 : 0x04) | ((target & 7) << 3), 1);
  x64_put(s, 0x80 | ((index & 7) << 3) | (base & 7), 1);
  if ((base & 7) == 5) x64_put(s, 0, 1);
  x64_rr(s, 0x03, target, base);
  x64_jmp_reg(s, target);
  unsigned table = s->len;
  if (!x64_switch_rel32(s, address, table)) return 0;
  for (unsigned i = 0, j = 0; i < p.span; i++) {
    unsigned dst = air_switch_table_target(c, count, &j, p.first + i, dft);
    x64_put(s, offs ? (uint32_t)((int64_t)offs[dst] - table) : 0, 4);
  }
  return !s->failed;
}

static int x64_emit_switch(X64Stream *s, const AirFunction *f, const AirBlock *b,
                           const AirAllocation *a, const X64Layout *l,
                           unsigned next, const unsigned *offs) {
  const AirSwitch *sw = &f->switches[b->target];
  unsigned dft = air_switch_case_body_protected(f, sw->default_block, NULL);
  const AirSwitchCase *c = sw->count ? f->switch_cases + sw->start : NULL;
  AirSwitchCompact compact;
  AirSwitchKind kind = air_switch_compact_protected(f, b, &compact, NULL);
  AirSwitchPlan p = kind == AIR_SWITCH_GENERAL ? air_switch_plan(f, b) : (AirSwitchPlan){0};
  AirSwitchCluster cluster = {0};
  if (kind == AIR_SWITCH_GENERAL && !p.span) cluster = air_switch_cluster_plan(f, b);
  if (!x64_ensure(s, 160 + (p.span ? p.span : cluster.table.span) * 4)) return 0;
  unsigned x = x64_read_gpr(s, f, a, l, b->result, l->tmp0);
  if (air_int_width(f->v[b->result].type) == 32) {
    if (air_int_signed(f->v[b->result].type))
      x64_sext(s, l->tmp0, x, 4);
    else
      x64_zext(s, l->tmp0, x, 4);
    x = l->tmp0;
  }
  unsigned base = l->tmp1, tmp = l->tmp2;
  if (kind != AIR_SWITCH_GENERAL)
    return x64_switch_compact(s, l, x, kind, &compact, dft, next, offs);
  /* Small switches run faster as direct compare-branch trees on x86-64:
   * each conditional branch gets an independent BPU entry instead of funneling
   * cyclic VM/parser cases through one indirect jump-table branch (plus a
   * .text data load). Keep jump tables for larger switches (> 16 cases). */
  enum { X64_SWITCH_TREE_MAX_CASES = 16 };
  if (sw->count <= X64_SWITCH_TREE_MAX_CASES)
    return x64_switch_tree(s, x, base, tmp, c, sw->count, dft, next, offs);
  if (cluster.count) {
    /* Guard using a separate index to preserve the selector when the
     * allocator loaded a spill into tmp0. In-table misses go to default;
     * out-of-table selectors still get the peeled tests. */
    x64_switch_index(s, tmp, x, base, cluster.table.first);
    x64_alu_imm32(s, 7, tmp, (int32_t)cluster.table.span);
    unsigned fringe = x64_jcc_rel32(s, 3); /* unsigned >= */
    if (!x64_emit_switch_table(s, tmp, base, l->tmp0, c + cluster.first,
                               cluster.count, cluster.table, dft, offs) ||
        !x64_switch_rel32(s, fringe, s->len)) return 0;
    AirSwitchCase outside[AIR_SWITCH_CLUSTER_OUTLIERS];
    unsigned n = 0;
    for (unsigned j = 0; j < cluster.first; j++) outside[n++] = c[j];
    for (unsigned j = cluster.first + cluster.count; j < sw->count; j++) outside[n++] = c[j];
    return x64_switch_tree(s, x, base, tmp, outside, n, dft, next, offs);
  }
  if (!p.span) return x64_switch_tree(s, x, base, tmp, c, sw->count, dft, next, offs);
  if (p.first) {
    x64_switch_index(s, l->tmp0, x, base, p.first);
    x = l->tmp0;
  }
  if (p.guarded) {
    x64_alu_imm32(s, 7, x, (int32_t)p.span);
    unsigned site = x64_jcc_rel32(s, 3); /* unsigned >= */
    if (offs && !x64_switch_rel32(s, site, offs[dft])) return 0;
  }
  return x64_emit_switch_table(s, x, base, tmp, c, sw->count, p, dft, offs);
}

#if !AIR_X64_WIN64
static inline int x64_sysv_varg_uses_rax(const AirFunction *f, const AirCall *c,
                                        unsigned nxmm) {
  return c->is_vararg && !(f->x64_no_sse && c->x64_skip_rax_setup && !nxmm &&
                          !c->has_vargc_val && !c->vargc_imm);
}

/* %al is the SysV count of XMM argument registers. The established HolyC
 * convention also mirrors the low byte of its count into %ah; the actual
 * hidden argc and argv arguments keep their ordinary ABI locations. */
static void x64_sysv_varg_rax(X64Stream *s, const AirFunction *f,
                             const AirAllocation *a, const X64Layout *l,
                             const AirCall *c, unsigned nxmm) {
  int8_t argc_reg = AIR_ABI_REG_AH; /* native default */
  const AirAbiProfile *ap = f->abi_profile;
  if (!ap && air_abi_profile_depth()) ap = air_abi_current_profile();
  if (ap) argc_reg = ap->argc_reg;
  if (argc_reg != AIR_ABI_REG_AH) {
    /* No %ah mirror requested: %al still carries the XMM count. */
    x64_imm(s, 0, (uint64_t)nxmm);
    return;
  }
  if (c->has_vargc_val) {
    unsigned src = x64_read_gpr(s, f, a, l, c->vargc_val, 0);
    x64_mov(s, 0, src);
    x64_alu_imm32(s, 4 /* and */, 0, 0xff);
    x64_shift_imm(s, 4 /* shl */, 0, 8);
    if (nxmm) x64_alu_imm32(s, 1 /* or */, 0, (int32_t)nxmm);
  } else {
    x64_imm(s, 0, ((uint64_t)(c->vargc_imm & 0xff) << 8) | nxmm);
  }
}
#endif

/* Topologically emit register moves; each cycle needs only one reserved
 * scratch register. Immediates and spills are loaded after the moves. */
static void x64_parallel_gprs(X64Stream *s, const X64Layout *l, int *source,
                               const int *dst_regs, unsigned nargs, unsigned pending) {
  while (pending) {
    unsigned needed = 0;
    for (unsigned j = 0; j < nargs; j++)
      if (pending & (1u << j)) needed |= 1u << source[j];
    unsigned before = pending;
    for (unsigned j = 0; j < nargs; j++) {
      unsigned dst = (unsigned)dst_regs[j];
      if ((pending & (1u << j)) && !(needed & (1u << dst))) {
        x64_mov(s, dst, (unsigned)source[j]);
        pending &= ~(1u << j);
      }
    }
    if (pending == before) {
      unsigned dst = (unsigned)dst_regs[(unsigned)__builtin_ctz(pending)];
      x64_mov(s, l->tmp2, dst);
      for (unsigned j = 0; j < nargs; j++)
        if ((pending & (1u << j)) && source[j] == (int)dst) source[j] = (int)l->tmp2;
    }
  }
}

static void x64_parallel_int_args(X64Stream *s, const AirFunction *f,
                                   const AirAllocation *a, const X64Layout *l,
                                   const AirCall *c, const int *arg_idx, unsigned nargs,const int *dst_regs) {
  int source[X64_INLINE_GPR_ARGS];
  unsigned pending = 0;
  for (unsigned j = 0; j < nargs; j++) {
    unsigned id = f->call_args[c->arg_start + (arg_idx ? (unsigned)arg_idx[j] : j)].val;
    source[j] = x64_reg_at(a,id,s->value_pos);
    if (source[j] >= 0 && source[j] != dst_regs[j]) pending |= 1u << j;
  }
  x64_parallel_gprs(s, l, source, dst_regs, nargs, pending);
  for (unsigned j = 0; j < nargs; j++) {
    if (source[j] >= 0) continue;
    unsigned id = f->call_args[c->arg_start + (arg_idx ? (unsigned)arg_idx[j] : j)].val;
    unsigned dst = (unsigned)dst_regs[j], src = x64_read_gpr(s, f, a, l, id, dst);
    if (src != dst) x64_mov(s, dst, src);
  }
}

/* A native preserve_none handler normally shuffles through SysV before
 * moving each incoming argument to its allocated home. Fuse the two copies
 * only when all live arguments form a single parallel assignment at entry.
 * Otherwise retain the SysV shuffle, including before entry snapshots. */
static int x64_pn_entry(X64Stream *s, const AirFunction *f,
                        const AirAllocation *a, const X64Layout *l) {
  int src[6], dst[6];
  unsigned n = 0, pending = 0, used = 0, regs = 0;
  if (l->scalar_home_mask || f->npins || f->nasms || !f->nb ||
      l->abi.explicit_profile || l->classic_pop) return 0;
  const AirBlock *entry = f->block;
  for (unsigned i = 0; i < f->nv; ++i) {
    const AirValue *v = f->v+i;
    if (!a->last[i] || v->op != AIR_ARG) continue;
    if (i >= entry->end || i < entry->start || v->imm >= f->argc ||
        (used & (1u << v->imm)) || !l->arg_is_reg[v->imm] ||
        f->param_f64[v->imm] || a->reg[i] < 0 ||
        (regs & (1u << a->reg[i])) || a->reg[i] == (int)l->tmp2) return 0;
    for (unsigned j = entry->start; j <= i; ++j)
      if ((a->last[j] && f->v[j].op != AIR_ARG && f->v[j].op != AIR_NOP) ||
          (a->nmoves && a->move_off[j] != a->move_off[j+1])) return 0;
    used |= 1u << v->imm;
    regs |= 1u << a->reg[i];
    src[n] = x64_pn_args[v->imm];
    dst[n] = a->reg[i];
    if (src[n] != dst[n]) pending |= 1u << n;
    ++n;
  }
  x64_parallel_gprs(s, l, src, dst, n, pending);
  return 1;
}

#if AIR_X64_WIN64
/* Microsoft varargs duplicate every floating register argument in the
 * integer register for the same position.  Stage all register arguments
 * before populating either bank: the old contents may be arguments or the
 * indirect callee.  Stack args have already been placed by the caller. */
static int x64_win64_fp_vararg(X64Stream *s, const AirFunction *f,
                               const AirAllocation *a, const X64Layout *l,
                               const AirValue *v, const AirCall *c,
                               unsigned nreg, AirOffsets *off) {
  unsigned busy = 0;
  unsigned tmp_space = l->abi.shadow_space < nreg * 8 ? (nreg * 8 + 15) & ~15u : 0;
  if (tmp_space) x64_alu_imm32(s, 5, 4, (int)tmp_space);
  for (unsigned j = 0; j < nreg; ++j) {
    const AirCallArg *arg = f->call_args + c->arg_start + j;
    busy |= 1u << (unsigned)l->abi.int_args[j];
    if (arg->is_f64) {
      unsigned src = x64_read_xmm(s, f, a, l, arg->val, x64_xmm_tmp0);
      x64_movsd_store(s, 4, (int)j * 8, src);
    } else {
      unsigned src = x64_read_gpr(s, f, a, l, arg->val, l->tmp0);
      x64_store_mem(s, 4, (int)j * 8, src, 8);
    }
  }
  int target = -1;
  if (!c->is_short) {
    unsigned temps[] = {l->tmp0, l->tmp1, l->tmp2};
    for (unsigned k = 0; k < 3; ++k)
      if (!(busy & (1u << temps[k]))) { target = (int)temps[k]; break; }
    unsigned src = x64_read_gpr(s, f, a, l, v->a, target < 0 ? l->tmp0 : (unsigned)target);
    if (target >= 0) x64_mov(s, (unsigned)target, src);
    else if (l->call_tmp_disp) x64_store_mem(s, 5, l->call_tmp_disp, src, 8);
    else return 0;
  }
  for (unsigned j = 0; j < nreg; ++j) {
    unsigned gpr = (unsigned)l->abi.int_args[j];
    x64_load_mem(s, gpr, 4, (int)j * 8, 8, 0);
    if (f->call_args[c->arg_start + j].is_f64)
      x64_movq_i2f(s, j, gpr, f->use_avx);
  }
  if (tmp_space) x64_alu_imm32(s, 0, 4, (int)tmp_space);
  if (c->is_short) {
    unsigned site = x64_call_rel32(s);
    return x64_record_blob_ref(off, site, c->short_data_idx, 0, 2);
  }
  if (target >= 0) x64_call_reg(s, (unsigned)target);
  else x64_call_mem(s, 5, l->call_tmp_disp);
  return 1;
}
#endif

/* Protect the indirect callee and the count before changing argument regs. */
static int x64_parallel_call(X64Stream *s, const AirFunction *f,
                             const AirAllocation *a, const X64Layout *l,
                             const AirValue *v, const AirCall *c, AirOffsets *off) {
  unsigned call_r = l->tmp1;
  if (!c->is_short) {
    unsigned arg_clob = (1u << l->tmp0) | (1u << l->tmp2);
    for (unsigned j = 0; j < c->nargs; j++)
      arg_clob |= 1u << (unsigned)l->abi.int_args[j];
#if !AIR_X64_WIN64
    if (x64_sysv_varg_uses_rax(f, c, 0)) arg_clob |= 1u;
#endif
    unsigned src = x64_read_gpr(s, f, a, l, v->a, l->tmp1);
    if (!(arg_clob & (1u << src))) call_r = src;
    else if (src != l->tmp1) x64_mov(s, l->tmp1, src);
  }
#if !AIR_X64_WIN64
  /* A dynamic count may itself occupy an argument register and need not
   * also be a positional argument. Consume it before the parallel moves.
   * Without pins, RAX is reserved and never a move destination/scratch. */
  if (x64_sysv_varg_uses_rax(f, c, 0)) x64_sysv_varg_rax(s, f, a, l, c, 0);
#endif
  x64_parallel_int_args(s, f, a, l, c, NULL, c->nargs,l->abi.int_args);
  if (!c->is_short) {
    x64_call_reg(s, call_r);
  } else {
    unsigned site = x64_call_rel32(s);
    if (!x64_record_blob_ref(off, site, c->short_data_idx, 0, 2)) return 0;
  }
  return !s->failed;
}

static void x64_emit_masked_branch(X64Stream *s, const AirFunction *f,
                                   const AirAllocation *a, const X64Layout *l,
                                   const AirBlock *b, int invert,
                                   const void *mem_opnd) {
  AirMaskedBranch p = air_selected_masked_branch(f, b);
  unsigned cc = (p.equal ? 4u : 5u) ^ (unsigned)(invert ? 1u : 0u);
  if (mem_opnd) {
    /* Caller verified single-use AIR_LOAD + guard-page-safe width/disp/imm. */
    const int *m = (const int *)mem_opnd;
    /* Layout: {base_reg, index_reg, scale, disp, width, imm_lo, imm_hi} */
    uint64_t imm = (uint64_t)(uint32_t)m[5] | ((uint64_t)(uint32_t)m[6] << 32);
    x64_test_mem_imm(s, (unsigned)m[0], m[1], (unsigned)m[2], (int32_t)m[3], m[4], imm);
    (void)x64_jcc_rel32(s, cc);
    return;
  }
  if (a->spill[p.a] == X64_MASK_BYTE_FRAME) {
    int64_t off = (int64_t)l->frame_base_disp + (int64_t)f->v[f->v[p.a].a].imm;
    if (off < INT32_MIN || off > INT32_MAX) { s->failed=1; return; }
    x64_put(s, 0xf6, 1);
    x64_mem_disp(s, 0, 5 /* rbp */, (int32_t)off);
    x64_put(s, p.mask, 1);
    (void)x64_jcc_rel32(s, cc);
    return;
  }
  unsigned lhs = x64_read_gpr(s, f, a, l, p.a, l->tmp0);
  uint64_t imm = p.mask;
  if (p.literal && imm <= UINT8_MAX) {
    if (lhs == 0) {
      x64_put(s, 0xa8, 1); /* test al, imm8 */
      x64_put(s, imm, 1);
    } else {
      if (lhs >= 4) x64_put(s, x64_rex_w(0, 0, 0, lhs), 1); /* REX selects spl/bpl/sil/dil/r8b..r15b */
      x64_put(s, 0xf6, 1);
      x64_put(s, x64_modrm(0, lhs), 1);
      x64_put(s, imm, 1);
    }
  } else if (p.literal && (imm <= UINT32_MAX ||
             imm == (uint64_t)(int64_t)(int32_t)imm)) {
    x64_put(s, x64_rex_w(imm > UINT32_MAX, 0, 0, lhs), 1);
    x64_put(s, 0xf7, 1);
    x64_put(s, x64_modrm(0, lhs), 1);
    x64_put(s, (uint32_t)imm, 4);
  } else {
    unsigned rhs = l->tmp1;
    if (p.literal) x64_imm(s, rhs, imm);
    else rhs = x64_read_gpr(s, f, a, l, p.b, rhs);
    x64_put(s, x64_rex_w(p.width > 32, rhs, 0, lhs), 1);
    x64_put(s, 0x85, 1);
    x64_put(s, x64_modrm(rhs, lhs), 1);
  }
  (void)x64_jcc_rel32(s, cc);
}

/* GNU's native x86-64 non-local-jump buffer stores saved RBP, receiver
 * PC and exact RSP. C23 owns the returns-twice CFG edge and pinned R11;
 * the AIR backend owns every instruction and the final unwind transition. */
static inline int x64_emit_native_fragment(X64Stream *s,const AirFunction *f,
                                           const X64Layout *L, AirX64Fragment kind) {
  enum { AX=0, SP=4, BP=5, PC=10, BUF=11 };
  if(AIR_X64_WIN64 || !x64_ensure(s,48))return 0;
  if(kind==AIR_X64_FRAGMENT_GNU_SETJMP||kind==AIR_X64_FRAGMENT_GNU_LONGJMP){
    bool pin=false;
    for(int j=0;j<f->npins;j++)pin|=f->pin_regs[j]==BUF;
    if(!pin||f->x64_realign_rsp||(kind==AIR_X64_FRAGMENT_GNU_SETJMP&&!f->x64_gnu_setjmp))
      return 0;
  }
  switch(kind){
  case AIR_X64_FRAGMENT_THREAD_FENCE:x64_mfence(s);break;
  case AIR_X64_FRAGMENT_SIGNAL_FENCE:x64_nop(s);break;
  case AIR_X64_FRAGMENT_GNU_SETJMP:{
    x64_store_mem(s,BUF,0,BP,8);
    unsigned receiver=x64_lea_rip(s,AX);
    x64_store_mem(s,BUF,8,AX,8);
    x64_store_mem(s,BUF,16,SP,8);
    x64_zero(s,BUF); /* initial return supplies zero */
    x64_put(s,0xeb,1); /* bounded private rel8 over ENDBR64 plus a MOV */
    unsigned done=s->len;
    x64_put(s,0,1);
    if(!x64_patch_rel32(s,receiver,(int32_t)(s->len-(receiver+4))))return 0;
    x64_endbr64(s);
    x64_imm(s,BUF,1); /* resumed return supplies one */
    if(s->failed || s->len-done-1>INT8_MAX)return 0;
    s->bytes[done]=(uint8_t)(s->len-done-1);
    break;
  }
  case AIR_X64_FRAGMENT_GNU_LONGJMP:
    x64_load_mem(s,PC,BUF,8,8,0);
    x64_load_mem(s,AX,BUF,0,8,0);
    x64_load_mem(s,SP,BUF,16,8,0);
    x64_rr(s,0x89,AX,BP); /* mov %rax,%rbp in its store-direction spelling */
    if(f->x64_cfi){
      /* The receiver's FDE owns the resumed frame. Do not advertise a
       * recoverable return PC at the final transfer in this frame. */
      x64_cfi_emit(f,L,s->len,AIR_X64_CFI_REMEMBER,0);
      x64_cfi_emit(f,L,s->len,AIR_X64_CFI_UNDEFINED_RETURN,0);
    }
    x64_jmp_reg(s,PC);
    if(f->x64_cfi)x64_cfi_emit(f,L,s->len,AIR_X64_CFI_RESTORE_STATE,0);
    break;
  default:return 0;
  }
  return !s->failed;
}

/* The divisor must survive staging the low and high machine operands.
 * This is the incumbent repair, shared with the literal mul/rem fallback. */
static inline unsigned x64_stage_word_pair(X64Stream *s, unsigned lhs, unsigned rhs,
                                           unsigned tmp2, unsigned low, unsigned high) {
  if (rhs == low || rhs == high) {
    unsigned safe = (tmp2 != low && tmp2 != high) ? tmp2 : 11u;
    x64_mov(s, safe, rhs);
    rhs = safe;
  }
  x64_mov(s, low, lhs);
  return rhs;
}

/* Stable-partition executed blocks before never-executed ones using PGO block
 * counts. Hot blocks keep their relative order, so every hot fallthrough edge
 * survives and any inserted jump lands on a cold edge; cold code sinks to the
 * end of the function. Returns a malloc'd permutation, or NULL to keep index
 * order (no profile, switches whose tables assume adjacency, or nothing cold). */
static unsigned *x64_pgo_block_order(const AirFunction *f) {
  if (!f->block_counts || f->nb < 2 || f->nswitches) return NULL;
  unsigned nb = f->nb;
  unsigned *order = (unsigned *)malloc((size_t)nb * sizeof *order);
  if (!order) return NULL;
  unsigned n = 0;
  order[n++] = 0; /* the entry block always stays first */
  for (unsigned k = 1; k < nb; k++)
    if (f->block_counts[k] > 0) order[n++] = k;
  unsigned n_hot = n;
  for (unsigned k = 1; k < nb; k++)
    if (f->block_counts[k] == 0) order[n++] = k;
  if (n_hot == nb) { /* nothing to sink */
    free(order);
    return NULL;
  }
  return order;
}

/* O1+ explicit-hint-only trace. No hints means no CFG walk and no allocation.
 * Keep entry first, never move an already visited block, and preserve lexical
 * fallthrough on all unannotated JNZs. Switches, label addresses, asm and
 * address-sensitive/unwind sites retain their original order. */
static unsigned *x64_source_block_order(const AirFunction *f) {
  if(!air_function_feature_enabled(f,AIR_OPT_FEATURE_SOURCE_HINTS)||!f->source_hints||
     f->block_counts||f->branch_prob||f->nb<2||f->nswitches||f->nasms||
     f->has_setjmp||f->x64_cfi||f->x64_debug)return NULL;
  int useful=0;
  for(unsigned k=0;k<f->nb;k++){
    if(f->block[k].exit==AIR_JMPI)return NULL;
    if(air_source_taken_hint(f,k)>501&&f->block[k].target!=k+1)useful=1;
  }
  if(!useful)return NULL;
  for(unsigned v=0;v<f->nv;v++)if(f->v[v].op==AIR_LADDR)return NULL;
  unsigned *order=malloc((size_t)f->nb*sizeof *order);
  unsigned char *seen=calloc(f->nb,1);
  if(!order||!seen){free(order);free(seen);return NULL;}
  unsigned n=0;int changed=0;
  for(unsigned seed=0;seed<f->nb;seed++){
    unsigned k=seed;
    while(k<f->nb&&!seen[k]){
      changed|=n!=k;order[n++]=k;seen[k]=1;
      const AirBlock *b=&f->block[k];
      if(b->exit==AIR_JNZ&&air_source_taken_hint(f,k)>501&&!seen[b->target])k=b->target;
      else if(b->exit==AIR_JNZ)k=air_jnz_false(b,k);
      else if(b->exit==AIR_NEXT)k++;
      else break;
    }
  }
  free(seen);if(!changed){free(order);return NULL;}return order;
}

/* ---- I-cache-aware layout helpers (AIR_X64_OPT_ICACHE_LAYOUT) ---- */

/* Resolve once at layout admission. Direct generator clients may bypass
 * air_valid(); untagged old padding and invalid tagged payloads both use
 * the historical defaults, never an unchecked shift or padding count. */
static inline AirX64IcacheTuning x64_icache_tuning(const AirFunction *f) {
  if (air_function_feature_enabled(f,AIR_OPT_FEATURE_ICACHE_TUNING) &&
      air_x64_icache_tuning_valid(f->x64_icache_tuning))
    return f->x64_icache_tuning;
  return (AirX64IcacheTuning){0};
}

/* Intel-recommended multi-byte NOPs. Padding must decode cheaply even when a
 * cold predecessor makes it reachable. */
static void x64_pad_nops(X64Stream *s, unsigned bytes) {
  static const uint8_t nops[9][8] = {
    {0},
    {0x90},
    {0x66, 0x90},
    {0x0f, 0x1f, 0x00},
    {0x0f, 0x1f, 0x40, 0x00},
    {0x0f, 0x1f, 0x44, 0x00, 0x00},
    {0x66, 0x0f, 0x1f, 0x44, 0x00, 0x00},
    {0x0f, 0x1f, 0x80, 0x00, 0x00, 0x00, 0x00},
    {0x0f, 0x1f, 0x84, 0x00, 0x00, 0x00, 0x00, 0x00},
  };
  while (bytes) {
    unsigned chunk = bytes > 8 ? 8 : bytes;
    x64_put(s, nops[chunk][0], 1);
    for (unsigned i = 1; i < chunk; i++) x64_put(s, nops[chunk][i], 1);
    bytes -= chunk;
  }
}

/* Keep a branch-only integer comparison in EFLAGS across exactly one
 * assigned integer variable copy. Do not sink the CMP: the copy may replace
 * an operand's register. The accepted VSET is emitted explicitly below as a
 * single MOV, not through the general rematerialization path (zero uses XOR).
 * Values and their uses are block-local in verified AIR. */
static int x64_cmp_var_copy(const AirFunction *f, const AirAllocation *a,
                            const AirBlock *b, unsigned cmp, int *pins_ok) {
  if (b->end - cmp > 5 || f->nasms || f->npins || f->x64_debug ||
      a->reg[cmp] < 0 || air_is_float_type(f->v[cmp].type)) return -1;
  int copy = -1;
  for (unsigned j = cmp + 1; j < b->end; ++j) {
    const AirValue *v = &f->v[j];
    if (!a->last[j] || v->op == AIR_NOP || v->op == AIR_IMM) continue;
    if (copy >= 0 || v->op != AIR_VSET || v->a == cmp || v->aux ||
        air_is_float_type(f->vars[v->imm].type) || air_is_float_type(f->v[v->a].type) ||
        x64_reg_at(a,v->a,j) < 0 ||
        (a->var_reg[v->imm] < 0 && a->var_slot[v->imm] < 0)) return -1;
    copy = (int)j;
  }
  if (copy < 0) return -1;
  /* Explicit physical register observers can exist without an npins entry. */
  if (*pins_ok < 0) {
    *pins_ok = 1;
    for (unsigned j = 0; j < f->nv; ++j)
      if (f->v[j].op == AIR_PIN_GET || f->v[j].op == AIR_PIN_SET ||
          f->v[j].op == AIR_PIN_ADDR) { *pins_ok = 0; break; }
  }
  return *pins_ok ? copy : -1;
}

/* A low-only load reads the same bytes at the original position, but its
 * upper register bits need not be sign-extended. A byte-only compare can
 * likewise omit the normalization after SETcc. Prove every syntactic use
 * is a real memory store of no more than the defined width; opaque operands,
 * promoted homes, live normalizations and wider observations veto. */
static inline uint64_t x64_block_use_bit(const AirBlock *b,unsigned id) {
  return id>=b->start && id<b->end && id-b->start<64 ? UINT64_C(1)<<(id-b->start) : 0;
}
typedef struct { uint64_t load8,load16,load32,cmp8; } X64LowStoreSinks;
static X64LowStoreSinks x64_store_only_loads(const AirFunction *f,const X64Layout *L,const AirBlock *b) {
  X64LowStoreSinks out={0};
  if(b->end>f->nv || b->end-b->start>64) return out;
  uint64_t l8=0,l16=0,l32=0,c8=0,s8=0,s16=0,s32=0;
  uint64_t reject=air_exit_has_value(b->exit)?x64_block_use_bit(b,b->result):0,uses=reject;
  /* AIR values are local and every operand must precede its consumer. The
   * reverse walk sees all later syntactic uses, including ones hidden by
   * allocator folding. No last[] inference; no partial-load-width change. */
  for(unsigned i=b->end;i-- > b->start;) {
    const AirValue *v=&f->v[i];
    const uint64_t bit=x64_block_use_bit(b,i);
    if(v->op==AIR_LOAD && air_int_width(v->type)>=32) {
      if(v->aux==1||v->aux==(1|16))l8|=bit;
      if(v->aux==(2|16))l16|=bit;
      if(v->aux==(4|16))l32|=bit;
    } else if(v->op==AIR_ICMP)c8|=bit;
    if(v->op==AIR_CALL||v->op==AIR_RAW_ASM||v->op==AIR_PIN_GET||v->op==AIR_PIN_SET||
       v->op==AIR_PIN_ADDR) return out;
    int n=air_arity(v->op);
    if(n<0 || (n>=1&&(v->a<b->start||v->a>=i)) || (n>=2&&(v->b<b->start||v->b>=i)) ||
       (n==3&&(v->c<b->start||v->c>=i))) return out;
    if(n>=1) {
      uint64_t lhs=x64_block_use_bit(b,v->a);
      /* Direct scalar locals may leave dead SEXT or ZEXT after redirecting
       * the stores to the load. A live normalization still vetoes: other
       * selector rules can assume the load already performed it. */
      const AirValue *p=&f->v[v->a];
      int dead_normalize=(v->op==AIR_SEXT||v->op==AIR_ZEXT) &&
        (v->aux==1||v->aux==2||v->aux==4) && air_int_width(v->type)>=32 && !(uses&bit) &&
        p->op==AIR_LOAD && p->aux==(v->aux|(v->op==AIR_SEXT?16:0)) && air_int_width(p->type)>=32;
      if(!dead_normalize)reject|=lhs;
      uses|=lhs;
    }
    if(n>=2) {
      uint64_t rhs=x64_block_use_bit(b,v->b);uses|=rhs;
      if(v->op==AIR_STORE && (v->aux==1||v->aux==2||v->aux==4) && x64_promoted_frame_reg(f,L,v->a)<0) {
        if(v->aux==1)s8|=rhs;else if(v->aux==2)s16|=rhs;else s32|=rhs;
      } else reject|=rhs;
    }
    if(n==3){uint64_t third=x64_block_use_bit(b,v->c);uses|=third;reject|=third;}
  }
  uint64_t byte=s8&~(s16|s32|reject),word=(s8|s16)&~(s32|reject);
  out.load8=l8&byte;out.load16=l16&word;out.load32=l32&(s8|s16|s32)&~reject;out.cmp8=c8&byte;
  return out;
}

static inline void x64_vzeroupper(X64Stream *s) {
  x64_put(s, 0xc5, 1);
  x64_put(s, 0xf8, 1);
  x64_put(s, 0x77, 1);
}

static inline int x64_op_uses_ymm(const AirFunction *f, const AirValue *v) {
  if (air_val_vec_bytes(v) >= 32u ||
      v->op == AIR_V256_FMADD_RR ||
      (v->op == AIR_V128_STORE && v->b < f->nv && air_val_vec_bytes(&f->v[v->b]) >= 32u) ||
      ((v->op == AIR_VEC_CMP_MASK || v->op == AIR_SVEC_REDUCE) &&
       v->a < f->nv && air_val_vec_bytes(&f->v[v->a]) >= 32u) ||
      v->op == AIR_V256_LANE_MEM || v->op == AIR_X64_V256_CMP ||
      v->op == AIR_X64_V256_MOVEMASK)
    return 1;
  if (v->op == AIR_VSET && v->imm < f->nvars &&
      air_var_vec_bytes(&f->vars[v->imm]) >= 32u)
    return 1;
  if (v->op == AIR_V128_FMA_ACCUM_MEM && (v->imm & 32u))
    return 1;
  if ((v->op == AIR_MEMCPY_SMALL || v->op == AIR_MEMSET_SMALL) &&
      !f->x64_no_sse && (f->target_features & AIR_FEATURE_AVX2) &&
      v->imm >= 32 && v->imm <= 128)
    return 1;
  return 0;
}

static inline int x64_op_uses_legacy_sse(const AirFunction *f, const AirValue *v) {
  if (x64_op_uses_ymm(f, v)) return 0;
  if (air_is_xmm_type(v->type)) return 1;
  switch (v->op) {
  case AIR_FADD: case AIR_FSUB: case AIR_FMUL: case AIR_FDIV:
  case AIR_FNEG: case AIR_FABS: case AIR_FSQRT: case AIR_FCMP:
  case AIR_I2F: case AIR_U2F: case AIR_F2I: case AIR_F2U: case AIR_FCONVERT:
  case AIR_BITCAST_I2F: case AIR_BITCAST_F2I:
  case AIR_V128_LOAD: case AIR_V128_STORE: case AIR_V128_BIN_RR:
  case AIR_V128_LANE_RR: case AIR_V128_SPLAT_RR: case AIR_VEC_CMP_MASK:
  case AIR_V128_BIN_MEM: case AIR_V128_LANE_MEM: case AIR_V128_FMA_ACCUM_MEM:
  case AIR_X64_V128_CMP: case AIR_X64_V128_MOVEMASK:
  case AIR_X64_V128_SHR_BYTES: case AIR_X64_V128_MOVNTDQ:
  case AIR_MEMCPY_SMALL: case AIR_MEMSET_SMALL: case AIR_MEMCMP_SMALL:
  case AIR_CALL: case AIR_RAW_ASM:
    return 1;
  case AIR_LOAD: case AIR_STORE:
    return ((unsigned)v->aux & 32u) != 0;
  case AIR_VSET:
    return v->imm < f->nvars && air_is_xmm_type(f->vars[v->imm].type);
  default:
    return 0;
  }
}

static inline unsigned x64_peel_ext_copies(const AirFunction *f,unsigned id) {
  for(unsigned n=0;n<8 && id<f->nv && f->v[id].op==AIR_COPY;n++) {
    unsigned src=f->v[id].a;
    if(src>=id) break;
    if(air_int_width(f->v[id].type)==64 && air_int_width(f->v[src].type)==32) break;
    id=src;
  }
  return id;
}

static inline int x64_val_already_zext(const AirFunction *f, unsigned id, int w) {
  id=x64_peel_ext_copies(f,id);
  if (id >= f->nv || (w != 1 && w != 2 && w != 4)) return 0;
  const AirValue *p = &f->v[id];
  uint64_t mask = (UINT64_C(1) << ((unsigned)w * 8u)) - 1u;
  switch (p->op) {
  case AIR_LOAD: {
    unsigned lw = (unsigned)p->aux & 15u;
    return !((unsigned)p->aux & (16u | 32u)) && lw > 0 && lw <= (unsigned)w;
  }
  case AIR_COPY:
    return w == 4 && air_int_width(p->type) == 64 &&
           p->a < f->nv && f->v[p->a].type == AIR_U32;
  case AIR_ZEXT:
    return p->aux > 0 && p->aux <= w;
  case AIR_ICMP: case AIR_FCMP: case AIR_ZERO:
  case AIR_X64_CTZ: case AIR_X64_TZCNT: case AIR_X64_BSR32: case AIR_X64_BSR64:
    return 1;
  case AIR_IMM:
    return !p->symbol_kind &&
           (air_int_width(p->type) == 32 ? (w == 4 || (p->imm & UINT32_MAX) <= mask)
                                         : p->imm <= mask);
  case AIR_ADD: case AIR_SUB: case AIR_MUL: case AIR_OR: case AIR_XOR:
  case AIR_NEG: case AIR_BNOT: case AIR_UDIV: case AIR_UMOD:
    /* Native 32-bit x86-64 ALU/div instructions implicitly zero-extend [31:0] -> [63:32]. */
    return w == 4 && air_int_width(p->type) == 32;
  case AIR_X64_V128_MOVEMASK:
    return w >= 2;
  case AIR_X64_V256_MOVEMASK:
    return w >= 4;
  case AIR_AND:
    if (w == 4 && air_int_width(p->type) == 32) return 1;
    return (p->a < f->nv && f->v[p->a].op == AIR_IMM && f->v[p->a].imm <= mask) ||
           (p->b < f->nv && f->v[p->b].op == AIR_IMM && f->v[p->b].imm <= mask);
  case AIR_SHR:
    if (air_int_width(p->type) == 32)
      return w == 4 && p->b < f->nv && f->v[p->b].op == AIR_IMM &&
             (f->v[p->b].imm & 31u) != 0;
    return air_int_width(p->type) == 64 && p->b < f->nv && f->v[p->b].op == AIR_IMM &&
           f->v[p->b].imm >= 64u - (unsigned)w * 8u && f->v[p->b].imm < 64u;
  default:
    return 0;
  }
}

static inline int x64_val_already_sext(const AirFunction *f, unsigned id, int w) {
  id=x64_peel_ext_copies(f,id);
  if (id >= f->nv || (w != 1 && w != 2 && w != 4)) return 0;
  const AirValue *p = &f->v[id];
  uint64_t smax = (UINT64_C(1) << ((unsigned)w * 8u - 1u)) - 1u;
  switch (p->op) {
  case AIR_LOAD: {
    unsigned lw = (unsigned)p->aux & 15u;
    if ((unsigned)p->aux & 32u) return 0;
    if ((unsigned)p->aux & 16u) return lw > 0 && lw <= (unsigned)w;
    return lw > 0 && lw < (unsigned)w;
  }
  case AIR_COPY:
    return w == 4 && air_int_width(p->type) == 64 &&
           p->a < f->nv && f->v[p->a].type == AIR_I32;
  case AIR_SEXT:
    return p->aux > 0 && p->aux <= w;
  case AIR_ZEXT:
    return p->aux > 0 && p->aux < w;
  case AIR_ICMP: case AIR_FCMP: case AIR_ZERO:
  case AIR_X64_CTZ: case AIR_X64_TZCNT: case AIR_X64_BSR32: case AIR_X64_BSR64:
    return 1;
  case AIR_IMM:
    if (p->symbol_kind) return 0;
    if (air_int_width(p->type) == 32) return (uint32_t)p->imm <= smax;
    return (int64_t)p->imm >= -(int64_t)(smax + 1u) && (int64_t)p->imm <= (int64_t)smax;
  case AIR_ADD: case AIR_MUL:
    /* Native 32-bit ADD/MUL implicitly zero-extends [31:0] -> [63:32]. When the
     * bounded nonnegative ceiling is provably < 2^31, the hardware zero-extension
     * already equals the 64-bit sign extension, eliminating redundant movsxd. */
    return w == 4 && air_int_width(p->type) == 32 &&
           air_local_s32_ceiling(f, p, 4) < (UINT64_C(1) << 31);
  case AIR_AND:
    return (p->a < f->nv && f->v[p->a].op == AIR_IMM && f->v[p->a].imm <= smax) ||
           (p->b < f->nv && f->v[p->b].op == AIR_IMM && f->v[p->b].imm <= smax);
  case AIR_SAR:
    return air_int_width(p->type) == 64 && p->b < f->nv && f->v[p->b].op == AIR_IMM &&
           f->v[p->b].imm >= 64u - (unsigned)w * 8u && f->v[p->b].imm < 64u;
  case AIR_SHR:
    return air_int_width(p->type) == 64 && p->b < f->nv && f->v[p->b].op == AIR_IMM &&
           f->v[p->b].imm > 64u - (unsigned)w * 8u && f->v[p->b].imm < 64u;
  default:
    return 0;
  }
}

static inline int x64_value_nonneg_u64(const AirFunction *f, unsigned id) {
  for (unsigned n = 0; n < 8 && id < f->nv; n++) {
    const AirValue *p = &f->v[id];
    if (p->op == AIR_COPY) {
      if (p->a >= id || air_int_width(p->type) != air_int_width(f->v[p->a].type))
        return 0;
      id = p->a;
      continue;
    }
    if (x64_val_already_zext(f, id, 4)) return 1;
    switch (p->op) {
    case AIR_IMM:
      return !p->symbol_kind && (p->imm >> 63) == 0;
    case AIR_AND:
      return (p->a < f->nv && f->v[p->a].op == AIR_IMM &&
              !f->v[p->a].symbol_kind && (f->v[p->a].imm >> 63) == 0) ||
             (p->b < f->nv && f->v[p->b].op == AIR_IMM &&
              !f->v[p->b].symbol_kind && (f->v[p->b].imm >> 63) == 0);
    case AIR_SHR:
      return p->b < f->nv && f->v[p->b].op == AIR_IMM &&
             !f->v[p->b].symbol_kind &&
             f->v[p->b].imm >= 1u && f->v[p->b].imm < 64u;
    case AIR_SAR:
      return p->b < f->nv && f->v[p->b].op == AIR_IMM &&
             !f->v[p->b].symbol_kind &&
             f->v[p->b].imm >= 1u && f->v[p->b].imm < 64u &&
             p->a < id && x64_value_nonneg_u64(f, p->a);
    case AIR_ZEXT:
      return p->aux > 0 && p->aux < 8;
    default:
      return 0;
    }
  }
  return 0;
}

static inline int x64_cmp_matches_flags(const AirFunction *f, const AirValue *cv,
                                        int zf_val, unsigned *cc_out) {
  if (zf_val < 0 || cv->op != AIR_ICMP) return 0;
  unsigned zw = air_int_width(f->v[zf_val].type);
  if (!zw || zw != air_int_width(f->v[cv->a].type)) return 0;
  uint64_t mask = air_width_mask(zw);
  int lhs_zf = (cv->a == (unsigned)zf_val && cv->b < f->nv &&
                f->v[cv->b].op == AIR_IMM && !f->v[cv->b].symbol_kind &&
                (f->v[cv->b].imm & mask) == 0);
  int rhs_zf = !lhs_zf && (cv->b == (unsigned)zf_val && cv->a < f->nv &&
                f->v[cv->a].op == AIR_IMM && !f->v[cv->a].symbol_kind &&
                (f->v[cv->a].imm & mask) == 0);
  if (!lhs_zf && !rhs_zf) return 0;
  AirCc cc = (AirCc)cv->aux;
  if (cc == AIR_CC_EQ) { if (cc_out) *cc_out = 0x4u; return 1; }
  if (cc == AIR_CC_NE) { if (cc_out) *cc_out = 0x5u; return 1; }
  /* After any ZF+SF-setting op (add/sub/inc/dec/and/or/xor/neg), SF is the
   * exact sign bit of the post-op result (even on signed overflow):
   * result <s 0 iff SF==1 (js = 0x8), result >=s 0 iff SF==0 (jns = 0x9). */
  if ((lhs_zf && cc == AIR_CC_SLT) || (rhs_zf && cc == AIR_CC_SGT)) {
    if (cc_out) *cc_out = 0x8u; /* js */
    return 1;
  }
  if ((lhs_zf && cc == AIR_CC_SGE) || (rhs_zf && cc == AIR_CC_SLE)) {
    if (cc_out) *cc_out = 0x9u; /* jns */
    return 1;
  }
  return 0;
}

static inline int x64_cmp_matches_zf(const AirFunction *f, const AirValue *cv, int zf_val) {
  if (zf_val < 0 || cv->op != AIR_ICMP ||
      (cv->aux != AIR_CC_EQ && cv->aux != AIR_CC_NE))
    return 0;
  return x64_cmp_matches_flags(f, cv, zf_val, NULL);
}

/* Return 1 if x64_edge_emit(blk_idx) preserves EFLAGS (only X64_RA_CONST==0
 * emits `xor`, which clobbers flags; all mov/load/store/nonzero-imm preserve). */
static inline int x64_edge_preserves_flags(const X64Layout *l, unsigned blk_idx) {
  const X64RaBinding *r = l->holes ? l->holes->residency : NULL;
  if (!r || !r->index || !r->index[blk_idx]) return 1;
  unsigned first = r->index[blk_idx] - 1u, n = r->length[blk_idx];
  if (first > r->used || n > r->used - first) return 0;
  for (unsigned j = 0; j < n; j++) {
    X64RaPlace a = r->steps[first + j].src;
    if (a.kind == X64_RA_CONST && a.id == 0) return 0;
  }
  return 1;
}

typedef struct {
  unsigned load_id;
  unsigned ext_id;      /* optional single-use ZEXT/SEXT/COPY id, or UINT32_MAX */
  unsigned other_id;    /* register operand id, or UINT32_MAX when is_imm */
  unsigned base_reg;
  int index_reg;        /* -1 when displacement-only */
  unsigned scale;
  int32_t disp;
  int wide;             /* 1 = 64-bit, 0 = narrower */
  int width;            /* exact memory width in bytes: 1, 2, 4, or 8 */
  int mem_lhs;          /* 1 = CMP m, r/imm; 0 = op r, m */
  int is_imm;           /* 1 = CMP/TEST m, imm */
  uint64_t imm;         /* immediate value when is_imm */
  unsigned cc_override; /* 0 = keep original cc; else (AirCc + 1) */
  int is_rip;           /* 1 = direct [rip + disp32] via AIR_DATA_ADDR */
  int rip_data_idx;
  int64_t rip_extra;
} X64MemOpnd;

static inline void x64_jmp_mem_scaled(X64Stream *s, unsigned base, int idx,
                                      unsigned scale, int32_t disp) {
  if (base >= 16 || idx < -1 || idx >= 16 || idx == 4 || scale > 3u) {
    s->failed = 1; return;
  }
  x64_put_rex_opt(s, 0, 0, idx < 0 ? 0u : (unsigned)idx, base);
  x64_put(s, 0xff, 1);
  if (idx < 0) x64_mem_disp(s, 4, base, disp);
  else x64_mem_scaled_disp(s, 4, base, (unsigned)idx, scale, disp);
}

static inline unsigned x64_jmp_rip(X64Stream *s) {
  x64_put(s, 0xff, 1);
  x64_put(s, 0x25, 1); /* FF /4 [rip + disp32] */
  unsigned site = s->len;
  x64_put(s, 0, 4);
  return site;
}

static inline unsigned x64_load_rip(X64Stream *s, unsigned dst, int width, int is_signed) {
  if (dst >= 16 || (width != 1 && width != 2 && width != 4 && width != 8)) {
    s->failed = 1; return 0;
  }
  if (width == 1 || width == 2) {
    x64_put_rex_opt(s, is_signed, dst, 0, 0);
    x64_put(s, width == 1 ? (is_signed ? 0xbe0f : 0xb60f)
                          : (is_signed ? 0xbf0f : 0xb70f), 2);
  } else if (width == 4) {
    if (is_signed) {
      x64_put_rex_opt(s, 1, dst, 0, 0);
      x64_put(s, 0x63, 1);
    } else {
      x64_put_rex_opt(s, 0, dst, 0, 0);
      x64_put(s, 0x8b, 1);
    }
  } else {
    x64_put_rex_opt(s, 1, dst, 0, 0);
    x64_put(s, 0x8b, 1);
  }
  x64_put(s, 0x05u | ((dst & 7u) << 3), 1);
  unsigned site = s->len;
  x64_put(s, 0, 4);
  return site;
}

static inline unsigned x64_store_rip(X64Stream *s, unsigned src, int width) {
  if (src >= 16 || (width != 1 && width != 2 && width != 4 && width != 8)) {
    s->failed = 1; return 0;
  }
  if (width == 2) x64_put(s, 0x66, 1);
  if (width == 1 && (src & 7u) >= 4u)
    x64_put(s, x64_rex_w(0, src, 0, 0), 1);
  else
    x64_put_rex_opt(s, width == 8, src, 0, 0);
  x64_put(s, width == 1 ? 0x88 : 0x89, 1);
  x64_put(s, 0x05u | ((src & 7u) << 3), 1);
  unsigned site = s->len;
  x64_put(s, 0, 4);
  return site;
}

static inline unsigned x64_cmp_rip_reg(X64Stream *s, int width, int mem_lhs, unsigned reg) {
  if (reg >= 16 || (width != 1 && width != 2 && width != 4 && width != 8)) {
    s->failed = 1; return 0;
  }
  if (width == 1) {
    if (reg >= 4) x64_put(s, x64_rex_w(0, reg, 0, 0), 1);
    x64_put(s, mem_lhs ? 0x38u : 0x3au, 1);
  } else {
    if (width == 2) x64_put(s, 0x66, 1);
    x64_put_rex_opt(s, width == 8, reg, 0, 0);
    x64_put(s, mem_lhs ? 0x39u : 0x3bu, 1);
  }
  x64_put(s, 0x05u | ((reg & 7u) << 3), 1);
  unsigned site = s->len;
  x64_put(s, 0, 4);
  return site;
}

static inline unsigned x64_mem_alu_rip(X64Stream *s, unsigned opcode, int wide, unsigned reg) {
  if (reg >= 16) { s->failed = 1; return 0; }
  x64_put_rex_opt(s, wide, reg, 0, 0);
  x64_put(s, (uint8_t)opcode, 1);
  x64_put(s, 0x05u | ((reg & 7u) << 3), 1);
  unsigned site = s->len;
  x64_put(s, 0, 4);
  return site;
}

/* BMI2 RORX dst, src, imm8 (VEX.LZ.F2.0F3A.W{0,1} F0 /r ib). */
static inline void x64_rorx_imm(X64Stream *s, unsigned dst, unsigned src,
                                unsigned bits, unsigned count) {
  if (dst >= 16 || src >= 16 || (bits != 32 && bits != 64) || !count || count >= bits) {
    s->failed = 1; return;
  }
  uint8_t b1 = (uint8_t)(((dst < 8u) ? 0x80u : 0u) | 0x40u | ((src < 8u) ? 0x20u : 0u) | 0x03u);
  uint8_t b2 = (uint8_t)(((bits == 64u) ? 0x80u : 0u) | 0x78u | 0x03u);
  x64_put(s, 0xc4, 1);
  x64_put(s, b1, 1);
  x64_put(s, b2, 1);
  x64_put(s, 0xf0, 1);
  x64_put(s, x64_modrm(dst, src), 1);
  x64_put(s, (uint8_t)count, 1);
}

/* BMI2 SHLX/SARX/SHRX dst, lhs, rhs (VEX.LZ.{66,F3,F2}.0F38.W{0,1} F7 /r). */
static inline void x64_shift_bmi2(X64Stream *s, AirOp op, unsigned dst,
                                  unsigned lhs, unsigned rhs, int wide) {
  if (dst >= 16 || lhs >= 16 || rhs >= 16) { s->failed = 1; return; }
  unsigned pp = op == AIR_SHL ? 1u : op == AIR_SAR ? 2u : 3u;
  uint8_t b1 = (uint8_t)(((dst < 8u) ? 0x80u : 0u) | 0x40u | ((lhs < 8u) ? 0x20u : 0u) | 0x02u);
  uint8_t b2 = (uint8_t)(((wide ? 1u : 0u) << 7) | (((~rhs) & 0xfu) << 3) | pp);
  x64_put(s, 0xc4, 1);
  x64_put(s, b1, 1);
  x64_put(s, b2, 1);
  x64_put(s, 0xf7, 1);
  x64_put(s, x64_modrm(dst, lhs), 1);
}

static inline int x64_val_phys_zext(const AirFunction *f, const uint8_t *var_zext,
                                    unsigned id, int w) {
  if (x64_val_already_zext(f, id, w)) return 1;
  id = x64_peel_ext_copies(f, id);
  if (id >= f->nv || (w != 1 && w != 2 && w != 4)) return 0;
  const AirValue *p = &f->v[id];
  if (p->op == AIR_VGET && var_zext && p->imm < f->nvars &&
      var_zext[p->imm] > 0 && var_zext[p->imm] <= (uint8_t)w)
    return 1;
  return 0;
}

static inline int x64_val_phys_sext(const AirFunction *f, const uint8_t *var_sext,
                                    unsigned id, int w) {
  if (x64_val_already_sext(f, id, w)) return 1;
  id = x64_peel_ext_copies(f, id);
  if (id >= f->nv || (w != 1 && w != 2 && w != 4)) return 0;
  const AirValue *p = &f->v[id];
  if (p->op == AIR_VGET && var_sext && p->imm < f->nvars &&
      var_sext[p->imm] > 0 && var_sext[p->imm] <= (uint8_t)w)
    return 1;
  return 0;
}

static inline int x64_val_already_zext_var(const AirFunction *f, const uint8_t *var_zext,
                                           unsigned id, int w) {
  if (x64_val_already_zext(f, id, w)) return 1;
  id = x64_peel_ext_copies(f, id);
  if (id >= f->nv || (w != 1 && w != 2 && w != 4)) return 0;
  const AirValue *p = &f->v[id];
  if (p->op == AIR_VGET && var_zext && p->imm < f->nvars &&
      var_zext[p->imm] > 0 && var_zext[p->imm] <= (uint8_t)w)
    return 1;
  if ((p->type == AIR_U8 || p->type == AIR_U16 || p->type == AIR_U32) &&
      air_int_width(p->type) <= (unsigned)w * 8u)
    return 1;
  return 0;
}

static inline int x64_val_already_sext_var(const AirFunction *f, const uint8_t *var_sext,
                                           unsigned id, int w) {
  if (x64_val_already_sext(f, id, w)) return 1;
  id = x64_peel_ext_copies(f, id);
  if (id >= f->nv || (w != 1 && w != 2 && w != 4)) return 0;
  const AirValue *p = &f->v[id];
  if (p->op == AIR_VGET && var_sext && p->imm < f->nvars &&
      var_sext[p->imm] > 0 && var_sext[p->imm] <= (uint8_t)w)
    return 1;
  if ((p->type == AIR_I8 || p->type == AIR_I16 || p->type == AIR_I32) &&
      air_int_width(p->type) <= (unsigned)w * 8u)
    return 1;
  return 0;
}

static inline AirCc x64_swap_air_cc(AirCc cc) {
  switch (cc) {
  case AIR_CC_ULT: return AIR_CC_UGT;
  case AIR_CC_ULE: return AIR_CC_UGE;
  case AIR_CC_UGT: return AIR_CC_ULT;
  case AIR_CC_UGE: return AIR_CC_ULE;
  case AIR_CC_SLT: return AIR_CC_SGT;
  case AIR_CC_SLE: return AIR_CC_SGE;
  case AIR_CC_SGT: return AIR_CC_SLT;
  case AIR_CC_SGE: return AIR_CC_SLE;
  default: return cc;
  }
}

static inline AirCc x64_signed_to_unsigned_cc(AirCc cc) {
  switch (cc) {
  case AIR_CC_SLT: return AIR_CC_ULT;
  case AIR_CC_SLE: return AIR_CC_ULE;
  case AIR_CC_SGT: return AIR_CC_UGT;
  case AIR_CC_SGE: return AIR_CC_UGE;
  default: return cc;
  }
}

static AirCc x64_cmp_value_ex(X64Stream *s, const AirFunction *f,
                              const AirAllocation *a, const X64Layout *L,
                              const uint8_t *var_zext, const AirValue *cmp,
                              int *narrowed_out) {
  AirCc cc = (AirCc)cmp->aux;
  if (narrowed_out) *narrowed_out = 0;
  int wide = air_int_width(f->v[cmp->a].type) != 32;
  const AirValue *lhs_v = &f->v[cmp->a];
  const AirValue *rhs_v = &f->v[cmp->b];
  if (wide) {
    /* Narrow 64-bit compares between a proven zero-extended u32 value and an
     * unsigned 32-bit constant in [2^31, 2^32-1] to a 32-bit CMP imm32.
     * Both operands lie in [0, UINT32_MAX] (sign bit 63 == 0), so signed and
     * unsigned 64-bit comparisons agree with unsigned 32-bit CMP (avoiding a
     * scratch constant load, e.g. CPython Py_INCREF `rc >= 0xc0000000u`). */
    if (rhs_v->op == AIR_IMM && rhs_v->symbol_kind == AIR_SYMBOL_NONE &&
        rhs_v->imm <= UINT32_MAX &&
        ((int64_t)rhs_v->imm < INT32_MIN || (int64_t)rhs_v->imm > INT32_MAX) &&
        x64_val_already_zext_var(f, var_zext, cmp->a, 4)) {
      unsigned lhs = x64_read_gpr(s, f, a, L, cmp->a, L->tmp0);
      if (cc == AIR_CC_SLT || cc == AIR_CC_SLE ||
          cc == AIR_CC_SGT || cc == AIR_CC_SGE)
        cc = x64_signed_to_unsigned_cc(cc);
      x64_alu_imm_width(s, 7 /* cmp */, lhs, (int32_t)(uint32_t)rhs_v->imm, 0);
      if (narrowed_out) *narrowed_out = 1;
      return cc;
    }
    if (lhs_v->op == AIR_IMM && lhs_v->symbol_kind == AIR_SYMBOL_NONE &&
        lhs_v->imm <= UINT32_MAX &&
        ((int64_t)lhs_v->imm < INT32_MIN || (int64_t)lhs_v->imm > INT32_MAX) &&
        x64_val_already_zext_var(f, var_zext, cmp->b, 4)) {
      unsigned rhs = x64_read_gpr(s, f, a, L, cmp->b, L->tmp0);
      cc = x64_swap_air_cc(cc);
      if (cc == AIR_CC_SLT || cc == AIR_CC_SLE ||
          cc == AIR_CC_SGT || cc == AIR_CC_SGE)
        cc = x64_signed_to_unsigned_cc(cc);
      x64_alu_imm_width(s, 7 /* cmp */, rhs, (int32_t)(uint32_t)lhs_v->imm, 0);
      if (narrowed_out) *narrowed_out = 1;
      return cc;
    }
  }
  if (!L->leaf_noframe) {
    int lr = -1, lsp = -1, rr = -1, rsp = -1;
    x64_selected_home(s, a, L, cmp->a, 0, &lr, &lsp);
    x64_selected_home(s, a, L, cmp->b, 0, &rr, &rsp);
    if (lr < 0 && lsp >= 0 && lhs_v->op != AIR_IMM) {
      if (rhs_v->op == AIR_IMM && rhs_v->symbol_kind == AIR_SYMBOL_NONE) {
        int64_t iv = wide ? (int64_t)rhs_v->imm : (int64_t)(int32_t)(uint32_t)rhs_v->imm;
        if (!wide || (iv >= INT32_MIN && iv <= INT32_MAX)) {
          x64_cmp_mem_imm(s, 5, -1, 0, x64_spill_disp(L, lsp), wide ? 8 : 4, (uint64_t)iv);
          return cc;
        }
      } else if (rr >= 0) {
        x64_cmp_mem_reg(s, wide ? 8 : 4, 1, (unsigned)rr, 5, -1, 0, x64_spill_disp(L, lsp));
        return cc;
      }
    } else if (rr < 0 && rsp >= 0 && rhs_v->op != AIR_IMM && lr >= 0) {
      x64_cmp_mem_reg(s, wide ? 8 : 4, 0, (unsigned)lr, 5, -1, 0, x64_spill_disp(L, rsp));
      return cc;
    }
  }
  x64_cmp_value(s, f, a, L, cmp);
  return cc;
}

static inline int x64_has_seg_move_at(const AirFunction *f,
                                      const AirAllocation *a, unsigned pos) {
  return a->nmoves && pos < f->nv && a->move_off[pos] != a->move_off[pos + 1];
}

/* A dword destination also clears the upper half. Require an adjacent
 * sole consumer in the same home: last[] alone cannot exclude an earlier
 * full-width use. Keep the allocator's definitions and reads intact. */
static inline int x64_adjacent_zext32(const AirFunction *f, const AirAllocation *a,
                                      const X64Layout *L, const AirBlock *b, unsigned i,
                                      unsigned *z_out) {
  unsigned j = i + 1;
  while (j < b->end && !a->last[j]) ++j;
  if (j >= b->end || a->last[i] != j + 1 || a->reg[i] < 0 ||
      a->reg[i] != a->reg[j] || !a->last[j]) return 0;
  const AirValue *z = f->v + j;
  if (z->op != AIR_ZEXT || z->a != i || z->aux != 4 ||
      air_int_width(z->type) != 64 || air_int_width(f->v[i].type) != 64 ||
      x64_has_seg_move_at(f, a, j)) return 0;
  /* The selected SSA object can also feed an edge or another view. */
  const X64RaBinding *ra = L->holes ? L->holes->residency : NULL;
  if (ra && (!ra->sole_local_read || !ra->sole_local_read(ra->ctx, i, j))) return 0;
  if (z_out) *z_out = j;
  return 1;
}

static inline int x64_is_zero_emit_node(const AirFunction *f,
                                        const AirAllocation *a, unsigned u) {
  if (!a->last[u]) return 1;
  AirOp op = f->v[u].op;
  if (op == AIR_NOP || op == AIR_IMM) return 1;
  int sp = a->spill[u];
  return sp == AIR_FRAME_FOLDED || sp == X64_REMAT ||
         sp == X64_DISP_ADDRESS || sp == X64_SCALED_ADDRESS ||
         sp == X64_INDEX_ADDRESS || sp == X64_STRUCT_ADDRESS;
}

/* Absorb an unaligned, full-width RHS load into the very next lane or FMA op.
 * Its only possible use is that operand. Both the base and register operand(s)
 * are already in registers and no segment move may intervene. SSE2 memory ALU
 * needs alignment, so this is restricted to AVX2 (32B) and AVX-512F (64B). */
static inline int x64_vec_mem_rhs_mode(const AirFunction *f, const AirAllocation *a,
                                       const X64Layout *L, const AirBlock *b, unsigned i);
static inline int x64_vec_mem_rhs(const AirFunction *f, const AirAllocation *a,
                                  const AirBlock *b, unsigned i) {
  return x64_vec_mem_rhs_mode(f, a, NULL, b, i);
}

static inline int x64_fold_load_address(const AirFunction *f, const AirAllocation *a,
                                        const X64Layout *L, unsigned ld, unsigned use_pos,
                                        X64MemOpnd *mo);
static inline int x64_optional_reg(const X64Layout *l,const AirAllocation *a,unsigned ref,unsigned use);

/* True iff op j between a folded load and its consumer cannot write memory,
 * trap, or clobber flags/registers outside its own dst (and rcx for var shift). */
static inline int x64_mem_fold_pure_op(AirOp op) {
  switch (op) {
  case AIR_VGET: case AIR_COPY: case AIR_ZEXT: case AIR_SEXT:
  case AIR_ADD: case AIR_SUB: case AIR_AND: case AIR_OR: case AIR_XOR:
  case AIR_SHL: case AIR_SHR: case AIR_SAR: case AIR_MUL:
  case AIR_NEG: case AIR_BNOT:
  case AIR_FRAME_ADDR: case AIR_DATA_ADDR: case AIR_SHORT_ADDR: case AIR_LADDR:
    return 1;
  default:
    return 0;
  }
}

static inline int x64_val_refs_id(const AirValue *v, unsigned id) {
  switch (v->op) {
  case AIR_NOP: case AIR_IMM: case AIR_ARG: case AIR_VGET:
  case AIR_FRAME_ADDR: case AIR_DATA_ADDR: case AIR_SHORT_ADDR:
  case AIR_LADDR: case AIR_PIN_ADDR: case AIR_PIN_GET:
  case AIR_STACK_SAVE: case AIR_X64_PAUSE: case AIR_RAW_ASM:
    return 0;
  case AIR_COPY: case AIR_ZEXT: case AIR_SEXT: case AIR_ZERO:
  case AIR_NEG: case AIR_BNOT: case AIR_VSET: case AIR_PIN_SET:
  case AIR_LOAD: case AIR_SEG_LOAD: case AIR_V128_LOAD:
  case AIR_I2F: case AIR_U2F: case AIR_F2I: case AIR_F2U:
  case AIR_FCONVERT: case AIR_FSQRT: case AIR_FNEG: case AIR_FABS:
  case AIR_STRLEN: case AIR_STACK_ALLOC: case AIR_STACK_RESTORE:
  case AIR_POPCNT:
  case AIR_PREFETCH:
  case AIR_X64_ROR_IMM: case AIR_X64_CTZ: case AIR_X64_TZCNT:
  case AIR_X64_BSR32: case AIR_X64_BSR64: case AIR_X64_BMI:
    return v->a == id;
  case AIR_SELECT: case AIR_MEMCPY_SMALL: case AIR_MEMSET_SMALL:
  case AIR_MEMCMP_SMALL: case AIR_MEMCHR: case AIR_ATOMIC_CAS:
  case AIR_BYTE_XLAT: case AIR_CUSE: case AIR_BLIT_KEY8:
  case AIR_V256_FMADD_RR:
    return v->a == id || v->b == id || v->c == id;
  default:
    return v->a == id || v->b == id;
  }
}

static inline int x64_val_or_plan_refs_id(const AirFunction *f, const X64Layout *L,
                                          unsigned j, unsigned id) {
  const AirValue *u = &f->v[j];
  if (x64_val_refs_id(u, id)) return 1;
  if (u->op == AIR_CALL) {
    const AirCall *c = &f->calls[u->aux];
    if (!c->is_short && u->a == id) return 1;
    if (c->has_vargc_val && c->vargc_val == id) return 1;
    for (unsigned q = 0; q < c->nargs; q++)
      if (f->call_args[c->arg_start + q].val == id) return 1;
  }
  const X64AddrPlan *ap0 = x64_addr_plan_at(L, j, 0);
  if (ap0 && (ap0->base == id || ap0->index == id)) return 1;
  if (u->op == AIR_MEMCPY_SMALL) {
    const X64AddrPlan *ap1 = x64_addr_plan_at(L, j, 1);
    if (ap1 && (ap1->base == id || ap1->index == id)) return 1;
  }
  return 0;
}

/* Check whether scalar integer LOAD/STORE or small MEMCPY_SMALL `u_idx`
 * directly addresses an AIR_DATA_ADDR (with optional displacement from
 * X64AddrPlan, no index) that is rematerialized or has `u_idx` as its sole
 * local use in block `b`. */
static inline int x64_rip_data_is_direct(const AirFunction *f, const AirAllocation *a,
                                         const X64Layout *L, const AirBlock *b,
                                         unsigned u_idx, unsigned *da_out,
                                         int *data_idx_out, int64_t *extra_out) {
  if (u_idx < b->start || u_idx >= b->end) return 0;
  const AirValue *u = &f->v[u_idx];
  unsigned da = UINT32_MAX;
  int32_t disp = 0;
  if (u->op == AIR_MEMCPY_SMALL) {
    if (u->imm != 1 && u->imm != 2 && u->imm != 4 && u->imm != 8) return 0;
    const X64AddrPlan *ap1 = x64_addr_plan_at(L, u_idx, 1);
    if (ap1) {
      if (ap1->is_lea || ap1->index != X64_ADDR_NONE || ap1->base >= f->nv) return 0;
      da = ap1->base;
      disp = ap1->disp;
    } else {
      if (u->b >= f->nv) return 0;
      da = u->b;
    }
    if (u->a == da) return 0;
    const X64AddrPlan *ap0 = x64_addr_plan_at(L, u_idx, 0);
    if (ap0 && (ap0->base == da || ap0->index == da)) return 0;
  } else if (u->op == AIR_LOAD || u->op == AIR_STORE) {
    if ((unsigned)u->aux & 32u) return 0; /* scalar integer only */
    int w = (int)((unsigned)u->aux & 15u);
    if (w != 1 && w != 2 && w != 4 && w != 8) return 0;
    const X64AddrPlan *ap = x64_addr_plan_at(L, u_idx, 0);
    if (ap) {
      if (ap->is_lea || ap->index != X64_ADDR_NONE || ap->base >= f->nv) return 0;
      da = ap->base;
      disp = ap->disp;
    } else {
      if (u->a >= f->nv) return 0;
      da = u->a;
    }
    if (u->op == AIR_STORE && (u->b == da || f->v[u->b].op == AIR_IMM)) return 0;
  } else {
    return 0;
  }
  const AirValue *dv = &f->v[da];
  if (dv->op != AIR_DATA_ADDR) return 0;
  int64_t base_imm = (int64_t)dv->imm;
  if ((disp > 0 && base_imm > INT64_MAX - disp) ||
      (disp < 0 && base_imm < INT64_MIN - disp))
    return 0;
  if (a->spill[da] != X64_REMAT) {
    if (da < b->start || da >= u_idx || a->last[da] != u_idx + 1u) return 0;
    if (air_exit_has_value(b->exit) && b->result == da) return 0;
    if (x64_has_seg_move_at(f, a, u_idx)) return 0;
    const X64RaBinding *ra = (L->holes && L->holes->residency) ? L->holes->residency : NULL;
    if (ra && (!ra->sole_local_read || !ra->sole_local_read(ra->ctx, da, u_idx)))
      return 0;
    for (unsigned j = da + 1u; j < u_idx; j++) {
      if (x64_has_seg_move_at(f, a, j)) return 0;
      if ((a->last[j] || air_has_side_effect(f->v[j].op)) &&
          x64_val_or_plan_refs_id(f, L, j, da))
        return 0;
    }
  }
  if (da_out) *da_out = da;
  if (data_idx_out) *data_idx_out = dv->aux;
  if (extra_out) *extra_out = base_imm + (int64_t)disp;
  return 1;
}

/* Check whether an integer AIR_VGET at `vg` reads directly from an 8-byte
 * stack AirVar home `[rbp + vdisp]`. */
static inline int x64_vget_stack_disp(const AirFunction *f, const AirAllocation *a,
                                      const X64Layout *L, unsigned vg,
                                      int32_t *disp_out) {
  if (L->leaf_noframe || vg >= f->nv || !a->last[vg]) return 0;
  const AirValue *m = &f->v[vg];
  if (m->op != AIR_VGET) return 0;
  if (L->reload_from && L->reload_from[vg]) return 0;
  const X64RaBinding *ra = (L->holes && L->holes->residency) ? L->holes->residency : NULL;
  if (ra && ra->skip && ra->skip[vg]) return 0;
  if (air_is_xmm_type(m->type) || m->type == AIR_SVEC || air_int_width(m->type) != 64u)
    return 0;
  unsigned vid = (unsigned)m->imm;
  if (vid >= f->nvars || air_is_xmm_type(f->vars[vid].type) ||
      f->vars[vid].type == AIR_SVEC || air_int_width(f->vars[vid].type) != 64u)
    return 0;
  int vr = -1, vsp = -1;
  x64_var_home(a, L, vg, vid, &vr, &vsp);
  if (vr >= 0 || vsp < 0) return 0;
  if (disp_out) *disp_out = x64_var_disp(L, vsp);
  return 1;
}

/* Resolve a folded load's address, allowing base/index registers that died at
 * `ld` when the caller proves no intervening instruction or exit transfer
 * overwrites them before `use_pos`. */
static inline int x64_fold_load_address_ex2(const AirFunction *f, const AirAllocation *a,
                                            const X64Layout *L, const AirBlock *b,
                                            unsigned ld, unsigned use_pos, int allow_rip,
                                            X64MemOpnd *mo, int *died_out) {
  const AirValue *m = &f->v[ld];
  if (m->op == AIR_VGET) {
    int32_t vdisp = 0;
    if (!x64_vget_stack_disp(f, a, L, ld, &vdisp)) return 0;
    mo->load_id = ld;
    mo->base_reg = 5; /* rbp */
    mo->index_reg = -1;
    mo->scale = 0;
    mo->disp = vdisp;
    mo->is_rip = 0;
    mo->rip_data_idx = 0;
    mo->rip_extra = 0;
    if (died_out) *died_out = 0;
    return 1;
  }
  if (allow_rip && b) {
    int rdata = 0;
    int64_t rextra = 0;
    if (x64_rip_data_is_direct(f, a, L, b, ld, NULL, &rdata, &rextra)) {
      mo->load_id = ld;
      mo->base_reg = 16;
      mo->index_reg = -1;
      mo->scale = 0;
      mo->disp = 0;
      mo->is_rip = 1;
      mo->rip_data_idx = rdata;
      mo->rip_extra = rextra;
      if (died_out) *died_out = 0;
      return 1;
    }
  }
  unsigned base_reg = 0;
  int index_reg = -1;
  unsigned scale = 0;
  int32_t disp = 0;
  int died = 0;
  const X64AddrPlan *ap = x64_addr_plan_at(L, ld, 0);
  if (ap && !ap->is_lea) {
    if (ap->base == X64_ADDR_FRAME_BASE) {
      int64_t fd = (int64_t)L->frame_base_disp + (int64_t)ap->disp;
      if (fd < INT32_MIN || fd > INT32_MAX) return 0;
      base_reg = 5;
      disp = (int32_t)fd;
    } else if (ap->base < f->nv) {
      int r0 = x64_optional_reg(L, a, ap->base, ld);
      if (r0 < 0) return 0;
      int r0e = x64_optional_reg(L, a, ap->base, use_pos);
      if (r0e >= 0 && r0e != r0) return 0;
      if (r0e < 0) died = 1;
      base_reg = (unsigned)r0;
      disp = ap->disp;
    } else {
      return 0;
    }
    if (ap->index != X64_ADDR_NONE) {
      if (ap->index >= f->nv) return 0;
      int r1 = x64_optional_reg(L, a, ap->index, ld);
      if (r1 < 0 || r1 == 4) return 0;
      int r1e = x64_optional_reg(L, a, ap->index, use_pos);
      if (r1e >= 0 && r1e != r1) return 0;
      if (r1e < 0) died = 1;
      index_reg = r1;
      scale = ap->scale;
    }
  } else if (m->a < f->nv && a->spill[m->a] == AIR_FRAME_FOLDED &&
             f->v[m->a].op == AIR_FRAME_ADDR) {
    int64_t fd = (int64_t)L->frame_base_disp + (int64_t)f->v[m->a].imm;
    if (fd < INT32_MIN || fd > INT32_MAX) return 0;
    base_reg = 5;
    disp = (int32_t)fd;
  } else if (a->spill[m->a] == X64_DISP_ADDRESS) {
    unsigned base_id = 0;
    if (!x64_displaced_address(f, m->a, &base_id, &disp)) return 0;
    int r0 = x64_optional_reg(L, a, base_id, ld);
    if (r0 < 0) return 0;
    int r0e = x64_optional_reg(L, a, base_id, use_pos);
    if (r0e >= 0 && r0e != r0) return 0;
    if (r0e < 0) died = 1;
    base_reg = (unsigned)r0;
  } else {
    int r0 = x64_optional_reg(L, a, m->a, ld);
    if (r0 < 0) return 0;
    int r0e = x64_optional_reg(L, a, m->a, use_pos);
    if (r0e >= 0 && r0e != r0) return 0;
    if (r0e < 0) died = 1;
    base_reg = (unsigned)r0;
    disp = 0;
  }
  if (base_reg == L->tmp0 || base_reg == L->tmp1 || base_reg == L->tmp2) return 0;
  if (index_reg >= 0 && ((unsigned)index_reg == L->tmp0 ||
      (unsigned)index_reg == L->tmp1 || (unsigned)index_reg == L->tmp2))
    return 0;
  mo->load_id = ld;
  mo->base_reg = base_reg;
  mo->index_reg = index_reg;
  mo->scale = scale;
  mo->disp = disp;
  mo->is_rip = 0;
  mo->rip_data_idx = 0;
  mo->rip_extra = 0;
  if (died_out) *died_out = died;
  return 1;
}

static inline int x64_fold_load_address_ex(const AirFunction *f, const AirAllocation *a,
                                           const X64Layout *L, unsigned ld, unsigned use_pos,
                                           X64MemOpnd *mo, int *died_out) {
  return x64_fold_load_address_ex2(f, a, L, NULL, ld, use_pos, 0, mo, died_out);
}

/* Verify that `ld` (plus optional single-use wrap `ext_id`) has `stop_pos`
 * (emitted at `use_pos`) as its sole use, and every intervening instruction in
 * `(ld, stop_pos)` is pure, non-faulting, and preserves mo's address registers. */
static inline int x64_mem_fold_verify_span(const AirFunction *f,
                                           const AirAllocation *a,
                                           const X64Layout *L,
                                           const AirBlock *b, unsigned blk_idx,
                                           unsigned ld, unsigned ext_id,
                                           unsigned stop_pos, unsigned use_pos,
                                           const X64MemOpnd *mo, int addr_died) {
  if (ld < b->start || ld >= stop_pos || stop_pos > use_pos ||
      use_pos > b->end || use_pos - ld > 12u)
    return 0;
  const X64RaBinding *ra = (L->holes && L->holes->residency) ? L->holes->residency : NULL;
  if (ra) {
    if (!ra->sole_local_read) return 0;
    if (ext_id != UINT32_MAX) {
      if (!ra->sole_local_read(ra->ctx, ld, ext_id) ||
          !ra->sole_local_read(ra->ctx, ext_id, use_pos))
        return 0;
    } else {
      if (!ra->sole_local_read(ra->ctx, ld, use_pos)) return 0;
    }
  }
  if (ext_id != UINT32_MAX) {
    if (ext_id <= ld || ext_id >= stop_pos) return 0;
    if (a->last[ld] != ext_id + 1u) return 0;
    if (a->last[ext_id] != stop_pos + 1u &&
        !(use_pos == b->end && a->last[ext_id] == b->end + 1u))
      return 0;
  } else {
    if (a->last[ld] != stop_pos + 1u &&
        !(use_pos == b->end && a->last[ld] == b->end + 1u))
      return 0;
  }
  if (use_pos < b->end && air_exit_has_value(b->exit) &&
      (b->result == ld || b->result == ext_id))
    return 0;
  if (x64_has_seg_move_at(f, a, stop_pos)) return 0;
  if (use_pos == b->end) {
    if (x64_has_seg_move_at(f, a, b->end)) return 0;
    if (addr_died) {
      if (ra && ra->index && ra->index[blk_idx]) return 0;
    }
  }
  for (unsigned j = ld + 1u; j < use_pos; j++) {
    if (x64_has_seg_move_at(f, a, j)) return 0;
    if (j == ext_id) continue;
    if (stop_pos < use_pos && j == stop_pos) continue;
    const AirValue *u = &f->v[j];
    if (a->last[j] || air_has_side_effect(u->op)) {
      if (x64_val_or_plan_refs_id(f, L, j, ld)) return 0;
      if (ext_id != UINT32_MAX && j > ext_id && x64_val_or_plan_refs_id(f, L, j, ext_id)) return 0;
      if (stop_pos < use_pos && j > stop_pos && x64_val_or_plan_refs_id(f, L, j, stop_pos)) return 0;
    }
    if (u->op == AIR_STORE || u->op == AIR_V128_STORE || u->op == AIR_CALL ||
        u->op == AIR_RAW_ASM || u->op == AIR_MEMCPY_SMALL || u->op == AIR_MEMSET_SMALL ||
        u->op == AIR_ATOMIC_RMW || u->op == AIR_ATOMIC_CAS || u->op == AIR_X64_V128_MOVNTDQ)
      return 0;
    if (f->v[ld].op == AIR_VGET && u->op == AIR_VSET && u->imm == f->v[ld].imm)
      return 0;
    if ((ra && ra->skip[j]) || x64_is_zero_emit_node(f, a, j)) continue;
    if (!x64_mem_fold_pure_op(u->op)) return 0;
    if (a->reg[j] == (int)mo->base_reg ||
        (mo->index_reg >= 0 && a->reg[j] == mo->index_reg))
      return 0;
    if (ra && ra->loc_at) {
      int rj = -1, spj = -1;
      if (ra->loc_at(ra->ctx, j, j, 1, &rj, &spj) > 0 &&
          (rj == (int)mo->base_reg || (mo->index_reg >= 0 && rj == mo->index_reg)))
        return 0;
    }
    if ((u->op == AIR_SHL || u->op == AIR_SHR || u->op == AIR_SAR) &&
        f->v[u->b].op != AIR_IMM &&
        (mo->base_reg == 1u || mo->index_reg == 1))
      return 0;
  }
  return 1;
}

/* Peel at most one single-use ZEXT/SEXT/COPY around an integer AIR_LOAD (or
 * stack-home 64-bit AIR_VGET), returning effective byte width (<= load width)
 * and signedness. */
static inline int x64_peel_mem_load(const AirFunction *f, const AirAllocation *a,
                                    const X64Layout *L, const AirBlock *b, unsigned opnd,
                                    unsigned *ld_out, unsigned *ext_out,
                                    int *width_out, int *signed_out) {
  if (opnd < b->start || opnd >= b->end) return 0;
  unsigned ext_id = UINT32_MAX;
  unsigned ld = opnd;
  const AirValue *ov = &f->v[opnd];
  if (ov->op == AIR_ZEXT || ov->op == AIR_SEXT || ov->op == AIR_COPY) {
    if (ov->a < b->start || ov->a >= opnd) return 0;
    ext_id = opnd;
    ld = ov->a;
  }
  const AirValue *m = &f->v[ld];
  unsigned lw = 0;
  int is_s = 0;
  if (m->op == AIR_LOAD) {
    if (!a->last[ld]) return 0;
    unsigned mw = air_int_width(m->type);
    if (mw != 64 && mw != 32) return 0;
    if (air_mem_is_volatile(m) || air_mem_has_unknown_mode(m) || ((unsigned)m->aux & 32u))
      return 0;
    lw = (unsigned)m->aux & 15u;
    if (lw != 1 && lw != 2 && lw != 4 && lw != 8) return 0;
    is_s = ((unsigned)m->aux & 16u) != 0;
  } else if (m->op == AIR_VGET && x64_vget_stack_disp(f, a, L, ld, NULL)) {
    unsigned mw = air_int_width(m->type);
    if (mw != 32 && mw != 64) return 0;
    lw = mw / 8u;
    is_s = air_int_signed(m->type);
  } else {
    return 0;
  }
  if (ext_id != UINT32_MAX) {
    if (ov->op == AIR_ZEXT) {
      unsigned ew = (unsigned)ov->aux;
      if (ew != 1 && ew != 2 && ew != 4) return 0;
      if (ew <= lw) { lw = ew; is_s = 0; }
      else if (is_s) return 0; /* ZEXT of wider signed load changes upper bits */
    } else if (ov->op == AIR_SEXT) {
      unsigned ew = (unsigned)ov->aux;
      if (ew != 1 && ew != 2 && ew != 4) return 0;
      if (ew <= lw) { lw = ew; is_s = 1; }
      /* SEXT wider than unsigned load keeps non-negative value; wider than signed keeps signed. */
    }
  }
  *ld_out = ld;
  *ext_out = ext_id;
  *width_out = (int)lw;
  *signed_out = is_s;
  return 1;
}

/* Try folding a single-use integer AIR_LOAD (optionally wrapped in ZEXT/SEXT/COPY)
 * into an x86-64 memory-operand CMP (reg or imm, widths 1/2/4/8) or ALU op
 * (ADD/SUB/AND/OR/XOR, 64-bit). Preserves exact fault point, memory order,
 * load width (never widens), and flags. */
static inline int x64_try_fold_mem_alu_ex(const AirFunction *f,
                                          const AirAllocation *a,
                                          const X64Layout *L, const AirBlock *b,
                                          unsigned blk_idx, unsigned i, int fused_cmp,
                                          const uint8_t *var_zext,
                                          const uint8_t *var_sext,
                                          X64MemOpnd *mo) {
  if (!(f->x64_opt_flags & (AIR_X64_OPT_GLOBAL_REGALLOC | AIR_X64_OPT_REMAT)))
    return 0;
  if (i <= b->start || i >= b->end || !a->last[i]) return 0;
  const AirValue *v = &f->v[i];
  if ((v->op == AIR_ADD || v->op == AIR_SUB) && x64_addr_plan_at(L, i, 0))
    return 0;
  if (v->op != AIR_ICMP && v->op != AIR_ADD && v->op != AIR_SUB &&
      v->op != AIR_AND && v->op != AIR_OR && v->op != AIR_XOR)
    return 0;
  if (v->a == v->b) return 0;

  unsigned use_pos = ((int)i == fused_cmp) ? b->end : i;
  unsigned cand_opnd[2], other_opnd[2];
  int cand_mem_lhs[2], ncand = 0;
  if (v->op == AIR_SUB) {
    cand_opnd[0] = v->b; other_opnd[0] = v->a; cand_mem_lhs[0] = 0; ncand = 1;
  } else if (v->op == AIR_ICMP) {
    /* Prefer folding the closer operand first (typically v->b or v->a). */
    if (v->b > v->a) {
      cand_opnd[0] = v->b; other_opnd[0] = v->a; cand_mem_lhs[0] = 0;
      cand_opnd[1] = v->a; other_opnd[1] = v->b; cand_mem_lhs[1] = 1;
    } else {
      cand_opnd[0] = v->a; other_opnd[0] = v->b; cand_mem_lhs[0] = 1;
      cand_opnd[1] = v->b; other_opnd[1] = v->a; cand_mem_lhs[1] = 0;
    }
    ncand = 2;
  } else {
    if (v->b > v->a) {
      cand_opnd[0] = v->b; other_opnd[0] = v->a; cand_mem_lhs[0] = 0;
      cand_opnd[1] = v->a; other_opnd[1] = v->b; cand_mem_lhs[1] = 0;
    } else {
      cand_opnd[0] = v->a; other_opnd[0] = v->b; cand_mem_lhs[0] = 0;
      cand_opnd[1] = v->b; other_opnd[1] = v->a; cand_mem_lhs[1] = 0;
    }
    ncand = 2;
  }

  for (int ci = 0; ci < ncand; ci++) {
    unsigned ld = 0, ext_id = UINT32_MAX;
    int lw = 0, is_s = 0;
    if (!x64_peel_mem_load(f, a, L, b, cand_opnd[ci], &ld, &ext_id, &lw, &is_s))
      continue;
    const AirValue *m = &f->v[ld];
    if (m->op == AIR_LOAD && x64_promoted_frame_reg(f, L, m->a) >= 0) continue;
    if (a->spill[ld] == AIR_FRAME_FOLDED || a->spill[ld] == X64_REMAT ||
        a->spill[ld] == X64_MASK_BYTE_FRAME)
      continue;
    if (v->op != AIR_ICMP) {
      unsigned vw = air_int_width(v->type);
      if ((vw != 32 && vw != 64) || ext_id != UINT32_MAX ||
          (unsigned)lw * 8u != vw || air_int_width(m->type) != vw)
        continue;
    }
    unsigned other = other_opnd[ci];
    if (other >= f->nv) continue;
    const AirValue *ov = &f->v[other];
    int is_imm = (ov->op == AIR_IMM);
    if (is_imm) {
      if (v->op != AIR_ICMP || ov->symbol_kind != AIR_SYMBOL_NONE) continue;
    } else {
      unsigned ow = air_int_width(ov->type);
      if (v->op != AIR_ICMP) {
        if (ow != air_int_width(v->type)) continue;
      } else if (ow != 64 && ow != 32) {
        continue;
      }
    }

    int mem_lhs = cand_mem_lhs[ci];
    unsigned cc_ov = 0;
    uint64_t imm_val = 0;
    if (v->op == AIR_ICMP) {
      unsigned cw = air_int_width(f->v[v->a].type);
      if ((cw != 32 && cw != 64) || air_int_width(f->v[v->b].type) != cw)
        continue;
      if ((unsigned)lw * 8u > cw) continue;
      AirCc cc = (AirCc)v->aux;
      if (is_imm) {
        imm_val = ov->imm;
        if (!mem_lhs) {
          cc = x64_swap_air_cc(cc);
          mem_lhs = 1;
        }
        int cc_s = (cc == AIR_CC_SLT || cc == AIR_CC_SLE || cc == AIR_CC_SGT || cc == AIR_CC_SGE);
        int cc_u = (cc == AIR_CC_ULT || cc == AIR_CC_ULE || cc == AIR_CC_UGT || cc == AIR_CC_UGE);
        if ((unsigned)lw * 8u == cw) {
          if (lw == 8 && ((int64_t)imm_val < INT32_MIN || (int64_t)imm_val > INT32_MAX))
            continue;
        } else if (!is_s) {
          uint64_t u_imm = (cw == 32) ? (imm_val & UINT32_MAX) : imm_val;
          uint64_t umax = (UINT64_C(1) << ((unsigned)lw * 8u)) - 1u;
          if (u_imm > umax) continue;
          if (cc_s) cc = x64_signed_to_unsigned_cc(cc);
        } else {
          int64_t s_imm = (cw == 32) ? (int64_t)(int32_t)(uint32_t)imm_val : (int64_t)imm_val;
          int64_t smin = -(INT64_C(1) << ((unsigned)lw * 8u - 1u));
          int64_t smax = (INT64_C(1) << ((unsigned)lw * 8u - 1u)) - 1;
          if (cc_u || s_imm < smin || s_imm > smax) continue;
        }
        if (cc != (AirCc)v->aux) cc_ov = (unsigned)cc + 1u;
      } else if ((unsigned)lw * 8u < cw) {
        int cc_s = (cc == AIR_CC_SLT || cc == AIR_CC_SLE || cc == AIR_CC_SGT || cc == AIR_CC_SGE);
        int cc_u = (cc == AIR_CC_ULT || cc == AIR_CC_ULE || cc == AIR_CC_UGT || cc == AIR_CC_UGE);
        if (is_s) {
          if (cc_u || !x64_val_already_sext_var(f, var_sext, other, lw)) continue;
        } else {
          if (!x64_val_already_zext_var(f, var_zext, other, lw)) continue;
          if (cc_s) cc = x64_signed_to_unsigned_cc(cc);
        }
        if (cc != (AirCc)v->aux) cc_ov = (unsigned)cc + 1u;
      }
    }

    X64MemOpnd cand = {0};
    int addr_died = 0;
    if (!x64_fold_load_address_ex2(f, a, L, b, ld, use_pos, !is_imm, &cand, &addr_died))
      continue;
    if (!cand.is_rip && L->tmp2_used && cand.index_reg >= 0 && use_pos < f->nv &&
        a->reg[use_pos] == cand.index_reg)
      continue;
    if (!x64_mem_fold_verify_span(f, a, L, b, blk_idx, ld, ext_id, i, use_pos,
                                  &cand, addr_died))
      continue;
    cand.ext_id = ext_id;
    cand.other_id = is_imm ? UINT32_MAX : other;
    cand.wide = (lw == 8);
    cand.width = lw;
    cand.mem_lhs = mem_lhs;
    cand.is_imm = is_imm;
    cand.imm = imm_val;
    cand.cc_override = cc_ov;
    *mo = cand;
    return 1;
  }
  return 0;
}

typedef struct {
  unsigned ld_id;
  unsigned op_id;
  unsigned st_id;
  unsigned base_reg;
  int index_reg;
  unsigned scale;
  int32_t disp;
  int width;
  int32_t imm;
  uint8_t alu_op; /* x86 0x81/0x83 /ext: 0=add, 1=or, 4=and, 6=xor */
  int sets_zf;
} X64MemRmw;

/* Return 1 if SSA operands `a1` and `a2` are provably identical at `id2`
 * (either identical SSA value IDs, or two AIR_VGETs of the same AirVar with
 * no intervening write/call/asm in block `b`). */
static inline int x64_same_ssa_val(const AirFunction *f, const AirBlock *b,
                                   unsigned a1, unsigned a2, unsigned id2) {
  if (a1 == a2) return 1;
  if (a1 >= f->nv || a2 >= f->nv) return 0;
  const AirValue *v1 = &f->v[a1], *v2 = &f->v[a2];
  if (v1->op == AIR_VGET && v2->op == AIR_VGET && v1->imm == v2->imm) {
    unsigned lo = a1 < a2 ? a1 : a2;
    unsigned hi = id2;
    if (lo < b->start || hi > b->end || lo >= hi) return 0;
    for (unsigned j = lo + 1u; j < hi; j++) {
      const AirValue *u = &f->v[j];
      if ((u->op == AIR_VSET && u->imm == v1->imm) ||
          u->op == AIR_CALL || u->op == AIR_RAW_ASM)
        return 0;
    }
    return 1;
  }
  return 0;
}

/* Verify two memory instructions in block b target the exact same SSA address. */
static inline int x64_same_mem_addr_ssa(const AirFunction *f, const X64Layout *L,
                                        const AirBlock *b,
                                        unsigned id1, unsigned id2) {
  const X64AddrPlan *ap1 = x64_addr_plan_at(L, id1, 0);
  const X64AddrPlan *ap2 = x64_addr_plan_at(L, id2, 0);
  if (ap1 && !ap1->is_lea && ap2 && !ap2->is_lea) {
    if (ap1->scale != ap2->scale || ap1->disp != ap2->disp) return 0;
    if (ap1->base != ap2->base && !x64_same_ssa_val(f, b, ap1->base, ap2->base, id2))
      return 0;
    if (ap1->index != ap2->index && !x64_same_ssa_val(f, b, ap1->index, ap2->index, id2))
      return 0;
    return 1;
  }
  if ((ap1 && !ap1->is_lea) || (ap2 && !ap2->is_lea)) return 0;
  const AirValue *v1 = &f->v[id1], *v2 = &f->v[id2];
  if (x64_same_ssa_val(f, b, v1->a, v2->a, id2)) return 1;
  if (v1->a < f->nv && v2->a < f->nv &&
      f->v[v1->a].op == AIR_FRAME_ADDR && f->v[v2->a].op == AIR_FRAME_ADDR &&
      f->v[v1->a].imm == f->v[v2->a].imm)
    return 1;
  return 0;
}

/* Try folding `ld = LOAD [addr]; op = ADD/SUB(ld, imm); st = STORE [addr], op`
 * into a single x86-64 memory RMW (`inc`/`dec`/`add`/`sub [mem]`).
 * Strictly preserves aliasing (only pure non-mem/non-call ops in (ld, st)),
 * single-use invariants, and optional ZF-only flag reuse at block exit. */
static inline int x64_try_fold_mem_rmw(const AirFunction *f, const AirAllocation *a,
                                       const X64Layout *L, const AirBlock *b,
                                       unsigned blk_idx, unsigned ld_id, unsigned op_id,
                                       int fused_cmp, int flags_copy, unsigned fp_branch_cc,
                                       X64MemRmw *out) {
  if (!(f->x64_opt_flags & (AIR_X64_OPT_GLOBAL_REGALLOC | AIR_X64_OPT_REMAT)))
    return 0;
  if (ld_id < b->start || op_id <= ld_id || op_id >= b->end) return 0;
  const AirValue *ld = &f->v[ld_id];
  const AirValue *op = &f->v[op_id];
  if (ld->op != AIR_LOAD || air_mem_is_volatile(ld) || air_mem_has_unknown_mode(ld) ||
      ((unsigned)ld->aux & 32u))
    return 0;
  int width = (int)((unsigned)ld->aux & 15u);
  if (width != 4 && width != 8) return 0;
  if (x64_promoted_frame_reg(f, L, ld->a) >= 0) return 0;
  if (a->spill[ld_id] == AIR_FRAME_FOLDED || a->spill[ld_id] == X64_REMAT ||
      a->spill[ld_id] == X64_MASK_BYTE_FRAME)
    return 0;
  if (op->op != AIR_ADD && op->op != AIR_SUB &&
      op->op != AIR_AND && op->op != AIR_OR && op->op != AIR_XOR) return 0;
  if (x64_addr_plan_at(L, op_id, 0)) return 0;
  unsigned opw = air_int_width(op->type);
  if (opw != 32 && opw != 64) return 0;
  if (width == 8 && opw != 64) return 0;

  unsigned imm_id = UINT32_MAX;
  int is_sub = (op->op == AIR_SUB);
  if (op->a == ld_id && op->b < f->nv && f->v[op->b].op == AIR_IMM &&
      f->v[op->b].symbol_kind == AIR_SYMBOL_NONE) {
    imm_id = op->b;
  } else if (!is_sub && op->b == ld_id && op->a < f->nv && f->v[op->a].op == AIR_IMM &&
             f->v[op->a].symbol_kind == AIR_SYMBOL_NONE) {
    imm_id = op->a;
  } else {
    return 0;
  }
  int64_t raw_imm = (width == 4) ? (int64_t)(int32_t)(uint32_t)f->v[imm_id].imm
                                 : (int64_t)f->v[imm_id].imm;
  uint8_t alu_op = 0;
  int64_t eff_imm = raw_imm;
  if (op->op == AIR_ADD || op->op == AIR_SUB) {
    if (is_sub && raw_imm == INT64_MIN) return 0;
    eff_imm = is_sub ? -raw_imm : raw_imm;
    /* A dword store observes the low 32 bits. In particular subtracting
     * INT32_MIN is the same modulo-32 update as adding INT32_MIN. The qword
     * form must still fit a signed 32-bit immediate without truncation. */
    if (width == 4) eff_imm = (int64_t)(int32_t)(uint32_t)eff_imm;
    if (eff_imm == 0 || eff_imm < INT32_MIN || eff_imm > INT32_MAX) return 0;
    alu_op = 0; /* add (or inc/dec for +-1) */
  } else {
    if (eff_imm < INT32_MIN || eff_imm > INT32_MAX) return 0;
    alu_op = (op->op == AIR_OR) ? 1u : (op->op == AIR_AND) ? 4u : 6u;
  }

  /* Locate the matching AIR_STORE within a small pure window after op_id. */
  const X64RaBinding *ra = (L->holes && L->holes->residency) ? L->holes->residency : NULL;
  unsigned st_id = UINT32_MAX;
  unsigned scan_lim = op_id + 10u;
  if (scan_lim > b->end) scan_lim = b->end;
  for (unsigned j = op_id + 1u; j < scan_lim; j++) {
    const AirValue *u = &f->v[j];
    if (u->op == AIR_STORE && u->b == op_id) { st_id = j; break; }
    if ((ra && ra->skip[j]) || x64_is_zero_emit_node(f, a, j)) continue;
    if (!x64_mem_fold_pure_op(u->op)) return 0;
  }
  if (st_id == UINT32_MAX || st_id - ld_id > 16u) return 0;
  const AirValue *st = &f->v[st_id];
  if (air_mem_is_volatile(st) || air_mem_has_unknown_mode(st) ||
      ((unsigned)st->aux & 32u) || ((int)((unsigned)st->aux & 15u)) != width)
    return 0;
  if (x64_promoted_frame_reg(f, L, st->a) >= 0) return 0;
  if (!x64_same_mem_addr_ssa(f, L, b, ld_id, st_id)) return 0;

  X64MemOpnd mo_ld = {0}, mo_st = {0};
  int died = 0, st_died = 0;
  if (!x64_fold_load_address_ex(f, a, L, ld_id, st_id, &mo_ld, &died)) return 0;
  if (!x64_fold_load_address_ex(f, a, L, st_id, st_id, &mo_st, &st_died)) return 0;
  if (mo_ld.base_reg != mo_st.base_reg || mo_ld.index_reg != mo_st.index_reg ||
      mo_ld.scale != mo_st.scale || mo_ld.disp != mo_st.disp)
    return 0;

  /* Verify ld_id is solely used by op_id and (ld_id, op_id) is pure & preserves addr regs. */
  if (!x64_mem_fold_verify_span(f, a, L, b, blk_idx, ld_id, UINT32_MAX,
                                op_id, op_id, &mo_ld, 0))
    return 0;
  if (x64_has_seg_move_at(f, a, st_id)) return 0;

  /* Verify (op_id, st_id) is pure, preserves addr regs, and never uses ld_id or op_id. */
  for (unsigned j = op_id + 1u; j < st_id; j++) {
    if (x64_has_seg_move_at(f, a, j)) return 0;
    const AirValue *u = &f->v[j];
    if ((a->last[j] || air_has_side_effect(u->op)) &&
        (x64_val_or_plan_refs_id(f, L, j, ld_id) || x64_val_or_plan_refs_id(f, L, j, op_id)))
      return 0;
    if ((ra && ra->skip[j]) || x64_is_zero_emit_node(f, a, j)) continue;
    if (!x64_mem_fold_pure_op(u->op)) return 0;
    if (a->reg[j] == (int)mo_ld.base_reg ||
        (mo_ld.index_reg >= 0 && a->reg[j] == mo_ld.index_reg))
      return 0;
    if (ra && ra->loc_at) {
      int rj = -1, spj = -1;
      if (ra->loc_at(ra->ctx, j, j, 1, &rj, &spj) > 0 &&
          (rj == (int)mo_ld.base_reg || (mo_ld.index_reg >= 0 && rj == mo_ld.index_reg)))
        return 0;
    }
    if ((u->op == AIR_SHL || u->op == AIR_SHR || u->op == AIR_SAR) &&
        f->v[u->b].op != AIR_IMM &&
        (mo_ld.base_reg == 1u || mo_ld.index_reg == 1))
      return 0;
  }

  /* Check op_id uses: either dead after st_id, or used solely by st_id + terminal ZF JNZ. */
  int sets_zf = 0;
  if (a->last[op_id] == st_id + 1u &&
      !(air_exit_has_value(b->exit) && b->result == op_id)) {
    if (ra && (!ra->sole_local_read || !ra->sole_local_read(ra->ctx, op_id, st_id)))
      return 0;
  } else if (b->exit == AIR_JNZ && flags_copy < 0 && !fp_branch_cc &&
             a->spill[b->result] != AIR_MASKED_BRANCH_FUSED &&
             opw == (unsigned)width * 8u &&
             x64_edge_preserves_flags(L, blk_idx) &&
             !x64_has_seg_move_at(f, a, b->end)) {
    unsigned zuse = UINT32_MAX;
    if (fused_cmp < 0 && b->result == op_id) {
      zuse = b->end;
    } else if (fused_cmp >= 0 && (unsigned)fused_cmp > st_id) {
      const AirValue *cv = &f->v[b->result];
      if ((cv->op == AIR_ZERO && cv->a == op_id) ||
          x64_cmp_matches_flags(f, cv, (int)op_id, NULL))
        zuse = (unsigned)fused_cmp;
    }
    if (zuse == UINT32_MAX) return 0;
    unsigned zuse2 = (fused_cmp >= 0) ? b->end : zuse;
    if (a->last[op_id] != zuse + 1u && a->last[op_id] != zuse2 + 1u)
      return 0;
    if (ra && (!ra->two_local_reads ||
               (!ra->two_local_reads(ra->ctx, op_id, st_id, zuse) &&
                !ra->two_local_reads(ra->ctx, op_id, st_id, zuse2))))
      return 0;
    /* Nothing after st_id before JNZ may emit instructions that clobber ZF or read op_id. */
    for (unsigned j = st_id + 1u; j < b->end; j++) {
      if ((int)j == fused_cmp) continue;
      if (x64_has_seg_move_at(f, a, j)) return 0;
      const AirValue *u = &f->v[j];
      if ((ra && ra->skip[j]) || x64_is_zero_emit_node(f, a, j)) continue;
      return 0;
    }
    sets_zf = 1;
  } else {
    return 0;
  }

  *out = (X64MemRmw){
    .ld_id = ld_id, .op_id = op_id, .st_id = st_id,
    .base_reg = mo_ld.base_reg, .index_reg = mo_ld.index_reg,
    .scale = mo_ld.scale, .disp = mo_ld.disp,
    .width = width, .imm = (int32_t)eff_imm, .alu_op = alu_op, .sets_zf = sets_zf,
  };
  return 1;
}

/* Check if AIR_X64_ABS_ADDR32(AIR_SYMBOL_X64_TLS_TPOFF) can fold directly into
 * its sole same-block AIR_X64_SEG_LOAD / AIR_X64_SEG_STORE (%fs:sym@TPOFF). */
static inline unsigned x64_tpoff_seg_fold_target(const AirFunction *f,
                                                 const AirAllocation *a,
                                                 const X64Layout *L,
                                                 const AirBlock *b, unsigned i) {
  const AirValue *v = &f->v[i];
  if (v->op != AIR_X64_ABS_ADDR32 || v->symbol_kind != AIR_SYMBOL_X64_TLS_TPOFF)
    return UINT32_MAX;
  if (a->last[i] <= i + 1u || a->last[i] > b->end) return UINT32_MAX;
  unsigned u_idx = a->last[i] - 1u;
  const AirValue *u = &f->v[u_idx];
  if ((u->op != AIR_X64_SEG_LOAD && u->op != AIR_X64_SEG_STORE) ||
      u->imm != 0 || u->a != i || (u->op == AIR_X64_SEG_STORE && u->b == i))
    return UINT32_MAX;
  if (air_exit_has_value(b->exit) && b->result == i) return UINT32_MAX;
  if (x64_has_seg_move_at(f, a, u_idx)) return UINT32_MAX;
  const X64RaBinding *ra = (L->holes && L->holes->residency) ? L->holes->residency : NULL;
  if (ra && (!ra->sole_local_read || !ra->sole_local_read(ra->ctx, i, u_idx)))
    return UINT32_MAX;
  for (unsigned j = i + 1u; j < u_idx; j++) {
    if (x64_has_seg_move_at(f, a, j)) return UINT32_MAX;
    if (a->last[j] && x64_val_refs_id(&f->v[j], i)) return UINT32_MAX;
  }
  return u_idx;
}

/* Fold single-use 8-byte AIR_LOAD feeding AIR_JMPI directly into `jmp *[mem]`
 * (or `jmp *[rip+disp32]`). */
static inline int x64_try_fold_mem_jmpi(const AirFunction *f,
                                        const AirAllocation *a,
                                        const X64Layout *L, const AirBlock *b,
                                        unsigned blk_idx, X64MemOpnd *mo) {
  if (b->exit != AIR_JMPI) return 0;
  unsigned ld = b->result;
  if (ld < b->start || ld >= b->end) return 0;
  const AirValue *m = &f->v[ld];
  if (m->op != AIR_LOAD || !a->last[ld] || air_int_width(m->type) != 64u) return 0;
  if (air_mem_is_volatile(m) || air_mem_has_unknown_mode(m) || ((unsigned)m->aux & 32u))
    return 0;
  if (((unsigned)m->aux & 15u) != 8u) return 0;
  if (x64_promoted_frame_reg(f, L, m->a) >= 0) return 0;
  if (a->spill[ld] == AIR_FRAME_FOLDED || a->spill[ld] == X64_REMAT ||
      a->spill[ld] == X64_MASK_BYTE_FRAME)
    return 0;
  X64MemOpnd cand = {0};
  int addr_died = 0;
  if (!x64_fold_load_address_ex2(f, a, L, b, ld, b->end, 1, &cand, &addr_died))
    return 0;
  if (!x64_mem_fold_verify_span(f, a, L, b, blk_idx, ld, UINT32_MAX, b->end,
                                b->end, &cand, addr_died))
    return 0;
  cand.ext_id = UINT32_MAX;
  cand.other_id = UINT32_MAX;
  cand.wide = 1;
  cand.width = 8;
  *mo = cand;
  return 1;
}

/* Fold single-use AIR_LOAD feeding AIR_ZERO(load) or direct AIR_JNZ(load)
 * into `cmp [mem], 0`. */
static inline int x64_try_fold_mem_zero(const AirFunction *f,
                                        const AirAllocation *a,
                                        const X64Layout *L, const AirBlock *b,
                                        unsigned blk_idx, unsigned opnd,
                                        unsigned stop_pos, X64MemOpnd *mo) {
  if (!(f->x64_opt_flags & (AIR_X64_OPT_GLOBAL_REGALLOC | AIR_X64_OPT_REMAT)))
    return 0;
  unsigned ld = 0, ext_id = UINT32_MAX;
  int lw = 0, is_s = 0;
  if (!x64_peel_mem_load(f, a, L, b, opnd, &ld, &ext_id, &lw, &is_s)) return 0;
  (void)is_s;
  const AirValue *m = &f->v[ld];
  if (m->op == AIR_LOAD && x64_promoted_frame_reg(f, L, m->a) >= 0) return 0;
  if (a->spill[ld] == AIR_FRAME_FOLDED || a->spill[ld] == X64_REMAT ||
      a->spill[ld] == X64_MASK_BYTE_FRAME)
    return 0;
  X64MemOpnd cand = {0};
  int addr_died = 0;
  if (!x64_fold_load_address_ex(f, a, L, ld, b->end, &cand, &addr_died))
    return 0;
  if (!x64_mem_fold_verify_span(f, a, L, b, blk_idx, ld, ext_id, stop_pos,
                                b->end, &cand, addr_died))
    return 0;
  cand.ext_id = ext_id;
  cand.other_id = UINT32_MAX;
  cand.wide = (lw == 8);
  cand.width = lw;
  cand.mem_lhs = 1;
  cand.is_imm = 1;
  cand.imm = 0;
  *mo = cand;
  return 1;
}

/* Fold single-use AIR_LOAD feeding AIR_MASKED_BRANCH_FUSED ((load & imm) == 0)
 * into `test [base+idx*scale+disp], imm` without widening the memory read. */
static inline int x64_try_fold_mem_masked(const AirFunction *f,
                                          const AirAllocation *a,
                                          const X64Layout *L, const AirBlock *b,
                                          unsigned blk_idx, X64MemOpnd *mo) {
  if (!(f->x64_opt_flags & (AIR_X64_OPT_GLOBAL_REGALLOC | AIR_X64_OPT_REMAT)))
    return 0;
  if (b->exit != AIR_JNZ || a->spill[b->result] != AIR_MASKED_BRANCH_FUSED)
    return 0;
  AirMaskedBranch p = air_selected_masked_branch(f, b);
  if (!p.literal || !p.mask || a->spill[p.a] == X64_MASK_BYTE_FRAME)
    return 0;
  unsigned ld = 0, ext_id = UINT32_MAX;
  int lw = 0, is_s = 0;
  if (!x64_peel_mem_load(f, a, L, b, p.a, &ld, &ext_id, &lw, &is_s)) return 0;
  const AirValue *m = &f->v[ld];
  if (m->op == AIR_LOAD && x64_promoted_frame_reg(f, L, m->a) >= 0) return 0;
  if (a->spill[ld] == AIR_FRAME_FOLDED || a->spill[ld] == X64_REMAT ||
      a->spill[ld] == X64_MASK_BYTE_FRAME)
    return 0;
  uint64_t mask = p.mask;
  if (lw < 8) {
    uint64_t lmask = (UINT64_C(1) << ((unsigned)lw * 8u)) - 1u;
    if (is_s && (mask & ~lmask)) return 0; /* mask tests sign-extended bits */
    mask &= lmask;
    if (!mask) return 0;
  }
  X64MemOpnd cand = {0};
  int addr_died = 0;
  if (!x64_fold_load_address_ex(f, a, L, ld, b->end, &cand, &addr_died))
    return 0;
  if (!x64_mem_fold_verify_span(f, a, L, b, blk_idx, ld, ext_id, b->end,
                                b->end, &cand, addr_died))
    return 0;
  /* Narrow to a single byte lane inside [0, lw) when all set mask bits sit in
   * one byte (e.g. `flags & 0x400` -> `test byte [r8+1], 0x4`, 4 bytes!). */
  int tw = 0;
  int32_t lane_off = 0;
  uint64_t test_imm = mask;
  for (int lane = 0; lane < lw; lane++) {
    uint64_t lbits = UINT64_C(0xff) << ((unsigned)lane * 8u);
    if ((mask & ~lbits) == 0 && cand.disp <= INT32_MAX - lane) {
      tw = 1;
      lane_off = lane;
      test_imm = (mask >> ((unsigned)lane * 8u)) & 0xffu;
      break;
    }
  }
  if (!tw) {
    if (mask <= UINT16_MAX && lw >= 2) { tw = 2; test_imm = mask; }
    else if (mask <= UINT32_MAX && lw >= 4) { tw = 4; test_imm = mask; }
    else if (lw == 8 && (int64_t)mask >= INT32_MIN && (int64_t)mask <= INT32_MAX) {
      tw = 8; test_imm = mask;
    } else return 0;
  }
  cand.disp += lane_off;
  cand.ext_id = ext_id;
  cand.other_id = UINT32_MAX;
  cand.wide = (tw == 8);
  cand.width = tw;
  cand.mem_lhs = 1;
  cand.is_imm = 1;
  cand.imm = test_imm;
  *mo = cand;
  return 1;
}

/* Decide whether a local non-remat AIR_DATA_ADDR at `da` can be elided because
 * its sole local consumer will emit a direct [rip+disp32] instruction. */
static inline int x64_rip_data_can_skip(const AirFunction *f, const AirAllocation *a,
                                        const X64Layout *L, const AirBlock *b,
                                        unsigned blk_idx, unsigned da,
                                        int fused_cmp, int flags_copy,
                                        unsigned fp_branch_cc,
                                        const uint8_t *var_zext,
                                        const uint8_t *var_sext) {
  if (f->v[da].op != AIR_DATA_ADDR || a->spill[da] == X64_REMAT) return 0;
  if (a->last[da] <= da + 1u || a->last[da] > b->end) return 0;
  unsigned u_idx = a->last[da] - 1u;
  unsigned chk_da = UINT32_MAX;
  if (!x64_rip_data_is_direct(f, a, L, b, u_idx, &chk_da, NULL, NULL) || chk_da != da)
    return 0;
  const AirValue *u = &f->v[u_idx];
  if (u->op == AIR_STORE || u->op == AIR_MEMCPY_SMALL) return 1;
  /* For AIR_LOAD, reject only if the load will instead fold into an op that
   * cannot use RIP-relative (RMW, zero-cmp, masked-branch, or cmp-imm). */
  if (!air_mem_is_volatile(u) && !((unsigned)u->aux & 32u) &&
      (((unsigned)u->aux & 15u) == 4u || ((unsigned)u->aux & 15u) == 8u) &&
      a->last[u_idx] > u_idx + 1u && a->last[u_idx] <= b->end) {
    unsigned op_cand = a->last[u_idx] - 1u;
    AirOp cop = f->v[op_cand].op;
    X64MemRmw tmp_rmw;
    if ((cop == AIR_ADD || cop == AIR_SUB || cop == AIR_AND ||
         cop == AIR_OR || cop == AIR_XOR) &&
        x64_try_fold_mem_rmw(f, a, L, b, blk_idx, u_idx, op_cand,
                             fused_cmp, flags_copy, fp_branch_cc, &tmp_rmw))
      return 0;
  }
  X64MemOpnd fold_chk;
  unsigned last_u = a->last[u_idx];
  if (last_u == b->end + 1u) {
    if (b->exit == AIR_JNZ && a->spill[b->result] == AIR_MASKED_BRANCH_FUSED &&
        x64_try_fold_mem_masked(f, a, L, b, blk_idx, &fold_chk) && fold_chk.load_id == u_idx)
      return 0;
    if (fused_cmp >= 0 && f->v[b->result].op == AIR_ZERO &&
        x64_try_fold_mem_zero(f, a, L, b, blk_idx, f->v[b->result].a, (unsigned)fused_cmp, &fold_chk) &&
        fold_chk.load_id == u_idx)
      return 0;
    if (fused_cmp >= 0 && f->v[b->result].op == AIR_ICMP &&
        x64_try_fold_mem_alu_ex(f, a, L, b, blk_idx, (unsigned)fused_cmp, fused_cmp,
                                var_zext, var_sext, &fold_chk) &&
        fold_chk.load_id == u_idx && fold_chk.is_imm)
      return 0;
    if (b->exit == AIR_JNZ && fused_cmp < 0 && flags_copy < 0 && !fp_branch_cc &&
        a->spill[b->result] != AIR_MASKED_BRANCH_FUSED &&
        x64_try_fold_mem_zero(f, a, L, b, blk_idx, b->result, b->end, &fold_chk) &&
        fold_chk.load_id == u_idx)
      return 0;
  } else if (last_u > u_idx + 1u && last_u <= b->end) {
    unsigned c = last_u - 1u;
    if (x64_try_fold_mem_alu_ex(f, a, L, b, blk_idx, c, fused_cmp,
                                var_zext, var_sext, &fold_chk) &&
        fold_chk.load_id == u_idx && fold_chk.is_imm)
      return 0;
    if ((int)c == fused_cmp && f->v[c].op == AIR_ZERO &&
        x64_try_fold_mem_zero(f, a, L, b, blk_idx, f->v[c].a, c, &fold_chk) &&
        fold_chk.load_id == u_idx)
      return 0;
    if (f->v[c].op == AIR_ZEXT || f->v[c].op == AIR_SEXT || f->v[c].op == AIR_COPY) {
      unsigned lc = a->last[c];
      if (lc == b->end + 1u) {
        if (b->exit == AIR_JNZ && a->spill[b->result] == AIR_MASKED_BRANCH_FUSED &&
            x64_try_fold_mem_masked(f, a, L, b, blk_idx, &fold_chk) &&
            fold_chk.load_id == u_idx && fold_chk.ext_id == c)
          return 0;
        if (fused_cmp >= 0 && f->v[b->result].op == AIR_ZERO &&
            x64_try_fold_mem_zero(f, a, L, b, blk_idx, f->v[b->result].a, (unsigned)fused_cmp, &fold_chk) &&
            fold_chk.load_id == u_idx && fold_chk.ext_id == c)
          return 0;
        if (fused_cmp >= 0 && f->v[b->result].op == AIR_ICMP &&
            x64_try_fold_mem_alu_ex(f, a, L, b, blk_idx, (unsigned)fused_cmp, fused_cmp,
                                    var_zext, var_sext, &fold_chk) &&
            fold_chk.load_id == u_idx && fold_chk.ext_id == c && fold_chk.is_imm)
          return 0;
        if (b->exit == AIR_JNZ && fused_cmp < 0 && flags_copy < 0 && !fp_branch_cc &&
            a->spill[b->result] != AIR_MASKED_BRANCH_FUSED &&
            x64_try_fold_mem_zero(f, a, L, b, blk_idx, b->result, b->end, &fold_chk) &&
            fold_chk.load_id == u_idx && fold_chk.ext_id == c)
          return 0;
      } else if (lc > c + 1u && lc <= b->end) {
        unsigned c2 = lc - 1u;
        if (x64_try_fold_mem_alu_ex(f, a, L, b, blk_idx, c2, fused_cmp,
                                    var_zext, var_sext, &fold_chk) &&
            fold_chk.load_id == u_idx && fold_chk.ext_id == c && fold_chk.is_imm)
          return 0;
        if ((int)c2 == fused_cmp && f->v[c2].op == AIR_ZERO &&
            x64_try_fold_mem_zero(f, a, L, b, blk_idx, f->v[c2].a, c2, &fold_chk) &&
            fold_chk.load_id == u_idx && fold_chk.ext_id == c)
          return 0;
      }
    }
  }
  return 1;
}

/* A folded load can only use an address already available without scratch
 * materialization. The caller excludes segment moves through use_pos. */
/* A late fold is an alternative, not a demanded machine input. Do not
 * clamp a dead SSA reference to the color its bytes used to occupy. */
static inline int x64_optional_reg(const X64Layout *l,const AirAllocation *a,unsigned ref,unsigned use){
  const X64RaBinding *p=l&&l->holes?l->holes->residency:NULL;
  if(p&&p->loc_at){int r=-1,h=-1;int ok=p->loc_at(p->ctx,ref,use,2,&r,&h);if(ok)return ok>0?r:-1;}
  return x64_reg_at(a,ref,use);
}
static inline int x64_vec_mem_rhs_mode(const AirFunction *f, const AirAllocation *a,
                                       const X64Layout *L, const AirBlock *b, unsigned i) {
  const AirValue *m = f->v + i;
  unsigned w = m->vec_bytes;
  if (m->op != AIR_V128_LOAD || i + 1 >= b->end || m->aux || a->last[i] != i + 2 ||
      !((w == 32 && (f->target_features & AIR_FEATURE_AVX2)) ||
        (w == 64 && (f->target_features & AIR_FEATURE_AVX512F)))) return 0;
  const X64RaBinding *ra = L && L->holes ? L->holes->residency : NULL;
  if (ra && (!ra->sole_local_read || !ra->sole_local_read(ra->ctx, i, i + 1))) return 0;
  const AirValue *v = m + 1;
  if (v->vec_bytes != w || (v->imm != 4 && v->imm != 8) ||
      x64_is_zero_emit_node(f, a, i + 1) || x64_has_seg_move_at(f, a, i + 1) ||
      x64_optional_reg(L, a, m->a, i) < 0)
    return 0;
  if (v->op == AIR_V128_LANE_RR && v->b == i && v->a != i &&
      x64_optional_reg(L, a, v->a, i + 1) >= 0) {
    return v->aux == AIR_LANE_ADD || v->aux == AIR_LANE_XOR ||
           v->aux == AIR_LANE_FADD || v->aux == AIR_LANE_FSUB ||
           v->aux == AIR_LANE_FMUL || v->aux == AIR_LANE_FMIN ||
           v->aux == AIR_LANE_FMAX;
  }
  /* Exact FMA213 can fold its sole-use adjacent addend load directly.
   * Unlike the old permissive vector FMA, never substitute split rounding.
   * The same checked base-register lifetime and segment-move guards above
   * apply; neither multiplier may be the skipped load. */
  if(v->op==AIR_V256_FMADD_RR&&v->aux==AIR_LANE_FMA_EXACT&&w==32&&
     (f->target_features&AIR_FEATURE_FMA3)&&v->c==i&&v->a!=i&&v->b!=i)
    return 1;
  if (v->op == AIR_V256_FMADD_RR && !v->aux && v->c != i &&
      (w == 64 || (f->target_features & AIR_FEATURE_FMA3)) &&
      ((v->b == i && v->a != i) || (v->a == i && v->b != i))) {
    unsigned other = (v->b == i) ? v->a : v->b;
    int dst = a->reg[i + 1];
    int oreg = x64_optional_reg(L, a, other, i + 1);
    int creg = x64_optional_reg(L, a, v->c, i + 1);
    return dst >= 0 && oreg >= 0 && creg >= 0 && dst != oreg;
  }
  return 0;
}
static inline int x64_fold_load_address(const AirFunction *f, const AirAllocation *a,
                                        const X64Layout *L, unsigned ld, unsigned use_pos,
                                        X64MemOpnd *mo) {
  const AirValue *m = &f->v[ld];
  unsigned base_reg = 0;
  int index_reg = -1;
  unsigned scale = 0;
  int32_t disp = 0;
  const X64AddrPlan *ap = x64_addr_plan_at(L, ld, 0);
  if (ap && !ap->is_lea) {
    if (ap->base == X64_ADDR_FRAME_BASE) {
      int64_t fd = (int64_t)L->frame_base_disp + (int64_t)ap->disp;
      if (fd < INT32_MIN || fd > INT32_MAX) return 0;
      base_reg = 5; /* rbp */
      disp = (int32_t)fd;
    } else if (ap->base < f->nv) {
      int r0 = x64_optional_reg(L,a, ap->base, ld);
      if (r0 < 0 || x64_optional_reg(L,a, ap->base, use_pos) != r0) return 0;
      base_reg = (unsigned)r0;
      disp = ap->disp;
    } else {
      return 0;
    }
    if (ap->index != X64_ADDR_NONE) {
      if (ap->index >= f->nv) return 0;
      int r1 = x64_optional_reg(L,a, ap->index, ld);
      if (r1 < 0 || x64_optional_reg(L,a, ap->index, use_pos) != r1 || r1 == 4) return 0;
      index_reg = r1;
      scale = ap->scale;
    }
  } else if (m->a < f->nv && a->spill[m->a] == AIR_FRAME_FOLDED &&
      f->v[m->a].op == AIR_FRAME_ADDR) {
    int64_t fd = (int64_t)L->frame_base_disp + (int64_t)f->v[m->a].imm;
    if (fd < INT32_MIN || fd > INT32_MAX) return 0;
    base_reg = 5; /* rbp */
    disp = (int32_t)fd;
  } else if (a->spill[m->a] == X64_DISP_ADDRESS) {
    unsigned base_id = 0;
    if (!x64_displaced_address(f, m->a, &base_id, &disp)) return 0;
    int r0 = x64_optional_reg(L,a, base_id, ld);
    if (r0 < 0 || x64_optional_reg(L,a, base_id, use_pos) != r0) return 0;
    base_reg = (unsigned)r0;
  } else {
    int r0 = x64_optional_reg(L,a, m->a, ld);
    if (r0 < 0 || x64_optional_reg(L,a, m->a, use_pos) != r0) return 0;
    base_reg = (unsigned)r0;
    disp = 0;
  }
  mo->load_id = ld;
  mo->base_reg = base_reg;
  mo->index_reg = index_reg;
  mo->scale = scale;
  mo->disp = disp;
  return 1;
}

/* Use the machine operand order. Unary conversions read exactly their
 * source width. F32-to-integer starts with the existing widening step. */
static inline int x64_scalar_source(const AirFunction *f, const AirValue *v,
                                    unsigned id, unsigned *other) {
  AirType t = f->v[id].type;
  *other = UINT_MAX;
  switch (v->op) {
  case AIR_FSQRT: return v->a == id && v->type == t;
  case AIR_FCONVERT: return v->a == id && v->type == (t == AIR_F32 ? AIR_F64 : AIR_F32);
  case AIR_F2I: case AIR_F2U: return v->a == id && t == AIR_F32;
  case AIR_FCMP:
    if (x64_fcmp_swapped((AirCc)v->aux)) {
      if (v->a != id) return 0;
      *other = v->b;
      break;
    }
    if (v->b != id) return 0;
    *other = v->a;
    break;
  case AIR_FADD: case AIR_FSUB: case AIR_FMUL: case AIR_FDIV:
    if (v->type != t || v->b != id) return 0;
    *other = v->a;
    break;
  default: return 0;
  }
  return *other != id && f->v[*other].type == t;
}

/* The last use must also be the only use. Between the producer and its
 * consumer accept only holes and independent XMM register moves. Those
 * cannot change an address register, flags, memory or FP exception state.
 * Do not infer address stability from equal homes at the endpoints alone. */
static inline int x64_scalar_mem_rhs(const AirFunction *f, const AirAllocation *a,
                                     const X64Layout *L, const AirBlock *b,
                                     unsigned i, X64MemOpnd *mo) {
  const AirValue *m = f->v + i;
  unsigned use = a->last[i] - 1;
  if ((m->type != AIR_F32 && m->type != AIR_F64) ||
      use <= i || use >= b->end || use - i > 6 || x64_is_zero_emit_node(f, a, use))
    return 0;
  unsigned other;
  if (!x64_scalar_source(f, f->v + use, i, &other)) return 0;
  const X64RaBinding *ra = L->holes ? L->holes->residency : NULL;
  /* A local last-use bound alone does not describe selected SSA reads.
   * In particular, a definition can also supply a remote edge. */
  if (ra && (!ra->sole_local_read || !ra->sole_local_read(ra->ctx, i, use))) return 0;
  for (unsigned j = i + 1; j <= use; ++j) {
    if (x64_has_seg_move_at(f, a, j)) return 0;
    const AirValue *v = f->v + j;
    if (j == use || !a->last[j] || v->op == AIR_NOP || v->op == AIR_IMM) continue;
    if ((v->type != AIR_F32 && v->type != AIR_F64) || a->reg[j] < 0) return 0;
    if (v->op == AIR_COPY && v->a != i && f->v[v->a].type == v->type &&
        x64_optional_reg(L, a, v->a, j) >= 0) continue;
    if (v->op == AIR_VGET && v->imm < f->nvars && f->vars[v->imm].type == v->type) {
      int vr = -1, vs = -1;
      x64_var_home(a, L, j, v->imm, &vr, &vs);
      if (vr >= 0) continue;
    }
    return 0;
  }
  if (m->op == AIR_VGET) {
    int vr = -1, vs = -1;
    if (m->aux || m->imm >= f->nvars || f->vars[m->imm].type != m->type) return 0;
    x64_var_home(a, L, i, m->imm, &vr, &vs);
    if (vr >= 0 || (unsigned)vs >= a->var_slots || (L->reload_from && L->reload_from[i])) return 0;
    mo->base_reg = 5; /* rbp */
    mo->index_reg = -1;
    mo->scale = 0;
    mo->disp = x64_var_disp(L, vs);
    return 1;
  }
  /* SSA address operands may die at the load. Capture their physical
   * registers there, before the view expires. The walk above proves
   * no GPR writes through the consumer's input boundary. A private XMM
   * reload only reads rbp, but literal materialization can write tmp0. */
  if (m->op != AIR_LOAD || m->aux != (32 | (m->type == AIR_F32 ? 4 : 8)) ||
      x64_promoted_frame_reg(f, L, m->a) >= 0 ||
      !x64_fold_load_address(f, a, L, i, ra ? i : use, mo)) return 0;
  if (other == UINT_MAX || x64_optional_reg(L, a, other, use) >= 0) return 1;
  if (f->v[other].op == AIR_IMM)
    return mo->base_reg != L->tmp0 && mo->index_reg != (int)L->tmp0;
  int reg = -1, spill = -1;
  if (ra) {
    if (ra->loc_at(ra->ctx, other, use, 2, &reg, &spill) <= 0) return 0;
  } else air_home_at(a, other, use, &reg, &spill);
  return reg < 0 && (unsigned)spill < a->slots;
}

/* Read the actual home after segment moves. Only the low scalar in a
 * private eight-byte slot is consumed. Never treat a marker as a slot. */
static inline int x64_scalar_spill_rhs(const AirFunction *f, const AirAllocation *a,
                                       const X64Layout *L, unsigned i, unsigned id,
                                       X64MemOpnd *mo) {
  const AirValue *m = f->v + id;
  unsigned other;
  if (m->op == AIR_IMM || (m->type != AIR_F32 && m->type != AIR_F64) ||
      !x64_scalar_source(f, f->v + i, id, &other)) return 0;
  int reg = -1, spill = -1;
  const X64RaBinding *res = L->holes ? L->holes->residency : NULL;
  if (res && res->loc_at) {
    if (res->loc_at(res->ctx, id, i, 2, &reg, &spill) <= 0) return 0;
  } else {
    air_home_at(a, id, i, &reg, &spill);
  }
  if (reg >= 0 || (unsigned)spill >= a->slots) return 0;
  mo->base_reg = 5; /* rbp */
  mo->index_reg = -1;
  mo->scale = 0;
  mo->disp = x64_spill_disp(L, spill);
  return 1;
}

static inline void x64_scalar_unary(X64Stream *s, const AirFunction *f, const AirAllocation *a,
                                    const X64Layout *L, unsigned i, unsigned dst, unsigned op,
                                    int single, int folded, X64MemOpnd *mo) {
  unsigned id = f->v[i].a;
  if (L->scalar_fp_mem && (folded || x64_scalar_spill_rhs(f, a, L, i, id, mo))) {
    x64_ps_op(s, 0x57, dst, dst);
    x64_scalar_op_mem(s, op, dst, dst, mo->base_reg, mo->index_reg, mo->scale, mo->disp, single);
  } else {
    unsigned src = x64_read_xmm(s, f, a, L, id, dst);
    if (dst != src) {
      if (s->use_vex_sse) {
        x64_scalar_binary(s, op, dst, src, src, single);
        return;
      }
      x64_ps_op(s, 0x57, dst, dst);
    }
    x64_scalar_op(s, op, dst, src, single);
  }
}

/* Small per-function pool. All references are local RIP displacements,
 * independent of section placement. A full table falls back to MOVQ. */
enum { X64_FP_LITERALS = 64, X64_FP_REFS = 256 };
typedef struct {
  uint64_t bits[X64_FP_LITERALS];
  unsigned offset[X64_FP_LITERALS], site[X64_FP_REFS];
  uint8_t width[X64_FP_LITERALS], slot[X64_FP_REFS];
  unsigned count, refs;
} X64FpPool;

static inline int x64_fp_literal(X64Stream *s, X64FpPool *pool, const AirFunction *f,
                                  const AirAllocation *a, unsigned id, unsigned op,
                                  unsigned dst, unsigned lhs, int single) {
  const AirValue *m = f->v + id;
  unsigned width = single ? 4 : 8;
  /* A zero has a short register idiom. Do not turn it or a narrow
   * integer-shaped double into an extra memory read. */
  if (m->op != AIR_IMM || m->type != (single ? AIR_F32 : AIR_F64) ||
      !m->imm || (!single && (m->imm <= UINT32_MAX || m->imm >= UINT64_MAX - INT32_MAX)) ||
      f->c_fp_literals != 1 || pool->refs == X64_FP_REFS ||
      x64_reg_at(a, id, s->value_pos) >= 0) return 0;
  unsigned slot = 0;
  while (slot < pool->count &&
         (pool->bits[slot] != m->imm || pool->width[slot] != width)) ++slot;
  if (slot == X64_FP_LITERALS) return 0;
  if (slot == pool->count) {
    pool->bits[slot] = m->imm;
    pool->width[slot] = (uint8_t)width;
    ++pool->count;
  }
  x64_scalar_op_mem(s, op, dst, lhs, X64_SCALAR_RIP, -1, 0, 0, single);
  pool->site[pool->refs] = s->len - 4;
  pool->slot[pool->refs++] = (uint8_t)slot;
  return 1;
}

static int x64_fp_pool_finish(X64Stream *s, X64FpPool *pool) {
  if (!pool->count) return 1;
  if (!x64_ensure(s, 7 + pool->count * 8)) return 0;
  /* Write doubles first so only the leading pad is needed. No control
   * edge can fall through the final terminator. Fixups are already done. */
  for (unsigned w = 8; w >= 4; w /= 2) {
    for (unsigned i = 0; i < pool->count; ++i) {
      if (pool->width[i] != w) continue;
      while (s->len & (w - 1)) x64_nop(s);
      pool->offset[i] = s->len;
      x64_put(s, pool->bits[i], w);
    }
  }
  for (unsigned i = 0; i < pool->refs; ++i) {
    unsigned site = pool->site[i];
    int64_t d = (int64_t)pool->offset[pool->slot[i]] - site - 4;
    if (d < 0 || d > INT32_MAX || !x64_patch_rel32(s, site, (int32_t)d)) return 0;
  }
  return !s->failed;
}

/* Keep the original data vector in the paired-multiply kernel instead of
 * loading it again after extracting the high key dwords. The first version
 * loans a single unused caller-saved XMM in native SysV AOT functions with
 * no abstract FP/vector homes at all. The ordinary two-scratch allocation
 * and its fallback are unchanged; no callee-save or new spill is required.
 * Check lazily only when a live paired multiply actually reaches emission. */
static int x64_pair_keep_x_reg(const AirFunction *f, const X64Layout *L) {
  if (!(f->x64_opt_flags & AIR_X64_OPT_AGGRESSIVE_AOT) || AIR_X64_WIN64 ||
      L->abi.explicit_profile || L->classic_pop || !f->is_aot || f->x64_no_sse ||
      f->nasms || f->npins || f->ncalls || f->is_vararg ||
      f->has_setjmp || f->x64_gnu_setjmp || f->ret_f64 || f->sysv_ret_abi)
    return -1;
  for (unsigned j = 0; j < f->argc; ++j)
    if (f->param_f64[j]) return -1;
  for (unsigned j = 0; j < f->nvars; ++j)
    if (air_is_xmm_type(f->vars[j].type)) return -1;
  for (unsigned j = 0; j < f->nv; ++j)
    if (air_is_xmm_type(f->v[j].type)) return -1;
  /* No typed SIMD/FP values, incoming XMM arguments, or explicit ABI
   * clobbers can own this native caller-saved register. */
  if (x64_xmm_tmp0 == 13 || x64_xmm_tmp1 == 13) return -1;
  return 13;
}

static inline int x64_region_emit(X64Stream *s, const X64Layout *l, unsigned b,int entry) {
  const X64RaBinding *r=l->holes?l->holes->residency:NULL;
  if(!r) return 1;
  const unsigned *index=entry?r->in_index:r->index,*length=entry?r->in_length:r->length;
  if(!index||!index[b])return 1;
  unsigned first=index[b]-1u,n=length[b];
  if(first>r->used||n>r->used-first)return 0;
  for(unsigned j=0;j<n;j++){
    if(!x64_ensure(s,48))return 0;
    X64RaPlace a=r->steps[first+j].src,d=r->steps[first+j].dst;
    /* tmp2 belongs to the cycle resolver. tmp1, not tmp2, is the
     * encoding scratch for a slot/constant to slot/XMM transfer;
     * x64_xmm_tmp1 breaks vector cycles while x64_xmm_tmp0 encodes slot-to-slot. */
    unsigned from=(unsigned)a.id,to=(unsigned)d.id,t=l->tmp1;
    unsigned vb=d.width?d.width:a.width;
    if(d.kind==X64_RA_GPR){
      if(a.kind==X64_RA_GPR)x64_mov(s,to,from);
      else if(a.kind==X64_RA_XMM)x64_movq_f2i(s,to,from,s->use_vex_sse);
      else if(a.kind==X64_RA_SLOT)x64_load_mem(s,to,5,x64_spill_disp(l,(int)from),8,0);
      else x64_imm(s,to,a.id);
    }else if(d.kind==X64_RA_XMM){
      if(vb){
        if(a.kind==X64_RA_XMM)x64_vec_mov(s,vb,to,from);
        else if(a.kind==X64_RA_SLOT)x64_vec_load(s,vb,to,5,x64_spill_disp(l,(int)from));
        else return 0;
      }else if(a.kind==X64_RA_XMM)x64_movapd(s,to,from);
      else if(a.kind==X64_RA_SLOT)x64_movsd_load(s,to,5,x64_spill_disp(l,(int)from));
      else {if(a.kind==X64_RA_CONST){x64_imm(s,t,a.id);from=t;}x64_movq_i2f(s,to,from,s->use_vex_sse);}
    }else if(d.kind==X64_RA_SLOT){
      int disp=x64_spill_disp(l,(int)to);
      if(vb){
        if(a.kind==X64_RA_XMM)x64_vec_store(s,vb,from,5,disp);
        else if(a.kind==X64_RA_SLOT){
          x64_vec_load(s,vb,x64_xmm_tmp0,5,x64_spill_disp(l,(int)from));
          x64_vec_store(s,vb,x64_xmm_tmp0,5,disp);
        }else return 0;
      }else if(a.kind==X64_RA_XMM)x64_movsd_store(s,5,disp,from);
      else {if(a.kind==X64_RA_SLOT){x64_load_mem(s,t,5,x64_spill_disp(l,(int)from),8,0);from=t;}
        if(a.kind==X64_RA_CONST){x64_imm(s,t,a.id);from=t;}x64_store_mem(s,5,disp,from,8);}
    }else return 0;
  }
  return !s->failed;
}

static inline int x64_edge_emit(X64Stream *s,const X64Layout *l,unsigned b){return x64_region_emit(s,l,b,0);}

/* This exact use migrates from the compare instruction to the physical
 * branch. Selection, register interference and emission must agree. */
static inline int x64_terminal_cmp(const AirFunction *f,const AirAllocation *a,const AirBlock *b){
  if(b->exit!=AIR_JNZ||b->result<b->start||b->result>=b->end||
     (f->v[b->result].op!=AIR_ICMP&&f->v[b->result].op!=AIR_ZERO))return -1;
  if(f->v[b->result].op==AIR_ICMP && a->spill[b->result]==AIR_CMP_SELECT_FUSED && !a->last[b->result])
    return (int)b->result;
  if(a->last[b->result]!=b->end+1u)return -1;
  for(unsigned u=b->result+1;u<b->end;u++)
    if(a->last[u]&&f->v[u].op!=AIR_NOP&&f->v[u].op!=AIR_IMM)return -1;
  return (int)b->result;
}
#include "x64_ra_branches.h"

/* The residency ledger records a fused comparison's inputs at the exit,
 * not at the AIR_ICMP/AIR_ZERO. Only bypass the result home if that
 * physical read is unique and no other view or edge needs the definition.
 * Keep the normal compare and return selectors (including ABI widening). */
static unsigned x64_exit_call(const AirFunction *f, const AirAllocation *a,
                              const X64Layout *L, unsigned k, int fused_cmp) {
  const AirBlock *b = f->block + k;
  if (b->exit != AIR_JNZ && b->exit != AIR_RET) return UINT32_MAX;
  unsigned id = b->result;
  if (fused_cmp >= 0) {
    const AirValue *cmp = f->v + id;
    if (a->spill[id] == AIR_CMP_SELECT_FUSED ||
        (cmp->op == AIR_ICMP && f->v[cmp->b].op != AIR_IMM)) return UINT32_MAX;
    id = cmp->a;
  }
  if (id < b->start || id >= b->end || f->v[id].op != AIR_CALL ||
      a->reg[id] < 0 || a->spill[id] != -1) return UINT32_MAX;
  const AirCall *c = f->calls + f->v[id].aux;
  const X64RaBinding *ra = L->holes->residency;
  if (c->ret_f64 || c->sysv_ret_abi || c->x64_ms_abi || c->x64_tls_gd ||
      c->x64_preserve_none || c->is_sibling_tail || c->musttail ||
      (b->exit == AIR_RET && (f->ret_f64 || f->sysv_ret_abi)) ||
      (ra->index && ra->index[k]) || !ra->sole_local_read ||
      !ra->sole_local_read(ra->ctx, id, b->end)) return UINT32_MAX;
  /* The only permitted intervening instructions are call-bridge reloads
   * into other registers. No segment program or outgoing edge program. */
  if (L->graph_splits)
    for (unsigned j = ra->bridge_head[id]; j; j = ra->bridge[j].next)
      if (!ra->bridge[j].cls && ra->bridge[j].reg == 0) return UINT32_MAX;
  for (unsigned j = id + 1; j < b->end; ++j) {
    if (x64_has_seg_move_at(f, a, j)) return UINT32_MAX;
    if ((int)j != fused_cmp && f->v[j].op != AIR_IMM && f->v[j].op != AIR_NOP)
      return UINT32_MAX;
  }
  return id;
}

static inline unsigned x64_follow_empty_jmp(const AirFunction *f, const AirAllocation *a,
                                            const X64Layout *L, int allow, unsigned target) {
  if (!allow) return target;
  const X64RaBinding *ra = (L->holes && L->holes->residency)
                             ? L->holes->residency : NULL;
  for (unsigned hop = 0; hop < 8 && target < f->nb; hop++) {
    if (ra && ((ra->in_index && ra->in_index[target]) ||
               (ra->index && ra->index[target])))
      break;
    const AirBlock *tb = &f->block[target];
    if (tb->exit != AIR_JMP && tb->exit != AIR_NEXT) break;
    int empty = 1;
    for (unsigned i = tb->start; i < tb->end; i++) {
      if (ra && ra->skip && ra->skip[i]) continue;
      if (x64_has_seg_move_at(f, a, i) || !x64_is_zero_emit_node(f, a, i)) {
        empty = 0;
        break;
      }
    }
    if (!empty) break;
    unsigned nxt = tb->exit == AIR_JMP ? tb->target : target + 1u;
    if (nxt >= f->nb || nxt == target) break;
    target = nxt;
  }
  return target;
}

/* Share the rotate shape with native placement. A match here justifies
 * a register preference. Emission still proves sole uses and preservation. */
static inline int x64_rotate_pair(const AirFunction *f, const AirAllocation *a,
                                  const AirBlock *b, unsigned or_id, unsigned *src,
                                  unsigned *bits, unsigned *count) {
  if (or_id < b->start || or_id >= b->end) return 0;
  const AirValue *v = &f->v[or_id];
  if (v->op != AIR_OR && v->op != AIR_XOR && v->op != AIR_ADD) return 0;
  unsigned w = air_int_width(v->type);
  if (w != 32u && w != 64u) return 0;
  unsigned va = v->a, vb = v->b;
  if (va == vb || va < b->start || va >= or_id || vb < b->start || vb >= or_id) return 0;
  if (a->last[va] != or_id + 1u || a->last[vb] != or_id + 1u) return 0;
  if (a->spill[va] < -1 || a->spill[vb] < -1) return 0;
  if (air_exit_has_value(b->exit) && (b->result == va || b->result == vb)) return 0;
  const AirValue *sa = &f->v[va], *sb = &f->v[vb];
  unsigned shl_id, shr_id;
  if (sa->op == AIR_SHL && sb->op == AIR_SHR) { shl_id = va; shr_id = vb; }
  else if (sa->op == AIR_SHR && sb->op == AIR_SHL) { shl_id = vb; shr_id = va; }
  else return 0;
  const AirValue *shl = &f->v[shl_id], *shr = &f->v[shr_id];
  if (shl->a != shr->a) return 0;
  unsigned x = shl->a;
  if (air_int_width(shl->type) != w || air_int_width(shr->type) != w ||
      air_int_width(f->v[x].type) != w)
    return 0;
  if (f->v[shl->b].op != AIR_IMM || f->v[shr->b].op != AIR_IMM) return 0;
  uint64_t c_shl = f->v[shl->b].imm, c_shr = f->v[shr->b].imm;
  if (!c_shl || !c_shr || c_shl >= w || c_shr >= w || c_shl + c_shr != w) return 0;
  unsigned s1 = va < vb ? va : vb;
  if (or_id - s1 > 16u) return 0;
  *src = x;
  *bits = w;
  *count = (unsigned)c_shr;
  return 1;
}

/* Match `(x << c1) | (x >> c2)` (or `^` / `+`) with `c1 + c2 == width`
 * (32 or 64) where both shifts are single-use local values and `x`'s GPR is
 * preserved intact until `or_id`. Emits `rorx` (BMI2) or `ror`. */
static inline int x64_try_fold_rotate(const AirFunction *f, const AirAllocation *a,
                                      const X64Layout *L, const AirBlock *b,
                                      unsigned or_id, unsigned *src_reg_out,
                                      unsigned *bits_out, unsigned *ror_cnt_out,
                                      unsigned *s1_out, unsigned *s2_out) {
  unsigned x, w, c_shr;
  if (!x64_rotate_pair(f, a, b, or_id, &x, &w, &c_shr)) return 0;
  unsigned va = f->v[or_id].a, vb = f->v[or_id].b;
  unsigned s1 = va < vb ? va : vb, s2 = va < vb ? vb : va;
  const X64RaBinding *ra = (L->holes && L->holes->residency) ? L->holes->residency : NULL;
  if (ra) {
    if (!ra->sole_local_read || !ra->sole_local_read(ra->ctx, va, or_id) ||
        !ra->sole_local_read(ra->ctx, vb, or_id))
      return 0;
  }
  int xr = x64_optional_reg(L, a, x, s1);
  if (xr < 0 || (unsigned)xr == L->tmp0 || (unsigned)xr == L->tmp1 || (unsigned)xr == L->tmp2)
    return 0;
  int xre = x64_optional_reg(L, a, x, or_id);
  if (xre >= 0 && xre != xr) return 0;
  if (x64_has_seg_move_at(f, a, or_id)) return 0;
  for (unsigned j = s1 + 1u; j < or_id; j++) {
    if (x64_has_seg_move_at(f, a, j)) return 0;
    if (j == s2) continue;
    const AirValue *u = &f->v[j];
    if (a->last[j] && (x64_val_refs_id(u, va) || x64_val_refs_id(u, vb))) return 0;
    if ((ra && ra->skip && ra->skip[j]) || x64_is_zero_emit_node(f, a, j)) continue;
    if (!x64_mem_fold_pure_op(u->op) && u->op != AIR_LOAD && u->op != AIR_VGET) return 0;
    if (a->reg[j] == xr) return 0;
    if (ra && ra->loc_at) {
      int rj = -1, spj = -1;
      if (ra->loc_at(ra->ctx, j, j, 1, &rj, &spj) > 0 && rj == xr) return 0;
    }
    if ((u->op == AIR_SHL || u->op == AIR_SHR || u->op == AIR_SAR) &&
        f->v[u->b].op != AIR_IMM && xr == 1)
      return 0;
  }
  if (src_reg_out) *src_reg_out = (unsigned)xr;
  if (bits_out) *bits_out = w;
  if (ror_cnt_out) *ror_cnt_out = (unsigned)c_shr;
  if (s1_out) *s1_out = s1;
  if (s2_out) *s2_out = s2;
  return 1;
}

/* Check if a single-use GPR value `i` immediately feeds an AIR_VSET (whose
 * AirVar lives in a GPR home) or a pure non-widening AIR_COPY (whose dest is a
 * GPR), so `i` can compute directly into that destination register and elide
 * the copy instruction. */
static inline unsigned x64_vset_retarget_home(X64Stream *s, const AirFunction *f,
                                              const AirAllocation *a, const X64Layout *L,
                                              const AirBlock *b, unsigned i,
                                              int flags_copy, const uint8_t *var_zext,
                                              const uint8_t *var_sext,
                                              unsigned *vreg_out) {
  const AirValue *v = &f->v[i];
  if (air_is_xmm_type(v->type) || v->type == AIR_SVEC) return UINT32_MAX;
  if (a->last[i] <= i + 1u || a->last[i] > b->end) return UINT32_MAX;
  unsigned vs = a->last[i] - 1u;
  if ((int)vs == flags_copy) return UINT32_MAX;
  const AirValue *uv = &f->v[vs];
  if ((uv->op != AIR_VSET && uv->op != AIR_COPY) || uv->a != i)
    return UINT32_MAX;
  if (air_exit_has_value(b->exit) && b->result == i) return UINT32_MAX;
  if (x64_has_seg_move_at(f, a, vs)) return UINT32_MAX;
  int home = -1, spill = -1;
  x64_selected_home(s, a, L, i, 1, &home, &spill);
  if (home < 0 || spill >= 0) return UINT32_MAX;
  const X64RaBinding *ra = (L->holes && L->holes->residency) ? L->holes->residency : NULL;
  if (ra && ra->skip && ra->skip[vs]) return UINT32_MAX;
  if (ra && (!ra->sole_local_read || !ra->sole_local_read(ra->ctx, i, vs)))
    return UINT32_MAX;
  int vr = -1, vsp = -1;
  if (uv->op == AIR_VSET) {
    unsigned vid = (unsigned)uv->imm;
    if (vid >= f->nvars || air_is_xmm_type(f->vars[vid].type) ||
        f->vars[vid].type == AIR_SVEC)
      return UINT32_MAX;
    x64_var_home(a, L, vs, vid, &vr, &vsp);
  } else {
    /* AIR_COPY: must be a pure GPR copy (not widening SEXT/ZEXT). */
    if (air_is_xmm_type(uv->type) || uv->type == AIR_SVEC) return UINT32_MAX;
    if (air_int_width(uv->type) == 64u && air_int_width(v->type) == 32u) {
      if (air_int_signed(v->type)) {
        if (!x64_val_phys_sext(f, var_sext, i, 4)) return UINT32_MAX;
      } else {
        if (!x64_val_phys_zext(f, var_zext, i, 4)) return UINT32_MAX;
      }
    }
    unsigned saved_pos = s->value_pos;
    s->value_pos = vs;
    x64_selected_home(s, a, L, vs, 1, &vr, &vsp);
    s->value_pos = saved_pos;
    if (vsp >= 0) return UINT32_MAX;
  }
  if (vr < 0 || (unsigned)vr == L->tmp0 || (unsigned)vr == L->tmp1 ||
      (unsigned)vr == L->tmp2 || vr == home)
    return UINT32_MAX;
  for (unsigned j = i + 1u; j < vs; j++) {
    if (x64_has_seg_move_at(f, a, j)) return UINT32_MAX;
    if ((ra && ra->skip && ra->skip[j]) || x64_is_zero_emit_node(f, a, j)) continue;
    /* Pure address-of-symbol ops read no registers; allow if they do not write vr. */
    if ((f->v[j].op == AIR_DATA_ADDR || f->v[j].op == AIR_FRAME_ADDR ||
         f->v[j].op == AIR_SHORT_ADDR) && a->reg[j] != vr) {
      if (ra && ra->loc_at) {
        int rj = -1, spj = -1;
        if (ra->loc_at(ra->ctx, j, j, 1, &rj, &spj) > 0 && rj == vr) return UINT32_MAX;
      }
      continue;
    }
    return UINT32_MAX;
  }
  *vreg_out = (unsigned)vr;
  return vs;
}

/* Direct-to-consumer register retargeting: when single-use GPR producer `i`
 * feeds an immediately-adjacent destructive 2-op GPR ALU `u` (zero emitted
 * instructions between `i` and `u`) whose destination GPR `vr` does not
 * collide with `u`'s other operand, compute `i` directly into `vr` and
 * redirect `x64_read_gpr(i)` -> `vr`, eliminating `mov home, vr` before `u`. */
static inline int x64_alu_retarget_home(X64Stream *s, const AirFunction *f,
                                        const AirAllocation *a, const X64Layout *L,
                                        const AirBlock *b, unsigned i,
                                        int flags_copy, const uint8_t *var_zext,
                                        const uint8_t *var_sext,
                                        unsigned *vreg_out) {
  if (L->redir_val != UINT32_MAX) return 0;
  const AirValue *v = &f->v[i];
  if (air_is_xmm_type(v->type) || v->type == AIR_SVEC) return 0;
  if (a->last[i] <= i + 1u || a->last[i] > b->end) return 0;
  unsigned u = a->last[i] - 1u;
  if (u >= b->end || (air_exit_has_value(b->exit) && b->result == i)) return 0;
  if (x64_has_seg_move_at(f, a, u)) return 0;
  int home = -1, spill = -1;
  x64_selected_home(s, a, L, i, 1, &home, &spill);
  if (home < 0 || spill >= 0) return 0;
  const X64RaBinding *ra = (L->holes && L->holes->residency) ? L->holes->residency : NULL;
  if (ra && ra->skip && ra->skip[u]) return 0;
  if (ra && (!ra->sole_local_read || !ra->sole_local_read(ra->ctx, i, u))) return 0;
  for (unsigned j = i + 1u; j < u; j++) {
    if (x64_has_seg_move_at(f, a, j)) return 0;
    if ((ra && ra->skip && ra->skip[j]) || x64_is_zero_emit_node(f, a, j)) continue;
    return 0;
  }
  const AirValue *uv = &f->v[u];
  if (air_is_xmm_type(uv->type) || uv->type == AIR_SVEC) return 0;
  int is_bin = 0, commutes = 0;
  switch (uv->op) {
  case AIR_ADD: case AIR_AND: case AIR_OR: case AIR_XOR: case AIR_MUL:
    if (uv->op == AIR_ADD && x64_addr_plan_at(L, u, 0)) return 0;
    is_bin = 1; commutes = 1; break;
  case AIR_SUB:
    if (x64_addr_plan_at(L, u, 0)) return 0;
    is_bin = 1; break;
  case AIR_SHL: case AIR_SHR: case AIR_SAR:
    if (uv->a != i || f->v[uv->b].op != AIR_IMM) return 0;
    break;
  case AIR_NEG: case AIR_BNOT:
    if (uv->a != i) return 0;
    break;
  case AIR_CALL: {
    const AirCall *c = &f->calls[uv->aux];
    if (c->is_short || uv->a != i || c->is_self_tail || c->is_sibling_tail ||
        c->x64_ms_abi || c->x64_tls_gd || !x64_parallel_call_ok(f, L, c))
      return 0;
    if (c->has_vargc_val && c->vargc_val == i) return 0;
    for (unsigned q = 0; q < c->nargs; q++)
      if (f->call_args[c->arg_start + q].val == i) return 0;
    *vreg_out = L->tmp1;
    return 1;
  }
  default:
    return 0;
  }
  if (is_bin) {
    if (uv->a == uv->b) return 0;
    if (uv->a != i && (!commutes || uv->b != i)) return 0;
    if ((uv->op == AIR_OR || uv->op == AIR_XOR || uv->op == AIR_ADD) &&
        x64_try_fold_rotate(f, a, L, b, u, NULL, NULL, NULL, NULL, NULL))
      return 0;
  }
  unsigned saved_pos = s->value_pos;
  s->value_pos = u;
  int vr = -1, vsp = -1;
  unsigned u_vset_r = 0;
  if (x64_vset_retarget_home(s, f, a, L, b, u, flags_copy, var_zext, var_sext, &u_vset_r) != UINT32_MAX) {
    vr = (int)u_vset_r;
  } else {
    x64_selected_home(s, a, L, u, 1, &vr, &vsp);
  }
  if (vr < 0 || vsp >= 0 || vr == home ||
      (unsigned)vr == L->tmp0 || (unsigned)vr == L->tmp1 || (unsigned)vr == L->tmp2) {
    s->value_pos = saved_pos;
    return 0;
  }
  if (is_bin) {
    unsigned other = (uv->a == i) ? uv->b : uv->a;
    const AirValue *ov = &f->v[other];
    if (ov->op == AIR_IMM) {
      if (uv->op == AIR_MUL) {
        int is_i32 = air_int_width(uv->type) == 32;
        if (!is_i32 && ((int64_t)ov->imm < INT32_MIN || (int64_t)ov->imm > INT32_MAX)) {
          s->value_pos = saved_pos;
          return 0;
        }
      }
    } else {
      /* Reject if `other` is in `vr`, spilled, or could fold a memory operand whose base/idx is `vr`. */
      int or_ = -1, osp = -1;
      x64_selected_home(s, a, L, other, 0, &or_, &osp);
      if (or_ < 0 || or_ == vr || x64_reg_at(a, other, u) == vr ||
          ov->op == AIR_LOAD || ov->op == AIR_VGET ||
          ov->op == AIR_ZEXT || ov->op == AIR_SEXT || ov->op == AIR_COPY) {
        s->value_pos = saved_pos;
        return 0;
      }
    }
  }
  s->value_pos = saved_pos;
  *vreg_out = (unsigned)vr;
  return 1;
}

/* Match 16-bit bytecode dispatch unpack:
 *   i  = LOAD u16 [addr]
 *   i1 = ZEXT(i, 1)  or  AND(i, 0xff)
 *   i2 = SHR(i, imm) (1 <= imm < 16)
 *   i3 = COPY(i2) or VSET(vid, i2)  with GPR dest `vreg`
 * Computing `i` directly into `vreg` eliminates the `mov %rcx, %vreg` copy. */
static inline int x64_dispatch_unpack_vset(X64Stream *s, const AirFunction *f,
                                           const AirAllocation *a, const X64Layout *L,
                                           const AirBlock *b, unsigned i,
                                           int flags_copy,
                                           unsigned *zext_out, unsigned *shr_out,
                                           unsigned *vset_out, unsigned *vreg_out) {
  const AirValue *v = &f->v[i];
  if (v->op != AIR_LOAD || ((unsigned)v->aux & 32u) || ((unsigned)v->aux & 16u) ||
      ((unsigned)v->aux & 15u) != 2u)
    return 0;
  int home = -1, spill = -1;
  x64_selected_home(s, a, L, i, 1, &home, &spill);
  if (home < 0 || spill >= 0) return 0;
  const X64RaBinding *ra = (L->holes && L->holes->residency) ? L->holes->residency : NULL;
  unsigned i1 = UINT32_MAX, i2 = UINT32_MAX, i3 = UINT32_MAX;
  for (unsigned j = i + 1u; j < b->end; j++) {
    if (x64_has_seg_move_at(f, a, j)) return 0;
    if ((ra && ra->skip && ra->skip[j]) || x64_is_zero_emit_node(f, a, j)) continue;
    if (i1 == UINT32_MAX) { i1 = j; continue; }
    if (i2 == UINT32_MAX) { i2 = j; continue; }
    if (i3 == UINT32_MAX) { i3 = j; break; }
  }
  if (i3 == UINT32_MAX || (int)i3 == flags_copy) return 0;
  const AirValue *v1 = &f->v[i1], *v2 = &f->v[i2], *v3 = &f->v[i3];
  int ok1 = (v1->op == AIR_ZEXT && v1->a == i && v1->aux == 1) ||
            (v1->op == AIR_AND && v1->a == i && f->v[v1->b].op == AIR_IMM &&
             f->v[v1->b].imm == 0xffu) ||
            (v1->op == AIR_AND && v1->b == i && f->v[v1->a].op == AIR_IMM &&
             f->v[v1->a].imm == 0xffu);
  if (!ok1) return 0;
  if (v2->op != AIR_SHR || v2->a != i || f->v[v2->b].op != AIR_IMM) return 0;
  uint64_t sh = f->v[v2->b].imm;
  if (!sh || sh >= 16u) return 0;
  if ((v3->op != AIR_VSET && v3->op != AIR_COPY) || v3->a != i2) return 0;
  if (a->last[i] != i2 + 1u || a->last[i2] != i3 + 1u) return 0;
  if (air_exit_has_value(b->exit) && (b->result == i || b->result == i2)) return 0;
  if (ra) {
    if (!ra->sole_local_read || !ra->sole_local_read(ra->ctx, i2, i3)) return 0;
    if (ra->loc_at) {
      int r_end = -1, sp_end = -1;
      if (ra->loc_at(ra->ctx, i, b->end, 2, &r_end, &sp_end) > 0) return 0;
    }
  }
  int vr = -1, vsp = -1;
  if (v3->op == AIR_VSET) {
    unsigned vid = (unsigned)v3->imm;
    if (vid >= f->nvars || air_is_xmm_type(f->vars[vid].type) ||
        f->vars[vid].type == AIR_SVEC)
      return 0;
    x64_var_home(a, L, i3, vid, &vr, &vsp);
  } else {
    if (air_is_xmm_type(v3->type) || v3->type == AIR_SVEC) return 0;
    /* Result of SHR(u16, 1..15) is always in [0, 0x7fff], already zext+sext. */
    unsigned saved_pos = s->value_pos;
    s->value_pos = i3;
    x64_selected_home(s, a, L, i3, 1, &vr, &vsp);
    s->value_pos = saved_pos;
    if (vsp >= 0) return 0;
  }
  if (vr < 0 || (unsigned)vr == L->tmp0 || (unsigned)vr == L->tmp1 ||
      (unsigned)vr == L->tmp2)
    return 0;
  /* Ensure i1 does not clobber vreg. */
  int r1 = a->reg[i1];
  if (ra && ra->loc_at) {
    int rr = -1, sp1 = -1;
    if (ra->loc_at(ra->ctx, i1, i1, 1, &rr, &sp1) > 0) r1 = rr;
  }
  if (r1 < 0 || r1 == vr) return 0;
  *zext_out = i1;
  *shr_out = i2;
  *vset_out = i3;
  *vreg_out = (unsigned)vr;
  return 1;
}

typedef struct {
  AirX64IcachePlan icache;
  unsigned *label_dest;
  uint8_t *reach;
  unsigned *guard_switch_end;
  unsigned *owned_order;
  X64PgoFixup *heap_fix;
  uint8_t *var_zext;
  uint8_t *var_sext;
  X64RbpCache rbp_cache;
} X64GenScratch;

static inline void x64_gen_scratch_dispose(X64GenScratch *sc) {
  air_x64_icache_plan_dispose(&sc->icache);
  free(sc->label_dest);
  free(sc->reach);
  free(sc->guard_switch_end);
  free(sc->owned_order);
  free(sc->heap_fix);
  free(sc->var_zext);
  free(sc->var_sext);
  memset(sc, 0, sizeof *sc);
}

/* Collect pure zero-byte ELF label anchors (computed-goto targets) on AOT
 * functions. Every raw record must be a zero-byte block-entry ELF label with
 * no side effects or clobbers; works at both -O2 and -O3. */
static inline int x64_collect_elf_labels(const AirFunction *f, unsigned *dest) {
  if (!f->is_aot || !f->nasms || !f->asms || f->nasms > f->nb) return 0;
  uint8_t small[256];
  uint8_t *seen = f->nasms <= sizeof small ? small : (uint8_t *)calloc(f->nasms, 1);
  if (!seen) return 0;
  if (seen == small) memset(seen, 0, f->nasms);
  unsigned labels = 0;
  int ok = 0;
  for (unsigned k = 0; k < f->nb; k++) {
    const AirBlock *b = &f->block[k];
    for (unsigned i = b->start; i < b->end; i++) {
      const AirValue *v = &f->v[i];
      if (v->op != AIR_RAW_ASM) continue;
      if (i != b->start || (unsigned)v->aux >= f->nasms || seen[v->aux]) goto done;
      const AirRawAsm *m = &f->asms[v->aux];
      if (!air_x64_elf_label(m) || m->contract || m->memory ||
          m->flags_read || m->flags_written || m->gpr_inputs || m->gpr_outputs ||
          m->gpr_clobbers || m->fpr_clobbers || m->gpr_pinned || m->fpr_pinned)
        goto done;
      seen[v->aux] = 1;
      ++labels;
      if (dest) dest[k] = 1;
    }
  }
  ok = (labels == f->nasms);
done:
  if (seen != small) free(seen);
  return ok;
}

/* Compute exact block reachability for AOT emission: block 0, any AIR_LADDR
 * target, and any certified closed ELF label (computed-goto target) are roots.
 * Returns a malloc'd nb-byte mask iff at least one block is unreachable. */
static inline uint8_t *x64_compute_reachable_blocks(const AirFunction *f,
                                                    const unsigned *label_dest) {
  unsigned nb = f->nb;
  if (nb < 2) return NULL;
  uint8_t *reach = (uint8_t *)calloc(nb, 1);
  unsigned *q = (unsigned *)malloc(nb * sizeof *q);
  if (!reach || !q) { free(reach); free(q); return NULL; }
  unsigned head = 0, tail = 0;
  reach[0] = 1;
  q[tail++] = 0;
  if (label_dest) {
    for (unsigned k = 1; k < nb; k++) {
      if (label_dest[k] && !reach[k]) { reach[k] = 1; q[tail++] = k; }
    }
  }
  for (unsigned i = 0; i < f->nv; i++) {
    if (f->v[i].op == AIR_LADDR && (unsigned)f->v[i].aux < nb) {
      unsigned tb = (unsigned)f->v[i].aux;
      if (!reach[tb]) { reach[tb] = 1; q[tail++] = tb; }
    }
  }
  while (head < tail) {
    unsigned k = q[head++];
    const AirBlock *b = &f->block[k];
    if (b->exit == AIR_NEXT) {
      if (k + 1 < nb && !reach[k + 1]) { reach[k + 1] = 1; q[tail++] = k + 1; }
    } else if (b->exit == AIR_JMP) {
      if (b->target < nb && !reach[b->target]) { reach[b->target] = 1; q[tail++] = b->target; }
    } else if (b->exit == AIR_JNZ) {
      unsigned ft = air_jnz_false(b, k);
      if (ft < nb && !reach[ft]) { reach[ft] = 1; q[tail++] = ft; }
      if (b->target < nb && !reach[b->target]) { reach[b->target] = 1; q[tail++] = b->target; }
    } else if (b->exit == AIR_SWITCH && f->switches && b->target < f->nswitches) {
      const AirSwitch *sw = &f->switches[b->target];
      if (sw->default_block < nb && !reach[sw->default_block]) {
        reach[sw->default_block] = 1;
        q[tail++] = sw->default_block;
      }
      for (unsigned j = 0; j < sw->count; j++) {
        unsigned tb = f->switch_cases[sw->start + j].block;
        if (tb < nb && !reach[tb]) { reach[tb] = 1; q[tail++] = tb; }
      }
    }
  }
  free(q);
  if (tail == nb) { free(reach); return NULL; }
  return reach;
}

/* Pre-prologue fast-return shrink-wrap: when block[0] is a side-effect-free
 * early-return guard on an incoming SysV register argument (e.g. `if (!r) return 1;`),
 * emit a frameless 3-insn check before pushing callee-saved registers or allocating
 * the stack frame. Leaves normal block[0] and all fixups untouched. */
static int x64_trace_entry_arg(const AirFunction *f, const X64Layout *L,
                               const AirBlock *b0, unsigned id,
                               unsigned *arg_p_out, unsigned *width_out,
                               int *is_sext_out) {
  unsigned w = 8;
  int sext = 0;
  for (unsigned hop = 0; hop < 8 && id >= b0->start && id < b0->end; hop++) {
    const AirValue *v = &f->v[id];
    if (v->op == AIR_COPY) { id = v->a; continue; }
    if (v->op == AIR_ZEXT && v->aux == 4) {
      if (w == 8) { w = 4; sext = 0; }
      id = v->a; continue;
    }
    if (v->op == AIR_SEXT && v->aux == 4) {
      if (w == 8) { w = 4; sext = 1; }
      id = v->a; continue;
    }
    if (v->op == AIR_VGET) {
      unsigned found = UINT32_MAX;
      for (unsigned j = id; j-- > b0->start;)
        if (f->v[j].op == AIR_VSET && f->v[j].imm == v->imm) { found = f->v[j].a; break; }
      if (found == UINT32_MAX) return 0;
      id = found; continue;
    }
    if (v->op == AIR_ARG && v->imm < 6 && L->arg_is_reg[v->imm] &&
        !f->param_f64[v->imm] && !air_x64_vec_arg_bytes(f->param_f64[v->imm])) {
      *arg_p_out = (unsigned)v->imm;
      *width_out = w;
      *is_sext_out = sext;
      return 1;
    }
    return 0;
  }
  return 0;
}

static int x64_entry_fast_ret_target(const AirFunction *f, const X64Layout *L,
                                     unsigned blk, int *is_imm_out, uint64_t *imm_out,
                                     unsigned *arg_p_out, unsigned *arg_w_out, int *arg_sext_out) {
  const AirBlock *b0 = &f->block[0];
  for (unsigned hop = 0; hop < 8 && blk < f->nb; hop++) {
    const AirBlock *tb = &f->block[blk];
    if (tb->start == tb->end && tb->exit == AIR_JMP && tb->target < f->nb && tb->target != blk) {
      blk = tb->target; continue;
    }
    if (tb->exit != AIR_RET) return 0;
    for (unsigned j = tb->start; j < tb->end; j++) {
      AirOp op = f->v[j].op;
      if (op != AIR_IMM && op != AIR_COPY && op != AIR_NOP && op != AIR_VGET &&
          op != AIR_ZEXT && op != AIR_SEXT)
        return 0;
    }
    unsigned rid = tb->result;
    if (rid < tb->start || rid >= tb->end) return 0;
    const AirValue *rv = &f->v[rid];
    if (air_is_float_type(rv->type) || rv->type == AIR_SVEC) return 0;
    if (rv->op == AIR_IMM && rv->symbol_kind == AIR_SYMBOL_NONE &&
        ((int64_t)rv->imm >= INT32_MIN && (int64_t)rv->imm <= INT32_MAX ||
         rv->imm <= UINT32_MAX)) {
      *is_imm_out = 1; *imm_out = rv->imm;
      return 1;
    }
    if (rv->op == AIR_VGET) {
      unsigned found = UINT32_MAX;
      for (unsigned j = b0->end; j-- > b0->start;)
        if (f->v[j].op == AIR_VSET && f->v[j].imm == rv->imm) { found = f->v[j].a; break; }
      if (found != UINT32_MAX &&
          x64_trace_entry_arg(f, L, b0, found, arg_p_out, arg_w_out, arg_sext_out)) {
        *is_imm_out = 0;
        return 1;
      }
    }
    return 0;
  }
  return 0;
}

static void x64_emit_entry_fast_guard(X64Stream *s, const AirFunction *f, const X64Layout *L) {
#if AIR_X64_WIN64
  (void)s; (void)f; (void)L;
#else
  if (!f->heavy_opt || !f->is_aot) return;
  if (L->leaf_noframe || (L->n_saved_gprs == 0 && L->frame_sub <= 0)) return;
  if (air_function_feature_enabled(f, AIR_OPT_FEATURE_X64_KEEP_FRAME_CHAIN) ||
      f->x64_cfi || (f->x64_debug && !(L->holes && L->holes->residency)) || f->extra_frame || f->has_setjmp ||
      f->x64_gnu_setjmp || f->nasms || f->npins || f->is_vararg ||
      f->x64_realign_rsp || L->classic_pop || L->abi.explicit_profile ||
      f->c_preserve_none == 2 || f->nb < 2 || f->block[0].exit != AIR_JNZ ||
      f->sysv_ret_abi || f->ret_f64)
    return;
  /* Ensure block[0] is never a jump target. */
  for (unsigned k = 0; k < f->nb; k++) {
    const AirBlock *bk = &f->block[k];
    if (air_block_targets_entry(bk, k)) return;
    if (bk->exit == AIR_SWITCH && f->switches && bk->target < f->nswitches) {
      const AirSwitch *sw = &f->switches[bk->target];
      if (sw->default_block == 0) return;
      for (unsigned ci = 0; ci < sw->count; ci++)
        if (f->switch_cases[sw->start + ci].block == 0) return;
    }
    if (bk->exit == AIR_JMPI) return;
  }
  const AirBlock *b0 = &f->block[0];
  /* Verify block[0] has no side effects or trapping memory loads before JNZ. */
  for (unsigned j = b0->start; j < b0->end; j++) {
    AirOp op = f->v[j].op;
    switch (op) {
    case AIR_ARG: case AIR_IMM: case AIR_COPY: case AIR_NOP:
    case AIR_ZEXT: case AIR_SEXT: case AIR_ZERO: case AIR_ICMP:
    case AIR_VGET: case AIR_VSET: case AIR_FRAME_ADDR: case AIR_DATA_ADDR:
      break;
    default:
      return;
    }
  }
  int is_imm = 0, arg_sext = 0, ret_on_true = 0;
  uint64_t ret_imm = 0;
  unsigned ret_arg_p = 0, ret_arg_w = 8;
  unsigned b0_ft = air_jnz_false(b0, 0);
  if (b0_ft >= f->nb || b0->target == b0_ft) return;
  if (x64_entry_fast_ret_target(f, L, b0->target, &is_imm, &ret_imm,
                                &ret_arg_p, &ret_arg_w, &arg_sext)) {
    ret_on_true = 1;
  } else if (x64_entry_fast_ret_target(f, L, b0_ft, &is_imm, &ret_imm,
                                       &ret_arg_p, &ret_arg_w, &arg_sext)) {
    ret_on_true = 0;
  } else {
    return;
  }
  unsigned cid = b0->result;
  if (cid < b0->start || cid >= b0->end) return;
  const AirValue *cv = &f->v[cid];
  unsigned arg_p = 0, cmp_w = 8;
  int cmp_sext = 0, is_test = 0;
  int32_t cmp_imm = 0;
  unsigned cc_true = 0;
  if (cv->op == AIR_ZERO) {
    if (!x64_trace_entry_arg(f, L, b0, cv->a, &arg_p, &cmp_w, &cmp_sext)) return;
    is_test = 1; cc_true = 0x4u /* je */;
  } else if (cv->op == AIR_ICMP) {
    unsigned lhs = cv->a, rhs = cv->b;
    AirCc acc = (AirCc)cv->aux;
    if (rhs < b0->start || rhs >= b0->end || f->v[rhs].op != AIR_IMM) return;
    int64_t iv = (int64_t)f->v[rhs].imm;
    if (iv < INT32_MIN || iv > INT32_MAX) return;
    if (!x64_trace_entry_arg(f, L, b0, lhs, &arg_p, &cmp_w, &cmp_sext)) return;
    if (cmp_w == 4) {
      int eq_ne = (acc == AIR_CC_EQ || acc == AIR_CC_NE);
      int uns_ok = !cmp_sext && iv >= 0 && (acc == AIR_CC_ULT || acc == AIR_CC_ULE ||
                                            acc == AIR_CC_UGT || acc == AIR_CC_UGE);
      int sgn_ok = cmp_sext && (acc == AIR_CC_SLT || acc == AIR_CC_SLE ||
                                acc == AIR_CC_SGT || acc == AIR_CC_SGE);
      if (!eq_ne && !uns_ok && !sgn_ok) return;
    }
    cmp_imm = (int32_t)iv;
    is_test = (cmp_imm == 0 && (acc == AIR_CC_EQ || acc == AIR_CC_NE));
    cc_true = x64_cc_from_air(acc);
  } else {
    if (!x64_trace_entry_arg(f, L, b0, cid, &arg_p, &cmp_w, &cmp_sext)) return;
    is_test = 1; cc_true = 0x5u /* jne */;
  }
  unsigned reg = (unsigned)L->abi.int_args[arg_p];
  unsigned cc_ret = ret_on_true ? cc_true : (cc_true ^ 1u);
  if (is_test) {
    x64_put_rex_opt(s, cmp_w == 8, reg, 0, reg);
    x64_put(s, 0x85, 1); /* test reg, reg */
    x64_put(s, x64_modrm(reg, reg), 1);
  } else {
    x64_alu_imm_width(s, 7 /* cmp */, reg, cmp_imm, cmp_w == 8);
  }
  x64_put(s, (uint8_t)(0x70u | (cc_ret ^ 1u)), 1); /* j!cc_ret rel8 */
  unsigned patch = s->len;
  x64_put(s, 0, 1);
  if (is_imm) {
    if (ret_imm == 0) x64_zero(s, 0);
    else x64_imm(s, 0, ret_imm);
  } else {
    unsigned sr = (unsigned)L->abi.int_args[ret_arg_p];
    if (ret_arg_w == 4 && !arg_sext) x64_zext(s, 0, sr, 4);
    else if (ret_arg_w == 4 && arg_sext) x64_sext(s, 0, sr, 4);
    else x64_mov(s, 0, sr);
  }
  x64_ret(s);
  if (!s->failed && patch < s->len)
    s->bytes[patch] = (uint8_t)(s->len - (patch + 1u));
#endif
}

static int x64_generate_mode_impl(AirFunction *f, const AirAllocation *a,
                                  X64Layout *L, AirOffsets *off, X64Stream *s,
                                  int keep_value_offsets, X64GenScratch *sc) {
  int forward_calls = !AIR_X64_WIN64 && f->is_aot && f->ncalls && !keep_value_offsets &&
      L->holes && L->holes->residency && !L->abi.explicit_profile && L->tmp0 == 0 &&
      !f->nasms && !f->npins && !f->has_setjmp && !f->x64_gnu_setjmp &&
      !f->x64_debug && !f->x64_cfi &&
      air_function_feature_enabled(f, AIR_OPT_FEATURE_X64_ABI_TRANSFER);
  int combine_zext32 = !AIR_X64_WIN64 && f->is_aot && !keep_value_offsets &&
      air_function_feature_enabled(f, AIR_OPT_FEATURE_X64_ZEXT32) &&
      !f->nasms && !f->npins && !f->has_setjmp && !f->x64_gnu_setjmp &&
      (!f->x64_debug || (L->holes && L->holes->residency)) && !f->x64_cfi && !L->abi.explicit_profile;
  /* Resolve the feature request once at generation entry, not during
   * individual paired emissions. Keep the expensive register proof lazy. */
  int pair_keep_x = (!AIR_X64_WIN64 && f->is_aot &&
      (f->x64_opt_flags & AIR_X64_OPT_AGGRESSIVE_AOT) &&
      air_function_pair_keep_x_enabled(f)) ? -2 : -1;
  X64FpPool fp_pool;
  fp_pool.count = fp_pool.refs = 0;
  L->remat_off = off;
  sc->rbp_cache.end = UINT_MAX;
  L->rbp_cache = L->opaque_asm ? NULL : &sc->rbp_cache;
  L->redir_val = UINT32_MAX;
  L->redir_reg = 0;
  if (keep_value_offsets && f->nv > off->vcap) {
    unsigned nc = f->nv < 256 ? 256 : f->nv * 2;
    free(off->value);
    off->value = (unsigned *)malloc(nc * sizeof *off->value);
    if (!off->value) return 0;
    off->vcap = nc;
  }
  if (f->nb > off->bcap) {
    unsigned nc = f->nb < 64 ? 64 : f->nb * 2;
    free(off->end);
    free(off->block);
    off->end = (unsigned *)malloc(nc * sizeof *off->end);
    off->block = (unsigned *)malloc(nc * sizeof *off->block);
    if (!off->end || !off->block) return 0;
    off->bcap = nc;
  }
  off->nblob_refs = 0;
  off->nladdr_refs = 0;
  s->len = 0;
  s->failed = 0;

  /* ---- Block layout ----
   * Default: PGO hot-trace ordering from measured block counts, identity
   * otherwise. AIR_X64_OPT_ICACHE_LAYOUT replaces that with the i-cache
   * planner (chains, cold sinking, loop-header alignment); off, nothing
   * below changes for non-AOT callers. For AOT -O2/-O3 functions where
   * icache layout is not active or declined (e.g. -O2, switches, computed
   * goto with closed ELF labels), fall back to the zero-padding guard/cold
   * layout so hot traces fall through and cold deopt blocks sink out of line. */
  int icache_on = (f->x64_opt_flags & AIR_X64_OPT_ICACHE_LAYOUT) != 0;
  unsigned *pgo_order = NULL;
  int source_order = 0;
  unsigned icache_bias = 0;
  int bucket=0;
  int closed_labels_ok = 0;
  if (f->nasms && !L->opaque_asm) {
    sc->label_dest = (unsigned *)calloc(f->nb, sizeof *sc->label_dest);
    if (sc->label_dest && x64_collect_elf_labels(f, sc->label_dest)) {
      closed_labels_ok = 1;
    } else {
      free(sc->label_dest);
      sc->label_dest = NULL;
    }
  }
  if (f->is_aot && !keep_value_offsets && !f->has_setjmp && !f->x64_gnu_setjmp &&
      (!f->x64_debug || (L->holes && L->holes->residency)) &&
      (!f->nasms || closed_labels_ok)) {
    sc->reach = x64_compute_reachable_blocks(f, sc->label_dest);
  }
  if (air_function_feature_enabled(f,AIR_OPT_FEATURE_X64_BUCKET_LAYOUT)) {
    /* Independent typed producer witness. On accepted layout use the same
     * ownership and weight path as the existing icache planner. On veto keep
     * independently selected legacy/PGO/source-only behavior untouched. */
    unsigned align=f->x64_icache_entry_align;
    int eligible=!AIR_X64_WIN64&&!L->abi.explicit_profile&&align&&align<=64&&!(align&(align-1));
    for(unsigned k=0;eligible&&k<f->nb;k++)
      if(f->block[k].exit==AIR_JNZ&&a->spill[f->block[k].result]==AIR_MASKED_BRANCH_FUSED)
        eligible=0;
    if(eligible&&air_x64_bucket_plan_build(f,&sc->icache)){
      bucket=1;icache_on=1;pgo_order=sc->icache.order;
    }
  }
  if(bucket) {
    /* No padding or old-policy retry after admission. */
  } else if (icache_on) {
    AirX64IcacheTuning t = x64_icache_tuning(f);
    unsigned align = t.align_plus1 ? t.align_plus1 - 1u : 6u;
    icache_bias = t.pad;
    clock_t plan_start = air_x64_phase_begin();
    if (air_x64_icache_plan_build_mode(f, align, &sc->icache, f->x64_opt_stats != NULL))
      pgo_order = sc->icache.order;
    air_x64_phase_end(plan_start, "icache-plan", NULL, f->nb, f->nv,
                      sc->icache.loop_headers, pgo_order != NULL);
  } else {
    pgo_order = x64_pgo_block_order(f);
    if(!pgo_order){pgo_order=x64_source_block_order(f);source_order=pgo_order!=NULL;}
    sc->owned_order = pgo_order;
  }
  if (!pgo_order && f->is_aot &&
      (f->x64_opt_flags & (AIR_X64_OPT_GLOBAL_REGALLOC | AIR_X64_OPT_REMAT)) &&
      !keep_value_offsets && !f->has_setjmp && !f->x64_gnu_setjmp &&
      (!f->x64_debug || (L->holes && L->holes->residency)) &&
      (!f->nasms || closed_labels_ok)) {
    if (air_x64_guard_layout_build(f, sc->label_dest, &sc->owned_order, &sc->guard_switch_end))
      pgo_order = sc->owned_order;
  }
  unsigned *sw_end_arr = sc->icache.switch_end ? sc->icache.switch_end : sc->guard_switch_end;
  if (pgo_order && f->x64_opt_stats) {
    for (unsigned i = 0; i < f->nb; i++)
      if(pgo_order[i]!=i){
        if(source_order)f->x64_opt_stats->source_blocks_moved++;
        else f->x64_opt_stats->pgo_blocks_moved++;
      }
    if (icache_on && sc->icache.order) {
      f->x64_opt_stats->icache_fallthroughs = sc->icache.fallthroughs;
      f->x64_opt_stats->icache_fallthroughs_before = sc->icache.fallthroughs_before;
      f->x64_opt_stats->icache_line_cost = sc->icache.line_cost;
      f->x64_opt_stats->icache_line_cost_before = sc->icache.line_cost_before;
      f->x64_opt_stats->icache_btb = sc->icache.btb_conflicts;
      f->x64_opt_stats->icache_btb_before = sc->icache.btb_conflicts_before;
      f->x64_opt_stats->icache_btb_moves = sc->icache.btb_moves;
    }
  }
  /* The hottest aligned header is the only one that receives the
   * experimental phase bias. */
  unsigned icache_bias_block = UINT32_MAX;
  if (icache_on && sc->icache.align_log2 && sc->icache.weight) {
    double best = -1;
    for (unsigned k = 0; k < f->nb; k++)
      if (sc->icache.align_log2[k] && sc->icache.weight[k] > best) {
        best = sc->icache.weight[k];
        icache_bias_block = k;
      }
  }
  X64PgoFixup fix_stack[256];
  X64PgoFixup *pgo_fix = f->nb <= 128u
      ? fix_stack
      : (sc->heap_fix = (X64PgoFixup *)malloc((size_t)f->nb * 2u * sizeof *pgo_fix));
  unsigned pgo_nfix = 0;
  if (!pgo_fix) return 0;


  /* ---- Shrink-wrapping plan ---- */
  uint8_t sw_prefix[512];
  unsigned sw_slow_entry = UINT32_MAX;
  int sw_active = x64_plan_shrink_wrap(f, a, L, sw_prefix, &sw_slow_entry);

  x64_cfi_emit(f,L,SIZE_MAX,0,0);
  x64_debug_emit(f,L,SIZE_MAX,0);
  /* ---- Prologue ---- */
  if (!x64_ensure(s, 384 + 9 * (unsigned)__builtin_popcount(L->scalar_home_mask))) return 0;
  int pn_entry = 0;
  if (f->c_preserve_none == 2) {
    if (AIR_X64_WIN64 || f->argc > 6) return 0;
    pn_entry = x64_pn_entry(s, f, a, L);
    if (!pn_entry)
      for (unsigned j = f->argc; j-- > 0;)
        x64_mov(s, (unsigned)L->abi.int_args[j], (unsigned)x64_pn_args[j]);
  }
  if (!sw_active) {
    x64_emit_entry_fast_guard(s, f, L);
    x64_emit_prologue(s, f, L);
  }
#if !AIR_X64_WIN64
  /* Keep RBP at the actual entry frame so incoming arguments, return PC,
     and callee saves retain their ABI offsets. The outgoing region starts
     at the new RSP and can move downward by up to eight bytes, away from
     fixed locals and spills. Calls and dynamic allocations retain 16B
     alignment even when this function entered from an 8B-only caller. */
  if(!L->leaf_noframe&&f->x64_realign_rsp)x64_alu_imm32(s,4 /* and */,4,-16);
#endif
  /* Outgoing over-aligned MEMORY arguments (or an explicit ABI profile)
   * strengthen the call-site RSP promise, not our incoming alignment.
   * Keep the original RBP/CFA for incoming arguments, locals and unwind. */
  if (!L->leaf_noframe && L->out_align > 16)
    x64_alu_imm32(s, 4 /* and */, 4 /* rsp */, -(int32_t)L->out_align);
  for (unsigned bits = L->scalar_home_mask; bits; bits &= bits-1) {
    unsigned bit = (unsigned)__builtin_ctz(bits);
    int d = x64_scalar_home_disp(L, bit);
    if (bit < 16) x64_store_mem(s, 5 /* rbp */, d, bit, 8);
    else x64_movsd_store(s, 5 /* rbp */, d, bit-16);
  }
  for (int p = 0; p < f->npins; p++) {
    x64_store_mem(s, 5 /* rbp */, x64_pin_disp(L, p), (unsigned)f->pin_regs[p], 8);
  }
  for (int i = 0; i < L->n_saved_xmms; i++) {
    x64_movdqu_ldst(s, (unsigned)L->saved_xmm_list[i], 5 /* rbp */,
                    L->saved_xmm_base_disp + i * 16, 1 /* store */);
  }

#if !AIR_X64_WIN64
  if(L->va_base_disp) {
    for(unsigned j=L->va_gp;j<L->abi.n_int_args;j++)
      x64_store_mem(s,5,L->va_base_disp+(int)(j*8),(unsigned)L->abi.int_args[j],8);
  }
  for(unsigned j=0;j<x64_abi.n_arg_xmms;j++)if(L->xmm_arg_home[j]){
    if((L->ymm_arg_mask|L->zmm_arg_mask)&(1u<<j)){
      int width=(L->zmm_arg_mask&(1u<<j))?64:32;
      unsigned tmp=L->tmp0;
      x64_lea_disp(s,tmp,5,L->xmm_arg_home[j]+width-1);
      x64_alu_imm32(s,4 /* and */,tmp,-width);
      if(width==64)x64_zmm_store(s,j,tmp,0);else x64_ymm_store(s,j,tmp,0);
    }else x64_movdqu_ldst(s,j,5,L->xmm_arg_home[j],1);
  }
  if(L->va_base_disp) {
    /* Saving all remaining SSE slots is valid even when AL is zero. It
       avoids a branch and captures the entire 128-bit register image. */
    for(unsigned j=L->va_sse;!f->x64_no_sse && j<8;j++){
      x64_put(s,0x110f,2); /* movups [rbp+disp], xmmj */
      x64_mem_disp(s,j,5,L->va_base_disp+48+(int)(j*16));
    }
  }
#endif

  int cmp_copy_pins_ok = -1;
  static int icache_sel_trace = -1;
  if (icache_sel_trace < 0)
    icache_sel_trace = getenv("AIR_X64_ICACHE_SELECTIVE_TRACE") != NULL;

  /* Track 256-bit AVX2 YMM usage to insert vzeroupper on exits from YMM
   * blocks/ops before legacy SSE instructions, calls, or returns. Never emits
   * vzeroupper inside a pure YMM vector loop, and never emits mid-function
   * vzeroupper when a 256-bit AirVar lives in a YMM register across blocks. */
  uint64_t ymm_blk_bits[64] = {0}, vzu_blk_bits[64] = {0};
  int fn_has_ymm = 0, fn_has_v256_var = 0;
  for (unsigned v = 0; v < f->nvars; v++) {
    if (air_var_vec_bytes(&f->vars[v]) >= 32u && a->var_reg[v] >= 0) {
      fn_has_v256_var = 1;
      break;
    }
  }
  if ((f->target_features & (AIR_FEATURE_AVX2 | AIR_FEATURE_AVX512F)) && !f->x64_no_sse) {
    for (unsigned bk = 0; bk < f->nb; bk++) {
      const AirBlock *bb = &f->block[bk];
      for (unsigned vi = bb->start; vi < bb->end; vi++) {
        if (a->last[vi] && x64_op_uses_ymm(f, &f->v[vi])) {
          fn_has_ymm = 1;
          if (bk < 4096) ymm_blk_bits[bk >> 6] |= UINT64_C(1) << (bk & 63u);
          break;
        }
      }
    }
  }
  /* Emit VEX.128 for all scalar/128-bit FP ops whenever the function touches
   * YMM/ZMM state (or -march enables AVX), eliminating legacy AVX-SSE stalls
   * so vzeroupper is only required at ABI boundaries (AIR_CALL / AIR_ASM / AIR_RET). */
  s->use_vex_sse = (uint8_t)((f->use_avx || fn_has_ymm) && !f->x64_no_sse);
  if (fn_has_ymm && !s->use_vex_sse && !fn_has_v256_var && f->nb <= 4096) {
      for (unsigned bk = 0; bk < f->nb; bk++) {
        if (!(ymm_blk_bits[bk >> 6] & (UINT64_C(1) << (bk & 63u)))) continue;
        const AirBlock *bb = &f->block[bk];
        unsigned succs[2];
        unsigned ns = 0;
        if (bb->exit == AIR_NEXT && bk + 1 < f->nb) succs[ns++] = bk + 1;
        else if (bb->exit == AIR_JMP && bb->target < f->nb) succs[ns++] = bb->target;
        else if (bb->exit == AIR_JNZ) {
          unsigned ft = air_jnz_false(bb, bk);
          if (ft < f->nb) succs[ns++] = ft;
          if (bb->target < f->nb) succs[ns++] = bb->target;
        } else if (bb->exit == AIR_SWITCH && f->switches && bb->target < f->nswitches) {
          const AirSwitch *sw = &f->switches[bb->target];
          if (sw->default_block < f->nb &&
              !(ymm_blk_bits[sw->default_block >> 6] & (UINT64_C(1) << (sw->default_block & 63u))))
            vzu_blk_bits[sw->default_block >> 6] |= UINT64_C(1) << (sw->default_block & 63u);
          for (unsigned ci = 0; ci < sw->count; ci++) {
            unsigned tb = f->switch_cases[sw->start + ci].block;
            if (tb < f->nb && !(ymm_blk_bits[tb >> 6] & (UINT64_C(1) << (tb & 63u))))
              vzu_blk_bits[tb >> 6] |= UINT64_C(1) << (tb & 63u);
          }
        }
        for (unsigned si = 0; si < ns; si++) {
          unsigned su = succs[si];
          if (!(ymm_blk_bits[su >> 6] & (UINT64_C(1) << (su & 63u))))
            vzu_blk_bits[su >> 6] |= UINT64_C(1) << (su & 63u);
        }
      }
  }
  if (f->nvars && !f->has_setjmp && !f->x64_gnu_setjmp &&
      (f->x64_opt_flags & (AIR_X64_OPT_GLOBAL_REGALLOC | AIR_X64_OPT_REMAT))) {
    sc->var_zext = (uint8_t *)calloc(f->nvars, 1);
    sc->var_sext = (uint8_t *)calloc(f->nvars, 1);
    if (sc->var_zext && sc->var_sext) {
      for (unsigned vi = 0; vi < f->nv; vi++) {
        const AirValue *vv = &f->v[vi];
        if (vv->op != AIR_VSET || vv->imm >= f->nvars) continue;
        unsigned vid = (unsigned)vv->imm;
        uint8_t zb = 8, sb = 8;
        if (!vv->aux && air_int_width(f->vars[vid].type)) {
          if (x64_val_already_zext(f, vv->a, 1)) zb = 1;
          else if (x64_val_already_zext(f, vv->a, 2)) zb = 2;
          else if (x64_val_already_zext(f, vv->a, 4)) zb = 4;
          if (x64_val_already_sext(f, vv->a, 1)) sb = 1;
          else if (x64_val_already_sext(f, vv->a, 2)) sb = 2;
          else if (x64_val_already_sext(f, vv->a, 4)) sb = 4;
        }
        if (zb > sc->var_zext[vid]) sc->var_zext[vid] = zb;
        if (sb > sc->var_sext[vid]) sc->var_sext[vid] = sb;
      }
      for (unsigned vid = 0; vid < f->nvars; vid++) {
        if (!sc->var_zext[vid]) sc->var_zext[vid] = 8;
        if (!sc->var_sext[vid]) sc->var_sext[vid] = 8;
      }
    }
  }

  /* ---- Blocks ---- */
  /* First ordinary return emits the epilogue; later ones jump to it. */
  unsigned shared_epilogue = UINT32_MAX, shared_epilogue_bytes = 0;
  int shared_fixup_overflow = 0;
  unsigned icache_pad_spent = 0;
  int prev_fell_through = 1;
  for (unsigned pos = 0; pos < f->nb; pos++) {
    unsigned k = pgo_order ? pgo_order[pos] : pos;
    if (sc->reach && !sc->reach[k]) {
      off->block[k] = s->len;
      off->end[k] = s->len;
      continue;
    }
    unsigned next_k = UINT32_MAX;
    for (unsigned npos = pos + 1; npos < f->nb; npos++) {
      unsigned cand = pgo_order ? pgo_order[npos] : npos;
      if (!sc->reach || sc->reach[cand]) { next_k = cand; break; }
    }
    const AirBlock *b = &f->block[k];
    /* The planner uses the same padding decision with estimated offsets; the
     * emitter knows this exact function-relative offset. */
    if (icache_on && pos && sc->icache.align_log2 && sc->icache.align_log2[k]) {
      unsigned prev = pgo_order ? pgo_order[pos-1] : pos-1;
      unsigned size = sc->icache.loop_bytes ? sc->icache.loop_bytes[k] : 0;
      int cold=prev_fell_through && sc->icache.cold_entry_pred && sc->icache.cold_entry_pred[k]==prev && !icache_bias;
      unsigned pad = air_x64_icache_header_pad_policy(f,prev_fell_through?prev:UINT32_MAX,k,s->len,sc->icache.align_log2[k],
                                                     size,icache_pad_spent,cold);
      if (cold && pad && icache_sel_trace)
        fprintf(stderr,"ICACHE_COLD16 block=%u pred=%u off=%u pad=%u loop_bytes=%u\n",
                k,prev,(unsigned)s->len,pad,size);
      /* The phase bias is emitted after alignment on purpose: it shifts the
       * header away from the boundary again to reproduce the placement
       * sensitivity measurements. Zero in normal use. */
      unsigned bias = k == icache_bias_block ? icache_bias : 0;
      /* Pad only where it buys a 64B line boundary for the loop: with the
       * estimate the loop then spans fewer lines than it would starting at
       * the current offset. Otherwise the NOPs only grow the hot section. */
      if (pad) {
        if (pad > 8 && (sc->icache.align_log2[k] & AIR_X64_ICACHE_SELECTIVE16_REQUEST) &&
            (f->x64_opt_flags & AIR_X64_OPT_ICACHE_SELECTIVE16) &&
            icache_sel_trace)
          fprintf(stderr,"ICACHE_SELECTIVE16 block=%u off=%u pad=%u loop_bytes=%u\n",
                  k,(unsigned)s->len,pad,size);
        if (!x64_ensure(s, pad + bias)) return 0;
        x64_pad_nops(s, pad);
        x64_pad_nops(s, bias);
        if (f->x64_opt_flags & AIR_X64_OPT_ICACHE_ELF_ENTRY) icache_pad_spent += pad;
        if (f->x64_opt_stats) {
          f->x64_opt_stats->icache_aligned++;
          f->x64_opt_stats->icache_pad_bytes += pad + bias;
        }
      }
    }
    off->block[k] = s->len;
    if (sw_active && k == sw_slow_entry) {
      if (!x64_ensure(s, 128)) return 0;
      x64_emit_prologue(s, f, L);
    }
    if (fn_has_ymm && k < 4096 &&
        (vzu_blk_bits[k >> 6] & (UINT64_C(1) << (k & 63u)))) {
      if (!x64_ensure(s, 16)) return 0;
      x64_vzeroupper(s);
    }
    if(f->x64_cfi&&pos&&!L->leaf_noframe){
      x64_cfi_emit(f,L,s->len,-3,0);x64_cfi_emit(f,L,s->len,5,-16);
      for(int i=0;i<L->n_saved_gprs;i++)x64_cfi_emit(f,L,s->len,L->saved_gpr_list[i],-24-i*8);
    }
    if(L->holes&&L->holes->residency&&!x64_region_emit(s,L,k,1))return 0;
    int ymm_dirty = 0;
    int zf_val = -1;
    int cmp_val = -1; /* last AIR_ICMP whose full EFLAGS (CMP/TEST) are live */
    int tail_returned = 0, abi_return_live = 0;

    /* Check if block ends with JNZ of a single-use ICMP that is the last live
     * instruction in the block (so its operands cannot be clobbered before exit). */
    unsigned fp_choice = UINT32_MAX;
    int fused_cmp = -1, flags_copy = -1;
    unsigned fp_branch_cc = 0, flags_copy_cc = 0;
    if (b->exit == AIR_JNZ) {
      unsigned cid = b->result;
      if (cid >= b->start && cid < b->end &&
          (f->v[cid].op == AIR_ICMP || f->v[cid].op == AIR_ZERO) &&
          (a->last[cid] == b->end + 1 || a->spill[cid]==AIR_CMP_SELECT_FUSED)) {
        fused_cmp=x64_terminal_cmp(f,a,b);
        if(fused_cmp<0 && f->v[cid].op == AIR_ICMP)flags_copy = x64_cmp_var_copy(f, a, b, cid, &cmp_copy_pins_ok);
      }
    }

    unsigned exit_call = forward_calls ? x64_exit_call(f, a, L, k, fused_cmp) : UINT32_MAX;
    X64LowStoreSinks low_sinks={0};
    if(L->narrow_store_load)low_sinks=x64_store_only_loads(f,L,b);

    /* Adjacent indexed accesses can share a materialized literal base.
     * Track the emitted offset, not IR adjacency: dead address nodes emit
     * nothing, but any intervening instruction invalidates the scratch. */
    unsigned base_end = UINT_MAX, vec_mem_at = UINT_MAX, vec_base = 0;
    unsigned scalar_mem_at = UINT_MAX, zext32_at = UINT_MAX;
    unsigned skip_folded_ext = UINT32_MAX;
    unsigned skip_vset_id = UINT32_MAX;
    unsigned disp_ov_zext = UINT32_MAX, disp_ov_shr = UINT32_MAX, disp_ov_vset = UINT32_MAX;
    unsigned disp_ov_reg = 0;
    unsigned folded_tpoff_id = UINT32_MAX, folded_tpoff_use = UINT32_MAX;
    X64MemRmw active_rmw = {0};
    int active_rmw_valid = 0;
    X64MemOpnd scalar_mem = {0};
    uint64_t base_literal = 0;
    X64StoreLiteral store_literal = {.end=UINT_MAX};
    sc->rbp_cache.end = UINT_MAX;
    L->redir_val = UINT32_MAX;
    for (unsigned i = b->start; i < b->end; i++) {
      if (!x64_ensure(s, 512)) { return 0; }
      s->value_pos = i;
      unsigned pre_seg_len = s->len;
      if (!x64_run_seg_moves(s,f,a,L,i)) return 0;
      if (s->len != pre_seg_len) { zf_val = -1; cmp_val = -1; sc->rbp_cache.end = UINT_MAX; L->redir_val = UINT32_MAX; }
      const AirValue *v = &f->v[i];
      if (keep_value_offsets) off->value[i] = s->len;
      if (L->pair_return && b->exit == AIR_RET) continue;
      if(L->holes && L->holes->residency && L->holes->residency->trace>=3){
        const X64RaBinding *ra=L->holes->residency;
        int h=v->op==AIR_VSET||v->op==AIR_VGET?(int)v->imm:-1;
        fprintf(stderr,"ssa-emit off=%zx b=%u vi=%u op=%d args=%u,%u,%u imm=%lld id=%u r=%d s=%d last=%u skip=%u h=%d hid=%u hr=%d hs=%d\n",
          (size_t)s->len,k,i,(int)v->op,v->a,v->b,v->c,(long long)v->imm,ra->ids[i],a->reg[i],a->spill[i],a->last[i],ra->skip[i],h,
          h>=0?ra->var_ids[h]:0,h>=0?a->var_reg[h]:-1,h>=0?a->var_slot[h]:-1);
      }
      if ((L->holes && L->holes->residency && L->holes->residency->skip[i]) ||
          !a->last[i] || v->op == AIR_NOP || v->op == AIR_IMM ||
          a->spill[i] == AIR_FRAME_FOLDED || a->spill[i] == X64_REMAT) continue;
      if ((int)i == fused_cmp) continue;
      if (i == skip_folded_ext) { skip_folded_ext = UINT32_MAX; continue; }
      if (i == skip_vset_id) { skip_vset_id = UINT32_MAX; continue; }
      if (i == disp_ov_vset) { disp_ov_vset = UINT32_MAX; continue; }
      if (i == disp_ov_zext) {
        unsigned dst = a->reg[i] >= 0 ? (unsigned)a->reg[i] : L->tmp0;
        x64_zext(s, dst, disp_ov_reg, 1);
        x64_store_result_gpr(s, a, L, i, dst);
        disp_ov_zext = UINT32_MAX;
        zf_val = -1; cmp_val = -1;
        continue;
      }
      if (i == disp_ov_shr) {
        unsigned sh = (unsigned)f->v[v->b].imm;
        x64_shift_imm_width(s, 5 /* shr */, disp_ov_reg, (uint8_t)sh, 0 /* 32-bit */);
        disp_ov_shr = UINT32_MAX;
        zf_val = -1; cmp_val = -1;
        continue;
      }
      if (active_rmw_valid && i == active_rmw.op_id) continue;
      if ((v->op == AIR_SHL || v->op == AIR_SHR) &&
          a->last[i] > i + 1u && a->last[i] <= b->end) {
        unsigned rot_u = a->last[i] - 1u;
        unsigned rs1 = 0, rs2 = 0;
        if (x64_try_fold_rotate(f, a, L, b, rot_u, NULL, NULL, NULL, &rs1, &rs2) &&
            (rs1 == i || rs2 == i))
          continue;
      }

      if (L->scalar_fp_mem && (v->op == AIR_LOAD || v->op == AIR_VGET) &&
          x64_scalar_mem_rhs(f, a, L, b, i, &scalar_mem)) {
        scalar_mem_at = a->last[i] - 1;
        continue;
      }
      if (v->op == AIR_LOAD && !active_rmw_valid &&
          !air_mem_is_volatile(v) && !((unsigned)v->aux & 32u) &&
          (((unsigned)v->aux & 15u) == 4u || ((unsigned)v->aux & 15u) == 8u) &&
          a->last[i] > i + 1u && a->last[i] <= b->end) {
        unsigned op_cand = a->last[i] - 1u;
        AirOp cop = f->v[op_cand].op;
        if ((cop == AIR_ADD || cop == AIR_SUB || cop == AIR_AND ||
             cop == AIR_OR || cop == AIR_XOR) &&
            x64_try_fold_mem_rmw(f, a, L, b, k, i, op_cand,
                                 fused_cmp, flags_copy, fp_branch_cc, &active_rmw)) {
          active_rmw_valid = 1;
          continue;
        }
      }
      if (v->op == AIR_LOAD || (v->op == AIR_VGET && x64_vget_stack_disp(f, a, L, i, NULL))) {
        X64MemOpnd fold_chk;
        int folded = 0;
        unsigned last_i = a->last[i];
        if (last_i == b->end + 1u) {
          if (b->exit == AIR_JMPI &&
              x64_try_fold_mem_jmpi(f, a, L, b, k, &fold_chk) && fold_chk.load_id == i) {
            folded = 1;
          } else if (b->exit == AIR_JNZ && a->spill[b->result] == AIR_MASKED_BRANCH_FUSED &&
              x64_try_fold_mem_masked(f, a, L, b, k, &fold_chk) && fold_chk.load_id == i) {
            folded = 1;
          } else if (fused_cmp >= 0 && f->v[b->result].op == AIR_ZERO &&
                     x64_try_fold_mem_zero(f, a, L, b, k, f->v[b->result].a, (unsigned)fused_cmp, &fold_chk) &&
                     fold_chk.load_id == i) {
            folded = 1;
          } else if (fused_cmp >= 0 && f->v[b->result].op == AIR_ICMP &&
                     x64_try_fold_mem_alu_ex(f, a, L, b, k, (unsigned)fused_cmp, fused_cmp,
                                             sc->var_zext, sc->var_sext, &fold_chk) &&
                     fold_chk.load_id == i) {
            folded = 1;
          } else if (b->exit == AIR_JNZ && fused_cmp < 0 && flags_copy < 0 && !fp_branch_cc &&
                     a->spill[b->result] != AIR_MASKED_BRANCH_FUSED &&
                     x64_try_fold_mem_zero(f, a, L, b, k, b->result, b->end, &fold_chk) &&
                     fold_chk.load_id == i) {
            folded = 1;
          }
        } else if (last_i > i + 1u && last_i <= b->end) {
          unsigned c = last_i - 1u;
          if (x64_try_fold_mem_alu_ex(f, a, L, b, k, c, fused_cmp,
                                      sc->var_zext, sc->var_sext, &fold_chk) &&
              fold_chk.load_id == i) {
            folded = 1;
          } else if ((int)c == fused_cmp && f->v[c].op == AIR_ZERO &&
                     x64_try_fold_mem_zero(f, a, L, b, k, f->v[c].a, c, &fold_chk) &&
                     fold_chk.load_id == i) {
            folded = 1;
          } else if (f->v[c].op == AIR_ZEXT || f->v[c].op == AIR_SEXT || f->v[c].op == AIR_COPY) {
            unsigned lc = a->last[c];
            if (lc == b->end + 1u) {
              if (b->exit == AIR_JNZ && a->spill[b->result] == AIR_MASKED_BRANCH_FUSED &&
                  x64_try_fold_mem_masked(f, a, L, b, k, &fold_chk) &&
                  fold_chk.load_id == i && fold_chk.ext_id == c) {
                folded = 1;
              } else if (fused_cmp >= 0 && f->v[b->result].op == AIR_ZERO &&
                         x64_try_fold_mem_zero(f, a, L, b, k, f->v[b->result].a, (unsigned)fused_cmp, &fold_chk) &&
                         fold_chk.load_id == i && fold_chk.ext_id == c) {
                folded = 1;
              } else if (fused_cmp >= 0 && f->v[b->result].op == AIR_ICMP &&
                         x64_try_fold_mem_alu_ex(f, a, L, b, k, (unsigned)fused_cmp, fused_cmp,
                                                 sc->var_zext, sc->var_sext, &fold_chk) &&
                         fold_chk.load_id == i && fold_chk.ext_id == c) {
                folded = 1;
              } else if (b->exit == AIR_JNZ && fused_cmp < 0 && flags_copy < 0 && !fp_branch_cc &&
                         a->spill[b->result] != AIR_MASKED_BRANCH_FUSED &&
                         x64_try_fold_mem_zero(f, a, L, b, k, b->result, b->end, &fold_chk) &&
                         fold_chk.load_id == i && fold_chk.ext_id == c) {
                folded = 1;
              }
            } else if (lc > c + 1u && lc <= b->end) {
              unsigned c2 = lc - 1u;
              if (x64_try_fold_mem_alu_ex(f, a, L, b, k, c2, fused_cmp,
                                          sc->var_zext, sc->var_sext, &fold_chk) &&
                  fold_chk.load_id == i && fold_chk.ext_id == c) {
                folded = 1;
              } else if ((int)c2 == fused_cmp && f->v[c2].op == AIR_ZERO &&
                         x64_try_fold_mem_zero(f, a, L, b, k, f->v[c2].a, c2, &fold_chk) &&
                         fold_chk.load_id == i && fold_chk.ext_id == c) {
                folded = 1;
              }
            }
          }
        }
        if (folded) {
          if (fold_chk.ext_id != UINT32_MAX) skip_folded_ext = fold_chk.ext_id;
          continue;
        }
      }

      /* Save wide graph homes before vzeroupper invalidates their upper lanes. */
      if(L->graph_splits && v->op==AIR_CALL && !x64_graph_call_bridge(s,f,a,L,b,i,0)) return 0;
      int prev_zf = zf_val;
      int prev_cmp = cmp_val;
      zf_val = -1;
      cmp_val = -1;
      if (fn_has_ymm && (ymm_dirty || fn_has_v256_var || s->use_vex_sse) &&
          (v->op == AIR_CALL || v->op == AIR_RAW_ASM)) {
        /* Always clean upper YMM/ZMM state at ABI/inline-asm boundaries so
         * legacy SSE callers/callees never suffer AVX-SSE transition stalls. */
        x64_vzeroupper(s);
        ymm_dirty = 0;
      } else if (fn_has_ymm && !s->use_vex_sse && ymm_dirty &&
                 x64_op_uses_legacy_sse(f, v)) {
        int v256_live = fn_has_v256_var;
        if (!v256_live) {
          for (unsigned u = b->start; u < i; u++) {
            if (air_val_vec_bytes(&f->v[u]) >= 32u && a->last[u] > i && x64_reg_at(a,u,i) >= 0) {
              v256_live = 1;
              break;
            }
          }
        }
        if (!v256_live) {
          x64_vzeroupper(s);
          ymm_dirty = 0;
        }
      }

      unsigned debug_start=s->len;
      switch (v->op) {
      case AIR_ARG: {
        if (pn_entry) break;
        unsigned idx = (unsigned)v->imm;
        if(air_x64_vec_arg_bytes(f->param_f64[idx]) || (f->param_stack && f->param_stack[idx].size)) {
          unsigned dst=a->reg[i]>=0?(unsigned)a->reg[i]:L->tmp0;
          int d=L->arg_loc[idx];
          int width=L->arg_is_reg[idx]?(int)air_x64_vec_arg_bytes(f->param_f64[idx]):0;
          if(air_x64_vec_arg_bytes(f->param_f64[idx])&&L->arg_is_reg[idx])d=L->xmm_arg_home[d];
          x64_lea_disp(s,dst,5,width>16?d+width-1:d);
          if(width>16)x64_alu_imm32(s,4 /* and */,dst,-width);
          x64_store_result_gpr(s,a,L,i,dst);
        } else if (air_is_xmm_type(v->type)) {
          int ahome, aspill;
          x64_selected_home(s, a, L, i, 1, &ahome, &aspill);
          if (ahome < 0 && x64_spill_is_fp_gpr(aspill)) {
            unsigned gpr = x64_spill_fp_gpr(aspill);
            if (L->arg_is_reg[idx]) {
              x64_movq_f2i(s, gpr, (unsigned)L->arg_loc[idx], f->use_avx);
            } else {
              x64_load_mem(s, gpr, 5 /* rbp */, L->arg_loc[idx],
                           v->type == AIR_F32 ? 4 : 8, 0);
            }
          } else {
            unsigned dst = a->reg[i] >= 0 ? (unsigned)a->reg[i] : x64_xmm_tmp0;
            if (L->arg_is_reg[idx]) {
              if (dst != (unsigned)L->arg_loc[idx])
                x64_movapd(s, dst, (unsigned)L->arg_loc[idx]);
            } else {
              x64_movsd_load(s, dst, 5 /* rbp */, L->arg_loc[idx]);
            }
            x64_store_result_xmm(s, a, L, i, dst);
          }
        } else if (a->reg[i] >= 0) {
          unsigned dst = (unsigned)a->reg[i];
          if (L->arg_is_reg[idx]) {
            if (dst != (unsigned)L->arg_loc[idx])
              x64_mov(s, dst, (unsigned)L->arg_loc[idx]);
          } else {
            x64_load_mem(s, dst, 5 /* rbp */, L->arg_loc[idx], 8, 0);
          }
        } else if (a->spill[i] >= 0) {
          if (L->arg_is_reg[idx]) {
            x64_store_mem(s, 5 /* rbp */, x64_spill_disp(L, a->spill[i]),
                          (unsigned)L->arg_loc[idx], 8);
          } else {
            x64_load_mem(s, L->tmp0, 5 /* rbp */, L->arg_loc[idx], 8, 0);
            x64_store_mem(s, 5 /* rbp */, x64_spill_disp(L, a->spill[i]), L->tmp0, 8);
          }
        }
        break;
      }
      case AIR_COPY: {
        if (air_is_xmm_type(v->type)) {
          unsigned dst = a->reg[i] >= 0 ? (unsigned)a->reg[i] : x64_xmm_tmp0;
          unsigned src = x64_read_xmm(s, f, a, L, v->a, dst);
          if (v->type == AIR_SVEC) {
            unsigned vb = air_val_vec_bytes(v);
            x64_vec_mov(s, vb, dst, src);
            x64_store_result_vec(s, a, L, i, vb, dst);
          } else {
            x64_movapd(s, dst, src);
            x64_store_result_xmm(s, a, L, i, dst);
          }
        } else {
          unsigned dst = a->reg[i] >= 0 ? (unsigned)a->reg[i] : L->tmp0;
          unsigned src = x64_read_gpr(s, f, a, L, v->a, dst);
          AirType st = f->v[v->a].type;
          int noop_ext = 1;
          if (air_int_width(v->type) == 64 && air_int_width(st) == 32) {
            if (air_int_signed(st)) {
              if (!x64_val_phys_sext(f, sc->var_sext, v->a, 4)) {
                x64_sext(s, dst, src, 4);
                noop_ext = 0;
              }
            } else {
              if (!x64_val_phys_zext(f, sc->var_zext, v->a, 4)) {
                x64_zext(s, dst, src, 4);
                noop_ext = 0;
              }
            }
          }
          if (noop_ext && a->reg[i] < 0) {
            x64_store_result_gpr(s, a, L, i, src);
          } else {
            if (noop_ext) x64_mov(s, dst, src);
            x64_store_result_gpr(s, a, L, i, dst);
          }
        }
        break;
      }
      case AIR_VGET: {
        unsigned reload = L->reload_from ? L->reload_from[i] : 0;
        unsigned vid = (unsigned)v->imm;
        int vreg, vslot;
        x64_var_home(a, L, i, vid, &vreg, &vslot);
        if (air_is_xmm_type(v->type)) {
          unsigned dst = a->reg[i] >= 0 ? (unsigned)a->reg[i] : x64_xmm_tmp0;
          unsigned vb = air_var_vec_bytes(&f->vars[vid]);
          if (air_val_vec_bytes(v) > vb) vb = air_val_vec_bytes(v);
          if (reload) {
            if (dst != reload-1) x64_movapd(s, dst, reload-1);
          } else if (vreg >= 0) {
            if (vb)
              x64_vec_mov(s, vb, dst, (unsigned)vreg);
            else if (air_is_xmm_type(f->vars[vid].type))
              x64_movapd(s, dst, (unsigned)vreg);
            else
              x64_movq_i2f(s, dst, (unsigned)vreg, f->use_avx);
          } else if (x64_spill_is_fp_gpr(vslot)) {
            x64_movq_i2f(s, dst, x64_spill_fp_gpr(vslot), f->use_avx);
          } else if (f->vars[vid].type == AIR_SVEC) {
            x64_vec_load(s, air_var_vec_bytes(&f->vars[vid]), dst, 5 /* rbp */, x64_var_disp(L, vslot));
          } else {
            x64_movsd_load(s, dst, 5 /* rbp */, x64_var_disp(L, vslot));
          }
          if (v->type == AIR_SVEC) x64_store_result_vec(s, a, L, i, air_val_vec_bytes(v), dst);
          else x64_store_result_xmm(s, a, L, i, dst);
        } else {
          unsigned vset_r = 0;
          unsigned retarget_vs = x64_vset_retarget_home(s, f, a, L, b, i, flags_copy, sc->var_zext, sc->var_sext, &vset_r);
          int alu_redir = (retarget_vs == UINT32_MAX &&
                           x64_alu_retarget_home(s, f, a, L, b, i, flags_copy, sc->var_zext, sc->var_sext, &vset_r));
          unsigned dst = (retarget_vs != UINT32_MAX || alu_redir) ? vset_r
                       : (a->reg[i] >= 0 ? (unsigned)a->reg[i] : L->tmp0);
          if (reload) {
            x64_mov(s, dst, reload-1);
          } else if (vreg >= 0) {
            if (air_is_xmm_type(f->vars[vid].type)) {
              x64_movq_f2i(s, dst, (unsigned)vreg, f->use_avx);
            } else if (retarget_vs == UINT32_MAX && !alu_redir && a->reg[i] < 0) {
              x64_store_result_gpr(s, a, L, i, (unsigned)vreg);
              break;
            } else {
              x64_mov(s, dst, (unsigned)vreg);
            }
          } else if (x64_spill_is_fp_gpr(vslot)) {
            x64_mov(s, dst, x64_spill_fp_gpr(vslot));
          } else {
            int32_t vdisp = x64_var_disp(L, vslot);
            if (!L->leaf_noframe && L->rbp_cache && s->len == L->rbp_cache->end &&
                vdisp == L->rbp_cache->disp) {
              unsigned cached = L->rbp_cache->reg;
              x64_mov(s, dst, cached);
              if (dst != cached) L->rbp_cache->end = UINT_MAX;
            } else {
              unsigned pre_len = s->len;
              x64_load_mem(s, dst, 5 /* rbp */, vdisp, 8, 0);
              if (!L->leaf_noframe && L->rbp_cache && pre_len == L->rbp_cache->end &&
                  dst != L->rbp_cache->reg && vdisp != L->rbp_cache->disp)
                L->rbp_cache->end = s->len;
            }
          }
          if (retarget_vs != UINT32_MAX) skip_vset_id = retarget_vs;
          else if (alu_redir) { L->redir_val = i; L->redir_reg = dst; }
          else x64_store_result_gpr(s, a, L, i, dst);
        }
        break;
      }
      case AIR_VSET: {
        unsigned vid = (unsigned)v->imm;
        int vreg, vslot;
        x64_var_home(a, L, i, vid, &vreg, &vslot);
        if ((int)i == flags_copy) {
          unsigned src = (unsigned)x64_reg_at(a,v->a,s->value_pos);
          if (vreg >= 0) x64_mov(s, (unsigned)vreg, src);
          else x64_store_mem(s, 5 /* rbp */, x64_var_disp(L, vslot), src, 8);
          break;
        }
        if (air_is_xmm_type(f->vars[vid].type)) {
          if (vreg >= 0) {
            if (air_is_xmm_type(f->v[v->a].type)) {
              unsigned src = x64_read_xmm(s, f, a, L, v->a, (unsigned)vreg);
              if (f->vars[vid].type == AIR_SVEC)
                x64_vec_mov(s, air_var_vec_bytes(&f->vars[vid]), (unsigned)vreg, src);
              else
                x64_movapd(s, (unsigned)vreg, src);
            } else {
              unsigned src = x64_read_gpr(s, f, a, L, v->a, L->tmp0);
              x64_movq_i2f(s, (unsigned)vreg, src, f->use_avx);
            }
          } else if (x64_spill_is_fp_gpr(vslot)) {
            unsigned dgpr = x64_spill_fp_gpr(vslot);
            if (air_is_xmm_type(f->v[v->a].type)) {
              int sr, ssp;
              x64_selected_home(s, a, L, v->a, 0, &sr, &ssp);
              if (sr < 0 && x64_spill_is_fp_gpr(ssp)) {
                x64_mov(s, dgpr, x64_spill_fp_gpr(ssp));
              } else {
                unsigned src = x64_read_xmm(s, f, a, L, v->a, x64_xmm_tmp0);
                x64_movq_f2i(s, dgpr, src, f->use_avx);
              }
            } else {
              unsigned src = x64_read_gpr(s, f, a, L, v->a, dgpr);
              x64_mov(s, dgpr, src);
            }
          } else if (air_is_xmm_type(f->v[v->a].type)) {
            unsigned src = x64_read_xmm(s, f, a, L, v->a, x64_xmm_tmp0);
            if (f->vars[vid].type == AIR_SVEC)
              x64_vec_store(s, air_var_vec_bytes(&f->vars[vid]), src, 5 /* rbp */, x64_var_disp(L, vslot));
            else
              x64_movsd_store(s, 5 /* rbp */, x64_var_disp(L, vslot), src);
          } else if (f->vars[vid].type == AIR_SVEC) {
            s->failed = 1;
          } else {
            unsigned src = x64_read_gpr(s, f, a, L, v->a, L->tmp0);
            x64_store_mem(s, 5 /* rbp */, x64_var_disp(L, vslot), src, 8);
          }
        } else {
          if (vreg >= 0) {
            if (air_is_xmm_type(f->v[v->a].type)) {
              unsigned src = x64_read_xmm(s, f, a, L, v->a, x64_xmm_tmp0);
              x64_movq_f2i(s, (unsigned)vreg, src, f->use_avx);
            } else {
              unsigned src = x64_read_gpr(s, f, a, L, v->a, (unsigned)vreg);
              x64_mov(s, (unsigned)vreg, src);
            }
          } else if (air_is_xmm_type(f->v[v->a].type)) {
            unsigned src = x64_read_xmm(s, f, a, L, v->a, x64_xmm_tmp0);
            if (f->vars[vid].type == AIR_SVEC)
              x64_vec_store(s, air_var_vec_bytes(&f->vars[vid]), src, 5 /* rbp */, x64_var_disp(L, vslot));
            else
              x64_movsd_store(s, 5 /* rbp */, x64_var_disp(L, vslot), src);
          } else if (f->vars[vid].type == AIR_SVEC) {
            s->failed = 1;
          } else {
            unsigned src = x64_read_gpr(s, f, a, L, v->a, L->tmp0);
            int32_t vdisp = x64_var_disp(L, vslot);
            x64_store_mem(s, 5 /* rbp */, vdisp, src, 8);
            if (!L->leaf_noframe && L->rbp_cache) {
              L->rbp_cache->end = s->len;
              L->rbp_cache->disp = vdisp;
              L->rbp_cache->reg = (uint8_t)src;
            }
          }
          if (f->v[v->a].op != AIR_IMM) { zf_val = prev_zf; cmp_val = prev_cmp; }
        }
        break;
      }
      case AIR_FRAME_ADDR: {
        unsigned vset_r = 0;
        unsigned retarget_vs = x64_vset_retarget_home(s, f, a, L, b, i, flags_copy, sc->var_zext, sc->var_sext, &vset_r);
        unsigned dst = retarget_vs != UINT32_MAX ? vset_r
                     : (a->reg[i] >= 0 ? (unsigned)a->reg[i] : L->tmp0);
        int64_t disp = (int64_t)L->frame_base_disp + (int64_t)v->imm;
        x64_frame_address(s, dst, disp);
        if (retarget_vs != UINT32_MAX) skip_vset_id = retarget_vs;
        else x64_store_result_gpr(s, a, L, i, dst);
        if (disp >= INT32_MIN && disp <= INT32_MAX) { zf_val = prev_zf; cmp_val = prev_cmp; }
        break;
      }
      case AIR_PIN_GET: {
        unsigned dst = a->reg[i] >= 0 ? (unsigned)a->reg[i] : L->tmp0;
        x64_mov(s, dst, (unsigned)v->aux);
        x64_store_result_gpr(s, a, L, i, dst);
        break;
      }
      case AIR_PIN_SET: {
        unsigned src = x64_read_gpr(s, f, a, L, v->a, L->tmp0);
        int pidx = -1;
        for (int p = 0; p < f->npins; p++)
          if (f->pin_regs[p] == v->aux) { pidx = p; break; }
        if (pidx >= 0)
          x64_store_mem(s, 5 /* rbp */, x64_pin_disp(L, pidx), src, 8);
        x64_mov(s, (unsigned)v->aux, src);
        break;
      }
      case AIR_SYSV_VA_START: {
        if(!L->va_base_disp)return 0;
        unsigned addr=x64_read_gpr(s,f,a,L,v->a,L->tmp0);
        unsigned scratch=addr==L->tmp1?L->tmp2:L->tmp1;
        uint64_t offsets=(uint64_t)(48+L->va_sse*16)<<32 | L->va_gp*8;
        x64_imm(s,scratch,offsets);x64_store_mem(s,addr,0,scratch,8);
        x64_lea_disp(s,scratch,5,16+(int)L->va_stack*8);x64_store_mem(s,addr,8,scratch,8);
        x64_lea_disp(s,scratch,5,L->va_base_disp);x64_store_mem(s,addr,16,scratch,8);
        break;
      }
      case AIR_STACK_SAVE:
        x64_store_result_gpr(s,a,L,i,4 /* rsp */);
        break;
      case AIR_STACK_RESTORE: {
        unsigned src=x64_read_gpr(s,f,a,L,v->a,L->tmp0);
        x64_mov(s,4,src);break;
      }
      case AIR_STACK_ALLOC: {
        unsigned bytes=x64_read_gpr(s,f,a,L,v->a,L->tmp0);
        unsigned alignment=(unsigned)v->aux;
        if(alignment<L->out_align)alignment=L->out_align;
        /* RBP remains the fixed home of all spills, locals and incoming
           parameters. Re-establish the outgoing argument area below the
           VLA: a >6-argument SysV call must never overwrite its first bytes. */
        x64_rr(s,0x2b,4,bytes);
        x64_alu_imm32(s,4 /* and */,4,-(int32_t)alignment);
        x64_store_result_gpr(s,a,L,i,4);
        if(L->out_arg_bytes)x64_alu_imm32(s,5 /* sub */,4,L->out_arg_bytes);
        break;
      }
      case AIR_PIN_ADDR: {
        unsigned dst = a->reg[i] >= 0 ? (unsigned)a->reg[i] : L->tmp0;
        x64_lea_disp(s, dst, 5 /* rbp */, x64_pin_disp(L, v->aux));
        x64_store_result_gpr(s, a, L, i, dst);
        break;
      }
      case AIR_X64_ABS_ADDR32: {
        if (v->symbol_kind == AIR_SYMBOL_X64_TLS_TPOFF) {
          unsigned fuse_u = x64_tpoff_seg_fold_target(f, a, L, b, i);
          if (fuse_u != UINT32_MAX) {
            folded_tpoff_id = i;
            folded_tpoff_use = fuse_u;
            break;
          }
          unsigned dst = a->reg[i] >= 0 ? (unsigned)a->reg[i] : L->tmp0;
          x64_put_rex_opt(s, 1, 0, 0, dst);
          x64_put(s, 0xc7, 1);
          x64_put(s, x64_modrm(0, dst), 1);
          unsigned site = s->len;
          x64_put(s, 0, 4);
          if (!x64_record_blob_ref(off, site, v->aux, (int64_t)v->imm, X64_REF_TPOFF32))
            return 0;
          x64_store_result_gpr(s, a, L, i, dst);
          break;
        }
        if (v->symbol_kind == AIR_SYMBOL_X64_GOTPCRELX) {
          if (!f->is_aot || AIR_X64_WIN64 || v->imm) return 0;
          unsigned dst = a->reg[i] >= 0 ? (unsigned)a->reg[i] : L->tmp0;
          /* REX.W MOV reg,[RIP+disp32], precisely the opcode the ELF
           * linker can relax to LEA for nonpreemptible definitions. */
          unsigned site = x64_mov_gottpoff(s, dst);
          if (!x64_record_blob_ref(off, site, v->aux, 0, X64_REF_REX_GOTPCRELX))
            return 0;
          x64_store_result_gpr(s, a, L, i, dst);
          break;
        }
        if (v->symbol_kind == AIR_SYMBOL_X64_TLS_GOTTPOFF) {
          unsigned dst = a->reg[i] >= 0 ? (unsigned)a->reg[i] : L->tmp0;
          unsigned site = x64_mov_gottpoff(s, dst);
          if (!x64_record_blob_ref(off, site, v->aux, (int64_t)v->imm, X64_REF_GOTTPOFF))
            return 0;
          x64_store_result_gpr(s, a, L, i, dst);
          break;
        }
        unsigned dst=a->reg[i]>=0?(unsigned)a->reg[i]:L->tmp0;
        unsigned sign=v->type==AIR_I64;
        if(sign){
          /* REX.W C7 /0: a sign-extended immediate can name the high
             canonical kernel image, unlike B8 without REX.W. */
          x64_put_rex_opt(s,1,0,0,dst);
          x64_put(s,0xc7,1);
          x64_put(s,x64_modrm(0,dst),1);
        }else{
          x64_put_rex_opt(s,0,0,0,dst);
          x64_put(s,0xb8+(dst&7),1);
        }
        unsigned site=s->len;x64_put(s,0,4);
        if(!x64_record_blob_ref(off,site,v->aux,(int64_t)v->imm,3+(int)sign))return 0;
        x64_store_result_gpr(s,a,L,i,dst);break;
      }
      case AIR_DATA_ADDR: {
        if (x64_rip_data_can_skip(f, a, L, b, k, i, fused_cmp, flags_copy,
                                  fp_branch_cc, sc->var_zext, sc->var_sext)) {
          break;
        }
        unsigned vset_r = 0;
        unsigned retarget_vs = x64_vset_retarget_home(s, f, a, L, b, i, flags_copy, sc->var_zext, sc->var_sext, &vset_r);
        unsigned dst = retarget_vs != UINT32_MAX ? vset_r
                     : (a->reg[i] >= 0 ? (unsigned)a->reg[i] : L->tmp0);
        unsigned site = x64_lea_rip(s, dst);
        if (!x64_record_blob_ref(off, site, v->aux, (int64_t)v->imm, 0)) {
          return 0;
        }
        if (retarget_vs != UINT32_MAX) skip_vset_id = retarget_vs;
        else x64_store_result_gpr(s, a, L, i, dst);
        break;
      }
      case AIR_SHORT_ADDR: {
        unsigned dst = a->reg[i] >= 0 ? (unsigned)a->reg[i] : L->tmp0;
        unsigned site = x64_lea_rip(s, dst);
        if (!x64_record_blob_ref(off, site, v->aux, 0, 1)) {
          return 0;
        }
        x64_store_result_gpr(s, a, L, i, dst);
        break;
      }
      case AIR_LADDR: {
        unsigned dst = a->reg[i] >= 0 ? (unsigned)a->reg[i] : L->tmp0;
        unsigned site = x64_lea_rip(s, dst);
        if (!x64_record_laddr(off, site, (unsigned)v->aux)) {
          return 0;
        }
        x64_store_result_gpr(s, a, L, i, dst);
        break;
      }
      case AIR_ZERO: {
        unsigned dst = a->reg[i] >= 0 ? (unsigned)a->reg[i] : L->tmp0;
        unsigned src = x64_read_gpr(s, f, a, L, v->a, dst);
        int wide = air_int_width(f->v[v->a].type) != 32;
        x64_test_rr_width(s, src, src, wide);
        x64_setcc(s, 0x4u /* sete */, dst);
        x64_store_result_gpr(s, a, L, i, dst);
        break;
      }
      case AIR_NEG: {
        unsigned vset_r = 0;
        unsigned retarget_vs = x64_vset_retarget_home(s, f, a, L, b, i, flags_copy, sc->var_zext, sc->var_sext, &vset_r);
        int alu_redir = (retarget_vs == UINT32_MAX &&
                         x64_alu_retarget_home(s, f, a, L, b, i, flags_copy, sc->var_zext, sc->var_sext, &vset_r));
        unsigned dst = (retarget_vs != UINT32_MAX || alu_redir) ? vset_r
                     : (a->reg[i] >= 0 ? (unsigned)a->reg[i] : L->tmp0);
        unsigned src = x64_read_gpr(s, f, a, L, v->a, dst);
        int wide = air_int_width(v->type) != 32;
        x64_mov(s, dst, src);
        x64_neg_width(s, dst, wide);
        if (retarget_vs == UINT32_MAX && !alu_redir) zf_val = (int)i;
        if (retarget_vs != UINT32_MAX) skip_vset_id = retarget_vs;
        else if (alu_redir) { L->redir_val = i; L->redir_reg = dst; }
        else x64_store_result_gpr(s, a, L, i, dst);
        break;
      }
      case AIR_BNOT: {
        unsigned vset_r = 0;
        unsigned retarget_vs = x64_vset_retarget_home(s, f, a, L, b, i, flags_copy, sc->var_zext, sc->var_sext, &vset_r);
        int alu_redir = (retarget_vs == UINT32_MAX &&
                         x64_alu_retarget_home(s, f, a, L, b, i, flags_copy, sc->var_zext, sc->var_sext, &vset_r));
        unsigned dst = (retarget_vs != UINT32_MAX || alu_redir) ? vset_r
                     : (a->reg[i] >= 0 ? (unsigned)a->reg[i] : L->tmp0);
        unsigned src = x64_read_gpr(s, f, a, L, v->a, dst);
        int wide = air_int_width(v->type) != 32;
        x64_mov(s, dst, src);
        x64_not_width(s, dst, wide);
        if (retarget_vs != UINT32_MAX) skip_vset_id = retarget_vs;
        else if (alu_redir) { L->redir_val = i; L->redir_reg = dst; }
        else x64_store_result_gpr(s, a, L, i, dst);
        break;
      }
      case AIR_X64_TZCNT: {
        unsigned dst=a->reg[i]>=0?(unsigned)a->reg[i]:L->tmp0;
        unsigned src=x64_read_gpr(s,f,a,L,v->a,dst);
        x64_tzcnt(s,dst,src,(unsigned)v->aux);
        x64_store_result_gpr(s,a,L,i,dst);
        break;
      }
      case AIR_X64_BMI: {
        unsigned dst=a->reg[i]>=0?(unsigned)a->reg[i]:L->tmp0;
        unsigned data=x64_read_gpr(s,f,a,L,v->a,dst);
        unsigned ctl=x64_read_gpr(s,f,a,L,v->b,L->tmp1);
        x64_bmi(s,dst,data,ctl,(unsigned)v->aux);
        x64_store_result_gpr(s,a,L,i,dst);
        break;
      }
      case AIR_X64_CRC32: {
        unsigned dst = a->reg[i] >= 0 ? (unsigned)a->reg[i] : L->tmp0;
        unsigned acc = x64_read_gpr(s,f,a,L,v->a,dst);
        unsigned src = x64_read_gpr(s,f,a,L,v->b,L->tmp1);
        if(src==dst&&acc!=dst){x64_mov(s,L->tmp1,src);src=L->tmp1;}
        x64_mov(s,dst,acc);
        x64_crc32(s,dst,src,(unsigned)v->aux);
        x64_store_result_gpr(s,a,L,i,dst);
        break;
      }
      case AIR_X64_BSR32:case AIR_X64_BSR64: {
        unsigned dst = a->reg[i] >= 0 ? (unsigned)a->reg[i] : L->tmp0;
        unsigned src = x64_read_gpr(s, f, a, L, v->a, dst);
        x64_bsr(s, dst, src,v->op==AIR_X64_BSR64);
        x64_store_result_gpr(s, a, L, i, dst);
        break;
      }
      case AIR_X64_ROR_IMM: {
        unsigned vset_r = 0;
        unsigned retarget_vs = x64_vset_retarget_home(s, f, a, L, b, i, flags_copy, sc->var_zext, sc->var_sext, &vset_r);
        unsigned dst = retarget_vs != UINT32_MAX ? vset_r
                     : (a->reg[i] >= 0 ? (unsigned)a->reg[i] : L->tmp0);
        unsigned lhs=x64_read_gpr(s,f,a,L,v->a,dst);
        unsigned rbits = (unsigned)v->aux >> 8, rcnt = (unsigned)v->aux & 255u;
        if ((f->target_features & AIR_FEATURE_BMI2) && dst != lhs) {
          x64_rorx_imm(s, dst, lhs, rbits, rcnt);
        } else {
          x64_mov(s,dst,lhs);
          x64_ror_imm(s,dst,rbits,rcnt);
        }
        if (retarget_vs != UINT32_MAX) skip_vset_id = retarget_vs;
        else x64_store_result_gpr(s,a,L,i,dst);
        break;
      }
      case AIR_X64_CTZ: {
        unsigned dst = a->reg[i] >= 0 ? (unsigned)a->reg[i] : L->tmp0;
        unsigned src = x64_read_gpr(s, f, a, L, v->a, dst);
        x64_ctz(s, dst, src, (unsigned)v->aux, L->tmp1);
        x64_store_result_gpr(s, a, L, i, dst);
        break;
      }
      case AIR_SEXT: {
        unsigned vset_r = 0;
        unsigned retarget_vs = x64_vset_retarget_home(s, f, a, L, b, i, flags_copy, sc->var_zext, sc->var_sext, &vset_r);
        int alu_redir = (retarget_vs == UINT32_MAX &&
                         x64_alu_retarget_home(s, f, a, L, b, i, flags_copy, sc->var_zext, sc->var_sext, &vset_r));
        unsigned dst = (retarget_vs != UINT32_MAX || alu_redir) ? vset_r
                     : (a->reg[i] >= 0 ? (unsigned)a->reg[i] : L->tmp0);
        unsigned src = (v->a + 1u == i && x64_call_result_feeds_ext(f, a, b, v->a))
                     ? (unsigned)x64_result_gpr
                     : x64_read_gpr(s, f, a, L, v->a, dst);
        if ((v->aux == 4 && air_int_width(v->type) == 32) ||
            x64_val_phys_sext(f, sc->var_sext, v->a, v->aux)) {
          if (retarget_vs == UINT32_MAX && !alu_redir && a->reg[i] < 0) {
            x64_store_result_gpr(s, a, L, i, src);
            break;
          }
          x64_mov(s, dst, src);
        } else {
          x64_sext(s, dst, src, v->aux);
        }
        if (retarget_vs != UINT32_MAX) skip_vset_id = retarget_vs;
        else if (alu_redir) { L->redir_val = i; L->redir_reg = dst; }
        else x64_store_result_gpr(s, a, L, i, dst);
        break;
      }
      case AIR_ZEXT: {
        unsigned vset_r = 0;
        unsigned retarget_vs = x64_vset_retarget_home(s, f, a, L, b, i, flags_copy, sc->var_zext, sc->var_sext, &vset_r);
        int alu_redir = (retarget_vs == UINT32_MAX &&
                         x64_alu_retarget_home(s, f, a, L, b, i, flags_copy, sc->var_zext, sc->var_sext, &vset_r));
        unsigned dst = (retarget_vs != UINT32_MAX || alu_redir) ? vset_r
                     : (a->reg[i] >= 0 ? (unsigned)a->reg[i] : L->tmp0);
        unsigned src = x64_read_gpr(s, f, a, L, v->a, dst);
        if (i == zext32_at ||
            (v->aux == 4 && air_int_width(v->type) == 32) ||
            (v->aux == 4 && (combine_zext32 || f->v[v->a].op == AIR_MUL) &&
             x64_alu_feeds_zext32(f, a, L, b, v->a, i)) ||
            x64_val_phys_zext(f, sc->var_zext, v->a, v->aux)) {
          if (retarget_vs == UINT32_MAX && !alu_redir && a->reg[i] < 0) {
            x64_store_result_gpr(s, a, L, i, src);
            break;
          }
          x64_mov(s, dst, src);
        } else {
          x64_zext(s, dst, src, v->aux);
        }
        if (retarget_vs != UINT32_MAX) skip_vset_id = retarget_vs;
        else if (alu_redir) { L->redir_val = i; L->redir_reg = dst; }
        else x64_store_result_gpr(s, a, L, i, dst);
        break;
      }
      case AIR_ADD: case AIR_SUB: case AIR_MUL:
      case AIR_AND: case AIR_OR:  case AIR_XOR: {
        unsigned vset_r = 0;
        unsigned retarget_vs = x64_vset_retarget_home(s, f, a, L, b, i, flags_copy, sc->var_zext, sc->var_sext, &vset_r);
        unsigned dst = retarget_vs != UINT32_MAX ? vset_r
                     : (a->reg[i] >= 0 ? (unsigned)a->reg[i] : L->tmp0);
        {
          unsigned rsrc = 0, rbits = 0, rcnt = 0;
          if ((v->op == AIR_OR || v->op == AIR_XOR || v->op == AIR_ADD) &&
              x64_try_fold_rotate(f, a, L, b, i, &rsrc, &rbits, &rcnt, NULL, NULL)) {
            if ((f->target_features & AIR_FEATURE_BMI2) && dst != rsrc) {
              x64_rorx_imm(s, dst, rsrc, rbits, rcnt);
            } else {
              x64_mov(s, dst, rsrc);
              x64_ror_imm(s, dst, rbits, rcnt);
            }
            if (retarget_vs != UINT32_MAX) skip_vset_id = retarget_vs;
            else x64_store_result_gpr(s, a, L, i, dst);
            break;
          }
        }
        int is_i32 = air_int_width(v->type) == 32;
        int wide = !is_i32 && !((v->op == AIR_MUL || combine_zext32) &&
                                x64_alu_feeds_zext32(f, a, L, b, i, a->last[i] - 1));
        int sets_zf = (wide || is_i32) && retarget_vs == UINT32_MAX;
        if (v->op == AIR_ADD || v->op == AIR_SUB) {
          const X64AddrPlan *ap = x64_addr_plan_at(L, i, 0);
          if (ap && ap->is_lea) {
            int32_t disp = ap->disp;
            unsigned base_r = X64_ADDR_NONE;
            int idx_r = -1;
            if (ap->base == X64_ADDR_FRAME_BASE) {
              int64_t fd = (int64_t)L->frame_base_disp + (int64_t)ap->disp;
              if (fd < INT32_MIN || fd > INT32_MAX) return 0;
              base_r = 5 /* rbp */;
              disp = (int32_t)fd;
            } else if (ap->base < f->nv) {
              base_r = x64_read_gpr(s, f, a, L, ap->base, L->tmp1);
            }
            if (ap->index != X64_ADDR_NONE) {
              idx_r = (ap->index == ap->base && base_r < 16)
                          ? (int)base_r
                          : (int)x64_read_gpr(s, f, a, L, ap->index, L->tmp2);
            }
            if (base_r == X64_ADDR_NONE) {
              x64_lea_index_disp_width(s, dst, (unsigned)idx_r, ap->scale, disp, wide);
            } else if (idx_r < 0) {
              x64_lea_disp_width(s, dst, base_r, disp, wide);
            } else {
              x64_lea_scaled_disp_width(s, dst, base_r, (unsigned)idx_r, ap->scale, disp, wide);
            }
            if (retarget_vs != UINT32_MAX) skip_vset_id = retarget_vs;
            else x64_store_result_gpr(s, a, L, i, dst);
            if ((ap->base == X64_ADDR_FRAME_BASE || ap->base >= f->nv || f->v[ap->base].op != AIR_IMM) &&
                (ap->index == X64_ADDR_NONE || f->v[ap->index].op != AIR_IMM)) {
              zf_val = prev_zf; cmp_val = prev_cmp;
            }
            break;
          }
        }
        {
          X64MemOpnd mo;
          if (v->op != AIR_MUL &&
              x64_try_fold_mem_alu_ex(f, a, L, b, k, i, fused_cmp,
                                      sc->var_zext, sc->var_sext, &mo)) {
            if (!mo.is_rip && x64_reg_at(a, mo.other_id, s->value_pos) != (int)dst) {
              if (mo.base_reg == dst) {
                x64_mov(s, L->tmp1, mo.base_reg);
                mo.base_reg = L->tmp1;
                if (mo.index_reg == (int)dst) mo.index_reg = (int)L->tmp1;
              } else if (mo.index_reg == (int)dst) {
                x64_mov(s, L->tmp2, (unsigned)mo.index_reg);
                mo.index_reg = (int)L->tmp2;
              }
            }
            unsigned lhs = x64_read_gpr(s, f, a, L, mo.other_id, dst);
            x64_mov(s, dst, lhs);
            unsigned mop = v->op == AIR_ADD ? 0x03u : v->op == AIR_SUB ? 0x2bu
                         : v->op == AIR_AND ? 0x23u : v->op == AIR_OR ? 0x0bu : 0x33u;
            if (mo.is_rip) {
              unsigned site = x64_mem_alu_rip(s, mop, wide, dst);
              if (!x64_record_blob_ref(off, site, mo.rip_data_idx, mo.rip_extra, 0))
                return 0;
            } else {
              x64_mem_alu_scaled_disp(s, mop, wide, dst, mo.base_reg, mo.index_reg, mo.scale, mo.disp);
            }
            if ((wide || is_i32) && retarget_vs == UINT32_MAX) zf_val = (int)i;
            if (retarget_vs != UINT32_MAX) skip_vset_id = retarget_vs;
            else x64_store_result_gpr(s, a, L, i, dst);
            break;
          }
        }
        /* ADD/SUB and bitwise operations commute with low-word truncation.
         * Never publish dword flags as a test of the original qword. */
        unsigned z_idx = UINT_MAX;
        if (wide && combine_zext32 && v->op != AIR_MUL &&
            x64_adjacent_zext32(f, a, L, b, i, &z_idx)) {
          wide = 0;
          zext32_at = z_idx;
        }
        int commutes = v->op != AIR_SUB;
        unsigned op_lhs = v->a, op_rhs = v->b;
        if (commutes && f->v[op_lhs].op == AIR_IMM && f->v[op_rhs].op != AIR_IMM) {
          op_lhs = v->b;
          op_rhs = v->a;
        }
        if (commutes && L->redir_val == op_rhs && f->v[op_lhs].op != AIR_IMM) {
          unsigned t = op_lhs; op_lhs = op_rhs; op_rhs = t;
        }
        int rhs_is_imm32 = f->v[op_rhs].op == AIR_IMM &&
                           (is_i32 || ((int64_t)f->v[op_rhs].imm >= INT32_MIN &&
                                       (int64_t)f->v[op_rhs].imm <= INT32_MAX));
#if AIR_COMBINE_AND_ZEXT
        /* AND with a byte/half/word mask is a zero extension: MOVZX (or a
         * 32-bit MOV) is shorter than the imm32 AND, and also covers the
         * 0xffffffff mask that the signed imm32 check rejects. */
        uint64_t and_mask = f->v[op_rhs].op == AIR_IMM
                          ? (is_i32 ? (f->v[op_rhs].imm & UINT32_MAX) : f->v[op_rhs].imm) : 0;
        int zwidth = v->op != AIR_AND ? 0 : and_mask == 0xff ? 1
                   : and_mask == 0xffff ? 2 : and_mask == 0xffffffffu ? 4 : 0;
        if (zwidth) {
          unsigned lhs = x64_read_gpr(s, f, a, L, op_lhs, dst);
          x64_zext(s, dst, lhs, zwidth);
        } else
#endif
        if (rhs_is_imm32) {
          unsigned lhs = x64_read_gpr(s, f, a, L, op_lhs, dst);
          int32_t imm = is_i32 ? (int32_t)(uint32_t)f->v[op_rhs].imm
                               : (int32_t)(int64_t)f->v[op_rhs].imm;
          uint64_t simm = (uint64_t)(int64_t)imm;
          if (v->op == AIR_MUL) {
            if ((imm == 3 || imm == 5 || imm == 9) && (lhs & 7u) != 4u &&
                x64_lea_available()) {
              unsigned scale = imm == 3 ? 1u : imm == 5 ? 2u : 3u;
              x64_lea_mul_359(s, dst, lhs, scale, wide);
            } else {
              x64_imul_imm(s, dst, lhs, imm, wide);
            }
          } else if (v->op == AIR_ADD &&
                     air_x64_target_x64_add_imm_lea(simm) &&
                     x64_lea_available() && x64_cost_lea_displacement(dst, lhs)) {
            x64_lea_disp_width(s, dst, lhs, imm, wide);
            if (f->v[op_lhs].op != AIR_IMM) { zf_val = prev_zf; cmp_val = prev_cmp; }
          } else if (v->op == AIR_SUB &&
                     air_x64_target_x64_sub_imm_lea(simm) &&
                     x64_lea_available() && x64_cost_lea_displacement(dst, lhs)) {
            x64_lea_disp_width(s, dst, lhs, -imm, wide);
            if (f->v[op_lhs].op != AIR_IMM) { zf_val = prev_zf; cmp_val = prev_cmp; }
          } else {
            x64_mov(s, dst, lhs);
            unsigned ext = v->op == AIR_ADD ? 0u : v->op == AIR_OR ? 1u
                         : v->op == AIR_AND ? 4u : v->op == AIR_SUB ? 5u : 6u;
            x64_alu_imm_width(s, ext, dst, imm, wide);
            if (sets_zf) zf_val = (int)i;
          }
        } else if (commutes && f->v[op_rhs].op == AIR_IMM &&
                   L->redir_val != op_lhs &&
                   x64_reg_at(a, op_lhs, s->value_pos) >= 0 &&
                   x64_reg_at(a, op_lhs, s->value_pos) != (int)dst) {
          /* Materialize wide immediate directly into dst and fold lhs as rhs,
           * eliminating the extra `mov dst, lhs` copy (e.g. magic multiply). */
          unsigned lhs = (unsigned)x64_reg_at(a, op_lhs, s->value_pos);
          uint64_t imm = f->v[op_rhs].imm;
          if (is_i32) imm &= UINT32_MAX;
          x64_imm(s, dst, imm);
          unsigned op = v->op == AIR_ADD ? 0x03u : v->op == AIR_MUL ? 0xaf0fu
                      : v->op == AIR_AND ? 0x23u : v->op == AIR_OR ? 0x0bu : 0x33u;
          x64_rr_width(s, op, dst, lhs, wide);
          if (v->op != AIR_MUL && sets_zf) zf_val = (int)i;
        } else if (v->op == AIR_SUB && f->v[op_lhs].op == AIR_IMM &&
                   !f->v[op_lhs].symbol_kind &&
                   (f->v[op_lhs].imm & air_width_mask(is_i32 ? 32u : 64u)) ==
                       air_width_mask(is_i32 ? 32u : 64u)) {
          /* (-1) - x == ~x bit-exact in two's complement; shorter than mov $-1; sub. */
          unsigned rhs = x64_read_gpr(s, f, a, L, op_rhs, dst);
          x64_mov(s, dst, rhs);
          x64_not_width(s, dst, wide);
        } else {
          int slr = -1, slsp = -1, srr = -1, srsp = -1;
          if (v->op != AIR_MUL && !L->leaf_noframe) {
            x64_selected_home(s, a, L, op_lhs, 0, &slr, &slsp);
            x64_selected_home(s, a, L, op_rhs, 0, &srr, &srsp);
            if (commutes && slr < 0 && slsp >= 0 && srr >= 0 && f->v[op_lhs].op != AIR_IMM) {
              unsigned t = op_lhs; op_lhs = op_rhs; op_rhs = t;
              int tr = slr; slr = srr; srr = tr;
              int tsp = slsp; slsp = srsp; srsp = tsp;
            }
          }
          if (v->op != AIR_MUL && !L->leaf_noframe &&
              srr < 0 && srsp >= 0 && f->v[op_rhs].op != AIR_IMM) {
            unsigned lhs = x64_read_gpr(s, f, a, L, op_lhs, dst);
            unsigned mop = v->op == AIR_ADD ? 0x03u : v->op == AIR_SUB ? 0x2bu
                         : v->op == AIR_AND ? 0x23u : v->op == AIR_OR ? 0x0bu : 0x33u;
            x64_mov(s, dst, lhs);
            x64_mem_alu_scaled_disp(s, mop, wide, dst, 5 /* rbp */, -1, 0, x64_spill_disp(L, srsp));
            if (sets_zf) zf_val = (int)i;
          } else {
          unsigned lhs_scratch = dst;
          if (x64_reg_at(a,op_rhs,s->value_pos) == (int)dst ||
              (L->redir_val == op_rhs && L->redir_reg == dst))
            lhs_scratch = commutes ? L->tmp1 : L->tmp2;
          unsigned lhs = x64_read_gpr(s, f, a, L, op_lhs, lhs_scratch);
          unsigned rhs = x64_read_gpr(s, f, a, L, op_rhs, L->tmp1);
          unsigned op = v->op == AIR_ADD ? 0x03u : v->op == AIR_SUB ? 0x2bu
                      : v->op == AIR_MUL ? 0xaf0fu : v->op == AIR_AND ? 0x23u
                      : v->op == AIR_OR  ? 0x0bu : 0x33u;
          if (v->op == AIR_ADD &&
              (is_i32 || air_x64_target_x64_add_reg_lea(air_int_width(v->type))) &&
              x64_lea_available() && x64_cost_lea_sum(dst, lhs, rhs)) {
            x64_lea_sum_width(s, dst, lhs, rhs, wide);
          } else if (dst == rhs && dst != lhs) {
            if (commutes) {
              x64_rr_width(s, op, dst, lhs, wide);
              if (v->op != AIR_MUL && sets_zf) zf_val = (int)i;
            } else {
              x64_mov(s, L->tmp1, rhs);
              x64_mov(s, dst, lhs);
              x64_rr_width(s, op, dst, L->tmp1, wide);
              if (v->op != AIR_MUL && sets_zf) zf_val = (int)i;
            }
          } else {
            x64_mov(s, dst, lhs);
            x64_rr_width(s, op, dst, rhs, wide);
            if (v->op != AIR_MUL && sets_zf) zf_val = (int)i;
          }
          }
        }
        if (retarget_vs != UINT32_MAX) skip_vset_id = retarget_vs;
        else x64_store_result_gpr(s, a, L, i, dst);
        break;
      }
      case AIR_SDIV: case AIR_UDIV: {
        int is_i32 = air_int_width(v->type) == 32;
        unsigned lhs = x64_read_gpr(s, f, a, L, v->a, L->tmp1);
        unsigned rhs = x64_read_gpr(s, f, a, L, v->b, L->tmp2);
        unsigned div_r = x64_stage_word_pair(s, lhs, rhs, L->tmp2,
                                            AIR_X64_WORD_DIV_LOW_GPR,
                                            AIR_X64_WORD_DIV_HIGH_GPR);
        if (v->op == AIR_SDIV) {
          if (is_i32) {
            /* Sign-extend both 32-bit operands into 64-bit idiv so INT32_MIN / -1
             * wraps cleanly without hardware #DE trap. */
            x64_sext(s, AIR_X64_WORD_DIV_LOW_GPR, AIR_X64_WORD_DIV_LOW_GPR, 4);
            x64_sext(s, L->tmp2, div_r, 4);
            div_r = L->tmp2;
          }
          x64_cqo(s);
          x64_idiv(s, div_r);
        } else {
          x64_zero(s, AIR_X64_WORD_DIV_HIGH_GPR);
          x64_div_width(s, div_r, !is_i32);
        }
        x64_store_result_gpr(s, a, L, i, AIR_X64_WORD_DIV_QUOTIENT_GPR);
        break;
      }
      case AIR_UMULHI: case AIR_SMOD: case AIR_UMOD: {
        int is_i32 = air_int_width(v->type) == 32;
        unsigned lhs = x64_read_gpr(s, f, a, L, v->a, L->tmp1);
        unsigned rhs = x64_read_gpr(s, f, a, L, v->b, L->tmp2);
        unsigned div_r = x64_stage_word_pair(s, lhs, rhs, L->tmp2, 0 /* rax */, 2 /* rdx */);
        if (v->op == AIR_UMULHI) {
          x64_mul_wide(s, div_r);
        } else if (v->op == AIR_SMOD) {
          if (is_i32) {
            x64_sext(s, 0 /* rax */, 0 /* rax */, 4);
            x64_sext(s, L->tmp2, div_r, 4);
            div_r = L->tmp2;
          }
          x64_cqo(s);
          x64_idiv(s, div_r);
        } else {
          x64_zero(s, 2 /* rdx */);
          x64_div_width(s, div_r, !is_i32);
        }
        x64_store_result_gpr(s, a, L, i, 2 /* rdx */);
        break;
      }
      case AIR_SHL: case AIR_SHR: case AIR_SAR: {
        unsigned vset_r = 0;
        unsigned retarget_vs = x64_vset_retarget_home(s, f, a, L, b, i, flags_copy, sc->var_zext, sc->var_sext, &vset_r);
        int alu_redir = (retarget_vs == UINT32_MAX && f->v[v->b].op == AIR_IMM &&
                         x64_alu_retarget_home(s, f, a, L, b, i, flags_copy, sc->var_zext, sc->var_sext, &vset_r));
        unsigned dst = (retarget_vs != UINT32_MAX || alu_redir) ? vset_r
                     : (a->reg[i] >= 0 ? (unsigned)a->reg[i] : L->tmp0);
        unsigned ext = v->op == AIR_SHL ? 4u : v->op == AIR_SHR ? 5u : 7u;
        int is_i32 = air_int_width(v->type) == 32;
        if (f->v[v->b].op == AIR_IMM) {
          unsigned lhs = x64_read_gpr(s, f, a, L, v->a, dst);
          x64_mov(s, dst, lhs);
          /* A narrower shift masks its count modulo 32. Right shifts
           * can also bring high bits into the low word. */
          unsigned count = (unsigned)f->v[v->b].imm & (is_i32 ? 31u : 63u);
          unsigned z_idx = UINT_MAX;
          int narrow = is_i32 ||
                       (!is_i32 && v->op == AIR_SHR && count < 32 &&
                        x64_val_phys_zext(f, sc->var_zext, v->a, 4)) ||
                       (combine_zext32 && v->op == AIR_SHL && count && count < 32 &&
                        x64_adjacent_zext32(f, a, L, b, i, &z_idx));
          if (!is_i32 && z_idx != UINT_MAX) zext32_at = z_idx;
          x64_shift_imm_width(s, ext, dst, (uint8_t)count, !narrow);
        } else if (f->target_features & AIR_FEATURE_BMI2) {
          unsigned lhs = x64_read_gpr(s, f, a, L, v->a, L->tmp0);
          unsigned rhs = x64_read_gpr(s, f, a, L, v->b, L->tmp1);
          x64_shift_bmi2(s, v->op, dst, lhs, rhs, !is_i32);
        } else {
          unsigned work = (dst == 1 /* rcx */) ? L->tmp0 : dst;
          unsigned rhs = x64_read_gpr(s, f, a, L, v->b, L->tmp1);
          unsigned lhs_scratch = (work != rhs && work != 1) ? work : L->tmp0;
          unsigned lhs = x64_read_gpr(s, f, a, L, v->a, lhs_scratch);
          if (work == rhs && work != lhs) {
            x64_mov(s, L->tmp1, rhs);
            rhs = L->tmp1;
          }
          x64_mov(s, work, lhs);
          x64_mov(s, 1 /* rcx */, rhs);
          x64_shift_cl_width(s, ext, work, !is_i32);
          if (work != dst) x64_mov(s, dst, work);
        }
        if (retarget_vs != UINT32_MAX) skip_vset_id = retarget_vs;
        else if (alu_redir) { L->redir_val = i; L->redir_reg = dst; }
        else x64_store_result_gpr(s, a, L, i, dst);
        break;
      }
      case AIR_ICMP: {
        unsigned dst = a->reg[i] >= 0 ? (unsigned)a->reg[i] : L->tmp0;
        X64MemOpnd mo;
        AirCc eff_cc = (AirCc)v->aux;
        unsigned x86_cc = 0;
        int has_x86_cc = 0;
        if (x64_try_fold_mem_alu_ex(f, a, L, b, k, i, fused_cmp,
                                    sc->var_zext, sc->var_sext, &mo)) {
          if (mo.is_imm) {
            x64_cmp_mem_imm(s, mo.base_reg, mo.index_reg, mo.scale, mo.disp,
                            mo.width, mo.imm);
          } else if (mo.is_rip) {
            unsigned lhs = x64_read_gpr(s, f, a, L, mo.other_id, L->tmp0);
            unsigned site = x64_cmp_rip_reg(s, mo.width, mo.mem_lhs, lhs);
            if (!x64_record_blob_ref(off, site, mo.rip_data_idx, mo.rip_extra, 0))
              return 0;
          } else {
            unsigned lhs = x64_read_gpr(s, f, a, L, mo.other_id, L->tmp0);
            x64_cmp_mem_reg(s, mo.width, mo.mem_lhs, lhs,
                            mo.base_reg, mo.index_reg, mo.scale, mo.disp);
          }
          if (mo.cc_override) eff_cc = (AirCc)(mo.cc_override - 1u);
        } else if (prev_cmp >= 0 &&
                   f->v[prev_cmp].a == v->a && f->v[prev_cmp].b == v->b) {
          /* EFLAGS already holds CMP(v->a, v->b) from the immediately preceding
           * AIR_ICMP (SETcc + MOVZX + MOV do not modify flags). */
          cmp_val = prev_cmp;
        } else if (x64_cmp_matches_flags(f, v, prev_zf, &x86_cc)) {
          has_x86_cc = 1;
        } else {
          int narrowed = 0;
          eff_cc = x64_cmp_value_ex(s, f, a, L, sc->var_zext, v, &narrowed);
          if (!narrowed) cmp_val = (int)i;
        }
        unsigned final_cc = has_x86_cc ? x86_cc : x64_cc_from_air(eff_cc);
        if (flags_copy >= 0 && i == b->result) {
          flags_copy_cc = final_cc + 1u;
          break;
        }
        if (low_sinks.cmp8 && a->reg[i]>=0 && (low_sinks.cmp8&x64_block_use_bit(b,i)))
          x64_setcc_byte(s, final_cc, dst);
        else x64_setcc(s, final_cc, dst);
        x64_store_result_gpr(s, a, L, i, dst);
        break;
      }
      case AIR_SELECT: {
        if (i == fp_choice) {
          const AirValue *cmp = f->v + v->a;
          unsigned dst = a->reg[i] >= 0 ? (unsigned)a->reg[i] : x64_xmm_tmp1;
          unsigned tv = (unsigned)x64_reg_at(a,v->b,i), fv = (unsigned)x64_reg_at(a,v->c,i);
          unsigned mask = x64_xmm_tmp0, single = v->type == AIR_F32;
          int lt = (cmp->aux == AIR_CC_SLT) == (cmp->a == v->b);
          x64_vex128_sib_w(s, mask, tv, fv, 0, single ? 2 : 3, 1, 0);
          x64_put(s, 0xc2, 1);
          x64_put(s, x64_modrm(mask,fv), 1);
          x64_put(s, lt ? 17 : 30, 1);
          x64_vex128_sib_w(s, dst, fv, tv, 0, 1, 3, 0);
          x64_put(s, single ? 0x4a : 0x4b, 1);
          x64_put(s, x64_modrm(dst,tv), 1);
          x64_put(s, mask << 4, 1);
          x64_store_result_xmm(s, a, L, i, dst);
          break;
        }
        int fused = a->spill[v->a] == AIR_CMP_SELECT_FUSED;
        unsigned cond = fused ? 0 : x64_read_gpr(s, f, a, L, v->a, L->tmp2);
        if (air_is_xmm_type(v->type)) {
          unsigned dst = a->reg[i] >= 0 ? (unsigned)a->reg[i] : x64_xmm_tmp0;
          unsigned tv = x64_read_xmm(s, f, a, L, v->b, x64_xmm_tmp0);
          unsigned fv = x64_read_xmm(s, f, a, L, v->c, x64_xmm_tmp1);
          /* Guaranteed branchless scalar FP select via movq/cmovne/movq.
           * Preserves exact bit patterns (including -0.0 and NaN payloads)
           * and works on baseline SSE2 without emitting a conditional jump. */
          x64_movq_f2i(s, L->tmp0, tv, f->use_avx);
          x64_movq_f2i(s, L->tmp1, fv, f->use_avx);
          x64_test_rr(s, cond, cond);
          x64_cmovcc(s, 0x5u /* ne */, L->tmp1, L->tmp0);
          x64_movq_i2f(s, dst, L->tmp1, f->use_avx);
          x64_store_result_xmm(s, a, L, i, dst);
        } else {
          unsigned dst = a->reg[i] >= 0 ? (unsigned)a->reg[i] : L->tmp0;
          unsigned cc = 0x5u; /* ne for a materialized boolean */
          int shared_flags=0;
          if (fused) {
            const AirValue *cmp = &f->v[v->a];
            AirCc eff_cc = (AirCc)cmp->aux;
            if (!(prev_cmp >= 0 &&
                  f->v[prev_cmp].a == cmp->a && f->v[prev_cmp].b == cmp->b)) {
              int narrowed = 0;
              eff_cc = x64_cmp_value_ex(s, f, a, L, sc->var_zext, cmp, &narrowed);
              shared_flags=!narrowed && eff_cc==(AirCc)cmp->aux && fused_cmp==(int)v->a;
            }
            cc = x64_cc_from_air(eff_cc);
          }
          int cwide = air_int_width(f->v[v->a].type) != 32;
          int rwide = air_int_width(v->type) != 32;
          int reuse_zf = (!fused && (int)v->a == prev_zf);
          if (!v->aux && (f->x64_opt_flags & AIR_X64_OPT_CMOV_COST) &&
              x64_select_use_branch(f, k, v)) {
            if (!fused && !reuse_zf) x64_test_rr_width(s, cond, cond, cwide);
            unsigned jskip = x64_jcc_rel32(s, cc ^ 1);
            unsigned tv = x64_read_select_arm(s, f, a, L, v->b, L->tmp0, 0);
            if (dst != tv) x64_mov(s, dst, tv);
            unsigned jend = x64_jmp_rel32(s);
            x64_patch_rel32(s, jskip, (int32_t)(s->len - (jskip + 4)));
            unsigned fv = x64_read_select_arm(s, f, a, L, v->c, L->tmp1, 0);
            if (dst != fv) x64_mov(s, dst, fv);
            x64_patch_rel32(s, jend, (int32_t)(s->len - (jend + 4)));
          } else {
            int keep_flags = fused || reuse_zf;
            unsigned tv = x64_read_select_arm(s, f, a, L, v->b, L->tmp0, keep_flags);
            unsigned fv_scratch = (dst != tv && (keep_flags || dst != cond)) ? dst : L->tmp1;
            unsigned fv = x64_read_select_arm(s, f, a, L, v->c, fv_scratch, keep_flags);
            if (!keep_flags) x64_test_rr_width(s, cond, cond, cwide);
            if (dst == tv && dst != fv) {
              x64_cmovcc_width(s, cc ^ 1, dst, fv, rwide);
            } else {
              if (dst != fv) x64_mov(s, dst, fv);
              x64_cmovcc_width(s, cc, dst, tv, rwide);
            }
            /* i32 CMOV and its register/spill moves preserve EFLAGS.
             * The next live operation or emitted edge move invalidates the
             * cached compare; the terminal emitter otherwise reuses it. */
            if(shared_flags) cmp_val=(int)v->a;
          }
          x64_store_result_gpr(s, a, L, i, dst);
        }
        break;
      }
      case AIR_FADD: case AIR_FSUB: case AIR_FMUL: case AIR_FDIV: {
        unsigned dst = a->reg[i] >= 0 ? (unsigned)a->reg[i] : x64_xmm_tmp0;
        unsigned op = v->op == AIR_FADD ? 0x58u : v->op == AIR_FSUB ? 0x5cu
                    : v->op == AIR_FMUL ? 0x59u : 0x5eu;
        int single = v->type == AIR_F32;
        int lhs_non_nan_imm = L->scalar_fp_mem && (v->op == AIR_FADD || v->op == AIR_FMUL) &&
            i != scalar_mem_at && f->v[v->a].op == AIR_IMM && f->v[v->b].op != AIR_IMM &&
            (single ? ((f->v[v->a].imm & 0x7fffffffu) <= 0x7f800000u)
                    : ((f->v[v->a].imm & 0x7fffffffffffffffULL) <= 0x7ff0000000000000ULL));
        if (lhs_non_nan_imm) {
          unsigned rhs_as_lhs = x64_read_xmm(s, f, a, L, v->b, x64_xmm_tmp0);
          if (x64_fp_literal(s, &fp_pool, f, a, v->a, op, dst, rhs_as_lhs, single)) {
            x64_store_result_xmm(s, a, L, i, dst);
            break;
          }
        }
        unsigned lhs = x64_read_xmm(s, f, a, L, v->a, x64_xmm_tmp0);
        if (L->scalar_fp_mem && (i == scalar_mem_at ||
            x64_scalar_spill_rhs(f, a, L, i, v->b, &scalar_mem))) {
          x64_scalar_op_mem(s, op, dst, lhs, scalar_mem.base_reg, scalar_mem.index_reg,
                            scalar_mem.scale, scalar_mem.disp, single);
        } else if (!L->scalar_fp_mem || !x64_fp_literal(s, &fp_pool, f, a, v->b, op,
                                                        dst, lhs, single)) {
          unsigned rhs = x64_read_xmm(s, f, a, L, v->b, x64_xmm_tmp1);
          if (!s->use_vex_sse && dst == rhs && dst != lhs) {
            x64_movapd(s, x64_xmm_tmp1, rhs);
            rhs = x64_xmm_tmp1;
          }
          x64_scalar_binary(s, op, dst, lhs, rhs, single);
        }
        x64_store_result_xmm(s, a, L, i, dst);
        break;
      }
      case AIR_FMA: {
        /* Reserve the accumulator independently of RA output aliases. A
           third spilled source stays in its own home, and a literal uses
           the private frame cell, so no third scratch XMM is required. */
        const unsigned dst = x64_xmm_tmp0;
        unsigned lhs = x64_read_xmm(s, f, a, L, v->a, dst);
        x64_movapd(s, dst, lhs);
        unsigned rhs = x64_read_xmm(s, f, a, L, v->b, x64_xmm_tmp1);
        int add = x64_reg_at(a,v->c,s->value_pos);
        int32_t add_disp = 0;
        if (add < 0) {
          if (f->v[v->c].op == AIR_IMM) {
            add_disp = L->fma_lit_disp;
            x64_imm(s, L->tmp0, f->v[v->c].imm);
            x64_store_mem(s, 5 /* rbp */, add_disp, L->tmp0, 8);
          } else {
            add_disp = x64_spill_disp(L,x64_spill_at(a,v->c,s->value_pos));
          }
        }
        x64_fmadd213(s, dst, rhs, add, add_disp, v->type == AIR_F32);
        x64_store_result_xmm(s, a, L, i, dst);
        break;
      }
      case AIR_FNEG: {
        unsigned dst = a->reg[i] >= 0 ? (unsigned)a->reg[i] : x64_xmm_tmp0;
        unsigned src = x64_read_xmm(s, f, a, L, v->a, dst);
        x64_movapd(s, dst, src);
        x64_imm(s, L->tmp0, v->type == AIR_F32 ? 0x80000000ULL : 0x8000000000000000ULL);
        x64_movq_i2f(s, x64_xmm_tmp1, L->tmp0, f->use_avx);
        x64_pd_op(s, 0x57, dst, x64_xmm_tmp1); /* xorpd */
        x64_store_result_xmm(s, a, L, i, dst);
        break;
      }
      case AIR_FABS: {
        unsigned dst = a->reg[i] >= 0 ? (unsigned)a->reg[i] : x64_xmm_tmp0;
        unsigned src = x64_read_xmm(s, f, a, L, v->a, dst);
        x64_movapd(s, dst, src);
        x64_imm(s, L->tmp0, v->type == AIR_F32 ? 0x7fffffffULL : 0x7fffffffffffffffULL);
        x64_movq_i2f(s, x64_xmm_tmp1, L->tmp0, f->use_avx);
        x64_pd_op(s, 0x54, dst, x64_xmm_tmp1); /* andpd */
        x64_store_result_xmm(s, a, L, i, dst);
        break;
      }
      case AIR_FSQRT: case AIR_FCONVERT: {
        unsigned dst = a->reg[i] >= 0 ? (unsigned)a->reg[i] : x64_xmm_tmp0;
        x64_scalar_unary(s, f, a, L, i, dst, v->op == AIR_FSQRT ? 0x51 : 0x5a,
                         f->v[v->a].type == AIR_F32, i == scalar_mem_at, &scalar_mem);
        x64_store_result_xmm(s, a, L, i, dst);
        break;
      }
      case AIR_FCMP: {
        unsigned dst = a->reg[i] >= 0 ? (unsigned)a->reg[i] : L->tmp0;
        AirCc cc = (AirCc)v->aux;
        int swap = x64_fcmp_swapped(cc), single = f->v[v->a].type == AIR_F32;
        /* Match a single-use comparison selecting its own operands. Use
         * a quiet ordered compare and bitwise blend: MINSS/MAXSS can set
         * invalid on a quiet NaN. Ties and unordered select the false bits. */
        if (s->use_vex_sse && (cc == AIR_CC_SLT || cc == AIR_CC_SGT)) {
          unsigned j = i + 1;
          while (j < b->end && !a->last[j]) ++j;
          if (j < b->end && a->last[i] == j + 1 && f->v[j].op == AIR_SELECT &&
              f->v[j].a == i && f->v[j].type == f->v[v->a].type &&
              x64_reg_at(a,v->a,j) >= 0 && x64_reg_at(a,v->b,j) >= 0) {
            const AirValue *sel = f->v + j;
            if ((sel->b == v->a && sel->c == v->b) ||
                (sel->b == v->b && sel->c == v->a)) {
              fp_choice = j;
              break;
            }
          }
        }
        unsigned src = swap ? v->a : v->b;
        if (L->scalar_fp_mem && (i == scalar_mem_at ||
            x64_scalar_spill_rhs(f, a, L, i, src, &scalar_mem))) {
          unsigned r = x64_read_xmm(s, f, a, L, swap ? v->b : v->a,
                                    swap ? x64_xmm_tmp1 : x64_xmm_tmp0);
          x64_scalar_op_mem(s, 0x2e, r, r, scalar_mem.base_reg, scalar_mem.index_reg,
                            scalar_mem.scale, scalar_mem.disp, single);
        } else if (!L->scalar_fp_mem || f->v[src].op != AIR_IMM ||
                   x64_reg_at(a, swap ? v->b : v->a, i) < 0 ||
                   !x64_fp_literal(s, &fp_pool, f, a, src, 0x2e,
                                   (unsigned)x64_reg_at(a, swap ? v->b : v->a, i), 0, single)) {
          unsigned lhs = x64_read_xmm(s, f, a, L, v->a, x64_xmm_tmp0);
          unsigned rhs = x64_read_xmm(s, f, a, L, v->b, x64_xmm_tmp1);
          x64_ucomis(s, swap ? rhs : lhs, swap ? lhs : rhs, single);
        }
        /* Ordered relations are already normalized to UCOMIS above
         * (swap operands for < and <=). CF=ZF=1 on unordered, so both
         * JA and JAE reject NaNs. Keep equality's separate parity test. */
        if (b->exit == AIR_JNZ && b->result == i &&
            cc >= AIR_CC_SLT && cc <= AIR_CC_SGE) {
          unsigned j = i + 1;
          while (j < b->end && !a->last[j] && !x64_has_seg_move_at(f,a,j)) ++j;
          if (j == b->end) {
            fp_branch_cc = (cc == AIR_CC_SLT || cc == AIR_CC_SGT) ? 7u : 3u;
            break;
          }
        }
        x64_fcmp_result(s, cc, dst, L->tmp1);
        x64_store_result_gpr(s, a, L, i, dst);
        break;
      }
      case AIR_I2F: {
        unsigned dst = a->reg[i] >= 0 ? (unsigned)a->reg[i] : x64_xmm_tmp0;
        unsigned src = x64_read_gpr(s, f, a, L, v->a, L->tmp0);
        int wide = air_int_width(f->v[v->a].type) != 32;
        x64_cvtsi2scalar_width(s, dst, src, v->type == AIR_F32, wide);
        x64_store_result_xmm(s, a, L, i, dst);
        break;
      }
      case AIR_U2F: {
        unsigned dst = a->reg[i] >= 0 ? (unsigned)a->reg[i] : x64_xmm_tmp0;
        unsigned src = x64_read_gpr(s, f, a, L, v->a, L->tmp0);
        int single = v->type == AIR_F32;
        if (air_int_width(f->v[v->a].type) == 32) {
          if (!x64_val_already_zext(f, v->a, 4)) {
            x64_zext(s, L->tmp0, src, 4);
            src = L->tmp0;
          }
          x64_cvtsi2scalar_width(s, dst, src, single, 1);
          x64_store_result_xmm(s, a, L, i, dst);
          break;
        }
        if (x64_value_nonneg_u64(f, v->a)) {
          x64_cvtsi2scalar(s, dst, src, single);
          x64_store_result_xmm(s, a, L, i, dst);
          break;
        }
        x64_test_rr(s, src, src);
        unsigned nonnegative = x64_jcc_rel32(s, 9 /* jns */);
        /* For values with bit 63 set, halve with a sticky low bit before
         * converting and doubling to avoid double rounding in both F32 and F64. */
        x64_mov(s, L->tmp1, src);
        x64_shift_imm(s, 5 /* shr */, L->tmp1, 1);
        x64_mov(s, L->tmp0, src);
        x64_alu_imm32(s, 4 /* and */, L->tmp0, 1);
        x64_rr(s, 0x0b, L->tmp1, L->tmp0);
        x64_cvtsi2scalar(s, dst, L->tmp1, single);
        x64_scalar_op(s, 0x58, dst, dst, single);
        unsigned done = x64_jmp_rel32(s);
        x64_patch_rel32(s, nonnegative, (int32_t)(s->len-(nonnegative+4)));
        x64_cvtsi2scalar(s, dst, src, single);
        x64_patch_rel32(s, done, (int32_t)(s->len-(done+4)));
        x64_store_result_xmm(s, a, L, i, dst);
        break;
      }
      case AIR_F2I:
      case AIR_F2U: {
        unsigned dst = a->reg[i] >= 0 ? (unsigned)a->reg[i] : L->tmp0;
        unsigned src;
        if (f->v[v->a].type == AIR_F32) {
          src = x64_xmm_tmp0;
          x64_scalar_unary(s, f, a, L, i, src, 0x5a, 1, i == scalar_mem_at, &scalar_mem);
        } else {
          src = x64_read_xmm(s, f, a, L, v->a, x64_xmm_tmp0);
        }
        unsigned tmp_x = (src == x64_xmm_tmp0) ? x64_xmm_tmp1 : x64_xmm_tmp0;
        x64_emit_f2i_sat(s, dst, src, L->tmp1, tmp_x, v->op == AIR_F2U, f->use_avx);
        x64_store_result_gpr(s, a, L, i, dst);
        break;
      }
      case AIR_BITCAST_I2F: {
        unsigned dst = a->reg[i] >= 0 ? (unsigned)a->reg[i] : x64_xmm_tmp0;
        unsigned src = x64_read_gpr(s, f, a, L, v->a, L->tmp0);
        x64_movq_i2f(s, dst, src, f->use_avx);
        x64_store_result_xmm(s, a, L, i, dst);
        break;
      }
      case AIR_BITCAST_F2I: {
        unsigned dst = a->reg[i] >= 0 ? (unsigned)a->reg[i] : L->tmp0;
        unsigned src = x64_read_xmm(s, f, a, L, v->a, x64_xmm_tmp0);
        x64_movq_f2i(s, dst, src, f->use_avx);
        if (f->v[v->a].type == AIR_F32) x64_zero_extend32(s, dst);
        x64_store_result_gpr(s, a, L, i, dst);
        break;
      }
      case AIR_LOAD: {
        int is_f64 = (v->aux >> 5) & 1;
        unsigned vset_r = 0;
        unsigned retarget_vs = !is_f64
            ? x64_vset_retarget_home(s, f, a, L, b, i, flags_copy, sc->var_zext, sc->var_sext, &vset_r)
            : UINT32_MAX;
        int disp_hit = 0;
        int alu_redir = 0;
        unsigned ld_dst = retarget_vs != UINT32_MAX ? vset_r
                        : (a->reg[i] >= 0 ? (unsigned)a->reg[i] : L->tmp0);
        int home = x64_promoted_frame_reg(f, L, v->a);
        if (home >= 0) {
          x64_mov(s, ld_dst, (unsigned)home);
          if (retarget_vs != UINT32_MAX) skip_vset_id = retarget_vs;
          else x64_store_result_gpr(s, a, L, i, ld_dst);
          break;
        }
        int width = v->aux & 0xf;
        int is_signed = (v->aux >> 4) & 1;
        uint64_t load_bit=(low_sinks.load8|low_sinks.load16|low_sinks.load32)?x64_block_use_bit(b,i):0;
        int byte_low=a->reg[i]>=0 && (low_sinks.load8&load_bit)!=0;
        if ((low_sinks.load8|low_sinks.load16|low_sinks.load32)&load_bit) is_signed=0;
        if (!is_f64 && !byte_low && retarget_vs == UINT32_MAX &&
            disp_ov_zext == UINT32_MAX && disp_ov_shr == UINT32_MAX &&
            disp_ov_vset == UINT32_MAX) {
          unsigned z_i = 0, s_i = 0, vs_i = 0, vr_i = 0;
          if (x64_dispatch_unpack_vset(s, f, a, L, b, i, flags_copy, &z_i, &s_i, &vs_i, &vr_i)) {
            disp_hit = 1;
            disp_ov_zext = z_i;
            disp_ov_shr = s_i;
            disp_ov_vset = vs_i;
            disp_ov_reg = vr_i;
            ld_dst = vr_i;
          }
        }
        if (!is_f64 && !byte_low && retarget_vs == UINT32_MAX && !disp_hit &&
            x64_alu_retarget_home(s, f, a, L, b, i, flags_copy, sc->var_zext, sc->var_sext, &vset_r)) {
          alu_redir = 1;
          ld_dst = vset_r;
        }
        if (!is_f64) {
          int rdata = 0;
          int64_t rextra = 0;
          if (x64_rip_data_is_direct(f, a, L, b, i, NULL, &rdata, &rextra)) {
            unsigned site = x64_load_rip(s, ld_dst, width, byte_low ? 0 : is_signed);
            if (!x64_record_blob_ref(off, site, rdata, rextra, 0)) return 0;
            if (retarget_vs != UINT32_MAX) skip_vset_id = retarget_vs;
            else if (alu_redir) { L->redir_val = i; L->redir_reg = ld_dst; }
            else if (!disp_hit) x64_store_result_gpr(s, a, L, i, ld_dst);
            break;
          }
        }
        const X64AddrPlan *ap = x64_addr_plan_at(L, i, 0);
        if (ap && !ap->is_lea) {
          int32_t disp = ap->disp;
          unsigned base;
          int literal = 0;
          uint64_t bits = 0;
          if (ap->base == X64_ADDR_FRAME_BASE) {
            int64_t fd = (int64_t)L->frame_base_disp + (int64_t)ap->disp;
            if (fd < INT32_MIN || fd > INT32_MAX) return 0;
            base = 5 /* rbp */;
            disp = (int32_t)fd;
          } else {
            literal = !f->nasms && ap->base < f->nv && f->v[ap->base].op == AIR_IMM;
            bits = literal ? f->v[ap->base].imm : 0;
            base = literal && base_end == s->len && base_literal == bits
                       ? L->tmp1
                       : x64_read_gpr(s, f, a, L, ap->base, L->tmp1);
          }
          if (ap->index == X64_ADDR_NONE) {
            if (is_f64) {
              unsigned xdst = a->reg[i] >= 0 ? (unsigned)a->reg[i] : x64_xmm_tmp0;
              x64_scalar_load(s, xdst, base, disp, v->type == AIR_F32);
              x64_store_result_xmm(s, a, L, i, xdst);
            } else {
              if (base == 5 && !L->leaf_noframe && width == 8 && !byte_low && !air_mem_is_volatile(v) &&
                  L->rbp_cache && s->len == L->rbp_cache->end && disp == L->rbp_cache->disp) {
                unsigned cached = L->rbp_cache->reg;
                x64_mov(s, ld_dst, cached);
                if (ld_dst != cached) L->rbp_cache->end = UINT_MAX;
              } else {
                unsigned pre_len = s->len;
                if(byte_low) x64_load_byte_low(s,ld_dst,base,disp);
                else x64_load_mem(s, ld_dst, base, disp, width, is_signed);
                if (base == 5 && !L->leaf_noframe && width == 8 && !byte_low && L->rbp_cache &&
                    pre_len == L->rbp_cache->end &&
                    ld_dst != L->rbp_cache->reg && disp != L->rbp_cache->disp)
                  L->rbp_cache->end = s->len;
              }
              if (retarget_vs != UINT32_MAX) skip_vset_id = retarget_vs;
              else if (alu_redir) { L->redir_val = i; L->redir_reg = ld_dst; }
              else if (!disp_hit) x64_store_result_gpr(s, a, L, i, ld_dst);
            }
          } else {
            unsigned idx = (ap->index == ap->base)
                               ? base
                               : x64_read_gpr(s, f, a, L, ap->index, L->tmp2);
            if (is_f64) {
              unsigned xdst = a->reg[i] >= 0 ? (unsigned)a->reg[i] : x64_xmm_tmp0;
              x64_scalar_load_scaled_disp(s, xdst, base, idx, ap->scale, disp, v->type == AIR_F32);
              x64_store_result_xmm(s, a, L, i, xdst);
            } else {
              if(byte_low) x64_load_byte_low_scaled(s,ld_dst,base,idx,ap->scale,disp);
              else x64_load_scaled_disp(s, ld_dst, base, idx, ap->scale, width, is_signed, disp);
              if (retarget_vs != UINT32_MAX) skip_vset_id = retarget_vs;
              else if (alu_redir) { L->redir_val = i; L->redir_reg = ld_dst; }
              else if (!disp_hit) x64_store_result_gpr(s, a, L, i, ld_dst);
            }
          }
          base_end = literal ? s->len : UINT_MAX;
          base_literal = bits;
          break;
        }
        /* Fold [rbp + disp] when addr is AIR_FRAME_ADDR */
        int folded = (f->v[v->a].op == AIR_FRAME_ADDR);
        int64_t fdisp = folded ? (int64_t)L->frame_base_disp + (int64_t)f->v[v->a].imm : 0;
        if (folded && fdisp >= INT32_MIN && fdisp <= INT32_MAX) {
          if (is_f64) {
            unsigned dst = a->reg[i] >= 0 ? (unsigned)a->reg[i] : x64_xmm_tmp0;
            x64_scalar_load(s, dst, 5 /* rbp */, (int32_t)fdisp, v->type == AIR_F32);
            x64_store_result_xmm(s, a, L, i, dst);
          } else {
            int32_t fd32 = (int32_t)fdisp;
            if (!L->leaf_noframe && width == 8 && !byte_low && !air_mem_is_volatile(v) &&
                L->rbp_cache && s->len == L->rbp_cache->end && fd32 == L->rbp_cache->disp) {
              unsigned cached = L->rbp_cache->reg;
              x64_mov(s, ld_dst, cached);
              if (ld_dst != cached) L->rbp_cache->end = UINT_MAX;
            } else {
              unsigned pre_len = s->len;
              if(byte_low) x64_load_byte_low(s,ld_dst,5,fd32);
              else x64_load_mem(s, ld_dst, 5 /* rbp */, fd32, width, is_signed);
              if (!L->leaf_noframe && width == 8 && !byte_low && L->rbp_cache &&
                  pre_len == L->rbp_cache->end &&
                  ld_dst != L->rbp_cache->reg && fd32 != L->rbp_cache->disp)
                L->rbp_cache->end = s->len;
            }
            if (retarget_vs != UINT32_MAX) skip_vset_id = retarget_vs;
            else if (alu_redir) { L->redir_val = i; L->redir_reg = ld_dst; }
            else if (!disp_hit) x64_store_result_gpr(s, a, L, i, ld_dst);
          }
        } else {
          unsigned addr = L->tmp1;
          int32_t disp = 0;
          if (a->spill[v->a] == AIR_FRAME_FOLDED)
            x64_frame_address(s, addr, fdisp);
          else
            addr = x64_read_gpr(s, f, a, L, v->a, addr);
          if (is_f64) {
            unsigned dst = a->reg[i] >= 0 ? (unsigned)a->reg[i] : x64_xmm_tmp0;
            x64_scalar_load(s, dst, addr, disp, v->type == AIR_F32);
            x64_store_result_xmm(s, a, L, i, dst);
          } else {
            if(byte_low) x64_load_byte_low(s,ld_dst,addr,disp);
            else x64_load_mem(s, ld_dst, addr, disp, width, is_signed);
            if (retarget_vs != UINT32_MAX) skip_vset_id = retarget_vs;
            else if (alu_redir) { L->redir_val = i; L->redir_reg = ld_dst; }
            else if (!disp_hit) x64_store_result_gpr(s, a, L, i, ld_dst);
          }
        }
        break;
      }
      case AIR_STORE: {
        if (active_rmw_valid && i == active_rmw.st_id) {
          if (active_rmw.alu_op == 0 && (active_rmw.imm == 1 || active_rmw.imm == -1)) {
            x64_inc_dec_mem(s, active_rmw.imm == -1, active_rmw.base_reg,
                            active_rmw.index_reg, active_rmw.scale,
                            active_rmw.disp, active_rmw.width);
          } else {
            x64_alu_mem_imm32_ex(s, active_rmw.alu_op, active_rmw.base_reg,
                                 active_rmw.index_reg, active_rmw.scale,
                                 active_rmw.disp, active_rmw.imm, active_rmw.width);
          }
          if (active_rmw.sets_zf) zf_val = (int)active_rmw.op_id;
          active_rmw_valid = 0;
          break;
        }
        int home = x64_promoted_frame_reg(f, L, v->a);
        if (home >= 0) {
          unsigned val = x64_read_gpr(s, f, a, L, v->b, (unsigned)home);
          x64_mov(s, (unsigned)home, val);
          break;
        }
        int width = v->aux & 0xf;
        int is_f64 = (v->aux >> 5) & 1;
        if (!is_f64 && !air_mem_is_volatile(v) && !air_mem_has_unknown_mode(v) &&
            v->b >= b->start && v->b < i) {
          unsigned src_id = v->b;
          if (f->v[src_id].op == AIR_COPY && f->v[src_id].a >= b->start &&
              f->v[src_id].a < src_id)
            src_id = f->v[src_id].a;
          if (f->v[src_id].op == AIR_VGET && f->v[src_id].imm < f->nvars) {
            unsigned vid = (unsigned)f->v[src_id].imm;
            for (unsigned j = src_id; j > b->start; j--) {
              const AirValue *u = &f->v[j - 1u];
              if (u->op == AIR_VSET && u->imm == vid && !u->aux) { src_id = u->a; break; }
              if (u->op == AIR_CALL || u->op == AIR_RAW_ASM) break;
            }
          }
          if (src_id >= b->start && src_id < i && f->v[src_id].op == AIR_LOAD &&
              !air_mem_is_volatile(&f->v[src_id]) && !((unsigned)f->v[src_id].aux & 32u) &&
              ((int)((unsigned)f->v[src_id].aux & 15u)) == width &&
              x64_same_mem_addr_ssa(f, L, b, src_id, i)) {
            int clean = 1;
            for (unsigned j = src_id + 1u; j < i; j++) {
              AirOp uj = f->v[j].op;
              if (uj == AIR_STORE || uj == AIR_V128_STORE || uj == AIR_CALL ||
                  uj == AIR_RAW_ASM || uj == AIR_MEMCPY_SMALL || uj == AIR_MEMSET_SMALL ||
                  uj == AIR_ATOMIC_RMW || uj == AIR_ATOMIC_CAS || uj == AIR_X64_V128_MOVNTDQ) {
                clean = 0; break;
              }
            }
            if (clean) { zf_val = prev_zf; cmp_val = prev_cmp; break; }
          }
        }
        if (!is_f64) {
          int rdata = 0;
          int64_t rextra = 0;
          if (x64_rip_data_is_direct(f, a, L, b, i, NULL, &rdata, &rextra)) {
            unsigned val = x64_read_gpr(s, f, a, L, v->b, L->tmp0);
            unsigned site = x64_store_rip(s, val, width);
            if (!x64_record_blob_ref(off, site, rdata, rextra, 0)) return 0;
            break;
          }
        }
        const X64AddrPlan *ap = x64_addr_plan_at(L, i, 0);
        if (ap && !ap->is_lea) {
          int32_t disp = ap->disp;
          unsigned base;
          int literal = 0;
          uint64_t bits = 0;
          if (ap->base == X64_ADDR_FRAME_BASE) {
            int64_t fd = (int64_t)L->frame_base_disp + (int64_t)ap->disp;
            if (fd < INT32_MIN || fd > INT32_MAX) return 0;
            base = 5 /* rbp */;
            disp = (int32_t)fd;
          } else {
            literal = !f->nasms && ap->base < f->nv && f->v[ap->base].op == AIR_IMM;
            bits = literal ? f->v[ap->base].imm : 0;
            base = literal && base_end == s->len && base_literal == bits
                       ? L->tmp1
                       : x64_read_gpr(s, f, a, L, ap->base, L->tmp1);
          }
          int idx = -1;
          if (ap->index != X64_ADDR_NONE) {
            idx = (ap->index == ap->base)
                      ? (int)base
                      : (int)x64_read_gpr(s, f, a, L, ap->index, L->tmp2);
          }
          if (is_f64) {
            int svr, svsp;
            x64_selected_home(s, a, L, v->b, 0, &svr, &svsp);
            if (svr < 0 && x64_spill_is_fp_gpr(svsp)) {
              unsigned sgpr = x64_spill_fp_gpr(svsp);
              int st_w = (f->v[v->b].type == AIR_F32) ? 4 : 8;
              if (idx < 0) x64_store_mem(s, base, disp, sgpr, st_w);
              else x64_store_scaled_disp(s, base, (unsigned)idx, ap->scale, sgpr, st_w, disp);
            } else {
              unsigned xval = x64_read_xmm(s, f, a, L, v->b, x64_xmm_tmp0);
              if (idx < 0)
                x64_scalar_store(s, base, disp, xval, f->v[v->b].type == AIR_F32);
              else
                x64_scalar_store_scaled_disp(s, base, (unsigned)idx, ap->scale, disp, xval, f->v[v->b].type == AIR_F32);
            }
          } else {
            x64_store_integer_value(s, f, a, L, &store_literal, v->b, base, idx, ap->scale, disp, width);
            if (f->v[v->b].op != AIR_IMM && x64_reg_at(a, v->b, s->value_pos) >= 0 &&
                !literal) {
              zf_val = prev_zf; cmp_val = prev_cmp;
            }
          }
          base_end = literal ? s->len : UINT_MAX;
          base_literal = bits;
          break;
        }
        int folded = (f->v[v->a].op == AIR_FRAME_ADDR);
        int64_t fdisp = folded ? (int64_t)L->frame_base_disp + (int64_t)f->v[v->a].imm : 0;
        if (folded && fdisp >= INT32_MIN && fdisp <= INT32_MAX) {
          if (is_f64) {
            int svr, svsp;
            x64_selected_home(s, a, L, v->b, 0, &svr, &svsp);
            if (svr < 0 && x64_spill_is_fp_gpr(svsp)) {
              x64_store_mem(s, 5 /* rbp */, (int32_t)fdisp, x64_spill_fp_gpr(svsp),
                            f->v[v->b].type == AIR_F32 ? 4 : 8);
            } else {
              unsigned val = x64_read_xmm(s, f, a, L, v->b, x64_xmm_tmp0);
              x64_scalar_store(s, 5 /* rbp */, (int32_t)fdisp, val, f->v[v->b].type == AIR_F32);
            }
          } else {
            x64_store_integer_value(s, f, a, L, &store_literal, v->b, 5 /* rbp */, -1, 0, (int32_t)fdisp, width);
            if (f->v[v->b].op != AIR_IMM && x64_reg_at(a, v->b, s->value_pos) >= 0) {
              zf_val = prev_zf; cmp_val = prev_cmp;
            }
          }
        } else {
          unsigned addr = L->tmp1;
          int32_t disp = 0;
          if (a->spill[v->a] == AIR_FRAME_FOLDED)
            x64_frame_address(s, addr, fdisp);
          else
            addr = x64_read_gpr(s, f, a, L, v->a, addr);
          if (is_f64) {
            int svr, svsp;
            x64_selected_home(s, a, L, v->b, 0, &svr, &svsp);
            if (svr < 0 && x64_spill_is_fp_gpr(svsp)) {
              x64_store_mem(s, addr, disp, x64_spill_fp_gpr(svsp),
                            f->v[v->b].type == AIR_F32 ? 4 : 8);
            } else {
              unsigned val = x64_read_xmm(s, f, a, L, v->b, x64_xmm_tmp0);
              x64_scalar_store(s, addr, disp, val, f->v[v->b].type == AIR_F32);
            }
          } else {
            x64_store_integer_value(s, f, a, L, &store_literal, v->b, addr, -1, 0, disp, width);
            if (f->v[v->b].op != AIR_IMM && x64_reg_at(a, v->b, s->value_pos) >= 0 &&
                a->spill[v->a] != AIR_FRAME_FOLDED) {
              zf_val = prev_zf; cmp_val = prev_cmp;
            }
          }
        }
        break;
      }
      case AIR_X64_SEG_LOAD: {
        if (!air_x64_segment_mode_valid(v)) return 0;
        unsigned dst = a->reg[i] >= 0 ? (unsigned)a->reg[i] : L->tmp0;
        if (i == folded_tpoff_use && v->a == folded_tpoff_id && v->imm == 0) {
          const AirValue *tv = &f->v[folded_tpoff_id];
          unsigned site = x64_fs_tpoff_load(s, dst, v->aux & 15, (v->aux & 16) != 0);
          if (!x64_record_blob_ref(off, site, tv->aux, (int64_t)tv->imm, X64_REF_TPOFF32))
            return 0;
          folded_tpoff_id = folded_tpoff_use = UINT32_MAX;
          x64_store_result_gpr(s, a, L, i, dst);
          break;
        }
        unsigned addr = x64_read_gpr(s, f, a, L, v->a, L->tmp1);
        x64_put(s, v->imm ? 0x65 : 0x64, 1);
        x64_load_mem(s, dst, addr, 0, v->aux & 15, (v->aux & 16)!=0);
        x64_store_result_gpr(s, a, L, i, dst);
        break;
      }
      case AIR_X64_SEG_STORE: {
        if (!air_x64_segment_mode_valid(v)) return 0;
        if (i == folded_tpoff_use && v->a == folded_tpoff_id && v->imm == 0) {
          const AirValue *tv = &f->v[folded_tpoff_id];
          unsigned val = x64_read_gpr(s, f, a, L, v->b, L->tmp0);
          unsigned site = x64_fs_tpoff_store(s, val, v->aux & 15);
          if (!x64_record_blob_ref(off, site, tv->aux, (int64_t)tv->imm, X64_REF_TPOFF32))
            return 0;
          folded_tpoff_id = folded_tpoff_use = UINT32_MAX;
          break;
        }
        unsigned addr = x64_read_gpr(s, f, a, L, v->a, L->tmp1);
        unsigned val = x64_read_gpr(s, f, a, L, v->b, L->tmp0);
        x64_put(s, v->imm ? 0x65 : 0x64, 1);
        x64_store_mem(s, addr, 0, val, v->aux & 15);
        break;
      }
      case AIR_SEG_LOAD: {
        unsigned dst = a->reg[i] >= 0 ? (unsigned)a->reg[i] : L->tmp0;
        x64_seg_load(s, dst, (uint32_t)v->imm, AIR_X64_TLS_FS_SEGMENT);
        x64_store_result_gpr(s, a, L, i, dst);
        break;
      }
      case AIR_X64_ATOMIC_LOAD: {
        if (!air_x64_atomic_mode_valid(v)) return 0;
        unsigned addr=x64_read_gpr(s,f,a,L,v->a,L->tmp1);
        unsigned dst=a->reg[i]>=0?(unsigned)a->reg[i]:L->tmp0;
        /* A naturally aligned MOV supplies AMD64 acquire/SC load ordering
           and remains a mandatory scheduler barrier even when unused. */
        x64_load_mem(s,dst,addr,0,v->aux,0);
        if (a->last[i]!=i+1) x64_store_result_gpr(s,a,L,i,dst);
        break;
      }
      case AIR_X64_ATOMIC_EXCHANGE: {
        unsigned scratch=L->tmp0;
        if (!air_x64_atomic_mode_valid(v) || scratch==L->tmp1 ||
            (L->pinned_mask & ((1u<<scratch)|(1u<<L->tmp1)))) return 0;
        unsigned addr=x64_read_gpr(s,f,a,L,v->a,L->tmp1);
        if (addr==scratch) return 0; /* The allocator reserves scratch. */
        unsigned src=x64_read_gpr(s,f,a,L,v->b,scratch);
        if (src!=scratch) x64_mov(s,scratch,src);
        x64_atomic_exchange(s,addr,scratch,v->aux);
        if (a->last[i]!=i+1) {
          if (v->aux<4) x64_zext(s,scratch,scratch,v->aux);
          x64_store_result_gpr(s,a,L,i,scratch);
        }
        break;
      }
      case AIR_ATOMIC_CAS: {
        int width=v->aux;
        /* tmp1/tmp2 cannot be RAX: pick_temps puts it first, or
         * excludes it when pinned. Stage all inputs before changing RAX. */
        unsigned addr=L->tmp1, replacement=L->tmp2;
        if (!addr || !replacement || addr==replacement ||
            (L->pinned_mask & ((1u<<addr)|(1u<<replacement)))) {
          s->failed=1;
          break;
        }
        unsigned p=x64_read_gpr(s,f,a,L,v->a,addr);
        if (p!=addr) x64_mov(s,addr,p);
        unsigned r=x64_read_gpr(s,f,a,L,v->c,replacement);
        if (r!=replacement) x64_mov(s,replacement,r);
        int save_rax=L->tmp0!=0 || (L->pinned_mask&1);
        if (save_rax) x64_push(s,0);
        unsigned expected=x64_read_gpr(s,f,a,L,v->b,0);
        if (expected) x64_mov(s,0,expected);
        x64_put(s,0xf0,1);
        if (width==2) x64_put(s,0x66,1);
        if (width==1 && replacement>=4 && replacement<8 && addr<8) x64_put(s,0x40,1);
        else x64_put_rex_opt(s,width==8,replacement,0,addr);
        x64_put(s,0x0f,1);
        x64_put(s,width==1?0xb0:0xb1,1);
        x64_mem_disp(s,replacement,addr,0);
        if (width<8) x64_zext(s,addr,0,width);
        else x64_mov(s,addr,0);
        if (save_rax) x64_pop(s,0);
        x64_store_result_gpr(s,a,L,i,addr);
        break;
      }
      case AIR_ATOMIC_RMW: {
        AirRmw rmw = air_rmw_decode(v->aux);
        int width = (int)rmw.bytes;
        AirRmwOp rmw_op = rmw.op;
        unsigned dst = a->reg[i] >= 0 ? (unsigned)a->reg[i] : L->tmp0;
        unsigned addr = x64_read_gpr(s, f, a, L, v->a, L->tmp2);
        /* Liveness records i + 1 for the side effect alone; every
         * actual use is strictly later. Retain the same locked ordering. */
        if (a->last[i] == i + 1 && air_rmw_op_valid(rmw_op)) {
          unsigned val = x64_read_gpr(s, f, a, L, v->b, L->tmp1);
          x64_atomic_rmw_discard(s, addr, val, rmw_op, width);
          break;
        }
        if (rmw_op >= AIR_RMW_AND && addr == 0) {
          x64_mov(s, L->tmp2, addr);
          addr = L->tmp2;
        }
        unsigned val = x64_read_gpr(s, f, a, L, v->b, L->tmp1);
        /* The locked cmpxchg loop keeps the expected value in rax, so the
         * address and both scratch registers must be nonzero and mutually
         * distinct. A spilled address lands in tmp2, which previously
         * collided with the value scratch and clobbered the address before
         * the loop even loaded it. The result register is never a scratch
         * and is dead until the final store, so it can hold the address. */
        if (rmw_op >= AIR_RMW_AND && addr == L->tmp2 && dst != 0) {
          x64_mov(s, dst, addr);
          addr = dst;
        }
        unsigned sc1 = 0, sc2 = 0;
        unsigned picks[4] = {L->tmp1, L->tmp2, dst, val};
        for (unsigned j = 0; j < 3; ++j)
          if (picks[j] && picks[j] != addr) { sc1 = picks[j]; break; }
        for (unsigned j = 0; j < 4; ++j)
          if (picks[j] && picks[j] != addr && picks[j] != sc1) { sc2 = picks[j]; break; }
        if (!sc1 || !sc2) { s->failed = 1; break; }
        x64_atomic_rmw(s, dst, addr, val, sc1, sc2, rmw_op, width);
        if (width < 8) {
          if (rmw.signed_old) x64_sext(s, dst, dst, width);
          else x64_zext(s, dst, dst, width);
        }
        x64_store_result_gpr(s, a, L, i, dst);
        break;
      }
      case AIR_BITOP: {
        int op = (v->aux >> 1) & 3;
        int locked = v->aux & 1;
        unsigned dst = a->reg[i] >= 0 ? (unsigned)a->reg[i] : L->tmp0;
        unsigned addr = x64_read_gpr(s, f, a, L, v->a, L->tmp1);
        unsigned bit = x64_read_gpr(s, f, a, L, v->b, L->tmp2);
        x64_atomic_bit(s, dst, addr, bit, op, locked);
        x64_store_result_gpr(s, a, L, i, dst);
        break;
      }
      case AIR_V128_BIN_MEM: {
        static const uint8_t opcode[]={0xdb,0xeb,0xef}; /* pand, por, pxor */
        unsigned dst = x64_read_gpr(s, f, a, L, v->a, L->tmp0);
        unsigned lhs = x64_read_gpr(s, f, a, L, v->b, L->tmp1);
        unsigned rhs = x64_read_gpr(s, f, a, L, v->c, L->tmp2);
        x64_movdqu_ldst(s,x64_xmm_tmp0,lhs,0,0);
        x64_movdqu_ldst(s,x64_xmm_tmp1,rhs,0,0);
        x64_pd_op(s,opcode[v->aux],x64_xmm_tmp0,x64_xmm_tmp1);
        x64_movdqu_ldst(s,x64_xmm_tmp0,dst,0,1);
        x64_store_result_gpr(s,a,L,i,dst);
        break;
      }
      case AIR_V128_FMA_ACCUM_MEM: {
        unsigned dst=x64_read_gpr(s,f,a,L,v->a,L->tmp0);
        unsigned lhs=x64_read_gpr(s,f,a,L,v->b,L->tmp1);
        unsigned rhs=x64_read_gpr(s,f,a,L,v->c,L->tmp2);
        int wide=(v->imm&32u)!=0;
        int strict_ieee=(v->imm&1u)!=0;
        int is_f32=v->aux==4;
        if(strict_ieee){
          /* Strict IEEE-754 dst += lhs * rhs (two roundings, zero scratch-temp
           * store-to-load forwarding stalls; works on SSE2 and 256-bit AVX2). */
          if(wide){
            x64_ymm_load(s,x64_xmm_tmp0,lhs,0);
            x64_ymm_load(s,x64_xmm_tmp1,rhs,0);
            x64_vex256_map(s,x64_xmm_tmp0,x64_xmm_tmp0,x64_xmm_tmp1,is_f32?0:1,1);
            x64_put(s,0x59,1); /* vmulps/vmulpd */
            x64_put(s,x64_modrm(x64_xmm_tmp0,x64_xmm_tmp1),1);
            x64_ymm_load(s,x64_xmm_tmp1,dst,0);
            x64_vex256_map(s,x64_xmm_tmp0,x64_xmm_tmp1,x64_xmm_tmp0,is_f32?0:1,1);
            x64_put(s,0x58,1); /* vaddps/vaddpd */
            x64_put(s,x64_modrm(x64_xmm_tmp0,x64_xmm_tmp0),1);
            x64_ymm_store(s,x64_xmm_tmp0,dst,0);
          }else{
            x64_movdqu_ldst(s,x64_xmm_tmp0,lhs,0,0);
            x64_movdqu_ldst(s,x64_xmm_tmp1,rhs,0,0);
            if(s->use_vex_sse){
              x64_vex128_sib_w(s,x64_xmm_tmp0,x64_xmm_tmp0,x64_xmm_tmp1,0,is_f32?0:1,1,0);
              x64_put(s,0x59,1); /* vmulps/vmulpd */
              x64_put(s,x64_modrm(x64_xmm_tmp0,x64_xmm_tmp1),1);
              x64_movdqu_ldst(s,x64_xmm_tmp1,dst,0,0);
              x64_vex128_sib_w(s,x64_xmm_tmp0,x64_xmm_tmp1,x64_xmm_tmp0,0,is_f32?0:1,1,0);
              x64_put(s,0x58,1); /* vaddps/vaddpd */
              x64_put(s,x64_modrm(x64_xmm_tmp0,x64_xmm_tmp0),1);
            }else{
              if(!is_f32) x64_put(s,0x66,1);
              x64_put_rex_opt(s,0,x64_xmm_tmp0,0,x64_xmm_tmp1);
              x64_put(s,0x590f,2); /* mulps/mulpd */
              x64_put(s,x64_modrm(x64_xmm_tmp0,x64_xmm_tmp1),1);
              x64_movdqu_ldst(s,x64_xmm_tmp1,dst,0,0);
              if(!is_f32) x64_put(s,0x66,1);
              x64_put_rex_opt(s,0,x64_xmm_tmp0,0,x64_xmm_tmp1);
              x64_put(s,0x580f,2); /* addps/addpd */
              x64_put(s,x64_modrm(x64_xmm_tmp0,x64_xmm_tmp1),1);
            }
            x64_movdqu_ldst(s,x64_xmm_tmp0,dst,0,1);
          }
        }else if(wide){
          x64_ymm_load(s,x64_xmm_tmp0,dst,0);
          x64_ymm_load(s,x64_xmm_tmp1,lhs,0);
          x64_fmadd231_mem256(s,x64_xmm_tmp0,x64_xmm_tmp1,rhs,is_f32);
          x64_ymm_store(s,x64_xmm_tmp0,dst,0);
        }else{
          x64_movdqu_ldst(s,x64_xmm_tmp0,dst,0,0);
          x64_movdqu_ldst(s,x64_xmm_tmp1,lhs,0,0);
          x64_fmadd231_mem128(s,x64_xmm_tmp0,x64_xmm_tmp1,rhs,is_f32);
          x64_movdqu_ldst(s,x64_xmm_tmp0,dst,0,1);
        }
        x64_store_result_gpr(s,a,L,i,dst);
        break;
      }
      case AIR_V128_LANE_MEM: {
        unsigned lane=(unsigned)v->aux&~(unsigned)AIR_LANE_ACCUMULATE;
        if(lane==AIR_LANE_PAIR_ADD64||lane==AIR_LANE_PAIR_MUL32){
          unsigned dst=x64_read_gpr(s,f,a,L,v->a,L->tmp0);
          unsigned src=x64_read_gpr(s,f,a,L,v->b,L->tmp1);
          unsigned rhs=x64_read_gpr(s,f,a,L,v->c,L->tmp2);
          unsigned x=x64_xmm_tmp0, y=x64_xmm_tmp1;
          x64_movdqu_ldst(s,x,src,0,0);
          x64_movdqu_ldst(s,y,rhs,0,0);
          if(lane==AIR_LANE_PAIR_MUL32){
            x64_pd_op(s,0xef,y,x); /* key = X XOR Y */
            /* PMULUDQ reads only dwords 0 and 2: select key dwords 1 and 3. */
            if (pair_keep_x == -2) {
              pair_keep_x = x64_pair_keep_x_reg(f,L);
              if (pair_keep_x >= 0 && getenv("AIR_CV_TRACE"))
                fprintf(stderr,"AIR_X64_PAIR_KEEP_X xmm=%d\n",pair_keep_x);
            }
            unsigned hi = pair_keep_x >= 0 ? (unsigned)pair_keep_x : x;
            x64_pd_op_imm(s,0x70,hi,y,0xf5);
            x64_pd_op(s,0xf4,y,hi); /* PMULUDQ low/high dwords, full qword product */
            if (hi == x)
              x64_movdqu_ldst(s,x,src,0,0); /* no store yet; preserve overlap semantics */
          }
          x64_pd_op_imm(s,0x70,x,x,0x4e); /* swap adjacent qwords */
          x64_pd_op(s,0xd4,y,x);
          x64_movdqu_ldst(s,x,dst,0,0);
          x64_pd_op(s,0xd4,x,y);
          x64_movdqu_ldst(s,x,dst,0,1);
          x64_store_result_gpr(s,a,L,i,dst);
          break;
        }
        if(lane==AIR_LANE_SPLAT){
          unsigned dst=x64_read_gpr(s,f,a,L,v->a,L->tmp0);
          unsigned src=x64_read_gpr(s,f,a,L,v->b,L->tmp1);
          if(v->imm==4){
            x64_movdq_small_ldst(s,x64_xmm_tmp0,src,0,4,0);
            x64_pd_op_imm(s,0x70,x64_xmm_tmp0,x64_xmm_tmp0,0x00);
          }else if(v->imm==8){
            x64_movdq_small_ldst(s,x64_xmm_tmp0,src,0,8,0);
            x64_pd_op(s,0x6c,x64_xmm_tmp0,x64_xmm_tmp0);
          }else if(v->imm==2||v->imm==1){
            x64_load_mem(s,L->tmp2,src,0,(int)v->imm,0);
            x64_movq_i2f(s,x64_xmm_tmp0,L->tmp2,0);
            if(v->imm==1) x64_pd_op(s,0x60,x64_xmm_tmp0,x64_xmm_tmp0);
            x64_pd_op(s,0x61,x64_xmm_tmp0,x64_xmm_tmp0);
            x64_pd_op_imm(s,0x70,x64_xmm_tmp0,x64_xmm_tmp0,0x00);
          }else{ s->failed=1; break; }
          x64_movdqu_ldst(s,x64_xmm_tmp0,dst,0,1);
          x64_store_result_gpr(s,a,L,i,dst);
          break;
        }
        if(lane==AIR_LANE_WIDEN_Z||lane==AIR_LANE_WIDEN_S||lane==AIR_LANE_NARROW){
          unsigned dst=x64_read_gpr(s,f,a,L,v->a,L->tmp0);
          unsigned src=x64_read_gpr(s,f,a,L,v->b,L->tmp1);
          unsigned sw=(unsigned)(v->imm&15u), dw=(unsigned)((v->imm>>4)&15u);
          if(lane==AIR_LANE_NARROW){
            unsigned sb=(16u/sw)*dw;
            x64_movdqu_ldst(s,x64_xmm_tmp0,src,0,0);
            if(sw==2&&dw==1){
              x64_pshift_imm(s,0x71,6,x64_xmm_tmp0,8);
              x64_pshift_imm(s,0x71,2,x64_xmm_tmp0,8);
              x64_pd_op(s,0x67,x64_xmm_tmp0,x64_xmm_tmp0); /* packuswb */
            }else if(sw==4&&dw==2){
              x64_pshift_imm(s,0x72,6,x64_xmm_tmp0,16);
              x64_pshift_imm(s,0x72,4,x64_xmm_tmp0,16);
              x64_pd_op(s,0x6b,x64_xmm_tmp0,x64_xmm_tmp0); /* packssdw */
            }else if(sw==4&&dw==1){
              x64_pshift_imm(s,0x72,6,x64_xmm_tmp0,24);
              x64_pshift_imm(s,0x72,2,x64_xmm_tmp0,24);
              x64_pd_op(s,0x6b,x64_xmm_tmp0,x64_xmm_tmp0);
              x64_pd_op(s,0x67,x64_xmm_tmp0,x64_xmm_tmp0);
            }else if(sw==8&&dw==4){
              x64_pd_op_imm(s,0x70,x64_xmm_tmp0,x64_xmm_tmp0,0x08); /* pshufd */
            }else if(sw==8&&dw==2){
              x64_pd_op_imm(s,0x70,x64_xmm_tmp0,x64_xmm_tmp0,0x08);
              x64_pshift_imm(s,0x72,6,x64_xmm_tmp0,16);
              x64_pshift_imm(s,0x72,4,x64_xmm_tmp0,16);
              x64_pd_op(s,0x6b,x64_xmm_tmp0,x64_xmm_tmp0);
            }else{ s->failed=1; break; }
            x64_movdq_small_ldst(s,x64_xmm_tmp0,dst,0,sb,1);
          }else{
            unsigned sb=(16u/dw)*sw;
            x64_movdq_small_ldst(s,x64_xmm_tmp0,src,0,sb,0);
            if(lane==AIR_LANE_WIDEN_Z){
              x64_pd_op(s,0xef,x64_xmm_tmp1,x64_xmm_tmp1);
              if(sw==1) x64_pd_op(s,0x60,x64_xmm_tmp0,x64_xmm_tmp1);
              if(sw<=2&&dw>=4) x64_pd_op(s,0x61,x64_xmm_tmp0,x64_xmm_tmp1);
              if(dw==8) x64_pd_op(s,0x62,x64_xmm_tmp0,x64_xmm_tmp1);
            }else{
              if(sw==1&&dw==2){
                x64_pd_op(s,0x60,x64_xmm_tmp0,x64_xmm_tmp0);
                x64_pshift_imm(s,0x71,4,x64_xmm_tmp0,8);
              }else if(sw==1&&dw==4){
                x64_pd_op(s,0x60,x64_xmm_tmp0,x64_xmm_tmp0);
                x64_pd_op(s,0x61,x64_xmm_tmp0,x64_xmm_tmp0);
                x64_pshift_imm(s,0x72,4,x64_xmm_tmp0,24);
              }else if(sw==2&&dw==4){
                x64_pd_op(s,0x61,x64_xmm_tmp0,x64_xmm_tmp0);
                x64_pshift_imm(s,0x72,4,x64_xmm_tmp0,16);
              }else if(sw==2&&dw==8){
                x64_pd_op(s,0x61,x64_xmm_tmp0,x64_xmm_tmp0);
                x64_pshift_imm(s,0x72,4,x64_xmm_tmp0,16);
                x64_pd_op(s,0x6f,x64_xmm_tmp1,x64_xmm_tmp0);
                x64_pshift_imm(s,0x72,4,x64_xmm_tmp1,31);
                x64_pd_op(s,0x62,x64_xmm_tmp0,x64_xmm_tmp1);
              }else if(sw==4&&dw==8){
                x64_pd_op(s,0x6f,x64_xmm_tmp1,x64_xmm_tmp0);
                x64_pshift_imm(s,0x72,4,x64_xmm_tmp1,31);
                x64_pd_op(s,0x62,x64_xmm_tmp0,x64_xmm_tmp1);
              }else{ s->failed=1; break; }
            }
            x64_movdqu_ldst(s,x64_xmm_tmp0,dst,0,1);
          }
          x64_store_result_gpr(s,a,L,i,dst);
          break;
        }
        if(lane==AIR_LANE_MADDW_LO||lane==AIR_LANE_MADDW_HI){
          unsigned dst=x64_read_gpr(s,f,a,L,v->a,L->tmp0);
          unsigned lhs=x64_read_gpr(s,f,a,L,v->b,L->tmp1);
          unsigned rhs=x64_read_gpr(s,f,a,L,v->c,L->tmp2);
          x64_movdqu_ldst(s,x64_xmm_tmp0,rhs,0,0);
          x64_movdqu_ldst(s,x64_xmm_tmp1,lhs,0,0);
          x64_pd_op(s,0xf5,x64_xmm_tmp1,x64_xmm_tmp0); /* pmaddwd */
          x64_pd_op(s,0x6f,x64_xmm_tmp0,x64_xmm_tmp1); /* movdqa */
          x64_psrad_imm(s,x64_xmm_tmp0,31); /* psrad */
          x64_pd_op(s,lane==AIR_LANE_MADDW_LO?0x62:0x6a,
                    x64_xmm_tmp1,x64_xmm_tmp0); /* sign-extend */
          x64_movdqu_ldst(s,x64_xmm_tmp0,dst,0,0);
          x64_pd_op(s,0xd4,x64_xmm_tmp0,x64_xmm_tmp1); /* paddq */
          x64_movdqu_ldst(s,x64_xmm_tmp0,dst,0,1);
          x64_store_result_gpr(s,a,L,i,dst);
          break;
        }
        if(lane==AIR_LANE_ADDW32_LO||lane==AIR_LANE_ADDW32_HI){
          unsigned zero=x64_read_gpr(s,f,a,L,v->c,L->tmp2);
          unsigned src=x64_read_gpr(s,f,a,L,v->b,L->tmp1);
          unsigned dst=x64_read_gpr(s,f,a,L,v->a,L->tmp0);
          x64_movdqu_ldst(s,x64_xmm_tmp0,dst,0,0);
          x64_movdqu_ldst(s,x64_xmm_tmp1,src,0,0);
          x64_pd_op_mem(s,lane==AIR_LANE_ADDW32_LO?0x62:0x6a,x64_xmm_tmp1,zero,0);
          x64_pd_op(s,0xd4,x64_xmm_tmp0,x64_xmm_tmp1);
          x64_movdqu_ldst(s,x64_xmm_tmp0,dst,0,1);
          x64_store_result_gpr(s,a,L,i,dst);
          break;
        }
        int accumulate=((unsigned)v->aux&AIR_LANE_ACCUMULATE)!=0;
        if (lane==AIR_LANE_MUL && v->imm==4 && !(f->target_features&AIR_FEATURE_SSE4_1)) {
          /* SSE2 PMULUDQ produces qword products from even dwords. Compute
           * even/odd lanes separately, pack low dwords through a reserved
           * GPR (dst's address is materialized last), then interleave.
           * No memory-form alignment assumption and no writes to the
           * destination until all input reads are complete, even on alias. */
          unsigned lhs=x64_read_gpr(s,f,a,L,accumulate?v->a:v->b,L->tmp1);
          unsigned rhs=x64_read_gpr(s,f,a,L,accumulate?v->b:v->c,L->tmp2);
          unsigned x=x64_xmm_tmp0, y=x64_xmm_tmp1;
          x64_movdqu_ldst(s,x,lhs,0,0);
          x64_movdqu_ldst(s,y,rhs,0,0);
          x64_pd_op(s,0xf4,x,y);                /* p0/p2 qword products */
          x64_pd_op_imm(s,0x70,x,x,0x88);       /* low dwords p0,p2 */
          x64_movq_f2i(s,L->tmp0,x,0);
          x64_movdqu_ldst(s,x,lhs,0,0);
          x64_movdqu_ldst(s,y,rhs,0,0);
          x64_pd_op_imm(s,0x70,x,x,0xf5);       /* input lanes 1,1,3,3 */
          x64_pd_op_imm(s,0x70,y,y,0xf5);
          x64_pd_op(s,0xf4,x,y);                /* p1/p3 qword products */
          x64_pd_op_imm(s,0x70,x,x,0x88);
          x64_movq_i2f(s,y,L->tmp0,0);
          x64_pd_op(s,0x62,y,x);                /* p0,p1,p2,p3 (punpckldq) */
          unsigned dst=x64_read_gpr(s,f,a,L,v->a,L->tmp0);
          x64_movdqu_ldst(s,y,dst,0,1);
          x64_store_result_gpr(s,a,L,i,dst);
          break;
        }
        unsigned dst=x64_read_gpr(s,f,a,L,v->a,L->tmp0);
        unsigned lhs=x64_read_gpr(s,f,a,L,accumulate?v->a:v->b,L->tmp1);
        unsigned rhs=x64_read_gpr(s,f,a,L,accumulate?v->b:v->c,L->tmp2);
        x64_movdqu_ldst(s,x64_xmm_tmp0,lhs,0,0);
        x64_movdqu_ldst(s,x64_xmm_tmp1,rhs,0,0);
        switch(lane){
        case AIR_LANE_AND: x64_pd_op(s,0xdb,x64_xmm_tmp0,x64_xmm_tmp1); break;
        case AIR_LANE_ANDN: x64_pd_op(s,0xdf,x64_xmm_tmp0,x64_xmm_tmp1); break;
        case AIR_LANE_OR:  x64_pd_op(s,0xeb,x64_xmm_tmp0,x64_xmm_tmp1); break;
        case AIR_LANE_XOR: x64_pd_op(s,0xef,x64_xmm_tmp0,x64_xmm_tmp1); break;
        case AIR_LANE_ADD: {
          static const uint8_t code[4]={0xfc,0xfd,0xfe,0xd4};
          unsigned w=(unsigned)__builtin_ctz((unsigned)v->imm);
          x64_pd_op(s,code[w],x64_xmm_tmp0,x64_xmm_tmp1);
          break;
        }
        case AIR_LANE_SUB: {
          static const uint8_t code[4]={0xf8,0xf9,0xfa,0xfb};
          unsigned w=(unsigned)__builtin_ctz((unsigned)v->imm);
          x64_pd_op(s,code[w],x64_xmm_tmp0,x64_xmm_tmp1);
          break;
        }
        case AIR_LANE_SUBUS:
          if(v->imm==1) x64_pd_op(s,0xd8,x64_xmm_tmp0,x64_xmm_tmp1);
          else if(v->imm==2) x64_pd_op(s,0xd9,x64_xmm_tmp0,x64_xmm_tmp1);
          else s->failed=1;
          break;
        case AIR_LANE_FADD: case AIR_LANE_FSUB:
        case AIR_LANE_FMUL: case AIR_LANE_FDIV: {
          static const uint8_t fcode[4]={0x58,0x5c,0x59,0x5e};
          unsigned op=fcode[lane-AIR_LANE_FADD];
          if(v->imm==4) x64_ps_op(s,op,x64_xmm_tmp0,x64_xmm_tmp1);
          else if(v->imm==8) x64_pd_op(s,op,x64_xmm_tmp0,x64_xmm_tmp1);
          else s->failed=1;
          break;
        }
        case AIR_LANE_CMPEQ:
          if(v->imm<=4) x64_pd_op(s,0x74u+(unsigned)__builtin_ctz((unsigned)v->imm),x64_xmm_tmp0,x64_xmm_tmp1);
          else if(v->imm==8){
            x64_pd_op(s,0x76,x64_xmm_tmp0,x64_xmm_tmp1);
            x64_pd_op_imm(s,0x70,x64_xmm_tmp1,x64_xmm_tmp0,0xb1);
            x64_pd_op(s,0xdb,x64_xmm_tmp0,x64_xmm_tmp1);
          } else s->failed=1;
          break;
        case AIR_LANE_CMPSGT:
          if(v->imm<=4) x64_pd_op(s,0x64u+(unsigned)__builtin_ctz((unsigned)v->imm),x64_xmm_tmp0,x64_xmm_tmp1);
          else s->failed=1;
          break;
        case AIR_LANE_CMPSGE:
          if(v->imm<=4){
            x64_pd_op(s,0x64u+(unsigned)__builtin_ctz((unsigned)v->imm),x64_xmm_tmp1,x64_xmm_tmp0);
            x64_pd_op(s,0x76,x64_xmm_tmp0,x64_xmm_tmp0);
            x64_pd_op(s,0xef,x64_xmm_tmp0,x64_xmm_tmp1);
          } else s->failed=1;
          break;
        case AIR_LANE_MUL:
          if(v->imm==2) x64_pd_op(s,0xd5,x64_xmm_tmp0,x64_xmm_tmp1);
          else if(v->imm==4 && (f->target_features&AIR_FEATURE_SSE4_1))
            x64_pd_op38(s,0x40,x64_xmm_tmp0,x64_xmm_tmp1);
          else s->failed=1;
          break;
        case AIR_LANE_SHL: {
          static const uint8_t code[4]={0,0xf1,0xf2,0xf3};
          if(v->imm==1) s->failed=1; else x64_pd_op(s,code[__builtin_ctz((unsigned)v->imm)],x64_xmm_tmp0,x64_xmm_tmp1);
          break;
        }
        case AIR_LANE_SHR: {
          static const uint8_t code[4]={0,0xd1,0xd2,0xd3};
          if(v->imm==1) s->failed=1; else x64_pd_op(s,code[__builtin_ctz((unsigned)v->imm)],x64_xmm_tmp0,x64_xmm_tmp1);
          break;
        }
        case AIR_LANE_SAR: {
          static const uint8_t code[4]={0,0xe1,0xe2,0};
          if(v->imm==1||v->imm==8) s->failed=1; else x64_pd_op(s,code[__builtin_ctz((unsigned)v->imm)],x64_xmm_tmp0,x64_xmm_tmp1);
          break;
        }
        case AIR_LANE_MIN_U:
          if(v->imm==1)x64_pd_op(s,0xda,x64_xmm_tmp0,x64_xmm_tmp1);
          else if(v->imm==4&&!accumulate&&(f->target_features&AIR_FEATURE_SSE4_1))x64_pd_op38(s,0x3b,x64_xmm_tmp0,x64_xmm_tmp1);
          else s->failed=1; break;
        case AIR_LANE_MAX_U:
          if(v->imm==1)x64_pd_op(s,0xde,x64_xmm_tmp0,x64_xmm_tmp1);
          else if(v->imm==4&&!accumulate&&(f->target_features&AIR_FEATURE_SSE4_1))x64_pd_op38(s,0x3f,x64_xmm_tmp0,x64_xmm_tmp1);
          else s->failed=1; break;
        case AIR_LANE_MIN_S:
          if(v->imm==2) x64_pd_op(s,0xea,x64_xmm_tmp0,x64_xmm_tmp1);
          else if(v->imm==4&&!accumulate&&(f->target_features&AIR_FEATURE_SSE4_1))x64_pd_op38(s,0x39,x64_xmm_tmp0,x64_xmm_tmp1);
          else if(v->imm==4) {
            /* min = (a>b) ? b : a, with only two XMM scratch registers. */
            x64_pd_op(s,0x66,x64_xmm_tmp0,x64_xmm_tmp1);      /* mask=a>b */
            x64_pd_op_mem(s,0xdb,x64_xmm_tmp0,rhs,0);         /* mask&b */
            x64_movdqu_ldst(s,x64_xmm_tmp1,lhs,0,0);
            x64_pd_op_mem(s,0x66,x64_xmm_tmp1,rhs,0);         /* mask=a>b */
            x64_pd_op_mem(s,0xdf,x64_xmm_tmp1,lhs,0);         /* ~mask&a */
            x64_pd_op(s,0xeb,x64_xmm_tmp0,x64_xmm_tmp1);
          } else s->failed=1;
          break;
        case AIR_LANE_MAX_S:
          if(v->imm==2) x64_pd_op(s,0xee,x64_xmm_tmp0,x64_xmm_tmp1);
          else if(v->imm==4&&!accumulate&&(f->target_features&AIR_FEATURE_SSE4_1))x64_pd_op38(s,0x3d,x64_xmm_tmp0,x64_xmm_tmp1);
          else if(v->imm==4) {
            x64_pd_op(s,0x66,x64_xmm_tmp0,x64_xmm_tmp1);
            x64_pd_op_mem(s,0xdf,x64_xmm_tmp0,rhs,0);         /* ~mask&b */
            x64_movdqu_ldst(s,x64_xmm_tmp1,lhs,0,0);
            x64_pd_op_mem(s,0x66,x64_xmm_tmp1,rhs,0);
            x64_pd_op_mem(s,0xdb,x64_xmm_tmp1,lhs,0);
            x64_pd_op(s,0xeb,x64_xmm_tmp0,x64_xmm_tmp1);
          } else s->failed=1;
          break;
        default: s->failed=1; break;
        }
        if(s->failed) break;
        x64_movdqu_ldst(s,x64_xmm_tmp0,dst,0,1);
        x64_store_result_gpr(s,a,L,i,dst);
        break;
      }
      case AIR_V256_LANE_MEM: {
        unsigned lane=(unsigned)v->aux&~(unsigned)AIR_LANE_ACCUMULATE;
        if(lane==AIR_LANE_SPLAT){
          unsigned dst=x64_read_gpr(s,f,a,L,v->a,L->tmp0);
          unsigned src=x64_read_gpr(s,f,a,L,v->b,L->tmp1);
          unsigned op=v->imm==1?0x78u:v->imm==2?0x79u:v->imm==4?0x58u:v->imm==8?0x59u:0u;
          if(!op){ s->failed=1; break; }
          x64_vex256_map(s,x64_xmm_tmp0,0,src,1,2);
          x64_put(s,(uint8_t)op,1);
          x64_mem_disp(s,x64_xmm_tmp0,src,0);
          x64_ymm_store(s,x64_xmm_tmp0,dst,0);
          x64_store_result_gpr(s,a,L,i,dst);
          break;
        }
        if(lane==AIR_LANE_WIDEN_Z||lane==AIR_LANE_WIDEN_S||lane==AIR_LANE_NARROW){
          unsigned dst=x64_read_gpr(s,f,a,L,v->a,L->tmp0);
          unsigned src=x64_read_gpr(s,f,a,L,v->b,L->tmp1);
          unsigned sw=(unsigned)(v->imm&15u), dw=(unsigned)((v->imm>>4)&15u);
          if(lane==AIR_LANE_NARROW){
            unsigned sb=(16u/sw)*dw;
            for(unsigned half=0;half<2;++half){
              int32_t sd=(int32_t)(half*16u), dd=(int32_t)(half*sb);
              x64_movdqu_ldst(s,x64_xmm_tmp0,src,sd,0);
              if(sw==2&&dw==1){
                x64_pshift_imm(s,0x71,6,x64_xmm_tmp0,8);
                x64_pshift_imm(s,0x71,2,x64_xmm_tmp0,8);
                x64_pd_op(s,0x67,x64_xmm_tmp0,x64_xmm_tmp0);
              }else if(sw==4&&dw==2){
                x64_pshift_imm(s,0x72,6,x64_xmm_tmp0,16);
                x64_pshift_imm(s,0x72,4,x64_xmm_tmp0,16);
                x64_pd_op(s,0x6b,x64_xmm_tmp0,x64_xmm_tmp0);
              }else if(sw==4&&dw==1){
                x64_pshift_imm(s,0x72,6,x64_xmm_tmp0,24);
                x64_pshift_imm(s,0x72,2,x64_xmm_tmp0,24);
                x64_pd_op(s,0x6b,x64_xmm_tmp0,x64_xmm_tmp0);
                x64_pd_op(s,0x67,x64_xmm_tmp0,x64_xmm_tmp0);
              }else if(sw==8&&dw==4){
                x64_pd_op_imm(s,0x70,x64_xmm_tmp0,x64_xmm_tmp0,0x08);
              }else if(sw==8&&dw==2){
                x64_pd_op_imm(s,0x70,x64_xmm_tmp0,x64_xmm_tmp0,0x08);
                x64_pshift_imm(s,0x72,6,x64_xmm_tmp0,16);
                x64_pshift_imm(s,0x72,4,x64_xmm_tmp0,16);
                x64_pd_op(s,0x6b,x64_xmm_tmp0,x64_xmm_tmp0);
              }else{ s->failed=1; break; }
              x64_movdq_small_ldst(s,x64_xmm_tmp0,dst,dd,sb,1);
            }
          }else{
            unsigned base_op=lane==AIR_LANE_WIDEN_Z?0x30u:0x20u;
            unsigned off=sw==1?(dw==2?0u:dw==4?1u:2u):sw==2?(dw==4?3u:4u):5u;
            x64_vex256_map(s,x64_xmm_tmp0,0,src,1,2);
            x64_put(s,(uint8_t)(base_op+off),1);
            x64_mem_disp(s,x64_xmm_tmp0,src,0);
            x64_ymm_store(s,x64_xmm_tmp0,dst,0);
          }
          x64_store_result_gpr(s,a,L,i,dst);
          break;
        }
        if(lane==AIR_LANE_MADDW_LO||lane==AIR_LANE_MADDW_HI){ s->failed=1; break; }
        if(lane==AIR_LANE_ADDW32_LO||lane==AIR_LANE_ADDW32_HI){
          unsigned zero=x64_read_gpr(s,f,a,L,v->c,L->tmp2);
          unsigned src=x64_read_gpr(s,f,a,L,v->b,L->tmp1);
          unsigned dst=x64_read_gpr(s,f,a,L,v->a,L->tmp0);
          x64_ymm_load(s,x64_xmm_tmp0,dst,0);
          x64_ymm_load(s,x64_xmm_tmp1,src,0);
          x64_ymm_op_mem(s,x64_xmm_tmp1,x64_xmm_tmp1,zero,1,
                         lane==AIR_LANE_ADDW32_LO?0x62:0x6a);
          x64_ymm_op(s,x64_xmm_tmp0,x64_xmm_tmp0,x64_xmm_tmp1,1,0xd4);
          x64_ymm_store(s,x64_xmm_tmp0,dst,0);
          x64_store_result_gpr(s,a,L,i,dst);
          break;
        }
        int accumulate=((unsigned)v->aux&AIR_LANE_ACCUMULATE)!=0;
        unsigned dst=x64_read_gpr(s,f,a,L,v->a,L->tmp0);
        unsigned lhs=x64_read_gpr(s,f,a,L,accumulate?v->a:v->b,L->tmp1);
        unsigned rhs=x64_read_gpr(s,f,a,L,accumulate?v->b:v->c,L->tmp2);
        x64_ymm_load(s,x64_xmm_tmp0,lhs,0);
        x64_ymm_load(s,x64_xmm_tmp1,rhs,0);
        switch(lane){
        case AIR_LANE_AND: x64_ymm_op(s,x64_xmm_tmp0,x64_xmm_tmp0,x64_xmm_tmp1,1,0xdb); break;
        case AIR_LANE_ANDN: x64_ymm_op(s,x64_xmm_tmp0,x64_xmm_tmp0,x64_xmm_tmp1,1,0xdf); break;
        case AIR_LANE_OR:  x64_ymm_op(s,x64_xmm_tmp0,x64_xmm_tmp0,x64_xmm_tmp1,1,0xeb); break;
        case AIR_LANE_XOR: x64_ymm_op(s,x64_xmm_tmp0,x64_xmm_tmp0,x64_xmm_tmp1,1,0xef); break;
        case AIR_LANE_ADD: {
          static const uint8_t code[4]={0xfc,0xfd,0xfe,0xd4};
          x64_ymm_op(s,x64_xmm_tmp0,x64_xmm_tmp0,x64_xmm_tmp1,1,code[__builtin_ctz((unsigned)v->imm)]);
          break;
        }
        case AIR_LANE_SUB: {
          static const uint8_t code[4]={0xf8,0xf9,0xfa,0xfb};
          x64_ymm_op(s,x64_xmm_tmp0,x64_xmm_tmp0,x64_xmm_tmp1,1,code[__builtin_ctz((unsigned)v->imm)]);
          break;
        }
        case AIR_LANE_SUBUS:
          if(v->imm==1) x64_ymm_op(s,x64_xmm_tmp0,x64_xmm_tmp0,x64_xmm_tmp1,1,0xd8);
          else if(v->imm==2) x64_ymm_op(s,x64_xmm_tmp0,x64_xmm_tmp0,x64_xmm_tmp1,1,0xd9);
          else s->failed=1;
          break;
        case AIR_LANE_FADD: case AIR_LANE_FSUB:
        case AIR_LANE_FMUL: case AIR_LANE_FDIV: {
          static const uint8_t fcode[4]={0x58,0x5c,0x59,0x5e};
          unsigned op=fcode[lane-AIR_LANE_FADD];
          if(v->imm==4) x64_ymm_op(s,x64_xmm_tmp0,x64_xmm_tmp0,x64_xmm_tmp1,0,op);
          else if(v->imm==8) x64_ymm_op(s,x64_xmm_tmp0,x64_xmm_tmp0,x64_xmm_tmp1,1,op);
          else s->failed=1;
          break;
        }
        case AIR_LANE_CMPEQ:
          if(v->imm<=4) x64_ymm_op(s,x64_xmm_tmp0,x64_xmm_tmp0,x64_xmm_tmp1,1,0x74u+(unsigned)__builtin_ctz((unsigned)v->imm));
          else if(v->imm==8){
            x64_vex256_map(s,x64_xmm_tmp0,x64_xmm_tmp0,x64_xmm_tmp1,1,2);
            x64_put(s,0x29,1);
            x64_put(s,(uint8_t)(0xc0u|((x64_xmm_tmp0&7u)<<3)|(x64_xmm_tmp1&7u)),1);
          } else s->failed=1;
          break;
        case AIR_LANE_CMPSGT:
          if(v->imm<=4) x64_ymm_op(s,x64_xmm_tmp0,x64_xmm_tmp0,x64_xmm_tmp1,1,0x64u+(unsigned)__builtin_ctz((unsigned)v->imm));
          else s->failed=1;
          break;
        case AIR_LANE_CMPSGE:
          if(v->imm<=4){
            x64_ymm_op(s,x64_xmm_tmp1,x64_xmm_tmp1,x64_xmm_tmp0,1,0x64u+(unsigned)__builtin_ctz((unsigned)v->imm));
            x64_ymm_op(s,x64_xmm_tmp0,x64_xmm_tmp0,x64_xmm_tmp0,1,0x76);
            x64_ymm_op(s,x64_xmm_tmp0,x64_xmm_tmp1,x64_xmm_tmp0,1,0xef);
          } else s->failed=1;
          break;
        case AIR_LANE_MUL:
          if(v->imm==2) x64_ymm_op(s,x64_xmm_tmp0,x64_xmm_tmp0,x64_xmm_tmp1,1,0xd5);
          else if(v->imm==4 && (f->target_features&AIR_FEATURE_SSE4_1)) {
            x64_vex256_map(s,x64_xmm_tmp0,x64_xmm_tmp0,x64_xmm_tmp1,1,2);
            x64_put(s,0x40,1);
            x64_put(s,(uint8_t)(0xc0u|((x64_xmm_tmp0&7u)<<3)|(x64_xmm_tmp1&7u)),1);
          } else s->failed=1;
          break;
        case AIR_LANE_SHL: {
          static const uint8_t code[4]={0,0xf1,0xf2,0xf3};
          if(v->imm==1) s->failed=1; else x64_ymm_op(s,x64_xmm_tmp0,x64_xmm_tmp0,x64_xmm_tmp1,1,code[__builtin_ctz((unsigned)v->imm)]);
          break;
        }
        case AIR_LANE_SHR: {
          static const uint8_t code[4]={0,0xd1,0xd2,0xd3};
          if(v->imm==1) s->failed=1; else x64_ymm_op(s,x64_xmm_tmp0,x64_xmm_tmp0,x64_xmm_tmp1,1,code[__builtin_ctz((unsigned)v->imm)]);
          break;
        }
        case AIR_LANE_SAR: {
          static const uint8_t code[4]={0,0xe1,0xe2,0};
          if(v->imm==1||v->imm==8) s->failed=1; else x64_ymm_op(s,x64_xmm_tmp0,x64_xmm_tmp0,x64_xmm_tmp1,1,code[__builtin_ctz((unsigned)v->imm)]);
          break;
        }
        case AIR_LANE_MIN_U:
          if(v->imm==1)x64_ymm_op(s,x64_xmm_tmp0,x64_xmm_tmp0,x64_xmm_tmp1,1,0xda);
          else if(v->imm==4)x64_ymm_op38(s,x64_xmm_tmp0,x64_xmm_tmp0,x64_xmm_tmp1,1,0x3b);else s->failed=1; break;
        case AIR_LANE_MAX_U:
          if(v->imm==1)x64_ymm_op(s,x64_xmm_tmp0,x64_xmm_tmp0,x64_xmm_tmp1,1,0xde);
          else if(v->imm==4)x64_ymm_op38(s,x64_xmm_tmp0,x64_xmm_tmp0,x64_xmm_tmp1,1,0x3f);else s->failed=1; break;
        case AIR_LANE_MIN_S:
          if(v->imm==2) x64_ymm_op(s,x64_xmm_tmp0,x64_xmm_tmp0,x64_xmm_tmp1,1,0xea);
          else if(v->imm==4&&!accumulate)x64_ymm_op38(s,x64_xmm_tmp0,x64_xmm_tmp0,x64_xmm_tmp1,1,0x39);
          else if(v->imm==4) {
            x64_ymm_op(s,x64_xmm_tmp0,x64_xmm_tmp0,x64_xmm_tmp1,1,0x66);
            x64_ymm_op_mem(s,x64_xmm_tmp0,x64_xmm_tmp0,rhs,1,0xdb);
            x64_ymm_load(s,x64_xmm_tmp1,lhs,0);
            x64_ymm_op_mem(s,x64_xmm_tmp1,x64_xmm_tmp1,rhs,1,0x66);
            x64_ymm_op_mem(s,x64_xmm_tmp1,x64_xmm_tmp1,lhs,1,0xdf);
            x64_ymm_op(s,x64_xmm_tmp0,x64_xmm_tmp0,x64_xmm_tmp1,1,0xeb);
          } else s->failed=1;
          break;
        case AIR_LANE_MAX_S:
          if(v->imm==2) x64_ymm_op(s,x64_xmm_tmp0,x64_xmm_tmp0,x64_xmm_tmp1,1,0xee);
          else if(v->imm==4&&!accumulate)x64_ymm_op38(s,x64_xmm_tmp0,x64_xmm_tmp0,x64_xmm_tmp1,1,0x3d);
          else if(v->imm==4) {
            x64_ymm_op(s,x64_xmm_tmp0,x64_xmm_tmp0,x64_xmm_tmp1,1,0x66);
            x64_ymm_op_mem(s,x64_xmm_tmp0,x64_xmm_tmp0,rhs,1,0xdf);
            x64_ymm_load(s,x64_xmm_tmp1,lhs,0);
            x64_ymm_op_mem(s,x64_xmm_tmp1,x64_xmm_tmp1,rhs,1,0x66);
            x64_ymm_op_mem(s,x64_xmm_tmp1,x64_xmm_tmp1,lhs,1,0xdb);
            x64_ymm_op(s,x64_xmm_tmp0,x64_xmm_tmp0,x64_xmm_tmp1,1,0xeb);
          } else s->failed=1;
          break;
        default: s->failed=1; break;
        }
        if(s->failed) break;
        x64_ymm_store(s,x64_xmm_tmp0,dst,0);
        x64_store_result_gpr(s,a,L,i,dst);
        break;
      }
      case AIR_X64_V256_CMP: {
        unsigned dst=x64_read_gpr(s,f,a,L,v->a,L->tmp0);
        unsigned lhs=x64_read_gpr(s,f,a,L,v->b,L->tmp1);
        unsigned rhs=x64_read_gpr(s,f,a,L,v->c,L->tmp2);
        unsigned x=x64_xmm_tmp0, y=x64_xmm_tmp1;
        x64_ymm_load(s,x,lhs,0);
        x64_ymm_load(s,y,rhs,0);
        if(v->aux<3){
          x64_ymm_op(s,x,x,y,1,0x74u+(unsigned)v->aux); /* vpcmpeq{b,w,d} */
        }else if(v->aux<6){
          x64_ymm_op(s,y,y,x,1,0x64u+(unsigned)(v->aux-3)); /* b > a */
          x64_ymm_op(s,x,x,x,1,0x76); /* all ones */
          x64_ymm_op(s,x,y,x,1,0xef); /* !(b > a) */
        }else if(v->aux<9){
          x64_ymm_op(s,x,x,y,1,0x64u+(unsigned)(v->aux-6)); /* vpcmpgt{b,w,d} */
        }else if(v->aux==9){
          x64_vex256_map(s,x,x,y,1,2);
          x64_put(s,0x29,1); /* vpcmpeqq */
          x64_put(s,(uint8_t)(0xc0u|((x&7u)<<3)|(y&7u)),1);
        }else{ s->failed=1; break; }
        x64_ymm_store(s,x,dst,0);
        x64_store_result_gpr(s,a,L,i,dst);
        break;
      }
      case AIR_X64_V256_MOVEMASK: {
        unsigned dst=a->reg[i]>=0?(unsigned)a->reg[i]:L->tmp0;
        unsigned src=x64_read_gpr(s,f,a,L,v->a,L->tmp1);
        x64_ymm_load(s,x64_xmm_tmp0,src,0);
        x64_vex256(s,dst,0,x64_xmm_tmp0,1);
        x64_put(s,0xd7,1);
        x64_put(s,(uint8_t)(0xc0u|((dst&7u)<<3)|(x64_xmm_tmp0&7u)),1);
        x64_store_result_gpr(s,a,L,i,dst);
        break;
      }
      case AIR_SVEC_REDUCE: {
        if (!x64_can_reduce(f, v)) { s->failed = 1; break; }
        unsigned src = x64_read_xmm(s, f, a, L, v->a, x64_xmm_tmp0);
        unsigned dst = a->reg[i] >= 0 ? (unsigned)a->reg[i] : L->tmp0;
        x64_reduce(s, f->v[v->a].vec_bytes, src, dst, (AirType)v->imm, v->aux == AIR_LANE_XOR);
        x64_store_result_gpr(s, a, L, i, dst);
        break;
      }
      case AIR_V128_LOAD: {
        if (v->aux != AIR_VEC_MEM_ALIGNED && L->holes && L->holes->simd &&
            x64_vec_mem_rhs_mode(f, a, L, b, i)) {
          vec_mem_at = i + 1;
          vec_base = (unsigned)x64_optional_reg(L, a, v->a, i);
          break;
        }
        unsigned dst=a->reg[i]>=0?(unsigned)a->reg[i]:x64_xmm_tmp0;
        unsigned vb=air_val_vec_bytes(v);
        const X64AddrPlan *ap = v->aux == AIR_VEC_MEM_ALIGNED ? NULL : x64_addr_plan_at(L, i, 0);
        if (ap && !ap->is_lea) {
          int32_t disp = ap->disp;
          unsigned base;
          if (ap->base == X64_ADDR_FRAME_BASE) {
            int64_t fd = (int64_t)L->frame_base_disp + (int64_t)ap->disp;
            if (fd < INT32_MIN || fd > INT32_MAX) return 0;
            base = 5 /* rbp */; disp = (int32_t)fd;
          } else {
            base = x64_read_gpr(s, f, a, L, ap->base, L->tmp1);
          }
          int idx = ap->index == X64_ADDR_NONE ? -1
                  : (ap->index == ap->base ? (int)base
                                           : (int)x64_read_gpr(s, f, a, L, ap->index, L->tmp2));
          x64_vec_load_scaled_disp(s, vb, dst, base, idx, ap->scale, disp);
          x64_store_result_vec(s, a, L, i, vb, dst);
          break;
        }
        unsigned addr=x64_read_gpr(s,f,a,L,v->a,L->tmp0);
        if (v->aux == AIR_VEC_MEM_ALIGNED) {
          if (vb == 32u) x64_ymm_load_aligned(s, dst, addr, 0);
          else if (vb == 16u) x64_movaps_ldst(s, dst, addr, 0, 0);
          else x64_vec_load(s, vb, dst, addr, 0);
        } else if (vb == 32u && v->aux >= 1 && v->aux <= 6) {
          /* AVX2 widening loads: vpmovsx{bd,wd,dq} (0x21,0x23,0x25) and
           * vpmovzx{bd,wd,dq} (0x31,0x33,0x35) directly from memory into YMM. */
          static const uint8_t wop[6] = {0x21, 0x23, 0x25, 0x31, 0x33, 0x35};
          x64_vex256_map_w(s, dst, 0, addr, 1, 2, 0);
          x64_put(s, wop[v->aux - 1], 1);
          x64_mem_disp(s, dst, addr, 0);
        } else if (vb == 16u && v->aux >= 1 && v->aux <= 6) {
          /* SSE2 / VEX.128 widening loads (1..3 signed, 4..6 unsigned). */
          unsigned tmp = x64_xmm_tmp1;
          unsigned nbytes = (v->aux == 1 || v->aux == 4) ? 4u : 8u;
          x64_movdq_small_ldst(s, dst, addr, 0, nbytes, 0);
          if (v->aux >= 4) {
            x64_pd_op(s, 0xef, tmp, tmp); /* pxor tmp, tmp */
            if (v->aux == 4) {
              x64_pd_op(s, 0x60, dst, tmp); /* punpcklbw */
              x64_pd_op(s, 0x61, dst, tmp); /* punpcklwd */
            } else if (v->aux == 5) {
              x64_pd_op(s, 0x61, dst, tmp); /* punpcklwd */
            } else {
              x64_pd_op(s, 0x62, dst, tmp); /* punpckldq */
            }
          } else if (v->aux == 1) {
            x64_pd_op(s, 0x60, dst, dst);
            x64_pd_op(s, 0x61, dst, dst);
            x64_pshift_imm(s, 0x72, 4, dst, 24); /* psrad 24 */
          } else if (v->aux == 2) {
            x64_pd_op(s, 0x61, dst, dst);
            x64_pshift_imm(s, 0x72, 4, dst, 16); /* psrad 16 */
          } else {
            x64_movapd(s, tmp, dst);
            x64_pshift_imm(s, 0x72, 4, tmp, 31); /* psrad 31 */
            x64_pd_op(s, 0x62, dst, tmp);       /* punpckldq */
          }
        } else {
          x64_vec_load(s,vb,dst,addr,0);
        }
        x64_store_result_vec(s,a,L,i,vb,dst);
        break;
      }
      case AIR_V128_STORE: {
        unsigned val=x64_read_xmm(s,f,a,L,v->b,x64_xmm_tmp0);
        unsigned vb=air_val_vec_bytes(&f->v[v->b]);
        const X64AddrPlan *ap = v->aux == AIR_VEC_MEM_ALIGNED ? NULL : x64_addr_plan_at(L, i, 0);
        if (ap && !ap->is_lea) {
          int32_t disp = ap->disp;
          unsigned base;
          if (ap->base == X64_ADDR_FRAME_BASE) {
            int64_t fd = (int64_t)L->frame_base_disp + (int64_t)ap->disp;
            if (fd < INT32_MIN || fd > INT32_MAX) return 0;
            base = 5 /* rbp */; disp = (int32_t)fd;
          } else {
            base = x64_read_gpr(s, f, a, L, ap->base, L->tmp1);
          }
          int idx = ap->index == X64_ADDR_NONE ? -1
                  : (ap->index == ap->base ? (int)base
                                           : (int)x64_read_gpr(s, f, a, L, ap->index, L->tmp2));
          x64_vec_store_scaled_disp(s, vb, val, base, idx, ap->scale, disp);
          break;
        }
        unsigned addr=x64_read_gpr(s,f,a,L,v->a,L->tmp0);
        if (v->aux == AIR_VEC_MEM_ALIGNED) {
          if (vb == 32u) x64_ymm_store_aligned(s, val, addr, 0);
          else if (vb == 16u) x64_movaps_ldst(s, val, addr, 0, 1);
          else x64_vec_store(s, vb, val, addr, 0);
        } else {
          x64_vec_store(s,vb,val,addr,0);
        }
        break;
      }
      case AIR_V128_BIN_RR: {
        unsigned addr=x64_read_gpr(s,f,a,L,v->a,L->tmp0);
        unsigned x=x64_read_xmm(s,f,a,L,v->b,x64_xmm_tmp0);
        unsigned y=x64_read_xmm(s,f,a,L,v->c,x64_xmm_tmp1);
        static const uint8_t code[]={0xdb,0xeb,0xef};
        x64_pd_op(s,code[v->aux],x,y);
        x64_movdqu_ldst(s,x,addr,0,1);
        x64_store_result_gpr(s,a,L,i,addr);
        break;
      }
      case AIR_V128_LANE_RR: {
        unsigned vb = air_val_vec_bytes(v);
        if (v->aux == AIR_LANE_PAIR_ADD64 || v->aux == AIR_LANE_PAIR_MUL32) {
          /* A pure term, not a destructive memory accumulator. The two fixed
           * temps never alias assigned inputs; delay the result write until both
           * inputs have been consumed, including when a colored home is shared. */
          unsigned t = x64_xmm_tmp0, k = x64_xmm_tmp1;
          unsigned x = x64_read_xmm(s, f, a, L, v->a, t);
          unsigned y = x64_read_xmm(s, f, a, L, v->b, k);
          x64_movapd(s, k, y);
          if (v->aux == AIR_LANE_PAIR_MUL32) {
            x64_pd_op(s, 0xef, k, x);
            x64_pd_op_imm(s, 0x70, t, k, 0xf5);
            x64_pd_op(s, 0xf4, k, t);
            /* Only a private SSA spill can need reloading, never user memory. */
            x = x64_read_xmm(s, f, a, L, v->a, t);
          }
          x64_pd_op_imm(s, 0x70, t, x, 0x4e);
          x64_pd_op(s, 0xd4, k, t);
          x64_store_result_vec(s, a, L, i, vb, k);
          break;
        }
        if (i == vec_mem_at) {
          unsigned dst = a->reg[i] >= 0 ? (unsigned)a->reg[i] : x64_xmm_tmp0;
          unsigned lhs = (unsigned)x64_optional_reg(L, a, v->a, i);
          unsigned pp = 1u, wbit = (v->imm == 8) ? 1u : 0u, op = 0;
          switch ((unsigned)v->aux) {
          case AIR_LANE_ADD:  op = (v->imm == 8) ? 0xd4u : 0xfeu; break;
          case AIR_LANE_XOR:  op = 0xefu; wbit = 1u; break;
          case AIR_LANE_FADD: op = 0x58u; pp = (v->imm == 4) ? 0u : 1u; break;
          case AIR_LANE_FSUB: op = 0x5cu; pp = (v->imm == 4) ? 0u : 1u; break;
          case AIR_LANE_FMUL: op = 0x59u; pp = (v->imm == 4) ? 0u : 1u; break;
          case AIR_LANE_FMIN: op = 0x5du; pp = (v->imm == 4) ? 0u : 1u; break;
          case AIR_LANE_FMAX: op = 0x5fu; pp = (v->imm == 4) ? 0u : 1u; break;
          default: s->failed = 1; break;
          }
          if (vb == 32) {
            x64_ymm_op_mem(s, dst, lhs, vec_base, pp, op);
          } else {
            x64_evex512(s, dst, lhs, vec_base, pp, 1, wbit);
            x64_put(s, op, 1);
            x64_evex_mem_disp(s, dst, vec_base, 0);
          }
          x64_store_result_vec(s, a, L, i, vb, dst);
          break;
        }
        if (vb == 64u) {
          /* Pure AVX-512F EVEX.512 register-SSA lane op (zmm0..zmm15).
           * Uses vpandq/vporq/vpxorq/vpandnq (AVX-512F) rather than vandpd (AVX-512DQ). */
          unsigned dst=a->reg[i]>=0?(unsigned)a->reg[i]:x64_xmm_tmp0;
          unsigned lhs=x64_read_xmm(s,f,a,L,v->a,x64_xmm_tmp0);
          unsigned rhs=(v->aux==AIR_LANE_FSQRT || v->aux==AIR_LANE_I32_TO_F32)
                       ? lhs : x64_read_xmm(s,f,a,L,v->b,x64_xmm_tmp1);
          unsigned w=(v->imm==8)?1u:0u;
          unsigned fpp=(v->imm==4)?0u:1u;
          switch ((unsigned)v->aux) {
          case AIR_LANE_FADD:  x64_zmm_op(s,dst,lhs,rhs,fpp,1,w,0x58); break;
          case AIR_LANE_FSUB:  x64_zmm_op(s,dst,lhs,rhs,fpp,1,w,0x5c); break;
          case AIR_LANE_FMUL:  x64_zmm_op(s,dst,lhs,rhs,fpp,1,w,0x59); break;
          case AIR_LANE_FDIV:  x64_zmm_op(s,dst,lhs,rhs,fpp,1,w,0x5e); break;
          case AIR_LANE_FMIN:  x64_zmm_op(s,dst,lhs,rhs,fpp,1,w,0x5d); break;
          case AIR_LANE_FMAX:  x64_zmm_op(s,dst,lhs,rhs,fpp,1,w,0x5f); break;
          case AIR_LANE_FSQRT: x64_zmm_op(s,dst,0,lhs,fpp,1,w,0x51); break;
          case AIR_LANE_I32_TO_F32: x64_zmm_op(s,dst,0,lhs,0,1,0,0x5b); break;
          case AIR_LANE_ADD:   x64_zmm_op(s,dst,lhs,rhs,1,1,w,w?0xd4u:0xfeu); break;
          case AIR_LANE_SUB:   x64_zmm_op(s,dst,lhs,rhs,1,1,w,w?0xfbu:0xfau); break;
          case AIR_LANE_MUL:   x64_zmm_op(s,dst,lhs,rhs,1,2,0,0x40); break; /* vpmulld */
          case AIR_LANE_AND:   x64_zmm_op(s,dst,lhs,rhs,1,1,1,0xdb); break; /* vpandq */
          case AIR_LANE_ANDN:  x64_zmm_op(s,dst,lhs,rhs,1,1,1,0xdf); break; /* vpandnq */
          case AIR_LANE_OR:    x64_zmm_op(s,dst,lhs,rhs,1,1,1,0xeb); break; /* vporq */
          case AIR_LANE_XOR:   x64_zmm_op(s,dst,lhs,rhs,1,1,1,0xef); break; /* vpxorq */
          case AIR_LANE_UNPACKLO: x64_zmm_op(s,dst,lhs,rhs,fpp,1,w,0x14); break;
          case AIR_LANE_UNPACKHI: x64_zmm_op(s,dst,lhs,rhs,fpp,1,w,0x15); break;
          default: s->failed = 1; break;
          }
          x64_store_result_vec(s,a,L,i,64u,dst);
          break;
        }
        if (vb == 32u) {
          /* 3-address VEX.256 register-SSA lane op: non-destructive dst = lhs OP rhs. */
          unsigned dst=a->reg[i]>=0?(unsigned)a->reg[i]:x64_xmm_tmp0;
          unsigned lhs=x64_read_xmm(s,f,a,L,v->a,x64_xmm_tmp0);
          unsigned rhs=(v->aux==AIR_LANE_FSQRT || v->aux==AIR_LANE_SCAN_ADD ||
                        v->aux==AIR_LANE_SPLAT_LAST || v->aux==AIR_LANE_I32_TO_F32 ||
                        v->aux==AIR_LANE_SHL || v->aux==AIR_LANE_SHR ||
                        v->aux==AIR_LANE_ROTL)
                       ? lhs : x64_read_xmm(s,f,a,L,v->b,x64_xmm_tmp1);
          unsigned pp=((v->imm&0xffu)==4u)?0u:1u;
          switch ((unsigned)v->aux) {
          case AIR_LANE_FADD:  x64_ymm_op(s,dst,lhs,rhs,pp,0x58); break;
          case AIR_LANE_FSUB:  x64_ymm_op(s,dst,lhs,rhs,pp,0x5c); break;
          case AIR_LANE_FMUL:  x64_ymm_op(s,dst,lhs,rhs,pp,0x59); break;
          case AIR_LANE_FDIV:  x64_ymm_op(s,dst,lhs,rhs,pp,0x5e); break;
          case AIR_LANE_FMIN:  x64_ymm_op(s,dst,lhs,rhs,pp,0x5d); break;
          case AIR_LANE_FMAX:  x64_ymm_op(s,dst,lhs,rhs,pp,0x5f); break;
          case AIR_LANE_FSQRT: x64_ymm_op(s,dst,0,lhs,pp,0x51); break;
          case AIR_LANE_I32_TO_F32: x64_ymm_op(s,dst,0,lhs,0,0x5b); break;
          case AIR_LANE_SHL:
          case AIR_LANE_SHR: {
            unsigned eb = (unsigned)(v->imm & 0xffu);
            unsigned cnt = (unsigned)((v->imm >> 8) & 0xffu);
            unsigned sop = eb == 2u ? 0x71u : (eb == 4u ? 0x72u : 0x73u);
            unsigned grp = (v->aux == AIR_LANE_SHL) ? 6u : 2u;
            x64_ymm_op_imm(s, grp, dst, lhs, 1, sop, cnt);
            break;
          }
          case AIR_LANE_ROTL: {
            unsigned eb = (unsigned)(v->imm & 0xffu);
            unsigned cnt = (unsigned)((v->imm >> 8) & 0xffu);
            unsigned sop = (eb == 4u) ? 0x72u : 0x73u;
            unsigned t = x64_xmm_tmp1;
            x64_ymm_op_imm(s, 6, t, lhs, 1, sop, cnt);
            x64_ymm_op_imm(s, 2, dst, lhs, 1, sop, eb * 8u - cnt);
            x64_ymm_op(s, dst, dst, t, 1, 0xeb);
            break;
          }
          case AIR_LANE_SCAN_ADD: {
            /* Intra-YMM Hillis-Steele inclusive prefix sum (8xI32 or 4xI64):
             *   vpslldq t, x, 4/8; vpadd{d,q} d, x, t; ...; vperm2i128(0x08); vpadd */
            unsigned t = x64_xmm_tmp1;
            if (v->imm == 4) {
              x64_ymm_op_imm(s, 7, t, lhs, 1, 0x73, 4);    /* vpslldq t, lhs, 4 */
              x64_ymm_op(s, dst, lhs, t, 1, 0xfe);          /* vpaddd dst, lhs, t */
              x64_ymm_op_imm(s, 7, t, dst, 1, 0x73, 8);     /* vpslldq t, dst, 8 */
              x64_ymm_op(s, dst, dst, t, 1, 0xfe);          /* vpaddd dst, dst, t */
              x64_ymm_op_imm(s, t, 0, dst, 1, 0x70, 0xff);  /* vpshufd t, dst, 0xff */
              x64_vex256_map_w(s, t, t, t, 1, 3, 0);
              x64_put(s, 0x46, 1);
              x64_put(s, (uint8_t)(0xc0u | ((t & 7u) << 3) | (t & 7u)), 1);
              x64_put(s, 0x08, 1);                          /* vperm2i128 t, t, t, 0x08 */
              x64_ymm_op(s, dst, dst, t, 1, 0xfe);          /* vpaddd dst, dst, t */
            } else {
              x64_ymm_op_imm(s, 7, t, lhs, 1, 0x73, 8);     /* vpslldq t, lhs, 8 */
              x64_ymm_op(s, dst, lhs, t, 1, 0xd4);          /* vpaddq dst, lhs, t */
              x64_ymm_op_imm(s, t, 0, dst, 1, 0x70, 0xee);  /* vpshufd t, dst, 0xee */
              x64_vex256_map_w(s, t, t, t, 1, 3, 0);
              x64_put(s, 0x46, 1);
              x64_put(s, (uint8_t)(0xc0u | ((t & 7u) << 3) | (t & 7u)), 1);
              x64_put(s, 0x08, 1);                          /* vperm2i128 t, t, t, 0x08 */
              x64_ymm_op(s, dst, dst, t, 1, 0xd4);          /* vpaddq dst, dst, t */
            }
            break;
          }
          case AIR_LANE_SPLAT_LAST: {
            /* Broadcast top lane (lane 7 for I32 or lane 3 for I64) across full YMM. */
            x64_vex256_map_w(s, dst, lhs, lhs, 1, 3, 0);
            x64_put(s, 0x46, 1);
            x64_put(s, (uint8_t)(0xc0u | ((dst & 7u) << 3) | (lhs & 7u)), 1);
            x64_put(s, 0x11, 1);                            /* vperm2i128 dst, lhs, lhs, 0x11 */
            x64_ymm_op_imm(s, dst, 0, dst, 1, 0x70, v->imm == 4 ? 0xffu : 0xeeu);
            break;
          }
          case AIR_LANE_ADD: {
            static const uint8_t code[4]={0xfc,0xfd,0xfe,0xd4};
            x64_ymm_op(s,dst,lhs,rhs,1,code[__builtin_ctz((unsigned)v->imm)]);
            break;
          }
          case AIR_LANE_SUB: {
            static const uint8_t code[4]={0xf8,0xf9,0xfa,0xfb};
            x64_ymm_op(s,dst,lhs,rhs,1,code[__builtin_ctz((unsigned)v->imm)]);
            break;
          }
          case AIR_LANE_MUL:
            if (v->imm == 2) x64_ymm_op(s,dst,lhs,rhs,1,0xd5);
            else if (v->imm == 4) x64_ymm_op38(s,dst,lhs,rhs,1,0x40); /* vpmulld */
            else {
              /* 4x64-bit lane multiply via vpmuludq: lo*lo + ((hi*lo + lo*hi) << 32). */
              unsigned t0 = x64_xmm_tmp0, t1 = x64_xmm_tmp1;
              int lreg = -1, lspill = -1, rreg = -1, rspill = -1;
              x64_selected_home(s, a, L, v->a, 0, &lreg, &lspill);
              x64_selected_home(s, a, L, v->b, 0, &rreg, &rspill);
              if (lreg >= 0 && rreg >= 0) {
                x64_ymm_op_imm(s, 2, t0, (unsigned)lreg, 1, 0x73, 32);
                x64_ymm_op(s, t0, t0, (unsigned)rreg, 1, 0xf4);
                x64_ymm_op_imm(s, 2, t1, (unsigned)rreg, 1, 0x73, 32);
                x64_ymm_op(s, t1, t1, (unsigned)lreg, 1, 0xf4);
                x64_ymm_op(s, t0, t0, t1, 1, 0xd4);
                x64_ymm_op_imm(s, 6, t0, t0, 1, 0x73, 32);
                x64_ymm_op(s, t1, (unsigned)lreg, (unsigned)rreg, 1, 0xf4);
                x64_ymm_op(s, dst, t1, t0, 1, 0xd4);
              } else {
                unsigned mem_id = (lreg < 0) ? v->a : v->b;
                unsigned oth_id = (lreg < 0) ? v->b : v->a;
                int mem_sp = (lreg < 0) ? lspill : rspill;
                int32_t mdisp = x64_spill_disp(L, mem_sp);
                unsigned mv = x64_read_xmm(s, f, a, L, mem_id, t0);
                unsigned ov = x64_read_xmm(s, f, a, L, oth_id, t1);
                x64_ymm_op_imm(s, 2, t0, mv, 1, 0x73, 32);
                x64_ymm_op(s, t0, t0, ov, 1, 0xf4);
                x64_ymm_op_imm(s, 2, t1, ov, 1, 0x73, 32);
                x64_vex256(s, t1, t1, 5, 1); x64_put(s, 0xf4, 1); x64_mem_disp(s, t1, 5, mdisp);
                x64_ymm_op(s, t0, t0, t1, 1, 0xd4);
                x64_ymm_op_imm(s, 6, t0, t0, 1, 0x73, 32);
                ov = x64_read_xmm(s, f, a, L, oth_id, t1);
                x64_vex256(s, t1, ov, 5, 1); x64_put(s, 0xf4, 1); x64_mem_disp(s, t1, 5, mdisp);
                x64_ymm_op(s, dst, t1, t0, 1, 0xd4);
              }
            }
            break;
          case AIR_LANE_AND:  x64_ymm_op(s,dst,lhs,rhs,1,0xdb); break;
          case AIR_LANE_ANDN: x64_ymm_op(s,dst,lhs,rhs,1,0xdf); break;
          case AIR_LANE_OR:   x64_ymm_op(s,dst,lhs,rhs,1,0xeb); break;
          case AIR_LANE_XOR:  x64_ymm_op(s,dst,lhs,rhs,1,0xef); break;
          case AIR_LANE_UNPACKLO: x64_ymm_op(s,dst,lhs,rhs,pp,0x14); break;
          case AIR_LANE_UNPACKHI: x64_ymm_op(s,dst,lhs,rhs,pp,0x15); break;
          case AIR_LANE_SHUFFLE:
            x64_ymm_op_imm(s,dst,lhs,rhs,pp,0xc6,(unsigned)((v->imm>>8)&0xffu));
            break;
          case AIR_LANE_PERMUTE2F128:
            x64_vex256_map_w(s,dst,lhs,rhs,1,3,0);
            x64_put(s,0x06,1);
            x64_put(s,(uint8_t)(0xc0u|((dst&7u)<<3)|(rhs&7u)),1);
            x64_put(s,(uint8_t)((v->imm>>8)&0xffu),1);
            break;
          case AIR_LANE_FCMP:
            x64_ymm_op_imm(s,dst,lhs,rhs,pp,0xc2,(unsigned)((v->imm>>8)&0xffu));
            break;
          default: s->failed = 1; break;
          }
          x64_store_result_vec(s,a,L,i,32u,dst);
          break;
        }
        /* 2-address SSE2/VEX.128 register-SSA lane op: preserve rhs if dst aliases it. */
        unsigned dst=a->reg[i]>=0?(unsigned)a->reg[i]:x64_xmm_tmp0;
        if (v->aux == AIR_LANE_MUL &&
            (v->imm == 8u || (v->imm == 4u && !s->use_vex_sse &&
                              !(f->target_features & AIR_FEATURE_SSE4_1)))) {
          unsigned t0 = x64_xmm_tmp0, t1 = x64_xmm_tmp1;
          int lreg = -1, lspill = -1, rreg = -1, rspill = -1;
          x64_selected_home(s, a, L, v->a, 0, &lreg, &lspill);
          x64_selected_home(s, a, L, v->b, 0, &rreg, &rspill);
          if (v->imm == 4u) {
            /* SSE2 4x32-bit lane multiply via two pmuludq + unpack. */
            if (lreg >= 0 && rreg >= 0) {
              x64_movapd(s, t0, (unsigned)lreg);
              x64_pshift_imm(s, 0x73, 2, t0, 32);
              x64_movapd(s, t1, (unsigned)rreg);
              x64_pshift_imm(s, 0x73, 2, t1, 32);
              x64_pd_op(s, 0xf4, t1, t0);
              x64_pd_op_imm(s, 0x70, t1, t1, 0x08);
              x64_movapd(s, t0, (unsigned)lreg);
              x64_pd_op(s, 0xf4, t0, (unsigned)rreg);
              x64_pd_op_imm(s, 0x70, t0, t0, 0x08);
              x64_pd_op(s, 0x62, t0, t1);
              x64_movapd(s, dst, t0);
            } else {
              unsigned mem_id = (lreg < 0) ? v->a : v->b;
              unsigned oth_id = (lreg < 0) ? v->b : v->a;
              int mem_sp = (lreg < 0) ? lspill : rspill;
              int32_t mdisp = x64_spill_disp(L, mem_sp);
              unsigned mv = x64_read_xmm(s, f, a, L, mem_id, t0);
              unsigned ov = x64_read_xmm(s, f, a, L, oth_id, t1);
              x64_movapd(s, t0, mv);
              x64_pshift_imm(s, 0x73, 2, t0, 32);
              x64_movapd(s, t1, ov);
              x64_pshift_imm(s, 0x73, 2, t1, 32);
              x64_pd_op(s, 0xf4, t1, t0);
              x64_pd_op_imm(s, 0x70, t1, t1, 0x08);
              ov = x64_read_xmm(s, f, a, L, oth_id, t0);
              x64_movapd(s, t0, ov);
              x64_pd_op_mem(s, 0xf4, t0, 5, mdisp);
              x64_pd_op_imm(s, 0x70, t0, t0, 0x08);
              x64_pd_op(s, 0x62, t0, t1);
              x64_movapd(s, dst, t0);
            }
          } else {
            /* SSE2/VEX.128 2x64-bit lane multiply via 3x pmuludq. */
            if (lreg >= 0 && rreg >= 0) {
              x64_movapd(s, t0, (unsigned)lreg);
              x64_pshift_imm(s, 0x73, 2, t0, 32);
              x64_pd_op(s, 0xf4, t0, (unsigned)rreg);
              x64_movapd(s, t1, (unsigned)rreg);
              x64_pshift_imm(s, 0x73, 2, t1, 32);
              x64_pd_op(s, 0xf4, t1, (unsigned)lreg);
              x64_pd_op(s, 0xd4, t0, t1);
              x64_pshift_imm(s, 0x73, 6, t0, 32);
              x64_movapd(s, t1, (unsigned)lreg);
              x64_pd_op(s, 0xf4, t1, (unsigned)rreg);
              x64_pd_op(s, 0xd4, t1, t0);
              x64_movapd(s, dst, t1);
            } else {
              unsigned mem_id = (lreg < 0) ? v->a : v->b;
              unsigned oth_id = (lreg < 0) ? v->b : v->a;
              int mem_sp = (lreg < 0) ? lspill : rspill;
              int32_t mdisp = x64_spill_disp(L, mem_sp);
              unsigned mv = x64_read_xmm(s, f, a, L, mem_id, t0);
              unsigned ov = x64_read_xmm(s, f, a, L, oth_id, t1);
              x64_movapd(s, t0, mv);
              x64_pshift_imm(s, 0x73, 2, t0, 32);
              x64_pd_op(s, 0xf4, t0, ov);
              x64_movapd(s, t1, ov);
              x64_pshift_imm(s, 0x73, 2, t1, 32);
              if (s->use_vex_sse) {
                x64_vex128_sib_w(s, t1, t1, 5, 0, 1, 1, 0); x64_put(s, 0xf4, 1); x64_mem_disp(s, t1, 5, mdisp);
              } else {
                x64_pd_op_mem(s, 0xf4, t1, 5, mdisp);
              }
              x64_pd_op(s, 0xd4, t0, t1);
              x64_pshift_imm(s, 0x73, 6, t0, 32);
              ov = x64_read_xmm(s, f, a, L, oth_id, t1);
              x64_movapd(s, t1, ov);
              if (s->use_vex_sse) {
                x64_vex128_sib_w(s, t1, t1, 5, 0, 1, 1, 0); x64_put(s, 0xf4, 1); x64_mem_disp(s, t1, 5, mdisp);
              } else {
                x64_pd_op_mem(s, 0xf4, t1, 5, mdisp);
              }
              x64_pd_op(s, 0xd4, t1, t0);
              x64_movapd(s, dst, t1);
            }
          }
          x64_store_result_vec(s, a, L, i, 16u, dst);
          break;
        }
        int is_unary16 = (v->aux == AIR_LANE_FSQRT || v->aux == AIR_LANE_I32_TO_F32 ||
                          v->aux == AIR_LANE_SHL || v->aux == AIR_LANE_SHR ||
                          v->aux == AIR_LANE_ROTL);
        unsigned lhs=x64_read_xmm(s,f,a,L,v->a,dst);
        unsigned rhs=is_unary16 ? lhs : x64_read_xmm(s,f,a,L,v->b,x64_xmm_tmp1);
        if (!is_unary16 && dst == rhs && dst != lhs) {
          x64_movapd(s, x64_xmm_tmp1, rhs);
          rhs = x64_xmm_tmp1;
        }
        x64_movapd(s, dst, lhs);
        switch ((unsigned)v->aux) {
        case AIR_LANE_FADD:
          if (v->imm == 4) x64_ps_op(s, 0x58, dst, rhs);
          else x64_pd_op(s, 0x58, dst, rhs);
          break;
        case AIR_LANE_FSUB:
          if (v->imm == 4) x64_ps_op(s, 0x5c, dst, rhs);
          else x64_pd_op(s, 0x5c, dst, rhs);
          break;
        case AIR_LANE_FMUL:
          if (v->imm == 4) x64_ps_op(s, 0x59, dst, rhs);
          else x64_pd_op(s, 0x59, dst, rhs);
          break;
        case AIR_LANE_FDIV:
          if (v->imm == 4) x64_ps_op(s, 0x5e, dst, rhs);
          else x64_pd_op(s, 0x5e, dst, rhs);
          break;
        case AIR_LANE_FMIN:
          if (v->imm == 4) x64_ps_op(s, 0x5d, dst, rhs);
          else x64_pd_op(s, 0x5d, dst, rhs);
          break;
        case AIR_LANE_FMAX:
          if (v->imm == 4) x64_ps_op(s, 0x5f, dst, rhs);
          else x64_pd_op(s, 0x5f, dst, rhs);
          break;
        case AIR_LANE_FSQRT:
          if (v->imm == 4) x64_ps_op(s, 0x51, dst, dst);
          else x64_pd_op(s, 0x51, dst, dst);
          break;
        case AIR_LANE_I32_TO_F32:
          x64_ps_op(s, 0x5b, dst, dst);
          break;
        case AIR_LANE_SHL:
        case AIR_LANE_SHR: {
          unsigned eb = (unsigned)(v->imm & 0xffu);
          unsigned cnt = (unsigned)((v->imm >> 8) & 0xffu);
          unsigned sop = eb == 2u ? 0x71u : (eb == 4u ? 0x72u : 0x73u);
          x64_pshift_imm(s, sop, (v->aux == AIR_LANE_SHL) ? 6u : 2u, dst, cnt);
          break;
        }
        case AIR_LANE_ROTL: {
          unsigned eb = (unsigned)(v->imm & 0xffu);
          unsigned cnt = (unsigned)((v->imm >> 8) & 0xffu);
          unsigned sop = (eb == 4u) ? 0x72u : 0x73u;
          x64_movapd(s, x64_xmm_tmp1, dst);
          x64_pshift_imm(s, sop, 6u, dst, cnt);
          x64_pshift_imm(s, sop, 2u, x64_xmm_tmp1, eb * 8u - cnt);
          x64_pd_op(s, 0xeb, dst, x64_xmm_tmp1);
          break;
        }
        case AIR_LANE_MUL:
          if (v->imm == 2) x64_pd_op(s, 0xd5, dst, rhs);
          else if (s->use_vex_sse) {
            x64_vex128_sib_w(s, dst, dst, rhs, 0, 1, 2, 0);
            x64_put(s, 0x40, 1);
            x64_put(s, x64_modrm(dst, rhs), 1);
          } else {
            x64_pd_op38(s, 0x40, dst, rhs);
          }
          break;
        case AIR_LANE_SHUFFLE: {
          unsigned eb = (unsigned)(v->imm & 0xffu);
          unsigned imm8 = (unsigned)((v->imm >> 8) & 0xffu);
          if (eb == 4u) x64_ps_op_imm(s, 0xc6, dst, rhs, imm8);
          else x64_pd_op_imm(s, 0xc6, dst, rhs, imm8);
          break;
        }
        case AIR_LANE_ADD: {
          static const uint8_t code[4]={0xfc,0xfd,0xfe,0xd4};
          x64_pd_op(s, code[__builtin_ctz((unsigned)v->imm)], dst, rhs);
          break;
        }
        case AIR_LANE_SUB: {
          static const uint8_t code[4]={0xf8,0xf9,0xfa,0xfb};
          x64_pd_op(s, code[__builtin_ctz((unsigned)v->imm)], dst, rhs);
          break;
        }
        case AIR_LANE_AND:  x64_pd_op(s, 0xdb, dst, rhs); break;
        case AIR_LANE_ANDN: x64_pd_op(s, 0xdf, dst, rhs); break;
        case AIR_LANE_OR:   x64_pd_op(s, 0xeb, dst, rhs); break;
        case AIR_LANE_XOR:  x64_pd_op(s, 0xef, dst, rhs); break;
        case AIR_LANE_UNPACKLO:
          if (v->imm == 4) x64_ps_op(s, 0x14, dst, rhs);
          else x64_pd_op(s, 0x14, dst, rhs);
          break;
        case AIR_LANE_UNPACKHI:
          if (v->imm == 4) x64_ps_op(s, 0x15, dst, rhs);
          else x64_pd_op(s, 0x15, dst, rhs);
          break;
        default: s->failed = 1; break;
        }
        x64_store_result_vec(s, a, L, i, 16u, dst);
        break;
      }
      case AIR_V128_SPLAT_RR: {
        unsigned dst=a->reg[i]>=0?(unsigned)a->reg[i]:x64_xmm_tmp0;
        unsigned vb=air_val_vec_bytes(v);
        if (vb == 64u) {
          if (air_is_xmm_type(f->v[v->a].type)) {
            unsigned src_xmm=x64_read_xmm(s,f,a,L,v->a,dst);
            /* Pure AVX-512F vbroadcastss (0F38.W0 18) / vbroadcastsd (0F38.W1 19). */
            x64_zmm_op(s,dst,0,src_xmm,1,2,v->imm==8?1u:0u,v->imm==8?0x19u:0x18u);
          } else {
            unsigned g=x64_read_gpr(s,f,a,L,v->a,L->tmp0);
            /* Pure AVX-512F vpbroadcastd/q zmm, r32/r64 (0F38.W0/W1 7C). */
            x64_zmm_op(s,dst,0,g,1,2,v->imm==8?1u:0u,0x7c);
          }
          x64_store_result_vec(s,a,L,i,64u,dst);
          break;
        }
        if (vb == 32u) {
          unsigned src_xmm;
          if (air_is_xmm_type(f->v[v->a].type)) {
            src_xmm=x64_read_xmm(s,f,a,L,v->a,dst);
          } else {
            unsigned g=x64_read_gpr(s,f,a,L,v->a,L->tmp0);
            x64_movq_i2f(s,dst,g,1); /* VEX vmovq avoids AVX-SSE transition */
            src_xmm=dst;
          }
          /* AVX2 vpbroadcast{b,w,d,q} ymm, xmm (0F38: 78,79,58,59). */
          unsigned bop=v->imm==1?0x78u:v->imm==2?0x79u:v->imm==4?0x58u:0x59u;
          x64_ymm_op38(s,dst,0,src_xmm,1,bop);
          x64_store_result_vec(s,a,L,i,32u,dst);
          break;
        }
        if (air_is_xmm_type(f->v[v->a].type)) {
          unsigned src=x64_read_xmm(s,f,a,L,v->a,dst);
          if (v->imm == 8) {
            if (s->use_vex_sse) {
              x64_vex128_sib_w(s, dst, src, src, 0, 1, 1, 0);
              x64_put(s, 0x14, 1); /* vunpcklpd dst, src, src */
              x64_put(s, x64_modrm(dst, src), 1);
            } else {
              x64_movapd(s,dst,src);
              x64_pd_op(s, 0x14, dst, dst); /* unpcklpd */
            }
          } else {
            x64_pd_op_imm(s, 0x70, dst, src, 0x00);   /* (v)pshufd dst, src, 0 */
          }
        } else {
          unsigned src=x64_read_gpr(s,f,a,L,v->a,L->tmp0);
          x64_movq_i2f(s,dst,src,f->use_avx);
          if (v->imm == 8) {
            x64_pd_op(s, 0x6c, dst, dst); /* punpcklqdq */
          } else {
            if (v->imm == 1) x64_pd_op(s, 0x60, dst, dst); /* punpcklbw */
            if (v->imm <= 2) x64_pd_op(s, 0x61, dst, dst); /* punpcklwd */
            x64_pd_op_imm(s, 0x70, dst, dst, 0x00);        /* pshufd 0 */
          }
        }
        x64_store_result_vec(s, a, L, i, 16u, dst);
        break;
      }
      case AIR_V256_FMADD_RR: {
        unsigned dst=a->reg[i]>=0?(unsigned)a->reg[i]:x64_xmm_tmp0;
        unsigned vb=air_val_vec_bytes(v);
        if (v->aux == AIR_LANE_FMA_EXACT) {
          /* Always fused, even when the allocator spilled all three values.
           * Reserved XMM14/15 hold multiplier operands; the addend is a
           * register or the genuine spill home. The result is moved only
           * after the fused operation, so aliasing allocated input homes is safe. */
          if ((vb != 16u && vb != 32u) || !(f->target_features&AIR_FEATURE_FMA3)) {
            s->failed=1;break;
          }
          unsigned m1=x64_read_xmm(s,f,a,L,v->a,x64_xmm_tmp0);
          unsigned m2=x64_read_xmm(s,f,a,L,v->b,x64_xmm_tmp1);
          int cr=-1,cs=-1,dr,ds;
          int fold=i==vec_mem_at;
          if(!fold)x64_selected_home(s,a,L,v->c,0,&cr,&cs);
          x64_selected_home(s,a,L,i,1,&dr,&ds);
          if(!fold&&cr<0&&cs<0){s->failed=1;break;}
          unsigned acc=dr>=0&&(unsigned)dr!=m2&&dr!=cr?(unsigned)dr:x64_xmm_tmp0;
          x64_vec_mov(s,vb,acc,m1);
          unsigned add=fold?vec_base:cr>=0?(unsigned)cr:5u;
          unsigned w=v->imm==8;
          if(vb==32u)x64_vex256_map_w(s,acc,m2,add,1,2,w);
          else x64_vex128_sib_w(s,acc,m2,add,0,1,2,w);
          x64_put(s,0xa8,1); /* vfmadd213ps/pd */
          if(fold)x64_mem_disp(s,acc,add,0);
          else if(cr>=0)x64_put(s,x64_modrm(acc,add),1);
          else x64_mem_disp(s,acc,5,x64_spill_disp(L,cs));
          x64_store_result_vec(s,a,L,i,vb,acc);
          break;
        }
        if (v->aux == AIR_LANE_BLENDV) {
          if (vb != 32u) { s->failed = 1; break; }
          int b_reg, b_spill;
          x64_selected_home(s, a, L, v->b, 0, &b_reg, &b_spill);
          unsigned lhs = x64_read_xmm(s, f, a, L, v->a, x64_xmm_tmp0);
          unsigned msk = x64_read_xmm(s, f, a, L, v->c, x64_xmm_tmp1);
          uint8_t bop = (v->imm == 8) ? 0x4bu : 0x4au; /* vblendvpd / vblendvps */
          if (b_reg >= 0) {
            unsigned rhs = (unsigned)b_reg;
            x64_vex256_map_w(s, dst, lhs, rhs, 1, 3, 0);
            x64_put(s, bop, 1);
            x64_put(s, (uint8_t)(0xc0u | ((dst & 7u) << 3) | (rhs & 7u)), 1);
            x64_put(s, (uint8_t)(msk << 4), 1);
          } else {
            x64_vex256_map_w(s, dst, lhs, 5 /* rbp */, 1, 3, 0);
            x64_put(s, bop, 1);
            x64_mem_disp(s, dst, 5 /* rbp */, x64_spill_disp(L, b_spill));
            x64_put(s, (uint8_t)(msk << 4), 1);
          }
          x64_store_result_vec(s, a, L, i, 32u, dst);
          break;
        }
        unsigned pp=(v->imm==4)?0u:1u;
        unsigned w=(v->imm==8)?1u:0u;
        if (i == vec_mem_at) {
          /* Fold adjacent unaligned vector load into vfmadd231{ps,pd} dst, reg, [base]. */
          unsigned other = (v->b == i - 1u) ? v->a : v->b;
          unsigned oreg = (unsigned)x64_optional_reg(L, a, other, i);
          unsigned creg = (unsigned)x64_optional_reg(L, a, v->c, i);
          x64_vec_mov(s, vb, dst, creg);
          if (vb == 64u) {
            x64_evex512(s, dst, oreg, vec_base, 1, 2, w);
            x64_put(s, 0xb8, 1);
            x64_evex_mem_disp(s, dst, vec_base, 0);
          } else {
            x64_vex256_map_w(s, dst, oreg, vec_base, 1, 2, w);
            x64_put(s, 0xb8, 1);
            x64_mem_disp(s, dst, vec_base, 0);
          }
          x64_store_result_vec(s, a, L, i, vb, dst);
          break;
        }
        unsigned m1=x64_read_xmm(s,f,a,L,v->a,x64_xmm_tmp0);
        unsigned m2=x64_read_xmm(s,f,a,L,v->b,x64_xmm_tmp1);
        int c_reg, c_spill;
        x64_selected_home(s,a,L,v->c,0,&c_reg,&c_spill);
        if (vb == 64u) {
          /* Pure AVX-512F EVEX.512 vfmadd231{ps,pd} / vfmadd132{ps,pd}. */
          if (a->reg[i] >= 0 && dst != m1 && dst != m2) {
            unsigned acc=x64_read_xmm(s,f,a,L,v->c,dst);
            x64_vmovapd_zmm(s,dst,acc);
            x64_zmm_op(s,dst,m1,m2,1,2,w,0xb8);
          } else if (a->reg[i] >= 0 && c_reg >= 0 && dst == m1 && dst != m2) {
            x64_zmm_op(s,dst,(unsigned)c_reg,m2,1,2,w,0x98);
          } else if (a->reg[i] >= 0 && c_reg >= 0 && dst == m2 && dst != m1) {
            x64_zmm_op(s,dst,(unsigned)c_reg,m1,1,2,w,0x98);
          } else {
            x64_zmm_op(s,x64_xmm_tmp0,m1,m2,pp,1,w,0x59);
            unsigned acc=x64_read_xmm(s,f,a,L,v->c,x64_xmm_tmp1);
            x64_zmm_op(s,dst,x64_xmm_tmp0,acc,pp,1,w,0x58);
          }
          x64_store_result_vec(s,a,L,i,64u,dst);
          break;
        }
        if ((f->target_features & AIR_FEATURE_FMA3) && a->reg[i] >= 0) {
          if (dst != m1 && dst != m2) {
            unsigned acc=x64_read_xmm(s,f,a,L,v->c,dst);
            x64_vmovapd(s,dst,acc);
            /* vfmadd231{ps,pd} dst, m1, m2 -> dst = m1 * m2 + dst */
            x64_vex256_map_w(s,dst,m1,m2,1,2,w);
            x64_put(s,0xb8,1);
            x64_put(s,(uint8_t)(0xc0u|((dst&7u)<<3)|(m2&7u)),1);
          } else if (c_reg >= 0 && dst == m1 && dst != m2) {
            /* vfmadd132{ps,pd} dst, c, m2 -> dst = dst * m2 + c */
            x64_vex256_map_w(s,dst,(unsigned)c_reg,m2,1,2,w);
            x64_put(s,0x98,1);
            x64_put(s,(uint8_t)(0xc0u|((dst&7u)<<3)|(m2&7u)),1);
          } else if (c_reg >= 0 && dst == m2 && dst != m1) {
            x64_vex256_map_w(s,dst,(unsigned)c_reg,m1,1,2,w);
            x64_put(s,0x98,1);
            x64_put(s,(uint8_t)(0xc0u|((dst&7u)<<3)|(m1&7u)),1);
          } else {
            x64_ymm_op(s,x64_xmm_tmp0,m1,m2,pp,0x59);
            unsigned acc=x64_read_xmm(s,f,a,L,v->c,x64_xmm_tmp1);
            x64_ymm_op(s,dst,x64_xmm_tmp0,acc,pp,0x58);
          }
        } else {
          x64_ymm_op(s,x64_xmm_tmp0,m1,m2,pp,0x59);
          unsigned acc=x64_read_xmm(s,f,a,L,v->c,x64_xmm_tmp1);
          x64_ymm_op(s,dst,x64_xmm_tmp0,acc,pp,0x58);
        }
        x64_store_result_vec(s,a,L,i,32u,dst);
        break;
      }
      case AIR_VEC_CMP_MASK: {
        unsigned dst=a->reg[i]>=0?(unsigned)a->reg[i]:L->tmp0;
        unsigned lhs=x64_read_xmm(s,f,a,L,v->a,x64_xmm_tmp0);
        unsigned rhs=x64_read_xmm(s,f,a,L,v->b,x64_xmm_tmp1);
        unsigned cc=(unsigned)v->aux & 15u;
        int is_fp=((unsigned)v->aux & (unsigned)AIR_CMP_MASK_FP)!=0;
        unsigned vb=air_val_vec_bytes(&f->v[v->a]);
        if (vb == 64u) {
          /* Pure AVX-512F vcmp{ps,pd} / vpcmp{d,q} into opmask k1 + kmovw dst, k1. */
          unsigned w=(v->imm==8)?1u:0u;
          if (is_fp) {
            static const uint8_t pred[6]={0x00,0x04,0x01,0x02,0x0e,0x0d};
            unsigned pp=(v->imm==4)?0u:1u;
            x64_zmm_op_imm(s,1 /*k1*/,lhs,rhs,pp,1,w,0xc2,pred[cc]);
          } else {
            /* EVEX vpcmp{d,q} imm8: 0=EQ, 1=LT, 2=LE, 4=NE, 5=NLT(GE), 6=NLE(GT). */
            static const uint8_t ipred[6]={0,4,1,2,6,5};
            x64_zmm_op_imm(s,1 /*k1*/,lhs,rhs,1,3,w,0x1f,ipred[cc]);
          }
          x64_kmovw_r_k1(s,dst);
          x64_store_result_gpr(s,a,L,i,dst);
          break;
        }
        if (vb == 32u) {
          if (is_fp) {
            static const uint8_t pred[6]={0x00,0x04,0x01,0x02,0x0e,0x0d};
            unsigned pp=(v->imm==4)?0u:1u;
            x64_ymm_op_imm(s,x64_xmm_tmp0,lhs,rhs,pp,0xc2,pred[cc]);
            x64_vex256(s,dst,0,x64_xmm_tmp0,pp);
            x64_put(s,0x50,1);
            x64_put(s,(uint8_t)(0xc0u|((dst&7u)<<3)|(x64_xmm_tmp0&7u)),1);
          } else {
            int inv=0;
            unsigned l=lhs, r=rhs;
            int is_eq=(cc==AIR_CC_EQ||cc==AIR_CC_NE);
            if (cc==AIR_CC_NE) inv=1;
            else if (cc==AIR_CC_SLT) { l=rhs; r=lhs; }
            else if (cc==AIR_CC_SGE) { l=rhs; r=lhs; inv=1; }
            else if (cc==AIR_CC_SLE) { inv=1; }
            if (is_eq) {
              if (v->imm<=4) x64_ymm_op(s,x64_xmm_tmp0,l,r,1,0x74u+(unsigned)__builtin_ctz((unsigned)v->imm));
              else x64_ymm_op38(s,x64_xmm_tmp0,l,r,1,0x29);
            } else {
              if (v->imm<=4) x64_ymm_op(s,x64_xmm_tmp0,l,r,1,0x64u+(unsigned)__builtin_ctz((unsigned)v->imm));
              else x64_ymm_op38(s,x64_xmm_tmp0,l,r,1,0x37);
            }
            if (v->imm == 8) {
              x64_vex256(s,dst,0,x64_xmm_tmp0,1);
              x64_put(s,0x50,1);
              x64_put(s,(uint8_t)(0xc0u|((dst&7u)<<3)|(x64_xmm_tmp0&7u)),1);
              if (inv) {
                x64_put_rex_opt(s,0,0,0,dst);
                x64_put(s,0x83,1);
                x64_put(s,(uint8_t)(0xf0u|(dst&7u)),1);
                x64_put(s,0x0f,1);
              }
            } else if (v->imm == 4) {
              x64_vex256(s,dst,0,x64_xmm_tmp0,0);
              x64_put(s,0x50,1);
              x64_put(s,(uint8_t)(0xc0u|((dst&7u)<<3)|(x64_xmm_tmp0&7u)),1);
              if (inv) {
                x64_put_rex_opt(s,0,0,0,dst);
                x64_put(s,0x81,1);
                x64_put(s,(uint8_t)(0xf0u|(dst&7u)),1);
                x64_put(s,0xffu,4);
              }
            } else {
              x64_vex256(s,dst,0,x64_xmm_tmp0,1);
              x64_put(s,0xd7,1);
              x64_put(s,(uint8_t)(0xc0u|((dst&7u)<<3)|(x64_xmm_tmp0&7u)),1);
              if (inv) {
                x64_put_rex_opt(s,0,0,0,dst);
                x64_put(s,0xf7,1);
                x64_put(s,(uint8_t)(0xd0u|(dst&7u)),1);
              }
            }
          }
          x64_store_result_gpr(s,a,L,i,dst);
          break;
        }
        if (is_fp) {
          static const uint8_t pred[6]={0x00,0x04,0x01,0x02,0x0e,0x0d};
          x64_movapd(s,x64_xmm_tmp0,lhs);
          if (v->imm == 8) {
            x64_pd_op_imm(s,0xc2,x64_xmm_tmp0,rhs,pred[cc]);
            x64_put(s,0x66,1);
            x64_put_rex_opt(s,0,dst,0,x64_xmm_tmp0);
            x64_put(s,0x500f,2);
            x64_put(s,(uint8_t)(0xc0u|((dst&7u)<<3)|(x64_xmm_tmp0&7u)),1);
          } else {
            x64_put_rex_opt(s,0,x64_xmm_tmp0,0,rhs);
            x64_put(s,0xc20f,2);
            x64_put(s,(uint8_t)(0xc0u|((x64_xmm_tmp0&7u)<<3)|(rhs&7u)),1);
            x64_put(s,pred[cc],1);
            x64_put_rex_opt(s,0,dst,0,x64_xmm_tmp0);
            x64_put(s,0x500f,2);
            x64_put(s,(uint8_t)(0xc0u|((dst&7u)<<3)|(x64_xmm_tmp0&7u)),1);
          }
        } else {
          int inv=0;
          unsigned l=lhs, r=rhs;
          int is_eq=(cc==AIR_CC_EQ||cc==AIR_CC_NE);
          if (cc==AIR_CC_NE) inv=1;
          else if (cc==AIR_CC_SLT) { l=rhs; r=lhs; }
          else if (cc==AIR_CC_SGE) { l=rhs; r=lhs; inv=1; }
          else if (cc==AIR_CC_SLE) { inv=1; }
          if (l == x64_xmm_tmp1) {
            x64_movapd(s,x64_xmm_tmp0,l);
            l = x64_xmm_tmp0;
          } else if (r == x64_xmm_tmp0) {
            x64_movapd(s,x64_xmm_tmp1,r);
            r = x64_xmm_tmp1;
            x64_movapd(s,x64_xmm_tmp0,l);
            l = x64_xmm_tmp0;
          } else {
            x64_movapd(s,x64_xmm_tmp0,l);
            l = x64_xmm_tmp0;
          }
          unsigned opc = (is_eq ? 0x74u : 0x64u) + (unsigned)__builtin_ctz((unsigned)v->imm);
          x64_pd_op(s,opc,l,r);
          if (v->imm == 4) {
            x64_put_rex_opt(s,0,dst,0,l);
            x64_put(s,0x500f,2);
            x64_put(s,(uint8_t)(0xc0u|((dst&7u)<<3)|(l&7u)),1);
            if (inv) {
              x64_put_rex_opt(s,0,0,0,dst);
              x64_put(s,0x83,1);
              x64_put(s,(uint8_t)(0xf0u|(dst&7u)),1);
              x64_put(s,0x0f,1);
            }
          } else {
            x64_put(s,0x66,1);
            x64_put_rex_opt(s,0,dst,0,l);
            x64_put(s,0xd70f,2);
            x64_put(s,(uint8_t)(0xc0u|((dst&7u)<<3)|(l&7u)),1);
            if (inv) {
              x64_put_rex_opt(s,0,0,0,dst);
              x64_put(s,0x81,1);
              x64_put(s,(uint8_t)(0xf0u|(dst&7u)),1);
              x64_put(s,0xffffu,4);
            }
          }
        }
        x64_store_result_gpr(s,a,L,i,dst);
        break;
      }
      case AIR_X64_V128_CMP: {
        unsigned dst=x64_read_gpr(s,f,a,L,v->a,L->tmp0);
        unsigned lhs=x64_read_gpr(s,f,a,L,v->b,L->tmp1);
        unsigned rhs=x64_read_gpr(s,f,a,L,v->c,L->tmp2);
        unsigned x=x64_xmm_tmp0,y=x64_xmm_tmp1;
        x64_movdqu_ldst(s,x,lhs,0,0);
        x64_movdqu_ldst(s,y,rhs,0,0);
        if(v->aux<3)x64_pd_op(s,0x74+v->aux,x,y); /* PCMPEQ{B,W,D} */
        else if(v->aux<6){
          /* Signed a >= b is the bitwise complement of b > a. */
          x64_pd_op(s,0x64+v->aux-3,y,x);
          x64_pd_op(s,0x76,x,x);
          x64_pd_op(s,0xef,y,x);x=y;
        }else if(v->aux<9){
          x64_pd_op(s,0x64+v->aux-6,x,y); /* PCMPGT{B,W,D} */
        }else if(v->aux==9){
          x64_pd_op(s,0x76,x,y); /* pcmpeqd */
          x64_pd_op_imm(s,0x70,y,x,0xb1); /* pshufd swap 32b halves */
          x64_pd_op(s,0xdb,x,y); /* pand */
        }else{ s->failed=1; break; }
        x64_movdqu_ldst(s,x,dst,0,1);
        x64_store_result_gpr(s,a,L,i,dst);
        break;
      }
      case AIR_X64_V128_MOVEMASK: {
        unsigned dst=a->reg[i]>=0?(unsigned)a->reg[i]:L->tmp0;
        unsigned src=x64_read_gpr(s,f,a,L,v->a,L->tmp1);
        unsigned xmm=x64_xmm_tmp0;
        x64_movdqu_ldst(s,xmm,src,0,0);
        x64_put(s,0x66,1);
        x64_put_rex_opt(s,0,dst,0,xmm);
        x64_put(s,0xd70f,2);
        x64_put(s,x64_modrm(dst,xmm),1);
        x64_store_result_gpr(s,a,L,i,dst);
        break;
      }
      case AIR_X64_V128_MOVNTDQ: {
        unsigned dst=x64_read_gpr(s,f,a,L,v->a,L->tmp0);
        unsigned src=x64_read_gpr(s,f,a,L,v->b,L->tmp1);
        unsigned xmm=x64_xmm_tmp0;
        x64_movdqu_ldst(s,xmm,src,0,0);
        x64_put(s,0x66,1);
        x64_put_rex_opt(s,0,xmm,0,dst);
        x64_put(s,0xe70f,2); /* MOVNTDQ %xmm,(dst) */
        x64_mem_disp(s,xmm,dst,0);
        break;
      }
      case AIR_X64_V128_SHR_BYTES: {
        unsigned dst=x64_read_gpr(s,f,a,L,v->a,L->tmp0);
        unsigned src=x64_read_gpr(s,f,a,L,v->b,L->tmp1);
        unsigned xmm=x64_xmm_tmp0;
        x64_movdqu_ldst(s,xmm,src,0,0);
        x64_put(s,0x66,1);
        x64_put_rex_opt(s,0,0,0,xmm);
        x64_put(s,0x730f,2);
        x64_put(s,x64_modrm(3,xmm),1); /* PSRLDQ /3 */
        x64_put(s,(unsigned)v->aux,1);
        x64_movdqu_ldst(s,xmm,dst,0,1);
        x64_store_result_gpr(s,a,L,i,dst);
        break;
      }
      case AIR_MEMCPY_SMALL: {
        const X64AddrPlan *ap0 = x64_addr_plan_at(L, i, 0);
        const X64AddrPlan *ap1 = x64_addr_plan_at(L, i, 1);
        if (v->imm == 1 || v->imm == 2 || v->imm == 4 || v->imm == 8) {
          int rdata = 0;
          int64_t rextra = 0;
          if (x64_rip_data_is_direct(f, a, L, b, i, NULL, &rdata, &rextra)) {
            unsigned site = x64_load_rip(s, L->tmp0, (int)v->imm, 0);
            if (!x64_record_blob_ref(off, site, rdata, rextra, 0)) return 0;
            int32_t ddisp = 0;
            unsigned dst_b;
            int dst_i = -1;
            unsigned dst_sc = 0;
            if (ap0 && !ap0->is_lea) {
              if (ap0->base == X64_ADDR_FRAME_BASE) {
                int64_t fd = (int64_t)L->frame_base_disp + (int64_t)ap0->disp;
                if (fd < INT32_MIN || fd + (int64_t)v->imm > INT32_MAX) return 0;
                dst_b = 5; ddisp = (int32_t)fd;
              } else {
                dst_b = x64_read_gpr(s, f, a, L, ap0->base, L->tmp1);
                ddisp = ap0->disp;
              }
              if (ap0->index != X64_ADDR_NONE) {
                dst_i = (ap0->index == ap0->base) ? (int)dst_b
                      : (int)x64_read_gpr(s, f, a, L, ap0->index, L->tmp2);
                dst_sc = ap0->scale;
              }
            } else {
              dst_b = x64_read_gpr(s, f, a, L, v->a, L->tmp1);
            }
            if (dst_i < 0)
              x64_store_mem(s, dst_b, ddisp, L->tmp0, (int)v->imm);
            else
              x64_store_scaled_disp(s, dst_b, (unsigned)dst_i, dst_sc, L->tmp0, (int)v->imm, ddisp);
            break;
          }
        }
        /* 8-byte copy whose src hits L->rbp_cache: skip the redundant load! */
        if (v->imm == 8 && !L->leaf_noframe && L->rbp_cache &&
            s->len == L->rbp_cache->end) {
          int src_is_rbp = 0;
          int32_t sdisp_c = 0;
          if (ap1 && !ap1->is_lea && ap1->index == X64_ADDR_NONE &&
              ap1->base == X64_ADDR_FRAME_BASE) {
            int64_t fd = (int64_t)L->frame_base_disp + (int64_t)ap1->disp;
            if (fd >= INT32_MIN && fd + 8 <= INT32_MAX) {
              src_is_rbp = 1; sdisp_c = (int32_t)fd;
            }
          } else if (!ap1 && v->b < f->nv && f->v[v->b].op == AIR_FRAME_ADDR) {
            int64_t fd = (int64_t)L->frame_base_disp + (int64_t)f->v[v->b].imm;
            if (fd >= INT32_MIN && fd + 8 <= INT32_MAX) {
              src_is_rbp = 1; sdisp_c = (int32_t)fd;
            }
          }
          if (src_is_rbp && sdisp_c == L->rbp_cache->disp) {
            unsigned cval = L->rbp_cache->reg;
            if (cval == L->tmp1 || cval == L->tmp2) {
              x64_mov(s, L->tmp0, cval);
              cval = L->tmp0;
            }
            int32_t ddisp = 0;
            unsigned dst_b;
            int dst_i = -1;
            unsigned dst_sc = 0;
            if (ap0 && !ap0->is_lea) {
              if (ap0->base == X64_ADDR_FRAME_BASE) {
                int64_t fd = (int64_t)L->frame_base_disp + (int64_t)ap0->disp;
                if (fd < INT32_MIN || fd + 8 > INT32_MAX) return 0;
                dst_b = 5; ddisp = (int32_t)fd;
              } else {
                dst_b = x64_read_gpr(s, f, a, L, ap0->base, L->tmp1);
                ddisp = ap0->disp;
              }
              if (ap0->index != X64_ADDR_NONE) {
                dst_i = (ap0->index == ap0->base) ? (int)dst_b
                      : (int)x64_read_gpr(s, f, a, L, ap0->index, L->tmp2);
                dst_sc = ap0->scale;
              }
            } else if (v->a < f->nv && f->v[v->a].op == AIR_FRAME_ADDR) {
              int64_t fd = (int64_t)L->frame_base_disp + (int64_t)f->v[v->a].imm;
              if (fd < INT32_MIN || fd + 8 > INT32_MAX) return 0;
              dst_b = 5; ddisp = (int32_t)fd;
            } else {
              dst_b = x64_read_gpr(s, f, a, L, v->a, L->tmp1);
            }
            if (dst_i < 0) {
              x64_store_mem(s, dst_b, ddisp, cval, 8);
              if (dst_b == 5) {
                L->rbp_cache->end = s->len;
                L->rbp_cache->disp = ddisp;
                L->rbp_cache->reg = (uint8_t)cval;
              }
            } else {
              x64_store_scaled_disp(s, dst_b, (unsigned)dst_i, dst_sc, cval, 8, ddisp);
            }
            break;
          }
        }
        int has_sib = (ap0 && !ap0->is_lea && ap0->index != X64_ADDR_NONE) ||
                      (ap1 && !ap1->is_lea && ap1->index != X64_ADDR_NONE);
        if (has_sib && (v->imm == 1 || v->imm == 2 || v->imm == 4 || v->imm == 8 ||
                        (!f->x64_no_sse && v->imm == 16))) {
          /* Single-chunk copy: load src completely before resolving dst,
           * so both src and dst can freely use L->tmp1/L->tmp2 for SIB. */
          int32_t sdisp = 0, ddisp = 0;
          unsigned src_b, dst_b;
          int src_i = -1, dst_i = -1;
          unsigned src_sc = 0, dst_sc = 0;
          if (ap1 && !ap1->is_lea) {
            if (ap1->base == X64_ADDR_FRAME_BASE) {
              int64_t fd = (int64_t)L->frame_base_disp + (int64_t)ap1->disp;
              if (fd < INT32_MIN || fd + (int64_t)v->imm > INT32_MAX) return 0;
              src_b = 5; sdisp = (int32_t)fd;
            } else {
              src_b = x64_read_gpr(s, f, a, L, ap1->base, L->tmp1);
              sdisp = ap1->disp;
            }
            if (ap1->index != X64_ADDR_NONE) {
              src_i = (ap1->index == ap1->base) ? (int)src_b
                    : (int)x64_read_gpr(s, f, a, L, ap1->index, L->tmp2);
              src_sc = ap1->scale;
            }
          } else {
            src_b = x64_read_gpr(s, f, a, L, v->b, L->tmp1);
          }
          if (v->imm == 16) {
            x64_vec_load_scaled_disp(s, 16, x64_xmm_tmp0, src_b, src_i, src_sc, sdisp);
          } else if (src_i < 0) {
            x64_load_mem(s, L->tmp0, src_b, sdisp, (int)v->imm, 0);
          } else {
            x64_load_scaled_disp(s, L->tmp0, src_b, (unsigned)src_i, src_sc, (int)v->imm, 0, sdisp);
          }
          if (ap0 && !ap0->is_lea) {
            if (ap0->base == X64_ADDR_FRAME_BASE) {
              int64_t fd = (int64_t)L->frame_base_disp + (int64_t)ap0->disp;
              if (fd < INT32_MIN || fd + (int64_t)v->imm > INT32_MAX) return 0;
              dst_b = 5; ddisp = (int32_t)fd;
            } else {
              dst_b = x64_read_gpr(s, f, a, L, ap0->base, L->tmp1);
              ddisp = ap0->disp;
            }
            if (ap0->index != X64_ADDR_NONE) {
              dst_i = (ap0->index == ap0->base) ? (int)dst_b
                    : (int)x64_read_gpr(s, f, a, L, ap0->index, L->tmp2);
              dst_sc = ap0->scale;
            }
          } else {
            dst_b = x64_read_gpr(s, f, a, L, v->a, L->tmp1);
          }
          if (v->imm == 16) {
            x64_vec_store_scaled_disp(s, 16, x64_xmm_tmp0, dst_b, dst_i, dst_sc, ddisp);
          } else if (dst_i < 0) {
            x64_store_mem(s, dst_b, ddisp, L->tmp0, (int)v->imm);
          } else {
            x64_store_scaled_disp(s, dst_b, (unsigned)dst_i, dst_sc, L->tmp0, (int)v->imm, ddisp);
          }
          break;
        }
        int32_t ddisp = 0, sdisp = 0;
        unsigned dst, src;
        if (ap0 && !ap0->is_lea) {
          if (ap0->base == X64_ADDR_FRAME_BASE) {
            int64_t fd = (int64_t)L->frame_base_disp + (int64_t)ap0->disp;
            if (fd < INT32_MIN || fd + (int64_t)v->imm > INT32_MAX) return 0;
            dst = 5; ddisp = (int32_t)fd;
          } else {
            dst = x64_read_gpr(s, f, a, L, ap0->base, L->tmp1);
            ddisp = ap0->disp;
          }
        } else {
          dst = x64_read_gpr(s, f, a, L, v->a, L->tmp1);
        }
        if (ap1 && !ap1->is_lea) {
          if (ap1->base == X64_ADDR_FRAME_BASE) {
            int64_t fd = (int64_t)L->frame_base_disp + (int64_t)ap1->disp;
            if (fd < INT32_MIN || fd + (int64_t)v->imm > INT32_MAX) return 0;
            src = 5; sdisp = (int32_t)fd;
          } else {
            src = x64_read_gpr(s, f, a, L, ap1->base, L->tmp2);
            sdisp = ap1->disp;
          }
        } else {
          src = x64_read_gpr(s, f, a, L, v->b, L->tmp2);
        }
        x64_memcpy_small_disp(s, dst, ddisp, src, sdisp, L->tmp0, x64_xmm_tmp0, x64_xmm_tmp1,
                              (size_t)v->imm, !f->x64_no_sse);
        break;
      }
      case AIR_MEMSET_SMALL: {
        const X64AddrPlan *ap0 = x64_addr_plan_at(L, i, 0);
        int32_t ddisp = 0;
        unsigned dst;
        if (ap0 && !ap0->is_lea) {
          if (ap0->base == X64_ADDR_FRAME_BASE) {
            int64_t fd = (int64_t)L->frame_base_disp + (int64_t)ap0->disp;
            if (fd < INT32_MIN || fd + (int64_t)v->imm > INT32_MAX) return 0;
            dst = 5; ddisp = (int32_t)fd;
          } else {
            dst = x64_read_gpr(s, f, a, L, ap0->base, L->tmp1);
            ddisp = ap0->disp;
          }
        } else {
          dst = x64_read_gpr(s, f, a, L, v->a, L->tmp1);
        }
        x64_memset_small_disp(s, dst, ddisp, L->tmp0, x64_xmm_tmp0, (size_t)v->imm,
                              (unsigned)v->aux, !f->x64_no_sse);
        break;
      }
      case AIR_MEMCMP_SMALL: {
        unsigned out = a->reg[i] >= 0 ? (unsigned)a->reg[i] : L->tmp0;
        unsigned lhs = x64_read_gpr(s, f, a, L, v->a, L->tmp1);
        unsigned rhs = x64_read_gpr(s, f, a, L, v->b, L->tmp2);
        if (!f->x64_no_sse && (f->target_features & AIR_FEATURE_AVX2) && v->imm >= 32 && v->imm <= 128) {
          x64_memcmp_avx2(s,out,lhs,rhs,x64_xmm_tmp0,x64_xmm_tmp1,(unsigned)v->imm);
          x64_store_result_gpr(s,a,L,i,out);
          break;
        }
        /* Need 2 temps distinct from lhs/rhs; push/pop if needed, or copy lhs/rhs to stack */
        if (lhs == L->tmp0 || rhs == L->tmp0) {
          /* tmp0 is reserved so lhs/rhs can never be tmp0 */
        }
        /* Use tmp0 as t1, and pick acc distinct from lhs, rhs, tmp0 */
        unsigned acc = L->tmp1;
        if (acc == lhs || acc == rhs) acc = L->tmp2;
        if (acc == lhs || acc == rhs) {
          /* Spill rhs to tmp? Push/pop RAX if tmp0 != 0, or use RDX(2) */
          unsigned save_r = 2;
          if (save_r == lhs || save_r == rhs || save_r == L->tmp0) save_r = 1;
          if (save_r == lhs || save_r == rhs || save_r == L->tmp0) save_r = 6;
          x64_push(s, save_r);
          x64_memcmp_small(s, out, lhs, rhs, L->tmp0, save_r, (size_t)v->imm);
          x64_pop(s, save_r);
        } else {
          x64_memcmp_small(s, out, lhs, rhs, L->tmp0, acc, (size_t)v->imm);
        }
        x64_store_result_gpr(s, a, L, i, out);
        break;
      }
      case AIR_MEMCHR: {
        unsigned out = a->reg[i] >= 0 ? (unsigned)a->reg[i] : L->tmp0;
        unsigned t[7], nt = 0, pushed[5], np = 0;
        unsigned pool[3] = {L->tmp0, L->tmp1, L->tmp2};
        for (unsigned j = 0; j < 3; j++)
          if (pool[j] != out) t[nt++] = pool[j];
        unsigned cand[7] = {3, 12, 13, 14, 15, 6, 7};
        for (unsigned j = 0; j < 7 && nt < 7; j++) {
          unsigned r = cand[j];
          if (r != out && r != L->tmp0 && r != L->tmp1 && r != L->tmp2) {
            pushed[np++] = r;
            x64_push(s, r);
            t[nt++] = r;
          }
        }
        if (nt < 7) { s->failed = 1; break; }
        unsigned sa = x64_read_gpr(s, f, a, L, v->a, t[0]);
        unsigned sc = x64_read_gpr(s, f, a, L, v->c, t[1]);
        unsigned sn = x64_read_gpr(s, f, a, L, v->b, t[2]);
        /* Stage the sources so a source register reused as a temp is safe. */
        x64_push(s, sa); x64_push(s, sc); x64_push(s, sn);
        x64_pop(s, t[2]); x64_pop(s, t[1]); x64_pop(s, t[0]);
        x64_memchr(s, out, t[0], t[1], t[2], t[3], t[4], t[5], t[6]);
        for (unsigned j = np; j-- > 0;) x64_pop(s, pushed[j]);
        x64_store_result_gpr(s, a, L, i, out);
        break;
      }
      case AIR_STRLEN: {
        unsigned out = a->reg[i] >= 0 ? (unsigned)a->reg[i] : L->tmp0;
        unsigned t[6], nt = 0, pushed[4], np = 0;
        unsigned pool[3] = {L->tmp0, L->tmp1, L->tmp2};
        for (unsigned j = 0; j < 3; j++)
          if (pool[j] != out) t[nt++] = pool[j];
        unsigned cand[7] = {3, 12, 13, 14, 15, 6, 7};
        for (unsigned j = 0; j < 7 && nt < 6; j++) {
          unsigned r = cand[j];
          if (r != out && r != L->tmp0 && r != L->tmp1 && r != L->tmp2) {
            pushed[np++] = r;
            x64_push(s, r);
            t[nt++] = r;
          }
        }
        if (nt < 6) { s->failed = 1; break; }
        unsigned sa = x64_read_gpr(s, f, a, L, v->a, t[0]);
        x64_push(s, sa);
        x64_pop(s, t[0]);
        x64_strlen(s, out, t[0], t[1], t[2], t[3], t[4], t[5]);
        for (unsigned j = np; j-- > 0;) x64_pop(s, pushed[j]);
        x64_store_result_gpr(s, a, L, i, out);
        break;
      }
      case AIR_POPCNT: {
        unsigned out = a->reg[i] >= 0 ? (unsigned)a->reg[i] : L->tmp0;
        unsigned sa = x64_read_gpr(s, f, a, L, v->a, L->tmp0);
        if (f->target_features & AIR_FEATURE_X64_POPCNT) {
          x64_popcnt64(s, out, sa);
        } else {
          unsigned t1 = L->tmp1, t2 = L->tmp2;
          if (out == t1) t1 = L->tmp0;
          if (out == t2) t2 = L->tmp0;
          x64_popcnt64_swar(s, out, sa, t1, t2);
        }
        x64_store_result_gpr(s, a, L, i, out);
        break;
      }
      case AIR_GF2P8AFFINE: {
        unsigned out = a->reg[i] >= 0 ? (unsigned)a->reg[i] : L->tmp0;
        if ((f->target_features & AIR_FEATURE_X64_GFNI) && !f->x64_no_sse) {
          unsigned sa = x64_read_gpr(s, f, a, L, v->a, L->tmp0);
          unsigned sb = x64_read_gpr(s, f, a, L, v->b, L->tmp1);
          x64_gf2p8affine_hw(s, out, sa, sb, (uint8_t)(v->imm & 0xffu));
        } else {
          unsigned t[6], nt = 0, pushed[4], np = 0;
          unsigned pool[3] = {L->tmp0, L->tmp1, L->tmp2};
          for (unsigned j = 0; j < 3; j++)
            if (pool[j] != out) t[nt++] = pool[j];
          unsigned cand[7] = {3, 12, 13, 14, 15, 6, 7};
          for (unsigned j = 0; j < 7 && nt < 6; j++) {
            unsigned r = cand[j];
            if (r != out && r != L->tmp0 && r != L->tmp1 && r != L->tmp2) {
              pushed[np++] = r;
              x64_push(s, r);
              t[nt++] = r;
            }
          }
          if (nt < 6) { s->failed = 1; break; }
          unsigned sa = x64_read_gpr(s, f, a, L, v->a, t[0]);
          unsigned sb = x64_read_gpr(s, f, a, L, v->b, t[1]);
          x64_push(s, sa); x64_push(s, sb);
          x64_pop(s, t[1]); x64_pop(s, t[0]);
          x64_gf2p8affine_sw(s, out, t[0], t[1], t[2], t[3], t[4], t[5],
                             (uint8_t)(v->imm & 0xffu));
          for (unsigned j = np; j-- > 0;) x64_pop(s, pushed[j]);
        }
        x64_store_result_gpr(s, a, L, i, out);
        break;
      }
      case AIR_BYTE_XLAT: {
        unsigned out = a->reg[i] >= 0 ? (unsigned)a->reg[i] : L->tmp0;
        unsigned t[4], nt = 0, pushed[3], np = 0;
        unsigned pool[3] = {L->tmp0, L->tmp1, L->tmp2};
        for (unsigned j = 0; j < 3; j++)
          if (pool[j] != out) t[nt++] = pool[j];
        unsigned cand[7] = {3, 12, 13, 14, 15, 6, 7};
        for (unsigned j = 0; j < 7 && nt < 4; j++) {
          unsigned r = cand[j];
          if (r != out && r != L->tmp0 && r != L->tmp1 && r != L->tmp2) {
            pushed[np++] = r;
            x64_push(s, r);
            t[nt++] = r;
          }
        }
        if (nt < 4) { s->failed = 1; break; }
        unsigned sa = x64_read_gpr(s, f, a, L, v->a, t[0]);
        unsigned sb = x64_read_gpr(s, f, a, L, v->b, t[1]);
        unsigned sc = x64_read_gpr(s, f, a, L, v->c, t[2]);
        x64_push(s, sa); x64_push(s, sb); x64_push(s, sc);
        x64_pop(s, t[2]); x64_pop(s, t[1]); x64_pop(s, t[0]);
        x64_byte_xlat(s, out, t[0], t[1], t[2], t[3]);
        for (unsigned j = np; j-- > 0;) x64_pop(s, pushed[j]);
        x64_store_result_gpr(s, a, L, i, out);
        break;
      }
      case AIR_BYTE_SCAN_LUT: {
        unsigned out = a->reg[i] >= 0 ? (unsigned)a->reg[i] : L->tmp0;
        unsigned t[3], nt = 0, pushed[2], np = 0;
        unsigned pool[3] = {L->tmp0, L->tmp1, L->tmp2};
        for (unsigned j = 0; j < 3; j++)
          if (pool[j] != out) t[nt++] = pool[j];
        unsigned cand[7] = {3, 12, 13, 14, 15, 6, 7};
        for (unsigned j = 0; j < 7 && nt < 3; j++) {
          unsigned r = cand[j];
          if (r != out && r != L->tmp0 && r != L->tmp1 && r != L->tmp2) {
            pushed[np++] = r;
            x64_push(s, r);
            t[nt++] = r;
          }
        }
        if (nt < 3) { s->failed = 1; break; }
        unsigned sa = x64_read_gpr(s, f, a, L, v->a, t[0]);
        unsigned sb = x64_read_gpr(s, f, a, L, v->b, t[1]);
        x64_push(s, sa); x64_push(s, sb);
        x64_pop(s, t[1]); x64_pop(s, t[0]);
        x64_byte_scan_lut(s, out, t[0], t[1], t[2]);
        for (unsigned j = np; j-- > 0;) x64_pop(s, pushed[j]);
        x64_store_result_gpr(s, a, L, i, out);
        break;
      }
      case AIR_CLMUL: {
        unsigned out = a->reg[i] >= 0 ? (unsigned)a->reg[i] : L->tmp0;
        if ((f->target_features & AIR_FEATURE_X64_PCLMUL) && !f->x64_no_sse) {
          unsigned sa = x64_read_gpr(s, f, a, L, v->a, L->tmp0);
          unsigned sb = x64_read_gpr(s, f, a, L, v->b, L->tmp1);
          x64_clmul_hw(s, out, sa, sb, v->aux != 0);
        } else {
          unsigned t[3], nt = 0, pushed[2], np = 0;
          unsigned pool[3] = {L->tmp0, L->tmp1, L->tmp2};
          for (unsigned j = 0; j < 3; j++)
            if (pool[j] != out) t[nt++] = pool[j];
          unsigned cand[7] = {3, 12, 13, 14, 15, 6, 7};
          for (unsigned j = 0; j < 7 && nt < 3; j++) {
            unsigned r = cand[j];
            if (r != out && r != L->tmp0 && r != L->tmp1 && r != L->tmp2) {
              pushed[np++] = r;
              x64_push(s, r);
              t[nt++] = r;
            }
          }
          if (nt < 3) { s->failed = 1; break; }
          unsigned sa = x64_read_gpr(s, f, a, L, v->a, t[0]);
          unsigned sb = x64_read_gpr(s, f, a, L, v->b, t[1]);
          x64_push(s, sa); x64_push(s, sb);
          x64_pop(s, t[1]); x64_pop(s, t[0]);
          x64_clmul_sw(s, out, t[0], t[1], t[2], v->aux != 0);
          for (unsigned j = np; j-- > 0;) x64_pop(s, pushed[j]);
        }
        x64_store_result_gpr(s, a, L, i, out);
        break;
      }
      case AIR_CUSE: {
        unsigned out = a->reg[i] >= 0 ? (unsigned)a->reg[i] : L->tmp0;
        unsigned t[7], nt = 0, pushed[5], np = 0;
        unsigned pool[3] = {L->tmp0, L->tmp1, L->tmp2};
        for (unsigned j = 0; j < 3; j++)
          if (pool[j] != out) t[nt++] = pool[j];
        unsigned cand[8] = {3, 12, 13, 14, 15, 6, 7, 2};
        for (unsigned j = 0; j < 8 && nt < 7; j++) {
          unsigned r = cand[j];
          if (r != out && r != L->tmp0 && r != L->tmp1 && r != L->tmp2) {
            pushed[np++] = r;
            x64_push(s, r);
            t[nt++] = r;
          }
        }
        if (nt < 7) { s->failed = 1; break; }
        unsigned sa = x64_read_gpr(s, f, a, L, v->a, t[0]);
        unsigned sb = x64_read_gpr(s, f, a, L, v->b, t[1]);
        unsigned sc = x64_read_gpr(s, f, a, L, v->c, t[2]);
        x64_push(s, sa); x64_push(s, sb); x64_push(s, sc);
        x64_pop(s, t[2]); x64_pop(s, t[1]); x64_pop(s, t[0]);
        x64_cuse(s, out, t[0], t[1], t[2], t[3], t[4], t[5], t[6],
                 (uint8_t)(v->imm & 0xffu));
        for (unsigned j = np; j-- > 0;) x64_pop(s, pushed[j]);
        x64_store_result_gpr(s, a, L, i, out);
        break;
      }
      case AIR_STRCPY: {
        unsigned out = a->reg[i] >= 0 ? (unsigned)a->reg[i] : L->tmp0;
        unsigned t[3], nt = 0, pushed[2], np = 0;
        unsigned pool[3] = {L->tmp0, L->tmp1, L->tmp2};
        for (unsigned j = 0; j < 3; j++)
          if (pool[j] != out) t[nt++] = pool[j];
        unsigned cand[7] = {3, 12, 13, 14, 15, 6, 7};
        for (unsigned j = 0; j < 7 && nt < 3; j++) {
          unsigned r = cand[j];
          if (r != out && r != L->tmp0 && r != L->tmp1 && r != L->tmp2) {
            pushed[np++] = r;
            x64_push(s, r);
            t[nt++] = r;
          }
        }
        if (nt < 3) { s->failed = 1; break; }
        unsigned sa = x64_read_gpr(s, f, a, L, v->a, t[0]);
        unsigned sb = x64_read_gpr(s, f, a, L, v->b, t[1]);
        x64_push(s, sa); x64_push(s, sb);
        x64_pop(s, t[1]); x64_pop(s, t[0]);
        x64_strcpy(s, out, t[0], t[1], t[2]);
        for (unsigned j = np; j-- > 0;) x64_pop(s, pushed[j]);
        x64_store_result_gpr(s, a, L, i, out);
        break;
      }
      case AIR_BLIT_KEY8: {
        unsigned out = a->reg[i] >= 0 ? (unsigned)a->reg[i] : L->tmp0;
        unsigned t[4], nt = 0, pushed[3], np = 0;
        unsigned pool[3] = {L->tmp0, L->tmp1, L->tmp2};
        for (unsigned j = 0; j < 3; j++)
          if (pool[j] != out) t[nt++] = pool[j];
        unsigned cand[8] = {3, 12, 13, 14, 15, 6, 7, 2};
        for (unsigned j = 0; j < 8 && nt < 4; j++) {
          unsigned r = cand[j];
          if (r != out && r != L->tmp0 && r != L->tmp1 && r != L->tmp2) {
            pushed[np++] = r;
            x64_push(s, r);
            t[nt++] = r;
          }
        }
        if (nt < 4) { s->failed = 1; break; }
        unsigned sa = x64_read_gpr(s, f, a, L, v->a, t[0]);
        unsigned sb = x64_read_gpr(s, f, a, L, v->b, t[1]);
        unsigned sc = x64_read_gpr(s, f, a, L, v->c, t[2]);
        x64_push(s, sa); x64_push(s, sb); x64_push(s, sc);
        x64_pop(s, t[2]); x64_pop(s, t[1]); x64_pop(s, t[0]);
        x64_blit_key8(s, out, t[0], t[1], t[2], t[3], (uint8_t)(v->imm & 0xffu));
        for (unsigned j = np; j-- > 0;) x64_pop(s, pushed[j]);
        x64_store_result_gpr(s, a, L, i, out);
        break;
      }
      case AIR_BOUNDS_CHECK: {
        if (!f->bc_base || !f->bc_fail_fn) break;
        unsigned addr = x64_read_gpr(s, f, a, L, v->a, L->tmp0);
        int width = v->aux;
        /* off = addr - bc_base; if (off >= bc_span) goto ok; */
        x64_imm(s, L->tmp1, f->bc_base);
        x64_mov(s, L->tmp2, addr);
        x64_rr(s, 0x2b, L->tmp2, L->tmp1); /* tmp2 = off */
        x64_imm(s, L->tmp1, f->bc_span);
        x64_cmp_rr(s, L->tmp2, L->tmp1);
        unsigned jae_ok = x64_jcc_rel32(s, 0x3u);
        /* g = off >> 3; sh_byte = *(int8_t*)(bc_shadow + g) */
        x64_mov(s, L->tmp1, L->tmp2);
        x64_shift_imm(s, 5 /* shr */, L->tmp1, 3);
        x64_push(s, L->tmp2); /* save off */
        x64_imm(s, L->tmp2, f->bc_shadow);
        x64_load_i8_idx(s, L->tmp1, L->tmp2, L->tmp1); /* tmp1 = sh_byte */
        x64_pop(s, L->tmp2); /* restore off */
        x64_alu_imm32(s, 4 /* and */, L->tmp2, 7);
        x64_alu_imm32(s, 0 /* add */, L->tmp2, width);
        x64_cmp_rr(s, L->tmp2, L->tmp1);
        unsigned jle_ok = x64_jcc_rel32(s, 0xeu);
        /* Slow path: call AiwnBoundsFail(addr, width) */
        unsigned fa0 = L->abi.n_int_args > 0 ? (unsigned)L->abi.int_args[0] : 0u;
        unsigned fa1 = L->abi.n_int_args > 1 ? (unsigned)L->abi.int_args[1] : 2u;
        x64_mov(s, fa0, addr);
        x64_imm(s, fa1, (uint64_t)width);
        x64_imm(s, L->tmp0, f->bc_fail_fn);
        x64_call_reg(s, L->tmp0);
        unsigned ok_pc = s->len;
        x64_patch_rel32(s, jae_ok, (int32_t)(ok_pc - (jae_ok + 4)));
        x64_patch_rel32(s, jle_ok, (int32_t)(ok_pc - (jle_ok + 4)));
        break;
      }
      case AIR_CALL: {
        const AirCall *c = &f->calls[v->aux];
        /* The intrinsic side effect gives a dead-result call a last use of
         * its own index plus one. Preserve all call/ABI side effects and
         * avoid copying dead results or those read directly at the exit. */
        int scalar_result_used = i != exit_call && (a->last[i] != i+1 || f->nasms || f->npins);

#if !AIR_X64_WIN64
        if(c->x64_ms_abi){
          const AirX64AbiProfile *ms=&air_x64_win64_profile;
          if(!x64_ensure(s,96+c->nargs*32))return 0;
          /* Fill stack slots starting at rsp+32 and stage register arguments
             in their home slots. This avoids register move cycles and leaves
             the required 32-byte shadow space with or without stack args. */
          for(unsigned j=0;j<c->nargs;j++){
            unsigned arg=x64_read_gpr(s,f,a,L,f->call_args[c->arg_start+j].val,L->tmp0);
            x64_store_mem(s,4,(int32_t)j*(int32_t)ms->stack.slot_bytes,arg,8);
          }
          unsigned ms_busy=0;
          for(unsigned j=0;j<c->nargs&&j<ms->n_arg_gprs;j++)ms_busy|=1u<<ms->arg_gprs[j];
          int ms_reg=c->is_short?-1:x64_pick_call_reg(L,ms_busy);
          int ms_mem=0;
          if(!c->is_short){
            if(ms_reg>=0){
              unsigned target=x64_read_gpr(s,f,a,L,v->a,(unsigned)ms_reg);
              x64_mov(s,(unsigned)ms_reg,target);
            }else if(x64_reg_at(a,v->a,s->value_pos)<0&&f->v[v->a].op!=AIR_IMM){
              ms_mem=1;
            }else{
              if(!L->pinned_mask)return 0;
              unsigned target=x64_read_gpr(s,f,a,L,v->a,L->tmp0);
              x64_store_mem(s,5 /* rbp */,L->call_tmp_disp,target,8);
              ms_mem=2;
            }
          }
          for(unsigned j=0;j<c->nargs&&j<ms->n_arg_gprs;j++)x64_load_mem(s,ms->arg_gprs[j],4,(int32_t)j*(int32_t)ms->stack.slot_bytes,8,0);
          if(c->is_short){
            unsigned site=x64_call_rel32(s);
            if(!x64_record_blob_ref(off,site,c->short_data_idx,0,2))return 0;
          }else if(ms_mem){
            x64_call_mem(s,5 /* rbp */,ms_mem==1?x64_spill_disp(L,x64_spill_at(a,v->a,s->value_pos)):L->call_tmp_disp);
          }else x64_call_reg(s,(unsigned)ms_reg);
          if(c->sysv_ret_abi==AIR_ABI_SSE128)
            x64_movdqu_ldst(s,0,5,L->frame_base_disp+c->sysv_ret_offset,1);
          else x64_store_result_gpr(s,a,L,i,ms->result_gprs[0]);
          break;
        }
#endif
        if(c->x64_tls_gd){
          if(AIR_X64_WIN64 || !x64_ensure(s,32))return 0;
          /* Contiguous 16-byte ELF sequence. GNU ld can relax it in a PIE
             or executable, while a separately loaded DSO retains TLSGD.
             data16 lea symbol@tlsgd(%rip),%rdi; data16 data16 rex64 call. */
          x64_put(s,UINT32_C(0x3d8d4866),4);
          unsigned arg=s->len;
          x64_put(s,0,4);
          if(!x64_record_blob_ref(off,arg,c->tls_gd_data_idx,0,X64_REF_TLSGD))return 0;
          x64_put(s,UINT32_C(0xe8486666),4);
          unsigned call=s->len;
          x64_put(s,0,4);
          if(!x64_record_blob_ref(off,call,c->short_data_idx,0,2))return 0;
          x64_store_result_gpr(s,a,L,i,0); /* system resolver returns the address in RAX */
          break;
        }
        int is_tail = c->is_sibling_tail && b->exit == AIR_RET && i == b->result &&
                      !c->is_vararg && !f->is_vararg && !f->has_setjmp &&
                      !f->npins && !f->nasms &&
                      !c->sysv_ret_abi && !f->sysv_ret_abi &&
                      c->ret_f64 == (uint8_t)(f->ret_f64 != 0);
        if (is_tail) {
          for (unsigned t = i + 1; t < b->end; t++)
            if (f->v[t].op != AIR_NOP) { is_tail = 0; break; }
        }
        if (is_tail) {
#if AIR_X64_WIN64
          if (c->nargs > x64_abi.n_arg_gprs) is_tail = 0;
#else
          unsigned ni_t = 0, nf_t = 0;
          for (unsigned j = 0; j < c->nargs; j++) {
            if (f->call_args[c->arg_start + j].on_stack.size) {is_tail=0;break;}
            if (f->call_args[c->arg_start + j].is_f64) nf_t++;
            else ni_t++;
          }
          if (ni_t > x64_abi.n_arg_gprs || nf_t > x64_abi.n_arg_xmms) is_tail = 0;
#endif
        }
        /* Legacy SysV callers promise to preserve registers which this
         * foreign convention can destroy; they must regain control. */
        if(c->x64_preserve_none==1)is_tail=0;
        if(c->x64_preserve_none&&(AIR_X64_WIN64||f->npins||L->classic_pop||c->nargs>6||
           c->is_vararg||c->sysv_ret_abi||c->ret_f64))return 0;
        if (c->musttail && !is_tail) return 0; /* Never silently degrade the guarantee. */
        if (x64_ordinary_call_pack(c,is_tail) && x64_parallel_call_ok(f, L, c)) {
          if (!x64_parallel_call(s, f, a, L, v, c, off)) return 0;
          if(c->sysv_ret_abi)goto deliver_abi_result;
          if (scalar_result_used && !x64_call_result_feeds_ext(f, a, b, i)) {
            if (c->ret_f64) x64_store_result_xmm(s, a, L, i, x64_ret_xmm(L, 0));
            else x64_store_result_gpr(s, a, L, i, x64_ret_gpr(L, 0));
          }
          break;
        }
        if (!x64_ensure(s, 256 + c->nargs * 32)) { return 0; }
        /* 1. Store stack arguments first (from spill/imm/regs before clobbering arg regs). */
#if AIR_X64_WIN64
        if (is_tail && !c->is_short) {
          unsigned cr = x64_read_gpr(s, f, a, L, v->a, L->tmp1);
          x64_mov(s, L->tmp1, cr);
        }
        for (unsigned j = x64_abi.n_arg_gprs; j < c->nargs; j++) {
          const AirCallArg *ca = &f->call_args[c->arg_start + j];
          int32_t sdisp = x64_arg_home_bytes + (int32_t)(j - x64_abi.n_arg_gprs) * x64_stack_slot;
          if (ca->is_f64) {
            unsigned r = x64_read_xmm(s, f, a, L, ca->val, x64_xmm_tmp0);
            x64_movsd_store(s, 4 /* rsp */, sdisp, r);
          } else {
            unsigned r = x64_read_gpr(s, f, a, L, ca->val, L->tmp0);
            x64_store_mem(s, 4 /* rsp */, sdisp, r, 8);
          }
        }
        /* Load register arguments (slots 0..3). Since values crossing calls are spilled
           (or imm/arg), reading them into arg regs cannot clobber any live arg!
           Still, if a value is in a caller-saved reg (last use IS this call), save
           callee-pointer/args carefully by staging any conflicting reg moves?
           Wait: a value whose last use is THIS call might be in a caller-saved reg!
           If we push or stage? Even cleaner: check if any reg arg is in a later target reg! */
        unsigned nreg = c->nargs < L->abi.n_int_args ? c->nargs : L->abi.n_int_args;
        if (c->is_vararg && L->abi.mirror_variadic_fp) {
          unsigned j = 0;
          while (j < nreg && !f->call_args[c->arg_start + j].is_f64) ++j;
          if (j < nreg) {
            if (!x64_win64_fp_vararg(s, f, a, L, v, c, nreg, off)) return 0;
            goto deliver_abi_result;
          }
        }
        /* Push GPR reg args that live in caller-saved regs, then pop into target regs! */
        int gpr_pushed[X64_INLINE_GPR_ARGS] = {0};
        for (unsigned j = 0; j < nreg; j++) {
          const AirCallArg *ca = &f->call_args[c->arg_start + j];
          if (!ca->is_f64 && x64_reg_at(a,ca->val,s->value_pos) >= 0) {
            x64_push(s, (unsigned)x64_reg_at(a,ca->val,s->value_pos));
            gpr_pushed[j] = 1;
          }
        }
        for (int j = (int)nreg - 1; j >= 0; j--) {
          if (gpr_pushed[j]) x64_pop(s, (unsigned)L->abi.int_args[j]);
        }
        for (unsigned j = 0; j < nreg; j++) {
          const AirCallArg *ca = &f->call_args[c->arg_start + j];
          if (!ca->is_f64 && !gpr_pushed[j]) {
            unsigned r = x64_read_gpr(s, f, a, L, ca->val, (unsigned)L->abi.int_args[j]);
            x64_mov(s, (unsigned)L->abi.int_args[j], r);
          }
        }
        /* XMM reg args (0..3) */
        for (unsigned j = 0; j < nreg; j++) {
          const AirCallArg *ca = &f->call_args[c->arg_start + j];
          if (ca->is_f64) {
            /* If in another xmm0..3, stage via stack? Win64 has at most 4 */
            unsigned r = x64_read_xmm(s, f, a, L, ca->val, (unsigned)j);
            if (r != j) x64_movapd(s, j, r);
          }
        }
        if (is_tail) {
          x64_emit_epilogue_body(s, f, L);
          if (!c->is_short) {
            x64_jmp_reg(s, L->tmp1);
          } else {
            unsigned site = x64_jmp_rel32(s);
            if (!x64_record_blob_ref(off, site, c->short_data_idx, 0, 2))
              return 0;
          }
          tail_returned = 1;
          break;
        }
        if (!c->is_short) {
          unsigned win_busy = 0;
          for (unsigned j = 0; j < nreg; j++) {
            if (!f->call_args[c->arg_start + j].is_f64)
              win_busy |= 1u << (unsigned)L->abi.int_args[j];
          }
          if (x64_reg_at(a,v->a,s->value_pos) >= 0 && !(win_busy & (1u << (unsigned)x64_reg_at(a,v->a,s->value_pos)))) {
            x64_call_reg(s, (unsigned)x64_reg_at(a,v->a,s->value_pos));
          } else if (x64_reg_at(a,v->a,s->value_pos) < 0 && f->v[v->a].op != AIR_IMM) {
            x64_call_mem(s, 5 /* rbp */, x64_spill_disp(L,x64_spill_at(a,v->a,s->value_pos)));
          } else {
            int wc = x64_pick_call_reg(L, win_busy);
            if (wc < 0) return 0;
            unsigned cr = x64_read_gpr(s, f, a, L, v->a, (unsigned)wc);
            x64_call_reg(s, cr);
          }
        } else {
          unsigned site = x64_call_rel32(s);
          if (!x64_record_blob_ref(off, site, c->short_data_idx, 0, 2)) {
            return 0;
          }
        }
#else
        /* SysV x86-64 ABI */
        unsigned gi_c = 0, xi_c = 0, st_c = 0;
        int gpr_arg_idx[AIR_X64_MAX_GPR_ARGS], ngpr_a = 0;
        int xmm_arg_idx[AIR_X64_MAX_XMM_ARGS], nxmm_a = 0, have_full_xmm=0;
        for (unsigned j = 0; j < c->nargs; j++) {
          const AirCallArg *ca = &f->call_args[c->arg_start + j];
          if(ca->on_stack.size) {
            st_c=air_sysv_arg_slot(st_c,ca->on_stack.align);
            unsigned src=x64_read_gpr(s,f,a,L,ca->val,L->tmp0);
            unsigned scratch=src==L->tmp1?L->tmp2:L->tmp1;
            for(unsigned k=0;k<ca->on_stack.size;){
              unsigned rem=ca->on_stack.size-k,width=rem>=8?8:rem>=4?4:rem>=2?2:1;
              if(!x64_ensure(s,32))return 0;
              x64_load_mem(s,scratch,src,(int32_t)k,(int)width,0);
              x64_store_mem(s,4,x64_arg_home_bytes+(int32_t)(st_c*x64_stack_slot+k),scratch,(int)width);
              k+=width;
            }
            st_c+=(ca->on_stack.size+7)/8;
          } else if (ca->is_f64) {
            if (xi_c < L->abi.n_fp_args) {
              xmm_arg_idx[nxmm_a++] = (int)j; xi_c++;
              int width=(int)air_x64_vec_arg_bytes(ca->is_f64);
              if(width>have_full_xmm)have_full_xmm=width;
            }
            else if(ca->is_f64==AIR_ARG_XMM128){
              st_c=(st_c+1)&~1u;
              unsigned src=x64_read_gpr(s,f,a,L,ca->val,L->tmp0);
              x64_movdqu_ldst(s,x64_xmm_tmp0,src,0,0);
              x64_movdqu_ldst(s,x64_xmm_tmp0,4,x64_arg_home_bytes+(int32_t)st_c*x64_stack_slot,1);
              st_c+=2;
            }
            else {
              unsigned r = x64_read_xmm(s, f, a, L, ca->val, x64_xmm_tmp0);
              x64_movsd_store(s, 4 /* rsp */, x64_arg_home_bytes + (int32_t)st_c * x64_stack_slot, r);
              st_c++;
            }
          } else {
            if (gi_c < L->abi.n_int_args) { gpr_arg_idx[ngpr_a++] = (int)j; gi_c++; }
            else {
              unsigned r = x64_read_gpr(s, f, a, L, ca->val, L->tmp0);
              x64_store_mem(s, 4 /* rsp */, x64_arg_home_bytes + (int32_t)st_c * x64_stack_slot, r, 8);
              st_c++;
            }
          }
        }
        /* Parallel-safe load of XMM register arguments before GPR args/callee
           staging: x64_read_xmm uses L->tmp0 for float immediates, which may
           overlap argument registers when r10/r11/rax are pinned. */
        /* A full-width XMM source is a GPR-held address. Snapshot it before
           parallel GPR setup can overwrite its address, and snapshot scalar
           XMM sources too so that loading an earlier vector cannot clobber one. */
        int xmm_full_stage=nxmm_a*have_full_xmm;
        if(xmm_full_stage){
          x64_alu_imm32(s,5,4,xmm_full_stage);
          for(int j=0;j<nxmm_a;j++){
            if(!x64_ensure(s,32))return 0;
            const AirCallArg *arg=&f->call_args[c->arg_start+(unsigned)xmm_arg_idx[j]];
            if(arg->is_f64==AIR_ARG_ZMM512){
              unsigned src=x64_read_gpr(s,f,a,L,arg->val,L->tmp0);
              x64_zmm_load(s,x64_xmm_tmp0,src,0);
              x64_zmm_store(s,x64_xmm_tmp0,4,j*have_full_xmm);
            }else if(arg->is_f64==AIR_ARG_YMM256){
              unsigned src=x64_read_gpr(s,f,a,L,arg->val,L->tmp0);
              x64_ymm_load(s,x64_xmm_tmp0,src,0);
              x64_ymm_store(s,x64_xmm_tmp0,4,j*have_full_xmm);
            }else if(arg->is_f64==AIR_ARG_XMM128){
              unsigned src=x64_read_gpr(s,f,a,L,arg->val,L->tmp0);
              x64_movdqu_ldst(s,x64_xmm_tmp0,src,0,0);
              x64_movdqu_ldst(s,x64_xmm_tmp0,4,j*have_full_xmm,1);
            }else{
              unsigned src=x64_read_xmm(s,f,a,L,arg->val,x64_xmm_tmp0);
              x64_movsd_store(s,4,j*have_full_xmm,src);
            }
          }
        }
        int xmm_staged = 0;
        for (int j = 0; !xmm_full_stage && j < nxmm_a; j++) {
          unsigned vid = f->call_args[c->arg_start + (unsigned)xmm_arg_idx[j]].val;
          if (x64_reg_at(a,vid,s->value_pos) >= 0 && x64_reg_at(a,vid,s->value_pos) != j && x64_reg_at(a,vid,s->value_pos) < nxmm_a) {
            xmm_staged = 1; break;
          }
        }
        if(xmm_full_stage){
          for(int j=0;j<nxmm_a;j++){
            if(!x64_ensure(s,16))return 0;
            const AirCallArg *arg=&f->call_args[c->arg_start+(unsigned)xmm_arg_idx[j]];
            if(arg->is_f64==AIR_ARG_ZMM512)x64_zmm_load(s,(unsigned)j,4,j*have_full_xmm);
            else if(arg->is_f64==AIR_ARG_YMM256)x64_ymm_load(s,(unsigned)j,4,j*have_full_xmm);
            else if(arg->is_f64==AIR_ARG_XMM128)x64_movdqu_ldst(s,(unsigned)j,4,j*have_full_xmm,0);
            else x64_movsd_load(s,(unsigned)j,4,j*have_full_xmm);
          }
          x64_alu_imm32(s,0,4,xmm_full_stage);
        }else if (xmm_staged) {
          /* Rare cyclic XMM shuffle: spill to temporary stack slots below rsp */
          int sub_x = ((nxmm_a * 8) + 15) & ~15;
          x64_alu_imm32(s, 5 /* sub */, 4 /* rsp */, sub_x);
          for (int j = 0; j < nxmm_a; j++) {
            unsigned vid = f->call_args[c->arg_start + (unsigned)xmm_arg_idx[j]].val;
            unsigned r = x64_read_xmm(s, f, a, L, vid, x64_xmm_tmp0);
            x64_movsd_store(s, 4 /* rsp */, j * 8, r);
          }
          for (int j = 0; j < nxmm_a; j++)
            x64_movsd_load(s, (unsigned)j, 4 /* rsp */, j * 8);
          x64_alu_imm32(s, 0 /* add */, 4 /* rsp */, sub_x);
        } else {
          for (int j = 0; j < nxmm_a; j++) {
            unsigned vid = f->call_args[c->arg_start + (unsigned)xmm_arg_idx[j]].val;
            unsigned r = x64_read_xmm(s, f, a, L, vid, (unsigned)j);
            x64_movapd(s, (unsigned)j, r);
          }
        }
        int need_rax_setup = x64_sysv_varg_uses_rax(f, c, (unsigned)nxmm_a);
        unsigned busy_mask = need_rax_setup ? (1u << 0) : 0u;
        for (int j = 0; j < ngpr_a; j++)
          busy_mask |= 1u << (unsigned)L->abi.int_args[j];
        /* Stage an indirect callee in a volatile register that is neither pinned
           nor an active argument/RAX register (never L->tmp1 unconditionally, since
           pinning r10/r11 promotes RCX to L->tmp1 and arg 4 overwrites it). Fall
           back to an indirect memory call when all volatile GPRs are busy/pinned. */
        unsigned callee_reg = L->tmp1;
        int use_mem_callee = 0;
        int32_t mem_callee_disp = 0;
        if (!c->is_short) {
          int existing = x64_reg_at(a, v->a, s->value_pos);
          if (!is_tail && existing >= 0 &&
              (unsigned)existing != L->tmp0 && (unsigned)existing != L->tmp2 &&
              !(busy_mask & (1u << (unsigned)existing))) {
            callee_reg = (unsigned)existing;
          } else {
            int cand = x64_pick_call_reg(L, busy_mask);
            if (cand >= 0) {
              callee_reg = (unsigned)cand;
              unsigned cr = x64_read_gpr(s, f, a, L, v->a, callee_reg);
              x64_mov(s, callee_reg, cr);
            } else if (existing >= 0 && !(busy_mask & (1u << (unsigned)existing))) {
              callee_reg = (unsigned)existing;
            } else if (existing < 0 && f->v[v->a].op != AIR_IMM) {
              if (is_tail) return 0;
              use_mem_callee = 1;
              mem_callee_disp = x64_spill_disp(L,x64_spill_at(a,v->a,s->value_pos));
            } else {
              if (is_tail || !L->pinned_mask) return 0;
              unsigned cr = x64_read_gpr(s, f, a, L, v->a, L->tmp0);
              x64_store_mem(s, 5 /* rbp */, L->call_tmp_disp, cr, 8);
              use_mem_callee = 1;
              mem_callee_disp = L->call_tmp_disp;
            }
          }
        }
        /* Stack and XMM arguments are already placed. Use straight
         * register moves for the remaining variadic GPR arguments when
         * the cycle scratch is reserved and cannot be the callee. */
        /* The approved native integer sibling transfer has the same
         * parallel-copy contract as an ordinary call. The indirect target
         * must survive both the cycle scratch and epilogue. Stay on the
         * old path for mixed classes, custom ABIs or rematerialization
         * depending on a register which an earlier copy may overwrite. */
        /* Keep the established encoding for inferred sibling calls. The
         * extended register pack has measured value on ordinary indirect
         * dispatch with every native integer argument register occupied;
         * small direct/partial packs otherwise perturb unrelated text. All
         * explicit musttail edges retain their checked parallel-copy path. */
        int pack_edge=c->musttail||(!c->is_short&&ngpr_a==(int)L->abi.n_int_args);
        int tail_moves = is_tail && pack_edge && f->is_aot && !L->abi.explicit_profile &&
                         !L->classic_pop && !nxmm_a && !L->opaque_asm &&
                         !f->npins && (c->is_short || callee_reg == L->tmp1) &&
                         L->tmp1 != L->tmp2 && x64_parallel_call_ok(f,L,c);
        for (int j=0; tail_moves && j<ngpr_a; ++j) {
          unsigned vid=f->call_args[c->arg_start+(unsigned)gpr_arg_idx[j]].val;
          if (x64_reg_at(a,vid,s->value_pos)<0 && f->v[vid].op!=AIR_IMM &&
              x64_spill_at(a,vid,s->value_pos)<0) tail_moves=0;
        }
        int packed_pn=tail_moves&&c->x64_preserve_none==2&&f->c_preserve_none;
        if (tail_moves || (c->is_vararg && !f->npins && !L->opaque_asm)) {
          x64_parallel_int_args(s,f,a,L,c,gpr_arg_idx,(unsigned)ngpr_a,
                                packed_pn?x64_pn_args:L->abi.int_args);
        } else {
          /* When no later GPR arg reads a register overwritten by an earlier
           * arg move (always true for 1-arg calls/tail-calls and disjoint packs),
           * emit direct movs instead of stack push/pop pairs. */
          int direct_gpr_ok = !L->classic_pop && ngpr_a > 0;
          unsigned written_mask = 0;
          for (int j = 0; direct_gpr_ok && j < ngpr_a; j++) {
            unsigned vid = f->call_args[c->arg_start + (unsigned)gpr_arg_idx[j]].val;
            int sr = x64_reg_at(a, vid, s->value_pos);
            if (sr >= 0) {
              if (written_mask & (1u << (unsigned)sr)) direct_gpr_ok = 0;
            } else if (f->v[vid].op != AIR_IMM && x64_spill_at(a, vid, s->value_pos) < 0) {
              direct_gpr_ok = 0;
            }
            written_mask |= 1u << (unsigned)L->abi.int_args[j];
          }
          if (direct_gpr_ok) {
            for (int j = 0; j < ngpr_a; j++) {
              unsigned vid = f->call_args[c->arg_start + (unsigned)gpr_arg_idx[j]].val;
              unsigned dst = (unsigned)L->abi.int_args[j];
              unsigned r = x64_read_gpr(s, f, a, L, vid, dst);
              x64_mov(s, dst, r);
            }
          } else {
            int gpr_pushed[X64_INLINE_GPR_ARGS] = {0};
            for (int j = 0; j < ngpr_a; j++) {
              unsigned vid = f->call_args[c->arg_start + (unsigned)gpr_arg_idx[j]].val;
              if (x64_reg_at(a,vid,s->value_pos) >= 0) {
                x64_push(s, (unsigned)x64_reg_at(a,vid,s->value_pos));
                gpr_pushed[j] = 1;
              }
            }
            for (int j = ngpr_a - 1; j >= 0; j--) {
              if (gpr_pushed[j]) x64_pop(s, (unsigned)L->abi.int_args[j]);
            }
            for (int j = 0; j < ngpr_a; j++) {
              if (!gpr_pushed[j]) {
                unsigned vid = f->call_args[c->arg_start + (unsigned)gpr_arg_idx[j]].val;
                unsigned r = x64_read_gpr(s, f, a, L, vid, (unsigned)L->abi.int_args[j]);
                x64_mov(s, (unsigned)L->abi.int_args[j], r);
              }
            }
          }
        }
        /* SysV vararg metadata: %al = number of XMM arg regs. The native
           convention also mirrors the guest argc into %ah; a profile may
           select another GPR or none. */
        if (need_rax_setup) {
          int8_t argc_reg = AIR_ABI_REG_AH; /* native default */
          const AirAbiProfile *ap = f->abi_profile;
          if (!ap && air_abi_profile_depth()) ap = air_abi_current_profile();
          if (ap) argc_reg = ap->argc_reg;
          int argc_gpr = -1;
          if (argc_reg >= 0 && argc_reg < 16 && argc_reg != 0) {
            argc_gpr = argc_reg;
            for (unsigned j = 0; j < (unsigned)ngpr_a; j++)
              if (L->abi.int_args[j] == argc_gpr) argc_gpr = -1;
            if (argc_gpr == (int)callee_reg || argc_gpr == (int)L->tmp0 ||
                argc_gpr == (int)L->tmp1 || argc_gpr == (int)L->tmp2 ||
                x64_abi_saved_gpr(L, argc_gpr))
              argc_gpr = -1;
            for (unsigned j = 0; j < L->abi.n_ret_gprs; j++)
              if (L->abi.ret_gprs[j] == argc_gpr) argc_gpr = -1;
          }
          if (argc_reg == AIR_ABI_REG_AH) {
            if (c->has_vargc_val) {
              unsigned vr = x64_read_gpr(s, f, a, L, c->vargc_val, 0 /* rax */);
              x64_mov(s, 0 /* rax */, vr);
              x64_alu_imm32(s, 4 /* and */, 0, 0xff);
              x64_shift_imm(s, 4 /* shl */, 0, 8);
              if (nxmm_a > 0) x64_alu_imm32(s, 1 /* or */, 0, nxmm_a);
            } else {
              uint64_t ax = ((uint64_t)(c->vargc_imm & 0xff) << 8) | (uint64_t)(nxmm_a & 0xff);
              x64_imm(s, 0 /* rax */, ax);
            }
          } else {
            /* No %ah mirror: %al still carries the XMM count. An argc GPR is
             * materialized only when it cannot collide with an argument,
             * staging, scratch, callee-saved or result register. */
            if (argc_gpr >= 0) {
              if (c->has_vargc_val) {
                unsigned vr = x64_read_gpr(s, f, a, L, c->vargc_val, (unsigned)argc_gpr);
                if (vr != (unsigned)argc_gpr) x64_mov(s, (unsigned)argc_gpr, vr);
                x64_alu_imm32(s, 4 /* and */, (unsigned)argc_gpr, 0xff);
              } else {
                x64_imm(s, (unsigned)argc_gpr, (uint64_t)(c->vargc_imm & 0xff));
              }
            }
            x64_imm(s, 0 /* rax */, (uint64_t)(nxmm_a & 0xff));
          }
        }
        if(c->x64_preserve_none){
          if(!c->is_short&&(use_mem_callee||(callee_reg!=11&&callee_reg!=10&&callee_reg!=0)))return 0;
          if(is_tail)x64_emit_epilogue_body(s,f,L);
          else{
            /* Even number of pushes: preserve 16-byte call alignment; rbp
             * and the five SysV nonvolatile GPRs survive a foreign call. */
            static const unsigned saved[6]={3,5,12,13,14,15};
            for(unsigned j=0;j<6;++j)x64_push(s,saved[j]);
          }
          if(!packed_pn)for(unsigned j=0;j<c->nargs;++j)
            x64_mov(s,(unsigned)x64_pn_args[j],(unsigned)L->abi.int_args[j]);
        }
        if (is_tail) {
          if(!c->x64_preserve_none)x64_emit_epilogue_body(s, f, L);
          if (!c->is_short) {
            x64_jmp_reg(s, callee_reg);
          } else {
            unsigned site = x64_jmp_rel32(s);
            if (!x64_record_blob_ref(off, site, c->short_data_idx, 0, 2))
              return 0;
          }
          tail_returned = 1;
          break;
        }
        if (!c->is_short) {
          if (use_mem_callee) x64_call_mem(s, 5 /* rbp */, mem_callee_disp);
          else x64_call_reg(s, callee_reg);
        } else {
          unsigned site = x64_call_rel32(s);
          if (!x64_record_blob_ref(off, site, c->short_data_idx, 0, 2)) {
            return 0;
          }
        }
        if(c->x64_preserve_none){
          static const unsigned restore[6]={15,14,13,12,5,3};
          for(unsigned j=0;j<6;++j)x64_pop(s,restore[j]);
        }
#endif
        deliver_abi_result:;
        /* Preserve ordinary call semantics. A positive producer witness
         * alone is insufficient: recheck the final IR, identity and ABI
         * after optimization. No call reload/edge bridge may clobber the
         * live physical result lanes before the ordinary epilogue. */
        const AirValue *rh=b->exit==AIR_RET?f->v+b->result:NULL;
        const X64RaBinding *rb=L->holes?L->holes->residency:NULL;
        if(!AIR_X64_WIN64&&air_function_feature_enabled(f,AIR_OPT_FEATURE_X64_ABI_TRANSFER)&&
           c->x64_private_return&&i+1==b->end&&rh&&
           rh->op==AIR_FRAME_ADDR&&(int64_t)rh->imm==c->sysv_ret_offset&&
           c->sysv_ret_abi==f->sysv_ret_abi&&!air_x87_result_slots(c->sysv_ret_abi)&&
           c->sysv_ret_abi<16&&(c->sysv_ret_abi>>2)&&
           !L->graph_splits&&(!rb||!rb->index||!rb->index[k])&&!f->abi_profile&&
           !f->nasms&&!f->npins&&!f->has_setjmp&&!f->x64_gnu_setjmp&&
           !c->x64_preserve_none&&!f->x64_debug&&!f->x64_cfi){
          abi_return_live=1;break;
        }
        unsigned x87_count=air_x87_result_slots(c->sysv_ret_abi);
        if(x87_count){
          /* Spill real ST0, then imaginary ST1 for COMPLEX_X87. */
          int32_t d=L->frame_base_disp+c->sysv_ret_offset;
          for(unsigned j=0;j<x87_count;j++)x64_x87_mem(s,5,d+(int32_t)j*16,1);
        } else if(c->sysv_ret_abi==AIR_ABI_ZMM512){
          x64_zmm_store(s,air_x64_sysv_profile.result_xmms[0],5,L->frame_base_disp+c->sysv_ret_offset);
        } else if(c->sysv_ret_abi==AIR_ABI_AVX256){
          x64_ymm_store(s,air_x64_sysv_profile.result_xmms[0],5,L->frame_base_disp+c->sysv_ret_offset);
        } else if(c->sysv_ret_abi==AIR_ABI_SSE128){
          x64_movdqu_ldst(s,air_x64_sysv_profile.result_xmms[0],5,
                          L->frame_base_disp+c->sysv_ret_offset,1);
        } else if(c->sysv_ret_abi){
          int32_t d=L->frame_base_disp+c->sysv_ret_offset;
          unsigned gi=0,xi=0,abi=c->sysv_ret_abi;
          /* AIR's sysv_ret_abi encoding explicitly names SysV result lanes. */
          for(unsigned j=0;j<2;j++,abi>>=2){
            unsigned c1=abi&3;
            if(c1==AIR_ABI_INTEGER)
              x64_store_mem(s,5,d+(int32_t)j*8,x64_ret_gpr(L,gi++),8);
            else if(c1==AIR_ABI_SSE)
              x64_movsd_store(s,5,d+(int32_t)j*8,x64_ret_xmm(L,xi++));
          }
        } else if (scalar_result_used && !x64_call_result_feeds_ext(f, a, b, i)) {
          if (c->ret_f64) {
            x64_store_result_xmm(s, a, L, i, x64_ret_xmm(L, 0));
          } else {
            unsigned vset_r = 0;
            unsigned retarget_vs = x64_vset_retarget_home(s, f, a, L, b, i, flags_copy, sc->var_zext, sc->var_sext, &vset_r);
            if (retarget_vs != UINT32_MAX) {
              x64_mov(s, vset_r, x64_ret_gpr(L, 0));
              skip_vset_id = retarget_vs;
            } else {
              x64_store_result_gpr(s, a, L, i, x64_ret_gpr(L, 0));
            }
          }
        }
        break;
      }
      case AIR_PREFETCH: {
        /* Baseline x86-64 uses the same SSE cache hint for reads and writes.
         * Encoding: 0F 18 /0..3 (NTA, T0, T1, T2), no architectural load. */
        static const unsigned hint[4] = {0,3,2,1};
        unsigned tag=hint[v->aux&3];
        const X64AddrPlan *ap = x64_addr_plan_at(L, i, 0);
        if (ap && !ap->is_lea) {
          int32_t disp = ap->disp;
          unsigned base;
          if (ap->base == X64_ADDR_FRAME_BASE) {
            int64_t fd = (int64_t)L->frame_base_disp + (int64_t)ap->disp;
            if (fd < INT32_MIN || fd > INT32_MAX) return 0;
            base = 5; disp = (int32_t)fd;
          } else {
            base = x64_read_gpr(s, f, a, L, ap->base, L->tmp1);
          }
          if (ap->index == X64_ADDR_NONE) {
            x64_put_rex_opt(s, 0, tag, 0, base);
            x64_put(s, 0x180fu, 2);
            x64_mem_disp(s, tag, base, disp);
          } else {
            unsigned idx = (ap->index == ap->base) ? base
                         : x64_read_gpr(s, f, a, L, ap->index, L->tmp2);
            x64_put_rex_opt(s, 0, tag, idx, base);
            x64_put(s, 0x180fu, 2);
            x64_mem_scaled_disp(s, tag, base, idx, ap->scale, disp);
          }
          break;
        }
        unsigned addr=x64_read_gpr(s,f,a,L,v->a,L->tmp0);
        x64_put_rex_opt(s,0,tag,0,addr);
        x64_put(s,0x180fu,2);
        x64_mem_disp(s,tag,addr,0);
        break;
      }
      case AIR_X64_PAUSE:
        x64_pause(s);
        break;
      case AIR_RAW_ASM: {
        AirRawAsm *ra = &f->asms[v->aux];
        if (air_x64_elf_label(ra)) {
          if (AIR_X64_WIN64) return 0;
          ra->emit_off = s->len;
          break;
        }
        if(ra->x64_fragment){
          if(ra->bytes||ra->len||ra->reloc_start||ra->nrelocs||
             !x64_emit_native_fragment(s,f,L,(AirX64Fragment)ra->x64_fragment))return 0;
          break;
        }
        if (f->x64_place_raw)
          f->x64_place_raw(f->x64_place_raw_context,(unsigned)v->aux,s->len,ra);
        if (!x64_ensure(s, ra->len + 16)) { return 0; }
        ra->emit_off = s->len;
        if (ra->len) {
          memcpy(s->bytes + s->len, ra->bytes, ra->len);
          s->len += ra->len;
          sc->rbp_cache.end = UINT_MAX;
        }
        break;
      }
      default:
        s->unsupported=1;
        s->rejected_line=(unsigned)v->line;
        return 0;
      }
      if (L->redir_val != UINT32_MAX && L->redir_val != i)
        L->redir_val = UINT32_MAX;
      if (fn_has_ymm && x64_op_uses_ymm(f, v)) {
        if (f->nb > 4096) x64_vzeroupper(s);
        else ymm_dirty = 1;
      }
      if(L->graph_splits && v->op==AIR_CALL && !x64_graph_call_bridge(s,f,a,L,b,i,1)) return 0;
      if(f->x64_debug&&v->debug_location&&s->len>debug_start)
        x64_debug_emit(f,L,debug_start,v->debug_location);
    }

    /* ---- Block Terminator ---- */
    if (!x64_ensure(s, 128)) { return 0; }
    s->value_pos = b->end; /* the exit consumes b->result at the block end */
    L->redir_val = UINT32_MAX;
    /* Native-private unconditional edge assignments precede the terminator
     * boundary, so all physical branch/switch fixups see their bytes. */
    unsigned edge_begin=s->len;
    if (!x64_edge_emit(s, L, k)) return 0;
    if (exit_call != UINT32_MAX) {
      L->redir_val = exit_call;
      L->redir_reg = x64_ret_gpr(L, 0);
    }
    if (!x64_edge_preserves_flags(L, k)) zf_val = -1;
    if (s->len != edge_begin || !x64_edge_preserves_flags(L, k)) cmp_val = -1;
    off->end[k] = s->len;
    prev_fell_through = 0;
    if (b->exit == AIR_RET) {
      if (!tail_returned) {
        if (fn_has_ymm && (ymm_dirty || fn_has_v256_var || s->use_vex_sse)) {
          x64_vzeroupper(s);
          ymm_dirty = 0;
        }
        unsigned ret_g = x64_ret_gpr(L, 0), ret_x = x64_ret_xmm(L, 0);
        unsigned x87_count=air_x87_result_slots(f->sysv_ret_abi);
        if(abi_return_live){ /* Same physical lanes as the incoming call result. */
        } else if(x87_count){
          unsigned src=x64_read_gpr(s,f,a,L,b->result,L->tmp0);
          /* Load imaginary first so the real component is on top at ret. */
          while(x87_count)x64_x87_mem(s,src,(int32_t)(--x87_count)*16,0);
        } else if(f->sysv_ret_abi==AIR_ABI_ZMM512){
          unsigned src=x64_read_gpr(s,f,a,L,b->result,L->tmp0);
          x64_zmm_load(s,ret_x,src,0);
        } else if(f->sysv_ret_abi==AIR_ABI_AVX256){
          unsigned src=x64_read_gpr(s,f,a,L,b->result,L->tmp0);
          x64_ymm_load(s,ret_x,src,0);
        } else if(f->sysv_ret_abi==AIR_ABI_SSE128){
          unsigned src=x64_read_gpr(s,f,a,L,b->result,L->tmp0);
          x64_movdqu_ldst(s,ret_x,src,0,0);
        } else if (L->pair_return) {
          /* Read immutable block-entry homes, not transient VGET copies.
           * RAX is reserved scratch, so writing it first cannot destroy
           * either home, even when the first source is RDX. */
          unsigned lane = 0;
          for (unsigned i = b->start; i < b->end; i++) if (f->v[i].op == AIR_STORE) {
            unsigned dst = x64_ret_gpr(L, lane++);
            const AirValue *x = f->v + f->v[i].b;
            if (x->op == AIR_IMM) x64_imm(s, dst, x->imm);
            else if (a->var_reg[x->imm] >= 0) x64_mov(s, dst, (unsigned)a->var_reg[x->imm]);
            else x64_load_mem(s, dst, 5, x64_var_disp(L, a->var_slot[x->imm]), 8, 0);
          }
        } else if(f->sysv_ret_abi){
          unsigned base=L->tmp0;
          unsigned r0=x64_ret_gpr(L,0), r1=x64_ret_gpr(L,1);
          if(base==r0||base==r1)base=L->tmp1;
          if(base==r0||base==r1)base=L->tmp2;
          unsigned src=x64_read_gpr(s,f,a,L,b->result,base);
          x64_mov(s,base,src);src=base;
          unsigned gi=0,xi=0,abi=f->sysv_ret_abi;
          for(unsigned j=0;j<2;j++,abi>>=2){
            unsigned c1=abi&3;
            if(c1==AIR_ABI_INTEGER)
              x64_load_mem(s,x64_ret_gpr(L,gi++),src,(int32_t)j*8,8,0);
            else if(c1==AIR_ABI_SSE)
              x64_movsd_load(s,x64_ret_xmm(L,xi++),src,(int32_t)j*8);
          }
        } else if (f->ret_f64) {
          if (air_is_xmm_type(f->v[b->result].type)) {
            unsigned xr = x64_read_xmm(s, f, a, L, b->result, ret_x);
            x64_movapd(s, ret_x, xr);
            x64_movq_f2i(s, ret_g, ret_x, f->use_avx);
          } else {
            unsigned gr = x64_read_gpr(s, f, a, L, b->result, ret_g);
            x64_mov(s, ret_g, gr);
            x64_movq_i2f(s, ret_x, ret_g, f->use_avx);
          }
        } else if (x64_spill_at(a, b->result, s->value_pos) == X64_RET_RAX) {
          /* Terminal integer result was computed directly into ret_g (RAX).
           * Ensure 32-bit returns satisfy the widened 64-bit RAX ABI contract. */
          AirType rt = f->v[b->result].type;
          if (rt == AIR_I32 && !x64_val_already_sext(f, b->result, 4))
            x64_sext(s, ret_g, ret_g, 4);
          else if (rt == AIR_U32 && !x64_val_already_zext(f, b->result, 4))
            x64_zero_extend32(s, ret_g);
        } else if (!(L->void_return && f->v[b->result].op==AIR_IMM &&
                     f->v[b->result].type==AIR_U64 && !f->v[b->result].imm &&
                     f->v[b->result].symbol_kind==AIR_SYMBOL_NONE)) {
          unsigned gr = x64_read_gpr(s, f, a, L, b->result, ret_g);
          AirType rt = f->v[b->result].type;
          if (rt == AIR_I32 && !x64_val_already_sext(f, b->result, 4))
            x64_sext(s, ret_g, gr, 4);
          else if (rt == AIR_U32 && !x64_val_already_zext(f, b->result, 4))
            x64_zext(s, ret_g, gr, 4);
          else
            x64_mov(s, ret_g, gr);
        }
        if (sw_active && sw_prefix[k]) {
          x64_ret(s);
        } else {
          int share = (f->x64_opt_flags & AIR_X64_OPT_SHARED_EPILOGUE) &&
                      !L->leaf_noframe && shared_epilogue != UINT32_MAX &&
                      shared_epilogue_bytes > 5 && x64_cold_return(f, k);
          if (share) {
            unsigned site = x64_jmp_rel32(s);
            x64_patch_rel32(s, site, (int32_t)(shared_epilogue - (site + 4)));
            if (pgo_nfix < f->nb * 2u)
              pgo_fix[pgo_nfix++] = (X64PgoFixup){site, f->nb};
            else
              shared_fixup_overflow = 1;
          } else {
            unsigned start = s->len;
            x64_emit_epilogue(s, f, L);
            if ((f->x64_opt_flags & AIR_X64_OPT_SHARED_EPILOGUE) &&
                !L->leaf_noframe && shared_epilogue == UINT32_MAX) {
              shared_epilogue = start;
              shared_epilogue_bytes = s->len - start;
            }
          }
        }
      }
    } else if (b->exit == AIR_JMP) {
      int can_thread = (f->is_aot || (pgo_order && f->heavy_opt)) &&
                       (!f->nasms || closed_labels_ok) &&
                       (!f->x64_debug || (L->holes && L->holes->residency));
      unsigned jt = x64_follow_empty_jmp(f, a, L, can_thread, b->target);
      unsigned nt = next_k < f->nb ? x64_follow_empty_jmp(f, a, L, can_thread, next_k) : next_k;
      if (jt != next_k && (!can_thread || jt != nt)) {
        unsigned site = x64_jmp_rel32(s);
        if (pgo_nfix < f->nb * 2u)
          pgo_fix[pgo_nfix++] = (X64PgoFixup){site, jt};
        if (pgo_order && f->x64_opt_stats&&!source_order) f->x64_opt_stats->pgo_extra_jmps++;
        prev_fell_through = 0;
      } else {
        prev_fell_through = 1;
      }
    } else if (b->exit == AIR_JNZ) {
      /* Always invert when the taken target is physically next (eliminating
       * `jcc +skip; jmp` double-branches) and thread empty forwarder JMPs. */
      int can_thread = (f->is_aot || (pgo_order && f->heavy_opt)) &&
                       (!f->nasms || closed_labels_ok) &&
                       (!f->x64_debug || (L->holes && L->holes->residency));
      unsigned orig_ft = air_jnz_false(b, k);
      unsigned true_t = x64_follow_empty_jmp(f, a, L, can_thread, b->target);
      unsigned false_t = (orig_ft < f->nb)
                             ? x64_follow_empty_jmp(f, a, L, can_thread, orig_ft)
                             : orig_ft;
      unsigned next_t = next_k < f->nb ? x64_follow_empty_jmp(f, a, L, can_thread, next_k) : next_k;
      int invert = true_t != false_t &&
                   (next_k == true_t || (can_thread && next_t == true_t));
      unsigned site;
      if (a->spill[b->result] == AIR_MASKED_BRANCH_FUSED) {
        X64MemOpnd mmo;
        if (x64_try_fold_mem_masked(f, a, L, b, k, &mmo)) {
          int packed[7] = {(int)mmo.base_reg, mmo.index_reg, (int)mmo.scale,
                           (int)mmo.disp, mmo.width,
                           (int)(uint32_t)mmo.imm, (int)(uint32_t)(mmo.imm >> 32)};
          x64_emit_masked_branch(s, f, a, L, b, invert, packed);
        } else {
          x64_emit_masked_branch(s, f, a, L, b, invert, NULL);
        }
        site = s->len - 4;
      } else if (fp_branch_cc) {
        site = x64_jcc_rel32(s, fp_branch_cc ^ (unsigned)invert);
      } else if (fused_cmp >= 0 && f->v[b->result].op == AIR_ZERO) {
        const AirValue *cv = &f->v[b->result];
        X64MemOpnd mo;
        if (x64_try_fold_mem_zero(f, a, L, b, k, cv->a, (unsigned)fused_cmp, &mo)) {
          x64_cmp_mem_imm(s, mo.base_reg, mo.index_reg, mo.scale, mo.disp, mo.width, 0);
        } else if ((int)cv->a != zf_val) {
          int cr = -1, csp = -1;
          int cwide = air_int_width(f->v[cv->a].type) != 32;
          x64_selected_home(s, a, L, cv->a, 0, &cr, &csp);
          if (!L->leaf_noframe && cr < 0 && csp >= 0 && f->v[cv->a].op != AIR_IMM) {
            x64_cmp_mem_imm(s, 5, -1, 0, x64_spill_disp(L, csp), cwide ? 8 : 4, 0);
          } else {
            unsigned cond = x64_read_gpr(s, f, a, L, cv->a, L->tmp0);
            x64_test_rr_width(s, cond, cond, cwide);
          }
        }
        site = x64_jcc_rel32(s, invert ? 0x5u /* jne */ : 0x4u /* je */);
      } else if (fused_cmp >= 0 || flags_copy >= 0) {
        const AirValue *cv = &f->v[b->result];
        AirCc eff_cc = (AirCc)cv->aux;
        unsigned x86_cc = 0;
        int has_x86_cc = 0;
        if (flags_copy < 0 && !(a->spill[b->result] == AIR_CMP_SELECT_FUSED && cmp_val == (int)b->result)) {
          X64MemOpnd mo;
          if (fused_cmp >= 0 && a->spill[b->result]!=AIR_CMP_SELECT_FUSED &&
              x64_try_fold_mem_alu_ex(f, a, L, b, k, (unsigned)fused_cmp, fused_cmp,
                                      sc->var_zext, sc->var_sext, &mo)) {
            if (mo.is_imm) {
              x64_cmp_mem_imm(s, mo.base_reg, mo.index_reg, mo.scale, mo.disp,
                              mo.width, mo.imm);
            } else if (mo.is_rip) {
              unsigned lhs = x64_read_gpr(s, f, a, L, mo.other_id, L->tmp0);
              unsigned site = x64_cmp_rip_reg(s, mo.width, mo.mem_lhs, lhs);
              if (!x64_record_blob_ref(off, site, mo.rip_data_idx, mo.rip_extra, 0))
                return 0;
            } else {
              unsigned lhs = x64_read_gpr(s, f, a, L, mo.other_id, L->tmp0);
              x64_cmp_mem_reg(s, mo.width, mo.mem_lhs, lhs,
                              mo.base_reg, mo.index_reg, mo.scale, mo.disp);
            }
            if (mo.cc_override) eff_cc = (AirCc)(mo.cc_override - 1u);
          } else if (x64_cmp_matches_flags(f, cv, zf_val, &x86_cc)) {
            has_x86_cc = 1;
          } else {
            int narrowed = 0;
            eff_cc = x64_cmp_value_ex(s, f, a, L, sc->var_zext, cv, &narrowed);
          }
        }
        unsigned cc = (flags_copy >= 0 && flags_copy_cc)
                          ? (flags_copy_cc - 1u)
                          : (has_x86_cc ? x86_cc : x64_cc_from_air(eff_cc));
        site = x64_jcc_rel32(s, invert ? (cc ^ 1u) : cc);
      } else {
        X64MemOpnd mo;
        if (x64_try_fold_mem_zero(f, a, L, b, k, b->result, b->end, &mo)) {
          x64_cmp_mem_imm(s, mo.base_reg, mo.index_reg, mo.scale, mo.disp, mo.width, 0);
        } else if ((int)b->result != zf_val) {
          int cr = -1, csp = -1;
          int cwide = air_int_width(f->v[b->result].type) != 32;
          x64_selected_home(s, a, L, b->result, 0, &cr, &csp);
          if (!L->leaf_noframe && cr < 0 && csp >= 0 && f->v[b->result].op != AIR_IMM) {
            x64_cmp_mem_imm(s, 5, -1, 0, x64_spill_disp(L, csp), cwide ? 8 : 4, 0);
          } else {
            unsigned cond = x64_read_gpr(s, f, a, L, b->result, L->tmp0);
            x64_test_rr_width(s, cond, cond, cwide);
          }
        }
        site = x64_jcc_rel32(s, invert ? 0x4u /* je */ : 0x5u /* jne */);
      }
      if (pgo_nfix < f->nb * 2u)
        pgo_fix[pgo_nfix++] = (X64PgoFixup){site, invert ? false_t : true_t};
      if (invert) {
        if (pgo_order && f->x64_opt_stats) {
          if (source_order) f->x64_opt_stats->source_inverted++;
          else f->x64_opt_stats->pgo_branch_inverted++;
        }
        prev_fell_through = 1;
      } else if (next_k != false_t && (!can_thread || next_t != false_t)) {
        /* Keep the not-taken edge correct when the false target is not the
         * physically next block. */
        unsigned js = x64_jmp_rel32(s);
        if (pgo_nfix < f->nb * 2u)
          pgo_fix[pgo_nfix++] = (X64PgoFixup){js, false_t};
        if (pgo_order && f->x64_opt_stats && !source_order)
          f->x64_opt_stats->pgo_extra_jmps++;
        prev_fell_through = 0;
      } else {
        prev_fell_through = 1;
      }
    } else if (b->exit == AIR_NEXT) {
      prev_fell_through = 1;
      if (pgo_order || sc->reach) {
        int can_thread = (f->is_aot || f->heavy_opt) &&
                         (!f->nasms || closed_labels_ok) &&
                         (!f->x64_debug || (L->holes && L->holes->residency));
        unsigned nt = (k + 1 < f->nb)
                          ? x64_follow_empty_jmp(f, a, L, can_thread, k + 1)
                          : k + 1;
        unsigned nxt = next_k < f->nb ? x64_follow_empty_jmp(f, a, L, can_thread, next_k) : next_k;
        if (next_k != nt && (!can_thread || nxt != nt)) {
          unsigned site = x64_jmp_rel32(s);
          if (pgo_nfix < f->nb * 2u)
            pgo_fix[pgo_nfix++] = (X64PgoFixup){site, nt};
          if (pgo_order && f->x64_opt_stats&&!source_order) f->x64_opt_stats->pgo_extra_jmps++;
          prev_fell_through = 0;
        }
      }
    } else if (b->exit == AIR_SWITCH) {
      /* Reordered switches never use an implicit fallthrough. This also
       * makes padding of a physical successor unexecuted by the switch.
       * Save the exact terminator end, not the next block's padded start. */
      unsigned sw_next=sw_end_arr?UINT32_MAX:next_k;
      if (!x64_emit_switch(s, f, b, a, L, sw_next, NULL)) return 0;
      if(sw_end_arr)sw_end_arr[k]=s->len;
      prev_fell_through = 0;
    } else if (b->exit == AIR_JMPI) {
      X64MemOpnd mo;
      if (x64_try_fold_mem_jmpi(f, a, L, b, k, &mo)) {
        if (mo.is_rip) {
          unsigned site = x64_jmp_rip(s);
          if (!x64_record_blob_ref(off, site, mo.rip_data_idx, mo.rip_extra, 0))
            return 0;
        } else {
          x64_jmp_mem_scaled(s, mo.base_reg, mo.index_reg, mo.scale, mo.disp);
        }
      } else {
        unsigned tgt = x64_read_gpr(s, f, a, L, b->result, L->tmp0);
        x64_jmp_reg(s, tgt);
      }
      prev_fell_through = 0;
    } else if (b->exit == AIR_TRAP) {
      x64_ud2(s);
      prev_fell_through = 0;
    } else {
      prev_fell_through = 0;
    }
  }

  /* ---- Fixups ---- */
  const X64RaBinding *placed=L->holes?L->holes->residency:NULL;
  int relax=(placed || f->is_aot)&&!keep_value_offsets&&!icache_pad_spent&&!shared_fixup_overflow;
  for (unsigned i = 0; i < pgo_nfix; i++) {
    unsigned tgt = pgo_fix[i].target;
    if (tgt == f->nb) continue; /* shared epilogue already patched */
    if (!x64_fixup(s, pgo_fix[i].site, off->block[tgt])) return 0;
  }
  {
    int final_ok = !relax ||
                   x64ra_finalize_branches_full(f, off, s, &fp_pool, pgo_fix, pgo_nfix,
                                                placed ? placed->trace : 0, L->meta,
                                                sw_end_arr, shared_epilogue);
    if (!final_ok) return 0;
  }
  /* Only switch terminators are re-emitted after all target offsets are known.
   * Position-independent table entries need no host/linker relocations. */
  if (f->nswitches) {
    unsigned total = s->len;
    for (unsigned pos = 0; pos < f->nb; pos++) {
      unsigned k = pgo_order ? pgo_order[pos] : pos;
      if (sc->reach && !sc->reach[k]) continue;
      const AirBlock *b = &f->block[k];
      if (b->exit != AIR_SWITCH) continue;
      unsigned next_k = UINT32_MAX;
      for (unsigned npos = pos + 1; npos < f->nb; npos++) {
        unsigned cand = pgo_order ? pgo_order[npos] : npos;
        if (!sc->reach || sc->reach[cand]) { next_k = cand; break; }
      }
      s->len = off->end[k];s->value_pos=b->end;
      unsigned sw_next=sw_end_arr?UINT32_MAX:next_k;
      unsigned sw_end=sw_end_arr?sw_end_arr[k]:
                     (next_k<f->nb?off->block[next_k]:total);
      if (!x64_emit_switch(s, f, b, a, L, sw_next, off->block) ||
          s->len != sw_end) return 0;
    }
    s->len = total;
  }
  for (unsigned i = 0; i < off->nladdr_refs; i++) {
    unsigned site = off->laddr_refs[i].site;
    unsigned tb = off->laddr_refs[i].target_block;
    int64_t disp = (int64_t)off->block[tb] - (int64_t)(site + 4);
    if (disp < INT32_MIN || disp > INT32_MAX ||
        !x64_patch_rel32(s, site, (int32_t)disp)) {
      return 0;
    }
  }
  return !s->failed && s->len > 0 && x64_fp_pool_finish(s, &fp_pool);
}

static int x64_generate_mode(AirFunction *f, const AirAllocation *a,
                             X64Layout *L, AirOffsets *off, X64Stream *s,
                             int keep_value_offsets) {
  X64MetaBuf meta = {0};
  X64GenScratch sc = {0};
  int buffered = (f->x64_cfi != NULL || f->x64_debug != NULL);
  L->meta = buffered ? &meta : NULL;
  int ok = x64_generate_mode_impl(f, a, L, off, s, keep_value_offsets, &sc);
  x64_gen_scratch_dispose(&sc);
  L->rbp_cache = NULL;
  L->redir_val = UINT32_MAX;
  L->meta = NULL;
  if (ok && buffered) {
    if (meta.failed) {
      ok = 0;
    } else {
      if (f->x64_cfi) {
        f->x64_cfi(f->x64_cfi_context, SIZE_MAX, 0, 0);
        for (unsigned i = 0; i < meta.ncfi; i++)
          f->x64_cfi(f->x64_cfi_context, meta.cfi[i].at, meta.cfi[i].reg, meta.cfi[i].offset);
      }
      if (f->x64_debug) {
        f->x64_debug(f->x64_debug_context, SIZE_MAX, 0);
        for (unsigned i = 0; i < meta.ndbg; i++)
          f->x64_debug(f->x64_debug_context, meta.dbg[i].at, meta.dbg[i].id);
      }
    }
  }
  free(meta.cfi);
  free(meta.dbg);
  return ok;
}

/* Embedded consumers may need every offset for debugger line maps. */
static inline int x64_generate(AirFunction *f, const AirAllocation *a,
                               X64Layout *layout, AirOffsets *off, X64Stream *s) {
  return x64_generate_mode(f, a, layout, off, s, 1);
}
