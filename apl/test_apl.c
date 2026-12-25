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
#include "apl.h"
#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static double clock_ms(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec * 1e-6;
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
static void diff_check(AplCtx *ref_ctx, AplCtx *jit_ctx, const char *expr,
                       bool expect_jit) {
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
  if (s_ref != APL_OK) return;
  assert(hv_ref == hv_jit);
  if (hv_ref) {
    if (!apl_arrays_equal(&r_ref, &r_jit, 0.0)) {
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

int main(void) {
  AplCtx ref, jit;
  apl_ctx_init(&ref);
  apl_ctx_init(&jit);
  ref.use_jit = false;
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
      "poly <- ((right + 1) * (right - 1))",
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

  /* 3. Strict IEEE-754 right-fold cancellation test (must match ref bit-exact!) */
  must_exec(&ref, "Canc <- 1e16 1.0 ¯1e16");
  must_exec(&jit, "Canc <- 1e16 1.0 ¯1e16");
  /* Right-fold: 1e16 + (1.0 + -1e16) == 1e16 + (-1e16) == 0.0, whereas left-fold
   * would compute (1e16 + 1.0) + -1e16 == 0.0; try reverse order where they differ:
   * `¯1e16 1e16 1.0`: right-fold = -1e16 + (1e16 + 1.0) = 0.0, left-fold = (-1e16+1e16)+1 = 1.0! */
  must_exec(&ref, "Canc2 <- ¯1e16 1e16 1.0");
  must_exec(&jit, "Canc2 <- ¯1e16 1e16 1.0");
  diff_check(&ref, &jit, "+/ Canc2", true);
  assert_scalar_f64(&jit, "+/ Canc2", 0.0, 0.0);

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

  /* 5. Quick paired throughput check (N=200,000, ref vs AIR JIT on SAXPY + dist2) */
  must_exec(&ref, "BA <- 1.0 + 0.001 * iota 200000");
  must_exec(&ref, "BB <- 2.0 + 0.002 * iota 200000");
  must_exec(&ref, "BC <- 0.5 + 0.001 * iota 200000");
  must_exec(&jit, "BA <- 1.0 + 0.001 * iota 200000");
  must_exec(&jit, "BB <- 2.0 + 0.002 * iota 200000");
  must_exec(&jit, "BC <- 0.5 + 0.001 * iota 200000");

  /* Warmup JIT cache */
  diff_check(&ref, &jit, "BA + BB * BC", true);
  diff_check(&ref, &jit, "BA dist2 BB", true);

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
  double jit_dist = (clock_ms() - t0) / iters;

  printf("AIRPL_TEST_PASS (compiles=%llu cache_hits=%llu jit_runs=%llu fused_ops=%llu compile_ms=%.2f)\n",
         (unsigned long long)jit.stats.jit_compiles,
         (unsigned long long)jit.stats.jit_cache_hits,
         (unsigned long long)jit.stats.jit_runs,
         (unsigned long long)jit.stats.fused_ops,
         jit.stats.compile_ms);
  printf("  SAXPY (200k F64): ref=%.2fms  air_jit=%.2fms  speedup=%.1fx\n",
         ref_saxpy, jit_saxpy, ref_saxpy / (jit_saxpy > 0.001 ? jit_saxpy : 0.001));
  printf("  dist2 (200k F64): ref=%.2fms  air_jit=%.2fms  speedup=%.1fx\n",
         ref_dist, jit_dist, ref_dist / (jit_dist > 0.001 ? jit_dist : 0.001));

  apl_ctx_dispose(&ref);
  apl_ctx_dispose(&jit);
  return 0;
}
