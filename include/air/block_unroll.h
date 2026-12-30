/* Bounded complete unrolling of one known-trip-count natural loop.
 *
 * Opt-in transform for the cheap Tier-1 policy: prove a canonical counted
 * loop, duplicate its members trip-1 times after the original body, and
 * redirect the original latch to the first copy. The original blocks stay in
 * place, so every outside block index, fall-through edge and side table entry
 * that does not describe the loop remains valid.
 *
 * The pass declines anything it cannot prove: non-reducible or multi-entry
 * loops, multiple latches/exits, unknown trip counts, 64-bit overflow,
 * non-constant induction updates, raw asm, switches, indirect jumps and
 * exceptional control flow. It never mutates the input function. */
#pragma once
#include "block_cfg.h"
#include <limits.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
  unsigned max_trip;           /* 0 disables the pass. */
  unsigned max_growth_values;  /* Added AIR values (0 allows no growth). */
  unsigned max_growth_blocks;  /* Added AIR blocks (0 allows no growth). */
} AirUnrollCaps;

typedef struct {
  unsigned loops;         /* 0 or 1: one loop per successful call. */
  unsigned values_added;
  unsigned blocks_added;
} AirUnrollStats;

/* Lean Tier-1 unroll caps: only tiny constant-trip loops (<=6 iters) so
 * Tier-1 warmup stays fast and compact while hot loops wait for Tier 2/3. */
static inline AirUnrollCaps air_unroll_caps_t1(void) {
  return (AirUnrollCaps){.max_trip = 6,
                         .max_growth_values = 192,
                         .max_growth_blocks = 24};
}

static inline AirUnrollCaps air_unroll_caps_default(void) {
  return (AirUnrollCaps){.max_trip = 8,
                         .max_growth_values = 512,
                         .max_growth_blocks = 64};
}

/* Aggressive bucket used by Tier 3 / AOT heavy mode on hot or small loops.
 * Larger trip/growth caps are gated on hotness/size in tier.c so cold loops
 * never incur the ~33% compile-time bloat observed when applied blindly. */
static inline AirUnrollCaps air_unroll_caps_aggressive(void) {
  return (AirUnrollCaps){.max_trip = 16,
                         .max_growth_values = 1024,
                         .max_growth_blocks = 96};
}

typedef struct {
  unsigned header, preheader, exit, latch, body;
  unsigned nmembers;
  unsigned members[AIR_CFG_MAX_BLOCKS];
  unsigned rank[AIR_CFG_MAX_BLOCKS]; /* Member position, UINT_MAX otherwise. */
  unsigned member_pos[AIR_CFG_MAX_BLOCKS]; /* Layout position within a copy. */
  unsigned guard_pass[AIR_CFG_MAX_BLOCKS]; /* retained invariant guard success target or UINT_MAX */
  uint8_t trampoline[AIR_CFG_MAX_BLOCKS]; /* Rank needs a fall-through JMP. */
  unsigned iter_blocks;
  unsigned clone_base;
  unsigned slot;
  AirCc cc;
  uint64_t bound;
  uint64_t start;
  int64_t step;
  unsigned trip;
  int continue_true; /* Guard polarity: true keeps iterating. */
  int guarded;
  int memory;        /* The slot holds the IV address; values load/store it. */
  unsigned width;    /* Load/store width for the memory form. */
} AirUnrollPlan;

static inline unsigned air_unroll_swap_cc(AirCc cc) {
  switch (cc) {
  case AIR_CC_SLT: return AIR_CC_SGT;
  case AIR_CC_SLE: return AIR_CC_SGE;
  case AIR_CC_SGT: return AIR_CC_SLT;
  case AIR_CC_SGE: return AIR_CC_SLE;
  case AIR_CC_ULT: return AIR_CC_UGT;
  case AIR_CC_ULE: return AIR_CC_UGE;
  case AIR_CC_UGT: return AIR_CC_ULT;
  case AIR_CC_UGE: return AIR_CC_ULE;
  default: return cc; /* EQ / NE are symmetric. */
  }
}

/* Header values run again on every guard evaluation, including the final
 * one that the unrolled loop skips. Only side-effect-free values are safe. */
static int air_unroll_header_pure(AirOp op) {
  switch (op) {
  case AIR_VGET: case AIR_IMM: case AIR_ARG: case AIR_COPY:
  case AIR_ADD: case AIR_SUB: case AIR_MUL:
  case AIR_AND: case AIR_OR: case AIR_XOR:
  case AIR_SHL: case AIR_SHR: case AIR_SAR:
  case AIR_ICMP: case AIR_ZERO: case AIR_NEG: case AIR_BNOT:
  case AIR_SEXT: case AIR_ZEXT: case AIR_SELECT:
    return 1;
  default:
    return 0;
  }
}

/* Follow COPY/SEXT/ZEXT inside one block. Returns 1 at a value that is not
 * a pure conversion, 0 when the chain leaves the block. */
static int air_unroll_strip(const AirFunction *f, unsigned block,
                            unsigned *value) {
  const AirBlock *b = &f->block[block];
  for (;;) {
    unsigned v = *value;
    if (v < b->start || v >= b->end) return 0;
    AirOp op = f->v[v].op;
    if (op == AIR_COPY || op == AIR_SEXT || op == AIR_ZEXT) {
      *value = f->v[v].a;
      continue;
    }
    return 1;
  }
}

static int air_unroll_const_chain(const AirFunction *f, unsigned block,
                                  unsigned value, uint64_t *out, int guarded) {
  if(guarded) {
    const AirBlock *b=&f->block[block];
    if(value<b->start || value>=b->end || f->v[value].op!=AIR_IMM || air_int_width(f->v[value].type)!=64)return 0;
    *out=f->v[value].imm;return 1;
  }
  if (!air_unroll_strip(f, block, &value)) return 0;
  if (f->v[value].op != AIR_IMM) return 0;
  *out = f->v[value].imm;
  return 1;
}

/* Classify a guard operand as either a direct induction slot read or a load
 * through the slot's address. */
static int air_unroll_iv_ref(const AirFunction *f, unsigned block,
                             unsigned value, unsigned *slot, int *memory,
                             unsigned *load_out, unsigned *width) {
  *load_out = UINT_MAX;
  *width = 0;
  if (!air_unroll_strip(f, block, &value)) return 0;
  const AirValue *v = &f->v[value];
  if (v->op == AIR_VGET) {
    *slot = v->imm;
    *memory = 0;
    return 1;
  }
  if (v->op != AIR_LOAD) return 0;
  unsigned addr = v->a;
  if (!air_unroll_strip(f, block, &addr)) return 0;
  if (f->v[addr].op != AIR_VGET) return 0;
  unsigned w = v->aux & 15;
  /* Only a plain integer access may be expanded: reject float, volatile and
   * unknown/segment modes. The slot must hold a private frame address (see
   * air_unroll_initial), so the read cannot name arbitrary aliased memory. */
  if (!w || w > 8 || (v->aux & 32) || air_mem_is_volatile(v) ||
      air_mem_has_unknown_mode(v))
    return 0;
  *slot = f->v[addr].imm;
  *memory = 1;
  *load_out = value;
  *width = w;
  return 1;
}

static int air_unroll_is_iv_load(const AirFunction *f, unsigned block,
                                unsigned value, unsigned slot) {
  if (!air_unroll_strip(f, block, &value)) return 0;
  if (f->v[value].op != AIR_LOAD) return 0;
  unsigned addr = f->v[value].a;
  if (!air_unroll_strip(f, block, &addr)) return 0;
  return f->v[addr].op == AIR_VGET && f->v[addr].imm == slot;
}

static int air_unroll_initial(const AirFunction *f, AirUnrollPlan *p) {
  const AirBlock *b = &f->block[p->preheader];
  int found = 0;
  uint64_t value = 0;
  unsigned slot_init = UINT_MAX;
  if (p->memory) {
    for (unsigned i = b->start; i < b->end; i++)
      if (f->v[i].op == AIR_VSET && f->v[i].imm == p->slot)
        slot_init = f->v[i].a;
    /* The induction home must be a private frame slot. A slot fed by an
     * arbitrary pointer could alias stores in the body, so the expanded
     * induction load would no longer be a pure SSA re-read. */
    unsigned si = slot_init;
    if (slot_init == UINT_MAX || !air_unroll_strip(f, p->preheader, &si) ||
        f->v[si].op != AIR_FRAME_ADDR)
      return 0;
  }
  for (unsigned i = b->start; i < b->end; i++) {
    const AirValue *v = &f->v[i];
    if (!p->memory) {
      if (v->op != AIR_VSET || v->imm != p->slot) continue;
      if(p->guarded && air_int_width(v->type)!=64)return 0;
      if (!air_unroll_const_chain(f, p->preheader, v->a, &value,p->guarded)) return 0;
    } else {
      if (v->op != AIR_STORE) continue;
      unsigned addr = v->a;
      unsigned raw = addr;
      int matches = 0;
      if (slot_init != UINT_MAX && raw == slot_init) matches = 1;
      if (!matches && air_unroll_strip(f, p->preheader, &addr) &&
          f->v[addr].op == AIR_VGET && f->v[addr].imm == p->slot)
        matches = 1;
      if (!matches) continue;
      if ((v->aux & 15) != p->width) return 0;
      if (!air_unroll_const_chain(f, p->preheader, v->b, &value,p->guarded)) return 0;
    }
    found = 1;
  }
  if (!found) return 0;
  p->start = value;
  return 1;
}

static int air_unroll_step(const AirFunction *f, AirUnrollPlan *p) {
  const AirBlock *latch = &f->block[p->latch];
  unsigned found = 0;
  int64_t step = 0;
  for (unsigned i = latch->start; i < latch->end; i++) {
    const AirValue *v = &f->v[i];
    if (!p->memory) {
      if (v->op != AIR_VSET || v->imm != p->slot) continue;
      if (found) return 0;
      unsigned at = v->a;
      while (at >= latch->start && at < latch->end && f->v[at].op == AIR_COPY) {
        if(p->guarded && air_int_width(f->v[at].type)!=64)return 0;
        at = f->v[at].a;
      }
      if (at < latch->start || at >= latch->end) return 0;
      const AirValue *u = &f->v[at];
      if (u->op != AIR_ADD && u->op != AIR_SUB) return 0;
      if(p->guarded && (air_int_width(u->type)!=64 || air_int_width(v->type)!=64 ||
           air_int_width(f->v[u->a].type)!=64 || air_int_width(f->v[u->b].type)!=64))return 0;
      uint64_t k;
      if (air_unroll_const_chain(f, p->latch, u->b, &k,p->guarded) &&
          f->v[u->a].op == AIR_VGET && f->v[u->a].imm == p->slot) {
        step = (int64_t)k;
      } else if (u->op == AIR_ADD &&
                 air_unroll_const_chain(f, p->latch, u->a, &k,p->guarded) &&
                 f->v[u->b].op == AIR_VGET && f->v[u->b].imm == p->slot) {
        step = (int64_t)k;
      } else {
        return 0;
      }
      if (u->op == AIR_SUB) {
        if (step == INT64_MIN) return 0;
        step = -step;
      }
      if (!step) return 0;
      found = 1;
      continue;
    }
    if (v->op != AIR_STORE) continue;
    unsigned addr = v->a;
    if (!air_unroll_strip(f, p->latch, &addr)) continue;
    if (f->v[addr].op != AIR_VGET || f->v[addr].imm != p->slot) continue;
    if ((v->aux & 15) != p->width) return 0;
    if (found) return 0;
    unsigned at = v->b;
    if (!air_unroll_strip(f, p->latch, &at)) return 0;
    const AirValue *u = &f->v[at];
    if (u->op != AIR_ADD && u->op != AIR_SUB) return 0;
    uint64_t k;
    if (!air_unroll_is_iv_load(f, p->latch, u->a, p->slot) ||
        !air_unroll_const_chain(f, p->latch, u->b, &k,p->guarded))
      return 0;
    step = (int64_t)k;
    if (u->op == AIR_SUB) {
      if (step == INT64_MIN) return 0;
      step = -step;
    }
    if (!step) return 0;
    found = 1;
  }
  if (!found) return 0;
  p->step = step;
  return 1;
}

/* Return 1 with the exact trip count, 0 when the count is not known within
 * the cap, and -1 when the comparison is not representable in 64 bits. */
static int air_unroll_eval(AirCc cc, __int128 x, uint64_t bound) {
  if (cc < AIR_CC_ULT) {
    if (x < INT64_MIN || x > INT64_MAX) return -1;
    int64_t a = (int64_t)x, b = (int64_t)bound;
    switch (cc) {
    case AIR_CC_EQ: return a == b;
    case AIR_CC_NE: return a != b;
    case AIR_CC_SLT: return a < b;
    case AIR_CC_SLE: return a <= b;
    case AIR_CC_SGT: return a > b;
    case AIR_CC_SGE: return a >= b;
    default: return -1;
    }
  }
  if (x < 0 || x > UINT64_MAX) return -1;
  uint64_t a = (uint64_t)x;
  switch (cc) {
  case AIR_CC_EQ: return a == bound;
  case AIR_CC_NE: return a != bound;
  case AIR_CC_ULT: return a < bound;
  case AIR_CC_ULE: return a <= bound;
  case AIR_CC_UGT: return a > bound;
  case AIR_CC_UGE: return a >= bound;
  default: return -1;
  }
}

static int air_unroll_trip_count(AirUnrollPlan *p, unsigned max_trip) {
  for (unsigned k = 0; k <= max_trip; k++) {
    __int128 x = (__int128)p->start + (__int128)k * (__int128)p->step;
    int cond = air_unroll_eval(p->cc, x, p->bound);
    if (cond < 0) return 0;
    int keep = p->continue_true ? cond : !cond;
    if (k == 0) {
      if (!keep) return 0; /* Zero-trip loop: nothing to copy. */
    } else if (!keep) {
      if (k < 2) return 0;
      p->trip = k;
      return 1;
    }
  }
  return 0; /* Still true at the cap: trip count unknown beyond it. */
}

static int air_unroll_header(const AirFunction *f, AirUnrollPlan *p, int guarded) {
  p->guarded=guarded;
  const AirBlock *b = &f->block[p->header];
  if (b->exit != AIR_JNZ) return 0;
  if (b->result < b->start || b->result >= b->end) return 0;
  unsigned cond = b->result;
  /* Drop the C booleanization ICMP NE(x, 0). EQ would invert the predicate,
   * which this first version does not model. */
  for (unsigned depth = 0; depth < 2; depth++) {
    const AirValue *cv = &f->v[cond];
    if (cv->op != AIR_ICMP || cv->aux != AIR_CC_NE) break;
    unsigned other = UINT_MAX;
    if (f->v[cv->b].op == AIR_IMM && f->v[cv->b].imm == 0) other = cv->a;
    else if (f->v[cv->a].op == AIR_IMM && f->v[cv->a].imm == 0) other = cv->b;
    if (other == UINT_MAX) break;
    cond = other;
  }
  const AirValue *cmp = &f->v[cond];
  if (cmp->op != AIR_ICMP) return 0;
  unsigned va = cmp->a, vb = cmp->b;
  AirCc cc = (AirCc)cmp->aux;
  unsigned slot, load = UINT_MAX, width = 0;
  int memory;
  if(guarded && !((f->v[va].op==AIR_VGET && air_int_width(f->v[va].type)==64 && f->v[vb].op==AIR_IMM) ||
                   (f->v[vb].op==AIR_VGET && air_int_width(f->v[vb].type)==64 && f->v[va].op==AIR_IMM))) return 0;
  if (air_unroll_iv_ref(f, p->header, va, &slot, &memory, &load, &width)) {
    if (!air_unroll_const_chain(f, p->header, vb, &p->bound,p->guarded)) return 0;
  } else if (air_unroll_iv_ref(f, p->header, vb, &slot, &memory, &load,
                              &width)) {
    if (!air_unroll_const_chain(f, p->header, va, &p->bound,p->guarded)) return 0;
    cc = air_unroll_swap_cc(cc);
  } else {
    return 0;
  }
  if ((unsigned)cc > AIR_CC_UGE || slot >= f->nvars) return 0;
  AirType t = f->vars[slot].type;
  if (air_is_float_type(t)) return 0;
  if (!memory && air_int_width(t) != 64) return 0;
  if (memory && !width) return 0;
  for (unsigned i = b->start; i < b->end; i++) {
    if (f->v[i].op == AIR_LOAD && i == load) continue;
    if (!air_unroll_header_pure(f->v[i].op) && !(guarded && f->v[i].op==AIR_NOP)) return 0;
  }
  p->slot = slot;
  p->cc = cc;
  p->memory = memory;
  p->width = width;
  return 1;
}

/* Later iterations may skip a guard only after a previous completed
 * iteration necessarily passed it. The predicate reads immutable ARGs or
 * addressless slots with no loop writes; memory is never a proof operand. */
static int air_unroll_invariant_test(const AirFunction *f, const AirBlock *b,
                                     unsigned id, uint64_t writes, unsigned *budget) {
  if (!*budget || id<b->start || id>=b->end) return 0;
  --*budget;
  const AirValue *v=&f->v[id];
  if (!air_int_width(v->type) && v->type!=AIR_BOOL) return 0;
  if (v->op==AIR_VGET) return v->imm<64 && !(writes & (UINT64_C(1)<<v->imm));
  if (v->op==AIR_ARG || v->op==AIR_IMM) return 1;
  if (!air_unroll_header_pure(v->op)) return 0;
  int n=air_arity(v->op);
  if(n<0||n>3)return 0;
  return (n<1||air_unroll_invariant_test(f,b,v->a,writes,budget)) &&
         (n<2||air_unroll_invariant_test(f,b,v->b,writes,budget)) &&
         (n<3||air_unroll_invariant_test(f,b,v->c,writes,budget));
}

/* A transparent cold trap edge can be a short chain of empty jumps
 * left by CFG layout. Keep the actual edge and all of its destinations. */
static unsigned air_unroll_trap_edge(const AirFunction *f,unsigned k) {
  for(unsigned hops=0;hops<8 && k<f->nb;hops++){
    const AirBlock *b=&f->block[k];
    if(b->start!=b->end)return 0;
    if(b->exit==AIR_TRAP)return 1;
    if(b->exit==AIR_JMP) k=b->target;
    else if(b->exit==AIR_NEXT)k++;
    else return 0;
  }
  return 0;
}

static int air_unroll_plan(const AirFunction *f, const AirUnrollCaps *caps,
                           AirUnrollPlan *p, int guarded) {
  if (!f || !f->nb || f->nb > AIR_CFG_MAX_BLOCKS || f->nasms ||
      f->nswitches || f->npins || f->e2k_blocks) return 0;
  if (guarded &&
      (f->nvars>64 || f->ncalls || f->npins || f->has_setjmp || f->x64_gnu_setjmp ||
       f->x64_cfi || f->x64_debug || f->x64_place_raw || f->block_counts ||
       f->branch_prob || f->ncir_hazard_certs || f->bc_fail_fn || f->is_vararg ||
       f->nv>256 || f->nb>32)) return 0;
  for (unsigned i = 0; i < f->nv; i++)
    switch (f->v[i].op) {
    case AIR_LADDR:
    case AIR_WASM_TRY:
    case AIR_WASM_LONGJMP:
      return 0;
    default:
      break;
    }
  for (unsigned k = 0; k < f->nb; k++)
    if (f->block[k].exit == AIR_JMPI || f->block[k].exit == AIR_SWITCH)
      return 0;

  AirCfg cfg;
  if (!air_cfg_analyze(f, &cfg)) return 0;
  uint64_t pred[AIR_CFG_MAX_BLOCKS] = {0};
  for (unsigned k = 0; k < f->nb; k++) {
    uint64_t edges;
    if (!air_cfg_successors(f, k, &edges)) return 0;
    while (edges) pred[air_cfg_take(&edges)] |= air_cfg_bit(k);
  }

  for (unsigned h = 1; h < f->nb; h++) {
    if (!(cfg.headers & air_cfg_bit(h))) continue;
    memset(p, 0, sizeof *p);
    for (unsigned k = 0; k < AIR_CFG_MAX_BLOCKS; k++) p->rank[k] = p->guard_pass[k] = UINT_MAX;
    p->header = h;
    uint64_t members = cfg.members[h];
    unsigned nm = (unsigned)__builtin_popcountll(members);
    if (!nm || nm > AIR_CFG_MAX_BLOCKS) continue;
    p->nmembers = nm;
    unsigned j = 0;
    for (uint64_t left = members; left;) {
      unsigned m = air_cfg_take(&left);
      p->members[j] = m;
      p->rank[m] = j;
      j++;
    }
    p->preheader = cfg.entry_pred[h];
    if (p->preheader == AIR_CFG_NO_BLOCK ||
        !(cfg.dedicated_preheaders & air_cfg_bit(h)))
      continue;
    uint64_t outside = 0;
    int entries_ok = 1;
    for (j = 0; j < p->nmembers && entries_ok; j++) {
      unsigned m = p->members[j];
      uint64_t from = pred[m] & ~members;
      if (m == h) {
        if (from != air_cfg_bit(p->preheader)) entries_ok = 0;
      } else if (from) {
        entries_ok = 0;
      }
      uint64_t edges;
      if (!air_cfg_successors(f, m, &edges)) { entries_ok = 0; break; }
      outside |= edges & ~members;
    }
    if (!entries_ok || !outside) continue;
    const AirBlock *hb = &f->block[h];
    if (hb->exit != AIR_JNZ) continue;
    if (guarded) {
      /* Only the true counted header exit is normal; all other external
       * successors must be empty traps, retained by the existing cloning
       * scheme. Do not equate any trap with an impossible execution. */
      uint64_t head_edges;
      if(!air_cfg_successors(f,h,&head_edges))continue;
      head_edges &= ~members;
      if(!head_edges || (head_edges&(head_edges-1))) continue;
      p->exit=air_cfg_take(&head_edges);
      uint64_t traps=outside & ~air_cfg_bit(p->exit);
      if(!traps) continue; /* focus on a loop previously rejected by the cap */
      uint64_t pending=traps;
      while(pending) {
        if(!air_unroll_trap_edge(f,air_cfg_take(&pending))) {entries_ok=0;break;}
      }
      if(!entries_ok)continue;
    } else {
      if(outside&(outside-1))continue;
      p->exit=air_cfg_take(&outside);
    }
    if (p->exit >= f->nb || (members & air_cfg_bit(p->exit))) continue;
    unsigned h_ft = air_jnz_false(hb, h);
    if (hb->target == p->exit) p->body = h_ft;
    else if (h_ft == p->exit) p->body = hb->target;
    else continue;
    if (p->body >= f->nb || !(members & air_cfg_bit(p->body)) ||
        p->body == h)
      continue;
    p->continue_true = hb->target != p->exit;

    unsigned latch = AIR_CFG_NO_BLOCK;
    int latches = 0, bad = 0;
    for (j = 0; j < p->nmembers; j++) {
      unsigned m = p->members[j];
      uint64_t edges;
      if (!air_cfg_successors(f, m, &edges)) { bad = 1; break; }
      if (edges & air_cfg_bit(h)) {
        latch = m;
        latches++;
      }
    }
    if (bad || latches != 1 || latch == h) continue;
    if (f->block[latch].exit != AIR_JMP || f->block[latch].target != h)
      continue;
    p->latch = latch;
    if (!air_unroll_header(f, p, guarded) || (guarded && p->memory)) continue;
    if (!air_unroll_initial(f, p)) continue;
    if (!air_unroll_step(f, p)) continue;
    /* Only the latch may define the induction state. */
    int other_set = 0;
    for (j = 0; j < p->nmembers && !other_set; j++) {
      unsigned m = p->members[j];
      for (unsigned i = f->block[m].start; i < f->block[m].end; i++) {
        const AirValue *v = &f->v[i];
        if (v->op == AIR_VSET && v->imm == p->slot) {
          if (p->memory || m != latch) {
            other_set = 1;
            break;
          }
        }
        /* Cloned calls would share AirCallArg indices with the original
         * block; decline until the call side table is cloned too. */
        if (v->op == AIR_CALL) {
          other_set = 1;
          break;
        }
        if (p->memory && v->op == AIR_STORE && m != latch) {
          unsigned addr = v->a;
          if (air_unroll_strip(f, m, &addr) && f->v[addr].op == AIR_VGET &&
              f->v[addr].imm == p->slot) {
            other_set = 1;
            break;
          }
        }
      }
    }
    if (other_set) continue;
    if (!air_unroll_trip_count(p, caps->max_trip)) continue;
    if(guarded) {
      uint64_t writes=0, dominates_latch=air_cfg_dominator_chain(&cfg,latch);
      for(j=0;j<p->nmembers;j++) {
        const AirBlock *b=&f->block[p->members[j]];
        for(unsigned i=b->start;i<b->end;i++)
          if(f->v[i].op==AIR_VSET && f->v[i].imm<64) writes|=UINT64_C(1)<<f->v[i].imm;
      }
      for(j=0;j<p->nmembers;j++) {
        unsigned m=p->members[j], budget=32;
        const AirBlock *b=&f->block[m];
        if(m==h || b->exit!=AIR_JNZ || !(dominates_latch&air_cfg_bit(m))) continue;
        unsigned to=b->target, no=air_jnz_false(b, m);
        if ((members&air_cfg_bit(to)) && air_unroll_trap_edge(f,no) &&
            air_unroll_invariant_test(f,b,b->result,writes,&budget)) p->guard_pass[j]=to;
        else if ((members&air_cfg_bit(no)) && air_unroll_trap_edge(f,to) &&
            air_unroll_invariant_test(f,b,b->result,writes,&budget)) p->guard_pass[j]=no;
      }
    }

    unsigned member_values = 0, trampolines = 0;
    for (j = 0; j < p->nmembers; j++) {
      unsigned m = p->members[j];
      member_values += f->block[m].end - f->block[m].start;
      if (f->block[m].exit == AIR_JNZ &&
          !(f->block[m].flags & AIR_BLOCK_EXPLICIT_FALSE) &&
          !(members & air_cfg_bit(m + 1))) {
        p->trampoline[j] = 1;
        trampolines++;
      }
    }
    if (!member_values) continue;
    unsigned copies = p->trip - 1;
    if (copies > UINT_MAX / member_values) continue;
    unsigned added_values = copies * member_values;
    if ((uint64_t)f->nv + added_values > AIR_MAX_VALUES) continue;
    p->iter_blocks = p->nmembers + trampolines;
    if (copies > UINT_MAX / p->iter_blocks) continue;
    unsigned added_blocks = copies * p->iter_blocks;
    if ((uint64_t)f->nb + added_blocks > AIR_MAX_BLOCKS) continue;
    if (added_values > caps->max_growth_values ||
        added_blocks > caps->max_growth_blocks)
      continue;

    unsigned pos = 0;
    for (j = 0; j < p->nmembers; j++) {
      p->member_pos[j] = pos++;
      if (p->trampoline[j]) pos++;
    }
    p->iter_blocks = pos;
    p->clone_base = f->nb;
    return 1;
  }
  return 0;
}

static inline unsigned air_unroll_clone_index(const AirUnrollPlan *p,
                                              unsigned member, unsigned copy) {
  return p->clone_base + (copy - 1) * p->iter_blocks +
         p->member_pos[p->rank[member]];
}

static unsigned air_unroll_clone_target(const AirUnrollPlan *p, unsigned t,
                                        unsigned copy) {
  if (t == p->header)
    return copy + 1 < p->trip ? air_unroll_clone_index(p, p->header, copy + 1)
                             : p->exit;
  if (t < AIR_CFG_MAX_BLOCKS && p->rank[t] != UINT_MAX)
    return air_unroll_clone_index(p, t, copy);
  return t;
}

/* Unroll one proved loop. On success `w` owns only v/block (free them with
 * free(w->v)/free(w->block)); every other array is borrowed from `f`. The
 * caller must keep `f` alive while `w` is used. On failure `w` is zeroed and
 * `f` is untouched. Zero `max_trip` disables the pass. */
static inline int air_unroll_loop_impl(const AirFunction *f, AirFunction *w,
                                  const AirUnrollCaps *caps,
                                  AirUnrollStats *stats, int guarded,
                                  unsigned **orig_block_map_out) {
  if (stats) *stats = (AirUnrollStats){0};
  if (orig_block_map_out) *orig_block_map_out = NULL;
  if (!f || !w) return 0;
  *w = (AirFunction){0};
  AirUnrollCaps limits = caps ? *caps : air_unroll_caps_default();
  if (!limits.max_trip) return 0;
  AirUnrollPlan p;
  if (!air_unroll_plan(f, &limits, &p, guarded)) return 0;

  unsigned copies = p.trip - 1;
  unsigned member_values = 0;
  for (unsigned j = 0; j < p.nmembers; j++)
    member_values += f->block[p.members[j]].end - f->block[p.members[j]].start;
  unsigned added_values = copies * member_values;
  unsigned added_blocks = copies * p.iter_blocks;
  unsigned new_nv = f->nv + added_values;
  unsigned new_nb = f->nb + added_blocks;

  *w = *f;
  w->v = (AirValue *)malloc((size_t)new_nv * sizeof *w->v);
  w->block = (AirBlock *)malloc((size_t)new_nb * sizeof *w->block);
  unsigned *bmap = orig_block_map_out
                       ? (unsigned *)malloc((size_t)new_nb * sizeof *bmap)
                       : NULL;
  if (!w->v || !w->block || (orig_block_map_out && !bmap)) {
    free(w->v);
    free(w->block);
    free(bmap);
    *w = (AirFunction){0};
    return 0;
  }
  memcpy(w->v, f->v, (size_t)f->nv * sizeof *w->v);
  memcpy(w->block, f->block, (size_t)f->nb * sizeof *w->block);
  if (bmap) {
    for (unsigned k = 0; k < f->nb; k++) bmap[k] = k;
  }
  w->nv = f->nv;
  w->nb = f->nb;
  w->vcap = new_nv;
  w->bcap = f->nb + added_blocks;
  /* The copied arrays describe the old block numbering. */
  w->block_counts = NULL;
  w->branch_prob = NULL;
  /* CIR certificates identify operations and CFG edges before duplication.
   * Rebuild them or conservatively use the scheduler without certificates. */
  w->cir_hazard_certs = NULL;
  w->ncir_hazard_certs = 0;
  /* Iteration 0 is the original loop; send its latch to the first copy. */
  w->block[p.latch].target = air_unroll_clone_index(&p, p.header, 1);
  if(guarded) {
    for(unsigned j=0;j<p.nmembers;j++) {
      const AirBlock *b=&f->block[p.members[j]];
      for(unsigned i=b->start;i<b->end;i++) {
        AirValue *v=&w->v[i];
        if(v->op==AIR_VSET && v->imm==p.slot)break;
        if(v->op==AIR_VGET && v->imm==p.slot)
          *v=(AirValue){.op=AIR_IMM,.type=v->type,.imm=p.start,.line=v->line,.debug_location=v->debug_location};
      }
    }
    AirBlock *b=&w->block[p.header]; b->exit=AIR_JMP;b->target=p.body;b->result=0;air_block_clear_jnz_false(b);
  }

  for (unsigned copy = 1; copy < p.trip; copy++) {
    for (unsigned j = 0; j < p.nmembers; j++) {
      unsigned m = p.members[j];
      const AirBlock *src = &f->block[m];
      unsigned start = w->nv;
      int written=0;
      for (unsigned i = src->start; i < src->end; i++) {
        AirValue v = f->v[i];
        if(guarded) {
          if(v.op==AIR_VSET && v.imm==p.slot)written=1;
          if(!written && v.op==AIR_VGET && v.imm==p.slot)
            v=(AirValue){.op=AIR_IMM,.type=v.type,.imm=p.start+(uint64_t)copy*(uint64_t)p.step,.line=v.line,.debug_location=v.debug_location};
        }
        int arity = air_arity(v.op);
        if (arity >= 1) v.a = start + (v.a - src->start);
        if (arity >= 2) v.b = start + (v.b - src->start);
        if (arity >= 3) v.c = start + (v.c - src->start);
        w->v[w->nv++] = v;
      }
      AirBlock out = *src;
      out.start = start;
      out.end = w->nv;
      if (air_exit_has_value(out.exit))
        out.result = start + (out.result - src->start);
      if(guarded && (m==p.header || p.guard_pass[j]!=UINT_MAX)) {
        out.exit=AIR_JMP;out.result=0;out.target=m==p.header?p.body:p.guard_pass[j];
        air_block_clear_jnz_false(&out);
      }
      if (out.exit == AIR_NEXT) {
        out.exit = AIR_JMP;
        out.target = m + 1;
      }
      if (out.exit == AIR_JMP || out.exit == AIR_JNZ)
        out.target = air_unroll_clone_target(&p, out.target, copy);
      if (out.exit == AIR_JNZ && (src->flags & AIR_BLOCK_EXPLICIT_FALSE))
        air_block_set_jnz_false(&out, air_unroll_clone_target(&p, src->target_false, copy));
      if (bmap) bmap[w->nb] = m;
      w->block[w->nb++] = out;
      if (p.trampoline[j]) {
        if (bmap) bmap[w->nb] = UINT_MAX;
        w->block[w->nb++] = (AirBlock){.start = w->nv, .end = w->nv,
                                       .exit = AIR_JMP, .target = m + 1,
                                       .line = out.line};
      }
    }
  }
  if (w->nv != new_nv || w->nb != f->nb + added_blocks || !air_valid(w)) {
    free(w->v);
    free(w->block);
    free(bmap);
    *w = (AirFunction){0};
    return 0;
  }
  if (orig_block_map_out) *orig_block_map_out = bmap;
  if (stats) *stats = (AirUnrollStats){.loops = 1,
                                       .values_added = added_values,
                                       .blocks_added = added_blocks};
  return 1;
}

static inline int air_unroll_loop(const AirFunction *f, AirFunction *w,
                                  const AirUnrollCaps *caps, AirUnrollStats *stats) {
  return air_unroll_loop_impl(f, w, caps, stats, 0, NULL);
}

static inline int air_unroll_loop_mapped(const AirFunction *f, AirFunction *w,
                                         const AirUnrollCaps *caps,
                                         AirUnrollStats *stats,
                                         unsigned **orig_block_map_out) {
  return air_unroll_loop_impl(f, w, caps, stats, 0, orig_block_map_out);
}

/* Canonicalize a rotated natural loop only when the latch is a pure
 * comparison over an addressless induction variable and the preheader
 * proves that the first guard succeeds. Rewire the first entry through the
 * latch test, preserving the original zero-trip handling and all trap edges.
 * The loop must have one latch and unique outside predecessor. */
static inline int air_unroll_guarded_rotated(const AirFunction *f, AirFunction *w,
                                             const AirUnrollCaps *caps, AirUnrollStats *stats) {
  if(!w || !caps)return 0;
  *w=(AirFunction){0};
  if(stats)*stats=(AirUnrollStats){0};
  if(!f || f->nb<4 || f->nb>32 || f->nv>256 || !f->nvars || f->nvars>64 ||
     f->nasms || f->npins || f->has_setjmp || f->x64_gnu_setjmp || f->ncalls ||
     f->nswitches || f->x64_debug || f->x64_cfi || f->x64_place_raw ||
     f->block_counts || f->branch_prob || f->bc_fail_fn || f->ncir_hazard_certs ||
     f->is_vararg) return 0;
  int trap=0, backedge=0;
  for(unsigned k=0;k<f->nb;k++){
    const AirBlock *b=&f->block[k];
    trap|=b->exit==AIR_TRAP && b->start==b->end;
    backedge|=air_block_has_backedge(b, k);
    if(trap&&backedge)break;
  }
  if(!trap||!backedge)return 0;
  if(air_unroll_loop_impl(f,w,caps,stats,1,NULL))return 1;
  AirCfg cfg;uint64_t pred[AIR_CFG_MAX_BLOCKS];
  if(!air_cfg_analyze_predecessors(f,&cfg,pred))return 0;
  uint64_t hs=cfg.headers;
  for(unsigned budget=0;hs && budget<2;budget++){
    unsigned h=air_cfg_take(&hs);
    if(!(cfg.dedicated_preheaders&air_cfg_bit(h)))continue;
    unsigned pre=cfg.entry_pred[h];
    if(f->block[pre].exit!=AIR_JMP || f->block[pre].target!=h)continue;
    uint64_t latches=pred[h]&cfg.members[h];
    if(!latches || (latches&(latches-1)))continue;
    unsigned test=air_cfg_take(&latches);
    const AirBlock *b=&f->block[test];
    unsigned b_ft = air_jnz_false(b, test);
    if(b->exit!=AIR_JNZ || b->target==b_ft || test==h)continue;
    if(b->target!=h && b_ft!=h)continue;
    if(cfg.members[h]&air_cfg_bit(b->target==h?b_ft:b->target))continue;
    AirUnrollPlan proof={.header=test,.preheader=pre,.continue_true=b->target==h};
    if(!air_unroll_header(f,&proof,1) || proof.memory ||
       !air_unroll_initial(f,&proof))continue;
    int yes=air_unroll_eval(proof.cc,(__int128)proof.start,proof.bound);
    if(yes<0 || yes!=proof.continue_true)continue;
    AirBlock local[32];memcpy(local,f->block,f->nb*sizeof(*local));
    local[pre].target=test;
    AirFunction copy=*f;copy.block=local;
    if(air_unroll_loop_impl(&copy,w,caps,stats,1,NULL))return 1;
  }
  return 0;
}
