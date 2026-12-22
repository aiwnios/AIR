// Stage 3 direct IR handoff.  No conversion, no builder calls: HolyC's
// CIRArray and CCodeMisc graph already use the C contract (Stage 1+2+3).
#include "hc_ir_mirror.h"
#include "cir.h"
#include "aiwn_lexparser.h"
#include "aiwn_arch.h"
#include "aiwn_sort.h"
#include "runtime/core/aiwn_pgo.h"
#include "compiler/holyc/backend/aot_inline_bridge.h"
#include "compiler/holyc/backend/jvm_bridge.h"
#include "air/block_inline.h"
#include "compiler/holyc/backend/hcrt_native_reloc.h"
#include <stdio.h>
#include <stdatomic.h>

static _Thread_local AiwnJvmScopeFn jvm_scope;
static _Thread_local AiwnJvmGlobalFn jvm_global;
void AiwnJvmRegisterBridge(AiwnJvmScopeFn scope, AiwnJvmGlobalFn global) {
  jvm_scope = scope;
  jvm_global = global;
}

int64_t AiwnJvmModuleScope(int64_t *args) {
  return jvm_scope ? jvm_scope((void *)(uintptr_t)args[0], args[1]) : 0;
}

int64_t AiwnJvmModuleGlobal(int64_t *args) {
  if (jvm_global)
    jvm_global((void *)(uintptr_t)args[0], (void *)(uintptr_t)args[1],
               args[2], (uint64_t)args[3]);
  return 0;
}

/* The initial -b compile and its AOT pass run on this thread. Normal
 * startup and later compilations do not install this callback. */
static _Thread_local int (*bootstrap_import)(const char *);
void AiwnSetBootstrapCompiler(int (*read_only_import)(const char *)) {
  bootstrap_import = read_only_import;
}

int AiwnIsBootstrapBuild(void) {
  return bootstrap_import != NULL;
}

int AiwnBootstrapReadOnlyImport(const char *name) {
  return bootstrap_import && bootstrap_import(name);
}

/* Each root AOT hash table owns one bounded leaf registry. Nothing is
 * keyed by a native code address, and nothing survives module teardown. */
#if defined(AIR_HAVE_INLINE_CALL_FREE) && defined(__linux__) && AIWN_ARCH_X86_64 && !AIWN_WIN64
#define AIWN_AOT_COMPOSED 1
#else
#define AIWN_AOT_COMPOSED 0
#endif
#if AIWN_AOT_COMPOSED && defined(AIWN_HAVE_HCRT_IR_VM) && !defined(AIWN_JVM_EMBED) && !defined(__EMSCRIPTEN__)
#define HCRT_IR_VM 1
#include "air/bytecode.h"
#include "air/air.h"
typedef struct HcrtIrSet HcrtIrSet;
typedef struct HcrtStockSet HcrtStockSet;
#else
#define HCRT_IR_VM 0
#endif
enum { AIR_AOT_LEAVES = 256, AIR_AOT_COMPOSED = 32 * AIWN_AOT_COMPOSED,
       AIR_AOT_NAME = 96, AIR_AOT_DEPTH = 4 };
typedef struct {
  HcCHashFun *symbol;
  uintptr_t rip;
  AirInlineLeaf leaf;
  char name[AIR_AOT_NAME];
  unsigned used, code_size, composed, stock_unit;
  uint64_t code_fingerprint;
} AirAotLeaf;
typedef struct AirAotModule {
  struct AirAotModule *next;
  HcCHashTable *table;
  unsigned count, nplain, ncomposed, composed_limit;
#if HCRT_IR_VM
  HcrtIrSet *ir;
  HcrtStockSet *stock;
#endif
  AirAotLeaf leaves[];
} AirAotModule;
static _Thread_local AirAotModule *air_aot_modules;

/* Optional HCRT trailer, outside the existing loader's terminated patch
 * table. Only bootstrap code records templates, and only the boot HCRT
 * loader binds them. Never use a symbol name as the JIT lookup key.
 * In this opt-in mode loaded HCRT functions must not be hot-patched. */
typedef struct {
  uint64_t rip, fingerprint;
  unsigned code_size;
  AirInlineLeaf leaf;
} AirJitLeaf;
typedef struct {
  uint64_t magic, count, record_size;
} AirJitFooter;
#define AIR_JIT_FOOTER UINT64_C(0x31464c544a524941) /* AIRJTLF1 */
static _Thread_local AirJitLeaf jit_save[AIR_AOT_LEAVES];
static _Thread_local unsigned jit_save_n;
static AirJitLeaf jit_load[AIR_AOT_LEAVES];
static uintptr_t jit_base;
static size_t jit_size;
static atomic_uint jit_load_n;

#ifdef __e2k__
#include "runtime/platform/e2k/e2kconfig.h"
#endif

int AiwnJitInlineEnabled(void) {
#if defined(__EMSCRIPTEN__) || (defined(AIWN_WASM_HCRT) && AIWN_WASM_HCRT)
  return 0;
#else
  /* Boot and CLI may toggle this without changing an old HCRT image. */
  const char *opt = getenv("AIWN_BLOCK_JIT_INLINE");
#if defined(__e2k__) && AIWN_E2K_DEFAULT_JIT_INLINE
  if (!opt || !*opt) return 1;
#endif
  return opt && !strcmp(opt, "1");
#endif
}

void AiwnJitInlineSaveHcrt(const char *drive) {
  if (!jit_save_n || !drive) return;
  char *path = malloc(strlen(drive) + sizeof "/HCRT2.BIN");
  if (!path) return;
  sprintf(path, "%s/HCRT2.BIN", drive);
  FILE *fp = fopen(path, "ab");
  free(path);
  if (!fp) return;
  const AirJitFooter footer = { AIR_JIT_FOOTER, jit_save_n, sizeof *jit_save };
  if (fwrite(jit_save, sizeof *jit_save, jit_save_n, fp) == jit_save_n)
    (void)fwrite(&footer, sizeof footer, 1, fp);
  fclose(fp);
}

static uint64_t air_jit_fingerprint(const void *code, unsigned n) {
  const unsigned char *p = code;
  uint64_t h = UINT64_C(14695981039346656037);
  for (unsigned i = 0; i < n; i++) h = (h ^ p[i]) * UINT64_C(1099511628211);
  return h;
}

#define AIR_JIT_LEAF_LESS(a, b) ((a).rip < (b).rip)
AIWN_DEFINE_SORT(air_jit_leaf_sort, AirJitLeaf, AIR_JIT_LEAF_LESS)

static int air_jit_leaf_cmp(const void *a, const void *b) {
  const AirJitLeaf *x = a, *y = b;
  return (x->rip > y->rip) - (x->rip < y->rip);
}

void AiwnJitInlineBindHcrt(const void *image, size_t size, const void *base,
                          size_t code_size) {
  if (!AiwnJitInlineEnabled() || size < sizeof(AirJitFooter)) return;
  const unsigned char *end = (const unsigned char *)image + size;
  AirJitFooter footer;
  memcpy(&footer, end - sizeof footer, sizeof footer);
  if (footer.magic != AIR_JIT_FOOTER || !footer.count || footer.count > AIR_AOT_LEAVES ||
      footer.record_size != sizeof *jit_load) return;
  size_t records = (size_t)footer.count * sizeof *jit_load;
  if (records > size - sizeof footer || code_size > size - sizeof footer - records)
    return;
  if (atomic_load_explicit(&jit_load_n, memory_order_relaxed)) return;
  memcpy(jit_load, end - sizeof footer - records, records);
  unsigned n = 0;
  for (unsigned i = 0; i < footer.count; i++) {
    const AirJitLeaf *e = &jit_load[i];
    if (e->rip >= code_size || !e->code_size || e->code_size > 512 ||
        e->code_size > code_size - (size_t)e->rip ||
        e->leaf.n > AIR_INLINE_VALUES || e->leaf.argc > AIR_INLINE_ARGS ||
        e->leaf.result >= e->leaf.n) continue;
    if (air_jit_fingerprint((const unsigned char *)base + e->rip, e->code_size) !=
        e->fingerprint) continue;
    jit_load[n++] = *e;
  }
  air_jit_leaf_sort(jit_load, n);
  for (unsigned i = 1; i < n; i++)
    if (jit_load[i-1].rip == jit_load[i].rip) return;
  jit_base = (uintptr_t)base;
  jit_size = code_size;
  atomic_store_explicit(&jit_load_n, n, memory_order_release);
}

unsigned AiwnJitInlineCount(void) {
  return atomic_load_explicit(&jit_load_n, memory_order_acquire);
}

int AiwnJitInlineApply(AirFunction *f, unsigned block, unsigned value,
                       uintptr_t addr, unsigned count) {
  if (!count || addr < jit_base || addr - jit_base >= jit_size) return 0;
  AirJitLeaf key = {.rip = addr - jit_base};
  const AirJitLeaf *e = bsearch(&key, jit_load, count, sizeof *jit_load, air_jit_leaf_cmp);
  return e && air_jit_fingerprint((const void *)addr, e->code_size) == e->fingerprint &&
         air_inline_splice_bounded(f, block, value, &e->leaf, AIWN_JIT_INLINE_CALLER_VALUES);
}

int AiwnAotInlineEnabled(void) {
  if (!AiwnIsBootstrapBuild()) return 0;
  /* No cached process-global mutation or repeated getenv per function. */
  static _Thread_local int enabled = -1;
  if (enabled < 0) {
    const char *opt = getenv("AIWN_BLOCK_AOT_INLINE");
#if defined(__e2k__) && AIWN_E2K_DEFAULT_AOT_INLINE
    if (!opt || !*opt) enabled = AIWN_E2K_DEFAULT_AOT_INLINE;
    else
#endif
    enabled = !opt || !*opt || !strcmp(opt, "0") ? 0 : !strcmp(opt, "2") ? 2 : 1;
  }
  return enabled;
}

/* Whether leaf summaries/registries should exist at all. A PGO build forces
 * tiny-call inlining on, so it must also populate the registry even when
 * AIWN_BLOCK_AOT_INLINE was not set explicitly. */
int AiwnAotInlineRequested(void) {
  return AiwnAotInlineEnabled() || AiwnPgoInstrumentEnabled() ||
         AiwnPgoUseEnabled();
}

static HcCHashFun *air_aot_local_fun(HcCHashTable *table, const char *name) {
  if (!table || !name || !*name) return NULL;
  uint64_t idx = HcHashMix(HcHashStr((const uint8_t *)name)) & (uint64_t)table->mask;
  for (HcCHash *h = table->body[idx]; h; h = h->next) {
    if (!(h->type & (HC_HTT_FUN | HC_HTT_GLBL_VAR)) ||
        strcmp((const char *)h->str, name)) continue;
    if ((h->type & (HC_HTT_FUN | HC_HTF_RESOLVE | HC_HTF_IMPORT)) !=
        (HC_HTT_FUN | HC_HTF_RESOLVE)) return NULL;
    return (HcCHashFun *)h;
  }
  return NULL;
}

static AirAotModule *air_aot_find(HcCHashTable *table);
#if HCRT_IR_VM
#include "compiler/holyc/backend/hcrt_ir_vm.inc"
#include "compiler/holyc/backend/hcrt_vm_unit.inc"
#include "compiler/holyc/backend/hcrt_vm_link.inc"
#include "compiler/holyc/backend/hcrt_stock_link.inc"
#else
int AiwnHcrtVmRequested(void) { return 0; }
int AiwnHcrtStockRequested(void) { return 0; }
int AiwnHcrtNativeReadsRequested(void) { return 0; }
int64_t AiwnHcrtStockReadHeap(int64_t *a) { (void)a; return 0; }
int64_t AiwnHcrtStockNext(int64_t *a) { (void)a; return 0; }
void AiwnHcrtStockObserve(CCmpCtrl *cc, const AirFunction *f, const HcrtNativeData *data,
                          const void *const *decl, unsigned ndata) {
  (void)cc; (void)f; (void)data; (void)decl; (void)ndata;
}
unsigned AiwnHcrtStockQueue(CCmpCtrl *cc, const AirFunction *f,
                            const HcrtNativeData *data, const void *const *decl,
                            unsigned ndata) {
  (void)cc; (void)f; (void)data; (void)decl; (void)ndata;
  return 0;
}
int AiwnHcrtVmUnitsRequested(void) { return 0; }
int64_t AiwnHcrtVmUnit(int64_t *a) { (void)a; return 0; }
int AiwnHcrtVmQueue(CCmpCtrl *cc, const AirFunction *f, unsigned block,
                   unsigned at, const char *target) {
  (void)cc; (void)f; (void)block; (void)at; (void)target;
  return 0;
}
int64_t AiwnHcrtVmLinkNext(int64_t *args) { (void)args; return 0; }
int AiwnHcrtAirbcSave(void) {
  if (!getenv("AIWN_HCRT_AIRBC_OUT") && !getenv("AIWN_HCRT_AIRBC_SYMBOL")) return 1;
  fputs("HCRT AIRBC export requires native Linux x64 and the in-tree IR VM.\n", stderr);
  return 0;
}
#endif

static AirAotModule *air_aot_find(HcCHashTable *table) {
  for (AirAotModule *m = air_aot_modules; m; m = m->next)
    if (m->table == table) return m;
  return NULL;
}

/* Begin (0), validate and dispose (1), or cancel (-1). At finish, repeat
 * the short linker's local lookup before writing the module. Both symbol
 * identity and final code offset must still match each inlined call. */
#if defined(AIWN_EXPERIMENTAL_HOLYC_ELF) && AIWN_EXPERIMENTAL_HOLYC_ELF
void AiwnHcElfScope(HcCHashTable *table, int64_t op);
#endif
#if defined(AIWN_EXPERIMENTAL_HOLYC_WIN64) && AIWN_EXPERIMENTAL_HOLYC_WIN64
void AiwnHcWin64Scope(HcCHashTable *table, int64_t op);
#endif
#ifdef AIWN_EXPERIMENTAL_HOLYC_LLVM_BC
void AiwnHcLlvmScope(HcCHashTable *table, int64_t op);
#endif
int64_t AiwnAotInlineScope(int64_t *args) {
#ifdef AIWN_EXPERIMENTAL_HOLYC_LLVM_BC
  AiwnHcLlvmScope((HcCHashTable *)(uintptr_t)args[0], args[1]);
#endif
#if defined(AIWN_EXPERIMENTAL_HOLYC_ELF) && AIWN_EXPERIMENTAL_HOLYC_ELF
  /* Observe the already bounded outer CmpBuf scope. The optional writer
   * reports its own failures without altering legacy compile results. */
  AiwnHcElfScope((HcCHashTable *)(uintptr_t)args[0], args[1]);
#endif
#if defined(AIWN_EXPERIMENTAL_HOLYC_WIN64) && AIWN_EXPERIMENTAL_HOLYC_WIN64
  AiwnHcWin64Scope((HcCHashTable *)(uintptr_t)args[0], args[1]);
#endif
  if (!AiwnAotInlineRequested() &&
      !(AiwnIsBootstrapBuild() && AiwnJitInlineEnabled())) return 1;
  HcCHashTable *table = (HcCHashTable *)(uintptr_t)args[0];
  if (!table) return 1;
  if (args[1] == 0) {
    unsigned depth = 0;
    for (AirAotModule *m = air_aot_modules; m; m = m->next) {
      if (m->table == table) return 1;
      depth++;
    }
    if (depth >= AIR_AOT_DEPTH) return 1;
    unsigned composed_limit = AiwnAotInlineEnabled() == 2 && !AiwnJitInlineEnabled()
                                 ? AIR_AOT_COMPOSED : 0;
    AirAotModule *m = calloc(1, sizeof *m +
                            (AIR_AOT_LEAVES + composed_limit) * sizeof *m->leaves);
    if (!m) return 1; /* No registry means no inlining. */
#if HCRT_IR_VM
    const char *vm = getenv("AIWN_HCRT_VM_LTO");
    if (composed_limit && !AiwnPgoInstrumentEnabled() && !AiwnPgoUseEnabled() &&
        (!vm || strcmp(vm, "0")))
      m->ir = calloc(1, sizeof *m->ir);
    if (m->ir && AiwnHcrtVmRequested()) {
      if (hcrt_unit.phase == 1 && !hcrt_unit.provider) hcrt_unit.provider=table;
      if (table != hcrt_unit.provider) m->ir->link=calloc(1,sizeof *m->ir->link);
      unsigned stock_mode=AiwnHcrtStockRequested();
      if (stock_mode) m->stock=hcrt_stock_new(stock_mode);
    }
#endif
    m->table = table;
    m->composed_limit = composed_limit;
    m->next = air_aot_modules;
    air_aot_modules = m;
    return 1;
  }
  AirAotModule **link = &air_aot_modules;
  while (*link && (*link)->table != table) link = &(*link)->next;
  if (!*link) return 1;
  AirAotModule *m = *link;
  *link = m->next;
  int okay = 1;
  if (args[1] == 1) {
    for (unsigned i = 0; i < m->count; i++) {
      const AirAotLeaf *e = &m->leaves[i];
      if (!e->used) continue;
      HcCHashFun *final = air_aot_local_fun(table, e->name);
      if (final && final == e->symbol && (uintptr_t)final->exe_addr == e->rip)
        continue;
      /* Some headers emit a definition again in the same module. Only
       * accept a rebound symbol if its actual final body has the identical
       * typed, pure AIR template. Keep the existing guard otherwise. */
      int equivalent = 0;
      if (final) {
        uintptr_t rip = (uintptr_t)final->exe_addr;
        for (unsigned j = m->count; j;) {
          const AirAotLeaf *replacement = &m->leaves[--j];
          if (replacement->symbol != final || replacement->rip != rip ||
              strcmp(replacement->name, e->name)) continue;
          equivalent = air_inline_same_template(&e->leaf, &replacement->leaf);
          break;
        }
      }
      if (!equivalent) {
        okay = 0;
        break;
      }
    }
  }
  if (okay && args[1] == 1 && AiwnIsBootstrapBuild() && AiwnJitInlineEnabled()) {
    jit_save_n = 0;
    for (unsigned i = 0; i < m->count; i++) {
      const AirAotLeaf *e = &m->leaves[i];
      HcCHashFun *fn = air_aot_local_fun(table, e->name);
      if (fn != e->symbol || (uintptr_t)fn->exe_addr != e->rip || !e->code_size) continue;
      jit_save[jit_save_n++] = (AirJitLeaf){e->rip, e->code_fingerprint, e->code_size, e->leaf};
    }
  }
#if HCRT_IR_VM
  if (m->stock) {
    if (args[1]==1 && m->stock->done!=m->stock->n) okay=0;
    if (args[1]==1 && getenv("AIWN_BLOCK_TRACE"))
      fprintf(stderr,"hcrt-stock-link source_units=%u retained=%u optimized=%u native_fallback=%u\n",
              m->stock->nu,m->stock->n,m->stock->rewritten,m->stock->preserved);
    if (args[1]==1 && m->stock->index && getenv("AIWN_BLOCK_TRACE")) {
      AirLinkStats st=air_link_stats(m->stock->index);
      fprintf(stderr,"hcrt-stock-index mode=%s definitions=%u prevailing=%u bodies=%u native_only=%u recipes=%u "
                     "composed_defs=%u composed_edges=%u linked_cross=%u linked_forward=%u\n",
              m->stock->mode==AIWN_HCRT_STOCK_MERGED ? "merged" : "indexed",
              st.definitions,st.prevailing,st.retained_bodies,st.native_only,st.recipes,
              st.composed_defs,st.composed_edges,m->stock->cross,m->stock->forward);
    }
    if (args[1]==1 && m->stock->native_lto && getenv("AIWN_BLOCK_TRACE"))
      fprintf(stderr,"hcrt-stock-module emitted_folds=%u emitted_forward=%u\n",
              m->stock->native_folds,m->stock->native_forward);
    if (args[1]==1 && m->stock->native_reads && getenv("AIWN_BLOCK_TRACE"))
      fprintf(stderr,"hcrt-stock-read candidates=%u emitted=%u\n",
              m->stock->nread,m->stock->reads_applied);
    hcrt_stock_free(m->stock);
  }
  if (m->ir) {
    HcrtVmLink *l = m->ir->link;
    if (args[1] == 1 && l && l->done != l->n) okay = 0;
    int valid = hcrt_ir_finish(m, okay && args[1] == 1);
    if (args[1] == 1) okay = valid;
  }
#endif
  free(m);
  return okay;
}

void AiwnAotInlineRemember(CCmpCtrl *cc, const AirFunction *f,
                           const void *code, size_t code_size,
                           unsigned mode2_splices) {
  HcCHashTable *table = (HcCHashTable *)(uintptr_t)cc->backend_user_data1;
  HcCHashFun *fun = (HcCHashFun *)(uintptr_t)cc->backend_user_data2;
  uintptr_t rip = (uintptr_t)cc->backend_user_data3;
  AirAotModule *m = air_aot_find(table);
  if (!m || !fun || (uintptr_t)fun->exe_addr != rip) return;
#if HCRT_IR_VM
  if (m->ir) {
    hcrt_unit_capture(m,fun,rip,f,code_size);
    hcrt_ir_remember(m,fun,rip,f);
  }
#endif
  int composed = 0;
#if AIWN_AOT_COMPOSED
  /* Admission is private to opt-in mode 2 on native Linux SysV. The JIT
   * trailer keeps its original capture policy and fixed capacity. */
  composed = m->composed_limit && f->ncalls && mode2_splices &&
             !f->sysv_ret_abi && !f->ret_f64 && !f->param_stack && !f->has_setjmp;
#else
  (void)mode2_splices;
#endif
  unsigned *count = composed ? &m->ncomposed : &m->nplain;
  if (*count == (composed ? m->composed_limit : AIR_AOT_LEAVES)) return;
  const char *name = (const char *)fun->base.base.base.str;
  if (!name || strlen(name) >= AIR_AOT_NAME ||
      air_aot_local_fun(table, name) != fun) return;
  AirInlineLeaf leaf;
#if AIWN_AOT_COMPOSED
  if (composed) {
    if (!air_inline_extract_call_free(f, &leaf)) return;
    for (unsigned i = 0; i < leaf.n; i++) {
      const AirValue *v = &leaf.value[i];
      if (!air_int_width(v->type) || (v->op != AIR_ARG && !air_inline_pure(v))) return;
    }
  } else
#endif
  if (!air_inline_extract(f, &leaf)) return;
  /* A second caller using this summary does not bypass the binding check:
   * the earlier splice already marked each dependency used in this same
   * registry, and scope exit checks every such dependency before publication.
   * Composed records have a separate budget, retaining plain leaf capacity. */
  ++*count;
  AirAotLeaf *e = &m->leaves[m->count++];
  e->composed = (unsigned)composed;
  e->symbol = fun;
  e->rip = rip;
  e->leaf = leaf;
#if HCRT_IR_VM
  e->stock_unit=hcrt_stock_source(m->stock,fun);
#endif
  if (code_size && code_size <= 512 && AiwnJitInlineEnabled()) {
    e->code_size = (unsigned)code_size;
    e->code_fingerprint = air_jit_fingerprint(code, e->code_size);
  }
  strcpy(e->name, name);
}

int AiwnAotInlineApply(CCmpCtrl *cc, AirFunction *f, unsigned block,
                        unsigned value, const char *name, int trace) {
  HcCHashTable *table = (HcCHashTable *)(uintptr_t)cc->backend_user_data1;
  AirAotModule *m = air_aot_find(table);
  if (!m || !cc->backend_user_data2) return 0;
#if HCRT_IR_VM
  if (hcrt_unit_fold_provider(m,f,block,value,name,trace)) return 1;
#endif
  HcCHashFun *fun = air_aot_local_fun(table, name);
  if (!fun) return 0;
  uintptr_t rip = (uintptr_t)fun->exe_addr;
  if (rip >= (uintptr_t)cc->backend_user_data3) return 0; /* Recursion/forward. */
#if HCRT_IR_VM
  if (m->ir && hcrt_ir_fold(m, fun, rip, f, block, value)) {
    if (trace) fprintf(stderr, "hcrt-ir-fold caller='%s' callee='%s'\n",
       ((HcCHashFun *)(uintptr_t)cc->backend_user_data2)->base.base.base.str, name);
    return 1;
  }
#endif
  for (unsigned i = m->count; i;) {
    AirAotLeaf *e = &m->leaves[--i];
    if (e->symbol != fun || e->rip != rip || strcmp(e->name, name)) continue;
    if (!air_inline_splice(f, block, value, &e->leaf)) return 0;
    e->used = 1;
    if (trace) {
      const HcCHashFun *caller = (const HcCHashFun *)(uintptr_t)cc->backend_user_data2;
      fprintf(stderr, "block-inline caller='%s' callee='%s'\n",
              caller->base.base.base.str, e->name);
      if (e->composed)
        fprintf(stderr, "block-inline-composed caller='%s' callee='%s'\n",
                caller->base.base.base.str, e->name);
    }
    return 1;
  }
  return 0;
}

// Defined in parser.c; takes the relocation array registered by the HolyC
// assembler for a blob's byte buffer.
CAsmRelocArray *asm_reloc_take(char *bytes);

// One crossing: adopt the HolyC array as the C code context's IR for the
// following __HC_Compile().  The array is registered as borrowed: CIR_Del()
// skips it and HolyC's CirFreeAll() remains the single owner, so cc->ir stays
// valid after Compile().
int64_t __HC_DirectHandoff(HcHandoffMeta *m) {
  CCodeCtrl *cc2 = m->cc2;
  CIR_Del(cc2); // discard the empty C IR CodeCtrlPush made
  cc2->ir = (CIRArray *)m->arr;
  CIR_BorrowAdd(cc2->ir);
  cc2->ir_head_idx = m->head ? ((CIRNode *)m->head)->idx : CIR_HEAD;
  cc2->min_ln = m->dbg_min_line;
  CIR_AT(cc2->ir, CIR_HEAD)->op = IC_NOP;
  CCmpCtrl *acc = m->acc;
  // Borrow the declared signature for both JIT return ABI selection and
  // JVM AOT export. Top-level thunks have no function signature.
  acc->backend_user_data4 = (intptr_t)m->fun;
  acc->backend_user_data5 = m->is_aot ? (intptr_t)m->glbl_ht : 0;
#if AIWN_ARCH_E2K || defined(AIWN_JVM_HCRT_PROBE)
  // e2k packet placement needs the published entry residue even with AOT
  // inlining disabled. JVM capture uses the same offset for IET_MAIN.
  acc->backend_user_data3 = m->is_aot ? m->aot_rip : 0;
#endif
  if (air_aot_modules) {
    acc->backend_user_data1 = m->is_aot ? (intptr_t)m->glbl_ht : 0;
    acc->backend_user_data2 = m->is_aot ? (intptr_t)m->fun : 0;
    acc->backend_user_data3 = m->is_aot ? m->aot_rip : 0;
  }
  // The old __HC_ICAdd_RawBytesEx consumed the assembler's relocation array
  // when it built the IC_RAW_BYTES node.  Do the same here, still inside the
  // single handoff crossing, so the backend sees misc4 exactly as before.
  for (int32_t e = 1; e < cc2->ir->n_order; e++) {
    CIRNode *nd = CIR_AT(cc2->ir, cc2->ir->order[e]);
    if (nd->op == IC_RAW_BYTES && nd->integer)
      nd->misc4 = asm_reloc_take((char *)(uintptr_t)nd->integer);
  }
  return 0;
}
