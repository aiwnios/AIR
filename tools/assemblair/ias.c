#define _POSIX_C_SOURCE 200809L
#include "ias.h"
#include "ias_cfi.h"
#include "ias_dwarf.h"
#include "ias_elf.h"
#include "ias_elf_wire.h"
#include "ias_x64.h"
#include "targets.h"
#include <ctype.h>
#include <errno.h>
#include <inttypes.h>
#include <limits.h>
#include <setjmp.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

/* AIR emits much of its native code as .byte plus explicit ELF relocations.
 * Intern symbols while reading, then settle aliases, references and differences
 * once all label definitions and their final bindings are known. */
typedef struct {
  int pos, neg;
  uint64_t k;
  int64_t dot; /* coefficient of the current-location offset folded into k */
} Expr;
typedef struct {
  struct IasElfSection s;
  size_t cap;
  int base, group; /* group signature symbol index + 1, or zero */
  /* Last content fragment was an instruction (not data). GNU as chooses
     different NOP padding after code than after data. */
  int code;
} Section;
typedef struct {
  struct IasElfSymbol s;
  Expr alias;
  Expr size_expr;
  int aliased, resolving, bound, needed, defined, pending_size;
  int alias_of;      /* undefined alias target, redirected at relocation */
  uint64_t alias_add;
  unsigned numeric_occurrence;
  int referenced, discarded_alias;
} Symbol;
typedef struct {
  int sec, size, type, explicit_reloc;
  uint64_t off;
  Expr ex;
  unsigned line;
  int pushed_side, absolute_only, force_near;
  unsigned char target_fixup; /* AssemblairTargetFixupKind for AArch64/RV64 */
  int64_t dot;      /* coefficient of '.' in ex.k, 0 when absent */
  uint64_t dot_off; /* '.' value when the expression was parsed */
} Fix;
typedef struct {
  int sec;
  uint64_t off;
  unsigned line;
  const char *directive, *args;
} CfiSite;
typedef struct { int sec; uint64_t start, pad, align; unsigned fill; int code, explicit_fill; } AlignSite;
typedef struct { int sec; uint64_t rel8, target; } ShortBranch;
typedef struct IasStrChunk {
  struct IasStrChunk *next;
  size_t used, cap;
  char data[];
} IasStrChunk;
typedef struct {
  const char *header;
  size_t first, end;
} Macro;
/* Rare forward-layout expressions use a replay plan rather than moving
   already-emitted bytes, line rows or symbol offsets in isolation. */
enum { MAX_LAYOUT_SITES=1024, MAX_LAYOUT_ROUNDS=8 };
typedef struct {
  uint64_t counts[MAX_LAYOUT_SITES];
  size_t n;
  unsigned pass;
} LayoutPlan;
typedef struct { Expr leaf; int op, left, right; } LayoutExpr;
typedef struct { int root; unsigned line; } LayoutSite;
typedef struct As As;
/* ELF/label/expression machinery is shared. Instruction spelling, local
 * branch resolution, relaxation, and relocation numbers belong to an ISA. */
typedef struct {
  unsigned selector;
  int machine;
  const char *name;
  uint32_t eflags;
  int absolute_reloc[4]; /* 1, 2, 4, 8 bytes; zero means unavailable. */
  void (*instruction)(As *, char *);
  void (*relax)(As *);
  bool (*word)(const char *, uint32_t *, AssemblairTargetFixup *, char *, size_t);
  bool (*apply)(uint8_t *, unsigned, int64_t, AssemblairTargetFixupKind, char *, size_t);
} IasTarget;

struct As {
  const IasTarget *target;
  struct IasCfi *cfi;
  struct IasDwarfFile *files;
  size_t nfiles, cfiles;
  struct IasDwarfLine *rows;
  size_t nrows, crows;
  struct IasDwarfSection *debug_secs;
  struct IasDwarfTable debug;
  Section *sec;
  size_t ns, cs;
  Symbol *sym;
  size_t ny, cy;
  int *hash;
  size_t nh;
  Fix *fix;
  size_t nf, cf;
  /* Every .cfi_* directive, recorded verbatim during parsing and replayed
     at emission (see emit_cfi). Applying them eagerly would freeze the
     offsets they were given, so branch relaxation and alignment repair --
     which must see the same sizes as the frontend's isolated inline-asm
     measurement -- would have to refuse to shrink code before any unwind
     row, changing span sizes and invalidating hardcoded displacements in
     the surrounding .byte runs. Deferred replay lets drop_range remap the
     recorded offsets like any other, then applies them at final offsets. */
  CfiSite *cfi_sites;
  size_t ncfi_sites, ccfi_sites;
  /* Alignment padding already written; branch relaxation can make it stale. */
  AlignSite *aligns;
  size_t naligns, caligns;
  /* Already-shortened branches: a later shrink moves their target or site. */
  ShortBranch *shorts;
  size_t nshorts, cshorts;
  const AirIasSpanProof *proofs;
  size_t nproofs;
  struct IasElfSection *secs;
  struct IasElfSymbol *syms;
  struct IasElfReloc *rels;
  struct IasElfGroupMember *group_members;
  size_t ngroup_members;
  int current, previous, stack[64], depth;
  unsigned line, flags;
  Macro *macros;
  size_t nmacros, cmacros;
  const char **macro_lines;
  size_t nmacro_lines, cmacro_lines;
  Macro capture;
  char capture_stack[64];
  unsigned capture_depth, macro_depth, cond_depth;
  unsigned char cond_active[64], cond_taken[64], cond_else[64];
  uint64_t macro_serial, expanded_bytes;
  unsigned expansion_steps;
  LayoutPlan *layout;
  LayoutExpr *layout_exprs;
  size_t nlayout_exprs, clayout_exprs;
  LayoutSite *layout_sites;
  size_t nlayout_sites, clayout_sites;
  int machine;      /* ELF e_machine selected by AIR_IAS_TARGET_* */
  uint32_t eflags;  /* ELF e_flags for the selected target */
  /* RISC-V .option state. Padding bytes and R_RISCV_ALIGN depend on both. */
  int opt_relax, opt_rvc;
  unsigned char opt_stack[64][2];
  int opt_depth;
  int dot_seen;   /* an expression in this line used '.' */
  int dot_count;  /* '.' occurrences in the current expression */
  uint64_t dot_off; /* location of the last '.' in the current expression */
  int no_relax;   /* '.' was baked into data or .set: offsets must not move */
  /* GNU property note state, accumulated from textual instructions only
     (machine-code .byte runs are data to the assembler, as they are to GAS). */
  uint32_t note_isa, note_feat;
  IasStrChunk *str_chunks;
  size_t str_next_cap;
  char *buf, *error;
  size_t bufcap, errcap;
  const char *file;
  jmp_buf escape;
  int status;
};
static void die(As *a, int status, const char *fmt, ...) {
  va_list ap;
  if (a->errcap) {
    int n = snprintf(a->error, a->errcap, "%s:%u: ", a->file, a->line);
    if (n >= 0 && (size_t)n < a->errcap) {
      va_start(ap, fmt);
      vsnprintf(a->error + n, a->errcap - (size_t)n, fmt, ap);
      va_end(ap);
    }
  }
  a->status = status;
  longjmp(a->escape, 1);
}
static void *resize(As *a, void *ptr, size_t n, size_t width) {
  if (width && n > SIZE_MAX / width)
    die(a, -1, "assembly too large");
  void *q = realloc(ptr, n * width);
  if (!q)
    die(a, -1, "out of memory");
  return q;
}
static size_t grow(As *a, size_t need, size_t old) {
  size_t v = old ? old : 16;
  while (v < need) {
    if (v > SIZE_MAX / 2)
      die(a, -1, "assembly too large");
    v *= 2;
  }
  return v;
}
#define EXTEND(a, f, n, c)                                                     \
  do {                                                                         \
    if ((a)->n == (a)->c) {                                                    \
      size_t z = grow((a), (a)->n + 1, (a)->c);                                \
      (a)->f = resize((a), (a)->f, z, sizeof *(a)->f);                         \
      (a)->c = z;                                                              \
    }                                                                          \
  } while (0)
static char *str_alloc(As *a, size_t len) {
  IasStrChunk *c = a->str_chunks;
  if (!c || len > c->cap - c->used) {
    size_t cap = a->str_next_cap ? a->str_next_cap : 16384;
    if (cap < len) cap = len;
    if (cap > SIZE_MAX - sizeof(IasStrChunk))
      die(a, -1, "assembly too large");
    c = malloc(sizeof(IasStrChunk) + cap);
    if (!c) die(a, -1, "out of memory");
    c->next = a->str_chunks;
    c->used = 0;
    c->cap = cap;
    a->str_chunks = c;
    a->str_next_cap = cap < 131072 ? cap * 2 : 131072;
  }
  char *out = c->data + c->used;
  c->used += len;
  return out;
}
static char *dupstr(As *a, const char *s) {
  size_t len=strlen(s)+1;
  char *out=str_alloc(a,len);
  memcpy(out,s,len);
  return out;
}
static uint32_t hashname(const char *p) {
  uint32_t h = 2166136261u;
  while (*p)
    h = (h ^ (unsigned char)*p++) * 16777619u;
  return h;
}
static void rehash(As *a) {
  size_t n = a->nh ? a->nh * 2 : 64;
  int *p = calloc(n, sizeof *p);
  if (!p)
    die(a, -1, "out of memory");
  for (size_t i = 0; i < a->ny; i++) {
    size_t j = hashname(a->sym[i].s.name) & (n - 1);
    while (p[j])
      j = (j + 1) & (n - 1);
    p[j] = (int)i + 1;
  }
  free(a->hash);
  a->hash = p;
  a->nh = n;
}
static int symbol(As *a, const char *name) {
  if (a->ny >= INT_MAX - 1)
    die(a, -1, "too many symbols");
  if (!a->nh || a->ny >= a->nh / 2)
    rehash(a);
  size_t j = hashname(name) & (a->nh - 1);
  while (a->hash[j]) {
    int i = a->hash[j] - 1;
    if (!strcmp(name, a->sym[i].s.name))
      return i;
    j = (j + 1) & (a->nh - 1);
  }
  EXTEND(a, sym, ny, cy);
  int id = (int)a->ny++;
  a->sym[id] = (Symbol){.s = {.section = -1}, .alias_of = -1};
  a->sym[id].s.name = dupstr(a, name);
  a->hash[j] = id + 1;
  return id;
}
static void space(char **p) {
  while (isspace((unsigned char)**p))
    ++*p;
}
static int take(char **p, char c) {
  space(p);
  if (**p != c)
    return 0;
  ++*p;
  return 1;
}
static void expect(As *a, char **p, char c) {
  if (!take(p, c))
    die(a, -1, "expected '%c'", c);
}
static void end(As *a, char *p) {
  space(&p);
  if (*p)
    die(a, 1, "unsupported trailing text: %.80s", p);
}
static int ident(int c) {
  return isalnum((unsigned char)c) || c == '_' || c == '.' || c == '$';
}
/* Use an unspellable byte in the internal namespace; a source symbol cannot
 * accidentally capture one of our numeric-label or section-base symbols. */
static const char *decimal_end(const char *p) {
  while (*p >= '0' && *p <= '9')
    p++;
  return p;
}
static void numeric_name(As *a, char *s, size_t n, const char *end,
                         int direction) {
  uint32_t d = 0;
  for (const char *p = s; p < end; p++) {
    unsigned digit = (unsigned)(*p - '0');
    if (d > (UINT32_MAX - digit) / 10)
      die(a, 1, "numeric label identifier too large");
    d = d * 10 + digit;
  }
  char counter[48];
  snprintf(counter, sizeof counter, "\001n%" PRIu32, d);
  int id = symbol(a, counter);
  Symbol *meta = a->sym + id;
  unsigned v = meta->numeric_occurrence;
  if (direction >= 0 && v == UINT_MAX)
    die(a, -1, "too many occurrences of a numeric label");
  if (direction == 0)
    v = ++meta->numeric_occurrence;
  else if (direction > 0)
    ++v;
  if (!v)
    die(a, -1, "undefined backward numeric label");
  snprintf(s, n, "\001%" PRIu32 ".%u", d, v);
}
#define NAMEMAX 4096
static void name(As *a, char **p, char *out, size_t cap) {
  space(p);
  size_t n = 0;
  if (**p == '"') {
    ++*p;
    while (**p && **p != '"') {
      if (**p == '\\') {
        ++*p;
        if (**p != '"' && **p != '\\')
          die(a, 1, "unsupported quoted symbol escape");
      }
      if (n + 1 >= cap)
        die(a, 1, "symbol too long");
      unsigned char c = (unsigned char)*(*p)++;
      if (c < 32)
        die(a, -1, "control character in symbol");
      out[n++] = (char)c;
    }
    if (**p != '"')
      die(a, -1, "unterminated quoted name");
    ++*p;
  } else
    while (ident(**p)) {
      if (n + 1 >= cap)
        die(a, 1, "symbol too long");
      out[n++] = *(*p)++;
    }
  if (!n)
    die(a, -1, "expected symbol");
  out[n] = 0;
}
static int nameref(As *a, char **p) {
  char buf[NAMEMAX];
  int quoted;
  space(p);
  quoted = **p == '"';
  name(a, p, buf, sizeof buf);
  if (!quoted && isdigit((unsigned char)buf[0])) {
    const char *e = decimal_end(buf);
    if ((*e != 'f' && *e != 'b') || e[1])
      die(a, 1, "unsupported numeric reference");
    numeric_name(a, buf, sizeof buf, e, *e == 'f' ? 1 : -1);
  }
  return symbol(a, buf);
}
static uint64_t number(As *a, char **p) {
  space(p);
  if (!isdigit((unsigned char)**p))
    die(a, -1, "expected integer");
  char *e;
  errno = 0;
  uint64_t v = strtoull(*p, &e, 0);
  if (errno == ERANGE)
    die(a, -1, "integer out of range");
  *p = e;
  return v;
}
static int isnum(char *p) {
  const char *e = decimal_end(p);
  return e != p && !((*e == 'f' || *e == 'b') && !ident(e[1]));
}
static int secbase(As *a) {
  Section *s = a->sec + a->current;
  if (s->base < 0) {
    char n[64];
    snprintf(n, sizeof n, "\001s%d", a->current);
    s->base = symbol(a, n);
    Symbol *y = a->sym + s->base;
    y->defined = 1;
    y->s.section = a->current;
    y->s.type = STT_SECTION;
  }
  return s->base;
}
static Expr ex_add(As *a, Expr x, Expr y, int sub) {
  if (sub) {
    int t = y.pos;
    y.pos = y.neg;
    y.neg = t;
    y.k = 0 - y.k;
  }
  if (x.pos >= 0 && y.pos >= 0)
    die(a, 1, "unsupported symbol sum");
  if (x.neg >= 0 && y.neg >= 0)
    die(a, 1, "unsupported symbol sum");
  return (Expr){x.pos >= 0 ? x.pos : y.pos, x.neg >= 0 ? x.neg : y.neg,
                x.k + y.k, x.dot + y.dot};
}
static int absolute_expr(const Expr *e) { return e->pos < 0 && e->neg < 0; }
static Expr ex_mul(As *a, Expr x, Expr y) {
  if (absolute_expr(&x))
    return (Expr){y.pos, y.neg, y.k * x.k, y.dot * (int64_t)x.k};
  if (absolute_expr(&y))
    return (Expr){x.pos, x.neg, x.k * y.k, x.dot * (int64_t)y.k};
  die(a, 1, "unsupported symbol product");
  return (Expr){-1, -1, 0, 0};
}
static Expr ex_abs_op(As *a, Expr x, Expr y, int op) {
  if (!absolute_expr(&x) || !absolute_expr(&y) || x.dot || y.dot)
    die(a, 1, "operator requires absolute operands");
  switch (op) {
    case '/': if (!y.k) die(a, -1, "division by zero"); x.k /= y.k; break;
    case '%': if (!y.k) die(a, -1, "division by zero"); x.k %= y.k; break;
    case 1: x.k <<= y.k; break;
    case 2: x.k >>= y.k; break;
    case '&': x.k &= y.k; break;
    case '^': x.k ^= y.k; break;
    case '|': x.k |= y.k; break;
  }
  return x;
}
static Expr ex_or(As *a, char **p);
static Expr primary(As *a, char **p) {
  space(p);
  if (take(p, '(')) {
    Expr e = ex_or(a, p);
    space(p);
    if (!take(p, ')'))
      die(a, -1, "missing ')'");
    return e;
  }
  if (isnum(*p))
    return (Expr){-1, -1, number(a, p), 0};
  int id;
  if (**p == '.' && !ident((*p)[1])) {
    (*p)++;
    id = secbase(a);
    a->dot_seen = 1;
    a->dot_count++;
    a->dot_off = a->sec[a->current].s.size;
    return (Expr){id, -1, a->dot_off, 1};
  }
  id = nameref(a, p);
  Symbol *sym = a->sym + id;
  /* Absolute .set assignments are values at the point of use, not
     references to the most recent reassignment. Forward relocations still
     use the normal symbol resolver and prevent unsafe redefinition. */
  if (sym->aliased && sym->alias.pos < 0 && sym->alias.neg < 0)
    return sym->alias;
  a->sym[id].referenced = 1;
  return (Expr){id, -1, 0, 0};
}
static Expr unary(As *a, char **p) {
  space(p);
  if (take(p, '-')) {
    Expr e = unary(a, p);
    e.k = 0 - e.k;
    e.dot = -e.dot;
    int t = e.pos;
    e.pos = e.neg;
    e.neg = t;
    return e;
  }
  if (take(p, '+'))
    return unary(a, p);
  if (take(p, '~')) {
    Expr e = unary(a, p);
    if (!absolute_expr(&e))
      die(a, 1, "'~' requires an absolute operand");
    e.k = ~e.k;
    return e;
  }
  return primary(a, p);
}
static Expr mul_expr(As *a, char **p) {
  Expr e = unary(a, p);
  for (;;) {
    space(p);
    if (take(p, '*'))
      e = ex_mul(a, e, unary(a, p));
    else if (**p == '/' || **p == '%') {
      int op = *(*p)++;
      e = ex_abs_op(a, e, unary(a, p), op);
    } else
      return e;
  }
}
static Expr add_expr(As *a, char **p) {
  Expr e = mul_expr(a, p);
  for (;;) {
    space(p);
    if (take(p, '+'))
      e = ex_add(a, e, mul_expr(a, p), 0);
    else if (take(p, '-'))
      e = ex_add(a, e, mul_expr(a, p), 1);
    else
      return e;
  }
}
static Expr shift_expr(As *a, char **p) {
  Expr e = add_expr(a, p);
  for (;;) {
    space(p);
    if (p[0][0] == '<' && p[0][1] == '<') { *p += 2; e = ex_abs_op(a, e, add_expr(a, p), 1); }
    else if (p[0][0] == '>' && p[0][1] == '>') { *p += 2; e = ex_abs_op(a, e, add_expr(a, p), 2); }
    else return e;
  }
}
static Expr and_expr(As *a, char **p) {
  Expr e = shift_expr(a, p);
  for (;;) {
    space(p);
    if (take(p, '&')) { if ((*p)[0] == '&') die(a, 1, "unsupported logical operator"); e = ex_abs_op(a, e, shift_expr(a, p), '&'); }
    else return e;
  }
}
static Expr xor_expr(As *a, char **p) {
  Expr e = and_expr(a, p);
  for (;;) {
    space(p);
    if (take(p, '^')) e = ex_abs_op(a, e, and_expr(a, p), '^');
    else return e;
  }
}
static Expr ex_or(As *a, char **p) {
  Expr e = xor_expr(a, p);
  for (;;) {
    space(p);
    if (take(p, '|')) { if ((*p)[0] == '|') die(a, 1, "unsupported logical operator"); e = ex_abs_op(a, e, xor_expr(a, p), '|'); }
    else return e;
  }
}
static Expr expr(As *a, char **p) {
  a->dot_count = 0;
  a->dot_off = 0;
  return ex_or(a, p);
}
static void append(As *a, const unsigned char *p, size_t n, unsigned fill) {
  Section *t = a->sec + a->current;
  uint64_t off = t->s.size;
  if (n > SIZE_MAX - off || n > INT64_MAX - off)
    die(a, -1, "section too large");
  size_t sz = (size_t)off + n;
  if (t->s.type == SHT_NOBITS) {
    if (fill && n)
      die(a, -1, "nonzero fill in NOBITS");
    if (p)
      for (size_t i = 0; i < n; i++)
        if (p[i])
          die(a, -1, "nonzero data in NOBITS");
  } else if (n) {
    if (sz > (size_t)1 << 29)
      die(a, 1, "materialized section exceeds 512 MiB IAS limit");
    if (sz > t->cap) {
      size_t z = grow(a, sz, t->cap);
      t->s.data = resize(a, (void *)t->s.data, z, 1);
      t->cap = z;
    }
    unsigned char *dest = (unsigned char *)t->s.data + off;
    if (p)
      memcpy(dest, p, n);
    else
      memset(dest, fill, n);
  }
  t->s.size = sz;
}
static void append_data(As *a, const unsigned char *p, size_t n, unsigned fill) {
  a->sec[a->current].code = 0;
  append(a, p, n, fill);
}
static void append_code(As *a, const unsigned char *p, size_t n) {
  a->sec[a->current].code = 1;
  append(a, p, n, 0);
}
static void fixup(As *a, Expr e, int type, int width, uint64_t offset,
                  int raw) {
  if (a->sec[a->current].s.type == SHT_NOBITS)
    die(a, -1, "relocation in NOBITS");
  EXTEND(a, fix, nf, cf);
  int side = a->depth && a->current != a->stack[0] &&
             !(a->sec[a->current].s.flags & SHF_EXECINSTR);
  Fix *z = a->fix + a->nf++;
  *z = (Fix){.sec=a->current,.size=width,.type=type,.explicit_reloc=raw,
    .off=offset,.ex=e,.line=a->line,.pushed_side=side};
  z->dot = e.dot;
  z->dot_off = a->dot_off;
  if (e.dot) {
    /* One dot per relocation can be tracked through later shrinks. */
    if (a->dot_count > 1)
      a->no_relax = 1;
    else
      a->dot_seen = 0;
  }
}
static int startsec(As *a, const char *n, uint32_t ty, uint64_t fl,
                    uint64_t entsize, int explicit) {
  for (size_t i = 0; i < a->ns; i++)
    if (!strcmp(a->sec[i].s.name, n)) {
      if (explicit && (a->sec[i].s.type != ty || a->sec[i].s.flags != fl ||
                       a->sec[i].s.entsize != entsize))
        die(a, -1, "conflicting section attributes for %s", n);
      return (int)i;
    }
  if (a->ns >= INT_MAX)
    die(a, -1, "too many sections");
  EXTEND(a, sec, ns, cs);
  int id = (int)a->ns++;
  Section *s = a->sec + id;
  *s = (Section){.base = -1};
  s->s.name = dupstr(a, n);
  s->s.type = ty;
  s->s.flags = fl;
  /* RV64 objects advertise EF_RISCV_RVC, and GNU as keeps executable
     sections at least 2-byte aligned even when no instruction was parsed. */
  s->s.align = (a->machine == EM_RISCV && (fl & SHF_EXECINSTR)) ? 2 : 1;
  s->s.entsize = entsize;
  return id;
}
static void selectsec(As *a, int s) {
  a->previous = a->current;
  a->current = s;
}
static int family(const char *n, const char *prefix) {
  size_t len = strlen(prefix);
  return !strncmp(n, prefix, len) && (!n[len] || n[len] == '.');
}
static int array_type(unsigned t) {
  return t == SHT_INIT_ARRAY || t == SHT_FINI_ARRAY || t == SHT_PREINIT_ARRAY;
}
/* GAS assigns conventional flags/types to ELF section families even when a
 * .section omits its attribute list. .note.GNU-stack is the PROGBITS exception.
 */
static void section_defaults(const char *n, unsigned *t, uint64_t *f) {
  *t = SHT_PROGBITS;
  *f = 0;
  if (family(n, ".text") || !strcmp(n, ".init") || !strcmp(n, ".fini"))
    *f = SHF_ALLOC | SHF_EXECINSTR;
  else if (family(n, ".data"))
    *f = SHF_ALLOC | SHF_WRITE;
  else if (family(n, ".bss")) {
    *f = SHF_ALLOC | SHF_WRITE;
    *t = SHT_NOBITS;
  } else if (family(n, ".rodata"))
    *f = SHF_ALLOC;
  else if (family(n, ".tdata") || family(n, ".tbss")) {
    *f = SHF_ALLOC | SHF_WRITE | SHF_TLS;
    if (family(n, ".tbss"))
      *t = SHT_NOBITS;
  } else if (family(n, ".init_array"))
    *t = SHT_INIT_ARRAY;
  else if (family(n, ".fini_array"))
    *t = SHT_FINI_ARRAY;
  else if (family(n, ".preinit_array"))
    *t = SHT_PREINIT_ARRAY;
  else if (family(n, ".note") && strcmp(n, ".note.GNU-stack"))
    *t = SHT_NOTE;
  if (array_type(*t))
    *f = SHF_ALLOC | SHF_WRITE;
}
static int simple_section(As *a, const char *n) {
  unsigned t;
  uint64_t f;
  section_defaults(n, &t, &f);
  return startsec(a, n, t, f, array_type(t) ? 8 : 0, 0);
}
static void section(As *a, char *p) {
  char n[NAMEMAX], attr[64];
  space(&p);
  if (*p == '"')
    name(a, &p, n, sizeof n);
  else {
    size_t len = strcspn(p, ", \t\n");
    if (!len || len >= sizeof n)
      die(a, -1, "invalid section name");
    memcpy(n, p, len);
    n[len] = 0;
    p += len;
  }
  if (!take(&p, ',')) {
    end(a, p);
    selectsec(a, simple_section(a, n));
    return;
  }
  space(&p);
  if (*p++ != '"')
    die(a, 1, "expected quoted section flags");
  uint64_t fl = 0, default_flags;
  bool explicit_flags = false;
  unsigned t;
  section_defaults(n, &t, &default_flags);
  for (; *p && *p != '"'; p++) {
    explicit_flags = true;
    switch (*p) {
    case 'a':
      fl |= SHF_ALLOC;
      break;
    case 'w':
      fl |= SHF_WRITE;
      break;
    case 'x':
      fl |= SHF_EXECINSTR;
      break;
    case 'M':
      fl |= SHF_MERGE;
      break;
    case 'S':
      fl |= SHF_STRINGS;
      break;
    case 'T':
      fl |= SHF_TLS;
      break;
    case 'R':
      fl |= SHF_GNU_RETAIN;
      break;
    case 'G':
      fl |= SHF_GROUP;
      break;
    default:
      die(a, 1, "unsupported section flag '%c'", *p);
    }
  }
  if (*p++ != '"')
    die(a, -1, "unterminated section flags");
  if (take(&p, ',')) {
    space(&p);
    if (*p == '@' || *p == '%')
      p++;
    name(a, &p, attr, sizeof attr);
    if (!strcmp(attr, "nobits"))
      t = SHT_NOBITS;
    else if (!strcmp(attr, "note"))
      t = SHT_NOTE;
    else if (!strcmp(attr, "init_array"))
      t = SHT_INIT_ARRAY;
    else if (!strcmp(attr, "fini_array"))
      t = SHT_FINI_ARRAY;
    else if (!strcmp(attr, "preinit_array"))
      t = SHT_PREINIT_ARRAY;
    else if (!strcmp(attr, "progbits"))
      t = SHT_PROGBITS;
    else
      die(a, 1, "unsupported section type %s", attr);
  }
  uint64_t ent = array_type(t) ? 8 : 0;
  if (fl & SHF_MERGE) {
    expect(a, &p, ',');
    ent = number(a, &p);
    if (!ent)
      die(a, -1, "zero merge entry size");
  }
  int group=0;
  if(fl&SHF_GROUP){
    if(a->machine!=EM_X86_64)die(a,1,"COMDAT group support currently requires x86-64");
    expect(a,&p,',');
    group=nameref(a,&p)+1;
    expect(a,&p,',');
    space(&p);
    if(strncmp(p,"comdat",6))die(a,1,"only COMDAT assembler section groups are supported");
    p+=6;
    a->sym[group-1].needed=1;
  }
  end(a, p);
  /* GAS keeps the name-derived defaults when the quoted flags are a subset of
     them; a flag outside the defaults is used exactly as written. An empty or
     omitted flag string always means the defaults. */
  uint64_t out_flags = default_flags;
  if (explicit_flags && (fl & ~default_flags))
    out_flags = fl;
  else
    out_flags = fl | default_flags;
  int sec=startsec(a,n,t,out_flags,ent,1);
  if(a->sec[sec].group&&a->sec[sec].group!=group)
    die(a,1,"conflicting COMDAT section signatures");
  a->sec[sec].group=group;
  selectsec(a,sec);
}
static int width_type(As *a, int w) {
  int i = w == 1 ? 0 : w == 2 ? 1 : w == 4 ? 2 : w == 8 ? 3 : -1;
  int type = i >= 0 ? a->target->absolute_reloc[i] : 0;
  if (!type)
    die(a, 1, "cannot represent a %d-bit symbol relocation for %s", w * 8,
        a->target->name);
  return type;
}
static void little(unsigned char *p, uint64_t v, int n) {
  for (int i = 0; i < n; i++, v >>= 8)
    p[i] = (unsigned char)v;
}
static void emit_data(As *a, char *p, int w) {
  do {
    Expr e = expr(a, &p);
    unsigned char b[8] = {0};
    if (e.pos < 0 && e.neg < 0)
      little(b, e.k, w);
    else
      fixup(a, e, width_type(a, w), w, a->sec[a->current].s.size, 0);
    append_data(a, b, (size_t)w, 0);
  } while (take(&p, ','));
  end(a, p);
}
static void emit_string(As *a, char *p, int zero) {
  do {
    space(&p);
    if (*p++ != '"')
      die(a, -1, "expected string");
    while (*p && *p != '"') {
      unsigned char c = (unsigned char)*p++;
      if (c == '\\') {
        int v = 0, n = 0;
        c = (unsigned char)*p++;
        switch (c) {
        case 'n':
          c = '\n';
          break;
        case 'r':
          c = '\r';
          break;
        case 't':
          c = '\t';
          break;
        case 'f':
          c = '\f';
          break;
        case 'b':
          c = '\b';
          break;
        case 'v':
          c = '\v';
          break;
        case '\\':
        case '"':
          break;
        default:
          if (c < '0' || c > '7')
            die(a, 1, "unsupported string escape");
          v = c - '0';
          while (n < 2 && *p >= '0' && *p <= '7') {
            v = v * 8 + *p++ - '0';
            n++;
          }
          c = (unsigned char)v;
        }
      }
      append_data(a, &c, 1, 0);
    }
    if (*p++ != '"')
      die(a, -1, "unterminated string");
    if (zero)
      append_data(a, NULL, 1, 0);
  } while (take(&p, ','));
  end(a, p);
}
static const unsigned char nop_forms[11][11] = {
  {0x90},
  {0x66,0x90},
  {0x0f,0x1f,0x00},
  {0x0f,0x1f,0x40,0x00},
  {0x0f,0x1f,0x44,0x00,0x00},
  {0x66,0x0f,0x1f,0x44,0x00,0x00},
  {0x0f,0x1f,0x80,0x00,0x00,0x00,0x00},
  {0x0f,0x1f,0x84,0x00,0x00,0x00,0x00,0x00},
  {0x66,0x0f,0x1f,0x84,0x00,0x00,0x00,0x00,0x00},
  {0x66,0x2e,0x0f,0x1f,0x84,0x00,0x00,0x00,0x00,0x00},
  {0x66,0x66,0x2e,0x0f,0x1f,0x84,0x00,0x00,0x00,0x00,0x00},
};
/* GNU as pads executable sections with its optimal multi-byte NOP forms.
   After data it emits one single-byte NOP, then the remainder modulo the
   longest form, then as many 11-byte NOPs as fit; after instructions it
   uses one NOP for 1..11 bytes and otherwise the remainder first. Reproduce
   that selection so AIRcc and the system assembler agree byte for byte. */
static void append_nops_data(As *a, uint64_t n) {
  if (!n) return;
  append_code(a, nop_forms[0], 1);
  if (!--n) return;
  uint64_t rest = n % 11;
  if (rest) append_code(a, nop_forms[rest - 1], (size_t)rest);
  for (uint64_t i = 0; i < n / 11; i++) append_code(a, nop_forms[10], 11);
}
static void append_nops_code(As *a, uint64_t n) {
  if (!n) return;
  uint64_t rest = n % 11;
  if (!rest) rest = 11;
  append_code(a, nop_forms[rest - 1], (size_t)rest);
  for (uint64_t i = 0; i < (n - rest) / 11; i++) append_code(a, nop_forms[10], 11);
}
/* Same selection into an existing buffer of at least n bytes. */
static void write_nops(unsigned char *dst, uint64_t n, int code) {
  size_t at = 0;
  if (!n) return;
  if (code) {
    uint64_t rest = n % 11;
    if (!rest) rest = 11;
    memcpy(dst + at, nop_forms[rest - 1], (size_t)rest); at += rest;
    for (uint64_t i = 0; i < (n - rest) / 11; i++) {
      memcpy(dst + at, nop_forms[10], 11); at += 11;
    }
  } else {
    memcpy(dst + at, nop_forms[0], 1); at++; n--;
    uint64_t rest = n % 11;
    if (rest) { memcpy(dst + at, nop_forms[rest - 1], (size_t)rest); at += rest; }
    for (uint64_t i = 0; i < n / 11; i++) {
      memcpy(dst + at, nop_forms[10], 11); at += 11;
    }
  }
}
/* Non-x86 padding. GNU as fills AArch64 executable padding with zeros for the
   bytes before the next 4-byte boundary and then with NOPs. RISC-V pads with
   the 16-bit c.nop/zero sequence for the remainder and 32-bit NOPs after it;
   in RVC mode it pads conservatively and records R_RISCV_ALIGN, exactly the
   bytes the linker is then allowed to remove. AIR's own text is bracketed by
   .option norvc/.norelax, which selects the simple exact form. */
static const unsigned char a64_nop[4] = {0x1f, 0x20, 0x03, 0xd5};
static const unsigned char rv_nop[4] = {0x13, 0x00, 0x00, 0x00};
static const unsigned char rv_cnop[2] = {0x01, 0x00};
static void append_target_padding(As *a, uint64_t n, int site) {
  static const unsigned char zero = 0;
  if (!n)
    return;
  if (a->machine == EM_AARCH64) {
    for (uint64_t i = 0; i < (n & 3); i++)
      append_code(a, &zero, 1);
    for (uint64_t i = 0; i < n / 4; i++)
      append_code(a, a64_nop, 4);
    return;
  }
  if (a->machine != EM_RISCV) {
    if (a->sec[a->current].code)
      append_nops_code(a, n);
    else
      append_nops_data(a, n);
    return;
  }
  uint64_t align_off = 0, align_len = 0;
  if (site && a->opt_rvc) {
    uint64_t p = n;
    if (p & 1) {
      append_code(a, &zero, 1);
      p--;
    }
    align_off = a->sec[a->current].s.size;
    append_code(a, rv_cnop, 2);
    align_len = 2;
    uint64_t rest = p > 2 ? p - 2 : 0;
    uint64_t count = (rest + 3) / 4;
    for (uint64_t i = 0; i < count; i++)
      append_code(a, rv_nop, 4);
    align_len += 4 * count;
  } else {
    /* Exact form, also used at the end of a section: 1, 2 and 3 leftover
       bytes are 00, c.nop and 00+c.nop, then whole 32-bit NOPs. */
    uint64_t r = n & 3;
    if (r == 1) {
      append_code(a, &zero, 1);
    } else if (r) {
      unsigned char b[3] = {0, 0, 0};
      if (r == 2) { b[0] = rv_cnop[0]; b[1] = rv_cnop[1]; }
      else { b[0] = 0; b[1] = rv_cnop[0]; b[2] = rv_cnop[1]; }
      append_code(a, b, (size_t)r);
    }
    align_off = a->sec[a->current].s.size;
    align_len = (n / 4) * 4;
    for (uint64_t i = 0; i < n / 4; i++)
      append_code(a, rv_nop, 4);
  }
  if (site && a->opt_relax && align_len) {
    int sym = secbase(a);
    /* The ALIGN addend is the count of removable NOP bytes. GNU as names the
       null symbol; the linker only reads offset and addend, so the section
       symbol used here links identically. */
    fixup(a, (Expr){sym, -1, align_len, 0}, R_RISCV_ALIGN, 0, align_off, 1);
  }
}
static void align_to(As *a, char *p, int log2) {
  uint64_t n = number(a, &p);
  if (log2) {
    if (n > 30)
      die(a, 1, "unsupported alignment");
    n = UINT64_C(1) << n;
  }
  if (n == 0)
    n = 1;
  if ((n & (n - 1)) || n > (UINT64_C(1) << 30))
    die(a, -1, "invalid x86 alignment");
  Section *s = a->sec + a->current;
  uint64_t pad = (0 - s->s.size) & (n - 1), maximum = UINT64_MAX;
  unsigned fill = (s->s.flags & SHF_EXECINSTR) ? 0x90 : 0;
  bool explicit_fill = false;
  if (take(&p, ',')) {
    space(&p);
    if (*p && *p != ',') {
      uint64_t v = number(a, &p);
      if (v > 255)
        die(a, -1, "fill byte out of range");
      fill = (unsigned)v;
      explicit_fill = true;
    }
    if (take(&p, ',')) {
      maximum = number(a, &p);
      if (!maximum)
        maximum = UINT64_MAX;
    }
  }
  end(a, p);
  if (s->s.align < n)
    s->s.align = n;
  if (pad <= maximum) {
    uint64_t start = s->s.size;
    if (!explicit_fill && (s->s.flags & SHF_EXECINSTR)) {
      if (a->machine != EM_X86_64)
        append_target_padding(a, pad, 1);
      else if (s->code)
        append_nops_code(a, pad);
      else
        append_nops_data(a, pad);
    } else
      append_data(a, NULL, (size_t)pad, fill);
    /* Record the boundary even for a zero pad: a branch across it depends on
       the alignment phase and must not be relaxed from either side. */
    EXTEND(a, aligns, naligns, caligns);
    a->aligns[a->naligns++] = (AlignSite){a->current, start, pad, n, fill,
                                         s->code, explicit_fill};
  }
}
static void rawrel(As *a, char *p) {
  expect(a, &p, '.');
  expect(a, &p, ',');
  char kind[60];
  name(a, &p, kind, sizeof kind);
  int type = 0, w = 4;
  if (a->machine == EM_AARCH64) {
#define RT(x)                                                                  \
    if (!strcmp(kind, #x))                                                     \
    type = x
    RT(R_AARCH64_CALL26);
    else RT(R_AARCH64_JUMP26);
    else RT(R_AARCH64_ADR_PREL_LO21);
    else RT(R_AARCH64_ADR_PREL_PG_HI21);
    else RT(R_AARCH64_ADD_ABS_LO12_NC);
    else RT(R_AARCH64_LDST8_ABS_LO12_NC);
    else RT(R_AARCH64_LDST16_ABS_LO12_NC);
    else RT(R_AARCH64_LDST32_ABS_LO12_NC);
    else RT(R_AARCH64_LDST64_ABS_LO12_NC);
    else RT(R_AARCH64_TSTBR14);
    else RT(R_AARCH64_CONDBR19);
    else if (!strcmp(kind, "R_AARCH64_ABS64") || !strcmp(kind, "R_AARCH64_PREL64")) {
      type = !strcmp(kind, "R_AARCH64_ABS64") ? R_AARCH64_ABS64 : R_AARCH64_PREL64;
      w = 8;
    }
    else if (!strcmp(kind, "R_AARCH64_ABS32") || !strcmp(kind, "R_AARCH64_PREL32")) {
      type = !strcmp(kind, "R_AARCH64_ABS32") ? R_AARCH64_ABS32 : R_AARCH64_PREL32;
      w = 4;
    }
    else die(a, 1, "unsupported relocation %s", kind);
#undef RT
  } else if (a->machine == EM_RISCV) {
#define RT(x)                                                                  \
    if (!strcmp(kind, #x))                                                     \
    type = x
    RT(R_RISCV_PCREL_HI20);
    else RT(R_RISCV_PCREL_LO12_I);
    else RT(R_RISCV_PCREL_LO12_S);
    else RT(R_RISCV_HI20);
    else RT(R_RISCV_LO12_I);
    else RT(R_RISCV_LO12_S);
    else RT(R_RISCV_BRANCH);
    else RT(R_RISCV_JAL);
    else if (!strcmp(kind, "R_RISCV_CALL") || !strcmp(kind, "R_RISCV_CALL_PLT")) {
      type = !strcmp(kind, "R_RISCV_CALL") ? R_RISCV_CALL : R_RISCV_CALL_PLT;
      w = 8;
    }
    else if (!strcmp(kind, "R_RISCV_64")) { type = R_RISCV_64; w = 8; }
    else if (!strcmp(kind, "R_RISCV_32")) { type = R_RISCV_32; w = 4; }
    else die(a, 1, "unsupported relocation %s", kind);
#undef RT
  } else {
#define RT(x)                                                                  \
    if (!strcmp(kind, #x))                                                     \
    type = x
    RT(R_X86_64_PC32);
    else RT(R_X86_64_PLT32);
    else RT(R_X86_64_GOTPCREL);
    else RT(R_X86_64_REX_GOTPCRELX);
    else RT(R_X86_64_TLSGD);
    else RT(R_X86_64_GOTTPOFF);
    else RT(R_X86_64_TPOFF32);
    else RT(R_X86_64_32);
    else RT(R_X86_64_32S);
    else if (!strcmp(kind, "R_X86_64_64")) {
      type = R_X86_64_64;
      w = 8;
    }
    else die(a, 1, "unsupported relocation %s", kind);
#undef RT
  }
  expect(a, &p, ',');
  Expr e = expr(a, &p);
  end(a, p);
  if (e.pos < 0 || e.neg >= 0)
    die(a, 1, "unsupported explicit relocation expression");
  fixup(a, e, type, w, a->sec[a->current].s.size, 1);
}
static uint64_t absolute(As *a, Expr e) {
  int sec = -2, minus = -2;
  uint64_t k = e.k;
  if (e.pos >= 0) {
    Symbol *s = a->sym + e.pos;
    sec = s->s.section;
    if (!s->defined || s->aliased)
      die(a, 1, "unresolved size expression");
    k += s->s.value;
  }
  if (e.neg >= 0) {
    Symbol *s = a->sym + e.neg;
    minus = s->s.section;
    if (!s->defined || s->aliased)
      die(a, 1, "unresolved size expression");
    k -= s->s.value;
  }
  if (sec != minus)
    die(a, 1, "non-absolute size expression");
  return k;
}
static uint32_t dwarf_number(As *a, char **p) {
  uint64_t n = number(a, p);
  if (n > UINT32_MAX)
    die(a, 1, "DWARF number too large");
  return (uint32_t)n;
}
static void dwarf_file(As *a, char *p) {
  space(&p);
  bool unnumbered=*p=='"';
  uint32_t n=unnumbered?0:dwarf_number(a,&p);
  space(&p);
  if (*p != '"')
    die(a, 1, "expected quoted .file path");
  char *dst = p, *path = p++;
  while (*p && *p != '"') {
    unsigned char c = (unsigned char)*p++;
    if (c == '\\') {
      c = (unsigned char)*p++;
      if (c >= '0' && c <= '7') {
        unsigned v = c - '0';
        for (int i = 1; i < 3 && *p >= '0' && *p <= '7'; ++i)
          v = 8 * v + (unsigned)(*p++ - '0');
        if (!v || v > 255)
          die(a, -1, "invalid octal escape in .file path");
        c = (unsigned char)v;
      } else if (c != '"' && c != '\\')
        die(a, 1, "unsupported escape in .file path");
    }
    *dst++ = (char)c;
  }
  if (*p != '"')
    die(a, -1, "unterminated .file path");
  ++p;
  *dst = 0;
  end(a, p);
  if(!*path) die(a,1,"empty assembler .file path");
  if(unnumbered){
    int id=symbol(a,path);
    Symbol *f=&a->sym[id];
    if(f->defined&&f->s.type!=STT_FILE)die(a,1,".file conflicts with symbol");
    f->s.bind=STB_LOCAL;f->s.type=STT_FILE;f->s.section=IAS_ELF_ABS;
    f->bound=f->defined=1;
    return;
  }
  if (!n || n > a->nfiles + 1)
    die(a, 1, "expected nonempty consecutive 1-based .file entries");
  if (n <= a->nfiles) {
    if (strcmp(a->files[n - 1].path, path))
      die(a, -1, "conflicting .file number");
    return;
  }
  EXTEND(a, files, nfiles, cfiles);
  a->files[a->nfiles++] = (struct IasDwarfFile){n, dupstr(a, path)};
}
static void dwarf_loc(As *a, char *p) {
  uint32_t file = dwarf_number(a, &p), row = dwarf_number(a, &p),
           col = dwarf_number(a, &p);
  space(&p);
  if(*p){
    if (strncmp(p, "view", 4) || !isspace((unsigned char)p[4]))
      die(a, 1, "only explicit .loc view -0 is supported");
    p += 4;
    space(&p);
    if (strncmp(p, "-0", 2))
      die(a, 1, "unsupported .loc view");
    p += 2;
  }
  end(a, p);
  if (!file || file > a->nfiles)
    die(a, -1, "unknown .loc file number");
  if (!(a->sec[a->current].s.flags & SHF_EXECINSTR))
    die(a, 1, ".loc outside executable section");
  EXTEND(a, rows, nrows, crows);
  a->rows[a->nrows++] =
      (struct IasDwarfLine){.section = (uint32_t)a->current,
                            .file = file,
                            .line = row,
                            .column = col,
                            .address = a->sec[a->current].s.size};
}
#include "ias_layout.inc"

static void assign_symbol(As *a,int id,Expr e,bool equiv) {
    Symbol *y = a->sym + id;
    if (y->defined) {
      if(equiv)die(a,-1,"symbol already defined by .equiv");
      /* Repeating an identical alias is a no-op. An unreferenced alias may be
       * reassigned; references before a reassignment would need a versioned
       * symbol model. */
      if (y->aliased && y->alias.pos == e.pos && y->alias.neg == e.neg &&
          y->alias.k == e.k)
        return;
      if (!y->referenced && y->aliased) {
        y->alias = e;
        return;
      }
      die(a, 1, "redefinition with .set");
    }
    y->alias = e;
    y->aliased = y->defined = 1;
}

static void directive(As *a, char *d, char *p) {
#define IS(x) (!strcmp(d, x))
  if (IS(".file")) {
    dwarf_file(a, p);
    return;
  }
  if (IS(".loc")) {
    dwarf_loc(a, p);
    return;
  }
  if (!strncmp(d, ".cfi_", 5)) {
    if (!(a->sec[a->current].s.flags & SHF_EXECINSTR))
      die(a, 1, "CFI outside executable section");
    /* Record only: emit_cfi replays after relaxation, when a->sec size
       holds the final offset for this site. Strings are in the line
       buffer, so copy them into the chunk allocator. */
    EXTEND(a, cfi_sites, ncfi_sites, ccfi_sites);
    a->cfi_sites[a->ncfi_sites++] = (CfiSite){
        a->current, a->sec[a->current].s.size, a->line, dupstr(a, d),
        dupstr(a, p)};
    return;
  }
  if (IS(".text") || IS(".data") || IS(".bss")) {
    end(a, p);
    selectsec(a, simple_section(a, d));
  } else if (IS(".section") || IS(".pushsection")) {
    if (IS(".pushsection")) {
      if (a->depth == 64)
        die(a, 1, "section nesting too deep");
      a->stack[a->depth++] = a->current;
    }
    section(a, p);
  } else if (IS(".popsection")) {
    end(a, p);
    if (!a->depth)
      die(a, -1, "unmatched .popsection");
    selectsec(a, a->stack[--a->depth]);
  } else if (IS(".previous")) {
    end(a, p);
    if (a->previous < 0)
      die(a, -1, "no previous section");
    selectsec(a, a->previous);
  } else if (IS(".byte"))
    emit_data(a, p, 1);
  else if (IS(".short") || IS(".2byte") || IS(".value"))
    emit_data(a, p, 2);
  else if (IS(".word"))
    /* GNU as spells a 4-byte datum .word on AArch64/RISC-V and a 2-byte one
       on x86. */
    emit_data(a, p, a->machine == EM_X86_64 ? 2 : 4);
  else if (IS(".long") || IS(".int") || IS(".4byte"))
    emit_data(a, p, 4);
  else if (IS(".quad") || IS(".8byte"))
    emit_data(a, p, 8);
  else if (IS(".ascii") || IS(".asciz") || IS(".string"))
    emit_string(a, p, !IS(".ascii"));
  else if (IS(".zero") || IS(".space") || IS(".skip")) {
    /* GNU alternative-instruction padding contains nonlinear forward
       differences. Recompute the complete layout on the rare affected
       inputs, never guess a size or patch already encoded branch offsets. */
    uint64_t n = (a->machine==EM_X86_64 && IS(".skip") &&
                  (strchr(p,'>') || strchr(p,'<') || strchr(p,'=')))
                   ? layout_count(a,&p) : absolute(a,expr(a,&p));
    uint64_t fill = 0;
    if (take(&p, ','))
      fill = absolute(a, expr(a, &p));
    if (fill > 255 || n > SIZE_MAX)
      die(a, -1, "fill out of range");
    end(a, p);
    append_data(a, NULL, (size_t)n, (unsigned)fill);
  } else if(IS(".comm")||IS(".lcomm")){
    int id=nameref(a,&p);
    expect(a,&p,',');
    uint64_t size=absolute(a,expr(a,&p)),align=1;
    while(align<16&&(align<<1)<=size)align<<=1;
    if(take(&p,','))align=absolute(a,expr(a,&p));
    end(a,p);
    if(!align||(align&(align-1))||align>(UINT64_C(1)<<30))
      die(a,1,"invalid common symbol alignment");
    Symbol *y=a->sym+id;
    bool local=IS(".lcomm")||(y->bound&&y->s.bind==STB_LOCAL);
    if(y->defined){
      if(!local&&y->s.section==IAS_ELF_COMMON){
        if(y->s.size<size)y->s.size=size;
        if(y->s.value<align)y->s.value=align;
        return;
      }
      die(a,-1,"redefined common symbol");
    }
    y->defined=y->bound=1;y->s.type=STT_OBJECT;y->s.size=size;
    if(local){
      int save=a->current;
      a->current=simple_section(a,".bss");
      Section *bss=&a->sec[a->current];
      if(bss->s.align<align)bss->s.align=align;
      append_data(a,NULL,(size_t)((0-bss->s.size)&(align-1)),0);
      y->s.section=a->current;y->s.value=bss->s.size;
      y->s.bind=STB_LOCAL;
      if(size>SIZE_MAX)die(a,1,"common symbol too large");
      append_data(a,NULL,(size_t)size,0);
      a->current=save;
    }else{
      y->s.section=IAS_ELF_COMMON;y->s.value=align;y->s.bind=STB_GLOBAL;
    }
  } else if(IS(".ident")){
    int save=a->current;
    a->current=startsec(a,".comment",SHT_PROGBITS,SHF_MERGE|SHF_STRINGS,1,1);
    if(!a->sec[a->current].s.size)
      append_data(a,NULL,1,0);
    emit_string(a,p,1);
    a->current=save;
  } else if(IS(".fill")){
    uint64_t repeat=absolute(a,expr(a,&p)),width=1,value=0;
    if(take(&p,','))width=absolute(a,expr(a,&p));
    if(take(&p,','))value=absolute(a,expr(a,&p));
    end(a,p);
    if(width>8||repeat>(UINT64_C(1)<<29)|| (width&&repeat>(UINT64_C(1)<<29)/width))
      die(a,1,"unsupported assembler .fill extent");
    if(width){
      unsigned char data[8]={0};
      little(data,(uint32_t)value,(int)width);
      if(!value)append_data(a,NULL,(size_t)(width*repeat),0);
      else for(uint64_t i=0;i<repeat;++i)
        append_data(a,data,(size_t)width,0);
    }
  } else if(IS(".error")){
    die(a,-1,"assembler .error: %s",p);
  } else if (IS(".p2align") || IS(".balign") || IS(".align"))
    align_to(a, p, IS(".p2align"));
  else if (IS(".globl") || IS(".global") || IS(".weak") || IS(".local") ||
           IS(".hidden") || IS(".internal") || IS(".protected")) {
    do {
      int id = nameref(a, &p);
      Symbol *s = a->sym + id;
      if (IS(".hidden"))
        s->s.visibility = STV_HIDDEN;
      else if (IS(".protected"))
        s->s.visibility = STV_PROTECTED;
      else if (IS(".internal"))
        s->s.visibility = STV_INTERNAL;
      else {
        int binding = IS(".weak")    ? STB_WEAK
                      : IS(".local") ? STB_LOCAL
                                     : STB_GLOBAL;
        if (!s->bound || s->s.bind != STB_WEAK)
          s->s.bind = (uint8_t)binding;
        s->bound = 1;
      }
    } while (take(&p, ','));
    end(a, p);
  } else if (IS(".type")) {
    int id = nameref(a, &p);
    expect(a, &p, ',');
    space(&p);
    if (*p == '@' || *p == '%')
      p++;
    char kind[80];
    name(a, &p, kind, sizeof kind);
    end(a, p);
    a->sym[id].s.type = !strcmp(kind, "function")     ? STT_FUNC
                        : !strcmp(kind, "object")     ? STT_OBJECT
                        : !strcmp(kind, "tls_object") ? STT_TLS
                        : !strcmp(kind, "notype")     ? STT_NOTYPE
                                                      : UINT8_MAX;
    if (a->sym[id].s.type == UINT8_MAX)
      die(a, 1, "unsupported symbol type %s", kind);
  } else if (IS(".size")) {
    int id = nameref(a, &p);
    expect(a, &p, ',');
    Expr e = expr(a, &p);
    end(a, p);
    Symbol *y = a->sym + id;
    bool ready = true;
    if (e.pos >= 0 && (!a->sym[e.pos].defined || a->sym[e.pos].aliased))
      ready = false;
    if (e.neg >= 0 && (!a->sym[e.neg].defined || a->sym[e.neg].aliased))
      ready = false;
    if (ready)
      y->s.size = absolute(a, e);
    else {
      /* Forward label or unresolved alias: evaluate once symbols settle. */
      y->size_expr = e;
      y->pending_size = 1;
    }
    a->dot_seen = 0; /* .size ranges are adjusted when a branch shrinks */
  } else if (IS(".set") || IS(".equ") || IS(".equiv")) {
    int id=nameref(a,&p);
    expect(a,&p,',');
    Expr e=expr(a,&p);
    end(a,p);
    assign_symbol(a,id,e,IS(".equiv"));
  } else if (IS(".reloc"))
    rawrel(a, p);
  else if (IS(".option")) {
    /* RISC-V emission brackets fixed .byte sequences with
       push/pop/norelax/norvc. Instruction bytes are already fixed, but the
       state still selects GNU-compatible alignment padding and ALIGN. */
    space(&p);
    if (a->machine == EM_RISCV) {
      if (!strcmp(p, "push")) {
        if (a->opt_depth == 64)
          die(a, 1, ".option stack too deep");
        a->opt_stack[a->opt_depth][0] = (unsigned char)a->opt_relax;
        a->opt_stack[a->opt_depth][1] = (unsigned char)a->opt_rvc;
        a->opt_depth++;
        return;
      }
      if (!strcmp(p, "pop")) {
        if (!a->opt_depth)
          die(a, -1, "unmatched .option pop");
        a->opt_depth--;
        a->opt_relax = a->opt_stack[a->opt_depth][0];
        a->opt_rvc = a->opt_stack[a->opt_depth][1];
        return;
      }
      if (!strcmp(p, "norelax")) { a->opt_relax = 0; return; }
      if (!strcmp(p, "relax")) { a->opt_relax = 1; return; }
      if (!strcmp(p, "norvc")) { a->opt_rvc = 0; return; }
      if (!strcmp(p, "rvc")) { a->opt_rvc = 1; return; }
      if (!strcmp(p, "pic") || !strcmp(p, "nopic"))
        return;
    }
    die(a, 1, "unsupported .option %s", p);
  }
  else if (IS(".code64"))
    end(a, p);
  else if (IS(".att_syntax")) {
    space(&p);
    if (!strcmp(p, "prefix") || !*p)
      return;
    die(a, 1, "unsupported AT&T syntax option");
  } else
    die(a, 1, "unsupported assembler directive %s", d);
#undef IS
}
/* Symbolic imm32 and label differences use a fixed four-byte field.
   Verify the encoder selected either MOV r32,imm32 (B8+rd) or the
   C7 /0 form, whose 64-bit destination sign-extends imm32. */
static int mov_absolute_immediate(As *a, char *s, AirIasX64Insn *ins) {
  const char *m;
  if (!strncmp(s, "movl", 4) && isspace((unsigned char)s[4])) m="movl";
  else if (!strncmp(s,"movq",4)&&isspace((unsigned char)s[4]))m="movq";
  else if (!strncmp(s,"mov",3)&&isspace((unsigned char)s[3]))m="mov";
  else return 0;
  char *p=s+strlen(m);
  if(!take(&p,'$'))return 0;
  char *comma=strchr(p,',');
  if(!comma)return 0;
  char replace[128];
  int n=snprintf(replace,sizeof replace,"%s $0%s",m,comma);
  if(n<0||(size_t)n>=sizeof replace||air_ias_x64_encode(replace,ins)!=1||
     ins->fixup_kind||ins->size<5)return 0;
  unsigned offset=ins->size-4;
  unsigned opcode=air_x64_legacy_prefix_count(ins);
  bool sign=false;
  if(opcode<offset&&(ins->bytes[opcode]&0xf0)==0x40){
    sign=(ins->bytes[opcode]&8)!=0;++opcode;
  }
  if(opcode>=offset)return 0;
  bool reg_imm32=!sign&&opcode+1==offset&&(ins->bytes[opcode]&0xf8)==0xb8;
  bool rm_imm32=opcode+1<offset&&ins->bytes[opcode]==0xc7&&
                !(ins->bytes[opcode+1]&0x38);
  if(!reg_imm32&&!rm_imm32)return 0;
  /* Disallow an operand-size override: that C7 carries imm16 instead. */
  for(unsigned i=0;i<opcode;++i)if(ins->bytes[i]==0x66)return 0;
  Expr e=expr(a,&p);
  space(&p);
  if(p!=comma)return 0;
  if(e.pos<0&&e.neg<0){
    uint64_t max=sign?INT32_MAX:UINT32_MAX;
    if(e.k>max&&e.k<UINT64_C(0xffffffff80000000))
      die(a,-1,"mov immediate does not fit 32 bits");
    little(ins->bytes+offset,e.k,4);return 1;
  }
  if(e.pos<0)return 0;
  fixup(a,e,sign?R_X86_64_32S:R_X86_64_32,4,
        a->sec[a->current].s.size+offset,0);
  if(e.neg>=0)a->fix[a->nf-1].absolute_only=1;
  return 1;
}
/* Exact address materialization through an imm64 relocation, including
   weak undefined symbols. The C inline verifier still checks the exact
   authored symbol/addend and ABI context separately. */
static int movabs_symbol_immediate(As *a,char *s,AirIasX64Insn *ins){
  if(strncmp(s,"movabs",6))return 0;
  char *p=s+6;
  if(*p=='q')++p;
  if(!isspace((unsigned char)*p)||!take(&p,'$'))return 0;
  char *comma=strchr(p,',');
  if(!comma)return 0;
  char replace[128];
  int n=snprintf(replace,sizeof replace,"movabs $0%s",comma);
  if(n<0||(size_t)n>=sizeof replace||air_ias_x64_encode(replace,ins)!=1||
     ins->fixup_kind||ins->size!=10||(ins->bytes[0]&0xf8)!=0x48||
     (ins->bytes[1]&0xf8)!=0xb8)return 0;
  Expr e=expr(a,&p);
  space(&p);
  if(p!=comma)return 0;
  if(e.pos<0&&e.neg<0){little(ins->bytes+2,e.k,8);return 1;}
  if(e.pos<0||e.neg>=0)return 0;
  fixup(a,e,R_X86_64_64,8,a->sec[a->current].s.size+2,0);
  return 1;
}
/* GNU push imm32 sign extends to the machine word; a local symbolic
   immediate uses the same fixed-width relocation as a symbol address. */
static int push_symbol_immediate(As *a, char *s, AirIasX64Insn *ins) {
  if (strncmp(s, "pushq", 5) || !isspace((unsigned char)s[5])) return 0;
  char *p=s+5;
  if (!take(&p, '$')) return 0;
  Expr e=expr(a,&p);
  end(a,p);
  if(e.pos<0 || e.neg>=0) return 0;
  ins->size=5; ins->bytes[0]=0x68;
  memset(ins->bytes+1,0,4);
  fixup(a,e,R_X86_64_32S,4,a->sec[a->current].s.size+1,0);
  return 1;
}
static void note_instruction(As *a, const char *s) {
  char mnem[16];
  size_t n = 0;
  while (s[n] && !isspace((unsigned char)s[n]) && n + 1 < sizeof mnem) {
    mnem[n] = s[n];
    n++;
  }
  mnem[n] = 0;
  a->note_isa |= 1; /* every parsed instruction is x86-64 baseline */
  if (strstr(s, "%xmm")) a->note_feat |= 8;
  if (strstr(s, "%ymm")) a->note_feat |= 8 | 16;
  if (strstr(s, "%zmm")) a->note_feat |= 8 | 16 | 32;
  if (mnem[0] == 'v' && mnem[1])
    a->note_isa |= strstr(s, "%zmm") ? 8 : 4;
  static const char *const x87_flags[] = {"fcomi", "fcomip", "fucomi", "fucomip", "fucompp"};
  for (size_t i = 0; i < sizeof x87_flags / sizeof *x87_flags; i++)
    if (!strncmp(mnem, x87_flags[i], strlen(x87_flags[i]))) {
      a->note_feat |= 2;
      break;
    }
  static const char *const v2[] = {"popcnt", "crc32"};
  static const char *const v3[] = {"lzcnt", "movbe"};
  for (size_t i = 0; i < sizeof v2 / sizeof *v2; i++)
    if (!strcmp(mnem, v2[i])) a->note_isa |= 2;
  for (size_t i = 0; i < sizeof v3 / sizeof *v3; i++)
    if (!strcmp(mnem, v3[i])) a->note_isa |= 4;
}
/* RV64 text emitted by AIR keeps two address-materialization instructions as
 * mnemonics because their relocation pair is expressed in assembler terms.
 * Encode them here (the instruction bytes are fixed; only the relocation
 * fields are symbolic), so the RISC path needs no full instruction parser. */
static int rv_reg(As *a, char **p) {
  space(p);
  if (**p != 'x')
    die(a, 1, "expected RV64 register xN");
  (*p)++;
  uint64_t n = number(a, p);
  if (n > 31)
    die(a, 1, "RV64 register out of range");
  return (int)n;
}
static void risc_instruction(As *a, char *s) {
  uint32_t word = 0;
  AssemblairTargetFixup fx = {0};
  char err[160] = {0};
  if (!a->target->word(s, &word, &fx, err, sizeof err))
    die(a, 1, "unsupported %s instruction: %.120s", a->target->name, s);
  unsigned char b[4];
  little(b, word, 4);
  uint64_t off = a->sec[a->current].s.size;
  if (fx.kind != ASSEMBLAIR_FIXUP_NONE) {
    char *p = fx.symbol;
    int id = nameref(a, &p);
    end(a, p);
    a->sym[id].referenced = 1;
    int elf_kind = 0;
    switch (fx.kind) {
    case ASSEMBLAIR_FIXUP_AARCH64_BRANCH26: elf_kind = R_AARCH64_JUMP26; break;
    case ASSEMBLAIR_FIXUP_AARCH64_CALL26: elf_kind = R_AARCH64_CALL26; break;
    case ASSEMBLAIR_FIXUP_AARCH64_COND19: elf_kind = R_AARCH64_CONDBR19; break;
    case ASSEMBLAIR_FIXUP_RV64_JAL21: elf_kind = R_RISCV_JAL; break;
    case ASSEMBLAIR_FIXUP_RV64_BRANCH13: elf_kind = R_RISCV_BRANCH; break;
    default: die(a, -1, "unsupported target fixup kind"); return;
    }
    fixup(a, (Expr){id, -1, (uint64_t)fx.addend, 0}, elf_kind, 4, off, 0);
    a->fix[a->nf - 1].target_fixup = (unsigned char)fx.kind;
  }
  append_code(a, b, 4);
}
static int rv_instruction(As *a, char *s) {
  if (!strstr(s, "%pcrel_hi(") && !strstr(s, "%pcrel_lo("))
    return 0;
  char *p = s;
  if (!strncmp(p, "auipc", 5) && isspace((unsigned char)p[5])) {
    p += 5;
    int rd = rv_reg(a, &p);
    expect(a, &p, ',');
    space(&p);
    if (strncmp(p, "%pcrel_hi(", 10))
      die(a, 1, "unsupported auipc operand");
    p += 10;
    Expr e = expr(a, &p);
    expect(a, &p, ')');
    end(a, p);
    uint32_t w = 0x00000017u | ((uint32_t)rd << 7);
    unsigned char b[4];
    little(b, w, 4);
    uint64_t off = a->sec[a->current].s.size;
    append_code(a, b, 4);
    fixup(a, e, R_RISCV_PCREL_HI20, 4, off, 0);
    return 1;
  }
  if (!strncmp(p, "addi", 4) && isspace((unsigned char)p[4])) {
    p += 4;
    int rd = rv_reg(a, &p);
    expect(a, &p, ',');
    int rs1 = rv_reg(a, &p);
    expect(a, &p, ',');
    space(&p);
    if (strncmp(p, "%pcrel_lo(", 10))
      die(a, 1, "unsupported addi operand");
    p += 10;
    Expr e = expr(a, &p);
    expect(a, &p, ')');
    end(a, p);
    uint32_t w = 0x00000013u | ((uint32_t)rd << 7) | ((uint32_t)rs1 << 15);
    unsigned char b[4];
    little(b, w, 4);
    uint64_t off = a->sec[a->current].s.size;
    append_code(a, b, 4);
    fixup(a, e, R_RISCV_PCREL_LO12_I, 4, off, 0);
    return 1;
  }
  return 0;
}
static void statement(As *a, char *s) {
  for (;;) {
    space(&s);
    if (!*s)
      return;
    char *e = s;
    int q = 0;
    for (; *e; e++) {
      if (q && *e == '\\' && e[1]) {
        e++;
        continue;
      }
      if (*e == '"') {
        q = !q;
        continue;
      }
      if (!q && (*e == ':' || *e=='=' || isspace((unsigned char)*e)))
        break;
    }
    if (q)
      die(a, -1, "unterminated quoted name");
    char *colon = e;
    space(&colon);
    if(*colon=='='){
      char *p=s;
      int id=nameref(a,&p);
      expect(a,&p,'=');
      Expr e=expr(a,&p);
      end(a,p);
      assign_symbol(a,id,e,false);
      return;
    }
    if (*colon == ':') {
      char *p = s;
      char n[NAMEMAX];
      int quoted = *p == '"';
      name(a, &p, n, sizeof n);
      if (!take(&p, ':'))
        die(a, -1, "invalid label");
      if (!quoted && isdigit((unsigned char)n[0])) {
        const char *e = decimal_end(n);
        if (*e)
          die(a, 1, "unsupported numeric label definition");
        numeric_name(a, n, sizeof n, e, 0);
      }
      int id = symbol(a, n);
      Symbol *y = a->sym + id;
      if (y->defined) {
        /* GAS permits a real label definition to replace a .set alias.
         * Before any reference to the alias, no previous binding survives. */
        if (!y->aliased)
          die(a, -1, "redefined symbol: %.100s", n);
        if (y->referenced)
          die(a, 1, "label replaces an already-referenced alias: %.100s", n);
        y->aliased = 0;
      }
      y->defined = 1;
      y->s.section = a->current;
      y->s.value = a->sec[a->current].s.size;
      s = p;
      continue;
    }
    if (*s == '.') {
      char *p = e;
      if (*p)
        *p++ = 0;
      directive(a, s, p);
      return;
    }
    a->target->instruction(a, s);
    return;
  }
}
static void rv_text_instruction(As *a, char *s) {
  if (!rv_instruction(a, s))
    risc_instruction(a, s);
}
static void x64_instruction(As *a, char *s) {
  bool force_near=false;
  if(!strncmp(s,"{disp32}",8)&&isspace((unsigned char)s[8])){
    s+=8;space(&s);force_near=true;
    char name[16];size_t n=0;
    while(s[n]&&!isspace((unsigned char)s[n])&&n+1<sizeof name)++n;
    memcpy(name,s,n);name[n]=0;
    if(!air_x64_direct_branch_has_near(name))
      die(a,1,"{disp32} only supported on direct near branches");
  }
  if((a->flags&AIR_IAS_RAW_DEBUG)&&(a->sec[a->current].s.flags&SHF_EXECINSTR)){
    EXTEND(a,rows,nrows,crows);
    a->rows[a->nrows++]=(struct IasDwarfLine){.section=(uint32_t)a->current,
      .file=0,.line=a->line,.column=0,.address=a->sec[a->current].s.size};
  }
  /* Standalone prefixes also occur across semicolons in GNU inline asm. */
  while (!strncmp(s, "lock", 4) && (!s[4] || isspace((unsigned char)s[4])) &&
         !strstr(s,"%fs:") && !strstr(s,"%gs:") &&
         !strstr(s,"fs ") && !strstr(s,"gs ") && !strstr(s,"fs\t") && !strstr(s,"gs\t")) {
    unsigned char b = 0xf0;
    append_code(a, &b, 1);
    s += 4;
    space(&s);
    if (!*s)
      return;
  }
  AirIasX64Insn ins = {0};
  int k = air_ias_x64_encode(s, &ins);
  if (k != 1 && (mov_absolute_immediate(a, s, &ins) || movabs_symbol_immediate(a,s,&ins) || push_symbol_immediate(a, s, &ins)))
    k = 1;
  if (k != 1)
    die(a, k ? -1 : 1, "%s instruction: %.120s",
        k ? "invalid" : "unsupported", s);
  if(force_near&&ins.fixup_kind!=AIR_X64_PLT32)
    die(a,1,"{disp32} requires a direct symbolic branch");
  note_instruction(a, s);
  if (!ins.size || ins.size > sizeof ins.bytes)
    die(a, -1, "invalid encoder instruction length");
  if (ins.fixup_kind) {
    char *p = ins.symbol;
    /* Dot in an instruction means the instruction's site, before its
     * encoded bytes, represented as section-relative just like dot data. */
    int dot = !strcmp(p, ".");
    int id = dot ? secbase(a) : nameref(a, &p);
    if (!dot)
      end(a, p);
    a->sym[id].referenced = 1;
    uint64_t addend = (uint64_t)ins.addend;
    if (dot)
      addend += a->sec[a->current].s.size;
    int width = 4;
    int elf_kind;
    switch (ins.fixup_kind) {
    case AIR_X64_PC32: elf_kind=R_X86_64_PC32; break;
    case AIR_X64_PLT32: elf_kind=R_X86_64_PLT32; break;
    case AIR_X64_GOTPCREL: elf_kind=R_X86_64_GOTPCREL; break;
    case AIR_X64_ABS32S: elf_kind=R_X86_64_32S; break;
    case AIR_X64_ABS32: elf_kind=R_X86_64_32; break;
    case AIR_X64_ABS64: elf_kind=R_X86_64_64; width=8; break;
    case AIR_X64_TPOFF32:
      elf_kind=R_X86_64_TPOFF32;
      if (a->sym[id].s.type!=STT_NOTYPE && a->sym[id].s.type!=STT_TLS)
        die(a,-1,"TLS relocation to non-TLS symbol");
      a->sym[id].s.type=STT_TLS;
      break;
    default: die(a, -1, "invalid encoder fixup kind"); return;
    }
    if (ins.reloc_offset > ins.size ||
        (unsigned)width > ins.size - ins.reloc_offset)
      die(a, -1, "invalid encoder fixup");
    fixup(a, (Expr){id, -1, addend, 0}, elf_kind, width,
          a->sec[a->current].s.size + ins.reloc_offset, 0);
    a->fix[a->nf-1].force_near=force_near;
  }
  append_code(a, ins.bytes, ins.size);
}
/* Compiler-generated functions are mostly short .byte runs. Decode that
 * exact grammar in one pass into a small block; reject to the ordinary
 * expression parser without side effects on any other spelling. */
static int nibble(unsigned char c) {
  if (c >= '0' && c <= '9')
    return c - '0';
  if (c >= 'a' && c <= 'f')
    return c - 'a' + 10;
  if (c >= 'A' && c <= 'F')
    return c - 'A' + 10;
  return -1;
}
static int byte_line(As *a, char *p) {
  if (strncmp(p, "\t.byte ", 7))
    return 0;
  p += 7;
  unsigned char block[64];
  size_t n = 0;
  for (;;) {
    if (n == sizeof block || p[0] != '0' || p[1] != 'x')
      return 0;
    int hi = nibble((unsigned char)p[2]);
    if (hi < 0)
      return 0;
    int lo = nibble((unsigned char)p[3]);
    if (lo < 0)
      return 0;
    block[n++] = (unsigned char)((hi << 4) | lo);
    p += 4;
    if (*p != ',')
      break;
    ++p;
  }
  space(&p);
  if (*p)
    return 0;
  append_data(a, block, n, 0);
  return 1;
}
#include "ias_macro.inc"

static void line(As *a, char *s) {
  char *start = s;
  int q = 0;
  int at_start = 1;
  for (;; s++) {
    int c = *s;
    if (q && c == '\\' && s[1]) {
      s++;
      continue;
    }
    if (c == '"')
      q = !q;
    /* On AArch64, '#' prefixes immediates (#0, #16); only '//' or a leading
       '#' (such as preprocessor markers) starts a comment. */
    int comment = !q && ((c == '/' && s[1] == '/') ||
                         (c == '#' && (a->machine != EM_AARCH64 || at_start)));
    if (!c || comment || (!q && c == ';')) {
      if (!c && q)
        die(a, -1, "unterminated quoted string");
      *s = 0;
      char *e = s;
      while (e > start && isspace((unsigned char)e[-1]))
        *--e = 0;
      macro_statement(a, start);
      if (a->dot_seen) {
        /* '.' was folded into a stored value; moving bytes would make it
           stale. Relaxation is skipped for this input. */
        a->no_relax = 1;
        a->dot_seen = 0;
      }
      if (c != ';')
        return;
      start = s + 1;
      at_start = 1;
      continue;
    }
    if (!isspace((unsigned char)c))
      at_start = 0;
  }
}
static int temporary_symbol(const Symbol *s) {
  return s->s.name[0] == '\001' ||
         (s->s.bind == STB_LOCAL && !strncmp(s->s.name, ".L", 2));
}
static void resolve_alias(As *a, int id, unsigned hops) {
  Symbol *s = a->sym + id;
  if (!s->aliased)
    return;
  if (s->resolving || hops > 256)
    die(a, 1, "cyclic or excessive symbol alias chain");
  s->resolving = 1;
  Expr e = s->alias;
  if (e.pos >= 0)
    resolve_alias(a, e.pos, hops + 1);
  if (e.neg >= 0)
    resolve_alias(a, e.neg, hops + 1);
  if (e.pos >= 0 && e.neg < 0) {
    Symbol *src = a->sym + e.pos;
    if (!src->defined) {
      /* A plain ELF symbol alias cannot encode an undefined target.
       * GAS drops unreferenced aliases entirely, retaining only the target.
       * A referenced alias redirects its uses to the target. */
      if (temporary_symbol(src) || (src->bound && src->s.bind == STB_LOCAL))
        die(a, 1, "alias to undefined symbol: %s", src->s.name);
      src->needed = 1;
      if (s->referenced) {
        s->alias_of = e.pos;
        s->alias_add = e.k;
        s->defined = 0; /* no ELF definition of its own */
      } else
        s->discarded_alias = 1;
      s->aliased = s->resolving = 0;
      return;
    }
    s->s.section = src->s.section;
    s->s.value = src->s.value + e.k;
    if (s->s.type == STT_NOTYPE)
      s->s.type = src->s.type;
    if (!s->s.size)
      s->s.size = src->s.size;
  } else {
    s->s.section = -2;
    s->s.value = absolute(a, e);
  }
  s->aliased = s->resolving = 0;
}
static void store_local(As *a, Fix *f, uint64_t v, int signed_pcrel) {
  if (signed_pcrel && f->size == 4 && v > INT32_MAX &&
      v < UINT64_C(0xffffffff80000000))
    die(a, -1, "PC-relative displacement out of range");
  little((unsigned char *)a->sec[f->sec].s.data + f->off, v, f->size);
}
/* The standalone inline-measurement input omits compiler-owned literal
 * data. Its non-executable side-section offsets do not affect measured code.
 * The final TU input defines these symbols and must resolve them normally. */
static int deferred_measurement_literal(const As *a, const Fix *f, int type,
                                        const Symbol *plus,
                                        const Symbol *minus) {
  if (!(a->flags & AIR_IAS_MEASURE_SIDE_DATA) || !f->pushed_side ||
      f->explicit_reloc || type != R_X86_64_PC32 || f->size != 4 || !minus ||
      minus->s.section != f->sec || plus->bound)
    return 0;
  const char prefix[] = ".Lc23_string.";
  if (strncmp(plus->s.name, prefix, sizeof prefix - 1))
    return 0;
  const char *suffix = plus->s.name + sizeof prefix - 1;
  return *suffix && !*decimal_end(suffix);
}
static int section_has_rv_align(const As *a, int sec) {
  if (a->machine != EM_RISCV)
    return 0;
  for (size_t i = 0; i < a->nf; i++)
    if (a->fix[i].sec == sec && a->fix[i].type == R_RISCV_ALIGN)
      return 1;
  return 0;
}
static size_t resolve_fixes(As *a) {
  size_t nr = 0;
  for (size_t i = 0; i < a->nf; i++) {
    Fix *f = a->fix + i;
    a->line = f->line;
    if (f->off > a->sec[f->sec].s.size ||
        (uint64_t)f->size > a->sec[f->sec].s.size - f->off)
      die(a, -1, "relocation exceeds section");
    Expr e = f->ex;
    /* Undefined .set aliases resolve to their target, as in GAS. */
    if (e.pos >= 0) {
      Symbol *t = a->sym + e.pos;
      while (t->alias_of >= 0) { e.k += t->alias_add; t = a->sym + t->alias_of; }
      e.pos = (int)(t - a->sym);
    }
    if (e.neg >= 0) {
      Symbol *t = a->sym + e.neg;
      while (t->alias_of >= 0) { e.k -= t->alias_add; t = a->sym + t->alias_of; }
      e.neg = (int)(t - a->sym);
    }
    uint64_t k = e.k;
    int ty = f->type;
    Symbol *plus = e.pos < 0 ? NULL : a->sym + e.pos,
           *minus = e.neg < 0 ? NULL : a->sym + e.neg;
    if (f->absolute_only &&
        (!minus || !plus || !plus->defined || !minus->defined ||
         plus->s.section != minus->s.section))
      die(a, 1, "mov label difference is not an absolute same-section value");
    if (minus) {
      if (!minus->defined)
        die(a, -1, "undefined subtracted label %s", minus->s.name);
      if (plus && plus->defined && plus->s.section == minus->s.section) {
        store_local(a, f, k + plus->s.value - minus->s.value, 0);
        continue;
      }
      if (a->machine == EM_RISCV && plus && minus->s.section != -2) {
        /* RISC-V expresses a cross-symbol difference as an add/subtract
           pair; there is no single PC-relative reloc that names two
           symbols. GNU as uses ADD<width> on the positive symbol with the
           expression addend, and SUB<width> on the negative one. */
        int add, sub;
        switch (f->size) {
        case 1: add = R_RISCV_ADD8; sub = R_RISCV_SUB8; break;
        case 2: add = R_RISCV_ADD16; sub = R_RISCV_SUB16; break;
        case 4: add = R_RISCV_ADD32; sub = R_RISCV_SUB32; break;
        case 8: add = R_RISCV_ADD64; sub = R_RISCV_SUB64; break;
        default: die(a, -1, "unsupported difference width"); return 0;
        }
        a->sym[e.pos].needed = 1;
        a->sym[e.neg].needed = 1;
        a->rels[nr++] = (struct IasElfReloc){.section = (uint32_t)f->sec,
                                             .symbol = (uint32_t)e.pos,
                                             .type = (uint32_t)add,
                                             .offset = f->off,
                                             .addend = (int64_t)k,
                                             .width = (uint8_t)f->size};
        a->rels[nr++] = (struct IasElfReloc){.section = (uint32_t)f->sec,
                                             .symbol = (uint32_t)e.neg,
                                             .type = (uint32_t)sub,
                                             .offset = f->off,
                                             .addend = 0,
                                             .width = (uint8_t)f->size};
        continue;
      }
      if (minus->s.section == -2)
        k -= minus->s.value;
      else if (plus && minus->s.section == f->sec) {
        if (a->machine == EM_AARCH64)
          ty = f->size == 8   ? R_AARCH64_PREL64
               : f->size == 4 ? R_AARCH64_PREL32
               : f->size == 2 ? R_AARCH64_PREL16
                              : 0;
        else
          ty = f->size == 8   ? R_X86_64_PC64
               : f->size == 4 ? R_X86_64_PC32
               : f->size == 2 ? R_X86_64_PC16
                              : R_X86_64_PC8;
        if (!ty)
          die(a, 1, "unsupported difference width");
        k += f->off - minus->s.value;
      } else
        die(a, 1, "unsupported cross-section difference");
    }
    if (!plus) {
      store_local(a, f, k, 0);
      continue;
    }
    if (!f->explicit_reloc && plus->s.section == IAS_ELF_ABS &&
        (ty == width_type(a, f->size) || (a->machine == EM_X86_64 && ty == R_X86_64_32S && f->size == 4))) {
      /* A forward .set used in a memory displacement reserves disp32. */
      uint64_t value = k + plus->s.value;
      if (a->machine == EM_X86_64 && ty == R_X86_64_32S && value > INT32_MAX &&
          value < UINT64_C(0xffffffff80000000))
        die(a, -1, "absolute signed displacement does not fit 32 bits");
      store_local(a, f, value, 0);
      continue;
    }
    if (!f->explicit_reloc && f->target_fixup && plus->defined &&
        plus->s.section == f->sec && plus->s.bind == STB_LOCAL &&
        !(a->machine == EM_RISCV && a->opt_relax &&
          section_has_rv_align(a, f->sec))) {
      int64_t delta = (int64_t)(k + plus->s.value - f->off);
      char err[160] = {0};
      bool ok = a->target->apply &&
          a->target->apply((uint8_t *)a->sec[f->sec].s.data + f->off, 4, delta,
                           (AssemblairTargetFixupKind)f->target_fixup, err, sizeof err);
      if (!ok)
        die(a, -1, "%s", err[0] ? err : "branch target out of range");
      continue;
    }
    if (a->machine == EM_X86_64 && !f->explicit_reloc && plus->s.section == f->sec &&
        plus->s.bind == STB_LOCAL &&
        (ty == R_X86_64_PC32 || ty == R_X86_64_PLT32)) {
      store_local(a, f, k + plus->s.value - f->off, 1);
      continue;
    }
    if (!plus->defined &&
        (temporary_symbol(plus) ||
         (plus->bound && plus->s.bind == STB_LOCAL)) &&
        !deferred_measurement_literal(a, f, ty, plus, minus))
      die(a, -1, "undefined local symbol: %s",
          plus->s.name[0] == '\001' ? "<numeric label>" : plus->s.name);
    /* ELF keeps external/global target identity for interposition. A local
     * definition is private to the object, so relocate against its section
     * base plus the exact symbol value. GNU as does this for temporary labels
     * and for absolute data relocations; TLS symbols keep their identity
     * because the linker derives the thread-pointer offset from them. */
    /* Local cross-section branch targets cannot require PLT interposition.
       GAS -L still uses section-relative PC32 relocations while retaining
       the named local symbols for independent placement verification. */
    if(a->machine==EM_X86_64 && !f->explicit_reloc && plus->defined &&
       plus->s.section>=0 && plus->s.bind==STB_LOCAL && ty==R_X86_64_PLT32)
      ty=R_X86_64_PC32;
    int reloc_sym = e.pos;
    /* Relocation numbers are per machine: R_RISCV_64 == R_X86_64_PC32 == 2,
       so every test below must be scoped to the selected target. */
    bool absolute_reloc =
        a->machine == EM_AARCH64
            ? (ty == R_AARCH64_ABS64 || ty == R_AARCH64_ABS32 || ty == R_AARCH64_ABS16)
        : a->machine == EM_RISCV
            ? (ty == R_RISCV_64 || ty == R_RISCV_32)
            : (ty == R_X86_64_64 || ty == R_X86_64_32 || ty == R_X86_64_32S);
    bool keep_symbol = a->machine == EM_RISCV ||
        (a->machine == EM_AARCH64 && plus->s.type == STT_FUNC);
    /* RISC-V GNU as keeps the local symbol itself in relocations (including
       .L and numeric labels). AArch64 keeps only function symbols; other
       locals are folded into the section symbol plus addend. */
    if ((!(a->flags & AIR_IAS_KEEP_LOCALS) || plus->s.name[0] == '\001' ||
         (a->machine==EM_X86_64 && ty==R_X86_64_PC32 && !f->explicit_reloc)) && plus->s.section >= 0 &&
        plus->s.bind == STB_LOCAL && plus->s.type != STT_SECTION &&
        !(a->sec[plus->s.section].s.flags & SHF_TLS) && !keep_symbol &&
        (temporary_symbol(plus) || absolute_reloc)) {
      k += plus->s.value;
      a->current = plus->s.section;
      reloc_sym = secbase(a);
    }
    a->sym[reloc_sym].needed = 1;
    a->rels[nr++] = (struct IasElfReloc){.section = (uint32_t)f->sec,
                                         .symbol = (uint32_t)reloc_sym,
                                         .type = (uint32_t)ty,
                                         .offset = f->off,
                                         .addend = (int64_t)k,
                                         .width = (uint8_t)f->size};
  }
  return nr;
}
/* Emit unwind data only when requested. An FDE start-address relocation
 * must reference the code section even for anonymous/numeric procedures. */
static void emit_cfi(As *a) {
  if (!a->ncfi_sites)
    return;
  if (!a->cfi) {
    a->cfi = ias_cfi_new();
    if (!a->cfi)
      die(a, -1, "out of memory");
    ias_cfi_set_target(a->cfi, a->machine);
  }
  /* Replay in source order at the offsets relaxation settled on. Report
     errors against the recorded directive line, not the emission point. */
  unsigned saved_line = a->line;
  for (size_t i = 0; i < a->ncfi_sites; i++) {
    const CfiSite *site = a->cfi_sites + i;
    a->line = site->line;
    const char *why = NULL;
    int rc = ias_cfi_apply(a->cfi, site->directive, site->args,
                           (uint32_t)site->sec, site->off, &why);
    if (rc)
      die(a, rc > 0 ? 1 : -1, "%s: %s", site->directive,
          why ? why : "CFI directive rejected");
  }
  a->line = saved_line;
  const unsigned char *bytes = NULL;
  size_t len = 0, nr = 0;
  const struct IasCfiReloc *rel = NULL;
  const char *why = NULL;
  int rc = ias_cfi_finish(a->cfi, &bytes, &len, &rel, &nr, &why);
  if (rc)
    die(a, rc > 0 ? 1 : -1, "%s", why ? why : "cannot finish unwind data");
  if (!len)
    return;
  size_t before = a->ns;
  int eh = startsec(a, ".eh_frame", SHT_PROGBITS, SHF_ALLOC, 0, 1);
  if (before == a->ns)
    die(a, 1,
        "mixing manually authored and generated .eh_frame is unsupported");
  a->sec[eh].s.align = 8;
  a->current = eh;
  append(a, bytes, len, 0);
  for (size_t i = 0; i < nr; i++) {
    if (rel[i].code_section >= before || rel[i].offset > len ||
        len - rel[i].offset < 4)
      die(a, -1, "invalid unwind relocation");
    a->current = (int)rel[i].code_section;
    int sym = secbase(a);
    a->current = eh;
    fixup(a, (Expr){sym, -1, (uint64_t)(int64_t)rel[i].addend, 0}, (int)rel[i].type, 4,
          rel[i].offset, 1);
  }
}
static void emit_debug(As *a) {
  if (!a->nrows)
    return;
  size_t before = a->ns;
  a->debug_secs = resize(a, NULL, before, sizeof *a->debug_secs);
  for (size_t i = 0; i < before; i++)
    a->debug_secs[i] = (struct IasDwarfSection){(uint32_t)i, a->sec[i].s.size};
  size_t nfuncs = 0;
  for (size_t i = 0; i < a->ny; i++) {
    const Symbol *s = a->sym + i;
    if (s->defined && !s->discarded_alias && s->s.type == STT_FUNC &&
        s->s.section >= 0 && (size_t)s->s.section < before && s->s.size > 0 &&
        (a->sec[s->s.section].s.flags & SHF_EXECINSTR) &&
        s->s.name && *s->s.name && s->s.name[0] != '.' && s->s.name[0] != '\001')
      nfuncs++;
  }
  struct IasDwarfFunc *funcs = nfuncs ? resize(a, NULL, nfuncs, sizeof *funcs) : NULL;
  size_t fi = 0;
  for (size_t i = 0; i < a->ny; i++) {
    const Symbol *s = a->sym + i;
    if (s->defined && !s->discarded_alias && s->s.type == STT_FUNC &&
        s->s.section >= 0 && (size_t)s->s.section < before && s->s.size > 0 &&
        (a->sec[s->s.section].s.flags & SHF_EXECINSTR) &&
        s->s.name && *s->s.name && s->s.name[0] != '.' && s->s.name[0] != '\001') {
      funcs[fi++] = (struct IasDwarfFunc){
          .name = s->s.name,
          .section = (uint32_t)s->s.section,
          .external = s->s.bind != STB_LOCAL,
          .address = s->s.value,
          .size = s->s.size,
      };
    }
  }
  char why[256] = {0};
  int rc = ias_dwarf_lines_with_funcs(a->files, a->nfiles, a->rows, a->nrows,
                                      a->debug_secs, before, funcs, fi,
                                      &a->debug, why, sizeof why);
  free(funcs);
  if (rc)
    die(a, -1, "%s", *why ? why : "cannot emit DWARF line table");
  int ids[IAS_DWARF_NPARTS];
  for (unsigned j = 0; j < IAS_DWARF_NPARTS; j++) {
    const struct IasDwarfBlob *b = a->debug.parts + j;
    ids[j] = -1;
    if (!b->size)
      continue;
    size_t old = a->ns;
    ids[j] = startsec(a, ias_dwarf_names[j], SHT_PROGBITS, 0, 0, 1);
    if (old == a->ns)
      die(a, 1, "mixed manual and generated debug section: %s",
          ias_dwarf_names[j]);
    a->current = ids[j];
    append(a, b->data, b->size, 0);
  }
  for (size_t i = 0; i < a->debug.nrelocs; i++) {
    const struct IasDwarfReloc *r = a->debug.relocs + i;
    if (r->from >= IAS_DWARF_NPARTS || ids[r->from] < 0 ||
        (r->width != 4 && r->width != 8) ||
        (r->to_debug ? (r->section >= IAS_DWARF_NPARTS || ids[r->section] < 0)
                     : (r->section >= before)))
      die(a, -1, "invalid DWARF relocation target");
    const struct IasDwarfBlob *b = a->debug.parts + r->from;
    if (r->site > b->size || b->size - r->site < r->width)
      die(a, -1, "invalid DWARF relocation offset");
    a->current = r->to_debug ? ids[r->section] : (int)r->section;
    int sym = secbase(a);
    a->current = ids[r->from];
    int ty;
    if (a->machine == EM_AARCH64)
      ty = r->width == 8 ? R_AARCH64_ABS64 : R_AARCH64_ABS32;
    else if (a->machine == EM_RISCV)
      ty = r->width == 8 ? R_RISCV_64 : R_RISCV_32;
    else
      ty = r->width == 8 ? R_X86_64_64 : R_X86_64_32;
    fixup(a, (Expr){sym, -1, r->addend, 0}, ty, (int)r->width, r->site, 1);
  }
}
/* GNU as relaxes a branch to a defined local label to the short form once
 * the final distance is known. IAS emits the near form in a single pass, so
 * settle the same choice here: shrink the encoded instruction and move
 * everything after it. All recorded offsets -- symbols, fixups, line
 * rows, CFI sites, alignments -- are adjusted together. */
static int short_branch(As *a, const Fix *f, int *shrink, int64_t *delta,
                        int64_t *final_target) {
  Symbol *plus = f->ex.pos < 0 ? NULL : a->sym + f->ex.pos;
  if (!plus || !plus->defined || f->ex.neg >= 0 || f->size != 4 ||
      f->explicit_reloc || f->force_near ||
      (f->type != R_X86_64_PC32 && f->type != R_X86_64_PLT32))
    return 0;
  Section *s = a->sec + f->sec;
  if (!(s->s.flags & SHF_EXECINSTR) || plus->s.section != f->sec ||
      plus->s.bind != STB_LOCAL)
    return 0;
  if (f->off < 1 || f->off + 4 > s->s.size)
    return 0;
  const unsigned char *p = s->s.data;
  int64_t target = (int64_t)plus->s.value + (int64_t)f->ex.k + 4;
  uint64_t end = f->off + 4;
  if (f->off >= 2 && p[f->off - 2] == 0x0f && (p[f->off - 1] & 0xf0) == 0x80) {
    /* A forward target moves with this shrink; compute its final address. */
    if (target >= (int64_t)end)
      target -= 4;
    int64_t d = target - (int64_t)f->off;
    if (d < INT8_MIN || d > INT8_MAX)
      return 0;
    *shrink = 4;
    *delta = d;
    *final_target = target;
    return 1;
  }
  if (p[f->off - 1] == 0xe9) {
    if (target >= (int64_t)end)
      target -= 3;
    int64_t d = target - (int64_t)(f->off + 1);
    if (d < INT8_MIN || d > INT8_MAX)
      return 0;
    *shrink = 3;
    *delta = d;
    *final_target = target;
    return 2;
  }
  return 0;
}
/* Drop [from, to) from one section and move every recorded offset after it
 * by the same amount. Symbols, fixups, line rows and pending alignment sites
 * are the complete set of offset owners at this stage. */
static void drop_range(As *a, int sec, uint64_t from, uint64_t to) {
  Section *s = a->sec + sec;
  uint64_t remove = to - from;
  unsigned char *p = (unsigned char *)s->s.data;
  memmove(p + from, p + to, (size_t)(s->s.size - to));
  s->s.size -= remove;
  for (size_t i = 0; i < a->ny; i++) {
    Symbol *y = a->sym + i;
    if (!y->defined || y->s.section != sec)
      continue;
    if (y->s.value >= to)
      y->s.value -= remove;
    else if (y->s.size && y->s.value + y->s.size > from)
      y->s.size -= remove; /* a .size range spanning the removed bytes */
  }
  for (size_t i = 0; i < a->nf; i++) {
    if (a->fix[i].sec == sec && a->fix[i].off >= to)
      a->fix[i].off -= remove;
    if (a->fix[i].dot && a->fix[i].dot_off >= to) {
      a->fix[i].dot_off -= remove;
      /* k contains dot * dot_off; the dot term follows the moved location. */
      a->fix[i].ex.k -= (uint64_t)(a->fix[i].dot * (int64_t)remove);
    }
  }
  for (size_t i = 0; i < a->nrows; i++)
    if (a->rows[i].section == (uint32_t)sec && a->rows[i].address >= to)
      a->rows[i].address -= remove;
  for (size_t i = 0; i < a->ncfi_sites; i++)
    if (a->cfi_sites[i].sec == sec && a->cfi_sites[i].off >= to)
      a->cfi_sites[i].off -= remove;
  for (size_t i = 0; i < a->naligns; i++)
    if (a->aligns[i].sec == sec && a->aligns[i].start >= to)
      a->aligns[i].start -= remove;
  /* Short branches are already final bytes: keep their displacement in
     step with a later shrink of either the site or the target. */
  unsigned char *q = (unsigned char *)s->s.data;
  for (size_t i = 0; i < a->nshorts; i++) {
    if (a->shorts[i].sec != sec)
      continue;
    if (a->shorts[i].rel8 >= to)
      a->shorts[i].rel8 -= remove;
    if (a->shorts[i].target >= to)
      a->shorts[i].target -= remove;
    if (a->shorts[i].rel8 < s->s.size)
      q[a->shorts[i].rel8] =
          (unsigned char)(int8_t)((int64_t)a->shorts[i].target -
                                 (int64_t)(a->shorts[i].rel8 + 1));
  }
}
static int relax_one(As *a, size_t index) {
  Fix *f = a->fix + index;
  int shrink = 0;
  int64_t delta = 0, target = 0;
  int kind = short_branch(a, f, &shrink, &delta, &target);
  if (!kind)
    return 0;
  uint64_t start = kind == 1 ? f->off - 2 : f->off - 1, end = f->off + 4;
  /* An alignment between the branch and its target makes the distance
     depend on the absolute placement: the frontend measures inline asm in a
     different context than the final assembly. Leave those branches near. */
  uint64_t lo = (uint64_t)target < start ? (uint64_t)target : start;
  uint64_t hi = (uint64_t)target < start ? start : (uint64_t)target;
  for (size_t i = 0; i < a->naligns; i++)
    if (a->aligns[i].sec == f->sec && a->aligns[i].start > lo &&
        a->aligns[i].start < hi)
      return 0;
  for (size_t i = 0; i < a->nf; i++)
    if (i != index && a->fix[i].sec == f->sec && a->fix[i].off > start &&
        a->fix[i].off < end)
      return 0;
  /* CFI sites do not block: they are replayed at post-relaxation offsets
     (drop_range remaps them), unlike the writer's formerly eager rows. */
  for (size_t i = 0; i < a->nrows; i++)
    if (a->rows[i].section == (uint32_t)f->sec && a->rows[i].address > start &&
        a->rows[i].address < end)
      return 0;
  Section *s = a->sec + f->sec;
  unsigned char *p = (unsigned char *)s->s.data;
  p[start] = kind == 1 ? (unsigned char)(0x70 | (p[f->off - 1] & 0x0f)) : 0xeb;
  p[start + 1] = (unsigned char)(int8_t)delta;
  drop_range(a, f->sec, start + 2, end);
  /* The target is final now (drop_range moved it if it was forward). */
  Symbol *plus = a->sym + f->ex.pos;
  EXTEND(a, shorts, nshorts, cshorts);
  a->shorts[a->nshorts++] =
      (ShortBranch){f->sec, start + 1,
                    (uint64_t)((int64_t)plus->s.value + (int64_t)f->ex.k + 4)};
  memmove(a->fix + index, a->fix + index + 1,
          (a->nf - index - 1) * sizeof *a->fix);
  a->nf--;
  return 1;
}
static void relax_branches(As *a) {
  if (a->machine != EM_X86_64 || a->no_relax || (a->flags & AIR_IAS_FIXED_BRANCHES))
    return;
  /* A C-generated raw span uses the same fixed-width near encodings
     as its measured block. Its surrounding machine bytes already contain
     final displacements. Never shorten text branches anywhere in that TU.
     Raw assembly without these reserved markers retains relaxation. */
  if (a->nproofs) return;
  for (size_t i=0;i<a->ny;++i)
    if (!strncmp(a->sym[i].s.name,".Lair_c23_asm_span_",19)) return;
  int changed;
  do {
    changed = 0;
    for (size_t i = a->nf; i-- > 0;)
      changed |= relax_one(a, i);
  } while (changed);
}
/* Relaxation shrinks code, so padding written for the old offsets can become
 * longer than the alignment requires. Trim the excess tail (never grow: a
 * shortfall still satisfies the alignment and is left for the next site). */
static void repair_alignments(As *a) {
  /* Only x86 branches shrink; target padding is exact and never needs repair. */
  if (a->machine != EM_X86_64)
    return;
  for (size_t i = 0; i < a->naligns; i++) {
    AlignSite *t = a->aligns + i;
    uint64_t desired = (0 - t->start) & (t->align - 1);
    if (!t->pad || desired >= t->pad)
      continue;
    uint64_t from = t->start + desired, to = t->start + t->pad;
    Section *s = a->sec + t->sec;
    if (!(s->s.flags & SHF_EXECINSTR) || to > s->s.size)
      continue;
    int blocked = 0;
    for (size_t j = 0; j < a->nf && !blocked; j++)
      blocked = a->fix[j].sec == t->sec && a->fix[j].off > from && a->fix[j].off < to;
    /* CFI sites inside the trimmed tail are remapped by drop_range like
       any other recorded offset; only a site strictly inside (from, to)
       would be stranded, and directives sit on instruction boundaries. */
    for (size_t j = 0; j < a->nrows && !blocked; j++)
      blocked = a->rows[j].section == (uint32_t)t->sec &&
                a->rows[j].address > from && a->rows[j].address < to;
    if (blocked)
      continue;
    if (t->explicit_fill)
      memset((unsigned char *)s->s.data + t->start, t->fill, (size_t)desired);
    else
      write_nops((unsigned char *)s->s.data + t->start, desired, t->code);
    drop_range(a, t->sec, from, to);
    t->pad = desired;
  }
}
/* GNU as publishes the ISA levels and register classes touched by parsed
 * instructions in an allocated property note. AIRcc emits one with the same
 * shape so its objects describe themselves the same way. */
static void emit_note(As *a) {
  if (a->machine != EM_X86_64)
    return; /* the property note describes x86 ISA/feature levels */
  for (size_t i = 0; i < a->ns; i++)
    if (!strcmp(a->sec[i].s.name, ".note.gnu.property") && a->sec[i].s.size)
      return;
  int id = startsec(a, ".note.gnu.property", SHT_NOTE, SHF_ALLOC, 0, 0);
  a->sec[id].s.align = 8;
  a->current = id;
  unsigned char b[48] = {0};
  memcpy(b, "\004\0\0\0\040\0\0\0\005\0\0\0GNU\0", 16);
  little(b + 16, UINT64_C(0xc0010002), 4); /* GNU_PROPERTY_X86_ISA_1_USED */
  little(b + 20, 4, 4);
  little(b + 24, a->note_isa, 4);
  little(b + 32, UINT64_C(0xc0010001), 4); /* GNU_PROPERTY_X86_FEATURE_2_USED */
  little(b + 36, 4, 4);
  little(b + 40, a->note_feat | 1, 4); /* the x86 feature is always present */
  append_data(a, b, sizeof b, 0);
}
/* GNU as writes the architecture string selected by -march into
   .riscv.attributes. AIR's RV64 target is the rv64gc/LP64D profile it passes
   to the external assembler, so publish the same extension set. */
static void emit_riscv_attributes(As *a) {
  static const char arch[] =
      "rv64i2p1_m2p0_a2p1_f2p2_d2p2_c2p0_zicsr2p0_zifencei2p0_zmmul1p0_"
      "zaamo1p0_zalrsc1p0_zca1p0_zcd1p0";
  size_t alen = strlen(arch);
  uint32_t sub = (uint32_t)(5 + 1 + alen + 1);
  uint32_t total = 10 + sub;
  unsigned char b[16];
  b[0] = 'A';
  little(b + 1, total, 4);
  append_data(a, b, 5, 0);
  append_data(a, (const unsigned char *)"riscv", 5, 0);
  append_data(a, (const unsigned char *)"", 1, 0);
  b[0] = 1;
  little(b + 1, sub, 4);
  append_data(a, b, 5, 0);
  b[0] = 5; /* Tag_RISCV_arch */
  append_data(a, b, 1, 0);
  append_data(a, (const unsigned char *)arch, alen, 0);
  append_data(a, (const unsigned char *)"", 1, 0);
}
/* GNU as pads the end of an RV64 executable section out to its alignment
   with NOPs (no ALIGN record). Other targets do not. */
static void pad_section_ends(As *a) {
  if (a->machine != EM_RISCV)
    return;
  for (size_t i = 0; i < a->ns; i++) {
    Section *s = a->sec + i;
    if (!(s->s.flags & SHF_EXECINSTR) || s->s.align < 2)
      continue;
    uint64_t pad = (0 - s->s.size) & (s->s.align - 1);
    if (!pad)
      continue;
    a->current = (int)i;
    append_target_padding(a, pad, 0);
  }
}
static void verify_spans(As *a) {
  for(size_t i=0;i<a->nproofs;++i){
    const AirIasSpanProof *p=a->proofs+i;
    char name[64];
    snprintf(name,sizeof name,".Lair_c23_asm_span_%u_b",p->serial);
    int b=symbol(a,name);
    snprintf(name,sizeof name,".Lair_c23_asm_span_%u_e",p->serial);
    int e=symbol(a,name);
    const Symbol *begin=a->sym+b,*end=a->sym+e;
    if(!begin->defined||!end->defined||begin->aliased||end->aliased||
       begin->s.bind!=STB_LOCAL||end->s.bind!=STB_LOCAL||
       begin->s.section<0||begin->s.section!=end->s.section||
       end->s.value<begin->s.value||end->s.value-begin->s.value!=p->length)
      die(a,-1,"final inline assembler changed its measured instruction span %u",p->serial);
    const struct IasElfSection *s=&a->sec[begin->s.section].s;
    if(s->type!=SHT_PROGBITS||!(s->flags&SHF_EXECINSTR)||end->s.value>s->size)
      die(a,-1,"final inline assembler escaped its code section at span %u",p->serial);
    unsigned align=p->alignment;
    if(align>1&&(s->align<align||(s->align&(align-1))||
       (begin->s.value&(align-1))!=p->phase))
      die(a,-1,"final inline assembler starts at a different alignment phase at span %u",p->serial);
  }
}
static void raw_debug_rows(As *a) {
  if(!(a->flags&AIR_IAS_RAW_DEBUG))return;
  bool explicit_rows=false;
  for(size_t i=0;i<a->nrows;++i)explicit_rows|=a->rows[i].file!=0;
  if(explicit_rows){
    size_t dst=0;
    for(size_t i=0;i<a->nrows;++i)if(a->rows[i].file)a->rows[dst++]=a->rows[i];
    a->nrows=dst;
  }else if(a->nrows){
    EXTEND(a,files,nfiles,cfiles);
    unsigned file=(unsigned)a->nfiles+1;
    a->files[a->nfiles++]=(struct IasDwarfFile){file,dupstr(a,a->file)};
    for(size_t i=0;i<a->nrows;++i)a->rows[i].file=file;
  }
}
static void ensure_noexecstack(As *a) {
  if(!(a->flags&AIR_IAS_NOEXECSTACK))return;
  for(size_t i=0;i<a->ns;++i)
    if(!strcmp(a->sec[i].s.name,".note.GNU-stack"))return;
  startsec(a,".note.GNU-stack",SHT_PROGBITS,0,0,1);
}
static void finish(As *a, FILE *out) {
  if (a->target->relax)
    a->target->relax(a);
  repair_alignments(a);
  pad_section_ends(a);
  verify_spans(a);
  emit_cfi(a);
  for (size_t i = 0; i < a->ny; i++)
    resolve_alias(a, (int)i, 0);
  for (size_t i = 0; i < a->ny; i++)
    if (a->sym[i].pending_size) {
      a->sym[i].s.size = absolute(a, a->sym[i].size_expr);
      a->sym[i].pending_size = 0;
    }
  raw_debug_rows(a);
  emit_debug(a);
  ensure_noexecstack(a);
  emit_note(a);
  if (a->machine == EM_RISCV) {
    int id = startsec(a, ".riscv.attributes", SHT_RISCV_ATTRIBUTES, 0, 0, 0);
    a->current = id;
    emit_riscv_attributes(a);
  }
  if (a->nf)
    /* A cross-symbol difference can emit an ADD/SUB pair per fixup. */
    a->rels = resize(a, NULL, a->nf * 2, sizeof *a->rels);
  size_t nr = resolve_fixes(a);
  /* GNU as defines a section symbol for every section on the RISC targets.
     They are locals and sort first, so creating the missing ones here makes
     the symbol table (and the relocation symbol indices) line up. */
  if (a->machine == EM_AARCH64 || a->machine == EM_RISCV) {
    int save = a->current;
    for (size_t i = 0; i < a->ns; i++) {
      a->current = (int)i;
      secbase(a);
    }
    a->current = save;
  }
  for(size_t i=0;i<a->ns;++i)if(a->sec[i].group){
    Symbol *sig=&a->sym[a->sec[i].group-1];
    if(!sig->defined || sig->discarded_alias)
      die(a,1,"COMDAT group signature must be a defined symbol: %s",sig->s.name);
    ++a->ngroup_members;
  }
  if(a->ngroup_members)a->group_members=resize(a,NULL,a->ngroup_members,sizeof *a->group_members);
  a->secs = resize(a, NULL, a->ns, sizeof *a->secs);
  for (size_t i = 0; i < a->ns; i++)
    a->secs[i] = a->sec[i].s;
  if (a->ny)
    a->syms = resize(a, NULL, a->ny, sizeof *a->syms);
  /* Reuse the now-dead name lookup table as old-to-new symbol mapping. */
  size_t ny = 0;
  for (size_t i = 0; i < a->ny; i++) {
    Symbol *s = a->sym + i;
    if (s->discarded_alias)
      continue;
    const char *n = s->s.name;
    int temp = temporary_symbol(s);
    int keep =
        s->needed || s->s.type == STT_SECTION ||
        (!temp && (s->s.size || s->defined || s->bound || s->s.visibility ||
                   s->s.type)) ||
        ((a->flags & AIR_IAS_KEEP_LOCALS) && s->defined && n[0] != '\001');
    /* GNU as omits an unreferenced undefined weak declaration: nothing can
       observe it and the linker would only discard it again. */
    if (keep && !s->defined && !s->needed && s->s.bind == STB_WEAK &&
        s->s.section == -1)
      keep = 0;
    if (!keep)
      continue;
    struct IasElfSymbol y = s->s;
    if (y.section < 0 && !s->defined && !s->bound)
      y.bind = STB_GLOBAL;
    if (y.type == STT_SECTION)
      y.name = "";
    else if (y.section >= 0 && (a->sec[y.section].s.flags & SHF_TLS))
      y.type = STT_TLS; /* ELF TLS storage determines the symbol's type. */
    a->hash[i] = (int)ny;
    a->syms[ny++] = y;
  }
  for (size_t j = 0; j < nr; j++)
    a->rels[j].symbol = (uint32_t)a->hash[a->rels[j].symbol];
  size_t gm=0;
  for(size_t i=0;i<a->ns;++i)if(a->sec[i].group)
    a->group_members[gm++]=(struct IasElfGroupMember){(uint32_t)i,(uint32_t)a->hash[a->sec[i].group-1]};
  /* GNU as lists STT_SECTION symbols first, ordered by section, then the
     remaining locals in definition order. Match that layout so symbol
     indices and relocation bytes agree with the system assembler. */
  if (ny > 1) {
    size_t *pos = resize(a, NULL, ny, sizeof *pos);
    size_t out = 0;
    for (size_t sec = 0; sec < a->ns; sec++)
      for (size_t i = 0; i < ny; i++)
        if (a->syms[i].type == STT_SECTION && a->syms[i].section == (int32_t)sec)
          pos[i] = out++;
    for (size_t i = 0; i < ny; i++)
      if (a->syms[i].type != STT_SECTION)
        pos[i] = out++;
    struct IasElfSymbol *tmp = resize(a, NULL, ny, sizeof *tmp);
    for (size_t i = 0; i < ny; i++)
      tmp[pos[i]] = a->syms[i];
    memcpy(a->syms, tmp, ny * sizeof *tmp);
    free(tmp);
    for (size_t j = 0; j < nr; j++)
      a->rels[j].symbol = (uint32_t)pos[a->rels[j].symbol];
    for(size_t j=0;j<a->ngroup_members;++j)
      a->group_members[j].signature=(uint32_t)pos[a->group_members[j].signature];
    free(pos);
  }
  /* GNU as marks the file ELFOSABI_GNU when it carries GNU extensions, and
     readelf only decodes SHF_GNU_RETAIN as 'R' under that OS/ABI. Match it. */
  bool gnu_osabi = false;
  for (size_t i = 0; i < a->ns; i++)
    if (a->secs[i].flags & SHF_GNU_RETAIN) gnu_osabi = true;
  for (size_t i = 0; i < ny; i++)
    if (a->syms[i].bind == STB_GNU_UNIQUE || a->syms[i].type == STT_GNU_IFUNC)
      gnu_osabi = true;
  struct IasElfTarget target = { (uint16_t)a->machine,
      gnu_osabi ? ELFOSABI_GNU : ELFOSABI_NONE, 0, a->eflags };
  if (ias_elf_write_groups(out, &target, a->secs, a->ns, a->syms, ny, a->rels, nr,
                       a->group_members,a->ngroup_members,a->error, a->errcap) != 0)
    a->status = -1;
}
/* MinGW has no POSIX getline. Preserve its counted binary input contract:
 * CRLF and an unterminated final line reach the parser, including any NUL. */
static int read_assembly_line(As *a, FILE *in, size_t *len) {
#ifdef _WIN32
  size_t count = 0;
  int ch;
  while ((ch = fgetc(in)) != EOF) {
    if (count > SIZE_MAX - 2)
      die(a, -1, "assembly line too large");
    if (count + 2 > a->bufcap) {
      size_t cap = grow(a, count + 2, a->bufcap);
      a->buf = resize(a, a->buf, cap, 1);
      a->bufcap = cap;
    }
    a->buf[count++] = (char)ch;
    if (ch == '\n') break;
  }
  if (!count) return 0;
  a->buf[count] = 0;
  *len = count;
#else
  ssize_t count = getline(&a->buf, &a->bufcap, in);
  if (count < 0) return 0;
  *len = (size_t)count;
#endif
  return 1;
}
#include "ias_stream.inc"

static const IasTarget targets[] = {
  {AIR_IAS_TARGET_X64, EM_X86_64, "x86-64", 0,
   {R_X86_64_8, R_X86_64_16, R_X86_64_32, R_X86_64_64},
   x64_instruction, relax_branches, NULL, NULL},
  {AIR_IAS_TARGET_AARCH64, EM_AARCH64, "AArch64", 0,
   {0, R_AARCH64_ABS16, R_AARCH64_ABS32, R_AARCH64_ABS64},
   risc_instruction, NULL, assemblair_aarch64_ex, assemblair_aarch64_apply_fixup},
  {AIR_IAS_TARGET_RV64, EM_RISCV, "RV64", EF_RISCV_RVC | EF_RISCV_FLOAT_ABI_DOUBLE,
   {0, 0, R_RISCV_32, R_RISCV_64},
   rv_text_instruction, NULL, assemblair_rv64_ex, assemblair_rv64_apply_fixup}
};

static int assemble_pass(FILE *in, const AirIasStream *stream, FILE *out, const char *input_name,
                     unsigned flags, char *error, size_t error_cap, LayoutPlan *layout,
                     const AirIasSpanProof *proofs,size_t count) {
  if (!in || !out || (error_cap && !error))
    return -1;
  if (error_cap)
    *error = 0;
  As *volatile a = calloc(1, sizeof *a);
  if (!a) {
    if (error_cap)
      snprintf(error, error_cap, "out of memory");
    return -1;
  }
  a->layout = layout;
  a->proofs=proofs;a->nproofs=count;
  a->error = error;
  a->errcap = error_cap;
  a->file = input_name ? input_name : "<input>";
  a->flags = flags;
  unsigned ias_target = flags & AIR_IAS_TARGET_MASK;
  for (size_t i = 0; i < sizeof targets / sizeof *targets; ++i)
    if (targets[i].selector == ias_target)
      a->target = &targets[i];
  if (!a->target) {
    if (error_cap)
      snprintf(error, error_cap, "unsupported integrated assembler target: %#x", ias_target);
    free(a);
    return 1;
  }
  a->machine = a->target->machine;
  a->eflags = a->target->eflags;
  a->opt_relax = 1;
  a->opt_rvc = a->machine == EM_RISCV;
  a->previous = -1;
  if (!setjmp(a->escape)) {
    a->current = simple_section(a, ".text");
    simple_section(a, ".data");
    simple_section(a, ".bss");
    size_t n, text_at=0, event=0;
    for (;;) {
      if(stream) {
        while(event<stream->count && stream->chunks[event].text_at==text_at)
          emit_stream_chunk(a,stream,&stream->chunks[event++]);
        if(event<stream->count && stream->chunks[event].text_at<text_at)
          die(a,-1,"binary event is not at an assembly line boundary");
      }
      if(!read_assembly_line(a,in,&n))break;
      text_at+=n;
      ++a->line;
      if (memchr(a->buf, 0, n))
        die(a, -1, "NUL in assembly input");
      if (a->capture_depth || a->cond_depth || !byte_line(a, a->buf))
        line(a, a->buf);
    }
    if(stream && event!=stream->count)die(a,-1,"binary event past end of metadata");
    if (!feof(in) || ferror(in))
      die(a, -1, "cannot read assembly input");
    if (a->capture_depth || a->cond_depth)
      die(a, -1, "unterminated assembler macro or conditional");
    if (layout_check(a)) a->status = 2;
    else finish(a, out);
  }
  int status = a->status;
  for (size_t i = 0; i < a->ns; i++)
    free((void *)a->sec[i].s.data);
  ias_cfi_free(a->cfi);
  while (a->str_chunks) {
    IasStrChunk *next = a->str_chunks->next;
    free(a->str_chunks);
    a->str_chunks = next;
  }
  free(a->layout_exprs);
  free(a->layout_sites);
  free(a->macros);
  free(a->macro_lines);
  free(a->files);
  free(a->rows);
  free(a->debug_secs);
  ias_dwarf_dispose(&a->debug);
  free(a->sec);
  free(a->sym);
  free(a->hash);
  free(a->fix);
  free(a->cfi_sites);
  free(a->aligns);
  free(a->shorts);
  free(a->secs);
  free(a->syms);
  free(a->rels);
  free(a->group_members);
  free(a->buf);
  free(a);
  return status;
}


int air_ias_assemble_stream(FILE *in, const AirIasStream *stream, FILE *out, const char *input_name,
                     unsigned flags,const AirIasSpanProof *proofs,size_t count,
                     char *error, size_t error_cap) {
  if (!in || !out || (error_cap && !error)) return -1;
  LayoutPlan plan = {0};
  fpos_t start;
  int seekable = !(flags & AIR_IAS_TARGET_MASK) && !fgetpos(in, &start);
  for (; plan.pass < MAX_LAYOUT_ROUNDS; ++plan.pass) {
    int status = assemble_pass(in,stream,out,input_name,flags,error,error_cap,&plan,proofs,count);
    if (status != 2) return status;
    if (!seekable || fsetpos(in,&start)) {
      if (error_cap) snprintf(error,error_cap,"forward layout expression requires seekable input");
      return 1;
    }
  }
  if (error_cap) snprintf(error,error_cap,"assembler layout did not converge after %u passes",MAX_LAYOUT_ROUNDS);
  return 1;
}

int air_ias_assemble_checked(FILE *in, FILE *out, const char *name,
                     unsigned flags,const AirIasSpanProof *proofs,size_t count,
                     char *error,size_t cap) {
  return air_ias_assemble_stream(in,NULL,out,name,flags,proofs,count,error,cap);
}

int air_ias_assemble(FILE *in,FILE *out,const char *name,unsigned flags,
                     char *error,size_t error_cap) {
  return air_ias_assemble_checked(in,out,name,flags,NULL,0,error,error_cap);
}
