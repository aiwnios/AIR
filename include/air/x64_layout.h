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
#  define AIR_COMBINE_AND_ZEXT 1
#endif

/* Cost and availability hooks stay in this backend. The generated target
 * rules decide only the semantic form; these functions decide whether the
 * form is profitable and encodable for the actual registers. */
static inline int x64_lea_available(void) {
  return 1;
}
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
  uint32_t disp = target -(site + 4);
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

enum {
  X64_REF_TLSGD = 5, X64_REF_TPOFF32 = 6, X64_REF_GOTTPOFF = 7,
  X64_REF_REX_GOTPCRELX = 8
};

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
enum { X64_INLINE_GPR_ARGS = AIR_X64_WIN64_GPR_ARGS };
#else
#  define x64_abi air_x64_sysv_profile
enum { X64_INLINE_GPR_ARGS = AIR_X64_SYSV_GPR_ARGS };
#endif
#define x64_int_args (x64_abi.arg_gprs)
#define x64_xmm_tmp0 (x64_abi.scratch_xmms[0])
#define x64_xmm_tmp1 (x64_abi.scratch_xmms[1])
static const int x64_pn_args[6] = {12, 13, 14, 15, 7, 6};

/* Frame argument offsets are relative to RBP after the conventional push.
 * These are constant built-in policies, not a configurable call path. */
#define x64_stack_slot     ((int)x64_abi.stack.slot_bytes)
#define x64_arg_home_bytes ((int)x64_abi.stack.home_bytes)
#define x64_arg_frame_base (2*x64_stack_slot+x64_arg_home_bytes)
#define x64_stack_align    ((int)x64_abi.stack.call_alignment)
#define x64_result_gpr     (x64_abi.result_gprs[0])
#define x64_result_xmm     (x64_abi.result_xmms[0])

/* Per-value clobber record for the precomputed linear scan. The historical
 * summary bits in AirAllocation.reg stay authoritative; these masks name the
 * physical registers behind them so a consumer can ask about one register
 * instead of a whole class. Call-class barriers (calls, bounds checks, raw
 * asm) feed gpr_call/fpr_call, and the implicit RAX/RDX and RCX uses of
 * division and variable shifts feed gpr_fixed. */
typedef struct {
  uint32_t gpr_call, fpr_call, gpr_fixed;
  unsigned call_at; /* nearest call-class barrier after this value */
  uint8_t stable_home; /* no conflicting write before the last use */
  uint8_t precise_asm_only; /* every call-class barrier in range is contract asm */
  uint8_t call_barrier; /* the historical call/raw-asm summary bit */
} X64ClobberRecord;

static inline uint32_t x64_call_clobber_gprs(void) {
  uint32_t mask = 0xffffu &~(uint32_t)x64_abi.reserved_gprs; /* RSP/RBP */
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
  if (!mapped) {
    x64_abi_view_native(v);
    return;
  }
  X64AbiView native;
  x64_abi_view_native(&native);
  if (x64_abi_view_same(v, &native)) *v = native;
}

/*@ assigns \nothing;
    ensures \result <= 0xf;
*/
static inline unsigned x64_cc_from_air(AirCc cc) {
  switch (cc) {
    case AIR_CC_EQ : return 0x4u;
    case AIR_CC_NE : return 0x5u;
    case AIR_CC_SLT : return 0xcu;
    case AIR_CC_SLE : return 0xeu;
    case AIR_CC_SGT : return 0xfu;
    case AIR_CC_SGE : return 0xdu;
    case AIR_CC_ULT : return 0x2u;
    case AIR_CC_ULE : return 0x6u;
    case AIR_CC_UGT : return 0x7u;
    case AIR_CC_UGE : return 0x3u;
    default : return 0x4u;
  }
}

#include "x64_frame_promotion.h"

/* A consumer-specific effective-address recipe: [base + index*(1<<scale) + disp].
 * X64_ADDR_NONE denotes an absent base (no-base LEA) or index (disp-only).
 * X64_ADDR_FRAME_BASE denotes rbp with displacement relative to L->frame_base_disp.
 * Plans are sorted by (at, slot). Small functions stay inline; large functions grow
 * into addr_plans_heap, freed via x64_layout_free_plans. */
enum {
  X64_ADDR_NONE = UINT_MAX, X64_ADDR_FRAME_BASE = UINT_MAX - 1u,
  X64_ADDR_PLAN_INLINE = 64
};
typedef struct {
  unsigned at, base, index;
  uint8_t scale, slot, is_lea, is_multi;
  int32_t disp;
} X64AddrPlan;

#include "x64_ra_transfer.h"
typedef struct X64Layout X64Layout;
typedef struct {
  unsigned next, id, slot;
  uint8_t cls, reg, vec_bytes;
} X64RaBridge;
typedef struct {
  void *ctx;
  int(*assign)(void *, const AirFunction *, AirAllocation *, X64Layout *);
  int(*loc_at)(void *, unsigned, unsigned, int, int *, int *);
  int(*var_at)(void *, unsigned, int *, int *);
  uint8_t *skip;
  int(*sole_local_read)(void *, unsigned, unsigned);
  int(*two_local_reads)(void *, unsigned, unsigned, unsigned);
  const unsigned *ids, *var_ids;
  unsigned *bridge_head, nbridge, cbridge;
  X64RaBridge *bridge;
  int trace;
  uint8_t has_fp_gpr;
  /* Flat indexed physical programs; the index is one plus the step offset. */
  unsigned *index, *length, *in_index, *in_length;
  X64RaCopy *steps;
  unsigned used, cap;
} X64RaBinding;
static inline int x64ra_bridge_recorded(const X64RaBinding *p,unsigned call,unsigned cls,
                                        unsigned reg,int slot) {
  if (!p||!p->bridge_head||slot<0)return 0;
  for (unsigned k=p->bridge_head[call];k;k=p->bridge[k].next) {
    X64RaBridge b = p->bridge[k];
    if (b.cls==cls&&b.reg==reg&&b.slot==(unsigned)slot)return 1;
  }
  return 0;
}
typedef struct {
  X64RaBinding *residency;
  unsigned simd;
} X64Holes;

typedef struct {
  size_t at;
  int reg, offset;
} X64CfiEvent;
typedef struct {
  size_t at;
  unsigned id;
} X64DebugEvent;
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
  /* Exact per-call-record mover eligibility for this immutable selected layout.
   * 0 unknown, 1 ineligible, 2 eligible. Small functions need no allocation. */
  uint8_t call_mover_inline[32], *call_mover;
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
  int pin_base_disp; /* negative disp from rbp for pin[0] */
  int var_base_disp; /* negative disp from rbp for var_slot[0] */
  int fma_lit_disp; /* private third-operand home for an unallocated literal */
  int spill_base_disp; /* negative disp from rbp for spill[0] */
  int call_tmp_disp; /* negative disp from rbp for indirect-call fallback when all volatile regs are pinned/busy */
  int va_base_disp; /* register-save area, zero when inactive */
  unsigned va_gp, va_sse, va_stack; /* consumed named register/stack slots */
  int extra_base_disp; /* negative disp from rbp for extra_frame */
  int frame_base_disp; /* negative disp from rbp for HolyC frame_base */
  unsigned out_align; /* strongest required alignment of the outgoing RSP */
  int out_arg_bytes; /* outgoing stack arg + Win64 shadow space at [rsp] */
  int frame_sub; /* total sub rsp, frame_sub after callee-saved pushes */
  unsigned graph_splits; /* opt-in call-boundary spill/reload segments */
  int dynamic_stack; /* RSP can differ from its static-frame position on return. */
  int leaf_noframe; /* 1 if no prologue/epilogue frame needed */
  /* Incoming parameter locations */
  int *arg_is_reg;
  int *arg_loc; /* phys reg (GPR or XMM) if is_reg, else signed disp from rbp */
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
  if (L->call_mover && L->call_mover != L->call_mover_inline) free(L->call_mover);
  L->call_mover = NULL;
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

#include "x64_layout/frame_homes.inc"

enum {
  X64_SCALED_ADDRESS = -6, X64_INDEX_ADDRESS = -7, X64_DISP_ADDRESS = -8,
  X64_STRUCT_ADDRESS = -11,
  /* Spilled value replaced by recomputation at each use. All other
          negative markers name a fused operand form in the emitter. */
  X64_REMAT = -12,
  /* Former indexed-dispatch marker -13 stays reserved. */
  /* Terminal AIR_RET integer value computed directly into L->tmp0 (RAX). */
  X64_RET_RAX = X64_REMAT - 2,
  /* Callee-saved GPR home for cross-call scalar f64/f32: -32..-47 encodes GPR 0..15. */
  X64_SPILL_FP_GPR_BASE = -32
};
static inline int x64_spill_is_fp_gpr(int sp) {
  return sp <= X64_SPILL_FP_GPR_BASE && sp > X64_SPILL_FP_GPR_BASE - 16;
}
static inline unsigned x64_spill_fp_gpr(int sp) {
  return (unsigned)(X64_SPILL_FP_GPR_BASE - sp);
}

#include "x64_layout/address_plan.inc"

#include "x64_layout/allocation_inputs.inc"

#include "x64_layout/allocate.inc"

#include "x64_layout/value_transport.inc"

#include "x64_layout/frame_emit.inc"

#include "x64_layout/scalar_control.inc"

#include "x64_layout/block_select.inc"

#include "x64_layout/memory_operands.inc"

#include "x64_layout/emit_plan.inc"

#include "x64_layout/emit.inc"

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
