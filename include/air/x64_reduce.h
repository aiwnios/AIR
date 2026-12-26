#pragma once
#include "ir.h"

/* Shared by portable specialization, typed allocation and x64 emission. */
static inline int x64_can_reduce_width(const AirFunction *f, const AirValue *v, unsigned w) {
  if (f->x64_no_sse || v->a >= f->nv || f->v[v->a].type != AIR_SVEC ||
      (v->type != AIR_U64 && v->type != AIR_I64) ||
      (v->aux != AIR_LANE_ADD && v->aux != AIR_LANE_XOR))
    return 0;
  if (w != 16 && !(w == 32 && (f->target_features & AIR_FEATURE_AVX2)) &&
      !(w == 64 && (f->target_features & AIR_FEATURE_AVX512F)))
    return 0;
  if (v->imm == AIR_U64 || v->imm == AIR_I64 || v->imm == AIR_U32) return 1;
  /* Narrow signed ADD would need to extend each lane before summing. */
  return v->aux == AIR_LANE_XOR && (v->imm == AIR_I32 ||
         (w != 64 && (v->imm == AIR_U16 || v->imm == AIR_U8 ||
                      v->imm == AIR_I16 || v->imm == AIR_I8)));
}

static inline int x64_can_reduce(const AirFunction *f, const AirValue *v) {
  return v->a < f->nv && x64_can_reduce_width(f, v, f->v[v->a].vec_bytes);
}
