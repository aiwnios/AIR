/* Combine guards on the supplied SSA graph before AX builds live ranges. */
static int x64_ssa_interval_test(const AirFunction *f, const AirSsaDefUse *du,
                                 const AirBlock *b, int accept, AirSsaIntervalGuard *g) {
  unsigned id = b->result;
  if (id < b->start || id >= b->end || du->uses[id] != 1) return 0;
  const AirValue *cmp = &f->v[id];
  if (cmp->op != AIR_ICMP || cmp->form != AIR_FORM_REG || cmp->mode ||
      (unsigned)cmp->aux > AIR_CC_UGE) return 0;
  const AirValue *lim = &f->v[cmp->b];
  unsigned width = air_int_width(f->v[cmp->a].type);
  if ((width != 32 && width != 64) || lim->op != AIR_IMM || lim->aux ||
      lim->symbol_kind || air_int_width(lim->type) != width) return 0;
  *g = (AirSsaIntervalGuard){
      .cmp=id, .value=cmp->a, .limit=cmp->b, .width=width, .accept_cmp=accept,
      .bits=width == 64 ? lim->imm : (uint32_t)lim->imm,
      .cc=accept ? (AirCc)cmp->aux : air_invert_icmp((AirCc)cmp->aux)};
  return 1;
}

static int x64_ssa_interval(AirFunction *f, const AirFlow *flow, const AirSsaDefUse *du,
                            uint32_t k) {
  const AirBlock *head = &f->block[k];
  for (unsigned arm = 0; arm < 2; arm++) {
    unsigned mid = air_flow_edge_at(f, k, arm, NULL, 0);
    unsigned fail = air_flow_edge_at(f, k, arm ^ 1u, NULL, 0);
    if (!mid || mid == k || fail == k || fail == mid ||
        flow->roff[mid+1] - flow->roff[mid] != 1 || air_block_nparams(&f->block[fail])) continue;
    const AirBlock *guard = &f->block[mid];
    if (guard->exit != AIR_JNZ || air_block_nparams(guard)) continue;
    int pass = air_jnz_false(guard, mid) == fail;
    if (!pass && guard->target != fail) continue;
    unsigned success = air_flow_edge_at(f, mid, pass, NULL, 0);
    if (success == fail || success == k || success == mid) continue;
    AirSsaIntervalGuard a, b;
    if (!x64_ssa_interval_test(f, du, head, arm, &a) ||
        !x64_ssa_interval_test(f, du, guard, pass, &b) ||
        a.value != b.value || a.width != b.width) continue;
    int first_upper = air_ssa_interval_upper(&a);
    if (!(first_upper ? air_ssa_interval_lower(&b) :
          air_ssa_interval_lower(&a) && air_ssa_interval_upper(&b))) continue;

    /* Removing the lower-bound failure path must skip no effects or traps. */
    for (unsigned i = guard->start; i < guard->end; i++) {
      const AirValue *v = &f->v[i];
      if (i != b.cmp && v->op != AIR_NOP &&
          !(v->op == AIR_IMM && !v->aux && !v->symbol_kind)) return 0;
    }
    if (!first_upper) {
      if (du->uses[a.limit] != 1 || a.limit < head->start || a.limit >= a.cmp) continue;
      f->v[a.limit] = f->v[b.limit];
    }
    AirCc cc = (first_upper ? a.cc : b.cc) == AIR_CC_SLT ? AIR_CC_ULT : AIR_CC_ULE;
    f->v[a.cmp].aux = arm ? cc : air_invert_icmp(cc);
    f->v[b.cmp] = (AirValue){.op=AIR_IMM, .type=f->v[b.cmp].type, .imm=(unsigned)pass};
    return 1;
  }
  return 0;
}

/* Fold a pure two-arm FP diamond. Preserve the ordered FCMP itself so
 * unordered inputs and equal signed zeroes choose the original arm. */
static int x64_ssa_fp_choice(AirFunction *f, const AirFlow *flow, const AirSsaDefUse *du,
                             uint32_t k) {
  AirBlock *head = &f->block[k];
  uint32_t id = head->result;
  const AirValue *test = &f->v[id];
  if (id < head->start || id >= head->end || test->op != AIR_ZERO || du->uses[id] != 1)
    return 0;
  const AirValue *cmp = &f->v[test->a];
  if (cmp->op != AIR_FCMP || cmp->form != AIR_FORM_REG || cmp->mode) return 0;
  unsigned yes = air_jnz_false(head, k), no = head->target;
  if (!yes || !no || yes == no || yes == k || no == k) return 0;
  const AirBlock *left = &f->block[yes], *right = &f->block[no];
  if (left->exit != AIR_JMP || right->exit != AIR_JMP || left->target != right->target ||
      air_block_nparams(left) || air_block_nparams(right) ||
      flow->roff[yes+1] - flow->roff[yes] != 1 || flow->roff[no+1] - flow->roff[no] != 1)
    return 0;
  for (unsigned i = left->start; i < left->end; i++) if (f->v[i].op != AIR_NOP) return 0;
  for (unsigned i = right->start; i < right->end; i++) if (f->v[i].op != AIR_NOP) return 0;
  unsigned join = left->target;
  if (join == k || join == yes || join == no || air_block_nparams(&f->block[join]) != 1 ||
      flow->roff[join+1] - flow->roff[join] != 2) return 0;
  uint32_t *a = &f->edge_args[f->edge_arg_off[air_block_edge_first(left)]];
  uint32_t *b = &f->edge_args[f->edge_arg_off[air_block_edge_first(right)]];
  if (!((*a == cmp->a && *b == cmp->b) || (*a == cmp->b && *b == cmp->a)) ||
      !air_is_float_type(f->v[*a].type) || f->v[*a].type != f->v[*b].type) return 0;
  f->v[id] = (AirValue){.op=AIR_SELECT, .type=f->v[*a].type, .a=test->a,
                        .b=*a, .c=*b, .line=test->line};
  *a = *b = id;
  head->exit = AIR_JMP;
  head->target = yes;
  head->result = 0;
  air_block_clear_jnz_false(head);
  return 1;
}

static void x64_ssa_guards(AirFunction *f, AirPassState *ps) {
  int intervals = getenv("AIR_SSA_INTERVAL_GUARD_TRIAL") != NULL;
  if (f->nb < 3 || (!intervals && !f->use_avx) || f->branch_prob || f->block_counts ||
      f->x64_debug || f->has_setjmp || f->nasms) return;
  const AirFlow *flow = air_ps_flow_mode(ps, 0);
  AirSsaDefUse du;
  if (!flow || !air_ssa_du_build(f, &du)) return;
  unsigned hits = 0, selects = 0;
  for (unsigned k = 0; k < f->nb; k++) {
    if (!flow->reachable[k] || f->block[k].exit != AIR_JNZ) continue;
    if (intervals && x64_ssa_interval(f, flow, &du, k)) hits++;
    else if (f->use_avx && x64_ssa_fp_choice(f, flow, &du, k)) selects++;
  }
  air_ssa_du_free(&du);
  if (hits || selects) air_pass_invalidate(ps, AIR_MUT_ALL);
  if (hits && getenv("AIR_SSA_INTERVAL_GUARD_TRACE"))
    fprintf(stderr, "SSA_INTERVAL_GUARDS hits=%u blocks=%u values=%u\n", hits, f->nb, f->nv);
}
