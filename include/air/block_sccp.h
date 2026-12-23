/* Sparse conditional constant propagation over AIR's block SSA.
 *
 * The lattice is UNSEEN (no information yet) < CONSTANT < OVERDEFINED.
 * Variables are AIR's only phi source (block_ssa.h), so a block's entry state
 * is the meet of its executable predecessors' exit states and a JNZ whose
 * condition is a constant marks only the taken edge executable.  Values are
 * evaluated in block order and their lattice is joined monotonically, so the
 * result is the usual SCCP least fixed point.
 *
 * Opt-in: set AIWN_SCCP=1.  With the flag unset air_sccp() is never called and
 * the pipeline output is unchanged (byte-identical default path).
 *
 * Only exact AIR semantics are folded: wrapping add/sub/mul, bitwise ops,
 * comparisons, zero/sign extension and shifts below the operand width.
 * Signed division (INT64_MIN / -1 traps), division by zero and out-of-range
 * shifts are never folded, so wrapping and trap behaviour cannot change. */
#pragma once
#include "block_ssa.h"

typedef struct {
  unsigned folds, branches, blocks;
} AirSccpStats;

enum {
  AIR_SCCP_UNSEEN = 0,
  AIR_SCCP_CONST = 1,
  AIR_SCCP_OVER = 2,
  AIR_SCCP_MAX_VARS = 64
};

typedef struct {
  uint8_t kind;
  AirType type;
  uint64_t imm;
} AirSccpLat;

static inline AirSccpLat air_sccp_const(AirType type, uint64_t imm) {
  AirSccpLat l = {.kind = AIR_SCCP_CONST, .type = type, .imm = imm};
  return l;
}
static inline AirSccpLat air_sccp_over(void) {
  AirSccpLat l = {.kind = AIR_SCCP_OVER};
  return l;
}
static inline AirSccpLat air_sccp_meet(AirSccpLat x, AirSccpLat y) {
  if (x.kind == AIR_SCCP_UNSEEN)
    return y;
  if (y.kind == AIR_SCCP_UNSEEN)
    return x;
  if (x.kind == AIR_SCCP_CONST && y.kind == AIR_SCCP_CONST &&
      x.imm == y.imm && x.type == y.type)
    return x;
  return air_sccp_over();
}

/* Exact, target-independent folds. Returns 0 for every operation whose value
 * would depend on trapping, undefined or target-masked behaviour. */
static inline int air_sccp_fold(AirOp op, int aux, uint64_t a, uint64_t b,
                                uint64_t *out) {
  switch (op) {
  case AIR_COPY: *out = a; return 1;
  case AIR_ADD: *out = a + b; return 1; /* 64-bit wrap is AIR's integer value */
  case AIR_SUB: *out = a - b; return 1;
  case AIR_MUL: *out = a * b; return 1;
  case AIR_AND: *out = a & b; return 1;
  case AIR_OR: *out = a | b; return 1;
  case AIR_XOR: *out = a ^ b; return 1;
  case AIR_BNOT: *out = ~a; return 1;
  case AIR_NEG: *out = (uint64_t)0 - a; return 1;
  case AIR_ZERO: *out = a == 0; return 1;
  /* The target emitters mask or saturate shifts differently; only fold a
   * shift whose count is inside the operand width. */
  case AIR_SHL: if (b >= 64) return 0; *out = a << b; return 1;
  case AIR_SHR: if (b >= 64) return 0; *out = a >> b; return 1;
  case AIR_SAR: if (b >= 64) return 0; *out = (uint64_t)((int64_t)a >> b); return 1;
  case AIR_SEXT: {
    if (aux != 1 && aux != 2 && aux != 4) return 0;
    unsigned bits = (unsigned)aux * 8, sh = 64 - bits;
    *out = (uint64_t)((int64_t)(a << sh) >> sh);
    return 1;
  }
  case AIR_ZEXT: {
    if (aux != 1 && aux != 2 && aux != 4) return 0;
    unsigned bits = (unsigned)aux * 8;
    *out = bits == 64 ? a : a & ((UINT64_C(1) << bits) - 1);
    return 1;
  }
  case AIR_ICMP: {
    int64_t sa = (int64_t)a, sb = (int64_t)b;
    switch (aux) {
    case AIR_CC_EQ: *out = a == b; return 1;
    case AIR_CC_NE: *out = a != b; return 1;
    case AIR_CC_SLT: *out = sa < sb; return 1;
    case AIR_CC_SLE: *out = sa <= sb; return 1;
    case AIR_CC_SGT: *out = sa > sb; return 1;
    case AIR_CC_SGE: *out = sa >= sb; return 1;
    case AIR_CC_ULT: *out = a < b; return 1;
    case AIR_CC_ULE: *out = a <= b; return 1;
    case AIR_CC_UGT: *out = a > b; return 1;
    case AIR_CC_UGE: *out = a >= b; return 1;
    default: return 0;
    }
  }
  /* AIR_SDIV/AIR_SMOD: INT64_MIN / -1 traps and zero divisors are not
   * representable, so they stay. AIR_UDIV/AIR_UMOD: a zero divisor traps.
   * AIR_SDIV/AIR_SMOD with a zero divisor likewise. Not folded at all here. */
  default:
    return 0;
  }
}

static inline int air_sccp_enabled(void) {
  static _Thread_local int enabled;
  if (!enabled) {
    const char *v = getenv("AIWN_SCCP");
    enabled = (v && *v && strcmp(v, "0")) ? 1 : -1;
  }
  return enabled > 0;
}

/* Lattice of one value from the values already scanned. */
static inline AirSccpLat air_sccp_eval(const AirFunction *f, const AirValue *v,
                                       const AirSccpLat *vl,
                                       const AirSccpLat *state) {
  AirSccpLat x = {0}, y = {0}, z = {0};
  int arity = air_arity(v->op);
  if (v->op == AIR_IMM)
    return air_sccp_const(v->type, v->imm);
  if (v->op == AIR_VGET)
    return v->imm < f->nvars ? state[v->imm] : air_sccp_over();
  if (v->op == AIR_ARG)
    return air_sccp_over();
  if (arity >= 1) x = vl[v->a];
  if (arity >= 2) y = vl[v->b];
  if (arity >= 3) z = vl[v->c];
  if (v->op == AIR_SELECT) {
    if (x.kind == AIR_SCCP_UNSEEN || (x.kind == AIR_SCCP_CONST &&
                                      (x.imm ? y.kind : z.kind) == AIR_SCCP_UNSEEN))
      return (AirSccpLat){0};
    if (x.kind != AIR_SCCP_CONST) return air_sccp_over();
    return x.imm ? y : z;
  }
  if (arity >= 1 && x.kind == AIR_SCCP_UNSEEN) return (AirSccpLat){0};
  if (arity >= 2 && y.kind == AIR_SCCP_UNSEEN) return (AirSccpLat){0};
  if (arity >= 3 && z.kind == AIR_SCCP_UNSEEN) return (AirSccpLat){0};
  if ((arity >= 1 && x.kind == AIR_SCCP_OVER) ||
      (arity >= 2 && y.kind == AIR_SCCP_OVER) ||
      (arity >= 3 && z.kind == AIR_SCCP_OVER))
    return air_sccp_over();
  /* Only full-width integer results fold: narrower AIR types carry target
   * width semantics (partial-register writes) that a 64-bit fold would
   * misrepresent. */
  if (air_int_width(v->type) != 64)
    return air_sccp_over();
  uint64_t folded = 0;
  if (air_sccp_fold(v->op, v->aux, arity >= 1 ? x.imm : 0,
                    arity >= 2 ? y.imm : 0, &folded))
    return air_sccp_const(v->type, folded);
  return air_sccp_over();
}

static inline int air_sccp_join(AirSccpLat *at, AirSccpLat add) {
  AirSccpLat m = air_sccp_meet(*at, add);
  if (m.kind == at->kind && m.imm == at->imm && m.type == at->type) return 0;
  *at = m;
  return 1;
}

static inline int air_sccp_edge(const AirFunction *f, const AirBlock *b,
                                unsigned k, const AirSccpLat *vl,
                                uint64_t *taken) {
  *taken = 0;
  switch (b->exit) {
  case AIR_RET:
  case AIR_TRAP:
    return 1;
  case AIR_JNZ: {
    if (k + 1 >= f->nb || b->target >= f->nb) return 0;
    AirSccpLat c = vl[b->result];
    /* A float condition's truth value is not its bit pattern (signed zero,
     * NaN), and narrow integers may be partially defined in the register. */
    if (c.kind == AIR_SCCP_CONST && !air_is_float_type(c.type) &&
        air_int_width(c.type) == 64) {
      *taken = air_cfg_bit(c.imm ? b->target : k + 1);
      return 1;
    }
    *taken = air_cfg_bit(k + 1) | air_cfg_bit(b->target);
    return 1;
  }
  case AIR_JMP:
    if (b->target >= f->nb) return 0;
    *taken = air_cfg_bit(b->target);
    return 1;
  case AIR_SWITCH: {
    const AirSwitch *sw = &f->switches[b->target];
    *taken = air_cfg_bit(sw->default_block);
    for (unsigned j = 0; j < sw->count; j++)
      *taken |= air_cfg_bit(f->switch_cases[sw->start + j].block);
    return 1;
  }
  case AIR_NEXT:
    if (k + 1 >= f->nb) return 0;
    *taken = air_cfg_bit(k + 1);
    return 1;
  default:
    return 0;
  }
}

/* Bounded SCCP. Returns the number of rewritten values. */
static AirSccpStats air_sccp(AirFunction *f) {
  AirSccpStats st = {0};
  if (!f || !air_can_schedule(f) || f->nb > AIR_CFG_MAX_BLOCKS ||
      f->nvars > AIR_SCCP_MAX_VARS || f->nb > 64)
    return st;
  unsigned nb = f->nb, nvar = f->nvars;
  AirSsaEdges g;
  if (!air_ssa_edges(f, &g)) return st;
  AirSccpLat *vl = calloc(f->nv ? f->nv : 1, sizeof *vl);
  AirSccpLat *in = calloc((size_t)nb * (nvar ? nvar : 1), sizeof *in);
  AirSccpLat *out = calloc((size_t)nb * (nvar ? nvar : 1), sizeof *out);
  uint64_t *exec_in = calloc(nb, sizeof *exec_in);
  if (!vl || !in || !out || !exec_in) {
    free(vl); free(in); free(out); free(exec_in);
    return st;
  }
  for (unsigned s = 0; s < nvar; s++)
    in[s] = air_sccp_over(); /* Entry: variables start undefined. */
  uint64_t work = 1, ever = 1;
  while (work) {
    unsigned k = air_cfg_take(&work);
    const AirBlock *b = &f->block[k];
    AirSccpLat *bin = &in[(size_t)k * (nvar ? nvar : 1)];
    AirSccpLat *bout = &out[(size_t)k * (nvar ? nvar : 1)];
    AirSccpLat state[AIR_SCCP_MAX_VARS];
    for (unsigned s = 0; s < nvar; s++) state[s] = bin[s];
    int changed = 0;
    for (unsigned i = b->start; i < b->end; i++) {
      AirValue *v = &f->v[i];
      AirSccpLat lat = air_sccp_eval(f, v, vl, state);
      if (air_sccp_join(&vl[i], lat)) changed = 1;
      if (v->op == AIR_VSET && v->imm < nvar)
        state[v->imm] = vl[v->a]; /* Strong update inside the block. */
    }
    for (unsigned s = 0; s < nvar; s++)
      if (air_sccp_join(&bout[s], state[s])) changed = 1;

    uint64_t taken = 0;
    if (!air_sccp_edge(f, b, k, vl, &taken)) continue;
    while (taken) {
      unsigned t = air_cfg_take(&taken);
      uint64_t bit = air_cfg_bit(k);
      exec_in[t] |= bit;
      int first = !(ever & air_cfg_bit(t));
      ever |= air_cfg_bit(t);
      AirSccpLat *tin = &in[(size_t)t * (nvar ? nvar : 1)];
      int newinfo = 0;
      /* Join even when the edge was already executable: the source's exit
       * state can rise after the edge was first marked. */
      for (unsigned s = 0; s < nvar; s++) {
        AirSccpLat m = air_sccp_meet(tin[s], bout[s]);
        if (m.kind != tin[s].kind || m.imm != tin[s].imm || m.type != tin[s].type) {
          tin[s] = m;
          newinfo = 1;
        }
      }
      /* Revisit the target only when it is first reachable or its entry
       * state actually rose; an unconditional requeue would loop forever. */
      if (newinfo || first) work |= air_cfg_bit(t);
    }
  }
  /* Rewrite: constants become immediates, constant branches become jumps. */
  for (unsigned k = 0; k < nb; k++) {
    if (!(ever & air_cfg_bit(k))) continue;
    st.blocks++;
    AirBlock *b = &f->block[k];
    if (b->exit == AIR_JNZ && vl[b->result].kind == AIR_SCCP_CONST) {
      b->target = vl[b->result].imm ? b->target : k + 1;
      b->exit = AIR_JMP;
      st.branches++;
    }
    for (unsigned i = b->start; i < b->end; i++) {
      AirValue *v = &f->v[i];
      if (v->op == AIR_IMM || v->op == AIR_ARG || v->op == AIR_VSET ||
          v->op == AIR_NOP)
        continue; /* A store still defines the slot for later reads. */
      /* Only operations air_sccp_fold() (or a phi meet) proved constant
       * reach this, so calls, raw asm and memory accesses are never
       * rewritten.  A variable read folds only when the declared and the
       * proven types agree, as in block_ssa.h. */
      if (vl[i].kind != AIR_SCCP_CONST) continue;
      if (v->op == AIR_VGET && vl[i].type != v->type) continue;
      v->op = AIR_IMM;
      v->imm = vl[i].imm;
      v->a = v->b = v->c = 0;
      v->aux = 0;
      st.folds++;
    }
  }
  free(vl); free(in); free(out); free(exec_in);
  return st;
}
