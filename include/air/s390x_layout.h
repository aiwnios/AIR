/* Native Linux-on-Z (s390x, 64-bit big-endian ELF ABI) layout, allocation,
 * and instruction selection for Air IR.
 * Uses z10+ baseline 64-bit instructions (z/Architecture) so emitted code runs
 * cleanly on z10, z196+, and QEMU user-mode emulation. */
#pragma once
#include "block_cfg.h"
#include "block_loop_info.h"
#include "atomic_rmw.h"
#include "emitters/s390x.h"
#include "masked_branch.h"
#include "coproc.h"
#  include <air/rules/rewrite_target.h>

/* Cost/availability hooks stay here; the target rules hold the decision. */
static inline int risc_s390x_shift_immediate(uint64_t imm) {
  return air_s390x_target_s390x_shift_imm(imm);
}
static inline int risc_s390x_add_imm16(int64_t imm) {
  return air_s390x_target_s390x_add_imm16((uint64_t)imm);
}
static inline int risc_s390x_add_imm32(int64_t imm) {
  return air_s390x_target_s390x_add_imm32((uint64_t)imm);
}
static inline int risc_s390x_disp20(int64_t imm) {
  return s390x_disp20_ok(imm) && air_s390x_target_s390x_address_disp20((uint64_t)imm);
}
#include <string.h>

typedef struct {
  unsigned site;
  int data_idx;
  int64_t extra;
  uint8_t plt; /* relocation is a call target (R_390_PLT32DBL), not larl data */
} AirS390xBlobRef;

typedef struct {
  unsigned site, target;
} AirS390xLabelRef;

typedef struct {
  unsigned *value, *end, *block;
  unsigned vcap, bcap;
  AirS390xBlobRef *blob_refs;
  unsigned nblob_refs, blob_cap;
  AirS390xLabelRef *labels;
  unsigned nlabels, label_cap;
} AirS390xOffsets;

typedef struct {
  unsigned reg;
  int stack;
  int fp;
} S390xArg;

typedef struct {
  unsigned gi, fi;
  int stack;
} S390xArgs;

/* Per-compilation s390x ABI view. With no client profile it reproduces the
 * native Linux-on-Z descriptor exactly; an AirAbiProfile replaces argument
 * and result placement and the callee-saved GPR set. */
typedef struct {
  unsigned char explicit_profile;
  unsigned n_int_args;
  unsigned int_args[8];
  unsigned n_fp_args;
  unsigned fp_args[8];
  unsigned int_ret, fp_ret;
  uint64_t saved_gpr_mask;
  uint64_t saved_fp_mask; /* carried; FP SSA pooling stays native */
} S390xAbiView;

static void s390x_abi_view_native(S390xAbiView *v) {
  memset(v, 0, sizeof *v);
  static const unsigned ia[] = {2, 3, 4, 5, 6};
  static const unsigned fa[] = {0, 2, 4, 6};
  for (unsigned i = 0; i < sizeof ia / sizeof *ia; i++)
    v->int_args[v->n_int_args++] = ia[i];
  for (unsigned i = 0; i < sizeof fa / sizeof *fa; i++)
    v->fp_args[v->n_fp_args++] = fa[i];
  v->int_ret = 2; /* r2 */
  v->fp_ret = 0;  /* f0 */
  v->saved_gpr_mask = UINT64_C(0xff) << 6; /* r6..r13 */
  v->saved_fp_mask = UINT64_C(0xff) << 8;  /* f8..f15 */
}

static int s390x_abi_view_from_profile(const AirAbiProfile *p, S390xAbiView *v) {
  if (!p || p->arch != AIR_ARCH_S390X || !air_abi_profile_shape_valid(p)) return 0;
  if (p->n_int_arg_regs > 8 || p->n_fp_arg_regs > 8 ||
      p->n_int_ret_regs < 1 || p->n_fp_ret_regs < 1) return 0;
  for (unsigned i = 0; i < p->n_int_arg_regs; i++)
    if (p->int_arg_regs[i] >= 16) return 0;
  for (unsigned i = 0; i < p->n_fp_arg_regs; i++)
    if (p->fp_arg_regs[i] >= 16) return 0;
  if (p->int_ret_regs[0] >= 16 || p->fp_ret_regs[0] >= 16) return 0;
  memset(v, 0, sizeof *v);
  v->explicit_profile = 1;
  v->n_int_args = p->n_int_arg_regs;
  for (unsigned i = 0; i < p->n_int_arg_regs; i++)
    v->int_args[i] = p->int_arg_regs[i];
  v->n_fp_args = p->n_fp_arg_regs;
  for (unsigned i = 0; i < p->n_fp_arg_regs; i++)
    v->fp_args[i] = p->fp_arg_regs[i];
  v->int_ret = p->int_ret_regs[0];
  v->fp_ret = p->fp_ret_regs[0];
  /* r0/r1 have no save-area slots, r14 is the link register and r15 is SP;
   * those are always handled by the frame sequence itself. */
  v->saved_gpr_mask = p->callee_saved_gpr_mask & UINT64_C(0x3ffc);
  v->saved_fp_mask = p->callee_saved_fp_mask & UINT64_C(0xffff);
  return 1;
}

static int s390x_abi_view_same(const S390xAbiView *a, const S390xAbiView *b) {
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

static void s390x_abi_view_init(const AirFunction *f, S390xAbiView *v) {
  int mapped = 0;
  if (f && f->abi_profile && s390x_abi_view_from_profile(f->abi_profile, v)) {
    mapped = 1;
  } else if (f) {
    AirAbiProfile resolved;
    if (air_abi_resolve_function(f, &resolved) &&
        s390x_abi_view_from_profile(&resolved, v))
      mapped = 1;
  }
  if (!mapped && air_abi_profile_depth() &&
      s390x_abi_view_from_profile(air_abi_current_profile(), v))
    mapped = 1;
  if (!mapped) { s390x_abi_view_native(v); return; }
  S390xAbiView native;
  s390x_abi_view_native(&native);
  if (s390x_abi_view_same(v, &native)) *v = native;
}

typedef struct {
  AirS390xCode *s;
  const AirFunction *f;
  AirAllocation *a;
  AirS390xOffsets *off;
  S390xAbiView abi;
  unsigned sp, fp, link, t0, t1, t2, t3, tmp, r0, int_ret, fp_ret;
  unsigned ftmp0, ftmp1;
  unsigned spill, vars, pins, args, frame, saved, pin_addrs, pin_calls, size;
  unsigned nhomed_args;
  uint32_t arg_live_mask;
  uint8_t arg_live_reg[32];
  uint8_t arg_live_fp[32];
  uint8_t arg_home_slot[32];
  unsigned homed_fpr_args[4]; /* incoming f0/f2/f4/f6 argument ordinals plus one */
  int8_t var_reg[256];        /* promoted callee-saved GPR for AirVar, or -1 */
  uint32_t var_reg_mask;      /* bitmask of GPRs reserved for promoted AirVars */
  unsigned blk_start;         /* current block start during emission */
  uint8_t vr_spill_bank;      /* leaf VX: %v24..%v31 (16 x 64-bit via VLVGG/VLGVG) */
  uint8_t ar_spill_bank;      /* leaf non-VX: %a6..%a15 (5 x 64-bit via SAR/EAR) */
  unsigned spill_bank_cap;    /* 16 (VR), 5 (AR), or 0 (memory) */
} S390xLayout;

enum {
  S390X_STACK_HEADER_SIZE = 160,
  S390X_CMP_JNZ_FUSED = -4,
  S390X_ADDR_FOLDED = -5,
  S390X_VGET_FOLDED = -6,
  S390X_ARG_FOLDED = -7
};

static S390xArg s390x_arg_loc(const S390xAbiView *abi, S390xArgs *used, int fp) {
  if (fp && used->fi < abi->n_fp_args)
    return (S390xArg){abi->fp_args[used->fi++], -1, 1}; /* f0, f2, f4, f6 */
  if (!fp && used->gi < abi->n_int_args)
    return (S390xArg){abi->int_args[used->gi++], -1, 0}; /* r2..r6 */
  S390xArg arg = {0, S390X_STACK_HEADER_SIZE + used->stack, 0};
  used->stack += 8;
  return arg;
}

static int s390x_pinned(const AirFunction *f, unsigned reg) {
  for (int p = 0; p < f->npins; p++)
    if (f->pin_regs[p] == (int)reg) return 1;
  return 0;
}

static int s390x_clobbers(AirOp op, int aux) {
  return op == AIR_CALL || op == AIR_RAW_ASM || op == AIR_BOUNDS_CHECK ||
         op == AIR_ATOMIC_RMW || op == AIR_ATOMIC_CAS || op == AIR_BITOP ||
         air_memory_is(op, aux, AIR_MEM_FILL_BYTE) || air_memory_is(op, aux, AIR_MEM_COMPARE_DIFFERENT) ||
         op == AIR_STRLEN || op == AIR_MEMCHR ||
         op == AIR_BYTE_XLAT || op == AIR_BYTE_SCAN_LUT || op == AIR_GF2P8AFFINE ||
         op == AIR_CLMUL || op == AIR_CUSE || op == AIR_STRCPY || op == AIR_BLIT_KEY8 ||
         op == AIR_V128_BIN_MEM || op == AIR_V128_LANE_MEM ||
         op == AIR_V128_FMA_ACCUM_MEM || op == AIR_U2F || op == AIR_F2U;
}

static void s390x_plan_args(S390xLayout *l) {
  const AirFunction *f = l->f;
  const AirAllocation *a = l->a;
  l->arg_live_mask = 0;
  l->nhomed_args = f->argc;
  if (!f->argc || f->argc > 32 || f->is_vararg || f->nasms || f->bc_fail_fn)
    return;

  int block0_reentered = air_cfg_entry_reentered(f, a);

  int has_clobber = 0;
  for (unsigned i = 0; i < f->nv; i++) {
    if (a->last[i] && s390x_clobbers(f->v[i].op, f->v[i].aux)) {
      has_clobber = 1;
      break;
    }
  }
  if (has_clobber) {
    if (block0_reentered) return;
    const AirBlock *b0 = &f->block[0];
    unsigned first_clobber = b0->end;
    for (unsigned i = b0->start; i < b0->end; i++) {
      if (a->last[i] && s390x_clobbers(f->v[i].op, f->v[i].aux)) {
        first_clobber = i;
        break;
      }
    }
    for (unsigned i = 0; i < f->nv; i++) {
      if (a->last[i] && f->v[i].op == AIR_ARG && i >= first_clobber)
        return;
    }
  }

  S390xArgs used = {0};
  unsigned homed = 0;
  for (unsigned i = 0; i < f->argc; i++) {
    S390xArg arg = s390x_arg_loc(&l->abi, &used, f->param_f64[i]);
    int want_fp = f->param_f64[i] != 0;
    if (arg.stack < 0 && arg.fp == want_fp &&
        (arg.fp || !s390x_pinned(f, arg.reg))) {
      l->arg_live_mask |= 1u << i;
      l->arg_live_reg[i] = (uint8_t)arg.reg;
      l->arg_live_fp[i] = (uint8_t)arg.fp;
    } else {
      l->arg_home_slot[i] = (uint8_t)homed++;
    }
  }
  l->nhomed_args = homed;
}

static void s390x_fuse_cmp_jnz(const AirFunction *f, AirAllocation *a) {
  for (unsigned k = 0; k < f->nb; k++) {
    const AirBlock *b = &f->block[k];
    if (b->exit != AIR_JNZ) continue;
    unsigned cid = b->result;
    if (cid < b->start || cid >= b->end || a->last[cid] != b->end + 1) continue;
    const AirValue *cv = &f->v[cid];
    if (cv->op != AIR_ICMP) continue;
    int ok = 1;
    for (unsigned j = cid + 1; j < b->end; j++) {
      if (!a->last[j]) continue;
      const AirValue *u = &f->v[j];
      if (s390x_clobbers(u->op, u->aux)) { ok = 0; break; }
      int n = air_mode_arity(u->op, u->aux);
      if ((n >= 1 && u->a == cid) || (n >= 2 && u->b == cid) ||
          (n == 3 && u->c == cid)) {
        ok = 0;
        break;
      }
    }
    if (!ok) continue;
    a->last[cid] = 0;
    a->spill[cid] = S390X_CMP_JNZ_FUSED;
    air_mark_use(a, cv->a, b->end + 1);
    air_mark_use(a, cv->b, b->end + 1);
  }
}

static int s390x_value_single_use_by(const AirFunction *f, const AirAllocation *a,
                                     unsigned id, unsigned user) {
  if (a->last[id] != user + 1) return 0;
  for (unsigned j = id + 1; j < user; j++) {
    if (!a->last[j]) continue;
    const AirValue *u = &f->v[j];
    int n = air_mode_arity(u->op, u->aux);
    if ((n >= 1 && u->a == id) || (n >= 2 && u->b == id) || (n == 3 && u->c == id))
      return 0;
    if (u->op == AIR_CALL) {
      const AirCall *c = &f->calls[u->aux];
      if (!c->is_short && u->a == id) return 0;
      for (unsigned k = 0; k < c->nargs; k++)
        if (f->call_args[c->arg_start + k].val == id) return 0;
      if (c->has_vargc_val && c->vargc_val == id) return 0;
    }
  }
  return 1;
}

/* Match [base + idx + disp] or [frame + disp] within the same block for native
 * s390x RX/RXY d2(x2, b2) indexed addressing. */
typedef struct {
  int is_frame;
  unsigned base_id, idx_id; /* UINT_MAX if unused */
  int64_t disp;
  unsigned folded[2];
  unsigned nfolded;
} S390xAddrMode;

static int s390x_match_addr_mode(const AirFunction *f, const AirAllocation *a,
                                 unsigned blk_start, unsigned addr_id,
                                 int64_t frame_off, int allow_idx,
                                 S390xAddrMode *out) {
  *out = (S390xAddrMode){.base_id = UINT_MAX, .idx_id = UINT_MAX};
  if (addr_id < blk_start) return 0;
  const AirValue *av = &f->v[addr_id];
  if (av->op == AIR_FRAME_ADDR) {
    out->is_frame = 1;
    out->disp = frame_off + (int64_t)av->imm;
    return 1;
  }
  if (av->op != AIR_ADD && av->op != AIR_SUB) return 0;
  if (s390x_is_i32(av->type) || air_int_width(av->type) != 64) return 0;
  unsigned x = av->a, y = av->b;
  if (av->op == AIR_ADD && f->v[x].op == AIR_IMM && f->v[y].op != AIR_IMM) {
    unsigned t = x; x = y; y = t;
  }
  if (f->v[y].op == AIR_IMM && f->v[x].op != AIR_IMM && air_int_width(f->v[x].type) == 64 &&
      !s390x_is_i32(f->v[x].type)) {
    int64_t d = av->op == AIR_SUB ? -(int64_t)f->v[y].imm : (int64_t)f->v[y].imm;
    if (!s390x_disp20_ok(d)) return 0;
    if (f->v[x].op == AIR_FRAME_ADDR && x >= blk_start) {
      int64_t tot = frame_off + (int64_t)f->v[x].imm + d;
      if (!s390x_disp20_ok(tot)) return 0;
      out->is_frame = 1;
      out->disp = tot;
      out->folded[out->nfolded++] = addr_id;
      return 1;
    }
    /* Try 2-level fold: (b2 + idx2) + disp */
    if (allow_idx && x >= blk_start && f->v[x].op == AIR_ADD &&
        !s390x_is_i32(f->v[x].type) && air_int_width(f->v[x].type) == 64 &&
        f->v[f->v[x].a].op != AIR_IMM && f->v[f->v[x].b].op != AIR_IMM &&
        !s390x_is_i32(f->v[f->v[x].a].type) && !s390x_is_i32(f->v[f->v[x].b].type) &&
        air_int_width(f->v[f->v[x].a].type) == 64 &&
        air_int_width(f->v[f->v[x].b].type) == 64 &&
        (a->spill[x] == S390X_ADDR_FOLDED || s390x_value_single_use_by(f, a, x, addr_id))) {
      out->base_id = f->v[x].a;
      out->idx_id = f->v[x].b;
      out->disp = d;
      out->folded[out->nfolded++] = addr_id;
      out->folded[out->nfolded++] = x;
      return 1;
    }
    out->base_id = x;
    out->disp = d;
    out->folded[out->nfolded++] = addr_id;
    return 1;
  }
  if (allow_idx && av->op == AIR_ADD && f->v[x].op != AIR_IMM && f->v[y].op != AIR_IMM &&
      !s390x_is_i32(f->v[x].type) && !s390x_is_i32(f->v[y].type) &&
      air_int_width(f->v[x].type) == 64 && air_int_width(f->v[y].type) == 64) {
    out->base_id = x;
    out->idx_id = y;
    out->disp = 0;
    out->folded[out->nfolded++] = addr_id;
    return 1;
  }
  return 0;
}

static void s390x_plan_addr_folding(const AirFunction *f, AirAllocation *a) {
  for (unsigned k = 0; k < f->nb; k++) {
    const AirBlock *b = &f->block[k];
    for (unsigned i = b->start; i < b->end; i++) {
      if (!a->last[i]) continue;
      const AirValue *v = &f->v[i];
      if (v->op != AIR_LOAD && v->op != AIR_STORE && v->op != AIR_PREFETCH) continue;
      if (v->op == AIR_STORE && v->b == v->a) continue;
      if (!s390x_value_single_use_by(f, a, v->a, i)) continue;
      S390xAddrMode am;
      if (!s390x_match_addr_mode(f, a, b->start, v->a, 0, 1, &am) || !am.nfolded) continue;
      for (unsigned fi = 0; fi < am.nfolded; fi++) {
        a->last[am.folded[fi]] = 0;
        a->spill[am.folded[fi]] = S390X_ADDR_FOLDED;
      }
      if (am.base_id != UINT_MAX) air_mark_use(a, am.base_id, i + 1);
      if (am.idx_id != UINT_MAX) air_mark_use(a, am.idx_id, i + 1);
    }
  }
}

static int s390x_reg_free_for_var(const S390xLayout *l, unsigned reg) {
  if (reg >= 64 || !((l->abi.saved_gpr_mask >> reg) & 1u)) return 0;
  if (reg == l->abi.int_ret || s390x_pinned(l->f, reg)) return 0;
  for (unsigned i = 0; i < l->abi.n_int_args; i++) {
    if (l->abi.int_args[i] == reg) {
      /* Allow r6 (5th int arg) when function has <5 args and is not vararg. */
      if (reg == 6u && !l->f->is_vararg && l->f->argc < 5u) continue;
      return 0;
    }
  }
  return 1;
}

static int s390x_allocate(S390xLayout *l) {
  const AirFunction *f = l->f;
  AirAllocation *a = l->a;
  s390x_abi_view_init(f, &l->abi);
  l->int_ret = l->abi.int_ret;
  l->fp_ret = l->abi.fp_ret;
  memset(l->var_reg, -1, sizeof l->var_reg);
  l->var_reg_mask = 0;
  /* GPR SSA pool: {r7..r10} callee-saved across calls + {r6, r4, r5, r3, r2}
   * for pre-barrier intervals not overlapping live incoming args (9 GPRs total!).
   * FPR SSA pool: {f1, f3} call-local + {f2, f4, f6, f0} pre-barrier not
   * overlapping live incoming FP args (6 caller-saved FPRs total, zero save/restore). */
  static const unsigned gpr_pool[] = {7, 8, 9, 10, 4, 5, 6, 2, 3};
  static const unsigned fpr_pool[] = {1, 3, 2, 4, 6, 0};
  unsigned out = 0;
  a->slots = 0;
  for (unsigned c = 0; c < f->ncalls; c++) {
    const AirCall *call = &f->calls[c];
    S390xArgs positions = {0};
    for (unsigned j = 0; j < call->nargs; j++)
      s390x_arg_loc(&l->abi, &positions, f->call_args[call->arg_start + j].is_f64);
    if ((unsigned)positions.stack > out) out = (unsigned)positions.stack;
  }
  if (f->frame_size < 0 || f->neg_span < 0 || f->extra_frame < 0)
    return 0;
  air_plan_native_operands(f, a, 1);
  air_plan_masked_branches(f, a, 0);
  s390x_fuse_cmp_jnz(f, a);
  s390x_plan_addr_folding(f, a);
  s390x_plan_args(l);
  uint32_t live_gpr_arg_mask = 0, live_fpr_arg_mask = 0;
  for (unsigned ai = 0; ai < 32u; ai++) {
    if (!(l->arg_live_mask & (1u << ai))) continue;
    if (l->arg_live_fp[ai]) live_fpr_arg_mask |= 1u << l->arg_live_reg[ai];
    else live_gpr_arg_mask |= 1u << l->arg_live_reg[ai];
  }
  uint32_t gpr_ban_mask = live_gpr_arg_mask;
  if (l->abi.explicit_profile)
    gpr_ban_mask |= (1u << 6) | (1u << 4) | (1u << 5) | (1u << 3) | (1u << 2);
  uint32_t fpr_ban_mask = live_fpr_arg_mask;
  if (l->abi.explicit_profile) fpr_ban_mask |= (1u << 0) | (1u << 2) | (1u << 4) | (1u << 6);

  /* Use shared AirLoopInfo loop-depth analysis (scales beyond 64 blocks) to
   * drive AirVar register promotion and SSA spill-cost weighting. */
  uint8_t *depths = air_loop_depths_for_fn(f, 5u);
  if (f->nvars && !f->has_setjmp && !f->nasms) {
    unsigned ncheck = f->nvars < 256u ? f->nvars : 256u;
    unsigned vweight[256] = {0};
    for (unsigned k = 0; k < f->nb; k++) {
      const AirBlock *b = &f->block[k];
      unsigned bw = f->block_counts ? f->block_counts[k]
                                    : (depths ? (1u << (depths[k] > 4u ? 8u : depths[k] * 2u)) : 1u);
      for (unsigned i = b->start; i < b->end; i++) {
        if (!a->last[i]) continue;
        const AirValue *v = &f->v[i];
        if ((v->op == AIR_VGET || v->op == AIR_VSET) && v->imm < ncheck) {
          AirType vt = f->vars[v->imm].type;
          if (!air_is_float_type(vt) && vt != AIR_SVEC)
            vweight[v->imm] += bw;
        }
      }
    }
    /* Build whole-function block-level AirVar liveness & interference graph:
     * On IBM z17 (arch15), the entire backward liveness fixpoint + ACT union +
     * boolean interference I = (ACT^T * ACT) > 0 (with hardware TC1=1 transpose)
     * runs end-to-end inside on-chip AIU stick memory via raw NNPA 0xB93B! */
    uint64_t (*interf)[4] = NULL;
    if (f->nb > 1u && f->nb <= 2048u && ncheck >= 2u) {
      interf = (uint64_t (*)[4])calloc(ncheck, sizeof *interf);
      const AirCoprocOps *cop = air_get_coproc_ops();
      if (interf && f->precomputed_interf &&
          (f->precomputed_interf_nv == (ncheck | 0x80000000u) ||
           (f->precomputed_interf_nv == ncheck && !f->use_cfg_analysis &&
            !f->loop_vectorize && !f->enable_unroll))) {
        memcpy(interf, f->precomputed_interf, (size_t)ncheck * sizeof *interf);
      } else if (interf && !(cop && cop->liveness_and_interference &&
                             cop->liveness_and_interference(interf, f, a, ncheck))) {
        uint64_t (*act)[4] = (uint64_t (*)[4])calloc(f->nb, sizeof *act);
        uint64_t (*gen)[4] = (uint64_t (*)[4])calloc(f->nb, sizeof *gen);
        uint64_t (*kill)[4] = (uint64_t (*)[4])calloc(f->nb, sizeof *kill);
        uint64_t (*lin)[4] = (uint64_t (*)[4])calloc(f->nb, sizeof *lin);
        uint64_t (*lout)[4] = (uint64_t (*)[4])calloc(f->nb, sizeof *lout);
        if (act && gen && kill && lin && lout) {
          for (unsigned k = 0; k < f->nb; k++) {
            const AirBlock *b = &f->block[k];
            for (unsigned i = b->start; i < b->end; i++) {
              if (!a->last[i]) continue;
              const AirValue *v = &f->v[i];
              if ((v->op == AIR_VGET || v->op == AIR_VSET) && v->imm < ncheck) {
                unsigned w = (unsigned)v->imm >> 6, bit = (unsigned)v->imm & 63u;
                uint64_t m = UINT64_C(1) << bit;
                act[k][w] |= m;
                if (v->op == AIR_VGET) {
                  if (!(kill[k][w] & m)) gen[k][w] |= m;
                } else {
                  kill[k][w] |= m;
                }
              }
            }
          }
          int changed = 1;
          for (unsigned iter = 0; changed && iter < 64u; iter++) {
            changed = 0;
            for (unsigned k = f->nb; k-- > 0;) {
              const AirBlock *b = &f->block[k];
              uint64_t out_w[4] = {0, 0, 0, 0};
              if (b->exit == AIR_NEXT && k + 1u < f->nb) {
                for (int w = 0; w < 4; w++) out_w[w] |= lin[k + 1u][w];
              } else if (b->exit == AIR_JMP && b->target < f->nb) {
                for (int w = 0; w < 4; w++) out_w[w] |= lin[b->target][w];
              } else if (b->exit == AIR_JNZ) {
                if (b->target < f->nb)
                  for (int w = 0; w < 4; w++) out_w[w] |= lin[b->target][w];
                unsigned ft = air_jnz_false(b, k);
                if (ft < f->nb)
                  for (int w = 0; w < 4; w++) out_w[w] |= lin[ft][w];
              } else if (b->exit == AIR_SWITCH && b->target < f->nswitches) {
                const AirSwitch *sw = &f->switches[b->target];
                if (sw->default_block < f->nb)
                  for (int w = 0; w < 4; w++) out_w[w] |= lin[sw->default_block][w];
                for (unsigned ci = 0; ci < sw->count; ci++) {
                  unsigned t = f->switch_cases[sw->start + ci].block;
                  if (t < f->nb)
                    for (int w = 0; w < 4; w++) out_w[w] |= lin[t][w];
                }
              } else if (b->exit == AIR_JMPI) {
                for (unsigned j = 0; j < f->nb; j++)
                  for (int w = 0; w < 4; w++) out_w[w] |= lin[j][w];
              }
              for (int w = 0; w < 4; w++) {
                uint64_t in_w = gen[k][w] | (out_w[w] & ~kill[k][w]);
                if (in_w != lin[k][w] || out_w[w] != lout[k][w]) changed = 1;
                lin[k][w] = in_w;
                lout[k][w] = out_w[w];
              }
            }
          }
          for (unsigned k = 0; k < f->nb; k++)
            for (int w = 0; w < 4; w++) act[k][w] |= lin[k][w] | lout[k][w];
          if (!air_s390x_nnpa_interference(interf, act, f->nb, ncheck)) {
            for (unsigned k = 0; k < f->nb; k++) {
              for (int w = 0; w < 4; w++) {
                uint64_t m = act[k][w];
                while (m) {
                  unsigned u = (unsigned)(w * 64 + __builtin_ctzll(m));
                  m &= m - 1u;
                  if (u < ncheck)
                    for (int w2 = 0; w2 < 4; w2++) interf[u][w2] |= act[k][w2];
                }
              }
            }
          }
        } else {
          free(interf); interf = NULL;
        }
        free(gen); free(kill); free(lin); free(lout); free(act);
      }
    }

    /* Promote up to 5 AirVar GPRs in leaf functions ({r10,r9,r8,r7,r6}; SSA uses
     * r2..r5 + 16x64-bit %v24..%v31 VR bank), or 3 in non-leaf ({r10,r9,r8},
     * keeping r7 always available for cross-call SSA).
     *
     * On s390x host, ranks eligible AirVars in O(N + K log N) via hardware
     * UPDATE TREE (UPT, 0x0102, SA22-7832-14 p. 7-486) with 0x8000000000000000
     * bit-0 early-exit tournament-tree initialization! */
    uint8_t var_order[256];
    unsigned nelig = 0;
#if defined(__s390x__)
    if (ncheck >= 8u && (l->f->target_features & AIR_FEATURE_S390_MI4) &&
        (air_cpu_features() & AIR_CPU_S390_MI4)) {
      unsigned P = 16u;
      while (P < ncheck) P <<= 1;
      uint64_t tree[512] __attribute__((aligned(16)));
      for (unsigned ti = 0; ti < P; ti++) {
        tree[2u * ti]      = UINT64_C(0x8000000000000000);
        tree[2u * ti + 1u] = 0u;
      }
      uint64_t champ_k = 0, champ_v = 0;
      for (unsigned vi = 0; vi < P; vi++) {
        unsigned w = (vi < ncheck && vweight[vi] > 7u) ? vweight[vi] : 0u;
        if (w) nelig++;
        uint64_t k = w ? (((uint64_t)w << 16) | (0xFFFFu - vi)) : (uint64_t)(0xFFFFu - vi);
        uint64_t v = vi;
        register uint64_t r0 __asm__("0") = k;
        register uint64_t r1 __asm__("1") = v;
        register uint64_t r2 __asm__("2") = 0;
        register uint64_t r3 __asm__("3") = 0;
        register uint64_t r4 __asm__("4") = (uint64_t)(uintptr_t)tree;
        register uint64_t r5 __asm__("5") = (uint64_t)(P + vi) << 4;
        __asm__ __volatile__("0: .insn e,0x0102\n\t jz 0b"
                             : "+d"(r0), "+d"(r1), "=d"(r2), "=d"(r3), "+d"(r5)
                             : "a"(r4) : "cc", "memory");
        champ_k = r0;
        champ_v = r1;
      }
      for (unsigned pi = 0; pi < nelig; pi++) {
        var_order[pi] = (uint8_t)champ_v;
        register uint64_t r0 __asm__("0") = 0;
        register uint64_t r1 __asm__("1") = 0;
        register uint64_t r2 __asm__("2") = 0;
        register uint64_t r3 __asm__("3") = 0;
        register uint64_t r4 __asm__("4") = (uint64_t)(uintptr_t)tree;
        register uint64_t r5 __asm__("5") = (uint64_t)(P + champ_v) << 4;
        __asm__ __volatile__("0: .insn e,0x0102\n\t jz 0b"
                             : "+d"(r0), "+d"(r1), "=d"(r2), "=d"(r3), "+d"(r5)
                             : "a"(r4) : "cc", "memory");
        champ_k = r0;
        champ_v = r1;
      }
      (void)champ_k;
    } else
#endif
    {
      for (unsigned vi = 0; vi < ncheck; vi++) {
        if (vweight[vi] <= 7u) continue;
        unsigned pos = nelig++;
        while (pos > 0 && vweight[var_order[pos - 1u]] < vweight[vi]) {
          var_order[pos] = var_order[pos - 1u];
          pos--;
        }
        var_order[pos] = (uint8_t)vi;
      }
    }

    static const unsigned var_cands_leaf[] = {10, 9, 8, 7, 6};
    static const unsigned var_cands_call[] = {10, 9, 8};
    const unsigned *var_cands = f->ncalls ? var_cands_call : var_cands_leaf;
    unsigned n_var_cands = f->ncalls ? 3u : 5u;
    for (unsigned ci = 0; ci < n_var_cands && nelig > 0; ci++) {
      unsigned reg = var_cands[ci];
      if (!s390x_reg_free_for_var(l, reg)) continue;
      uint64_t reg_interf[4] = {0, 0, 0, 0};
      for (unsigned oi = 0; oi < nelig; oi++) {
        unsigned vi = var_order[oi];
        if (l->var_reg[vi] >= 0) continue;
        if (interf && ((reg_interf[vi >> 6] >> (vi & 63u)) & 1u)) continue;
        l->var_reg[vi] = (int8_t)reg;
        l->var_reg_mask |= 1u << reg;
        if (!interf) break; /* without interference graph, 1 var per reg */
        for (int w = 0; w < 4; w++) reg_interf[w] |= interf[vi][w];
      }
    }
    free(interf);
  }

  unsigned *use_cnt = f->nv ? (unsigned *)calloc(f->nv, sizeof *use_cnt) : NULL;
  if (use_cnt) {
    for (unsigned k = 0; k < f->nb; k++) {
      const AirBlock *b = &f->block[k];
      for (unsigned i = b->start; i < b->end; i++) {
        if (!a->last[i]) continue;
        const AirValue *v = &f->v[i];
        int n = air_mode_arity(v->op, v->aux);
        if (n >= 1 && v->a < f->nv) use_cnt[v->a]++;
        if (n >= 2 && v->b < f->nv) use_cnt[v->b]++;
        if (n == 3 && v->c < f->nv) use_cnt[v->c]++;
        if (v->op == AIR_CALL) {
          const AirCall *c = &f->calls[v->aux];
          for (unsigned j = 0; j < c->nargs; j++) {
            unsigned arg = f->call_args[c->arg_start + j].val;
            if (arg < f->nv) use_cnt[arg]++;
          }
        }
      }
      if (air_exit_has_value(b->exit) && b->result < f->nv) use_cnt[b->result]++;
    }
  }

  /* Zero-copy folding of promoted AIR_VGET, live incoming AIR_ARG, and
   * in-place AIR_VSET destination forwarding: eliminates redundant LGR copies
   * around loop induction variables and accumulators (e.g. `i++` -> `aghi r10,1`). */
  for (unsigned i = 0; i < f->nv; i++) a->reg[i] = -1;
  for (unsigned k = 0; k < f->nb; k++) {
    const AirBlock *b = &f->block[k];
    for (unsigned i = b->start; i < b->end; i++) {
      if (a->last[i] <= i + 1 || a->spill[i] != -1) continue;
      const AirValue *v = &f->v[i];
      if (v->op == AIR_VGET && v->imm < 256u && l->var_reg[v->imm] >= 0 &&
          !air_is_float_type(v->type) && v->type != AIR_SVEC &&
          s390x_is_i32(v->type) == s390x_is_i32(f->vars[v->imm].type)) {
        int8_t vreg = l->var_reg[v->imm];
        unsigned end_j = a->last[i] <= b->end ? a->last[i] - 1u : b->end;
        int ok = 1;
        for (unsigned j = i + 1u; j < end_j; j++) {
          if (a->last[j] && f->v[j].op == AIR_VSET && f->v[j].imm < 256u &&
              l->var_reg[f->v[j].imm] == vreg) {
            ok = 0;
            break;
          }
        }
        if (ok) a->spill[i] = S390X_VGET_FOLDED;
      } else if (v->op == AIR_ARG && v->imm < 32u &&
                 (l->arg_live_mask & (1u << v->imm)) &&
                 !l->arg_live_fp[v->imm] &&
                 !air_is_float_type(v->type) && v->type != AIR_SVEC) {
        /* Caller-saved arg regs (r2..r6) are clobbered by calls/clobber ops,
         * including when the clobber op itself consumes the arg (e.g. call arg setup). */
        unsigned chk_end = a->last[i] <= b->end ? a->last[i] : b->end;
        int ok = 1;
        for (unsigned j = i + 1u; j < chk_end; j++) {
          if (a->last[j] && s390x_clobbers(f->v[j].op, f->v[j].aux)) { ok = 0; break; }
        }
        if (ok) a->spill[i] = S390X_ARG_FOLDED;
      }
    }
    for (unsigned w = b->start; w < b->end; w++) {
      if (!a->last[w] || f->v[w].op != AIR_VSET || f->v[w].imm >= 256u ||
          l->var_reg[f->v[w].imm] < 0)
        continue;
      unsigned var = (unsigned)f->v[w].imm;
      int8_t vreg = l->var_reg[var];
      unsigned u = f->v[w].a;
      if (u < b->start || u >= w || a->reg[u] >= 0 || a->spill[u] != -1) continue;
      if (!s390x_value_single_use_by(f, a, u, w)) continue;
      const AirValue *uv = &f->v[u];
      if (air_is_float_type(uv->type) || uv->type == AIR_SVEC ||
          s390x_is_i32(uv->type) != s390x_is_i32(f->vars[var].type))
        continue;
      int op_ok = 0;
      switch (uv->op) {
      case AIR_ADD: case AIR_SUB: case AIR_MUL: case AIR_AND: case AIR_OR:
      case AIR_XOR: case AIR_SHL: case AIR_SHR: case AIR_SAR:
      case AIR_LOAD: case AIR_COPY: case AIR_ICMP: case AIR_ZERO:
        op_ok = 1;
        break;
      case AIR_BNOT:
        op_ok = (f->target_features & AIR_FEATURE_S390_MI3) != 0;
        break;
      case AIR_SELECT:
        op_ok = (a->spill[uv->a] == AIR_CMP_SELECT_FUSED);
        break;
      default:
        break;
      }
      if (!op_ok) continue;
      int safe = 1;
      for (unsigned j = u + 1u; j < w; j++) {
        if (a->reg[j] == (int)vreg) { safe = 0; break; }
        if (a->last[j] && (f->v[j].op == AIR_VGET || f->v[j].op == AIR_VSET) &&
            f->v[j].imm < 256u && l->var_reg[f->v[j].imm] == vreg) {
          safe = 0;
          break;
        }
      }
      if (safe) {
        for (unsigned j = b->start; j < w; j++) {
          if (a->spill[j] == S390X_VGET_FOLDED &&
              l->var_reg[f->v[j].imm] == vreg && a->last[j] > u + 1u) {
            safe = 0;
            break;
          }
        }
      }
      if (safe) a->reg[u] = (int)vreg;
    }
  }

  for (unsigned k = 0; k < f->nb; k++) {
    const AirBlock *b = &f->block[k];
    unsigned busy[9] = {0}, owner[9] = {0}, fp_busy[6] = {0}, fp_owner[6] = {0};
    unsigned slots = 0, barrier = 0;
    unsigned loop_mult = depths ? (1u << (depths[k] > 4u ? 4u : depths[k])) : 1u;
    for (unsigned i = b->start; i < b->end; i++) {
      if (barrier <= i) {
        barrier = i + 1;
        while (barrier < b->end && !s390x_clobbers(f->v[barrier].op, f->v[barrier].aux)) barrier++;
      }
      if (a->reg[i] >= 0) continue; /* pre-assigned (e.g. in-place VSET target) */
      if (a->spill[i] == AIR_FRAME_FOLDED || a->spill[i] == S390X_CMP_JNZ_FUSED ||
          a->spill[i] == AIR_CMP_SELECT_FUSED || a->spill[i] == S390X_ADDR_FOLDED ||
          a->spill[i] == S390X_VGET_FOLDED || a->spill[i] == S390X_ARG_FOLDED ||
          a->last[i] <= i + 1 || f->v[i].op == AIR_IMM)
        continue;
      int call_local = a->last[i] <= barrier + 1;
      int pre_barrier = (barrier >= b->end) || (a->last[i] <= barrier);
      if (air_is_float_type(f->v[i].type)) {
        if (call_local) {
          for (unsigned r = 0; r < sizeof fpr_pool / sizeof *fpr_pool; r++) {
            unsigned freg = fpr_pool[r];
            if ((r >= 2u && !pre_barrier) || (fpr_ban_mask & (1u << freg))) continue;
            if (fp_busy[r] > i + 1) continue;
            a->reg[i] = (int)freg;
            fp_busy[r] = a->last[i];
            fp_owner[r] = i;
            break;
          }
          if (a->reg[i] < 0 && use_cnt) {
            unsigned my_cost = (use_cnt[i] ? use_cnt[i] : 1u) * loop_mult;
            unsigned best_r = 6, worst_cost = my_cost;
            for (unsigned r = 0; r < sizeof fpr_pool / sizeof *fpr_pool; r++) {
              unsigned freg = fpr_pool[r];
              if ((r >= 2u && !pre_barrier) || (fpr_ban_mask & (1u << freg))) continue;
              unsigned old_v = fp_owner[r];
              unsigned old_cost = (use_cnt[old_v] ? use_cnt[old_v] : 1u) * loop_mult;
              if (old_cost < worst_cost) { worst_cost = old_cost; best_r = r; }
            }
            if (best_r < 6) {
              unsigned evicted = fp_owner[best_r];
              a->reg[evicted] = -1;
              a->spill[evicted] = (int)slots++;
              a->reg[i] = (int)fpr_pool[best_r];
              fp_busy[best_r] = a->last[i];
              fp_owner[best_r] = i;
            }
          }
        }
      } else {
        for (unsigned r = 0; r < sizeof gpr_pool / sizeof *gpr_pool; r++) {
          unsigned reg = gpr_pool[r];
          if ((r >= 4u && !pre_barrier) || s390x_pinned(f, reg) ||
              (l->var_reg_mask & (1u << reg)) || (gpr_ban_mask & (1u << reg))) continue;
          if (busy[r] > i + 1) continue;
          a->reg[i] = (int)reg;
          busy[r] = a->last[i];
          owner[r] = i;
          break;
        }
        /* Loop-depth & use-count weighted eviction when GPR pool is full. */
        if (a->reg[i] < 0 && use_cnt) {
          unsigned my_cost = (use_cnt[i] ? use_cnt[i] : 1u) * loop_mult;
          unsigned best_r = 9, worst_cost = my_cost;
          for (unsigned r = 0; r < sizeof gpr_pool / sizeof *gpr_pool; r++) {
            unsigned reg = gpr_pool[r];
            if ((r >= 4u && !pre_barrier) || s390x_pinned(f, reg) ||
                (l->var_reg_mask & (1u << reg)) || (gpr_ban_mask & (1u << reg))) continue;
            unsigned old_v = owner[r];
            unsigned old_cost = (use_cnt[old_v] ? use_cnt[old_v] : 1u) * loop_mult;
            if (old_cost < worst_cost) {
              worst_cost = old_cost;
              best_r = r;
            }
          }
          if (best_r < 9) {
            unsigned old_v = owner[best_r];
            a->reg[old_v] = -1;
            a->spill[old_v] = (int)slots++;
            a->reg[i] = (int)gpr_pool[best_r];
            busy[best_r] = a->last[i];
            owner[best_r] = i;
          }
        }
      }
      if (a->reg[i] < 0) a->spill[i] = (int)slots++;
    }
    if (slots > a->slots) a->slots = slots;
  }
  free(use_cnt);
  free(depths);

  uint64_t bytes = (uint64_t)S390X_STACK_HEADER_SIZE + out + f->frame_size +
                   f->neg_span + f->extra_frame +
                   8 * ((uint64_t)a->slots + f->argc + f->nvars + 3 * f->npins) + 128;
  if (bytes > INT32_MAX) return 0;

  /* Primer v5 p. 30, 61, 73: keep leaf SSA spills in zero-memory register banks
   * instead of L1D stack traffic (avoids 4-cycle load + 4-entry SFC collisions):
   *  - z13+ VX (159 physical VRs on z17): %v24..%v31 = 16 x 64-bit slots (1-insn VLVGG/VLGVG).
   *  - z10/z196 baseline: %a6..%a15 = 5 x 64-bit slots (SAR/EAR, caller-saved). */
  l->vr_spill_bank = 0;
  l->ar_spill_bank = 0;
  l->spill_bank_cap = 0;
  if (a->slots && !f->ncalls && !f->nasms && !f->has_setjmp &&
      !f->bc_fail_fn && !l->abi.explicit_profile) {
    int has_wide_copy = 0, has_float_spill = 0;
    for (unsigned i = 0; i < f->nv; i++) {
      if (!a->last[i]) continue;
      if (air_memory_is(f->v[i].op, f->v[i].aux, AIR_MEM_COPY_SNAPSHOT) && f->v[i].imm > 112u) has_wide_copy = 1;
      if (a->reg[i] < 0 && a->spill[i] >= 0 && air_is_float_type(f->v[i].type))
        has_float_spill = 1;
    }
    if (!has_float_spill) {
      if ((f->target_features & AIR_FEATURE_S390_VX) && !has_wide_copy) {
        l->vr_spill_bank = 1;
        l->spill_bank_cap = 16u;
      } else if (!(f->target_features & AIR_FEATURE_S390_VX)) {
        l->ar_spill_bank = 1;
        l->spill_bank_cap = 5u;
      }
    }
  }
  unsigned mem_slots = a->slots > l->spill_bank_cap ? a->slots - l->spill_bank_cap : 0u;

  /* Frame layout from SP (r15) upward:
   *   [0..160)        outgoing 160-byte register save area
   *   [160..frame)    outgoing stack args (aligned) + f->frame_size (aligned)
   *   [frame..spill)  neg_span + extra_frame (AIR_FRAME_ADDR >= 0)
   *   [spill..size)   overflow SSA spills, AirVars, homed args, pin slots */
  l->frame = S390X_STACK_HEADER_SIZE + s390x_align16(out) + s390x_align16((unsigned)f->frame_size);
  l->spill = l->frame + s390x_align16((unsigned)f->neg_span + 16) +
             s390x_align16((unsigned)f->extra_frame);
  l->vars = l->spill + mem_slots * 8;
  l->args = l->vars + f->nvars * 8;
  l->pins = l->args + l->nhomed_args * 8;
  l->pin_addrs = l->pins + (unsigned)f->npins * 8;
  l->pin_calls = l->pin_addrs + (unsigned)f->npins * 8;
  l->saved = s390x_align16(l->pin_calls + (unsigned)f->npins * 8);
  l->size = l->saved + 16; /* extra 16B scratch (e.g. V128 snapshot) */
  return 1;
}

static void s390x_stack(S390xLayout *l, int load, unsigned reg, unsigned off, int fp) {
  s390x_mem(l->s, load, reg, l->sp, (int64_t)off, 8, fp, 0, l->tmp);
}

static void s390x_read(S390xLayout *l, unsigned id, unsigned dst) {
  if (l->f->v[id].op == AIR_IMM) {
    s390x_imm(l->s, dst, l->f->v[id].imm);
  } else if (l->a->spill[id] == S390X_VGET_FOLDED) {
    s390x_mov(l->s, dst, (unsigned)l->var_reg[l->f->v[id].imm]);
  } else if (l->a->spill[id] == S390X_ARG_FOLDED) {
    s390x_mov(l->s, dst, (unsigned)l->arg_live_reg[l->f->v[id].imm]);
  } else if (l->a->reg[id] >= 0) {
    unsigned reg = (unsigned)l->a->reg[id];
    if (air_is_float_type(l->f->v[id].type))
      s390x_bitcast_f2i(l->s, dst, reg, l->f->v[id].type == AIR_F32);
    else
      s390x_mov(l->s, dst, reg);
  } else {
    unsigned slot = (unsigned)l->a->spill[id];
    if (l->vr_spill_bank && slot < 16u) {
      s390x_vlgv(l->s, dst, 24u + (slot >> 1), 0u, slot & 1u, 3u); /* VLGVG */
    } else if (l->ar_spill_bank && slot < 5u) {
      unsigned ar_hi = 6u + slot * 2u;
      s390x_ear(l->s, dst, ar_hi);
      s390x_rsy(l->s, 0xebu, 0x0du, dst, dst, 0u, 32); /* sllg dst, dst, 32 */
      s390x_ear(l->s, dst, ar_hi + 1u); /* preserves bits 0..31 */
    } else if (l->f->v[id].type == AIR_F32) {
      unsigned off = l->spill + (slot - l->spill_bank_cap) * 8u;
      s390x_mem(l->s, 1, dst, l->sp, (int64_t)off + 4, 4, 0, 0, l->tmp);
    } else {
      s390x_stack(l, 1, dst, l->spill + (slot - l->spill_bank_cap) * 8u, 0);
    }
  }
}

static void s390x_result(S390xLayout *l, unsigned id, unsigned src) {
  if (l->a->reg[id] >= 0) {
    unsigned reg = (unsigned)l->a->reg[id];
    if (air_is_float_type(l->f->v[id].type))
      s390x_bitcast_i2f(l->s, reg, src, l->f->v[id].type == AIR_F32, l->tmp);
    else
      s390x_mov(l->s, reg, src);
  } else if (l->a->spill[id] >= 0) {
    unsigned slot = (unsigned)l->a->spill[id];
    if (l->vr_spill_bank && slot < 16u) {
      s390x_vlvg(l->s, 24u + (slot >> 1), src, 0u, slot & 1u, 3u); /* VLVGG */
    } else if (l->ar_spill_bank && slot < 5u) {
      unsigned ar_hi = 6u + slot * 2u;
      s390x_sar(l->s, ar_hi + 1u, src);
      s390x_rsy(l->s, 0xebu, 0x0cu, l->tmp, src, 0u, 32); /* srlg r1, src, 32 */
      s390x_sar(l->s, ar_hi, l->tmp);
    } else if (l->f->v[id].type == AIR_F32) {
      unsigned off = l->spill + (slot - l->spill_bank_cap) * 8u;
      s390x_mem(l->s, 0, src, l->sp, (int64_t)off + 4, 4, 0, 0, l->tmp);
    } else {
      s390x_stack(l, 0, src, l->spill + (slot - l->spill_bank_cap) * 8u, 0);
    }
  }
}

static unsigned s390x_operand(S390xLayout *l, unsigned id, unsigned scratch) {
  if (l->a->spill[id] == S390X_VGET_FOLDED)
    return (unsigned)l->var_reg[l->f->v[id].imm];
  if (l->a->spill[id] == S390X_ARG_FOLDED)
    return (unsigned)l->arg_live_reg[l->f->v[id].imm];
  if (l->a->reg[id] >= 0 && !air_is_float_type(l->f->v[id].type))
    return (unsigned)l->a->reg[id];
  s390x_read(l, id, scratch);
  return scratch;
}

static unsigned s390x_float_operand(S390xLayout *l, unsigned id, unsigned scratch) {
  int single = l->f->v[id].type == AIR_F32;
  if (l->a->reg[id] >= 0) return (unsigned)l->a->reg[id];
  if (l->f->v[id].op == AIR_IMM) {
    s390x_imm(l->s, l->tmp, l->f->v[id].imm);
    s390x_bitcast_i2f(l->s, scratch, l->tmp, single, l->tmp);
  } else if (l->a->spill[id] >= 0) {
    unsigned off = l->spill + ((unsigned)l->a->spill[id] - l->spill_bank_cap) * 8u;
    if (single) s390x_mem(l->s, 1, scratch, l->sp, (int64_t)off + 4, 4, 1, 0, l->tmp);
    else        s390x_stack(l, 1, scratch, off, 1);
  } else {
    s390x_read(l, id, l->tmp);
    s390x_bitcast_i2f(l->s, scratch, l->tmp, single, l->tmp);
  }
  return scratch;
}

static void s390x_float_result(S390xLayout *l, unsigned id, unsigned fsrc) {
  if (l->a->reg[id] >= 0)
    s390x_fmov(l->s, (unsigned)l->a->reg[id], fsrc);
  else if (l->a->spill[id] >= 0) {
    unsigned off = l->spill + ((unsigned)l->a->spill[id] - l->spill_bank_cap) * 8u;
    if (l->f->v[id].type == AIR_F32)
      s390x_mem(l->s, 0, fsrc, l->sp, (int64_t)off + 4, 4, 1, 0, l->tmp);
    else
      s390x_stack(l, 0, fsrc, off, 1);
  }
}

static int s390x_record_blob(S390xLayout *l, int idx, int64_t extra, int plt) {
  AirS390xOffsets *o = l->off;
  if (o->nblob_refs == o->blob_cap) {
    unsigned cap = o->blob_cap ? o->blob_cap * 2 : 16;
    AirS390xBlobRef *refs = (AirS390xBlobRef *)realloc(o->blob_refs, cap * sizeof *refs);
    if (!refs) return 0;
    o->blob_refs = refs;
    o->blob_cap = cap;
  }
  o->blob_refs[o->nblob_refs++] =
      (AirS390xBlobRef){l->s->len, idx, extra, (uint8_t)(plt != 0)};
  return 1;
}

static int s390x_blob(S390xLayout *l, unsigned reg, int idx, int64_t extra) {
  /* larl requires a 2-byte aligned target. Keep any odd byte addend out of the
   * larl relocation and adjust afterwards with lay/aghi if needed. */
  int64_t even_extra = extra & ~1LL;
  int64_t odd_fix = extra - even_extra;
  if (!s390x_record_blob(l, idx, even_extra, 0)) return 0;
  s390x_larl(l->s, reg, 0);
  if (odd_fix)
    s390x_addr(l->s, reg, reg, odd_fix, l->tmp);
  return 1;
}

/* Direct PC-relative call/jump. The 6-byte RIL form has the same
 * opcode+halfword-displacement shape as larl, so it reuses the S390X_REL
 * relocation record (with the PLT relocation kind). */
static int s390x_direct_call(S390xLayout *l, int idx) {
  if (!s390x_record_blob(l, idx, 0, 1)) return 0;
  s390x_ril(l->s, 0xc0u, 14u, 0x5u, 0); /* brasl %r14, target */
  return 1;
}

static int s390x_direct_jump(S390xLayout *l, int idx) {
  if (!s390x_record_blob(l, idx, 0, 1)) return 0;
  s390x_ril(l->s, 0xc0u, 15u, 0x4u, 0); /* jg target (brcl 15) */
  return 1;
}

static int s390x_record_label(AirS390xOffsets *o, unsigned site, unsigned target) {
  if (o->nlabels == o->label_cap) {
    unsigned cap = o->label_cap ? o->label_cap * 2 : 8;
    if (cap <= o->label_cap || SIZE_MAX / cap < sizeof *o->labels) return 0;
    AirS390xLabelRef *labels = (AirS390xLabelRef *)realloc(o->labels, (size_t)cap * sizeof *labels);
    if (!labels) return 0;
    o->labels = labels;
    o->label_cap = cap;
  }
  o->labels[o->nlabels++] = (AirS390xLabelRef){site, target};
  return 1;
}

static int s390x_offsets(AirS390xOffsets *o, const AirFunction *f, int keep_value_offsets) {
  if (keep_value_offsets && f->nv > o->vcap) {
    unsigned *v = (unsigned *)realloc(o->value, f->nv * sizeof *v);
    if (!v) return 0;
    o->value = v;
    o->vcap = f->nv;
  }
  if (f->nb > o->bcap) {
    unsigned *end = (unsigned *)realloc(o->end, f->nb * sizeof *end);
    if (!end) return 0;
    o->end = end;
    unsigned *block = (unsigned *)realloc(o->block, f->nb * sizeof *block);
    if (!block) return 0;
    o->block = block;
    o->bcap = f->nb;
  }
  o->nblob_refs = 0;
  o->nlabels = 0;
  return 1;
}

static int s390x_callee_saved(const S390xLayout *l, unsigned reg) {
  return reg < 64 && ((l->abi.saved_gpr_mask >> reg) & 1u);
}

static void s390x_save_call_pins(S390xLayout *l, int load) {
  for (int i = 0; i < l->f->npins; i++) {
    unsigned reg = (unsigned)l->f->pin_regs[i];
    if (!s390x_callee_saved(l, reg))
      s390x_stack(l, load, reg, l->pin_calls + (unsigned)i * 8, 0);
  }
}

static int s390x_can_omit_frame(const S390xLayout *l) {
  const AirFunction *f = l->f;
  if (f->is_vararg || f->ncalls || f->nasms || f->bc_fail_fn ||
      f->npins || f->nvars || f->frame_size || f->neg_span || f->extra_frame ||
      f->argc > 2 || l->a->slots || l->nhomed_args)
    return 0;
  /* Check no callee-saved register (r6..r13) was allocated in the SSA pool. */
  for (unsigned k = 0; k < f->nb; k++) {
    const AirBlock *b = &f->block[k];
    switch (b->exit) {
    case AIR_NEXT: case AIR_RET: case AIR_JMP: case AIR_JNZ: case AIR_SWITCH: break;
    default: return 0;
    }
    for (unsigned i = b->start; i < b->end; i++) {
      if (!l->a->last[i]) continue;
      if (l->a->reg[i] >= 0 && !air_is_float_type(f->v[i].type)) return 0;
      switch (f->v[i].op) {
      case AIR_ARG:
        if (f->v[i].imm >= 32 || !(l->arg_live_mask & (1u << f->v[i].imm)))
          return 0;
        break;
      case AIR_NOP: case AIR_IMM:
      case AIR_ADD: case AIR_SUB: case AIR_MUL:
      case AIR_AND: case AIR_OR: case AIR_XOR:
      case AIR_SHL: case AIR_SHR: case AIR_SAR:
      case AIR_NEG: case AIR_BNOT: case AIR_SEXT: case AIR_ZEXT:
      case AIR_ICMP: case AIR_SELECT: case AIR_ZERO:
        break;
      default: return 0;
      }
    }
  }
  return 1;
}

/* Save/restore the callee-preserved GPRs. The native set keeps the exact
 * incumbent stmg/lmg r6,r15 sequences; a client profile uses runs over the
 * ABI save area and always preserves the link register. */
static void s390x_save_gprs(S390xLayout *l) {
  AirS390xCode *s = l->s;
  if (l->abi.saved_gpr_mask == (UINT64_C(0xff) << 6)) {
    s390x_rsy(s, 0xebu, 0x24u, 6, 15, l->sp, 48); /* stmg r6,r15,48(r15) */
    return;
  }
  uint64_t m = l->abi.saved_gpr_mask;
  while (m) {
    unsigned lo = (unsigned)__builtin_ctzll(m);
    unsigned hi = lo;
    m &= ~(UINT64_C(1) << lo);
    while (m & (UINT64_C(1) << (hi + 1))) { hi++; m &= ~(UINT64_C(1) << hi); }
    s390x_rsy(s, 0xebu, 0x24u, lo, hi, l->sp, (int32_t)(16 + (int)(lo - 2) * 8));
  }
  s390x_rsy(s, 0xebu, 0x24u, 14, 14, l->sp, 112); /* stg r14,112(r15) */
}

static void s390x_restore_gprs(S390xLayout *l) {
  AirS390xCode *s = l->s;
  if (l->abi.saved_gpr_mask == (UINT64_C(0xff) << 6)) {
    int64_t restore_disp = (int64_t)l->size + 48;
    if (s390x_disp20_ok(restore_disp)) {
      s390x_rsy(s, 0xebu, 0x04u, 6, 15, l->fp, (int32_t)restore_disp); /* lmg r6,r15,disp(r11) */
    } else {
      s390x_addr(s, l->tmp, l->fp, (int64_t)l->size, l->t0);
      s390x_rsy(s, 0xebu, 0x04u, 6, 15, l->tmp, 48); /* lmg r6,r15,48(r1) */
    }
    return;
  }
  s390x_addr(s, l->sp, l->fp, (int64_t)l->size, l->tmp); /* r15 = caller sp */
  uint64_t m = l->abi.saved_gpr_mask;
  while (m) {
    unsigned lo = (unsigned)__builtin_ctzll(m);
    unsigned hi = lo;
    m &= ~(UINT64_C(1) << lo);
    while (m & (UINT64_C(1) << (hi + 1))) { hi++; m &= ~(UINT64_C(1) << hi); }
    s390x_rsy(s, 0xebu, 0x04u, lo, hi, l->sp, (int32_t)(16 + (int)(lo - 2) * 8));
  }
  s390x_rsy(s, 0xebu, 0x04u, 14, 14, l->sp, 112); /* lg r14,112(r15) */
}

static void s390x_prologue(S390xLayout *l) {
  AirS390xCode *s = l->s;
  /* Save caller-preserved registers in the caller's 160-byte save area. */
  s390x_save_gprs(l);
  if (l->f->is_vararg) {
    s390x_rsy(s, 0xebu, 0x24u, 2, 5, l->sp, 16); /* stmg r2,r5,16(r15) */
    for (unsigned r = 0; r <= 6; r += 2)
      s390x_mem(s, 0, r, l->sp, 128 + (int64_t)r * 4, 8, 1, 0, l->tmp);
  }
  s390x_mov(s, l->r0, l->sp);
  s390x_addr(s, l->sp, l->sp, -(int64_t)l->size, l->tmp);
  s390x_mem(s, 0, l->r0, l->sp, 0, 8, 0, 0, l->tmp); /* back chain [sp+0] = caller_sp */
  s390x_mov(s, l->fp, l->sp);
  for (int i = 0; i < l->f->npins; i++)
    s390x_stack(l, 0, (unsigned)l->f->pin_regs[i], l->pins + (unsigned)i * 8, 0);
  S390xArgs used = {0};
  for (unsigned i = 0; i < l->f->argc; i++) {
    S390xArg a = s390x_arg_loc(&l->abi, &used, l->f->param_f64[i]);
    if (i < 32 && (l->arg_live_mask & (1u << i))) continue;
    unsigned src_reg = a.reg;
    if (a.stack >= 0) {
      s390x_stack(l, 1, l->t0, l->size + (unsigned)a.stack, 0);
      src_reg = l->t0;
    }
    unsigned slot = l->arg_live_mask ? (unsigned)l->arg_home_slot[i] : i;
    if (a.fp && !(a.reg & 1u) && a.reg / 2 < 4) l->homed_fpr_args[a.reg / 2] = i + 1;
    s390x_stack(l, 0, src_reg, l->args + slot * 8, a.fp);
  }
}

static void s390x_return(S390xLayout *l) {
  s390x_rr(l->s, 0x07u, 15, l->link); /* br r14 */
}

static void s390x_epilogue_body(S390xLayout *l) {
  for (int i = 0; i < l->f->npins; i++) {
    unsigned reg = (unsigned)l->f->pin_regs[i];
    if (s390x_callee_saved(l, reg))
      s390x_stack(l, 1, reg, l->pins + (unsigned)i * 8, 0);
  }
  s390x_restore_gprs(l);
}

static void s390x_epilogue(S390xLayout *l) {
  s390x_epilogue_body(l);
  s390x_return(l);
}

static int s390x_tail_call_eligible(const S390xLayout *l, const AirValue *v) {
  const AirFunction *f = l->f;
  const AirCall *call = &f->calls[v->aux];
  if (!call->is_sibling_tail || call->is_vararg || f->is_vararg ||
      f->has_setjmp || f->npins || f->nasms ||
      call->ret_f64 != (uint8_t)(f->ret_f64 != 0))
    return 0;
  /* Keep lmg r6,r15 in single disp20 form so l->tmp (r1) is not clobbered,
   * and limit int args to r2..r5 (<= 4) so restoring r6 does not overwrite arg 5. */
  if (!s390x_disp20_ok((int64_t)l->size + 48)) return 0;
  unsigned ni = 0, nf = 0;
  for (unsigned j = 0; j < call->nargs; j++) {
    if (f->call_args[call->arg_start + j].is_f64) nf++;
    else ni++;
  }
  return ni <= 4 && nf <= 4;
}

static int s390x_tail_call(S390xLayout *l, const AirValue *v, int frameless) {
  AirS390xCode *s = l->s;
  const AirCall *call = &l->f->calls[v->aux];
  S390xArgs used = {0};
  for (unsigned j = 0; j < call->nargs; j++) {
    const AirCallArg *arg = &l->f->call_args[call->arg_start + j];
    S390xArg a = s390x_arg_loc(&l->abi, &used, arg->is_f64);
    AirType aty = l->f->v[arg->val].type;
    int single = aty == AIR_F32;
    if (a.fp) {
      if (l->a->reg[arg->val] >= 0 && air_is_float_type(aty))
        s390x_fmov(s, a.reg, (unsigned)l->a->reg[arg->val]);
      else {
        s390x_read(l, arg->val, l->t0);
        s390x_bitcast_i2f(s, a.reg, l->t0, single, l->tmp);
      }
    } else {
      s390x_read(l, arg->val, a.reg);
      if (s390x_is_i32(aty)) s390x_extend_for_64(s, a.reg, a.reg, aty);
    }
  }
  if (call->is_short == 2) {
    /* Direct sibling tail call: a real branch, not a load from a JIT cell. */
    if (!frameless) s390x_epilogue_body(l);
    return s390x_direct_jump(l, call->short_data_idx);
  }
  if (call->is_short) {
    if (!s390x_blob(l, l->tmp, call->short_data_idx, 0)) return 0;
    s390x_mem(s, 1, l->tmp, l->tmp, 0, 8, 0, 0, l->t0);
  } else {
    s390x_read(l, v->a, l->tmp);
  }
  if (!frameless) s390x_epilogue_body(l);
  s390x_rr(s, 0x07u, 15, l->tmp); /* br r1 */
  return 1;
}

static int s390x_call(S390xLayout *l, const AirValue *v) {
  AirS390xCode *s = l->s;
  const AirCall *call = &l->f->calls[v->aux];
  s390x_save_call_pins(l, 0);
  S390xArgs used = {0};
  for (unsigned j = 0; j < call->nargs; j++) {
    const AirCallArg *arg = &l->f->call_args[call->arg_start + j];
    S390xArg a = s390x_arg_loc(&l->abi, &used, arg->is_f64);
    AirType aty = l->f->v[arg->val].type;
    int single = aty == AIR_F32;
    if (a.stack >= 0) {
      s390x_read(l, arg->val, l->t0);
      if (s390x_is_i32(aty)) s390x_extend_for_64(s, l->t0, l->t0, aty);
      if (single)
        s390x_mem(s, 0, l->t0, l->sp, (int64_t)a.stack + 4, 4, 0, 0, l->tmp);
      else
        s390x_stack(l, 0, l->t0, (unsigned)a.stack, 0);
    } else if (a.fp) {
      if (l->a->reg[arg->val] >= 0 && air_is_float_type(aty))
        s390x_fmov(s, a.reg, (unsigned)l->a->reg[arg->val]);
      else {
        s390x_read(l, arg->val, l->t0);
        s390x_bitcast_i2f(s, a.reg, l->t0, single, l->tmp);
      }
    } else {
      s390x_read(l, arg->val, a.reg);
      if (s390x_is_i32(aty)) s390x_extend_for_64(s, a.reg, a.reg, aty);
    }
  }
  if (call->is_short == 2) {
    /* Direct call: the symbol is the callee, not a pointer cell holding its
     * address. is_short==1 keeps the JIT-cell indirection below. */
    return s390x_direct_call(l, call->short_data_idx);
  }
  if (call->is_short) {
    if (!s390x_blob(l, l->tmp, call->short_data_idx, 0)) return 0;
    s390x_mem(s, 1, l->tmp, l->tmp, 0, 8, 0, 0, l->t0);
  } else {
    s390x_read(l, v->a, l->tmp);
  }
  s390x_rr(s, 0x0du, l->link, l->tmp); /* basr r14, r1 */
  return 1;
}

static void s390x_bin_tf(AirS390xCode *s, AirOp op, unsigned dst, unsigned a, unsigned b,
                         unsigned tmp, uint32_t tf) {
  if (op == AIR_SHL) { s390x_rsy(s, 0xebu, 0x0du, dst, a, b, 0); return; }
  if (op == AIR_SHR) { s390x_rsy(s, 0xebu, 0x0cu, dst, a, b, 0); return; }
  if (op == AIR_SAR) { s390x_rsy(s, 0xebu, 0x0au, dst, a, b, 0); return; }
  /* z196+ 3-operand distinct-operands facility (STFLE bit 45): avoids LGR copy. */
  if ((tf & AIR_FEATURE_S390_Z196) && dst != a) {
    uint16_t k_opc = 0;
    switch (op) {
    case AIR_ADD: k_opc = 0xb9e8u; break; /* agrk */
    case AIR_SUB: k_opc = 0xb9e9u; break; /* sgrk */
    case AIR_AND: k_opc = 0xb9e4u; break; /* ngrk */
    case AIR_OR:  k_opc = 0xb9e6u; break; /* ogrk */
    case AIR_XOR: k_opc = 0xb9e7u; break; /* xgrk */
    default: break;
    }
    if (k_opc) {
      s390x_rrf_m(s, k_opc, dst, a, b);
      return;
    }
  }
  if (dst != a && op != AIR_SDIV && op != AIR_UDIV && op != AIR_SMOD &&
      op != AIR_UMOD && op != AIR_UMULHI) {
    if (dst == b) {
      if (op != AIR_SUB) {
        b = a;
      } else {
        s390x_mov(s, tmp, b);
        s390x_mov(s, dst, a);
        b = tmp;
      }
    } else {
      s390x_mov(s, dst, a);
    }
    a = dst;
  }
  switch (op) {
  case AIR_ADD: s390x_rre(s, 0xb908u, a, b); break; /* agr */
  case AIR_SUB: s390x_rre(s, 0xb909u, a, b); break; /* sgr */
  case AIR_MUL: s390x_rre(s, 0xb90cu, a, b); break; /* msgr */
  case AIR_AND: s390x_rre(s, 0xb980u, a, b); break; /* ngr */
  case AIR_OR:  s390x_rre(s, 0xb981u, a, b); break; /* ogr */
  case AIR_XOR: s390x_rre(s, 0xb982u, a, b); break; /* xgr */
  case AIR_UMULHI:
    /* mlgr requires even/odd pair (r12, r13); multiplier in tmp (r1) if b aliases r12/r13. */
    if (b == 12 || b == 13) { s390x_mov(s, tmp, b); b = tmp; }
    s390x_mov(s, 13, a);
    s390x_rre(s, 0xb986u, 12, b); /* mlgr r12, b -> r12 = hi64, r13 = lo64 */
    s390x_mov(s, dst, 12);
    break;
  case AIR_SDIV: case AIR_SMOD:
    if (b == 12 || b == 13) { s390x_mov(s, tmp, b); b = tmp; }
    s390x_mov(s, 13, a);
    s390x_rre(s, 0xb90du, 12, b); /* dsgr r12, b -> r12 = rem, r13 = quot */
    s390x_mov(s, dst, op == AIR_SMOD ? 12u : 13u);
    break;
  case AIR_UDIV: case AIR_UMOD:
    /* Move divisor out of r12/r13 and copy dividend a into r13 BEFORE zeroing
     * r12 (the upper 64 bits of the 128-bit dividend), because s390x_value()
     * passes a in l->t0 (r12). Zeroing r12 first clobbered the dividend. */
    if (b == 12 || b == 13) { s390x_mov(s, tmp, b); b = tmp; }
    s390x_mov(s, 13, a);
    s390x_ri(s, 0xa7u, 12, 0x9u, 0); /* lghi r12, 0 */
    s390x_rre(s, 0xb987u, 12, b); /* dlgr r12, b -> r12 = rem, r13 = quot */
    s390x_mov(s, dst, op == AIR_UMOD ? 12u : 13u);
    break;
  default:
    s->failed = 1;
  }
}

static inline void s390x_bin(AirS390xCode *s, AirOp op, unsigned dst, unsigned a, unsigned b,
                             unsigned tmp) {
  s390x_bin_tf(s, op, dst, a, b, tmp, 0u);
}

static int s390x_bin_imm_tf(AirS390xCode *s, AirOp op, unsigned dst, unsigned src,
                            uint64_t imm, uint32_t tf) {
  if (op == AIR_SHL || op == AIR_SHR || op == AIR_SAR) {
    if (!risc_s390x_shift_immediate(imm)) { s390x_mov(s, dst, src); return 1; }
    unsigned cnt = (unsigned)(imm & 63u);
    uint8_t op2 = op == AIR_SHL ? 0x0du : op == AIR_SHR ? 0x0cu : 0x0au;
    s390x_rsy(s, 0xebu, op2, dst, src, 0, (int32_t)cnt);
    return 1;
  }
  if (op == AIR_ADD || op == AIR_SUB) {
    int64_t si = (int64_t)(op == AIR_SUB ? (0ULL - imm) : imm);
    if (dst == src && risc_s390x_add_imm16(si)) {
      s390x_ri(s, 0xa7u, dst, 0xbu, (int16_t)si); /* aghi */
      return 1;
    }
    if ((tf & AIR_FEATURE_S390_Z196) && dst != src && risc_s390x_add_imm16(si)) {
      s390x_rie_d(s, 0xd9u, dst, src, (int16_t)si); /* aghik */
      return 1;
    }
    if (dst == src && risc_s390x_add_imm32(si)) {
      s390x_ril(s, 0xc2u, dst, 0x8u, (uint32_t)(int32_t)si); /* agfi */
      return 1;
    }
    if (risc_s390x_disp20(si)) {
      s390x_rxy(s, 0xe3u, 0x71u, dst, 0, src, (int32_t)si); /* lay */
      return 1;
    }
  }
  if (op == AIR_MUL) {
    int64_t si = (int64_t)imm;
    if (si >= -32768 && si <= 32767) {
      s390x_mov(s, dst, src);
      s390x_ri(s, 0xa7u, dst, 0xdu, (int16_t)si); /* mghi */
      return 1;
    }
    if (si >= INT32_MIN && si <= INT32_MAX) {
      s390x_mov(s, dst, src);
      s390x_ril(s, 0xc2u, dst, 0x0u, (uint32_t)(int32_t)si); /* msgfi */
      return 1;
    }
  }
  if (op == AIR_AND && imm != 0u && imm != UINT64_MAX) {
    /* Single contiguous bitmask -> 1-insn RISBG (z10+) / RISBGN (z13+, no CC). */
    unsigned tz = (unsigned)__builtin_ctzll(imm);
    unsigned lz = (unsigned)__builtin_clzll(imm);
    unsigned width = 64u - lz - tz;
    uint64_t check = (width == 64u) ? UINT64_MAX : (((UINT64_C(1) << width) - 1u) << tz);
    if (imm == check) {
      s390x_risbg(s, dst, src, (uint8_t)lz, (uint8_t)((63u - tz) | 0x80u), 0u,
                  (tf & AIR_FEATURE_S390_LOC2) != 0);
      return 1;
    }
  }
  if ((op == AIR_OR || op == AIR_XOR) && imm <= UINT32_MAX) {
    s390x_mov(s, dst, src);
    if (op == AIR_OR && imm <= 0xffffu)
      s390x_ri(s, 0xa5u, dst, 0xbu, (int16_t)(uint16_t)imm); /* oill (4B) */
    else
      s390x_ril(s, 0xc0u, dst, op == AIR_OR ? 0xdu : 0x7u, (uint32_t)imm); /* oilf/xilf */
    return 1;
  }
  return 0;
}

static inline int s390x_bin_imm(AirS390xCode *s, AirOp op, unsigned dst, unsigned src, uint64_t imm) {
  return s390x_bin_imm_tf(s, op, dst, src, imm, 0u);
}

/* Native 32-bit s390x ALU: ar/sr/msr/nr/or/xr/sll/srl/sra + z196 ark/srk/nrk/ork/xrk/sllk/srlk/srak. */
static void s390x_bin32_tf(AirS390xCode *s, AirOp op, unsigned dst, unsigned a, unsigned b,
                           unsigned tmp, uint32_t tf) {
  if (op == AIR_SHL || op == AIR_SHR || op == AIR_SAR) {
    /* Mask shift count to 5 bits so 32-bit shift semantics match C/AIR (0..31). */
    s390x_mov32(s, tmp, b);
    s390x_ril(s, 0xc0u, tmp, 0xbu, 31u); /* nilf tmp, 31 */
    if (tf & AIR_FEATURE_S390_Z196) {
      uint8_t op2 = op == AIR_SHL ? 0xdfu : op == AIR_SHR ? 0xdeu : 0xdcu;
      s390x_rsy(s, 0xebu, op2, dst, a, tmp, 0); /* sllk/srlk/srak */
    } else {
      s390x_mov32(s, dst, a);
      uint8_t rs_op = op == AIR_SHL ? 0x89u : op == AIR_SHR ? 0x88u : 0x8au;
      s390x_rx(s, rs_op, dst, 0, tmp, 0); /* sll/srl/sra */
    }
    return;
  }
  if ((tf & AIR_FEATURE_S390_Z196) && dst != a) {
    uint16_t k_opc = 0;
    switch (op) {
    case AIR_ADD: k_opc = 0xb9f8u; break; /* ark */
    case AIR_SUB: k_opc = 0xb9f9u; break; /* srk */
    case AIR_AND: k_opc = 0xb9f4u; break; /* nrk */
    case AIR_OR:  k_opc = 0xb9f6u; break; /* ork */
    case AIR_XOR: k_opc = 0xb9f7u; break; /* xrk */
    default: break;
    }
    if (k_opc) { s390x_rrf_m(s, k_opc, dst, a, b); return; }
  }
  if (dst != a) {
    if (dst == b) {
      if (op != AIR_SUB) {
        b = a;
      } else {
        s390x_mov32(s, tmp, b);
        s390x_mov32(s, dst, a);
        b = tmp;
      }
    } else {
      s390x_mov32(s, dst, a);
    }
    a = dst;
  }
  switch (op) {
  case AIR_ADD: s390x_rr(s, 0x1au, a, b); break;     /* ar  (2B) */
  case AIR_SUB: s390x_rr(s, 0x1bu, a, b); break;     /* sr  (2B) */
  case AIR_MUL: s390x_rre(s, 0xb252u, a, b); break;  /* msr (4B) */
  case AIR_AND: s390x_rr(s, 0x14u, a, b); break;     /* nr  (2B) */
  case AIR_OR:  s390x_rr(s, 0x16u, a, b); break;     /* or  (2B) */
  case AIR_XOR: s390x_rr(s, 0x17u, a, b); break;     /* xr  (2B) */
  default: s->failed = 1;
  }
}

static int s390x_bin32_imm_tf(AirS390xCode *s, AirOp op, unsigned dst, unsigned src,
                              uint64_t imm, uint32_t tf) {
  uint32_t u32 = (uint32_t)imm;
  int32_t s32 = (int32_t)u32;
  if (op == AIR_SHL || op == AIR_SHR || op == AIR_SAR) {
    unsigned cnt = u32 & 31u;
    if (!cnt) { s390x_mov32(s, dst, src); return 1; }
    if ((tf & AIR_FEATURE_S390_Z196) && dst != src) {
      uint8_t op2 = op == AIR_SHL ? 0xdfu : op == AIR_SHR ? 0xdeu : 0xdcu;
      s390x_rsy(s, 0xebu, op2, dst, src, 0, (int32_t)cnt); /* sllk/srlk/srak */
      return 1;
    }
    s390x_mov32(s, dst, src);
    uint8_t rs_op = op == AIR_SHL ? 0x89u : op == AIR_SHR ? 0x88u : 0x8au;
    s390x_rx(s, rs_op, dst, 0, 0, (uint16_t)cnt); /* sll/srl/sra */
    return 1;
  }
  if (op == AIR_ADD || op == AIR_SUB) {
    int32_t d = op == AIR_SUB ? (int32_t)(0u - u32) : s32;
    if (d >= -32768 && d <= 32767) {
      if (dst == src) {
        s390x_ri(s, 0xa7u, dst, 0xau, (int16_t)d); /* ahi */
        return 1;
      }
      if (tf & AIR_FEATURE_S390_Z196) {
        s390x_rie_d(s, 0xd8u, dst, src, (int16_t)d); /* ahik */
        return 1;
      }
      s390x_mov32(s, dst, src);
      s390x_ri(s, 0xa7u, dst, 0xau, (int16_t)d); /* ahi */
      return 1;
    }
    s390x_mov32(s, dst, src);
    s390x_ril(s, 0xc2u, dst, 0x9u, (uint32_t)d); /* afi */
    return 1;
  }
  if (op == AIR_MUL) {
    s390x_mov32(s, dst, src);
    if (s32 >= -32768 && s32 <= 32767)
      s390x_ri(s, 0xa7u, dst, 0xcu, (int16_t)s32); /* mhi */
    else
      s390x_ril(s, 0xc2u, dst, 0x1u, u32); /* msfi */
    return 1;
  }
  if (op == AIR_AND || op == AIR_OR || op == AIR_XOR) {
    s390x_mov32(s, dst, src);
    uint8_t op2 = op == AIR_AND ? 0xbu : op == AIR_OR ? 0xdu : 0x7u;
    s390x_ril(s, 0xc0u, dst, op2, u32); /* nilf / oilf / xilf */
    return 1;
  }
  return 0;
}

static void s390x_rmw(S390xLayout *l, AirOp op, unsigned width) {
  /* Inputs: l->t0 (r12) = addr, l->t1 (r13) = val. Returns old in r12.
   * Since s390x_clobbers includes AIR_ATOMIC_RMW, r2..r5 are free. */
  AirS390xCode *s = l->s;
  unsigned addr = l->t0, val = l->t1;
  unsigned old = 2, updated = 3;
  if (width == 8 || width == 4) {
    /* Primer v5 p. 46, 63, FAQ #3: z196+ Interlocked-Access 1-insn atomic RMW
     * has zero uncontended penalty and eliminates CSG retry loops. */
    if ((l->f->target_features & AIR_FEATURE_S390_Z196) &&
        (op == AIR_ADD || op == AIR_SUB || op == AIR_AND || op == AIR_OR || op == AIR_XOR)) {
      unsigned rhs = val;
      if (op == AIR_SUB) {
        rhs = updated;
        if (width == 8) s390x_rre(s, 0xb903u, rhs, val); /* lcgr rhs, val */
        else s390x_rr(s, 0x13u, rhs, val);               /* lcr  rhs, val */
      }
      if (width == 8) {
        if (op == AIR_ADD || op == AIR_SUB) s390x_laag(s, old, rhs, addr, 0);
        else if (op == AIR_AND)             s390x_lang(s, old, rhs, addr, 0);
        else if (op == AIR_OR)              s390x_laog(s, old, rhs, addr, 0);
        else                                s390x_laxg(s, old, rhs, addr, 0);
        s390x_mov(s, addr, old);
      } else {
        if (op == AIR_ADD || op == AIR_SUB) s390x_laa(s, old, rhs, addr, 0);
        else if (op == AIR_AND)             s390x_lan(s, old, rhs, addr, 0);
        else if (op == AIR_OR)              s390x_lao(s, old, rhs, addr, 0);
        else                                s390x_lax(s, old, rhs, addr, 0);
        s390x_rre(s, 0xb916u, addr, old); /* llgfr addr, old */
      }
      return;
    }
    if (width == 8) s390x_mem(s, 1, old, addr, 0, 8, 0, 0, l->tmp);
    else s390x_mem(s, 1, old, addr, 0, 4, 0, 0, l->tmp);
    unsigned loop = s->len;
    s390x_mov(s, updated, old);
    s390x_bin(s, op, updated, updated, val, l->tmp);
    s390x_rsy(s, 0xebu, width == 8 ? 0x30u : 0x14u, old, updated, addr, 0); /* csg / csy */
    int64_t back = ((int64_t)loop - (int64_t)s->len) >> 1;
    s390x_brc(s, 6u, (int16_t)back); /* branch back if CC != 0 */
    if (width == 4) s390x_rre(s, 0xb916u, addr, old);
    else s390x_mov(s, addr, old);
    return;
  }
  /* Subword (1 or 2 bytes) via 32-bit csy on 4-byte aligned word.
   * Big-endian lane shift = ((4 - width) - (addr & 3)) * 8. */
  unsigned shift = 4, mask = 5;
  s390x_ri(s, 0xa7u, shift, 0x9u, 3);               /* lghi r4, 3 */
  s390x_rre(s, 0xb980u, shift, addr);               /* ngr r4, addr -> byte_off */
  s390x_ri(s, 0xa7u, l->tmp, 0x9u, (int16_t)(4 - width)); /* lghi r1, 4 - width */
  s390x_rre(s, 0xb909u, l->tmp, shift);             /* sgr r1, r4 */
  s390x_rsy(s, 0xebu, 0x0du, shift, l->tmp, 0, 3);  /* sllg r4, r1, 3 -> bit shift */
  s390x_ri(s, 0xa7u, l->tmp, 0x9u, -4);             /* lghi r1, -4 */
  s390x_rre(s, 0xb980u, addr, l->tmp);              /* ngr addr, r1 (align down to 4B) */
  s390x_imm(s, mask, width == 1 ? 0xffu : 0xffffu);
  s390x_rsy(s, 0xebu, 0x0du, mask, mask, shift, 0); /* sllg mask, mask, 0(shift) */
  s390x_mem(s, 1, old, addr, 0, 4, 0, 0, l->tmp);
  unsigned loop = s->len;
  s390x_rsy(s, 0xebu, 0x0cu, updated, old, shift, 0);  /* srlg updated, old, 0(shift) */
  s390x_bin(s, op, updated, updated, val, l->tmp);
  s390x_rsy(s, 0xebu, 0x0du, updated, updated, shift, 0); /* sllg updated, updated, 0(shift) */
  s390x_rre(s, 0xb982u, updated, old);                /* xgr updated, old */
  s390x_rre(s, 0xb980u, updated, mask);               /* ngr updated, mask */
  s390x_rre(s, 0xb982u, updated, old);                /* xgr updated, old */
  s390x_rsy(s, 0xebu, 0x14u, old, updated, addr, 0);  /* csy old, updated, 0(addr) */
  int64_t back = ((int64_t)loop - (int64_t)s->len) >> 1;
  s390x_brc(s, 6u, (int16_t)back);
  s390x_rsy(s, 0xebu, 0x0cu, addr, old, shift, 0);    /* srlg addr, old, 0(shift) */
}

static void s390x_cas(S390xLayout *l, unsigned width) {
  /* Inputs: l->t0 (r12) = addr, l->t1 (r13) = expected, r2 = replacement.
   * Returns old value in r12. */
  AirS390xCode *s = l->s;
  unsigned addr = l->t0, expect = l->t1, value = 2;
  if (width == 8 || width == 4) {
    s390x_rsy(s, 0xebu, width == 8 ? 0x30u : 0x14u, expect, value, addr, 0); /* csg / csy */
    if (width == 4) s390x_rre(s, 0xb916u, addr, expect); /* llgfr addr, expect */
    else s390x_mov(s, addr, expect);
    return;
  }
  unsigned old = 3, updated = 4, shift = 5;
  s390x_ext(s, expect, expect, width, 0);
  s390x_ext(s, value, value, width, 0);
  s390x_ri(s, 0xa7u, shift, 0x9u, 3);
  s390x_rre(s, 0xb980u, shift, addr);
  s390x_ri(s, 0xa7u, l->tmp, 0x9u, (int16_t)(4 - width));
  s390x_rre(s, 0xb909u, l->tmp, shift);
  s390x_rsy(s, 0xebu, 0x0du, shift, l->tmp, 0, 3);
  s390x_ri(s, 0xa7u, l->tmp, 0x9u, -4);
  s390x_rre(s, 0xb980u, addr, l->tmp);
  unsigned mask = l->tmp;
  s390x_imm(s, l->r0, width == 1 ? 0xffu : 0xffffu);
  s390x_rsy(s, 0xebu, 0x0du, mask, l->r0, shift, 0);
  s390x_rsy(s, 0xebu, 0x0du, expect, expect, shift, 0);
  s390x_rsy(s, 0xebu, 0x0du, value, value, shift, 0);
  s390x_mem(s, 1, old, addr, 0, 4, 0, 0, l->r0);
  unsigned loop = s->len;
  s390x_mov(s, updated, old);
  s390x_rre(s, 0xb980u, updated, mask);               /* (old & mask) == expect? */
  s390x_rre(s, 0xb920u, updated, expect);             /* cgr updated, expect */
  unsigned mismatch_brc = s->len;
  s390x_brc(s, 6u, 0);                                /* jne done */
  s390x_mov(s, updated, old);
  s390x_rre(s, 0xb982u, updated, value);
  s390x_rre(s, 0xb980u, updated, mask);
  s390x_rre(s, 0xb982u, updated, old);
  s390x_rsy(s, 0xebu, 0x14u, old, updated, addr, 0);  /* csy old, updated, 0(addr) */
  int64_t back = ((int64_t)loop - (int64_t)s->len) >> 1;
  s390x_brc(s, 6u, (int16_t)back);
  /* Patch mismatch jump to here */
  int16_t done_half = (int16_t)(((int64_t)s->len - (int64_t)mismatch_brc) >> 1);
  s->bytes[mismatch_brc + 2] = (uint8_t)((uint16_t)done_half >> 8);
  s->bytes[mismatch_brc + 3] = (uint8_t)done_half;
  s390x_rsy(s, 0xebu, 0x0cu, addr, old, shift, 0);
  s390x_ext(s, addr, addr, width, 0);
}

static void s390x_bitop(S390xLayout *l, unsigned op, int lock) {
  AirS390xCode *s = l->s;
  unsigned addr = l->t0, bit = l->t1, tmp = l->tmp, byte_v = 2, mask_r = 3;
  s390x_rsy(s, 0xebu, 0x0au, tmp, bit, 0, 3);        /* srag tmp, bit, 3 */
  s390x_rre(s, 0xb908u, addr, tmp);                  /* agr addr, tmp */
  s390x_ri(s, 0xa7u, tmp, 0x9u, 7);                  /* lghi tmp, 7 */
  s390x_rre(s, 0xb980u, bit, tmp);                   /* ngr bit, tmp */
  s390x_ri(s, 0xa7u, tmp, 0x9u, 1);                  /* lghi tmp, 1 */
  s390x_rsy(s, 0xebu, 0x0du, bit, tmp, bit, 0);      /* sllg bit, tmp, 0(bit) */
  if (op == 0 || !lock) {
    s390x_mem(s, 1, byte_v, addr, 0, 1, 0, 0, tmp);
    if (op) {
      s390x_mov(s, mask_r, byte_v);
      if (op == 1) s390x_rre(s, 0xb981u, mask_r, bit);      /* ogr */
      else if (op == 3) s390x_rre(s, 0xb982u, mask_r, bit); /* xgr */
      else {
        s390x_imm(s, tmp, UINT64_MAX);
        s390x_rre(s, 0xb982u, tmp, bit);
        s390x_rre(s, 0xb980u, mask_r, tmp);                 /* ngr */
      }
      s390x_mem(s, 0, mask_r, addr, 0, 1, 0, 0, tmp);
    }
    s390x_rre(s, 0xb980u, byte_v, bit); /* ngr */
  } else {
    /* s390x_rmw uses r2..r5, so keep the bit mask only in stack scratch. */
    s390x_stack(l, 0, bit, l->saved, 0);
    if (op == 2) {
      s390x_imm(s, tmp, UINT64_MAX);
      s390x_rre(s, 0xb982u, bit, tmp);
    }
    s390x_rmw(l, op == 1 ? AIR_OR : op == 2 ? AIR_AND : AIR_XOR, 1);
    s390x_stack(l, 1, tmp, l->saved, 0);
    s390x_mov(s, byte_v, addr);
    s390x_rre(s, 0xb980u, byte_v, tmp);
  }
  s390x_rre(s, 0xb902u, byte_v, byte_v); /* ltgr */
  s390x_setcc_tf(s, addr, 6u, l->f->target_features); /* != 0 */
}

static int s390x_copy_small(S390xLayout *l, unsigned size) {
  AirS390xCode *s = l->s;
  unsigned dst = l->t0, src = l->t1, tmp = l->tmp;
  if (!size || size > 256u) return 0;
  /* 1-byte copy cannot destructively overlap; single MVC suffices. */
  if (size == 1u) {
    s390x_mvc(s, 1u, dst, 0u, src, 0u);
    return !s->failed;
  }
  /* z13+ VX branchless, overlap-safe multi-vector copy via VLM/VSTM:
   * Loading all bytes into scratch v16..v31 before storing preserves exact
   * memmove semantics with zero runtime overlap branch (2 insns for 16..256B
   * multiples of 16, 4 insns with overlapping 16B tail for 17..240B). */
  if ((l->f->target_features & AIR_FEATURE_S390_VX) && size >= 16u &&
      ((size & 15u) == 0u || size <= 240u)) {
    unsigned k = size >> 4;
    if ((size & 15u) == 0u) {
      if (k == 1u) {
        s390x_vrx(s, 0x06u, 16u, src, 0u, 0u);
        s390x_vrx(s, 0x0eu, 16u, dst, 0u, 0u);
      } else {
        s390x_vlm(s, 16u, 16u + k - 1u, src, 0u);
        s390x_vstm(s, 16u, 16u + k - 1u, dst, 0u);
      }
      return !s->failed;
    }
    unsigned tail_off = size - 16u;
    if (k == 1u)
      s390x_vrx(s, 0x06u, 16u, src, 0u, 0u);
    else
      s390x_vlm(s, 16u, 16u + k - 1u, src, 0u);
    s390x_vrx(s, 0x06u, 16u + k, src, tail_off, 0u);
    if (k == 1u)
      s390x_vrx(s, 0x0eu, 16u, dst, 0u, 0u);
    else
      s390x_vstm(s, 16u, 16u + k - 1u, dst, 0u);
    s390x_vrx(s, 0x0eu, 16u + k, dst, tail_off, 0u);
    return !s->failed;
  }
  /* Overlap-safe memmove semantics using native IBM Z MVC on the fast path:
   * MVC copies left-to-right byte-by-byte, which is exact whenever dst <= src
   * or dst >= src + size (i.e. unsigned (dst - src - 1) >= size - 1).
   * Only destructive forward overlap (0 < dst - src < size) takes the compact
   * reverse byte loop. */
  s390x_mov(s, tmp, dst);
  s390x_rre(s, 0xb909u, tmp, src);               /* sgr tmp, src */
  s390x_ri(s, 0xa7u, tmp, 0xbu, -1);             /* aghi tmp, -1 */
  s390x_cmp_imm(s, tmp, (uint64_t)(size - 1u), AIR_CC_UGE); /* clgfi tmp, size-1 */
  unsigned mvc_br = s->len;
  s390x_brc(s, 10u, 0);                          /* brc 10 (UGE), .Lmvc */

  if (l->f->target_features & AIR_FEATURE_S390_MI3) {
    /* z15+ MVCRL (0xE50A, PoP 7-342 / Primer v5 p. 63): 2-insn right-to-left copy. */
    s390x_ri(s, 0xa7u, 0u, 0x9u, (int16_t)(size - 1u)); /* lghi r0, size - 1 */
    s390x_mvcrl(s, dst, 0u, src, 0u);
  } else {
    /* Compact reverse loop for destructive forward overlap (src < dst < src+size):
     * tmp counts size..1; llgc/stcy index with disp = -1 -> bytes size-1..0. */
    s390x_imm(s, tmp, size);
    unsigned rev_loop = s->len;
    s390x_mem_reg(s, 1, l->r0, src, tmp, -1, 1, 0, 0, tmp); /* llgc r0, -1(tmp, src) */
    s390x_mem_reg(s, 0, l->r0, dst, tmp, -1, 1, 0, 0, tmp); /* stcy r0, -1(tmp, dst) */
    unsigned brctg_pos = s->len;
    int16_t loop_half = (int16_t)(((int64_t)rev_loop - (int64_t)brctg_pos) >> 1);
    s390x_brctg(s, tmp, loop_half);
  }
  unsigned done_br = s->len;
  s390x_brc(s, 15u, 0);                          /* brc 15, .Ldone */

  unsigned mvc_pos = s->len;
  s390x_mvc(s, size, dst, 0u, src, 0u);          /* mvc 0(size, dst), 0(src) */
  unsigned done_pos = s->len;

  if (s->failed) return 0;
  int16_t mvc_half = (int16_t)(((int64_t)mvc_pos - (int64_t)mvc_br) >> 1);
  s->bytes[mvc_br + 2] = (uint8_t)((uint16_t)mvc_half >> 8);
  s->bytes[mvc_br + 3] = (uint8_t)mvc_half;
  int16_t done_half = (int16_t)(((int64_t)done_pos - (int64_t)done_br) >> 1);
  s->bytes[done_br + 2] = (uint8_t)((uint16_t)done_half >> 8);
  s->bytes[done_br + 3] = (uint8_t)done_half;
  return 1;
}

static int s390x_float_value(S390xLayout *l, unsigned id) {
  const AirValue *v = &l->f->v[id];
  AirS390xCode *s = l->s;
  int single = v->type == AIR_F32;
  unsigned dst = l->a->reg[id] >= 0 ? (unsigned)l->a->reg[id] : l->ftmp0;
  switch (v->op) {
  case AIR_ARG:
    if (air_is_float_type(v->type) && v->imm < 32 &&
        (l->arg_live_mask & (1u << v->imm)) && l->arg_live_fp[v->imm]) {
      s390x_fmov(s, dst, l->arg_live_reg[v->imm]);
      break;
    }
    return 0;
  case AIR_I2F: case AIR_BITCAST_I2F: {
    unsigned src = s390x_operand(l, v->a, l->t0);
    AirType src_ty = l->f->v[v->a].type;
    if (v->op == AIR_BITCAST_I2F)
      s390x_bitcast_i2f(s, dst, src, single, l->tmp);
    else if (src_ty == AIR_I32)
      s390x_rre(s, single ? 0xb394u : 0xb395u, dst, src); /* cefbr / cdfbr */
    else {
      if (src_ty == AIR_U32) { s390x_extend_for_64(s, l->t0, src, src_ty); src = l->t0; }
      s390x_rre(s, single ? 0xb3a4u : 0xb3a5u, dst, src); /* cegbr / cdgbr */
    }
    break;
  }
  case AIR_U2F: {
    unsigned src = s390x_operand(l, v->a, l->t0);
    if (s390x_is_i32(l->f->v[v->a].type)) {
      /* 32-bit unsigned zero-extended to 64-bit is always non-negative -> direct signed convert! */
      s390x_rre(s, 0xb916u, l->t0, src); /* llgfr */
      s390x_rre(s, single ? 0xb3a4u : 0xb3a5u, dst, l->t0); /* cegbr / cdgbr */
      break;
    }
    s390x_rre(s, 0xb902u, src, src); /* ltgr src, src */
    unsigned neg_br = s->len;
    s390x_brc(s, 4u, 0);             /* if < 0 (MSB=1), jump to unsigned adjustment */
    s390x_rre(s, single ? 0xb3a4u : 0xb3a5u, dst, src); /* cegbr / cdgbr */
    unsigned done_br = s->len;
    s390x_brc(s, 15u, 0);
    int16_t neg_half = (int16_t)(((int64_t)s->len - (int64_t)neg_br) >> 1);
    s->bytes[neg_br + 2] = (uint8_t)((uint16_t)neg_half >> 8);
    s->bytes[neg_br + 3] = (uint8_t)neg_half;
    /* (src >> 1) | (src & 1) -> convert -> * 2.0 */
    s390x_rsy(s, 0xebu, 0x0cu, l->t1, src, 0, 1); /* srlg r13, src, 1 */
    s390x_ri(s, 0xa7u, l->tmp, 0x9u, 1);
    s390x_rre(s, 0xb980u, l->tmp, src);
    s390x_rre(s, 0xb981u, l->t1, l->tmp);
    s390x_rre(s, single ? 0xb3a4u : 0xb3a5u, dst, l->t1);
    s390x_rre(s, single ? 0xb30au : 0xb31au, dst, dst); /* aebr / adbr dst, dst */
    int16_t done_half = (int16_t)(((int64_t)s->len - (int64_t)done_br) >> 1);
    s->bytes[done_br + 2] = (uint8_t)((uint16_t)done_half >> 8);
    s->bytes[done_br + 3] = (uint8_t)done_half;
    break;
  }
  case AIR_FADD: case AIR_FSUB: case AIR_FMUL: case AIR_FDIV:
  case AIR_FNEG: case AIR_FABS: case AIR_FSQRT: {
    unsigned fa = s390x_float_operand(l, v->a, l->ftmp0);
    unsigned fb = air_mode_arity(v->op, v->aux) == 2 ? s390x_float_operand(l, v->b, l->ftmp1) : 0;
    unsigned ftmp = fa == l->ftmp0 ? l->ftmp1 : l->ftmp0;
    s390x_fp_arith(s, v->op, dst, fa, fb, single, ftmp);
    break;
  }
  case AIR_FMA: {
    /* Native z/Architecture single-rounding IEEE-754 FMA: MADBR (f64) / MAEBR (f32).
     * Computes dst = v->a * v->b + v->c without clobbering aliased operands. */
    unsigned fa = s390x_float_operand(l, v->a, l->ftmp0);
    unsigned fb = s390x_float_operand(l, v->b, l->ftmp1);
    unsigned acc = dst;
    if (acc == fa || acc == fb) {
      if (l->ftmp0 != fa && l->ftmp0 != fb) acc = l->ftmp0;
      else if (l->ftmp1 != fa && l->ftmp1 != fb) acc = l->ftmp1;
      else {
        /* Both ftmp0 & ftmp1 hold fa/fb: spill fb to the 16B scratch slot and use MADB/MAEB! */
        s390x_stack(l, 0, fb, l->saved, 1);
        acc = fb;
        unsigned fc = s390x_float_operand(l, v->c, acc);
        if (fc != acc) s390x_rr(s, 0x28u, acc, fc); /* ldr acc, fc */
        unsigned off = l->saved;
        if (off < 4096u) {
          s390x_rxf(s, 0xedu, single ? 0x0eu : 0x1eu, acc, fa, 0u, l->sp, off);
        } else {
          s390x_imm(s, l->tmp, (int64_t)off);
          s390x_rre(s, 0xb908u, l->tmp, l->sp);
          s390x_rxf(s, 0xedu, single ? 0x0eu : 0x1eu, acc, fa, 0u, l->tmp, 0u);
        }
        if (acc != dst) s390x_rr(s, 0x28u, dst, acc);
        break;
      }
    }
    unsigned fc = s390x_float_operand(l, v->c, acc);
    if (fc != acc) s390x_rr(s, 0x28u, acc, fc); /* ldr acc, fc */
    s390x_rrd(s, single ? 0xb30eu : 0xb31eu, acc, fa, fb); /* maebr / madbr */
    if (acc != dst) s390x_rr(s, 0x28u, dst, acc);
    break;
  }
  case AIR_FCONVERT: {
    unsigned fa = s390x_float_operand(l, v->a, l->ftmp0);
    s390x_rre(s, single ? 0xb344u : 0xb304u, dst, fa); /* ledbr / ldebr */
    break;
  }
  default:
    return 0;
  }
  s390x_float_result(l, id, dst);
  return 1;
}

static void s390x_emit_cmp(S390xLayout *l, const AirValue *cv, AirCc *cc_out) {
  AirS390xCode *s = l->s;
  AirCc cc = (AirCc)cv->aux;
  const AirValue *left = &l->f->v[cv->a], *right = &l->f->v[cv->b];
  int is32 = s390x_is_i32(left->type) && s390x_is_i32(right->type);
  if (is32) {
    if (left->op == AIR_IMM && right->op != AIR_IMM) {
      cc = s390x_swap_cc(cc);
      s390x_cmp32_imm(s, s390x_operand(l, cv->b, l->t0), (uint32_t)left->imm, cc);
    } else if (right->op == AIR_IMM) {
      s390x_cmp32_imm(s, s390x_operand(l, cv->a, l->t0), (uint32_t)right->imm, cc);
    } else {
      s390x_cmp32_regs(s, s390x_operand(l, cv->a, l->t0),
                       s390x_operand(l, cv->b, l->t1), cc);
    }
    *cc_out = cc;
    return;
  }
  if (left->op == AIR_IMM && right->op != AIR_IMM &&
      s390x_cmp_imm_ok(left->imm, s390x_swap_cc(cc))) {
    cc = s390x_swap_cc(cc);
    unsigned r = s390x_operand(l, cv->b, l->t0);
    if (s390x_is_i32(right->type)) { s390x_extend_for_64(s, l->t0, r, right->type); r = l->t0; }
    s390x_cmp_imm(s, r, left->imm, cc);
  } else if (right->op == AIR_IMM && s390x_cmp_imm_ok(right->imm, cc)) {
    unsigned r = s390x_operand(l, cv->a, l->t0);
    if (s390x_is_i32(left->type)) { s390x_extend_for_64(s, l->t0, r, left->type); r = l->t0; }
    s390x_cmp_imm(s, r, right->imm, cc);
  } else {
    /* Keep register-register CGR/CLGR (fuses with BRCL on z15/z16/z17 Telum II;
     * memory-operand CG cracks into 2 uops and breaks compare+branch fusion). */
    unsigned ra = s390x_operand(l, cv->a, l->t0);
    unsigned rb = s390x_operand(l, cv->b, l->t1);
    if (s390x_is_i32(left->type)) { s390x_extend_for_64(s, l->t0, ra, left->type); ra = l->t0; }
    if (s390x_is_i32(right->type)) { s390x_extend_for_64(s, l->t1, rb, right->type); rb = l->t1; }
    s390x_cmp_regs(s, ra, rb, cc);
  }
  *cc_out = cc;
}

static int s390x_val_live_at(const S390xLayout *l, unsigned val_id, unsigned cur_id) {
  if (val_id >= cur_id) return 0;
  if (l->a->spill[val_id] == S390X_ARG_FOLDED) {
    if (val_id < l->blk_start) return 0;
    for (unsigned j = val_id + 1u; j < cur_id; j++)
      if (l->a->last[j] && s390x_clobbers(l->f->v[j].op, l->f->v[j].aux)) return 0;
    return 1;
  }
  if (l->a->spill[val_id] == S390X_VGET_FOLDED) {
    if (val_id < l->blk_start) return 0;
    int8_t vreg = l->var_reg[l->f->v[val_id].imm];
    for (unsigned j = val_id + 1u; j < cur_id; j++) {
      if (l->a->reg[j] == (int)vreg) return 0;
      if (l->a->last[j] && l->f->v[j].op == AIR_VSET &&
          l->f->v[j].imm < 256u && l->var_reg[l->f->v[j].imm] == vreg)
        return 0;
    }
    return 1;
  }
  int r = l->a->reg[val_id];
  if (r < 0) {
    return l->a->spill[val_id] >= 0 ||
           (l->f->v[val_id].op == AIR_ARG &&
            l->f->v[val_id].imm < 32u &&
            !(l->arg_live_mask & (1u << l->f->v[val_id].imm)));
  }
  if (val_id < l->blk_start) return 0;
  for (unsigned j = val_id + 1u; j < cur_id; j++) {
    AirOp op = l->f->v[j].op;
    if (op == AIR_CALL || op == AIR_RAW_ASM || op == AIR_BYTE_XLAT ||
        op == AIR_BYTE_SCAN_LUT || op == AIR_GF2P8AFFINE ||
        op == AIR_STRLEN || op == AIR_MEMCHR)
      return 0;
    if (l->a->reg[j] == r) return 0;
  }
  return 1;
}

static int s390x_direct_value(S390xLayout *l, unsigned id) {
  const AirValue *v = &l->f->v[id];
  AirS390xCode *s = l->s;
  int fp_dst = l->a->reg[id] >= 0 && air_is_float_type(v->type);
  unsigned dst = l->a->reg[id] >= 0 && !fp_dst ? (unsigned)l->a->reg[id] : l->t0;
  switch (v->op) {
  case AIR_FRAME_ADDR:
    if (l->a->spill[id] != AIR_FRAME_FOLDED)
      s390x_addr(s, dst, l->sp, (int64_t)l->frame + (int64_t)v->imm, l->tmp);
    break;
  case AIR_VGET:
    if (l->a->spill[id] == S390X_VGET_FOLDED) return 1;
    if (v->imm < 256u && l->var_reg[v->imm] >= 0) {
      if (s390x_is_i32(v->type) && s390x_is_i32(l->f->vars[v->imm].type))
        s390x_mov32(s, dst, (unsigned)l->var_reg[v->imm]);
      else
        s390x_mov(s, dst, (unsigned)l->var_reg[v->imm]);
      break;
    }
    if (!fp_dst) {
      s390x_stack(l, 1, dst, l->vars + (unsigned)v->imm * 8u, 0);
      break;
    }
    return 0;
  case AIR_VSET:
    if (v->imm < 256u && l->var_reg[v->imm] >= 0) {
      unsigned vreg = (unsigned)l->var_reg[v->imm];
      unsigned src = s390x_operand(l, v->a, vreg);
      if (s390x_is_i32(l->f->vars[v->imm].type))
        s390x_mov32(s, vreg, src);
      else if (s390x_is_i32(l->f->v[v->a].type))
        s390x_extend_for_64(s, vreg, src, l->f->v[v->a].type);
      else
        s390x_mov(s, vreg, src);
      return 1;
    }
    return 0;
  case AIR_LOAD: case AIR_STORE: {
    int load = v->op == AIR_LOAD;
    unsigned mw = (unsigned)v->aux & 15u;
    int fp = load ? (fp_dst && (mw == 4u || mw == 8u))
                  : ((v->aux & 32) && air_is_float_type(l->f->v[v->b].type) &&
                     l->a->reg[v->b] >= 0 && (mw == 4u || mw == 8u));
    S390xAddrMode am;
    int matched = (l->f->v[v->a].op == AIR_FRAME_ADDR ||
                   l->a->spill[v->a] == S390X_ADDR_FOLDED) &&
                  s390x_match_addr_mode(l->f, l->a, l->blk_start, v->a,
                                        (int64_t)l->frame, 1, &am);
    unsigned base = l->sp, idx = 0;
    int64_t off = 0;
    unsigned reg = fp ? (unsigned)l->a->reg[load ? id : v->b]
                      : load ? dst : s390x_operand(l, v->b, l->t1);
    if (matched) {
      off = am.disp;
      if (!am.is_frame) {
        base = s390x_operand(l, am.base_id, l->t0);
        if (am.idx_id != UINT_MAX) {
          /* For stores where reg already occupies l->t1, use l->tmp for idx
           * (safe because am.disp is disp20_ok and base != 0). */
          unsigned idx_scratch = (!load && reg == l->t1) ? l->tmp : l->t1;
          idx = s390x_operand(l, am.idx_id, idx_scratch);
          if (idx == 0) { s390x_mov(s, idx_scratch, idx); idx = idx_scratch; }
        }
      }
    } else {
      base = s390x_operand(l, v->a, l->t0);
      if (s390x_is_i32(l->f->v[v->a].type)) {
        s390x_extend_for_64(s, l->t0, base, l->f->v[v->a].type);
        base = l->t0;
      }
    }
    if (load && !fp && mw == 4u && s390x_is_i32(v->type))
      s390x_mem32_load(s, reg, base, idx, off, l->tmp);
    else
      s390x_mem_reg(s, load, reg, base, idx, off, mw, fp, v->aux & 16, l->tmp);
    if (!load || fp) return 1;
    break;
  }
  case AIR_PREFETCH: {
    /* Hardware PREFETCH DATA (PFD, 0xE336): m1=1 read (fetch), m1=2 write (store). */
    unsigned m1 = (v->aux & 4u) ? 2u : 1u;
    S390xAddrMode am;
    int matched = (l->f->v[v->a].op == AIR_FRAME_ADDR ||
                   l->a->spill[v->a] == S390X_ADDR_FOLDED) &&
                  s390x_match_addr_mode(l->f, l->a, l->blk_start, v->a,
                                        (int64_t)l->frame, 1, &am);
    unsigned base = l->sp, idx = 0;
    int64_t off = 0;
    if (matched) {
      off = am.disp;
      if (!am.is_frame) {
        base = s390x_operand(l, am.base_id, l->t0);
        if (am.idx_id != UINT_MAX) {
          idx = s390x_operand(l, am.idx_id, l->t1);
          if (idx == 0) { s390x_mov(s, l->t1, idx); idx = l->t1; }
        }
      }
    } else {
      base = s390x_operand(l, v->a, l->t0);
    }
    if (base == 0 || !s390x_disp20_ok(off)) {
      s390x_imm(s, l->tmp, (uint64_t)off);
      if (base) s390x_rre(s, 0xb908u, l->tmp, base);
      base = l->tmp;
      off = 0;
    }
    s390x_pfd(s, m1, idx, base, (int32_t)off);
    return !s->failed;
  }
  case AIR_ARG:
    if (l->a->spill[id] == S390X_ARG_FOLDED) return 1;
    if (v->imm < 32 && (l->arg_live_mask & (1u << v->imm))) {
      if (l->arg_live_fp[v->imm])
        s390x_bitcast_f2i(s, dst, l->arg_live_reg[v->imm], v->type == AIR_F32);
      else if (s390x_is_i32(v->type))
        s390x_mov32(s, dst, l->arg_live_reg[v->imm]);
      else
        s390x_mov(s, dst, l->arg_live_reg[v->imm]);
      break;
    }
    return 0;
  case AIR_COPY: case AIR_BITCAST_F2I:
    s390x_read(l, v->a, dst);
    if (v->type == AIR_F32) s390x_ext(s, dst, dst, 4, 0);
    else if (v->op == AIR_COPY && !s390x_is_i32(v->type) && s390x_is_i32(l->f->v[v->a].type))
      s390x_extend_for_64(s, dst, dst, l->f->v[v->a].type);
    break;
  case AIR_BNOT: {
    uint32_t tf = l->f->target_features;
    if (tf & AIR_FEATURE_S390_MI3) {
      unsigned src = s390x_operand(l, v->a, l->t0);
      if (s390x_is_i32(v->type)) s390x_nork(s, dst, src, src);
      else s390x_nogrk(s, dst, src, src);
      break;
    }
    return 0;
  }
  case AIR_ADD: case AIR_SUB: case AIR_MUL: case AIR_UMULHI: case AIR_AND: case AIR_OR:
  case AIR_XOR: case AIR_SHL: case AIR_SHR: case AIR_SAR: {
    const AirValue *lhs = &l->f->v[v->a], *rhs = &l->f->v[v->b];
    uint32_t tf = l->f->target_features;
    /* z15+ MI3: fuse a & ~b -> NCGRK / NCRK and a | ~b -> OCGRK / OCRK. */
    if ((tf & AIR_FEATURE_S390_MI3) && (v->op == AIR_AND || v->op == AIR_OR) &&
        v->a != v->b) {
      int r_bnot = (rhs->op == AIR_BNOT && rhs->type == v->type &&
                    s390x_val_live_at(l, rhs->a, id));
      int l_bnot = (!r_bnot && lhs->op == AIR_BNOT && lhs->type == v->type &&
                    s390x_val_live_at(l, lhs->a, id));
      if (r_bnot || l_bnot) {
        unsigned keep_id = r_bnot ? v->a : v->b;
        unsigned inv_id  = r_bnot ? rhs->a : lhs->a;
        unsigned rk = s390x_operand(l, keep_id, l->t0);
        unsigned ri = s390x_operand(l, inv_id, l->t1);
        if (s390x_is_i32(v->type)) {
          if (v->op == AIR_AND) s390x_ncrk(s, dst, rk, ri);
          else                  s390x_ocrk(s, dst, rk, ri);
        } else {
          if (v->op == AIR_AND) s390x_ncgrk(s, dst, rk, ri);
          else                  s390x_ocgrk(s, dst, rk, ri);
        }
        break;
      }
    }
    /* z17 (arch15) MI4: fuse base + (sext32(idx) << {1..4}) -> LXAH/LXAF/LXAG/LXAQ.
     * LXA* ignores bits 0..31 of X2 and sign-extends bits 32..63 itself, so we
     * read sext->a directly (still live even when shl reuses sext's register). */
    if ((tf & AIR_FEATURE_S390_MI4) && v->op == AIR_ADD && !s390x_is_i32(v->type) &&
        v->a != v->b) {
      int r_shl = (rhs->op == AIR_SHL && l->f->v[rhs->b].op == AIR_IMM &&
                   l->f->v[rhs->b].imm >= 1u && l->f->v[rhs->b].imm <= 4u &&
                   l->f->v[rhs->a].op == AIR_SEXT && l->f->v[rhs->a].aux == 4 &&
                   s390x_val_live_at(l, l->f->v[rhs->a].a, id));
      int l_shl = (!r_shl && lhs->op == AIR_SHL && l->f->v[lhs->b].op == AIR_IMM &&
                   l->f->v[lhs->b].imm >= 1u && l->f->v[lhs->b].imm <= 4u &&
                   l->f->v[lhs->a].op == AIR_SEXT && l->f->v[lhs->a].aux == 4 &&
                   s390x_val_live_at(l, l->f->v[lhs->a].a, id));
      if (r_shl || l_shl) {
        const AirValue *shv = r_shl ? rhs : lhs;
        unsigned base_id = r_shl ? v->a : v->b;
        unsigned idx_id = l->f->v[shv->a].a;
        unsigned scale = (unsigned)l->f->v[shv->b].imm;
        unsigned rb = s390x_operand(l, base_id, l->t0);
        unsigned rx = s390x_operand(l, idx_id, l->t1);
        if (rb == 0) { s390x_mov(s, l->t0, rb); rb = l->t0; }
        if (rx == 0) { s390x_mov(s, l->t1, rx); rx = l->t1; }
        s390x_lxa(s, scale, dst, rx, rb, 0);
        break;
      }
    }
    if (s390x_is_i32(v->type) && v->op != AIR_UMULHI) {
      unsigned va = v->a, vb = v->b;
      if ((v->op == AIR_ADD || v->op == AIR_AND || v->op == AIR_OR || v->op == AIR_XOR ||
           v->op == AIR_MUL) &&
          lhs->op == AIR_IMM && rhs->op != AIR_IMM) {
        const AirValue *t = lhs; lhs = rhs; rhs = t;
        va = v->b; vb = v->a;
      }
      if (rhs->op == AIR_IMM &&
          s390x_bin32_imm_tf(s, v->op, dst, s390x_operand(l, va, l->t0), rhs->imm, tf))
        break;
      s390x_bin32_tf(s, v->op, dst, s390x_operand(l, va, l->t0),
                     s390x_operand(l, vb, l->t1), l->tmp, tf);
      break;
    }
    if ((v->op == AIR_ADD || v->op == AIR_AND || v->op == AIR_OR || v->op == AIR_XOR ||
         v->op == AIR_MUL) &&
        lhs->op == AIR_IMM && rhs->op != AIR_IMM) {
      const AirValue *t = lhs; lhs = rhs; rhs = t;
      unsigned va = v->b, vb = v->a;
      if (rhs->op == AIR_IMM &&
          s390x_bin_imm_tf(s, v->op, dst, s390x_operand(l, va, l->t0), rhs->imm, tf))
        break;
      s390x_bin_tf(s, v->op, dst, s390x_operand(l, va, l->t0), s390x_operand(l, vb, l->t1),
                   l->tmp, tf);
      break;
    }
    if (rhs->op == AIR_IMM &&
        s390x_bin_imm_tf(s, v->op, dst, s390x_operand(l, v->a, l->t0), rhs->imm, tf))
      break;
    s390x_bin_tf(s, v->op, dst, s390x_operand(l, v->a, l->t0), s390x_operand(l, v->b, l->t1),
                 l->tmp, tf);
    break;
  }
  case AIR_ICMP: {
    AirCc cc;
    s390x_emit_cmp(l, v, &cc);
    if (s390x_is_i32(v->type))
      s390x_setcc32_tf(s, dst, s390x_cc_mask(cc, 0), l->f->target_features);
    else
      s390x_setcc_tf(s, dst, s390x_cc_mask(cc, 0), l->f->target_features);
    break;
  }
  case AIR_ZERO: {
    unsigned src = s390x_operand(l, v->a, l->t0);
    if (s390x_is_i32(l->f->v[v->a].type))
      s390x_rr(s, 0x12u, src, src); /* ltr (2B) */
    else
      s390x_rre(s, 0xb902u, src, src); /* ltgr */
    if (s390x_is_i32(v->type))
      s390x_setcc32_tf(s, dst, 8u, l->f->target_features);
    else
      s390x_setcc_tf(s, dst, 8u, l->f->target_features); /* CC == 0 -> 1 */
    break;
  }
  case AIR_SELECT: {
    if (l->a->spill[v->a] != AIR_CMP_SELECT_FUSED) return 0;
    const AirValue *cv = &l->f->v[v->a];
    AirCc cc;
    if ((l->f->target_features & AIR_FEATURE_S390_MI3) && l->size < 500000u) {
      /* z15+ MI3: single-instruction 3-operand branchless SELGR / SELR. */
      unsigned rt = s390x_operand(l, v->b, l->tmp);
      if (rt == l->t0 || rt == l->t1) { s390x_mov(s, l->tmp, rt); rt = l->tmp; }
      s390x_emit_cmp(l, cv, &cc);
      unsigned rf = s390x_operand(l, v->c, l->t1);
      if (s390x_is_i32(v->type))
        s390x_selr(s, dst, rt, rf, s390x_cc_mask(cc, 0));
      else
        s390x_selgr(s, dst, rt, rf, s390x_cc_mask(cc, 0));
      break;
    }
    if ((l->f->target_features & AIR_FEATURE_S390_Z196) && l->size < 500000u) {
      /* z196+ branchless select: save true arm in r1 (l->tmp), compare, load
       * false arm into dst (LGR/LR/LG/LGHI/LHI/LGFI/LLILF/IIHF/IILF preserve CC),
       * then conditionally move true arm with LOCGR or 32-bit LOCR. */
      s390x_read(l, v->b, l->tmp);
      s390x_emit_cmp(l, cv, &cc);
      s390x_read(l, v->c, dst);
      if (s390x_is_i32(v->type))
        s390x_locr(s, dst, l->tmp, s390x_cc_mask(cc, 0));
      else
        s390x_locgr(s, dst, l->tmp, s390x_cc_mask(cc, 0));
      break;
    }
    s390x_emit_cmp(l, cv, &cc);
    unsigned true_br = s->len;
    s390x_brc(s, s390x_cc_mask(cc, 0), 0);
    s390x_read(l, v->c, dst);
    unsigned done_br = s->len;
    s390x_brc(s, 15u, 0);
    int16_t true_half = (int16_t)(((int64_t)s->len - (int64_t)true_br) >> 1);
    s->bytes[true_br + 2] = (uint8_t)((uint16_t)true_half >> 8);
    s->bytes[true_br + 3] = (uint8_t)true_half;
    s390x_read(l, v->b, dst);
    int16_t done_half = (int16_t)(((int64_t)s->len - (int64_t)done_br) >> 1);
    s->bytes[done_br + 2] = (uint8_t)((uint16_t)done_half >> 8);
    s->bytes[done_br + 3] = (uint8_t)done_half;
    break;
  }
  default:
    return 0;
  }
  s390x_result(l, id, dst);
  return 1;
}

static int s390x_value(S390xLayout *l, unsigned id, const char **reason) {
  const AirValue *v = &l->f->v[id];
  AirS390xCode *s = l->s;
  unsigned x = l->t0, y = l->t1;
  int n = air_mode_arity(v->op, v->aux);
  if (v->op == AIR_NOP || v->op == AIR_IMM ||
      s390x_float_value(l, id) || s390x_direct_value(l, id))
    return 1;
  int fp_inputs = v->op == AIR_FCMP || v->op == AIR_F2I || v->op == AIR_F2U;
  if (!fp_inputs && n >= 1) s390x_read(l, v->a, x);
  if (!fp_inputs && n >= 2) s390x_read(l, v->b, y);
  switch (v->op) {
  case AIR_ARG: {
    unsigned slot = (unsigned)v->imm;
    if (l->arg_live_mask) slot = (unsigned)l->arg_home_slot[slot];
    unsigned off = l->args + slot * 8;
    if (v->type == AIR_F32) {
      /* Short floats occupy the high FPR word, but are right-justified
       * in incoming stack argument slots. Both homes preserve ABI bits. */
      unsigned lane = 4;
      for (unsigned j = 0; j < 4; j++)
        if (l->homed_fpr_args[j] == v->imm + 1) { lane = 0; break; }
      s390x_mem(s, 1, x, l->sp, (int64_t)off + lane, 4, 0, 0, l->tmp);
    } else {
      s390x_stack(l, 1, x, off, 0);
    }
    break;
  }
  case AIR_VGET:
    s390x_stack(l, 1, x, l->vars + (unsigned)v->imm * 8, 0);
    break;
  case AIR_VSET:
    if (!s390x_is_i32(l->f->vars[v->imm].type) && s390x_is_i32(l->f->v[v->a].type))
      s390x_extend_for_64(s, x, x, l->f->v[v->a].type);
    s390x_stack(l, 0, x, l->vars + (unsigned)v->imm * 8, 0);
    return 1;
  case AIR_PIN_GET:
    s390x_mov(s, x, (unsigned)v->aux);
    break;
  case AIR_PIN_SET:
    s390x_mov(s, (unsigned)v->aux, x);
    return 1;
  case AIR_PIN_ADDR:
    s390x_stack(l, 0, (unsigned)l->f->pin_regs[v->aux], l->pin_addrs + (unsigned)v->aux * 8, 0);
    s390x_addr(s, x, l->sp, (int64_t)(l->pin_addrs + (unsigned)v->aux * 8), l->tmp);
    break;
  case AIR_DATA_ADDR: case AIR_SHORT_ADDR:
    if (!s390x_blob(l, x, v->aux, (int64_t)v->imm)) return 0;
    if (v->op == AIR_SHORT_ADDR) s390x_mem(s, 1, x, x, 0, 8, 0, 0, l->tmp);
    break;
  case AIR_LADDR:
    s390x_larl(s, x, 0);
    break;
  case AIR_NEG:
    if (s390x_is_i32(v->type)) s390x_rr(s, 0x13u, x, x); /* lcr (2B) */
    else s390x_rre(s, 0xb903u, x, x); /* lcgr */
    break;
  case AIR_BNOT:
    if (s390x_is_i32(v->type)) {
      s390x_ril(s, 0xc0u, x, 0x7u, 0xffffffffu); /* xilf */
    } else {
      s390x_imm(s, y, UINT64_MAX);
      s390x_rre(s, 0xb982u, x, y); /* xgr */
    }
    break;
  case AIR_SEXT: case AIR_ZEXT:
    s390x_ext(s, x, x, (unsigned)v->aux, v->op == AIR_SEXT);
    break;
  case AIR_SDIV: case AIR_UDIV: case AIR_SMOD: case AIR_UMOD:
    if (s390x_is_i32(v->type)) {
      int sgn_div = v->op == AIR_SDIV || v->op == AIR_SMOD;
      s390x_ext(s, x, x, 4, sgn_div);
      s390x_ext(s, y, y, 4, sgn_div);
    }
    s390x_rre(s, 0xb902u, y, y); /* ltgr y, y */
    s390x_brc(s, 6u, 3);         /* != 0 -> skip 2B trap (4 + 2 = 6 bytes = 3 halfwords) */
    s390x_trap(s);
    s390x_bin(s, v->op, x, x, y, l->tmp);
    break;
  case AIR_SELECT: {
    s390x_read(l, v->c, l->tmp);
    if (s390x_is_i32(l->f->v[v->a].type)) s390x_rr(s, 0x12u, x, x); /* ltr */
    else s390x_rre(s, 0xb902u, x, x); /* ltgr x, x */
    if (l->f->target_features & AIR_FEATURE_S390_MI3) {
      if (s390x_is_i32(v->type)) s390x_selr(s, x, y, l->tmp, 6u);
      else s390x_selgr(s, x, y, l->tmp, 6u); /* CC != 0 ? y : tmp */
      break;
    }
    if (l->f->target_features & AIR_FEATURE_S390_Z196) {
      if (s390x_is_i32(v->type)) s390x_locr(s, l->tmp, y, 6u);
      else s390x_locgr(s, l->tmp, y, 6u); /* CC != 0 -> tmp = y (branchless) */
    } else {
      s390x_brc(s, 8u, 4);           /* == 0 -> skip lgr tmp, y (4 + 4 = 8B) */
      s390x_mov(s, l->tmp, y);
    }
    s390x_mov(s, x, l->tmp);
    break;
  }
  case AIR_FCMP: {
    int single = l->f->v[v->a].type == AIR_F32;
    unsigned fa = s390x_float_operand(l, v->a, l->ftmp0);
    unsigned fb = s390x_float_operand(l, v->b, l->ftmp1);
    s390x_rre(s, single ? 0xb309u : 0xb319u, fa, fb); /* cebr / cdbr */
    s390x_setcc_tf(s, x, s390x_cc_mask((AirCc)v->aux, 1), l->f->target_features);
    break;
  }
  case AIR_F2I: {
    int single = l->f->v[v->a].type == AIR_F32;
    unsigned fa = s390x_float_operand(l, v->a, l->ftmp0);
    s390x_rre(s, single ? 0xb309u : 0xb319u, fa, fa); /* cebr / cdbr */
    s390x_ri(s, 0xa7u, x, 0x9u, 0);                  /* lghi x, 0 (NaN result) */
    s390x_brc(s, 1u, 4);                             /* CC=3 (unordered) -> skip cgdbr */
    s390x_rrf_m(s, single ? 0xb3a8u : 0xb3a9u, x, fa, 5); /* cgebr/cgdbr x, 5, fa */
    break;
  }
  case AIR_F2U: {
    int single = l->f->v[v->a].type == AIR_F32;
    unsigned fa = s390x_float_operand(l, v->a, l->ftmp0);
    unsigned fzero = l->ftmp1;
    s390x_rre(s, single ? 0xb374u : 0xb375u, fzero, 0); /* lzer / lzdr */
    s390x_ri(s, 0xa7u, x, 0x9u, 0);                     /* lghi x, 0 */
    s390x_rre(s, single ? 0xb309u : 0xb319u, fa, fzero);
    s390x_brc(s, 13u, 0); /* <= 0 or NaN (CC=0,1,3 -> mask 8|4|1 = 13) -> patch below */
    unsigned le_br = s->len - 4;
    /* Load 2^63 into fzero (binary32 or binary64 encoding). */
    s390x_imm(s, l->tmp, single ? 0x5f000000ULL : 0x43e0000000000000ULL);
    s390x_bitcast_i2f(s, fzero, l->tmp, single, l->tmp);
    s390x_rre(s, single ? 0xb309u : 0xb319u, fa, fzero);
    unsigned lt_br = s->len;
    s390x_brc(s, 4u, 0); /* < 2^63 -> direct cgdbr */
    unsigned adj = l->ftmp0;
    if (fa != adj) s390x_fmov(s, adj, fa);
    s390x_rre(s, single ? 0xb30bu : 0xb31bu, adj, fzero); /* sebr/sdbr adj, 2^63 */
    s390x_rrf_m(s, single ? 0xb3a8u : 0xb3a9u, x, adj, 5);
    s390x_ril(s, 0xc0u, x, 0xcu, 0x80000000u); /* oihf x, 0x80000000 */
    unsigned done_br = s->len;
    s390x_brc(s, 15u, 0);
    int16_t lt_half = (int16_t)(((int64_t)s->len - (int64_t)lt_br) >> 1);
    s->bytes[lt_br + 2] = (uint8_t)((uint16_t)lt_half >> 8);
    s->bytes[lt_br + 3] = (uint8_t)lt_half;
    s390x_rrf_m(s, single ? 0xb3a8u : 0xb3a9u, x, fa, 5);
    int16_t done_half = (int16_t)(((int64_t)s->len - (int64_t)done_br) >> 1);
    s->bytes[done_br + 2] = (uint8_t)((uint16_t)done_half >> 8);
    s->bytes[done_br + 3] = (uint8_t)done_half;
    int16_t le_half = (int16_t)(((int64_t)s->len - (int64_t)le_br) >> 1);
    s->bytes[le_br + 2] = (uint8_t)((uint16_t)le_half >> 8);
    s->bytes[le_br + 3] = (uint8_t)le_half;
    break;
  }
  case AIR_SEG_LOAD: {
    if (v->imm == 0) {
      /* Direct user Access Register Fs (a2:a3) / Gs (a4:a5): zero memory loads. */
      unsigned ar = v->aux ? 4u : 2u;
      s390x_rre(s, 0xb24fu, x, ar);            /* ear x, %a2 / %a4 */
      s390x_rsy(s, 0xebu, 0x0du, x, x, 0, 32); /* sllg x, x, 32 */
      s390x_rre(s, 0xb24fu, x, ar + 1u);       /* ear x, %a3 / %a5 */
    } else {
      /* Standard Linux s390x ELF thread pointer in access regs a0:a1 + offset. */
      s390x_rre(s, 0xb24fu, x, 0);            /* ear x, %a0 */
      s390x_rsy(s, 0xebu, 0x0du, x, x, 0, 32); /* sllg x, x, 32 */
      s390x_rre(s, 0xb24fu, x, 1);            /* ear x, %a1 */
      s390x_mem(s, 1, x, x, (int64_t)v->imm, 8, 0, 0, l->tmp);
    }
    break;
  }
  case AIR_ATOMIC_RMW: {
    AirRmw rmw = air_rmw_decode(v->aux);
    AirOp op = air_rmw_binary_op(rmw.op);
    if (op == AIR_NOP) return 0;
    s390x_rmw(l, op, rmw.bytes);
    if (rmw.bytes < 8) s390x_ext(s, x, x, rmw.bytes, rmw.signed_old);
    break;
  }
  case AIR_ATOMIC_CAS:
    s390x_read(l, v->c, 2);
    s390x_cas(l, (unsigned)v->aux);
    break;
  case AIR_BITOP:
    s390x_bitop(l, ((unsigned)v->aux >> 1) & 3u, v->aux & 1);
    break;
  case AIR_V128_BIN_MEM: {
    s390x_read(l, v->c, 2);
    if (l->f->target_features & AIR_FEATURE_S390_VX) {
      static const uint8_t vx_ops[] = {0x68u, 0x6au, 0x6du}; /* vn, vo, vx */
      s390x_vrx(s, 0x06u, 16u, y, 0, 0);              /* vl  v16, 0(y) */
      s390x_vrx(s, 0x06u, 17u, 2u, 0, 0);             /* vl  v17, 0(r2) */
      s390x_vrr_c(s, vx_ops[v->aux], 16u, 16u, 17u, 0);
      s390x_vrx(s, 0x0eu, 16u, x, 0, 0);              /* vst v16, 0(x) */
      return 1;
    }
    static const AirOp ops[] = {AIR_AND, AIR_OR, AIR_XOR};
    /* Snapshot both 16-byte inputs to [sp + l->saved .. +16) before writing dst. */
    for (unsigned j = 0; j < 2; j++) {
      s390x_mem(s, 1, 3, y, (int64_t)(j * 8), 8, 0, 0, l->tmp);
      s390x_mem(s, 1, 4, 2, (int64_t)(j * 8), 8, 0, 0, l->tmp);
      s390x_bin(s, ops[v->aux], 3, 3, 4, l->tmp);
      s390x_stack(l, 0, 3, l->saved + j * 8, 0);
    }
    for (unsigned j = 0; j < 2; j++) {
      s390x_stack(l, 1, 3, l->saved + j * 8, 0);
      s390x_mem(s, 0, 3, x, (int64_t)(j * 8), 8, 0, 0, l->tmp);
    }
    break;
  }
  case AIR_V128_FMA_ACCUM_MEM: {
    uint32_t tf = l->f->target_features;
    if (!(tf & AIR_FEATURE_S390_VX) || (v->imm & ~UINT64_C(1))) return 0;
    if (v->aux == 4 && !(tf & AIR_FEATURE_S390_VXE)) return 0;
    if (v->aux != 4 && v->aux != 8) return 0;
    unsigned es = v->aux == 8 ? 3u : 2u;
    s390x_read(l, v->c, 2);
    s390x_vrx(s, 0x06u, 16u, x, 0, 0);  /* vl v16, 0(x) */
    s390x_vrx(s, 0x06u, 17u, y, 0, 0);  /* vl v17, 0(y) */
    s390x_vrx(s, 0x06u, 18u, 2u, 0, 0); /* vl v18, 0(r2) */
    if (v->imm & 1u) {
      s390x_vrr_c(s, 0xe7u, 17u, 17u, 18u, es); /* vfm v17, v17, v18 */
      s390x_vrr_c(s, 0xe3u, 16u, 16u, 17u, es); /* vfa v16, v16, v17 */
    } else {
      s390x_vrr_e(s, 0x8fu, 16u, 17u, 18u, 16u, es); /* vfma v16, v17, v18, v16 */
    }
    s390x_vrx(s, 0x0eu, 16u, x, 0, 0);  /* vst v16, 0(x) */
    return 1;
  }
  case AIR_V128_LANE_MEM: {
    if (air_lane_mem_le((unsigned)v->aux)) return 0;
    uint32_t tf = l->f->target_features;
    if (!(tf & AIR_FEATURE_S390_VX)) return 0;
    unsigned lane = air_lane_mem_kind((unsigned)v->aux);
    int acc = ((unsigned)v->aux & AIR_LANE_ACCUMULATE) != 0;
    unsigned width = (unsigned)v->imm;
    if (width != 1u && width != 2u && width != 4u && width != 8u) return 0;
    unsigned es = (unsigned)__builtin_ctz(width);
    if (lane == AIR_LANE_SPLAT) {
      if (acc) return 0;
      s390x_vrx(s, 0x05u, 16u, y, 0, es); /* vlrep v16, 0(y), es */
      s390x_vrx(s, 0x0eu, 16u, x, 0, 0);  /* vst   v16, 0(x) */
      return 1;
    }
    s390x_read(l, v->c, 2);
    if (lane == AIR_LANE_SHL || lane == AIR_LANE_SHR || lane == AIR_LANE_SAR) {
      if (acc) return 0;
      uint8_t sop = lane == AIR_LANE_SHL ? 0x30u : lane == AIR_LANE_SHR ? 0x38u : 0x3au;
      s390x_vrx(s, 0x06u, 16u, y, 0, 0);       /* vl  v16, 0(y) */
      s390x_mem(s, 1, 3, 2, 0, 8, 0, 0, l->tmp); /* lg r3, 0(r2) */
      s390x_vrs_a(s, sop, 16u, 16u, 3u, 0, es); /* vesl/vesrl/vesra v16, v16, 0(r3), es */
      s390x_vrx(s, 0x0eu, 16u, x, 0, 0);       /* vst v16, 0(x) */
      return 1;
    }
    unsigned lhs_r = acc ? x : y;
    unsigned rhs_r = acc ? y : 2u;
    s390x_vrx(s, 0x06u, 16u, lhs_r, 0, 0); /* vl v16, 0(lhs) */
    s390x_vrx(s, 0x06u, 17u, rhs_r, 0, 0); /* vl v17, 0(rhs) */
    switch (lane) {
    case AIR_LANE_AND:   s390x_vrr_c(s, 0x68u, 16u, 16u, 17u, 0); break;
    case AIR_LANE_ANDN:  s390x_vrr_c(s, 0x69u, 16u, 17u, 16u, 0); break; /* vnc: ~v16 & v17 */
    case AIR_LANE_OR:    s390x_vrr_c(s, 0x6au, 16u, 16u, 17u, 0); break;
    case AIR_LANE_XOR:   s390x_vrr_c(s, 0x6du, 16u, 16u, 17u, 0); break;
    case AIR_LANE_ADD:   s390x_vrr_c(s, 0xf3u, 16u, 16u, 17u, es); break;
    case AIR_LANE_SUB:   s390x_vrr_c(s, 0xf7u, 16u, 16u, 17u, es); break;
    case AIR_LANE_MUL:
      if (es > 2u && !(es == 3u && (tf & AIR_FEATURE_S390_VEF3))) return 0;
      s390x_vrr_c(s, 0xa2u, 16u, 16u, 17u, es); /* vml (es=3 VMLG on z17 VEF3) */
      break;
    case AIR_LANE_MIN_S: s390x_vrr_c(s, 0xfeu, 16u, 16u, 17u, es); break;
    case AIR_LANE_MAX_S: s390x_vrr_c(s, 0xffu, 16u, 16u, 17u, es); break;
    case AIR_LANE_MIN_U: s390x_vrr_c(s, 0xfcu, 16u, 16u, 17u, es); break;
    case AIR_LANE_MAX_U: s390x_vrr_c(s, 0xfdu, 16u, 16u, 17u, es); break;
    case AIR_LANE_FADD: case AIR_LANE_FSUB: case AIR_LANE_FMUL: case AIR_LANE_FDIV: {
      if (width == 4u && !(tf & AIR_FEATURE_S390_VXE)) return 0;
      if (width != 4u && width != 8u) return 0;
      uint8_t fop = lane == AIR_LANE_FADD ? 0xe3u : lane == AIR_LANE_FSUB ? 0xe2u :
                    lane == AIR_LANE_FMUL ? 0xe7u : 0xe5u;
      s390x_vrr_c(s, fop, 16u, 16u, 17u, es);
      break;
    }
    case AIR_LANE_FMIN: case AIR_LANE_FMAX: {
      if (!(tf & AIR_FEATURE_S390_VXE) || (width != 4u && width != 8u)) return 0;
      s390x_vrr_c(s, lane == AIR_LANE_FMIN ? 0xeeu : 0xefu, 16u, 16u, 17u, es); /* vfmin / vfmax */
      break;
    }
    case AIR_LANE_FSQRT: {
      if (acc || (width != 4u && width != 8u)) return 0;
      if (width == 4u && !(tf & AIR_FEATURE_S390_VXE)) return 0;
      s390x_vrr_a(s, 0xceu, 16u, 16u, es); /* vfsq */
      break;
    }
    case AIR_LANE_CMPEQ:
      s390x_vrr_c(s, 0xf8u, 16u, 16u, 17u, es); /* vceq */
      break;
    case AIR_LANE_CMPSGT:
      s390x_vrr_c(s, 0xfbu, 16u, 16u, 17u, es); /* vch */
      break;
    case AIR_LANE_CMPSGE:
      s390x_vrr_c(s, 0xfbu, 18u, 16u, 17u, es); /* vch v18, v16, v17 */
      s390x_vrr_c(s, 0xf8u, 16u, 16u, 17u, es); /* vceq v16, v16, v17 */
      s390x_vrr_c(s, 0x6au, 16u, 16u, 18u, 0);  /* vo v16, v16, v18 */
      break;
    default: return 0;
    }
    s390x_vrx(s, 0x0eu, 16u, x, 0, 0); /* vst v16, 0(x) */
    return 1;
  }
  case AIR_MEMORY:
    switch (air_memory_kind(v->op, v->aux)) {
    case AIR_MEM_COPY_SNAPSHOT: return s390x_copy_small(l, (unsigned)v->imm);
    case AIR_MEM_COPY_FORWARD: {
      /* Native IBM Z forward copy (MVC propagates byte 0 on 1-byte overlap). */
      unsigned sz = (unsigned)v->imm;
      if (!sz || sz > 256u) return 0;
      s390x_mvc(s, sz, x, 0u, y, 0u);
      return !s->failed;
    }
    case AIR_MEM_FILL_BYTE: {
    unsigned sz = (unsigned)v->imm;
    uint8_t byte = (uint8_t)((unsigned)v->aux & 0xffu);
    if (!sz || sz > 256u) return 0;
    if (byte == 0u) {
      /* Native IBM Z zero-clear: XC 0(sz, dst), 0(dst). */
      s390x_xc(s, sz, x, 0u, x, 0u);
    } else {
      /* Native IBM Z constant fill: MVI 0(dst), byte + 1-byte overlapping MVC. */
      s390x_mvi(s, x, 0u, byte);
      if (sz > 1u) s390x_mvc(s, sz - 1u, x, 1u, x, 0u);
    }
    return !s->failed;
  }
    case AIR_MEM_COMPARE_DIFFERENT: {
    unsigned sz = (unsigned)v->imm;
    if (!sz || sz > 256u) return 0;
    /* Native IBM Z byte comparison: CLC 0(sz, lhs), 0(rhs).
     * CC 0 = equal; CC 1/2 (mask 6) = unequal -> returns 0 if equal, 1 if diff. */
    s390x_clc(s, sz, x, 0u, y, 0u);
    s390x_setcc_tf(s, x, 6u, l->f->target_features);
    break;
  }
    case AIR_MEM_COMPARE_LEX: {
      /* Native IBM Z lexicographic byte comparison via CLC:
       * CC 0 -> 0, CC 1 (lhs < rhs) -> -1, CC 2 (lhs > rhs) -> +1. */
      unsigned sz = (unsigned)v->imm;
      if (!sz || sz > 256u) return 0;
      s390x_clc(s, sz, x, 0u, y, 0u);
      s390x_ri(s, 0xa7u, x, 0x9u, 0);   /* lghi x, 0 */
      s390x_brc(s, 8u, 8);              /* je done (+16B: 4+4+4+4) */
      s390x_ri(s, 0xa7u, x, 0x9u, -1);  /* lghi x, -1 */
      s390x_brc(s, 4u, 4);              /* jl done (+8B) */
      s390x_ri(s, 0xa7u, x, 0x9u, 1);   /* lghi x, 1 */
      break;
    }
    default: return 0;
    }
    break;
  case AIR_MEMLOGIC: {
    /* Native IBM Z storage-to-storage NC (AND) / OC (OR) / XC (XOR). */
    unsigned sz = (unsigned)v->imm;
    if (!sz || sz > 256u) return 0;
    if (v->mode == AIR_MEMLOGIC_AND) s390x_nc(s, sz, x, 0u, y, 0u);
    else if (v->mode == AIR_MEMLOGIC_OR) s390x_oc(s, sz, x, 0u, y, 0u);
    else s390x_xc(s, sz, x, 0u, y, 0u);
    return !s->failed;
  }
  case AIR_FENCE:
    if ((v->mode & 0xfu) != AIR_ORD_SIGNAL) s390x_bcr14(s);
    return !s->failed;
  case AIR_STRLEN: {
    /* Hardware strlen:
     * - z13+ VX: page-safe 16B SIMD loop (VLBB+LCBB+VFEEZBS+VLGVB).
     * - z10 baseline: native SRST (0xB25E) hardware string search. */
    unsigned cur = 3u, src = 2u;
    s390x_mov(s, src, x);
    s390x_mov(s, cur, src);
    if (l->f->target_features & AIR_FEATURE_S390_VX) {
      unsigned loop_at = s->len;
      s390x_vrx(s, 0x07u, 16u, cur, 0u, 6u);      /* vlbb v16, 0(cur), 6 (4KB boundary) */
      s390x_lcbb(s, 1u, cur, 0u, 6u);             /* lcbb r1, 0(cur), 6 (1..16 valid bytes) */
      s390x_vrr_b(s, 0x81u, 16u, 16u, 16u, 0u, 2u); /* vfenezb v16, v16, v16 */
      s390x_vlgv(s, x, 16u, 0u, 7u, 0u);          /* vlgvb x, v16, 7 */
      s390x_rre(s, 0xb921u, x, 1u);               /* clgr x, r1 */
      unsigned br_found = s->len;
      s390x_ri(s, 0xa7u, 4u, 0x4u, 0);            /* brc 4 (jl), found */
      s390x_rre(s, 0xb908u, cur, 1u);             /* agr cur, r1 */
      int16_t back = (int16_t)(((int)loop_at - (int)s->len) / 2);
      s390x_ri(s, 0xa7u, 15u, 0x4u, back);        /* brc 15 (j), loop */
      unsigned found_at = s->len;
      int16_t fwd = (int16_t)(((int)found_at - (int)br_found) / 2);
      s->bytes[br_found + 2] = (uint8_t)((fwd >> 8) & 0xffu);
      s->bytes[br_found + 3] = (uint8_t)(fwd & 0xffu);
      s390x_rre(s, 0xb909u, cur, src);            /* sgr cur, src */
      s390x_rre(s, 0xb908u, cur, x);              /* agr cur, x */
      s390x_mov(s, x, cur);
    } else {
      s390x_imm(s, 0u, 0);                        /* r0 = 0 (NUL) */
      s390x_imm(s, x, 0);                         /* x = 0 (unbounded scan end) */
      s390x_rre(s, 0xb25eu, x, cur);              /* srst x, cur */
      s390x_ri(s, 0xa7u, 1u, 0x4u, (int16_t)-2);  /* brc 1 (jo), .-4 */
      s390x_rre(s, 0xb909u, x, src);              /* sgr x, src */
    }
    break;
  }
  case AIR_WORD_BUILTIN: {
    if(!air_word_builtin_is(v,AIR_WORD_OP_POPCNT)){*reason="unsupported s390x Air word builtin mode";return 0;}
    uint32_t tf = l->f->target_features;
    if (tf & (AIR_FEATURE_S390_MI3 | AIR_FEATURE_S390_VXE2)) {
      /* z15+ MI3: single-instruction 64-bit population count (POPCNT M3=8). */
      s390x_popcnt(s, x, x, 8u);
    } else if (tf & AIR_FEATURE_S390_Z196) {
      /* z196+: per-byte POPCNT (M3=0) + 3-step horizontal byte reduction. */
      s390x_popcnt(s, x, x, 0u);
      s390x_rsy(s, 0xebu, 0x0cu, l->tmp, x, 0, 32); /* srlg tmp, x, 32 */
      s390x_rre(s, 0xb908u, x, l->tmp);             /* agr x, tmp */
      s390x_rsy(s, 0xebu, 0x0cu, l->tmp, x, 0, 16); /* srlg tmp, x, 16 */
      s390x_rre(s, 0xb908u, x, l->tmp);             /* agr x, tmp */
      s390x_rsy(s, 0xebu, 0x0cu, l->tmp, x, 0, 8);  /* srlg tmp, x, 8 */
      s390x_rre(s, 0xb908u, x, l->tmp);             /* agr x, tmp */
      s390x_rre(s, 0xb984u, x, x);                  /* llgcr x, x (zero upper 56 bits) */
    } else {
      /* z10 baseline: branchless 64-bit SWAR popcount. */
      s390x_rsy(s, 0xebu, 0x0cu, l->tmp, x, 0, 1);
      s390x_imm(s, l->r0, UINT64_C(0x5555555555555555));
      s390x_rre(s, 0xb980u, l->tmp, l->r0);
      s390x_rre(s, 0xb909u, x, l->tmp);
      s390x_rsy(s, 0xebu, 0x0cu, l->tmp, x, 0, 2);
      s390x_imm(s, l->r0, UINT64_C(0x3333333333333333));
      s390x_rre(s, 0xb980u, x, l->r0);
      s390x_rre(s, 0xb980u, l->tmp, l->r0);
      s390x_rre(s, 0xb908u, x, l->tmp);
      s390x_rsy(s, 0xebu, 0x0cu, l->tmp, x, 0, 4);
      s390x_rre(s, 0xb908u, x, l->tmp);
      s390x_imm(s, l->r0, UINT64_C(0x0f0f0f0f0f0f0f0f));
      s390x_rre(s, 0xb980u, x, l->r0);
      s390x_imm(s, l->r0, UINT64_C(0x0101010101010101));
      s390x_rre(s, 0xb90cu, x, l->r0);             /* msgr x, r0 */
      s390x_rsy(s, 0xebu, 0x0cu, x, x, 0, 56);
    }
    break;
  }
  case AIR_BYTE_XLAT: {
    /* Hardware IBM Z TRANSLATE (TR, 0xDC): 256 bytes/insn in-place 256B LUT. */
    unsigned cur = 2u, len = 3u, lut = 4u, orig = 5u;
    s390x_read(l, v->c, lut);
    s390x_mov(s, orig, x);
    s390x_mov(s, cur, x);
    s390x_mov(s, len, y);
    unsigned loop256 = s->len;
    s390x_cmp_imm(s, len, 256u, AIR_CC_ULT);
    unsigned br_tail = s->len;
    s390x_brc(s, 4u, 0);                          /* jl .Ltail */
    s390x_tr(s, 256u, cur, 0u, lut, 0u);          /* tr 0(256,cur), 0(lut) */
    s390x_ri(s, 0xa7u, cur, 0xbu, 256);           /* aghi cur, 256 */
    s390x_ri(s, 0xa7u, len, 0xbu, -256);          /* aghi len, -256 */
    s390x_brc(s, 15u, (int16_t)(((int)loop256 - (int)s->len) / 2));
    unsigned tail_at = s->len;
    int16_t t_off = (int16_t)(((int)tail_at - (int)br_tail) / 2);
    s->bytes[br_tail + 2] = (uint8_t)((t_off >> 8) & 0xffu);
    s->bytes[br_tail + 3] = (uint8_t)(t_off & 0xffu);
    s390x_rre(s, 0xb902u, len, len);              /* ltgr len, len */
    unsigned br_done = s->len;
    s390x_brc(s, 8u, 0);                          /* je .Ldone */
    s390x_ri(s, 0xa7u, len, 0xbu, -1);            /* aghi len, -1 */
    s390x_exrl(s, len, 5);                        /* exrl len, .+10 (tr below) */
    s390x_brc(s, 15u, 5);                         /* j .+10 (skip tr template) */
    s390x_tr(s, 1u, cur, 0u, lut, 0u);            /* tr 0(1,cur), 0(lut) */
    unsigned done_at = s->len;
    int16_t d_off = (int16_t)(((int)done_at - (int)br_done) / 2);
    s->bytes[br_done + 2] = (uint8_t)((d_off >> 8) & 0xffu);
    s->bytes[br_done + 3] = (uint8_t)(d_off & 0xffu);
    s390x_mov(s, x, orig);
    break;
  }
  case AIR_BYTE_SCAN_LUT: {
    /* Hardware IBM Z page-safe EXRL+TRT (0xDD): 256 bytes/insn 256B LUT scan. */
    unsigned cur = 3u, lut = 4u, chunk = 5u;
    s390x_mov(s, cur, x);
    s390x_mov(s, lut, y);
    unsigned loop = s->len;
    s390x_risbg(s, chunk, cur, 52u, 63u | 0x80u, 0u,
                (l->f->target_features & AIR_FEATURE_S390_LOC2) != 0); /* chunk = cur & 4095 */
    s390x_imm(s, l->r0, 4096);
    s390x_rre(s, 0xb909u, l->r0, chunk);          /* sgr r0, chunk (rem_page) */
    s390x_mov(s, chunk, l->r0);
    s390x_cmp_imm(s, chunk, 256u, AIR_CC_ULE);
    unsigned br_ok = s->len;
    s390x_brc(s, 12u, 0);                         /* jle .Lok */
    s390x_imm(s, chunk, 256);
    unsigned ok_at = s->len;
    int16_t ok_off = (int16_t)(((int)ok_at - (int)br_ok) / 2);
    s->bytes[br_ok + 2] = (uint8_t)((ok_off >> 8) & 0xffu);
    s->bytes[br_ok + 3] = (uint8_t)(ok_off & 0xffu);
    s390x_ri(s, 0xa7u, chunk, 0xbu, -1);          /* chunk = chunk - 1 (r5 != 0!) */
    s390x_imm(s, 1u, 0);                          /* r1 = 0 */
    s390x_imm(s, 2u, 0);                          /* r2 = 0 */
    unsigned ex_at = s->len;
    s390x_exrl(s, chunk, 0);                      /* exrl r5, .Ltrt */
    unsigned br_hit = s->len;
    s390x_brc(s, 6u, 0);                          /* jnz .Ldone (CC=1 or CC=2) */
    s390x_ri(s, 0xa7u, chunk, 0xbu, 1);           /* restore chunk */
    s390x_rre(s, 0xb908u, cur, chunk);            /* agr cur, chunk */
    s390x_brc(s, 15u, (int16_t)(((int)loop - (int)s->len) / 2));
    unsigned trt_at = s->len;
    s390x_trt(s, 1u, cur, 0u, lut, 0u);           /* trt 0(1,cur), 0(lut) */
    unsigned done_at = s->len;
    int32_t ex_ri = (int32_t)(((int)trt_at - (int)ex_at) / 2);
    s->bytes[ex_at + 2] = (uint8_t)((ex_ri >> 24) & 0xffu);
    s->bytes[ex_at + 3] = (uint8_t)((ex_ri >> 16) & 0xffu);
    s->bytes[ex_at + 4] = (uint8_t)((ex_ri >> 8) & 0xffu);
    s->bytes[ex_at + 5] = (uint8_t)(ex_ri & 0xffu);
    int16_t hit_off = (int16_t)(((int)done_at - (int)br_hit) / 2);
    s->bytes[br_hit + 2] = (uint8_t)((hit_off >> 8) & 0xffu);
    s->bytes[br_hit + 3] = (uint8_t)(hit_off & 0xffu);
    s390x_mov(s, x, 1u);                          /* x = r1 (match ptr) */
    break;
  }
  case AIR_GF2P8AFFINE: {
    /* Inline GF(2) 8x8 affine bit-matrix transform on 8 packed bytes. */
    unsigned rx = 2u, rm = 3u, rk = 4u, rj = 5u, rb = 0u, rout = 1u;
    s390x_mov(s, rx, x);
    s390x_mov(s, rm, y);
    s390x_imm(s, rout, 0);
    s390x_imm(s, rk, 8);
    unsigned outer = s->len;
    s390x_imm(s, rb, 0);
    s390x_imm(s, rj, 8);
    unsigned inner = s->len;
    s390x_mov(s, x, rx);
    s390x_rre(s, 0xb980u, x, rm);                 /* ngr x, rm */
    s390x_ri(s, 0xa5u, x, 0x7u, 0xff);            /* nill x, 0xff */
    /* Byte parity via 3 shift-xors: x ^= x>>4; x ^= x>>2; x ^= x>>1; x &= 1 */
    s390x_rsy(s, 0xebu, 0x0cu, y, x, 0, 4); s390x_rre(s, 0xb982u, x, y);
    s390x_rsy(s, 0xebu, 0x0cu, y, x, 0, 2); s390x_rre(s, 0xb982u, x, y);
    s390x_rsy(s, 0xebu, 0x0cu, y, x, 0, 1); s390x_rre(s, 0xb982u, x, y);
    s390x_ri(s, 0xa5u, x, 0x7u, 1);
    s390x_rsy(s, 0xebu, 0x0du, rb, rb, 0, 1);     /* sllg rb, rb, 1 */
    s390x_rre(s, 0xb981u, rb, x);                 /* ogr rb, x */
    s390x_rsy(s, 0xebu, 0x1cu, rm, rm, 0, 56);    /* rllg rm, rm, 56 (ror 8) */
    s390x_brctg(s, rj, (int16_t)(((int)inner - (int)s->len) / 2));
    if (v->imm & 0xffu) {
      s390x_imm(s, x, v->imm & 0xffu);
      s390x_rre(s, 0xb982u, rb, x);               /* xgr rb, imm8 */
    }
    s390x_rsy(s, 0xebu, 0x0cu, rout, rout, 0, 8);
    s390x_rsy(s, 0xebu, 0x0du, rb, rb, 0, 56);
    s390x_rre(s, 0xb981u, rout, rb);
    s390x_rsy(s, 0xebu, 0x0cu, rx, rx, 0, 8);
    s390x_brctg(s, rk, (int16_t)(((int)outer - (int)s->len) / 2));
    s390x_mov(s, x, rout);
    break;
  }
  case AIR_MEMCHR: {
    /* Hardware memchr(ptr=x, byte=y, len=v->c):
     * - z13+ VX: page-safe 16B SIMD loop (VLBB+LCBB+VREPB+VFEEB+VLGVB).
     * - z10 baseline: native SRST (0xB25E) hardware string search. */
    unsigned cur = 2u, end = 3u;
    s390x_read(l, v->c, end);                     /* end = len (read before cur clobber) */
    s390x_mov(s, cur, x);
    if (l->f->target_features & AIR_FEATURE_S390_VX) {
      s390x_rre(s, 0xb902u, end, end);            /* ltgr rem, rem */
      unsigned br_empty = s->len;
      s390x_ri(s, 0xa7u, 8u, 0x4u, 0);            /* brc 8 (je), notfound */
      s390x_vlvg(s, 17u, y, 0u, 0u, 0u);          /* vlvgb v17, y, 0 */
      s390x_vrep(s, 17u, 17u, 0u, 0u);            /* vrepb v17, v17, 0 */
      unsigned loop_at = s->len;
      s390x_vrx(s, 0x07u, 16u, cur, 0u, 6u);      /* vlbb v16, 0(cur), 6 (4KB boundary) */
      s390x_lcbb(s, 1u, cur, 0u, 6u);             /* lcbb r1, 0(cur), 6 (1..16 valid) */
      s390x_rre(s, 0xb921u, 1u, end);             /* clgr r1, rem */
      s390x_ri(s, 0xa7u, 4u, 0x4u, 4);            /* brc 4 (jl), +8 (skip lgr) */
      s390x_mov(s, 1u, end);                      /* r1 = rem (4B lgr) */
      s390x_vrr_b(s, 0x80u, 16u, 16u, 17u, 0u, 0u); /* vfeeb v16, v16, v17 */
      s390x_vlgv(s, x, 16u, 0u, 7u, 0u);          /* vlgvb x, v16, 7 */
      s390x_rre(s, 0xb921u, x, 1u);               /* clgr x, r1 */
      unsigned br_found = s->len;
      s390x_ri(s, 0xa7u, 4u, 0x4u, 0);            /* brc 4 (jl), found */
      s390x_rre(s, 0xb908u, cur, 1u);             /* agr cur, r1 */
      s390x_rre(s, 0xb909u, end, 1u);             /* sgr rem, r1 (sets CC=0 if 0) */
      int16_t back = (int16_t)(((int)loop_at - (int)s->len) / 2);
      s390x_ri(s, 0xa7u, 7u, 0x4u, back);         /* brc 7 (jne), loop */
      unsigned nf_at = s->len;
      int16_t empty_fwd = (int16_t)(((int)nf_at - (int)br_empty) / 2);
      s->bytes[br_empty + 2] = (uint8_t)((empty_fwd >> 8) & 0xffu);
      s->bytes[br_empty + 3] = (uint8_t)(empty_fwd & 0xffu);
      s390x_imm(s, x, 0);                         /* not found -> NULL */
      unsigned br_done = s->len;
      s390x_ri(s, 0xa7u, 15u, 0x4u, 0);           /* brc 15 (j), done */
      unsigned found_at = s->len;
      int16_t fwd = (int16_t)(((int)found_at - (int)br_found) / 2);
      s->bytes[br_found + 2] = (uint8_t)((fwd >> 8) & 0xffu);
      s->bytes[br_found + 3] = (uint8_t)(fwd & 0xffu);
      s390x_rre(s, 0xb908u, x, cur);              /* agr x, cur */
      unsigned done_at = s->len;
      int16_t dfwd = (int16_t)(((int)done_at - (int)br_done) / 2);
      s->bytes[br_done + 2] = (uint8_t)((dfwd >> 8) & 0xffu);
      s->bytes[br_done + 3] = (uint8_t)(dfwd & 0xffu);
    } else {
      s390x_ri(s, 0xa5u, y, 0x7u, 0x00ff);        /* nill y, 0xff */
      s390x_mov(s, 0u, y);                        /* r0 = needle byte */
      s390x_rre(s, 0xb908u, end, cur);            /* agr end, cur */
      s390x_rre(s, 0xb25eu, end, cur);            /* srst end, cur */
      s390x_ri(s, 0xa7u, 1u, 0x4u, (int16_t)-2);  /* brc 1 (jo), .-4 */
      unsigned br_found = s->len;
      s390x_ri(s, 0xa7u, 4u, 0x4u, 0);            /* brc 4 (CC=1 found), found */
      s390x_imm(s, end, 0);                       /* not found -> NULL */
      unsigned found_at = s->len;
      int16_t fwd = (int16_t)(((int)found_at - (int)br_found) / 2);
      s->bytes[br_found + 2] = (uint8_t)((fwd >> 8) & 0xffu);
      s->bytes[br_found + 3] = (uint8_t)(fwd & 0xffu);
      s390x_mov(s, x, end);
    }
    break;
  }
  case AIR_CALL:
    if (!s390x_call(l, v)) return 0;
    s390x_save_call_pins(l, 1);
    if (l->f->calls[v->aux].ret_f64 && l->a->reg[id] >= 0 && air_is_float_type(v->type)) {
      s390x_fmov(s, (unsigned)l->a->reg[id], l->fp_ret);
      return 1;
    }
    if (l->f->calls[v->aux].ret_f64) s390x_bitcast_f2i(s, x, l->fp_ret, v->type == AIR_F32);
    else s390x_mov(s, x, l->int_ret);
    break;
  case AIR_RAW_ASM: {
    AirRawAsm *a = &l->f->asms[v->aux];
    if (a->len & 1u) { *reason = "unaligned s390x inline assembly"; return 0; }
    a->emit_off = s->len;
    s390x_append(s, a->bytes, a->len);
    return 1;
  }
  case AIR_CLMUL: {
    /* Carryless 64x64 multiply: z13+ VX VGFMG (6 insns), portable loop fallback. */
    if (l->f->target_features & AIR_FEATURE_S390_VX) {
      s390x_vzero(s, 16u);
      s390x_vzero(s, 17u);
      s390x_vlvg(s, 16u, x, 0u, 1u, 3u);           /* vlvgg v16, a, 1 (el0=0) */
      s390x_vlvg(s, 17u, y, 0u, 1u, 3u);           /* vlvgg v17, b, 1 (el0=0) */
      s390x_vgfm(s, 16u, 16u, 17u, 3u);            /* vgfmg v16, v16, v17 */
      s390x_vlgv(s, x, 16u, 0u, v->aux ? 0u : 1u, 3u); /* BE: el0=hi, el1=lo */
    } else {
      unsigned out = 2u, rk = 3u;
      s390x_imm(s, out, 0);
      if (!v->aux) {
        s390x_imm(s, rk, 64);
        unsigned loop = s->len;
        s390x_ri(s, 0xa7u, y, 0x1u, 1);            /* tmll y, 1 -> CC=0 if bit0==0 */
        unsigned skip = s->len;
        s390x_ri(s, 0xa7u, 8u, 0x4u, 0);           /* brc 8 (CC=0), skip */
        s390x_rre(s, 0xb982u, out, x);             /* xgr out, a */
        int16_t sfwd = (int16_t)(((int)s->len - (int)skip) / 2);
        s->bytes[skip + 2] = (uint8_t)((sfwd >> 8) & 0xffu);
        s->bytes[skip + 3] = (uint8_t)(sfwd & 0xffu);
        s390x_rsy(s, 0xebu, 0x0du, x, x, 0, 1);    /* sllg a, a, 1 */
        s390x_rsy(s, 0xebu, 0x0cu, y, y, 0, 1);    /* srlg b, b, 1 */
        s390x_brctg(s, rk, (int16_t)(((int)loop - (int)s->len) / 2));
      } else {
        s390x_rsy(s, 0xebu, 0x0cu, y, y, 0, 1);    /* srlg b, b, 1 */
        s390x_imm(s, rk, 63);
        unsigned loop = s->len;
        s390x_ri(s, 0xa7u, y, 0x1u, 1);            /* tmll y, 1 -> CC=0 if bit0==0 */
        unsigned skip = s->len;
        s390x_ri(s, 0xa7u, 8u, 0x4u, 0);           /* brc 8 (CC=0), skip */
        s390x_rre(s, 0xb982u, out, x);             /* xgr out, a */
        int16_t sfwd = (int16_t)(((int)s->len - (int)skip) / 2);
        s->bytes[skip + 2] = (uint8_t)((sfwd >> 8) & 0xffu);
        s->bytes[skip + 3] = (uint8_t)(sfwd & 0xffu);
        s390x_rsy(s, 0xebu, 0x0cu, out, out, 0, 1);/* srlg out, out, 1 */
        s390x_rsy(s, 0xebu, 0x0cu, y, y, 0, 1);    /* srlg b, b, 1 */
        s390x_brctg(s, rk, (int16_t)(((int)loop - (int)s->len) / 2));
      }
      s390x_mov(s, x, out);
    }
    break;
  }
  case AIR_CUSE: {
    /* Hardware IBM Z Compare Until Substring Equal (CUSE, 0xB257) on real IBM Z
     * silicon (AIR_FEATURE_S390_CUSE); compact inline loop on QEMU TCG. */
    uint8_t need = (uint8_t)(v->imm & 0xffu);
    if (need == 0) { s390x_imm(s, x, 0); break; }
    s390x_read(l, v->c, l->tmp);                   /* r1 = len (before clobbering r2..r5) */
    if (l->f->target_features & AIR_FEATURE_S390_CUSE) {
      s390x_mov(s, 2u, x);                         /* r2 = s1 */
      s390x_mov(s, 3u, l->tmp);                    /* r3 = len */
      s390x_mov(s, 4u, y);                         /* r4 = s2 */
      s390x_mov(s, 5u, l->tmp);                    /* r5 = len */
      s390x_mov(s, y, l->tmp);                     /* save orig_len in y (r13) */
      s390x_ri(s, 0xa7u, 0u, 0x9u, (int16_t)need); /* lghi r0, need */
      s390x_cuse(s, 2u, 4u);                       /* cuse r2, r4 */
      s390x_ri(s, 0xa7u, 1u, 0x4u, (int16_t)-2);   /* brc 1 (CC=3 partial), .-4 */
      unsigned br_found = s->len;
      s390x_ri(s, 0xa7u, 8u, 0x4u, 0);             /* brc 8 (CC=0 found), found */
      s390x_mov(s, x, y);                          /* not found -> orig_len */
      unsigned br_done = s->len;
      s390x_ri(s, 0xa7u, 15u, 0x4u, 0);            /* brc 15 (j), done */
      unsigned found_at = s->len;
      int16_t ffwd = (int16_t)(((int)found_at - (int)br_found) / 2);
      s->bytes[br_found + 2] = (uint8_t)((ffwd >> 8) & 0xffu);
      s->bytes[br_found + 3] = (uint8_t)(ffwd & 0xffu);
      s390x_rre(s, 0xb909u, 2u, x);                /* sgr r2, orig_s1 */
      s390x_mov(s, x, 2u);
      unsigned done_at = s->len;
      int16_t dfwd = (int16_t)(((int)done_at - (int)br_done) / 2);
      s->bytes[br_done + 2] = (uint8_t)((dfwd >> 8) & 0xffu);
      s->bytes[br_done + 3] = (uint8_t)(dfwd & 0xffu);
    } else {
      /* Inline fallback: r1=len, r2=idx, r3=run, r4=b1, r5=b2, x=s1, y=s2. */
      unsigned ridx = 2u, rrun = 3u, rb1 = 4u, rb2 = 5u;
      s390x_imm(s, ridx, 0);
      s390x_imm(s, rrun, 0);
      unsigned loop = s->len;
      s390x_rre(s, 0xb921u, ridx, l->tmp);         /* clgr idx, len */
      unsigned br_nf = s->len;
      s390x_ri(s, 0xa7u, 10u, 0x4u, 0);            /* brc 10 (UGE), notfound */
      s390x_rxy(s, 0xe3u, 0x90u, rb1, ridx, x, 0); /* llgc b1, 0(idx, s1) */
      s390x_rxy(s, 0xe3u, 0x90u, rb2, ridx, y, 0); /* llgc b2, 0(idx, s2) */
      s390x_rre(s, 0xb920u, rb1, rb2);             /* cgr b1, b2 */
      unsigned br_neq = s->len;
      s390x_ri(s, 0xa7u, 6u, 0x4u, 0);             /* brc 6 (NE), neq */
      s390x_ri(s, 0xa7u, rrun, 0xbu, 1);           /* aghi run, 1 */
      s390x_ri(s, 0xa7u, 0u, 0x9u, (int16_t)need); /* lghi r0, need */
      s390x_rre(s, 0xb921u, rrun, 0u);             /* clgr run, need */
      unsigned br_next_eq = s->len;
      s390x_ri(s, 0xa7u, 4u, 0x4u, 0);             /* brc 4 (LT), next */
      s390x_ri(s, 0xa7u, ridx, 0xbu, (int16_t)(1 - (int)need));
      s390x_mov(s, x, ridx);
      unsigned br_done = s->len;
      s390x_ri(s, 0xa7u, 15u, 0x4u, 0);            /* brc 15 (j), done */
      unsigned neq_at = s->len;
      int16_t neqf = (int16_t)(((int)neq_at - (int)br_neq) / 2);
      s->bytes[br_neq + 2] = (uint8_t)((neqf >> 8) & 0xffu);
      s->bytes[br_neq + 3] = (uint8_t)(neqf & 0xffu);
      s390x_imm(s, rrun, 0);
      unsigned next_at = s->len;
      int16_t nxtf = (int16_t)(((int)next_at - (int)br_next_eq) / 2);
      s->bytes[br_next_eq + 2] = (uint8_t)((nxtf >> 8) & 0xffu);
      s->bytes[br_next_eq + 3] = (uint8_t)(nxtf & 0xffu);
      s390x_ri(s, 0xa7u, ridx, 0xbu, 1);           /* aghi idx, 1 */
      s390x_ri(s, 0xa7u, 15u, 0x4u, (int16_t)(((int)loop - (int)s->len) / 2));
      unsigned nf_at = s->len;
      int16_t nff = (int16_t)(((int)nf_at - (int)br_nf) / 2);
      s->bytes[br_nf + 2] = (uint8_t)((nff >> 8) & 0xffu);
      s->bytes[br_nf + 3] = (uint8_t)(nff & 0xffu);
      s390x_mov(s, x, l->tmp);                     /* not found -> len */
      unsigned done_at = s->len;
      int16_t df = (int16_t)(((int)done_at - (int)br_done) / 2);
      s->bytes[br_done + 2] = (uint8_t)((df >> 8) & 0xffu);
      s->bytes[br_done + 3] = (uint8_t)(df & 0xffu);
    }
    break;
  }
  case AIR_STRCPY: {
    /* Hardware IBM Z Move String (MVST, 0xB255): r0=0 (NUL), r2=dst, r3=src.
     * On CC=1 (terminator copied), r2 points directly to the NUL byte in dst! */
    s390x_mov(s, 2u, x);
    s390x_mov(s, 3u, y);
    s390x_ri(s, 0xa7u, 0u, 0x9u, 0);               /* lghi r0, 0 (zero-rename!) */
    s390x_mvst(s, 2u, 3u);                         /* mvst r2, r3 */
    s390x_ri(s, 0xa7u, 1u, 0x4u, (int16_t)-2);     /* brc 1 (CC=3 partial), .-4 */
    s390x_mov(s, x, 2u);
    break;
  }
  case AIR_BLIT_KEY8: {
    /* Color-keyed 8-bit blit: x=dst (preserved as return), y=src, v->c=len, imm=key.
     * On z13+ VX (incl. z17): 32B/iter VLM+VCEQB+VSEL+VSTM + 16B + scalar tail.
     * Only uses %v16..%v23 so leaf %v24..%v31 spill bank stays 100% untouched! */
    unsigned dst = 2u, src = 3u, rem = 4u, ch = 5u;
    uint8_t key = (uint8_t)(v->imm & 0xffu);
    s390x_read(l, v->c, rem);
    s390x_mov(s, dst, x);
    s390x_mov(s, src, y);
    s390x_rre(s, 0xb902u, rem, rem);                   /* ltgr rem, rem */
    unsigned br_le0 = s->len;
    s390x_ri(s, 0xa7u, 12u, 0x4u, 0);                  /* brc 12 (LE 0), done */
    if (l->f->target_features & AIR_FEATURE_S390_VX) {
      s390x_vrepi(s, 18u, (int16_t)(int8_t)key, 0u);   /* vrepib v18, key */
      /* 32B/iter unrolled dual-vector loop */
      unsigned l32 = s->len;
      s390x_cmp_imm(s, rem, 32u, AIR_CC_ULT);
      unsigned br_t16 = s->len;
      s390x_ri(s, 0xa7u, 4u, 0x4u, 0);                 /* brc 4 (LT), tail16 */
      s390x_vlm(s, 16u, 17u, src, 0u);                 /* vlm v16,v17,0(src) */
      s390x_vlm(s, 20u, 21u, dst, 0u);                 /* vlm v20,v21,0(dst) */
      s390x_vrr_b(s, 0xf8u, 22u, 16u, 18u, 0u, 0u);    /* vceqb v22,v16,v18 */
      s390x_vrr_b(s, 0xf8u, 23u, 17u, 18u, 0u, 0u);    /* vceqb v23,v17,v18 */
      s390x_vsel(s, 16u, 20u, 16u, 22u);               /* vsel v16,v20,v16,v22 */
      s390x_vsel(s, 17u, 21u, 17u, 23u);               /* vsel v17,v21,v17,v23 */
      s390x_vstm(s, 16u, 17u, dst, 0u);                /* vstm v16,v17,0(dst) */
      s390x_ri(s, 0xa7u, src, 0xbu, 32);               /* aghi src, 32 */
      s390x_ri(s, 0xa7u, dst, 0xbu, 32);               /* aghi dst, 32 */
      s390x_ri(s, 0xa7u, rem, 0xbu, -32);              /* aghi rem, -32 */
      s390x_ri(s, 0xa7u, 15u, 0x4u, (int16_t)(((int)l32 - (int)s->len) / 2));
      unsigned t16_at = s->len;
      int16_t f16 = (int16_t)(((int)t16_at - (int)br_t16) / 2);
      s->bytes[br_t16 + 2] = (uint8_t)((f16 >> 8) & 0xffu);
      s->bytes[br_t16 + 3] = (uint8_t)(f16 & 0xffu);
      /* Optional 16B chunk */
      s390x_cmp_imm(s, rem, 16u, AIR_CC_ULT);
      unsigned br_ts = s->len;
      s390x_ri(s, 0xa7u, 4u, 0x4u, 0);                 /* brc 4 (LT), scalar */
      s390x_vrx(s, 0x06u, 16u, src, 0u, 0u);           /* vl v16, 0(src) */
      s390x_vrx(s, 0x06u, 20u, dst, 0u, 0u);           /* vl v20, 0(dst) */
      s390x_vrr_b(s, 0xf8u, 22u, 16u, 18u, 0u, 0u);    /* vceqb v22,v16,v18 */
      s390x_vsel(s, 16u, 20u, 16u, 22u);               /* vsel v16,v20,v16,v22 */
      s390x_vrx(s, 0x0eu, 16u, dst, 0u, 0u);           /* vst v16, 0(dst) */
      s390x_ri(s, 0xa7u, src, 0xbu, 16);
      s390x_ri(s, 0xa7u, dst, 0xbu, 16);
      s390x_ri(s, 0xa7u, rem, 0xbu, -16);
      unsigned ts_at = s->len;
      int16_t fs = (int16_t)(((int)ts_at - (int)br_ts) / 2);
      s->bytes[br_ts + 2] = (uint8_t)((fs >> 8) & 0xffu);
      s->bytes[br_ts + 3] = (uint8_t)(fs & 0xffu);
    }
    /* Scalar tail (0..15 bytes on VX, or full length on non-VX) */
    unsigned sloop = s->len;
    s390x_rre(s, 0xb902u, rem, rem);                   /* ltgr rem, rem */
    unsigned br_done = s->len;
    s390x_ri(s, 0xa7u, 8u, 0x4u, 0);                   /* brc 8 (EQ), done */
    s390x_rxy(s, 0xe3u, 0x90u, ch, 0u, src, 0);        /* llgc ch, 0(src) */
    s390x_cmp_imm(s, ch, (uint64_t)key, AIR_CC_EQ);
    unsigned br_skip = s->len;
    s390x_ri(s, 0xa7u, 8u, 0x4u, 0);                   /* brc 8 (EQ), skip */
    s390x_rx(s, 0x42u, ch, 0u, dst, 0);                /* stc ch, 0(dst) */
    unsigned skip_at = s->len;
    int16_t fsk = (int16_t)(((int)skip_at - (int)br_skip) / 2);
    s->bytes[br_skip + 2] = (uint8_t)((fsk >> 8) & 0xffu);
    s->bytes[br_skip + 3] = (uint8_t)(fsk & 0xffu);
    s390x_ri(s, 0xa7u, src, 0xbu, 1);
    s390x_ri(s, 0xa7u, dst, 0xbu, 1);
    s390x_ri(s, 0xa7u, rem, 0xbu, -1);
    s390x_ri(s, 0xa7u, 15u, 0x4u, (int16_t)(((int)sloop - (int)s->len) / 2));
    unsigned done_at = s->len;
    int16_t fdn = (int16_t)(((int)done_at - (int)br_done) / 2);
    s->bytes[br_done + 2] = (uint8_t)((fdn >> 8) & 0xffu);
    s->bytes[br_done + 3] = (uint8_t)(fdn & 0xffu);
    int16_t fle = (int16_t)(((int)done_at - (int)br_le0) / 2);
    s->bytes[br_le0 + 2] = (uint8_t)((fle >> 8) & 0xffu);
    s->bytes[br_le0 + 3] = (uint8_t)(fle & 0xffu);
    break;
  }
  case AIR_BOUNDS_CHECK: {
    if (!l->f->bc_fail_fn) return 1;
    if (l->f->target_features & AIR_FEATURE_S390_GS) {
      /* IBM Z Guarded Storage (z14+): LGG loads the 8B-aligned pointer from
       * stack scratch l->saved(%r15) and checks it against hardware GSD/GSSM.
       * Any pointer into a guarded (unallocated/freed) 16 MiB section traps
       * immediately into gs_eha with gs_eir == x without touching shadow RAM. */
      s390x_stack(l, 0, x, l->saved, 0);
      s390x_lgg(s, l->tmp, 0u, l->sp, (int32_t)l->saved);
    }
    unsigned z = 2, w = 3;
    s390x_imm(s, y, l->f->bc_base);
    s390x_mov(s, z, x);
    s390x_rre(s, 0xb909u, z, y); /* sgr z, bc_base */
    s390x_imm(s, y, l->f->bc_span);
    s390x_rre(s, 0xb921u, z, y); /* clgr z, bc_span */
    unsigned outside = s->len;
    s390x_brcl(s, 10u, 0); /* >= bc_span (CC=0 or 2 -> mask 10) -> slow path */
    s390x_rsy(s, 0xebu, 0x0cu, w, z, 0, 3); /* srlg w, z, 3 */
    s390x_imm(s, y, l->f->bc_shadow);
    s390x_rre(s, 0xb908u, w, y);
    s390x_mem(s, 1, w, w, 0, 1, 0, 1, l->tmp); /* lgb w, 0(w) */
    s390x_ri(s, 0xa7u, y, 0x9u, 7);
    s390x_rre(s, 0xb980u, z, y); /* ngr z, 7 */
    s390x_ri(s, 0xa7u, y, 0x9u, (int16_t)v->aux);
    s390x_rre(s, 0xb908u, z, y); /* agr z, width */
    s390x_rre(s, 0xb920u, z, w); /* cgr z, w */
    unsigned within = s->len;
    s390x_brcl(s, 12u, 0); /* <= shadow (CC=0 or 1 -> mask 12) -> fast exit */
    unsigned slow = s->len;
    s390x_save_call_pins(l, 0);
    s390x_mov(s, l->int_ret, x);
    s390x_imm(s, l->int_ret + 1, (uint64_t)(unsigned)v->aux);
    s390x_imm(s, l->tmp, l->f->bc_fail_fn);
    s390x_rr(s, 0x0du, l->link, l->tmp);
    s390x_save_call_pins(l, 1);
    return !s->failed &&
           s390x_patch_relative(s->bytes + outside, (int64_t)slow - outside) &&
           s390x_patch_relative(s->bytes + within, (int64_t)s->len - within);
  }
  default:
    *reason = "unsupported s390x Air operation";
    return 0;
  }
  s390x_result(l, id, x);
  return 1;
}

static int s390x_switch_jump(S390xLayout *l, unsigned target, const unsigned *offs) {
  AirS390xCode *s = l->s;
  unsigned at = s->len;
  s390x_brcl(s, 15u, 0);
  return !s->failed && (!offs ||
         s390x_patch_relative(s->bytes + at, (int64_t)offs[target] - at));
}

static void s390x_switch_cmp(S390xLayout *l, unsigned reg, uint64_t imm, AirCc cc) {
  AirS390xCode *s = l->s;
  if (s390x_cmp_imm_ok(imm, cc)) {
    s390x_cmp_imm(s, reg, imm, cc);
  } else {
    s390x_imm(s, l->t1, imm);
    s390x_cmp_regs(s, reg, l->t1, cc);
  }
}

static void s390x_switch_index(S390xLayout *l, unsigned dst, uint64_t first) {
  if (!first) {
    s390x_mov(l->s, dst, l->t0);
  } else {
    int64_t delta = (int64_t)(0 - first);
    s390x_addr(l->s, dst, l->t0, delta, l->t1);
  }
}

static int s390x_switch_tree(S390xLayout *l, const AirSwitchCase *c, unsigned n,
                             unsigned dft, const unsigned *offs) {
  AirS390xCode *s = l->s;
  if (n <= 3) {
    for (unsigned j = 0; j < n; j++) {
      AirCc cc;
      if (c[j].span) {
        s390x_switch_index(l, l->tmp, c[j].key);
        cc = AIR_CC_ULE;
        s390x_switch_cmp(l, l->tmp, c[j].span, cc);
      } else {
        cc = AIR_CC_EQ;
        s390x_switch_cmp(l, l->t0, c[j].key, cc);
      }
      unsigned at = s->len;
      s390x_brcl(s, s390x_cc_mask(cc, 0), 0);
      if (s->failed || (offs && !s390x_patch_relative(s->bytes + at, (int64_t)offs[c[j].block] - at)))
        return 0;
    }
    return s390x_switch_jump(l, dft, offs);
  }
  unsigned mid = n / 2;
  s390x_switch_cmp(l, l->t0, c[mid].key, AIR_CC_SLT);
  unsigned left = s->len;
  s390x_brcl(s, s390x_cc_mask(AIR_CC_SLT, 0), 0);
  if (!s390x_switch_tree(l, c + mid, n - mid, dft, offs) ||
      !s390x_patch_relative(s->bytes + left, (int64_t)s->len - left))
    return 0;
  return s390x_switch_tree(l, c, mid, dft, offs);
}

static int s390x_switch_compact(S390xLayout *l, AirSwitchKind kind,
                                const AirSwitchCompact *p, unsigned dft,
                                const unsigned *offs) {
  const AirSwitchRun *r = p->runs;
  AirS390xCode *s = l->s;
  if (kind == AIR_SWITCH_BITS) {
    s390x_switch_index(l, l->tmp, r->first);
    if (p->guarded) {
      s390x_switch_cmp(l, l->tmp, r->last - r->first, AIR_CC_UGT);
      unsigned at = s->len;
      s390x_brcl(s, s390x_cc_mask(AIR_CC_UGT, 0), 0);
      if (s->failed || (offs && !s390x_patch_relative(s->bytes + at, (int64_t)offs[dft] - at)))
        return 0;
    }
    s390x_imm(s, l->t1, p->mask);
    s390x_rsy(s, 0xebu, 0x0cu, l->t1, l->t1, l->tmp, 0); /* srlg t1, t1, 0(tmp) */
    s390x_ri(s, 0xa7u, l->tmp, 0x9u, 1);
    s390x_rre(s, 0xb980u, l->t1, l->tmp);
    s390x_rre(s, 0xb902u, l->t1, l->t1); /* ltgr */
    unsigned at = s->len;
    s390x_brcl(s, 6u, 0);
    if (s->failed || (offs && !s390x_patch_relative(s->bytes + at, (int64_t)offs[r->target] - at)))
      return 0;
  } else if (!p->guarded) {
    dft = r->target;
  } else {
    for (unsigned j = 0; j < p->nruns; j++, r++) {
      AirCc cc;
      if (r->first == r->last) {
        cc = AIR_CC_EQ;
        s390x_switch_cmp(l, l->t0, r->first, cc);
      } else {
        s390x_switch_index(l, l->tmp, r->first);
        cc = AIR_CC_ULE;
        s390x_switch_cmp(l, l->tmp, r->last - r->first, cc);
      }
      unsigned at = s->len;
      s390x_brcl(s, s390x_cc_mask(cc, 0), 0);
      if (s->failed || (offs && !s390x_patch_relative(s->bytes + at, (int64_t)offs[r->target] - at)))
        return 0;
    }
  }
  return s390x_switch_jump(l, dft, offs);
}

static int s390x_emit_switch(S390xLayout *l, const AirBlock *b, const unsigned *offs) {
  const AirFunction *f = l->f;
  AirS390xCode *s = l->s;
  const AirSwitch *sw = &f->switches[b->target];
  unsigned dft = air_switch_case_body(f, sw->default_block);
  const AirSwitchCase *c = sw->count ? f->switch_cases + sw->start : NULL;
  AirSwitchCompact compact;
  AirSwitchKind kind = air_switch_compact(f, b, &compact);
  s390x_read(l, b->result, l->t0);
  if (kind != AIR_SWITCH_GENERAL)
    return s390x_switch_compact(l, kind, &compact, dft, offs);
  AirSwitchPlan p = air_switch_plan(f, b);
  if (!p.span) return s390x_switch_tree(l, c, sw->count, dft, offs);
  s390x_switch_index(l, l->t0, p.first);
  if (p.guarded) {
    s390x_switch_cmp(l, l->t0, p.span, AIR_CC_UGE);
    unsigned at = s->len;
    s390x_brcl(s, s390x_cc_mask(AIR_CC_UGE, 0), 0);
    if (s->failed || (offs && !s390x_patch_relative(s->bytes + at, (int64_t)offs[dft] - at)))
      return 0;
  }
  unsigned tbl_larl = s->len;
  s390x_larl(s, l->t1, 0);
  s390x_rsy(s, 0xebu, 0x0du, l->t0, l->t0, 0, 2); /* sllg t0, t0, 2 */
  s390x_rxy(s, 0xe3u, 0x14u, l->t0, l->t0, l->t1, 0); /* lgf t0, 0(t0, t1) */
  s390x_rre(s, 0xb908u, l->t0, l->t1);               /* agr t0, t1 */
  s390x_rr(s, 0x07u, 15, l->t0);                     /* br t0 */
  unsigned table = s->len;
  if (s->failed || !s390x_patch_relative(s->bytes + tbl_larl, (int64_t)table - tbl_larl))
    return 0;
  for (unsigned i = 0, j = 0; i < p.span; i++) {
    unsigned dst = air_switch_table_target(c, sw->count, &j, p.first + i, dft);
    uint32_t ent = offs ? (uint32_t)(int32_t)((int64_t)offs[dst] - table) : 0u;
    s390x_emit32(s, ent);
  }
  return !s->failed;
}

static unsigned s390x_emit_masked_branch(S390xLayout *l, const AirBlock *b) {
  AirS390xCode *s = l->s;
  AirMaskedBranch p = air_selected_masked_branch(l->f, b);
  unsigned lhs = s390x_operand(l, p.a, l->t0);
  unsigned rhs = l->t1;
  if (p.literal) s390x_imm(s, rhs, p.mask);
  else rhs = s390x_operand(l, p.b, rhs);
  s390x_mov(s, l->tmp, lhs);
  s390x_rre(s, 0xb980u, l->tmp, rhs); /* ngr tmp, rhs */
  if (p.width == 32) s390x_rre(s, 0xb916u, l->tmp, l->tmp); /* llgfr */
  s390x_rre(s, 0xb902u, l->tmp, l->tmp); /* ltgr */
  return p.equal ? 8u : 6u;
}

static int s390x_live_gpr(const S390xLayout *l, unsigned id) {
  if (l->a->spill[id] == S390X_VGET_FOLDED)
    return (int)l->var_reg[l->f->v[id].imm];
  if (l->a->spill[id] == S390X_ARG_FOLDED)
    return (int)l->arg_live_reg[l->f->v[id].imm];
  if (l->a->reg[id] > 0) return l->a->reg[id];
  const AirValue *v = &l->f->v[id];
  if (v->op == AIR_ARG && v->imm < 32u &&
      (l->arg_live_mask & (1u << v->imm)) && !l->arg_live_fp[v->imm] &&
      l->arg_live_reg[v->imm] > 0)
    return (int)l->arg_live_reg[v->imm];
  return -1;
}

static int s390x_mem64_multi_info(S390xLayout *l, unsigned id, int *is_load_out,
                                  unsigned *reg_out, unsigned *base_out,
                                  int64_t *disp_out) {
  const AirValue *v = &l->f->v[id];
  if (v->op != AIR_LOAD && v->op != AIR_STORE) return 0;
  if (((unsigned)v->aux & 15u) != 8u || air_mem_is_volatile(v)) return 0;
  int load = (v->op == AIR_LOAD);
  unsigned reg;
  if (load) {
    if (air_is_float_type(v->type) || v->type == AIR_SVEC ||
        s390x_is_i32(v->type)) return 0;
    if (l->a->reg[id] < 0 || l->a->spill[id] >= 0) return 0;
    reg = (unsigned)l->a->reg[id];
  } else {
    if (v->aux & 32u) return 0;
    const AirValue *sv = &l->f->v[v->b];
    if (sv->op == AIR_IMM || air_is_float_type(sv->type) ||
        sv->type == AIR_SVEC || s390x_is_i32(sv->type)) return 0;
    int sr = s390x_live_gpr(l, v->b);
    if (sr < 0) return 0;
    reg = (unsigned)sr;
  }
  if (reg < 2u || reg > 10u) return 0;
  S390xAddrMode am;
  int matched = (l->f->v[v->a].op == AIR_FRAME_ADDR ||
                 l->a->spill[v->a] == S390X_ADDR_FOLDED) &&
                s390x_match_addr_mode(l->f, l->a, l->blk_start, v->a,
                                      (int64_t)l->frame, 0, &am);
  unsigned base = 0;
  int64_t disp = 0;
  if (matched) {
    if (am.idx_id != UINT_MAX) return 0;
    disp = am.disp;
    if (am.is_frame) base = l->sp;
    else {
      int br = s390x_live_gpr(l, am.base_id);
      if (br <= 0) return 0;
      base = (unsigned)br;
    }
  } else {
    if (s390x_is_i32(l->f->v[v->a].type)) return 0;
    int br = s390x_live_gpr(l, v->a);
    if (br <= 0) return 0;
    base = (unsigned)br;
    disp = 0;
  }
  if (base == 0 || !s390x_disp20_ok(disp)) return 0;
  *is_load_out = load;
  *reg_out = reg;
  *base_out = base;
  *disp_out = disp;
  return 1;
}

static unsigned s390x_try_coalesce_multi_mem(S390xLayout *l, const AirBlock *b,
                                             unsigned i, int keep_value_offsets) {
  int ld0 = 0;
  unsigned r0 = 0, base0 = 0;
  int64_t d0 = 0;
  if (!s390x_mem64_multi_info(l, i, &ld0, &r0, &base0, &d0)) return 0;
  if (ld0 && r0 == base0) return 0;
  unsigned cnt = 1, last_j = i;
  for (unsigned j = i + 1; j < b->end && cnt < 4u; j++) {
    AirOp jop = l->f->v[j].op;
    if (!l->a->last[j] || jop == AIR_NOP || jop == AIR_IMM) continue;
    int ld2 = 0;
    unsigned r2 = 0, base2 = 0;
    int64_t d2 = 0;
    if (!s390x_mem64_multi_info(l, j, &ld2, &r2, &base2, &d2)) break;
    if (ld2 != ld0 || base2 != base0 || d2 != d0 + (int64_t)cnt * 8 ||
        r2 != r0 + cnt) break;
    if (ld0 && r2 == base0) break;
    cnt++;
    last_j = j;
  }
  if (cnt < 2u) return 0;
  unsigned start_off = l->s->len;
  if (ld0) s390x_lmg(l->s, r0, r0 + cnt - 1u, base0, (int32_t)d0);
  else     s390x_stmg(l->s, r0, r0 + cnt - 1u, base0, (int32_t)d0);
  if (keep_value_offsets) {
    for (unsigned j = i; j <= last_j; j++) l->off->value[j] = start_off;
  }
  return last_j;
}

static int s390x_generate_mode(const AirFunction *f, AirAllocation *a, AirS390xOffsets *off,
                               AirS390xCode *s, const char **reason, int allow_frameless,
                               int keep_value_offsets) {
  S390xLayout l = {
    .s = s, .f = f, .a = a, .off = off,
    .sp = 15, .fp = 11, .link = 14,
    .t0 = 12, .t1 = 13, .t2 = 2, .t3 = 3, .tmp = 1, .r0 = 0,
    .int_ret = 2, .fp_ret = 0,
    .ftmp0 = 5, .ftmp1 = 7,
  };
  s->failed = 0;
  s->len = 0;
  /* Covers the direct layout/tier as well as regular compile entry. A
   * marked scalar access uses one native load/store of its original width;
   * never interpret an invalid or unknown mode after masking aux bits. */
  for (unsigned i = 0; i < f->nv; ++i) {
    if (!air_native_mem_mode_valid(f,i)) {
      *reason = "invalid AIR memory mode";
      s->rejected_line = (unsigned)f->v[i].line;
      return 0;
    }
  }
  for (int i = 0; i < f->npins; i++) {
    unsigned p = (unsigned)f->pin_regs[i];
    if (p >= 16 || p == l.sp || p == l.fp || p == l.link ||
        p == l.tmp || p == l.r0 || p == l.t0 || p == l.t1) {
      *reason = "explicit register conflicts with s390x scratch or frame register";
      return 0;
    }
  }
  if (!s390x_offsets(off, f, keep_value_offsets) || !s390x_allocate(&l)) return 0;
  int frameless = allow_frameless && s390x_can_omit_frame(&l);
  if (frameless) {
    /* Frameless leaves r6..r13 untouched by using caller-saved r4/r5 scratch. */
    l.t0 = 4;
    l.t1 = 5;
  } else {
    s390x_prologue(&l);
  }
  struct { unsigned site, target; } fix_stack[256], *fix = fix_stack;
  unsigned nfix = 0;
  if (f->nb > 128) {
    fix = malloc((size_t)f->nb * 2u * sizeof *fix);
    if (!fix) return 0;
  }
  for (unsigned k = 0; k < f->nb; k++) {
    const AirBlock *b = &f->block[k];
    /* Primer v5 p. 59-60: 16B-align loop headers (blocks with a back-edge) for
     * optimal 16B instruction-clump fetch & BTB1 density in z15/z16/z17's 128KB I-L1. */
    if (k > 0 && f->block[k - 1].exit != AIR_SWITCH && (s->len & 15u)) {
      int is_loop_hdr = 0;
      for (unsigned bk = k; bk < f->nb; bk++) {
        const AirBlock *pb = &f->block[bk];
        if ((pb->exit == AIR_JMP || pb->exit == AIR_JNZ) && pb->target == k) {
          is_loop_hdr = 1;
          break;
        }
        if (pb->exit == AIR_JNZ && air_jnz_false(pb, bk) == k) {
          is_loop_hdr = 1;
          break;
        }
      }
      if (is_loop_hdr) {
        while (s->len & 15u) s390x_rr(s, 0x07u, 0u, 0u); /* 2B nopr */
      }
    }
    l.blk_start = b->start;
    off->block[k] = s->len;
    unsigned tail_idx = ~0u;
    if (b->exit == AIR_RET && b->result >= b->start && b->result < b->end &&
        f->v[b->result].op == AIR_CALL && s390x_tail_call_eligible(&l, &f->v[b->result])) {
      int last_live = 1;
      for (unsigned t = b->result + 1; t < b->end; t++)
        if (f->v[t].op != AIR_NOP) { last_live = 0; break; }
      if (last_live) tail_idx = b->result;
    }
    int tail_returned = 0;
    for (unsigned i = b->start; i < b->end; i++) {
      if (keep_value_offsets) off->value[i] = s->len;
      if (i == tail_idx) {
        if (!s390x_tail_call(&l, &f->v[i], frameless) || s->failed) {
          s->rejected_line = (unsigned)f->v[i].line;
          goto fail;
        }
        tail_returned = 1;
        continue;
      }
      if (!a->last[i]) continue;
      if (f->v[i].op == AIR_LOAD || f->v[i].op == AIR_STORE) {
        unsigned coalesced_end = s390x_try_coalesce_multi_mem(&l, b, i, keep_value_offsets);
        if (coalesced_end) {
          if (s->failed) { s->rejected_line = (unsigned)f->v[i].line; goto fail; }
          i = coalesced_end;
          continue;
        }
      }
      if ((!keep_value_offsets && f->v[i].op == AIR_LADDR &&
           !s390x_record_label(off, s->len, (unsigned)f->v[i].aux)) ||
          !s390x_value(&l, i, reason) || s->failed) {
        s->rejected_line = (unsigned)f->v[i].line;
        goto fail;
      }
    }
    off->end[k] = s->len;
    switch (b->exit) {
    case AIR_NEXT: break;
    case AIR_RET:
      if (!tail_returned) {
        if (f->ret_f64 && l.a->reg[b->result] >= 0 && air_is_float_type(f->v[b->result].type)) {
          s390x_fmov(s, l.fp_ret, (unsigned)l.a->reg[b->result]);
        } else {
          s390x_read(&l, b->result, l.int_ret);
          if (s390x_is_i32(f->v[b->result].type))
            s390x_extend_for_64(s, l.int_ret, l.int_ret, f->v[b->result].type);
          if (f->ret_f64)
            s390x_bitcast_i2f(s, l.fp_ret, l.int_ret, f->v[b->result].type == AIR_F32, l.tmp);
        }
        if (frameless) s390x_return(&l);
        else s390x_epilogue(&l);
      }
      break;
    case AIR_SWITCH:
      if (!s390x_emit_switch(&l, b, NULL)) goto fail;
      break;
    case AIR_JMPI:
      s390x_read(&l, b->result, l.tmp);
      s390x_rr(s, 0x07u, 15, l.tmp); /* br r1 */
      break;
    case AIR_JNZ: {
      unsigned mask;
      if (a->spill[b->result] == AIR_MASKED_BRANCH_FUSED) {
        mask = s390x_emit_masked_branch(&l, b);
      } else if (a->spill[b->result] == S390X_CMP_JNZ_FUSED) {
        AirCc cc;
        s390x_emit_cmp(&l, &f->v[b->result], &cc);
        mask = s390x_cc_mask(cc, 0);
      } else {
        unsigned c = s390x_operand(&l, b->result, l.t0);
        if (s390x_is_i32(f->v[b->result].type))
          s390x_rr(s, 0x12u, c, c); /* ltr c, c */
        else
          s390x_rre(s, 0xb902u, c, c); /* ltgr c, c */
        mask = 6u;
      }
      unsigned ft = air_jnz_false(b, k);
      if (b->target == ft) {
        if (ft != k + 1u) {
          fix[nfix].site = s->len;
          fix[nfix++].target = ft;
          s390x_brcl(s, 15u, 0);
        }
      } else if (b->target == k + 1u && ft != k + 1u) {
        /* Invert integer CC mask (bits 8|4|2 = 14) to branch directly to ft
         * and fall through to k+1, eliminating the redundant unconditional brcl. */
        fix[nfix].site = s->len;
        fix[nfix++].target = ft;
        s390x_brcl(s, mask ^ 14u, 0);
      } else {
        fix[nfix].site = s->len;
        fix[nfix++].target = b->target;
        s390x_brcl(s, mask, 0);
        if (ft != k + 1u) {
          fix[nfix].site = s->len;
          fix[nfix++].target = ft;
          s390x_brcl(s, 15u, 0);
        }
      }
      break;
    }
    case AIR_JMP:
      fix[nfix].site = s->len;
      fix[nfix++].target = b->target;
      s390x_brcl(s, 15u, 0);
      break;
    case AIR_TRAP:
      s390x_trap(s);
      break;
    default:
      goto fail;
    }
  }
  if (s->failed) goto fail;
  for (unsigned i = 0; i < off->nlabels; i++) {
    const AirS390xLabelRef *ref = &off->labels[i];
    if (!s390x_patch_relative(s->bytes + ref->site,
                              (int64_t)off->block[ref->target] - ref->site))
      goto fail;
  }
  for (unsigned i = 0; i < nfix; i++) {
    if (!s390x_patch_relative(s->bytes + fix[i].site,
                              (int64_t)off->block[fix[i].target] - fix[i].site))
      goto fail;
  }
  if (fix != fix_stack) { free(fix); fix = fix_stack; }
  if (keep_value_offsets) {
    for (unsigned k = 0; k < f->nb; k++) {
      const AirBlock *b = &f->block[k];
      for (unsigned i = b->start; i < b->end; i++) {
        if (a->last[i] && f->v[i].op == AIR_LADDR) {
          unsigned site = off->value[i];
          if (!s390x_patch_relative(s->bytes + site, (int64_t)off->block[f->v[i].aux] - site))
            return 0;
        }
      }
    }
  }
  if (f->nswitches) {
    unsigned total = s->len;
    for (unsigned k = 0; k < f->nb; k++) {
      const AirBlock *b = &f->block[k];
      if (b->exit != AIR_SWITCH) continue;
      s->len = off->end[k];
      if (!s390x_emit_switch(&l, b, off->block) ||
          s->len != (k + 1 < f->nb ? off->block[k + 1] : total))
        return 0;
    }
    s->len = total;
  }
  return 1;
fail:
  if (fix != fix_stack) free(fix);
  return 0;
}

static inline int s390x_generate(const AirFunction *f, AirAllocation *a, AirS390xOffsets *off,
                                 AirS390xCode *s, const char **reason) {
  return s390x_generate_mode(f, a, off, s, reason, 0, 1);
}
