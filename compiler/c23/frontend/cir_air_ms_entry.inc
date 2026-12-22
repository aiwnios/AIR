/* Native ELF still uses the SysV backend. An ms_abi public entry is a true
 * Microsoft-ABI adapter to a private, ordinarily lowered SysV body. Snapshot
 * positional inputs in the caller's home area before forming SysV arguments.
 * Save the extra Microsoft nonvolatile GPRs and, unless the private body
 * is proven not to clobber them, the lower halves of XMM6-15. */
static bool ms_entry_gpr_type(CirType t){
  return t.kind==CIR_PTR||(t.kind==CIR_INT&&t.bits<=64);
}
static void require_ms_entry_gpr_body(const CirFn *c){
  if(c->variadic||(c->result.kind!=CIR_VOID&&!ms_entry_gpr_type(c->result)))
    fe_error(c->loc,"SSE-disabled ms_abi definitions require a fixed integer/pointer/void interface");
  for(size_t n=0;n<c->nparams;n++)if(!ms_entry_gpr_type(c->params[n]))
    fe_error(c->loc,"SSE-disabled ms_abi definitions require integer/pointer parameters");
  for(size_t b=0;b<c->len;b++)for(size_t n=0;n<c->blocks[b].len;n++){
    const CirInst *i=&c->blocks[b].inst[n];
    if(i->op==CIR_CALL&&!cir_ms_abi(i)){
      if(i->sym)fe_error(i->loc,"SSE-disabled ms_abi definition cannot preserve XMM6-XMM15 across SysV call to '%s'",i->sym);
      fe_error(i->loc,"SSE-disabled ms_abi definition cannot preserve XMM6-XMM15 across an indirect SysV call");
    }
    if(i->op==CIR_ASM||i->op==CIR_INDIRECT_JUMP||i->op==CIR_GNU_SETJMP||
       i->op==CIR_GNU_LONGJMP||cir_returns_twice(i))
      fe_error(i->loc,"SSE-disabled ms_abi definition cannot prove XMM6-XMM15 preservation across assembly or nonlocal control");
  }
}
static void require_ms_entry_gpr_lowering(const Fn *s){
  /* x64_no_sse stops vectorization, SIMD memory operations and FP lowering
     in the private SysV body. Check calls again after CIR expansion so a
     TLS resolver, libgcc routine or aggregate copy helper cannot evade the
     ABI check merely because it was not a source-level CIR_CALL. */
  if(s->f.nasms||s->f.bc_fail_fn)
    fe_error(s->src->loc,"SSE-disabled ms_abi lowering cannot prove XMM6-XMM15 preservation");
  for(unsigned n=0;n<s->f.ncalls;n++){
    const AirCall *c=&s->f.calls[n];
    if(!c->x64_ms_abi||c->x64_tls_gd)
      fe_error(s->src->loc,"SSE-disabled ms_abi definition cannot preserve XMM6-XMM15 across a lowered SysV helper");
  }
}
static void emit_ms_entry(FILE *out,const CirFn *c,size_t serial,bool unwind,bool save_xmm){
  static const char *ms_gpr[]={"rcx","rdx","r8","r9"};
  static const char *sysv_gpr[]={"rdi","rsi","rdx","rcx","r8","r9"};
  unsigned ng=0,nf=0,ns=0;
  for(unsigned j=0;j<c->nparams;j++){
    bool fp=c->params[j].kind==CIR_FLOAT;
    if(fp){if(nf<8)nf++;else ns++;}
    else{if(ng<6)ng++;else ns++;}
  }
  /* On entry, RSP is 8 mod 16. The call site below must be 0 mod 16.
   * Align our XMM save slots independently of the outgoing SysV stack args. */
  unsigned area=(ns*8+15)&~15u,frame=area+16+(save_xmm?10*16:0)+8;
  if(unwind)fputs("\t.cfi_startproc\n",out);
  for(unsigned j=0;j<c->nparams&&j<4;j++){
    if(c->params[j].kind==CIR_FLOAT)
      fprintf(out,"\tmovs%c %%xmm%u,%u(%%rsp)\n",c->params[j].bits==32?'s':'d',j,8+8*j);
    else fprintf(out,"\tmovq %%%s,%u(%%rsp)\n",ms_gpr[j],8+8*j);
  }
  fprintf(out,"\tsubq $%u,%%rsp\n",frame);
  if(unwind)fprintf(out,"\t.cfi_def_cfa_offset %u\n",frame+8);
  fprintf(out,"\tmovq %%rdi,%u(%%rsp)\n\tmovq %%rsi,%u(%%rsp)\n",area,area+8);
  if(unwind)fprintf(out,"\t.cfi_offset %%rdi,%d\n\t.cfi_offset %%rsi,%d\n",
                    (int)area-(int)(frame+8),(int)(area+8)-(int)(frame+8));
  for(unsigned j=6;save_xmm&&j<16;j++){
    unsigned slot=area+16+(j-6)*16;
    fprintf(out,"\tmovaps %%xmm%u,%u(%%rsp)\n",j,slot);
    if(unwind)fprintf(out,"\t.cfi_offset %%xmm%u,%d\n",j,(int)slot-(int)(frame+8));
  }
  ng=nf=ns=0;
  for(unsigned j=0;j<c->nparams;j++){
    /* The fifth argument is at entry RSP+40; the first four use their
       eight-byte MS home slots, regardless of type. */
    unsigned from=frame+8+8*j;
    bool fp=c->params[j].kind==CIR_FLOAT;
    if(fp&&nf<8)fprintf(out,"\tmovs%c %u(%%rsp),%%xmm%u\n",c->params[j].bits==32?'s':'d',from,nf++);
    else if(!fp&&ng<6)fprintf(out,"\tmovq %u(%%rsp),%%%s\n",from,sysv_gpr[ng++]);
    else fprintf(out,"\tmovq %u(%%rsp),%%rax\n\tmovq %%rax,%u(%%rsp)\n",from,8*ns++);
  }
  fprintf(out,"\tcall .Lair_ms_body_%zu\n",serial);
  /* Restore only the nonvolatile GPRs/XMMs. RAX/XMM0 carry the return. */
  for(unsigned j=6;save_xmm&&j<16;j++){
    fprintf(out,"\tmovaps %u(%%rsp),%%xmm%u\n",area+16+(j-6)*16,j);
    if(unwind)fprintf(out,"\t.cfi_restore %%xmm%u\n",j);
  }
  fprintf(out,"\tmovq %u(%%rsp),%%rdi\n\tmovq %u(%%rsp),%%rsi\n",area,area+8);
  if(unwind)fputs("\t.cfi_restore %rdi\n\t.cfi_restore %rsi\n",out);
  fprintf(out,"\taddq $%u,%%rsp\n",frame);
  if(unwind)fputs("\t.cfi_def_cfa_offset 8\n",out);
  fputs("\tret\n",out);
  if(unwind)fputs("\t.cfi_endproc\n",out);
}
