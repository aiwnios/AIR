/* On-demand control-flow facts for small AIR functions. */
#pragma once
#include "block_ir.h"

enum { AIR_CFG_MAX_BLOCKS = 64, AIR_CFG_NO_BLOCK = UINT8_MAX };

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
  case AIR_NEXT:
    if (k + 1 >= f->nb) return 0;
    *edges = air_cfg_bit(k + 1);
    return 1;
  default:
    return 0; /* Reachable AIR_JMPI has no explicit successor list. */
  }
}

static inline unsigned air_cfg_intersect(const AirCfg *cfg,
                                         const uint8_t *order,
                                         unsigned a, unsigned b) {
  while (a != b) {
    if (order[a] > order[b]) a = cfg->idom[a];
    else b = cfg->idom[b];
  }
  return a;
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

/* Return true only when all facts are available. Unreachable blocks have no
 * idom and never contribute predecessors or loop members. Raw assembly can
 * contain control flow outside AIR, so decline any function containing it. */
static inline int air_cfg_analyze(const AirFunction *f, AirCfg *cfg) {
  cfg->reachable = cfg->headers = 0;
  if (!f->nb || f->nb > AIR_CFG_MAX_BLOCKS || f->nasms) return 0;

  uint64_t pred[AIR_CFG_MAX_BLOCKS] = {0}, pending[AIR_CFG_MAX_BLOCKS];
  uint8_t stack[AIR_CFG_MAX_BLOCKS] = {0}, rpo[AIR_CFG_MAX_BLOCKS];
  uint8_t order[AIR_CFG_MAX_BLOCKS];
  unsigned depth = 1, first = f->nb;
  uint64_t seen = 1;
  if (!air_cfg_successors(f, 0, &pending[0])) return 0;
  while (depth) {
    unsigned k = stack[depth - 1];
    if (!pending[depth - 1]) {
      rpo[--first] = k;
      depth--;
      continue;
    }
    unsigned target = air_cfg_take(&pending[depth - 1]);
    pred[target] |= air_cfg_bit(k);
    if (seen & air_cfg_bit(target)) continue;
    if (!air_cfg_successors(f, target, &pending[depth])) return 0;
    seen |= air_cfg_bit(target);
    stack[depth++] = target;
  }

  for (unsigned i = first; i < f->nb; i++) order[rpo[i]] = i;
  memset(cfg->idom, AIR_CFG_NO_BLOCK, sizeof cfg->idom);
  cfg->idom[0] = 0;
  /* First compute exact dominators in the DAG of RPO-forward edges.
   * The DFS tree keeps every reachable node connected in this DAG. If each
   * removed edge targets a dominator of its source (checked below), adding it
   * back cannot invalidate any dominance fact: its source already satisfies
   * every dominance requirement at the target. Otherwise decline the CFG.
   * This avoids repeated fixed-point sweeps on valid reducible graphs. */
  for (unsigned i = first + 1; i < f->nb; i++) {
    unsigned k = rpo[i], dom = AIR_CFG_NO_BLOCK;
    uint64_t incoming = pred[k];
    while (incoming) {
      unsigned p = air_cfg_take(&incoming);
      if (order[p] >= i) continue;
      dom = dom == AIR_CFG_NO_BLOCK ? p : air_cfg_intersect(cfg, order, dom, p);
    }
    if (dom == AIR_CFG_NO_BLOCK) return 0;
    cfg->idom[k] = dom;
  }

  uint64_t headers = 0;
  memset(cfg->members, 0, sizeof cfg->members);
  memset(cfg->entry_pred, AIR_CFG_NO_BLOCK, sizeof cfg->entry_pred);
  cfg->dedicated_preheaders = 0;
  for (unsigned i = first; i < f->nb; i++) {
    unsigned header = rpo[i];
    uint64_t latches = 0, incoming = pred[header];
    while (incoming) {
      unsigned p = air_cfg_take(&incoming);
      /* Edges back in DFS reverse postorder must go to a dominator.
       * A back edge to a different entry makes the graph irreducible. */
      if (order[p] < i) continue;
      unsigned dom = p;
      while (order[dom] > i) dom = cfg->idom[dom];
      if (dom != header) return 0;
      latches |= air_cfg_bit(p);
    }
    if (!latches) continue;
    uint64_t head = air_cfg_bit(header);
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
  return 1;
}
