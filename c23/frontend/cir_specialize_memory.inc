/* Forward redundant non-volatile heap/struct field loads across unique-predecessor
 * branch edges (e.g. `if (!p->budget) return 0; --p->budget;` or `if (p->seg[r]...)`).
 * Strictly sound: requires unique predecessor dominance and zero intervening
 * stores, calls, copies, atomics, inline asm, or memory barriers. */
static bool cir_spec_inst_mem_barrier(const CirInst *i) {
  switch (i->op) {
    case CIR_STORE : case CIR_COPY : case CIR_CALL : case CIR_ASM :
    case CIR_ATOMIC_OP : case CIR_VA_START : case CIR_VA_COPY :
    case CIR_VA_END : case CIR_VA_ARG : case CIR_VECTOR_MEM : case CIR_VECTOR_MOVNTDQ :
    case CIR_GNU_SETJMP : case CIR_GNU_LONGJMP :
    return true;
    default :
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
    if (!bb->len) {
      free(pred);
      return false;
    }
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
  if (!reach || !rq) {
    free(reach);
    free(rq);
    free(pred);
    return false;
  }
  size_t qh = 0, qt = 0;
  reach[0] = 1;
  rq[qt++] = 0;
  while (qh < qt) {
    size_t cur = rq[qh++];
    const CirBlock *cb = &f->blocks[cur];
    const CirInst *t = &cb->inst[cb->len - 1u];
    if (t->op == CIR_JUMP || t->op == CIR_BRANCH) {
      if (t->yes >= 1 && t->yes <= nb && !reach[t->yes - 1u]) {
        reach[t->yes - 1u] = 1;
        rq[qt++] = t->yes - 1u;
      }
      if (t->op == CIR_BRANCH && t->no >= 1 && t->no <= nb && !reach[t->no - 1u]) {
        reach[t->no - 1u] = 1;
        rq[qt++] = t->no - 1u;
      }
    } else if (t->op == CIR_SWITCH && t->dispatch) {
      CirId fb = t->dispatch->fallback;
      if (fb >= 1 && fb <= nb && !reach[fb - 1u]) {
        reach[fb - 1u] = 1;
        rq[qt++] = fb - 1u;
      }
      for (size_t c = 0; c < t->dispatch->count; c++) {
        CirId tgt = t->dispatch->cases[c].target;
        if (tgt >= 1 && tgt <= nb && !reach[tgt - 1u]) {
          reach[tgt - 1u] = 1;
          rq[qt++] = tgt - 1u;
        }
      }
    }
  }
  free(rq);
  for (size_t b = 0; b < nb; b++) {
    if (!reach[b]) {
      pred[b + 1u] = 0;
      continue;
    }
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
    free(pred);
    free(is_c);
    free(cval);
    free(loc_ro);
    free(canon_base);
    free(canon_off);
    free(remap);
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
          if (b != 0 || loc_ro[i->a] != 1 || i->type.kind != CIR_PTR) loc_ro[i->a] =
              3;
          else loc_ro[i->a] = 2;
        } else if (i->op != CIR_LOAD || i->type.kind != CIR_PTR ||
                   (b == 0 && loc_ro[i->a] != 2)) {
          loc_ro[i->a] = 3;
        }
      }
      if (i->b && i->b < n && loc_ro[i->b]) loc_ro[i->b] = 3;
      if (i->op == CIR_SELECT && i->yes && i->yes < n && loc_ro[i->yes]) loc_ro[i->yes] =
          3;
      for (size_t a = 0; a < cir_nargs(i); a++) {
        CirId arg = cir_arg(i, a);
        if (arg && arg < n && loc_ro[arg]) loc_ro[arg] = 3;
      }
    }
  }
  typedef struct {
    const char *sym;
    uint64_t off;
    CirId id;
  } CanonSym;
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
    free(pred);
    free(is_c);
    free(cval);
    free(loc_ro);
    free(canon_base);
    free(canon_off);
    free(remap);
    return false;
  }
  for (size_t b = 0; b < nb; b++)
  for (size_t k = 0; k < f->blocks[b].len; k++)
  if (f->blocks[b].inst[k].op == CIR_LOCAL && f->blocks[b].inst[k].id < n)
  is_local[f->blocks[b].inst[k].id] = 1;

  typedef struct {
    CirId id, base;
    int64_t off;
    CirType ty;
  } DomLoad;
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
        if (cir_spec_inst_mem_barrier(i)) {
          blocked = true;
          break;
        }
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

  free(pred);
  free(is_c);
  free(cval);
  free(loc_ro);
  free(canon_base);
  free(canon_off);
  free(remap);
  free(is_local);
  return any_fwd;
}

/* Sub-pass A: Fold non-volatile/non-atomic scalar integer CIR_LOADs from
 * TU-internal readonly CirData with no relocations (little-endian x86-64). */
static bool cir_spec_fold_readonly_data(CirModule *m, bool *touched, unsigned *nfolded_out) {
  if (!m || !m->ndata || !m->len || m->ndata >= INT_MAX ||
      m->ndata > SIZE_MAX / (4u * sizeof(int))) return false;
  size_t hcap = 16;
  while (hcap < m->ndata * 2u) hcap *= 2u;
  int *htab = malloc(hcap * sizeof *htab);
  if (!htab) return false;
  for (size_t i = 0; i < hcap; i++) htab[i] = -1;

  unsigned nelig = 0;
  size_t large_alias_budget = 4096;
  for (size_t d = 0; d < m->ndata; d++) {
    const CirData *cd = &m->data[d];
    if (!cd->name || !cd->internal || !cd->readonly || cd->tls || cd->weak ||
        cd->retain || cd->section || cd->nrelocs || !cd->size ||
        (cd->size > CIR_SPEC_SMALL_DATA_BYTES && (!cd->array_object || cd->size > INT64_MAX)))
    continue;
    /* The old small-object policy is unchanged. Bound newly admitted
     * object/link comparisons even in alias-heavy generated modules. */
    if (cd->size > CIR_SPEC_SMALL_DATA_BYTES) {
      if (m->nlinks > large_alias_budget) continue;
      large_alias_budget -= m->nlinks;
    }
    bool aliased = false;
    for (size_t l = 0; l < m->nlinks; l++) {
      if ((m->links[l].name && !strcmp(m->links[l].name, cd->name)) ||
          (m->links[l].target && !strcmp(m->links[l].target, cd->name))) {
        aliased = true;
        break;
      }
    }
    if (aliased) continue;
    size_t h = (size_t)cir_name_hash(cd->name) &(hcap - 1u);
    while (htab[h] >= 0) h = (h + 1u) &(hcap - 1u);
    htab[h] = (int)d;
    nelig++;
  }
  if (!nelig) {
    free(htab);
    return false;
  }

  bool any = false;
  unsigned nfolded = 0;
  size_t retry_budget = 262144; /* cumulative values+instructions admitted per TU */
  for (size_t fi = 0; fi < m->len; fi++) {
    CirFn *f = m->fns[fi];
    if (!f || !f->len || f->noipa || !f->next_id || f->next_id > 65536) continue;
    size_t n = (size_t)f->next_id + 1u;
    int *sym_d = malloc(n * sizeof *sym_d);
    uint64_t *sym_off = calloc(n, sizeof *sym_off);
    uint8_t *is_c = calloc(n, 1);
    uint64_t *cval = calloc(n, sizeof *cval);
    if (!sym_d || !sym_off || !is_c || !cval) {
      free(sym_d);
      free(sym_off);
      free(is_c);
      free(cval);
      continue;
    }
    /* sym_d=-2 marks an unproved large-table address only for admission to
     * the bounded retry; it is never sufficient to fold a load. */
    bool fn_changed = false, retried = false;
again:
    for (size_t i = 0; i < n; i++) sym_d[i] = -1;
    bool unresolved_large = false;
    for (size_t b = 0; b < f->len; b++) {
      CirBlock *bb = &f->blocks[b];
      for (size_t k = 0; k < bb->len; k++) {
        CirInst *i = &bb->inst[k];
        if (!i->id || i->id >= n) continue;
        if (i->op == CIR_CONST && cir_spec_int_type(i->type)) {
          is_c[i->id] = 1;
          cval[i->id] = cir_spec_norm(i->imm, i->type);
        } else if ((i->op == CIR_PTRADD || i->op == CIR_CAST) && i->a < n &&
                   sym_d[i->a] == -2 && i->type.kind == CIR_PTR) {
          sym_d[i->id] = -2;
        } else if (i->op == CIR_CAST) {
          if (i->a < n && is_c[i->a] && cir_spec_int_type(i->type)) {
            is_c[i->id] = 1;
            cval[i->id] = cir_spec_norm(cval[i->a], i->type);
          } else if (i->a < n && sym_d[i->a] >= 0 && i->type.kind == CIR_PTR &&
                     !(i->type.flags & CIR_SEG_MASK)) {
            sym_d[i->id] = sym_d[i->a];
            sym_off[i->id] = sym_off[i->a];
          }
        } else if (i->op == CIR_SYMBOL && i->sym && !(i->subop & CIR_SYM_FUNC) &&
                   i->type.kind == CIR_PTR && !(i->type.flags & CIR_SEG_MASK)) {
          size_t h = (size_t)cir_name_hash(i->sym) &(hcap - 1u);
          while (htab[h] >= 0) {
            if (!strcmp(m->data[htab[h]].name, i->sym)) {
              const CirData *cd = &m->data[htab[h]];
              if (i->sym_imm <= cd->size) {
                sym_d[i->id] = htab[h];
                sym_off[i->id] = i->sym_imm;
              }
              break;
            }
            h = (h + 1u) &(hcap - 1u);
          }
        } else if (i->op == CIR_PTRADD && i->a < n && sym_d[i->a] >= 0 && i->b < n &&
                   i->type.kind == CIR_PTR && !(i->type.flags & CIR_SEG_MASK)) {
          const CirData *cd = &m->data[sym_d[i->a]];
          if (!is_c[i->b]) {
            if (cd->size > CIR_SPEC_SMALL_DATA_BYTES) sym_d[i->id] = -2;
            continue;
          }
          uint64_t delta = cval[i->b], off = sym_off[i->a];
          /* Signed byte displacement, checked before unsigned addition. This
           * also handles INT64_MIN without negating a signed integer. */
          if ((delta >> 63) ? (UINT64_C(0) - delta <= off) : (delta <= cd->size - off)) {
            sym_d[i->id] = sym_d[i->a];
            sym_off[i->id] = off + delta;
          }
        } else if (i->op == CIR_LOAD && i->a < n && sym_d[i->a] == -2 && cir_spec_int_type(i->type)) {
          unresolved_large = true;
        } else if (i->op == CIR_LOAD && i->a < n && sym_d[i->a] >= 0 &&
                   cir_spec_int_type(i->type)) {
          const CirData *cd = &m->data[sym_d[i->a]];
          uint64_t off = sym_off[i->a];
          unsigned sz = i->type.size;
          bool ok_w = (sz == 1 || sz == 2 || sz == 4 || sz == 8) &&
          (i->type.bits == sz * 8u ||
              ((i->type.flags & CIR_BOOL) && sz == 1 && i->type.bits == 1));
          if (cd->size > CIR_SPEC_SMALL_DATA_BYTES &&
              (!i->type.align || cd->align < i->type.align || cd->align % i->type.align || off % i->type.align)) ok_w = false;
          if (ok_w && off <= cd->size && sz <= cd->size - off) {
            uint64_t v = 0;
            if (cd->bytes) {
              for (unsigned j = 0; j < sz; j++)
              v |= ((uint64_t)cd->bytes[off + j]) << (8u * j);
            }
            if (cd->size > CIR_SPEC_SMALL_DATA_BYTES && (i->type.flags & CIR_BOOL) && v > 1) continue;
            v = cir_spec_norm(v, i->type);
            CirInst rep = {
              .loc = i->loc, .type = i->type, .id = i->id,
              .op = CIR_CONST, .imm = v, .hi = 0
            };
            *i = rep;
            is_c[i->id] = 1;
            cval[i->id] = v;
            fn_changed = true;
            nfolded++;
          }
        }
      }
    }
    /* Retry this function only if a real large readonly base had an
     * unresolved subscript. The existing constant evaluator owns the
     * arithmetic/local proof. Never build an image of the table. */
    if (unresolved_large && !retried && f->len <= 1024 && n <= retry_budget) {
      size_t charge = n;
      for (size_t b = 0; b < f->len; b++) {
        if (f->blocks[b].len > retry_budget - charge) { charge = retry_budget + 1; break; }
        charge += f->blocks[b].len;
      }
      if (charge <= retry_budget) {
        retry_budget -= charge;
        retried = true;
        if (cir_spec_fold_fn_mode(f, is_c, cval)) goto again;
      }
    }
    free(sym_d);
    free(sym_off);
    free(is_c);
    free(cval);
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
