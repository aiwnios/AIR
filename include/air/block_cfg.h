/* On-demand control-flow facts for small AIR functions. */
#pragma once
#include "block_ir.h"
#include "index_tree64.h"

enum { AIR_CFG_MAX_BLOCKS = AIR_INDEX_TREE_CAPACITY, AIR_CFG_NO_BLOCK = UINT8_MAX };

typedef struct {
  uint64_t reachable;
  uint64_t headers;
  uint64_t members[AIR_CFG_MAX_BLOCKS]; /* Union of natural loops per header. */
  uint8_t idom[AIR_CFG_MAX_BLOCKS];     /* Entry dominates itself. */
  uint8_t entry_pred[AIR_CFG_MAX_BLOCKS]; /* Unique outside predecessor, or none. */
  uint64_t dedicated_preheaders;         /* Header bits: unique outside entry block. */
} AirCfg;

/* An incoming ABI register cannot be treated as an entry-only value when
   the function's entry block can be reached again or has a live address. */
static inline int air_cfg_entry_reentered(const AirFunction *f,
                                          const AirAllocation *a) {
  int block0_reentered = 0;
  for (unsigned k = 0; k < f->nb; k++) {
    const AirBlock *b = &f->block[k];
    if (air_block_targets_entry(b, k))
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
  return block0_reentered;
}

static inline uint64_t air_cfg_bit(unsigned block) {
  return UINT64_C(1) << block;
}

/* Remove the lowest set bit. Callers pass a nonempty set. */
static inline unsigned air_cfg_take(uint64_t *set) {
  unsigned block = (unsigned)__builtin_ctzll(*set);
  *set &= *set - 1;
  return block;
}

static inline int air_cfg_successors(const AirFunction *f, unsigned k,
                                     uint64_t *edges) {
  const AirBlock *b = &f->block[k];
  *edges = 0;
  switch (b->exit) {
  case AIR_RET:
  case AIR_TRAP:
    return 1;
  case AIR_JNZ: {
    unsigned ft = air_jnz_false(b, k);
    if (ft >= f->nb || b->target >= f->nb) return 0;
    *edges = air_cfg_bit(ft) | air_cfg_bit(b->target);
    return 1;
  }
  case AIR_JMP:
    if (b->target >= f->nb) return 0;
    *edges |= air_cfg_bit(b->target);
    return 1;
  case AIR_SWITCH: {
    const AirSwitch *sw = &f->switches[b->target];
    *edges = air_cfg_bit(sw->default_block);
    for (unsigned j = 0; j < sw->count; j++)
      *edges |= air_cfg_bit(f->switch_cases[sw->start + j].block);
    return 1;
  }
  case AIR_NEXT:
    if (k + 1 >= f->nb) return 0;
    *edges = air_cfg_bit(k + 1);
    return 1;
  default:
    return 0; /* Reachable AIR_JMPI has no explicit successor list. */
  }
}

/* Query only after a successful analysis. Unreachable blocks have no chain. */
static inline uint64_t air_cfg_dominator_chain(const AirCfg *cfg, unsigned k) {
  if (k >= AIR_CFG_MAX_BLOCKS || !(cfg->reachable & air_cfg_bit(k))) return 0;
  uint64_t chain = 1;
  while (k) {
    chain |= air_cfg_bit(k);
    k = cfg->idom[k];
  }
  return chain;
}

typedef enum {
  AIR_CFG_EDGE_NEXT, AIR_CFG_EDGE_JUMP, AIR_CFG_EDGE_TAKEN, AIR_CFG_EDGE_NOT_TAKEN,
} AirCfgEdgeKind;

typedef struct {
  unsigned from,to;
  AirCfgEdgeKind kind;
  unsigned backedge; /* The destination dominates the source. */
} AirCfgEdgeFact;

/* Query an exact reachable predecessor edge in the same unmodified function
 * on which air_cfg_analyze succeeded. A successor bitmap alone cannot name
 * one arm when both JNZ routes reach the same block. Switch and indirect
 * routes need a different identity and decline here. This structural fact
 * proves no value, alias or effect properties. Failure leaves out untouched. */
static inline int air_cfg_query_edge(const AirFunction *f, const AirCfg *cfg,
                                     unsigned from,unsigned to,AirCfgEdgeFact *out) {
  if (!f || !f->block || !cfg || !out || f->nb>AIR_CFG_MAX_BLOCKS ||
      from>=f->nb || to>=f->nb || f->nasms ||
      !(cfg->reachable&air_cfg_bit(from)) || !(cfg->reachable&air_cfg_bit(to)))
    return 0;
  const AirBlock *b=&f->block[from];
  AirCfgEdgeKind kind;
  switch (b->exit) {
  case AIR_NEXT:
    if (to!=from+1) return 0;
    kind=AIR_CFG_EDGE_NEXT;
    break;
  case AIR_JMP:
    if (to!=b->target) return 0;
    kind=AIR_CFG_EDGE_JUMP;
    break;
  case AIR_JNZ: {
    unsigned ft = air_jnz_false(b, from);
    if (ft>=f->nb || b->target>=f->nb || b->target==ft) return 0;
    if (to==b->target) kind=AIR_CFG_EDGE_TAKEN;
    else if (to==ft) kind=AIR_CFG_EDGE_NOT_TAKEN;
    else return 0;
    break;
  }
  default:return 0;
  }
  *out=(AirCfgEdgeFact){from,to,kind,(air_cfg_dominator_chain(cfg,from)&air_cfg_bit(to))!=0};
  return 1;
}

/* A cheap gate for clients that only need to rule out reachable loops.
 * Like the conservative full-analysis policy, unknown control flow means
 * "maybe cyclic". Bail out on the first edge to an active DFS ancestor.
 * Optionally report all reachable predecessor blocks of one join, including
 * edges to previously visited nodes. Leaves the result untouched on failure.
 * Clients still distinguish physical arms on a same-destination branch.
 * If provided, pred is zeroed scratch and is usable only on success. */
static inline int air_cfg_walk_acyclic_impl(const AirFunction *f, unsigned join,
                                             uint64_t *incoming, uint64_t *pred) {
  if (!f->nb || f->nb > AIR_CFG_MAX_BLOCKS || f->nasms) return 0;
  uint64_t pending[AIR_CFG_MAX_BLOCKS], active=1, seen=1;
  uint8_t node[AIR_CFG_MAX_BLOCKS]={0};
  unsigned depth=1;
  uint64_t join_pred=0;
  if (!air_cfg_successors(f,0,&pending[0])) return 0;
  while (depth) {
    unsigned top=depth-1;
    if (!pending[top]) {
      active &= ~air_cfg_bit(node[top]);
      depth--;
      continue;
    }
    unsigned dst=air_cfg_take(&pending[top]);
    uint64_t bit=air_cfg_bit(dst);
    if (active&bit) return 0;
    if (pred) pred[dst]|=air_cfg_bit(node[top]);
    if (incoming && dst==join) join_pred|=air_cfg_bit(node[top]);
    if (seen&bit) continue;
    if (!air_cfg_successors(f,dst,&pending[depth])) return 0;
    seen |= bit;
    active |= bit;
    node[depth++]=dst;
  }
  if (incoming) *incoming=join_pred;
  return 1;
}

static inline int air_cfg_walk_acyclic(const AirFunction *f, unsigned join,
                                        uint64_t *incoming) {
  return air_cfg_walk_acyclic_impl(f,join,incoming,NULL);
}

static inline int air_cfg_maybe_has_loop(const AirFunction *f) {
  return !air_cfg_walk_acyclic(f, AIR_CFG_NO_BLOCK, NULL);
}

/* Return true only when all facts are available. Unreachable blocks have no
 * idom and never contribute predecessors or loop members. Raw assembly can
 * contain control flow outside AIR, so decline any function containing it.
 * Optional predecessor output is copied only on success. */
static inline int air_cfg_analyze_predecessors(const AirFunction *f,AirCfg *cfg,
                                               uint64_t out[AIR_CFG_MAX_BLOCKS]) {
  cfg->reachable = cfg->headers = 0;
  if (!f->nb || f->nb > AIR_CFG_MAX_BLOCKS || f->nasms) return 0;

  uint64_t pred[AIR_CFG_MAX_BLOCKS] = {0};
  union {
    uint64_t pending[AIR_CFG_MAX_BLOCKS];
    AirIndexTree64 tree;
  } scratch;
  uint8_t stack[AIR_CFG_MAX_BLOCKS] = {0}, rpo[AIR_CFG_MAX_BLOCKS];
  uint8_t order[AIR_CFG_MAX_BLOCKS];
  unsigned depth = 1, first = f->nb;
  uint64_t seen = 1;
  if (!air_cfg_successors(f, 0, &scratch.pending[0])) return 0;
  while (depth) {
    unsigned k = stack[depth - 1];
    if (!scratch.pending[depth - 1]) {
      rpo[--first] = k;
      depth--;
      continue;
    }
    unsigned target = air_cfg_take(&scratch.pending[depth - 1]);
    pred[target] |= air_cfg_bit(k);
    if (seen & air_cfg_bit(target)) continue;
    if (!air_cfg_successors(f, target, &scratch.pending[depth])) return 0;
    seen |= air_cfg_bit(target);
    stack[depth++] = target;
  }

  for (unsigned i = first; i < f->nb; i++) order[rpo[i]] = i;
  memset(cfg->idom, AIR_CFG_NO_BLOCK, sizeof cfg->idom);
  cfg->idom[0] = 0;
  AirIndexTree64 *tree=&scratch.tree;
  air_index_tree_root(tree, first);
  /* First compute exact dominators in the DAG of RPO-forward edges.
   * The DFS tree keeps every reachable node connected in this DAG. If each
   * removed edge targets a dominator of its source (checked below), adding it
   * back cannot invalidate any dominance fact: its source already satisfies
   * every dominance requirement at the target. Otherwise decline the CFG.
   * This avoids repeated fixed-point sweeps on valid reducible graphs. */
  uint64_t processed = 1;
  for (unsigned i = first + 1; i < f->nb; i++) {
    unsigned k = rpo[i];
    uint64_t incoming = pred[k] & processed;
    if (!incoming) return 0; /* DFS must leave a forward predecessor. */
    unsigned dom = order[air_cfg_take(&incoming)];
    if (incoming) {
      uint64_t common = tree->path[dom];
      do {
        unsigned p = order[air_cfg_take(&incoming)];
        common &= tree->path[p];
      } while (incoming);
      dom = air_index_tree_lca(common);
    }
    cfg->idom[k] = rpo[dom];
    air_index_tree_append(tree, i, dom);
    processed |= air_cfg_bit(k);
  }

  uint64_t headers = 0;
  memset(cfg->members, 0, sizeof cfg->members);
  memset(cfg->entry_pred, AIR_CFG_NO_BLOCK, sizeof cfg->entry_pred);
  cfg->dedicated_preheaders = 0;
  processed = 0;
  for (unsigned i = first; i < f->nb; i++) {
    unsigned header = rpo[i];
    uint64_t head = air_cfg_bit(header);
    uint64_t latches = pred[header] & ~processed;
    processed |= head;
    if (!latches) continue;
    uint64_t incoming = latches;
    while (incoming) {
      unsigned p = air_cfg_take(&incoming);
      /* A back edge to a different entry makes the graph irreducible. */
      if (!(tree->path[order[p]] & air_index_tree_bit(i))) return 0;
    }
    uint64_t members = latches | head;
    uint64_t work = latches & ~head;
    while (work) {
      unsigned k = air_cfg_take(&work);
      uint64_t extra = pred[k] & ~members;
      members |= extra;
      work |= extra;
    }
    headers |= head;
    cfg->members[header] = members;
    /* Entry can execute without taking a predecessor edge. */
    uint64_t outside = pred[header] & ~members;
    if (header && outside && !(outside & (outside - 1))) {
      unsigned pre = air_cfg_take(&outside);
      AirExit exit = f->block[pre].exit;
      if (pre == cfg->idom[header]) {
        cfg->entry_pred[header] = pre;
        /* Unconditional forwarders are the common case. A conditional
         * preheader is still the unique outside edge into the header when
         * exactly one arm enters it: the slot values on that edge are well
         * defined, and the other arm cannot re-enter the loop without
         * becoming an outside predecessor of a member (which the consumers
         * check). Duplicate arms are a single edge and are not marked. */
        int one_arm = exit == AIR_JNZ &&
                      ((f->block[pre].target == header) != (air_jnz_false(&f->block[pre], pre) == header));
        if (exit == AIR_JMP || exit == AIR_NEXT || one_arm)
          cfg->dedicated_preheaders |= head;
      }
    }
  }
  cfg->headers = headers;
  cfg->reachable = seen;
  if (out) memcpy(out,pred,sizeof pred);
  return 1;
}

/* Existing callers keep the same transient predecessor scratch. Callers
 * that need those masks after a successful analysis use the same DFS above. */
static inline int air_cfg_analyze(const AirFunction *f,AirCfg *cfg) {
  return air_cfg_analyze_predecessors(f,cfg,NULL);
}
/* Follow a chain of transparent forwarder blocks: empty blocks whose only
 * action is an unconditional transfer. The hop cap makes the walk bounded
 * even on malformed cyclic input. */
static unsigned air_cfg_follow_forwarders(const AirFunction *f, unsigned target,
                                          unsigned hop_cap) {
  for (unsigned hops = 0; hops < hop_cap; hops++) {
    if (target >= f->nb) break;
    const AirBlock *b = &f->block[target];
    if (b->start != b->end) break;
    unsigned next;
    if (b->exit == AIR_JMP) next = b->target;
    else if (b->exit == AIR_NEXT) next = target + 1;
    else break;
    if (next >= f->nb || next == target) break;
    target = next;
  }
  return target;
}

/* Mark block t reachable and queue it once. */
static void air_cfg_mark(unsigned t, unsigned nb, uint64_t *seen,
                         unsigned *stack, unsigned *depth) {
  if (t >= nb || (seen[t >> 6] & (UINT64_C(1) << (t & 63)))) return;
  seen[t >> 6] |= UINT64_C(1) << (t & 63);
  stack[(*depth)++] = t;
}

/* Fill seen[words] with the blocks reachable from entry. Address-taken
 * blocks are roots because an AIR_LADDR value can become a jump target.
 * The caller excludes AIR_JMPI (unknown successors) and raw asm. */
static void air_cfg_reachable_set(const AirFunction *f, uint64_t *seen,
                                  unsigned *stack) {
  unsigned nb = f->nb, depth = 0;
  air_cfg_mark(0, nb, seen, stack, &depth);
  for (unsigned i = 0; i < f->nv; i++)
    if (f->v[i].op == AIR_LADDR) air_cfg_mark((unsigned)f->v[i].aux, nb, seen, stack, &depth);
  while (depth) {
    unsigned k = stack[--depth];
    const AirBlock *b = &f->block[k];
    switch (b->exit) {
    case AIR_JMP:
      air_cfg_mark(b->target, nb, seen, stack, &depth);
      break;
    case AIR_JNZ:
      air_cfg_mark(b->target, nb, seen, stack, &depth);
      air_cfg_mark(air_jnz_false(b, k), nb, seen, stack, &depth);
      break;
    case AIR_NEXT:
      air_cfg_mark(k + 1, nb, seen, stack, &depth);
      break;
    case AIR_SWITCH: {
      const AirSwitch *sw = &f->switches[b->target];
      air_cfg_mark(sw->default_block, nb, seen, stack, &depth);
      for (unsigned j = 0; j < sw->count; j++)
        air_cfg_mark(f->switch_cases[sw->start + j].block, nb, seen, stack, &depth);
      break;
    }
    default:
      break; /* RET and TRAP; the caller rejects JMPI */
    }
  }
}

static int air_cfg_bit_test(const uint64_t *set, unsigned k) {
  return (set[k >> 6] & (UINT64_C(1) << (k & 63))) != 0;
}

/* Bounded jump threading over the CFG. Every retargeted edge enters a
 * transparent forwarder, so it executes strictly fewer transfers. The budget
 * caps rewrites per function; a zero budget leaves the CFG untouched. When
 * the pass rewrites something, empty blocks that were reachable before and
 * lost their last incoming edge are turned into fallthrough, so the pass
 * removes exactly the transfers it made redundant. */
static inline unsigned air_cfg_thread_jumps(AirFunction *f, unsigned budget,
                                     unsigned *pruned_out) {
  if (pruned_out) *pruned_out = 0;
  if (f->nb <= 1 || !budget) return 0;
  enum { AIR_CFG_THREAD_HOPS = 8 };
  unsigned nb = f->nb, words = (nb + 63) / 64;
  int can_prune = !f->nasms;
  for (unsigned k = 0; k < nb && can_prune; k++)
    if (f->block[k].exit == AIR_JMPI) can_prune = 0;
  uint64_t before_buf[8], after_buf[8];
  unsigned stack_buf[512];
  uint64_t *before = NULL;
  unsigned *stack = NULL;
  if (can_prune && words) {
    if (words <= 8 && nb <= 512) {
      memset(before_buf, 0, words * sizeof *before_buf);
      before = before_buf;
      stack = stack_buf;
    } else {
      before = (uint64_t *)calloc(words, sizeof *before);
      stack = (unsigned *)malloc((size_t)nb * sizeof *stack);
    }
    if (!before || !stack) { can_prune = 0; }
    else air_cfg_reachable_set(f, before, stack);
  }
  unsigned rewrites = 0;
  for (unsigned k = 0; k < nb && rewrites < budget; k++) {
    AirBlock *b = &f->block[k];
    if (b->exit == AIR_SWITCH) {
      AirSwitch *sw = &f->switches[b->target];
      for (unsigned j = 0; j <= sw->count && rewrites < budget; j++) {
        unsigned *slot = j ? &f->switch_cases[sw->start + j - 1].block
                          : &sw->default_block;
        unsigned t = air_cfg_follow_forwarders(f, *slot, AIR_CFG_THREAD_HOPS);
        if (t != *slot) { *slot = t; rewrites++; }
      }
    } else if (b->exit == AIR_JMP || b->exit == AIR_JNZ) {
      unsigned t = air_cfg_follow_forwarders(f, b->target, AIR_CFG_THREAD_HOPS);
      if (t != b->target) {
        b->target = t;
        rewrites++;
        if (b->exit == AIR_JMP && t == k + 1) {
          b->exit = AIR_NEXT;
          b->target = 0;
        }
      }
      if (b->exit == AIR_JNZ && rewrites < budget) {
        unsigned orig_ft = air_jnz_false(b, k);
        unsigned ft = air_cfg_follow_forwarders(f, orig_ft, AIR_CFG_THREAD_HOPS);
        if (ft != orig_ft) {
          if (ft == k + 1u) air_block_clear_jnz_false(b);
          else air_block_set_jnz_false(b, ft);
          rewrites++;
        }
      }
    }
  }
  if (rewrites && can_prune && before) {
    uint64_t *after = words <= 8 ? (memset(after_buf, 0, words * sizeof *after_buf), after_buf)
                                 : (uint64_t *)calloc(words, sizeof *after);
    if (after) {
      air_cfg_reachable_set(f, after, stack);
      unsigned pruned = 0;
      for (unsigned k = 0; k + 1 < nb; k++) {
        AirBlock *b = &f->block[k];
        if (!air_cfg_bit_test(before, k) || air_cfg_bit_test(after, k) ||
            b->start != b->end || b->exit == AIR_NEXT) continue;
        b->exit = AIR_NEXT;
        b->target = b->result = 0;
        air_block_clear_jnz_false(b);
        pruned++;
      }
      if (pruned_out) *pruned_out = pruned;
      if (after != after_buf) free(after);
    }
  }
  if (before != before_buf) free(before);
  if (stack != stack_buf) free(stack);
  return rewrites;
}

/* Bounded call/return threading over the CFG: when block `k` ends in
 * `VSET ret_var, val; JMP/NEXT t` (across empty forwarders) and `t` is a pure
 * return stub (`VGET ret_var; [COPY]*; RET`), thread `RET val` directly into
 * block `k` and drop the dead `VSET`. Exposes tail-position calls inside
 * `if/else` and `switch` merge epilogues directly to self- and sibling-TCO. */
static inline unsigned air_cfg_thread_calls(AirFunction *f) {
  if (!f || f->nb <= 1 || !f->nvars || f->nasms) return 0;
  unsigned threaded = 0;
  for (unsigned k = 0; k < f->nb; k++) {
    AirBlock *b = &f->block[k];
    unsigned dest;
    if (b->exit == AIR_JMP) dest = b->target;
    else if (b->exit == AIR_NEXT && k + 1 < f->nb) dest = k + 1;
    else continue;
    dest = air_cfg_follow_forwarders(f, dest, 8);
    if (dest == k || dest >= f->nb) continue;
    const AirBlock *t = &f->block[dest];
    if (t->exit != AIR_RET || t->start >= t->end) continue;

    int pure = 1;
    for (unsigned i = t->start; i < t->end; i++) {
      AirOp op = f->v[i].op;
      if (op != AIR_NOP && op != AIR_COPY && op != AIR_VGET) { pure = 0; break; }
    }
    if (!pure) continue;
    unsigned r = t->result;
    while (r >= t->start && r < t->end && f->v[r].op == AIR_COPY) r = f->v[r].a;
    if (r < t->start || r >= t->end || f->v[r].op != AIR_VGET) continue;
    uint64_t ret_var = f->v[r].imm;
    if (ret_var >= f->nvars || f->vars[ret_var].type == AIR_SVEC) continue;

    unsigned last = b->end;
    while (last > b->start && f->v[last - 1].op == AIR_NOP) last--;
    if (last <= b->start) continue;
    AirValue *sv = &f->v[last - 1];
    if (sv->op != AIR_VSET || sv->imm != ret_var) continue;
    unsigned val = sv->a;
    if (val < b->start || val >= last - 1) continue;
    if (f->v[val].type != f->v[t->result].type) continue;

    sv->op = AIR_NOP;
    b->exit = AIR_RET;
    b->result = val;
    b->target = 0;
    threaded++;
  }
  return threaded;
}
