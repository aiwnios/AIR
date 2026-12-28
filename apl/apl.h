/* AIRPL: Dyalog-referenced dense numeric APL frontend targeting AIR.
 *
 * Design overview:
 *  - Rectangular homogeneous dense arrays (bool 0/1 byte, I64, F64, rank 0..8)
 *    with signed byte strides for zero-copy transpose, reverse, and broadcast.
 *  - Full UTF-8 APL glyphs plus clean ASCII spellings (no J digraphs) and
 *    first-class Dyalog trains (forks, atops, A-trains, N-trains).
 *  - No second SSA IR: the parser builds a flat slab-indexed AST, the planner
 *    annotates a flat per-kernel node table with 8-byte leaf axis_map[8]
 *    projections and MDH per-axis combine laws, and the emitter constructs
 *    canonical AirFunction loops directly for air_compile_detailed().
 *  - Zero linked lists in hot runtime tables: variables and compiled kernels
 *    use flat open-addressed tables guarded by arrays of 32-bit Bloom filters.
 */
#ifndef AIR_APL_H
#define AIR_APL_H

#include "air/air.h"
#include "apl_dsl.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#ifdef __cplusplus
extern "C" {
#endif

#define APL_MAX_RANK 8
#define APL_AXIS_NONE ((int8_t)-1)
#define APL_AXIS_IOTA ((int8_t)-2)

typedef enum {
  APL_BIT  = 0, /* 1-bit packed (64 bools/uint64_t; origin & stride in BITS!) */
  APL_BOOL = 1, /* 1B: canonical 0 or 1 byte */
  APL_I8   = 2, /* 1B: signed 8-bit integer */
  APL_I16  = 3, /* 2B: signed 16-bit integer */
  APL_I32  = 4, /* 4B: signed 32-bit integer */
  APL_I64  = 5, /* 8B: signed 64-bit integer */
  APL_F64  = 6, /* 8B: IEEE-754 double */
  APL_C128 = 7, /* 16B: complex double {re, im} (e.g. 3J4) */
  APL_CHAR = 8, /* 4B: UTF-32 Unicode scalar value ('hello') */
  APL_BIG  = 9, /* 8B: refcounted AplBig* arbitrary-precision integer */
  APL_BIGF = 10,/* 8B: refcounted AplBigFloat* arbitrary-precision float */
  APL_BOX  = 11,/* sizeof(AplArray): nested/boxed array element (⊂, ragged ¨) */
} AplElem;

/* Choose minimal narrow byte-addressed integer width for a known [lo, hi] range
 * on bulk arrays (count >= 64); boolean comparisons/logic emit APL_BIT directly. */
ZI B apl_narrow_int_elem(J lo, J hi, UJ count) {
  if (count < 64u) R APL_I64;
  if (lo >= INT8_MIN  && hi <= INT8_MAX)  R APL_I8;
  if (lo >= INT16_MIN && hi <= INT16_MAX) R APL_I16;
  if (lo >= INT32_MIN && hi <= INT32_MAX) R APL_I32;
  R APL_I64;
}

typedef struct AplBig {
  uint32_t refs;
  uint8_t neg;    /* 0 = non-negative, 1 = strictly negative (never -0) */
  uint32_t len;   /* active base-2^32 limbs (0 == numeric zero) */
  uint32_t limbs[];
} AplBig;

/* Arbitrary-precision binary floating point: (-1)^neg * mant * 2^exp2.
 * `mant` is normalized so its top bit aligns with `prec_bits`, or NULL/zero
 * when value == 0. Promotes transparently on F64 overflow (1e308 * 10, *1000). */
typedef struct AplBigFloat {
  uint32_t refs;
  uint8_t neg;
  uint32_t prec;  /* mantissa precision in bits (default 256) */
  int64_t exp2;   /* binary exponent applied to mant */
  AplBig *mant;   /* non-negative exact integer mantissa (NULL == 0.0) */
} AplBigFloat;

typedef struct AplCtx AplCtx;
typedef struct AirTierEntry AirTierEntry;

typedef enum {
  APL_OK = 0,
  APL_ERR_SYNTAX,
  APL_ERR_DOMAIN,
  APL_ERR_LENGTH,
  APL_ERR_RANK,
  APL_ERR_INDEX,
  APL_ERR_VALUE,
  APL_ERR_OVERFLOW,
  APL_ERR_LIMIT,
  APL_ERR_OOM,
  APL_ERR_UNSUPPORTED,
} AplStatus;

/* Refcounted homogeneous payload buffer backed by AplCtx's size-class pool.
 * Storing lazy exact min/max bounds (`lo`, `hi`) on integer buffers lets the
 * AIR emitter prove I64 pointwise/reduction loops overflow-free without adding
 * per-element overflow branches inside hot loops. When `refs` drops to 0,
 * pooled buffers return straight to `pool_ctx->pool` (O(1), zero malloc/free). */
typedef struct AplBuf {
  uint32_t refs;
  uint8_t elem;
  uint8_t range_known; /* 1 if lo..hi bounds every element in this buffer */
  uint8_t flags;       /* APL_FL_SQUEEZED | APL_FL_ASC | APL_FL_DSC | APL_FL_F64_BOUND */
  uint8_t pool_bucket; /* 0..APL_POOL_BUCKETS-1, or 0xFF if unpooled */
  AplCtx *pool_ctx;    /* owning context pool (NULL if detached/unpooled) */
  size_t cap_bytes;
  uint64_t nelems;     /* initialized elements (used by BIG/BIGF/BOX release) */
  union {
    int64_t lo;       /* integer range lower bound */
    uint64_t f64_grid; /* cached normalized grid, meaningful only with APL_FL_GRID */
  };
  union {
    int64_t hi; /* only meaningful for integer range_known */
    /* Only valid for F64 with APL_FL_F64_BOUND and !range_known.
     * Stores 1 + conservative owner exponent, without growing AplBuf. */
    int64_t f64_bound;
  };
  uint8_t data[];
} AplBuf;

/* Runtime array descriptor. Views share `owner` via signed byte strides;
 * stride == 0 marks scalar/singleton read broadcast and is never writable. */
typedef struct {
  AplBuf *owner;
  int64_t origin;                /* byte offset relative to owner->data */
  uint64_t count;                /* total logical elements (product of extent) */
  uint64_t extent[APL_MAX_RANK];
  int64_t stride[APL_MAX_RANK];  /* signed byte strides */
  uint8_t rank;
  uint8_t elem;                  /* AplElem */
  uint8_t contiguous;            /* 1 iff standard row-major positive unit layout */
} AplArray;

typedef enum {
  /* Data & binding nodes */
  APL_N_NONE = 0,
  APL_N_LITERAL,    /* owns an AplArray constant (scalar or vector strand) */
  APL_N_VAR,        /* variable reference (array or named function/train) */
  APL_N_ASSIGN,     /* name <- rhs (value or function/train binding) */
  APL_N_SEQ,        /* diamond-separated statements `a ⋄ b` */

  /* Function expressions (first-class so trains compose naturally) */
  APL_N_PRIM,       /* primitive verb identified by AplPrim */
  APL_N_DERIVED1,   /* monadic operator: f/  f⌿  f\  f⍀  f⍨  f¨ */
  APL_N_DERIVED2,   /* dyadic operator:  f.g  ∘.g  f⍤r  f∘g  A∘f  f∘B */
  APL_N_TRAIN2,     /* 2-train atop: (f g) */
  APL_N_TRAIN3,     /* 3-train fork or A-train: (f g h) or (A g h) */
  APL_N_DFN,        /* dfn `{ body }` (a = body root, flags = 0) */
  APL_N_GUARD,      /* dfn guard `cond : result` (a = cond, b = result) */
  APL_N_DFN_ARG,    /* dfn arg: flags 0=⍵/w, 1=⍺/a, 2=∇/rec self-fn */

  /* Function applications */
  APL_N_MONAD,      /* fn y */
  APL_N_DYAD,       /* x fn y */
  APL_N_INDEX,      /* y[i] (vector / scalar indexing) */
  APL_N_STRAND,     /* general nested strand `(1 2) (3 4 5)` -> APL_BOX vector */
  APL_N_INDEX_AXES, /* X[s1;s2;...] with a linked list of axis selectors in b */
  APL_N_SUBSCRIPT,  /* a: optional selector (zero means full axis); b: next */
  APL_N_INDEX_SET,  /* a: index expression on a named array; b: RHS */
} AplNodeKind;

typedef enum {
  APL_P_NONE = 0,
  /* Scalar arithmetic & logic */
  APL_P_ADD,        /* +   conjugate / plus */
  APL_P_SUB,        /* -   negate / minus */
  APL_P_MUL,        /* × * signum / times */
  APL_P_DIV,        /* ÷ % reciprocal / divide */
  APL_P_POW,        /* ⋆ ** exp / power */
  APL_P_LOG,        /* ⍟ ln ln / log base */
  APL_P_MIN,        /* ⌊ min floor / min */
  APL_P_MAX,        /* ⌈ max ceil / max */
  APL_P_MOD,        /* | abs abs / residue */
  APL_P_LT,         /* < */
  APL_P_LE,         /* ≤ <= */
  APL_P_EQ,         /* = */
  APL_P_GE,         /* ≥ >= */
  APL_P_GT,         /* > */
  APL_P_NE,         /* ≠ != */
  APL_P_AND,        /* ∧ and */
  APL_P_OR,         /* ∨ or */
  APL_P_NOT,        /* ~ not (monadic) */

  /* Structural & selection */
  APL_P_RHO,        /* ⍴ rho   shape / reshape */
  APL_P_IOTA,       /* ⍳ iota  index generator / index-of */
  APL_P_COMMA,      /* ,       ravel / catenate */
  APL_P_CATFIRST,   /* ⍪ table table (monadic) / catenate-first (dyadic) */
  APL_P_MEMBER,     /* ∊ in    enlist (monadic) / member-of (dyadic) */
  APL_P_TRANSPOSE,  /* ⍉ tr    transpose */
  APL_P_REVERSE,    /* ⌽ rev   reverse / rotate (last axis) */
  APL_P_REVERSE1,   /* ⊖       reverse / rotate (first axis) */
  APL_P_TALLY,      /* ≢ tally leading-axis count */
  APL_P_TAKE,       /* ↑ take  first / take */
  APL_P_DROP,       /* ↓ drop  drop */
  APL_P_RIGHT,      /* ⊢ right identity / right */
  APL_P_LEFT,       /* ⊣ left  identity / left */
  APL_P_FIRST,      /* ⊃ first/disclose first element or unbox */
  APL_P_ENCLOSE,    /* ⊂ box/enclose    enclose array into rank-0 box */
  APL_P_MATCH,      /* ≡ match/depth    depth (monadic) / structural match (dyadic) */
  APL_P_GRADE_UP,   /* ⍋ grade          grade up (ascending permutation) */
  APL_P_GRADE_DOWN, /* ⍒ gradedown grade down (descending permutation) */
  APL_P_COMPRESS,   /* / (dyadic with array left operand: replicate/compress) */
  APL_P_COMPRESS1,  /* ⌿ (dyadic first-axis replicate/compress) */
  APL_P_FOREIGN_CALL,   /* AIRPL-specific explicit ⎕FCALL binding */
  APL_P_WHERE,      /* ⍸ Where */
  APL_P_UNIQUE,     /* ∪ Unique */
  APL_P_NUB_COUNT,  /* ⍧ Extended Nub Sieve / Count In */
  APL_P_INTERSECTION, /* ∩ Intersection */
  APL_P_NAME_CLASS, APL_P_NAME_LIST,
} AplPrim;

typedef enum {
  APL_OP_NONE = 0,
  APL_OP_REDUCE,    /* f/ */
  APL_OP_REDUCE1,   /* f⌿ */
  APL_OP_SCAN,      /* f\ */
  APL_OP_SCAN1,     /* f⍀ */
  APL_OP_COMMUTE,   /* f⍨ / f self */
  APL_OP_EACH,      /* f¨ / f each */
  APL_OP_INNER,     /* f.g */
  APL_OP_OUTER,     /* ∘.g / o.g */
  APL_OP_RANK,      /* f⍤r / f rank r */
  APL_OP_BESIDE,    /* f∘g / A∘f / f∘B */
  APL_OP_OVER,      /* f⍥g, preprocess both arguments with g */
  APL_OP_BEHIND,    /* f⍛g, preprocess the left argument with f */
} AplMod;

/* MDH per-axis combine laws governing whether an axis may be tiled, vectorized,
 * or partially reduced without violating Dyalog numeric semantics. */
typedef enum {
  APL_COMB_CONCAT = 0,    /* independent output cells */
  APL_COMB_ORDERED_FOLD,  /* strict sequential fold (e.g. strict FP or -/) */
  APL_COMB_ASSOC_ORDERED, /* associative, preserve block order */
  APL_COMB_ASSOC_COMM,    /* associative + commutative (safe for SIMD accum) */
} AplCombineLaw;

typedef uint32_t AplExprId;

/* Flat AST node stored in a contiguous vector inside AplAst (zero linked lists). */
typedef struct {
  uint8_t kind;     /* AplNodeKind */
  uint8_t prim;     /* AplPrim (for APL_N_PRIM) */
  uint8_t mod;      /* AplMod  (for APL_N_DERIVED1/2) */
  uint8_t flags;
  AplExprId a, b, c;
  uint32_t name_hash;
  const char *name; /* interned/owned variable name */
  AplArray lit;     /* payload for APL_N_LITERAL */
} AplNode;

typedef struct {
  AplNode *nodes;
  uint32_t len, cap;
  char **strings;
  uint32_t nstrings, string_cap;
} AplAst;

/* Bound workspace entry: either a dense array value or a saved function/train. */
typedef struct {
  const char *name;
  uint32_t hash;
  uint8_t is_func;
  AplArray val;
  AplAst fn_ast;
  AplExprId fn_root;
} AplBinding;

/* Compiled native AIR kernel cached in a flat open-addressed table. */
typedef struct {
  uint64_t key_hash;
  uint32_t key_len;
  /* Common keys stay inline. Only unusually large fused DAGs own a suffix-
   * inclusive heap key; key_len selects the active member. */
  union { uint8_t key_bytes[96]; uint8_t *long_key; };
  void *code_rx;
  size_t code_size;
  AirTierEntry *tier_entry; /* non-NULL when compiled through AIR's T0/T1/T2 JIT */
  uint64_t calls;
  uint8_t kind;          /* 0=map, 1=reduce, 2=matmul, 3=scan, 4=compress */
} AplKernelEntry;

/* Runtime policy & diagnostics statistics. */
typedef struct {
  uint64_t jit_compiles;
  uint64_t jit_cache_hits;
  uint64_t jit_runs;
  uint64_t simd_runs;
  uint64_t rank_runs;
  uint64_t idiom_runs;
  uint64_t ref_fallbacks;
  uint64_t fused_ops;
  uint64_t pool_hits;      /* O(1) recycled buffer allocations (zero malloc) */
  uint64_t inplace_reuses; /* refcount-1 in-place buffer mutations */
  uint64_t squeezes;       /* auto-unbox / narrowing squeezes (BOX->flat, BIG->I64) */
  uint64_t inferred_big;   /* expressions statically routed to APL_BIG upfront */
  uint64_t inferred_bigf;  /* expressions statically routed to APL_BIGF upfront */
  uint64_t t0_compiles;    /* AIR Tier-0 baseline compiles */
  uint64_t t1_promos;      /* AIR Tier-1 warm optimizing compiles/promotions */
  uint64_t t2_promos;      /* AIR Tier-2 hot PGO/e-graph promotions */
  uint64_t t3_promos;      /* AIR Tier-3 aggressive unroll/LICM/e-graph promotions */
  uint64_t cross_ssa_hits; /* kernels compiled via AIR_CROSS_SSA / AIR_CROSS_SSA_SIMD */
  uint64_t sorted_hits;    /* O(1)/O(log n) shortcuts from APL_FL_ASC/DSC flags */
  uint64_t zcopy_slices;   /* Uiua-style O(1) zero-copy take/drop slices */
  uint64_t planned_bytes;  /* cumulative per-line working-set bytes predicted */
  double compile_ms;
} AplStats;

/* Upfront algebraic type, range, bit-width & shape-size inference fact
 * (inspired by Star's ε(s) shape algebra + J/CBQN type lattice). */
typedef struct {
  uint8_t elem;         /* predicted AplElem (BOOL..BOX) */
  bool known_elem;      /* true if element representation is statically known */
  bool exact_range;     /* true if [lo, hi] bounds exact I64 output */
  int64_t lo, hi;
  uint32_t max_bits;    /* upper bound on integer magnitude bit-width */
  bool overflows_i64;   /* statically predicted to exceed 63-bit signed integer */
  bool overflows_f64;   /* statically predicted to exceed IEEE-754 DBL_MAX */
  bool known_shape;     /* true if rank + total element count are known upfront */
  uint8_t rank;
  uint64_t count;
  uint64_t est_bytes;   /* estimated peak working bytes for this subtree */
} AplTypeFact;

/* Flat power-of-2 size-class buffer recycling pool (64B .. 32MB, zero linked lists). */
#define APL_POOL_MIN_SHIFT 6   /* 64 bytes */
#define APL_POOL_BUCKETS   20  /* 2^6 (64B) .. 2^25 (32MB) */
#define APL_POOL_SLOTS     8

typedef struct {
  AplBuf *slots[APL_POOL_BUCKETS][APL_POOL_SLOTS];
  uint8_t count[APL_POOL_BUCKETS];
} AplBufPool;

#define APL_BLOOM_WORDS 64
#define APL_MAX_DFN_DEPTH 256
#define APL_MAX_DFN_LOCALS 16

typedef struct {
  const char *name;
  uint32_t hash;
  AplArray val;
  const AplAst *lazy_ast; /* non-NULL iff deferred pure pointwise dfn local */
  AplExprId lazy_expr;
  bool is_lazy;
} AplDfnLocal;

/* Flat call frame for dfn execution (zero heap-chased scope chains). */
typedef struct {
  const AplAst *ast;
  AplExprId dfn_id;
  AplArray omega;
  AplArray alpha;
  bool has_alpha;
  uint8_t nlocals;
  AplDfnLocal locals[APL_MAX_DFN_LOCALS];
} AplDfnFrame;

typedef struct AplCtx {
  /* Open-addressed workspace bindings + 32-bit blocked Bloom filter. */
  AplBinding *vars;
  uint32_t var_cap, var_len;
  uint32_t var_bloom[APL_BLOOM_WORDS];

  /* Open-addressed compiled AIR kernel cache + 32-bit blocked Bloom filter. */
  AplKernelEntry *kernels;
  uint32_t kernel_cap, kernel_len;
  uint32_t kernel_bloom[APL_BLOOM_WORDS];

  /* Flat dfn lexical call stack (allocated lazily on first dfn call). */
  AplDfnFrame *dfn_stack;
  uint32_t dfn_depth;
  bool dfn_returned;

  /* Flat power-of-2 buffer pool for zero-malloc per-line & loop reuse. */
  AplBufPool pool;

  /* Language & codegen policy. */
  int io;                /* ⎕IO index origin: 1 (Dyalog default) or 0 */
  double ct;             /* ⎕CT comparison tolerance: 1e-14 (Dyalog default), 0 = exact */
  uint32_t bigf_prec;    /* BigFloat mantissa precision in bits (default 256) */
  bool fast_math;        /* opt-in wrapping I64 & skip post-kernel finiteness checks */
  bool dyalog_vector_fold; /* default left order for primitive +/ and ×/ on simple numeric vectors */
  bool strict_fp_fold;   /* opt-in legacy scalar right-fold FP reductions */
  bool auto_bignum;      /* auto-promote overflowing I64->BIG and F64->BIGF (default: true) */
  bool dyalog_promote;   /* fallback: promote I64 overflow to F64 when auto_bignum=false */
  bool use_jit;          /* enable AIR JIT fusion (1 default, 0 for ref oracle) */
  bool use_tiered_jit;   /* use AIR's multi-tier T0->T1->T2 JIT (1 default) */
  bool use_cross_ssa;    /* opt-out on x64 SysV / opt-in on AArch64: AirCross */
  bool use_cross_ssa_simd; /* enable typed SIMD residency in AirCross */
  bool cross_ssa_explicit; /* explicitly toggled via CLI/env */
  bool use_idioms;       /* enable APLcart/Dyalog idiom rewrites (1 default) */
  bool force_jit;        /* bypass tiny-array threshold (for differential tests) */
  bool quad_printed;     /* true iff top-level `⎕←` already printed the statement result */
  bool shy_result;       /* suppress implicit echo of a bare indexed assignment */
  uint64_t jit_min_elems;/* threshold above which JIT compiles (default 64) */

  AplStats stats;
  char err[256];
  struct AplForeignBinding *foreign; /* startup-authorized handle list, NULL by default */
} AplCtx;

/* Direct C callers may set older fast_math/strict_fp_fold fields independently. */
static inline bool apl_ordered_vector_fold(const AplCtx *ctx) {
  return ctx->dyalog_vector_fold && !ctx->strict_fp_fold && !ctx->fast_math;
}

/* Context lifecycle */
void apl_ctx_init(AplCtx *ctx);
void apl_ctx_dispose(AplCtx *ctx);
AplStatus apl_set_err(AplCtx *ctx, AplStatus st, const char *fmt, ...);

/* Array runtime & memory pool (array.c) */
size_t apl_elem_size(uint8_t elem);
const char *apl_elem_name(uint8_t elem);
AplArray apl_empty_array(void);
void apl_retain(AplArray *a);
void apl_release(AplArray *a);
void apl_pool_prewarm(AplCtx *ctx, size_t bytes, uint8_t slots);
void apl_pool_drain(AplCtx *ctx);
AplStatus apl_alloc(AplCtx *ctx, uint8_t elem, uint8_t rank,
                    const uint64_t *extent, AplArray *out);
AplStatus apl_alloc_reuse(AplCtx *ctx, uint8_t elem, uint8_t rank,
                          const uint64_t *extent, AplArray *reuse_cand,
                          AplArray *out);
AplStatus apl_squeeze(AplCtx *ctx, AplArray *a);
AplStatus apl_scalar_bool(AplCtx *ctx, uint8_t v, AplArray *out);
AplStatus apl_scalar_i64(AplCtx *ctx, int64_t v, AplArray *out);
AplStatus apl_scalar_f64(AplCtx *ctx, double v, AplArray *out);
AplStatus apl_scalar_c128(AplCtx *ctx, AplC128 v, AplArray *out);
AplStatus apl_scalar_char(AplCtx *ctx, uint32_t cp, AplArray *out);
AplStatus apl_scalar_big(AplCtx *ctx, AplBig *b, AplArray *out);
AplStatus apl_scalar_bigf(AplCtx *ctx, AplBigFloat *bf, AplArray *out);
AplStatus apl_clone_contiguous(AplCtx *ctx, const AplArray *in, AplArray *out);
AplStatus apl_promote_elem(AplCtx *ctx, const AplArray *in, uint8_t target_elem,
                           AplArray *out);
void apl_update_i64_range(AplArray *a);
uint64_t apl_linear_to_offset(const AplArray *a, uint64_t linear_idx);
double apl_read_f64_at(const AplArray *a, int64_t byte_off);
int64_t apl_read_i64_at(const AplArray *a, int64_t byte_off);
AplC128 apl_read_c128_at(const AplArray *a, int64_t byte_off);
AplBig *apl_read_big_at(const AplArray *a, int64_t byte_off);
AplBigFloat *apl_read_bigf_at(const AplArray *a, int64_t byte_off, uint32_t prec);
bool apl_is_same_shape(const AplArray *a, const AplArray *b);
bool apl_arrays_equal(const AplArray *a, const AplArray *b, double tol);
bool apl_arrays_match(const AplArray *a, const AplArray *b, double ct);
int64_t apl_array_depth(const AplArray *a);
void apl_print(FILE *out, const AplArray *a);

/* Zero-dependency arbitrary-precision bignum & bigfloat engine (bignum.c) */
AplBig *apl_big_retain(AplBig *b);
void apl_big_release(AplBig *b);
AplBig *apl_big_from_u64(uint64_t v);
AplBig *apl_big_from_i64(int64_t v);
AplBig *apl_big_from_dec(const char *digits, size_t n, bool neg);
AplBig *apl_big_neg(const AplBig *a);
AplBig *apl_big_abs(const AplBig *a);
uint32_t apl_big_bitlen(const AplBig *a);
int apl_big_cmp(const AplBig *a, const AplBig *b);
double apl_big_to_f64(const AplBig *b);
bool apl_big_to_i64(const AplBig *b, int64_t *out);
uint64_t apl_big_hash(const AplBig *b);
AplBig *apl_big_add(const AplBig *a, const AplBig *b);
AplBig *apl_big_sub(const AplBig *a, const AplBig *b);
AplBig *apl_big_mul(const AplBig *a, const AplBig *b);
bool apl_big_divmod(const AplBig *num, const AplBig *den,
                    AplBig **q_out, AplBig **r_out);
AplBig *apl_big_pow_u64(const AplBig *base, uint64_t exp);
AplBig *apl_big_mod_euclid(const AplBig *d, const AplBig *x);
void apl_big_print(FILE *out, const AplBig *b);
void apl_big_last_oom(size_t *need_bytes, size_t *limit_bytes);

AplBigFloat *apl_bigf_retain(AplBigFloat *bf);
void apl_bigf_release(AplBigFloat *bf);
AplBigFloat *apl_bigf_from_f64(double v, uint32_t prec);
AplBigFloat *apl_bigf_from_big(const AplBig *b, uint32_t prec);
AplBigFloat *apl_bigf_neg(const AplBigFloat *a);
AplBigFloat *apl_bigf_abs(const AplBigFloat *a);
int apl_bigf_cmp(const AplBigFloat *a, const AplBigFloat *b);
bool apl_bigf_ct_eq(const AplBigFloat *a, const AplBigFloat *b, double ct);
double apl_bigf_to_f64(const AplBigFloat *bf);
uint64_t apl_bigf_hash(const AplBigFloat *bf);
AplBigFloat *apl_bigf_add(const AplBigFloat *a, const AplBigFloat *b, uint32_t prec);
AplBigFloat *apl_bigf_sub(const AplBigFloat *a, const AplBigFloat *b, uint32_t prec);
AplBigFloat *apl_bigf_mul(const AplBigFloat *a, const AplBigFloat *b, uint32_t prec);
AplBigFloat *apl_bigf_div(const AplBigFloat *a, const AplBigFloat *b, uint32_t prec);
AplBigFloat *apl_bigf_pow_i64(const AplBigFloat *base, int64_t exp, uint32_t prec);
AplBigFloat *apl_bigf_exp_f64(double x, uint32_t prec);
AplBigFloat *apl_bigf_sqrt(const AplBigFloat *a, uint32_t prec);
void apl_bigf_print(FILE *out, const AplBigFloat *bf);

/* Upfront type, range, bit-width & memory-budget inference (eval.c) */
void apl_infer_expr(const AplCtx *ctx, const AplAst *ast, AplExprId id,
                    AplTypeFact *out);

/* Narrow/bit-packed storage helpers (array.c) */
size_t apl_buf_bytes(B elem, UJ count);
void apl_write_i64_at(AplArray *dst, UJ di, J v);
void apl_copy_at(AplArray *dst, UJ di, const AplArray *src, J soff);
/* A successful bound proves every element finite and |value| <= 2^exp.
 * scan=false allows existing owner facts and a scalar load, never a bulk pass. */
bool apl_f64_magnitude_exp(const AplArray *a, bool scan, int *out);
void apl_f64_set_bound(const AplArray *a, int exp);

AplStatus apl_name_class(AplCtx *ctx, const AplArray *y, AplArray *out);
AplStatus apl_name_list(AplCtx *ctx, const AplArray *x, const AplArray *y, AplArray *out);

/* Workspace bindings (array.c) */
uint32_t apl_hash_name(const char *s);
AplBinding *apl_lookup_var(const AplCtx *ctx, const char *name, uint32_t hash);
AplStatus apl_bind_array(AplCtx *ctx, const char *name, const AplArray *val);
AplStatus apl_bind_func(AplCtx *ctx, const char *name, const AplAst *src,
                        AplExprId root);

/* Structural array operations (array.c) */
AplStatus apl_op_iota(AplCtx *ctx, const AplArray *y, AplArray *out);
AplStatus apl_op_set(AplCtx *ctx, uint8_t prim, const AplArray *x, const AplArray *y, AplArray *out);
AplStatus apl_op_unique(AplCtx *ctx, const AplArray *y, bool mask_only, AplArray *out);
AplStatus apl_op_count_in(AplCtx *ctx, const AplArray *x, const AplArray *y, AplArray *out);
AplStatus apl_op_where(AplCtx *ctx, const AplArray *y, AplArray *out);
AplStatus apl_op_shape(AplCtx *ctx, const AplArray *y, AplArray *out);
AplStatus apl_op_reshape(AplCtx *ctx, const AplArray *x, const AplArray *y,
                         AplArray *out);
AplStatus apl_op_ravel(AplCtx *ctx, const AplArray *y, AplArray *out);
AplStatus apl_op_catenate(AplCtx *ctx, const AplArray *x, const AplArray *y,
                          AplArray *out);
AplStatus apl_op_table(AplCtx *ctx, const AplArray *y, AplArray *out);
AplStatus apl_op_catenate_first(AplCtx *ctx, const AplArray *x, const AplArray *y,
                                AplArray *out);
AplStatus apl_op_enlist(AplCtx *ctx, const AplArray *y, AplArray *out);
AplStatus apl_op_member(AplCtx *ctx, const AplArray *x, const AplArray *y,
                        AplArray *out);
AplStatus apl_op_transpose_axes(AplCtx *ctx, const AplArray *x, const AplArray *y, AplArray *out);
AplStatus apl_op_transpose(AplCtx *ctx, const AplArray *y, AplArray *out);
AplStatus apl_op_reverse(AplCtx *ctx, const AplArray *y, int axis, AplArray *out);
AplStatus apl_op_rotate(AplCtx *ctx, const AplArray *x, const AplArray *y,
                        int axis, AplArray *out);
AplStatus apl_op_tally(AplCtx *ctx, const AplArray *y, AplArray *out);
AplStatus apl_op_take(AplCtx *ctx, const AplArray *x, const AplArray *y,
                      AplArray *out);
AplStatus apl_op_drop(AplCtx *ctx, const AplArray *x, const AplArray *y,
                      AplArray *out);
AplStatus apl_op_first(AplCtx *ctx, const AplArray *y, AplArray *out);
AplStatus apl_op_enclose(AplCtx *ctx, const AplArray *y, AplArray *out);
AplStatus apl_op_index(AplCtx *ctx, const AplArray *y, const AplArray *idx,
                       AplArray *out);
AplStatus apl_op_index_axes(AplCtx *ctx, const AplArray *y, unsigned n,
                            const AplArray *const *selectors, AplArray *out);
AplStatus apl_index_replace(AplCtx *ctx, const AplArray *y, unsigned n,
                            const AplArray *const *subs, const AplArray *rhs, AplArray *updated);
AplStatus apl_op_compress(AplCtx *ctx, const AplArray *mask, const AplArray *y,
                          int axis, AplArray *out);
AplStatus apl_op_grade(AplCtx *ctx, const AplArray *y, bool descending,
                       AplArray *out);
AplStatus apl_op_index_of(AplCtx *ctx, const AplArray *x, const AplArray *y,
                          AplArray *out);

/* Parser (parse.c) */
void apl_ast_dispose(AplAst *ast);
AplStatus apl_parse(AplCtx *ctx, const char *src, AplAst *ast, AplExprId *root);

/* Scalar reference & optimized evaluators (eval.c) */
AplStatus apl_eval_ref(AplCtx *ctx, const AplAst *ast, AplExprId id,
                       AplArray *out);
AplStatus apl_eval_opt(AplCtx *ctx, const AplAst *ast, AplExprId id,
                       AplArray *out);
AplStatus apl_eval_line(AplCtx *ctx, const char *src, AplArray *out,
                        bool *has_value);

/* An optimizer may probe/replay only expressions without observable effects.
 * Unknown/recursive calls, assignment, and control flow are conservatively
 * rejected. Ordinary evaluation can still optimize their pure children. */
bool apl_probe_safe(AplCtx *ctx, const AplAst *ast, AplExprId id);

/* Fused AIR JIT compiler & dispatcher (air_jit.c) */
bool apl_jit_pair_sums(AplCtx *ctx, const AplAst *ast, AplExprId right,
                       AplExprId left, double result[2]);
AplStatus apl_try_eval_jit(AplCtx *ctx, const AplAst *ast, AplExprId id,
                           AplArray *out, bool *handled);
bool apl_jit_run_starts(AplCtx *ctx, const AplArray *x, AplArray *out,
                        uint64_t *k_out);
void apl_jit_cache_dispose(AplCtx *ctx);

/* Compiled APLcart / Dyalog idiom recognizer (idioms.c + idioms_gen.h) */
AplStatus apl_try_eval_idiom(AplCtx *ctx, const AplAst *ast, AplExprId id,
                             AplArray *out, bool *handled);
bool apl_match_run_mask_arg(const AplAst *ast, AplExprId id, AplExprId *x_out);

/* Interactive terminal REPL & refcard (repl.c) */
void apl_print_refcard(FILE *out);
int apl_repl_run(AplCtx *ctx, int (*exec_line)(AplCtx *, const char *, bool));

#ifdef __cplusplus
}
#endif

#endif /* AIR_APL_H */
