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
  APL_BOOL = 0, /* 1B: canonical 0 or 1 byte */
  APL_I64  = 1, /* 8B: signed 64-bit integer */
  APL_F64  = 2, /* 8B: IEEE-754 double */
  APL_C128 = 3, /* 16B: complex double {re, im} (e.g. 3J4) */
  APL_CHAR = 4, /* 4B: UTF-32 Unicode scalar value ('hello') */
  APL_BIG  = 5, /* 8B: refcounted AplBig* arbitrary-precision integer */
  APL_BOX  = 6, /* sizeof(AplArray): nested/boxed array element (⊂, ragged ¨) */
} AplElem;

typedef struct AplBig {
  uint32_t refs;
  uint8_t neg;    /* 0 = non-negative, 1 = strictly negative (never -0) */
  uint32_t len;   /* active base-2^32 limbs (0 == numeric zero) */
  uint32_t limbs[];
} AplBig;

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

/* Refcounted homogeneous payload buffer.
 * Storing lazy exact min/max bounds (`lo`, `hi`) on integer buffers lets the
 * AIR emitter prove I64 pointwise/reduction loops overflow-free without adding
 * per-element overflow branches inside hot loops. `nelems` tracks initialized
 * element slots so APL_BIG / APL_BOX buffers release owned children cleanly. */
typedef struct AplBuf {
  uint32_t refs;
  uint8_t elem;
  uint8_t range_known; /* 1 if lo..hi bounds every element in this buffer */
  size_t cap_bytes;
  uint64_t nelems;     /* initialized elements (used by APL_BIG / APL_BOX free) */
  int64_t lo, hi;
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
  uint8_t key_bytes[96]; /* canonical structural key (never includes extents) */
  void *code_rx;
  size_t code_size;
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
  double compile_ms;
} AplStats;

#define APL_BLOOM_WORDS 64
#define APL_MAX_DFN_DEPTH 64
#define APL_MAX_DFN_LOCALS 16

typedef struct {
  const char *name;
  uint32_t hash;
  AplArray val;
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

  /* Language & codegen policy. */
  int io;                /* ⎕IO index origin: 0 (default) or 1 */
  double ct;             /* ⎕CT comparison tolerance: 1e-14 (Dyalog default), 0 = exact */
  bool fast_math;        /* opt-in wrapping I64 & skip post-kernel finiteness checks */
  bool strict_fp_fold;   /* opt-in strict scalar right-fold FP reductions (default: false = Dyalog SIMD) */
  bool auto_bignum;      /* auto-promote overflowing I64 -> exact AplBig (default: true) */
  bool dyalog_promote;   /* fallback: promote I64 overflow to F64 when auto_bignum=false */
  bool use_jit;          /* enable AIR JIT fusion (1 default, 0 for ref oracle) */
  bool use_idioms;       /* enable APLcart/Dyalog idiom rewrites (1 default) */
  bool force_jit;        /* bypass tiny-array threshold (for differential tests) */
  uint64_t jit_min_elems;/* threshold above which JIT compiles (default 64) */

  AplStats stats;
  char err[256];
} AplCtx;

/* Context lifecycle */
void apl_ctx_init(AplCtx *ctx);
void apl_ctx_dispose(AplCtx *ctx);
AplStatus apl_set_err(AplCtx *ctx, AplStatus st, const char *fmt, ...);

/* Array runtime (array.c) */
size_t apl_elem_size(uint8_t elem);
AplArray apl_empty_array(void);
void apl_retain(AplArray *a);
void apl_release(AplArray *a);
AplStatus apl_alloc(AplCtx *ctx, uint8_t elem, uint8_t rank,
                    const uint64_t *extent, AplArray *out);
AplStatus apl_scalar_bool(AplCtx *ctx, uint8_t v, AplArray *out);
AplStatus apl_scalar_i64(AplCtx *ctx, int64_t v, AplArray *out);
AplStatus apl_scalar_f64(AplCtx *ctx, double v, AplArray *out);
AplStatus apl_scalar_c128(AplCtx *ctx, AplC128 v, AplArray *out);
AplStatus apl_scalar_char(AplCtx *ctx, uint32_t cp, AplArray *out);
AplStatus apl_scalar_big(AplCtx *ctx, AplBig *b, AplArray *out);
AplStatus apl_clone_contiguous(AplCtx *ctx, const AplArray *in, AplArray *out);
AplStatus apl_promote_elem(AplCtx *ctx, const AplArray *in, uint8_t target_elem,
                           AplArray *out);
void apl_update_i64_range(AplArray *a);
uint64_t apl_linear_to_offset(const AplArray *a, uint64_t linear_idx);
double apl_read_f64_at(const AplArray *a, int64_t byte_off);
int64_t apl_read_i64_at(const AplArray *a, int64_t byte_off);
AplC128 apl_read_c128_at(const AplArray *a, int64_t byte_off);
AplBig *apl_read_big_at(const AplArray *a, int64_t byte_off);
bool apl_is_same_shape(const AplArray *a, const AplArray *b);
bool apl_arrays_equal(const AplArray *a, const AplArray *b, double tol);
bool apl_arrays_match(const AplArray *a, const AplArray *b, double ct);
int64_t apl_array_depth(const AplArray *a);
void apl_print(FILE *out, const AplArray *a);

/* Zero-dependency arbitrary-precision bignum engine (bignum.c) */
AplBig *apl_big_retain(AplBig *b);
void apl_big_release(AplBig *b);
AplBig *apl_big_from_u64(uint64_t v);
AplBig *apl_big_from_i64(int64_t v);
AplBig *apl_big_from_dec(const char *digits, size_t n, bool neg);
AplBig *apl_big_neg(const AplBig *a);
AplBig *apl_big_abs(const AplBig *a);
int apl_big_cmp(const AplBig *a, const AplBig *b);
double apl_big_to_f64(const AplBig *b);
bool apl_big_to_i64(const AplBig *b, int64_t *out);
uint64_t apl_big_hash(const AplBig *b);
AplBig *apl_big_add(const AplBig *a, const AplBig *b);
AplBig *apl_big_sub(const AplBig *a, const AplBig *b);
AplBig *apl_big_mul(const AplBig *a, const AplBig *b);
AplBig *apl_big_pow_u64(const AplBig *base, uint64_t exp);
AplBig *apl_big_mod_euclid(const AplBig *d, const AplBig *x);
void apl_big_print(FILE *out, const AplBig *b);

/* Workspace bindings (array.c) */
uint32_t apl_hash_name(const char *s);
AplBinding *apl_lookup_var(const AplCtx *ctx, const char *name, uint32_t hash);
AplStatus apl_bind_array(AplCtx *ctx, const char *name, const AplArray *val);
AplStatus apl_bind_func(AplCtx *ctx, const char *name, const AplAst *src,
                        AplExprId root);

/* Structural array operations (array.c) */
AplStatus apl_op_iota(AplCtx *ctx, const AplArray *y, AplArray *out);
AplStatus apl_op_shape(AplCtx *ctx, const AplArray *y, AplArray *out);
AplStatus apl_op_reshape(AplCtx *ctx, const AplArray *x, const AplArray *y,
                         AplArray *out);
AplStatus apl_op_ravel(AplCtx *ctx, const AplArray *y, AplArray *out);
AplStatus apl_op_catenate(AplCtx *ctx, const AplArray *x, const AplArray *y,
                          AplArray *out);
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
AplStatus apl_op_compress(AplCtx *ctx, const AplArray *mask, const AplArray *y,
                          int axis, AplArray *out);
AplStatus apl_op_grade(AplCtx *ctx, const AplArray *y, bool descending,
                       AplArray *out);
AplStatus apl_op_index_of(AplCtx *ctx, const AplArray *x, const AplArray *y,
                          AplArray *out);

/* Parser (parse.c) */
void apl_ast_dispose(AplAst *ast);
AplStatus apl_parse(AplCtx *ctx, const char *src, AplAst *ast, AplExprId *root);

/* Scalar reference evaluator (eval.c) */
AplStatus apl_eval_ref(AplCtx *ctx, const AplAst *ast, AplExprId id,
                       AplArray *out);
AplStatus apl_eval_line(AplCtx *ctx, const char *src, AplArray *out,
                        bool *has_value);

/* Fused AIR JIT compiler & dispatcher (air_jit.c) */
AplStatus apl_try_eval_jit(AplCtx *ctx, const AplAst *ast, AplExprId id,
                           AplArray *out, bool *handled);
void apl_jit_cache_dispose(AplCtx *ctx);

/* Compiled APLcart / Dyalog idiom recognizer (idioms.c + idioms_gen.h) */
AplStatus apl_try_eval_idiom(AplCtx *ctx, const AplAst *ast, AplExprId id,
                             AplArray *out, bool *handled);

/* Interactive terminal REPL & refcard (repl.c) */
void apl_print_refcard(FILE *out);
int apl_repl_run(AplCtx *ctx, int (*exec_line)(AplCtx *, const char *, bool));

#ifdef __cplusplus
}
#endif

#endif /* AIR_APL_H */
