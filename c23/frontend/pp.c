/* AIR's preprocessing stage. Expansion works on a queue of tokens, not text:
 * a replacement can form a function invocation with the rest of the input.
 * A per-token hide set prevents re-expansion without hiding unrelated uses. */
#include "fe.h"
#if FE_HOST_ASAN
# include <sanitizer/asan_interface.h>
#endif
#include "small_string.h"
#include "air/sort.h"
#include "bit_intrinsics.h"
#include "overflow_builtin.h"
#include "memory_builtin.h"
#include "string_builtin.h"
#include "math_builtin.h"
#include "atomic_builtin.h"
#include "x64_builtin.h"
#include <ctype.h>
#include <errno.h>
#if !defined(_WIN32)
#include <fcntl.h>
#include <unistd.h>
#if !defined(__wasi__)
#include <dirent.h>
#endif
#endif
#include <inttypes.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>

typedef struct Macro Macro;
typedef struct Hidden {
  const char *name;
  struct Hidden *next;
} Hidden;
/* Hidden nodes are immutable for the TU, including nested #includes. A cache
 * eviction must never invalidate a pointer already carried by a token. */
enum { HIDE_BUCKETS = 256, HIDDEN_PER_BLOCK = 256 };
typedef struct HiddenBlock {
  struct HiddenBlock *previous;
  Hidden nodes[HIDDEN_PER_BLOCK];
} HiddenBlock;
/* Macro substitution products and argument lists are contiguous. Only a span's
 * end marker carries a rescan continuation: a macro name at the end of one
 * replacement can still consume a '(' from its caller without concatenating
 * or copying the caller's remaining input. Ordinary tokens carry no link. */
enum { PP_SPAN_END = UINT8_MAX, PP_TOKENS_PER_BLOCK = 256 };
typedef struct PToken {
  Tok t;
  union { Hidden *hide; struct PToken *resume; };
  bool source_token;
} PToken;
typedef struct TokenBlock {
  struct TokenBlock *next;
  size_t capacity;
  PToken nodes[];
} TokenBlock;
typedef struct {
  TokenBlock *first, *active;
  PToken *next, *end;
} TokenPool;
typedef struct {
  PToken *first, *last;
  size_t capacity;
} Seq;
static inline PToken *next_token(PToken *n) {
  ++n;
  return n->t.kind == PP_SPAN_END ? n->resume : n;
}
/* Raw macro arguments may be interior views of the rescan input: their
 * delimiter is not overwritten. Arithmetic traversal ends at the view's
 * bound, not at an unrelated delimiter or a mutable next-token record. */
static inline PToken *span_next(Seq s, PToken *v) {
  return v == s.last ? NULL : v + 1;
}
static inline size_t seq_len(Seq s) {
  return s.first ? (size_t)(s.last - s.first + 1) : 0;
}
static inline void span_end(PToken *end, PToken *resume) {
  end->t.kind = PP_SPAN_END;
  end->resume = resume;
}
/* Macro definitions and their immutable replacement arrays live for the
 * entire PP context, including redefinitions and push_macro snapshots. */
typedef struct MacroBlock {
  struct MacroBlock *next;
  size_t used, capacity;
  max_align_t data[];
} MacroBlock;
typedef struct {
  const char *name, *spelling;
  size_t uses, next; /* Number of substitutions; next parameter in first-use order. */
} MacroParam;
struct Macro {
  const char *name;
  bool fn:1, var:1, literal_body:1, simple_program:1, prepared:1;
  uint32_t name_hash; /* immutable spelling hash; normally occupies padding */
  size_t nargs, literals, first_use;
  MacroParam *params;
  /* The body is immutable, including when a pragma restores a copied
     header. Keep the pointer, not a resizable token vector. */
  const Tok *body;
  size_t body_len;
  int *ops; /* Parallel to body, with nonnegative parameter ordinals. */
  SrcLoc definition;
};
typedef struct {
  uint64_t dev, ino;
  const char *fallback; /* non-NULL iff !valid */
  bool valid;
} FileKey;
typedef struct Guard {
  FileKey key;
  const char *name;
  struct Guard *next;
} Guard;
typedef struct {
  FileKey *keys;
  uint8_t *used;
  size_t cap, len;
} FileKeySet;
typedef struct {
  const char **keys;
  uint32_t *hashes;
  size_t cap, len;
} StrHashSet;
typedef struct {
  char *origin;
  char *name;
  uint32_t hash;
  int skip;
  bool angle, next, found;
  const char *path;
  FileKey key;
  int found_idir;
} IncludeCacheEntry;
typedef struct {
  IncludeCacheEntry *slots;
  size_t cap, len;
} IncludeCache;
#if !defined(_WIN32) && !defined(__wasi__)
typedef struct {
  uint32_t hash;
  uint32_t off; /* offset + 1 into DirEntry.slab; 0 = empty */
} DirNameSlot;
typedef struct {
  char *path;
  size_t path_len;
  uint32_t hash;
  uint8_t state; /* 0 = empty, 1 = listed, 2 = missing (ENOENT/ENOTDIR), 3 = unlisted */
  char *slab;
  DirNameSlot *names;
  size_t names_cap;
} DirEntry;
typedef struct {
  DirEntry *entries;
  size_t cap, len;
} DirCache;
#endif
typedef struct SavedMacro {
  const char *name;
  Macro *definition;
  struct SavedMacro *next;
} SavedMacro;
typedef struct PackEntry {
  const char *name;
  unsigned value;
  struct PackEntry *next;
} PackEntry;
typedef struct X64OptionEntry {
  uint32_t xf;
  unsigned char isa;
  struct X64OptionEntry *next;
} X64OptionEntry;
enum { GUARD_BUCKETS = 512, MACRO_FILTER_WORDS = 1024 };
typedef struct {
  struct FePchBuild *pch; /* NULL outside explicit prefix generation */
  TokenPool *pool;
  TokenBlock *free_blocks;
  HiddenBlock *hidden_blocks;
  Hidden *hidden_next, *hidden_end, *hidden_cache[HIDE_BUCKETS];
  /* Flat open-addressed macro table (no linked-list bucket chaining) paired
   * with a 1024 x 32-bit blocked Bloom filter so non-macro identifiers reject
   * in one L1 load without touching the larger macro table. */
  Macro **macros;
  size_t macro_cap, macro_len;
  MacroBlock *macro_blocks;
  uint32_t macro_filter[MACRO_FILTER_WORDS];
  Tokens predefined_line; /* scratch, never retained by define() */
  Guard *guards[GUARD_BUCKETS];
  FeOptions *opt;
  FileKeySet once;
  StrHashSet dep_set;
  IncludeCache inc_cache;
#if !defined(_WIN32) && !defined(__wasi__)
  DirCache dir_cache;
#endif
  Strs poisoned;
  SavedMacro *saved;
  PackEntry *packs;
  X64OptionEntry *x64_options;
  FileKey active_key;
  bool has_active_key;
  const char *physical_path, *timestamp;
  Macro *timestamp_macro, *date_macro, *time_macro;
  const char *date_text, *time_text;
  unsigned pack;
  unsigned counter, depth, prescan_depth;
  bool bad_quote;
  const char *byte_spellings[256];
  enum { TEST_NONE, TEST_IF, TEST_EMBED } testing;
  bool invalid_if, system_header, primary_source;
  uint32_t x64_xf;
  unsigned char x64_isa;
  const char *include_path;
  int include_dir;
  const char *base;
} PP;
static void pch_macro(PP *,const Tok *,size_t,bool);
static void pch_pragma_mode(PP *);
static void pch_target(PP *,Tok,const Tok *,size_t);
static char *pch_input(PP *,const char *,FileKey,int);

/* Bump allocate the aligned, escaping macro records. All their payload
 * bytes are initialized by their callers; avoid zeroing cold capacity.
 * Keep old blocks stable until dumping or preprocessing finishes. */
static void *macro_alloc(PP *p,size_t bytes) {
  const size_t align=_Alignof(max_align_t);
  if(bytes>SIZE_MAX-(align-1))fe_error((SrcLoc){0},"macro allocation overflow");
  size_t need=(bytes+align-1)&~(align-1);
#if FE_HOST_ASAN
  if(need>SIZE_MAX-align)fe_error((SrcLoc){0},"macro allocation overflow");
  need+=align;
#endif
  MacroBlock *b=p->macro_blocks;
  if(!b||need>b->capacity-b->used){
    size_t cap=need<65536?65536:need;
    if(cap>SIZE_MAX-sizeof *b)fe_error((SrcLoc){0},"macro allocation overflow");
    b=malloc(sizeof *b+cap);
    if(!b)fe_error((SrcLoc){0},"out of memory");
    b->used=0;b->capacity=cap;b->next=p->macro_blocks;p->macro_blocks=b;
#if FE_HOST_ASAN
    __asan_poison_memory_region(b->data,cap);
#endif
  }
  void *result=(char *)b->data+b->used;
  b->used+=need;
#if FE_HOST_ASAN
  __asan_unpoison_memory_region(result,bytes);
#endif
  return result;
}
static void *pp_lifetime_alloc(PP *p,size_t bytes) {
  void *out=macro_alloc(p,bytes);
  memset(out,0,bytes);
  return out;
}
static void free_macro_blocks(PP *p) {
  while(p->macro_blocks){
    MacroBlock *b=p->macro_blocks;
    p->macro_blocks=b->next;free(b);
  }
}
/* Operation-local scratch, never part of a token or IR node. Its owner must
 * release it after synchronous use, or take ownership of an escaping value.
 * The short arm needs no initialization; only used bytes are written. */
typedef struct { char bytes[128]; } PpScratch;
static size_t string_sum(size_t a, size_t b) {
  if (b > SIZE_MAX - a) fe_error((SrcLoc){0}, "string too large");
  return a + b;
}
static char *scratch_buffer(PpScratch *s, size_t length) {
  size_t need = string_sum(length, 1);
  if (need <= sizeof s->bytes) return s->bytes;
  char *p = malloc(need);
  if (!p) fe_error((SrcLoc){0}, "out of memory");
  return p;
}
static void scratch_release(PpScratch *s, char *p) {
  if (p != s->bytes) free(p);
}
static const char *scratch_take(PpScratch *s, char *p) {
  return p == s->bytes ? fe_spell_save(p, strlen(p)) : p;
}
static char *scratch_concat(PpScratch *s, const char *a, size_t na,
                            bool slash, const char *b) {
  size_t nb = strlen(b), prefix = string_sum(na, slash ? 1 : 0);
  char *p = scratch_buffer(s, string_sum(prefix, nb));
  memcpy(p, a, na);
  if (slash) p[na] = '/';
  memcpy(p + prefix, b, nb + 1);
  return p;
}
static char *join(const char *a, const char *b) {
  size_t n = strlen(a), m = strlen(b);
  char *s = fe_spell_alloc(string_sum(string_sum(n, m), 1));
  memcpy(s, a, n);
  memcpy(s + n, b, m + 1);
  return s;
}
static Tok synth(Tok source, TokenKind k, const char *s) {
  source.kind = k;
  source.text = s;
  /* Recompute hash when synthesizing/pasting an identifier so macro_filter
   * and parser lookups never probe with the source token's stale hash. */
  fe_token_set_hash(&source, (k == T_IDENT) ? fe_name_hash(s) : 0);
  source.has_spelling = false;
  return source;
}
static inline uint32_t bytes_hash(const char *s, size_t n) {
  uint32_t h = 2166136261u;
  for (size_t i = 0; i < n; ++i)
    h = (h ^ (unsigned char)s[i]) * 16777619u;
  return h;
}
static inline uint32_t file_key_hash(FileKey k) {
  if (!k.valid) return fe_name_hash(k.fallback);
  uint64_t x = k.dev ^ (k.ino * UINT64_C(0x9e3779b97f4a7c15));
  x ^= x >> 33;
  x *= UINT64_C(0xff51afd7ed558ccd);
  return (uint32_t)(x ^ (x >> 33));
}
static inline bool file_key_eq(FileKey a, FileKey b) {
  if (a.valid != b.valid) return false;
  return a.valid ? (a.dev == b.dev && a.ino == b.ino)
                 : !strcmp(a.fallback, b.fallback);
}
static inline FileKey file_key_from_stat(const struct stat *st) {
  return (FileKey){(uint64_t)st->st_dev, (uint64_t)st->st_ino, NULL, true};
}
static FileKey file_key_from_path(const char *path) {
  struct stat st;
  if (!stat(path, &st))
    return file_key_from_stat(&st);
  return (FileKey){0, 0, path, false};
}
static bool once_has(const PP *p, FileKey k) {
  if (!p->once.cap) return false;
  size_t mask = p->once.cap - 1;
  size_t i = (size_t)file_key_hash(k) & mask;
  while (p->once.used[i]) {
    if (file_key_eq(p->once.keys[i], k)) return true;
    i = (i + 1) & mask;
  }
  return false;
}
static void once_add(PP *p, FileKey k) {
  if (p->once.len * 10 >= p->once.cap * 6) {
    size_t ncap = p->once.cap ? p->once.cap * 2 : 64;
    FileKey *nk = malloc(ncap * sizeof *nk);
    uint8_t *nu = calloc(ncap, 1);
    if (!nk || !nu) fe_error((SrcLoc){0}, "out of memory");
    size_t mask = ncap - 1;
    for (size_t i = 0; i < p->once.cap; ++i) {
      if (!p->once.used[i]) continue;
      size_t j = (size_t)file_key_hash(p->once.keys[i]) & mask;
      while (nu[j]) j = (j + 1) & mask;
      nk[j] = p->once.keys[i];
      nu[j] = 1;
    }
    free(p->once.keys);
    free(p->once.used);
    p->once.keys = nk;
    p->once.used = nu;
    p->once.cap = ncap;
  }
  size_t mask = p->once.cap - 1;
  size_t i = (size_t)file_key_hash(k) & mask;
  while (p->once.used[i]) {
    if (file_key_eq(p->once.keys[i], k)) return;
    i = (i + 1) & mask;
  }
  p->once.keys[i] = k;
  p->once.used[i] = 1;
  p->once.len++;
}
static bool strset_add(StrHashSet *s, const char *str) {
  uint32_t h = fe_name_hash(str);
  if (s->len * 10 >= s->cap * 6) {
    size_t ncap = s->cap ? s->cap * 2 : 128;
    const char **nk = calloc(ncap, sizeof *nk);
    uint32_t *nh = malloc(ncap * sizeof *nh);
    if (!nk || !nh) fe_error((SrcLoc){0}, "out of memory");
    size_t mask = ncap - 1;
    for (size_t i = 0; i < s->cap; ++i) {
      if (!s->keys[i]) continue;
      size_t j = (size_t)s->hashes[i] & mask;
      while (nk[j]) j = (j + 1) & mask;
      nk[j] = s->keys[i];
      nh[j] = s->hashes[i];
    }
    free(s->keys);
    free(s->hashes);
    s->keys = nk;
    s->hashes = nh;
    s->cap = ncap;
  }
  size_t mask = s->cap - 1;
  size_t i = (size_t)h & mask;
  while (s->keys[i]) {
    if (s->hashes[i] == h && (s->keys[i] == str || !strcmp(s->keys[i], str)))
      return false;
    i = (i + 1) & mask;
  }
  s->keys[i] = str;
  s->hashes[i] = h;
  s->len++;
  return true;
}
static void dep_add(PP *p, const char *path) {
  if (strset_add(&p->dep_set, path))
    fe_strpush(&p->opt->dependencies, path);
}
static void grow_macros(PP *p) {
  size_t ncap = p->macro_cap ? p->macro_cap * 2 : 1024;
  if (ncap > SIZE_MAX / sizeof(Macro *))
    fe_error((SrcLoc){0}, "macro table overflow");
  Macro **ntab = fe_alloc(ncap * sizeof(Macro *));
  size_t mask = ncap - 1;
  for (size_t i = 0; i < p->macro_cap; ++i) {
    Macro *m = p->macros[i];
    if (!m) continue;
    size_t idx = (size_t)m->name_hash & mask;
    while (ntab[idx]) idx = (idx + 1) & mask;
    ntab[idx] = m;
  }
  free(p->macros);
  p->macros = ntab;
  p->macro_cap = ncap;
}
static Macro *find_macro_hash(const PP *p, const char *s, uint32_t hash) {
  if (!p->macro_cap) return NULL;
  size_t mask = p->macro_cap - 1;
  size_t idx = (size_t)hash & mask;
  /* Interned identifiers share a canonical spelling pointer, so pointer
   * identity avoids strcmp on macro hits while hash+strcmp handles pasted
   * or synthesized spellings. */
  for (;;) {
    Macro *m = p->macros[idx];
    if (!m) return NULL;
    if (m->name == s || (m->name_hash == hash && strcmp(m->name, s) == 0))
      return m;
    idx = (idx + 1) & mask;
  }
}
static Macro *find_macro(const PP *p, const char *s) {
  return find_macro_hash(p, s, fe_name_hash(s));
}
/* Backward-shift deletion keeps the open-addressed table tombstone-free so
 * long probe runs never build up across #undef / #pragma pop_macro churn. */
static bool remove_macro(PP *p, const char *s) {
  if (!p->macro_cap) return false;
  uint32_t hash = fe_name_hash(s);
  size_t mask = p->macro_cap - 1;
  size_t idx = (size_t)hash & mask;
  for (;;) {
    Macro *m = p->macros[idx];
    if (!m) return false;
    if (m->name == s || (m->name_hash == hash && strcmp(m->name, s) == 0))
      break;
    idx = (idx + 1) & mask;
  }
  size_t hole = idx;
  for (;;) {
    idx = (idx + 1) & mask;
    Macro *m = p->macros[idx];
    if (!m) {
      p->macros[hole] = NULL;
      p->macro_len--;
      return true;
    }
    size_t home = (size_t)m->name_hash & mask;
    if (((idx - home) & mask) >= ((idx - hole) & mask)) {
      p->macros[hole] = m;
      hole = idx;
    }
  }
}
/* Blocked 32-bit Bloom filter: two bits inside one 32-bit word keep false
 * positives low with a single cache-line read. Monotonic across #undef. */
static inline uint32_t macro_mask(uint32_t hash) {
  return (UINT32_C(1) << (hash & 31u)) | (UINT32_C(1) << ((hash >> 16) & 31u));
}
static inline unsigned macro_word(uint32_t hash) {
  return (hash >> 5) & (MACRO_FILTER_WORDS - 1);
}
static inline bool macro_filter_hit(const PP *p, uint32_t hash) {
  uint32_t mask = macro_mask(hash);
  return (p->macro_filter[macro_word(hash)] & mask) == mask;
}
static Macro *lookup_tok(PP *p, const Tok *t) {
  uint32_t hash = fe_token_hash(t);
  if(!hash)hash=fe_name_hash(t->text);
  if (!macro_filter_hit(p, hash))
    return NULL;
  return find_macro_hash(p, t->text, hash);
}
static Macro *lookup(PP *p, const char *s) {
  uint32_t hash = fe_name_hash(s);
  if (!macro_filter_hit(p, hash))
    return NULL;
  return find_macro_hash(p, s, hash);
}
/* Return the replaced immutable definition for redefinition diagnostics.
   Installation and detection share a single probe sequence. */
static Macro *install(PP *p, Macro *m) {
  uint32_t hash = m->name_hash;
  /* Never clear bits on #undef: a different name can share this bit.
     Redefinition and push_macro/pop_macro all use this installation path. */
  p->macro_filter[macro_word(hash)] |= macro_mask(hash);
  if (!p->macro_cap || p->macro_len * 10 >= p->macro_cap * 6)
    grow_macros(p);
  size_t mask = p->macro_cap - 1;
  size_t idx = (size_t)hash & mask;
  for (;;) {
    Macro *cur = p->macros[idx];
    if (!cur) {
      p->macros[idx] = m;
      p->macro_len++;
      return NULL;
    }
    if (cur->name == m->name ||
        (cur->name_hash == hash && strcmp(cur->name, m->name) == 0)) {
      p->macros[idx] = m;
      return cur;
    }
    idx = (idx + 1) & mask;
  }
}
static bool has(Hidden *h, const char *s) {
  for (; h; h = h->next)
    if (h->name == s || !strcmp(h->name, s))
      return true;
  return false;
}
/* Hide sets are immutable. Prepend only names known to be absent so a
 * whole replacement list can share the invocation's disabled names. */
static Hidden *hide(PP *p, Hidden *h, const char *s) {
  /* Pointer identity is only a hit shortcut: equal spellings at different
   * addresses may miss, but membership is always compared by spelling. */
  uintptr_t a = (uintptr_t)s, b = (uintptr_t)h;
  size_t slot = (a ^ (a >> 8) ^ (b >> 4) ^ (b >> 12)) & (HIDE_BUCKETS - 1);
  Hidden *n = p->hidden_cache[slot];
  if (n && n->next == h && n->name == s)
    return n;
  if (p->hidden_next == p->hidden_end) {
    HiddenBlock *block = fe_alloc(sizeof *block);
    block->previous = p->hidden_blocks;
    p->hidden_blocks = block;
    p->hidden_next = block->nodes;
    p->hidden_end = block->nodes + HIDDEN_PER_BLOCK;
  }
  n = p->hidden_cache[slot] = p->hidden_next++;
  n->next = h;
  n->name = s;
  return n;
}
static Hidden *combine(PP *p, Hidden *a, Hidden *b) {
  if (!b || a == b)
    return a;
  /* a comes from argument prescan and is normally empty or a singleton. */
  for (; a; a = a->next)
    if (!has(b, a->name))
      b = hide(p, b, a->name);
  return b;
}
static Hidden *common(PP *p, Hidden *a, Hidden *b) {
  if (a == b || !b)
    return b;
  Hidden *h = NULL;
  for (; a; a = a->next)
    if (has(b, a->name))
      h = hide(p, h, a->name);
  return h;
}
static void refill_token_pool(PP *p, TokenPool *pool, size_t need) {
  TokenBlock **slot = pool->active ? &pool->active->next : &pool->first;
  TokenBlock **found = slot;
  while (*found && (*found)->capacity < need)
    found = &(*found)->next;
  TokenBlock *b = *found;
  if (b) {
    *found = b->next;
  } else {
    found = &p->free_blocks;
    while (*found && (*found)->capacity < need)
      found = &(*found)->next;
    b = *found;
    if (b) {
      *found = b->next;
    } else {
      size_t cap = need < PP_TOKENS_PER_BLOCK ? PP_TOKENS_PER_BLOCK : need;
      if (cap > (SIZE_MAX - sizeof *b) / sizeof(PToken))
        fe_error((SrcLoc){0}, "preprocessor token span too large");
      b = malloc(sizeof *b + cap * sizeof(PToken));
      if (!b) fe_error((SrcLoc){0}, "out of memory");
      b->capacity = cap;
    }
  }
  b->next = *slot;
  pool->active = *slot = b;
  pool->next = b->nodes;
  pool->end = b->nodes + b->capacity;
}
/* Old buffers live to the end of the expansion batch. This keeps argument
 * and rescan cursors stable when an unrelated builder must grow. A builder
 * at the slab frontier can extend without copying. */
static inline PToken *span_add(PP *p, Seq *s, size_t n) {
  size_t len = seq_len(*s);
  if (n > SIZE_MAX / sizeof(PToken) - len - 1)
    fe_error((SrcLoc){0}, "preprocessor token span too large");
  size_t need = len + n;
  if (need > s->capacity) {
    size_t cap = s->capacity ? 2 * s->capacity : 2;
    if (cap < need) cap = need;
    TokenPool *pool = p->pool;
    if (s->capacity && s->first + s->capacity + 1 == pool->next &&
        (size_t)(pool->end-pool->next) >= cap - s->capacity) {
      pool->next += cap - s->capacity;
    } else {
      if (!pool->next || (size_t)(pool->end-pool->next) < cap + 1)
        refill_token_pool(p, pool, cap + 1);
      PToken *buf = pool->next;
      pool->next += cap + 1;
      if (len) memcpy(buf, s->first, len * sizeof *buf);
      s->first = buf;
    }
    s->capacity = cap;
  }
  s->last = s->first + need - 1;
  span_end(s->last + 1, NULL);
  return s->first + len;
}
static inline void put(PP *p, Seq *s, const Tok *t, Hidden *h) {
  PToken *n = span_add(p, s, 1);
  n->t = *t;
  n->hide = h;
  n->source_token = false;
}
/* A capacity of zero on a nonempty argument denotes a borrowed input
 * slice. Only transformed comments or a continuation crossing disjoint
 * buffers require materialization. No aliases survive this expansion batch. */
static inline void raw_arg_token(PP *p, Seq *arg, PToken *v) {
  if (!arg->capacity) {
    if (!arg->first) {
      arg->first = arg->last = v;
      return;
    }
    if (arg->last + 1 == v) {
      arg->last = v;
      return;
    }
  }
  put(p, arg, &v->t, v->hide);
}
static void put_synth(PP *p, Seq *s, Tok source, TokenKind kind, const char *text) {
  Tok t = synth(source, kind, text);
  put(p, s, &t, NULL);
}
static Seq clone(PP *p, Seq s) {
  Seq r = {0};
  size_t n = seq_len(s);
  if (n) {
    PToken *dst = span_add(p, &r, n);
    memcpy(dst, s.first, n * sizeof *dst);
    for (size_t i = 0; i < n; ++i) dst[i].source_token = false;
  }
  return r;
}
static void append(PP *p, Seq *d, Seq s) {
  if (!s.first) return;
  if (!d->first) { *d = s; return; }
  size_t n = seq_len(s);
  PToken *dst = span_add(p, d, n);
  memcpy(dst, s.first, n * sizeof *dst);
}
static void put_array(PP *p, Seq *s, const Tok *ts, size_t n, unsigned *depth, bool assembler_cpp) {
  if (!n) return;
  PToken *first = span_add(p,s,n);
  unsigned parens=depth ? *depth : 0;
  bool asm_comment=false;
  for (size_t i = 0; i < n; ++i) {
    first[i].t = ts[i];
    first[i].hide = NULL;
    first[i].source_token = depth != NULL;
    if (depth && ts[i].kind == T_PUNCT) {
      if (assembler_cpp && fe_eq(ts[i],"#")) asm_comment=true;
      if (!asm_comment) {
        if (ts[i].text[0]=='(') ++parens;
        else if (parens && ts[i].text[0]==')') --parens;
      }
    }
  }
  if (depth) *depth=parens;
}
static Seq seq(PP *p, const Tok *ts, size_t n) {
  Seq r = {0};
  put_array(p, &r, ts, n, NULL, false);
  return r;
}
enum { PP_LITERAL = -1, PP_PASTE = -2, PP_STRINGIFY = -3, PP_VA_OPT = -4, PP_COMMA = -5 };
static int param(Macro *m, const Tok *t) {
  if (t->kind != T_IDENT)
    return PP_LITERAL;
  for (size_t j = 0; j < m->nargs; ++j)
    if (t->text == m->params[j].name || fe_token_eq(t, m->params[j].name))
      return (int)j;
  return PP_LITERAL;
}
static const char *num(uint64_t u) {
  char s[48];
  int n = snprintf(s, sizeof s, "%" PRIu64, u);
  return fe_spell_save(s, (size_t)n);
}
/* GCC checks maps in reverse option order and splits at the last '='.
   Match the spelling, not a canonicalized path or a directory component:
   mapped names are data, never include-search or diagnostic paths. */
const char *fe_macro_path(const FeOptions *o, const char *path) {
  if(!o)return path;
  Strs maps=o->macro_prefix_maps;
  for (size_t i=maps.len;i>0;--i) {
    const char *map=maps.data[i-1], *eq=strrchr(map,'=');
    size_t n=(size_t)(eq-map);
    if (!strncmp(map,path,n)) return join(eq+1,path+n);
  }
  return path;
}
const char *fe_source_basename(const char *path) {
  const char *slash=strrchr(path,'/');
  return slash?slash+1:path;
}
static char *quote(const char *s) {
  size_t len = strlen(s);
  char *out = fe_spell_alloc(len * 4 + 3), *w = out;
  *w++ = '"';
  for (; *s; s++) {
    unsigned char c = (unsigned char)*s;
    if (c < 32 || c == 127) {
      *w++ = '\\';
      *w++ = '0' + (c >> 6);
      *w++ = '0' + ((c >> 3) & 7);
      *w++ = '0' + (c & 7);
    } else {
      if (c == '"' || c == '\\')
        *w++ = '\\';
      *w++ = (char)c;
    }
  }
  *w++ = '"';
  *w = 0;
  return out;
}
static const char *stringify(Seq a) {
  size_t len = 0;
  for (PToken *n = a.first; n; n = span_next(a, n))
    len += 2 * strlen(fe_spelling(n->t)) + 1;
  char *out = fe_spell_alloc(len + 3), *w = out;
  *w++ = '"';
  for (PToken *n = a.first; n; n = span_next(a, n)) {
    if (n != a.first && n->t.spaced)
      *w++ = ' ';
    for (const char *c = fe_spelling(n->t); *c; c++) {
      if ((n->t.kind == T_STRING || n->t.kind == T_CHARACTER || n->t.kind == T_COMMENT) &&
          (*c == '"' || *c == '\\'))
        *w++ = '\\';
      if(n->t.kind==T_COMMENT && *c=='\n'){*w++='\\';*w++='n';}
      else *w++ = *c;
    }
  }
  *w++ = '"';
  *w = 0;
  return out;
}
static const char *plain(Tok *d, size_t n);
static bool defined(PP *p, Tok t);
static Seq expand(PP *p, Seq s, unsigned depth);
static inline bool maybe_builtin_spelling(const char *s);
static Seq prescan_arg(PP *p, Seq raw, unsigned depth, bool *borrowed) {
  /* The simple substitution loop can read a validated argument in place.
     Prescan would clear every hide set here, since we reject any identifier
     hidden from itself. Apply that normalization to the copy and leave the
     input untouched. Other callers require normalized tokens in the span.
     Keep the full rescan for conditional operators and depth diagnostics. */
  if (borrowed) *borrowed = false;
  if (depth <= 512 && !p->testing) {
    PToken *v = raw.first;
    for (; v; v = span_next(raw, v)) {
      if ((!borrowed && v->hide) || v->source_token || v->t.pack != p->pack ||
          v->t.x64_isa != p->x64_isa)
        break;
      if (v->t.kind == T_IDENT) {
        /* An expanded compact token may carry an auxiliary record index
           in hash; use the actual identifier hash for the macro filter. */
        uint32_t hash = fe_token_hash(&v->t);
        if (maybe_builtin_spelling(v->t.text) || !hash || macro_filter_hit(p, hash) ||
            (v->hide && has(v->hide, v->t.text)))
          break;
      }
    }
    if (!v) {
      if (borrowed) *borrowed = true;
      return raw;
    }
  }
  ++p->prescan_depth;
  Seq out = expand(p, clone(p, raw), depth);
  --p->prescan_depth;
  /* A completed prescan can carry an unavailable identifier into a later
   * rescan, but its expansion contexts have ended. Do not copy their
   * disabled names to fresh tokens produced by a later invocation. */
  for (PToken *n = out.first; n; n = next_token(n))
    if (n->hide) {
      if (n->t.kind != T_IDENT || !has(n->hide, n->t.text))
        n->hide = NULL;
      else if (n->hide->next)
        n->hide = hide(p, NULL, n->t.text);
    }
  return out;
}
static bool contains(Strs *s, const char *name);
static bool reject_poison(PP *p, Tok t) {
  if (t.kind != T_IDENT || !p->poisoned.len || !contains(&p->poisoned, t.text))
    return false;
  fe_semantic_error(t.loc, "attempt to use poisoned identifier '%s'", t.text);
  return true;
}
static bool reserved_variadic(Tok t) {
  return fe_eq(t, "__VA_ARGS__") || fe_eq(t, "__VA_OPT__");
}
static void diagnose_variadic_spelling(PP *p, Tok t) {
  if (!reserved_variadic(t))
    return;
  if (p->opt->pedantic_errors)
    fe_semantic_error(t.loc, "%s requires a variadic macro replacement list", t.text);
  else
    fe_warn(t.loc, "%s requires a variadic macro replacement list", t.text);
}
static void check_source_token(PP *p, PToken *t) {
  if (t->source_token) {
    if (p->poisoned.len)
      reject_poison(p, t->t);
    if (t->t.kind == T_IDENT && !strncmp(t->t.text, "__V", 3))
      diagnose_variadic_spelling(p, t->t);
    t->source_token = false;
  }
}
static unsigned probe_header(PP *p, Tok op, Seq args, unsigned depth);
static bool header_probe(Tok t) {
  return fe_eq(t, "__has_include") || fe_eq(t, "__has_include_next") ||
         fe_eq(t, "__has_embed");
}

typedef struct {
  Seq raw, expanded;
  bool ready, borrowed;
} Arg;
/* Classify the immutable body once. A parameter inside __VA_OPT__ has
 * the same ordinal as it does in the outer replacement list. */
static inline int replacement_op(Macro *m, const Tok *t) {
  if (t->kind == T_PUNCT) {
    char c = t->text[0];
    /* '%' is the digraph prefix: retain %: and %:%: exactly. */
    if (c == '#' || c == '%') {
      if (fe_token_eq(t, "##"))
        return PP_PASTE;
      if (m->fn && fe_token_eq(t, "#"))
        return PP_STRINGIFY;
    } else if (c == ',' && m->var)
      return PP_COMMA;
    return PP_LITERAL;
  }
  if (!m->fn || t->kind != T_IDENT)
    return PP_LITERAL;
  if (m->var && fe_token_eq(t, "__VA_OPT__"))
    return PP_VA_OPT;
  return param(m, t);
}
/* Prepare substitution multiplicities only when invoked or when eager
   diagnostic validation is needed. #pragma pop_macro can restore a header
   saved before its definition was prepared, so reset the shared parameter
   counters before reconstructing this deterministic recipe. Its operation
   array is allocated once per prepared header and remains live in the TU. */
static void prepare_macro(PP *p, Macro *m) {
  m->ops=m->body_len ? macro_alloc(p,m->body_len*sizeof *m->ops) : NULL;
  m->literal_body=m->simple_program=true;
  m->literals=0;
  m->first_use=m->nargs;
  for (size_t j=0;j<m->nargs;++j) m->params[j].uses=0;
  size_t *next_use=&m->first_use;
  for(size_t j=0;j<m->body_len;++j){
    int op=m->ops[j]=replacement_op(m,m->body+j);
    if(op<0) ++m->literals;
    else if(!m->params[op].uses++){
      *next_use=op;
      next_use=&m->params[op].next;
      *next_use=m->nargs;
    }
    if(op!=PP_LITERAL&&op!=PP_COMMA){
      m->literal_body=false;
      if(op<0)m->simple_program=false;
    }
  }
  m->prepared=true;
}
/* In GNU mode we accept an explicit parameter named __VA_ARGS__ before "...".
 * Comma elision checks the spelling even if substitution uses an earlier slot. */
static bool variadic_param(Macro *m, Tok t) {
  return m->var && fe_eq(t, m->params[m->nargs - 1].name);
}
static Seq repl(PP *p, Macro *m, Arg *a, Tok site, const Tok *ts, const int *ops,
                size_t count, unsigned depth, bool omitted) {
  Seq out = {0};
  bool paste = false;
  for (size_t i = 0; i < count; ++i) {
    Tok t = ts[i];
    fe_token_relocate(&t,site.loc);
    int j = ops[i];
    if (j == PP_LITERAL && !paste) {
      put(p, &out, &t, NULL);
      continue;
    }
    if (j == PP_PASTE) {
      if (!i || i + 1 == count || paste)
        fe_error(t.loc, "misplaced ##");
      paste = true;
      continue;
    }
    /* GNU , ## pack is removed before performing real pastes. In
     * x ## , ## pack, the preceding paste is then against an empty
     * placemarker, leaving x intact instead of trying to form x,. Follow
     * GCC and keep real pasting if another ## follows the pack. */
    bool comma_before_pack = j == PP_COMMA && i + 2 < count &&
                             ops[i + 1] == PP_PASTE && variadic_param(m, ts[i + 2]) &&
                             (i + 3 == count || ops[i + 3] != PP_PASTE);
    if (comma_before_pack && omitted && (m->nargs > 1 || p->opt->gnu)) {
      i += 2;
      paste = false;
      continue;
    }
    Seq part = {0};
    bool nextpaste = j >= 0 && i + 1 < count && ops[i + 1] == PP_PASTE;
    bool stringopt = j == PP_STRINGIFY && i + 1 < count && ops[i + 1] == PP_VA_OPT;
    if (stringopt) {
      t = ts[++i];
      fe_token_relocate(&t,site.loc);
    }
    if (!stringopt && j == PP_STRINGIFY) {
      if (++i == count || (j = ops[i]) < 0)
        fe_error(t.loc, "# expects a macro parameter");
      put_synth(p, &part, t, T_STRING, stringify(a[j].raw));
    } else if (stringopt || j == PP_VA_OPT) {
      if (i + 1 == count || !fe_eq(ts[i + 1], "("))
        fe_error(t.loc, "__VA_OPT__ expects '('");
      size_t start = i + 2, end = start;
      unsigned nesting = 1;
      for (; end < count; end++) {
        if (fe_eq(ts[end], "("))
          ++nesting;
        if (fe_eq(ts[end], ")") && !--nesting)
          break;
      }
      if (end == count)
        fe_error(t.loc, "unclosed __VA_OPT__");
      Arg *va = &a[m->nargs - 1];
      if (!va->ready) {
        va->expanded = prescan_arg(p, va->raw, depth + 1, NULL);
        va->ready = true;
      }
      PToken *noncomment=va->expanded.first;
      while(noncomment && noncomment->t.kind==T_COMMENT)noncomment=span_next(va->expanded,noncomment);
      if (noncomment)
        part = repl(p, m, a, site, ts + start, ops + start, end - start, depth, omitted);
      if (stringopt) {
        Seq visible = {0};
        for (PToken *e = part.first; e; e = next_token(e))
          if (e->t.kind != T_EOF)
            put(p, &visible, &e->t, e->hide);
        part = (Seq){0};
        put_synth(p, &part, t, T_STRING, stringify(visible));
      }
      if (part.first)
        part.first->t.spaced = t.spaced;
      i = end;
    } else if (j >= 0) {
      /* A present GNU pack is substituted raw (including its original
       * leading whitespace), then rescanned without pasting it to the comma.
       * Thus an explicit empty argument keeps the comma, as does a nonempty
       * argument that later expands to nothing. */
      bool comma_pack = paste && !nextpaste && i >= 2 && ops[i - 2] == PP_COMMA &&
                        variadic_param(m, t);
      if (comma_pack)
        paste = false;
      if (paste || nextpaste || comma_pack) {
        for(PToken *u=a[j].raw.first;u;u=span_next(a[j].raw,u))
          if(u->t.kind!=T_COMMENT)put(p, &part, &u->t, u->hide);
      }
      else {
        if (!a[j].ready) {
          a[j].expanded = prescan_arg(p, a[j].raw, depth + 1, NULL);
          a[j].ready = true;
        }
        Seq arg = a[j].expanded;
        if (arg.first) {
          size_t an = seq_len(arg);
          PToken *dest = span_add(p, &out, an);
          memcpy(dest, arg.first, an * sizeof *dest);
          /* Definitions and prescans produce nonsource tokens. Identity
             prescans admitted above explicitly require that fact too. */
          dest[0].t.spaced = t.spaced;
          continue;
        }
      }
      if (comma_pack && !part.first)
        continue;
      if (part.first && !comma_pack)
        part.first->t.spaced = t.spaced;
    } else
      put(p, &part, &t, NULL);
    /* T_EOF in a replacement is an internal placemarker, not lexer EOF. */
    if (!part.first)
      put_synth(p, &part, t, T_EOF, "");
    if (paste) {
      PToken *l = out.last, *r = part.first;
      if (l->t.kind == T_EOF) {
        if (comma_before_pack)
          r->t.spaced = l->t.spaced;
        l->t = r->t;
        l->hide = r->hide;
      } else if (r->t.kind != T_EOF) {
        PpScratch scratch;
        const char *left = fe_spelling(l->t);
        char *word = scratch_concat(&scratch, left, strlen(left), false, fe_spelling(r->t));
        Tokens lex = fe_lex_mode("<paste>", word,p->opt->assembler_cpp);
        if (lex.len < 2 || lex.data[0].kind == T_EOF ||
            (lex.data[1].kind != T_EOF &&
             !(lex.data[1].kind == T_NL && lex.len == 3))) {
          if (!p->opt->assembler_cpp)
            fe_error(t.loc, "invalid paste: %s", word);
          /* GAS identifiers can be assembled from CPP identifier and
             backslash parameter tokens. GCC's assembler CPP preserves an
             invalid paste as adjacent preprocessing tokens. */
          scratch_release(&scratch, word);
          r->t.spaced=false;
          free(lex.data);
          paste=false;
          append(p,&out,part);
          continue;
        }
        /* Relexed tokens own their spellings, including the raw UCN form. */
        scratch_release(&scratch, word);
        l->t = synth(l->t, lex.data[0].kind, lex.data[0].text);
        l->t.has_spelling=lex.data[0].has_spelling;
        free(lex.data);
        l->hide = common(p, l->hide, r->hide);
        reject_poison(p, l->t);
        diagnose_variadic_spelling(p, l->t);
      }
      part.first = next_token(r);
      part.capacity = part.first ? seq_len(part) : 0;
      if (!part.first)
        part.last = NULL;
      paste = false;
    }
    append(p,&out, part);
  }
  return out;
}
static char *destring(PpScratch *scratch, Tok t) {
  const char *q = strchr(t.text, '"');
  if (t.kind != T_STRING || !q)
    fe_error(t.loc, "pragma expects a string literal");
  size_t len = strlen(q);
  if (len < 2 || q[len - 1] != '"')
    fe_error(t.loc, "invalid pragma string");
  char *out = scratch_buffer(scratch, len - 2), *w = out;
  for (size_t i = 1; i + 1 < len; i++) {
    if (q[i] == '\\' && (q[i + 1] == '\\' || q[i + 1] == '"'))
      ++i;
    *w++ = q[i];
  }
  *w = 0;
  return out;
}
static unsigned alignment(Tok t) {
  const char *s = t.text;
  for (unsigned i = 0; i < 6; i++)
    if (fe_eq(t, num(i ? 1u << (i - 1) : 0)))
      return i ? 1u << (i - 1) : 0;
  fe_error(t.loc, "invalid #pragma pack alignment: %s", s);
}
static void from_string(PP *,const char *);
/* Track actual ISA permissions separately from predefines: a command-line
 * macro alone must never turn on an instruction on a baseline function. */
static const struct {const char *name,*macro;unsigned bit;} x64_options[]={
  {"crc32","__CRC32__",FE_X64_CRC32},{"bmi","__BMI__",FE_X64_BMI},{"bmi2","__BMI2__",FE_X64_BMI2},
  {"fma","__FMA__",FE_X64_FMA},
  {"aes","__AES__",FE_X64_AES},{"pclmul","__PCLMUL__",FE_X64_PCLMUL},
};
static void set_x64_isa(PP *p,unsigned isa) {
  /* FMA3 requires AVX state even though AIR otherwise defaults to SSE.
     -march permissions live in this same mask, so push_options/pop_options
     and reset_options save and restore the matching predefines too. */
  if(p->opt->x64_no_avx)isa&=~(unsigned)FE_X64_FMA;
  if(p->opt->no_sse || p->opt->no_sse2 || p->opt->target!=FE_TARGET_X86_64)
    isa &= ~(unsigned)(FE_X64_AES | FE_X64_PCLMUL);
  unsigned changed=p->x64_isa^isa;p->x64_isa=(unsigned char)isa;
  for(size_t i=0;i<sizeof x64_options/sizeof *x64_options;i++){
    unsigned bit=x64_options[i].bit;
    if(!(changed&bit))continue;
    const char *name=x64_options[i].macro;
    if(isa&bit)from_string(p,join(name," 1"));
    else remove_macro(p,name);
  }
}
/* File-scope changes are emitted as sparse pragma markers. Normal tokens
 * stay compact; predefines change only at real preprocessing events. */
static void set_x64_xf(PP *p,uint32_t m){
  static const char *const names[]={"__SSE2__",
#define FE_X86_FEATURE(key,name,parent) "__" #key "__",
#include "../x86_extra_features.def"
#undef FE_X86_FEATURE
  };
  uint32_t changed=p->x64_xf^m;p->x64_xf=m;
  for(unsigned j=0;j<FE_XF_COUNT;j++)if(changed&(1u<<j)){
    if(m&(1u<<j))from_string(p,join(names[j]," 1"));else remove_macro(p,names[j]);
  }
}
/* Apply only a completely recognized option list; never enable a subset of
 * a target string that names additional unimplemented features. */
static bool x64_option_list(PP *p,unsigned *isa,uint32_t *xf,const char *s){
  for(;;){
    const char *end=strchr(s,',');
    size_t n=end?(size_t)(end-s):strlen(s);
    bool disable=n>3&&!strncmp(s,"no-",3);
    if(disable){s+=3;n-=3;}
    unsigned bit=0;
    for(size_t i=0;i<sizeof x64_options/sizeof *x64_options;i++){
      const char *name=x64_options[i].name;
      if(strlen(name)==n&&!strncmp(s,name,n)){bit=x64_options[i].bit;break;}
    }
    /* GCC intrinsic headers often spell the x86-64 SSE2 prerequisite. */
    bool baseline=!disable&&n==4&&!memcmp(s,"sse2",4)&&!p->opt->no_sse&&!p->opt->no_sse2;
    int xi=fe_xf_index(s,n);
    if(!bit&&!baseline&&xi<0)return false;
    if(xi>=0)*xf=xf_set(*xf,(unsigned)xi,!disable);
    *isa=disable?*isa&~bit:*isa|bit;
    if(xi>=0&&!(*xf&(1u<<FE_XF_FMA)))*isa&=~(unsigned)FE_X64_FMA;
    if(!end)return true;
    s=end+1;
  }
}
static bool x64_pragma(PP *p,Tok *v,size_t n,SrcLoc loc) {
  if(p->opt->assembler_cpp||p->testing||n<2||!fe_eq(v[0],"GCC"))return false;
  uint32_t before=p->x64_xf;
  bool push=fe_eq(v[1],"push_options"),pop=fe_eq(v[1],"pop_options");
  bool reset=fe_eq(v[1],"reset_options");
  if(push||pop||reset){
    if(n!=2)fe_error(loc,"unexpected arguments to #pragma GCC %s",v[1].text);
    if(push){
      X64OptionEntry *save=pp_lifetime_alloc(p,sizeof(*save));
      *save=(X64OptionEntry){.isa=p->x64_isa,.xf=p->x64_xf,.next=p->x64_options};p->x64_options=save;
    }else if(pop){
      if(!p->x64_options)fe_warn(loc,"#pragma GCC pop_options has no matching push_options");
      else {set_x64_isa(p,p->x64_options->isa);set_x64_xf(p,p->x64_options->xf);p->x64_options=p->x64_options->next;}
    }else {set_x64_isa(p,p->opt->x64_isa);set_x64_xf(p,p->opt->x64_subfeatures);}
    return before!=p->x64_xf; /* the option stack was updated here; no target token */
  }
  if(n<5||!fe_eq(v[1],"target")||!fe_eq(v[2],"(")||!fe_eq(v[n-1],")"))return false;
  uint32_t xf=p->x64_xf;unsigned isa=p->x64_isa;
  for(size_t i=3;i<n-1;i+=2){
    if(v[i].kind!=T_STRING)return false;
    PpScratch scratch;
    char *option = destring(&scratch, v[i]);
    bool valid = x64_option_list(p,&isa,&xf,option);
    scratch_release(&scratch, option);
    if(!valid)return false;
    if(i+1==n-1){set_x64_isa(p,isa);set_x64_xf(p,xf);return true;}
    if(!fe_eq(v[i+1],","))return false;
  }
  return false;
}
static void pragma(PP *p, Tok *v, size_t n, SrcLoc loc) {
  if (!n)
    return;
  if (fe_eq(v[0], "once")) {
    if (p->has_active_key)
      once_add(p, p->active_key);
    return;
  }
  if (n >= 2 && fe_eq(v[0], "GCC") && fe_eq(v[1], "poison")) {
    for (size_t i = 2; i < n; ++i) {
      if (v[i].kind != T_IDENT) {
        fe_semantic_error(loc, "invalid '#pragma GCC poison' directive");
        break;
      }
      if (!contains(&p->poisoned, v[i].text))
        fe_strpush(&p->poisoned, v[i].text);
      if (remove_macro(p, v[i].text))
        fe_warn(loc, "poisoning existing macro '%s'", v[i].text);
    }
    return;
  }
  bool push = fe_eq(v[0], "push_macro"), pop = fe_eq(v[0], "pop_macro");
  if (push || pop) {
    if (n != 4 || !fe_eq(v[1], "(") || v[2].kind != T_STRING ||
        !fe_eq(v[3], ")"))
      fe_error(loc, "malformed macro save/restore pragma");
    PpScratch scratch;
    char *name = destring(&scratch, v[2]);
    Macro *existing = find_macro(p, name);
    if (push) {
      SavedMacro *m = pp_lifetime_alloc(p,sizeof *m);
      m->name = scratch_take(&scratch, name);
      m->definition = existing;
      m->next = p->saved;
      p->saved = m;
    } else {
      SavedMacro **s = &p->saved;
      while (*s && strcmp((*s)->name, name))
        s = &(*s)->next;
      if (*s) {
        SavedMacro *old = *s;
        *s = old->next;
        remove_macro(p, name);
        if (old->definition) {
          Macro *restore = macro_alloc(p,sizeof *restore);
          *restore = *old->definition;
          install(p, restore);
        }
      }
      scratch_release(&scratch, name);
    }
    return;
  }
  if (!fe_eq(v[0], "pack"))
    return; /* Unknown pragmas have no effect. */
  if (n < 3 || !fe_eq(v[1], "(") || !fe_eq(v[n - 1], ")"))
    fe_error(loc, "malformed #pragma pack");
  size_t i = 2, end = n - 1;
  if (i == end) {
    p->pack = 0;
    return;
  }
  push = fe_eq(v[i], "push");
  pop = fe_eq(v[i], "pop");
  if (!push && !pop) {
    if (i + 1 != end)
      fe_error(loc, "unexpected arguments to #pragma pack");
    if (fe_eq(v[i], "show"))
      fe_warn(loc, "current packing cap %u", p->pack);
    else
      p->pack = alignment(v[i]);
    return;
  }
  i++;
  const char *name = NULL;
  bool set = false;
  unsigned val = 0;
  for (; i < end;) {
    if (!fe_eq(v[i++], ",") || i == end)
      fe_error(loc, "bad #pragma pack argument list");
    if (v[i].kind == T_IDENT && !name && !set)
      name = v[i++].text;
    else {
      if (set || i + 1 != end)
        fe_error(loc, "bad #pragma pack alignment");
      val = alignment(v[i++]);
      set = true;
    }
  }
  if (push) {
    PackEntry *save = pp_lifetime_alloc(p,sizeof *save);
    save->next = p->packs;
    save->value = p->pack;
    save->name = name;
    p->packs = save;
  } else {
    PackEntry *entry = p->packs;
    while (entry && name && (!entry->name || strcmp(entry->name, name)))
      entry = entry->next;
    if (!entry) {
      fe_warn(loc, "#pragma pack(pop) has no matching push");
      return;
    }
    p->pack = entry->value;
    p->packs = entry->next;
  }
  if (set)
    p->pack = val;
}
static bool named(Tok t, const char *s) {
  size_t len = strlen(s);
  return fe_eq(t, s) ||
         (strlen(t.text) == len + 4 && !strncmp(t.text, "__", 2) &&
          !strncmp(t.text + 2, s, len) && !strcmp(t.text + len + 2, "__"));
}
/* An invalid availability query makes this #if invalid, not the next
 * independent directive. Skip expression evaluation on this line so that
 * leftover tokens do not cause a second, fatal arithmetic diagnostic. */
static bool attribute_probe(Tok op) {
  return fe_eq(op, "__has_c_attribute") || fe_eq(op, "__has_cpp_attribute");
}
static unsigned bad_attribute_probe(PP *p, Tok op, const char *why) {
  if (p->testing != TEST_IF)
    fe_error(op.loc, "%s %s", op.text, why);
  fe_semantic_error(op.loc, "%s %s", op.text, why);
  p->invalid_if = true;
  return 0;
}
/* Keep this allowlist in step with implementations, not merely parsable
 * spellings. In particular SIMD vector_size is not an implemented GNU ABI. */
static unsigned feature(PP *p, Tok op, Seq a) {
  PToken *v = a.first;
  /* GCC also accepts the C++ spelling in C; it queries this frontend's
     implemented C attribute semantics, not a C++ language capability. */
  bool cattribute = attribute_probe(op);
  if (!v || v->t.kind != T_IDENT) {
    if (cattribute)
      return bad_attribute_probe(p, op, "requires an identifier");
    return 0;
  }
  bool gnu = false, foreign = false, clang_scope = false;
  if (next_token(v) && fe_eq(next_token(v)->t, "::")) {
    gnu = named(v->t, "gnu");
    clang_scope = fe_eq(v->t, "clang");
    foreign = !gnu;
    v = next_token(next_token(v));
  }
  if (!v || next_token(v) || v->t.kind != T_IDENT) {
    if (cattribute)
      return bad_attribute_probe(p, op, !v || v->t.kind != T_IDENT
            ? "identifier required after scope" : "expects a single attribute token");
    return 0;
  }
  if (foreign)
    return cattribute && clang_scope && named(v->t,"musttail") && p->opt->native_musttail;
  Tok t = v->t;
  if (!gnu && fe_eq(t,"c_countof")) {
    if (fe_eq(op,"__has_feature"))return p->opt->c2y;
    if (fe_eq(op,"__has_extension"))return p->opt->c2y||!p->opt->pedantic_errors;
  }
  if (fe_eq(op, "__has_builtin")) {
    if (gnu || t.text[0] != '_' || t.text[1] != '_')
      return 0;
    switch (t.text[2]) {
    case 's': {
      unsigned width;
      return !strncmp(t.text, "__sync_", 7) && fe_sync_suffix(t.text + 7, &width);
    }
    case 'a': {
      unsigned width;
      const char *name;
      return !strncmp(t.text, "__atomic_", 9) &&
             fe_atomic_suffix(t.text + 9, &name, &width) != FE_ATOMIC_FORM_NONE;
    }
    case 'b': {
      if (strncmp(t.text, "__builtin_", 10))
        return 0;
      const char *s = t.text + 10;
      switch (s[0]) {
      case '_':
        return !strcmp(s, "__clear_cache");
      case 'C':
        return !strcmp(s, "COLUMN");
      case 'F':
        return !strcmp(s, "FILE") || !strcmp(s, "FILE_NAME") ||
               !strcmp(s, "FUNCTION");
      case 'L':
        return !strcmp(s, "LINE");
      case 'a':
        if (!strcmp(s, "abs") || !strcmp(s, "alloca") ||
            !strcmp(s, "assume_aligned"))
          return 1;
        if (!strncmp(s, "air_", 4)) {
          /* The canonical builtin (and the old private spelling retained for
             preprocessed sources) describe an ABI capability, not output mode. */
          if (!strcmp(s + 4, "llvm_va_arg"))
            return p->opt->target == FE_TARGET_X86_64;
          if (fe_posit_repr_builtin_suffix(s, NULL))
            return p->opt->posit_types != 0;
          return 0;
        }
        return fe_overflow_builtin_suffix(s);
      case 'b':
        return fe_bit_intrinsic_suffix(s, NULL, NULL) != FE_BIT_NONE;
      case 'c':
        if (!strcmp(s, "c23_va_start") || !strcmp(s, "choose_expr") ||
            !strcmp(s, "clear_padding") || !strcmp(s, "constant_p"))
          return 1;
        if (!strncmp(s, "cimag", 5) || !strncmp(s, "creal", 5))
          return fe_float_width_suffix(s + 5, NULL);
        return fe_bit_intrinsic_suffix(s, NULL, NULL) != FE_BIT_NONE;
      case 'e':
        if (!strncmp(s, "expect", 6))
          return !s[6] || !strcmp(s + 6, "_with_probability");
        return !strcmp(s, "extract_return_addr");
      case 'f':
        if (!strncmp(s, "fabs", 4))
          return fe_float_width_suffix(s + 4, NULL);
        if (!strcmp(s, "fpclassify") || !strcmp(s, "frame_address"))
          return 1;
        return fe_bit_intrinsic_suffix(s, NULL, NULL) != FE_BIT_NONE;
      case 'h':
        if (!strcmp(s, "has_attribute"))
          return 1;
        if (!strncmp(s, "huge_val", 8))
          return fe_float_width_suffix(s + 8, NULL);
        return 0;
      case 'i':
        if (!strncmp(s, "ia32_", 5)) {
          const char *x = s + 5;
          const FeWmmOp *w=fe_wmm_find(x);
          if(w)return (p->x64_isa & w->isa)!=0;
          switch (x[0]) {
          case 'a':
          case 's':
            return fe_x64_carry_suffix(x) != 0;
          case 'b':
          case 'p':
          case 't': {
            if (x[0] == 'b' && fe_bit_ia32_suffix(x, NULL, NULL)) return 1;
            if (x[0] == 'p' && !strcmp(x, "pause")) return 1;
            unsigned bmi = fe_x64_bmi_suffix(x);
            return bmi && (p->x64_isa & fe_x64_bmi_isa(bmi));
          }
          case 'c':
            return fe_x64_crc32_suffix(x) ? (p->x64_isa & FE_X64_CRC32) != 0 : 0;
          case 'm':
            return !strcmp(x, "movntdq") ? (!p->opt->no_sse && !p->opt->no_sse2)
                                         : 0;
          case 'r':
            return fe_x64_counter_suffix(x) || fe_x64_rotate_suffix(x) ||
                   fe_x64_flags_suffix(x);
          case 'w':
            return fe_x64_flags_suffix(x) != 0;
          default:
            return 0;
          }
        }
        return !strcmp(s, "inff") || !strcmp(s, "isnan") ||
               !strcmp(s, "isfinite") || !strcmp(s, "isinf") ||
               !strcmp(s, "isinf_sign") || fe_quiet_cmp_suffix(s);
      case 'l':
        if (!strcmp(s, "labs") || !strcmp(s, "llabs") || !strcmp(s, "longjmp"))
          return 1;
        return fe_math_builtin_suffix(s, NULL) != 0;
      case 'm':
        if (!strcmp(s, "malloc") || !strcmp(s, "memrchr"))
          return 1;
        return fe_memory_builtin_suffix(s) || fe_overflow_builtin_suffix(s);
      case 'n':
        return !strcmp(s, "nanf") || fe_math_builtin_suffix(s, NULL) != 0;
      case 'o':
        return !strcmp(s, "offsetof") || !strcmp(s, "object_size");
      case 'p':
        if (!strcmp(s, "prefetch") || !strcmp(s, "printf"))
          return 1;
        return fe_bit_intrinsic_suffix(s, NULL, NULL) != FE_BIT_NONE;
      case 'r':
        return !strcmp(s, "rawmemchr") || !strcmp(s, "return_address");
      case 's':
        if (!strcmp(s, "setjmp") || fe_signbit_suffix(s,NULL))
          return 1;
        return fe_memory_builtin_suffix(s) || fe_string_builtin_suffix(s) ||
               fe_overflow_builtin_suffix(s) ||
               fe_bit_intrinsic_suffix(s, NULL, NULL) != FE_BIT_NONE;
      case 't':
        return !strcmp(s, "types_compatible_p");
      case 'u':
        return !strcmp(s, "unreachable") || fe_overflow_builtin_suffix(s);
      case 'v':
        if (s[1] != 'a' || s[2] != '_')
          return 0;
        if (!strcmp(s + 3, "arg"))
          return p->opt->target == FE_TARGET_X86_64;
        return !strcmp(s + 3, "start") || !strcmp(s + 3, "copy") ||
               !strcmp(s + 3, "end");
      default:
        return 0;
      }
    }
    default:
      return 0;
    }
  }
  if (fe_eq(op, "__has_attribute") || (gnu && cattribute)) {
    if(named(t,"musttail")||named(t,"preserve_none"))return p->opt->native_musttail;
    return named(t,"hot") || named(t,"cold") || named(t,"cleanup") || named(t,"deprecated") || named(t, "packed") || named(t, "aligned") || named(t, "mode") || named(t,"section") || named(t,"used") || named(t,"retain") || named(t,"weak") || named(t,"alias") || named(t,"uninitialized") || named(t,"gnu_inline") || named(t,"visibility") || named(t,"noipa") || named(t,"unused") || named(t,"constructor") || named(t,"destructor");
  }
  if (cattribute) {
    /* Recognition for argument/placement diagnostics does not by itself
       implement the control-flow semantics of [[noreturn]]. */
    FeAttrKind kind=fe_standard_attr(t);
    if(kind!=ATTR_NONE&&kind!=ATTR_NORETURN)return 202311;
  }
  return 0;
}
/* Like Clang's token-kind query, this examines the literal operand before
 * macro prescan. It does not report whether an identifier names a macro. */
static unsigned is_identifier(PP *p, Tok op, Seq args) {
  if (!args.first || next_token(args.first))
    fe_error(op.loc, "__is_identifier requires exactly one token");
  Tok t=args.first->t;
  if (t.kind!=T_IDENT) return 0;
  static const char *const base[]={
    "auto","break","case","char","const","continue","default","do",
    "double","else","enum","extern","float","for","goto","if","int",
    "long","register","return","short","signed","sizeof","static","struct",
    "switch","typedef","union","unsigned","void","volatile","while",
    "__asm","__asm__","__inline","__inline__","__restrict","__restrict__",
    "__typeof","__typeof__","__typeof_unqual","__typeof_unqual__","__alignof","__alignof__","__attribute","__attribute__",
    "_Alignas","_Alignof","_Atomic","_Bool","_Complex","_Generic","_Noreturn",
    "_Static_assert","_Thread_local","_BitInt","_Countof","_Imaginary","_Float16",
    "_Decimal32","_Decimal64","_Decimal128","__thread","__extension__",
    "__const","__const__","__volatile","__volatile__","__signed","__signed__",
    "__real","__real__","__imag","__imag__","__complex","__complex__",NULL};
  static const char *const newer[]={
    "alignas","alignof","bool","constexpr","false","nullptr","static_assert",
    "thread_local","true","typeof","typeof_unqual",NULL};
  for (size_t j=0;base[j];j++) if (fe_eq(t,base[j])) return 0;
  if (p->opt->c23)
    for (size_t j=0;newer[j];j++) if (fe_eq(t,newer[j])) return 0;
  if (fe_bare_inline(p->opt) && fe_eq(t,"inline")) return 0;
  if (p->opt->standard_year>=1999 && fe_eq(t,"restrict")) return 0;
  if ((fe_bare_asm(p->opt) && fe_eq(t,"asm")) ||
      (fe_bare_typeof(p->opt) && fe_eq(t,"typeof"))) return 0;
  return 1;
}
static bool operator_feature(Tok t) {
  return fe_eq(t, "__is_identifier") || fe_eq(t, "__has_attribute") || fe_eq(t, "__has_c_attribute") ||
         fe_eq(t, "__has_cpp_attribute") || fe_eq(t, "__has_builtin") || fe_eq(t, "__has_feature") ||
         fe_eq(t, "__has_extension");
}
/* A computed embed operand can get either delimiter from a macro. First
 * stop at the lexical close in the common case; expand that bounded slice;
 * then locate the real close in the resulting stream. If an open delimiter
 * was introduced by replacement, extend the slice without repeating macro
 * side effects in the part already expanded. */
static Seq computed_embed_operand(PP *p, Tok op, PToken *start, PToken **next,
                                  unsigned depth) {
  Seq raw = {0};
  PToken *raw_close = start;
  size_t level = 0;
  for (; raw_close; raw_close = next_token(raw_close)) {
    Tok t = raw_close->t;
    if (fe_eq(t, "("))
      ++level;
    else if (fe_eq(t, ")")) {
      if (!level)
        break;
      --level;
    }
    put(p, &raw, &t, raw_close->hide);
  }
  int old = p->testing;
  p->testing = TEST_EMBED;
  Seq expanded = expand(p, raw, depth + 1);
  PToken *prev = NULL, *end = expanded.first;
  level = 0;
  bool tail_expanded = false;
  for (;;) {
    for (; end; end = next_token(end)) {
      if (fe_eq(end->t, "("))
        ++level;
      else if (fe_eq(end->t, ")")) {
        if (!level)
          break;
        --level;
      }
      prev = end;
    }
    if (end || !raw_close || tail_expanded || !level)
      break;
    Seq tail = {0};
    for (PToken *n = raw_close; n; n = next_token(n))
      put(p, &tail, &n->t, n->hide);
    tail = expand(p, tail, depth + 1);
    size_t old_len = seq_len(expanded);
    append(p,&expanded, tail);
    prev = old_len ? expanded.first + old_len - 1 : NULL;
    end = tail.first ? expanded.first + old_len : NULL;
    tail_expanded = true;
  }
  p->testing = old;
  if (!end) {
    if (!raw_close || tail_expanded)
      fe_error(op.loc, "unterminated %s", op.text);
    *next = next_token(raw_close);
    return expanded;
  }
  if (!tail_expanded && raw_close)
    span_end(expanded.last + 1, raw_close);
  *next = next_token(end);
  if (!prev)
    return (Seq){0};
  span_end(end, NULL);
  return (Seq){expanded.first, prev, (size_t)(prev - expanded.first + 1)};
}

static const char months[] = "JanFebMarAprMayJunJulAugSepOctNovDec";
/* Read the epoch only when a translation actually expands a clock macro. */
static void clock_strings(PP *p, SrcLoc at) {
  if (p->date_text)
    return;
  time_t now = time(NULL);
  const char *epoch = getenv("SOURCE_DATE_EPOCH");
  if (epoch) {
    uintmax_t value = 0;
    const uintmax_t limit = UINT64_C(253402300799);
    const char *q = epoch;
    bool valid = *q != 0;
    for (; valid && *q; ++q) {
      if (*q < '0' || *q > '9' || value > (limit - (unsigned)(*q - '0')) / 10)
        valid = false;
      else
        value = value * 10 + (unsigned)(*q - '0');
    }
    if (valid && (uintmax_t)(time_t)value != value)
      valid = false;
    if (valid)
      now = (time_t)value;
    else {
      fe_semantic_error(at, "environment variable 'SOURCE_DATE_EPOCH' must expand to a non-negative integer less than or equal to 253402300799");
      epoch = NULL;
    }
  }
  /* GCC uses the file's actual mtime for __TIMESTAMP__, but SOURCE_DATE_EPOCH
     fixes __DATE__ and __TIME__ to UTC independently of the source file. */
  struct tm *tm = epoch ? gmtime(&now) : localtime(&now);
  if (!tm) {
    p->date_text = quote("Jan  1 1970");
    p->time_text = quote("00:00:00");
    return;
  }
  char b[80];
  snprintf(b, sizeof b, "%.3s %2d %04d", months + tm->tm_mon * 3,
           tm->tm_mday, 1900 + tm->tm_year);
  p->date_text = quote(b);
  snprintf(b, sizeof b, "%02d:%02d:%02d", tm->tm_hour, tm->tm_min, tm->tm_sec);
  p->time_text = quote(b);
}

static const char *source_timestamp(PP *p) {
  if (p->timestamp)
    return p->timestamp;
  static const char days[] = "SunMonTueWedThuFriSat";
  struct stat st;
  struct tm *tm = p->physical_path && !stat(p->physical_path, &st)
                    ? localtime(&st.st_mtime) : NULL;
  if (!tm)
    return p->timestamp = quote("??? ??? ?? ??:??:?? ????");
  char b[80];
  snprintf(b, sizeof b, "%.3s %.3s %2d %02d:%02d:%02d %04d",
           days + tm->tm_wday * 3, months + tm->tm_mon * 3, tm->tm_mday,
           tm->tm_hour, tm->tm_min, tm->tm_sec, 1900 + tm->tm_year);
  return p->timestamp = quote(b);
}

static Tok printable_pragma(PP *p, Tok at, Tok *v, size_t n, unsigned depth) {
  /* These directives already performed their entire preprocessing action. */
  if (!p->opt->emit_pragmas || p->testing || !n || fe_eq(v[0], "once") ||
      fe_eq(v[0], "push_macro") || fe_eq(v[0], "pop_macro") ||
      (n >= 2 && fe_eq(v[0], "GCC") && fe_eq(v[1], "poison")))
    return (Tok){0};
  if (fe_eq(v[0], "omp") || fe_eq(v[0], "acc")) {
    Seq expanded = expand(p, seq(p, v + 1, n - 1), depth + 1);
    Tokens t = {0};
    fe_push(&t, v[0]);
    for (PToken *e = expanded.first; e; e = next_token(e))
      fe_push(&t, e->t);
    if (t.len > 1)
      t.data[1].spaced = true;
    Tok result = synth(at, T_PRAGMA, plain(t.data, t.len));
    free(t.data);
    return result;
  }
  return synth(at, T_PRAGMA, plain(v, n));
}

static Tok handle_pragma(PP *p,Tok at,Tok *v,size_t n,unsigned depth) {
  /* State-changing pragmas need replayable stacks, not just output tokens.
     The first format deliberately does not admit those prefixes. */
  if(p->pch && n && !fe_eq(v[0],"once")){
    if(!p->testing)pch_pragma_mode(p);
    bool gcc=n>=2 && fe_eq(v[0],"GCC");
    if(gcc && (fe_eq(v[1],"push_options")||fe_eq(v[1],"pop_options")||
               fe_eq(v[1],"reset_options")||fe_eq(v[1],"target")) && !p->testing)
      pch_target(p,at,v,n);
    else if(!(gcc && (fe_eq(v[1],"system_header")||fe_eq(v[1],"diagnostic")||fe_eq(v[1],"visibility"))))
      fe_error(at.loc,"unsupported pragma in AIR PCH prefix: %s",v[0].text);
  }
  /* LLVM output uses ordinary FP instructions, not constrained intrinsics.
     Both active #pragma and macro-expanded _Pragma enter here. */
  if(p->opt->fp_contract&&!p->testing&&n>=2&&fe_eq(v[0],"STDC")&&
     (fe_eq(v[1],"FP_CONTRACT")||fe_eq(v[1],"FENV_ROUND")||
      (fe_eq(v[1],"FENV_ACCESS")&&n>=3&&fe_eq(v[2],"ON"))))
    fe_error(at.loc,"-ffp-contract=on cannot be combined with STDC FP_CONTRACT or floating environment pragmas");
  if(p->opt->reject_fp_env_pragmas&&!p->testing&&n>=2&&fe_eq(v[0],"STDC")&&
     ((fe_eq(v[1],"FENV_ACCESS")&&n>=3&&fe_eq(v[2],"ON"))||fe_eq(v[1],"FENV_ROUND")))
    fe_error(at.loc,"LLVM emission does not support STDC floating-point environment pragmas");
  if(n==2&&fe_eq(v[0],"GCC")&&fe_eq(v[1],"system_header")){
    if(!p->primary_source)p->system_header=true;
    return printable_pragma(p,at,v,n,depth);
  }
  bool target=x64_pragma(p,v,n,at.loc);
  if(target&&p->opt->parse_target_pragmas){Tok t=synth(at,T_X64_TARGET_PRAGMA,"GCC target option");fe_token_set_hash(&t,p->x64_xf);return t;}
  if(!target)pragma(p,v,n,at.loc);
  return printable_pragma(p,at,v,n,depth);
}
static void warn_expansion_to_defined(PP *p, Tok t) {
  const FeOptions *o = p->opt;
  /* Replacement tokens are marked even when a paste formed the operator.
   * Source 'defined' inside a normal directive is not a macro expansion. */
  if (!fe_token_expansion_column(&t) || p->system_header || o->quiet || o->warn_expansion_to_defined < 0 ||
      !(o->warn_expansion_to_defined || o->wextra || o->warn_pedantic ||
        o->pedantic_errors))
    return;
  const char *msg = "this use of 'defined' may not be portable [-Wexpansion-to-defined]";
  int severity = o->expansion_to_defined_severity;
  if (severity > 0 || (!severity && (o->werror || o->pedantic_errors)))
    fe_semantic_error(t.loc, "%s", msg);
  else
    fe_group_warn(t.loc, -1, "%s", msg);
}
/* A cheap *negative* filter for builtin expansion, not a classifier of C
   keywords. Only these spelling families can reach the expansion operators
   below. Ordinary reserved identifiers (__attribute__, __builtin_*, etc.)
   must still traverse source diagnostics and macro lookup. Matching a prefix
   remains inconclusive: the operator uses the full spelling. */
static inline bool maybe_builtin_spelling(const char *s) {
  if (s[0] != '_') return false;
  if (s[1] != '_') return s[1] == 'P';
  switch (s[2]) {
    case 'h': return s[3] == 'a';
    case 'i': return s[3] == 's';
    case 'L': case 'C': case 'F': case 'B': case 'I': return true;
    default: return false;
  }
}
/* A nested prescan still needs spans (and hidesets). Once the outer
   rescan finalizes a token, ordinary C output can consume it immediately;
   no later rescan can alter a token already emitted. Preserve diagnostic
   ordering by deferring lone-quote diagnostics until after expansion. */
typedef struct { Tokens *out; size_t first_quote; } ExpandSink;
static inline void sink_append(ExpandSink *s,const Tok *t) {
  if(t->kind==T_PUNCT && (t->text[0] == '\'' || t->text[0] == '"') && s->first_quote==SIZE_MAX)
    s->first_quote=s->out->len;
  *fe_append_token(s->out)=*t;
}
static inline void sink_put(PP *p,ExpandSink *s,Seq *out,const Tok *t,Hidden *hide){
  if(s)sink_append(s,t);else put(p,out,t,hide);
}
static inline void sink_synth(PP *p,ExpandSink *s,Seq *out,Tok t,TokenKind k,const char *text){
  t=synth(t,k,text);sink_put(p,s,out,&t,NULL);
}
/* Copy straight into the rescan span before stamping invocation metadata.
   A substituted argument keeps its own location, a literal takes the site's. */
static inline void expansion_token(PToken *dst, const Tok *src, Hidden *hide,
                                   const Tok *site, unsigned line, unsigned column,
                                   bool spaced, bool literal, uint32_t *zero_record) {
  dst->t = *src;
  if (literal) dst->t.loc = site->loc;
  /* A simple replacement often has several punctuation tokens. All with
     zero payload and this end position use the same immutable aux record.
     Store its index plus one, never a pointer across table growth. */
  if (fe_token_hash(src)==0 && (line||column) &&
      (line!=dst->t.loc.line || column!=dst->t.loc.column)) {
    if (!*zero_record) *zero_record=fe_token_expansion_intern(0,line,column)+1;
    dst->t.hash=*zero_record-1;
    dst->t.expansion_kind=FE_EXP_AUX;
  } else fe_token_set_expansion(&dst->t,line,column);
  dst->t.system_header |= site->system_header;
  dst->t.spaced = spaced;
  dst->hide = hide;
  dst->source_token = false;
}
/* Keep production of a macro's replacement span separate from the
   common token-consumer loop. The enclosing scan owns its continuation;
   the invoker returns the next unread token (in the replacement or caller). */
static PToken *substitute_macro(PP *p, Macro *m, PToken *n,PToken *rest,Tok t,unsigned depth) {
  if (!m->prepared) prepare_macro(p,m);
  /* Each invocation owns these spans across nested argument prescans.
     Four or fewer parameters need no temporary heap allocation. */
  Arg inline_args[4], *a = NULL;
  Hidden *h = n->hide;
  bool omitted = false;
  Tok expansion_end=t;
  if (m->fn) {
    size_t slots = m->nargs;
    if (slots <= sizeof inline_args / sizeof *inline_args) {
      a = inline_args;
      memset(a, 0, slots * sizeof *a);
    } else {
      if (slots > SIZE_MAX / sizeof *a) fe_error(t.loc, "too many macro parameters");
      a = fe_alloc(slots * sizeof *a);
    }
    unsigned nest = 0;
    size_t idx = 0;
    bool any = false;
    for (rest = next_token(rest); rest; rest = next_token(rest)) {
      check_source_token(p, rest);
      /* None of these three delimiters has a digraph spelling. */
      const char *s = rest->t.text;
      char delimiter = rest->t.kind==T_PUNCT && !s[1] ? *s : 0;
      if (!nest && delimiter == ')')
        break;
      if (!nest && delimiter == ',' && (!m->var || idx + 1 < slots)) {
        idx++;
        any = true;
        if (idx >= slots)
          fe_error(t.loc, "too many arguments to %s", t.text);
        continue;
      }
      if (rest->t.kind == T_COMMENT) {
        if (!slots) continue;
        Tok u = rest->t;
        /* A line comment substituted into a replacement list must
           not swallow the remaining tokens on the expansion line. */
        if(u.text[1]=='/'){
          size_t len=strlen(u.text);
          char *text=fe_spell_alloc(2*len+3),*w=text;
          *w++='/';*w++='*';
          for(const char *q=u.text+2;*q;++q){
            *w++=*q;if(*q=='*'&&q[1]=='/')*w++=' ';
          }
          *w++='*';*w++='/';*w=0;u.text=text;fe_token_set_hash(&u,0);
        }
        put(p, &a[idx].raw, &u, rest->hide);
        continue;
      }
      if (!slots)
        fe_error(t.loc, "unexpected argument to %s", t.text);
      if (delimiter == '(')
        nest++;
      else if (delimiter == ')')
        nest--;
      raw_arg_token(p, &a[idx].raw, rest);
      any = true;
    }
    if (!rest)
      fe_error(t.loc, "unterminated invocation of %s", t.text);
    size_t given = any || slots ? idx + 1 : 0;
    if (m->var && (given + 1 == slots || (slots == 1 && !any)))
      omitted = true;
    if (given != slots && !(m->var && given + 1 == slots))
      fe_error(t.loc, "too few arguments to %s", t.text);
    h = common(p, h, rest->hide);
    expansion_end=rest->t;
    rest = next_token(rest);
  }
  /* The lookup above already excluded m from n->hide. Taking the
   * intersection with the closing parenthesis cannot add it back. */
  h = hide(p, h, m->name);
  if (m->literal_body) {
    size_t count = m->body_len;
    if (a && a != inline_args) free(a);
    if (!count) {
      if (rest) rest->t.spaced |= t.spaced;
      return rest;
    }
    unsigned ec=fe_token_expansion_column(&expansion_end);
    unsigned el=ec ? fe_token_expansion_line(&expansion_end) : expansion_end.loc.line;
    if (!ec) ec=expansion_end.loc.column;
    /* Reusing the consumed identifier slot is valid only for object-like
     * macros: the continuation of a function-like macro is after ')',
     * not after its name. Re-entry preserves cross-buffer invocations. */
    bool reuse = count == 1 && !m->fn;
    Seq raw = {0};
    PToken *dst = reuse ? n : span_add(p, &raw, count);
    uint32_t zero_record=0;
    for (size_t i = 0; i < count; ++i) {
      const Tok *b = &m->body[i];
      expansion_token(&dst[i], b, h, &t, el, ec, i ? b->spaced : t.spaced, true, &zero_record);
    }
    if (!reuse) span_end(raw.last + 1, rest);
    return dst;
  }
  if (m->simple_program) {
    /* Only parameter substitutions and literal tokens. Determine the
       exact destination extent (before dropping empty placemarkers) while
       visiting argument prescans in their original first-use order.
       Repeated uses reuse their one result and unused arguments stay raw. */
    size_t count = m->body_len, size = m->literals;
    for (size_t op=m->first_use; op < m->nargs; op=m->params[op].next) {
      Arg *arg=&a[op];
      arg->expanded=prescan_arg(p,arg->raw,depth+1,&arg->borrowed);
      size_t an=seq_len(arg->expanded), uses=m->params[op].uses;
      if (uses!=1 && an>SIZE_MAX/uses)
        fe_error(t.loc,"preprocessor token span too large");
      size=string_sum(size,an*uses);
    }
    Seq raw = {0};
    PToken *begin = size ? span_add(p, &raw, size) : NULL, *w = begin;
    unsigned ec=fe_token_expansion_column(&expansion_end);
    unsigned el=ec ? fe_token_expansion_line(&expansion_end) : expansion_end.loc.line;
    if (!ec) ec=expansion_end.loc.column;
    uint32_t zero_record=0;
    bool space = false;
    for (size_t j = 0; j < count; ++j) {
      const Tok *body = &m->body[j];
      int op = m->ops[j];
      if (op < 0) {
        expansion_token(w++, body, h, &t, el, ec, body->spaced || space, true, &zero_record);
        space = false;
      } else {
        Seq a0 = a[op].expanded;
        if (!a0.first) {
          space |= body->spaced;
          continue;
        }
        for (PToken *u = a0.first; u; u = span_next(a0, u)) {
          bool spaced = u == a0.first ? body->spaced : u->t.spaced;
          if (u->t.kind == T_EOF) {
            space |= spaced;
            continue;
          }
          Hidden *disabled = a[op].borrowed ? h : combine(p, u->hide, h);
          expansion_token(w++, &u->t, disabled, &t, el, ec, spaced || space, false, &zero_record);
          space = false;
        }
      }
    }
    if (a && a != inline_args) free(a);
    if (rest)
      rest->t.spaced |= space || (w == begin && t.spaced);
    if (w != begin) {
      begin->t.spaced = t.spaced;
      span_end(w, rest);
      return begin;
    }
    return rest;
  }
  Seq replacement = repl(p, m, a, t, m->body, m->ops, m->body_len, depth, omitted);
  if (a && a != inline_args) free(a);
  PToken *write = replacement.first;
  bool space = false;
  unsigned el=fe_token_expansion_column(&expansion_end)?fe_token_expansion_line(&expansion_end):expansion_end.loc.line;
  unsigned ec=fe_token_expansion_column(&expansion_end)?fe_token_expansion_column(&expansion_end):expansion_end.loc.column;
  for (PToken *v = replacement.first; v;) {
    PToken *next = next_token(v);
    if (v->t.kind != T_EOF) {
      fe_token_set_expansion(&v->t,el,ec);
      /* A token keeps its system-header diagnosis status when it comes
       * from a macro body defined in one, even if the macro is expanded
       * in ordinary source (as GCC does). */
      v->t.system_header|=t.system_header;
      v->t.spaced |= space;
      space = false;
      v->hide = combine(p, v->hide, h);
      if (write != v) *write = *v;
      ++write;
    } else
      space |= v->t.spaced;
    v = next;
  }
  bool nonempty = write != replacement.first;
  if (rest)
    rest->t.spaced |= space || (!nonempty && t.spaced);
  if (nonempty) {
    replacement.first->t.spaced = t.spaced;
    span_end(write,rest);
    return replacement.first;
  }
  return rest;
}
static Seq expand_core(PP *p, Seq input, unsigned depth, ExpandSink *sink) {
  if (depth > 512)
    fe_error(input.first ? input.first->t.loc : (SrcLoc){0},
             "excessive macro nesting");
  Seq out = {0};
  for (PToken *n = input.first; n;) {
    PToken *rest = next_token(n);
    /* Non-identifiers (punctuation, numbers, strings, newlines) cannot be
       macros, poisoned names, or 'defined' operators; pass them through
       without classifying or looking up their spelling. */
    if (n->t.kind != T_IDENT) {
      n->source_token = false;
      n->t.pack = p->pack;
      n->t.x64_isa=p->x64_isa;
      sink_put(p,sink,&out,&n->t,n->hide);
      n = rest;
      continue;
    }
    check_source_token(p, n);
    Tok *tp = &n->t;
    if (p->testing == TEST_IF && fe_eq(*tp, "defined")) {
      bool paren = rest && fe_eq(rest->t, "(");
      if (paren)
        rest = next_token(rest);
      if (!rest || rest->t.kind != T_IDENT)
        fe_error(tp->loc, "defined requires an identifier");
      check_source_token(p, rest);
      bool exists = defined(p, rest->t);
      rest = next_token(rest);
      if (paren) {
        if (!rest || !fe_eq(rest->t, ")"))
          fe_error(tp->loc, "expected ')' after defined");
        rest = next_token(rest);
      }
      warn_expansion_to_defined(p, *tp);
      sink_synth(p, sink, &out, *tp, T_NUMBER, exists ? "1" : "0");
      n = rest;
      continue;
    }
    if (p->testing == TEST_EMBED && fe_eq(*tp, "defined")) {
      PToken *arg = rest;
      bool paren = arg && fe_eq(arg->t, "(");
      if (paren)
        arg = next_token(arg);
      if (arg && arg->t.kind == T_IDENT &&
          (!paren || (next_token(arg) && fe_eq(next_token(arg)->t, ")")))) {
        PToken *end = paren ? next_token(next_token(arg)) : next_token(arg);
        for (; n != end; n = next_token(n))
          sink_put(p, sink, &out, &n->t, n->hide);
        continue;
      }
    }
    Macro *m = tp->kind == T_IDENT ? lookup_tok(p, tp) : NULL;
    /* All special identifiers below start with '_'. A user macro of
       the same name still takes precedence, even when hidden. */
    bool special = !m && maybe_builtin_spelling(tp->text);
    /* The overwhelmingly common identifier is neither a macro nor a
       special name. Emit it before doing any built-in dispatch. */
    if (!m && !special) {
      n->t.pack = p->pack;
      n->t.x64_isa=p->x64_isa;
      sink_put(p,sink,&out,&n->t,n->hide);
      n = rest;
      continue;
    }
    Tok t = *tp;
    if (special && p->prescan_depth && fe_eq(t, "_Pragma") &&
        rest && fe_eq(rest->t, "(")) {
      unsigned level = 0;
      PToken *end = rest;
      do {
        if (fe_eq(end->t, "(")) ++level;
        if (fe_eq(end->t, ")")) --level;
        end = next_token(end);
      } while (end && level);
      for (; n != end; n = next_token(n))
        sink_put(p, sink, &out, &n->t, n->hide);
      continue;
    }
    if (special && !p->prescan_depth && p->testing != TEST_IF && fe_eq(t, "_Pragma")) {
      if (!rest || !fe_eq(rest->t, "("))
        fe_error(t.loc, "_Pragma expects '('");
      unsigned nesting = 0;
      Seq arg = {0};
      for (rest = next_token(rest); rest; rest = next_token(rest)) {
        if (fe_eq(rest->t, ")")) {
          if (!nesting)
            break;
          --nesting;
        } else if (fe_eq(rest->t, "("))
          ++nesting;
        check_source_token(p, rest);
        put(p, &arg, &rest->t, rest->hide);
      }
      if (!rest)
        fe_error(t.loc, "unterminated _Pragma");
      arg = expand(p, arg, depth + 1);
      if (!arg.first || next_token(arg.first) || arg.first->t.kind != T_STRING)
        fe_error(t.loc, "_Pragma expects one string literal");
      PpScratch scratch;
      char *text = destring(&scratch, arg.first->t);
      Tokens v = fe_lex(t.loc.path, text);
      scratch_release(&scratch, text);
      size_t k = 0;
      while (k < v.len && v.data[k].kind != T_NL && v.data[k].kind != T_EOF)
        k++;
      Tok printed = handle_pragma(p,t,v.data,k,depth);
      if(printed.kind==T_PRAGMA||printed.kind==T_X64_TARGET_PRAGMA)sink_put(p,sink,&out,&printed,NULL);
      free(v.data);
      n = next_token(rest);
      continue;
    }
    bool is_header_probe = special && header_probe(t);
    if (special && (is_header_probe || fe_eq(t, "__has_c_attribute")) &&
        p->testing == TEST_NONE && !p->opt->gnu)
      fe_error(t.loc, "%s requires a conditional inclusion directive", t.text);
    if (special && (operator_feature(t) || (p->testing && is_header_probe)) &&
        rest && fe_eq(rest->t, "(")) {
      Seq args = {0};
      unsigned result;
      if (fe_eq(t, "__has_embed")) {
        PToken *after;
        args = computed_embed_operand(p, t, next_token(rest), &after, depth);
        result = probe_header(p, t, args, depth);
        sink_synth(p, sink, &out, t, T_NUMBER, num(result));
        n = after;
        continue;
      }
      unsigned nest = 0;
      for (rest = next_token(rest); rest; rest = next_token(rest)) {
        if (fe_eq(rest->t, ")")) {
          if (!nest)
            break;
          --nest;
        } else if (fe_eq(rest->t, "("))
          ++nest;
        put(p, &args, &rest->t, rest->hide);
      }
      if (!rest) {
        if (p->testing == TEST_IF && attribute_probe(t)) {
          Seq arg = expand(p, args, depth + 1);
          if (!p->invalid_if)
            bad_attribute_probe(p, t, !arg.first || arg.first->t.kind != T_IDENT
                  ? "requires an identifier" : "missing ')'");
          return out;
        }
        fe_error(t.loc, "unterminated %s", t.text);
      }
      result = fe_eq(t, "__is_identifier") ? is_identifier(p, t, args)
               : is_header_probe ? probe_header(p, t, args, depth)
                               : feature(p, t, expand(p, args, depth + 1));
      sink_synth(p, sink, &out, t, T_NUMBER, num(result));
      n = next_token(rest);
      continue;
    }
    if (special && p->testing == TEST_IF && attribute_probe(t)) {
      bad_attribute_probe(p, t, "missing '('");
      return out;
    }
    if (special && p->testing && (is_header_probe || attribute_probe(t)))
      fe_error(t.loc, "%s requires a parenthesized argument", t.text);
    if (special) {
      const char *v = NULL;
      TokenKind k = T_NUMBER;
      if (fe_eq(t, "__LINE__"))
        v = num(t.loc.line);
      else if (fe_eq(t, "__COUNTER__"))
        v = num(p->counter++);
      else if (fe_eq(t, "__FILE__") || fe_eq(t, "__BASE_FILE__")) {
        if(p->pch && fe_eq(t,"__BASE_FILE__"))
          fe_error(t.loc,"__BASE_FILE__ expansion is not supported in AIR PCH prefix");
        k = T_STRING;
        v = quote(fe_macro_path(p->opt, fe_eq(t, "__FILE__") ? t.loc.path : p->base));
      } else if (fe_eq(t, "__FILE_NAME__")) {
        k = T_STRING;
        v = quote(fe_macro_path(p->opt,fe_source_basename(t.loc.path)));
      } else if (fe_eq(t, "__INCLUDE_LEVEL__"))
        v = num(p->depth ? p->depth - 1 : 0);
      if (v)
        n->t = synth(t, k, v);
    }
    if (!m || has(n->hide, t.text) ||
        (m->fn && (!rest || !fe_eq(rest->t, "(")))) {
      n->t.pack = p->pack;
      n->t.x64_isa=p->x64_isa;
      sink_put(p,sink,&out,&n->t,n->hide);
      n = rest;
      continue;
    }
    if(p->opt->error_date_time && !p->opt->quiet &&
       (fe_eq(t,"__DATE__")||fe_eq(t,"__TIME__")||fe_eq(t,"__TIMESTAMP__")))
      fe_error(t.loc,"expansion of %s is not reproducible [-Werror=date-time]",t.text);
    if (m == p->timestamp_macro || m == p->date_macro || m == p->time_macro) {
      if(p->pch)fe_error(t.loc,"time-dependent macro expansion in AIR PCH prefix");
      if (m != p->timestamp_macro)
        clock_strings(p, t.loc);
      t = synth(t, T_STRING, m == p->timestamp_macro ? source_timestamp(p)
                            : m == p->date_macro ? p->date_text : p->time_text);
      t.pack = p->pack;
      t.x64_isa=p->x64_isa;
      sink_put(p, sink, &out, &t, n->hide);
      n = rest;
      continue;
    }
    n = substitute_macro(p,m,n,rest,t,depth);
  }
  return out;
}
static Seq expand(PP *p, Seq s, unsigned depth) {
  return expand_core(p,s,depth,NULL);
}
static void check_replacement(PP *p, Macro *m, Tok *v, const int *ops, size_t n, bool inside) {
  for (size_t i = 0; i < n; ++i) {
    if (!m->var)
      diagnose_variadic_spelling(p, v[i]);
    if (ops[i] == PP_PASTE && (!i || i + 1 == n)) {
      if (inside)
        fe_error(v[i].loc, "'##' cannot appear at %s of __VA_OPT__ argument", i ? "end" : "start");
      fe_error(v[i].loc, "## at edge of replacement list");
    }
    if (ops[i] == PP_STRINGIFY) {
      if (i + 1 == n || (ops[i + 1] < 0 && ops[i + 1] != PP_VA_OPT))
        fe_error(v[i].loc, "# expects a macro parameter");
    }
    if (ops[i] == PP_VA_OPT) {
      if (inside)
        fe_error(v[i].loc, "__VA_OPT__ cannot be nested");
      if (i + 1 == n || !fe_eq(v[i + 1], "("))
        fe_error(v[i].loc, "__VA_OPT__ expects '('");
      size_t start = i + 2, depth = 0, end = start;
      for (; end < n; ++end) {
        if (fe_eq(v[end], "("))
          depth++;
        else if (fe_eq(v[end], ")")) {
          if (!depth)
            break;
          depth--;
        }
      }
      if (end == n)
        fe_error(v[i].loc, "unterminated __VA_OPT__");
      check_replacement(p, m, v + start, ops + start, end - start, true);
      i = end;
    }
  }
}
static bool same_definition(Macro *a, Macro *b) {
  if (a->fn != b->fn || a->var != b->var || a->nargs != b->nargs ||
      a->body_len != b->body_len)
    return false;
  for (size_t i = 0; i < a->nargs; i++)
    if (strcmp(a->params[i].spelling, b->params[i].spelling))
      return false;
  for (size_t i = 0; i < a->body_len; i++) {
    Tok x = a->body[i], y = b->body[i];
    if (strcmp(fe_spelling(x), fe_spelling(y)) || (i && x.spaced != y.spaced))
      return false;
  }
  return true;
}
static bool protected_macro(Tok t) {
  /* Most protected spellings belong to the __STDC family. */
  if (t.text[0] != '_' || t.text[1] != '_')
    return false;
  if (strncmp(t.text, "__STDC", 6))
    return !strcmp(t.text, "__has_include") || !strcmp(t.text, "__has_embed") ||
           !strcmp(t.text, "__has_c_attribute") || !strcmp(t.text, "__DATE__") ||
           !strcmp(t.text, "__TIME__") || !strcmp(t.text, "__FILE__") ||
           !strcmp(t.text, "__LINE__");
  static const char *const names[] = {
    "__STDC__",
    "__STDC_EMBED_NOT_FOUND__", "__STDC_EMBED_FOUND__", "__STDC_EMBED_EMPTY__",
    "__STDC_HOSTED__", "__STDC_VERSION__", "__STDC_UTF_16__", "__STDC_UTF_32__",
    "__STDC_ISO_10646__", "__STDC_MB_MIGHT_NEQ_WC__", "__STDC_ANALYZABLE__",
    "__STDC_IEC_60559_BFP__", "__STDC_IEC_559__", "__STDC_IEC_60559_DFP__",
    "__STDC_IEC_60559_COMPLEX__", "__STDC_IEC_559_COMPLEX__",
    "__STDC_IEC_60559_TYPES__", "__STDC_LIB_EXT1__", "__STDC_NO_ATOMICS__",
    "__STDC_NO_COMPLEX__", "__STDC_NO_THREADS__", "__STDC_NO_VLA__"
  };
  for (size_t i = 0; i < sizeof names / sizeof *names; ++i)
    if (fe_eq(t, names[i]))
      return true;
  return false;
}
static bool check_macro_name(PP *p, Tok t) {
  if (fe_eq(t, "defined")) {
    fe_semantic_error(t.loc, "'defined' cannot be used as a macro name");
    return false;
  }
  if (!p->opt->gnu && protected_macro(t))
    fe_error(t.loc, "predefined name '%s' cannot be defined or undefined", t.text);
  if (!p->opt->gnu && (fe_eq(t, "__VA_ARGS__") || fe_eq(t, "__VA_OPT__")))
    fe_error(t.loc, "%s requires a variadic macro replacement list", t.text);
  return true;
}
/* These delimiters have no digraph spelling, unlike # and ##. */
static inline bool pp_punct1(const Tok *t,char c) {
  return t->kind == T_PUNCT && t->text[0]==c && !t->text[1];
}
static void define(PP *p, Tok *ts, size_t count, SrcLoc loc, bool internal) {
  if (!count || ts[0].kind != T_IDENT)
    fe_error(loc, "#define expects an identifier");
  if(p->pch && !internal)pch_macro(p,ts,count,false);
  if (!internal && !check_macro_name(p, ts[0]))
    return;
  Macro header = {0}, *m = &header;
  m->name = ts[0].text;
  m->name_hash = fe_token_hash(&ts[0]);
  if(!m->name_hash)m->name_hash=fe_name_hash(m->name);
  m->definition = ts[0].loc;
  size_t i = 1;
  if (i < count && !ts[i].spaced && pp_punct1(&ts[i], '(')) {
    m->fn = true;
    ++i;
    while (i < count && !pp_punct1(&ts[i], ')')) {
      if (fe_eq(ts[i], "...")) {
        m->var = true;
        ++i;
        ++m->nargs;
        break;
      }
      bool named_variadic = i + 1 < count && fe_eq(ts[i + 1], "...");
      if (ts[i].kind != T_IDENT ||
          (!p->opt->gnu &&
           ((fe_eq(ts[i], "__VA_ARGS__") && !named_variadic) ||
            fe_eq(ts[i], "__VA_OPT__"))))
        fe_error(loc, "invalid macro parameter");
      /* Each preceding parameter occupies one identifier and one comma.
         Check the original tokens while the whole directive is available. */
      for (size_t j = 2; j < i; j += 2)
        if (ts[i].text == ts[j].text || fe_eq(ts[i], ts[j].text))
          fe_error(loc, "invalid macro parameter");
      ++m->nargs;
      ++i;
      if (named_variadic) {
        if (p->opt->pedantic_errors)
          fe_error(ts[i].loc, "named variadic macros are a GNU extension [-Wvariadic-macros]");
        if (p->opt->warn_pedantic)
          fe_warn(ts[i].loc, "named variadic macros are a GNU extension [-Wvariadic-macros]");
        m->var = true;
        ++i;
        break;
      }
      if (i < count && pp_punct1(&ts[i], ')'))
        break;
      if (i == count || !pp_punct1(&ts[i++], ','))
        fe_error(loc, "expected ',' in macro parameter list");
      if (i == count || pp_punct1(&ts[i], ')'))
        fe_error(loc, "missing macro parameter");
    }
    if (i == count || !pp_punct1(&ts[i++], ')'))
      fe_error(loc, "unterminated macro parameter list");
  }
  if (!m->fn && i < count && !ts[i].spaced && !p->opt->gnu)
    fe_warn(ts[i].loc, "whitespace required after object-like macro name");
  /* Keep definition parameters and immutable replacement tokens together.
     Operations are allocated only if used or needed for validation. */
  size_t nbody = count - i;
  _Static_assert(_Alignof(Macro) >= _Alignof(Tok) &&
                 _Alignof(Tok) >= _Alignof(MacroParam),
                 "macro-tail arrays require natural alignment");
  if (m->nargs > (SIZE_MAX - sizeof *m) / sizeof *m->params)
    fe_error(loc, "too many macro parameters");
  size_t prefix = sizeof *m + m->nargs * sizeof *m->params;
  if (nbody > (SIZE_MAX - prefix) / sizeof *ts || nbody > SIZE_MAX / sizeof *m->ops)
    fe_error(loc, "macro replacement list too large");
  m = macro_alloc(p,prefix + nbody * sizeof *ts);
  *m = header;
  Tok *body = (Tok *)(m + 1);
  m->params = (MacroParam *)(body + nbody);
  for (size_t j = 0; j < m->nargs; ++j) {
    const Tok *t=ts+2+2*j;
    MacroParam *param=m->params+j;
    param->name = t->kind == T_IDENT ? t->text : "__VA_ARGS__";
    param->spelling=t->kind == T_IDENT ? fe_spelling(*t) : "__VA_ARGS__";
  }
  m->body_len = nbody;
  m->body = nbody ? body : NULL;
  if (nbody) memcpy(body, ts + i, nbody * sizeof *ts);
  /* Keep diagnostic operators eager. Most definitions are never invoked;
     ordinary parameter recipes need only be decoded when used. */
  bool needs_validation = false;
  for (size_t j=0; j<nbody; ++j) {
    const Tok *v=body+j;
    if ((v->kind==T_PUNCT && (v->text[0]=='#' || (v->text[0]=='%' && v->text[1]==':'))) ||
        (v->kind==T_IDENT && v->text[0]=='_' && v->text[1]=='_' && v->text[2]=='V')) {
      needs_validation=true;
      break;
    }
  }
  if (needs_validation) {
    prepare_macro(p,m);
    check_replacement(p,m,body,m->ops,nbody,false);
  } else if (!m->fn) {
    m->prepared=m->literal_body=m->simple_program=true;
    m->literals=nbody;
  }
  Macro *old = install(p,m);
  if (old && !internal && !same_definition(old, m)) {
    if (p->opt->pedantic_errors)
      fe_semantic_error(m->definition, "%s redefined", m->name);
    else
      fe_warn(m->definition, "%s redefined", m->name);
    if (!p->opt->quiet || p->opt->pedantic_errors)
      fe_note(old->definition, "this is the location of the previous definition");
  }
}
static bool file_exists(const char *s) {
  struct stat st;
  return !stat(s, &st) && S_ISREG(st.st_mode);
}
#if !defined(_WIN32) && !defined(__wasi__)
static DirEntry *dir_cache_get(PP *p, const char *dir, size_t len) {
  uint32_t h = bytes_hash(dir, len);
  if (p->dir_cache.len * 10 >= p->dir_cache.cap * 6) {
    size_t ncap = p->dir_cache.cap ? p->dir_cache.cap * 2 : 32;
    DirEntry *ne = calloc(ncap, sizeof *ne);
    if (!ne) fe_error((SrcLoc){0}, "out of memory");
    size_t mask = ncap - 1;
    for (size_t i = 0; i < p->dir_cache.cap; ++i) {
      if (!p->dir_cache.entries[i].state) continue;
      size_t j = (size_t)p->dir_cache.entries[i].hash & mask;
      while (ne[j].state) j = (j + 1) & mask;
      ne[j] = p->dir_cache.entries[i];
    }
    free(p->dir_cache.entries);
    p->dir_cache.entries = ne;
    p->dir_cache.cap = ncap;
  }
  size_t mask = p->dir_cache.cap - 1;
  size_t i = (size_t)h & mask;
  while (p->dir_cache.entries[i].state) {
    DirEntry *e = &p->dir_cache.entries[i];
    if (e->hash == h && e->path_len == len && !memcmp(e->path, dir, len))
      return e;
    i = (i + 1) & mask;
  }
  DirEntry *e = &p->dir_cache.entries[i];
  e->path = fe_copy(dir, len);
  e->path_len = len;
  e->hash = h;
  p->dir_cache.len++;
  DIR *d = opendir(e->path);
  if (!d) {
    e->state = (errno == ENOENT || errno == ENOTDIR) ? 2 : 3;
    return e;
  }
  e->state = 1;
  size_t slab_used = 0, slab_cap = 0;
  char *slab = NULL;
  size_t cnt = 0, offs_cap = 0;
  uint32_t *offs = NULL, *hashes = NULL;
  struct dirent *ent;
  while ((ent = readdir(d)) != NULL) {
    const char *nm = ent->d_name;
    if (nm[0] == '.' && (!nm[1] || (nm[1] == '.' && !nm[2])))
      continue;
    size_t nlen = strlen(nm);
    if (slab_used + nlen + 1 > slab_cap) {
      size_t ncap = slab_cap ? slab_cap * 2 : 1024;
      while (ncap < slab_used + nlen + 1) ncap *= 2;
      char *ns = realloc(slab, ncap);
      if (!ns) { closedir(d); fe_error((SrcLoc){0}, "out of memory"); }
      slab = ns;
      slab_cap = ncap;
    }
    if (cnt == offs_cap) {
      size_t ncap = offs_cap ? offs_cap * 2 : 64;
      uint32_t *no = realloc(offs, ncap * sizeof *no);
      uint32_t *nh = realloc(hashes, ncap * sizeof *nh);
      if (!no || !nh) { closedir(d); fe_error((SrcLoc){0}, "out of memory"); }
      offs = no;
      hashes = nh;
      offs_cap = ncap;
    }
    offs[cnt] = (uint32_t)slab_used;
    hashes[cnt] = bytes_hash(nm, nlen);
    memcpy(slab + slab_used, nm, nlen + 1);
    slab_used += nlen + 1;
    cnt++;
  }
  closedir(d);
  if (cnt) {
    size_t ncap = 16;
    while (ncap < cnt * 2) ncap *= 2;
    DirNameSlot *slots = calloc(ncap, sizeof *slots);
    if (!slots) fe_error((SrcLoc){0}, "out of memory");
    size_t smask = ncap - 1;
    for (size_t k = 0; k < cnt; ++k) {
      size_t j = (size_t)hashes[k] & smask;
      while (slots[j].off) j = (j + 1) & smask;
      slots[j].hash = hashes[k];
      slots[j].off = offs[k] + 1;
    }
    e->slab = slab;
    e->names = slots;
    e->names_cap = ncap;
  } else {
    free(slab);
  }
  free(offs);
  free(hashes);
  return e;
}
static bool dir_entry_has(const DirEntry *e, const char *seg, size_t len) {
  if (!e->names_cap) return false;
  uint32_t h = bytes_hash(seg, len);
  size_t mask = e->names_cap - 1;
  size_t i = (size_t)h & mask;
  while (e->names[i].off) {
    if (e->names[i].hash == h) {
      const char *nm = e->slab + (e->names[i].off - 1);
      if (!memcmp(nm, seg, len) && nm[len] == 0)
        return true;
    }
    i = (i + 1) & mask;
  }
  return false;
}
static bool dir_cache_may_exist(PP *p, const char *dir, size_t dir_len,
                                const char *name) {
  if (!name[0] || name[0] == '/') return true;
  if (!dir || !dir_len) { dir = "."; dir_len = 1; }
  while (dir_len > 1 && dir[dir_len - 1] == '/') --dir_len;
  char cur_stack[512];
  char *cur_heap = NULL;
  const char *cur = dir;
  size_t cur_len = dir_len;
  const char *seg = name;
  for (;;) {
    const char *sl = strchr(seg, '/');
    size_t slen = sl ? (size_t)(sl - seg) : strlen(seg);
    if (!slen || (seg[0] == '.' && (slen == 1 || (slen == 2 && seg[1] == '.')))) {
      free(cur_heap);
      return true;
    }
    DirEntry *de = dir_cache_get(p, cur, cur_len);
    if (de->state == 2) { free(cur_heap); return false; }
    if (de->state == 3) { free(cur_heap); return true; }
    if (!dir_entry_has(de, seg, slen)) { free(cur_heap); return false; }
    if (!sl) { free(cur_heap); return true; }
    bool need_slash = !(cur_len == 1 && cur[0] == '/');
    size_t next_len = cur_len + (need_slash ? 1 : 0) + slen;
    char *dst;
    if (next_len + 1 <= sizeof cur_stack) {
      dst = cur_stack;
      if (cur != cur_stack) memcpy(dst, cur, cur_len);
    } else {
      char *nh = malloc(next_len + 1);
      if (!nh) { free(cur_heap); fe_error((SrcLoc){0}, "out of memory"); }
      memcpy(nh, cur, cur_len);
      free(cur_heap);
      cur_heap = dst = nh;
    }
    if (need_slash) dst[cur_len] = '/';
    memcpy(dst + cur_len + (need_slash ? 1 : 0), seg, slen);
    dst[next_len] = 0;
    cur = dst;
    cur_len = next_len;
    seg = sl + 1;
  }
}
static void dir_cache_free(DirCache *c) {
  for (size_t i = 0; i < c->cap; ++i) {
    if (!c->entries[i].state) continue;
    free(c->entries[i].path);
    free(c->entries[i].slab);
    free(c->entries[i].names);
  }
  free(c->entries);
  *c = (DirCache){0};
}
#endif
static void inc_cache_free(IncludeCache *c) {
  for (size_t i = 0; i < c->cap; ++i) {
    free(c->slots[i].origin);
    free(c->slots[i].name);
  }
  free(c->slots);
  *c = (IncludeCache){0};
}
static uint32_t inc_cache_hash(const char *origin, size_t olen,
                               const char *name, size_t nlen,
                               bool angle, bool next, int skip) {
  uint32_t h = bytes_hash(name, nlen);
  if (olen) h = (h * 16777619u) ^ bytes_hash(origin, olen);
  h ^= (uint32_t)(angle ? 1u : 0u) | ((uint32_t)(next ? 2u : 0u)) |
       ((uint32_t)(skip + 4) << 2);
  h ^= h >> 16;
  h *= 0x85ebca6bu;
  return h ^ (h >> 13);
}
static IncludeCacheEntry *inc_cache_lookup(const IncludeCache *c,
                                           const char *origin, size_t olen,
                                           const char *name, size_t nlen,
                                           bool angle, bool next, int skip,
                                           uint32_t h) {
  if (!c->cap) return NULL;
  size_t mask = c->cap - 1;
  size_t i = (size_t)h & mask;
  while (c->slots[i].name) {
    IncludeCacheEntry *e = &c->slots[i];
    if (e->hash == h && e->angle == angle && e->next == next && e->skip == skip &&
        !strncmp(e->name, name, nlen) && e->name[nlen] == 0 &&
        !strncmp(e->origin, origin, olen) && e->origin[olen] == 0)
      return e;
    i = (i + 1) & mask;
  }
  return NULL;
}
static void inc_cache_insert(IncludeCache *c, const char *origin, size_t olen,
                             const char *name, size_t nlen, bool angle,
                             bool next, int skip, uint32_t h, bool found,
                             const char *path, FileKey key, int found_idir) {
  if (c->len * 10 >= c->cap * 6) {
    size_t ncap = c->cap ? c->cap * 2 : 128;
    IncludeCacheEntry *ns = calloc(ncap, sizeof *ns);
    if (!ns) fe_error((SrcLoc){0}, "out of memory");
    size_t mask = ncap - 1;
    for (size_t i = 0; i < c->cap; ++i) {
      if (!c->slots[i].name) continue;
      size_t j = (size_t)c->slots[i].hash & mask;
      while (ns[j].name) j = (j + 1) & mask;
      ns[j] = c->slots[i];
    }
    free(c->slots);
    c->slots = ns;
    c->cap = ncap;
  }
  size_t mask = c->cap - 1;
  size_t i = (size_t)h & mask;
  while (c->slots[i].name) i = (i + 1) & mask;
  c->slots[i] = (IncludeCacheEntry){
      .origin = fe_copy(origin, olen),
      .name = fe_copy(name, nlen),
      .hash = h,
      .skip = skip,
      .angle = angle,
      .next = next,
      .found = found,
      .path = path,
      .key = key,
      .found_idir = found_idir,
  };
  c->len++;
}
/* Probes request only existence/metadata. An actual include or embed also
 * needs a durable path for diagnostic locations and dependency records.
 * Keep borrowed absolute/bare names; copy only a winning inline candidate
 * (a winning heap candidate transfers without another copy). */
static bool probe_path(PP *p, const char *dir, size_t n, bool slash,
                       const char *name, const char **path, struct stat *info,
                       int *out_fd) {
#if !defined(_WIN32) && !defined(__wasi__)
  if (p && !dir_cache_may_exist(p, dir, n, name))
    return false;
#else
  (void)p;
#endif
  PpScratch scratch;
  char *built = dir ? scratch_concat(&scratch, dir, n, slash, name) : NULL;
  const char *candidate = built ? built : name;
  struct stat local;
  if (!info) info = &local;
  bool hit = false;
  int fd = -1;
#if !defined(_WIN32)
  if (out_fd) {
    fd = open(candidate, O_RDONLY | O_NONBLOCK);
    if (fd >= 0) {
      if (!fstat(fd, info) && S_ISREG(info->st_mode)) {
        hit = true;
      } else {
        close(fd);
        fd = -1;
      }
    } else if (errno == EACCES) {
      /* Preserve exact "Permission denied" error from fe_read() on chmod 000. */
      hit = !stat(candidate, info) && S_ISREG(info->st_mode);
    }
  } else
#endif
  {
    hit = !stat(candidate, info) && S_ISREG(info->st_mode);
  }
  if (hit) {
    if (path) *path = built ? scratch_take(&scratch, built) : name;
    else if (built) scratch_release(&scratch, built);
    if (out_fd) *out_fd = fd;
  } else {
    if (built) scratch_release(&scratch, built);
  }
  return hit;
}
static bool probe_relative(PP *p, const char *from, const char *name,
                           const char **path, struct stat *info, int *out_fd) {
  const char *slash = strrchr(from, '/');
  return probe_path(p, slash ? from : NULL,
                    slash ? (size_t)(slash - from) + 1 : 0,
                    false, name, path, info, out_fd);
}
enum { INCLUDE_SOURCE_DIR = -1, INCLUDE_NO_ORIGIN = -2 };
static bool resolve(PP *p, const char *from, const char *name, bool angle,
                    bool next, int skip, int *found, const char **path,
                    FileKey *key_out, int *fd_out, int64_t *size_out) {
  if (fd_out) *fd_out = -1;
  if (size_out) *size_out = -1;
  /* A primary source or an absolute-path header has no search-list origin
     to resume. Match the ordinary quote/angle lookup in that case, without
     changing the existing behavior for headers found relative to a file. */
  if (skip == INCLUDE_NO_ORIGIN)
    next = false;
  const char *origin = "";
  size_t olen = 0;
  if (name[0] != '/' && !angle && !next) {
    const char *sl = strrchr(from, '/');
    if (sl) { origin = from; olen = (size_t)(sl - from) + 1; }
  }
  int key_skip = next ? skip : INCLUDE_NO_ORIGIN;
  bool key_angle = (name[0] == '/') ? true : angle;
  size_t nlen = strlen(name);
  uint32_t chash = inc_cache_hash(origin, olen, name, nlen, key_angle, next, key_skip);
  IncludeCacheEntry *ce = inc_cache_lookup(&p->inc_cache, origin, olen,
                                           name, nlen, key_angle, next,
                                           key_skip, chash);
  if (ce) {
    if (!ce->found) return false;
    *found = ce->found_idir;
    if (path) *path = ce->path;
    if (key_out) *key_out = ce->key;
    return true;
  }
  struct stat st;
  const char *resolved = NULL;
  int found_idir = INCLUDE_NO_ORIGIN;
  bool hit = false;
  if (name[0] == '/') {
    hit = probe_path(p, NULL, 0, false, name, &resolved, &st, fd_out);
    found_idir = INCLUDE_NO_ORIGIN;
  } else {
    if (!angle && !next && probe_relative(p, from, name, &resolved, &st, fd_out)) {
      found_idir = INCLUDE_SOURCE_DIR;
      hit = true;
    } else {
      const size_t quote = p->opt->quote_dirs.len;
      const size_t ordinary = quote + p->opt->include_dirs.len;
      /* include_next resumes the chain that supplied the parent, including quote
         directories if it came from one. Bracketed first lookups start at -I. */
      for (size_t i = next ? (size_t)(skip + 1) : angle ? quote : 0;
           i < ordinary + p->opt->system_dirs.len; ++i) {
        const char *dir = i < quote ? p->opt->quote_dirs.data[i]
                       : i < ordinary ? p->opt->include_dirs.data[i - quote]
                       : p->opt->system_dirs.data[i - ordinary];
        if (probe_path(p, dir, strlen(dir), true, name, &resolved, &st, fd_out)) {
          found_idir = (int)i;
          hit = true;
          break;
        }
      }
    }
  }
  if (!hit) {
    inc_cache_insert(&p->inc_cache, origin, olen, name, nlen, key_angle, next,
                     key_skip, chash, false, NULL, (FileKey){0}, INCLUDE_NO_ORIGIN);
    return false;
  }
  if (resolved == name)
    resolved = fe_spell_save(name, nlen);
  FileKey fk = file_key_from_stat(&st);
  inc_cache_insert(&p->inc_cache, origin, olen, name, nlen, key_angle, next,
                   key_skip, chash, true, resolved, fk, found_idir);
  *found = found_idir;
  if (path) *path = resolved;
  if (key_out) *key_out = fk;
  if (size_out && st.st_size >= 0) *size_out = (int64_t)st.st_size;
  return true;
}
/* Binary resources use --embed-dir, not C header search directories. */
static bool resource(PP *p, const char *from, const char *name, bool angle,
                     const char **path, struct stat *info) {
  if(p->pch)fe_error((SrcLoc){from,1,1},"embed resources/probes are not supported in AIR PCH prefix");
  if (name[0] == '/')
    return probe_path(p, NULL, 0, false, name, path, info, NULL);
  if (!angle && probe_relative(p, from, name, path, info, NULL))
    return true;
  for (size_t i = 0; i < p->opt->embed_dirs.len; i++) {
    const char *dir = p->opt->embed_dirs.data[i];
    if (probe_path(p, dir, strlen(dir), true, name, path, info, NULL))
      return true;
  }
  return false;
}
/* The header spelling is owned until lookup completes, not until TU end.
 * Most names fit in SmallString; only resolved physical paths may escape. */
static bool header_name(PToken **cursor, bool *angle, SmallString *name) {
  PToken *n = *cursor;
  if (!n) return false;
  const char *s = n->t.text;
  size_t len = strlen(s);
  if (n->t.kind == T_HEADER ||
      (n->t.kind == T_STRING && len > 2 && s[0] == '"' && s[len - 1] == '"')) {
    *angle = *s == '<';
    *cursor = next_token(n);
    ss_append(name, s + 1, len - 2);
    return true;
  }
  if (!fe_eq(n->t, "<")) return false;
  *angle = true;
  size_t k = 0;
  PToken *e = next_token(n);
  for (; e && !fe_eq(e->t, ">"); e = next_token(e))
    k = string_sum(k, strlen(fe_spelling(e->t)));
  if (!e || !k) return false;
  char *w = ss_resize(name, k);
  for (n = next_token(n); n != e; n = next_token(n)) {
    const char *part = fe_spelling(n->t);
    size_t m = strlen(part);
    memcpy(w, part, m); w += m;
  }
  *cursor = next_token(e);
  return true;
}
static bool special(const char *s) {
  /* defined() first filters these names through maybe_builtin_spelling. */
  static const char *const names[] = {
    "__LINE__", "__FILE__", "__FILE_NAME__", "__COUNTER__", "__BASE_FILE__",
    "__INCLUDE_LEVEL__", "__has_embed", "__has_include", "__has_include_next",
    "__has_c_attribute", "__has_cpp_attribute", "__has_attribute",
    "__has_builtin", "__has_feature", "__has_extension", "__is_identifier", NULL
  };
  for (size_t i = 0; names[i]; i++)
    if (!strcmp(names[i], s))
      return true;
  return false;
}
typedef struct {
  uint64_t x;
  bool uns;
} Val;
typedef struct {
  PToken *p;
  SrcLoc loc;
  bool c23, gnu, short_wchar, unsigned_char;
  const FeOptions *options;
  bool warn_undef;
} ExprCursor;
static bool eat(ExprCursor *c, const char *s) {
  if (c->p && fe_eq(c->p->t, s)) {
    c->p = next_token(c->p);
    return true;
  }
  return false;
}
static void expect(ExprCursor *c, const char *s) {
  if (!eat(c, s))
    fe_error(c->p ? c->p->t.loc : c->loc, "expected %s in #if", s);
}
static Val value(uint64_t x) { return (Val){x, false}; }
static unsigned pp_digit(unsigned char c) {
  if (c >= '0' && c <= '9')
    return c - '0';
  if (c >= 'A' && c <= 'F')
    return c - 'A' + 10;
  if (c >= 'a' && c <= 'f')
    return c - 'a' + 10;
  return 16;
}

/* Source and wide literal encoding are UTF-8/Unicode scalar values on this
 * target. Return one decoded scalar or one numeric escape code unit. */
static uint32_t literal_char(const char **at, Tok t, bool gnu, uint32_t max,
                             bool *numeric) {
  const unsigned char *s = (const unsigned char *)*at;
  uint32_t u = *s++;
  *numeric = false;
  if (u == '\\') {
    unsigned code = *s++;
    switch (code) {
    case '\'': case '"': case '?': case '\\': u = code; break;
    case 'a': u = 7; break;
    case 'b': u = 8; break;
    case 'f': u = 12; break;
    case 'n': u = 10; break;
    case 'r': u = 13; break;
    case 't': u = 9; break;
    case 'v': u = 11; break;
    case 'e': case 'E':
      if (!gnu)
        fe_error(t.loc, "unknown escape sequence in literal");
      u = 27;
      break;
    case 'x':
      *numeric = true;
      if (pp_digit(*s) == 16)
        fe_error(t.loc, "missing hexadecimal digits in escape");
      for (u = 0; pp_digit(*s) < 16; ++s) {
        unsigned d = pp_digit(*s);
        if (u > (max - d) / 16)
          fe_error(t.loc, "hexadecimal escape out of range");
        u = 16 * u + d;
      }
      break;
    case 'u': case 'U':
      u = 0;
      for (unsigned n = code == 'u' ? 4 : 8; n; --n, ++s) {
        unsigned d = pp_digit(*s);
        if (d == 16)
          fe_error(t.loc, "malformed universal character name in literal");
        u = 16 * u + d;
      }
      if (u > 0x10ffff || (u >= 0xd800 && u <= 0xdfff))
        fe_error(t.loc, "invalid universal character name in literal");
      break;
    default:
      if (code < '0' || code > '7')
        fe_error(t.loc, "unknown escape sequence in literal");
      *numeric = true;
      u = code - '0';
      for (unsigned n = 1; n < 3 && *s >= '0' && *s <= '7'; ++n, ++s)
        u = 8 * u + *s - '0';
      if (u > max)
        fe_error(t.loc, "octal escape out of range");
      break;
    }
  } else if (u >= 0x80) {
    unsigned n = u >= 0xc2 && u <= 0xdf ? 1 :
                 u >= 0xe0 && u <= 0xef ? 2 :
                 u >= 0xf0 && u <= 0xf4 ? 3 : 0;
    if (!n)
      fe_error(t.loc, "invalid UTF-8 in literal");
    u &= (1u << (6 - n)) - 1;
    for (unsigned i = 0; i < n; ++i, ++s) {
      if ((*s & 0xc0) != 0x80)
        fe_error(t.loc, "invalid UTF-8 in literal");
      u = (u << 6) | (*s & 63);
    }
    if ((n == 2 && u < 0x800) || (n == 3 && u < 0x10000) ||
        u > 0x10ffff || (u >= 0xd800 && u <= 0xdfff))
      fe_error(t.loc, "invalid UTF-8 in literal");
  }
  *at = (const char *)s;
  return u;
}

static unsigned utf8_bytes(uint32_t u, unsigned char buf[4]) {
  if (u < 0x80) {
    buf[0] = (unsigned char)u;
    return 1;
  }
  unsigned n = u < 0x800 ? 2 : u < 0x10000 ? 3 : 4;
  for (unsigned i = n - 1; i; --i) {
    buf[i] = 0x80 | (u & 63);
    u >>= 6;
  }
  buf[0] = (n == 2 ? 0xc0 : n == 3 ? 0xe0 : 0xf0) | u;
  return n;
}

static Val character(Tok t, const ExprCursor *c) {
  const char *q = strchr(t.text, '\'');
  unsigned pfx = (unsigned)(q - t.text);
  bool u8 = pfx == 2, u16 = pfx == 1 && *t.text == 'u',
       wide = pfx == 1 && *t.text == 'L';
  uint32_t max = !pfx || u8 ? UINT8_MAX :
                 (u16 || (wide && c->short_wchar)) ? UINT16_MAX : UINT32_MAX;
  unsigned count = 0, bytes = 0;
  uint32_t result = 0;
  for (++q; *q && *q != '\''; ++count) {
    bool numeric;
    uint32_t u = literal_char(&q, t, c->gnu, max, &numeric);
    if (pfx) {
      if (count || (!numeric && ((u8 && u >= 0x80) || (max == UINT16_MAX && u > max))))
        fe_error(t.loc, "character constant is not one code unit");
      result = u;
    } else {
      unsigned char data[4];
      unsigned n = numeric ? 1 : utf8_bytes(u, data);
      if (numeric)
        data[0] = (unsigned char)u;
      for (unsigned j = 0; j < n; ++j) {
        result = (result << 8) | data[j];
        ++bytes;
      }
    }
  }
  if (!count)
    fe_error(t.loc, "empty character constant");
  /* LP64 signed-char policy. Ordinary multichar constants pack bytes into
   * a 32-bit int, keeping the final four bytes, as on common Unix hosts. */
  if (!pfx && bytes == 1)
    return value(c->unsigned_char ? result : (uint64_t)(int64_t)(int8_t)result);
  if (!pfx || (wide && !c->short_wchar))
    return value((uint64_t)(int64_t)(int32_t)result);
  return (Val){result, true};
}

static Val number(Tok t, const ExprCursor *c) {
  const char *s = t.text;
  if (t.kind == T_CHARACTER)
    return character(t, c);
  unsigned base = 10;
  if (s[0] == '0') {
    if (s[1] == 'x' || s[1] == 'X') {
      base = 16;
      s += 2;
    } else if (s[1] == 'o' || s[1] == 'O') {
      base = 8;
      fe_octal_prefix(c->options,t.loc);
      s += 2;
    } else if (s[1] == 'b' || s[1] == 'B') {
      base = 2;
      if (!c->c23 && !c->gnu)
        fe_error(t.loc, "binary integer constant requires C23");
      if (c->c23 && c->options->warn_c11_c23>0)
        fe_warn(t.loc, "binary constants are a C23 feature [-Wc11-c23-compat]");
      s += 2;
    } else
      base = 8;
  }
  uint64_t v = 0;
  bool any = false;
  for (;; ++s) {
    unsigned d = pp_digit(*s);
    if (*s == '\'') {
      if (!c->c23 || !any || pp_digit(s[1]) >= base)
        fe_error(t.loc, "invalid integer digit separator: %s", t.text);
      continue;
    }
    if (d >= base)
      break;
    if (v > (UINT64_MAX - d) / base)
      fe_error(t.loc, "integer constant exceeds uintmax_t: %s", t.text);
    v = v * base + d;
    any = true;
  }
  if (!any)
    fe_error(t.loc, "invalid integer in #if: %s", t.text);
  bool uns = *s == 'u' || *s == 'U';
  if (uns)
    ++s;
  bool bitint = !strncmp(s, "wb", 2) || !strncmp(s, "WB", 2);
  if (bitint) {
    fe_c23_extension(c->options,t.loc,"literal 'wb' suffixes");
    s += 2;
  } else if (*s == 'l' || *s == 'L') {
    char l = *s++;
    if (*s == l)
      ++s;
  }
  if (!uns && (*s == 'u' || *s == 'U')) {
    uns = true;
    ++s;
  }
  if (*s)
    fe_error(t.loc, "invalid integer suffix or digit: %s", t.text);
  if (!uns && v > INT64_MAX) {
    if (bitint || (base == 10 && !c->gnu))
      fe_error(t.loc, "signed integer constant exceeds intmax_t: %s", t.text);
    uns = true; /* Unsuffixed nondecimal constants can select uintmax_t. */
  }
  return (Val){v, uns};
}
static Val evalbin(ExprCursor *c, int min, bool live, unsigned depth);
static Val conditional(ExprCursor *c, bool live, unsigned depth);
/* Recursive-descent expression evaluation has no natural bound: every '(',
 * unary operator and right-nested '?:' adds a C stack frame. Stop with an
 * ordinary diagnostic well before the thread stack is exhausted. */
enum { PP_EXPR_MAX_DEPTH = 512 };
static bool expr_depth_ok(ExprCursor *c, unsigned depth) {
  if (depth <= PP_EXPR_MAX_DEPTH) return true;
  fe_semantic_error(c->loc, "expression nesting exceeds implementation limit");
  return false;
}
static Val comma_expression(ExprCursor *c, bool live, unsigned depth) {
  if (!expr_depth_ok(c, depth)) return value(0);
  Val v = conditional(c, live, depth + 1);
  while (c->p && fe_eq(c->p->t, ",")) {
    if (live)
      fe_error(c->p->t.loc, "evaluated comma operator in #if");
    /* C99 permits comma operators in unevaluated constant-expression
       operands. C90 does not have that exception. */
    if(c->options->standard_year<1999){
      if(c->options->pedantic_errors)
        fe_error(c->p->t.loc,"comma operator in operand of #if [-Wpedantic]");
      if(c->options->warn_pedantic)
        fe_warn(c->p->t.loc,"comma operator in operand of #if [-Wpedantic]");
    }
    c->p = next_token(c->p);
    v = conditional(c, false, depth + 1);
  }
  return v;
}
static Val conditional(ExprCursor *c, bool live, unsigned depth) {
  if (!expr_depth_ok(c, depth)) return value(0);
  Val v = evalbin(c, 1, live, depth + 1);
  if (eat(c, "?")) {
    Val a = comma_expression(c, live && v.x, depth + 1);
    expect(c, ":");
    Val b = conditional(c, live && !v.x, depth + 1);
    return (Val){v.x ? a.x : b.x, a.uns || b.uns};
  }
  return v;
}
static Val unary(ExprCursor *c, bool live, unsigned depth) {
  if (!expr_depth_ok(c, depth)) return value(0);
  if (eat(c, "(")) {
    Val v = comma_expression(c, live, depth + 1);
    expect(c, ")");
    return v;
  }
  if (eat(c, "!"))
    return value(!unary(c, live, depth + 1).x);
  if (eat(c, "+"))
    return unary(c, live, depth + 1);
  if (c->p && fe_eq(c->p->t, "-")) {
    SrcLoc l = c->p->t.loc;
    c->p = next_token(c->p);
    Val v = unary(c, live, depth + 1);
    if (live && !c->gnu && !v.uns && v.x == (UINT64_C(1) << 63))
      fe_error(l, "signed integer overflow in #if");
    v.x = 0 - v.x;
    return v;
  }
  if (eat(c, "~")) {
    Val v = unary(c, live, depth + 1);
    v.x = ~v.x;
    return v;
  }
  if (!c->p)
    fe_error(c->loc, "missing operand in #if");
  Tok t = c->p->t;
  c->p = next_token(c->p);
  if (t.kind == T_IDENT) {
    if (c->c23 && (fe_eq(t, "true") || fe_eq(t, "false")))
      return value(fe_eq(t, "true"));
    if (live && c->warn_undef)
      fe_warn(t.loc, "'%s' is not defined, evaluates to 0 [-Wundef]", t.text);
    return value(0);
  }
  if (t.kind != T_NUMBER && t.kind != T_CHARACTER)
    fe_error(t.loc, "unexpected %s in #if", t.text);
  return number(t, c);
}
static const char *const operators[] = {
    "||", "&&", "|",  "^",  "&", "==", "!=", "<", ">",
    "<=", ">=", "<<", ">>", "+", "-",  "*",  "/", "%"};
static const int prec[] = {1, 2, 3, 4, 5, 6, 6,  7,  7,
                           7, 7, 8, 8, 9, 9, 10, 10, 10};
static Val evalbin(ExprCursor *c, int min, bool live, unsigned depth) {
  if (!expr_depth_ok(c, depth)) return value(0);
  Val a = unary(c, live, depth + 1);
  while (c->p) {
    size_t op = 0;
    for (; op < sizeof prec / sizeof *prec; op++)
      if (fe_eq(c->p->t, operators[op]))
        break;
    if (op == sizeof prec / sizeof *prec || prec[op] < min)
      break;
    SrcLoc l = c->p->t.loc;
    c->p = next_token(c->p);
    Val b = evalbin(c, prec[op] + 1,
                    live && !(op == 0 && a.x) && !(op == 1 && !a.x), depth + 1);
    uint64_t x = a.x, y = b.x;
    bool u = a.uns || b.uns;
    bool lt = u ? x < y : (int64_t)x < (int64_t)y;
    bool gt = u ? x > y : (int64_t)x > (int64_t)y;
    const uint64_t sign = UINT64_C(1) << 63;
    if (live && !c->gnu) {
      bool overflow = false;
      if (op == 11 || op == 12) {
        if (y >= 64)
          fe_error(l, "invalid shift count in #if");
        overflow = op == 11 && !a.uns && x > ((uint64_t)INT64_MAX >> y);
      } else if (!u) {
        if (op == 13)
          overflow = ((x ^ (x + y)) & (y ^ (x + y)) & sign) != 0;
        else if (op == 14)
          overflow = ((x ^ y) & (x ^ (x - y)) & sign) != 0;
        else if (op == 15) {
          const uint64_t ax = x & sign ? 0 - x : x;
          const uint64_t ay = y & sign ? 0 - y : y;
          const uint64_t limit = ((x ^ y) & sign) ? sign : sign - 1;
          overflow = ay && ax > limit / ay;
        } else if (op == 16 || op == 17)
          overflow = x == sign && y == UINT64_MAX;
      }
      if (overflow)
        fe_error(l, "signed integer overflow in #if");
    }
    switch (op) {
    case 0:
      a = value(x || y);
      break;
    case 1:
      a = value(x && y);
      break;
    case 2:
      a = (Val){x | y, u};
      break;
    case 3:
      a = (Val){x ^ y, u};
      break;
    case 4:
      a = (Val){x & y, u};
      break;
    case 5:
      a = value(x == y);
      break;
    case 6:
      a = value(x != y);
      break;
    case 7:
      a = value(lt);
      break;
    case 8:
      a = value(gt);
      break;
    case 9:
      a = value(!gt);
      break;
    case 10:
      a = value(!lt);
      break;
    case 11:
      a.x = y < 64 ? x << y : 0;
      break;
    case 12:
      a.x = y < 64 ? (a.uns ? x >> y : (uint64_t)((int64_t)x >> y)) : 0;
      break;
    case 13:
      a = (Val){x + y, u};
      break;
    case 14:
      a = (Val){x - y, u};
      break;
    case 15:
      a = (Val){x * y, u};
      break;
    default:
      if (!y) {
        if (live)
          fe_error(l, "division by zero in #if");
        a = (Val){0, u};
      } else if (u)
        a = (Val){op == 16 ? x / y : x % y, true};
      else if (x == (1ULL << 63) && y == UINT64_MAX)
        a = (Val){op == 16 ? x : 0, false};
      else
        a = value(op == 16 ? (uint64_t)((int64_t)x / (int64_t)y)
                           : (uint64_t)((int64_t)x % (int64_t)y));
      break;
    }
  }
  return a;
}
static bool defined(PP *p, Tok t) {
  return lookup_tok(p, &t) || (maybe_builtin_spelling(t.text) && special(t.text));
}
typedef struct {
  Seq prefix, suffix, empty;
  size_t limit, offset;
  unsigned char *bytes;
  size_t byte_count;
  bool supported;
} EmbedArgs;
/* GNU saved preprocessing output can replace long numeric byte lists by a
 * compact base64 resource. This is a raw-token encoding, not C escapes. */
static bool decode_embed(Seq text, EmbedArgs *out, SrcLoc loc) {
  if (!text.first)
    fe_error(loc, "base64 expects at least one string literal");
  size_t length = 0;
  for (PToken *n = text.first; n; n = next_token(n)) {
    const char *s = n->t.text;
    size_t l = strlen(s);
    if (n->t.kind != T_STRING || l < 2 || s[0] != '"' || s[l - 1] != '"')
      fe_error(loc, "base64 expects ordinary string literals");
    length += l - 2;
  }
  if (length % 4)
    return false;
  unsigned char *bytes = fe_alloc(length / 4 * 3 + 1);
  size_t pos = 0, produced = 0;
  unsigned quartet[4];
  for (PToken *n = text.first; n; n = next_token(n)) {
    const char *s = n->t.text + 1;
    for (; *s != '"'; s++) {
      unsigned c = (unsigned char)*s;
      int v = c >= 'A' && c <= 'Z'   ? (int)(c - 'A')
              : c >= 'a' && c <= 'z' ? (int)(c - 'a' + 26)
              : c >= '0' && c <= '9' ? (int)(c - '0' + 52)
              : c == '+'             ? 62
              : c == '/'             ? 63
              : c == '='             ? 64
                                     : -1;
      if (v < 0)
        return false;
      quartet[pos % 4] = (unsigned)v;
      pos++;
      if (pos % 4 == 0) {
        unsigned a = quartet[0], b = quartet[1], d = quartet[2], e = quartet[3];
        if (a == 64 || b == 64 || (d == 64 && e != 64) ||
            ((d == 64 || e == 64) && pos != length))
          return false;
        bytes[produced++] = (unsigned char)((a << 2) | (b >> 4));
        if (d != 64)
          bytes[produced++] = (unsigned char)((b << 4) | (d >> 2));
        if (e != 64)
          bytes[produced++] = (unsigned char)((d << 6) | e);
      }
    }
  }
  out->bytes = bytes;
  out->byte_count = produced;
  return true;
}
static EmbedArgs embed_args(PP *p, PToken *v, bool probe) {
  EmbedArgs r = {.limit = SIZE_MAX, .supported = true};
  unsigned flags = 0;
  for (; v;) {
    Tok key = v->t;
    v = next_token(v);
    if (key.kind != T_IDENT)
      fe_error(key.loc, "#embed parameter name must be an identifier");
    const char *s = key.text;
    size_t len = strlen(s);
    if (len >= 4 && !strncmp(s, "__", 2) && !strcmp(s + len - 2, "__"))
      s = fe_spell_save(s + 2, len - 4);
    bool prefixed = v && fe_eq(v->t, "::");
    if (prefixed) {
      if (!next_token(v) || next_token(v)->t.kind != T_IDENT)
        fe_error(key.loc, "invalid #embed parameter namespace");
      const char *part = next_token(v)->t.text;
      size_t m = strlen(part);
      if (m >= 4 && !strncmp(part, "__", 2) && !strcmp(part + m - 2, "__"))
        part = fe_spell_save(part + 2, m - 4);
      s = join(join(s, "::"), part);
      v = next_token(next_token(v));
    }
    unsigned flag = !strcmp(s, "prefix")        ? 1
                    : !strcmp(s, "suffix")      ? 2
                    : !strcmp(s, "if_empty")    ? 4
                    : !strcmp(s, "limit")       ? 8
                    : (!strcmp(s, "gnu::offset") || !strcmp(s, "clang::offset")) ? 16
                    : !strcmp(s, "gnu::base64") ? 32
                                                : 0;
    if (!flag) {
      if (!probe || (!prefixed && !p->opt->gnu))
        fe_error(key.loc, "unsupported #embed parameter %s", s);
      r.supported = false;
    }
    if (flags & flag)
      fe_error(key.loc, "duplicate embed parameter %s", s);
    flags |= flag;
    if (!v || !fe_eq(v->t, "(")) {
      if (flag)
        fe_error(key.loc, "expected '(' in #embed");
      continue;
    }
    v = next_token(v);
    Seq part = {0};
    /* Keep GNU's historical parenthesis-only compatibility for fixtures
     * that depend on split braces, but require the ISO balanced grammar in
     * strict C23. The stack is sized from actual token count, not C recursion. */
    size_t cap = 16, level = 1;
    char *stack = malloc(cap);
    if (!stack)
      fe_error(key.loc,"out of memory");
    stack[0] = ')';
    for (; v; v = next_token(v)) {
      Tok t = v->t;
      char open = fe_eq(t, "(") ? ')' :
                  !p->opt->gnu && fe_eq(t, "[") ? ']' :
                  !p->opt->gnu && fe_eq(t, "{") ? '}' : 0;
      char close = fe_eq(t, ")") ? ')' :
                   !p->opt->gnu && fe_eq(t, "]") ? ']' :
                   !p->opt->gnu && fe_eq(t, "}") ? '}' : 0;
      if (open) {
        if (level == cap) {
          cap *= 2;
          char *grown = realloc(stack, cap);
          if (!grown)
            fe_error(t.loc,"out of memory");
          stack = grown;
        }
        stack[level++] = open;
      } else if (close) {
        if (close != stack[level-1])
          fe_error(t.loc, "unbalanced delimiters in #embed parameter");
        if (!--level)
          break;
      }
      put(p, &part, &t, v->hide);
    }
    free(stack);
    if (!v)
      fe_error(key.loc, "unterminated #embed parameter");
    v = next_token(v);
    if (flag == 1)
      r.prefix = part;
    else if (flag == 2)
      r.suffix = part;
    else if (flag == 4)
      r.empty = part;
    else if (flag == 8 || flag == 16) {
      int old = p->testing;
      p->testing = TEST_EMBED;
      Seq expression = expand(p, part, 0);
      p->testing = old;
      for (PToken *e = expression.first; e; e = next_token(e))
        if (fe_eq(e->t, "defined"))
          fe_error(e->t.loc, "'defined' is not permitted in embed %s", s);
      ExprCursor c = {expression.first, key.loc, p->opt->c23, p->opt->gnu,
                      p->opt->short_wchar, p->opt->plain_char_unsigned, p->opt, false};
      Val n = conditional(&c, true, 0);
      if (c.p || (!n.uns && (int64_t)n.x < 0))
        fe_error(key.loc, "invalid embed %s", s);
      if (flag == 16 && n.x > LONG_MAX)
        fe_error(key.loc, "too large '%s' argument", s);
      if (n.x > SIZE_MAX)
        fe_error(key.loc, "embed %s exceeds implementation limit", s);
      if (flag == 8)
        r.limit = (size_t)n.x;
      else
        r.offset = (size_t)n.x;
    } else if (flag == 32) {
      if (!decode_embed(part, &r, key.loc)) {
        if (!probe)
          fe_error(key.loc, "invalid base64 embed data");
        r.supported = false;
      }
    }
  }
  if ((flags & 32) && (flags & (8 | 16))) {
    if (!probe)
      fe_error((SrcLoc){0}, "base64 conflicts with offset/limit");
    r.supported = false;
  }
  return r;
}
static unsigned probe_header(PP *p, Tok op, Seq args, unsigned depth) {
  bool angle = false;
  bool isembed = fe_eq(op, "__has_embed");
  PToken *v = args.first;
  SmallString spelling = {0};
  bool valid;
  /* Direct header names are opaque phase-3 tokens. Computed #embed
   * operands have already been expanded while their boundaries were found.
   * For __has_include only the computed form needs an expansion here. */
  if (isembed || (v && (v->t.kind == T_HEADER || v->t.kind == T_STRING)))
    valid = header_name(&v, &angle, &spelling);
  else {
    v = expand(p, args, depth + 1).first;
    valid = header_name(&v, &angle, &spelling);
  }
  if (!valid || (!isembed && v))
    fe_error(op.loc, "%s requires a header name", op.text);
  const char *name = ss_data(&spelling);
  unsigned result;
  if (!isembed) {
    int found = -1;
    result = resolve(p, p->include_path, name, angle,
                   fe_eq(op, "__has_include_next"), p->include_dir,
                   &found, NULL, NULL, NULL, NULL);
  } else {
    EmbedArgs r = embed_args(p, v, true);
    if (!r.supported) result = 0;
    else if (r.bytes)
      result = !angle && !strcmp(name, ".") ? (r.byte_count ? 1 : 2) : 0;
    else {
      struct stat st;
      result = resource(p, p->include_path, name, angle, NULL, &st) ?
          (r.limit && (uintmax_t)st.st_size > r.offset ? 1 : 2) : 0;
    }
  }
  ss_clear(&spelling);
  return result;
}
static bool cond(PP *p, Tok *ts, size_t n, SrcLoc loc, const char *path,
                 int idir) {
  p->invalid_if = false;
  p->testing = TEST_IF;
  p->include_path = path;
  p->include_dir = idir;
  Seq expr = expand(p, seq(p, ts, n), 0);
  p->testing = TEST_NONE;
  if (p->invalid_if)
    return false;
  /* GCC does not run _Pragma inside a conditional directive. Diagnose the
   * operator and recover without changing the state of later source lines. */
  for (PToken *n = expr.first; n; n = next_token(n))
    if (fe_eq(n->t, "_Pragma") && next_token(n) && fe_eq(next_token(n)->t, "(")) {
      fe_semantic_error(n->t.loc, "missing binary operator before token '_Pragma'");
      return false;
    }
  /* Expansion still happens on the whole expression. The diagnostic only
   * applies when evaluation reaches an identifier converted to zero. */
  ExprCursor c = {expr.first, loc, p->opt->c23, p->opt->gnu,
                  p->opt->short_wchar, p->opt->plain_char_unsigned, p->opt,
                  p->opt->warn_undef};
  Val v = conditional(&c, true, 0);
  if (c.p)
    fe_error(c.p->t.loc, "unexpected token in #if: %s", c.p->t.text);
  return v.x != 0;
}
static bool contains(Strs *s, const char *name) {
  for (size_t i = 0; i < s->len; ++i)
    if (!strcmp(s->data[i], name))
      return true;
  return false;
}
typedef struct IfLevel {
  bool active, taken, outer, seen_else;
  SrcLoc l;
  struct IfLevel *prev;
} IfLevel;
static void flush(PP *p, Seq *pending, Tokens *out) {
  if (!pending->first)
    return;
  if(!p->opt->assembler_cpp) {
    ExpandSink sink={out,SIZE_MAX};
    (void)expand_core(p,*pending,0,&sink);
    if(sink.first_quote!=SIZE_MAX) {
      size_t w=sink.first_quote;
      for(size_t i=w;i<out->len;i++){
        Tok *t=&out->data[i];
        if(t->kind==T_PUNCT && (t->text[0] == '\'' || t->text[0] == '"')){
          fe_semantic_error(t->loc,"missing terminating %c character",t->text[0]);continue;
        }
        out->data[w++]=*t;
      }
      out->len=w;p->bad_quote=true;
    }
    *pending=(Seq){0};return;
  }
  Seq v = expand(p, *pending, 0);
  bool asm_cpp = p->opt->assembler_cpp;
  bool asm_comment=false, bad_quote=false;
  for (PToken *n = v.first; n; n = next_token(n)) {
    const Tok *t = &n->t;
    if(asm_cpp&&fe_token_eq(t,"#"))asm_comment=true;
    /* Unterminated quote tokens from lex.c are always single-byte T_PUNCT. */
    if (!asm_comment && t->kind == T_PUNCT && (t->text[0] == '\'' || t->text[0] == '"')) {
      /* A lone quote here is already a separate preprocessing token. Report
         the other active literals in this batch before rejecting the output. */
      fe_semantic_error(t->loc, "missing terminating %c character", t->text[0]);
      bad_quote=true;
      continue;
    }
    *fe_append_token(out) = *t;
  }
  if(bad_quote) p->bad_quote = true;
  if(asm_cpp)
    fe_push(out,(Tok){.kind=T_NL,.text="\n"});
  *pending = (Seq){0};
}
static const char *plain(Tok *d, size_t n) {
  size_t bytes = 1;
  for (size_t j = 0; j < n; ++j)
    bytes += strlen(fe_spelling(d[j])) + 1;
  char *s = fe_spell_alloc(bytes), *w = s;
  for (size_t j = 0; j < n; ++j) {
    if (j && d[j].spaced)
      *w++ = ' ';
    size_t sz = strlen(fe_spelling(d[j]));
    memcpy(w, fe_spelling(d[j]), sz);
    w += sz;
  }
  *w = 0;
  return s;
}
static void embed(PP *p, const char *file, EmbedArgs r, Tok t, Tokens *out) {
  Seq prefix = r.prefix, suffix = r.suffix, empty = r.empty;
  size_t lim = r.limit;
  FILE *f = r.bytes ? NULL : fopen(file, "rb");
  if (r.bytes)
    lim = r.byte_count;
  if (!f && !r.bytes)
    fe_error(t.loc, "cannot open %s", file);
  if (r.offset) {
    struct stat st;
    if (stat(file, &st))
      fe_error(t.loc, "cannot inspect embed resource %s", file);
    if ((uintmax_t)st.st_size <= r.offset)
      lim = 0;
    else if (r.offset > LONG_MAX || fseek(f, (long)r.offset, SEEK_SET))
      fe_error(t.loc, "cannot seek embed resource %s", file);
  }
  size_t i = 0;
  int ch;
  while (i < lim && (ch = r.bytes ? r.bytes[i] : fgetc(f)) != EOF) {
    if (!i) {
      for (PToken *n = prefix.first; n; n = next_token(n))
        fe_push(out, n->t);
    } else
      fe_push(out, synth(t, T_PUNCT, ","));
    if (!p->byte_spellings[ch])
      p->byte_spellings[ch] = num((unsigned)ch);
    fe_push(out, synth(t, T_NUMBER, p->byte_spellings[ch]));
    i++;
  }
  if (f && ferror(f))
    fe_error(t.loc, "error reading %s", file);
  if (f)
    fclose(f);
  for (PToken *n = i ? suffix.first : empty.first; n; n = next_token(n))
    fe_push(out, n->t);
  (void)p;
}
/* Classify the directive once. The spelling is authoritative even for
 * unknown directives and numeric GNU line markers. */
typedef enum {
  DIR_UNKNOWN, DIR_IF, DIR_IFDEF, DIR_IFNDEF, DIR_ELIF, DIR_ELIFDEF,
  DIR_ELIFNDEF, DIR_ELSE, DIR_ENDIF, DIR_DEFINE, DIR_UNDEF, DIR_INCLUDE,
  DIR_INCLUDE_NEXT, DIR_IMPORT, DIR_EMBED, DIR_PRAGMA, DIR_LINE,
  DIR_ERROR, DIR_WARNING
} Directive;

static Directive directive_kind(const char *s) {
  switch (*s) {
    case 'd': if (!strcmp(s, "define")) return DIR_DEFINE; break;
    case 'i':
      if (!strcmp(s, "if")) return DIR_IF;
      if (!strcmp(s, "ifdef")) return DIR_IFDEF;
      if (!strcmp(s, "ifndef")) return DIR_IFNDEF;
      if (!strcmp(s, "include")) return DIR_INCLUDE;
      if (!strcmp(s, "include_next")) return DIR_INCLUDE_NEXT;
      if (!strcmp(s, "import")) return DIR_IMPORT;
      break;
    case 'e':
      if (!strcmp(s, "endif")) return DIR_ENDIF;
      if (!strcmp(s, "else")) return DIR_ELSE;
      if (!strcmp(s, "elif")) return DIR_ELIF;
      if (!strcmp(s, "elifdef")) return DIR_ELIFDEF;
      if (!strcmp(s, "elifndef")) return DIR_ELIFNDEF;
      if (!strcmp(s, "embed")) return DIR_EMBED;
      if (!strcmp(s, "error")) return DIR_ERROR;
      break;
    case 'u': if (!strcmp(s, "undef")) return DIR_UNDEF; break;
    case 'p': if (!strcmp(s, "pragma")) return DIR_PRAGMA; break;
    case 'l': if (!strcmp(s, "line")) return DIR_LINE; break;
    case 'w': if (!strcmp(s, "warning")) return DIR_WARNING; break;
  }
  return DIR_UNKNOWN;
}

/* Incremental include-guard tracker updated one logical line at a time so
 * headers can be streamed via FeLexCursor without materializing a full-file
 * lex vector just for outer_guard(). */
typedef struct {
  const char *name;
  unsigned depth;
  bool closed, bad;
} GuardScan;

static inline void guard_scan_line(GuardScan *gs, const Tok *v, size_t n) {
  if (gs->bad || !n) return;
  if (gs->closed) { gs->bad = true; return; }
  if (!gs->name) {
    if (n == 3 && fe_eq(v[0], "#") && fe_eq(v[1], "ifndef") &&
        v[2].kind == T_IDENT) {
      gs->name = v[2].text;
      gs->depth = 1;
      return;
    }
    if (n == 5 && fe_eq(v[0], "#") && fe_eq(v[1], "if") &&
        fe_eq(v[2], "!") && fe_eq(v[3], "defined") && v[4].kind == T_IDENT) {
      gs->name = v[4].text;
      gs->depth = 1;
      return;
    }
    if (n == 7 && fe_eq(v[0], "#") && fe_eq(v[1], "if") &&
        fe_eq(v[2], "!") && fe_eq(v[3], "defined") && fe_eq(v[4], "(") &&
        v[5].kind == T_IDENT && fe_eq(v[6], ")")) {
      gs->name = v[5].text;
      gs->depth = 1;
      return;
    }
    gs->bad = true;
    return;
  }
  if (n < 2 || !fe_eq(v[0], "#")) return;
  Tok op = v[1];
  if (fe_eq(op, "if") || fe_eq(op, "ifdef") || fe_eq(op, "ifndef"))
    gs->depth++;
  else if (fe_eq(op, "endif")) {
    if (!--gs->depth) gs->closed = true;
  } else if (gs->depth == 1 && (fe_eq(op, "else") || fe_eq(op, "elif") ||
                                fe_eq(op, "elifdef") || fe_eq(op, "elifndef")))
    gs->bad = true;
}

/* Flat fast path for active non-directive lines whose only
 * macros are non-recursive simple object-like macros (e.g. SQLITE_OK, NULL,
 * SQLITE_PRIVATE) or Bloom-filter false positives. Avoids PToken allocation,
 * expansion span construction, expand(), and flush() on the vast majority of
 * macro-bearing lines in real C code. */
static bool expand_line_flat(PP *p, const Tok *d, size_t n, Tokens *out) {
  if (p->poisoned.len)
    return false;
  /* Cache per-token macro hits from the validation pass so the emission pass
   * never repeats hash-table probes on the same line. */
  Macro *hits_inline[64];
  Macro **hits = n <= 64 ? hits_inline : NULL;
  size_t out_n = 0;
  for (size_t j = 0; j < n; ++j) {
    if (hits) hits[j] = NULL;
    uint8_t k = d[j].kind;
    if (k == T_PUNCT && (d[j].text[0] == '\'' || d[j].text[0] == '"'))
      return false;
    if (k != T_IDENT) {
      out_n++;
      continue;
    }
    if (d[j].text[0] == '_' &&
        (d[j].text[1] == '_' || strcmp(d[j].text, "_Pragma") == 0))
      return false;
    Macro *m = lookup_tok(p, &d[j]);
    if (!m) {
      out_n++;
      continue;
    }
    if (m->fn || m->var || m->body_len > 8 ||
        m == p->date_macro || m == p->time_macro || m == p->timestamp_macro)
      return false;
    for (size_t b = 0; b < m->body_len; ++b) {
      const Tok *bt = &m->body[b];
      if (bt->kind == T_PUNCT &&
          (fe_token_eq(bt, "##") || bt->text[0] == '\'' || bt->text[0] == '"'))
        return false;
      if (bt->kind == T_IDENT) {
        uint32_t bh = fe_token_hash(bt);
        if(!bh)bh=fe_name_hash(bt->text);
        if ((bt->text[0] == '_' &&
             (bt->text[1] == '_' || strcmp(bt->text, "_Pragma") == 0)) ||
            macro_filter_hit(p, bh))
          return false;
      }
    }
    if (hits) hits[j] = m;
    out_n += m->body_len;
  }
  if (!out_n)
    return true;
  fe_reserve_tokens(out, out_n);
  Tok *w = out->data + out->len;
  for (size_t j = 0; j < n; ++j) {
    Macro *m = hits ? hits[j] : (d[j].kind == T_IDENT ? lookup_tok(p, &d[j]) : NULL);
    if (m) {
      for (size_t b = 0; b < m->body_len; ++b) {
        Tok t = m->body[b];
        t.loc = d[j].loc;
        fe_token_set_expansion(&t,d[j].loc.line,d[j].loc.column);
        t.system_header = d[j].system_header;
        if (b == 0) t.spaced = d[j].spaced;
        *w++ = t;
      }
      continue;
    }
    *w++ = d[j];
  }
  out->len = (size_t)(w - out->data);
  return true;
}

static Guard *guarded(PP *p, FileKey key) {
  Guard *g = p->guards[file_key_hash(key) & (GUARD_BUCKETS - 1)];
  for (; g; g = g->next)
    if (file_key_eq(g->key, key))
      break;
  return g;
}
static void process(PP *p, const char *path, const char *input, int idir,
                    Tokens *out, bool primary, bool inherit_system,
                    const FileKey *known_key, int open_fd, int64_t size_hint) {
  FileKey key = known_key ? *known_key : file_key_from_path(path);
  if (once_has(p, key)) {
#if !defined(_WIN32)
    if (open_fd >= 0) close(open_fd);
#endif
    return;
  }
  if (++p->depth > 200) {
#if !defined(_WIN32)
    if (open_fd >= 0) close(open_fd);
#endif
    fe_error((SrcLoc){path, 1, 1}, "include nesting exceeds 200 files");
  }
  dep_add(p, path);
  Guard *g = guarded(p, key);
  if (g && g->name && lookup(p, g->name)) {
#if !defined(_WIN32)
    if (open_fd >= 0) close(open_fd);
#endif
    p->depth--;
    return;
  }
  TokenPool local = {0}, *parent_pool = p->pool;
  p->pool = &local;
  FileKey parent_key = p->active_key;
  bool parent_has_key = p->has_active_key;
  size_t first_output = out->len;
  p->active_key = key;
  p->has_active_key = true;
  const char *parent_path = p->physical_path, *parent_timestamp = p->timestamp;
  bool parent_system_header = p->system_header, parent_primary = p->primary_source;
  p->primary_source = primary;
  p->physical_path = path;
  p->timestamp = NULL;
  p->system_header = inherit_system || (idir >= 0 && (size_t)idir >=
      p->opt->quote_dirs.len + p->opt->include_dirs.len);
  FeLexCursor cur;
  if (input) {
    fe_lex_cursor_init(&cur, path, input, p->opt->assembler_cpp, p->opt->keep_comments);
  } else {
    char *owned = p->pch ? pch_input(p,path,key,open_fd) :
                  open_fd >= 0 ? fe_read_fd(open_fd, path, size_hint) : fe_read(path);
    fe_lex_cursor_take(&cur, path, owned, p->opt->assembler_cpp, p->opt->keep_comments);
  }
  /* Pre-size the PP output vector once for the primary TU so clean lines
   * lex directly into `out` without 15+ doubling realloc+page-fault cycles. */
  if (primary && cur.length >= 64) {
    size_t est = cur.length / 5 + 64;
    if (est > 2600000u) est = 2600000u;
    fe_reserve_tokens(out, est);
  }
  bool track_guard = (!g && !primary);
  GuardScan gs = {0};
  Tokens line_buf = {0};
  /* Most headers nest only a few conditionals. Reuse an inline stack
   * rather than allocating and abandoning an object at each #if. */
  IfLevel inline_levels[16],*levels=inline_levels,*condstack=NULL;
  size_t levels_len=0,levels_cap=sizeof inline_levels/sizeof inline_levels[0];
  Seq pending = {0};
  unsigned parens = 0;
  const char *logical = path;
  int64_t delta = 0;
  for (;;) {
    /* An unfinished macro invocation may span conditional directives. Never
     * recycle its spans until flush has consumed their tokens. */
    if (!pending.first) {
      local.active = NULL;
      local.next = local.end = NULL;
    }
    bool active = !condstack || condstack->active;
    bool stamp_loc = (logical != path || delta || p->system_header);
    bool clean = false;
    unsigned physical = 1;
    Tok *d = NULL;
    size_t n = 0;
    /* Direct zero-copy fast path: lex active non-directive lines straight into
     * `out`. If the line turns out to be a directive or hits the macro filter,
     * move only that single line into `line_buf` and rewind `out->len`. */
    if (active && !p->opt->assembler_cpp && !p->pack && !p->x64_isa &&
        !p->poisoned.len && !p->opt->keep_comments && !pending.first && !stamp_loc) {
      size_t start = out->len;
      if (!fe_lex_next_line(&cur, out, p->macro_filter, MACRO_FILTER_WORDS - 1,
                            &clean, &physical))
        break;
      n = out->len - start;
      if (track_guard)
        guard_scan_line(&gs, out->data + start, n);
      if (clean)
        continue;
      line_buf.len = 0;
      fe_reserve_tokens(&line_buf, n);
      memcpy(line_buf.data, out->data + start, n * sizeof(Tok));
      line_buf.len = n;
      out->len = start;
      d = line_buf.data;
      if (!fe_eq(d[0], "#") && expand_line_flat(p, d, n, out))
        continue;
    } else if (!active && !p->opt->assembler_cpp) {
      /* Inactive #if/#ifdef branch: skip non-directive lines without interning
       * identifiers or constructing Tok records (~30% of sqlite3.c). */
      line_buf.len = 0;
      if (!fe_lex_skip_inactive_line(&cur, &line_buf, &physical))
        break;
      n = line_buf.len;
      d = line_buf.data;
      if (track_guard)
        guard_scan_line(&gs, d, n);
    } else {
      line_buf.len = 0;
      if (!fe_lex_next_line(&cur, &line_buf, p->macro_filter,
                            MACRO_FILTER_WORDS - 1, &clean, &physical))
        break;
      n = line_buf.len;
      d = line_buf.data;
      if (track_guard)
        guard_scan_line(&gs, d, n);
      if (stamp_loc) {
        for (size_t j = 0; j < n; ++j) {
          d[j].loc.path = logical;
          d[j].system_header = p->system_header;
          d[j].loc.line = (unsigned)((int64_t)d[j].loc.line + delta);
        }
      }
      if (active && !p->opt->assembler_cpp && !p->pack && !p->x64_isa &&
          !p->poisoned.len && !p->opt->keep_comments && !fe_eq(d[0], "#")) {
        if (pending.first && !parens && !fe_eq(d[0], "(")) {
          bool d0_may_expand = false;
          if (d[0].kind == T_IDENT) {
            uint32_t h0 = fe_token_hash(&d[0]);
            if(!h0)h0=fe_name_hash(d[0].text);
            d0_may_expand =
                (d[0].text[0] == '_' &&
                 (d[0].text[1] == '_' || strcmp(d[0].text, "_Pragma") == 0)) ||
                macro_filter_hit(p, h0);
          }
          if (!d0_may_expand) {
            flush(p, &pending, out);
            local.active = NULL;
            local.next = local.end = NULL;
          }
        }
        if (!pending.first) {
          if (clean) {
            fe_reserve_tokens(out, n);
            memcpy(out->data + out->len, d, n * sizeof(Tok));
            out->len += n;
            continue;
          }
          if (expand_line_flat(p, d, n, out))
            continue;
        }
      }
    }
    if (!n)
      continue;
    if (!fe_eq(d[0], "#")) {
      if (active) {
        if (pending.last)
          d[0].spaced = true;
        /* Count open parentheses while the raw records are already hot in
         * the queue copy; comments end ASM delimiter tracking for this line. */
        put_array(p, &pending, d, n, &parens, p->opt->assembler_cpp);
        /* Preserve assembly statement boundaries after physical splicing.
           CPP function arguments may span more than one logical line. */
        if(p->opt->assembler_cpp&&!parens)
          flush(p,&pending,out);
      }
      continue;
    }
    /* In -C a leading comment is itself a preprocessing token, so a
       following # is not a directive. Once a directive is recognized,
       its internal comments are whitespace (including #define bodies). */
    if(p->opt->keep_comments){
      size_t w=1; bool separated=false;
      for(size_t j=1;j<n;++j){
        if(d[j].kind==T_COMMENT){separated=true;continue;}
        d[j].spaced|=separated;separated=false;d[w++]=d[j];
      }
      n=w;
    }
    if (n == 1)
      continue;
    Tok op = d[1];
    Directive kind = directive_kind(op.text);
    d += 2;
    n -= 2;
    bool initial = kind == DIR_IF || kind == DIR_IFDEF || kind == DIR_IFNDEF;
    bool alt = kind == DIR_ELIF || kind == DIR_ELIFDEF || kind == DIR_ELIFNDEF;
    bool conditional_directive =
        initial || alt || kind == DIR_ELSE || kind == DIR_ENDIF;
    /* __extension__ immediately preceding an expression directive
       suppresses the dialect warning, just as on GNU expression tokens. */
    bool embed_extension = kind == DIR_EMBED && pending.last &&
                           fe_eq(pending.last->t, "__extension__");
    /* Kernel struct_group uses conditionals inside macro arguments. Retain the
     * unfinished call across these directives, collecting only active tokens.
     */
    if (!parens || (!conditional_directive && active)) {
      flush(p, &pending, out);
      parens = 0;
    }
    if (conditional_directive) {
      if (initial) {
        if(levels_len==levels_cap){
          if(levels_cap>SIZE_MAX/2/sizeof *levels)
            fe_error(op.loc,"conditional nesting overflow");
          size_t cap=levels_cap*2;
          IfLevel *grown=malloc(cap*sizeof *grown);
          if(!grown)fe_error(op.loc,"out of memory");
          memcpy(grown,levels,levels_len*sizeof *grown);
          if(levels!=inline_levels)free(levels);
          levels=grown;levels_cap=cap;
        }
        condstack=&levels[levels_len++];
        *condstack=(IfLevel){.outer=active,.l=op.loc};
      } else if (!condstack) {
        fe_semantic_error(op.loc, "'#%s' without '#if'", op.text);
        continue;
      } else if (kind == DIR_ENDIF) {
        if (condstack->outer && n)
          fe_semantic_error(d[0].loc, "extra tokens at end of '#endif' directive");
        --levels_len;
        condstack=levels_len?&levels[levels_len-1]:NULL;
        continue;
      } else if (condstack->seen_else) {
        fe_semantic_error(op.loc, "'#%s' after '#else'", op.text);
        fe_semantic_error(condstack->l, "the conditional began here");
        /* Keep the opener for its matching #endif but do not enter the
         * malformed duplicate branch, even if the previous #else was active. */
        condstack->active = false;
        continue;
      }
      if (kind == DIR_ELSE) {
        if (condstack->outer && n)
          fe_semantic_error(d[0].loc, "extra tokens at end of '#else' directive");
        condstack->active = condstack->outer && !condstack->taken;
        condstack->seen_else = true;
        continue;
      }
      bool q = false;
      if (condstack->outer && !condstack->taken) {
        if (p->poisoned.len)
          for (size_t j = 0; j < n; ++j) reject_poison(p, d[j]);
        if (kind == DIR_IF || kind == DIR_ELIF)
          q = cond(p, d, n, op.loc, path, idir);
        else {
          if (!n)
            fe_semantic_error(op.loc, "no macro name given in '#%s' directive", op.text);
          else if (d[0].kind != T_IDENT)
            fe_semantic_error(d[0].loc, "macro names must be identifiers");
          else {
            if (n > 1)
              fe_semantic_error(d[1].loc, "extra tokens at end of '#%s' directive", op.text);
            q = defined(p, d[0]);
            if (kind == DIR_IFNDEF || kind == DIR_ELIFNDEF)
              q = !q;
          }
        }
      }
      condstack->active = q;
      if (q)
        condstack->taken = true;
      continue;
    }
    if (!active)
      continue;
    bool poisoned = false;
    if (p->poisoned.len && kind != DIR_PRAGMA && kind != DIR_INCLUDE &&
        kind != DIR_INCLUDE_NEXT && kind != DIR_IMPORT && kind != DIR_EMBED &&
        kind != DIR_ERROR && kind != DIR_WARNING)
      for (size_t j = 0; j < n; ++j) poisoned |= reject_poison(p, d[j]);
    if (poisoned && (kind == DIR_DEFINE || kind == DIR_UNDEF)) continue;
    if (kind == DIR_DEFINE)
      define(p, d, n, op.loc, false);
    else if (kind == DIR_UNDEF) {
      if (n != 1 || d[0].kind != T_IDENT)
        fe_error(op.loc, "#undef expects an identifier");
      if (!check_macro_name(p, d[0]))
        continue;
      if(p->pch)pch_macro(p,d,1,true);
      remove_macro(p, d[0].text);
    } else if (kind == DIR_INCLUDE || kind == DIR_INCLUDE_NEXT ||
               kind == DIR_EMBED || kind == DIR_IMPORT) {
      bool isembed = kind == DIR_EMBED, angle = false;
      int found = -1;
      Seq raw = seq(p, d, n);
      if (isembed) {
        p->include_path = path;
        p->include_dir = idir;
        p->testing = TEST_EMBED;
      }
      PToken *cursor = raw.first;
      SmallString spelling = {0};
      bool valid = header_name(&cursor, &angle, &spelling);
      if (!valid) {
        for (PToken *e = raw.first; e; e = next_token(e)) e->source_token = true;
        Seq expanded = expand(p, raw, 0);
        cursor = expanded.first;
        valid = header_name(&cursor, &angle, &spelling);
      } else if (isembed && cursor) {
        Seq tail = {cursor, raw.last, 0};
        cursor = expand(p, tail, 0).first;
      }
      p->testing = TEST_NONE;
      if (!valid || (!isembed && cursor))
        fe_error(op.loc, "expected header name after macro expansion in #%s",
                 op.text);
      const char *name = ss_data(&spelling);
      bool next = kind == DIR_INCLUDE_NEXT;
      if (next && primary)
        fe_warn(op.loc, "#include_next in primary source file");
      const char *file = NULL;
      FileKey fk = {0};
      int open_fd = -1;
      int64_t size_hint = -1;
      if (isembed) resource(p, path, name, angle, &file, NULL);
      else resolve(p, path, name, angle, next, idir, &found, &file, &fk,
                   &open_fd, &size_hint);
      if (isembed) {
        if(!embed_extension){
          if(!p->opt->c23&&p->opt->pedantic_errors)
            fe_error(op.loc,"'#embed' before C23 is a GCC extension");
          if(!p->opt->c23&&p->opt->warn_pedantic)
            fe_warn(op.loc,"'#embed' before C23 is a GCC extension");
          if(p->opt->warn_c11_c23>0)
            fe_warn(op.loc,"'#embed' is a C23 feature");
        }
        EmbedArgs ea = embed_args(p, cursor, false);
        if (ea.bytes) {
          if (angle || strcmp(name, "."))
            fe_error(op.loc,
                     "base64 requires quoted resource name of a single dot");
        } else {
          if (!file)
            fe_error(op.loc, "cannot open embed resource %s", name);
          if (file == name) file = ss_take(&spelling);
          dep_add(p, file);
        }
        embed(p, file, ea, op, out);
      } else {
        if (!file)
          fe_error(op.loc, "cannot find %s", name);
        if (file == name) file = ss_take(&spelling);
        if (!once_has(p, fk)) {
          Guard *ig = guarded(p, fk);
          if (ig && ig->name && lookup(p, ig->name)) {
#if !defined(_WIN32)
            if (open_fd >= 0) close(open_fd);
#endif
            dep_add(p, file);
          } else {
            process(p, file, NULL, found, out, false, p->system_header, &fk,
                    open_fd, size_hint);
          }
        } else {
#if !defined(_WIN32)
          if (open_fd >= 0) close(open_fd);
#endif
        }
        if (kind == DIR_IMPORT)
          once_add(p, fk);
      }
      ss_clear(&spelling);
    } else if (kind == DIR_PRAGMA) {
      Tok printed = handle_pragma(p,op,d,n,0);
      if(printed.kind==T_PRAGMA||printed.kind==T_X64_TARGET_PRAGMA)fe_push(out,printed);
    } else if (kind == DIR_ERROR)
      fe_error(op.loc, "#error %s", plain(d, n));
    else if (kind == DIR_WARNING)
      fe_warn(op.loc, "#warning %s", plain(d, n));
    else if (kind == DIR_LINE || op.kind == T_NUMBER) {
      Seq v = kind == DIR_LINE ? expand(p, seq(p, d, n), 0) : seq(p, d - 1, n + 1);
      if (!v.first || v.first->t.kind != T_NUMBER)
        fe_error(op.loc, "#line expects a line number");
      bool marker = op.kind == T_NUMBER;
      Tok line = v.first->t;
      const char *q = line.text;
      unsigned l = 0;
      for (bool any = false; *q; ++q) {
        if (*q == '\'' && !marker && p->opt->c23 && any &&
            q[1] >= '0' && q[1] <= '9')
          continue;
        if (*q < '0' || *q > '9' || l > (2147483647u - (*q - '0')) / 10u)
          fe_error(line.loc, "invalid #line number");
        l = 10 * l + (unsigned)(*q - '0');
        any = true;
      }
      if (!l && !marker)
        fe_error(op.loc, "invalid #line number: zero");
      delta = (int64_t)l - (int64_t)physical - 1;
      PToken *name = next_token(v.first);
      if (name) {
        Tok t = name->t;
        if (t.kind != T_STRING || *t.text != '"')
          fe_error(t.loc, "#line filename must be an ordinary string literal");
        size_t len = strlen(t.text);
        char *decoded = fe_spell_alloc(len), *w = decoded;
        for (const char *r = t.text + 1; *r != '"';) {
          bool numeric;
          uint32_t u = literal_char(&r, t, p->opt->gnu, UINT8_MAX, &numeric);
          if (!u)
            fe_error(t.loc, "NUL in #line filename");
          if (numeric)
            *w++ = (char)u;
          else {
            unsigned char code[4];
            unsigned count = utf8_bytes(u, code);
            memcpy(w, code, count);
            w += count;
          }
        }
        *w = 0;
        logical = decoded;
        /* Preexpanded C starts with a GNU marker naming the original
         * primary input. A #line cannot rename that persistent identity. */
        if(marker&&primary&&physical==1&&!next_token(name)&&p->opt->preprocessed_linemarkers)
          p->opt->diagnostic_main_file=decoded;
        if (!marker && next_token(name))
          fe_error(next_token(name)->t.loc, "extra tokens after #line filename");
      }
      if (marker) {
        /* A GNU linemarker's flags describe the destination, not the
         * diagnostic locations on the preprocessor line itself. A marker
         * without a filename still changes the header kind. */
        p->system_header = false;
        for (PToken *flag = name ? next_token(name) : NULL; flag; flag = next_token(flag))
          if (fe_eq(flag->t, "3")) p->system_header = true;
      }

    } else if(p->opt->assembler_cpp&&fe_eq(d[-2],"#")){
      /* A leading GAS # comment may look like an unknown directive.
         GCC's assembler CPP preserves that line for the assembler. */
      append(p,&pending,seq(p, d-2,n+2));
      flush(p,&pending,out);
    } else
      fe_error(op.loc, "unknown preprocessing directive: %s", op.text);
  }
  flush(p, &pending, out);
  if (condstack)
    fe_error(condstack->l, "unterminated conditional directive");
  if(levels!=inline_levels)free(levels);
  /* Two expansions of the same single-line header have equal file/line
     coordinates. Preserve the inclusion boundary for textual -E output. */
  if(out->len>first_output)out->data[first_output].source_start=true;
  if (track_guard) {
    unsigned k = file_key_hash(key) & (GUARD_BUCKETS - 1);
    g = pp_lifetime_alloc(p,sizeof *g);
    g->key = key;
    g->name = (!gs.bad && gs.closed) ? gs.name : NULL;
    g->next = p->guards[k];
    p->guards[k] = g;
  }
  /* Definitions and output own their Tok records, not this cursor or buffer. */
  free(line_buf.data);
  fe_lex_cursor_free(&cur);
  p->pool = parent_pool;
  if (local.first) {
    TokenBlock *tail = local.first;
    while (tail->next)
      tail = tail->next;
    tail->next = p->free_blocks;
    p->free_blocks = local.first;
  }
  p->active_key = parent_key;
  p->has_active_key = parent_has_key;
  p->physical_path = parent_path;
  p->timestamp = parent_timestamp;
  p->system_header = parent_system_header;
  p->primary_source = parent_primary;
  p->depth--;
}
static void from_string(PP *p, const char *s) {
  /* Synthetic definitions consume just one logical line. Token spellings
     have TU lifetime; define() owns its replacement-list copy. */
  FeLexCursor cur;
  fe_lex_cursor_init(&cur, "<predefined>", s, false, false);
  Tokens *line = &p->predefined_line;
  line->len = 0;
  (void)fe_lex_next_line(&cur, line, NULL, 0, NULL, NULL);
  /* A command-line -D can contain extra physical lines. Diagnose their
     lexing before the definition itself, as fe_lex() did. Appending to the
     same scratch vector keeps the first logical line intact across growth. */
  size_t first_len = line->len;
  while (!cur.eof)
    (void)fe_lex_next_line(&cur, line, NULL, 0, NULL, NULL);
  define(p, line->data, first_len,
         first_len ? line->data[0].loc : (SrcLoc){"<predefined>",1,1}, true);
  fe_lex_cursor_free(&cur);
}
/* The standalone driver processes one TU before emitting its optional -dM
 * listing. Retain the completed table only on request, never read it while
 * expanding (including recursive file inclusions). */
static PP *dump_state;
static int compare_macro(const void *pa, const void *pb) {
  const Macro *const *a = pa, *const *b = pb;
  return strcmp((*a)->name, (*b)->name);
}
/* Macro names are unique in the hash table (redefinition replaces or is
 * diagnosed), so ties cannot occur. */
static inline int macro_less(Macro *a, Macro *b) { return compare_macro(&a, &b) < 0; }
AIR_DEFINE_SORT(macro_sort, Macro *, macro_less)
void fe_dump_macros(FILE *out) {
  PP *p = dump_state;
  if (!p)
    return;
  size_t count = p->macro_len;
  Macro **items = fe_alloc((count ? count : 1) * sizeof(*items));
  size_t used = 0;
  for (size_t i = 0; i < p->macro_cap; ++i)
    if (p->macros[i])
      items[used++] = p->macros[i];
  macro_sort(items, count);
  for (size_t i = 0; i < count; ++i) {
    Macro *m = items[i];
    if (m == p->date_macro || m == p->time_macro || m == p->timestamp_macro)
      continue;
    fprintf(out, "#define %s", m->name);
    if (m->fn) {
      fputc('(', out);
      for (size_t j = 0; j < m->nargs; ++j) {
        if (j)
          fputc(',', out);
        const char *name = m->params[j].spelling;
        bool var = m->var && j + 1 == m->nargs;
        if (!var || strcmp(name, "__VA_ARGS__"))
          fputs(name, out);
        if (var)
          fputs("...", out);
      }
      fputc(')', out);
    }
    for (size_t j = 0; j < m->body_len; ++j) {
      Tok t = m->body[j];
      if (!j || t.spaced)
        fputc(' ', out);
      fputs(fe_spelling(t), out);
    }
    fputc('\n', out);
  }
  if (ferror(out))
    fe_error((SrcLoc){0}, "cannot write macro definitions");
}
#include "pp_pch.inc"

Tokens fe_pp(const char *path, const char *input, FeOptions *options) {
  PP *p = fe_alloc(sizeof *p);
  p->opt = options;
  p->base = path;
  options->diagnostic_main_file=path;
  for (size_t i = 0; i < options->dependencies.len; ++i)
    strset_add(&p->dep_set, options->dependencies.data[i]);
  Tokens out = {0};
  static const char *const pre[] = {"__STDC__ 1",
                                    "__STDC_EMBED_NOT_FOUND__ 0",
                                    "__STDC_EMBED_FOUND__ 1",
                                    "__STDC_EMBED_EMPTY__ 2",
                                    /* ELF x86-64 uses bare external symbols.
                                     * glibc's C23 redirect asm names stringify
                                     * this macro before concatenating the name. */
                                    "__USER_LABEL_PREFIX__",
                                    "__CHAR_BIT__ 8",
                                    "__BITINT_MAXWIDTH__ 128",
                                    "__ATOMIC_RELAXED 0", "__ATOMIC_CONSUME 1", "__ATOMIC_ACQUIRE 2",
                                    "__ATOMIC_RELEASE 3", "__ATOMIC_ACQ_REL 4", "__ATOMIC_SEQ_CST 5",
                                    "__ORDER_LITTLE_ENDIAN__ 1234",
                                    "__ORDER_BIG_ENDIAN__ 4321",
                                    "__ORDER_PDP_ENDIAN__ 3412",
                                    "__INT_MAX__ 2147483647",
                                    "__SHRT_MAX__ 32767",
                                    "__SCHAR_MAX__ 127",
                                    "__LONG_LONG_MAX__ 9223372036854775807LL",
                                    "__SCHAR_WIDTH__ 8",
                                    "__SHRT_WIDTH__ 16",
                                    "__INT_WIDTH__ 32",
                                    "__LONG_LONG_WIDTH__ 64",
                                    "__SIZEOF_SHORT__ 2",
                                    "__SIZEOF_INT__ 4",
                                    "__SIZEOF_LONG_LONG__ 8",
                                    "__FLT_RADIX__ 2",
                                    "__FLT_MANT_DIG__ 24",
                                    "__DBL_MANT_DIG__ 53",
                                    "__FLT_DIG__ 6",
                                    "__DBL_DIG__ 15",
                                    "__FLT_MIN_EXP__ (-125)",
                                    "__DBL_MIN_EXP__ (-1021)",
                                    "__FLT_MAX_EXP__ 128",
                                    "__DBL_MAX_EXP__ 1024",
                                    "__FLT_MIN_10_EXP__ (-37)",
                                    "__DBL_MIN_10_EXP__ (-307)",
                                    "__FLT_MAX_10_EXP__ 38",
                                    "__DBL_MAX_10_EXP__ 308",
                                    "__FLT_MIN__ 0x1p-126F",
                                    "__DBL_MIN__ 0x1p-1022",
                                    "__FLT_MAX__ 0x1.fffffep127F",
                                    "__DBL_MAX__ 0x1.fffffffffffffp1023",
                                    "__FLT_EPSILON__ 0x1p-23F",
                                    "__DBL_EPSILON__ 0x1p-52",
                                    "__FLT_TRUE_MIN__ 0x1p-149F",
                                    "__DBL_TRUE_MIN__ 0x1p-1074",
                                    "__FLT_DECIMAL_DIG__ 9",
                                    "__DBL_DECIMAL_DIG__ 17",
                                    "__FLT_EVAL_METHOD__ 0",
                                    "__FLT_NORM_MAX__ __FLT_MAX__",
                                    "__FLT_HAS_DENORM__ 1",
                                    "__DBL_NORM_MAX__ __DBL_MAX__",
                                    "__DBL_HAS_DENORM__ 1",
                                    "__LDBL_NORM_MAX__ __LDBL_MAX__",
                                    "__LDBL_HAS_DENORM__ 1",
                                    "__LDBL_DENORM_MIN__ __LDBL_TRUE_MIN__",
                                    "__LDBL_HAS_INFINITY__ 1",
                                    "__LDBL_HAS_QUIET_NAN__ 1",
                                    /* Storage formats, not the Annex F execution contract. */
                                    "__FLT_IS_IEC_60559__ 1",
                                    "__DBL_IS_IEC_60559__ 1",
                                    "__LDBL_IS_IEC_60559__ 1",
                                    "__SIZEOF_FLOAT__ 4",
                                    "__SIZEOF_DOUBLE__ 8",
                                    "__INT8_TYPE__ signed char",
                                    "__UINT8_TYPE__ unsigned char",
                                    "__INT16_TYPE__ short",
                                    "__UINT16_TYPE__ unsigned short",
                                    "__INT32_TYPE__ int",
                                    "__UINT32_TYPE__ unsigned int",
                                    "__INT32_MAX__ 2147483647",
                                    "__UINT32_MAX__ 4294967295U",
#if defined(__ELF__) || defined(AIR_C23_TARGET_X86_64_LINUX_ELF)
                                    "__ELF__ 1",
#endif

                                    "__WINT_TYPE__ unsigned int",
                                    "__CHAR16_TYPE__ unsigned short",
                                    "__CHAR32_TYPE__ unsigned int",
#if defined(__linux__) || defined(AIR_C23_TARGET_X86_64_LINUX_ELF)
                                    "__linux__ 1",
                                    "__linux 1",
                                    "__unix__ 1",
                                    "__unix 1",
#endif
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
                                    "__BYTE_ORDER__ __ORDER_LITTLE_ENDIAN__",
#endif
                                    NULL};
  for (size_t i = 0; pre[i]; ++i)
    from_string(p, pre[i]);
  static const char *const ldbl[][2]={
    {"__LDBL_MANT_DIG__ 64","__LDBL_MANT_DIG__ 53"},
    {"__LDBL_DIG__ 18","__LDBL_DIG__ 15"},
    {"__LDBL_MIN_EXP__ (-16381)","__LDBL_MIN_EXP__ (-1021)"},
    {"__LDBL_MAX_EXP__ 16384","__LDBL_MAX_EXP__ 1024"},
    {"__LDBL_MIN_10_EXP__ (-4931)","__LDBL_MIN_10_EXP__ (-307)"},
    {"__LDBL_MAX_10_EXP__ 4932","__LDBL_MAX_10_EXP__ 308"},
    {"__LDBL_MIN__ 0x1p-16382L","__LDBL_MIN__ 0x1p-1022L"},
    {"__LDBL_MAX__ 0xf.fffffffffffffffp16380L","__LDBL_MAX__ 0x1.fffffffffffffp1023L"},
    {"__LDBL_EPSILON__ 0x1p-63L","__LDBL_EPSILON__ 0x1p-52L"},
    {"__LDBL_TRUE_MIN__ 0x1p-16445L","__LDBL_TRUE_MIN__ 0x1p-1074L"},
    {"__LDBL_DECIMAL_DIG__ 21","__LDBL_DECIMAL_DIG__ 17"},
    {"__DECIMAL_DIG__ 21","__DECIMAL_DIG__ 17"},
  };
  for(size_t j=0;j<sizeof ldbl/sizeof *ldbl;j++)
    from_string(p,ldbl[j][options->long_double_64]);
  if(options->long_double_64)from_string(p,"__LONG_DOUBLE_64__ 1");
  from_string(p,options->long_double_64?"__SIZEOF_LONG_DOUBLE__ 8":
                options->assembler_i386?"__SIZEOF_LONG_DOUBLE__ 12":"__SIZEOF_LONG_DOUBLE__ 16");
  if(options->assembler_i386){
    static const char *const ilp32[]={
      "__i386__ 1","__i386 1","__ILP32__ 1","_ILP32 1",
      "__SIZEOF_POINTER__ 4","__SIZEOF_LONG__ 4","__LONG_WIDTH__ 32",
      "__LONG_MAX__ 2147483647L","__SIZE_MAX__ 4294967295U",
      "__INT64_TYPE__ long long int","__UINT64_TYPE__ long long unsigned int",
      "__INT64_MAX__ 9223372036854775807LL","__UINT64_MAX__ 18446744073709551615ULL",
      "__INT_FAST64_TYPE__ __INT64_TYPE__","__UINT_FAST64_TYPE__ __UINT64_TYPE__",
      "__INTMAX_TYPE__ long long int","__UINTMAX_TYPE__ long long unsigned int",
      "__INTPTR_TYPE__ int","__UINTPTR_TYPE__ unsigned int",
      "__PTRDIFF_TYPE__ int","__PTRDIFF_MAX__ 2147483647","__PTRDIFF_WIDTH__ 32",
      "__SIZE_TYPE__ unsigned int","__SIZE_WIDTH__ 32","__SIZEOF_SIZE_T__ 4",
      "__SIZEOF_PTRDIFF_T__ 4","__INTPTR_WIDTH__ 32",
      "__INTPTR_MAX__ 2147483647","__UINTPTR_MAX__ 4294967295U",
      "__FLT_EVAL_METHOD__ 2",NULL};
    for(size_t j=0;ilp32[j];j++)from_string(p,ilp32[j]);
    if(options->gnu)from_string(p,"i386 1");
    if(options->assembler_tune_i386)from_string(p,"__tune_i386__ 1");
  }else{
    if(options->target==FE_TARGET_AARCH64){
      /* Cross-target AArch64 Linux LP64 ELF predefines; keep x86-64 and SSE
         macros absent so target headers select AArch64 paths. */
      static const char *const aarch64_abi[]={
        "__aarch64__ 1",
        "__AARCH64EL__ 1",
        "__ARM_64BIT_STATE 1",
        "__ARM_ARCH 8",
        "__ARM_ARCH_ISA_A64 1",
        "__ARM_PCS_AAPCS64 1",
        "__LP64__ 1",
        "_LP64 1",
        "__SIZEOF_POINTER__ 8",
        "__SIZEOF_INT128__ 16",
        "__SIZEOF_LONG__ 8",
        "__LONG_WIDTH__ 64",
        "__LONG_MAX__ 9223372036854775807L",
        "__INT64_TYPE__ long int",
        "__UINT64_TYPE__ long unsigned int",
        "__INT64_MAX__ 9223372036854775807L",
        "__UINT64_MAX__ 18446744073709551615UL",
        "__INT_FAST64_TYPE__ __INT64_TYPE__",
        "__UINT_FAST64_TYPE__ __UINT64_TYPE__",
        "__INTPTR_MAX__ __INT64_MAX__",
        "__UINTPTR_MAX__ __UINT64_MAX__",
        "__PTRDIFF_TYPE__ long int",
        "__SIZE_TYPE__ long unsigned int",
        "__INTPTR_TYPE__ long int",
        "__UINTPTR_TYPE__ long unsigned int",
        "__INTMAX_TYPE__ long int",
        "__UINTMAX_TYPE__ long unsigned int",
        "__SIZE_MAX__ 18446744073709551615UL",
        "__PTRDIFF_MAX__ 9223372036854775807L",
        NULL};
      for(size_t j=0;aarch64_abi[j];j++)from_string(p,aarch64_abi[j]);
    }else if(options->target==FE_TARGET_RV64){
      /* Cross-target RV64GC Linux LP64D ELF predefines; keep x86-64, SSE,
         and AArch64 macros absent so glibc/target headers select RV64 LP64D. */
      static const char *const rv64_abi[]={
        "__riscv 1",
        "__riscv_xlen 64",
        "__riscv_flen 64",
        "__riscv_float_abi_double 1",
        "__riscv_cmodel_medany 1",
        "__riscv_arch_test 1",
        "__riscv_i 2001000",
        "__riscv_m 2000000",
        "__riscv_mul 1",
        "__riscv_div 1",
        "__riscv_muldiv 1",
        "__riscv_a 2001000",
        "__riscv_atomic 1",
        "__riscv_f 2002000",
        "__riscv_fdiv 1",
        "__riscv_fsqrt 1",
        "__riscv_d 2002000",
        "__riscv_c 2000000",
        "__riscv_compressed 1",
        "__LP64__ 1",
        "_LP64 1",
        "__SIZEOF_POINTER__ 8",
        "__SIZEOF_INT128__ 16",
        "__SIZEOF_LONG__ 8",
        "__LONG_WIDTH__ 64",
        "__LONG_MAX__ 9223372036854775807L",
        "__INT64_TYPE__ long int",
        "__UINT64_TYPE__ long unsigned int",
        "__INT64_MAX__ 9223372036854775807L",
        "__UINT64_MAX__ 18446744073709551615UL",
        "__INT_FAST64_TYPE__ __INT64_TYPE__",
        "__UINT_FAST64_TYPE__ __UINT64_TYPE__",
        "__INTPTR_MAX__ __INT64_MAX__",
        "__UINTPTR_MAX__ __UINT64_MAX__",
        "__PTRDIFF_TYPE__ long int",
        "__SIZE_TYPE__ long unsigned int",
        "__INTPTR_TYPE__ long int",
        "__UINTPTR_TYPE__ long unsigned int",
        "__INTMAX_TYPE__ long int",
        "__UINTMAX_TYPE__ long unsigned int",
        "__SIZE_MAX__ 18446744073709551615UL",
        "__PTRDIFF_MAX__ 9223372036854775807L",
        NULL};
      for(size_t j=0;rv64_abi[j];j++)from_string(p,rv64_abi[j]);
    }else if(options->target==FE_TARGET_S390X){
      /* Linux s390x ELF is big-endian LP64. */
      static const char *const s390x_abi[]={
        "__s390x__ 1",
        "__s390__ 1",
        "__BIG_ENDIAN__ 1",
        "__BYTE_ORDER__ 4321",
        "__LP64__ 1",
        "_LP64 1",
        "__SIZEOF_POINTER__ 8",
        "__SIZEOF_INT128__ 16",
        "__SIZEOF_LONG__ 8",
        "__LONG_WIDTH__ 64",
        "__LONG_MAX__ 9223372036854775807L",
        "__INT64_TYPE__ long int",
        "__UINT64_TYPE__ long unsigned int",
        "__INT64_MAX__ 9223372036854775807L",
        "__UINT64_MAX__ 18446744073709551615UL",
        "__PTRDIFF_TYPE__ long int",
        "__SIZE_TYPE__ long unsigned int",
        "__INTPTR_TYPE__ long int",
        "__UINTPTR_TYPE__ long unsigned int",
        "__INTMAX_TYPE__ long int",
        "__UINTMAX_TYPE__ long unsigned int",
        "__SIZE_MAX__ 18446744073709551615UL",
        "__PTRDIFF_MAX__ 9223372036854775807L",
        NULL};
      for(size_t j=0;s390x_abi[j];j++)from_string(p,s390x_abi[j]);
    }else if(options->target==FE_TARGET_E2K){
      /* Elbrus E2K Linux is little-endian LP64 with native windowed ABI. */
      static const char *const e2k_abi[]={
        "__e2k__ 1",
        "__elbrus__ 1",
        "__LITTLE_ENDIAN__ 1",
        "__BYTE_ORDER__ 1234",
        "__LP64__ 1",
        "_LP64 1",
        "__SIZEOF_POINTER__ 8",
        "__SIZEOF_LONG__ 8",
        "__LONG_WIDTH__ 64",
        "__LONG_MAX__ 9223372036854775807L",
        "__INT64_TYPE__ long int",
        "__UINT64_TYPE__ long unsigned int",
        "__INT64_MAX__ 9223372036854775807L",
        "__UINT64_MAX__ 18446744073709551615UL",
        "__PTRDIFF_TYPE__ long int",
        "__SIZE_TYPE__ long unsigned int",
        "__INTPTR_TYPE__ long int",
        "__UINTPTR_TYPE__ long unsigned int",
        "__INTMAX_TYPE__ long int",
        "__UINTMAX_TYPE__ long unsigned int",
        "__SIZE_MAX__ 18446744073709551615UL",
        "__PTRDIFF_MAX__ 9223372036854775807L",
        NULL};
      for(size_t j=0;e2k_abi[j];j++)from_string(p,e2k_abi[j]);
    }else if(options->target==FE_TARGET_AIRBC){
      /* Portable 64-bit AIR bytecode target. */
      static const char *const airbc_abi[]={
        "__AIRBC__ 1",
        "__LP64__ 1",
        "_LP64 1",
        "__SIZEOF_POINTER__ 8",
        "__SIZEOF_LONG__ 8",
        "__LONG_WIDTH__ 64",
        "__LONG_MAX__ 9223372036854775807L",
        "__INT64_TYPE__ long int",
        "__UINT64_TYPE__ long unsigned int",
        "__INT64_MAX__ 9223372036854775807L",
        "__UINT64_MAX__ 18446744073709551615UL",
        "__PTRDIFF_TYPE__ long int",
        "__SIZE_TYPE__ long unsigned int",
        "__INTPTR_TYPE__ long int",
        "__UINTPTR_TYPE__ long unsigned int",
        "__INTMAX_TYPE__ long int",
        "__UINTMAX_TYPE__ long unsigned int",
        "__SIZE_MAX__ 18446744073709551615UL",
        "__PTRDIFF_MAX__ 9223372036854775807L",
        NULL};
      for(size_t j=0;airbc_abi[j];j++)from_string(p,airbc_abi[j]);
    }else if(options->target==FE_TARGET_WASM32){
      /* WASI WebAssembly 32-bit ILP32 target. */
      static const char *const wasm32_abi[]={
        "__wasm__ 1",
        "__wasm32__ 1",
        "__wasi__ 1",
        "__LITTLE_ENDIAN__ 1",
        "__BYTE_ORDER__ 1234",
        "__ILP32__ 1",
        "_ILP32 1",
        "__SIZEOF_POINTER__ 4",
        "__SIZEOF_LONG__ 4",
        "__LONG_WIDTH__ 32",
        "__LONG_MAX__ 2147483647L",
        "__SIZE_MAX__ 4294967295U",
        "__INT64_TYPE__ long long int",
        "__UINT64_TYPE__ long long unsigned int",
        "__PTRDIFF_TYPE__ int",
        "__SIZE_TYPE__ unsigned int",
        "__INTPTR_TYPE__ int",
        "__UINTPTR_TYPE__ unsigned int",
        "__INTMAX_TYPE__ long long int",
        "__UINTMAX_TYPE__ long long unsigned int",
        NULL};
      for(size_t j=0;wasm32_abi[j];j++)from_string(p,wasm32_abi[j]);
    }else if(options->target==FE_TARGET_WASM64){
      /* WASI WebAssembly 64-bit LP64 target (Memory64). */
      static const char *const wasm64_abi[]={
        "__wasm__ 1",
        "__wasm64__ 1",
        "__wasi__ 1",
        "__LITTLE_ENDIAN__ 1",
        "__BYTE_ORDER__ 1234",
        "__LP64__ 1",
        "_LP64 1",
        "__SIZEOF_POINTER__ 8",
        "__SIZEOF_LONG__ 8",
        "__LONG_WIDTH__ 64",
        "__LONG_MAX__ 9223372036854775807L",
        "__INT64_TYPE__ long int",
        "__UINT64_TYPE__ long unsigned int",
        "__INT64_MAX__ 9223372036854775807L",
        "__UINT64_MAX__ 18446744073709551615UL",
        "__PTRDIFF_TYPE__ long int",
        "__SIZE_TYPE__ long unsigned int",
        "__INTPTR_TYPE__ long int",
        "__UINTPTR_TYPE__ long unsigned int",
        "__INTMAX_TYPE__ long int",
        "__UINTMAX_TYPE__ long unsigned int",
        "__SIZE_MAX__ 18446744073709551615UL",
        "__PTRDIFF_MAX__ 9223372036854775807L",
        NULL};
      for(size_t j=0;wasm64_abi[j];j++)from_string(p,wasm64_abi[j]);
    }else{
      static const char *const native_abi[]={
#if defined(__x86_64__) || defined(AIR_C23_TARGET_X86_64_LINUX_ELF)
                                      "__x86_64__ 1",
                                      "__amd64__ 1",
                                      "__x86_64 1",
                                      "__amd64 1",
                                      "__GCC_ASM_FLAG_OUTPUTS__ 1",
                                      "__SEG_FS 1", "__SEG_GS 1",
#elif defined(__aarch64__)
                                      "__aarch64__ 1",
#endif
#if defined(__LP64__) || defined(AIR_C23_TARGET_X86_64_LINUX_ELF)
                                      "__LP64__ 1",
                                      "_LP64 1",
                                      "__SIZEOF_POINTER__ 8",
                                      "__SIZEOF_INT128__ 16",
                                      "__SIZEOF_LONG__ 8",
                                      "__SIZEOF_SIZE_T__ 8",
                                      "__SIZE_WIDTH__ 64",
                                      "__SIZEOF_PTRDIFF_T__ 8",
                                      "__PTRDIFF_WIDTH__ 64",
                                      "__INTPTR_WIDTH__ 64",
                                      "__INTMAX_WIDTH__ 64",
                                      "__BIGGEST_ALIGNMENT__ 16",
                                      "__FINITE_MATH_ONLY__ 0",
                                      "__FLOAT_WORD_ORDER__ __ORDER_LITTLE_ENDIAN__",
                                      "__LONG_WIDTH__ 64",
                                      "__LONG_MAX__ 9223372036854775807L",
                                      "__INT64_TYPE__ long int",
                                      "__UINT64_TYPE__ long unsigned int",
                                      "__INT64_MAX__ 9223372036854775807L",
                                      "__UINT64_MAX__ 18446744073709551615UL",
                                      "__INT_FAST64_TYPE__ __INT64_TYPE__",
                                      "__UINT_FAST64_TYPE__ __UINT64_TYPE__",
                                      "__INTPTR_MAX__ __INT64_MAX__",
                                      "__UINTPTR_MAX__ __UINT64_MAX__",
                                      "__PTRDIFF_TYPE__ long int",
                                      "__SIZE_TYPE__ long unsigned int",
                                      "__INTPTR_TYPE__ long int",
                                      "__UINTPTR_TYPE__ long unsigned int",
                                      "__INTMAX_TYPE__ long int",
                                      "__UINTMAX_TYPE__ long unsigned int",
                                      "__SIZE_MAX__ 18446744073709551615UL",
                                      "__PTRDIFF_MAX__ 9223372036854775807L",
#endif
        NULL};
      for(size_t j=0;native_abi[j];j++)from_string(p,native_abi[j]);
    }
#if (defined(__x86_64__) && defined(__LP64__)) || defined(AIR_C23_TARGET_X86_64_LINUX_ELF)
    /* GCC-compatible x86-64 LP64 stdint implementation types. */
    static const char *const native_int_subtypes[]={
      "__INT8_MAX__ 127",
      "__UINT8_MAX__ 255",
      "__INT16_MAX__ 32767",
      "__UINT16_MAX__ 65535",
      "__INT_LEAST8_TYPE__ __INT8_TYPE__",
      "__INT_LEAST8_MAX__ __INT8_MAX__",
      "__UINT_LEAST8_TYPE__ __UINT8_TYPE__",
      "__UINT_LEAST8_MAX__ __UINT8_MAX__",
      "__INT_LEAST8_WIDTH__ 8",
      "__INT_LEAST16_TYPE__ __INT16_TYPE__",
      "__INT_LEAST16_MAX__ __INT16_MAX__",
      "__UINT_LEAST16_TYPE__ __UINT16_TYPE__",
      "__UINT_LEAST16_MAX__ __UINT16_MAX__",
      "__INT_LEAST16_WIDTH__ 16",
      "__INT_LEAST32_TYPE__ __INT32_TYPE__",
      "__INT_LEAST32_MAX__ __INT32_MAX__",
      "__UINT_LEAST32_TYPE__ __UINT32_TYPE__",
      "__UINT_LEAST32_MAX__ __UINT32_MAX__",
      "__INT_LEAST32_WIDTH__ 32",
      "__INT_LEAST64_TYPE__ __INT64_TYPE__",
      "__INT_LEAST64_MAX__ __INT64_MAX__",
      "__UINT_LEAST64_TYPE__ __UINT64_TYPE__",
      "__UINT_LEAST64_MAX__ __UINT64_MAX__",
      "__INT_LEAST64_WIDTH__ 64",
      "__INT_FAST8_TYPE__ __INT8_TYPE__",
      "__INT_FAST8_MAX__ __INT8_MAX__",
      "__UINT_FAST8_TYPE__ __UINT8_TYPE__",
      "__UINT_FAST8_MAX__ __UINT8_MAX__",
      "__INT_FAST8_WIDTH__ 8",
      "__INT_FAST16_TYPE__ __INT64_TYPE__",
      "__INT_FAST16_MAX__ __INT64_MAX__",
      "__UINT_FAST16_TYPE__ __UINT64_TYPE__",
      "__UINT_FAST16_MAX__ __UINT64_MAX__",
      "__INT_FAST16_WIDTH__ 64",
      "__INT_FAST32_TYPE__ __INT64_TYPE__",
      "__INT_FAST32_MAX__ __INT64_MAX__",
      "__UINT_FAST32_TYPE__ __UINT64_TYPE__",
      "__UINT_FAST32_MAX__ __UINT64_MAX__",
      "__INT_FAST32_WIDTH__ 64",
      "__INT_FAST64_MAX__ __INT64_MAX__",
      "__UINT_FAST64_MAX__ __UINT64_MAX__",
      "__INT_FAST64_WIDTH__ 64",
      NULL};
    for(size_t j=0;native_int_subtypes[j];j++)from_string(p,native_int_subtypes[j]);
#endif
  }
  if (options->c23) {
    from_string(p, "__STDC_VERSION__ 202311L");
    from_string(p, "__CHAR8_TYPE__ unsigned char");
    from_string(p, "__STDC_UTF_16__ 1");
    from_string(p, "__STDC_UTF_32__ 1");
  }
  from_string(p, options->hosted ? "__STDC_HOSTED__ 1" : "__STDC_HOSTED__ 0");
  if (!options->gnu)
    from_string(p, "__STRICT_ANSI__ 1");
  /* Provide a baseline __GNUC__ identity unless explicitly disabled with
     -fgnuc-version=0. Without __GNUC__, glibc's <sys/cdefs.h> defines
     __attribute__(xyz) away to nothing, breaking packed/aligned/cleanup
     declarations after standard headers. GNU 4.2.1 (Clang's compatibility profile) exposes visibility
     attributes, quiet floating comparison builtins and the fixed-width
     signbit spellings, and permits glibc's wide vector storage declarations.
     Do not claim later GCC's additional builtins. */
  unsigned gnuc_major = options->gnuc_custom ? options->gnuc_version[0] : 4;
  unsigned gnuc_minor = options->gnuc_custom ? options->gnuc_version[1] : 2;
  unsigned gnuc_patch = options->gnuc_custom ? options->gnuc_version[2] : 1;
  /* GNU-compatible headers and CPython concatenate this compiler identity. */
  from_string(p, "__VERSION__ \"AIRcc 0.2\"");
  if (gnuc_major) {
    char buf[48];
    snprintf(buf, sizeof buf, "__GNUC__ %u", gnuc_major);
    from_string(p, buf);
    snprintf(buf, sizeof buf, "__GNUC_MINOR__ %u", gnuc_minor);
    from_string(p, buf);
    snprintf(buf, sizeof buf, "__GNUC_PATCHLEVEL__ %u", gnuc_patch);
    from_string(p, buf);
  }
#if defined(__x86_64__) || defined(AIR_C23_TARGET_X86_64_LINUX_ELF)
  if (!options->no_sse&&!options->assembler_i386&&options->target==FE_TARGET_X86_64) {
    from_string(p, "__SSE__ 1");
    if (!options->no_sse2) from_string(p, "__SSE2__ 1");
#define FE_X86_FEATURE(key, spelling, parent) if(options->x64_subfeatures&(1u<<FE_XF_##key)) from_string(p,"__" #key "__ 1");
#include "../x86_extra_features.def"
#undef FE_X86_FEATURE

    /* A -march macro is only advertised while the matching permission bit
       is still enabled; a later -mno-fma/-mno-bmi/-mno-bmi2 wins. */
    if (options->march_fma && (options->x64_isa & FE_X64_FMA))
      from_string(p, "__FMA__ 1");
    if (options->march_bmi && (options->x64_isa & FE_X64_BMI))
      from_string(p, "__BMI__ 1");
    if (options->march_bmi2 && (options->x64_isa & FE_X64_BMI2))
      from_string(p, "__BMI2__ 1");

  }
#endif
  if (options->short_wchar) {
    from_string(p, "__WCHAR_TYPE__ unsigned short");
    from_string(p, "__WCHAR_WIDTH__ 16");
    from_string(p, "__WCHAR_MAX__ 65535");
    from_string(p, "__WCHAR_MIN__ 0");
    from_string(p, "__WCHAR_UNSIGNED__ 1");
    from_string(p, "__SIZEOF_WCHAR_T__ 2");
  } else if (options->target == FE_TARGET_AARCH64) {
    from_string(p, "__WCHAR_TYPE__ unsigned int");
    from_string(p, "__WCHAR_WIDTH__ 32");
    from_string(p, "__WCHAR_MAX__ 4294967295U");
    from_string(p, "__WCHAR_MIN__ 0U");
    from_string(p, "__WCHAR_UNSIGNED__ 1");
    from_string(p, "__SIZEOF_WCHAR_T__ 4");
  } else {
    from_string(p, "__WCHAR_TYPE__ int");
    from_string(p, "__WCHAR_WIDTH__ 32");
    from_string(p, "__WCHAR_MAX__ 2147483647");
    from_string(p, "__WCHAR_MIN__ (-__WCHAR_MAX__ - 1)");
    from_string(p, "__SIZEOF_WCHAR_T__ 4");
  }
  from_string(p, "__DATE__");
  from_string(p, "__TIME__");
  p->date_macro = find_macro(p, "__DATE__");
  p->time_macro = find_macro(p, "__TIME__");
  from_string(p, "__TIMESTAMP__");
  p->timestamp_macro = find_macro(p, "__TIMESTAMP__");
  p->x64_xf=options->x64_subfeatures;set_x64_isa(p,options->x64_isa);
  /* Target predefines come before the user's interleaved -D/-U list. */
  for (size_t pass = 0; pass < 2; ++pass) {
    Strs *ops = pass ? &options->cli_macros : &options->defines;
    for (size_t i = 0; i < ops->len; ++i) {
      bool undef = pass && ops->data[i++][0] == 'U';
      const char *s = ops->data[i];
      if (!strncmp(s, "defined", 7) && (s[7] == '(' || s[7] == '=' || s[7] == 0)) {
        fe_semantic_error((SrcLoc){"<command-line>", 1, 1}, "'defined' cannot be used as a macro name");
        continue;
      }
      if (undef) {
        remove_macro(p, s);
      } else {
        const char *eq = strchr(s, '=');
        from_string(p, eq ? join(join(fe_spell_save(s, (size_t)(eq-s)), " "), eq+1)
                          : join(s, " 1"));
      }
    }
  }
  for (size_t i = 0; i < options->forced_includes.len; ++i) {
    const char *s = options->forced_includes.data[i];
    int found = s[0] == '/' ? INCLUDE_NO_ORIGIN : INCLUDE_SOURCE_DIR;
    FileKey fk = {0};
    int open_fd = -1;
    int64_t size_hint = -1;
    const char *f = file_exists(s) ? s : NULL;
    if (!f) resolve(p, path, s, false, false, INCLUDE_NO_ORIGIN, &found, &f,
                    &fk, &open_fd, &size_hint);
    if (!f)
      fe_error((SrcLoc){path, 1, 1}, "cannot find forced include %s", s);
    process(p, f, NULL, found, &out, false, false,
            fk.valid ? &fk : NULL, open_fd, size_hint);
  }
  if(options->pch_save) {
    pch_create(p,path,&out);
  } else {
    if(options->pch_load)pch_load(p,&out);
    process(p, path, input, INCLUDE_NO_ORIGIN, &out, true, false, NULL, -1, -1);
  }
  free(p->once.keys);
  free(p->once.used);
  free(p->dep_set.keys);
  free(p->dep_set.hashes);
  inc_cache_free(&p->inc_cache);
#if !defined(_WIN32) && !defined(__wasi__)
  dir_cache_free(&p->dir_cache);
#endif
  while (p->free_blocks) {
    TokenBlock *next = p->free_blocks->next;
    free(p->free_blocks);
    p->free_blocks = next;
  }
  /* Only PToken records reference the hide sets; output and macro
   * replacement lists retain plain Tok records. */
  while (p->hidden_blocks) {
    HiddenBlock *previous = p->hidden_blocks->previous;
    free(p->hidden_blocks);
    p->hidden_blocks = previous;
  }
  if (p->bad_quote) exit(1);
  dump_state = options->dump_macros ? p : NULL;
  if (!options->dump_macros) {
    free(p->macros);p->macros=NULL;p->macro_cap=0;
    free_macro_blocks(p);
  }
  SrcLoc eof = out.len ? out.data[out.len - 1].loc : (SrcLoc){path, 1, 1};
  fe_push(&out, (Tok){.kind=T_EOF,.text="",.loc=eof});
  free(p->predefined_line.data);
  p->predefined_line = (Tokens){0};
  if(!options->dump_macros)free(p);
  return out;
}
