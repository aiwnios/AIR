/* Compile a second, explicitly selected entry from the same typed HolyC AIR.
 * The first-class HolyC symbol always keeps its ordinary native ABI. */
#include "private.h" /* air_release_allocation */
#ifndef AIR_ABI_PROFILE_H
#include "../../include/air/abi_profile.h"
#endif
extern _Noreturn void AiwnRejectClassicI64(const char *error);
enum { CLASSIC_DEF_LIMIT=16, CLASSIC_DEF_NAME=64, CLASSIC_DEF_BYTES=4096,
       CLASSIC_DEF_VALUES=256, CLASSIC_DEF_WORDS=8 };
typedef struct {
  char name[CLASSIC_DEF_NAME];
  CTask *owner;
  const HcCHashFun *pending;
  void *entry;
  int64_t size, argc;
  AirTlsModel tls_model;
  bool ready;
} ClassicDefinition;
static _Thread_local ClassicDefinition classic_defs[CLASSIC_DEF_LIMIT];
static _Thread_local unsigned classic_def_count;

/* Returns true when the active ABI profile requires real architectural
 * %fs:/%gs: segment prefixes rather than legacy Aiwnios Fs/Gs peepholes. */
static bool classic_uses_real_fs_gs(void) {
  const AirAbiProfile *abi = air_abi_current_profile();
  return abi && abi->tls_model == AIR_TLS_FS_GS_REAL;
}

static int classic_definition_name(const char *s) {
  if (!s || !*s) return 0;
  for (unsigned i=0; i<CLASSIC_DEF_NAME; ++i) {
    unsigned char c=(unsigned char)s[i];
    if (!c) return 1;
    if (!(c=='_' || (c>='a'&&c<='z') || (c>='A'&&c<='Z') ||
          (i && c>='0'&&c<='9'))) return 0;
  }
  return 0;
}

static ClassicDefinition *classic_find_definition(const char *name) {
  if (!classic_def_count || !name || !Fs) return NULL;
  for (unsigned i=0; i<classic_def_count; ++i)
    if (classic_defs[i].owner==Fs && !strcmp(classic_defs[i].name,name))
      return &classic_defs[i];
  return NULL;
}

const char *CL_DeclareClassicI64(const char *name, int64_t argc) {
  if (!Fs || !classic_definition_name(name) || argc<0 || argc>CLASSIC_DEF_WORDS)
    return "TempleOSDeclareClassicI64: expected a function name and 0 to 8 signed I64 arguments.\n";
  if (classic_find_definition(name))
    return "TempleOSDeclareClassicI64: this name already has a classic declaration.\n";
  if (classic_def_count==CLASSIC_DEF_LIMIT)
    return "TempleOSDeclareClassicI64: too many classic definitions in this batch.\n";
  const AirAbiProfile *abi = air_abi_current_profile();
  ClassicDefinition *d=&classic_defs[classic_def_count++];
  strcpy(d->name,name);
  d->owner=Fs;
  d->argc=argc;
  /* Capture the TLS model active at declaration time so #exe{} blocks that
   * temporarily push templeos-native keep real %fs:/%gs: semantics. */
  d->tls_model=abi ? abi->tls_model : AIR_TLS_FS_PEEPHOLE;
  return NULL;
}

void *CL_GetClassicI64(const char *name, int64_t argc, int64_t *size) {
  ClassicDefinition *d=classic_definition_name(name) ? classic_find_definition(name) : NULL;
  if (!d || !d->ready || d->argc!=argc) return NULL;
  if (size) *size=d->size;
  return d->entry;
}

static const HcCHashFun *classic_holyc_function(CCmpCtrl *cc) {
  return (const HcCHashFun *)(uintptr_t)cc->backend_user_data4;
}

static int classic_i64_type(const HcCHashClass *c) {
  if (!c || c->ptr_stars_cnt || c->size!=8) return 0;
  if ((c->base.base.type&HC_HTT_CLASS) && c->raw_type==RT_PTR) c=c->fwd_class;
  return c && c->size==8 && !c->ptr_stars_cnt &&
         (c->base.base.type&HC_HTT_INTERNAL_TYPE) && c->raw_type==RT_I64i;
}

static int classic_signature(const HcCHashFun *h, int64_t argc) {
  const uint32_t kinds=HC_HTT_FUN|HC_HTF_IMPORT;
  /* Special function modifiers include interrupt, argpop/noargpop and varargs.
   * The classic peer has its own fixed policy, not inherited source overrides. */
  if ((h->base.base.base.type&kinds)!=HC_HTT_FUN ||
      (h->base.flags&0x7f00u) || h->base.ptr_stars_cnt || h->arg_cnt!=argc ||
      !classic_i64_type(h->return_class))
    return 0;
  const HcCMemberLst *m=h->base.member_lst_and_root;
  for (int64_t i=0; i<argc; ++i,m=m->next)
    if (!m || (m->flags&(HC_MLF_FUN|HC_MLF_DOT_DOT_DOT|1u|4u)) || m->dim.next ||
        !classic_i64_type(m->member_class))
      return 0;
  return 1;
}

static int classic_frame_word(const AirFunction *f, unsigned id) {
  if (id>=f->nv || f->v[id].op!=AIR_FRAME_ADDR) return 0;
  int64_t off=(int64_t)f->v[id].imm;
  return off>=-f->frame_size && off<=f->neg_span+8 && !(off&7);
}

static const char *classic_check_body(const AirFunction *f) {
  if (!f->nb || f->nb>32 || f->nv>CLASSIC_DEF_VALUES || f->nvars>CLASSIC_DEF_VALUES ||
      f->frame_size<0 || f->frame_size>CLASSIC_DEF_BYTES ||
      f->neg_span<0 || f->neg_span>CLASSIC_DEF_BYTES ||
      f->is_aot || f->is_vararg || f->ret_f64 || f->has_setjmp || f->npins ||
      f->nasms || f->ncalls || f->nswitches || f->param_stack || f->sysv_ret_abi ||
      f->extra_frame || f->bc_fail_fn || f->x64_gnu_setjmp || !air_valid(f))
    return "classic I64 body uses unsupported calls, types, assembly, or frame effects";
  for (unsigned i=0; i<f->nb; ++i) {
    const AirBlock *b=&f->block[i];
    if (b->exit==AIR_RET || b->exit==AIR_JNZ) {
      if (f->v[b->result].op==AIR_FRAME_ADDR) return "classic I64 body leaks its frame address";
    }
    if (b->exit==AIR_RET || b->exit==AIR_NEXT) continue;
    if ((b->exit!=AIR_JMP && b->exit!=AIR_JNZ) || b->target<=i)
      return "classic I64 body requires local forward control flow";
  }
  for (unsigned i=0; i<f->nv; ++i) {
    const AirValue *v=&f->v[i];
    if (v->op==AIR_NOP) continue;
    if (v->type!=AIR_I64 && v->type!=AIR_U64 && v->type!=AIR_BOOL)
      return "classic I64 body requires integer values";
    switch (v->op) {
    case AIR_ARG: case AIR_IMM: case AIR_COPY: case AIR_VGET: case AIR_VSET:
    case AIR_NEG: case AIR_BNOT: case AIR_ZERO:
    case AIR_ADD: case AIR_SUB: case AIR_MUL: case AIR_AND: case AIR_OR: case AIR_XOR:
    case AIR_SHL: case AIR_SHR: case AIR_SAR: case AIR_ICMP: case AIR_SELECT:
      break;
    case AIR_FRAME_ADDR:
      continue;
    case AIR_LOAD: case AIR_STORE:
      if (!classic_frame_word(f,v->a) || (v->aux&~16)!=8 ||
          (v->op==AIR_STORE && f->v[v->b].op==AIR_FRAME_ADDR))
        return "classic I64 body requires private word-sized frame accesses";
      continue;
    default:
      return "classic I64 body uses an unsupported AIR operation";
    }
    const unsigned args[]={v->a,v->b,v->c};
    for (int j=0; j<air_arity(v->op); ++j)
      if (f->v[args[j]].op==AIR_FRAME_ADDR)
        return "classic I64 body leaks its frame address";
  }
  return NULL;
}

static const char *classic_emit_definition(CCmpCtrl *cc, const AirLower *al, CHeapCtrl *heap) {
  if (!classic_def_count) return NULL;
  const HcCHashFun *h=classic_holyc_function(cc);
  ClassicDefinition *d=h ? classic_find_definition((const char *)h->base.base.base.str) : NULL;
  if (!d) return NULL;
  if (d->entry) return "classic I64 definition was already compiled";
  if (!classic_signature(h,d->argc) || (int64_t)al->f.argc!=d->argc)
    return "classic I64 definition requires the declared fixed signed-I64 signature";
  if (al->ndata || al->nasm_relocs || al->ninline_relocs)
    return "classic I64 definition cannot have data or relocations";
  const char *error=classic_check_body(&al->f);
  if (error) return error;

  const AirAbiProfile *abi = air_abi_current_profile();
  const bool real_fs_gs = (d->tls_model == AIR_TLS_FS_GS_REAL) || classic_uses_real_fs_gs();
  AirFunction f={0};
  AirAllocation a={0};
  X64Layout l={0};
  AirOffsets off={0};
  X64Stream s={0};
  if (!air_function_clone(&al->f,&f)) return "cannot clone classic I64 AIR";
  /* Align the frame only when the active ABI profile requires 16-byte stack
   * alignment; pure TempleOS classic push ABI uses 8-byte alignment. */
  f.x64_realign_rsp = (!abi || abi->stack_align >= 16) ? 1 : 0;
  f.x64_no_sse=f.x64_no_x87=1;
  (void)real_fs_gs; /* Selected lowering distinguishes AIR_TLS_FS_PEEPHOLE vs AIR_TLS_FS_GS_REAL. */
  if (!air_optimize_target(&f,&a,0))
    error="cannot allocate classic I64 AIR";
  else if (!(error=classic_check_body(&f))) {
    if (!x64_allocate_mode(&f,&a,&l,NULL,1) || !x64_generate_mode(&f,&a,&l,&off,&s,0) ||
        off.nblob_refs || off.nladdr_refs || !s.len || s.len>CLASSIC_DEF_BYTES) {
      error="cannot emit bounded relocation-free classic I64 code";
    } else {
      void *raw=CL_CodeAlloc(heap,(int64_t)s.len);
      if (!raw) error="cannot allocate classic I64 code";
      else {
        void *rw=CL_CodeWritePtr(raw);
        memcpy(rw,s.bytes,s.len);
        d->entry=aiwn_publish_code_ptr(rw);
        d->size=(int64_t)s.len;
        d->pending=h;
      }
    }
  }
  free(l.arg_is_reg);
  free(l.arg_loc);
  free(off.end);
  free(off.block);
  free(off.blob_refs);
  free(off.laddr_refs);
  free(s.bytes);
  air_release_allocation(&a);
  air_function_free(&f);
  return error;
}

static void classic_confirm_definition(CCmpCtrl *cc) {
  if (!classic_def_count) return;
  const HcCHashFun *h=classic_holyc_function(cc);
  ClassicDefinition *d=h ? classic_find_definition((const char *)h->base.base.base.str) : NULL;
  if (d && d->pending==h) {
    d->ready=true;
    d->pending=NULL;
  }
}
