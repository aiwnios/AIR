// A separate ELF consumer of freestanding x64 AIR code, not a BIN loader.
#include "ias_elf.h"
#include "air/bytecode.h"
#include "air/hcrt_lto.h"
#include <elf.h>
#include "runtime/debugger/holyc_dwarf.inc"
#if defined(AIWN_EXPERIMENTAL_HOLYC_ELF_LOAD)
#include "runtime/loader/holyc_elf_load.h"
#endif

#define HCEL_MAX_FUNS 64
#define HCEL_MAX_REFS 512
#define HCEL_MAX_DATA 256
#define HCEL_MAX_EXTERN 128
#define HCEL_MAX_TEXT (512 * 1024)
#define HCEL_MAX_NAME 64
#define HCEL_PUBLIC (1u << 24) // HTF_PUBLIC (KernelA.HH)
#define HCEL_VARGS (1u << 14)  // HTF_VAR_ARGS (KernelA.HH)

typedef struct {
  const HcCHashFun *decl;
  char name[HCEL_MAX_NAME];
  unsigned offset, size, arity;
  int public;
} HcElfFunction;

typedef struct {
  char name[HCEL_MAX_NAME];
  unsigned offset, arity, func_idx;
} HcElfRef;

/* One RIP-relative reference to an AIR data item (string literal, global). */
typedef struct {
  unsigned data_slot, site, func_idx;
  int64_t addend;
} HcElfDataRef;

/* Direct code-address reference (AIR_SHORT_ADDR), used for &Function. */
typedef struct {
  char name[HCEL_MAX_NAME];
  unsigned site;
} HcElfAddrRef;

/* Resolved storage for one referenced data item. section: 0 .rodata
 * (literal bytes), 1 .data (an 8-byte pointer cell). A .data cell is
 * initialized with the address of `target` by an R_X86_64_64 relocation;
 * target_defined says the target storage lives in this module too. */
typedef struct {
  unsigned data_idx;
  CCodeMisc *misc;
  char name[HCEL_MAX_NAME];
  char target[HCEL_MAX_NAME];
  unsigned char *bytes;
  unsigned char *init;
  size_t len, align, offset;
  size_t init_len, init_align, target_offset;
  int section, global, target_defined;
} HcElfData;

typedef struct {
  const char *source, *staged;
  DwBytes sec[DW_COUNT];
  DwRef rels[HCEL_MAX_FUNS * DW_MAX_REFS];
  unsigned nrels;
} HcElfDwarf;

typedef struct {
  HcCHashTable *table;
  const char *path; // process configuration, not guest storage
  const char *wasm_path;
  AirHcrtLtoModule *lto;
  uint32_t lto_unit;
  HcElfDwarf *debug;
#if defined(AIWN_EXPERIMENTAL_HOLYC_ELF_LOAD)
  const char *late_export;
  const char *late_exports_v2[AIWN_HC_ELF_I64_ROWS];
#endif
  unsigned nf, nr, ndref, ndata, naref, len;
  int failed, extended;
  HcElfFunction funcs[HCEL_MAX_FUNS];
  HcElfRef refs[HCEL_MAX_REFS];
  HcElfDataRef drefs[HCEL_MAX_DATA];
  HcElfAddrRef arefs[HCEL_MAX_DATA];
  HcElfData data[HCEL_MAX_DATA];
  uint8_t text[HCEL_MAX_TEXT];
} HcElfModule;

static _Thread_local HcElfModule *hcel_module;

static void hcel_reject(const char *why, const char *name) {
  if (!hcel_module->failed) fprintf(stderr, "HolyC ELF: %s (%s)\n", why, name ? name : "?");
  hcel_module->failed = 1;
}

static int hcel_ident_char(unsigned char c, int noninitial) {
  return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '_' ||
         (noninitial && c >= '0' && c <= '9');
}
static int hcel_ident(const char *name) {
  if (!name || !hcel_ident_char((unsigned char)name[0], 0)) return 0;
  for (unsigned i = 1; i < HCEL_MAX_NAME; ++i) {
    if (!name[i]) return 1;
    if (!hcel_ident_char((unsigned char)name[i], 1)) return 0;
  }
  return 0;
}

/* Integer-only aggregate of at most two SysV eightbytes.  Floating members
 * would need the full SSE/INTEGER classification and are rejected. */
static int hcel_agg_int(const HcCHashClass *c, int depth) {
  if (!c || depth > 8) return 0;
  if (c->ptr_stars_cnt) return 1;
  if (c->raw_type == RT_F32) return 0;
  for (const HcCMemberLst *m = c->member_lst_and_root; m; m = m->next)
    if (!hcel_agg_int(m->member_class, depth + 1)) return 0;
  return 1;
}

static int hcel_word(const HcCHashClass *c, int extended) {
  if (!c) return 0;
  if (!extended) {
    if (c->ptr_stars_cnt || c->size != 8) return 0;
    if ((c->base.base.type & HC_HTT_CLASS) && c->raw_type == RT_PTR) c = c->fwd_class;
    return c && c->size == 8 && !c->ptr_stars_cnt && (c->base.base.type & HC_HTT_INTERNAL_TYPE) &&
           c->raw_type == RT_I64i;
  }
  if (c->size > 32) return 0;
  if ((c->base.base.type & HC_HTT_CLASS) && c->raw_type == RT_PTR && c->fwd_class) {
    const HcCHashClass *fwd = c->fwd_class;
    if (fwd->ptr_stars_cnt == 0 && fwd->size <= 8 &&
        (fwd->base.base.type & HC_HTT_INTERNAL_TYPE)) c = fwd;
  }
  if (!c || c->size > 32) return 0;
  if (c->ptr_stars_cnt) return 1;
  if (!(c->base.base.type & HC_HTT_INTERNAL_TYPE))
    return c->size > 0 && c->size <= 32 && hcel_agg_int(c, 0);
  switch (c->raw_type) {
  case RT_I8i: case RT_U8i: case RT_I16i: case RT_U16i:
  case RT_I32i: case RT_U32i: case RT_I64i: case RT_U64i: case RT_PTR:
  case RT_F64:
    return 1;
  default:
    return 0;
  }
}

static int hcel_ret(const HcCHashClass *c, int extended) {
  if (!extended) return hcel_word(c, 0);
  if (!c || c->raw_type == RT_U0) return 1; /* void */
  return hcel_word(c, 1);
}

static int hcel_signature(const HcCHashFun *f, int extended) {
  /* PrsFun sets HTF_RESOLVE before COCCompile, then clears Cf_EXTERN
   * after the body succeeds. Recheck the cleared bit at module finish. */
  if (!f || (f->base.base.base.type & (HC_HTT_FUN | HC_HTF_RESOLVE | HC_HTF_IMPORT)) !=
                (HC_HTT_FUN | HC_HTF_RESOLVE) || f->base.ptr_stars_cnt ||
      (f->base.flags & (extended ? 0x3f00u : 0x7f00u)) || f->arg_cnt > 6 || !hcel_ret(f->return_class, extended))
    return 0;
  const HcCMemberLst *m = f->base.member_lst_and_root;
  for (unsigned i = 0; i < f->arg_cnt; ++i, m = m->next) {
    if (!m || (!extended && (m->flags & (HC_MLF_FUN | HC_MLF_DOT_DOT_DOT))) ||
        m->dim.next || !hcel_word(m->member_class, extended)) {
      return 0;
    }
  }
  return 1;
}

static int hcel_frame_operand(const AirFunction *f, unsigned id) {
  return id < f->nv && f->v[id].op == AIR_FRAME_ADDR;
}

static const char *hcel_air(const AirLower *al, const X64Layout *layout, int *arity,
                            int extended) {
  const AirFunction *f = &al->f;
  if (f->npins || f->nasms || f->has_setjmp || (!extended && f->is_vararg) ||
      (!extended && f->ret_f64) || (!extended && f->sysv_ret_abi) || (!extended && f->param_stack) ||
      (!extended && f->extra_frame) || f->bc_fail_fn || f->argc > 6 || f->frame_size < 0 ||
      f->frame_size > 4096 || f->neg_span < 0 || f->neg_span > 4096 ||
      al->ndata > HCEL_MAX_REFS) {
    return "non-scalar or runtime-dependent AIR function";
  }
  if (!extended)
    for (unsigned i = 0; i < f->argc; ++i)
      if (f->param_f64[i]) return "non-integer ABI register";
  for (unsigned i = 0; i < f->nb; ++i) {
    const AirBlock *b = &f->block[i];
    if (b->exit != AIR_NEXT && b->exit != AIR_RET && b->exit != AIR_JMP &&
        b->exit != AIR_JNZ &&
        !(extended && (b->exit == AIR_JMPI || b->exit == AIR_TRAP ||
                       b->exit == AIR_SWITCH)))
      return "non-local control flow";
    if (!extended && (b->exit == AIR_RET || b->exit == AIR_JNZ) &&
        hcel_frame_operand(f, b->result))
      return "escaping frame address";
  }
  for (unsigned i = 0; i < f->nv; ++i) {
    const AirValue *v = &f->v[i];
    if (v->op == AIR_NOP || (!al->alloc.last[i] && !air_has_side_effect(v->op))) continue;
    if (v->type != AIR_I64 && v->type != AIR_U64 &&
        !(extended && v->type == AIR_F64)) return "non-word AIR value";
    switch (v->op) {
    case AIR_ARG: case AIR_IMM: case AIR_COPY: case AIR_VGET: case AIR_VSET:
    case AIR_NEG: case AIR_BNOT: case AIR_ZERO: case AIR_SEXT: case AIR_ZEXT:
    case AIR_ADD: case AIR_SUB: case AIR_MUL: case AIR_AND: case AIR_OR: case AIR_XOR:
    case AIR_SHL: case AIR_SHR: case AIR_SAR: case AIR_ICMP: case AIR_SELECT:
      break;
    case AIR_FRAME_ADDR:
      continue; // Only the checked load/store operands below may consume it.
    case AIR_LOAD: case AIR_STORE: {
      unsigned width = v->aux & 0xf;
      int f64 = (v->aux & 0x20) != 0;
      if ((!extended && f64) || (width != 1 && width != 2 && width != 4 && width != 8))
        return "unsupported memory width";
      if (!extended &&
          ((v->aux & 0x2f) != 8 || !hcel_frame_operand(f, v->a) ||
           (v->op == AIR_STORE && hcel_frame_operand(f, v->b))))
        return "non-private memory access";
      if (hcel_frame_operand(f, v->a)) {
        int64_t off = (int64_t)f->v[v->a].imm;
        if (off < -f->frame_size ||
            (extended ? (off > 4096 || (int64_t)layout->frame_base_disp + off > -8)
                      : (off > f->neg_span + 8 ||
                         (int64_t)layout->frame_base_disp + off > -8)))
          return "out-of-frame access";
      }
      continue;
    }
    case AIR_DATA_ADDR: case AIR_SHORT_ADDR:
      if (!extended) return air_opcode_name(v->op);
      continue;
    case AIR_SDIV: case AIR_UDIV: case AIR_SMOD: case AIR_UMOD: case AIR_UMULHI:
    case AIR_FADD: case AIR_FSUB: case AIR_FMUL: case AIR_FDIV: case AIR_FNEG:
    case AIR_FABS: case AIR_FSQRT: case AIR_FCMP: case AIR_I2F: case AIR_U2F:
    case AIR_F2I: case AIR_F2U: case AIR_BITCAST_I2F: case AIR_BITCAST_F2I:
      if (!extended) return air_opcode_name(v->op);
      break;
    case AIR_CALL: {
      const AirCall *c = &f->calls[v->aux];
      int di = c->short_data_idx;
      if (extended && !c->is_short) {
        /* Indirect call through a register: callbacks and function
         * pointers.  The pointer itself is an ordinary word value. */
        if (c->nargs > 6 || c->x64_ms_abi || c->x64_tls_gd || c->is_vararg)
          return "non-SysV indirect call";
        continue;
      }
      if (c->is_short != 1 || di < 0 || di >= al->ndata || c->nargs > 6 ||
          (!extended && c->is_vararg) || (!extended && c->ret_f64) ||
          (!extended && c->sysv_ret_abi) ||
          c->x64_ms_abi || c->x64_tls_gd ||
          al->data[di].kind != DK_SHORT || !al->data[di].misc || CL_MiscLo(al->data[di].misc))
        return "non-local or non-SysV call";
      if (arity[di] >= 0 && (unsigned)arity[di] != c->nargs) return "call arity mismatch";
      arity[di] = (int)c->nargs;
      for (unsigned j = 0; j < c->nargs; ++j) {
        const AirCallArg *a = &f->call_args[c->arg_start + j];
        if ((!extended && a->is_f64) || a->on_stack.size ||
            (!extended && hcel_frame_operand(f, a->val)))
          return "non-scalar call argument";
      }
      continue;
    }
    default: return air_opcode_name(v->op);
    }
    int n = air_arity(v->op);
    if ((n >= 1 && hcel_frame_operand(f, v->a)) || (n >= 2 && hcel_frame_operand(f, v->b)) ||
        (n >= 3 && hcel_frame_operand(f, v->c))) return "escaping frame address";
  }
  return NULL;
}

static int hcel_debug_record(HcElfDwarf *out, const AiwnJitDebug *d,
                             unsigned text, unsigned bytes, int is_public) {
  DwUnit unit = {.relocatable=1,.private_function=!is_public};
  int ok = dw_build(&unit,d,text,bytes);
  uint32_t base[DW_COUNT] = {0};
  if (ok) {
    for (unsigned i = DW_ABBREV; i < DW_COUNT; ++i) {
      if (i == DW_ABBREV && out->sec[i].len) continue; // one shared abbrev table
      base[i] = (uint32_t)out->sec[i].len;
      dw_append(&out->sec[i],unit.sec[i].p,unit.sec[i].len);
      if (out->sec[i].bad) ok = 0;
    }
  }
  if (ok && unit.nrefs <= AIR_ARRAY_COUNT(out->rels)-out->nrels) {
    for (unsigned i = 0; i < unit.nrefs; ++i) {
      DwRef r = unit.refs[i];
      r.offset += base[r.section];
      r.addend += base[r.target];
      out->rels[out->nrels++] = r;
    }
  } else ok = 0;
  for (unsigned i = DW_ABBREV; i < DW_COUNT; ++i) free(unit.sec[i].p);
  return ok;
}

static const HcCHash *hcel_bound(const HcCHashTable *t, const char *name);

static HcElfData *hcel_find_data(HcElfModule *m, DataKind kind, CCodeMisc *misc) {
  for (unsigned i = 0; i < m->ndata; ++i)
    if (m->data[i].misc == misc &&
        ((kind == DK_BYTES) == (m->data[i].section == 0)))
      return &m->data[i];
  return NULL;
}

/* Resolve one AIR data item into relocatable ELF storage. Returns the data
 * slot, or -1. */
static int hcel_add_data(HcElfModule *m, const AirLower *al, unsigned idx) {
  if (idx >= al->ndata || m->ndata == HCEL_MAX_DATA) return -1;
  const DataItem *d = &al->data[idx];
  HcElfData *found = hcel_find_data(m, d->kind, d->misc);
  if (found) return (int)(found - m->data);
  HcElfData *e = &m->data[m->ndata];
  memset(e, 0, sizeof *e);
  e->data_idx = idx;
  e->misc = d->misc;
  if (d->kind == DK_BYTES) {
    e->section = 0;
    e->align = 1;
    e->len = d->len + 1;
    e->bytes = calloc(1, e->len);
    if (!e->bytes) return -1;
    if (d->len && d->bytes) memcpy(e->bytes, d->bytes, d->len);
    snprintf(e->name, sizeof e->name, ".Lstr%u", idx);
  } else if (d->kind == DK_RELOC && d->misc) {
    const char *name = CL_RelocName(d->misc);
    if (!name || !*name || strlen(name) >= sizeof e->target || !hcel_ident(name)) return -1;
    e->section = 1;
    e->align = 8;
    e->len = 8;
    e->bytes = calloc(1, 8);
    if (!e->bytes) return -1;
    snprintf(e->name, sizeof e->name, ".Lslot%u", idx);
    strcpy(e->target, name);
    const HcCHash *h = hcel_bound(m->table, name);
    if (h && (h->type & HC_HTT_GLBL_VAR)) {
      const HcCHashGlblVar *g = (const HcCHashGlblVar *)h;
      if (!(g->flags & (HC_GVF_IMPORT | HC_GVF_EXTERN | HC_GVF_ALIAS)) &&
          g->size > 0 && g->size <= (1 << 20)) {
        e->target_defined = 1;
        e->init_len = (size_t)g->size;
        e->init_align = 8;
        e->init = calloc(1, e->init_len);
        if (!e->init) return -1;
        if (g->data_addr) memcpy(e->init, g->data_addr, e->init_len);
      }
    }
  } else {
    return -1;
  }
  m->ndata++;
  return (int)(m->ndata - 1);
}

/* Optional real WebAssembly emission through AIR's Wasm backend.  This is
 * independent of the native ELF writer: AIWN_HOLYC_WASM_OUTPUT names the file
 * and AIWN_HOLYC_WASM_EXPORT selects one public function (default LT_Invoke). */
static void hcel_emit_wasm(const AirLower *al, const HcCHashFun *decl,
                           const char *name) {
  HcElfModule *m = hcel_module;
  const char *pick = getenv("AIWN_HOLYC_WASM_EXPORT");
  if (!m->wasm_path || !*m->wasm_path || !(decl->base.base.base.type & HCEL_PUBLIC))
    return;
  if (pick && *pick && strcmp(pick, name)) return;
  AirFunction copy = al->f;
  AirValue *wasm_v = NULL;
  /* The standalone Wasm leaf-frame model wants a reserved negative frame
   * and no caller-owned outgoing area.  The x64 AOT layout is rbp-relative
   * with the same negative home slots, so present that view on a private
   * value copy (the original AIR still feeds the legacy .BIN output). */
  if (copy.nv) {
    wasm_v = malloc((size_t)copy.nv * sizeof *wasm_v);
    if (!wasm_v) {
      hcel_reject("cannot allocate the Wasm value view", name);
      return;
    }
    memcpy(wasm_v, copy.v, (size_t)copy.nv * sizeof *wasm_v);
    copy.v = wasm_v;
  }
  /* Re-home caller-owned outgoing slots below the callee-saved area: the
   * Wasm leaf-frame model has no positive frame.  Distinct positive offsets
   * keep distinct slots, and the new region starts below every original
   * negative home. */
  {
    int64_t old_size = copy.frame_size, next = old_size + 16;
    int64_t from[64], to[64];
    unsigned nmap = 0;
    for (unsigned i = 0; i < copy.nv; ++i) {
      if (copy.v[i].op != AIR_FRAME_ADDR) continue;
      int64_t off = (int64_t)copy.v[i].imm;
      if (off <= 0) continue;
      unsigned k = 0;
      while (k < nmap && from[k] != off) ++k;
      if (k == nmap) {
        if (nmap == 64) {
          free(wasm_v);
          hcel_reject("too many caller-owned frame slots", name);
          return;
        }
        from[nmap] = off;
        to[nmap] = -next;
        next += 16;
        ++nmap;
      }
      copy.v[i].imm = (uint64_t)to[k];
    }
    if (nmap && next > 4096) {
      free(wasm_v);
      hcel_reject("Wasm frame exceeds the leaf-frame bound", name);
      return;
    }
    copy.frame_size = (int)next;
  }
  copy.neg_span = 0;
  copy.extra_frame = 0;
  if (copy.frame_size < 16) copy.frame_size = 16;
  AirMachineCode code = {0};
  AirRelocs relocs = {0};
  AirCompileError error = {0};
  int compiled = air_compile_wasm_module(&copy, 1, &code, &relocs, &error, NULL);
  free(wasm_v);
  if (!compiled) {
    hcel_reject(error.message ? error.message : "Wasm backend rejected the function", name);
    return;
  }
  FILE *out = fopen(m->wasm_path, "wbx");
  int bad = !out;
  if (out) {
    if (fwrite(code.bytes, 1, code.size, out) != code.size) bad = 1;
    if (fclose(out) != 0) bad = 1;
  }
  if (bad) {
    remove(m->wasm_path);
    hcel_reject("cannot write the WebAssembly module", name);
  }
  free(code.bytes);
  air_relocs_dispose(&relocs);
}

static void hcel_capture(CCmpCtrl *cc, const AirLower *al, const X64Layout *layout,
                         const AiwnJitDebug *debug) {
  HcElfModule *m = hcel_module;
  if (m->failed) return;
  const HcCHashFun *decl = (const HcCHashFun *)(uintptr_t)cc->backend_user_data4;
  /* AOT also lowers temporary anonymous expressions while parsing headers.
   * They are never ELF functions. The driver checks the legacy patch stream
   * for an IET_MAIN or data record before publishing the parallel output. */
  if (!decl) return;
  const char *name = (const char *)decl->base.base.base.str;
  if ((HcCHashTable *)(uintptr_t)cc->backend_user_data5 != m->table ||
      !hcel_signature(decl, m->extended) || !hcel_ident(name) ||
      (m->extended ? (al->f.argc < decl->arg_cnt || al->f.argc > 6)
                   : decl->arg_cnt != al->f.argc)) {
    hcel_reject("not a named fixed I64 SysV function of this module", name);
    return;
  }
  unsigned start = (m->len + 15u) & ~15u;
  if (m->nf == HCEL_MAX_FUNS || al->off.nblob_refs > HCEL_MAX_REFS - m->nr ||
      !al->code.len || start > HCEL_MAX_TEXT || al->code.len > HCEL_MAX_TEXT - start) {
    hcel_reject("module exceeds pilot bounds", name);
    return;
  }
  int arity[HCEL_MAX_REFS];
  for (unsigned i = 0; i < HCEL_MAX_REFS; ++i) arity[i] = -1;
  const char *why = hcel_air(al, layout, arity, m->extended);
  if (why) { hcel_reject(why, name); return; }
  for (unsigned i = 0; i < m->nf; ++i)
    if (!strcmp(m->funcs[i].name, name)) { hcel_reject("duplicate function", name); return; }
  for (unsigned i = 0; i < al->off.nblob_refs; ++i) {
    const X64BlobRef *r = &al->off.blob_refs[i];
    if (m->extended && r->is_short == 1) {
      if (r->data_idx < 0 || r->data_idx >= (int)al->ndata || !r->site ||
          r->site + 4 > al->code.len || m->naref == HCEL_MAX_DATA ||
          al->data[r->data_idx].kind != DK_SHORT || !al->data[r->data_idx].misc) {
        hcel_reject("unrepresentable function address", name);
        return;
      }
      const char *target = CL_RelocName(al->data[r->data_idx].misc);
      if (!hcel_ident(target)) {
        hcel_reject("unrepresentable function address name", name);
        return;
      }
      HcElfAddrRef *ar = &m->arefs[m->naref++];
      strcpy(ar->name, target);
      ar->site = start + r->site;
      continue;
    }
    if (m->extended && r->is_short == 0) {
      if (r->data_idx < 0 || r->data_idx >= (int)al->ndata || !r->site ||
          r->site + 4 > al->code.len || m->ndref == HCEL_MAX_DATA) {
        hcel_reject("unrepresentable data reference", name);
        return;
      }
      int slot = hcel_add_data(m, al, (unsigned)r->data_idx);
      if (slot < 0) {
        hcel_reject("cannot materialize data reference", name);
        return;
      }
      HcElfDataRef *dr = &m->drefs[m->ndref++];
      dr->data_slot = (unsigned)slot;
      dr->site = start + r->site;
      dr->addend = r->extra;
      dr->func_idx = m->nf;
      continue;
    }
    if (r->is_short != 2 || r->data_idx < 0 || r->data_idx >= (int)al->ndata ||
        arity[r->data_idx] < 0 || r->extra || !r->site || r->site + 4 > al->code.len ||
        (al->code.bytes[r->site - 1] != 0xe8 && al->code.bytes[r->site - 1] != 0xe9)) {
      hcel_reject("not a rel32 local function edge", name);
      return;
    }
    const char *target = CL_RelocName(al->data[r->data_idx].misc);
    if (!hcel_ident(target)) { hcel_reject("unrepresentable local function name", name); return; }
    HcElfRef *ref = &m->refs[m->nr++];
    strcpy(ref->name, target);
    ref->offset = start + r->site;
    ref->arity = (unsigned)arity[r->data_idx];
    ref->func_idx = m->nf;
  }
  int is_public = (decl->base.base.base.type & HCEL_PUBLIC) != 0;
  if (m->debug && !hcel_debug_record(m->debug,debug,start,al->code.len,is_public)) {
    hcel_reject("native -g needs real rows from the selected unoptimized source",name);
    return;
  }
  HcElfFunction *func = &m->funcs[m->nf++];
  strcpy(func->name, name);
  func->decl = decl;
  func->offset = start;
  func->size = (unsigned)al->code.len;
  func->arity = decl->arg_cnt;
  func->public = is_public;
  memset(m->text + m->len, 0x90, start - m->len);
  memcpy(m->text + start, al->code.bytes, al->code.len);
  m->len = start + func->size;
  hcel_emit_wasm(al, decl, name);
  if (m->lto) {
    AirBytecodeBuffer bc = {0};
    AirBytecodeError berr = {0};
    /* The scalar AIRBC profile cannot encode every function shape (calls,
     * data cells).  Retain the owning AIR body regardless and include the
     * portable bytes when the encoder supports them.  A reserved but unused
     * frame is not part of the portable profile, so present a zero-frame view
     * when no value actually consumes a frame address. */
    AirFunction view = al->f;
    if (view.frame_size || view.neg_span || view.extra_frame) {
      int has_frame = 0;
      for (unsigned i = 0; i < view.nv; ++i)
        if (view.v[i].op == AIR_FRAME_ADDR) { has_frame = 1; break; }
      if (!has_frame && view.neg_span == 0 && !view.extra_frame)
        view.frame_size = 0;
    }
    if (air_bytecode_encode(&view, &bc, &berr) != AIR_BYTECODE_OK) {
      air_bytecode_buffer_dispose(&bc);
      bc.bytes = NULL;
      bc.size = 0;
    }
    uint32_t lflags = is_public ? AIR_HCRT_SYM_PUBLIC : AIR_HCRT_SYM_NONE;
    uint32_t retained=air_hcrt_lto_add_func(m->lto, m->lto_unit, name, &al->f, bc.bytes,
                                           bc.size,lflags,start);
    if (retained==AIR_HCRT_LTO_NO_INDEX) {
      hcel_reject("cannot retain function in the LTO module", name);
    } else {
      const char *target_fmt=getenv("AIWN_HCRT_LTO_FORMAT");
      if (target_fmt && !strcmp(target_fmt,"wasm"))
        for (unsigned j=0;j<al->f.ncalls;j++) {
          const AirCall *call=&al->f.calls[j];
          int slot=call->short_data_idx;
          if (!call->is_short) continue;
          if (call->is_short!=1 || slot<0 || (unsigned)slot>=al->ndata ||
              al->data[slot].kind!=DK_SHORT || !al->data[slot].misc ||
              !air_hcrt_lto_bind_short_call(m->lto,retained,slot,
                                            CL_RelocName(al->data[slot].misc))) {
            hcel_reject("cannot bind HCRT Wasm call symbol",name);
            break;
          }
        }
    }
    air_bytecode_buffer_dispose(&bc);
  }
}

static const HcCHash *hcel_bound(const HcCHashTable *t, const char *name) {
  uint64_t slot = (uint64_t)HcHashMix(HcHashStr((const uint8_t *)name)) & (uint64_t)t->mask;
  for (const HcCHash *h = t->body[slot]; h; h = h->next)
    if ((h->type & (HC_HTT_FUN | HC_HTT_GLBL_VAR)) && !strcmp((const char *)h->str, name)) return h;
  return NULL;
}

static unsigned hcel_undef_symbol(struct IasElfSymbol *symbols, unsigned *ny,
                                  const char *name, unsigned type) {
  for (unsigned i = 0; i < *ny; ++i)
    if (symbols[i].section == IAS_ELF_UNDEF && symbols[i].name &&
        !strcmp(symbols[i].name, name)) return i;
  symbols[*ny] = (struct IasElfSymbol){name, IAS_ELF_UNDEF, STB_GLOBAL,
                                      (uint8_t)type, STV_DEFAULT, 0, 0};
  return (*ny)++;
}

static void hcel_write(HcElfModule *m) {
  struct IasElfSymbol symbols[HCEL_MAX_FUNS + HCEL_MAX_DATA + HCEL_MAX_EXTERN + DW_COUNT + 4];
  struct IasElfReloc relocs[HCEL_MAX_REFS + HCEL_MAX_DATA * 3];
  unsigned publics = 0, nr = 0, ny = 0;
  for (unsigned i = 0; i < m->nf; ++i) {
    HcElfFunction *f = &m->funcs[i];
    if (hcel_bound(m->table, f->name) != &f->decl->base.base.base ||
        (f->decl->base.flags & HC_CF_EXTERN) || !hcel_signature(f->decl, m->extended) ||
        f->arity != f->decl->arg_cnt ||
        f->public != !!(f->decl->base.base.base.type & HCEL_PUBLIC)) {
      hcel_reject("function rebound during AOT", f->name);
      return;
    }
    symbols[ny] = (struct IasElfSymbol){f->name, 0, f->public ? STB_GLOBAL : STB_LOCAL,
                                       STT_FUNC, STV_DEFAULT, f->offset, f->size};
    ++ny;
    publics += f->public;
  }
  if (!publics) { hcel_reject("no public functions", NULL); return; }

  /* Calls: private module edges stay PC32, imported ones become PLT32. */
  for (unsigned i = 0; i < m->nr; ++i) {
    const HcElfRef *r = &m->refs[i];
    unsigned j = 0;
    while (j < m->nf && strcmp(m->funcs[j].name, r->name)) ++j;
    if (j < m->nf) {
      int varargs = (m->funcs[j].decl->base.flags & HCEL_VARGS) != 0;
      int arity_ok = varargs ? (r->arity >= m->funcs[j].arity &&
                                r->arity <= m->funcs[j].arity + 2)
                             : r->arity == m->funcs[j].arity;
      if ((!m->extended && m->funcs[j].public) || !arity_ok) {
        hcel_reject("edge is not a matching private module function", r->name);
        return;
      }
      relocs[nr++] = (struct IasElfReloc){0, j, R_X86_64_PC32, r->offset, -4};
      continue;
    }
    if (!m->extended) {
      hcel_reject("edge is not a matching private module function", r->name);
      return;
    }
    const HcCHash *h = hcel_bound(m->table, r->name);
    if (!h || !(h->type & HC_HTT_FUN)) {
      hcel_reject("call target is not a declared function", r->name);
      return;
    }
    const HcCHashFun *fun = (const HcCHashFun *)h;
    if ((fun->base.flags & HCEL_VARGS)
            ? (r->arity < fun->arg_cnt || r->arity > fun->arg_cnt + 2)
            : fun->arg_cnt != r->arity) {
      hcel_reject("external call arity does not match its declaration", r->name);
      return;
    }
    unsigned si = hcel_undef_symbol(symbols, &ny, r->name, STT_FUNC);
    relocs[nr++] = (struct IasElfReloc){0, si, R_X86_64_PLT32, r->offset, -4};
  }

  /* Lay out referenced data items: literals in .rodata, defined globals in
   * .data, imported symbols undefined. */
  size_t ro_len = 0, data_len = 0;
  for (unsigned i = 0; i < m->ndata; ++i) {
    HcElfData *d = &m->data[i];
    if (d->section == 0) {
      ro_len = (ro_len + d->align - 1) & ~(size_t)(d->align - 1);
      d->offset = ro_len;
      ro_len += d->len;
    } else if (d->section == 1) {
      data_len = (data_len + 7) & ~(size_t)7;
      d->offset = data_len;
      data_len += 8;
    }
  }
  for (unsigned i = 0; i < m->ndata; ++i) {
    HcElfData *d = &m->data[i];
    if (d->section != 1 || !d->target_defined) continue;
    d->target_offset = ~(size_t)0;
    for (unsigned j = 0; j < i; ++j)
      if (m->data[j].section == 1 && m->data[j].target_defined &&
          !strcmp(m->data[j].target, d->target)) {
        d->target_offset = m->data[j].target_offset;
        break;
      }
    if (d->target_offset == ~(size_t)0) {
      data_len = (data_len + d->init_align - 1) & ~(size_t)(d->init_align - 1);
      d->target_offset = data_len;
      data_len += d->init_len;
    }
  }
  unsigned char *ro = ro_len ? calloc(1, ro_len) : NULL;
  unsigned char *dat = data_len ? calloc(1, data_len) : NULL;
  if ((ro_len && !ro) || (data_len && !dat)) {
    free(ro);
    free(dat);
    hcel_reject("cannot allocate data sections", NULL);
    return;
  }
  for (unsigned i = 0; i < m->ndata; ++i) {
    HcElfData *d = &m->data[i];
    if (d->section == 0 && d->len) memcpy(ro + d->offset, d->bytes, d->len);
    else if (d->section == 1 && d->target_defined && d->init_len)
      memcpy(dat + d->target_offset, d->init, d->init_len);
  }

  struct IasElfSection sections[DW_COUNT + 4] = {
    {".text", SHT_PROGBITS, SHF_ALLOC | SHF_EXECINSTR, 16, 0, m->text, m->len},
    {".note.GNU-stack", SHT_PROGBITS, 0, 1, 0, NULL, 0},
  };
  unsigned ns = 2;
  int ro_sec = -1, data_sec = -1;
  if (ro_len) {
    ro_sec = (int)ns;
    sections[ns++] = (struct IasElfSection){".rodata", SHT_PROGBITS, SHF_ALLOC, 1, 0, ro, ro_len};
  }
  if (data_len) {
    data_sec = (int)ns;
    sections[ns++] = (struct IasElfSection){".data", SHT_PROGBITS, SHF_ALLOC | SHF_WRITE, 8, 0, dat, data_len};
  }
  unsigned dsym[HCEL_MAX_DATA] = {0}, tsym[HCEL_MAX_DATA] = {0};
  for (unsigned i = 0; i < m->ndata; ++i) {
    HcElfData *d = &m->data[i];
    if (d->section == 0) {
      dsym[i] = ny;
      symbols[ny++] = (struct IasElfSymbol){d->name, (int32_t)ro_sec, STB_LOCAL,
                                           STT_OBJECT, STV_DEFAULT, d->offset, d->len};
      continue;
    }
    if (d->section != 1) continue;
    dsym[i] = ny;
    symbols[ny++] = (struct IasElfSymbol){d->name, (int32_t)data_sec, STB_LOCAL,
                                         STT_OBJECT, STV_DEFAULT, d->offset, 8};
    if (d->target_defined) {
      tsym[i] = 0;
      int reused = 0;
      for (unsigned j = 0; j < i; ++j)
        if (m->data[j].section == 1 && m->data[j].target_defined &&
            !strcmp(m->data[j].target, d->target)) {
          tsym[i] = tsym[j];
          reused = 1;
          break;
        }
      if (!reused) {
        tsym[i] = ny;
        symbols[ny++] = (struct IasElfSymbol){d->target, (int32_t)data_sec, STB_GLOBAL,
                                             STT_OBJECT, STV_DEFAULT, d->target_offset,
                                             d->init_len};
      }
    } else {
      unsigned j = 0;
      while (j < m->nf && strcmp(m->funcs[j].name, d->target)) ++j;
      tsym[i] = j < m->nf ? j : hcel_undef_symbol(symbols, &ny, d->target, STT_NOTYPE);
    }
  }
  for (unsigned i = 0; i < m->ndref; ++i) {
    const HcElfDataRef *r = &m->drefs[i];
    if (r->data_slot >= m->ndata) { free(ro); free(dat); hcel_reject("lost data reference", NULL); return; }
    relocs[nr++] = (struct IasElfReloc){0, dsym[r->data_slot], R_X86_64_PC32, r->site, r->addend - 4};
  }
  for (unsigned i = 0; i < m->ndata; ++i)
    if (m->data[i].section == 1)
      relocs[nr++] = (struct IasElfReloc){(uint32_t)data_sec, tsym[i], R_X86_64_64,
                                        m->data[i].offset, 0};
  for (unsigned i = 0; i < m->naref; ++i) {
    const HcElfAddrRef *r = &m->arefs[i];
    unsigned j = 0;
    while (j < m->nf && strcmp(m->funcs[j].name, r->name)) ++j;
    int external = j == m->nf;
    unsigned si = external ? hcel_undef_symbol(symbols, &ny, r->name, STT_FUNC) : j;
    /* A LEA of an undefined function must name its PLT entry in PIE/DSO;
     * a defined local function keeps a plain PC32 address. */
    relocs[nr++] = (struct IasElfReloc){0, si,
        external ? R_X86_64_PLT32 : R_X86_64_PC32, r->site, -4};
  }

  struct IasElfReloc *native_relocs = relocs;
  if (m->debug) {
    static const char *const names[DW_COUNT] = {
      NULL, ".debug_abbrev", ".debug_info", ".debug_line", ".debug_loc", ".debug_frame"
    };
    unsigned index[DW_COUNT] = {0}; // DW_TEXT is the existing .text
    for (unsigned i = DW_ABBREV; i < DW_COUNT; ++i) {
      const DwBytes *b = &m->debug->sec[i];
      index[i] = ns;
      sections[ns++] = (struct IasElfSection){names[i],SHT_PROGBITS,0,i==DW_FRAME ? 8u : 1u,0,b->p,b->len};
    }
    unsigned dbg_base = ny;
    for (unsigned i = 0; i < DW_COUNT; ++i)
      symbols[ny++] = (struct IasElfSymbol){NULL,(int32_t)index[i],STB_LOCAL,STT_SECTION,STV_DEFAULT,0,0};
    native_relocs = malloc((nr + m->debug->nrels)*sizeof *native_relocs);
    if (!native_relocs) { free(ro); free(dat); hcel_reject("cannot allocate DWARF relocations", NULL); return; }
    memcpy(native_relocs,relocs,nr*sizeof *native_relocs);
    for (unsigned i = 0; i < m->debug->nrels; ++i) {
      const DwRef *r = &m->debug->rels[i];
      native_relocs[nr++] = (struct IasElfReloc){index[r->section],dbg_base+r->target,
        r->width==8 ? R_X86_64_64 : R_X86_64_32,r->offset,r->addend};
    }
  }
#if defined(AIWN_EXPERIMENTAL_HOLYC_ELF_LOAD)
  AiwnHcElfI64 metadata = {.magic=AIWN_HC_ELF_I64_MAGIC};
  AiwnHcElfI64V2 metadata_v2 = {0};
  if (m->late_export) {
    const HcElfFunction *selected = NULL;
    for (unsigned i = 0; i < m->nf; ++i)
      if (!strcmp(m->funcs[i].name, m->late_export)) selected = &m->funcs[i];
    if (publics != 1 || !selected || !selected->public || selected->arity != 1) {
      free(ro); free(dat);
      if (native_relocs != relocs) free(native_relocs);
      hcel_reject("late load needs exactly one public I64 (I64) function", m->late_export);
      return;
    }
    strcpy(metadata.name, selected->name); // already bounded by hcel_ident
    symbols[ny++] = (struct IasElfSymbol){AIWN_HC_ELF_I64_SYMBOL, (int32_t)ns,
        STB_GLOBAL, STT_OBJECT, STV_DEFAULT, 0, sizeof metadata};
    sections[ns++] = (struct IasElfSection){".rodata.aiwn_holyc_i64", SHT_PROGBITS,
        SHF_ALLOC, 1, 0, (const unsigned char *)&metadata, sizeof metadata};
  } else if (m->late_exports_v2[0]) {
    memcpy(metadata_v2.magic, AIWN_HC_ELF_I64_V2_MAGIC, sizeof metadata_v2.magic);
    const HcElfFunction *selected[AIWN_HC_ELF_I64_ROWS] = {0};
    for (unsigned i = 0; i < m->nf; ++i) {
      const HcElfFunction *f = &m->funcs[i];
      if (!strcmp(f->name, AIWN_HC_ELF_I64_SYMBOL) || !strcmp(f->name, AIWN_HC_ELF_I64_V2_SYMBOL)) {
        free(ro); free(dat);
        if (native_relocs != relocs) free(native_relocs);
        hcel_reject("native late-load metadata name collision", f->name);
        return;
      }
      for (unsigned j = 0; j < AIWN_HC_ELF_I64_ROWS; ++j)
        if (!strcmp(f->name, m->late_exports_v2[j])) selected[j] = f;
    }
    for (unsigned i = 0; i < AIWN_HC_ELF_I64_ROWS; ++i) {
      const HcElfFunction *f = selected[i];
      if (publics != AIWN_HC_ELF_I64_ROWS || !f || !f->public || f->arity != i + 1) {
        free(ro); free(dat);
        if (native_relocs != relocs) free(native_relocs);
        hcel_reject("late load v2 needs exactly the selected public I64 (I64) and I64 (I64,I64) functions",
                    m->late_exports_v2[i]);
        return;
      }
      metadata_v2.rows[i].abi = (uint8_t)(i + 1);
      strcpy(metadata_v2.rows[i].name, f->name); // already bounded by hcel_ident
    }
    symbols[ny++] = (struct IasElfSymbol){AIWN_HC_ELF_I64_V2_SYMBOL, (int32_t)ns,
        STB_GLOBAL, STT_OBJECT, STV_DEFAULT, 0, sizeof metadata_v2};
    sections[ns++] = (struct IasElfSection){".rodata.aiwn_holyc_i64_v2", SHT_PROGBITS,
        SHF_ALLOC, 1, 0, (const unsigned char *)&metadata_v2, sizeof metadata_v2};
  }
#endif
  char error[128] = {0};
  FILE *out = fopen(m->path, "wbx");
  if (!out) {
    free(ro); free(dat);
    if (native_relocs != relocs) free(native_relocs);
    hcel_reject("cannot create a new ELF output", NULL);
    return;
  }
  int rc = ias_elf_write(out, sections, ns, symbols, ny, native_relocs, nr, error, sizeof error);
  if (native_relocs != relocs) free(native_relocs);
  free(ro); free(dat);
  int close_rc = fclose(out);
  if (rc || close_rc) {
    remove(m->path);
    hcel_reject(error[0] ? error : "could not complete ELF output", NULL);
  }
}

/* Contribute captured data/calls to the retained LTO module, link it and
 * honour the ordinary AIWN_HCRT_LTO_OUT / AIWN_HCRT_LTO_FORMAT contract. */
static void hcel_lto_finish(HcElfModule *m) {
  if (!m->lto) return;
  for (unsigned i = 0; i < m->ndata; ++i) {
    HcElfData *d = &m->data[i];
    if (d->section == 0)
      air_hcrt_lto_add_blob(m->lto, m->lto_unit, d->name, d->bytes, d->len, d->align);
    else if (d->section == 1 && d->target_defined) {
      int seen = 0;
      for (unsigned j = 0; j < i; ++j)
        if (m->data[j].section == 1 && m->data[j].target_defined &&
            !strcmp(m->data[j].target, d->target)) { seen = 1; break; }
      if (!seen)
        air_hcrt_lto_add_global(m->lto, m->lto_unit, d->target, d->init_len, d->init_align,
                                d->init, d->init_len, AIR_HCRT_SYM_PUBLIC);
    }
  }
  for (unsigned i = 0; i < m->nr; ++i) {
    const HcElfRef *r = &m->refs[i];
    if (r->func_idx >= m->nf) continue;
    air_hcrt_lto_add_reloc(m->lto, m->lto_unit, m->funcs[r->func_idx].name, r->name,
                           AIR_HCRT_RELOC_CALL32, r->offset, 0);
  }
  for (unsigned i = 0; i < m->ndref; ++i) {
    const HcElfDataRef *r = &m->drefs[i];
    if (r->func_idx >= m->nf || r->data_slot >= m->ndata) continue;
    air_hcrt_lto_add_reloc(m->lto, m->lto_unit, m->funcs[r->func_idx].name,
                           m->data[r->data_slot].name, AIR_HCRT_RELOC_ADDR32,
                           r->site, r->addend);
  }
  air_hcrt_lto_link(m->lto);
  const char *out = getenv("AIWN_HCRT_LTO_OUT");
  if (out && *out) {
    AirHcrtFormat fmt = AIR_HCRT_FMT_AIRBC;
    const char *name = getenv("AIWN_HCRT_LTO_FORMAT");
    if ((name && !air_hcrt_format_parse(name,&fmt)) ||
        !air_hcrt_lto_emit_file(m->lto,fmt,out))
      hcel_reject("cannot emit the requested HCRT LTO artifact",name);
  }
  air_hcrt_lto_free(m->lto);
  m->lto = NULL;
}

void AiwnHcElfScope(HcCHashTable *table, int64_t op) {
  if (!table) return;
  if (op == 0) {
    const char *path = getenv("AIWN_HOLYC_ELF_OUTPUT");
    const char *wasm_path = getenv("AIWN_HOLYC_WASM_OUTPUT");
    const char *lto_path = getenv("AIWN_HCRT_LTO_OUT");
    if ((!path || !*path) && (!wasm_path || !*wasm_path) &&
        (!lto_path || !*lto_path)) return;
    if (hcel_module) { hcel_reject("nested ELF module", NULL); return; }
    hcel_module = (HcElfModule *)calloc(1, sizeof *hcel_module);
    if (!hcel_module) { fputs("HolyC ELF: out of memory\n", stderr); return; }
    hcel_module->table = table;
    hcel_module->path = path && *path ? path : NULL;
    hcel_module->wasm_path = wasm_path && *wasm_path ? wasm_path : NULL;
    if (lto_path && *lto_path) {
      const char *stock = getenv("AIWN_HCRT_STOCK_LINK");
      AirHcrtLtoOptions lopts = {0};
      lopts.mode = (stock && !strcmp(stock, "merged")) ? AIR_HCRT_LTO_FULL
                 : (stock && !strcmp(stock, "indexed")) ? AIR_HCRT_LTO_THIN
                 : AIR_HCRT_LTO_OFF;
      lopts.target_format = AIR_HCRT_FMT_AIRBC;
      const char *format = getenv("AIWN_HCRT_LTO_FORMAT");
      if (format) air_hcrt_format_parse(format,&lopts.target_format);
      lopts.enable_const_fold = 1;
      lopts.enable_dce = 1;
      lopts.enable_pgo_order = 1;
      lopts.pgo_profile_path = getenv("AIWN_HCRT_PGO_PROFILE");
      lopts.allow_legacy_import_syms = 0;
      hcel_module->lto = air_hcrt_lto_new(&lopts);
      if (hcel_module->lto)
        hcel_module->lto_unit = air_hcrt_lto_add_unit(hcel_module->lto, "libtempleos");
    }
    hcel_module->extended = getenv("AIWN_HOLYC_ELF_EXTENDED") != NULL;
    const char *late_export = getenv("AIWN_HOLYC_ELF_I64_EXPORT");
    if (late_export) {
#if defined(AIWN_EXPERIMENTAL_HOLYC_ELF_LOAD)
      if (!hcel_ident(late_export) || !strcmp(late_export, AIWN_HC_ELF_I64_SYMBOL)) {
        hcel_reject("invalid late-load export name", NULL);
        return;
      }
      hcel_module->late_export = late_export;
#else
      hcel_reject("late load needs AIWN_EXPERIMENTAL_HOLYC_ELF_LOAD", NULL);
      return;
#endif
    }
    const char *unary = getenv("AIWN_HOLYC_ELF_I64_V2_UNARY");
    const char *binary = getenv("AIWN_HOLYC_ELF_I64_V2_BINARY");
    if (unary || binary) {
#if defined(AIWN_EXPERIMENTAL_HOLYC_ELF_LOAD)
      if (late_export || !hcel_ident(unary) || !hcel_ident(binary) || !strcmp(unary, binary) ||
          !strcmp(unary, AIWN_HC_ELF_I64_SYMBOL) || !strcmp(binary, AIWN_HC_ELF_I64_SYMBOL) ||
          !strcmp(unary, AIWN_HC_ELF_I64_V2_SYMBOL) || !strcmp(binary, AIWN_HC_ELF_I64_V2_SYMBOL)) {
        hcel_reject("invalid typed late-load export names", NULL);
        return;
      }
      hcel_module->late_exports_v2[0] = unary;
      hcel_module->late_exports_v2[1] = binary;
#else
      hcel_reject("late load needs AIWN_EXPERIMENTAL_HOLYC_ELF_LOAD", NULL);
      return;
#endif
    }
    const char *source = getenv("AIWN_HOLYC_ELF_DEBUG_SOURCE");
    if (source) {
      const char *staged = getenv("AIWN_HOLYC_ELF_DEBUG_INPUT");
      if (!staged || !*source || !*staged) hcel_reject("missing native -g source mapping", NULL);
      else {
        HcElfDwarf *debug = calloc(1,sizeof *debug);
        if (!debug) hcel_reject("cannot allocate DWARF capture", NULL);
        else {
          debug->source = source;
          debug->staged = staged;
          hcel_module->debug = debug;
        }
      }
    }
  } else if (hcel_module && hcel_module->table == table) {
    if (op == 1 && !hcel_module->failed) {
      if (hcel_module->path) hcel_write(hcel_module);
      if (!hcel_module->failed) hcel_lto_finish(hcel_module);
    }
    if (hcel_module->lto) air_hcrt_lto_free(hcel_module->lto);
    for (unsigned i = 0; i < hcel_module->ndata; ++i) {
      free(hcel_module->data[i].bytes);
      free(hcel_module->data[i].init);
    }
    if (hcel_module->debug) {
      for (unsigned i = DW_ABBREV; i < DW_COUNT; ++i) free(hcel_module->debug->sec[i].p);
      free(hcel_module->debug);
    }
    free(hcel_module);
    hcel_module = NULL;
  }
}
