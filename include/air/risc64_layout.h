/* Fixed-width native ABI, allocation, and instruction selection for Air IR.
 * RV64 atomic lowering uses the AMO and masked LR/SC approach from
 * vendor/mir/mir-gen-riscv64.c (aiwn_out_atomic_rmw), at Aiwnios
 * 1ae442151fabef32d3ca43604ecb6470d6da9e23. See emitters/LICENSE.mir. */
#pragma once
#include "block_cfg.h"
#include "block_loop_info.h"
#include "cfg_wide_liveness.h"
#include "packed_relation.h"
#include "coproc.h"
#include "atomic_rmw.h"
#include "emitters/risc64.h"
#  include <air/rules/rewrite_target.h>

/* Cost and availability hooks stay in the backends. The generated target
 * rules decide the semantic form; these helpers decide whether the actual
 * operand shape can use it. */
static inline int risc_shift_immediate(AirRiscCode *s, uint64_t imm) {
  return s->rv ? air_rv64_target_rv64_shift_imm(imm)
               : air_a64_target_a64_shift_imm(imm);
}
static inline int risc_a64_add_sub_immediate(uint64_t imm) {
  return arm_imm12_ok(imm) && air_a64_target_a64_add_sub_imm(imm);
}
static inline int risc_a64_logic_immediate(uint64_t imm) {
  return air_a64_target_a64_logic_imm(imm);
}
static inline int risc_a64_cmp_imm(uint64_t imm) {
  return arm_imm12_ok(imm) && air_a64_target_a64_cmp_imm(imm);
}
static inline int risc_a64_test_bit(uint64_t mask) {
  return air_a64_target_a64_test_bit(mask);
}
static inline int risc_rv64_shift_immediate(uint64_t imm) {
  return air_rv64_target_rv64_shift_imm(imm);
}
static inline int risc_rv64_andi_mask(uint64_t imm) {
  return air_rv64_target_rv64_andi_mask(imm);
}
static inline int risc_rv64_addi_offset(uint64_t imm) {
  return air_rv64_target_rv64_addi_offset(imm);
}
static inline int risc_rv64_mul_short(uint64_t imm) {
  return air_rv64_target_rv64_mul_short(imm);
}

#ifndef AIR_RV64_SSA_REGS
#  define AIR_RV64_SSA_REGS 4
#endif
#if AIR_RV64_SSA_REGS != 2 && AIR_RV64_SSA_REGS != 4
#  error "RV64 SSA register pool must be 2 or 4"
#endif

typedef struct {
  unsigned site;
  int data_idx;
  int64_t extra;
} AirRiscBlobRef;

typedef struct {
  unsigned site, target;
} AirRiscLabelRef;

typedef struct {
  unsigned *value, *end, *block;
  unsigned vcap, bcap;
  AirRiscBlobRef *blob_refs;
  unsigned nblob_refs, blob_cap;
  AirRiscLabelRef *labels;
  unsigned nlabels, label_cap;
} AirOffsets;

typedef struct {
  unsigned reg;
  int stack;
  int fp;
} RiscArg;

typedef struct {
  unsigned gi, fi;
  int stack;
} RiscArgs;

typedef struct {
  int64_t offset;
  unsigned reg;
  int fp;
} RiscFrameReg;

/* Per-compilation RISC ABI view. With no client profile it reproduces the
 * native AAPCS64 (AArch64) or LP64D (RV64) descriptor exactly; an
 * AirAbiProfile replaces argument/result placement and the saved sets.
 * Fixed architectural roles (SP/FP/link, scratch, TLS/platform registers)
 * are validated separately and cannot be claimed by a profile. */
typedef struct {
  unsigned char explicit_profile;
  unsigned n_int_args;
  unsigned int_args[8];
  unsigned n_fp_args;
  unsigned fp_args[8];
  unsigned int_ret, fp_ret;
  uint64_t saved_gpr_mask;
  uint64_t saved_fp_mask;
} RiscAbiView;

static void risc_abi_view_native(RiscAbiView *v, int rv) {
  memset(v, 0, sizeof *v);
  for (unsigned i = 0; i < 8; i++) {
    v->int_args[v->n_int_args++] = (rv ? 10u : 0u) + i;
    v->fp_args[v->n_fp_args++] = (rv ? 10u : 0u) + i;
  }
  v->int_ret = rv ? 10u : 0u;
  v->fp_ret = rv ? 10u : 0u;
  if (rv) {
    /* s1 (x9) and s2..s11 (x18..x27); fs0/fs1 (f8/f9) and fs2..fs11. */
    v->saved_gpr_mask = (UINT64_C(1) << 9) | (UINT64_C(0x3ff) << 18);
    v->saved_fp_mask = (UINT64_C(3) << 8) | (UINT64_C(0x3ff) << 18);
  } else {
    /* x19..x28; v8..v15. */
    v->saved_gpr_mask = UINT64_C(0x3ff) << 19;
    v->saved_fp_mask = UINT64_C(0xff) << 8;
  }
}

static int risc_abi_view_from_profile(const AirAbiProfile *p, int rv,
                                      RiscAbiView *v) {
  if (!p) return 0;
  if (p->arch != (rv ? AIR_ARCH_RV64 : AIR_ARCH_AARCH64)) return 0;
  if (!air_abi_profile_shape_valid(p)) return 0;
  if (p->n_int_arg_regs > 8 || p->n_fp_arg_regs > 8 ||
      p->n_int_ret_regs < 1 || p->n_fp_ret_regs < 1) return 0;
  for (unsigned i = 0; i < p->n_int_arg_regs; i++)
    if (p->int_arg_regs[i] >= 64) return 0;
  for (unsigned i = 0; i < p->n_fp_arg_regs; i++)
    if (p->fp_arg_regs[i] >= 64) return 0;
  if (p->int_ret_regs[0] >= 64 || p->fp_ret_regs[0] >= 64) return 0;
  memset(v, 0, sizeof *v);
  v->explicit_profile = 1;
  v->n_int_args = p->n_int_arg_regs;
  for (unsigned i = 0; i < p->n_int_arg_regs; i++) v->int_args[i] = p->int_arg_regs[i];
  v->n_fp_args = p->n_fp_arg_regs;
  for (unsigned i = 0; i < p->n_fp_arg_regs; i++) v->fp_args[i] = p->fp_arg_regs[i];
  v->int_ret = p->int_ret_regs[0];
  v->fp_ret = p->fp_ret_regs[0];
  v->saved_gpr_mask = p->callee_saved_gpr_mask;
  v->saved_fp_mask = p->callee_saved_fp_mask;
  return 1;
}

static int risc_abi_view_same(const RiscAbiView *a, const RiscAbiView *b) {
  if (a->n_int_args != b->n_int_args || a->n_fp_args != b->n_fp_args ||
      a->int_ret != b->int_ret || a->fp_ret != b->fp_ret ||
      a->saved_gpr_mask != b->saved_gpr_mask ||
      a->saved_fp_mask != b->saved_fp_mask)
    return 0;
  for (unsigned i = 0; i < a->n_int_args; i++)
    if (a->int_args[i] != b->int_args[i]) return 0;
  for (unsigned i = 0; i < a->n_fp_args; i++)
    if (a->fp_args[i] != b->fp_args[i]) return 0;
  return 1;
}

static void risc_abi_view_init(const AirFunction *f, int rv, RiscAbiView *v) {
  int mapped = 0;
  if (f && f->abi_profile && risc_abi_view_from_profile(f->abi_profile, rv, v)) {
    mapped = 1;
  } else if (f) {
    AirAbiProfile resolved;
    if (air_abi_resolve_function(f, &resolved) &&
        risc_abi_view_from_profile(&resolved, rv, v))
      mapped = 1;
  }
  if (!mapped && air_abi_profile_depth() &&
      risc_abi_view_from_profile(air_abi_current_profile(), rv, v))
    mapped = 1;
  if (!mapped) { risc_abi_view_native(v, rv); return; }
  RiscAbiView native;
  risc_abi_view_native(&native, rv);
  if (risc_abi_view_same(v, &native)) *v = native;
}

typedef struct {
  AirRiscCode *s;
  const AirFunction *f;
  AirAllocation *a;
  AirOffsets *off;
  RiscAbiView abi;
  unsigned sp, fp, link, t0, t1, t2, t3, tmp, int_ret, fp_ret;
  unsigned spill, vars, pins, args, frame, saved, pin_addrs, pin_calls, va, size;
  unsigned nframe_regs, rv_ssa_saved_mask;
  int cross; /* Private, edge-lowered AArch64 SSA trial. */
  unsigned nhomed_args;
  uint32_t arg_live_mask;
  uint32_t var_gpr_mask, var_fpr_mask;
  uint32_t var_cs_gpr_mask, var_cs_fpr_mask;
  uint8_t var_cs_gprs[12];
  uint8_t var_cs_fprs[12];
  unsigned nvar_cs_gprs, nvar_cs_fprs;
  uint8_t arg_live_reg[32];
  uint8_t arg_live_fp[32];
  uint8_t arg_home_slot[32];
  RiscFrameReg frame_regs[8];
  uint8_t *block_depth;
  uint8_t block_depth_stack[256];
} RiscLayout;

static inline uint32_t risc_loop_weight(uint8_t depth) {
  return depth ? (depth >= 6u ? 262144u : (UINT32_C(1) << (depth * 3u))) : 1u;
}

static uint8_t *risc_compute_loop_depths(const AirFunction *f, uint8_t *stack_buf,
                                         size_t stack_cap) {
  if (!f || !f->nb) return NULL;
  if (f->nb == 1u) {
    stack_buf[0] = air_block_has_backedge(&f->block[0], 0) ? 1u : 0u;
    return stack_buf;
  }
  uint8_t *depths = air_loop_depths_for_fn(f, 6u);
  if (depths) return depths;
  /* Fallback only when AIR_JMPI prevents direct AirFlow construction. */
  depths = f->nb <= stack_cap ? stack_buf : (uint8_t *)calloc(f->nb, 1);
  if (!depths) return NULL;
  if (depths == stack_buf) memset(stack_buf, 0, f->nb);
  for (unsigned k = 0; k < f->nb; k++) {
    const AirBlock *b = &f->block[k];
    if ((b->exit == AIR_JMP || b->exit == AIR_JNZ) && b->target <= k) {
      for (unsigned j = b->target; j <= k; j++) depths[j] = 1u;
    }
    if (b->exit == AIR_JNZ) {
      unsigned ft = air_jnz_false(b, k);
      if (ft <= k && ft != b->target) {
        for (unsigned j = ft; j <= k; j++) depths[j] = 1u;
      }
    }
  }
  return depths;
}

static inline void risc_free_loop_depths(RiscLayout *l) {
  if (l->block_depth && l->block_depth != l->block_depth_stack)
    free(l->block_depth);
  l->block_depth = NULL;
}

static unsigned risc_align16(unsigned bytes) { return (bytes + 15) & ~15u; }

static RiscArg risc_arg(const RiscAbiView *abi, int rv, RiscArgs *used, int fp) {
  if (fp && used->fi < abi->n_fp_args)
    return (RiscArg){abi->fp_args[used->fi++], -1, 1};
  if ((!fp || rv) && used->gi < abi->n_int_args)
    return (RiscArg){abi->int_args[used->gi++], -1, 0};
  RiscArg arg = {0, used->stack, 0};
  used->stack += 8;
  return arg;
}

static int risc_pinned(const AirFunction *f, unsigned reg) {
  for (int p = 0; p < f->npins; p++)
    if (f->pin_regs[p] == (int)reg) return 1;
  return 0;
}

static int risc_clobbers(AirOp op) {
  return op == AIR_CALL || op == AIR_RAW_ASM || op == AIR_BOUNDS_CHECK;
}

/* Both banks used here are callee-saved. Only RV64 enables promotion
 * in calling loops. Its ABI supports the same slot assignment across calls.
 * Uses AirLoopInfo natural-loop depths (scaling past 64 blocks) to gate and
 * rank candidate scalar frame slots when PGO counts are unavailable. */
static void risc_promote_frame(RiscLayout *l) {
  const AirFunction *f = l->f;
  if ((!l->s->rv && f->ncalls) || f->nasms || f->npins || f->bc_fail_fn) return;
  int loop = 0;
  uint32_t max_count = 0;
  for (unsigned k = 0; k < f->nb; k++) {
    if (l->block_depth && l->block_depth[k]) loop = 1;
    if (f->block_counts && f->block_counts[k] > max_count)
      max_count = f->block_counts[k];
  }
  if (!loop && !(f->block_counts && max_count >= 4)) return;
  AirScalarFrameSlot slots[sizeof l->frame_regs / sizeof *l->frame_regs];
  unsigned count = air_collect_scalar_frame_slots(
      f, l->a, slots, sizeof slots / sizeof *slots, 0);
  if (!count) return;
  uint32_t weights[sizeof l->frame_regs / sizeof *l->frame_regs] = {0};
  for (unsigned k = 0; k < f->nb; k++) {
    uint32_t bw = f->block_counts
        ? f->block_counts[k]
        : risc_loop_weight(l->block_depth ? l->block_depth[k] : 0);
    if (!bw) continue;
    const AirBlock *b = &f->block[k];
    for (unsigned i = b->start; i < b->end; i++) {
      if (!l->a->last[i]) continue;
      const AirValue *v = &f->v[i];
      if ((v->op != AIR_LOAD && v->op != AIR_STORE) || f->v[v->a].op != AIR_FRAME_ADDR)
        continue;
      int64_t off = (int64_t)f->v[v->a].imm;
      for (unsigned j = 0; j < count; j++)
        if (slots[j].offset == off) weights[j] = air_pgo_add_sat(weights[j], bw);
    }
  }
  /* Rank candidate frame slots by PGO/loop-depth weight descending. */
  for (unsigned i = 0; i < count; i++) {
    for (unsigned j = i + 1; j < count; j++) {
      if (weights[j] > weights[i]) {
        uint32_t tw = weights[i]; weights[i] = weights[j]; weights[j] = tw;
        AirScalarFrameSlot ts = slots[i]; slots[i] = slots[j]; slots[j] = ts;
      }
    }
  }
  if (f->block_counts) {
    while (count && !weights[count - 1]) count--;
    if (!count) return;
  }
  for (unsigned i = 0; i < count; i++) {
    l->frame_regs[i] = (RiscFrameReg){
      .offset = slots[i].offset,
      .reg = (l->s->rv ? 18 : slots[i].fp ? 8 : 19) + i,
      .fp = slots[i].fp,
    };
  }
  l->nframe_regs = count;
}

/* Decide which incoming register arguments can remain live in their ABI
 * registers without prologue stack homes. Falls back for varargs, inline asm,
 * bounds-check slow paths, stack/mixed-class args, pinned regs, or any
 * AIR_ARG reachable after a call/clobbering op. */
static void risc_plan_args(RiscLayout *l) {
  const AirFunction *f = l->f;
  const AirAllocation *a = l->a;
  l->arg_live_mask = 0;
  l->nhomed_args = f->argc;
  if (!f->argc || f->argc > 32 || f->is_vararg || f->nasms || f->bc_fail_fn)
    return;

  int block0_reentered = air_cfg_entry_reentered(f, a);

  int has_clobber = f->ncalls != 0;
  if (l->s->rv) {
    for (unsigned i = 0; i < f->nv; i++) {
      if (a->last[i] && (f->v[i].op == AIR_ATOMIC_RMW || f->v[i].op == AIR_ATOMIC_CAS) &&
          (f->v[i].aux & 15) < 4)
        has_clobber = 1;
    }
  }

  if (has_clobber) {
    if (block0_reentered) return;
    /* All live AIR_ARGs must execute in block 0 before the first clobber. */
    const AirBlock *b0 = &f->block[0];
    unsigned first_clobber = b0->end;
    for (unsigned i = b0->start; i < b0->end; i++) {
      if (!a->last[i]) continue;
      AirOp op = f->v[i].op;
      if (risc_clobbers(op) ||
          (l->s->rv && (op == AIR_ATOMIC_RMW || op == AIR_ATOMIC_CAS) &&
           (f->v[i].aux & 15) < 4)) {
        first_clobber = i;
        break;
      }
    }
    for (unsigned i = 0; i < f->nv; i++) {
      if (a->last[i] && f->v[i].op == AIR_ARG && i >= first_clobber)
        return;
    }
  }

  RiscArgs used = {0};
  unsigned homed = 0;
  for (unsigned i = 0; i < f->argc; i++) {
    RiscArg arg = risc_arg(&l->abi, l->s->rv, &used, f->param_f64[i]);
    int want_fp = f->param_f64[i] != 0;
    if (arg.stack < 0 && arg.fp == want_fp &&
        (arg.fp || !risc_pinned(f, arg.reg))) {
      l->arg_live_mask |= 1u << i;
      l->arg_live_reg[i] = (uint8_t)arg.reg;
      l->arg_live_fp[i] = (uint8_t)arg.fp;
    } else {
      l->arg_home_slot[i] = (uint8_t)homed++;
    }
  }
  l->nhomed_args = homed;
}

enum {
  AIR_MSUB_FUSED = -3, AIR_CMP_JNZ_FUSED = -4,
  AIR_ARM_INDEX_LHS = -10, AIR_ARM_INDEX_RHS = -11, AIR_ARM_INDEX_PART = -12,
  AIR_RISC_DISP_ADDR = -13, AIR_ARM_LD1R_FUSED = -14, AIR_RV_ZBA_FUSED = -15,
  AIR_OP32_EXT_FUSED = -16, AIR_MADD_FUSED = -17, AIR_RISC_ROR_PART = -18,
  AIR_RISC_BNOT_PART = -19, AIR_RV_ZBA_UW_PART = -20, AIR_RV_SLLI_UW_PART = -21
};

static inline int risc_is_int32(AirType t) { return air_int_width(t) == 32; }

static AirCc risc_invert_cc(AirCc cc) {
  static const AirCc inv[] = {
    [AIR_CC_EQ] = AIR_CC_NE,   [AIR_CC_NE] = AIR_CC_EQ,
    [AIR_CC_SLT] = AIR_CC_SGE, [AIR_CC_SLE] = AIR_CC_SGT,
    [AIR_CC_SGT] = AIR_CC_SLE, [AIR_CC_SGE] = AIR_CC_SLT,
    [AIR_CC_ULT] = AIR_CC_UGE, [AIR_CC_ULE] = AIR_CC_UGT,
    [AIR_CC_UGT] = AIR_CC_ULE, [AIR_CC_UGE] = AIR_CC_ULT,
  };
  return inv[cc];
}

static AirCc risc_swap_cc(AirCc cc) {
  static const AirCc swapped[] = {
    [AIR_CC_EQ] = AIR_CC_EQ,   [AIR_CC_NE] = AIR_CC_NE,
    [AIR_CC_SLT] = AIR_CC_SGT, [AIR_CC_SLE] = AIR_CC_SGE,
    [AIR_CC_SGT] = AIR_CC_SLT, [AIR_CC_SGE] = AIR_CC_SLE,
    [AIR_CC_ULT] = AIR_CC_UGT, [AIR_CC_ULE] = AIR_CC_UGE,
    [AIR_CC_UGT] = AIR_CC_ULT, [AIR_CC_UGE] = AIR_CC_ULE,
  };
  return swapped[cc];
}

/* A value must feed just this user, not an earlier use or a hidden call
 * argument. Keep the lookback bounded, including through dead nodes: another
 * selector can already have sunk their operands. AIR operands are block-local. */
static int arm_index_single_use(const AirFunction *f, const AirAllocation *a,
                                unsigned producer, unsigned user) {
  if (user - producer > 12 || a->last[producer] != user + 1) return 0;
  for (unsigned j = producer + 1; j < user; j++) {
    const AirValue *v = &f->v[j];
    if (risc_clobbers(v->op)) return 0;
    int n = air_mode_arity(v->op, v->aux);
    if ((n >= 1 && v->a == producer) || (n >= 2 && v->b == producer) ||
        (n == 3 && v->c == producer)) return 0;
  }
  return 1;
}

/* Fold a full-width address sum into a register-offset memory instruction
 * for integer, scalar FP (f32/f64), and 128-bit NEON (v128) accesses.
 * Only absorb shifts at the access's natural scale, and only use a W index
 * when AIR explicitly extends from 32 bits. Otherwise preserve the exact X
 * value. Leave constant addresses for immediate-offset selection. */
static __attribute__((noinline)) void arm_plan_index(const AirFunction *f, AirAllocation *a,
                                                      unsigned id) {
  const AirValue *mem = &f->v[id], *add = &f->v[mem->a];
  int is_vec = (mem->op == AIR_V128_LOAD || mem->op == AIR_V128_STORE);
  unsigned width = is_vec ? 16u : ((unsigned)mem->aux & 15u);
  if (is_vec) {
    if (air_val_vec_bytes(mem) != 16u || (mem->op == AIR_V128_LOAD && mem->aux != 0))
      return;
  } else {
    AirType val_t = f->v[mem->op == AIR_LOAD ? id : mem->b].type;
    int is_fp = (mem->aux & 32) != 0;
    if (air_mem_is_volatile(mem) || (mem->aux & ~63) ||
        (width != 1 && width != 2 && width != 4 && width != 8))
      return;
    if (is_fp) {
      if (!((val_t == AIR_F64 && width == 8) || (val_t == AIR_F32 && width == 4)))
        return;
    } else if (!air_int_width(val_t)) {
      return;
    }
  }
  if (air_int_width(add->type) != 64 || a->spill[mem->a] != -1 ||
      a->spill[add->a] < -1 || a->spill[add->b] < -1 ||
      ((mem->op == AIR_STORE || mem->op == AIR_V128_STORE) && mem->a == mem->b) ||
      !arm_index_single_use(f, a, mem->a, id)) return;
  if (air_int_width(f->v[add->a].type) != 64 || air_int_width(f->v[add->b].type) != 64 ||
      f->v[add->a].op == AIR_IMM || f->v[add->b].op == AIR_IMM) return;
  unsigned logw = width == 16 ? 4 : width == 8 ? 3 : width == 4 ? 2 : width == 2 ? 1 : 0;
  for (unsigned side = 0; side < 2; side++) {
    unsigned base = side ? add->b : add->a, ix = side ? add->a : add->b;
    unsigned src = ix, consumer = mem->a;
    const AirValue *v = &f->v[src];
    int scale = base != ix && v->op == AIR_SHL && logw &&
                a->spill[v->a] >= -1 &&
                f->v[v->b].op == AIR_IMM && f->v[v->b].imm == logw &&
                air_int_width(f->v[v->a].type) == 64 &&
                arm_index_single_use(f, a, ix, consumer);
    if (scale) { consumer = ix; src = v->a; v = &f->v[src]; }
    int ext = base != ix && (v->op == AIR_SEXT || v->op == AIR_ZEXT) &&
              a->spill[v->a] >= -1 &&
              v->aux == 4 && air_int_width(f->v[v->a].type) &&
              arm_index_single_use(f, a, src, consumer);
    if (!side && !ext && !scale) continue; /* try the commuted form */
    if (ext) {
      a->last[src] = 0; a->spill[src] = AIR_ARM_INDEX_PART;
      src = v->a;
    }
    if (scale) { a->last[ix] = 0; a->spill[ix] = AIR_ARM_INDEX_PART; }
    a->last[mem->a] = 0;
    a->spill[mem->a] = side ? AIR_ARM_INDEX_LHS : AIR_ARM_INDEX_RHS;
    air_mark_use(a, base, id + 1);
    air_mark_use(a, src, id + 1);
    return;
  }
}

/* Plan AArch64 register-offset addressing and single-use MUL/SUB (MSUB)
 * before allocation, extending operand lifetimes to the actual consumer. */
static void risc_plan_disp_addrs(const AirFunction *f, AirAllocation *a, int rv) {
  for (unsigned k = 0; k < f->nb; k++) {
    const AirBlock *b = &f->block[k];
    for (unsigned i = b->start; i < b->end; i++) {
      if (!a->last[i]) continue;
      const AirValue *mem = &f->v[i];
      int is_vec = !rv && (mem->op == AIR_V128_LOAD || mem->op == AIR_V128_STORE) &&
                   air_val_vec_bytes(mem) == 16u &&
                   (mem->op != AIR_V128_LOAD || mem->aux == 0);
      if (mem->op != AIR_LOAD && mem->op != AIR_STORE && !is_vec) continue;
      unsigned width = is_vec ? 16u : ((unsigned)mem->aux & 15u);
      /* Keep volatile accessed through its explicit scalar address for now.
       * The register-offset planner also excludes the marker. */
      if (!is_vec && ((mem->aux & ~63) || (width != 1 && width != 2 && width != 4 && width != 8)))
        continue;
      if ((mem->op == AIR_STORE || mem->op == AIR_V128_STORE) && mem->a == mem->b) continue;
      unsigned add_id = mem->a;
      if (add_id < b->start || add_id >= i) continue;
      const AirValue *add = &f->v[add_id];
      if (add->op != AIR_ADD || air_int_width(add->type) != 64 || a->spill[add_id] != -1) continue;
      if (!arm_index_single_use(f, a, add_id, i)) continue;
      int rhs_imm = f->v[add->b].op == AIR_IMM && f->v[add->a].op != AIR_IMM;
      int lhs_imm = !rhs_imm && f->v[add->a].op == AIR_IMM && f->v[add->b].op != AIR_IMM;
      if (!rhs_imm && !lhs_imm) continue;
      unsigned base = rhs_imm ? add->a : add->b;
      unsigned imm_id = rhs_imm ? add->b : add->a;
      if (a->spill[base] < -1 || air_int_width(f->v[base].type) != 64 || f->v[base].op == AIR_FRAME_ADDR)
        continue;
      int64_t off = (int64_t)f->v[imm_id].imm;
      int ok = is_vec ? (off >= 0 && (off & 15) == 0 && (off >> 4) < 4096)
             : rv     ? (off >= -2048 && off <= 2047)
                      : ((off >= 0 && off % (int64_t)width == 0 && off / (int64_t)width < 4096) ||
                         (off >= -256 && off < 256));
      if (!ok) continue;
      a->last[add_id] = 0;
      a->spill[add_id] = AIR_RISC_DISP_ADDR;
      air_mark_use(a, base, i + 1);
    }
  }
}

static void risc_plan_arm_values(const AirFunction *f, AirAllocation *a) {
  for (unsigned k = 0; k < f->nb; k++) {
    const AirBlock *b = &f->block[k];
    for (unsigned i = b->start; i < b->end; i++) {
      if (!a->last[i]) continue;
      const AirValue *v = &f->v[i];
      if (v->op == AIR_LOAD || v->op == AIR_STORE ||
          v->op == AIR_V128_LOAD || v->op == AIR_V128_STORE) {
        if (f->v[v->a].op == AIR_ADD) arm_plan_index(f, a, i);
        continue;
      }
      /* Fuse single-use F64 AIR_LOAD -> AIR_V128_SPLAT_RR into AArch64
       * `ld1r {vd.2d}, [ptr]` when no intervening store/clobber can alias. */
      if (v->op == AIR_V128_SPLAT_RR && air_val_vec_bytes(v) == 16u &&
          (unsigned)v->imm == 8u) {
        unsigned lid = v->a;
        if (lid >= b->start && lid < i && a->last[lid] == i + 1 &&
            a->spill[lid] == -1) {
          const AirValue *ld = &f->v[lid];
          if (ld->op == AIR_LOAD && ld->type == AIR_F64 &&
              (ld->aux & 15) == 8 && (ld->aux & 32) && !air_mem_is_volatile(ld) &&
              f->v[ld->a].op != AIR_FRAME_ADDR && a->spill[ld->a] >= -1) {
            int ok = 1;
            for (unsigned j = lid + 1; j < i; j++) {
              if (!a->last[j]) continue;
              const AirValue *u = &f->v[j];
              if (risc_clobbers(u->op) || u->op == AIR_STORE ||
                  u->op == AIR_V128_STORE || air_memory_writes(u->op, u->aux) || u->op == AIR_ATOMIC_RMW ||
                  u->op == AIR_ATOMIC_CAS) {
                ok = 0; break;
              }
              int n = air_mode_arity(u->op, u->aux);
              if ((n >= 1 && u->a == lid) || (n >= 2 && u->b == lid) ||
                  (n == 3 && u->c == lid)) {
                ok = 0; break;
              }
            }
            if (ok) {
              a->last[lid] = 0;
              a->spill[lid] = AIR_ARM_LD1R_FUSED;
              air_mark_use(a, ld->a, i + 1);
            }
          }
        }
        continue;
      }
      if ((v->op != AIR_SUB && v->op != AIR_ADD) || v->a == v->b ||
          !air_int_width(v->type) || a->spill[i] != -1)
        continue;
      int is_add = (v->op == AIR_ADD);
      for (int side = 0; side < (is_add ? 2 : 1); side++) {
        unsigned mid = side ? v->a : v->b;
        if (mid < b->start || mid >= i || a->last[mid] != i + 1 || a->spill[mid] != -1)
          continue;
        const AirValue *m = &f->v[mid];
        if (m->op != AIR_MUL || air_int_width(m->type) != air_int_width(v->type)) continue;
        if (a->spill[m->a] < -1 || a->spill[m->b] < -1) continue;
        int ok = 1;
        for (unsigned j = mid + 1; j < i; j++) {
          if (!a->last[j]) continue;
          const AirValue *u = &f->v[j];
          if (risc_clobbers(u->op)) { ok = 0; break; }
          int n = air_mode_arity(u->op, u->aux);
          if ((n >= 1 && u->a == mid) || (n >= 2 && u->b == mid) ||
              (n == 3 && u->c == mid)) {
            ok = 0;
            break;
          }
        }
        if (!ok) continue;
        a->last[mid] = 0;
        a->spill[mid] = is_add ? AIR_MADD_FUSED : AIR_MSUB_FUSED;
        air_mark_use(a, m->a, i + 1);
        air_mark_use(a, m->b, i + 1);
        break;
      }
    }
  }
}

/* RV64 Zba: fuse single-use (x << {1,2,3}) + y into sh1add/sh2add/sh3add,
 * (zext.w(x) << {1,2,3}) + y into sh1add.uw/sh2add.uw/sh3add.uw, and
 * zext.w(x) << imm into slli.uw. */
static void risc_plan_rv_zba(const AirFunction *f, AirAllocation *a) {
  for (unsigned k = 0; k < f->nb; k++) {
    const AirBlock *b = &f->block[k];
    /* Walk backwards so ADD+SHL+ZEXT(4) -> sh{1,2,3}add.uw wins over standalone
     * SHL+ZEXT(4) -> slli.uw before SHL sees the ZEXT(4) child. */
    for (unsigned i = b->end; i-- > b->start;) {
      if (!a->last[i]) continue;
      const AirValue *v = &f->v[i];
      if (v->op == AIR_ADD && air_int_width(v->type) == 64 && v->a != v->b &&
          a->spill[i] == -1 && a->spill[v->a] >= -1 && a->spill[v->b] >= -1) {
        for (int side = 0; side < 2; side++) {
          unsigned sid = side ? v->b : v->a;
          if (sid < b->start || sid >= i || a->last[sid] != i + 1 || a->spill[sid] != -1)
            continue;
          const AirValue *sh = &f->v[sid];
          if (sh->op != AIR_SHL || air_int_width(sh->type) != 64) continue;
          const AirValue *amt = &f->v[sh->b];
          if (amt->op != AIR_IMM || amt->imm < 1 || amt->imm > 3) continue;
          int ok = 1;
          for (unsigned j = sid + 1; j < i; j++) {
            if (!a->last[j]) continue;
            const AirValue *u = &f->v[j];
            if (risc_clobbers(u->op)) { ok = 0; break; }
            int n = air_mode_arity(u->op, u->aux);
            if ((n >= 1 && u->a == sid) || (n >= 2 && u->b == sid) ||
                (n == 3 && u->c == sid)) { ok = 0; break; }
          }
          if (!ok) continue;
          unsigned src = sh->a;
          /* Also fold a single-use ZEXT(4) feeding the shift into sh{1,2,3}add.uw. */
          if (src >= b->start && src < sid && a->last[src] == sid + 1 && a->spill[src] == -1 &&
              f->v[src].op == AIR_ZEXT && f->v[src].aux == 4 &&
              a->spill[f->v[src].a] >= -1 && arm_index_single_use(f, a, src, sid)) {
            a->last[src] = 0;
            a->spill[src] = AIR_RV_ZBA_UW_PART;
            src = f->v[src].a;
          }
          a->last[sid] = 0;
          a->spill[sid] = AIR_RV_ZBA_FUSED;
          air_mark_use(a, src, i + 1);
          break;
        }
        continue;
      }
      if (v->op == AIR_SHL && air_int_width(v->type) == 64 &&
          f->v[v->b].op == AIR_IMM && f->v[v->b].imm < 64 && a->spill[i] == -1) {
        unsigned zid = v->a;
        if (zid >= b->start && zid < i && a->last[zid] == i + 1 && a->spill[zid] == -1 &&
            f->v[zid].op == AIR_ZEXT && f->v[zid].aux == 4 &&
            a->spill[f->v[zid].a] >= -1 && arm_index_single_use(f, a, zid, i)) {
          a->last[zid] = 0;
          a->spill[zid] = AIR_RV_SLLI_UW_PART;
          air_mark_use(a, f->v[zid].a, i + 1);
        }
      }
    }
  }
}

/* Fold (x >> c1) | (x << c2) with c1 + c2 == width (32 or 64) into AArch64
 * EXTR (ROR) or RV64 Zbb RORI/RORIW. */
static void risc_plan_rotate(const AirFunction *f, AirAllocation *a, int rv) {
  if (rv && !(f->target_features & AIR_FEATURE_RV_ZBB)) return;
  for (unsigned k = 0; k < f->nb; k++) {
    const AirBlock *b = &f->block[k];
    for (unsigned i = b->start; i < b->end; i++) {
      if (!a->last[i]) continue;
      const AirValue *v = &f->v[i];
      unsigned w = air_int_width(v->type);
      if (v->op != AIR_OR || (w != 32 && w != 64) || v->a == v->b || a->spill[i] != -1)
        continue;
      unsigned va = v->a, vb = v->b;
      if (va < b->start || vb < b->start || va >= i || vb >= i) continue;
      if (a->last[va] != i + 1 || a->last[vb] != i + 1 ||
          a->spill[va] != -1 || a->spill[vb] != -1) continue;
      const AirValue *sa = &f->v[va], *sb = &f->v[vb];
      if (!((sa->op == AIR_SHR && sb->op == AIR_SHL) ||
            (sa->op == AIR_SHL && sb->op == AIR_SHR))) continue;
      if (sa->a != sb->a || a->spill[sa->a] < -1 ||
          air_int_width(sa->type) != w || air_int_width(sb->type) != w)
        continue;
      if (f->v[sa->b].op != AIR_IMM || f->v[sb->b].op != AIR_IMM) continue;
      uint64_t c1 = f->v[sa->b].imm, c2 = f->v[sb->b].imm;
      if (!c1 || !c2 || c1 >= w || c2 >= w || c1 + c2 != w) continue;
      if (!arm_index_single_use(f, a, va, i) || !arm_index_single_use(f, a, vb, i))
        continue;
      a->last[va] = 0; a->spill[va] = AIR_RISC_ROR_PART;
      a->last[vb] = 0; a->spill[vb] = AIR_RISC_ROR_PART;
      air_mark_use(a, sa->a, i + 1);
    }
  }
}

/* Fold AND/OR/XOR with single-use BNOT into AArch64 BIC/ORN/EON or RV64 Zbb
 * ANDN/ORN/XNOR. */
static void risc_plan_bitnot_ops(const AirFunction *f, AirAllocation *a, int rv) {
  if (rv && !(f->target_features & AIR_FEATURE_RV_ZBB)) return;
  for (unsigned k = 0; k < f->nb; k++) {
    const AirBlock *b = &f->block[k];
    for (unsigned i = b->start; i < b->end; i++) {
      if (!a->last[i]) continue;
      const AirValue *v = &f->v[i];
      unsigned w = air_int_width(v->type);
      if ((v->op != AIR_AND && v->op != AIR_OR && v->op != AIR_XOR) ||
          (w != 32 && w != 64) || v->a == v->b || a->spill[i] != -1)
        continue;
      for (int side = 0; side < 2; side++) {
        unsigned nid = side ? v->a : v->b;
        unsigned oid = side ? v->b : v->a;
        if (nid < b->start || nid >= i || a->last[nid] != i + 1 || a->spill[nid] != -1)
          continue;
        const AirValue *nv = &f->v[nid];
        if (nv->op != AIR_BNOT || air_int_width(nv->type) != w ||
            a->spill[nv->a] < -1 || f->v[oid].op == AIR_IMM)
          continue;
        if (!arm_index_single_use(f, a, nid, i)) continue;
        a->last[nid] = 0;
        a->spill[nid] = AIR_RISC_BNOT_PART;
        air_mark_use(a, nv->a, i + 1);
        break;
      }
    }
  }
}

/* Fuse single-use 64-bit ALU ops feeding ZEXT(4) on AArch64 or SEXT(4) on RV64
 * into true 32-bit w-register / *w instructions on current 64-bit IR. */
static int risc_ext32_op_fusable(const AirFunction *f, const AirValue *src, int rv) {
  if (air_int_width(src->type) != 64) return 0;
  switch (src->op) {
  case AIR_ADD: case AIR_SUB: case AIR_MUL: case AIR_NEG:
    return 1;
  case AIR_AND: case AIR_OR: case AIR_XOR: case AIR_BNOT:
    return !rv;
  case AIR_SHL:
    return f->v[src->b].op == AIR_IMM && f->v[src->b].imm < 32;
  default:
    return 0;
  }
}

static void risc_plan_ext32_ops(const AirFunction *f, AirAllocation *a, int rv) {
  AirOp want_ext = rv ? AIR_SEXT : AIR_ZEXT;
  for (unsigned k = 0; k < f->nb; k++) {
    const AirBlock *b = &f->block[k];
    for (unsigned i = b->start; i < b->end; i++) {
      if (!a->last[i]) continue;
      const AirValue *v = &f->v[i];
      if (v->op != want_ext || v->aux != 4 || air_int_width(v->type) != 64) continue;
      unsigned sid = v->a;
      if (sid < b->start || sid >= i || a->last[sid] != i + 1 || a->spill[sid] != -1)
        continue;
      const AirValue *src = &f->v[sid];
      if (!risc_ext32_op_fusable(f, src, rv)) continue;
      int arity = air_mode_arity(src->op, src->aux);
      if (a->spill[src->a] < -1 || (arity == 2 && a->spill[src->b] < -1)) continue;
      int ok = 1;
      for (unsigned j = sid + 1; j < i; j++) {
        if (!a->last[j]) continue;
        const AirValue *u = &f->v[j];
        if (risc_clobbers(u->op)) { ok = 0; break; }
        int n = air_mode_arity(u->op, u->aux);
        if ((n >= 1 && u->a == sid) || (n >= 2 && u->b == sid) ||
            (n == 3 && u->c == sid)) { ok = 0; break; }
      }
      if (!ok) continue;
      a->last[sid] = 0;
      a->spill[sid] = AIR_OP32_EXT_FUSED;
      air_mark_use(a, src->a, i + 1);
      if (arity == 2) air_mark_use(a, src->b, i + 1);
    }
  }
}

/* Fuse a single-use AIR_ICMP feeding AIR_JNZ into a direct compare-and-branch
 * on both AArch64 and RV64 when no clobbering op intervenes. */
static void risc_fuse_cmp_jnz(const AirFunction *f, AirAllocation *a) {
  for (unsigned k = 0; k < f->nb; k++) {
    const AirBlock *b = &f->block[k];
    if (b->exit != AIR_JNZ) continue;
    unsigned cid = b->result;
    if (cid < b->start || cid >= b->end || a->last[cid] != b->end + 1 ||
        a->spill[cid] != -1) continue;
    const AirValue *cv = &f->v[cid];
    if (cv->op != AIR_ICMP || a->spill[cv->a] < -1 || a->spill[cv->b] < -1)
      continue;
    int ok = 1;
    for (unsigned j = cid + 1; j < b->end; j++) {
      if (!a->last[j]) continue;
      const AirValue *u = &f->v[j];
      if (risc_clobbers(u->op)) { ok = 0; break; }
      int n = air_mode_arity(u->op, u->aux);
      if ((n >= 1 && u->a == cid) || (n >= 2 && u->b == cid) ||
          (n == 3 && u->c == cid)) {
        ok = 0;
        break;
      }
    }
    if (!ok) continue;
    a->last[cid] = 0;
    a->spill[cid] = AIR_CMP_JNZ_FUSED;
    air_mark_use(a, cv->a, b->end + 1);
    air_mark_use(a, cv->b, b->end + 1);
  }
}

static inline int risc_is_vec_type(int rv, AirType t) {
  return !rv && t == AIR_SVEC;
}

static inline int risc_is_fp_bank(int rv, AirType t) {
  return t == AIR_F64 || risc_is_vec_type(rv, t);
}

/* Check SSA assignments before releasing the edge-lowered graph. X and W
 * share a color. D and Q share a color, but no full Q survives a call. */
static int arm_cross_colors_ok(const RiscLayout *l, AirRelationView graph,
                               const uint64_t *crosses_call) {
  const AirFunction *f = l->f;
  int rv = l->s->rv;
  for (unsigned i = 0; i < f->nvars; ++i) {
    int reg = l->a->var_reg[i];
    if (reg < 0) continue;
    int fp = risc_is_fp_bank(rv, f->vars[i].type);
    uint32_t saved = fp ? l->var_cs_fpr_mask : l->var_cs_gpr_mask;
    if (reg >= 32 || (!rv && f->vars[i].type == AIR_SVEC && (saved & (1u << reg)))) return 0;
    if ((crosses_call[i >> 6] & (UINT64_C(1) << (i & 63))) && !(saved & (1u << reg)))
      return 0;
    for (unsigned j = 0; j < i; ++j)
      if (reg == l->a->var_reg[j] && fp == risc_is_fp_bank(rv, f->vars[j].type) &&
          (air_relation_row(graph,i)[j >> 6] & (UINT64_C(1) << (j & 63)))) return 0;
  }
  return 1;
}

/* Assign hot AirVars to leaf caller-saved regs (zero save/restore) or
 * callee-saved GPRs/FPRs (safe across calls). Keeps x28 (ARM64 TLS) and x18
 * untouched, and excludes all ABI arg/return/scratch/SSA-pool registers.
 * On AArch64, 128-bit AIR_SVEC vars use caller-saved Q-regs (leaf_fpr) only,
 * because AAPCS64 callee-save (v8..v15) preserves only the low 64 bits (D8..D15). */
static int risc_promote_vars(RiscLayout *l) {
  const AirFunction *f = l->f;
  AirAllocation *a = l->a;
  a->var_slots = 0;
  l->nvar_cs_gprs = l->nvar_cs_fprs = 0;
  l->var_gpr_mask = l->var_fpr_mask = 0;
  l->var_cs_gpr_mask = l->var_cs_fpr_mask = 0;
  if (!f->nvars) return 1;
  if (f->nvars > a->var_cap) {
    unsigned nc = f->nvars < 64 ? 64 : f->nvars * 2;
    free(a->var_reg);
    free(a->var_slot);
    a->var_reg = (int *)malloc(nc * sizeof *a->var_reg);
    a->var_slot = (int *)malloc(nc * sizeof *a->var_slot);
    if (!a->var_reg || !a->var_slot) { a->var_cap = 0; return 0; }
    a->var_cap = nc;
  }
  for (unsigned v = 0; v < f->nvars; v++) {
    a->var_reg[v] = -1;
    a->var_slot[v] = -1;
  }
  uint32_t wstack[64];
  uint32_t *w = f->nvars <= 64 ? wstack : (uint32_t *)calloc(f->nvars, sizeof *w);
  uint32_t ustack[64];
  uint32_t *uses = f->nvars <= 64 ? ustack : (uint32_t *)calloc(f->nvars, sizeof *uses);
  if (!w || !uses) {
    if (w != wstack) free(w);
    if (uses != ustack) free(uses);
    return 0;
  }
  if (f->nvars <= 64) {
    memset(wstack, 0, f->nvars * sizeof *wstack);
    memset(ustack, 0, f->nvars * sizeof *ustack);
  }
  uint8_t local_depth_stack[64];
  uint8_t *depths = l->block_depth;
  int owns_depths = 0;
  if (!depths && f->nb) {
    depths = risc_compute_loop_depths(f, local_depth_stack, sizeof local_depth_stack);
    owns_depths = (depths != NULL && depths != local_depth_stack);
  }
  for (unsigned k = 0; k < f->nb; k++) {
    const AirBlock *b = &f->block[k];
    uint32_t bw = (f->block_counts && f->block_counts[k])
        ? f->block_counts[k]
        : risc_loop_weight(depths ? depths[k] : 0);
    for (unsigned i = b->start; i < b->end; i++) {
      if (!a->last[i]) continue;
      const AirValue *v = &f->v[i];
      if ((v->op == AIR_VGET || v->op == AIR_VSET) && v->imm < f->nvars) {
        w[v->imm] = air_pgo_add_sat(w[v->imm], bw);
        if (uses[v->imm] < UINT32_MAX) uses[v->imm]++;
      }
    }
  }
  int can_promote = !f->nasms && !f->bc_fail_fn && !f->has_setjmp;
  if (can_promote) {
    unsigned leaf_gpr[8], nleaf_gpr = 0;
    unsigned leaf_fpr[16], nleaf_fpr = 0;
    unsigned cs_gpr[12], ncs_gpr = 0;
    unsigned cs_fpr[12], ncs_fpr = 0;

    uint32_t frame_gpr_used = 0, frame_fpr_used = 0;
    for (unsigned i = 0; i < l->nframe_regs; i++) {
      if (l->frame_regs[i].fp) frame_fpr_used |= 1u << l->frame_regs[i].reg;
      else frame_gpr_used |= 1u << l->frame_regs[i].reg;
    }
    int leaf_free = (f->ncalls == 0 && !f->is_vararg && !f->npins);
    if (leaf_free || l->cross) {
      RiscArgs used = {0};
      for (unsigned i = 0; i < f->argc; i++)
        risc_arg(&l->abi, l->s->rv, &used, f->param_f64[i]);
      if (l->s->rv) {
        for (unsigned c = 0; l->cross && c < f->ncalls; ++c) {
          const AirCall *call = f->calls + c;
          RiscArgs args = {0};
          for (unsigned j = 0; j < call->nargs; ++j) {
            int is_fp = f->call_args[call->arg_start + j].is_f64 &&
                        !(call->is_vararg && j >= call->vararg_fixed);
            risc_arg(&l->abi, 1, &args, is_fp);
          }
          if (used.gi < args.gi) used.gi = args.gi;
          if (used.fi < args.fi) used.fi = args.fi;
        }
        /* a1..a5 untouched by rv_pool/scratch; fa1..fa7 + ft11 untouched by fp_busy/scratch. */
        unsigned gstart = used.gi < 1 ? 1u : used.gi;
        for (unsigned r = gstart; r <= 5; r++) leaf_gpr[nleaf_gpr++] = 10u + r;
        leaf_fpr[nleaf_fpr++] = 31u;
        unsigned fstart = used.fi < 1 ? 1u : used.fi;
        for (unsigned r = fstart; r <= 7; r++) leaf_fpr[nleaf_fpr++] = 10u + r;
      } else {
        /* In a cross trial, exclude the union of incoming and outgoing
         * argument registers. This also covers indirect calls and copies
         * during argument setup before the actual BL/BLR clobber. */
        for (unsigned c = 0; l->cross && c < f->ncalls; ++c) {
          const AirCall *call = f->calls + c;
          RiscArgs args = {0};
          for (unsigned j = 0; j < call->nargs; ++j)
            risc_arg(&l->abi, 0, &args, f->call_args[call->arg_start + j].is_f64);
          if (used.gi < args.gi) used.gi = args.gi;
          if (used.fi < args.fi) used.fi = args.fi;
        }
        /* x1..x7 unused by args/ret; d24..d27, d31 + unused d1..d7 (d30 is MEMCMP). */
        unsigned gstart = used.gi < 1 ? 1u : used.gi;
        for (unsigned r = gstart; r <= 7; r++) leaf_gpr[nleaf_gpr++] = r;
        static const unsigned arm_fp_free[] = {24, 25, 26, 27, 31};
        for (unsigned i = 0; i < sizeof arm_fp_free / sizeof *arm_fp_free; i++)
          leaf_fpr[nleaf_fpr++] = arm_fp_free[i];
        unsigned fstart = used.fi < 1 ? 1u : used.fi;
        for (unsigned r = fstart; r <= 7; r++) leaf_fpr[nleaf_fpr++] = r;
      }
    }
    if (l->s->rv) {
      /* s1, s2..s9 (leave s10/s11 to rv_pool); fs0..fs11. */
      static const unsigned rv_cs_g[] = {9, 18, 19, 20, 21, 22, 23, 24, 25};
      static const unsigned rv_cs_f[] = {8, 9, 18, 19, 20, 21, 22, 23, 24, 25, 26, 27};
      for (unsigned i = 0; i < sizeof rv_cs_g / sizeof *rv_cs_g; i++) {
        unsigned reg = rv_cs_g[i];
        if (!(l->abi.saved_gpr_mask & (1u << reg))) continue;
        if (!risc_pinned(f, reg) && !(frame_gpr_used & (1u << reg))) cs_gpr[ncs_gpr++] = reg;
      }
      for (unsigned i = 0; i < sizeof rv_cs_f / sizeof *rv_cs_f; i++) {
        unsigned reg = rv_cs_f[i];
        if (!(l->abi.saved_fp_mask & (1u << reg))) continue;
        if (!(frame_fpr_used & (1u << reg))) cs_fpr[ncs_fpr++] = reg;
      }
    } else {
      /* x19..x27 (NEVER x28 TLS!); d8..d15. */
      for (unsigned reg = 19; reg <= 27; reg++) {
        if (!(l->abi.saved_gpr_mask & (1u << reg))) continue;
        if (!risc_pinned(f, reg) && !(frame_gpr_used & (1u << reg))) cs_gpr[ncs_gpr++] = reg;
      }
      for (unsigned reg = 8; reg <= 15; reg++) {
        if (!(l->abi.saved_fp_mask & (1u << reg))) continue;
        if (!(frame_fpr_used & (1u << reg))) cs_fpr[ncs_fpr++] = reg;
      }
    }

    /* Cross-block liveness + interference graph for AirVars (up to 1024 vars,
     * 2048 blocks). Disjoint live ranges share physical registers, multiplying
     * effective register capacity on AArch64/RV64; vars that never cross a
     * clobbering op (AIR_CALL / inline memory helpers) can also use caller-
     * saved leaf registers even in non-leaf functions. */
    int use_graph = (f->nvars <= 1024 && f->nb <= 2048);
    for (unsigned k = 0; use_graph && k < f->nb; k++)
      if (f->block[k].exit == AIR_JMPI) use_graph = 0;
    unsigned nw = (f->nvars + 63u) / 64u;
    uint64_t *interf = NULL;
    uint64_t crosses_call[16] = {0};
    /* Coprocessor rows stay immutable and alive through both allocation and
     * the independent color verifier. CPU rows use their compact stride. */
    uint64_t local_intf[256][4];
    const uint64_t (*cop_rows)[4] = NULL;
    if (use_graph && f->nvars >= 2u && f->nvars <= 256u) {
      int has_clob = 0;
      for (unsigned i = 0; i < f->nv && !has_clob; i++)
        if (a->last[i] && risc_clobbers(f->v[i].op)) has_clob = 1;
      if (!has_clob) {
        if (f->precomputed_interf &&
            (f->precomputed_interf_nv == (f->nvars | 0x80000000u) ||
             (f->precomputed_interf_nv == f->nvars && !f->use_cfg_analysis &&
              !f->loop_vectorize && !f->enable_unroll))) {
          cop_rows = (const uint64_t (*)[4])f->precomputed_interf;
        } else {
          const AirCoprocOps *cop = air_get_coproc_ops();
          if (cop && cop->liveness_and_interference &&
              cop->liveness_and_interference(local_intf, f, a, f->nvars))
            cop_rows = (const uint64_t (*)[4])local_intf;
        }
      }
    }
    if (use_graph && !cop_rows) {
      size_t blk_words = (size_t)f->nb * nw;
      uint64_t *gen = (uint64_t *)calloc(blk_words, sizeof *gen);
      uint64_t *kill = (uint64_t *)calloc(blk_words, sizeof *kill);
      uint64_t *live_in = (uint64_t *)calloc(blk_words, sizeof *live_in);
      uint64_t *live_out = (uint64_t *)calloc(blk_words, sizeof *live_out);
      interf = (uint64_t *)calloc((size_t)f->nvars * nw, sizeof *interf);
      if (!gen || !kill || !live_in || !live_out || !interf) {
        free(gen); free(kill); free(live_in); free(live_out); free(interf);
        interf = NULL;
        use_graph = 0;
      } else {
        for (unsigned k = 0; k < f->nb; k++) {
          const AirBlock *b = &f->block[k];
          uint64_t *gk = gen + (size_t)k * nw;
          uint64_t *kk = kill + (size_t)k * nw;
          for (unsigned i = b->start; i < b->end; i++) {
            if (!a->last[i]) continue;
            const AirValue *v = &f->v[i];
            if (v->op == AIR_VGET && v->imm < f->nvars) {
              unsigned vi = (unsigned)v->imm;
              if (!(kk[vi >> 6] & (1ULL << (vi & 63))))
                gk[vi >> 6] |= 1ULL << (vi & 63);
            } else if (v->op == AIR_VSET && v->imm < f->nvars) {
              unsigned vi = (unsigned)v->imm;
              kk[vi >> 6] |= 1ULL << (vi & 63);
            }
          }
        }
        int changed = !air_cfg_wide_slot_live(f, nw, f->nb + 8u,
                                               gen, kill, live_in, live_out);
        if (changed) {
          free(gen); free(kill); free(live_in); free(live_out); free(interf);
          interf = NULL;
          if (l->cross) goto graph_failed;
          use_graph = 0;
        } else {
        /* Build pairwise interference and call-crossing bitsets. */
        const int deferred = f->is_aot && air_relation_defer(f->nvars,f->nv);
        for (unsigned k = 0; k < f->nb; k++) {
          const AirBlock *b = &f->block[k];
          uint64_t live[16] = {0};
          const uint64_t *lo = live_out + (size_t)k * nw;
          for (unsigned wi = 0; wi < nw; wi++) live[wi] = lo[wi];
          for (unsigned i = b->end; i > b->start; i--) {
            unsigned idx = i - 1u;
            if (!a->last[idx]) continue;
            const AirValue *v = &f->v[idx];
            if (v->op == AIR_VSET && v->imm < f->nvars) {
              unsigned d = (unsigned)v->imm;
              air_relation_join_live(interf, nw, nw, d, live, deferred);
              live[d >> 6] &= ~(1ULL << (d & 63));
            } else if (v->op == AIR_VGET && v->imm < f->nvars) {
              unsigned u = (unsigned)v->imm;
              live[u >> 6] |= 1ULL << (u & 63);
            } else if (risc_clobbers(v->op)) {
              for (unsigned wi = 0; wi < nw; wi++) crosses_call[wi] |= live[wi];
            }
          }
          /* Variables simultaneously live at block entry interfere with each other. */
          for (unsigned wi = 0; wi < nw; wi++) {
            uint64_t m = live[wi];
            while (m) {
              unsigned u = (wi << 6) + (unsigned)__builtin_ctzll(m);
              m &= m - 1ULL;
              uint64_t *iu = interf + (size_t)u * nw;
              for (unsigned wj = 0; wj < nw; wj++) iu[wj] |= live[wj];
            }
          }
        }
        if (deferred) air_relation_close_symmetric(interf, f->nvars, nw);
        for (unsigned u = 0; u < f->nvars; u++)
          interf[(size_t)u * nw + (u >> 6)] &= ~(1ULL << (u & 63));
        free(gen); free(kill); free(live_in); free(live_out);
        }
      }
    }

    /* Never silently downgrade an SSA allocation on graph OOM. */
    if (l->cross && !use_graph) goto graph_failed;
    unsigned ig = 0, ifp = 0, icg = 0, icf = 0;
    const AirRelationView graph = {interf, cop_rows, nw};
    /* Greedy descending-weight assignment (graph-colored when use_graph=1). */
    for (unsigned step = 0; step < f->nvars; step++) {
      if (!use_graph) {
        int fp_avail = (ifp < nleaf_fpr || icf < ncs_fpr);
        int gp_avail = (ig < nleaf_gpr || icg < ncs_gpr);
        if (!fp_avail && !gp_avail) break;
      }
      unsigned best = f->nvars;
      uint32_t best_w = 0;
      for (unsigned v = 0; v < f->nvars; v++) {
        if (!uses[v] || a->var_reg[v] >= 0 || !w[v]) continue;
        int is_fp = risc_is_fp_bank(l->s->rv, f->vars[v].type);
        int is_vec = risc_is_vec_type(l->s->rv, f->vars[v].type);
        if (!use_graph) {
          int fp_avail = (ifp < nleaf_fpr || (!is_vec && icf < ncs_fpr));
          int gp_avail = (ig < nleaf_gpr || icg < ncs_gpr);
          if (!(is_fp ? fp_avail : gp_avail)) continue;
        }
        if (w[v] > best_w) { best_w = w[v]; best = v; }
      }
      if (best == f->nvars) break;
      uint32_t u = uses[best];
      uses[best] = 0;
      int is_fp = risc_is_fp_bank(l->s->rv, f->vars[best].type);
      int is_vec = risc_is_vec_type(l->s->rv, f->vars[best].type);
      if (use_graph) {
        uint32_t forbidden = 0;
        const uint64_t *ib = air_relation_row(graph,best);
        for (unsigned wi = 0; wi < nw; wi++) {
          uint64_t m = ib[wi];
          /* Borrowed graphs need not clear their diagonal. The chosen value
           * is unassigned, so a self edge cannot forbid a physical color. */
          while (m) {
            unsigned nb = (wi << 6) + (unsigned)__builtin_ctzll(m);
            m &= m - 1ULL;
            if (nb < f->nvars && a->var_reg[nb] >= 0 &&
                risc_is_fp_bank(l->s->rv, f->vars[nb].type) == is_fp)
              forbidden |= 1u << (unsigned)a->var_reg[nb];
          }
        }
        int xcall = (!leaf_free && !l->cross) || ((crosses_call[best >> 6] & (1ULL << (best & 63))) != 0);
        int chosen = -1, chosen_cs = 0;
        if (is_fp) {
          if (!xcall) {
            for (unsigned i = 0; i < nleaf_fpr; i++) {
              if (!(forbidden & (1u << leaf_fpr[i]))) {
                chosen = (int)leaf_fpr[i]; break;
              }
            }
          }
          if (chosen < 0 && !is_vec && (best_w >= 4u || u >= 3u || (l->cross && u >= 2u))) {
            /* Prefer an already-saved callee-saved FPR before opening a new one. */
            for (unsigned i = 0; i < ncs_fpr; i++) {
              unsigned r = cs_fpr[i];
              if ((l->var_cs_fpr_mask & (1u << r)) && !(forbidden & (1u << r))) {
                chosen = (int)r; chosen_cs = 1; break;
              }
            }
            if (chosen < 0) {
              for (unsigned i = 0; i < ncs_fpr; i++) {
                unsigned r = cs_fpr[i];
                if (!(forbidden & (1u << r))) {
                  chosen = (int)r; chosen_cs = 1; break;
                }
              }
            }
          }
          if (chosen >= 0) {
            a->var_reg[best] = chosen;
            l->var_fpr_mask |= 1u << (unsigned)chosen;
            if (chosen_cs && !(l->var_cs_fpr_mask & (1u << (unsigned)chosen))) {
              l->var_cs_fpr_mask |= 1u << (unsigned)chosen;
              l->var_cs_fprs[l->nvar_cs_fprs++] = (uint8_t)chosen;
            }
          }
        } else {
          if (!xcall) {
            for (unsigned i = 0; i < nleaf_gpr; i++) {
              if (!(forbidden & (1u << leaf_gpr[i]))) {
                chosen = (int)leaf_gpr[i]; break;
              }
            }
          }
          if (chosen < 0 && (best_w >= 4u || u >= 3u || (l->cross && u >= 2u))) {
            /* Prefer an already-saved callee-saved GPR before opening a new one. */
            for (unsigned i = 0; i < ncs_gpr; i++) {
              unsigned r = cs_gpr[i];
              if ((l->var_cs_gpr_mask & (1u << r)) && !(forbidden & (1u << r))) {
                chosen = (int)r; chosen_cs = 1; break;
              }
            }
            if (chosen < 0) {
              for (unsigned i = 0; i < ncs_gpr; i++) {
                unsigned r = cs_gpr[i];
                if (!(forbidden & (1u << r))) {
                  chosen = (int)r; chosen_cs = 1; break;
                }
              }
            }
          }
          if (chosen >= 0) {
            a->var_reg[best] = chosen;
            l->var_gpr_mask |= 1u << (unsigned)chosen;
            if (chosen_cs && !(l->var_cs_gpr_mask & (1u << (unsigned)chosen))) {
              l->var_cs_gpr_mask |= 1u << (unsigned)chosen;
              l->var_cs_gprs[l->nvar_cs_gprs++] = (uint8_t)chosen;
            }
          }
        }
      } else if (is_fp) {
        if (leaf_free && ifp < nleaf_fpr) {
          unsigned reg = leaf_fpr[ifp++];
          a->var_reg[best] = (int)reg;
          l->var_fpr_mask |= 1u << reg;
        } else if (!is_vec && icf < ncs_fpr && (best_w >= 4u || u >= 3u)) {
          unsigned reg = cs_fpr[icf++];
          a->var_reg[best] = (int)reg;
          l->var_fpr_mask |= 1u << reg;
          l->var_cs_fpr_mask |= 1u << reg;
          l->var_cs_fprs[l->nvar_cs_fprs++] = (uint8_t)reg;
        }
      } else {
        if (leaf_free && ig < nleaf_gpr) {
          unsigned reg = leaf_gpr[ig++];
          a->var_reg[best] = (int)reg;
          l->var_gpr_mask |= 1u << reg;
        } else if (icg < ncs_gpr && (best_w >= 4u || u >= 3u)) {
          unsigned reg = cs_gpr[icg++];
          a->var_reg[best] = (int)reg;
          l->var_gpr_mask |= 1u << reg;
          l->var_cs_gpr_mask |= 1u << reg;
          l->var_cs_gprs[l->nvar_cs_gprs++] = (uint8_t)reg;
        }
      }
    }
    int valid = !l->cross || arm_cross_colors_ok(l, graph, crosses_call);
    free(interf);
    if (!valid) goto graph_failed;
  }
  for (unsigned v = 0; v < f->nvars; v++) {
    if (w[v] && a->var_reg[v] < 0) {
      if (risc_is_vec_type(l->s->rv, f->vars[v].type)) {
        a->var_slots = (a->var_slots + 1u) & ~1u;
        a->var_slot[v] = (int)a->var_slots;
        a->var_slots += 2u;
      } else {
        a->var_slot[v] = (int)a->var_slots++;
      }
    }
  }
  if (owns_depths) free(depths);
  if (w != wstack) free(w);
  if (uses != ustack) free(uses);
  return 1;
graph_failed:
  if (owns_depths) free(depths);
  if (w != wstack) free(w);
  if (uses != ustack) free(uses);
  return 0;
}

static int risc_vget_can_alias(const RiscLayout *l, const AirBlock *b, unsigned id) {
  const AirFunction *f = l->f;
  const AirAllocation *a = l->a;
  const AirValue *v = &f->v[id];
  if (v->imm >= f->nvars || !a->var_reg || a->var_reg[v->imm] < 0) return 0;
  AirType vt = f->vars[v->imm].type;
  int vfp = risc_is_fp_bank(l->s->rv, vt);
  if (risc_is_fp_bank(l->s->rv, v->type) != vfp ||
      risc_is_vec_type(l->s->rv, v->type) != risc_is_vec_type(l->s->rv, vt) ||
      v->type == AIR_F32 ||
      (!vfp && air_int_width(v->type) != air_int_width(vt) &&
       !(air_int_width(v->type) == 64 && air_int_width(vt) == 64)))
    return 0;
  unsigned reg = (unsigned)a->var_reg[v->imm];
  int is_cs = vfp ? ((l->var_cs_fpr_mask & (1u << reg)) != 0)
                  : ((l->var_cs_gpr_mask & (1u << reg)) != 0);
  unsigned limit = a->last[id] < b->end ? a->last[id] : b->end;
  for (unsigned u = id + 1; u < limit; u++) {
    if (!a->last[u]) continue;
    const AirValue *uv = &f->v[u];
    if (uv->op == AIR_VSET && uv->imm < f->nvars &&
        (uv->imm == v->imm ||
         (a->var_reg[uv->imm] == (int)reg &&
          risc_is_fp_bank(l->s->rv, f->vars[uv->imm].type) == vfp)))
      return 0;
    if (!is_cs && risc_clobbers(uv->op)) return 0;
  }
  return 1;
}

static int risc_op_direct_dst_ok(const AirValue *v, int fp_bank, int is_vec) {
  if (v->type == AIR_F32) return 0;
  if (is_vec) {
    if (v->type != AIR_SVEC) return 0;
    switch (v->op) {
    case AIR_V128_LOAD: case AIR_V128_SPLAT_RR: case AIR_V128_LANE_RR:
    case AIR_V256_FMADD_RR: case AIR_COPY:
      return 1;
    default:
      return 0;
    }
  }
  if (fp_bank) {
    if (v->type != AIR_F64) return 0;
    switch (v->op) {
    case AIR_FADD: case AIR_FSUB: case AIR_FMUL: case AIR_FDIV:
    case AIR_FNEG: case AIR_FABS: case AIR_FSQRT: case AIR_FCONVERT:
    case AIR_I2F: case AIR_U2F: case AIR_BITCAST_I2F: case AIR_LOAD:
      return 1;
    default:
      return 0;
    }
  }
  if (v->type == AIR_F64 || v->type == AIR_SVEC) return 0;
  switch (v->op) {
  case AIR_ADD: case AIR_SUB: case AIR_MUL: case AIR_UMULHI:
  case AIR_AND: case AIR_OR: case AIR_XOR: case AIR_SHL: case AIR_SHR: case AIR_SAR:
  case AIR_NEG: case AIR_BNOT: case AIR_SEXT: case AIR_ZEXT:
  case AIR_ICMP: case AIR_ZERO: case AIR_COPY: case AIR_BITCAST_F2I:
  case AIR_LOAD: return 1;
  case AIR_WORD_BUILTIN:
    return !air_word_builtin_requires_bmi(v->aux)&&!air_word_builtin_is(v,AIR_WORD_OP_POPCNT);
  default:
    return 0;
  }
}

static void risc_coalesce_vset_block(const RiscLayout *l, const AirBlock *b) {
  const AirFunction *f = l->f;
  AirAllocation *a = l->a;
  if (!a->var_reg) return;
  for (unsigned u = b->start; u < b->end; u++) {
    if (!a->last[u]) continue;
    const AirValue *sv = &f->v[u];
    if (sv->op != AIR_VSET || sv->imm >= f->nvars) continue;
    int vreg = a->var_reg[sv->imm];
    if (vreg < 0) continue;
    unsigned prod = sv->a;
    if (prod < b->start || prod >= u || a->last[prod] != u + 1) continue;
    if (a->spill[prod] < -1) continue; /* fused/folded */
    int vfp = risc_is_fp_bank(l->s->rv, f->vars[sv->imm].type);
    int vvec = risc_is_vec_type(l->s->rv, f->vars[sv->imm].type);
    /* A typed argument can be delivered straight into its SSA location.
     * The same no-intervening-write and previous-read checks apply. */
    if (!(l->cross && f->v[prod].op == AIR_ARG && !vvec &&
          f->v[prod].type == f->vars[sv->imm].type) &&
        !risc_op_direct_dst_ok(&f->v[prod], vfp, vvec)) continue;
    if (!vfp && !vvec &&
        air_int_width(f->v[prod].type) != air_int_width(f->vars[sv->imm].type))
      continue;
    int is_cs = vfp ? ((l->var_cs_fpr_mask & (1u << vreg)) != 0)
                    : ((l->var_cs_gpr_mask & (1u << vreg)) != 0);
    int ok = 1;
    for (unsigned j = prod + 1; j < u; j++) {
      if (!a->last[j]) continue;
      const AirValue *jv = &f->v[j];
      if ((jv->op == AIR_VGET || jv->op == AIR_VSET) && jv->imm < f->nvars &&
          (jv->imm == sv->imm ||
           (a->var_reg[jv->imm] == vreg &&
            risc_is_fp_bank(l->s->rv, f->vars[jv->imm].type) == vfp))) {
        ok = 0; break;
      }
      if (!is_cs && risc_clobbers(jv->op)) { ok = 0; break; }
    }
    if (!ok) continue;
    for (unsigned g = b->start; g < prod; g++) {
      if (a->last[g] > prod + 1 && f->v[g].op == AIR_VGET &&
          risc_is_fp_bank(l->s->rv, f->v[g].type) == vfp && a->reg[g] == vreg) {
        ok = 0; break;
      }
    }
    if (!ok) continue;
    a->reg[prod] = vreg;
    a->spill[prod] = -1;
  }
}

static int risc_allocate(RiscLayout *l) {
  const AirFunction *f = l->f;
  AirAllocation *a = l->a;
  /* Disjoint from argument, return, and code-selection scratch registers. */
  static const unsigned arm_pool[] = {8, 9, 10, 11, 12, 13, 14, 15, 16, 17};
  /* t0/t1 are dedicated temporaries. Borrow a6/a7 only when the ABI
   * signature leaves them free; never trust them during call argument setup.
   * s10/s11 do not overlap the s2..s9 frame-promotion bank. */
  unsigned rv_pool[6] = {5, 6}, nrv = 2;
  if (l->s->rv && AIR_RV64_SSA_REGS == 4 && !f->nasms) {
    if (!f->is_vararg && f->argc <= 6) rv_pool[nrv++] = 16;
    if (!f->is_vararg && f->argc <= 7) rv_pool[nrv++] = 17;
    rv_pool[nrv++] = 26;
    rv_pool[nrv++] = 27;
  }
  const unsigned *pool = l->s->rv ? rv_pool : arm_pool;
  unsigned nregs = l->s->rv ? nrv : sizeof arm_pool / sizeof *arm_pool;
  unsigned out = 0;
  a->slots = 0;
  for (unsigned c = 0; c < f->ncalls; c++) {
    const AirCall *call = &f->calls[c];
    RiscArgs positions = {0};
    for (unsigned j = 0; j < call->nargs; j++) {
      int is_fp = f->call_args[call->arg_start + j].is_f64 &&
                  !(l->s->rv && call->is_vararg && j >= call->vararg_fixed);
      risc_arg(&l->abi, l->s->rv, &positions, is_fp);
    }
    if ((unsigned)positions.stack > out) out = positions.stack;
  }
  if (f->frame_size < 0 || f->neg_span < 0 || f->extra_frame < 0)
    return 0;
  l->block_depth = risc_compute_loop_depths(f, l->block_depth_stack,
                                            sizeof l->block_depth_stack);
  air_plan_native_operands(f, a, 1);
  risc_plan_disp_addrs(f, a, l->s->rv);
  if (!l->s->rv) risc_plan_arm_values(f, a);
  else if (f->target_features & AIR_FEATURE_RV_ZBA) risc_plan_rv_zba(f, a);
  risc_plan_rotate(f, a, l->s->rv);
  risc_plan_bitnot_ops(f, a, l->s->rv);
  risc_plan_ext32_ops(f, a, l->s->rv);
  air_plan_masked_branches(f, a, l->s->rv);
  risc_fuse_cmp_jnz(f, a);
  risc_plan_args(l);
  risc_promote_frame(l);
  if (!risc_promote_vars(l)) return 0;
  for (unsigned k = 0; k < f->nb; k++) {
    const AirBlock *b = &f->block[k];
    unsigned busy[10] = {0}, fp_busy[8] = {0}, slots = 0, barrier = 0;
    for (unsigned i = b->start; i < b->end; i++) {
      if (barrier <= i) {
        barrier = i + 1;
        while (barrier < b->end && !risc_clobbers(f->v[barrier].op)) barrier++;
      }
      a->reg[i] = -1;
      if (a->spill[i] < -1 || a->last[i] <= i + 1 || f->v[i].op == AIR_IMM) continue;
      if (f->v[i].op == AIR_VGET && risc_vget_can_alias(l, b, i)) {
        a->reg[i] = a->var_reg[f->v[i].imm];
        continue;
      }
      int call_local = a->last[i] <= barrier + 1;
      int hot_block = (f->block_counts &&
                       (f->block_counts[k] >= 4 || f->block_counts[k] > f->block_counts[0])) ||
                      (l->block_depth && l->block_depth[k] > 0);
      if (risc_is_fp_bank(l->s->rv, f->v[i].type)) {
        if (call_local) for (unsigned r = 0; r < sizeof fp_busy / sizeof *fp_busy; r++) {
          if (fp_busy[r] > i + 1) continue;
          a->reg[i] = (l->s->rv ? 0 : 16) + (int)r;
          fp_busy[r] = a->last[i];
          break;
        }
      } else if (call_local || ((l->rv_ssa_saved_mask || (l->s->rv && hot_block)) && !f->bc_fail_fn)) {
        for (unsigned r = 0; r < nregs; r++) {
          if (busy[r] > i + 1) continue;
          unsigned reg = pool[r];
          if (risc_pinned(f, reg) || reg == l->t0 || reg == l->t1 ||
              reg == l->t2 || reg == l->t3 || reg == l->tmp ||
              (l->var_gpr_mask & (1u << reg))) continue;
          if (l->s->rv) {
            /* The call may fill outgoing a6/a7 before reading this operand
             * (including an indirect target). Equality is unsafe here. */
            if ((reg == 16 || reg == 17) && barrier < b->end &&
                a->last[i] >= barrier + 1) continue;
            /* Do not pay a new prologue/epilogue pair for a one-use spill unless
             * PGO marks this block hot; once saved, reuse across calls. */
            if (!call_local && (reg < 26 ||
                (!hot_block && !(l->rv_ssa_saved_mask & (1u << (reg - 26)))))) continue;
            if (reg >= 26) l->rv_ssa_saved_mask |= 1u << (reg - 26);
          }
          a->reg[i] = (int)reg;
          busy[r] = a->last[i];
          break;
        }
      }
      if (a->reg[i] < 0) {
        if (risc_is_vec_type(l->s->rv, f->v[i].type)) {
          slots = (slots + 1u) & ~1u;
          a->spill[i] = (int)slots;
          slots += 2u;
        } else {
          a->spill[i] = (int)slots++;
        }
      }
    }
    risc_coalesce_vset_block(l, b);
    if (slots > a->slots) a->slots = slots;
  }
  uint64_t bytes = (uint64_t)out + (uint64_t)f->frame_size + f->neg_span + f->extra_frame +
                   8 * ((uint64_t)a->slots + f->argc + a->var_slots + 3 * f->npins +
                        l->nvar_cs_gprs + l->nvar_cs_fprs) + 128;
  if (bytes > INT32_MAX) return 0;
  l->frame = risc_align16(out) + risc_align16((unsigned)f->frame_size);
  l->spill = l->frame + risc_align16((unsigned)f->neg_span + 16) +
             risc_align16((unsigned)f->extra_frame);
  l->vars = risc_align16(l->spill + a->slots * 8);
  l->args = l->vars + a->var_slots * 8;
  l->pins = l->args + l->nhomed_args * 8;
  l->pin_addrs = l->pins + (unsigned)f->npins * 8;
  l->pin_calls = l->pin_addrs + (unsigned)f->npins * 8;
  l->saved = risc_align16(l->pin_calls + (unsigned)f->npins * 8);
  unsigned nssa_saved = !!(l->rv_ssa_saved_mask & 1) + !!(l->rv_ssa_saved_mask & 2);
  l->va = l->saved + 32 +
          risc_align16((l->nframe_regs + nssa_saved + l->nvar_cs_gprs + l->nvar_cs_fprs) * 8);
  unsigned va_bytes = f->is_vararg ? (l->s->rv ? 64u : 192u) : 0u;
  l->size = l->va + va_bytes;
  return 1;
}

static void risc_stack(RiscLayout *l, int load, unsigned reg, unsigned off, int fp) {
  risc_mem(l->s, load, reg, l->sp, off, 8, fp, 0, l->tmp);
}

static void risc_read(RiscLayout *l, unsigned id, unsigned dst) {
  if (l->f->v[id].op == AIR_IMM) {
    uint64_t imm = l->f->v[id].imm;
    if (risc_is_int32(l->f->v[id].type))
      imm = l->s->rv ? (uint64_t)(int64_t)(int32_t)imm : (imm & UINT32_MAX);
    risc_imm(l->s, dst, imm);
  } else if (l->a->reg[id] >= 0) {
    unsigned reg = (unsigned)l->a->reg[id];
    if (l->f->v[id].type == AIR_F64)
      risc_fp(l->s, AIR_BITCAST_F2I, dst, reg, 0);
    else
      risc_mov(l->s, dst, reg);
  } else if (l->f->v[id].op == AIR_FRAME_ADDR)
    risc_addr(l->s, dst, l->sp, (int64_t)l->frame + (int64_t)l->f->v[id].imm, l->tmp);
  else
    risc_stack(l, 1, dst, l->spill + (unsigned)l->a->spill[id] * 8, 0);
}

static void risc_result(RiscLayout *l, unsigned id, unsigned src) {
  if (l->a->reg[id] >= 0) {
    unsigned reg = (unsigned)l->a->reg[id];
    if (l->f->v[id].type == AIR_F64)
      risc_fp(l->s, AIR_BITCAST_I2F, reg, src, 0);
    else
      risc_mov(l->s, reg, src);
  } else if (l->a->spill[id] >= 0)
    risc_stack(l, 0, src, l->spill + (unsigned)l->a->spill[id] * 8, 0);
}

static int risc_record_blob(AirOffsets *o, unsigned site, int idx, int64_t extra) {
  if (o->nblob_refs == o->blob_cap) {
    unsigned cap = o->blob_cap ? o->blob_cap * 2 : 16;
    if (cap <= o->blob_cap || SIZE_MAX / cap < sizeof *o->blob_refs) return 0;
    AirRiscBlobRef *refs = realloc(o->blob_refs, (size_t)cap * sizeof *refs);
    if (!refs) return 0;
    o->blob_refs = refs;
    o->blob_cap = cap;
  }
  o->blob_refs[o->nblob_refs++] = (AirRiscBlobRef){site, idx, extra};
  return 1;
}

static int risc_blob(RiscLayout *l, unsigned reg, int idx, int64_t extra) {
  if (!risc_record_blob(l->off, l->s->len, idx, extra)) return 0;
  risc_relative(l->s, reg, 0);
  return 1;
}

static int risc_record_label(AirOffsets *o, unsigned site, unsigned target) {
  if (o->nlabels == o->label_cap) {
    unsigned cap = o->label_cap ? o->label_cap * 2 : 8;
    if (cap <= o->label_cap || SIZE_MAX / cap < sizeof *o->labels) return 0;
    AirRiscLabelRef *labels = realloc(o->labels, (size_t)cap * sizeof *labels);
    if (!labels) return 0;
    o->labels = labels;
    o->label_cap = cap;
  }
  o->labels[o->nlabels++] = (AirRiscLabelRef){site, target};
  return 1;
}

static int risc_offsets(AirOffsets *o, const AirFunction *f, int keep_value_offsets) {
  if (keep_value_offsets && f->nv > o->vcap) {
    unsigned *v = realloc(o->value, f->nv * sizeof *v);
    if (!v) return 0;
    o->value = v;
    o->vcap = f->nv;
  }
  if (f->nb > o->bcap) {
    unsigned *end = realloc(o->end, f->nb * sizeof *end);
    if (!end) return 0;
    o->end = end;
    unsigned *block = realloc(o->block, f->nb * sizeof *block);
    if (!block) return 0;
    o->block = block;
    o->bcap = f->nb;
  }
  o->nblob_refs = 0;
  o->nlabels = 0;
  return 1;
}

static void risc_save_ssa(RiscLayout *l, int load) {
  unsigned off = l->saved + 32 + l->nframe_regs * 8;
  for (unsigned i = 0; i < 2; i++) {
    if (!(l->rv_ssa_saved_mask & (1u << i))) continue;
    risc_stack(l, load, 26 + i, off, 0);
    off += 8;
  }
  for (unsigned i = 0; i < l->nvar_cs_gprs; i++) {
    risc_stack(l, load, l->var_cs_gprs[i], off, 0);
    off += 8;
  }
  for (unsigned i = 0; i < l->nvar_cs_fprs; i++) {
    risc_stack(l, load, l->var_cs_fprs[i], off, 1);
    off += 8;
  }
}

static void risc_prologue(RiscLayout *l) {
  AirRiscCode *s = l->s;
  int use_pre = !s->rv && l->saved == 0 && l->size >= 16 && l->size <= 496 && (l->size & 15) == 0;
  if (use_pre) {
    arm_stp_pre(s, l->fp, l->link, l->sp, -(int64_t)l->size);
    s->pair_allow = 1;
    s->pair_fence = s->len;
  } else {
    risc_addr(s, l->sp, l->sp, -(int64_t)l->size, l->tmp);
    s->pair_allow = 1;
    s->pair_fence = s->len;
    risc_stack(l, 0, l->fp, l->saved, 0);
    risc_stack(l, 0, l->link, l->saved + 8, 0);
  }
  for (unsigned i = 0; i < l->nframe_regs; i++)
    risc_stack(l, 0, l->frame_regs[i].reg, l->saved + 32 + i * 8, l->frame_regs[i].fp);
  risc_save_ssa(l, 0);
  for (int i = 0; i < l->f->npins; i++)
    risc_stack(l, 0, (unsigned)l->f->pin_regs[i], l->pins + (unsigned)i * 8, 0);
  RiscArgs used = {0};
  for (unsigned i = 0; i < l->f->argc; i++) {
    RiscArg a = risc_arg(&l->abi, s->rv, &used, l->f->param_f64[i]);
    if (i < 32 && (l->arg_live_mask & (1u << i))) continue;
    if (a.stack >= 0) {
      risc_stack(l, 1, l->t0, l->size + (unsigned)a.stack, 0);
      a.reg = l->t0;
    }
    unsigned slot = l->arg_live_mask ? (unsigned)l->arg_home_slot[i] : i;
    risc_stack(l, 0, a.reg, l->args + slot * 8, a.fp);
  }
  if (l->f->is_vararg) {
    /* Variadic definitions: keep every incoming argument register for
       va_arg.  AArch64 saves x0-x7 and q0-q7 (AAPCS64 5.4.2); RV64 variadic
       arguments are passed by the integer convention, so a0-a7 suffice and
       the area sits directly below the incoming stack arguments. */
    for (unsigned r = 0; r < 8; r++)
      /* RV64 argument registers are x10-x17 (a0-a7); AArch64 x0-x7. */
      risc_stack(l, 0, s->rv ? 10u + r : r, l->va + r * 8, 0);
    if (!s->rv)
      for (unsigned r = 0; r < 8; r++)
        risc_stack(l, 0, r, l->va + 64 + r * 16, 1);
  }
  s->pair_allow = 0;
  /* Caller() walks [fp] and [fp + 8], independently of HolyC frame slots. */
  risc_addr(s, l->fp, l->sp, l->saved, l->tmp);
}

static int risc_callee_saved(const RiscLayout *l, unsigned reg) {
  if (!l->abi.explicit_profile) {
    int rv = l->s ? l->s->rv : 0;
    return rv ? reg == 9 || (reg >= 18 && reg <= 27) : reg >= 19 && reg <= 28;
  }
  return reg < 64 && ((l->abi.saved_gpr_mask >> reg) & 1u);
}

static void risc_save_call_pins(RiscLayout *l, int load) {
  for (int i = 0; i < l->f->npins; i++) {
    unsigned reg = (unsigned)l->f->pin_regs[i];
    if (!risc_callee_saved(l, reg))
      risc_stack(l, load, reg, l->pin_calls + (unsigned)i * 8, 0);
  }
}

/* Keep this allowlist tied to lowering that uses only caller-saved scratch.
 * In particular, RV64 narrow atomics and V128 use implicit stack storage.
 * A new opcode does not become eligible merely by having no SSA spills. */
static int risc_can_omit_frame(const RiscLayout *l) {
  const AirFunction *f = l->f;
  if (f->is_vararg || f->ncalls || f->nasms || f->bc_fail_fn ||
      f->npins || f->frame_size || f->neg_span || f->extra_frame ||
      l->a->slots || l->a->var_slots || l->nhomed_args || l->nframe_regs ||
      l->rv_ssa_saved_mask || l->nvar_cs_gprs || l->nvar_cs_fprs)
    return 0;
  for (unsigned k = 0; k < f->nb; k++) {
    const AirBlock *b = &f->block[k];
    switch (b->exit) {
    case AIR_NEXT: case AIR_RET: case AIR_JMP: case AIR_JNZ: case AIR_SWITCH: break;
    default: return 0;
    }
    for (unsigned i = b->start; i < b->end; i++) {
      if (!l->a->last[i]) continue;
      switch (f->v[i].op) {
      case AIR_ARG:
        if (f->v[i].imm >= 32 || !(l->arg_live_mask & (1u << f->v[i].imm)))
          return 0;
        break;
      case AIR_LOAD: case AIR_STORE:
        if (f->v[f->v[i].a].op == AIR_FRAME_ADDR) return 0;
        break;
      case AIR_VGET: case AIR_VSET:
        if (!l->a->var_reg || f->v[i].imm >= f->nvars || l->a->var_reg[f->v[i].imm] < 0)
          return 0;
        break;
      case AIR_NOP: case AIR_IMM: case AIR_PREFETCH:
      case AIR_ADD: case AIR_SUB: case AIR_MUL: case AIR_UMULHI:
      case AIR_AND: case AIR_OR: case AIR_XOR:
      case AIR_SHL: case AIR_SHR: case AIR_SAR:
      case AIR_NEG: case AIR_BNOT: case AIR_SEXT: case AIR_ZEXT:
      case AIR_ICMP: case AIR_SELECT: case AIR_ZERO:
      case AIR_FADD: case AIR_FSUB: case AIR_FMUL: case AIR_FDIV:
      case AIR_FNEG: case AIR_FABS: case AIR_FSQRT: case AIR_FCONVERT:
      case AIR_I2F: case AIR_U2F: case AIR_F2I: case AIR_F2U:
      case AIR_BITCAST_I2F: case AIR_BITCAST_F2I: case AIR_FCMP:
      case AIR_COPY: case AIR_FMA: break;
      case AIR_WORD_BUILTIN:
        if(air_word_builtin_requires_bmi(f->v[i].aux)||air_word_builtin_is(&f->v[i],AIR_WORD_OP_POPCNT))return 0;
        break;
      case AIR_V128_LOAD: case AIR_V128_STORE: case AIR_V128_SPLAT_RR:
      case AIR_V128_LANE_RR: case AIR_V256_FMADD_RR: case AIR_VEC_CMP_MASK:
        if (l->s->rv) return 0;
        break;
      default: return 0;
      }
    }
  }
  return 1;
}

static void risc_return(RiscLayout *l) {
  risc_word(l->s, l->s->rv ? rv_i(0x67, 0, l->link, 0) : 0xd65f03c0);
}

static void risc_epilogue_body(RiscLayout *l) {
  AirRiscCode *s = l->s;
  s->pair_allow = 1;
  s->pair_fence = s->len;
  for (int i = 0; i < l->f->npins; i++) {
    unsigned reg = (unsigned)l->f->pin_regs[i];
    if (risc_callee_saved(l, reg))
      risc_stack(l, 1, reg, l->pins + (unsigned)i * 8, 0);
  }
  for (unsigned i = 0; i < l->nframe_regs; i++)
    risc_stack(l, 1, l->frame_regs[i].reg, l->saved + 32 + i * 8, l->frame_regs[i].fp);
  risc_save_ssa(l, 1);
  if (!s->rv && l->saved == 0 && l->size >= 16 && l->size <= 496 && (l->size & 15) == 0) {
    s->pair_allow = 0;
    arm_ldp_post(s, l->fp, l->link, l->sp, (int64_t)l->size);
  } else {
    risc_stack(l, 1, l->fp, l->saved, 0);
    risc_stack(l, 1, l->link, l->saved + 8, 0);
    s->pair_allow = 0;
    risc_addr(l->s, l->sp, l->sp, l->size, l->tmp);
  }
}

static void risc_epilogue(RiscLayout *l) {
  risc_epilogue_body(l);
  risc_return(l);
}

static int risc_tail_call_eligible(const RiscLayout *l, const AirValue *v) {
  const AirFunction *f = l->f;
  const AirCall *call = &f->calls[v->aux];
  if (!call->is_sibling_tail || call->is_vararg || f->is_vararg ||
      f->has_setjmp || f->npins || f->nasms ||
      call->ret_f64 != (uint8_t)(f->ret_f64 != 0))
    return 0;
  if (l->s->rv && call->is_short == 2 && l->abi.explicit_profile) {
    /* The direct RV64 transfer uses x6, which a custom ABI may use as an
     * argument or saved GPR. Only accept the native register assignment.
     * The explicit LP64D preset lists x8; both views preserve it as FP. */
    RiscAbiView native;
    risc_abi_view_native(&native, 1);
    native.saved_gpr_mask |= l->abi.saved_gpr_mask & (UINT64_C(1) << 8);
    if (!risc_abi_view_same(&l->abi, &native)) return 0;
  }
  RiscArgs used = {0};
  for (unsigned j = 0; j < call->nargs; j++) {
    const AirCallArg *arg = &f->call_args[call->arg_start + j];
    RiscArg a = risc_arg(&l->abi, l->s->rv, &used, arg->is_f64);
    if (a.stack >= 0) return 0;
  }
  return 1;
}

static int risc_tail_call(RiscLayout *l, const AirValue *v, int frameless) {
  AirRiscCode *s = l->s;
  const AirCall *call = &l->f->calls[v->aux];
  RiscArgs used = {0};
  for (unsigned j = 0; j < call->nargs; j++) {
    const AirCallArg *arg = &l->f->call_args[call->arg_start + j];
    RiscArg a = risc_arg(&l->abi, s->rv, &used, arg->is_f64);
    if (a.fp) {
      risc_read(l, arg->val, l->t0);
      risc_fp_width(s, AIR_BITCAST_I2F, a.reg, l->t0, 0, l->f->v[arg->val].type == AIR_F32);
    } else {
      risc_read(l, arg->val, a.reg);
    }
  }
  /* Direct relocatable sibling transfer. Restore the incoming link register
   * before jumping; neither arm may write it. GNU RV64 'tail' uses t1 as
   * the PC-relative scratch and x0 as JALR's destination. */
  if (call->is_short == 2) {
    if (!frameless) risc_epilogue_body(l);
    if (!risc_record_blob(l->off, s->len, call->short_data_idx, 0)) return 0;
    if (s->rv) {
      risc_word(s, 0x00000317u); /* auipc t1,0 */
      risc_word(s, 0x00030067u); /* jalr zero,0(t1) */
    } else {
      risc_word(s, 0x14000000u); /* b +0, not bl */
    }
    return 1;
  }
  /* Hold target in l->t1 (scratch reg untouched by risc_epilogue_body). */
  if (call->is_short) {
    if (!risc_blob(l, l->t1, call->short_data_idx, 0)) return 0;
    risc_mem(s, 1, l->t1, l->t1, 0, 8, 0, 0, l->tmp);
  } else {
    risc_read(l, v->a, l->t1);
  }
  if (!frameless) risc_epilogue_body(l);
  risc_indirect(s, l->t1, 0);
  return 1;
}

static int risc_call(RiscLayout *l, const AirValue *v) {
  AirRiscCode *s = l->s;
  const AirCall *call = &l->f->calls[v->aux];
  risc_save_call_pins(l, 0);
  RiscArgs used = {0};
  for (unsigned j = 0; j < call->nargs; j++) {
    const AirCallArg *arg = &l->f->call_args[call->arg_start + j];
    /* RV64 LP64D psABI passes floating-point variadic arguments in integer
       argument registers (a0..a7) or on the stack, never in fa0..fa7. */
    int is_fp = arg->is_f64 && !(s->rv && call->is_vararg && j >= call->vararg_fixed);
    RiscArg a = risc_arg(&l->abi, s->rv, &used, is_fp);
    if (a.stack >= 0) {
      risc_read(l, arg->val, l->t0);
      risc_stack(l, 0, l->t0, (unsigned)a.stack, 0);
    } else if (a.fp) {
      risc_read(l, arg->val, l->t0);
      risc_fp_width(s, AIR_BITCAST_I2F, a.reg, l->t0, 0, l->f->v[arg->val].type == AIR_F32);
    } else {
      risc_read(l, arg->val, a.reg);
    }
  }
  if (call->is_short == 2 && s->rv) {
    /* Direct PC-relative RV64 call pair (auipc ra, 0; jalr ra, 0(ra)),
       paired with R_RISCV_CALL_PLT in ELF objects. */
    if (!risc_record_blob(l->off, s->len, call->short_data_idx, 0)) return 0;
    risc_word(s, 0x00000097u); /* auipc ra, 0 */
    risc_word(s, 0x000080e7u); /* jalr ra, 0(ra) */
    return 1;
  }
  if (call->is_short == 2 && !s->rv) {
    /* Direct PC-relative AArch64 BL relocation (used for <128 MiB JIT entries;
     * callers patch imm26 or fall back to a data-section veneer if farther). */
    AirOffsets *o = l->off;
    if (o->nblob_refs == o->blob_cap) {
      unsigned cap = o->blob_cap ? o->blob_cap * 2 : 16;
      if (cap <= o->blob_cap || SIZE_MAX / cap < sizeof *o->blob_refs) return 0;
      AirRiscBlobRef *refs = realloc(o->blob_refs, (size_t)cap * sizeof *refs);
      if (!refs) return 0;
      o->blob_refs = refs;
      o->blob_cap = cap;
    }
    o->blob_refs[o->nblob_refs++] = (AirRiscBlobRef){s->len, call->short_data_idx, 0};
    risc_word(s, 0x94000000u); /* bl +0 */
    return 1;
  }
  if (call->is_short) {
    if (!risc_blob(l, l->t1, call->short_data_idx, 0)) return 0;
    risc_mem(s, 1, l->t1, l->t1, 0, 8, 0, 0, l->tmp);
  } else {
    risc_read(l, v->a, l->t1);
  }
  risc_indirect(s, l->t1, 1);
  return 1;
}

static void risc_trap(AirRiscCode *s) { risc_word(s, s->rv ? 0 : 0xd4200000); }

/* Return the old value in t0. RV64's base A extension only provides
 * word/doubleword atomics, so update subwords with a masked LR/SC loop. */
static void risc_rmw(RiscLayout *l, AirOp op, unsigned width) {
  AirRiscCode *s = l->s;
  unsigned addr = l->t0, val = l->t1, old = l->t2, updated = l->t3, status = l->tmp;
  if (!s->rv) {
    unsigned w = width == 8 ? 3 : width == 4 ? 2 : width == 2 ? 1 : 0;
    if (l->f->target_features & AIR_FEATURE_ARM_LSE) {
      /* ARMv8.1+ LSE single-instruction acquire-release atomic RMW. */
      uint32_t opc = 0x38e00000u; /* ldaddal */
      if (op == AIR_SUB) {
        risc_word(s, 0xcb0003e0u | (val << 16) | val); /* neg val, val */
      } else if (op == AIR_AND) {
        risc_word(s, 0xaa2003e0u | (val << 16) | val); /* mvn val, val */
        opc = 0x38e01000u;                             /* ldclral */
      } else if (op == AIR_XOR) {
        opc = 0x38e02000u;                             /* ldeoral */
      } else if (op == AIR_OR) {
        opc = 0x38e03000u;                             /* ldsetal */
      }
      risc_word(s, opc | (w << 30) | (val << 16) | (addr << 5) | old);
    } else {
      unsigned loop = s->len;
      risc_word(s, arm_r(0x085ffc00 | w << 30, old, addr, 0)); /* LDAXR */
      risc_bin(s, op, updated, old, val);
      risc_word(s, arm_r(0x0800fc00 | w << 30, updated, addr, status)); /* STLXR */
      uint32_t back = (loop - s->len) / 4; // unsigned wrap, then keep imm19
      risc_word(s, 0x35000000 | (back & 0x7ffff) << 5 | status);
    }
  } else if (width >= 4) {
    unsigned funct = op == AIR_AND ? 12 : op == AIR_OR ? 8 : op == AIR_XOR ? 4 : 0;
    if (op == AIR_SUB) risc_bin(s, AIR_SUB, val, 0, val);
    risc_word(s, rv_r(funct << 27 | 3 << 25 | (width == 8 ? 3u : 2u) << 12 | 0x2f,
                      old, addr, val));
  } else {
    unsigned shift = l->int_ret, mask = shift + 1;
    risc_stack(l, 0, shift, l->saved + 16, 0);
    risc_stack(l, 0, mask, l->saved + 24, 0);
    risc_word(s, rv_i(0x7013, shift, addr, 3));
    risc_shift(s, AIR_SHL, shift, shift, 3);
    risc_word(s, rv_i(0x7013, addr, addr, -4));
    risc_imm(s, mask, width == 1 ? 255 : 65535);
    risc_bin(s, AIR_SHL, mask, mask, shift);
    unsigned loop = s->len;
    risc_word(s, rv_r(0x1400202f, old, addr, 0)); /* LR.W.AQ */
    risc_bin(s, AIR_SHR, updated, old, shift);
    risc_bin(s, op, updated, updated, val);
    risc_bin(s, AIR_SHL, updated, updated, shift);
    risc_bin(s, AIR_XOR, updated, updated, old);
    risc_bin(s, AIR_AND, updated, updated, mask);
    risc_bin(s, AIR_XOR, updated, updated, old);
    risc_word(s, rv_r(0x1a00202f, status, addr, updated)); /* SC.W.RL */
    risc_word(s, rv_branch(status, 1, (int)loop - (int)s->len));
    risc_bin(s, AIR_SHR, old, old, shift);
    risc_stack(l, 1, shift, l->saved + 16, 0);
    risc_stack(l, 1, mask, l->saved + 24, 0);
  }
  risc_mov(s, addr, old);
}

/* Strong CAS retries only when the conditional store loses its reservation.
 * The mismatch path still performs an ordered read and returns it. */
static void risc_cas(RiscLayout *l, unsigned width) {
  AirRiscCode *s=l->s;
  unsigned addr=l->t0, expect=l->t1, value=l->t2, old=l->t3, tmp=l->tmp;
  if (!s->rv) {
    unsigned size=width==8?3:width==4?2:width==2?1:0;
    if (width<8) risc_ext(s,expect,expect,width,0);
    if (l->f->target_features & AIR_FEATURE_ARM_LSE) {
      /* ARMv8.1+ LSE single-instruction CASAL: overwrites expect with old value. */
      risc_word(s, 0x08e0fc00u | (size << 30) | (expect << 16) | (addr << 5) | value);
      risc_mov(s, old, expect);
    } else {
      risc_word(s,0xd5033bbf); /* dmb ish */
      unsigned loop=s->len;
      risc_word(s,arm_r(0x085ffc00 | size<<30,old,addr,0)); /* ldaxr */
      risc_skip_cmp(s,old,expect,AIR_CC_EQ,2);
      risc_word(s,arm_r(0x0800fc00 | size<<30,value,addr,tmp)); /* stlxr */
      uint32_t back=(loop-s->len)/4;
      risc_word(s,0x35000000 | ((back&0x7ffff)<<5) | tmp);
      risc_word(s,0xd5033f5f); /* clrex on the mismatch path */
      risc_word(s,0xd5033bbf); /* dmb ish */
    }
  } else {
    risc_word(s,0x0330000f); /* fence rw,rw */
    if (width>=4) {
      if (width==4) risc_ext(s,expect,expect,4,1); /* lr.w sign-extends */
      unsigned lane=(width==8?3u:2u)<<12, loop=s->len;
      risc_word(s,rv_r(0x1400002f|lane,old,addr,0)); /* lr.aq */
      risc_skip_cmp(s,old,expect,AIR_CC_EQ,2);
      risc_word(s,rv_r(0x1a00002f|lane,tmp,addr,value)); /* sc.rl */
      risc_word(s,rv_branch(tmp,1,(int)loop-(int)s->len));
    } else {
      unsigned shift=l->int_ret, mask=shift+1;
      risc_stack(l,0,shift,l->saved+16,0);
      risc_stack(l,0,mask,l->saved+24,0);
      risc_ext(s,expect,expect,width,0);
      risc_ext(s,value,value,width,0);
      risc_word(s,rv_i(0x7013,shift,addr,3));
      risc_shift(s,AIR_SHL,shift,shift,3);
      risc_word(s,rv_i(0x7013,addr,addr,-4));
      risc_imm(s,mask,width==1?255:65535);
      risc_bin(s,AIR_SHL,mask,mask,shift);
      risc_bin(s,AIR_SHL,expect,expect,shift);
      risc_bin(s,AIR_SHL,value,value,shift);
      unsigned loop=s->len;
      risc_word(s,rv_r(0x1400202f,old,addr,0)); /* lr.w.aq */
      risc_bin(s,AIR_AND,tmp,old,mask);
      risc_skip_cmp(s,tmp,expect,AIR_CC_EQ,5);
      risc_bin(s,AIR_XOR,tmp,old,value);
      risc_bin(s,AIR_AND,tmp,tmp,mask);
      risc_bin(s,AIR_XOR,tmp,tmp,old);
      risc_word(s,rv_r(0x1a00202f,tmp,addr,tmp)); /* sc.w.rl */
      risc_word(s,rv_branch(tmp,1,(int)loop-(int)s->len));
      risc_bin(s,AIR_SHR,old,old,shift);
      risc_stack(l,1,shift,l->saved+16,0);
      risc_stack(l,1,mask,l->saved+24,0);
    }
    risc_word(s,0x0330000f); /* fence rw,rw */
  }
  if (width<8) risc_ext(s,addr,old,width,0);
  else risc_mov(s,addr,old);
}

static void risc_bitop(RiscLayout *l, unsigned op, int lock) {
  AirRiscCode *s = l->s;
  unsigned addr = l->t0, bit = l->t1, z = l->t2, w = l->t3;
  /* Address the containing byte, then use the low three bits as its lane. */
  risc_shift(s, AIR_SAR, z, bit, 3);
  risc_bin(s, AIR_ADD, addr, addr, z);
  risc_imm(s, z, 7);
  risc_bin(s, AIR_AND, bit, bit, z);
  risc_imm(s, z, 1);
  risc_bin(s, AIR_SHL, bit, z, bit);
  if (op == 0 || !lock) {
    risc_mem(s, 1, z, addr, 0, 1, 0, 0, l->tmp);
    if (op) {
      AirOp bin = op == 1 ? AIR_OR : op == 2 ? AIR_AND : AIR_XOR;
      if (op == 2) {
        risc_imm(s, w, UINT64_MAX);
        risc_bin(s, AIR_XOR, w, w, bit);
        risc_bin(s, bin, w, z, w);
      } else {
        risc_bin(s, bin, w, z, bit);
      }
      risc_mem(s, 0, w, addr, 0, 1, 0, 0, l->tmp);
    }
    risc_mov(s, addr, z);
  } else {
    if (op == 2) {
      risc_imm(s, z, UINT64_MAX);
      risc_bin(s, AIR_XOR, bit, bit, z);
    }
    risc_rmw(l, op == 1 ? AIR_OR : op == 2 ? AIR_AND : AIR_XOR, 1);
    if (op == 2) {
      risc_imm(s, z, UINT64_MAX);
      risc_bin(s, AIR_XOR, bit, bit, z);
    }
  }
  risc_bin(s, AIR_AND, addr, addr, bit);
  risc_icmp(s, addr, addr, risc_zero(s), AIR_CC_NE);
}

static int risc_copy_small(RiscLayout *l, unsigned size) {
  AirRiscCode *s = l->s;
  unsigned dst = l->t0, src = l->t1, tmp = l->t2;
  risc_icmp(s, tmp, dst, src, AIR_CC_UGT);
  risc_skip(s, tmp, 1, s->rv ? 2 : 1);
  unsigned forward = s->len;
  risc_relative(s, l->tmp, 1);
  for (unsigned i = size; i-- > 0;) {
    risc_mem(s, 1, tmp, src, i, 1, 0, 0, l->tmp);
    risc_mem(s, 0, tmp, dst, i, 1, 0, 0, l->tmp);
  }
  unsigned done = s->len;
  risc_relative(s, l->tmp, 1);
  unsigned start = s->len;
  for (unsigned i = 0; i < size; i++) {
    risc_mem(s, 1, tmp, src, i, 1, 0, 0, l->tmp);
    risc_mem(s, 0, tmp, dst, i, 1, 0, 0, l->tmp);
  }
  return !s->failed &&
         risc_patch_relative(s->bytes + forward, s->rv, start - forward) &&
         risc_patch_relative(s->bytes + done, s->rv, s->len - done);
}

static unsigned risc_operand(RiscLayout *l, unsigned id, unsigned scratch) {
  if (l->a->reg[id] >= 0 && l->f->v[id].type != AIR_F64)
    return (unsigned)l->a->reg[id];
  if (l->f->v[id].op == AIR_IMM && !l->f->v[id].imm)
    return risc_zero(l->s);
  risc_read(l, id, scratch);
  return scratch;
}

static int risc_bin_imm_width(AirRiscCode *s, AirOp op, unsigned dst, unsigned src,
                              uint64_t imm, unsigned scratch, int is32,
                              uint32_t target_features) {
  if (op == AIR_SHL || op == AIR_SHR || op == AIR_SAR) {
    if (is32) {
      risc_shift_width(s, op, dst, src, (unsigned)imm & 31u, 1);
      return 1;
    }
    unsigned count = imm & 63;
    if (risc_shift_immediate(s, imm)) risc_shift(s, op, dst, src, count);
    else risc_mov(s, dst, src);
    return 1;
  }
  if (s->rv && op == AIR_MUL && risc_rv64_mul_short(imm)) {
    unsigned sh = imm == 3 ? 1 : imm == 5 ? 2 : 3;
    if (!is32 && (target_features & AIR_FEATURE_RV_ZBA)) {
      uint32_t f3 = sh == 1 ? 2u : sh == 2 ? 4u : 6u;
      risc_word(s, 0x20000033u | (src << 20) | (src << 15) | (f3 << 12) | (dst << 7));
      return 1;
    }
    if (dst != src) {
      risc_shift_width(s, AIR_SHL, dst, src, sh, is32);
      risc_bin_width(s, AIR_ADD, dst, dst, src, is32);
      return 1;
    }
    if (scratch != src && scratch != dst) {
      risc_shift_width(s, AIR_SHL, scratch, src, sh, is32);
      risc_bin_width(s, AIR_ADD, dst, src, scratch, is32);
      return 1;
    }
  }
  if (!s->rv) {
    if (dst == 31 || src == 31) return 0;
    if (op == AIR_ADD || op == AIR_SUB) {
      int sub = op == AIR_SUB;
      uint64_t mag = is32 ? (imm & UINT32_MAX) : imm;
      if (is32) {
        if ((int32_t)mag < 0 && (uint32_t)(0u - (uint32_t)mag) < (4096u << 12)) {
          sub = !sub;
          mag = (uint32_t)(0u - (uint32_t)mag);
        }
      } else if ((int64_t)imm < 0 && (uint64_t)(0 - imm) < (4096ULL << 12)) {
        sub = !sub;
        mag = 0 - imm;
      }
      uint32_t base = is32 ? (sub ? 0x51000000u : 0x11000000u)
                           : (sub ? 0xd1000000u : 0x91000000u);
      if (!risc_a64_add_sub_immediate(mag)) return 0;
      if (mag < 4096) {
        risc_word(s, base | ((uint32_t)mag << 10) | (src << 5) | dst);
        return 1;
      }
      risc_word(s, (base | 0x00400000u) | ((uint32_t)(mag >> 12) << 10) | (src << 5) | dst);
      return 1;
    }
    if (op == AIR_AND || op == AIR_OR || op == AIR_XOR) {
      if (is32) {
        uint32_t m32 = (uint32_t)imm;
        if (m32 == 0u) {
          if (op == AIR_AND) risc_mov_w(s, dst, 31);
          else risc_mov_w(s, dst, src);
          return 1;
        }
        if (m32 == UINT32_MAX) {
          if (op == AIR_AND) risc_mov_w(s, dst, src);
          else if (op == AIR_OR) risc_word(s, 0x12800000u | dst); /* movn wD, #0 */
          else risc_word(s, arm_shifted_reg(0x2a200000u, dst, 31, src, 0, 0)); /* orn wD, wzr, wS */
          return 1;
        }
        uint32_t enc = 0;
        if (!arm_encode_bitmask_width(m32, 32, &enc)) return 0;
        uint32_t base = op == AIR_AND ? 0x12000000u : op == AIR_OR ? 0x32000000u : 0x52000000u;
        risc_word(s, base | enc | (src << 5) | dst);
        return 1;
      }
      uint32_t enc = 0;
      if (!risc_a64_logic_immediate(imm)) return 0;
      (void)arm_encode_bitmask(imm, &enc);
      uint32_t base = op == AIR_AND ? 0x92000000u : op == AIR_OR ? 0xb2000000u : 0xd2000000u;
      risc_word(s, base | enc | (src << 5) | dst);
      return 1;
    }
    return 0;
  }
  if (is32) {
    if (op == AIR_ADD || op == AIR_SUB) {
      int64_t simm = (int64_t)(int32_t)(op == AIR_SUB ? (uint32_t)(0u - (uint32_t)imm)
                                                      : (uint32_t)imm);
      if (simm < -2048 || simm > 2047) return 0;
      risc_word(s, rv_i(0x1b, dst, src, simm & 4095)); /* addiw */
      return 1;
    }
    if (op == AIR_AND || op == AIR_OR || op == AIR_XOR) {
      int64_t simm = (int64_t)(int32_t)imm;
      if (simm < -2048 || simm > 2047) return 0;
      uint32_t opcode = op == AIR_AND ? 0x7013u : op == AIR_OR ? 0x6013u : 0x4013u;
      risc_word(s, rv_i(opcode, dst, src, simm & 4095));
      return 1;
    }
    return 0;
  }
  if (op == AIR_SUB) imm = 0 - imm;
  if (op == AIR_ADD || op == AIR_SUB) {
    if (!risc_rv64_addi_offset(imm)) return 0;
  } else if (op == AIR_AND) {
    if (!risc_rv64_andi_mask(imm)) return 0;
  } else if (imm >= 2048 && imm < UINT64_MAX - 2047) return 0;
  uint32_t opcode;
  switch (op) {
  case AIR_ADD: case AIR_SUB: opcode = 0x13; break;
  case AIR_AND: opcode = 0x7013; break;
  case AIR_OR: opcode = 0x6013; break;
  case AIR_XOR: opcode = 0x4013; break;
  default: return 0;
  }
  risc_word(s, rv_i(opcode, dst, src, imm & 4095));
  return 1;
}

static int risc_bin_imm(AirRiscCode *s, AirOp op, unsigned dst, unsigned src,
                        uint64_t imm, unsigned scratch) {
  return risc_bin_imm_width(s, op, dst, src, imm, scratch, 0, 0);
}

static unsigned risc_vec_operand(RiscLayout *l, unsigned id, unsigned scratch);

/* Keep the indexed case out of the hot scalar dispatcher.
 * Supports integer (1/2/4/8B), scalar FP (f64 D-reg), and 128-bit NEON (Q-reg). */
static __attribute__((noinline)) void arm_emit_index(RiscLayout *l, const AirValue *v,
                                                      unsigned dst, int marker, int fp_reg) {
  const AirValue *address = &l->f->v[v->a];
  int is_vec = (v->op == AIR_V128_LOAD || v->op == AIR_V128_STORE);
  int load = (v->op == AIR_LOAD || v->op == AIR_V128_LOAD);
  unsigned lhs = marker == AIR_ARM_INDEX_LHS;
  unsigned base = risc_operand(l, lhs ? address->b : address->a, l->t0);
  unsigned ix = lhs ? address->a : address->b;
  int scaled = l->a->spill[ix] == AIR_ARM_INDEX_PART && l->f->v[ix].op == AIR_SHL;
  if (scaled) ix = l->f->v[ix].a;
  unsigned option = 3; /* LSL: use all 64 bits */
  if (l->a->spill[ix] == AIR_ARM_INDEX_PART) {
    option = l->f->v[ix].op == AIR_SEXT ? 6 : 2; /* SXTW / UXTW */
    ix = l->f->v[ix].a;
  }
  unsigned index = risc_operand(l, ix, l->t2);
  if (is_vec) {
    unsigned qreg = load ? dst : risc_vec_operand(l, v->b, 28u);
    uint32_t opc = load ? 3u : 2u;
    risc_word(l->s, 0x3c200800u | (opc << 22) | (index << 16) | (option << 13) |
              ((unsigned)scaled << 12) | (base << 5) | qreg);
    return;
  }
  unsigned width = (unsigned)v->aux & 15u;
  unsigned size = width == 8 ? 3 : width == 4 ? 2 : width == 2 ? 1 : 0;
  if (fp_reg) {
    unsigned reg = load ? dst : (unsigned)l->a->reg[v->b];
    uint32_t opc = load ? 1u : 0u;
    risc_word(l->s, 0x3c200800u | ((uint32_t)size << 30) | (opc << 22) |
              (index << 16) | (option << 13) | ((unsigned)scaled << 12) | (base << 5) | reg);
    return;
  }
  unsigned reg = load ? dst : risc_operand(l, v->b, l->t1);
  unsigned opc = !load ? 0
               : (load && risc_is_int32(v->type)) ? ((v->aux & 16) && size < 2 ? 3 : 1)
               : (v->aux & 16) && size < 3 ? 2 : 1;
  risc_word(l->s, 0x38200800u | (uint32_t)size << 30 | opc << 22 |
            index << 16 | option << 13 | (unsigned)scaled << 12 | base << 5 | reg);
}

static int risc_ext_is_redundant(const AirFunction *f, int rv, const AirValue *v) {
  const AirValue *src = &f->v[v->a];
  int want_sign = (v->op == AIR_SEXT);
  unsigned bytes = (unsigned)v->aux;
  if (src->op == AIR_ICMP || src->op == AIR_FCMP || src->op == AIR_ZERO)
    return 1;
  if (src->op == AIR_LOAD && !(src->aux & 32)) {
    unsigned lw = (unsigned)src->aux & 15u;
    int a64_w = !rv && risc_is_int32(src->type);
    int orig_s = (src->aux & 16) != 0;
    int ls = a64_w ? 0 : (orig_s || (rv && risc_is_int32(src->type) && lw == 4));
    if (lw && lw <= bytes) {
      if (!want_sign && !ls && !orig_s) return 1;
      if (want_sign && ls) return 1;
      if (want_sign && !ls && !orig_s && lw < bytes) return 1;
    }
  }
  if (src->op == AIR_ZEXT && (unsigned)src->aux <= bytes) {
    if (!want_sign || (unsigned)src->aux < bytes) return 1;
  }
  if (src->op == AIR_SEXT && want_sign && (unsigned)src->aux <= bytes)
    return 1;
  if (bytes == 4 && risc_is_int32(src->type)) {
    if (!rv && !want_sign) return 1; /* AArch64 32-bit ops already zero-extend. */
    if (rv && want_sign) return 1;   /* RV64 32-bit *w ops already sign-extend. */
  }
  return 0;
}

static void risc_emit_op32_fused(RiscLayout *l, const AirValue *src, unsigned dst) {
  AirRiscCode *s = l->s;
  if (src->op == AIR_NEG) {
    risc_bin_width(s, AIR_SUB, dst, risc_zero(s), risc_operand(l, src->a, l->t0), 1);
    return;
  }
  if (src->op == AIR_BNOT) {
    unsigned a = risc_operand(l, src->a, l->t0);
    risc_word(s, arm_shifted_reg(0x2a200000u, dst, 31, a, 0, 0));
    return;
  }
  unsigned lhs_id = src->a, rhs_id = src->b;
  if ((src->op == AIR_ADD || src->op == AIR_MUL || src->op == AIR_AND ||
       src->op == AIR_OR || src->op == AIR_XOR) &&
      l->f->v[lhs_id].op == AIR_IMM && l->f->v[rhs_id].op != AIR_IMM) {
    unsigned tmp = lhs_id; lhs_id = rhs_id; rhs_id = tmp;
  }
  unsigned a = risc_operand(l, lhs_id, l->t0);
  if (l->f->v[rhs_id].op != AIR_IMM || (a == 31 && !s->rv) ||
      !risc_bin_imm_width(s, src->op, dst, a, l->f->v[rhs_id].imm, l->tmp, 1,
                          l->f->target_features))
    risc_bin_width(s, src->op, dst, a, risc_operand(l, rhs_id, l->t1), 1);
}

/* Operations with independent source and destination fields can use allocated
 * registers directly. Keep the fixed scratch convention for multi-step ops. */
static int risc_direct_value(RiscLayout *l, unsigned id) {
  const AirValue *v = &l->f->v[id];
  AirRiscCode *s = l->s;
  int fp_dst = l->a->reg[id] >= 0 && v->type == AIR_F64;
  unsigned dst = l->a->reg[id] >= 0 && !fp_dst ? (unsigned)l->a->reg[id] : l->t0;
  unsigned a;
  switch (v->op) {
  case AIR_FRAME_ADDR:
    /* Rematerialize spilled AIR_FRAME_ADDR in risc_read() via 1-cycle
     * add dst, sp, #imm rather than spilling and reloading a stack slot. */
    if (l->a->reg[id] >= 0 && l->a->spill[id] != AIR_FRAME_FOLDED)
      risc_addr(s, dst, l->sp, (int64_t)l->frame + (int64_t)v->imm, l->tmp);
    return 1;
  case AIR_LOAD: case AIR_STORE: {
    const AirValue *address = &l->f->v[v->a];
    int frame = address->op == AIR_FRAME_ADDR;
    int load = v->op == AIR_LOAD;
    /* This remains a real memory access even if a future frame-slot
     * analysis can promote other non-overlapping slots in this function. */
    if (frame && !air_mem_is_volatile(v)) {
      for (unsigned i = 0; i < l->nframe_regs; i++) {
        const RiscFrameReg *slot = &l->frame_regs[i];
        if (slot->offset != (int64_t)address->imm) continue;
        if (slot->fp) {
          if (load) {
            if (fp_dst)
              risc_fmov(s, (unsigned)l->a->reg[id], slot->reg);
            else if (l->a->spill[id] >= 0)
              risc_stack(l, 0, slot->reg, l->spill + (unsigned)l->a->spill[id] * 8, 1);
          } else if (l->f->v[v->b].type == AIR_F64 && l->a->reg[v->b] >= 0) {
            risc_fmov(s, slot->reg, (unsigned)l->a->reg[v->b]);
          } else {
            risc_read(l, v->b, l->t1);
            risc_fp(s, AIR_BITCAST_I2F, slot->reg, l->t1, 0);
          }
        } else if (load) {
          risc_result(l, id, slot->reg);
        } else {
          risc_read(l, v->b, slot->reg);
        }
        return 1;
      }
    }
    if (!s->rv && address->op == AIR_ADD) {
      int marker = l->a->spill[v->a];
      if (marker == AIR_ARM_INDEX_LHS || marker == AIR_ARM_INDEX_RHS) {
        int fp = load ? fp_dst : (v->aux & 32) &&
                                 l->f->v[v->b].type == AIR_F64 && l->a->reg[v->b] >= 0;
        unsigned idst = fp ? (unsigned)l->a->reg[load ? id : v->b] : dst;
        arm_emit_index(l, v, idst, marker, fp);
        if (!load || fp) return 1;
        break;
      }
    }
    /* AArch64 register 31 is SP in a memory base field, not zero. */
    unsigned base = l->sp;
    int64_t off = frame ? (int64_t)l->frame + (int64_t)address->imm : 0;
    if (!frame) {
      if (address->op == AIR_ADD && l->a->spill[v->a] == AIR_RISC_DISP_ADDR) {
        int rhs_imm = l->f->v[address->b].op == AIR_IMM;
        unsigned base_id = rhs_imm ? address->a : address->b;
        unsigned imm_id = rhs_imm ? address->b : address->a;
        base = risc_operand(l, base_id, l->t0);
        off = (int64_t)l->f->v[imm_id].imm;
      } else if (!s->rv && address->op == AIR_IMM && !address->imm) {
        risc_read(l, v->a, l->t0);
        base = l->t0;
      } else {
        base = risc_operand(l, v->a, l->t0);
      }
    }
    int fp = load ? fp_dst : (v->aux & 32) &&
                             l->f->v[v->b].type == AIR_F64 && l->a->reg[v->b] >= 0;
    unsigned reg = fp ? (unsigned)l->a->reg[load ? id : v->b]
                      : load ? dst : risc_operand(l, v->b, l->t1);
    unsigned width = (unsigned)v->aux & 15u;
    int sign;
    if (load && !s->rv && !fp && risc_is_int32(v->type)) {
      /* Maintain AArch64 32-bit zero-extension invariant: 4B loads use LDR wD,
       * signed 1B/2B loads use LDRSB/LDRSH wD (sign=2). */
      sign = (width < 4 && (v->aux & 16)) ? 2 : 0;
    } else {
      sign = (v->aux & 16) != 0 ||
             (load && s->rv && !fp && width == 4 && risc_is_int32(v->type));
    }
    int can_pair = !air_mem_is_volatile(v);
    if (can_pair) s->pair_allow = 1;
    risc_mem(s, load, reg, base, off, width, fp, sign, l->tmp);
    s->pair_allow = 0;
    if (!can_pair) s->pair_fence = s->len;
    if (!load || fp) return 1;
    break;
  }
  case AIR_ARG:
    if (v->imm < 32 && (l->arg_live_mask & (1u << v->imm))) {
      if (l->arg_live_fp[v->imm])
        risc_fp_width(s, AIR_BITCAST_F2I, dst, l->arg_live_reg[v->imm], 0, v->type == AIR_F32);
      else if (!s->rv && risc_is_int32(v->type))
        risc_mov_w(s, dst, l->arg_live_reg[v->imm]);
      else
        risc_mov(s, dst, l->arg_live_reg[v->imm]);
      break;
    }
    return 0;
  case AIR_VGET:
    if (l->a->var_reg && v->imm < l->f->nvars && l->a->var_reg[v->imm] >= 0) {
      unsigned vreg = (unsigned)l->a->var_reg[v->imm];
      if (l->f->vars[v->imm].type == AIR_F64)
        risc_fp_width(s, AIR_BITCAST_F2I, dst, vreg, 0, v->type == AIR_F32);
      else
        risc_mov(s, dst, vreg);
      break;
    }
    return 0;
  case AIR_VSET:
    if (l->a->var_reg && v->imm < l->f->nvars && l->a->var_reg[v->imm] >= 0 &&
        l->f->vars[v->imm].type != AIR_F64) {
      risc_read(l, v->a, (unsigned)l->a->var_reg[v->imm]);
      return 1;
    }
    return 0;
  case AIR_COPY: {
    AirType st = l->f->v[v->a].type;
    int dst32 = risc_is_int32(v->type), src32 = risc_is_int32(st);
    if (dst32 && !src32 && air_int_width(st) == 64) {
      risc_mov_w(s, dst, risc_operand(l, v->a, l->t0));
    } else if (!dst32 && src32 && air_int_width(v->type) == 64) {
      a = risc_operand(l, v->a, l->t0);
      if (air_int_signed(st)) {
        if (s->rv) risc_mov(s, dst, a);
        else risc_sext_w(s, dst, a);
      } else {
        if (!s->rv) risc_mov(s, dst, a);
        else risc_zext_w(s, dst, a, l->f->target_features);
      }
    } else {
      risc_read(l, v->a, dst);
    }
    break;
  }
  case AIR_BITCAST_F2I:
    risc_read(l, v->a, dst);
    break;
  case AIR_NEG:
    risc_bin_width(s, AIR_SUB, dst, risc_zero(s), risc_operand(l, v->a, l->t0),
                   risc_is_int32(v->type));
    break;
  case AIR_BNOT:
    a = risc_operand(l, v->a, l->t0);
    if (s->rv)
      risc_word(s, rv_i(0x4013, dst, a, 0xfffu)); /* xori dst, a, -1 */
    else
      risc_word(s, arm_shifted_reg(risc_is_int32(v->type) ? 0x2a200000u : 0xaa200000u,
                                   dst, 31, a, 0, 0)); /* orn dst, zr, a */
    break;
  case AIR_SEXT: case AIR_ZEXT:
    if (l->a->spill[v->a] == AIR_OP32_EXT_FUSED) {
      risc_emit_op32_fused(l, &l->f->v[v->a], dst);
      break;
    }
    a = risc_operand(l, v->a, l->t0);
    if (risc_ext_is_redundant(l->f, s->rv, v))
      risc_mov(s, dst, a);
    else if (s->rv && v->op == AIR_SEXT && v->aux == 4)
      risc_sext_w(s, dst, a);
    else if (s->rv && v->op == AIR_ZEXT && v->aux == 4)
      risc_zext_w(s, dst, a, l->f->target_features);
    else if (!s->rv && v->op == AIR_ZEXT && v->aux == 4)
      risc_mov_w(s, dst, a);
    else if (s->rv && (l->f->target_features & AIR_FEATURE_RV_ZBB) &&
             v->op == AIR_SEXT && (v->aux == 1 || v->aux == 2))
      risc_word(s, (v->aux == 1 ? 0x60401013u : 0x60501013u) | (a << 15) | (dst << 7)); /* sext.b/h */
    else if (s->rv && (l->f->target_features & AIR_FEATURE_RV_ZBB) &&
             v->op == AIR_ZEXT && v->aux == 2)
      risc_word(s, 0x0800403bu | (a << 15) | (dst << 7)); /* zext.h */
    else
      risc_ext(s, dst, a, (unsigned)v->aux, v->op == AIR_SEXT);
    break;
  case AIR_ADD: case AIR_SUB: case AIR_MUL: case AIR_UMULHI: case AIR_AND: case AIR_OR:
  case AIR_XOR: case AIR_SHL: case AIR_SHR: case AIR_SAR: {
    int is32 = risc_is_int32(v->type);
    if (s->rv && is32 && v->op == AIR_UMULHI) return 0;
    if (!s->rv && v->op == AIR_SUB && l->a->spill[v->b] == AIR_MSUB_FUSED) {
      const AirValue *m = &l->f->v[v->b];
      unsigned ra = risc_operand(l, v->a, l->t0);
      unsigned rn = risc_operand(l, m->a, l->t1);
      unsigned rm = risc_operand(l, m->b, l->t2);
      risc_word(s, arm_r(is32 ? 0x1b008000u : 0x9b008000u, dst, rn, rm) | (ra << 10));
      break;
    }
    if (!s->rv && v->op == AIR_ADD &&
        (l->a->spill[v->a] == AIR_MADD_FUSED || l->a->spill[v->b] == AIR_MADD_FUSED)) {
      int lhs_m = (l->a->spill[v->a] == AIR_MADD_FUSED);
      const AirValue *m = &l->f->v[lhs_m ? v->a : v->b];
      unsigned ra = risc_operand(l, lhs_m ? v->b : v->a, l->t0);
      unsigned rn = risc_operand(l, m->a, l->t1);
      unsigned rm = risc_operand(l, m->b, l->t2);
      risc_word(s, arm_r(is32 ? 0x1b000000u : 0x9b000000u, dst, rn, rm) | (ra << 10));
      break;
    }
    if (s->rv && v->op == AIR_ADD &&
        (l->a->spill[v->a] == AIR_RV_ZBA_FUSED || l->a->spill[v->b] == AIR_RV_ZBA_FUSED)) {
      int lhs_sh = (l->a->spill[v->a] == AIR_RV_ZBA_FUSED);
      const AirValue *sh = &l->f->v[lhs_sh ? v->a : v->b];
      unsigned other_id = lhs_sh ? v->b : v->a;
      unsigned amt = (unsigned)l->f->v[sh->b].imm; /* 1, 2, or 3 */
      int uw = (l->a->spill[sh->a] == AIR_RV_ZBA_UW_PART);
      unsigned rs1 = risc_operand(l, uw ? l->f->v[sh->a].a : sh->a, l->t0);
      unsigned rs2 = risc_operand(l, other_id, l->t1);
      uint32_t f3 = amt == 1 ? 2u : amt == 2 ? 4u : 6u; /* sh1add/sh2add/sh3add(.uw) */
      risc_word(s, (uw ? 0x2000003bu : 0x20000033u) |
                   (rs2 << 20) | (rs1 << 15) | (f3 << 12) | (dst << 7));
      break;
    }
    if (s->rv && v->op == AIR_SHL && l->a->spill[v->a] == AIR_RV_SLLI_UW_PART) {
      unsigned rs1 = risc_operand(l, l->f->v[v->a].a, l->t0);
      unsigned shamt = (unsigned)l->f->v[v->b].imm & 63u;
      risc_word(s, 0x0800101bu | (shamt << 20) | (rs1 << 15) | (dst << 7)); /* slli.uw */
      break;
    }
    if (v->op == AIR_OR && l->a->spill[v->a] == AIR_RISC_ROR_PART &&
        l->a->spill[v->b] == AIR_RISC_ROR_PART) {
      const AirValue *shr = l->f->v[v->a].op == AIR_SHR ? &l->f->v[v->a] : &l->f->v[v->b];
      unsigned rx = risc_operand(l, shr->a, l->t0);
      unsigned rot = (unsigned)l->f->v[shr->b].imm & (is32 ? 31u : 63u);
      if (s->rv)
        risc_word(s, (is32 ? 0x6000501bu : 0x60005013u) | (rot << 20) | (rx << 15) | (dst << 7));
      else
        risc_word(s, (is32 ? 0x13800000u : 0x93c00000u) |
                     (rx << 16) | (rot << 10) | (rx << 5) | dst);
      break;
    }
    if ((v->op == AIR_AND || v->op == AIR_OR || v->op == AIR_XOR) &&
        (l->a->spill[v->a] == AIR_RISC_BNOT_PART || l->a->spill[v->b] == AIR_RISC_BNOT_PART)) {
      int lhs_n = (l->a->spill[v->a] == AIR_RISC_BNOT_PART);
      unsigned rs1 = risc_operand(l, lhs_n ? v->b : v->a, l->t0);
      unsigned rs2 = risc_operand(l, l->f->v[lhs_n ? v->a : v->b].a, l->t1);
      if (s->rv) {
        uint32_t opw = v->op == AIR_AND ? 0x40007033u
                     : v->op == AIR_OR  ? 0x40006033u : 0x40004033u; /* andn/orn/xnor */
        risc_word(s, rv_r(opw, dst, rs1, rs2));
      } else {
        uint32_t opw = is32
            ? (v->op == AIR_AND ? 0x0a200000u : v->op == AIR_OR ? 0x2a200000u : 0x4a200000u)
            : (v->op == AIR_AND ? 0x8a200000u : v->op == AIR_OR ? 0xaa200000u : 0xca200000u);
        risc_word(s, arm_r(opw, dst, rs1, rs2)); /* bic/orn/eon */
      }
      break;
    }
    a = risc_operand(l, v->a, l->t0);
    if (l->f->v[v->b].op != AIR_IMM || (a == 31 && !s->rv) ||
        !risc_bin_imm_width(s, v->op, dst, a, l->f->v[v->b].imm, l->tmp, is32,
                            l->f->target_features))
      risc_bin_width(s, v->op, dst, a, risc_operand(l, v->b, l->t1), is32);
    break;
  }
  case AIR_WORD_BUILTIN: {
    AirWordBuiltinKind kind=air_word_builtin_kind(v->aux);
    if(kind==AIR_WORD_OP_POPCNT||air_word_builtin_requires_bmi(v->aux))return 0;
    if(s->rv && !(l->f->target_features & AIR_FEATURE_RV_ZBB))return 0;
    unsigned w=air_word_builtin_bytes(v->aux);
    if(w!=4&&w!=8)return 0;
    int is32=w==4;
    a=risc_operand(l,v->a,l->t0);
    if(kind==AIR_WORD_OP_CTZ){
      if (s->rv) {
        risc_word(s, (is32 ? 0x6010101bu : 0x60101013u) | (a << 15) | (dst << 7)); /* ctzw/ctz */
      } else {
        risc_word(s, (is32 ? 0x5ac00000u : 0xdac00000u) | (a << 5) | dst);   /* rbit */
        risc_word(s, (is32 ? 0x5ac01000u : 0xdac01000u) | (dst << 5) | dst); /* clz */
      }
    }else if(kind==AIR_WORD_OP_BSR){
      if (s->rv) {
        risc_word(s, (is32 ? 0x6000101bu : 0x60001013u) | (a << 15) | (dst << 7)); /* clzw/clz */
        risc_word(s, rv_i(0x4013, dst, dst, is32 ? 31 : 63));                      /* xori */
      } else {
        uint32_t enc = 0;
        (void)arm_encode_bitmask_width(is32 ? 31u : 63u, is32 ? 32u : 64u, &enc);
        risc_word(s, (is32 ? 0x5ac01000u : 0xdac01000u) | (a << 5) | dst); /* clz */
        risc_word(s, (is32 ? 0x52000000u : 0xd2000000u) | enc | (dst << 5) | dst); /* eor */
      }
    }else if(kind==AIR_WORD_OP_ROR){
      unsigned cnt=air_word_builtin_count(v->aux);
      if (!cnt) {
        if (is32) risc_mov_w(s, dst, a);
        else risc_mov(s, dst, a);
      } else if (s->rv) {
        risc_word(s, (is32 ? 0x6000501bu : 0x60005013u) | (cnt << 20) | (a << 15) | (dst << 7));
      } else {
        risc_word(s, (is32 ? 0x13800000u : 0x93c00000u) |
                     (a << 16) | (cnt << 10) | (a << 5) | dst);
      }
    }else return 0;
    break;
  }
  case AIR_SMOD:
  case AIR_UMOD:
    if (!s->rv || !air_rem_is_nontrapping(l->f, v)) return 0;
    a = risc_operand(l, v->a, l->t0);
    risc_bin_width(s, v->op, dst, a, risc_operand(l, v->b, l->t1), risc_is_int32(v->type));
    break;
  case AIR_ICMP: {
    const AirValue *left = &l->f->v[v->a], *right = &l->f->v[v->b];
    int cmp32 = risc_is_int32(left->type) && risc_is_int32(right->type);
    uint64_t limm = cmp32 ? (left->imm & UINT32_MAX) : left->imm;
    uint64_t rimm = cmp32 ? (right->imm & UINT32_MAX) : right->imm;
    if (!s->rv && left->op == AIR_IMM && right->op != AIR_IMM && risc_a64_cmp_imm(limm)) {
      unsigned rb = risc_operand(l, v->b, l->t1);
      if (arm_cmp_imm_w(s, dst, rb, limm, risc_swap_cc((AirCc)v->aux), cmp32))
        break;
    }
    a = risc_operand(l, v->a, l->t0);
    if (v->aux == AIR_CC_NE && right->op == AIR_IMM && !right->imm &&
        (left->op == AIR_ICMP || left->op == AIR_FCMP || left->op == AIR_ZERO))
      risc_mov(s, dst, a);
    else if (!s->rv && right->op == AIR_IMM && risc_a64_cmp_imm(rimm) &&
             arm_cmp_imm_w(s, dst, a, rimm, (AirCc)v->aux, cmp32))
      ;
    else
      risc_icmp_width(s, dst, a, risc_operand(l, v->b, l->t1), (AirCc)v->aux, cmp32);
    break;
  }
  case AIR_SELECT:
    if (s->rv || v->type == AIR_F64) return 0;
    {
      int is32 = risc_is_int32(v->type);
      int cond32 = risc_is_int32(l->f->v[v->a].type);
      unsigned cond = risc_operand(l, v->a, l->t0);
      unsigned tv = risc_operand(l, v->b, l->t1);
      unsigned fv = risc_operand(l, v->c, l->t2);
      if (cond == 31) {
        if (is32) risc_mov_w(s, dst, fv);
        else risc_mov(s, dst, fv);
      } else {
        risc_word(s, (cond32 ? 0x7100001fu : 0xf100001fu) | (cond << 5)); /* cmp cond, #0 */
        risc_word(s, (is32 ? 0x1a801000u : 0x9a801000u) | (fv << 16) | (tv << 5) | dst); /* csel */
      }
    }
    break;
  case AIR_ZERO:
    risc_icmp_width(s, dst, risc_operand(l, v->a, l->t0), risc_zero(s), AIR_CC_EQ,
                    risc_is_int32(l->f->v[v->a].type));
    break;
  default:
    return 0;
  }
  if (fp_dst || l->a->spill[id] >= 0) risc_result(l, id, dst);
  return 1;
}

static unsigned risc_float_operand(RiscLayout *l, unsigned id, unsigned scratch) {
  if (l->f->v[id].op == AIR_IMM && !l->f->v[id].imm) {
    risc_fp_width(l->s, AIR_BITCAST_I2F, scratch, risc_zero(l->s), 0,
                  l->f->v[id].type == AIR_F32);
    return scratch;
  }
  if (l->f->v[id].type == AIR_F32) {
    risc_read(l,id,l->t0);
    risc_fp_width(l->s,AIR_BITCAST_I2F,scratch,l->t0,0,1);
    return scratch;
  }
  if (l->f->v[id].type == AIR_F64 && l->a->reg[id] >= 0)
    return (unsigned)l->a->reg[id];
  if (l->a->spill[id] >= 0) {
    risc_stack(l, 1, scratch, l->spill + (unsigned)l->a->spill[id] * 8, 1);
  } else {
    risc_read(l, id, l->t0);
    risc_fp(l->s, AIR_BITCAST_I2F, scratch, l->t0, 0);
  }
  return scratch;
}

static void risc_float_result(RiscLayout *l, unsigned id, unsigned reg) {
  if (l->a->spill[id] >= 0)
    risc_stack(l, 0, reg, l->spill + (unsigned)l->a->spill[id] * 8, 1);
}

static int risc_float_value(RiscLayout *l, unsigned id) {
  const AirValue *v = &l->f->v[id];
  AirRiscCode *s = l->s;
  int single=v->type == AIR_F32;
  unsigned dst = !single && l->a->reg[id] >= 0 ? (unsigned)l->a->reg[id] : 28;
  switch (v->op) {
  case AIR_ARG:
    if (v->type == AIR_F64 && v->imm < 32 &&
        (l->arg_live_mask & (1u << v->imm)) && l->arg_live_fp[v->imm]) {
      risc_fmov(s, dst, l->arg_live_reg[v->imm]);
      break;
    }
    return 0;
  case AIR_VGET:
    if (v->type == AIR_F64 && l->a->var_reg && v->imm < l->f->nvars && l->a->var_reg[v->imm] >= 0) {
      unsigned vreg = (unsigned)l->a->var_reg[v->imm];
      if (l->f->vars[v->imm].type == AIR_F64)
        risc_fmov(s, dst, vreg);
      else
        risc_fp(s, AIR_BITCAST_I2F, dst, vreg, 0);
      break;
    }
    return 0;
  case AIR_VSET:
    if (l->a->var_reg && v->imm < l->f->nvars && l->a->var_reg[v->imm] >= 0 &&
        l->f->vars[v->imm].type == AIR_F64) {
      unsigned vreg = (unsigned)l->a->var_reg[v->imm];
      AirType srcty = l->f->v[v->a].type;
      if (srcty == AIR_F64) {
        unsigned src = risc_float_operand(l, v->a, vreg);
        risc_fmov(s, vreg, src);
      } else {
        /* AIR_F32 operands reside in the low 32 bits of a GPR; bitcast by source width
         * so we never fall through to the spilled stack-slot path when var_reg >= 0. */
        risc_fp_width(s, AIR_BITCAST_I2F, vreg, risc_operand(l, v->a, l->t0), 0, srcty == AIR_F32);
      }
      return 1;
    }
    return 0;
  case AIR_I2F: case AIR_U2F:
    risc_fp_i2f_width(s, v->op, dst, risc_operand(l, v->a, l->t0), single,
                      risc_is_int32(l->f->v[v->a].type));
    break;
  case AIR_BITCAST_I2F:
    risc_fp_width(s, v->op, dst, risc_operand(l, v->a, l->t0), 0, single);
    break;
  case AIR_FADD: case AIR_FSUB: case AIR_FMUL: case AIR_FDIV:
  case AIR_FNEG: case AIR_FABS: case AIR_FSQRT: {
    unsigned a = risc_float_operand(l, v->a, 28);
    unsigned b = air_mode_arity(v->op, v->aux) == 2 ? risc_float_operand(l, v->b, 29) : 0;
    risc_fp_width(s, v->op, dst, a, b, single);
    break;
  }
  case AIR_FMA: {
    unsigned a = risc_float_operand(l, v->a, 28);
    unsigned b = risc_float_operand(l, v->b, 29);
    unsigned c = risc_float_operand(l, v->c, 30);
    /* f/v28..30 are scratch, disjoint from the allocator's live bank.
       AArch64 uses FPCR; RV64 uses the dynamic rounding field (111). */
    if (s->rv)
      risc_word(s, (c << 27) | (single ? 0u : (1u << 25)) |
                   (b << 20) | (a << 15) | (7u << 12) | (dst << 7) | 0x43u);
    else
      risc_word(s, (single ? 0x1f000000u : 0x1f400000u) |
                   (b << 16) | (c << 10) | (a << 5) | dst);
    break;
  }
  case AIR_FCONVERT:
    risc_fconvert(s,dst,risc_float_operand(l,v->a,28),single);
    break;
  case AIR_SELECT:
    if (v->type != AIR_F64) return 0;
    {
      unsigned cond = risc_operand(l, v->a, l->t0);
      unsigned tv = risc_float_operand(l, v->b, 28);
      unsigned fv = risc_float_operand(l, v->c, 29);
      if (s->rv) {
        if (dst == tv) {
          /* Stage in f30 when dst aliases tv so writing fv does not clobber tv. */
          unsigned ftmp = 30;
          risc_fmov(s, ftmp, fv);
          risc_skip(s, cond, 0, 1);
          risc_fmov(s, ftmp, tv);
          risc_fmov(s, dst, ftmp);
        } else {
          risc_fmov(s, dst, fv);
          risc_skip(s, cond, 0, 1);
          risc_fmov(s, dst, tv);
        }
      } else if (cond == 31) {
        risc_fmov(s, dst, fv);
      } else {
        risc_word(s, 0xf100001f | (cond << 5)); /* cmp cond, #0 */
        risc_word(s, 0x1e601c00 | (fv << 16) | (tv << 5) | dst); /* fcsel dst, tv, fv, ne */
      }
    }
    break;
  default:
    return 0;
  }
  if (single) {
    risc_fp_width(s,AIR_BITCAST_F2I,l->t0,dst,0,1);
    risc_result(l,id,l->t0);
  } else {
    risc_float_result(l, id, dst);
  }
  return 1;
}

/* ---- AArch64 Register-SSA NEON 128-bit Q-register emission ----
 * Uses Q16..Q23 for block-local SSA values, Q1..Q7/Q24..Q27/Q31 for leaf
 * AirVars, and Q28..Q30 as volatile scratch. Spills/homes are 16-byte aligned. */
static void risc_vec_stack(RiscLayout *l, int load, unsigned qreg, unsigned off) {
  AirRiscCode *s = l->s;
  uint32_t op = load ? 0x3dc00000u : 0x3d800000u; /* ldr/str qt, [xn, #imm12*16] */
  if ((off & 15u) == 0 && (off >> 4) < 4096u) {
    risc_word(s, op | ((off >> 4) << 10) | (l->sp << 5) | qreg);
  } else {
    risc_addr(s, l->tmp, l->sp, (int64_t)off, l->tmp);
    risc_word(s, op | (l->tmp << 5) | qreg);
  }
}

static void risc_vec_mov(AirRiscCode *s, unsigned dst, unsigned src) {
  if (dst != src)
    risc_word(s, 0x4ea01c00u | (src << 16) | (src << 5) | dst); /* orr vd.16b, vs, vs */
}

static unsigned risc_vec_operand(RiscLayout *l, unsigned id, unsigned scratch) {
  if (l->a->reg[id] >= 0) return (unsigned)l->a->reg[id];
  risc_vec_stack(l, 1, scratch, l->spill + (unsigned)l->a->spill[id] * 8);
  return scratch;
}

static void risc_vec_result(RiscLayout *l, unsigned id, unsigned reg) {
  if (l->a->spill[id] >= 0)
    risc_vec_stack(l, 0, reg, l->spill + (unsigned)l->a->spill[id] * 8);
}

static int risc_vec_value(RiscLayout *l, unsigned id) {
  const AirValue *v = &l->f->v[id];
  AirRiscCode *s = l->s;
  if (s->rv) return 0;
  unsigned dst = l->a->reg[id] >= 0 ? (unsigned)l->a->reg[id] : 28u;
  switch (v->op) {
  case AIR_VGET:
    if (v->type != AIR_SVEC) return 0;
    if (l->a->var_reg && v->imm < l->f->nvars && l->a->var_reg[v->imm] >= 0) {
      risc_vec_mov(s, dst, (unsigned)l->a->var_reg[v->imm]);
    } else {
      unsigned slot = l->a->var_slot ? (unsigned)l->a->var_slot[v->imm] : (unsigned)v->imm;
      risc_vec_stack(l, 1, dst, l->vars + slot * 8);
    }
    risc_vec_result(l, id, dst);
    return 1;
  case AIR_VSET:
    if (v->imm >= l->f->nvars || l->f->vars[v->imm].type != AIR_SVEC) return 0;
    if (l->a->var_reg && l->a->var_reg[v->imm] >= 0) {
      unsigned vreg = (unsigned)l->a->var_reg[v->imm];
      unsigned src = risc_vec_operand(l, v->a, vreg);
      risc_vec_mov(s, vreg, src);
    } else {
      unsigned slot = l->a->var_slot ? (unsigned)l->a->var_slot[v->imm] : (unsigned)v->imm;
      unsigned src = risc_vec_operand(l, v->a, 28u);
      risc_vec_stack(l, 0, src, l->vars + slot * 8);
    }
    return 1;
  case AIR_COPY:
    if (v->type != AIR_SVEC) return 0;
    {
      unsigned src = risc_vec_operand(l, v->a, dst);
      risc_vec_mov(s, dst, src);
      risc_vec_result(l, id, dst);
    }
    return 1;
  case AIR_V128_LOAD:
    if (air_val_vec_bytes(v) != 16u || (unsigned)v->aux > 6u) return 0;
    {
      const AirValue *addr = &l->f->v[v->a];
      int marker = l->a->spill[v->a];
      if (!v->aux && addr->op == AIR_ADD && (marker == AIR_ARM_INDEX_LHS || marker == AIR_ARM_INDEX_RHS)) {
        arm_emit_index(l, v, dst, marker, 1);
        risc_vec_result(l, id, dst);
        return 1;
      }
      unsigned ptr;
      int64_t off = 0;
      if (!v->aux && addr->op == AIR_ADD && marker == AIR_RISC_DISP_ADDR) {
        int rhs_imm = l->f->v[addr->b].op == AIR_IMM;
        unsigned base_id = rhs_imm ? addr->a : addr->b;
        unsigned imm_id  = rhs_imm ? addr->b : addr->a;
        ptr = risc_operand(l, base_id, l->t0);
        off = (int64_t)l->f->v[imm_id].imm;
      } else {
        ptr = risc_operand(l, v->a, l->t0);
      }
      if (!v->aux) {
        s->pair_allow = 1;
        if (!arm_try_pair_qmem(s, 1, dst, ptr, off)) {
          uint32_t imm12 = (uint32_t)(off >> 4) & 0xfffu;
          risc_word(s, 0x3dc00000u | (imm12 << 10) | (ptr << 5) | dst); /* ldr qd, [ptr, #imm12*16] */
        }
        s->pair_allow = 0;
      } else if (v->aux == 1 || v->aux == 4) {
        /* 4x i8/u8 -> 4x i32: ldr s_dst, [ptr]; {s,u}xtl.8h; {s,u}xtl.4s */
        uint32_t ubit = (v->aux == 4) ? 0x20000000u : 0u;
        risc_word(s, 0xbd400000u | (ptr << 5) | dst);
        risc_word(s, (0x0f08a400u | ubit) | (dst << 5) | dst);
        risc_word(s, (0x0f10a400u | ubit) | (dst << 5) | dst);
      } else if (v->aux == 2 || v->aux == 5) {
        /* 4x i16/u16 -> 4x i32: ldr d_dst, [ptr]; {s,u}xtl.4s */
        uint32_t ubit = (v->aux == 5) ? 0x20000000u : 0u;
        risc_word(s, 0xfd400000u | (ptr << 5) | dst);
        risc_word(s, (0x0f10a400u | ubit) | (dst << 5) | dst);
      } else {
        /* 2x i32/u32 -> 2x i64: ldr d_dst, [ptr]; {s,u}xtl.2d */
        uint32_t ubit = (v->aux == 6) ? 0x20000000u : 0u;
        risc_word(s, 0xfd400000u | (ptr << 5) | dst);
        risc_word(s, (0x0f20a400u | ubit) | (dst << 5) | dst);
      }
      risc_vec_result(l, id, dst);
    }
    return 1;
  case AIR_V128_STORE:
    if (air_val_vec_bytes(v) != 16u) return 0;
    {
      const AirValue *addr = &l->f->v[v->a];
      int marker = l->a->spill[v->a];
      if (addr->op == AIR_ADD && (marker == AIR_ARM_INDEX_LHS || marker == AIR_ARM_INDEX_RHS)) {
        arm_emit_index(l, v, 0, marker, 1);
        return 1;
      }
      unsigned ptr;
      int64_t off = 0;
      if (addr->op == AIR_ADD && marker == AIR_RISC_DISP_ADDR) {
        int rhs_imm = l->f->v[addr->b].op == AIR_IMM;
        unsigned base_id = rhs_imm ? addr->a : addr->b;
        unsigned imm_id  = rhs_imm ? addr->b : addr->a;
        ptr = risc_operand(l, base_id, l->t0);
        off = (int64_t)l->f->v[imm_id].imm;
      } else {
        ptr = risc_operand(l, v->a, l->t0);
      }
      unsigned src = risc_vec_operand(l, v->b, 28u);
      s->pair_allow = 1;
      if (!arm_try_pair_qmem(s, 0, src, ptr, off)) {
        uint32_t imm12 = (uint32_t)(off >> 4) & 0xfffu;
        risc_word(s, 0x3d800000u | (imm12 << 10) | (ptr << 5) | src); /* str qs, [ptr, #imm12*16] */
      }
      s->pair_allow = 0;
    }
    return 1;
  case AIR_V128_SPLAT_RR:
    if (air_val_vec_bytes(v) != 16u) return 0;
    {
      unsigned width = (unsigned)v->imm;
      AirType st = l->f->v[v->a].type;
      if (l->a->spill[v->a] == AIR_ARM_LD1R_FUSED) {
        unsigned ptr = risc_operand(l, l->f->v[v->a].a, l->t0);
        risc_word(s, 0x4d40cc00u | (ptr << 5) | dst); /* ld1r {vd.2d}, [ptr] */
      } else if (st == AIR_F64) {
        unsigned sa = risc_float_operand(l, v->a, 28u);
        risc_word(s, 0x4e080400u | (sa << 5) | dst); /* dup vd.2d, vs.d[0] */
      } else {
        /* Integer scalars and AIR_F32 (held in low 32b of GPR) splat via DUP (general). */
        unsigned sa = risc_operand(l, v->a, l->t0);
        risc_word(s, 0x4e000c00u | (width << 16) | (sa << 5) | dst);
      }
      risc_vec_result(l, id, dst);
    }
    return 1;
  case AIR_V128_LANE_RR:
    if (air_val_vec_bytes(v) != 16u) return 0;
    {
      unsigned lane = (unsigned)v->aux;
      unsigned width = (unsigned)(v->imm & 0xffu);
      unsigned sz = (unsigned)__builtin_ctz(width);
      int is_un = (lane == AIR_LANE_FSQRT || lane == AIR_LANE_I32_TO_F32 ||
                   lane == AIR_LANE_SHL || lane == AIR_LANE_SHR ||
                   lane == AIR_LANE_ROTL);
      unsigned va = risc_vec_operand(l, v->a, 28u);
      unsigned vb = is_un ? 0u : risc_vec_operand(l, v->b, 29u);
      if (lane == AIR_LANE_SHL || lane == AIR_LANE_SHR) {
        unsigned cnt = (unsigned)((v->imm >> 8) & 0xffu);
        if (cnt == 0u) {
          risc_vec_mov(s, dst, va);
        } else if (lane == AIR_LANE_SHL) {
          unsigned ih = width * 8u + cnt;
          risc_word(s, 0x4f005400u | (ih << 16) | (va << 5) | dst);
        } else {
          unsigned ih = width * 16u - cnt;
          risc_word(s, 0x6f000400u | (ih << 16) | (va << 5) | dst);
        }
        risc_vec_result(l, id, dst);
        return 1;
      }
      if (lane == AIR_LANE_ROTL) {
        unsigned cnt = (unsigned)((v->imm >> 8) & 0xffu);
        unsigned out = (dst == va) ? 29u : dst;
        unsigned ih_l = width * 8u + cnt;
        unsigned ih_r = width * 16u - (width * 8u - cnt);
        risc_word(s, 0x4f005400u | (ih_l << 16) | (va << 5) | out); /* shl */
        risc_word(s, 0x6f001400u | (ih_r << 16) | (va << 5) | out); /* usra */
        risc_vec_mov(s, dst, out);
        risc_vec_result(l, id, dst);
        return 1;
      }
      if (lane == AIR_LANE_MUL && width == 8u) {
        /* 2x64-bit lane multiply via umull + umlal in scratch v28..v30. */
        risc_word(s, 0x4e805800u | (va << 16) | (va << 5) | 30u); /* uzp2 v30.4s, va, va (a_hi) */
        risc_word(s, 0x4e801800u | (vb << 16) | (vb << 5) | 28u); /* uzp1 v28.4s, vb, vb (b_lo) */
        risc_word(s, 0x2ea0c000u | (28u << 16) | (30u << 5) | 30u); /* umull v30.2d, v30.2s, v28.2s */
        va = risc_vec_operand(l, v->a, 28u);
        risc_word(s, 0x4e801800u | (va << 16) | (va << 5) | 28u); /* uzp1 v28.4s, va, va (a_lo) */
        risc_word(s, 0x4e805800u | (vb << 16) | (vb << 5) | 29u); /* uzp2 v29.4s, vb, vb (b_hi) */
        risc_word(s, 0x2ea08000u | (29u << 16) | (28u << 5) | 30u); /* umlal v30.2d, v28.2s, v29.2s */
        risc_word(s, 0x4f605400u | (30u << 5) | 30u);               /* shl v30.2d, v30.2d, #32 */
        vb = risc_vec_operand(l, v->b, 29u);
        risc_word(s, 0x4e801800u | (vb << 16) | (vb << 5) | 29u); /* uzp1 v29.4s, vb, vb (b_lo) */
        risc_word(s, 0x2ea08000u | (29u << 16) | (28u << 5) | 30u); /* umlal v30.2d, v28.2s, v29.2s */
        risc_vec_mov(s, dst, 30u);
        risc_vec_result(l, id, dst);
        return 1;
      }
      if (lane == AIR_LANE_SHUFFLE && width == 4u) {
        unsigned imm8 = (unsigned)((v->imm >> 8) & 0xffu);
        if (va == vb && imm8 == 0xa0u) {
          risc_word(s, 0x4e802800u | (va << 16) | (va << 5) | dst); /* trn1 vd.4s, va, va */
        } else if (va == vb && imm8 == 0xf5u) {
          risc_word(s, 0x4e806800u | (va << 16) | (va << 5) | dst); /* trn2 vd.4s, va, va */
        } else if (va == vb && imm8 == 0xb1u) {
          risc_word(s, 0x4ea00800u | (va << 5) | dst);              /* rev64 vd.4s, va */
        } else {
          for (unsigned k = 0; k < 4u; ++k) {
            unsigned src_r = (k < 2u) ? va : vb;
            unsigned sl = (imm8 >> (k * 2u)) & 3u;
            risc_word(s, 0x6e040400u | (k << 19) | (sl << 13) | (src_r << 5) | 30u);
          }
          risc_vec_mov(s, dst, 30u);
        }
        risc_vec_result(l, id, dst);
        return 1;
      }
      uint32_t insn = 0;
      switch (lane) {
      case AIR_LANE_AND:   insn = 0x4e201c00u | (vb<<16) | (va<<5) | dst; break;
      case AIR_LANE_ANDN:  insn = 0x4e601c00u | (va<<16) | (vb<<5) | dst; break; /* bic vd, vb, va (~va & vb) */
      case AIR_LANE_OR:    insn = 0x4ea01c00u | (vb<<16) | (va<<5) | dst; break;
      case AIR_LANE_XOR:   insn = 0x6e201c00u | (vb<<16) | (va<<5) | dst; break;
      case AIR_LANE_ADD:   insn = 0x4e208400u | (sz<<22) | (vb<<16) | (va<<5) | dst; break;
      case AIR_LANE_SUB:   insn = 0x6e208400u | (sz<<22) | (vb<<16) | (va<<5) | dst; break;
      case AIR_LANE_MUL:
        if (sz > 2u) return 0;
        insn = 0x4e209c00u | (sz<<22) | (vb<<16) | (va<<5) | dst;
        break;
      case AIR_LANE_FADD:  insn = 0x4e20d400u | ((sz&1u)<<22) | (vb<<16) | (va<<5) | dst; break;
      case AIR_LANE_FSUB:  insn = 0x4ea0d400u | ((sz&1u)<<22) | (vb<<16) | (va<<5) | dst; break;
      case AIR_LANE_FMUL:  insn = 0x6e20dc00u | ((sz&1u)<<22) | (vb<<16) | (va<<5) | dst; break;
      case AIR_LANE_FDIV:  insn = 0x6e20fc00u | ((sz&1u)<<22) | (vb<<16) | (va<<5) | dst; break;
      case AIR_LANE_FMIN:  insn = 0x4ea0f400u | ((sz&1u)<<22) | (vb<<16) | (va<<5) | dst; break;
      case AIR_LANE_FMAX:  insn = 0x4e20f400u | ((sz&1u)<<22) | (vb<<16) | (va<<5) | dst; break;
      case AIR_LANE_FSQRT: insn = 0x6ea1f800u | ((sz&1u)<<22) | (va<<5) | dst; break;
      case AIR_LANE_I32_TO_F32: insn = 0x4e21d800u | (va<<5) | dst; break;
      default: return 0;
      }
      risc_word(s, insn);
      risc_vec_result(l, id, dst);
    }
    return 1;
  case AIR_V256_FMADD_RR:
    if (air_val_vec_bytes(v) != 16u || (v->imm != 4 && v->imm != 8)) return 0;
    {
      unsigned va = risc_vec_operand(l, v->a, 28u);
      unsigned vb = risc_vec_operand(l, v->b, 29u);
      unsigned vc = risc_vec_operand(l, v->c, 30u);
      unsigned acc = (dst != va && dst != vb) ? dst : 30u;
      unsigned szbit = (v->imm == 8) ? (1u << 22) : 0u;
      risc_vec_mov(s, acc, vc);
      risc_word(s, 0x4e20cc00u | szbit | (vb << 16) | (va << 5) | acc); /* fmla acc, va, vb */
      risc_vec_mov(s, dst, acc);
      risc_vec_result(l, id, dst);
    }
    return 1;
  case AIR_VEC_CMP_MASK:
    if (l->f->v[v->a].type != AIR_SVEC || air_val_vec_bytes(&l->f->v[v->a]) != 16u) return 0;
    {
      unsigned cc = (unsigned)v->aux & 15u;
      int is_fp = ((unsigned)v->aux & (unsigned)AIR_CMP_MASK_FP) != 0;
      unsigned eb = (unsigned)v->imm;
      if (eb != 4u && eb != 8u) return 0;
      unsigned sz = (unsigned)__builtin_ctz(eb);
      unsigned szbit = (eb == 8u) ? (1u << 22) : 0u;
      unsigned va = risc_vec_operand(l, v->a, 28u);
      unsigned vb = risc_vec_operand(l, v->b, 29u);
      unsigned lhs = va, rhs = vb;
      int invert = 0;
      uint32_t cmp_insn = 0;
      if (is_fp) {
        switch (cc) {
        case AIR_CC_EQ:  cmp_insn = 0x4e20e400u | szbit; break; /* fcmeq */
        case AIR_CC_NE:  cmp_insn = 0x4e20e400u | szbit; invert = 1; break;
        case AIR_CC_SGT: cmp_insn = 0x6ea0e400u | szbit; break; /* fcmgt */
        case AIR_CC_SGE: cmp_insn = 0x6e20e400u | szbit; break; /* fcmge */
        case AIR_CC_SLT: cmp_insn = 0x6ea0e400u | szbit; lhs = vb; rhs = va; break;
        case AIR_CC_SLE: cmp_insn = 0x6e20e400u | szbit; lhs = vb; rhs = va; break;
        default: return 0;
        }
      } else {
        switch (cc) {
        case AIR_CC_EQ:  cmp_insn = 0x6e208c00u | (sz<<22); break; /* cmeq */
        case AIR_CC_NE:  cmp_insn = 0x6e208c00u | (sz<<22); invert = 1; break;
        case AIR_CC_SGT: cmp_insn = 0x4e203400u | (sz<<22); break; /* cmgt */
        case AIR_CC_SGE: cmp_insn = 0x4e203c00u | (sz<<22); break; /* cmge */
        case AIR_CC_SLT: cmp_insn = 0x4e203400u | (sz<<22); lhs = vb; rhs = va; break;
        case AIR_CC_SLE: cmp_insn = 0x4e203c00u | (sz<<22); lhs = vb; rhs = va; break;
        case AIR_CC_UGT: cmp_insn = 0x6e203400u | (sz<<22); break; /* cmhi */
        case AIR_CC_UGE: cmp_insn = 0x6e203c00u | (sz<<22); break; /* cmhs */
        case AIR_CC_ULT: cmp_insn = 0x6e203400u | (sz<<22); lhs = vb; rhs = va; break;
        case AIR_CC_ULE: cmp_insn = 0x6e203c00u | (sz<<22); lhs = vb; rhs = va; break;
        default: return 0;
        }
      }
      risc_word(s, cmp_insn | (rhs << 16) | (lhs << 5) | 30u);
      if (invert)
        risc_word(s, 0x6e205800u | (30u << 5) | 30u); /* mvn v30.16b, v30.16b */
      unsigned rd = l->a->reg[id] >= 0 ? (unsigned)l->a->reg[id] : l->t0;
      if (eb == 8u) {
        risc_word(s, 0x4e083c00u | (30u << 5) | l->t0); /* umov x_t0, v30.d[0] */
        risc_word(s, 0x4e183c00u | (30u << 5) | l->t1); /* umov x_t1, v30.d[1] */
        risc_word(s, 0xd37ffc00u | (l->t0 << 5) | l->t0); /* lsr x_t0, x_t0, #63 */
        risc_word(s, 0xd37ffc00u | (l->t1 << 5) | l->t1); /* lsr x_t1, x_t1, #63 */
        risc_word(s, 0xaa000400u | (l->t1 << 16) | (l->t0 << 5) | rd); /* orr rd, t0, t1, lsl #1 */
      } else {
        for (unsigned j = 0; j < 4u; j++) {
          unsigned tmp = (j == 0) ? rd : l->t1;
          risc_word(s, 0x0e043c00u | ((j * 8u) << 16) | (30u << 5) | tmp); /* umov w_tmp, v30.s[j] */
          risc_word(s, 0x531f7c00u | (tmp << 5) | tmp); /* lsr w_tmp, w_tmp, #31 */
          if (j > 0)
            risc_word(s, 0xaa000000u | (l->t1 << 16) | (j << 10) | (rd << 5) | rd); /* orr rd, rd, t1, lsl #j */
        }
      }
      risc_result(l, id, rd);
    }
    return 1;
  default:
    return 0;
  }
}

static void risc_select_cmp(RiscLayout *l, unsigned id) {
  const AirValue *v = &l->f->v[id], *cmp = &l->f->v[v->a];
  AirCc cc = (AirCc)cmp->aux;
  int cmp32 = risc_is_int32(l->f->v[cmp->a].type) && risc_is_int32(l->f->v[cmp->b].type);
  int res32 = risc_is_int32(v->type);
  unsigned dst = l->a->reg[id] >= 0 ? (unsigned)l->a->reg[id] : l->t0;
  if (l->s->rv && (l->f->target_features & AIR_FEATURE_RV_ZBB) &&
      ((v->b == cmp->a && v->c == cmp->b) || (v->b == cmp->b && v->c == cmp->a))) {
    AirCc eff = (v->b == cmp->a) ? cc : risc_invert_cc(cc);
    uint32_t opw = 0;
    if (eff == AIR_CC_SLT || eff == AIR_CC_SLE) opw = 0x0a004033u;      /* min */
    else if (eff == AIR_CC_SGT || eff == AIR_CC_SGE) opw = 0x0a006033u; /* max */
    else if (eff == AIR_CC_ULT || eff == AIR_CC_ULE) opw = 0x0a005033u; /* minu */
    else if (eff == AIR_CC_UGT || eff == AIR_CC_UGE) opw = 0x0a007033u; /* maxu */
    if (opw) {
      unsigned lhs = risc_operand(l, cmp->a, l->t0);
      unsigned rhs = risc_operand(l, cmp->b, l->t1);
      risc_word(l->s, rv_r(opw, dst, lhs, rhs));
      risc_result(l, id, dst);
      return;
    }
  }
  unsigned tv = risc_operand(l, v->b, l->t2);
  unsigned fv = risc_operand(l, v->c, l->t3);
  unsigned lhs = risc_operand(l, cmp->a, l->t0);
  if (l->s->rv) {
    unsigned rhs = risc_operand(l, cmp->b, l->t1);
    risc_mov(l->s, l->tmp, fv);
    risc_skip_cmp(l->s, lhs, rhs, cc, 1);
    /* tmp is outside both the allocation pool and operand scratches. */
    risc_mov(l->s, l->tmp, tv);
    risc_mov(l->s, dst, l->tmp);
  } else {
    static const unsigned cond[] = {0, 1, 11, 13, 12, 10, 3, 9, 8, 2};
    const AirValue *rhs = &l->f->v[cmp->b];
    uint64_t rimm = cmp32 ? (rhs->imm & UINT32_MAX) : rhs->imm;
    if (rhs->op != AIR_IMM || !risc_a64_cmp_imm(rimm) ||
        !arm_cmp_imm_flags_w(l->s, lhs, rimm, cmp32))
      risc_word(l->s, arm_r(cmp32 ? 0x6b000000u : 0xeb000000u, 31, lhs,
                            risc_operand(l, cmp->b, l->t1)));
    risc_word(l->s, (res32 ? 0x1a800000u : 0x9a800000u) | (fv << 16) |
                    (cond[cc] << 12) | (tv << 5) | dst);
  }
  risc_result(l, id, dst);
}

/* Page-safe word-at-a-time scans for AIR_STRLEN and AIR_MEMCHR on AArch64
 * and RV64. Constants and the start address live in a small stack scratch,
 * so only the five layout scratch registers are needed. A word is read only
 * when it stays inside one page; MEMCHR also requires eight bytes left. */
static void risc_emit_popcnt(RiscLayout *l, unsigned x, unsigned y, unsigned t) {
  AirRiscCode *s = l->s;
  if (!s->rv) {
    /* AArch64 NEON: fmov d0, x; cnt v0.8b, v0.8b; addv b0, v0.8b; umov w_x, v0.b[0]. */
    risc_word(s, 0x9e670000u | (x << 5));
    risc_word(s, 0x0e205800u);
    risc_word(s, 0x0e31b800u);
    risc_word(s, 0x0e013c00u | x);
    return;
  }
  if (l->f->target_features & AIR_FEATURE_RV_ZBB) {
    /* RV64 Zbb: single-instruction cpop rd, rs1. */
    risc_word(s, 0x60201013u | (x << 7) | (x << 15));
    return;
  }
  /* RV64 baseline SWAR popcount. */
  risc_bin_imm(s, AIR_SHR, y, x, 1, t);
  risc_imm(s, t, UINT64_C(0x5555555555555555));
  risc_bin(s, AIR_AND, y, y, t);
  risc_bin(s, AIR_SUB, x, x, y);
  risc_bin_imm(s, AIR_SHR, y, x, 2, t);
  risc_imm(s, t, UINT64_C(0x3333333333333333));
  risc_bin(s, AIR_AND, x, x, t);
  risc_bin(s, AIR_AND, y, y, t);
  risc_bin(s, AIR_ADD, x, x, y);
  risc_bin_imm(s, AIR_SHR, y, x, 4, t);
  risc_bin(s, AIR_ADD, x, x, y);
  risc_imm(s, t, UINT64_C(0x0f0f0f0f0f0f0f0f));
  risc_bin(s, AIR_AND, x, x, t);
  risc_imm(s, t, UINT64_C(0x0101010101010101));
  risc_bin(s, AIR_MUL, x, x, t);
  risc_bin_imm(s, AIR_SHR, x, x, 56, t);
}

static void risc_emit_byte_xlat(RiscLayout *l, const AirValue *v) {
  AirRiscCode *s = l->s;
  unsigned D = l->t0, L = l->t1, Tbl = l->t2, T = l->t3, X = l->tmp;
  unsigned rel = s->rv ? 2u : 1u;
  risc_read(l, v->c, Tbl);
  risc_addr(s, l->sp, l->sp, -16, X);
  risc_mem(s, 0, D, l->sp, 0, 8, 0, 0, X);
  risc_skip(s, L, 1, rel);
  unsigned j_done = s->len;
  risc_relative(s, X, 1);
  unsigned loop = s->len;
  risc_mem(s, 1, T, D, 0, 1, 0, 0, X);
  risc_bin(s, AIR_ADD, T, Tbl, T);
  risc_mem(s, 1, T, T, 0, 1, 0, 0, X);
  risc_mem(s, 0, T, D, 0, 1, 0, 0, X);
  risc_bin_imm(s, AIR_ADD, D, D, 1, X);
  risc_bin_imm(s, AIR_SUB, L, L, 1, X);
  risc_skip(s, L, 0, rel);
  unsigned j_loop = s->len;
  risc_relative(s, X, 1);
  unsigned done = s->len;
  if (!risc_patch_relative(s->bytes + j_done, s->rv, (int64_t)done - (int64_t)j_done) ||
      !risc_patch_relative(s->bytes + j_loop, s->rv, (int64_t)loop - (int64_t)j_loop))
    s->failed = 1;
  risc_mem(s, 1, D, l->sp, 0, 8, 0, 0, X);
  risc_addr(s, l->sp, l->sp, 16, X);
}

static void risc_emit_byte_scan_lut(RiscLayout *l) {
  AirRiscCode *s = l->s;
  unsigned S = l->t0, Tbl = l->t1, T = l->t2, X = l->tmp;
  unsigned rel = s->rv ? 2u : 1u;
  unsigned loop = s->len;
  risc_mem(s, 1, T, S, 0, 1, 0, 0, X);
  risc_bin(s, AIR_ADD, T, Tbl, T);
  risc_mem(s, 1, T, T, 0, 1, 0, 0, X);
  risc_skip(s, T, 0, rel);
  unsigned j_done = s->len;
  risc_relative(s, X, 1);
  risc_bin_imm(s, AIR_ADD, S, S, 1, X);
  unsigned j_loop = s->len;
  risc_relative(s, X, 1);
  unsigned done = s->len;
  if (!risc_patch_relative(s->bytes + j_done, s->rv, (int64_t)done - (int64_t)j_done) ||
      !risc_patch_relative(s->bytes + j_loop, s->rv, (int64_t)loop - (int64_t)j_loop))
    s->failed = 1;
}

static void risc_emit_gf2p8affine(RiscLayout *l, uint8_t imm8) {
  AirRiscCode *s = l->s;
  unsigned A = l->t0, M = l->t1, P = l->t2, B = l->t3, T = l->tmp;
  unsigned rel = s->rv ? 2u : 1u;
  /* Stack scratch: [sp+0]=Out, [sp+8]=K, [sp+16]=J, [sp+24]=orig_M. */
  risc_addr(s, l->sp, l->sp, -32, T);
  risc_imm(s, P, 0);
  risc_mem(s, 0, P, l->sp, 0, 8, 0, 0, T);
  risc_imm(s, P, 8);
  risc_mem(s, 0, P, l->sp, 8, 8, 0, 0, T);
  risc_mem(s, 0, M, l->sp, 24, 8, 0, 0, T);
  unsigned outer = s->len;
  risc_imm(s, B, 0);
  risc_imm(s, P, 8);
  risc_mem(s, 0, P, l->sp, 16, 8, 0, 0, T);
  risc_mem(s, 1, M, l->sp, 24, 8, 0, 0, T);
  unsigned inner = s->len;
  risc_bin(s, AIR_AND, P, A, M);
  risc_bin_imm(s, AIR_AND, P, P, 0xff, T);
  risc_bin_imm(s, AIR_SHR, T, P, 4, T); risc_bin(s, AIR_XOR, P, P, T);
  risc_bin_imm(s, AIR_SHR, T, P, 2, T); risc_bin(s, AIR_XOR, P, P, T);
  risc_bin_imm(s, AIR_SHR, T, P, 1, T); risc_bin(s, AIR_XOR, P, P, T);
  risc_bin_imm(s, AIR_AND, P, P, 1, T);
  risc_bin_imm(s, AIR_SHL, B, B, 1, T);
  risc_bin(s, AIR_OR, B, B, P);
  risc_bin_imm(s, AIR_SHR, M, M, 8, T);
  risc_mem(s, 1, P, l->sp, 16, 8, 0, 0, T);
  risc_bin_imm(s, AIR_SUB, P, P, 1, T);
  risc_mem(s, 0, P, l->sp, 16, 8, 0, 0, T);
  risc_skip(s, P, 0, rel);
  unsigned j_in = s->len;
  risc_relative(s, T, 1);
  if (!risc_patch_relative(s->bytes + j_in, s->rv, (int64_t)inner - (int64_t)j_in))
    s->failed = 1;
  if (imm8) {
    risc_imm(s, T, imm8);
    risc_bin(s, AIR_XOR, B, B, T);
  }
  risc_mem(s, 1, P, l->sp, 0, 8, 0, 0, T);
  risc_bin_imm(s, AIR_SHR, P, P, 8, T);
  risc_bin_imm(s, AIR_SHL, B, B, 56, T);
  risc_bin(s, AIR_OR, P, P, B);
  risc_mem(s, 0, P, l->sp, 0, 8, 0, 0, T);
  risc_bin_imm(s, AIR_SHR, A, A, 8, T);
  risc_mem(s, 1, P, l->sp, 8, 8, 0, 0, T);
  risc_bin_imm(s, AIR_SUB, P, P, 1, T);
  risc_mem(s, 0, P, l->sp, 8, 8, 0, 0, T);
  risc_skip(s, P, 0, rel);
  unsigned j_out = s->len;
  risc_relative(s, T, 1);
  if (!risc_patch_relative(s->bytes + j_out, s->rv, (int64_t)outer - (int64_t)j_out))
    s->failed = 1;
  risc_mem(s, 1, A, l->sp, 0, 8, 0, 0, T);
  risc_addr(s, l->sp, l->sp, 32, T);
}

static void risc_emit_clmul(RiscLayout *l, int hi) {
  AirRiscCode *s = l->s;
  unsigned A = l->t0, B = l->t1, Out = l->t2, K = l->t3, T = l->tmp;
  unsigned rel = s->rv ? 2u : 1u;
  risc_imm(s, Out, 0);
  if (!hi) {
    risc_imm(s, K, 64);
    unsigned loop = s->len;
    risc_bin_imm(s, AIR_AND, T, B, 1, T);
    risc_skip(s, T, 1, rel);
    unsigned j_skip = s->len;
    risc_relative(s, T, 1);
    risc_bin(s, AIR_XOR, Out, Out, A);
    unsigned skip = s->len;
    if (!risc_patch_relative(s->bytes + j_skip, s->rv, (int64_t)skip - (int64_t)j_skip))
      s->failed = 1;
    risc_bin_imm(s, AIR_SHL, A, A, 1, T);
    risc_bin_imm(s, AIR_SHR, B, B, 1, T);
    risc_bin_imm(s, AIR_SUB, K, K, 1, T);
    risc_skip(s, K, 0, rel);
    unsigned j_loop = s->len;
    risc_relative(s, T, 1);
    if (!risc_patch_relative(s->bytes + j_loop, s->rv, (int64_t)loop - (int64_t)j_loop))
      s->failed = 1;
  } else {
    risc_bin_imm(s, AIR_SHR, B, B, 1, T);
    risc_imm(s, K, 63);
    unsigned loop = s->len;
    risc_bin_imm(s, AIR_AND, T, B, 1, T);
    risc_skip(s, T, 1, rel);
    unsigned j_skip = s->len;
    risc_relative(s, T, 1);
    risc_bin(s, AIR_XOR, Out, Out, A);
    unsigned skip = s->len;
    if (!risc_patch_relative(s->bytes + j_skip, s->rv, (int64_t)skip - (int64_t)j_skip))
      s->failed = 1;
    risc_bin_imm(s, AIR_SHR, Out, Out, 1, T);
    risc_bin_imm(s, AIR_SHR, B, B, 1, T);
    risc_bin_imm(s, AIR_SUB, K, K, 1, T);
    risc_skip(s, K, 0, rel);
    unsigned j_loop = s->len;
    risc_relative(s, T, 1);
    if (!risc_patch_relative(s->bytes + j_loop, s->rv, (int64_t)loop - (int64_t)j_loop))
      s->failed = 1;
  }
  risc_mov(s, A, Out);
}

static void risc_emit_cuse(RiscLayout *l, const AirValue *v) {
  AirRiscCode *s = l->s;
  unsigned S1 = l->t0, S2 = l->t1, Len = l->t2, Run = l->t3, T = l->tmp;
  unsigned rel = s->rv ? 2u : 1u;
  uint8_t need = (uint8_t)(v->imm & 0xffu);
  if (need == 0) { risc_imm(s, S1, 0); return; }
  risc_read(l, v->c, Len);
  /* Stack scratch: [sp+0]=S1, [sp+8]=S2, [sp+16]=Len, [sp+24]=Idx. */
  risc_addr(s, l->sp, l->sp, -32, T);
  risc_mem(s, 0, S1, l->sp, 0, 8, 0, 0, T);
  risc_mem(s, 0, S2, l->sp, 8, 8, 0, 0, T);
  risc_mem(s, 0, Len, l->sp, 16, 8, 0, 0, T);
  risc_imm(s, Run, 0);
  risc_mem(s, 0, Run, l->sp, 24, 8, 0, 0, T);
  unsigned loop = s->len;
  risc_mem(s, 1, S1, l->sp, 24, 8, 0, 0, T); /* Idx */
  risc_mem(s, 1, Len, l->sp, 16, 8, 0, 0, T);
  risc_icmp(s, T, S1, Len, AIR_CC_ULT);
  risc_skip(s, T, 1, rel);
  unsigned j_notfound = s->len;
  risc_relative(s, T, 1);
  risc_mem(s, 1, S2, l->sp, 0, 8, 0, 0, T);
  risc_bin(s, AIR_ADD, S2, S2, S1);
  risc_mem(s, 1, S2, S2, 0, 1, 0, 0, T);     /* b1 */
  risc_mem(s, 1, Len, l->sp, 8, 8, 0, 0, T);
  risc_bin(s, AIR_ADD, Len, Len, S1);
  risc_mem(s, 1, Len, Len, 0, 1, 0, 0, T);   /* b2 */
  risc_icmp(s, T, S2, Len, AIR_CC_EQ);
  risc_skip(s, T, 1, rel);
  unsigned j_neq = s->len;
  risc_relative(s, T, 1);
  risc_bin_imm(s, AIR_ADD, Run, Run, 1, T);
  risc_imm(s, T, need);
  risc_icmp(s, T, Run, T, AIR_CC_UGE);
  risc_skip(s, T, 0, rel);
  unsigned j_found = s->len;
  risc_relative(s, T, 1);
  unsigned j_next_eq = s->len;
  risc_relative(s, T, 1);
  unsigned neq = s->len;
  risc_imm(s, Run, 0);
  unsigned next = s->len;
  risc_bin_imm(s, AIR_ADD, S1, S1, 1, T);
  risc_mem(s, 0, S1, l->sp, 24, 8, 0, 0, T);
  unsigned j_loop = s->len;
  risc_relative(s, T, 1);
  unsigned found = s->len;
  risc_bin_imm(s, AIR_ADD, S1, S1, 1, T);
  risc_bin_imm(s, AIR_SUB, S1, S1, (int64_t)need, T);
  unsigned j_done_f = s->len;
  risc_relative(s, T, 1);
  unsigned notfound = s->len;
  risc_mem(s, 1, S1, l->sp, 16, 8, 0, 0, T);
  unsigned done = s->len;
  if (!risc_patch_relative(s->bytes + j_notfound, s->rv, (int64_t)notfound - (int64_t)j_notfound) ||
      !risc_patch_relative(s->bytes + j_neq, s->rv, (int64_t)neq - (int64_t)j_neq) ||
      !risc_patch_relative(s->bytes + j_found, s->rv, (int64_t)found - (int64_t)j_found) ||
      !risc_patch_relative(s->bytes + j_next_eq, s->rv, (int64_t)next - (int64_t)j_next_eq) ||
      !risc_patch_relative(s->bytes + j_loop, s->rv, (int64_t)loop - (int64_t)j_loop) ||
      !risc_patch_relative(s->bytes + j_done_f, s->rv, (int64_t)done - (int64_t)j_done_f))
    s->failed = 1;
  risc_addr(s, l->sp, l->sp, 32, T);
}

static void risc_emit_blit_key8(RiscLayout *l, const AirValue *v) {
  AirRiscCode *s = l->s;
  unsigned D = l->t0, S = l->t1, Len = l->t2, T = l->t3, X = l->tmp;
  unsigned rel = s->rv ? 2u : 1u;
  uint8_t key = (uint8_t)(v->imm & 0xffu);
  risc_read(l, v->c, Len);
  risc_addr(s, l->sp, l->sp, -16, X);
  risc_mem(s, 0, D, l->sp, 0, 8, 0, 0, X); /* save orig dst */
  unsigned loop = s->len;
  risc_skip(s, Len, 1, rel);
  unsigned j_done = s->len;
  risc_relative(s, X, 1);
  risc_mem(s, 1, T, S, 0, 1, 0, 0, X);
  risc_imm(s, X, (uint64_t)key);
  risc_icmp(s, X, T, X, AIR_CC_NE);
  risc_skip(s, X, 1, rel);
  unsigned j_skip = s->len;
  risc_relative(s, X, 1);
  risc_mem(s, 0, T, D, 0, 1, 0, 0, X);
  unsigned skip = s->len;
  risc_addr(s, S, S, 1, X);
  risc_addr(s, D, D, 1, X);
  risc_addr(s, Len, Len, -1, X);
  unsigned j_back = s->len;
  risc_relative(s, X, 1);
  unsigned done = s->len;
  if (!risc_patch_relative(s->bytes + j_done, s->rv, (int64_t)done - (int64_t)j_done) ||
      !risc_patch_relative(s->bytes + j_skip, s->rv, (int64_t)skip - (int64_t)j_skip) ||
      !risc_patch_relative(s->bytes + j_back, s->rv, (int64_t)loop - (int64_t)j_back))
    s->failed = 1;
  risc_mem(s, 1, D, l->sp, 0, 8, 0, 0, X);
  risc_addr(s, l->sp, l->sp, 16, X);
}

static void risc_emit_strcpy(RiscLayout *l) {
  AirRiscCode *s = l->s;
  unsigned D = l->t0, S = l->t1, T = l->t2, X = l->tmp;
  unsigned rel = s->rv ? 2u : 1u;
  unsigned loop = s->len;
  risc_mem(s, 1, T, S, 0, 1, 0, 0, X);
  risc_mem(s, 0, T, D, 0, 1, 0, 0, X);
  risc_skip(s, T, 1, rel);
  unsigned j_done = s->len;
  risc_relative(s, X, 1);
  risc_bin_imm(s, AIR_ADD, D, D, 1, X);
  risc_bin_imm(s, AIR_ADD, S, S, 1, X);
  unsigned j_loop = s->len;
  risc_relative(s, X, 1);
  unsigned done = s->len;
  if (!risc_patch_relative(s->bytes + j_done, s->rv, (int64_t)done - (int64_t)j_done) ||
      !risc_patch_relative(s->bytes + j_loop, s->rv, (int64_t)loop - (int64_t)j_loop))
    s->failed = 1;
}

static void risc_scan_strlen(RiscLayout *l) {
  AirRiscCode *s = l->s;
  unsigned A = l->t0, W = l->t1, T = l->t2, X = l->t3, Y = l->tmp;
  unsigned rel = s->rv ? 2u : 1u;
  /* Three words of scratch, rounded up to keep SP 16-byte aligned. */
  risc_addr(s, l->sp, l->sp, -32, X);
  risc_mem(s, 0, A, l->sp, 0, 8, 0, 0, X);
  risc_imm(s, X, UINT64_C(0x0101010101010101));
  risc_mem(s, 0, X, l->sp, 8, 8, 0, 0, Y);
  risc_imm(s, X, UINT64_C(0x8080808080808080));
  risc_mem(s, 0, X, l->sp, 16, 8, 0, 0, Y);
  unsigned jw[24];
  unsigned njw = 0, align, words, page, found, done;

  align = s->len;
  risc_bin_imm(s, AIR_AND, T, A, 7, X);
  risc_skip(s, T, 1, rel);
  jw[njw++] = s->len; risc_relative(s, X, 1);        /* -> words */
  risc_mem(s, 1, W, A, 0, 1, 0, 0, X);
  risc_skip(s, W, 1, rel);
  jw[njw++] = s->len; risc_relative(s, X, 1);        /* -> done */
  risc_bin_imm(s, AIR_ADD, A, A, 1, X);
  jw[njw++] = s->len; risc_relative(s, X, 1);        /* -> align */

  words = s->len;
  risc_bin_imm(s, AIR_AND, T, A, 4095, X);
  risc_imm(s, X, 4088);
  risc_skip_cmp(s, T, X, AIR_CC_UGT, rel);
  jw[njw++] = s->len; risc_relative(s, X, 1);        /* -> page */
  risc_mem(s, 1, W, A, 0, 8, 0, 0, X);
  risc_mem(s, 1, X, l->sp, 8, 8, 0, 0, Y);
  risc_bin(s, AIR_SUB, T, W, X);
  risc_mem(s, 1, X, l->sp, 16, 8, 0, 0, Y);
  risc_bin(s, AIR_AND, W, W, X);
  risc_bin(s, AIR_XOR, W, W, X);
  risc_bin(s, AIR_AND, T, T, W);
  risc_skip(s, T, 0, rel);
  jw[njw++] = s->len; risc_relative(s, X, 1);        /* -> found */
  risc_bin_imm(s, AIR_ADD, A, A, 8, X);
  jw[njw++] = s->len; risc_relative(s, X, 1);        /* -> words */

  page = s->len;
  risc_mem(s, 1, W, A, 0, 1, 0, 0, X);
  risc_skip(s, W, 1, rel);
  jw[njw++] = s->len; risc_relative(s, X, 1);        /* -> done */
  risc_bin_imm(s, AIR_ADD, A, A, 1, X);
  risc_bin_imm(s, AIR_AND, T, A, 4095, X);
  risc_skip(s, T, 0, rel);
  jw[njw++] = s->len; risc_relative(s, X, 1);        /* -> page */
  jw[njw++] = s->len; risc_relative(s, X, 1);        /* -> words */

  found = s->len;
  for (unsigned j = 0; j < 8; j++) {
    risc_mem(s, 1, W, A, (int)j, 1, 0, 0, X);
    risc_skip(s, W, 1, 1 + rel);
    risc_bin_imm(s, AIR_ADD, A, A, (int)j, X);
    jw[njw++] = s->len; risc_relative(s, X, 1);      /* -> done */
  }

  done = s->len;
  risc_mem(s, 1, T, l->sp, 0, 8, 0, 0, X);
  risc_bin(s, AIR_SUB, A, A, T);
  risc_addr(s, l->sp, l->sp, 32, X);

  if (s->failed) return; /* No fixup may read a partially emitted branch. */
  unsigned target[9] = {words, done, align, page, found, words, done, page, words};
  for (unsigned j = 0; j < njw; j++) {
    unsigned to = j < 9 ? target[j] : done;
    if (!risc_patch_relative(s->bytes + jw[j], s->rv, (int64_t)to - (int64_t)jw[j]))
      s->failed = 1;
  }
}

/* Page-safe word-at-a-time MEMCHR for AArch64/RV64. A word is read only when
 * it stays inside one page and eight bytes remain in the count. A possibly
 * false-positive mask is always resolved byte by byte, so no high-bit
 * constant and no extra register are needed. */
static void risc_scan_memchr(RiscLayout *l) {
  AirRiscCode *s = l->s;
  unsigned A = l->t0, N = l->t1, C = l->t2, W = l->t3, T = l->tmp;
  unsigned rel = s->rv ? 2u : 1u;
  risc_addr(s, l->sp, l->sp, -16, W);
  risc_imm(s, W, UINT64_C(0x0101010101010101));
  risc_mem(s, 0, W, l->sp, 0, 8, 0, 0, T);

  risc_bin_imm(s, AIR_AND, N, N, 0xff, T);
  for (unsigned sh = 8; sh <= 32; sh *= 2) {
    risc_mov(s, W, N);
    risc_bin_imm(s, AIR_SHL, W, W, sh, T);
    risc_bin(s, AIR_OR, N, N, W);
  }

  unsigned align, words, page, tail, found_word, found_byte, notfound, done;
  risc_skip(s, C, 1, rel);
  unsigned j_nf0 = s->len; risc_relative(s, T, 1);   /* -> notfound */

  align = s->len;
  risc_skip(s, C, 1, rel);
  unsigned j_nf_align = s->len; risc_relative(s, T, 1); /* -> notfound */
  risc_bin_imm(s, AIR_AND, T, A, 7, W);
  risc_skip(s, T, 1, rel);
  unsigned j_a_words = s->len; risc_relative(s, T, 1); /* -> words */
  risc_mem(s, 1, W, A, 0, 1, 0, 0, T);
  risc_bin(s, AIR_XOR, W, W, N);
  risc_bin_imm(s, AIR_AND, W, W, 0xff, T);
  risc_skip(s, W, 1, rel);
  unsigned j_a_found = s->len; risc_relative(s, T, 1); /* -> found_byte */
  risc_bin_imm(s, AIR_ADD, A, A, 1, W);
  risc_bin_imm(s, AIR_SUB, C, C, 1, W);
  unsigned j_a_back = s->len; risc_relative(s, T, 1); /* -> align */

  words = s->len;
  risc_imm(s, W, 8);
  risc_skip_cmp(s, C, W, AIR_CC_ULT, rel);
  unsigned j_tail = s->len; risc_relative(s, T, 1);  /* -> tail */
  risc_bin_imm(s, AIR_AND, T, A, 4095, W);
  risc_imm(s, W, 4088);
  risc_skip_cmp(s, T, W, AIR_CC_UGT, rel);
  unsigned j_page = s->len; risc_relative(s, T, 1);  /* -> page */

  risc_mem(s, 1, W, A, 0, 8, 0, 0, T);
  risc_bin(s, AIR_XOR, W, W, N);
  risc_mem(s, 1, T, l->sp, 0, 8, 0, 0, W); /* ones; offset 0 needs no scratch */
  risc_bin(s, AIR_SUB, T, W, T);
  risc_bin(s, AIR_SUB, W, risc_zero(s), W);
  risc_bin_imm(s, AIR_SUB, W, W, 1, T);
  risc_bin(s, AIR_AND, T, T, W);
  risc_skip(s, T, 0, rel);
  unsigned j_fw = s->len; risc_relative(s, T, 1);    /* -> found_word */
  risc_bin_imm(s, AIR_ADD, A, A, 8, W);
  risc_bin_imm(s, AIR_SUB, C, C, 8, W);
  unsigned j_w_back = s->len; risc_relative(s, T, 1); /* -> words */

  page = s->len;
  risc_skip(s, C, 1, rel);
  unsigned j_nf_p = s->len; risc_relative(s, T, 1);  /* -> notfound */
  risc_mem(s, 1, W, A, 0, 1, 0, 0, T);
  risc_bin(s, AIR_XOR, W, W, N);
  risc_bin_imm(s, AIR_AND, W, W, 0xff, T);
  risc_skip(s, W, 1, rel);
  unsigned j_p_found = s->len; risc_relative(s, T, 1); /* -> found_byte */
  risc_bin_imm(s, AIR_ADD, A, A, 1, W);
  risc_bin_imm(s, AIR_SUB, C, C, 1, W);
  risc_bin_imm(s, AIR_AND, T, A, 4095, W);
  risc_skip(s, T, 0, rel);
  unsigned j_p_back = s->len; risc_relative(s, T, 1);  /* -> page */
  unsigned j_p_words = s->len; risc_relative(s, T, 1); /* -> words */

  tail = s->len;
  risc_skip(s, C, 1, rel);
  unsigned j_nf_t = s->len; risc_relative(s, T, 1);  /* -> notfound */
  risc_mem(s, 1, W, A, 0, 1, 0, 0, T);
  risc_bin(s, AIR_XOR, W, W, N);
  risc_bin_imm(s, AIR_AND, W, W, 0xff, T);
  risc_skip(s, W, 1, rel);
  unsigned j_t_found = s->len; risc_relative(s, T, 1); /* -> found_byte */
  risc_bin_imm(s, AIR_ADD, A, A, 1, W);
  risc_bin_imm(s, AIR_SUB, C, C, 1, W);
  unsigned j_t_back = s->len; risc_relative(s, T, 1); /* -> tail */

  found_word = s->len;
  unsigned jw[8];
  for (unsigned j = 0; j < 8; j++) {
    risc_mem(s, 1, W, A, (int)j, 1, 0, 0, T);
    risc_bin(s, AIR_XOR, W, W, N);
    risc_bin_imm(s, AIR_AND, W, W, 0xff, T);
    risc_skip(s, W, 1, 1 + rel);
    risc_bin_imm(s, AIR_ADD, A, A, (int)j, T);
    jw[j] = s->len; risc_relative(s, T, 1);           /* -> done */
  }
  risc_bin_imm(s, AIR_ADD, A, A, 8, T);
  risc_bin_imm(s, AIR_SUB, C, C, 8, T);
  unsigned j_fw_back = s->len; risc_relative(s, T, 1); /* -> words */

  found_byte = s->len;
  unsigned j_fb_done = s->len; risc_relative(s, T, 1); /* -> done */

  notfound = s->len;
  risc_mov(s, A, risc_zero(s));

  done = s->len;
  risc_addr(s, l->sp, l->sp, 16, T);

  if (s->failed) return;
  if (!risc_patch_relative(s->bytes + j_nf0, s->rv, (int64_t)notfound - j_nf0) ||
      !risc_patch_relative(s->bytes + j_nf_align, s->rv, (int64_t)notfound - j_nf_align) ||
      !risc_patch_relative(s->bytes + j_a_words, s->rv, (int64_t)words - j_a_words) ||
      !risc_patch_relative(s->bytes + j_a_found, s->rv, (int64_t)found_byte - j_a_found) ||
      !risc_patch_relative(s->bytes + j_a_back, s->rv, (int64_t)align - j_a_back) ||
      !risc_patch_relative(s->bytes + j_tail, s->rv, (int64_t)tail - j_tail) ||
      !risc_patch_relative(s->bytes + j_page, s->rv, (int64_t)page - j_page) ||
      !risc_patch_relative(s->bytes + j_fw, s->rv, (int64_t)found_word - j_fw) ||
      !risc_patch_relative(s->bytes + j_w_back, s->rv, (int64_t)words - j_w_back) ||
      !risc_patch_relative(s->bytes + j_nf_p, s->rv, (int64_t)notfound - j_nf_p) ||
      !risc_patch_relative(s->bytes + j_p_found, s->rv, (int64_t)found_byte - j_p_found) ||
      !risc_patch_relative(s->bytes + j_p_back, s->rv, (int64_t)page - j_p_back) ||
      !risc_patch_relative(s->bytes + j_p_words, s->rv, (int64_t)words - j_p_words) ||
      !risc_patch_relative(s->bytes + j_nf_t, s->rv, (int64_t)notfound - j_nf_t) ||
      !risc_patch_relative(s->bytes + j_t_found, s->rv, (int64_t)found_byte - j_t_found) ||
      !risc_patch_relative(s->bytes + j_t_back, s->rv, (int64_t)tail - j_t_back) ||
      !risc_patch_relative(s->bytes + j_fw_back, s->rv, (int64_t)words - j_fw_back) ||
      !risc_patch_relative(s->bytes + j_fb_done, s->rv, (int64_t)done - j_fb_done))
    s->failed = 1;
  for (unsigned j = 0; j < 8; j++)
    if (!risc_patch_relative(s->bytes + jw[j], s->rv, (int64_t)done - jw[j]))
      s->failed = 1;
}

static int risc_value(RiscLayout *l, unsigned id, const char **reason) {
  const AirValue *v = &l->f->v[id];
  AirRiscCode *s = l->s;
  unsigned x = l->t0, y = l->t1, z = l->t2, w = l->t3;
  unsigned fp0 = 28;
  int n = air_mode_arity(v->op, v->aux);
  if (v->op == AIR_SELECT && l->a->spill[v->a] == AIR_CMP_SELECT_FUSED) {
    risc_select_cmp(l, id);
    return 1;
  }
  if (v->op == AIR_NOP || v->op == AIR_IMM || risc_vec_value(l, id) || risc_float_value(l, id) || risc_direct_value(l, id)) return 1;
  int fp_inputs = v->op == AIR_FCMP || v->op == AIR_F2I || v->op == AIR_F2U;
  if (!fp_inputs && n >= 1) risc_read(l, v->a, x);
  if (!fp_inputs && n >= 2) risc_read(l, v->b, y);
  if (n >= 3) risc_read(l, v->c, z);
  switch (v->op) {
  case AIR_ARG: {
    unsigned slot = (unsigned)v->imm;
    if (l->arg_live_mask) slot = (unsigned)l->arg_home_slot[slot];
    risc_stack(l, 1, x, l->args + slot * 8, 0);
    if (v->type==AIR_F32) risc_ext(s,x,x,4,0);
    else if (risc_is_int32(v->type)) risc_mov_w(s, x, x);
    break;
  }
  case AIR_VGET: {
    unsigned slot = l->a->var_slot ? (unsigned)l->a->var_slot[v->imm] : (unsigned)v->imm;
    risc_stack(l, 1, x, l->vars + slot * 8, 0);
    break;
  }
  case AIR_VSET: {
    unsigned slot = l->a->var_slot ? (unsigned)l->a->var_slot[v->imm] : (unsigned)v->imm;
    risc_stack(l, 0, x, l->vars + slot * 8, 0);
    return 1;
  }
  case AIR_PIN_GET:
    risc_mov(s, x, (unsigned)v->aux);
    break;
  case AIR_PIN_SET:
    risc_mov(s, (unsigned)v->aux, x);
    return 1;
  case AIR_PIN_ADDR:
    risc_stack(l, 0, (unsigned)l->f->pin_regs[v->aux], l->pin_addrs + (unsigned)v->aux * 8, 0);
    risc_addr(s, x, l->sp, l->pin_addrs + (unsigned)v->aux * 8, l->tmp);
    break;
  case AIR_SYSV_VA_START: {
    /* x is the address of the target va_list object.  Named arguments have
       already consumed the leading ABI registers; save areas were filled by
       the prologue.  RV64 keeps a single pointer; AArch64 fills the AAPCS64
       __va_list fields. */
    RiscArgs used = {0};
    for (unsigned i = 0; i < l->f->argc; i++)
      risc_arg(&l->abi, s->rv, &used, l->f->param_f64[i]);
    if (s->rv) {
      risc_addr(s, y, l->sp,
                used.gi < 8 ? l->va + used.gi * 8 : l->size + used.stack, l->tmp);
      risc_mem(s, 0, y, x, 0, 8, 0, 0, l->tmp);
    } else {
      risc_addr(s, y, l->sp, l->size + used.stack, l->tmp);
      risc_mem(s, 0, y, x, 0, 8, 0, 0, l->tmp);
      risc_addr(s, y, l->sp, l->va + 64, l->tmp);
      risc_mem(s, 0, y, x, 8, 8, 0, 0, l->tmp);
      risc_addr(s, y, l->sp, l->va + 64 + 128, l->tmp);
      risc_mem(s, 0, y, x, 16, 8, 0, 0, l->tmp);
      risc_imm(s, y, (unsigned)(-(int)((8 - used.gi) * 8)));
      risc_mem(s, 0, y, x, 24, 4, 0, 0, l->tmp);
      risc_imm(s, y, (unsigned)(-(int)((8 - used.fi) * 16)));
      risc_mem(s, 0, y, x, 28, 4, 0, 0, l->tmp);
    }
    return 1;
  }
  case AIR_DATA_ADDR: case AIR_SHORT_ADDR:
    if (!risc_blob(l, x, v->aux, (int64_t)v->imm)) return 0;
    if (v->op == AIR_SHORT_ADDR) risc_mem(s, 1, x, x, 0, 8, 0, 0, l->tmp);
    break;
  case AIR_PREFETCH:
    if (!s->rv) {
      /* PRFM: locality 0 = L1STRM, 1..3 = L3/L2/L1 KEEP; bit4 = store. */
      static const unsigned locality[4]={1,4,2,0};
      unsigned hint=locality[v->aux&3]|((v->aux&4)?16u:0u);
      risc_word(s,0xf9800000u|(x<<5)|hint);
    }
    return 1;
  case AIR_LADDR:
    risc_relative(s, x, 0);
    break;
  case AIR_NEG: risc_bin(s, AIR_SUB, x, risc_zero(s), x); break;
  case AIR_BNOT:
    risc_imm(s, y, UINT64_MAX);
    risc_bin(s, AIR_XOR, x, x, y);
    break;
  case AIR_SEXT: case AIR_ZEXT:
    risc_ext(s, x, x, (unsigned)v->aux, v->op == AIR_SEXT);
    break;
  case AIR_UMULHI:
    /* RV64 32-bit UMULHI: zero-extend both operands, 64-bit mul, arithmetic shift
     * right 32 so the 32-bit high half lands sign-extended in x. */
    risc_zext_w(s, x, x, l->f->target_features);
    risc_zext_w(s, y, y, l->f->target_features);
    risc_bin(s, AIR_MUL, z, x, y);
    risc_shift(s, AIR_SAR, x, z, 32);
    break;
  case AIR_SDIV: case AIR_UDIV: case AIR_SMOD: case AIR_UMOD: {
    int is32 = risc_is_int32(v->type);
    risc_skip_width(s, y, 1, 1, is32);
    risc_trap(s);
    risc_bin_width(s, v->op, z, x, y, is32);
    risc_mov(s, x, z);
    break;
  }
  case AIR_SELECT:
    risc_skip(s, x, 0, 1);
    risc_mov(s, z, y);
    risc_mov(s, x, z);
    break;
  case AIR_FCMP: {
    unsigned a = risc_float_operand(l, v->a, 28);
    unsigned b = risc_float_operand(l, v->b, 29);
    risc_fcmp(s, x, a, b, (AirCc)v->aux, l->f->v[v->a].type==AIR_F32);
    break;
  }
  case AIR_F2I: case AIR_F2U:
    fp0 = risc_float_operand(l, v->a, 28);
    risc_fp_f2i_width(s, v->op, x, fp0, l->f->v[v->a].type==AIR_F32,
                      risc_is_int32(v->type));
    if (s->rv) {
      /* RV64 saturates NaNs to the positive limit. Air requires zero. */
      risc_fcmp(s, y, fp0, fp0, AIR_CC_EQ, l->f->v[v->a].type==AIR_F32);
      risc_bin(s, AIR_SUB, y, 0, y);
      risc_bin(s, AIR_AND, x, x, y);
    }
    break;
  case AIR_SEG_LOAD: {
    unsigned base = s->rv ? 4 : 28;
    int64_t off = (int64_t)v->imm;
    if (s->rv && (off < -2048 || off > 2047)) {
      /* RV64 `ld` only encodes a signed 12-bit offset [-2048, 2047] relative
       * to tp (x4); materialize larger TLS displacements via scratch before ld. */
      risc_addr(s, l->tmp, base, off, l->tmp);
      risc_mem(s, 1, x, l->tmp, 0, 8, 0, 0, l->tmp);
    } else {
      risc_mem(s, 1, x, base, off, 8, 0, 0, l->tmp);
    }
    break;
  }
  case AIR_ATOMIC_RMW: {
    AirRmw rmw = air_rmw_decode(v->aux);
    AirOp op = air_rmw_binary_op(rmw.op);
    if (op == AIR_NOP) return 0;
    risc_rmw(l, op, rmw.bytes);
    if (rmw.bytes < 8) risc_ext(s, x, x, rmw.bytes, rmw.signed_old);
    break;
  }
  case AIR_ATOMIC_CAS: risc_cas(l,(unsigned)v->aux); break;
  case AIR_FENCE: {
    unsigned ord = (unsigned)(v->mode & 0xfu);
    if (ord != AIR_ORD_RELAXED) {
      if (!s->rv) risc_word(s, 0xd5033bbf); /* dmb ish */
      else risc_word(s, 0x0330000f);        /* fence rw,rw */
    }
    break;
  }
  case AIR_BITOP:
    risc_bitop(l, ((unsigned)v->aux >> 1) & 3, v->aux & 1);
    break;
  case AIR_V128_BIN_MEM:
    if (!s->rv) {
      static const uint32_t ops[]={0x4e201c00,0x4ea01c00,0x6e201c00};
      /* q28 and q29 are volatile and reserved by the scalar FP allocator. */
      risc_word(s,0x3dc00000 | (y<<5) | 28);
      risc_word(s,0x3dc00000 | (z<<5) | 29);
      risc_word(s,ops[v->aux] | (29<<16) | (28<<5) | 28);
      risc_word(s,0x3d800000 | (x<<5) | 28);
    } else if (l->f->target_features & AIR_FEATURE_RV_V) {
      /* RVV 1.0: vsetivli zero, 16, e8, m1, ta, ma; vle8/vop/vse8. */
      static const uint32_t f6[] = {0x09u, 0x0au, 0x0bu}; /* vand, vor, vxor */
      risc_word(s, 0xc0007057u | (0xc0u << 20) | (16u << 15));
      risc_word(s, 0x02000007u | (y << 15) | (0u << 7));  /* vle8.v v0, (y) */
      risc_word(s, 0x02000007u | (z << 15) | (1u << 7));  /* vle8.v v1, (z) */
      risc_word(s, (f6[v->aux] << 26) | (1u << 25) | (0u << 20) | (1u << 15) | (0u << 7) | 0x57u);
      risc_word(s, 0x02000027u | (x << 15) | (0u << 7));  /* vse8.v v0, (x) */
    } else {
      static const AirOp ops[]={AIR_AND,AIR_OR,AIR_XOR};
      /* RV64 base has no vector extension or mandated unaligned ld/sd.
       * Snapshot bytes before stores, including when dst overlaps an input. */
      risc_addr(s,l->sp,l->sp,-16,l->tmp);
      for (unsigned j=0;j<16;j++) {
        risc_mem(s,1,w,y,j,1,0,0,l->tmp);
        risc_mem(s,1,l->tmp,z,j,1,0,0,w);
        risc_bin(s,ops[v->aux],w,w,l->tmp);
        risc_mem(s,0,w,l->sp,j,1,0,0,l->tmp);
      }
      risc_mem(s,1,w,l->sp,0,8,0,0,l->tmp);
      risc_mem(s,1,l->tmp,l->sp,8,8,0,0,z);
      risc_addr(s,l->sp,l->sp,16,z);
      for (unsigned j=0;j<16;j++) {
        unsigned src=j<8?w:l->tmp;
        risc_mem(s,0,src,x,j,1,0,0,z);
        if ((j&7)!=7) risc_bin_imm(s,AIR_SHR,src,src,8,z);
      }
    }
    break;
  case AIR_V128_FMA_ACCUM_MEM:
    if ((v->imm & ~UINT64_C(1)) || (v->aux != 4 && v->aux != 8)) return 0;
    if (s->rv) {
      if (!(l->f->target_features & AIR_FEATURE_RV_V)) return 0;
      unsigned vl = 16u / (unsigned)v->aux;
      unsigned sew_e = v->aux == 8 ? 3u : 2u;
      unsigned wcode = v->aux == 8 ? 7u : 6u;
      risc_word(s, 0xc0007057u | ((0xc0u | (sew_e << 3)) << 20) | (vl << 15));
      risc_word(s, 0x02000007u | (wcode << 12) | (x << 15) | (0u << 7)); /* vle v0, (x) */
      risc_word(s, 0x02000007u | (wcode << 12) | (y << 15) | (1u << 7)); /* vle v1, (y) */
      risc_word(s, 0x02000007u | (wcode << 12) | (z << 15) | (2u << 7)); /* vle v2, (z) */
      if (v->imm & 1u) {
        risc_word(s, (0x24u << 26) | (1u << 25) | (1u << 20) | (2u << 15) | (1u << 12) | (1u << 7) | 0x57u); /* vfmul.vv v1, v1, v2 */
        risc_word(s, (0x00u << 26) | (1u << 25) | (0u << 20) | (1u << 15) | (1u << 12) | (0u << 7) | 0x57u); /* vfadd.vv v0, v0, v1 */
      } else {
        risc_word(s, (0x2cu << 26) | (1u << 25) | (2u << 20) | (1u << 15) | (1u << 12) | (0u << 7) | 0x57u); /* vfmacc.vv v0, v1, v2 */
      }
      risc_word(s, 0x02000027u | (wcode << 12) | (x << 15) | (0u << 7)); /* vse v0, (x) */
      break;
    }
    /* NEON multiply-accumulate: imm==0 uses fused fmla (1 rounding), imm==1
     * uses strict IEEE fmul+fadd (2 roundings), both with zero temp scratch. */
    risc_word(s, 0x3dc00000u | (x << 5) | 28u); /* ldr q28, [x] */
    risc_word(s, 0x3dc00000u | (y << 5) | 29u); /* ldr q29, [y] */
    risc_word(s, 0x3dc00000u | (z << 5) | 30u); /* ldr q30, [z] */
    if (v->imm & 1u) {
      unsigned szbit = (v->aux == 8) ? (1u << 22) : 0u;
      risc_word(s, 0x6e20dc00u | szbit | (30u << 16) | (29u << 5) | 29u); /* fmul v29, v29, v30 */
      risc_word(s, 0x4e20d400u | szbit | (29u << 16) | (28u << 5) | 28u); /* fadd v28, v28, v29 */
    } else {
      risc_word(s, v->aux == 4 ? 0x4e3ecfbcU : 0x4e7ecfbcU); /* fmla v28.4s/2d, v29, v30 */
    }
    risc_word(s, 0x3d800000u | (x << 5) | 28u); /* str q28, [x] */
    break;
  case AIR_V128_LANE_MEM: {
    if (air_lane_mem_le((unsigned)v->aux)) return 0;
    if (s->rv) {
      if (!(l->f->target_features & AIR_FEATURE_RV_V)) return 0;
      unsigned lane = air_lane_mem_kind((unsigned)v->aux);
      int acc = ((unsigned)v->aux & AIR_LANE_ACCUMULATE) != 0;
      unsigned width = (unsigned)v->imm;
      if (width != 1u && width != 2u && width != 4u && width != 8u) return 0;
      unsigned sew_e = (unsigned)__builtin_ctz(width);
      unsigned vl = 16u / width;
      static const unsigned wcodes[4] = {0u, 5u, 6u, 7u};
      unsigned wc = wcodes[sew_e];
      risc_word(s, 0xc0007057u | ((0xc0u | (sew_e << 3)) << 20) | (vl << 15));
      if (lane == AIR_LANE_SPLAT) {
        if (acc) return 0;
        risc_mem(s, 1, w, y, 0, width, 0, 0, l->tmp);
        risc_word(s, 0x5e004057u | (w << 15) | (0u << 7)); /* vmv.v.x v0, w */
        risc_word(s, 0x02000027u | (wc << 12) | (x << 15) | (0u << 7)); /* vse v0, (x) */
        break;
      }
      if (lane == AIR_LANE_SHL || lane == AIR_LANE_SHR || lane == AIR_LANE_SAR) {
        if (acc) return 0;
        uint32_t f6 = lane == AIR_LANE_SHL ? 0x25u : lane == AIR_LANE_SHR ? 0x28u : 0x29u;
        risc_word(s, 0x02000007u | (wc << 12) | (y << 15) | (0u << 7));
        risc_mem(s, 1, w, z, 0, 8, 0, 0, l->tmp);
        risc_word(s, (f6 << 26) | (1u << 25) | (0u << 20) | (w << 15) | (4u << 12) | (0u << 7) | 0x57u);
        risc_word(s, 0x02000027u | (wc << 12) | (x << 15) | (0u << 7));
        break;
      }
      unsigned lhs_r = acc ? x : y;
      unsigned rhs_r = acc ? y : z;
      risc_word(s, 0x02000007u | (wc << 12) | (lhs_r << 15) | (0u << 7)); /* vle v0, (lhs) */
      risc_word(s, 0x02000007u | (wc << 12) | (rhs_r << 15) | (1u << 7)); /* vle v1, (rhs) */
      switch (lane) {
      case AIR_LANE_AND:   risc_word(s, (0x09u<<26)|(1u<<25)|(0u<<20)|(1u<<15)|(0u<<12)|(0u<<7)|0x57u); break;
      case AIR_LANE_ANDN:
        risc_word(s, (0x0bu<<26)|(1u<<25)|(0u<<20)|(0x1fu<<15)|(3u<<12)|(2u<<7)|0x57u); /* vnot.v v2, v0 */
        risc_word(s, (0x09u<<26)|(1u<<25)|(2u<<20)|(1u<<15)|(0u<<12)|(0u<<7)|0x57u);    /* vand.vv v0, v2, v1 */
        break;
      case AIR_LANE_OR:    risc_word(s, (0x0au<<26)|(1u<<25)|(0u<<20)|(1u<<15)|(0u<<12)|(0u<<7)|0x57u); break;
      case AIR_LANE_XOR:   risc_word(s, (0x0bu<<26)|(1u<<25)|(0u<<20)|(1u<<15)|(0u<<12)|(0u<<7)|0x57u); break;
      case AIR_LANE_ADD:   risc_word(s, (0x00u<<26)|(1u<<25)|(0u<<20)|(1u<<15)|(0u<<12)|(0u<<7)|0x57u); break;
      case AIR_LANE_SUB:   risc_word(s, (0x02u<<26)|(1u<<25)|(0u<<20)|(1u<<15)|(0u<<12)|(0u<<7)|0x57u); break;
      case AIR_LANE_MUL:   risc_word(s, (0x25u<<26)|(1u<<25)|(0u<<20)|(1u<<15)|(2u<<12)|(0u<<7)|0x57u); break;
      case AIR_LANE_MIN_U: risc_word(s, (0x04u<<26)|(1u<<25)|(0u<<20)|(1u<<15)|(0u<<12)|(0u<<7)|0x57u); break;
      case AIR_LANE_MIN_S: risc_word(s, (0x05u<<26)|(1u<<25)|(0u<<20)|(1u<<15)|(0u<<12)|(0u<<7)|0x57u); break;
      case AIR_LANE_MAX_U: risc_word(s, (0x06u<<26)|(1u<<25)|(0u<<20)|(1u<<15)|(0u<<12)|(0u<<7)|0x57u); break;
      case AIR_LANE_MAX_S: risc_word(s, (0x07u<<26)|(1u<<25)|(0u<<20)|(1u<<15)|(0u<<12)|(0u<<7)|0x57u); break;
      case AIR_LANE_FADD: case AIR_LANE_FSUB: case AIR_LANE_FMUL: case AIR_LANE_FDIV: {
        if (width != 4u && width != 8u) return 0;
        uint32_t f6 = lane == AIR_LANE_FADD ? 0x00u : lane == AIR_LANE_FSUB ? 0x02u :
                      lane == AIR_LANE_FMUL ? 0x24u : 0x20u;
        risc_word(s, (f6<<26)|(1u<<25)|(0u<<20)|(1u<<15)|(1u<<12)|(0u<<7)|0x57u);
        break;
      }
      default: return 0;
      }
      risc_word(s, 0x02000027u | (wc << 12) | (x << 15) | (0u << 7)); /* vse v0, (x) */
      break;
    }
    /* v28-v30 are caller-saved NEON scratch registers (outside scalar v16-v23). */
    unsigned lane = air_lane_mem_kind((unsigned)v->aux);
    int acc = ((unsigned)v->aux & AIR_LANE_ACCUMULATE) != 0;
    unsigned width = (unsigned)v->imm;
    if (lane == AIR_LANE_SPLAT) {
      if (acc || (width != 1 && width != 2 && width != 4 && width != 8)) return 0;
      unsigned sz = (unsigned)__builtin_ctz(width);
      risc_word(s, 0x4d40c000u | (sz << 10) | (y << 5) | 28u); /* ld1r {v28.<T>}, [y] */
      risc_word(s, 0x3d800000u | (x << 5) | 28u);              /* str q28, [x] */
      break;
    }
    if (lane == AIR_LANE_WIDEN_Z || lane == AIR_LANE_WIDEN_S) {
      unsigned sw = width & 15u, dw = (width >> 4) & 15u;
      if (acc || sw >= dw || (16u / dw) * sw < 4u) return 0;
      unsigned in_bytes = (16u / dw) * sw;
      if (in_bytes == 4u) risc_word(s, 0xbd400000u | (y << 5) | 28u);      /* ldr s28, [y] */
      else if (in_bytes == 8u) risc_word(s, 0xfd400000u | (y << 5) | 28u); /* ldr d28, [y] */
      else return 0;
      uint32_t base = (lane == AIR_LANE_WIDEN_Z) ? 0x2f00a79cu : 0x0f00a79cu; /* uxtl/sxtl v28, v28 */
      for (unsigned cw = sw; cw < dw; cw <<= 1)
        risc_word(s, base | (cw << 19));
      risc_word(s, 0x3d800000u | (x << 5) | 28u); /* str q28, [x] */
      break;
    }
    if (lane == AIR_LANE_NARROW) {
      unsigned sw = width & 15u, dw = (width >> 4) & 15u;
      if (acc || sw <= dw || (16u / sw) * dw < 4u) return 0;
      unsigned out_bytes = (16u / sw) * dw;
      risc_word(s, 0x3dc00000u | (y << 5) | 28u); /* ldr q28, [y] */
      for (unsigned cw = sw; cw > dw; cw >>= 1) {
        unsigned dsz = (unsigned)__builtin_ctz(cw >> 1);
        risc_word(s, 0x0e212b9cu | (dsz << 22)); /* xtn v28, v28 */
      }
      if (out_bytes == 4u) risc_word(s, 0xbd000000u | (x << 5) | 28u);      /* str s28, [x] */
      else if (out_bytes == 8u) risc_word(s, 0xfd000000u | (x << 5) | 28u); /* str d28, [x] */
      else return 0;
      break;
    }
    if (lane == AIR_LANE_ADDW32_LO || lane == AIR_LANE_ADDW32_HI) {
      if (width != 4u) return 0;
      risc_word(s, 0x3dc00000u | (y << 5) | 29u); /* ldr q29, [y] */
      if (acc) risc_word(s, 0x3dc00000u | (x << 5) | 28u); /* ldr q28, [x] */
      else risc_word(s, 0x6e3c1f9cu); /* eor v28.16b, v28.16b, v28.16b */
      risc_word(s, lane == AIR_LANE_ADDW32_LO ? 0x2ebd139cu : 0x6ebd139cu); /* uaddw/uaddw2 */
      risc_word(s, 0x3d800000u | (x << 5) | 28u); /* str q28, [x] */
      break;
    }
    if (lane == AIR_LANE_MADDW_LO || lane == AIR_LANE_MADDW_HI) {
      if (width != 2u) return 0;
      risc_word(s, 0x3dc00000u | (y << 5) | 28u); /* ldr q28, [y] */
      risc_word(s, 0x3dc00000u | (z << 5) | 29u); /* ldr q29, [z] */
      risc_word(s, lane == AIR_LANE_MADDW_LO ? 0x0e7dc39eu : 0x4e7dc39eu); /* smull/smull2 v30.4s */
      risc_word(s, 0x4ea02bdeu); /* saddlp v30.2d, v30.4s */
      if (acc) {
        risc_word(s, 0x3dc00000u | (x << 5) | 28u); /* ldr q28, [x] */
        risc_word(s, 0x4efe879cu);                  /* add v28.2d, v28.2d, v30.2d */
        risc_word(s, 0x3d800000u | (x << 5) | 28u); /* str q28, [x] */
      } else {
        risc_word(s, 0x3d800000u | (x << 5) | 30u); /* str q30, [x] */
      }
      break;
    }
    if (width != 1u && width != 2u && width != 4u && width != 8u) return 0;
    unsigned sz = (unsigned)__builtin_ctz(width);
    if (lane == AIR_LANE_SHL || lane == AIR_LANE_SHR || lane == AIR_LANE_SAR) {
      if (acc) return 0;
      risc_word(s, 0x3dc00000u | (y << 5) | 28u); /* ldr q28, [y] */
      risc_mem(s, 1, w, z, 0, 8, 0, 0, l->tmp);   /* ldr xW, [z] */
      risc_imm(s, l->tmp, 64);
      risc_word(s, 0xeb00001fu | (l->tmp << 16) | (w << 5));            /* cmp xW, xTmp */
      risc_word(s, 0x9a808000u | (w << 16) | (l->tmp << 5) | w);        /* csel xW, xTmp, xW, hi */
      if (lane != AIR_LANE_SHL)
        risc_word(s, 0xcb0003e0u | (w << 16) | w);                      /* neg xW, xW */
      risc_word(s, 0x4e000c00u | (width << 16) | (w << 5) | 29u);       /* dup v29.<T>, wW/xW */
      uint32_t sop = (lane == AIR_LANE_SAR) ? 0x4e204400u : 0x6e204400u;/* sshl / ushl */
      risc_word(s, sop | (sz << 22) | (29u << 16) | (28u << 5) | 28u);
      risc_word(s, 0x3d800000u | (x << 5) | 28u);                       /* str q28, [x] */
      break;
    }
    /* Binary / accumulate lane ops: ACCUMULATE uses dst ([x]) as lhs, [y] as rhs. */
    unsigned lhs_r = acc ? x : y;
    unsigned rhs_r = acc ? y : z;
    risc_word(s, 0x3dc00000u | (lhs_r << 5) | 28u); /* ldr q28, [lhs] */
    risc_word(s, 0x3dc00000u | (rhs_r << 5) | 29u); /* ldr q29, [rhs] */
    uint32_t insn = 0;
    switch (lane) {
    case AIR_LANE_AND:  insn = 0x4e201c00u | (29u<<16) | (28u<<5) | 28u; break;
    case AIR_LANE_ANDN: insn = 0x4e601c00u | (28u<<16) | (29u<<5) | 28u; break; /* bic v28, v29, v28 */
    case AIR_LANE_OR:   insn = 0x4ea01c00u | (29u<<16) | (28u<<5) | 28u; break;
    case AIR_LANE_XOR:  insn = 0x6e201c00u | (29u<<16) | (28u<<5) | 28u; break;
    case AIR_LANE_ADD:  insn = 0x4e208400u | (sz<<22) | (29u<<16) | (28u<<5) | 28u; break;
    case AIR_LANE_SUB:  insn = 0x6e208400u | (sz<<22) | (29u<<16) | (28u<<5) | 28u; break;
    case AIR_LANE_SUBUS:
      if (sz > 1u) return 0;
      insn = 0x6e202c00u | (sz<<22) | (29u<<16) | (28u<<5) | 28u;
      break;
    case AIR_LANE_MUL:
      if (sz > 2u) return 0;
      insn = 0x4e209c00u | (sz<<22) | (29u<<16) | (28u<<5) | 28u;
      break;
    case AIR_LANE_MIN_S:
      if (sz > 2u) return 0;
      insn = 0x4e206c00u | (sz<<22) | (29u<<16) | (28u<<5) | 28u;
      break;
    case AIR_LANE_MAX_S:
      if (sz > 2u) return 0;
      insn = 0x4e206400u | (sz<<22) | (29u<<16) | (28u<<5) | 28u;
      break;
    case AIR_LANE_MIN_U:
      if (sz > 2u) return 0;
      insn = 0x6e206c00u | (sz<<22) | (29u<<16) | (28u<<5) | 28u;
      break;
    case AIR_LANE_MAX_U:
      if (sz > 2u) return 0;
      insn = 0x6e206400u | (sz<<22) | (29u<<16) | (28u<<5) | 28u;
      break;
    case AIR_LANE_FADD:
      if (sz < 2u) return 0;
      insn = 0x4e20d400u | ((sz & 1u)<<22) | (29u<<16) | (28u<<5) | 28u;
      break;
    case AIR_LANE_FSUB:
      if (sz < 2u) return 0;
      insn = 0x4ea0d400u | ((sz & 1u)<<22) | (29u<<16) | (28u<<5) | 28u;
      break;
    case AIR_LANE_FMUL:
      if (sz < 2u) return 0;
      insn = 0x6e20dc00u | ((sz & 1u)<<22) | (29u<<16) | (28u<<5) | 28u;
      break;
    case AIR_LANE_FDIV:
      if (sz < 2u) return 0;
      insn = 0x6e20fc00u | ((sz & 1u)<<22) | (29u<<16) | (28u<<5) | 28u;
      break;
    case AIR_LANE_CMPEQ:
      insn = 0x6e208c00u | (sz<<22) | (29u<<16) | (28u<<5) | 28u;
      break;
    case AIR_LANE_CMPSGE:
      insn = 0x4e203c00u | (sz<<22) | (29u<<16) | (28u<<5) | 28u;
      break;
    case AIR_LANE_CMPSGT:
      insn = 0x4e203400u | (sz<<22) | (29u<<16) | (28u<<5) | 28u;
      break;
    default:
      return 0;
    }
    risc_word(s, insn);
    risc_word(s, 0x3d800000u | (x << 5) | 28u); /* str q28, [x] */
    break;
  }
  case AIR_X64_V128_MOVEMASK:
    if (s->rv || v->aux != 1) return 0;
    /* aux == 1 counts bytes whose MSB is set (0..16), avoiding SWAR popcount
     * for NEON cmeq.16b byte-match reductions and any/all mask checks. */
    risc_word(s, 0x3dc00000u | (x << 5) | 28u); /* ldr  q28, [x] */
    risc_word(s, 0x6f09079cu);                  /* ushr v28.16b, v28.16b, #7 */
    risc_word(s, 0x4e31bb9cu);                  /* addv b28, v28.16b */
    risc_word(s, 0x0e013f80u | x);              /* umov wX, v28.b[0] */
    break;
  case AIR_MEMORY: {
    AirMemoryKind kind=air_memory_kind(v->op, v->aux);
    if ((kind == AIR_MEM_COPY_SNAPSHOT)) return risc_copy_small(l, (unsigned)v->imm);
    if (!s->rv && (kind == AIR_MEM_COMPARE_DIFFERENT) && v->imm >= 16 && v->imm <= 128) {
      /* v28-v30 are caller-saved, outside the scalar FP pool (v16-v23). */
      unsigned size = (unsigned)v->imm;
      for (unsigned j=0; j*16<size; j++) {
        unsigned off = air_cmp_chunk(j,size,16);
        risc_word(s,0x3cc00000 | (off<<12) | (x<<5) | 28); /* ldur q28 */
        risc_word(s,0x3cc00000 | (off<<12) | (y<<5) | 29);
        risc_word(s,0x6e3d1f80 | (j ? 28 : 30)); /* eor vD.16b,v28,v29 */
        if (j) risc_word(s,0x4ebc1fde); /* orr v30.16b,v30,v28 */
      }
      risc_word(s,0x6e30abde); /* umaxv b30,v30.16b */
      risc_word(s,0x0e013fc0 | x); /* umov wX,v30.b[0] */
      risc_icmp(s,x,x,risc_zero(s),AIR_CC_NE);
      break;
    }
    if ((kind == AIR_MEM_FILL_BYTE)) risc_imm(s, z, air_memory_fill_byte(v->aux));
    if ((kind == AIR_MEM_COMPARE_DIFFERENT)) risc_imm(s, w, 0);
    for (unsigned i = 0; i < v->imm; i++) {
      if (!(kind == AIR_MEM_FILL_BYTE))
        risc_mem(s, 1, z, y, i, 1, 0, 0, l->tmp);
      if (!(kind == AIR_MEM_COMPARE_DIFFERENT)) {
        risc_mem(s, 0, z, x, i, 1, 0, 0, l->tmp);
      } else {
        risc_mem(s, 1, l->tmp, x, i, 1, 0, 0, l->tmp);
        risc_bin(s, AIR_XOR, z, z, l->tmp);
        risc_bin(s, AIR_OR, w, w, z);
      }
    }
    if (!(kind == AIR_MEM_COMPARE_DIFFERENT)) return 1;
    risc_icmp(s, x, w, risc_zero(s), AIR_CC_NE);
    break;
  }
  case AIR_STRLEN:
    risc_scan_strlen(l);
    break;
  case AIR_MEMCHR:
    risc_scan_memchr(l);
    break;
  case AIR_WORD_BUILTIN:
    if(!air_word_builtin_is(v,AIR_WORD_OP_POPCNT)){*reason="unsupported target Air word builtin mode";return 0;}
    risc_emit_popcnt(l, x, y, l->tmp);
    break;
  case AIR_BYTE_XLAT:
    risc_emit_byte_xlat(l, v);
    break;
  case AIR_BYTE_SCAN_LUT:
    risc_emit_byte_scan_lut(l);
    break;
  case AIR_GF2P8AFFINE:
    risc_emit_gf2p8affine(l, (uint8_t)(v->imm & 0xffu));
    break;
  case AIR_CLMUL:
    risc_emit_clmul(l, v->aux != 0);
    break;
  case AIR_CUSE:
    risc_emit_cuse(l, v);
    break;
  case AIR_STRCPY:
    risc_emit_strcpy(l);
    break;
  case AIR_BLIT_KEY8:
    risc_emit_blit_key8(l, v);
    break;
  case AIR_CALL:
    if (!risc_call(l, v)) return 0;
    if (l->f->calls[v->aux].ret_f64) risc_fp_width(s, AIR_BITCAST_F2I, x, l->fp_ret, 0, v->type==AIR_F32);
    else risc_mov(s, x, l->int_ret);
    risc_save_call_pins(l, 1);
    break;
  case AIR_RAW_ASM: {
    AirRawAsm *a = &l->f->asms[v->aux];
    if (a->len % (s->rv ? 2 : 4)) { *reason = "unaligned inline assembly"; return 0; }
    a->emit_off = s->len;
    risc_append(s, a->bytes, a->len);
    return 1;
  }
  case AIR_BOUNDS_CHECK:
    if (!l->f->bc_fail_fn) return 1;
    risc_imm(s, y, l->f->bc_base);
    risc_bin(s, AIR_SUB, z, x, y);
    risc_imm(s, y, l->f->bc_span);
    risc_icmp(s, y, z, y, AIR_CC_ULT);
    /* Branch over the slow path and patch after emission. */
    risc_skip(s, y, 1, s->rv ? 2 : 1);
    unsigned outside = s->len;
    risc_relative(s, l->tmp, 1);
    risc_imm(s, y, 3);
    risc_bin(s, AIR_SHR, w, z, y);
    risc_imm(s, y, l->f->bc_shadow);
    risc_bin(s, AIR_ADD, w, w, y);
    risc_mem(s, 1, w, w, 0, 1, 0, 1, l->tmp);
    risc_imm(s, y, 7);
    risc_bin(s, AIR_AND, z, z, y);
    risc_imm(s, y, (unsigned)v->aux);
    risc_bin(s, AIR_ADD, z, z, y);
    risc_icmp(s, w, z, w, AIR_CC_SGT);
    risc_skip(s, w, 1, s->rv ? 2 : 1);
    unsigned within = s->len;
    risc_relative(s, l->tmp, 1);
    risc_save_call_pins(l, 0);
    risc_mov(s, l->int_ret, x);
    risc_mov(s, l->int_ret + 1, y);
    risc_imm(s, y, l->f->bc_fail_fn);
    risc_indirect(s, y, 1);
    risc_save_call_pins(l, 1);
    return !s->failed &&
           risc_patch_relative(s->bytes + outside, s->rv, s->len - outside) &&
           risc_patch_relative(s->bytes + within, s->rv, s->len - within);
  default:
    *reason = "unsupported target Air operation";
    return 0;
  }
  risc_result(l, id, x);
  return 1;
}

static int risc_switch_jump(RiscLayout *l, unsigned target, const unsigned *offs) {
  AirRiscCode *s = l->s;
  unsigned at = s->len;
  risc_relative(s, l->tmp, 1);
  return !s->failed && (!offs ||
         risc_patch_relative(s->bytes + at, s->rv, (int64_t)offs[target] - at));
}

static void risc_switch_cmp_reg(RiscLayout *l, unsigned reg, uint64_t imm, AirCc cc) {
  AirRiscCode *s = l->s;
  unsigned skip = s->rv ? 2 : 1;
  if (!s->rv && arm_skip_cmp_imm(s, reg, imm, cc, skip)) return;
  risc_imm(s, l->t1, imm);
  risc_skip_cmp(s, reg, l->t1, cc, skip);
}

static void risc_switch_index(RiscLayout *l, unsigned dst, uint64_t first);

static int risc_switch_tree(RiscLayout *l, const AirSwitchCase *c, unsigned n,
                            unsigned dft, const unsigned *offs) {
  AirRiscCode *s = l->s;
  if (n <= 3) {
    for (unsigned j = 0; j < n; j++) {
      if (c[j].span) {
        risc_switch_index(l, l->t2, c[j].key);
        risc_switch_cmp_reg(l, l->t2, c[j].span, AIR_CC_ULE);
      } else {
        risc_switch_cmp_reg(l, l->t0, c[j].key, AIR_CC_EQ);
      }
      if (!risc_switch_jump(l, c[j].block, offs)) return 0;
    }
    return risc_switch_jump(l, dft, offs);
  }
  unsigned mid = n / 2;
  risc_switch_cmp_reg(l, l->t0, c[mid].key, AIR_CC_SLT);
  unsigned left = s->len;
  risc_relative(s, l->tmp, 1);
  if (!risc_switch_tree(l, c + mid, n - mid, dft, offs) ||
      !risc_patch_relative(s->bytes + left, s->rv, (int64_t)s->len - left)) return 0;
  return risc_switch_tree(l, c, mid, dft, offs);
}

static void risc_switch_index(RiscLayout *l, unsigned dst, uint64_t first) {
  if (!first) {
    risc_mov(l->s, dst, l->t0);
  } else {
    int64_t delta = (int64_t)(0 - first);
    if (delta >= -2048 && delta <= 2047)
      risc_addr(l->s, dst, l->t0, delta, l->t1);
    else {
      risc_imm(l->s, l->t1, first);
      risc_bin(l->s, AIR_SUB, dst, l->t0, l->t1);
    }
  }
}

static int risc_switch_compact(RiscLayout *l, AirSwitchKind kind,
                               const AirSwitchCompact *p, unsigned dft,
                               const unsigned *offs) {
  const AirSwitchRun *r = p->runs;
  if (kind == AIR_SWITCH_BITS) {
    AirRiscCode *s = l->s;
    risc_switch_index(l, l->t2, r->first);
    if (p->guarded) {
      risc_switch_cmp_reg(l, l->t2, r->last - r->first, AIR_CC_UGT);
      if (!risc_switch_jump(l, dft, offs)) return 0;
    }
    risc_imm(s, l->t1, p->mask);
    risc_bin(s, AIR_SHR, l->t1, l->t1, l->t2);
    if (s->rv) {
      risc_word(s, rv_i(0x7013, l->t1, l->t1, 1)); /* andi */
      risc_skip(s, l->t1, 0, 2);
    } else {
      /* Only bit zero of the shifted case mask determines membership.
       * Keep the same range guard and full-reach jump to the hit body. */
      arm_skip_bit(s, l->t1, 0, 0);
    }
    if (!risc_switch_jump(l, r->target, offs)) return 0;
  } else if (!p->guarded) {
    dft = r->target;
  } else for (unsigned j = 0; j < p->nruns; j++, r++) {
    if (r->first == r->last) {
      risc_switch_cmp_reg(l, l->t0, r->first, AIR_CC_EQ);
    } else {
      risc_switch_index(l, l->t2, r->first);
      risc_switch_cmp_reg(l, l->t2, r->last - r->first, AIR_CC_ULE);
    }
    if (!risc_switch_jump(l, r->target, offs)) return 0;
  }
  return risc_switch_jump(l, dft, offs);
}

static int risc_emit_switch(RiscLayout *l, const AirBlock *b, const unsigned *offs) {
  const AirFunction *f = l->f;
  AirRiscCode *s = l->s;
  const AirSwitch *sw = &f->switches[b->target];
  unsigned dft = air_switch_case_body(f, sw->default_block);
  const AirSwitchCase *c = sw->count ? f->switch_cases + sw->start : NULL;
  AirSwitchCompact compact;
  AirSwitchKind kind = air_switch_compact(f, b, &compact);
  risc_read(l, b->result, l->t0);
  if (kind != AIR_SWITCH_GENERAL)
    return risc_switch_compact(l, kind, &compact, dft, offs);
  AirSwitchPlan p = air_switch_plan(f, b);
  if (!p.span) return risc_switch_tree(l, c, sw->count, dft, offs);
  risc_switch_index(l, l->t0, p.first);
  if (p.guarded) {
    risc_switch_cmp_reg(l, l->t0, p.span, AIR_CC_UGE);
    if (!risc_switch_jump(l, dft, offs)) return 0;
  }
  unsigned addr = s->len;
  risc_relative(s, l->t1, 0);
  if (s->rv) {
    risc_word(s, rv_i(0x1013, l->t0, l->t0, 2)); /* slli */
    risc_bin(s, AIR_ADD, l->t0, l->t1, l->t0);
    risc_mem(s, 1, l->t0, l->t0, 0, 4, 0, 1, l->tmp);
  } else {
    /* ldrsw Xt, [Xn, Xm, lsl #2] */
    risc_word(s, arm_reg_offset(0xb8a00800, l->t0, l->t1, l->t0, 3, 1));
  }
  risc_bin(s, AIR_ADD, l->t0, l->t1, l->t0);
  risc_indirect(s, l->t0, 0);
  unsigned table = s->len;
  if (s->failed || !risc_patch_relative(s->bytes + addr, s->rv, (int64_t)table - addr)) return 0;
  for (unsigned i = 0, j = 0; i < p.span; i++) {
    unsigned dst = air_switch_table_target(c, sw->count, &j, p.first + i, dft);
    risc_word(s, offs ? (uint32_t)((int64_t)offs[dst] - table) : 0);
  }
  return !s->failed;
}

/* Compare the AND result directly against x0. RV64 has no flags.
 * ANDI sign-extends imm12 to XLEN: don't use a negative immediate when
 * a 32-bit mask was truncated, since operand high bits can be live. */
static void rv_emit_masked_branch(RiscLayout *l, const AirBlock *b, unsigned skip_or_short,
                                  int branch_only, int invert) {
  AirRiscCode *s = l->s;
  AirMaskedBranch p = air_selected_masked_branch(l->f, b);
  int want_eq = (p.equal != 0) ^ (invert != 0);
  unsigned lhs = risc_operand(l, p.a, l->t0);
  int64_t imm = (int64_t)p.mask;
  if (p.literal && imm >= (p.width == 64 ? -2048 : 0) && imm <= 2047) {
    risc_word(s, rv_i(0x7013, l->t0, lhs, imm)); /* andi */
  } else {
    unsigned rhs = l->t1;
    if (p.literal) risc_imm(s, rhs, p.mask);
    else rhs = risc_operand(l, p.b, rhs);
    risc_word(s, rv_r(0x7033, l->t0, lhs, rhs)); /* and */
    if (!p.literal && p.width == 32)
      risc_word(s, rv_i(0x1b, l->t0, l->t0, 0)); /* addiw: truncate for zero test */
  }
  if (branch_only)
    risc_word(s, rv_branch(l->t0, !want_eq, 0));
  else
    risc_skip(s, l->t0, want_eq, skip_or_short);
}

/* Emit AArch64 masked branch: either a direct TBZ/TBNZ/B.cond (when branch_only
 * is set by pass-2 relaxation) or a short skip over a full-range B slot.
 * Returns 1 if the emitted direct branch uses TBZ/TBNZ (imm14), 0 for B.cond (imm19). */
static int arm_emit_masked_branch(RiscLayout *l, const AirBlock *b, int branch_only, int invert) {
  AirRiscCode *s = l->s;
  AirMaskedBranch p = air_selected_masked_branch(l->f, b);
  int want_eq = (p.equal != 0) ^ (invert != 0);
  unsigned lhs = risc_operand(l, p.a, l->t0);
  uint32_t enc;
  if (p.literal && risc_a64_test_bit(p.mask)) {
    if (branch_only) arm_tbz_taken(s, lhs, risc_ctz64(p.mask), !want_eq);
    else arm_skip_bit(s, lhs, risc_ctz64(p.mask), want_eq);
    return 1;
  }
  if (p.literal && arm_encode_bitmask(p.mask, &enc)) {
    risc_word(s, 0xf200001fu | enc | (lhs << 5)); /* tst Xn, #mask */
  } else {
    unsigned rhs = l->t1;
    if (p.literal) risc_imm(s, rhs, p.mask);
    else rhs = risc_operand(l, p.b, rhs);
    risc_word(s, arm_r(p.width > 32 ? 0xea000000u : 0x6a000000u,
                      31, lhs, rhs)); /* tst */
  }
  if (branch_only)
    risc_word(s, 0x54000000u | (unsigned)(!want_eq)); /* b.eq (0) or b.ne (1) */
  else
    risc_word(s, 0x54000000u | (2u << 5) | (unsigned)want_eq);
  return 0;
}

enum {
  BR_PLAN_FAR = 0, BR_PLAN_MED = 1, BR_PLAN_SHORT = 2
};

enum {
  BR_FIX_REL = 0, BR_FIX_RV_JAL = 1, BR_FIX_RV_B = 2,
  BR_FIX_ARM_B19 = 3, BR_FIX_ARM_B14 = 4
};

typedef struct {
  unsigned site;
  unsigned target;
  uint8_t kind;
} RiscBranchFixup;

static int risc_emit_blocks(RiscLayout *l, int frameless, int keep_value_offsets,
                            const uint8_t *br_plan, RiscBranchFixup *fix,
                            unsigned *nfix, unsigned max_fix, const char **reason) {
  const AirFunction *f = l->f;
  AirAllocation *a = l->a;
  AirOffsets *off = l->off;
  AirRiscCode *s = l->s;
  for (unsigned k = 0; k < f->nb; k++) {
    const AirBlock *b = &f->block[k];
    off->block[k] = s->len;
    s->pair_fence = s->len;
    s->pair_allow = 0;
    unsigned tail_idx = ~0u;
    if (b->exit == AIR_RET && b->result >= b->start && b->result < b->end &&
        f->v[b->result].op == AIR_CALL && risc_tail_call_eligible(l, &f->v[b->result])) {
      int last_live = 1;
      for (unsigned t = b->result + 1; t < b->end; t++)
        if (f->v[t].op != AIR_NOP) { last_live = 0; break; }
      if (last_live) tail_idx = b->result;
    }
    int tail_returned = 0;
    for (unsigned i = b->start; i < b->end; i++) {
      if (keep_value_offsets) off->value[i] = s->len;
      if (i == tail_idx) {
        if (!risc_tail_call(l, &f->v[i], frameless) || s->failed) {
          s->rejected_line = (unsigned)f->v[i].line;
          return 0;
        }
        tail_returned = 1;
        continue;
      }
      if (!a->last[i]) continue;
      if ((!keep_value_offsets && f->v[i].op == AIR_LADDR &&
           !risc_record_label(off, s->len, (unsigned)f->v[i].aux)) ||
          !risc_value(l, i, reason) || s->failed) {
        s->rejected_line = (unsigned)f->v[i].line;
        return 0;
      }
    }
    off->end[k] = s->len;
    switch (b->exit) {
    case AIR_NEXT: break;
    case AIR_RET:
      if (!tail_returned) {
        if (f->ret_f64) {
          risc_read(l, b->result, l->int_ret);
          risc_fp_width(s, AIR_BITCAST_I2F, l->fp_ret, l->int_ret, 0, f->v[b->result].type == AIR_F32);
        } else {
          risc_read(l, b->result, l->int_ret);
        }
        if (frameless) risc_return(l);
        else risc_epilogue(l);
      }
      break;
    case AIR_SWITCH:
      if (!risc_emit_switch(l, b, NULL)) return 0;
      break;
    case AIR_JMPI:
      risc_read(l, b->result, l->t0);
      risc_indirect(s, l->t0, 0);
      break;
    case AIR_JNZ: {
      unsigned true_t = b->target;
      unsigned false_t = air_jnz_false(b, k);
      int invert = (true_t == k + 1u && false_t != k + 1u);
      unsigned br_target = invert ? false_t : true_t;
      unsigned fall_target = invert ? true_t : false_t;
      uint8_t plan = br_plan ? br_plan[k] : BR_PLAN_FAR;
      int direct = (plan == BR_PLAN_SHORT);
      unsigned skip_n = s->rv ? (plan == BR_PLAN_MED ? 1u : 2u) : 1u;
      int arm_tbz = 0;
      if (a->spill[b->result] == AIR_MASKED_BRANCH_FUSED) {
        if (s->rv) rv_emit_masked_branch(l, b, skip_n, direct, invert);
        else arm_tbz = arm_emit_masked_branch(l, b, direct, invert);
      } else if (a->spill[b->result] == AIR_CMP_JNZ_FUSED) {
        const AirValue *cv = &f->v[b->result];
        const AirValue *left = &f->v[cv->a], *right = &f->v[cv->b];
        AirCc cc = invert ? risc_invert_cc((AirCc)cv->aux) : (AirCc)cv->aux;
        int cmp32 = risc_is_int32(left->type) && risc_is_int32(right->type);
        uint64_t limm = cmp32 ? (left->imm & UINT32_MAX) : left->imm;
        uint64_t rimm = cmp32 ? (right->imm & UINT32_MAX) : right->imm;
        if (!s->rv && left->op == AIR_IMM && right->op != AIR_IMM && risc_a64_cmp_imm(limm)) {
          unsigned rb = risc_operand(l, cv->b, l->t1);
          if (direct) {
            if (!arm_cmp_imm_branch_taken(s, rb, limm, risc_swap_cc(cc), cmp32))
              arm_cmp_branch_taken(s, risc_operand(l, cv->a, l->t0), rb, cc, cmp32);
          } else if (!arm_skip_cmp_imm_width(s, rb, limm, risc_swap_cc(cc), skip_n, cmp32)) {
            risc_skip_cmp_width(s, risc_operand(l, cv->a, l->t0), rb, cc, skip_n, cmp32);
          }
        } else {
          unsigned ra = risc_operand(l, cv->a, l->t0);
          if (!s->rv && right->op == AIR_IMM && risc_a64_cmp_imm(rimm) &&
              (direct ? arm_cmp_imm_branch_taken(s, ra, rimm, cc, cmp32)
                      : arm_skip_cmp_imm_width(s, ra, rimm, cc, skip_n, cmp32)))
            ;
          else {
            unsigned rb = risc_operand(l, cv->b, l->t1);
            if (direct) {
              if (s->rv) risc_word(s, rv_branch_cc_taken(ra, rb, cc, 0));
              else arm_cmp_branch_taken(s, ra, rb, cc, cmp32);
            } else {
              risc_skip_cmp_width(s, ra, rb, cc, skip_n, cmp32);
            }
          }
        }
      } else {
        int val32 = risc_is_int32(f->v[b->result].type);
        unsigned ra = risc_operand(l, b->result, l->t0);
        if (direct) {
          if (s->rv) risc_word(s, rv_branch(ra, !invert, 0));
          else arm_cbz_taken(s, ra, !invert, val32);
        } else {
          risc_skip_width(s, ra, invert, skip_n, val32);
        }
      }
      if (direct) {
        uint8_t fkind = s->rv ? BR_FIX_RV_B : (arm_tbz ? BR_FIX_ARM_B14 : BR_FIX_ARM_B19);
        if (fix && *nfix < max_fix)
          fix[(*nfix)++] = (RiscBranchFixup){s->len - 4u, br_target, fkind};
      } else if (s->rv && plan == BR_PLAN_MED) {
        unsigned site = s->len;
        risc_word(s, rv_jal_x0(0));
        if (fix && *nfix < max_fix)
          fix[(*nfix)++] = (RiscBranchFixup){site, br_target, BR_FIX_RV_JAL};
      } else {
        unsigned site = s->len;
        risc_relative(s, l->tmp, 1);
        if (fix && *nfix < max_fix)
          fix[(*nfix)++] = (RiscBranchFixup){site, br_target, BR_FIX_REL};
      }
      if (fall_target != k + 1u) {
        unsigned fsite = s->len;
        risc_relative(s, l->tmp, 1);
        if (fix && *nfix < max_fix)
          fix[(*nfix)++] = (RiscBranchFixup){fsite, fall_target, BR_FIX_REL};
      }
      break;
    }
    case AIR_JMP:
      if (b->target == k + 1) break;
      if (s->rv && br_plan && br_plan[k] >= BR_PLAN_MED) {
        unsigned site = s->len;
        risc_word(s, rv_jal_x0(0));
        if (fix && *nfix < max_fix)
          fix[(*nfix)++] = (RiscBranchFixup){site, b->target, BR_FIX_RV_JAL};
      } else {
        unsigned site = s->len;
        risc_relative(s, l->tmp, 1);
        if (fix && *nfix < max_fix)
          fix[(*nfix)++] = (RiscBranchFixup){site, b->target, BR_FIX_REL};
      }
      break;
    case AIR_TRAP: risc_trap(s); break;
    case AIR_EXIT_COUNT: break;
    }
  }
  return !s->failed;
}

/* A client profile may not claim a GPR whose role the backend fixes:
 * SP/FP/link, the per-function scratch set, AArch64 TLS (x28) and platform
 * (x18), or RV64 thread pointer (x4). x28 may stay in the saved mask because
 * the native AArch64 ABI already preserves it. FP register numbers live in a
 * separate bank and are not matched against GPR roles. */
static int risc_gpr_fixed(const RiscLayout *l, unsigned r, int saved) {
  if (r == l->tmp || r == l->t0 || r == l->t1 || r == l->t2 || r == l->t3)
    return 1;
  /* SP/FP/link are frame-managed and always preserved; they are fixed only
   * as argument/result homes. */
  if (!saved && (r == l->sp || r == l->fp || r == l->link)) return 1;
  if (!l->s->rv) {
    if (r == 18) return 1;
    if (r == 28 && !saved) return 1;
  } else if (r == 4) {
    return 1;
  }
  return 0;
}

static int risc_abi_fixed_roles_ok(const RiscLayout *l, const char **reason) {
  const RiscAbiView *v = &l->abi;
  for (unsigned i = 0; i < v->n_int_args; i++)
    if (risc_gpr_fixed(l, v->int_args[i], 0)) {
      *reason = "ABI profile claims a fixed architectural register";
      return 0;
    }
  if (risc_gpr_fixed(l, v->int_ret, 0)) {
    *reason = "ABI profile claims a fixed architectural register";
    return 0;
  }
  uint64_t m = v->saved_gpr_mask;
  while (m) {
    unsigned r = (unsigned)__builtin_ctzll(m);
    m &= m - 1;
    if (risc_gpr_fixed(l, r, 1)) {
      *reason = "ABI profile claims a fixed architectural register";
      return 0;
    }
  }
  return 1;
}

static int risc_generate_trial(const AirFunction *f, AirAllocation *a, AirOffsets *off,
                              AirRiscCode *s, const char **reason, int allow_frameless,
                              int keep_value_offsets, int cross) {
  RiscLayout l = {.s=s, .f=f, .a=a, .off=off, .cross=cross};
  if (cross && (f->nvars > 1024 || f->nb > 2048)) return 0;
  s->failed = 0;
  s->len = 0;
  /* Covers both the public compiler and the trusted layout/tier callers.
   * Neither can hand unknown metadata to an emitter that masks aux bits. */
  for (unsigned i = 0; i < f->nv; ++i) {
    if (!air_native_mem_mode_valid(f, i)) {
      *reason = "invalid AIR memory mode";
      s->rejected_line = (unsigned)f->v[i].line;
      return 0;
    }
  }
  if (s->rv) {
    l.sp = 2; l.fp = 8; l.link = 1;
    l.t0 = 28; l.t1 = 29; l.t2 = 30; l.t3 = 31; l.tmp = 7;
    l.int_ret = l.fp_ret = 10;
  } else {
    l.sp = 31; l.fp = 29; l.link = 30;
    unsigned scratch[5], count = 0;
    for (unsigned r = 8; r <= 17 && count < 5; r++)
      if (!risc_pinned(f, r)) scratch[count++] = r;
    if (count < 5) {
      *reason = "insufficient target scratch registers";
      return 0;
    }
    l.t0 = scratch[0]; l.t1 = scratch[1]; l.t2 = scratch[2];
    l.t3 = scratch[3]; l.tmp = scratch[4];
  }
  risc_abi_view_init(f, s->rv, &l.abi);
  if (cross && l.abi.explicit_profile) return 0;
  l.int_ret = l.abi.int_ret;
  l.fp_ret = l.abi.fp_ret;
  if (!risc_abi_fixed_roles_ok(&l, reason)) return 0;
  for (int i = 0; i < f->npins; i++) {
    unsigned p = (unsigned)f->pin_regs[i];
    if (p == l.sp || p == l.fp || p == l.link ||
        p == l.tmp || p == l.t0 || p == l.t1 || p == l.t2 || p == l.t3) {
      *reason = "explicit register conflicts with target scratch or frame register";
      return 0;
    }
  }
  if (!risc_offsets(off, f, keep_value_offsets) || !risc_allocate(&l)) {
    risc_free_loop_depths(&l);
    return 0;
  }
  int frameless = allow_frameless && risc_can_omit_frame(&l);
  if (!frameless) risc_prologue(&l);
  unsigned body_start = s->len;

  uint8_t br_plan_stack[256];
  uint8_t *br_plan = NULL;
  if (f->nb > 1) {
    if (f->nb <= sizeof br_plan_stack) {
      memset(br_plan_stack, BR_PLAN_FAR, f->nb);
      br_plan = br_plan_stack;
    } else {
      br_plan = calloc(f->nb, 1);
      if (!br_plan) { risc_free_loop_depths(&l); return 0; }
    }
  }

  RiscBranchFixup fix_stack[256];
  unsigned max_fix = f->nb * 2u, nfix = 0;
  RiscBranchFixup *fix = f->nb <= 128u
      ? fix_stack
      : (RiscBranchFixup *)malloc((size_t)max_fix * sizeof *fix);
  if (!fix) {
    if (br_plan != br_plan_stack) free(br_plan);
    risc_free_loop_depths(&l);
    return 0;
  }

  if (!risc_emit_blocks(&l, frameless, keep_value_offsets, br_plan, fix, &nfix, max_fix, reason)) {
    if (fix != fix_stack) free(fix);
    if (br_plan != br_plan_stack) free(br_plan);
    risc_free_loop_depths(&l);
    return 0;
  }

  /* Two-pass monotonic branch relaxation for both AArch64 and RV64: pass 1
   * emits worst-case long slots (8B/12B), so pass 2 contractions strictly
   * shorten every branch displacement. */
  if (br_plan) {
    int relax = 0;
    for (unsigned k = 0; k < f->nb; k++) {
      const AirBlock *b = &f->block[k];
      if (b->exit != AIR_JNZ && (!s->rv || b->exit != AIR_JMP || b->target == k + 1)) continue;
      unsigned block_next = k + 1 < f->nb ? off->block[k + 1] : s->len;
      if (b->exit == AIR_JNZ) {
        unsigned true_t = b->target;
        unsigned false_t = air_jnz_false(b, k);
        int invert = (true_t == k + 1u && false_t != k + 1u);
        unsigned br_target = invert ? false_t : true_t;
        unsigned fall_target = invert ? true_t : false_t;
        unsigned extra_false = (fall_target != k + 1u) ? (s->rv ? 8u : 4u) : 0u;
        unsigned br_site = block_next - extra_false - (s->rv ? 12u : 8u);
        int64_t d_short = (int64_t)off->block[br_target] - (int64_t)br_site;
        if (s->rv) {
          int64_t d_med = (int64_t)off->block[br_target] - (int64_t)(br_site + 4u);
          if (d_short >= -4096 && d_short <= 4094) {
            br_plan[k] = BR_PLAN_SHORT;
            relax = 1;
          } else if (d_med >= -(1 << 20) && d_med < (1 << 20)) {
            br_plan[k] = BR_PLAN_MED;
            relax = 1;
          }
        } else {
          int is_tbz = 0;
          if (a->spill[b->result] == AIR_MASKED_BRANCH_FUSED) {
            AirMaskedBranch p = air_selected_masked_branch(f, b);
            is_tbz = p.literal && risc_a64_test_bit(p.mask);
          }
          int64_t lim = is_tbz ? 32768 : (1 << 20);
          if (d_short >= -lim && d_short <= lim - 4) {
            br_plan[k] = BR_PLAN_SHORT;
            relax = 1;
          }
        }
      } else {
        /* RV64 AIR_JMP -> JAL x0 */
        unsigned br_site = block_next - 8u;
        int64_t d_med = (int64_t)off->block[b->target] - (int64_t)br_site;
        if (d_med >= -(1 << 20) && d_med < (1 << 20)) {
          br_plan[k] = BR_PLAN_MED;
          relax = 1;
        }
      }
    }
    if (relax) {
      s->len = body_start;
      off->nblob_refs = 0;
      off->nlabels = 0;
      nfix = 0;
      if (!risc_emit_blocks(&l, frameless, keep_value_offsets, br_plan, fix, &nfix, max_fix, reason)) {
        if (fix != fix_stack) free(fix);
        if (br_plan != br_plan_stack) free(br_plan);
        risc_free_loop_depths(&l);
        return 0;
      }
    }
  }

  int ok = 1;
  for (unsigned i = 0; ok && i < off->nlabels; i++) {
    const AirRiscLabelRef *ref = &off->labels[i];
    if (!risc_patch_relative(s->bytes + ref->site, s->rv,
                             (int64_t)off->block[ref->target] - ref->site)) ok = 0;
  }
  if (keep_value_offsets) {
    for (unsigned k = 0; ok && k < f->nb; k++) {
      const AirBlock *b = &f->block[k];
      for (unsigned i = b->start; i < b->end; i++) {
        if (a->last[i] && f->v[i].op == AIR_LADDR) {
          unsigned site = off->value[i];
          if (!risc_patch_relative(s->bytes + site, s->rv, (int64_t)off->block[f->v[i].aux] - site)) {
            ok = 0;
            break;
          }
        }
      }
    }
  }
  for (unsigned i = 0; ok && i < nfix; i++) {
    unsigned site = fix[i].site;
    unsigned target = fix[i].target;
    int64_t delta = (int64_t)off->block[target] - (int64_t)site;
    switch (fix[i].kind) {
    case BR_FIX_REL:
      if (!risc_patch_relative(s->bytes + site, s->rv, delta)) ok = 0;
      break;
    case BR_FIX_RV_JAL:
      if ((delta & 1) || delta < -(1 << 20) || delta >= (1 << 20)) ok = 0;
      else risc_write_word(s->bytes + site, rv_jal_x0(delta));
      break;
    case BR_FIX_RV_B:
      if (!rv_patch_branch(s->bytes + site, delta)) ok = 0;
      break;
    case BR_FIX_ARM_B19:
      if (!arm_patch_branch19(s->bytes + site, delta)) ok = 0;
      break;
    case BR_FIX_ARM_B14:
      if (!arm_patch_tbz(s->bytes + site, delta)) ok = 0;
      break;
    default:
      ok = 0;
      break;
    }
  }
  if (fix != fix_stack) free(fix);
  if (br_plan != br_plan_stack) free(br_plan);
  if (!ok) { risc_free_loop_depths(&l); return 0; }
  /* Only switch terminators are re-emitted after all target offsets are known.
   * Position-independent table entries need no host/linker relocations. */
  if (f->nswitches) {
    unsigned total = s->len;
    for (unsigned k = 0; k < f->nb; k++) {
      const AirBlock *b = &f->block[k];
      if (b->exit != AIR_SWITCH) continue;
      s->len = off->end[k];
      if (!risc_emit_switch(&l, b, off->block) ||
          s->len != (k + 1 < f->nb ? off->block[k + 1] : total)) {
        risc_free_loop_depths(&l);
        return 0;
      }
    }
    s->len = total;
  }
  risc_free_loop_depths(&l);
  return 1;
}

/* The embedded caller walks the frame chain even for leaf functions. */
static int risc_generate_mode(const AirFunction *f, AirAllocation *a, AirOffsets *off,
                              AirRiscCode *s, const char **reason, int allow_frameless,
                              int keep_value_offsets) {
  return risc_generate_trial(f, a, off, s, reason, allow_frameless, keep_value_offsets, 0);
}

static inline int risc_generate(const AirFunction *f, AirAllocation *a, AirOffsets *off,
                                AirRiscCode *s, const char **reason) {
  return risc_generate_mode(f, a, off, s, reason, 0, 1);
}
