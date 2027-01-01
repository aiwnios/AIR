#ifndef AIR_CLEAN_C_FRONTEND_H
#  define AIR_CLEAN_C_FRONTEND_H

/* Reserved x86-native runtime helper for direct/indirect clear-cache calls. */
#  define CIR_X64_CLEAR_CACHE "__air_c23_clear_cache_x64"

#  include <stdbool.h>
#  include <stddef.h>
#  include <stdint.h>
#  include <stdio.h>
#  include <string.h>

/* Original source infrastructure; tokens own immutable, NUL-terminated spelling. */
#  include "air/token.h"
typedef AirSourceLoc SrcLoc;
enum {
  FE_X64_CRC32 = 1, FE_X64_BMI = 2, FE_X64_BMI2 = 4, FE_X64_FMA = 8,
  FE_X64_AES = 16, FE_X64_PCLMUL = 32
};
enum { FE_XF_SSE2,
#define FE_X86_FEATURE(key, name, parent) FE_XF_##key,
#include "../x86_extra_features.def"
#undef FE_X86_FEATURE
  FE_XF_COUNT
};
_Static_assert(FE_XF_COUNT<32,"x86 frontend feature mask width");
static inline unsigned xf_parent(unsigned i){
  static const unsigned parents[FE_XF_COUNT]={0,
#define FE_X86_FEATURE(key, name, parent) FE_XF_##parent,
#include "../x86_extra_features.def"
#undef FE_X86_FEATURE
  };
  return parents[i];
}
static inline uint32_t xf_set(uint32_t m,unsigned bit,bool on){
  if(on){while(bit){m|=1u<<bit;bit=xf_parent(bit);}return m|1u;}
  m&=~(1u<<bit);
  for(unsigned i=1;i<FE_XF_COUNT;i++)if(!(m&(1u<<xf_parent(i))))m&=~(1u<<i);
  return m;
}
static inline int fe_xf_index(const char *s,size_t len) {
  if(len==4&&!memcmp(s,"sse2",4))return FE_XF_SSE2;
#define FE_X86_FEATURE(key, name, parent) if(len==sizeof(name)-1&&!memcmp(s,name,len))return FE_XF_##key;
#include "../x86_extra_features.def"
#undef FE_X86_FEATURE
  return -1;
}
typedef AirTokenKind TokenKind;
/* C frontend names for the shared token kinds. */
enum {
  T_EOF = AIR_TOKEN_EOF, T_IDENT = AIR_TOKEN_IDENT, T_NUMBER = AIR_TOKEN_NUMBER,
  T_STRING = AIR_TOKEN_STRING, T_CHARACTER = AIR_TOKEN_CHARACTER,
  T_PUNCT = AIR_TOKEN_PUNCT, T_NL = AIR_TOKEN_NL, T_HEADER = AIR_TOKEN_HEADER,
  T_COMMENT = AIR_TOKEN_COMMENT, T_PRAGMA = AIR_TOKEN_PRAGMA,
  T_X64_TARGET_PRAGMA = AIR_TOKEN_X64_TARGET_PRAGMA, T_ERR = AIR_TOKEN_ERR,
  T_OTHER = AIR_TOKEN_OTHER
};
typedef AirToken Tok;
/* Preserve full-width source ranges without burdening every token with
 * two extra words. Aux records contain the displaced hash/pragma payload
 * and the exact expansion coordinates. Indices survive table growth. */
enum { FE_EXP_NONE, FE_EXP_SAME, FE_EXP_AUX };
typedef struct { uint32_t payload; unsigned line,column; } FeTokenExpansion;
extern FeTokenExpansion *fe_token_expansions;
uint32_t fe_token_expansion_intern(uint32_t payload,unsigned line,unsigned column);
size_t fe_token_expansion_count(void);
static inline uint32_t fe_token_hash(const Tok *t) {
  return t->expansion_kind==FE_EXP_AUX ? fe_token_expansions[t->hash].payload : t->hash;
}
static inline unsigned fe_token_expansion_line(const Tok *t) {
  return t->expansion_kind==FE_EXP_AUX ? fe_token_expansions[t->hash].line :
         t->expansion_kind==FE_EXP_SAME ? t->loc.line : 0;
}
static inline unsigned fe_token_expansion_column(const Tok *t) {
  return t->expansion_kind==FE_EXP_AUX ? fe_token_expansions[t->hash].column :
         t->expansion_kind==FE_EXP_SAME ? t->loc.column : 0;
}
static inline void fe_token_set_expansion(Tok *t,unsigned line,unsigned column) {
  uint32_t payload=fe_token_hash(t);
  if (!line&&!column) { t->hash=payload;t->expansion_kind=FE_EXP_NONE;return; }
  if (line==t->loc.line&&column==t->loc.column) {
    t->hash=payload;t->expansion_kind=FE_EXP_SAME;return;
  }
  if (t->expansion_kind==FE_EXP_AUX &&
      fe_token_expansions[t->hash].line==line &&
      fe_token_expansions[t->hash].column==column) return;
  t->hash=fe_token_expansion_intern(payload,line,column);
  t->expansion_kind=FE_EXP_AUX;
}
static inline void fe_token_set_hash(Tok *t,uint32_t payload) {
  if (t->expansion_kind==FE_EXP_AUX) {
    FeTokenExpansion e=fe_token_expansions[t->hash];
    if(e.payload!=payload)t->hash=fe_token_expansion_intern(payload,e.line,e.column);
  } else t->hash=payload;
}
static inline void fe_token_relocate(Tok *t,SrcLoc loc) {
  if(t->expansion_kind==FE_EXP_SAME &&
     (loc.line!=t->loc.line||loc.column!=t->loc.column)){
    unsigned line=t->loc.line,column=t->loc.column;
    t->loc=loc;fe_token_set_expansion(t,line,column);
  } else t->loc=loc;
}
typedef struct {
  Tok *data;
  size_t len, cap;
} Tokens;
/* Semantic UTF-8 name may differ from its source spelling (a UCN). */
static inline const char *fe_spelling(Tok t) {
  return t.has_spelling ? t.text+strlen(t.text)+1 : t.text;
}
typedef struct {
  const char **data;
  size_t len, cap;
} Strs;
typedef enum {
  FE_TARGET_X86_64 = 0, FE_TARGET_AARCH64 = 1, FE_TARGET_RV64 = 2,
  FE_TARGET_S390X = 3, FE_TARGET_E2K = 4, FE_TARGET_AIRBC = 5,
  FE_TARGET_WASM32 = 6, FE_TARGET_WASM64 = 7
} FeTarget;
/* Optional, sparse source-structure observer. It owns no parser state and is
   never used by normal compilation. Ranges index the preprocessed token vector. */
typedef enum {
  FE_PARSE_DECL, FE_PARSE_STMT, FE_PARSE_BLOCK, FE_PARSE_CONTROL_BODY,
  FE_PARSE_RECORD, FE_PARSE_ENUM, FE_PARSE_INITIALIZER, FE_PARSE_LABEL,
  FE_PARSE_CASE, FE_PARSE_DO_TAIL, FE_PARSE_FILE_DECL, FE_PARSE_DECL_POINTER
} FeParseRegionKind;
struct Stmt;
typedef void(*FeParseObserve)(void *ctx, FeParseRegionKind kind,
    size_t first, size_t end, const struct Stmt *stmt);
typedef struct {
  /* Pack boolean switches together in a single bitfield word and keep small
     tristate/severity knobs as signed bytes so hot option checks stay dense. */
  uint64_t
  c23 : 1, c2y : 1, gnu : 1, assembler_cpp : 1, quiet : 1,
      no_builtin_alloca : 1,
      werror : 1, hosted : 1, plain_char_unsigned : 1, short_wchar : 1,
      short_enums : 1,
      dump_macros : 1, no_sse : 1, no_sse2 : 1, keep_comments : 1,
      auto_var_zero : 1,
      strict_flex_arrays : 1, assembler_i386 : 1, assembler_tune_i386 : 1,
      unsigned_bitfields : 1, emit_pragmas : 1, parse_target_pragmas : 1,
      reject_fp_env_pragmas : 1, march_avx : 1, march_avx2 : 1, march_fma : 1,
      march_bmi : 1, march_bmi2 : 1, march_avx512 : 1,
      llvm_inline_policies : 1, /* AIR LLVM preserves source function-suffix attrs */
  fp_contract : 1, /* native single-expression contraction opt-in */
  x64_no_avx : 1, /* prohibit descending to any AVX-state target option */
  no_math_errno : 1, /* never implies permission to contract ordinary FP */
  posit_types : 1, /* native C23 source types with a private by-value ABI */
  holyc : 1, /* -std=holyc dialect mode; defaults to aiwnios-sysv on x86-64 */
  jit : 1, /* --jit execution intent passed through driver/frontend */
  long_double_64 : 1, /* AMD64 SysV binary64 long double ABI */
  x64_default_ms_abi : 1, /* C declarators only, not the ELF/runtime ABI. */
  warn_undef : 1, error_date_time : 1, pedantic_errors : 1, warn_pedantic : 1,
      warn_missing_declarations : 1, warn_missing_prototypes : 1, warn_vla : 1,
      no_attributes : 1, warn_strict_prototypes : 1, wall : 1, wextra : 1,
      preprocessed_linemarkers : 1, no_warn_overflow : 1,
      no_warn_switch_range : 1,
      no_warn_varargs : 1, gnuc_custom : 1, write_strings : 1,
      native_musttail : 1, /* scalar x86-64 SysV AOT guarantee */
      distinct_unreachable : 1; /* opt-in native source CIR semantics */
  uint32_t x64_subfeatures; /* validated ISA contract for intrinsic headers */
  unsigned char x64_isa; /* initial command-line target, before file-scope pragmas */
  uint8_t target; /* FeTarget: x86-64 (default), AArch64, RV64, s390x, E2K, AIRBC, Wasm32/64 */
  int8_t warn_expansion_to_defined, expansion_to_defined_severity;
  int8_t unused_group, unused_const; /* negative off; zero default; positive level */
  int8_t deprecated_decl_severity; /* -1 warning, 0 inherit, 1 error */
  int8_t warn_c11_c23; /* zero pedantic default, positive enabled, negative disabled */
  int8_t warn_free_labels, free_label_severity; /* -1 disabled/warning, 0 inherit, 1 enabled/error */
  int8_t warn_implicit_int, implicit_int_severity, warn_return_type,
      return_type_severity;
  int8_t warn_missing_param_type, missing_param_type_severity;
  int8_t warn_old_style_definition; /* -1 disabled, 0 dialect default, 1 enabled */
  int8_t strict_proto_severity, old_style_severity; /* -1 warning, 0 inherit, 1 error */
  int8_t warn_c23_c2y; /* zero pedantic default, positive enabled, negative disabled */
  int8_t warn_implicit_function, implicit_function_severity;
  int8_t gnu89_inline; /* zero dialect default, positive GNU, negative ISO */
  int8_t asm_words; /* zero dialect default; positive GNU spellings; negative ISO only */
  unsigned standard_year; /* C standard year (e.g. 1989, 1999, 2011, 2023) */
  unsigned pointer_bits; /* 0/64 = LP64, 32 = ILP32 (wasm32) */
  unsigned gnuc_version[3]; /* __GNUC__, __GNUC_MINOR__, __GNUC_PATCHLEVEL__ override */
  unsigned attr_warn_on, attr_warn_off, attr_warn_group; /* FE_DEPRECATED/FE_UNUSED_* masks */
  const char *sysroot; /* optional target sysroot for cross-target headers */
  const char *abi_spec; /* optional -mabi=<preset|custom> descriptor string */
  const char *tls_model_spec; /* optional -mtls-model=<model> override string */
  const char *diagnostic_main_file; /* logical main TU path for -Wunused-const-variable=1 */
  Strs quote_dirs, include_dirs, system_dirs, defines, cli_macros,
      forced_includes, dependencies, embed_dirs, macro_prefix_maps;
  FeParseObserve parse_observe; /* optional AST region observer callback (e.g. airfmt) */
  void *parse_observe_ctx;
  const char *pch_load, *pch_save; /* explicit local preprocessed prefix */
} FeOptions;
/* -fno-asm drops GNU keywords but cannot unreserve standard keywords.
   Double-underscore aliases are available independently of this option. */
static inline bool fe_bare_asm(const FeOptions *o) {
  return o && (o->asm_words > 0 || (!o->asm_words && o->gnu));
}
static inline bool fe_bare_inline(const FeOptions *o) {
  return !o || o->standard_year >= 1999 || fe_bare_asm(o);
}
static inline bool fe_bare_typeof(const FeOptions *o) {
  return !o || o->c23 || fe_bare_asm(o);
}
static inline uint32_t fe_name_hash(const char *s) {
  uint32_t h = 2166136261u;
  while (*s) h = (h ^ (unsigned char)*s++)*16777619u;
  return h;
}
/* Heap-owned allocations may be individually free()d/realloc()d. Use the
 * AST arena only for stable frontend-owned objects whose pointers escape
 * local parser frames and are retained for the frontend lifetime. */
void *fe_alloc(size_t bytes);
#if defined(__SANITIZE_ADDRESS__)
# define FE_HOST_ASAN 1
#elif defined(__has_feature)
# if __has_feature(address_sanitizer)
#  define FE_HOST_ASAN 1
# endif
#endif
#ifndef FE_HOST_ASAN
# define FE_HOST_ASAN 0
#endif
extern unsigned char *fe_ast_cur, *fe_ast_end;
void *fe_ast_alloc_slow(size_t bytes);
#if FE_HOST_ASAN
/* Host ASan builds keep per-allocation redzones in the arena. */
void *fe_ast_alloc(size_t bytes);
#else
static inline void *fe_ast_alloc(size_t bytes) {
  const size_t align=_Alignof(max_align_t);
  if(!bytes)bytes=1;
  if(bytes<=SIZE_MAX-(align-1)){
    size_t need=(bytes+align-1)&~(align-1);
    if(fe_ast_cur && need<=(size_t)(fe_ast_end-fe_ast_cur)){
      void *out=fe_ast_cur;fe_ast_cur+=need;return out;
    }
  }
  return fe_ast_alloc_slow(bytes);
}
#endif
char *fe_copy(const char *text,size_t bytes);
extern char *fe_spell_cur, *fe_spell_end;
char *fe_spell_alloc_slow(size_t bytes);
/* Fast word-at-a-time hash for identifier interning lookup; the exact FNV-1a
 * hash is computed once on first interning and stored 4 bytes before the
 * interned string (sharing the same cache line already fetched by memcmp). */
static inline uint32_t fe_ident_fast_hash(const char *s, size_t len) {
  const unsigned char *p = (const unsigned char *)s;
  uint64_t h;
  if (len <= 8) {
    uint64_t v;
    if (len >= 4) {
      uint32_t a, b;
      memcpy(&a, p, 4);
      memcpy(&b, p + len - 4, 4);
      v = (uint64_t)a | ((uint64_t)b << 32);
    } else {
      v = (uint64_t)p[0] | ((uint64_t)p[len >> 1] << 8) | ((uint64_t)p[len - 1] << 16);
    }
    h = (v ^ ((uint64_t)len << 48)) * UINT64_C(0x9e3779b185ebca87);
    return (uint32_t)(h ^ (h >> 32));
  }
  h = (uint64_t)len ^ UINT64_C(0x9e3779b97f4a7c15);
  size_t rem = len;
  while (rem > 8) {
    uint64_t v;
    memcpy(&v, p, 8);
    h = (h ^ v) * UINT64_C(0x9e3779b185ebca87);
    h ^= h >> 32;
    p += 8;
    rem -= 8;
  }
  uint64_t tail;
  memcpy(&tail, s + len - 8, 8);
  h = (h ^ tail) * UINT64_C(0xc2b2ae3d27d4eb4f);
  return (uint32_t)(h ^ (h >> 32));
}
/* Compact 16-byte (power-of-2, cache-line-aligned) open-addressed identifier
 * table slot. The cached FNV-1a hash lives in the 4 bytes immediately before
 * `text` in the spelling arena so hits read it from the same cache line as
 * `memcmp(s->text, ...)`, while collisions reject without chasing `text`. */
typedef struct {
  const char *text;
  uint32_t ihash;
  uint32_t len;
} FeIdentSlot;
static inline uint32_t fe_ident_cached_fnv(const char *interned_text) {
  uint32_t fnv;
  memcpy(&fnv, interned_text - sizeof(uint32_t), sizeof(uint32_t));
  return fnv;
}
extern FeIdentSlot *fe_ident_tab;
extern size_t fe_ident_mask;
const char *fe_intern_ident_slow(const char *text, size_t bytes, uint32_t ihash,
                                 uint32_t *fnv_out);
static inline const char *fe_intern_ident(const char *text, size_t bytes,
                                          uint32_t ihash, uint32_t *fnv_out) {
  if (fe_ident_tab) {
    const FeIdentSlot *s = &fe_ident_tab[(size_t)ihash & fe_ident_mask];
    if (s->text && s->ihash == ihash && s->len == (uint32_t)bytes &&
        memcmp(s->text, text, bytes) == 0) {
      *fnv_out = fe_ident_cached_fnv(s->text);
      return s->text;
    }
  }
  return fe_intern_ident_slow(text, bytes, ihash, fnv_out);
}
char *fe_read(const char *filename);
char *fe_read_fd(int fd, const char *filename, int64_t size_hint);
FILE *fe_open_output(const char *filename);
Tok *fe_grow_tokens(Tokens *v);
void fe_reserve_tokens(Tokens *v,size_t extra);
/* Inline the common non-growing token append so hot lex/pp loops stay local. */
static inline Tok *fe_append_token(Tokens *v) {
  return v->len < v->cap ? &v->data[v->len++] : fe_grow_tokens(v);
}
static inline void fe_push(Tokens *v,Tok t) {
  *fe_append_token(v) = t;
}
void fe_strpush(Strs *v,const char *s);
const char *fe_macro_path(const FeOptions *o,const char *path);
const char *fe_source_basename(const char *path);
_Noreturn void fe_error(SrcLoc loc,const char *fmt,...);
static inline char *fe_spell_alloc(size_t bytes) {
  if (!bytes) bytes = 1;
  if ((size_t)(fe_spell_end - fe_spell_cur) >= bytes) {
    char *out = fe_spell_cur;
    fe_spell_cur += bytes;
    return out;
  }
  return fe_spell_alloc_slow(bytes);
}
static inline const char *fe_spell_save(const char *text,size_t bytes) {
  if (bytes == SIZE_MAX) fe_error((SrcLoc){0},"string too large");
  char *out = fe_spell_alloc(bytes + 1);
  if (bytes) memcpy(out,text,bytes);
  out[bytes] = 0;
  return out;
}
/* For a fully parsed construct with a safe typed recovery, keep checking
   later source. The frontend must never emit after this diagnostic. */
void fe_semantic_error(SrcLoc loc,const char *fmt,...);
bool fe_semantic_failed(void);
unsigned fe_diagnostic_count(void);
void fe_warn(SrcLoc loc,const char *fmt,...);
void fe_c23_extension(const FeOptions *o, SrcLoc at, const char *feature);
void fe_floatn_compat(const FeOptions *o, SrcLoc at, const char *type_name);
void fe_octal_prefix(const FeOptions *o,SrcLoc at);
void fe_group_warn(SrcLoc loc,int severity,const char *fmt,...);
void fe_note(SrcLoc loc,const char *fmt,...);
bool fe_digraph_eq(const char *text,const char *s);
/* Keep the spelling test visible to callers with a literal argument. Only
   six canonical punctuation spellings can match a different first byte. */
static inline bool fe_token_eq(const Tok *t,const char *s) {
  const char *text = t->text;
  if (!text)return false;
  if (text[0]==s[0])
  return !text[0] || (text[1] == s[1] && (!text[1] || !strcmp(text+2,s+2)));
  return t->kind == T_PUNCT &&
  (s[0] == '[' || s[0] == ']' || s[0] == '{' || s[0] == '}' || s[0] == '#') &&
  fe_digraph_eq(text,s);
}
/* Borrow the token once, even for calls such as fe_eq(ts[i++], ","). */
#  define fe_eq(t,s) fe_token_eq(&(t),(s))
/* Match the suffix following "__builtin_". */
static inline unsigned fe_posit_repr_builtin_suffix(const char *s, bool *into) {
  if (strncmp(s, "air_posit", 9))
  return 0;
  unsigned bits;
  if (s[9] == '3' && s[10] == '2')
  bits = 32;
  else if (s[9] == '6' && s[10] == '4')
  bits = 64;
  else
  return 0;
  bool from;
  if (!strcmp(s + 11, "_from_bits"))
  from = true;
  else if (!strcmp(s + 11, "_to_bits"))
  from = false;
  else
  return 0;
  if (into)
  *into = from;
  return bits;
}
static inline unsigned fe_posit_repr_builtin(Tok t, bool *into) {
  return strncmp(t.text, "__builtin_", 10)
      ? 0
  : fe_posit_repr_builtin_suffix(t.text + 10, into);
}
/* Lex has significant newlines and appends exactly one EOF. PP output no NL. */
/* Line-by-line lexer cursor so pp.c can stream clean non-directive lines
 * directly into the preprocessed output vector without materializing a
 * full-TU raw token array (~60 MiB saved on sqlite3.c). */
typedef struct {
  const char *path; /* logical source filename stamped on emitted tokens */
  const char *text; /* normalized (splice/CRLF-stripped) or borrowed input buffer */
  char *owned_text; /* heap buffer to free when owned */
  size_t *splice_off; /* byte offsets in text where \\\n splices were removed */
  size_t splice_count; /* number of entries in splice_off */
  size_t splice_idx; /* next unread index into splice_off */
  size_t length; /* total byte length of text */
  size_t i; /* current byte cursor in text */
  size_t line; /* 0-based physical line number at cursor */
  size_t line_start; /* byte offset of the start of the current physical line */
  uint8_t assembler_cpp : 1,/* -x assembler-with-cpp lexing rules */
  keep_comments : 1,/* emit T_COMMENT tokens instead of skipping */
  eof : 1; /* true once the terminating T_EOF has been emitted */
} FeLexCursor;
void fe_lex_cursor_init(FeLexCursor *c, const char *path, const char *input,
                        bool assembler_cpp, bool keep_comments);
/* Transfer a writable file buffer for in-place normalization and cleanup. */
void fe_lex_cursor_take(FeLexCursor *c, const char *path, char *input,
                        bool assembler_cpp, bool keep_comments);
void fe_lex_cursor_free(FeLexCursor *c);
bool fe_lex_next_line(FeLexCursor *c, Tokens *dst,
                      const uint32_t *macro_filter, unsigned filter_words_mask,
                      bool *line_clean, unsigned *end_line_out);
/* Fast skip for inactive #if/#ifdef branches: advances past non-directive lines
 * without interning identifiers or building Tok records, while respecting block
 * comments and string/char literals so a '#' inside them cannot close the branch.
 * Returns false at EOF, or lexes the next '#' directive line into `dst`. */
bool fe_lex_skip_inactive_line(FeLexCursor *c, Tokens *dst, unsigned *end_line_out);
Tokens fe_lex(const char *path,const char *input);
Tokens fe_lex_mode(const char *path,const char *input,bool assembler_cpp);
Tokens fe_lex_source(const char *path,const char *input,bool assembler_cpp,bool keep_comments);
Tokens fe_pp(const char *path,const char *input,FeOptions *options);
void fe_dump_macros(FILE *out);
void fe_print_tokens(FILE *out,const Tokens *tokens);
/* Shared lexing boundary check for whitespace-only source tools. */
bool fe_tokens_need_separator(const Tok *a,const Tok *b,unsigned dots);
void fe_print_asm_debug_tokens(FILE *out,const Tokens *tokens);

enum {
  FE_DEPRECATED = 1, FE_UNUSED_RESULT = 2, FE_UNUSED_VARIABLE = 4,
  FE_UNUSED_PARAMETER = 8, FE_UNUSED_LABEL = 16
};
typedef struct FeAttrs FeAttrs;
typedef enum { FE_HEAT_NONE, FE_HEAT_HOT, FE_HEAT_COLD, FE_HEAT_CONFLICT } FeHeat;
typedef enum {
  FE_VIS_NONE, FE_VIS_DEFAULT, FE_VIS_HIDDEN, FE_VIS_INTERNAL, FE_VIS_PROTECTED
} FeVisibility;
/* Cold attribute locations and cleanup token live out-of-line so common
   declaration attributes (packed, unused, always_inline, weak, ...) stay small. */
typedef struct {
  Tok cleanup; /* GNU cleanup(fn) callback identifier token */
  SrcLoc gnu_const, nodiscard_at, noreturn_at, noipa_at, fallthrough_at,
      deprecated_at, maybe_unused_at;
} FeAttrDiag;
struct FeAttrs {
  SrcLoc loc; /* location of the first attribute attached to this entity */
  const char *deprecated; /* deprecation message ("" if bare, NULL if absent) */
  const char *nodiscard; /* nodiscard message ("" if bare, NULL if absent) */
  const char *section; /* ELF section name from __attribute__((section(...))) */
  const char *alias; /* ELF alias target symbol name */
  FeAttrDiag *diag; /* cold per-attribute diagnostic locations and cleanup token */
  uint32_t vector_on, vector_off; /* sparse function target-delta, never stored on tokens */
  uint32_t ctor_priority, dtor_priority; /* ELF priority plus one; zero is absent. */
  uint32_t visibility : 3, /* FeVisibility (ELF symbol visibility) */
  packed : 1, maybe_unused : 1, used : 1, retain : 1, weak : 1,
      always_inline : 1, noinline : 1, gnu_inline : 1, uninitialized : 1,
      returns_twice : 1, heat : 2, /* FeHeat; declaration, never part of a type */
      noipa : 1, /* mirrors diag->noipa_at.path != NULL */
  target_on : 6, target_off : 6, /* per-function legacy XMM permission overrides */
  has_cleanup : 1; /* mirrors diag->cleanup.text != NULL */
};
static inline FeAttrDiag *fe_attr_diag_ensure(FeAttrs *a) {
  if (!a->diag) a->diag = (FeAttrDiag *)fe_ast_alloc(sizeof *a->diag);
  return a->diag;
}
static inline uint8_t fe_align_encode(unsigned a) {
  if (!a) return 0;
#  if defined(__GNUC__) || defined(__clang__)
  return (uint8_t)(__builtin_ctz(a) + 1);
#  else
  uint8_t k = 1;
  while (a > 1) {
    a >>= 1;
    ++k;
  }
  return k;
#  endif
}
static inline unsigned fe_align_decode(uint8_t code) {
  return code ? (1u << (code - 1)) : 0;
}
typedef enum {
  ATTR_NONE, ATTR_DEPRECATED, ATTR_NODISCARD, ATTR_NORETURN, ATTR_FALLTHROUGH,
  ATTR_MAYBE_UNUSED, ATTR_SECTION, ATTR_USED, ATTR_RETAIN, ATTR_WEAK,
  ATTR_ALIAS, ATTR_ALWAYS_INLINE, ATTR_HOT, ATTR_COLD, ATTR_NOINLINE, ATTR_NOIPA, ATTR_GNU_INLINE,
  ATTR_UNINITIALIZED, ATTR_RETURNS_TWICE, ATTR_VISIBILITY, ATTR_GNU_CONST,
  ATTR_CLEANUP, ATTR_CONSTRUCTOR, ATTR_DESTRUCTOR, ATTR_LEGACY_DEPRECATED
} FeAttrKind;
/* Shared by parsing and __has_c_attribute: do not advertise ignored tokens. */
static inline FeAttrKind fe_standard_attr(Tok t) {
  if (fe_eq(t,"deprecated") || fe_eq(t,"__deprecated__")) return ATTR_DEPRECATED;
  if (fe_eq(t,"nodiscard") || fe_eq(t,"__nodiscard__")) return ATTR_NODISCARD;
  if (fe_eq(t,"noreturn") || fe_eq(t,"__noreturn__") ||
      fe_eq(t,"_Noreturn") || fe_eq(t,"___Noreturn__")) return ATTR_NORETURN;
  if (fe_eq(t,"maybe_unused") || fe_eq(t,"__maybe_unused__")) return ATTR_MAYBE_UNUSED;
  return ATTR_NONE;
}

typedef enum {
  TY_VOID, TY_BOOL, TY_INT, TY_FLOAT, TY_PTR, TY_ARRAY, TY_FN, TY_STRUCT,
  TY_UNION, TY_ENUM, TY_NULLPTR, TY_COMPLEX, TY_VECTOR, TY_POSIT
} TypeKind;
typedef struct Type Type;
typedef struct Field Field;
typedef struct FieldIndex FieldIndex;
typedef struct {
  Field *field;
  size_t ordinal;
} FieldSlot;
typedef struct Var Var;
typedef struct Expr Expr;
typedef struct Stmt Stmt;
enum { FE_FN_REPRODUCIBLE = 1, FE_FN_UNSEQUENCED = 2 };
enum { FE_ADDR_FLAT, FE_ADDR_FS, FE_ADDR_GS };
/* Cold tagged-type identity/name/attributes live out-of-line so non-tag types
   (integers, pointers, arrays, functions) pay zero tag overhead. */
typedef struct {
  Type *identity;
  const char *name;
  FeAttrs *attrs;
  unsigned preferred_align; /* GNU wide-vector-containing record placement */
} FeTypeTag;
/* Variably-modified bounds and typeof(vm) operands are rare; keep them off the
   common Type slab and share the slot with record FieldIndex. */
typedef struct {
  Expr *vla_count; /* evaluated bound of this array dimension, if any */
  Expr *typeof_operand; /* a variably modified expression evaluated with this type */
} FeTypeVm;
struct Type {
  /* Pack kind, rank, qualifiers, and ABI flags into one 32-bit word alongside
     size/align/bits (16B header) plus three 8-byte unioned payload slots (40B). */
  uint32_t kind : 4, /* TypeKind */
  rank : 3, /* 0 = _BitInt/std float; 1..6 = int rank; FE_FLOAT_LDOUBLE64_RANK = f64 ldbl */
  address_space : 2, /* FE_ADDR_*; object storage, not the value of a pointer. */
  fn_effects : 2, /* FE_FN_*; observed attribute metadata, not optimization facts. */
  uns : 1, /* unsigned integer, bool, or enum representation */
  is_const : 1, is_volatile : 1, is_atomic : 1, is_restrict : 1,
      incomplete : 1, /* void, forward-declared tag, or unsized/flexible array */
  vararg : 1, /* TY_FN: accepts variadic '...' arguments */
  prototype : 1, /* TY_FN: has a parameter-type-list prototype */
  is_plain_char : 1, /* unqualified 'char' without explicit signed/unsigned */
  vla_star : 1, /* complete, variable dimension with unspecified prototype bound */
  prototype_vla_star : 1, /* [*] occurs in this function's own parameter scope */
  explicit_int_sign : 1, /* signed keyword provenance, inherited by typedefs only */
  transparent_union : 1, /* GNU: fixed parameter ABI is the first member. */
  preserve_none : 1, /* TY_FN: AMD64 six integer-register preserve_none convention */
  ms_abi : 1, /* TY_FN: Win64/MS calling convention */
  explicit_x64_abi : 1, /* TY_FN: ABI attribute was explicitly written on declarator */
  old_style : 1, /* function definition uses default-promoted legacy ABI */
  enum_fixed : 1, /* Explicit underlying type, including a forward declaration. */
  structural_tag : 1, /* C23 structural tag compatibility across scopes */
  posit_signature : 1; /* private ABI: scalar posit return or parameter */
  unsigned size; /* storage size in bytes (0 if incomplete or TY_FN) */
  unsigned align; /* required alignment in bytes (always a power of two) */
  unsigned bits; /* value width in bits (differs from size*8 for _Bool, _BitInt, x87 f80) */
  union {
    Type *base; /* pointer/array element, enum underlying, complex/vector lane, or fn result */
    Field *fields; /* TY_STRUCT, TY_UNION: linked list of members in declaration order */
  };
  union {
    size_t count; /* TY_ARRAY, TY_VECTOR: constant element/lane count */
    Var *params; /* TY_FN: parameter declarations in parameter order */
    FeTypeTag *tag; /* TY_STRUCT, TY_UNION, TY_ENUM: canonical identity, name, and attrs */
    unsigned float_family; /* TY_FLOAT: 0 standard, otherwise _FloatN / FE_FLOAT_BF16 identity */
  };
  union {
    FeTypeVm *vm; /* TY_ARRAY, TY_PTR, TY_FN: rare VLA bound / typeof(vm) operand */
    FieldIndex *field_index; /* TY_STRUCT, TY_UNION: direct lookup for wide records without promoted names */
    unsigned vector_preferred_align; /* TY_VECTOR: GNU preferred placement, distinct from ABI minimum */
  };
};
/* GCC's wide vector storage has natural placement even when the target ISA
 * caps the type's minimum alignment. Other types preserve their old layout. */
unsigned fe_aggregate_preferred_alignment(const Type *t);
static inline unsigned fe_vector_preferred_alignment(const Type *t){
  if(t->kind==TY_VECTOR)
    return t->vector_preferred_align>t->align?t->vector_preferred_align:t->align;
  if(t->kind==TY_ARRAY ||
     ((t->kind==TY_STRUCT||t->kind==TY_UNION)&&t->tag&&t->tag->preferred_align>t->align))
    return fe_aggregate_preferred_alignment(t);
  return t->align;
}
static inline bool fe_type_is_tag(const Type *t) {
  return t && (t->kind == TY_STRUCT || t->kind == TY_UNION
               || t->kind == TY_ENUM);
}
static inline FeTypeTag *fe_type_tag_ensure(Type *t) {
  if (!t->tag) t->tag = (FeTypeTag *)fe_ast_alloc(sizeof *t->tag);
  return t->tag;
}
static inline Type *fe_type_tag_identity(const Type *t) {
  return fe_type_is_tag(t) && t->tag ? t->tag->identity : NULL;
}
static inline const char *fe_type_tag_name(const Type *t) {
  return fe_type_is_tag(t) && t->tag ? t->tag->name : NULL;
}
static inline void fe_type_set_tag(Type *t, Type *identity, const char *name) {
  FeTypeTag *tag = fe_type_tag_ensure(t);
  tag->identity = identity;
  tag->name = name;
}
static inline Expr *fe_type_vla_count(const Type *t) {
  return (t && t->kind==TY_ARRAY && t->vm) ? t->vm->vla_count : NULL;
}
static inline Expr *fe_type_typeof_operand(const Type *t) {
  return (t && (t->kind==TY_ARRAY || t->kind==TY_PTR || t->kind==TY_FN) && t->vm)
      ? t->vm->typeof_operand : NULL;
}
static inline void fe_type_set_vla_count(Type *t, Expr *bound) {
  if (!bound) return;
  FeTypeVm *vm = (FeTypeVm *)fe_ast_alloc(sizeof *vm);
  if (t->vm) *vm = *t->vm;
  vm->vla_count = bound;
  t->vm = vm;
}
static inline void fe_type_set_typeof_operand(Type *t, Expr *op) {
  if (!op) return;
  FeTypeVm *vm = (FeTypeVm *)fe_ast_alloc(sizeof *vm);
  if (t->vm) *vm = *t->vm;
  vm->typeof_operand = op;
  t->vm = vm;
}
static inline bool fe_vla_dimension(const Type *t) {
  return t->kind == TY_ARRAY && (fe_type_vla_count(t) || t->vla_star);
}
struct Field {
  const char *name; /* member identifier, or NULL for padding bit-fields / anonymous records */
  Type *type; /* resolved member type */
  size_t offset; /* byte offset from start of enclosing record */
  uint16_t bit_width; /* declared bit-field width (0 for non-bit-fields) */
  uint16_t bit_offset; /* bit offset within storage unit at offset */
  uint8_t align_log; /* encoded effective member alignment: 0 = unset, k+1 = 1u << k */
  /* Only inspected while completing a record: keep deferred layout input with
     the field, not in a second pointer-linked allocation. Fits LP64 padding. */
  struct {
    uint8_t pack; /* active #pragma pack cap (0 = none) */
    uint8_t align_log_plus_1 : 6,/* post-declarator aligned() log2+1 (0 = none) */
    bit : 1, /* true if declared as a bit-field (including width 0) */
    packed : 1; /* member-level __attribute__((packed)) */
  } pending;
  Field *next; /* next member in declaration order */
  FeAttrs *attrs; /* member-specific attributes, if any */
};
static inline unsigned fe_field_alignment(const Field *f) {
  return fe_align_decode(f->align_log);
}
static inline void fe_field_set_alignment(Field *f, unsigned a) {
  f->align_log = fe_align_encode(a);
}
/* An unnamed scalar member is a layout-only bit-field. Anonymous
   structs/unions remain real subobjects and participate in initialization. */
static inline bool fe_field_is_padding(const Field *f) {
  return !f->name && f->type->kind != TY_STRUCT && f->type->kind != TY_UNION;
}
typedef enum {
  V_OBJECT, V_FUNCTION, V_TYPEDEF, V_ENUM, V_MODULE_ASM, V_GLOBAL_RSP,
  V_AUTO_PENDING
} VarKind;
/* Cold per-declaration metadata allocated on demand so common locals,
   parameters, enumerators, typedefs, and plain functions stay compact. */
typedef struct {
  FeAttrs *attrs;
  Type *declared_param_type; /* only when != v->type (adjusted array/fn param) */
  Type *definition_type; /* only when != v->type (defined fn with separate prototype) */
  Var *nested_owner; /* only GNU nested V_FUNCTION's enclosing function */
  SrcLoc tls_definition_loc; /* first non-tentative C23 TLS definition */
  const char *asm_name; /* optional linkage spelling, independent of C lookup */
  const char *register_name; /* GNU block-scope asm register, or canonical RSP spelling for V_GLOBAL_RSP */
  Var *cleanup_fn; /* GNU cleanup: direct function taking this automatic object's address */
  Var *link_alias; /* validated GNU alias target (no storage or body on the alias) */
  unsigned capture_slot; /* one-based object slot in enclosing nested-fn frame */
  bool has_musttail; /* do not inline away a mandatory transfer */
  unsigned capture_count; /* capture slot count on its owning function */
} FeVarRare;
struct Var {
  /* 8-byte tightly packed header + common identity/links + 16B kind-specific union = 72B. */
  uint8_t x64_isa; /* FE_X64_* function target permissions, independent of macros */
  uint8_t kind : 4, /* VarKind */
  native_truth : 2, /* proven uniform boolean value: 0 unknown, 1 false, 2 true */
  truth_writes : 2; /* local-truth scan mask: bit0 wrote 0, bit1 wrote nonzero, 3 mixed */
  uint16_t unused_check; /* 0, FE_UNUSED_VARIABLE, FE_UNUSED_PARAMETER, or UNUSED_CONST_RECORDED */
  uint32_t link_align_log : 5, /* strongest alignment across redeclarations: 0 = unset, k+1 = 1u << k */
  referenced : 1, /* referenced by an expression, cleanup, or retained alias */
  inline_hint : 1, /* declared with 'inline' */
  native_live : 1, /* marked reachable by emit_cir_live.inc */
  block_static : 1, /* block-scope 'static' hoisted into the globals list */
  defined : 1, /* non-tentative definition or function body seen */
  local : 1, /* automatic local variable or function parameter */
  internal : 1, /* 'static' internal linkage */
  external : 1, /* 'extern' declaration without definition in this TU */
  tls : 1, /* _Thread_local / __thread storage duration */
  is_constexpr : 1, /* C23 constexpr object */
  checking_constexpr_initializer : 1, /* recursion guard during constexpr folding */
  auto_zero : 1, /* zero-initialize automatic storage (-ftrivial-auto-var-init=zero) */
  inline_definition : 1, /* function body appeared with 'inline' */
  inline_def_gnu : 1, /* GNU89/gnu_inline linkage rules govern the inline body */
  inline_def_extern : 1, /* function body appeared with 'extern inline' */
  inline_file_external : 1, /* file-scope non-inline or 'extern' decl seen */
  inline_only : 1, /* inline body exists for inlining only, no ELF def emitted */
  has_nested : 1, /* definition needs a private enclosing frame for nested fns */
  parameter_register : 1, /* 'register' spelling on parameter, for va_start diagnostics */
  inferred_vm : 1, /* capture initializer's variably modified type after evaluation */
  truth_seen : 1, /* local-truth scan: variable has been read */
  truth_dominated : 1, /* local-truth scan: a top-level write dominates all reads */
  ieee_fma_builtin : 1, /* explicit fma primitive, only when errno is not required */
  native_immediate_alias : 1, /* entry local used only as a proven asm immediate */
  cir_addr_taken : 1, /* AST proved address taken / escaped / opaque */
  cir_mutated_or_addr : 1, /* written after init, addr-taken, or opaque */
  cir_direct_scalar : 1; /* bound directly to SSA value (no CIR_LOCAL) */
  const char *name; /* C identifier spelling (or synthetic static/compound symbol name) */
  Type *type; /* declared or composite C type */
  SrcLoc loc; /* primary declaration location */
  Var *next; /* next entry in globals, locals, or parameter list */
  FeVarRare *rare; /* on-demand cold metadata (attrs, asm/reg/alias/cleanup/TLS/nested/param-adj) */
  union {
    struct {
      uint64_t enum_value, enum_value_hi;
    }; /* V_ENUM: 128-bit enumerator value */
    struct {
      Expr *initializer;
      Var *lexical_owner;
    }; /* V_OBJECT, V_MODULE_ASM: init & owning fn */
    struct {
      Stmt *body;
      Var *locals;
    }; /* V_FUNCTION: body & local decls (excl. params) */
  };
};
static inline FeVarRare *fe_var_rare_ensure(Var *v) {
  if (!v->rare) v->rare = (FeVarRare *)fe_ast_alloc(sizeof *v->rare);
  return v->rare;
}
static inline FeAttrs *fe_var_attrs(const Var *v) {
  return v->rare ? v->rare->attrs : NULL;
}
static inline Type *fe_var_declared_param_type(const Var *v) {
  return (v->rare && v->rare->declared_param_type)
      ? v->rare->declared_param_type : v->type;
}
static inline Type *fe_var_definition_type(const Var *v) {
  return (v->rare && v->rare->definition_type)
      ? v->rare->definition_type : v->type;
}
static inline const char *fe_var_asm_name(const Var *v) {
  return v->rare ? v->rare->asm_name : NULL;
}
static inline const char *fe_var_register_name(const Var *v) {
  return v->rare ? v->rare->register_name : NULL;
}
static inline Var *fe_var_cleanup_fn(const Var *v) {
  return v->rare ? v->rare->cleanup_fn : NULL;
}
static inline Var *fe_var_link_alias(const Var *v) {
  return v->rare ? v->rare->link_alias : NULL;
}
static inline unsigned fe_var_capture_slot(const Var *v) {
  return v->rare ? v->rare->capture_slot : 0;
}
static inline unsigned fe_var_capture_count(const Var *v) {
  return v->rare ? v->rare->capture_count : 0;
}
static inline unsigned fe_var_link_alignment(const Var *v) {
  return fe_align_decode((uint8_t)v->link_align_log);
}
static inline void fe_var_set_link_alignment(Var *v, unsigned a) {
  v->link_align_log = fe_align_encode(a);
}
static inline Var *fe_var_lexical_owner(const Var *v) {
  if (v->kind == V_FUNCTION) return v->rare ? v->rare->nested_owner : NULL;
  if (v->kind == V_OBJECT) return v->lexical_owner;
  return NULL;
}
static inline Expr *fe_var_initializer(const Var *v) {
  return (v->kind == V_OBJECT || v->kind == V_MODULE_ASM)
      ? v->initializer : NULL;
}
static inline Stmt *fe_var_body(const Var *v) {
  return v->kind == V_FUNCTION ? v->body : NULL;
}
static inline Var *fe_var_locals(const Var *v) {
  return v->kind == V_FUNCTION ? v->locals : NULL;
}
/* Derived posit object types are not admitted yet. A function can carry
   a posit only in its immediate result and fixed by-value parameters. */
static inline bool fe_posit_signature(const Type *t) {
  return t && t->kind == TY_FN && t->posit_signature;
}
typedef enum {
  X_INT, X_FLOAT, X_COMPLEX_VALUE, X_STRING, X_VAR, X_CAST, X_ADDR, X_DEREF,
  X_FIELD, X_CALL, X_INDEX, X_NEG, X_BNOT, X_NOT, X_ADD, X_SUB, X_MUL, X_DIV,
  X_MOD, X_SHL, X_SHR, X_AND, X_XOR, X_OR, X_LT, X_LE, X_GT, X_GE, X_EQ, X_NE,
  X_LAND, X_LOR, X_COMMA, X_ASSIGN, X_COND, X_PREINC, X_PREDEC, X_POSTINC,
  X_POSTDEC, X_INIT_LIST, X_STMT_EXPR, X_VLA_SIZE, X_VLA_COUNT,
  X_NESTED_TYPE_REF, X_ATOMIC, X_UNREACHABLE, X_LABEL_ADDR, X_BIT_INTRINSIC,
  X_OVERFLOW, X_VA_START, X_VA_COPY, X_VA_END, X_VA_ARG, X_MEM_BUILTIN,
  X_CLEAR_PADDING, X_PREFETCH, X_FRAME_ADDRESS, X_RETURN_ADDRESS, X_ALLOCA,
  X_ABORT, X_X64_PAUSE, X_X64_COUNTER, X_X64_ROTATE, X_X64_FLAGS, X_X64_CARRY,
  X_X64_BMI, X_X64_CRC32, X_ISNAN, X_ISFINITE, X_SIGNBIT, X_INVALID_LITERAL,
  X_GNU_SETJMP, X_GNU_LONGJMP, X_VECTOR_CMP, X_VECTOR_MOVEMASK,
  X_VECTOR_SHR_BYTES, X_VECTOR_BITWISE, X_VECTOR_MOVNTDQ, X_POSIT_ARITH,
  X_POSIT_NEG, X_POSIT_CMP, X_POSIT_MATH, X_POSIT_STRING, X_FABS, X_ISINF,
  X_ABS, X_FPCLASSIFY, X_SOURCE_UNREACHABLE,
  X_VECTOR_LANE, X_VECTOR_SPLAT, X_VECTOR_LOAD, X_VECTOR_STORE, X_VECTOR_BLENDV, X_X64_WMM,
  X_BRANCHLESS_CHOICE, X_FP_QUIET_CMP, X_VECTOR_PACK4
} ExprKind;
enum { FE_ATOMIC_GNU_FETCH = 1, FE_ATOMIC_FETCH_NEW = 2 };
typedef struct FeNoDiscard FeNoDiscard;

/* Keep the expression header and child links together (72 bytes, down from 88):
   X_FLOAT stores raw IEEE/10B x87 bits in integer/real_exponent (real_hi for binary128),
   nodiscard metadata lives out-of-line on X_CALL, GNU range_init and >32-bit
   initializer indices live in a rare side table gated by 1-bit flags, and
   mutually exclusive AST payloads share a 16-byte union. */
struct Expr {
  uint8_t kind; /* ExprKind */
  uint8_t ordinary_alloca : 1, /* plain unqualified alloca() call eligible for builtin lowering */
  constexpr_literal : 1, /* C23 constexpr compound literal */
  fp_implicit_cast : 1, /* same-precision arithmetic conversion, no cast boundary */
  posit_bits : 1, /* X_CAST: bit-preserving posit representation boundary. */
  non_lvalue_initializer : 1, /* GNU cast to union, not a compound literal. */
  register_compound : 1, /* register compound literal or its indexed subobject. */
  real_raw : 1, /* X_FLOAT: raw NaN payload bits; X_CLEAR_PADDING: volatile flag */
  static_const_definition_seen : 1; /* X_VAR: initialized definition visible at this use. */
  uint16_t posit_op : 4, /* X_POSIT_MATH / X_POSIT_STRING elementary function selector */
  has_range_init : 1, /* side table holds shared immutable GNU range recipe */
  large_index : 1, /* side table holds > UINT32_MAX initializer index */
  source_truth : 10; /* expectation of a nonzero result, per mille + 1; 0 absent */
  uint32_t index32; /* low 32 bits of element ordinal in parent aggregate initializer */
  Type *type; /* resolved expression result type */
  Expr *a, *b, *next; /* primary/secondary operands; next links call args or init-list items */
  SrcLoc loc;
  union {
    struct {
      uint64_t integer; /* X_INT value, X_FLOAT low/64b bits, X_ASSIGN compound op, or builtin subop */
      union {
        Expr *c; /* third child (X_COND, X_ASSIGN, X_OVERFLOW, X_MEM_BUILTIN, posit fma) */
        const char *int_bytes; /* raw bytes for >64-bit integer literals */
        uint64_t real_hi; /* X_FLOAT: high 64 bits for IEEE binary128 */
        uint16_t real_exponent;/* X_FLOAT: 16-bit x87 sign/exponent for 80-bit long double */
      };
    };
    struct {
      const char *str_bytes;
      size_t len;
    }; /* X_STRING: decoded bytes and byte length */
    struct {
      Var *var;
      const char *label_name;
    }; /* X_VAR, X_LABEL_ADDR */
    struct {
      union {
        Field *field; /* X_FIELD member or X_INIT_LIST active union member */
        const char *pad_mask; /* X_CLEAR_PADDING bitmask of value bytes */
      };
      Type *of_type; /* operand type for X_CAST/X_VLA_SIZE/X_VLA_COUNT/X_INIT_LIST/... */
    };
    Stmt *statements; /* X_STMT_EXPR body */
    FeNoDiscard *nodiscard; /* X_CALL: snapshot of [[nodiscard]] diagnostic metadata */
    const int32_t *fpclasses; /* X_FPCLASSIFY: 5-element classification return table */
  };
};
const Expr *fe_expr_get_range_init_slow(const Expr *e);
void fe_expr_set_range_init_slow(Expr *e,const Expr *recipe);
size_t fe_expr_get_large_index_slow(const Expr *e);
void fe_expr_set_large_index_slow(Expr *e,size_t idx);
static inline const Expr *fe_expr_range_init(const Expr *e) {
  return e->has_range_init ? fe_expr_get_range_init_slow(e) : NULL;
}
static inline void fe_expr_set_range_init(Expr *e,const Expr *recipe) {
  if (!recipe) {
    e->has_range_init = 0;
    return;
  }
  e->has_range_init = 1;
  fe_expr_set_range_init_slow(e,recipe);
}
static inline size_t fe_expr_index(const Expr *e) {
  return e->large_index ? fe_expr_get_large_index_slow(e) : (size_t)e->index32;
}
static inline void fe_expr_set_index(Expr *e,size_t idx) {
  if (idx <= UINT32_MAX) {
    e->index32 = (uint32_t)idx;
    e->large_index = 0;
  }
  else {
    e->index32 = 0;
    e->large_index = 1;
    fe_expr_set_large_index_slow(e,idx);
  }
}
static inline void fe_expr_clone_meta(Expr *dst,const Expr *src) {
  if (src->has_range_init) fe_expr_set_range_init(dst,fe_expr_range_init(src));
  if (src->large_index) fe_expr_set_index(dst,fe_expr_index(src));
}
/* Payload members overlap in the union; only these kinds own a third child. */
static inline bool fe_expr_has_c(ExprKind k) {
  return k == X_COND || k == X_BRANCHLESS_CHOICE || k == X_ASSIGN || k == X_OVERFLOW || k == X_MEM_BUILTIN;
}
static inline Expr *fe_expr_c(const Expr *e) {
  return fe_expr_has_c((ExprKind)e->kind) ? e->c : NULL;
}
/* Union payload accessors: return NULL unless the kind owns that member,
   so traversal never interprets an overlapping payload as a child or type. */
static inline Type *fe_expr_of_type(const Expr *e) {
  return (e->kind==X_CAST || e->kind==X_VLA_SIZE || e->kind==X_VLA_COUNT ||
          e->kind==X_INIT_LIST || e->kind==X_CLEAR_PADDING || e->kind==X_X64_CARRY)
      ? e->of_type : NULL;
}
static inline Stmt *fe_expr_statements(const Expr *e) {
  return e->kind == X_STMT_EXPR ? e->statements : NULL;
}
static inline Field *fe_expr_field(const Expr *e) {
  return (e->kind==X_FIELD || e->kind==X_INIT_LIST) ? e->field : NULL;
}
typedef struct FeAsmArg FeAsmArg;
struct FeAsmArg {
  const char *name; /* optional symbolic operand name ([name]), or NULL */
  const char *constraint; /* GCC asm constraint string (e.g. "=r", "+m") */
  Expr *expr; /* operand C expression */
  FeAsmArg *next;
};
typedef struct {
  const char *text; /* raw inline-assembly template string */
  uint8_t extended : 1, /* extended asm (has operand/clobber/goto clauses) */
  is_volatile : 1; /* asm volatile / implicit volatile on basic asm */
  FeAsmArg *outputs, *inputs;
  Strs clobbers; /* clobbered register / "memory" / "cc" names */
  Strs labels; /* asm goto internal label keys */
  Strs label_spellings; /* original source label spellings for diagnostics */
} FeAsm;
typedef enum {
  S_EMPTY, S_BLOCK, S_EXPR, S_DECL, S_RETURN, S_IF, S_WHILE, S_DO, S_FOR,
  S_BREAK, S_CONTINUE, S_GOTO, S_LABEL, S_SWITCH, S_CASE, S_DEFAULT, S_ASM
} StmtKind;
struct Stmt {
  /* Single-cache-line (64B) statement node; mutually exclusive payloads share
     two 8-byte union slots guarded by kind (use fe_stmt_* accessors in walkers). */
  uint8_t kind; /* StmtKind */
  uint8_t lexical_scope : 1, /* S_BLOCK with braces or an iteration scope; not a declaration group */
  address_taken : 1, /* S_LABEL: referenced through GNU &&label */
  case_empty : 1, /* S_CASE: empty GNU range; reachable only by fallthrough */
  explicit_fallthrough : 1, /* S_EMPTY: validated C23 [[fallthrough]]; null statement */
  musttail : 1, /* checked statement attribute on S_RETURN */
  has_named_control : 1; /* loop/switch targeted by C2Y named break/continue */
  SrcLoc loc;
  Stmt *next; /* next sibling statement in enclosing block or declaration group */
  Stmt *body; /* block children, loop/switch/label/case body, or S_IF then-branch */
  Expr *expr; /* condition, S_EXPR/S_RETURN/S_SWITCH/S_CASE value, or computed S_GOTO target */
  union {
    Stmt *other; /* S_IF: else branch */
    Stmt *initial; /* S_FOR: init declaration or expression statement */
    Var *var; /* S_DECL: declared local object or VM typedef */
    FeAsm *assembly; /* S_ASM: inline assembly payload */
    const Stmt *named_target; /* S_BREAK, S_CONTINUE: enclosing C2Y named loop/switch */
  };
  union {
    Expr *step; /* S_FOR increment expression, or GNU S_CASE range high bound */
    const char *label; /* S_GOTO target or S_LABEL internal label key */
  };
};
static inline Stmt *fe_stmt_other(const Stmt *s) {
  return s->kind == S_IF ? s->other : NULL;
}
static inline Stmt *fe_stmt_initial(const Stmt *s) {
  return s->kind == S_FOR ? s->initial : NULL;
}
static inline Var *fe_stmt_var(const Stmt *s) {
  return s->kind == S_DECL ? s->var : NULL;
}
static inline FeAsm *fe_stmt_assembly(const Stmt *s) {
  return s->kind == S_ASM ? s->assembly : NULL;
}
static inline const Stmt *fe_stmt_named_target(const Stmt *s) {
  return (s->kind==S_BREAK || s->kind==S_CONTINUE) ? s->named_target : NULL;
}
static inline Expr *fe_stmt_step(const Stmt *s) {
  return (s->kind==S_FOR || s->kind==S_CASE) ? s->step : NULL;
}
static inline const char *fe_stmt_label(const Stmt *s) {
  return (s->kind==S_GOTO || s->kind==S_LABEL) ? s->label : NULL;
}
typedef struct Scope Scope;
/* Capacity of Parser.decl_keyword_slots: power-of-two open-addressed hash table
   for C declaration-specifier, qualifier, and storage-class keywords. */
enum { FE_DECL_KEYWORD_SLOTS = 128 };
typedef struct {
  uint32_t pragma_xfeatures; /* sparse pragma events reuse non-identifier token.hash */
  const Tok *toks; /* preprocessed token stream */
  size_t pos, len; /* current cursor and total length in toks */
  const FeOptions *options; /* active dialect, target, and warning configuration */
  Tok eof; /* sentinel T_EOF token returned past len */
  Scope *scope; /* innermost active lexical scope */
  Var *globals; /* head of file-scope / hoisted-static declaration list */
  Var *function; /* enclosing function definition, or NULL at file scope */
  unsigned auto_initializer_depth; /* nesting inside C23 'auto' type-deduced initializers */
  unsigned constexpr_initializer_depth; /* nesting inside C23 'constexpr' initializers */
  unsigned prototype_depth; /* nesting inside function-prototype parameter lists */
  unsigned expression_depth; /* recursion depth guard for deeply nested expressions */
  unsigned nested_typeof_depth; /* nesting inside typeof() operands */
  unsigned nested_typeof_refs; /* count of VM type refs seen inside active typeof() */
  /* Calls whose result carries [[nodiscard]]; the post-parse discarded-value
     check is pure overhead when a function has none. */
  unsigned nodiscard_calls;
  uint32_t extension_expression : 1, /* inside GNU __extension__ (suppresses pedantic diagnostics) */
  no_emit_static_compound : 1, /* unevaluated context: do not emit static compound literals */
  prototype_has_star : 1; /* current prototype saw an unspecified [*] VLA bound */
  /* Open-addressed hash table mapping declaration-specifier/qualifier/storage
     keyword hashes to 1-based indices into types.c:type_words[] (0 = empty). */
  unsigned char decl_keyword_slots[FE_DECL_KEYWORD_SLOTS];
} Parser;
void p_init_type_words(Parser *p);
void p_pedantic(Parser *p, SrcLoc at, const char *message);
void p_c11_compat(Parser *p, SrcLoc at, const char *message);
/* Keep lookahead addressable without a copy of the full token. */
static inline const Tok *p_current(const Parser *p) {
  return p->pos < p->len ? &p->toks[p->pos] : &p->eof;
}
#  define p_peek(p) (*p_current(p))
/* Preprocessing tokens (and attribute tokens) keep their own rules. Only
   reject these spellings when a C identifier is required after expansion. */
static inline bool p_c23_literal_name(const Parser *p, Tok t) {
  if (t.kind!=T_IDENT||(p->options&&!p->options->c23))return false;
  switch (t.text[0]) {
    case 't' : return fe_eq(t,"true");
    case 'f' : return fe_eq(t,"false");
    case 'n' : return fe_eq(t,"nullptr");
    default : return false;
  }
}
static inline void p_check_c23_identifier(const Parser *p, Tok t) {
  if (p_c23_literal_name(p,t))
  fe_error(t.loc,"predefined constant '%s' cannot be used as an identifier",t.text);
}
Tok p_next(Parser *p);
static inline bool p_accept(Parser *p,const char *s) {
  if (!fe_token_eq(p_current(p),s)) return false;
  if (p->pos<p->len) ++p->pos;
  return true;
}
Tok p_expect(Parser *p,const char *s);
bool p_file_scope(Parser *p);
void p_enter(Parser *p);
void p_leave(Parser *p);
Var *p_lookup(Parser *p, const char *name);
Var *p_lookup_hashed(Parser *p, const char *name, uint32_t hash);
Var *p_lookup_view_hashed(Parser *p, const char *name, uint32_t hash, Type **view);
bool p_is_typedef_name(Parser *p, const char *name, uint32_t hash);
Var *p_lookup_view(Parser *p,const char *name,Type **type);
const char *p_use_label(Parser *p,Tok name);
Var *p_implicit_function(Parser *p,Tok name,Type **view);
void p_bind(Parser *p,Var *variable);
void p_bind_enumerator(Parser *p,Var *variable);
Type *p_tag(Parser *p,const char *name);
Type *p_current_tag(Parser *p,const char *name);
void p_bind_tag(Parser *p,const char *name,Type *type);
bool p_is_type(Parser *p);
const FieldSlot *p_indexed_member(FieldIndex *index,const char *name);
Type *fe_adjust_parameter(Type *type);
Type *fe_restrict_type(Type *type,SrcLoc at,const char *alias);
Type *fe_member_cv_type(Type *record,Type *field);
Type *fe_reapply_decl_attrs(Type *type,Type *placeholder);
Type *fe_default_arg_type(Type *type);
Type *p_typespec(Parser *p,unsigned *storage);
Type *p_typespec_literal(Parser *p,unsigned *storage);
bool p_legacy_identifier(Parser *p,Tok token);
Type *p_typespec_attrs(Parser *p,unsigned *storage,FeAttrs **attrs);
Type *p_named_declarator(Parser *p,Type *base,const char **name,unsigned storage,FeAttrs **attrs);
Type *p_parameter_declarator(Parser *p,Type *base,const char **name,bool abstract,FeAttrs **attrs);
Type *p_declarator(Parser *p,Type *base,const char **name, bool abstract);
Type *p_typename(Parser *p);
Type *p_post_attributes(Parser *p,Type *type,FeAttrs **attrs);
int fe_unused_const_level(const FeOptions *o);
bool fe_attr_option(FeOptions *options,const char *flag);
bool fe_attr_enabled(const FeOptions *options,unsigned category);
void fe_attr_x64_target(Parser *p,FeAttrs **attrs,Tok name);
void fe_attr_parse(Parser *p,FeAttrs **attrs,FeAttrKind kind,Tok name);
void fe_attr_type_alias(Parser *p,Tok name);
void fe_attr_ignored(Parser *p,Tok scope,Tok name);
void fe_attr_merge(FeAttrs **out,FeAttrs *a);
typedef enum {
  ATTR_OBJECT, ATTR_FUNCTION, ATTR_TYPEDEF, ATTR_MEMBER, ATTR_ENUMERATOR,
  ATTR_TAG_DEF, ATTR_TAG_DECL, ATTR_LABEL, ATTR_TYPE_ONLY, ATTR_STATEMENT,
  ATTR_NULL_STATEMENT, ATTR_FILE_ATTR_DECL
} FeAttrTarget;
void fe_attr_validate(Parser *p,FeAttrs *a,FeAttrTarget target);
void fe_attr_deprecated(Parser *p,FeAttrs *a,Tok use);
FeAttrs *fe_tag_attrs(const Type *t);
void fe_attr_discarded(Parser *p,Stmt *s);
void fe_attr_value(Parser *p,Expr *e);
void fe_attr_call(Parser *p,Expr *call,const Expr *callee);
bool fe_has_brackets(Parser *p);
FeAttrs *p_statement_attrs(Parser *p);
FeAttrs *p_gnu_label_attrs(Parser *p,bool *nonempty);
void p_skip_attr_args(Parser *p);
bool p_is_vm(Type *t);
bool fe_builtin_types_compatible(Type *a,Type *b);
bool fe_types_identical(Type *a,Type *b);
bool fe_types_compatible(Type *a,Type *b,bool ignore_top_qualifiers);
Type *fe_composite_types(Type *a,Type *b); /* compatible operands only */
Expr *p_size_expr(Type *t, SrcLoc at);
Type *fe_ptr(Type *base);
/* Data-model width used by pointer types and pointer-sized builtins. */
void fe_set_pointer_width(unsigned bits);
void fe_set_target(FeTarget target);
unsigned fe_pointer_width(void);
Type *fe_function_effects(Type *type,unsigned effects);
Type *fe_constexpr_object_type(Type *t);
void p_constexpr_qualifiers(Type *t,SrcLoc loc);
Type *fe_char(bool unsigned_char);
Type *fe_builtin_va_list(void);
Type *fe_wchar(const FeOptions *options);
Type *fe_integer(unsigned bits,bool uns,unsigned rank);
/* Only the coincident binary64 representation needs a distinguishing
   floating rank; ordinary float/double and default x87 retain their IDs. */
enum { FE_FLOAT_LDOUBLE64_RANK = 1, FE_FLOAT_BF16 = 17 };
Type *fe_long_double(const FeOptions *);
Type *fe_basic(TypeKind kind,unsigned bits);
Type *fe_complex(Type *component);
bool fe_is_integer(Type *t);
static inline bool fe_is_bool(const Type *t) {
  return t->kind == TY_BOOL
      || (t->kind == TY_ENUM && t->base && t->base->kind == TY_BOOL);
}
static inline bool fe_has_truth(Type *t) {
  return fe_is_integer(t) || t->kind == TY_FLOAT || t->kind == TY_COMPLEX ||
  t->kind == TY_POSIT || t->kind == TY_PTR || t->kind == TY_NULLPTR;
}
Type *fe_usual(Type *a,Type *b);
Expr *p_expr(Parser *p);
Expr *p_typeof_expression(Parser *p);
Expr *p_assignment(Parser *p);
Expr *p_initializer(Parser *p,Type *t);
void p_check_constexpr(Parser *p,Expr *e);
Expr *p_object_initializer(Parser *p,Var *v);
Expr *p_convert(Expr *e,Type *t);
Expr *p_assign_value(Parser *p,Expr *e,Type *t);
Expr *p_value(Expr *e);
bool p_nested_designator(const Expr *e);
void p_require_complete_value(const Expr *e);
uint64_t p_const(Parser *p,Expr *e);
bool p_constant_complex_parts(Expr *e,Expr **real,Expr **imag);
bool p_is_ice(Expr *e);
bool p_expr_is_lvalue(const Expr *e);
bool p_const_truth(Parser *p,Expr *e);
bool p_try_integer_truth(Expr *e,bool *out);
bool p_try_integer_words(Expr *e,uint64_t *lo,uint64_t *hi);
long double p_const_real(Parser *p,Expr *e);
void p_quad_words(Parser *,Expr *,uint64_t *,uint64_t *);
uint16_t p_short_word(Parser *,Expr *,bool);
bool p_raw_real(Expr *e,uint64_t *bits,uint16_t *exp);
void p_const_words(Parser *p,Expr *e,uint64_t *lo,uint64_t *hi);
void p_static_init_words(Expr *e,uint64_t *lo,uint64_t *hi);
const char *p_use_label(Parser *p,Tok name);
void p_static_assertion(Parser *p);
void p_record_inline_storage(Parser *p,Type *type,SrcLoc loc,const char *name);
Stmt *p_stmt(Parser *p);
Stmt *p_stmt_expr_block(Parser *p);
Var *fe_parse(const Tokens *tokens,const FeOptions *options);
enum {
  SC_TYPEDEF = 1, SC_EXTERN = 2, SC_STATIC = 4, SC_TLS = 8, SC_CONSTEXPR = 16,
  SC_AUTO = 32, SC_INFER = 64, SC_INLINE = 128, SC_REGISTER = 256,
  SC_GNU_AUTO = 512
};
/* Shared reflection adapter (reflect.c): validates the resolved layout the
 * frontend already computed and exposes the psABI classification. */
#  if defined(AIR_ENABLE_REFLECTION)
void fe_reflect_start(void);
int fe_reflect_encode_section(uint8_t **out_buf, size_t *out_len);
#  endif
void fe_reflect_record(const Type *t,SrcLoc loc);
void fe_reflect_declaration(const Var *v);
int fe_reflect_abi(const Type *t,unsigned lanes[2]);
int fe_reflect_abi_memory(const Type *t);
#endif
