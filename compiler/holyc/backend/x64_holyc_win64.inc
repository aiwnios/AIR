// Separate opt-in Win64 PE/COFF consumer of freestanding x64 AIR code.
// Compiles HolyC-lowered AirFunctions through AIR's existing x64-win64 emitter
// without modifying the host Linux SysV compilation path, HCRT2.BIN, or CIR.
#include "air/air.h"

#define HCW64_MAX_FUNS 32
#define HCW64_MAX_REFS 128
#define HCW64_MAX_TEXT (128 * 1024)
#define HCW64_MAX_NAME 64
#define HCW64_MAX_ARGS 16
#define HCW64_PUBLIC (1u << 24) // HTF_PUBLIC (KernelA.HH)

#define HCW64_IMAGE_FILE_MACHINE_AMD64 0x8664u
#define HCW64_IMAGE_SCN_CNT_CODE 0x00000020u
#define HCW64_IMAGE_SCN_LNK_INFO 0x00000200u
#define HCW64_IMAGE_SCN_LNK_REMOVE 0x00000800u
#define HCW64_IMAGE_SCN_ALIGN_1BYTES 0x00100000u
#define HCW64_IMAGE_SCN_ALIGN_16BYTES 0x00500000u
#define HCW64_IMAGE_SCN_MEM_EXECUTE 0x20000000u
#define HCW64_IMAGE_SCN_MEM_READ 0x40000000u
#define HCW64_IMAGE_REL_AMD64_REL32 0x0004u
#define HCW64_IMAGE_SYM_CLASS_EXTERNAL 2u
#define HCW64_IMAGE_SYM_CLASS_STATIC 3u
#define HCW64_IMAGE_SYM_DTYPE_FUNCTION 0x0020u

typedef struct {
  const HcCHashFun *decl;
  char name[HCW64_MAX_NAME];
  unsigned offset, size, arity;
  int is_public;
} HcWin64Function;

typedef struct {
  char name[HCW64_MAX_NAME];
  unsigned offset, arity, sym_idx;
} HcWin64Ref;

typedef struct {
  HcCHashTable *table;
  const char *path; // process configuration, not guest storage
  unsigned nf, nr, len;
  int failed;
  HcWin64Function funcs[HCW64_MAX_FUNS];
  HcWin64Ref refs[HCW64_MAX_REFS];
  uint8_t text[HCW64_MAX_TEXT];
} HcWin64Module;

static _Thread_local HcWin64Module *hcw64_module;

static void hcw64_reject(const char *why, const char *name) {
  if (!hcw64_module->failed)
    fprintf(stderr, "HolyC Win64: %s (%s)\n", why, name ? name : "?");
  hcw64_module->failed = 1;
}

static int hcw64_ident_char(unsigned char c, int noninitial) {
  return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '_' ||
         (noninitial && c >= '0' && c <= '9');
}

static int hcw64_ident(const char *name) {
  if (!name || !hcw64_ident_char((unsigned char)name[0], 0)) return 0;
  for (unsigned i = 1; i < HCW64_MAX_NAME; ++i) {
    if (!name[i]) return 1;
    if (!hcw64_ident_char((unsigned char)name[i], 1)) return 0;
  }
  return 0;
}

static int hcw64_i64(const HcCHashClass *c) {
  if (!c || c->ptr_stars_cnt || c->size != 8) return 0;
  if ((c->base.base.type & HC_HTT_CLASS) && c->raw_type == RT_PTR) c = c->fwd_class;
  return c && c->size == 8 && !c->ptr_stars_cnt &&
         (c->base.base.type & HC_HTT_INTERNAL_TYPE) && c->raw_type == RT_I64i;
}

static int hcw64_signature(const HcCHashFun *f) {
  if (!f || (f->base.base.base.type & (HC_HTT_FUN | HC_HTF_RESOLVE | HC_HTF_IMPORT)) !=
                (HC_HTT_FUN | HC_HTF_RESOLVE) ||
      f->base.ptr_stars_cnt || (f->base.flags & 0x7f00u) ||
      f->arg_cnt > HCW64_MAX_ARGS || !hcw64_i64(f->return_class))
    return 0;
  const HcCMemberLst *m = f->base.member_lst_and_root;
  for (unsigned i = 0; i < f->arg_cnt; ++i, m = m->next) {
    if (!m || (m->flags & (HC_MLF_FUN | HC_MLF_DOT_DOT_DOT)) || m->dim.next ||
        !hcw64_i64(m->member_class))
      return 0;
  }
  return 1;
}

static int hcw64_frame_operand(const AirFunction *f, unsigned id) {
  return id < f->nv && f->v[id].op == AIR_FRAME_ADDR;
}

static const char *hcw64_validate_air(const AirLower *al, int *arity,
                                      unsigned *short_calls_out) {
  const AirFunction *f = &al->f;
  unsigned short_calls = 0;
  if (f->npins || f->nasms || f->has_setjmp || f->is_vararg || f->ret_f64 ||
      f->sysv_ret_abi || f->param_stack || f->extra_frame || f->bc_fail_fn ||
      f->argc > HCW64_MAX_ARGS || f->frame_size < 0 || f->frame_size > 4096 ||
      f->neg_span < 0 || f->neg_span > 4096 || al->ndata > HCW64_MAX_REFS)
    return "non-scalar or runtime-dependent AIR function";
  for (unsigned i = 0; i < f->argc; ++i)
    if (f->param_f64[i]) return "non-integer ABI parameter";
  for (unsigned i = 0; i < f->nb; ++i) {
    const AirBlock *b = &f->block[i];
    if (b->exit != AIR_NEXT && b->exit != AIR_RET && b->exit != AIR_JMP &&
        b->exit != AIR_JNZ)
      return "non-local control flow";
    if ((b->exit == AIR_RET || b->exit == AIR_JNZ) &&
        (hcw64_frame_operand(f, b->result) ||
         (b->result < f->nv && f->v[b->result].op == AIR_SHORT_ADDR)))
      return "escaping frame or code address";
  }
  for (unsigned i = 0; i < f->nv; ++i) {
    const AirValue *v = &f->v[i];
    if (v->op == AIR_NOP) continue;
    if (v->type != AIR_I64 && v->type != AIR_U64) return "non-word AIR value";
    switch (v->op) {
    case AIR_ARG: case AIR_IMM: case AIR_COPY: case AIR_VGET: case AIR_VSET:
    case AIR_NEG: case AIR_BNOT: case AIR_ZERO: case AIR_SEXT: case AIR_ZEXT:
    case AIR_ADD: case AIR_SUB: case AIR_MUL: case AIR_SDIV: case AIR_UDIV:
    case AIR_SMOD: case AIR_UMOD: case AIR_AND: case AIR_OR: case AIR_XOR:
    case AIR_SHL: case AIR_SHR: case AIR_SAR: case AIR_ICMP: case AIR_SELECT:
      break;
    case AIR_SHORT_ADDR: {
      /* IC_SHORT_ADDR emits a placeholder AIR_SHORT_ADDR before IC_CALL turns
       * it into a direct is_short=1 call. Allow only unconsumed placeholders. */
      if (v->aux < 0 || v->aux >= al->ndata || al->data[v->aux].kind != DK_SHORT ||
          !al->data[v->aux].misc || CL_MiscLo(al->data[v->aux].misc))
        return "invalid short address";
      continue;
    }
    case AIR_FRAME_ADDR: {
      int64_t off = (int64_t)v->imm;
      if (off < -f->frame_size || off > f->neg_span + 8)
        return "out-of-frame access";
      continue;
    }
    case AIR_LOAD: case AIR_STORE: {
      if (!hcw64_frame_operand(f, v->a) || (v->aux & 0x2f) != 8 ||
          (v->op == AIR_STORE &&
           (hcw64_frame_operand(f, v->b) ||
            (v->b < f->nv && f->v[v->b].op == AIR_SHORT_ADDR))))
        return "non-private memory access";
      continue;
    }
    case AIR_CALL: {
      const AirCall *c = &f->calls[v->aux];
      int di = c->short_data_idx;
      if (c->is_short != 1 || di < 0 || di >= al->ndata ||
          c->nargs > HCW64_MAX_ARGS || c->is_vararg || c->ret_f64 ||
          c->sysv_ret_abi || c->x64_ms_abi || c->x64_tls_gd ||
          al->data[di].kind != DK_SHORT || !al->data[di].misc ||
          CL_MiscLo(al->data[di].misc))
        return "non-local or unsupported call";
      if (arity[di] >= 0 && (unsigned)arity[di] != c->nargs)
        return "call arity mismatch";
      arity[di] = (int)c->nargs;
      for (unsigned j = 0; j < c->nargs; ++j) {
        const AirCallArg *a = &f->call_args[c->arg_start + j];
        if (a->is_f64 || a->on_stack.size || hcw64_frame_operand(f, a->val) ||
            (a->val < f->nv && f->v[a->val].op == AIR_SHORT_ADDR))
          return "non-scalar call argument";
      }
      short_calls++;
      continue;
    }
    default:
      return air_opcode_name(v->op);
    }
    int n = air_arity(v->op);
    if ((n >= 1 && (hcw64_frame_operand(f, v->a) || (v->a < f->nv && f->v[v->a].op == AIR_SHORT_ADDR))) ||
        (n >= 2 && (hcw64_frame_operand(f, v->b) || (v->b < f->nv && f->v[v->b].op == AIR_SHORT_ADDR))) ||
        (n >= 3 && (hcw64_frame_operand(f, v->c) || (v->c < f->nv && f->v[v->c].op == AIR_SHORT_ADDR))))
      return "escaping frame or code address";
  }
  *short_calls_out = short_calls;
  return NULL;
}

static void hcw64_free_clone(AirFunction *w) {
  free(w->v);
  free(w->block);
  free(w->vars);
  free(w->calls);
  free(w->call_args);
  free(w->param_f64);
  memset(w, 0, sizeof *w);
}

/* Clone al->f into a standalone Win64 AirFunction and materialize each local
 * is_short=1 call as AIR_SHORT_ADDR + indirect AIR_CALL(is_short=0). AIR's
 * existing x64-win64 emitter rejects short-table calls, while AIR_SHORT_ADDR
 * emits RIP-relative LEA with an AIR_RELOC_X64_SHORT_ADDR fixup that maps
 * directly to COFF IMAGE_REL_AMD64_REL32. */
static int hcw64_clone_for_win64(const AirFunction *src, unsigned short_calls,
                                 AirFunction *dst) {
  memset(dst, 0, sizeof *dst);
  if (src->nv > AIR_MAX_VALUES - short_calls) return 0;
  unsigned new_cap = src->nv + short_calls;
  unsigned *map = (unsigned *)calloc(src->nv ? src->nv : 1, sizeof *map);
  dst->v = (AirValue *)calloc(new_cap ? new_cap : 1, sizeof *dst->v);
  dst->block = (AirBlock *)calloc(src->nb ? src->nb : 1, sizeof *dst->block);
  if (src->nvars)
    dst->vars = (AirVar *)malloc(src->nvars * sizeof *dst->vars);
  if (src->ncalls)
    dst->calls = (AirCall *)malloc(src->ncalls * sizeof *dst->calls);
  if (src->ncall_args)
    dst->call_args = (AirCallArg *)malloc(src->ncall_args * sizeof *dst->call_args);
  if (src->argc)
    dst->param_f64 = (uint8_t *)malloc(src->argc * sizeof *dst->param_f64);
  if (!map || !dst->v || !dst->block || (src->nvars && !dst->vars) ||
      (src->ncalls && !dst->calls) || (src->ncall_args && !dst->call_args) ||
      (src->argc && !dst->param_f64)) {
    free(map);
    hcw64_free_clone(dst);
    return 0;
  }
  dst->vcap = new_cap;
  dst->nb = src->nb;
  dst->bcap = src->nb;
  dst->nvars = src->nvars;
  dst->varcap = src->nvars;
  if (src->nvars) memcpy(dst->vars, src->vars, src->nvars * sizeof *dst->vars);
  dst->ncalls = src->ncalls;
  dst->callcap = src->ncalls;
  if (src->ncalls) memcpy(dst->calls, src->calls, src->ncalls * sizeof *dst->calls);
  dst->ncall_args = src->ncall_args;
  dst->call_argcap = src->ncall_args;
  if (src->ncall_args)
    memcpy(dst->call_args, src->call_args, src->ncall_args * sizeof *dst->call_args);
  dst->argc = src->argc;
  dst->param_cap = src->argc;
  if (src->argc) memcpy(dst->param_f64, src->param_f64, src->argc);
  dst->frame_size = src->frame_size;
  dst->neg_span = src->neg_span;
  dst->is_aot = 1;
  dst->use_avx = src->use_avx;
  dst->use_cfg_analysis = 1;
  dst->skip_verify = 0;

  unsigned out_nv = 0;
  for (unsigned k = 0; k < src->nb; ++k) {
    const AirBlock *sb = &src->block[k];
    AirBlock *db = &dst->block[k];
    *db = *sb;
    db->start = out_nv;
    for (unsigned i = sb->start; i < sb->end; ++i) {
      AirValue v = src->v[i];
      if (v.op == AIR_CALL) {
        AirCall *c = &dst->calls[v.aux];
        unsigned addr_id = out_nv++;
        dst->v[addr_id] = (AirValue){
          .op = AIR_SHORT_ADDR,
          .type = AIR_I64,
          .aux = c->short_data_idx,
          .line = v.line,
        };
        for (unsigned j = 0; j < c->nargs; ++j) {
          AirCallArg *arg = &dst->call_args[c->arg_start + j];
          arg->val = map[arg->val];
        }
        c->is_short = 0;
        c->is_self_tail = 0;
        c->short_data_idx = 0;
        v.a = addr_id;
        v.b = 0;
        v.c = 0;
        unsigned call_id = out_nv++;
        dst->v[call_id] = v;
        map[i] = call_id;
      } else if (v.op == AIR_SHORT_ADDR) {
        unsigned nid = out_nv++;
        dst->v[nid] = (AirValue){.op = AIR_NOP, .type = AIR_I64, .line = v.line};
        map[i] = nid;
      } else {
        int n = air_arity(v.op);
        if (n >= 1) v.a = map[v.a];
        if (n >= 2) v.b = map[v.b];
        if (n >= 3) v.c = map[v.c];
        unsigned nid = out_nv++;
        dst->v[nid] = v;
        map[i] = nid;
      }
    }
    db->end = out_nv;
    if (air_exit_has_value(db->exit)) db->result = map[sb->result];
  }
  dst->nv = out_nv;
  free(map);
  return 1;
}

static void hcw64_capture(CCmpCtrl *cc, const AirLower *al) {
  HcWin64Module *m = hcw64_module;
  if (m->failed) return;
  const HcCHashFun *decl = (const HcCHashFun *)(uintptr_t)cc->backend_user_data4;
  if (!decl) return;
  const char *name = (const char *)decl->base.base.base.str;
  if ((HcCHashTable *)(uintptr_t)cc->backend_user_data5 != m->table ||
      !hcw64_signature(decl) || !hcw64_ident(name) || decl->arg_cnt != al->f.argc) {
    hcw64_reject("not a named fixed I64 Win64 function of this module", name);
    return;
  }
  if (m->nf == HCW64_MAX_FUNS) {
    hcw64_reject("module exceeds function bound", name);
    return;
  }
  for (unsigned i = 0; i < m->nf; ++i) {
    if (!strcmp(m->funcs[i].name, name)) {
      hcw64_reject("duplicate function", name);
      return;
    }
  }
  int arity[HCW64_MAX_REFS];
  for (unsigned i = 0; i < HCW64_MAX_REFS; ++i) arity[i] = -1;
  unsigned short_calls = 0;
  const char *why = hcw64_validate_air(al, arity, &short_calls);
  if (why) {
    hcw64_reject(why, name);
    return;
  }
  AirFunction win_f;
  if (!hcw64_clone_for_win64(&al->f, short_calls, &win_f)) {
    hcw64_reject("could not prepare Win64 AIR copy", name);
    return;
  }
  AirMachineCode code = {0};
  AirRelocs relocs = {0};
  AirCompileError err = {0};
  int ok = air_compile_detailed(AIR_TARGET_X64_WIN64, &win_f, &code, &relocs, &err);
  if (!ok) {
    hcw64_free_clone(&win_f);
    air_relocs_dispose(&relocs);
    air_machine_code_dispose(&code);
    hcw64_reject(err.message ? err.message : "Win64 codegen failed", name);
    return;
  }
  for (unsigned i = 0; i < al->f.nv; ++i) {
    if (al->f.v[i].op == AIR_FRAME_ADDR &&
        (int64_t)win_f.x64_frame_base_disp + (int64_t)al->f.v[i].imm > -8) {
      hcw64_free_clone(&win_f);
      air_relocs_dispose(&relocs);
      air_machine_code_dispose(&code);
      hcw64_reject("out-of-frame access", name);
      return;
    }
  }
  hcw64_free_clone(&win_f);

  unsigned start = (m->len + 15u) & ~15u;
  if (!code.size || start > HCW64_MAX_TEXT || code.size > HCW64_MAX_TEXT - start ||
      relocs.count > HCW64_MAX_REFS - m->nr) {
    air_relocs_dispose(&relocs);
    air_machine_code_dispose(&code);
    hcw64_reject("module exceeds pilot bounds", name);
    return;
  }
  for (size_t i = 0; i < relocs.count; ++i) {
    const AirReloc *r = &relocs.items[i];
    if (r->kind != AIR_RELOC_X64_SHORT_ADDR || r->addend != 0 ||
        r->id >= (unsigned)al->ndata || arity[r->id] < 0 ||
        r->site < 3 || (size_t)r->site + 4 > code.size) {
      air_relocs_dispose(&relocs);
      air_machine_code_dispose(&code);
      hcw64_reject("unsupported Win64 relocation shape", name);
      return;
    }
    const uint8_t *p = code.bytes + r->site - 3;
    if ((p[0] != 0x48 && p[0] != 0x4c) || p[1] != 0x8d || (p[2] & 0xc7u) != 0x05u ||
        p[3] || p[4] || p[5] || p[6]) {
      air_relocs_dispose(&relocs);
      air_machine_code_dispose(&code);
      hcw64_reject("relocation site is not RIP-relative LEA", name);
      return;
    }
    const char *target = CL_RelocName(al->data[r->id].misc);
    if (!hcw64_ident(target)) {
      air_relocs_dispose(&relocs);
      air_machine_code_dispose(&code);
      hcw64_reject("unrepresentable local function name", name);
      return;
    }
    HcWin64Ref *ref = &m->refs[m->nr++];
    strcpy(ref->name, target);
    ref->offset = start + r->site;
    ref->arity = (unsigned)arity[r->id];
    ref->sym_idx = 0;
  }
  HcWin64Function *func = &m->funcs[m->nf++];
  strcpy(func->name, name);
  func->decl = decl;
  func->offset = start;
  func->size = (unsigned)code.size;
  func->arity = decl->arg_cnt;
  func->is_public = (decl->base.base.base.type & HCW64_PUBLIC) != 0;
  memset(m->text + m->len, 0x90, start - m->len);
  memcpy(m->text + start, code.bytes, code.size);
  m->len = start + func->size;
  air_relocs_dispose(&relocs);
  air_machine_code_dispose(&code);
}

static const HcCHash *hcw64_bound(const HcCHashTable *t, const char *name) {
  uint64_t slot = (uint64_t)HcHashMix(HcHashStr((const uint8_t *)name)) & (uint64_t)t->mask;
  for (const HcCHash *h = t->body[slot]; h; h = h->next)
    if ((h->type & (HC_HTT_FUN | HC_HTT_GLBL_VAR)) && !strcmp((const char *)h->str, name))
      return h;
  return NULL;
}

static void hcw64_put_u16(uint8_t *p, uint16_t v) {
  p[0] = (uint8_t)(v & 0xffu);
  p[1] = (uint8_t)((v >> 8) & 0xffu);
}

static void hcw64_put_u32(uint8_t *p, uint32_t v) {
  p[0] = (uint8_t)(v & 0xffu);
  p[1] = (uint8_t)((v >> 8) & 0xffu);
  p[2] = (uint8_t)((v >> 16) & 0xffu);
  p[3] = (uint8_t)((v >> 24) & 0xffu);
}

static void hcw64_write_coff(HcWin64Module *m) {
  unsigned publics = 0;
  for (unsigned i = 0; i < m->nf; ++i) {
    HcWin64Function *f = &m->funcs[i];
    if (hcw64_bound(m->table, f->name) != &f->decl->base.base.base ||
        (f->decl->base.flags & HC_CF_EXTERN) || !hcw64_signature(f->decl) ||
        f->arity != f->decl->arg_cnt ||
        f->is_public != !!(f->decl->base.base.base.type & HCW64_PUBLIC)) {
      hcw64_reject("function rebound during AOT", f->name);
      return;
    }
    publics += (unsigned)f->is_public;
  }
  if (!publics) {
    hcw64_reject("no public functions", NULL);
    return;
  }
  for (unsigned i = 0; i < m->nr; ++i) {
    HcWin64Ref *r = &m->refs[i];
    unsigned j = 0;
    while (j < m->nf && strcmp(m->funcs[j].name, r->name)) ++j;
    if (j == m->nf || m->funcs[j].is_public || m->funcs[j].arity != r->arity) {
      hcw64_reject("edge is not a matching private module function", r->name);
      return;
    }
    r->sym_idx = j;
  }

  /* Build .drectve linker export switches for public functions only. */
  char drectve[HCW64_MAX_FUNS * (HCW64_MAX_NAME + 12)];
  uint32_t drectve_len = 0;
  for (unsigned i = 0; i < m->nf; ++i) {
    if (!m->funcs[i].is_public) continue;
    int wrote = snprintf(drectve + drectve_len, sizeof drectve - drectve_len,
                         " -export:%s", m->funcs[i].name);
    if (wrote <= 0 || (size_t)wrote >= sizeof drectve - drectve_len) {
      hcw64_reject("export directive overflow", m->funcs[i].name);
      return;
    }
    drectve_len += (uint32_t)wrote;
  }

  /* Build COFF string table for names longer than 8 bytes. */
  uint8_t strtab[4 + HCW64_MAX_FUNS * HCW64_MAX_NAME];
  uint32_t strtab_len = 4;
  uint32_t name_off[HCW64_MAX_FUNS] = {0};
  for (unsigned i = 0; i < m->nf; ++i) {
    size_t nlen = strlen(m->funcs[i].name);
    if (nlen > 8) {
      if (strtab_len + nlen + 1 > sizeof strtab) {
        hcw64_reject("COFF string table overflow", m->funcs[i].name);
        return;
      }
      name_off[i] = strtab_len;
      memcpy(strtab + strtab_len, m->funcs[i].name, nlen + 1);
      strtab_len += (uint32_t)(nlen + 1);
    }
  }
  hcw64_put_u32(strtab, strtab_len);

  const uint32_t hdr_bytes = 20u + 2u * 40u; // COFF header + 2 sections (.text, .drectve)
  const uint32_t text_off = (hdr_bytes + 15u) & ~15u;
  const uint32_t reloc_off = text_off + m->len;
  const uint32_t reloc_bytes = m->nr * 10u;
  const uint32_t drectve_off = reloc_off + reloc_bytes;
  const uint32_t symtab_off = drectve_off + drectve_len;
  const uint32_t symtab_bytes = m->nf * 18u;
  const uint32_t total_bytes = symtab_off + symtab_bytes + strtab_len;

  uint8_t *buf = (uint8_t *)calloc(1, total_bytes);
  if (!buf) {
    hcw64_reject("out of memory writing COFF", NULL);
    return;
  }

  /* IMAGE_FILE_HEADER (20 bytes) */
  hcw64_put_u16(buf + 0, HCW64_IMAGE_FILE_MACHINE_AMD64);
  hcw64_put_u16(buf + 2, 2u);
  hcw64_put_u32(buf + 4, 0u);
  hcw64_put_u32(buf + 8, symtab_off);
  hcw64_put_u32(buf + 12, m->nf);
  hcw64_put_u16(buf + 16, 0u);
  hcw64_put_u16(buf + 18, 0u);

  /* Section 1: .text (40 bytes at offset 20) */
  uint8_t *sh_text = buf + 20;
  memcpy(sh_text + 0, ".text\0\0\0", 8);
  hcw64_put_u32(sh_text + 16, m->len);
  hcw64_put_u32(sh_text + 20, text_off);
  hcw64_put_u32(sh_text + 24, m->nr ? reloc_off : 0u);
  hcw64_put_u16(sh_text + 32, (uint16_t)m->nr);
  hcw64_put_u32(sh_text + 36,
                HCW64_IMAGE_SCN_CNT_CODE | HCW64_IMAGE_SCN_MEM_EXECUTE |
                HCW64_IMAGE_SCN_MEM_READ | HCW64_IMAGE_SCN_ALIGN_16BYTES);

  /* Section 2: .drectve (40 bytes at offset 60) */
  uint8_t *sh_dir = buf + 60;
  memcpy(sh_dir + 0, ".drectve", 8);
  hcw64_put_u32(sh_dir + 16, drectve_len);
  hcw64_put_u32(sh_dir + 20, drectve_off);
  hcw64_put_u32(sh_dir + 36,
                HCW64_IMAGE_SCN_LNK_INFO | HCW64_IMAGE_SCN_LNK_REMOVE |
                HCW64_IMAGE_SCN_ALIGN_1BYTES);

  /* Raw section payloads & relocations */
  memcpy(buf + text_off, m->text, m->len);
  for (unsigned i = 0; i < m->nr; ++i) {
    uint8_t *re = buf + reloc_off + i * 10u;
    hcw64_put_u32(re + 0, m->refs[i].offset);
    hcw64_put_u32(re + 4, m->refs[i].sym_idx);
    hcw64_put_u16(re + 8, HCW64_IMAGE_REL_AMD64_REL32);
  }
  memcpy(buf + drectve_off, drectve, drectve_len);

  /* COFF symbol table (18 bytes per entry) */
  for (unsigned i = 0; i < m->nf; ++i) {
    uint8_t *sy = buf + symtab_off + i * 18u;
    size_t nlen = strlen(m->funcs[i].name);
    if (nlen <= 8) {
      memcpy(sy, m->funcs[i].name, nlen);
    } else {
      hcw64_put_u32(sy + 0, 0u);
      hcw64_put_u32(sy + 4, name_off[i]);
    }
    hcw64_put_u32(sy + 8, m->funcs[i].offset);
    hcw64_put_u16(sy + 12, 1u); // 1-based section index (.text)
    hcw64_put_u16(sy + 14, HCW64_IMAGE_SYM_DTYPE_FUNCTION);
    sy[16] = (uint8_t)(m->funcs[i].is_public ? HCW64_IMAGE_SYM_CLASS_EXTERNAL
                                             : HCW64_IMAGE_SYM_CLASS_STATIC);
    sy[17] = 0u;
  }

  /* COFF string table */
  memcpy(buf + symtab_off + symtab_bytes, strtab, strtab_len);

  FILE *out = fopen(m->path, "wbx");
  if (!out) {
    free(buf);
    hcw64_reject("cannot create a new COFF output", NULL);
    return;
  }
  size_t wrote = fwrite(buf, 1, total_bytes, out);
  int close_rc = fclose(out);
  free(buf);
  if (wrote != total_bytes || close_rc) {
    remove(m->path);
    hcw64_reject("could not complete COFF output", NULL);
  }
}

void AiwnHcWin64Scope(HcCHashTable *table, int64_t op) {
  if (!table) return;
  if (op == 0) {
    const char *path = getenv("AIWN_HOLYC_WIN64_OUTPUT");
    if (!path || !*path) return;
    if (hcw64_module) {
      hcw64_reject("nested Win64 COFF module", NULL);
      return;
    }
    hcw64_module = (HcWin64Module *)calloc(1, sizeof *hcw64_module);
    if (!hcw64_module) {
      fputs("HolyC Win64: out of memory\n", stderr);
      return;
    }
    hcw64_module->table = table;
    hcw64_module->path = path;
  } else if (hcw64_module && hcw64_module->table == table) {
    if (op == 1 && !hcw64_module->failed) hcw64_write_coff(hcw64_module);
    free(hcw64_module);
    hcw64_module = NULL;
  }
}
