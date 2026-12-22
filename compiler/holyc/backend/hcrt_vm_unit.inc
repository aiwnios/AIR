/* Independently parsed native providers in explicit file order. All their
 * exported machine code and debug records travel to the final HCRT.
 * The retained bytecode is compiler-owned and only used for constant
 * evaluation: it is not read from disk or installed into the loader. */
#include "hcrt_native_reloc.h"
#include "air/hcrt_lto.h"
enum { UNIT_PROVIDERS = 4, UNIT_SYMBOLS = 16, UNIT_MAX_IMAGE = 64 * 1024,
       UNIT_TOTAL_IMAGE = UNIT_PROVIDERS * UNIT_MAX_IMAGE, UNIT_FIXUPS=128 };
enum {
  UNIT_ARM, UNIT_SEAL, UNIT_PLACE, UNIT_ADDRESS, UNIT_IS_PROVIDER,
  UNIT_CLEAR, UNIT_CHECK_EXPORT, UNIT_CHECK_REF, UNIT_COUNT, UNIT_CHECK_NATIVE,
  UNIT_RECORD_FIXUP, UNIT_RESOLVE_FIXUP, UNIT_FIXUPS_DONE
};
enum {
  UNIT_PRIVATE=0x00800000u, UNIT_PUBLIC=0x01000000u, UNIT_EXPORT=0x02000000u,
  UNIT_IMM=0x08000000u, UNIT_UNRESOLVED=0x40000000u, UNIT_LOCAL=0x80000000u
};
typedef struct {
  uint8_t result, argc, args[HCRT_IR_ARGS];
} HcrtUnitSig;
typedef struct {
  HcrtIrBody body;
  HcrtUnitSig sig;
  unsigned listed, bound, native_bytes, text_bytes, owner, padding_limit, padding;
  unsigned ncalls, nfixups;
} HcrtUnitDef;
typedef struct {
  unsigned owner, site, target, resolved;
} HcrtUnitFixup;
static _Thread_local struct {
  int phase, failed;
  HcCHashTable *provider, *consumer;
  unsigned n, first, nunits, verified;
  uintptr_t base, used, offset[UNIT_PROVIDERS];
  size_t size[UNIT_PROVIDERS];
  unsigned nfixups;
  HcrtUnitFixup fixups[UNIT_FIXUPS];
  HcrtUnitDef defs[UNIT_SYMBOLS*UNIT_PROVIDERS];
  AirHcrtLtoModule *lto;
} hcrt_unit;

int AiwnHcrtVmUnitsRequested(void) {
  const char *on = getenv("AIWN_HCRT_VM_UNITS");
  return on && !strcmp(on,"1") && AiwnHcrtVmRequested();
}

static int hcrt_unit_bad(const char *why, const char *name) {
  if (!hcrt_unit.failed)
    fprintf(stderr,"HCRT VM unit link: %s (%s)\n",why,name ? name : "?");
  hcrt_unit.failed=1;
  return 0;
}

static int hcrt_unit_name(const char *name) {
  if (!name || !*name) return 0;
  for (unsigned i=0; i<AIR_AOT_NAME; ++i) {
    unsigned c=(unsigned char)name[i];
    if (!c) return 1;
    if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
          c == '_' || (i && c >= '0' && c <= '9'))) return 0;
  }
  return 0;
}

static unsigned hcrt_unit_word(const HcCHashClass *c) {
  if (!c || c->ptr_stars_cnt || c->size != 8) return 0;
  if ((c->base.base.type & HC_HTT_CLASS) && c->raw_type == RT_PTR) c=c->fwd_class;
  return c && c->size == 8 && !c->ptr_stars_cnt &&
         (c->base.base.type & HC_HTT_INTERNAL_TYPE) &&
         (c->raw_type == RT_I64i || c->raw_type == RT_U64i) ? (unsigned)c->raw_type : 0;
}

static int hcrt_unit_sig(const HcCHashFun *f, HcrtUnitSig *sig) {
  if (f->base.ptr_stars_cnt || (f->base.flags & 0x7f00u) || f->arg_cnt > HCRT_IR_ARGS ||
      f->base.base.import_name || f->base.base.import_nameim) return 0;
  *sig=(HcrtUnitSig){.result=hcrt_unit_word(f->return_class),.argc=f->arg_cnt};
  if (!sig->result) return 0;
  const HcCMemberLst *m=f->base.member_lst_and_root;
  for (unsigned i=0; i<f->arg_cnt; ++i,m=m->next) {
    if (!m || (m->flags & (HC_MLF_FUN|HC_MLF_DOT_DOT_DOT)) || m->dim.next ||
        m->fun_ptr || !(sig->args[i]=hcrt_unit_word(m->member_class))) return 0;
  }
  return 1;
}

static HcrtUnitDef *hcrt_unit_find(const char *name) {
  if (!name) return NULL;
  for (unsigned i=0; i<hcrt_unit.n; ++i)
    if (!strcmp(hcrt_unit.defs[i].body.name,name)) return &hcrt_unit.defs[i];
  return NULL;
}

static HcrtUnitDef *hcrt_unit_target(HcCHashTable *table, const char *name) {
  return hcrt_unit.phase == 3 && table == hcrt_unit.consumer && !hcrt_unit.failed
           ? hcrt_unit_find(name) : NULL;
}

/* A native provider may retain a bounded short word call. The scalar
 * projector proves the rest of the body by replacing calls with temporary
 * words. That proof is NEVER used as executable AIRBC when a call survived;
 * the compiler-owned native text and checked rel32 are preserved instead. */
static int hcrt_unit_encode(const AirFunction *f, AirBytecodeBuffer *wire,
                             unsigned *calls) {
  *calls=0;
  if (!f->ncalls) return hcrt_ir_encode(f,wire);
  if (f->nv>HCRT_IR_VALUES || f->nb>HCRT_IR_BLOCKS || !air_valid(f)) return 0;
  AirValue v[HCRT_IR_VALUES];
  memcpy(v,f->v,f->nv * sizeof *v);
  for (unsigned k=0; k<f->nb; ++k)
    for (unsigned i=f->block[k].start; i<f->block[k].end; ++i) {
      if (v[i].op==AIR_CALL) {
        unsigned argc;
        if (*calls==16 || !hcrt_ir_args(f,k,i,NULL,&argc)) return 0;
        ++*calls;
        v[i]=(AirValue){.op=AIR_IMM,.type=v[i].type};
      }
      if (v[i].op==AIR_SHORT_ADDR) v[i]=(AirValue){.op=AIR_NOP,.type=AIR_I64};
    }
  AirFunction p=*f;
  p.v=v; p.ncalls=p.ncall_args=0;
  if (!hcrt_ir_encode(&p,wire)) return 0;
  if (*calls) air_bytecode_buffer_dispose(wire);
  return 1;
}

static int hcrt_unit_compatible(const HcCHash *, const HcrtUnitDef *);

static void hcrt_unit_capture(AirAotModule *m, HcCHashFun *fun, uintptr_t rip,
                              const AirFunction *f, size_t code_size) {
  if (hcrt_unit.phase != 1 || hcrt_unit.provider != m->table || hcrt_unit.failed) return;
  const char *name=(const char *)fun->base.base.base.str;
  const uint32_t type=fun->base.base.base.type;
  HcrtUnitSig sig;
  if (!hcrt_unit_name(name) || !(type & UNIT_PUBLIC) ||
      (type & (UNIT_PRIVATE|UNIT_LOCAL|UNIT_IMM|HC_HTF_IMPORT)) ||
      !hcrt_unit_sig(fun,&sig) || sig.argc != f->argc) {
    hcrt_unit_bad("provider must define public I64/U64 word functions",name);
    return;
  }
  if (hcrt_unit.n-hcrt_unit.first == UNIT_SYMBOLS || hcrt_unit_find(name)) {
    hcrt_unit_bad("duplicate provider definition or symbol budget exceeded",name);
    return;
  }
  AirBytecodeBuffer wire={0};
  unsigned calls;
  if (!code_size || code_size > UNIT_MAX_IMAGE || !hcrt_unit_encode(f,&wire,&calls)) {
    hcrt_unit_bad("provider body is outside the bounded scalar profile",name);
    return;
  }
  HcrtUnitDef *e=&hcrt_unit.defs[hcrt_unit.n++];
  e->body=(HcrtIrBody){.symbol=fun,.rip=rip,.wire=wire};
  strcpy(e->body.name,name);
  e->sig=sig;
  e->owner=hcrt_unit.nunits;
  e->ncalls=calls;
  e->text_bytes=(unsigned)code_size;
  e->native_bytes=(unsigned)((code_size+15)&~(size_t)15);
  e->padding_limit=f->ncalls ? 128 : 0;
  if (hcrt_unit.lto) {
    char uname[32];
    snprintf(uname,sizeof uname,"vm_unit_%u",e->owner);
    uint32_t uid=air_hcrt_lto_add_unit(hcrt_unit.lto,uname);
    if (uid!=AIR_HCRT_LTO_NO_INDEX)
      air_hcrt_lto_add_func(hcrt_unit.lto,uid,name,f,wire.bytes,wire.size,
                            AIR_HCRT_SYM_PUBLIC|AIR_HCRT_SYM_EXPORT,rip);
  }
}

static int hcrt_unit_seal(HcCHashTable *table, size_t size) {
  if (hcrt_unit.phase != 1 || table != hcrt_unit.provider ||
      hcrt_unit.failed || hcrt_unit.n==hcrt_unit.first || !size || size > UNIT_MAX_IMAGE)
    return 0;
  // Every byte has an owner. A successful AIR fold can leave a zeroed
  // unused short-slot tail; the actual native artifact is checked after
  // CmpBuf returns, before this unit can be linked or used as a provider.
  if (hcrt_unit.defs[hcrt_unit.first].body.rip) return 0;
  for (unsigned i=hcrt_unit.first; i<hcrt_unit.n; ++i) {
    HcrtUnitDef *e=&hcrt_unit.defs[i];
    uintptr_t next=i+1 < hcrt_unit.n ? hcrt_unit.defs[i+1].body.rip : size;
    if (e->body.rip>next || next>size || e->native_bytes>next-e->body.rip)
      return hcrt_unit_bad("provider contains bytes outside retained native functions",e->body.name);
    uintptr_t pad=next-e->body.rip-e->native_bytes;
    if (pad>e->padding_limit || (pad & 15u))
      return hcrt_unit_bad("provider contains untracked native bytes",e->body.name);
    e->padding=(unsigned)pad;
  }
  unsigned count=0;
  for (int64_t j=0; j<=table->mask; ++j) {
    for (const HcCHash *h=table->body[j]; h; h=h->next) {
      if (!(h->type & (HC_HTT_FUN|HC_HTT_GLBL_VAR|HC_HTT_EXPORT_SYS_SYM))) continue;
      const char *name=(const char *)h->str;
      HcrtUnitDef *e=hcrt_unit_find(name);
      HcCHashFun *final=air_aot_local_fun(table,name);
      if ((h->type & HC_HTT_FUN) && !final) {
        if (!e || e->owner>=hcrt_unit.nunits)
          return hcrt_unit_bad("unknown or later provider import (cycles are not allowed)",name);
        if (!hcrt_unit_compatible(h,e))
          return hcrt_unit_bad("provider import differs from earlier provider ABI or visibility",name);
        continue;
      }
      if (!e || e->owner!=hcrt_unit.nunits || !final || (const HcCHash *)final != h ||
          e->body.symbol != final ||
          e->body.rip >= size || (uintptr_t)final->exe_addr != e->body.rip ||
          (final->base.flags & HC_CF_EXTERN))
        return hcrt_unit_bad("unretained definition, global, or ambiguous provider symbol",name);
      ++count;
    }
  }
  if (count != hcrt_unit.n-hcrt_unit.first)
    return hcrt_unit_bad("provider symbol census mismatch",NULL);
  for (unsigned i=hcrt_unit.first; i<hcrt_unit.n; ++i) hcrt_unit.defs[i].body.symbol=NULL;
  hcrt_unit.size[hcrt_unit.nunits]=size;
  hcrt_unit.offset[hcrt_unit.nunits++]=hcrt_unit.used;
  hcrt_unit.used+=size;
  hcrt_unit.provider=NULL;
  hcrt_unit.phase=2;
  return (int)count;
}

static const HcCHash *hcrt_unit_decl(HcCHashTable *table, const char *name) {
  uint64_t k=HcHashMix(HcHashStr((const uint8_t *)name)) & (uint64_t)table->mask;
  for (const HcCHash *h=table->body[k]; h; h=h->next)
    if (!strcmp((const char *)h->str,name)) return h;
  return NULL;
}

static int hcrt_unit_compatible(const HcCHash *h, const HcrtUnitDef *e) {
  HcrtUnitSig sig;
  return h && (h->type & HC_HTT_FUN) &&
         !(h->type & (HC_HTT_GLBL_VAR|HC_HTT_EXPORT_SYS_SYM|UNIT_EXPORT|
                      UNIT_PRIVATE|UNIT_LOCAL|UNIT_IMM|HC_HTF_IMPORT|HC_HTF_RESOLVE|
                      UNIT_UNRESOLVED)) &&
         (((const HcCHashFun *)h)->base.flags & HC_CF_EXTERN) &&
         hcrt_unit_sig((const HcCHashFun *)h,&sig) && !memcmp(&sig,&e->sig,sizeof sig);
}

static int hcrt_unit_ref(const char *name, const HcCHash *h) {
  if (hcrt_unit.phase != 1 && hcrt_unit.phase != 2) return 1;
  const HcrtUnitDef *e=hcrt_unit_find(name);
  if (!e || (hcrt_unit.phase==1 && e->owner==hcrt_unit.nunits) ||
      hcrt_unit_compatible(h,e)) return 1;
  return hcrt_unit_bad("reference declaration differs from provider ABI or visibility",name);
}

/* Only an already-sealed previous unit can be a provider-to-provider
 * dependency. No short fixup may survive that unit's own native emission. */
static int hcrt_unit_fold_provider(AirAotModule *m, AirFunction *caller,
                                   unsigned block, unsigned at,
                                   const char *name, int trace) {
  if (hcrt_unit.phase!=1 || hcrt_unit.provider!=m->table || hcrt_unit.failed)
    return 0;
  HcrtUnitDef *e=hcrt_unit_find(name);
  if (!e || e->owner>=hcrt_unit.nunits || !e->body.wire.bytes ||
      !hcrt_unit_ref(name,hcrt_unit_decl(m->table,name)) ||
      !hcrt_ir_fold_body(&e->body,caller,block,at)) return 0;
  if (trace) fprintf(stderr,"hcrt-vm-provider-fold unit=%u callee='%s'\n",
                     hcrt_unit.nunits+1,name);
  return 1;
}

static int hcrt_unit_place(HcCHashTable *table, uintptr_t base) {
  if (hcrt_unit.phase != 2 || !table || hcrt_unit.failed ||
      hcrt_unit.verified != hcrt_unit.nunits || base > INT32_MAX-UNIT_TOTAL_IMAGE)
    return 0;
  for (unsigned i=0; i<hcrt_unit.n; ++i) {
    HcrtUnitDef *e=&hcrt_unit.defs[i];
    const char *name=e->body.name;
    unsigned n=0, depth=0;
    uint64_t key=HcHashMix(HcHashStr((const uint8_t *)name));
    for (const HcCHashTable *parent=table->next; parent; parent=parent->next) {
      if (++depth>16) return hcrt_unit_bad("excessive consumer namespace depth",name);
      for (const HcCHash *h=parent->body[key & (uint64_t)parent->mask]; h; h=h->next)
        if ((h->type & (HC_HTT_FUN|HC_HTT_GLBL_VAR|HC_HTT_EXPORT_SYS_SYM)) &&
            !strcmp((const char *)h->str,name))
          return hcrt_unit_bad("provider would shadow the inherited namespace",name);
    }
    uint64_t hash=key & (uint64_t)table->mask;
    for (const HcCHash *h=table->body[hash]; h; h=h->next) {
      if (strcmp((const char *)h->str,name)) continue;
      if (++n != 1 || !hcrt_unit_compatible(h,e))
        return hcrt_unit_bad("expected one compatible strong consumer extern or no declaration",name);
    }
    e->bound=n;
  }
  hcrt_unit.consumer=table;
  hcrt_unit.base=base;
  hcrt_unit.phase=3;
  return 1;
}

static int hcrt_unit_record_fixup(const char *name, uintptr_t site) {
  if (hcrt_unit.phase!=2 || hcrt_unit.verified+1!=hcrt_unit.nunits ||
      hcrt_unit.nfixups==UNIT_FIXUPS)
    return 0;
  unsigned owner=hcrt_unit.verified;
  if (!site || hcrt_unit.size[owner]<4 || site>hcrt_unit.size[owner]-4)
    return hcrt_unit_bad("provider call relocation is outside original text",name);
  HcrtUnitDef *target=hcrt_unit_find(name);
  if (!target || target->owner>=owner)
    return hcrt_unit_bad("native short call must name an earlier provider",name);
  for (unsigned i=0; i<hcrt_unit.nfixups; ++i) {
    const HcrtUnitFixup *prior=&hcrt_unit.fixups[i];
    if (prior->owner==owner && site<prior->site+4u && prior->site<site+4u)
      return hcrt_unit_bad("duplicate or overlapping native call fixup",name);
  }
  for (unsigned i=hcrt_unit.first; i<hcrt_unit.n; ++i) {
    HcrtUnitDef *e=&hcrt_unit.defs[i];
    if (site<=e->body.rip || site>=e->body.rip+e->text_bytes ||
        e->body.rip+e->text_bytes-site<4) continue;
    if (e->nfixups==e->ncalls)
      return hcrt_unit_bad("unexpected native relocation in provider text",e->body.name);
    ++e->nfixups;
    hcrt_unit.fixups[hcrt_unit.nfixups++]=(HcrtUnitFixup){
      .owner=owner,.site=(unsigned)site,.target=(unsigned)(target-hcrt_unit.defs)
    };
    if (hcrt_unit.lto) {
      char uname[32];
      snprintf(uname,sizeof uname,"vm_unit_%u",owner);
      uint32_t uid=air_hcrt_lto_add_unit(hcrt_unit.lto,uname);
      if (uid!=AIR_HCRT_LTO_NO_INDEX)
        air_hcrt_lto_add_reloc(hcrt_unit.lto,uid,e->body.name,name,
                               AIR_HCRT_RELOC_CALL32,site,0);
    }
    return 1;
  }
  return hcrt_unit_bad("provider call relocation is outside original text",name);
}

static int64_t hcrt_unit_resolve_fixup(const char *name, uintptr_t site) {
  if (hcrt_unit.phase!=3 || hcrt_unit.failed || !name) return -1;
  for (unsigned i=0; i<hcrt_unit.nfixups; ++i) {
    HcrtUnitFixup *fix=&hcrt_unit.fixups[i];
    const HcrtUnitDef *target=&hcrt_unit.defs[fix->target];
    uintptr_t original=hcrt_unit.base+hcrt_unit.offset[fix->owner]+fix->site;
    if (site!=original || strcmp(name,target->body.name)) continue;
    if (fix->resolved) return -1;
    uintptr_t rip=hcrt_unit.base+hcrt_unit.offset[target->owner]+target->body.rip;
    int32_t disp;
    if (!hcrt_native_x64_disp32(rip,original,0,&disp)) return -1;
    fix->resolved=1;
    if (getenv("AIWN_BLOCK_TRACE"))
      fprintf(stderr,"hcrt-vm-provider-native unit=%u target_unit=%u callee='%s'\n",
              fix->owner+1,target->owner+1,name);
    return (int64_t)rip;
  }
  return -1;
}

int64_t AiwnHcrtVmUnit(int64_t *a) {
  HcCHashTable *table=(HcCHashTable *)(uintptr_t)a[1];
  switch (a[0]) {
  case UNIT_ARM:
    if (!AiwnHcrtVmUnitsRequested() || hcrt_unit.failed ||
        (hcrt_unit.phase!=0 && hcrt_unit.phase!=2) ||
        hcrt_unit.nunits==UNIT_PROVIDERS || hcrt_unit.verified!=hcrt_unit.nunits) return 0;
    if (!hcrt_unit.lto) {
      AirHcrtLtoOptions lopts={
        .mode=AIR_HCRT_LTO_FULL,
        .target_format=AIR_HCRT_FMT_AIRBC,
        .enable_const_fold=1,
        .enable_dce=1,
        .enable_pgo_order=1,
        .allow_legacy_import_syms=0,
        .pgo_profile_path=getenv("AIWN_HCRT_PGO_PROFILE")
      };
      hcrt_unit.lto=air_hcrt_lto_new(&lopts);
    }
    hcrt_unit.first=hcrt_unit.n;
    hcrt_unit.phase=1;
    return 1;
  case UNIT_SEAL:
    return hcrt_unit_seal(table,(size_t)a[2]);
  case UNIT_PLACE: {
    int ok=hcrt_unit_place(table,(uintptr_t)a[2]);
    if (ok && hcrt_unit.lto) {
      air_hcrt_lto_link(hcrt_unit.lto);
      const char *out_path=getenv("AIWN_HCRT_LTO_OUT");
      const char *out_fmt=getenv("AIWN_HCRT_LTO_FORMAT");
      if (out_path && out_path[0]) {
        AirHcrtFormat fmt=AIR_HCRT_FMT_AIRBC;
        if (out_fmt) air_hcrt_format_parse(out_fmt,&fmt);
        air_hcrt_lto_emit_file(hcrt_unit.lto,fmt,out_path);
      }
    }
    return ok;
  }
  case UNIT_ADDRESS: {
    HcrtUnitDef *e=hcrt_unit_target(table,(const char *)(uintptr_t)a[2]);
    if (!e) return -1;
    return e->bound ? (int64_t)(hcrt_unit.base+hcrt_unit.offset[e->owner]+e->body.rip) : -2;
  }
  case UNIT_IS_PROVIDER:
    return hcrt_unit.phase == 1 && hcrt_unit.provider == table;
  case UNIT_CLEAR:
    for (unsigned i=0; i<hcrt_unit.n; ++i)
      air_bytecode_buffer_dispose(&hcrt_unit.defs[i].body.wire);
    air_hcrt_lto_free(hcrt_unit.lto);
    memset(&hcrt_unit,0,sizeof hcrt_unit);
    return 1;
  case UNIT_CHECK_EXPORT: {
    HcrtUnitDef *e=hcrt_unit_find((const char *)table);
    if (hcrt_unit.phase!=2 || !e || e->owner+1!=hcrt_unit.nunits || e->listed ||
        e->body.rip!=(uintptr_t)a[2])
      return 0;
    e->listed=1;
    return 1;
  }
  case UNIT_CHECK_REF: {
    const HcCHash *h=(const HcCHash *)(uintptr_t)a[2];
    return !h || hcrt_unit_ref((const char *)h->str,h);
  }
  case UNIT_COUNT: {
    const char *count=getenv("AIWN_HCRT_VM_UNIT_COUNT");
    if (!count || !*count) return 1;
    return !count[1] && count[0]>='1' && count[0]<='0'+UNIT_PROVIDERS
             ? count[0]-'0' : 0;
  }
  case UNIT_CHECK_NATIVE: {
    const uint8_t *data=(const uint8_t *)table;
    if (hcrt_unit.phase!=2 || !data || hcrt_unit.verified+1!=hcrt_unit.nunits ||
        (size_t)a[2]!=hcrt_unit.size[hcrt_unit.verified]) return 0;
    for (unsigned i=hcrt_unit.first; i<hcrt_unit.n; ++i) {
      const HcrtUnitDef *e=&hcrt_unit.defs[i];
      if (!e->listed || e->ncalls!=e->nfixups)
        return hcrt_unit_bad("provider call and relocation census mismatch",e->body.name);
      for (unsigned j=0; j<e->padding; ++j)
        if (data[e->body.rip+e->native_bytes+j])
          return hcrt_unit_bad("provider has a nonzero unowned native tail",e->body.name);
    }
    for (unsigned i=0; i<hcrt_unit.nfixups; ++i) {
      const HcrtUnitFixup *fix=&hcrt_unit.fixups[i];
      if (fix->owner!=hcrt_unit.verified) continue;
      if (!hcrt_native_x64_call_site(data,hcrt_unit.size[fix->owner],fix->site))
        return hcrt_unit_bad("expected a direct x64 rel32 call or jump placeholder",NULL);
    }
    ++hcrt_unit.verified;
    return 1;
  }
  case UNIT_RECORD_FIXUP:
    return hcrt_unit_record_fixup((const char *)table,(uintptr_t)a[2]);
  case UNIT_RESOLVE_FIXUP:
    return hcrt_unit_resolve_fixup((const char *)table,(uintptr_t)a[2]);
  case UNIT_FIXUPS_DONE:
    if (hcrt_unit.phase!=3 || hcrt_unit.failed) return 0;
    for (unsigned i=0; i<hcrt_unit.nfixups; ++i)
      if (!hcrt_unit.fixups[i].resolved) return 0;
    return 1;
  default:
    return 0;
  }
}
