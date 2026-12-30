/* Same-TU static non-preemptible callee effect summary (b.txt §7).
 *
 * Proves via a conservative least fixed point which internal (static) callees
 * in a CirModule write ZERO observable memory (only their own private stack
 * CIR_LOCALs, no volatile/atomic/asm/external/indirect/cyclic calls).
 * Direct private calls to proven read-only callees receive
 * AirCall.mem_read_only = 1 and AirCall.frame_read_only = 1 so block_aa.h
 * RLE and block_licm.h preserve memory facts across those calls. */

typedef struct CirCalleeEffects {
  const CirModule *m;
  size_t hcap;
  int *htab;
  uint8_t *is_ro;
  uint8_t *is_nocapture;
  unsigned nro;
} CirCalleeEffects;

static int cir_eff_lookup(const CirCalleeEffects *e, const char *name) {
  return e&&e->htab?cir_name_index_lookup(e->m,e->htab,e->hcap,name):-1;
}

static bool cir_callee_is_readonly(const CirCalleeEffects *e, const char *name) {
  if (!e || !e->nro || !name) return false;
  int idx = cir_eff_lookup(e, name);
  return idx >= 0 && e->is_ro[idx] != 0;
}

static bool cir_callee_is_nocapture(const CirCalleeEffects *e, const char *name) {
  if (!e || !e->nro || !e->is_nocapture || !name) return false;
  int idx = cir_eff_lookup(e, name);
  return idx >= 0 && e->is_nocapture[idx] != 0;
}

static void cir_callee_effects_dispose(CirCalleeEffects *e) {
  if (!e) return;
  free(e->htab);
  free(e->is_ro);
  free(e->is_nocapture);
  *e = (CirCalleeEffects){0};
}

static void cir_callee_effects_build(const CirModule *m, CirCalleeEffects *out) {
  *out = (CirCalleeEffects){0};
  if (!m || m->len < 2) return;
  size_t hcap = 16;
  while (hcap < m->len * 2) hcap *= 2;
  int *htab = malloc(hcap * sizeof *htab);
  uint8_t *is_ro = calloc(m->len, 1);
  uint8_t *is_nocapture = calloc(m->len, 1);
  uint8_t *cand = calloc(m->len, 1);
  enum { EFF_MAX_CALLEES = 8 };
  int *deps = calloc(m->len * EFF_MAX_CALLEES, sizeof *deps);
  uint8_t *ndeps = calloc(m->len, 1);
  if (!htab || !is_ro || !is_nocapture || !cand || !deps || !ndeps) {
    free(htab); free(is_ro); free(is_nocapture); free(cand); free(deps); free(ndeps);
    return;
  }
  for (size_t i = 0; i < hcap; i++) htab[i] = -1;
  for (size_t f = 0; f < m->len; f++) {
    const CirFn *fn = m->fns[f];
    if (!fn || !fn->internal || fn->weak || fn->noipa) continue;
    cir_name_index_insert(htab,hcap,fn->name,(int)f);
  }
  out->m = m;
  out->hcap = hcap;
  out->htab = htab;
  out->is_ro = is_ro;
  out->is_nocapture = is_nocapture;

  uint8_t *loc_ptr = NULL;
  size_t loc_cap = 0;

  for (size_t fi = 0; fi < m->len; fi++) {
    const CirFn *fn = m->fns[fi];
    if (!fn || !fn->internal || fn->weak || fn->noipa || fn->variadic ||
        fn->gnu_setjmp || fn->has_alloca || !fn->len ||
        fn->next_id <= 1 || fn->next_id > 4096)
      continue;
    if (fn->next_id > loc_cap) {
      uint8_t *p = realloc(loc_ptr, fn->next_id);
      if (!p) continue;
      loc_ptr = p;
      loc_cap = fn->next_id;
    }
    memset(loc_ptr, 0, fn->next_id);

    /* Propagate local-only pointer provenance (2 passes for non-RPO blocks). */
    for (unsigned pass = 0; pass < 2; pass++) {
      for (size_t b = 0; b < fn->len; b++) {
        const CirBlock *bb = &fn->blocks[b];
        for (size_t k = 0; k < bb->len; k++) {
          const CirInst *i = &bb->inst[k];
          if (!i->id || i->id >= fn->next_id) continue;
          if (i->op == CIR_LOCAL) {
            loc_ptr[i->id] = 1;
          } else if ((i->op == CIR_PTRADD ||
                      (i->op == CIR_CAST && i->type.kind == CIR_PTR)) &&
                     i->a && i->a < fn->next_id && loc_ptr[i->a]) {
            loc_ptr[i->id] = 1;
          }
        }
      }
    }

    bool ok = true;
    unsigned nd = 0;
    for (size_t b = 0; b < fn->len && ok; b++) {
      const CirBlock *bb = &fn->blocks[b];
      for (size_t k = 0; k < bb->len && ok; k++) {
        const CirInst *i = &bb->inst[k];
        if (i->type.flags & (CIR_VOLATILE | CIR_ATOMIC)) { ok = false; break; }
        switch (i->op) {
        case CIR_ASM: case CIR_INDIRECT_JUMP: case CIR_ALLOCA:
        case CIR_VLA_ALLOC: case CIR_GNU_SETJMP: case CIR_GNU_LONGJMP:
        case CIR_ATOMIC_OP: case CIR_STACK_SAVE: case CIR_STACK_RESTORE:
          ok = false;
          break;
        case CIR_VECTOR_MEM:
          if (i->b) ok = false;
          break;
        case CIR_VECTOR_MOVNTDQ:
          ok = false;
          break;
        case CIR_STORE:
        case CIR_COPY:
          if (!i->a || i->a >= fn->next_id || !loc_ptr[i->a]) ok = false;
          break;
        case CIR_CALL: {
          if (!i->sym || i->a || i->b || !cir_private_direct_call(i) ||
              (i->call_flags & (CIR_CALL_VARIADIC | CIR_CALL_MS_ABI | CIR_CALL_RETURNS_TWICE))) {
            ok = false;
            break;
          }
          int target = cir_eff_lookup(out, i->sym);
          if (target < 0 || (size_t)target == fi) { ok = false; break; }
          bool seen = false;
          for (unsigned d = 0; d < nd; d++)
            if (deps[fi * EFF_MAX_CALLEES + d] == target) { seen = true; break; }
          if (!seen) {
            if (nd >= EFF_MAX_CALLEES) { ok = false; break; }
            deps[fi * EFF_MAX_CALLEES + nd++] = target;
          }
          break;
        }
        default:
          break;
        }
      }
    }
    if (ok) {
      cand[fi] = 1;
      ndeps[fi] = (uint8_t)nd;
      if (nd == 0) {
        is_ro[fi] = 1;
        out->nro++;
      }
    }
  }
  free(loc_ptr);

  /* Conservative least fixed point over acyclic static call chains. */
  for (unsigned round = 0; round < 4; round++) {
    bool changed = false;
    for (size_t fi = 0; fi < m->len; fi++) {
      if (!cand[fi] || is_ro[fi]) continue;
      bool all_ro = true;
      for (unsigned d = 0; d < ndeps[fi]; d++) {
        if (!is_ro[deps[fi * EFF_MAX_CALLEES + d]]) { all_ro = false; break; }
      }
      if (all_ro) {
        is_ro[fi] = 1;
        out->nro++;
        changed = true;
      }
    }
    if (!changed) break;
  }

  /* Any proven readonly callee writes zero observable memory, so if it returns
   * neither a pointer nor an aggregate it cannot capture any pointer argument. */
  for (size_t fi = 0; fi < m->len; fi++) {
    if (!is_ro[fi]) continue;
    const CirFn *fn = m->fns[fi];
    if (fn && fn->result.kind != CIR_PTR && fn->result.kind != CIR_AGG)
      is_nocapture[fi] = 1;
  }

  free(cand);
  free(deps);
  free(ndeps);

  static int eff_trace = -1;
  if (eff_trace < 0) eff_trace = getenv("AIR_EFFECT_TRACE") != NULL;
  if (eff_trace && out->nro)
    fprintf(stderr, "AIR_EFFECT_TRACE readonly_callees=%u/%zu\n", out->nro, m->len);
}
