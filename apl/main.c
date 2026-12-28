/* AIRPL interactive REPL and command-line runner.
 *
 * Usage:
 *   airpl                    interactive REPL (UTF-8 APL glyphs or ASCII)
 *   airpl -e '<expr>'        evaluate expression(s) and print result
 *   airpl [flags] file.apl   execute script line by line
 * Flags:
 *   --fast   opt-in associative FP reductions & wrapping I64
 *   --ref    disable AIR JIT (run scalar reference evaluator only)
 *   --io=0   set ⎕IO←0 (default ⎕IO←1)
 *   --stats  print JIT compilation/fusion statistics on exit */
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
#include "foreign.h"
#include "air/sort.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MAIN_LT_F64(a, b) ((a) < (b))
AIR_DEFINE_SORT(sort_bench_ms, double, MAIN_LT_F64)

static double main_now_ms(void) {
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

static void print_stats(const AplCtx *ctx) {
  fprintf(stderr,
          "[airpl] jit=%llu(t1=%llu t2=%llu t3=%llu xssa=%llu) hits=%llu runs=%llu simd=%llu "
          "rank=%llu idioms=%llu ref=%llu fused=%llu pool=%llu inplace=%llu squeeze=%llu "
          "sorted=%llu zcopy=%llu inf_big=%llu inf_bigf=%llu plan=%lluB compile=%.2fms\n",
          (unsigned long long)ctx->stats.jit_compiles,
          (unsigned long long)ctx->stats.t1_promos,
          (unsigned long long)ctx->stats.t2_promos,
          (unsigned long long)ctx->stats.t3_promos,
          (unsigned long long)ctx->stats.cross_ssa_hits,
          (unsigned long long)ctx->stats.jit_cache_hits,
          (unsigned long long)ctx->stats.jit_runs,
          (unsigned long long)ctx->stats.simd_runs,
          (unsigned long long)ctx->stats.rank_runs,
          (unsigned long long)ctx->stats.idiom_runs,
          (unsigned long long)ctx->stats.ref_fallbacks,
          (unsigned long long)ctx->stats.fused_ops,
          (unsigned long long)ctx->stats.pool_hits,
          (unsigned long long)ctx->stats.inplace_reuses,
          (unsigned long long)ctx->stats.squeezes,
          (unsigned long long)ctx->stats.sorted_hits,
          (unsigned long long)ctx->stats.zcopy_slices,
          (unsigned long long)ctx->stats.inferred_big,
          (unsigned long long)ctx->stats.inferred_bigf,
          (unsigned long long)ctx->stats.planned_bytes,
          ctx->stats.compile_ms);
}

static bool handle_meta(AplCtx *ctx, const char *line) {
  while (*line == ' ' || *line == '\t') ++line;
  if (*line != ']') return false;
  if (!strncmp(line, "]help", 5) || !strncmp(line, "]?", 2)) {
    apl_print_refcard(stdout);
  } else if (!strncmp(line, "]fast", 5)) {
    ctx->dyalog_vector_fold = false;
    ctx->fast_math = true;
    ctx->strict_fp_fold = false;
    puts("mode: fast (V128 SIMD reductions, wrapping I64, unchecked FP)");
  } else if (!strncmp(line, "]strict-fp", 10)) {
    ctx->dyalog_vector_fold = false;
    ctx->strict_fp_fold = true;
    ctx->fast_math = false;
    puts("mode: strict-fp (scalar right-fold FP reductions, checked I64)");
  } else if (!strncmp(line, "]unordered-fold", 15)) {
    ctx->dyalog_vector_fold = ctx->strict_fp_fold = ctx->fast_math = false;
    puts("mode: unordered-fold (checked SIMD, rounding can differ from Dyalog)");
  } else if (!strncmp(line, "]dyalog-fold", 12) || !strncmp(line, "]strict", 7)) {
    ctx->dyalog_vector_fold = true;
    ctx->strict_fp_fold = ctx->fast_math = false;
    puts("mode: default (left-to-right simple-vector sums and products)");
  } else if (!strncmp(line, "]idioms", 7)) {
    ctx->use_idioms = !ctx->use_idioms;
    printf("idioms: %s\n", ctx->use_idioms ? "on" : "off");
  } else if (!strncmp(line, "]jit", 4)) {
    ctx->use_jit = true;
    puts("jit: on");
  } else if (!strncmp(line, "]ref", 4)) {
    ctx->use_jit = false;
    puts("jit: off (reference evaluator)");
  } else if (!strncmp(line, "]io 1", 5)) {
    ctx->io = 1;
    puts("⎕IO ← 1");
  } else if (!strncmp(line, "]io 0", 5)) {
    ctx->io = 0;
    puts("⎕IO ← 0");
  } else if (!strncmp(line, "]ct", 3)) {
    const char *p = line + 3;
    while (*p == ' ' || *p == '\t') ++p;
    if (*p) {
      double v = strtod(p, NULL);
      if (v < 0.0) v = 0.0;
      ctx->ct = v;
    }
    printf("⎕CT ← %.17g\n", ctx->ct);
  } else if (!strncmp(line, "]bignum", 7)) {
    ctx->auto_bignum = !ctx->auto_bignum;
    printf("auto_bignum: %s\n", ctx->auto_bignum ? "on" : "off");
  } else if (!strncmp(line, "]prec", 5)) {
    const char *p = line + 5;
    while (*p == ' ' || *p == '\t') ++p;
    if (*p) {
      unsigned long v = strtoul(p, NULL, 10);
      ctx->bigf_prec = v < 64u ? 64u : (v > 4096u ? 4096u : (uint32_t)v);
    }
    printf("bigfloat precision: %u bits (~%u decimal digits)\n",
           ctx->bigf_prec, (unsigned)(ctx->bigf_prec * 0.30103));
  } else if (!strncmp(line, "]tiered", 7)) {
    ctx->use_tiered_jit = !ctx->use_tiered_jit;
    printf("tiered_jit: %s\n", ctx->use_tiered_jit ? "on (AIR T0->T1->T2)" : "off (single-tier)");
  } else if (!strncmp(line, "]cross-ssa", 10)) {
    bool next = !ctx->use_cross_ssa;
    ctx->use_cross_ssa = next;
    ctx->use_cross_ssa_simd = next;
    ctx->cross_ssa_explicit = true;
    apl_jit_cache_dispose(ctx);
    printf("cross_ssa: %s\n",
           next ? "on (AIR_CROSS_SSA + AIR_CROSS_SSA_SIMD; kernel cache cleared)"
                : "off (default AIR tiered JIT; kernel cache cleared)");
  } else if (!strncmp(line, "]type", 5)) {
    const char *p = line + 5;
    while (*p == ' ' || *p == '\t') ++p;
    AplAst ast; AplExprId root = 0;
    if (apl_parse(ctx, p, &ast, &root) == APL_OK) {
      if (root) {
        AplTypeFact f;
        apl_infer_expr(ctx, &ast, root, &f);
        printf("inferred: elem=%s rank=%u count=%llu range=%s[%lld..%lld] bits=%u ov_i64=%d ov_f64=%d est=%lluB\n",
               f.known_elem ? apl_elem_name(f.elem) : "dyn",
               f.rank, (unsigned long long)f.count,
               f.exact_range ? "" : "~",
               (long long)f.lo, (long long)f.hi,
               f.max_bits, f.overflows_i64 ? 1 : 0, f.overflows_f64 ? 1 : 0,
               (unsigned long long)f.est_bytes);
      } else {
        puts("usage: ]type <expr>");
      }
      apl_ast_dispose(&ast);
    } else {
      printf("parse error: %s\n", ctx->err);
    }
  } else if (!strncmp(line, "]bench", 6)) {
    const char *p = line + 6;
    while (*p == ' ' || *p == '\t') ++p;
    char *endp = NULL;
    long n = strtol(p, &endp, 10);
    if (endp == p || n < 1) { n = 10; endp = (char *)p; }
    if (n > 10000) n = 10000;
    while (*endp == ' ' || *endp == '\t') ++endp;
    if (!*endp) { puts("usage: ]bench [iters] <expr>"); return true; }
    /* Parse once outside the timed loop (matching CBQN/kdb+ loop timing) and
     * warm up once so JIT compilation is separated from steady-state runtime. */
    AplAst ast; AplExprId root = 0;
    if (apl_parse(ctx, endp, &ast, &root) != APL_OK || !root) {
      fprintf(stderr, "%s\n", ctx->err[0] ? ctx->err : "PARSE ERROR");
      apl_ast_dispose(&ast);
      return true;
    }
    AplArray res;
    if (apl_eval_opt(ctx, &ast, root, &res) != APL_OK) {
      fprintf(stderr, "%s\n", ctx->err[0] ? ctx->err : "ERROR");
      apl_ast_dispose(&ast);
      return true;
    }
    apl_release(&res);
    double *ts = (double *)malloc((size_t)n * sizeof *ts);
    if (!ts) { apl_ast_dispose(&ast); return true; }
    double sum = 0.0;
    for (long i = 0; i < n; ++i) {
      double t0 = main_now_ms();
      AplStatus st = apl_eval_opt(ctx, &ast, root, &res);
      double dt = main_now_ms() - t0;
      if (st != APL_OK) {
        fprintf(stderr, "%s\n", ctx->err[0] ? ctx->err : "ERROR");
        free(ts); apl_ast_dispose(&ast); return true;
      }
      if (i == n - 1) {
        printf("result: "); apl_print(stdout, &res);
      }
      apl_release(&res);
      ts[i] = dt; sum += dt;
    }
    apl_ast_dispose(&ast);
    sort_bench_ms(ts, (size_t)n);
    printf("BENCH median=%.4fms min=%.4fms mean=%.4fms (n=%ld)\n",
           ts[n / 2], ts[0], sum / (double)n, n);
    free(ts);
  } else if (!strncmp(line, "]stats", 6)) {
    print_stats(ctx);
  } else {
    puts("commands: ]help ]fast ]strict ]strict-fp ]dyalog-fold ]unordered-fold ]idioms ]jit ]tiered ]cross-ssa ]ref ]io 0|1 ]ct <v> ]bignum ]prec <bits> ]type <expr> ]autoconv ]stats");
  }
  return true;
}

static int run_line(AplCtx *ctx, const char *line, bool print_result) {
  if (handle_meta(ctx, line)) return 0;
  AplArray res;
  bool has_val = false;
  AplStatus st = apl_eval_line(ctx, line, &res, &has_val);
  if (st != APL_OK) {
    fprintf(stderr, "%s\n", ctx->err[0] ? ctx->err : "ERROR");
    return 1;
  }
  if (has_val) {
    if (print_result && !ctx->quad_printed && !ctx->shy_result) apl_print(stdout, &res);
    apl_release(&res);
  }
  return 0;
}

int main(int argc, char **argv) {
#ifdef _WIN32
  SetConsoleCP(CP_UTF8);
  SetConsoleOutputCP(CP_UTF8);
  /* Convert Win32 UTF-16 command line to UTF-8 so `-e '⎕←mat←(1 2 3)(1 2 3)'`
   * preserves APL Unicode glyphs in CMD, PowerShell, and MSYS2 without shell32. */
  char **u8_argv = NULL;
  int u8_argc = 0;
  {
    const WCHAR *cmd = GetCommandLineW();
    if (cmd) {
      int cap = 16;
      u8_argv = (char **)calloc((size_t)cap, sizeof(char *));
      const WCHAR *p = cmd;
      while (*p && u8_argv) {
        while (*p == L' ' || *p == L'\t') ++p;
        if (!*p) break;
        WCHAR wbuf[4096];
        size_t wl = 0;
        int in_q = 0;
        while (*p && (in_q || (*p != L' ' && *p != L'\t'))) {
          if (*p == L'"') { in_q = !in_q; ++p; continue; }
          if (wl + 1 < 4096) wbuf[wl++] = *p;
          ++p;
        }
        wbuf[wl] = 0;
        int nb = WideCharToMultiByte(CP_UTF8, 0, wbuf, (int)wl, NULL, 0, NULL, NULL);
        char *s = (char *)malloc((size_t)(nb > 0 ? nb : 0) + 1u);
        if (!s) break;
        if (nb > 0) WideCharToMultiByte(CP_UTF8, 0, wbuf, (int)wl, s, nb, NULL, NULL);
        s[nb > 0 ? nb : 0] = 0;
        if (u8_argc >= cap) {
          cap *= 2;
          char **na = (char **)realloc(u8_argv, (size_t)cap * sizeof(char *));
          if (!na) { free(s); break; }
          u8_argv = na;
        }
        u8_argv[u8_argc++] = s;
      }
      if (u8_argc > 0) { argc = u8_argc; argv = u8_argv; }
    }
  }
#endif
  AplCtx ctx;
  apl_ctx_init(&ctx);
  bool show_stats = false;
  const char *expr = NULL;
  const char *script = NULL;

  for (int i = 1; i < argc; ++i) {
    if (!strcmp(argv[i], "--fast")) { ctx.fast_math = true; ctx.strict_fp_fold = ctx.dyalog_vector_fold = false; }
    else if (!strcmp(argv[i], "--strict-fp")) { ctx.strict_fp_fold = true; ctx.fast_math = ctx.dyalog_vector_fold = false; }
    else if (!strcmp(argv[i], "--unordered-fold")) ctx.dyalog_vector_fold = ctx.strict_fp_fold = ctx.fast_math = false;
    else if (!strcmp(argv[i], "--dyalog-fold")) { ctx.dyalog_vector_fold = true; ctx.fast_math = ctx.strict_fp_fold = false; }
    else if (!strcmp(argv[i], "--no-idioms")) ctx.use_idioms = false;
    else if (!strcmp(argv[i], "--ffi")) {
      if (argc - i <= 4) {
        fputs("usage: --ffi ALIAS /absolute/library SYMBOL 'RESULT(ARG,...)'\n", stderr);
        apl_ctx_dispose(&ctx); return 1;
      }
      if (apl_foreign_bind(&ctx, argv[i+1], argv[i+2], argv[i+3], argv[i+4]) != APL_OK) {
        fprintf(stderr, "%s\n", ctx.err); apl_ctx_dispose(&ctx); return 1;
      }
      i += 4;
    }
    else if (!strcmp(argv[i], "--ref")) ctx.use_jit = false;
    else if (!strcmp(argv[i], "--force-jit")) ctx.force_jit = true;
    else if (!strcmp(argv[i], "--io=1")) ctx.io = 1;
    else if (!strcmp(argv[i], "--io=0")) ctx.io = 0;
    else if (!strncmp(argv[i], "--ct=", 5)) {
      double v = strtod(argv[i] + 5, NULL);
      ctx.ct = v < 0.0 ? 0.0 : v;
    } else if (!strcmp(argv[i], "--no-bignum")) ctx.auto_bignum = false;
    else if (!strcmp(argv[i], "--no-tiered")) ctx.use_tiered_jit = false;
    else if (!strcmp(argv[i], "--cross-ssa")) { ctx.use_cross_ssa = true; ctx.use_cross_ssa_simd = true; ctx.cross_ssa_explicit = true; }
    else if (!strcmp(argv[i], "--cross-ssa-scalar")) { ctx.use_cross_ssa = true; ctx.use_cross_ssa_simd = false; ctx.cross_ssa_explicit = true; }
    else if (!strcmp(argv[i], "--no-cross-ssa")) { ctx.use_cross_ssa = false; ctx.use_cross_ssa_simd = false; ctx.cross_ssa_explicit = true; }
    else if (!strncmp(argv[i], "--prec=", 7)) {
      unsigned long v = strtoul(argv[i] + 7, NULL, 10);
      ctx.bigf_prec = v < 64u ? 64u : (v > 4096u ? 4096u : (uint32_t)v);
    } else if (!strcmp(argv[i], "--stats")) show_stats = true;
    else if (!strcmp(argv[i], "-e") && i + 1 < argc) expr = argv[++i];
    else if (!strcmp(argv[i], "-h") || !strcmp(argv[i], "--help")) {
      puts("usage: airpl [--fast|--strict-fp|--dyalog-fold|--unordered-fold] [--no-idioms] [--no-tiered] [--cross-ssa|--cross-ssa-scalar|--no-cross-ssa] [--ref] [--io=0|1] [--ct=<val>] [--no-bignum] [--prec=<bits>] [--stats] [-e expr | file]");
      puts("optional FFI: --ffi ALIAS /absolute/library SYMBOL 'RESULT(ARG,...)' (trusted native code only)");
      apl_ctx_dispose(&ctx);
      return 0;
    } else {
      script = argv[i];
    }
  }

  int rc = 0;
  if (expr) {
    rc = run_line(&ctx, expr, true);
  } else if (script) {
    FILE *f = fopen(script, "r");
    if (!f) { perror(script); apl_ctx_dispose(&ctx); return 1; }
    char buf[4096];
    while (fgets(buf, sizeof buf, f)) {
      if (run_line(&ctx, buf, false) != 0) { rc = 1; break; }
    }
    fclose(f);
  } else {
    rc = apl_repl_run(&ctx, run_line);
  }
  if (show_stats) print_stats(&ctx);
  apl_ctx_dispose(&ctx);
#ifdef _WIN32
  if (u8_argv) {
    for (int i = 0; i < u8_argc; ++i) free(u8_argv[i]);
    free(u8_argv);
  }
#endif
  return rc;
}
