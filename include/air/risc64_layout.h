/* Fixed-width native ABI, allocation, and instruction selection for Air IR.
 * RV64 atomic lowering uses the AMO and masked LR/SC approach from
 * vendor/mir/mir-gen-riscv64.c (aiwn_out_atomic_rmw), at Aiwnios
 * 1ae442151fabef32d3ca43604ecb6470d6da9e23. See emitters/LICENSE.mir. */
#pragma once
#include "block_cfg.h"
#include "emitters/risc64.h"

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

typedef struct {
  AirRiscCode *s;
  const AirFunction *f;
  AirAllocation *a;
  AirOffsets *off;
  unsigned sp, fp, link, t0, t1, t2, t3, tmp, int_ret, fp_ret;
  unsigned spill, vars, pins, args, frame, saved, pin_addrs, pin_calls, size;
  unsigned nframe_regs, rv_ssa_saved_mask;
  unsigned nhomed_args;
  uint32_t arg_live_mask;
  uint8_t arg_live_reg[32];
  uint8_t arg_live_fp[32];
  uint8_t arg_home_slot[32];
  RiscFrameReg frame_regs[8];
} RiscLayout;

static unsigned risc_align16(unsigned bytes) { return (bytes + 15) & ~15u; }

static RiscArg risc_arg(int rv, RiscArgs *used, int fp) {
  if (fp && used->fi < 8)
    return (RiscArg){(rv ? 10 : 0) + used->fi++, -1, 1};
  if ((!fp || rv) && used->gi < 8)
    return (RiscArg){(rv ? 10 : 0) + used->gi++, -1, 0};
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

/* Keep CFG scratch off the stack on the fast path. When analysis declines
 * the graph, the caller's lexical edge check remains the promotion heuristic. */
static __attribute__((noinline)) int risc_cfg_allows_promotion(const AirFunction *f) {
  return air_cfg_maybe_has_loop(f);
}

/* Both banks used here are callee-saved. Only RV64 enables promotion
 * in calling loops. Its ABI supports the same slot assignment across calls. */
static void risc_promote_frame(RiscLayout *l) {
  const AirFunction *f = l->f;
  if ((!l->s->rv && f->ncalls) || f->nasms || f->npins || f->bc_fail_fn) return;
  int loop = 0;
  uint32_t max_count = 0;
  for (unsigned k = 0; k < f->nb; k++) {
    const AirBlock *b = &f->block[k];
    loop |= (b->exit == AIR_JMP || b->exit == AIR_JNZ) && b->target <= k;
    if (f->block_counts && f->block_counts[k] > max_count)
      max_count = f->block_counts[k];
  }
  if (!loop && !(f->block_counts && max_count >= 4)) return;
  AirScalarFrameSlot slots[sizeof l->frame_regs / sizeof *l->frame_regs];
  unsigned count = air_collect_scalar_frame_slots(
      f, l->a, slots, sizeof slots / sizeof *slots, 0);
  /* Every cycle needs a non-increasing layout edge, so the lexical check
   * above is a cheap prefilter. Slot safety is established independently. */
  if (!count || (f->use_cfg_analysis && loop && !risc_cfg_allows_promotion(f))) return;
  if (f->block_counts) {
    uint32_t weights[sizeof l->frame_regs / sizeof *l->frame_regs] = {0};
    for (unsigned k = 0; k < f->nb; k++) {
      uint32_t bw = f->block_counts[k];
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
    /* Rank candidate frame slots by PGO weight descending and drop cold slots. */
    for (unsigned i = 0; i < count; i++) {
      for (unsigned j = i + 1; j < count; j++) {
        if (weights[j] > weights[i]) {
          uint32_t tw = weights[i]; weights[i] = weights[j]; weights[j] = tw;
          AirScalarFrameSlot ts = slots[i]; slots[i] = slots[j]; slots[j] = ts;
        }
      }
    }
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

  int block0_reentered = 0;
  for (unsigned k = 0; k < f->nb; k++) {
    const AirBlock *b = &f->block[k];
    if ((b->exit == AIR_JMP || b->exit == AIR_JNZ) && b->target == 0)
      block0_reentered = 1;
    if (b->exit == AIR_SWITCH) {
      const AirSwitch *sw = &f->switches[b->target];
      block0_reentered |= sw->default_block == 0;
      for (unsigned j = 0; !block0_reentered && j < sw->count; j++)
        block0_reentered = f->switch_cases[sw->start + j].block == 0;
    }
  }
  for (unsigned i = 0; i < f->nv; i++) {
    if (a->last[i] && f->v[i].op == AIR_LADDR && f->v[i].aux == 0)
      block0_reentered = 1;
  }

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
    RiscArg arg = risc_arg(l->s->rv, &used, f->param_f64[i]);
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
  AIR_ARM_INDEX_LHS = -10, AIR_ARM_INDEX_RHS = -11, AIR_ARM_INDEX_PART = -12
};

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
    int n = air_arity(v->op);
    if ((n >= 1 && v->a == producer) || (n >= 2 && v->b == producer) ||
        (n == 3 && v->c == producer)) return 0;
  }
  return 1;
}

/* Fold a full-width address sum into a register-offset memory instruction.
 * Only absorb shifts at the access's natural scale, and only use a W index
 * when AIR explicitly extends from 32 bits. Otherwise preserve the exact X
 * value. Leave constant addresses for immediate-offset selection. */
static __attribute__((noinline)) void arm_plan_index(const AirFunction *f, AirAllocation *a,
                                                      unsigned id) {
  const AirValue *mem = &f->v[id], *add = &f->v[mem->a];
  unsigned width = (unsigned)mem->aux & 15;
  if ((mem->aux & ~31) || (width != 1 && width != 2 && width != 4 && width != 8) ||
      !air_int_width(f->v[mem->op == AIR_LOAD ? id : mem->b].type) ||
      air_int_width(add->type) != 64 ||
      (mem->op == AIR_STORE && mem->a == mem->b) ||
      !arm_index_single_use(f, a, mem->a, id)) return;
  if (air_int_width(f->v[add->a].type) != 64 || air_int_width(f->v[add->b].type) != 64 ||
      f->v[add->a].op == AIR_IMM || f->v[add->b].op == AIR_IMM) return;
  unsigned logw = width == 8 ? 3 : width == 4 ? 2 : width == 2 ? 1 : 0;
  for (unsigned side = 0; side < 2; side++) {
    unsigned base = side ? add->b : add->a, ix = side ? add->a : add->b;
    unsigned src = ix, consumer = mem->a;
    const AirValue *v = &f->v[src];
    int scale = base != ix && v->op == AIR_SHL && logw &&
                f->v[v->b].op == AIR_IMM && f->v[v->b].imm == logw &&
                air_int_width(f->v[v->a].type) == 64 &&
                arm_index_single_use(f, a, ix, consumer);
    if (scale) { consumer = ix; src = v->a; v = &f->v[src]; }
    int ext = base != ix && (v->op == AIR_SEXT || v->op == AIR_ZEXT) &&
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
static void risc_plan_arm_values(const AirFunction *f, AirAllocation *a) {
  for (unsigned k = 0; k < f->nb; k++) {
    const AirBlock *b = &f->block[k];
    for (unsigned i = b->start; i < b->end; i++) {
      if (!a->last[i]) continue;
      const AirValue *v = &f->v[i];
      if (v->op == AIR_LOAD || v->op == AIR_STORE) {
        if (f->v[v->a].op == AIR_ADD) arm_plan_index(f, a, i);
        continue;
      }
      if (v->op != AIR_SUB || v->a == v->b || air_is_f64_type(v->type)) continue;
      unsigned mid = v->b;
      if (mid < b->start || mid >= i || a->last[mid] != i + 1) continue;
      const AirValue *m = &f->v[mid];
      if (m->op != AIR_MUL || air_is_f64_type(m->type)) continue;
      int ok = 1;
      for (unsigned j = mid + 1; j < i; j++) {
        if (!a->last[j]) continue;
        const AirValue *u = &f->v[j];
        if (risc_clobbers(u->op)) { ok = 0; break; }
        int n = air_arity(u->op);
        if ((n >= 1 && u->a == mid) || (n >= 2 && u->b == mid) ||
            (n == 3 && u->c == mid)) {
          ok = 0;
          break;
        }
      }
      if (!ok) continue;
      a->last[mid] = 0;
      a->spill[mid] = AIR_MSUB_FUSED;
      air_mark_use(a, m->a, i + 1);
      air_mark_use(a, m->b, i + 1);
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
    if (cid < b->start || cid >= b->end || a->last[cid] != b->end + 1) continue;
    const AirValue *cv = &f->v[cid];
    if (cv->op != AIR_ICMP) continue;
    int ok = 1;
    for (unsigned j = cid + 1; j < b->end; j++) {
      if (!a->last[j]) continue;
      const AirValue *u = &f->v[j];
      if (risc_clobbers(u->op)) { ok = 0; break; }
      int n = air_arity(u->op);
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
    for (unsigned j = 0; j < call->nargs; j++)
      risc_arg(l->s->rv, &positions, f->call_args[call->arg_start + j].is_f64);
    if ((unsigned)positions.stack > out) out = positions.stack;
  }
  if (f->frame_size < 0 || f->neg_span < 0 || f->extra_frame < 0)
    return 0;
  air_plan_native_operands(f, a, 1);
  if (!l->s->rv) risc_plan_arm_values(f, a);
  air_plan_masked_branches(f, a, l->s->rv);
  risc_fuse_cmp_jnz(f, a);
  risc_plan_args(l);
  risc_promote_frame(l);
  for (unsigned k = 0; k < f->nb; k++) {
    const AirBlock *b = &f->block[k];
    unsigned busy[10] = {0}, fp_busy[8] = {0}, slots = 0, barrier = 0;
    for (unsigned i = b->start; i < b->end; i++) {
      if (barrier <= i) {
        barrier = i + 1;
        while (barrier < b->end && !risc_clobbers(f->v[barrier].op)) barrier++;
      }
      a->reg[i] = -1;
      if (a->spill[i] == AIR_FRAME_FOLDED || a->spill[i] == AIR_MSUB_FUSED ||
          a->spill[i] == AIR_CMP_JNZ_FUSED ||
          a->last[i] <= i + 1 || f->v[i].op == AIR_IMM) continue;
      int call_local = a->last[i] <= barrier + 1;
      int hot_block = f->block_counts &&
          (f->block_counts[k] >= 4 || f->block_counts[k] > f->block_counts[0]);
      if (f->v[i].type == AIR_F64) {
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
              reg == l->t2 || reg == l->t3 || reg == l->tmp) continue;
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
      if (a->reg[i] < 0) a->spill[i] = (int)slots++;
    }
    if (slots > a->slots) a->slots = slots;
  }
  uint64_t bytes = (uint64_t)out + (uint64_t)f->frame_size + f->neg_span + f->extra_frame +
                   8 * ((uint64_t)a->slots + f->argc + f->nvars + 3 * f->npins) + 128;
  if (bytes > INT32_MAX) return 0;
  l->frame = risc_align16(out) + risc_align16((unsigned)f->frame_size);
  l->spill = l->frame + risc_align16((unsigned)f->neg_span + 16) +
             risc_align16((unsigned)f->extra_frame);
  l->vars = l->spill + a->slots * 8;
  l->args = l->vars + f->nvars * 8;
  l->pins = l->args + l->nhomed_args * 8;
  l->pin_addrs = l->pins + (unsigned)f->npins * 8;
  l->pin_calls = l->pin_addrs + (unsigned)f->npins * 8;
  l->saved = risc_align16(l->pin_calls + (unsigned)f->npins * 8);
  unsigned nssa_saved = !!(l->rv_ssa_saved_mask & 1) + !!(l->rv_ssa_saved_mask & 2);
  l->size = l->saved + 32 + risc_align16((l->nframe_regs + nssa_saved) * 8);
  return 1;
}

static void risc_stack(RiscLayout *l, int load, unsigned reg, unsigned off, int fp) {
  risc_mem(l->s, load, reg, l->sp, off, 8, fp, 0, l->tmp);
}

static void risc_read(RiscLayout *l, unsigned id, unsigned dst) {
  if (l->f->v[id].op == AIR_IMM)
    risc_imm(l->s, dst, l->f->v[id].imm);
  else if (l->a->reg[id] >= 0) {
    unsigned reg = (unsigned)l->a->reg[id];
    if (l->f->v[id].type == AIR_F64)
      risc_fp(l->s, AIR_BITCAST_F2I, dst, reg, 0);
    else
      risc_mov(l->s, dst, reg);
  }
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

static int risc_blob(RiscLayout *l, unsigned reg, int idx, int64_t extra) {
  AirOffsets *o = l->off;
  if (o->nblob_refs == o->blob_cap) {
    unsigned cap = o->blob_cap ? o->blob_cap * 2 : 16;
    AirRiscBlobRef *refs = realloc(o->blob_refs, cap * sizeof *refs);
    if (!refs) return 0;
    o->blob_refs = refs;
    o->blob_cap = cap;
  }
  o->blob_refs[o->nblob_refs++] = (AirRiscBlobRef){l->s->len, idx, extra};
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
}

static void risc_prologue(RiscLayout *l) {
  AirRiscCode *s = l->s;
  risc_addr(s, l->sp, l->sp, -(int64_t)l->size, l->tmp);
  risc_stack(l, 0, l->fp, l->saved, 0);
  risc_stack(l, 0, l->link, l->saved + 8, 0);
  for (unsigned i = 0; i < l->nframe_regs; i++)
    risc_stack(l, 0, l->frame_regs[i].reg, l->saved + 32 + i * 8, l->frame_regs[i].fp);
  risc_save_ssa(l, 0);
  for (int i = 0; i < l->f->npins; i++)
    risc_stack(l, 0, (unsigned)l->f->pin_regs[i], l->pins + (unsigned)i * 8, 0);
  RiscArgs used = {0};
  for (unsigned i = 0; i < l->f->argc; i++) {
    RiscArg a = risc_arg(s->rv, &used, l->f->param_f64[i]);
    if (i < 32 && (l->arg_live_mask & (1u << i))) continue;
    if (a.stack >= 0) {
      risc_stack(l, 1, l->t0, l->size + (unsigned)a.stack, 0);
      a.reg = l->t0;
    }
    unsigned slot = l->arg_live_mask ? (unsigned)l->arg_home_slot[i] : i;
    risc_stack(l, 0, a.reg, l->args + slot * 8, a.fp);
  }
  /* Caller() walks [fp] and [fp + 8], independently of HolyC frame slots. */
  risc_addr(s, l->fp, l->sp, l->saved, l->tmp);
}

static int risc_callee_saved(const RiscLayout *l, unsigned reg) {
  return l->s->rv ? reg == 9 || (reg >= 18 && reg <= 27) : reg >= 19 && reg <= 28;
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
      f->npins || f->nvars || f->frame_size || f->neg_span || f->extra_frame ||
      l->a->slots || l->nhomed_args || l->nframe_regs || l->rv_ssa_saved_mask)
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
      case AIR_NOP: case AIR_IMM:
      case AIR_ADD: case AIR_SUB: case AIR_MUL: case AIR_UMULHI:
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

static void risc_return(RiscLayout *l) {
  risc_word(l->s, l->s->rv ? rv_i(0x67, 0, l->link, 0) : 0xd65f03c0);
}

static void risc_epilogue_body(RiscLayout *l) {
  for (int i = 0; i < l->f->npins; i++) {
    unsigned reg = (unsigned)l->f->pin_regs[i];
    if (risc_callee_saved(l, reg))
      risc_stack(l, 1, reg, l->pins + (unsigned)i * 8, 0);
  }
  for (unsigned i = 0; i < l->nframe_regs; i++)
    risc_stack(l, 1, l->frame_regs[i].reg, l->saved + 32 + i * 8, l->frame_regs[i].fp);
  risc_save_ssa(l, 1);
  risc_stack(l, 1, l->fp, l->saved, 0);
  risc_stack(l, 1, l->link, l->saved + 8, 0);
  risc_addr(l->s, l->sp, l->sp, l->size, l->tmp);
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
      call->ret_f64 != (uint8_t)(f->ret_f64 != 0) || call->is_short == 2)
    return 0;
  RiscArgs used = {0};
  for (unsigned j = 0; j < call->nargs; j++) {
    const AirCallArg *arg = &f->call_args[call->arg_start + j];
    RiscArg a = risc_arg(l->s->rv, &used, arg->is_f64);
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
    RiscArg a = risc_arg(s->rv, &used, arg->is_f64);
    if (a.fp) {
      risc_read(l, arg->val, l->t0);
      risc_fp_width(s, AIR_BITCAST_I2F, a.reg, l->t0, 0, l->f->v[arg->val].type == AIR_F32);
    } else {
      risc_read(l, arg->val, a.reg);
    }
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
    RiscArg a = risc_arg(s->rv, &used, arg->is_f64);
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
  if (call->is_short == 2 && !s->rv) {
    /* Direct PC-relative AArch64 BL relocation (used for <2 GiB JIT entries;
     * callers patch imm26 or fall back to a data-section veneer if >128 MiB). */
    AirOffsets *o = l->off;
    if (o->nblob_refs == o->blob_cap) {
      unsigned cap = o->blob_cap ? o->blob_cap * 2 : 16;
      AirRiscBlobRef *refs = realloc(o->blob_refs, cap * sizeof *refs);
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
    unsigned loop = s->len;
    risc_word(s, arm_r(0x085ffc00 | w << 30, old, addr, 0)); /* LDAXR */
    risc_bin(s, op, updated, old, val);
    risc_word(s, arm_r(0x0800fc00 | w << 30, updated, addr, status)); /* STLXR */
    uint32_t back = (loop - s->len) / 4; // unsigned wrap, then keep imm19
    risc_word(s, 0x35000000 | (back & 0x7ffff) << 5 | status);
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
    risc_word(s,0xd5033bbf); /* dmb ish */
    unsigned loop=s->len;
    risc_word(s,arm_r(0x085ffc00 | size<<30,old,addr,0)); /* ldaxr */
    risc_skip_cmp(s,old,expect,AIR_CC_EQ,2);
    risc_word(s,arm_r(0x0800fc00 | size<<30,value,addr,tmp)); /* stlxr */
    uint32_t back=(loop-s->len)/4;
    risc_word(s,0x35000000 | ((back&0x7ffff)<<5) | tmp);
    risc_word(s,0xd5033f5f); /* clrex on the mismatch path */
    risc_word(s,0xd5033bbf); /* dmb ish */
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

static int risc_bin_imm(AirRiscCode *s, AirOp op, unsigned dst, unsigned src,
                        uint64_t imm) {
  if (op == AIR_SHL || op == AIR_SHR || op == AIR_SAR) {
    unsigned count = imm & 63;
    if (count) risc_shift(s, op, dst, src, count);
    else risc_mov(s, dst, src);
    return 1;
  }
  if (!s->rv) {
    if (dst == 31 || src == 31) return 0;
    if (op == AIR_ADD || op == AIR_SUB) {
      int sub = op == AIR_SUB;
      uint64_t mag = imm;
      if ((int64_t)imm < 0 && (uint64_t)(0 - imm) < (4096ULL << 12)) {
        sub = !sub;
        mag = 0 - imm;
      }
      uint32_t base = sub ? 0xd1000000 : 0x91000000;
      if (mag < 4096) {
        risc_word(s, base | ((uint32_t)mag << 10) | (src << 5) | dst);
        return 1;
      }
      if ((mag & 0xfff) == 0 && (mag >> 12) < 4096) {
        risc_word(s, (base | 0x00400000) | ((uint32_t)(mag >> 12) << 10) | (src << 5) | dst);
        return 1;
      }
      return 0;
    }
    if (op == AIR_AND || op == AIR_OR || op == AIR_XOR) {
      uint32_t enc = 0;
      if (!arm_encode_bitmask(imm, &enc)) return 0;
      uint32_t base = op == AIR_AND ? 0x92000000 : op == AIR_OR ? 0xb2000000 : 0xd2000000;
      risc_word(s, base | enc | (src << 5) | dst);
      return 1;
    }
    return 0;
  }
  if (op == AIR_SUB) imm = 0 - imm;
  if (imm >= 2048 && imm < UINT64_MAX - 2047) return 0;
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

/* Keep the indexed case out of the hot scalar dispatcher. */
static __attribute__((noinline)) void arm_emit_index(RiscLayout *l, const AirValue *v,
                                                      unsigned dst, int marker) {
  const AirValue *address = &l->f->v[v->a];
  int load = v->op == AIR_LOAD;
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
  unsigned reg = load ? dst : risc_operand(l, v->b, l->t1);
  unsigned width = v->aux & 15;
  unsigned size = width == 8 ? 3 : width == 4 ? 2 : width == 2 ? 1 : 0;
  unsigned opc = !load ? 0 : (v->aux & 16) && size < 3 ? 2 : 1;
  risc_word(l->s, 0x38200800u | (uint32_t)size << 30 | opc << 22 |
            index << 16 | option << 13 | (unsigned)scaled << 12 | base << 5 | reg);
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
    if (l->a->spill[id] != AIR_FRAME_FOLDED)
      risc_addr(s, dst, l->sp, (int64_t)l->frame + (int64_t)v->imm, l->tmp);
    break;
  case AIR_LOAD: case AIR_STORE: {
    const AirValue *address = &l->f->v[v->a];
    int frame = address->op == AIR_FRAME_ADDR;
    int load = v->op == AIR_LOAD;
    if (frame) {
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
        arm_emit_index(l, v, dst, marker);
        if (!load) return 1;
        break;
      }
    }
    /* AArch64 register 31 is SP in a memory base field, not zero. */
    unsigned base = l->sp;
    if (!frame) {
      if (!s->rv && address->op == AIR_IMM && !address->imm) {
        risc_read(l, v->a, l->t0);
        base = l->t0;
      } else {
        base = risc_operand(l, v->a, l->t0);
      }
    }
    int64_t off = frame ? (int64_t)l->frame + (int64_t)address->imm : 0;
    int fp = load ? fp_dst : (v->aux & 32) &&
                             l->f->v[v->b].type == AIR_F64 && l->a->reg[v->b] >= 0;
    unsigned reg = fp ? (unsigned)l->a->reg[load ? id : v->b]
                      : load ? dst : risc_operand(l, v->b, l->t1);
    risc_mem(s, load, reg, base, off, v->aux & 15, fp, v->aux & 16, l->tmp);
    if (!load || fp) return 1;
    break;
  }
  case AIR_ARG:
    if (v->imm < 32 && (l->arg_live_mask & (1u << v->imm))) {
      if (l->arg_live_fp[v->imm])
        risc_fp_width(s, AIR_BITCAST_F2I, dst, l->arg_live_reg[v->imm], 0, v->type == AIR_F32);
      else
        risc_mov(s, dst, l->arg_live_reg[v->imm]);
      break;
    }
    return 0;
  case AIR_COPY: case AIR_BITCAST_F2I:
    risc_read(l, v->a, dst);
    break;
  case AIR_ADD: case AIR_SUB: case AIR_MUL: case AIR_UMULHI: case AIR_AND: case AIR_OR:
  case AIR_XOR: case AIR_SHL: case AIR_SHR: case AIR_SAR:
    if (!s->rv && v->op == AIR_SUB && l->a->spill[v->b] == AIR_MSUB_FUSED) {
      const AirValue *m = &l->f->v[v->b];
      unsigned ra = risc_operand(l, v->a, l->t0);
      unsigned rn = risc_operand(l, m->a, l->t1);
      unsigned rm = risc_operand(l, m->b, l->t2);
      risc_word(s, arm_r(0x9b008000, dst, rn, rm) | (ra << 10));
      break;
    }
    a = risc_operand(l, v->a, l->t0);
    if (l->f->v[v->b].op != AIR_IMM || (a == 31 && !s->rv) ||
        !risc_bin_imm(s, v->op, dst, a, l->f->v[v->b].imm))
      risc_bin(s, v->op, dst, a, risc_operand(l, v->b, l->t1));
    break;
  case AIR_SMOD:
  case AIR_UMOD:
    if (!s->rv || !air_rem_is_nontrapping(l->f, v)) return 0;
    a = risc_operand(l, v->a, l->t0);
    risc_bin(s, v->op, dst, a, risc_operand(l, v->b, l->t1));
    break;
  case AIR_ICMP: {
    const AirValue *left = &l->f->v[v->a], *right = &l->f->v[v->b];
    if (!s->rv && left->op == AIR_IMM && right->op != AIR_IMM && arm_imm12_ok(left->imm)) {
      unsigned rb = risc_operand(l, v->b, l->t1);
      if (arm_cmp_imm(s, dst, rb, left->imm, risc_swap_cc((AirCc)v->aux)))
        break;
    }
    a = risc_operand(l, v->a, l->t0);
    if (v->aux == AIR_CC_NE && right->op == AIR_IMM && !right->imm &&
        (left->op == AIR_ICMP || left->op == AIR_FCMP || left->op == AIR_ZERO))
      risc_mov(s, dst, a);
    else if (!s->rv && right->op == AIR_IMM &&
             arm_cmp_imm(s, dst, a, right->imm, (AirCc)v->aux))
      ;
    else
      risc_icmp(s, dst, a, risc_operand(l, v->b, l->t1), (AirCc)v->aux);
    break;
  }
  case AIR_SELECT:
    if (s->rv || v->type == AIR_F64) return 0;
    {
      unsigned cond = risc_operand(l, v->a, l->t0);
      unsigned tv = risc_operand(l, v->b, l->t1);
      unsigned fv = risc_operand(l, v->c, l->t2);
      if (cond == 31) {
        risc_mov(s, dst, fv);
      } else {
        risc_word(s, 0xf100001f | (cond << 5)); /* cmp cond, #0 */
        risc_word(s, 0x9a801000 | (fv << 16) | (tv << 5) | dst); /* csel dst, tv, fv, ne */
      }
    }
    break;
  case AIR_ZERO:
    risc_icmp(s, dst, risc_operand(l, v->a, l->t0), risc_zero(s), AIR_CC_EQ);
    break;
  default:
    return 0;
  }
  if (fp_dst || l->a->spill[id] >= 0) risc_result(l, id, dst);
  return 1;
}

static unsigned risc_float_operand(RiscLayout *l, unsigned id, unsigned scratch) {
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
  case AIR_I2F: case AIR_U2F: case AIR_BITCAST_I2F:
    risc_fp_width(s, v->op, dst, risc_operand(l, v->a, l->t0), 0, single);
    break;
  case AIR_FADD: case AIR_FSUB: case AIR_FMUL: case AIR_FDIV:
  case AIR_FNEG: case AIR_FABS: case AIR_FSQRT: {
    unsigned a = risc_float_operand(l, v->a, 28);
    unsigned b = air_arity(v->op) == 2 ? risc_float_operand(l, v->b, 29) : 0;
    risc_fp_width(s, v->op, dst, a, b, single);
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

static void risc_select_cmp(RiscLayout *l, unsigned id) {
  const AirValue *v = &l->f->v[id], *cmp = &l->f->v[v->a];
  AirCc cc = (AirCc)cmp->aux;
  unsigned tv = risc_operand(l, v->b, l->t2);
  unsigned fv = risc_operand(l, v->c, l->t3);
  unsigned lhs = risc_operand(l, cmp->a, l->t0);
  unsigned dst = l->a->reg[id] >= 0 ? (unsigned)l->a->reg[id] : l->t0;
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
    if (rhs->op != AIR_IMM || !arm_cmp_imm_flags(l->s, lhs, rhs->imm))
      risc_word(l->s, arm_r(0xeb000000, 31, lhs,
                            risc_operand(l, cmp->b, l->t1)));
    risc_word(l->s, 0x9a800000 | (fv << 16) | (cond[cc] << 12) |
                    (tv << 5) | dst);
  }
  risc_result(l, id, dst);
}

static int risc_value(RiscLayout *l, unsigned id, const char **reason) {
  const AirValue *v = &l->f->v[id];
  AirRiscCode *s = l->s;
  unsigned x = l->t0, y = l->t1, z = l->t2, w = l->t3;
  unsigned fp0 = 28;
  int n = air_arity(v->op);
  if (v->op == AIR_SELECT && l->a->spill[v->a] == AIR_CMP_SELECT_FUSED) {
    risc_select_cmp(l, id);
    return 1;
  }
  if (v->op == AIR_NOP || v->op == AIR_IMM || risc_float_value(l, id) || risc_direct_value(l, id)) return 1;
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
    break;
  }
  case AIR_VGET:
    risc_stack(l, 1, x, l->vars + (unsigned)v->imm * 8, 0);
    break;
  case AIR_VSET:
    risc_stack(l, 0, x, l->vars + (unsigned)v->imm * 8, 0);
    return 1;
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
  case AIR_DATA_ADDR: case AIR_SHORT_ADDR:
    if (!risc_blob(l, x, v->aux, (int64_t)v->imm)) return 0;
    if (v->op == AIR_SHORT_ADDR) risc_mem(s, 1, x, x, 0, 8, 0, 0, l->tmp);
    break;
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
  case AIR_SDIV: case AIR_UDIV: case AIR_SMOD: case AIR_UMOD:
    risc_skip(s, y, 1, 1);
    risc_trap(s);
    risc_bin(s, v->op, z, x, y);
    risc_mov(s, x, z);
    break;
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
    risc_fp_width(s, v->op, x, fp0, 0, l->f->v[v->a].type==AIR_F32);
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
    static const AirOp ops[] = {AIR_ADD, AIR_SUB, AIR_AND, AIR_OR, AIR_XOR};
    unsigned width = v->aux & 15;
    unsigned op = ((unsigned)v->aux >> 4) & 15;
    if (op >= sizeof ops / sizeof *ops) return 0;
    risc_rmw(l, ops[op], width);
    if (width < 8) risc_ext(s, x, x, width, v->aux & 256);
    break;
  }
  case AIR_ATOMIC_CAS: risc_cas(l,(unsigned)v->aux); break;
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
        if ((j&7)!=7) risc_bin_imm(s,AIR_SHR,src,src,8);
      }
    }
    break;
  case AIR_MEMCPY_SMALL: return risc_copy_small(l, (unsigned)v->imm);
  case AIR_MEMSET_SMALL: case AIR_MEMCMP_SMALL:
    if (!s->rv && v->op == AIR_MEMCMP_SMALL && v->imm >= 16 && v->imm <= 128) {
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
    if (v->op == AIR_MEMSET_SMALL) risc_imm(s, z, (unsigned)v->aux);
    if (v->op == AIR_MEMCMP_SMALL) risc_imm(s, w, 0);
    for (unsigned i = 0; i < v->imm; i++) {
      if (v->op != AIR_MEMSET_SMALL)
        risc_mem(s, 1, z, y, i, 1, 0, 0, l->tmp);
      if (v->op != AIR_MEMCMP_SMALL) {
        risc_mem(s, 0, z, x, i, 1, 0, 0, l->tmp);
      } else {
        risc_mem(s, 1, l->tmp, x, i, 1, 0, 0, l->tmp);
        risc_bin(s, AIR_XOR, z, z, l->tmp);
        risc_bin(s, AIR_OR, w, w, z);
      }
    }
    if (v->op != AIR_MEMCMP_SMALL) return 1;
    risc_icmp(s, x, w, risc_zero(s), AIR_CC_NE);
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
    if (s->rv)
      risc_word(s, rv_i(0x7013, l->t1, l->t1, 1)); /* andi */
    else
      risc_word(s, 0x92400000 | l->t1 << 5 | l->t1); /* and #1 */
    risc_skip(s, l->t1, 0, s->rv ? 2 : 1);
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
    risc_word(s, arm_r(0xb8a07800, l->t0, l->t1, l->t0));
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
static void rv_emit_masked_branch(RiscLayout *l, const AirBlock *b) {
  AirRiscCode *s = l->s;
  AirMaskedBranch p = air_selected_masked_branch(l->f, b);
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
  risc_skip(s, l->t0, p.equal, 2);
}

/* Use a short skip over the existing long unconditional-branch slot.
 * This keeps block fixups independent of the test encoding. */
static void arm_emit_masked_branch(RiscLayout *l, const AirBlock *b) {
  AirRiscCode *s = l->s;
  AirMaskedBranch p = air_selected_masked_branch(l->f, b);
  unsigned lhs = risc_operand(l, p.a, l->t0);
  uint32_t enc;
  if (p.literal && p.mask && !(p.mask & (p.mask - 1))) {
    unsigned bit = risc_ctz64(p.mask);
    risc_word(s, (p.equal ? 0x37000000u : 0x36000000u) |
        ((bit & 32u) << 26) | ((bit & 31u) << 19) | (2u << 5) | lhs);
    return;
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
  risc_word(s, 0x54000000u | (2u << 5) | (unsigned)p.equal);
}

static int risc_generate_mode(const AirFunction *f, AirAllocation *a, AirOffsets *off,
                              AirRiscCode *s, const char **reason, int allow_frameless,
                              int keep_value_offsets) {
  RiscLayout l = {.s=s, .f=f, .a=a, .off=off};
  s->failed = 0;
  s->len = 0;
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
  for (int i = 0; i < f->npins; i++) {
    unsigned p = (unsigned)f->pin_regs[i];
    if (p == l.sp || p == l.fp || p == l.link ||
        p == l.tmp || p == l.t0 || p == l.t1 || p == l.t2 || p == l.t3) {
      *reason = "explicit register conflicts with target scratch or frame register";
      return 0;
    }
  }
  if (!risc_offsets(off, f, keep_value_offsets) || !risc_allocate(&l)) return 0;
  int frameless = allow_frameless && risc_can_omit_frame(&l);
  if (!frameless) risc_prologue(&l);
  for (unsigned k = 0; k < f->nb; k++) {
    const AirBlock *b = &f->block[k];
    off->block[k] = s->len;
    unsigned tail_idx = ~0u;
    if (b->exit == AIR_RET && b->result >= b->start && b->result < b->end &&
        f->v[b->result].op == AIR_CALL && risc_tail_call_eligible(&l, &f->v[b->result])) {
      int last_live = 1;
      for (unsigned t = b->result + 1; t < b->end; t++)
        if (f->v[t].op != AIR_NOP) { last_live = 0; break; }
      if (last_live) tail_idx = b->result;
    }
    int tail_returned = 0;
    for (unsigned i = b->start; i < b->end; i++) {
      if (keep_value_offsets) off->value[i] = s->len;
      if (i == tail_idx) {
        if (!risc_tail_call(&l, &f->v[i], frameless) || s->failed) {
          s->rejected_line=(unsigned)f->v[i].line;
          return 0;
        }
        tail_returned = 1;
        continue;
      }
      if (!a->last[i]) continue;
      if ((!keep_value_offsets && f->v[i].op == AIR_LADDR &&
           !risc_record_label(off, s->len, (unsigned)f->v[i].aux)) ||
          !risc_value(&l, i, reason) || s->failed) {
        s->rejected_line=(unsigned)f->v[i].line;
        return 0;
      }
    }
    off->end[k] = s->len;
    switch (b->exit) {
    case AIR_NEXT: break;
    case AIR_RET:
      if (!tail_returned) {
        if (f->ret_f64) {
          risc_read(&l, b->result, l.int_ret);
          risc_fp_width(s, AIR_BITCAST_I2F, l.fp_ret, l.int_ret, 0, f->v[b->result].type==AIR_F32);
        } else {
          risc_read(&l, b->result, l.int_ret);
        }
        if (frameless) risc_return(&l);
        else risc_epilogue(&l);
      }
      break;
    case AIR_SWITCH:
      if (!risc_emit_switch(&l, b, NULL)) return 0;
      break;
    case AIR_JMPI:
      risc_read(&l, b->result, l.t0);
      risc_indirect(s, l.t0, 0);
      break;
    case AIR_JNZ:
      if (a->spill[b->result] == AIR_MASKED_BRANCH_FUSED) {
        if (s->rv) rv_emit_masked_branch(&l, b);
        else arm_emit_masked_branch(&l, b);
      } else if (a->spill[b->result] == AIR_CMP_JNZ_FUSED) {
        const AirValue *cv = &f->v[b->result];
        const AirValue *left = &f->v[cv->a], *right = &f->v[cv->b];
        unsigned skip_n = s->rv ? 2 : 1;
        if (!s->rv && left->op == AIR_IMM && right->op != AIR_IMM && arm_imm12_ok(left->imm)) {
          unsigned rb = risc_operand(&l, cv->b, l.t1);
          if (!arm_skip_cmp_imm(s, rb, left->imm, risc_swap_cc((AirCc)cv->aux), skip_n))
            risc_skip_cmp(s, risc_operand(&l, cv->a, l.t0), rb, (AirCc)cv->aux, skip_n);
        } else {
          unsigned ra = risc_operand(&l, cv->a, l.t0);
          if (!s->rv && right->op == AIR_IMM &&
              arm_skip_cmp_imm(s, ra, right->imm, (AirCc)cv->aux, skip_n))
            ;
          else
            risc_skip_cmp(s, ra, risc_operand(&l, cv->b, l.t1), (AirCc)cv->aux, skip_n);
        }
      } else {
        risc_skip(s, risc_operand(&l, b->result, l.t0), 0, s->rv ? 2 : 1);
      }
      /* fall through */
    case AIR_JMP: risc_relative(s, l.tmp, 1); break;
    case AIR_TRAP: risc_trap(s); break;
    }
  }
  if (s->failed) return 0;
  for (unsigned i = 0; i < off->nlabels; i++) {
    const AirRiscLabelRef *ref = &off->labels[i];
    if (!risc_patch_relative(s->bytes + ref->site, s->rv,
                             (int64_t)off->block[ref->target] - ref->site)) return 0;
  }
  for (unsigned k = 0; k < f->nb; k++) {
    const AirBlock *b = &f->block[k];
    if (keep_value_offsets) for (unsigned i = b->start; i < b->end; i++) {
      if (a->last[i] && f->v[i].op == AIR_LADDR) {
        unsigned site = off->value[i];
        if (!risc_patch_relative(s->bytes + site, s->rv, (int64_t)off->block[f->v[i].aux] - site))
          return 0;
      }
    }
    if (b->exit == AIR_JMP || b->exit == AIR_JNZ) {
      unsigned site = (k + 1 < f->nb ? off->block[k + 1] : s->len) - (s->rv ? 8 : 4);
      if (!risc_patch_relative(s->bytes + site, s->rv, (int64_t)off->block[b->target] - site))
        return 0;
    }
  }
  /* Only switch terminators are re-emitted after all target offsets are known.
   * Position-independent table entries need no host/linker relocations. */
  if (f->nswitches) {
    unsigned total = s->len;
    for (unsigned k = 0; k < f->nb; k++) {
      const AirBlock *b = &f->block[k];
      if (b->exit != AIR_SWITCH) continue;
      s->len = off->end[k];
      if (!risc_emit_switch(&l, b, off->block) ||
          s->len != (k + 1 < f->nb ? off->block[k + 1] : total)) return 0;
    }
    s->len = total;
  }
  return 1;
}

/* The embedded caller walks the frame chain even for leaf functions. */
static inline int risc_generate(const AirFunction *f, AirAllocation *a, AirOffsets *off,
                                AirRiscCode *s, const char **reason) {
  return risc_generate_mode(f, a, off, s, reason, 0, 1);
}
