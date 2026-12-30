/* Bounded intra-TU constant specialization & readonly scalar data folding.
 * Runs in prepare_cir_for_air() right before cir_inline_module() so folded
 * constants and specialized clones simplify before inlining, SROA, and AIR.
 *
 * Sub-pass A: Fold non-volatile/non-atomic integer CIR_LOADs from TU-internal
 *             readonly CirData with no relocations (e.g. static const scalars
 *             and small constant tables).
 * Sub-pass B: All-callers private constant argument propagation for non-escaped
 *             internal functions (zero code-size growth).
 * Sub-pass C: Budgeted cloning of small non-escaped internal functions at call
 *             sites passing distinct integer constants to parameters that
 *             control branches, switches, selects, shifts, or divisions. */

enum {
  CIR_SPEC_MAX_PARAMS       = 16,
  CIR_SPEC_MAX_CLONE_PARAMS = 12,
  CIR_SPEC_MAX_CLONE_BLOCKS = 32,
  CIR_SPEC_MAX_CLONE_INSTS  = 256,
  CIR_SPEC_MAX_CLONE_IDS    = 512,
  CIR_SPEC_MAX_PER_FN       = 4,
  CIR_SPEC_MAX_CLONES_TU    = 8,
  CIR_SPEC_MAX_INSTS_TU     = 1024,
  CIR_SPEC_MAX_DATA_BYTES   = 64,
};

static bool cir_spec_int_type(CirType t) {
  return t.kind == CIR_INT && !(t.flags & (CIR_VOLATILE | CIR_ATOMIC | CIR_SEG_MASK)) &&
         t.bits > 0 && t.bits <= 64 && t.size > 0 && t.size <= 8;
}

static uint64_t cir_spec_norm(uint64_t v, CirType t) {
  if (t.flags & CIR_BOOL) return v != 0 ? 1ULL : 0ULL;
  if (t.bits >= 64) return v;
  uint64_t mask = (UINT64_C(1) << t.bits) - 1ULL;
  v &= mask;
  if (!(t.flags & CIR_UNSIGNED)) {
    uint64_t sign = UINT64_C(1) << (t.bits - 1u);
    if (v & sign) v |= ~mask;
  }
  return v;
}

static bool cir_spec_same_int_type(CirType a, CirType b) {
  return cir_spec_int_type(a) && cir_spec_int_type(b) &&
         a.bits == b.bits && a.size == b.size &&
         (a.flags & (CIR_UNSIGNED | CIR_BOOL)) == (b.flags & (CIR_UNSIGNED | CIR_BOOL));
}

/* Fold constant integer operations, branches, and switches inside a single
 * function in place. Preserves SSA IDs and CIR verifier invariants. */
static bool cir_spec_prune_cfg(CirFn *f) {
  if (!f || f->len < 2 || f->len > 2048 || !f->next_id) return false;
  for (size_t b = 0; b < f->len; b++) {
    const CirBlock *bb = &f->blocks[b];
    if (!bb->len) return false;
    for (size_t k = 0; k < bb->len; k++) {
      const CirInst *i = &bb->inst[k];
      if (i->op == CIR_LABEL_MARK || i->op == CIR_LABEL_ADDR ||
          i->op == CIR_INDIRECT_JUMP || cir_returns_twice(i))
        return false;
    }
  }
  size_t nb = f->len;
  uint8_t *reach = calloc(nb, 1);
  size_t *q = malloc(nb * sizeof *q);
  CirId *pred = calloc(nb + 1u, sizeof *pred);
  if (!reach || !q || !pred) { free(reach); free(q); free(pred); return false; }

  size_t qh = 0, qt = 0;
  reach[0] = 1;
  q[qt++] = 0;
  while (qh < qt) {
    size_t b = q[qh++];
    const CirBlock *bb = &f->blocks[b];
    const CirInst *t = &bb->inst[bb->len - 1u];
    if (t->op == CIR_JUMP || t->op == CIR_BRANCH) {
      if (t->yes >= 1 && t->yes <= nb && !reach[t->yes - 1u]) {
        reach[t->yes - 1u] = 1; q[qt++] = t->yes - 1u;
      }
      if (t->op == CIR_BRANCH && t->no >= 1 && t->no <= nb && !reach[t->no - 1u]) {
        reach[t->no - 1u] = 1; q[qt++] = t->no - 1u;
      }
    } else if (t->op == CIR_SWITCH && t->dispatch) {
      CirId fb = t->dispatch->fallback;
      if (fb >= 1 && fb <= nb && !reach[fb - 1u]) { reach[fb - 1u] = 1; q[qt++] = fb - 1u; }
      for (size_t c = 0; c < t->dispatch->count; c++) {
        CirId tgt = t->dispatch->cases[c].target;
        if (tgt >= 1 && tgt <= nb && !reach[tgt - 1u]) { reach[tgt - 1u] = 1; q[qt++] = tgt - 1u; }
      }
    }
  }
  free(q);

  bool changed = (qt < nb);
  for (size_t b = 0; b < nb; b++) {
    if (!reach[b]) continue;
    const CirInst *t = &f->blocks[b].inst[f->blocks[b].len - 1u];
    if (t->op == CIR_JUMP || t->op == CIR_BRANCH) pred[t->yes]++;
    if (t->op == CIR_BRANCH) pred[t->no]++;
    if (t->op == CIR_SWITCH && t->dispatch) {
      pred[t->dispatch->fallback]++;
      for (size_t c = 0; c < t->dispatch->count; c++) pred[t->dispatch->cases[c].target]++;
    }
  }
  bool can_merge = false;
  for (size_t b = 0; b < nb && !can_merge; b++) {
    if (!reach[b]) continue;
    const CirInst *t = &f->blocks[b].inst[f->blocks[b].len - 1u];
    if (t->op == CIR_JUMP && t->yes > 1 && t->yes != b + 1u &&
        reach[t->yes - 1u] && pred[t->yes] == 1)
      can_merge = true;
  }
  if (!changed && !can_merge) { free(reach); free(pred); return false; }

  for (size_t b = 0; b < nb; b++) {
    if (!reach[b]) {
      free(f->blocks[b].inst);
      f->blocks[b] = (CirBlock){0};
    }
  }
  free(reach);

  for (size_t j = 0; j < nb; j++) {
    CirBlock *b = &f->blocks[j];
    while (b->len && b->inst[b->len - 1u].op == CIR_JUMP) {
      CirId dest = b->inst[b->len - 1u].yes;
      if (dest <= 1 || dest == j + 1u || dest > nb || pred[dest] != 1) break;
      CirBlock *next = &f->blocks[dest - 1u];
      if (!next->len || b->len + next->len > 4096) break;
      size_t need = b->len - 1u + next->len;
      if (need > b->cap) {
        CirInst *buf = realloc(b->inst, 2u * need * sizeof *buf);
        if (!buf) break;
        b->inst = buf;
        b->cap = 2u * need;
      }
      memcpy(b->inst + b->len - 1u, next->inst, next->len * sizeof *b->inst);
      b->len = need;
      if (b->scope != next->scope || next->scope_mixed) {
        b->scope = (b->scope_mixed || next->scope_mixed)
                       ? 0u : cir_scope_lca(f, b->scope, next->scope);
        b->scope_mixed = 1u;
      }
      free(next->inst);
      *next = (CirBlock){0};
      pred[dest] = 0;
      changed = true;
    }
  }

  if (changed) {
    size_t n = 0;
    for (size_t j = 0; j < nb; j++) {
      if (!f->blocks[j].len) continue;
      if (n != j) f->blocks[n] = f->blocks[j];
      n++;
      pred[j + 1u] = (CirId)n;
    }
    memset(f->blocks + n, 0, (nb - n) * sizeof *f->blocks);
    f->len = n;
    for (size_t j = 0; j < n; j++) {
      CirBlock *b = &f->blocks[j];
      for (size_t k = 0; k < b->len; k++) {
        CirInst *i = &b->inst[k];
        if (i->op == CIR_JUMP || i->op == CIR_BRANCH) i->yes = pred[i->yes];
        if (i->op == CIR_BRANCH) i->no = pred[i->no];
        if (i->op == CIR_SWITCH && i->dispatch) {
          CirSwitch *sw = fe_alloc(sizeof *sw);
          *sw = *i->dispatch;
          CirSwitchCase *cs = fe_alloc(sw->count * sizeof *cs);
          sw->fallback = pred[sw->fallback];
          for (size_t c = 0; c < sw->count; c++) {
            cs[c] = sw->cases[c];
            cs[c].target = pred[cs[c].target];
          }
          sw->cases = cs;
          i->dispatch = sw;
        }
      }
    }
  }
  free(pred);
  return changed;
}

static bool cir_spec_fold_fn(CirFn *f) {
  if (!f || !f->len || !f->next_id || f->next_id > 65536) return false;
  size_t n = (size_t)f->next_id + 1u;
  uint8_t *is_c = calloc(n, 1);
  uint64_t *val = calloc(n, sizeof *val);
  CirType *ty = calloc(n, sizeof *ty);
  /* Track entry-block scalar locals with a single constant store (common for
   * specialized parameter homes): 0=ineligible, 1=eligible-unwritten, 2=const, 3=invalid. */
  uint8_t *loc_st = calloc(n, 1);
  uint64_t *loc_val = calloc(n, sizeof *loc_val);
  CirType *loc_ty = calloc(n, sizeof *loc_ty);
  if (!is_c || !val || !ty || !loc_st || !loc_val || !loc_ty) {
    free(is_c); free(val); free(ty); free(loc_st); free(loc_val); free(loc_ty);
    return false;
  }
  {
    for (size_t b = 0; b < f->len; b++) {
      const CirBlock *bb = &f->blocks[b];
      for (size_t k = 0; k < bb->len; k++) {
        const CirInst *i = &bb->inst[k];
        if (i->op == CIR_LOCAL && i->id && i->id < n &&
            (i->imm == 1 || i->imm == 2 || i->imm == 4 || i->imm == 8) &&
            !(i->subop & CIR_LOCAL_ADDR_TAKEN))
          loc_st[i->id] = 1;
      }
    }
    for (size_t b = 0; b < f->len; b++) {
      const CirBlock *bb = &f->blocks[b];
      for (size_t k = 0; k < bb->len; k++) {
        const CirInst *i = &bb->inst[k];
        if (i->op == CIR_FRAME_ADDRESS) { memset(loc_st, 0, n); b = f->len; break; }
        if (i->a && i->a < n && loc_st[i->a]) {
          if (i->op == CIR_STORE) {
            if (loc_st[i->a] != 1 || !cir_spec_int_type(i->type)) loc_st[i->a] = 3;
            else { loc_st[i->a] = 2; loc_val[i->a] = i->b; loc_ty[i->a] = i->type; }
          } else if (i->op != CIR_LOAD || !cir_spec_int_type(i->type)) {
            loc_st[i->a] = 3;
          }
        }
        if (i->b && i->b < n && loc_st[i->b]) loc_st[i->b] = 3;
        if (i->op == CIR_SELECT && i->yes && i->yes < n && loc_st[i->yes]) loc_st[i->yes] = 3;
        for (size_t a = 0; a < cir_nargs(i); a++) {
          CirId arg = cir_arg(i, a);
          if (arg && arg < n && loc_st[arg]) loc_st[arg] = 3;
        }
        const CirAsm *ca = cir_assembly(i);
        if (ca) for (size_t a = 0; a < ca->nops; a++) {
          if (ca->ops[a].address && ca->ops[a].address < n && loc_st[ca->ops[a].address])
            loc_st[ca->ops[a].address] = 3;
          if (ca->ops[a].value && ca->ops[a].value < n && loc_st[ca->ops[a].value])
            loc_st[ca->ops[a].value] = 3;
        }
      }
    }
  }

  bool changed = false, cfg_changed = false;
  for (unsigned pass = 0; pass < 2; pass++) {
  bool pass_changed = false;
  for (size_t b = 0; b < f->len; b++) {
    CirBlock *bb = &f->blocks[b];
    for (size_t k = 0; k < bb->len; k++) {
      CirInst *i = &bb->inst[k];
      if (i->op == CIR_CONST && i->id && i->id < n && cir_spec_int_type(i->type)) {
        is_c[i->id] = 1;
        val[i->id] = cir_spec_norm(i->imm, i->type);
        ty[i->id] = i->type;
        continue;
      }
      if (i->op == CIR_LOAD && i->id && i->id < n && i->a < n &&
          loc_st[i->a] == 2 && cir_spec_same_int_type(i->type, loc_ty[i->a])) {
        CirId src = (CirId)loc_val[i->a];
        if (src < n && is_c[src]) {
          uint64_t res = cir_spec_norm(val[src], i->type);
          CirInst rep = {.loc = i->loc, .type = i->type, .id = i->id,
                         .op = CIR_CONST, .imm = res, .hi = 0};
          *i = rep;
          is_c[i->id] = 1;
          val[i->id] = res;
          ty[i->id] = i->type;
          changed = pass_changed = true;
          continue;
        }
      }
      if (i->id && i->id < n && cir_spec_int_type(i->type)) {
        bool folded = false;
        uint64_t res = 0;
        if (i->op == CIR_CAST && i->a < n && is_c[i->a]) {
          res = cir_spec_norm(val[i->a], i->type);
          folded = true;
        } else if (i->op == CIR_NEG && i->a < n && is_c[i->a]) {
          res = cir_spec_norm(0ULL - val[i->a], i->type);
          folded = true;
        } else if (i->op == CIR_BNOT && i->a < n && is_c[i->a]) {
          res = cir_spec_norm(~val[i->a], i->type);
          folded = true;
        } else if (i->a < n && i->b < n && is_c[i->a] && is_c[i->b]) {
          uint64_t av = val[i->a], bv = val[i->b];
          CirType at = ty[i->a];
          bool u = (at.flags & CIR_UNSIGNED) != 0;
          switch (i->op) {
          case CIR_ADD: res = cir_spec_norm(av + bv, i->type); folded = true; break;
          case CIR_SUB: res = cir_spec_norm(av - bv, i->type); folded = true; break;
          case CIR_MUL: res = cir_spec_norm(av * bv, i->type); folded = true; break;
          case CIR_AND: res = cir_spec_norm(av & bv, i->type); folded = true; break;
          case CIR_OR:  res = cir_spec_norm(av | bv, i->type); folded = true; break;
          case CIR_XOR: res = cir_spec_norm(av ^ bv, i->type); folded = true; break;
          case CIR_SHL:
            if (bv < i->type.bits) { res = cir_spec_norm(av << bv, i->type); folded = true; }
            break;
          case CIR_SHR:
            if (bv < i->type.bits) {
              if (i->type.flags & CIR_UNSIGNED) {
                uint64_t m = i->type.bits >= 64 ? ~0ULL : ((UINT64_C(1) << i->type.bits) - 1ULL);
                res = cir_spec_norm((av & m) >> bv, i->type);
              } else {
                res = cir_spec_norm((uint64_t)((int64_t)av >> bv), i->type);
              }
              folded = true;
            }
            break;
          case CIR_EQ: res = (av == bv) ? 1ULL : 0ULL; folded = true; break;
          case CIR_NE: res = (av != bv) ? 1ULL : 0ULL; folded = true; break;
          case CIR_LT: res = (u ? (av < bv) : ((int64_t)av < (int64_t)bv)) ? 1ULL : 0ULL; folded = true; break;
          case CIR_LE: res = (u ? (av <= bv) : ((int64_t)av <= (int64_t)bv)) ? 1ULL : 0ULL; folded = true; break;
          case CIR_GT: res = (u ? (av > bv) : ((int64_t)av > (int64_t)bv)) ? 1ULL : 0ULL; folded = true; break;
          case CIR_GE: res = (u ? (av >= bv) : ((int64_t)av >= (int64_t)bv)) ? 1ULL : 0ULL; folded = true; break;
          default: break;
          }
        } else if (i->op == CIR_SELECT && i->yes < n && is_c[i->yes]) {
          CirId chosen = val[i->yes] ? i->a : i->b;
          if (chosen < n && is_c[chosen]) {
            res = cir_spec_norm(val[chosen], i->type);
            folded = true;
          }
        }
        if (folded) {
          CirInst rep = {.loc = i->loc, .type = i->type, .id = i->id,
                         .op = CIR_CONST, .imm = res, .hi = 0};
          *i = rep;
          is_c[i->id] = 1;
          val[i->id] = res;
          ty[i->id] = i->type;
          changed = true;
        }
        continue;
      }
      if (i->op == CIR_BRANCH && i->a < n && is_c[i->a]) {
        CirId target = val[i->a] ? i->yes : i->no;
        CirInst rep = {.loc = i->loc, .type = i->type, .op = CIR_JUMP, .yes = target};
        *i = rep;
        changed = pass_changed = cfg_changed = true;
      } else if (i->op == CIR_SWITCH && i->a < n && is_c[i->a] && i->dispatch) {
        const CirSwitch *sw = i->dispatch;
        uint64_t key_ord = cir_switch_order(val[i->a]);
        CirId target = sw->fallback;
        for (size_t c = 0; c < sw->count; c++) {
          uint64_t lo = cir_switch_order(sw->cases[c].key);
          if (key_ord >= lo && key_ord - lo <= sw->cases[c].span) {
            target = sw->cases[c].target;
            break;
          }
        }
        CirInst rep = {.loc = i->loc, .type = i->type, .op = CIR_JUMP, .yes = target};
        *i = rep;
        changed = pass_changed = cfg_changed = true;
      }
    }
  }
  if (!pass_changed) break;
  }

  free(is_c); free(val); free(ty); free(loc_st); free(loc_val); free(loc_ty);
  if (cfg_changed) cir_spec_prune_cfg(f);
  return changed;
}

/* Forward redundant non-volatile heap/struct field loads across unique-predecessor
 * branch edges (e.g. `if (!p->budget) return 0; --p->budget;` or `if (p->seg[r]...)`).
 * Strictly sound: requires unique predecessor dominance and zero intervening
 * stores, calls, copies, atomics, inline asm, or memory barriers. */
static bool cir_spec_inst_mem_barrier(const CirInst *i) {
  switch (i->op) {
  case CIR_STORE: case CIR_COPY: case CIR_CALL: case CIR_ASM:
  case CIR_ATOMIC_OP: case CIR_VA_START: case CIR_VA_COPY:
  case CIR_VA_END: case CIR_VA_ARG: case CIR_VECTOR_MEM: case CIR_VECTOR_MOVNTDQ:
  case CIR_GNU_SETJMP: case CIR_GNU_LONGJMP:
    return true;
  default:
    return (i->type.flags & (CIR_VOLATILE | CIR_ATOMIC)) != 0 ||
           cir_opaque_memory_barrier(i) || cir_returns_twice(i);
  }
}

static bool cir_spec_forward_dom_loads(CirFn *f) {
  if (!f || f->len < 2 || f->len > 512 || !f->next_id || f->next_id > 32768)
    return false;
  size_t nb = f->len, n = (size_t)f->next_id + 1u;
  unsigned *pred = calloc(nb + 1u, sizeof *pred);
  if (!pred) return false;
  for (size_t b = 0; b < nb; b++) {
    const CirBlock *bb = &f->blocks[b];
    if (!bb->len) { free(pred); return false; }
    for (size_t k = 0; k < bb->len; k++) {
      const CirInst *i = &bb->inst[k];
      if (i->op == CIR_LABEL_MARK || i->op == CIR_LABEL_ADDR ||
          i->op == CIR_INDIRECT_JUMP || i->op == CIR_FRAME_ADDRESS ||
          cir_returns_twice(i)) {
        free(pred);
        return false;
      }
    }
  }
  /* Verify reachability from entry block 0 so unreachable dead cycles cannot
   * falsely appear to have a unique dominating predecessor. */
  uint8_t *reach = calloc(nb, 1);
  size_t *rq = malloc(nb * sizeof *rq);
  if (!reach || !rq) { free(reach); free(rq); free(pred); return false; }
  size_t qh = 0, qt = 0;
  reach[0] = 1; rq[qt++] = 0;
  while (qh < qt) {
    size_t cur = rq[qh++];
    const CirBlock *cb = &f->blocks[cur];
    const CirInst *t = &cb->inst[cb->len - 1u];
    if (t->op == CIR_JUMP || t->op == CIR_BRANCH) {
      if (t->yes >= 1 && t->yes <= nb && !reach[t->yes - 1u]) { reach[t->yes - 1u] = 1; rq[qt++] = t->yes - 1u; }
      if (t->op == CIR_BRANCH && t->no >= 1 && t->no <= nb && !reach[t->no - 1u]) { reach[t->no - 1u] = 1; rq[qt++] = t->no - 1u; }
    } else if (t->op == CIR_SWITCH && t->dispatch) {
      CirId fb = t->dispatch->fallback;
      if (fb >= 1 && fb <= nb && !reach[fb - 1u]) { reach[fb - 1u] = 1; rq[qt++] = fb - 1u; }
      for (size_t c = 0; c < t->dispatch->count; c++) {
        CirId tgt = t->dispatch->cases[c].target;
        if (tgt >= 1 && tgt <= nb && !reach[tgt - 1u]) { reach[tgt - 1u] = 1; rq[qt++] = tgt - 1u; }
      }
    }
  }
  free(rq);
  for (size_t b = 0; b < nb; b++) {
    if (!reach[b]) { pred[b + 1u] = 0; continue; }
    const CirBlock *bb = &f->blocks[b];
    const CirInst *t = &bb->inst[bb->len - 1u];
    if (t->op == CIR_JUMP || t->op == CIR_BRANCH) {
      if (t->yes >= 1 && t->yes <= nb)
        pred[t->yes] = pred[t->yes] ? UINT_MAX : (unsigned)(b + 1u);
      if (t->op == CIR_BRANCH && t->no >= 1 && t->no <= nb)
        pred[t->no] = pred[t->no] ? UINT_MAX : (unsigned)(b + 1u);
    } else if (t->op == CIR_SWITCH && t->dispatch) {
      if (t->dispatch->fallback >= 1 && t->dispatch->fallback <= nb)
        pred[t->dispatch->fallback] = UINT_MAX;
      for (size_t c = 0; c < t->dispatch->count; c++) {
        CirId tgt = t->dispatch->cases[c].target;
        if (tgt >= 1 && tgt <= nb) pred[tgt] = UINT_MAX;
      }
    }
  }
  free(reach);
  pred[1] = 0;

  uint8_t *is_c = calloc(n, 1);
  int64_t *cval = calloc(n, sizeof *cval);
  uint8_t *loc_ro = calloc(n, 1); /* 1=entry local, 2=written once in bb1, 3=bad */
  CirId *canon_base = calloc(n, sizeof *canon_base);
  int64_t *canon_off = calloc(n, sizeof *canon_off);
  CirId *remap = calloc(n, sizeof *remap);
  if (!is_c || !cval || !loc_ro || !canon_base || !canon_off || !remap) {
    free(pred); free(is_c); free(cval); free(loc_ro);
    free(canon_base); free(canon_off); free(remap);
    return false;
  }
  for (size_t k = 0; k < f->blocks[0].len; k++) {
    const CirInst *i = &f->blocks[0].inst[k];
    if (i->op == CIR_LOCAL && i->id && i->id < n && i->imm == 8 &&
        !(i->subop & CIR_LOCAL_ADDR_TAKEN))
      loc_ro[i->id] = 1;
  }
  for (size_t b = 0; b < nb; b++) {
    const CirBlock *bb = &f->blocks[b];
    for (size_t k = 0; k < bb->len; k++) {
      const CirInst *i = &bb->inst[k];
      if (i->a && i->a < n && loc_ro[i->a]) {
        if (i->op == CIR_STORE) {
          if (b != 0 || loc_ro[i->a] != 1 || i->type.kind != CIR_PTR) loc_ro[i->a] = 3;
          else loc_ro[i->a] = 2;
        } else if (i->op != CIR_LOAD || i->type.kind != CIR_PTR ||
                   (b == 0 && loc_ro[i->a] != 2)) {
          loc_ro[i->a] = 3;
        }
      }
      if (i->b && i->b < n && loc_ro[i->b]) loc_ro[i->b] = 3;
      if (i->op == CIR_SELECT && i->yes && i->yes < n && loc_ro[i->yes]) loc_ro[i->yes] = 3;
      for (size_t a = 0; a < cir_nargs(i); a++) {
        CirId arg = cir_arg(i, a);
        if (arg && arg < n && loc_ro[arg]) loc_ro[arg] = 3;
      }
    }
  }
  typedef struct { const char *sym; uint64_t off; CirId id; } CanonSym;
  CanonSym syms[32];
  unsigned nsyms = 0;
  for (unsigned pass = 0; pass < 2; pass++)
  for (size_t b = 0; b < nb; b++) {
    const CirBlock *bb = &f->blocks[b];
    for (size_t k = 0; k < bb->len; k++) {
      const CirInst *i = &bb->inst[k];
      if (!i->id || i->id >= n) continue;
      if (i->op == CIR_CONST && cir_spec_int_type(i->type)) {
        is_c[i->id] = 1;
        cval[i->id] = (int64_t)cir_spec_norm(i->imm, i->type);
      } else if (i->op == CIR_CAST && i->a < n && is_c[i->a] && cir_spec_int_type(i->type)) {
        is_c[i->id] = 1;
        cval[i->id] = (int64_t)cir_spec_norm((uint64_t)cval[i->a], i->type);
      } else if (i->op == CIR_SYMBOL && i->sym) {
        CirId cid = 0;
        for (unsigned s = 0; s < nsyms; s++) {
          if (syms[s].off == i->sym_imm && !strcmp(syms[s].sym, i->sym)) {
            cid = syms[s].id;
            break;
          }
        }
        if (!cid && nsyms < 32) {
          cid = i->id;
          syms[nsyms++] = (CanonSym){i->sym, i->sym_imm, cid};
        }
        if (cid) {
          canon_base[i->id] = cid;
          canon_off[i->id] = 0;
        }
      } else if (i->op == CIR_LOAD && i->a < n && loc_ro[i->a] == 2 && i->type.kind == CIR_PTR) {
        canon_base[i->id] = i->a;
        canon_off[i->id] = 0;
      } else if (i->op == CIR_PTRADD && i->a < n && i->b < n && is_c[i->b] &&
                 !(i->type.flags & (CIR_VOLATILE | CIR_ATOMIC | CIR_SEG_MASK))) {
        CirId cb = canon_base[i->a] ? canon_base[i->a] : i->a;
        if (cb && !loc_ro[cb]) {
          /* Only track pointer bases that are NOT mutable stack locals. */
        }
        canon_base[i->id] = cb;
        canon_off[i->id] = canon_off[i->a] + cval[i->b];
      }
    }
  }
  /* Mark all CIR_LOCALs so we never forward direct local loads (mem2reg owns them). */
  uint8_t *is_local = calloc(n, 1);
  if (!is_local) {
    free(pred); free(is_c); free(cval); free(loc_ro);
    free(canon_base); free(canon_off); free(remap);
    return false;
  }
  for (size_t b = 0; b < nb; b++)
    for (size_t k = 0; k < f->blocks[b].len; k++)
      if (f->blocks[b].inst[k].op == CIR_LOCAL && f->blocks[b].inst[k].id < n)
        is_local[f->blocks[b].inst[k].id] = 1;

  typedef struct { CirId id, base; int64_t off; CirType ty; } DomLoad;
  bool any_fwd = false;
  for (size_t b = 1; b < nb; b++) {
    unsigned p1 = pred[b + 1u];
    if (!p1 || p1 == UINT_MAX || p1 == b + 1u) continue;
    /* Collect trailing pure loads from up to 2 unique-predecessor ancestors. */
    DomLoad avail[16];
    unsigned navail = 0;
    unsigned anc = p1;
    for (unsigned hop = 0; hop < 2 && anc >= 1 && anc <= nb; hop++) {
      const CirBlock *pb = &f->blocks[anc - 1u];
      bool blocked = false;
      for (size_t k = pb->len; k-- > 0;) {
        const CirInst *i = &pb->inst[k];
        if (cir_spec_inst_mem_barrier(i)) { blocked = true; break; }
        if (i->op == CIR_LOAD && i->id && i->id < n && i->a && i->a < n &&
            !is_local[i->a] && !(i->type.flags & (CIR_VOLATILE | CIR_ATOMIC | CIR_SEG_MASK)) &&
            (i->type.kind == CIR_INT || i->type.kind == CIR_PTR || i->type.kind == CIR_FLOAT) &&
            navail < 16) {
          CirId cb = canon_base[i->a] ? canon_base[i->a] : i->a;
          /* Only forward when base is a param/SSA pointer or read-only param home. */
          if (!is_local[cb] || loc_ro[cb] == 2) {
            avail[navail++] = (DomLoad){i->id, cb, canon_off[i->a], i->type};
          }
        }
      }
      if (blocked) break;
      unsigned next_anc = pred[anc];
      if (!next_anc || next_anc == UINT_MAX || next_anc == anc || next_anc == b + 1u) break;
      anc = next_anc;
    }
    if (!navail) continue;
    CirBlock *bb = &f->blocks[b];
    for (size_t k = 0; k < bb->len; k++) {
      const CirInst *i = &bb->inst[k];
      if (cir_spec_inst_mem_barrier(i)) break;
      if (i->op == CIR_LOAD && i->id && i->id < n && i->a && i->a < n &&
          !is_local[i->a] && !(i->type.flags & (CIR_VOLATILE | CIR_ATOMIC | CIR_SEG_MASK))) {
        CirId cb = canon_base[i->a] ? canon_base[i->a] : i->a;
        int64_t co = canon_off[i->a];
        if (!is_local[cb] || loc_ro[cb] == 2) {
          for (unsigned j = 0; j < navail; j++) {
            if (avail[j].base == cb && avail[j].off == co &&
                cir_type_identical(avail[j].ty, i->type)) {
              CirId root = avail[j].id;
              while (root < n && remap[root]) root = remap[root];
              if (root != i->id) {
                remap[i->id] = root;
                any_fwd = true;
              }
              break;
            }
          }
        }
      }
    }
  }

  if (any_fwd) {
    /* Resolve transitive remap chains, rewrite all operand refs, drop dead loads. */
    for (size_t id = 1; id < n; id++) {
      CirId r = remap[id];
      while (r && r < n && remap[r]) r = remap[r];
      remap[id] = r;
    }
    for (size_t b = 0; b < nb; b++) {
      CirBlock *bb = &f->blocks[b];
      size_t w = 0;
      for (size_t k = 0; k < bb->len; k++) {
        CirInst inst = bb->inst[k];
        if (inst.op == CIR_LOAD && inst.id && inst.id < n && remap[inst.id])
          continue;
        if (inst.a && inst.a < n && remap[inst.a]) inst.a = remap[inst.a];
        if (inst.b && inst.b < n && remap[inst.b]) inst.b = remap[inst.b];
        if (inst.op == CIR_SELECT && inst.yes && inst.yes < n && remap[inst.yes])
          inst.yes = remap[inst.yes];
        if ((inst.op == CIR_CALL || inst.op == CIR_VECTOR_BLENDV) &&
            inst.call && inst.call->nargs) {
          for (unsigned a = 0; a < inst.call->nargs; a++) {
            CirId arg = inst.call->args[a];
            if (arg && arg < n && remap[arg]) inst.call->args[a] = remap[arg];
          }
        }
        CirAsm *ca = cir_assembly(&inst);
        if (ca) for (size_t a = 0; a < ca->nops; a++) {
          if (ca->ops[a].address && ca->ops[a].address < n && remap[ca->ops[a].address])
            ca->ops[a].address = remap[ca->ops[a].address];
          if (ca->ops[a].value && ca->ops[a].value < n && remap[ca->ops[a].value])
            ca->ops[a].value = remap[ca->ops[a].value];
        }
        bb->inst[w++] = inst;
      }
      bb->len = w;
    }
  }

  free(pred); free(is_c); free(cval); free(loc_ro);
  free(canon_base); free(canon_off); free(remap); free(is_local);
  return any_fwd;
}

/* Sub-pass A: Fold non-volatile/non-atomic scalar integer CIR_LOADs from
 * TU-internal readonly CirData with no relocations (little-endian x86-64). */
static bool cir_spec_fold_readonly_data(CirModule *m, bool *touched, unsigned *nfolded_out) {
  if (!m || !m->ndata || !m->len) return false;
  size_t hcap = 16;
  while (hcap < m->ndata * 2u) hcap *= 2u;
  int *htab = malloc(hcap * sizeof *htab);
  if (!htab) return false;
  for (size_t i = 0; i < hcap; i++) htab[i] = -1;

  unsigned nelig = 0;
  for (size_t d = 0; d < m->ndata; d++) {
    const CirData *cd = &m->data[d];
    if (!cd->name || !cd->internal || !cd->readonly || cd->tls || cd->weak ||
        cd->retain || cd->section || cd->nrelocs || !cd->size ||
        cd->size > CIR_SPEC_MAX_DATA_BYTES)
      continue;
    bool aliased = false;
    for (size_t l = 0; l < m->nlinks; l++) {
      if ((m->links[l].name && !strcmp(m->links[l].name, cd->name)) ||
          (m->links[l].target && !strcmp(m->links[l].target, cd->name))) {
        aliased = true; break;
      }
    }
    if (aliased) continue;
    size_t h = (size_t)cir_name_hash(cd->name) & (hcap - 1u);
    while (htab[h] >= 0) h = (h + 1u) & (hcap - 1u);
    htab[h] = (int)d;
    nelig++;
  }
  if (!nelig) { free(htab); return false; }

  bool any = false;
  unsigned nfolded = 0;
  for (size_t fi = 0; fi < m->len; fi++) {
    CirFn *f = m->fns[fi];
    if (!f || !f->len || f->noipa || !f->next_id || f->next_id > 65536) continue;
    size_t n = (size_t)f->next_id + 1u;
    int *sym_d = malloc(n * sizeof *sym_d);
    uint64_t *sym_off = calloc(n, sizeof *sym_off);
    uint8_t *is_c = calloc(n, 1);
    uint64_t *cval = calloc(n, sizeof *cval);
    if (!sym_d || !sym_off || !is_c || !cval) {
      free(sym_d); free(sym_off); free(is_c); free(cval);
      continue;
    }
    for (size_t i = 0; i < n; i++) sym_d[i] = -1;

    bool fn_changed = false;
    for (size_t b = 0; b < f->len; b++) {
      CirBlock *bb = &f->blocks[b];
      for (size_t k = 0; k < bb->len; k++) {
        CirInst *i = &bb->inst[k];
        if (!i->id || i->id >= n) continue;
        if (i->op == CIR_CONST && cir_spec_int_type(i->type)) {
          is_c[i->id] = 1;
          cval[i->id] = cir_spec_norm(i->imm, i->type);
        } else if (i->op == CIR_CAST) {
          if (i->a < n && is_c[i->a] && cir_spec_int_type(i->type)) {
            is_c[i->id] = 1;
            cval[i->id] = cir_spec_norm(cval[i->a], i->type);
          } else if (i->a < n && sym_d[i->a] >= 0 && i->type.kind == CIR_PTR) {
            sym_d[i->id] = sym_d[i->a];
            sym_off[i->id] = sym_off[i->a];
          }
        } else if (i->op == CIR_SYMBOL && i->sym) {
          size_t h = (size_t)cir_name_hash(i->sym) & (hcap - 1u);
          while (htab[h] >= 0) {
            if (!strcmp(m->data[htab[h]].name, i->sym)) {
              const CirData *cd = &m->data[htab[h]];
              if (i->sym_imm <= cd->size) {
                sym_d[i->id] = htab[h];
                sym_off[i->id] = i->sym_imm;
              }
              break;
            }
            h = (h + 1u) & (hcap - 1u);
          }
        } else if (i->op == CIR_PTRADD && i->a < n && sym_d[i->a] >= 0 &&
                   i->b < n && is_c[i->b]) {
          const CirData *cd = &m->data[sym_d[i->a]];
          int64_t delta = (int64_t)cval[i->b];
          if (delta >= -(int64_t)cd->size && delta <= (int64_t)cd->size) {
            int64_t next_off = (int64_t)sym_off[i->a] + delta;
            if (next_off >= 0 && (uint64_t)next_off <= cd->size) {
              sym_d[i->id] = sym_d[i->a];
              sym_off[i->id] = (uint64_t)next_off;
            }
          }
        } else if (i->op == CIR_LOAD && i->a < n && sym_d[i->a] >= 0 &&
                   cir_spec_int_type(i->type)) {
          const CirData *cd = &m->data[sym_d[i->a]];
          uint64_t off = sym_off[i->a];
          unsigned sz = i->type.size;
          bool ok_w = (sz == 1 || sz == 2 || sz == 4 || sz == 8) &&
                      (i->type.bits == sz * 8u ||
                       ((i->type.flags & CIR_BOOL) && sz == 1 && i->type.bits == 1));
          if (ok_w && off <= cd->size && sz <= cd->size - off) {
            uint64_t v = 0;
            if (cd->bytes) {
              for (unsigned j = 0; j < sz; j++)
                v |= ((uint64_t)cd->bytes[off + j]) << (8u * j);
            }
            v = cir_spec_norm(v, i->type);
            CirInst rep = {.loc = i->loc, .type = i->type, .id = i->id,
                           .op = CIR_CONST, .imm = v, .hi = 0};
            *i = rep;
            is_c[i->id] = 1;
            cval[i->id] = v;
            fn_changed = true;
            nfolded++;
          }
        }
      }
    }
    free(sym_d); free(sym_off); free(is_c); free(cval);
    if (fn_changed) {
      cir_spec_fold_fn(f);
      if (touched) touched[fi] = true;
      any = true;
    }
  }
  free(htab);
  if (nfolded_out) *nfolded_out = nfolded;
  return any;
}

/* Determine which integer parameters of f control a branch, switch, select,
 * shift count, or divisor (directly or through a single-store private local). */
static uint32_t cir_spec_sensitive_params(const CirFn *f) {
  if (!f || !f->len || !f->next_id || f->next_id > CIR_SPEC_MAX_CLONE_IDS ||
      !f->nparams || f->nparams > CIR_SPEC_MAX_CLONE_PARAMS)
    return 0;
  size_t n = (size_t)f->next_id + 1u;
  uint32_t dep[CIR_SPEC_MAX_CLONE_IDS + 1] = {0};
  uint32_t loc_dep[CIR_SPEC_MAX_CLONE_IDS + 1] = {0};
  uint8_t loc_stores[CIR_SPEC_MAX_CLONE_IDS + 1] = {0};
  uint8_t loc_esc[CIR_SPEC_MAX_CLONE_IDS + 1] = {0};

  /* Pass 1: find single-store non-escaping locals holding a param value. */
  for (size_t b = 0; b < f->len; b++) {
    const CirBlock *bb = &f->blocks[b];
    for (size_t k = 0; k < bb->len; k++) {
      const CirInst *i = &bb->inst[k];
      if (i->op == CIR_PARAM && i->id && i->id < n && i->imm < f->nparams &&
          cir_spec_int_type(f->params[i->imm])) {
        dep[i->id] = 1u << (unsigned)i->imm;
      } else if (i->op == CIR_STORE && i->a < n && i->b < n) {
        if (loc_stores[i->a] < 2) loc_stores[i->a]++;
        loc_dep[i->a] = dep[i->b];
      } else if (i->op != CIR_LOAD && i->op != CIR_LOCAL) {
        if (i->a < n) loc_esc[i->a] = 1;
        if (i->b < n) loc_esc[i->b] = 1;
        size_t na = cir_nargs(i);
        for (size_t z = 0; z < na; z++) {
          CirId a = cir_arg(i, z);
          if (a < n) loc_esc[a] = 1;
        }
      }
    }
  }
  uint32_t sens = 0;
  for (size_t b = 0; b < f->len; b++) {
    const CirBlock *bb = &f->blocks[b];
    for (size_t k = 0; k < bb->len; k++) {
      const CirInst *i = &bb->inst[k];
      if (i->op == CIR_LOAD && i->id && i->id < n && i->a < n &&
          loc_stores[i->a] == 1 && !loc_esc[i->a]) {
        dep[i->id] |= loc_dep[i->a];
      } else if (i->id && i->id < n) {
        switch (i->op) {
        case CIR_CAST: case CIR_NEG: case CIR_BNOT:
          if (i->a < n) dep[i->id] |= dep[i->a];
          break;
        case CIR_ADD: case CIR_SUB: case CIR_MUL: case CIR_AND: case CIR_OR:
        case CIR_XOR: case CIR_EQ: case CIR_NE: case CIR_LT: case CIR_LE:
        case CIR_GT: case CIR_GE:
          if (i->a < n) dep[i->id] |= dep[i->a];
          if (i->b < n) dep[i->id] |= dep[i->b];
          break;
        case CIR_SHL: case CIR_SHR: case CIR_DIV: case CIR_MOD:
          if (i->b < n) sens |= dep[i->b];
          if (i->a < n) dep[i->id] |= dep[i->a];
          if (i->b < n) dep[i->id] |= dep[i->b];
          break;
        case CIR_SELECT:
          if (i->yes < n) sens |= dep[i->yes];
          if (i->a < n) dep[i->id] |= dep[i->a];
          if (i->b < n) dep[i->id] |= dep[i->b];
          break;
        default: break;
        }
      }
      if ((i->op == CIR_BRANCH || i->op == CIR_SWITCH) && i->a < n)
        sens |= dep[i->a];
    }
  }
  return sens;
}

static bool cir_spec_cloneable(const CirFn *f, unsigned *ninsts_out) {
  if (!f || !f->internal || f->weak || f->noipa || f->noinline || f->retain ||
      f->variadic || f->ms_abi || f->gnu_setjmp || f->has_alloca || f->section ||
      f->ninline_homes || !f->len || f->len > CIR_SPEC_MAX_CLONE_BLOCKS ||
      !f->next_id || f->next_id > CIR_SPEC_MAX_CLONE_IDS ||
      !f->nparams || f->nparams > CIR_SPEC_MAX_CLONE_PARAMS)
    return false;
  unsigned total = 0;
  for (size_t b = 0; b < f->len; b++) {
    total += (unsigned)f->blocks[b].len;
    if (total > CIR_SPEC_MAX_CLONE_INSTS) return false;
    for (size_t k = 0; k < f->blocks[b].len; k++) {
      switch (f->blocks[b].inst[k].op) {
      case CIR_ASM: case CIR_INDIRECT_JUMP: case CIR_LABEL_MARK:
      case CIR_LABEL_ADDR: case CIR_GNU_SETJMP: case CIR_GNU_LONGJMP:
      case CIR_VLA_ALLOC: case CIR_STACK_SAVE: case CIR_STACK_RESTORE:
      case CIR_ALLOCA: case CIR_VA_START: case CIR_VA_ARG:
      case CIR_VA_COPY: case CIR_VA_END:
        return false;
      default: break;
      }
    }
  }
  if (ninsts_out) *ninsts_out = total;
  return total > 0;
}

static bool cir_spec_name_exists(const CirModule *m, const char *name) {
  for (size_t i = 0; i < m->len; i++)
    if (!strcmp(m->fns[i]->name, name)) return true;
  for (size_t i = 0; i < m->ndata; i++)
    if (m->data[i].name && !strcmp(m->data[i].name, name)) return true;
  for (size_t i = 0; i < m->nlinks; i++)
    if (m->links[i].name && !strcmp(m->links[i].name, name)) return true;
  return false;
}

static CirFn *cir_spec_clone_fn(CirModule *m, const CirFn *src, unsigned serial,
                                uint32_t mask, const uint64_t *vals) {
  char buf[512];
  for (;; serial++) {
    int n = snprintf(buf, sizeof buf, "%s__air_spec_%u", src->name, serial);
    if (n <= 0 || (size_t)n >= sizeof buf) return NULL;
    if (!cir_spec_name_exists(m, buf)) break;
  }
  char *cname = fe_copy(buf, strlen(buf));
  CirFn *dst = cir_function(m, cname, src->result, src->params, src->nparams,
                            true, false);
  dst->loc = src->loc;
  dst->alignment = src->alignment;
  dst->lto_sig = src->lto_sig;
  dst->maybe_unused_private = true;
  dst->x64_vector_on = src->x64_vector_on;
  dst->x64_vector_off = src->x64_vector_off;
  dst->x64_isa = src->x64_isa;
  dst->source_restrict_byte_pair = src->source_restrict_byte_pair;
  dst->source_heat = src->source_heat;
  dst->inline_hint = src->inline_hint;
  dst->always_inline = src->always_inline;
  dst->has_escape_facts = src->has_escape_facts;
  if (src->param_restrict && src->nparams) {
    dst->param_restrict = fe_alloc(src->nparams * sizeof *dst->param_restrict);
    memcpy(dst->param_restrict, src->param_restrict,
           src->nparams * sizeof *dst->param_restrict);
  }
  for (size_t b = 0; b < src->len; b++) {
    cir_block(dst);
    const CirBlock *sb = &src->blocks[b];
    CirBlock *db = &dst->blocks[b];
    if (sb->len) {
      db->inst = fe_alloc(sb->len * sizeof *db->inst);
      memcpy(db->inst, sb->inst, sb->len * sizeof *db->inst);
      db->len = db->cap = sb->len;
    }
  }
  dst->next_id = src->next_id;

  /* Substitute specialized parameters with CIR_CONST and fold. */
  for (size_t b = 0; b < dst->len; b++) {
    CirBlock *db = &dst->blocks[b];
    for (size_t k = 0; k < db->len; k++) {
      CirInst *i = &db->inst[k];
      if (i->op == CIR_PARAM && i->imm < dst->nparams &&
          (mask & (1u << (unsigned)i->imm))) {
        CirInst rep = {.loc = i->loc, .type = i->type, .id = i->id,
                       .op = CIR_CONST, .imm = vals[i->imm], .hi = 0};
        *i = rep;
      }
    }
  }
  cir_spec_fold_fn(dst);
  return dst;
}

typedef struct {
  uint32_t mask;
  uint64_t vals[CIR_SPEC_MAX_CLONE_PARAMS];
  unsigned count;
  unsigned hot_weight; /* loop-depth & heat-weighted call frequency */
  const char *clone_name;
} CirSpecVariant;

static bool cir_spec_variant_matches(const CirSpecVariant *v,uint32_t mask,
                                      const uint64_t *vals,size_t nparams){
  if(v->mask!=mask)return false;
  for(size_t p=0;p<nparams;p++)
    if((mask&(1u<<(unsigned)p))&&v->vals[p]!=vals[p])return false;
  return true;
}

#include "cir_spec_depths.h"

/* Collect per-id constant map for a caller function. */
/* Folding replaces instructions in place and never moves or deletes calls.
 * Keep call order (including block numbers for heat weighting), and refresh
 * argument facts only when the caller changes. Clones have their own sites. */
typedef struct {
  CirInst *call;
  size_t block;
  int target;
  uint32_t known, forwarded;
  uint64_t vals[CIR_SPEC_MAX_PARAMS];
} CirSpecSite;

typedef struct {
  CirSpecSite *sites;
  size_t len, cap;
} CirSpecCalls;

static void cir_spec_record(CirSpecCalls *calls, CirInst *call, size_t block, int target) {
  if (calls->len == calls->cap) {
    size_t cap = calls->cap ? calls->cap * 2 : 2;
    if (cap < calls->cap || cap > SIZE_MAX / sizeof *calls->sites)
      fe_error(call->loc, "too many specialization sites");
    CirSpecSite *sites = realloc(calls->sites, cap * sizeof *sites);
    if (!sites) fe_error(call->loc, "out of memory");
    calls->sites = sites;
    calls->cap = cap;
  }
  calls->sites[calls->len++] = (CirSpecSite){.call=call, .block=block, .target=target};
}

static void cir_spec_refresh(const CirModule *m, size_t fi, CirSpecCalls *calls) {
  const CirFn *f = m->fns[fi];
  if (!calls->len) return;
  size_t n = (size_t)f->next_id + 1;
  typedef struct { const CirInst *def; uint64_t value; } Fact;
  Fact *facts = calloc(n, sizeof *facts);
  if (!facts) fe_error(f->loc, "out of memory");
  for (size_t b = 0; b < f->len; b++) {
    const CirBlock *bb = &f->blocks[b];
    for (size_t k = 0; k < bb->len; k++) {
      const CirInst *i = &bb->inst[k];
      if (!i->id || i->id >= n) continue;
      if (i->op == CIR_PARAM)
        facts[i->id].def = i;
      else if (i->op == CIR_CONST && cir_spec_int_type(i->type))
        facts[i->id] = (Fact){i, cir_spec_norm(i->imm, i->type)};
      else if (i->op == CIR_CAST && i->a < n && facts[i->a].def &&
               facts[i->a].def->op != CIR_PARAM && cir_spec_int_type(i->type))
        facts[i->id] = (Fact){i, cir_spec_norm(facts[i->a].value, i->type)};
    }
  }
  for (size_t j = 0; j < calls->len; j++) {
    CirSpecSite *site = &calls->sites[j];
    const CirFn *callee = m->fns[site->target];
    const CirId *args = cir_args(site->call);
    site->known = site->forwarded = 0;
    for (size_t p = 0; p < callee->nparams; p++) {
      if (args[p] >= n) continue;
      Fact arg = facts[args[p]];
      if (!arg.def) continue;
      if (arg.def->op == CIR_PARAM) {
        if (callee == f && arg.def->imm == p) site->forwarded |= 1u << p;
      } else if (cir_spec_same_int_type(arg.def->type, callee->params[p])) {
        site->known |= 1u << p;
        site->vals[p] = cir_spec_norm(arg.value, callee->params[p]);
      }
    }
  }
  free(facts);
}

static bool cir_spec_call_matches_fn(const CirInst *i, const CirFn *callee) {
  if (i->op != CIR_CALL || !i->sym || i->a || i->b ||
      !cir_private_direct_call(i) || cir_variadic(i) || cir_ms_abi(i))
    return false;
  if (cir_nargs(i) != callee->nparams) return false;
  const CirType *at = cir_arg_types(i);
  if (callee->nparams && !at) return false;
  for (size_t p = 0; p < callee->nparams; p++) {
    if (at[p].kind != callee->params[p].kind ||
        at[p].bits != callee->params[p].bits ||
        at[p].size != callee->params[p].size ||
        (at[p].flags & (CIR_UNSIGNED | CIR_BOOL)) !=
        (callee->params[p].flags & (CIR_UNSIGNED | CIR_BOOL)))
      return false;
  }
  return true;
}

static void cir_spec_rescan_caller(const CirModule *m, size_t fi,
                                   const int *htab, size_t hcap,
                                   const uint8_t *escaped, CirSpecCalls *calls) {
  calls->len = 0;
  const CirFn *caller = m->fns[fi];
  if (!caller || !caller->next_id) return;
  for (size_t b = 0; b < caller->len; b++) {
    CirBlock *bb = &caller->blocks[b];
    for (size_t k = 0; k < bb->len; k++) {
      CirInst *i = &bb->inst[k];
      if (i->op != CIR_CALL || !i->sym) continue;
      int idx = cir_name_index_lookup(m, htab, hcap, i->sym);
      if (idx < 0 || escaped[idx]) continue;
      if (cir_spec_call_matches_fn(i, m->fns[idx]))
        cir_spec_record(calls, i, b, idx);
    }
  }
}

/* Check if a target block (following at most 2 trivial CIR_JUMP forwarders)
 * unconditionally returns a compile-time integer constant or is unreachable.
 * Returns: 1 = const return (*val_out normalized to ret_ty), 2 = unreachable, 0 = other. */
static int cir_spec_const_ret_block(const CirFn *f, CirId blk_id, CirType ret_ty,
                                    uint64_t *val_out) {
  for (unsigned hop = 0; hop < 256; hop++) {
    if (!blk_id || blk_id > f->len) return 0;
    const CirBlock *bb = &f->blocks[blk_id - 1u];
    if (!bb->len) return 0;
    const CirInst *t = &bb->inst[bb->len - 1u];
    if (bb->len == 1 && t->op == CIR_JUMP) { blk_id = t->yes; continue; }
    if (bb->len == 1 && (t->op == CIR_UNREACHABLE || t->op == CIR_SOURCE_UNREACHABLE))
      return 2;
    if (t->op != CIR_RETURN || !t->a || bb->len > 8) return 0;
    CirId ids[8];
    uint64_t vals[8];
    unsigned n = 0;
    for (size_t k = 0; k + 1u < bb->len; k++) {
      const CirInst *i = &bb->inst[k];
      if (!i->id || !cir_spec_int_type(i->type)) return 0;
      uint64_t v = 0;
      if (i->op == CIR_CONST) {
        v = cir_spec_norm(i->imm, i->type);
      } else if (i->op == CIR_CAST || i->op == CIR_NEG || i->op == CIR_BNOT) {
        bool found = false;
        for (unsigned j = 0; j < n; j++)
          if (ids[j] == i->a) { v = vals[j]; found = true; break; }
        if (!found) return 0;
        if (i->op == CIR_NEG) v = 0ULL - v;
        else if (i->op == CIR_BNOT) v = ~v;
        v = cir_spec_norm(v, i->type);
      } else {
        return 0;
      }
      ids[n] = i->id;
      vals[n++] = v;
    }
    for (unsigned j = 0; j < n; j++) {
      if (ids[j] == t->a) {
        *val_out = cir_spec_norm(vals[j], ret_ty);
        return 1;
      }
    }
    return 0;
  }
  return 0;
}

/* Lower dense pure constant-return CIR_SWITCH statements (e.g. air_arity,
 * opcode-property tables) into compact static readonly LUT lookups so they
 * execute branchlessly and become small enough for the CIR inliner. */
static bool cir_spec_switch_to_lut(CirModule *m, bool *touched) {
  if (!m || !m->len) return false;
  bool any = false;
  unsigned serial = 0;
  for (size_t fi = 0; fi < m->len; fi++) {
    CirFn *f = m->fns[fi];
    if (!f || !f->len || f->noipa || f->len > 512 || !f->next_id ||
        f->next_id > 32768 || !cir_spec_int_type(f->result))
      continue;
    bool has_indirect = false;
    for (size_t b = 0; b < f->len && !has_indirect; b++) {
      const CirBlock *bb = &f->blocks[b];
      for (size_t k = 0; k < bb->len; k++) {
        CirOp op = bb->inst[k].op;
        if (op == CIR_LABEL_MARK || op == CIR_LABEL_ADDR ||
            op == CIR_INDIRECT_JUMP || cir_returns_twice(&bb->inst[k])) {
          has_indirect = true;
          break;
        }
      }
    }
    if (has_indirect) continue;

    bool fn_changed = false;
    for (size_t b = 0; b < f->len; b++) {
      CirBlock *bb = &f->blocks[b];
      if (!bb->len) continue;
      CirInst term = bb->inst[bb->len - 1u];
      if (term.op != CIR_SWITCH || !term.dispatch || !term.a) continue;
      const CirSwitch *sw = term.dispatch;
      if (sw->count < 8 || sw->count > 256) continue;
      uint64_t min_ord = cir_switch_order(sw->cases[0].key);
      uint64_t max_ord = cir_switch_order(sw->cases[sw->count - 1u].key) +
                         sw->cases[sw->count - 1u].span;
      if (max_ord < min_ord || max_ord - min_ord > 255u) continue;
      size_t nentries = (size_t)(max_ord - min_ord) + 1u;

      uint64_t fb_val = 0;
      int fb_kind = cir_spec_const_ret_block(f, sw->fallback, f->result, &fb_val);
      if (!fb_kind) continue;

      uint64_t table_vals[256];
      for (size_t e = 0; e < nentries; e++) table_vals[e] = fb_val;
      bool all_const = true;
      for (size_t c = 0; c < sw->count; c++) {
        uint64_t cv = 0;
        if (cir_spec_const_ret_block(f, sw->cases[c].target, f->result, &cv) != 1) {
          all_const = false;
          break;
        }
        uint64_t lo = cir_switch_order(sw->cases[c].key) - min_ord;
        uint64_t sp = sw->cases[c].span;
        if (lo >= nentries || sp >= nentries - lo) { all_const = false; break; }
        for (uint64_t d = 0; d <= sp; d++) table_vals[lo + d] = cv;
      }
      if (!all_const) continue;

      /* Find the key's defining type so we sign/zero-extend identically to CIR_SWITCH. */
      CirType key_ty = {0};
      for (size_t bk = 0; bk < f->len && !key_ty.kind; bk++) {
        const CirBlock *kb = &f->blocks[bk];
        for (size_t kk = 0; kk < kb->len; kk++) {
          if (kb->inst[kk].id == term.a) { key_ty = kb->inst[kk].type; break; }
        }
      }
      if (!cir_spec_int_type(key_ty)) continue;

      /* Pick narrowest lossless integer element type for the readonly LUT. */
      bool fits_i8 = true, fits_u8 = true, fits_i16 = true, fits_u16 = true,
           fits_i32 = true, fits_u32 = true;
      bool res_uns = (f->result.flags & CIR_UNSIGNED) != 0;
      for (size_t e = 0; e < nentries; e++) {
        uint64_t v = table_vals[e];
        int64_t sv = (int64_t)v;
        if (res_uns) {
          if (v > UINT8_MAX) fits_u8 = false;
          if (v > UINT16_MAX) fits_u16 = false;
          if (v > UINT32_MAX) fits_u32 = false;
          fits_i8 = fits_i16 = fits_i32 = false;
        } else {
          if (sv < INT8_MIN || sv > INT8_MAX) fits_i8 = false;
          if (sv < INT16_MIN || sv > INT16_MAX) fits_i16 = false;
          if (sv < INT32_MIN || sv > INT32_MAX) fits_i32 = false;
          if (sv < 0 || sv > UINT8_MAX) fits_u8 = false;
          if (sv < 0 || sv > UINT16_MAX) fits_u16 = false;
          if (sv < 0 || sv > UINT32_MAX) fits_u32 = false;
        }
      }
      CirType elem_ty;
      if (fits_u8) elem_ty = (CirType){.kind=CIR_INT,.bits=8,.size=1,.align=1,.flags=CIR_UNSIGNED};
      else if (fits_i8) elem_ty = (CirType){.kind=CIR_INT,.bits=8,.size=1,.align=1};
      else if (fits_u16) elem_ty = (CirType){.kind=CIR_INT,.bits=16,.size=2,.align=2,.flags=CIR_UNSIGNED};
      else if (fits_i16) elem_ty = (CirType){.kind=CIR_INT,.bits=16,.size=2,.align=2};
      else if (fits_u32) elem_ty = (CirType){.kind=CIR_INT,.bits=32,.size=4,.align=4,.flags=CIR_UNSIGNED};
      else if (fits_i32) elem_ty = (CirType){.kind=CIR_INT,.bits=32,.size=4,.align=4};
      else continue;

      size_t elem_sz = elem_ty.size;
      size_t nbytes = nentries * elem_sz;
      unsigned char *raw = fe_alloc(nbytes);
      for (size_t e = 0; e < nentries; e++) {
        uint64_t v = table_vals[e];
        for (size_t j = 0; j < elem_sz; j++)
          raw[e * elem_sz + j] = (unsigned char)((v >> (j * 8u)) & 0xffu);
      }
      char namebuf[64];
      snprintf(namebuf, sizeof namebuf, ".c23.cir_lut.%zu.%u", fi, serial++);
      char *lut_name = fe_copy(namebuf, strlen(namebuf));
      cir_add_data(m, (CirData){
          .name = lut_name, .size = nbytes, .align = elem_ty.align,
          .bytes = raw, .internal = true, .readonly = true,
      });

      CirType u64_ty = {.kind=CIR_INT,.bits=64,.size=8,.align=8,.flags=CIR_UNSIGNED};
      CirType i64_ty = {.kind=CIR_INT,.bits=64,.size=8,.align=8};
      CirType i32_ty = {.kind=CIR_INT,.bits=32,.size=4,.align=4};
      CirType u1_ty  = {.kind=CIR_INT,.bits=1,.size=1,.align=1,.flags=CIR_UNSIGNED|CIR_BOOL};
      CirType ptr_ty = {.kind=CIR_PTR,.bits=64,.size=8,.align=8};
      SrcLoc loc = term.loc;
      CirId fb_blk = sw->fallback;
      uint64_t min_key = sw->cases[0].key;
      uint64_t span = max_ord - min_ord;

      /* Allocate lookup block before mutating block b (cir_block may realloc f->blocks). */
      CirId cur_blk = (CirId)(b + 1u);
      CirId lut_blk = cir_block(f);
      f->blocks[b].len--; /* remove CIR_SWITCH terminator */

      CirId k64 = term.a;
      if (key_ty.bits < 64 || !(key_ty.flags & CIR_UNSIGNED)) {
        if (!(key_ty.flags & CIR_UNSIGNED) && key_ty.bits < 64)
          k64 = cir_push(f, cur_blk, (CirInst){.op=CIR_CAST,.type=i64_ty,.loc=loc,.a=k64});
        k64 = cir_push(f, cur_blk, (CirInst){.op=CIR_CAST,.type=u64_ty,.loc=loc,.a=k64});
      }
      CirId off = k64;
      if (min_key != 0) {
        CirId mk = cir_push(f, cur_blk, (CirInst){.op=CIR_CONST,.type=u64_ty,.loc=loc,.imm=min_key});
        off = cir_push(f, cur_blk, (CirInst){.op=CIR_SUB,.type=u64_ty,.loc=loc,.a=k64,.b=mk});
      }
      if (fb_kind == 2) {
        cir_push(f, cur_blk, (CirInst){.op=CIR_JUMP,.loc=loc,.yes=lut_blk});
      } else {
        CirId sp_c = cir_push(f, cur_blk, (CirInst){.op=CIR_CONST,.type=u64_ty,.loc=loc,.imm=span});
        CirId cmp = cir_push(f, cur_blk, (CirInst){.op=CIR_LE,.type=i32_ty,.loc=loc,.a=off,.b=sp_c});
        CirId cond = cir_push(f, cur_blk, (CirInst){.op=CIR_CAST,.type=u1_ty,.loc=loc,.a=cmp});
        cir_push(f, cur_blk, (CirInst){.op=CIR_BRANCH,.loc=loc,.a=cond,.yes=lut_blk,.no=fb_blk});
      }

      CirId sym = cir_push(f, lut_blk, (CirInst){.op=CIR_SYMBOL,.type=ptr_ty,.loc=loc,.sym=lut_name});
      CirId boff = cir_push(f, lut_blk, (CirInst){.op=CIR_CAST,.type=i64_ty,.loc=loc,.a=off});
      if (elem_sz > 1) {
        CirId esz = cir_push(f, lut_blk, (CirInst){.op=CIR_CONST,.type=i64_ty,.loc=loc,.imm=elem_sz});
        boff = cir_push(f, lut_blk, (CirInst){.op=CIR_MUL,.type=i64_ty,.loc=loc,.a=boff,.b=esz});
      }
      CirId ptr = cir_push(f, lut_blk, (CirInst){.op=CIR_PTRADD,.type=ptr_ty,.loc=loc,.a=sym,.b=boff});
      CirId ld = cir_push(f, lut_blk, (CirInst){.op=CIR_LOAD,.type=elem_ty,.loc=loc,.a=ptr});
      CirId rv = ld;
      if (!cir_spec_same_int_type(elem_ty, f->result))
        rv = cir_push(f, lut_blk, (CirInst){.op=CIR_CAST,.type=f->result,.loc=loc,.a=ld});
      cir_push(f, lut_blk, (CirInst){.op=CIR_RETURN,.loc=loc,.a=rv});
      fn_changed = true;
      break;
    }
    if (fn_changed) {
      cir_spec_prune_cfg(f);
      any = true;
      if (touched && fi < m->len) touched[fi] = true;
    }
  }
  return any;
}

#ifndef AIR_EXPERIMENTAL_C_OUTPUT_INLINE
#define AIR_EXPERIMENTAL_C_OUTPUT_INLINE 1
#endif
#if AIR_EXPERIMENTAL_C_OUTPUT_INLINE
static bool cir_output_inline(CirModule *, const CirSpecCalls *, size_t, bool *);
static bool cir_specialize_module(CirModule *m, bool **touched_io, const CirOptions *options) {
#else
static bool cir_specialize_module(CirModule *m, bool **touched_io) {
#endif
  if (!m || !m->len) return false;
  bool *touched = touched_io ? *touched_io : NULL;
  bool any = false;
  unsigned nfolded_data = 0, nprop_params = 0, nclones = 0, nrewritten_calls = 0;

  /* Sub-pass A: readonly internal scalar CirData folding. */
  any |= cir_spec_fold_readonly_data(m, touched, &nfolded_data);

  /* Lower dense constant-return switches (e.g. air_arity) to readonly LUTs
   * before inlining so they execute branchlessly and inline cleanly. */
  any |= cir_spec_switch_to_lut(m, touched);

  /* Fold constant branches/switches in small internal functions (e.g. endianness
   * or sizeof guards) and prune dead blocks before the inliner screens them. */
  for (size_t fi = 0; fi < m->len; fi++) {
    CirFn *f = m->fns[fi];
    if (!f || !f->internal || f->noipa || f->len < 2 || f->len > 32 ||
        !f->next_id || f->next_id > 512)
      continue;
    if (cir_spec_fold_fn(f)) {
      any = true;
      if (touched && fi < m->len) touched[fi] = true;
    }
  }

  size_t orig_len = m->len;
  if (orig_len < 2) goto trace;

  size_t hcap = 16;
  while (hcap < orig_len * 2u) hcap *= 2u;
  int *htab = malloc(hcap * sizeof *htab);
  uint8_t *escaped = calloc(orig_len, 1);
  if (!htab || !escaped) { free(htab); free(escaped); goto trace; }
  for (size_t i = 0; i < hcap; i++) htab[i] = -1;

  unsigned nelig = 0;
  for (size_t fi = 0; fi < orig_len; fi++) {
    const CirFn *f = m->fns[fi];
    if (!f || !f->name || !f->internal || f->weak || f->noipa || f->retain ||
        f->variadic || f->ms_abi || f->gnu_setjmp || f->section || !f->len ||
        !f->nparams || f->nparams > CIR_SPEC_MAX_PARAMS) {
      escaped[fi] = 1;
      continue;
    }
    cir_name_index_insert(htab,hcap,f->name,(int)fi);
    nelig++;
  }
  if (!nelig) { free(htab); free(escaped); goto trace; }

  /* Mark any private function whose address escapes or is referenced outside
   * matching private direct calls. */
  for (size_t d = 0; d < m->ndata; d++) {
    for (size_t r = 0; r < m->data[d].nrelocs; r++) {
      int idx = cir_name_index_lookup(m, htab, hcap, m->data[d].relocs[r].symbol);
      if (idx >= 0) escaped[idx] = 1;
      idx = cir_name_index_lookup(m, htab, hcap, m->data[d].relocs[r].subtract);
      if (idx >= 0) escaped[idx] = 1;
    }
  }
  for (size_t l = 0; l < m->nlinks; l++) {
    int idx = cir_name_index_lookup(m, htab, hcap, m->links[l].name);
    if (idx >= 0) escaped[idx] = 1;
    idx = cir_name_index_lookup(m, htab, hcap, m->links[l].target);
    if (idx >= 0) escaped[idx] = 1;
  }
  CirSpecCalls *calls = fe_alloc((orig_len + CIR_SPEC_MAX_CLONES_TU) * sizeof *calls);
  for (size_t fi = 0; fi < orig_len; fi++) {
    const CirFn *caller = m->fns[fi];
    if (!caller) continue;
    for (size_t b = 0; b < caller->len; b++) {
      const CirBlock *bb = &caller->blocks[b];
      for (size_t k = 0; k < bb->len; k++) {
        const CirInst *i = &bb->inst[k];
        if ((i->op == CIR_SYMBOL || i->op == CIR_TLS_ADDR) && i->sym) {
          int idx = cir_name_index_lookup(m, htab, hcap, i->sym);
          if (idx >= 0) escaped[idx] = 1;
        } else if (i->op == CIR_ASM && i->asm_data) {
          for (size_t op = 0; op < i->asm_data->nops; op++) {
            int idx = cir_name_index_lookup(m, htab, hcap, i->asm_data->ops[op].symbol);
            if (idx >= 0) escaped[idx] = 1;
          }
        } else if (i->op == CIR_CALL && i->sym) {
          int idx = cir_name_index_lookup(m, htab, hcap, i->sym);
          if (idx < 0 || escaped[idx]) continue;
          if (!cir_spec_call_matches_fn(i, m->fns[idx])) escaped[idx] = 1;
          else if (caller->next_id) cir_spec_record(&calls[fi], &bb->inst[k], b, idx);
        }
      }
    }
  }

  /* A later reference may have disqualified an earlier direct call. */
  for (size_t fi = 0; fi < orig_len; fi++) {
    CirSpecCalls *c = &calls[fi];
    size_t out = 0;
    for (size_t j = 0; j < c->len; j++) {
      if (escaped[c->sites[j].target]) continue;
      if (out != j) c->sites[out] = c->sites[j];
      out++;
    }
    c->len = out;
    cir_spec_refresh(m, fi, c);
  }

  /* Sub-pass B: All-callers constant argument propagation (up to 2 rounds). */
  uint8_t (*pstate)[CIR_SPEC_MAX_PARAMS] = calloc(orig_len, sizeof *pstate);
  uint64_t (*pval)[CIR_SPEC_MAX_PARAMS] = calloc(orig_len, sizeof *pval);
  unsigned *ncalls = calloc(orig_len, sizeof *ncalls);
  if (pstate && pval && ncalls) {
    for (unsigned round = 0; round < 2; round++) {
      memset(pstate, 0, orig_len * sizeof *pstate);
      memset(ncalls, 0, orig_len * sizeof *ncalls);
      for (size_t fi = 0; fi < orig_len; fi++) {
        for (size_t j = 0; j < calls[fi].len; j++) {
          const CirSpecSite *site = &calls[fi].sites[j];
          int idx = site->target;
          const CirFn *callee = m->fns[idx];
          if ((size_t)idx != fi) ncalls[idx]++;
          for (size_t p = 0; p < callee->nparams; p++) {
            if (!cir_spec_int_type(callee->params[p])) { pstate[idx][p] = 2; continue; }
            if (site->forwarded & (1u << p)) continue;
            if (!(site->known & (1u << p))) pstate[idx][p] = 2;
            else if (!pstate[idx][p]) {
              pstate[idx][p] = 1;
              pval[idx][p] = site->vals[p];
            } else if (pval[idx][p] != site->vals[p]) pstate[idx][p] = 2;
          }
        }
      }

      bool round_changed = false;
      for (size_t fi = 0; fi < orig_len; fi++) {
        if (escaped[fi] || !ncalls[fi]) continue;
        CirFn *f = m->fns[fi];
        uint32_t pmask = 0;
        for (size_t p = 0; p < f->nparams; p++)
          if (pstate[fi][p] == 1) pmask |= 1u << (unsigned)p;
        if (!pmask) continue;
        bool fn_ch = false;
        for (size_t b = 0; b < f->len; b++) {
          CirBlock *bb = &f->blocks[b];
          for (size_t k = 0; k < bb->len; k++) {
            CirInst *i = &bb->inst[k];
            if (i->op == CIR_PARAM && i->imm < f->nparams &&
                (pmask & (1u << (unsigned)i->imm))) {
              CirInst rep = {.loc = i->loc, .type = i->type, .id = i->id,
                             .op = CIR_CONST, .imm = pval[fi][i->imm], .hi = 0};
              *i = rep;
              fn_ch = true;
            }
          }
        }
        if (fn_ch) {
          cir_spec_fold_fn(f);
          /* Folding may prune unreachable blocks or merge/reallocate block
           * instruction arrays via cir_spec_prune_cfg(), invalidating cached
           * CirInst* pointers and block indices in calls[fi]. */
          if (calls[fi].len) {
            cir_spec_rescan_caller(m, fi, htab, hcap, escaped, &calls[fi]);
            cir_spec_refresh(m, fi, &calls[fi]);
          }
          if (touched) touched[fi] = true;
          nprop_params += (unsigned)__builtin_popcount(pmask);
          round_changed = true;
          any = true;
        }
      }
      if (!round_changed) break;
    }
  }
  free(pstate); free(pval); free(ncalls);

  /* Sub-pass C: Selective constant-argument cloning for branch-controlling
   * parameters of small non-escaped private functions. */
  uint32_t *sens = calloc(orig_len, sizeof *sens);
  unsigned *fn_insts = calloc(orig_len, sizeof *fn_insts);
  CirSpecVariant (*vars)[CIR_SPEC_MAX_PER_FN] = calloc(orig_len, sizeof *vars);
  uint8_t *nvars = calloc(orig_len, 1);
  if (sens && fn_insts && vars && nvars) {
    unsigned ncands = 0;
    for (size_t fi = 0; fi < orig_len; fi++) {
      if (escaped[fi]) continue;
      if (!cir_spec_cloneable(m->fns[fi], &fn_insts[fi])) continue;
      sens[fi] = cir_spec_sensitive_params(m->fns[fi]);
      if (sens[fi]) ncands++;
    }
    if (ncands) {
      /* Gather distinct constant-argument tuples at all call sites, weighted by
       * caller loop nesting depth and source heat so hot call paths win budget. */
      for (size_t fi = 0; fi < orig_len; fi++) {
        const CirFn *caller = m->fns[fi];
        if (!calls[fi].len || caller->source_heat == FE_HEAT_COLD) continue;
        uint8_t *bdepth = NULL;
        unsigned heat_mul = caller->source_heat == FE_HEAT_HOT ? 4u : 1u;
        for (size_t j = 0; j < calls[fi].len; j++) {
          const CirSpecSite *site = &calls[fi].sites[j];
          int idx = site->target;
          uint32_t mask = site->known & sens[idx];
          if (!mask || (size_t)idx == fi) continue;
          if (!bdepth) {
            bdepth = fe_alloc(caller->len);
            cir_spec_block_depths(caller, bdepth);
          }
          unsigned depth = bdepth[site->block];
          unsigned site_w = (1u << (depth > 3u ? 3u : depth)) * heat_mul;
          const CirFn *callee = m->fns[idx];
          const uint64_t *vals = site->vals;
          bool found = false;
          for (unsigned v = 0; v < nvars[idx]; v++) {
            if (cir_spec_variant_matches(&vars[idx][v],mask,vals,callee->nparams)) {
              vars[idx][v].count++;
              vars[idx][v].hot_weight += site_w;
              found = true; break;
            }
          }
          if (!found && nvars[idx] < CIR_SPEC_MAX_PER_FN) {
            CirSpecVariant *sv = &vars[idx][nvars[idx]++];
            sv->mask = mask;
            memcpy(sv->vals, vals, sizeof sv->vals);
            sv->count = 1;
            sv->hot_weight = site_w;
            sv->clone_name = NULL;
          }
        }
        free(bdepth);
      }

      /* Prioritize hottest call-path specializations under the per-TU budget,
       * skipping cold single-site clones of medium/large straight-line helpers
       * while crediting callees that themselves contain a loop. */
      typedef struct { size_t fi; unsigned v; unsigned score; } SpecPick;
      SpecPick picks[128];
      unsigned npicks = 0;
      for (size_t fi = 0; fi < orig_len && npicks < 128; fi++) {
        if (!nvars[fi]) continue;
        uint8_t cdepth[CIR_SPEC_MAX_CLONE_BLOCKS];
        cir_spec_block_depths(m->fns[fi], cdepth);
        unsigned callee_loop = 0;
        for (size_t cb = 0; cb < m->fns[fi]->len; cb++)
          if (cdepth[cb] > callee_loop) callee_loop = cdepth[cb];
        unsigned callee_mul = callee_loop ? 4u : 1u;
        for (unsigned v = 0; v < nvars[fi] && npicks < 128; v++) {
          unsigned hw = vars[fi][v].hot_weight * callee_mul;
          if (hw < 2u && fn_insts[fi] > 48u) continue;
          unsigned sc = hw * 64u / (fn_insts[fi] + 16u);
          if (!sc) sc = 1u;
          picks[npicks++] = (SpecPick){fi, v, sc};
        }
      }
      for (unsigned a = 0; a < npicks; a++) {
        unsigned best = a;
        for (unsigned b = a + 1; b < npicks; b++)
          if (picks[b].score > picks[best].score) best = b;
        if (best != a) { SpecPick t = picks[a]; picks[a] = picks[best]; picks[best] = t; }
      }
      unsigned cloned_insts = 0, serial = 0;
      for (unsigned pi = 0; pi < npicks && nclones < CIR_SPEC_MAX_CLONES_TU; pi++) {
        size_t fi = picks[pi].fi;
        unsigned v = picks[pi].v;
        if (cloned_insts + fn_insts[fi] > CIR_SPEC_MAX_INSTS_TU) continue;
        const CirFn *src = m->fns[fi];
        CirFn *cl = cir_spec_clone_fn(m, src, serial++, vars[fi][v].mask, vars[fi][v].vals);
        if (!cl) break;
        vars[fi][v].clone_name = cl->name;
        cloned_insts += fn_insts[fi];
        nclones++;
        any = true;
      }

      if (nclones) {
        /* Grow touched[] to cover the newly appended clones. */
        if (touched_io && *touched_io && m->len > orig_len) {
          bool *nt = realloc(*touched_io, m->len * sizeof *nt);
          if (nt) {
            for (size_t j = orig_len; j < m->len; j++) nt[j] = true;
            *touched_io = nt;
            touched = nt;
          } else {
            free(*touched_io);
            *touched_io = NULL;
            touched = NULL;
          }
        }
        /* Rewrite matching direct call sites across the module (including
         * recursive self-calls inside the newly created clones). */
        for (size_t fi = 0; fi < m->len; fi++) {
          CirFn *caller = m->fns[fi];
          if (fi >= orig_len) {
            for (size_t b = 0; b < caller->len; b++) {
              CirBlock *bb = &caller->blocks[b];
              for (size_t k = 0; k < bb->len; k++) {
                CirInst *i = &bb->inst[k];
                if (i->op != CIR_CALL || !i->sym) continue;
                int idx = cir_name_index_lookup(m, htab, hcap, i->sym);
                if (idx >= 0 && nvars[idx]) cir_spec_record(&calls[fi], i, b, idx);
              }
            }
            cir_spec_refresh(m, fi, &calls[fi]);
          }
          bool caller_ch = false;
          for (size_t j = 0; j < calls[fi].len; j++) {
            CirSpecSite *site = &calls[fi].sites[j];
            int idx = site->target;
            uint32_t mask = site->known & sens[idx];
            if (!mask) continue;
            for (unsigned v = 0; v < nvars[idx]; v++) {
              CirSpecVariant *sv = &vars[idx][v];
              if (sv->clone_name &&
                  cir_spec_variant_matches(sv, mask, site->vals, m->fns[idx]->nparams)) {
                site->call->sym = sv->clone_name;
                caller_ch = true;
                nrewritten_calls++;
                break;
              }
            }
          }
          if (caller_ch && touched && fi < m->len) touched[fi] = true;
        }
      }
    }
  }
#if AIR_EXPERIMENTAL_C_OUTPUT_INLINE
  /* Last consumer of the original direct-site index. A splice invalidates
   * the site pointers for its caller. Never revisit them for cloning. */
  const char *output_inline=getenv("AIR_C23_OUTPUT_INLINE");
  if ((output_inline?!strcmp(output_inline,"1"):air_features_test(&options->features,AIR_OPT_FEATURE_C_OUTPUT_INLINE)) &&
      options->features_valid && !options->debug_input && !options->pgo_gen_path &&
      !options->pgo_use_path && !m->kernel_image && !m->llvm_source_name)
    any |= cir_output_inline(m, calls, orig_len, touched);
#endif
  for (size_t fi = 0; fi < m->len; fi++) free(calls[fi].sites);
  free(calls);
  free(sens); free(fn_insts); free(vars); free(nvars);
  free(htab); free(escaped);

trace:
  {
    static int spec_trace = -1;
    if (spec_trace < 0) spec_trace = getenv("AIR_SPEC_TRACE") != NULL;
    if (any && spec_trace)
      fprintf(stderr, "AIR_SPEC_TRACE data=%u prop_params=%u clones=%u sites=%u\n",
              nfolded_data, nprop_params, nclones, nrewritten_calls);
  }
  return any;
}
