/* Native x64 only, trusted compiler IR only. The streaming parser runs
 * once. A small subset of callers gets a fixed hole in its normal section,
 * then emits its first machine instruction after the root's final bindings
 * are known. Holes never move the offsets the streaming compiler assigned. */
enum { LINK_CALLERS = 32, LINK_VALUES = 32, LINK_BLOCKS = 6, LINK_VARS = 12 };
typedef struct {
  uintptr_t rip;
  HcCHashFun *symbol;
  unsigned at, block;
  char name[AIR_AOT_NAME], target[AIR_AOT_NAME];
  AirFunction f;
  AirValue v[LINK_VALUES];
  AirBlock blocks[LINK_BLOCKS];
  AirVar vars[LINK_VARS];
  AirCall call;
  AirCallArg args[HCRT_IR_ARGS];
  uint8_t param_f64[HCRT_IR_ARGS];
} HcrtVmJob;

typedef struct {
  int64_t rip, size, reloc; /* -1 = no remaining short relocation */
  const uint8_t *code;
  const char *target;
  void *dbg;
  int64_t nlines;
  int64_t line[LINK_VALUES], off[LINK_VALUES];
} HcrtVmResult;            /* Matches CHcrtVmResult in AIWNIOS_CodeGen.HC. */

struct HcrtVmLink {
  unsigned n, done;
  HcrtVmJob jobs[LINK_CALLERS];
  AirMachineCode code;
  AirRelocs relocs;
  HcrtVmResult result;
};

static void hcrt_vm_link_free(HcrtVmLink *link) {
  if (!link) return;
  air_machine_code_dispose(&link->code);
  air_relocs_dispose(&link->relocs);
  free(link);
}

int AiwnHcrtVmRequested(void) {
  const char *link = getenv("AIWN_HCRT_VM_LINK");
  const char *mode = getenv("AIWN_BLOCK_AOT_INLINE");
  const char *vm = getenv("AIWN_HCRT_VM_LTO");
  return link && !strcmp(link,"1") && mode && !strcmp(mode,"2") &&
         (!vm || strcmp(vm,"0")) && !AiwnJitInlineEnabled() &&
         !AiwnPgoInstrumentEnabled() && !AiwnPgoUseEnabled();
}

int AiwnHcrtVmQueue(CCmpCtrl *cc, const AirFunction *f, unsigned block,
                   unsigned at, const char *target) {
  AirAotModule *m = air_aot_find((HcCHashTable *)(uintptr_t)cc->backend_user_data1);
  HcrtVmLink *link = m && m->ir ? m->ir->link : NULL;
  HcCHashFun *fun = (HcCHashFun *)(uintptr_t)cc->backend_user_data2;
  uintptr_t rip = (uintptr_t)cc->backend_user_data3;
  if (!link || link->n == LINK_CALLERS || !fun || (uintptr_t)fun->exe_addr != rip ||
      !target || !*target || strlen(target) >= AIR_AOT_NAME ||
      air_aot_local_fun(m->table, target)) return 0;
  if (hcrt_unit.phase == 2 && hcrt_unit_find(target) &&
      !hcrt_unit_ref(target,hcrt_unit_decl(m->table,target))) return 0;
  const char *name = (const char *)fun->base.base.base.str;
  if (!name || !*name || strlen(name) >= AIR_AOT_NAME ||
      air_aot_local_fun(m->table, name) != fun) return 0;
  if (f->nv > LINK_VALUES || f->nb > LINK_BLOCKS || f->nvars > LINK_VARS ||
      f->argc > HCRT_IR_ARGS || f->ncalls != 1 || f->ncall_args > HCRT_IR_ARGS ||
      f->bc_fail_fn || f->nasms || f->npins || f->has_setjmp || f->is_vararg ||
      f->param_stack || f->ret_f64 || f->sysv_ret_abi || f->extra_frame ||
      f->x64_gnu_setjmp || f->x64_realign_rsp || f->x64_no_sse || f->x64_no_x87 ||
      f->nswitches || f->nswitch_cases || !air_valid(f)) return 0;
  uint64_t args[HCRT_IR_ARGS];
  unsigned argc;
  if (!hcrt_ir_args(f, block, at, args, &argc) || f->ncall_args != argc) return 0;
  for (unsigned i=0; i<f->argc; ++i)
    if (f->param_f64[i]) return 0;
  /* Admit a pointer-free scalar caller with exactly one named edge. Test
   * the scalar portion with that edge replaced by a word, but retain the
   * original AIR_CALL and all its operands for exact fallback codegen. */
  AirValue values[LINK_VALUES];
  memcpy(values,f->v,f->nv * sizeof *values);
  unsigned target_addr = f->v[at].a;
  for (unsigned i=0; i<f->nv; ++i) {
    if (values[i].op == AIR_CALL && i != at) return 0;
    if (values[i].op == AIR_SHORT_ADDR) {
      if (i != target_addr || values[i].aux != f->calls[0].short_data_idx) return 0;
      values[i] = (AirValue){.op=AIR_NOP, .type=AIR_I64};
    }
  }
  values[at] = (AirValue){.op=AIR_IMM, .type=f->v[at].type};
  AirFunction view = *f;
  view.v = values; view.ncalls = view.ncall_args = 0;
  AirBytecodeBuffer wire = {0};
  if (!hcrt_ir_encode(&view, &wire)) return 0;
  air_bytecode_buffer_dispose(&wire);
  HcrtVmJob *e = &link->jobs[link->n++];
  e->symbol=fun; e->rip=rip; e->at=at; e->block=block;
  strcpy(e->name,name); strcpy(e->target,target);
  memcpy(e->v,f->v,f->nv * sizeof *e->v);
  memcpy(e->blocks,f->block,f->nb * sizeof *e->blocks);
  if (f->nvars) memcpy(e->vars,f->vars,f->nvars * sizeof *e->vars);
  if (argc) memcpy(e->args,f->call_args,argc * sizeof *e->args);
  e->call=f->calls[0];
  e->call.short_data_idx=0;
  if (target_addr < at && e->v[target_addr].op == AIR_SHORT_ADDR)
    e->v[target_addr].aux=0;
  e->f=(AirFunction){.v=e->v,.nv=f->nv,.block=e->blocks,.nb=f->nb,
        .vars=e->vars,.nvars=f->nvars,.calls=&e->call,.ncalls=1,
        .call_args=e->args,.ncall_args=argc,.param_f64=e->param_f64,.argc=f->argc,
        .frame_size=f->frame_size,.neg_span=f->neg_span,.is_aot=1,
        .use_cfg_analysis=f->use_cfg_analysis};
  if (getenv("AIWN_BLOCK_TRACE"))
    fprintf(stderr,"hcrt-vm-defer caller='%s' callee='%s'\n",name,target);
  return 1;
}

static void hcrt_vm_line(void *context, size_t offset, unsigned line) {
  HcrtVmResult *res = context;
  if (offset == SIZE_MAX) { res->nlines=0; return; }
  for (int64_t i=0; i<res->nlines; ++i)
    if (res->line[i] == line) return;
  if (res->nlines == LINK_VALUES) return;
  res->line[res->nlines]=line;
  res->off[res->nlines++]=offset;
}

/* Return a borrowed result, valid until the next call or scope close.
 * The HolyC writer owns the output image and the existing short-reloc list. */
int64_t AiwnHcrtVmLinkNext(int64_t *args) {
  AirAotModule *m = air_aot_find((HcCHashTable *)(uintptr_t)args[0]);
  HcrtVmLink *link = m && m->ir ? m->ir->link : NULL;
  if (!link || link->done == link->n) return 0;
  if (!args[1]) return -1;
  air_machine_code_dispose(&link->code);
  air_relocs_dispose(&link->relocs);
  HcrtVmJob *e = &link->jobs[link->done];
  HcCHashFun *target = air_aot_local_fun(m->table,e->target);
  int folded = target && (uintptr_t)target->exe_addr > e->rip &&
               hcrt_ir_fold(m,target,(uintptr_t)target->exe_addr,&e->f,e->block,e->at);
  HcrtUnitDef *foreign = target ? NULL : hcrt_unit_target(m->table,e->target);
  if (foreign && !foreign->bound) return -1;
  if (foreign)
    folded=hcrt_ir_fold_body(&foreign->body,&e->f,e->block,e->at);
  for (unsigned i=0; i<e->f.nv; ++i)
    if (e->v[i].line > 0) e->v[i].debug_location=e->v[i].line;
  HcrtVmResult *r = &link->result;
  *r = (HcrtVmResult){.rip=e->rip,.reloc=-1};
  HcCHashFun *final = air_aot_local_fun(m->table,e->name);
  if (final && final == e->symbol && (uintptr_t)final->exe_addr == e->rip)
    r->dbg=final->base.base.dbg_info;
  e->f.x64_debug=hcrt_vm_line;
  e->f.x64_debug_context=r;
  if (!air_compile_relocatable(AIR_TARGET_X64_SYSV,&e->f,&link->code,&link->relocs) ||
      !link->code.size || link->code.size > AIWN_HCRT_VM_SLOT ||
      link->relocs.count != (unsigned)!folded) return -1;
  if (!folded) {
    const AirReloc *rel=link->relocs.items;
    if (rel->kind != AIR_RELOC_X64_SHORT_CALL || rel->id || rel->addend ||
        rel->site > link->code.size || link->code.size-rel->site < 4) return -1;
    r->reloc=rel->site; r->target=e->target;
  }
  if (getenv("AIWN_BLOCK_TRACE")) {
    fprintf(stderr,"hcrt-vm-emit %s caller='%s' callee='%s'\n",
            folded ? "folded" : "native",e->name,e->target);
    if (foreign)
      fprintf(stderr,"hcrt-vm-unit %s caller='%s' callee='%s'\n",
              folded ? "folded" : "native",e->name,e->target);
  }
  r->size=link->code.size; r->code=link->code.bytes;
  memcpy((void *)(uintptr_t)args[1],r,sizeof *r);
  ++link->done;
  return 1;
}
