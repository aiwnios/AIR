/* The tokenizer handles preprocessing tokens, not C constants. In particular,
   0x1e+v is a single pp-number; its interpretation belongs to a later phase. */
#include "fe.h"
#include "air/lex.h"
#include "air/lex_class_span.h"
#include <stdlib.h>
#include <string.h>

static bool digit(int c) { return c >= '0' && c <= '9'; }
static int hexval(int c) {
  if (digit(c)) return c-'0';
  if (c >= 'a' && c <= 'f') return c-'a'+10;
  if (c >= 'A' && c <= 'F') return c-'A'+10;
  return -1;
}

/* Only line splices (\\\n or \\\r\n) need out-of-band line records because
   ordinary physical newlines remain as '\n' bytes in the prepared text.
   Recording only splice offsets keeps LF files with a handful of multiline
   macros to a few large memcpy chunks and a tiny offset array. */
typedef struct { size_t *off, count, length; char *text; const char *borrowed; } Source;
static void push_splice(size_t **off, size_t *count, size_t *cap, size_t pos) {
  if (*count == *cap) {
    *cap = *cap ? *cap * 2 : 16;
    size_t *grown = realloc(*off, *cap * sizeof(size_t));
    if (!grown) fe_error((SrcLoc){0}, "out of memory");
    *off = grown;
  }
  (*off)[(*count)++] = pos;
}
/* Normalization only removes bytes. For a transferred file buffer the
   write cursor never passes unread input, but the moved ranges can overlap. */
static Source prepare(const char *src, char *owned) {
  size_t n = strlen(src), i = 0, k = 0, cap = 0;
  if (n >= 3 && memcmp(src, "\xef\xbb\xbf", 3) == 0) i = 3;
  const char *start = src + i, *end = src + n;
  if (!memchr(start, '\r', (size_t)(end - start))) {
    /* Pure LF input: find the first \\\n splice with SIMD memchr('\\'). */
    const char *p = start, *first = NULL;
    while (p < end) {
      const char *bs = memchr(p, '\\', (size_t)(end - p));
      if (!bs) break;
      if (bs + 1 < end && bs[1] == '\n') { first = bs; break; }
      p = bs + 1;
    }
    if (!first) return (Source){.borrowed = start, .text = owned, .length = (size_t)(end - start)};
    Source s = {.text = owned ? owned : malloc((size_t)(end - start) + 1)};
    if (!s.text) fe_error((SrcLoc){0}, "out of memory");
    const char *seg = start;
    const char *bs = first;
    for (;;) {
      size_t chunk = (size_t)(bs - seg);
      if (chunk) { memmove(s.text + k, seg, chunk); k += chunk; }
      push_splice(&s.off, &s.count, &cap, k);
      seg = bs + 2;
      const char *scan = seg;
      bs = NULL;
      while (scan < end) {
        const char *hit = memchr(scan, '\\', (size_t)(end - scan));
        if (!hit) break;
        if (hit + 1 < end && hit[1] == '\n') { bs = hit; break; }
        scan = hit + 1;
      }
      if (!bs) break;
    }
    size_t tail = (size_t)(end - seg);
    if (tail) { memmove(s.text + k, seg, tail); k += tail; }
    s.text[k] = '\0';
    s.length = k;
    return s;
  }
  Source s = {.text = owned ? owned : malloc(n + 1)};
  if (!s.text) fe_error((SrcLoc){0}, "out of memory");
  while (i < n) {
    /* Only the last byte before a physical line ending can splice. */
    size_t len = strcspn(src + i, "\r\n");
    bool splice = i + len < n && len && src[i + len - 1] == '\\';
    memmove(s.text + k, src + i, len - splice);
    k += len - splice;
    i += len;
    if (i == n) break;
    if (src[i++] == '\r' && src[i] == '\n') ++i;
    if (splice) push_splice(&s.off, &s.count, &cap, k);
    else s.text[k++] = '\n';
  }
  s.text[k] = '\0';
  s.length = k;
  return s;
}

static bool scalar(uint32_t c) { return c<=0x10ffff && !(c>=0xd800 && c<=0xdfff); }
/* Returns the UTF-8 byte length, rejecting overlong encodings, surrogates,
   and truncation without reading beyond the terminating zero. */
static unsigned decode(const char *p, uint32_t *value) {
  unsigned char c=(unsigned char)*p;
  unsigned n = c>=0xc2 && c<=0xdf ? 2 : c>=0xe0 && c<=0xef ? 3 : c>=0xf0 && c<=0xf4 ? 4 : 0;
  if (!n) return 0;
  uint32_t u=c & ((1u<<(7-n))-1);
  for(unsigned j=1;j<n;j++) {
    c=(unsigned char)p[j]; if((c&0xc0)!=0x80) return 0;
    u=(u<<6) | (c&63);
  }
  if(!scalar(u) || (n==3 && u<0x800) || (n==4 && u<0x10000)) return 0;
  *value=u; return n;
}

/* C23 identifiers use Unicode XID_Start/XID_Continue. These compact range
   tables are derived from Unicode character properties, not another lexer. */
#include "lex_xid.inc"
#include "lex_nfc.inc"
static bool in_ranges(uint32_t c,const XidRange *r,size_t n) {
  size_t lo=0; while(lo<n) { size_t m=lo+(n-lo)/2; if(c<r[m].lo)n=m; else if(c>r[m].hi)lo=m+1; else return true; } return false;
}
/* The shared lexer owns the ASCII identifier alphabet. Only backslashes
   and high bytes require the Unicode decoder and XID range searches. */
static size_t extended_idunit(const char *p,bool initial,SrcLoc loc,bool assembler_cpp) {
  unsigned c=(unsigned char)*p; uint32_t value=0; size_t len=0;
  if(!assembler_cpp && c=='\\' && (p[1]=='u' || p[1]=='U')) {
    unsigned n=p[1]=='u'?4:8; len=2;
    for(unsigned i=0;i<n;++i) {
      int v=hexval((unsigned char)p[len]); if(v<0) fe_error(loc,"malformed universal character name");
      value=(value<<4)|(unsigned)v; ++len;
    }
    if(!scalar(value) || value<0xa0) fe_error(loc,"invalid universal character name in identifier");
  } else if(c>=128) {
    len=decode(p,&value); if(!len)fe_error(loc,"invalid UTF-8 sequence");
  } else return 0;
  bool valid=in_ranges(value,xid_start,sizeof xid_start/sizeof *xid_start);
  if(!valid && !initial) valid=in_ranges(value,xid_more,sizeof xid_more/sizeof *xid_more);
  return valid?len:0;
}

/* Adapter from the shared lexer's extended-unit hook to this frontend's
   Unicode/UCN validation. */
typedef struct { SrcLoc loc; bool assembler_cpp; } ExtIdCtx;
static size_t ext_idunit_cb(const char *p, int initial, void *ctx) {
  ExtIdCtx *c = ctx;
  return extended_idunit(p, initial, c->loc, c->assembler_cpp);
}

/* A literal header is one phase-3 preprocessing token; its contents are
   neither C tokens nor candidates for macro expansion. Macro-produced header
   names are assembled separately after replacement in pp.c. */
static bool contextual_header(const Tokens *v, size_t bol) {
  size_t end = v->len;
  if (end < bol+2 || !fe_eq(v->data[bol],"#"))
    return false;
  size_t op_idx=bol+1;
  while(op_idx<end && v->data[op_idx].kind==T_COMMENT)++op_idx;
  if(op_idx==end)return false;
  Tok op=v->data[op_idx];
  size_t arg=op_idx+1;
  while(arg<end && v->data[arg].kind==T_COMMENT)++arg;
  if(arg==end && (fe_eq(op,"include") || fe_eq(op,"embed") ||
                  fe_eq(op,"include_next") || fe_eq(op,"import")))
    return true;
  if (!(fe_eq(op,"if") || fe_eq(op,"elif")))return false;
  size_t last=end;
  while(last>arg && v->data[last-1].kind==T_COMMENT)--last;
  if(last==arg || !fe_eq(v->data[--last],"("))return false;
  while(last>arg && v->data[last-1].kind==T_COMMENT)--last;
  if(last==arg)return false;
  Tok query=v->data[last-1];
  return fe_eq(query,"__has_include") || fe_eq(query,"__has_embed") ||
         fe_eq(query,"__has_include_next");
}

/* The shared header-name rule can only recognize a directive whose
 * first non-comment token starts 'i' or 'e'. In particular #define
 * replacement lists can use the normal string and operator paths. */
static inline bool lex_maybe_header(const Tok *line, size_t count) {
  if (!count || !fe_eq(line[0],"#")) return false;
  if (count < 2 || line[1].kind == T_COMMENT) return true;
  char c = line[1].text[0];
  return c=='i'||c=='e';
}

/* Tok records can be moved or discarded while token spellings are still
 * referenced by macros, diagnostic paths and the AST. Keep stable, packed
 * NUL-terminated bytes; reserve on demand, not proportional to huge comments.
 * A short synthetic input (e.g. ##) must not commit an entire page. */
/* Single-byte ASCII tokens account for ~44% of all tokens; reuse immutable
   2-byte strings in .rodata so they never touch the spelling arena or memcpy. */
#define FE_C4(x) {(char)(x),0},{(char)((x)+1),0},{(char)((x)+2),0},{(char)((x)+3),0}
#define FE_C16(x) FE_C4(x),FE_C4((x)+4),FE_C4((x)+8),FE_C4((x)+12)
static const char single_byte_text[128][2]={
  FE_C16(0),FE_C16(16),FE_C16(32),FE_C16(48),
  FE_C16(64),FE_C16(80),FE_C16(96),FE_C16(112)
};
#undef FE_C16
#undef FE_C4

/* 1 = ASCII identifier-start [A-Za-z_], 2 = ASCII digit [0-9]. */
static const unsigned char lex_char_tab[256] = {
  ['0']=2,['1']=2,['2']=2,['3']=2,['4']=2,['5']=2,['6']=2,['7']=2,['8']=2,['9']=2,
  ['A']=1,['B']=1,['C']=1,['D']=1,['E']=1,['F']=1,['G']=1,['H']=1,['I']=1,['J']=1,
  ['K']=1,['L']=1,['M']=1,['N']=1,['O']=1,['P']=1,['Q']=1,['R']=1,['S']=1,['T']=1,
  ['U']=1,['V']=1,['W']=1,['X']=1,['Y']=1,['Z']=1,['_']=1,
  ['a']=1,['b']=1,['c']=1,['d']=1,['e']=1,['f']=1,['g']=1,['h']=1,['i']=1,['j']=1,
  ['k']=1,['l']=1,['m']=1,['n']=1,['o']=1,['p']=1,['q']=1,['r']=1,['s']=1,['t']=1,
  ['u']=1,['v']=1,['w']=1,['x']=1,['y']=1,['z']=1,
};

/* Single-table ASCII dispatch so fe_lex_next_line routes every common byte in
 * one load + switch instead of cascading 10+ branch chains per token. */
enum {
  LD_SLOW = 0, LD_EOF, LD_NL, LD_SINGLE,
  LD_EQOP, LD_BINOP, LD_REL, LD_PERCENT, LD_QUOTE,
  LD_HASH, LD_COLON, LD_DOT, LD_SLASH,
  LD_DIGIT, LD_IDENT
};
static const unsigned char lex_dispatch[256] = {
  [0] = LD_EOF,
  ['\n'] = LD_NL,
  ['('] = LD_SINGLE, [')'] = LD_SINGLE, [';'] = LD_SINGLE, [','] = LD_SINGLE,
  ['{'] = LD_SINGLE, ['}'] = LD_SINGLE, ['['] = LD_SINGLE, [']'] = LD_SINGLE,
  ['~'] = LD_SINGLE, ['?'] = LD_SINGLE,
  ['='] = LD_EQOP, ['!'] = LD_EQOP, ['*'] = LD_EQOP, ['^'] = LD_EQOP,
  ['+'] = LD_BINOP, ['-'] = LD_BINOP, ['&'] = LD_BINOP, ['|'] = LD_BINOP,
  ['<'] = LD_REL, ['>'] = LD_REL,
  ['%'] = LD_PERCENT,
  ['"'] = LD_QUOTE, ['\''] = LD_QUOTE,
  ['#'] = LD_HASH, [':'] = LD_COLON, ['.'] = LD_DOT, ['/'] = LD_SLASH,
  ['0'] = LD_DIGIT, ['1'] = LD_DIGIT, ['2'] = LD_DIGIT, ['3'] = LD_DIGIT, ['4'] = LD_DIGIT,
  ['5'] = LD_DIGIT, ['6'] = LD_DIGIT, ['7'] = LD_DIGIT, ['8'] = LD_DIGIT, ['9'] = LD_DIGIT,
  ['A'] = LD_IDENT, ['B'] = LD_IDENT, ['C'] = LD_IDENT, ['D'] = LD_IDENT, ['E'] = LD_IDENT,
  ['F'] = LD_IDENT, ['G'] = LD_IDENT, ['H'] = LD_IDENT, ['I'] = LD_IDENT, ['J'] = LD_IDENT,
  ['K'] = LD_IDENT, ['L'] = LD_IDENT, ['M'] = LD_IDENT, ['N'] = LD_IDENT, ['O'] = LD_IDENT,
  ['P'] = LD_IDENT, ['Q'] = LD_IDENT, ['R'] = LD_IDENT, ['S'] = LD_IDENT, ['T'] = LD_IDENT,
  ['U'] = LD_IDENT, ['V'] = LD_IDENT, ['W'] = LD_IDENT, ['X'] = LD_IDENT, ['Y'] = LD_IDENT,
  ['Z'] = LD_IDENT, ['_'] = LD_IDENT,
  ['a'] = LD_IDENT, ['b'] = LD_IDENT, ['c'] = LD_IDENT, ['d'] = LD_IDENT, ['e'] = LD_IDENT,
  ['f'] = LD_IDENT, ['g'] = LD_IDENT, ['h'] = LD_IDENT, ['i'] = LD_IDENT, ['j'] = LD_IDENT,
  ['k'] = LD_IDENT, ['l'] = LD_IDENT, ['m'] = LD_IDENT, ['n'] = LD_IDENT, ['o'] = LD_IDENT,
  ['p'] = LD_IDENT, ['q'] = LD_IDENT, ['r'] = LD_IDENT, ['s'] = LD_IDENT, ['t'] = LD_IDENT,
  ['u'] = LD_IDENT, ['v'] = LD_IDENT, ['w'] = LD_IDENT, ['x'] = LD_IDENT, ['y'] = LD_IDENT,
  ['z'] = LD_IDENT,
};

/* Every byte before hash is the token kind, pragma state, or packed flags.
 * Copy a compiler-initialized prefix: this respects the target's bitfield
 * layout and avoids loading stale flags just to clear them one by one. */
static inline void lex_write_tok(Tok *t, uint8_t kind, uint32_t hash,
                                 const char *text, const char *path,
                                 unsigned line, unsigned col, bool spaced) {
  static const Tok fresh[2] = {{0}, {.spaced = 1}};
  memcpy(t, &fresh[spaced], offsetof(Tok, hash));
  t->kind = kind;
  t->hash = hash;
  t->text = text;
  t->loc.path = path;
  t->loc.line = line;
  t->loc.column = col;
}

static void init_cursor(FeLexCursor *c, const char *path, Source s,
                        bool assembler_cpp, bool keep_comments) {
  *c = (FeLexCursor){
      .path = path,
      .text = s.borrowed ? s.borrowed : s.text,
      .owned_text = s.text,
      .splice_off = s.off,
      .splice_count = s.count,
      .splice_idx = 0,
      .length = s.length,
      .i = 0,
      .line = 0,
      .line_start = 0,
      .assembler_cpp = assembler_cpp,
      .keep_comments = keep_comments,
      .eof = false,
  };
}

void fe_lex_cursor_init(FeLexCursor *c, const char *path, const char *input,
                        bool assembler_cpp, bool keep_comments) {
  init_cursor(c, path, prepare(input, NULL), assembler_cpp, keep_comments);
}

void fe_lex_cursor_take(FeLexCursor *c, const char *path, char *input,
                        bool assembler_cpp, bool keep_comments) {
  init_cursor(c, path, prepare(input, input), assembler_cpp, keep_comments);
}

void fe_lex_cursor_free(FeLexCursor *c) {
  free(c->owned_text);
  free(c->splice_off);
  c->owned_text = NULL;
  c->splice_off = NULL;
}

static inline bool lex_macro_filter_hit(const uint32_t *filter,
                                        unsigned words_mask, uint32_t h) {
  uint32_t m = (UINT32_C(1) << (h & 31u)) | (UINT32_C(1) << ((h >> 16) & 31u));
  return (filter[(h >> 5) & words_mask] & m) == m;
}

static inline void lex_advance_splices_before(const FeLexCursor *cur,
                                              const char *text, const char *limit,
                                              const char *sentinel,
                                              size_t *line, const char **line_start,
                                              size_t *splice_idx,
                                              const char **next_splice) {
  while (*next_splice < limit) {
    ++(*line);
    if (*next_splice > *line_start) *line_start = *next_splice;
    ++(*splice_idx);
    *next_splice = (*splice_idx < cur->splice_count)
                       ? text + cur->splice_off[*splice_idx]
                       : sentinel;
  }
}

/* Out-of-line slow path for rare tokens (headers, UCN/UTF-8 identifiers,
 * floats/pp-numbers with dots/exponents, digraphs, -C comments, unterminated
 * literals) so fe_lex_next_line keeps a compact frame and stays register-bound. */
#if defined(__GNUC__) || defined(__clang__)
__attribute__((noinline))
#endif
static int lex_slow_token(FeLexCursor *cur, Tokens *dst, size_t bol,
                          const uint32_t *macro_filter,
                          unsigned filter_words_mask,
                          const char **pp, size_t *linep,
                          const char **line_startp, size_t *splice_idxp,
                          const char **next_splicep, const char *sentinel,
                          bool *spacedp, bool *cleanp, unsigned *end_line_out) {
  const char *text = cur->text;
  const char *p = *pp;
  unsigned char c = (unsigned char)*p;
  SrcLoc loc = {cur->path, (unsigned)(*linep) + 1,
                (unsigned)(p - *line_startp) + 1};
  ExtIdCtx extctx = {loc, cur->assembler_cpp};
  AirLexConfig cfg = {.dialect = AIR_LEX_DIALECT_C23,
                      .dollar_ident = !cur->assembler_cpp,
                      .ext_id = ext_idunit_cb,
                      .ext_ctx = &extctx};
  AirLexToken tk;
  air_lex_scan(p, &cfg, &tk);
  if (tk.kind == AIR_LEX_SPACE) {
    *pp = p + tk.len;
    *spacedp = true;
    return 0;
  }
  if (tk.kind == AIR_LEX_NEWLINE) {
    unsigned nl_line = (unsigned)(*linep) + 1;
    ++p;
    ++(*linep);
    *line_startp = p;
    *pp = p;
    if (dst->len > bol) {
      if (end_line_out) *end_line_out = nl_line;
      return 1;
    }
    *spacedp = false;
    return 0;
  }
  if (tk.kind == AIR_LEX_COMMENT) {
    if (tk.flags & AIR_LEX_F_UNTERMINATED)
      fe_error(loc, "unterminated block comment");
    if (cur->keep_comments) {
      *cleanp = false;
      fe_push(dst, (Tok){.kind = T_COMMENT, .text = fe_spell_save(p, tk.len),
                         .loc = loc, .spaced = *spacedp});
    }
    const char *end = p + tk.len;
    if (p[1] == '*') {
      const char *from = p, *nl;
      while ((nl = memchr(from, '\n', (size_t)(end - from))) != NULL) {
        ++(*linep);
        from = nl + 1;
        *line_startp = from;
      }
      lex_advance_splices_before(cur, text, end, sentinel, linep, line_startp,
                                 splice_idxp, next_splicep);
    }
    *pp = end;
    *spacedp = !cur->keep_comments;
    return 0;
  }
  if ((c == '<' || c == '"') && contextual_header(dst, bol)) {
    unsigned char closer = c == '<' ? '>' : '"';
    const char *q;
    for (q = p + 1; *q && *q != '\n' && (unsigned char)*q != closer; ++q) {}
    if ((unsigned char)*q == closer && q != p + 1) {
      size_t len = (size_t)(q + 1 - p);
      fe_push(dst, (Tok){.kind = T_HEADER, .text = fe_spell_save(p, len),
                         .loc = loc, .spaced = *spacedp});
      *pp = p + len;
      *spacedp = false;
      return 0;
    }
  }
  TokenKind kind;
  bool extended = false;
  const char *q = p + tk.len;
  switch (tk.kind) {
  case AIR_LEX_IDENT:
    kind = T_IDENT;
    extended = (tk.flags & AIR_LEX_F_EXTENDED_IDENT) != 0;
    break;
  case AIR_LEX_NUMBER: kind = T_NUMBER; break;
  case AIR_LEX_STRING: kind = T_STRING; break;
  case AIR_LEX_CHARACTER: kind = T_CHARACTER; break;
  case AIR_LEX_PUNCT: kind = T_PUNCT; break;
  case AIR_LEX_OTHER:
    kind = T_PUNCT;
    { uint32_t u; size_t n = decode(p, &u); if (!n) fe_error(loc, "invalid UTF-8 sequence"); q = p + n; }
    break;
  default: kind = T_PUNCT; break;
  }
  size_t len = (size_t)(q - p);
  Tok *t = fe_append_token(dst);
  *t = (Tok){.kind = (uint8_t)kind, .loc = loc, .spaced = *spacedp};
  if (extended) validate_name(t, p, len);
  if (!t->text) {
    if (len == 1 && c < 128) {
      t->text = single_byte_text[c];
      if (kind == T_IDENT) t->hash = (2166136261u ^ c) * 16777619u;
    } else if (kind == T_IDENT) {
      uint32_t fnv = 0;
      t->text = fe_intern_ident(p, len, fe_ident_fast_hash(p, len), &fnv);
      t->hash = fnv;
    } else {
      t->text = fe_spell_save(p, len);
    }
  }
  if (kind == T_IDENT) {
    if (!t->hash) t->hash = fe_name_hash(t->text);
    if (*cleanp && macro_filter &&
        ((t->text[0] == '_' && (t->text[1] == '_' || strcmp(t->text, "_Pragma") == 0)) ||
         lex_macro_filter_hit(macro_filter, filter_words_mask, t->hash)))
      *cleanp = false;
  } else if (kind == T_PUNCT && *cleanp) {
    if ((dst->len == bol + 1 && fe_eq(*t, "#")) ||
        t->text[0] == '\'' || t->text[0] == '"')
      *cleanp = false;
  }
  *pp = p + len;
  *spacedp = false;
  return 0;
}

/* Hash and length only reject mismatches. Compare the entire slice once.
 * The self-hosted lexer otherwise calls memcmp twice for common short
 * identifiers, even where a host compiler inlines both comparisons. */
static inline bool lex_equal_id(const char *a, const char *b, size_t n) {
  return !memcmp(a, b, n);
}

bool fe_lex_next_line(FeLexCursor *cur, Tokens *dst,
                      const uint32_t *macro_filter, unsigned filter_words_mask,
                      bool *line_clean, unsigned *end_line_out) {
  if (cur->eof) return false;
  const char *path = cur->path;
  const char *text = cur->text;
  const char *sentinel = text + cur->length + 1;
  const bool keep_comments = cur->keep_comments;
  const char *p = text + cur->i;
  size_t line = cur->line;
  const char *line_start = text + cur->line_start;
  size_t splice_idx = cur->splice_idx;
  const char *next_splice = (splice_idx < cur->splice_count)
                                ? text + cur->splice_off[splice_idx]
                                : sentinel;
  size_t bol = dst->len;
  bool spaced = false;
  bool clean = true;
  /* Header-name contexts cannot appear after an ordinary macro directive
   * has been identified. Remember that across all tokens on this line. */
  bool maybe_header = true;
  /* Keep dst write cursor and identifier table pointers in locals so the
   * ASCII fast path avoids reloading struct/global memory on every token. */
  Tok *out_cur = dst->data + dst->len;
  Tok *out_end = dst->data + dst->cap;
  FeIdentSlot *ident_tab = fe_ident_tab;
  size_t ident_mask = fe_ident_mask;
#define LEX_NEXT_SLOT(slot_out) do { \
    if (out_cur == out_end) { \
      dst->len = (size_t)(out_cur - dst->data); \
      (slot_out) = fe_grow_tokens(dst); \
      out_cur = dst->data + dst->len; \
      out_end = dst->data + dst->cap; \
    } else { \
      (slot_out) = out_cur++; \
    } \
  } while (0)
  for (;;) {
    /* Strip horizontal whitespace inline before dispatching so spaces between
     * tokens never pay a second indirect jump-table dispatch. */
    if (*p == ' ' || *p == '\t') {
      do { ++p; } while (*p == ' ' || *p == '\t');
      spaced = true;
    }
#if defined(__GNUC__) || defined(__clang__)
    if (__builtin_expect(p >= next_splice, 0))
#else
    if (p >= next_splice)
#endif
    {
      do {
        ++line;
        line_start = next_splice;
        ++splice_idx;
        next_splice = (splice_idx < cur->splice_count)
                          ? text + cur->splice_off[splice_idx]
                          : sentinel;
      } while (p >= next_splice);
    }
    unsigned char c = (unsigned char)*p;
    /* AIR lowers the switch to a comparison tree. Keep identifiers and
     * single-byte delimiters on short paths through that dispatch. */
    unsigned dispatch = lex_dispatch[c];
    if (dispatch == LD_IDENT) {
      const char *q = p + 1;
      unsigned char stop;
      while (lex_char_tab[stop = *(const unsigned char *)q]) ++q;
      size_t len = (size_t)(q - p);
      if (stop < 128 && stop != '\\' && stop != '$' &&
          !(len <= 2 && (stop == '\'' || stop == '"'))) {
        uint32_t h;
        const char *id;
        if (len == 1) {
          h = (2166136261u ^ c) * 16777619u;
          id = single_byte_text[c];
        } else {
          uint32_t ih = fe_ident_fast_hash(p, len);
          if (ident_tab) {
            size_t idx = (size_t)ih & ident_mask;
            const FeIdentSlot *s = &ident_tab[idx];
            if (s->text) {
              if (s->ihash == ih && s->len == (uint32_t)len &&
                  lex_equal_id(s->text, p, len)) {
                h = fe_ident_cached_fnv(s->text);
                id = s->text;
                goto ident_ready;
              }
              const FeIdentSlot *s2 = &ident_tab[(idx + 1) & ident_mask];
              if (s2->text && s2->ihash == ih && s2->len == (uint32_t)len &&
                  lex_equal_id(s2->text, p, len)) {
                h = fe_ident_cached_fnv(s2->text);
                id = s2->text;
                goto ident_ready;
              }
            }
          }
          id = fe_intern_ident_slow(p, len, ih, &h);
          ident_tab = fe_ident_tab;
          ident_mask = fe_ident_mask;
        }
      ident_ready:
        /* Only '__*' builtins and '_Pragma' trigger special PP handling without
         * a user macro; single-underscore identifiers need only the Bloom check. */
        if (clean && macro_filter &&
            ((c == '_' && (p[1] == '_' || (len == 7 && memcmp(p, "_Pragma", 7) == 0))) ||
             lex_macro_filter_hit(macro_filter, filter_words_mask, h)))
          clean = false;
        Tok *t; LEX_NEXT_SLOT(t);
        lex_write_tok(t, T_IDENT, h, id, path,
                      (unsigned)line + 1, (unsigned)(p - line_start) + 1, spaced);
        p = q; spaced = false; continue;
      }
      goto slow;
    }
    if (dispatch == LD_SINGLE) {
      Tok *t; LEX_NEXT_SLOT(t);
      lex_write_tok(t, T_PUNCT, 0, single_byte_text[c], path,
                    (unsigned)line + 1, (unsigned)(p - line_start) + 1, spaced);
      ++p; spaced = false; continue;
    }
    switch (dispatch) {
    case LD_NL: {
      unsigned nl_line = (unsigned)line + 1;
      ++p; ++line; line_start = p;
      size_t cur_len = (size_t)(out_cur - dst->data);
      if (cur_len > bol) {
        dst->len = cur_len;
        cur->i = (size_t)(p - text); cur->line = line;
        cur->line_start = (size_t)(line_start - text);
        cur->splice_idx = splice_idx;
        if (line_clean) *line_clean = clean;
        if (end_line_out) *end_line_out = nl_line;
        return true;
      }
      spaced = false;
      continue;
    }
    case LD_EOF: {
      size_t cur_len = (size_t)(out_cur - dst->data);
      dst->len = cur_len;
      cur->i = (size_t)(p - text); cur->line = line;
      cur->line_start = (size_t)(line_start - text);
      cur->splice_idx = splice_idx;
      cur->eof = true;
      if (cur_len > bol) {
        if (line_clean) *line_clean = clean;
        if (end_line_out) *end_line_out = (unsigned)line + 1;
        return true;
      }
      return false;
    }
    case LD_DIGIT: {
      const char *q = p + 1;
      unsigned char stop;
      while (lex_char_tab[stop = *(const unsigned char *)q]) ++q;
      if (stop != '.' && stop != '\'' && stop != '+' && stop != '-' && stop < 128) {
        size_t len = (size_t)(q - p);
        Tok *t; LEX_NEXT_SLOT(t);
        lex_write_tok(t, T_NUMBER, 0,
                      len == 1 ? single_byte_text[c] : fe_spell_save(p, len),
                      path, (unsigned)line + 1, (unsigned)(p - line_start) + 1, spaced);
        p = q; spaced = false; continue;
      }
      break;
    }
    case LD_EQOP: {
      unsigned ln = (unsigned)line + 1, col = (unsigned)(p - line_start) + 1;
      Tok *t; LEX_NEXT_SLOT(t);
      if (p[1] == '=') {
        static const char *const eq2[4] = {"==", "!=", "*=", "^="};
        int idx = c == '=' ? 0 : c == '!' ? 1 : c == '*' ? 2 : 3;
        lex_write_tok(t, T_PUNCT, 0, eq2[idx], path, ln, col, spaced);
        p += 2; spaced = false; continue;
      }
      lex_write_tok(t, T_PUNCT, 0, single_byte_text[c], path, ln, col, spaced);
      ++p; spaced = false; continue;
    }
    case LD_BINOP: {
      unsigned char c1 = (unsigned char)p[1];
      unsigned ln = (unsigned)line + 1, col = (unsigned)(p - line_start) + 1;
      if (c1 == c) {
        static const char *const dup2[4] = {"++", "--", "&&", "||"};
        int idx = c == '+' ? 0 : c == '-' ? 1 : c == '&' ? 2 : 3;
        Tok *t; LEX_NEXT_SLOT(t);
        lex_write_tok(t, T_PUNCT, 0, dup2[idx], path, ln, col, spaced);
        p += 2; spaced = false; continue;
      }
      if (c1 != '=' && !(c == '-' && c1 == '>')) {
        Tok *t; LEX_NEXT_SLOT(t);
        lex_write_tok(t, T_PUNCT, 0, single_byte_text[c], path, ln, col, spaced);
        ++p; spaced = false; continue;
      }
      if (c == '-' && c1 == '>') {
        Tok *t; LEX_NEXT_SLOT(t);
        lex_write_tok(t, T_PUNCT, 0, "->", path, ln, col, spaced);
        p += 2; spaced = false; continue;
      }
      break;
    }
    case LD_REL: {
      if (c == '<' && maybe_header) {
        if (lex_maybe_header(dst->data+bol,(size_t)(out_cur-dst->data)-bol)) break;
        maybe_header = false;
      }
      unsigned char c1 = (unsigned char)p[1];
      unsigned ln = (unsigned)line + 1, col = (unsigned)(p - line_start) + 1;
      if (c1 == '=') {
        Tok *t; LEX_NEXT_SLOT(t);
        lex_write_tok(t, T_PUNCT, 0, c == '<' ? "<=" : ">=", path, ln, col, spaced);
        p += 2; spaced = false; continue;
      }
      if (c1 == c && p[2] != '=') {
        Tok *t; LEX_NEXT_SLOT(t);
        lex_write_tok(t, T_PUNCT, 0, c == '<' ? "<<" : ">>", path, ln, col, spaced);
        p += 2; spaced = false; continue;
      }
      if (c1 != c && !(c == '<' && (c1 == ':' || c1 == '%'))) {
        Tok *t; LEX_NEXT_SLOT(t);
        lex_write_tok(t, T_PUNCT, 0, single_byte_text[c], path, ln, col, spaced);
        ++p; spaced = false; continue;
      }
      break;
    }
    case LD_PERCENT:
      if (p[1] != '=' && p[1] != ':' && p[1] != '>') {
        Tok *t; LEX_NEXT_SLOT(t);
        lex_write_tok(t, T_PUNCT, 0, single_byte_text['%'], path,
                      (unsigned)line + 1, (unsigned)(p - line_start) + 1, spaced);
        ++p; spaced = false; continue;
      }
      break;
    case LD_QUOTE: {
      if (c == '"' && maybe_header) {
        if (lex_maybe_header(dst->data+bol,(size_t)(out_cur-dst->data)-bol)) break;
        maybe_header = false;
      }
      const char *q = p + 1;
      while (*q && *q != '\n' && (unsigned char)*q != c) {
        if (*q == '\\') {
          ++q;
          if (!*q || *q == '\n') break;
        }
        ++q;
        /* Most literals are short; let libc find the next special byte
         * only once the scalar scan has reached a longer segment. */
        if ((size_t)(q-p)>=8) {
          const char *reject = c=='"' ? "\n\\\"" : "\n\\'";
          for (;;) {
            q += strcspn(q,reject);
            if (*q!='\\') break;
            ++q;
            if (!*q || *q=='\n') break;
            ++q;
          }
          break;
        }
      }
      if ((unsigned char)*q == c) {
        ++q;
        size_t len = (size_t)(q - p);
        Tok *t; LEX_NEXT_SLOT(t);
        lex_write_tok(t, c == '"' ? T_STRING : T_CHARACTER, 0,
                      fe_spell_save(p, len), path,
                      (unsigned)line + 1, (unsigned)(p - line_start) + 1, spaced);
        p = q; spaced = false; continue;
      }
      break;
    }
    case LD_HASH:
      if (p[1] != '#') {
        if ((size_t)(out_cur - dst->data) == bol) clean = false;
        Tok *t; LEX_NEXT_SLOT(t);
        lex_write_tok(t, T_PUNCT, 0, single_byte_text['#'], path,
                      (unsigned)line + 1, (unsigned)(p - line_start) + 1, spaced);
        ++p; spaced = false; continue;
      }
      break;
    case LD_COLON:
      if (p[1] != ':' && p[1] != '>') {
        Tok *t; LEX_NEXT_SLOT(t);
        lex_write_tok(t, T_PUNCT, 0, single_byte_text[':'], path,
                      (unsigned)line + 1, (unsigned)(p - line_start) + 1, spaced);
        ++p; spaced = false; continue;
      }
      break;
    case LD_DOT:
      if (!(p[1] >= '0' && p[1] <= '9') && p[1] != '.') {
        Tok *t; LEX_NEXT_SLOT(t);
        lex_write_tok(t, T_PUNCT, 0, single_byte_text['.'], path,
                      (unsigned)line + 1, (unsigned)(p - line_start) + 1, spaced);
        ++p; spaced = false; continue;
      }
      break;
    case LD_SLASH:
      if (!keep_comments) {
        if (p[1] == '/') {
          const char *nl = strchr(p + 2, '\n');
          p = nl ? nl : text + cur->length;
          spaced = true; continue;
        }
        if (p[1] == '*') {
          const char *cc = p + 2;
          for (;;) {
            const char *st = strchr(cc, '*');
            if (!st)
              fe_error((SrcLoc){path, (unsigned)line + 1, (unsigned)(p - line_start) + 1},
                       "unterminated block comment");
            if (st[1] == '/') { cc = st + 2; break; }
            cc = st + 1;
          }
          const char *from = p + 2, *nl;
          while ((nl = memchr(from, '\n', (size_t)(cc - from))) != NULL) {
            ++line; from = nl + 1; line_start = from;
          }
          lex_advance_splices_before(cur, text, cc, sentinel, &line, &line_start,
                                     &splice_idx, &next_splice);
          p = cc; spaced = true; continue;
        }
      }
      break;
    default: break;
    }
  slow:
    dst->len = (size_t)(out_cur - dst->data);
    int done = lex_slow_token(cur, dst, bol, macro_filter, filter_words_mask,
                              &p, &line, &line_start, &splice_idx, &next_splice,
                              sentinel, &spaced, &clean, end_line_out);
    out_cur = dst->data + dst->len;
    out_end = dst->data + dst->cap;
    ident_tab = fe_ident_tab;
    ident_mask = fe_ident_mask;
    if (done) {
      cur->i = (size_t)(p - text);
      cur->line = line;
      cur->line_start = (size_t)(line_start - text);
      cur->splice_idx = splice_idx;
      if (line_clean) *line_clean = clean;
      return true;
    }
  }
#undef LEX_NEXT_SLOT
}

static inline const char *skip_inactive_comment(const FeLexCursor *cur,
                                                const char *p,
                                                const char *sentinel,
                                                size_t *line,
                                                const char **line_start,
                                                size_t *splice_idx,
                                                const char **next_splice) {
  const char *text = cur->text, *start = p + 2;
  if (p[1] == '/') {
    const char *nl = strchr(start, '\n');
    return nl ? nl : text + cur->length;
  }
  const char *end = start;
  for (;;) {
    const char *star = strchr(end, '*');
    if (!star)
      fe_error((SrcLoc){cur->path, (unsigned)*line + 1,
                        (unsigned)(p - *line_start) + 1},
               "unterminated block comment");
    if (star[1] == '/') { end = star + 2; break; }
    end = star + 1;
  }
  const char *nl;
  while ((nl = memchr(start, '\n', (size_t)(end - start))) != NULL) {
    ++*line; start = nl + 1; *line_start = start;
  }
  lex_advance_splices_before(cur, text, end, sentinel, line, line_start,
                             splice_idx, next_splice);
  return end;
}

/* Skip non-directive lines inside inactive #if/#ifdef branches without
 * interning identifiers or allocating tokens. Block comments and quoted
 * literals are still scanned so a '#' inside them cannot prematurely match a
 * conditional directive, and nested #if/#else/#endif lines are lexed normally. */
bool fe_lex_skip_inactive_line(FeLexCursor *cur, Tokens *dst, unsigned *end_line_out) {
  if (cur->eof) return false;
  const char *text = cur->text;
  const char *sentinel = text + cur->length + 1;
  const char *p = text + cur->i;
  size_t line = cur->line;
  const char *line_start = text + cur->line_start;
  size_t splice_idx = cur->splice_idx;
  const char *next_splice = (splice_idx < cur->splice_count)
                                ? text + cur->splice_off[splice_idx]
                                : sentinel;
  for (;;) {
    /* Advance past leading spaces, tabs, blank lines, and comments at BOL. */
    bool bol_comment_hit = false;
    for (;;) {
      while (p >= next_splice) {
        ++line; line_start = next_splice;
        ++splice_idx;
        next_splice = (splice_idx < cur->splice_count)
                          ? text + cur->splice_off[splice_idx]
                          : sentinel;
      }
      unsigned char c = (unsigned char)*p;
      if (c == ' ' || c == '\t' || c == '\v' || c == '\f') { ++p; continue; }
      if (c == '\n') {
        ++p; ++line; line_start = p;
        bol_comment_hit = false;
        continue;
      }
      if (c == 0) {
        cur->i = (size_t)(p - text); cur->line = line;
        cur->line_start = (size_t)(line_start - text);
        cur->splice_idx = splice_idx; cur->eof = true;
        return false;
      }
      if (c == '/' && (p[1] == '/' || p[1] == '*')) {
        p = skip_inactive_comment(cur, p, sentinel, &line, &line_start,
                                  &splice_idx, &next_splice);
        bol_comment_hit = true;
        continue;
      }
      /* A '#' (or '%:' digraph) at line start (ignoring whitespace/comments
       * unless -C keep_comments) may be a conditional directive; delegate to
       * fe_lex_next_line so pp.c sees the exact directive tokens. */
      if ((!bol_comment_hit || !cur->keep_comments) &&
          (c == '#' || (c == '%' && p[1] == ':'))) {
        cur->i = (size_t)(p - text); cur->line = line;
        cur->line_start = (size_t)(line_start - text);
        cur->splice_idx = splice_idx;
        return fe_lex_next_line(cur, dst, NULL, 0, NULL, end_line_out);
      }
      break;
    }
    /* Non-directive line in an inactive branch: skip to newline while
     * respecting block comments and string/character literals. */
    for (;;) {
      p += strcspn(p, "\n/\"'");
      unsigned char c = (unsigned char)*p;
      if (c == '\n') {
        lex_advance_splices_before(cur, text, p, sentinel, &line, &line_start,
                                   &splice_idx, &next_splice);
        while (p >= next_splice) {
          ++line; line_start = next_splice;
          ++splice_idx;
          next_splice = (splice_idx < cur->splice_count)
                            ? text + cur->splice_off[splice_idx]
                            : sentinel;
        }
        ++p; ++line; line_start = p;
        break;
      }
      if (c == 0) {
        cur->i = (size_t)(p - text); cur->line = line;
        cur->line_start = (size_t)(line_start - text);
        cur->splice_idx = splice_idx; cur->eof = true;
        return false;
      }
      if (c == '/' && (p[1] == '/' || p[1] == '*')) {
        p = skip_inactive_comment(cur, p, sentinel, &line, &line_start,
                                  &splice_idx, &next_splice);
        continue;
      }
      if (c == '"' || c == '\'') {
        unsigned char q = c;
        ++p;
        while (*p && *p != '\n') {
          if (*p == '\\' && p[1] && p[1] != '\n') { p += 2; continue; }
          if ((unsigned char)*p == q) { ++p; break; }
          ++p;
        }
        continue;
      }
      ++p;
    }
  }
}

Tokens fe_lex_source(const char *path,const char *input,bool assembler_cpp,bool keep_comments) {
  FeLexCursor cur;
  fe_lex_cursor_init(&cur, path, input, assembler_cpp, keep_comments);
  Tokens v = {0};
  if (cur.length >= 64) {
    size_t est = cur.length / 5 + 64;
    if (est > 2600000u) est = 2600000u;
    fe_reserve_tokens(&v, est);
  }
  unsigned nl_line = 1;
  while (fe_lex_next_line(&cur, &v, NULL, 0, NULL, &nl_line)) {
    lex_write_tok(fe_append_token(&v), T_NL, 0, "\n", path, nl_line, 1, false);
  }
  lex_write_tok(fe_append_token(&v), T_EOF, 0, "", path, (unsigned)cur.line + 1,
                (unsigned)(cur.i - cur.line_start) + 1, false);
  fe_lex_cursor_free(&cur);
  return v;
}

Tokens fe_lex_mode(const char *path,const char *input,bool assembler_cpp) {
  return fe_lex_source(path,input,assembler_cpp,false);
}

Tokens fe_lex(const char *path,const char *input) {
  return fe_lex_mode(path,input,false);
}

/* Re-emission is also used after expansion, when two neighboring tokens can
   have come from unrelated replacement lists. Keep function-like macro names
   adjacent to their ( when printing raw tokens, but do not accidentally paste
   tokens, form a comment, or build an ellipsis from separate dots. */
/* Multi-byte spellings for serializer boundary checks; the lexer fast path
   above recognizes the same set. */
static const char *const longpunct[]={"%:%:","...","<<=",">>=","->","++","--","<<",">>","<=",">=","==","!=","&&","||","*=","/=","%=","+=","-=","&=","^=","|=","##","<:",":>","<%","%>","%:","::"};
bool fe_tokens_need_separator(const Tok *a,const Tok *b,unsigned dots) {
  const char *x=a->text, *y=b->text;
  if(a->kind==T_IDENT) {
    /* A dot-led pp-number cannot continue an identifier. Keep source
       adjacency for consumers such as ld's LINUX_2.6 version node. A
       digit-led number still needs separation to avoid merging tokens. */
    if(b->kind==T_IDENT || (b->kind==T_NUMBER && *y!='.')) return true;
    if((b->kind==T_STRING || b->kind==T_CHARACTER) &&
      (!strcmp(x,"u") || !strcmp(x,"U") || !strcmp(x,"L") || !strcmp(x,"u8"))) return true;
  }
  if(a->kind==T_NUMBER) {
    if(b->kind==T_IDENT || b->kind==T_NUMBER || *y=='.' || *y=='\'') return true;
    if((*y=='+' || *y=='-') && strchr("eEpP",x[strlen(x)-1])) return true;
  }
  if(a->kind==T_PUNCT) {
    if(!strcmp(x,"/") && (*y=='/' || *y=='*'))return true;
    /* Two single dots do not form a punctuation token. They must stay
       adjacent in e.g. .data..percpu, unless a third would form "...". */
    if(!strcmp(x,".") && ((dots>=2 && *y=='.') || digit((unsigned char)*y)))return true;
    if (x[0] && !x[1]) {
      unsigned char c=(unsigned char)*y;
      /* The first-byte-only prefix cases; retain the complete punctuator
       * list for longer tokens. '.' + '.' requires a third dot. */
      switch(x[0]){
      case '%': return c=='=' || c=='>' || c==':';
      case '<': return c=='=' || c=='<' || c==':' || c=='%';
      case '>': return c=='=' || c=='>';
      case '-': return c=='=' || c=='-' || c=='>';
      case '+': case '&': case '|': return c=='=' || c==(unsigned char)x[0];
      case '=': case '!': case '*': case '/': case '^': return c=='=';
      case '#': return c=='#';
      case ':': return c==':' || c=='>';
      case '.': return c=='.' && y[1]=='.';
      default:return false;
      }
    }
    /* Common delimiters like ; ( ) , { } [ ] cannot start any multi-byte punctuator. */
    switch(x[0]) {
      case '%': case '.': case '<': case '>': case '-': case '+': case '=':
      case '!': case '&': case '|': case '*': case '/': case '^': case '#': case ':': {
        size_t n=strlen(x);
        for(size_t i=0;i<sizeof longpunct/sizeof *longpunct;i++) {
          const char *p=longpunct[i]; size_t m=strlen(p);
          if(n<m && !memcmp(p,x,n) && !strncmp(y,p+n,m-n))return true;
        }
        break;
      }
      default: break;
    }
  }
  return false;
}
static void asm_source_marker(FILE *out,SrcLoc at){
  fprintf(out,"# %u \"",at.line);
  for(const char *p=at.path;*p;p++){
    if(*p=='"'||*p=='\\')fputc('\\',out);
    if(*p=='\n'||*p=='\r')fputs(*p=='\n'?"\\n":"\\r",out);
    else fputc(*p,out);
  }
  fputs("\"\n",out);
}
static void print_tokens(FILE *out,const Tokens *tokens,bool asm_debug) {
  const Tok *prev=NULL; bool explicit_nl=false; unsigned dots=0;
  const char *path=NULL;unsigned line=0;
  for(size_t i=0;i<tokens->len;i++)
    if(tokens->data[i].kind==T_NL) {explicit_nl=true;break;}
  for(size_t i=0;i<tokens->len;i++) {
    const Tok *t=&tokens->data[i];
    if(t->kind==T_EOF)break;
    if(t->kind==T_PRAGMA) {
      if(prev)fputc('\n',out);
      fprintf(out,"#pragma %s\n",t->text);
      prev=NULL; dots=0; line++; continue;
    }
    if(t->kind==T_NL) { fputc('\n',out); prev=NULL; dots=0; line++;continue; }
    if(prev) {
      if(!explicit_nl && (t->source_start || prev->loc.line!=t->loc.line || (prev->loc.path!=t->loc.path &&
         prev->loc.path && t->loc.path && strcmp(prev->loc.path,t->loc.path)!=0))) {fputc('\n',out);prev=NULL;dots=0;line++;}
      else if(t->spaced || fe_tokens_need_separator(prev,t,dots)){fputc(' ',out);dots=0;}
    }
    if(asm_debug&&!prev&&t->loc.path&&t->loc.line&&
       (!path||strcmp(path,t->loc.path)||line!=t->loc.line)){
      asm_source_marker(out,t->loc);
      path=t->loc.path;line=t->loc.line;
    }
    fputs(fe_spelling(*t),out); prev=t;
    dots=t->kind==T_PUNCT&&!strcmp(t->text,".") ? dots+1 : 0;
  }
  if(prev)fputc('\n',out);
}
void fe_print_tokens(FILE *out,const Tokens *tokens){print_tokens(out,tokens,false);}
void fe_print_asm_debug_tokens(FILE *out,const Tokens *tokens){print_tokens(out,tokens,true);}
