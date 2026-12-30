/* Sound lexical-scope and single-block CIR_LOCAL frame-slot coloring.
 *
 * All fixed-size C locals are hoisted to CIR entry block 0 for mem2reg and
 * rematerialization. Without coloring, disjoint lexical scopes (e.g. per-opcode
 * structs/arrays in a giant switch or computed-goto interpreter) stack linearly
 * in frame_size.
 *
 * Proof rules (all checked before mutating any Value or frame_size):
 * 1. Lexical scope tree (C23 §6.2.4p6): locals in sibling lexical scopes cannot
 *    have overlapping lifetimes, even when address-taken inside their scope.
 *    Entry-block uses widen to root scope 0, and CIR inlining only nests a
 *    callee scope under blocks[b].scope when b has a single unmixed scope.
 * 2. Same-scope single-block non-escaping locals: a local whose address never
 *    escapes (only direct LOAD/STORE/COPY/const-PTRADD), is accessed in only
 *    one non-entry block b, and whose first access in b fully overwrites the
 *    object cannot carry a value across blocks and gets a virtual child scope
 *    keyed by (scope, b).
 * 3. Dead locals (0 uses, not exported/return_local) consume 0 frame bytes.
 * 4. Tree layout runs in O(nscopes + nlocals): siblings share the exact same
 *    parent high-water mark, preserving alignment and exact negative offsets. */

static void plan_frame_coloring(Fn *s) {
  const CirFn *c = s->src;
  if (!s->f.is_aot || !c->len || !c->blocks[0].len || c->next_id <= 1 ||
      c->gnu_setjmp || c->has_alloca || s->f.has_setjmp ||
      s->llvm_module || s->pair || s->code_model == CIR_ABSOLUTE_KERNEL)
    return;

  /* Abort conservatively if frame introspection or returns_twice is present. */
  for (size_t b = 0; b < c->len; b++) {
    const CirBlock *bb = &c->blocks[b];
    for (size_t k = 0; k < bb->len; k++) {
      const CirInst *i = &bb->inst[k];
      if (i->op == CIR_FRAME_ADDRESS || i->op == CIR_GNU_SETJMP ||
          cir_returns_twice(i))
        return;
    }
  }

  /* Collect entry-block CIR_LOCALs that will actually allocate stack storage. */
  const CirBlock *eb = &c->blocks[0];
  unsigned nloc = 0;
  for (size_t k = 0; k < eb->len; k++) {
    const CirInst *i = &eb->inst[k];
    if (i->op != CIR_LOCAL || !i->id || i->id >= c->next_id) continue;
    const Value *v = &s->values[i->id];
    if (i->id == s->return_local || v->virtual_local || v->scalar_writer ||
        v->block_value ||
        (s->dispatch_word && s->dispatch_word[i->id].value == UINT_MAX) ||
        (s->regword_local && s->regword_local[i->id].width))
      continue;
    uint64_t align = i->hi ? i->hi : 1;
    if ((align & (align - 1)) || align > INT_MAX || i->imm > INT_MAX) return;
    nloc++;
  }
  if (nloc < 2) return;

  typedef struct {
    CirId id;
    uint64_t size, align, need;
    uint32_t scope;
    unsigned only_block;
    unsigned uses;
    uint8_t escaped;
    uint8_t first_access; /* 0=none, 1=read/partial, 2=full-overwrite */
    uint8_t subop;
    int next;
  } FrameObj;

  FrameObj *objs = calloc(nloc, sizeof *objs);
  uint32_t *id_to_obj = calloc(c->next_id, sizeof *id_to_obj); /* 1-based */
  CirId *ptr_root = calloc(c->next_id, sizeof *ptr_root);
  if (!objs || !id_to_obj || !ptr_root) {
    free(objs); free(id_to_obj); free(ptr_root);
    return;
  }

  unsigned idx = 0;
  for (size_t k = 0; k < eb->len; k++) {
    const CirInst *i = &eb->inst[k];
    if (i->op != CIR_LOCAL || !i->id || i->id >= c->next_id) continue;
    const Value *v = &s->values[i->id];
    if (i->id == s->return_local || v->virtual_local || v->scalar_writer ||
        v->block_value ||
        (s->dispatch_word && s->dispatch_word[i->id].value == UINT_MAX) ||
        (s->regword_local && s->regword_local[i->id].width))
      continue;
    uint64_t align = i->hi ? i->hi : 1;
    uint64_t need = i->imm + (align > 8 ? align - 1 : 0);
    need = (need + 7) & ~UINT64_C(7);
    if (!need) need = 8;
    uint32_t sc = (c->local_scope && i->id < c->local_scope_cap &&
                   c->local_scope[i->id] <= c->nscopes)
                      ? c->local_scope[i->id] : 0u;
    objs[idx] = (FrameObj){
        .id = i->id, .size = i->imm, .align = align, .need = need,
        .scope = sc, .subop = i->subop, .next = -1,
    };
    id_to_obj[i->id] = idx + 1u;
    ptr_root[i->id] = i->id;
    idx++;
  }

  /* Track constant-offset CIR_PTRADD chains derived from candidate locals,
   * then scan every use across all blocks to verify/widen scopes and check
   * escape + single-block full-overwrite properties. */
  uint8_t *is_const = calloc(c->next_id, 1);
  if (!is_const) {
    free(objs); free(id_to_obj); free(ptr_root);
    return;
  }
  for (size_t b = 0; b < c->len; b++) {
    const CirBlock *bb = &c->blocks[b];
    for (size_t k = 0; k < bb->len; k++) {
      const CirInst *i = &bb->inst[k];
      if (!i->id || i->id >= c->next_id) continue;
      if (i->op == CIR_CONST) is_const[i->id] = 1;
      else if (i->op == CIR_PTRADD && i->a < c->next_id && i->b < c->next_id &&
               ptr_root[i->a] && is_const[i->b])
        ptr_root[i->id] = ptr_root[i->a];
      else if (i->op == CIR_CAST && i->a < c->next_id && ptr_root[i->a])
        ptr_root[i->id] = ptr_root[i->a];
    }
  }
  free(is_const);

  for (size_t b = 0; b < c->len; b++) {
    const CirBlock *bb = &c->blocks[b];
    for (size_t k = 0; k < bb->len; k++) {
      const CirInst *i = &bb->inst[k];
      if (i->op == CIR_LOCAL) continue;

      /* Helper macro to record a use of operand op in role `safe_addr`. */
#define FC_TOUCH(op_id_, safe_addr_, is_full_write_) do { \
        CirId op_id__ = (op_id_); \
        if (op_id__ && op_id__ < c->next_id && ptr_root[op_id__]) { \
          CirId root__ = ptr_root[op_id__]; \
          unsigned oi__ = id_to_obj[root__]; \
          if (oi__) { \
            FrameObj *o__ = &objs[oi__ - 1u]; \
            o__->uses++; \
            if (b == 0) o__->scope = 0u; \
            if (!o__->only_block) o__->only_block = (unsigned)b + 1u; \
            else if (o__->only_block != (unsigned)b + 1u) o__->only_block = UINT_MAX; \
            if (!(safe_addr_)) o__->escaped = 1; \
            if (i->op != CIR_PTRADD && !o__->first_access) \
              o__->first_access = (is_full_write_) ? 2u : 1u; \
          } \
        } \
      } while (0)

      bool non_vol_atom = !(i->type.flags & (CIR_VOLATILE | CIR_ATOMIC));
      if (i->op == CIR_PTRADD && i->id && i->id < c->next_id && ptr_root[i->id]) {
        FC_TOUCH(i->a, true, false);
        FC_TOUCH(i->b, false, false);
      } else if (i->op == CIR_LOAD) {
        FC_TOUCH(i->a, non_vol_atom, false);
      } else if (i->op == CIR_STORE) {
        bool fw = non_vol_atom && i->a < c->next_id && id_to_obj[i->a] &&
                  i->type.size == objs[id_to_obj[i->a] - 1u].size;
        FC_TOUCH(i->a, non_vol_atom, fw);
        FC_TOUCH(i->b, false, false);
      } else if (i->op == CIR_COPY) {
        bool fw = non_vol_atom && i->a < c->next_id && id_to_obj[i->a] &&
                  i->type.size == objs[id_to_obj[i->a] - 1u].size;
        FC_TOUCH(i->a, non_vol_atom, fw);
        FC_TOUCH(i->b, non_vol_atom, false);
      } else {
        FC_TOUCH(i->a, false, false);
        FC_TOUCH(i->b, false, false);
        if (i->op == CIR_SELECT) FC_TOUCH(i->yes, false, false);
      }
      for (size_t n = 0; n < cir_nargs(i); n++)
        FC_TOUCH(cir_arg(i, n), false, false);
      const CirAsm *ca = cir_assembly(i);
      if (ca) {
        for (size_t n = 0; n < ca->nops; n++) {
          FC_TOUCH(ca->ops[n].address, false, false);
          FC_TOUCH(ca->ops[n].value, false, false);
        }
      }
#undef FC_TOUCH
    }
  }

  /* Assign virtual child scopes for non-escaping locals confined to one
   * non-entry block with a full overwrite before any read (catches unbraced
   * switch cases and unpromoted single-block scalars/arrays). */
  uint32_t base_scopes = c->nscopes + 1u;
  uint32_t max_vscopes = nloc;
  uint32_t *vparent = malloc(((size_t)base_scopes + max_vscopes) * sizeof *vparent);
  uint32_t *vblock = calloc(max_vscopes, sizeof *vblock);
  uint32_t *vorig = calloc(max_vscopes, sizeof *vorig);
  if (!vparent || !vblock || !vorig) {
    free(vparent); free(vblock); free(vorig);
    free(objs); free(id_to_obj); free(ptr_root);
    return;
  }
  vparent[0] = 0;
  for (uint32_t sc = 1; sc <= c->nscopes; sc++)
    vparent[sc] = c->scope_parent ? c->scope_parent[sc] : 0u;
  uint32_t total_scopes = base_scopes;

  /* Mark scopes that have any descendant scope containing a frame local.
   * Only leaf scopes (no descendant locals) may subdivide single-block
   * non-escaping locals into virtual per-block children; otherwise a virtual
   * child of an ancestor scope would become a sibling of a real child scope! */
  uint8_t *has_child_local = calloc(base_scopes, 1);
  if (has_child_local) {
    for (unsigned i = 0; i < nloc; i++) {
      if (!objs[i].uses) continue;
      uint32_t sc = objs[i].scope;
      while (sc && sc < base_scopes) {
        uint32_t p = vparent[sc];
        if (has_child_local[p]) break;
        has_child_local[p] = 1;
        sc = p;
      }
    }
  }

  /* Map (parent_scope, block) -> virtual scope id using a small open-addressed
   * hash table so this stays O(nloc) even on huge switch functions. */
  unsigned hcap = 16;
  while (hcap < nloc * 2u) hcap *= 2u;
  uint64_t *hkey = calloc(hcap, sizeof *hkey);
  uint32_t *hval = calloc(hcap, sizeof *hval);
  if (has_child_local && hkey && hval) {
    unsigned hmask = hcap - 1u;
    for (unsigned i = 0; i < nloc; i++) {
      FrameObj *o = &objs[i];
      if (!o->uses || o->escaped || o->only_block <= 1 ||
          o->only_block == UINT_MAX || o->first_access != 2u ||
          has_child_local[o->scope])
        continue;
      uint64_t key = ((uint64_t)(o->scope + 1u) << 32) | (uint64_t)o->only_block;
      unsigned slot = (unsigned)((key * UINT64_C(11400714819323198485)) >> 32) & hmask;
      while (hkey[slot] && hkey[slot] != key) slot = (slot + 1u) & hmask;
      if (!hkey[slot]) {
        uint32_t vid = total_scopes++;
        vparent[vid] = o->scope;
        hkey[slot] = key;
        hval[slot] = vid;
      }
      o->scope = hval[slot];
    }
  }
  free(has_child_local);
  free(hkey); free(hval);
  free(vblock); free(vorig);

  /* Group live locals by scope and lay out the scope tree in one O(S + N) pass.
   * Sibling scopes share their parent's high-water mark top[parent]. */
  int *head = malloc((size_t)total_scopes * sizeof *head);
  uint64_t *top = calloc(total_scopes, sizeof *top);
  if (!head || !top) {
    free(head); free(top); free(vparent);
    free(objs); free(id_to_obj); free(ptr_root);
    return;
  }
  for (uint32_t sc = 0; sc < total_scopes; sc++) head[sc] = -1;

  uint64_t naive_total = 0;
  for (unsigned i = nloc; i-- > 0;) {
    FrameObj *o = &objs[i];
    naive_total += o->need;
    if (!o->uses && !s->values[o->id].exported && !s->values[o->id].fixed_frame) {
      /* Completely unreferenced local: elide frame allocation. */
      s->values[o->id].dead_local = true;
      continue;
    }
    uint32_t sc = o->scope < total_scopes ? o->scope : 0u;
    o->next = head[sc];
    head[sc] = (int)i;
  }

  uint64_t base_frame = (uint64_t)(unsigned)s->f.frame_size;
  uint64_t max_frame = base_frame;
  bool overflow = false;
  for (uint32_t sc = 0; sc < total_scopes && !overflow; sc++) {
    uint64_t cur = (sc == 0) ? base_frame : top[vparent[sc]];
    for (int oi = head[sc]; oi >= 0; oi = objs[oi].next) {
      if (objs[oi].need > (uint64_t)(INT_MAX / 2) - cur) {
        overflow = true;
        break;
      }
      cur += objs[oi].need;
    }
    top[sc] = cur;
    if (cur > max_frame) max_frame = cur;
  }

  /* Commit colored offsets only if no overflow occurred and frame actually shrank
   * (or dead locals were reclaimed). */
  if (!overflow && max_frame <= (uint64_t)(INT_MAX / 2) &&
      max_frame < base_frame + naive_total) {
    for (uint32_t sc = 0; sc < total_scopes; sc++) {
      uint64_t cur = (sc == 0) ? base_frame : top[vparent[sc]];
      for (int oi = head[sc]; oi >= 0; oi = objs[oi].next) {
        FrameObj *o = &objs[oi];
        cur += o->need;
        Value *v = &s->values[o->id];
        v->colored_frame_offset = -(int)cur;
        v->shared_frame_slot = (sc != 0u);
        if (v->fixed_frame || (o->size == 16 && (o->subop & CIR_LOCAL_PLAIN_RECORD)))
          v->fixed_frame_offset = v->colored_frame_offset;
      }
    }
    s->f.frame_size = (int)max_frame;
    s->colored_frame_saved = (unsigned)(base_frame + naive_total - max_frame);
  } else {
    /* Roll back any dead_local marks if we declined. */
    for (unsigned i = 0; i < nloc; i++)
      s->values[objs[i].id].dead_local = false;
  }

  free(head); free(top); free(vparent);
  free(objs); free(id_to_obj); free(ptr_root);
}
