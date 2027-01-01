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
  if (!reach || !q || !pred) {
    free(reach);
    free(q);
    free(pred);
    return false;
  }

  size_t qh = 0, qt = 0;
  reach[0] = 1;
  q[qt++] = 0;
  while (qh < qt) {
    size_t b = q[qh++];
    const CirBlock *bb = &f->blocks[b];
    const CirInst *t = &bb->inst[bb->len - 1u];
    if (t->op == CIR_JUMP || t->op == CIR_BRANCH) {
      if (t->yes >= 1 && t->yes <= nb && !reach[t->yes - 1u]) {
        reach[t->yes - 1u] = 1;
        q[qt++] = t->yes - 1u;
      }
      if (t->op == CIR_BRANCH && t->no >= 1 && t->no <= nb && !reach[t->no - 1u]) {
        reach[t->no - 1u] = 1;
        q[qt++] = t->no - 1u;
      }
    } else if (t->op == CIR_SWITCH && t->dispatch) {
      CirId fb = t->dispatch->fallback;
      if (fb >= 1 && fb <= nb && !reach[fb - 1u]) {
        reach[fb - 1u] = 1;
        q[qt++] = fb - 1u;
      }
      for (size_t c = 0; c < t->dispatch->count; c++) {
        CirId tgt = t->dispatch->cases[c].target;
        if (tgt >= 1 && tgt <= nb && !reach[tgt - 1u]) {
          reach[tgt - 1u] = 1;
          q[qt++] = tgt - 1u;
        }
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
  if (!changed && !can_merge) {
    free(reach);
    free(pred);
    return false;
  }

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
      if (!cir_cfg_merge_jump_body(f,b,next,4096)) break;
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
        cir_cfg_remap_block_targets(i,pred,false);
      }
    }
  }
  free(pred);
  return changed;
}

/* A chain id can cross only a forward unconditional jump to a block with
 * exactly one predecessor. Block order alone is never dominance. Unknown
 * control gives each block its own id. This is not a loop-carried solver. */
static void cir_spec_table_chains(const CirFn *f, uint32_t *chain) {
  bool ok = true;
  for (size_t b = 0; b < f->len && ok; b++) {
    const CirBlock *bb = &f->blocks[b];
    if (!bb->len) { ok = false; break; }
    const CirInst *t = &bb->inst[bb->len - 1u];
    if (t->op == CIR_RETURN || t->op == CIR_UNREACHABLE) continue;
    if (t->op != CIR_JUMP && t->op != CIR_BRANCH) { ok = false; break; }
    for (unsigned j = 0; j < (t->op == CIR_JUMP ? 1u : 2u); j++) {
      CirId dst = j ? t->no : t->yes;
      if (!dst || dst > f->len) { ok = false; break; }
      uint32_t *p = &chain[dst-1u];
      *p = *p ? UINT32_MAX : (uint32_t)b + 1u;
    }
  }
  for (size_t b = 0; b < f->len; b++) {
    uint32_t pred = chain[b];
    if (ok && pred && pred <= b &&
        f->blocks[pred-1u].inst[f->blocks[pred-1u].len-1u].op == CIR_JUMP)
      chain[b] = chain[pred-1u];
    else chain[b] = (uint32_t)b + 1u;
  }
}

/* With an output fact table, analyze only: the caller may replace proven
 * immutable loads, but a failed index proof never rewrites scalar IR or CFG. */
static bool cir_spec_fold_fn_mode(CirFn *f, uint8_t *index_c, uint64_t *index_val) {
  bool table_indices = index_c != NULL;
  if (!f || !f->len || !f->next_id || f->next_id > 65536) return false;
  if (table_indices && (!index_val || f->len > 1024)) return false;
  size_t n = (size_t)f->next_id + 1u;
  uint8_t *is_c = table_indices ? index_c : calloc(n, 1);
  uint64_t *val = table_indices ? index_val : calloc(n, sizeof *val);
  CirType *ty = calloc(n, sizeof *ty);
  /* Track entry-block scalar locals with a single constant store (common for
   * specialized parameter homes): 0=ineligible, 1=eligible-unwritten, 2=const, 3=invalid. */
  uint8_t *loc_st = calloc(n, 1);
  uint64_t *loc_val = calloc(n, sizeof *loc_val);
  CirType *loc_ty = calloc(n, sizeof *loc_ty);
  /* Large-table retry admits local loads only after their latest ordinary
   * store in a single-entry straight-line chain. A distinct path is unknown. */
  uint32_t *stored = table_indices ? calloc(n, sizeof *stored) : NULL;
  uint32_t *chain = table_indices ? calloc(f->len, sizeof *chain) : NULL;
  if (!is_c || !val || !ty || !loc_st || !loc_val || !loc_ty || (table_indices && (!stored || !chain))) {
    free(chain);
    free(stored);
    if (!table_indices) { free(is_c); free(val); }
    free(ty);
    free(loc_st);
    free(loc_val);
    free(loc_ty);
    return false;
  }
  if (chain) {
    memset(is_c, 0, n);
    cir_spec_table_chains(f, chain);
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
        if (i->op == CIR_FRAME_ADDRESS || (table_indices && (i->op == CIR_ASM ||
            i->op == CIR_LABEL_MARK || i->op == CIR_LABEL_ADDR || i->op == CIR_INDIRECT_JUMP ||
            cir_returns_twice(i)))) {
          memset(loc_st, 0, n);
          b = f->len;
          break;
        }
        if (i->a && i->a < n && loc_st[i->a]) {
          if (i->op == CIR_STORE) {
            if ((loc_st[i->a] != 1 && !(table_indices && loc_st[i->a] == 2)) ||
                !cir_spec_int_type(i->type)) loc_st[i->a] =
                3;
            else {
              loc_st[i->a] = 2;
              loc_val[i->a] = i->b;
              loc_ty[i->a] = i->type;
            }
          } else if (i->op != CIR_LOAD || !cir_spec_int_type(i->type)) {
            loc_st[i->a] = 3;
          }
        }
        if (i->b && i->b < n && loc_st[i->b]) loc_st[i->b] = 3;
        if (i->op == CIR_SELECT && i->yes && i->yes < n && loc_st[i->yes]) loc_st[i->yes] =
            3;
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
    if (stored) memset(stored, 0, n * sizeof *stored);
    for (size_t b = 0; b < f->len; b++) {
      CirBlock *bb = &f->blocks[b];
      for (size_t k = 0; k < bb->len; k++) {
        CirInst *i = &bb->inst[k];
        if (stored && i->op == CIR_STORE && i->a < n && loc_st[i->a] == 2) {
          stored[i->a] = chain[b];
          loc_val[i->a] = i->b;
          loc_ty[i->a] = i->type;
        }
        if (i->op == CIR_CONST && i->id && i->id < n && cir_spec_int_type(i->type)) {
          is_c[i->id] = 1;
          val[i->id] = cir_spec_norm(i->imm, i->type);
          ty[i->id] = i->type;
          continue;
        }
        if (i->op == CIR_LOAD && i->id && i->id < n && i->a < n &&
          loc_st[i->a] == 2 && (!stored || stored[i->a] == chain[b]) && cir_spec_same_int_type(i->type, loc_ty[i->a])) {
          CirId src = (CirId)loc_val[i->a];
          if (src < n && is_c[src]) {
            uint64_t res = cir_spec_norm(val[src], i->type);
            CirInst rep = {
              .loc = i->loc, .type = i->type, .id = i->id,
              .op = CIR_CONST, .imm = res, .hi = 0
            };
            if (!table_indices) *i = rep;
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
              case CIR_ADD : res = cir_spec_norm(av + bv, i->type);
              folded = true;
              break;
              case CIR_SUB : res = cir_spec_norm(av - bv, i->type);
              folded = true;
              break;
              case CIR_MUL : res = cir_spec_norm(av * bv, i->type);
              folded = true;
              break;
              case CIR_MOD:
                if (table_indices && u && bv != 0 &&
                    cir_spec_same_int_type(at, i->type) &&
                    cir_spec_same_int_type(ty[i->b], i->type)) {
                  res = cir_spec_norm(av % bv, i->type);
                  folded = true;
                }
                break;
              case CIR_AND : res = cir_spec_norm(av & bv, i->type);
              folded = true;
              break;
              case CIR_OR : res = cir_spec_norm(av | bv, i->type);
              folded = true;
              break;
              case CIR_XOR : res = cir_spec_norm(av ^ bv, i->type);
              folded = true;
              break;
              case CIR_SHL :
              if (bv < i->type.bits) {
                res = cir_spec_norm(av << bv, i->type);
                folded = true;
              }
              break;
              case CIR_SHR :
              if (bv < i->type.bits) {
                if (i->type.flags & CIR_UNSIGNED) {
                  uint64_t m = i->type.bits >= 64 ? ~0ULL : ((UINT64_C(1)
                      << i->type.bits) - 1ULL);
                  res = cir_spec_norm((av & m) >> bv, i->type);
                } else {
                  res = cir_spec_norm((uint64_t)((int64_t)av >> bv), i->type);
                }
                folded = true;
              }
              break;
              case CIR_EQ : res = (av == bv) ? 1ULL : 0ULL;
              folded = true;
              break;
              case CIR_NE : res = (av != bv) ? 1ULL : 0ULL;
              folded = true;
              break;
              case CIR_LT : res = (u ? (av < bv) : ((int64_t)av < (int64_t)bv))
                  ? 1ULL : 0ULL;
              folded = true;
              break;
              case CIR_LE : res = (u
                  ? (av <= bv) : ((int64_t)av <= (int64_t)bv)) ? 1ULL : 0ULL;
              folded = true;
              break;
              case CIR_GT : res = (u ? (av > bv) : ((int64_t)av > (int64_t)bv))
                  ? 1ULL : 0ULL;
              folded = true;
              break;
              case CIR_GE : res = (u
                  ? (av >= bv) : ((int64_t)av >= (int64_t)bv)) ? 1ULL : 0ULL;
              folded = true;
              break;
              default : break;
            }
          } else if (i->op == CIR_SELECT && i->yes < n && is_c[i->yes]) {
            CirId chosen = val[i->yes] ? i->a : i->b;
            if (chosen < n && is_c[chosen]) {
              res = cir_spec_norm(val[chosen], i->type);
              folded = true;
            }
          }
          if (folded) {
            CirInst rep = {
              .loc = i->loc, .type = i->type, .id = i->id,
              .op = CIR_CONST, .imm = res, .hi = 0
            };
            if (!table_indices) *i = rep;
            is_c[i->id] = 1;
            val[i->id] = res;
            ty[i->id] = i->type;
            changed = true;
          }
          continue;
        }
        if (table_indices) continue;
        if (i->op == CIR_BRANCH && i->a < n && is_c[i->a]) {
          CirId target = val[i->a] ? i->yes : i->no;
          CirInst rep = {
            .loc = i->loc, .type = i->type, .op = CIR_JUMP, .yes = target
          };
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
          CirInst rep = {
            .loc = i->loc, .type = i->type, .op = CIR_JUMP, .yes = target
          };
          *i = rep;
          changed = pass_changed = cfg_changed = true;
        }
      }
    }
    if (!pass_changed) break;
  }

  if (!table_indices) { free(is_c); free(val); }
  free(ty);
  free(loc_st);
  free(loc_val);
  free(loc_ty);
  free(stored);
  free(chain);
  if (cfg_changed) cir_spec_prune_cfg(f);
  return changed;
}

static bool cir_spec_fold_fn(CirFn *f) { return cir_spec_fold_fn_mode(f, NULL, NULL); }
