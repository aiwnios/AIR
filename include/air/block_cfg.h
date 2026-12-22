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
  uint64_t dedicated_preheaders;         /* Header bits: predecessor has one exit. */
} AirCfg;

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
  case AIR_JNZ:
    if (k + 1 >= f->nb) return 0;
    *edges = air_cfg_bit(k + 1);
    /* fall through */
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
  case AIR_JNZ:
    if (from+1>=f->nb || b->target>=f->nb || b->target==from+1) return 0;
    if (to==b->target) kind=AIR_CFG_EDGE_TAKEN;
    else if (to==from+1) kind=AIR_CFG_EDGE_NOT_TAKEN;
    else return 0;
    break;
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
        if (exit == AIR_JMP || exit == AIR_NEXT)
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
