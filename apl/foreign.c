/* Explicit, scalar-only native binding. No ABI declarations are guessed or vendored. */
#include "foreign.h"
#ifndef AIR_APL_ENABLE_FFI
static AplStatus unavailable(AplCtx *ctx) {
  return apl_set_err(ctx, APL_ERR_UNSUPPORTED,
                     "FFI unavailable: build on POSIX with AIR_APL_ENABLE_FFI=ON and libffi");
}
AplStatus apl_foreign_bind(AplCtx *ctx, const char *a, const char *p, const char *s, const char *t) {
  (void)a; (void)p; (void)s; (void)t; return unavailable(ctx);
}
AplStatus apl_foreign_call(AplCtx *ctx, const AplArray *a, const AplArray *y, AplArray *out) {
  (void)a; (void)y; (void)out; return unavailable(ctx);
}
void apl_foreign_dispose(AplCtx *ctx) { (void)ctx; }
#else
#include <dlfcn.h>
#include <ffi.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

enum { MAX_ARGS = 16, ALIAS_CAP = 64, MAX_BINDINGS = 64 };
typedef enum { T_VOID, T_I32, T_I64, T_F64 } ScalarType;
typedef struct AplForeignBinding {
  struct AplForeignBinding *next;
  char alias[ALIAS_CAP];
  void *lib;
  void (*fn)(void);
  ffi_cif cif;
  ScalarType result, arg[MAX_ARGS];
  unsigned argc;
  ffi_type *types[MAX_ARGS]; /* libffi retains the type array: never move this binding */
} Binding;

static bool letter(unsigned c) { return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '_'; }
static bool ident(const char *s, size_t limit) {
  if (!s || !letter((unsigned char)s[0])) return false;
  size_t i = 1;
  while (s[i] && i < limit) {
    unsigned c = (unsigned char)s[i++];
    if (!letter(c) && !(c >= '0' && c <= '9')) return false;
  }
  return i < limit;
}
static bool read_type(const char **at, ScalarType *type) {
  const char *p = *at;
  static const char *const names[] = {"void", "i32", "i64", "f64"};
  for (size_t i = 0; i < sizeof names / sizeof names[0]; i++) {
    size_t n = strlen(names[i]);
    if (!strncmp(p, names[i], n)) { *type = (ScalarType)i; *at += n; return true; }
  }
  return false;
}
static ffi_type *abi_type(ScalarType t) {
  switch(t) { case T_VOID: return &ffi_type_void; case T_I32: return &ffi_type_sint32;
              case T_I64: return &ffi_type_sint64; default: return &ffi_type_double; }
}
static bool signature(Binding *b, const char *p) {
  if (!p || !read_type(&p, &b->result) || *p++ != '(') return false;
  if (*p != ')') for (;;) {
    ScalarType t;
    if (b->argc == MAX_ARGS || !read_type(&p, &t) || t == T_VOID) return false;
    b->arg[b->argc] = t; b->types[b->argc++] = abi_type(t);
    if (*p != ',') break;
    p++;
  }
  return *p == ')' && !p[1];
}
AplStatus apl_foreign_bind(AplCtx *ctx, const char *alias, const char *path,
                           const char *symbol, const char *sig) {
  if (!ident(alias, ALIAS_CAP) || !ident(symbol, 128))
    return apl_set_err(ctx, APL_ERR_DOMAIN, "DOMAIN ERROR: FFI alias/symbol must be bounded ASCII identifiers");
  if (!path || path[0] != '/' || path[1] == '/')
    return apl_set_err(ctx, APL_ERR_DOMAIN, "DOMAIN ERROR: FFI requires an absolute local library path");
  unsigned nb = 0;
  for (Binding *it = ctx->foreign; it; it = it->next, nb++)
    if (!strcmp(alias, it->alias)) return apl_set_err(ctx, APL_ERR_VALUE, "VALUE ERROR: duplicate FFI alias '%s'", alias);
  if (nb >= MAX_BINDINGS) return apl_set_err(ctx, APL_ERR_LIMIT, "LIMIT ERROR: too many FFI bindings");
  Binding *b = calloc(1, sizeof *b);
  if (!b) return apl_set_err(ctx, APL_ERR_OOM, "WS FULL: FFI binding");
  if (!signature(b, sig) || ffi_prep_cif(&b->cif, FFI_DEFAULT_ABI, b->argc, abi_type(b->result), b->types) != FFI_OK) {
    free(b); return apl_set_err(ctx, APL_ERR_DOMAIN, "DOMAIN ERROR: invalid FFI signature (i32, i64, f64; void result only; max 16 arguments)");
  }
  struct stat st;
  if (stat(path, &st) || !S_ISREG(st.st_mode)) {
    free(b); return apl_set_err(ctx, APL_ERR_VALUE, "VALUE ERROR: FFI library is not a regular file: %.120s", path);
  }
  b->lib = dlopen(path, RTLD_NOW | RTLD_LOCAL);
  if (!b->lib) { free(b); return apl_set_err(ctx, APL_ERR_VALUE, "VALUE ERROR: FFI load failed: %.160s", dlerror()); }
  dlerror();
  b->fn = FFI_FN(dlsym(b->lib, symbol));
  const char *e = dlerror();
  if (e || !b->fn) {
    AplStatus status = apl_set_err(ctx, APL_ERR_VALUE, "VALUE ERROR: FFI symbol '%.80s' not found: %.110s", symbol, e ? e : "null address");
    dlclose(b->lib); free(b); return status;
  }
  strcpy(b->alias, alias); b->next = ctx->foreign; ctx->foreign = b;
  return APL_OK;
}
void apl_foreign_dispose(AplCtx *ctx) {
  while (ctx->foreign) { Binding *b = ctx->foreign; ctx->foreign = b->next; dlclose(b->lib); free(b); }
}

/* libffi requires promoted word-sized result storage for small signed returns.
 * Argument cells, conversely, must have exactly the declared type. */
typedef union { int32_t i32; int64_t i64; double f64; ffi_sarg word; } Cell;
static bool convert(const AplArray *a, int64_t off, ScalarType t, Cell *dst) {
  int64_t i = 0; double d = 0.0;
  if (a->elem == APL_F64) {
    d = apl_read_f64_at(a, off);
    if (!isfinite(d)) return false;
    if (t != T_F64) {
      if (trunc(d) != d || d < -0x1p63 || d >= 0x1p63) return false;
      i = (int64_t)d;
    }
  } else if (IS_INT(a->elem)) {
    i = apl_read_i64_at(a, off);
    if (t == T_F64) { d = (double)i; if (d >= 0x1p63 || (int64_t)d != i) return false; }
  } else return false;
  if (t == T_F64) dst->f64 = d;
  else if (t == T_I64) dst->i64 = i;
  else { if (i < INT32_MIN || i > INT32_MAX) return false; dst->i32 = (int32_t)i; }
  return true;
}
AplStatus apl_foreign_call(AplCtx *ctx, const AplArray *alias, const AplArray *args, AplArray *out) {
  char name[ALIAS_CAP];
  if (alias->elem != APL_CHAR || alias->rank > 1 || !alias->count || alias->count >= sizeof name)
    return apl_set_err(ctx, APL_ERR_DOMAIN, "DOMAIN ERROR: FFI alias must be a nonempty ASCII character scalar/vector");
  for (size_t i = 0; i < alias->count; i++) {
    uint32_t c = AT_CHAR(alias, APL_OFF(alias, i));
    if (c == 0 || c >= 128) return apl_set_err(ctx, APL_ERR_DOMAIN, "DOMAIN ERROR: invalid FFI alias");
    name[i] = (char)c;
  }
  name[alias->count] = 0;
  if (!ident(name, sizeof name)) return apl_set_err(ctx, APL_ERR_DOMAIN, "DOMAIN ERROR: invalid FFI alias");
  Binding *b = ctx->foreign;
  while (b && strcmp(name, b->alias)) b = b->next;
  if (!b) return apl_set_err(ctx, APL_ERR_VALUE, "VALUE ERROR: no startup FFI binding '%s'", name);
  if (args->rank > 1) return apl_set_err(ctx, APL_ERR_RANK, "RANK ERROR: FFI arguments must be a scalar/vector");
  if (args->count != b->argc) return apl_set_err(ctx, APL_ERR_LENGTH, "LENGTH ERROR: FFI '%s' expects %u arguments", name, b->argc);
  Cell vals[MAX_ARGS], result;
  void *av[MAX_ARGS];
  for (unsigned j = 0; j < b->argc; j++) {
    const AplArray *item = args;
    int64_t off = APL_OFF(args, j);
    if (args->elem == APL_BOX) {
      item = &AT_BOX(args, off); off = item->origin;
      if (item->rank || item->count != 1) return apl_set_err(ctx, APL_ERR_RANK, "RANK ERROR: FFI arg %u is not a scalar", j+1);
    }
    if (!convert(item, off, b->arg[j], &vals[j]))
      return apl_set_err(ctx, APL_ERR_DOMAIN, "DOMAIN ERROR: FFI '%s' arg %u is not exactly representable in its declared type", name, j+1);
    av[j] = &vals[j];
  }
  ffi_call(&b->cif, b->fn, &result, av);
  if (b->result == T_VOID) { const uint64_t ext[] = {0}; return apl_alloc(ctx, APL_I64, 1, ext, out); }
  if (b->result == T_F64) {
    if (!isfinite(result.f64)) return apl_set_err(ctx, APL_ERR_DOMAIN, "DOMAIN ERROR: nonfinite FFI result");
    return apl_scalar_f64(ctx, result.f64, out);
  }
  if (b->result == T_I32) return apl_scalar_i64(ctx, (int32_t)result.word, out);
  return apl_scalar_i64(ctx, sizeof(int64_t) < sizeof(ffi_sarg) ? (int64_t)result.word : result.i64, out);
}
#endif
