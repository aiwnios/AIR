#ifndef AIR_CLEAN_C_FRONTEND_H
#define AIR_CLEAN_C_FRONTEND_H

/* Reserved x86-native runtime helper for direct/indirect clear-cache calls. */
#define CIR_X64_CLEAR_CACHE "__air_c23_clear_cache_x64"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

/* Original source infrastructure; tokens own immutable, NUL-terminated spelling. */
#include "air/token.h"
typedef AirSourceLoc SrcLoc;
enum { FE_X64_CRC32=1, FE_X64_BMI=2, FE_X64_BMI2=4, FE_X64_FMA=8 };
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
typedef struct { Tok *data; size_t len,cap; } Tokens;
/* Semantic UTF-8 name may differ from its source spelling (a UCN). */
static inline const char *fe_spelling(Tok t) { return t.has_spelling?t.text+strlen(t.text)+1:t.text; }
typedef struct { const char **data; size_t len,cap; } Strs;
typedef enum {
  FE_TARGET_X86_64 = 0,
  FE_TARGET_AARCH64 = 1,
  FE_TARGET_RV64 = 2,
  FE_TARGET_S390X = 3,
  FE_TARGET_E2K = 4,
  FE_TARGET_AIRBC = 5,
  FE_TARGET_WASM32 = 6,
  FE_TARGET_WASM64 = 7
} FeTarget;
/* Optional, sparse source-structure observer. It owns no parser state and is
   never used by normal compilation. Ranges index the preprocessed token vector. */
typedef enum { FE_PARSE_DECL, FE_PARSE_STMT, FE_PARSE_BLOCK, FE_PARSE_CONTROL_BODY,
               FE_PARSE_RECORD, FE_PARSE_ENUM, FE_PARSE_INITIALIZER, FE_PARSE_LABEL, FE_PARSE_CASE, FE_PARSE_DO_TAIL, FE_PARSE_FILE_DECL, FE_PARSE_DECL_POINTER } FeParseRegionKind;
struct Stmt;
typedef void (*FeParseObserve)(void *ctx, FeParseRegionKind kind,
                               size_t first, size_t end, const struct Stmt *stmt);
typedef struct {
  bool c23,c2y,gnu,assembler_cpp,quiet,no_builtin_alloca,werror,hosted,plain_char_unsigned,short_wchar,short_enums,dump_macros,no_sse,no_sse2,keep_comments,auto_var_zero,strict_flex_arrays;
  bool assembler_i386,assembler_tune_i386,unsigned_bitfields,emit_pragmas;
  bool parse_target_pragmas, reject_fp_env_pragmas;
  bool march_avx, march_avx2, march_fma, march_bmi, march_bmi2, march_avx512;
  bool llvm_inline_policies; /* AIR LLVM preserves source function-suffix attrs */
  bool fp_contract; /* native single-expression contraction opt-in */
  bool x64_no_avx; /* prohibit descending to any AVX-state target option */
  bool no_math_errno; /* never implies permission to contract ordinary FP */
  bool posit_types; /* native C23 source types with a private by-value ABI */
  bool holyc; /* -std=holyc dialect mode; defaults to aiwnios-sysv on x86-64 */
  bool jit; /* --jit execution intent passed through driver/frontend */
  unsigned char x64_isa; /* initial command-line target, before file-scope pragmas */
  FeTarget target; /* target architecture: x86-64 (default), AArch64, RV64, s390x, E2K, AIRBC, Wasm32/64 */
  const char *sysroot; /* optional target sysroot for cross-target headers */
  const char *abi_spec; /* optional -mabi=<preset|custom> descriptor string */
  const char *tls_model_spec; /* optional -mtls-model=<model> override string */
  bool long_double_64; /* AMD64 SysV binary64 long double ABI */
  bool x64_default_ms_abi; /* C declarators only, not the ELF/runtime ABI. */
  signed char warn_expansion_to_defined, expansion_to_defined_severity;
  bool warn_undef, error_date_time, pedantic_errors, warn_pedantic;
  int warn_c11_c23; /* zero pedantic default, positive enabled, negative disabled */
  int warn_free_labels, free_label_severity; /* -1 disabled/warning, 0 inherit, 1 enabled/error */
  bool warn_missing_declarations, warn_missing_prototypes, warn_vla, no_attributes;
  bool warn_strict_prototypes;
  bool wall, wextra, preprocessed_linemarkers;
  signed char unused_group, unused_const; /* negative off; zero default; positive level */
  const char *diagnostic_main_file;
  int warn_implicit_int, implicit_int_severity, warn_return_type, return_type_severity;
  int warn_missing_param_type, missing_param_type_severity;
  int warn_old_style_definition; /* -1 disabled, 0 dialect default, 1 enabled */
  int strict_proto_severity, old_style_severity; /* -1 warning, 0 inherit, 1 error */
  bool no_warn_overflow,no_warn_switch_range,no_warn_varargs;
  int warn_c23_c2y; /* zero pedantic default, positive enabled, negative disabled */
  unsigned standard_year;
  unsigned pointer_bits; /* 0/64 = LP64, 32 = ILP32 (wasm32) */
  bool gnuc_custom;
  bool distinct_unreachable; /* opt-in native source CIR semantics */
  unsigned gnuc_version[3];
  int warn_implicit_function, implicit_function_severity;
  int gnu89_inline; /* zero dialect default, positive GNU, negative ISO */
  int asm_words; /* zero dialect default; positive GNU spellings; negative ISO only */
  unsigned attr_warn_on, attr_warn_off, attr_warn_group;
  Strs quote_dirs, include_dirs, system_dirs, defines, cli_macros, forced_includes, dependencies, embed_dirs, macro_prefix_maps;
  FeParseObserve parse_observe;
  void *parse_observe_ctx;
} FeOptions;
/* -fno-asm drops GNU keywords but cannot unreserve standard keywords.
   Double-underscore aliases are available independently of this option. */
static inline bool fe_bare_asm(const FeOptions *o) {
  return o&&(o->asm_words>0||(!o->asm_words&&o->gnu));
}
static inline bool fe_bare_inline(const FeOptions *o) {
  return !o||o->standard_year>=1999||fe_bare_asm(o);
}
static inline bool fe_bare_typeof(const FeOptions *o) {
  return !o||o->c23||fe_bare_asm(o);
}
static inline uint32_t fe_name_hash(const char *s) {
  uint32_t h=2166136261u;
  while (*s) h=(h^(unsigned char)*s++)*16777619u;
  return h;
}
void *fe_alloc(size_t bytes);
char *fe_copy(const char *text,size_t bytes);
extern char *fe_spell_cur, *fe_spell_end;
char *fe_spell_alloc_slow(size_t bytes);
/* Interned identifier record allocated inline in the spelling arena so hash,
 * length, and NUL-terminated bytes share one cache line, while the open-
 * addressed table holds 8-byte pointers (2x denser in L1/L2). Inlining the
 * first probe avoids a cross-TU call on ~90% of ASCII identifiers. */
typedef struct {
  uint32_t hash;
  uint32_t len;
  char text[];
} FeIdentEntry;
extern FeIdentEntry **fe_ident_tab;
extern size_t fe_ident_mask;
const char *fe_intern_ident_slow(const char *text,size_t bytes,uint32_t hash);
static inline const char *fe_intern_ident(const char *text,size_t bytes,uint32_t hash) {
  if (fe_ident_tab) {
    const FeIdentEntry *e = fe_ident_tab[(size_t)hash & fe_ident_mask];
    if (e && e->hash == hash && e->len == (uint32_t)bytes &&
        memcmp(e->text, text, bytes) == 0)
      return e->text;
  }
  return fe_intern_ident_slow(text, bytes, hash);
}
char *fe_read(const char *filename);
FILE *fe_open_output(const char *filename);
Tok *fe_grow_tokens(Tokens *v);
void fe_reserve_tokens(Tokens *v,size_t extra);
/* Inline the common non-growing token append so hot lex/pp loops stay local. */
static inline Tok *fe_append_token(Tokens *v) {
  return v->len<v->cap ? &v->data[v->len++] : fe_grow_tokens(v);
}
static inline void fe_push(Tokens *v,Tok t) { *fe_append_token(v)=t; }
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
  out[bytes]=0;
  return out;
}
/* For a fully parsed construct with a safe typed recovery, keep checking
   later source. The frontend must never emit after this diagnostic. */
void fe_semantic_error(SrcLoc loc,const char *fmt,...);
bool fe_semantic_failed(void);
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
  const char *text=t->text;
  if(!text)return false;
  if(text[0]==s[0])
    return !text[0] || (text[1]==s[1] && (!text[1] || !strcmp(text+2,s+2)));
  return t->kind==T_PUNCT &&
    (s[0]=='[' || s[0]==']' || s[0]=='{' || s[0]=='}' || s[0]=='#') &&
    fe_digraph_eq(text,s);
}
/* Borrow the token once, even for calls such as fe_eq(ts[i++], ","). */
#define fe_eq(t,s) fe_token_eq(&(t),(s))
static inline unsigned fe_posit_repr_builtin(Tok t,bool *into) {
  if(strncmp(t.text,"__builtin_air_posit",19))return 0;
  bool from=fe_eq(t,"__builtin_air_posit32_from_bits")||
            fe_eq(t,"__builtin_air_posit64_from_bits");
  if(!from&&!fe_eq(t,"__builtin_air_posit32_to_bits")&&
            !fe_eq(t,"__builtin_air_posit64_to_bits"))return 0;
  if(into)*into=from;
  return t.text[19]=='3'?32:64;
}
/* Lex has significant newlines and appends exactly one EOF. PP output no NL. */
/* Line-by-line lexer cursor so pp.c can stream clean non-directive lines
 * directly into the preprocessed output vector without materializing a
 * full-TU raw token array (~60 MiB saved on sqlite3.c). */
typedef struct {
  const char *path;
  const char *text;
  char *owned_text;
  size_t *line_off;
  size_t line_count, length, i, line, line_start, next_line;
  bool borrowed, assembler_cpp, keep_comments, eof;
} FeLexCursor;
void fe_lex_cursor_init(FeLexCursor *c, const char *path, const char *input,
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

enum { FE_DEPRECATED=1, FE_UNUSED_RESULT=2, FE_UNUSED_VARIABLE=4,
       FE_UNUSED_PARAMETER=8, FE_UNUSED_LABEL=16 };
typedef struct FeAttrs FeAttrs;
typedef enum { FE_VIS_NONE, FE_VIS_DEFAULT, FE_VIS_HIDDEN, FE_VIS_INTERNAL, FE_VIS_PROTECTED } FeVisibility;
struct FeAttrs { Tok cleanup; SrcLoc loc,gnu_const,nodiscard_at,noreturn_at,noipa_at,fallthrough_at,deprecated_at,maybe_unused_at; const char *deprecated,*nodiscard,*section,*alias; FeVisibility visibility; unsigned ctor_priority,dtor_priority; /* ELF priority plus one; zero is absent. */ bool packed,maybe_unused,used,retain,weak,always_inline,noinline,gnu_inline,uninitialized,returns_twice; };
typedef enum { ATTR_NONE, ATTR_DEPRECATED, ATTR_NODISCARD, ATTR_NORETURN, ATTR_FALLTHROUGH, ATTR_MAYBE_UNUSED, ATTR_SECTION, ATTR_USED, ATTR_RETAIN, ATTR_WEAK, ATTR_ALIAS, ATTR_ALWAYS_INLINE, ATTR_NOINLINE, ATTR_NOIPA, ATTR_GNU_INLINE, ATTR_UNINITIALIZED, ATTR_RETURNS_TWICE, ATTR_VISIBILITY, ATTR_GNU_CONST, ATTR_CLEANUP, ATTR_CONSTRUCTOR, ATTR_DESTRUCTOR, ATTR_LEGACY_DEPRECATED } FeAttrKind;
/* Shared by parsing and __has_c_attribute: do not advertise ignored tokens. */
static inline FeAttrKind fe_standard_attr(Tok t) {
  if (fe_eq(t,"deprecated") || fe_eq(t,"__deprecated__")) return ATTR_DEPRECATED;
  if (fe_eq(t,"nodiscard") || fe_eq(t,"__nodiscard__")) return ATTR_NODISCARD;
  if (fe_eq(t,"noreturn") || fe_eq(t,"__noreturn__") ||
      fe_eq(t,"_Noreturn") || fe_eq(t,"___Noreturn__")) return ATTR_NORETURN;
  if (fe_eq(t,"maybe_unused") || fe_eq(t,"__maybe_unused__")) return ATTR_MAYBE_UNUSED;
  return ATTR_NONE;
}

typedef enum { TY_VOID, TY_BOOL, TY_INT, TY_FLOAT, TY_PTR, TY_ARRAY, TY_FN, TY_STRUCT, TY_UNION, TY_ENUM, TY_NULLPTR, TY_COMPLEX, TY_VECTOR, TY_POSIT } TypeKind;
typedef struct Type Type;
typedef struct Field Field;
typedef struct FieldIndex FieldIndex;
typedef struct { Field *field; size_t ordinal; } FieldSlot;
typedef struct Var Var;
typedef struct Expr Expr;
typedef struct Stmt Stmt;
enum { FE_FN_REPRODUCIBLE=1, FE_FN_UNSEQUENCED=2 };
enum { FE_ADDR_FLAT, FE_ADDR_FS, FE_ADDR_GS };
struct Type {
  /* Group byte-sized properties before the naturally aligned type links. */
  TypeKind kind;
  unsigned size,align,bits,rank;
  unsigned float_family; /* 0 standard, otherwise _FloatN identity */
  bool uns,is_const,is_volatile,is_atomic,is_restrict,incomplete,vararg,prototype,is_plain_char;
  bool vla_star; /* complete, variable dimension with unspecified prototype bound */
  bool prototype_vla_star; /* [*] occurs in this function's own parameter scope */
  bool explicit_int_sign; /* signed keyword provenance, inherited by typedefs only */
  bool transparent_union; /* GNU: fixed parameter ABI is the first member. */
  bool ms_abi, explicit_x64_abi;
  unsigned char address_space; /* Object storage, not the value of a pointer. */
  unsigned char fn_effects; /* Observed attribute metadata, not optimization facts. */
  bool old_style; /* function definition uses default-promoted legacy ABI */
  bool enum_fixed; /* Explicit underlying type, including a forward declaration. */
  bool structural_tag;
  bool posit_signature; /* private ABI: scalar posit return or parameter */
  Type *base; /* pointer/array element or function result */
  size_t count; /* constant array length */
  Expr *vla_count; /* evaluated bound of this array dimension, if any */
  Expr *typeof_operand; /* a variably modified expression evaluated with this type */
  Var *params; /* function parameter declarations, parameter order */
  Field *fields;
  FieldIndex *field_index; /* Direct lookup for wide records without promoted names. */
  Type *tag_identity; const char *tag_name;
  FeAttrs *tag_attrs; /* Canonical tagged entity, not a type qualifier. */
};
static inline bool fe_vla_dimension(const Type *t) {
  return t->kind==TY_ARRAY&&(t->vla_count||t->vla_star);
}
struct Field { const char *name; Type *type; size_t offset; unsigned bit_width,bit_offset,alignment;
  /* Only inspected while completing a record: keep deferred layout input with
     the field, not in a second pointer-linked allocation. Fits LP64 padding. */
  struct { unsigned char pack,align_log_plus_1; bool bit,packed; } pending;
  Field *next; FeAttrs *attrs; };
/* An unnamed scalar member is a layout-only bit-field. Anonymous
   structs/unions remain real subobjects and participate in initialization. */
static inline bool fe_field_is_padding(const Field *f) {
  return !f->name && f->type->kind!=TY_STRUCT && f->type->kind!=TY_UNION;
}
typedef enum { V_OBJECT,V_FUNCTION,V_TYPEDEF,V_ENUM,V_MODULE_ASM,V_GLOBAL_RSP,V_AUTO_PENDING } VarKind;
struct Var {
  /* Keep the common declaration/type/identity links together; rare payloads follow. */
  VarKind kind; unsigned unused_check;
  const char *name; Type *type; SrcLoc loc;
  Var *next; /* declarations, locals, or parameters */
  FeAttrs *attrs;
  Var *locals; /* function local declarations, excludes parameters */
  Var *lexical_owner; /* automatic object's function, or nested function's parent */
  uint64_t enum_value,enum_value_hi;
  SrcLoc tls_definition_loc; /* first non-tentative C23 TLS definition */
  Type *declared_param_type; /* before array/function parameter adjustment */
  Type *definition_type; /* actual formal parameter objects, not a prior prototype */
  Stmt *body; Expr *initializer;
  const char *asm_name; /* optional linkage spelling, independent of C lookup */
  const char *register_name; /* GNU block-scope asm register, or canonical RSP spelling for V_GLOBAL_RSP */
  Var *cleanup_fn; /* GNU cleanup: direct function taking this automatic object's address */
  Var *link_alias; /* validated GNU alias target (no storage or body on the alias) */
  unsigned capture_slot,capture_count; /* one-based object slot; count on its owning function */
  unsigned link_alignment; bool referenced,inline_hint,native_live,block_static;
  bool defined,local,internal,external,tls,is_constexpr,checking_constexpr_initializer,auto_zero;
  bool inline_definition,inline_def_gnu,inline_def_extern,inline_file_external,inline_only;
  bool has_nested; /* this definition needs a private enclosing frame */
  unsigned char x64_isa; /* function target ISA permissions, independent of macros */
  bool parameter_register; /* spelling on the definition, for va_start diagnostics */
  bool inferred_vm; /* capture the initializer's variable type after evaluating it */
  unsigned char native_truth,truth_writes; /* uniform integer truth after a dominating write */
  bool truth_seen,truth_dominated;
  bool ieee_fma_builtin; /* explicit primitive, only when errno is not required */
  bool native_immediate_alias; /* entry local used only as a proven asm immediate */
  bool cir_addr_taken;       /* #1: AST proved address taken / escaped / opaque */
  bool cir_mutated_or_addr;  /* #1: written after init, addr-taken, or opaque */
  bool cir_direct_scalar;    /* #1: bound directly to SSA value (no CIR_LOCAL) */
};
/* Derived posit object types are not admitted yet. A function can carry
   a posit only in its immediate result and fixed by-value parameters. */
static inline bool fe_posit_signature(const Type *t) {
  return t&&t->kind==TY_FN&&t->posit_signature;
}
typedef enum {
  X_INT,X_FLOAT,X_COMPLEX_VALUE,X_STRING,X_VAR,X_CAST,X_ADDR,X_DEREF,X_FIELD,X_CALL,X_INDEX,
  X_NEG,X_BNOT,X_NOT,X_ADD,X_SUB,X_MUL,X_DIV,X_MOD,X_SHL,X_SHR,X_AND,X_XOR,X_OR,
  X_LT,X_LE,X_GT,X_GE,X_EQ,X_NE,X_LAND,X_LOR,X_COMMA,X_ASSIGN,X_COND,
  X_PREINC,X_PREDEC,X_POSTINC,X_POSTDEC,X_INIT_LIST,X_STMT_EXPR,X_VLA_SIZE,X_VLA_COUNT,X_NESTED_TYPE_REF,X_ATOMIC,X_UNREACHABLE,X_LABEL_ADDR,X_BIT_INTRINSIC,X_OVERFLOW,X_VA_START,X_VA_COPY,X_VA_END,X_VA_ARG,X_MEM_BUILTIN,X_CLEAR_PADDING,X_PREFETCH,X_FRAME_ADDRESS,X_RETURN_ADDRESS,X_ALLOCA,X_ABORT,X_X64_PAUSE,X_X64_COUNTER,X_X64_ROTATE,X_X64_FLAGS,X_X64_CARRY,X_X64_BMI,X_X64_CRC32,X_ISNAN,X_ISFINITE,X_SIGNBIT,X_INVALID_LITERAL,X_GNU_SETJMP,X_GNU_LONGJMP,
  X_VECTOR_CMP, X_VECTOR_MOVEMASK, X_VECTOR_SHR_BYTES, X_VECTOR_BITWISE, X_VECTOR_MOVNTDQ,
  X_POSIT_ARITH, X_POSIT_NEG, X_POSIT_CMP, X_POSIT_MATH, X_POSIT_STRING, X_FABS, X_ISINF, X_ABS, X_FPCLASSIFY, X_SOURCE_UNREACHABLE
} ExprKind;
enum { FE_ATOMIC_GNU_FETCH=1, FE_ATOMIC_FETCH_NEW=2 };
typedef struct FeNoDiscard FeNoDiscard;

/* Keep the expression header and child links together (no long double padding): X_FLOAT stores raw
   IEEE/10B x87 bits in integer/real_exponent, nodiscard metadata lives out-of-line
   on X_CALL, and mutually exclusive AST payloads share a 16-byte union. */
struct Expr {
  uint8_t kind; /* ExprKind */
  bool ordinary_alloca:1,constexpr_literal:1;
  bool fp_implicit_cast:1; /* same-precision arithmetic conversion, no cast boundary */
  bool posit_bits:1; /* X_CAST: bit-preserving posit representation boundary. */
  bool non_lvalue_initializer:1; /* GNU cast to union, not a compound literal. */
  bool register_compound:1; /* register compound literal or its indexed subobject. */
  bool real_raw:1; /* X_FLOAT: raw NaN payload bits; X_CLEAR_PADDING: volatile flag */
  bool static_const_definition_seen:1; /* X_VAR: initialized definition visible at this use. */
  uint16_t real_exponent; /* X_FLOAT: x87 sign/exponent */
  uint16_t posit_op; /* X_POSIT_MATH: elementary function selector */
  Type *type;
  Expr *a,*b,*next; /* next is argument/initializer list; call a=callee,b=args */
  SrcLoc loc;
  const Expr *range_init; /* shared immutable value recipe for a GNU range */
  size_t index; /* position of this node in its parent aggregate initializer */
  union {
    struct { uint64_t integer; union { Expr *c; const char *int_bytes; uint64_t real_hi; }; };
    struct { const char *str_bytes; size_t len; };
    struct { Var *var; const char *label_name; };
    struct { union { Field *field; const char *pad_mask; }; Type *of_type; };
    Stmt *statements;
    FeNoDiscard *nodiscard;
    const int32_t *fpclasses;
  };
};
/* Payload members overlap in the union; only these kinds own a third child. */
static inline bool fe_expr_has_c(ExprKind k) {
  return k==X_COND || k==X_ASSIGN || k==X_OVERFLOW || k==X_MEM_BUILTIN;
}
static inline Expr *fe_expr_c(const Expr *e) {
  return fe_expr_has_c((ExprKind)e->kind) ? e->c : NULL;
}
/* Union payload accessors: return NULL unless the kind owns that member,
   so traversal never interprets an overlapping payload as a child or type. */
static inline Type *fe_expr_of_type(const Expr *e) {
  return (e->kind==X_CAST || e->kind==X_VLA_SIZE || e->kind==X_VLA_COUNT ||
          e->kind==X_INIT_LIST || e->kind==X_CLEAR_PADDING || e->kind==X_X64_CARRY) ? e->of_type : NULL;
}
static inline Stmt *fe_expr_statements(const Expr *e) {
  return e->kind==X_STMT_EXPR ? e->statements : NULL;
}
static inline Field *fe_expr_field(const Expr *e) {
  return (e->kind==X_FIELD || e->kind==X_INIT_LIST) ? e->field : NULL;
}
typedef struct FeAsmArg FeAsmArg;
struct FeAsmArg { const char *name,*constraint; Expr *expr; FeAsmArg *next; };
typedef struct {
  const char *text; bool extended,is_volatile; FeAsmArg *outputs,*inputs; Strs clobbers,labels,label_spellings;
} FeAsm;
typedef enum { S_EMPTY,S_BLOCK,S_EXPR,S_DECL,S_RETURN,S_IF,S_WHILE,S_DO,S_FOR,S_BREAK,S_CONTINUE,S_GOTO,S_LABEL,S_SWITCH,S_CASE,S_DEFAULT,S_ASM } StmtKind;
struct Stmt {
  /* Keep flags in the natural alignment gap after kind. */
  StmtKind kind;
  bool lexical_scope; /* S_BLOCK with braces or an iteration scope; not a declaration group */
  bool address_taken; /* reference through GNU &&label */
  bool case_empty; /* still reachable by fallthrough, not by switch selection */
  bool explicit_fallthrough; /* validated C23 null statement */
  SrcLoc loc; Stmt *next,*body,*other,*initial;
  Expr *expr,*step; Var *var; const char *label;
  const Stmt *named_target; /* enclosing loop/switch for C2Y break or continue */
  FeAsm *assembly;
};
typedef struct Scope Scope;
enum { FE_TYPE_SLOTS=128 };
typedef struct {
  const Tok *toks; size_t pos,len; const FeOptions *options;
  Tok eof;
  Scope *scope; Var *globals,*function;
  bool extension_expression, no_emit_static_compound;
  unsigned auto_initializer_depth,constexpr_initializer_depth,prototype_depth;
  unsigned expression_depth;
  unsigned nested_typeof_depth,nested_typeof_refs;
  /* Calls whose result carries [[nodiscard]]; the post-parse discarded-value
     check is pure overhead when a function has none. */
  unsigned nodiscard_calls;
  bool prototype_has_star;
  unsigned char type_index[FE_TYPE_SLOTS];
} Parser;
void p_init_type_words(Parser *p);
void p_pedantic(Parser *p, SrcLoc at, const char *message);
void p_c11_compat(Parser *p, SrcLoc at, const char *message);
/* Keep lookahead addressable without a copy of the full token. */
static inline const Tok *p_current(const Parser *p) {
  return p->pos<p->len ? &p->toks[p->pos] : &p->eof;
}
#define p_peek(p) (*p_current(p))
/* Preprocessing tokens (and attribute tokens) keep their own rules. Only
   reject these spellings when a C identifier is required after expansion. */
static inline bool p_c23_literal_name(const Parser *p, Tok t) {
  if(t.kind!=T_IDENT||(p->options&&!p->options->c23))return false;
  switch(t.text[0]){
  case 't':return fe_eq(t,"true");
  case 'f':return fe_eq(t,"false");
  case 'n':return fe_eq(t,"nullptr");
  default:return false;
  }
}
static inline void p_check_c23_identifier(const Parser *p, Tok t) {
  if(p_c23_literal_name(p,t))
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
Type *fe_reapply_decl_attrs(Type *type,Type *placeholder);
Type *fe_default_arg_type(Type *type);
Type *p_typespec(Parser *p,unsigned *storage);
Type *p_typespec_literal(Parser *p,unsigned *storage);
bool p_legacy_identifier(Parser *p,Tok token);
Type *p_typespec_attrs(Parser *p,unsigned *storage,FeAttrs **attrs);
Type *p_declarator_attrs(Parser *p,Type *base,const char **name,bool abstract,FeAttrs **attrs);
Type *p_parameter_declarator(Parser *p,Type *base,const char **name,bool abstract,FeAttrs **attrs);
Type *p_declarator(Parser *p,Type *base,const char **name, bool abstract);
Type *p_typename(Parser *p);
Type *p_post_attributes(Parser *p,Type *type,FeAttrs **attrs);
int fe_unused_const_level(const FeOptions *o);
bool fe_attr_option(FeOptions *options,const char *flag);
bool fe_attr_enabled(const FeOptions *options,unsigned category);
void fe_attr_parse(Parser *p,FeAttrs **attrs,FeAttrKind kind,Tok name);
void fe_attr_type_alias(Parser *p,Tok name);
void fe_attr_ignored(Parser *p,Tok scope,Tok name);
void fe_attr_merge(FeAttrs **out,FeAttrs *a);
typedef enum { ATTR_OBJECT, ATTR_FUNCTION, ATTR_TYPEDEF, ATTR_MEMBER,
               ATTR_ENUMERATOR, ATTR_TAG_DEF, ATTR_TAG_DECL, ATTR_LABEL,
               ATTR_TYPE_ONLY, ATTR_STATEMENT, ATTR_NULL_STATEMENT, ATTR_FILE_ATTR_DECL } FeAttrTarget;
void fe_attr_validate(Parser *p,FeAttrs *a,FeAttrTarget target);
void fe_attr_deprecated(Parser *p,FeAttrs *a,Tok use);
FeAttrs *fe_tag_attrs(Type *t);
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
enum { FE_FLOAT_LDOUBLE64_RANK=1, FE_FLOAT_BF16=17 };
Type *fe_long_double(const FeOptions *);
Type *fe_basic(TypeKind kind,unsigned bits);
Type *fe_complex(Type *component);
bool fe_is_integer(Type *t);
static inline bool fe_is_bool(const Type *t) {
  return t->kind==TY_BOOL||(t->kind==TY_ENUM&&t->base&&t->base->kind==TY_BOOL);
}
static inline bool fe_has_truth(Type *t) {
  return fe_is_integer(t)||t->kind==TY_FLOAT||t->kind==TY_COMPLEX||
    t->kind==TY_POSIT||t->kind==TY_PTR||t->kind==TY_NULLPTR;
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
enum { SC_TYPEDEF=1, SC_EXTERN=2, SC_STATIC=4, SC_TLS=8, SC_CONSTEXPR=16, SC_AUTO=32, SC_INFER=64, SC_INLINE=128, SC_REGISTER=256, SC_GNU_AUTO=512 };
/* Shared reflection adapter (reflect.c): validates the resolved layout the
 * frontend already computed and exposes the psABI classification. */
#if defined(AIR_ENABLE_REFLECTION)
void fe_reflect_start(void);
int fe_reflect_encode_section(uint8_t **out_buf, size_t *out_len);
#endif
void fe_reflect_record(const Type *t,SrcLoc loc);
void fe_reflect_declaration(const Var *v);
int fe_reflect_abi(const Type *t,unsigned lanes[2]);
int fe_reflect_abi_memory(const Type *t);
#endif
