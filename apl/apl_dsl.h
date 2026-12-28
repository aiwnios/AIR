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

#include "jtckdint.h"
#include <limits.h>
#include <math.h>
#include <stdbool.h>
#include <stdint.h>

/* ---- Arthur Whitney / K-inspired Core Vocabulary ----
 * Compact, rhythmic type and control-flow shorthands (chosen to stay 100%
 * disjoint from air_dsl.h's I()/U()/F() IR immediate emitters). */
typedef uint8_t  B;   /* boolean / byte */
typedef int8_t   I8;  /* signed 8-bit int */
typedef int16_t  H;   /* signed 16-bit halfword */
typedef uint16_t UH;  /* unsigned 16-bit halfword */
typedef int32_t  W;   /* signed 32-bit word */
typedef uint32_t UW;  /* unsigned 32-bit word / bignum limb */
typedef int64_t  J;   /* signed 64-bit integer (classic K/J) */
typedef uint64_t UJ;  /* unsigned 64-bit word / bitset word */
typedef double   E;   /* IEEE-754 double float (classic K) */
typedef uint32_t C;   /* UTF-32 codepoint */
typedef void     V;   /* void (classic K) */
#define Z        static
#define ZI       static inline
#define R        return
#define P(c, x)  do { if (c) return (x); } while (0)
#define P_REL(c, a, x) do { if (c) { apl_release(&(a)); return (x); } } while (0)
#define SW(x)    switch (x)
#define CS(n,...) case n: { __VA_ARGS__; } break
#define CD       default:

/* Integer-width template dispatchers (collapse repeated 6-arm type switches). */
#define DISPATCH_INT(e, M) \
  SW(e) { CS(APL_BOOL, M(B)); CS(APL_I8, M(I8)); CS(APL_I16, M(H)); \
          CS(APL_I32, M(W)); CS(APL_I64, M(J)); CD break; }
#define DISPATCH_NARROW(e, M) \
  SW(e) { CS(APL_I8, M(I8)); CS(APL_I16, M(H)); CS(APL_I32, M(W)); \
          CS(APL_I64, M(J)); CD break; }

/* Array metadata & bit-vector shorthands. */
#define RANGE_SET(a, l, h) \
  do { if ((a)->owner) { (a)->owner->range_known = 1; (a)->owner->lo = (l); (a)->owner->hi = (h); } } while (0)
#define RANGE_BOOL(a)      RANGE_SET((a), 0, 1)
#define BIT_TAIL(n)        (((n) & 63u) ? ((UINT64_C(1) << ((n) & 63u)) - 1u) : ~UINT64_C(0))
#define IDIOM_DONE(ret)    do { ctx->stats.idiom_runs++; *handled = true; return (ret); } while (0)

/* ---- Control-flow & iteration combinators ---- */

/* Counted loops: `DO(n, ...)` binds `uint64_t i`; `DOK(k, n, ...)` binds `k`.
 * Variadic bodies let compound literals and multi-declarator statements pass
 * through unparenthesized without triggering macro-argument splitting. */
#define DO(n, ...) \
  do { for (uint64_t i = 0, _do_n = (uint64_t)(n); i < _do_n; ++i) { __VA_ARGS__; } } while (0)

#define DOK(k, n, ...) \
  do { for (uint64_t k = 0, _do_n_##k = (uint64_t)(n); k < _do_n_##k; ++k) { __VA_ARGS__; } } while (0)

#define DO_RANGE(k, lo, hi, ...) \
  do { for (uint64_t k = (uint64_t)(lo), _dr_hi_##k = (uint64_t)(hi); k < _dr_hi_##k; ++k) { __VA_ARGS__; } } while (0)

/* Reverse counted loops for Dyalog right-to-left folds (`i/k = n-1 .. 0`). */
#define DO_REV(n, ...) \
  do { for (uint64_t i = (uint64_t)(n); i-- > 0; ) { __VA_ARGS__; } } while (0)

#define DOK_REV(k, n, ...) \
  do { for (uint64_t k = (uint64_t)(n); k-- > 0; ) { __VA_ARGS__; } } while (0)

/* Iterate over axes `d = 0 .. rank-1` of array `a`. */
#define FOR_RANK(a, ...) \
  do { for (uint8_t d = 0; d < (a)->rank; ++d) { __VA_ARGS__; } } while (0)

#define MIN2(a, b) ((a) < (b) ? (a) : (b))
#define MAX2(a, b) ((a) > (b) ? (a) : (b))
#define SWAP_T(T, a, b) do { T _sw = (a); (a) = (b); (b) = _sw; } while (0)

/* Branch-prediction, branchless 3-way compare & portable C23 checked-int helpers
 * (CBQN h.h + Justine Tunney's jtckdint.h). */
#define LIKELY(x)   __builtin_expect(!!(x), 1)
#define RARE(x)     __builtin_expect(!!(x), 0)
#define ICMP(a, b)  (((a) > (b)) - ((a) < (b)))
#define ADD_ON(v,x) ckd_add(&(v), (v), (x))
#define SUB_ON(v,x) ckd_sub(&(v), (v), (x))
#define MUL_ON(v,x) ckd_mul(&(v), (v), (x))

/* Exact signed 64-bit interval arithmetic using portable C23 ckd_add/sub/mul.
 * Returns true iff the entire output interval [lo, hi] fits in int64_t. */
static inline bool apl_interval_add(int64_t xl, int64_t xh, int64_t yl, int64_t yh,
                                    int64_t *lo, int64_t *hi) {
  return !ckd_add(lo, xl, yl) && !ckd_add(hi, xh, yh);
}
static inline bool apl_interval_sub(int64_t xl, int64_t xh, int64_t yl, int64_t yh,
                                    int64_t *lo, int64_t *hi) {
  return !ckd_sub(lo, xl, yh) && !ckd_sub(hi, xh, yl);
}
static inline bool apl_interval_mul(int64_t xl, int64_t xh, int64_t yl, int64_t yh,
                                    int64_t *lo, int64_t *hi) {
  int64_t r0, r1, r2, r3;
  if (ckd_mul(&r0, xl, yl) || ckd_mul(&r1, xl, yh) ||
      ckd_mul(&r2, xh, yl) || ckd_mul(&r3, xh, yh))
    return false;
  *lo = MIN2(MIN2(r0, r1), MIN2(r2, r3));
  *hi = MAX2(MAX2(r0, r1), MAX2(r2, r3));
  return true;
}

/* Array buffer metadata flags (CBQN fl_squoze + Uiua ArrayFlags::SORTED_UP/DOWN). */
#define APL_FL_SQUEEZED ((uint8_t)(1u << 0)) /* already in minimal narrowest rep */
#define APL_FL_ASC      ((uint8_t)(1u << 1)) /* known sorted ascending (1D view) */
#define APL_FL_DSC      ((uint8_t)(1u << 2)) /* known sorted descending (1D view) */
#define APL_FL_F64_BOUND ((uint8_t)(1u << 3)) /* finite owner-wide exponent in f64_bound */
/* Grid bits have meaning only on F64 owners. No descriptor/header growth. */
#define APL_FL_GRID     ((uint8_t)(1u << 4)) /* whole-owner grid trial cached */
#define APL_FL_GRID_NEG ((uint8_t)(1u << 5)) /* may contain negative numbers */
#define APL_FL_GRID_ZERO ((uint8_t)(1u << 6)) /* may contain +0 */
#define HAS_FL(a, fl)   ((a)->owner && ((a)->owner->flags & (fl)) && (a)->contiguous)
#define SET_FL(a, fl)   do { if ((a)->owner) (a)->owner->flags |= (fl); } while (0)
#define CLR_FL(a, fl)   do { if ((a)->owner) (a)->owner->flags &= (uint8_t)~(fl); } while (0)

/* Fast-path strided/contiguous byte offset helpers. */
#define APL_OFF(a, idx) \
  ((a)->contiguous ? ((a)->origin + (int64_t)(idx) * (int64_t)apl_elem_size((a)->elem)) \
                   : (int64_t)apl_linear_to_offset((a), (idx)))

#define APL_OFF_BCAST(a, is_sc, idx) \
  ((is_sc) ? (a)->origin : APL_OFF((a), (idx)))

/* ---- Typed Array Accessors & Ownership Predicates ---- */

#define PTR_BIT(a)  ((uint64_t *)((a)->owner ? (a)->owner->data : NULL))
#define PTR_BOOL(a) ((uint8_t *)((a)->owner ? (a)->owner->data : NULL))
#define PTR_I8(a)   ((int8_t *)((a)->owner ? (a)->owner->data : NULL))
#define PTR_I16(a)  ((int16_t *)((a)->owner ? (a)->owner->data : NULL))
#define PTR_I32(a)  ((int32_t *)((a)->owner ? (a)->owner->data : NULL))
#define PTR_I64(a)  ((int64_t *)((a)->owner ? (a)->owner->data : NULL))
#define PTR_F64(a)  ((double *)((a)->owner ? (a)->owner->data : NULL))
#define PTR_C128(a) ((AplC128 *)((a)->owner ? (a)->owner->data : NULL))
#define PTR_CHAR(a) ((uint32_t *)((a)->owner ? (a)->owner->data : NULL))
#define PTR_BIG(a)  ((AplBig **)((a)->owner ? (a)->owner->data : NULL))
#define PTR_BIGF(a) ((AplBigFloat **)((a)->owner ? (a)->owner->data : NULL))
#define PTR_BOX(a)  ((AplArray *)((a)->owner ? (a)->owner->data : NULL))

#define AT_BIT(a, off)  ((uint8_t)(((a)->owner->data[(uint64_t)(off) >> 3] >> ((uint64_t)(off) & 7u)) & 1u))
#define AT_BOOL(a, off) (*(const uint8_t *)((a)->owner->data + (off)))
#define AT_I8(a, off)   (*(const int8_t *)((a)->owner->data + (off)))
#define AT_I16(a, off)  (*(const int16_t *)((a)->owner->data + (off)))
#define AT_I32(a, off)  (*(const int32_t *)((a)->owner->data + (off)))
#define AT_I64(a, off)  (*(const int64_t *)((a)->owner->data + (off)))
#define AT_F64(a, off)  (*(const double *)((a)->owner->data + (off)))
#define AT_C128(a, off) (*(const AplC128 *)((a)->owner->data + (off)))
#define AT_CHAR(a, off) (*(const uint32_t *)((a)->owner->data + (off)))
#define AT_BIG(a, off)  (*(AplBig *const *)((a)->owner->data + (off)))
#define AT_BIGF(a, off) (*(AplBigFloat *const *)((a)->owner->data + (off)))
#define AT_BOX(a, off)  (*(const AplArray *)((a)->owner->data + (off)))

ZI void apl_set_bit(uint8_t *data, uint64_t bi, uint8_t v) {
  uint8_t m = (uint8_t)(1u << (bi & 7u));
  if (v) data[bi >> 3] |= m;
  else   data[bi >> 3] &= (uint8_t)~m;
}

ZI uint64_t apl_bit_words(uint64_t n) { return n ? ((n + 63u) >> 6) : 0u; }

#define IS_SCALAR(a) ((a)->count == 1)
#define IS_VEC(a)    ((a)->rank == 1)
#define IS_MAT(a)    ((a)->rank == 2)
#define IS_EMPTY(a)  ((a)->count == 0)

/* Refcount-1 exclusive ownership check (J `ACIPISOK` / ngn/k `rc==1` style):
 * safe to mutate the backing buffer in place with zero allocation! */
#define IS_OWNED(a) \
  ((a) != NULL && (a)->owner != NULL && (a)->owner->refs == 1u && \
   (a)->contiguous && (a)->origin == 0)

#define IS_BOOL(e)      ((e) <= APL_BOOL)
#define IS_INT(e)       ((e) <= APL_I64)
#define IS_EXACT_INT(e) ((e) <= APL_I64 || (e) == APL_BIG)
#define IS_REAL(e)      ((e) <= APL_F64 || (e) == APL_BIG || (e) == APL_BIGF)
#define IS_NUM(e)       ((e) != APL_CHAR && (e) != APL_BOX)

/* ---- Status propagation & domain guards ---- */

#define TRY(expr) \
  do { AplStatus _st = (expr); if (_st != APL_OK) return _st; } while (0)

#define TRY_OR(expr, ...) \
  do { AplStatus _st = (expr); if (_st != APL_OK) { __VA_ARGS__; return _st; } } while (0)

#define TRY_REL(expr, a)     TRY_OR((expr), apl_release(a))
#define TRY_REL2(expr, a, b) TRY_OR((expr), apl_release(a); apl_release(b))
#define TRY_H(expr)          TRY_OR((expr), *handled = true)
#define TRY_H_REL(expr, a)   TRY_OR((expr), apl_release(a); *handled = true)
#define TRY_H_REL2(expr,a,b) TRY_OR((expr), apl_release(a); apl_release(b); *handled = true)

#define REL(a)         apl_release(&(a))
#define REL2(a, b)     do { apl_release(&(a)); apl_release(&(b)); } while (0)
#define REL3(a, b, c)  do { apl_release(&(a)); apl_release(&(b)); apl_release(&(c)); } while (0)
#define COPY_SHAPE(dst_ext, src) FOR_RANK((src), (dst_ext)[d] = (src)->extent[d])

#define FAIL_OUT(out, code, ...) \
  do { apl_release(out); return apl_set_err(ctx, (code), __VA_ARGS__); } while (0)

#define CHECK(cond, code, ...) \
  do { if (!(cond)) return apl_set_err(ctx, (code), __VA_ARGS__); } while (0)

#define CHECK_OOM(ptr) \
  CHECK((ptr) != NULL, APL_ERR_OOM, "WS FULL")

#define CHECK_DOMAIN(cond, ...) \
  CHECK((cond), APL_ERR_DOMAIN, __VA_ARGS__)

#define CHECK_LENGTH(cond, ...) \
  CHECK((cond), APL_ERR_LENGTH, __VA_ARGS__)

#define CHECK_RANK(cond, ...) \
  CHECK((cond), APL_ERR_RANK, __VA_ARGS__)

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
 * X(ENUM, C_TYPE, SIZE_UNIT, NAME) — for APL_BIT, SIZE_UNIT is 1 bit. */
#define APL_ELEM_X(X) \
  X(APL_BIT,  uint8_t,       1,                     "bit")  \
  X(APL_BOOL, uint8_t,       1,                     "bool") \
  X(APL_I8,   int8_t,        1,                     "i8")   \
  X(APL_I16,  int16_t,       2,                     "i16")  \
  X(APL_I32,  int32_t,       4,                     "i32")  \
  X(APL_I64,  int64_t,       8,                     "i64")  \
  X(APL_F64,  double,        8,                     "f64")  \
  X(APL_C128, AplC128,       sizeof(AplC128),       "c128") \
  X(APL_CHAR, uint32_t,      4,                     "char") \
  X(APL_BIG,  AplBig *,      sizeof(AplBig *),      "big")  \
  X(APL_BIGF, AplBigFloat *, sizeof(AplBigFloat *), "bigf") \
  X(APL_BOX,  AplArray,      sizeof(AplArray),      "box")

/* ---- Concise Typed Element Loop Generators ----
 * Generate homogeneous dense loops without duplicating indexing boilerplate. */
#define APL_MAP_F64(dst_arr, src_arr, expr_using_v) do { \
  double *_dst = PTR_F64(dst_arr); \
  DO((src_arr)->count, \
     double v = apl_read_f64_at((src_arr), APL_OFF((src_arr), i)); \
     double _r = (expr_using_v); \
     CHECK_FINITE(_r, "scalar op"); \
     _dst[i] = _r); \
} while (0)

#define APL_ZIP_F64(dst_arr, x_arr, xs, y_arr, ys, expr_using_xy) do { \
  double *_dst = PTR_F64(dst_arr); \
  DO((dst_arr)->count, \
     double x = apl_read_f64_at((x_arr), APL_OFF_BCAST((x_arr), (xs), i)); \
     double y = apl_read_f64_at((y_arr), APL_OFF_BCAST((y_arr), (ys), i)); \
     double _r = (expr_using_xy); \
     CHECK_FINITE(_r, "scalar op"); \
     _dst[i] = _r); \
} while (0)

#define APL_ZIP_C128(dst_arr, x_arr, xs, y_arr, ys, expr_using_xy) do { \
  AplC128 *_dst = PTR_C128(dst_arr); \
  DO((dst_arr)->count, \
     AplC128 x = apl_read_c128_at((x_arr), APL_OFF_BCAST((x_arr), (xs), i)); \
     AplC128 y = apl_read_c128_at((y_arr), APL_OFF_BCAST((y_arr), (ys), i)); \
     AplC128 _r = (expr_using_xy); \
     CHECK_DOMAIN(c128_is_finite(_r), "DOMAIN ERROR: non-finite complex result"); \
     _dst[i] = _r); \
} while (0)

#define APL_ZIP_BIGF(dst_arr, x_arr, xs, y_arr, ys, prec, fn_call) do { \
  AplBigFloat **_dst = PTR_BIGF(dst_arr); \
  DO((dst_arr)->count, \
     AplBigFloat *bx = apl_read_bigf_at((x_arr), APL_OFF_BCAST((x_arr), (xs), i), (prec)); \
     AplBigFloat *by = apl_read_bigf_at((y_arr), APL_OFF_BCAST((y_arr), (ys), i), (prec)); \
     AplBigFloat *_r = (bx && by) ? (fn_call) : NULL; \
     apl_bigf_release(bx); apl_bigf_release(by); \
     if (!_r) { apl_release(dst_arr); return apl_set_err(ctx, APL_ERR_DOMAIN, "DOMAIN ERROR"); } \
     _dst[i] = _r); \
} while (0)

#endif /* AIR_APL_DSL_H */
