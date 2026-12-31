/* Differential safety harness for the generated AIRRules adapters.
 *
 * Expr rules: for every rule in optimizer.airrule, synthesize a bounded random
 * AIR function containing that rule's matched shape, run the stock e-graph
 * scheduler with the rule enabled (AIR_SCHED_MODE_EGRAPH) and disabled
 * (AIR_SCHED_MODE_FULL), and compare both against the unscheduled AIR
 * interpreter. Any output divergence is a miscompile; the failing case is
 * minimized over its deterministic draw log before it is reported.
 *
 * CFG rules: build a small CFG containing the matched shape, run the checked
 * edit directly, and compare interpreter results before/after. Rejected edits
 * must leave every value and block byte-identical.
 *
 * The random stream is a fixed-seed xorshift; every draw is logged so a
 * failure can be replayed and shrunk. No rule is reimplemented here: the
 * shapes only feed the production scheduler/adapters.
 */
#undef NDEBUG
/* The bootstrap variant replays this exact deterministic harness against the
 * checked-in AIRRules snapshot instead of the build-tree generated C. */
#if defined(AIR_FORCE_BOOTSTRAP_RULES) && AIR_FORCE_BOOTSTRAP_RULES
#undef AIR_USE_GENERATED_REWRITE_RULES
#endif
#include <assert.h>
#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "air/air.h"
#include "air/block_ir.h"
#include "air/block_sched.h"
#include "air/cfg_bridge_branch.h"
#include "air/cfg_edge_split.h"
#include "air/cfg_explicit_rewrite.h"
#include "air/cfg_loop_test.h"
#include "air/cfg_phi_branch.h"
#include "air/cfg_phi_merge.h"
#include "air/cfg_phi_operands.h"
#include "air/cfg_repeated_test.h"
#include "air/interpret.h"
#include "air/rule_stats.h"
#include "air/text.h"
#include "air/x64_layout.h"

enum { MAXV = 96, MAXB = 16, MAXVAR = 8, TRIALS = 8, RNG_LOG = 512 };

typedef struct { uint64_t s; } Rng;

static uint64_t rng_next(Rng *r) {
  uint64_t x = r->s;
  x ^= x << 13;
  x ^= x >> 7;
  x ^= x << 17;
  return r->s = x;
}

/* One case's draw sequence, either live (logged) or replayed (fixed). */
typedef struct {
  Rng *rng;
  const uint64_t *replay;
  unsigned n;
  uint64_t log[RNG_LOG];
} Feed;

static uint64_t draw(Feed *f) {
  uint64_t x = f->replay ? f->replay[f->n] : rng_next(f->rng);
  assert(f->n < RNG_LOG);
  if (!f->replay) f->log[f->n] = x;
  return f->n++, x;
}

/* ---- Expr functions -------------------------------------------------- */

typedef struct {
  AirValue v[MAXV];
  AirBlock blk;
  uint32_t counts;
  uint8_t pf64[4];
  AirFunction f;
  uint64_t args[4];
  unsigned nv, argc;
} Fn;

static void begin(Fn *o, unsigned argc) {
  memset(o, 0, sizeof *o);
  o->argc = argc;
  o->counts = 100;
  o->f.argc = argc;
  o->f.param_f64 = o->pf64;
  o->f.block_counts = &o->counts;
  o->f.is_aot = 1;
  o->f.v = o->v;
  o->f.block = &o->blk;
  o->f.nb = o->f.bcap = 1;
  for (unsigned i = 0; i < argc; i++)
    o->v[o->nv++] = (AirValue){.op = AIR_ARG, .type = AIR_U64, .imm = i};
}

static unsigned val(Fn *o, AirOp op, AirType type, unsigned a, unsigned b,
                    uint64_t imm, unsigned aux) {
  assert(o->nv < MAXV);
  o->v[o->nv] = (AirValue){.op = op, .type = type, .a = a, .b = b,
                           .imm = imm, .aux = aux, .line = o->nv};
  return o->nv++;
}

static void end(Fn *o) {
  o->blk = (AirBlock){.start = 0, .end = o->nv, .exit = AIR_RET, .result = o->nv - 1};
  o->f.nv = o->f.vcap = o->nv;
}

static void clone_into(const Fn *src, Fn *dst) {
  *dst = *src;
  dst->f.v = dst->v;
  dst->f.block = &dst->blk;
  dst->f.param_f64 = dst->pf64;
  dst->f.block_counts = &dst->counts;
}

static const char *current_rule = "?";

static uint64_t eval(Fn *o) {
  uint64_t out = 0;
  AirInterpretStatus st =
      air_interpret_scalar(&o->f, o->args, o->argc, 100000, &out);
  if (st != AIR_INTERPRET_OK) {
    fprintf(stderr, "interpreter rejected %s: status %d argc=%u nv=%u\n",
            current_rule, (int)st, o->argc, o->nv);
    for (unsigned i = 0; i < o->nv; i++)
      fprintf(stderr, "  %u: op=%u type=%u a=%u b=%u imm=%" PRIu64 " aux=%u\n", i,
              o->v[i].op, o->v[i].type, o->v[i].a, o->v[i].b, o->v[i].imm, o->v[i].aux);
    assert(0);
  }
  return out;
}

static AirType rand_type(Feed *in) {
  /* The scalar interpreter admits the legalized 64-bit word types only. */
  return (draw(in) & 1) ? AIR_U64 : AIR_I64;
}

static unsigned type_bits(AirType t) {
  return t == AIR_U32 || t == AIR_I32 || t == AIR_BOOL ? 32 : 64;
}

static uint64_t type_mask(AirType t) {
  return type_bits(t) == 32 ? UINT32_MAX : UINT64_MAX;
}

enum {
  FAM_SAME, FAM_ZERO_LEFT, FAM_BIN_IMM, FAM_MUL_POW2, FAM_NESTED_ADD,
  FAM_XOR_LITERAL, FAM_MASK_EQ, FAM_COMMON_MASK, FAM_COVERED, FAM_EXT_PAIR,
FAM_MINMAX_PAIR, FAM_SELECT_NEG_ZERO, FAM_MINMAX_ABSORB, FAM_MINMAX_BOUND, FAM_MINMAX_ORDER, FAM_MINMAX_NEG_SUM, FAM_SUB_SELF, FAM_SHARED_DIFF, FAM_NEG_PAIR, FAM_MUL_FACTOR, FAM_MUL_SELF, FAM_MUL_DOUBLE_NEG, FAM_SHL_SUB_FACTOR, FAM_ICMP_EXT,
  FAM_DOUBLE, FAM_SELF_CMP, FAM_NESTED_SHIFT, FAM_UDIV_POW2, FAM_UMOD_POW2,
  FAM_NESTED_EXT, FAM_DEMORGAN, FAM_BIT_SELECT, FAM_ROOT, FAM_MASKED_CMP,
  FAM_MIXED_EXT, FAM_SHR_CMP, FAM_CHAIN_CMP, FAM_MASK_OR_CMP,
  FAM_OR_MASK_CMP, FAM_SHL_MASK_CMP, FAM_SHR_MASK_CMP, FAM_SHR_SHL,
  FAM_SHL_SHR, FAM_MASK_SHIFT_CHAIN, FAM_ADD_CMP, FAM_SUB_CMP, FAM_CANCEL,
  FAM_COMPLEMENT, FAM_LATTICE, FAM_CANON
};

static void build(Feed *in, Fn *o, unsigned family, uint64_t p) {
  AirType ty = rand_type(in);
  uint64_t mask = type_mask(ty);
  switch (family) {
  case FAM_SAME: { /* op(x, x) */
    begin(o, 2);
    unsigned x = val(o, (AirOp)p, ty, 0, 0, 0, 0);
    val(o, AIR_ADD, ty, x, 1, 0, 0);
    end(o);
    o->args[0] = draw(in);
    o->args[1] = draw(in);
    break;
  }
  case FAM_ZERO_LEFT: { /* op(0, x) */
    begin(o, 1);
    unsigned z = val(o, AIR_IMM, ty, 0, 0, 0, 0);
    unsigned x = val(o, (AirOp)p, ty, z, 0, 0, 0);
    val(o, AIR_ADD, ty, x, 0, 0, 0);
    end(o);
    o->args[0] = draw(in);
    break;
  }
  case FAM_BIN_IMM: { /* op(x, imm); p = op | class << 8 */
    AirOp op = (AirOp)(p & 0xff);
    unsigned cls = (unsigned)(p >> 8);
    uint64_t imm = cls == 0 ? 0 : cls == 1 ? 1 : cls == 2 ? mask : draw(in) & mask;
    begin(o, 2);
    unsigned c = val(o, AIR_IMM, ty, 0, 0, imm, 0);
    unsigned x = val(o, op, ty, 0, c, 0, 0);
    val(o, AIR_ADD, ty, x, 1, 0, 0);
    end(o);
    o->args[0] = draw(in);
    o->args[1] = draw(in);
    break;
  }
  case FAM_MUL_POW2: {
    unsigned k = 1 + (unsigned)(draw(in) % (type_bits(ty) - 1));
    begin(o, 1);
    unsigned c = val(o, AIR_IMM, ty, 0, 0, UINT64_C(1) << k, 0);
    unsigned x = val(o, AIR_MUL, ty, 0, c, 0, 0);
    val(o, AIR_ADD, ty, x, 0, 0, 0);
    end(o);
    o->args[0] = draw(in);
    break;
  }
  case FAM_NESTED_ADD: {
    begin(o, 1);
    unsigned c1 = val(o, AIR_IMM, ty, 0, 0, draw(in) & mask, 0);
    unsigned a = val(o, AIR_ADD, ty, 0, c1, 0, 0);
    unsigned c2 = val(o, AIR_IMM, ty, 0, 0, draw(in) & mask, 0);
    unsigned b = val(o, AIR_ADD, ty, a, c2, 0, 0);
    val(o, AIR_ADD, ty, b, 0, 0, 0);
    end(o);
    o->args[0] = draw(in);
    break;
  }
  case FAM_XOR_LITERAL: {
    AirCc cc = (draw(in) & 1) ? AIR_CC_EQ : AIR_CC_NE;
    begin(o, 1);
    unsigned k = val(o, AIR_IMM, ty, 0, 0, draw(in) & 0x3f, 0);
    unsigned xr = val(o, AIR_XOR, ty, 0, k, 0, 0);
    unsigned c = val(o, AIR_IMM, ty, 0, 0, draw(in) & 0x3f, 0);
    val(o, AIR_ICMP, AIR_U64, xr, c, 0, cc);
    end(o);
    o->args[0] = draw(in);
    break;
  }
  case FAM_MASK_EQ: {
    uint64_t lm = draw(in) & 0x0f, rm = draw(in) & 0x0f;
    uint64_t lv = draw(in) & lm;
    uint64_t rv = (draw(in) & ~(lm & rm)) | (lv & lm & rm);
    begin(o, 2);
    unsigned mil = val(o, AIR_IMM, ty, 0, 0, lm, 0);
    unsigned fil = val(o, AIR_AND, ty, 0, mil, 0, 0);
    unsigned liv = val(o, AIR_IMM, ty, 0, 0, lv, 0);
    unsigned c1 = val(o, AIR_ICMP, AIR_U64, fil, liv, 0, AIR_CC_EQ);
    unsigned mir = val(o, AIR_IMM, ty, 0, 0, rm, 0);
    unsigned fir = val(o, AIR_AND, ty, 0, mir, 0, 0);
    unsigned riv = val(o, AIR_IMM, ty, 0, 0, rv, 0);
    unsigned c2 = val(o, AIR_ICMP, AIR_U64, fir, riv, 0, AIR_CC_EQ);
    val(o, AIR_AND, AIR_U64, c1, c2, 0, 0);
    end(o);
    o->args[0] = draw(in);
    o->args[1] = draw(in);
    break;
  }
  case FAM_COMMON_MASK: { /* op(and(x,M), and(x,N)) */
    uint64_t lm = 1 + draw(in) % 0x1f, rm = 1 + draw(in) % 0x1f;
    if (lm == rm) rm ^= 1;
    begin(o, 2);
    unsigned iml = val(o, AIR_IMM, AIR_U64, 0, 0, lm, 0);
    unsigned a1 = val(o, AIR_AND, AIR_U64, 0, iml, 0, 0);
    unsigned imr = val(o, AIR_IMM, AIR_U64, 0, 0, rm, 0);
    unsigned a2 = val(o, AIR_AND, AIR_U64, 0, imr, 0, 0);
    val(o, (AirOp)p, AIR_U64, a1, a2, 0, 0);
    end(o);
    o->args[0] = draw(in);
    o->args[1] = draw(in);
    break;
  }
  case FAM_COVERED: { /* or(and(x, keep), force), keep|force all ones */
    uint64_t keep = draw(in) & mask;
    uint64_t force = ~keep & mask;
    begin(o, 1);
    unsigned ik = val(o, AIR_IMM, ty, 0, 0, keep, 0);
    unsigned a = val(o, AIR_AND, ty, 0, ik, 0, 0);
    unsigned iff = val(o, AIR_IMM, ty, 0, 0, force, 0);
    val(o, AIR_OR, ty, a, iff, 0, 0);
    end(o);
    o->args[0] = draw(in);
    break;
  }
  case FAM_MINMAX_PAIR: { /* op(select(c,x,y), select(c,y,x)); p = op | cc << 8 */
    AirOp op = (AirOp)(p & 0xff);
    AirCc cc = (AirCc)((p >> 8) & 0xff);
    begin(o, 2);
    unsigned cond = val(o, AIR_ICMP, AIR_U64, 0, 1, 0,
                        op == AIR_ICMP ? cc : AIR_CC_ULT);
    unsigned s1 = val(o, AIR_SELECT, AIR_U64, cond, 0, 1, 0);
    unsigned s2 = val(o, AIR_SELECT, AIR_U64, cond, 1, 0, 0);
    val(o, op, AIR_U64, s1, s2, 0, op == AIR_ICMP ? cc : 0);
    end(o);
    o->args[0] = draw(in);
    o->args[1] = draw(in);
    break;
  }
  case FAM_EXT_PAIR: { /* op(ext_n x, ext_m y); p = ext | outer << 8 */
    AirOp ext = (AirOp)(p & 0xff), outer = (AirOp)(p >> 8);
    static const unsigned widths[] = {1, 2, 4};
    unsigned lb = widths[draw(in) % 3];
    unsigned rb = (draw(in) & 3) ? lb : widths[draw(in) % 3];
    begin(o, 2);
    unsigned e1 = val(o, ext, ty, 0, 0, 0, (int)lb);
    unsigned e2 = val(o, ext, ty, 1, 0, 0, (int)rb);
    unsigned combined = val(o, outer, ty, e1, e2, 0, 0);
    val(o, AIR_ADD, ty, combined, 0, 0, 0);
    end(o);
    o->args[0] = draw(in);
    o->args[1] = draw(in);
    break;
  }
  case FAM_SELECT_NEG_ZERO: { /* select(c, x, -x) == 0 */
    begin(o, 1);
    unsigned neg = val(o, AIR_NEG, ty, 0, 0, 0, 0);
    unsigned sel = val(o, AIR_SELECT, ty, 0, neg, 0, 0);
    unsigned zero = val(o, AIR_IMM, ty, 0, 0, 0, 0);
    val(o, AIR_ICMP, AIR_U64, sel, zero, 0, AIR_CC_EQ);
    end(o);
    o->args[0] = draw(in);
    break;
  }
  case FAM_MINMAX_ABSORB: { /* select(op(inner,x), inner); p bit0 inner max, bit1 outer max */
    unsigned inner_max = (unsigned)(p & 1), outer_max = (unsigned)((p >> 1) & 1);
    begin(o, 2);
    unsigned cmp = val(o, AIR_ICMP, AIR_U64, 0, 1, 0, AIR_CC_SLT);
    unsigned inner = val(o, AIR_SELECT, AIR_U64, cmp, inner_max ? 1 : 0,
                         inner_max ? 0 : 1, 0);
    unsigned ocmp = val(o, AIR_ICMP, AIR_U64, inner, 0, 0,
                        outer_max ? AIR_CC_SGT : AIR_CC_SLT);
    val(o, AIR_SELECT, AIR_U64, ocmp, inner, 0, 0);
    end(o);
    o->args[0] = draw(in);
    o->args[1] = draw(in);
    break;
  }
  case FAM_SUB_SELF: { /* SUB(x, inner(x, y)); bit 8 makes the inner disjoint */
    AirOp inner_op = (AirOp)(p & 0xff);
    int shared = !(p & 0x100);
    begin(o, 3);
    unsigned inner = val(o, inner_op, ty, shared ? 0 : 1, shared ? 1 : 2, 0, 0);
    val(o, AIR_SUB, ty, 0, inner, 0, 0);
    end(o);
    for (unsigned i = 0; i < 3; i++) o->args[i] = draw(in);
    break;
  }
  case FAM_SHARED_DIFF: {
    const AirOp inner = (AirOp)(p & 0xff);
    const int flip_left = !!(p & 0x100), flip_right = !!(p & 0x200);
    const unsigned shared_right = p & 0x400 ? 3 : 0;
    begin(o, 4);
    for (unsigned i = 0; i < 4; i++) o->v[i].type = ty;
    unsigned lhs = val(o, inner, ty, flip_left ? 1 : 0, flip_left ? 0 : 1, 0, 0);
    unsigned rhs = val(o, inner, ty, flip_right ? 2 : shared_right,
                       flip_right ? shared_right : 2, 0, 0);
    val(o, AIR_SUB, ty, lhs, rhs, 0, 0);
    end(o);
    for (unsigned i = 0; i < 4; i++) o->args[i] = draw(in);
    break;
  }
  case FAM_NEG_PAIR: { /* ADD(NEG(y), x) / ADD(x, NEG(y)) / SUB(x, NEG(y)) */
    AirOp outer = (AirOp)(p & 0xff);
    int neg_left = !!(p & 0x100);
    begin(o, 2);
    unsigned neg = val(o, AIR_NEG, ty, 1, 0, 0, 0);
    if (outer == AIR_SUB)
      val(o, outer, ty, 0, neg, 0, 0);
    else
      val(o, outer, ty, neg_left ? neg : 0, neg_left ? 0 : neg, 0, 0);
    end(o);
    o->args[0] = draw(in);
    o->args[1] = draw(in);
    break;
  }
  case FAM_MINMAX_BOUND: { /* op(max(x,a), max(x,b)); p bit0 = outer max */
    uint64_t a = draw(in) & 0xff, b = draw(in) & 0xff;
    unsigned outer_max = (unsigned)(p & 1);
    begin(o, 1);
    unsigned ia = val(o, AIR_IMM, AIR_U64, 0, 0, a, 0);
    unsigned ca = val(o, AIR_ICMP, AIR_U64, 0, ia, 0, AIR_CC_SGT);
    unsigned ua = val(o, AIR_SELECT, AIR_U64, ca, 0, ia, 0);
    unsigned ib = val(o, AIR_IMM, AIR_U64, 0, 0, b, 0);
    unsigned cb = val(o, AIR_ICMP, AIR_U64, 0, ib, 0, AIR_CC_SGT);
    unsigned ub = val(o, AIR_SELECT, AIR_U64, cb, 0, ib, 0);
    unsigned co = val(o, AIR_ICMP, AIR_U64, ua, ub, 0,
                      outer_max ? AIR_CC_SGT : AIR_CC_SLT);
    val(o, AIR_SELECT, AIR_U64, co, ua, ub, 0);
    end(o);
    o->args[0] = draw(in);
    break;
  }
  case FAM_MINMAX_ORDER: { /* icmp(cc, min, max) */
    AirCc cc = (AirCc)(p & 0xff);
    begin(o, 2);
    unsigned cond = val(o, AIR_ICMP, AIR_U64, 0, 1, 0, AIR_CC_SLT);
    unsigned mn = val(o, AIR_SELECT, AIR_U64, cond, 0, 1, 0);
    unsigned mx = val(o, AIR_SELECT, AIR_U64, cond, 1, 0, 0);
    val(o, AIR_ICMP, AIR_U64, mn, mx, 0, cc);
    end(o);
    o->args[0] = draw(in);
    break;
  }
  case FAM_MUL_FACTOR: { /* MUL(x,c1) op MUL(x?,c2); bit 8 makes it disjoint */
    AirOp outer = (AirOp)(p & 0xff);
    int shared = !(p & 0x100);
    uint64_t c1 = draw(in) & mask, c2 = draw(in) & mask;
    begin(o, 2);
    unsigned i1 = val(o, AIR_IMM, ty, 0, 0, c1, 0);
    unsigned m1 = val(o, AIR_MUL, ty, 0, i1, 0, 0);
    unsigned i2 = val(o, AIR_IMM, ty, 0, 0, c2, 0);
    unsigned m2 = val(o, AIR_MUL, ty, shared ? 0 : 1, i2, 0, 0);
    val(o, outer, ty, m1, m2, 0, 0);
    end(o);
    o->args[0] = draw(in);
    o->args[1] = draw(in);
    break;
  }
  case FAM_MINMAX_NEG_SUM: { /* select(c,x,-x) + select(c,-x,x) */
    begin(o, 1);
    unsigned neg = val(o, AIR_NEG, ty, 0, 0, 0, 0);
    unsigned s1 = val(o, AIR_SELECT, ty, 0, neg, 0, 0);
    unsigned s2 = val(o, AIR_SELECT, ty, 0, 0, neg, 0);
    val(o, AIR_ADD, ty, s1, s2, 0, 0);
    end(o);
    o->args[0] = draw(in);
    o->args[1] = draw(in);
    break;
  }
  case FAM_MUL_SELF: { /* MUL(x,c) +/- x, or +/- y for the near miss */
    int shared = !(p & 0x100);
    AirOp outer = (p & 0x200) ? AIR_SUB : AIR_ADD;
    uint64_t c = draw(in) & mask;
    begin(o, 2);
    unsigned ic = val(o, AIR_IMM, ty, 0, 0, c, 0);
    unsigned m = val(o, AIR_MUL, ty, 0, ic, 0, 0);
    val(o, outer, ty, m, shared ? 0 : 1, 0, 0);
    end(o);
    o->args[0] = draw(in);
    o->args[1] = draw(in);
    break;
  }
  case FAM_MUL_DOUBLE_NEG: { /* (-x) mul/sub (-y), or one NEG for the near miss */
    int both = !(p & 0x100);
    AirOp outer = (p & 0x200) ? AIR_SUB : AIR_MUL;
    begin(o, 2);
    unsigned nx = val(o, AIR_NEG, ty, 0, 0, 0, 0);
    unsigned ny = val(o, AIR_NEG, ty, 1, 0, 0, 0);
    val(o, outer, ty, nx, both ? ny : 1, 0, 0);
    end(o);
    o->args[0] = draw(in);
    o->args[1] = draw(in);
    break;
  }
  case FAM_SHL_SUB_FACTOR: { /* (x << k1) -/+ (y << k2); equal k unless disjoint */
    int shared = !(p & 0x100);
    AirOp outer = (p & 0x200) ? AIR_ADD : AIR_SUB;
    unsigned bits = type_bits(ty);
    /* Keep both counts nonzero and, for the near miss, genuinely different:
     * a zero count is folded by the ordinary shift identity and an equal one
     * is a positive match, either of which makes the control meaningless. */
    uint64_t k1 = 1 + draw(in) % (bits - 1);
    uint64_t k2 = shared ? k1 : 1 + ((k1 + draw(in) % (bits - 2)) % (bits - 1));
    begin(o, 2);
    unsigned i1 = val(o, AIR_IMM, ty, 0, 0, k1, 0);
    unsigned s1 = val(o, AIR_SHL, ty, 0, i1, 0, 0);
    unsigned i2 = val(o, AIR_IMM, ty, 0, 0, k2, 0);
    unsigned s2 = val(o, AIR_SHL, ty, 1, i2, 0, 0);
    val(o, outer, ty, s1, s2, 0, 0);
    end(o);
    o->args[0] = draw(in);
    o->args[1] = draw(in);
    break;
  }
  case FAM_ICMP_EXT: { /* icmp(cc, ext_n x, ext_n y); p = ext | cc << 8 | mode << 16 */
    AirOp ext = (AirOp)(p & 0xff);
    AirCc cc = (AirCc)((p >> 8) & 0xff);
    unsigned mode = (unsigned)(p >> 16);
    static const unsigned widths[] = {1, 2, 4};
    unsigned bytes = widths[draw(in) % 3];
    begin(o, 2);
    unsigned x = 0, y = 1;
    if (mode == 1) { /* canonical nonnegative sources */
      unsigned maskv = (UINT64_C(1) << (bytes * 8 - 1)) - 1;
      unsigned mi = val(o, AIR_IMM, ty, 0, 0, maskv, 0);
      x = val(o, AIR_AND, ty, 0, mi, 0, 0);
      y = val(o, AIR_AND, ty, 1, mi, 0, 0);
    }
    unsigned e1 = val(o, ext, ty, x, 0, 0, (int)bytes);
    unsigned e2 = val(o, ext, ty, y, 0, 0, (int)bytes);
    unsigned c = val(o, AIR_ICMP, AIR_U64, e1, e2, 0, cc);
    val(o, AIR_ADD, ty, c, 0, 0, 0);
    end(o);
    o->args[0] = draw(in);
    o->args[1] = draw(in);
    break;
  }
  case FAM_DOUBLE: { /* op(op(x)) */
    begin(o, 2);
    unsigned t = val(o, (AirOp)p, ty, 0, 0, 0, 0);
    unsigned r = val(o, (AirOp)p, ty, t, 0, 0, 0);
    val(o, AIR_ADD, ty, r, 1, 0, 0);
    end(o);
    o->args[0] = draw(in);
    o->args[1] = draw(in);
    break;
  }
  case FAM_SELF_CMP: { /* x cmp x for every predicate */
    static const AirCc ccs[] = {AIR_CC_EQ, AIR_CC_NE, AIR_CC_ULT, AIR_CC_ULE,
                                AIR_CC_UGT, AIR_CC_UGE, AIR_CC_SLT, AIR_CC_SLE,
                                AIR_CC_SGT, AIR_CC_SGE};
    AirCc cc = ccs[draw(in) % (sizeof ccs / sizeof *ccs)];
    begin(o, 2);
    unsigned r = val(o, AIR_ICMP, AIR_U64, 0, 0, 0, (unsigned)cc);
    val(o, AIR_ADD, ty, r, 1, 0, 0);
    end(o);
    o->args[0] = draw(in);
    o->args[1] = draw(in);
    break;
  }
  case FAM_NESTED_SHIFT: { /* (x shift c1) shift c2 */
    unsigned first = (unsigned)(draw(in) % 32), second = (unsigned)(draw(in) % 32);
    if (first + second > 63) second = 63 - first;
    begin(o, 2);
    unsigned i1 = val(o, AIR_IMM, ty, 0, 0, first, 0);
    unsigned t = val(o, (AirOp)p, ty, 0, i1, 0, 0);
    unsigned i2 = val(o, AIR_IMM, ty, 0, 0, second, 0);
    unsigned r = val(o, (AirOp)p, ty, t, i2, 0, 0);
    val(o, AIR_ADD, ty, r, 1, 0, 0);
    end(o);
    o->args[0] = draw(in);
    o->args[1] = draw(in);
    break;
  }
  case FAM_UDIV_POW2: { /* x /u 2^k */
    unsigned k = 1 + (unsigned)(draw(in) % 62);
    begin(o, 2);
    unsigned c = val(o, AIR_IMM, ty, 0, 0, UINT64_C(1) << k, 0);
    unsigned r = val(o, AIR_UDIV, ty, 0, c, 0, 0);
    val(o, AIR_ADD, ty, r, 1, 0, 0);
    end(o);
    o->args[0] = draw(in);
    o->args[1] = draw(in);
    break;
  }
  case FAM_UMOD_POW2: { /* x %u 2^k */
    unsigned k = 1 + (unsigned)(draw(in) % 62);
    begin(o, 2);
    unsigned c = val(o, AIR_IMM, ty, 0, 0, UINT64_C(1) << k, 0);
    unsigned r = val(o, AIR_UMOD, ty, 0, c, 0, 0);
    val(o, AIR_ADD, ty, r, 1, 0, 0);
    end(o);
    o->args[0] = draw(in);
    o->args[1] = draw(in);
    break;
  }
  case FAM_NESTED_EXT: { /* ext(ext(x, 1 byte), 4 bytes) */
    begin(o, 2);
    unsigned t = val(o, (AirOp)p, ty, 0, 0, 0, 1);
    unsigned r = val(o, (AirOp)p, ty, t, 0, 0, 4);
    val(o, AIR_ADD, ty, r, 1, 0, 0);
    end(o);
    o->args[0] = draw(in);
    o->args[1] = draw(in);
    break;
  }
  case FAM_DEMORGAN: { /* (~x) op (~y), potentially separated by y's definition */
    begin(o, 2);
    unsigned x = val(o, AIR_BNOT, ty, 0, 0, 0, 0);
    unsigned rhs = (draw(in) & 1) ? val(o, AIR_ADD, ty, 1, 1, 0, 0) : 1;
    unsigned y = val(o, AIR_BNOT, ty, rhs, 0, 0, 0);
    unsigned rev = draw(in) & 1;
    unsigned r = val(o, (AirOp)p, ty, rev ? y : x, rev ? x : y, 0, 0);
    val(o, AIR_ADD, ty, r, 1, 0, 0);
    end(o);
    o->args[0] = draw(in);
    o->args[1] = draw(in);
    break;
  }
  case FAM_BIT_SELECT: { /* (x & M) | (y & ~M), either order */
    uint64_t m = 1 + (draw(in) % (mask - 1));
    if ((draw(in) & 1)) m = ~m & mask;
    if (!m || m == mask) m = 1;
    uint64_t other = ~m & mask;
    begin(o, 2);
    unsigned mi = val(o, AIR_IMM, ty, 0, 0, m, 0);
    unsigned left = val(o, AIR_AND, ty, 0, mi, 0, 0);
    unsigned oi = val(o, AIR_IMM, ty, 0, 0, other, 0);
    unsigned right = val(o, AIR_AND, ty, 1, oi, 0, 0);
    unsigned r = val(o, AIR_OR, ty, left, right, 0, 0);
    val(o, AIR_ADD, ty, r, 2, 0, 0);
    end(o);
    for (unsigned i = 0; i < 3; i++) o->args[i] = draw(in);
    break;
  }
  case FAM_ROOT: { /* op(x,x) is the block result, with one independent value */
    begin(o, 2);
    unsigned t = val(o, (AirOp)p, ty, 0, 0, 0, 0);
    val(o, AIR_XOR, ty, 0, 1, 0, 0);
    end(o);
    o->blk.result = t;
    break;
  }
  case FAM_MASKED_CMP: { /* icmp(cc, x & M, y & M) for a full n-byte mask */
    static const unsigned widths[] = {1, 2, 4};
    unsigned bytes = widths[draw(in) % 3];
    uint64_t m = (UINT64_C(1) << (bytes * 8)) - 1;
    begin(o, 2);
    unsigned mi = val(o, AIR_IMM, ty, 0, 0, m, 0);
    unsigned l = val(o, AIR_AND, ty, 0, mi, 0, 0);
    unsigned r = val(o, AIR_AND, ty, 1, mi, 0, 0);
    unsigned c = val(o, AIR_ICMP, AIR_U64, l, r, 0, (unsigned)(AirCc)p);
    val(o, AIR_ADD, ty, c, 0, 0, 0);
    end(o);
    o->args[0] = draw(in);
    o->args[1] = draw(in);
    break;
  }
  case FAM_MIXED_EXT: { /* icmp(EQ/NE, sext_n x, zext_n y); p bit 8 = raw sources */
    static const unsigned widths[] = {1, 2, 4};
    unsigned bytes = widths[draw(in) % 3];
    int canonical = !(p & 0x100);
    uint64_t m = (UINT64_C(1) << (bytes * 8 - 1)) - 1;
    begin(o, 2);
    unsigned x = 0, y = 1;
    if (canonical) {
      unsigned mi = val(o, AIR_IMM, ty, 0, 0, m, 0);
      x = val(o, AIR_AND, ty, 0, mi, 0, 0);
      y = val(o, AIR_AND, ty, 1, mi, 0, 0);
    }
    unsigned sx = val(o, AIR_SEXT, ty, x, 0, 0, (int)bytes);
    unsigned zy = val(o, AIR_ZEXT, ty, y, 0, 0, (int)bytes);
    unsigned c = val(o, AIR_ICMP, AIR_U64, sx, zy, 0, (unsigned)(AirCc)(p & 0xff));
    val(o, AIR_ADD, ty, c, 0, 0, 0);
    end(o);
    o->args[0] = draw(in);
    o->args[1] = draw(in);
    break;
  }
  case FAM_SHR_CMP: { /* icmp(cc, x >>u k, y >>u k), same count */
    unsigned k = 32 + (unsigned)(draw(in) % 32);
    begin(o, 2);
    unsigned ik = val(o, AIR_IMM, ty, 0, 0, k, 0);
    unsigned l = val(o, AIR_SHR, ty, 0, ik, 0, 0);
    unsigned r = val(o, AIR_SHR, ty, 1, ik, 0, 0);
    unsigned c = val(o, AIR_ICMP, AIR_U64, l, r, 0, (unsigned)(AirCc)p);
    val(o, AIR_ADD, ty, c, 0, 0, 0);
    end(o);
    o->args[0] = draw(in);
    o->args[1] = draw(in);
    break;
  }
  case FAM_CHAIN_CMP: { /* icmp(cc, sext_m(zext_n x), sext_m(zext_n y)) */
    static const unsigned widths[] = {1, 2, 4};
    unsigned inner = widths[draw(in) % 3];
    unsigned outer = (p & 0x100) ? inner : 4;
    begin(o, 2);
    unsigned zi = val(o, AIR_ZEXT, ty, 0, 0, 0, (int)inner);
    unsigned zj = val(o, AIR_ZEXT, ty, 1, 0, 0, (int)inner);
    unsigned sl = val(o, AIR_SEXT, ty, zi, 0, 0, (int)outer);
    unsigned sr = val(o, AIR_SEXT, ty, zj, 0, 0, (int)outer);
    unsigned c = val(o, AIR_ICMP, AIR_U64, sl, sr, 0, (unsigned)(AirCc)(p & 0xff));
    val(o, AIR_ADD, ty, c, 0, 0, 0);
    end(o);
    o->args[0] = draw(in);
    o->args[1] = draw(in);
    break;
  }
  case FAM_MASK_OR_CMP: { /* icmp(EQ/NE, x & M, C), C within M, M wide */
    uint64_t m = ~(draw(in) & 0xff) & mask, c = draw(in) & m;
    begin(o, 2);
    unsigned mi = val(o, AIR_IMM, ty, 0, 0, m, 0);
    unsigned an = val(o, AIR_AND, ty, 0, mi, 0, 0);
    unsigned ci = val(o, AIR_IMM, ty, 0, 0, c, 0);
    unsigned cmp = val(o, AIR_ICMP, AIR_U64, an, ci, 0, (unsigned)(AirCc)p);
    val(o, AIR_ADD, ty, cmp, 1, 0, 0);
    end(o);
    o->args[0] = draw(in);
    o->args[1] = draw(in);
    break;
  }
  case FAM_OR_MASK_CMP: { /* icmp(EQ/NE, x | M, C), M within C, M wide */
    uint64_t m = ~(draw(in) & 0xff) & mask, c = m | (draw(in) & mask);
    begin(o, 2);
    unsigned mi = val(o, AIR_IMM, ty, 0, 0, m, 0);
    unsigned on = val(o, AIR_OR, ty, 0, mi, 0, 0);
    unsigned ci = val(o, AIR_IMM, ty, 0, 0, c, 0);
    unsigned cmp = val(o, AIR_ICMP, AIR_U64, on, ci, 0, (unsigned)(AirCc)p);
    val(o, AIR_ADD, ty, cmp, 1, 0, 0);
    end(o);
    o->args[0] = draw(in);
    o->args[1] = draw(in);
    break;
  }
  case FAM_SHL_MASK_CMP: { /* icmp(cc, (x << k) &| M, C); p = op | cc << 8 */
    AirOp outer = (AirOp)(p & 0xff);
    AirCc cc = (AirCc)((p >> 8) & 0xff);
    unsigned k = 1 + (unsigned)(draw(in) % 31);
    uint64_t m = (draw(in) & (mask >> k)) << k;
    uint64_t c = ((draw(in) & (mask >> k)) << k) & m;
    if (outer == AIR_OR) c = (draw(in) & (mask >> k)) << k;
    begin(o, 2);
    unsigned ki = val(o, AIR_IMM, ty, 0, 0, k, 0);
    unsigned xi = val(o, AIR_SHL, ty, 0, ki, 0, 0);
    unsigned mi = val(o, AIR_IMM, ty, 0, 0, m, 0);
    unsigned bin = val(o, outer, ty, xi, mi, 0, 0);
    unsigned ci = val(o, AIR_IMM, ty, 0, 0, c, 0);
    unsigned cmp = val(o, AIR_ICMP, AIR_U64, bin, ci, 0, (unsigned)cc);
    val(o, AIR_ADD, ty, cmp, 1, 0, 0);
    end(o);
    o->args[0] = draw(in);
    o->args[1] = draw(in);
    break;
  }
  case FAM_SHR_MASK_CMP: { /* icmp(EQ, (x >> k) & M, 0), M has impossible high bits */
    unsigned k = 1 + (unsigned)(draw(in) % 31);
    uint64_t impossible = ~(mask >> k) & mask;
    uint64_t m = impossible | (draw(in) & (mask >> k));
    begin(o, 2);
    unsigned ki = val(o, AIR_IMM, ty, 0, 0, k, 0);
    unsigned sh = val(o, AIR_SHR, ty, 0, ki, 0, 0);
    unsigned mi = val(o, AIR_IMM, ty, 0, 0, m, 0);
    unsigned an = val(o, AIR_AND, ty, sh, mi, 0, 0);
    unsigned zi = val(o, AIR_IMM, ty, 0, 0, 0, 0);
    unsigned cmp = val(o, AIR_ICMP, AIR_U64, an, zi, 0, AIR_CC_EQ);
    val(o, AIR_ADD, ty, cmp, 1, 0, 0);
    end(o);
    o->args[0] = draw(in);
    o->args[1] = draw(in);
    break;
  }
  case FAM_SHR_SHL: { /* (x >>u k) << k */
    unsigned k = 1 + (unsigned)(draw(in) % 63);
    begin(o, 2);
    unsigned ki = val(o, AIR_IMM, ty, 0, 0, k, 0);
    unsigned sh = val(o, AIR_SHR, ty, 0, ki, 0, 0);
    unsigned sl = val(o, AIR_SHL, ty, sh, ki, 0, 0);
    val(o, AIR_ADD, ty, sl, 1, 0, 0);
    end(o);
    o->args[0] = draw(in);
    o->args[1] = draw(in);
    break;
  }
  case FAM_SHL_SHR: { /* (x << k) >>u k */
    unsigned k = 1 + (unsigned)(draw(in) % 63);
    begin(o, 2);
    unsigned ki = val(o, AIR_IMM, ty, 0, 0, k, 0);
    unsigned sl = val(o, AIR_SHL, ty, 0, ki, 0, 0);
    unsigned sh = val(o, AIR_SHR, ty, sl, ki, 0, 0);
    val(o, AIR_ADD, ty, sh, 1, 0, 0);
    end(o);
    o->args[0] = draw(in);
    o->args[1] = draw(in);
    break;
  }
  case FAM_MASK_SHIFT_CHAIN: { /* ((x << k) & M) >>u k */
    unsigned k = 1 + (unsigned)(draw(in) % 63);
    uint64_t m = (draw(in) & (mask >> k)) << k;
    begin(o, 2);
    unsigned ki = val(o, AIR_IMM, ty, 0, 0, k, 0);
    unsigned sh = val(o, AIR_SHL, ty, 0, ki, 0, 0);
    unsigned mi = val(o, AIR_IMM, ty, 0, 0, m, 0);
    unsigned an = val(o, AIR_AND, ty, sh, mi, 0, 0);
    unsigned sr = val(o, AIR_SHR, ty, an, ki, 0, 0);
    val(o, AIR_ADD, ty, sr, 1, 0, 0);
    end(o);
    o->args[0] = draw(in);
    o->args[1] = draw(in);
    break;
  }
  case FAM_ADD_CMP: { /* (x + c) cmp d */
    uint64_t c = draw(in), d = draw(in);
    begin(o, 2);
    unsigned ci = val(o, AIR_IMM, ty, 0, 0, c, 0);
    unsigned an = val(o, AIR_ADD, ty, 0, ci, 0, 0);
    unsigned di = val(o, AIR_IMM, ty, 0, 0, d, 0);
    unsigned cmp = val(o, AIR_ICMP, AIR_U64, an, di, 0, (unsigned)(AirCc)p);
    val(o, AIR_ADD, ty, cmp, 1, 0, 0);
    end(o);
    o->args[0] = draw(in);
    o->args[1] = draw(in);
    break;
  }
  case FAM_SUB_CMP: { /* (x - c) cmp d */
    uint64_t c = draw(in), d = draw(in);
    begin(o, 2);
    unsigned ci = val(o, AIR_IMM, ty, 0, 0, c, 0);
    unsigned an = val(o, AIR_SUB, ty, 0, ci, 0, 0);
    unsigned di = val(o, AIR_IMM, ty, 0, 0, d, 0);
    unsigned cmp = val(o, AIR_ICMP, AIR_U64, an, di, 0, (unsigned)(AirCc)p);
    val(o, AIR_ADD, ty, cmp, 1, 0, 0);
    end(o);
    o->args[0] = draw(in);
    o->args[1] = draw(in);
    break;
  }
  case FAM_CANON: { /* canonical spelling probes, each kept live by a use */
    unsigned shape = (unsigned)(p & 0xff);
    int near = !!(p & 0x100);
    if (shape == 0) { /* x ^ -1 */
      begin(o, 1);
      unsigned all = val(o, AIR_IMM, ty, 0, 0, near ? (mask ^ 0x10) : mask, 0);
      unsigned a = val(o, AIR_XOR, ty, 0, all, 0, 0);
      val(o, AIR_ADD, ty, a, 0, 0, 0);
      end(o);
      o->args[0] = draw(in);
    } else if (shape == 1) { /* x & 0xff */
      begin(o, 1);
      unsigned m = val(o, AIR_IMM, ty, 0, 0, near ? UINT64_C(0x7fff) : UINT64_C(0xff), 0);
      unsigned a = val(o, AIR_AND, ty, 0, m, 0, 0);
      val(o, AIR_ADD, ty, a, 0, 0, 0);
      end(o);
      o->args[0] = draw(in);
    } else if (shape == 2) { /* (x & 0x7fff) <s (y & 0x7fff) */
      begin(o, 3);
      unsigned m = val(o, AIR_IMM, ty, 0, 0, UINT64_C(0x7fff), 0);
      unsigned a = val(o, AIR_AND, ty, 0, m, 0, 0);
      unsigned c = near ? 2 : val(o, AIR_AND, ty, 1, m, 0, 0);
      unsigned cmp = val(o, AIR_ICMP, AIR_U64, a, c, 0, AIR_CC_SLT);
      val(o, AIR_ADD, ty, cmp, 1, 0, 0);
      end(o);
      for (unsigned i = 0; i < 3; i++) o->args[i] = draw(in);
    } else { /* (x >>u 1) <s (y >>u 1) */
      begin(o, 3);
      unsigned k = val(o, AIR_IMM, ty, 0, 0, 1, 0);
      unsigned a = val(o, AIR_SHR, ty, 0, k, 0, 0);
      unsigned c = near ? 2 : val(o, AIR_SHR, ty, 1, k, 0, 0);
      unsigned cmp = val(o, AIR_ICMP, AIR_U64, a, c, 0, AIR_CC_SLT);
      val(o, AIR_ADD, ty, cmp, 1, 0, 0);
      end(o);
      for (unsigned i = 0; i < 3; i++) o->args[i] = draw(in);
    }
    break;
  }
  case FAM_LATTICE: { /* two lattice views of one operand pair */
    unsigned shape = (unsigned)(p & 0xff);
    int flip = !!(p & 0x100);
    int near = !!(p & 0x200);
    begin(o, 3);
    if (shape == 0) { /* (x & y) + (x | y) */
      unsigned cj = val(o, AIR_AND, ty, 0, 1, 0, 0);
      unsigned dj = val(o, AIR_OR, ty, near ? 2 : 0, 1, 0, 0);
      val(o, AIR_ADD, ty, flip ? dj : cj, flip ? cj : dj, 0, 0);
    } else if (shape == 1) { /* (x | y) - (x & y) */
      unsigned dj = val(o, AIR_OR, ty, 0, 1, 0, 0);
      unsigned cj = val(o, AIR_AND, ty, near ? 2 : 0, 1, 0, 0);
      val(o, AIR_SUB, ty, dj, cj, 0, 0);
    } else if (shape == 2) { /* (x & y) + (x ^ y) */
      unsigned cj = val(o, AIR_AND, ty, 0, 1, 0, 0);
      unsigned xv = val(o, AIR_XOR, ty, near ? 2 : 0, 1, 0, 0);
      val(o, AIR_ADD, ty, flip ? xv : cj, flip ? cj : xv, 0, 0);
    } else if (shape == 3) { /* (x | y) - (x ^ y) */
      unsigned dj = val(o, AIR_OR, ty, 0, 1, 0, 0);
      unsigned xv = val(o, AIR_XOR, ty, near ? 2 : 0, 1, 0, 0);
      val(o, AIR_SUB, ty, dj, xv, 0, 0);
    } else { /* ~x ^ ~y; the near miss pairs a complement with a negation */
      unsigned n1 = val(o, AIR_BNOT, ty, 0, 0, 0, 0);
      unsigned n2 = near ? val(o, AIR_NEG, ty, 2, 0, 0, 0)
                         : val(o, AIR_BNOT, ty, 1, 0, 0, 0);
      val(o, AIR_XOR, ty, n1, n2, 0, 0);
    }
    end(o);
    for (unsigned i = 0; i < 3; i++) o->args[i] = draw(in);
    break;
  }
  case FAM_COMPLEMENT: { /* complement arithmetic, with XOR spelling */
    unsigned shape = (unsigned)(p & 0xff);
    int flip = !!(p & 0x100);
    int near = !!(p & 0x200);
    int xor_form = !!(p & 0x400);
    begin(o, 3);
    if (shape == 0) { /* x + ~x, either side, BNOT or XOR all-ones */
      unsigned all = val(o, AIR_IMM, ty, 0, 0, mask, 0);
      unsigned src = near ? 1 : 0;
      unsigned inv = xor_form ? val(o, AIR_XOR, ty, src, all, 0, 0)
                              : val(o, AIR_BNOT, ty, src, 0, 0, 0);
      val(o, AIR_ADD, ty, flip ? inv : 0, flip ? 0 : inv, 0, 0);
    } else if (shape == 1) { /* ~x + 1 */
      unsigned inv = val(o, AIR_BNOT, ty, 0, 0, 0, 0);
      unsigned one = val(o, AIR_IMM, ty, 0, 0, near ? 2 : 1, 0);
      val(o, AIR_ADD, ty, flip ? one : inv, flip ? inv : one, 0, 0);
    } else { /* -x - 1 */
      unsigned neg = val(o, AIR_NEG, ty, 0, 0, 0, 0);
      unsigned one = val(o, AIR_IMM, ty, 0, 0, near ? 2 : 1, 0);
      val(o, AIR_SUB, ty, neg, one, 0, 0);
    }
    end(o);
    for (unsigned i = 0; i < 3; i++) o->args[i] = draw(in);
    break;
  }
  case FAM_CANCEL: { /* operand cancellation between nested add/sub */
    unsigned shape = (unsigned)(p & 0xff);
    int flip = !!(p & 0x100);
    int near = !!(p & 0x200);
    begin(o, 3);
    if (shape == 0) { /* SUB(ADD(a,b), a|b) */
      unsigned add = val(o, AIR_ADD, ty, flip ? 1 : 0, flip ? 0 : 1, 0, 0);
      val(o, AIR_SUB, ty, add, near ? 2 : (flip ? 0 : 1), 0, 0);
    } else if (shape == 1) { /* ADD(SUB(a,b), b), either order */
      unsigned sub = val(o, AIR_SUB, ty, 0, 1, 0, 0);
      unsigned other = near ? 2 : 1;
      val(o, AIR_ADD, ty, flip ? other : sub, flip ? sub : other, 0, 0);
    } else { /* SUB(SUB(a,b), a), flip swaps a and b */
      unsigned sub = val(o, AIR_SUB, ty, flip ? 1 : 0, flip ? 0 : 1, 0, 0);
      val(o, AIR_SUB, ty, sub, near ? 2 : (flip ? 1 : 0), 0, 0);
    }
    end(o);
    for (unsigned i = 0; i < 3; i++) o->args[i] = draw(in);
    break;
  }
  default:
    assert(0 && "unknown harness family");
  }
}

/* counter is one plus the generated AIR_RULE_STAT_* index, or zero when the
 * rule has no matcher counter. near_miss marks an entry whose shape must NOT
 * be rewritten; it is a negative control, not a rule that failed to fire. */
typedef struct {
  const char *rule;
  unsigned family;
  uint64_t param;
  unsigned counter;
  int near_miss;
} ExprRule;

#if defined(AIR_RULES_STATS) && AIR_RULES_STATS
#define RULE_STAT(x) ((unsigned)(x) + 1u)
#else
#define RULE_STAT(x) 0u
#endif

static const ExprRule EXPR_RULES[] = {
  {"cancel_self_difference", FAM_SAME, AIR_SUB},
  {"cancel_self_xor", FAM_SAME, AIR_XOR},
  {"keep_same_and", FAM_SAME, AIR_AND},
  {"keep_same_or", FAM_SAME, AIR_OR},
  {"zero_left_shl_identity", FAM_ZERO_LEFT, AIR_SHL},
  {"zero_left_shr_identity", FAM_ZERO_LEFT, AIR_SHR},
  {"zero_left_sar_identity", FAM_ZERO_LEFT, AIR_SAR},
  {"zero_left_sub_identity", FAM_ZERO_LEFT, AIR_SUB},
  {"add_with_zero_rhs", FAM_BIN_IMM, AIR_ADD},
  {"sub_with_zero_rhs", FAM_BIN_IMM, AIR_SUB},
  {"or_with_zero_rhs", FAM_BIN_IMM, AIR_OR},
  {"xor_with_zero_rhs", FAM_BIN_IMM, AIR_XOR},
  {"shl_with_zero_rhs", FAM_BIN_IMM, AIR_SHL},
  {"shr_with_zero_rhs", FAM_BIN_IMM, AIR_SHR},
  {"sar_with_zero_rhs", FAM_BIN_IMM, AIR_SAR},
  {"mul_with_zero_rhs", FAM_BIN_IMM, AIR_MUL},
  {"and_with_zero_rhs", FAM_BIN_IMM, AIR_AND},
  {"divide_by_one", FAM_BIN_IMM, AIR_UDIV | (1u << 8)},
  {"multiply_by_one", FAM_BIN_IMM, AIR_MUL | (1u << 8)},
  {"and_with_all_bits_rhs", FAM_BIN_IMM, AIR_AND | (2u << 8)},
  {"or_with_all_bits_rhs", FAM_BIN_IMM, AIR_OR | (2u << 8)},
  {"complement_with_all_bits_rhs", FAM_BIN_IMM, AIR_XOR | (2u << 8)},
  {"negate_with_all_bits_rhs", FAM_BIN_IMM, AIR_MUL | (2u << 8)},
  {"scale_by_bit", FAM_MUL_POW2, 0},
  {"fold_nested_offset", FAM_NESTED_ADD, 0},
  {"adjust_xor_literal_equality", FAM_XOR_LITERAL, 0},
  {"compatible_mask_equalities", FAM_MASK_EQ, 0},
  {"combine_common_word_masks", FAM_COMMON_MASK, AIR_OR},
  {"xor_common_word_masks", FAM_COMMON_MASK, AIR_XOR},
  {"absorb_covered_mask", FAM_COVERED, 0},
  {"minmax_pair_add", FAM_MINMAX_PAIR, AIR_ADD},
  {"minmax_pair_and", FAM_MINMAX_PAIR, AIR_AND},
  {"minmax_pair_or", FAM_MINMAX_PAIR, AIR_OR},
  {"minmax_pair_xor", FAM_MINMAX_PAIR, AIR_XOR},
  {"minmax_pair_mul", FAM_MINMAX_PAIR, AIR_MUL},
  {"minmax_pair_eq", FAM_MINMAX_PAIR, AIR_ICMP | ((unsigned)AIR_CC_EQ << 8)},
  {"minmax_pair_ne", FAM_MINMAX_PAIR, AIR_ICMP | ((unsigned)AIR_CC_NE << 8)},
  {"minmax_neg_zero_compare", FAM_SELECT_NEG_ZERO, 0},
  {"hoist_zext_and", FAM_EXT_PAIR, AIR_ZEXT | (AIR_AND << 8)},
  {"hoist_zext_or", FAM_EXT_PAIR, AIR_ZEXT | (AIR_OR << 8)},
  {"hoist_zext_xor", FAM_EXT_PAIR, AIR_ZEXT | (AIR_XOR << 8)},
  {"hoist_sext_and", FAM_EXT_PAIR, AIR_SEXT | (AIR_AND << 8)},
  {"hoist_sext_or", FAM_EXT_PAIR, AIR_SEXT | (AIR_OR << 8)},
  {"hoist_sext_xor", FAM_EXT_PAIR, AIR_SEXT | (AIR_XOR << 8)},
  {"minmax_absorb", FAM_MINMAX_ABSORB, 0},
  {"minmax_absorb", FAM_MINMAX_ABSORB, 1 | (1 << 1)},
  {"minmax_bound_dominance", FAM_MINMAX_BOUND, 0},
  {"minmax_bound_dominance", FAM_MINMAX_BOUND, 1},
  {"minmax_ordered_compare", FAM_MINMAX_ORDER, AIR_CC_SLT},
  {"minmax_ordered_compare", FAM_MINMAX_ORDER, AIR_CC_SGE},
  {"minmax_neg_sum", FAM_MINMAX_NEG_SUM, 0},
  /* Arithmetic reassociation/cancellation/factoring. The second entry with
   * the same rule name is the disjoint near miss, not a duplicate rule. */
  {"add_self_shift", FAM_ROOT, AIR_ADD},
  {"cancel_sub_self_add", FAM_SUB_SELF, AIR_ADD},
  {"cancel_sub_self_add", FAM_SUB_SELF, AIR_ADD | 0x100, 0, 1},
  {"cancel_sub_self_sub", FAM_SUB_SELF, AIR_SUB},
  {"cancel_sub_self_sub", FAM_SUB_SELF, AIR_SUB | 0x100, 0, 1},
  {"cancel_shared_addend", FAM_SHARED_DIFF, AIR_ADD},
  {"cancel_shared_addend", FAM_SHARED_DIFF, AIR_ADD | 0x100},
  {"cancel_shared_addend", FAM_SHARED_DIFF, AIR_ADD | 0x200},
  {"cancel_shared_addend", FAM_SHARED_DIFF, AIR_ADD | 0x300},
  {"cancel_shared_addend", FAM_SHARED_DIFF, AIR_ADD | 0x400, 0, 1},
  {"cancel_shared_minuend", FAM_SHARED_DIFF, AIR_SUB},
  {"cancel_shared_minuend", FAM_SHARED_DIFF, AIR_SUB | 0x400, 0, 1},
  {"cancel_shared_minuend", FAM_SHARED_DIFF, AIR_SUB | 0x300, 0, 1},
  {"add_neg_to_sub", FAM_NEG_PAIR, AIR_ADD},
  {"add_neg_to_sub", FAM_NEG_PAIR, AIR_ADD | 0x100},
  {"sub_double_neg", FAM_MUL_DOUBLE_NEG, 0x200},
  {"sub_double_neg", FAM_MUL_DOUBLE_NEG, 0x300, 0, 1},
  {"sub_neg_to_add", FAM_NEG_PAIR, AIR_SUB},
  {"factor_mul_add", FAM_MUL_FACTOR, AIR_ADD},
  {"factor_mul_add", FAM_MUL_FACTOR, AIR_ADD | 0x100, 0, 1},
  {"factor_mul_sub", FAM_MUL_FACTOR, AIR_SUB},
  {"factor_mul_sub", FAM_MUL_FACTOR, AIR_SUB | 0x100, 0, 1},
  {"mul_plus_self", FAM_MUL_SELF, 0},
  {"mul_plus_self", FAM_MUL_SELF, 0x100, 0, 1},
  {"mul_minus_self", FAM_MUL_SELF, 0x200},
  {"mul_minus_self", FAM_MUL_SELF, 0x300, 0, 1},
  {"multiply_double_negation", FAM_MUL_DOUBLE_NEG, 0},
  {"multiply_double_negation", FAM_MUL_DOUBLE_NEG, 0x100, 0, 1},
  {"factor_shifted_difference", FAM_SHL_SUB_FACTOR, 0},
  {"factor_shifted_difference", FAM_SHL_SUB_FACTOR, 0x100, 0, 1},
  {"factor_shifted_sum", FAM_SHL_SUB_FACTOR, 0x200},
  {"factor_shifted_sum", FAM_SHL_SUB_FACTOR, 0x300, 0, 1},
  {"cancel_add_in_sub", FAM_CANCEL, 0},
  {"cancel_add_in_sub", FAM_CANCEL, 0x100},
  {"cancel_add_in_sub", FAM_CANCEL, 0x200, 0, 1},
  {"cancel_sub_in_add", FAM_CANCEL, 1},
  {"cancel_sub_in_add", FAM_CANCEL, 0x101},
  {"cancel_sub_in_add", FAM_CANCEL, 0x201, 0, 1},
  {"cancel_sub_in_sub", FAM_CANCEL, 2},
  {"cancel_sub_in_sub", FAM_CANCEL, 0x102},
  {"cancel_sub_in_sub", FAM_CANCEL, 0x202, 0, 1},
  {"neg_minus_one", FAM_COMPLEMENT, 2},
  {"neg_minus_one", FAM_COMPLEMENT, 0x202, 0, 1},
  {"add_complement", FAM_COMPLEMENT, 0},
  {"add_complement", FAM_COMPLEMENT, 0x100},
  {"add_complement", FAM_COMPLEMENT, 0x400},
  {"add_complement", FAM_COMPLEMENT, 0x200, 0, 1},
  {"complement_plus_one", FAM_COMPLEMENT, 1},
  {"complement_plus_one", FAM_COMPLEMENT, 0x101},
  {"complement_plus_one", FAM_COMPLEMENT, 0x201, 0, 1},
  {"add_and_or", FAM_LATTICE, 0},
  {"add_and_or", FAM_LATTICE, 0x100},
  {"add_and_or", FAM_LATTICE, 0x200, 0, 1},
  {"sub_or_and", FAM_LATTICE, 1},
  {"sub_or_and", FAM_LATTICE, 0x201, 0, 1},
  {"add_and_xor", FAM_LATTICE, 2},
  {"add_and_xor", FAM_LATTICE, 0x102},
  {"add_and_xor", FAM_LATTICE, 0x202, 0, 1},
  {"sub_or_xor", FAM_LATTICE, 3},
  {"sub_or_xor", FAM_LATTICE, 0x203, 0, 1},
  {"xor_double_complement", FAM_LATTICE, 4},
  {"xor_double_complement", FAM_LATTICE, 0x204, 0, 1},
  {"xor_all_bits_to_not", FAM_CANON, 0},
  {"xor_all_bits_to_not", FAM_CANON, 0x100, 0, 1},
  {"and_low_mask_to_zext", FAM_CANON, 1},
  {"and_low_mask_to_zext", FAM_CANON, 0x101, 0, 1},
  {"signed_compare_nonnegative", FAM_CANON, 2},
  {"signed_compare_nonnegative", FAM_CANON, 0x102, 0, 1},
  {"signed_compare_nonnegative", FAM_CANON, 3},
  {"signed_compare_nonnegative", FAM_CANON, 0x103, 0, 1},
  {"narrow_compare_extensions", FAM_ICMP_EXT,
   AIR_ZEXT | (AIR_CC_EQ << 8) | (1u << 16)},
  {"narrow_compare_extensions", FAM_ICMP_EXT,
   AIR_SEXT | (AIR_CC_SLT << 8) | (1u << 16)},
  {"narrow_compare_extensions", FAM_ICMP_EXT,
   AIR_ZEXT | (AIR_CC_EQ << 8), 0, 1},
  {"narrow_zext_compare", FAM_ICMP_EXT,
   AIR_ZEXT | (AIR_CC_SLT << 8) | (1u << 16)},
  {"narrow_sext_compare", FAM_ICMP_EXT,
   AIR_SEXT | (AIR_CC_SLT << 8) | (1u << 16)},
  {"narrow_masked_compare", FAM_MASKED_CMP, AIR_CC_SLT},
  {"narrow_masked_compare", FAM_MASKED_CMP, AIR_CC_SGE},
  {"narrow_mixed_extension_compare", FAM_MIXED_EXT, AIR_CC_EQ},
  {"narrow_mixed_extension_compare", FAM_MIXED_EXT, AIR_CC_NE},
  {"narrow_mixed_extension_compare", FAM_MIXED_EXT, AIR_CC_EQ | 0x100, 0, 1},
  {"narrow_shift_compare", FAM_SHR_CMP, AIR_CC_SLT},
  {"narrow_shift_compare", FAM_SHR_CMP, AIR_CC_SGE},
  {"narrow_cast_chain_compare", FAM_CHAIN_CMP, AIR_CC_EQ},
  {"narrow_cast_chain_compare", FAM_CHAIN_CMP, AIR_CC_SLT},
  {"mask_compare_to_or", FAM_MASK_OR_CMP, AIR_CC_EQ,
   RULE_STAT(AIR_RULE_STAT_mask_compare_to_or)},
  {"mask_compare_to_or", FAM_MASK_OR_CMP, AIR_CC_NE,
   RULE_STAT(AIR_RULE_STAT_mask_compare_to_or)},
  {"or_mask_compare_to_and", FAM_OR_MASK_CMP, AIR_CC_EQ,
   RULE_STAT(AIR_RULE_STAT_or_mask_compare_to_and)},
  {"or_mask_compare_to_and", FAM_OR_MASK_CMP, AIR_CC_NE,
   RULE_STAT(AIR_RULE_STAT_or_mask_compare_to_and)},
  {"shl_and_mask_compare", FAM_SHL_MASK_CMP, AIR_AND | (AIR_CC_EQ << 8)},
  {"shl_and_mask_compare", FAM_SHL_MASK_CMP, AIR_AND | (AIR_CC_NE << 8)},
  {"shr_mask_narrow", FAM_SHR_MASK_CMP, 0},
  {"roundtrip_shr_shl", FAM_SHR_SHL, 0},
  {"roundtrip_shl_shr", FAM_SHL_SHR, 0},
  {"mask_shift_chain", FAM_MASK_SHIFT_CHAIN, 0},
  {"add_literal_compare_commute", FAM_ADD_CMP, AIR_CC_EQ},
  {"add_literal_compare_commute", FAM_ADD_CMP, AIR_CC_NE},
  {"sub_literal_compare_commute", FAM_SUB_CMP, AIR_CC_EQ},
  {"sub_literal_compare_commute", FAM_SUB_CMP, AIR_CC_NE},
  /* Block-local generated rules: each entry must hit its matcher counter. */
  {"cancel_double_neg", FAM_DOUBLE, AIR_NEG, RULE_STAT(AIR_RULE_STAT_cancel_double_neg)},
  {"cancel_double_not", FAM_DOUBLE, AIR_BNOT, RULE_STAT(AIR_RULE_STAT_cancel_double_not)},
  {"fold_self_compare", FAM_SELF_CMP, 0, RULE_STAT(AIR_RULE_STAT_fold_self_compare)},
  {"combine_shl_shl", FAM_NESTED_SHIFT, AIR_SHL, RULE_STAT(AIR_RULE_STAT_combine_shl_shl)},
  {"combine_shr_shr", FAM_NESTED_SHIFT, AIR_SHR, RULE_STAT(AIR_RULE_STAT_combine_shr_shr)},
  {"combine_sar_sar", FAM_NESTED_SHIFT, AIR_SAR, RULE_STAT(AIR_RULE_STAT_combine_sar_sar)},
  {"udiv_pow2_shift", FAM_UDIV_POW2, 0, RULE_STAT(AIR_RULE_STAT_udiv_pow2_shift)},
  {"umod_pow2_mask", FAM_UMOD_POW2, 0, RULE_STAT(AIR_RULE_STAT_umod_pow2_mask)},
  {"drop_redundant_zext", FAM_NESTED_EXT, AIR_ZEXT, RULE_STAT(AIR_RULE_STAT_drop_redundant_zext)},
  {"drop_redundant_sext", FAM_NESTED_EXT, AIR_SEXT, RULE_STAT(AIR_RULE_STAT_drop_redundant_sext)},
  {"demorgan_and_to_nor", FAM_DEMORGAN, AIR_AND, RULE_STAT(AIR_RULE_STAT_demorgan_and_to_nor)},
  {"demorgan_or_to_nand", FAM_DEMORGAN, AIR_OR, RULE_STAT(AIR_RULE_STAT_demorgan_or_to_nand)},
  {"select_bits_by_mask", FAM_BIT_SELECT, 0, RULE_STAT(AIR_RULE_STAT_select_bits_by_mask)},
  {"divide_by_one", FAM_BIN_IMM, AIR_UDIV | (1u << 8)},
  {"signed_divide_by_one", FAM_BIN_IMM, AIR_SDIV | (1u << 8)},
  {"modulo_by_one", FAM_BIN_IMM, AIR_UMOD | (1u << 8)},
  {"signed_modulo_by_one", FAM_BIN_IMM, AIR_SMOD | (1u << 8)},
};

/* Returns nonzero when reference, rule-disabled and rule-enabled agree.
 * *rewrote reports that the e-graph actually changed the function. */
static int run_case(const ExprRule *rule, const uint64_t *replay, unsigned n,
                    int *rewrote) {
  current_rule = rule->rule;
  Feed in = {.replay = replay};
  Fn base;
  build(&in, &base, rule->family, rule->param);
  assert(!replay || in.n == n);
  uint64_t ref = eval(&base);
  Fn off;
  clone_into(&base, &off);
  AirSchedStats so = {0};
  assert(air_schedule(&off.f, NULL, AIR_TARGET_X64_SYSV, AIR_SCHED_MODE_FULL, &so));
  assert(air_valid(&off.f));
  uint64_t disabled = eval(&off);
  Fn on;
  clone_into(&base, &on);
  AirSchedStats sn = {0};
  assert(air_schedule(&on.f, NULL, AIR_TARGET_X64_SYSV, AIR_SCHED_MODE_EGRAPH, &sn));
  assert(air_valid(&on.f));
  uint64_t enabled = eval(&on);
  /* air_schedule does not run the block-local combine. Run its own pass on a
   * separate copy so e-graph shapes are not pre-simplified, and compare the
   * local result too. */
  Fn local;
  clone_into(&base, &local);
#if defined(AIR_RULES_STATS) && AIR_RULES_STATS
  unsigned long hits_before = rule->counter ? air_rule_hit_count(rule->counter - 1) : 0;
#else
  unsigned long hits_before = 0;
#endif
  AirAllocation alloc = {0};
  assert(air_optimize(&local.f, &alloc));
  free(alloc.last); free(alloc.reg); free(alloc.spill);
  assert(air_valid(&local.f));
  int local_changed = local.nv != base.nv ||
                      memcmp(local.v, base.v, local.nv * sizeof *local.v) != 0 ||
                      memcmp(&local.blk, &base.blk, sizeof local.blk) != 0;
  uint64_t combined = eval(&local);
#if defined(AIR_RULES_STATS) && AIR_RULES_STATS
  unsigned long hits_after = rule->counter ? air_rule_hit_count(rule->counter - 1) : 0;
  int countered = rule->counter && hits_after != hits_before;
#else
  int countered = 0;
#endif
  /* Bit 0: the e-graph rewrote. Bit 1: the block-local pass rewrote. */
  if (rewrote)
    *rewrote = (sn.egraph_rewrites != 0) | ((local_changed || countered) ? 2 : 0);
  return ref == disabled && ref == enabled && ref == combined;
}

static void fail_case(const ExprRule *rule, uint64_t *log, unsigned n) {
  static const uint64_t simple[] = {
    0, 1, 2, 3, 4, 7, 8, 15, 16, 31, 32, 63, 64, 255,
    UINT32_MAX, UINT64_MAX
  };
  int changed = 1;
  while (changed) {
    changed = 0;
    for (unsigned i = 0; i < n; i++) {
      uint64_t keep = log[i];
      for (unsigned c = 0; c < sizeof simple / sizeof *simple; c++) {
        if (simple[c] >= keep) continue;
        log[i] = simple[c];
        if (!run_case(rule, log, n, NULL)) {
          changed = 1;
          break;
        }
        log[i] = keep;
      }
    }
  }
  printf("MISCOMPILE rule %s: minimized inputs = [", rule->rule);
  for (unsigned i = 0; i < n; i++)
    printf("%s0x%" PRIx64, i ? ", " : "", log[i]);
  printf("]\n");
  fflush(stdout);
  assert(!"AIRRules differential harness found a miscompile");
}

/* ---- CFG: jump threading ---------------------------------------------- */

static void check_jump_forwarding(void) {
  AirValue v[] = {
    {.op = AIR_ARG, .type = AIR_U64, .imm = 0},
    {.op = AIR_IMM, .type = AIR_U64, .imm = 7},
    {.op = AIR_ADD, .type = AIR_U64, .a = 0, .b = 1},
  };
  AirBlock blocks[] = {
    {.start = 0, .end = 0, .exit = AIR_JMP, .target = 1},
    {.start = 0, .end = 0, .exit = AIR_JMP, .target = 2},
    {.start = 0, .end = 3, .exit = AIR_RET, .result = 2},
  };
  uint8_t pf64[] = {0};
  AirFunction f = {.v = v, .nv = 3, .vcap = 3, .block = blocks, .nb = 3, .bcap = 3,
                   .argc = 1, .param_f64 = pf64};
  assert(air_valid(&f));
  uint64_t arg = 5, before = 0, after = 0;
  assert(air_interpret_scalar(&f, &arg, 1, 1000, &before) == AIR_INTERPRET_OK);
  unsigned empty_next[3] = {1, 2, UINT32_MAX};
  unsigned last[3] = {0, 0, 1};
  AirAllocation alloc = {.last = last, .cap = 3};
  const unsigned exit_var[3] = {UINT32_MAX, UINT32_MAX, UINT32_MAX};
  const uint64_t exit_imm[3] = {0, 0, 0};
  air_thread_jumps(&f, &alloc, exit_var, exit_imm, empty_next);
  assert(blocks[0].exit == AIR_JMP && blocks[0].target == 2);
  assert(blocks[1].exit == AIR_NEXT && blocks[1].target == 0);
  assert(air_valid(&f));
  assert(air_interpret_scalar(&f, &arg, 1, 1000, &after) == AIR_INTERPRET_OK);
  assert(before == after);
  /* A near miss: the empty-block table says the source is not empty. */
  blocks[0].exit = AIR_JMP;
  blocks[0].target = 2;
  assert(air_valid(&f));
  empty_next[0] = UINT32_MAX;
  empty_next[1] = UINT32_MAX;
  air_thread_jumps(&f, &alloc, exit_var, exit_imm, empty_next);
  assert(blocks[0].exit == AIR_JMP && blocks[0].target == 2);
  printf("AIR_RULE_DIFFERENTIAL_CFG_PASS jump_forwarding\n");
}

/* ---- CFG: checked adapters ------------------------------------------- */

typedef struct {
  AirValue v[MAXV];
  AirBlock blk[MAXB];
  AirVar vars[MAXVAR];
  uint8_t pf64[4];
  uint32_t counts[MAXB];
  uint16_t probs[MAXB];
  AirFunction f;
} Cfg;

static void cfg_clone(Cfg *dst, const AirFunction *src) {
  memset(dst, 0, sizeof *dst);
  assert(src->nv <= MAXV && src->nb <= MAXB && src->nvars <= MAXVAR &&
         src->ncalls == 0 && src->npins == 0);
  memcpy(dst->v, src->v, src->nv * sizeof *src->v);
  memcpy(dst->blk, src->block, src->nb * sizeof *src->block);
  if (src->nvars) memcpy(dst->vars, src->vars, src->nvars * sizeof *src->vars);
  dst->f = *src;
  dst->f.v = dst->v;
  dst->f.block = dst->blk;
  dst->f.vcap = MAXV;
  dst->f.bcap = MAXB;
  dst->f.vars = src->nvars ? dst->vars : NULL;
  dst->f.varcap = src->nvars ? MAXVAR : 0;
  dst->f.block_counts = NULL;
  dst->f.branch_prob = NULL;
}

static uint64_t cfg_eval(const AirFunction *f, const uint64_t *args, unsigned argc) {
  uint64_t out = 0;
  AirInterpretStatus st = air_interpret_scalar(f, args, argc, 1000000, &out);
  if (st != AIR_INTERPRET_OK) {
    fprintf(stderr, "interpreter rejected CFG fixture: status %d\n", (int)st);
    assert(0);
  }
  return out;
}

static void cfg_intact(const Cfg *snap, const Cfg *now, const char *what) {
  assert(snap->f.nv == now->f.nv && snap->f.nb == now->f.nb);
  assert(!memcmp(snap->v, now->v, snap->f.nv * sizeof *snap->v));
  assert(!memcmp(snap->blk, now->blk, snap->f.nb * sizeof *snap->blk));
  (void)what;
}

typedef struct {
  const char *name;
  const char *text;
  void (*positive_prep)(AirFunction *);
  int (*positive_call)(AirFunction *, AirAllocation *);
  void (*near_prep)(AirFunction *);
  int (*near_call)(AirFunction *, AirAllocation *);
} CfgCase;

static void cfg_case(const CfgCase *c, Rng *rng) {
  AirTextProgram *p = air_text_parse(c->text, strlen(c->text), NULL);
  assert(p);
  AirFunction *base = air_text_function(p);
  assert(air_valid(base));
  unsigned argc = base->argc < 4 ? base->argc : 4;
  for (unsigned t = 0; t < TRIALS; t++) {
    uint64_t args[4] = {0, 0, 0, 0};
    for (unsigned i = 0; i < argc; i++) args[i] = rng_next(rng) % 32;
    Cfg work;
    cfg_clone(&work, base);
    if (c->positive_prep) c->positive_prep(&work.f);
    Cfg snap;
    cfg_clone(&snap, &work.f);
    uint64_t before = cfg_eval(&work.f, args, argc);
    unsigned last[MAXV];
    AirAllocation alloc = {.last = last, .cap = MAXV};
    int accepted = c->positive_call(&work.f, &alloc);
    if (accepted) {
      assert(air_valid(&work.f));
      uint64_t after = cfg_eval(&work.f, args, argc);
      if (after != before) {
        printf("MISCOMPILE cfg rule %s: minimized args = [", c->name);
        for (unsigned i = 0; i < argc; i++) printf("%s%" PRIu64, i ? ", " : "", args[i]);
        printf("] before=%" PRIu64 " after=%" PRIu64 "\n", before, after);
        assert(!"AIRRules CFG differential harness found a miscompile");
      }
    } else {
      cfg_intact(&snap, &work, c->name);
    }
    Cfg near;
    cfg_clone(&near, base);
    if (c->near_prep) c->near_prep(&near.f);
    Cfg near_snap;
    cfg_clone(&near_snap, &near.f);
    AirAllocation near_alloc = {.last = last, .cap = MAXV};
    assert(!c->near_call(&near.f, &near_alloc));
    cfg_intact(&near_snap, &near, c->name);
  }
  air_text_free(p);
  printf("AIR_RULE_DIFFERENTIAL_CFG_PASS %s\n", c->name);
}

/* -- taken / natural loop bypass (test_air_cfg_optin.c fixture) -- */
enum { TK_HOT = 2, TK_EXIT = 3, TK_OTHER = 4, TK_HEAD = 5, TK_VIA = 7, TK_NB = 8 };
static const char taken_text[] =
  "air 3\nfn sum u64 u64\nslot u64\nslot u64\n"
  "block 0\n"
  "0 = arg u64 0 0 0 0 0\n"
  "1 = vset u64 0 0 0 0 0\n"
  "2 = imm u64 0 0 0 0 0\n"
  "3 = vset u64 2 0 0 0 1\n"
  "jnz 0 5\n"
  "block 1\n4 = imm u64 0 0 0 0 0\nret 4\n"
  "block 2\n"
  "5 = vget u64 0 0 0 0 0\n"
  "6 = vget u64 0 0 0 0 1\n"
  "7 = add u64 5 6 0 0 0\n"
  "8 = vset u64 7 0 0 0 1\n"
  "9 = imm u64 0 0 0 0 1\n"
  "10 = sub u64 5 9 0 0 0\n"
  "11 = vset u64 10 0 0 0 0\n"
  "jnz 10 7\n"
  "block 3\n12 = vget u64 0 0 0 0 1\nret 12\n"
  "block 4\n"
  "13 = vget u64 0 0 0 0 0\n"
  "14 = vget u64 0 0 0 0 1\n"
  "15 = add u64 13 14 0 0 0\n"
  "16 = vset u64 15 0 0 0 1\n"
  "17 = imm u64 0 0 0 0 1\n"
  "18 = sub u64 13 17 0 0 0\n"
  "19 = vset u64 18 0 0 0 0\n"
  "jnz 18 7\n"
  "block 5\n"
  "20 = vget u64 0 0 0 0 0\n"
  "21 = imm u64 0 0 0 0 1\n"
  "22 = and u64 20 21 0 0 0\n"
  "jnz 22 2\n"
  "block 6\njmp 4\n"
  "block 7\njmp 5\n";

static void taken_prep(AirFunction *f) {
  /* The fixture's intentional metadata contract. */
  f->block[TK_VIA].line = 0;
  f->block[TK_HOT].line = 621;
  f->block[TK_EXIT].line = 622;
  f->v[f->block[TK_HOT].result].debug_location = 123;
}

static int taken_call(AirFunction *f, AirAllocation *alloc) {
  (void)alloc;
  return air_rewrite_natural_taken(f, TK_HOT);
}

static int taken_near(AirFunction *f, AirAllocation *alloc) {
  (void)alloc;
  return air_rewrite_natural_taken(f, TK_OTHER);
}

/* -- repeated test at a forward join (test_air_cfg_repeated_join.c) -- */
enum { RJ_XTEST = 2, RJ_JOIN = 6 };
static const char repeated_text[] =
  "air 3\nfn join u64 u64 u64 u64\nslot u64\n"
  "block 0\n0 = arg u64 0 0 0 0 0\njnz 0 4\n"
  "block 1\n1 = arg u64 0 0 0 0 1\n2 = vset u64 1 0 0 0 0\nnext\n"
  "block 2\n3 = vget u64 0 0 0 0 0\n4 = imm u64 0 0 0 0 9\n"
  "5 = icmp bool 3 4 0 6 0\njnz 5 6\n"
  "block 3\n6 = imm u64 0 0 0 0 49153\nret 6\n"
  "block 4\n7 = arg u64 0 0 0 0 2\n8 = vset u64 7 0 0 0 0\nnext\n"
  "block 5\n9 = vget u64 0 0 0 0 0\n10 = imm u64 0 0 0 0 9\n"
  "11 = icmp bool 9 10 0 9 0\njnz 11 8\n"
  "block 6\n12 = vget u64 0 0 0 0 0\n13 = imm u64 0 0 0 0 9\n"
  "14 = icmp bool 12 13 0 6 0\njnz 14 9\n"
  "block 7\n15 = imm u64 0 0 0 0 49155\nret 15\n"
  "block 8\n16 = imm u64 0 0 0 0 49154\nret 16\n"
  "block 9\n17 = vget u64 0 0 0 0 0\nret 17\n";

static int repeated_call(AirFunction *f, AirAllocation *alloc) {
  return air_rewrite_repeated_test_join(f, alloc, RJ_JOIN);
}

static void repeated_near_prep(AirFunction *f) {
  f->v[5].aux = AIR_CC_SLT; /* signed edge cannot prove unsigned-varying input */
}

/* -- live-slot bridge (test_air_cfg_bridge_branch.c) -- */
enum { BR_SOURCE = 0, BR_RIGHT = 4, BR_RIGHT_TEST = 6, BR_NB = 10 };
static const char bridge_text[] =
  "air 3\nfn bridge u64 u64\nslot u64\nslot u64\n"
  "block 0\n"
  "0 = arg u64 0 0 0 0 0\n"
  "1 = vset u64 0 0 0 0 0\n"
  "2 = vget u64 0 0 0 0 0\n"
  "3 = imm u64 0 0 0 0 10\n"
  "4 = icmp bool 2 3 0 6 0\n"
  "jnz 4 4\n"
  "block 1\n"
  "5 = vget u64 0 0 0 0 0\n"
  "6 = imm u64 0 0 0 0 200\n"
  "7 = add u64 5 6 0 0 0\n"
  "8 = vset u64 7 0 0 0 1\n"
  "next\n"
  "block 2\n"
  "9 = vget u64 0 0 0 0 0\n"
  "10 = imm u64 0 0 0 0 10\n"
  "11 = icmp bool 9 10 0 6 0\n"
  "12 = nop u64 0 0 0 0 0\n"
  "jnz 11 9\n"
  "block 3\n"
  "13 = vget u64 0 0 0 0 1\n"
  "14 = imm u64 0 0 0 0 2000\n"
  "15 = add u64 13 14 0 0 0\n"
  "ret 15\n"
  "block 4\n"
  "16 = vget u64 0 0 0 0 0\n"
  "17 = imm u64 0 0 0 0 100\n"
  "18 = add u64 16 17 0 0 0\n"
  "19 = vset u64 18 0 0 0 1\n"
  "jmp 6\n"
  "block 5\n20 = imm u64 0 0 0 0 501\nret 20\n"
  "block 6\n"
  "21 = imm u64 0 0 0 0 25\n"
  "22 = nop u64 0 0 0 0 0\n"
  "23 = vget u64 0 0 0 0 0\n"
  "24 = imm u64 0 0 0 0 20\n"
  "25 = icmp bool 23 24 0 6 0\n"
  "26 = nop u64 0 0 0 0 0\n"
  "jnz 25 8\n"
  "block 7\n"
  "27 = vget u64 0 0 0 0 1\n"
  "28 = imm u64 0 0 0 0 4000\n"
  "29 = add u64 27 28 0 0 0\n"
  "ret 29\n"
  "block 8\n"
  "30 = vget u64 0 0 0 0 1\n"
  "31 = imm u64 0 0 0 0 1000\n"
  "32 = add u64 30 31 0 0 0\n"
  "ret 32\n"
  "block 9\n"
  "33 = vget u64 0 0 0 0 1\n"
  "34 = imm u64 0 0 0 0 8000\n"
  "35 = add u64 33 34 0 0 0\n"
  "ret 35\n";

static int bridge_call(AirFunction *f, AirAllocation *alloc) {
  return air_rewrite_bridge_branch(f, alloc, BR_SOURCE, AIR_CFG_EDGE_TAKEN,
                                   BR_RIGHT, BR_RIGHT_TEST);
}

static int bridge_near(AirFunction *f, AirAllocation *alloc) {
  /* The named arm does not belong to the selected bridge block. */
  return air_rewrite_bridge_branch(f, alloc, BR_SOURCE, AIR_CFG_EDGE_NOT_TAKEN,
                                   BR_RIGHT, BR_RIGHT_TEST);
}

/* -- PHI operands (test_air_cfg_slot_join.c dynamic_phi) -- */
enum { PP_JOIN = 8, PP_READ = 26 };
static const char phi_operands_text[] =
  "air 3\nfn dynphi i64 u64 i64 i64 i64\nslot i64\n"
  "block 0\n0 = arg u64 0 0 0 0 0\njnz 0 4\n"
  "block 1\n1 = arg i64 0 0 0 0 1\n2 = sext i64 1 0 0 1 0\n"
  "3 = imm i64 0 0 0 0 5\n4 = add i64 2 3 0 0 0\n"
  "5 = vset i64 4 0 0 0 0\n6 = arg u64 0 0 0 0 0\njnz 6 9\n"
  "block 2\njmp 8\n"
  "block 3\n7 = imm i64 0 0 0 0 44\n8 = vset i64 7 0 0 0 0\njmp 8\n"
  "block 4\n9 = arg u64 0 0 0 0 0\n10 = imm u64 0 0 0 0 1\n"
  "11 = icmp bool 9 10 0 0 0\njnz 11 6\n"
  "block 5\n12 = arg i64 0 0 0 0 3\n13 = sext i64 12 0 0 2 0\n"
  "14 = imm i64 0 0 0 0 3\n15 = mul i64 13 14 0 0 0\n"
  "16 = vset i64 15 0 0 0 0\n17 = arg u64 0 0 0 0 0\njnz 17 8\n"
  "block 6\n18 = arg i64 0 0 0 0 2\n19 = sext i64 18 0 0 4 0\n"
  "20 = imm i64 0 0 0 0 7\n21 = sub i64 19 20 0 0 0\n"
  "22 = vset i64 21 0 0 0 0\njmp 7\n"
  "block 7\n23 = arg u64 0 0 0 0 0\n24 = imm u64 0 0 0 0 1\n"
  "25 = icmp bool 23 24 0 1 0\njnz 25 9\n"
  "block 8\n26 = vget i64 0 0 0 0 0\nret 26\n"
  "block 9\n27 = imm i64 0 0 0 0 99\nret 27\n";

static int phi_operands_call(AirFunction *f, AirAllocation *alloc) {
  AirCfgPhiOperands fact;
  (void)alloc;
  return air_match_phi_operands(f, PP_JOIN, PP_READ, &fact) &&
         air_cfg_phi_operands_current(f, &fact) && fact.count == 3;
}

static int phi_operands_near(AirFunction *f, AirAllocation *alloc) {
  AirCfgPhiOperands fact;
  (void)alloc;
  return air_match_phi_operands(f, PP_JOIN, PP_READ + 1, &fact);
}

/* -- PHI literal branch (test_air_cfg_slot_join.c phi_branch) -- */
enum { PB_JOIN = 5 };
static const char phi_branch_text[] =
  "air 3\nfn phibr u64 u64 u64 u64 u64\nslot u64\n"
  "block 0\n0 = arg u64 0 0 0 0 0\njnz 0 3\n"
  "block 1\n1 = arg u64 0 0 0 0 3\n2 = arg u64 0 0 0 0 1\n"
  "3 = imm u64 0 0 0 0 1\n4 = or u64 2 3 0 0 0\n"
  "5 = vset u64 4 0 0 0 0\njmp 5\n"
  "block 2\n6 = imm u64 0 0 0 0 88\nret 6\n"
  "block 3\n7 = arg u64 0 0 0 0 2\n8 = imm u64 0 0 0 0 16\n"
  "9 = or u64 7 8 0 0 0\n10 = vset u64 9 0 0 0 0\njmp 5\n"
  "block 4\n11 = imm u64 0 0 0 0 0\n12 = vset u64 11 0 0 0 0\njmp 5\n"
  "block 5\n13 = arg u64 0 0 0 0 3\n14 = imm u64 0 0 0 0 73\n"
  "15 = nop u64 0 0 0 0 0\n16 = vget u64 0 0 0 0 0\n"
  "17 = imm u64 0 0 0 0 0\n18 = icmp bool 16 17 0 1 0\njnz 18 7\n"
  "block 6\n19 = imm u64 0 0 0 0 99\nret 19\n"
  "block 7\n20 = vget u64 0 0 0 0 0\nret 20\n";

static int phi_branch_call(AirFunction *f, AirAllocation *alloc) {
  return air_rewrite_phi_literal_branch(f, alloc, PB_JOIN);
}

static void phi_branch_near_prep(AirFunction *f) {
  f->v[17].imm = 1; /* join no longer compares against zero */
}

/* Both incoming edges reach the header through a local test of the same
 * slot: the preheader on its fallthrough arm, the latch on its taken arm.
 * Fixture shared with test_air_cfg_slot_join.c so the adapter sees the same
 * graph here and there. */
enum { LT_PRE = 0, LT_HEAD = 1, LT_EXIT = 2, LT_BODY = 3, LT_DONE = 4 };
static const char loop_test_evidence[] =
  "air 3\nfn looptest u64 u64\nslot u64\n"
  "block 0\n"
  "0 = arg u64 0 0 0 0 0\n"
  "1 = vset u64 0 0 0 0 0\n"
  "2 = vget u64 0 0 0 0 0\n"
  "3 = imm u64 0 0 0 0 0\n"
  "4 = icmp bool 2 3 0 0 0\n"
  "jnz 4 2\n"
  "block 1\n"
  "5 = vget u64 0 0 0 0 0\n"
  "6 = imm u64 0 0 0 0 0\n"
  "7 = icmp bool 5 6 0 1 0\n"
  "jnz 7 3\n"
  "block 2\n"
  "8 = imm u64 0 0 0 0 42\n"
  "ret 8\n"
  "block 3\n"
  "9 = vget u64 0 0 0 0 0\n"
  "10 = imm u64 0 0 0 0 1\n"
  "11 = sub u64 9 10 0 0 0\n"
  "12 = and u64 9 11 0 0 0\n"
  "13 = vset u64 12 0 0 0 0\n"
  "14 = vget u64 0 0 0 0 0\n"
  "15 = imm u64 0 0 0 0 0\n"
  "16 = icmp bool 14 15 0 1 0\n"
  "jnz 16 1\n"
  "block 4\n"
  "17 = imm u64 0 0 0 0 7\n"
  "ret 17\n";

static int cfg_loop_test_call(AirFunction *f, AirAllocation *alloc) {
  AirCfgLoopTest proof;
  if (!air_cfg_prove_loop_test(f, LT_HEAD, &proof)) return 0;
  return air_cfg_commit_loop_test(f, alloc, &proof);
}

static void cfg_loop_test_near_prep(AirFunction *f) {
  f->v[4].aux = AIR_CC_NE; /* Fallthrough into the header now proves false. */
}

static int cfg_edge_split_call(AirFunction *f, AirAllocation *alloc) {
  AirCfgEdgeSplit proof;
  (void)alloc;
  if (!air_cfg_prove_edge_split(f, 3, 1, &proof)) return 0;
  return air_cfg_commit_edge_split(f, &proof);
}

static void cfg_edge_split_near_prep(AirFunction *f) {
  f->block[3].target = 2; /* The proved arm moved before commit. */
}

/* Two predecessors deliver the same exact value; retargeting one arm into
 * the empty bridge merges them. Fixture shared with test_air_cfg_slot_join.c. */
static const char phi_merge_text[] =
  "air 3\nfn phimerge u64 u64\nslot u64\n"
  "block 0\n"
  "0 = arg u64 0 0 0 0 0\n"
  "1 = vset u64 0 0 0 0 0\n"
  "jnz 0 2\n"
  "block 1\n"
  "jmp 2\n"
  "block 2\n"
  "2 = vget u64 0 0 0 0 0\n"
  "3 = imm u64 0 0 0 0 0\n"
  "4 = icmp bool 2 3 0 1 0\n"
  "jnz 4 4\n"
  "block 3\n"
  "5 = imm u64 0 0 0 0 7\n"
  "ret 5\n"
  "block 4\n"
  "6 = imm u64 0 0 0 0 9\n"
  "ret 6\n";

static int cfg_phi_merge_call(AirFunction *f, AirAllocation *alloc) {
  AirCfgPhiMerge proof;
  (void)alloc;
  if (!air_cfg_prove_phi_merge(f, 2, 2, 0, 1, &proof)) return 0;
  return air_cfg_commit_phi_merge(f, &proof);
}

static void cfg_phi_merge_near_prep(AirFunction *f) {
  f->block[1].target = 3; /* The bridge no longer reaches the join. */
}

static void check_cfg_rules(Rng *rng) {
  const CfgCase cases[] = {
    {"taken_natural_bypass", taken_text, taken_prep, taken_call, NULL, taken_near},
    {"repeated_test_join", repeated_text, NULL, repeated_call,
     repeated_near_prep, repeated_call},
    {"bridge_slot_branch", bridge_text, NULL, bridge_call, NULL, bridge_near},
    {"phi_slot_operands", phi_operands_text, NULL, phi_operands_call, NULL,
     phi_operands_near},
    {"phi_literal_branch", phi_branch_text, NULL, phi_branch_call,
     phi_branch_near_prep, phi_branch_call},
    {"loop_test_header", loop_test_evidence, NULL, cfg_loop_test_call,
     cfg_loop_test_near_prep, cfg_loop_test_call},
    {"edge_split_bridge", loop_test_evidence, NULL, cfg_edge_split_call,
     cfg_edge_split_near_prep, cfg_edge_split_call},
    {"phi_merge_bridge", phi_merge_text, NULL, cfg_phi_merge_call,
     cfg_phi_merge_near_prep, cfg_phi_merge_call},
  };
  for (unsigned i = 0; i < sizeof cases / sizeof *cases; i++) cfg_case(&cases[i], rng);
}

static uint64_t target_mix(uint64_t h, uint64_t x) {
  return h ^ (x + UINT64_C(0x9e3779b97f4a7c15) + (h << 6) + (h >> 2));
}

/* Every generated target decision over a fixed boundary corpus. The digest is
 * printed so the bootstrap and generated embeddings can be compared exactly;
 * a differing decision changes it. */
static void check_target_rules(void) {
  static const uint64_t corpus[] = {
    0, 1, 2, 3, 4, 7, 8, 15, 16, 31, 32, 63, 64, 127, 128, 255, 256,
    511, 512, 1023, 1024, 2047, 2048, 4095, 4096, 0x7fff, 0x8000,
    0xffff, 0x10000, 0x7ffff, 0x80000, 0xfffff, 0x100000,
    UINT32_MAX, UINT64_C(0x80000000), UINT64_C(0xffffffff00000000),
    INT64_MAX, UINT64_C(0x8000000000000000), UINT64_MAX
  };
  unsigned decisions = 0;
  uint64_t digest = UINT64_C(0xcbf29ce484222325);
#define DECIDE(expr) \
  do { digest = target_mix(digest, (uint64_t)(int64_t)(expr)); decisions++; } while (0)
  for (unsigned i = 0; i < sizeof corpus / sizeof *corpus; i++) {
    uint64_t x = corpus[i];
    DECIDE(air_x64_target_x64_add_imm_lea(x));
    DECIDE(air_x64_target_x64_sub_imm_lea(x));
    DECIDE(air_x64_target_x64_add_reg_lea(x));
    DECIDE(air_x64_target_x64_cmp_zero_test(x));
    DECIDE(air_a64_target_a64_shift_imm(x));
    DECIDE(air_a64_target_a64_add_sub_imm(x));
    DECIDE(air_a64_target_a64_logic_imm(x));
    DECIDE(air_a64_target_a64_test_bit(x));
    DECIDE(air_a64_target_a64_cmp_imm(x));
    DECIDE(air_rv64_target_rv64_shift_imm(x));
    DECIDE(air_rv64_target_rv64_andi_mask(x));
    DECIDE(air_rv64_target_rv64_addi_offset(x));
    DECIDE(air_rv64_target_rv64_mul_short(x));
    DECIDE(air_s390x_target_s390x_shift_imm(x));
    DECIDE(air_s390x_target_s390x_add_imm16(x));
    DECIDE(air_s390x_target_s390x_add_imm32(x));
    DECIDE(air_s390x_target_s390x_address_disp20(x));
    DECIDE(air_e2k_target_e2k_commute_immediate(x));
    DECIDE(air_e2k_target_e2k_invert_compare(x));
    DECIDE(air_e2k_target_e2k_strength_reduce_power(x));
    static const uint64_t widths[] = {1, 2, 4, 8};
    for (unsigned w = 0; w < sizeof widths / sizeof *widths; w++)
      DECIDE(air_x64_target_x64_store_immediate(widths[w], x));
  }
#undef DECIDE
  printf("AIR_RULE_DIFFERENTIAL_TARGET_PASS functions=21 decisions=%u "
         "digest=%016" PRIx64 "\n", decisions, digest);
}

/* Register packets are generated as fixed allocation facts, not matcher
 * bodies; digest every exported field so the snapshot and the build-tree
 * header must agree exactly. */
static void check_register_rules(void) {
  uint64_t digest = UINT64_C(0xcbf29ce484222325);
  unsigned fields = 0;
#define FIELD(x) \
  do { digest = target_mix(digest, (uint64_t)(x)); fields++; } while (0)
  FIELD(AIR_X64_WORD_DIV_LOW_GPR);
  FIELD(AIR_X64_WORD_DIV_HIGH_GPR);
  FIELD(AIR_X64_WORD_DIV_QUOTIENT_GPR);
  FIELD(AIR_X64_WORD_DIV_FIXED_MASK);
  FIELD(AIR_X64_WORD_DIV_DIVISOR_EXCLUDED_MASK);
#undef FIELD
  printf("AIR_RULE_DIFFERENTIAL_REGISTER_PASS fields=%u digest=%016" PRIx64 "\n",
         fields, digest);
}

/* Frame-reload draft: the generated availability/ownership/effect decisions
 * over a fixed corpus plus tiny synthetic frame functions. */
static void check_frame_rules(void) {
  static const unsigned widths[] = {0, 1, 2, 3, 4, 8, 16};
  uint64_t digest = UINT64_C(0xcbf29ce484222325);
  unsigned decisions = 0;
#define DECIDE(expr) \
  do { digest = target_mix(digest, (uint64_t)(int64_t)(expr)); decisions++; } while (0)
  for (unsigned prior_mode = 0; prior_mode < 3; prior_mode++)
    for (unsigned mode = 0; mode < 3; mode++)
      for (unsigned w = 0; w < sizeof widths / sizeof *widths; w++)
        for (unsigned prior_zext = 0; prior_zext < 2; prior_zext++)
          for (unsigned zext = 0; zext < 2; zext++)
            for (unsigned distance = 0; distance <= 20; distance++)
              DECIDE(air_rule_frame_cached_load_available(
                  prior_mode, mode, widths[w], prior_zext, zext, distance));
  for (unsigned mask = 0; mask < 128; mask++)
    DECIDE(air_rule_frame_effect_preserves_entry(
        mask & 1, mask & 2, mask & 4, mask & 8, mask & 16, mask & 32, mask & 64));
  /* Two zero-extending 4-byte loads of one aligned private slot, then the
   * rejected shapes: a non-zero-extending load, a misaligned slot. */
  AirValue pv[] = {
    {.op = AIR_FRAME_ADDR, .type = AIR_U64, .imm = (uint64_t)-4},
    {.op = AIR_LOAD, .type = AIR_U64, .a = 0, .aux = 4},
    {.op = AIR_LOAD, .type = AIR_U64, .a = 0, .aux = 4},
  };
  AirFunction pf = {.v = pv, .nv = 3, .frame_size = 8};
  int64_t offset = 0;
  DECIDE(air_rule_frame_private_load_pair(&pf, 1, 2, &offset));
  pv[1].aux = 5;
  DECIDE(air_rule_frame_private_load_pair(&pf, 1, 2, &offset));
  pv[1].aux = 4;
  pv[0].imm = (uint64_t)-3;
  DECIDE(air_rule_frame_private_load_pair(&pf, 1, 2, &offset));
  pv[0].imm = (uint64_t)-4;
  /* One 8-byte private store followed by the exact load, then a width
   * mismatch and a signed-extension flag the forwarding rule rejects. */
  AirValue sv[] = {
    {.op = AIR_FRAME_ADDR, .type = AIR_U64, .imm = (uint64_t)-8},
    {.op = AIR_IMM, .type = AIR_U64, .imm = 123},
    {.op = AIR_STORE, .type = AIR_I64, .a = 0, .b = 1, .aux = 8},
    {.op = AIR_LOAD, .type = AIR_U64, .a = 0, .aux = 8},
  };
  AirFunction sf = {.v = sv, .nv = 4, .frame_size = 16};
  DECIDE(air_rule_frame_private_store_load(&sf, 2, 3, &offset));
  sv[2].aux = 4;
  DECIDE(air_rule_frame_private_store_load(&sf, 2, 3, &offset));
  sv[2].aux = 8;
  sv[3].aux = 9;
  DECIDE(air_rule_frame_private_store_load(&sf, 2, 3, &offset));
#undef DECIDE
  printf("AIR_RULE_DIFFERENTIAL_FRAME_PASS decisions=%u digest=%016" PRIx64 "\n",
         decisions, digest);
}

int main(void) {
  Rng rng = {.s = UINT64_C(0x9e3779b97f4a7c15)};
  unsigned cases = 0, rewrites = 0, local_rewrites = 0;
  for (unsigned r = 0; r < sizeof EXPR_RULES / sizeof *EXPR_RULES; r++) {
    const ExprRule *rule = &EXPR_RULES[r];
    unsigned fired = 0, local_fired = 0;
    for (unsigned t = 0; t < TRIALS; t++) {
      Feed in = {.rng = &rng};
      Fn scratch;
      build(&in, &scratch, rule->family, rule->param);
      int rewrote = 0;
      if (!run_case(rule, in.log, in.n, &rewrote))
        fail_case(rule, in.log, in.n);
      cases++;
      fired += (rewrote & 1) != 0;
      local_fired += (rewrote & 2) != 0;
    }
    rewrites += fired != 0;
    local_rewrites += local_fired != 0;
    if (rule->near_miss) {
      if (fired || local_fired)
        printf("AIR_RULE_DIFFERENTIAL_OVERBROAD %s\n", rule->rule);
      else
        printf("AIR_RULE_DIFFERENTIAL_NEAR_MISS %s\n", rule->rule);
    } else if (!fired && !local_fired) {
      printf("AIR_RULE_DIFFERENTIAL_UNFIRED %s\n", rule->rule);
    } else {
      printf("AIR_RULE_DIFFERENTIAL_FIRED %s egraph=%u local=%u/%u\n", rule->rule,
             fired, local_fired, (unsigned)TRIALS);
    }
  }
  check_jump_forwarding();
  check_cfg_rules(&rng);
  check_target_rules();
  check_register_rules();
  check_frame_rules();
  printf("AIR_RULE_DIFFERENTIAL_PASS expr_rules=%u cases=%u "
         "rules_with_egraph_rewrite=%u rules_with_local_rewrite=%u\n",
         (unsigned)(sizeof EXPR_RULES / sizeof *EXPR_RULES), cases, rewrites,
         local_rewrites);
  return 0;
}
