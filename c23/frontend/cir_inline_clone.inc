/* A single test on a register-sized record is common in dispatch handlers.
 * Permit either two returns or one guarded arm joining the other return.
 * No backedges, nested control flow or foreign calling conventions. */
static bool cir_inline_dispatch_branch(const CirInlineInfo *ci) {
  const CirFn *f = ci->fn;
  if (!ci->eligible || !ci->aggregate || f->len != 3 || ci->total_insts > 64 ||
      ci->nlocals > 5 || ci->ncalls > 1 || f->nparams > 4 ||
      !c23_dispatch_ordinary_abi(f)) return false;
  if (ci->agg_result && !dispatch_integer_aggregate(f->result)) return false;
  for (size_t p = 0; p < f->nparams; p++)
  if (f->params[p].kind == CIR_AGG && !dispatch_integer_aggregate(f->params[p]))
  return false;
  const CirBlock *b = f->blocks;
  const CirInst *test = &b[0].inst[b[0].len - 1];
  if (test->op != CIR_BRANCH || !((test->yes == 2 && test->no == 3) ||
                                  (test->yes == 3 && test->no == 2))) return false;
  const CirInst *left = &b[1].inst[b[1].len - 1];
  const CirInst *right = &b[2].inst[b[2].len - 1];
  return (left->op == CIR_RETURN && right->op == CIR_RETURN) ||
  (left->op == CIR_JUMP && left->yes == 3 && right->op == CIR_RETURN) ||
  (right->op == CIR_JUMP && right->yes == 2 && left->op == CIR_RETURN);
}

/* Small predicates and guarded side effects left after expanding leaf
 * helpers. Keep these separate from the record-return splice budget.
 * A dispatcher can have hundreds of sites but executes few per path. */
static bool cir_inline_dispatch_guard(const CirInlineInfo *ci) {
  const CirFn *f = ci->fn;
  if (!ci->eligible || ci->agg_result || f->len > 10 || ci->total_insts > 96 ||
      ci->ncalls > 2 || f->nparams > 4 || !c23_dispatch_ordinary_abi(f)) return false;
  for (size_t p = 0; p < f->nparams; ++p)
  if (f->params[p].kind == CIR_AGG && !dispatch_integer_aggregate(f->params[p]))
  return false;
  for (size_t b = 0; b < f->len; ++b) {
    const CirBlock *bb = f->blocks + b;
    const CirInst *t = &bb->inst[bb->len - 1];
    if (t->op == CIR_SWITCH || (t->op == CIR_JUMP && t->yes <= b + 1) ||
        (t->op == CIR_BRANCH && (t->yes <= b + 1 || t->no <= b + 1))) return false;
  }
  return true;
}

static bool cir_inline_site_ok(const CirFn *caller, const CirInst *site,
                               const CirInlineInfo *ci) {
  if (!ci->eligible || ci->fn == caller) return false;
  if (caller->x64_isa != ci->fn->x64_isa) return false;
  if (ci->non_internal) {
    if (site->op != CIR_CALL || !site->sym || site->a || site->b ||
        (site->call_flags & (CIR_CALL_PRESERVE_NONE | CIR_CALL_MUSTTAIL)))
    return false;
  } else if (!cir_private_direct_call(site)) {
    return false;
  }
  if (site->call_flags & (CIR_CALL_VARIADIC | CIR_CALL_MS_ABI | CIR_CALL_RETURNS_TWICE))
  return false;
  if (!cir_type_identical(ci->fn->result, site->type)) return false;
  if (ci->fn->result.kind != CIR_VOID && !site->id) return false;
  if (ci->fn->nparams != cir_nargs(site)) return false;
  const CirType *at = cir_arg_types(site);
  for (size_t p = 0; p < ci->fn->nparams; p++)
  if (!at || !cir_type_identical(ci->fn->params[p], at[p])) return false;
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
  } else if ((i.op == CIR_CALL || i.op == CIR_VECTOR_BLENDV) && i.call && i.call->nargs) {
    /* A source-only annotation can leave a zero-argument call descriptor.
       It is immutable and carries no value IDs. Borrow it rather than
       treating cir_call_alloc(0)'s canonical NULL as a failed clone after
       committing the caller's block splice. */
    CirCall *nc = cir_call_remap_args(i.call, ids);
    if (!nc) return false;
    nc->native_ieee_fma = i.call->native_ieee_fma;
    nc->contracted_expression = i.call->contracted_expression;
    nc->llvm_shape_index = i.call->llvm_shape_index;
    i.call = nc;
  }
  i.a = ids[i.a];
  i.b = ids[i.b];
  if (i.op == CIR_SELECT) i.yes = ids[i.yes];
  if (i.id) i.id = ids[i.id];
  *dst = i;
  return true;
}

static CirId cir_inline_pool_find(CirInlinePool *pool, CirType ty, uint8_t depth,
                                  bool is_ret, uint32_t *used_mask) {
  if (!pool) return 0;
  for (unsigned k = 0; k < pool->count; k++) {
    if ((*used_mask) & (1u << k)) continue;
    CirInlinePoolSlot *s = &pool->slots[k];
    if (s->is_ret != is_ret) continue;
    if (!is_ret && s->depth != depth) continue;
    if (cir_type_identical(s->ty, ty)) {
      *used_mask |= (1u << k);
      return s->local;
    }
  }
  return 0;
}

static void cir_inline_pool_add(CirInlinePool *pool, CirType ty, CirId local,
                                uint8_t depth, bool is_ret, uint32_t *used_mask) {
  if (!pool || pool->count >= CIR_INLINE_POOL_SLOTS) return;
  unsigned idx = pool->count++;
  pool->slots[idx] = (CirInlinePoolSlot){
    .ty = ty, .local = local, .depth = depth, .is_ret = is_ret,
  };
  *used_mask |= (1u << idx);
}

/* Splice a callee into caller `to` at block `bidx`, instruction `pos`.
 * For single-block leaves, splices directly in-place with no block split;
 * for multi-block callees, splits the block and appends the callee CFG +
 * continuation block. Callee CIR_LOCALs are hoisted to caller entry block
 * (or elided / pooled into reusable scalar slots). */
static bool cir_inline_one_ex(CirFn *to, size_t bidx, size_t pos,
                              const CirInlineInfo *ci, size_t *next_pos_out,
                              CirInlinePool *pool, uint8_t call_depth,
                              unsigned ptr_bits) {
  const CirFn *from = ci->fn;
  if (!to || bidx >= to->len || pos >= to->blocks[bidx].len) return false;
  if (to->next_id > UINT_MAX - from->next_id - CIR_INLINE_MAX_PARAMS - 4) return false;

  const CirInst call = to->blocks[bidx].inst[pos];
  const bool big_callee = ci->single_caller
      || from->next_id > CIR_SPEC_MAX_CLONE_IDS;
  CirId ids_stack[CIR_SPEC_MAX_CLONE_IDS + 1];
  CirId *ids = ids_stack;
  if (from->next_id > CIR_SPEC_MAX_CLONE_IDS) {
    ids = calloc((size_t)from->next_id + 1u, sizeof *ids);
    if (!ids) return false;
  } else {
    memset(ids_stack, 0, ((size_t)from->next_id + 1u) * sizeof *ids_stack);
  }
  CirInst hoisted_stack[CIR_INLINE_MAX_IDS + CIR_INLINE_MAX_PARAMS + 2];
  CirInst *hoisted = hoisted_stack;
  size_t hoisted_cap = sizeof hoisted_stack / sizeof hoisted_stack[0];
  if (ci->nlocals + CIR_INLINE_MAX_PARAMS + 2 > hoisted_cap) {
    hoisted_cap = (size_t)ci->nlocals + CIR_INLINE_MAX_PARAMS + 4;
    hoisted = malloc(hoisted_cap * sizeof *hoisted);
    if (!hoisted) {
      if (ids != ids_stack) free(ids);
      return false;
    }
  }
  bool ok = false;
  CirInst param_copies[CIR_INLINE_MAX_PARAMS];
  size_t nhoisted = 0, nparam_copies = 0;
  bool skip_b0[CIR_INLINE_MAX_INSTS + 1] = {false};
  CirType ptr_ty = {
    .kind = CIR_PTR, .bits = ptr_bits,
    .size = ptr_bits / 8u, .align = ptr_bits / 8u
  };

  CirId salias_arg[CIR_INLINE_MAX_IDS + 1] = {0};
  uint16_t sdef_src[CIR_INLINE_MAX_IDS + 1] = {0};
  uint16_t sdef_blk[CIR_INLINE_MAX_IDS + 1] = {0};
  uint16_t sdef_k[CIR_INLINE_MAX_IDS + 1] = {0};
  int8_t pool_idx[CIR_INLINE_MAX_IDS + 1];
  if (!big_callee) {
    memset(pool_idx, -1, sizeof pool_idx);
    for (unsigned p = 0; p < CIR_INLINE_MAX_PARAMS; p++) {
      if (ci->alias_local[p] && ci->alias_local[p] < CIR_INLINE_MAX_IDS) {
        ids[ci->alias_local[p]] = cir_arg(&call, p);
        if (ci->alias_copy_pos[p] < CIR_INLINE_MAX_INSTS)
        skip_b0[ci->alias_copy_pos[p]] = true;
      }
      if (ci->scalar_alias_local[p] && ci->scalar_alias_local[p] < CIR_INLINE_MAX_IDS) {
        salias_arg[ci->scalar_alias_local[p]] = cir_arg(&call, p);
        ids[ci->scalar_alias_local[p]] = cir_arg(&call, p);
        if (ci->scalar_alias_pos[p] < CIR_INLINE_MAX_INSTS)
        skip_b0[ci->scalar_alias_pos[p]] = true;
      }
    }
    for (unsigned s = 0; s < ci->nsdef; s++) {
      uint16_t lid = ci->sdef_local[s];
      if (lid < CIR_INLINE_MAX_IDS) {
        sdef_src[lid] = ci->sdef_val[s];
        sdef_blk[lid] = ci->sdef_block[s];
        sdef_k[lid] = ci->sdef_pos[s];
      }
    }
    for (unsigned s = 0; s < ci->npool_locals; s++) {
      if (ci->pool_local[s] < CIR_INLINE_MAX_IDS)
      pool_idx[ci->pool_local[s]] = (int8_t)s;
    }
  }

  /* Save next_id in case defensive checks fail before mutating caller. */
  CirId saved_next_id = to->next_id;
  uint32_t used_pool_mask = 0;

  const bool caller_scope_exact =
      !to->blocks[bidx].scope_mixed &&
  to->blocks[bidx].scope != UINT32_MAX &&
  to->blocks[bidx].scope <= to->nscopes;
  const uint32_t caller_scope = caller_scope_exact
      ? to->blocks[bidx].scope : 0u;
  const uint32_t inl_scope = caller_scope_exact ? cir_push_scope(to, caller_scope) : 0u;

  /* Pass A: allocate new IDs for params and all non-elided callee defs. */
  for (size_t j = 0; j < from->len; j++) {
    const CirBlock *bb = &from->blocks[j];
    for (size_t n = 0; n < bb->len; n++) {
      const CirInst *i = &bb->inst[n];
      if (i->op == CIR_PARAM) {
        size_t p = (size_t)i->imm;
        if (p < CIR_INLINE_MAX_PARAMS && (ci->param_mutated & (1u << p))) {
          CirId copy_id = to->next_id++;
          CirType pt = from->params[p];
          hoisted[nhoisted++] = (CirInst){
            .op = CIR_LOCAL, .id = copy_id, .type = ptr_ty,
            .imm = pt.size, .hi = pt.align ? pt.align : 1, .loc = call.loc,
          };
          if (inl_scope) cir_set_local_scope(to, copy_id, inl_scope);
          param_copies[nparam_copies++] = (CirInst){
            .op = CIR_COPY, .a = copy_id, .b = cir_arg(&call, p),
            .type = pt, .loc = call.loc,
          };
          ids[i->id] = copy_id;
        } else {
          ids[i->id] = cir_arg(&call, p);
        }
        continue;
      }
      if (i->op == CIR_RETURN) continue;
      if (!big_callee && i->op == CIR_LOCAL && i->id < CIR_INLINE_MAX_IDS && sdef_src[i->id])
      continue;
      if (!big_callee && i->op == CIR_LOAD && i->a < CIR_INLINE_MAX_IDS &&
          (salias_arg[i->a] || sdef_src[i->a]))
      continue;
      if (i->id) {
        if (ids[i->id]) continue;
        if (!big_callee && i->op == CIR_LOCAL && i->id < CIR_INLINE_MAX_IDS &&
            pool_idx[i->id] >= 0 && pool &&
            (pool->aggressive_pool || pool->fresh_local >= CIR_INLINE_POOL_THRESHOLD)) {
          CirType pty = ci->pool_type[pool_idx[i->id]];
          CirId reused = cir_inline_pool_find(pool, pty, call_depth, false, &used_pool_mask);
          if (reused) {
            ids[i->id] = reused;
            continue;
          }
          CirId lid = to->next_id++;
          ids[i->id] = lid;
          CirInst loc = *i;
          loc.id = lid;
          loc.loc = call.loc;
          loc.subop = (uint8_t)((loc.subop &~CIR_LOCAL_ADDR_TAKEN) |
              CIR_LOCAL_NO_ESCAPE | CIR_LOCAL_SCALAR);
          hoisted[nhoisted++] = loc;
          cir_inline_pool_add(pool, pty, lid, call_depth, false, &used_pool_mask);
          continue;
        }
        ids[i->id] = to->next_id++;
        if (i->op == CIR_LOCAL) {
          CirInst loc = *i;
          loc.id = ids[i->id];
          loc.loc = call.loc;
          bool is_ret_local = (ci->direct_ret_local
              && i->id == ci->direct_ret_local);
          if (is_ret_local && call.type.align > loc.hi)
          loc.hi = call.type.align;
          if (!big_callee && i->id < CIR_INLINE_MAX_IDS && pool_idx[i->id] >= 0 && pool) {
            loc.subop = (uint8_t)((loc.subop &~CIR_LOCAL_ADDR_TAKEN) |
                CIR_LOCAL_NO_ESCAPE | CIR_LOCAL_SCALAR);
            pool->fresh_local++;
          }
          hoisted[nhoisted++] = loc;
          uint32_t lscope = is_ret_local ? caller_scope : inl_scope;
          if (lscope) cir_set_local_scope(to, loc.id, lscope);
        }
      }
    }
  }

  /* Pass B: resolve elided salias and single-store scalar local loads. */
  if (!big_callee) {
    for (unsigned step = 0; step < 8; step++) {
      bool unresolved = false, progress = false;
      for (size_t j = 0; j < from->len; j++) {
        const CirBlock *bb = &from->blocks[j];
        for (size_t n = 0; n < bb->len; n++) {
          const CirInst *i = &bb->inst[n];
          if (i->op != CIR_LOAD || !i->id || i->a >= CIR_INLINE_MAX_IDS) continue;
          if (ids[i->id]) continue;
          if (salias_arg[i->a]) {
            ids[i->id] = salias_arg[i->a];
            progress = true;
          } else if (sdef_src[i->a]) {
            CirId v = ids[sdef_src[i->a]];
            if (v) {
              ids[i->id] = v;
              progress = true;
            }
            else unresolved = true;
          }
        }
      }
      if (!unresolved || !progress) break;
    }
    for (size_t j = 0; j < from->len; j++) {
      const CirBlock *bb = &from->blocks[j];
      for (size_t n = 0; n < bb->len; n++) {
        const CirInst *i = &bb->inst[n];
        if (i->op == CIR_LOAD && i->id && i->a < CIR_INLINE_MAX_IDS &&
            (salias_arg[i->a] || sdef_src[i->a]) && !ids[i->id]) {
          to->next_id = saved_next_id;
          goto out;
        }
      }
    }
  }

  const bool is_void = (from->result.kind == CIR_VOID);
  const bool need_agg_ret_home = (ci->agg_result && !ci->direct_ret_local);

  /* Any cost-approved straight-line body can keep its caller block intact. */
  if (from->len == 1 && ci->nreturns == 1 &&
      from->blocks[0].len <= CIR_INLINE_MAX_INSTS) {
    CirId ret_home = 0;
    if (need_agg_ret_home) {
      ret_home = to->next_id++;
      hoisted[nhoisted++] = (CirInst){
        .op = CIR_LOCAL, .id = ret_home, .type = ptr_ty,
        .imm = call.type.size,
        .hi = call.type.align ? call.type.align : 1,
        .loc = call.loc,
      };
      if (caller_scope) cir_set_local_scope(to, ret_home, caller_scope);
    }
    const CirBlock *src = &from->blocks[0];
    CirInst body[CIR_INLINE_MAX_INSTS + CIR_INLINE_MAX_PARAMS + 4];
    size_t nb = 0;
    for (size_t c = 0; c < nparam_copies; c++) body[nb++] = param_copies[c];
    for (size_t n = 0; n < src->len; n++) {
      const CirInst *i = &src->inst[n];
      if (i->op == CIR_PARAM || i->op == CIR_LOCAL) continue;
      if (!big_callee && i->op == CIR_LOAD && i->a < CIR_INLINE_MAX_IDS &&
          (salias_arg[i->a] || sdef_src[i->a])) continue;
      if (!big_callee && i->op == CIR_STORE && i->a < CIR_INLINE_MAX_IDS &&
          sdef_src[i->a] && sdef_blk[i->a] == 0 && sdef_k[i->a] == n) continue;
      if (!big_callee && n < CIR_INLINE_MAX_INSTS && skip_b0[n]) continue;
      if (i->op == CIR_RETURN) {
        if (!is_void) {
          if (need_agg_ret_home) {
            body[nb++] = (CirInst){
              .op = CIR_COPY, .a = ret_home, .b = ids[i->a],
              .type = call.type, .loc = call.loc,
            };
            body[nb++] = (CirInst){
              .op = CIR_CAST, .id = call.id, .type = call.type,
              .a = ret_home, .loc = call.loc,
            };
          } else {
            body[nb++] = (CirInst){
              .op = CIR_CAST, .id = call.id, .type = call.type,
              .a = ids[i->a], .loc = call.loc,
            };
          }
        }
        continue;
      }
      if (!cir_inline_clone_inst(&body[nb++], i, ids, 0, call.loc))
      goto out;
    }
    if (nhoisted && !cir_inline_prepend_locals(to, hoisted, nhoisted))
    goto out;
    if (bidx == 0) pos += nhoisted;
    CirBlock *b = &to->blocks[bidx];
    size_t tail = b->len - pos - 1;
    size_t need = pos + nb + tail;
    if (need > b->cap) {
      size_t ncap = b->cap ? b->cap : 16;
      while (ncap < need) {
        if (ncap > SIZE_MAX / 2) goto out;
        ncap *= 2;
      }
      if (ncap > SIZE_MAX / sizeof *b->inst) goto out;
      CirInst *p = realloc(b->inst, ncap * sizeof *b->inst);
      if (!p) goto out;
      b->inst = p;
      b->cap = ncap;
    }
    if (tail)
    memmove(b->inst + pos + nb, b->inst + pos + 1, tail * sizeof *b->inst);
    if (nb)
    memcpy(b->inst + pos, body, nb * sizeof *b->inst);
    b->len = need;
    if (next_pos_out) *next_pos_out = pos + nb;
    ok = true;
    goto out;
  }

  /* General multi-block CFG splice. */
  const size_t old_blocks = to->len;
  const size_t ncallee = from->len;
  const size_t suffix = old_blocks + ncallee;
  /* The caller-specific growth limit was checked before assigning IDs. */
  if (old_blocks + ncallee + 1 > CIR_INLINE_DISPATCH_BLOCKS) {
    to->next_id = saved_next_id;
    goto out;
  }
  if (old_blocks + ncallee + 1 > to->cap) {
    size_t ncap = to->cap ? to->cap : 8;
    while (ncap < old_blocks + ncallee + 1) {
      if (ncap > SIZE_MAX / 2 / sizeof *to->blocks) goto out;
      ncap *= 2;
    }
    CirBlock *grown = realloc(to->blocks, ncap * sizeof *grown);
    if (!grown) goto out;
    to->blocks = grown;
    to->cap = ncap;
  }

  const bool need_ret_slot = (!is_void && (ci->nreturns > 1
      || need_agg_ret_home));
  CirId ret_slot = 0;
  if (need_ret_slot) {
    bool scalar_ret = !ci->agg_result &&
    (call.type.kind == CIR_INT || call.type.kind == CIR_PTR ||
        call.type.kind == CIR_FLOAT) &&
    call.type.size <= 8 && !call.type.abi;
    if (!ci->single_caller && scalar_ret && pool &&
        (pool->aggressive_pool || pool->fresh_ret >= CIR_INLINE_POOL_THRESHOLD)) {
      ret_slot = cir_inline_pool_find(pool, call.type, call_depth, true, &used_pool_mask);
    }
    if (!ret_slot) {
      ret_slot = to->next_id++;
      hoisted[nhoisted++] = (CirInst){
        .op = CIR_LOCAL,
        .id = ret_slot,
        .type = ptr_ty,
        .subop = scalar_ret
        ? (uint8_t)(CIR_LOCAL_NO_ESCAPE | CIR_LOCAL_SCALAR) : 0,
        .imm = call.type.size,
        .hi = call.type.align ? call.type.align : call.type.size,
        .loc = call.loc,
      };
      /* Pooled return slots are reused by later inline sites in other lexical
       * scopes, so they stay in the function root scope (0) for coloring. */
      bool pooled = false;
      if (!ci->single_caller && scalar_ret && pool) {
        if (pool->aggressive_pool || pool->fresh_ret >= CIR_INLINE_POOL_THRESHOLD) {
          cir_inline_pool_add(pool, call.type, ret_slot, call_depth, true, &used_pool_mask);
          pooled = true;
        } else {
          pool->fresh_ret++;
        }
      }
      if (!pooled && caller_scope) cir_set_local_scope(to, ret_slot, caller_scope);
    }
  }
  if (nhoisted && !cir_inline_prepend_locals(to, hoisted, nhoisted))
  goto out;
  if (bidx == 0) pos += nhoisted;

  memset(to->blocks + old_blocks, 0, (ncallee + 1) * sizeof *to->blocks);
  to->len = old_blocks + ncallee + 1;

  CirBlock *b = &to->blocks[bidx];
  CirBlock *cont = &to->blocks[suffix];
  size_t tail = b->len - pos - 1;
  size_t cont_cap = tail +(need_ret_slot ? 1 : 0) + 1;
  cont->inst = calloc(cont_cap, sizeof *cont->inst);
  if (!cont->inst) goto out;
  size_t cused = 0;
  if (need_ret_slot) {
    if (ci->agg_result) {
      cont->inst[cused++] = (CirInst){
        .op = CIR_CAST, .id = call.id, .type = call.type,
        .a = ret_slot, .loc = call.loc,
      };
    } else {
      cont->inst[cused++] = (CirInst){
        .op = CIR_LOAD, .id = call.id, .type = call.type,
        .a = ret_slot, .loc = call.loc,
      };
    }
  }
  if (tail)
  memcpy(cont->inst + cused, b->inst + pos + 1, tail * sizeof *cont->inst);
  cont->len = cused + tail;
  cont->cap = cont_cap;
  cont->scope = b->scope;
  cont->scope_mixed = b->scope_mixed;

  b->inst[pos] = (CirInst){
    .op = CIR_JUMP, .yes = (CirId)(old_blocks + 1), .loc = call.loc,
  };
  b->len = pos + 1;

  for (size_t j = 0; j < ncallee; j++) {
    const CirBlock *src = &from->blocks[j];
    CirBlock *dst = &to->blocks[old_blocks + j];
    size_t dcap = src->len +(j == 0 ? nparam_copies : 0) + 2;
    dst->inst = calloc(dcap, sizeof *dst->inst);
    if (!dst->inst) goto out;
    dst->scope = inl_scope ? inl_scope : caller_scope;
    dst->scope_mixed = inl_scope ? 0u : 1u;
    size_t used = 0;
    if (j == 0) {
      for (size_t c = 0; c < nparam_copies; c++) dst->inst[used++] =
          param_copies[c];
    }
    for (size_t n = 0; n < src->len; n++) {
      const CirInst *i = &src->inst[n];
      if (i->op == CIR_PARAM || i->op == CIR_LOCAL) continue;
      if (!big_callee && i->op == CIR_LOAD && i->a < CIR_INLINE_MAX_IDS &&
          (salias_arg[i->a] || sdef_src[i->a])) continue;
      if (!big_callee && i->op == CIR_STORE && i->a < CIR_INLINE_MAX_IDS &&
          sdef_src[i->a] && sdef_blk[i->a] == j && sdef_k[i->a] == n) continue;
      if (!big_callee && j == 0 && n < CIR_INLINE_MAX_INSTS && skip_b0[n]) continue;
      if (i->op == CIR_RETURN) {
        if (!is_void) {
          if (need_ret_slot) {
            dst->inst[used++] = (CirInst){
              .op = ci->agg_result ? CIR_COPY : CIR_STORE,
              .a = ret_slot, .b = ids[i->a],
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
      goto out;
    }
    dst->len = used;
    dst->cap = dcap;
  }
  if (next_pos_out) *next_pos_out = pos + 1;
  ok = true;
  out :
  if (hoisted != hoisted_stack) free(hoisted);
  if (ids != ids_stack) free(ids);
  return ok;
}

static bool cir_inline_one(CirFn *to, size_t bidx, size_t pos,
                           const CirInlineInfo *ci, size_t *next_pos_out) {
  return cir_inline_one_ex(to, bidx, pos, ci, next_pos_out, NULL, 0, 64);
}

/* Devirtualize indirect calls exposed by inlining (e.g. PyStackRef_CLOSE_SPECIALIZED
 * calling a destructor function-pointer argument such as _PyFloat_ExactDealloc,
 * or _PyFreeList_Free calling PyObject_Free) whenever the callee pointer resolves
 * to a known non-weak ordinary SysV function symbol. */
static bool cir_inline_devirt_fn(const CirModule *m, CirFn *f,
                                 const int *all_htab, size_t all_hcap) {
  if (!f || !f->len || !f->next_id || f->next_id > CIR_INLINE_MAX_CALLER_IDS) return false;
  size_t n = (size_t)f->next_id + 1u;
  const char **sym_of = calloc(n, sizeof *sym_of);
  uint8_t *func_sym = calloc(n, 1);
  if (!sym_of || !func_sym) {
    free(sym_of);
    free(func_sym);
    return false;
  }

  bool changed = false;
  for (size_t b = 0; b < f->len; b++) {
    CirBlock *bb = &f->blocks[b];
    for (size_t k = 0; k < bb->len; k++) {
      CirInst *i = &bb->inst[k];
      if (i->op == CIR_SYMBOL && i->id && i->id < n && i->sym && !i->sym_imm) {
        sym_of[i->id] = i->sym;
        func_sym[i->id] = (i->subop & CIR_SYM_FUNC) != 0;
      } else if (i->op == CIR_CAST && i->id && i->id < n &&
                 i->type.kind == CIR_PTR && i->a < n && sym_of[i->a]) {
        sym_of[i->id] = sym_of[i->a];
        func_sym[i->id] = func_sym[i->a];
      } else if (i->op == CIR_CALL && !i->sym && i->a && i->a < n && !i->b &&
                 sym_of[i->a] &&
                 !(i->call_flags & (CIR_CALL_VARIADIC | CIR_CALL_MS_ABI |
                                    CIR_CALL_RETURNS_TWICE | CIR_CALL_PRESERVE_NONE |
                                    CIR_CALL_MUSTTAIL))) {
        int idx = cir_name_index_lookup(m, all_htab, all_hcap, sym_of[i->a]);
        if (idx >= 0) {
          const CirFn *target = m->fns[idx];
          if (!target || target->variadic || target->ms_abi || target->preserve_none)
          continue;
          if (!cir_type_identical(target->result, i->type)) continue;
          if (target->nparams != cir_nargs(i)) continue;
          const CirType *at = cir_arg_types(i);
          bool match = true;
          for (size_t p = 0; p < target->nparams; p++) {
            if (!at || !cir_type_identical(target->params[p], at[p])) {
              match = false;
              break;
            }
          }
          if (!match) continue;
          i->sym = target->name;
          i->a = 0;
          if (target->internal && !target->noipa && !target->weak && !target->section)
          i->call_flags |= CIR_CALL_PRIVATE_DIRECT;
          changed = true;
        } else if (func_sym[i->a]) {
          const CirVisibility *vis = cir_symbol_visibility(m, sym_of[i->a]);
          if (vis && vis->weak_undefined) continue;
          i->sym = sym_of[i->a];
          i->a = 0;
          changed = true;
        }
      }
    }
  }
  free(func_sym);
  free(sym_of);
  return changed;
}
