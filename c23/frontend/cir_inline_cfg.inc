/* Post-inline CIR branch threading for small/medium functions (<=512 blocks):
 * 1. Threads constant scalar return-slot stores into pure branch join blocks
 *    (e.g. `if (!_PyFreeList_Push(...)) dofree(obj);` -> direct jump/tailcall).
 * 2. Threads correlated zero/null-check branches (`if (p) { ... } if (p) { ... }`)
 *    across direct edges and unique-predecessor blocks without modifying `p`.
 * 3. Removes write-only non-escaping scalar locals orphaned by threading. */
typedef struct {
  CirId key;
  CirId nz_tgt;
  CirId z_tgt;
  CirId pre_store_loc; /* optional single CIR_STORE(pre_store_loc, key) at start of block */
  CirInst pre_store_inst;
  bool valid;
  bool is_loc;
} CirZeroBranch;

static bool cir_thread_extract_zero_test(const CirBlock *bb, const uint8_t *is_const,
                                         const uint64_t *cval, const uint8_t *loc_ok,
                                         size_t nids, bool require_pure,
                                         const uint8_t *outside_use,
                                         CirZeroBranch *out) {
  *out = (CirZeroBranch){0};
  if (!bb->len) return false;
  const CirInst *term = &bb->inst[bb->len - 1u];
  if (term->op != CIR_BRANCH || !term->a || term->a >= nids || !term->yes || !term->no)
  return false;
  CirId pre_loc = 0, pre_val = 0;
  CirInst pre_st = {0};
  if (require_pure) {
    if (bb->len > 10) return false;
    for (size_t k = 0; k + 1u < bb->len; k++) {
      const CirInst *i = &bb->inst[k];
      if (i->id && i->id < nids && outside_use[i->id]) return false;
      if (i->type.flags & (CIR_VOLATILE | CIR_ATOMIC | CIR_SEG_MASK)) return false;
      switch (i->op) {
        case CIR_CONST :
        break;
        case CIR_STORE :
        if (k != 0 || pre_loc || !i->a || i->a >= nids || !loc_ok[i->a] ||
            !i->b || i->b >= nids)
        return false;
        pre_loc = i->a;
        pre_val = i->b;
        pre_st = *i;
        break;
        case CIR_LOAD :
        if (!i->a || i->a >= nids || !loc_ok[i->a] || i->b) return false;
        break;
        case CIR_CAST :
        if (i->type.kind != CIR_INT && i->type.kind != CIR_PTR) return false;
        break;
        case CIR_EQ :
        case CIR_NE :
        break;
        default :
        return false;
      }
    }
  }
  CirId cur = term->a;
  bool invert = false;
  for (unsigned hop = 0; hop < 6; hop++) {
    /* Locate definition of `cur` inside `bb` (if any). */
    const CirInst *def = NULL;
    size_t def_pos = 0;
    for (size_t k = 0; k + 1u < bb->len; k++) {
      if (bb->inst[k].id == cur) {
        def = &bb->inst[k];
        def_pos = k;
        break;
      }
    }
    if (!def) {
      if (pre_loc && cur != pre_val) return false;
      out->valid = true;
      out->key = cur;
      out->is_loc = false;
      out->pre_store_loc = pre_loc;
      out->pre_store_inst = pre_st;
      out->nz_tgt = invert ? term->no : term->yes;
      out->z_tgt = invert ? term->yes : term->no;
      return true;
    }
    if (def->type.flags & (CIR_VOLATILE | CIR_ATOMIC | CIR_SEG_MASK)) return false;
    if (def->op == CIR_EQ || def->op == CIR_NE) {
      CirId other = 0;
      if (def->b < nids && is_const[def->b] && cval[def->b] == 0) other =
          def->a;
      else if (def->a < nids && is_const[def->a] && cval[def->a] == 0) other =
          def->b;
      else return false;
      if (def->op == CIR_EQ) invert = !invert;
      cur = other;
      continue;
    }
    if (def->op == CIR_CAST &&
        (def->type.kind == CIR_INT || def->type.kind == CIR_PTR) &&
        def->a && def->a < nids) {
      /* Preserve zero/non-zero equivalence: only allow same-width/widening or
       * bool-conversion casts (never narrowing integer truncations). */
      bool is_bool = (def->type.flags & CIR_BOOL) != 0;
      if (!is_bool && def->type.size < 8) {
        const CirInst *src = NULL;
        for (size_t k = 0; k < def_pos; k++)
        if (bb->inst[k].id == def->a) {
          src = &bb->inst[k];
          break;
        }
        if (!src || src->type.size > def->type.size) return false;
      }
      cur = def->a;
      continue;
    }
    if (def->op == CIR_LOAD && def->a && def->a < nids && loc_ok[def->a] && !def->b) {
      bool written_after = false;
      for (size_t k = def_pos + 1u; k + 1u < bb->len; k++) {
        if (bb->inst[k].op == CIR_STORE && bb->inst[k].a == def->a) {
          written_after = true;
          break;
        }
      }
      if (written_after) return false;
      if (pre_loc) {
        if (def->a != pre_loc) return false;
        out->valid = true;
        out->key = pre_val;
        out->is_loc = false;
        out->pre_store_loc = pre_loc;
        out->pre_store_inst = pre_st;
        out->nz_tgt = invert ? term->no : term->yes;
        out->z_tgt = invert ? term->yes : term->no;
        return true;
      }
      out->valid = true;
      out->key = def->a;
      out->is_loc = true;
      out->nz_tgt = invert ? term->no : term->yes;
      out->z_tgt = invert ? term->yes : term->no;
      return true;
    }
    if (!require_pure) {
      out->valid = true;
      out->key = cur;
      out->is_loc = false;
      out->nz_tgt = invert ? term->no : term->yes;
      out->z_tgt = invert ? term->yes : term->no;
      return true;
    }
    return false;
  }
  return false;
}

/* True if block `tb` unconditionally overwrites `loc` before any read of `loc`. */
static bool cir_thread_block_kills_loc(const CirBlock *tb, CirId loc) {
  for (size_t k = 0; k < tb->len; k++) {
    const CirInst *i = &tb->inst[k];
    if (i->op == CIR_STORE && i->a == loc) return true;
    if (i->op == CIR_LOAD && i->a == loc) return false;
  }
  return false;
}

/* Append `st` right before the terminator of block `bb`. */
static bool cir_thread_insert_before_term(CirBlock *bb, CirInst st) {
  if (!bb->len) return false;
  if (bb->len + 1u > bb->cap) {
    size_t ncap = bb->cap ? bb->cap * 2u : 8u;
    if (ncap < bb->len + 1u) ncap = bb->len + 1u;
    CirInst *p = realloc(bb->inst, ncap * sizeof *p);
    if (!p) return false;
    bb->inst = p;
    bb->cap = ncap;
  }
  bb->inst[bb->len] = bb->inst[bb->len - 1u];
  bb->inst[bb->len - 1u] = st;
  bb->len++;
  return true;
}

static bool cir_inline_thread_branches(CirFn *f) {
  if (!f || f->len < 3 || f->len > 512 || !f->next_id || f->next_id > 8192 ||
      f->has_alloca || f->gnu_setjmp)
  return false;
  for (size_t b = 0; b < f->len; b++) {
    const CirBlock *bb = &f->blocks[b];
    if (!bb->len) return false;
    for (size_t k = 0; k < bb->len; k++) {
      const CirInst *i = &bb->inst[k];
      if (i->op == CIR_LABEL_MARK || i->op == CIR_LABEL_ADDR ||
          i->op == CIR_INDIRECT_JUMP || i->op == CIR_FRAME_ADDRESS ||
          cir_returns_twice(i))
      return false;
    }
  }

  size_t nids = (size_t)f->next_id + 1u;
  uint8_t *is_const = calloc(nids, 1);
  uint64_t *cval = calloc(nids, sizeof *cval);
  uint8_t *loc_ok = calloc(nids, 1);
  uint32_t *loc_loads = calloc(nids, sizeof *loc_loads);
  uint32_t *def_blk = calloc(nids, sizeof *def_blk);
  uint8_t *outside_use = calloc(nids, 1);
  CirZeroBranch *pure_zb = calloc(512, sizeof *pure_zb);
  CirZeroBranch *any_zb = calloc(512, sizeof *any_zb);
  uint16_t *pred_cnt = calloc(512, sizeof *pred_cnt);
  uint16_t *uniq_pred = calloc(512, sizeof *uniq_pred);
  if (!is_const || !cval || !loc_ok || !loc_loads || !def_blk || !outside_use ||
      !pure_zb || !any_zb || !pred_cnt || !uniq_pred) {
    free(is_const);
    free(cval);
    free(loc_ok);
    free(loc_loads);
    free(def_blk);
    free(outside_use);
    free(pure_zb);
    free(any_zb);
    free(pred_cnt);
    free(uniq_pred);
    return false;
  }

  bool any_changed = false;

  /* 0. Copy-propagate identity / ptr-to-ptr CIR_CASTs (commonly emitted by
   *    1-return inlining) so correlated branch keys match across inlined layers. */
  {
    CirId *rep = calloc(nids, sizeof *rep);
    CirType *ty = calloc(nids, sizeof *ty);
    if (rep && ty) {
      for (size_t b = 0; b < f->len; b++) {
        const CirBlock *bb = &f->blocks[b];
        for (size_t k = 0; k < bb->len; k++) {
          const CirInst *i = &bb->inst[k];
          if (i->id && i->id < nids) ty[i->id] = i->type;
        }
      }
      bool any_rep = false;
      for (size_t b = 0; b < f->len; b++) {
        const CirBlock *bb = &f->blocks[b];
        for (size_t k = 0; k < bb->len; k++) {
          const CirInst *i = &bb->inst[k];
          if (i->op == CIR_CAST && i->id && i->id < nids && i->a && i->a < nids &&
              !(i->type.flags & (CIR_VOLATILE | CIR_ATOMIC | CIR_SEG_MASK)) &&
              !(ty[i->a].flags & (CIR_VOLATILE | CIR_ATOMIC | CIR_SEG_MASK))) {
            bool ident = (i->type.kind == CIR_PTR && ty[i->a].kind == CIR_PTR &&
                          i->type.size == ty[i->a].size) ||
            ((i->type.kind == CIR_INT || i->type.kind == CIR_FLOAT) &&
                cir_type_identical(i->type, ty[i->a]));
            if (ident) {
              CirId root = i->a;
              while (root < nids && rep[root]) root = rep[root];
              if (root != i->id) {
                rep[i->id] = root;
                any_rep = true;
              }
            }
          }
        }
      }
      if (any_rep) {
        for (size_t b = 0; b < f->len; b++) {
          CirBlock *bb = &f->blocks[b];
          size_t w = 0;
          for (size_t k = 0; k < bb->len; k++) {
            CirInst *i = &bb->inst[k];
            if (i->id && i->id < nids && rep[i->id]) continue;
            if (i->a && i->a < nids && rep[i->a]) i->a = rep[i->a];
            if (i->b && i->b < nids && rep[i->b]) i->b = rep[i->b];
            if (i->op == CIR_SELECT && i->yes && i->yes < nids && rep[i->yes])
            i->yes = rep[i->yes];
            if ((i->op == CIR_CALL || i->op == CIR_VECTOR_BLENDV || i->op == CIR_OVERFLOW) &&
                i->call && i->call->nargs) {
              bool need_clone = false;
              for (unsigned z = 0; z < i->call->nargs; z++)
              if (i->call->args[z] < nids && rep[i->call->args[z]]) {
                need_clone = true;
                break;
              }
              if (need_clone) {
                CirCall *nc = fe_alloc(sizeof *nc);
                *nc = *i->call;
                CirId *na = fe_alloc(nc->nargs * sizeof *na);
                for (unsigned z = 0; z < nc->nargs; z++) {
                  CirId a = i->call->args[z];
                  na[z] = (a < nids && rep[a]) ? rep[a] : a;
                }
                nc->args = na;
                i->call = nc;
              }
            }
            if (i->op == CIR_ASM && i->asm_data) {
              CirAsm *ca = i->asm_data;
              for (size_t z = 0; z < ca->nops; z++) {
                if (ca->ops[z].address && ca->ops[z].address < nids && rep[ca->ops[z].address])
                ca->ops[z].address = rep[ca->ops[z].address];
                if (ca->ops[z].value && ca->ops[z].value < nids && rep[ca->ops[z].value])
                ca->ops[z].value = rep[ca->ops[z].value];
              }
            }
            if (w != k) bb->inst[w] = bb->inst[k];
            w++;
          }
          bb->len = w;
        }
        any_changed = true;
      }
    }
    free(rep);
    free(ty);
  }

  for (unsigned iter = 0; iter < 5; iter++) {
    size_t nb = f->len;
    if (nb < 3 || nb > 512) break;
    memset(is_const, 0, nids);
    memset(loc_ok, 0, nids);
    memset(loc_loads, 0, nids * sizeof *loc_loads);
    memset(def_blk, 0, nids * sizeof *def_blk);
    memset(outside_use, 0, nids);
    memset(pure_zb, 0, nb * sizeof *pure_zb);
    memset(any_zb, 0, nb * sizeof *any_zb);
    memset(pred_cnt, 0, nb * sizeof *pred_cnt);
    memset(uniq_pred, 0, nb * sizeof *uniq_pred);

    for (size_t b = 0; b < nb; b++) {
      const CirBlock *bb = &f->blocks[b];
      for (size_t k = 0; k < bb->len; k++) {
        const CirInst *i = &bb->inst[k];
        if (i->id && i->id < nids) def_blk[i->id] = (uint32_t)(b + 1u);
        if (i->op == CIR_CONST && i->id && i->id < nids &&
            (i->type.kind == CIR_INT || i->type.kind == CIR_PTR) &&
            !(i->type.flags & (CIR_VOLATILE | CIR_ATOMIC | CIR_SEG_MASK)) &&
            i->type.size <= 8) {
          is_const[i->id] = 1;
          cval[i->id] = i->type.kind == CIR_INT ? cir_spec_norm(i->imm, i->type) : i->imm;
        } else if (i->op == CIR_CAST && i->id && i->id < nids && i->a && i->a < nids &&
                   is_const[i->a] &&
                   (i->type.kind == CIR_INT || i->type.kind == CIR_PTR) &&
                   !(i->type.flags & (CIR_VOLATILE | CIR_ATOMIC | CIR_SEG_MASK)) &&
                   i->type.size <= 8) {
          is_const[i->id] = 1;
          cval[i->id] = i->type.kind == CIR_INT ? cir_spec_norm(cval[i->a], i->type) : cval[i->a];
        } else if (i->op == CIR_LOCAL && i->id && i->id < nids &&
                   !(i->subop & CIR_LOCAL_ADDR_TAKEN) &&
                   (i->imm == 1 || i->imm == 2 || i->imm == 4 || i->imm == 8)) {
          loc_ok[i->id] = 1;
        }
      }
    }
    for (size_t b = 0; b < nb; b++) {
      const CirBlock *bb = &f->blocks[b];
      for (size_t k = 0; k < bb->len; k++) {
        const CirInst *i = &bb->inst[k];
        if (i->a && i->a < nids) {
          if (def_blk[i->a] && def_blk[i->a] != (uint32_t)(b + 1u)) outside_use[i->a] =
              1;
          if (loc_ok[i->a]) {
            if ((i->op == CIR_LOAD || i->op == CIR_STORE) &&
                !(i->type.flags & (CIR_VOLATILE | CIR_ATOMIC | CIR_SEG_MASK)) &&
                (i->type.kind == CIR_INT || i->type.kind == CIR_PTR) &&
                i->type.size <= 8) {
              if (i->op == CIR_LOAD) loc_loads[i->a]++;
            } else {
              loc_ok[i->a] = 0;
            }
          }
        }
        if (i->b && i->b < nids) {
          if (def_blk[i->b] && def_blk[i->b] != (uint32_t)(b + 1u)) outside_use[i->b] =
              1;
          loc_ok[i->b] = 0;
        }
        if (i->op == CIR_SELECT && i->yes && i->yes < nids) {
          if (def_blk[i->yes] && def_blk[i->yes] != (uint32_t)(b + 1u)) outside_use[i->yes] =
              1;
          loc_ok[i->yes] = 0;
        }
        for (size_t a = 0; a < cir_nargs(i); a++) {
          CirId arg = cir_arg(i, a);
          if (arg && arg < nids) {
            if (def_blk[arg] && def_blk[arg] != (uint32_t)(b + 1u)) outside_use[arg] =
                1;
            loc_ok[arg] = 0;
          }
        }
        const CirAsm *ca = cir_assembly(i);
        if (ca) for (size_t a = 0; a < ca->nops; a++) {
          if (ca->ops[a].address && ca->ops[a].address < nids) {
            outside_use[ca->ops[a].address] = 1;
            loc_ok[ca->ops[a].address] = 0;
          }
          if (ca->ops[a].value && ca->ops[a].value < nids) {
            outside_use[ca->ops[a].value] = 1;
            loc_ok[ca->ops[a].value] = 0;
          }
        }
      }
      const CirInst *t = &bb->inst[bb->len - 1u];
      if (t->op == CIR_JUMP && t->yes >= 1 && t->yes <= nb) {
        pred_cnt[t->yes - 1u]++;
        uniq_pred[t->yes - 1u] = (uint16_t)b;
      } else if (t->op == CIR_BRANCH) {
        if (t->yes >= 1 && t->yes <= nb) {
          pred_cnt[t->yes - 1u]++;
          uniq_pred[t->yes - 1u] = (uint16_t)b;
        }
        if (t->no >= 1 && t->no <= nb) {
          pred_cnt[t->no - 1u]++;
          uniq_pred[t->no - 1u] = (uint16_t)b;
        }
      } else if (t->op == CIR_SWITCH && t->dispatch) {
        if (t->dispatch->fallback >= 1 && t->dispatch->fallback <= nb)
        pred_cnt[t->dispatch->fallback - 1u] += 2;
        for (size_t c = 0; c < t->dispatch->count; c++) {
          CirId ct = t->dispatch->cases[c].target;
          if (ct >= 1 && ct <= nb) pred_cnt[ct - 1u] += 2;
        }
      }
    }

    for (size_t b = 0; b < nb; b++) {
      cir_thread_extract_zero_test(&f->blocks[b], is_const, cval, loc_ok, nids,
                                   true, outside_use, &pure_zb[b]);
      cir_thread_extract_zero_test(&f->blocks[b], is_const, cval, loc_ok, nids,
                                   false, outside_use, &any_zb[b]);
    }

    bool iter_changed = false;

    /* 1. Thread constant scalar store -> pure zero-test block (e.g. ret_slot). */
    for (size_t b = 0; b < nb; b++) {
      CirBlock *bb = &f->blocks[b];
      CirInst *t = &bb->inst[bb->len - 1u];
      if (t->op != CIR_JUMP || t->yes <= 1 || t->yes > nb) continue;
      const CirZeroBranch *zb = &pure_zb[t->yes - 1u];
      if (!zb->valid || !zb->is_loc || zb->pre_store_loc) continue;
      /* Find the last CIR_STORE to zb->key in bb (with no later store to zb->key). */
      for (size_t k = bb->len - 1u; k-- > 0;) {
        const CirInst *si = &bb->inst[k];
        if (si->op == CIR_STORE && si->a == zb->key) {
          if (si->b && si->b < nids && is_const[si->b]) {
            CirId nt = cval[si->b] ? zb->nz_tgt : zb->z_tgt;
            if (nt != t->yes) {
              t->yes = nt;
              iter_changed = true;
            }
          }
          break;
        }
      }
    }

    /* 2. Thread direct correlated branch -> pure zero-test block. */
    for (size_t b = 0; b < nb; b++) {
      if (!any_zb[b].valid) continue;
      CirBlock *bb = &f->blocks[b];
      CirInst *t = &bb->inst[bb->len - 1u];
      if (t->op != CIR_BRANCH) continue;
      const CirZeroBranch *p = &any_zb[b];
      if (p->nz_tgt > 1 && p->nz_tgt <= nb) {
        const CirZeroBranch *q = &pure_zb[p->nz_tgt - 1u];
        if (q->valid && q->key == p->key && q->is_loc == p->is_loc &&
            q->nz_tgt != p->nz_tgt && q->nz_tgt >= 1 && q->nz_tgt <= nb &&
            (!q->pre_store_loc ||
             cir_thread_block_kills_loc(&f->blocks[q->nz_tgt - 1u], q->pre_store_loc))) {
          if (t->yes == p->nz_tgt) t->yes = q->nz_tgt;
          else if (t->no == p->nz_tgt) t->no = q->nz_tgt;
          iter_changed = true;
        }
      }
      if (p->z_tgt > 1 && p->z_tgt <= nb) {
        const CirZeroBranch *q = &pure_zb[p->z_tgt - 1u];
        if (q->valid && q->key == p->key && q->is_loc == p->is_loc &&
            q->z_tgt != p->z_tgt && q->z_tgt >= 1 && q->z_tgt <= nb &&
            (!q->pre_store_loc ||
             cir_thread_block_kills_loc(&f->blocks[q->z_tgt - 1u], q->pre_store_loc))) {
          if (t->yes == p->z_tgt) t->yes = q->z_tgt;
          else if (t->no == p->z_tgt) t->no = q->z_tgt;
          iter_changed = true;
        }
      }
    }

    /* 3. Thread unique-pred block -> pure zero-test block when key unchanged in b. */
    for (size_t b = 1; b < nb; b++) {
      if (pred_cnt[b] != 1) continue;
      CirBlock *bb = &f->blocks[b];
      CirInst *t = &bb->inst[bb->len - 1u];
      if (t->op != CIR_JUMP || t->yes <= 1 || t->yes > nb) continue;
      const CirZeroBranch *q = &pure_zb[t->yes - 1u];
      if (!q->valid) continue;
      unsigned p = uniq_pred[b];
      if (p >= nb || !any_zb[p].valid) continue;
      const CirZeroBranch *pz = &any_zb[p];
      if (pz->key != q->key || pz->is_loc != q->is_loc || pz->nz_tgt == pz->z_tgt)
      continue;
      bool know_nz = (pz->nz_tgt == (CirId)(b + 1u));
      bool know_z = (pz->z_tgt == (CirId)(b + 1u));
      if (!know_nz && !know_z) continue;
      if (q->is_loc) {
        bool mutated = false;
        for (size_t k = 0; k + 1u < bb->len; k++)
        if (bb->inst[k].op == CIR_STORE && bb->inst[k].a == q->key) {
          mutated = true;
          break;
        }
        if (mutated) continue;
      }
      CirId nt = know_nz ? q->nz_tgt : q->z_tgt;
      if (nt != t->yes && nt >= 1 && nt <= nb) {
        if (q->pre_store_loc &&
            !cir_thread_block_kills_loc(&f->blocks[nt - 1u], q->pre_store_loc)) {
          if (!cir_thread_insert_before_term(bb, q->pre_store_inst)) continue;
          t = &bb->inst[bb->len - 1u];
        }
        t->yes = nt;
        iter_changed = true;
      }
    }

    if (!iter_changed) break;
    any_changed = true;
    cir_spec_prune_cfg(f);
  }

  /* 3b. Thread jumps to bare void-return blocks (`CIR_JUMP(ret_blk)` -> `CIR_RETURN`)
   *     so cold tail-position void calls (e.g. `PyObject_Free(obj); return;`)
   *     expose sibling tail calls directly to `c23_sibling_calls`. */
  if (f->result.kind == CIR_VOID) {
    bool void_threaded = false;
    for (size_t b = 0; b < f->len; b++) {
      CirBlock *bb = &f->blocks[b];
      if (bb->len < 2) continue;
      CirInst *t = &bb->inst[bb->len - 1u];
      if (t->op != CIR_JUMP || t->yes <= 1 || t->yes > f->len) continue;
      const CirBlock *tb = &f->blocks[t->yes - 1u];
      if (tb->len == 1 && tb->inst[0].op == CIR_RETURN && !tb->inst[0].a) {
        *t = (CirInst){
          .op = CIR_RETURN, .type = f->result, .loc = t->loc
        };
        void_threaded = true;
      }
    }
    if (void_threaded) {
      any_changed = true;
      cir_spec_prune_cfg(f);
    }
  }

  /* 4. Remove write-only non-escaping scalar CIR_LOCALs orphaned by threading. */
  if (any_changed) {
    memset(loc_ok, 0, nids);
    memset(loc_loads, 0, nids * sizeof *loc_loads);
    for (size_t b = 0; b < f->len; b++) {
      const CirBlock *bb = &f->blocks[b];
      for (size_t k = 0; k < bb->len; k++) {
        const CirInst *i = &bb->inst[k];
        if (i->op == CIR_LOCAL && i->id && i->id < nids &&
            !(i->subop & CIR_LOCAL_ADDR_TAKEN) &&
            (i->imm == 1 || i->imm == 2 || i->imm == 4 || i->imm == 8))
        loc_ok[i->id] = 1;
      }
    }
    for (size_t b = 0; b < f->len; b++) {
      const CirBlock *bb = &f->blocks[b];
      for (size_t k = 0; k < bb->len; k++) {
        const CirInst *i = &bb->inst[k];
        if (i->a && i->a < nids && loc_ok[i->a]) {
          if (i->op == CIR_STORE && !(i->type.flags & (CIR_VOLATILE | CIR_ATOMIC | CIR_SEG_MASK)))
          ;
          else if (i->op == CIR_LOAD)
          loc_loads[i->a]++;
          else
          loc_ok[i->a] = 0;
        }
        if (i->b && i->b < nids) loc_ok[i->b] = 0;
        if (i->op == CIR_SELECT && i->yes && i->yes < nids) loc_ok[i->yes] = 0;
        for (size_t a = 0; a < cir_nargs(i); a++) {
          CirId arg = cir_arg(i, a);
          if (arg && arg < nids) loc_ok[arg] = 0;
        }
        const CirAsm *ca = cir_assembly(i);
        if (ca) for (size_t a = 0; a < ca->nops; a++) {
          if (ca->ops[a].address && ca->ops[a].address < nids) loc_ok[ca->ops[a].address] =
              0;
          if (ca->ops[a].value && ca->ops[a].value < nids) loc_ok[ca->ops[a].value] =
              0;
        }
      }
    }
    for (size_t b = 0; b < f->len; b++) {
      CirBlock *bb = &f->blocks[b];
      size_t w = 0;
      for (size_t k = 0; k < bb->len; k++) {
        const CirInst *i = &bb->inst[k];
        if (i->op == CIR_STORE && i->a && i->a < nids && loc_ok[i->a] && !loc_loads[i->a])
        continue;
        if (i->op == CIR_LOCAL && i->id && i->id < nids && loc_ok[i->id] && !loc_loads[i->id])
        continue;
        if (w != k) bb->inst[w] = bb->inst[k];
        w++;
      }
      bb->len = w;
    }
  }

  free(is_const);
  free(cval);
  free(loc_ok);
  free(loc_loads);
  free(def_blk);
  free(outside_use);
  free(pure_zb);
  free(any_zb);
  free(pred_cnt);
  free(uniq_pred);
  return any_changed;
}

/* Remove dead CIR_SYMBOL (and pure CIR_CAST of CIR_SYMBOL) instructions left
 * behind when inlining/devirtualizing a callback helper like
 * PyStackRef_CLOSE_SPECIALIZED(ref, _PyFloat_ExactDealloc). */
static void cir_inline_dce_symbols(CirFn *f) {
  if (!f || !f->len || !f->next_id || f->next_id > CIR_INLINE_MAX_CALLER_IDS) return;
  size_t n = (size_t)f->next_id + 1u;
  uint8_t *used = calloc(n, 1);
  if (!used) return;
  for (unsigned pass = 0; pass < 2; pass++) {
    memset(used, 0, n);
    for (size_t b = 0; b < f->len; b++) {
      const CirBlock *bb = &f->blocks[b];
      for (size_t k = 0; k < bb->len; k++) {
        const CirInst *i = &bb->inst[k];
        if (i->a && i->a < n) used[i->a] = 1;
        if (i->b && i->b < n) used[i->b] = 1;
        if (i->op == CIR_SELECT && i->yes && i->yes < n) used[i->yes] = 1;
        for (size_t a = 0; a < cir_nargs(i); a++) {
          CirId arg = cir_arg(i, a);
          if (arg && arg < n) used[arg] = 1;
        }
        const CirAsm *ca = cir_assembly(i);
        if (ca) for (size_t a = 0; a < ca->nops; a++) {
          if (ca->ops[a].address && ca->ops[a].address < n) used[ca->ops[a].address] =
              1;
          if (ca->ops[a].value && ca->ops[a].value < n) used[ca->ops[a].value] =
              1;
        }
      }
    }
    bool removed = false;
    for (size_t b = 0; b < f->len; b++) {
      CirBlock *bb = &f->blocks[b];
      size_t w = 0;
      for (size_t k = 0; k < bb->len; k++) {
        const CirInst *i = &bb->inst[k];
        if (i->id && i->id < n && !used[i->id] &&
            (i->op == CIR_SYMBOL ||
             (i->op == CIR_CAST && i->type.kind == CIR_PTR &&
              !(i->type.flags & (CIR_VOLATILE | CIR_ATOMIC | CIR_SEG_MASK))))) {
          removed = true;
          continue;
        }
        if (w != k) bb->inst[w] = bb->inst[k];
        w++;
      }
      bb->len = w;
    }
    if (!removed) break;
  }
  free(used);
}

/* Coalesce forward jump chains after inlining. A block with a label,
   its address taken, or another incoming edge must remain an entry. */
static void cir_join_forward(CirFn *f, unsigned *order) {
  if (f->has_alloca) return;
  unsigned *pred = calloc(f->len + 1, sizeof *pred);
  if (!pred) return;
  for (size_t j = 0; j < f->len; j++) {
    const CirBlock *b = &f->blocks[j];
    for (size_t k = 0; k < b->len; k++) {
      const CirInst *i = b->inst + k;
      if (i->op == CIR_LABEL_MARK) pred[j + 1] += 2;
      if (i->op == CIR_LABEL_ADDR) pred[i->yes] += 2;
      if (cir_returns_twice(i)) {
        free(pred);
        return;
      }
    }
    const CirInst *t = &b->inst[b->len - 1];
    if (t->op == CIR_JUMP || t->op == CIR_BRANCH) pred[t->yes]++;
    if (t->op == CIR_BRANCH) pred[t->no]++;
    if (t->op == CIR_SWITCH) {
      pred[t->dispatch->fallback]++;
      for (size_t c = 0; c < t->dispatch->count; c++) pred[t->dispatch->cases[c].target]++;
    }
  }
  bool changed = false;
  for (size_t j = 0; j < f->len; j++) {
    CirBlock *b = &f->blocks[j];
    while (b->len && b->inst[b->len - 1].op == CIR_JUMP) {
      CirId dest = b->inst[b->len - 1].yes;
      if (dest <= j + 1 || pred[dest] != 1) break;
      CirBlock *next = &f->blocks[dest - 1];
      if (!cir_cfg_merge_jump_body(f,b,next,CIR_INLINE_MAX_CALLER_INSTS)) break;
      changed = true;
    }
  }
  if (changed || order) {
    /* Only surviving blocks have incoming references. Reuse the counts
       as a one-based renumbering map and copy immutable switch tables. */
    size_t n = 0;
    CirBlock *sorted = order ? malloc(f->len * sizeof *sorted) : NULL;
    CirBlock *dest = sorted ? sorted : f->blocks;
    for (size_t j = 0; j < f->len; j = sorted ? order[j] : j + 1) {
      if (!f->blocks[j].len) continue;
      dest[n++] = f->blocks[j];
      pred[j + 1] = (CirId)n;
    }
    if (sorted) {
      memcpy(f->blocks, sorted, n * sizeof *sorted);
      free(sorted);
    }
    memset(f->blocks + n, 0, (f->len - n) * sizeof *f->blocks);
    f->len = n;
    for (size_t j = 0; j < n; j++) {
      CirBlock *b = &f->blocks[j];
      for (size_t k = 0; k < b->len; k++) {
        CirInst *i = &b->inst[k];
        cir_cfg_remap_block_targets(i,pred,true);
      }
    }
  }
  free(pred);
}
