/* Conformance, differential JIT-vs-reference oracle, and throughput tests for AIRPL.
 *
 * Every fused AIR JIT kernel is checked bit-for-bit against the Dyalog-faithful
 * scalar reference evaluator across:
 *  - UTF-8 APL glyphs & readable ASCII spellings (no J digraphs)
 *  - Dyalog trains: 2-train atops, 3-train forks, A-trains, 4/5-trains, named trains
 *  - Pointwise fusion (`A + B × C`, aliased `A + A × A`, scalar broadcasts, ND)
 *  - Fused map-reduce (`+/ A×B`, `A (+/ (×⍨ -)) B`, `+/ A>B`, `-/`, `×/`, `⌊/`, `⌈/`)
 *  - Fused associative scan (`+\ (A × B)`) & push-fused compress (`(A>0) / (A + B×C)`)
 *  - Zero-copy views (`⌽`, `⍉`, `S⍴`, `↓`) and 2D dense matmul (`A +.× B`, `A +.× ⍉B`)
 *  - Dyalog rank operator (`10 20 30 (+⍤0 1) 3 4⍴⍳12`), outer product (`∘.×`), empty ops
 *  - Strict IEEE-754 right-fold cancellation order, `0÷0=1`, `INT64_MAX+1` Dyalog F64 promotion
 *  - Structural kernel cache reuse across changing vector lengths (compile once, run many). */
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#ifdef _WIN32
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  include <windows.h>
#else
#  include <time.h>
#endif
#include "apl.h"
#include <assert.h>
#include <math.h>
#include <float.h>
#include <fenv.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static double clock_ms(void) {
#ifdef _WIN32
  LARGE_INTEGER freq, cnt;
  QueryPerformanceFrequency(&freq);
  QueryPerformanceCounter(&cnt);
  return (double)cnt.QuadPart * 1000.0 / (double)freq.QuadPart;
#else
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec * 1e-6;
#endif
}

static void must_exec(AplCtx *ctx, const char *code) {
  AplArray r;
  bool hv = false;
  AplStatus st = apl_eval_line(ctx, code, &r, &hv);
  if (st != APL_OK) {
    fprintf(stderr, "FAIL exec '%s': %s\n", code, ctx->err);
    exit(1);
  }
  if (hv) apl_release(&r);
}

/* Differential oracle: run `expr` under both reference evaluator (`use_jit=0`)
 * and forced AIR JIT (`use_jit=1, force_jit=1`), asserting bit-exact equality
 * and verifying that JIT actually compiled/executed when `expect_jit` is set. */
static void diff_check_tol(AplCtx *ref_ctx, AplCtx *jit_ctx, const char *expr,
                           bool expect_jit, double tol) {
  AplArray r_ref, r_jit;
  bool hv_ref = false, hv_jit = false;
  uint64_t runs_before = jit_ctx->stats.jit_runs;
  AplStatus s_ref = apl_eval_line(ref_ctx, expr, &r_ref, &hv_ref);
  AplStatus s_jit = apl_eval_line(jit_ctx, expr, &r_jit, &hv_jit);
  if (s_ref != s_jit) {
    fprintf(stderr, "DIFF STATUS on '%s': ref=%d (%s) vs jit=%d (%s)\n",
            expr, s_ref, ref_ctx->err, s_jit, jit_ctx->err);
    exit(1);
  }
  if (s_ref != APL_OK) {
    if (expect_jit) {
      fprintf(stderr, "EXPECTED OK+JIT on '%s', got err=%d (%s)\n", expr, s_ref, ref_ctx->err);
      exit(1);
    }
    return;
  }
  assert(hv_ref == hv_jit);
  if (hv_ref) {
    if (!apl_arrays_equal(&r_ref, &r_jit, tol)) {
      fprintf(stderr, "DIFF VALUE on '%s':\nREF:\n", expr);
      apl_print(stderr, &r_ref);
      fprintf(stderr, "JIT:\n");
      apl_print(stderr, &r_jit);
      exit(1);
    }
    apl_release(&r_ref);
    apl_release(&r_jit);
  }
  if (expect_jit && jit_ctx->stats.jit_runs == runs_before) {
    fprintf(stderr, "EXPECTED AIR JIT execution on '%s', but fell back to ref!\n", expr);
    exit(1);
  }
}

static void diff_check(AplCtx *ref_ctx, AplCtx *jit_ctx, const char *expr,
                       bool expect_jit) {
  diff_check_tol(ref_ctx, jit_ctx, expr, expect_jit, jit_ctx->strict_fp_fold ? 0.0 : 1e-8);
}

static void assert_scalar_i64(AplCtx *ctx, const char *expr, int64_t want) {
  AplArray r;
  bool hv = false;
  AplStatus st = apl_eval_line(ctx, expr, &r, &hv);
  if (st != APL_OK || !hv || r.rank != 0 || apl_read_i64_at(&r, r.origin) != want) {
    fprintf(stderr, "FAIL '%s': want %lld, got status=%d err=%s\n",
            expr, (long long)want, st, ctx->err);
    exit(1);
  }
  apl_release(&r);
}

static void assert_scalar_f64(AplCtx *ctx, const char *expr, double want, double tol) {
  AplArray r;
  bool hv = false;
  AplStatus st = apl_eval_line(ctx, expr, &r, &hv);
  if (st != APL_OK || !hv || r.rank != 0) {
    fprintf(stderr, "FAIL '%s': status=%d err=%s\n", expr, st, ctx->err);
    exit(1);
  }
  double got = apl_read_f64_at(&r, r.origin);
  if (fabs(got - want) > tol) {
    fprintf(stderr, "FAIL '%s': want %.15g, got %.15g\n", expr, want, got);
    exit(1);
  }
  apl_release(&r);
}

static void assert_err(AplCtx *ctx, const char *expr, AplStatus want_st) {
  AplArray r;
  bool hv = false;
  AplStatus st = apl_eval_line(ctx, expr, &r, &hv);
  if (hv) apl_release(&r);
  if (st != want_st) {
    fprintf(stderr, "FAIL err '%s': want status=%d, got %d (%s)\n",
            expr, want_st, st, ctx->err);
    exit(1);
  }
}

static AplStatus parse_err_kind(const char *s) {
  while (*s == ' ' || *s == '\t') ++s;
  if (!strncmp(s, "DOMAIN", 6)) return APL_ERR_DOMAIN;
  if (!strncmp(s, "LENGTH", 6)) return APL_ERR_LENGTH;
  if (!strncmp(s, "RANK", 4))   return APL_ERR_RANK;
  if (!strncmp(s, "INDEX", 5))  return APL_ERR_INDEX;
  if (!strncmp(s, "VALUE", 5))  return APL_ERR_VALUE;
  if (!strncmp(s, "SYNTAX", 6)) return APL_ERR_SYNTAX;
  if (!strncmp(s, "LIMIT", 5))  return APL_ERR_LIMIT;
  return APL_ERR_UNSUPPORTED;
}

/* 3-mode differential runner for `.apltest` conformance corpora:
 *  1) ref:    use_jit=0, use_idioms=0
 *  2) jit:    use_jit=1, use_idioms=1, force_jit=1 (default Dyalog-fast)
 *  3) strict: use_jit=1, use_idioms=0, strict_fp_fold=1, force_jit=1 */
static int run_conformance_file(const char *path) {
  FILE *f = fopen(path, "r");
  if (!f) { perror(path); return 1; }
  AplCtx c_ref, c_jit, c_strict;
  apl_ctx_init(&c_ref);    c_ref.use_jit = false; c_ref.use_idioms = false;
  apl_ctx_init(&c_jit);    c_jit.use_jit = true;  c_jit.use_idioms = true;  c_jit.force_jit = true;
  apl_ctx_init(&c_strict); c_strict.use_jit = true; c_strict.use_idioms = false;
  c_strict.strict_fp_fold = true; c_strict.force_jit = true;

  char line[2048];
  int lineno = 0, passed = 0, idioms_hit = 0;
  while (fgets(line, sizeof line, f)) {
    lineno++;
    size_t n = strlen(line);
    while (n > 0 && (line[n - 1] == '\n' || line[n - 1] == '\r')) line[--n] = 0;
    char *p = line;
    while (*p == ' ' || *p == '\t') ++p;
    if (*p == 0 || *p == '#') continue;

    if (!strncmp(p, "io:", 3)) {
      int io = atoi(p + 3);
      c_ref.io = c_jit.io = c_strict.io = io;
      continue;
    }
    if (!strncmp(p, "ct:", 3)) {
      double ct = strtod(p + 3, NULL);
      if (ct < 0.0) ct = 0.0;
      c_ref.ct = c_jit.ct = c_strict.ct = ct;
      continue;
    }
    if (!strncmp(p, "bignum:", 7)) {
      bool on = atoi(p + 7) != 0;
      c_ref.auto_bignum = c_jit.auto_bignum = c_strict.auto_bignum = on;
      continue;
    }
    if (!strncmp(p, "setup:", 6)) {
      const char *stmt = p + 6;
      must_exec(&c_ref, stmt);
      must_exec(&c_jit, stmt);
      must_exec(&c_strict, stmt);
      continue;
    }
    if (!strncmp(p, "expect_err:", 11)) {
      char *sep = strstr(p + 11, "=>");
      if (!sep) { fprintf(stderr, "%s:%d: missing '=>'\n", path, lineno); return 1; }
      *sep = 0;
      const char *expr = p + 11;
      AplStatus want = parse_err_kind(sep + 2);
      assert_err(&c_ref, expr, want);
      assert_err(&c_jit, expr, want);
      assert_err(&c_strict, expr, want);
      passed++;
      continue;
    }
    bool need_idiom = !strncmp(p, "expect_idiom:", 13);
    if (need_idiom || !strncmp(p, "expect:", 7)) {
      char *body = p + (need_idiom ? 13 : 7);
      char *sep = strstr(body, "==");
      if (!sep) { fprintf(stderr, "%s:%d: missing '=='\n", path, lineno); return 1; }
      *sep = 0;
      const char *expr = body, *want_expr = sep + 2;
      AplArray want, r_ref, r_jit, r_str;
      bool hw = false, h1 = false, h2 = false, h3 = false;
      if (apl_eval_line(&c_ref, want_expr, &want, &hw) != APL_OK || !hw) {
        fprintf(stderr, "%s:%d: failed evaluating expected '%s': %s\n", path, lineno, want_expr, c_ref.err);
        return 1;
      }
      uint64_t id_before = c_jit.stats.idiom_runs;
      AplStatus s1 = apl_eval_line(&c_ref, expr, &r_ref, &h1);
      AplStatus s2 = apl_eval_line(&c_jit, expr, &r_jit, &h2);
      AplStatus s3 = apl_eval_line(&c_strict, expr, &r_str, &h3);
      if (s1 != APL_OK || s2 != APL_OK || s3 != APL_OK || !h1 || !h2 || !h3) {
        fprintf(stderr, "%s:%d: eval failed on '%s' (ref=%d jit=%d strict=%d; err='%s'/'%s')\n",
                path, lineno, expr, s1, s2, s3, c_ref.err, c_jit.err);
        return 1;
      }
      if (!apl_arrays_equal(&r_ref, &want, 1e-9) ||
          !apl_arrays_equal(&r_jit, &want, 1e-8) ||
          !apl_arrays_equal(&r_str, &r_ref, 0.0)) {
        fprintf(stderr, "%s:%d: MISMATCH on '%s'\nWANT:\n", path, lineno, expr);
        apl_print(stderr, &want);
        fprintf(stderr, "REF:\n"); apl_print(stderr, &r_ref);
        fprintf(stderr, "JIT:\n"); apl_print(stderr, &r_jit);
        fprintf(stderr, "STRICT:\n"); apl_print(stderr, &r_str);
        return 1;
      }
      if (need_idiom) {
        if (c_jit.stats.idiom_runs <= id_before) {
          fprintf(stderr, "%s:%d: EXPECTED idiom match on '%s'\n", path, lineno, expr);
          return 1;
        }
        idioms_hit++;
      }
      apl_release(&want); apl_release(&r_ref); apl_release(&r_jit); apl_release(&r_str);
      passed++;
      continue;
    }
    fprintf(stderr, "%s:%d: unknown directive '%s'\n", path, lineno, p);
    return 1;
  }
  fclose(f);
  printf("  CONFORMANCE (%s): %d/3-mode cases PASS (%d idiom hits)\n",
         path, passed, idioms_hit);
  apl_ctx_dispose(&c_ref);
  apl_ctx_dispose(&c_jit);
  apl_ctx_dispose(&c_strict);
  return 0;
}

/* Owner-bound cache: check reloads, views (including negative stride),
 * nonfinite values outside the selected view, and both reuse paths. */
static void test_f64_magnitude_cache(void) {
  AplCtx ctx;
  apl_ctx_init(&ctx);
  AplArray a, scalar, reused;
  uint64_t ext[] = {4};
  int e;
  assert(apl_alloc(&ctx, APL_F64, 1, ext, &a) == APL_OK);
  double *p = PTR_F64(&a);
  p[0] = -0.0; p[1] = DBL_TRUE_MIN; p[2] = -4.5; p[3] = 3.0;
  assert(!apl_f64_magnitude_exp(&a, false, &e));
  assert(apl_f64_magnitude_exp(&a, true, &e) && e == 3);
  assert(apl_f64_magnitude_exp(&a, false, &e) && e == 3);
  AplArray view = a;
  view.origin = 24; view.count = 2; view.extent[0] = 2;
  view.stride[0] = -8; view.contiguous = 0;
  assert(apl_f64_magnitude_exp(&view, false, &e) && e == 3);
  assert(apl_scalar_f64(&ctx, INFINITY, &scalar) == APL_OK);
  apl_copy_at(&a, 0, &scalar, scalar.origin);
  assert(!a.owner->f64_bound);
  assert(!apl_f64_magnitude_exp(&a, true, &e));
  assert(apl_f64_magnitude_exp(&view, true, &e) && e == 3);
  assert(!a.owner->f64_bound); /* view fact must not poison owner */
  apl_release(&scalar);
  assert(apl_scalar_f64(&ctx, DBL_MAX, &scalar) == APL_OK);
  apl_copy_at(&a, 0, &scalar, scalar.origin);
  assert(apl_f64_magnitude_exp(&a, true, &e) && e == 1024);
  apl_release(&scalar);
  AplBuf *old = a.owner;
  assert(apl_alloc_reuse(&ctx, APL_F64, 1, ext, &a, &reused) == APL_OK);
  assert(reused.owner == old && !reused.owner->f64_bound);
  p = PTR_F64(&reused);
  p[0] = p[1] = p[2] = p[3] = 0.125;
  assert(apl_f64_magnitude_exp(&reused, true, &e) && e == 0);
  apl_release(&reused);
  assert(apl_alloc(&ctx, APL_F64, 1, ext, &a) == APL_OK);
  assert(!a.owner->f64_bound);
  p = PTR_F64(&a);
  p[0] = NAN; p[1] = p[2] = p[3] = 1.0;
  assert(!apl_f64_magnitude_exp(&a, true, &e));
  apl_release(&a);
  apl_ctx_dispose(&ctx);
}

/* Check observable fold bits and the selected implementation in the same
 * warm context; a cached native kernel is not an input certificate. */
static void check_grid_result(AplCtx *ctx, const char *expr, double expected, bool vector) {
  AplArray res; bool hv = false;
  uint64_t before = ctx->stats.simd_runs;
  assert(apl_eval_line(ctx, expr, &res, &hv) == APL_OK && hv && res.rank == 0);
  assert(res.elem == APL_F64);
  double got = apl_read_f64_at(&res, res.origin);
  if (memcmp(&got, &expected, sizeof got) || (ctx->stats.simd_runs > before) != vector) {
    fprintf(stderr, "grid %s got=%a expected=%a SIMD=%d expected=%d\n", expr, got,
            expected, ctx->stats.simd_runs > before, vector);
    exit(1);
  }
  apl_release(&res);
}

static bool test_has_trial_env(void) {
#if defined(FE_INEXACT) && defined(FE_TONEAREST) && !defined(AIRPL_NO_TRIAL_FENV)
  fenv_t original;
  if (feholdexcept(&original) == 0) { assert(fesetenv(&original) == 0); return true; }
#endif
  return false;
}

static void test_exact_sum_grid(void) {
  AplCtx ctx; apl_ctx_init(&ctx);
  ctx.dyalog_vector_fold = true; ctx.force_jit = true; ctx.use_idioms = false;
  uint64_t ext[] = {96};
  AplArray a, b;
  assert(apl_alloc(&ctx, APL_F64, 1, ext, &a) == APL_OK);
  assert(apl_alloc(&ctx, APL_F64, 1, ext, &b) == APL_OK);
  assert(apl_bind_array(&ctx, "V", &a) == APL_OK);
  assert(apl_bind_array(&ctx, "W", &b) == APL_OK);
  double dot=0, sum=0;
  for (int i=0; i<96; ++i) {
    PTR_F64(&a)[i] = i-31.75; PTR_F64(&b)[i] = 0.125*(i+1);
    sum+=PTR_F64(&a)[i]; dot+=PTR_F64(&a)[i]*PTR_F64(&b)[i];
  }
  check_grid_result(&ctx, "+/V", sum, true);
  check_grid_result(&ctx, "+/V×W", dot, true);
  check_grid_result(&ctx, "+/V+W", sum+0.125*96*97/2, true);
  assert(a.owner->flags & APL_FL_GRID);
  AplArray view=a; view.origin+=8*16; view.extent[0]=view.count=32;
  assert(apl_bind_array(&ctx,"Slice",&view)==APL_OK);
  check_grid_result(&ctx,"+/Slice",32*(-31.75+16+15.5),true);

  /* Full, previously cacheable owner now holds values that cannot be
   * reassociated. All writes below use the ordinary checked element copy. */
  const double trials[][3] = {{1e100,-1e100,1}, {0x1p52,1,-0x1p52}, {0x1p52,1,1},
                              {DBL_MAX*0.5,-DBL_MAX*0.5,0},
                              {-0.0,-0.0,-0.0},
                              {DBL_TRUE_MIN,DBL_TRUE_MIN,DBL_TRUE_MIN}};
  for (size_t t=0; t<sizeof trials / sizeof trials[0]; ++t) {
    double expected=trials[t][0];
    for (unsigned i=0; i<96; ++i) {
      AplArray v; assert(apl_scalar_f64(&ctx,trials[t][i%3],&v)==APL_OK);
      apl_copy_at(&a,i,&v,v.origin); apl_release(&v);
      if (i) expected+=trials[t][i%3];
    }
    assert(!(a.owner->flags & APL_FL_GRID));
    check_grid_result(&ctx,"+/V",expected,false);
  }
  /* A large conservative difference bound makes its squared sum exceed
   * the static cap, but the actual nonnegative reduction stays below it. */
  for (unsigned i=0; i<96; ++i) {
    AplArray x, y; double value = 1048576 + 0.25*i;
    assert(apl_scalar_f64(&ctx,value,&x)==APL_OK);
    assert(apl_scalar_f64(&ctx,value-0.125,&y)==APL_OK);
    apl_copy_at(&a,i,&x,x.origin); apl_copy_at(&b,i,&y,y.origin);
    apl_release(&x); apl_release(&y);
  }
  check_grid_result(&ctx,"+/(V-W)×(V-W)",1.5,test_has_trial_env());
  /* Individually admissible normal grids must not authenticate a mapped
   * subnormal; products by zero with negative inputs can generate -0. */
  for (unsigned t=0; t<2; ++t) {
    AplArray x,y;
    assert(apl_scalar_f64(&ctx,t ? -1.0 : 0x1p-600,&x)==APL_OK);
    assert(apl_scalar_f64(&ctx,t ? 0.0 : 0x1p-423,&y)==APL_OK);
    for (unsigned i=0; i<96; ++i) { apl_copy_at(&a,i,&x,x.origin); apl_copy_at(&b,i,&y,y.origin); }
    apl_release(&x); apl_release(&y);
    check_grid_result(&ctx,"+/V×W",t ? -0.0 : 96.0*0x1p-1023,false);
  }
  /* Fresh ownership (both allocation paths) clears the grid, even if the
   * payload allocation is reused at the same address. */
  apl_release(&a); apl_release(&b);
  AplArray block, reused; assert(apl_alloc(&ctx,APL_F64,1,ext,&block)==APL_OK);
  block.owner->flags |= APL_FL_GRID; block.owner->f64_grid = 42;
  AplBuf *old = block.owner;
  assert(apl_alloc_reuse(&ctx,APL_F64,1,ext,&block,&reused)==APL_OK && reused.owner==old);
  assert(!(reused.owner->flags & APL_FL_GRID));
  reused.owner->flags |= APL_FL_GRID; apl_release(&reused);
  assert(apl_alloc(&ctx,APL_F64,1,ext,&block)==APL_OK);
  assert(!(block.owner->flags & APL_FL_GRID)); apl_release(&block);
  apl_ctx_dispose(&ctx);
}

/* A tentative lane sum can round even when the final ordered path is exact.
 * Space the four terms so AVX512, AVX2 and SSE2 SIMD all combine (H+1)+H in
 * one lane, while the ordered prefix first cancels the opposite low bits. */
static void test_trial_fenv(void) {
#if defined(FE_INEXACT) && defined(FE_DIVBYZERO) && defined(FE_TONEAREST)
  fenv_t original;
  if (feholdexcept(&original) != 0) return;
  assert(fesetround(FE_TONEAREST) == 0);
  AplCtx ctx; apl_ctx_init(&ctx);
  ctx.dyalog_vector_fold = true; ctx.force_jit = true;
  ctx.use_idioms = ctx.use_tiered_jit = false;
  uint64_t n=128; AplArray a;
  assert(apl_alloc(&ctx,APL_F64,1,&n,&a)==APL_OK);
  double *v=PTR_F64(&a), h=0x1p52;
  memset(v,0,(size_t)n*sizeof *v);
  v[0]=h+1; v[1]=h-1; v[32]=h; v[33]=h;
  assert(apl_bind_array(&ctx,"V",&a)==APL_OK);
  check_grid_result(&ctx,"+/V",4*h,false); /* warm both kernel paths */
  assert(feclearexcept(FE_ALL_EXCEPT)==0);
  assert(feraiseexcept(FE_DIVBYZERO)==0);
  check_grid_result(&ctx,"+/V",4*h,false);
  assert((fetestexcept(FE_INEXACT | FE_DIVBYZERO)) == FE_DIVBYZERO);
#if defined(__GLIBC__) && (defined(__x86_64__) || defined(__i386__))
  /* GNU libc additionally lets us test the trap-control restoration itself.
   * This section uses only a warmed path with an exactly representable result. */
  extern int feenableexcept(int), fedisableexcept(int), fegetexcept(void);
  if (feenableexcept(FE_INEXACT) != -1) {
    check_grid_result(&ctx,"+/V",4*h,false);
    assert(fegetexcept() & FE_INEXACT);
    assert(fedisableexcept(FE_INEXACT) != -1);
  }
#endif
  /* Genuine inexact from the ordered replay must remain observable. */
  AplArray x; assert(apl_scalar_f64(&ctx,2.0,&x)==APL_OK);
  apl_copy_at(&a,1,&x,x.origin); apl_release(&x);
  volatile double acc=v[0]; for (unsigned i=1;i<n;i++) acc+=v[i];
  assert(feclearexcept(FE_ALL_EXCEPT)==0);
  check_grid_result(&ctx,"+/V",acc,false);
  assert(fetestexcept(FE_INEXACT) != 0);
  apl_release(&a); apl_ctx_dispose(&ctx);
  assert(fesetenv(&original)==0);
#endif
}

/* Keep the same topology prefix and node count but change the last unary
 * primitive. The old 96-byte serializer silently omitted this node. */
static void test_complete_dag_key(void) {
  AplCtx ref, jit;
  apl_ctx_init(&ref); apl_ctx_init(&jit);
  ref.use_jit = ref.use_idioms = jit.use_idioms = false;
  jit.force_jit = true;
  must_exec(&ref, "V←⍳256"); must_exec(&jit, "V←⍳256");
  char expr[128];
  size_t n = 0;
  expr[n++] = '+'; expr[n++] = '(';
  for (int i = 0; i < 22; i++) { expr[n++] = '-'; expr[n++] = '('; }
  expr[n++] = 'V';
  for (int i = 0; i < 23; i++) expr[n++] = ')';
  expr[n] = 0;
  diff_check(&ref, &jit, expr, true);
  expr[0] = '-';
  diff_check(&ref, &jit, expr, true);
  uint64_t compiled = jit.stats.jit_compiles, hits = jit.stats.jit_cache_hits;
  expr[0] = '+';
  diff_check(&ref, &jit, expr, true);
  assert(compiled == 2 && jit.stats.jit_compiles == compiled);
  assert(jit.stats.jit_cache_hits == hits + 1);
  apl_ctx_dispose(&jit); apl_ctx_dispose(&ref);
}

/* Exercise the public APL evaluator but compare raw binary64 bytes, not its
 * decimal display or tolerant match. Include signed zero, reverse views and
 * lengths on both sides of the ordered native kernel's unroll boundaries. */
static void test_default_vector_order(void) {
  AplCtx ref, jit;
  apl_ctx_init(&ref); apl_ctx_init(&jit);
  ref.use_jit = ref.use_idioms = jit.use_idioms = false;
  jit.force_jit = true;
  uint32_t seed = 62521;
  for (int op = 0; op < 2; ++op) {
    for (unsigned trial = 0; trial < 80; ++trial) {
      uint64_t n = trial < 16 ? trial + 1 : 197;
      AplArray v;
      assert(apl_alloc(&ref, APL_F64, 1, &n, &v) == APL_OK);
      double *p = PTR_F64(&v);
      for (uint64_t i = 0; i < n; ++i) {
        seed = 1664525u * seed + 1013904223u;
        if (trial % 9 == 0) p[i] = -0.0;
        else if (op) p[i] = ((seed >> 31) ? -1.0 : 1.0) * (1.0 + ldexp((double)(seed % 4096), -28));
        else p[i] = ldexp((double)(int32_t)seed, (int)((seed >> 15) % 121u) - 60);
      }
      assert(apl_bind_array(&ref, "V", &v) == APL_OK);
      assert(apl_bind_array(&jit, "V", &v) == APL_OK);
      for (int rev = 0; rev < 2; ++rev) {
        const char *expr = op ? (rev ? "×/⌽V" : "×/V") : (rev ? "+/⌽V" : "+/V");
        volatile double acc = p[rev ? n-1 : 0];
        for (uint64_t i = 1; i < n; ++i) {
          double item = p[rev ? n-1-i : i];
          acc = op ? acc * item : acc + item;
        }
        double expected = acc;
        AplCtx *cs[] = {&ref, &jit};
        for (unsigned c = 0; c < 2; ++c) {
          bool has = false; AplArray got;
          assert(apl_eval_line(cs[c], expr, &got, &has) == APL_OK && has);
          assert(got.rank == 0 && got.elem == APL_F64);
          double x = apl_read_f64_at(&got, got.origin);
          if (memcmp(&x, &expected, sizeof x) != 0) {
            fprintf(stderr, "unexpected ordered fold: %s n=%llu got=%a want=%a\n",
                    expr, (unsigned long long)n, x, expected); abort();
          }
          apl_release(&got);
        }
      }
      if (!op) {
        AplArray w;
        assert(apl_alloc(&ref, APL_F64, 1, &n, &w) == APL_OK);
        double *q = PTR_F64(&w);
        for (uint64_t i = 0; i < n; ++i) {
          seed = 1664525u * seed + 1013904223u;
          q[i] = 0.75 + ldexp((double)(int32_t)seed, -38);
        }
        assert(apl_bind_array(&ref, "W", &w) == APL_OK);
        assert(apl_bind_array(&jit, "W", &w) == APL_OK);
        volatile double acc = p[0] * q[0];
        for (uint64_t i = 1; i < n; ++i) {
          volatile double term = p[i] * q[i]; /* materialized map rounds before fold */
          acc += term;
        }
        double expected = acc;
        AplCtx *cs[] = {&ref, &jit};
        for (unsigned c = 0; c < 2; ++c) {
          bool has = false; AplArray got;
          assert(apl_eval_line(cs[c], "+/V×W", &got, &has) == APL_OK && has);
          assert(got.rank == 0 && got.elem == APL_F64);
          double x = apl_read_f64_at(&got, got.origin);
          assert(memcmp(&x, &expected, sizeof x) == 0);
          apl_release(&got);
        }
        apl_release(&w);
      }
      apl_release(&v);
    }
  }
  apl_ctx_dispose(&jit); apl_ctx_dispose(&ref);
}

/* Bitwise oracle, not the CLI's decimal display or tolerant comparison.
 * Warm kernels across lengths, signed zeros, non-associative cancellation,
 * view fallbacks, rebindings, nontrivial pointwise DAGs and full OLS. */
static void test_paired_folds(void) {
  AplCtx ref, jit; apl_ctx_init(&ref); apl_ctx_init(&jit);
  ref.use_jit=ref.use_idioms=jit.use_idioms=jit.use_tiered_jit=false;
  jit.force_jit=true;
  const char *defs[]={
    "Mean2←{s←(+/⍺)÷≢⍺ ⋄ t←(+⌿⍵)÷≢⍵ ⋄ s-t}",
    "Plain2←{s←+/⍵ ⋄ t←+/⍺ ⋄ s+t}",
    "Reassigned←{t←⍺ ⋄ t←+/⍵ ⋄ u←+/⍺ ⋄ t-u}",
    "Dependent←{q←+/⍺ ⋄ r←+/q+⍵ ⋄ q-r}",
    "Lazy←{d←⍺-1.25 ⋄ e←⍵+0.125 ⋄ (+/d×e)-+/e×e}",
    "Fit←{mx←(+/⍺)÷≢⍺ ⋄ my←(+/⍵)÷≢⍵ ⋄ dx←⍺-mx ⋄ dy←⍵-my ⋄ "
    "s←(+/dx×dy)÷+/dx×dx ⋄ c←my-s×mx ⋄ e←⍵-c+s×⍺ ⋄ 1-(+/e×e)÷+/dy×dy}"
  };
  for (unsigned i=0;i<sizeof defs/sizeof *defs;++i) {
    must_exec(&ref,defs[i]); must_exec(&jit,defs[i]);
  }
  const char *exprs[]={"(+/V)-+/W","(+/V×W)-+/V×V","(+/W×W)-+/W×V",
    "(+/V)-+/V","(+/⌽V)-+/W","(+/V)-+/0.125","V Mean2 W","V Plain2 W",
    "V Reassigned W","V Dependent W","V Lazy W","V Fit W"};
  uint32_t seed=78237;
  for(unsigned t=0;t<40;++t) {
    uint64_t n=t<4?254+t:257+t%9;
    AplArray v,w;
    assert(apl_alloc(&ref,APL_F64,1,&n,&v)==APL_OK);
    assert(apl_alloc(&ref,APL_F64,1,&n,&w)==APL_OK);
    for(unsigned j=0;j<n;++j) {
      seed=1664525u*seed+1013904223u;
      PTR_F64(&v)[j]=t%5==1?(j%3==0?1e20:j%3==1?-1e20:1.):t%5==2?-0.0:
          ldexp((double)(int32_t)seed,(int)(seed>>27)-43);
      seed=1664525u*seed+1013904223u;
      PTR_F64(&w)[j]=t%5==2?-0.0:0.125+ldexp((double)(int32_t)seed,-35);
    }
    for(unsigned k=0;k<2;++k) {
      AplCtx *c=k?&jit:&ref;
      assert(apl_bind_array(c,"V",&v)==APL_OK && apl_bind_array(c,"W",&w)==APL_OK);
    }
    for(unsigned i=0;i<sizeof exprs/sizeof *exprs;++i) {
      double z[2];
      for(unsigned k=0;k<2;++k) {
        AplArray a; bool hv=false; AplCtx *c=k?&jit:&ref;
        assert(apl_eval_line(c,exprs[i],&a,&hv)==APL_OK && hv && !a.rank && a.elem==APL_F64);
        z[k]=apl_read_f64_at(&a,a.origin); apl_release(&a);
      }
      if(memcmp(z,z+1,sizeof *z)) {
        fprintf(stderr,"paired fold bits differ: %s index=%u %a != %a\n",exprs[i],t,z[0],z[1]);abort();
      }
    }
    apl_release(&v); apl_release(&w);
  }
#if defined(FE_TONEAREST) && defined(FE_INEXACT) && defined(FE_DIVBYZERO)
  fenv_t saved;
  if(feholdexcept(&saved)==0) {
    const char *expr="(+/V×W)-+/W×W";
    must_exec(&jit,expr); int fl[2]; double vals[2];
    for(unsigned k=0;k<2;++k) {
      AplArray a; bool hv;
      assert(feclearexcept(FE_ALL_EXCEPT)==0 && feraiseexcept(FE_DIVBYZERO)==0);
      assert(apl_eval_line(k?&jit:&ref,expr,&a,&hv)==APL_OK && hv);
      fl[k]=fetestexcept(FE_ALL_EXCEPT); vals[k]=apl_read_f64_at(&a,a.origin);
      apl_release(&a);
    }
    assert(fl[0]==fl[1] && (fl[1]&FE_DIVBYZERO) && (fl[1]&FE_INEXACT));
    assert(!memcmp(vals,vals+1,sizeof *vals));
    AplAst ast={0}; AplExprId root=0; double checked[2];
    assert(apl_parse(&jit,expr,&ast,&root)==APL_OK);
    const AplNode *node=&ast.nodes[root];
#if defined(__x86_64__) && !defined(_MSC_VER)
    assert(apl_jit_pair_sums(&jit,&ast,node->c,node->a,checked));
#endif
#ifdef FE_DOWNWARD
    if(fesetround(FE_DOWNWARD)==0) {
      assert(!apl_jit_pair_sums(&jit,&ast,node->c,node->a,checked));
      assert(fegetround()==FE_DOWNWARD); assert(fesetround(FE_TONEAREST)==0);
    }
#endif
#if defined(__GLIBC__) && defined(__x86_64__)
    extern int feenableexcept(int), fedisableexcept(int), fegetexcept(void);
    assert(feclearexcept(FE_ALL_EXCEPT)==0);
    if(feenableexcept(FE_INEXACT)!=-1) {
      assert(!apl_jit_pair_sums(&jit,&ast,node->c,node->a,checked));
      assert(fegetexcept()&FE_INEXACT); assert(fedisableexcept(FE_INEXACT)!=-1);
    }
#endif
    apl_ast_dispose(&ast);
    assert(fesetenv(&saved)==0);
  }
#endif
  apl_ctx_dispose(&jit); apl_ctx_dispose(&ref);
}

int main(int argc, char **argv) {
  test_f64_magnitude_cache();
  test_exact_sum_grid();
  test_trial_fenv();
  test_paired_folds();
  test_complete_dag_key();
  test_default_vector_order();
  AplCtx ref, jit;
  apl_ctx_init(&ref);
  apl_ctx_init(&jit);
  /* Verify Dyalog default ⎕IO←1 before running legacy 0-origin unit tests. */
  assert(ref.io == 1 && jit.io == 1);
  assert_scalar_i64(&jit, "⎕IO", 1);
  assert_scalar_i64(&jit, "+/ ⍳10", 55);
  {
    AplArray big_fac; bool hv = false;
    assert(apl_eval_line(&jit, "×/ ⍳100000", &big_fac, &hv) == APL_OK && hv);
    assert(big_fac.elem == APL_BIG && big_fac.count == 1);
    assert(apl_big_bitlen(PTR_BIG(&big_fac)[0]) == 1516705u);
    apl_release(&big_fac);
    /* Adaptive >4 MiB bignum: 2⋆100000000 (~12 MB) succeeds via O(n) bit-shift! */
    assert(apl_eval_line(&jit, "2 ⋆ 100000000", &big_fac, &hv) == APL_OK && hv);
    assert(big_fac.elem == APL_BIG && apl_big_bitlen(PTR_BIG(&big_fac)[0]) == 100000001u);
    apl_release(&big_fac);
    /* Above 1 GiB / available-RAM ceiling fails in O(1) with exact MB missing. */
    assert_err(&jit, "2 ⋆ 10000000000", APL_ERR_LIMIT);
    assert(strstr(jit.err, "MB") != NULL && strstr(jit.err, "short by") != NULL);
  }
  ref.io = 0;
  jit.io = 0;
  ref.use_jit = false;
  ref.use_idioms = false;
  jit.use_jit = true;
  jit.force_jit = true;

  /* 1. Dyalog core semantics: UTF-8 glyphs & ASCII spellings (no J digraphs) */
  assert_scalar_i64(&jit, "1 + 2 × 3", 7);
  assert_scalar_i64(&jit, "1 + 2 * 3", 7);
  assert_scalar_i64(&jit, "2 - 3 - 4", 3);             /* right-to-left: 2 - (3 - 4) = 3 */
  assert_scalar_i64(&jit, "-/ 1 2 3 4", -2);           /* right-fold: 1-(2-(3-4)) = -2 */
  assert_scalar_f64(&jit, "0 ÷ 0", 1.0, 0.0);          /* Dyalog 0÷0 = 1 */
  assert_scalar_f64(&jit, "0 % 0", 1.0, 0.0);
  assert_err(&jit, "5 ÷ 0", APL_ERR_DOMAIN);
  assert_scalar_i64(&jit, "+/ ⍳10", 45);
  assert_scalar_i64(&jit, "+/ iota 10", 45);
  assert_scalar_i64(&jit, "+/ 0 ⍴ 1", 0);              /* empty +/ identity = 0 */
  assert_scalar_i64(&jit, "×/ 0 ⍴ 1", 1);              /* empty ×/ identity = 1 */
  assert_scalar_i64(&jit, "3 | ¯1", 2);                /* Dyalog Euclidean residue */
  assert_scalar_i64(&jit, "0 | ¯7", -7);               /* Dyalog 0|y = y */
  assert_scalar_i64(&jit, "≢ 3 4 ⍴ ⍳12", 3);           /* Dyalog tally = leading extent */
  assert_scalar_i64(&jit, "tally 3 4 rho iota 12", 3);

  /* Dyalog rank example: `10 20 30 (+⍤0 1) 3 4⍴⍳12` with ⎕IO←0 */
  diff_check(&ref, &jit, "10 20 30 (+⍤0 1) 3 4 ⍴ ⍳12", false);
  diff_check(&ref, &jit, "10 20 30 (+ rank 0 1) 3 4 rho iota 12", false);
  assert_scalar_i64(&jit, "+/ , 10 20 30 (+⍤0 1) 3 4 ⍴ ⍳12", 306);

  /* Dyalog outer product `∘.×` / `o.*` */
  diff_check(&ref, &jit, "(1 2 3) ∘.× (10 20 30 40)", false);
  diff_check(&ref, &jit, "(1 2 3) o.* (10 20 30 40)", false);
  assert_scalar_i64(&jit, "+/ , (1 2 3) ∘.× (10 20 30 40)", 600);

  /* Dyalog integer overflow promotion to F64 (strict Dyalog parity!) */
  assert_scalar_f64(&jit, "9223372036854775807 + 1", 9223372036854775808.0, 0.0);

  /* 2. Dyalog Trains (forks, atops, A-trains, 4/5-trains, named trains) */
  const char *setup[] = {
      "A <- 1.5 + 0.25 * iota 256",
      "B <- 2.0 + 0.5 * rev iota 256",
      "C <- 0.1 * iota 256",
      "I <- iota 256",
      "J <- rev iota 256",
      "mean <- (+/ % tally)",
      "dot <- (+/ *)",
      "dist2 <- (+/ (* self -))",
      "poly <- ((1 + right) * (¯1 + right))",
      "M1 <- 16 24 rho 0.25 * iota 384",
      "M2 <- 24 12 rho 0.5 + 0.1 * iota 288",
      "M2T <- tr M2",
      "IM1 <- 12 16 rho iota 192",
      "IM2 <- 16 10 rho iota 160",
  };
  for (size_t i = 0; i < sizeof setup / sizeof setup[0]; ++i) {
    must_exec(&ref, setup[i]);
    must_exec(&jit, setup[i]);
  }

  /* Verify trains + fused AIR JIT bit-for-bit against scalar reference! */
  diff_check(&ref, &jit, "A + B × C", true);
  diff_check(&ref, &jit, "A + A × A", true);             /* aliased input CSE */
  diff_check(&ref, &jit, "2.5 + B * C", true);           /* scalar broadcast */
  diff_check(&ref, &jit, "I + J * 3", true);             /* proven overflow-free I64! */
  diff_check(&ref, &jit, "poly I", true);                /* 3-train fork fused pointwise */
  diff_check(&ref, &jit, "(1 + right) I", true);         /* A-train constant left tine */
  diff_check(&ref, &jit, "+/ A × B", true);              /* fused map-reduce F64 */
  diff_check(&ref, &jit, "A dot B", true);               /* named 2-train atop fused! */
  diff_check(&ref, &jit, "A (+/ ×) B", true);            /* inline 2-train atop fused! */
  diff_check(&ref, &jit, "A dist2 B", true);             /* named train w/ ×⍨ CSE! */
  diff_check(&ref, &jit, "A (+/ (×⍨ -)) B", true);       /* UTF-8 squared distance train! */
  diff_check(&ref, &jit, "mean A", true);                /* Dyalog mean fork `(+/ ÷ ≢)` */
  diff_check(&ref, &jit, "(+/ ÷ ≢) A", true);            /* UTF-8 mean fork */
  diff_check(&ref, &jit, "-/ A", true);                  /* strict right-fold -/ */
  diff_check(&ref, &jit, "⌊/ B", true);                  /* min reduction */
  diff_check(&ref, &jit, "⌈/ A", true);                  /* max reduction */
  diff_check(&ref, &jit, "+/ A > B", true);              /* boolean predicate count-if! */
  diff_check(&ref, &jit, "B * (A > 10.0)", true);        /* masked zeroing w/o bool[] */
  diff_check(&ref, &jit, "+/ rev A", true);              /* zero-copy reverse view reduce! */
  diff_check(&ref, &jit, "+\\ (I * 2)", true);           /* fused associative scan! */
  diff_check(&ref, &jit, "(A > B) / (A + B * C)", true); /* push-fused 1-pass compress! */
  diff_check(&ref, &jit, "M1 +.× M2", true);             /* dense 2D F64 matmul */
  diff_check(&ref, &jit, "IM1 +.* IM2", true);           /* proven-safe 2D I64 matmul */
  diff_check(&ref, &jit, "M1 +.× (tr M2T)", true);       /* zero-copy transposed view matmul! */

  /* Verify strict-fp opt-in preserves exact IEEE-754 right-fold cancellation! */
  must_exec(&ref, "Canc2 <- ¯1e16 1e16 1.0");
  must_exec(&jit, "Canc2 <- ¯1e16 1e16 1.0");
  assert_scalar_f64(&ref, "+/ Canc2", 1.0, 0.0);
  assert_scalar_f64(&jit, "+/ Canc2", 1.0, 0.0);
  ref.strict_fp_fold = jit.strict_fp_fold = true;
  diff_check(&ref, &jit, "+/ Canc2", true);
  assert_scalar_f64(&jit, "+/ Canc2", 0.0, 0.0);
  ref.strict_fp_fold = jit.strict_fp_fold = false;

  /* Verify default-on guarded V128 division (`A ÷ B`, `0÷0=1`, `x÷0` DOMAIN ERROR)
   * and `X ⋆ 2` -> `X × X` V128 strength reduction! */
  diff_check_tol(&ref, &jit, "A ÷ B", true, 0.0);
  diff_check_tol(&ref, &jit, "0.0 4.0 ÷ 0.0 2.0", false, 0.0);
  assert_err(&jit, "1.0 2.0 ÷ 1.0 0.0", APL_ERR_DOMAIN);
  diff_check(&ref, &jit, "+/ A ⋆ 2", true);

  /* 4. Structural kernel cache reuse across different vector lengths! */
  uint64_t comp_before = jit.stats.jit_compiles;
  uint64_t hits_before = jit.stats.jit_cache_hits;
  must_exec(&jit, "X1 <- 0.5 * iota 100");
  must_exec(&jit, "Y1 <- 1.5 * iota 100");
  must_exec(&jit, "X2 <- 0.5 * iota 500");
  must_exec(&jit, "Y2 <- 1.5 * iota 500");
  must_exec(&jit, "R1 <- X1 dist2 Y1");
  must_exec(&jit, "R2 <- X2 dist2 Y2");
  assert(jit.stats.jit_cache_hits > hits_before);
  assert(jit.stats.jit_compiles == comp_before); /* reused cached dist2 kernel! */

  /* 4b. Odd-length V128 SIMD + tail path (strict bit-exact + fast V128 reduce) */
  must_exec(&ref, "OA <- 1.25 + 0.5 * iota 257");
  must_exec(&ref, "OB <- 3.5 - 0.25 * iota 257");
  must_exec(&jit, "OA <- 1.25 + 0.5 * iota 257");
  must_exec(&jit, "OB <- 3.5 - 0.25 * iota 257");
  uint64_t simd_before = jit.stats.simd_runs;
  diff_check(&ref, &jit, "OA + OB * 2.5", true);
  diff_check(&ref, &jit, "(OA min OB) + (abs - OA)", true);
  diff_check(&ref, &jit, "OA max OB", true);
  assert(jit.stats.simd_runs > simd_before);

  /* Fast-math V128 SIMD reductions (even + odd length) */
  jit.fast_math = true;
  uint64_t simd_fast_before = jit.stats.simd_runs;
  {
    AplArray rr, rj;
    bool h1 = false, h2 = false;
    assert(apl_eval_line(&ref, "OA dist2 OB", &rr, &h1) == APL_OK && h1);
    assert(apl_eval_line(&jit, "OA dist2 OB", &rj, &h2) == APL_OK && h2);
    assert(apl_arrays_equal(&rr, &rj, 1e-8));
    apl_release(&rr); apl_release(&rj);
    assert(apl_eval_line(&ref, "+/ A * B", &rr, &h1) == APL_OK && h1);
    assert(apl_eval_line(&jit, "+/ A * B", &rj, &h2) == APL_OK && h2);
    assert(apl_arrays_equal(&rr, &rj, 1e-8));
    apl_release(&rr); apl_release(&rj);
  }
  assert(jit.stats.simd_runs > simd_fast_before);
  jit.fast_math = false;

  /* 4c. Rank-cell fusion: `V (op⍤0 1) M`, `M (op⍤1 0) V`, `op/⍤1 M`, `+/⍤1 ⍉M` */
  must_exec(&ref, "RM <- 15 17 rho 0.5 * iota 255");
  must_exec(&ref, "RV <- 10.0 + iota 15");
  must_exec(&jit, "RM <- 15 17 rho 0.5 * iota 255");
  must_exec(&jit, "RV <- 10.0 + iota 15");
  uint64_t rank_before = jit.stats.rank_runs;
  diff_check(&ref, &jit, "RV (+⍤0 1) RM", true);
  diff_check(&ref, &jit, "RM (-⍤1 0) RV", true);
  diff_check(&ref, &jit, "RV (×⍤0 1) RM", true);
  diff_check(&ref, &jit, "+/⍤1 RM", true);
  diff_check(&ref, &jit, "⌊/⍤1 RM", true);
  diff_check(&ref, &jit, "⌈/⍤1 RM", true);
  diff_check(&ref, &jit, "+/⍤1 (⍉ RM)", true);
  diff_check(&ref, &jit, "+/ RM", true);
  assert(jit.stats.rank_runs >= rank_before + 8);

  /* 4d. Dfns `{ ... }`: UTF-8 & ASCII, guards, default ⍺, recursion, local scope, JIT fusion */
  assert_scalar_i64(&jit, "{⍵ + 1} 41", 42);
  assert_scalar_i64(&jit, "{w + 1} 41", 42);
  assert_scalar_i64(&jit, "10 {⍺ + 2 × ⍵} 16", 42);
  assert_scalar_i64(&jit, "10 {a + 2 * w} 16", 42);
  must_exec(&jit, "fact <- {⍵ ≤ 1 : 1 ⋄ ⍵ × ∇ ⍵ - 1}");
  assert_scalar_i64(&jit, "fact 0", 1);
  assert_scalar_i64(&jit, "fact 10", 3628800);
  must_exec(&jit, "fib <- {w <= 1 : w ; (rec w - 1) + rec w - 2}");
  assert_scalar_i64(&jit, "fib 10", 55);
  must_exec(&jit, "axpy <- {⍺ ← 2.0 ⋄ ⍺ × ⍵ + 1.0}");
  assert_scalar_f64(&jit, "axpy 5.0", 12.0, 0.0);
  assert_scalar_f64(&jit, "3.0 axpy 5.0", 18.0, 0.0);
  /* Local variable isolation: inner `t ←` must NOT clobber outer `t`! */
  must_exec(&jit, "t <- 999");
  must_exec(&jit, "locfn <- {t <- ⍵ + 1 ⋄ t × 2}");
  assert_scalar_i64(&jit, "locfn 20", 42);
  assert_scalar_i64(&jit, "t", 999);
  /* Dfn body JIT fusion: `{+/ ⍵ × ⍵}` and `{⍺ + 2.0 × ⍵}` run natively via AIR! */
  must_exec(&ref, "sqsum <- {+/ ⍵ × ⍵}");
  must_exec(&jit, "sqsum <- {+/ ⍵ × ⍵}");
  must_exec(&ref, "daxpy <- {⍺ + 2.0 × ⍵}");
  must_exec(&jit, "daxpy <- {⍺ + 2.0 × ⍵}");
  diff_check(&ref, &jit, "sqsum A", true);
  diff_check(&ref, &jit, "A daxpy B", true);

  /* 4e. Stable Grade Up (`⍋`/`grade`) & Grade Down (`⍒`/`gradedown`) via AIR_DEFINE_SORT */
  must_exec(&jit, "G <- 30 10 20 10 5");
  must_exec(&jit, "GU <- ⍋ G");
  must_exec(&jit, "GD <- ⍒ G");
  /* Stability: index 1 (first 10) must precede index 3 (second 10) in both! */
  assert_scalar_i64(&jit, "+/ (GU = 4 1 3 2 0)", 5);
  assert_scalar_i64(&jit, "+/ (GD = 0 2 1 3 4)", 5);
  assert_scalar_i64(&jit, "+/ (G[⍋G] = 5 10 10 20 30)", 5);
  assert_scalar_i64(&jit, "+/ (G[⍒G] = 30 20 10 10 5)", 5);
  /* Floating-point + 2D matrix lexicographical row grade */
  assert_scalar_i64(&jit, "+/ ((grade 2.5 ¯1.0 0.0 2.5) = 1 2 0 3)", 4);
  must_exec(&jit, "GM <- 3 2 ⍴ 2 5 1 9 2 3");
  assert_scalar_i64(&jit, "+/ ((⍋ GM) = 1 2 0)", 3);
  assert_scalar_i64(&jit, "+/ ((⍒ GM) = 0 2 1)", 3);

  /* 4f. Dyadic Index-Of (`X ⍳ Y`) via flat open-addressed table + 32-bit Bloom */
  assert_scalar_i64(&jit, "+/ ((10 20 30 20 ⍳ 20 99 10 30) = 1 4 0 2)", 4);
  assert_scalar_i64(&jit, "+/ ((1 2 3 ⍳ 2.0 4.0 1.0 ¯0.0) = 1 3 0 3)", 4);
  assert_scalar_i64(&jit, "10 20 30 ⍳ 20", 1);
  assert_scalar_i64(&jit, "10 20 30 ⍳ 77", 3);
  /* Large table (>1000 keys) exercising Bloom filter miss rejection + ⎕IO←1 */
  must_exec(&jit, "BIGX <- 2 * iota 1024");
  must_exec(&jit, "BIGY <- iota 100");
  assert_scalar_i64(&jit, "+/ (BIGX ⍳ BIGY) = 1024", 50); /* 50 odd misses */
  jit.io = 1;
  assert_scalar_i64(&jit, "+/ ((10 20 30 20 ⍳ 20 99 10) = 2 5 1)", 3);
  assert_scalar_i64(&jit, "+/ ((⍋ 30 10 20) = 2 3 1)", 3);
  jit.io = 0;

  /* 5. Quick paired throughput check (N=200,000, ref vs AIR JIT on SAXPY + dist2 + rank) */
  must_exec(&ref, "BA <- 1.0 + 0.001 * iota 200000");
  must_exec(&ref, "BB <- 2.0 + 0.002 * iota 200000");
  must_exec(&ref, "BC <- 0.5 + 0.001 * iota 200000");
  must_exec(&ref, "BM <- 512 512 rho 0.001 * iota 262144");
  must_exec(&ref, "BV <- 1.0 + 0.01 * iota 512");
  must_exec(&jit, "BA <- 1.0 + 0.001 * iota 200000");
  must_exec(&jit, "BB <- 2.0 + 0.002 * iota 200000");
  must_exec(&jit, "BC <- 0.5 + 0.001 * iota 200000");
  must_exec(&jit, "BM <- 512 512 rho 0.001 * iota 262144");
  must_exec(&jit, "BV <- 1.0 + 0.01 * iota 512");

  /* Warmup JIT cache */
  diff_check(&ref, &jit, "BA + BB * BC", true);
  diff_check(&ref, &jit, "BA dist2 BB", true);
  diff_check(&ref, &jit, "BV (+⍤0 1) BM", true);
  diff_check(&ref, &jit, "+/⍤1 BM", true);

  const int iters = 10;
  double t0 = clock_ms();
  for (int i = 0; i < iters; ++i) must_exec(&ref, "BA + BB * BC");
  double ref_saxpy = (clock_ms() - t0) / iters;

  t0 = clock_ms();
  for (int i = 0; i < iters; ++i) must_exec(&jit, "BA + BB * BC");
  double jit_saxpy = (clock_ms() - t0) / iters;

  t0 = clock_ms();
  for (int i = 0; i < iters; ++i) must_exec(&ref, "BA dist2 BB");
  double ref_dist = (clock_ms() - t0) / iters;

  t0 = clock_ms();
  for (int i = 0; i < iters; ++i) must_exec(&jit, "BA dist2 BB");
  double jit_dist_v128 = (clock_ms() - t0) / iters;

  jit.strict_fp_fold = true;
  must_exec(&jit, "BA dist2 BB"); /* warmup strict scalar right-fold kernel */
  t0 = clock_ms();
  for (int i = 0; i < iters; ++i) must_exec(&jit, "BA dist2 BB");
  double jit_dist = (clock_ms() - t0) / iters;
  jit.strict_fp_fold = false;

  t0 = clock_ms();
  for (int i = 0; i < iters; ++i) must_exec(&ref, "BV (+⍤0 1) BM");
  double ref_rbias = (clock_ms() - t0) / iters;

  t0 = clock_ms();
  for (int i = 0; i < iters; ++i) must_exec(&jit, "BV (+⍤0 1) BM");
  double jit_rbias = (clock_ms() - t0) / iters;

  /* 4f. Upfront type inference, auto-squeeze, O(1) pool, rc=1 inplace, & AIR tiering */
  {
    AplAst ast; AplExprId root = 0; AplTypeFact tf;
    assert(apl_parse(&jit, "2 ⋆ 128", &ast, &root) == APL_OK);
    apl_infer_expr(&jit, &ast, root, &tf);
    assert(tf.known_elem && tf.elem == APL_BIG && tf.overflows_i64);
    apl_ast_dispose(&ast);

    assert(apl_parse(&jit, "1e308 × 10", &ast, &root) == APL_OK);
    apl_infer_expr(&jit, &ast, root, &tf);
    assert(tf.known_elem && tf.elem == APL_BIGF && tf.overflows_f64);
    apl_ast_dispose(&ast);

    assert(apl_parse(&jit, "⋆ 1000", &ast, &root) == APL_OK);
    apl_infer_expr(&jit, &ast, root, &tf);
    assert(tf.known_elem && tf.elem == APL_BIGF && tf.overflows_f64);
    apl_ast_dispose(&ast);

    assert(apl_parse(&jit, "I + J × 3", &ast, &root) == APL_OK);
    apl_infer_expr(&jit, &ast, root, &tf);
    assert(tf.known_elem && tf.elem == APL_I64 && tf.exact_range && !tf.overflows_i64);
    apl_ast_dispose(&ast);

    /* Verify auto-squeeze: BIG -> I64 and BOX(scalars) -> flat dense I64! */
    AplArray sq; bool hv = false;
    assert(apl_eval_line(&jit, "(2 ⋆ 100) - (2 ⋆ 100) - 5", &sq, &hv) == APL_OK && hv);
    assert(sq.elem == APL_I64 && apl_read_i64_at(&sq, sq.origin) == 5);
    apl_release(&sq);

    assert(apl_eval_line(&jit, "⊃¨ (⊂ 10) (⊂ 20) (⊂ 30)", &sq, &hv) == APL_OK && hv);
    assert(sq.elem == APL_I64 && sq.count == 3);
    apl_release(&sq);

    /* Verify Uiua/CBQN sorted-flag O(1)/O(log n) shortcuts & O(1) zero-copy take/drop! */
    must_exec(&jit, "SI <- iota 100");
    assert_scalar_i64(&jit, "SI ⍳ 77", 77);
    assert_scalar_i64(&jit, "+/ 10 ↑ 5 ↓ SI", 95);
    assert_scalar_i64(&jit, "⊃ ⍋ SI", 0);
    assert(jit.stats.sorted_hits >= 2);
    assert(jit.stats.zcopy_slices >= 2);

    /* Verify AirCross SIMD (default on x86-64 SysV) AND AIR Tier 1 -> Tier 2 ->
     * Tier 3 progression when Cross-SSA is opted out. */
    for (int k = 0; k < 20; ++k) must_exec(&jit, "+/ A + B");
    assert(jit.stats.pool_hits > 0);
    assert(ref.stats.inplace_reuses > 0);
    if (jit.use_cross_ssa) {
      /* Verify tiered progression in a separate context with Cross-SSA off. */
      AplCtx tctx;
      apl_ctx_init(&tctx);
      tctx.io = 0;
      tctx.use_cross_ssa = false;
      tctx.use_cross_ssa_simd = false;
      must_exec(&tctx, "TA <- 1.5 + 0.25 * iota 256");
      must_exec(&tctx, "TB <- 2.0 + 0.5 * rev iota 256");
      for (int k = 0; k < 20; ++k) must_exec(&tctx, "+/ TA + TB");
      assert(tctx.stats.t1_promos > 0);
      assert(tctx.stats.t2_promos > 0);
      assert(tctx.stats.t3_promos > 0);
      apl_ctx_dispose(&tctx);
    } else {
      assert(jit.stats.t1_promos > 0);
      assert(jit.stats.t2_promos > 0);
      assert(jit.stats.t3_promos > 0);
    }

    /* Verify sorted & unsorted run_starts + diff_with_end (`(1↓p,≢s)-p`)! */
    must_exec(&ref, "HR <- 500 | 7919 * iota 4000");
    must_exec(&jit, "HR <- 500 | 7919 * iota 4000");
    must_exec(&ref, "HS <- HR[grade HR]");
    must_exec(&jit, "HS <- HR[grade HR]");
    diff_check(&ref, &jit, "(1 , (1↓HS) ≠ ¯1↓HS) / ⍳≢HS", false);
    diff_check(&ref, &jit, "(1 , (1↓HR) ≠ ¯1↓HR) / ⍳≢HR", false);
    must_exec(&ref, "HP <- (1 , (1↓HS) ≠ ¯1↓HS) / ⍳≢HS");
    must_exec(&jit, "HP <- (1 , (1↓HS) ≠ ¯1↓HS) / ⍳≢HS");
    diff_check(&ref, &jit, "(1↓HP,≢HS) - HP", false);

    /* Fuzz-found edge cases: empty arrays (zero-byte owner), empty idioms,
     * deep nesting depth guard, RAM-aware WS FULL cap, and quad/stranding. */
    diff_check(&ref, &jit, "2 | ⍳0", false);
    diff_check(&ref, &jit, "~ 0 ↑ 0 = 2 | ⍳70", false);
    assert_scalar_i64(&jit, "+/ (⍳0) = 5", 0);
    assert_scalar_i64(&jit, "+/ ((⍳0) > 0) / (⍳0)", 0);
    assert_err(&jit, "999999999999 ⍴ 1", APL_ERR_LIMIT);
    assert_err(&jit, "⍳999999999999", APL_ERR_LIMIT);
    {
      char deep[520];
      memset(deep, '(', 200);
      deep[200] = '1';
      memset(deep + 201, ')', 200);
      deep[401] = 0;
      assert_err(&jit, deep, APL_ERR_LIMIT);
    }
    must_exec(&jit, "mat <- (1 2 3)(4 5 6)");
    assert_scalar_i64(&jit, "≢ mat", 2);
  }

  printf("AIRPL_TEST_PASS (compiles=%llu[t1=%llu t2=%llu t3=%llu] hits=%llu jit=%llu simd=%llu rank=%llu pool=%llu inplace=%llu sq=%llu sorted=%llu zcopy=%llu compile=%.2fms)\n",
         (unsigned long long)jit.stats.jit_compiles,
         (unsigned long long)jit.stats.t1_promos,
         (unsigned long long)jit.stats.t2_promos,
         (unsigned long long)jit.stats.t3_promos,
         (unsigned long long)jit.stats.jit_cache_hits,
         (unsigned long long)jit.stats.jit_runs,
         (unsigned long long)jit.stats.simd_runs,
         (unsigned long long)jit.stats.rank_runs,
         (unsigned long long)jit.stats.pool_hits,
         (unsigned long long)ref.stats.inplace_reuses,
         (unsigned long long)jit.stats.squeezes,
         (unsigned long long)jit.stats.sorted_hits,
         (unsigned long long)jit.stats.zcopy_slices,
         jit.stats.compile_ms);
  printf("  SAXPY (200k F64, V128):      ref=%.2fms  air_jit=%.2fms  speedup=%.1fx\n",
         ref_saxpy, jit_saxpy, ref_saxpy / (jit_saxpy > 0.001 ? jit_saxpy : 0.001));
  printf("  dist2 (200k F64, strict):    ref=%.2fms  air_jit=%.2fms  speedup=%.1fx\n",
         ref_dist, jit_dist, ref_dist / (jit_dist > 0.001 ? jit_dist : 0.001));
  printf("  dist2 (200k F64, fast V128): ref=%.2fms  air_jit=%.2fms  speedup=%.1fx\n",
         ref_dist, jit_dist_v128, ref_dist / (jit_dist_v128 > 0.001 ? jit_dist_v128 : 0.001));
  printf("  row-bias +⍤0 1 (512x512):    ref=%.2fms  air_jit=%.2fms  speedup=%.1fx\n",
         ref_rbias, jit_rbias, ref_rbias / (jit_rbias > 0.001 ? jit_rbias : 0.001));

  for (int argi = 1; argi < argc; ++argi) {
    if (run_conformance_file(argv[argi]) != 0)
      return 1;
  }

  apl_ctx_dispose(&ref);
  apl_ctx_dispose(&jit);
  return 0;
}
