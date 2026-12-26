#pragma once
#include "ir.h"

/* Private, already-specialized VPlan form. Keep the allocator's acceptance
 * and the emitter's feature and result checks identical. */
static inline int x64_can_reduce(const AirFunction *f, const AirValue *v) {
  if (f->x64_no_sse || v->a >= f->nv || f->v[v->a].type != AIR_SVEC ||
      v->type != AIR_U64 || (v->aux != AIR_LANE_ADD && v->aux != AIR_LANE_XOR))
    return 0;
  unsigned w = f->v[v->a].vec_bytes;
  if (w != 16 && !(w == 32 && (f->target_features & AIR_FEATURE_AVX2)) &&
      !(w == 64 && (f->target_features & AIR_FEATURE_AVX512F)))
    return 0;
  return v->imm == AIR_U64 || v->imm == AIR_U32 ||
         (w != 64 && v->aux == AIR_LANE_XOR && (v->imm == AIR_U16 || v->imm == AIR_U8));
}
