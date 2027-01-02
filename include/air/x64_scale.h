#pragma once
#include "ir.h"

/* Extract a scaled index term: SHL(x, 1..3), MUL(x, 2|4|8), or ADD(x, x).
 * Returns 1 and sets *src and *scale (1..3) on a full 64-bit match. */
static inline int x64_addr_extract_scale(const AirFunction *f, unsigned id,
                                  unsigned *src, unsigned *scale) {
  const AirValue *v = &f->v[id];
  if (air_int_width(v->type) != 64) return 0;
  if (v->op == AIR_SHL && f->v[v->b].op == AIR_IMM &&
      f->v[v->b].imm >= 1 && f->v[v->b].imm <= 3 &&
      f->v[v->a].op != AIR_IMM && air_int_width(f->v[v->a].type) == 64) {
    *src = v->a;
    *scale = (unsigned)f->v[v->b].imm;
    return 1;
  }
  if (v->op == AIR_MUL) {
    unsigned a = v->a, b = v->b;
    if (f->v[a].op == AIR_IMM) {
      unsigned t = a;
      a = b;
      b = t;
    }
    if (f->v[a].op != AIR_IMM && f->v[b].op == AIR_IMM &&
        air_int_width(f->v[a].type) == 64) {
      uint64_t k = f->v[b].imm;
      if (k == 2 || k == 4 || k == 8) {
        *src = a;
        *scale = k == 2 ? 1u : k == 4 ? 2u : 3u;
        return 1;
      }
    }
  }
  if (v->op == AIR_ADD && v->a == v->b && f->v[v->a].op != AIR_IMM &&
      air_int_width(f->v[v->a].type) == 64) {
    *src = v->a;
    *scale = 1u;
    return 1;
  }
  return 0;
}
