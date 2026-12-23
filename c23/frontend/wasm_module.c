#include "wasm_module.h"

#include <stdlib.h>
#include <string.h>

enum {
  W_I64 = 0x7e,
  W_F32 = 0x7d,
  W_F64 = 0x7c,
  W_I32 = 0x7f,
  W_FUNC_REF = 0x70,
  W_UNREACHABLE = 0x00,
  W_END = 0x0b,
  /* One 4 KiB frame per active call, starting above static data. */
  AIR_WASM_MIN_FRAME_BASE = 65536,
  AIR_WASM_FRAME_STRIDE = 4096,
  AIR_WASM_FRAME_STACK = 1024 * 1024
};

typedef struct {
  uint8_t *data;
  size_t len, cap;
  int failed;
} WBuf;

static void wb_reserve(WBuf *b, size_t extra) {
  if (b->failed) return;
  if (b->len + extra <= b->cap) return;
  size_t cap = b->cap ? b->cap * 2 : 256;
  while (cap < b->len + extra) cap *= 2;
  uint8_t *p = (uint8_t *)realloc(b->data, cap);
  if (!p) { b->failed = 1; return; }
  b->data = p;
  b->cap = cap;
}

static void wb_byte(WBuf *b, unsigned v) {
  wb_reserve(b, 1);
  if (!b->failed) b->data[b->len++] = (uint8_t)v;
}

static void wb_write(WBuf *b, const void *src, size_t n) {
  if (!n) return;
  wb_reserve(b, n);
  if (!b->failed) { memcpy(b->data + b->len, src, n); b->len += n; }
}

static void wb_uleb(WBuf *b, uint64_t v) {
  do {
    unsigned byte = (unsigned)(v & 0x7f);
    v >>= 7;
    wb_byte(b, byte | (v ? 0x80 : 0));
  } while (v);
}

static void wb_sleb(WBuf *b, int64_t v) {
  for (;;) {
    unsigned byte = (unsigned)(v & 0x7f);
    v >>= 7;
    int done = (v == 0 && !(byte & 0x40)) || (v == -1 && (byte & 0x40));
    wb_byte(b, byte | (done ? 0 : 0x80));
    if (done) return;
  }
}

static void wb_section(WBuf *out, unsigned id, const WBuf *body) {
  wb_byte(out, id);
  wb_uleb(out, body->len);
  wb_write(out, body->data, body->len);
}

static void wb_dispose(WBuf *b) {
  free(b->data);
  memset(b, 0, sizeof *b);
}

/* Mirrors the AIR Wasm emitter: every integer type is an i64 word. */
static unsigned wasm_valtype(AirType t) {
  return t == AIR_F32 ? W_F32 : t == AIR_F64 ? W_F64 : W_I64;
}

void air_wasm_module_init(AirWasmModule *m, int memory64) {
  memset(m, 0, sizeof *m);
  m->memory64 = memory64;
}

void air_wasm_module_free(AirWasmModule *m) {
  if (!m) return;
  for (size_t i = 0; i < m->nfuncs; ++i) {
    free(m->funcs[i].name);
    free(m->funcs[i].code);
    free(m->funcs[i].relocs);
  }
  free(m->funcs);
  for (size_t i = 0; i < m->ntargets; ++i) free(m->target_names[i]);
  free(m->targets);
  free(m->target_names);
  free(m->types);
  for (size_t i = 0; i < m->nimports; ++i) {
    free(m->imports[i].name);
    free(m->imports[i].module);
  }
  free(m->imports);
  for (size_t i = 0; i < m->ndata_symbols; ++i) free(m->data_symbols[i].name);
  free(m->data_symbols);
  free(m->data_relocs);
  free(m->table_funcs);
  free(m->data);
  memset(m, 0, sizeof *m);
}

void air_wasm_module_need_table(AirWasmModule *m) {
  if (m) m->table = 1;
}

void air_wasm_module_need_frame(AirWasmModule *m) {
  if (m) m->need_frame = 1;
}


static int grow(void **ptr, size_t *cap, size_t need, size_t elem) {
  if (need <= *cap) return 1;
  size_t next = *cap ? *cap * 2 : 8;
  while (next < need) next *= 2;
  void *p = realloc(*ptr, next * elem);
  if (!p) return 0;
  *ptr = p;
  *cap = next;
  return 1;
}

unsigned air_wasm_module_add_import(AirWasmModule *m, const char *module,
                                    const char *name, unsigned type_index) {
  if (!m || !module || !name) return UINT32_MAX;
  if (!grow((void **)&m->imports, &m->capimports, m->nimports + 1, sizeof *m->imports))
    return UINT32_MAX;
  AirWasmImport *imp = &m->imports[m->nimports];
  memset(imp, 0, sizeof *imp);
  size_t mn = strlen(module) + 1, nn = strlen(name) + 1;
  imp->module = (char *)malloc(mn);
  imp->name = (char *)malloc(nn);
  if (!imp->module || !imp->name) { free(imp->module); free(imp->name); return UINT32_MAX; }
  memcpy(imp->module, module, mn);
  memcpy(imp->name, name, nn);
  imp->type_index = type_index;
  return (unsigned)m->nimports++;
}

int air_wasm_module_add_data_symbol(AirWasmModule *m, const char *name,
                                   unsigned offset, unsigned size, int defined) {
  if (!m || !name) return 0;
  if (!grow((void **)&m->data_symbols, &m->capdata_symbols,
            m->ndata_symbols + 1, sizeof *m->data_symbols)) return 0;
  AirWasmDataSymbol *d = &m->data_symbols[m->ndata_symbols];
  memset(d, 0, sizeof *d);
  size_t n = strlen(name) + 1;
  d->name = (char *)malloc(n);
  if (!d->name) return 0;
  memcpy(d->name, name, n);
  d->offset = offset;
  d->size = size;
  d->defined = defined;
  ++m->ndata_symbols;
  return (int)m->ndata_symbols;
}

int air_wasm_module_add_data_reloc(AirWasmModule *m, unsigned offset,
                                  unsigned target, int addend, unsigned width) {
  if (!m) return 0;
  if (!grow((void **)&m->data_relocs, &m->capdata_relocs,
            m->ndata_relocs + 1, sizeof *m->data_relocs)) return 0;
  m->data_relocs[m->ndata_relocs++] =
      (AirWasmDataReloc){offset, target, addend, width};
  return 1;
}

int air_wasm_module_add_table_func(AirWasmModule *m, unsigned func_index) {
  if (!m) return 0;
  for (size_t i = 0; i < m->ntable_funcs; ++i)
    if (m->table_funcs[i] == func_index) return 1;
  if (!grow((void **)&m->table_funcs, &m->captable_funcs,
            m->ntable_funcs + 1, sizeof *m->table_funcs)) return 0;
  m->table_funcs[m->ntable_funcs++] = func_index;
  return 1;
}

static int same_type(const AirWasmModuleType *a, const AirWasmModuleType *b) {
  if (a->nparams != b->nparams || a->nresults != b->nresults) return 0;
  for (unsigned i = 0; i < a->nparams; ++i)
    if (wasm_valtype(a->params[i]) != wasm_valtype(b->params[i])) return 0;
  if (a->nresults && wasm_valtype(a->ret) != wasm_valtype(b->ret)) return 0;
  return 1;
}

static unsigned type_add(AirWasmModule *m, const AirWasmModuleType *t) {
  for (size_t i = 0; i < m->ntypes; ++i)
    if (same_type(&m->types[i], t)) return (unsigned)i;
  if (!grow((void **)&m->types, &m->captypes, m->ntypes + 1, sizeof *m->types))
    return UINT32_MAX;
  m->types[m->ntypes] = *t;
  return (unsigned)m->ntypes++;
}

int air_wasm_module_set_types(AirWasmModule *m, const AirWasmCallSig *types,
                              unsigned ntypes) {
  if (!m) return 0;
  for (unsigned i = 0; i < ntypes; ++i) {
    AirWasmModuleType t = {.nparams = types[i].nparams, .nresults = 1,
                           .ret = types[i].ret};
    if (t.nparams > 16) return 0;
    for (unsigned j = 0; j < t.nparams; ++j) t.params[j] = types[i].params[j];
    if (type_add(m, &t) == UINT32_MAX) return 0;
  }
  return 1;
}

unsigned air_wasm_module_type_index(const AirWasmModule *m, unsigned nparams,
                                    const AirType *params, AirType ret) {
  AirWasmModuleType t = {.nparams = nparams, .nresults = 1, .ret = ret};
  if (!m || nparams > 16) return UINT32_MAX;
  for (unsigned j = 0; j < nparams; ++j) t.params[j] = params[j];
  for (size_t i = 0; i < m->ntypes; ++i)
    if (same_type(&m->types[i], &t)) return (unsigned)i;
  return UINT32_MAX;
}

int air_wasm_module_add_function(AirWasmModule *m, const char *name,
                                 uint32_t sym_id, unsigned type_index,
                                 int exported, const uint8_t *code, size_t size,
                                 const AirReloc *relocs, unsigned nrelocs) {
  if (!m || !name || !code || !size || type_index == UINT32_MAX) return 0;
  for (size_t i = 0; i < m->nfuncs; ++i)
    if (m->funcs[i].sym_id == sym_id) return 0;
  if (!grow((void **)&m->funcs, &m->capfuncs, m->nfuncs + 1, sizeof *m->funcs))
    return 0;
  AirWasmFunction *fn = &m->funcs[m->nfuncs];
  memset(fn, 0, sizeof *fn);
  size_t n = strlen(name) + 1;
  fn->name = (char *)malloc(n);
  fn->code = (uint8_t *)malloc(size);
  if (!fn->name || !fn->code) { free(fn->name); free(fn->code); return 0; }
  memcpy(fn->name, name, n);
  memcpy(fn->code, code, size);
  fn->sym_id = sym_id;
  fn->type_index = type_index;
  fn->exported = exported;
  fn->size = size;
  if (nrelocs) {
    fn->relocs = (AirReloc *)malloc(nrelocs * sizeof *fn->relocs);
    if (!fn->relocs) { free(fn->name); free(fn->code); return 0; }
    memcpy(fn->relocs, relocs, nrelocs * sizeof *fn->relocs);
    fn->nrelocs = nrelocs;
  }
  /* `call 3` is the frame allocator placeholder in both layouts (the object
     path relocates it). Decode the LEB; a false positive keeps it. */
  for (size_t i = 0; i + 1 < size; ++i) {
    if (code[i] != 0x10) continue;
    unsigned v = 0, shift = 0;
    size_t j = i + 1;
    while (j < size && shift < 35) {
      unsigned byte = code[j++];
      v |= (byte & 0x7f) << shift;
      shift += 7;
      if (!(byte & 0x80)) break;
    }
    if (v == 3) { m->need_frame = 1; break; }
  }
  ++m->nfuncs;
  return 1;
}

int air_wasm_module_note_target(AirWasmModule *m, uint32_t sym_id, const char *name) {
  if (!m) return 0;
  for (size_t i = 0; i < m->ntargets; ++i)
    if (m->targets[i] == sym_id) return 1;
  if (!grow((void **)&m->targets, &m->captargets, m->ntargets + 1, sizeof *m->targets))
    return 0;
  if (!grow((void **)&m->target_names, &m->captargetnames, m->ntargets + 1, sizeof *m->target_names))
    return 0;
  char *copy = (char *)malloc(strlen(name ? name : "?") + 1);
  if (!copy) return 0;
  strcpy(copy, name ? name : "?");
  m->targets[m->ntargets] = sym_id;
  m->target_names[m->ntargets] = copy;
  ++m->ntargets;
  return 1;
}

int air_wasm_module_set_data(AirWasmModule *m, uint64_t base,
                             const uint8_t *bytes, size_t size) {
  if (!m || (!bytes && size)) return 0;
  uint8_t *copy = NULL;
  if (size) {
    copy = (uint8_t *)malloc(size);
    if (!copy) return 0;
    memcpy(copy, bytes, size);
  }
  free(m->data);
  m->data = copy;
  m->data_size = size;
  m->data_base = base;
  return 1;
}

void air_wasm_module_enable_wasi(AirWasmModule *m) {
  if (m) m->wasi = 1;
}

static const AirWasmFunction *find_function(const AirWasmModule *m, uint32_t sym_id) {
  for (size_t i = 0; i < m->nfuncs; ++i)
    if (m->funcs[i].sym_id == sym_id) return &m->funcs[i];
  return NULL;
}

static const AirWasmFunction *find_function_named(const AirWasmModule *m, const char *name) {
  for (size_t i = 0; i < m->nfuncs; ++i)
    if (!strcmp(m->funcs[i].name, name)) return &m->funcs[i];
  return NULL;
}

/* (frame_top - 8) = arena lower bound; [frame_top] = next top; return the
 * old top. The bounded frame check in the AIR Wasm emitter reads both. */
static void frame_global(WBuf *b, unsigned op, unsigned *sites, unsigned *nsites,
                         unsigned cap) {
  wb_byte(b, op);
  if (sites && *nsites < cap) {
    /* Padded index so the linker can rewrite it in place. */
    sites[(*nsites)++] = (unsigned)b->len;
    for (unsigned i=0;i<4;i++) wb_byte(b,0x80);
    wb_byte(b,0);
  } else {
    wb_uleb(b, 0);
  }
}

static void frame_index(WBuf *b, int memory64) {
  if (!memory64) wb_byte(b, 0xa7); /* i32.wrap_i64 */
}

static void frame_allocator_body(WBuf *b, uint64_t frame_base,
                                 unsigned *sites, unsigned *nsites, unsigned cap,
                                 uint64_t arena, int memory64) {
  wb_uleb(b, 0); /* no locals */
  frame_global(b, 0x23, sites, nsites, cap);       /* global.get 0 */
  wb_byte(b, 0x42); wb_sleb(b, 8); wb_byte(b, 0x7d);/* i64.const 8; i64.sub */
  frame_index(b, memory64);
  wb_byte(b, 0x42); wb_sleb(b, (int64_t)arena);
  wb_byte(b, 0x37); wb_uleb(b, 3); wb_uleb(b, 0);   /* i64.store align=3 off=0 */
  frame_global(b, 0x23, sites, nsites, cap);
  frame_index(b, memory64);
  frame_global(b, 0x23, sites, nsites, cap);
  wb_byte(b, 0x42); wb_sleb(b, AIR_WASM_FRAME_STRIDE); wb_byte(b, 0x7c);
  wb_byte(b, 0x37); wb_uleb(b, 3); wb_uleb(b, 0);
  frame_global(b, 0x23, sites, nsites, cap);
  wb_byte(b, 0x42); wb_sleb(b, AIR_WASM_FRAME_STRIDE); wb_byte(b, 0x7c);
  frame_global(b, 0x24, sites, nsites, cap);        /* global.set 0 */
  frame_global(b, 0x23, sites, nsites, cap);
  wb_byte(b, 0x42); wb_sleb(b, AIR_WASM_FRAME_STRIDE); wb_byte(b, 0x7d);
  wb_byte(b, W_END);
}

static void trap_body(WBuf *b) {
  wb_uleb(b, 0); /* no locals */
  wb_byte(b, W_UNREACHABLE);
  wb_byte(b, W_END);
}

const char *air_wasm_module_finish(AirWasmModule *m, FILE *out) {
  if (!m || !out) return "invalid Wasm module output";

  uint32_t max_sym = 0;
  for (size_t i = 0; i < m->nfuncs; ++i)
    if (m->funcs[i].sym_id > max_sym) max_sym = m->funcs[i].sym_id;
  for (size_t i = 0; i < m->ntargets; ++i) {
    const AirWasmFunction *fn = find_function(m, m->targets[i]);
    if (!fn) {
      snprintf(m->error, sizeof m->error,
               "Wasm emission: call to undefined function '%s'", m->target_names[i]);
      return m->error;
    }
    if (m->targets[i] > max_sym) max_sym = m->targets[i];
  }
  size_t guests = (size_t)max_sym + 1;
  unsigned wasi = m->wasi ? 1u : 0u;
  unsigned guest_base = wasi + 5u;

  /* Reserved types: a trap (no result), the frame cell and proc_exit. */
  AirWasmModuleType t = {.nparams = 0, .nresults = 0};
  unsigned trap_t = type_add(m, &t);
  t = (AirWasmModuleType){.nparams = 0, .nresults = 1, .ret = AIR_I64};
  unsigned frame_t = type_add(m, &t);
  /* proc_exit is a true (i32) -> () import, written as raw bytes after the
     shared type list (the AIR type vocabulary has no i32 word). */
  unsigned exit_t = UINT32_MAX, start_t = trap_t;
  if (wasi) exit_t = (unsigned)m->ntypes;
  if (trap_t == UINT32_MAX || frame_t == UINT32_MAX)
    return "Wasm emission: cannot add reserved types";

  const AirWasmFunction *main_fn = wasi ? find_function_named(m, "main") : NULL;
  if (wasi && !main_fn) return "WASI output requires a defined main function";
  if (wasi && m->types[main_fn->type_index].nparams != 0)
    return "WASI output requires main with no parameters";

  uint64_t frame_base = m->data_base + m->data_size + AIR_WASM_FRAME_STRIDE;
  if (frame_base < AIR_WASM_MIN_FRAME_BASE) frame_base = AIR_WASM_MIN_FRAME_BASE;
  frame_base = (frame_base + 4095u) & ~UINT64_C(4095);
  uint64_t needed = frame_base + AIR_WASM_FRAME_STACK;
  uint64_t pages = (needed + 65535u) / 65536u;
  if (pages < 16) pages = 16;

  WBuf type = {0}, imp = {0}, func = {0}, table = {0}, mem = {0}, glob = {0};
  WBuf exp = {0}, elem = {0}, code = {0}, body = {0};
  const char *error = NULL;

  wb_uleb(&type, m->ntypes + wasi);
  for (size_t i = 0; i < m->ntypes; ++i) {
    const AirWasmModuleType *mt = &m->types[i];
    wb_byte(&type, 0x60);
    wb_uleb(&type, mt->nparams);
    for (unsigned j = 0; j < mt->nparams; ++j) wb_byte(&type, wasm_valtype(mt->params[j]));
    wb_uleb(&type, mt->nresults);
    if (mt->nresults) wb_byte(&type, wasm_valtype(mt->ret));
  }
  if (wasi) { wb_byte(&type, 0x60); wb_uleb(&type, 1); wb_byte(&type, W_I32); wb_uleb(&type, 0); }

  size_t defined = 5 + guests + wasi;
  wb_uleb(&func, defined);
  for (unsigned j = 0; j < 5; ++j) wb_uleb(&func, j == 3 ? frame_t : trap_t);
  for (size_t sid = 0; sid < guests; ++sid) {
    const AirWasmFunction *fn = find_function(m, (uint32_t)sid);
    wb_uleb(&func, fn ? fn->type_index : trap_t);
  }
  if (wasi) wb_uleb(&func, start_t);

  if (m->table) {
    wb_uleb(&table, 1);
    wb_byte(&table, W_FUNC_REF);
    wb_byte(&table, 0x04); /* table64 */
    wb_uleb(&table, (uint64_t)AIR_WASM_TABLE_BASE + guests);
  }

  wb_uleb(&mem, 1);
  wb_byte(&mem, m->memory64 ? 0x04 : 0x00); /* memory64 or memory32 */
  wb_uleb(&mem, pages);

  wb_uleb(&glob, 1);
  wb_byte(&glob, W_I64); wb_byte(&glob, 1);
  wb_byte(&glob, 0x42); wb_sleb(&glob, (int64_t)frame_base); wb_byte(&glob, W_END);

  wb_uleb(&exp, m->nfuncs + 1 + wasi);
  for (size_t i = 0; i < m->nfuncs; ++i) {
    const char *name = m->funcs[i].name;
    size_t n = strlen(name);
    wb_uleb(&exp, n); wb_write(&exp, name, n);
    wb_byte(&exp, 0x00);
    wb_uleb(&exp, guest_base + m->funcs[i].sym_id);
  }
  wb_uleb(&exp, 6); wb_write(&exp, "memory", 6);
  wb_byte(&exp, 0x02); wb_uleb(&exp, 0);
  if (wasi) {
    wb_uleb(&exp, 6); wb_write(&exp, "_start", 6);
    wb_byte(&exp, 0x00); wb_uleb(&exp, guest_base + (uint32_t)guests);
  }

  if (m->table) {
    wb_uleb(&elem, 1);
    wb_uleb(&elem, 0); /* active, table 0 */
    wb_byte(&elem, 0x42); wb_sleb(&elem, AIR_WASM_TABLE_BASE); wb_byte(&elem, W_END);
    wb_uleb(&elem, guests);
    for (size_t sid = 0; sid < guests; ++sid) {
      const AirWasmFunction *fn = find_function(m, (uint32_t)sid);
      wb_uleb(&elem, fn ? guest_base + sid : wasi + 0u);
    }
  }

  wb_uleb(&code, defined);
  for (unsigned j = 0; j < 5; ++j) {
    body.len = 0; body.failed = 0;
    if (j == 3 && m->need_frame)
      frame_allocator_body(&body, frame_base, NULL, NULL, 0, AIR_WASM_MIN_FRAME_BASE,
                           m->memory64);
    else trap_body(&body);
    if (body.failed) { error = "Wasm emission: out of memory"; goto done; }
    wb_uleb(&code, body.len);
    wb_write(&code, body.data, body.len);
  }
  for (size_t sid = 0; sid < guests; ++sid) {
    const AirWasmFunction *fn = find_function(m, (uint32_t)sid);
    body.len = 0; body.failed = 0;
    if (!fn) trap_body(&body);
    else {
      wb_write(&body, fn->code, fn->size);
      if (body.failed) { error = "Wasm emission: out of memory"; goto done; }
    }
    wb_uleb(&code, body.len);
    wb_write(&code, body.data, body.len);
  }
  if (wasi) {
    body.len = 0; body.failed = 0;
    wb_uleb(&body, 0); /* no locals */
    wb_byte(&body, 0x10); wb_uleb(&body, guest_base + main_fn->sym_id);
    const AirWasmModuleType *mt = &m->types[main_fn->type_index];
    if (mt->nresults == 1 && wasm_valtype(mt->ret) == W_I64) wb_byte(&body, 0xa7);
    else if (!(mt->nresults == 1 && wasm_valtype(mt->ret) == W_I32)) {
      error = "WASI _start requires main to return i32 or i64";
      goto done;
    }
    wb_byte(&body, 0x10); wb_uleb(&body, 0); /* proc_exit */
    wb_byte(&body, W_END);
    if (body.failed) { error = "Wasm emission: out of memory"; goto done; }
    wb_uleb(&code, body.len);
    wb_write(&code, body.data, body.len);
  }

  {
    WBuf final = {0};
    wb_write(&final, "\0asm\1\0\0\0", 8);
    wb_section(&final, 1, &type);
    if (wasi) {
      wb_uleb(&imp, 1);
      wb_uleb(&imp, 22); wb_write(&imp, "wasi_snapshot_preview1", 22);
      wb_uleb(&imp, 9); wb_write(&imp, "proc_exit", 9);
      wb_byte(&imp, 0x00); wb_uleb(&imp, exit_t);
      wb_section(&final, 2, &imp);
    }
    wb_section(&final, 3, &func);
    if (m->table) wb_section(&final, 4, &table);
    wb_section(&final, 5, &mem);
    wb_section(&final, 6, &glob);
    wb_section(&final, 7, &exp);
    if (m->table) wb_section(&final, 9, &elem);
    wb_section(&final, 10, &code);
    if (m->data_size) {
      WBuf data = {0};
      wb_uleb(&data, 1);
      wb_uleb(&data, 0); /* active, memory 0 */
      wb_byte(&data, m->memory64 ? 0x42 : 0x41);
      wb_sleb(&data, (int64_t)m->data_base); wb_byte(&data, W_END);
      wb_uleb(&data, m->data_size);
      wb_write(&data, m->data, m->data_size);
      wb_section(&final, 11, &data);
      if (data.failed && !final.failed) final.failed = 1;
      wb_dispose(&data);
    }
    if (final.failed) error = "Wasm emission: out of memory";
    else if (!error && fwrite(final.data, 1, final.len, out) != final.len)
      error = "Wasm emission: write failed";
    wb_dispose(&final);
  }

done:
  wb_dispose(&type); wb_dispose(&imp); wb_dispose(&func); wb_dispose(&table);
  wb_dispose(&mem); wb_dispose(&glob); wb_dispose(&exp); wb_dispose(&elem);
  wb_dispose(&code); wb_dispose(&body);
  return error;
}

/* ---- Relocatable Wasm object output ------------------------------------- */

/* Wasm object symbol flags (tool-conventions Linking.md). */
enum {
  WASM_SYM_FUNCTION = 0x00,
  WASM_SYM_GLOBAL = 0x02,
  WASM_SYM_EXPORTED = 0x20,
  WASM_SYM_NO_STRIP = 0x80
};
/* Relocation types used by reloc.CODE. */
enum {
  R_WASM_FUNCTION_INDEX_LEB = 0,
  R_WASM_TYPE_INDEX_LEB = 6,
  R_WASM_GLOBAL_INDEX_LEB = 7,
  R_WASM_MEMORY_ADDR_LEB64 = 14,
  R_WASM_TABLE_INDEX_I64 = 18
};
enum { WASM_SYM_DATA = 0x01 };

const char *air_wasm_module_finish_object(AirWasmModule *m, FILE *out) {
  if (!m || !out) return "invalid Wasm object output";

  uint32_t max_sym = 0;
  for (size_t i = 0; i < m->nfuncs; ++i)
    if (m->funcs[i].sym_id > max_sym) max_sym = m->funcs[i].sym_id;
  for (size_t i = 0; i < m->ntargets; ++i) {
    if (!find_function(m, m->targets[i]))
      return "Wasm object output needs every call target defined";
    if (m->targets[i] > max_sym) max_sym = m->targets[i];
  }
  size_t guests = (size_t)max_sym + 1;

  AirWasmModuleType t = {.nparams = 0, .nresults = 0};
  unsigned trap_t = type_add(m, &t);
  t = (AirWasmModuleType){.nparams = 0, .nresults = 1, .ret = AIR_I64};
  unsigned frame_t = type_add(m, &t);
  if (trap_t == UINT32_MAX || frame_t == UINT32_MAX)
    return "Wasm emission: cannot add reserved types";
  unsigned wasi = m->wasi ? 1u : 0u;
  const AirWasmFunction *main_fn = wasi ? find_function_named(m, "main") : NULL;
  if (wasi && !main_fn) return "WASI output requires a defined main function";
  /* proc_exit is a true (i32) -> () import appended after the shared types. */
  unsigned exit_t = (unsigned)m->ntypes;
  if (wasi && m->types[main_fn->type_index].nparams != 0)
    return "WASI output requires main with no parameters";

  uint64_t frame_base = m->data_base + m->data_size + AIR_WASM_FRAME_STRIDE;
  if (frame_base < AIR_WASM_MIN_FRAME_BASE) frame_base = AIR_WASM_MIN_FRAME_BASE;
  frame_base = (frame_base + 4095u) & ~UINT64_C(4095);
  uint64_t needed = frame_base + AIR_WASM_FRAME_STACK;
  uint64_t pages = (needed + 65535u) / 65536u;
  if (pages < 16) pages = 16;

  WBuf type = {0}, imp = {0}, func = {0}, glob = {0}, code = {0}, body = {0};
  WBuf symtab = {0}, relcode = {0};
  unsigned nrelcode = 0;
  const char *error = NULL;

  wb_uleb(&type, m->ntypes + wasi);
  for (size_t i = 0; i < m->ntypes; ++i) {
    const AirWasmModuleType *mt = &m->types[i];
    wb_byte(&type, 0x60);
    wb_uleb(&type, mt->nparams);
    for (unsigned j = 0; j < mt->nparams; ++j) wb_byte(&type, wasm_valtype(mt->params[j]));
    wb_uleb(&type, mt->nresults);
    if (mt->nresults) wb_byte(&type, wasm_valtype(mt->ret));
  }
  if (wasi) { wb_byte(&type, 0x60); wb_uleb(&type, 1); wb_byte(&type, W_I32); wb_uleb(&type, 0); }

  wb_uleb(&imp, 2 + (m->table ? 1u : 0u) + m->nimports + wasi);
  wb_uleb(&imp, 3); wb_write(&imp, "env", 3);
  wb_uleb(&imp, 16); wb_write(&imp, "__linear_memory", 16);
  wb_byte(&imp, 0x02); /* memory */
  wb_byte(&imp, m->memory64 ? 0x04 : 0x00); /* memory64 or memory32 */
  wb_uleb(&imp, pages);
  if (m->table) {
    wb_uleb(&imp, 3); wb_write(&imp, "env", 3);
    wb_uleb(&imp, 25); wb_write(&imp, "__indirect_function_table", 25);
    wb_byte(&imp, 0x01); /* table */
    wb_byte(&imp, W_FUNC_REF); wb_byte(&imp, 0x04); /* table64 */
    wb_uleb(&imp, 1);
  }
  /* The frame arena is the linker-provided stack pointer, shared by all TUs. */
  wb_uleb(&imp, 3); wb_write(&imp, "env", 3);
  wb_uleb(&imp, 15); wb_write(&imp, "__stack_pointer", 15);
  wb_byte(&imp, 0x03); /* global */
  wb_byte(&imp, m->memory64 ? W_I64 : W_I32); wb_byte(&imp, 1);
  for (size_t i = 0; i < m->nimports; ++i) {
    const AirWasmImport *im = &m->imports[i];
    size_t mn = strlen(im->module), nn = strlen(im->name);
    wb_uleb(&imp, mn); wb_write(&imp, im->module, mn);
    wb_uleb(&imp, nn); wb_write(&imp, im->name, nn);
    wb_byte(&imp, 0x00); /* function */
    wb_uleb(&imp, im->type_index);
  }
  if (wasi) {
    wb_uleb(&imp, 22); wb_write(&imp, "wasi_snapshot_preview1", 22);
    wb_uleb(&imp, 9); wb_write(&imp, "proc_exit", 9);
    wb_byte(&imp, 0x00); wb_uleb(&imp, exit_t);
  }

  unsigned func_imports = (unsigned)m->nimports + wasi;
  /* One reserved slot: the frame allocator (index 0 among defined
     functions). A trap stub is added only when the element segment has a
     hole. */
  int hole = 0;
  for (size_t sid = 0; sid < guests; ++sid)
    if (!find_function(m, (uint32_t)sid)) { hole = 1; break; }
  unsigned slots = 1 + (unsigned)guests + (hole ? 1u : 0u);
  unsigned guest_base = func_imports + 1u;
  unsigned defined = slots + wasi;
  wb_uleb(&func, defined);
  for (unsigned j = 0; j < slots; ++j) {
    if (j == 0) wb_uleb(&func, frame_t);
    else if (j - 1 < guests) {
      const AirWasmFunction *fn = find_function(m, j - 1);
      wb_uleb(&func, fn ? fn->type_index : trap_t);
    } else wb_uleb(&func, trap_t); /* hole stub */
  }
  if (wasi) wb_uleb(&func, trap_t); /* _start: () -> () */

  size_t ndata = m->ndata_symbols;
  /* The stack global follows functions, table and data. */
  unsigned data_sym_base = func_imports + defined + (m->table ? 1u : 0u);
  unsigned global_sym = data_sym_base + (unsigned)ndata;

  wb_uleb(&code, defined);
  for (unsigned j = 0; j < slots; ++j) {
    body.len = 0; body.failed = 0;
    unsigned gsites[16], ngsites = 0;
    const AirWasmFunction *gf = (j >= 1 && j - 1 < guests) ? find_function(m, j - 1) : NULL;
    if (gf) {
      wb_write(&body, gf->code, gf->size);
      if (body.failed) { error = "Wasm emission: out of memory"; goto done; }
    } else if (j == 0 && m->need_frame) {
      /* saved = sp; sp -= stride; return saved (the caller restores).
         The frame cell returns an i64 even when memory is 32-bit. */
      wb_uleb(&body, 1); wb_uleb(&body, 1); wb_byte(&body, W_I64);
      frame_global(&body, 0x23, NULL, NULL, 0);   /* global.get 0 */
      if (!m->memory64) wb_byte(&body, 0xad);     /* i64.extend_i32_u */
      wb_byte(&body, 0x21); wb_uleb(&body, 0);    /* local.set 0 */
      wb_byte(&body, 0x20); wb_uleb(&body, 0);    /* local.get 0 */
      wb_byte(&body, 0x42); wb_sleb(&body, AIR_WASM_FRAME_STRIDE); wb_byte(&body, 0x7d);
      if (!m->memory64) wb_byte(&body, 0xa7);     /* i32.wrap_i64 */
      frame_global(&body, 0x24, gsites, &ngsites, 16); /* global.set 0 */
      wb_byte(&body, 0x20); wb_uleb(&body, 0);    /* local.get 0 */
      wb_byte(&body, W_END);
    } else trap_body(&body);
    if (body.failed) { error = "Wasm emission: out of memory"; goto done; }
    wb_uleb(&code, body.len);
    unsigned base = (unsigned)code.len;
    wb_write(&code, body.data, body.len);
    for (unsigned r = 0; r < ngsites; ++r) {
      wb_byte(&relcode, R_WASM_GLOBAL_INDEX_LEB);
      wb_uleb(&relcode, base + gsites[r]);
      wb_uleb(&relcode, global_sym);
      nrelcode++;
    }
    for (unsigned r = 0; gf && r < gf->nrelocs; ++r) {
      const AirReloc *rel = &gf->relocs[r];
      if (rel->kind == AIR_RELOC_WASM_FUNC) {
        wb_byte(&relcode, R_WASM_FUNCTION_INDEX_LEB);
        wb_uleb(&relcode, base + rel->site);
        wb_uleb(&relcode, rel->id); /* already a symbol index */
        nrelcode++;
      } else if (rel->kind == AIR_RELOC_WASM_MEMADDR) {
        wb_byte(&relcode, R_WASM_MEMORY_ADDR_LEB64);
        wb_uleb(&relcode, base + rel->site);
        wb_uleb(&relcode, data_sym_base + rel->id);
        wb_sleb(&relcode, rel->addend);
        nrelcode++;
      } else if (rel->kind == AIR_RELOC_WASM_TABLE) {
        wb_byte(&relcode, R_WASM_TABLE_INDEX_I64);
        wb_uleb(&relcode, base + rel->site);
        wb_uleb(&relcode, rel->id); /* symbol index of the function */
        nrelcode++;
      } else if (rel->kind == AIR_RELOC_WASM_TYPE) {
        wb_byte(&relcode, R_WASM_TYPE_INDEX_LEB);
        wb_uleb(&relcode, base + rel->site);
        wb_uleb(&relcode, rel->id); /* type index */
        nrelcode++;
      }
    }
  }
  if (wasi) {
    /* _start: call main, then proc_exit(result). */
    body.len = 0; body.failed = 0;
    wb_uleb(&body, 0);
    wb_byte(&body, 0x10);
    unsigned site1 = (unsigned)body.len;
    for (unsigned i = 0; i < 4; i++) wb_byte(&body, 0x80);
    wb_byte(&body, 0x00); /* padded main index, patched by reloc */
    const AirWasmModuleType *mt = &m->types[main_fn->type_index];
    if (mt->nresults == 1 && wasm_valtype(mt->ret) == W_I64) wb_byte(&body, 0xa7);
    else if (!(mt->nresults == 1 && wasm_valtype(mt->ret) == W_I32)) {
      error = "WASI _start requires main to return i32 or i64"; goto done;
    }
    wb_byte(&body, 0x10);
    unsigned site2 = (unsigned)body.len;
    for (unsigned i = 0; i < 4; i++) wb_byte(&body, 0x80);
    wb_byte(&body, 0x00);
    wb_byte(&body, W_END);
    if (body.failed) { error = "Wasm emission: out of memory"; goto done; }
    wb_uleb(&code, body.len);
    unsigned base = (unsigned)code.len;
    wb_write(&code, body.data, body.len);
    wb_byte(&relcode, R_WASM_FUNCTION_INDEX_LEB);
    wb_uleb(&relcode, base + site1);
    wb_uleb(&relcode, guest_base + main_fn->sym_id);
    nrelcode++;
    wb_byte(&relcode, R_WASM_FUNCTION_INDEX_LEB);
    wb_uleb(&relcode, base + site2);
    wb_uleb(&relcode, (unsigned)m->nimports); /* proc_exit import index */
    nrelcode++;
  }

  /* Symbol table: function imports, one function symbol per function slot,
     then the stack global. */
  wb_uleb(&symtab, func_imports + defined + (m->table?1u:0u) + (unsigned)ndata + 1);
  for (size_t i = 0; i < m->nimports; ++i) {
    wb_byte(&symtab, WASM_SYM_FUNCTION);
    wb_uleb(&symtab, 0x10); /* undefined: resolved by the linker */
    wb_uleb(&symtab, (unsigned)i);
  }
  if (wasi) {
    wb_byte(&symtab, WASM_SYM_FUNCTION);
    wb_uleb(&symtab, 0x10);
    wb_uleb(&symtab, (unsigned)m->nimports);
  }
  for (unsigned j = 0; j < slots; ++j) {
    const AirWasmFunction *fn = (j >= 1 && j - 1 < guests)
        ? find_function(m, j - 1) : NULL;
    char stub[32];
    snprintf(stub, sizeof stub, "__air_stub_%u", j);
    const char *name = j == 0 ? "__air_frame_cell" : fn ? fn->name : stub;
    wb_byte(&symtab, WASM_SYM_FUNCTION);
    /* Internal C functions and synthesized helpers stay local so equal
       static names in different TUs do not collide; only external-linkage
       functions are exported. */
    unsigned flags = fn ? (fn->exported ? WASM_SYM_EXPORTED : 0x2) : 0x2;
    if (j == 0) flags |= WASM_SYM_NO_STRIP;
    wb_uleb(&symtab, flags);
    wb_uleb(&symtab, func_imports + j);
    size_t n = strlen(name);
    wb_uleb(&symtab, n);
    wb_write(&symtab, name, n);
  }
  if (wasi) {
    wb_byte(&symtab, WASM_SYM_FUNCTION);
    wb_uleb(&symtab, WASM_SYM_EXPORTED);
    wb_uleb(&symtab, func_imports + defined - 1);
    wb_uleb(&symtab, 6); wb_write(&symtab, "_start", 6);
  }
  if (m->table) {
    wb_byte(&symtab, 0x05); /* table */
    wb_uleb(&symtab, 0x90); /* undefined | no-strip */
    wb_uleb(&symtab, 0);
  }
  for (size_t i = 0; i < ndata; ++i) {
    const AirWasmDataSymbol *d = &m->data_symbols[i];
    wb_byte(&symtab, WASM_SYM_DATA);
    wb_uleb(&symtab, d->defined ? 0 : 0x10); /* undefined resolves across objects */
    size_t n = strlen(d->name);
    wb_uleb(&symtab, n); wb_write(&symtab, d->name, n);
    if (d->defined) {
      wb_uleb(&symtab, 0);        /* segment index */
      wb_uleb(&symtab, d->offset);
      wb_uleb(&symtab, d->size);
    }
  }
  wb_byte(&symtab, WASM_SYM_GLOBAL);
  wb_uleb(&symtab, 0x10); /* undefined: resolved by the linker */
  wb_uleb(&symtab, 0);

  {
    WBuf final = {0}, linking = {0}, payload = {0}, rel = {0};
    wb_write(&final, "\0asm\1\0\0\0", 8);
    wb_section(&final, 1, &type);
    wb_section(&final, 2, &imp);
    wb_section(&final, 3, &func);
    if (m->table) {
      WBuf elem = {0};
      wb_uleb(&elem, 1);
      wb_uleb(&elem, 0); /* active, table 0 */
      /* Table64 offset expression; the linker replaces the placeholder. */
      wb_byte(&elem, 0x42); wb_sleb(&elem, 0); wb_byte(&elem, W_END);
      wb_uleb(&elem, m->ntable_funcs);
      for (size_t i = 0; i < m->ntable_funcs; ++i)
        wb_uleb(&elem, m->table_funcs[i]);
      wb_section(&final, 9, &elem);
      wb_dispose(&elem);
    }
    if (m->data_size) {
      WBuf datacount = {0};
      wb_uleb(&datacount, 1);
      wb_section(&final, 12, &datacount);
      wb_dispose(&datacount);
    }
    wb_section(&final, 10, &code);
    WBuf data = {0};
    unsigned data_index = 0;
    if (m->data_size) {
      wb_uleb(&data, 1);
      wb_uleb(&data, 0);           /* active, memory 0 */
      wb_byte(&data, 0x41); wb_sleb(&data, 0); wb_byte(&data, W_END); /* i32 placeholder */
      wb_uleb(&data, m->data_size);
      data_index = (unsigned)data.len; /* first data byte within the section */
      wb_write(&data, m->data, m->data_size);
      wb_section(&final, 11, &data);
    }

    /* Custom "linking" section, version 2, with the symbol table. */
    wb_byte(&linking, 2); /* version, u32 LEB */
    wb_byte(&linking, 8); /* WASM_SYMBOL_TABLE */
    wb_uleb(&linking, symtab.len);
    wb_write(&linking, symtab.data, symtab.len);
    if (m->data_size) {
      WBuf seg = {0};
      wb_uleb(&seg, 1);
      wb_uleb(&seg, 5); wb_write(&seg, ".data", 5);
      wb_uleb(&seg, 3); /* 8-byte alignment */
      wb_uleb(&seg, 0);
      wb_byte(&linking, 5); /* WASM_SEGMENT_INFO */
      wb_uleb(&linking, seg.len);
      wb_write(&linking, seg.data, seg.len);
      wb_dispose(&seg);
    }
    wb_uleb(&payload, 7); wb_write(&payload, "linking", 7);
    wb_write(&payload, linking.data, linking.len);
    wb_section(&final, 0, &payload);

    /* Custom "reloc.CODE" section: target section index, count, entries. */
    payload.len = 0;
    /* code section index: type, import, function (, datacount) */ 
    wb_uleb(&rel, 3 + (m->table ? 1 : 0) + (m->data_size ? 1 : 0));
    wb_uleb(&rel, nrelcode);
    wb_write(&rel, relcode.data, relcode.len);
    wb_uleb(&payload, 10); wb_write(&payload, "reloc.CODE", 10);
    wb_write(&payload, rel.data, rel.len);
    wb_section(&final, 0, &payload);

    if (ndata && m->ndata_relocs) {
      WBuf dread = {0};
      payload.len = 0;
      wb_uleb(&dread, 5); /* data section index: type, import, function, datacount, code, data */
      wb_uleb(&dread, m->ndata_relocs);
      for (size_t i = 0; i < m->ndata_relocs; ++i) {
        const AirWasmDataReloc *dr = &m->data_relocs[i];
        wb_byte(&dread, dr->width == 8 ? 16 : 5); /* MEMORY_ADDR_I64 / I32 */
        wb_uleb(&dread, data_index + dr->offset);
        wb_uleb(&dread, func_imports + defined + dr->target);
        wb_sleb(&dread, dr->addend);
      }
      wb_uleb(&payload, 10); wb_write(&payload, "reloc.DATA", 10);
      wb_write(&payload, dread.data, dread.len);
      wb_section(&final, 0, &payload);
      wb_dispose(&dread);
    }
    wb_dispose(&data);

    if (final.failed) error = "Wasm emission: out of memory";
    else if (fwrite(final.data, 1, final.len, out) != final.len)
      error = "Wasm emission: write failed";
    wb_dispose(&linking); wb_dispose(&payload); wb_dispose(&rel); wb_dispose(&final);
  }
done:
  wb_dispose(&type); wb_dispose(&imp); wb_dispose(&func); wb_dispose(&glob);
  wb_dispose(&code); wb_dispose(&body); wb_dispose(&symtab); wb_dispose(&relcode);
  return error;
}
