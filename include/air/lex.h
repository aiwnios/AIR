/* Shared lexical core for the C and HolyC frontends.
 *
 * This header owns the parts of tokenization that are identical in shape
 * between AIRcc's C frontend and the HolyC C bootstrap frontend: the
 * per-dialect identifier alphabet, the multi-byte punctuation longest-match
 * rule, and a stateless single-token scan over a NUL-terminated buffer.
 *
 * It deliberately does not own stream state, file/include stacks, macro
 * expansion, hash-table keyword lookup, numeric value conversion, string
 * unescaping or diagnostics. Those stay with the producer, which keeps the
 * existing HolyC `CLexer`/C `Tokens` contracts and their semantics intact.
 */
#pragma once

#include <stddef.h>
#include <stdint.h>
#include <string.h>

typedef enum AirLexDialect {
  AIR_LEX_DIALECT_C23 = 0,
  AIR_LEX_DIALECT_HOLYC = 1
} AirLexDialect;

/* Identifier character classes. START/CONT describe the dialect alphabet;
 * DOLLAR marks '$', which C admits in identifiers except in
 * assembler-with-cpp mode and HolyC never admits. */
enum {
  AIR_LEX_ID_START = 1,
  AIR_LEX_ID_CONT = 2,
  AIR_LEX_ID_DOLLAR = 4
};

#define AIR_LEX_ID_LETTER (AIR_LEX_ID_START | AIR_LEX_ID_CONT)

/* ASCII C alphabet: letters and '_' start and continue, digits continue,
 * '$' is an extension character (masked out by assembler-with-cpp). */
static const unsigned char air_lex_c23_id_class[256] = {
    ['_'] = AIR_LEX_ID_LETTER,
    ['$'] = AIR_LEX_ID_DOLLAR,
    ['a'] = AIR_LEX_ID_LETTER, ['b'] = AIR_LEX_ID_LETTER,
    ['c'] = AIR_LEX_ID_LETTER, ['d'] = AIR_LEX_ID_LETTER,
    ['e'] = AIR_LEX_ID_LETTER, ['f'] = AIR_LEX_ID_LETTER,
    ['g'] = AIR_LEX_ID_LETTER, ['h'] = AIR_LEX_ID_LETTER,
    ['i'] = AIR_LEX_ID_LETTER, ['j'] = AIR_LEX_ID_LETTER,
    ['k'] = AIR_LEX_ID_LETTER, ['l'] = AIR_LEX_ID_LETTER,
    ['m'] = AIR_LEX_ID_LETTER, ['n'] = AIR_LEX_ID_LETTER,
    ['o'] = AIR_LEX_ID_LETTER, ['p'] = AIR_LEX_ID_LETTER,
    ['q'] = AIR_LEX_ID_LETTER, ['r'] = AIR_LEX_ID_LETTER,
    ['s'] = AIR_LEX_ID_LETTER, ['t'] = AIR_LEX_ID_LETTER,
    ['u'] = AIR_LEX_ID_LETTER, ['v'] = AIR_LEX_ID_LETTER,
    ['w'] = AIR_LEX_ID_LETTER, ['x'] = AIR_LEX_ID_LETTER,
    ['y'] = AIR_LEX_ID_LETTER, ['z'] = AIR_LEX_ID_LETTER,
    ['A'] = AIR_LEX_ID_LETTER, ['B'] = AIR_LEX_ID_LETTER,
    ['C'] = AIR_LEX_ID_LETTER, ['D'] = AIR_LEX_ID_LETTER,
    ['E'] = AIR_LEX_ID_LETTER, ['F'] = AIR_LEX_ID_LETTER,
    ['G'] = AIR_LEX_ID_LETTER, ['H'] = AIR_LEX_ID_LETTER,
    ['I'] = AIR_LEX_ID_LETTER, ['J'] = AIR_LEX_ID_LETTER,
    ['K'] = AIR_LEX_ID_LETTER, ['L'] = AIR_LEX_ID_LETTER,
    ['M'] = AIR_LEX_ID_LETTER, ['N'] = AIR_LEX_ID_LETTER,
    ['O'] = AIR_LEX_ID_LETTER, ['P'] = AIR_LEX_ID_LETTER,
    ['Q'] = AIR_LEX_ID_LETTER, ['R'] = AIR_LEX_ID_LETTER,
    ['S'] = AIR_LEX_ID_LETTER, ['T'] = AIR_LEX_ID_LETTER,
    ['U'] = AIR_LEX_ID_LETTER, ['V'] = AIR_LEX_ID_LETTER,
    ['W'] = AIR_LEX_ID_LETTER, ['X'] = AIR_LEX_ID_LETTER,
    ['Y'] = AIR_LEX_ID_LETTER, ['Z'] = AIR_LEX_ID_LETTER,
    ['0'] = AIR_LEX_ID_CONT, ['1'] = AIR_LEX_ID_CONT,
    ['2'] = AIR_LEX_ID_CONT, ['3'] = AIR_LEX_ID_CONT,
    ['4'] = AIR_LEX_ID_CONT, ['5'] = AIR_LEX_ID_CONT,
    ['6'] = AIR_LEX_ID_CONT, ['7'] = AIR_LEX_ID_CONT,
    ['8'] = AIR_LEX_ID_CONT, ['9'] = AIR_LEX_ID_CONT};

/* HolyC identifiers are CP437: '@' and every byte >= 0x80 also belong to
 * the alphabet, and there is no '$' or Unicode extension. */
static const unsigned char air_lex_holyc_id_class[256] = {
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 0, 0, 0, 0, 0, 0,
    3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3,
    3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 0, 0, 0, 0, 3,
    0, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3,
    3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 0, 0, 0, 0, 0,
    3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3,
    3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3,
    3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3,
    3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3,
    3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3,
    3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3,
    3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3,
    3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3,
};

static inline const unsigned char *air_lex_id_class(AirLexDialect d) {
  return d == AIR_LEX_DIALECT_HOLYC ? air_lex_holyc_id_class
                                   : air_lex_c23_id_class;
}

/* C's '$' is an identifier character unless assembler-with-cpp is active;
 * HolyC never accepts it. */
static inline int air_lex_ident_start(AirLexDialect d, unsigned char c,
                                      int dollar_ok) {
  unsigned v = air_lex_id_class(d)[c];
  if (v & AIR_LEX_ID_START)
    return 1;
  return dollar_ok && d == AIR_LEX_DIALECT_C23 && (v & AIR_LEX_ID_DOLLAR);
}

static inline int air_lex_ident_cont(AirLexDialect d, unsigned char c,
                                     int dollar_ok) {
  unsigned v = air_lex_id_class(d)[c];
  if (v & AIR_LEX_ID_CONT)
    return 1;
  return dollar_ok && d == AIR_LEX_DIALECT_C23 && (v & AIR_LEX_ID_DOLLAR);
}

/* Longest-match length of the punctuation token starting at p. p must be
 * NUL-terminated. The C dialect keeps C23/GNU digraphs and '%:%:'; HolyC
 * keeps exactly the operators its lexer recognizes. */
static inline size_t air_lex_punct_len(AirLexDialect d, const char *p) {
  unsigned char a = (unsigned char)p[0], b = (unsigned char)p[1];
  if (!a || !b)
    return 1;
  if (d == AIR_LEX_DIALECT_HOLYC) {
    switch (a) {
    case '.':
      return b == '.' && p[2] == '.' ? 3 : 1;
    case '+':
    case '-':
      return b == a || b == '=' || (a == '-' && b == '>') ? 2 : 1;
    case '&':
    case '|':
    case '^':
      return b == a || b == '=' ? 2 : 1;
    case '=':
    case '!':
      return b == '=' ? 2 : 1;
    case '<':
    case '>':
      if (b == a)
        return p[2] == '=' ? 3 : 2;
      return b == '=' ? 2 : 1;
    case '*':
    case '/':
    case '%':
      return b == '=' ? 2 : 1;
    default:
      return 1;
    }
  }
  switch (a) {
  case '%':
    if (b == ':')
      return p[2] == '%' && p[3] == ':' ? 4 : 2;
    return b == '=' || b == '>' ? 2 : 1;
  case '<':
    if (b == '<')
      return p[2] == '=' ? 3 : 2;
    return b == '=' || b == ':' || b == '%' ? 2 : 1;
  case '>':
    if (b == '>')
      return p[2] == '=' ? 3 : 2;
    return b == '=' ? 2 : 1;
  case '.':
    return b == '.' && p[2] == '.' ? 3 : 1;
  case '-':
    return b == '-' || b == '=' || b == '>' ? 2 : 1;
  case '+':
  case '&':
  case '|':
    return b == a || b == '=' ? 2 : 1;
  case ':':
    return b == ':' || b == '>' ? 2 : 1;
  case '#':
    return b == '#' ? 2 : 1;
  case '*':
  case '/':
  case '=':
  case '!':
  case '^':
    return b == '=' ? 2 : 1;
  default:
    return 1;
  }
}

typedef enum AirLexKind {
  AIR_LEX_EOF,
  AIR_LEX_SPACE,
  AIR_LEX_NEWLINE,
  AIR_LEX_COMMENT,
  AIR_LEX_IDENT,
  AIR_LEX_NUMBER,
  AIR_LEX_STRING,
  AIR_LEX_CHARACTER,
  AIR_LEX_PUNCT,
  AIR_LEX_OTHER
} AirLexKind;

enum {
  AIR_LEX_F_UNTERMINATED = 1, /* comment or literal ended at NUL */
  AIR_LEX_F_NESTED_COMMENT = 2,
  AIR_LEX_F_EXTENDED_IDENT = 4, /* non-ASCII/UCN identifier unit */
  AIR_LEX_F_LITERAL_PREFIX = 8,
  AIR_LEX_F_FALLBACK = 16 /* unterminated prefixed literal became ident */
};

/* One extended identifier unit (C UCN or UTF-8 character). Returns the byte
 * length when the unit is valid at this position, zero otherwise. `initial`
 * distinguishes the XID_Start from the XID_Continue check. */
typedef size_t (*AirLexExtIdFn)(const char *p, int initial, void *ctx);

typedef struct AirLexConfig {
  AirLexDialect dialect;
  int dollar_ident; /* C only: false in assembler-with-cpp mode */
  AirLexExtIdFn ext_id;
  void *ext_ctx;
} AirLexConfig;

typedef struct AirLexToken {
  AirLexKind kind;
  const char *start;
  size_t len;
  unsigned flags;
} AirLexToken;

static const unsigned char air_lex_literal_prefix[256] = {
    ['"'] = 1, ['\''] = 1, ['u'] = 1, ['U'] = 1, ['L'] = 1};

static inline size_t air_lex_zero(AirLexToken *t, AirLexKind kind,
                                  const char *p, size_t n) {
  t->kind = kind;
  t->start = p;
  t->len = n;
  t->flags = 0;
  return n;
}

/* Scan one token. The buffer must be NUL-terminated. This is a pure span
 * function: it neither allocates nor reports diagnostics. */
static inline size_t air_lex_scan(const char *p, const AirLexConfig *cfg,
                                  AirLexToken *t) {
  const unsigned char *s = (const unsigned char *)p;
  AirLexDialect d = cfg->dialect;
  unsigned char c = s[0];
  size_t n = 0;
  if (!c)
    return air_lex_zero(t, AIR_LEX_EOF, p, 0);
  if (d == AIR_LEX_DIALECT_HOLYC) {
    if (c == ' ' || c == '\t' || c == 0x1f || c == '\r' || c == 5) {
      for (n = 1; s[n] == ' ' || s[n] == '\t' || s[n] == 0x1f || s[n] == '\r' ||
                  s[n] == 5;)
        ++n;
      return air_lex_zero(t, AIR_LEX_SPACE, p, n);
    }
    if (c == '\n')
      return air_lex_zero(t, AIR_LEX_NEWLINE, p, 1);
    if (c == '/' && (s[1] == '/' || s[1] == '*')) {
      if (s[1] == '/') {
        for (n = 2; s[n] && s[n] != '\n';)
          ++n;
        return air_lex_zero(t, AIR_LEX_COMMENT, p, n);
      }
      unsigned depth = 1;
      n = 2;
      while (s[n]) {
        if (s[n] == '/' && s[n + 1] == '*') {
          ++depth;
          n += 2;
        } else if (s[n] == '*' && s[n + 1] == '/') {
          n += 2;
          if (!--depth)
            break;
        } else
          ++n;
      }
      air_lex_zero(t, AIR_LEX_COMMENT, p, n);
      if (depth)
        t->flags |= AIR_LEX_F_UNTERMINATED;
      else if (n > 4)
        t->flags |= AIR_LEX_F_NESTED_COMMENT;
      return n;
    }
    if (air_lex_ident_start(d, c, 0)) {
      for (n = 1; air_lex_ident_cont(d, s[n], 0);)
        ++n;
      return air_lex_zero(t, AIR_LEX_IDENT, p, n);
    }
    if (c >= '0' && c <= '9') {
      n = 1;
      if (c == '0' && (s[1] == 'x' || s[1] == 'X')) {
        n = 2;
        while ((s[n] >= '0' && s[n] <= '9') || (s[n] >= 'a' && s[n] <= 'f') ||
               (s[n] >= 'A' && s[n] <= 'F'))
          ++n;
      } else if (c == '0' && (s[1] == 'b' || s[1] == 'B')) {
        n = 2;
        while (s[n] == '0' || s[n] == '1')
          ++n;
      } else {
        while (s[n] >= '0' && s[n] <= '9')
          ++n;
        if (s[n] == '.' && s[n + 1] != '.') {
          ++n;
          while (s[n] >= '0' && s[n] <= '9')
            ++n;
        }
        if (s[n] == 'e' || s[n] == 'E') {
          ++n;
          if (s[n] == '+' || s[n] == '-')
            ++n;
          while (s[n] >= '0' && s[n] <= '9')
            ++n;
        }
      }
      /* Posit suffixes are part of the numeric token in HolyC. */
      if (s[n] == 'p' && s[n + 1] == '3' && s[n + 2] == '2')
        n += 3;
      else if (s[n] == 'p' && s[n + 1] == '6' && s[n + 2] == '4')
        n += 3;
      return air_lex_zero(t, AIR_LEX_NUMBER, p, n);
    }
    if (c == '"' || c == '\'') {
      unsigned char q = c;
      for (n = 1; s[n];) {
        if (s[n] == '\\') {
          n += s[n + 1] ? 2 : 1;
          continue;
        }
        if (s[n] == q) {
          ++n;
          return air_lex_zero(t, q == '"' ? AIR_LEX_STRING : AIR_LEX_CHARACTER,
                              p, n);
        }
        ++n;
      }
      air_lex_zero(t, q == '"' ? AIR_LEX_STRING : AIR_LEX_CHARACTER, p, n);
      t->flags |= AIR_LEX_F_UNTERMINATED;
      return n;
    }
    n = air_lex_punct_len(d, p);
    return air_lex_zero(t, AIR_LEX_PUNCT, p, n);
  }

  /* C23. */
  if (c == ' ' || c == '\t' || c == '\v' || c == '\f') {
    for (n = 1; s[n] == ' ' || s[n] == '\t' || s[n] == '\v' || s[n] == '\f';)
      ++n;
    return air_lex_zero(t, AIR_LEX_SPACE, p, n);
  }
  if (c == '\n')
    return air_lex_zero(t, AIR_LEX_NEWLINE, p, 1);
  if (c == '/' && (s[1] == '/' || s[1] == '*')) {
    if (s[1] == '/') {
      const char *nl = strchr(p + 2, '\n');
      n = nl ? (size_t)(nl - p) : 2 + strlen(p + 2);
      return air_lex_zero(t, AIR_LEX_COMMENT, p, n);
    }
    {
      const char *end = strstr(p + 2, "*/");
      n = end ? (size_t)(end - p) : 2 + strlen(p + 2);
    }
    if (s[n]) {
      n += 2;
      return air_lex_zero(t, AIR_LEX_COMMENT, p, n);
    }
    air_lex_zero(t, AIR_LEX_COMMENT, p, n);
    t->flags |= AIR_LEX_F_UNTERMINATED;
    return n;
  }
  /* One table load instead of a five-way comparison chain per token. */
  if (air_lex_literal_prefix[c]) {
    unsigned prefix = c == '"' || c == '\'' ? 1 : 0;
    if (!prefix) {
      /* u8/u/U/L immediately followed by a quote. */
      unsigned k = c == 'u' ? (s[1] == '8' ? 2 : 1) : 1;
      if (s[k] == '\'' || s[k] == '"')
        prefix = k + 1;
    }
    if (prefix) {
      unsigned char delim = s[prefix - 1];
      const char *q = p + prefix;
      while (*q && *q != '\n' && (unsigned char)*q != delim) {
        if (*q == '\\') {
          ++q;
          if (!*q || *q == '\n')
            break;
        }
        ++q;
      }
      if ((unsigned char)*q == delim) {
        ++q;
        return air_lex_zero(
            t, delim == '"' ? AIR_LEX_STRING : AIR_LEX_CHARACTER, p,
            (size_t)(q - p));
      }
      /* Preserve the existing recovery: a prefixed literal devolves into
       * its prefix identifier minus the quote, a bare quote into one
       * punctuation byte. */
      if (prefix > 1) {
        air_lex_zero(t, AIR_LEX_IDENT, p, prefix - 1);
        t->flags |= AIR_LEX_F_FALLBACK;
        return t->len;
      }
      return air_lex_zero(t, AIR_LEX_PUNCT, p, 1);
    }
  }
  n = 0;
  const unsigned char *idc = air_lex_id_class(d);
  const int dollar = d == AIR_LEX_DIALECT_C23 && cfg->dollar_ident;
  unsigned char v0 = idc[c];
  if ((v0 & AIR_LEX_ID_START) || (dollar && (v0 & AIR_LEX_ID_DOLLAR)))
    n = 1;
  else if (cfg->ext_id && (c >= 128 || c == '\\'))
    n = cfg->ext_id(p, 1, cfg->ext_ctx);
  if (n) {
    const char *q = p + n;
    int extended = n > 1;
    for (;;) {
      unsigned char ch;
      while (((ch = idc[(unsigned char)*q]) & AIR_LEX_ID_CONT) ||
             (dollar && (ch & AIR_LEX_ID_DOLLAR)))
        ++q;
      unsigned char e = (unsigned char)*q;
      if (e >= 128 || e == '\\') {
        size_t m = cfg->ext_id ? cfg->ext_id(q, 0, cfg->ext_ctx) : 0;
        if (!m)
          break;
        q += m;
        extended = 1;
        continue;
      }
      break;
    }
    air_lex_zero(t, AIR_LEX_IDENT, p, (size_t)(q - p));
    if (extended)
      t->flags |= AIR_LEX_F_EXTENDED_IDENT;
    return t->len;
  }
  if ((c >= '0' && c <= '9') || (c == '.' && s[1] >= '0' && s[1] <= '9')) {
    const char *q = p + 1;
    while (*q) {
      if (*q == '.') {
        ++q;
        continue;
      }
      if ((*q == 'e' || *q == 'E' || *q == 'p' || *q == 'P') &&
          (q[1] == '+' || q[1] == '-')) {
        q += 2;
        continue;
      }
      if (*q == '\'' && ((q[1] >= '0' && q[1] <= '9') ||
                         (q[1] >= 'A' && q[1] <= 'Z') ||
                         (q[1] >= 'a' && q[1] <= 'z') || q[1] == '_')) {
        q += 2;
        continue;
      }
      if ((idc[(unsigned char)*q] & AIR_LEX_ID_CONT) ||
          (dollar && (idc[(unsigned char)*q] & AIR_LEX_ID_DOLLAR))) {
        ++q;
        continue;
      }
      if ((unsigned char)*q < 128 && *q != '\\')
        break;
      size_t m = cfg->ext_id ? cfg->ext_id(q, 0, cfg->ext_ctx) : 0;
      if (!m)
        break;
      q += m;
    }
    return air_lex_zero(t, AIR_LEX_NUMBER, p, (size_t)(q - p));
  }
  if (c >= 128)
    return air_lex_zero(t, AIR_LEX_OTHER, p, 0);
  n = air_lex_punct_len(d, p);
  return air_lex_zero(t, AIR_LEX_PUNCT, p, n);
}
