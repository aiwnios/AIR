/* Native SysV width-65..128 division. Only TUs with actual wide / or %
 * get this local leaf. Signed and unsigned arithmetic share
 * one normalized unsigned kernel. No ABI runtime or cross-TU linkage is required. */
#define WD_NAME ".L.c23.wide.divmod"
static bool wide_divmod_eligible(const CirFn *f){return !f->ms_abi&&!f->preserve_none&&!f->gnu_setjmp;}
static bool wd_named(const char *s){return s&&(!strncmp(s,WD_NAME,sizeof(WD_NAME)-1u)||!strcmp(s,".text.c23.wide.divmod"));}
static const char *wide_divmod_symbol(const CirModule *m){
  /* Avoid introducing a local definition for any preexisting spelling. Raw
   * assembler directives/labels can change bindings in ways CIR can't see. */
  for(size_t j=0;j<m->len;j++){
    const CirFn *f=m->fns[j]; if(wd_named(f->name)||wd_named(f->section))return NULL;
    for(size_t b=0;b<f->len;b++)for(size_t k=0;k<f->blocks[b].len;k++){
      const CirInst *i=&f->blocks[b].inst[k];
      if(wd_named(cir_symbol(i)))return NULL;
      if(i->op==CIR_ASM && (!object_neutral_template(i->asm_data->text)))return NULL;
    }
  }
  for(size_t j=0;j<m->nlinks;j++)if(wd_named(m->links[j].name)||wd_named(m->links[j].target))return NULL;
  for(size_t j=0;j<m->nvisibility;j++)if(wd_named(m->visibility[j].name))return NULL;
  for(size_t j=0;j<m->ndata;j++){
    const CirData *d=&m->data[j];if(wd_named(d->name)||wd_named(d->section))return NULL;
    for(size_t k=0;k<d->nrelocs;k++)if(wd_named(d->relocs[k].symbol)||wd_named(d->relocs[k].subtract))return NULL;
  }
  return WD_NAME;
}

/* A frontend parameter shadow normally copies the incoming pair into a
 * local, then reloads it into another immutable pair. For a small, single
 * straight-line block prove EVERY use before forwarding: one matching
 * parameter store, then only full matching reads, no address exposure,
 * debug, CFI, physical introspection, raw asm, calls or hidden operands.
 * No frame alias analysis or cross-block dominance assumptions are needed. */
static void plan_wide_divmod_params(Fn *s){
  const CirFn *f=s->src;
  if(f->len!=1||f->next_id>256||f->has_alloca||f->variadic||f->gnu_setjmp||
     f->ms_abi||f->preserve_none||s->pair||s->debug||s->f.x64_cfi||s->placement)return;
  uint8_t seen[256]={0},home[256]={0},param[256]={0},read[256]={0};
  CirId writer[256]={0};bool has_div=false;
  for(size_t k=0;k<f->blocks[0].len;k++){
    const CirInst *i=f->blocks[0].inst+k;CirId id=i->id,a=i->a,b=i->b;
    if(id>=f->next_id||a>=f->next_id||b>=f->next_id||
       (id&&seen[id])||(a&&!seen[a])||(b&&!seen[b]))return;
    if(id)seen[id]=1;
    if(i->type.flags&(CIR_VOLATILE|CIR_ATOMIC|CIR_SEG_MASK))return;
    switch(i->op){
    case CIR_LOCAL:
      if(i->imm==16&&i->hi==16&&!(i->subop&CIR_LOCAL_ADDR_TAKEN))home[id]=1;
      break;
    case CIR_PARAM:
      if(awide(i->type)&&!(i->type.flags&~CIR_UNSIGNED))param[id]=1;
      break;
    case CIR_DIV:case CIR_MOD:has_div|=awide(i->type);break;
    case CIR_SELECT:
      if(i->yes>=f->next_id||!seen[i->yes])return;
      home[i->yes]=0;break;
    case CIR_CONST:case CIR_LOAD:case CIR_STORE:case CIR_CAST:case CIR_RETURN:
    case CIR_ADD:case CIR_SUB:case CIR_MUL:case CIR_SHL:case CIR_SHR:case CIR_AND:
    case CIR_OR:case CIR_XOR:case CIR_NEG:case CIR_BNOT:case CIR_EQ:case CIR_NE:
    case CIR_LT:case CIR_LE:case CIR_GT:case CIR_GE:case CIR_PTRADD:break;
    default:return;
    }
    if(b)home[b]=0;
    if(!a||!home[a])continue;
    if(i->op==CIR_STORE&&!writer[a]&&param[b]&&cir_type_identical(i->type,s->values[b].type))
      writer[a]=b;
    else if(i->op==CIR_LOAD&&writer[a]&&cir_type_identical(i->type,s->values[writer[a]].type))
      read[a]=1;
    else home[a]=0;
  }
  if(!has_div)return;
  for(CirId id=1;id<f->next_id;id++)if(home[id]&&writer[id]&&read[id]){
    Value *v=&s->values[id];
    if(v->scalar_writer||v->virtual_local||v->block_value||v->fixed_frame||v->exported||
       id==s->return_local)continue;
    v->scalar_writer=writer[id];s->values[writer[id]].wide_param_home=1;
  }
}

/* SysV: nlo=rdi, nhi=rsi, dlo=rdx, dhi=rcx, mode=r8 (bit 0 =
 * remainder, bit 1 = signed); return the selected pair in RDX:RAX. The
 * operands are sign/zero-extended to 128 bits at the wide CIR boundary.
 * No stack access and no callee-saved registers. The standard assembler
 * encodes these mnemonics for textual and integrated-object emission. */
static void emit_wide_divmod(FILE *out,bool cfi){
  fputs("\t.pushsection .text.c23.wide.divmod,\"ax\",@progbits\n"
        "\t.p2align 4\n\t.local " WD_NAME "\n\t.type " WD_NAME ",@function\n"
        WD_NAME ":\n",out);
  if(cfi)fputs("\t.cfi_startproc\n",out);
  /* Work on unsigned absolute magnitudes, even for the signed minimum.
   * Bit 2 records the sign of the selected result: sn^sd for quotient,
   * sn for remainder. There is only one magnitude kernel. */
  fputs("\ttestl $2,%r8d\n\tje " WD_NAME ".magnitude\n"
        "\ttestq %rsi,%rsi\n\tjns " WD_NAME ".npos\n"
        "\tnegq %rdi\n\tadcq $0,%rsi\n\tnegq %rsi\n\txorl $4,%r8d\n"
        WD_NAME ".npos:\n\ttestq %rcx,%rcx\n\tjns " WD_NAME ".magnitude\n"
        "\tnegq %rdx\n\tadcq $0,%rcx\n\tnegq %rcx\n"
        "\ttestl $1,%r8d\n\tjne " WD_NAME ".magnitude\n\txorl $4,%r8d\n"
        WD_NAME ".magnitude:\n\ttestq %rcx,%rcx\n\tjne " WD_NAME ".wide\n",out);
  /* For a one-word divisor issue divq only when RDX < divisor. A high
   * quotient digit, if present, is obtained first by dividing 0:nhi. */
  fputs("\tmovq %rdx,%r9\n\ttestq %r9,%r9\n\tje " WD_NAME ".zero\n"
        "\txorl %r10d,%r10d\n\tmovq %rsi,%rdx\n\tcmpq %r9,%rdx\n\tjb " WD_NAME ".low\n"
        "\tmovq %rdx,%rax\n\txorl %edx,%edx\n\tdivq %r9\n\tmovq %rax,%r10\n"
        WD_NAME ".low:\n\tmovq %rdi,%rax\n\tdivq %r9\n"
        "\ttestl $1,%r8d\n\tjne " WD_NAME ".wordrem\n\tmovq %r10,%rdx\n\tjmp " WD_NAME ".finish\n"
        WD_NAME ".wordrem:\n\tmovq %rdx,%rax\n\txorl %edx,%edx\n\tjmp " WD_NAME ".finish\n"
        /* Division by zero is undefined in C. Do not execute a hardware
         * divide fault as a side effect of the private implementation. */
        WD_NAME ".zero:\n\ttestl $1,%r8d\n\tjne " WD_NAME ".numerator\n"
        "\tmovq $-1,%rax\n\tmovq %rax,%rdx\n\tjmp " WD_NAME ".finish\n",out);
  /* For dhi != 0 the quotient fits in one word. Handle n<d and equal
   * high limbs without estimating. Otherwise normalize u and v by the
   * same shift s=clz(dhi). The leading digit qhat=(u2:u1)/v1 cannot
   * overflow divq: u2 < 2^s <= 2^63 <= v1. Compare qhat*v0 against
   * rhat:u0 and correct downwards (at most twice). rhat+v1 carrying
   * out is already greater than any two-word low product. */
  fputs(WD_NAME ".wide:\n\tcmpq %rcx,%rsi\n\tjb " WD_NAME ".less\n\tja " WD_NAME ".estimate\n"
        "\tcmpq %rdx,%rdi\n\tjb " WD_NAME ".less\n\tmovl $1,%eax\n"
        "\ttestl $1,%r8d\n\tje " WD_NAME ".word\n\tmovq %rdi,%rax\n\tsubq %rdx,%rax\n\tjmp " WD_NAME ".word\n"
        WD_NAME ".less:\n\txorl %eax,%eax\n\ttestl $1,%r8d\n\tje " WD_NAME ".word\n"
        WD_NAME ".numerator:\n\tmovq %rdi,%rax\n\tmovq %rsi,%rdx\n\tjmp " WD_NAME ".finish\n"
        WD_NAME ".estimate:\n\tmovq %rcx,%r9\n\tmovq %rdx,%r10\n\tbsrq %r9,%rcx\n\txorl $63,%ecx\n"
        "\tshldq %cl,%r10,%r9\n\tshlq %cl,%r10\n"
        "\tmovq %rsi,%rax\n\txorl %edx,%edx\n\tshldq %cl,%rax,%rdx\n"
        "\tshldq %cl,%rdi,%rax\n\tshlq %cl,%rdi\n\tdivq %r9\n"
        "\tmovq %rax,%r11\n\tmovq %rdx,%rsi\n\tmulq %r10\n"
        WD_NAME ".check:\n\tcmpq %rsi,%rdx\n\tja " WD_NAME ".correct\n"
        "\tjb " WD_NAME ".result\n\tcmpq %rdi,%rax\n\tjbe " WD_NAME ".result\n"
        WD_NAME ".correct:\n\tdecq %r11\n\tsubq %r10,%rax\n\tsbbq $0,%rdx\n"
        "\taddq %r9,%rsi\n\tjnc " WD_NAME ".check\n"
        WD_NAME ".result:\n\ttestl $1,%r8d\n\tjne " WD_NAME ".remainder\n\tmovq %r11,%rax\n"
        WD_NAME ".word:\n\txorl %edx,%edx\n\tjmp " WD_NAME ".finish\n"
        /* r is (rhat:u0 - qhat*v0) >> s; the correct normalized remainder
         * is below v1:v0, so its two low words suffice even after a carry. */
        WD_NAME ".remainder:\n\tsubq %rax,%rdi\n\tsbbq %rdx,%rsi\n\tmovq %rdi,%rax\n"
        "\tmovq %rsi,%rdx\n\ttestl %ecx,%ecx\n\tje " WD_NAME ".finish\n"
        "\tshrq %cl,%rax\n\tmovq %rdx,%r9\n\tshrq %cl,%rdx\n"
        "\tnegl %ecx\n\tshlq %cl,%r9\n\torq %r9,%rax\n"
        WD_NAME ".finish:\n\ttestl $4,%r8d\n\tje " WD_NAME ".return\n"
        "\tnegq %rax\n\tadcq $0,%rdx\n\tnegq %rdx\n"
        WD_NAME ".return:\n\tret\n",out);
  if(cfi)fputs("\t.cfi_endproc\n",out);
  fputs("\t.size " WD_NAME ",.-" WD_NAME "\n\t.popsection\n",out);
}
#undef WD_NAME
