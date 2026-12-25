/* AIRPL Readable C Macro DSL (Arthur Whitney / K-inspired, self-documenting).
 *
 * Array languages repeat the same structural idioms everywhere: shape loops,
 * element-type dispatch, strided indexing, status propagation, and Dyalog
 * tolerant comparisons (⎕CT). Rather than scattering boilerplate loops and
 * nested switches across array.c/eval.c, this header lifts those patterns into
 * clean, type-safe, zero-overhead C macros while keeping every call site easy
 * to read without a decoder ring. */
#ifndef AIR_APL_DSL_H
#define AIR_APL_DSL_H

#include <math.h>
#include <stdbool.h>
#include <stdint.h>

/* ---- Control-flow & iteration combinators ---- */

/* Counted loops: `DO(n, ...)` binds `uint64_t i`; `DOK(k, n, ...)` binds `k`.
 * Variadic bodies let compound literals and multi-declarator statements pass
 * through unparenthesized without triggering macro-argument splitting. */
#define DO(n, ...) \
  for (uint64_t i = 0, _do_n = (uint64_t)(n); i < _do_n; ++i) { __VA_ARGS__; }

#define DOK(k, n, ...) \
  for (uint64_t k = 0, _do_n_##k = (uint64_t)(n); k < _do_n_##k; ++k) { __VA_ARGS__; }

/* Reverse counted loop for Dyalog right-to-left folds (`i = n-1 .. 0`). */
#define DO_REV(n, ...) \
  for (uint64_t i = (uint64_t)(n); i-- > 0; ) { __VA_ARGS__; }

/* Fast-path strided/contiguous offset helper for an AplArray `a` at index `i`. */
#define APL_OFF(a, idx) \
  ((a)->contiguous ? ((a)->origin + (int64_t)(idx) * (int64_t)apl_elem_size((a)->elem)) \
                   : (int64_t)apl_linear_to_offset((a), (idx)))

/* ---- Status propagation & domain guards ---- */

#define TRY(expr) \
  do { AplStatus _st = (expr); if (_st != APL_OK) return _st; } while (0)

#define TRY_OR(expr, cleanup) \
  do { AplStatus _st = (expr); if (_st != APL_OK) { cleanup; return _st; } } while (0)

#define CHECK(cond, code, ...) \
  do { if (!(cond)) return apl_set_err(ctx, (code), __VA_ARGS__); } while (0)

#define CHECK_FINITE(v, opname) \
  CHECK(isfinite(v), APL_ERR_DOMAIN, "DOMAIN ERROR: non-finite result in %s", (opname))

/* ---- Dyalog Comparison Tolerance (⎕CT, default 1e-14) ----
 * Dyalog defines tolerant equality for finite reals as:
 *   |x - y| <= ct * max(|x|, |y|)
 * When ct == 0.0, all comparisons collapse cleanly to exact IEEE-754 ops. */

static inline bool apl_ct_eq(double x, double y, double ct) {
  if (x == y) return true;
  if (ct <= 0.0) return false;
  double ax = fabs(x), ay = fabs(y);
  double m = ax > ay ? ax : ay;
  return fabs(x - y) <= ct * m;
}

static inline bool apl_ct_lt(double x, double y, double ct) {
  return x < y && !apl_ct_eq(x, y, ct);
}

static inline bool apl_ct_le(double x, double y, double ct) {
  return x <= y || apl_ct_eq(x, y, ct);
}

static inline bool apl_ct_gt(double x, double y, double ct) {
  return x > y && !apl_ct_eq(x, y, ct);
}

static inline bool apl_ct_ge(double x, double y, double ct) {
  return x >= y || apl_ct_eq(x, y, ct);
}

static inline double apl_ct_floor(double x, double ct) {
  double f = floor(x);
  if (ct > 0.0) {
    double c = f + 1.0;
    double ax = fabs(x);
    if (c - x <= ct * (ax > 1.0 ? ax : 1.0)) return c;
  }
  return f;
}

static inline double apl_ct_ceil(double x, double ct) {
  double c = ceil(x);
  if (ct > 0.0) {
    double f = c - 1.0;
    double ax = fabs(x);
    if (x - f <= ct * (ax > 1.0 ? ax : 1.0)) return f;
  }
  return c;
}

/* ---- Complex arithmetic helpers (APL_C128) ---- */

typedef struct {
  double re;
  double im;
} AplC128;

static inline AplC128 c128_make(double r, double i) { return (AplC128){r, i}; }
static inline AplC128 c128_add(AplC128 a, AplC128 b) { return (AplC128){a.re + b.re, a.im + b.im}; }
static inline AplC128 c128_sub(AplC128 a, AplC128 b) { return (AplC128){a.re - b.re, a.im - b.im}; }
static inline AplC128 c128_mul(AplC128 a, AplC128 b) {
  return (AplC128){a.re * b.re - a.im * b.im, a.re * b.im + a.im * b.re};
}
static inline AplC128 c128_conj(AplC128 a) { return (AplC128){a.re, -a.im}; }
static inline double  c128_abs(AplC128 a)  { return hypot(a.re, a.im); }

static inline bool c128_is_finite(AplC128 a) { return isfinite(a.re) && isfinite(a.im); }

static inline bool c128_ct_eq(AplC128 a, AplC128 b, double ct) {
  if (a.re == b.re && a.im == b.im) return true;
  if (ct <= 0.0) return false;
  double ma = c128_abs(a), mb = c128_abs(b);
  double m = ma > mb ? ma : mb;
  return c128_abs(c128_sub(a, b)) <= ct * m;
}

static inline AplC128 c128_div(AplC128 a, AplC128 b) {
  /* Smith's overflow-safe complex division formula. */
  if (fabs(b.re) >= fabs(b.im)) {
    double r = b.im / b.re;
    double d = b.re + b.im * r;
    return (AplC128){(a.re + a.im * r) / d, (a.im - a.re * r) / d};
  }
  double r = b.re / b.im;
  double d = b.im + b.re * r;
  return (AplC128){(a.re * r + a.im) / d, (a.im * r - a.re) / d};
}

static inline AplC128 c128_exp(AplC128 z) {
  double er = exp(z.re);
  return (AplC128){er * cos(z.im), er * sin(z.im)};
}

static inline AplC128 c128_log(AplC128 z) {
  return (AplC128){log(c128_abs(z)), atan2(z.im, z.re)};
}

static inline AplC128 c128_pow(AplC128 x, AplC128 y) {
  if (x.re == 0.0 && x.im == 0.0) {
    if (y.re == 0.0 && y.im == 0.0) return (AplC128){1.0, 0.0}; /* 0⋆0 = 1 */
    if (y.re > 0.0 && y.im == 0.0)  return (AplC128){0.0, 0.0};
    return (AplC128){NAN, NAN};
  }
  /* Exact principal square root for negative reals (`¯1 ⋆ 0.5 -> 0J1`,
   * avoiding cos(pi/2) = 6.12e-17 rounding residue). */
  if (x.im == 0.0 && x.re < 0.0 && y.im == 0.0) {
    if (y.re == 0.5)  return (AplC128){0.0, sqrt(-x.re)};
    if (y.re == -0.5) return (AplC128){0.0, -1.0 / sqrt(-x.re)};
  }
  return c128_exp(c128_mul(y, c128_log(x)));
}

/* ---- X-Macro Table for Primitive Elements ----
 * X(ENUM, C_TYPE, SIZE_BYTES, NAME) */
#define APL_ELEM_X(X) \
  X(APL_BOOL, uint8_t,   1,                "bool") \
  X(APL_I64,  int64_t,   8,                "i64")  \
  X(APL_F64,  double,    8,                "f64")  \
  X(APL_C128, AplC128,   sizeof(AplC128),  "c128") \
  X(APL_CHAR, uint32_t,  4,                "char") \
  X(APL_BIG,  AplBig *,  sizeof(AplBig *), "big")  \
  X(APL_BOX,  AplArray,  sizeof(AplArray), "box")

/* ---- Concise Typed Element Loop Generators ----
 * Generate homogeneous dense loops without duplicating indexing boilerplate. */
#define APL_MAP_F64(dst_arr, src_arr, expr_using_v) do { \
  double *_dst = (dst_arr)->owner ? (double *)(dst_arr)->owner->data : NULL; \
  DO((src_arr)->count, \
     double v = apl_read_f64_at((src_arr), APL_OFF((src_arr), i)); \
     double _r = (expr_using_v); \
     CHECK_FINITE(_r, "scalar op"); \
     _dst[i] = _r); \
} while (0)

#define APL_ZIP_F64(dst_arr, x_arr, xs, y_arr, ys, expr_using_xy) do { \
  double *_dst = (dst_arr)->owner ? (double *)(dst_arr)->owner->data : NULL; \
  DO((dst_arr)->count, \
     double x = apl_read_f64_at((x_arr), (xs) ? (x_arr)->origin : APL_OFF((x_arr), i)); \
     double y = apl_read_f64_at((y_arr), (ys) ? (y_arr)->origin : APL_OFF((y_arr), i)); \
     double _r = (expr_using_xy); \
     CHECK_FINITE(_r, "scalar op"); \
     _dst[i] = _r); \
} while (0)

#define APL_ZIP_C128(dst_arr, x_arr, xs, y_arr, ys, expr_using_xy) do { \
  AplC128 *_dst = (dst_arr)->owner ? (AplC128 *)(dst_arr)->owner->data : NULL; \
  DO((dst_arr)->count, \
     AplC128 x = apl_read_c128_at((x_arr), (xs) ? (x_arr)->origin : APL_OFF((x_arr), i)); \
     AplC128 y = apl_read_c128_at((y_arr), (ys) ? (y_arr)->origin : APL_OFF((y_arr), i)); \
     AplC128 _r = (expr_using_xy); \
     CHECK(c128_is_finite(_r), APL_ERR_DOMAIN, "DOMAIN ERROR: non-finite complex result"); \
     _dst[i] = _r); \
} while (0)

#endif /* AIR_APL_DSL_H */
