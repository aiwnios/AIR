/* Unit tests for the shared C/HolyC lexical core (air/lex.h). The scanners
 * are pure span functions, so each fixture is checked against the exact
 * token text, length and class the two frontends depend on. */
#include "air/lex.h"
#include "air/token.h"

#include <stdio.h>
#include <string.h>

static int failures;

#define CHECK(cond)                                                            \
  do {                                                                         \
    if (!(cond)) {                                                             \
      fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #cond);                \
      failures++;                                                              \
    }                                                                          \
  } while (0)

typedef struct {
  AirLexKind kind;
  size_t len;
} Expect;

static void check_sequence(AirLexDialect dialect, int dollar, const char *src,
                           const Expect *want, size_t count) {
  AirLexConfig cfg = {.dialect = dialect, .dollar_ident = dollar};
  const char *p = src;
  for (size_t i = 0; i < count; i++) {
    AirLexToken t;
    size_t n = air_lex_scan(p, &cfg, &t);
    CHECK(t.kind == want[i].kind);
    CHECK(t.len == want[i].len);
    CHECK(t.start == p);
    if (t.kind != AIR_LEX_EOF)
      CHECK(n == t.len);
    p += n;
  }
  CHECK(*p == 0);
}

int main(void) {
  /* C identifiers, dollar policy and pp-numbers. */
  {
    const Expect want[] = {
        {AIR_LEX_IDENT, 3},  {AIR_LEX_SPACE, 1}, {AIR_LEX_IDENT, 3},
        {AIR_LEX_SPACE, 1},  {AIR_LEX_IDENT, 5}, {AIR_LEX_NEWLINE, 1},
        {AIR_LEX_NUMBER, 4}, {AIR_LEX_SPACE, 1}, {AIR_LEX_NUMBER, 5},
        {AIR_LEX_SPACE, 1},  {AIR_LEX_NUMBER, 3}, {AIR_LEX_NEWLINE, 1},
    };
    check_sequence(AIR_LEX_DIALECT_C23, 1, "int a$b c_d12\n0x1e 3.5e+ 1'2\n",
                   want, sizeof want / sizeof *want);
    /* '$' leaves the identifier under assembler-with-cpp. */
    AirLexConfig asm_cfg = {.dialect = AIR_LEX_DIALECT_C23};
    AirLexToken t;
    CHECK(air_lex_scan("foo$bar", &asm_cfg, &t) == 3);
    CHECK(t.kind == AIR_LEX_IDENT);
    CHECK(air_lex_scan("$bar", &asm_cfg, &t) == 1);
    CHECK(t.kind == AIR_LEX_PUNCT);
  }

  /* C punctuation keeps digraphs and the four-byte '%:%:'. */
  {
    static const struct {
      const char *text;
      size_t len;
    } cases[] = {
        {"...", 3}, {"<<=", 3}, {">>=", 3}, {"%:%:", 4}, {"%:", 2},
        {"<:", 2},  {":>", 2},   {"<%", 2},   {"%>", 2},   {"::", 2},
        {"->", 2},  {"++", 2},   {"!=", 2},   {"##", 2},   {"+", 1},
        {"(", 1},   {"=", 1},
    };
    for (size_t i = 0; i < sizeof cases / sizeof *cases; i++)
      CHECK(air_lex_punct_len(AIR_LEX_DIALECT_C23, cases[i].text) ==
            cases[i].len);
  }

  /* HolyC punctuation has no digraphs and no '::'; '...' is the only
   * three-byte form. */
  {
    static const struct {
      const char *text;
      size_t len;
    } cases[] = {
        {"...", 3}, {"<<=", 3}, {">>=", 3}, {"^^", 2}, {"->", 2}, {"%=", 2},
        {"::", 1},  {"<:", 1},   {"##", 1},   {"%:", 1}, {"+", 1},  {"#", 1},
    };
    for (size_t i = 0; i < sizeof cases / sizeof *cases; i++)
      CHECK(air_lex_punct_len(AIR_LEX_DIALECT_HOLYC, cases[i].text) ==
            cases[i].len);
  }

  /* HolyC identifiers are CP437: '@' and high bytes continue a name. */
  {
    const Expect want[] = {
        {AIR_LEX_IDENT, 4}, {AIR_LEX_SPACE, 1}, {AIR_LEX_IDENT, 3},
        {AIR_LEX_SPACE, 1}, {AIR_LEX_NUMBER, 2}, {AIR_LEX_IDENT, 1},
        {AIR_LEX_NEWLINE, 1},
    };
    check_sequence(AIR_LEX_DIALECT_HOLYC, 0,
                   "a@b\xe8 \xe8zz 12x\n", want, sizeof want / sizeof *want);
  }

  /* Comments: C does not nest, HolyC does. */
  {
    AirLexConfig c_cfg = {.dialect = AIR_LEX_DIALECT_C23};
    AirLexConfig hc_cfg = {.dialect = AIR_LEX_DIALECT_HOLYC};
    AirLexToken t;
    const char *c = "/* a /* b */ c */";
    CHECK(air_lex_scan(c, &c_cfg, &t) == strlen("/* a /* b */"));
    CHECK(t.kind == AIR_LEX_COMMENT && !(t.flags & AIR_LEX_F_UNTERMINATED));
    const char *hc = "/* a /* b */ c */";
    CHECK(air_lex_scan(hc, &hc_cfg, &t) == strlen(hc));
    CHECK(t.kind == AIR_LEX_COMMENT);
    CHECK(t.flags & AIR_LEX_F_NESTED_COMMENT);
    CHECK(!(t.flags & AIR_LEX_F_UNTERMINATED));
    const char *open = "/* no end";
    CHECK(air_lex_scan(open, &c_cfg, &t) == strlen(open));
    CHECK(t.flags & AIR_LEX_F_UNTERMINATED);
  }

  /* Prefixed literals and their historical unterminated recovery. */
  {
    AirLexConfig cfg = {.dialect = AIR_LEX_DIALECT_C23};
    AirLexToken t;
    const char *s = "u8\"ab\" u'c' L\"d\"";
    CHECK(air_lex_scan(s, &cfg, &t) == 6);
    CHECK(t.kind == AIR_LEX_STRING);
    CHECK(air_lex_scan(s + 7, &cfg, &t) == 4);
    CHECK(t.kind == AIR_LEX_CHARACTER);
    CHECK(air_lex_scan(s + 12, &cfg, &t) == 4);
    CHECK(t.kind == AIR_LEX_STRING);
    /* Unterminated: the prefix becomes an identifier, a bare quote stays
     * a one-byte punctuation token. */
    CHECK(air_lex_scan("u8\"x", &cfg, &t) == 2);
    CHECK(t.kind == AIR_LEX_IDENT);
    CHECK(air_lex_scan("\"x", &cfg, &t) == 1);
    CHECK(t.kind == AIR_LEX_PUNCT);
  }

  /* Vector token stream: peek does not consume and unget retracts one. */
  {
    AirToken toks[3] = {{.kind = AIR_TOKEN_IDENT},
                        {.kind = AIR_TOKEN_PUNCT},
                        {.kind = AIR_TOKEN_EOF}};
    AirTokenVectorState st;
    AirTokenStream s = air_token_stream_vector(&st, toks, 3);
    CHECK(air_token_stream_peek(&s) == &toks[0]);
    CHECK(air_token_stream_peek(&s) == &toks[0]);
    CHECK(air_token_stream_next(&s) == &toks[0]);
    CHECK(air_token_stream_next(&s) == &toks[1]);
    air_token_stream_unget(&s);
    CHECK(air_token_stream_next(&s) == &toks[1]);
    CHECK(air_token_stream_next(&s) == &toks[2]);
    CHECK(air_token_stream_next(&s) == NULL);
  }

  /* HolyC numbers include posit suffixes and omit C's apostrophe. */
  {
    AirLexConfig cfg = {.dialect = AIR_LEX_DIALECT_HOLYC};
    AirLexToken t;
    CHECK(air_lex_scan("0b1010", &cfg, &t) == 6);
    CHECK(t.kind == AIR_LEX_NUMBER);
    CHECK(air_lex_scan("0x1e", &cfg, &t) == 4);
    CHECK(air_lex_scan("3.5e+2", &cfg, &t) == 6);
    CHECK(air_lex_scan("1.5p32", &cfg, &t) == 6);
    CHECK(air_lex_scan("12x", &cfg, &t) == 2);
  }

  if (failures)
    fprintf(stderr, "%d shared-lexer check(s) failed\n", failures);
  return failures != 0;
}
