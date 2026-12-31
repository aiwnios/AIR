static void cdead_mark(bool *live,CB *queue,size_t *tail,CB id) {
  if (!live[id]) {
    live[id] = true;
    queue[(*tail)++] = id;
  }
}
/* A sequence of ordinary extended-asm instructions cannot define an ELF
   symbol, switch sections or supply an alternate entry. Inspect each complete
   statement: never let one recognized mnemonic bless a following directive,
   label, assembler macro or branch. Only used for CFG-proven dead blocks. */
static bool cdiscardable_dead_asm(const CirAsm *a) {
  if (!a||a->labels.len)return false;
  /* A standalone x86 trap has no operands, labels or object-level side
     effects. In particular, debug macros often use the basic asm spelling.
     Match the entire fragment; "int3; .pushsection ..." is still opaque. */
  if (!a->nops) {
    const char *p = a->text+strspn(a->text," \t\r\n");
    size_t n = strcspn(p," \t\r\n"), end = n+strspn(p+n," \t\r\n");
    if (!p[end]&&((n==4&&!memcmp(p,"int3",4))||(n==3&&!memcmp(p,"ud2",3))))return true;
  }
  if (!a->extended)return false;
  static const char *const ops[] = {
    "lea", "mov", "add", "sub", "sbb", "and", "or", "xor", "cmp", "test"
  };
  const char *p = a->text;
  for (;;) {
    p += strspn(p," \t;\n");
    if (!*p)return true; /* also handles an unreachable compiler barrier */
    size_t n = strspn(p,"abcdefghijklmnopqrstuvwxyz");
    if (!n||(p[n]!=' '&&p[n]!='\t'))return false;
    bool known = false;
    for (size_t i=0;i<sizeof(ops)/sizeof(*ops);i++) {
      size_t k = strlen(ops[i]);
      if ((n==k||(n==k+1&&strchr("bwlq",p[k])))&&!memcmp(p,ops[i],k)) {
        known = true;
        break;
      }
    }
    if (!known)return false;
    p += n;
    p += strspn(p,"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789_%.$,+-()[]* \t");
    if (*p&&*p!=';'&&*p!='\n')return false;
  }
}
static CB cdead_root(CB *parent,CB x) {
  while (parent[x]!=x) {
    parent[x] = parent[parent[x]];
    x = parent[x];
  }
  return x;
}
static void cdead_join(CB *parent,CB a,CB b) {
  if (a&&b&&parent[a]&&parent[b])parent[cdead_root(parent,a)] = cdead_root(parent,b);
}
static void cdead_dep(CB *parent,bool *seed,CB *producer,CB user,CV operand) {
  CB def = producer[operand];
  if (!def||!parent[def])return;
  if (parent[user])cdead_join(parent,user,def);
  else seed[def] = true;
}
/* Treat opaque asm as an object-level root, not as evidence that *every*
   dead path is externally reachable. Keep its whole dead component, including
   predecessors, successors and shared CIR value definitions. A return/join
   in live code does not connect two otherwise independent dead regions. */
static void ckeep_asm_components(CirFn *f,bool *live) {
  CB *parent = fe_alloc((f->len+1)*sizeof(*parent));
  CB *producer = fe_alloc(f->next_id*sizeof(*producer));
  bool *seed = fe_alloc((f->len+1)*sizeof(*seed));
  for (CB j=1;j<=f->len;j++) {
    if (!live[j])parent[j] = j;
    CirBlock *b = &f->blocks[j-1];
    for (size_t k=0;k<b->len;k++)if (b->inst[k].id)producer[b->inst[k].id] = j;
  }
  for (CB j=1;j<=f->len;j++) {
    CirBlock *b = &f->blocks[j-1];
    for (size_t k=0;k<b->len;k++) {
      const CirInst *i = &b->inst[k];
      if (i->op==CIR_JUMP||i->op==CIR_BRANCH)cdead_join(parent,j,i->yes);
      if (i->op==CIR_BRANCH)cdead_join(parent,j,i->no);
      if (i->op==CIR_SWITCH) {
        const CirSwitch *d = i->dispatch;
        cdead_join(parent,j,d->fallback);
        for (size_t n=0;n<d->count;n++)cdead_join(parent,j,d->cases[n].target);
      }
      cdead_dep(parent,seed,producer,j,i->a);
      cdead_dep(parent,seed,producer,j,i->b);
      for (size_t n=0;n<cir_nargs(i);n++)cdead_dep(parent,seed,producer,j,cir_arg(i,n));
      if (i->op==CIR_ASM) {
        if (!live[j]&&!cdiscardable_dead_asm(i->asm_data))seed[j] = true;
        for (size_t n=0;n<i->asm_data->nops;n++) {
          cdead_dep(parent,seed,producer,j,i->asm_data->ops[n].address);
          cdead_dep(parent,seed,producer,j,i->asm_data->ops[n].value);
        }
      }
    }
  }
  for (CB j=1;j<=f->len;j++)if (seed[j])seed[cdead_root(parent,j)] = true;
  for (CB j=1;j<=f->len;j++)if (parent[j]&&seed[cdead_root(parent,j)])live[j] =
      true;
  free(parent);
  free(producer);
  free(seed);
}
static void cprune_unreachable(CirFn *f) {
  bool *live = fe_alloc((f->len+1)*sizeof(*live));
  CB *queue = fe_alloc((f->len+1)*sizeof(*queue));
  size_t head = 0, tail = 0;
  cdead_mark(live,queue,&tail,1);
  /* Computed gotos may enter address-taken labels independently of a
     structured predecessor. Keep their entire reachable continuation. */
  for (size_t j=0;j<f->len;j++)if (f->blocks[j].len&&f->blocks[j].inst[0].op==CIR_LABEL_MARK)
  cdead_mark(live,queue,&tail,(CB)j+1);
  while (head<tail) {
    const CirBlock *b = &f->blocks[queue[head++]-1];
    if (!b->len) {
      free(live);
      free(queue);
      return;
    } /* malformed CIR diagnosed by its normal verifier */
    const CirInst *term = &b->inst[b->len-1];
    if (term->op==CIR_JUMP||term->op==CIR_BRANCH)cdead_mark(live,queue,&tail,term->yes);
    if (term->op==CIR_BRANCH)cdead_mark(live,queue,&tail,term->no);
    if (term->op==CIR_SWITCH) {
      const CirSwitch *d = term->dispatch;
      cdead_mark(live,queue,&tail,d->fallback);
      for (size_t n=0;n<d->count;n++)cdead_mark(live,queue,&tail,d->cases[n].target);
    }
  }
  /* Naked assembly can leave symbols/sections needed by other fragments.
     Do not infer the absence of that contract from ordinary CFG edges. */
  bool opaque = false;
  for (size_t j=0;j<f->len&&!opaque;j++)if (!live[j+1])for (size_t k=0;k<f->blocks[j].len;k++)
  if (f->blocks[j].inst[k].op==CIR_ASM&&
       !cdiscardable_dead_asm(f->blocks[j].inst[k].asm_data)) {
    opaque = true;
    break;
  }
  if (opaque)ckeep_asm_components(f,live);
  for (size_t j=0;j<f->len;j++)if (!live[j+1]) {
    CirBlock *b = &f->blocks[j];
    if (!b->len)continue;
    b->inst[0] = (CirInst){.op = CIR_UNREACHABLE, .loc = b->inst[0].loc};
    b->len = 1;
  }
  free(live);
  free(queue);
}
