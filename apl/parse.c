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
  TOK_NUM,      /* single number literal (int64, double, complex, or bignum) */
  TOK_STR,      /* single-quoted Dyalog string literal `'hello'` */
  TOK_ZILDE,    /* ⍬ empty numeric vector (0⍴0) */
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
  uint8_t is_c128;/* for TOK_NUM (3J4) */
  uint8_t is_big; /* for TOK_NUM (decimal > INT64_MAX) */
  uint8_t big_neg;
  int64_t i64;
  double f64;
  double im;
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

    /* Dyalog single-quoted string literal `'hello'`, `'it''s'`. */
    if (*p == '\'') {
      const char *r = p + 1;
      bool closed = false;
      while (*r) {
        if (*r == '\'') {
          if (r[1] == '\'') { r += 2; continue; } /* doubled '' escapes ' */
          closed = true;
          break;
        }
        ++r;
      }
      if (!closed) {
        free(ts);
        return apl_set_err(ctx, APL_ERR_SYNTAX, "SYNTAX ERROR: unterminated string literal");
      }
      t.kind = TOK_STR;
      t.start = p + 1;
      t.len = (size_t)(r - (p + 1));
      ts[len++] = t;
      p = r + 1;
      continue;
    }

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
      /* Check for Dyalog complex literal suffix `J<imag>` / `j<imag>` (e.g. 3J4, ¯1.5J¯2). */
      const char *im_start = NULL;
      bool im_neg = false;
      if (*r == 'J' || *r == 'j') {
        const char *ir = r + 1;
        bool ihn = ((unsigned char)ir[0] == 0xC2 && (unsigned char)ir[1] == 0xAF);
        if (ihn) { im_neg = true; ir += 2; }
        if (isdigit((unsigned char)*ir) || (*ir == '.' && isdigit((unsigned char)ir[1]))) {
          im_start = ir;
          while (isdigit((unsigned char)*ir)) ++ir;
          if (*ir == '.' && (isdigit((unsigned char)ir[1]) || ir > im_start)) {
            ++ir;
            while (isdigit((unsigned char)*ir)) ++ir;
          }
          if ((*ir == 'e' || *ir == 'E') &&
              (isdigit((unsigned char)ir[1]) ||
               ((ir[1] == '+' || ir[1] == '-') && isdigit((unsigned char)ir[2])) ||
               ((unsigned char)ir[1] == 0xC2 && (unsigned char)ir[2] == 0xAF &&
                isdigit((unsigned char)ir[3])))) {
            ++ir;
            if (*ir == '+' || *ir == '-') ++ir;
            else if ((unsigned char)ir[0] == 0xC2 && (unsigned char)ir[1] == 0xAF) ir += 2;
            while (isdigit((unsigned char)*ir)) ++ir;
          }
          char re_buf[128], im_buf[128];
          size_t rlen = (size_t)(r - num_start), ilen2 = (size_t)(ir - im_start);
          if (rlen >= sizeof re_buf - 2 || ilen2 >= sizeof im_buf - 2) {
            free(ts);
            return apl_set_err(ctx, APL_ERR_SYNTAX, "SYNTAX ERROR: complex literal too long");
          }
          size_t w = 0;
          if (high_minus) re_buf[w++] = '-';
          for (size_t k = 0; k < rlen; ++k) {
            if ((unsigned char)num_start[k] == 0xC2 && k + 1 < rlen &&
                (unsigned char)num_start[k + 1] == 0xAF) { re_buf[w++] = '-'; ++k; }
            else re_buf[w++] = num_start[k];
          }
          re_buf[w] = 0;
          w = 0;
          if (im_neg) im_buf[w++] = '-';
          for (size_t k = 0; k < ilen2; ++k) {
            if ((unsigned char)im_start[k] == 0xC2 && k + 1 < ilen2 &&
                (unsigned char)im_start[k + 1] == 0xAF) { im_buf[w++] = '-'; ++k; }
            else im_buf[w++] = im_start[k];
          }
          im_buf[w] = 0;
          t.kind = TOK_NUM;
          t.is_c128 = 1;
          t.f64 = strtod(re_buf, NULL);
          t.im = strtod(im_buf, NULL);
          t.len = (size_t)(ir - p);
          ts[len++] = t;
          p = ir;
          continue;
        }
      }

      size_t nlen = (size_t)(r - num_start);
      if (!is_fp && nlen > 18) {
        /* Large exact integer literal: parse as arbitrary-precision AplBig. */
        t.kind = TOK_NUM;
        t.is_big = 1;
        t.big_neg = high_minus ? 1 : 0;
        t.start = num_start;
        t.len = nlen;
        ts[len++] = t;
        p = r;
        continue;
      }
      char tmp[128];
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
          t.is_big = 1;
          t.big_neg = high_minus ? 1 : 0;
          t.start = num_start;
          t.len = nlen;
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
      else if (match_kw(p, ilen, "table") || match_kw(p, ilen, "cat1")) {
        t.kind = TOK_PRIM; t.sub = APL_P_CATFIRST;
      } else if (match_kw(p, ilen, "in") || match_kw(p, ilen, "enlist")) {
        t.kind = TOK_PRIM; t.sub = APL_P_MEMBER;
      }
      else if (match_kw(p, ilen, "tally"))  { t.kind = TOK_PRIM; t.sub = APL_P_TALLY; }
      else if (match_kw(p, ilen, "take"))   { t.kind = TOK_PRIM; t.sub = APL_P_TAKE; }
      else if (match_kw(p, ilen, "drop"))   { t.kind = TOK_PRIM; t.sub = APL_P_DROP; }
      else if (match_kw(p, ilen, "first"))  { t.kind = TOK_PRIM; t.sub = APL_P_FIRST; }
      else if (match_kw(p, ilen, "box") || match_kw(p, ilen, "enclose")) {
        t.kind = TOK_PRIM; t.sub = APL_P_ENCLOSE;
      } else if (match_kw(p, ilen, "match") || match_kw(p, ilen, "depth")) {
        t.kind = TOK_PRIM; t.sub = APL_P_MATCH;
      } else if (match_kw(p, ilen, "zilde")) {
        t.kind = TOK_ZILDE;
      }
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

    /* Dyalog quad system names (`⎕`, `⎕CT`, `⎕IO`, etc., U+2395 + optional ASCII letters). */
    if (cp == 0x2395) {
      const char *r = q;
      if (isalpha((unsigned char)*r))
        while (isalnum((unsigned char)*r) || *r == '_') ++r;
      t.kind = TOK_IDENT;
      if (r-q==2 && (q[0]=='n'||q[0]=='N') && (q[1]=='c'||q[1]=='C')) {
        t.kind=TOK_PRIM; t.sub=APL_P_NAME_CLASS;
      } else if (r-q==2 && (q[0]=='n'||q[0]=='N') && (q[1]=='l'||q[1]=='L')) {
        t.kind=TOK_PRIM; t.sub=APL_P_NAME_LIST;
      } else if (match_kw(q, (size_t)(r - q), "FCALL")) {
        t.kind = TOK_PRIM; t.sub = APL_P_FOREIGN_CALL;
      }
      t.len = (size_t)(r - p);
      ts[len++] = t;
      p = r;
      continue;
    }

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
    case 0x2229: t.kind = TOK_PRIM; t.sub = APL_P_INTERSECTION; break;  /* ∩ */
    case 0x222A: t.kind = TOK_PRIM; t.sub = APL_P_UNIQUE; break;        /* ∪ */
    case 0x2367: t.kind = TOK_PRIM; t.sub = APL_P_NUB_COUNT; break;     /* ⍧ */
    case 0x2378: t.kind = TOK_PRIM; t.sub = APL_P_WHERE; break;         /* ⍸ */
    case 0x2373: t.kind = TOK_PRIM; t.sub = APL_P_IOTA; break;          /* ⍳ */
    case ',': t.kind = TOK_PRIM; t.sub = APL_P_COMMA; break;
    case 0x236A: t.kind = TOK_PRIM; t.sub = APL_P_CATFIRST; break;      /* ⍪ */
    case 0x220A: t.kind = TOK_PRIM; t.sub = APL_P_MEMBER; break;        /* ∊ */
    case 0x2349: t.kind = TOK_PRIM; t.sub = APL_P_TRANSPOSE; break;     /* ⍉ */
    case 0x233D: t.kind = TOK_PRIM; t.sub = APL_P_REVERSE; break;       /* ⌽ */
    case 0x2296: t.kind = TOK_PRIM; t.sub = APL_P_REVERSE1; break;      /* ⊖ */
    case 0x2262: t.kind = TOK_PRIM; t.sub = APL_P_TALLY; break;         /* ≢ */
    case 0x2191: t.kind = TOK_PRIM; t.sub = APL_P_TAKE; break;          /* ↑ */
    case 0x2193: t.kind = TOK_PRIM; t.sub = APL_P_DROP; break;          /* ↓ */
    case 0x22A2: t.kind = TOK_PRIM; t.sub = APL_P_RIGHT; break;         /* ⊢ */
    case 0x22A3: t.kind = TOK_PRIM; t.sub = APL_P_LEFT; break;          /* ⊣ */
    case 0x2283: t.kind = TOK_PRIM; t.sub = APL_P_FIRST; break;         /* ⊃ */
    case 0x2282: t.kind = TOK_PRIM; t.sub = APL_P_ENCLOSE; break;       /* ⊂ */
    case 0x2261: t.kind = TOK_PRIM; t.sub = APL_P_MATCH; break;         /* ≡ */
    case 0x236C: t.kind = TOK_ZILDE; break;                             /* ⍬ */
    case 0x234B: t.kind = TOK_PRIM; t.sub = APL_P_GRADE_UP; break;      /* ⍋ */
    case 0x2352: t.kind = TOK_PRIM; t.sub = APL_P_GRADE_DOWN; break;    /* ⍒ */
    case '/': t.kind = TOK_MOP; t.sub = APL_OP_REDUCE; break;
    case 0x233F: t.kind = TOK_MOP; t.sub = APL_OP_REDUCE1; break;       /* ⌿ */
    case '\\': t.kind = TOK_MOP; t.sub = APL_OP_SCAN; break;
    case 0x2340: t.kind = TOK_MOP; t.sub = APL_OP_SCAN1; break;         /* ⍀ */
    case 0x2368: t.kind = TOK_MOP; t.sub = APL_OP_COMMUTE; break;       /* ⍨ */
    case 0x00A8: t.kind = TOK_MOP; t.sub = APL_OP_EACH; break;          /* ¨ */
    case '.': t.kind = TOK_DOP; t.sub = APL_OP_INNER; break;
    case 0x2365: t.kind = TOK_DOP; t.sub = APL_OP_OVER; break;          /* ⍥ */
    case 0x235B: t.kind = TOK_DOP; t.sub = APL_OP_BEHIND; break;        /* ⍛ */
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
  int nest_depth;
  uint8_t dfn_shadow[64]; /* bit 0: local `w` assigned; bit 1: local `a` assigned */
} Parser;

static AplStatus parse_segment(Parser *P, TokKind stop_tok, ParseItem *out);

static bool is_bound_func(const AplCtx *ctx, const char *name, uint32_t hash) {
  AplBinding *b = apl_lookup_var(ctx, name, hash);
  return b && b->is_func;
}

/* Collapse adjacent numeric literals `1 2 3`, `1J2 3J4`, or huge bignums
 * into one dense homogeneous vector literal. */
static AplStatus parse_num_strand(Parser *P, ParseItem *out) {
  size_t start = P->pos;
  bool any_c128 = false, any_f64 = false, any_big = false, all_bool = true;
  while (P->pos < P->len && P->toks[P->pos].kind == TOK_NUM) {
    const AplTok *tk = &P->toks[P->pos];
    if (tk->is_c128)     { any_c128 = true; all_bool = false; }
    else if (tk->is_f64) { any_f64 = true;  all_bool = false; }
    else if (tk->is_big) { any_big = true;  all_bool = false; }
    else if (tk->i64 != 0 && tk->i64 != 1) all_bool = false;
    P->pos++;
  }
  size_t cnt = P->pos - start;
  AplArray arr;
  AplStatus st = APL_OK;
  if (cnt == 1) {
    const AplTok *tk = &P->toks[start];
    if (tk->is_c128) st = apl_scalar_c128(P->ctx, c128_make(tk->f64, tk->im), &arr);
    else if (tk->is_f64) st = apl_scalar_f64(P->ctx, tk->f64, &arr);
    else if (tk->is_big) {
      AplBig *b = apl_big_from_dec(tk->start, tk->len, tk->big_neg != 0);
      if (!b) return apl_set_err(P->ctx, APL_ERR_OOM, "WS FULL");
      int64_t sv = 0;
      if (apl_big_to_i64(b, &sv)) st = apl_scalar_i64(P->ctx, sv, &arr);
      else st = apl_scalar_big(P->ctx, b, &arr);
      apl_big_release(b);
    } else st = apl_scalar_i64(P->ctx, tk->i64, &arr);
  } else {
    uint64_t ext[1] = {cnt};
    uint8_t elem = any_c128 ? APL_C128
                 : any_f64  ? APL_F64
                 : any_big  ? APL_BIG
                 : all_bool ? APL_BOOL : APL_I64;
    st = apl_alloc(P->ctx, elem, 1, ext, &arr);
    if (st == APL_OK) {
      int64_t lo = INT64_MAX, hi = INT64_MIN;
      for (size_t i = 0; i < cnt; ++i) {
        const AplTok *tk = &P->toks[start + i];
        if (elem == APL_C128) {
          double re = tk->is_c128 || tk->is_f64 ? tk->f64 : (double)tk->i64;
          double im = tk->is_c128 ? tk->im : 0.0;
          if (tk->is_big) {
            AplBig *b = apl_big_from_dec(tk->start, tk->len, tk->big_neg != 0);
            re = b ? apl_big_to_f64(b) : 0.0;
            apl_big_release(b);
          }
          ((AplC128 *)arr.owner->data)[i] = c128_make(re, im);
        } else if (elem == APL_F64) {
          double v = tk->is_f64 ? tk->f64 : (double)tk->i64;
          if (tk->is_big) {
            AplBig *b = apl_big_from_dec(tk->start, tk->len, tk->big_neg != 0);
            v = b ? apl_big_to_f64(b) : 0.0;
            apl_big_release(b);
          }
          ((double *)arr.owner->data)[i] = v;
        } else if (elem == APL_BIG) {
          AplBig *b = tk->is_big ? apl_big_from_dec(tk->start, tk->len, tk->big_neg != 0)
                                 : apl_big_from_i64(tk->i64);
          if (!b) { apl_release(&arr); return apl_set_err(P->ctx, APL_ERR_OOM, "WS FULL"); }
          ((AplBig **)arr.owner->data)[i] = b;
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
      if ((elem == APL_BOOL || elem == APL_I64) && arr.owner) {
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

static AplStatus parse_str_lit(Parser *P, const AplTok *tk, ParseItem *out) {
  /* Count UTF-8 codepoints while unescaping doubled `''` -> `'`. */
  const char *p = tk->start, *end = tk->start + tk->len;
  uint64_t ncp = 0;
  for (const char *s = p; s < end;) {
    if (*s == '\'' && s + 1 < end && s[1] == '\'') { s += 2; ncp++; }
    else { (void)utf8_next(&s); ncp++; }
  }
  AplArray arr;
  AplStatus st;
  if (ncp == 1) {
    const char *s = p;
    uint32_t cp = (*s == '\'' && s + 1 < end && s[1] == '\'') ? '\'' : utf8_next(&s);
    st = apl_scalar_char(P->ctx, cp, &arr);
  } else {
    uint64_t ext[1] = {ncp};
    st = apl_alloc(P->ctx, APL_CHAR, 1, ext, &arr);
    if (st == APL_OK && ncp > 0) {
      uint32_t *dst = (uint32_t *)arr.owner->data;
      uint64_t w = 0;
      for (const char *s = p; s < end;) {
        if (*s == '\'' && s + 1 < end && s[1] == '\'') { dst[w++] = '\''; s += 2; }
        else dst[w++] = utf8_next(&s);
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
  } else if (tk->kind == TOK_STR) {
    P->pos++;
    AplStatus st = parse_str_lit(P, tk, out);
    if (st != APL_OK) return st;
  } else if (tk->kind == TOK_ZILDE) {
    P->pos++;
    uint64_t z[1] = {0};
    AplArray arr;
    AplStatus st = apl_alloc(P->ctx, APL_I64, 1, z, &arr);
    if (st != APL_OK) return st;
    AplExprId id = ast_add(P->ast, (AplNode){.kind = APL_N_LITERAL, .lit = arr});
    *out = (ParseItem){ITEM_VAL, id};
  } else if (tk->kind == TOK_DFN_ARG) {
    if (P->dfn_depth <= 0)
      return apl_set_err(P->ctx, APL_ERR_SYNTAX, "SYNTAX ERROR: dfn argument outside '{...}'");
    P->pos++;
    AplExprId id = ast_add(P->ast, (AplNode){.kind = APL_N_DFN_ARG, .flags = tk->sub});
    *out = (ParseItem){(tk->sub == 2) ? ITEM_FN : ITEM_VAL, id};
  } else if (tk->kind == TOK_IDENT) {
    /* Inside dfns `{...}`, accept clean ASCII aliases `w`/`omega`, `a`/`alpha`,
     * and `rec`/`del` without reserving `a`/`w` as global keywords outside dfns.
     * Once a dfn assigns local `w ← ...`, subsequent `w` reads the local var
     * while `⍵` and `omega` continue to refer to the right argument. */
    uint8_t sh = (P->dfn_depth > 0 && P->dfn_depth <= 64) ? P->dfn_shadow[P->dfn_depth - 1] : 0;
    if (P->dfn_depth > 0 && (match_kw(tk->start, tk->len, "omega") ||
                             (!(sh & 1u) && match_kw(tk->start, tk->len, "w")))) {
      P->pos++;
      AplExprId id = ast_add(P->ast, (AplNode){.kind = APL_N_DFN_ARG, .flags = 0});
      *out = (ParseItem){ITEM_VAL, id};
    } else if (P->dfn_depth > 0 && (match_kw(tk->start, tk->len, "alpha") ||
                                    (!(sh & 2u) && match_kw(tk->start, tk->len, "a")))) {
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
    if (P->dfn_depth < 64) P->dfn_shadow[P->dfn_depth] = 0;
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
    AplExprId subs[APL_MAX_RANK] = {0};
    unsigned n = 0;
    for (;;) {
      if (n == APL_MAX_RANK)
        return apl_set_err(P->ctx, APL_ERR_LIMIT, "RANK LIMIT: too many subscripts");
      if (P->pos >= P->len)
        return apl_set_err(P->ctx, APL_ERR_SYNTAX, "SYNTAX ERROR: missing ']'");
      if (P->toks[P->pos].kind != TOK_SEP && P->toks[P->pos].kind != TOK_RBRACK) {
        ParseItem idx;
        AplStatus st = parse_segment(P, TOK_RBRACK, &idx);
        if (st != APL_OK) return st;
        if (idx.cls != ITEM_VAL)
          return apl_set_err(P->ctx, APL_ERR_SYNTAX, "SYNTAX ERROR: index must be an array");
        subs[n] = idx.id;
      }
      ++n;
      if (P->pos < P->len && P->toks[P->pos].kind == TOK_RBRACK) { P->pos++; break; }
      if (P->pos >= P->len || P->toks[P->pos].kind != TOK_SEP || *P->toks[P->pos].start != ';')
        return apl_set_err(P->ctx, APL_ERR_SYNTAX, "SYNTAX ERROR: expected ';' or ']'");
      P->pos++;
    }
    if (n == 1 && subs[0]) { /* Preserve the ordinary vector indexing/idiom fast path. */
      out->id = ast_add(P->ast, (AplNode){.kind = APL_N_INDEX, .a = out->id, .b = subs[0]});
    } else {
      AplExprId list = 0;
      for (unsigned j = n; j-- > 0;) {
        list = ast_add(P->ast, (AplNode){.kind = APL_N_SUBSCRIPT, .a = subs[j], .b = list});
        if (!list) return apl_set_err(P->ctx, APL_ERR_OOM, "WS FULL: subscripts");
      }
      out->id = ast_add(P->ast, (AplNode){.kind = APL_N_INDEX_AXES, .a = out->id, .b = list});
    }
    if (!out->id) return apl_set_err(P->ctx, APL_ERR_OOM, "WS FULL: indexing");
  }
  return APL_OK;
}

/* Parse a segment up to `stop_tok` (or TOK_EOF / TOK_SEP), resolving:
 *  1. Assignments `name <- rhs` (right-to-left)
 *  2. Operator derivation (`f/`, `f\`, `f⍨`, `f.g`, `f⍤r`, `A/B` compress)
 *  3. Dyalog trains (when segment ends in a function) or right-to-left
 *     monadic/dyadic application (when segment ends in a value). */
static AplStatus parse_segment_inner(Parser *P, TokKind stop_tok, ParseItem *out);

static AplStatus parse_segment(Parser *P, TokKind stop_tok, ParseItem *out) {
  if (P->nest_depth >= 128)
    return apl_set_err(P->ctx, APL_ERR_LIMIT, "LIMIT ERROR: expression nesting depth > 128");
  P->nest_depth++;
  AplStatus st = parse_segment_inner(P, stop_tok, out);
  P->nest_depth--;
  return st;
}

static AplStatus parse_segment_inner(Parser *P, TokKind stop_tok, ParseItem *out) {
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
      if (P->dfn_depth > 0 && P->dfn_depth <= 64 && nt->len == 1 && nt->start[0] == 'w')
        P->dfn_shadow[P->dfn_depth - 1] |= 1u;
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
      bool composition = mod == APL_OP_OVER || mod == APL_OP_BEHIND;
      /* As the right function operand, / or ⌿ is replicate, not reduce. */
      if (composition && P->pos < P->len && P->toks[P->pos].kind == TOK_MOP &&
          (P->toks[P->pos].sub == APL_OP_REDUCE || P->toks[P->pos].sub == APL_OP_REDUCE1)) {
        uint8_t p = P->toks[P->pos++].sub == APL_OP_REDUCE ? APL_P_COMPRESS : APL_P_COMPRESS1;
        rhs = (ParseItem){ITEM_FN, ast_add(P->ast, (AplNode){.kind=APL_N_PRIM,.prim=p})};
      } else {
        AplStatus st = parse_atom(P, &rhs);
        if (st != APL_OK) return st;
      }
      if (composition && (items[nitems-1].cls != ITEM_FN || rhs.cls != ITEM_FN))
        return apl_set_err(P->ctx, APL_ERR_SYNTAX, "SYNTAX ERROR: composition needs function operands");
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
    if (P->pos < P->len && P->toks[P->pos].kind == TOK_ASSIGN) {
      AplExprId lhs = items[nitems - 1].id;
      const AplNode *sub = &P->ast->nodes[lhs];
      if ((sub->kind != APL_N_INDEX && sub->kind != APL_N_INDEX_AXES) ||
          P->ast->nodes[sub->a].kind != APL_N_VAR ||
          !strncmp(P->ast->nodes[sub->a].name, "⎕", 3))
        return apl_set_err(P->ctx, APL_ERR_SYNTAX, "SYNTAX ERROR: indexed assignment requires a named array");
      ++P->pos;
      ParseItem rhs;
      st = parse_segment(P, stop_tok, &rhs);
      if (st != APL_OK) return st;
      if (rhs.cls != ITEM_VAL)
        return apl_set_err(P->ctx, APL_ERR_SYNTAX, "SYNTAX ERROR: indexed assignment requires an array value");
      AplExprId set = ast_add(P->ast, (AplNode){.kind = APL_N_INDEX_SET, .a = lhs, .b = rhs.id});
      if (!set) return apl_set_err(P->ctx, APL_ERR_OOM, "WS FULL: indexed assignment");
      items[nitems - 1] = (ParseItem){ITEM_VAL, set};
      break;
    }
  }

  if (nitems == 0)
    return apl_set_err(P->ctx, APL_ERR_SYNTAX, "SYNTAX ERROR: empty expression");

  /* Dyalog general stranding: collapse runs of 2+ adjacent value atoms
   * (e.g. `(1 2) (3 4 5)`, `'cat' 'dog'`, `x y`) into an APL_N_STRAND chain. */
  {
    size_t w = 0, i = 0;
    while (i < nitems) {
      if (items[i].cls == ITEM_VAL && i + 1 < nitems && items[i + 1].cls == ITEM_VAL) {
        size_t j = i + 1;
        while (j < nitems && items[j].cls == ITEM_VAL) ++j;
        AplExprId strand = items[j - 1].id;
        for (size_t k = j - 1; k-- > i;) {
          strand = ast_add(P->ast, (AplNode){
              .kind = APL_N_STRAND, .a = items[k].id, .b = strand});
        }
        items[w++] = (ParseItem){ITEM_VAL, strand};
        i = j;
      } else {
        items[w++] = items[i++];
      }
    }
    nitems = w;
  }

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
