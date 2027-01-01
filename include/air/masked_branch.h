#pragma once

/* Bounded selection of a branch on a masked result. This describes the
 * dependency, not an instruction: the target supplies its own lowering. */
typedef struct {
  unsigned and_id, a, b, width;
  uint64_t mask;
  int literal, equal;
} AirMaskedBranch;

static inline int air_match_masked_branch_data(const AirFunction *f, const AirAllocation *a,
                                           const AirBlock *b, AirMaskedBranch *out) {
  if (b->exit != AIR_JNZ) return 0;
  unsigned cond = b->result, id = cond;
  const AirValue *v = &f->v[cond];
  int equal = 0;
  if (v->op == AIR_ICMP && (v->aux == AIR_CC_EQ || v->aux == AIR_CC_NE)) {
    if (f->v[v->b].op == AIR_IMM && !f->v[v->b].imm) id = v->a;
    else if (f->v[v->a].op == AIR_IMM && !f->v[v->a].imm) id = v->b;
    else return 0;
    equal = v->aux == AIR_CC_EQ;
  } else if (v->op == AIR_ZERO) {
    id = v->a;
    equal = 1;
  }
  if (id < b->start || b->end - id > 12 || f->v[id].op != AIR_AND ||
      a->last[id] != (id == cond ? b->end + 1 : cond + 1) ||
      a->last[cond] != b->end + 1) return 0;
  /* Only sink through dead values and literals. Optimizer-replaced
   * comparisons may still mention the old value in dead IR; last[]
   * already describes the live users (including native fused operands). */
  for (unsigned j = id + 1; j < b->end; j++) {
    if (j == cond) continue;
    const AirValue *u = &f->v[j];
    if (u->op == AIR_NOP || u->op == AIR_IMM) continue;
    if (a->last[j] || air_mode_has_side_effect(u->op, u->aux)) return 0;
  }
  const AirValue *op = &f->v[id];
  unsigned w = air_int_width(op->type), x = op->a, y = op->b;
  if (!w || !air_int_width(f->v[x].type) || !air_int_width(f->v[y].type)) return 0;
  if (f->v[x].op == AIR_IMM) { unsigned t = x; x = y; y = t; }
  int literal = f->v[y].op == AIR_IMM;
  if (f->v[x].op == AIR_IMM) return 0;
  /* Native flag instructions have a 32/64-bit common form. Narrow
   * constant masks can be truncated without touching the runtime value. */
  if (!literal && w < 32) return 0;
  uint64_t mask = literal ? f->v[y].imm : 0;
  if (literal && w < 64) mask &= (UINT64_C(1) << w) - 1;
  *out = (AirMaskedBranch){id, x, y, w, mask, literal, equal};
  return 1;
}

/* Shared callers decline all raw records; x64 can separately certify pure
 * block-entry ELF labels before committing a literal, register-only TEST. */
static inline int air_match_masked_branch(const AirFunction *f, const AirAllocation *a,
                                         const AirBlock *b, AirMaskedBranch *out) {
  return !f->nasms && air_match_masked_branch_data(f, a, b, out);
}

enum { AIR_MASKED_BRANCH_FUSED = -9 };

/* Native selection updates liveness before register allocation. */
static inline void air_select_masked_branch(AirAllocation *a, const AirBlock *b,
                                             AirMaskedBranch p) {
  a->last[p.and_id] = a->last[b->result] = 0;
  a->spill[p.and_id] = a->spill[b->result] = AIR_MASKED_BRANCH_FUSED;
  air_mark_use(a, p.a, b->end + 1);
  if (!p.literal) air_mark_use(a, p.b, b->end + 1);
}

static inline void air_plan_masked_branches(const AirFunction *f, AirAllocation *a,
                                             int zero_only) {
  for (unsigned k = 0; k < f->nb; k++) {
    const AirBlock *b = &f->block[k];
    if (zero_only && (b->exit != AIR_JNZ || f->v[b->result].op != AIR_ZERO))
      continue; /* RV64 already compares ICMP zero against x0. */
    AirMaskedBranch plan;
    if (air_match_masked_branch(f, a, b, &plan))
      air_select_masked_branch(a, b, plan);
  }
}

/* Recover the already-planned operands without relying on mutated liveness. */
static inline AirMaskedBranch air_selected_masked_branch(const AirFunction *f,
                                                          const AirBlock *b) {
  const AirValue *c = &f->v[b->result];
  unsigned id = b->result;
  int equal = 0;
  if (c->op == AIR_ICMP) {
    id = f->v[c->a].op == AIR_IMM ? c->b : c->a;
    equal = c->aux == AIR_CC_EQ;
  } else if (c->op == AIR_ZERO) {
    id = c->a;
    equal = 1;
  }
  const AirValue *v = &f->v[id];
  unsigned x = v->a, y = v->b, w = air_int_width(v->type);
  if (f->v[x].op == AIR_IMM) { unsigned t = x; x = y; y = t; }
  int literal = f->v[y].op == AIR_IMM;
  uint64_t mask = literal ? f->v[y].imm : 0;
  if (literal && w < 64) mask &= (UINT64_C(1) << w) - 1;
  return (AirMaskedBranch){id, x, y, w, mask, literal, equal};
}
