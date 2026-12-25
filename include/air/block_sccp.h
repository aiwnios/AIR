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
  if (v->symbol_kind) return air_sccp_over();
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

static inline AirSccpStats air_sccp_wide(AirFunction *f,int indirect);

/* Bounded SCCP. Returns the number of rewritten values. */
static inline AirSccpStats air_sccp(AirFunction *f) {
  AirSccpStats st = {0};
  if(f && (f->nb>AIR_CFG_MAX_BLOCKS||f->nvars>AIR_SCCP_MAX_VARS) && air_flow_enabled())
    return air_sccp_wide(f,0);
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
    for (unsigned i = b->start; i < b->end; i++) {
      AirValue *v = &f->v[i];
      AirSccpLat lat = air_sccp_eval(f, v, vl, state);
      (void)air_sccp_join(&vl[i], lat);
      if (v->op == AIR_VSET && v->imm < nvar)
        state[v->imm] = vl[v->a]; /* Strong update inside the block. */
    }
    for (unsigned s = 0; s < nvar; s++)
      (void)air_sccp_join(&bout[s], state[s]);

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
      for (unsigned s = 0; s < nvar; s++)
        if (air_sccp_join(&tin[s], bout[s])) newinfo = 1;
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

/* Indirect native dispatch needs a sparse worklist rather than the old
 * 64-block bitset. Keep the existing SCCP implementation/selector intact.
 * The target union is conservative even for mutable label tables. All
 * lattice changes are monotone; no IR edits occur until convergence. */
enum { AIR_INDIRECT_SCCP_BLOCKS=4096, AIR_INDIRECT_SCCP_VARS=512,
       AIR_INDIRECT_SCCP_CELLS=1<<20, AIR_INDIRECT_SCCP_WORK=1<<24 };

static inline AirSccpLat air_sccp_indirect_eval(const AirFunction *f,
    const AirValue *v,const AirSccpLat *vl,const AirSccpLat *state) {
  /* Do not interpret narrow/FP truth values, partial-register state,
   * type-changing copies, or op-specific aux encodings as 64-bit folds. */
  if(air_int_width(v->type)!=64||v->symbol_kind)return air_sccp_over();
  switch(v->op){
  case AIR_IMM:case AIR_VGET:case AIR_ARG:case AIR_COPY:case AIR_SELECT:
  case AIR_ADD:case AIR_SUB:case AIR_MUL:case AIR_AND:case AIR_OR:case AIR_XOR:
  case AIR_BNOT:case AIR_NEG:case AIR_ZERO:case AIR_SHL:case AIR_SHR:case AIR_SAR:
  case AIR_SEXT:case AIR_ZEXT:case AIR_ICMP:break;
  default:return air_sccp_over();
  }
  if(v->op==AIR_VGET){
    AirSccpLat l=state[v->imm];
    return l.kind==AIR_SCCP_CONST&&l.type!=v->type?air_sccp_over():l;
  }
  int arity=air_arity(v->op);
  if(arity>=1&&air_int_width(f->v[v->a].type)!=64)return air_sccp_over();
  if(arity>=2&&air_int_width(f->v[v->b].type)!=64)return air_sccp_over();
  if(arity>=3&&air_int_width(f->v[v->c].type)!=64)return air_sccp_over();
  if(v->op==AIR_SELECT&&(f->v[v->b].type!=v->type||f->v[v->c].type!=v->type))
    return air_sccp_over();
  if(v->op==AIR_COPY&&f->v[v->a].type!=v->type)return air_sccp_over();
  if(v->aux&&v->op!=AIR_ICMP&&v->op!=AIR_SEXT&&v->op!=AIR_ZEXT&&v->op!=AIR_ARG&&
     v->op!=AIR_IMM&&v->op!=AIR_VGET)return air_sccp_over();
  return air_sccp_eval(f,v,vl,state);
}

typedef struct {
  AirSccpLat *in;
  unsigned *queue,head,tail,count,nb,nvar;
  uint8_t *queued,*ever;
  unsigned budget;
} AirSccpIndirectWork;

/* OVER is absorbing and UNSEEN contributes nothing. In dispatch loops
 * almost every live slot has already reached OVER; skip the full meet. */
static inline int air_sccp_indirect_join(AirSccpLat *at,AirSccpLat from) {
  if(at->kind==AIR_SCCP_OVER||from.kind==AIR_SCCP_UNSEEN)return 0;
  return air_sccp_join(at,from);
}
static inline int air_sccp_indirect_edge(AirSccpIndirectWork *w,unsigned to,
    const AirSccpLat *state) {
  if(to>=w->nb||w->budget<w->nvar+1)return 0;
  w->budget-=w->nvar+1;
  int change=!w->ever[to];
  w->ever[to]=1;
  AirSccpLat *in=w->in+(size_t)to*w->nvar;
  for(unsigned s=0;s<w->nvar;s++)change|=air_sccp_indirect_join(&in[s],state[s]);
  if(change&&!w->queued[to]){
    w->queued[to]=1;w->queue[w->tail]=to;
    w->tail=(w->tail+1)%w->nb;++w->count;
  }
  return 1;
}

static inline AirSccpStats air_sccp_commit(AirFunction *f, const AirSccpLat *vl,
                                           const uint8_t *ever) {
  AirSccpStats st = {0};
  for (unsigned k = 0; k < f->nb; k++)
    if (ever[k]) {
      AirBlock *b = &f->block[k];
      ++st.blocks;
      if (b->exit == AIR_JNZ && vl[b->result].kind == AIR_SCCP_CONST &&
          air_int_width(vl[b->result].type) == 64) {
        b->target = vl[b->result].imm ? b->target : k + 1;
        b->exit = AIR_JMP;
        ++st.branches;
      }
      for (unsigned i = b->start; i < b->end; i++) {
        AirValue *v = &f->v[i];
        if (vl[i].kind != AIR_SCCP_CONST || vl[i].type != v->type || v->op == AIR_IMM ||
            v->op == AIR_VSET || v->op == AIR_RAW_ASM || v->op == AIR_ARG || v->op == AIR_NOP)
          continue;
        v->op = AIR_IMM;
        v->imm = vl[i].imm;
        v->a = v->b = v->c = 0;
        v->aux = 0;
        ++st.folds;
      }
    }
  return st;
}

/* For mutable slots require a store on every incoming path. A bounded
 * backwards search fails closed on cycles, long paths and entry reads. */
static inline int air_sccp_initialized(const AirFunction *f, const AirFlow *g, AirBlockId k,
                                       AirValueId end, AirSlotId slot, unsigned *budget) {
  if (!air_flow_charge(budget, 1))
    return 0;
  while (end > f->block[k].start) {
    if (!air_flow_charge(budget, 1))
      return 0;
    const AirValue *v = f->v + --end;
    if (v->op == AIR_VSET && v->imm == slot)
      return 1;
  }
  if (!k)
    return 0;
  for (unsigned j = g->roff[k]; j < g->roff[k + 1]; j++) {
    unsigned p = g->from[j];
    if (!air_flow_charge(budget, 1))
      return 0;
    if (g->reachable[p] &&
        (p >= f->nb || !air_sccp_initialized(f, g, p, f->block[p].end, slot, budget)))
      return 0;
  }
  return 1;
}

/* Sparse executable-block worklist. Each slot joins all executable
 * definitions, so overwritten values can lose precision but never exclude
 * a reaching definition. Each rise notifies subscribers at most twice. */
static inline AirSccpStats air_sccp_wide(AirFunction *f, int indirect) {
  AirSccpStats st = {0};
  AirFlow g = {0};
  AirSccpLat *vl = NULL;
  unsigned top = 0, m = f->nv, s = f->nvars;
  if (!(indirect ? air_flow_indirect(f, &g) : air_flow_prepare(f, &g)))
    goto done;
  vl = calloc(1, (m + s) * sizeof *vl + (m + 2 * s) * sizeof(AirValueId) + g.n);
  if (!vl)
    goto done;
  AirSccpLat *state = vl + m;
  AirValueId *writer = (AirValueId *)(state + s), *head = writer + s, *link = head + s;
  uint8_t *ever = (uint8_t *)(link + m);
  air_flow_writers(f, &g, writer);
  for (unsigned i = 0; i < m; i++)
    if (f->v[i].op == AIR_VGET) {
      AirSlotId slot = f->v[i].imm;
      unsigned k = g.block[i], def = writer[slot] - 1, steps = 48;
      int initialized = def != AIR_FLOW_NONE ? air_flow_dominates(&g, g.block[def], k) &&
                                                   (g.block[def] != k || def < i)
                                             : air_sccp_initialized(f, &g, k, i, slot, &steps);
      if (!initialized) {
        vl[i] = air_sccp_over();
        continue;
      }
      link[i] = head[slot];
      head[slot] = i + 1;
    }
  unsigned budget = 16 * (m + g.n + g.off[g.n]);
  ever[0] = 1;
  air_flow_push(&g, &top, 0);
  while (top) {
    unsigned k = g.queue[--top];
    g.queued[k] = 0;
    const AirBlock hub = {.exit = AIR_NEXT};
    const AirBlock *b = k < f->nb ? f->block + k : &hub;
    if (!air_flow_charge(&budget, 1 + b->end - b->start + g.off[k + 1] - g.off[k]))
      goto done;
    for (unsigned i = b->start; i < b->end; i++) {
      const AirValue *v = f->v + i;
      if (v->op == AIR_VSET) {
        AirSlotId slot = v->imm;
        if (!head[slot])
          continue;
        AirSccpLat l = vl[v->a];
        if (l.kind == AIR_SCCP_CONST && l.type != f->vars[slot].type)
          l = air_sccp_over();
        if (air_sccp_join(&state[slot], l))
          for (unsigned p = head[slot]; p; p = link[p - 1]) {
            unsigned use = g.block[p - 1];
            if (ever[use] && (use != k || p - 1 < i))
              air_flow_push(&g, &top, use);
          }
        continue;
      }
      if (vl[i].kind == AIR_SCCP_OVER)
        continue;
      air_sccp_join(&vl[i], air_sccp_indirect_eval(f, v, vl, state));
    }
    for (unsigned j = g.off[k]; j < g.off[k + 1]; j++) {
      unsigned t = g.to[j];
      if (b->exit == AIR_JNZ && vl[b->result].kind == AIR_SCCP_CONST &&
          t != (vl[b->result].imm ? b->target : k + 1))
        continue;
      if (!ever[t]) {
        ever[t] = 1;
        air_flow_push(&g, &top, t);
      }
    }
  }
  st = air_sccp_commit(f, vl, ever);
done:
  free(vl);
  air_flow_free(&g);
  return st;
}

static inline AirSccpStats air_sccp_indirect(AirFunction *f) {
  AirSccpStats st={0};
  if(f && (f->nb>AIR_INDIRECT_SCCP_BLOCKS||f->nvars>AIR_INDIRECT_SCCP_VARS||
     (size_t)f->nb*f->nvars>AIR_INDIRECT_SCCP_CELLS) && air_flow_enabled())
    return air_sccp_wide(f,1);
  if(!f||!f->nb||f->nb>AIR_INDIRECT_SCCP_BLOCKS||f->nvars>AIR_INDIRECT_SCCP_VARS||
     (size_t)f->nb*f->nvars>AIR_INDIRECT_SCCP_CELLS||f->x64_cfi||f->x64_debug||
     f->block_counts||f->branch_prob||f->ncir_hazard_certs)return st;
  unsigned *targets=NULL,nt=0;
  if(!air_ssa_indirect_targets(f,&targets,&nt)||!nt){free(targets);return st;}
  unsigned nb=f->nb,nvar=f->nvars;
  AirSccpLat *vl=calloc(f->nv?f->nv:1,sizeof *vl);
  AirSccpIndirectWork w={.nb=nb,.nvar=nvar,.budget=AIR_INDIRECT_SCCP_WORK};
  w.in=calloc((size_t)nb*(nvar?nvar:1),sizeof *w.in);
  w.queue=calloc(nb,sizeof *w.queue);
  w.queued=calloc(nb,1);w.ever=calloc(nb,1);
  if(!vl||!w.in||!w.queue||!w.queued||!w.ever)goto done;
  for(unsigned s=0;s<nvar;s++)w.in[s]=air_sccp_over();
  w.queue[0]=0;w.count=1;w.tail=1%nb;w.queued[0]=w.ever[0]=1;
  /* Every conservative JMPI successor set is identical. Join the state
   * once per source into a shared virtual fan-out node; distribute a
   * monotone update only when that union actually changes. This is the
   * same edge meet, without a dense sources × destinations × slots scan. */
  AirSccpLat indirect_state[AIR_INDIRECT_SCCP_VARS]={0};
  int indirect_seen=0;
  while(w.count){
    unsigned k=w.queue[w.head];w.head=(w.head+1)%nb;--w.count;w.queued[k]=0;
    const AirBlock *b=&f->block[k];
    if(w.budget<b->end-b->start+nvar+1)goto done;
    w.budget-=b->end-b->start+nvar+1;
    AirSccpLat state[AIR_INDIRECT_SCCP_VARS];
    memcpy(state,w.in+(size_t)k*nvar,nvar*sizeof *state);
    for(unsigned i=b->start;i<b->end;i++){
      const AirValue *v=&f->v[i];
      if(v->op==AIR_WASM_TRY||v->op==AIR_WASM_LONGJMP||v->op==AIR_WASM_AOT_YIELD)goto done;
      if(vl[i].kind!=AIR_SCCP_OVER&&
         !(v->op==AIR_IMM&&vl[i].kind==AIR_SCCP_CONST))
        (void)air_sccp_indirect_join(&vl[i],air_sccp_indirect_eval(f,v,vl,state));
      if(v->op==AIR_VSET){
        AirSccpLat l=vl[v->a];
        state[v->imm]=l.kind==AIR_SCCP_CONST&&l.type!=f->vars[v->imm].type?air_sccp_over():l;
      }
    }
#define EDGE(t) do{if(!air_sccp_indirect_edge(&w,(t),state))goto done;}while(0)
    switch(b->exit){
    case AIR_RET:case AIR_TRAP:break;
    case AIR_NEXT:EDGE(k+1);break;
    case AIR_JMP:EDGE(b->target);break;
    case AIR_JNZ:{
      AirSccpLat c=vl[b->result];
      if(c.kind==AIR_SCCP_CONST&&air_int_width(c.type)==64)EDGE(c.imm?b->target:k+1);
      else{EDGE(k+1);EDGE(b->target);}
      break;
    }
    case AIR_SWITCH:{
      const AirSwitch *sw=&f->switches[b->target];
      EDGE(sw->default_block);
      for(unsigned j=0;j<sw->count;j++)EDGE(f->switch_cases[sw->start+j].block);
      break;
    }
    case AIR_JMPI:{
      if(w.budget<nvar+1)goto done;
      w.budget-=nvar+1;
      int change=!indirect_seen;indirect_seen=1;
      for(unsigned s=0;s<nvar;s++)
        change|=air_sccp_indirect_join(&indirect_state[s],state[s]);
      if(change)for(unsigned j=0;j<nt;j++)
        if(!air_sccp_indirect_edge(&w,targets[j],indirect_state))goto done;
      break;
    }
    default:goto done;
    }
#undef EDGE
  }
  st=air_sccp_commit(f,vl,w.ever);
done:
  free(targets);free(vl);free(w.in);free(w.queue);free(w.queued);free(w.ever);
  return st;
}
