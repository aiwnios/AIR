/* Strictly costed intra-TU CIR CFG inliner, run right before cir_sroa_module()
 * and scoped_mem2reg so inlined callee locals promote directly to SSA registers.
 *
 * Targets small internal (static) helpers that AST expression-inlining skips
 * (e.g. memcpy-based unaligned loads/stores, bitfield/hash helpers, small
 * multi-block/switch helpers) while capping caller growth to avoid I-cache bloat. */

enum {
  CIR_INLINE_MAX_INSTS = 56,
  CIR_INLINE_LEAF_INSTS = 20,
  CIR_INLINE_MAX_BLOCKS = 8,
  CIR_INLINE_MAX_IDS = 128,
  CIR_INLINE_MAX_HOME = 64,
  CIR_INLINE_MAX_CALLER_GROWTH = 320,
  CIR_INLINE_MAX_CALLER_INSTS = 4096,
  CIR_INLINE_MAX_CALLER_BLOCKS = 256,
  CIR_INLINE_LEAF_CALLER_INSTS = 16384,
  CIR_INLINE_LEAF_CALLER_BLOCKS = 1024,
  CIR_INLINE_MAX_MULTI_PER_CALLER = 12,
  CIR_INLINE_MAX_TOTAL_PER_CALLER = 64,
};

typedef struct {
  const CirFn *fn;
  unsigned total_insts;
  unsigned nlocals;
  unsigned nreturns;
  unsigned ncalls;
  bool eligible;
  bool single_block_leaf;
} CirInlineInfo;

static bool cir_inline_eqtype(CirType a, CirType b) {
  return a.kind == b.kind && a.bits == b.bits && a.flags == b.flags &&
         a.abi == b.abi && a.align == b.align && a.size == b.size;
}

static void cir_inline_screen(const CirFn *f, CirInlineInfo *out) {
  *out = (CirInlineInfo){.fn = f};
  if (!f || !f->internal || f->noipa || f->noinline || f->weak || f->section ||
      f->variadic || f->has_alloca || f->ms_abi || f->gnu_setjmp ||
      !f->len || f->len > CIR_INLINE_MAX_BLOCKS ||
      !f->next_id || f->next_id > CIR_INLINE_MAX_IDS ||
      f->result.kind == CIR_AGG || f->result.abi)
    return;
  for (size_t p = 0; p < f->nparams; p++)
    if (f->params[p].kind == CIR_AGG || f->params[p].abi) return;

  unsigned total = 0, nlocals = 0, nreturns = 0, ncalls = 0;
  for (size_t b = 0; b < f->len; b++) {
    if (!f->blocks[b].len) return;
    total += (unsigned)f->blocks[b].len;
  }
  if (!total || total > CIR_INLINE_MAX_INSTS) return;

  bool seen[CIR_INLINE_MAX_IDS + 1] = {false};
  bool home[CIR_INLINE_MAX_IDS + 1] = {false};
  bool homeptr[CIR_INLINE_MAX_IDS + 1] = {false};

  for (size_t b = 0; b < f->len; b++) {
    const CirBlock *bb = &f->blocks[b];
    for (size_t k = 0; k < bb->len; k++) {
      const CirInst *i = &bb->inst[k];
      if (i->type.flags & (CIR_VOLATILE | CIR_ATOMIC)) return;
      if (i->id >= f->next_id || i->a >= f->next_id || i->b >= f->next_id)
        return;
      if ((i->a && !seen[i->a]) || (i->b && !seen[i->b]) || (i->id && seen[i->id]))
        return;
      /* Ensure no callee CIR_LOCAL (or derived pointer) escapes the callee. */
      if (i->op == CIR_CALL && i->call) {
        for (unsigned z = 0; z < i->call->nargs; z++)
          if (home[i->call->args[z]] || homeptr[i->call->args[z]]) return;
      }
      bool derive = (i->op == CIR_PTRADD || i->op == CIR_CAST);
      bool from_home = false;
      for (int o = 0; o < 2; o++) {
        CirId v = o ? i->b : i->a;
        if (!v || !(home[v] || homeptr[v])) continue;
        if (!o && (i->op == CIR_LOAD || i->op == CIR_STORE)) continue;
        if (i->op == CIR_COPY) continue;
        if (derive) { from_home = true; continue; }
        return;
      }
      if (i->op == CIR_STORE && (home[i->b] || homeptr[i->b])) return;
      if (i->op == CIR_RETURN && (home[i->a] || homeptr[i->a])) return;
      if (from_home && i->id) homeptr[i->id] = true;

      switch (i->op) {
      case CIR_PARAM:
        if (b || i->imm >= f->nparams || !cir_inline_eqtype(i->type, f->params[i->imm]))
          return;
        break;
      case CIR_LOCAL:
        if (!i->id || i->imm > CIR_INLINE_MAX_HOME || i->hi > CIR_INLINE_MAX_HOME)
          return;
        home[i->id] = true;
        nlocals++;
        break;
      case CIR_RETURN:
        if (k + 1 != bb->len) return;
        if (f->result.kind == CIR_VOID) {
          if (i->a) return;
        } else {
          if (!i->a) return;
        }
        nreturns++;
        break;
      case CIR_JUMP:
        if (k + 1 != bb->len || !i->yes || i->yes > f->len || i->a || i->b) return;
        break;
      case CIR_BRANCH:
        if (k + 1 != bb->len || !i->yes || i->yes > f->len ||
            !i->no || i->no > f->len || !i->a || i->b)
          return;
        break;
      case CIR_SWITCH:
        if (k + 1 != bb->len || !i->dispatch || !i->dispatch->cases ||
            !i->dispatch->count || !i->a || i->b ||
            !i->dispatch->fallback || i->dispatch->fallback > f->len)
          return;
        for (size_t c = 0; c < i->dispatch->count; c++)
          if (!i->dispatch->cases[c].target || i->dispatch->cases[c].target > f->len)
            return;
        break;
      case CIR_UNREACHABLE:
      case CIR_SOURCE_UNREACHABLE:
        if (k + 1 != bb->len) return;
        break;
      case CIR_CALL:
        if (!i->sym || i->a || i->b) return;
        if (i->call_flags & (CIR_CALL_VARIADIC | CIR_CALL_MS_ABI | CIR_CALL_RETURNS_TWICE))
          return;
        if (!strcmp(i->sym, f->name)) return;
        if (i->call) {
          if (i->call->nargs > 8) return;
          for (unsigned z = 0; z < i->call->nargs; z++)
            if (i->call->args[z] >= f->next_id || !seen[i->call->args[z]]) return;
        }
        ncalls++;
        if (ncalls > 2) return;
        break;
      case CIR_SYMBOL: case CIR_TLS_ADDR: case CIR_LOAD: case CIR_STORE:
      case CIR_COPY: case CIR_CONST: case CIR_FCONST: case CIR_CAST:
      case CIR_ADD: case CIR_SUB: case CIR_MUL: case CIR_DIV: case CIR_MOD:
      case CIR_SHL: case CIR_SHR: case CIR_AND: case CIR_OR: case CIR_XOR:
      case CIR_NEG: case CIR_BNOT: case CIR_EQ: case CIR_NE: case CIR_LT:
      case CIR_LE: case CIR_GT: case CIR_GE: case CIR_PTRADD:
      case CIR_BIT_INTRINSIC: case CIR_X64_CRC32: case CIR_X64_BMI:
        break;
      default:
        return;
      }
      if (i->id) seen[i->id] = true;
    }
  }
  if (!nreturns) return;
  if (nreturns > 1 && f->result.kind != CIR_VOID &&
      (!f->result.size || f->result.size > 16))
    return;

  out->total_insts = total;
  out->nlocals = nlocals;
  out->nreturns = nreturns;
  out->ncalls = ncalls;
  out->eligible = true;
  out->single_block_leaf = (f->len == 1 && nreturns == 1 && ncalls == 0 &&
                            total <= CIR_INLINE_LEAF_INSTS);
}

static bool cir_inline_site_ok(const CirFn *caller, const CirInst *site,
                               const CirInlineInfo *ci) {
  if (!ci->eligible || ci->fn == caller) return false;
  if (caller->x64_isa != ci->fn->x64_isa) return false;
  if (!cir_private_direct_call(site)) return false;
  if (site->call_flags & (CIR_CALL_VARIADIC | CIR_CALL_MS_ABI | CIR_CALL_RETURNS_TWICE))
    return false;
  if (!cir_inline_eqtype(ci->fn->result, site->type)) return false;
  if (ci->fn->result.kind != CIR_VOID && !site->id) return false;
  if (ci->fn->nparams != cir_nargs(site)) return false;
  const CirType *at = cir_arg_types(site);
  for (size_t p = 0; p < ci->fn->nparams; p++)
    if (!at || !cir_inline_eqtype(ci->fn->params[p], at[p])) return false;
  return true;
}

static bool cir_inline_prepend_locals(CirFn *to, const CirInst *locals, size_t nloc) {
  if (!nloc) return true;
  CirBlock *eb = &to->blocks[0];
  size_t need = eb->len + nloc;
  if (need < eb->len) return false;
  if (need > eb->cap) {
    size_t ncap = eb->cap ? eb->cap : 16;
    while (ncap < need) {
      if (ncap > SIZE_MAX / 2) return false;
      ncap *= 2;
    }
    if (ncap > SIZE_MAX / sizeof *eb->inst) return false;
    CirInst *p = realloc(eb->inst, ncap * sizeof *eb->inst);
    if (!p) return false;
    eb->inst = p;
    eb->cap = ncap;
  }
  memmove(eb->inst + nloc, eb->inst, eb->len * sizeof *eb->inst);
  memcpy(eb->inst, locals, nloc * sizeof *eb->inst);
  eb->len += nloc;
  return true;
}

static bool cir_inline_clone_inst(CirInst *dst, const CirInst *src,
                                  const CirId *ids, size_t block_base,
                                  SrcLoc call_loc) {
  CirInst i = *src;
  i.loc = call_loc;
  if (i.op == CIR_JUMP) {
    i.yes = (CirId)(block_base + i.yes);
  } else if (i.op == CIR_BRANCH) {
    i.yes = (CirId)(block_base + i.yes);
    i.no = (CirId)(block_base + i.no);
  } else if (i.op == CIR_SWITCH && i.dispatch) {
    CirSwitch *sw = fe_alloc(sizeof *sw);
    CirSwitchCase *cs = fe_alloc(i.dispatch->count * sizeof *cs);
    sw->fallback = (CirId)(block_base + i.dispatch->fallback);
    sw->count = i.dispatch->count;
    for (size_t c = 0; c < i.dispatch->count; c++) {
      cs[c] = i.dispatch->cases[c];
      cs[c].target = (CirId)(block_base + cs[c].target);
    }
    sw->cases = cs;
    i.dispatch = sw;
  } else if (i.op == CIR_CALL && i.call && i.call->nargs) {
    /* A source-only annotation can leave a zero-argument call descriptor.
       It is immutable and carries no value IDs. Borrow it rather than
       treating cir_call_alloc(0)'s canonical NULL as a failed clone after
       committing the caller's block splice. */
    CirCall *nc = cir_call_alloc(i.call->nargs, i.call->nfixed,
                                 i.call->arg_types != NULL);
    if (!nc) return false;
    nc->nargs = i.call->nargs;
    nc->nfixed = i.call->nfixed;
    nc->source_cold = i.call->source_cold;
    for (unsigned z = 0; z < i.call->nargs; z++) {
      nc->args[z] = ids[i.call->args[z]];
      if (i.call->arg_types) nc->arg_types[z] = i.call->arg_types[z];
    }
    i.call = nc;
  }
  i.a = ids[i.a];
  i.b = ids[i.b];
  if (i.id) i.id = ids[i.id];
  *dst = i;
  return true;
}

/* Splice a callee into caller `to` at block `bidx`, instruction `pos`.
 * For single-block leaves, splices directly in-place with no block split;
 * for multi-block callees, splits the block and appends the callee CFG +
 * continuation block. Callee CIR_LOCALs are hoisted to caller entry block. */
static bool cir_inline_one(CirFn *to, size_t bidx, size_t pos,
                           const CirInlineInfo *ci, size_t *next_pos_out) {
  const CirFn *from = ci->fn;
  if (!to || bidx >= to->len || pos >= to->blocks[bidx].len) return false;
  if (to->next_id > UINT_MAX - CIR_INLINE_MAX_IDS - 8) return false;

  const CirInst call = to->blocks[bidx].inst[pos];
  CirId ids[CIR_INLINE_MAX_IDS + 1] = {0};
  CirInst hoisted[CIR_INLINE_MAX_IDS];
  size_t nhoisted = 0;

  for (size_t j = 0; j < from->len; j++) {
    const CirBlock *bb = &from->blocks[j];
    for (size_t n = 0; n < bb->len; n++) {
      const CirInst *i = &bb->inst[n];
      if (i->op == CIR_PARAM) {
        ids[i->id] = cir_arg(&call, (size_t)i->imm);
        continue;
      }
      if (i->op == CIR_RETURN) continue;
      if (i->id) {
        ids[i->id] = to->next_id++;
        if (i->op == CIR_LOCAL) {
          CirInst loc = *i;
          loc.id = ids[i->id];
          loc.loc = call.loc;
          hoisted[nhoisted++] = loc;
        }
      }
    }
  }

  const bool is_void = (from->result.kind == CIR_VOID);

  /* Fast path: single-block leaf spliced directly in-place (zero CFG split). */
  if (ci->single_block_leaf) {
    const CirBlock *src = &from->blocks[0];
    CirInst body[CIR_INLINE_LEAF_INSTS + 2];
    size_t nb = 0;
    for (size_t n = 0; n < src->len; n++) {
      const CirInst *i = &src->inst[n];
      if (i->op == CIR_PARAM || i->op == CIR_LOCAL) continue;
      if (i->op == CIR_RETURN) {
        if (!is_void) {
          body[nb++] = (CirInst){
              .op = CIR_CAST, .id = call.id, .type = call.type,
              .a = ids[i->a], .loc = call.loc,
          };
        }
        continue;
      }
      if (!cir_inline_clone_inst(&body[nb++], i, ids, 0, call.loc))
        return false;
    }
    if (nhoisted && !cir_inline_prepend_locals(to, hoisted, nhoisted))
      return false;
    if (bidx == 0) pos += nhoisted;
    CirBlock *b = &to->blocks[bidx];
    size_t tail = b->len - pos - 1;
    size_t need = pos + nb + tail;
    if (need > b->cap) {
      size_t ncap = b->cap ? b->cap : 16;
      while (ncap < need) {
        if (ncap > SIZE_MAX / 2) return false;
        ncap *= 2;
      }
      if (ncap > SIZE_MAX / sizeof *b->inst) return false;
      CirInst *p = realloc(b->inst, ncap * sizeof *b->inst);
      if (!p) return false;
      b->inst = p;
      b->cap = ncap;
    }
    if (tail)
      memmove(b->inst + pos + nb, b->inst + pos + 1, tail * sizeof *b->inst);
    if (nb)
      memcpy(b->inst + pos, body, nb * sizeof *b->inst);
    b->len = need;
    if (next_pos_out) *next_pos_out = pos + nb;
    return true;
  }

  /* General multi-block CFG splice. */
  const size_t old_blocks = to->len;
  const size_t ncallee = from->len;
  const size_t suffix = old_blocks + ncallee;
  if (old_blocks + ncallee + 1 > CIR_INLINE_MAX_CALLER_BLOCKS) return false;
  if (old_blocks + ncallee + 1 > to->cap) {
    size_t ncap = to->cap ? to->cap : 8;
    while (ncap < old_blocks + ncallee + 1) {
      if (ncap > SIZE_MAX / 2 / sizeof *to->blocks) return false;
      ncap *= 2;
    }
    CirBlock *grown = realloc(to->blocks, ncap * sizeof *grown);
    if (!grown) return false;
    to->blocks = grown;
    to->cap = ncap;
  }

  const bool need_ret_slot = (!is_void && ci->nreturns > 1);
  CirId ret_slot = 0;
  if (need_ret_slot) {
    ret_slot = to->next_id++;
    hoisted[nhoisted++] = (CirInst){
        .op = CIR_LOCAL,
        .id = ret_slot,
        .type = (CirType){.kind = CIR_PTR, .bits = 64, .size = 8, .align = 8},
        .imm = call.type.size,
        .hi = call.type.align ? call.type.align : call.type.size,
        .loc = call.loc,
    };
  }
  if (nhoisted && !cir_inline_prepend_locals(to, hoisted, nhoisted))
    return false;
  if (bidx == 0) pos += nhoisted;

  memset(to->blocks + old_blocks, 0, (ncallee + 1) * sizeof *to->blocks);
  to->len = old_blocks + ncallee + 1;

  CirBlock *b = &to->blocks[bidx];
  CirBlock *cont = &to->blocks[suffix];
  size_t tail = b->len - pos - 1;
  size_t cont_cap = tail + (need_ret_slot ? 1 : 0) + 1;
  cont->inst = calloc(cont_cap, sizeof *cont->inst);
  if (!cont->inst) return false;
  size_t cused = 0;
  if (need_ret_slot) {
    cont->inst[cused++] = (CirInst){
        .op = CIR_LOAD, .id = call.id, .type = call.type,
        .a = ret_slot, .loc = call.loc,
    };
  }
  if (tail)
    memcpy(cont->inst + cused, b->inst + pos + 1, tail * sizeof *cont->inst);
  cont->len = cused + tail;
  cont->cap = cont_cap;

  b->inst[pos] = (CirInst){
      .op = CIR_JUMP, .yes = (CirId)(old_blocks + 1), .loc = call.loc,
  };
  b->len = pos + 1;

  for (size_t j = 0; j < ncallee; j++) {
    const CirBlock *src = &from->blocks[j];
    CirBlock *dst = &to->blocks[old_blocks + j];
    size_t dcap = src->len + 2;
    dst->inst = calloc(dcap, sizeof *dst->inst);
    if (!dst->inst) return false;
    size_t used = 0;
    for (size_t n = 0; n < src->len; n++) {
      const CirInst *i = &src->inst[n];
      if (i->op == CIR_PARAM || i->op == CIR_LOCAL) continue;
      if (i->op == CIR_RETURN) {
        if (!is_void) {
          if (need_ret_slot) {
            dst->inst[used++] = (CirInst){
                .op = CIR_STORE, .a = ret_slot, .b = ids[i->a],
                .type = call.type, .loc = call.loc,
            };
          } else {
            dst->inst[used++] = (CirInst){
                .op = CIR_CAST, .id = call.id, .a = ids[i->a],
                .type = call.type, .loc = call.loc,
            };
          }
        }
        dst->inst[used++] = (CirInst){
            .op = CIR_JUMP, .yes = (CirId)(suffix + 1), .loc = call.loc,
        };
        continue;
      }
      if (!cir_inline_clone_inst(&dst->inst[used++], i, ids, old_blocks, call.loc))
        return false;
    }
    dst->len = used;
    dst->cap = dcap;
  }
  if (next_pos_out) *next_pos_out = pos + 1;
  return true;
}

static bool cir_inline_module(CirModule *m, bool *touched) {
  if (!m || m->len < 2) return false;
  CirInlineInfo *info = calloc(m->len, sizeof *info);
  if (!info) return false;

  /* Open-addressed hash table from internal function name -> index in info[]. */
  size_t hcap = 16;
  while (hcap < m->len * 2) hcap *= 2;
  int *htab = malloc(hcap * sizeof *htab);
  if (!htab) { free(info); return false; }
  for (size_t i = 0; i < hcap; i++) htab[i] = -1;

  unsigned neligible = 0;
  for (size_t f = 0; f < m->len; f++) {
    cir_inline_screen(m->fns[f], &info[f]);
    if (!info[f].eligible) continue;
    neligible++;
    const char *s = m->fns[f]->name;
    size_t h = 14695981039346656037ULL;
    for (const unsigned char *p = (const unsigned char *)s; *p; p++)
      h = (h ^ *p) * 1099511628211ULL;
    h &= hcap - 1;
    while (htab[h] >= 0) h = (h + 1) & (hcap - 1);
    htab[h] = (int)f;
  }
  if (!neligible) { free(htab); free(info); return false; }

  bool any = false;
  unsigned total_inlined = 0, leaf_inlined = 0, multi_inlined = 0;

  for (size_t fi = 0; fi < m->len; fi++) {
    CirFn *caller = m->fns[fi];
    if (!caller || !caller->len || caller->len > CIR_INLINE_LEAF_CALLER_BLOCKS ||
        caller->noipa || caller->ms_abi || caller->variadic ||
        caller->gnu_setjmp || caller->next_id > 32768)
      continue;
    unsigned caller_insts = 0;
    for (size_t b = 0; b < caller->len; b++)
      caller_insts += (unsigned)caller->blocks[b].len;
    if (caller_insts > CIR_INLINE_LEAF_CALLER_INSTS) continue;
    bool allow_multi = (caller->len <= CIR_INLINE_MAX_CALLER_BLOCKS &&
                        caller_insts <= CIR_INLINE_MAX_CALLER_INSTS);

    unsigned growth = 0, nmulti = 0, ntot = 0;
    bool fn_changed = false;
    /* Up to 2 passes: pass 0 allows multi-block helpers; pass 1 flattens any
     * newly exposed single-block leaves (e.g. LZ4_read32 inside LZ4_hash4). */
    for (unsigned pass = 0; pass < 2; pass++) {
      bool pass_changed = false;
      for (size_t b = 0; b < caller->len && ntot < CIR_INLINE_MAX_TOTAL_PER_CALLER; b++) {
        size_t pos = 0;
        while (pos < caller->blocks[b].len && ntot < CIR_INLINE_MAX_TOTAL_PER_CALLER) {
          const CirInst *inst = &caller->blocks[b].inst[pos];
          if (inst->op != CIR_CALL || !inst->sym || inst->a || inst->b ||
              !cir_private_direct_call(inst)) {
            pos++;
            continue;
          }
          size_t h = 14695981039346656037ULL;
          for (const unsigned char *p = (const unsigned char *)inst->sym; *p; p++)
            h = (h ^ *p) * 1099511628211ULL;
          h &= hcap - 1;
          int idx = -1;
          while (htab[h] >= 0) {
            if (!strcmp(m->fns[htab[h]]->name, inst->sym)) { idx = htab[h]; break; }
            h = (h + 1) & (hcap - 1);
          }
          if (idx < 0 || (size_t)idx == fi) { pos++; continue; }
          const CirInlineInfo *ci = &info[idx];
          if (pass == 1 && !ci->single_block_leaf) { pos++; continue; }
          if (!cir_inline_site_ok(caller, inst, ci)) { pos++; continue; }
          if (!ci->single_block_leaf) {
            if (!allow_multi ||
                nmulti >= CIR_INLINE_MAX_MULTI_PER_CALLER ||
                growth + ci->total_insts > CIR_INLINE_MAX_CALLER_GROWTH ||
                caller_insts + ci->total_insts > CIR_INLINE_MAX_CALLER_INSTS ||
                caller->len + ci->fn->len + 1 > CIR_INLINE_MAX_CALLER_BLOCKS) {
              pos++;
              continue;
            }
          }
          size_t next_pos = pos + 1;
          if (!cir_inline_one(caller, b, pos, ci, &next_pos)) {
            pos++;
            continue;
          }
          caller_insts += ci->total_insts;
          if (!ci->single_block_leaf) {
            growth += ci->total_insts;
            nmulti++;
            multi_inlined++;
          } else {
            leaf_inlined++;
          }
          ntot++;
          total_inlined++;
          fn_changed = true;
          pass_changed = true;
          /* On multi-block split, block b ended at pos; advance to next block. */
          if (!ci->single_block_leaf) break;
          pos = next_pos;
        }
      }
      if (!pass_changed) break;
    }
    if (fn_changed) {
      if (info[fi].eligible) cir_inline_screen(caller, &info[fi]);
      if (touched) touched[fi] = true;
      any = true;
    }
  }

  free(htab);
  free(info);
  static int inline_trace = -1;
  if (inline_trace < 0) inline_trace = getenv("AIR_INLINE_TRACE") != NULL;
  if (any && inline_trace)
    fprintf(stderr, "AIR_INLINE_TRACE total=%u leaf=%u multi=%u\n",
            total_inlined, leaf_inlined, multi_inlined);
  return any;
}
