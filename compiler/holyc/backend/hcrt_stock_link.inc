/* Included only by the paired native Linux x64 frontend. Stock HolyC is
 * textual (including #exe and global initializers), so it is parsed once
 * in original order. Physical source paths own the retained sections;
 * symbol identity/offset still come from the final common HCRT scope. */
#include "air/link_index.h"
#include "air/hcrt_lto.h"

enum { STOCK_UNITS=256, STOCK_PATH=160, STOCK_JOBS=192, STOCK_LEGACY_JOBS=32,
       STOCK_INPUTS=12, STOCK_LITERAL=512,
       STOCK_VALUES=192, STOCK_GROWTH=32, STOCK_BLOCKS=32, STOCK_VARS=64,
       STOCK_CALLS=12, STOCK_ARGS=72, STOCK_LINES=96,
       STOCK_NO_UNIT=UINT16_MAX };
typedef struct {
  AirFunction f;
  AirValue value[STOCK_VALUES+STOCK_GROWTH];
  AirBlock block[STOCK_BLOCKS];
  AirVar vars[STOCK_VARS];
  AirCall calls[STOCK_CALLS];
  AirCallArg args[STOCK_ARGS];
  uint8_t param_f64[6];
} HcrtStockAir;
typedef struct {
  int64_t n, line[STOCK_LINES], off[STOCK_LINES];
} HcrtStockLines;
typedef struct {
  int64_t kind, site, addend;
  const char *name;
} HcrtStockReloc;
typedef struct {
  int64_t rip, size;
  const uint8_t *bytes;
  void *dbg;
  int64_t nrel;
  HcrtStockReloc rel[STOCK_INPUTS*2];
  HcrtStockLines lines;
} HcrtStockResult; /* CHcrtStockResult in AIWNIOS_CodeGen.HC */
typedef struct {
  HcrtStockAir original;
  HcrtNativeData data[STOCK_INPUTS];
  AirLinkRef ref[STOCK_INPUTS];
  uint8_t literal[STOCK_LITERAL];
  HcrtNativeImage fallback;
  HcrtStockLines lines;
  HcCHashFun *symbol, *target[STOCK_INPUTS];
  uintptr_t rip, target_rip[STOCK_INPUTS];
  char name[AIR_AOT_NAME];
  unsigned ndata, span, unit;
} HcrtStockJob;
#include "hcrt_stock_read.inc"
/* Read-only prefix of the root's HolyC CAOTHeapGlbl list. */
typedef struct HcrtStockHeapPrefix {
  const struct HcrtStockHeapPrefix *next;
  const char *name;
} HcrtStockHeapPrefix;
struct HcrtStockSet {
  char unit[STOCK_UNITS][STOCK_PATH];
  unsigned nu, n, done, rewritten, preserved, mode, sealed, cross, forward;
  unsigned native_lto, native_folds, native_forward, native_reads, nread, reads_applied;
  HcrtStockRead read[32];
  const HcrtStockHeapPrefix *heap;
  unsigned heap_seen;
  HcrtStockJob *job[STOCK_JOBS];
  AirLinkIndex *index;
  AirHcrtLtoModule *lto;
  HcrtNativeImage optimized;
  HcrtStockResult result;
};

int AiwnHcrtStockRequested(void) {
  const char *opt=getenv("AIWN_HCRT_STOCK_LINK");
  if (!opt || !AiwnHcrtVmRequested() || AiwnHcrtVmUnitsRequested()) return 0;
  if (!strcmp(opt,"1")) return AIWN_HCRT_STOCK_LEGACY;
  if (!strcmp(opt,"indexed")) return AIWN_HCRT_STOCK_INDEXED;
  if (!strcmp(opt,"merged")) return AIWN_HCRT_STOCK_MERGED;
  return 0;
}

int AiwnHcrtNativeReadsRequested(void) {
  const char *native=getenv("AIWN_HCRT_NATIVE_LTO"), *reads=getenv("AIWN_HCRT_NATIVE_READS");
  return native && !strcmp(native,"1") && reads && !strcmp(reads,"1") &&
         AiwnHcrtStockRequested()==AIWN_HCRT_STOCK_MERGED;
}

static HcrtStockSet *hcrt_stock_new(unsigned mode) {
  HcrtStockSet *s=calloc(1,sizeof *s);
  if (!s) return NULL;
  s->mode=mode;
  const char *native=getenv("AIWN_HCRT_NATIVE_LTO");
  s->native_lto=mode==AIWN_HCRT_STOCK_MERGED && native && !strcmp(native,"1");
  s->native_reads=s->native_lto && AiwnHcrtNativeReadsRequested();
  if (mode!=AIWN_HCRT_STOCK_LEGACY) {
    s->index=air_link_new(mode==AIWN_HCRT_STOCK_MERGED ? AIR_LINK_MERGED : AIR_LINK_INDEXED);
    if (!s->index) { free(s); return NULL; }
    AirHcrtLtoOptions lopts={
      .mode=mode==AIWN_HCRT_STOCK_MERGED ? AIR_HCRT_LTO_FULL : AIR_HCRT_LTO_THIN,
      .target_format=AIR_HCRT_FMT_AIRBC,
      .enable_const_fold=!s->native_lto,
      .enable_dce=!s->native_lto,
      .enable_pgo_order=!s->native_lto,
      .allow_legacy_import_syms=0,
      .pgo_profile_path=s->native_lto ? NULL : getenv("AIWN_HCRT_PGO_PROFILE"),
      .native_only=s->native_lto
    };
    s->lto=air_hcrt_lto_new(&lopts);
  }
  return s;
}

static unsigned hcrt_stock_source(HcrtStockSet *s, const HcCHashFun *fun) {
  if (!s || !fun) return STOCK_NO_UNIT;
  const char *path=(const char *)fun->base.base.src_link;
  if (!path || strncmp(path,"FL:",3)) return STOCK_NO_UNIT;
  path+=3;
  const char *line=strrchr(path,',');
  if (!line || line==path || (size_t)(line-path)>=STOCK_PATH)
    return STOCK_NO_UNIT;
  size_t n=(size_t)(line-path);
  for (unsigned i=0; i<s->nu; ++i)
    if (!strncmp(s->unit[i],path,n) && !s->unit[i][n]) return i;
  if (s->sealed || s->nu==STOCK_UNITS) return STOCK_NO_UNIT;
  memcpy(s->unit[s->nu],path,n);
  return s->nu++;
}

static void hcrt_stock_free(HcrtStockSet *s) {
  if (!s) return;
  for (unsigned i=0; i<s->n; ++i) {
    hcrt_native_image_dispose(&s->job[i]->fallback);
    free(s->job[i]);
  }
  hcrt_native_image_dispose(&s->optimized);
  air_hcrt_lto_free(s->lto);
  air_link_free(s->index);
  free(s);
}

static void hcrt_stock_copy(HcrtStockAir *d, const AirFunction *f) {
  memcpy(d->value,f->v,f->nv * sizeof *d->value);
  memcpy(d->block,f->block,f->nb * sizeof *d->block);
  if (f->nvars) memcpy(d->vars,f->vars,f->nvars * sizeof *d->vars);
  if (f->ncalls) memcpy(d->calls,f->calls,f->ncalls * sizeof *d->calls);
  if (f->ncall_args) memcpy(d->args,f->call_args,f->ncall_args * sizeof *d->args);
  memset(d->param_f64,0,sizeof d->param_f64);
  if (f->argc && f->param_f64) memcpy(d->param_f64,f->param_f64,f->argc);
  d->f=(AirFunction){.v=d->value,.nv=f->nv,.vcap=STOCK_VALUES+STOCK_GROWTH,
    .block=d->block,.nb=f->nb,.vars=d->vars,.nvars=f->nvars,
    .calls=d->calls,.ncalls=f->ncalls,.call_args=d->args,.ncall_args=f->ncall_args,
    .param_f64=d->param_f64,.argc=f->argc,.ret_f64=f->ret_f64,.is_aot=1,
    .frame_size=f->frame_size,.neg_span=f->neg_span,.x64_no_sse=f->x64_no_sse,
    .x64_no_x87=f->x64_no_x87,.x64_skip_rax_setup=f->x64_skip_rax_setup,
    .target_features=f->target_features,
    .x64_realign_rsp=f->x64_realign_rsp,.use_avx=f->use_avx,
    .use_cfg_analysis=f->use_cfg_analysis,.x64_opt_flags=f->x64_opt_flags};
}

static int hcrt_stock_air(const AirFunction *f) {
  return f && f->is_aot && f->nv<=STOCK_VALUES && f->nb<=STOCK_BLOCKS &&
         f->nvars<=STOCK_VARS && f->ncalls<=STOCK_CALLS && f->ncall_args<=STOCK_ARGS &&
         f->argc<=6 && !f->nasms && !f->npins && !f->nswitches && !f->nswitch_cases &&
         !f->is_vararg && !f->param_stack && !f->sysv_ret_abi && !f->has_setjmp &&
         !f->extra_frame && !f->x64_gnu_setjmp && !f->bc_fail_fn && air_valid(f);
}

/* Parse-time exact type, not a reconstruction from platform register count
 * or a later same-named hash entry. Only the original HolyC word ABI can
 * become an inline provider. Everything else remains native. */
static int hcrt_stock_sig(const HcCHashFun *fun, AirLinkSignature *out) {
  HcrtUnitSig sig;
  if (!hcrt_unit_sig(fun,&sig)) return 0;
  const uint32_t f=fun->base.base.base.type;
  if ((f & (HC_HTT_FUN|HC_HTF_IMPORT|UNIT_PRIVATE|UNIT_LOCAL|UNIT_IMM))!=HC_HTT_FUN)
    return 0;
  *out=(AirLinkSignature){.abi=AIR_LINK_ABI_SYSV_WORD,.argc=sig.argc,
    .result=sig.result==RT_I64i ? AIR_LINK_I64 : AIR_LINK_U64};
  for (unsigned i=0;i<sig.argc;++i)
    out->arg[i]=sig.args[i]==RT_I64i ? AIR_LINK_I64 : AIR_LINK_U64;
  return 1;
}

static int hcrt_stock_ref(AirAotModule *m, AirLinkRef *ref, unsigned i,
                          const HcrtNativeData *data, const HcCHash *h) {
  if (data->kind!=HCRT_NATIVE_SHORT || data->addend || !h ||
      !h->str || strcmp((const char *)h->str,data->name) ||
      !(h->type&HC_HTT_FUN)) return 0;
  const HcCHashFun *target=(const HcCHashFun *)h;
  *ref=(AirLinkRef){.data_id=i,.name=data->name};
  if (!hcrt_stock_sig(target,&ref->sig)) return 0;
  if (h->type&HC_HTF_RESOLVE) {
    if (air_aot_local_fun(m->table,ref->name)!=target ||
        (target->base.flags&HC_CF_EXTERN)) return 0;
    ref->binding=(AirLinkBinding){.symbol=(uintptr_t)target,.offset=(uintptr_t)target->exe_addr};
  } else if (!(target->base.flags&HC_CF_EXTERN)) return 0;
  return 1;
}

static int hcrt_stock_prevails(void *context,const char *name,AirLinkBinding bind,
                               const AirLinkSignature *expected) {
  HcCHashFun *fn=air_aot_local_fun(context,name);
  AirLinkSignature actual;
  return fn && (uintptr_t)fn==bind.symbol && (uintptr_t)fn->exe_addr==bind.offset &&
         !(fn->base.flags&HC_CF_EXTERN) &&
         hcrt_stock_sig(fn,&actual) && air_link_sig_equal(&actual,expected);
}

/* Record the physical owner and typed body during the original parse. The
 * index copies any definition/reference/IR it accepts; nothing borrowed
 * from the parser or lowering scratch escapes this call. */
void AiwnHcrtStockObserve(CCmpCtrl *cc, const AirFunction *f,
                          const HcrtNativeData *data, const void *const *decl,
                          unsigned ndata) {
  AirAotModule *m=air_aot_find((HcCHashTable *)(uintptr_t)cc->backend_user_data1);
  HcrtStockSet *s=m ? m->stock : NULL;
  if (!s || !s->index || s->sealed) return;
  HcCHashFun *fn=(HcCHashFun *)(uintptr_t)cc->backend_user_data2;
  uintptr_t rip=(uintptr_t)cc->backend_user_data3;
  if (!fn || (uintptr_t)fn->exe_addr!=rip) return;
  const char *name=(const char *)fn->base.base.base.str;
  if (!hcrt_unit_name(name) || air_aot_local_fun(m->table,name)!=fn) return;
  unsigned unit=hcrt_stock_source(s,fn);
  if (unit==STOCK_NO_UNIT) return;
  AirLinkDefinition d={.unit=unit,.name=name,
    .binding={.symbol=(uintptr_t)fn,.offset=rip}};
  /* PrsFun has set RESOLVE and is emitting this definition, but clears
   * Cf_EXTERN only after COCCompile returns. Check that flag at seal. */
  d.strong=hcrt_stock_sig(fn,&d.sig);
  AirLinkRef ref[STOCK_INPUTS];
  HcrtStockAir snapshot;
  if (d.strong && hcrt_stock_air(f) && f->argc==d.sig.argc) {
    hcrt_stock_copy(&snapshot,f);
    d.body=&snapshot.f;
    d.ref=ref;
    for (unsigned i=0;i<ndata;++i)
      if (hcrt_stock_ref(m,&ref[d.nref],i,&data[i],decl[i])) ++d.nref;
  }
  /* Keep the original loader-owned global relocation tied to its source
   * declaration, separately from the module's plain, typed function body. */
  if (s->native_reads && d.body && d.strong && !f->ncalls && ndata==1 &&
      s->nread<sizeof s->read/sizeof s->read[0] &&
      data[0].kind==HCRT_NATIVE_ABS64 && hcrt_native_data_supported(&data[0]) &&
      data[0].addend>=0 && decl[0]) {
    const HcCHash *h=decl[0];
    const HcCHashGlblVar *array=hcrt_stock_array(h);
    if (array && h->str && !strcmp((const char *)h->str,data[0].name) &&
        h==hcrt_unit_decl(m->table,data[0].name))
      s->read[s->nread++]=(HcrtStockRead){.fun=fn,.global=h,.rip=rip,
        .size=array->size,.global_rip=array->data_addr_rip,.unit=unit,.slot=0,.data=data[0]};
  }
  air_link_add(s->index,&d);
  if (s->lto) {
    uint32_t lto_unit=air_hcrt_lto_add_unit(s->lto,s->unit[unit]);
    if (lto_unit!=AIR_HCRT_LTO_NO_INDEX) {
      uint32_t flags=d.strong ? AIR_HCRT_SYM_PUBLIC : AIR_HCRT_SYM_EXTERN;
      air_hcrt_lto_add_func(s->lto,lto_unit,name,d.body,NULL,0,flags,rip);
      for (unsigned i=0;i<d.nref;++i)
        air_hcrt_lto_add_reloc(s->lto,lto_unit,name,d.ref[i].name,
                               AIR_HCRT_RELOC_CALL32,0,0);
    }
  }
}

static AirAotLeaf *hcrt_stock_leaf(AirAotModule *m, HcCHashFun *fun,
                                   uintptr_t rip, unsigned source) {
  for (unsigned i=m->count; i--;) {
    AirAotLeaf *e=&m->leaves[i];
    if (e->symbol!=fun || e->rip!=rip || e->stock_unit==STOCK_NO_UNIT ||
        e->stock_unit==source) continue;
    /* Do not speculate reference loads or bring native addresses across
     * source units. This copy is a closed arithmetic callee summary. */
    for (unsigned j=0; j<e->leaf.n; ++j)
      if (e->leaf.value[j].op!=AIR_ARG && !air_inline_pure(&e->leaf.value[j]))
        return NULL;
    return e;
  }
  return NULL;
}

static void hcrt_stock_line(void *context, size_t offset, unsigned line) {
  HcrtStockLines *l=context;
  if (offset==SIZE_MAX) { l->n=0; return; }
  for (int64_t i=0; i<l->n; ++i)
    if (l->line[i]==line) return;
  if (l->n==STOCK_LINES) return;
  l->line[l->n]=line;
  l->off[l->n++]=offset;
}

static int hcrt_stock_codegen(HcrtStockAir *work, const HcrtStockJob *job,
                               HcrtNativeImage *image, HcrtStockLines *lines) {
  AirMachineCode code={0};
  AirRelocs relocs={0};
  lines->n=0;
  for (unsigned i=0;i<work->f.nv;++i)
    if (work->value[i].line>0) work->value[i].debug_location=work->value[i].line;
  work->f.x64_debug=hcrt_stock_line;
  work->f.x64_debug_context=lines;
  int ok=air_compile_relocatable(AIR_TARGET_X64_SYSV,&work->f,&code,&relocs) &&
         hcrt_native_pack_x64(&code,&relocs,job->data,job->ndata,image);
  air_machine_code_dispose(&code);
  air_relocs_dispose(&relocs);
  return ok;
}

/* Return only after producing a complete, validated fallback in memory.
 * A declined/unsupported fragment is still emitted by the original path;
 * a retained fragment cannot lose its native code on a later pass decline. */
unsigned AiwnHcrtStockQueue(CCmpCtrl *cc, const AirFunction *f,
                            const HcrtNativeData *data, const void *const *decl,
                            unsigned ndata) {
  AirAotModule *m=air_aot_find((HcCHashTable *)(uintptr_t)cc->backend_user_data1);
  HcrtStockSet *s=m ? m->stock : NULL;
  HcCHashFun *symbol=(HcCHashFun *)(uintptr_t)cc->backend_user_data2;
  uintptr_t rip=(uintptr_t)cc->backend_user_data3;
  if (!s || s->sealed || s->n==(s->index ? STOCK_JOBS : STOCK_LEGACY_JOBS) ||
      !symbol || (uintptr_t)symbol->exe_addr!=rip || !ndata || ndata>STOCK_INPUTS ||
      !f->ncalls || !hcrt_stock_air(f)) return 0;
  unsigned unit=hcrt_stock_source(s,symbol);
  const char *name=(const char *)symbol->base.base.base.str;
  if (unit==STOCK_NO_UNIT || !hcrt_unit_name(name) ||
      air_aot_local_fun(m->table,name)!=symbol) return 0;

  AirLinkRef references[STOCK_INPUTS]={0};
  HcCHashFun *target[STOCK_INPUTS]={0};
  uintptr_t target_rip[STOCK_INPUTS]={0};
  size_t literals=0;
  for (unsigned i=0;i<ndata;++i) {
    if (!hcrt_native_data_supported(&data[i])) return 0;
    if (s->index) {
      if (data[i].kind==HCRT_NATIVE_BYTES && data[i].size<=STOCK_LITERAL-literals) {
        literals+=data[i].size;
        continue;
      }
      if (data[i].kind!=HCRT_NATIVE_SHORT || data[i].addend) return 0;
      if (!hcrt_stock_ref(m,&references[i],i,&data[i],decl[i]))
        references[i]=(AirLinkRef){0};
      continue;
    }
    if (data[i].kind!=HCRT_NATIVE_SHORT || data[i].addend) return 0;
    HcCHashFun *fn=air_aot_local_fun(m->table,data[i].name);
    if (!fn || fn==symbol) continue;
    uintptr_t offset=(uintptr_t)fn->exe_addr;
    if (offset>=rip || !hcrt_stock_leaf(m,fn,offset,unit)) continue;
    target[i]=fn;
    target_rip[i]=offset;
  }
  int possible=0;
  for (unsigned k=0;k<f->nb;++k)
    for (unsigned i=f->block[k].start;i<f->block[k].end;++i) {
      const AirValue *v=&f->v[i];
      if (v->op!=AIR_CALL) continue;
      const AirCall *c=&f->calls[v->aux];
      unsigned id=(unsigned)c->short_data_idx;
      if (!c->is_short || c->x64_ms_abi || c->x64_tls_gd || c->sysv_ret_abi ||
          c->has_vargc_val || c->is_vararg || id>=ndata ||
          data[id].kind!=HCRT_NATIVE_SHORT) return 0;
      possible |= s->index ? (references[id].name &&
                  air_link_call_matches(f,k,i,&references[id].sig)) : !!target[id];
    }
  if (!possible) return 0;

  HcrtStockJob *e=calloc(1,sizeof *e);
  if (!e) return 0;
  e->ndata=ndata; e->symbol=symbol; e->rip=rip; e->unit=unit;
  strcpy(e->name,name);
  memcpy(e->target,target,sizeof target);
  memcpy(e->target_rip,target_rip,sizeof target_rip);
  literals=0;
  for (unsigned i=0;i<ndata;++i) {
    e->data[i]=data[i];
    if (data[i].kind==HCRT_NATIVE_BYTES) {
      memcpy(e->literal+literals,data[i].bytes,data[i].size);
      e->data[i].bytes=e->literal+literals;
      literals+=data[i].size;
    }
    e->ref[i]=references[i];
    if (e->ref[i].name) e->ref[i].name=e->data[i].name;
  }
  hcrt_stock_copy(&e->original,f);
  HcrtStockAir work;
  hcrt_stock_copy(&work,f);
  if (!hcrt_stock_codegen(&work,e,&e->fallback,&e->lines) ||
      !e->fallback.size || e->fallback.size>AIWN_HCRT_STOCK_SLOT-32 ||
      e->fallback.nfixups>STOCK_INPUTS*2) {
    hcrt_native_image_dispose(&e->fallback);
    free(e);
    return 0;
  }
  e->span=(unsigned)((e->fallback.size+15)&~(size_t)15)+16;
  if (s->lto) {
    uint32_t lto_unit=air_hcrt_lto_add_unit(s->lto,s->unit[unit]);
    if (lto_unit!=AIR_HCRT_LTO_NO_INDEX)
      hcrt_native_export_to_lto(s->lto,lto_unit,name,&e->fallback,e->data,e->ndata);
  }
  s->job[s->n++]=e;
  if (getenv("AIWN_BLOCK_TRACE"))
    fprintf(stderr,"hcrt-stock-retain source='%s' function='%s' values=%u slot=%u\n",
            s->unit[unit],name,f->nv,e->span);
  return e->span;
}

/* This callback runs only after the root parser has reached EOF and before
 * AOTGlblsResolve/FillInShortCalls publish the final named native fixups. */
static void hcrt_stock_seal(HcrtStockSet *s,HcCHashTable *table) {
  if (s->sealed) return;
  if (s->index && !air_link_seal(s->index,hcrt_stock_prevails,table)) {
    /* Existing owned native fallback is still usable on resource failure. */
    air_link_free(s->index);
    s->index=NULL;
  }
  if (s->lto) {
    air_hcrt_lto_link(s->lto);
    const char *out_path=getenv("AIWN_HCRT_LTO_OUT");
    const char *out_fmt=getenv("AIWN_HCRT_LTO_FORMAT");
    if (!s->native_lto && out_path && out_path[0]) {
      AirHcrtFormat fmt=AIR_HCRT_FMT_AIRBC;
      if (out_fmt) air_hcrt_format_parse(out_fmt,&fmt);
      air_hcrt_lto_emit_file(s->lto,fmt,out_path);
    }
  }
  s->sealed=1;
}

/* Only a bound source reference may reach module-owned portable IR.
 * Stock reuses the saved call-site ABI instead of guessing it from the
 * symbol string or the HCRT bundle's generic relocation records. */
static int hcrt_stock_module_fold(HcrtStockSet *s,const HcrtStockJob *job,
    const AirLinkRef *ref,AirFunction *f,unsigned block,unsigned at,
    uintptr_t target_rip,unsigned *unit) {
  if (!s->native_lto || !s->lto || !air_link_resolve(s->index,ref)) return 0;
  AirLinkResolved r;
  uint64_t args[HCRT_IR_ARGS], out;
  unsigned argc;
  if (!air_link_find(s->index,ref->name,&r) || r.binding.offset!=target_rip ||
      r.unit>=s->nu || r.unit==job->unit ||
      !hcrt_ir_args(f,block,at,args,&argc)) return 0;
  const AirFunction *body=air_hcrt_lto_native_body(s->lto,ref->name,
                                                    s->unit[r.unit],target_rip);
  if (!body || !hcrt_ir_evaluate_retained(body,args,argc,&out)) return 0;
  AirValue *v=&f->v[at];
  *v=(AirValue){.op=AIR_IMM,.type=v->type,.imm=out,.line=v->line,
                .debug_location=v->debug_location};
  *unit=r.unit;
  return 1;
}

int64_t AiwnHcrtStockReadHeap(int64_t *args) {
  AirAotModule *m=air_aot_find((HcCHashTable *)(uintptr_t)args[0]);
  HcrtStockSet *s=m ? m->stock : NULL;
  if (!s || !s->native_reads || s->sealed) return 0;
  s->heap=(const HcrtStockHeapPrefix *)(uintptr_t)args[1];
  s->heap_seen=1;
  return 1;
}

static int hcrt_stock_not_heap(const HcrtStockSet *s,const char *name) {
  if (!s->heap_seen) return 0;
  unsigned budget=4096;
  for (const HcrtStockHeapPrefix *p=s->heap;p;p=p->next) {
    if (!budget-- || (p->name && !strcmp(p->name,name))) return 0;
  }
  return 1;
}

static int hcrt_stock_module_read(AirAotModule *m,HcrtStockJob *job,
    const AirLinkRef *ref,AirFunction *f,unsigned block,unsigned at,
    const HcCHashFun *target,unsigned *data_id,int64_t *at_global) {
  HcrtStockSet *s=m->stock;
  AirLinkResolved r;
  uint64_t args[HCRT_IR_ARGS], bias;
  unsigned argc;
  if (!s->native_reads || !s->lto || !air_link_resolve(s->index,ref) ||
      !air_link_find(s->index,ref->name,&r) || r.unit>=s->nu || r.unit==job->unit ||
      r.binding.symbol!=(uintptr_t)target || r.binding.offset!=(uintptr_t)target->exe_addr ||
      !hcrt_ir_args(f,block,at,args,&argc) || argc!=1) return 0;
  const HcrtStockRead *read=NULL;
  for (unsigned i=0;i<s->nread;++i) {
    const HcrtStockRead *e=&s->read[i];
    if (e->fun!=target || e->rip!=r.binding.offset || e->unit!=r.unit) continue;
    if (read) return 0;
    read=e;
  }
  if (!read || !hcrt_stock_not_heap(s,read->data.name)) return 0;
  const HcCHash *final=hcrt_unit_decl(m->table,read->data.name);
  const HcCHashGlblVar *g=hcrt_stock_array(final);
  if (!g || final!=read->global || g->data_addr_rip!=read->global_rip ||
      (size_t)g->size!=read->size) return 0;
  uint64_t bucket=HcHashMix(HcHashStr((const uint8_t *)read->data.name)) &
                  (uint64_t)m->table->mask;
  for (const HcCHash *h=m->table->body[bucket];h;h=h->next)
    if (h!=final && (h->type&(HC_HTT_EXPORT_SYS_SYM|UNIT_EXPORT)) &&
        !strcmp((const char *)h->str,read->data.name)) return 0;
  const AirFunction *body=air_hcrt_lto_native_body(s->lto,ref->name,s->unit[r.unit],r.binding.offset);
  int64_t addend;
  if (!hcrt_stock_read_recipe(body,read,args[0],&addend,&bias)) return 0;
  *data_id=job->ndata;
  if (!hcrt_stock_read_insert(job,f,block,at,read,addend,bias)) return 0;
  *at_global=addend;
  return 1;
}

int64_t AiwnHcrtStockNext(int64_t *a) {
  AirAotModule *m=air_aot_find((HcCHashTable *)(uintptr_t)a[0]);
  HcrtStockSet *s=m ? m->stock : NULL;
  if (!s) return 0;
  hcrt_stock_seal(s,m->table);
  if (s->done==s->n) return 0;
  if (!a[1]) return -1;
  hcrt_native_image_dispose(&s->optimized);
  HcrtStockJob *job=s->job[s->done];
  HcrtStockAir work;
  hcrt_stock_copy(&work,&job->original.f);
  AirFunction *f=&work.f;
  unsigned splices=0, cross=0, forward=0, native_folds=0, native_forward=0;
  unsigned edge_data[STOCK_CALLS], edge_forward[STOCK_CALLS];
  unsigned native_read=0, read_data=0, read_target=0;
  int64_t read_at=0;
  HcCHashFun *final=air_aot_local_fun(m->table,job->name);
  int same=final && final==job->symbol && (uintptr_t)final->exe_addr==job->rip;
  for (unsigned k=same ? f->nb : 0;k--;) {
    for (unsigned at=f->block[k].end; at-- > f->block[k].start;) {
      const AirValue *v=&f->v[at];
      if (v->op!=AIR_CALL) continue;
      const AirCall *c=&f->calls[v->aux];
      unsigned id=(unsigned)c->short_data_idx;
      if (id>=job->ndata || job->data[id].kind!=HCRT_NATIVE_SHORT) continue;
      HcCHashFun *target=air_aot_local_fun(m->table,job->data[id].name);
      if (!target || target==job->symbol) continue;
      uintptr_t rip=(uintptr_t)target->exe_addr;
      unsigned owner=STOCK_NO_UNIT;
      AirInlineLeaf imported;
      const AirInlineLeaf *leaf=NULL;
      if (s->index) {
        const AirLinkRef *r=&job->ref[id];
        if (!r->name || !air_link_call_matches(f,k,at,&r->sig)) continue;
        if (air_link_import(s->index,job->unit,r,&imported,NULL)) {
          owner=hcrt_stock_source(s,target);
          if (owner==STOCK_NO_UNIT) continue;
          leaf=&imported;
        } else if (native_folds<STOCK_CALLS &&
                   hcrt_stock_module_fold(s,job,r,f,k,at,rip,&owner)) {
          edge_data[native_folds]=id;
          edge_forward[native_folds++]=rip>job->rip;
          native_forward+=rip>job->rip;
          continue;
        } else if (!native_read &&
                   hcrt_stock_module_read(m,job,r,f,k,at,target,&read_data,&read_at)) {
          native_read=1;
          read_target=id;
          continue;
        } else continue;
      } else if (s->mode==AIWN_HCRT_STOCK_LEGACY && target==job->target[id] && rip==job->target_rip[id]) {
        AirAotLeaf *legacy=hcrt_stock_leaf(m,target,rip,job->unit);
        if (!legacy) continue;
        owner=legacy->stock_unit;
        leaf=&legacy->leaf;
      }
      if (!leaf || !air_inline_splice_bounded(f,k,at,leaf,
                                               STOCK_VALUES+STOCK_GROWTH-AIR_INLINE_VALUES))
        continue;
      ++splices;
      cross+=owner!=job->unit;
      forward+=rip>job->rip;
      if (getenv("AIWN_BLOCK_TRACE") && owner!=job->unit)
        fprintf(stderr,"hcrt-stock-cross candidate caller='%s' source='%s' callee='%s' source='%s' forward=%u\n",
                job->name,s->unit[job->unit],job->data[id].name,s->unit[owner],
                rip>job->rip);
    }
  }
  HcrtStockLines lines;
  int linked=(splices || native_folds || native_read) && hcrt_stock_codegen(&work,job,&s->optimized,&lines) &&
             s->optimized.size && s->optimized.size<=job->span &&
             s->optimized.nfixups<=STOCK_INPUTS*2;
  const HcrtNativeImage *image=linked ? &s->optimized : &job->fallback;
  HcrtStockResult *r=&s->result;
  *r=(HcrtStockResult){.rip=job->rip,.size=image->size,.bytes=image->bytes,
                       .nrel=image->nfixups,.lines=linked ? lines : job->lines};
  if (same) r->dbg=final->base.base.dbg_info;
  for (unsigned i=0;i<image->nfixups;++i) {
    const HcrtNativeFixup *rel=&image->fixup[i];
    int kind=rel->kind==HCRT_NATIVE_FIXUP_ABS64 ? 1 : 0;
    r->rel[i]=(HcrtStockReloc){kind,rel->site,rel->addend,rel->name};
  }
  if (linked) {
    ++s->rewritten;
    s->cross+=cross;
    s->forward+=forward;
    s->native_folds+=native_folds;
    s->native_forward+=native_forward;
    s->reads_applied+=native_read;
    if (native_read && getenv("AIWN_BLOCK_TRACE"))
      fprintf(stderr,"hcrt-stock-read emitted caller='%s' callee='%s' global='%s' addend=%lld\n",
              job->name,job->data[read_target].name,job->data[read_data].name,(long long)read_at);
    if (getenv("AIWN_BLOCK_TRACE"))
      for (unsigned i=0;i<native_folds;++i)
        fprintf(stderr,"hcrt-stock-module emitted caller='%s' callee='%s' forward=%u\n",
                job->name,job->data[edge_data[i]].name,edge_forward[i]);
  } else ++s->preserved;
  if (getenv("AIWN_BLOCK_TRACE"))
    fprintf(stderr,"hcrt-stock-emit %s caller='%s' edits=%u bytes=%zu\n",
            linked ? "linked" : "native",job->name,linked ? splices+native_folds+native_read : 0,image->size);
  ++s->done;
  memcpy((void *)(uintptr_t)a[1],r,sizeof *r);
  return 1;
}
