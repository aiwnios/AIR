/* Pruned, function-wide SSA for compiler-owned slots. Definitions and phi
 * inputs are explicit here; the emitters keep consuming block-local AIR.
 * Surviving phis lower through the existing AirVar stores on predecessor
 * paths, so they require neither critical-edge splitting nor global regalloc. */
#pragma once
#include "block_flow.h"
#include "closed_elf_labels.h"
#include <limits.h>

enum { AIR_SSA_LIMIT = 512, AIR_SSA_SLOTS = 24, AIR_SSA_SLOT_BUDGET = AIR_SSA_LIMIT, AIR_SSA_BUDGET = 2048 };
enum { AIR_SSA_UNSEEN, AIR_SSA_UNDEF, AIR_SSA_DEF_BASE };
enum { AIR_SSA_PENDING, AIR_SSA_KNOWN, AIR_SSA_VARYING };

typedef struct {
  uint64_t reachable, pred[AIR_CFG_MAX_BLOCKS], succ[AIR_CFG_MAX_BLOCKS];
} AirSsaEdges;

typedef struct {
  uint16_t in[AIR_CFG_MAX_BLOCKS], out[AIR_CFG_MAX_BLOCKS];
  uint64_t live, phis;
} AirSsaNames;

typedef struct {
  uint64_t imm;
  int aux;
  uint8_t kind, type, root; /* Keep the per-phi table compact. */
} AirSsaFact;
typedef char AirSsaFactEnumsFit[(AIR_OP_COUNT <= UINT8_MAX + 1 &&
                                AIR_TYPE_COUNT <= UINT8_MAX + 1) ? 1 : -1];

typedef struct {
  unsigned slots, phis, folds, dead;
} AirSsaStats;

/* A finite, conservative union of indirect destinations for virtual-slot
 * SSA only. Native C attests that all well-defined goto *p destinations
 * are block-leading, zero-byte ELF marks or LADDRs in this function.
 * Without that attestation, prove each JMPI operand from local LADDR,
 * same-width COPY and SELECT. Never infer closure from a mere list of
 * address-taken blocks, and keep opaque asm/unknown jumps on the old path.
 * The result is a compact target list; ordinary CFG clients remain opaque. */
static int air_ssa_indirect_targets(const AirFunction *f, unsigned **out,
                                    unsigned *nt) {
  *out=NULL; *nt=0;
  int indirect=0;
  for(unsigned k=0;k<f->nb;k++) indirect|=f->block[k].exit==AIR_JMPI;
  if(!indirect) return !f->nasms;
  if(f->has_setjmp||f->x64_gnu_setjmp||f->npins||f->bc_fail_fn||
     !f->nb||f->nb>AIR_MAX_BLOCKS||(f->nv>65536u&&!air_flow_sparse_dispatch(f)&&!air_flow_enabled())||(!f->skip_verify&&!air_valid(f))) return 0;
  int certified=f->nasms!=0;
  if(certified&&(!f->is_aot||!f->asms||f->nasms>f->nb))return 0;
  unsigned *dest=calloc(f->nb,sizeof *dest);
  uint8_t *known=certified?NULL:calloc(f->nv?f->nv:1,1);
  if(!dest||(!certified&&!known))goto fail;
  if(certified&&!air_closed_elf_labels_after_valid(f,dest))goto fail;
  unsigned n=0;
  for(unsigned k=0;k<f->nb;k++) {
    const AirBlock *b=&f->block[k];
    for(unsigned i=b->start;i<b->end;i++) {
      const AirValue *v=&f->v[i];
      if(v->op==AIR_LADDR) {
        if((unsigned)v->aux>=f->nb)goto fail;
        dest[(unsigned)v->aux]=1;
        if(known&&v->type==AIR_U64)known[i]=1;
      } else if(v->op==AIR_RAW_ASM) {
        if(!certified)goto fail; /* already verified by closed label helper */
      } else if(known&&v->type==AIR_U64) {
        if(v->op==AIR_COPY&&v->a>=b->start&&v->a<i&&known[v->a])known[i]=1;
        else if(v->op==AIR_SELECT&&v->b>=b->start&&v->b<i&&
                v->c>=b->start&&v->c<i&&known[v->b]&&known[v->c])known[i]=1;
      }
    }
    if(b->exit==AIR_JMPI&&known&&
       (b->result<b->start||b->result>=b->end||!known[b->result]))goto fail;
  }
  for(unsigned k=0;k<f->nb;k++)if(dest[k])dest[n++]=k;
  if(!n)goto fail;
  free(known);*out=dest;*nt=n;return 1;
fail:
  free(dest);free(known);return 0;
}

static int air_ssa_edges_targets(const AirFunction *f, AirSsaEdges *g,
                                 const unsigned *targets,unsigned nt) {
  memset(g, 0, sizeof *g);
  g->reachable = 1;
  uint64_t work = 1, indirect=0;
  for(unsigned j=0;j<nt;j++)indirect|=air_cfg_bit(targets[j]);
  while (work) {
    unsigned k = air_cfg_take(&work);
    if(f->block[k].exit==AIR_JMPI&&nt)g->succ[k]=indirect;
    else if (!air_cfg_successors(f, k, &g->succ[k])) return 0;
    uint64_t to = g->succ[k];
    while (to) {
      unsigned j = air_cfg_take(&to);
      g->pred[j] |= air_cfg_bit(k);
    }
    work |= g->succ[k] & ~g->reachable;
    g->reachable |= g->succ[k];
  }
  return 1;
}
static int air_ssa_edges(const AirFunction *f, AirSsaEdges *g) {
  return air_ssa_edges_targets(f,g,NULL,0);
}

/* Both dense frame accesses and sparse virtual-slot accesses solve the
 * same finite-height forward/backward dataflow on the same CFG. */
static int air_ssa_solve_names(const AirSsaEdges *g,const AirFunction *f,
                               const unsigned *tail,uint64_t exposed,uint64_t killed,
                               AirSsaNames *s,int live_only) {
  memset(s,0,sizeof *s);
  /* Only place phis where an incoming definition can reach a read. */
  uint64_t work = exposed;
  s->live = exposed;
  while (work) {
    unsigned k = air_cfg_take(&work);
    uint64_t add = g->pred[k] & ~killed & ~s->live;
    s->live |= add;
    work |= add;
  }

  if (live_only) return 1;
  work = g->reachable;
  unsigned phi_base = AIR_SSA_DEF_BASE + f->nv;
  unsigned budget = AIR_SSA_BUDGET;
  while (work && budget) {
    budget--;
    unsigned k = air_cfg_take(&work);
    uint64_t bit = air_cfg_bit(k), incoming = g->pred[k];
    unsigned in = k == 0 ? AIR_SSA_UNDEF : AIR_SSA_UNSEEN;
    if (s->live & bit) {
      while (incoming) {
        unsigned entry = s->out[air_cfg_take(&incoming)];
        if (!entry || entry == in) continue;
        if (!in) in = entry;
        else { in = phi_base + k; break; }
      }
    } else {
      in = AIR_SSA_UNDEF;
    }
    s->in[k] = (uint16_t)in;
    unsigned out = tail[k] ? tail[k] : in;
    if (s->out[k] != out) {
      s->out[k] = (uint16_t)out;
      work |= g->succ[k];
    }
  }
  if (work) return 0;
  uint64_t done = g->reachable;
  while (done) {
    unsigned k = air_cfg_take(&done);
    if (s->in[k] == phi_base + k) s->phis |= air_cfg_bit(k);
  }
  return 1;
}

/* access: 0 unrelated, 1 read, 2 definition. The source of a definition
 * stays an ordinary in-block AIR value. */
static int air_ssa_names(const AirSsaEdges *g, const AirFunction *f,
                         const uint8_t *access, AirSsaNames *s, int live_only) {
  unsigned tail[AIR_CFG_MAX_BLOCKS] = {0};
  uint64_t exposed = 0, killed = 0, done = g->reachable;
  while (done) {
    unsigned k = air_cfg_take(&done);
    const AirBlock *b = &f->block[k];
    for (unsigned i = b->start; i < b->end; i++) {
      if (access[i] == 2) {
        tail[k] = AIR_SSA_DEF_BASE + i;
        killed |= air_cfg_bit(k);
      } else if (access[i] == 1 && !tail[k]) {
        exposed |= air_cfg_bit(k);
      }
    }
  }

  return air_ssa_solve_names(g,f,tail,exposed,killed,s,live_only);
}

/*@ predicate air_ssa_same_value(AirSsaFact a, AirSsaFact b) =
      a.imm == b.imm && a.type == b.type && a.root == b.root && a.aux == b.aux;
*/
/*@ assigns \nothing;
    behavior pending_left:
      assumes a.kind == AIR_SSA_PENDING;
      ensures \result.kind == b.kind && air_ssa_same_value(\result,b);
    behavior pending_right:
      assumes a.kind != AIR_SSA_PENDING && b.kind == AIR_SSA_PENDING;
      ensures \result.kind == a.kind && air_ssa_same_value(\result,a);
    behavior agreed:
      assumes a.kind == AIR_SSA_KNOWN && b.kind == AIR_SSA_KNOWN && air_ssa_same_value(a,b);
      ensures \result.kind == AIR_SSA_KNOWN && air_ssa_same_value(\result,a);
    behavior disagreed:
      assumes a.kind != AIR_SSA_PENDING && b.kind != AIR_SSA_PENDING;
      assumes !(a.kind == AIR_SSA_KNOWN && b.kind == AIR_SSA_KNOWN && air_ssa_same_value(a,b));
      ensures \result.kind == AIR_SSA_VARYING;
    complete behaviors;
    disjoint behaviors;
*/
static AirSsaFact air_ssa_meet(AirSsaFact a, AirSsaFact b) {
  if (a.kind == AIR_SSA_PENDING) return b;
  if (b.kind == AIR_SSA_PENDING) return a;
  if (a.kind == AIR_SSA_KNOWN && b.kind == AIR_SSA_KNOWN &&
      a.imm == b.imm && a.type == b.type &&
      a.root == b.root && a.aux == b.aux) return a;
  return (AirSsaFact){.kind = AIR_SSA_VARYING};
}

static AirSsaFact air_ssa_fact_indexed(const AirFunction *f, unsigned name,
                                       const AirSsaFact *phi, int frame,
                                       const unsigned *writes) {
  if (name < AIR_SSA_DEF_BASE) return (AirSsaFact){.kind = AIR_SSA_VARYING};
  unsigned at = name - AIR_SSA_DEF_BASE;
  if (at >= f->nv) return phi[at - f->nv];
  const AirValue *store = &f->v[at];
  const AirValue *src = &f->v[frame ? store->b : store->a];
  if (src->symbol_kind) return (AirSsaFact){.kind = AIR_SSA_VARYING};
  /* This is the address of the relocation slot, never the mutable value
   * loaded from it. Its symbol id and addend must match at every join.
   * Do not duplicate FRAME_ADDR here: even a directly foldable frame
   * address regressed the SQLite workload on the AIR-built TinyCC. */
  int address = !frame && src->op == AIR_DATA_ADDR;
  /* Arbitrary expressions cannot be rebuilt block-locally, and
   * materializing an argument at the join regressed the SQLite workload
   * badly (+50 KiB .text on x64), so ARG is not a remat root here. */
  /* A slot that is never written has one value for the whole function, so
   * reading it at the join is the same value both arms copied. */
  int stable_slot = 0;
  if (src->op == AIR_VGET && writes) {
    stable_slot = src->imm < f->nvars && !writes[src->imm];
  } else if (src->op == AIR_VGET) {
    stable_slot = 1;
    for (unsigned j = 0; j < f->nv; j++)
      if (f->v[j].op == AIR_VSET && (unsigned)f->v[j].imm == src->imm) {
        stable_slot = 0;
        break;
      }
  }
  if ((src->op != AIR_IMM && !address && !stable_slot) ||
      src->type != store->type)
    return (AirSsaFact){.kind = AIR_SSA_VARYING};
  return (AirSsaFact){.kind = AIR_SSA_KNOWN, .imm = src->imm,
                      .type = src->type, .root = src->op, .aux = address ? src->aux : 0};
}

static inline AirSsaFact air_ssa_fact(const AirFunction *f, unsigned name,
                                      const AirSsaFact *phi, int frame) {
  return air_ssa_fact_indexed(f,name,phi,frame,NULL);
}

static int air_ssa_phi_facts_indexed(const AirFunction *f, const AirSsaEdges *g,
                                     const AirSsaNames *s, AirSsaFact *phi, int frame,
                                     const unsigned *writes) {
  uint64_t work = s->phis;
  unsigned budget = AIR_SSA_BUDGET;
  while (work && budget) {
    budget--;
    unsigned k = air_cfg_take(&work);
    uint64_t incoming = g->pred[k];
    AirSsaFact fact = {.kind = k ? AIR_SSA_PENDING : AIR_SSA_VARYING};
    while (incoming && fact.kind != AIR_SSA_VARYING) {
      unsigned p = air_cfg_take(&incoming);
      fact = air_ssa_meet(fact, air_ssa_fact_indexed(f, s->out[p], phi, frame, writes));
    }
    fact = air_ssa_meet(phi[k], fact);
    if (fact.kind != phi[k].kind) {
      phi[k] = fact;
      /* Sparse phis; a definition may flow through intermediate blocks. */
      work |= s->phis;
    }
  }
  return !work;
}

static inline int air_ssa_phi_facts(const AirFunction *f, const AirSsaEdges *g,
                                    const AirSsaNames *s, AirSsaFact *phi, int frame) {
  return air_ssa_phi_facts_indexed(f, g, s, phi, frame, NULL);
}

/* Sparse virtual-slot SSA over the slot's ascending access list (O(accesses)
 * instead of O(f->nv) per slot), with O(1) indexed write-count lookup. */
static int air_ssa_names_sparse(const AirSsaEdges *g, const AirFunction *f,
                                const uint16_t *order, const uint8_t *kind,
                                unsigned count, const uint8_t *blk_of,
                                AirSsaNames *s, int live_only) {
  unsigned tail[AIR_CFG_MAX_BLOCKS] = {0};
  uint64_t exposed = 0, killed = 0;
  for (unsigned p = 0; p < count; p++) {
    unsigned i = order[p];
    unsigned k = blk_of[i];
    if (kind[p] == 2) {
      tail[k] = AIR_SSA_DEF_BASE + i;
      killed |= air_cfg_bit(k);
    } else if (kind[p] == 1 && !tail[k]) {
      exposed |= air_cfg_bit(k);
    }
  }
  return air_ssa_solve_names(g,f,tail,exposed,killed,s,live_only);
}

static void air_ssa_slot_sparse(AirFunction *f, const AirSsaEdges *g,
                                const uint16_t *order, uint8_t *kind,
                                unsigned count, const uint8_t *blk_of,
                                unsigned slot, unsigned *writes,
                                const AirAllocation *a, AirSsaStats *stats) {
  AirSsaNames s;
  if (!air_ssa_names_sparse(g, f, order, kind, count, blk_of, &s, 0)) return;
  AirSsaFact phi[AIR_CFG_MAX_BLOCKS] = {{0}};
  if (!air_ssa_phi_facts_indexed(f, g, &s, phi, 0, writes)) return;
  unsigned old_folds = stats->folds;
  stats->slots++;
  stats->phis += (unsigned)__builtin_popcountll(s.phis);
  unsigned prev_k = UINT_MAX, name = AIR_SSA_UNDEF;
  for (unsigned p = 0; p < count; p++) {
    unsigned i = order[p];
    unsigned k = blk_of[i];
    if (k != prev_k) { prev_k = k; name = s.in[k]; }
    if (kind[p] == 2) {
      name = AIR_SSA_DEF_BASE + i;
    } else if (kind[p] == 1) {
      AirValue *v = &f->v[i];
      AirSsaFact fact = air_ssa_fact_indexed(f, name, phi, 0, writes);
      if (fact.kind == AIR_SSA_KNOWN && fact.type == v->type &&
          (fact.root != AIR_VGET ||
           (f->vars[fact.imm].type == v->type &&
            f->vars[fact.imm].vec_bytes == v->vec_bytes))) {
        *v = (AirValue){.op = fact.root, .aux = fact.aux, .type = v->type,
                        .vec_bytes = v->vec_bytes, .imm = fact.imm, .line = v->line,
                        .debug_location = v->debug_location};
        kind[p] = 0;
        stats->folds++;
      }
    }
  }
  if (stats->folds != old_folds)
    air_ssa_names_sparse(g, f, order, kind, count, blk_of, &s, 1);
  prev_k = UINT_MAX;
  int needed = 0;
  for (unsigned p = count; p-- > 0;) {
    unsigned i = order[p];
    unsigned k = blk_of[i];
    if (k != prev_k) {
      prev_k = k;
      needed = (g->succ[k] & s.live) != 0;
    }
    if (kind[p] == 1) {
      needed = 1;
    } else if (kind[p] == 2) {
      if (!needed && a->last[i] == i + 1) {
        f->v[i].op = AIR_NOP;
        if (writes[slot]) writes[slot]--;
        stats->dead++;
      }
      needed = 0;
    }
  }
}

static void air_ssa_slot(AirFunction *f, const AirSsaEdges *g, uint8_t *access,
                         int frame, int private_local, const AirAllocation *a,
                         AirSsaStats *stats) {
  AirSsaNames s;
  if (!air_ssa_names(g, f, access, &s, 0)) return;
  AirSsaFact phi[AIR_CFG_MAX_BLOCKS] = {{0}};
  if (!air_ssa_phi_facts(f, g, &s, phi, frame)) return;
  unsigned old_folds = stats->folds;
  stats->slots++;
  stats->phis += (unsigned)__builtin_popcountll(s.phis);
  uint64_t work = g->reachable;
  while (work) {
    unsigned k = air_cfg_take(&work), name = s.in[k];
    const AirBlock *b = &f->block[k];
    for (unsigned i = b->start; i < b->end; i++) {
      if (access[i] == 2) name = AIR_SSA_DEF_BASE + i;
      else if (access[i] == 1) {
        AirValue *v = &f->v[i];
        AirSsaFact fact = air_ssa_fact(f, name, phi, frame);
        if (fact.kind == AIR_SSA_KNOWN && fact.type == v->type &&
            (fact.root != AIR_VGET ||
             (f->vars[fact.imm].type == v->type &&
              f->vars[fact.imm].vec_bytes == v->vec_bytes))) {
          *v = (AirValue){.op = fact.root, .aux = fact.aux, .type = v->type,
                          .vec_bytes = v->vec_bytes, .imm = fact.imm, .line = v->line,
                        .debug_location = v->debug_location};
          access[i] = 0;
          stats->folds++;
        }
      }
    }
  }

  /* Only the private negative portion of the frame dies at return. Never
   * drop a write to an incoming argument home. The caller has proved
   * exact full-width accesses, a nonescaping frame and no calls. */
  if (frame && !private_local) return;
  /* Dead-store elimination needs live-in bits, not a second forward solve.
   * If no read disappeared, the first solve's bits already apply. */
  if (stats->folds != old_folds) air_ssa_names(g, f, access, &s, 1);
  work = g->reachable;
  while (work) {
    unsigned k = air_cfg_take(&work);
    int needed = (g->succ[k] & s.live) != 0;
    const AirBlock *b = &f->block[k];
    for (unsigned i = b->end; i-- > b->start;) {
      if (access[i] == 1) needed = 1;
      else if (access[i] == 2) {
        if (!needed && a->last[i] == i + 1) { f->v[i].op = AIR_NOP; stats->dead++; }
        needed = 0;
      }
    }
  }
}

static void air_ssa_compact_vars_buf(AirFunction *f, unsigned *buf) {
  if (!f || !f->nvars) return;
  unsigned stack_buf[AIR_SSA_LIMIT];
  unsigned *map = buf;
  int owned = 0;
  if (!map) {
    if (f->nvars <= AIR_SSA_LIMIT) {
      map = stack_buf;
    } else {
      map = (unsigned *)malloc(f->nvars * sizeof *map);
      if (!map) return;
      owned = 1;
    }
  }
  memset(map, 0, f->nvars * sizeof *map);
  /* Include unreachable blocks: they are still emitted and must stay valid. */
  for (unsigned i = 0; i < f->nv; i++) {
    const AirValue *v = &f->v[i];
    if (v->op == AIR_VGET || v->op == AIR_VSET) map[v->imm]++;
  }
  unsigned count = 0;
  for (unsigned i = 0; i < f->nvars; i++) {
    unsigned uses = map[i];
    if (!uses) continue;
    map[i] = count;
    f->vars[count++] = (AirVar){.type = f->vars[i].type, .uses = uses,
                                .vec_bytes = f->vars[i].vec_bytes};
  }
  for (unsigned i = 0; i < f->nv; i++) {
    AirValue *v = &f->v[i];
    if (v->op == AIR_VGET || v->op == AIR_VSET) v->imm = map[v->imm];
  }
  f->nvars = count;
  if (owned) free(map);
}

static void air_ssa_compact_vars(AirFunction *f) {
  air_ssa_compact_vars_buf(f, NULL);
}

#include "block_ssa_large.h"

typedef struct {
  unsigned max_slots;  /* 0 -> AIR_SSA_SLOT_BUDGET */
  unsigned wide_work;  /* 0 -> AIR_SSA_WIDE_WORK */
  int allow_wide;      /* 0 -> stay on zero-alloc stack-bitset path only */
  int frame_slots;     /* 1 -> also run private-frame scalar slot SSA */
} AirSsaCaps;

static __attribute__((noinline)) AirSsaStats air_global_ssa_caps(AirFunction *f,
                                                                 AirAllocation *a,
                                                                 const AirSsaCaps *caps) {
  AirSsaStats stats = {0};
  int frame_slots = caps ? caps->frame_slots : 1;
  int allow_wide = caps ? caps->allow_wide : 1;
  unsigned max_slots = (caps && caps->max_slots && caps->max_slots < AIR_SSA_SLOT_BUDGET)
                           ? caps->max_slots : AIR_SSA_SLOT_BUDGET;
  unsigned wide_work = caps ? caps->wide_work : 0;
  if (f->nb < 2 || f->npins || (!frame_slots && !f->nvars)) return stats;
  if (f->nb > AIR_CFG_MAX_BLOCKS || f->nv > AIR_SSA_LIMIT || f->nvars > AIR_SSA_LIMIT)
    return allow_wide ? air_global_ssa_wide_caps(f, a, caps ? caps->max_slots : 0, wide_work)
                      : stats;
  unsigned *targets=NULL,nt=0;
  if(!air_ssa_indirect_targets(f,&targets,&nt))return stats;
  if(nt)frame_slots=0; /* virtual slots only; no new frame alias proof */
  unsigned left = max_slots;
  unsigned char reads[AIR_SSA_LIMIT];
  unsigned writes[AIR_SSA_LIMIT];
  uint16_t heads[AIR_SSA_LIMIT], links[AIR_SSA_LIMIT];
  if (f->nvars) {
    memset(reads, 0, f->nvars * sizeof *reads);
    memset(writes, 0, f->nvars * sizeof *writes);
    memset(heads, 0, f->nvars * sizeof *heads);
  }
  /* Reverse walk builds each slot's intrusive list in ascending instruction
   * order, allowing sparse O(accesses) SSA without scanning 0..f->nv per slot. */
  for (unsigned i = f->nv; i-- > 0;) {
    const AirValue *v = &f->v[i];
    if ((!nt&&v->op == AIR_LADDR) || v->op == AIR_WASM_TRY ||
        v->op == AIR_WASM_LONGJMP || v->op == AIR_WASM_AOT_YIELD) { free(targets); return stats; }
    if (!a->last[i]) continue;
    if (v->op == AIR_VGET) reads[v->imm] = 1;
    else if (v->op == AIR_VSET) writes[v->imm]++;
    else continue;
    links[i] = heads[v->imm];
    heads[v->imm] = (uint16_t)(i + 1);
  }
  AirSsaEdges g;
  int graph=air_ssa_edges_targets(f,&g,targets,nt);
  free(targets);
  if(!graph)return stats;
  uint8_t blk_of[AIR_SSA_LIMIT];
  for (unsigned k = 0; k < f->nb; k++) {
    const AirBlock *b = &f->block[k];
    if (b->end > b->start)
      memset(blk_of + b->start, (uint8_t)k, b->end - b->start);
  }
  uint16_t order[AIR_SSA_LIMIT];
  uint8_t kind[AIR_SSA_LIMIT];
  for (unsigned slot = 0; slot < f->nvars && left; slot++) {
    if (!reads[slot] || !writes[slot]) continue;
    unsigned count = 0;
    for (unsigned entry = heads[slot]; entry; entry = links[entry - 1]) {
      unsigned i = entry - 1;
      if (!(g.reachable & air_cfg_bit(blk_of[i]))) continue;
      AirOp op = f->v[i].op;
      if (op == AIR_VGET) { order[count] = (uint16_t)i; kind[count++] = 1; }
      else if (op == AIR_VSET) { order[count] = (uint16_t)i; kind[count++] = 2; }
    }
    if (count)
      air_ssa_slot_sparse(f, &g, order, kind, count, blk_of, slot, writes, a, &stats);
    left--;
  }
  if (stats.folds || stats.dead) air_ssa_compact_vars(f);
  /* Reject the frame domain if any address escapes or call can
   * observe a frame. The existing fact proves aligned disjoint 8B slots. */
  if (!frame_slots || !left || f->ncalls || f->bc_fail_fn) return stats;
  AirScalarFrameSlot slots[AIR_SSA_SLOT_BUDGET];
  air_fold_frame_addresses(f, a);
  unsigned count = air_collect_scalar_frame_slots(f, a, slots, left, 1);
  for (unsigned slot = 0; slot < count; slot++) {
    uint8_t access[AIR_SSA_LIMIT] = {0};
    int used = 0, defined = 0;
    for (unsigned i = 0; i < f->nv; i++) {
      const AirValue *v = &f->v[i];
      if (!a->last[i] || (v->op != AIR_LOAD && v->op != AIR_STORE)) continue;
      const AirValue *addr = &f->v[v->a];
      if (addr->op != AIR_FRAME_ADDR || (int64_t)addr->imm != slots[slot].offset) continue;
      if (v->op == AIR_LOAD) access[i] = used = 1;
      else { access[i] = 2; defined = 1; }
    }
    int private_local = slots[slot].offset < 0;
    if (defined && (used || private_local))
      air_ssa_slot(f, &g, access, 1, private_local, a, &stats);
  }
  return stats;
}

static inline AirSsaStats air_global_ssa_policy(AirFunction *f,
                                                AirAllocation *a,
                                                int frame_slots) {
  AirSsaCaps caps = {.max_slots = 0, .wide_work = 0,
                     .allow_wide = 1, .frame_slots = frame_slots};
  return air_global_ssa_caps(f, a, &caps);
}

/* Embedded callers with stronger frame-ownership proofs retain this policy. */
static inline AirSsaStats air_global_ssa(AirFunction *f, AirAllocation *a) {
  return air_global_ssa_policy(f, a, 1);
}

/* ---- Vector (V128) memory-home SSA -------------------------------------
 * AIR has no first-class 128-bit value type; a vector value lives in a
 * 16-byte home. This increment gives those homes SSA names: a block-local
 * copy BIN_MEM(dst,src,src,OR) defines dst as src, the fact is merged over
 * predecessors, and reads are forwarded to an already-materialized source
 * address. A read is only rewritten when the source FRAME_ADDR already
 * exists earlier in the same block, so no value is inserted and default
 * output stays byte-identical. Homes must be 16-byte aligned private frame
 * spans touched exclusively by full-width AIR_V128_* memory operations. */
enum { AIR_VSSA_HOMES = 8 };

typedef struct {
  unsigned homes, forwards, copies_dead, phi_copies, split_blocks, reg_phis;
} AirVSsaStats;

static int air_vssa_is_vector(const AirValue *v) {
  return (v->op == AIR_V128_BIN_MEM) |
         ((v->op == AIR_V128_LANE_MEM) & !air_lane_mem_le((unsigned)v->aux));
}

static int air_vssa_home(const AirFunction *f, unsigned id,
                         const int64_t *homes, unsigned nh) {
  const AirValue *v = &f->v[id];
  if (v->op != AIR_FRAME_ADDR) return -1;
  int64_t off = -(int64_t)(UINT64_C(0) - v->imm);
  for (unsigned i = 0; i < nh; ++i)
    if (homes[i] == off) return (int)i;
  return -1;
}

static int air_vssa_copy(const AirFunction *f, const AirValue *v,
                         const int64_t *homes, unsigned nh, unsigned *src) {
  if (v->op == AIR_V128_BIN_MEM) {
    if (v->aux != AIR_VEC_OR) return 0;
  } else if (v->op == AIR_V128_LANE_MEM) {
    if ((v->aux & AIR_LANE_ACCUMULATE) ||
        (air_lane_mem_kind((unsigned)v->aux)) != AIR_LANE_OR) return 0;
  } else return 0;
  int lhs = air_vssa_home(f, v->b, homes, nh);
  int rhs = air_vssa_home(f, v->c, homes, nh);
  if (lhs < 0 || lhs != rhs) return 0;
  *src = (unsigned)lhs;
  return 1;
}

/* Find an existing address for home, or an unused NOP before the use that
 * can be rematerialized into one. Reusing a NOP materializes a cross-block
 * fact without growing the caller-owned value array. */
static unsigned air_vssa_materialized(const AirFunction *f, unsigned block,
                                      unsigned use, int64_t home,
                                      const AirAllocation *a) {
  const AirBlock *b = &f->block[block];
  unsigned nop = UINT_MAX;
  for (unsigned i = b->start; i < use; ++i) {
    const AirValue *v = &f->v[i];
    if (v->op == AIR_FRAME_ADDR &&
        -(int64_t)(UINT64_C(0) - v->imm) == home) return i;
    if (nop == UINT_MAX && v->op == AIR_NOP && (!a || !a->last[i])) nop = i;
  }
  return nop;
}

/* State is one byte per home: 0 unknown, otherwise source home + 1. */
static void air_vssa_transfer(AirFunction *f, unsigned block, uint8_t *state,
                             const int64_t *homes, unsigned nh, int rewrite,
                             const AirAllocation *a, AirVSsaStats *stats) {
  const AirBlock *b = &f->block[block];
  for (unsigned i = b->start; i < b->end; ++i) {
    AirValue *v = &f->v[i];
    if (!air_vssa_is_vector(v)) continue;
    unsigned *reads[2] = {&v->b, &v->c};
    for (unsigned j = 0; j < 2; ++j) {
      int r = air_vssa_home(f, *reads[j], homes, nh);
      if (r < 0 || !state[r] || state[r] == (unsigned)r + 1) continue;
      unsigned src = air_vssa_materialized(f, block, i, homes[state[r] - 1], a);
      if (rewrite && src != UINT_MAX) {
        if (f->v[src].op == AIR_NOP)
          f->v[src] = (AirValue){.op = AIR_FRAME_ADDR, .type = AIR_U64,
                                 .imm = (uint64_t)homes[state[r] - 1]};
        *reads[j] = src;
        stats->forwards++;
      }
    }
    int d = air_vssa_home(f, v->a, homes, nh);
    if (d >= 0) {
      unsigned src;
      if (air_vssa_copy(f, v, homes, nh, &src)) state[d] = (uint8_t)(src + 1);
      else state[d] = 0;
    }
  }
}

static inline AirVSsaStats air_vector_ssa_policy(AirFunction *f, AirAllocation *a) {
  AirVSsaStats stats = {0};
  if (!f || !a || f->nb < 2 || f->nb > AIR_CFG_MAX_BLOCKS ||
      f->nv > AIR_SSA_LIMIT || f->npins || f->nasms)
    return stats;
  int64_t homes[AIR_VSSA_HOMES];
  unsigned nh = 0;
  for (unsigned i = 0; i < f->nv; ++i) {
    AirValue *v = &f->v[i];
    if ((v->op == AIR_V256_LANE_MEM) & !air_lane_mem_le((unsigned)v->aux))
      return stats; /* 16-byte home model; explicit LE compare stays opaque */
    if (v->op == AIR_V128_LANE_MEM &&
        ((air_lane_mem_kind((unsigned)v->aux))==AIR_LANE_PAIR_ADD64 || (air_lane_mem_kind((unsigned)v->aux))==AIR_LANE_PAIR_MUL32))
      return stats; /* implicit destination + both sources, not ordinary binary RMW */
    if (!air_vssa_is_vector(v)) continue;
    unsigned operands[3] = {v->a, v->b, v->c};
    for (unsigned j = 0; j < 3; ++j) {
      const AirValue *o = &f->v[operands[j]];
      if (o->op != AIR_FRAME_ADDR) continue;
      int64_t off = -(int64_t)(UINT64_C(0) - o->imm);
      if (!off || (off & 15) || off > -16 || off < -(int64_t)f->frame_size) continue;
      unsigned k;
      for (k = 0; k < nh && homes[k] != off; ++k) {}
      if (k == nh && nh < AIR_VSSA_HOMES) homes[nh++] = off;
    }
  }
  if (!nh) return stats;
  /* Every use of a home address must be a full-width vector memory operand. */
  for (unsigned i = 0; i < f->nv; ++i) {
    AirValue *v = &f->v[i];
    int arity = air_mode_arity(v->op, v->aux);
    unsigned operands[3] = {v->a, v->b, v->c};
    for (int j = 0; j < arity; ++j) {
      int h = air_vssa_home(f, operands[j], homes, nh);
      if (h < 0) continue;
      if (!air_vssa_is_vector(v)) return stats;
    }
  }
  for (unsigned k = 0; k < f->nb; ++k)
    if (air_exit_has_value(f->block[k].exit) &&
        air_vssa_home(f, f->block[k].result, homes, nh) >= 0) return stats;
  AirSsaEdges g;
  if (!air_ssa_edges(f, &g)) return stats;
  uint8_t in[AIR_CFG_MAX_BLOCKS][AIR_VSSA_HOMES] = {{0}};
  uint8_t out[AIR_CFG_MAX_BLOCKS][AIR_VSSA_HOMES] = {{0}};
  unsigned budget = (nh + 2) * f->nb + 8;
  int changed = 1;
  while (changed && budget--) {
    changed = 0;
    for (unsigned k = 0; k < f->nb; ++k) {
      if (!(g.reachable & air_cfg_bit(k))) continue;
      uint8_t next[AIR_VSSA_HOMES] = {0};
      int first = 1;
      for (uint64_t pred = k ? g.pred[k] : 0; pred;) {
        unsigned q = air_cfg_take(&pred);
        if (first) { memcpy(next, out[q], nh); first = 0; }
        else for (unsigned h = 0; h < nh; ++h)
          if (next[h] != out[q][h]) next[h] = 0;
      }
      uint8_t state[AIR_VSSA_HOMES];
      memcpy(state, next, nh);
      air_vssa_transfer(f, k, state, homes, nh, 0, a, &stats);
      if (memcmp(next, in[k], nh)) {
        memcpy(in[k], next, nh);
        changed = 1;
      }
      if (memcmp(state, out[k], nh)) {
        memcpy(out[k], state, nh);
        changed = 1;
      }
    }
  }
  if (changed) return (AirVSsaStats){0}; /* did not converge; no rewrite */
  stats.homes = nh;
  for (unsigned k = 0; k < f->nb; ++k) {
    uint8_t state[AIR_VSSA_HOMES];
    memcpy(state, in[k], nh);
    air_vssa_transfer(f, k, state, homes, nh, 1, a, &stats);
  }
  /* Phi materialization: a merge whose incoming vector sources differ cannot
   * be forwarded. Pick a fresh memory home C, rewrite one read at the merge
   * to C, and copy each incoming source into C on a split predecessor edge.
   * Blocks are appended, so existing indices stay valid; this needs spare
   * bcap/vcap and is skipped otherwise. */
  unsigned pending_merge = UINT_MAX, pending_home = UINT_MAX;
  int skip_live = 0;
  uint64_t pending_preds = 0;
  int64_t pending_phi_off = 0;
  {
    unsigned merge = UINT_MAX, phi_home = UINT_MAX;
    for (unsigned k = 0; k < f->nb && merge == UINT_MAX; ++k) {
      if (!(g.reachable & air_cfg_bit(k)) || !g.pred[k] ||
          !(g.pred[k] & (g.pred[k] - 1))) continue;
      for (unsigned h = 0; h < nh; ++h) {
        if (in[k][h] != 0) continue; /* already uniform */
        int all = 1;
        for (uint64_t q = g.pred[k]; q;) {
          unsigned p = air_cfg_take(&q);
          if (!out[p][h]) { all = 0; break; }
        }
        if (all) { merge = k; phi_home = h; break; }
      }
    }
    if (merge != UINT_MAX && f->bcap >= f->nb + (unsigned)__builtin_popcountll(g.pred[merge]) &&
        f->vcap >= f->nv + 4u * (unsigned)__builtin_popcountll(g.pred[merge])) {
      int valid = 1;
      for (uint64_t q = g.pred[merge]; q;) {
        unsigned p = air_cfg_take(&q);
        const AirBlock *pb = &f->block[p];
        if (!((pb->exit == AIR_JMP && pb->target == merge) ||
              (pb->exit == AIR_JNZ &&
               (pb->target == merge ||
                ((pb->flags & AIR_BLOCK_EXPLICIT_FALSE) && pb->target_false == merge)))))
          valid = 0;
      }
      /* One read of the home at the merge, before any write to it. */
      unsigned read = UINT_MAX;
      for (unsigned i = f->block[merge].start; i < f->block[merge].end && valid; ++i) {
        const AirValue *v = &f->v[i];
        if (!air_vssa_is_vector(v)) continue;
        int r;
        if ((r = air_vssa_home(f, v->b, homes, nh)) == (int)phi_home ||
            (r = air_vssa_home(f, v->c, homes, nh)) == (int)phi_home ||
            ((v->aux & AIR_LANE_ACCUMULATE) &&
             (r = air_vssa_home(f, v->a, homes, nh)) == (int)phi_home)) { read = i; break; }
        if (air_vssa_home(f, v->a, homes, nh) == (int)phi_home) { valid = 0; break; }
      }
      unsigned nop = UINT_MAX;
      if (valid && read != UINT_MAX)
        for (unsigned i = f->block[merge].start; i < read; ++i)
          if (f->v[i].op == AIR_NOP && !a->last[i]) { nop = i; break; }
      int did_reg = 0;
      if (valid && nop != UINT_MAX && f->varcap > f->nvars &&
          f->v[read].op == AIR_V128_BIN_MEM && (unsigned)f->v[read].aux <= AIR_VEC_XOR) {
        /* Keep the phi in an XMM-homed AirVar across the edge; the allocator
         * spills it to its slot when no XMM is free or it crosses a call. */
        unsigned slot = f->nvars;
        f->vars[slot] = (AirVar){.type = AIR_SVEC, .vec_bytes = 16, .uses = 1u};
        f->nvars++;
        f->v[nop] = (AirValue){.op = AIR_VGET, .type = AIR_F64, .imm = slot};
        AirValue *rv = &f->v[read];
        rv->op = AIR_V128_BIN_RR;
        if (air_vssa_home(f, rv->b, homes, nh) == (int)phi_home) rv->b = nop;
        if (air_vssa_home(f, rv->c, homes, nh) == (int)phi_home) rv->c = nop;
        for (uint64_t q = g.pred[merge]; q;) {
          unsigned pr = air_cfg_take(&q);
          int64_t src = homes[out[pr][phi_home] - 1];
          unsigned start = f->nv;
          unsigned psrc = f->nv;
          f->v[f->nv++] = (AirValue){.op = AIR_FRAME_ADDR, .type = AIR_U64,
                                     .imm = (uint64_t)src};
          unsigned pval = f->nv;
          f->v[f->nv++] = (AirValue){.op = AIR_V128_LOAD, .type = AIR_SVEC, .vec_bytes = 16,
                                     .a = psrc};
          f->v[f->nv++] = (AirValue){.op = AIR_VSET, .type = AIR_SVEC, .vec_bytes = 16,
                                     .a = pval, .imm = slot};
          f->vars[slot].uses++;
          unsigned blk = f->nb++;
          f->block[blk] = (AirBlock){.start=start, .end=f->nv, .result=0, .target=merge, .exit=AIR_JMP, .line=0};
          if ((f->block[pr].exit == AIR_JMP || f->block[pr].exit == AIR_JNZ) &&
              f->block[pr].target == merge)
            f->block[pr].target = blk;
          if (f->block[pr].exit == AIR_JNZ &&
              (f->block[pr].flags & AIR_BLOCK_EXPLICIT_FALSE) &&
              f->block[pr].target_false == merge)
            f->block[pr].target_false = blk;
          stats.split_blocks++;
        }
        stats.reg_phis++;
        skip_live = 1;
        did_reg = 1;
      }
      if (!did_reg && valid && nop != UINT_MAX) {
        int64_t phi = -((int64_t)(f->frame_size + 15) & ~(int64_t)15) - 16;
        f->frame_size = (int)-phi;
        f->v[nop] = (AirValue){.op = AIR_FRAME_ADDR, .type = AIR_U64,
                               .imm = (uint64_t)phi};
        AirValue *rv = &f->v[read];
        if (air_vssa_home(f, rv->b, homes, nh) == (int)phi_home) rv->b = nop;
        if (air_vssa_home(f, rv->c, homes, nh) == (int)phi_home) rv->c = nop;
        if ((rv->aux & AIR_LANE_ACCUMULATE) &&
            air_vssa_home(f, rv->a, homes, nh) == (int)phi_home) rv->a = nop;
        pending_merge = merge;
        pending_home = phi_home;
        pending_preds = g.pred[merge];
        pending_phi_off = phi;
        skip_live = 1;
        stats.phi_copies++;
      }
    }
  }

  /* Backward liveness over vector homes: a copy is removed only when its
   * destination is dead on that path, even if another path reads it. Skip it
   * after phi materialization: the appended copies are not in AirAllocation
   * and the surviving source definitions must not be removed. */
  if (!skip_live) {
  uint8_t live_in[AIR_CFG_MAX_BLOCKS] = {0};
  int changed2 = 1;
  unsigned budget2 = (nh + 2) * f->nb + 8;
  while (changed2 && budget2--) {
    changed2 = 0;
    for (unsigned k = f->nb; k-- > 0;) {
      if (!(g.reachable & air_cfg_bit(k))) continue;
      uint8_t live = 0;
      uint64_t succ = g.succ[k];
      while (succ) live |= live_in[air_cfg_take(&succ)];
      const AirBlock *b = &f->block[k];
      for (unsigned i = b->end; i-- > b->start;) {
        AirValue *v = &f->v[i];
        if (!air_vssa_is_vector(v)) continue;
        int d = air_vssa_home(f, v->a, homes, nh);
        unsigned src;
        int copy = air_vssa_copy(f, v, homes, nh, &src);
        int removed = copy && !(live & (1u << d)) && a->last[i] == i + 1;
        if (removed) { v->op = AIR_NOP; stats.copies_dead++; }
        if (d >= 0) live &= (uint8_t)~(1u << d);
        if (removed) continue;
        int r;
        if ((r = air_vssa_home(f, v->b, homes, nh)) >= 0) live |= (uint8_t)(1u << r);
        if ((r = air_vssa_home(f, v->c, homes, nh)) >= 0) live |= (uint8_t)(1u << r);
        if ((v->aux & AIR_LANE_ACCUMULATE) &&
            (r = air_vssa_home(f, v->a, homes, nh)) >= 0) live |= (uint8_t)(1u << r);
      }
      if (live != live_in[k]) { live_in[k] = live; changed2 = 1; }
    }
  }
  }
  /* Append one split block per predecessor carrying the parallel copy into
   * the phi home. Existing block indices are untouched. */
  if (pending_merge != UINT_MAX) {
    uint64_t preds = pending_preds;
    while (preds) {
      unsigned p = air_cfg_take(&preds);
      int64_t src = homes[out[p][pending_home] - 1];
      unsigned start = f->nv;
      unsigned pdst = f->nv;
      f->v[f->nv++] = (AirValue){.op = AIR_FRAME_ADDR, .type = AIR_U64,
                                 .imm = (uint64_t)pending_phi_off};
      unsigned psrc = f->nv;
      f->v[f->nv++] = (AirValue){.op = AIR_FRAME_ADDR, .type = AIR_U64,
                                 .imm = (uint64_t)src};
      f->v[f->nv++] = (AirValue){.op = AIR_V128_BIN_MEM, .type = AIR_U64,
                                 .a = pdst, .b = psrc, .c = psrc, .aux = AIR_VEC_OR};
      unsigned q = f->nb++;
      f->block[q] = (AirBlock){.start=start, .end=f->nv, .result=0, .target=pending_merge, .exit=AIR_JMP, .line=0};
      /* Every predecessor edge was validated as an explicit jump target. */
      if ((f->block[p].exit == AIR_JMP || f->block[p].exit == AIR_JNZ) &&
          f->block[p].target == pending_merge)
        f->block[p].target = q;
      if (f->block[p].exit == AIR_JNZ &&
          (f->block[p].flags & AIR_BLOCK_EXPLICIT_FALSE) &&
          f->block[p].target_false == pending_merge)
        f->block[p].target_false = q;
      stats.split_blocks++;
    }
  }
  return stats;
}
