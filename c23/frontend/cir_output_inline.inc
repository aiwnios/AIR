/* A helper with many short exits can be too large for the general inliner.
 * Look for a single output parameter written once on each exit. Cloning
 * only the first few tests would repeat work on the longest paths. Clone
 * the complete bounded tree instead, preserving each load and store at
 * its original point. No alias, escape or readonly attributes are changed. */
enum { CIR_OUTPUT_MAX_INSTS = 512, CIR_OUTPUT_MAX_BLOCKS = 31 };

static bool cir_output_screen(const CirFn *src, CirInlineInfo *ci, unsigned *out) {
  if (src->noinline || src->has_alloca || src->preserve_none || src->has_musttail ||
      src->source_heat == FE_HEAT_COLD || !cir_spec_int_type(src->result) ||
      !src->nparams || src->nparams > CIR_SPEC_MAX_PARAMS ||
      src->next_id > CIR_SPEC_MAX_CLONE_IDS) return false;

  CirId params[CIR_SPEC_MAX_PARAMS] = {0};
  uint8_t home[CIR_SPEC_MAX_CLONE_IDS+1] = {0};
  CirId output = 0;
  unsigned count = 0, locals = 0;
  for (size_t j = 0; j < src->len; j++) {
    const CirBlock *bb = &src->blocks[j];
    if (!bb->len || bb->len > CIR_OUTPUT_MAX_INSTS - count) return false;
    count += bb->len;
    const CirInst *end = &bb->inst[bb->len-1];
    bool returning = (j & 1) || j+1 == src->len;
    if (returning) {
      if (end->op != CIR_RETURN) return false;
    } else if (end->op != CIR_BRANCH ||
               !((end->yes == j+2 && end->no == j+3) ||
                 (end->no == j+2 && end->yes == j+3))) return false;

    bool wrote = false;
    for (size_t k = 0; k < bb->len; k++) {
      const CirInst *i = &bb->inst[k];
      if (i->id >= src->next_id || i->a >= src->next_id || i->b >= src->next_id ||
          (i->type.flags & (CIR_VOLATILE | CIR_ATOMIC | CIR_SEG_MASK)) ||
          (i->type.kind != CIR_VOID && i->type.kind != CIR_PTR && !cir_spec_int_type(i->type)))
        return false;
      /* No local address can escape, even through a cast or a return. */
      if (home[i->b] || (home[i->a] && i->op != CIR_LOAD && i->op != CIR_STORE))
        return false;
      switch (i->op) {
      case CIR_LOCAL:
        if (j || ++locals > 8 || i->imm > 8 || i->hi > 8) return false;
        home[i->id] = 1;
        break;
      case CIR_PARAM:
        if (j || i->imm >= src->nparams || !cir_type_identical(i->type, src->params[i->imm]))
          return false;
        params[i->imm] = i->id;
        break;
      case CIR_STORE:
        if (!home[i->a]) {
          if (!returning || wrote || (output && output != i->a)) return false;
          output = i->a;
          wrote = true;
        }
        break;
      case CIR_LOAD: case CIR_CONST: case CIR_CAST: case CIR_PTRADD:
      case CIR_ADD: case CIR_SUB: case CIR_MUL: case CIR_AND: case CIR_OR:
      case CIR_NEG: case CIR_BNOT: case CIR_XOR: case CIR_SHL: case CIR_SHR:
      case CIR_EQ: case CIR_NE: case CIR_GE: case CIR_LE: case CIR_GT: case CIR_LT:
      case CIR_BRANCH: case CIR_RETURN:
        break;
      default: return false;
      }
    }
    if (returning && !wrote) return false;
  }
  *out = 0;
  while (*out < src->nparams && params[*out] != output) ++*out;
  if (!output || *out == src->nparams || src->params[*out].kind != CIR_PTR) return false;
  for (size_t p = 0; p < src->nparams; p++) if (!params[p]) return false;
  *ci = (CirInlineInfo){.fn=src, .eligible=true, .total_insts=count,
                        .nreturns=(unsigned)(src->len/2+1), .nlocals=locals};
  return true;
}

/* Reuse the non-escaped private sites and loop-depth estimate collected
 * for IPA constant propagation. Bound screening as well as code growth. */
static bool cir_output_inline(CirModule *m, const CirSpecCalls *calls, size_t n, bool *touched) {
  bool trace = getenv("AIR_OUTPUT_INLINE_TRACE") != NULL;
  unsigned screened = 0, matched = 0, admitted = 0;
  for (size_t f = 0; f < n && admitted < 2 && screened < 512; f++) {
    CirFn *fn = m->fns[f];
    if (!calls[f].len || fn->len > CIR_INLINE_MAX_CALLER_BLOCKS ||
        fn->next_id > CIR_INLINE_MAX_CALLER_INSTS || fn->noipa || fn->ms_abi ||
        fn->variadic || fn->has_alloca || fn->gnu_setjmp || fn->preserve_none ||
        fn->has_musttail || fn->source_heat == FE_HEAT_COLD) continue;
    uint8_t depths[CIR_INLINE_MAX_CALLER_BLOCKS];
    bool ready = false;
    for (size_t j = 0; j < calls[f].len && screened < 512; j++) {
      const CirSpecSite *site = &calls[f].sites[j];
      const CirInst *call = site->call;
      const CirFn *src = m->fns[site->target];
      if (src == fn || src->len < 9 || !(src->len & 1) || src->len > CIR_OUTPUT_MAX_BLOCKS ||
          src->next_id > CIR_SPEC_MAX_CLONE_IDS ||
          fn->len + src->len + 1 > CIR_INLINE_MAX_CALLER_BLOCKS ||
          call->call_flags != CIR_CALL_PRIVATE_DIRECT || strcmp(call->sym, src->name) ||
          src->x64_vector_on != fn->x64_vector_on || src->x64_vector_off != fn->x64_vector_off)
        continue;
      if (!ready) { cir_spec_block_depths(fn, depths); ready = true; }
      if (!depths[site->block]) continue;
      screened++;
      CirInlineInfo ci;
      unsigned out;
      if (!cir_output_screen(src, &ci, &out) || !cir_inline_site_ok(fn, call, &ci)) continue;
      matched++;
      /* Prefer a local output immediately consumed by the caller. This is
       * solely a cost signal. Other pointers may still alias that local. */
      CirId slot = cir_arg(call,out);
      size_t pos = call - fn->blocks[site->block].inst;
      const CirBlock *block = &fn->blocks[site->block];
      if (pos+1 >= block->len || block->inst[pos+1].op != CIR_LOAD ||
          block->inst[pos+1].a != slot || !cir_spec_int_type(block->inst[pos+1].type)) continue;
      bool local = false;
      for (size_t k = 0; k < fn->blocks[0].len; k++) {
        const CirInst *i = &fn->blocks[0].inst[k];
        if (i->op == CIR_LOCAL && i->id == slot && i->imm == block->inst[pos+1].type.size)
          local = true;
      }
      if (!local) continue;
      size_t cost = ci.total_insts;
      for (size_t b = 0; b < fn->len; b++) cost += fn->blocks[b].len;
      if (cost > CIR_INLINE_MAX_CALLER_INSTS) continue;

      size_t old_len = fn->len;
      if (!cir_inline_one(fn, site->block, pos, &ci, NULL))
        fe_error(src->loc, "output inline splice failed");
      /* Keep the tests next to their call site, with a single continuation. */
      unsigned order[CIR_INLINE_MAX_CALLER_BLOCKS];
      for (unsigned b = 0; b < fn->len; b++) order[b] = b+1;
      order[old_len-1] = UINT_MAX;
      order[fn->len-1] = order[site->block];
      order[site->block] = (unsigned)old_len;
      cir_join_forward(fn, order);
      if (trace) fprintf(stderr, "AIR_OUTPUT_INLINE %s -> %s exits=%u cost=%u depth=%u\n",
                         fn->name, src->name, ci.nreturns, ci.total_insts, depths[site->block]);
      if (touched) touched[f] = true;
      admitted++;
      break; /* Site pointers for this caller are now invalid. */
    }
  }
  if (trace) fprintf(stderr, "AIR_OUTPUT_INLINE screened=%u matched=%u admitted=%u\n",
                     screened, matched, admitted);
  return admitted != 0;
}
