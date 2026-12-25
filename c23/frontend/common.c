#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#include "fe.h"
#include <errno.h>
#include <setjmp.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

int air_fe_inproc_capture;
jmp_buf air_fe_inproc_jmp;
char air_fe_inproc_err[512];

FILE *fe_open_output(const char *name) {
  if (!strcmp(name,"-")) return stdout;
  FILE *f=fopen(name,"w");
  if (!f) fe_error((SrcLoc){0},"%s: %s",name,strerror(errno));
  return f;
}

static void *resize(void *p,size_t n,size_t width) {
  if (width && n > SIZE_MAX/width) fe_error((SrcLoc){0},"allocation exceeds target size");
  void *q = realloc(p,n*width);
  if (!q) fe_error((SrcLoc){0},"out of memory");
  return q;
}

void *fe_alloc(size_t bytes) {
  void *p = calloc(1,bytes ? bytes : 1);
  if (!p) fe_error((SrcLoc){0},"out of memory");
  return p;
}

char *fe_copy(const char *text,size_t bytes) {
  if (bytes == SIZE_MAX) fe_error((SrcLoc){0},"string too large");
  /* Every byte up to bytes+1 is initialized below, so avoid calloc zeroing. */
  char *p = malloc(bytes+1);
  if (!p) fe_error((SrcLoc){0},"out of memory");
  memcpy(p,text,bytes);
  p[bytes]=0;
  return p;
}

/* Unified stable byte-packed spelling arena shared by source lexing, PP
 * relex/generated spellings, and short decoded string literals. Chunks are
 * never reallocated, so returned pointers stay valid across token moves and
 * across fe_error() longjmp exits in in-process aircc. */
typedef struct FeSpellChunk {
  struct FeSpellChunk *next;
  size_t used, cap;
  char data[];
} FeSpellChunk;

static FeSpellChunk *fe_spell_head;
static size_t fe_spell_next_cap = 32768;
char *fe_spell_cur;
char *fe_spell_end;

char *fe_spell_alloc_slow(size_t bytes) {
  if (bytes == 0) bytes = 1;
  size_t cap = fe_spell_next_cap;
  if (cap < bytes) cap = bytes;
  if (cap > SIZE_MAX - sizeof(FeSpellChunk))
    fe_error((SrcLoc){0},"string too large");
  FeSpellChunk *c = malloc(sizeof(FeSpellChunk) + cap);
  if (!c) fe_error((SrcLoc){0},"out of memory");
  c->next = fe_spell_head;
  c->used = bytes;
  c->cap = cap;
  fe_spell_head = c;
  if (fe_spell_next_cap < 262144) fe_spell_next_cap *= 2;
  if (cap - bytes >= (size_t)(fe_spell_end - fe_spell_cur)) {
    fe_spell_cur = c->data + bytes;
    fe_spell_end = c->data + cap;
  }
  return c->data;
}

FeIdentEntry **fe_ident_tab;
size_t fe_ident_mask;
static size_t fe_ident_cap;
static size_t fe_ident_len;

static FeIdentEntry *fe_ident_alloc(const char *text, size_t bytes, uint32_t hash) {
  /* Pad to 4-byte alignment so uint32_t hash/len reads stay naturally aligned. */
  uintptr_t cur = (uintptr_t)fe_spell_cur;
  size_t pad = (4u - (cur & 3u)) & 3u;
  size_t need = sizeof(FeIdentEntry) + bytes + 1u;
  char *raw;
  if (fe_spell_cur && (size_t)(fe_spell_end - fe_spell_cur) >= pad + need) {
    raw = fe_spell_cur + pad;
    fe_spell_cur = raw + need;
  } else {
    raw = fe_spell_alloc_slow(need);
  }
  FeIdentEntry *e = (FeIdentEntry *)raw;
  e->hash = hash;
  e->len = (uint32_t)bytes;
  memcpy(e->text, text, bytes);
  e->text[bytes] = 0;
  return e;
}

static void fe_intern_grow(void) {
  /* Start at 2048 slots (16 KiB, L1-resident) so small single-TU builds avoid
   * faulting 128 KiB on startup; large TUs like sqlite3.c double quickly. */
  size_t ncap = fe_ident_cap ? fe_ident_cap * 2 : 2048;
  if (ncap > SIZE_MAX / sizeof(FeIdentEntry *))
    fe_error((SrcLoc){0}, "identifier table overflow");
  FeIdentEntry **ntab = calloc(ncap, sizeof(FeIdentEntry *));
  if (!ntab) fe_error((SrcLoc){0}, "out of memory");
  size_t mask = ncap - 1;
  for (size_t i = 0; i < fe_ident_cap; ++i) {
    FeIdentEntry *e = fe_ident_tab[i];
    if (!e) continue;
    size_t idx = (size_t)e->hash & mask;
    while (ntab[idx]) idx = (idx + 1) & mask;
    ntab[idx] = e;
  }
  free(fe_ident_tab);
  fe_ident_tab = ntab;
  fe_ident_cap = ncap;
  fe_ident_mask = mask;
}

const char *fe_intern_ident_slow(const char *text, size_t bytes, uint32_t hash) {
  if (!fe_ident_tab || fe_ident_len * 10 >= fe_ident_cap * 6)
    fe_intern_grow();
  size_t mask = fe_ident_mask;
  size_t idx = (size_t)hash & mask;
  for (;;) {
    FeIdentEntry *e = fe_ident_tab[idx];
    if (!e) {
      e = fe_ident_alloc(text, bytes, hash);
      fe_ident_tab[idx] = e;
      fe_ident_len++;
      return e->text;
    }
    if (e->hash == hash && e->len == (uint32_t)bytes &&
        memcmp(e->text, text, bytes) == 0)
      return e->text;
    idx = (idx + 1) & mask;
  }
}

static size_t grow(size_t cap) {
  if (cap > SIZE_MAX/2) fe_error((SrcLoc){0},"source too large");
  return cap ? cap*2 : 16;
}

char *fe_read(const char *filename) {
  FILE *in = !strcmp(filename,"-") ? stdin : fopen(filename,"rb");
  if (!in) fe_error((SrcLoc){filename,1,1},"%s",strerror(errno));
  size_t used=0, cap=4096;
  struct stat st;
  if (in!=stdin && !fstat(fileno(in),&st) && S_ISREG(st.st_mode) && st.st_size>=0) {
    uintmax_t sz=(uintmax_t)st.st_size;
    if (sz <= SIZE_MAX-2) cap=(size_t)sz+2;
  }
  char *p=malloc(cap);
  if (!p) fe_error((SrcLoc){0},"out of memory");
  while (true) {
    if (cap-used <= 1) { cap=grow(cap); p=resize(p,cap,1); }
    used+=fread(p+used,1,cap-used-1,in);
    if (ferror(in)) fe_error((SrcLoc){filename,1,1},"read failed");
    if (feof(in)) break;
  }
  if (in!=stdin && fclose(in)) fe_error((SrcLoc){filename,1,1},"close failed");
  p[used]=0;
  if (memchr(p,0,used)) fe_error((SrcLoc){filename,1,1},"NUL byte in C source");
  return p;
}

void fe_reserve_tokens(Tokens *v,size_t extra) {
  if (extra > SIZE_MAX - v->len) fe_error((SrcLoc){0},"allocation exceeds target size");
  size_t need = v->len + extra;
  if (need <= v->cap) return;
  /* For large initial reservations (e.g. primary TU pre-sizing), allocate the
   * requested capacity directly rather than rounding up to a power of two and
   * faulting tens of MiB of unused tail pages. */
  size_t cap;
  if (!v->cap && need >= 4096) {
    cap = need;
  } else {
    cap = v->cap ? v->cap : 16;
    while (cap < need) cap = grow(cap);
  }
  v->cap = cap;
  v->data = resize(v->data, cap, sizeof *v->data);
}

Tok *fe_grow_tokens(Tokens *v) {
  v->cap=grow(v->cap);
  v->data=resize(v->data,v->cap,sizeof *v->data);
  return &v->data[v->len++];
}

void fe_strpush(Strs *v,const char *s) {
  if (v->len==v->cap) {
    v->cap=grow(v->cap);
    v->data=resize(v->data,v->cap,sizeof *v->data);
  }
  v->data[v->len++]=s;
}

static void diagnostic(SrcLoc loc,const char *level,const char *fmt,va_list args) {
  if (loc.path) fprintf(stderr,"%s:%u:%u: ",loc.path,loc.line,loc.column);
  else fputs("airc23-fe: ",stderr);
  fprintf(stderr,"%s: ",level);
  vfprintf(stderr,fmt,args);
  fputc('\n',stderr);
}

static bool quiet,werror,semantic_failed;
void fe_diagnostics(bool suppress,bool promote) { quiet=suppress; werror=promote; }

_Noreturn void fe_error(SrcLoc loc,const char *fmt,...) {
  va_list args;
  va_start(args,fmt);
  if (air_fe_inproc_capture) {
    int n=0;
    if (loc.path) n=snprintf(air_fe_inproc_err,sizeof air_fe_inproc_err,"%s:%u:%u: error: ",loc.path,loc.line,loc.column);
    else n=snprintf(air_fe_inproc_err,sizeof air_fe_inproc_err,"airc23-fe: error: ");
    if (n>0 && (size_t)n<sizeof air_fe_inproc_err)
      vsnprintf(air_fe_inproc_err+n,sizeof air_fe_inproc_err-(size_t)n,fmt,args);
    va_end(args);
    longjmp(air_fe_inproc_jmp,1);
  }
  diagnostic(loc,"error",fmt,args); va_end(args);
  exit(1);
}

void fe_semantic_error(SrcLoc loc,const char *fmt,...) {
  va_list args;
  va_start(args,fmt); diagnostic(loc,"error",fmt,args); va_end(args);
  semantic_failed=true;
}
bool fe_semantic_failed(void) { return semantic_failed; }

static void warning(SrcLoc loc,int severity,const char *fmt,va_list args){
  if(quiet)return;
  bool error=severity>0 || (!severity && werror);
  diagnostic(loc,error?"error":"warning",fmt,args);
  if(error)exit(1);
}
void fe_warn(SrcLoc loc,const char *fmt,...) {
  va_list args;va_start(args,fmt);warning(loc,0,fmt,args);va_end(args);
}
void fe_group_warn(SrcLoc loc,int severity,const char *fmt,...){
  va_list args;va_start(args,fmt);warning(loc,severity,fmt,args);va_end(args);
}

/* The same pp-number can reach either a directive or a C expression.
   Compatibility and pedantic are separate switches; pedantic takes priority. */
void fe_octal_prefix(const FeOptions *o,SrcLoc at) {
  if(!o || o->quiet)return;
  bool pedantic=!o->c2y && (o->warn_pedantic||o->pedantic_errors);
  if(!pedantic && o->warn_c23_c2y<=0)return;
  const char *message=pedantic?"'0o' prefixed constants are a C2Y feature or GCC extension [-Wpedantic]":
                              "'0o' prefixed constants are a C2Y feature [-Wc23-c2y-compat]";
  if((pedantic && o->pedantic_errors)||o->werror)fe_semantic_error(at,"%s",message);
  else fe_warn(at,"%s",message);
}

/* An explicit negative compatibility switch overrides pedantic for this group.
   A later-standard spelling in its own dialect is never a pedantic error. */
static void c23_diagnostic(const FeOptions *o,SrcLoc at,const char *fmt,const char *detail) {
  if(!o || o->quiet || o->warn_c11_c23<0)return;
  bool pedantic=!o->c23 && (o->warn_pedantic || o->pedantic_errors);
  if(!pedantic && o->warn_c11_c23==0)return;
  const char *group=o->warn_c11_c23>0?"-Wc11-c23-compat":"-Wpedantic";
  if((!o->c23 && o->pedantic_errors) || o->werror)
    fe_semantic_error(at,fmt,detail,group);
  else fe_warn(at,fmt,detail,group);
}
void fe_c23_extension(const FeOptions *o,SrcLoc at,const char *feature) {
  c23_diagnostic(o,at,"ISO C does not support %s before C23 [%s]",feature);
}
void fe_floatn_compat(const FeOptions *o,SrcLoc at,const char *type_name) {
  if(type_name)c23_diagnostic(o,at,"ISO C does not support the '%s' type before C23 [%s]",type_name);
  else c23_diagnostic(o,at,"%s [%s]","non-standard suffix on floating constant before C23");
}

void fe_note(SrcLoc loc,const char *fmt,...) {
  va_list args;
  va_start(args,fmt); diagnostic(loc,"note",fmt,args); va_end(args);
}

/* Keep warning-only diagnostics distinct from mandated extension errors.
   The GNU expression marker also suppresses diagnostics in nested operands. */
void p_pedantic(Parser *p,SrcLoc at,const char *message) {
  const FeOptions *o=p->options;
  if (!o || p->extension_expression) return;
  if (o->pedantic_errors) fe_error(at,"%s [-Wpedantic]",message);
  if (o->warn_pedantic) fe_warn(at,"%s [-Wpedantic]",message);
}

void p_c11_compat(Parser *p,SrcLoc at,const char *message) {
  const FeOptions *o=p->options;
  if(o&&o->c23&&o->warn_c11_c23>0&&!p->extension_expression)
    fe_warn(at,"%s [-Wc11-c23-compat]",message);
}

bool fe_digraph_eq(const char *text,const char *s) {
  char canonical;
  switch(text[0]){
    case '<':
      if(text[1]!=':'&&text[1]!='%')return false;
      canonical=text[1]==':'?'[':'{';break;
    case ':':
      if(text[1]!='>')return false;
      canonical=']';break;
    case '%':
      if(text[1]==':'&&text[2]=='%'&&text[3]==':'&&!text[4])
        return s[0]=='#'&&s[1]=='#'&&!s[2];
      if(text[1]!=':'&&text[1]!='>')return false;
      canonical=text[1]==':'?'#':'}';break;
    default:return false;
  }
  return !text[2]&&s[0]==canonical&&!s[1];
}

/* Rare side tables for Expr nodes with GNU range_init recipes or >32-bit
   aggregate initializer indices, keeping hot Expr at 72 bytes. */
typedef struct { const Expr *key; const Expr *recipe; } FeRangeEntry;
typedef struct { const Expr *key; size_t index; } FeLargeIdxEntry;
static FeRangeEntry *fe_range_tab;
static size_t fe_range_cap, fe_range_len;
static FeLargeIdxEntry *fe_lidx_tab;
static size_t fe_lidx_cap, fe_lidx_len;

static size_t expr_ptr_hash(const Expr *e) {
  uintptr_t x = (uintptr_t)e;
  x ^= x >> 16;
  x *= (uintptr_t)UINT64_C(0x9e3779b97f4a7c15);
  return (size_t)(x ^ (x >> 16));
}

const Expr *fe_expr_get_range_init_slow(const Expr *e) {
  if (!fe_range_tab) return NULL;
  size_t mask = fe_range_cap - 1, idx = expr_ptr_hash(e) & mask;
  for (;;) {
    if (!fe_range_tab[idx].key) return NULL;
    if (fe_range_tab[idx].key == e) return fe_range_tab[idx].recipe;
    idx = (idx + 1) & mask;
  }
}

void fe_expr_set_range_init_slow(Expr *e, const Expr *recipe) {
  if (!fe_range_tab || fe_range_len * 10 >= fe_range_cap * 6) {
    size_t ncap = fe_range_cap ? fe_range_cap * 2 : 64;
    FeRangeEntry *ntab = calloc(ncap, sizeof *ntab);
    if (!ntab) fe_error((SrcLoc){0}, "out of memory");
    size_t nmask = ncap - 1;
    for (size_t i = 0; i < fe_range_cap; ++i) {
      if (!fe_range_tab[i].key) continue;
      size_t j = expr_ptr_hash(fe_range_tab[i].key) & nmask;
      while (ntab[j].key) j = (j + 1) & nmask;
      ntab[j] = fe_range_tab[i];
    }
    free(fe_range_tab);
    fe_range_tab = ntab;
    fe_range_cap = ncap;
  }
  size_t mask = fe_range_cap - 1, idx = expr_ptr_hash(e) & mask;
  for (;;) {
    if (!fe_range_tab[idx].key) {
      fe_range_tab[idx].key = e;
      fe_range_tab[idx].recipe = recipe;
      fe_range_len++;
      return;
    }
    if (fe_range_tab[idx].key == e) {
      fe_range_tab[idx].recipe = recipe;
      return;
    }
    idx = (idx + 1) & mask;
  }
}

size_t fe_expr_get_large_index_slow(const Expr *e) {
  if (!fe_lidx_tab) return 0;
  size_t mask = fe_lidx_cap - 1, idx = expr_ptr_hash(e) & mask;
  for (;;) {
    if (!fe_lidx_tab[idx].key) return 0;
    if (fe_lidx_tab[idx].key == e) return fe_lidx_tab[idx].index;
    idx = (idx + 1) & mask;
  }
}

void fe_expr_set_large_index_slow(Expr *e, size_t value) {
  if (!fe_lidx_tab || fe_lidx_len * 10 >= fe_lidx_cap * 6) {
    size_t ncap = fe_lidx_cap ? fe_lidx_cap * 2 : 64;
    FeLargeIdxEntry *ntab = calloc(ncap, sizeof *ntab);
    if (!ntab) fe_error((SrcLoc){0}, "out of memory");
    size_t nmask = ncap - 1;
    for (size_t i = 0; i < fe_lidx_cap; ++i) {
      if (!fe_lidx_tab[i].key) continue;
      size_t j = expr_ptr_hash(fe_lidx_tab[i].key) & nmask;
      while (ntab[j].key) j = (j + 1) & nmask;
      ntab[j] = fe_lidx_tab[i];
    }
    free(fe_lidx_tab);
    fe_lidx_tab = ntab;
    fe_lidx_cap = ncap;
  }
  size_t mask = fe_lidx_cap - 1, idx = expr_ptr_hash(e) & mask;
  for (;;) {
    if (!fe_lidx_tab[idx].key) {
      fe_lidx_tab[idx].key = e;
      fe_lidx_tab[idx].index = value;
      fe_lidx_len++;
      return;
    }
    if (fe_lidx_tab[idx].key == e) {
      fe_lidx_tab[idx].index = value;
      return;
    }
    idx = (idx + 1) & mask;
  }
}
