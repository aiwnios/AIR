typedef struct {
  unsigned base, index, shift, scale;
} X64ScaledAddress;

/* Only full-width arithmetic has the same wraparound as an x64 address.
 * Prefer an explicit scale and don't consume a shared ADD/shift. */
static inline int x64_scaled_address(const AirFunction *f, unsigned id, X64ScaledAddress *out) {
  const AirValue *add = &f->v[id];
  if (add->op != AIR_ADD || air_int_width(add->type) != 64 || add->a == add->b)
  return 0;
  for (unsigned side = 0; side < 2; side++) {
    unsigned shift = side ? add->a : add->b;
    unsigned base = side ? add->b : add->a;
    const AirValue *v = &f->v[shift];
    if (v->op != AIR_SHL || air_int_width(v->type) != 64 ||
        f->v[v->b].op != AIR_IMM || f->v[v->b].imm > 3)
    continue;
    *out = (X64ScaledAddress){
      base, v->a, shift, (unsigned)f->v[v->b].imm
    };
    return 1;
  }
  /* The unscaled form also covers byte array indexing. */
  *out = (X64ScaledAddress){add->a, add->b, UINT32_MAX, 0};
  return 1;
}

/* A native effective address performs a full-width addition. A signed
 * disp32 represents the same 64-bit bit pattern without an ALU instruction. */
static int x64_displaced_address(const AirFunction *f, unsigned id,
                                 unsigned *base, int32_t *disp) {
  const AirValue *v = &f->v[id];
  if (air_int_width(v->type) != 64) return 0;
  if (v->op == AIR_SUB && f->v[v->b].op == AIR_IMM &&
      air_int_width(f->v[v->a].type) == 64) {
    /* base - 8 is the same effective address as base + (-8). */
    uint64_t bits = UINT64_C(0) - f->v[v->b].imm;
    int64_t d = (int64_t)bits;
    if (d < INT32_MIN || d > INT32_MAX) return 0;
    *base = v->a;
    *disp = (int32_t)d;
    return 1;
  }
  if (v->op != AIR_ADD) return 0;
  unsigned a = v->a, b = v->b;
  if (f->v[a].op == AIR_IMM) {
    unsigned t = a;
    a = b;
    b = t;
  }
  if (f->v[a].op == AIR_IMM || f->v[b].op != AIR_IMM ||
      air_int_width(f->v[a].type) != 64) return 0;
  int64_t d = (int64_t)f->v[b].imm;
  if (d < INT32_MIN || d > INT32_MAX) return 0;
  *base = a;
  *disp = (int32_t)d;
  return 1;
}


#include "../sort.h"
static inline int x64_addr_plan_less(X64AddrPlan a, X64AddrPlan b) {
  return a.at != b.at ? a.at < b.at : a.slot < b.slot;
}
AIR_DEFINE_SORT(x64_sort_addr_plans, X64AddrPlan, x64_addr_plan_less)

static inline const X64AddrPlan *x64_addr_plan_at(const X64Layout *L,
                                                  unsigned at, unsigned slot) {
  unsigned lo = 0, hi = L->n_addr_plans;
  while (lo < hi) {
    unsigned m = lo +(hi - lo) / 2;
    const X64AddrPlan *p = &L->addr_plans[m];
    if (p->at < at || (p->at == at && p->slot < slot)) lo = m + 1;
    else hi = m;
  }
  if (lo < L->n_addr_plans && L->addr_plans[lo].at == at &&
      L->addr_plans[lo].slot == slot)
  return &L->addr_plans[lo];
  return NULL;
}

static int x64_addr_plan_push(X64Layout *L, X64AddrPlan plan) {
  if (L->n_addr_plans == L->addr_plans_cap) {
    unsigned nc = L->addr_plans_cap ? L->addr_plans_cap * 2 : 128;
    X64AddrPlan *p;
    if (L->addr_plans_heap) {
      p = (X64AddrPlan *)realloc(L->addr_plans_heap, nc * sizeof *p);
      if (!p) return 0;
    } else {
      p = (X64AddrPlan *)malloc(nc * sizeof *p);
      if (!p) return 0;
      if (L->n_addr_plans)
      memcpy(p, L->addr_plans, L->n_addr_plans * sizeof *p);
    }
    L->addr_plans_heap = p;
    L->addr_plans = p;
    L->addr_plans_cap = nc;
  }
  L->addr_plans[L->n_addr_plans++] = plan;
  return 1;
}

/* Forward declaration needed for frame-promotion exclusion during address planning. */
static int x64_promoted_frame_reg(const AirFunction *f, const X64Layout *L, unsigned id);

/* Extract a scaled index term: SHL(x, 1..3), MUL(x, 2|4|8), or ADD(x, x).
 * Returns 1 and sets *src and *scale (1..3) on a full 64-bit match. */
static int x64_addr_extract_scale(const AirFunction *f, unsigned id,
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

static inline int x64_addr_frame_eligible(const AirFunction *f, const X64Layout *L,
                                          unsigned id) {
  if (f->v[id].op != AIR_FRAME_ADDR) return 0;
  if (x64_promoted_frame_reg(f, L, id) >= 0) return 0;
  if (!(f->frame_size > 0 || f->neg_span > 0)) return 0;
  return f->frame_size <= 0x10000000u && f->extra_frame <= 0x10000000u &&
  f->nvars <= 65536u && f->nv <= 65536u;
}

typedef struct {
  unsigned base; /* SSA id, X64_ADDR_FRAME_BASE, or X64_ADDR_NONE */
  unsigned index; /* SSA id, or X64_ADDR_NONE */
  unsigned scale; /* 0..3 */
  uint64_t udisp; /* accumulated displacement mod 2^64 */
  int has_frame;
  int allow_index;
  int allow_imm_base;
  unsigned killed[8];
  unsigned nkilled;
} X64AddrBuild;

static inline int x64_addr_kill_push(X64AddrBuild *st, unsigned id) {
  if (st->nkilled >= 8) return 0;
  st->killed[st->nkilled++] = id;
  return 1;
}

/* Recursively absorb a 64-bit additive/scaled address tree within block b.
 * Any child node added to st->killed[] has uc == 1 (sole use in this tree). */
static int x64_addr_absorb(const AirFunction *f, const AirAllocation *a,
                           const X64Layout *L, const AirBlock *b,
                           const uint16_t *uc, unsigned id, int is_root,
                           unsigned depth, X64AddrBuild *st) {
  if (id < b->start || id >= b->end || !a->last[id]) return 0;
  const AirValue *v = &f->v[id];
  if (air_int_width(v->type) != 64) return 0;

  /* Frame base: AIR_FRAME_ADDR folds directly into rbp + frame_base_disp + imm. */
  if (v->op == AIR_FRAME_ADDR) {
    if (!st->has_frame && st->base == X64_ADDR_NONE &&
        x64_addr_frame_eligible(f, L, id)) {
      if (is_root || (a->spill[id] == -1 && uc[id - b->start] == 1)) {
        if (!x64_addr_kill_push(st, id)) return 0;
      }
      st->base = X64_ADDR_FRAME_BASE;
      st->has_frame = 1;
      st->udisp += v->imm;
      return 1;
    }
    return 0;
  }

  /* Stop recursing if this is a non-root node that cannot be killed or depth exceeded. */
  int can_kill = is_root ? 0 : (a->spill[id] == -1 && uc[id - b->start] == 1
      && st->nkilled < 8);
  if ((is_root || can_kill) && depth < 4) {
    /* Try scaled index term: SHL(x, 1..3), MUL(x, 2|4|8), or ADD(x, x) when index is free. */
    unsigned ssrc = 0, sscale = 0;
    if (st->allow_index && st->index == X64_ADDR_NONE &&
        x64_addr_extract_scale(f, id, &ssrc, &sscale) &&
        !(is_root && v->op == AIR_ADD && v->a == v->b && st->base == X64_ADDR_NONE)) {
      X64AddrBuild snap = *st;
      if (is_root || x64_addr_kill_push(st, id)) {
        /* Distributive fold: ((idx + c) << s) == (idx << s) + (c << s) mod 2^64.
         * Also look through SEXT(4) over an NSW32 displaced index when the base
         * index is already proven sign-extended 32-bit. */
        unsigned ibase = 0;
        int32_t idisp = 0;
        if (ssrc >= b->start && ssrc < id && a->last[ssrc] &&
            a->spill[ssrc] == -1 && uc[ssrc - b->start] == 1 &&
            x64_displaced_address(f, ssrc, &ibase, &idisp) &&
            ibase >= b->start && ibase < ssrc && a->last[ibase] &&
            a->spill[ibase] == -1 && f->v[ibase].op != AIR_IMM &&
            st->nkilled < 8) {
          int64_t scaled_c = (int64_t)idisp *(INT64_C(1) << sscale);
          if (scaled_c >= INT32_MIN && scaled_c <= INT32_MAX) {
            x64_addr_kill_push(st, ssrc);
            st->index = ibase;
            st->scale = sscale;
            st->udisp += (uint64_t)scaled_c;
            return 1;
          }
        }
        if (ssrc >= b->start && ssrc < id && a->last[ssrc] &&
            a->spill[ssrc] == -1 && uc[ssrc - b->start] == 1 &&
            f->v[ssrc].op == AIR_SEXT && f->v[ssrc].aux == 4 &&
            air_int_width(f->v[ssrc].type) == 64 && st->nkilled + 1u < 8u) {
          unsigned inner = f->v[ssrc].a;
          if (inner >= b->start && inner < ssrc && a->last[inner] &&
              a->spill[inner] == -1 && air_val_has_nsw32(&f->v[inner]) &&
              x64_displaced_address(f, inner, &ibase, &idisp) &&
              ibase >= b->start && ibase < inner && a->last[ibase] &&
              a->spill[ibase] == -1 && f->v[ibase].op != AIR_IMM &&
              air_kb_ext_mask_has(air_kb_ext_mask(air_kb_value(f, ibase, NULL, 0, 3)), 1, 4)) {
            int64_t scaled_c = (int64_t)idisp *(INT64_C(1) << sscale);
            if (scaled_c >= INT32_MIN && scaled_c <= INT32_MAX) {
              x64_addr_kill_push(st, ssrc);
              if (uc[inner - b->start] == 1 && st->nkilled < 8u)
              x64_addr_kill_push(st, inner);
              st->index = ibase;
              st->scale = sscale;
              st->udisp += (uint64_t)scaled_c;
              return 1;
            }
          }
        }
        if (ssrc >= b->start && ssrc < id && a->last[ssrc] &&
            a->spill[ssrc] == -1 && f->v[ssrc].op != AIR_IMM) {
          st->index = ssrc;
          st->scale = sscale;
          return 1;
        }
      }
      *st = snap;
    }

    /* Try SUB(x, imm32): x + (-imm). */
    if (v->op == AIR_SUB && v->b >= b->start && v->b < id &&
        f->v[v->b].op == AIR_IMM && v->a >= b->start && v->a < id &&
        air_int_width(f->v[v->a].type) == 64 && f->v[v->a].op != AIR_IMM) {
      uint64_t neg = UINT64_C(0) - f->v[v->b].imm;
      int64_t sd = (int64_t)neg;
      if (sd >= INT32_MIN && sd <= INT32_MAX) {
        X64AddrBuild snap = *st;
        if (is_root || x64_addr_kill_push(st, id)) {
          st->udisp += neg;
          if (x64_addr_absorb(f, a, L, b, uc, v->a, 0, depth + 1, st))
          return 1;
        }
        *st = snap;
      }
    }

    /* Try ADD(a, b). */
    if (v->op == AIR_ADD && v->a >= b->start && v->a < id &&
        v->b >= b->start && v->b < id &&
        air_int_width(f->v[v->a].type) == 64 &&
        air_int_width(f->v[v->b].type) == 64) {
      unsigned lhs = v->a, rhs = v->b;
      /* Case 1: One operand is AIR_IMM. */
      if (f->v[lhs].op == AIR_IMM || f->v[rhs].op == AIR_IMM) {
        if (f->v[lhs].op == AIR_IMM) {
          unsigned t = lhs;
          lhs = rhs;
          rhs = t;
        }
        if (f->v[lhs].op != AIR_IMM) {
          int64_t sd = (int64_t)f->v[rhs].imm;
          if (sd >= INT32_MIN && sd <= INT32_MAX) {
            X64AddrBuild snap = *st;
            if (is_root || x64_addr_kill_push(st, id)) {
              st->udisp += f->v[rhs].imm;
              if (x64_addr_absorb(f, a, L, b, uc, lhs, 0, depth + 1, st))
              return 1;
            }
            *st = snap;
          } else if (st->allow_imm_base && st->base == X64_ADDR_NONE &&
                     st->allow_index && st->index == X64_ADDR_NONE) {
            /* Resolved JIT 64-bit literal base + scaled index. */
            X64AddrBuild snap = *st;
            if (is_root || x64_addr_kill_push(st, id)) {
              st->base = rhs;
              if (x64_addr_absorb(f, a, L, b, uc, lhs, 0, depth + 1, st) &&
                  st->index != X64_ADDR_NONE)
              return 1;
            }
            *st = snap;
          }
        }
      } else if (lhs == rhs) {
        /* Case 2: ADD(x, x) -> [x + x*1] when base and index are both free. */
        if (st->allow_index && st->base == X64_ADDR_NONE &&
            st->index == X64_ADDR_NONE && a->last[lhs] && a->spill[lhs] == -1) {
          X64AddrBuild snap = *st;
          if (is_root || x64_addr_kill_push(st, id)) {
            st->base = lhs;
            st->index = lhs;
            st->scale = 0;
            return 1;
          }
          *st = snap;
        }
      } else {
        /* Case 3: Two non-IMM operands. Prefer absorbing scaled/frame/additive child first. */
        unsigned dummy_s, dummy_sc;
        int lhs_scaled = a->spill[lhs] == -1 && uc[lhs - b->start] == 1 &&
        x64_addr_extract_scale(f, lhs, &dummy_s, &dummy_sc);
        int rhs_scaled = a->spill[rhs] == -1 && uc[rhs - b->start] == 1 &&
        x64_addr_extract_scale(f, rhs, &dummy_s, &dummy_sc);
        unsigned first_op = lhs, second_op = rhs;
        if (rhs_scaled && !lhs_scaled) {
          first_op = rhs;
          second_op = lhs;
        } else if (!lhs_scaled && !rhs_scaled) {
          int lhs_frame = x64_addr_frame_eligible(f, L, lhs);
          int rhs_frame = x64_addr_frame_eligible(f, L, rhs);
          if (rhs_frame && !lhs_frame) {
            first_op = rhs;
            second_op = lhs;
          } else {
            int lhs_add = a->spill[lhs] == -1 && uc[lhs - b->start] == 1 &&
            (f->v[lhs].op == AIR_ADD || f->v[lhs].op == AIR_SUB);
            int rhs_add = a->spill[rhs] == -1 && uc[rhs - b->start] == 1 &&
            (f->v[rhs].op == AIR_ADD || f->v[rhs].op == AIR_SUB);
            if (rhs_add && !lhs_add) {
              first_op = rhs;
              second_op = lhs;
            }
          }
        }
        X64AddrBuild snap = *st;
        if (is_root || x64_addr_kill_push(st, id)) {
          if (x64_addr_absorb(f, a, L, b, uc, first_op, 0, depth + 1, st) &&
              x64_addr_absorb(f, a, L, b, uc, second_op, 0, depth + 1, st))
          return 1;
        }
        *st = snap;
        /* Fallback: if expanding first_op filled both base and index, try
         * binding first_op and second_op directly as leaves (e.g. ((a+b)+c)+d). */
        if (st->allow_index && st->base == X64_ADDR_NONE && st->index == X64_ADDR_NONE &&
            a->last[first_op] && a->spill[first_op] == -1 && f->v[first_op].op != AIR_IMM &&
            a->last[second_op] && a->spill[second_op] == -1 && f->v[second_op].op != AIR_IMM) {
          if (is_root || x64_addr_kill_push(st, id)) {
            st->base = first_op;
            st->index = second_op;
            st->scale = 0;
            return 1;
          }
          *st = snap;
        }
      }
    }
  }

  /* Leaf binding (not decomposed further). */
  if (is_root) return 0;
  if (a->spill[id] != -1 || v->op == AIR_IMM) return 0;
  if (st->base == X64_ADDR_NONE) {
    st->base = id;
    return 1;
  }
  if (st->allow_index && st->index == X64_ADDR_NONE) {
    st->index = id;
    st->scale = 0;
    return 1;
  }
  return 0;
}

/* Finalize an X64AddrBuild into a validated X64AddrPlan. */
static int x64_addr_finalize(const AirFunction *f, const AirAllocation *a,
                             const AirBlock *b, const X64AddrBuild *st,
                             int allow_no_base, X64AddrPlan *out) {
  unsigned base = st->base, index = st->index, scale = st->scale;
  if (base == X64_ADDR_NONE && index != X64_ADDR_NONE && scale == 0) {
    base = index;
    index = X64_ADDR_NONE;
  }
  if (base == X64_ADDR_NONE) {
    if (!allow_no_base || index == X64_ADDR_NONE || scale == 0) return 0;
  }
  int64_t sdisp = (int64_t)st->udisp;
  if (st->has_frame) {
    if (sdisp < -0x20000000LL || sdisp > 0x20000000LL) return 0;
  } else {
    if (sdisp < INT32_MIN || sdisp > INT32_MAX) return 0;
  }
  if (base < f->nv) {
    if (base < b->start || base >= b->end || !a->last[base] ||
        a->spill[base] != -1 || air_int_width(f->v[base].type) != 64)
    return 0;
    if (f->v[base].op == AIR_IMM && (index == X64_ADDR_NONE || !st->allow_imm_base))
    return 0;
    for (unsigned k = 0; k < st->nkilled; k++)
    if (st->killed[k] == base) return 0;
  }
  if (index < f->nv) {
    if (index < b->start || index >= b->end || !a->last[index] ||
        a->spill[index] != -1 || air_int_width(f->v[index].type) != 64 ||
        f->v[index].op == AIR_IMM)
    return 0;
    for (unsigned k = 0; k < st->nkilled; k++)
    if (st->killed[k] == index) return 0;
  }
  out->base = base;
  out->index = index;
  out->scale = (uint8_t)scale;
  out->disp = (int32_t)sdisp;
  return 1;
}

static inline int x64_addr_hard_barrier(AirOp op, int aux) {
  return air_mode_arity(op, aux) < 0 || op == AIR_RAW_ASM ||
  op == AIR_BOUNDS_CHECK || op == AIR_X64_PAUSE;
}

/* Check whether extending leaves[0..nl-1] to ends[0..nl-1] while deleting
 * kill[0..nk-1] keeps transient live GPR count <= 0 at every point in [first, last). */
static int x64_addr_pressure_ok(const AirAllocation *a, unsigned first, unsigned last,
                                const unsigned *leaves, const unsigned *ends, unsigned nl,
                                const unsigned *kill, unsigned nk, int max_delta) {
  for (unsigned j = first; j < last; j++) {
    int delta = 0;
    for (unsigned q = 0; q < nl; q++)
    delta += (j >= a->last[leaves[q]] && j < ends[q]);
    for (unsigned q = 0; q < nk; q++)
    delta -= (kill[q] <= j && j < a->last[kill[q]]);
    if (delta > max_delta) return 0;
  }
  return 1;
}

/* Treat saturation as unknown, never as a small exact use count. */
static inline void x64_addr_uc_add(uint16_t *count) {
  if (*count != UINT16_MAX) ++*count;
}
static inline void x64_addr_uc_drop(uint16_t *count) {
  if (*count && *count != UINT16_MAX) --*count;
}

/* Adjust block-local use counts when killing node k (which will no longer emit). */
static void x64_addr_uc_kill(const AirFunction *f, const AirBlock *b,
                             uint16_t *uc, unsigned k) {
  const AirValue *v = &f->v[k];
  int ar = air_mode_arity(v->op, v->aux);
  if (ar >= 1 && v->a >= b->start && v->a < b->end && uc[v->a - b->start])
  x64_addr_uc_drop(&uc[v->a - b->start]);
  if (ar >= 2 && v->b >= b->start && v->b < b->end && uc[v->b - b->start])
  x64_addr_uc_drop(&uc[v->b - b->start]);
  if (ar == 3 && v->c >= b->start && v->c < b->end && uc[v->c - b->start])
  x64_addr_uc_drop(&uc[v->c - b->start]);
}

static inline int x64_addr_kill_marker(const X64AddrPlan *p) {
  if (p->index == X64_ADDR_NONE) return X64_DISP_ADDRESS;
  if (p->disp != 0 || p->base == X64_ADDR_FRAME_BASE) return X64_STRUCT_ADDRESS;
  return p->scale ? X64_SCALED_ADDRESS : X64_INDEX_ADDRESS;
}

/* Can consumer m accept a multi-use folded address for operand addr?
 * Covers scalar integer & float/double LOAD/STORE (non-volatile) and
 * 16B/32B unaligned vector LOAD/STORE. */
static int x64_multi_mem_ok(const AirFunction *f, const AirAllocation *a,
                            const X64Layout *L, unsigned m, unsigned addr) {
  const AirValue *v = &f->v[m];
  if (!a->last[m] || air_mem_is_volatile(v) || air_mem_has_unknown_mode(v))
  return 0;
  if (v->op == AIR_LOAD || v->op == AIR_STORE) {
    if (x64_promoted_frame_reg(f, L, v->a) >= 0) return 0;
    unsigned w = (unsigned)v->aux & 15u;
    int is_f64 = ((unsigned)v->aux >> 5) & 1;
    if ((unsigned)v->aux & ~(unsigned)(15 | 16 | 32)) return 0;
    if (v->a != addr || (v->op == AIR_STORE && v->b == addr)) return 0;
    if (is_f64) {
      if (w != 4 && w != 8) return 0;
      return v->op == AIR_LOAD ? air_is_float_type(v->type)
      : air_is_float_type(f->v[v->b].type);
    }
    if (w != 1 && w != 2 && w != 4 && w != 8) return 0;
    return v->op == AIR_LOAD ? (air_int_width(v->type) != 0)
    : (air_int_width(f->v[v->b].type) != 0);
  }
  if (v->op == AIR_V128_LOAD && !v->aux && v->a == addr) {
    unsigned vb = air_val_vec_bytes(v);
    if (vb != 16u && vb != 32u) return 0;
    if (L->holes && L->holes->simd) return 0;
    return 1;
  }
  if (v->op == AIR_V128_STORE && !v->aux && v->a == addr && v->b != addr) {
    unsigned vb = air_val_vec_bytes(&f->v[v->b]);
    return vb == 16u || vb == 32u;
  }
  return 0;
}

#include "../x64_ra_address.h"
static int x64_addr_commit_multi(const AirFunction *f, AirAllocation *a, X64Layout *L,
                                 const AirBlock *b, uint16_t *uc,
                                 const uint16_t *bar_ps, const uint16_t *call_ps,
                                 const X64AddrPlan *plans, unsigned np,
                                 const unsigned *kill, unsigned nk,int *pressure) {
  unsigned leaves[32], ends[32], nl = 0;
  unsigned first = UINT_MAX, last = 0;
  for (unsigned k = 0; k < nk; k++) {
    if (kill[k] < b->start || kill[k] >= b->end || !a->last[kill[k]] ||
        a->spill[kill[k]] != -1)
    return 0;
    if (kill[k] < first) first = kill[k];
  }
  int has_index = 0;
  for (unsigned j = 0; j < np; j++) {
    if (plans[j].at + 1 > last) last = plans[j].at + 1;
    if (plans[j].index != X64_ADDR_NONE) has_index = 1;
    unsigned src[2] = {plans[j].base, plans[j].index};
    for (unsigned k = 0; k < 2; k++) {
      unsigned id = src[k];
      if (id >= f->nv) continue; /* X64_ADDR_NONE or X64_ADDR_FRAME_BASE */
      if (id < b->start || id >= plans[j].at || !a->last[id] ||
          a->spill[id] != -1 || air_int_width(f->v[id].type) != 64 ||
          f->v[id].op == AIR_IMM)
      return 0;
      for (unsigned d = 0; d < nk; d++)
      if (kill[d] == id) return 0;
      unsigned q = 0;
      while (q < nl && leaves[q] != id) ++q;
      if (q == nl) {
        if (nl >= 32) return 0;
        leaves[nl] = id;
        ends[nl++] = a->last[id];
      }
      if (ends[q] < plans[j].at + 1) ends[q] = plans[j].at + 1;
    }
  }
  if (first >= last || last > b->end) return 0;
  /* Never cross hard barriers (AIR_RAW_ASM, AIR_BOUNDS_CHECK, AIR_X64_PAUSE). */
  if (bar_ps && bar_ps[last - b->start] != bar_ps[first - b->start]) return 0;
  /* Crossing AIR_CALL: only legal for displacement-only forms when no leaf is
   * newly extended across a call (base is frame pointer or already live past calls). */
  if (call_ps && call_ps[last - b->start] != call_ps[first - b->start]) {
    if (has_index) return 0;
    for (unsigned q = 0; q < nl; q++) {
      unsigned old_end = a->last[leaves[q]];
      if (old_end < ends[q] && old_end <= b->end) {
        unsigned lo = old_end > b->start ? old_end - b->start : 0;
        unsigned hi = ends[q] <= b->end
            ? ends[q] - b->start : b->end - b->start;
        if (call_ps[hi] != call_ps[lo]) return 0;
      }
    }
  }
  /* Also forbid crossing volatile ops for multi-address (preserves strict barrier). */
  for (unsigned j = first; j < last; j++)
  if (air_mem_is_volatile(&f->v[j])) return 0;
  if (!x64_addr_pressure_ok(a, first, last, leaves, ends, nl, kill, nk, 0)) {
    if (pressure)*pressure = 1;
    return 0;
  }
  unsigned prev_plans = L->n_addr_plans;
  for (unsigned j = 0; j < np; j++) {
    if (!x64_addr_plan_push(L, plans[j])) {
      L->n_addr_plans = prev_plans;
      return 0;
    }
  }
  for (unsigned q = 0; q < nl; q++) air_mark_use(a, leaves[q], ends[q]);
  for (unsigned q = 0; q < nk; q++) {
    x64_addr_uc_kill(f, b, uc, kill[q]);
    a->last[kill[q]] = 0;
    a->spill[kill[q]] = x64_addr_kill_marker(&plans[0]);
  }
  for (unsigned j = 0; j < np; j++) {
    if (plans[j].base < f->nv) x64_addr_uc_add(&uc[plans[j].base - b->start]);
    if (plans[j].index < f->nv) x64_addr_uc_add(&uc[plans[j].index - b->start]);
  }
  if (f->x64_opt_stats) {
    f->x64_opt_stats->multi_address_groups++;
    f->x64_opt_stats->multi_address_uses += np;
  }
  return 1;
}

static void x64ra_addr_choose(const AirFunction *f,AirAllocation *a,X64Layout *L,const AirBlock *b,
                              uint16_t *uc,const uint16_t *bar,const uint16_t *call,
                              const X64AddrPlan *p,unsigned np,const unsigned *k,unsigned nk,
                              X64RaAddrChoice **set,unsigned *n) {
  int pressure = 0;
  if (!x64_addr_commit_multi(f,a,L,b,uc,bar,call,p,np,k,nk,&pressure)&&pressure&&L->holes&&L->holes->residency)
  x64ra_addr_keep(set,n,a,b,uc,p,np,k,nk);
}
static void x64ra_addr_complete(const AirFunction *f,AirAllocation *a,X64Layout *L,const AirBlock *b,
                               uint16_t *uc,const uint16_t *bar,const uint16_t *call,
                               X64RaAddrChoice *q,unsigned n,unsigned first) {
  if (!n)return;
  unsigned singles = 0, pairs = 0;
  uint64_t budget = 256ull*(b->end-b->start+1u);
  int changed;
  do {
    changed = 0;
    for (unsigned i=0;i<n&&budget;i++) {
      X64RaAddrChoice *x = q+i;
      if (!x->np)continue;
      --budget;
      if (!x64ra_addr_current(x,a,b,uc,L,first,&budget)) {
        x->np = 0;
        continue;
      }
      if (x64_addr_commit_multi(f,a,L,b,uc,bar,call,x->plan,x->np,x->kill,x->nk,NULL)) {
        x->np = 0;
        changed = 1;
        ++singles;
        continue;
      }
      for (unsigned j=i+1;j<n&&budget;j++) {
        X64RaAddrChoice *y = q+j;
        if (!y->np)continue;
        unsigned price = (x->np+x->nk)*(y->np+y->nk);
        if (price>budget) {
          budget = 0;
          break;
        }
        budget -= price;
        if (!x64ra_addr_compatible(f,x,y))continue;
        if (!x64ra_addr_current(y,a,b,uc,L,first,&budget)) {
          y->np = 0;
          continue;
        }
        X64AddrPlan plans[2*X64_RA_ADDR_USE];
        unsigned kill[2*X64_RA_ADDR_KILL];
        memcpy(plans,x->plan,x->np*sizeof *plans);
        memcpy(plans+x->np,y->plan,y->np*sizeof *plans);
        memcpy(kill,x->kill,x->nk*sizeof *kill);
        memcpy(kill+x->nk,y->kill,y->nk*sizeof *kill);
        if (!x64_addr_commit_multi(f,a,L,b,uc,bar,call,plans,x->np+y->np,kill,x->nk+y->nk,NULL))continue;
        for (unsigned k=0;k<y->nk;k++)a->spill[y->kill[k]] =
            x64_addr_kill_marker(y->plan);
        x->np = y->np = 0;
        changed = 1;
        ++pairs;
        break;
      }
    }
  } while (changed&&budget);
  if ((singles||pairs)&&L->holes->residency->trace)
  fprintf(stderr,"ssa-address alternatives=%u singles=%u joint=%u\n",n,singles,pairs);
}

/* Unified x64 addressing-mode formation:
 *   Phase A (opt-in via AIR_X64_OPT_MULTI_ADDRESS): eliminate multi-use address
 *     and shift temporaries into their memory consumers when pressure-neutral.
 *   Phase B (always on): fold general [base + index*scale + disp] trees into
 *     scalar LOAD/STORE, vector V128_LOAD/STORE, MEMCPY_SMALL, MEMSET_SMALL,
 *     and PREFETCH operands, including rbp frame bases and call-crossing [base+disp].
 *   Phase C (always on): fold single-use predecessors into materialized 3-component
 *     or scaled LEA instructions (lea dst, [base + index*scale + disp]). */
static void x64_plan_address_modes(const AirFunction *f, AirAllocation *a, X64Layout *L) {
  int allow_multi = (f->x64_opt_flags & AIR_X64_OPT_MULTI_ADDRESS) &&
  !f->npins && !f->has_setjmp && !f->x64_gnu_setjmp &&
  (!f->x64_debug || (L->holes && L->holes->residency)) && !f->x64_cfi &&
  !L->abi.explicit_profile && !L->classic_pop;

  X64RaAddrChoice *choices = NULL;
  uint16_t uc_stk[512], bar_stk[513], call_stk[513];
  uint16_t *uc_heap = NULL, *bar_heap = NULL, *call_heap = NULL;
  unsigned heap_cap = 0;

  for (unsigned k = 0; k < f->nb; k++) {
    const AirBlock *b = &f->block[k];
    if (b->end <= b->start) continue;
    int have_bf = a->block_flags && k < a->bcap
        && (a->block_flags[k] & AIR_BLK_VALID);
    uint16_t bf = have_bf ? a->block_flags[k] : 0;
    if (have_bf && !(bf & AIR_BLK_HAS_ADDR_OP)) continue;
    unsigned len = b->end - b->start;
    if (len >= UINT16_MAX) continue; /* prefix counts must not wrap */
    int reuse_uses = have_bf && a->uses != NULL;
    int need_ps = !have_bf
        || (bf &(AIR_BLK_HAS_BARRIER | AIR_BLK_HAS_CALL)) != 0;
    uint16_t *uc, *bar_ps = NULL, *call_ps = NULL;
    if (len<=512) {
      uc = uc_stk;
      if (need_ps) {
        bar_ps = bar_stk;
        call_ps = call_stk;
      }
    } else {
      if (len+1>heap_cap) {
        free(uc_heap);
        free(bar_heap);
        free(call_heap);
        heap_cap = len+1;
        uc_heap = (uint16_t *)malloc(heap_cap*sizeof *uc_heap);
        bar_heap = (uint16_t *)malloc(heap_cap*sizeof *bar_heap);
        call_heap = (uint16_t *)malloc(heap_cap*sizeof *call_heap);
        if (!uc_heap || !bar_heap || !call_heap) goto done;
      }
      uc = uc_heap;
      if (need_ps) {
        bar_ps = bar_heap;
        call_ps = call_heap;
      }
    }
    /* Plans mutate their local count simulation, not cached IR facts. */
    if (reuse_uses) memcpy(uc,a->uses+b->start,len*sizeof *uc);
    else memset(uc,0,len*sizeof *uc);

    /* 1. Compute exact block-local use counts and O(1) barrier prefix sums only if needed. */
    if (need_ps) {
      bar_ps[0] = 0;
      call_ps[0] = 0;
    }
    if (!reuse_uses || need_ps) {
      for (unsigned j = 0; j < len; j++) {
        unsigned id = b->start + j;
        const AirValue *v = &f->v[id];
        if (need_ps) {
          bar_ps[j + 1] = bar_ps[j] +(uint16_t)x64_addr_hard_barrier(v->op, v->aux);
          call_ps[j + 1] = call_ps[j] +(uint16_t)(v->op == AIR_CALL);
        }
        /* Cached liveness counted the comparison before fusion; the fallback
         * must count its two operands even though SELECT owns its emission. */
        if (reuse_uses || (!a->last[id] && a->spill[id] != AIR_CMP_SELECT_FUSED)) continue;
        if (v->op == AIR_CALL) {
          const AirCall *c = &f->calls[v->aux];
          if (!c->is_short && v->a >= b->start && v->a < b->end)
          x64_addr_uc_add(&uc[v->a - b->start]);
          for (unsigned q = 0; q < c->nargs; q++) {
            unsigned arg = f->call_args[c->arg_start + q].val;
            if (arg >= b->start && arg < b->end) x64_addr_uc_add(&uc[arg - b->start]);
          }
          if (c->has_vargc_val && c->vargc_val >= b->start && c->vargc_val < b->end)
          x64_addr_uc_add(&uc[c->vargc_val - b->start]);
        } else {
          int ar = air_mode_arity(v->op, v->aux);
          if (ar >= 1 && v->a >= b->start && v->a < b->end) x64_addr_uc_add(&uc[v->a - b->start]);
          if (ar >= 2 && v->b >= b->start && v->b < b->end) x64_addr_uc_add(&uc[v->b - b->start]);
          if (ar == 3 && v->c >= b->start && v->c < b->end) x64_addr_uc_add(&uc[v->c - b->start]);
        }
      }
      if (!reuse_uses && air_exit_has_value(b->exit) &&
          b->result >= b->start && b->result < b->end)
      x64_addr_uc_add(&uc[b->result - b->start]);
    }

    /* 2. Phase A: Multi-use address / shared-shift elimination. */
    if (allow_multi) {
      unsigned nq = 0, plan_start = L->n_addr_plans;
      for (unsigned i = b->start; i < b->end; i++) {
        const AirValue *v = &f->v[i];
        if (!a->last[i] || a->spill[i] != -1 || air_int_width(v->type) != 64)
        continue;
        if (v->op != AIR_ADD && v->op != AIR_SUB && v->op != AIR_SHL && v->op != AIR_MUL)
        continue;
        unsigned n = uc[i - b->start];
        if (n < 2 || n > 8) continue;
        unsigned end = a->last[i];
        if (end <= i + 1 || end > b->end || end - i > 64) continue;
        /* Collect all n uses of i in [i+1, end). */
        unsigned uses[8], nu = 0;
        int scan_ok = 1;
        for (unsigned j = i + 1; j < end && scan_ok; j++) {
          if (!a->last[j]) continue;
          const AirValue *u = &f->v[j];
          if (u->op == AIR_CALL) {
            const AirCall *c = &f->calls[u->aux];
            if ((!c->is_short && u->a == i) || (c->has_vargc_val && c->vargc_val == i))
            {
              scan_ok = 0;
              break;
            }
            for (unsigned q = 0; q < c->nargs; q++)
            if (f->call_args[c->arg_start + q].val == i) {
              scan_ok = 0;
              break;
            }
            continue;
          }
          int ar = air_mode_arity(u->op, u->aux);
          if (ar < 0) {
            scan_ok = 0;
            break;
          }
          unsigned src[3] = {u->a, u->b, u->c};
          for (int s = 0; s < ar; s++) {
            if (src[s] == i) {
              if (nu >= n) {
                scan_ok = 0;
                break;
              }
              uses[nu++] = j;
            }
          }
        }
        if (!scan_ok || nu != n) continue;

        /* Subcase A1: Shared scaled index (SHL/MUL) feeding 2..4 distinct array accesses. */
        unsigned ssrc = 0, sscale = 0;
        if ((v->op == AIR_SHL || v->op == AIR_MUL) && n <= 4 &&
            x64_addr_extract_scale(f, i, &ssrc, &sscale)) {
          X64AddrPlan plans[4];
          unsigned kill[9], nk = 0;
          kill[nk++] = i;
          int ok = 1;
          for (unsigned q = 0; q < n; q++) {
            unsigned add_id = uses[q];
            const AirValue *av = &f->v[add_id];
            if (av->op != AIR_ADD || air_int_width(av->type) != 64 ||
                av->a == av->b || a->spill[add_id] != -1 ||
                uc[add_id - b->start] != 1 || a->last[add_id] <= add_id + 1 ||
                a->last[add_id] > b->end) {
              ok = 0;
              break;
            }
            unsigned base_id = (av->a == i) ? av->b : av->a;
            unsigned base_out = base_id;
            int32_t disp = 0;
            /* Check if the sole user of add_id is directly a mem op, or an outer disp ADD/SUB -> mem op. */
            unsigned u1 = a->last[add_id] - 1;
            unsigned mem_id = u1;
            if (x64_multi_mem_ok(f, a, L, u1, add_id)) {
              kill[nk++] = add_id;
            } else {
              unsigned dbase = 0;
              int32_t dval = 0;
              if (uc[u1 - b->start] == 1 && a->spill[u1] == -1 &&
                  a->last[u1] > u1 + 1 && a->last[u1] <= b->end &&
                  x64_displaced_address(f, u1, &dbase, &dval) && dbase == add_id &&
                  x64_multi_mem_ok(f, a, L, a->last[u1] - 1, u1)) {
                mem_id = a->last[u1] - 1;
                disp = dval;
                kill[nk++] = add_id;
                kill[nk++] = u1;
              } else {
                ok = 0;
                break;
              }
            }
            if (x64_addr_frame_eligible(f, L, base_id) && disp >= -0x10000000 && disp <= 0x10000000) {
              int64_t fd = (int64_t)f->v[base_id].imm +(int64_t)disp;
              if (fd >= -0x20000000LL && fd <= 0x20000000LL) {
                base_out = X64_ADDR_FRAME_BASE;
                disp = (int32_t)fd;
              }
            }
            plans[q] = (X64AddrPlan){
              mem_id, base_out, ssrc, (uint8_t)sscale, 0, 0, 1, disp
            };
          }
          if (ok)
          x64ra_addr_choose(f,a,L,b,uc,bar_ps,call_ps,plans,n,kill,nk,&choices,&nq);
          continue;
        }

        if (v->op != AIR_ADD && v->op != AIR_SUB) continue;

        /* Subcase A2: Multi-use ADD/SUB address feeding memory ops (directly or via +disp_k). */
        X64AddrBuild st = {
          .base = X64_ADDR_NONE, .index = X64_ADDR_NONE,
          .allow_index = 1, .allow_imm_base = 0
        };
        if (!x64_addr_absorb(f, a, L, b, uc, i, 1, 0, &st)) continue;
        X64AddrPlan base_plan = {0};
        if (!x64_addr_finalize(f, a, b, &st, 0, &base_plan)) continue;

        X64AddrPlan plans[8];
        unsigned kill[16], nk = 0;
        kill[nk++] = i;
        for (unsigned q = 0; q < st.nkilled; q++) kill[nk++] = st.killed[q];

        int ok = 1, all_disp8 = 1;
        for (unsigned q = 0; q < n; q++) {
          unsigned u = uses[q];
          int32_t extra_disp = 0;
          unsigned mem_id = u;
          if (!x64_multi_mem_ok(f, a, L, u, i)) {
            unsigned dbase = 0;
            int32_t dval = 0;
            if (uc[u - b->start] == 1 && a->spill[u] == -1 &&
                a->last[u] > u + 1 && a->last[u] <= b->end &&
                x64_displaced_address(f, u, &dbase, &dval) && dbase == i &&
                x64_multi_mem_ok(f, a, L, a->last[u] - 1, u) && nk < 16) {
              mem_id = a->last[u] - 1;
              extra_disp = dval;
              kill[nk++] = u;
            } else {
              ok = 0;
              break;
            }
          }
          uint64_t ucomb =
              (uint64_t)(int64_t)base_plan.disp +(uint64_t)(int64_t)extra_disp;
          int64_t scomb = (int64_t)ucomb;
          if (st.has_frame) {
            if (scomb < -0x20000000LL || scomb > 0x20000000LL) {
              ok = 0;
              break;
            }
          } else {
            if (scomb < INT32_MIN || scomb > INT32_MAX) {
              ok = 0;
              break;
            }
          }
          if (scomb < -128 || scomb > 127) all_disp8 = 0;
          plans[q] = (X64AddrPlan){
            mem_id, base_plan.base, base_plan.index, base_plan.scale, 0, 0, 1,
            (int32_t)scomb
          };
        }
        if (!ok) continue;
        /* Respect code-size bounds: disp8 up to 8 uses, disp32 up to 4 uses, SIB up to 3 (or 4 if eliminating inner shift/add). */
        if (base_plan.index == X64_ADDR_NONE) {
          if (!all_disp8 && n > 4) continue;
        } else {
          unsigned max_sib = st.nkilled ? 4u : 3u;
          if (n > max_sib) continue;
        }
        x64ra_addr_choose(f,a,L,b,uc,bar_ps,call_ps,plans,n,kill,nk,&choices,&nq);
      }
      x64ra_addr_complete(f,a,L,b,uc,bar_ps,call_ps,choices,nq,plan_start);
    }

    /* 3. Phase B: Single-use memory operand folding (always enabled). */
    for (unsigned i = b->start; i < b->end; i++) {
      if (!a->last[i]) continue;
      const AirValue *m = &f->v[i];
      unsigned nslots = 0;
      unsigned addrs[2] = {0, 0};
      int allow_idx[2] = {0, 0};
      int allow_frame_root[2] = {0, 0};
      int64_t max_tail[2] = {0, 0};

      if (m->op == AIR_LOAD || m->op == AIR_STORE) {
        if (x64_promoted_frame_reg(f, L, m->a) >= 0) continue;
        if (m->op == AIR_STORE && m->a == m->b) continue;
        nslots = 1;
        addrs[0] = m->a;
        allow_idx[0] = 1;
        allow_frame_root[0] = (m->a >= b->start && m->a < i
            && a->spill[m->a] == -1);
      } else if (m->op == AIR_V128_LOAD && !m->aux) {
        unsigned vb = air_val_vec_bytes(m);
        if ((vb == 16u || vb == 32u) && !(L->holes && L->holes->simd)) {
          nslots = 1;
          addrs[0] = m->a;
          allow_idx[0] = 1;
          allow_frame_root[0] = 1;
        }
      } else if (m->op == AIR_V128_STORE && !m->aux) {
        unsigned vb = air_val_vec_bytes(&f->v[m->b]);
        if (vb == 16u || vb == 32u) {
          nslots = 1;
          addrs[0] = m->a;
          allow_idx[0] = 1;
          allow_frame_root[0] = 1;
        }
      } else if (air_memory_is(m->op, m->aux, AIR_MEM_COPY_SNAPSHOT) &&
                 (m->imm == 1 || m->imm == 2 || m->imm == 4 || m->imm == 8 ||
                  (!f->x64_no_sse && m->imm >= 16 && m->imm <= 32))) {
        int single_chunk = (m->imm == 1 || m->imm == 2 || m->imm == 4
                            || m->imm == 8 ||
                            (!f->x64_no_sse && m->imm == 16));
        nslots = 2;
        addrs[0] = m->a;
        allow_idx[0] = single_chunk;
        allow_frame_root[0] = 1;
        max_tail[0] = (int64_t)m->imm;
        addrs[1] = m->b;
        allow_idx[1] = single_chunk;
        allow_frame_root[1] = 1;
        max_tail[1] = (int64_t)m->imm;
      } else if (air_memory_is(m->op, m->aux, AIR_MEM_FILL_BYTE) && m->imm <= 128) {
        nslots = 1;
        addrs[0] = m->a;
        allow_idx[0] = 0;
        allow_frame_root[0] = 1;
        max_tail[0] = (int64_t)m->imm;
      } else if (m->op == AIR_PREFETCH) {
        nslots = 1;
        addrs[0] = m->a;
        allow_idx[0] = 1;
        allow_frame_root[0] = 1;
      }

      for (unsigned sl = 0; sl < nslots; sl++) {
        unsigned addr = addrs[sl];
        if (addr < b->start || addr >= i || !a->last[addr]) continue;
        AirOp aop = f->v[addr].op;
        /* Multi-use AIR_FRAME_ADDR can still fold directly into rbp+disp
         * without increasing register pressure (rbp is always live). */
        if (allow_frame_root[sl] && aop == AIR_FRAME_ADDR &&
            x64_addr_frame_eligible(f, L, addr)) {
          int64_t sdisp = (int64_t)f->v[addr].imm;
          if (sdisp >= -0x20000000LL && sdisp <= 0x20000000LL &&
              (!max_tail[sl] || sdisp + max_tail[sl] <= 0x20000000LL)) {
            X64AddrPlan plan = {
              .at = i, .base = X64_ADDR_FRAME_BASE,
              .index = X64_ADDR_NONE, .scale = 0,
              .slot = (uint8_t)sl, .is_lea = 0, .is_multi = 0,
              .disp = (int32_t)sdisp
            };
            if (!x64_addr_plan_push(L, plan)) goto done;
            if (a->spill[addr] == -1 && a->last[addr] <= b->end &&
                uc[addr - b->start] > 0 && uc[addr - b->start] < UINT16_MAX) {
              if (--uc[addr - b->start] == 0) {
                a->last[addr] = 0;
                a->spill[addr] = X64_DISP_ADDRESS;
              }
            }
            continue;
          }
        }
        if (a->spill[addr] != -1 || uc[addr - b->start] != 1 ||
            a->last[addr] != i + 1)
        continue;
        if (aop != AIR_ADD && aop != AIR_SUB)
        continue;

        X64AddrBuild st = {
          .base = X64_ADDR_NONE, .index = X64_ADDR_NONE,
          .allow_index = allow_idx[sl],
          .allow_imm_base = (m->op == AIR_LOAD || m->op == AIR_STORE)
        };
        if (!x64_addr_absorb(f, a, L, b, uc, addr, 1, 0, &st)) continue;
        X64AddrPlan plan = {
          .at = i, .slot = (uint8_t)sl, .is_lea = 0, .is_multi = 0
        };
        if (!x64_addr_finalize(f, a, b, &st, 0, &plan)) continue;
        if (max_tail[sl] && (int64_t)plan.disp + max_tail[sl] > INT32_MAX) continue;

        unsigned kill[9], nk = 0;
        kill[nk++] = addr;
        for (unsigned q = 0; q < st.nkilled; q++) {
          if (st.killed[q] != addr) kill[nk++] = st.killed[q];
        }
        unsigned first = addr;
        for (unsigned q = 0; q < nk; q++)
        if (kill[q] < first) first = kill[q];

        /* Never cross hard barriers (AIR_RAW_ASM, AIR_BOUNDS_CHECK, AIR_X64_PAUSE). */
        if (bar_ps && bar_ps[i - b->start] != bar_ps[first - b->start]) continue;

        /* Across AIR_CALL: allow single-base displacement (never turns 1 live into 2). */
        if (call_ps && call_ps[i - b->start] != call_ps[first - b->start]) {
          if (plan.index != X64_ADDR_NONE) {
            /* Retry displacement-only so we can still fold base+disp across a call. */
            X64AddrBuild st2 = {
              .base = X64_ADDR_NONE, .index = X64_ADDR_NONE,
              .allow_index = 0, .allow_imm_base = 0
            };
            if (!x64_addr_absorb(f, a, L, b, uc, addr, 1, 0, &st2)) continue;
            if (!x64_addr_finalize(f, a, b, &st2, 0, &plan)) continue;
            if (max_tail[sl] && (int64_t)plan.disp + max_tail[sl] > INT32_MAX) continue;
            nk = 0;
            kill[nk++] = addr;
            for (unsigned q = 0; q < st2.nkilled; q++)
            if (st2.killed[q] != addr) kill[nk++] = st2.killed[q];
            first = addr;
            for (unsigned q = 0; q < nk; q++)
            if (kill[q] < first) first = kill[q];
            if (bar_ps && bar_ps[i - b->start] != bar_ps[first - b->start]) continue;
          }
        }

        /* Pressure guard: pressure-neutral folds work at any distance;
         * pressure-increasing SIB folds stay within a tight 16-insn window. */
        unsigned leaves[2], ends[2], nl = 0;
        if (plan.base < f->nv && f->v[plan.base].op != AIR_IMM) {
          leaves[nl] = plan.base;
          ends[nl++] = a->last[plan.base] < i + 1 ? i + 1 : a->last[plan.base];
        }
        if (plan.index < f->nv && plan.index != plan.base) {
          leaves[nl] = plan.index;
          ends[nl++] = a->last[plan.index] < i + 1
              ? i + 1 : a->last[plan.index];
        }
        if (i - first > 16 &&
            !x64_addr_pressure_ok(a, first, i, leaves, ends, nl, kill, nk, 0))
        continue;

        if (!x64_addr_plan_push(L, plan)) goto done;
        if (plan.base < f->nv) {
          air_mark_use(a, plan.base, i + 1);
          x64_addr_uc_add(&uc[plan.base - b->start]);
        }
        if (plan.index < f->nv) {
          air_mark_use(a, plan.index, i + 1);
          x64_addr_uc_add(&uc[plan.index - b->start]);
        }
        int marker = x64_addr_kill_marker(&plan);
        for (unsigned q = 0; q < nk; q++) {
          x64_addr_uc_kill(f, b, uc, kill[q]);
          a->last[kill[q]] = 0;
          a->spill[kill[q]] = marker;
        }
      }
    }

    /* 4. Phase C: Materialized complex LEA formation (reverse scan to fold chains).
     * Only triggers when at least one single-use predecessor (SHL/MUL/ADD/SUB/FRAME_ADDR)
     * is eliminated, turning 2-3 instructions into 1 LEA. */
    for (unsigned i = b->end; i-- > b->start;) {
      const AirValue *v = &f->v[i];
      if (!a->last[i] || a->spill[i] != -1 || air_int_width(v->type) != 64)
      continue;
      if (v->op != AIR_ADD && v->op != AIR_SUB) continue;

      X64AddrBuild st = {
        .base = X64_ADDR_NONE, .index = X64_ADDR_NONE,
        .allow_index = 1, .allow_imm_base = 0
      };
      if (!x64_addr_absorb(f, a, L, b, uc, i, 1, 0, &st)) continue;
      if (st.nkilled == 0 && !st.has_frame) continue; /* Must eliminate at least 1 op or fold frame base! */

      X64AddrPlan plan = {.at = i, .slot = 0, .is_lea = 1, .is_multi = 0};
      if (!x64_addr_finalize(f, a, b, &st, 1, &plan)) continue;

      unsigned first = i;
      for (unsigned q = 0; q < st.nkilled; q++)
      if (st.killed[q] < first) first = st.killed[q];
      if (bar_ps && bar_ps[i - b->start] != bar_ps[first - b->start]) continue;
      if (call_ps && call_ps[i - b->start] != call_ps[first - b->start] &&
          plan.index != X64_ADDR_NONE)
      continue;

      /* Pressure guard: keep LEA folding pressure-neutral or very short-range (<= 6). */
      unsigned leaves[2], ends[2], nl = 0;
      if (plan.base < f->nv) {
        leaves[nl] = plan.base;
        ends[nl++] = a->last[plan.base] < i + 1 ? i + 1 : a->last[plan.base];
      }
      if (plan.index < f->nv && plan.index != plan.base) {
        leaves[nl] = plan.index;
        ends[nl++] = a->last[plan.index] < i + 1 ? i + 1 : a->last[plan.index];
      }
      if (i - first > 6 &&
          !x64_addr_pressure_ok(a, first, i, leaves, ends, nl, st.killed, st.nkilled, 0))
      continue;

      if (!x64_addr_plan_push(L, plan)) goto done;
      if (plan.base < f->nv) {
        air_mark_use(a, plan.base, i + 1);
        x64_addr_uc_add(&uc[plan.base - b->start]);
      }
      if (plan.index < f->nv) {
        air_mark_use(a, plan.index, i + 1);
        x64_addr_uc_add(&uc[plan.index - b->start]);
      }
      int marker = x64_addr_kill_marker(&plan);
      for (unsigned q = 0; q < st.nkilled; q++) {
        x64_addr_uc_kill(f, b, uc, st.killed[q]);
        a->last[st.killed[q]] = 0;
        a->spill[st.killed[q]] = marker;
      }
    }
  }

  done :
  free(choices);
  free(uc_heap);
  free(bar_heap);
  free(call_heap);
  if (L->n_addr_plans > 1)
  x64_sort_addr_plans(L->addr_plans, L->n_addr_plans);
}

static inline void x64_plan_scaled_addresses(const AirFunction *f, AirAllocation *a) {
  X64Layout tmp = {0};
  tmp.addr_plans = tmp.addr_plans_inline;
  tmp.addr_plans_cap = X64_ADDR_PLAN_INLINE;
  x64_plan_address_modes(f, a, &tmp);
  x64_layout_free_plans(&tmp);
}
