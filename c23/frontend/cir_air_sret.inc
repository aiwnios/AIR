/* SysV sret storage must not overlap any other object visible to the
 * producing call. Prove this for a whole entry local, including all loop
 * iterations. Taking its address in an earlier iteration can otherwise
 * expose the *old* value to the producer through an unrelated argument. */
static bool sret_private(const Fn *s, const CirFn *fn, CirId home,
                         const CirInst *producer, const CirBlock *return_block) {
  if (!home || home >= fn->next_id || fn->next_id > 8192 || fn->gnu_setjmp || fn->has_alloca ||
      fn->variadic || fn->ms_abi || fn->noipa) return false;
  uint8_t derived[8192];
  memset(derived, 0, fn->next_id);
  derived[home] = 1;
  bool leaf = true;
  if (return_block)
    for (size_t b = 0; b < fn->len; b++)
      for (size_t k = 0; k < fn->blocks[b].len; k++)
        if (fn->blocks[b].inst[k].op == CIR_CALL) leaf = false;
  bool writing = false;
  unsigned consumers = 0;
  /* A field address may be held in a private pointer variable. Track
   * such slots separately and require every access to be a pointer load
   * or a store of another derived address. No alias of the slot itself. */
  uint8_t slot[8192];
  memset(slot, 0, fn->next_id);
  /* Missed non-RPO derivations fail the complete use check below. */
  for (size_t b = 0; b < fn->len; b++) {
    const CirBlock *bb = fn->blocks + b;
    for (size_t k = 0; k < bb->len; k++) {
      const CirInst *i = bb->inst + k;
      if (!b && i->op == CIR_LOCAL && i->imm == 8) slot[i->id] = 1;
      if (i->op == CIR_PTRADD && derived[i->a]) derived[i->id] = 1;
      if (i->op == CIR_STORE && derived[i->b] && slot[i->a]) slot[i->a] = 2;
      if (i->op == CIR_LOAD && slot[i->a] == 2) derived[i->id] = 1;
    }
  }
  for (size_t b = 0; b < fn->len; b++) {
    const CirBlock *bb = fn->blocks + b;
    for (size_t k = 0; k < bb->len; k++) {
      const CirInst *i = bb->inst + k;
      if ((writing && i->op == CIR_CALL) || i->op == CIR_ASM ||
          i->op == CIR_FRAME_ADDRESS || i->op == CIR_RETURN_ADDRESS ||
          i->op == CIR_INDIRECT_JUMP || cir_returns_twice(i)) return false;
      if (producer && i != producer + 1 &&
          (i->a == producer->id || i->b == producer->id)) return false;
      for (size_t n = 0; n < cir_nargs(i); n++) {
        CirId arg = cir_arg(i,n);
        if (producer && arg == producer->id) return false;
        if (slot[arg] == 2) return false;
        if (!derived[arg]) continue;
        /* A separate, non-preemptible consumer may read the buffer, but
         * must not retain its address. No transitive calls in that proof. */
        if (!producer || i == producer || i->op != CIR_CALL || !cir_arg_types(i)) return false;
        if (cir_arg_types(i)[n].kind == CIR_AGG) continue; /* by value */
        if (++consumers > 8 || !cir_private_direct_call(i) || cir_arg_types(i)[n].kind != CIR_PTR)
          return false;
        int idx = cir_eff_lookup(s->callee_effects, i->sym);
        if (idx < 0) return false;
        const CirFn *callee = s->module->fns[idx];
        if (!callee->len) return false;
        CirId param = 0;
        for (size_t j = 0; j < callee->blocks[0].len; j++) {
          const CirInst *p = &callee->blocks[0].inst[j];
          if (p->op == CIR_PARAM && p->imm == n) {
            if (param || p->type.kind != CIR_PTR) return false;
            param = p->id;
          }
        }
        if (!sret_private(s, callee, param, NULL, NULL)) return false;
      }
      bool a = derived[i->a], d = derived[i->b];
      if (slot[i->b] == 2) return false;
      if (slot[i->a] == 2) {
        if (i->type.kind != CIR_PTR || i->type.size != 8 || i->type.flags ||
            !((i->op == CIR_LOAD && derived[i->id]) || (i->op == CIR_STORE && d))) return false;
        continue;
      }
      if (!a && !d) continue;
      if (i->type.flags & (CIR_VOLATILE | CIR_ATOMIC | CIR_SEG_MASK)) return false;
      if (i->op == CIR_PTRADD && !d && i->id && derived[i->id]) continue;
      if (return_block) {
        /* SysV requires disjoint result storage. A leaf may also read
         * its own fields during construction, but the address itself
         * must never be compared or captured. */
        if ((!leaf && bb != return_block) || d) return false;
        if (i->op == CIR_RETURN && i->a == home) continue;
        if (leaf && i->op == CIR_LOAD) continue;
        if (i->op == CIR_STORE || i->op == CIR_COPY) { writing = true; continue; }
        return false;
      }
      if (producer && i->op == CIR_RETURN && i->a == home && bymemory(fn->result)) continue;
      if ((i->op == CIR_LOAD || i->op == CIR_STORE) && !d) continue;
      if (i->op == CIR_COPY || i->op == CIR_VECTOR_LANE || i->op == CIR_VECTOR_BLENDV)
        continue;
      return false;
    }
  }
  return true;
}

static bool sret_local(const CirFn *fn, CirId id, CirType t, bool callee) {
  if (!id || t.kind != CIR_AGG || t.size <= 8 || !bymemory(t) || t.abi ||
      (t.flags & (CIR_VOLATILE | CIR_ATOMIC | CIR_SEG_MASK))) return false;
  const CirBlock *entry = fn->blocks;
  for (size_t k = 0; k < entry->len; k++) {
    const CirInst *i = entry->inst + k;
    if (i->id == id)
      return i->op == CIR_LOCAL && i->imm == t.size &&
             (callee ? i->hi <= t.align : i->hi >= t.align);
  }
  return false;
}

/* The back end already stores both INTEGER results to a fixed frame
 * displacement. Use the final local for that home, avoiding a full-width
 * reload from two narrow stores without extending any live ranges. */
static bool pair_result_call(const Fn *s, const CirInst *call) {
  return s->module && s->module->pair_leaves && !s->placement && !s->src->preserve_none &&
         call->sym && !(call->call_flags & ~CIR_CALL_PRIVATE_DIRECT) && pair_type(call->type);
}

static bool pair_result_local(const Fn *s, const CirInst *call, const CirInst *copy,
                              unsigned *budget) {
  if (!pair_result_call(s, call) || !pair_type(copy->type) || !copy->a || copy->id || !*budget)
    return false;
  --*budget;
  const CirBlock *entry = s->src->blocks;
  for (size_t k = 0; k < entry->len; k++) {
    const CirInst *i = entry->inst + k;
    if (i->id == copy->a)
      return i->op == CIR_LOCAL && i->imm == 16 && i->hi == 8 &&
             (i->subop & CIR_LOCAL_PLAIN_RECORD) && !(i->subop & CIR_LOCAL_ADDR_TAKEN);
  }
  return false;
}

static void plan_sret(Fn *s) {
  const CirFn *fn = s->src;
  if (!s->scoped_mem2reg || !s->promote_entry_locals || s->llvm_module ||
      s->target != CIR_TARGET_X86_64 || s->debug || fn->ms_abi || fn->gnu_setjmp || fn->next_id > 8192) return;
  const CirBlock *ret = NULL;
  unsigned nreturns = 0, budget = 16, pair_budget = 8;
  for (size_t b = 0; b < fn->len; b++) {
    const CirBlock *bb = fn->blocks + b;
    if (bb->inst[bb->len-1].op == CIR_RETURN) { ret = bb; nreturns++; }
    for (size_t k = 0; budget && k + 1 < bb->len; k++) {
      const CirInst *i = bb->inst + k, *copy = i + 1;
      if (i->op != CIR_CALL || !i->id || cir_ms_abi(i)) continue;
      /* A wrapper returning a call verbatim can pass through its own
       * hidden pointer. SysV already requires disjoint result storage. */
      if (copy->op == CIR_RETURN && copy->a == i->id && bymemory(fn->result) &&
          bymemory(i->type) && !fn->result.abi && !i->type.abi &&
          fn->result.size == i->type.size && fn->result.align >= i->type.align &&
          !((fn->result.flags | i->type.flags) & (CIR_VOLATILE | CIR_ATOMIC))) {
        s->values[i->id].sret_dest = UINT_MAX;
        continue;
      }
      if (copy->op != CIR_COPY || (copy->type.flags & (CIR_VOLATILE | CIR_ATOMIC | CIR_SEG_MASK)) ||
          copy->b != i->id || copy->type.size != i->type.size) continue;
      if (sret_local(fn, copy->a, i->type, false)) budget--;
      else if (!pair_result_local(s, i, copy, &pair_budget)) continue;
      if (sret_private(s, fn, copy->a, i, NULL)) {
        s->values[i->id].sret_dest = copy->a;
        s->values[copy->a].vec_local_cand = false;
      }
    }
  }
  if (nreturns == 1) {
    CirId id = ret->inst[ret->len-1].a;
    if (sret_local(fn, id, fn->result, true) && sret_private(s, fn, id, NULL, ret)) {
      s->return_local = id;
      s->values[id].vec_local_cand = false;
    }
  }
}
