/* Bounded counted-loop versioning before e2k register allocation/scheduling.
 * The scalar CFG and every original block ID remain intact. Never infer a
 * trip count from a wrapping subtraction, a load, a call or a literal
 * address. Not used by other AIR targets or by the stock e2k emitter. */
#pragma once

enum {
  E2K_UNROLL_MAX_BLOCKS = 512,
  E2K_UNROLL_MAX_VALUES = 16384,
  E2K_UNROLL_CLONED_VALUES = 256,
  E2K_UNROLL_EXTRA_BLOCKS = 4,
  E2K_UNROLL_GUARD_VALUES = 9,
  E2K_UNROLL_LATCH_VALUES = 5
};

typedef struct {
  unsigned body, test, pre, old_entry, iv, updated_value, set_iv;
  AirValue bound; /* A full-width IMM, register ARG, invariant VGET or local LOAD. */
  AirValue bound_address, iv_address;
  unsigned frame_iv;
  unsigned is_signed;
  unsigned iv_width;
} E2kLoop;

static unsigned e2k_loop_peel(const AirFunction *f, unsigned i) {
  while (f->v[i].op == AIR_COPY) i = f->v[i].a;
  return i; /* AIR validation proved that every copy's operand precedes it. */
}

static int e2k_loop_imm(const AirFunction *f, unsigned i, uint64_t bits) {
  const AirValue *v = f->v + e2k_loop_peel(f, i);
  return v->op == AIR_IMM && !air_is_float_type(v->type) && v->imm == bits;
}

/* Find the ordered comparison under the usual boolification/inversion of
 * HolyC conditions. Otherwise decline; a second composed predicate may
 * encode an additional exit that may not be removed from a wide body. */
static int e2k_loop_test(const AirFunction *f, const AirBlock *b, int inverted,
                         unsigned *iv, unsigned *bound, unsigned *is_signed,
                         unsigned *iv_width) {
  unsigned i = e2k_loop_peel(f, b->result);
  for (unsigned n = 0; n < 8; ++n) {
    const AirValue *v = f->v + i;
    if (v->op == AIR_ZERO) {
      inverted ^= 1;
      i = e2k_loop_peel(f, v->a);
      continue;
    }
    if (v->op != AIR_ICMP) return 0;
    unsigned a = e2k_loop_peel(f, v->a), d = e2k_loop_peel(f, v->b);
    AirCc cc = inverted ? air_invert_icmp((AirCc)v->aux) : (AirCc)v->aux;
    if ((cc == AIR_CC_EQ || cc == AIR_CC_NE) && e2k_loop_imm(f, d, 0) &&
        (f->v[a].op == AIR_ICMP || f->v[a].op == AIR_ZERO)) {
      inverted = cc == AIR_CC_EQ;
      i = a;
      continue;
    }
    if (cc != AIR_CC_SLT && cc != AIR_CC_ULT && cc != AIR_CC_SGT && cc != AIR_CC_UGT)
      return 0;
    unsigned wa = air_int_width(f->v[a].type), wd = air_int_width(f->v[d].type);
    if ((wa != 64 && wa != 32) || wa != wd)
      return 0;
    int swap = cc == AIR_CC_SGT || cc == AIR_CC_UGT;
    *iv = swap ? d : a;
    *bound = swap ? a : d;
    *is_signed = cc == AIR_CC_SLT || cc == AIR_CC_SGT;
    *iv_width = wa;
    return 1;
  }
  return 0;
}

static int e2k_loop_op(const AirValue *v) {
  switch (v->op) {
  case AIR_ARG: return v->imm < 8; /* No hidden load from the incoming stack. */
  case AIR_NOP: case AIR_IMM: case AIR_COPY: case AIR_VGET: case AIR_VSET:
  case AIR_FRAME_ADDR: case AIR_DATA_ADDR:
  case AIR_ZERO: case AIR_NEG: case AIR_BNOT: case AIR_SEXT: case AIR_ZEXT:
  case AIR_ADD: case AIR_SUB: case AIR_MUL: case AIR_UMULHI:
  case AIR_AND: case AIR_OR: case AIR_XOR: case AIR_SHL: case AIR_SHR: case AIR_SAR:
  case AIR_ICMP: case AIR_SELECT:
  case AIR_FADD: case AIR_FSUB: case AIR_FMUL: case AIR_FDIV: case AIR_FMA:
  case AIR_FNEG: case AIR_FABS: case AIR_FSQRT: case AIR_FCONVERT:
  case AIR_I2F: case AIR_U2F: case AIR_F2I: case AIR_F2U: case AIR_FCMP:
  case AIR_BITCAST_F2I: case AIR_BITCAST_I2F:
    return 1;
  case AIR_LOAD: case AIR_STORE: return 1;
#if AIR_EXPERIMENTAL_E2K_PACKED
  case AIR_V128_ARITH_MEM: return 1; /* One complete read/read/write snapshot. */
#endif
  default: return 0; /* Calls, faulting integer div, TLS, custom exits, atomics. */
  }
}

static int e2k_in_loop(const E2kLoop *l, unsigned k) {
  return l->test == k || l->body == k;
}

static int e2k_loop_frame(const AirFunction *f, const AirValue *v, int64_t *offset) {
  if ((v->op != AIR_LOAD && v->op != AIR_STORE) || (v->aux & 32)) return 0;
  return air_reload_range(f, v, offset, 0) == 8 && *offset % 8 == 0 &&
      air_int_width(v->op == AIR_STORE ? f->v[v->b].type : v->type) == 64;
}

static int e2k_loop_read_iv(const AirFunction *f, const E2kLoop *l,
                           const AirValue *v) {
  if (!l->frame_iv) return v->op == AIR_VGET && v->imm == l->iv &&
                          air_int_width(v->type) == l->iv_width;
  int64_t off;
  return v->op == AIR_LOAD && e2k_loop_frame(f, v, &off) &&
         (uint64_t)off == l->iv_address.imm;
}

/* Restrict the addressable-local version to functions whose local bases
 * never escape, and to loops without any indirect or partial store.
 * The preheader initializes the full IV and bound words, so loading
 * them early is neither an invented fault nor a read of arbitrary data.
 * We do not promote these locals or remove their original stores. */
static int e2k_loop_local_writes(const AirFunction *f, const E2kLoop *l) {
  int local = l->frame_iv || l->bound.op == AIR_LOAD;
  if (local && !air_reload_private_frame(f)) return 0;
  const AirBlock *body = f->block+l->body, *pre = f->block+l->pre;
  unsigned iv_init = 0, bound_init = l->bound.op != AIR_LOAD && l->bound.op != AIR_VGET;
  for (unsigned j = pre->start; j < pre->end; ++j) {
    const AirValue *v = f->v+j;
    int64_t off;
    if (v->op == AIR_VSET) {
      iv_init |= !l->frame_iv && v->imm == l->iv;
      bound_init |= l->bound.op == AIR_VGET && v->imm == l->bound.imm;
    }
    if (v->op != AIR_STORE || !e2k_loop_frame(f, v, &off)) continue;
    iv_init |= l->frame_iv && (uint64_t)off == l->iv_address.imm;
    bound_init |= l->bound.op == AIR_LOAD && (uint64_t)off == l->bound_address.imm;
  }
  if (!iv_init || !bound_init) return 0;
  if (!local) return 1;
  for (unsigned j = body->start; j < body->end; ++j) {
    const AirValue *v = f->v+j;
#if AIR_EXPERIMENTAL_E2K_PACKED
    if (v->op == AIR_V128_ARITH_MEM) return 0; /* Cannot also prove a local IV/bound. */
#endif
    int64_t off;
    if (v->op != AIR_STORE) continue;
    if (!e2k_loop_frame(f, v, &off)) return 0;
    /* Aligned eight-byte slots can overlap only if they are equal. */
    if (l->bound.op == AIR_LOAD && (uint64_t)off == l->bound_address.imm) return 0;
    if (l->frame_iv && (uint64_t)off == l->iv_address.imm && j != l->set_iv) return 0;
  }
  return 1;
}

static int e2k_loop_incoming(const AirFunction *f, E2kLoop *l) {
  if (e2k_in_loop(l, 0)) return 0; /* Function entry is also a predecessor. */
  l->pre = UINT_MAX;
  for (unsigned k = 0; k < f->nb; ++k) {
    if (e2k_in_loop(l, k)) continue;
    const AirBlock *b = f->block + k;
    if (b->exit == AIR_JMPI) return 0;
    if (b->exit == AIR_SWITCH) {
      const AirSwitch *sw = f->switches + b->target;
      if (e2k_in_loop(l, sw->default_block)) return 0;
      for (unsigned j = 0; j < sw->count; ++j)
        if (e2k_in_loop(l, f->switch_cases[sw->start+j].block)) return 0;
    }
    if ((b->exit == AIR_JMP || b->exit == AIR_JNZ) && e2k_in_loop(l, b->target)) {
      if (l->pre != UINT_MAX) return 0;
      l->pre = k;
      l->old_entry = b->target;
    }
    if (b->exit == AIR_JNZ && e2k_in_loop(l, air_jnz_false(b, k))) return 0;
    if (b->exit == AIR_NEXT && e2k_in_loop(l, k+1)) {
      if (l->pre != UINT_MAX) return 0;
      l->pre = k;
      l->old_entry = k+1;
    }
  }
  if (l->pre == UINT_MAX) return 0;
  for (unsigned i = 0; i < f->nv; ++i)
    if (f->v[i].op == AIR_LADDR) return 0;
  return 1;
}

static int e2k_loop_match(const AirFunction *f, E2kLoop *l, unsigned factor, int taken
#if AIR_EXPERIMENTAL_E2K_PACKED
                          , int hard
#endif
                         ) {
  const AirBlock *test = f->block + l->test;
  const AirBlock *body = f->block + l->body;
  unsigned exit = taken ? l->test+1 : test->target;
  unsigned budget = E2K_UNROLL_CLONED_VALUES;
#if AIR_EXPERIMENTAL_E2K_PACKED
  /* Hard-factor controls do not estimate profitability. This is only an
   * explicit bounded compiler-workspace limit, preserving old 2/4 results. */
  if (hard) budget = 1536;
#endif
  if (e2k_in_loop(l, exit) || body->end-body->start > budget/factor)
    return 0;
  if (l->body != l->test &&
      !((body->exit == AIR_NEXT && l->body+1 == l->test) ||
        (body->exit == AIR_JMP && body->target == l->test))) return 0;
  unsigned iv, bound;
  if (!e2k_loop_test(f, test, !taken, &iv, &bound, &l->is_signed, &l->iv_width)) return 0;
  l->bound = f->v[bound];
  if (l->bound.op == AIR_LOAD) {
    int64_t off;
    if (l->iv_width != 64 || !e2k_loop_frame(f, &l->bound, &off)) return 0;
    l->bound_address = f->v[l->bound.a];
  } else if (l->bound.op != AIR_IMM && l->bound.op != AIR_VGET &&
             !(l->bound.op == AIR_ARG && l->bound.imm < 8)) return 0;
  unsigned set = UINT_MAX;
  for (unsigned i = body->start; i < body->end; ++i) {
    const AirValue *v = f->v+i;
    if (!e2k_loop_op(v)) return 0;
    E2kLoop candidate = *l;
    unsigned stored;
    if (v->op == AIR_VSET) {
      if (l->bound.op == AIR_VGET && l->bound.imm == v->imm) return 0;
      if (air_int_width(v->type) != l->iv_width ||
          air_int_width(f->vars[v->imm].type) != l->iv_width)
        continue;
      candidate.frame_iv = 0;
      candidate.iv = (unsigned)v->imm;
      stored = v->a;
    } else if (v->op == AIR_STORE) {
      int64_t off;
      if (l->iv_width != 64 || !e2k_loop_frame(f, v, &off)) continue;
      candidate.frame_iv = 1;
      candidate.iv_address = f->v[v->a];
      stored = v->b;
    } else continue;
    unsigned update = e2k_loop_peel(f, stored);
    const AirValue *u = f->v+update;
    if (u->op != AIR_ADD || air_int_width(u->type) != l->iv_width) continue;
    unsigned a = e2k_loop_peel(f, u->a), b = e2k_loop_peel(f, u->b);
    if (e2k_loop_imm(f, a, 1)) { unsigned tmp=a; a=b; b=tmp; }
    if (!e2k_loop_imm(f, b, 1) || !e2k_loop_read_iv(f, &candidate, f->v+a)) continue;
    int by_var = e2k_loop_read_iv(f, &candidate, f->v+iv);
    if (l->body == l->test ? (iv != update && (!by_var || iv <= i)) : !by_var)
      continue;
    if (set != UINT_MAX) return 0;
    set = i;
    *l = candidate;
    l->set_iv = i;
    l->updated_value = update;
  }
  if (set == UINT_MAX) return 0;
  if (!l->frame_iv)
    for (unsigned i = body->start; i < body->end; ++i)
      if (f->v[i].op == AIR_VSET && f->v[i].imm == l->iv && i != set) return 0;
  if (l->body != l->test) {
    /* A separate test must have no observable work on either path. */
    for (unsigned i = test->start; i < test->end; ++i) {
      const AirValue *v = f->v+i;
      if (v->op == AIR_FRAME_ADDR) continue;
      if (v->op == AIR_LOAD &&
          (e2k_loop_read_iv(f,l,v) || i == bound)) continue;
      if ((v->op != AIR_COPY && v->op != AIR_NOP && v->op != AIR_ARG &&
           v->op != AIR_IMM && v->op != AIR_VGET && v->op != AIR_ZERO &&
           v->op != AIR_ICMP) || !e2k_loop_op(v)) return 0;
    }
  }
  if (!e2k_loop_incoming(f, l) || !e2k_loop_local_writes(f, l)) return 0;
#if AIR_EXPERIMENTAL_E2K_PACKED
  if (!hard)
#endif
  {
    /* Skip unrolling cold or single-trip loops when PGO data is supplied, so
     * prologue guard/wide-body code bloat is spent only on hot loops. */
    if (f->block_counts &&
        (!f->block_counts[l->body] ||
         (f->block_counts[l->pre] && f->block_counts[l->body] <= f->block_counts[l->pre])))
      return 0;
    if (f->branch_prob &&
        (taken ? f->branch_prob[l->test] < 32768u : f->branch_prob[l->test] > 32768u))
      return 0;
  }
  return 1;
}

static int e2k_find_loop(const AirFunction *f, E2kLoop *l, unsigned factor, int lean
#if AIR_EXPERIMENTAL_E2K_PACKED
                         , int hard
#endif
                        ) {
  if ((factor != 2 && factor != 4
#if AIR_EXPERIMENTAL_E2K_PACKED
       && !(hard && (factor == 8 || factor == 16 || factor == 32))
#endif
      ) || f->nb < 3 || f->nb > E2K_UNROLL_MAX_BLOCKS ||
      f->nv > E2K_UNROLL_MAX_VALUES || f->nasms || f->npins ||
      f->bc_fail_fn || f->is_vararg) return 0;
  if (lean && (f->ncalls || !f->nvars || f->nvars>8 || f->nb>8 || f->nv>128 ||
               f->frame_size || f->neg_span || f->extra_frame)) return 0;
  /* Use AirLoopInfo nesting depth so nested loops prefer unrolling the
   * innermost natural loop rather than blindly picking the first outer loop. */
  uint8_t *depths = lean ? NULL : air_loop_depths_for_fn(f, 5u);
  int found = 0;
  unsigned best_depth = 0;
  E2kLoop best = {0};
  for (unsigned k = 0; k+1 < f->nb; ++k) {
    const AirBlock *b = f->block+k;
    if (b->exit != AIR_JNZ || air_jnz_false(b, k) != k + 1u) continue;
    if (lean && (b->target != k || b->end-b->start > 32)) continue;
    E2kLoop cand = {.body=b->target, .test=k};
    if (e2k_loop_match(f, &cand, factor, 1
#if AIR_EXPERIMENTAL_E2K_PACKED
                       , hard
#endif
                      )) {
      unsigned d = depths ? depths[cand.body] : 1u;
      if (!found || d > best_depth) { best = cand; best_depth = d; found = 1; }
      if (!depths) break;
      continue;
    }
    if (lean) continue;
    cand = (E2kLoop){.body=k+1, .test=k};
    if (e2k_loop_match(f, &cand, factor, 0
#if AIR_EXPERIMENTAL_E2K_PACKED
                       , hard
#endif
                      )) {
      unsigned d = depths ? depths[cand.body] : 1u;
      if (!found || d > best_depth) { best = cand; best_depth = d; found = 1; }
      if (!depths) break;
    }
  }
  free(depths);
  if (found) *l = best;
  return found;
}

/* Restrict exact-only policies to a small, memory-free body.
 * This is a structural estimate of the number of ALUs left
 * after substituting lane literals, not a runtime or compile-time promise. */
static int e2k_loop_lean(const AirFunction *f, const E2kLoop *l) {
  const AirBlock *body = f->block+l->body;
  uint32_t known=0;
  unsigned alu=0, writes=0;
  for (unsigned j=body->start; j<body->end; ++j) {
    const AirValue *v=f->v+j;
    switch (v->op) {
    case AIR_IMM:
      known |= UINT32_C(1) << (j-body->start);
      break;
    case AIR_VGET:
      if (v->imm==l->iv) known |= UINT32_C(1) << (j-body->start);
      break;
    case AIR_VSET: if (++writes>2) return 0; break;
    case AIR_ARG: case AIR_NOP: break;
    case AIR_COPY: case AIR_ZERO: case AIR_NEG: case AIR_BNOT: case AIR_SEXT: case AIR_ZEXT:
    case AIR_ADD: case AIR_SUB: case AIR_MUL: case AIR_AND: case AIR_OR: case AIR_XOR:
    case AIR_SHL: case AIR_SHR: case AIR_SAR: case AIR_ICMP: {
      int arity=air_mode_arity(v->op, v->aux);
      int local = v->a>=body->start && v->a<j &&
                  (arity<2 || (v->b>=body->start && v->b<j));
      uint32_t inputs = local ? UINT32_C(1) << (v->a-body->start) : 0;
      if (local && arity>=2) inputs |= UINT32_C(1) << (v->b-body->start);
      if (local && (known&inputs)==inputs) known |= UINT32_C(1) << (j-body->start);
      else if (v->op!=AIR_COPY && ++alu>2) return 0;
      break;
    }
    default: return 0; /* Even a fixed-count memory body can cost more to emit. */
    }
  }
  return 1;
}

static unsigned e2k_loop_emit(AirFunction *w, AirValue v) {
  w->v[w->nv] = v;
  return w->nv++;
}

static void e2k_loop_block(AirFunction *w, unsigned start, AirExit how,
                           unsigned target, unsigned result, int line) {
  if (w->block_lines) w->block_lines[w->nb] = line;
  w->block[w->nb++] = (AirBlock){.start=start, .end=w->nv, .result=result,
                               .target=target, .exit=how};
}

static void e2k_loop_dispose(AirFunction *w) {
  free(w->v); free(w->block); free(w->block_lines); free(w->vars); free(w->calls); free(w->call_args);
}

static int e2k_loop_copy_storage(const AirFunction *f, AirFunction *w, unsigned limit,
                                 unsigned bcap) {
  *w = *f;
  /* Cloned functions with extra guard/tail blocks no longer match caller's
   * nb-sized PGO arrays; drop them so downstream passes never overread. */
  if (bcap != f->nb) {
    w->block_counts = NULL;
    w->branch_prob = NULL;
  }
  w->v = malloc(limit*sizeof *w->v);
  w->block = malloc(bcap*sizeof *w->block);
  w->block_lines = f->block_lines ? calloc(bcap, sizeof *w->block_lines) : NULL;
  w->block_line_cap = w->block_lines ? bcap : 0;
  w->vars = f->nvars ? malloc(f->nvars*sizeof *w->vars) : NULL;
  w->calls = f->ncalls ? malloc(f->ncalls*sizeof *w->calls) : NULL;
  w->call_args = f->ncall_args ? malloc(f->ncall_args*sizeof *w->call_args) : NULL;
  if (!w->v || !w->block || (f->block_lines && !w->block_lines) ||
      (f->nvars && !w->vars) || (f->ncalls && !w->calls) ||
      (f->ncall_args && !w->call_args)) {
    e2k_loop_dispose(w);
    return 0;
  }
  memcpy(w->block, f->block, f->nb*sizeof *w->block);
  if (w->block_lines)
    for (unsigned k = 0; k < f->nb; k++) w->block_lines[k] = air_block_line(f, k);
  if (w->vars) memcpy(w->vars, f->vars, f->nvars*sizeof *w->vars);
  if (w->calls) memcpy(w->calls, f->calls, f->ncalls*sizeof *w->calls);
  if (w->call_args) memcpy(w->call_args, f->call_args, f->ncall_args*sizeof *w->call_args);
  w->vcap = limit;
  w->bcap = bcap;
  w->varcap = f->nvars;
  w->callcap = f->ncalls;
  w->call_argcap = f->ncall_args;
  return 1;
}

static AirValue e2k_loop_rename(AirValue v, unsigned delta) {
  int arity = air_mode_arity(v.op, v.aux);
  if (arity >= 1) v.a += delta;
  if (arity >= 2) v.b += delta;
  if (arity == 3) v.c += delta;
  return v;
}

/* Exact small constant count: emit one straight region in place of the
 * self-loop, rather than paying for a guard and two versions. The signed
 * order test flips the sign bit, not an overflowing host signed sum. No
 * call metadata needs renumbering in this leaf-only arm. */
static unsigned e2k_loop_exact_trip(const AirFunction *f, const E2kLoop *l,
                                     unsigned factor, uint64_t *first) {
  if (l->body != l->test || l->frame_iv || l->bound.op != AIR_IMM || f->ncalls) return 0;
  const AirBlock *pre = f->block+l->pre;
  for (unsigned j = pre->end; j-- > pre->start;) {
    const AirValue *v = f->v+j;
    if (v->op != AIR_VSET || v->imm != l->iv) continue;
    const AirValue *value = f->v+e2k_loop_peel(f, v->a);
    if (value->op != AIR_IMM || air_int_width(value->type) != l->iv_width) return 0;
    if (l->iv_width == 32) {
      uint32_t mask = l->is_signed ? (UINT32_C(1) << 31) : 0u;
      uint32_t lo = (uint32_t)value->imm, hi = (uint32_t)l->bound.imm;
      if ((lo ^ mask) >= (hi ^ mask)) return 0;
      uint32_t count = hi - lo;
      if (count > factor) return 0;
      *first = (uint64_t)lo;
      return (unsigned)count;
    }
    uint64_t mask = l->is_signed ? UINT64_C(1)<<63 : 0;
    if ((value->imm^mask) >= (l->bound.imm^mask)) return 0;
    uint64_t count = l->bound.imm-value->imm;
    if (count > factor) return 0;
    *first = value->imm;
    return (unsigned)count;
  }
  return 0;
}

static int e2k_loop_copy_exact(const AirFunction *f, const E2kLoop *l,
                               unsigned n, uint64_t first, AirFunction *w) {
  const AirBlock *body = f->block+l->body;
  unsigned start = body->start, end = body->end, growth = (n-1)*(end-start);
  if (!e2k_loop_copy_storage(f, w, f->nv+growth, f->nb)) return 0;
  memcpy(w->v, f->v, start*sizeof *w->v);
  w->nv = start;
  for (unsigned i = 0; i < n; ++i) {
    unsigned delta = w->nv-start;
    for (unsigned j = start; j < end; ++j) {
      AirValue v = e2k_loop_rename(f->v[j], delta);
      if (v.op == AIR_VGET && v.imm == l->iv) {
        v.op = AIR_IMM;
        uint64_t val = first+i+(j>l->set_iv);
        v.imm = l->iv_width == 32 ? (uint32_t)val : val;
      } else if (j == l->set_iv && i+1 < n) {
        /* This private SSA variable has no address. There are no calls or
         * observation points; subsequent IV reads were replaced above. */
        v.op = AIR_COPY;
      }
      e2k_loop_emit(w, v);
    }
  }
  w->block[l->body].end = w->nv;
  w->block[l->body].exit = AIR_NEXT;
  w->block[l->body].target = w->block[l->body].result = 0;
  for (unsigned j = end; j < f->nv; ++j) e2k_loop_emit(w,e2k_loop_rename(f->v[j],growth));
  for (unsigned j = l->body+1; j < f->nb; ++j) {
    AirBlock *b = w->block+j;
    b->start += growth;
    b->end += growth;
    if (air_exit_has_value(b->exit)) b->result += growth;
  }
  return 1;
}

/* For a successful guard, iv<bound in the *original* comparison order.
 * Thus the unsigned word subtraction is the exact mathematical distance,
 * even for signed bounds across zero. Distance>factor proves both that
 * every omitted test would enter and that at least one original iteration
 * remains. The copied unit increments cannot overflow in this domain.
 * Retest distance (no extra state variable) using the final, exact IV.
 * A failed guard and the 1..factor tail enter the untouched scalar CFG.
 * Where the original entry is the test, zero-trip loops therefore still
 * perform zero accesses. A do-while still executes once on a false test. */
static unsigned e2k_latch_bound(AirFunction *w, const E2kLoop *l) {
  AirValue rhs = l->bound;
  if (rhs.op == AIR_LOAD) rhs.a = e2k_loop_emit(w, l->bound_address);
  return e2k_loop_emit(w, rhs);
}

static int e2k_loop_copy(const AirFunction *f, const E2kLoop *l, unsigned factor,
                         AirFunction *w
#if AIR_EXPERIMENTAL_E2K_PACKED
                         , int hard
#endif
                        ) {
  const AirBlock *body = f->block+l->body;
  const unsigned length = body->end-body->start;
  const unsigned limit = f->nv + E2K_UNROLL_GUARD_VALUES + factor*length +
                         E2K_UNROLL_LATCH_VALUES;
  if (!e2k_loop_copy_storage(f, w, limit, f->nb+E2K_UNROLL_EXTRA_BLOCKS)) return 0;
  memcpy(w->v, f->v, f->nv*sizeof *w->v);

  int line = air_block_line(f, l->test);
  AirCc enough_cc = AIR_CC_UGT;
#if AIR_EXPERIMENTAL_E2K_PACKED
  /* When the original entry is the separate pre-test, the scalar tail
   * can contain zero iterations. A body-first/do-while entry still
   * needs its mandatory scalar iteration, hence the strict comparison. */
  if (hard && l->body != l->test && l->old_entry == l->test) enough_cc = AIR_CC_UGE;
#endif
  const unsigned guard = f->nb, wide = guard+2, start = w->nv;
  const AirType dist_type = l->iv_width == 32 ? AIR_U32 : AIR_U64;
  const AirValue fv = {.op=AIR_IMM, .type=dist_type, .imm=factor, .line=line};
  unsigned i;
  if (l->frame_iv) {
    unsigned addr = e2k_loop_emit(w,l->iv_address);
    i = e2k_loop_emit(w, (AirValue){.op=AIR_LOAD, .type=AIR_U64, .a=addr, .aux=8, .line=line});
  } else {
    i = e2k_loop_emit(w, (AirValue){.op=AIR_VGET, .type=f->vars[l->iv].type, .imm=l->iv, .line=line});
  }
  unsigned bound = e2k_latch_bound(w,l);
  unsigned limit_v = e2k_loop_emit(w, fv);
  unsigned distance = e2k_loop_emit(w, (AirValue){.op=AIR_SUB, .type=dist_type, .a=bound, .b=i, .line=line});
  unsigned enough = e2k_loop_emit(w, (AirValue){.op=AIR_ICMP, .type=AIR_BOOL,
      .a=distance, .b=limit_v, .aux=enough_cc, .line=line});
  unsigned increasing = e2k_loop_emit(w, (AirValue){.op=AIR_ICMP, .type=AIR_BOOL,
      .a=i, .b=bound, .aux=l->is_signed ? AIR_CC_SLT : AIR_CC_ULT, .line=line});
  unsigned eligible = e2k_loop_emit(w, (AirValue){.op=AIR_AND, .type=AIR_BOOL,
      .a=enough, .b=increasing, .line=line});
  e2k_loop_block(w, start, AIR_JNZ, wide, eligible, line);
  e2k_loop_block(w, w->nv, AIR_JMP, l->old_entry, 0, line);

  unsigned wide_start = w->nv, iv_after = 0;
  for (unsigned n = 0; n < factor; ++n) {
    unsigned delta = w->nv-body->start;
    iv_after = l->updated_value+delta;
    for (unsigned j = body->start; j < body->end; ++j) {
      e2k_loop_emit(w, e2k_loop_rename(f->v[j], delta));
    }
  }
  bound = e2k_latch_bound(w,l);
  limit_v = e2k_loop_emit(w, fv);
  distance = e2k_loop_emit(w, (AirValue){.op=AIR_SUB, .type=dist_type, .a=bound, .b=iv_after, .line=line});
  enough = e2k_loop_emit(w, (AirValue){.op=AIR_ICMP, .type=AIR_BOOL,
      .a=distance, .b=limit_v, .aux=enough_cc, .line=line});
  e2k_loop_block(w, wide_start, AIR_JNZ, wide, enough, line);
  e2k_loop_block(w, w->nv, AIR_JMP, l->old_entry, 0, line);
  AirBlock *pre = w->block+l->pre;
  if (pre->exit == AIR_NEXT) pre->exit = AIR_JMP;
  pre->target = guard;
  return 1;
}
