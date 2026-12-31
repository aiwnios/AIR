static void print_type(FILE *out,CirType t) {
  switch (t.kind) {
    case CIR_VOID : fputs("void",out);
    break;
    case CIR_INT : fprintf(out,"%c%u",t.flags&CIR_UNSIGNED?'u':'i',t.bits);
    break;
    case CIR_FLOAT : fprintf(out,"f%u",t.bits);
    break;
    case CIR_PTR : fprintf(out,"ptr%u",t.bits);
    break;
    case CIR_AGG : fprintf(out,"aggregate[%u,%u]",t.size,t.align);
    break;
  }
  if (t.flags&CIR_VOLATILE) fputs(" volatile",out);
  if (t.flags&CIR_ATOMIC) fputs(" atomic",out);
  if (t.flags&CIR_SEG_FS) fputs(" __seg_fs",out);
  if (t.flags&CIR_SEG_GS) fputs(" __seg_gs",out);
}
void cir_dump(FILE *out,const CirModule *m) {
  fputs("c23-cir 1\n",out);
  static const char *const visibility[] = {NULL, "default", "hidden",
    "internal", "protected"};
  for (size_t j=0;j<m->nvisibility;j++) {
    const CirVisibility *v = &m->visibility[j];
    fprintf(out,"visibility @%s %s%s\n",v->name,visibility[v->visibility],
      v->weak_undefined?" weak_undefined":"");
  }
  for (size_t j=0;j<m->nlinks;j++) {
    const CirLink *l = &m->links[j];
    if (l->target)fprintf(out,"%salias @%s = @%s\n",l->weak?"weak ":"",l->name,l->target);
    else fprintf(out,"weak_declare @%s\n",l->name);
  }
  for (size_t j=0;j<m->file_asm.len;j++)fprintf(out,"file_asm bytes=%zu\n",strlen(m->file_asm.data[j]));
  for (size_t j=0;j<m->ndata;++j) {
    const CirData *d = &m->data[j];
    if (d->section)fprintf(out,"# object section: %s\n",d->section);
    fprintf(out,"%sobject @%s size=%zu align=%zu relocations=%zu\n",d->weak?"weak ":"",d->name,d->size,d->align,d->nrelocs);
  }
  for (size_t j=0;j<m->len;++j) {
    const CirFn *f = m->fns[j];
    if (f->section)fprintf(out,"# function section: %s\n",f->section);
    fprintf(out,"%sfunction @%s(",f->weak?"weak ":"",f->name);
    for (size_t p=0;p<f->nparams;++p) {
      if (p) fputs(", ",out);
      print_type(out,f->params[p]);
    }
    if (f->variadic) fputs(f->nparams?", ...":"...",out);
    fputs(") -> ",out);
    print_type(out,f->result);
    fputs(" {\n",out);
    for (size_t n=0;n<f->len;++n) {
      const CirBlock *b = &f->blocks[n];
      fprintf(out,"bb%zu:\n",n+1);
      for (size_t k=0;k<b->len;++k) {
        const CirInst *i = &b->inst[k];
        fputs("  ",out);
        if (i->id) fprintf(out,"%%%u = ",i->id);
        fputs(opname(i->op),out);
        if (i->type.kind!=CIR_VOID) {
          fputc(' ',out);
          print_type(out,i->type);
        }
        if (i->op==CIR_VA_ARG) {
          fputs(" of ",out);
          print_type(out,*i->va_type);
        }
        if (cir_symbol(i)) fprintf(out," @%s",cir_symbol(i));
        if (i->a) fprintf(out," %%%u",i->a);
        if (i->b) fprintf(out," %%%u",i->b);
        if (i->op==CIR_SWITCH) {
          const CirSwitch *d = i->dispatch;
          fprintf(out," default=bb%u",d->fallback);
          for (size_t j=0;j<d->count;j++) {
            const CirSwitchCase *cs = d->cases+j;
            fprintf(out," [0x%jx+0x%jx:bb%u]",(uintmax_t)cs->key,(uintmax_t)cs->span,cs->target);
          }
        }
        if (i->op==CIR_LOCAL)
        fprintf(out," bytes=%llu align=%llu",(unsigned long long)i->imm,(unsigned long long)i->hi);
        if (i->op==CIR_VLA_ALLOC) fprintf(out," align=%llu",(unsigned long long)i->hi);
        if (i->op==CIR_CONST || i->op==CIR_PARAM) {
          if (i->hi) fprintf(out," 0x%llx%016llx",(unsigned long long)i->hi,(unsigned long long)i->imm);
          else fprintf(out," 0x%llx",(unsigned long long)i->imm);
        }
        if (i->op==CIR_VA_START||i->op==CIR_VA_COPY||i->op==CIR_VA_END) {
          check_value(f,i->a,i);
          if (i->op==CIR_VA_COPY)check_value(f,i->b,i);
          if (i->op==CIR_VA_START&&!f->variadic)fe_error(i->loc,"va_start in non-variadic function");
        }
        if (i->op==CIR_ASM) {
          const CirAsm *a = i->asm_data;
          fprintf(out," %s operands=%zu",a->is_volatile?"volatile":"ordinary",a->nops);
          for (size_t j=0;j<a->nops;j++) {
            const CirAsmOperand *op = a->ops+j;
            fprintf(out," [%s",op->constraint);
            if (op->fixed_register)fprintf(out," register=%s",op->fixed_register);
            if (op->symbol)fprintf(out," symbol=@%s%+lld",op->symbol,(long long)op->addend);
            if (op->address) fprintf(out," addr=%%%u",op->address);
            if (op->value) fprintf(out," val=%%%u",op->value);
            if (op->integer_const) fprintf(out," imm=0x%llx",(unsigned long long)op->imm);
            fputc(']',out);
          }
        }
        if (i->op==CIR_BIT_INTRINSIC) {
          static const char *const names[] = {
            NULL, "ctz", "clz", "popcount", "bswap", "ffs", "parity", "clrsb",
            "bsr32", "bsr64"
          };
          fprintf(out," %s",names[i->imm]);
        }
        if (i->op==CIR_X64_BMI)fprintf(out," mode=%llu",(unsigned long long)i->imm);
        if (i->op==CIR_X64_CRC32)fprintf(out," width=%llu",(unsigned long long)i->imm);
        if (i->op==CIR_ATOMIC_OP) fprintf(out," kind=%llu",(unsigned long long)i->imm);
        if (i->op==CIR_FCONST)
        fprintf(out," bits=0x%jx:0x%jx",(uintmax_t)i->hi,(uintmax_t)i->imm);
        if (i->op==CIR_FRAME_ADDRESS||i->op==CIR_RETURN_ADDRESS)fprintf(out," depth=%u",(unsigned)i->imm);
        for (size_t a=0;a<cir_nargs(i);++a) fprintf(out," %%%u",cir_arg(i,a));
        if (i->op==CIR_JUMP||i->op==CIR_BRANCH||i->op==CIR_LABEL_ADDR) {
          if (i->yes) fprintf(out," bb%u",i->yes);
          if (i->op==CIR_BRANCH && i->no) fprintf(out," bb%u",i->no);
          if (i->op==CIR_BRANCH && i->source_truth)
          fprintf(out," source-p=%u/1000",(unsigned)i->source_truth-1);
        }
        fputc('\n',out);
      }
    }
    fputs("}\n",out);
  }
}
