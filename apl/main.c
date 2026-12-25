/* AIRPL interactive REPL and command-line runner.
 *
 * Usage:
 *   airpl                    interactive REPL (UTF-8 APL glyphs or ASCII)
 *   airpl -e '<expr>'        evaluate expression(s) and print result
 *   airpl [flags] file.apl   execute script line by line
 * Flags:
 *   --fast   opt-in associative FP reductions & wrapping I64
 *   --ref    disable AIR JIT (run scalar reference evaluator only)
 *   --io=1   set ⎕IO←1 (default ⎕IO←0)
 *   --stats  print JIT compilation/fusion statistics on exit */
#include "apl.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void print_stats(const AplCtx *ctx) {
  fprintf(stderr,
          "[airpl] jit_compiles=%llu cache_hits=%llu jit_runs=%llu "
          "simd_runs=%llu rank_runs=%llu idiom_runs=%llu ref_fallbacks=%llu fused_ops=%llu compile_ms=%.2f\n",
          (unsigned long long)ctx->stats.jit_compiles,
          (unsigned long long)ctx->stats.jit_cache_hits,
          (unsigned long long)ctx->stats.jit_runs,
          (unsigned long long)ctx->stats.simd_runs,
          (unsigned long long)ctx->stats.rank_runs,
          (unsigned long long)ctx->stats.idiom_runs,
          (unsigned long long)ctx->stats.ref_fallbacks,
          (unsigned long long)ctx->stats.fused_ops,
          ctx->stats.compile_ms);
}

static bool handle_meta(AplCtx *ctx, const char *line) {
  while (*line == ' ' || *line == '\t') ++line;
  if (*line != ']') return false;
  if (!strncmp(line, "]help", 5) || !strncmp(line, "]?", 2)) {
    apl_print_refcard(stdout);
  } else if (!strncmp(line, "]fast", 5)) {
    ctx->fast_math = true;
    ctx->strict_fp_fold = false;
    puts("mode: fast (V128 SIMD reductions, wrapping I64, unchecked FP)");
  } else if (!strncmp(line, "]strict-fp", 10)) {
    ctx->strict_fp_fold = true;
    ctx->fast_math = false;
    puts("mode: strict-fp (scalar right-fold FP reductions, checked I64)");
  } else if (!strncmp(line, "]strict", 7)) {
    ctx->fast_math = false;
    ctx->strict_fp_fold = false;
    puts("mode: default (Dyalog-fast V128 SIMD, checked I64, finite F64)");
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
  } else if (!strncmp(line, "]stats", 6)) {
    print_stats(ctx);
  } else {
    puts("commands: ]help ]fast ]strict ]strict-fp ]idioms ]jit ]ref ]io 0|1 ]ct <val> ]bignum ]autoconv ]stats");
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
    if (print_result) apl_print(stdout, &res);
    apl_release(&res);
  }
  return 0;
}

int main(int argc, char **argv) {
  AplCtx ctx;
  apl_ctx_init(&ctx);
  bool show_stats = false;
  const char *expr = NULL;
  const char *script = NULL;

  for (int i = 1; i < argc; ++i) {
    if (!strcmp(argv[i], "--fast")) { ctx.fast_math = true; ctx.strict_fp_fold = false; }
    else if (!strcmp(argv[i], "--strict-fp")) { ctx.strict_fp_fold = true; ctx.fast_math = false; }
    else if (!strcmp(argv[i], "--no-idioms")) ctx.use_idioms = false;
    else if (!strcmp(argv[i], "--ref")) ctx.use_jit = false;
    else if (!strcmp(argv[i], "--force-jit")) ctx.force_jit = true;
    else if (!strcmp(argv[i], "--io=1")) ctx.io = 1;
    else if (!strcmp(argv[i], "--io=0")) ctx.io = 0;
    else if (!strncmp(argv[i], "--ct=", 5)) {
      double v = strtod(argv[i] + 5, NULL);
      ctx.ct = v < 0.0 ? 0.0 : v;
    } else if (!strcmp(argv[i], "--no-bignum")) ctx.auto_bignum = false;
    else if (!strcmp(argv[i], "--stats")) show_stats = true;
    else if (!strcmp(argv[i], "-e") && i + 1 < argc) expr = argv[++i];
    else if (!strcmp(argv[i], "-h") || !strcmp(argv[i], "--help")) {
      puts("usage: airpl [--fast|--strict-fp] [--no-idioms] [--ref] [--io=0|1] [--ct=<val>] [--no-bignum] [--stats] [-e expr | file]");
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
  return rc;
}
