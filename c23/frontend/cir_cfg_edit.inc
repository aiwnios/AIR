/* Shared mechanical CFG edits for the CIR simplification and inlining passes.
 * Callers own graph legality, predecessor counts, budgets and mutation order.
 * These helpers preserve source scope metadata and never modify a shared switch table. */
static bool cir_cfg_merge_jump_body(CirFn *f,CirBlock *b,CirBlock *next,size_t limit) {
  if (!next->len || b->len + next->len > limit) return false;
  size_t need = b->len - 1u + next->len;
  if (need > b->cap) {
    CirInst *buf = realloc(b->inst, 2u * need * sizeof *buf);
    if (!buf) return false;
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
  return true;
}

static void cir_cfg_remap_block_targets(CirInst *i,const CirId *map,bool remap_labels) {
  if (i->op == CIR_JUMP || i->op == CIR_BRANCH ||
      (remap_labels && i->op == CIR_LABEL_ADDR)) i->yes = map[i->yes];
  if (i->op == CIR_BRANCH) i->no = map[i->no];
  if (i->op != CIR_SWITCH || !i->dispatch) return;
  CirSwitch *sw = fe_alloc(sizeof *sw);
  *sw = *i->dispatch;
  CirSwitchCase *cs = fe_alloc(sw->count * sizeof *cs);
  sw->fallback = map[sw->fallback];
  for (size_t c = 0; c < sw->count; c++) {
    cs[c] = sw->cases[c];
    cs[c].target = map[cs[c].target];
  }
  sw->cases = cs;
  i->dispatch = sw;
}
