/* HolyC frontend and final AIR locations, separate from the legacy map.
 * Included on native x86-64 only, after the x64 layout definitions. */
#include "runtime/debugger/jit_debug.h"
#include "hc_ir_mirror.h"

static void aiwn_jit_debug_line(void *ctx, size_t pc, unsigned line) {
  AiwnJitDebug *d = ctx;
  if (pc == SIZE_MAX) { d->nlines = 0; return; }
  if (!line || line < d->decl_line) return;
  if (d->nlines && d->lines[d->nlines-1].line == line) return;
  if (d->nlines == JIT_DEBUG_MAX_ROWS) { d->overflow = 1; return; }
  d->lines[d->nlines++] = (AiwnJitLine){pc,line};
}
static void aiwn_jit_debug_cfi(void *ctx, size_t pc, int reg, int off) {
  AiwnJitDebug *d = ctx;
  if (pc == SIZE_MAX) { d->ncfi = 0; d->overflow = 0; return; }
  if (d->ncfi == JIT_DEBUG_MAX_ROWS) { d->overflow = 1; return; }
  d->cfi[d->ncfi++] = (AiwnJitCfi){pc,reg,off};
}
static void aiwn_jit_debug_delete(AiwnJitDebug **d) {
  if (!*d) return;
  free((void *)(*d)->source);
#if defined(AIWN_AIRDB_HOLYC_RECORDS)
  free((*d)->record);
#endif
  free(*d);
  *d = NULL;
}
/* CIR carries line numbers but not per-instruction file identities. JIT
 * admits plain sources; native ELF additionally permits the pilot's exact
 * leading KernelA declaration include. Never attribute in-body macro or
 * included instructions to the outer file. Check staged/original bytes before
 * mapping the compiler's VFS filename back to the original source. */
static int aiwn_holy_debug_source(const char *staged, const char *original) {
  static const char kernel[] = "#include \"Src/KernelA.HH\"\n";
  FILE *fp = fopen(staged,"rb"), *src = original ? fopen(original,"rb") : NULL;
  if (!fp || (original && !src)) {
    if (fp) fclose(fp);
    if (src) fclose(src);
    return 0;
  }
  size_t total = 0;
  unsigned char buf[4096], reference[4096];
  int valid = 1;
  while (valid) {
    size_t n = fread(buf,1,sizeof buf,fp), skip = 0;
    if (src && (fread(reference,1,n,src) != n || memcmp(buf,reference,n))) valid = 0;
    if (src && !total && n >= sizeof kernel-1 && !memcmp(buf,kernel,sizeof kernel-1))
      skip = sizeof kernel-1;
    total += n;
    if (total > 256u*1024u || memchr(buf+skip,'#',n-skip) || memchr(buf,0,n)) valid = 0;
    if (n != sizeof buf) break;
  }
  valid = valid && total && !ferror(fp) && (!src || (fgetc(src) == EOF && !ferror(src)));
  fclose(fp);
  if (src) fclose(src);
  return valid;
}
static AiwnJitDebug *aiwn_holy_debug_begin(const CCmpCtrl *cc, AirFunction *f,
                                          const char *selected, const char *original) {
  const HcCHashFun *fun = (const HcCHashFun *)(uintptr_t)cc->backend_user_data4;
  if (!selected || selected[0] != '/' || !fun) return NULL;
  const char *name = (const char *)fun->base.base.base.str;
  const char *link = (const char *)fun->base.base.src_link;
  if (!name || !*name || !link || strncmp(link, "FL:", 3)) return NULL;
  const char *end = strrchr(link + 3, ',');
  if (!end || end == link + 3 || end - (link + 3) >= 4096) return NULL;
  char *tail;
  unsigned long decl_line = strtoul(end + 1, &tail, 10);
  if (*tail || !decl_line || decl_line > INT32_MAX) return NULL;
  char vfs[4096];
  memcpy(vfs, link + 3, end - (link + 3));
  vfs[end - (link + 3)] = 0;
  char *host = AiwnJitDebugHostPath(vfs);
  if (!host) return NULL;
  char *wanted = realpath(selected,NULL), *remap = original ? realpath(original,NULL) : NULL;
  const int match = wanted && !strcmp(host,wanted) && (!original || remap);
  AiwnJitDebug *d = match && aiwn_holy_debug_source(host,remap) ? calloc(1,sizeof *d) : NULL;
  free(wanted);
  if (!d) { free(host); free(remap); return NULL; }
  if (remap) { free(host); host = remap; }
  d->name = name;
  d->source = host;
  d->decl_line = (unsigned)decl_line;
  f->x64_cfi = aiwn_jit_debug_cfi;
  f->x64_cfi_context = d;
  f->x64_debug = aiwn_jit_debug_line;
  f->x64_debug_context = d;
  for (unsigned i = 0; i < f->nv; ++i)
    if (f->v[i].line > 0) f->v[i].debug_location = (unsigned)f->v[i].line;
  return d;
}

/* Mirrors OptClassFwd for the scalar view of HolyC's standard word unions
 * (I64 is declared as `I64i union I64`). No aggregate member reflection. */
static unsigned aiwn_jit_debug_raw(const HcCHashClass *type) {
  const HcCHashClass *leaf = type;
  for (unsigned i = 0; leaf && leaf->fwd_class && i < 8; ++i)
    leaf = leaf->fwd_class;
  if (!leaf || leaf->fwd_class || leaf->ptr_stars_cnt ||
      leaf->raw_type < 1 || leaf->raw_type > 8 || leaf->size != type->size) return 0;
  return (unsigned)leaf->raw_type;
}

#if defined(AIWN_AIRDB_HOLYC_RECORDS)
static int aiwn_jit_copy_name(char out[AIRDB_JIT_IDENT_CAP], const uint8_t *s) {
  if (!s || !*s || strlen((const char *)s) >= AIRDB_JIT_IDENT_CAP) return 0;
  strcpy(out,(const char *)s);
  return 1;
}

/* This graph is the live parser's exact record, independently obtained from
 * the pointer declaration. Never guess a type by size or inspect a hash table.
 * HolyC class pointer levels are contiguous HcCHashClass slots. */
static int aiwn_jit_record_shape(const HcCHashClass *ptr, const HcCMemberLst *var,
                                 AirdbJitLocalMap *out) {
  if (!ptr || ptr->ptr_stars_cnt != 1 || ptr->size != 8 ||
      (ptr->base.base.type & HC_HTT_FUN)) return 0;
  const HcCHashClass *c = ptr - 1;
  if (c->ptr_stars_cnt || !(c->base.base.type & HC_HTT_CLASS) ||
      (c->base.base.type & HC_HTT_INTERNAL_TYPE) || (c->flags & HC_CF_EXTERN) ||
      c->base_class || c->fwd_class || !c->member_cnt || c->member_cnt > AIRDB_JIT_FIELD_CAP ||
      c->size <= 0 || c->size > AIRDB_JIT_RECORD_CAP ||
      !aiwn_jit_copy_name(out->name,var->str) ||
      !aiwn_jit_copy_name(out->record,c->base.base.str)) return 0;
  out->magic = AIRDB_JIT_LOCAL_MAGIC;
  out->bytes = (uint32_t)c->size;
  for (const HcCMemberLst *m = c->member_lst_and_root; m; m = m->next) {
    if (out->count >= c->member_cnt || (m->flags & (64u|256u)) || m->dim.next ||
        m->fun_ptr || !m->member_class || m->member_class->ptr_stars_cnt ||
        m->offset < 0 || m->offset >= c->size) return 0;
    AirdbJitField *f = &out->fields[out->count++];
    f->raw = aiwn_jit_debug_raw(m->member_class);
    if (!f->raw || m->size != (1u<<((f->raw-1)/2)) ||
        m->size > c->size - m->offset || !aiwn_jit_copy_name(f->name,m->str)) return 0;
    f->offset = (uint32_t)m->offset;
  }
  return out->count == c->member_cnt;
}
#endif

static void aiwn_jit_debug_locals(AiwnJitDebug *d, const CCmpCtrl *cc, const AirFunction *f,
                                   const X64Layout *layout, const AirAllocation *a,
                                   const AirOffsets *off) {
  /* No lexical lifetime ranges in today's HolyC frontend. Publish only
   * scalar noreg declarations with an unambiguous directly initialized
   * frame slot or its final AIR callee-saved-register promotion in a
   * straight-line function. Skip argument/aggregate/ambiguous bindings. */
  if (!f->nb || f->block[0].exit != AIR_RET || layout->leaf_noframe ||
      f->is_vararg || f->npins || f->nswitches) return;
  // Frontend cleanup can append disconnected return blocks. Entry RET
  // leaves no CFG edge to them; the first epilogue bounds live locations.
  size_t end = 0;
  for (unsigned i = 0; i < d->ncfi; ++i)
    if (d->cfi[i].reg == -1) { end = d->cfi[i].pc; break; }
  if (!end) return;
  const HcCHashFun *fun = (const HcCHashFun *)(uintptr_t)cc->backend_user_data4;
  if (fun->base.member_cnt > 256) return;
  const AirBlock *b = &f->block[0];
#if defined(AIWN_AIRDB_HOLYC_RECORDS)
  const char *reflect = getenv("AIRDB_HOLYC_REFLECTION");
  const int want_record = reflect && reflect[0] == '/' && getenv("AIWN_AIRDB_JIT_FD");
#endif
  unsigned nth = 0;
  for (const HcCMemberLst *m = fun->base.member_lst_and_root; m && nth < fun->base.member_cnt;
       m = m->next, ++nth) {
    const char *name = (const char *)m->str;
    const HcCHashClass *type = m->member_class;
    if (nth < fun->arg_cnt || m->reg != 32 /* HolyC REG_NONE */ ||
        (m->flags & (64u /* MLF_STATIC */ | 256u /* MLF_BITFIELD */)) || m->dim.next ||
        !name || !*name || strchr(name,'.') || !type ||
        m->fun_ptr || m->offset <= 0 || m->offset > f->frame_size)
      continue;
    const unsigned raw = type->ptr_stars_cnt ? 0 : aiwn_jit_debug_raw(type);
    unsigned width;
    if (raw) width = 1u << ((raw - 1) / 2);
    else {
#if defined(AIWN_AIRDB_HOLYC_RECORDS)
      if (!want_record || type->ptr_stars_cnt != 1) continue;
      width = 8;
#else
      continue;
#endif
    }
    if (type->size != width || m->offset < width) continue;
    const int64_t frame = -m->offset;
    int ambiguous = 0;
    for (const HcCMemberLst *j = fun->base.member_lst_and_root; j; j = j->next) {
      if (j == m) continue;
      if ((j->offset == m->offset && j->reg == m->reg && !(j->flags & 64u)) ||
          (j->str && !strcmp((const char *)j->str, name))) { ambiguous = 1; break; }
    }
    if (ambiguous) continue;
    size_t first = 0;
    int home = -1;
    for (unsigned i = b->start; i < b->end; ++i) {
      const AirValue *v = &f->v[i];
      if (!a->last[i] || v->op != AIR_STORE || (unsigned)(v->aux & 15) != width ||
          f->v[v->a].op != AIR_FRAME_ADDR || f->v[v->a].imm != (uint64_t)frame) continue;
      /* AIR's offset array includes discarded and folded nodes as well as
       * emitted ones. The next offset is the byte *after* this real store. */
      const size_t after = i+1 < b->end ? off->value[i+1] : off->end[0];
      if (after > off->value[i]) {
        first = after;
        home = x64_promoted_frame_reg(f, layout, v->a);
        break;
      }
    }
    const int64_t disp = (int64_t)layout->frame_base_disp + frame;
    size_t limit = end;
    if (home >= 0) {
      // A promoted local dies when its previous callee-saved value is
      // restored, which precedes the final RBP pop.
      for (unsigned i = 0; i < d->ncfi; ++i)
        if (d->cfi[i].reg == home && !d->cfi[i].offset && d->cfi[i].pc < limit) {
          limit = d->cfi[i].pc;
          break;
        }
      if (limit == end) continue;
    }
    if (!first || first >= limit || disp < INT32_MIN || disp > INT32_MAX) continue;
#if defined(AIWN_AIRDB_HOLYC_RECORDS)
    if (!raw) {
      AirdbJitLocalMap shape = {0};
      if (limit > UINT32_MAX || d->nrecord >= AIRDB_JIT_LOCAL_CAP ||
          !aiwn_jit_record_shape(type,m,&shape)) continue;
      if (!d->record) d->record = calloc(AIRDB_JIT_LOCAL_CAP,sizeof *d->record);
      if (!d->record) continue;
      shape.rbp_disp = (int32_t)disp;
      shape.x64_reg = home;
      shape.lo = (uint32_t)first;
      shape.hi = (uint32_t)limit;
      d->record[d->nrecord++] = shape;
      continue;
    }
#endif
    if (d->nlocals == JIT_DEBUG_MAX_LOCALS) { d->overflow = 1; return; }
    d->locals[d->nlocals++] = (AiwnJitLocal){name,raw,(int32_t)disp,home,first,limit};
  }
}
