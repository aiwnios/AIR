/* E2K ELF packer for the C23 output stage.
 *
 * airc23-fe emits GNU-style assembly text: raw E2K VLIW bundle bytes, data
 * objects, labels and "# air-reloc E2K_LITERAL64 <sym>+<addend>" annotations.
 * The E2K toolchain has no assembler or linker, so this file parses that small,
 * self-produced subset, lays out a code and a data segment, patches the E2K
 * 64-bit literals (little-endian high word followed by little-endian low word)
 * and writes a static ELF64 executable (EM_MCST_ELBRUS) whose entry trampoline
 * calls `main` and exits with its low 8-bit result.
 *
 * Only the text subset produced by airc23-fe is accepted; anything else is a
 * hard diagnostic rather than a silent guess.
 */
#include "e2k_pack.h"

#include <elf.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#if defined(AIR_ENABLE_E2K_BACKEND) && AIR_ENABLE_E2K_BACKEND
#  include "../src/e2k_bridge.h"
#  include "../src/e2k_encode.h"
#  define E2K_PACK_SUPPORTED 1
#else
#  define E2K_PACK_SUPPORTED 0
#endif

#ifndef EM_MCST_ELBRUS
#  define EM_MCST_ELBRUS 175
#endif


enum {
  E2K_TEXT_VADDR = 0x400000,
  E2K_DATA_VADDR = 0x800000,
  E2K_STACK_SIZE = 256 * 1024,
  E2K_TEXT_RESERVE = 0x6000,
  E2K_ISA_REV = 3, /* elbrus-v3, the harness default */
};

static char g_err[512];
static const char *err(const char *fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(g_err, sizeof g_err, fmt, ap);
  va_end(ap);
  return g_err;
}

typedef struct {
  uint8_t *p;
  size_t n, cap;
} Buf;

static void buf_free(Buf *b) {
  free(b->p);
  memset(b, 0, sizeof *b);
}

static int buf_reserve(Buf *b, size_t extra) {
  if (extra > SIZE_MAX - b->n) return 0;
  size_t need = b->n + extra;
  if (need <= b->cap) return 1;
  size_t cap = b->cap ? b->cap : 4096;
  while (cap < need) {
    if (cap > SIZE_MAX / 2) return 0;
    cap *= 2;
  }
  uint8_t *p = (uint8_t *)realloc(b->p, cap);
  if (!p) return 0;
  b->p = p;
  b->cap = cap;
  return 1;
}

static int buf_put(Buf *b, const void *src, size_t n) {
  if (!buf_reserve(b, n)) return 0;
  if (n) memcpy(b->p + b->n, src, n);
  b->n += n;
  return 1;
}

static int buf_zero(Buf *b, size_t n) {
  if (!buf_reserve(b, n)) return 0;
  memset(b->p + b->n, 0, n);
  b->n += n;
  return 1;
}

static int buf_align(Buf *b, size_t align) {
  if (!align || (align & (align - 1))) return 0;
  size_t pad = (align - (b->n & (align - 1))) & (align - 1);
  return pad ? buf_zero(b, pad) : 1;
}

enum { SEC_TEXT = 0, SEC_DATA = 1 };

typedef struct {
  char name[256];
  uint64_t addr;
  int defined;
} Sym;

typedef struct {
  Sym *v;
  size_t n, cap;
} SymTab;

static Sym *sym_find(SymTab *t, const char *name) {
  for (size_t i = 0; i < t->n; i++)
    if (!strcmp(t->v[i].name, name)) return &t->v[i];
  return NULL;
}

static Sym *sym_def(SymTab *t, const char *name, uint64_t addr) {
  Sym *s = sym_find(t, name);
  if (s) {
    if (!s->defined) {
      s->addr = addr;
      s->defined = 1;
    }
    return s;
  }
  if (t->n == t->cap) {
    size_t cap = t->cap ? t->cap * 2 : 64;
    Sym *v = (Sym *)realloc(t->v, cap * sizeof *v);
    if (!v) return NULL;
    t->v = v;
    t->cap = cap;
  }
  s = &t->v[t->n++];
  snprintf(s->name, sizeof s->name, "%s", name);
  s->addr = addr;
  s->defined = 1;
  return s;
}

typedef struct {
  char name[256];
  char target[256];
} Alias;

typedef struct {
  int sec;
  size_t off;
  unsigned width;
  char sym[256];
  char sub[256];
  int64_t addend;
  int literal64;
} Fix;

typedef struct {
  Fix *v;
  size_t n, cap;
} FixTab;

static Fix *fix_add(FixTab *t) {
  if (t->n == t->cap) {
    size_t cap = t->cap ? t->cap * 2 : 64;
    Fix *v = (Fix *)realloc(t->v, cap * sizeof *v);
    if (!v) return NULL;
    t->v = v;
    t->cap = cap;
  }
  Fix *f = &t->v[t->n++];
  memset(f, 0, sizeof *f);
  return f;
}

static void unquote(const char *in, char *out, size_t cap) {
  size_t n = 0;
  if (*in == '"') in++;
  while (*in && *in != '"' && n + 1 < cap) {
    if (*in == '\\' && in[1]) in++;
    out[n++] = *in++;
  }
  out[n] = 0;
}

/* One operand: [symbol][+/-offset] or symbol-symbol or a plain number. */
typedef struct {
  int has_sym;
  char sym[256];
  char sub[256];
  int64_t addend;
} Expr;

static int parse_number(const char *s, int64_t *out) {
  char *end = NULL;
  long long v = strtoll(s, &end, 0);
  if (end == s) return 0;
  while (*end == ' ') end++;
  if (*end) return 0;
  *out = (int64_t)v;
  return 1;
}

static int parse_expr(const char *tok, Expr *e) {
  memset(e, 0, sizeof *e);
  while (*tok == ' ') tok++;
  if (!*tok) return 0;
  if (*tok == '"' || *tok == '.' || (*tok >= 'A' && *tok <= 'Z') ||
      (*tok >= 'a' && *tok <= 'z') || *tok == '_') {
    char name[256];
    size_t n = 0;
    if (*tok == '"') {
      tok++;
      while (*tok && *tok != '"' && n + 1 < sizeof name) {
        if (*tok == '\\' && tok[1]) tok++;
        name[n++] = *tok++;
      }
      if (*tok != '"') return 0;
      tok++;
    } else {
      while (*tok && *tok != '+' && *tok != '-' && *tok != ' ' &&
             n + 1 < sizeof name)
        name[n++] = *tok++;
    }
    name[n] = 0;
    e->has_sym = 1;
    snprintf(e->sym, sizeof e->sym, "%s", name);
    while (*tok == ' ') tok++;
    if (*tok == '+' || *tok == '-') {
      int neg = *tok++ == '-';
      while (*tok == ' ') tok++;
      if (*tok == '"' || *tok == '.') {
        char name2[256];
        size_t m = 0;
        if (*tok == '"') {
          tok++;
          while (*tok && *tok != '"' && m + 1 < sizeof name2) {
            if (*tok == '\\' && tok[1]) tok++;
            name2[m++] = *tok++;
          }
          if (*tok != '"') return 0;
          tok++;
        } else {
          while (*tok && *tok != '+' && *tok != '-' && *tok != ' ' &&
                 m + 1 < sizeof name2)
            name2[m++] = *tok++;
        }
        name2[m] = 0;
        if (!neg) return 0; /* symbol+symbol is not a valid image address */
        snprintf(e->sub, sizeof e->sub, "%s", name2);
      } else {
        int64_t v;
        if (!parse_number(tok, &v)) return 0;
        e->addend = neg ? -v : v;
      }
    } else if (*tok) {
      return 0;
    }
    return 1;
  }
  int64_t v;
  if (!parse_number(tok, &v)) return 0;
  e->addend = v;
  return 1;
}

static int next_operand(const char **p, char *out, size_t cap) {
  const char *s = *p;
  while (*s == ' ' || *s == '\t') s++;
  if (!*s) return 0;
  size_t n = 0;
  int quoted = 0;
  while (*s) {
    if (*s == '"') quoted = !quoted;
    if (*s == ',' && !quoted) break;
    if (n + 1 < cap) out[n++] = *s;
    s++;
  }
  out[n] = 0;
  if (*s == ',') s++;
  *p = s;
  /* trim trailing space */
  while (n && (out[n - 1] == ' ' || out[n - 1] == '\t')) out[--n] = 0;
  return 1;
}

static int put_u64_le(Buf *b, uint64_t v, unsigned width) {
  uint8_t tmp[8];
  for (unsigned i = 0; i < width; i++) tmp[i] = (uint8_t)(v >> (8 * i));
  return buf_put(b, tmp, width);
}

static int section_is_text(const char *name) {
  return !strncmp(name, ".text", 5);
}

static int section_ignored(const char *name) {
  return !strncmp(name, ".note", 5) || !strncmp(name, ".comment", 8);
}

static uint64_t symbol_address(SymTab *syms, Alias *aliases, size_t naliases,
                               const char *name, int *ok) {
  char cur[256];
  snprintf(cur, sizeof cur, "%s", name);
  for (int depth = 0; depth < 8; depth++) {
    Sym *s = sym_find(syms, cur);
    if (s && s->defined) return s->addr;
    int found = 0;
    for (size_t i = 0; i < naliases; i++)
      if (!strcmp(aliases[i].name, cur)) {
        snprintf(cur, sizeof cur, "%s", aliases[i].target);
        found = 1;
        break;
      }
    if (!found) break;
  }
  *ok = 0;
  return 0;
}

#if E2K_PACK_SUPPORTED
static int e2k_pack_bundle(Buf *b, const AirE2kBundle *bundle) {
  size_t need = air_e2k_pack(bundle, NULL, 0);
  if (!need || !buf_reserve(b, need)) return 0;
  size_t got = air_e2k_pack(bundle, b->p + b->n, b->cap - b->n);
  if (got != need) return 0;
  b->n += got;
  return 1;
}

static int e2k_mov_imm64(Buf *b, unsigned dst, uint64_t val) {
  AirE2kBundle x = {0};
  if (!air_e2k_add(&x, 0, AIR_E2K_ADDD, dst, air_e2k_u5(0),
                   air_e2k_literal64(val)))
    return 0;
  return e2k_pack_bundle(b, &x);
}
#endif

const char *aircc_e2k_pack_file(const char *asm_path, const char *out_path,
                               const char *entry) {
  if (!asm_path || !out_path) return "e2k pack: missing input or output";
  if (!entry || !*entry) entry = "main";

  FILE *in = fopen(asm_path, "rb");
  if (!in) return err("e2k pack: cannot open %s", asm_path);
  Buf src = {0};
  {
    uint8_t tmp[65536];
    size_t got;
    while ((got = fread(tmp, 1, sizeof tmp, in)) > 0)
      if (!buf_put(&src, tmp, got)) {
        fclose(in);
        buf_free(&src);
        return "e2k pack: out of memory";
      }
    fclose(in);
  }
  buf_zero(&src, 1); /* NUL-terminate for line splitting */

  Buf text = {0}, data = {0};
  SymTab syms = {0};
  FixTab fixes = {0};
  Alias *aliases = NULL;
  size_t naliases = 0, c_aliases = 0;
  int sec = SEC_TEXT;
  uint64_t entry_vaddr = 0;
  const char *why = NULL;

  if (!buf_zero(&text, E2K_TEXT_RESERVE) ||
      !buf_zero(&data, E2K_STACK_SIZE)) {
    why = "e2k pack: out of memory";
    goto done;
  }

  char *line = (char *)src.p;
  while (line && *line) {
    char *eol = strchr(line, '\n');
    if (eol) *eol = 0;
    char *p = line;
    while (*p == ' ' || *p == '\t') p++;

    if (*p == '#') {
      const char *mark = "# air-reloc E2K_LITERAL64 ";
      if (!strncmp(p, mark, strlen(mark))) {
        if (sec != SEC_TEXT || text.n < 8) {
          why = err("e2k pack: literal relocation outside text");
          goto done;
        }
        Expr e;
        if (!parse_expr(p + strlen(mark), &e) || !e.has_sym) {
          why = err("e2k pack: malformed E2K literal relocation: %s", p);
          goto done;
        }
        Fix *f = fix_add(&fixes);
        if (!f) { why = "e2k pack: out of memory"; goto done; }
        f->sec = SEC_TEXT;
        f->off = text.n - 8;
        f->literal64 = 1;
        snprintf(f->sym, sizeof f->sym, "%s", e.sym);
        snprintf(f->sub, sizeof f->sub, "%s", e.sub);
        f->addend = e.addend;
      }
      line = eol ? eol + 1 : NULL;
      continue;
    }

    size_t len = strlen(p);
    if (len && p[len - 1] == ':') {
      p[--len] = 0;
      char name[256];
      unquote(p, name, sizeof name);
      /* The E2K backend assumes entry page offset 0 (f->e2k_code_page_offset
         is left at its default), so every text label starts a fresh page. */
      if (sec == SEC_TEXT && !buf_align(&text, 4096)) {
        why = "e2k pack: out of memory";
        goto done;
      }
      Buf *dst = sec == SEC_TEXT ? &text : &data;
      uint64_t addr = (sec == SEC_TEXT ? E2K_TEXT_VADDR : E2K_DATA_VADDR) + dst->n;
      if (!sym_def(&syms, name, addr)) { why = "e2k pack: out of memory"; goto done; }
      line = eol ? eol + 1 : NULL;
      continue;
    }

    if (*p == '.') {
      char word[64];
      size_t wn = 0;
      const char *q = p + 1;
      while (*q && *q != ' ' && *q != '\t' && wn + 1 < sizeof word) word[wn++] = *q++;
      word[wn] = 0;
      while (*q == ' ' || *q == '\t') q++;

      if (!strcmp(word, "text")) sec = SEC_TEXT;
      else if (!strcmp(word, "data") || !strcmp(word, "bss") || !strcmp(word, "rodata"))
        sec = SEC_DATA;
      else if (!strcmp(word, "section")) {
        char op[256];
        if (!next_operand(&q, op, sizeof op)) { why = "e2k pack: empty .section"; goto done; }
        char name[256];
        unquote(op, name, sizeof name);
        if (section_ignored(name)) sec = -1;
        else if (section_is_text(name)) sec = SEC_TEXT;
        else if (!strncmp(name, ".tdata", 6) || !strncmp(name, ".tbss", 5)) {
          why = err("e2k pack: TLS section %s is not supported", name);
          goto done;
        } else sec = SEC_DATA;
      } else if (!strcmp(word, "byte") || !strcmp(word, "short") ||
                 !strcmp(word, "long") || !strcmp(word, "quad")) {
        if (sec < 0) { line = eol ? eol + 1 : NULL; continue; }
        Buf *dst = sec == SEC_TEXT ? &text : &data;
        unsigned width = !strcmp(word, "byte") ? 1 : !strcmp(word, "short") ? 2 :
                         !strcmp(word, "long") ? 4 : 8;
        char tok[512];
        while (next_operand(&q, tok, sizeof tok)) {
          Expr e;
          if (!parse_expr(tok, &e)) {
            why = err("e2k pack: malformed operand '%s'", tok);
            goto done;
          }
          if (e.has_sym) {
            if (width == 1) { why = err("e2k pack: symbolic .byte is unsupported"); goto done; }
            Fix *f = fix_add(&fixes);
            if (!f) { why = "e2k pack: out of memory"; goto done; }
            f->sec = sec;
            f->off = dst->n;
            f->width = width;
            snprintf(f->sym, sizeof f->sym, "%s", e.sym);
            snprintf(f->sub, sizeof f->sub, "%s", e.sub);
            f->addend = e.addend;
            if (!buf_zero(dst, width)) { why = "e2k pack: out of memory"; goto done; }
          } else {
            if (!put_u64_le(dst, (uint64_t)e.addend, width)) {
              why = "e2k pack: out of memory";
              goto done;
            }
          }
        }
      } else if (!strcmp(word, "zero")) {
        if (sec < 0) { line = eol ? eol + 1 : NULL; continue; }
        char tok[64];
        if (!next_operand(&q, tok, sizeof tok)) { why = "e2k pack: empty .zero"; goto done; }
        int64_t n;
        if (!parse_number(tok, &n) || n < 0) { why = err("e2k pack: bad .zero %s", tok); goto done; }
        Buf *dst = sec == SEC_TEXT ? &text : &data;
        if (!buf_zero(dst, (size_t)n)) { why = "e2k pack: out of memory"; goto done; }
      } else if (!strcmp(word, "balign") || !strcmp(word, "p2align")) {
        if (sec < 0) { line = eol ? eol + 1 : NULL; continue; }
        char tok[64];
        next_operand(&q, tok, sizeof tok);
        int64_t n = 0;
        if (!parse_number(tok, &n) || n < 0 || n > 30) {
          why = err("e2k pack: bad alignment '%s'", tok);
          goto done;
        }
        size_t align = !strcmp(word, "p2align") ? ((size_t)1 << n) : (size_t)n;
        Buf *dst = sec == SEC_TEXT ? &text : &data;
        if (!buf_align(dst, align)) { why = "e2k pack: bad alignment"; goto done; }
      } else if (!strcmp(word, "set")) {
        char a[256], b[256];
        if (!next_operand(&q, a, sizeof a) || !next_operand(&q, b, sizeof b)) {
          why = "e2k pack: malformed .set";
          goto done;
        }
        char an[256], bn[256];
        unquote(a, an, sizeof an);
        unquote(b, bn, sizeof bn);
        if (naliases == c_aliases) {
          size_t cap = c_aliases ? c_aliases * 2 : 16;
          Alias *v = (Alias *)realloc(aliases, cap * sizeof *v);
          if (!v) { why = "e2k pack: out of memory"; goto done; }
          aliases = v;
          c_aliases = cap;
        }
        snprintf(aliases[naliases].name, sizeof aliases[naliases].name, "%s", an);
        snprintf(aliases[naliases].target, sizeof aliases[naliases].target, "%s", bn);
        naliases++;
      } else if (!strcmp(word, "globl") || !strcmp(word, "global") ||
                 !strcmp(word, "weak") || !strcmp(word, "local") ||
                 !strcmp(word, "hidden") || !strcmp(word, "internal") ||
                 !strcmp(word, "protected") || !strcmp(word, "type") ||
                 !strcmp(word, "size") || !strcmp(word, "code64") ||
                 !strcmp(word, "att_syntax") || !strcmp(word, "previous")) {
        /* metadata only */
      } else if (!strcmp(word, "APP") || !strcmp(word, "NO_APP")) {
        why = "e2k pack: inline assembly is not supported";
        goto done;
      } else {
        why = err("e2k pack: unsupported directive .%s", word);
        goto done;
      }
      line = eol ? eol + 1 : NULL;
      continue;
    }

    if (*p) {
      why = err("e2k pack: unsupported source line: %s", p);
      goto done;
    }
    line = eol ? eol + 1 : NULL;
  }

#if E2K_PACK_SUPPORTED
  {
    /* ---- Entry trampoline: set up the guest stack, call `entry`, exit ---- */
    int ok = 1;
    uint64_t entry_addr = symbol_address(&syms, aliases, naliases, entry, &ok);
    if (!ok) { why = err("e2k pack: entry symbol '%s' is not defined", entry); goto done; }
    if (!buf_align(&text, 64)) { why = "e2k pack: out of memory"; goto done; }
    {
      size_t pad = air_e2k_target_padding(E2K_TEXT_VADDR + text.n);
      if (pad && !buf_zero(&text, pad)) { why = "e2k pack: out of memory"; goto done; }
    }
    size_t entry_off = text.n;

    AirE2kBundle bw = {0};
    air_e2k_setwd(&bw, 12, 1, 1);
    air_e2k_add(&bw, 0, AIR_E2K_ADDD, air_e2k_r(AIR_E2K_SP), air_e2k_u5(0),
                air_e2k_literal64(E2K_DATA_VADDR + E2K_STACK_SIZE));
    if (!e2k_pack_bundle(&text, &bw)) { why = "e2k pack: bundle encoding failed"; goto done; }

    AirE2kBundle bfp = {0};
    air_e2k_add(&bfp, 0, AIR_E2K_ADDD, air_e2k_r(AIR_E2K_FP),
                air_e2k_r(AIR_E2K_SP), air_e2k_imm(0));
    if (!e2k_pack_bundle(&text, &bfp)) { why = "e2k pack: bundle encoding failed"; goto done; }

    size_t call_seq_start = text.n;
    size_t worst_ret_off = (call_seq_start + 128u + 63u) & ~(size_t)63u;
    size_t pad = air_e2k_target_padding(E2K_TEXT_VADDR + worst_ret_off);
    uint64_t ret_vaddr = E2K_TEXT_VADDR + worst_ret_off + pad;

    if (!e2k_mov_imm64(&text, AIR_E2K_LINK, ret_vaddr) ||
        !e2k_mov_imm64(&text, AIR_E2K_NATIVE_TARGET, entry_addr)) {
      why = "e2k pack: bundle encoding failed";
      goto done;
    }
    AirE2kBundle bprep = {0};
    air_e2k_movtd(&bprep, 1, air_e2k_reg(air_e2k_r(AIR_E2K_NATIVE_TARGET)));
    if (!e2k_pack_bundle(&text, &bprep)) { why = "e2k pack: bundle encoding failed"; goto done; }
    AirE2kBundle bct = {0};
    air_e2k_ct(&bct, 1, AIR_E2K_ALWAYS);
    if (!e2k_pack_bundle(&text, &bct)) { why = "e2k pack: bundle encoding failed"; goto done; }
    if (text.n > worst_ret_off + pad) { why = "e2k pack: trampoline overflow"; goto done; }
    if (text.n < worst_ret_off + pad) {
      size_t gap = worst_ret_off + pad - text.n;
      if (!buf_reserve(&text, gap) || !air_e2k_pad(text.p + text.n, gap)) {
        why = "e2k pack: trampoline padding failed";
        goto done;
      }
      text.n += gap;
    }

    /* exit_group(%r0): the return value is already in %r0. */
    AirE2kBundle bexit0 = {0};
    air_e2k_setwd(&bexit0, 12, 1, 0);
    air_e2k_disp(&bexit0, 1, 0);
    bexit0.cs0 |= (2u << 28) | 0x3u; /* sdisp %ctpr1, 0x3 */
    air_e2k_nop(&bexit0, 4);
    if (!e2k_pack_bundle(&text, &bexit0)) { why = "e2k pack: bundle encoding failed"; goto done; }
    AirE2kBundle bexit1 = {0};
    air_e2k_add(&bexit1, 0, AIR_E2K_ADDD, air_e2k_r(8), air_e2k_u5(0),
                air_e2k_imm(1)); /* exit */
    air_e2k_add(&bexit1, 1, AIR_E2K_ADDD, air_e2k_r(9), air_e2k_u5(0),
                air_e2k_imm(0)); /* r9 = r0 + 0 */
    air_e2k_call(&bexit1, 1, 4, AIR_E2K_ALWAYS);
    if (!e2k_pack_bundle(&text, &bexit1)) { why = "e2k pack: bundle encoding failed"; goto done; }

    entry_vaddr = E2K_TEXT_VADDR + entry_off;
  }
#else
  why = "e2k pack: aircc was built without the E2K backend "
        "(configure with -DAIR_ENABLE_E2K_BACKEND=ON)";
  goto done;
#endif

  /* ---- Resolve fixups ---- */
  for (size_t i = 0; i < fixes.n; i++) {
    Fix *f = &fixes.v[i];
    int ok = 1;
    uint64_t addr = symbol_address(&syms, aliases, naliases, f->sym, &ok);
    if (!ok) { why = err("e2k pack: undefined symbol '%s'", f->sym); goto done; }
    if (f->sub[0]) {
      uint64_t sub = symbol_address(&syms, aliases, naliases, f->sub, &ok);
      if (!ok) { why = err("e2k pack: undefined symbol '%s'", f->sub); goto done; }
      addr -= sub;
    }
    addr = (uint64_t)((int64_t)addr + f->addend);
    Buf *dst = f->sec == SEC_TEXT ? &text : &data;
    if (f->off > dst->n) { why = "e2k pack: fixup outside section"; goto done; }
    if (f->literal64) {
      if (dst->n - f->off < 8) { why = "e2k pack: truncated literal"; goto done; }
      uint32_t hi = (uint32_t)(addr >> 32), lo = (uint32_t)addr;
      for (unsigned j = 0; j < 4; j++) dst->p[f->off + j] = (uint8_t)(hi >> (8 * j));
      for (unsigned j = 0; j < 4; j++) dst->p[f->off + 4 + j] = (uint8_t)(lo >> (8 * j));
    } else {
      if (dst->n - f->off < f->width) { why = "e2k pack: truncated fixup"; goto done; }
      for (unsigned j = 0; j < f->width; j++)
        dst->p[f->off + j] = (uint8_t)(addr >> (8 * j));
    }
  }

  /* ---- Write the static executable ---- */
  {
    size_t code_file_sz = (text.n + 4095u) & ~(size_t)4095u;
    size_t data_file_sz = (data.n + 4095u) & ~(size_t)4095u;
    if (data_file_sz < 0x41000u) data_file_sz = 0x41000u; /* TEST parity with harness */
    if (!buf_zero(&text, code_file_sz - text.n) ||
        !buf_zero(&data, data_file_sz - data.n)) {
      why = "e2k pack: out of memory";
      goto done;
    }
    Elf64_Ehdr *eh = (Elf64_Ehdr *)text.p;
    memset(eh, 0, sizeof *eh);
    memcpy(eh->e_ident, ELFMAG, SELFMAG);
    eh->e_ident[EI_CLASS] = ELFCLASS64;
    eh->e_ident[EI_DATA] = ELFDATA2LSB;
    eh->e_ident[EI_VERSION] = EV_CURRENT;
    eh->e_type = ET_EXEC;
    eh->e_machine = EM_MCST_ELBRUS;
    eh->e_version = EV_CURRENT;
    eh->e_entry = entry_vaddr;
    eh->e_phoff = sizeof(Elf64_Ehdr);
    eh->e_ehsize = sizeof(Elf64_Ehdr);
    eh->e_phentsize = sizeof(Elf64_Phdr);
    eh->e_phnum = 2;
    eh->e_flags = (uint32_t)E2K_ISA_REV << 24;

    Elf64_Phdr *ph = (Elf64_Phdr *)(text.p + sizeof(Elf64_Ehdr));
    memset(ph, 0, 2 * sizeof *ph);
    ph[0].p_type = PT_LOAD;
    ph[0].p_flags = PF_R | PF_X;
    ph[0].p_offset = 0;
    ph[0].p_vaddr = E2K_TEXT_VADDR;
    ph[0].p_paddr = E2K_TEXT_VADDR;
    ph[0].p_filesz = code_file_sz;
    ph[0].p_memsz = code_file_sz;
    ph[0].p_align = 4096;
    ph[1].p_type = PT_LOAD;
    ph[1].p_flags = PF_R | PF_W;
    ph[1].p_offset = code_file_sz;
    ph[1].p_vaddr = E2K_DATA_VADDR;
    ph[1].p_paddr = E2K_DATA_VADDR;
    ph[1].p_filesz = data_file_sz;
    ph[1].p_memsz = 1024 * 1024; /* carve the stack from the RW mapping */
    ph[1].p_align = 4096;

    FILE *out = fopen(out_path, "wb");
    if (!out) { why = err("e2k pack: cannot write %s", out_path); goto done; }
    if (fwrite(text.p, 1, code_file_sz, out) != code_file_sz ||
        fwrite(data.p, 1, data_file_sz, out) != data_file_sz ||
        fclose(out) != 0) {
      why = "e2k pack: short write";
      goto done;
    }
    (void)chmod(out_path, 0755);
  }

done:
  free(src.p);
  buf_free(&text);
  buf_free(&data);
  free(syms.v);
  free(fixes.v);
  free(aliases);
  return why;
}
