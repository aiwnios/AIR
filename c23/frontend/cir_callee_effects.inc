/* Same-TU, non-preemptible callee effects. One resident flag word per
 * function, propagated through the actual reverse call graph. Unknown and
 * cyclic components remain unknown; no speculative fixed-point assumptions. */
typedef struct CirCalleeEffects {
  const CirModule *m;
  size_t hcap;
  int *htab;
  uint8_t *flags;
} CirCalleeEffects;

static int cir_eff_lookup(const CirCalleeEffects *e, const char *name) {
  return e&&e->htab?cir_name_index_lookup(e->m,e->htab,e->hcap,name):-1;
}

static uint32_t cir_callee_effect_flags(const CirCalleeEffects *e, const char *name) {
  if (!e || !e->flags || !name) return 0;
  int idx = cir_eff_lookup(e, name);
  return idx >= 0 ? e->flags[idx] : 0;
}

static void cir_callee_effects_dispose(CirCalleeEffects *e) {
  if (!e) return;
  free(e->htab);
  free(e->flags);
  *e = (CirCalleeEffects){0};
}

typedef struct {
  uint32_t head, pending, seen, queue_next;
  uint8_t flags;
} CirEffectNode;
typedef struct { uint32_t caller, next; } CirEffectEdge;
enum { EFF_UNKNOWN, EFF_LOCAL, EFF_SYMBOL };

static uint8_t cir_effect_store(uint8_t flags, const uint8_t *origin,
                                unsigned n, CirId addr) {
  if (!addr || addr >= n) return 0;
  switch (origin[addr]) {
  case EFF_LOCAL: return flags;
  case EFF_SYMBOL: return flags & AIR_CALL_EFF_NO_FRAME_WRITE;
  default: return 0;
  }
}

static void cir_callee_effects_build(const CirModule *m, CirCalleeEffects *out) {
  *out = (CirCalleeEffects){0};
  if (!m || m->len < 2 || m->len >= INT_MAX) return;
  size_t hcap = 16;
  while (hcap < m->len * 2) {
    if (hcap > SIZE_MAX / 2u) return;
    hcap *= 2;
  }
  if (hcap > SIZE_MAX / sizeof(int)) return;
  int *htab = malloc(hcap * sizeof *htab);
  uint8_t *flags = calloc(m->len, 1);
  CirEffectNode *nodes = calloc(m->len, sizeof *nodes);
  CirEffectEdge *edges = NULL;
  uint32_t ne = 0, cap = 0, qhead = 0, qtail = 0;
  if (!htab || !flags || !nodes) {
    free(htab); free(flags); free(nodes);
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
  out->flags = flags;

  uint8_t *origin = NULL;
  size_t origin_cap = 0;
  for (uint32_t fi = 0; fi < m->len; fi++) {
    const CirFn *fn = m->fns[fi];
    if (!fn || !fn->internal || fn->weak || fn->noipa || fn->variadic ||
        fn->ms_abi || fn->gnu_setjmp || fn->has_alloca || !fn->len ||
        fn->next_id <= 1 || fn->next_id > 4096)
      continue;
    if (fn->next_id > origin_cap) {
      uint8_t *p = realloc(origin, fn->next_id);
      if (!p) continue;
      origin = p;
      origin_cap = fn->next_id;
    }
    memset(origin, 0, fn->next_id);
    /* Two passes for non-RPO blocks: losing an origin is conservative.
     * Only direct object addresses and private locals can prove a write
     * independent of the caller's frame. Loaded pointers remain unknown. */
    for (unsigned pass = 0; pass < 2; pass++) {
      for (size_t b = 0; b < fn->len; b++) {
        const CirBlock *bb = &fn->blocks[b];
        for (size_t k = 0; k < bb->len; k++) {
          const CirInst *i = &bb->inst[k];
          if (!i->id || i->id >= fn->next_id) continue;
          if (i->op == CIR_LOCAL)
            origin[i->id] = EFF_LOCAL;
          else if (i->op == CIR_SYMBOL && !(i->subop & CIR_SYM_FUNC))
            origin[i->id] = EFF_SYMBOL;
          else if ((i->op == CIR_PTRADD ||
                    (i->op == CIR_CAST && i->type.kind == CIR_PTR)) &&
                   i->a && i->a < fn->next_id && origin[i->a])
            origin[i->id] = origin[i->a];
        }
      }
    }

    uint8_t f = AIR_CALL_EFF_PURE | AIR_CALL_EFF_READONLY | AIR_CALL_EFF_NO_FRAME_WRITE;
    for (size_t b = 0; b < fn->len && f; b++) {
      const CirBlock *bb = &fn->blocks[b];
      for (size_t k = 0; k < bb->len && f; k++) {
        const CirInst *i = &bb->inst[k];
        if (i->type.flags & (CIR_VOLATILE | CIR_ATOMIC | CIR_SEG_MASK)) { f = 0; break; }
        switch (i->op) {
        case CIR_ASM: case CIR_INDIRECT_JUMP: case CIR_ALLOCA:
        case CIR_VLA_ALLOC: case CIR_GNU_SETJMP: case CIR_GNU_LONGJMP:
        case CIR_ATOMIC_OP: case CIR_STACK_SAVE: case CIR_STACK_RESTORE:
        case CIR_FRAME_ADDRESS: case CIR_RETURN_ADDRESS: case CIR_X64_PAUSE:
        case CIR_VA_START: case CIR_VA_COPY: case CIR_VA_END: case CIR_VA_ARG:
        case CIR_VECTOR_MOVNTDQ:
          f = 0;
          break;
        case CIR_VECTOR_MEM:
          /* Store form has no stored CirType qualifier contract. */
          if (i->b) f = 0;
          break;
        case CIR_STORE:
        case CIR_COPY:
          f = cir_effect_store(f, origin, fn->next_id, i->a);
          break;
        case CIR_OVERFLOW:
          /* Checked arithmetic also writes through its explicit out pointer. */
          f = cir_nargs(i) == 1 && cir_arg_types(i) &&
              !(cir_arg_types(i)[0].flags & (CIR_VOLATILE | CIR_ATOMIC | CIR_SEG_MASK))
              ? cir_effect_store(f, origin, fn->next_id, cir_arg(i, 0)) : 0;
          break;
        case CIR_CALL: {
          if (!i->sym || i->a || i->b || !cir_private_direct_call(i) ||
              (i->call_flags & (CIR_CALL_VARIADIC | CIR_CALL_MS_ABI | CIR_CALL_RETURNS_TWICE))) {
            f = 0; break;
          }
          int target = cir_eff_lookup(out, i->sym);
          if (target < 0 || (uint32_t)target == fi) { f = 0; break; }
          /* One reverse link per caller/callee pair. A stamp avoids both
           * fixed fanout bounds and repeated linear duplicate searches. */
          if (nodes[target].seen == fi + 1u) break;
          if (ne == cap) {
            uint32_t nc = cap ? cap * 2u : 64u;
            if (nc <= cap || sizeof *edges > SIZE_MAX / nc) { f = 0; break; }
            CirEffectEdge *p = realloc(edges, (size_t)nc * sizeof *edges);
            if (!p) { f = 0; break; }
            edges = p; cap = nc;
          }
          nodes[target].seen = fi + 1u;
          edges[ne] = (CirEffectEdge){fi, nodes[target].head};
          nodes[target].head = ++ne;
          nodes[fi].pending++;
          break;
        }
        default: break;
        }
      }
    }
    nodes[fi].flags = f;
    if (f && !nodes[fi].pending) {
      if (qtail) nodes[qtail - 1u].queue_next = fi + 1u;
      else qhead = fi + 1u;
      qtail = fi + 1u;
    }
  }
  free(origin);

  unsigned nro = 0, nframe = 0;
  while (qhead) {
    uint32_t fi = qhead - 1u;
    CirEffectNode *n = &nodes[fi];
    qhead = n->queue_next;
    if (!qhead) qtail = 0;
    uint8_t f = n->flags;
    if (f & AIR_CALL_EFF_READONLY) {
      nro++;
      /* A scalar return can encode a pointer as an integer. Only a
       * readonly void-returning function proves blanket noncapture here. */
      if (m->fns[fi]->result.kind == CIR_VOID) f |= AIR_CALL_EFF_NOCAPTURE;
    }
    if (f & AIR_CALL_EFF_NO_FRAME_WRITE) nframe++;
    flags[fi] = f;
    for (uint32_t ei = n->head; ei; ei = edges[ei - 1u].next) {
      uint32_t caller = edges[ei - 1u].caller;
      CirEffectNode *c = &nodes[caller];
      if (!c->flags) continue;
      c->flags &= n->flags;
      if (--c->pending || !c->flags) continue;
      if (qtail) nodes[qtail - 1u].queue_next = caller + 1u;
      else qhead = caller + 1u;
      qtail = caller + 1u;
    }
  }
  free(edges);
  free(nodes);

  static int eff_trace = -1;
  if (eff_trace < 0) eff_trace = getenv("AIR_EFFECT_TRACE") != NULL;
  if (eff_trace && nframe)
    fprintf(stderr, "AIR_EFFECT_TRACE readonly_callees=%u/%zu frame_readonly=%u edges=%u\n",
            nro, m->len, nframe, ne);
}
