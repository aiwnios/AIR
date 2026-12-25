/* UTF-8 APL + clean ASCII lexer and Dyalog right-to-left expression/train parser.
 *
 * Supports standard UTF-8 APL glyphs alongside readable ASCII spellings
 * (no J digraphs), stranded numeric vector literals (`1 2 3`, `1.5 ¯2.5`),
 * operator derivation (`/ \ ⍨ ⍤ ∘. . ∘`), and exact Dyalog trains:
 *   2-train atop:   (f g) y   <=> f (g y)          x (f g) y   <=> f (x g y)
 *   3-train fork:   (f g h) y <=> (f y) g (h y)    x (f g h) y <=> (x f y) g (x h y)
 *   A-train:        (A g h) y <=> A g (h y)        x (A g h) y <=> A g (x h y)
 *   N-train (N>=4): right-to-left grouping into 3-trains with optional leading 2-train.
 *
 * AST nodes live in a flat contiguous AplAst vector (no linked lists). */
#include "apl.h"
#include <ctype.h>
#include <errno.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

typedef enum {
  TOK_EOF = 0,
  TOK_NUM,      /* single number literal (int64 or double) */
  TOK_IDENT,    /* variable or bound function name */
  TOK_PRIM,     /* primitive verb */
  TOK_MOP,      /* monadic operator (/ ⌿ \ ⍀ ⍨ ¨) */
  TOK_DOP,      /* dyadic operator (. ∘. ⍤ ∘) */
  TOK_ASSIGN,   /* ← or <- */
  TOK_LPAREN,
  TOK_RPAREN,
  TOK_LBRACK,
  TOK_RBRACK,
  TOK_LBRACE,
  TOK_RBRACE,
  TOK_COLON,
  TOK_DFN_ARG,  /* ⍵ (0), ⍺ (1), ∇ (2) */
  TOK_SEP,      /* ⋄ or ; */
} TokKind;

typedef struct {
  uint8_t kind;
  uint8_t sub;    /* AplPrim or AplMod */
  uint8_t is_f64; /* for TOK_NUM */
  int64_t i64;
  double f64;
  const char *start;
  size_t len;
} AplTok;

void apl_ast_dispose(AplAst *ast) {
  if (!ast) return;
  for (uint32_t i = 0; i < ast->len; ++i)
    if (ast->nodes[i].kind == APL_N_LITERAL)
      apl_release(&ast->nodes[i].lit);
  free(ast->nodes);
  for (uint32_t i = 0; i < ast->nstrings; ++i)
    free(ast->strings[i]);
  free(ast->strings);
  memset(ast, 0, sizeof *ast);
}

static AplExprId ast_add(AplAst *ast, AplNode n) {
  if (ast->len == ast->cap) {
    uint32_t nc = ast->cap ? ast->cap * 2 : 32;
    AplNode *p = (AplNode *)realloc(ast->nodes, nc * sizeof *p);
    if (!p) return 0;
    ast->nodes = p;
    ast->cap = nc;
  }
  AplExprId id = ast->len++;
  ast->nodes[id] = n;
  return id;
}

static const char *ast_strdup(AplAst *ast, const char *s, size_t len) {
  char *copy = (char *)malloc(len + 1);
  if (!copy) return NULL;
  memcpy(copy, s, len);
  copy[len] = 0;
  if (ast->nstrings == ast->string_cap) {
    uint32_t nc = ast->string_cap ? ast->string_cap * 2 : 16;
    char **p = (char **)realloc(ast->strings, nc * sizeof(char *));
    if (!p) { free(copy); return NULL; }
    ast->strings = p;
    ast->string_cap = nc;
  }
  ast->strings[ast->nstrings++] = copy;
  return copy;
}

/* Decode one UTF-8 scalar value and advance *pp; returns 0 on invalid byte. */
static uint32_t utf8_next(const char **pp) {
  const unsigned char *s = (const unsigned char *)*pp;
  unsigned char c = s[0];
  if (c < 0x80) { *pp += 1; return c; }
  if ((c & 0xE0) == 0xC0 && (s[1] & 0xC0) == 0x80) {
    *pp += 2;
    return ((uint32_t)(c & 0x1F) << 6) | (uint32_t)(s[1] & 0x3F);
  }
  if ((c & 0xF0) == 0xE0 && (s[1] & 0xC0) == 0x80 && (s[2] & 0xC0) == 0x80) {
    *pp += 3;
    return ((uint32_t)(c & 0x0F) << 12) | ((uint32_t)(s[1] & 0x3F) << 6) |
           (uint32_t)(s[2] & 0x3F);
  }
  if ((c & 0xF8) == 0xF0 && (s[1] & 0xC0) == 0x80 && (s[2] & 0xC0) == 0x80 &&
      (s[3] & 0xC0) == 0x80) {
    *pp += 4;
    return ((uint32_t)(c & 0x07) << 18) | ((uint32_t)(s[1] & 0x3F) << 12) |
           ((uint32_t)(s[2] & 0x3F) << 6) | (uint32_t)(s[3] & 0x3F);
  }
  *pp += 1;
  return 0;
}

static bool match_kw(const char *s, size_t len, const char *kw) {
  return strlen(kw) == len && memcmp(s, kw, len) == 0;
}

static AplStatus lex_all(AplCtx *ctx, const char *src, AplTok **out_toks,
                         size_t *out_len) {
  size_t cap = 64, len = 0;
  AplTok *ts = (AplTok *)malloc(cap * sizeof(AplTok));
  if (!ts) return apl_set_err(ctx, APL_ERR_OOM, "WS FULL: lexer OOM");
  const char *p = src;
  while (*p) {
    if (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') { ++p; continue; }
    if (p[0] == '/' && p[1] == '/') {
      while (*p && *p != '\n') ++p;
      continue;
    }
    if (len + 2 >= cap) {
      cap *= 2;
      AplTok *nt = (AplTok *)realloc(ts, cap * sizeof(AplTok));
      if (!nt) { free(ts); return apl_set_err(ctx, APL_ERR_OOM, "WS FULL: lexer OOM"); }
      ts = nt;
    }
    const char *q = p;
    uint32_t cp = utf8_next(&q);
    if (cp == 0x235D) { /* ⍝ APL comment */
      while (*p && *p != '\n') ++p;
      continue;
    }
    AplTok t;
    memset(&t, 0, sizeof t);
    t.start = p;
    /* High-minus `¯` (U+00AF) starts a negative numeric literal. */
    bool high_minus = (cp == 0x00AF && (isdigit((unsigned char)*q) || *q == '.'));
    if (high_minus || isdigit((unsigned char)*p) ||
        (*p == '.' && isdigit((unsigned char)p[1]))) {
      const char *num_start = high_minus ? q : p;
      const char *r = num_start;
      bool is_fp = false;
      while (isdigit((unsigned char)*r)) ++r;
      if (*r == '.' && (isdigit((unsigned char)r[1]) || r > num_start)) {
        is_fp = true;
        ++r;
        while (isdigit((unsigned char)*r)) ++r;
      }
      if ((*r == 'e' || *r == 'E') &&
          (isdigit((unsigned char)r[1]) ||
           ((r[1] == '+' || r[1] == '-') && isdigit((unsigned char)r[2])) ||
           ((unsigned char)r[1] == 0xC2 && (unsigned char)r[2] == 0xAF &&
            isdigit((unsigned char)r[3])))) {
        is_fp = true;
        ++r;
        if (*r == '+' || *r == '-') ++r;
        else if ((unsigned char)r[0] == 0xC2 && (unsigned char)r[1] == 0xAF) r += 2;
        while (isdigit((unsigned char)*r)) ++r;
      }
      char tmp[128];
      size_t nlen = (size_t)(r - num_start);
      if (nlen >= sizeof tmp - 2) {
        free(ts);
        return apl_set_err(ctx, APL_ERR_SYNTAX, "SYNTAX ERROR: numeric literal too long");
      }
      size_t w = 0;
      if (high_minus) tmp[w++] = '-';
      for (size_t k = 0; k < nlen; ++k) {
        if ((unsigned char)num_start[k] == 0xC2 && k + 1 < nlen &&
            (unsigned char)num_start[k + 1] == 0xAF) {
          tmp[w++] = '-';
          ++k;
        } else {
          tmp[w++] = num_start[k];
        }
      }
      tmp[w] = 0;
      t.kind = TOK_NUM;
      t.len = (size_t)(r - p);
      if (is_fp) {
        t.is_f64 = 1;
        t.f64 = strtod(tmp, NULL);
      } else {
        errno = 0;
        long long v = strtoll(tmp, NULL, 10);
        if (errno == ERANGE) {
          t.is_f64 = 1;
          t.f64 = strtod(tmp, NULL);
        } else {
          t.i64 = (int64_t)v;
        }
      }
      ts[len++] = t;
      p = r;
      continue;
    }

    /* ASCII identifiers and readable keyword spellings (zero J digraphs). */
    if (isalpha((unsigned char)*p) || *p == '_') {
      /* Special ASCII outer product `o.` */
      if (p[0] == 'o' && p[1] == '.' && !isalnum((unsigned char)p[2])) {
        t.kind = TOK_DOP; t.sub = APL_OP_OUTER; t.len = 2;
        ts[len++] = t; p += 2; continue;
      }
      const char *r = p + 1;
      while (isalnum((unsigned char)*r) || *r == '_') ++r;
      size_t ilen = (size_t)(r - p);
      t.len = ilen;
      if (match_kw(p, ilen, "rho"))         { t.kind = TOK_PRIM; t.sub = APL_P_RHO; }
      else if (match_kw(p, ilen, "iota"))   { t.kind = TOK_PRIM; t.sub = APL_P_IOTA; }
      else if (match_kw(p, ilen, "tr"))     { t.kind = TOK_PRIM; t.sub = APL_P_TRANSPOSE; }
      else if (match_kw(p, ilen, "rev"))    { t.kind = TOK_PRIM; t.sub = APL_P_REVERSE; }
      else if (match_kw(p, ilen, "rev1"))   { t.kind = TOK_PRIM; t.sub = APL_P_REVERSE1; }
      else if (match_kw(p, ilen, "tally"))  { t.kind = TOK_PRIM; t.sub = APL_P_TALLY; }
      else if (match_kw(p, ilen, "take"))   { t.kind = TOK_PRIM; t.sub = APL_P_TAKE; }
      else if (match_kw(p, ilen, "drop"))   { t.kind = TOK_PRIM; t.sub = APL_P_DROP; }
      else if (match_kw(p, ilen, "first"))  { t.kind = TOK_PRIM; t.sub = APL_P_FIRST; }
      else if (match_kw(p, ilen, "grade") || match_kw(p, ilen, "gradeup")) {
        t.kind = TOK_PRIM; t.sub = APL_P_GRADE_UP;
      } else if (match_kw(p, ilen, "gradedown")) {
        t.kind = TOK_PRIM; t.sub = APL_P_GRADE_DOWN;
      }
      else if (match_kw(p, ilen, "right"))  { t.kind = TOK_PRIM; t.sub = APL_P_RIGHT; }
      else if (match_kw(p, ilen, "left"))   { t.kind = TOK_PRIM; t.sub = APL_P_LEFT; }
      else if (match_kw(p, ilen, "min"))    { t.kind = TOK_PRIM; t.sub = APL_P_MIN; }
      else if (match_kw(p, ilen, "max"))    { t.kind = TOK_PRIM; t.sub = APL_P_MAX; }
      else if (match_kw(p, ilen, "abs"))    { t.kind = TOK_PRIM; t.sub = APL_P_MOD; }
      else if (match_kw(p, ilen, "ln"))     { t.kind = TOK_PRIM; t.sub = APL_P_LOG; }
      else if (match_kw(p, ilen, "and"))    { t.kind = TOK_PRIM; t.sub = APL_P_AND; }
      else if (match_kw(p, ilen, "or"))     { t.kind = TOK_PRIM; t.sub = APL_P_OR; }
      else if (match_kw(p, ilen, "not"))    { t.kind = TOK_PRIM; t.sub = APL_P_NOT; }
      else if (match_kw(p, ilen, "self"))   { t.kind = TOK_MOP;  t.sub = APL_OP_COMMUTE; }
      else if (match_kw(p, ilen, "each"))   { t.kind = TOK_MOP;  t.sub = APL_OP_EACH; }
      else if (match_kw(p, ilen, "rank"))   { t.kind = TOK_DOP;  t.sub = APL_OP_RANK; }
      else if (match_kw(p, ilen, "beside")) { t.kind = TOK_DOP;  t.sub = APL_OP_BESIDE; }
      else                                  { t.kind = TOK_IDENT; }
      ts[len++] = t;
      p = r;
      continue;
    }

    /* Multi-byte ASCII tokens (`<-`, `<=`, `>=`, `!=`, `**`). */
    if (p[0] == '<' && p[1] == '-') { t.kind = TOK_ASSIGN; t.len = 2; ts[len++] = t; p += 2; continue; }
    if (p[0] == '<' && p[1] == '=') { t.kind = TOK_PRIM; t.sub = APL_P_LE; t.len = 2; ts[len++] = t; p += 2; continue; }
    if (p[0] == '>' && p[1] == '=') { t.kind = TOK_PRIM; t.sub = APL_P_GE; t.len = 2; ts[len++] = t; p += 2; continue; }
    if (p[0] == '!' && p[1] == '=') { t.kind = TOK_PRIM; t.sub = APL_P_NE; t.len = 2; ts[len++] = t; p += 2; continue; }
    if (p[0] == '*' && p[1] == '*') { t.kind = TOK_PRIM; t.sub = APL_P_POW; t.len = 2; ts[len++] = t; p += 2; continue; }

    /* UTF-8 `∘.` outer product vs `∘` beside. */
    if (cp == 0x2218) {
      if (*q == '.') {
        t.kind = TOK_DOP; t.sub = APL_OP_OUTER; t.len = (size_t)((q + 1) - p);
        ts[len++] = t; p = q + 1; continue;
      }
      t.kind = TOK_DOP; t.sub = APL_OP_BESIDE; t.len = (size_t)(q - p);
      ts[len++] = t; p = q; continue;
    }

    t.len = (size_t)(q - p);
    switch (cp) {
    case '(': t.kind = TOK_LPAREN; break;
    case ')': t.kind = TOK_RPAREN; break;
    case '[': t.kind = TOK_LBRACK; break;
    case ']': t.kind = TOK_RBRACK; break;
    case '{': t.kind = TOK_LBRACE; break;
    case '}': t.kind = TOK_RBRACE; break;
    case ':': t.kind = TOK_COLON; break;
    case 0x2375: t.kind = TOK_DFN_ARG; t.sub = 0; break; /* ⍵ right arg */
    case 0x237A: t.kind = TOK_DFN_ARG; t.sub = 1; break; /* ⍺ left arg */
    case 0x2207: t.kind = TOK_DFN_ARG; t.sub = 2; break; /* ∇ self-recursion */
    case ';': case 0x22C4: t.kind = TOK_SEP; break;     /* ; or ⋄ */
    case 0x2190: t.kind = TOK_ASSIGN; break;            /* ← */
    case '+': t.kind = TOK_PRIM; t.sub = APL_P_ADD; break;
    case '-': t.kind = TOK_PRIM; t.sub = APL_P_SUB; break;
    case '*': case 0x00D7: t.kind = TOK_PRIM; t.sub = APL_P_MUL; break; /* * or × */
    case '%': case 0x00F7: t.kind = TOK_PRIM; t.sub = APL_P_DIV; break; /* % or ÷ */
    case 0x22C6: t.kind = TOK_PRIM; t.sub = APL_P_POW; break;           /* ⋆ */
    case 0x235F: t.kind = TOK_PRIM; t.sub = APL_P_LOG; break;           /* ⍟ */
    case 0x230A: t.kind = TOK_PRIM; t.sub = APL_P_MIN; break;           /* ⌊ */
    case 0x2308: t.kind = TOK_PRIM; t.sub = APL_P_MAX; break;           /* ⌈ */
    case '|': t.kind = TOK_PRIM; t.sub = APL_P_MOD; break;
    case '<': t.kind = TOK_PRIM; t.sub = APL_P_LT; break;
    case 0x2264: t.kind = TOK_PRIM; t.sub = APL_P_LE; break;            /* ≤ */
    case '=': t.kind = TOK_PRIM; t.sub = APL_P_EQ; break;
    case 0x2265: t.kind = TOK_PRIM; t.sub = APL_P_GE; break;            /* ≥ */
    case '>': t.kind = TOK_PRIM; t.sub = APL_P_GT; break;
    case 0x2260: t.kind = TOK_PRIM; t.sub = APL_P_NE; break;            /* ≠ */
    case 0x2227: t.kind = TOK_PRIM; t.sub = APL_P_AND; break;           /* ∧ */
    case 0x2228: t.kind = TOK_PRIM; t.sub = APL_P_OR; break;            /* ∨ */
    case '~': t.kind = TOK_PRIM; t.sub = APL_P_NOT; break;
    case 0x2374: t.kind = TOK_PRIM; t.sub = APL_P_RHO; break;           /* ⍴ */
    case 0x2373: t.kind = TOK_PRIM; t.sub = APL_P_IOTA; break;          /* ⍳ */
    case ',': t.kind = TOK_PRIM; t.sub = APL_P_COMMA; break;
    case 0x2349: t.kind = TOK_PRIM; t.sub = APL_P_TRANSPOSE; break;     /* ⍉ */
    case 0x233D: t.kind = TOK_PRIM; t.sub = APL_P_REVERSE; break;       /* ⌽ */
    case 0x2296: t.kind = TOK_PRIM; t.sub = APL_P_REVERSE1; break;      /* ⊖ */
    case 0x2262: t.kind = TOK_PRIM; t.sub = APL_P_TALLY; break;         /* ≢ */
    case 0x2191: t.kind = TOK_PRIM; t.sub = APL_P_TAKE; break;          /* ↑ */
    case 0x2193: t.kind = TOK_PRIM; t.sub = APL_P_DROP; break;          /* ↓ */
    case 0x22A2: t.kind = TOK_PRIM; t.sub = APL_P_RIGHT; break;         /* ⊢ */
    case 0x22A3: t.kind = TOK_PRIM; t.sub = APL_P_LEFT; break;          /* ⊣ */
    case 0x2283: t.kind = TOK_PRIM; t.sub = APL_P_FIRST; break;         /* ⊃ */
    case 0x234B: t.kind = TOK_PRIM; t.sub = APL_P_GRADE_UP; break;      /* ⍋ */
    case 0x2352: t.kind = TOK_PRIM; t.sub = APL_P_GRADE_DOWN; break;    /* ⍒ */
    case '/': t.kind = TOK_MOP; t.sub = APL_OP_REDUCE; break;
    case 0x233F: t.kind = TOK_MOP; t.sub = APL_OP_REDUCE1; break;       /* ⌿ */
    case '\\': t.kind = TOK_MOP; t.sub = APL_OP_SCAN; break;
    case 0x2340: t.kind = TOK_MOP; t.sub = APL_OP_SCAN1; break;         /* ⍀ */
    case 0x2368: t.kind = TOK_MOP; t.sub = APL_OP_COMMUTE; break;       /* ⍨ */
    case 0x00A8: t.kind = TOK_MOP; t.sub = APL_OP_EACH; break;          /* ¨ */
    case '.': t.kind = TOK_DOP; t.sub = APL_OP_INNER; break;
    case 0x2364: t.kind = TOK_DOP; t.sub = APL_OP_RANK; break;          /* ⍤ */
    default:
      free(ts);
      return apl_set_err(ctx, APL_ERR_SYNTAX, "SYNTAX ERROR: unrecognized token '%.4s'", p);
    }
    ts[len++] = t;
    p = q;
  }
  ts[len] = (AplTok){.kind = TOK_EOF};
  *out_toks = ts;
  *out_len = len;
  return APL_OK;
}

typedef enum { ITEM_VAL = 0, ITEM_FN = 1 } ItemClass;
typedef struct {
  ItemClass cls;
  AplExprId id;
} ParseItem;

typedef struct {
  AplCtx *ctx;
  AplAst *ast;
  const AplTok *toks;
  size_t len, pos;
  int dfn_depth;
} Parser;

static AplStatus parse_segment(Parser *P, TokKind stop_tok, ParseItem *out);

static bool is_bound_func(const AplCtx *ctx, const char *name, uint32_t hash) {
  AplBinding *b = apl_lookup_var(ctx, name, hash);
  return b && b->is_func;
}

/* Collapse adjacent numeric literals `1 2 3` into one dense vector literal. */
static AplStatus parse_num_strand(Parser *P, ParseItem *out) {
  size_t start = P->pos;
  bool any_f64 = false;
  bool all_bool = true;
  while (P->pos < P->len && P->toks[P->pos].kind == TOK_NUM) {
    const AplTok *tk = &P->toks[P->pos];
    if (tk->is_f64) { any_f64 = true; all_bool = false; }
    else if (tk->i64 != 0 && tk->i64 != 1) all_bool = false;
    P->pos++;
  }
  size_t cnt = P->pos - start;
  AplArray arr;
  AplStatus st;
  if (cnt == 1) {
    const AplTok *tk = &P->toks[start];
    if (tk->is_f64) st = apl_scalar_f64(P->ctx, tk->f64, &arr);
    else st = apl_scalar_i64(P->ctx, tk->i64, &arr);
  } else {
    uint64_t ext[1] = {cnt};
    uint8_t elem = any_f64 ? APL_F64 : (all_bool ? APL_BOOL : APL_I64);
    st = apl_alloc(P->ctx, elem, 1, ext, &arr);
    if (st == APL_OK) {
      int64_t lo = INT64_MAX, hi = INT64_MIN;
      for (size_t i = 0; i < cnt; ++i) {
        const AplTok *tk = &P->toks[start + i];
        if (elem == APL_F64) {
          ((double *)arr.owner->data)[i] = tk->is_f64 ? tk->f64 : (double)tk->i64;
        } else if (elem == APL_BOOL) {
          arr.owner->data[i] = (uint8_t)tk->i64;
          if (tk->i64 < lo) lo = tk->i64;
          if (tk->i64 > hi) hi = tk->i64;
        } else {
          ((int64_t *)arr.owner->data)[i] = tk->i64;
          if (tk->i64 < lo) lo = tk->i64;
          if (tk->i64 > hi) hi = tk->i64;
        }
      }
      if (elem != APL_F64 && arr.owner) {
        arr.owner->range_known = 1;
        arr.owner->lo = lo;
        arr.owner->hi = hi;
      }
    }
  }
  if (st != APL_OK) return st;
  AplExprId id = ast_add(P->ast, (AplNode){.kind = APL_N_LITERAL, .lit = arr});
  if (!id) { apl_release(&arr); return apl_set_err(P->ctx, APL_ERR_OOM, "WS FULL"); }
  *out = (ParseItem){ITEM_VAL, id};
  return APL_OK;
}

/* Parse one primary atom (value or primitive/parenthesized function) plus any
 * tightly bound trailing `[idx]` indexing on values. */
static AplStatus parse_atom(Parser *P, ParseItem *out) {
  if (P->pos >= P->len)
    return apl_set_err(P->ctx, APL_ERR_SYNTAX, "SYNTAX ERROR: unexpected end of expression");
  const AplTok *tk = &P->toks[P->pos];
  if (tk->kind == TOK_NUM) {
    AplStatus st = parse_num_strand(P, out);
    if (st != APL_OK) return st;
  } else if (tk->kind == TOK_DFN_ARG) {
    if (P->dfn_depth <= 0)
      return apl_set_err(P->ctx, APL_ERR_SYNTAX, "SYNTAX ERROR: dfn argument outside '{...}'");
    P->pos++;
    AplExprId id = ast_add(P->ast, (AplNode){.kind = APL_N_DFN_ARG, .flags = tk->sub});
    *out = (ParseItem){(tk->sub == 2) ? ITEM_FN : ITEM_VAL, id};
  } else if (tk->kind == TOK_IDENT) {
    /* Inside dfns `{...}`, accept clean ASCII aliases `w`/`omega`, `a`/`alpha`,
     * and `rec`/`del` without reserving `a`/`w` as global keywords outside dfns. */
    if (P->dfn_depth > 0 && (match_kw(tk->start, tk->len, "w") || match_kw(tk->start, tk->len, "omega"))) {
      P->pos++;
      AplExprId id = ast_add(P->ast, (AplNode){.kind = APL_N_DFN_ARG, .flags = 0});
      *out = (ParseItem){ITEM_VAL, id};
    } else if (P->dfn_depth > 0 && (match_kw(tk->start, tk->len, "a") || match_kw(tk->start, tk->len, "alpha"))) {
      P->pos++;
      AplExprId id = ast_add(P->ast, (AplNode){.kind = APL_N_DFN_ARG, .flags = 1});
      *out = (ParseItem){ITEM_VAL, id};
    } else if (P->dfn_depth > 0 && (match_kw(tk->start, tk->len, "rec") || match_kw(tk->start, tk->len, "del"))) {
      P->pos++;
      AplExprId id = ast_add(P->ast, (AplNode){.kind = APL_N_DFN_ARG, .flags = 2});
      *out = (ParseItem){ITEM_FN, id};
    } else {
      const char *name = ast_strdup(P->ast, tk->start, tk->len);
      if (!name) return apl_set_err(P->ctx, APL_ERR_OOM, "WS FULL");
      uint32_t h = apl_hash_name(name);
      P->pos++;
      AplExprId id = ast_add(P->ast, (AplNode){.kind = APL_N_VAR, .name = name, .name_hash = h});
      *out = (ParseItem){is_bound_func(P->ctx, name, h) ? ITEM_FN : ITEM_VAL, id};
    }
  } else if (tk->kind == TOK_LBRACE) {
    /* Dyalog dfn `{ stmt1 ⋄ cond : expr ⋄ ... }` -> first-class function atom. */
    P->pos++;
    P->dfn_depth++;
    AplExprId body = 0;
    while (P->pos < P->len && P->toks[P->pos].kind != TOK_RBRACE) {
      if (P->toks[P->pos].kind == TOK_SEP) { P->pos++; continue; }
      ParseItem stmt;
      AplStatus st = parse_segment(P, TOK_RBRACE, &stmt);
      if (st != APL_OK) { P->dfn_depth--; return st; }
      AplExprId sid = stmt.id;
      if (P->pos < P->len && P->toks[P->pos].kind == TOK_COLON) {
        P->pos++;
        ParseItem res;
        st = parse_segment(P, TOK_RBRACE, &res);
        if (st != APL_OK) { P->dfn_depth--; return st; }
        sid = ast_add(P->ast, (AplNode){.kind = APL_N_GUARD, .a = stmt.id, .b = res.id});
      }
      if (!body) body = sid;
      else body = ast_add(P->ast, (AplNode){.kind = APL_N_SEQ, .a = body, .b = sid});
      if (P->pos < P->len && P->toks[P->pos].kind == TOK_SEP) P->pos++;
    }
    P->dfn_depth--;
    if (P->pos >= P->len || P->toks[P->pos].kind != TOK_RBRACE)
      return apl_set_err(P->ctx, APL_ERR_SYNTAX, "SYNTAX ERROR: missing '}'");
    P->pos++;
    if (!body)
      return apl_set_err(P->ctx, APL_ERR_SYNTAX, "SYNTAX ERROR: empty dfn '{}'");
    AplExprId id = ast_add(P->ast, (AplNode){.kind = APL_N_DFN, .a = body});
    *out = (ParseItem){ITEM_FN, id};
  } else if (tk->kind == TOK_PRIM) {
    P->pos++;
    AplExprId id = ast_add(P->ast, (AplNode){.kind = APL_N_PRIM, .prim = tk->sub});
    *out = (ParseItem){ITEM_FN, id};
  } else if (tk->kind == TOK_DOP && tk->sub == APL_OP_OUTER) {
    /* Prefix outer-product operator `∘.f` / `o.f` consumes its right verb `f`. */
    P->pos++;
    ParseItem rhs;
    AplStatus st = parse_atom(P, &rhs);
    if (st != APL_OK) return st;
    if (rhs.cls != ITEM_FN)
      return apl_set_err(P->ctx, APL_ERR_SYNTAX, "SYNTAX ERROR: outer product expects a function");
    AplExprId id = ast_add(P->ast, (AplNode){.kind = APL_N_DERIVED2, .mod = APL_OP_OUTER, .b = rhs.id});
    *out = (ParseItem){ITEM_FN, id};
  } else if (tk->kind == TOK_LPAREN) {
    P->pos++;
    AplStatus st = parse_segment(P, TOK_RPAREN, out);
    if (st != APL_OK) return st;
    if (P->pos >= P->len || P->toks[P->pos].kind != TOK_RPAREN)
      return apl_set_err(P->ctx, APL_ERR_SYNTAX, "SYNTAX ERROR: missing ')'");
    P->pos++;
  } else {
    return apl_set_err(P->ctx, APL_ERR_SYNTAX, "SYNTAX ERROR: unexpected token '%.4s'", tk->start);
  }
  /* Trailing `[index]` attaches tightly to any value atom. */
  while (out->cls == ITEM_VAL && P->pos < P->len && P->toks[P->pos].kind == TOK_LBRACK) {
    P->pos++;
    ParseItem idx;
    AplStatus st = parse_segment(P, TOK_RBRACK, &idx);
    if (st != APL_OK) return st;
    if (idx.cls != ITEM_VAL)
      return apl_set_err(P->ctx, APL_ERR_SYNTAX, "SYNTAX ERROR: index must be an array");
    if (P->pos >= P->len || P->toks[P->pos].kind != TOK_RBRACK)
      return apl_set_err(P->ctx, APL_ERR_SYNTAX, "SYNTAX ERROR: missing ']'");
    P->pos++;
    out->id = ast_add(P->ast, (AplNode){.kind = APL_N_INDEX, .a = out->id, .b = idx.id});
  }
  return APL_OK;
}

/* Parse a segment up to `stop_tok` (or TOK_EOF / TOK_SEP), resolving:
 *  1. Assignments `name <- rhs` (right-to-left)
 *  2. Operator derivation (`f/`, `f\`, `f⍨`, `f.g`, `f⍤r`, `A/B` compress)
 *  3. Dyalog trains (when segment ends in a function) or right-to-left
 *     monadic/dyadic application (when segment ends in a value). */
static AplStatus parse_segment(Parser *P, TokKind stop_tok, ParseItem *out) {
  ParseItem items[128];
  size_t nitems = 0;

  while (P->pos < P->len && P->toks[P->pos].kind != stop_tok &&
         P->toks[P->pos].kind != TOK_SEP &&
         !(stop_tok == TOK_RBRACE && P->toks[P->pos].kind == TOK_COLON)) {
    /* Dyalog default-alpha assignment inside dfn: `⍺ ← expr` / `a ← expr`. */
    if (P->dfn_depth > 0 && P->pos + 1 < P->len &&
        P->toks[P->pos + 1].kind == TOK_ASSIGN &&
        ((P->toks[P->pos].kind == TOK_DFN_ARG && P->toks[P->pos].sub == 1) ||
         (P->toks[P->pos].kind == TOK_IDENT &&
          (match_kw(P->toks[P->pos].start, P->toks[P->pos].len, "a") ||
           match_kw(P->toks[P->pos].start, P->toks[P->pos].len, "alpha"))))) {
      P->pos += 2;
      ParseItem rhs;
      AplStatus st = parse_segment(P, stop_tok, &rhs);
      if (st != APL_OK) return st;
      AplExprId aid = ast_add(P->ast, (AplNode){
          .kind = APL_N_ASSIGN, .a = rhs.id, .flags = 2});
      if (nitems == 0) { *out = (ParseItem){ITEM_VAL, aid}; return APL_OK; }
      if (nitems >= 128)
        return apl_set_err(P->ctx, APL_ERR_LIMIT, "SYNTAX ERROR: expression too long");
      items[nitems++] = (ParseItem){ITEM_VAL, aid};
      break;
    }
    /* Assignment `name ← rhs` binds everything to the right of `←`. */
    if (P->toks[P->pos].kind == TOK_IDENT && P->pos + 1 < P->len &&
        P->toks[P->pos + 1].kind == TOK_ASSIGN) {
      const AplTok *nt = &P->toks[P->pos];
      const char *name = ast_strdup(P->ast, nt->start, nt->len);
      uint32_t h = apl_hash_name(name);
      P->pos += 2;
      ParseItem rhs;
      AplStatus st = parse_segment(P, stop_tok, &rhs);
      if (st != APL_OK) return st;
      AplExprId aid = ast_add(P->ast, (AplNode){
          .kind = APL_N_ASSIGN, .a = rhs.id, .name = name, .name_hash = h,
          .flags = (uint8_t)(rhs.cls == ITEM_FN ? 1 : 0)});
      if (nitems == 0) {
        *out = (ParseItem){rhs.cls, aid};
        return APL_OK;
      }
      if (nitems >= 128)
        return apl_set_err(P->ctx, APL_ERR_LIMIT, "SYNTAX ERROR: expression too long");
      items[nitems++] = (ParseItem){rhs.cls, aid};
      break;
    }

    /* Postfix monadic operators (`/ ⌿ \ ⍀ ⍨ ¨`) bind left-to-right.
     * Dyalog rule: when `/` or `⌿` follows a VALUE (`mask / Y`), it acts as
     * dyadic replicate/compress rather than function reduction (`+ / Y`). */
    if (P->toks[P->pos].kind == TOK_MOP) {
      uint8_t mod = P->toks[P->pos++].sub;
      if (nitems == 0)
        return apl_set_err(P->ctx, APL_ERR_SYNTAX, "SYNTAX ERROR: operator missing left operand");
      if (items[nitems - 1].cls == ITEM_VAL &&
          (mod == APL_OP_REDUCE || mod == APL_OP_REDUCE1)) {
        if (nitems >= 128)
          return apl_set_err(P->ctx, APL_ERR_LIMIT, "SYNTAX ERROR: expression too long");
        AplExprId cid = ast_add(P->ast, (AplNode){
            .kind = APL_N_PRIM,
            .prim = (mod == APL_OP_REDUCE) ? APL_P_COMPRESS : APL_P_COMPRESS1});
        items[nitems++] = (ParseItem){ITEM_FN, cid};
        continue;
      }
      if (items[nitems - 1].cls != ITEM_FN)
        return apl_set_err(P->ctx, APL_ERR_SYNTAX, "SYNTAX ERROR: operator requires function operand");
      items[nitems - 1].id = ast_add(P->ast, (AplNode){
          .kind = APL_N_DERIVED1, .mod = mod, .a = items[nitems - 1].id});
      continue;
    }

    /* Infix dyadic operators (`.`, `⍤`, `∘`) bind left-to-right to the
     * preceding operand and the following primary atom. */
    if (P->toks[P->pos].kind == TOK_DOP && P->toks[P->pos].sub != APL_OP_OUTER) {
      uint8_t mod = P->toks[P->pos++].sub;
      if (nitems == 0)
        return apl_set_err(P->ctx, APL_ERR_SYNTAX, "SYNTAX ERROR: dyadic operator missing left operand");
      ParseItem rhs;
      AplStatus st = parse_atom(P, &rhs);
      if (st != APL_OK) return st;
      items[nitems - 1] = (ParseItem){
          ITEM_FN,
          ast_add(P->ast, (AplNode){
              .kind = APL_N_DERIVED2, .mod = mod,
              .a = items[nitems - 1].id, .b = rhs.id,
              .flags = (uint8_t)((items[nitems - 1].cls == ITEM_VAL ? 1 : 0) |
                                 (rhs.cls == ITEM_VAL ? 2 : 0))})};
      continue;
    }

    if (nitems >= 128)
      return apl_set_err(P->ctx, APL_ERR_LIMIT, "SYNTAX ERROR: expression too long");
    AplStatus st = parse_atom(P, &items[nitems++]);
    if (st != APL_OK) return st;
  }

  if (nitems == 0)
    return apl_set_err(P->ctx, APL_ERR_SYNTAX, "SYNTAX ERROR: empty expression");
  if (nitems == 1) {
    *out = items[0];
    return APL_OK;
  }

  /* Case 1: Segment ends in a function -> Dyalog train!
   * Group strictly right-to-left into 3-trains (forks / A-trains), with an
   * optional leading 2-train (atop) if the remaining length is 2. */
  if (items[nitems - 1].cls == ITEM_FN) {
    while (nitems >= 3) {
      ParseItem r = items[nitems - 1];
      ParseItem m = items[nitems - 2];
      ParseItem l = items[nitems - 3];
      if (m.cls != ITEM_FN || r.cls != ITEM_FN)
        return apl_set_err(P->ctx, APL_ERR_SYNTAX, "SYNTAX ERROR: invalid train");
      AplExprId tid = ast_add(P->ast, (AplNode){
          .kind = APL_N_TRAIN3, .a = l.id, .b = m.id, .c = r.id,
          .flags = (uint8_t)(l.cls == ITEM_VAL ? 1 : 0)});
      items[nitems - 3] = (ParseItem){ITEM_FN, tid};
      nitems -= 2;
    }
    if (nitems == 2) {
      if (items[0].cls != ITEM_FN || items[1].cls != ITEM_FN)
        return apl_set_err(P->ctx, APL_ERR_SYNTAX, "SYNTAX ERROR: invalid 2-train");
      AplExprId tid = ast_add(P->ast, (AplNode){
          .kind = APL_N_TRAIN2, .a = items[0].id, .b = items[1].id});
      *out = (ParseItem){ITEM_FN, tid};
      return APL_OK;
    }
    *out = items[0];
    return APL_OK;
  }

  /* Case 2: Segment ends in a value -> Dyalog right-to-left evaluation. */
  AplExprId acc = items[nitems - 1].id;
  size_t idx = nitems - 1;
  while (idx > 0) {
    ParseItem prev = items[idx - 1];
    if (prev.cls != ITEM_FN)
      return apl_set_err(P->ctx, APL_ERR_SYNTAX, "SYNTAX ERROR: adjacent arrays without function");
    if (idx >= 2 && items[idx - 2].cls == ITEM_VAL) {
      acc = ast_add(P->ast, (AplNode){
          .kind = APL_N_DYAD, .a = items[idx - 2].id, .b = prev.id, .c = acc});
      idx -= 2;
    } else {
      acc = ast_add(P->ast, (AplNode){
          .kind = APL_N_MONAD, .a = prev.id, .b = acc});
      idx -= 1;
    }
  }
  *out = (ParseItem){ITEM_VAL, acc};
  return APL_OK;
}

AplStatus apl_parse(AplCtx *ctx, const char *src, AplAst *ast, AplExprId *root) {
  memset(ast, 0, sizeof *ast);
  ast->nodes = (AplNode *)calloc(32, sizeof(AplNode));
  if (!ast->nodes) return apl_set_err(ctx, APL_ERR_OOM, "WS FULL");
  ast->cap = 32;
  ast->len = 1; /* slot 0 reserved as sentinel APL_N_NONE */

  AplTok *toks = NULL;
  size_t ntoks = 0;
  AplStatus st = lex_all(ctx, src, &toks, &ntoks);
  if (st != APL_OK) { apl_ast_dispose(ast); return st; }
  if (ntoks == 0) {
    free(toks);
    *root = 0;
    return APL_OK;
  }
  Parser P = {.ctx = ctx, .ast = ast, .toks = toks, .len = ntoks, .pos = 0};
  AplExprId seq = 0;
  while (P.pos < P.len) {
    if (P.toks[P.pos].kind == TOK_SEP) { P.pos++; continue; }
    ParseItem item;
    st = parse_segment(&P, TOK_SEP, &item);
    if (st != APL_OK) { free(toks); apl_ast_dispose(ast); return st; }
    if (!seq) seq = item.id;
    else seq = ast_add(ast, (AplNode){.kind = APL_N_SEQ, .a = seq, .b = item.id});
    if (P.pos < P.len && P.toks[P.pos].kind == TOK_SEP) P.pos++;
  }
  free(toks);
  *root = seq;
  return APL_OK;
}
