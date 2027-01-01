/* Bounded series/parallel memory PRE over canonical SSA. The first grammar
 * production is a two-arm parallel region whose arms are series of atomic
 * blocks and nested parallel regions. Each arm has one exit to the join
 * and no side entries. A region can lie inside an outer loop: only its
 * acyclic local region is used. A separate bounded LOOP production below
 * handles invariant cells on single-entry single-backedge returning series.
 *
 * For an anticipated join load, compose backward memory availability through
 * each arm. At least one incoming value must be available. A missing value
 * is loaded at the end of its dedicated edge, never on a new execution path.
 * Merge the two reaching values with an ordinary typed SSA phi. No new IR,
 * no speculative trapping loads, no moving or deleting original stores.
 */
#pragma once
#include "block_mem_opt.h"

enum { AIR_SPL_ARM_CAP = 16, AIR_SPL_REMAT_CAP = 4,
       AIR_SPL_REGION_CAP = 8, AIR_SPL_PHI_CAP = 8 };
typedef struct {
  AirBlockId block[AIR_SPL_ARM_CAP]; /* backwards, from the exit */
  uint8_t nested[AIR_SPL_ARM_CAP];   /* nested parallel region + 1, or 0 */
  unsigned n, edge;
  AirBlockId pred, entry, branch;
} AirSplMemArm;
typedef struct {
  AirBlockId join, branch;
  AirSplMemArm arm[2];
} AirSplMemRegion;
typedef struct {
  AirSplMemRegion region[AIR_SPL_REGION_CAP];
  uint8_t seen[256];
  unsigned n;
} AirSplMemTree;

/* Recover an exact series/parallel grammar production backwards from a join.
 * An atomic step has one predecessor; a nested parallel step consumes its
 * complete pair of arms, then continues at the nested branch. All visited
 * blocks are disjoint; no outside entry or side exit is permitted. The
 * surrounding function may contain loops/gotos, but this region is acyclic
 * locally. `cut` is the enclosing branch which nested regions cannot cross. */
static inline int air_spl_mem_region_rec(const AirSsa *ssa, AirBlockId join,
    AirBlockId cut, AirSplMemTree *tree, unsigned depth) {
  const AirFlow *g = &ssa->flow;
  if (depth > 4u || tree->n == AIR_SPL_REGION_CAP ||
      !g->reachable[join] || g->roff[join + 1] - g->roff[join] != 2u) return -1;
  AirBlockId branch = g->idom[join];
  if (branch >= ssa->nb || branch == join ||
      (cut != AIR_FLOW_NONE && (branch == cut || !air_flow_dominates(g, cut, branch))) ||
      ssa->blocks[branch].exit != AIR_JNZ ||
      g->off[branch + 1] - g->off[branch] != 2u ||
      g->to[g->off[branch]] == g->to[g->off[branch] + 1u]) return -1;
  unsigned idx = tree->n++;
  AirSplMemRegion *r = &tree->region[idx];
  r->join = join;
  r->branch = branch;
  for (unsigned a = 0; a < 2; a++) {
    AirSplMemArm *arm = &r->arm[a];
    AirBlockId pred = g->from[g->roff[join] + a], next = join;
    arm->n = 0;
    arm->pred = pred;
    arm->branch = branch;
    if (pred == branch) {
      arm->edge = g->off[branch] + (g->to[g->off[branch]] != join);
      arm->entry = join;
      continue;
    }
    int nested_branch = 0;
    while (pred != branch) {
      if (pred >= ssa->nb || pred == join || !g->reachable[pred] ||
          tree->seen[pred] || arm->n == AIR_SPL_ARM_CAP) return -1;
      if (!nested_branch && (g->off[pred + 1] - g->off[pred] != 1u ||
          g->to[g->off[pred]] != next)) return -1;
      if (!arm->n) arm->edge = g->off[pred];
      tree->seen[pred] = 1u;
      unsigned pos = arm->n++;
      arm->block[pos] = pred;
      arm->nested[pos] = 0;
      unsigned np = g->roff[pred + 1] - g->roff[pred];
      next = pred;
      if (np == 1u) {
        pred = g->from[g->roff[pred]];
        nested_branch = 0;
      } else if (np == 2u) {
        int inner = air_spl_mem_region_rec(ssa, pred, branch, tree, depth + 1u);
        if (inner < 0) return -1;
        arm->nested[pos] = (uint8_t)(inner + 1);
        pred = tree->region[inner].branch;
        nested_branch = 1;
      } else return -1;
    }
    arm->entry = next;
    if (nested_branch || (g->to[g->off[branch]] != next &&
        g->to[g->off[branch] + 1u] != next)) return -1;
  }
  return r->arm[0].entry != r->arm[1].entry ? (int)idx : -1;
}

static inline int air_spl_mem_region(const AirSsa *ssa, AirBlockId join,
                                     AirSplMemTree *tree) {
  const AirFlow *g = &ssa->flow;
  if (ssa->nb > sizeof tree->seen || !g->reachable[join] ||
      g->roff[join + 1] - g->roff[join] != 2u) return 0;
  memset(tree->seen, 0, ssa->nb);
  tree->seen[join] = 1u;
  tree->n = 0;
  return air_spl_mem_region_rec(ssa, join, AIR_FLOW_NONE, tree, 0u) == 0;
}

static inline int air_spl_mem_same_load(const AirMemKey *a, const AirMemKey *b) {
  return air_mem_same_location(a, b) && a->type == b->type &&
         a->is_signed == b->is_signed && a->is_float == b->is_float;
}

static inline AirValueId air_spl_mem_store_rhs(const AirSsa *ssa,
    const AirSsaVal *v, const AirMemKey *key, const AirMemKey *other) {
  AirValueId rhs = air_ssa_root_const(ssa, v->b);
  if (rhs && !ssa->vals[rhs].dead && !ssa->vals[rhs].vec_bytes &&
      other->type == key->type && other->is_float == key->is_float &&
      (key->width == 8u ||
       (key->width == 4u && air_int_width(key->type) == 32u) ||
       air_mem_val_already_extended(ssa, rhs, key->width, key->is_signed)))
    return rhs;
  return 0;
}

/* The latest exact definition dominates the region exit along this series.
 * Unknown effects kill inherited availability; a miss is NOT proof of no
 * clobber. A matching store is reused only when its typed RHS is already
 * the exact load representation, just as in ordinary forwarding. */
static inline AirValueId air_spl_mem_available(const AirSsa *ssa,
    const AirAaFacts *fa, const AirSplMemArm *arm, const AirMemKey *key,
    uint32_t orig) {
  unsigned budget = 128u;
  for (unsigned k = 0; k <= arm->n; k++) {
    AirBlockId b = k == arm->n ? arm->branch : arm->block[k];
    for (AirValueId id = ssa->blocks[b].last_inst; id;
         id = ssa->vals[id].prev) {
      if (!budget--) return 0;
      const AirSsaVal *v = &ssa->vals[id];
      if (v->dead) continue;
      if (v->op == AIR_CALL || air_mem_inst_is_barrier(ssa, v)) return 0;
      if (v->op != AIR_LOAD && v->op != AIR_STORE) continue;
      AirMemKey other;
      if (!air_mem_build_key(ssa, v, &other)) return 0;
      if (v->op == AIR_LOAD) {
        if (air_spl_mem_same_load(key, &other) && !v->vec_bytes) return id;
        continue;
      }
      if (air_mem_same_location(key, &other))
        return air_spl_mem_store_rhs(ssa, v, key, &other);
      if (air_mem_may_alias(ssa, fa, key, orig, &other, v->orig_id)) return 0;
    }
  }
  return 0;
}

/* Nested-region availability is a compositional transfer over the parsed
 * grammar. In a series, evaluate the child states in execution order; in a
 * parallel node, merge exactly two reaching values. For a first anticipated
 * load with an effect-free returning suffix, one missing inner input may
 * receive the original load on its dedicated edge; no speculative path is
 * introduced. Plans are committed only when the outer read is removed. */
typedef struct {
  AirBlockId join, pred[2];
  unsigned edge[2];
  AirValueId value[2];
  uint8_t load_mask; /* one missing input in a proven pure suffix */
} AirSplMemPhi;
typedef struct {
  AirSplMemPhi phi[AIR_SPL_PHI_CAP];
  unsigned n, budget, pure_budget;
  int exhausted;
} AirSplMemPlan;

static inline AirValueId air_spl_mem_transfer_from(const AirSsa *ssa,
    const AirAaFacts *fa, AirValueId first, const AirMemKey *key, uint32_t orig,
    AirValueId avail, AirSplMemPlan *plan) {
  for (AirValueId id = first; id; id = ssa->vals[id].next) {
    if (!plan->budget) { plan->exhausted = 1; return 0; }
    plan->budget--;
    const AirSsaVal *v = &ssa->vals[id];
    if (v->dead) continue;
    if (v->op == AIR_CALL || air_mem_inst_is_barrier(ssa, v)) { avail = 0; continue; }
    if (v->op != AIR_LOAD && v->op != AIR_STORE) continue;
    AirMemKey other;
    if (!air_mem_build_key(ssa, v, &other)) { avail = 0; continue; }
    if (v->op == AIR_LOAD) {
      if (air_spl_mem_same_load(key, &other) && !v->vec_bytes) avail = id;
    } else if (air_mem_same_location(key, &other)) {
      avail = air_spl_mem_store_rhs(ssa, v, key, &other);
    } else if (avail && air_mem_may_alias(ssa, fa, key, orig, &other, v->orig_id)) {
      avail = 0;
    }
  }
  return avail;
}

static inline AirValueId air_spl_mem_transfer_block(const AirSsa *ssa,
    const AirAaFacts *fa, AirBlockId b, const AirMemKey *key, uint32_t orig,
    AirValueId avail, AirSplMemPlan *plan) {
  return air_spl_mem_transfer_from(ssa,fa,ssa->blocks[b].first_inst,key,orig,avail,plan);
}

static inline int air_spl_mem_prefix_pure(const AirSsa *,const AirSsaVal *);

/* The remaining structured region must execute no observable operation
 * or potentially trapping read between the inner join and outer read.
 * Charge all visits to a separate bound. A nested suffix can itself be
 * pure only when every path through both of its arms is pure. */
static inline int air_spl_mem_block_pure(const AirSsa *ssa,AirBlockId block,
                                        AirSplMemPlan *plan) {
  for (AirValueId id=ssa->blocks[block].first_inst;id;id=ssa->vals[id].next) {
    if (!plan->pure_budget) return 0;
    plan->pure_budget--;
    if (!ssa->vals[id].dead && !air_spl_mem_prefix_pure(ssa,&ssa->vals[id])) return 0;
  }
  return 1;
}
static inline int air_spl_mem_arm_pure(const AirSsa *ssa,const AirSplMemTree *tree,
                                       const AirSplMemArm *arm,AirSplMemPlan *plan) {
  for (unsigned i=0;i<arm->n;i++) {
    if (!air_spl_mem_block_pure(ssa,arm->block[i],plan)) return 0;
    if (arm->nested[i]) {
      const AirSplMemRegion *r=&tree->region[arm->nested[i]-1u];
      if (!air_spl_mem_arm_pure(ssa,tree,&r->arm[0],plan) ||
          !air_spl_mem_arm_pure(ssa,tree,&r->arm[1],plan)) return 0;
    }
  }
  return 1;
}

static inline AirValueId air_spl_mem_transfer_arm(const AirSsa *ssa,
    const AirAaFacts *fa, const AirSplMemTree *tree, const AirSplMemArm *arm,
    const AirMemKey *key, uint32_t orig, AirValueId avail, AirSplMemPlan *plan,
    int can_insert) {
  uint8_t safe[AIR_SPL_ARM_CAP]={0};
  if (can_insert) {
    /* The arm array is backwards. Scan backward from the outer exit to
     * establish an effect-free continuation for each nested component. */
    int tail=1;
    for (unsigned i=0;i<arm->n && tail;i++) {
      tail=air_spl_mem_block_pure(ssa,arm->block[i],plan);
      if (arm->nested[i] && tail) {
        safe[i]=1; /* the inner merge's own block is also pure */
        const AirSplMemRegion *r=&tree->region[arm->nested[i]-1u];
        tail=air_spl_mem_arm_pure(ssa,tree,&r->arm[0],plan)&&
             air_spl_mem_arm_pure(ssa,tree,&r->arm[1],plan);
      }
    }
  }
  for (unsigned i = arm->n; i-- > 0;) {
    if (arm->nested[i]) {
      const AirSplMemRegion *r = &tree->region[arm->nested[i] - 1u];
      AirValueId l = air_spl_mem_transfer_arm(ssa, fa, tree, &r->arm[0], key, orig, avail, plan, safe[i]);
      AirValueId h = air_spl_mem_transfer_arm(ssa, fa, tree, &r->arm[1], key, orig, avail, plan, safe[i]);
      if (plan->exhausted) return 0;
      if ((!l && !h) || ((!l || !h) && !safe[i])) avail = 0;
      else if (l == h) avail = l;
      else {
        if (plan->n == AIR_SPL_PHI_CAP) { plan->exhausted = 1; return 0; }
        plan->phi[plan->n++] = (AirSplMemPhi){.join=r->join,
          .pred={r->arm[0].pred,r->arm[1].pred}, .edge={r->arm[0].edge,r->arm[1].edge},
          .value={l,h}, .load_mask=(uint8_t)((!l?1u:0u)|(!h?2u:0u))};
        avail = ssa->nvals + plan->n; /* reserved future SSA IDs, child-first */
      }
    }
    avail = air_spl_mem_transfer_block(ssa, fa, arm->block[i], key, orig, avail, plan);
    if (plan->exhausted) return 0;
  }
  return avail;
}

static inline AirValueId air_spl_mem_emit_phi(AirSsa *ssa, AirType type,
                                              const AirSplMemPhi *p) {
  AirValueId phi = air_ssa_new_val(ssa);
  unsigned first = ssa->nphi_args;
  unsigned lo = p->pred[0] > p->pred[1];
  for (unsigned k = 0; k < 2u; k++) {
    unsigned a = k ^ lo;
    ssa->phi_args[ssa->nphi_args++] = (AirSsaPhiArg){
      .pred=p->pred[a], .edge=p->edge[a], .val=p->value[a]};
  }
  ssa->vals[phi] = (AirSsaVal){.kind=AIR_SSA_KIND_PHI, .type=type,
    .block=p->join, .root=phi, .orig_slot=AIR_FLOW_NONE,
    .arg_first=first, .arg_count=2u};
  air_ssa_append_phi(ssa, p->join, phi);
  ssa->nphis++;
  return phi;
}

/* Only these pure, nontrapping address operations can be rematerialized on
 * a missing arm. The separate prefix predicate permits more integer
 * arithmetic to remain in place without cloning it. */
static inline int air_spl_mem_pure(const AirSsaVal *v) {
  if (v->kind != AIR_SSA_KIND_INST || v->symbol_kind != AIR_SYMBOL_NONE ||
      v->vec_bytes) return 0;
  switch (v->op) {
  case AIR_IMM: case AIR_FRAME_ADDR: case AIR_COPY:
    return v->aux == 0 && air_int_width(v->type) != 0;
  case AIR_DATA_ADDR:
    return air_int_width(v->type) == 64u;
  case AIR_ADD: case AIR_SUB:
    return v->aux == 0 && air_int_width(v->type) == 64u;
  default: return 0;
  }
}

/* Prefix instructions are not cloned or moved. Crossing a register-only
 * integer operation to place a missing-edge load is safe when that op has
 * no observable effect or trap. Keep the much smaller address remat
 * whitelist above; in particular, never clone arbitrary prefix math. */
static inline int air_spl_mem_prefix_pure(const AirSsa *ssa, const AirSsaVal *v) {
  if (air_spl_mem_pure(v)) return 1;
  if (v->kind != AIR_SSA_KIND_INST || v->symbol_kind != AIR_SYMBOL_NONE ||
      v->vec_bytes || (!air_int_width(v->type) && v->type != AIR_BOOL)) return 0;
  switch (v->op) {
  case AIR_ADD: case AIR_SUB: case AIR_MUL: case AIR_UMULHI:
  case AIR_AND: case AIR_OR: case AIR_XOR:
  case AIR_SHL: case AIR_SHR: case AIR_SAR:
  case AIR_NEG: case AIR_BNOT: case AIR_COPY:
    return v->aux == 0 && air_int_width(v->type) != 0;
  case AIR_SEXT: case AIR_ZEXT:
  case AIR_ZERO: case AIR_ICMP: {
    /* The comparison result is boolean even for other operand domains. */
    unsigned n = (v->op == AIR_ICMP) ? 2u : 1u;
    AirValueId ops[2] = {v->a,v->b};
    for (unsigned k=0;k<n;k++) {
      AirValueId id=air_ssa_root_const(ssa,ops[k]);
      if (!id || id>ssa->nvals || ssa->vals[id].vec_bytes ||
          (!air_int_width(ssa->vals[id].type) && ssa->vals[id].type!=AIR_BOOL)) return 0;
    }
    return 1;
  }
  default:return 0;
  }
}

typedef struct {
  AirValueId id[AIR_SPL_REMAT_CAP], made[AIR_SPL_REMAT_CAP];
  unsigned n;
} AirSplMemRemat;

static inline int air_spl_mem_remat_plan(const AirSsa *ssa, AirValueId id,
    AirBlockId join, AirBlockId pred, AirSplMemRemat *plan, unsigned depth) {
  id = air_ssa_root_const(ssa, id);
  if (!id || depth > AIR_SPL_REMAT_CAP || ssa->vals[id].dead) return 0;
  const AirSsaVal *v = &ssa->vals[id];
  if (air_flow_dominates(&ssa->flow, v->block, pred)) return 1;
  if (v->block != join || !air_spl_mem_pure(v)) return 0;
  for (unsigned i = 0; i < plan->n; i++) if (plan->id[i] == id) return 1;
  if ((v->op == AIR_COPY || v->op == AIR_ADD || v->op == AIR_SUB) &&
      !air_spl_mem_remat_plan(ssa, v->a, join, pred, plan, depth + 1u)) return 0;
  if ((v->op == AIR_ADD || v->op == AIR_SUB) &&
      !air_spl_mem_remat_plan(ssa, v->b, join, pred, plan, depth + 1u)) return 0;
  if (plan->n == AIR_SPL_REMAT_CAP) return 0;
  plan->id[plan->n++] = id;
  return 1;
}

static inline AirValueId air_spl_mem_remat_get(const AirSsa *ssa,
    const AirSplMemRemat *plan, AirValueId id) {
  id = air_ssa_root_const(ssa, id);
  for (unsigned k = 0; k < plan->n; k++)
    if (plan->id[k] == id) return plan->made[k];
  return id;
}

/* All values/phi storage has already been reserved for the transaction. */
static inline AirValueId air_spl_mem_emit_load(AirSsa *ssa, AirBlockId pred,
    AirSsaVal load, AirSplMemRemat *remat) {
  for (unsigned k = 0; k < remat->n; k++) {
    AirSsaVal x = ssa->vals[remat->id[k]];
    if (x.op == AIR_COPY || x.op == AIR_ADD || x.op == AIR_SUB)
      x.a = air_spl_mem_remat_get(ssa, remat, x.a);
    if (x.op == AIR_ADD || x.op == AIR_SUB)
      x.b = air_spl_mem_remat_get(ssa, remat, x.b);
    x.orig_id = 0; x.line = 0; x.debug_location = 0;
    remat->made[k] = air_ssa_add_inst(ssa, pred, x);
  }
  load.a = air_spl_mem_remat_get(ssa, remat, load.a);
  load.orig_id = 0; load.line = 0; load.debug_location = 0;
  return air_ssa_add_inst(ssa, pred, load);
}

/* Plan-specific missing input proofs are evaluated before any CFG or SSA
 * mutation. A missing inner edge may be split only if it is the explicit
 * JNZ edge to its merge. The original anticipated address must dominate
 * the pred or be safely cloned from the outer join. */
static inline int air_spl_mem_inner_plan(const AirSsa *ssa,const AirSplMemPlan *plan,
    AirBlockId outer,AirValueId addr,AirSplMemRemat remat[AIR_SPL_PHI_CAP],
    uint8_t split[AIR_SPL_PHI_CAP],unsigned *extra,unsigned *nsplit) {
  *extra=0;*nsplit=0;
  for (unsigned k=0;k<plan->n;k++) {
    const AirSplMemPhi *p=&plan->phi[k];
    if (!p->load_mask) continue;
    unsigned a=p->load_mask==1u?0u:1u;
    if (p->load_mask>2u || !air_spl_mem_remat_plan(ssa,addr,outer,p->pred[a],&remat[k],0)) return 0;
    AirBlockId pred=p->pred[a];
    if (ssa->flow.off[pred+1u]-ssa->flow.off[pred]!=1u) {
      if (ssa->src->source_hints || ssa->blocks[pred].exit!=AIR_JNZ ||
          (ssa->blocks[pred].target!=p->join && ssa->blocks[pred].target_false!=p->join)) return 0;
      split[k]=1;
      if (++*nsplit+ssa->nb>256u) return 0;
    }
    *extra+=1u+remat[k].n;
  }
  return 1;
}

static inline void air_spl_mem_join_values(const AirSsa *ssa,const AirAaFacts *fa,
    const AirSplMemTree *tree,const AirMemKey *key,uint32_t orig,int can_insert,
    AirValueId val[2],AirSplMemPlan *plan) {
  *plan=(AirSplMemPlan){.budget=512u,.pure_budget=128u};
  const AirSplMemRegion *r=&tree->region[0];
  if (tree->n==1u) {
    for (unsigned a=0;a<2u;a++) val[a]=air_spl_mem_available(ssa,fa,&r->arm[a],key,orig);
  } else {
    AirValueId incoming=air_spl_mem_transfer_block(ssa,fa,r->branch,key,orig,0,plan);
    for (unsigned a=0;a<2u;a++)
      val[a]=air_spl_mem_transfer_arm(ssa,fa,tree,&r->arm[a],key,orig,incoming,plan,can_insert);
  }
}

/* Split the empty arm only when it needs a load. Appending a new block
 * preserves all other forward-edge ordinals; redirect only the original
 * join phi inputs from the former branch edge. A failed graph rebuild must
 * discard the canonical trial (the source function has not been mutated). */
static inline int air_spl_mem_split(AirSsa *ssa, AirBlockId join, AirSplMemArm *arm) {
  AirBlockId old = arm->pred;
  unsigned edge = ssa->flow.off[ssa->nb];
  AirBlockId split = air_ssa_add_block(ssa, AIR_JMP, join, 0, ssa->blocks[old].line);
  if (split == AIR_FLOW_NONE) return 0;
  AirSsaBlock *pb = &ssa->blocks[old];
  if (pb->target == join) pb->target = split;
  else pb->target_false = split;
  for (AirValueId id = ssa->blocks[join].first_phi; id; id = ssa->vals[id].next) {
    AirSsaVal *v = &ssa->vals[id];
    for (unsigned j = 0; j < v->arg_count; j++) {
      AirSsaPhiArg *args = ssa->phi_args + v->arg_first;
      if (args[j].pred == old) {
        AirSsaPhiArg moved = args[j];
        moved.pred = split;
        moved.edge = edge;
        /* The appended predecessor is last in reverse CSR order. */
        memmove(args + j, args + j + 1u,
                (v->arg_count - j - 1u) * sizeof *args);
        args[v->arg_count - 1u] = moved;
        break;
      }
    }
  }
  arm->pred = split;
  arm->edge = edge;
  if (!air_ssa_rebuild_flow(ssa)) return -1;
  ssa->uses_valid = 0;
  ssa->pruned_clean = 0;
  return 1;
}

/* Common transaction for inner planned phis, used by acyclic and LOOP
 * productions. Edge splitting precedes all phi IDs; loads fill their
 * deliberately missing operands after committed child-first phi IDs. */
static inline int air_spl_mem_split_inner(AirSsa *ssa,AirSplMemPlan *plan,
                                           const uint8_t split[AIR_SPL_PHI_CAP]) {
  for (unsigned k=0;k<plan->n;k++) if (split[k]) {
    AirSplMemPhi *p=&plan->phi[k];unsigned a=p->load_mask==1u?0u:1u;
    AirSplMemArm ar={.pred=p->pred[a],.edge=p->edge[a]};
    if (air_spl_mem_split(ssa,p->join,&ar)!=1) return 0;
    p->pred[a]=ar.pred;p->edge[a]=ar.edge;
  }
  return 1;
}
static inline int air_spl_mem_emit_inner(AirSsa *ssa,AirSplMemPlan *plan,AirType type,
    AirSsaVal load,AirSplMemRemat remat[AIR_SPL_PHI_CAP]) {
  AirValueId phi_base=ssa->nvals;
  for (unsigned k=0;k<plan->n;k++) air_spl_mem_emit_phi(ssa,type,&plan->phi[k]);
  for (unsigned k=0;k<plan->n;k++) if (plan->phi[k].load_mask) {
    const AirSplMemPhi *p=&plan->phi[k];unsigned a=p->load_mask==1u?0u:1u;
    AirValueId ld=air_spl_mem_emit_load(ssa,p->pred[a],load,&remat[k]);
    AirSsaVal *ph=&ssa->vals[phi_base+k+1u];
    int patched=0;
    for (unsigned j=0;j<ph->arg_count;j++) {
      AirSsaPhiArg *arg=&ssa->phi_args[ph->arg_first+j];
      if (arg->pred==p->pred[a] && arg->edge==p->edge[a]) {arg->val=ld;patched=1;break;}
    }
    if (!patched) return 0;
  }
  return 1;
}

/* A bounded terminal return DAG consumes exact incoming values in each
 * dedicated arm, instead of creating parallel phi transfers and a join
 * jump. Both the one-load partial triangle and fully redundant flat
 * diamond use this same clone/remap path. No new IR or store motion. */
typedef struct {
  AirValueId load[3], op[2], result;
  unsigned nload, nop, used;
} AirSplMemReturnDag;

static inline int air_spl_mem_return_dag_op(const AirSsaVal *v, int mul) {
  if (v->kind != AIR_SSA_KIND_INST || v->symbol_kind != AIR_SYMBOL_NONE ||
      v->vec_bytes || v->aux || v->c || !air_int_width(v->type)) return 0;
  switch (v->op) {
  case AIR_ADD: case AIR_SUB: case AIR_AND: case AIR_OR: case AIR_XOR:
    return 1;
  case AIR_MUL: return mul;
  default: return 0;
  }
}

static inline int air_spl_mem_return_dag_scalar(const AirSsa *ssa, AirValueId id) {
  return id && id <= ssa->nvals && !ssa->vals[id].dead &&
      !ssa->vals[id].vec_bytes && air_int_width(ssa->vals[id].type);
}

static inline int air_spl_mem_return_dag_external(const AirSsa *ssa,
    AirValueId id, const AirSplMemArm arms[2]) {
  return air_spl_mem_return_dag_scalar(ssa,id) &&
      air_flow_dominates(&ssa->flow,ssa->vals[id].block,arms[0].pred) &&
      air_flow_dominates(&ssa->flow,ssa->vals[id].block,arms[1].pred);
}

/* Partial motion is still restricted to the original first anticipated
 * load in a flat triangle. A return suffix must form a 1–2 operation
 * chain from that load; all other operands dominate both predecessor
 * edges. The narrower op whitelist excludes multiplication here. */
static inline int air_spl_mem_return_suffix(const AirSsa *ssa, AirBlockId join,
    AirValueId load, const AirSplMemArm arms[2], AirSplMemReturnDag *dag) {
  const AirSsaBlock *block = &ssa->blocks[join];
  if (block->exit != AIR_RET || block->first_phi) return 0;
  dag->load[0] = load; dag->nload = 1u;
  AirValueId last = load;
  for (AirValueId id = ssa->vals[load].next; id; id = ssa->vals[id].next) {
    const AirSsaVal *v = &ssa->vals[id];
    if (v->dead) continue;
    if (dag->nop == 2u || !air_spl_mem_return_dag_op(v,0) ||
        air_ssa_root_const(ssa,id) != id) return 0;
    AirValueId op[2] = {air_ssa_root_const(ssa,v->a),
                        air_ssa_root_const(ssa,v->b)};
    if (op[0] != last && op[1] != last) return 0;
    for (unsigned k = 0; k < 2u; k++) {
      AirValueId x = op[k];
      if (!air_spl_mem_return_dag_scalar(ssa,x)) return 0;
      if (x != load && x != last && !air_spl_mem_return_dag_external(ssa,x,arms))
        return 0;
    }
    dag->op[dag->nop++] = id;
    last = id;
  }
  dag->result = last;
  return dag->nop && air_ssa_root_const(ssa,block->result) == last;
}

/* Walk the return expression backwards, accepting at most two typed
 * arithmetic nodes and already-proven exact load leaves. Postorder
 * recording gives a bounded topological clone sequence. All other leaves
 * must dominate both edges; arbitrary join-local values are rejected. */
static inline int air_spl_mem_return_dag_visit(const AirSsa *ssa, AirBlockId join,
    const AirSplMemArm arms[2], AirSplMemReturnDag *dag, AirValueId id,
    unsigned depth) {
  id = air_ssa_root_const(ssa,id);
  if (!air_spl_mem_return_dag_scalar(ssa,id) || depth > 3u) return 0;
  for (unsigned k=0;k<dag->nload;k++) if (id==dag->load[k]) {
    dag->used |= 1u << k;
    return 1;
  }
  for (unsigned k=0;k<dag->nop;k++) if (id==dag->op[k]) return 1;
  const AirSsaVal *v=&ssa->vals[id];
  if (v->block != join) return air_spl_mem_return_dag_external(ssa,id,arms);
  if (dag->nop == 2u || !air_spl_mem_return_dag_op(v,1)) return 0;
  if (!air_spl_mem_return_dag_visit(ssa,join,arms,dag,v->a,depth+1u) ||
      !air_spl_mem_return_dag_visit(ssa,join,arms,dag,v->b,depth+1u) ||
      dag->nop == 2u) return 0;
  dag->op[dag->nop++] = id;
  return 1;
}

static inline AirValueId air_spl_mem_return_dag_operand(const AirSsa *ssa,
    const AirSplMemReturnDag *dag, const AirValueId value[3],
    const AirValueId made[2], AirValueId id) {
  id = air_ssa_root_const(ssa,id);
  for (unsigned k=0;k<dag->nload;k++) if (id==dag->load[k]) return value[k];
  for (unsigned k=0;k<dag->nop;k++) if (id==dag->op[k]) return made[k];
  return id;
}

static inline AirValueId air_spl_mem_emit_return_dag(AirSsa *ssa, AirBlockId pred,
    const AirSplMemReturnDag *dag, const AirValueId value[3]) {
  AirValueId made[2] = {0,0};
  for (unsigned k=0;k<dag->nop;k++) {
    AirSsaVal v=ssa->vals[dag->op[k]];
    v.a=air_spl_mem_return_dag_operand(ssa,dag,value,made,v.a);
    v.b=air_spl_mem_return_dag_operand(ssa,dag,value,made,v.b);
    if (!v.a || !v.b) return 0;
    v.orig_id=0; v.line=0; v.debug_location=0;
    made[k]=air_ssa_add_inst(ssa,pred,v);
    if (!made[k]) return 0;
  }
  return air_spl_mem_return_dag_operand(ssa,dag,value,made,dag->result);
}

/* A terminal join that returns just the anticipated load has no meaningful
 * work after the edge value. Returning directly from each dedicated arm
 * avoids two phi transfers, a cross-block home and the extra join jump.
 * Other phis may be affected by the removed edge ordinals, so reindex the
 * CFG and remap reachable phi inputs with the common SSA helper. */
static inline int air_spl_mem_return(AirSsa *ssa, const AirSplMemArm arms[2],
                                    const AirValueId val[2]) {
  for (unsigned a = 0; a < 2; a++) {
    AirSsaBlock *b = &ssa->blocks[arms[a].pred];
    b->exit = AIR_RET;
    b->result = val[a];
    b->target = b->target_false = 0;
  }
  if (!air_ssa_rebuild_flow(ssa)) return 0;
  for (unsigned b = 0; b < ssa->nb; b++) {
    if (!ssa->flow.reachable[b]) continue;
    for (AirValueId p = ssa->blocks[b].first_phi; p; p = ssa->vals[p].next) {
      AirSsaVal *v = &ssa->vals[p];
      if (!v->dead && air_ssa_remap_phi_inputs(ssa, v, b) < 0) return 0;
    }
  }
  ssa->uses_valid = 0;
  ssa->pruned_clean = 0;
  return 1;
}

/* Full diamond: a terminal result depends on two or three exact
 * fully available integer loads and no more than two arithmetic nodes.
 * Pure address calculations may appear in the join but are not cloned;
 * every load leaf must be used by the return DAG. We never move a load
 * ahead of another read or effect, because all reads are eliminated.
 * Each nonempty arm already has a dedicated incoming predecessor. */
static inline int air_spl_mem_full_return_dag(AirSsa *ssa, const AirAaFacts *fa,
    AirBlockId join, const AirSplMemArm arms[2], unsigned cap) {
  const AirSsaBlock *block=&ssa->blocks[join];
  if (block->exit!=AIR_RET || block->first_phi || !arms[0].n || !arms[1].n ||
      cap<2u) return 0;
  AirSplMemReturnDag dag={0};
  AirMemKey keys[3];
  AirValueId value[2][3]={{0}};
  unsigned count=0;
  for (AirValueId id=block->first_inst;id;id=ssa->vals[id].next) {
    const AirSsaVal *v=&ssa->vals[id];
    if (v->dead) continue;
    if (++count>16u) return 0;
    if (v->op!=AIR_LOAD) {
      if (!air_spl_mem_pure(v) && !air_spl_mem_return_dag_op(v,1)) return 0;
      continue;
    }
    AirMemKey key;
    if (dag.nload==3u || dag.nload==cap || v->vec_bytes ||
        !air_mem_build_key(ssa,v,&key) || key.is_float ||
        !air_int_width(key.type) || air_ssa_root_const(ssa,id)!=id) return 0;
    keys[dag.nload]=key;
    dag.load[dag.nload++]=id;
  }
  if (dag.nload<2u) return 0;
  dag.result=air_ssa_root_const(ssa,block->result);
  if (!air_spl_mem_return_dag_visit(ssa,join,arms,&dag,dag.result,0u) ||
      !dag.nop || dag.used != (1u<<dag.nload)-1u) return 0;
  /* Only scan predecessors after the bounded result DAG is viable. */
  for (unsigned k=0;k<dag.nload;k++) for (unsigned a=0;a<2u;a++) {
    value[a][k]=air_spl_mem_available(ssa,fa,&arms[a],&keys[k],
                                     ssa->vals[dag.load[k]].orig_id);
    if (!value[a][k]) return 0;
  }
  unsigned extra=2u*dag.nop;
  if (!air_flow_charge(&ssa->budget,extra+dag.nload)) return 0;
  void *p=air_ssa_grow(ssa->vals,&ssa->vcap,ssa->nvals+extra+1u,
                       sizeof *ssa->vals,2u*AIR_MAX_VALUES);
  if (!p) return 0;
  ssa->vals=p;
  AirValueId ret[2];
  for (unsigned a=0;a<2u;a++) {
    ret[a]=air_spl_mem_emit_return_dag(ssa,arms[a].pred,&dag,value[a]);
    if (!ret[a]) return -1;
  }
  if (!air_spl_mem_return(ssa,arms,ret)) return -1;
  return (int)dag.nload;
}

static inline int air_spl_mem_pre(AirSsa *ssa, const AirAaFacts *fa) {
  const AirFunction *f = ssa->src;
  if (!f || !fa || f->has_setjmp || f->npins || f->nasms || f->x64_cfi ||
      f->x64_place_raw || f->bc_fail_fn || ssa->nb < 3u || ssa->nb > 256u ||
      ssa->flow.n != ssa->nb || !ssa->flow.cyclic || !ssa->flow.idom) return 0;
  unsigned changed = 0;
  for (AirBlockId join = 1u; join < ssa->nb && changed < 8u; join++) {
    AirSplMemTree tree;
    if (!air_spl_mem_region(ssa, join, &tree)) continue;
    AirSplMemArm *arms = tree.region[0].arm;
    if (tree.n==1u && !f->source_hints) {
      int n=air_spl_mem_full_return_dag(ssa,fa,join,arms,8u-changed);
      if (n<0) return -1;
      if (n) { changed+=(unsigned)n; continue; }
    }
    /* Only the first ordinary read may be PRE-partial. Subsequent reads
     * in the bounded read-only prefix must be fully redundant: inserting a
     * missing load above a preceding read could change fault order. A
     * retained read does not clobber availability. Stop before any write,
     * opaque/volatile effect or non-pure computation. Capture next before
     * replace_with unlinks the current node. Every subsequent full hit
     * preserves this CFG, so the region and its edge ordinals remain valid. */
    unsigned prefix = 0, region_hits = 0;
    int full_only = 0;
    AirValueId next_id;
    for (AirValueId id = ssa->blocks[join].first_inst; id &&
         region_hits < 3u && changed < 8u; id = next_id) {
      const AirSsaVal *v = &ssa->vals[id];
      next_id = v->next;
      if (v->dead) continue;
      if (++prefix > 16u) break;
      if (v->op != AIR_LOAD) {
        if (!air_spl_mem_prefix_pure(ssa,v)) break;
        continue;
      }
      AirMemKey key;
      if (v->vec_bytes || !air_mem_build_key(ssa, v, &key) ||
          key.is_float || !air_int_width(key.type)) break;
      AirSsaVal load = *v; /* no pointer into growable value arena survives */
      AirValueId val[2];
      AirSplMemPlan plan;
      AirSplMemRemat inner_remat[AIR_SPL_PHI_CAP]={0};
      uint8_t inner_split[AIR_SPL_PHI_CAP]={0};
      unsigned inner_extra=0,inner_nsplit=0;
      air_spl_mem_join_values(ssa,fa,&tree,&key,load.orig_id,!full_only,val,&plan);
      if (plan.exhausted) break;
      if (!air_spl_mem_inner_plan(ssa,&plan,join,load.a,inner_remat,inner_split,&inner_extra,&inner_nsplit)) {
        /* Fall back to the original conservative composition if the
         * inner address/edge cannot be materialized. No edits yet. */
        air_spl_mem_join_values(ssa,fa,&tree,&key,load.orig_id,0,val,&plan);
        if (plan.exhausted) break;
        inner_extra=inner_nsplit=0;
        memset(inner_remat,0,sizeof inner_remat);memset(inner_split,0,sizeof inner_split);
      }
      if ((!val[0] && !val[1]) || (full_only && (!val[0] || !val[1]))) {
        full_only = 1;
        continue;
      }
      if (val[0] && val[0] == val[1] && val[0] <= ssa->nvals &&
          air_flow_dominates(&ssa->flow, ssa->vals[val[0]].block, join)) {
        air_ssa_replace_with(ssa, id, val[0]);
        changed++;
        region_hits++;
        full_only = 1;
        continue;
      }
      AirSplMemRemat remat = {0};
      unsigned missing = !val[0] ? 0u : !val[1] ? 1u : 2u;
      unsigned extra = 1u + plan.n + inner_extra;
      /* A return-only join is cheaper to lower directly than via a phi.
       * Source hint tables are indexed by original block, so retain the join
       * when the frontend attached one. */
      int terminal = !full_only && !f->source_hints && ssa->blocks[join].exit == AIR_RET &&
          air_ssa_root_const(ssa, ssa->blocks[join].result) == id && !v->next;
      unsigned split_arm = missing < 2u && !arms[missing].n ? missing : 2u;
      AirSplMemReturnDag suffix = {0};
      /* Only the newly split missing edge of a flat triangle benefits from
       * this tiny suffix copy; keep the prior-read fault-order gate. */
      int copy_suffix = !full_only && tree.n == 1u && split_arm < 2u &&
          !f->source_hints && air_spl_mem_return_suffix(ssa,join,id,arms,&suffix);
      if (copy_suffix) {
        terminal = 1;
        extra += 2u * suffix.nop;
      }
      if (terminal) {
        if (!arms[0].n) split_arm = 0u;
        if (!arms[1].n) split_arm = 1u;
      }
      int split = split_arm < 2u;
      if (missing < 2u) {
        AirBlockId pred = arms[missing].pred;
        if (!air_spl_mem_remat_plan(ssa, load.a, join, pred, &remat, 0u)) break;
        extra += remat.n + 1u;
      }
      if ((split && f->source_hints) || ssa->nb+inner_nsplit+(unsigned)split>256u) break;
      unsigned nphi_args = 2u * (plan.n + 1u);
      if (!air_flow_charge(&ssa->budget, extra + nphi_args + inner_nsplit + (split ? 1u : 0u))) break;
      void *p = air_ssa_grow(ssa->vals, &ssa->vcap, ssa->nvals + extra + 1u,
                             sizeof *ssa->vals, 2u * AIR_MAX_VALUES);
      if (!p) break;
      ssa->vals = p;
      p = air_ssa_grow(ssa->phi_args, &ssa->phi_arg_cap, ssa->nphi_args + nphi_args,
                      sizeof *ssa->phi_args, 4u * AIR_MAX_VALUES);
      if (!p) break;
      ssa->phi_args = p; /* all storage reserved before creating definitions */
      if (!air_spl_mem_split_inner(ssa,&plan,inner_split)) return -1;
      if (split) {
        int ok = air_spl_mem_split(ssa, join, &arms[split_arm]);
        if (ok < 0 || (!ok && inner_nsplit)) return -1;
        if (!ok) break;
      }
      if (!air_spl_mem_emit_inner(ssa,&plan,key.type,load,inner_remat)) return -1;
      if (missing < 2u)
        val[missing] = air_spl_mem_emit_load(ssa, arms[missing].pred, load, &remat);
      if (terminal) {
        if (copy_suffix) {
          for (unsigned a = 0; a < 2u; a++) {
            AirValueId value[3]={val[a],0,0};
            val[a] = air_spl_mem_emit_return_dag(ssa,arms[a].pred,&suffix,value);
            if (!val[a]) return -1;
          }
        }
        if (!air_spl_mem_return(ssa, arms, val)) return -1;
        changed++;
        break;
      }
      AirSplMemPhi merge = {.join=join, .pred={arms[0].pred,arms[1].pred},
        .edge={arms[0].edge,arms[1].edge}, .value={val[0],val[1]}};
      AirValueId phi = air_spl_mem_emit_phi(ssa, key.type, &merge);
      air_ssa_replace_with(ssa, id, phi);
      changed++;
      region_hits++;
      if (missing < 2u || inner_extra) break; /* split/partial ends the production */
      full_only = 1;
    }
  }
  return changed;
}

/* The loop grammar production: a header with one entry edge and one
 * backedge, and an acyclic series of blocks on the returning path. Exits
 * from the header/latch are permitted; they never execute a newly inserted
 * entry-edge load. Other shapes retain existing loop optimizers. */
typedef struct {
  AirSplMemArm entry, back;
  AirSplMemTree tree;
} AirSplMemLoop;

static inline int air_spl_mem_loop_region(const AirSsa *ssa, AirBlockId h,
                                          AirSplMemLoop *loop) {
  const AirFlow *g = &ssa->flow;
  if (!g->reachable[h] || !g->cyclic[h] ||
      g->roff[h + 1u] - g->roff[h] != 2u) return 0;
  AirBlockId a = g->from[g->roff[h]], b = g->from[g->roff[h] + 1u];
  int la = air_flow_dominates(g, h, a), lb = air_flow_dominates(g, h, b);
  if (la == lb) return 0;
  AirBlockId pre = la ? b : a, latch = la ? a : b;
  if (!g->reachable[pre] || !g->reachable[latch] ||
      !air_flow_dominates(g, pre, h)) return 0;
  loop->entry = (AirSplMemArm){.pred=pre,.branch=pre};
  loop->back = (AirSplMemArm){.pred=latch,.branch=h};
  /* Exactly one concrete incoming edge on either side, retaining its
   * forward CSR ordinal even if the entry edge is critical. */
  for (unsigned side = 0; side < 2; side++) {
    AirSplMemArm *arm = side ? &loop->back : &loop->entry;
    unsigned n = 0;
    for (unsigned e = g->off[arm->pred]; e < g->off[arm->pred + 1u]; e++)
      if (g->to[e] == h) { arm->edge = e; n++; }
    if (n != 1u) return 0;
  }
  AirBlockId cur=latch, next=h;
  AirSplMemTree *tree=&loop->tree;
  memset(tree,0,sizeof *tree);
  tree->seen[h]=1;
  int nested_branch=0;
  while (cur != h) {
    AirSplMemArm *arm = &loop->back;
    if (cur >= ssa->nb || arm->n == AIR_SPL_ARM_CAP || !g->reachable[cur] ||
        tree->seen[cur] || !air_flow_dominates(g,h,cur)) return 0;
    unsigned count = g->off[cur + 1u] - g->off[cur];
    if (!nested_branch && ((count != 1u && (arm->n || count != 2u || ssa->blocks[cur].exit != AIR_JNZ)) ||
        (g->to[g->off[cur]] != next &&
         (count != 2u || g->to[g->off[cur] + 1u] != next)))) return 0;
    tree->seen[cur]=1;
    unsigned pos=arm->n++;
    arm->block[pos]=cur;
    arm->nested[pos]=0;
    next=cur;
    unsigned np=g->roff[cur+1u]-g->roff[cur];
    if (np==1u) {
      cur=g->from[g->roff[cur]];
      nested_branch=0;
    } else if (np==2u) {
      /* The whole nested parallel component must lie inside this natural
       * loop. Its branch may be the header itself; seen[h] prevents any
       * arm from crossing back through the header. Each arm has the same
       * single-exit/single-entry proof as an ordinary SPL join. */
      int inner=air_spl_mem_region_rec(ssa,cur,AIR_FLOW_NONE,tree,0);
      if (inner<0) return 0;
      AirBlockId branch=tree->region[inner].branch;
      if (!air_flow_dominates(g,h,branch)) return 0;
      arm->nested[pos]=(uint8_t)(inner+1);
      cur=branch;
      nested_branch=1;
    } else return 0;
  }
  /* A nested parallel node rooted at the header already proved both of
   * its successor edges; the unique latch is unchanged. */
  if (nested_branch) return 1;
  unsigned count = g->off[h + 1u] - g->off[h];
  return (count == 1u || (count == 2u && ssa->blocks[h].exit == AIR_JNZ)) &&
      (g->to[g->off[h]] == next || (count == 2u && g->to[g->off[h] + 1u] == next));
}

/* The last memory definition on the returning series, or the header load
 * itself when the whole iteration leaves the tracked memory unchanged.
 * Start after the original load on the header; a return to the header is
 * the only way to enter the recognized series. */
static inline AirValueId air_spl_mem_loop_next(const AirSsa *ssa,
    const AirAaFacts *fa, const AirSplMemArm *back, const AirMemKey *key,
    AirValueId load, uint32_t orig) {
  unsigned budget=256u;
  for (unsigned k=0;k<=back->n;k++) {
    AirBlockId b=k==back->n ? back->branch : back->block[k];
    for (AirValueId id=ssa->blocks[b].last_inst; id; id=ssa->vals[id].prev) {
      if (id==load) return load;
      if (!budget--) return 0;
      const AirSsaVal *v=&ssa->vals[id];
      if (v->dead) continue;
      if (v->op==AIR_CALL || air_mem_inst_is_barrier(ssa,v)) return 0;
      if (v->op!=AIR_LOAD && v->op!=AIR_STORE) continue;
      AirMemKey other;
      if (!air_mem_build_key(ssa,v,&other)) return 0;
      if (v->op==AIR_LOAD) {
        if (air_spl_mem_same_load(key,&other) && !v->vec_bytes) return id;
      } else if (air_mem_same_location(key,&other)) {
        return air_spl_mem_store_rhs(ssa,v,key,&other);
      } else if (air_mem_may_alias(ssa,fa,key,orig,&other,v->orig_id)) return 0;
    }
  }
  return 0;
}

/* Keep a loop-carried old value's final pure uses before the next value
 * is formed, when data dependencies allow. This shortens their overlap so
 * the native allocator can coalesce the recurrence, rather than producing a
 * critical-edge copy solely because the accumulator use followed a store.
 * No memory op is moved and no arithmetic with trapping/FP semantics is
 * admitted. Plan the entire advance before mutating the instruction list. */
static inline int air_spl_mem_advance_pure(const AirSsaVal *v) {
  if (v->kind!=AIR_SSA_KIND_INST || v->symbol_kind!=AIR_SYMBOL_NONE ||
      v->vec_bytes || !air_int_width(v->type)) return 0;
  switch(v->op) {
  case AIR_ADD:case AIR_SUB:case AIR_AND:case AIR_OR:case AIR_XOR:
  case AIR_COPY:case AIR_BNOT:case AIR_NEG:
    return v->aux==0;
  case AIR_SEXT:case AIR_ZEXT:return 1;
  default:return 0;
  }
}
static inline int air_spl_mem_before(const AirSsa *ssa, AirBlockId block,
    AirValueId point, AirValueId id, const AirValueId *moves, unsigned nm) {
  id=air_ssa_root_const(ssa,id);
  if (!id) return 0;
  const AirSsaVal *v=&ssa->vals[id];
  if (v->block!=block) return air_flow_dominates(&ssa->flow,v->block,block);
  if (v->kind==AIR_SSA_KIND_PHI) return 1;
  for (unsigned k=0;k<nm;k++) if (moves[k]==id) return 1;
  unsigned budget=128u;
  for (AirValueId p=ssa->vals[point].prev;p && budget--;p=ssa->vals[p].prev) if(p==id)return 1;
  return 0;
}
static inline void air_spl_mem_advance_old_uses(AirSsa *ssa, AirValueId load, AirValueId next) {
  if (ssa->src->x64_debug || !next || !air_spl_mem_advance_pure(&ssa->vals[next])) return;
  const AirSsaVal *producer=&ssa->vals[next];
  if (air_ssa_root_const(ssa,producer->a)!=load &&
      (air_arity(producer->op)<2 || air_ssa_root_const(ssa,producer->b)!=load)) return;
  AirBlockId b=producer->block;
  AirValueId moves[8];unsigned nm=0,budget=128u;
  for (AirValueId id=producer->next;id;id=ssa->vals[id].next) {
    if (!budget--) return;
    const AirSsaVal *v=&ssa->vals[id];if(v->dead)continue;
    if(v->op==AIR_CALL) return; /* opaque argument uses */
    int ar=air_arity(v->op),uses=0;
    AirValueId ops[3]={v->a,v->b,v->c};
    for (int k=0;k<ar;k++) uses|=air_ssa_root_const(ssa,ops[k])==load;
    if (!uses) continue;
    if (nm==8u || !air_spl_mem_advance_pure(v)) return;
    for (int k=0;k<ar;k++) if(!air_spl_mem_before(ssa,b,next,ops[k],moves,nm))return;
    moves[nm++]=id;
  }
  if (air_exit_has_value(ssa->blocks[b].exit) &&
      air_ssa_root_const(ssa,ssa->blocks[b].result)==load) return;
  for (unsigned k=0;k<nm;k++) {
    AirValueId id=moves[k];air_ssa_unlink_inst(ssa,id);
    AirSsaVal *p=&ssa->vals[next],*v=&ssa->vals[id];
    AirValueId prev=p->prev;v->prev=prev;v->next=next;p->prev=id;
    if(prev)ssa->vals[prev].next=id;else ssa->blocks[b].first_inst=id;
  }
  if (nm) {ssa->uses_valid=0;ssa->pruned_clean=0;}
}

/* Top-tested natural loops often put the first memory read in the entry
 * block after a pure header guard. The original loop header still owns
 * the recurrence phi. If the initial value is missing, reproduce only
 * the pure first-visit guard, seed on its entered edge, and feed the
 * header through one merge. On the zero-trip edge the dummy seed is never
 * observed: the original guard sees identical initial SSA inputs, executes
 * no effect, and exits before the original read block. This avoids changing
 * existing header/exit phis or speculatively touching memory. */
enum { AIR_SPL_GUARD_CAP=8 };
typedef struct {
  AirValueId id[AIR_SPL_GUARD_CAP],made[AIR_SPL_GUARD_CAP];
  AirValueId operand[AIR_SPL_GUARD_CAP][3],cond;
  AirBlockId block,seed,merge;
  unsigned n;
  int enter_true;
} AirSplMemGuard;

static inline AirValueId air_spl_mem_guard_operand(const AirSsa *ssa,
    const AirSplMemGuard *p,AirBlockId h,AirBlockId pre,AirValueId id) {
  id=air_ssa_root_const(ssa,id);
  if (!id || id>ssa->nvals || ssa->vals[id].dead) return 0;
  const AirSsaVal *v=&ssa->vals[id];
  if (v->block!=h) return air_flow_dominates(&ssa->flow,v->block,pre)?id:0;
  if (v->kind==AIR_SSA_KIND_PHI) {
    for (unsigned j=0;j<v->arg_count;j++) {
      const AirSsaPhiArg *arg=&ssa->phi_args[v->arg_first+j];
      if (arg->pred!=pre) continue;
      AirValueId in=air_ssa_root_const(ssa,arg->val);
      if (in && in<=ssa->nvals && !ssa->vals[in].dead &&
          air_flow_dominates(&ssa->flow,ssa->vals[in].block,pre)) return in;
      return 0;
    }
    return 0;
  }
  for (unsigned k=0;k<p->n;k++) if (p->id[k]==id) return id;
  return 0;
}
static inline int air_spl_mem_guard_plan(const AirSsa *ssa,AirBlockId h,
    AirBlockId pre,AirBlockId body,AirSplMemGuard *p) {
  const AirSsaBlock *bb=&ssa->blocks[h],*pb=&ssa->blocks[pre];
  if (ssa->src->source_hints || ssa->nb+3u>256u || bb->exit!=AIR_JNZ ||
      (pb->exit!=AIR_JMP && pb->exit!=AIR_NEXT && pb->exit!=AIR_JNZ)) return 0;
  p->enter_true=bb->target==body;
  if (!p->enter_true && bb->target_false!=body) return 0;
  for (AirValueId id=bb->first_inst;id;id=ssa->vals[id].next) {
    const AirSsaVal *v=&ssa->vals[id];
    if (v->dead) continue;
    if (p->n==AIR_SPL_GUARD_CAP || !air_spl_mem_prefix_pure(ssa,v)) return 0;
    AirValueId ops[3]={v->a,v->b,v->c};
    int ar=air_arity(v->op);
    for (int k=0;k<ar;k++) {
      AirValueId in=air_spl_mem_guard_operand(ssa,p,h,pre,ops[k]);
      if (!in) return 0;
      p->operand[p->n][k]=in;
    }
    p->id[p->n++]=id;
  }
  p->cond=air_spl_mem_guard_operand(ssa,p,h,pre,bb->result);
  return p->cond!=0;
}
static inline AirValueId air_spl_mem_guard_value(const AirSplMemGuard *p,AirValueId id) {
  for (unsigned k=0;k<p->n;k++) if (p->id[k]==id) return p->made[k];
  return id;
}
static inline int air_spl_mem_guard_blocks(AirSsa *ssa,AirBlockId h,
    AirSplMemArm *entry,AirSplMemGuard *p) {
  AirBlockId pre=entry->pred;
  /* AIR_NEXT has an implicit edge; turn it into the equivalent explicit
   * edge before the ordinary split helper changes its target. */
  if (ssa->blocks[pre].exit==AIR_NEXT) {
    if (pre+1u!=h) return 0;
    ssa->blocks[pre].exit=AIR_JMP;ssa->blocks[pre].target=h;
  }
  if (air_spl_mem_split(ssa,h,entry)!=1) return 0;
  p->merge=entry->pred;
  AirBlockId guard=ssa->nb,seed=guard+1u;
  p->block=air_ssa_add_block(ssa,AIR_JNZ,p->enter_true?seed:p->merge,
                             p->enter_true?p->merge:seed,0);
  if (p->block!=guard) return 0;
  p->seed=air_ssa_add_block(ssa,AIR_JMP,p->merge,0,0);
  if (p->seed!=seed) return 0;
  if (ssa->blocks[pre].target==p->merge) ssa->blocks[pre].target=guard;
  else if (ssa->blocks[pre].target_false==p->merge) ssa->blocks[pre].target_false=guard;
  else return 0;
  return air_ssa_rebuild_flow(ssa);
}
/* Shared first-visit pure guard cloning and guarded seed phi. The
 * caller supplies exactly one value on the entered edge (memory read or
 * certified call), never on the bypass. Keep the existing guard CFG and
 * phi remap as the sole implementation. */
static inline int air_spl_mem_guard_clone(AirSsa *ssa,AirSplMemGuard *p) {
  for (unsigned k=0;k<p->n;k++) {
    AirSsaVal v=ssa->vals[p->id[k]];int ar=air_arity(v.op);
    if (ar>=1) v.a=air_spl_mem_guard_value(p,p->operand[k][0]);
    if (ar>=2) v.b=air_spl_mem_guard_value(p,p->operand[k][1]);
    if (ar>=3) v.c=air_spl_mem_guard_value(p,p->operand[k][2]);
    v.orig_id=0;v.line=0;v.debug_location=0;
    p->made[k]=air_ssa_add_inst(ssa,p->block,v);
    if(!p->made[k])return 0;
  }
  ssa->blocks[p->block].result=air_spl_mem_guard_value(p,p->cond);
  return ssa->blocks[p->block].result!=0;
}
static inline AirValueId air_spl_mem_guard_phi(AirSsa *ssa,const AirSplMemGuard *p,
    AirType type,AirValueId dummy,AirValueId init) {
  if(!dummy||!init)return 0;
  unsigned e=ssa->flow.off[p->block]+(p->enter_true?0u:1u);
  if (ssa->flow.to[e]!=p->merge || ssa->flow.to[ssa->flow.off[p->seed]]!=p->merge) return 0;
  AirSplMemPhi merge={.join=p->merge,.pred={p->block,p->seed},
    .edge={e,ssa->flow.off[p->seed]},.value={dummy,init}};
  return air_spl_mem_emit_phi(ssa,type,&merge);
}
static inline AirValueId air_spl_mem_guard_emit(AirSsa *ssa,AirSplMemGuard *p,
    AirSsaVal load,AirSplMemRemat *remat) {
  if(!air_spl_mem_guard_clone(ssa,p))return 0;
  AirValueId dummy=air_ssa_add_inst(ssa,p->block,(AirSsaVal){.op=AIR_IMM,.type=load.type,.imm=0});
  AirValueId init=air_spl_mem_emit_load(ssa,p->seed,load,remat);
  return air_spl_mem_guard_phi(ssa,p,load.type,dummy,init);
}

/* A top-tested returning series begins at the unique body successor.
 * Do not consider a body read when the header has any effect or memory
 * read, or when the header itself is the branch of a parallel production. */
static inline AirBlockId air_spl_mem_loop_read_block(const AirSsa *ssa,
    AirBlockId h,const AirSplMemLoop *loop) {
  if (ssa->blocks[h].exit!=AIR_JNZ || !loop->back.n) return h;
  unsigned j=loop->back.n-1u;
  AirBlockId b=loop->back.block[j];
  if (loop->back.nested[j] || ssa->flow.roff[b+1u]-ssa->flow.roff[b]!=1u ||
      ssa->flow.from[ssa->flow.roff[b]]!=h ||
      (ssa->blocks[h].target!=b && ssa->blocks[h].target_false!=b)) return h;
  unsigned n=0;
  for (AirValueId id=ssa->blocks[h].first_inst;id;id=ssa->vals[id].next) {
    if (ssa->vals[id].dead) continue;
    if (++n>AIR_SPL_GUARD_CAP || !air_spl_mem_prefix_pure(ssa,&ssa->vals[id])) return h;
  }
  return b;
}

static inline AirValueId air_spl_mem_loop_value(const AirSsa *ssa,const AirAaFacts *fa,
    const AirSplMemLoop *loop,const AirMemKey *key,AirValueId load,AirSplMemPlan *plan,int can_insert) {
  *plan=(AirSplMemPlan){.budget=512u,.pure_budget=128u};
  const AirSsaVal *v=&ssa->vals[load];
  if (!loop->tree.n) return air_spl_mem_loop_next(ssa,fa,&loop->back,key,load,v->orig_id);
  AirValueId after=air_spl_mem_transfer_from(ssa,fa,v->next,key,v->orig_id,load,plan);
  AirSplMemArm rest=loop->back;
  if (v->block!=rest.branch) {
    if (!rest.n || rest.block[rest.n-1u]!=v->block || rest.nested[rest.n-1u]) return 0;
    rest.n--;
  }
  return air_spl_mem_transfer_arm(ssa,fa,&loop->tree,&rest,key,v->orig_id,after,plan,can_insert);
}

static inline int air_spl_mem_loop_pre(AirSsa *ssa, const AirAaFacts *fa) {
  const AirFunction *f=ssa->src;
  if (!f || !fa || f->has_setjmp || f->npins || f->nasms || f->x64_cfi ||
      f->x64_place_raw || f->bc_fail_fn || ssa->nb<2u || ssa->nb>256u ||
      ssa->flow.n!=ssa->nb || !ssa->flow.cyclic || !ssa->flow.idom) return 0;
  unsigned changed=0;
  for (AirBlockId h=1u;h<ssa->nb && changed<4u;h++) {
    AirSplMemLoop loop;
    if (!air_spl_mem_loop_region(ssa,h,&loop)) continue;
    AirBlockId read_block=air_spl_mem_loop_read_block(ssa,h,&loop);
    unsigned prefix=0,region_hits=0;
    int full_only=0;
    AirValueId next_id;
    for (AirValueId id=ssa->blocks[read_block].first_inst;id && region_hits<3u && changed<4u;id=next_id) {
      const AirSsaVal *v=&ssa->vals[id];
      next_id=v->next;
      if (v->dead) continue;
      if (++prefix>16u) break;
      if (v->op!=AIR_LOAD) { if (!air_spl_mem_prefix_pure(ssa,v)) break; continue; }
      AirMemKey key;
      if (v->vec_bytes || !air_mem_build_key(ssa,v,&key) || key.is_float ||
          !air_int_width(key.type)) break;
      /* The cell identity must be invariant across iterations. A header
       * pointer phi is not an invariant address even if the syntactic load
       * instruction appears unchanged. */
      AirBlockId pre=loop.entry.pred;
      if (key.base_kind==AIR_MEM_BASE_VALUE &&
          (!key.base_id || key.base_id>ssa->nvals || !air_flow_dominates(&ssa->flow,ssa->vals[key.base_id].block,pre))) {
        full_only=1;continue;
      }
      AirSsaVal load=*v;
      AirSplMemPlan plan;
      AirSplMemRemat inner_remat[AIR_SPL_PHI_CAP]={0};
      uint8_t inner_split[AIR_SPL_PHI_CAP]={0};
      unsigned inner_extra=0,inner_nsplit=0;
      /* Every path through the returning series reaches the next header
       * only when its latch is unconditional. A conditional exiting latch
       * cannot receive an earlier load on a nested arm (it may exit).
       * The header prefix before the original read is already pure. */
      int can_insert=!full_only && read_block==h && loop.back.pred!=h &&
          ssa->flow.off[loop.back.pred+1u]-ssa->flow.off[loop.back.pred]==1u;
      AirValueId next=air_spl_mem_loop_value(ssa,fa,&loop,&key,id,&plan,can_insert);
      if (plan.exhausted) break;
      if (!air_spl_mem_inner_plan(ssa,&plan,read_block,load.a,inner_remat,inner_split,&inner_extra,&inner_nsplit)) {
        next=air_spl_mem_loop_value(ssa,fa,&loop,&key,id,&plan,0);
        inner_extra=inner_nsplit=0;
        memset(inner_remat,0,sizeof inner_remat);memset(inner_split,0,sizeof inner_split);
      }
      if (plan.exhausted) break;
      if (!next) {full_only=1;continue;}
      AirValueId init=air_spl_mem_available(ssa,fa,&loop.entry,&key,load.orig_id);
      if (full_only && !init) continue; /* don't move a later load to entry */
      if (next==id) {
        /* An invariant cell with an actual reaching value on entry is
         * already entirely redundant. Leave missing-entry LICM to LICM. */
        if (init) { air_ssa_replace_with(ssa,id,init); changed++;region_hits++; }
        full_only=1;
        continue;
      }
      AirSplMemRemat remat={0};
      unsigned extra=1u+plan.n+inner_extra;
      int split=0,guarded=0;
      AirSplMemGuard guard={0};
      int new_load=!init || inner_extra;
      if (!init) {
        if (!air_spl_mem_remat_plan(ssa,load.a,read_block,pre,&remat,0u)) break;
        extra+=remat.n+1u;
        if (read_block!=h) {
          if (!air_spl_mem_guard_plan(ssa,h,pre,read_block,&guard)) break;
          guarded=1;extra+=guard.n+2u; /* cloned guard, dummy, seed phi */
        } else {
          split=ssa->flow.off[pre+1u]-ssa->flow.off[pre]!=1u;
          if (split && (f->source_hints || ssa->blocks[pre].exit!=AIR_JNZ)) break;
        }
      }
      unsigned blocks=inner_nsplit+(split?1u:0u)+(guarded?3u:0u);
      if (ssa->nb+blocks>256u) break;
      unsigned nphi_args=2u*(plan.n+1u+(guarded?1u:0u));
      if (!air_flow_charge(&ssa->budget,extra+nphi_args+blocks)) break;
      void *p=air_ssa_grow(ssa->vals,&ssa->vcap,ssa->nvals+extra+1u,
                          sizeof *ssa->vals,2u*AIR_MAX_VALUES);
      if (!p) break;
      ssa->vals=p;
      p=air_ssa_grow(ssa->phi_args,&ssa->phi_arg_cap,ssa->nphi_args+nphi_args,
                     sizeof *ssa->phi_args,4u*AIR_MAX_VALUES);
      if (!p) break;
      ssa->phi_args=p;
      if (!air_spl_mem_split_inner(ssa,&plan,inner_split)) return -1;
      if (guarded && !air_spl_mem_guard_blocks(ssa,h,&loop.entry,&guard)) return -1;
      if (split) {
        int ok=air_spl_mem_split(ssa,h,&loop.entry);
        if (ok<0 || (!ok && inner_nsplit)) return -1;
        if (!ok) break;
        pre=loop.entry.pred;
      }
      /* Planned child values use consecutive reserved IDs before any
       * rematerialization. Replacing the header load makes transparent
       * child inputs reference the final loop phi via its canonical root. */
      if (!air_spl_mem_emit_inner(ssa,&plan,key.type,load,inner_remat)) return -1;
      if (guarded) {
        init=air_spl_mem_guard_emit(ssa,&guard,load,&remat);
        if (!init) return -1;
      } else if (!init) init=air_spl_mem_emit_load(ssa,pre,load,&remat);
      if (next<=ssa->nvals && ssa->vals[next].kind==AIR_SSA_KIND_INST)
        air_spl_mem_advance_old_uses(ssa,id,next);
      AirSplMemPhi pphi={.join=h,.pred={loop.entry.pred,loop.back.pred},
        .edge={loop.entry.edge,loop.back.edge},.value={init,next}};
      AirValueId phi=air_spl_mem_emit_phi(ssa,key.type,&pphi);
      /* Advancing old pure uses may have changed the instruction links. */
      next_id=ssa->vals[id].next;
      air_ssa_replace_with(ssa,id,phi);
      changed++;
      region_hits++;
      if (new_load) break; /* a partial loop production may split the CFG */
      full_only=1;
    }
  }
  return changed;
}
