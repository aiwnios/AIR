#pragma once
#include "air/air.h"
#include "air/block_ir.h"
#include <limits.h>

/* Legalize narrow integer SSA values to canonical low bits in GPRs. The
 * target allocators continue to choose their own physical registers. */
static int narrow_int(AirType type) {
  unsigned n = air_int_width(type);
  return n && n < 64;
}

static inline int narrow_int_for(AirTarget target, AirType type) {
  unsigned n = air_int_width(type);
  return n && n < (air_target_native_i32(target) ? 32u : 64u);
}

typedef struct {
  uint64_t magnitude;
  unsigned operand, width;
  int negative, is_signed;
} AirLiteralArith;

/* Literal arithmetic runs before local folding. See through a small
 * constant expression at its use, rather than running the optimizer twice.
 * A shared budget caps the full walk, not just its maximum depth. */
static int air_integer_literal_walk(const AirFunction *f, unsigned id,
                                    unsigned width, unsigned *fuel, uint64_t *bits) {
  const AirValue *v = &f->v[id];
  if (air_int_width(v->type) != width) return 0;
  if (v->op == AIR_IMM) {
    *bits = v->imm;
    return 1;
  }
  if (!*fuel) return 0;
  --*fuel;
  uint64_t a, b;
  switch (v->op) {
  case AIR_COPY: case AIR_NEG: case AIR_BNOT:
    if (!air_integer_literal_walk(f, v->a, width, fuel, &a)) return 0;
    *bits = v->op == AIR_NEG ? UINT64_C(0) - a : v->op == AIR_BNOT ? ~a : a;
    return 1;
  case AIR_ADD: case AIR_SUB: case AIR_MUL:
  case AIR_AND: case AIR_OR: case AIR_XOR:
    if (!air_integer_literal_walk(f, v->a, width, fuel, &a) ||
        !air_integer_literal_walk(f, v->b, width, fuel, &b)) return 0;
    *bits = air_fold_bin(v->op, a, b);
    return 1;
  case AIR_ZEXT: case AIR_SEXT: {
    /* An extension observes only the low aux bytes of its operand, so it is
     * a literal whenever the operand is one: ZEXT masks, SEXT replicates the
     * top observed bit. The operand may carry its own (narrower) type. */
    if (v->aux != 1 && v->aux != 2 && v->aux != 4) return 0;
    unsigned inner = air_int_width(f->v[v->a].type);
    if (!inner || !air_integer_literal_walk(f, v->a, inner, fuel, &a)) return 0;
    unsigned nbits = (unsigned)v->aux * 8u;
    uint64_t mask = nbits == 64 ? UINT64_MAX : ((UINT64_C(1) << nbits) - 1);
    a &= mask;
    if (v->op == AIR_SEXT && nbits < 64 && ((a >> (nbits - 1)) & 1))
      a |= ~mask;
    *bits = a;
    return 1;
  }
  default:
    return 0;
  }
}

/* True when the literal expression contains an extension. Used to keep the
 * reciprocal expansion (multiply/shift, larger code) from newly firing on
 * divisors that only became visible through ZEXT/SEXT: power-of-two
 * divisors are the proven strict win and stay enabled. */
static int air_literal_has_extension(const AirFunction *f, unsigned id,
                                     unsigned fuel) {
  const AirValue *v = &f->v[id];
  if (v->op == AIR_ZEXT || v->op == AIR_SEXT) return 1;
  if (!fuel) return 0;
  switch (v->op) {
  case AIR_COPY: case AIR_NEG: case AIR_BNOT:
    return air_literal_has_extension(f, v->a, fuel - 1);
  case AIR_ADD: case AIR_SUB: case AIR_MUL:
  case AIR_AND: case AIR_OR: case AIR_XOR:
    return air_literal_has_extension(f, v->a, fuel - 1) ||
           air_literal_has_extension(f, v->b, fuel - 1);
  default:
    return 0;
  }
}

static inline int air_integer_literal(const AirFunction *f, unsigned id,
                                      uint64_t *bits) {
  const AirValue *v = &f->v[id];
  unsigned width = air_int_width(v->type);
  if (!width) return 0;
  if (v->op == AIR_IMM) *bits = v->imm;
  else {
    switch (v->op) {
    case AIR_COPY: case AIR_NEG: case AIR_BNOT:
    case AIR_ADD: case AIR_SUB: case AIR_MUL:
    case AIR_AND: case AIR_OR: case AIR_XOR:
    case AIR_ZEXT: case AIR_SEXT: break;
    default: return 0;
    }
    unsigned fuel = 6;
    if (!air_integer_literal_walk(f, id, width, &fuel, bits)) return 0;
  }
  *bits &= air_width_mask(width);
  return 1;
}

/* Multiplication is already cheap, so don't walk its operand trees on
 * the common scan. Keep the existing immediate/negated-immediate case. */
static inline int air_simple_mul_literal(const AirFunction *f, unsigned id,
                                         unsigned width, uint64_t *bits) {
  const AirValue *v = &f->v[id];
  if (v->op == AIR_IMM) *bits = v->imm;
  else if (v->op == AIR_NEG && f->v[v->a].op == AIR_IMM &&
           air_int_width(f->v[v->a].type) == width)
    *bits = UINT64_C(0) - f->v[v->a].imm;
  else return 0;
  *bits &= air_width_mask(width);
  return 1;
}

static int air_match_arithmetic(const AirFunction *f, const AirValue *v,
                                AirLiteralArith *out) {
  switch (v->op) {
  case AIR_MUL: case AIR_UDIV: case AIR_UMOD: case AIR_SDIV: case AIR_SMOD:
    break;
  default: return 0;
  }
  unsigned width=air_int_width(v->type);
  if (!width || air_int_width(f->v[v->a].type)!=width ||
      air_int_width(f->v[v->b].type)!=width) return 0;
  uint64_t d;
  unsigned x=v->a;
  int signed_op=v->op==AIR_SDIV || v->op==AIR_SMOD;
  if (v->op==AIR_MUL) {
    if (!air_simple_mul_literal(f,v->b,width,&d)) {
      if (!air_simple_mul_literal(f,v->a,width,&d)) return 0;
      x=v->b;
    }
    unsigned shift;
    if (!air_is_pow2(d,&shift) || !shift) return 0;
  } else if (!air_integer_literal(f,v->b,&d)) {
    return 0;
  } else if (!d || (signed_op && d==air_width_mask(width))) {
    return 0; /* Preserve existing zero and signed MIN/-1 behavior. */
  } else {
    unsigned shift;
    if (air_literal_has_extension(f,v->b,6) && !air_is_pow2(d,&shift))
      return 0; /* Keep the native divide; see air_literal_has_extension. */
  }
  int negative=signed_op && (d>>(width-1));
  if (negative) d=(UINT64_C(0)-d)&air_width_mask(width);
  *out=(AirLiteralArith){d,x,width,negative,signed_op};
  return 1;
}

/* Return the remainder expression tested by EQ/NE, or NULL. */
static const AirValue *air_match_divisibility(const AirFunction *f,
                                               const AirValue *v,
                                               AirLiteralArith *out) {
  if (v->op!=AIR_ICMP || (v->aux!=AIR_CC_EQ && v->aux!=AIR_CC_NE))
    return NULL;
  const AirValue *rem=&f->v[v->a];
  unsigned zero=v->b;
  if (rem->op!=AIR_UMOD && rem->op!=AIR_SMOD) {
    rem=&f->v[v->b];
    zero=v->a;
  }
  uint64_t z;
  if ((rem->op!=AIR_UMOD && rem->op!=AIR_SMOD) ||
      !air_integer_literal(f,zero,&z) || z ||
      !air_match_arithmetic(f,rem,out) || !(out->magnitude&1u))
    return NULL;
  return rem;
}

static int air_has_narrow_integers_for(AirTarget target, const AirFunction *f) {
  for (unsigned i=0;i<f->nv;i++) if (narrow_int_for(target, f->v[i].type)) return 1;
  for (unsigned i=0;i<f->nvars;i++) if (narrow_int_for(target, f->vars[i].type)) return 1;
  return 0;
}

static int air_has_narrow_integers(const AirFunction *f) {
  for (unsigned i=0;i<f->nv;i++) if (narrow_int(f->v[i].type)) return 1;
  for (unsigned i=0;i<f->nvars;i++) if (narrow_int(f->vars[i].type)) return 1;
  return 0;
}

static int air_needs_integer_lowering_for(AirTarget target, const AirFunction *f) {
  for (unsigned i=0;i<f->nv;i++) {
    AirLiteralArith lit;
    if (narrow_int_for(target, f->v[i].type) || air_match_arithmetic(f,&f->v[i],&lit))
      return 1;
  }
  for (unsigned i=0;i<f->nvars;i++) if (narrow_int_for(target, f->vars[i].type)) return 1;
  return 0;
}

static int air_needs_integer_lowering(const AirFunction *f) {
  for (unsigned i=0;i<f->nv;i++) {
    AirLiteralArith lit;
    if (narrow_int(f->v[i].type) || air_match_arithmetic(f,&f->v[i],&lit))
      return 1;
  }
  for (unsigned i=0;i<f->nvars;i++) if (narrow_int(f->vars[i].type)) return 1;
  return 0;
}

static unsigned narrow_emit(AirFunction *w, AirValue v) {
  if (w->nv == w->vcap) {
    unsigned next = w->vcap < AIR_MAX_VALUES/2 ? 2*w->vcap : AIR_MAX_VALUES;
    if (next == w->vcap) return UINT_MAX;
    AirValue *p = realloc(w->v,next*sizeof *p);
    if (!p) return UINT_MAX;
    w->v=p;
    w->vcap=next;
  }
  w->v[w->nv]=v;
  return w->nv++;
}

static unsigned narrow_ext(AirFunction *w, unsigned id, AirType t, int sign) {
  if (id == UINT_MAX || !narrow_int(t)) return id;
  return narrow_emit(w,(AirValue){.op=sign?AIR_SEXT:AIR_ZEXT,.type=AIR_U64,
                                 .a=id,.aux=(int)(air_int_width(t)/8)});
}

static unsigned narrow_imm(AirFunction *w, uint64_t n) {
  return narrow_emit(w,(AirValue){.op=AIR_IMM,.type=AIR_U64,.imm=n});
}

static unsigned narrow_bin(AirFunction *w, AirOp op, unsigned a, unsigned b) {
  if (a==UINT_MAX || b==UINT_MAX) return UINT_MAX;
  return narrow_emit(w,(AirValue){.op=op,.type=AIR_U64,.a=a,.b=b});
}

static unsigned air_word_unary(AirFunction *w, AirOp op, unsigned x) {
  if (x==UINT_MAX) return x;
  return narrow_emit(w,(AirValue){.op=op,.type=AIR_U64,.a=x});
}

static unsigned air_word_cmp(AirFunction *w, AirCc cc, unsigned a, unsigned b) {
  if (a==UINT_MAX || b==UINT_MAX) return UINT_MAX;
  return narrow_emit(w,(AirValue){.op=AIR_ICMP,.type=AIR_BOOL,.a=a,.b=b,.aux=cc});
}

static unsigned air_word_apply_sign(AirFunction *w, unsigned x, unsigned sign) {
  return narrow_bin(w,AIR_SUB,narrow_bin(w,AIR_XOR,x,sign),sign);
}

static unsigned air_expand_divisibility(AirFunction *w, const AirLiteralArith *lit,
                                         unsigned x, AirCc cc) {
  unsigned width=lit->width;
  if (x!=UINT_MAX && air_int_width(w->v[x].type)<64)
    x=narrow_emit(w,(AirValue){.op=AIR_ZEXT,.type=AIR_U64,.a=x,
                               .aux=(int)(air_int_width(w->v[x].type)/8)});
  uint64_t d=lit->magnitude, mask=air_width_mask(width);
  uint64_t high=UINT64_C(1)<<(width-1);
  uint64_t inv=1;
  for (unsigned bits=1;bits<width;bits*=2) inv*=2-d*inv;
  /* Multiplication by the inverse permutes all width-bit residues. The
   * multiples map to a contiguous interval, after biasing signed quotients. */
  uint64_t bias=lit->is_signed ? high/d : 0;
  uint64_t limit=(lit->is_signed ? (high-1)/d : mask/d)+bias;
  unsigned prod=narrow_bin(w,AIR_MUL,x,narrow_imm(w,inv&mask));
  if (bias) prod=narrow_bin(w,AIR_ADD,prod,narrow_imm(w,bias));
  if (width<64) prod=narrow_bin(w,AIR_AND,prod,narrow_imm(w,mask));
  return air_word_cmp(w,cc==AIR_CC_EQ ? AIR_CC_ULE : AIR_CC_UGT,
                      prod,narrow_imm(w,limit));
}

/* The same quotient estimate, residual and correction bit serve both / and %.
 * Cache only the most recent reciprocal expansion in the current block. The
 * short window bounds additional live ranges; there is no search or planner. */
typedef struct {
  unsigned position_plus_one;
  AirLiteralArith key;
  unsigned estimate, divisor, residual, correction, sign;
} AirReciprocalMemo;

/* For x < 2^32 and B=2^(32+s), m=ceil(B/d):
 *   x*m/B = x/d + x*(m*d-B)/(d*B).
 * If m*d-B <= 2^s, the added term is strictly less than 1/d, so
 * floor(x*m/B) is exact. A non-power d in (2^s,2^(s+1)) gives m
 * at most 2^32; x*m fits in one unsigned word. Decline otherwise. */
static int air_x64_extended_u32_magic(AirTarget target, const AirFunction *f,
                                      const AirLiteralArith *lit,
                                      uint64_t *multiplier, unsigned *shift) {
  if ((target!=AIR_TARGET_X64_SYSV && target!=AIR_TARGET_X64_WIN64) ||
      lit->is_signed || (lit->width!=64 && lit->width!=32) || lit->magnitude<3 ||
      lit->magnitude>UINT32_MAX) return 0;
  if (lit->width == 64) {
    const AirValue *x=&f->v[lit->operand];
    if (x->op!=AIR_ZEXT || x->aux!=4 || air_int_width(x->type)!=64 ||
        air_int_width(f->v[x->a].type)!=64) return 0;
  }
  uint64_t d=lit->magnitude, bound=1;
  unsigned k=32;
  while ((bound<<1)<=d) { bound<<=1; k++; }
  if (bound==d) return 0;
  uint64_t B=bound<<32, m=(B-1)/d+1;
  if (m*d-B>bound) return 0;
  *multiplier=m; *shift=k;
  return 1;
}

static unsigned air_expand_arithmetic(AirTarget target, const AirFunction *f,
                                       const AirValue *v, AirFunction *w,
                                       const AirLiteralArith *lit,
                                       unsigned x, unsigned original_rhs,
                                       unsigned position, AirReciprocalMemo *memo) {
  unsigned width=lit->width, shift;
  uint64_t d=lit->magnitude;
  int rem=v->op==AIR_SMOD || v->op==AIR_UMOD;
  int power=air_is_pow2(d,&shift);
  int native32 = air_target_native_i32(target) && width == 32u &&
                 x != UINT_MAX && air_int_width(w->v[x].type) == 32u;
  if (v->op==AIR_MUL) {
    if (native32) {
      unsigned sh=narrow_emit(w,(AirValue){.op=AIR_IMM,.type=v->type,.imm=shift});
      return sh==UINT_MAX ? UINT_MAX
          : narrow_emit(w,(AirValue){.op=AIR_SHL,.type=v->type,.a=x,.b=sh});
    }
    return narrow_bin(w,AIR_SHL,x,narrow_imm(w,shift));
  }
  if (d==1) {
    if (rem) return native32 ? narrow_emit(w,(AirValue){.op=AIR_IMM,.type=v->type,.imm=0})
                             : narrow_imm(w,0);
    return x;
  }
  uint64_t literal;
  if (air_integer_literal(f,lit->operand,&literal)) {
    uint64_t high=UINT64_C(1)<<(width-1), mask=air_width_mask(width);
    int neg=lit->is_signed && (literal&high);
    if (neg) literal=(UINT64_C(0)-literal)&mask;
    uint64_t result=rem ? literal%d : literal/d;
    if (neg ^ (!rem && lit->negative)) result=UINT64_C(0)-result;
    return native32 ? narrow_emit(w,(AirValue){.op=AIR_IMM,.type=v->type,.imm=result&mask})
                    : narrow_imm(w,result & mask);
  }
  unsigned q;
  if (power) {
    if (!lit->is_signed) {
      if (native32) {
        unsigned c=narrow_emit(w,(AirValue){.op=AIR_IMM,.type=v->type,.imm=rem?d-1:shift});
        return c==UINT_MAX ? UINT_MAX
            : narrow_emit(w,(AirValue){.op=rem?AIR_AND:AIR_SHR,.type=v->type,.a=x,.b=c});
      }
      return narrow_bin(w,rem?AIR_AND:AIR_SHR,x,narrow_imm(w,rem?d-1:shift));
    }
    x=narrow_ext(w,x,f->v[lit->operand].type,1);
    /* Bias negatives so the shift rounds toward zero. */
    unsigned sign=narrow_bin(w,AIR_SAR,x,narrow_imm(w,63));
    unsigned bias=narrow_bin(w,AIR_AND,sign,narrow_imm(w,d-1));
    unsigned k=narrow_imm(w,shift);
    q=narrow_bin(w,AIR_SAR,narrow_bin(w,AIR_ADD,x,bias),k);
    if (rem) return narrow_bin(w,AIR_SUB,x,narrow_bin(w,AIR_SHL,q,k));
    return lit->negative ? air_word_unary(w,AIR_NEG,q) : q;
  }
  if (native32 && !lit->is_signed)
    x=narrow_emit(w,(AirValue){.op=AIR_ZEXT,.type=AIR_U64,.a=x,.aux=4});
  unsigned pos=memo->position_plus_one;
  /* abs(-d) and abs(d) have the same expansion; only the last sign
   * adjustment of the quotient differs. Never share signed and unsigned. */
  int hit=pos && position-(pos-1)<=6 && memo->key.operand==lit->operand &&
          memo->key.width==width && memo->key.magnitude==d &&
          memo->key.is_signed==lit->is_signed;
  uint64_t mult;
  unsigned k;
  if (air_x64_extended_u32_magic(target,f,lit,&mult,&k)) {
    if (!hit) {
      unsigned prod=narrow_bin(w,AIR_MUL,x,narrow_imm(w,mult));
      q=narrow_bin(w,AIR_SHR,prod,narrow_imm(w,k));
      *memo=(AirReciprocalMemo){.position_plus_one=position+1,.key=*lit,
                                .estimate=q,.residual=UINT_MAX};
    } else q=memo->estimate;
    if (!rem) return q;
    if (memo->residual==UINT_MAX)
      memo->residual=narrow_bin(w,AIR_SUB,x,narrow_bin(w,AIR_MUL,q,narrow_imm(w,d)));
    return memo->residual;
  }
  unsigned sign, divisor, r, ge;
  if (hit) {
    q=memo->estimate; sign=memo->sign; divisor=memo->divisor;
    r=memo->residual; ge=memo->correction;
  } else {
    /* Keep RV64's native small-immediate remainder unless a reciprocal
     * has already been computed for its neighboring quotient. */
    if (target==AIR_TARGET_RV64 && v->op==AIR_SMOD && width==64 && d<2048)
      return narrow_bin(w,v->op,x,original_rhs);
    unsigned n=x;
    sign=0;
    if (lit->is_signed) {
      x=narrow_ext(w,x,f->v[lit->operand].type,1);
      sign=narrow_bin(w,AIR_SAR,x,narrow_imm(w,63));
      n=air_word_apply_sign(w,x,sign);
    }
    /* floor(2^width/d) yields a quotient at most one too small. Narrow
     * words fit their full product in 64 bits, so they don't need UMULHI. */
    uint64_t max=air_width_mask(width);
    uint64_t recip=max/d+(max%d==d-1);
    unsigned m=narrow_imm(w,recip);
    if (width == 64) {
      q = narrow_bin(w, AIR_UMULHI, n, m);
    } else {
      unsigned prod = narrow_bin(w, AIR_MUL, n, m);
      unsigned shift = narrow_imm(w, width);
      q = narrow_bin(w, AIR_SHR, prod, shift);
    }
    divisor=narrow_imm(w,d);
    r=narrow_bin(w,AIR_SUB,n,narrow_bin(w,AIR_MUL,q,divisor));
    ge=air_word_cmp(w,AIR_CC_UGE,r,divisor);
    *memo=(AirReciprocalMemo){position+1,*lit,q,divisor,r,ge,sign};
  }
  if (rem) {
    unsigned sub=narrow_bin(w,AIR_SUB,r,divisor);
    if (ge==UINT_MAX || sub==UINT_MAX) return UINT_MAX;
    q=narrow_emit(w,(AirValue){.op=AIR_SELECT,.type=AIR_U64,.a=ge,.b=sub,.c=r});
  } else {
    q=narrow_bin(w,AIR_ADD,q,ge);
    if (lit->negative) sign=air_word_unary(w,AIR_BNOT,sign);
  }
  return lit->is_signed ? air_word_apply_sign(w,q,sign) : q;
}

/* The map holds canonical low bits for every narrow result. Some word
 * operations cannot set a bit beyond their inputs, so avoid manufacturing
 * a redundant ZEXT just to remove it later. SHR takes its bound from
 * the value, not the shift count. Nothing here removes a divide/trap. */
static inline int air_result_fits_narrow(AirOp op, AirType dst, AirType a,
                                         AirType b, AirType c) {
  unsigned n=air_int_width(dst), x=air_int_width(a), y=air_int_width(b);
  switch (op) {
  case AIR_ZERO: case AIR_ICMP: case AIR_FCMP: return 1;
  case AIR_AND: return (x && x<=n) || (y && y<=n);
  case AIR_OR: case AIR_XOR: return x && x<=n && y && y<=n;
  case AIR_SHR: case AIR_UDIV: return x && x<=n;
  case AIR_UMOD: return (x && x<=n) || (y && y<=n);
  case AIR_SELECT: return y && y<=n && air_int_width(c) && air_int_width(c)<=n;
  default: return 0;
  }
}

static unsigned abi_extend(AirFunction *w, unsigned id, AirType t, AirTarget target) {
  if (!narrow_int_for(target, t)) return id;
  /* RV64 psABI widens u32 to 32, then sign extends it to XLEN. */
  int sign=air_int_signed(t) || (target == AIR_TARGET_RV64 && air_int_width(t)==32);
  return sign ? narrow_ext(w,id,t,1) : id;
}

static void air_free_integer_copy(AirFunction *w) {
  free(w->v); free(w->block); free(w->vars); free(w->calls); free(w->call_args);
  free(w->edge_arg_off); free(w->edge_args); free(w->block_lines);
}

enum { AIR_REM_PREDICATE = 1u, AIR_REM_VALUE = 2u };

static inline int air_is_rem(AirOp op) { return op == AIR_UMOD || op == AIR_SMOD; }

static inline void air_note_rem_value(const AirFunction *f, unsigned *uses, unsigned id) {
  if (air_is_rem(f->v[id].op)) uses[id] |= AIR_REM_VALUE;
}

/* The inverse-multiply predicate consumes the dividend directly. If all uses
 * take that path, building a remainder first only gives DCE work to undo.
 * Reuse the not-yet-written remap buffer for the two use flags. */
static void air_plan_remainder_uses(const AirFunction *f, unsigned *uses) {
  for (unsigned i = 0; i < f->nv; i++) {
    const AirValue *v = &f->v[i];
    AirLiteralArith lit;
    if (v->op == AIR_ICMP) {
      const AirValue *rem = air_match_divisibility(f, v, &lit);
      if (rem) {
        uses[rem - f->v] |= AIR_REM_PREDICATE;
        continue;
      }
    }
    if (v->op == AIR_CALL) {
      const AirCall *call = &f->calls[v->aux];
      if (!call->is_short) air_note_rem_value(f, uses, v->a);
      if (call->has_vargc_val) air_note_rem_value(f, uses, call->vargc_val);
      for (unsigned j = 0; j < call->nargs; j++)
        air_note_rem_value(f, uses, f->call_args[call->arg_start + j].val);
      continue;
    }
    int arity = air_mode_arity(v->op, v->aux);
    if (arity >= 1) air_note_rem_value(f, uses, v->a);
    if (arity >= 2) air_note_rem_value(f, uses, v->b);
    if (arity == 3) air_note_rem_value(f, uses, v->c);
  }
  for (unsigned k = 0; k < f->nb; k++) {
    const AirBlock *b = &f->block[k];
    if (air_exit_has_value(b->exit))
      air_note_rem_value(f, uses, b->result);
  }
}

/* Narrow the result of a modular op only when its sole observer is an
 * ordinary integer store which discards the high bits. Keep promoted
 * widths on returned, compared, divided, shifted, passed, and reused
 * expressions. These are value widths, not changes to memory accesses. */
static inline AirType air_store_integer_width(int aux) {
  switch (aux) {
  case 1: return AIR_U8;
  case 2: return AIR_U16;
  case 4: return AIR_U32;
  default: return AIR_I64;
  }
}
static inline int air_narrow_store_candidate(const AirFunction *f,
                                               const AirValue *v) {
  if (v->op!=AIR_STORE || air_store_integer_width(v->aux)==AIR_I64) return 0;
  const AirValue *value=&f->v[v->b];
  if (value->type!=AIR_I64 && value->type!=AIR_U64) return 0;
  switch (value->op) {
  case AIR_ADD: case AIR_SUB: case AIR_MUL:
  case AIR_AND: case AIR_OR: case AIR_XOR: return 1;
  default: return 0;
  }
}
/* Precondition: air_valid(f). The allocation is best-effort; failing to
 * find/prove a narrow value leaves the input unchanged. */
static unsigned air_narrow_store_values(AirFunction *f) {
  if (f->nasms || f->npins) return 0;
  unsigned hit=0;
  while (hit<f->nv && !air_narrow_store_candidate(f,&f->v[hit])) hit++;
  if (hit==f->nv) return 0;
  uint8_t *demand=calloc(f->nv,1);
  if (!demand) return 0;
  for (unsigned i=0;i<f->nv;i++) {
    const AirValue *v=&f->v[i];
    int arity=air_mode_arity(v->op, v->aux);
    if (arity>=1) demand[v->a]=UINT8_MAX;
    if (arity>=2) {
      if (!demand[v->b] && air_narrow_store_candidate(f,v))
        demand[v->b]=(uint8_t)v->aux;
      else demand[v->b]=UINT8_MAX;
    }
    if (arity==3) demand[v->c]=UINT8_MAX;
    if (v->op==AIR_CALL) {
      const AirCall *call=&f->calls[v->aux];
      if (!call->is_short) demand[v->a]=UINT8_MAX;
      if (call->has_vargc_val) demand[call->vargc_val]=UINT8_MAX;
      for (unsigned j=0;j<call->nargs;j++)
        demand[f->call_args[call->arg_start+j].val]=UINT8_MAX;
    }
  }
  for (unsigned k=0;k<f->nb;k++)
    if (air_exit_has_value(f->block[k].exit)) demand[f->block[k].result]=UINT8_MAX;
  unsigned changed=0;
  for (unsigned i=0;i<f->nv;i++) {
    AirType t=air_store_integer_width(demand[i]);
    if (t!=AIR_I64) { f->v[i].type=t; changed++; }
  }
  free(demand);
  return changed;
}

static int air_lower_integer_copy(AirTarget target, const AirFunction *f, AirFunction *w) {
  *w=*f;
  w->nv=0;
  w->ncalls=0;
  w->ncall_args=0;
  w->v=NULL;
  w->vcap=0;
  w->edge_arg_off=NULL; w->edge_args=NULL; w->edge_cap=0; w->edge_arg_cap=0;
  w->block_lines=NULL; w->block_line_cap=0;
  w->block=malloc(f->nb*sizeof *w->block);
  w->bcap=f->nb;
  if (f->block_lines && f->nb) {
    w->block_lines=(int *)calloc(f->nb, sizeof(int));
    if (!w->block_lines) return 0;
    unsigned cn = f->block_line_cap && f->block_line_cap < f->nb ? f->block_line_cap : f->nb;
    memcpy(w->block_lines, f->block_lines, (size_t)cn * sizeof(int));
    w->block_line_cap = f->nb;
  }
  if (f->ssa_mode && f->edge_arg_off && f->nedges) {
    w->edge_arg_off=(uint32_t *)malloc(((size_t)f->nedges+1u)*sizeof(uint32_t));
    w->edge_args=(uint32_t *)malloc((f->nedge_args ? f->nedge_args : 1u)*sizeof(uint32_t));
    if (!w->edge_arg_off || !w->edge_args) return 0;
    memcpy(w->edge_arg_off, f->edge_arg_off, ((size_t)f->nedges+1u)*sizeof(uint32_t));
    w->edge_cap = f->nedges + 1u;
    w->edge_arg_cap = f->nedge_args ? f->nedge_args : 1u;
  }
  w->vars=f->nvars ? malloc(f->nvars*sizeof *w->vars) : NULL;
  w->varcap=f->nvars;
  unsigned ca=0, calls=0, extra=0;
  int predicate_only_plan = 0;
  for (unsigned i=0;i<f->nv;i++) {
    const AirValue *v = &f->v[i];
    /* Pre-size w->v from legalization headroom during this existing scan so
     * narrow_emit() avoids repeated geometric reallocs on narrow/div heavy IR. */
    if (narrow_int_for(target, v->type)) extra += 1;
    if (v->op == AIR_SDIV || v->op == AIR_SMOD ||
        v->op == AIR_UDIV || v->op == AIR_UMOD) {
      extra += 14;
    } else if (v->op == AIR_ICMP || v->op == AIR_SAR ||
               v->op == AIR_I2F || v->op == AIR_COPY || v->op == AIR_VSET) {
      int ar = air_mode_arity(v->op, v->aux);
      if (ar >= 1 && narrow_int_for(target, f->v[v->a].type)) extra += 1;
      if (ar >= 2 && narrow_int_for(target, f->v[v->b].type)) extra += 1;
    }
    if (!predicate_only_plan && v->op == AIR_ICMP &&
        (air_is_rem(f->v[v->a].op) || air_is_rem(f->v[v->b].op))) {
      AirLiteralArith lit;
      predicate_only_plan = air_match_divisibility(f, v, &lit) != NULL;
    }
    if (f->v[i].op != AIR_CALL) continue;
    unsigned n=f->calls[f->v[i].aux].nargs;
    if (n>AIR_MAX_VALUES-ca) {
      w->calls=NULL; w->call_args=NULL;
      return 0;
    }
    ca+=n; calls++;
  }
  unsigned tail_extra = ca > AIR_MAX_VALUES - f->nb ? AIR_MAX_VALUES : ca + f->nb;
  if (extra > AIR_MAX_VALUES - tail_extra) extra = AIR_MAX_VALUES;
  else extra += tail_extra;
  w->vcap = f->nv > AIR_MAX_VALUES - extra ? AIR_MAX_VALUES : f->nv + extra;
  if (w->vcap < 64) w->vcap = 64;
  w->v = malloc(w->vcap * sizeof *w->v);
  w->calls=calls ? malloc(calls*sizeof *w->calls) : NULL;
  w->call_args=ca ? malloc(ca*sizeof *w->call_args) : NULL;
  w->callcap=calls; w->call_argcap=ca;
  /* Definitions are remapped before use, so only the predicate-use
     planner needs an initialized map. Empty metadata needs no allocation. */
  size_t map_count=f->nv ? f->nv : 1u;
  unsigned *map=predicate_only_plan ? calloc(map_count,sizeof *map)
                                   : malloc(map_count*sizeof *map);
  int ok=0;
  if (!map || !w->v || !w->block || (f->nvars && !w->vars) ||
      (calls && !w->calls) || (ca && !w->call_args)) goto done;
  if (predicate_only_plan) air_plan_remainder_uses(f, map);
  for (unsigned i=0;i<f->nvars;i++) {
    w->vars[i]=f->vars[i];
    if (narrow_int_for(target, w->vars[i].type)) w->vars[i].type=AIR_U64;
  }
  for (unsigned k=0;k<f->nb;k++) {
    const AirBlock *b=&f->block[k];
    AirBlock *dest=&w->block[k];
    *dest=*b;
    unsigned ps=air_block_param_start(b);
    dest->param_start=w->nv;
    for (unsigned i=ps;i<b->start;i++) {
      AirValue pv=f->v[i];
      if (narrow_int_for(target, pv.type)) pv.type=AIR_U64;
      unsigned pid=narrow_emit(w, pv);
      if (pid==UINT_MAX) goto done;
      map[i]=pid;
    }
    dest->start=w->nv;
    AirReciprocalMemo reciprocal={0}; /* Definitions are block-local. */
    for (unsigned i=b->start;i<b->end;i++) {
      AirValue v=f->v[i];
      if (predicate_only_plan && map[i] == AIR_REM_PREDICATE) {
        map[i] = UINT_MAX;
        continue;
      }
      AirType type=v.type;
      int arity=air_mode_arity(v.op, v.aux);
      AirType a=arity>=1 ? f->v[v.a].type : AIR_U64;
      AirType btype=arity>=2 ? f->v[v.b].type : AIR_U64;
      /* Cancel before widening injects masks between a narrow compare and
       * its producers. Equality uses the low bits regardless of signedness. */
      if (v.op==AIR_ICMP && narrow_int_for(target, a)) {
        unsigned x,y;
        if (air_local_equal_inputs(f,&v,&x,&y)) { v.a=x; v.b=y; }
      }
      if (arity>=1) v.a=map[v.a];
      if (arity>=2) v.b=map[v.b];
      if (arity==3) v.c=map[v.c];
      if (narrow_int_for(target, type)) v.type=AIR_U64;
      AirLiteralArith lit;
      unsigned id;
      if (air_match_divisibility(f,&f->v[i],&lit)) {
        id=air_expand_divisibility(w,&lit,map[lit.operand],(AirCc)v.aux);
        if (id==UINT_MAX) goto done;
        w->v[id].line=v.line;
        map[i]=id;
        continue;
      }
      if (air_match_arithmetic(f,&f->v[i],&lit)) {
        id=air_expand_arithmetic(target,f,&f->v[i],w,&lit,map[lit.operand],v.b,i,&reciprocal);
        if (id==UINT_MAX) goto done;
        /* An identity may reuse an earlier definition; retain its line. */
        if (id!=map[lit.operand]) w->v[id].line=v.line;
        if (narrow_int_for(target, type))
          map[i]=narrow_ext(w,id,type,0);
        else if (air_int_width(type)==32 && air_int_width(w->v[id].type)==64)
          map[i]=narrow_emit(w,(AirValue){.op=AIR_COPY,.type=type,.a=id,.line=v.line});
        else
          map[i]=id;
        if (map[i]==UINT_MAX) goto done;
        continue;
      }
      switch (v.op) {
      case AIR_IMM:
        if (narrow_int(type)) v.imm &= (UINT64_C(1)<<air_int_width(type))-1;
        break;
      case AIR_COPY:
        if (narrow_int_for(target, a) && air_int_signed(a) && air_int_width(type)>air_int_width(a))
          v.a=narrow_ext(w,v.a,a,1);
        break;
      case AIR_SDIV: case AIR_SMOD:
        if (narrow_int_for(target, a)) v.a=narrow_ext(w,v.a,a,1);
        if (narrow_int_for(target, btype)) v.b=narrow_ext(w,v.b,btype,1);
        break;
      case AIR_SAR: case AIR_I2F:
        if (narrow_int_for(target, a)) v.a=narrow_ext(w,v.a,a,1);
        break;
      case AIR_ICMP:
        if (v.aux>=AIR_CC_SLT && v.aux<=AIR_CC_SGE) {
          if (narrow_int_for(target, a)) v.a=narrow_ext(w,v.a,a,1);
          if (narrow_int_for(target, btype)) v.b=narrow_ext(w,v.b,btype,1);
        }
        break;
      case AIR_STORE: {
        /* The narrow store already truncates. Do not materialize an
         * extension even for a reused input, if the store sees only bits
         * below the extension's source width. */
        if (v.b!=UINT_MAX && air_store_integer_width(v.aux)!=AIR_I64) {
          const AirValue *src=&w->v[v.b];
          if ((src->op==AIR_ZEXT || src->op==AIR_SEXT) &&
              air_store_integer_width(src->aux)!=AIR_I64 && src->aux>=v.aux)
            v.b=src->a;
        }
        break;
      }
      case AIR_VSET: {
        AirType slot=f->vars[v.imm].type;
        if (narrow_int_for(target, slot)) v.a=narrow_ext(w,v.a,slot,0);
        break;
      }
      case AIR_CALL: {
        AirCall spec=f->calls[v.aux];
        unsigned start=spec.arg_start;
        spec.arg_start=w->ncall_args;
        for (unsigned j=0;j<spec.nargs;j++) {
          AirCallArg arg=f->call_args[start+j];
          arg.val=abi_extend(w,map[arg.val],f->v[arg.val].type,target);
          if (arg.val==UINT_MAX) goto done;
          w->call_args[w->ncall_args++]=arg;
        }
        if (!spec.is_short) v.a=map[v.a];
        if (spec.has_vargc_val) spec.vargc_val=map[spec.vargc_val];
        v.aux=(int)w->ncalls;
        w->calls[w->ncalls++]=spec;
        break;
      }
      default: break;
      }
      if (v.a==UINT_MAX || v.b==UINT_MAX || v.c==UINT_MAX) goto done;
      id=narrow_emit(w,v);
      if (narrow_int_for(target, type) && v.op!=AIR_IMM && v.op!=AIR_VSET &&
          !air_result_fits_narrow(v.op,type,a,btype,
                                  arity==3?f->v[f->v[i].c].type:AIR_U64))
        id=narrow_ext(w,id,type,0);
      if (id==UINT_MAX) goto done;
      map[i]=id;
    }
    if (air_exit_has_value(b->exit)) {
      dest->result=map[b->result];
      if (b->exit==AIR_RET)
        dest->result=abi_extend(w,dest->result,f->v[b->result].type,target);
      if (dest->result==UINT_MAX) goto done;
    }
    dest->end=w->nv;
  }
  if (w->ssa_mode && w->edge_args && f->edge_args) {
    for (uint32_t a=0; a<f->nedge_args; a++) {
      uint32_t ov = f->edge_args[a];
      if (ov == UINT32_MAX) w->edge_args[a] = UINT32_MAX;
      else if (ov < f->nv) w->edge_args[a] = map[ov];
      else goto done;
    }
  }
  ok=1;
done:
  free(map);
  return ok;
}

/* For clients that own the mutable IR arrays and use emitters directly.
 * A failed expansion leaves the input intact. Borrowing clients use the
 * copy form instead. Neither path touches the native code/reloc buffers. */
static inline int air_lower_integers_owned_report(AirTarget target,
                                                   AirFunction *f, int *changed) {
  if (changed) *changed=0;
  if (!f->skip_verify && !air_valid(f)) return 0;
  if (!air_needs_integer_lowering_for(target, f)) return 1;
  AirFunction next;
  if (!air_lower_integer_copy(target,f,&next) || (!f->skip_verify && !air_valid(&next))) {
    air_free_integer_copy(&next);
    return !air_has_narrow_integers(f);
  }
  air_free_integer_copy(f);
  *f=next;
  if (changed) *changed=1;
  return 1;
}

static inline int air_lower_integers_owned(AirTarget target, AirFunction *f) {
  return air_lower_integers_owned_report(target,f,NULL);
}
