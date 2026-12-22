/* Experimental pointer-free projection of a scalar CIR diamond. This is
 * neither the frontend's complete CFG nor a wire or machine-level format. */
#pragma once
#include "air/ir.h"

#ifndef AIR_EXPERIMENTAL_SHARED_CIR_CFG
#define AIR_EXPERIMENTAL_SHARED_CIR_CFG 0
#endif

enum { AIR_CIR_CFG_BLOCKS = 4, AIR_CIR_CFG_VALUES = 2 };
typedef enum { AIR_CIR_CFG_BRANCH = 1, AIR_CIR_CFG_JUMP, AIR_CIR_CFG_RETURN } AirCirCfgOp;
typedef enum { AIR_CIR_CFG_TRUTH = 1, AIR_CIR_CFG_I64 } AirCirCfgType;

typedef struct {
  uint32_t first[AIR_CIR_CFG_BLOCKS], terminal[AIR_CIR_CFG_BLOCKS];
  uint8_t op[AIR_CIR_CFG_BLOCKS], yes[AIR_CIR_CFG_BLOCKS], no[AIR_CIR_CFG_BLOCKS];
  uint8_t value[AIR_CIR_CFG_BLOCKS];
  uint32_t source[AIR_CIR_CFG_VALUES], order[AIR_CIR_CFG_VALUES];
  uint8_t owner[AIR_CIR_CFG_VALUES], type[AIR_CIR_CFG_VALUES];
  uint8_t count, entry, join, finished;
} AirCirCfgDiamond;

typedef struct {
  unsigned block, value, yes, no;
  uint32_t source;
  AirExit lower_exit;
} AirCirCfgExit;

static inline unsigned air_cir_cfg_value(AirCirCfgDiamond *g, unsigned owner,
                                         uint32_t source, uint32_t order,
                                         AirCirCfgType type) {
  unsigned n = g->count;
  if (g->finished || n >= AIR_CIR_CFG_VALUES || !owner ||
      owner > AIR_CIR_CFG_BLOCKS || !source || !order ||
      (type != AIR_CIR_CFG_TRUTH && type != AIR_CIR_CFG_I64)) return 0;
  if (n && g->owner[0] == owner && g->source[0] == source) return 0;
  g->source[n] = source;
  g->order[n] = order;
  g->owner[n] = (uint8_t)owner;
  g->type[n] = (uint8_t)type;
  g->count = (uint8_t)(n + 1);
  return n + 1;
}

static inline int air_cir_cfg_block(AirCirCfgDiamond *g, unsigned block,
                                    uint32_t first, uint32_t terminal,
                                    AirCirCfgOp op, unsigned value,
                                    unsigned yes, unsigned no) {
  if (g->finished || !block || block > AIR_CIR_CFG_BLOCKS ||
      !first || first > terminal || (unsigned)op < AIR_CIR_CFG_BRANCH ||
      op > AIR_CIR_CFG_RETURN || value > AIR_CIR_CFG_VALUES ||
      yes > AIR_CIR_CFG_BLOCKS || no > AIR_CIR_CFG_BLOCKS) return 0;
  unsigned i = block - 1;
  if (g->op[i]) return 0;
  g->first[i] = first;
  g->terminal[i] = terminal;
  g->op[i] = (uint8_t)op;
  g->value[i] = (uint8_t)value;
  g->yes[i] = (uint8_t)yes;
  g->no[i] = (uint8_t)no;
  return 1;
}

static inline int air_cir_cfg_finish(AirCirCfgDiamond *g) {
  if (g->finished || g->count != AIR_CIR_CFG_VALUES ||
      g->op[0] != AIR_CIR_CFG_BRANCH) return 0;
  unsigned a = g->yes[0], b = g->no[0];
  if (a < 2 || a > AIR_CIR_CFG_BLOCKS || b < 2 || b > AIR_CIR_CFG_BLOCKS ||
      a == b || g->op[a - 1] != AIR_CIR_CFG_JUMP ||
      g->op[b - 1] != AIR_CIR_CFG_JUMP) return 0;
  unsigned j = g->yes[a - 1];
  if (j < 2 || j > AIR_CIR_CFG_BLOCKS || j == a || j == b ||
      g->yes[b - 1] != j || g->op[j - 1] != AIR_CIR_CFG_RETURN ||
      g->no[a - 1] || g->no[b - 1] || g->yes[j - 1] || g->no[j - 1] ||
      g->value[a - 1] || g->value[b - 1]) return 0;
  unsigned cond = g->value[0], ret = g->value[j - 1];
  if (!cond || cond > g->count || !ret || ret > g->count || cond == ret)
    return 0;
  if (g->owner[cond - 1] != 1 || g->type[cond - 1] != AIR_CIR_CFG_TRUTH ||
      g->owner[ret - 1] != j || g->type[ret - 1] != AIR_CIR_CFG_I64)
    return 0;
  for (unsigned i = 0; i < AIR_CIR_CFG_BLOCKS; ++i) {
    if (!g->first[i] || g->first[i] > g->terminal[i] ||
        (i && g->terminal[i - 1] >= g->first[i])) return 0;
    unsigned v = g->value[i];
    if (v && (!g->source[v - 1] || g->order[v - 1] < g->first[i] ||
              g->order[v - 1] >= g->terminal[i])) return 0;
  }
  g->entry = 1;
  g->join = (uint8_t)j;
  g->finished = 1;
  return 1;
}

/* Source coordinates are copied while frontend storage is live. A consumer
 * must prove it is using the same terminal and the same local value. A miss
 * does not alter the caller's existing lowering or the output. */
static inline int air_cir_cfg_exit(const AirCirCfgDiamond *g, unsigned block,
                                   uint32_t terminal, AirCirCfgOp op, uint32_t source,
                                   AirCirCfgExit *out) {
  if (!out || g->finished != 1 || g->count != AIR_CIR_CFG_VALUES ||
      !block || block > AIR_CIR_CFG_BLOCKS) return 0;
  unsigned i = block - 1, v = g->value[i];
  if ((unsigned)op < AIR_CIR_CFG_BRANCH || op > AIR_CIR_CFG_RETURN ||
      g->op[i] != op || g->terminal[i] != terminal || v > g->count ||
      source != (v ? g->source[v - 1] : 0) || (v && g->owner[v - 1] != block))
    return 0;
  unsigned yes = g->yes[i], no = g->no[i];
  if (yes > AIR_CIR_CFG_BLOCKS || no > AIR_CIR_CFG_BLOCKS) return 0;
  if (op == AIR_CIR_CFG_BRANCH && (!yes || !no || yes == no || !v ||
                                   g->type[v - 1] != AIR_CIR_CFG_TRUTH)) return 0;
  if (op == AIR_CIR_CFG_JUMP && (!yes || no || v)) return 0;
  if (op == AIR_CIR_CFG_RETURN && (yes || no || !v ||
                                   g->type[v - 1] != AIR_CIR_CFG_I64)) return 0;
  AirExit exit = op == AIR_CIR_CFG_BRANCH ? AIR_JNZ :
                 op == AIR_CIR_CFG_JUMP ? AIR_JMP : AIR_RET;
  *out = (AirCirCfgExit){block, v, yes, no, source, exit};
  return 1;
}
