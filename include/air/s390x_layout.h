/* Native Linux-on-Z (s390x, 64-bit big-endian ELF ABI) layout, allocation,
 * and instruction selection for Air IR.
 * Uses z10+ baseline 64-bit instructions (z/Architecture) so emitted code runs
 * cleanly on z10, z196+, and QEMU user-mode emulation. */
#pragma once
#include "block_cfg.h"
#include "masked_branch.h"

typedef struct {
  unsigned site;
  int data_idx;
  int64_t extra;
} AirS390xBlobRef;

typedef struct {
  unsigned site, target;
} AirS390xLabelRef;

typedef struct {
  uint8_t *bytes;
  unsigned len, cap;
  int failed;
  unsigned rejected_line;
} AirS390xCode;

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

typedef struct {
  AirS390xCode *s;
  const AirFunction *f;
  AirAllocation *a;
  AirS390xOffsets *off;
  unsigned sp, fp, link, t0, t1, t2, t3, tmp, r0, int_ret, fp_ret;
  unsigned ftmp0, ftmp1;
  unsigned spill, vars, pins, args, frame, saved, pin_addrs, pin_calls, size;
  unsigned nhomed_args;
  uint32_t arg_live_mask;
  uint8_t arg_live_reg[32];
  uint8_t arg_live_fp[32];
  uint8_t arg_home_slot[32];
} S390xLayout;

enum {
  S390X_STACK_HEADER_SIZE = 160,
  S390X_CMP_JNZ_FUSED = -4
};

static unsigned s390x_align16(unsigned bytes) { return (bytes + 15) & ~15u; }

static int s390x_reserve(AirS390xCode *s, unsigned extra) {
  if (s->failed) return 0;
  if (s->len + extra <= s->cap) return 1;
  unsigned cap = s->cap ? s->cap : 256;
  while (cap < s->len + extra) {
    if (cap > (1u << 28)) { s->failed = 1; return 0; }
    cap *= 2;
  }
  uint8_t *p = (uint8_t *)realloc(s->bytes, cap);
  if (!p) { s->failed = 1; return 0; }
  s->bytes = p;
  s->cap = cap;
  return 1;
}

/* z/Architecture instructions are big-endian streams of 1, 2, or 3 halfwords.
 * Emit bytes explicitly MSB-first so host endianness never leaks into output. */
static void s390x_emit16(AirS390xCode *s, uint16_t w) {
  if (!s390x_reserve(s, 2)) return;
  s->bytes[s->len++] = (uint8_t)(w >> 8);
  s->bytes[s->len++] = (uint8_t)w;
}

static void s390x_emit32(AirS390xCode *s, uint32_t w) {
  if (!s390x_reserve(s, 4)) return;
  s->bytes[s->len++] = (uint8_t)(w >> 24);
  s->bytes[s->len++] = (uint8_t)(w >> 16);
  s->bytes[s->len++] = (uint8_t)(w >> 8);
  s->bytes[s->len++] = (uint8_t)w;
}

static void s390x_emit48(AirS390xCode *s, uint64_t w) {
  if (!s390x_reserve(s, 6)) return;
  s->bytes[s->len++] = (uint8_t)(w >> 40);
  s->bytes[s->len++] = (uint8_t)(w >> 32);
  s->bytes[s->len++] = (uint8_t)(w >> 24);
  s->bytes[s->len++] = (uint8_t)(w >> 16);
  s->bytes[s->len++] = (uint8_t)(w >> 8);
  s->bytes[s->len++] = (uint8_t)w;
}

static void s390x_append(AirS390xCode *s, const uint8_t *bytes, unsigned len) {
  if (!len) return;
  if (!s390x_reserve(s, len)) return;
  memcpy(s->bytes + s->len, bytes, len);
  s->len += len;
}

static void s390x_rr(AirS390xCode *s, uint8_t op, unsigned r1, unsigned r2) {
  s390x_emit16(s, (uint16_t)(((unsigned)op << 8) | ((r1 & 15u) << 4) | (r2 & 15u)));
}

static void s390x_rre(AirS390xCode *s, uint16_t op, unsigned r1, unsigned r2) {
  s390x_emit32(s, ((uint32_t)op << 16) | ((r1 & 15u) << 4) | (r2 & 15u));
}

static void s390x_rrf_m(AirS390xCode *s, uint16_t op, unsigned r1, unsigned r2, unsigned m3) {
  s390x_emit32(s, ((uint32_t)op << 16) | ((m3 & 15u) << 12) | ((r1 & 15u) << 4) | (r2 & 15u));
}

static void s390x_ri(AirS390xCode *s, uint8_t op1, unsigned r1, uint8_t op2, int16_t imm) {
  s390x_emit32(s, ((uint32_t)op1 << 24) | ((r1 & 15u) << 20) | ((uint32_t)(op2 & 15u) << 16) |
                      (uint16_t)imm);
}

static void s390x_ril(AirS390xCode *s, uint8_t op1, unsigned r1, uint8_t op2, uint32_t imm) {
  uint64_t hi = ((uint64_t)op1 << 40) | ((uint64_t)(r1 & 15u) << 36) | ((uint64_t)(op2 & 15u) << 32);
  s390x_emit48(s, hi | (uint64_t)imm);
}

static void s390x_rxy(AirS390xCode *s, uint8_t op1, uint8_t op2, unsigned r1, unsigned x2,
                      unsigned b2, int32_t disp20) {
  uint32_t d = (uint32_t)disp20;
  uint64_t w = ((uint64_t)op1 << 40) | ((uint64_t)(r1 & 15u) << 36) |
               ((uint64_t)(x2 & 15u) << 32) | ((uint64_t)(b2 & 15u) << 28) |
               ((uint64_t)(d & 0xfffu) << 16) | ((uint64_t)((d >> 12) & 0xffu) << 8) |
               (uint64_t)op2;
  s390x_emit48(s, w);
}

static void s390x_rsy(AirS390xCode *s, uint8_t op1, uint8_t op2, unsigned r1, unsigned r3,
                      unsigned b2, int32_t disp20) {
  s390x_rxy(s, op1, op2, r1, r3, b2, disp20);
}

static int s390x_disp20_ok(int64_t disp) {
  return disp >= -524288 && disp <= 524287;
}

static int s390x_patch_relative(uint8_t *site, int64_t diff_bytes) {
  if ((diff_bytes & 1) != 0) return 0;
  int64_t half = diff_bytes >> 1;
  if (half < INT32_MIN || half > INT32_MAX) return 0;
  uint32_t u = (uint32_t)(int32_t)half;
  site[2] = (uint8_t)(u >> 24);
  site[3] = (uint8_t)(u >> 16);
  site[4] = (uint8_t)(u >> 8);
  site[5] = (uint8_t)u;
  return 1;
}

static void s390x_mov(AirS390xCode *s, unsigned dst, unsigned src) {
  if (dst != src) s390x_rre(s, 0xb904u, dst, src); /* lgr */
}

static void s390x_fmov(AirS390xCode *s, unsigned dst, unsigned src) {
  if (dst != src) s390x_rr(s, 0x28u, dst, src); /* ldr */
}

static void s390x_imm(AirS390xCode *s, unsigned dst, uint64_t val) {
  int64_t sv = (int64_t)val;
  if (sv >= -32768 && sv <= 32767) {
    s390x_ri(s, 0xa7u, dst, 0x9u, (int16_t)sv); /* lghi */
  } else if (sv >= INT32_MIN && sv <= INT32_MAX) {
    s390x_ril(s, 0xc0u, dst, 0x1u, (uint32_t)(int32_t)sv); /* lgfi */
  } else if ((val >> 32) == 0) {
    s390x_ril(s, 0xc0u, dst, 0xfu, (uint32_t)val); /* llilf */
  } else {
    s390x_ril(s, 0xc0u, dst, 0x8u, (uint32_t)(val >> 32)); /* iihf */
    s390x_ril(s, 0xc0u, dst, 0x9u, (uint32_t)val); /* iilf */
  }
}

static void s390x_addr(AirS390xCode *s, unsigned dst, unsigned base, int64_t disp, unsigned tmp) {
  if (!disp) {
    s390x_mov(s, dst, base);
    return;
  }
  if (s390x_disp20_ok(disp)) {
    s390x_rxy(s, 0xe3u, 0x71u, dst, 0, base, (int32_t)disp); /* lay */
    return;
  }
  if (dst == base) {
    s390x_imm(s, tmp, (uint64_t)disp);
    s390x_rre(s, 0xb908u, dst, tmp); /* agr */
  } else {
    s390x_imm(s, dst, (uint64_t)disp);
    s390x_rre(s, 0xb908u, dst, base); /* agr */
  }
}

static void s390x_mem_reg(AirS390xCode *s, int load, unsigned reg, unsigned base,
                          unsigned idx, int64_t disp, unsigned width, int fp, int sgn,
                          unsigned tmp) {
  if (fp) {
    if (base == 0 || !s390x_disp20_ok(disp)) {
      s390x_imm(s, tmp, (uint64_t)disp);
      if (base) s390x_rre(s, 0xb908u, tmp, base);
      base = tmp;
      disp = 0;
    }
    uint8_t op2 = width == 4 ? (load ? 0x64u : 0x66u) : (load ? 0x65u : 0x67u);
    s390x_rxy(s, 0xedu, op2, reg, idx, base, (int32_t)disp); /* ley/stey/ldy/stdy */
    return;
  }
  if (base == 0 || !s390x_disp20_ok(disp)) {
    /* Never clobber reg or idx if one of them aliases tmp. */
    unsigned addr_reg = tmp;
    if (addr_reg == reg || addr_reg == idx) {
      s390x_imm(s, tmp, (uint64_t)disp);
      if (base) s390x_rre(s, 0xb908u, tmp, base);
      if (idx) s390x_rre(s, 0xb908u, tmp, idx);
      idx = 0;
    } else {
      s390x_imm(s, addr_reg, (uint64_t)disp);
      if (base) s390x_rre(s, 0xb908u, addr_reg, base);
    }
    base = addr_reg;
    disp = 0;
  }
  uint8_t op2;
  if (load) {
    if (width == 1) op2 = sgn ? 0x77u : 0x90u;      /* lgb / llgc */
    else if (width == 2) op2 = sgn ? 0x15u : 0x91u; /* lgh / llgh */
    else if (width == 4) op2 = sgn ? 0x14u : 0x16u; /* lgf / llgf */
    else op2 = 0x04u;                               /* lg */
  } else {
    if (width == 1) op2 = 0x72u;      /* stcy */
    else if (width == 2) op2 = 0x70u; /* sthy */
    else if (width == 4) op2 = 0x50u; /* sty */
    else op2 = 0x24u;                 /* stg */
  }
  s390x_rxy(s, 0xe3u, op2, reg, idx, base, (int32_t)disp);
}

static void s390x_mem(AirS390xCode *s, int load, unsigned reg, unsigned base, int64_t disp,
                      unsigned width, int fp, int sgn, unsigned tmp) {
  s390x_mem_reg(s, load, reg, base, 0, disp, width, fp, sgn, tmp);
}

static void s390x_ext(AirS390xCode *s, unsigned dst, unsigned src, unsigned width, int sgn) {
  if (width == 4) {
    s390x_rre(s, sgn ? 0xb914u : 0xb916u, dst, src); /* lgfr / llgfr */
    return;
  }
  unsigned shift = width == 1 ? 56u : 48u;
  s390x_rsy(s, 0xebu, 0x0du, dst, src, 0, (int32_t)shift);                 /* sllg */
  s390x_rsy(s, 0xebu, sgn ? 0x0au : 0x0cu, dst, dst, 0, (int32_t)shift);   /* srag / srlg */
}

static void s390x_trap(AirS390xCode *s) {
  s390x_emit16(s, 0x0001u); /* illegal 2-byte instruction -> SIGILL */
}

static void s390x_brc(AirS390xCode *s, unsigned mask, int16_t halfwords) {
  s390x_ri(s, 0xa7u, mask, 0x4u, halfwords);
}

static void s390x_brcl(AirS390xCode *s, unsigned mask, int32_t halfwords) {
  s390x_ril(s, 0xc0u, mask, 0x4u, (uint32_t)halfwords);
}

static void s390x_larl(AirS390xCode *s, unsigned dst, int32_t halfwords) {
  s390x_ril(s, 0xc0u, dst, 0x0u, (uint32_t)halfwords);
}

static unsigned s390x_cc_mask(AirCc cc, int is_fp) {
  switch (cc) {
  case AIR_CC_EQ: return 8u;
  case AIR_CC_NE: return is_fp ? 7u : 6u;
  case AIR_CC_SLT: case AIR_CC_ULT: return 4u;
  case AIR_CC_SLE: case AIR_CC_ULE: return 12u;
  case AIR_CC_SGT: case AIR_CC_UGT: return 2u;
  case AIR_CC_SGE: case AIR_CC_UGE: return 10u;
  default: return 0u;
  }
}

static int s390x_cc_unsigned(AirCc cc) {
  return cc >= AIR_CC_ULT;
}

static AirCc s390x_swap_cc(AirCc cc) {
  static const AirCc swapped[] = {
    [AIR_CC_EQ] = AIR_CC_EQ,   [AIR_CC_NE] = AIR_CC_NE,
    [AIR_CC_SLT] = AIR_CC_SGT, [AIR_CC_SLE] = AIR_CC_SGE,
    [AIR_CC_SGT] = AIR_CC_SLT, [AIR_CC_SGE] = AIR_CC_SLE,
    [AIR_CC_ULT] = AIR_CC_UGT, [AIR_CC_ULE] = AIR_CC_UGE,
    [AIR_CC_UGT] = AIR_CC_ULT, [AIR_CC_UGE] = AIR_CC_ULE,
  };
  return swapped[cc];
}

static void s390x_cmp_regs(AirS390xCode *s, unsigned a, unsigned b, AirCc cc) {
  s390x_rre(s, s390x_cc_unsigned(cc) ? 0xb921u : 0xb920u, a, b); /* clgr / cgr */
}

static int s390x_cmp_imm_ok(uint64_t imm, AirCc cc) {
  if (s390x_cc_unsigned(cc)) return imm <= UINT32_MAX;
  int64_t si = (int64_t)imm;
  return si >= INT32_MIN && si <= INT32_MAX;
}

static void s390x_cmp_imm(AirS390xCode *s, unsigned a, uint64_t imm, AirCc cc) {
  if (s390x_cc_unsigned(cc))
    s390x_ril(s, 0xc2u, a, 0xeu, (uint32_t)imm); /* clgfi */
  else
    s390x_ril(s, 0xc2u, a, 0xcu, (uint32_t)(int32_t)(int64_t)imm); /* cgfi */
}

static void s390x_setcc(AirS390xCode *s, unsigned dst, unsigned mask) {
  /* lghi dst, 1; brc mask, +8 (4 halfwords); lghi dst, 0 */
  s390x_ri(s, 0xa7u, dst, 0x9u, 1);
  s390x_brc(s, mask, 4);
  s390x_ri(s, 0xa7u, dst, 0x9u, 0);
}

static void s390x_bitcast_i2f(AirS390xCode *s, unsigned fdst, unsigned gsrc, int single, unsigned tmp) {
  if (single) {
    s390x_rsy(s, 0xebu, 0x0du, tmp, gsrc, 0, 32); /* sllg tmp, gsrc, 32 */
    s390x_rre(s, 0xb3c1u, fdst, tmp);             /* ldgr fdst, tmp */
  } else {
    s390x_rre(s, 0xb3c1u, fdst, gsrc);            /* ldgr fdst, gsrc */
  }
}

static void s390x_bitcast_f2i(AirS390xCode *s, unsigned gdst, unsigned fsrc, int single) {
  s390x_rre(s, 0xb3cdu, gdst, fsrc);              /* lgdr gdst, fsrc */
  if (single)
    s390x_rsy(s, 0xebu, 0x0cu, gdst, gdst, 0, 32); /* srlg gdst, gdst, 32 */
}

static void s390x_fp_arith(AirS390xCode *s, AirOp op, unsigned fdst, unsigned fa, unsigned fb,
                           int single, unsigned ftmp) {
  if (op == AIR_FNEG) {
    s390x_rre(s, single ? 0xb303u : 0xb313u, fdst, fa); /* lcebr / lcdbr */
    return;
  }
  if (op == AIR_FABS) {
    s390x_rre(s, single ? 0xb300u : 0xb310u, fdst, fa); /* lpebr / lpdbr */
    return;
  }
  if (op == AIR_FSQRT) {
    s390x_rre(s, single ? 0xb314u : 0xb315u, fdst, fa); /* sqebr / sqdbr */
    return;
  }
  if (fdst != fa) {
    if (fdst == fb) {
      if (op == AIR_FADD || op == AIR_FMUL) {
        fb = fa;
      } else {
        s390x_fmov(s, ftmp, fb);
        s390x_fmov(s, fdst, fa);
        fb = ftmp;
      }
    } else {
      s390x_fmov(s, fdst, fa);
    }
  }
  uint16_t opc = 0;
  switch (op) {
  case AIR_FADD: opc = single ? 0xb30au : 0xb31au; break; /* aebr / adbr */
  case AIR_FSUB: opc = single ? 0xb30bu : 0xb31bu; break; /* sebr / sdbr */
  case AIR_FMUL: opc = single ? 0xb317u : 0xb31cu; break; /* meebr / mdbr */
  case AIR_FDIV: opc = single ? 0xb30du : 0xb31du; break; /* debr / ddbr */
  default: s->failed = 1; return;
  }
  s390x_rre(s, opc, fdst, fb);
}

static S390xArg s390x_arg_loc(S390xArgs *used, int fp) {
  if (fp && used->fi < 4)
    return (S390xArg){(used->fi++) * 2u, -1, 1}; /* f0, f2, f4, f6 */
  if (!fp && used->gi < 5)
    return (S390xArg){2u + used->gi++, -1, 0};   /* r2..r6 */
  S390xArg arg = {0, S390X_STACK_HEADER_SIZE + used->stack, 0};
  used->stack += 8;
  return arg;
}

static int s390x_pinned(const AirFunction *f, unsigned reg) {
  for (int p = 0; p < f->npins; p++)
    if (f->pin_regs[p] == (int)reg) return 1;
  return 0;
}

static int s390x_clobbers(AirOp op) {
  return op == AIR_CALL || op == AIR_RAW_ASM || op == AIR_BOUNDS_CHECK ||
         op == AIR_ATOMIC_RMW || op == AIR_ATOMIC_CAS || op == AIR_BITOP ||
         op == AIR_MEMSET_SMALL || op == AIR_MEMCMP_SMALL ||
         op == AIR_V128_BIN_MEM || op == AIR_U2F || op == AIR_F2U;
}

static void s390x_plan_args(S390xLayout *l) {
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

  int has_clobber = 0;
  for (unsigned i = 0; i < f->nv; i++) {
    if (a->last[i] && s390x_clobbers(f->v[i].op)) {
      has_clobber = 1;
      break;
    }
  }
  if (has_clobber) {
    if (block0_reentered) return;
    const AirBlock *b0 = &f->block[0];
    unsigned first_clobber = b0->end;
    for (unsigned i = b0->start; i < b0->end; i++) {
      if (a->last[i] && s390x_clobbers(f->v[i].op)) {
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
    S390xArg arg = s390x_arg_loc(&used, f->param_f64[i]);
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
      if (s390x_clobbers(u->op)) { ok = 0; break; }
      int n = air_arity(u->op);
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

static int s390x_allocate(S390xLayout *l) {
  const AirFunction *f = l->f;
  AirAllocation *a = l->a;
  /* GPR SSA pool {r7..r10} is strictly disjoint from ABI arg/ret regs {r2..r6}
   * and scratch regs {r0, r1, r12, r13}, and callee-saved across calls.
   * FPR SSA pool {f1, f3} is disjoint from ABI FP regs {f0, f2, f4, f6} and
   * FP scratch {f5, f7}, while staying caller-saved (never touching f8..f15). */
  static const unsigned gpr_pool[] = {7, 8, 9, 10};
  static const unsigned fpr_pool[] = {1, 3};
  unsigned out = 0;
  a->slots = 0;
  for (unsigned c = 0; c < f->ncalls; c++) {
    const AirCall *call = &f->calls[c];
    S390xArgs positions = {0};
    for (unsigned j = 0; j < call->nargs; j++)
      s390x_arg_loc(&positions, f->call_args[call->arg_start + j].is_f64);
    if ((unsigned)positions.stack > out) out = (unsigned)positions.stack;
  }
  if (f->frame_size < 0 || f->neg_span < 0 || f->extra_frame < 0)
    return 0;
  air_plan_native_operands(f, a, 1);
  air_plan_masked_branches(f, a, 0);
  s390x_fuse_cmp_jnz(f, a);
  s390x_plan_args(l);

  for (unsigned k = 0; k < f->nb; k++) {
    const AirBlock *b = &f->block[k];
    unsigned busy[4] = {0}, fp_busy[2] = {0}, slots = 0, barrier = 0;
    for (unsigned i = b->start; i < b->end; i++) {
      if (barrier <= i) {
        barrier = i + 1;
        while (barrier < b->end && !s390x_clobbers(f->v[barrier].op)) barrier++;
      }
      a->reg[i] = -1;
      if (a->spill[i] == AIR_FRAME_FOLDED || a->spill[i] == S390X_CMP_JNZ_FUSED ||
          a->spill[i] == AIR_CMP_SELECT_FUSED || a->last[i] <= i + 1 ||
          f->v[i].op == AIR_IMM)
        continue;
      int call_local = a->last[i] <= barrier + 1;
      if (f->v[i].type == AIR_F64) {
        if (call_local) {
          for (unsigned r = 0; r < sizeof fpr_pool / sizeof *fpr_pool; r++) {
            if (fp_busy[r] > i + 1) continue;
            a->reg[i] = (int)fpr_pool[r];
            fp_busy[r] = a->last[i];
            break;
          }
        }
      } else {
        for (unsigned r = 0; r < sizeof gpr_pool / sizeof *gpr_pool; r++) {
          if (busy[r] > i + 1) continue;
          unsigned reg = gpr_pool[r];
          if (s390x_pinned(f, reg)) continue;
          a->reg[i] = (int)reg;
          busy[r] = a->last[i];
          break;
        }
      }
      if (a->reg[i] < 0) a->spill[i] = (int)slots++;
    }
    if (slots > a->slots) a->slots = slots;
  }

  uint64_t bytes = (uint64_t)S390X_STACK_HEADER_SIZE + out + f->frame_size +
                   f->neg_span + f->extra_frame +
                   8 * ((uint64_t)a->slots + f->argc + f->nvars + 3 * f->npins) + 128;
  if (bytes > INT32_MAX) return 0;

  /* Frame layout from SP (r15) upward:
   *   [0..160)        outgoing 160-byte register save area
   *   [160..frame)    outgoing stack args (aligned) + f->frame_size (aligned)
   *   [frame..spill)  neg_span + extra_frame (AIR_FRAME_ADDR >= 0)
   *   [spill..size)   SSA spills, AirVars, homed args, pin slots */
  l->frame = S390X_STACK_HEADER_SIZE + s390x_align16(out) + s390x_align16((unsigned)f->frame_size);
  l->spill = l->frame + s390x_align16((unsigned)f->neg_span + 16) +
             s390x_align16((unsigned)f->extra_frame);
  l->vars = l->spill + a->slots * 8;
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
  } else if (l->a->reg[id] >= 0) {
    unsigned reg = (unsigned)l->a->reg[id];
    if (l->f->v[id].type == AIR_F64)
      s390x_bitcast_f2i(l->s, dst, reg, 0);
    else
      s390x_mov(l->s, dst, reg);
  } else {
    s390x_stack(l, 1, dst, l->spill + (unsigned)l->a->spill[id] * 8, 0);
  }
}

static void s390x_result(S390xLayout *l, unsigned id, unsigned src) {
  if (l->a->reg[id] >= 0) {
    unsigned reg = (unsigned)l->a->reg[id];
    if (l->f->v[id].type == AIR_F64)
      s390x_bitcast_i2f(l->s, reg, src, 0, l->tmp);
    else
      s390x_mov(l->s, reg, src);
  } else if (l->a->spill[id] >= 0) {
    s390x_stack(l, 0, src, l->spill + (unsigned)l->a->spill[id] * 8, 0);
  }
}

static unsigned s390x_operand(S390xLayout *l, unsigned id, unsigned scratch) {
  if (l->a->reg[id] >= 0 && l->f->v[id].type != AIR_F64)
    return (unsigned)l->a->reg[id];
  s390x_read(l, id, scratch);
  return scratch;
}

static unsigned s390x_float_operand(S390xLayout *l, unsigned id, unsigned scratch) {
  int single = l->f->v[id].type == AIR_F32;
  if (!single && l->a->reg[id] >= 0) return (unsigned)l->a->reg[id];
  if (l->f->v[id].op == AIR_IMM) {
    s390x_imm(l->s, l->tmp, l->f->v[id].imm);
    s390x_bitcast_i2f(l->s, scratch, l->tmp, single, l->tmp);
  } else if (l->a->spill[id] >= 0 && !single) {
    s390x_stack(l, 1, scratch, l->spill + (unsigned)l->a->spill[id] * 8, 1);
  } else {
    s390x_read(l, id, l->tmp);
    s390x_bitcast_i2f(l->s, scratch, l->tmp, single, l->tmp);
  }
  return scratch;
}

static void s390x_float_result(S390xLayout *l, unsigned id, unsigned fsrc) {
  if (l->a->reg[id] >= 0)
    s390x_fmov(l->s, (unsigned)l->a->reg[id], fsrc);
  else if (l->a->spill[id] >= 0)
    s390x_stack(l, 0, fsrc, l->spill + (unsigned)l->a->spill[id] * 8, 1);
}

static int s390x_blob(S390xLayout *l, unsigned reg, int idx, int64_t extra) {
  AirS390xOffsets *o = l->off;
  if (o->nblob_refs == o->blob_cap) {
    unsigned cap = o->blob_cap ? o->blob_cap * 2 : 16;
    AirS390xBlobRef *refs = (AirS390xBlobRef *)realloc(o->blob_refs, cap * sizeof *refs);
    if (!refs) return 0;
    o->blob_refs = refs;
    o->blob_cap = cap;
  }
  /* larl requires a 2-byte aligned target. Keep any odd byte addend out of the
   * larl relocation and adjust afterwards with lay/aghi if needed. */
  int64_t even_extra = extra & ~1LL;
  int64_t odd_fix = extra - even_extra;
  o->blob_refs[o->nblob_refs++] = (AirS390xBlobRef){l->s->len, idx, even_extra};
  s390x_larl(l->s, reg, 0);
  if (odd_fix)
    s390x_addr(l->s, reg, reg, odd_fix, l->tmp);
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

static int s390x_callee_saved(unsigned reg) {
  return reg >= 6 && reg <= 13;
}

static void s390x_save_call_pins(S390xLayout *l, int load) {
  for (int i = 0; i < l->f->npins; i++) {
    unsigned reg = (unsigned)l->f->pin_regs[i];
    if (!s390x_callee_saved(reg))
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
      if (l->a->reg[i] >= 0 && f->v[i].type != AIR_F64) return 0;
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

static void s390x_prologue(S390xLayout *l) {
  AirS390xCode *s = l->s;
  /* Save caller-preserved r6..r15 in caller's 160-byte save area (48..120). */
  s390x_rsy(s, 0xebu, 0x24u, 6, 15, l->sp, 48); /* stmg r6,r15,48(r15) */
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
    S390xArg a = s390x_arg_loc(&used, l->f->param_f64[i]);
    if (i < 32 && (l->arg_live_mask & (1u << i))) continue;
    unsigned src_reg = a.reg;
    if (a.stack >= 0) {
      s390x_stack(l, 1, l->t0, l->size + (unsigned)a.stack, 0);
      src_reg = l->t0;
    }
    unsigned slot = l->arg_live_mask ? (unsigned)l->arg_home_slot[i] : i;
    s390x_stack(l, 0, src_reg, l->args + slot * 8, a.fp);
  }
}

static void s390x_return(S390xLayout *l) {
  s390x_rr(l->s, 0x07u, 15, l->link); /* br r14 */
}

static void s390x_epilogue_body(S390xLayout *l) {
  AirS390xCode *s = l->s;
  for (int i = 0; i < l->f->npins; i++) {
    unsigned reg = (unsigned)l->f->pin_regs[i];
    if (s390x_callee_saved(reg))
      s390x_stack(l, 1, reg, l->pins + (unsigned)i * 8, 0);
  }
  int64_t restore_disp = (int64_t)l->size + 48;
  if (s390x_disp20_ok(restore_disp)) {
    s390x_rsy(s, 0xebu, 0x04u, 6, 15, l->fp, (int32_t)restore_disp); /* lmg r6,r15,disp(r11) */
  } else {
    s390x_addr(s, l->tmp, l->fp, (int64_t)l->size, l->t0);
    s390x_rsy(s, 0xebu, 0x04u, 6, 15, l->tmp, 48); /* lmg r6,r15,48(r1) */
  }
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
    S390xArg a = s390x_arg_loc(&used, arg->is_f64);
    int single = l->f->v[arg->val].type == AIR_F32;
    if (a.fp) {
      s390x_read(l, arg->val, l->t0);
      s390x_bitcast_i2f(s, a.reg, l->t0, single, l->tmp);
    } else {
      s390x_read(l, arg->val, a.reg);
    }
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
    S390xArg a = s390x_arg_loc(&used, arg->is_f64);
    int single = l->f->v[arg->val].type == AIR_F32;
    if (a.stack >= 0) {
      s390x_read(l, arg->val, l->t0);
      if (single)
        s390x_mem(s, 0, l->t0, l->sp, (int64_t)a.stack + 4, 4, 0, 0, l->tmp);
      else
        s390x_stack(l, 0, l->t0, (unsigned)a.stack, 0);
    } else if (a.fp) {
      s390x_read(l, arg->val, l->t0);
      s390x_bitcast_i2f(s, a.reg, l->t0, single, l->tmp);
    } else {
      s390x_read(l, arg->val, a.reg);
    }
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

static void s390x_bin(AirS390xCode *s, AirOp op, unsigned dst, unsigned a, unsigned b,
                      unsigned tmp) {
  if (op == AIR_SHL) { s390x_rsy(s, 0xebu, 0x0du, dst, a, b, 0); return; }
  if (op == AIR_SHR) { s390x_rsy(s, 0xebu, 0x0cu, dst, a, b, 0); return; }
  if (op == AIR_SAR) { s390x_rsy(s, 0xebu, 0x0au, dst, a, b, 0); return; }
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
    if (b == 12 || b == 13) { s390x_mov(s, tmp, b); b = tmp; }
    s390x_ri(s, 0xa7u, 12, 0x9u, 0); /* lghi r12, 0 */
    s390x_mov(s, 13, a);
    s390x_rre(s, 0xb987u, 12, b); /* dlgr r12, b -> r12 = rem, r13 = quot */
    s390x_mov(s, dst, op == AIR_UMOD ? 12u : 13u);
    break;
  default:
    s->failed = 1;
  }
}

static int s390x_bin_imm(AirS390xCode *s, AirOp op, unsigned dst, unsigned src, uint64_t imm) {
  if (op == AIR_SHL || op == AIR_SHR || op == AIR_SAR) {
    unsigned cnt = (unsigned)(imm & 63u);
    if (!cnt) { s390x_mov(s, dst, src); return 1; }
    uint8_t op2 = op == AIR_SHL ? 0x0du : op == AIR_SHR ? 0x0cu : 0x0au;
    s390x_rsy(s, 0xebu, op2, dst, src, 0, (int32_t)cnt);
    return 1;
  }
  if (op == AIR_ADD || op == AIR_SUB) {
    int64_t si = (int64_t)(op == AIR_SUB ? (0ULL - imm) : imm);
    if (dst == src && si >= -32768 && si <= 32767) {
      s390x_ri(s, 0xa7u, dst, 0xbu, (int16_t)si); /* aghi */
      return 1;
    }
    if (dst == src && si >= INT32_MIN && si <= INT32_MAX) {
      s390x_ril(s, 0xc2u, dst, 0x8u, (uint32_t)(int32_t)si); /* agfi */
      return 1;
    }
    if (s390x_disp20_ok(si)) {
      s390x_rxy(s, 0xe3u, 0x71u, dst, 0, src, (int32_t)si); /* lay */
      return 1;
    }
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
    if (width == 8) s390x_mem(s, 1, old, addr, 0, 8, 0, 0, l->tmp);
    else s390x_mem(s, 1, old, addr, 0, 4, 0, 0, l->tmp);
    unsigned loop = s->len;
    s390x_mov(s, updated, old);
    s390x_bin(s, op, updated, updated, val, l->tmp);
    s390x_rsy(s, 0xebu, width == 8 ? 0x30u : 0x14u, old, updated, addr, 0); /* csg / csy */
    int64_t back = ((int64_t)loop - (int64_t)s->len) >> 1;
    s390x_brc(s, 6u, (int16_t)back); /* branch back if CC != 0 */
    s390x_mov(s, addr, old);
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
    s390x_mov(s, mask_r, bit);          /* preserve bit mask in r3? Wait: s390x_rmw uses r2..r5! */
    /* Save bit mask in stack scratch l->saved while s390x_rmw executes. */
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
  s390x_setcc(s, addr, 6u);              /* != 0 */
}

static int s390x_copy_small(S390xLayout *l, unsigned size) {
  AirS390xCode *s = l->s;
  unsigned dst = l->t0, src = l->t1, tmp = l->tmp;
  s390x_rre(s, 0xb921u, dst, src); /* clgr dst, src */
  unsigned fwd_br = s->len;
  s390x_brcl(s, 12u, 0); /* dst <= src -> forward copy */
  for (unsigned i = size; i-- > 0;) {
    s390x_mem(s, 1, l->r0, src, (int64_t)i, 1, 0, 0, tmp);
    s390x_mem(s, 0, l->r0, dst, (int64_t)i, 1, 0, 0, tmp);
  }
  unsigned done_br = s->len;
  s390x_brcl(s, 15u, 0);
  unsigned fwd_start = s->len;
  for (unsigned i = 0; i < size; i++) {
    s390x_mem(s, 1, l->r0, src, (int64_t)i, 1, 0, 0, tmp);
    s390x_mem(s, 0, l->r0, dst, (int64_t)i, 1, 0, 0, tmp);
  }
  return !s->failed &&
         s390x_patch_relative(s->bytes + fwd_br, (int64_t)fwd_start - fwd_br) &&
         s390x_patch_relative(s->bytes + done_br, (int64_t)s->len - done_br);
}

static int s390x_float_value(S390xLayout *l, unsigned id) {
  const AirValue *v = &l->f->v[id];
  AirS390xCode *s = l->s;
  int single = v->type == AIR_F32;
  unsigned dst = !single && l->a->reg[id] >= 0 ? (unsigned)l->a->reg[id] : l->ftmp0;
  switch (v->op) {
  case AIR_ARG:
    if (v->type == AIR_F64 && v->imm < 32 &&
        (l->arg_live_mask & (1u << v->imm)) && l->arg_live_fp[v->imm]) {
      s390x_fmov(s, dst, l->arg_live_reg[v->imm]);
      break;
    }
    return 0;
  case AIR_I2F: case AIR_BITCAST_I2F: {
    unsigned src = s390x_operand(l, v->a, l->t0);
    if (v->op == AIR_BITCAST_I2F)
      s390x_bitcast_i2f(s, dst, src, single, l->tmp);
    else
      s390x_rre(s, single ? 0xb3a4u : 0xb3a5u, dst, src); /* cegbr / cdgbr */
    break;
  }
  case AIR_U2F: {
    unsigned src = s390x_operand(l, v->a, l->t0);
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
    unsigned fb = air_arity(v->op) == 2 ? s390x_float_operand(l, v->b, l->ftmp1) : 0;
    unsigned ftmp = fa == l->ftmp0 ? l->ftmp1 : l->ftmp0;
    s390x_fp_arith(s, v->op, dst, fa, fb, single, ftmp);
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
  if (single) {
    s390x_bitcast_f2i(s, l->t0, dst, 1);
    s390x_result(l, id, l->t0);
  } else {
    s390x_float_result(l, id, dst);
  }
  return 1;
}

static int s390x_direct_value(S390xLayout *l, unsigned id) {
  const AirValue *v = &l->f->v[id];
  AirS390xCode *s = l->s;
  int fp_dst = l->a->reg[id] >= 0 && v->type == AIR_F64;
  unsigned dst = l->a->reg[id] >= 0 && !fp_dst ? (unsigned)l->a->reg[id] : l->t0;
  switch (v->op) {
  case AIR_FRAME_ADDR:
    if (l->a->spill[id] != AIR_FRAME_FOLDED)
      s390x_addr(s, dst, l->sp, (int64_t)l->frame + (int64_t)v->imm, l->tmp);
    break;
  case AIR_LOAD: case AIR_STORE: {
    const AirValue *address = &l->f->v[v->a];
    int frame = address->op == AIR_FRAME_ADDR;
    int load = v->op == AIR_LOAD;
    unsigned base = l->sp;
    if (!frame) base = s390x_operand(l, v->a, l->t0);
    int64_t off = frame ? (int64_t)l->frame + (int64_t)address->imm : 0;
    int fp = load ? fp_dst : (v->aux & 32) &&
                             l->f->v[v->b].type == AIR_F64 && l->a->reg[v->b] >= 0;
    unsigned reg = fp ? (unsigned)l->a->reg[load ? id : v->b]
                      : load ? dst : s390x_operand(l, v->b, l->t1);
    s390x_mem(s, load, reg, base, off, (unsigned)v->aux & 15u, fp, v->aux & 16, l->tmp);
    if (!load || fp) return 1;
    break;
  }
  case AIR_ARG:
    if (v->imm < 32 && (l->arg_live_mask & (1u << v->imm))) {
      if (l->arg_live_fp[v->imm])
        s390x_bitcast_f2i(s, dst, l->arg_live_reg[v->imm], 0);
      else
        s390x_mov(s, dst, l->arg_live_reg[v->imm]);
      break;
    }
    return 0;
  case AIR_COPY: case AIR_BITCAST_F2I:
    s390x_read(l, v->a, dst);
    if (v->type == AIR_F32) s390x_ext(s, dst, dst, 4, 0);
    break;
  case AIR_ADD: case AIR_SUB: case AIR_MUL: case AIR_UMULHI: case AIR_AND: case AIR_OR:
  case AIR_XOR: case AIR_SHL: case AIR_SHR: case AIR_SAR: {
    const AirValue *lhs = &l->f->v[v->a], *rhs = &l->f->v[v->b];
    if ((v->op == AIR_ADD || v->op == AIR_AND || v->op == AIR_OR || v->op == AIR_XOR ||
         v->op == AIR_MUL) &&
        lhs->op == AIR_IMM && rhs->op != AIR_IMM) {
      const AirValue *t = lhs; lhs = rhs; rhs = t;
      unsigned va = v->b, vb = v->a;
      if (rhs->op == AIR_IMM && s390x_bin_imm(s, v->op, dst, s390x_operand(l, va, l->t0), rhs->imm))
        break;
      s390x_bin(s, v->op, dst, s390x_operand(l, va, l->t0), s390x_operand(l, vb, l->t1), l->tmp);
      break;
    }
    if (rhs->op == AIR_IMM && s390x_bin_imm(s, v->op, dst, s390x_operand(l, v->a, l->t0), rhs->imm))
      break;
    s390x_bin(s, v->op, dst, s390x_operand(l, v->a, l->t0), s390x_operand(l, v->b, l->t1), l->tmp);
    break;
  }
  case AIR_ICMP: {
    AirCc cc = (AirCc)v->aux;
    const AirValue *lhs = &l->f->v[v->a], *rhs = &l->f->v[v->b];
    if (lhs->op == AIR_IMM && rhs->op != AIR_IMM && s390x_cmp_imm_ok(lhs->imm, s390x_swap_cc(cc))) {
      AirCc scc = s390x_swap_cc(cc);
      s390x_cmp_imm(s, s390x_operand(l, v->b, l->t0), lhs->imm, scc);
      s390x_setcc(s, dst, s390x_cc_mask(scc, 0));
    } else if (rhs->op == AIR_IMM && s390x_cmp_imm_ok(rhs->imm, cc)) {
      s390x_cmp_imm(s, s390x_operand(l, v->a, l->t0), rhs->imm, cc);
      s390x_setcc(s, dst, s390x_cc_mask(cc, 0));
    } else {
      s390x_cmp_regs(s, s390x_operand(l, v->a, l->t0), s390x_operand(l, v->b, l->t1), cc);
      s390x_setcc(s, dst, s390x_cc_mask(cc, 0));
    }
    break;
  }
  case AIR_ZERO: {
    unsigned src = s390x_operand(l, v->a, l->t0);
    s390x_rre(s, 0xb902u, src, src); /* ltgr */
    s390x_setcc(s, dst, 8u);         /* CC == 0 -> 1 */
    break;
  }
  case AIR_SELECT: {
    if (l->a->spill[v->a] != AIR_CMP_SELECT_FUSED) return 0;
    const AirValue *cv = &l->f->v[v->a];
    const AirValue *left = &l->f->v[cv->a], *right = &l->f->v[cv->b];
    AirCc cc = (AirCc)cv->aux;
    if (left->op == AIR_IMM && right->op != AIR_IMM &&
        s390x_cmp_imm_ok(left->imm, s390x_swap_cc(cc))) {
      cc = s390x_swap_cc(cc);
      s390x_cmp_imm(s, s390x_operand(l, cv->b, l->t0), left->imm, cc);
    } else if (right->op == AIR_IMM && s390x_cmp_imm_ok(right->imm, cc)) {
      s390x_cmp_imm(s, s390x_operand(l, cv->a, l->t0), right->imm, cc);
    } else {
      s390x_cmp_regs(s, s390x_operand(l, cv->a, l->t0),
                     s390x_operand(l, cv->b, l->t1), cc);
    }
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
  int n = air_arity(v->op);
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
    s390x_stack(l, 1, x, l->args + slot * 8, 0);
    if (v->type == AIR_F32) s390x_ext(s, x, x, 4, 0);
    break;
  }
  case AIR_VGET:
    s390x_stack(l, 1, x, l->vars + (unsigned)v->imm * 8, 0);
    break;
  case AIR_VSET:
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
    s390x_rre(s, 0xb903u, x, x); /* lcgr */
    break;
  case AIR_BNOT:
    s390x_imm(s, y, UINT64_MAX);
    s390x_rre(s, 0xb982u, x, y); /* xgr */
    break;
  case AIR_SEXT: case AIR_ZEXT:
    s390x_ext(s, x, x, (unsigned)v->aux, v->op == AIR_SEXT);
    break;
  case AIR_SDIV: case AIR_UDIV: case AIR_SMOD: case AIR_UMOD:
    s390x_rre(s, 0xb902u, y, y); /* ltgr y, y */
    s390x_brc(s, 6u, 3);         /* != 0 -> skip 2B trap (4 + 2 = 6 bytes = 3 halfwords) */
    s390x_trap(s);
    s390x_bin(s, v->op, x, x, y, l->tmp);
    break;
  case AIR_SELECT: {
    s390x_read(l, v->c, l->tmp);
    s390x_rre(s, 0xb902u, x, x); /* ltgr x, x */
    s390x_brc(s, 8u, 4);         /* == 0 -> skip lgr tmp, y (4 + 4 = 8 bytes = 4 halfwords) */
    s390x_mov(s, l->tmp, y);
    s390x_mov(s, x, l->tmp);
    break;
  }
  case AIR_FCMP: {
    int single = l->f->v[v->a].type == AIR_F32;
    unsigned fa = s390x_float_operand(l, v->a, l->ftmp0);
    unsigned fb = s390x_float_operand(l, v->b, l->ftmp1);
    s390x_rre(s, single ? 0xb309u : 0xb319u, fa, fb); /* cebr / cdbr */
    s390x_setcc(s, x, s390x_cc_mask((AirCc)v->aux, 1));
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
    /* Load 2^63 into fzero (0x4f000000 for f32, 0x43e0000000000000 for f64). */
    s390x_imm(s, l->tmp, single ? 0x4f000000ULL : 0x43e0000000000000ULL);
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
    /* Linux s390x stores the 64-bit thread pointer in access regs a0:a1. */
    s390x_rre(s, 0xb24fu, x, 0);            /* ear x, %a0 */
    s390x_rsy(s, 0xebu, 0x0du, x, x, 0, 32); /* sllg x, x, 32 */
    s390x_rre(s, 0xb24fu, x, 1);            /* ear x, %a1 */
    s390x_mem(s, 1, x, x, (int64_t)v->imm, 8, 0, 0, l->tmp);
    break;
  }
  case AIR_ATOMIC_RMW: {
    static const AirOp ops[] = {AIR_ADD, AIR_SUB, AIR_AND, AIR_OR, AIR_XOR};
    unsigned width = (unsigned)v->aux & 15u;
    unsigned op = ((unsigned)v->aux >> 4) & 15u;
    if (op >= sizeof ops / sizeof *ops) return 0;
    s390x_rmw(l, ops[op], width);
    if (width < 8) s390x_ext(s, x, x, width, v->aux & 256);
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
    static const AirOp ops[] = {AIR_AND, AIR_OR, AIR_XOR};
    s390x_read(l, v->c, 2);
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
  case AIR_MEMCPY_SMALL:
    return s390x_copy_small(l, (unsigned)v->imm);
  case AIR_MEMSET_SMALL: case AIR_MEMCMP_SMALL: {
    unsigned z = 2, w = 3;
    if (v->op == AIR_MEMSET_SMALL) s390x_imm(s, z, (unsigned)v->aux);
    if (v->op == AIR_MEMCMP_SMALL) s390x_imm(s, w, 0);
    for (unsigned i = 0; i < v->imm; i++) {
      if (v->op != AIR_MEMSET_SMALL)
        s390x_mem(s, 1, z, y, (int64_t)i, 1, 0, 0, l->tmp);
      if (v->op != AIR_MEMCMP_SMALL) {
        s390x_mem(s, 0, z, x, (int64_t)i, 1, 0, 0, l->tmp);
      } else {
        s390x_mem(s, 1, l->tmp, x, (int64_t)i, 1, 0, 0, l->r0);
        s390x_rre(s, 0xb982u, z, l->tmp);
        s390x_rre(s, 0xb981u, w, z);
      }
    }
    if (v->op != AIR_MEMCMP_SMALL) return 1;
    s390x_rre(s, 0xb902u, w, w); /* ltgr */
    s390x_setcc(s, x, 6u);
    break;
  }
  case AIR_CALL:
    if (!s390x_call(l, v)) return 0;
    if (l->f->calls[v->aux].ret_f64) s390x_bitcast_f2i(s, x, l->fp_ret, v->type == AIR_F32);
    else s390x_mov(s, x, l->int_ret);
    s390x_save_call_pins(l, 1);
    break;
  case AIR_RAW_ASM: {
    AirRawAsm *a = &l->f->asms[v->aux];
    if (a->len & 1u) { *reason = "unaligned s390x inline assembly"; return 0; }
    a->emit_off = s->len;
    s390x_append(s, a->bytes, a->len);
    return 1;
  }
  case AIR_BOUNDS_CHECK: {
    if (!l->f->bc_fail_fn) return 1;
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
  for (unsigned k = 0; k < f->nb; k++) {
    const AirBlock *b = &f->block[k];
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
          return 0;
        }
        tail_returned = 1;
        continue;
      }
      if (!a->last[i]) continue;
      if ((!keep_value_offsets && f->v[i].op == AIR_LADDR &&
           !s390x_record_label(off, s->len, (unsigned)f->v[i].aux)) ||
          !s390x_value(&l, i, reason) || s->failed) {
        s->rejected_line = (unsigned)f->v[i].line;
        return 0;
      }
    }
    off->end[k] = s->len;
    switch (b->exit) {
    case AIR_NEXT: break;
    case AIR_RET:
      if (!tail_returned) {
        s390x_read(&l, b->result, l.int_ret);
        if (f->ret_f64)
          s390x_bitcast_i2f(s, l.fp_ret, l.int_ret, f->v[b->result].type == AIR_F32, l.tmp);
        if (frameless) s390x_return(&l);
        else s390x_epilogue(&l);
      }
      break;
    case AIR_SWITCH:
      if (!s390x_emit_switch(&l, b, NULL)) return 0;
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
        const AirValue *cv = &f->v[b->result];
        const AirValue *left = &f->v[cv->a], *right = &f->v[cv->b];
        AirCc cc = (AirCc)cv->aux;
        if (left->op == AIR_IMM && right->op != AIR_IMM && s390x_cmp_imm_ok(left->imm, s390x_swap_cc(cc))) {
          cc = s390x_swap_cc(cc);
          s390x_cmp_imm(s, s390x_operand(&l, cv->b, l.t0), left->imm, cc);
        } else if (right->op == AIR_IMM && s390x_cmp_imm_ok(right->imm, cc)) {
          s390x_cmp_imm(s, s390x_operand(&l, cv->a, l.t0), right->imm, cc);
        } else {
          s390x_cmp_regs(s, s390x_operand(&l, cv->a, l.t0), s390x_operand(&l, cv->b, l.t1), cc);
        }
        mask = s390x_cc_mask(cc, 0);
      } else {
        unsigned c = s390x_operand(&l, b->result, l.t0);
        s390x_rre(s, 0xb902u, c, c); /* ltgr c, c */
        mask = 6u;
      }
      s390x_brcl(s, mask, 0);
      break;
    }
    case AIR_JMP:
      s390x_brcl(s, 15u, 0);
      break;
    case AIR_TRAP:
      s390x_trap(s);
      break;
    default:
      return 0;
    }
  }
  if (s->failed) return 0;
  for (unsigned i = 0; i < off->nlabels; i++) {
    const AirS390xLabelRef *ref = &off->labels[i];
    if (!s390x_patch_relative(s->bytes + ref->site,
                              (int64_t)off->block[ref->target] - ref->site))
      return 0;
  }
  for (unsigned k = 0; k < f->nb; k++) {
    const AirBlock *b = &f->block[k];
    if (keep_value_offsets) {
      for (unsigned i = b->start; i < b->end; i++) {
        if (a->last[i] && f->v[i].op == AIR_LADDR) {
          unsigned site = off->value[i];
          if (!s390x_patch_relative(s->bytes + site, (int64_t)off->block[f->v[i].aux] - site))
            return 0;
        }
      }
    }
    if (b->exit == AIR_JMP || b->exit == AIR_JNZ) {
      unsigned site = (k + 1 < f->nb ? off->block[k + 1] : s->len) - 6;
      if (!s390x_patch_relative(s->bytes + site, (int64_t)off->block[b->target] - site))
        return 0;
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
}

static inline int s390x_generate(const AirFunction *f, AirAllocation *a, AirS390xOffsets *off,
                                 AirS390xCode *s, const char **reason) {
  return s390x_generate_mode(f, a, off, s, reason, 0, 1);
}
