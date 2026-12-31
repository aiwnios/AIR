/* AIRbrush: format the original C source, not a reconstruction of its AST.
 * Raw tokens own physical byte spans; PP tokens and optional actual parser
 * regions are separate views, so macro expansion never overwrites spelling. */
#define _POSIX_C_SOURCE 200809L
#include "../../c23/frontend/fe.h"
#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <unistd.h>

typedef struct {
  size_t start, end;
  bool protect, spliced, continuation;
} Line;
typedef enum {
  OP_UNKNOWN, OP_BINARY, OP_PREFIX, OP_POSTFIX, OP_CONFLICT, OP_DECL_STAR
} OperatorRole;
typedef enum {
  BRACE_UNKNOWN, BRACE_BLOCK, BRACE_RECORD, BRACE_ENUM, BRACE_INIT
} BraceKind;
typedef struct {
  Tok tok;
  size_t begin, end, match, wrap_end;
  unsigned wrap_closes, pp_gap;
  bool directive, keep_before, potential_macro, force_line, force_join,
      label_end, case_start, case_end, label_start, do_tail, blank_before,
      pp_hash, asm_section;
  int body_delta;
  OperatorRole role;
  BraceKind brace_kind;
} Raw;
typedef struct {
  const char *path, *src;
  size_t len, nlines, n;
  Line *lines;
  Raw *raw;
} Source;
typedef struct {
  char *s;
  size_t len, cap, line_start;
} Buffer;
typedef struct {
  FeParseRegionKind kind;
  size_t begin, end;
  const Stmt *stmt;
} Region;
typedef struct {
  Region *data;
  size_t len, cap;
} Regions;

static void reserve(Buffer *b, size_t n) {
  if (n > SIZE_MAX - b->len - 1)
    fe_error((SrcLoc){0}, "formatted source too large");
  size_t need = b->len + n + 1;
  if (need > b->cap) {
    size_t cap = b->cap ? b->cap : 256;
    while (cap < need) {
      if (cap > SIZE_MAX / 2)
        cap = need;
      else
        cap *= 2;
    }
    char *p = realloc(b->s, cap);
    if (!p)
      fe_error((SrcLoc){0}, "out of memory");
    b->s = p;
    b->cap = cap;
  }
}

static void put(Buffer *b, const char *s, size_t n) {
  reserve(b, n);
  for (size_t i = 0; i < n; i++) {
    if (s[i] == '\n' || s[i] == '\r')
      b->line_start = b->len + i + 1;
  }
  memcpy(b->s + b->len, s, n);
  b->len += n;
  b->s[b->len] = 0;
}

static void str(Buffer *b, const char *s) {
  put(b, s, strlen(s));
}

static bool is(const Raw *r, const char *s) {
  return r && fe_eq(r->tok,s);
}

static bool comment(const Raw *r) {
  return r && r->tok.kind == T_COMMENT;
}

static bool word(const Raw *r) {
  return r && (r->tok.kind == T_IDENT || r->tok.kind == T_NUMBER
               || r->tok.kind == T_STRING || r->tok.kind == T_CHARACTER);
}

static bool is_one(const Raw *r, const char *const *items, size_t n) {
  for (size_t i = 0; i < n; ++i) {
    if (is(r, items[i]))
      return true;
  }
  return false;
}
#define ONE(r,...) is_one(r,(const char*const[]){__VA_ARGS__},sizeof((const char*const[]){__VA_ARGS__})/sizeof(char*))
static bool control(const Raw *r) {
  return ONE(r,"if","for","while","switch","sizeof","_Alignof","alignof","typeof","__typeof__","typeof_unqual","_Generic","static_assert","_Static_assert");
}

static bool binary(const Raw *r) {
  return ONE(r,"=","==","!=","<",">","<=",">=","||","&&","|","^","/","%","<<",">>","+=","-=","*=","/=","%=","&=","|=","^=","<<=",">>=","?",":");
}

static bool ambiguous(const Raw *r) {
  return ONE(r,"*","&","+","-","!","~","++","--");
}

static size_t line_at(const Source *s, size_t off) {
  size_t a = 0, b = s->nlines;
  while (a + 1 < b) {
    size_t m = a + (b - a) / 2;
    if (s->lines[m].start <= off)
      a = m;
    else
      b = m;
  }
  return a;
}

static size_t start_of(const Source *s, SrcLoc loc) {
  if (!loc.line || loc.line > s->nlines || !loc.column)
    return SIZE_MAX;
  size_t p = s->lines[loc.line - 1].start;
  if (loc.line == 1 && s->len >= 3 && !memcmp(s->src, "\xef\xbb\xbf", 3))
    p += 3;
  if ((size_t)loc.column - 1 > s->len - p)
    return SIZE_MAX;
  return p + loc.column - 1;
}

/* Reverse the frontend's physical newline normalization and line splicing.
 * If a spelling can't be mapped exactly we refuse to edit those bytes. */
static size_t physical_end(const Source *s, size_t pos, const char *spelling) {
  for (size_t i = 0; spelling[i];
  ) {
    if (pos >= s->len)
      return SIZE_MAX;
    if (s->src[pos] == '\\' && pos + 1 < s->len && (s->src[pos + 1] == '\r'
        || s->src[pos + 1] == '\n')) {
      pos += 2;
      if (s->src[pos - 1] == '\r' && pos < s->len && s->src[pos] == '\n')
        ++pos;
      continue;
    }
    char c = s->src[pos++];
    if (c == '\r') {
      if (pos < s->len && s->src[pos] == '\n')
        ++pos;
      c = '\n';
    }
    if (c != spelling[i++])
      return SIZE_MAX;
  }
  return pos;
}

static Source source(const char *path, const char *src) {
  Source s = {.src = src, .path = path, .len = strlen(src)};
  s.nlines = 1;
  for (size_t i = 0; i < s.len; i++) {
    if (src[i] == '\n' || (src[i] == '\r' && (i + 1 == s.len
        || src[i + 1] != '\n')))
      ++s.nlines;
  }
  s.lines = fe_alloc(s.nlines * sizeof *s.lines);
  size_t l = 0;
  for (size_t i = 0; i < s.len; i++) {
    if (src[i] == '\n' || src[i] == '\r') {
      size_t before = i;
      if (src[i] == '\r' && i + 1 < s.len && src[i + 1] == '\n')
        ++i;
      s.lines[l].end = i + 1;
      if (before && src[before - 1] == '\\') {
        s.lines[l].protect = true;
        s.lines[l + 1].protect = true;
        s.lines[l].spliced = true;
        s.lines[l + 1].spliced = true;
        s.lines[l + 1].continuation = true;
      }
      s.lines[++l].start = i + 1;
    }
  }
  s.lines[l].end = s.len;
  Tokens t = fe_lex_source(path, src, false, true);
  s.raw = fe_alloc(t.len * sizeof *s.raw);
  size_t last = 0;

  for (size_t i = 0; i < t.len; i++) {
    Tok k = t.data[i];
    if (k.kind == T_NL || k.kind == T_EOF)
      continue;
    size_t begin = start_of(&s, k.loc),
        end = begin == SIZE_MAX ? SIZE_MAX : physical_end(&s, begin,
        fe_spelling(k));
    if (begin == SIZE_MAX || end == SIZE_MAX || begin < last)
      fe_error(k.loc, "cannot map token to its physical source spelling");
    Raw *r = &s.raw[s.n++];
    *r = (Raw){
      .tok = k, .begin = begin, .end = end, .match = SIZE_MAX,
      .wrap_end = SIZE_MAX
    };
    last = end;
    size_t line = line_at(&s, begin);
    if (is(r, "#"))
      s.lines[line].protect = true;
  }
  /* A leading line splice in a directive also protects all continuation
     lines. Do not format directives even when their body resembles C. */
  for (l = 0; l < s.nlines; l++) {
    size_t p = s.lines[l].start;
    if (l == 0 && s.len >= 3 && !memcmp(src, "\xef\xbb\xbf", 3))
      p += 3;
    while (p < s.lines[l].end && (src[p] == ' ' || src[p] == '\t'))
      ++p;
    if (p < s.lines[l].end && (src[p] == '#'
        || (src[p] == '%' && p + 1 < s.len && src[p + 1] == ':')))
      s.lines[l].protect = true;
  }
  for (size_t i = 0; i < s.n; i++) {
    Raw *r = &s.raw[i];
    size_t a = line_at(&s, r->begin), b = line_at(&s,
        r->end ? r->end - 1 : r->end);
    for (size_t j = a; j <= b; j++) {
      if (s.lines[j].protect) {
        r->directive = true;
        break;
      }
    }
  }
  free(t.data);
  return s;
}

static bool protected_gap(const Source *s, size_t a, size_t b) {
  if (a > b)
    return true;
  size_t x = line_at(s, a), y = line_at(s, b);
  for (size_t j = x; j <= y; j++) {
    if (s->lines[j].protect)
      return true;
  }
  return false;
}

/* Historical house style: # remains in column zero and conditional
   nesting is shown after it. Only alter directive-leading trivia and the
   delimiter between a proven simple macro header and its replacement list.
   Never move directives, reflow replacements, or change NAME( adjacency. */
typedef struct {
  size_t replacement, prefix;
  unsigned depth;
} MacroRow;

static void directive_style(Source *s) {
  MacroRow *rows = fe_alloc(s->nlines * sizeof *rows);
  unsigned depth = 0;
  for (size_t i = 0; i < s->n;
  ) {
    size_t line = line_at(s, s->raw[i].begin), end = i + 1;
    while (end < s->n && line_at(s, s->raw[end].begin) == line)
      end++;
    Raw *hash = &s->raw[i];
    if (s->lines[line].continuation || !is(hash,
        "#") || i + 1 >= end || s->raw[i + 1].tok.kind != T_IDENT) {
      i = end;
      continue;
    }
    Raw *keyword = &s->raw[i + 1];
    bool branch = ONE(keyword,"else","elif","elifdef","elifndef","endif");
    unsigned level = depth - (branch && depth ? 1u : 0u);
    bool open = ONE(keyword,"if","ifdef","ifndef");
    size_t start = s->lines[line].start;
    if (!start && s->len >= 3 && !memcmp(s->src, "\xef\xbb\xbf", 3))
      start = 3;
    bool plain = true;
    for (size_t k = start; k < hash->begin; k++) {
      if (s->src[k] != ' ' && s->src[k] != '\t') {
        plain = false;
        break;
      }
    }
    if (plain && !s->lines[line].spliced) {
      hash->pp_hash = true;
      keyword->pp_gap = level * 2 + 1;
      if (is(keyword,
             "define") && i + 3 < end && s->raw[i + 2].tok.kind == T_IDENT) {
        size_t name = i + 2, header = name, rep = name + 1;
        bool simple = true;
        for (size_t j = name; j < end; j++) {
          if (comment(&s->raw[j]) || line_at(s,
              s->raw[j].end - 1) != line || ONE(&s->raw[j],"#","##")) {
            simple = false;
            break;
          }
        }
        if (simple && is(&s->raw[rep],
                         "(") && s->raw[name].end == s->raw[rep].begin) {
          size_t p = rep + 1;
          while (p < end && !is(&s->raw[p], ")")) {
            if (s->raw[p].tok.kind != T_IDENT && !ONE(&s->raw[p],",","...")) {
              simple = false;
              break;
            }
            p++;
          }
          if (p >= end || !is(&s->raw[p], ")"))
            simple = false;
          else {
            header = p;
            rep = p + 1;
          }
        }
        if (simple && rep < end) {
          size_t prefix = hash->end - hash->begin + level * 2 +
          s->raw[header].end - keyword->begin;
          if (prefix < 60 && !memchr(s->src + keyword->begin, '\t',
              s->raw[header].end - keyword->begin))
            rows[line] = (MacroRow){rep + 1, prefix, level};
        }
      }
    }
    if (open && depth < 1000)
      depth++;
    else if (is(keyword, "endif") && depth)
      depth--;
    i = end;
  }
  for (size_t i = 0; i < s->nlines;
  ) {
    if (!rows[i].replacement) {
      i++;
      continue;
    }
    size_t end = i + 1, max = rows[i].prefix;
    while (end < s->nlines && rows[end].replacement
           && rows[end].depth == rows[i].depth) {
      if (rows[end].prefix > max)
        max = rows[end].prefix;
      end++;
    }
    /* Preserve internal replacement whitespace; leading replacement trivia
       is not part of a macro's token sequence. A single row needs one space. */
    for (size_t k = i; k < end; k++)
      s->raw[rows[k].replacement - 1].pp_gap = (unsigned)(max - rows[k].prefix
          + 2);
    i = end;
  }
  free(rows);
}

/* Delimiter pairing is a lossless concrete view, not a replacement C
 * parser. Preserve potential function-like macro invocations byte-for-byte;
 * stringification observes their whitespace even if the raw token list
 * would be the same after reformatting. */
static bool pair(Source *s) {
  size_t *stack = fe_alloc((s->n ? s->n : 1) * sizeof *stack), depth = 0,
      prev = SIZE_MAX;
  for (size_t i = 0; i < s->n; i++) {
    Raw *r = &s->raw[i];
    if (r->directive || comment(r))
      continue;
    if (ONE(r,"(","[","{"))
      stack[depth++] = i;
    else if (ONE(r,")","]","}")) {
      if (!depth) {
        free(stack);
        return false;
      }
      size_t j = stack[--depth];
      Raw *o = &s->raw[j];
      if (!(is(o, "(") && is(r, ")")) && !(is(o, "[") && is(r, "]")) && !(is(o,
          "{") && is(r, "}"))) {
        free(stack);
        return false;
      }
      o->match = i;
      r->match = j;
    }
    prev = i;
  }
  (void)prev;
  if (depth) {
    free(stack);
    return false;
  }
  free(stack);
  for (size_t i = 0; i < s->n; i++) {
    Raw *r = &s->raw[i];
    if (r->directive || !is(r, "(") || r->match == SIZE_MAX || !i)
      continue;
    size_t j = i;
    while (j && comment(&s->raw[j - 1]))
      --j;
    if (!j)
      continue;
    Raw *p = &s->raw[j - 1];
    if (p->tok.kind == T_IDENT)
      r->potential_macro = true;
  }
  for (size_t i = 0; i < s->n; i++) {
    if (s->raw[i].potential_macro) {
      size_t end = s->raw[i].match;
      for (size_t k = i + 1; k <= end; k++)
        s->raw[k].keep_before = true;
      i = end;
    }
  }
  return true;
}

static size_t preceding(const Source *s, size_t i) {
  while (i) {
    --i;
    if (!comment(&s->raw[i]) && !s->raw[i].directive)
      return i;
  }
  return SIZE_MAX;
}

/* Source-only fallback classifies only obvious braces. Typed parser regions
   override it for complete translation units; it is not a second C grammar. */
static void classify_braces(Source *s) {
  size_t depth = 0, *stack = fe_alloc((s->n ? s->n : 1) * sizeof *stack);
  for (size_t i = 0; i < s->n; i++) {
    Raw *r = &s->raw[i];
    if (r->directive || comment(r))
      continue;
    if (is(r, "}") && depth) {
      --depth;
      continue;
    }
    if (!is(r, "{") || r->match == SIZE_MAX)
      continue;
    size_t j = preceding(s, i), k = j == SIZE_MAX ? SIZE_MAX : preceding(s, j);
    Raw *a = j == SIZE_MAX ? NULL : &s->raw[j],
        *b = k == SIZE_MAX ? NULL : &s->raw[k];
    BraceKind kind = BRACE_BLOCK;
    if (ONE(a,"struct","union") || (word(a) && ONE(b,"struct","union")))
      kind = BRACE_RECORD;
    else if (is(a, "enum") || (word(a) && is(b, "enum")))
      kind = BRACE_ENUM;
    else if (is(a, "=")
             || (depth && s->raw[stack[depth - 1]].brace_kind == BRACE_INIT
                 && ONE(a,"{",",")))
      kind = BRACE_INIT;
    else if (is(a, ")") && a->match != SIZE_MAX) {
      size_t lead = preceding(s, a->match);
      if (lead != SIZE_MAX && ONE(&s->raw[lead],"=",",","return","(","?",":"))
        kind = BRACE_INIT;
    }
    r->brace_kind = kind;
    s->raw[r->match].brace_kind = kind;
    stack[depth++] = i;
    if (is(a, "do") && r->match + 1 < s->n && is(&s->raw[r->match + 1],
        "while"))
      s->raw[r->match + 1].do_tail = true;
  }
  free(stack);
}

static size_t raw_id(const Source *s, Tok t) {
  if (!t.loc.path || strcmp(s->path, t.loc.path))
    return SIZE_MAX;
  size_t off = start_of(s, t.loc), a = 0, b = s->n;
  while (a < b) {
    size_t m = a + (b - a) / 2;
    if (s->raw[m].begin < off)
      a = m + 1;
    else
      b = m;
  }
  if (a < s->n && s->raw[a].begin == off && s->raw[a].tok.kind == t.kind
      && !strcmp(fe_spelling(s->raw[a].tok), fe_spelling(t)))
    return a;
  return SIZE_MAX;
}

static void observe(void *ctx, FeParseRegionKind kind, size_t first, size_t end,
                    const Stmt *stmt) {
  Regions *v = ctx;
  if (v->len == v->cap) {
    size_t cap = v->cap ? v->cap * 2 : 128;
    Region *p = realloc(v->data, cap * sizeof *p);
    if (!p)
      fe_error((SrcLoc){0}, "out of memory");
    v->data = p;
    v->cap = cap;
  }
  v->data[v->len++] = (Region){kind, first, end, stmt};
}

static void json_string(FILE *out, const char *text) {
  if (!text) {
    fputs("null", out);
    return;
  }
  fputc('"', out);
  for (const unsigned char *p = (const unsigned char *)text; *p; p++) {
    if (*p == '"' || *p == '\\')
      fprintf(out, "\\%c", *p);
    else if (*p < 32)
      fprintf(out, "\\u%04x", *p);
    else
      fputc(*p, out);
  }
  fputc('"', out);
}

static void location(FILE *out, SrcLoc loc) {
  fputs(",\"path\":", out);
  json_string(out, loc.path);
  fprintf(out, ",\"line\":%u,\"column\":%u", loc.line, loc.column);
}

static void dump_raw(const Source *s) {
  for (size_t i = 0; i < s->n; i++) {
    const Raw *r = &s->raw[i];
    fprintf(stdout,
            "{\"view\":\"lex\",\"id\":%zu,\"kind\":%u,\"begin\":%zu,\"end\":%zu,\"trivia_begin\":%zu,\"spelling\":",
            i, r->tok.kind, r->begin, r->end, i ? s->raw[i - 1].end : 0);
    json_string(stdout, fe_spelling(r->tok));
    location(stdout, r->tok.loc);
    if (r->match != SIZE_MAX)
      fprintf(stdout, ",\"matching\":%zu", r->match);
    puts("}");
  }
}

typedef struct {
  const Expr **slots;
  size_t len, cap;
} SeenExpr;

static size_t hash_ptr(const Expr *e) {
  uintptr_t p = (uintptr_t)e;
  return (size_t)((p >> 4) * UINT64_C(11400714819323198485));
}

static bool expr_first(SeenExpr *s, const Expr *e) {
  if (!s->cap || s->len * 2 >= s->cap) {
    size_t cap = s->cap ? s->cap * 2 : 1024;
    const Expr **a = fe_alloc(cap * sizeof *a);
    for (size_t i = 0; i < s->cap; i++) {
      if (s->slots[i]) {
        size_t j = hash_ptr(s->slots[i]) & (cap - 1);
        while (a[j])
          j = (j + 1) & (cap - 1);
        a[j] = s->slots[i];
      }
    }
    free(s->slots);
    s->slots = a;
    s->cap = cap;
  }
  size_t i = hash_ptr(e) & (s->cap - 1);
  while (s->slots[i] && s->slots[i] != e)
    i = (i + 1) & (s->cap - 1);
  if (s->slots[i])
    return false;
  s->slots[i] = e;
  s->len++;
  return true;
}

static Raw *raw_at(Source *s, SrcLoc loc) {
  if (!loc.path || strcmp(loc.path, s->path))
    return NULL;
  size_t off = start_of(s, loc), a = 0, b = s->n;
  while (a < b) {
    size_t m = a + (b - a) / 2;
    if (s->raw[m].begin < off)
      a = m + 1;
    else
      b = m;
  }
  return a < s->n && s->raw[a].begin == off ? &s->raw[a] : NULL;
}

static void role_from_expr(Raw *r, const Expr *e) {
  if (!r || r->role == OP_DECL_STAR)
    return;
  OperatorRole role = OP_UNKNOWN;
  switch (e->kind) {
  case X_ADD:
    if (is(r, "+"))
      role = OP_BINARY;
    break;
  case X_SUB:
    if (is(r, "-"))
      role = OP_BINARY;
    break;
  case X_MUL:
    if (is(r, "*"))
      role = OP_BINARY;
    break;
  case X_AND:
    if (is(r, "&"))
      role = OP_BINARY;
    break;
  case X_NEG:
  case X_DEREF:
  case X_ADDR:
  case X_BNOT:
  case X_NOT:
  case X_PREINC:
  case X_PREDEC:
    if (ONE(r,"-","+","*","&","~","!","++","--"))
      role = OP_PREFIX;
    break;
  case X_POSTINC:
  case X_POSTDEC:
    if (ONE(r,"++","--"))
      role = OP_POSTFIX;
    break;
  default:
    break;
  }
  /* Folded/synthesized nodes can share a source location: conflicting roles
     are deliberately left in the original spelling, not inferred. */
  if (role != OP_UNKNOWN) {
    if (r->role == OP_UNKNOWN)
      r->role = role;
    else if (r->role != role)
      r->role = OP_CONFLICT;
  }
}

static void typed_expr(Source *s, SeenExpr *seen, const Expr *root, bool dump) {
  if (!root)
    return;
  size_t len = 0, cap = 64;
  const Expr **todo = fe_alloc(cap * sizeof *todo);
  todo[len++] = root;
  while (len) {
    const Expr *e = todo[--len];
    if (!e || !expr_first(seen, e))
      continue;
    Raw *r = raw_at(s, e->loc);
    role_from_expr(r, e);
    if (dump) {
      fprintf(stdout,
              "{\"view\":\"semantic_expr\",\"expr_kind\":%u,\"raw_location_id\":",
              e->kind);
      if (r)
        fprintf(stdout, "%zu", (size_t)(r - s->raw));
      else
        fputs("null", stdout);
      if (e->type)
        fprintf(stdout, ",\"type_kind\":%u,\"type_bits\":%u,\"unsigned\":%s",
                e->type->kind, e->type->bits, e->type->uns ? "true" : "false");
      location(stdout, e->loc);
      puts("}");
    }
    const Expr *next[] = {
      e->a, e->b, e->next, fe_expr_c(e), fe_expr_range_init(e)
    };
    for (size_t k = 0; k < sizeof next / sizeof *next; k++) {
      if (next[k]) {
        if (len == cap) {
          cap *= 2;
          const Expr **p = realloc(todo, cap * sizeof *p);
          if (!p)
            fe_error((SrcLoc){0}, "out of memory");
          todo = p;
        }
        todo[len++] = next[k];
      }
    }
  }
  free(todo);
}

static void dump_decl(Source *s, const Var *v, const char *scope,
                      const char *owner, size_t id) {
  if (!v->name || !v->type)
    return;
  fprintf(stdout,
          "{\"view\":\"semantic\",\"id\":%zu,\"decl_kind\":%u,\"name\":", id,
          v->kind);
  json_string(stdout, v->name);
  fputs(",\"scope\":", stdout);
  json_string(stdout, scope);
  fputs(",\"owner\":", stdout);
  json_string(stdout, owner);
  fprintf(stdout,
          ",\"type_kind\":%u,\"type_bits\":%u,\"unsigned\":%s,\"raw_location_id\":",
          v->type->kind, v->type->bits, v->type->uns ? "true" : "false");
  Raw *r = raw_at(s, v->loc);
  if (r)
    fprintf(stdout, "%zu", (size_t)(r - s->raw));
  else
    fputs("null", stdout);
  location(stdout, v->loc);
  puts("}");
}

/* A label at the body's current brace depth is particularly sensitive to
   layout and may be the target of an enclosing switch or a named jump.
   Leave such unusual source untouched rather than claim a scope change. */
static bool wrap_labels_safe(const Source *s, size_t first, size_t last) {
  for (size_t i = first; i <= last; i++) {
    const Raw *r = &s->raw[i];
    if (is(r, "{") && r->match != SIZE_MAX && r->match <= last) {
      i = r->match;
      continue;
    }
    if (r->case_start || r->label_start)
      return false;
  }
  return true;
}

static void semantics(Source *s, FeOptions *options, bool dump, bool allow_wrap,
                      bool check) {
  Regions trace = {0};
  options->parse_observe = observe;
  options->parse_observe_ctx = &trace;
  Tokens pp = fe_pp(s->path, s->src, options);
  Var *program = fe_parse(&pp, options);
  if (fe_semantic_failed())
    fe_error((SrcLoc){0}, "semantic token view could not be completed");
  /* A call with a proven unexpanded name and delimiters is not a macro call
     in this configuration. Its arguments can still contain nested macros:
     examine those separately instead of freezing an entire if/for/call when
     just one argument expands. Unknown/inactive invocations stay opaque. */
  size_t *direct = fe_alloc((s->n ? s->n : 1) * sizeof *direct);
  for (size_t i = 0; i < s->n; i++)
    direct[i] = SIZE_MAX;
  for (size_t i = 0; i < pp.len; i++) {
    if (!fe_token_expansion_line(&pp.data[i])) {
      size_t j = raw_id(s, pp.data[i]);
      if (j != SIZE_MAX)
        direct[j] = i;
    }
  }
  for (size_t i = 0; i < s->n; i++)
    s->raw[i].keep_before = false;
  for (size_t i = 0; i < s->n; i++) {
    Raw *r = &s->raw[i];
    if (!r->potential_macro)
      continue;
    size_t name = preceding(s, i), end = r->match;
    if (name != SIZE_MAX && direct[name] != SIZE_MAX && direct[i] != SIZE_MAX
        && direct[end] != SIZE_MAX &&
        direct[name] + 1 == direct[i] && direct[end] > direct[i])
      continue;
    for (size_t j = i + 1; j <= end; j++)
      s->raw[j].keep_before = true;
    i = end;
  }
  size_t prev_file_end = SIZE_MAX;
  bool prev_function = false;
  for (size_t i = 0; i < trace.len; i++) {
    Region *r = &trace.data[i];
    if (r->begin >= r->end || r->end > pp.len)
      continue;
    size_t first = raw_id(s, pp.data[r->begin]);
    if (first == SIZE_MAX || fe_token_expansion_line(&pp.data[r->begin]))
      continue;
    Raw *a = &s->raw[first];
    if (r->kind == FE_PARSE_DECL_POINTER && is(a, "*"))
      a->role = OP_DECL_STAR;
    if (is(a, "{")) {
      if (r->kind == FE_PARSE_BLOCK)
        a->brace_kind = BRACE_BLOCK;
      else if (r->kind == FE_PARSE_RECORD)
        a->brace_kind = BRACE_RECORD;
      else if (r->kind == FE_PARSE_ENUM)
        a->brace_kind = BRACE_ENUM;
      else if (r->kind == FE_PARSE_INITIALIZER)
        a->brace_kind = BRACE_INIT;
      if (a->match != SIZE_MAX)
        s->raw[a->match].brace_kind = a->brace_kind;
    }
    size_t last = raw_id(s, pp.data[r->end - 1]);
    if (last == SIZE_MAX || last < first || fe_token_expansion_line(&pp.data[r->end - 1]))
      continue;
    if (r->kind == FE_PARSE_FILE_DECL) {
      bool function = is(&s->raw[last],
                         "}") && s->raw[last].brace_kind == BRACE_BLOCK;
      if (prev_file_end != SIZE_MAX && first > prev_file_end && (function
          || prev_function)) {
        size_t at = first;
        for (size_t k = prev_file_end + 1; k < first; k++) {
          if (s->raw[k].directive) {
            at = SIZE_MAX;
            break;
          }
          if (comment(&s->raw[k])
              && s->raw[k].tok.loc.line > s->raw[prev_file_end].tok.loc.line
              && at == first)
            at = k;
        }
        if (at != SIZE_MAX)
          s->raw[at].blank_before = true;
      }
      prev_file_end = last;
      prev_function = function;
    }
    if (r->kind == FE_PARSE_STMT && r->stmt && r->stmt->kind == S_ASM) {
      for (size_t k = first; k <= last; k++) {
        if (is(&s->raw[k],
               "(") && s->raw[k].match != SIZE_MAX && s->raw[k].match <= last
            && !s->raw[k].keep_before) {
          size_t end = s->raw[k].match;
          for (size_t j = k + 1; j < end; j++) {
            Raw *x = &s->raw[j];
            if (ONE(x,"(","[","{") && x->match != SIZE_MAX && x->match < end) {
              j = x->match;
              continue;
            }
            if (is(x, ":") && !x->keep_before && !x->directive) {
              x->asm_section = true;
              x->force_line = true;
            }
          }
          break;
        }
      }
    }
    if (check && r->kind == FE_PARSE_STMT && ONE(a,"if","while")) {
      size_t k = first + 1;
      if (k <= last && is(&s->raw[k], "(") && s->raw[k].match != SIZE_MAX) {
        size_t end = s->raw[k].match;
        for (size_t j = k + 1; j < end; j++) {
          Raw *x = &s->raw[j];
          if (ONE(x,"(","[","{") && x->match != SIZE_MAX && x->match < end) {
            j = x->match;
            continue;
          }
          if (is(x, "=") && !x->keep_before && !x->directive) {
            fprintf(stderr,
                    "%s:%u:%u: airfmt: assignment in condition; consider explicit parentheses\n",
                    s->path, x->tok.loc.line, x->tok.loc.column);
            break;
          }
        }
      }
    }
    if (r->kind == FE_PARSE_CONTROL_BODY && !is(a, "{") && !a->keep_before) {
      size_t prev = preceding(s, first);
      if (check && prev != SIZE_MAX && last + 1 < s->n && !ONE(&s->raw[last+1],"else","while","}","case","default")
          && !s->raw[last + 1].directive && !comment(&s->raw[last + 1])) {
        size_t head = prev;
        if (is(&s->raw[prev], ")") && s->raw[prev].match != SIZE_MAX)
          head = preceding(s, s->raw[prev].match);
        if (head != SIZE_MAX && a->tok.loc.line > s->raw[head].tok.loc.line
            && s->raw[last + 1].tok.loc.line > s->raw[last].tok.loc.line
            && a->tok.loc.column > s->raw[head].tok.loc.column
            && s->raw[last + 1].tok.loc.column >= a->tok.loc.column)
          fprintf(stderr,
                  "%s:%u:%u: airfmt: following statement is indented like the unbraced body\n",
                  s->path, s->raw[last + 1].tok.loc.line,
                  s->raw[last + 1].tok.loc.column);
      }
      if (is(a, "if") && prev != SIZE_MAX && is(&s->raw[prev], "else"))
        a->force_join = true;
      else if (!is(a, ";")) {
        a->force_line = true;
        ++a->body_delta;
        if (last + 1 < s->n)
          --s->raw[last + 1].body_delta;
        /* A control statement as the sole body of another control statement
           is hard to read, even when each individual body is legal C.
           C99+ control bodies already have their own scope; replacing the
           implicit scope with a compound statement preserves dangling-else
           binding and loop control. Never infer a body from token patterns:
           the parser supplied its exact range. Only insert at direct original
           source boundaries, outside opaque macros/conditional/spliced lines.
           Keep conventional else-if chains and existing braces intact. */
        if (allow_wrap && ONE(a,"if","for","while","do","switch") &&
            prev != SIZE_MAX && prev + 1 == first && direct[prev] != SIZE_MAX &&
            direct[prev] + 1 == r->begin && a->wrap_end == SIZE_MAX &&
            !s->raw[prev].directive && !s->raw[last].keep_before &&
            !protected_gap(s, s->raw[prev].end,
                           s->raw[last].end) && wrap_labels_safe(s, first,
            last)) {
          a->wrap_end = last;
          ++s->raw[last].wrap_closes;
        }
      }
    }
    if (r->kind == FE_PARSE_DO_TAIL && is(a, "while"))
      a->do_tail = true;
    if ((r->kind == FE_PARSE_LABEL
         || r->kind == FE_PARSE_CASE) && is(&s->raw[last], ":")) {
      a->force_line = true;
      if (r->kind == FE_PARSE_CASE) {
        a->case_start = true;
        s->raw[last].case_end = true;
      }
      else
        a->label_start = true;
      s->raw[last].label_end = true;
    }
  }
  free(direct);
  if (dump) {
    dump_raw(s);
    for (size_t i = 0; i < pp.len; i++) {
      Tok t = pp.data[i];
      size_t id = raw_id(s, t);
      fprintf(stdout, "{\"view\":\"pp\",\"id\":%zu,\"kind\":%u,\"raw_id\":", i,
              t.kind);
      if (id == SIZE_MAX)
        fputs("null", stdout);
      else
        fprintf(stdout, "%zu", id);
      fputs(",\"spelling\":", stdout);
      json_string(stdout, fe_spelling(t));
      location(stdout, t.loc);
      fprintf(stdout, ",\"expansion_line\":%u,\"expansion_column\":%u}\n",
              fe_token_expansion_line(&t), fe_token_expansion_column(&t));
    }
    for (size_t i = 0; i < trace.len; i++) {
      Region *r = &trace.data[i];
      fprintf(stdout,
              "{\"view\":\"parse\",\"kind\":%u,\"first_pp\":%zu,\"end_pp\":%zu",
              r->kind, r->begin, r->end);
      if (r->stmt) {
        fprintf(stdout, ",\"stmt_kind\":%u", r->stmt->kind);
        if (r->stmt->expr && r->stmt->expr->type)
          fprintf(stdout, ",\"expr_type\":%u,\"expr_bits\":%u",
                  r->stmt->expr->type->kind, r->stmt->expr->type->bits);
      }
      puts("}");
    }
    size_t decl_id = 0;
    for (Var *v = program; v; v = v->next) {
      dump_decl(s, v, "file", NULL, decl_id++);
      if (v->kind == V_FUNCTION) {
        const Type *ft = fe_var_definition_type(v);
        if (ft && ft->kind == TY_FN) {
          for (Var *p = ft->params; p; p = p->next)
            dump_decl(s, p, "parameter", v->name, decl_id++);
        }
        for (Var *l = v->locals; l; l = l->next)
          dump_decl(s, l, "local", v->name, decl_id++);
      }
    }
  }
  SeenExpr seen = {0};
  for (size_t i = 0; i < trace.len; i++) {
    const Stmt *st = trace.data[i].stmt;
    if (st) {
      typed_expr(s, &seen, st->expr, dump);
      typed_expr(s, &seen, fe_stmt_step(st), dump);
      if (fe_stmt_var(st))
        typed_expr(s, &seen, fe_var_initializer(fe_stmt_var(st)), dump);
    }
  }
  for (Var *v = program; v; v = v->next) {
    typed_expr(s, &seen, fe_var_initializer(v), dump);
    for (Var *l = fe_var_locals(v); l; l = l->next)
      typed_expr(s, &seen, fe_var_initializer(l), dump);
  }
  free(seen.slots);
  options->parse_observe = NULL;
  options->parse_observe_ctx = NULL;
  free(trace.data);
  free(pp.data);
}


/* Clone detection uses real parser statement/compound ranges, not the
   renderer. Compare original-spelling token sequences and verify hash
   collisions; never claim equivalence across different macro expansions. */
typedef struct {
  Source source;
  Tokens pp;
  size_t *raw_ids;
  size_t *covered;
  const Type **binding_types;
  size_t *previous_binding;
} CloneUnit;
typedef struct {
  size_t unit, begin, end;
  uint64_t hash;
} Clone;
typedef struct {
  Clone *data;
  size_t len, cap;
  CloneUnit *units;
  size_t min_tokens;
  bool rename_locals;
} Clones;
typedef struct {
  const Stmt *stmt;
  size_t begin, end;
} CloneStmt;
typedef struct {
  size_t first, end, tokens;
} CloneGroup;

static void *clone_grow(void *p, size_t *cap, size_t size) {
  if (*cap > SIZE_MAX / 2 || (*cap ? *cap * 2 : 128) > SIZE_MAX / size)
    fe_error((SrcLoc){0}, "too many duplicate candidates");
  *cap = *cap ? *cap * 2 : 128;
  p = realloc(p, *cap * size);
  if (!p)
    fe_error((SrcLoc){0}, "out of memory");
  return p;
}

static uint64_t clone_token_hash(Tok t) {
  uint64_t h = UINT64_C(14695981039346656037) ^ t.kind;
  for (const unsigned char *p = (const unsigned char *)fe_spelling(t); *p; p++)
    h = (h ^ *p) * UINT64_C(1099511628211);
  return h;
}

typedef struct {
  const Var *var;
  bool conflicting;
} CloneMark;
typedef struct {
  const Var *var;
  size_t at;
} CloneUse;
typedef struct {
  CloneUnit *unit;
  size_t *raw_pp;
  CloneMark *marks;
  SeenExpr seen;
  const Expr **todo;
  size_t cap;
} CloneBindings;

static void clone_mark(CloneBindings *b, const Var *v, SrcLoc loc) {
  if (!v || v->kind != V_OBJECT || !v->local || !v->name || !v->type)
    return;
  Source *s = &b->unit->source;
  Raw *r = raw_at(s, loc);
  if (!r || r->tok.kind != T_IDENT || strcmp(r->tok.text, v->name))
    return;
  size_t id = b->raw_pp[r - s->raw];
  if (id == SIZE_MAX)
    return;
  CloneMark *m = &b->marks[id];
  if (m->var && m->var != v)
    m->conflicting = true;
  m->var = v;
}

static void clone_mark_expr(CloneBindings *b, const Expr *root) {
  if (!root)
    return;
  size_t len = 0;
  if (!b->cap)
    b->todo = clone_grow(b->todo, &b->cap, sizeof *b->todo);
  b->todo[len++] = root;
  while (len) {
    const Expr *e = b->todo[--len];
    if (!expr_first(&b->seen, e))
      continue;
    if (e->kind == X_VAR)
      clone_mark(b, e->var, e->loc);
    const Expr *next[] = {e->a, e->b, e->next, fe_expr_c(e), fe_expr_range_init(e)};
    for (size_t i = 0; i < sizeof next / sizeof *next; i++) {
      if (!next[i])
        continue;
      if (len == b->cap)
        b->todo = clone_grow(b->todo, &b->cap, sizeof *b->todo);
      b->todo[len++] = next[i];
    }
  }
}

static int clone_use_order(const void *a, const void *b) {
  const CloneUse *x = a, *y = b;
  uintptr_t vx = (uintptr_t)x->var, vy = (uintptr_t)y->var;
  if (vx != vy)
    return vx < vy ? -1 : 1;
  return (x->at > y->at) - (x->at < y->at);
}

/* Alpha-normalize only identifiers proven to bind to automatic locals or
   parameters. Preserve literals, globals, field names, keywords and unresolved
   source spellings. The preceding use's distance encodes binding equality
   within ANY candidate range without rebuilding per-fragment dictionaries. */
static void clone_bindings(CloneUnit *u, const Var *program, const Regions *trace) {
  size_t n = u->pp.len;
  CloneBindings b = {.unit = u,
                     .raw_pp = fe_alloc(u->source.n * sizeof *b.raw_pp),
                     .marks = fe_alloc(n * sizeof *b.marks)};
  for (size_t i = 0; i < u->source.n; i++)
    b.raw_pp[i] = SIZE_MAX;
  for (size_t i = 0; i < n; i++)
    if (u->raw_ids[i] != SIZE_MAX)
      b.raw_pp[u->raw_ids[i]] = i;
  for (const Var *v = program; v; v = v->next) {
    if (v->kind != V_FUNCTION)
      continue;
    const Type *ft = fe_var_definition_type(v);
    if (ft && ft->kind == TY_FN)
      for (const Var *p = ft->params; p; p = p->next)
        clone_mark(&b, p, p->loc);
    for (const Var *l = fe_var_locals(v); l; l = l->next) {
      clone_mark(&b, l, l->loc);
      clone_mark_expr(&b, fe_var_initializer(l));
    }
  }
  for (size_t i = 0; i < trace->len; i++) {
    const Stmt *st = trace->data[i].stmt;
    if (!st)
      continue;
    clone_mark_expr(&b, st->expr);
    clone_mark_expr(&b, fe_stmt_step(st));
    const Stmt *init = fe_stmt_initial(st);
    if (init)
      clone_mark_expr(&b, init->expr);
    const Var *v = fe_stmt_var(st);
    if (v) {
      clone_mark(&b, v, v->loc);
      clone_mark_expr(&b, fe_var_initializer(v));
    }
  }
  CloneUse *uses = fe_alloc(n * sizeof *uses);
  size_t count = 0;
  u->binding_types = fe_alloc(n * sizeof *u->binding_types);
  u->previous_binding = fe_alloc(n * sizeof *u->previous_binding);
  for (size_t i = 0; i < n; i++)
    if (b.marks[i].var && !b.marks[i].conflicting)
      uses[count++] = (CloneUse){b.marks[i].var, i};
  qsort(uses, count, sizeof *uses, clone_use_order);
  for (size_t i = 0; i < count; i++) {
    size_t at = uses[i].at;
    u->binding_types[at] = uses[i].var->type;
    if (i && uses[i - 1].var == uses[i].var)
      u->previous_binding[at] = uses[i - 1].at + 1;
  }
  free(uses);
  free(b.raw_pp);
  free(b.marks);
  free(b.seen.slots);
  free(b.todo);
}

static int clone_stmt_order(const void *a, const void *b) {
  uintptr_t x = (uintptr_t)((const CloneStmt *)a)->stmt;
  uintptr_t y = (uintptr_t)((const CloneStmt *)b)->stmt;
  return (x > y) - (x < y);
}

static const CloneStmt *clone_stmt_find(const CloneStmt *v, size_t n,
                                       const Stmt *stmt) {
  CloneStmt key = {.stmt = stmt};
  return stmt && n ? bsearch(&key, v, n, sizeof *v, clone_stmt_order) : NULL;
}

static void clone_add(Clones *c, size_t unit, size_t begin, size_t end,
                      const size_t *bad, const size_t *gap,
                      const uint64_t *hash, const uint64_t *power) {
  if (begin >= end || end - begin < c->min_tokens ||
      bad[begin] != bad[end] || gap[begin + 1] != gap[end])
    return;
  if (c->len == c->cap)
    c->data = clone_grow(c->data, &c->cap, sizeof *c->data);
  c->data[c->len++] = (Clone){
    unit, begin, end, hash[end] - hash[begin] * power[end - begin]
  };
}

static void clone_collect(Clones *c, size_t unit, const FeOptions *options) {
  CloneUnit *u = &c->units[unit];
  Source *s = &u->source;
  Regions trace = {0};
  FeOptions o = *options;
  o.parse_observe = observe;
  o.parse_observe_ctx = &trace;
  u->pp = fe_pp(s->path, s->src, &o);
  const Var *program = fe_parse(&u->pp, &o);
  if (fe_semantic_failed())
    fe_error((SrcLoc){0}, "duplicate analysis requires a valid translation unit");
  size_t n = u->pp.len;
  u->raw_ids = fe_alloc((n + 1) * sizeof *u->raw_ids);
  u->covered = fe_alloc((n + 1) * sizeof *u->covered);
  size_t *bad = fe_alloc((n + 1) * sizeof *bad);
  size_t *gap = fe_alloc((n + 1) * sizeof *gap);
  uint64_t *hash = fe_alloc((n + 1) * sizeof *hash);
  uint64_t *power = fe_alloc((n + 1) * sizeof *power);
  power[0] = 1;
  /* A gap may contain comments but not inactive source, directives or
     unmapped tokens. Prefix sums make even deeply nested regions O(1). */
  size_t *significant = fe_alloc((s->n + 1) * sizeof *significant);
  for (size_t i = 0; i < s->n; i++)
    significant[i + 1] = significant[i] +
                         (!comment(&s->raw[i]) || s->raw[i].directive);
  for (size_t i = 0; i < n; i++) {
    Tok t = u->pp.data[i];
    size_t id = fe_token_expansion_line(&t) ? SIZE_MAX : raw_id(s, t);
    if (id != SIZE_MAX && s->raw[id].directive)
      id = SIZE_MAX;
    u->raw_ids[i] = id;
    bad[i + 1] = bad[i] + (id == SIZE_MAX);
    size_t prev = i ? u->raw_ids[i - 1] : SIZE_MAX;
    bool contiguous = id != SIZE_MAX && prev != SIZE_MAX && id > prev &&
                      significant[id] == significant[prev + 1];
    gap[i + 1] = gap[i] + !contiguous;
  }
  free(significant);
  if (c->rename_locals)
    clone_bindings(u, program, &trace);
  for (size_t i = 0; i < n; i++) {
    uint64_t token_hash = u->binding_types && u->binding_types[i] ?
                          UINT64_C(0x2fee72f563ca87cb) :
                          u->raw_ids[i] == SIZE_MAX ? 0 :
                          clone_token_hash(u->pp.data[i]);
    hash[i + 1] = hash[i] * UINT64_C(0x9e3779b185ebca87) + token_hash;
    power[i + 1] = power[i] * UINT64_C(0x9e3779b185ebca87);
  }
  CloneStmt *stmts = fe_alloc(trace.len * sizeof *stmts);
  size_t count = 0;
  for (size_t i = 0; i < trace.len; i++) {
    const Region *r = &trace.data[i];
    if (!r->stmt || r->begin >= r->end || r->end > n)
      continue;
    if (r->kind == FE_PARSE_BLOCK || r->kind == FE_PARSE_STMT)
      clone_add(c, unit, r->begin, r->end, bad, gap, hash, power);
    if (r->kind == FE_PARSE_STMT)
      stmts[count++] = (CloneStmt){r->stmt, r->begin, r->end};
  }
  /* Repeated straight-line fragments need not have their own braces.
     Follow actual AST sibling links, not neighboring arbitrary tokens.
     Bound the windows to eight statements to keep candidate growth linear. */
  qsort(stmts, count, sizeof *stmts, clone_stmt_order);
  for (size_t i = 0; i < count; i++) {
    const CloneStmt *first = &stmts[i], *last = first;
    for (unsigned length = 2; length <= 8; length++) {
      const CloneStmt *next = clone_stmt_find(stmts, count, last->stmt->next);
      if (!next || next->begin != last->end)
        break;
      last = next;
      clone_add(c, unit, first->begin, last->end, bad, gap, hash, power);
    }
  }
  free(stmts);
  free(trace.data);
  free(bad);
  free(gap);
  free(hash);
  free(power);
}

/* qsort has no portable context parameter. airfmt is a single-threaded CLI;
   this pointer is only live for one sorting/reporting operation. */
static const CloneUnit *clone_units;
/* Compare the resolved broad type shape of renamed bindings. This is not
   the type compatibility relation (e.g. distinct anonymous records can have
   the same shape); clone reports are advisory even in exact spelling mode. */
static int clone_type_order(const Type *a, const Type *b) {
  for (;;) {
    const unsigned x[] = {a->kind, a->rank, a->size, a->bits, a->uns,
                          a->align, a->is_const, a->is_volatile, a->is_atomic,
                          a->is_restrict, a->address_space, a->is_plain_char};
    const unsigned y[] = {b->kind, b->rank, b->size, b->bits, b->uns,
                          b->align, b->is_const, b->is_volatile, b->is_atomic,
                          b->is_restrict, b->address_space, b->is_plain_char};
    for (size_t i = 0; i < sizeof x / sizeof *x; i++)
      if (x[i] != y[i])
        return x[i] < y[i] ? -1 : 1;
    if (a->kind == TY_FLOAT && a->float_family != b->float_family)
      return a->float_family < b->float_family ? -1 : 1;
    if (fe_type_is_tag(a)) {
      const char *an = fe_type_tag_name(a), *bn = fe_type_tag_name(b);
      return strcmp(an ? an : "", bn ? bn : "");
    }
    if (a->kind == TY_ARRAY || a->kind == TY_VECTOR) {
      if (a->count != b->count)
        return a->count < b->count ? -1 : 1;
    } else if (a->kind != TY_PTR && a->kind != TY_COMPLEX)
      return 0;
    a = a->base;
    b = b->base;
    if (!a || !b)
      return (a != NULL) - (b != NULL);
  }
}

static size_t clone_binding_distance(const CloneUnit *u, size_t at,
                                     size_t begin) {
  size_t prev = u->previous_binding[at];
  return prev > begin ? at + 1 - prev : 0;
}

static int clone_content_order(const Clone *a, const Clone *b) {
  if (a->hash != b->hash)
    return a->hash < b->hash ? -1 : 1;
  size_t na = a->end - a->begin, nb = b->end - b->begin;
  if (na != nb)
    return na < nb ? -1 : 1;
  const CloneUnit *ua = &clone_units[a->unit], *ub = &clone_units[b->unit];
  const Tok *x = ua->pp.data + a->begin, *y = ub->pp.data + b->begin;
  for (size_t i = 0; i < na; i++) {
    size_t ia = a->begin + i, ib = b->begin + i;
    const Type *ta = ua->binding_types ? ua->binding_types[ia] : NULL;
    const Type *tb = ub->binding_types ? ub->binding_types[ib] : NULL;
    if (ta || tb) {
      if (!ta || !tb)
        return (ta != NULL) - (tb != NULL);
      int diff = clone_type_order(ta, tb);
      if (diff)
        return diff;
      size_t da = clone_binding_distance(ua, ia, a->begin);
      size_t db = clone_binding_distance(ub, ib, b->begin);
      if (da != db)
        return da < db ? -1 : 1;
      continue;
    }
    if (x[i].kind != y[i].kind)
      return x[i].kind < y[i].kind ? -1 : 1;
    int diff = strcmp(fe_spelling(x[i]), fe_spelling(y[i]));
    if (diff)
      return diff;
  }
  return 0;
}

static int clone_order(const void *a, const void *b) {
  const Clone *x = a, *y = b;
  int diff = clone_content_order(x, y);
  if (diff)
    return diff;
  if (x->unit != y->unit)
    return x->unit < y->unit ? -1 : 1;
  return (x->begin > y->begin) - (x->begin < y->begin);
}

static int clone_group_order(const void *a, const void *b) {
  const CloneGroup *x = a, *y = b;
  if (x->tokens != y->tokens)
    return x->tokens > y->tokens ? -1 : 1;
  return (x->first > y->first) - (x->first < y->first);
}

/* Fenwick prefix maximum: a previously reported range covers this one iff
   some earlier/equal start has an end >= this end. */
static bool clone_covered(const CloneUnit *u, const Clone *c) {
  for (size_t i = c->begin + 1; i; i &= i - 1)
    if (u->covered[i] >= c->end)
      return true;
  return false;
}

static void clone_cover(CloneUnit *u, const Clone *c) {
  for (size_t i = c->begin + 1; i <= u->pp.len; i += i & (0 - i))
    if (u->covered[i] < c->end)
      u->covered[i] = c->end;
}

static void clone_location(const CloneUnit *u, const Clone *c) {
  const Source *s = &u->source;
  const Raw *first = &s->raw[u->raw_ids[c->begin]];
  const Raw *last = &s->raw[u->raw_ids[c->end - 1]];
  size_t end = last->end - 1, line = line_at(s, end);
  size_t column = end - s->lines[line].start + 1;
  if (line == 0 && s->len >= 3 && !memcmp(s->src, "\xef\xbb\xbf", 3))
    column -= 3;
  printf("  %s:%u:%u-%zu:%zu\n", s->path, first->tok.loc.line,
         first->tok.loc.column, line + 1, column);
}

static void clone_report(Clones *c) {
  if (!c->len)
    return;
  clone_units = c->units;
  qsort(c->data, c->len, sizeof *c->data, clone_order);
  CloneGroup *groups = fe_alloc(c->len * sizeof *groups);
  size_t ngroups = 0;
  for (size_t i = 0; i < c->len;) {
    size_t j = i + 1;
    while (j < c->len && !clone_content_order(&c->data[i], &c->data[j]))
      j++;
    /* Collapse identical observer ranges and overlapping occurrences. */
    size_t k = i + 1;
    for (size_t m = i + 1; m < j; m++) {
      Clone *prev = &c->data[k - 1], *cur = &c->data[m];
      if (prev->unit != cur->unit || prev->end <= cur->begin)
        c->data[k++] = *cur;
    }
    if (k - i > 1)
      groups[ngroups++] = (CloneGroup){i, k, c->data[i].end - c->data[i].begin};
    i = j;
  }
  qsort(groups, ngroups, sizeof *groups, clone_group_order);
  for (size_t i = 0; i < ngroups; i++) {
    CloneGroup g = groups[i];
    bool all_covered = true;
    for (size_t j = g.first; j < g.end; j++)
      if (!clone_covered(&c->units[c->data[j].unit], &c->data[j]))
        all_covered = false;
    if (all_covered)
      continue;
    printf("duplicate code (%zu tokens, %zu occurrences%s):\n", g.tokens,
           g.end - g.first, c->rename_locals ? "; local-renaming mode" : "");
    for (size_t j = g.first; j < g.end; j++) {
      Clone *x = &c->data[j];
      clone_location(&c->units[x->unit], x);
      clone_cover(&c->units[x->unit], x);
    }
  }
  free(groups);
  clone_units = NULL;
}

static void duplicates(const Strs *paths, const FeOptions *options,
                       size_t min_tokens, bool rename_locals) {
  Clones c = {.units = fe_alloc(paths->len * sizeof *c.units),
              .min_tokens = min_tokens, .rename_locals = rename_locals};
  struct stat *files = fe_alloc(paths->len * sizeof *files);
  size_t n = 0;
  for (size_t i = 0; i < paths->len; i++) {
    const char *path = paths->data[i];
    struct stat st = {0};
    bool regular = strcmp(path, "-") && !stat(path, &st) && S_ISREG(st.st_mode);
    bool repeated = false;
    for (size_t j = 0; j < n; j++) {
      if (!strcmp(path, c.units[j].source.path) ||
          (regular && S_ISREG(files[j].st_mode) &&
           st.st_dev == files[j].st_dev && st.st_ino == files[j].st_ino)) {
        repeated = true;
        break;
      }
    }
    if (repeated)
      continue;
    if (regular)
      files[n] = st;
    c.units[n].source = source(path, fe_read(path));
    clone_collect(&c, n++, options);
  }
  clone_report(&c);
  if (fflush(stdout) || ferror(stdout))
    fe_error((SrcLoc){0}, "unable to write duplicate report");
  for (size_t i = 0; i < n; i++) {
    CloneUnit *u = &c.units[i];
    free(u->pp.data);
    free(u->raw_ids);
    free(u->covered);
    free(u->binding_types);
    free(u->previous_binding);
    free(u->source.raw);
    free(u->source.lines);
    free((void *)u->source.src);
  }
  free(files);
  free(c.units);
  free(c.data);
}

static unsigned nl_count(const char *s, size_t n) {
  unsigned c = 0;
  for (size_t i = 0; i < n; i++) {
    if (s[i] == '\n' || (s[i] == '\r' && (i + 1 == n || s[i + 1] != '\n')))
      ++c;
  }
  return c;
}

static void newline_columns(Buffer *b, unsigned n, size_t columns) {
  for (unsigned i = 0; i < n; i++)
    str(b, "\n");
  for (size_t i = 0; i < columns; i++)
    str(b, " ");
}

static void newline(Buffer *b, unsigned n, size_t indent) {
  newline_columns(b, n, indent * 2);
}

static bool gap_space(const Raw *a, const Raw *b, size_t old) {
  if (!a)
    return false;
  if (comment(a) || comment(b))
    return old != 0;
  if (ONE(b,";",",",")","]","->") || ONE(a,"(","[",".","->") || b->label_end)
    return false;
  if (is(a, ",") || is(a, ";"))
    return !is(b, "}");
  if (is(b, "."))
    return false;
  if (is(b, "[") && !binary(a))
    return false;
  if (is(a, "{") || is(b, "}"))
    return !(is(a, "{") && is(b,
        "}")) && (a->brace_kind == BRACE_ENUM || b->brace_kind == BRACE_ENUM);
  if (is(b, "{") && b->brace_kind == BRACE_INIT && is(a, ")"))
    return false;
  if (is(b, "{"))
    return true;
  if (b->role == OP_DECL_STAR)
    return a->role != OP_DECL_STAR && !is(a, "(");
  if (a->role == OP_DECL_STAR)
    return false;
  if (a->role == OP_CONFLICT || b->role == OP_CONFLICT)
    return old != 0;
  if (a->role == OP_BINARY || b->role == OP_BINARY)
    return true;
  if (a->role == OP_PREFIX || b->role == OP_POSTFIX)
    return false;
  if (b->role == OP_PREFIX)
    return binary(a) || ONE(a,"return","case",",","=");
  if (a->role == OP_POSTFIX && binary(b))
    return true;
  /* '!' and '~' are always unary; token separation handles adjacent signs. */
  if (ONE(a,"!","~"))
    return false;
  if (ONE(b,"!","~"))
    return binary(a) || ONE(a,"return","case",",");
  if (binary(a) || binary(b))
    return true;
  if (is(b, "("))
    return control(a) || ONE(a,"return","case","goto");
  if (ambiguous(a) || ambiguous(b))
    return old != 0;
  if (ONE(a,";","}"))
    return true;
  return word(a) && word(b) ? true : old != 0;
}

static BraceKind brace_kind(const Source *s, const Raw *r) {
  if (!r)
    return BRACE_UNKNOWN;
  if (is(r, "{"))
    return r->brace_kind;
  if (is(r, "}") && r->match != SIZE_MAX)
    return s->raw[r->match].brace_kind;
  return BRACE_UNKNOWN;
}

static bool multiline_brace(const Source *s, const Raw *r) {
  BraceKind k = brace_kind(s, r);
  return k == BRACE_BLOCK || k == BRACE_RECORD;
}

enum { AIRFMT_WIDTH = 80, AIRFMT_BREAKS = 128 };
typedef struct {
  size_t at, indent, align_at;
  unsigned rank;
} BreakPoint;
typedef struct {
  BreakPoint data[AIRFMT_BREAKS];
  unsigned n;
} BreakLine;
typedef struct {
  size_t paren, bracket;
  BraceKind kind;
} LayoutFrame;
typedef struct {
  size_t end, indent;
} BodyWrap;

static bool list_kind(BraceKind k) {
  return k == BRACE_INIT || k == BRACE_ENUM;
}

/* Long lists break at the surrounding braces, but entries are packed into
   rows by width. Nested rows and existing blank/comment groups stay intact. */
static void mark_packed_lists(Source *s) {
  for (size_t i = 0; i < s->n; i++) {
    Raw *r = &s->raw[i];
    if (!is(r, "{") || !list_kind(r->brace_kind) || r->match == SIZE_MAX
        || r->match <= i + 1)
      continue;
    /* Stable length estimate uses only token bytes/count, not original
       whitespace (which would turn a wrapped list multiline on pass two).
       Leave some headroom for the declaration and nesting indentation. */
    size_t width = 0;
    for (size_t j = i; j <= r->match && width <= 60; j++)
      width += s->raw[j].end - s->raw[j].begin + 1;
    if (width > 60 && !r->directive && !r->keep_before) {
      s->raw[i + 1].force_line = true;
      s->raw[r->match].force_line = true;
    }
  }
}

/* A zero rank is the strongest break. Keep selector chains, casts, string
   literals and opaque macro invocations indivisible. */
static int break_rank(const Raw *a, const Raw *r, bool in_list) {
  if (!a || comment(a) || comment(r) || r->directive || r->keep_before
      || a->directive || r->label_end || r->asm_section)
    return -1;
  if (is(a, ",") && !ONE(r,"}",")","]"))
    return in_list && is(r, "{") ? 0 : 1;
  if (is(r, "||"))
    return 2;
  if (is(r, "&&"))
    return 3;
  if (is(r, "?"))
    return 4;
  if (ONE(r,"|","^","==","!=","<",">","<=",">="))
    return 5;
  if (ONE(r,"<<",">>","/","%") || r->role == OP_BINARY)
    return 6;
  if (is(a, "=") && !is(r, "{"))
    return 7;
  return -1;
}

/* Short argument lists align under the opening parenthesis. Long names
   use the fixed four-space continuation instead of drifting right. Offsets,
   rather than columns, survive earlier soft breaks in the same line. */
static size_t continuation_columns(const Buffer *b, size_t base,
    size_t align_at) {
  if (align_at == SIZE_MAX || align_at > b->len)
    return base;
  size_t start = align_at;
  while (start && align_at - start <= 28 && b->s[start - 1] != '\n'
         && b->s[start - 1] != '\r')
    start--;
  size_t col = align_at - start;
  return col >= base && col <= 28 ? col : base;
}

static void wrap_line(Buffer *b, BreakLine *l, size_t *paren_at, size_t paren) {
  while (b->len - b->line_start > AIRFMT_WIDTH && l->n) {
    size_t chosen = SIZE_MAX;
    for (size_t i = 0; i < l->n; i++) {
      BreakPoint p = l->data[i];
      if (p.at < b->line_start
          || p.at - b->line_start <= continuation_columns(b, p.indent,
          p.align_at) + 2)
        continue;
      if (chosen == SIZE_MAX || p.rank < l->data[chosen].rank
          || (p.rank == l->data[chosen].rank && p.at > l->data[chosen].at))
        chosen = i;
    }
    if (chosen == SIZE_MAX)
      break;
    BreakPoint p = l->data[chosen];
    size_t extra = continuation_columns(b, p.indent, p.align_at);
    reserve(b, extra);
    memmove(b->s + p.at + 1 + extra, b->s + p.at + 1, b->len - p.at);
    b->s[p.at] = '\n';
    memset(b->s + p.at + 1, ' ', extra);
    b->len += extra;
    b->line_start = p.at + 1;
    unsigned n = 0;
    for (unsigned i = 0; i < l->n; i++) {
      if (l->data[i].at > p.at) {
        BreakPoint q = l->data[i];
        q.at += extra;
        if (q.align_at != SIZE_MAX && q.align_at > p.at)
          q.align_at += extra;
        l->data[n++] = q;
      }
    }
    for (size_t i = 1; i <= paren; i++) {
      if (paren_at[i] > p.at)
        paren_at[i] += extra;
    }
    l->n = n;
  }
}

static Buffer format(Source *s, bool balanced) {
  Buffer b = {0};
  if (!balanced) {
    put(&b, s->src, s->len);
    return b;
  }
  size_t prev = 0, brace = 0, paren = 0, bracket = 0;
  unsigned dots = 0;
  Raw *a = NULL;
  int body_indent = 0;
  bool after_wrap = false;
  size_t wrap_depth = 0;
  BodyWrap *wraps = fe_alloc((s->n + 1) * sizeof *wraps);
  LayoutFrame *frames = fe_alloc((s->n + 1) * sizeof *frames);
  size_t *paren_at = fe_alloc((s->n + 1) * sizeof *paren_at);
  BreakLine points = {0};
  mark_packed_lists(s);
  /* Preserve UTF-8 BOM; all other whitespace gaps may be normalized. */
  if (s->len >= 3 && !memcmp(s->src, "\xef\xbb\xbf", 3)) {
    put(&b, s->src, 3);
    prev = 3;
  }
  for (size_t i = 0; i < s->n; i++) {
    Raw *r = &s->raw[i];
    size_t n = r->begin - prev;
    unsigned old_nl = nl_count(s->src + prev, n);
    bool active = !r->directive && !comment(r);
    size_t old_line = b.line_start, point = SIZE_MAX;
    body_indent += r->body_delta;
    if (active && is(r, "}") && brace)
      --brace;
    if (active && is(r, ")") && paren)
      paren--;
    if (active && is(r, "]") && bracket)
      bracket--;
    bool continuing = paren > frames[brace].paren
        || bracket > frames[brace].bracket;
    bool in_list = list_kind(frames[brace].kind) && !continuing;
    bool preserve = r->keep_before || protected_gap(s, prev,
        r->begin) || r->directive || (a && a->directive);
    size_t indent = brace + (body_indent > 0 ? (size_t)body_indent : 0);
    if ((r->label_start || r->case_start) && indent)
      --indent;
    int rank = break_rank(a, r, in_list);
    size_t wrap_indent = indent * 2 + (in_list ? 0 : 4);
    size_t align_at = !in_list
        && paren > frames[brace].paren ? paren_at[paren] : SIZE_MAX;
    if (r->wrap_end != SIZE_MAX) {
      if (preserve || !a || body_indent < 1
          || (wrap_depth && wraps[wrap_depth - 1].end < r->wrap_end))
        fe_error(r->tok.loc, "cannot lay out planned compound statement");
      wraps[wrap_depth++] = (BodyWrap){r->wrap_end, indent - 1};
      str(&b, " {");
      newline(&b, 1, indent);
    } else if (r->pp_gap) {
      for (unsigned k = 1; k < r->pp_gap; k++)
        str(&b, " ");
    } else if (r->pp_hash) {
      size_t start = s->lines[line_at(s, r->begin)].start;
      if (!start && s->len >= 3 && !memcmp(s->src, "\xef\xbb\xbf", 3))
        start = 3;
      if (prev <= start)
        put(&b, s->src + prev, start - prev);
      else
        put(&b, s->src + prev, n);
    } else if (preserve)
      put(&b, s->src + prev, n);
    else if (after_wrap && a && !comment(r)) {
      if (is(r, "else") || r->do_tail)
        str(&b, " ");
      else if (!ONE(r,";",",",")","]"))
        newline_columns(&b, old_nl > 1 ? 2 : 1, continuation_columns(&b,
            indent * 2 + (continuing ? 4 : 0), align_at));
    } else {
      unsigned want = r->force_join ? 0 : old_nl > 2 ? 2 : old_nl;
      /* Pack scalar entries separated by a single newline; nested rows,
         designated members, comments, blank groups and directives keep
         their own boundaries. Greedy width wrapping rebuilds the rows. */
      if (in_list && want == 1 && is(a, ",") && !ONE(r,"{","}",".","[")
          && !comment(r) && !r->force_line)
        want = 0;
      bool block_open = a && is(a, "{") && multiline_brace(s,
          a) && !a->directive;
      if (r->force_line && a && !r->force_join)
        want = want ? want : 1;
      if (r->blank_before && a)
        want = 2;
      if (!want && a && !comment(a) && !comment(r) && !r->force_join) {
        if ((block_open && !is(r, "}")) || (is(r, "}") && multiline_brace(s,
            r) && !is(a, "{")) ||
            (is(a, ";") && !continuing && !ONE(r,"}",";")) || a->label_end ||
            (is(a, "}") && brace_kind(s, a) == BRACE_BLOCK && !ONE(r,";",",",")","]","}","else")
             && !r->do_tail))
          want = 1;
      }
      if (want) {
        size_t columns = indent * 2;
        if (!ONE(r,"}",")","]") && (continuing
            || (!r->force_line && !r->blank_before && rank >= 0 && !in_list)))
          columns = continuation_columns(&b, columns + 4, align_at);
        newline_columns(&b, want, columns);
      } else if (!a) {
        for (size_t j = 0; j < brace * 2; j++)
          str(&b, " ");
      }
      else if (gap_space(a, r, n) || fe_tokens_need_separator(&a->tok, &r->tok,
          dots)) {
        point = b.len;
        str(&b, " ");
      }
    }
    put(&b, s->src + r->begin, r->end - r->begin);
    prev = r->end;
    if (b.line_start != old_line || preserve || comment(r))
      points.n = 0;
    if (point != SIZE_MAX && rank >= 0 && b.line_start == old_line
        && points.n < AIRFMT_BREAKS)
      points.data[points.n++] = (BreakPoint){point, wrap_indent, align_at,
        (unsigned)rank};
    if (!preserve && !comment(r))
      wrap_line(&b, &points, paren_at, paren);
    if (active && is(r, "{")) {
      ++brace;
      frames[brace] = (LayoutFrame){paren, bracket, r->brace_kind};
    }
    if (active && is(r, "("))
      paren_at[++paren] = b.len;
    if (active && is(r, "["))
      bracket++;
    dots = is(r, ".") ? (a && is(a, ".") && n == 0 ? dots + 1 : 1) : 0;
    a = r;
    after_wrap = false;
    while (wrap_depth && wraps[wrap_depth - 1].end == i) {
      newline(&b, 1, wraps[--wrap_depth].indent);
      str(&b, "}");
      after_wrap = true;
      points.n = 0;
    }
  }
  if (wrap_depth)
    fe_error((SrcLoc){0}, "unclosed planned compound statement");
  free(wraps);
  free(frames);
  free(paren_at);
  if (protected_gap(s, prev, s->len))
    put(&b, s->src + prev, s->len - prev);
  else if (b.len && b.s[b.len - 1] != '\n')
    str(&b, "\n");
  if (!b.s)
    str(&b, "");
  return b;
}

/* No token mutations are allowed except the exact brace pairs planned by
   parser-confirmed control-body events. Never accept arbitrary token changes. */
static bool same_tokens(const Source *a, const Source *b) {
  size_t j = 0;
  for (size_t i = 0; i < a->n; i++) {
    const Raw *x = &a->raw[i];
    if (x->wrap_end != SIZE_MAX) {
      if (j >= b->n || !is(&b->raw[j++], "{"))
        return false;
    }
    if (j >= b->n)
      return false;
    const Raw *y = &b->raw[j++];
    if (x->tok.kind != y->tok.kind || x->end - x->begin != y->end - y->begin
        || memcmp(a->src + x->begin, b->src + y->begin, x->end - x->begin))
      return false;
    for (unsigned k = 0; k < x->wrap_closes; k++) {
      if (j >= b->n || !is(&b->raw[j++], "}"))
        return false;
    }
  }
  return j == b->n;
}

static void write_file(const char *path, const Buffer *b) {
  struct stat st;
  if (lstat(path, &st) || !S_ISREG(st.st_mode))
    fe_error((SrcLoc){path, 1, 1},
             "--write expects a regular non-symlink file");
  size_t n = strlen(path);
  char *tmp = fe_alloc(n + 16);
  snprintf(tmp, n + 16, "%s.fmt-XXXXXX", path);
  int fd = mkstemp(tmp);
  if (fd < 0)
    fe_error((SrcLoc){path, 1, 1}, "temporary file: %s", strerror(errno));
  FILE *f = fdopen(fd, "wb");
  bool ok = f != NULL;
  if (ok)
    ok = fwrite(b->s, 1, b->len, f) == b->len && fflush(f) == 0 && fchmod(fd,
        st.st_mode & 0777) == 0;
  if (f) {
    if (fclose(f))
      ok = false;
  } else
    close(fd);
  if (!ok || rename(tmp, path)) {
    unlink(tmp);
    fe_error((SrcLoc){path, 1, 1}, "unable to replace source file");
  }
  free(tmp);
}
#ifndef AIRFMT_LIBEXEC_REL
#  define AIRFMT_LIBEXEC_REL "../libexec/air-c23"
#endif
static void semantic_include_paths(FeOptions *o) {
  const char *bundled = getenv("AIRC23_INCLUDE");
  if (bundled && *bundled)
    fe_strpush(&o->system_dirs, bundled);
#if defined(__linux__)
  else {
    char path[4096];
    ssize_t n = readlink("/proc/self/exe", path, sizeof path - 1);
    if (n > 0 && n < (ssize_t)sizeof (path) - 1) {
      path[n] = 0;
      char *slash = strrchr(path, '/');
      if (slash) {
        *slash = 0;
        size_t len = strlen(path);
        char *inc = fe_alloc(len + strlen(AIRFMT_LIBEXEC_REL) + 48);
        sprintf(inc, "%s/air-c23-include", path);
        if (access(inc, R_OK))
          sprintf(inc, "%s/%s/include", path, AIRFMT_LIBEXEC_REL);
        if (!access(inc, R_OK))
          fe_strpush(&o->system_dirs, inc);
        else
          free(inc);
      }
    }
  }
  /* Matches the frontend's native x86-64 hosted header search order. */
  if (!access("/usr/include/x86_64-linux-gnu", R_OK))
    fe_strpush(&o->system_dirs, "/usr/include/x86_64-linux-gnu");
  fe_strpush(&o->system_dirs, "/usr/local/include");
  fe_strpush(&o->system_dirs, "/usr/include");
#endif
}

static void usage(void) {
  puts("AIRbrush (airfmt): fixed house style for C\nusage: airfmt [--check | --write | --tokens | --semantic-tokens] [--semantic] [-I DIR] [-D NAME] FILE\n       airfmt [--duplicates | --duplicates-renamed] [--min-tokens N] [-I DIR] [-D NAME] FILE...\n       airfmt FILE > formatted.c\n       airfmt - < input.c\n--semantic uses the actual C frontend; adds braces around proven nested control bodies. Invalid TUs are not written.\n--semantic-tokens reports raw lexical spans, PP tokens, parser regions, typed declarations and expressions as JSON lines.\n--duplicates reports repeated parser-confirmed code ranges, without formatting. Default minimum: 24 tokens.\n--duplicates-renamed also matches consistent renaming of AST-proven local variables and parameters.");
}

int main(int argc, char **argv) {
  bool write = false, check = false, lex = false, sem = false, dump = false;
  bool dup = false, rename_locals = false, explicit_min = false, positional = false;
  size_t min_tokens = 24;
  Strs paths = {0};
  FeOptions o = {
    .c23 = true, .gnu = true, .hosted = true, .standard_year = 2023,
    .quiet = true
  };
  fe_strpush(&o.defines, "__AIRCC__=1");
  fe_strpush(&o.defines, "_AIRCC=1");
  for (int i = 1; i < argc; i++) {
    const char *a = argv[i];
    if (positional) {
      fe_strpush(&paths, a);
      continue;
    }
    if (!strcmp(a, "--")) {
      positional = true;
      continue;
    }
    if (!strcmp(a, "--help") || !strcmp(a, "-h")) {
      usage();
      return 0;
    }
    if (!strcmp(a, "--write") || !strcmp(a, "-w"))
      write = true;
    else if (!strcmp(a, "--check"))
      check = true;
    else if (!strcmp(a, "--tokens"))
      lex = true;
    else if (!strcmp(a, "--semantic-tokens"))
      sem = dump = true;
    else if (!strcmp(a, "--semantic"))
      sem = true;
    else if (!strcmp(a, "--duplicates") || !strcmp(a, "--detect-duplicates"))
      dup = true;
    else if (!strcmp(a, "--duplicates-renamed"))
      dup = rename_locals = true;
    else if (!strcmp(a, "--min-tokens") || !strncmp(a, "--min-tokens=", 13)) {
      const char *value = a[12] == '=' ? a + 13 : i + 1 < argc ? argv[++i] : "";
      char *end;
      errno = 0;
      unsigned long long parsed = strtoull(value, &end, 10);
      if (*value < '0' || *value > '9' || *end || errno || !parsed ||
          parsed > SIZE_MAX)
        fe_error((SrcLoc){0}, "--min-tokens requires a positive integer");
      min_tokens = (size_t)parsed;
      explicit_min = true;
    }
    else if (!strncmp(a, "-I", 2) || !strncmp(a, "-D", 2)) {
      const char *value = a + 2;
      if (!*value && i + 1 < argc)
        value = argv[++i];
      if (!*value)
        fe_error((SrcLoc){0}, "missing option argument");
      if (a[1] == 'I')
        fe_strpush(&o.include_dirs, value);
      else {
        fe_strpush(&o.cli_macros, "D");
        fe_strpush(&o.cli_macros, value);
      }
    }
    else if (!strcmp(a, "-") || a[0] != '-')
      fe_strpush(&paths, a);
    else
      fe_error((SrcLoc){0}, "unexpected argument: %s", a);
  }
  if (!paths.len || write + check + lex + dump + dup > 1 ||
      (!dup && (paths.len != 1 || explicit_min)) ||
      (write && !strcmp(paths.data[0], "-"))) {
    usage();
    return 2;
  }
  if (dup) {
    semantic_include_paths(&o);
    duplicates(&paths, &o, min_tokens, rename_locals);
    return 0;
  }
  const char *path = paths.data[0];
  char *input = fe_read(path);
  Source s = source(path, input);
  directive_style(&s);
  bool balanced = pair(&s);
  if (balanced)
    classify_braces(&s);
  if (sem) {
    semantic_include_paths(&o);
    semantics(&s, &o, dump, balanced && !dump, check);
  }
  if (dump)
    return 0;
  if (lex) {
    dump_raw(&s);
    return 0;
  }
  Buffer b = format(&s, balanced);
  Source out = source(path, b.s);
  if (!same_tokens(&s, &out))
    fe_error((SrcLoc){path, 1, 1},
             "formatting would change tokens beyond planned brace pairs; refusing edit");
  bool changed = s.len != b.len || memcmp(input, b.s, s.len);
  if (!balanced)
    fprintf(stderr,
            "airfmt: %s: ambiguous delimiter structure (possibly conditional compilation); unchanged\n",
            path);
  if (check)
    return changed ? 1 : 0;
  if (write) {
    if (changed)
      write_file(path, &b);
  } else if (fwrite(b.s, 1, b.len, stdout) != b.len)
    return 2;
  return 0;
}
