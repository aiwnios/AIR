#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#include "fe.h"
#include <errno.h>
#if !defined(_WIN32)
#include <fcntl.h>
#include <unistd.h>
#endif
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

/* Stable chunked arena for the escaping AST graph. Existing static type,
 * expression and statement slab cursors are retained for the frontend
 * process lifetime; this preserves those identities across embedded
 * frontend calls instead of invalidating them at each translation unit.
 * Every unallocated byte is zero from the chunk's one calloc. */
#if FE_HOST_ASAN
# include <sanitizer/asan_interface.h>
#endif
typedef struct FeAstBlock {
  struct FeAstBlock *next;
  max_align_t data[];
} FeAstBlock;
static FeAstBlock *fe_ast_blocks;
static size_t fe_ast_next_cap=32768;
unsigned char *fe_ast_cur,*fe_ast_end;
static size_t ast_aligned_need(size_t bytes) {
  const size_t align=_Alignof(max_align_t);
  if(!bytes)bytes=1;
  if(bytes>SIZE_MAX-(align-1))fe_error((SrcLoc){0},"AST arena allocation overflow");
  return (bytes+align-1)&~(align-1);
}
static unsigned char *ast_take_block(size_t need) {
  const size_t limit=131072;
  size_t cap=need<=limit?(need>fe_ast_next_cap?need:fe_ast_next_cap):need;
  if(cap>SIZE_MAX-sizeof(FeAstBlock))fe_error((SrcLoc){0},"AST arena allocation overflow");
  FeAstBlock *b=calloc(1,sizeof *b+cap);
  if(!b)fe_error((SrcLoc){0},"out of memory");
  b->next=fe_ast_blocks;fe_ast_blocks=b;
  unsigned char *data=(unsigned char *)b->data;
#if FE_HOST_ASAN
  __asan_poison_memory_region(data,cap);
#endif
  /* A large allocation gets a dedicated block without abandoning the
   * current normal block's remaining capacity. */
  if(need<=limit){
    fe_ast_cur=data+need;fe_ast_end=data+cap;
    if(fe_ast_next_cap<limit)fe_ast_next_cap*=2;
  }
  return data;
}
void *fe_ast_alloc_slow(size_t bytes) {
  size_t need=ast_aligned_need(bytes);
  return ast_take_block(need);
}
#if FE_HOST_ASAN
void *fe_ast_alloc(size_t bytes) {
  if(!bytes)bytes=1;
  size_t need=ast_aligned_need(bytes);
  const size_t redzone=_Alignof(max_align_t);
  if(need>SIZE_MAX-redzone)fe_error((SrcLoc){0},"AST arena allocation overflow");
  need+=redzone;
  unsigned char *out;
  if(fe_ast_cur && need<=(size_t)(fe_ast_end-fe_ast_cur)){
    out=fe_ast_cur;fe_ast_cur+=need;
  }else out=ast_take_block(need);
  __asan_unpoison_memory_region(out,bytes);
  return out;
}
#endif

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

/* Process-lifetime auxiliary ranges, like the spelling arena. The table
 * may relocate, but tokens carry indices rather than raw record pointers.
 * A small exact cache shares repeated location/payload records. */
FeTokenExpansion *fe_token_expansions;
static size_t token_exp_len,token_exp_cap;
static uint32_t token_exp_cache[4096];
size_t fe_token_expansion_count(void){return token_exp_len;}
/* Keep capacity changes and their diagnostics out of the cache-hit path.
 * This TU-global cache owns immutable records, never pointers into the
 * relocating table. Expanding one invocation typically hits many times. */
static void grow_expansion_records(void) {
  size_t cap=token_exp_cap?token_exp_cap*2:1024;
  if(cap>UINT32_MAX)cap=UINT32_MAX;
  if(cap>SIZE_MAX/sizeof(FeTokenExpansion)||cap<=token_exp_cap)
    fe_error((SrcLoc){0},"too many macro expansion locations");
  FeTokenExpansion *q=realloc(fe_token_expansions,cap*sizeof *q);
  if(!q)fe_error((SrcLoc){0},"out of memory");
  fe_token_expansions=q;token_exp_cap=cap;
}
uint32_t fe_token_expansion_intern(uint32_t payload,unsigned line,unsigned column){
  uint32_t key=payload*UINT32_C(0x9e3779b1)^line*UINT32_C(0x85ebca77)^column;
  key^=key>>16;
  unsigned slot=key&4095;
  uint32_t cached=token_exp_cache[slot];
  if(cached){
    const FeTokenExpansion *e=fe_token_expansions+cached-1;
    if(e->payload==payload&&e->line==line&&e->column==column)return cached-1;
  }
  if(token_exp_len==token_exp_cap){
    if (token_exp_len>=UINT32_MAX)
      fe_error((SrcLoc){0},"too many macro expansion locations");
    grow_expansion_records();
  }
  uint32_t id=(uint32_t)token_exp_len++;
  FeTokenExpansion *e=fe_token_expansions+id;
  e->payload=payload;e->line=line;e->column=column;
  token_exp_cache[slot]=id+1;
  return id;
}

FeIdentSlot *fe_ident_tab;
size_t fe_ident_mask;
static size_t fe_ident_cap;
static size_t fe_ident_len;

static void fe_intern_grow(void) {
  /* Normal header sets outgrow the former 2K starting table repeatedly.
   * Reserve 256 KiB (16K 16-byte slots on LP64) on the first insertion;
   * entries remain collision-checked and later growth remains geometric. */
  size_t ncap = fe_ident_cap ? fe_ident_cap * 2 : 16384;
  if (ncap > SIZE_MAX / sizeof(FeIdentSlot))
    fe_error((SrcLoc){0}, "identifier table overflow");
  FeIdentSlot *ntab = calloc(ncap, sizeof(FeIdentSlot));
  if (!ntab) fe_error((SrcLoc){0}, "out of memory");
  size_t mask = ncap - 1;
  for (size_t i = 0; i < fe_ident_cap; ++i) {
    FeIdentSlot s = fe_ident_tab[i];
    if (!s.text) continue;
    size_t idx = (size_t)s.ihash & mask;
    while (ntab[idx].text) idx = (idx + 1) & mask;
    ntab[idx] = s;
  }
  free(fe_ident_tab);
  fe_ident_tab = ntab;
  fe_ident_cap = ncap;
  fe_ident_mask = mask;
}

const char *fe_intern_ident_slow(const char *text, size_t bytes, uint32_t ihash,
                                 uint32_t *fnv_out) {
  if (!fe_ident_tab || fe_ident_len * 10 >= fe_ident_cap * 6)
    fe_intern_grow();
  size_t mask = fe_ident_mask;
  size_t idx = (size_t)ihash & mask;
  for (;;) {
    FeIdentSlot *s = &fe_ident_tab[idx];
    if (!s->text) {
      uint32_t fnv = 2166136261u;
      for (size_t k = 0; k < bytes; ++k)
        fnv = (fnv ^ (unsigned char)text[k]) * 16777619u;
      /* Prefix the interned spelling with its 4-byte cached FNV-1a hash so
       * FeIdentSlot stays 16 bytes and hits read fnv from the same line. */
      char *raw = fe_spell_alloc(sizeof(uint32_t) + bytes + 1u);
      memcpy(raw, &fnv, sizeof(uint32_t));
      char *saved = raw + sizeof(uint32_t);
      memcpy(saved, text, bytes);
      saved[bytes] = 0;
      s->text = saved;
      s->ihash = ihash;
      s->len = (uint32_t)bytes;
      fe_ident_len++;
      *fnv_out = fnv;
      return saved;
    }
    if (s->ihash == ihash && s->len == (uint32_t)bytes &&
        memcmp(s->text, text, bytes) == 0) {
      *fnv_out = fe_ident_cached_fnv(s->text);
      return s->text;
    }
    idx = (idx + 1) & mask;
  }
}

static size_t grow(size_t cap) {
  if (cap > SIZE_MAX/2) fe_error((SrcLoc){0},"source too large");
  return cap ? cap*2 : 16;
}

char *fe_read_fd(int fd, const char *filename, int64_t size_hint) {
#if !defined(_WIN32)
  size_t used = 0, cap = 4096;
  if (size_hint >= 0 && (uintmax_t)size_hint <= SIZE_MAX - 2)
    cap = (size_t)size_hint + 2;
  char *p = malloc(cap);
  if (!p) { close(fd); fe_error((SrcLoc){0}, "out of memory"); }
  for (;;) {
    if (cap - used <= 1) { cap = grow(cap); p = resize(p, cap, 1); }
    ssize_t n = read(fd, p + used, cap - used - 1);
    if (n > 0) { used += (size_t)n; continue; }
    if (n == 0) break;
    if (errno == EINTR) continue;
    close(fd); free(p);
    fe_error((SrcLoc){filename, 1, 1}, "read failed");
  }
  if (close(fd)) { free(p); fe_error((SrcLoc){filename, 1, 1}, "close failed"); }
  p[used] = 0;
  if (memchr(p, 0, used)) fe_error((SrcLoc){filename, 1, 1}, "NUL byte in C source");
  return p;
#else
  (void)fd; (void)size_hint;
  return fe_read(filename);
#endif
}

char *fe_read(const char *filename) {
#if !defined(_WIN32)
  if (strcmp(filename, "-") != 0) {
    int fd = open(filename, O_RDONLY);
    if (fd < 0) fe_error((SrcLoc){filename, 1, 1}, "%s", strerror(errno));
    struct stat st;
    int64_t sz = (!fstat(fd, &st) && S_ISREG(st.st_mode) && st.st_size >= 0)
                     ? (int64_t)st.st_size : -1;
    return fe_read_fd(fd, filename, sz);
  }
#endif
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

static unsigned diagnostic_count;
unsigned fe_diagnostic_count(void) { return diagnostic_count; }
static void diagnostic(SrcLoc loc,const char *level,const char *fmt,va_list args) {
  ++diagnostic_count;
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
typedef struct {
  const Expr *key;
  union { const Expr *recipe; size_t index; };
} ExprEntry;
typedef struct { ExprEntry *entries; size_t cap, len; } ExprTable;
static ExprTable range_inits, large_indices;

static size_t expr_ptr_hash(const Expr *e) {
  uintptr_t x = (uintptr_t)e;
  x ^= x >> 16;
  x *= (uintptr_t)UINT64_C(0x9e3779b97f4a7c15);
  return (size_t)(x ^ (x >> 16));
}

static ExprEntry *expr_slot(const ExprTable *tab, const Expr *e) {
  size_t mask = tab->cap - 1, i = expr_ptr_hash(e) & mask;
  while (tab->entries[i].key && tab->entries[i].key != e)
    i = (i + 1) & mask;
  return &tab->entries[i];
}

static ExprEntry *expr_insert(ExprTable *tab, const Expr *e) {
  if (tab->len * 10 >= tab->cap * 6) {
    size_t cap = tab->cap ? tab->cap * 2 : 64;
    ExprTable grown = {calloc(cap, sizeof(ExprEntry)), cap, tab->len};
    if (!grown.entries) fe_error((SrcLoc){0}, "out of memory");
    for (size_t i = 0; i < tab->cap; ++i) {
      ExprEntry *old = &tab->entries[i];
      if (old->key) *expr_slot(&grown, old->key) = *old;
    }
    free(tab->entries);
    *tab = grown;
  }
  ExprEntry *slot = expr_slot(tab, e);
  if (!slot->key) {
    slot->key = e;
    ++tab->len;
  }
  return slot;
}

const Expr *fe_expr_get_range_init_slow(const Expr *e) {
  return range_inits.cap ? expr_slot(&range_inits, e)->recipe : NULL;
}

void fe_expr_set_range_init_slow(Expr *e, const Expr *recipe) {
  expr_insert(&range_inits, e)->recipe = recipe;
}

size_t fe_expr_get_large_index_slow(const Expr *e) {
  return large_indices.cap ? expr_slot(&large_indices, e)->index : 0;
}

void fe_expr_set_large_index_slow(Expr *e, size_t value) {
  expr_insert(&large_indices, e)->index = value;
}
