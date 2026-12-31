/* Type construction and declarator reading for AIR's native C frontend. */
#include "fe.h"
#include <limits.h>
#include <stdlib.h>
#include <string.h>

static Type *type_new(TypeKind kind, unsigned size, unsigned align) {
  /* Type identities escape into the AST. Take fresh zeroed slots from
     stable blocks, including for types later qualified or completed. */
  static Type *next;
  static unsigned left;
  if (!left) {
    left = 256;
    next = fe_alloc(left*sizeof *next);
  }
  Type *t = next++;
  --left;
  t->kind = kind;
  t->size = size;
  t->align = align;
  t->bits = size*CHAR_BIT;
  return t;
}

Type *fe_integer(unsigned bits, bool uns, unsigned rank) {
  /* _BitInt objects use a power-of-two container in this LP64 ABI. */
  unsigned size = 1;
  while (size < (bits+7)/8 && size<=UINT_MAX/2) size *= 2;
  /* The AMD64 psABI stores bit-precise values over 64 bits as an array
     of 64-bit limbs. __int128 is different: its required alignment is 16. */
  unsigned maxalign = rank ? 16 : 8;
  Type *t = type_new(TY_INT,size,size>maxalign?maxalign:size);
  t->bits = bits;
  t->rank = rank;
  t->uns = uns;
  return t;
}

Type *fe_char(bool uns) {
  Type *t = fe_integer(8,uns,1);
  t->is_plain_char = true;
  return t;
}

Type *fe_wchar(const FeOptions *o) {
  if (o && o->short_wchar) return fe_integer(16, true, 2);
  /* Linux AAPCS64 defines wchar_t as unsigned int; x86-64 and RV64 use int. */
  return fe_integer(32, o && o->target == FE_TARGET_AARCH64, 3);
}

static unsigned fe_pointer_bits = 64;
static FeTarget fe_current_target = FE_TARGET_X86_64;

void fe_set_pointer_width(unsigned bits) {
  fe_pointer_bits = bits == 32 ? 32 : 64;
}
unsigned fe_pointer_width(void) {
  return fe_pointer_bits;
}
void fe_set_target(FeTarget target) {
  fe_current_target = target;
}

Type *fe_basic(TypeKind k,unsigned bits) {
  switch (k) {
    case TY_INT : return fe_integer(bits,false,bits<=8?1:bits<=16?2:bits<=32?3:bits<=64?4:6);
    case TY_BOOL : {
      Type *t = type_new(k,1,1);
      t->bits = 1;
      t->uns = true;
      return t;
    }
    case TY_FLOAT : {
      unsigned n = bits <= 16 ? 2 : bits <= 32 ? 4 : bits <= 64 ? 8 : 16;
      Type *t = type_new(k,n,n);
      t->bits = bits;
      return t;
    }
    case TY_VOID : case TY_FN : {
      Type *t = type_new(k,0,1);
      t->incomplete = k == TY_VOID;
      return t;
    }
    case TY_NULLPTR : case TY_PTR :
    return type_new(k, fe_pointer_bits / 8, fe_pointer_bits / 8);
    case TY_POSIT : {
      if (bits!=32&&bits!=64)fe_error((SrcLoc){0},"invalid internal posit width");
      return type_new(k,bits/8,bits/8);
    }
    default : return type_new(k,0,1);
  }
}
Type *fe_long_double(const FeOptions *options) {
  bool binary64 = options && options->long_double_64;
  Type *t = fe_basic(TY_FLOAT,binary64?64:80);
  if (binary64)t->rank = FE_FLOAT_LDOUBLE64_RANK;
  return t;
}
Type *fe_complex(Type *component) {
  Type *t = type_new(TY_COMPLEX,2*component->size,component->align);
  t->base = component;
  t->bits = 2*component->bits;
  return t;
}
Type *fe_ptr(Type *base) {
  Type *t = fe_basic(TY_PTR,fe_pointer_bits);
  t->base = base;
  return t;
}
Type *fe_builtin_va_list(void) {
  static Type *lists[FE_TARGET_WASM64 + 1];
  FeTarget target = fe_current_target;
  if (target > FE_TARGET_WASM64) target = FE_TARGET_X86_64;
  if (lists[target]) return lists[target];
  Type *ptr = fe_ptr(fe_basic(TY_VOID, 0));
  if (target == FE_TARGET_AARCH64) {
    /* AAPCS64 __va_list: stack, gr_top, vr_top, gr_offs, vr_offs. */
    Type *rec = type_new(TY_STRUCT, 32, 8);
    fe_type_set_tag(rec, rec, "__va_list");
    Type *i32 = fe_integer(32, true, 3);
    const char *const names[] = {
      "__stack", "__gr_top", "__vr_top", "__gr_offs", "__vr_offs"
    };
    Field **next = &rec->fields;
    for (unsigned j = 0; j < 5; j++) {
      Field *f = fe_ast_alloc(sizeof *f);
      *f = (Field){
        .name = names[j], .type = j < 3 ? ptr : i32,
        .offset = j < 3 ? j * 8u : 24u +(j - 3u) * 4u
      };
      *next = f;
      next = &f->next;
    }
    return lists[target] = rec;
  }
  if (target == FE_TARGET_RV64)
  /* LP64D va_list is a pointer to the next argument slot. */
  return lists[target] = ptr;
  /* SysV AMD64 psABI, as an array (not pointer or bare record). The array
     reliably adjusts to a cursor pointer at a function parameter. */
  Type *cursor = type_new(TY_STRUCT,24,8);
  fe_type_set_tag(cursor,cursor,"__va_list_tag");
  Type *u32 = fe_integer(32,true,3);
  const char *const names[] = {
    "gp_offset", "fp_offset", "overflow_arg_area", "reg_save_area"
  };
  Field **next = &cursor->fields;
  for (unsigned j=0;j<4;j++) {
    Field *f = fe_ast_alloc(sizeof *f);
    *f = (Field){
      .name = names[j], .type = j < 2 ? u32 : ptr,
      .offset = j < 2 ? j*4 : 8+(j-2)*8
    };
    *next = f;
    next = &f->next;
  }
  lists[target] = type_new(TY_ARRAY,24,8);
  lists[target]->base = cursor;
  lists[target]->count = 1;
  return lists[target];
}
bool fe_is_integer(Type *t) {
  return t && (t->kind == TY_INT || t->kind == TY_BOOL || t->kind == TY_ENUM);
}
static Type *promote(Type *t) {
  if (t->kind==TY_ENUM && t->base) t = t->base;
  if (t->kind==TY_BOOL || (t->kind==TY_INT && t->rank && t->rank<3)) return fe_integer(32,false,3);
  return t;
}
Type *fe_usual(Type *a,Type *b) {
  if (a->kind==TY_COMPLEX||b->kind==TY_COMPLEX)return fe_complex(fe_usual(a->kind==TY_COMPLEX?a->base:a,b->kind==TY_COMPLEX?b->base:b));
  if (a->kind==TY_FLOAT || b->kind==TY_FLOAT) {
    if (a->kind!=TY_FLOAT) return b;
    if (b->kind!=TY_FLOAT) return a;
    if (a->bits==16&&b->bits==16&&a->float_family!=b->float_family)
    return a->float_family == FE_FLOAT_BF16 ? b : a;
    if (a->bits==b->bits&&(a->rank||b->rank)) {
      /* Explicit _Float64 ranks above a standard type of the same
         format, while long double ranks above double and _Float32x. */
      if (a->float_family==64||b->float_family==64)return a->float_family == 64
          ? a : b;
      return a->rank >= b->rank ? a : b;
    }
    return a->bits >= b->bits ? a : b;
  }
  a = promote(a);
  b = promote(b);
  /* Rank first follows precision, then distinguishes same-width long/long
     long and prefers a standard type over same-width _BitInt. */
  if (a->bits < b->bits || (a->bits==b->bits && a->rank < b->rank)) {
    Type *tmp = a;
    a = b;
    b = tmp;
  }
  if (a->uns==b->uns || a->uns || a->bits>b->bits) return a;
  return fe_integer(a->bits,true,a->rank);
}

#define eq fe_eq
static bool oneof(Tok t,const char *const *words) {
  for (;*words;words++) if (eq(t,*words)) return true;
  return false;
}
typedef struct FunctionEffectAttr FunctionEffectAttr;
struct FunctionEffectAttr {
  Tok token;
  FunctionEffectAttr *next;
};
typedef struct {
  unsigned alignment, unaltered_alignment, standard_alignment, vector_bytes,
      vector_align;
  bool packed, type_alias;
  Tok mode, transparent, call_abi, standard_align, gnu_effect_at, vector_at;
  FunctionEffectAttr *standard_effect_at, *leading_effect_at;
  unsigned standard_effects, gnu_effects;
  FeAttrs *diagnostics;
  Type *introduced_tag;
  SrcLoc tag_loc;
  bool defines_tag, fixed_enum_spec, fixed_enum_body;
} Attrs;
static bool gnu_attribute(Parser *p) {
  return eq(p_peek(p),"__attribute__") || eq(p_peek(p),"__attribute");
}
static bool attr_start(Parser *p) {
  /* Only GNU's leading underscore, a bracket, or its <: digraph can
     introduce attributes. Most declarator lookaheads are ordinary names
     or punctuation, so avoid repeated full token comparisons there. */
  const char *s = p_peek(p).text;
  if (!s) return false;
  if (s[0]=='_') return gnu_attribute(p);
  return (s[0]=='[' || s[0]=='<') && fe_has_brackets(p);
}
/* GNU accepts both name and __name__. Normalize the comparison span
   once per attribute, keeping the original token for diagnostics. */
typedef struct {
  const char *text;
  size_t len;
} AttrName;
static AttrName attribute_name(Tok t) {
  const char *s = t.text;
  size_t n = strlen(s);
  if (n>=4 && s[0]=='_' && s[1]=='_' && s[n-2]=='_' && s[n-1]=='_') {
    s += 2;
    n -= 4;
  }
  return (AttrName){s, n};
}
static inline bool attr_matches(AttrName name,const char *s,size_t len) {
  return name.len == len && !memcmp(name.text,s,len);
}
#define attr_is(name,word) attr_matches((name),"" word,sizeof(word)-1)
#define attr_name(t,word)  attr_is(attribute_name(t),word)
static void expect_alignment(Attrs *a,Tok at,uint64_t n) {
  if (n>UINT_MAX || (n && (n & (n-1))))fe_error(at.loc,"alignment must be zero or a power of two");
  if (n>a->alignment)a->alignment = (unsigned)n;
}
static uint64_t constant(Parser *p);
typedef enum { ALIAS_DECL, ALIAS_BRACKET_TYPE, ALIAS_TYPE } AliasSite;
/* Legacy GNU syntax may attach aliases and deprecation to the declaration
   from specifier or suffix positions where bracket attributes name a type. */
static void parse_attributes(Parser *p,Attrs *a,bool gnu_only,bool *nonempty,FeAttrs **legacy,AliasSite alias_site) {
  while (gnu_only?gnu_attribute(p):attr_start(p)) {
    bool bracket = fe_has_brackets(p);
    if (bracket) {
      if (!p->extension_expression)
      fe_c23_extension(p->options,p_peek(p).loc,"'[[]]' attributes");
      p_expect(p,"[");
      p_expect(p,"[");
    }
    else {
      p_next(p);
      p_expect(p,"(");
      p_expect(p,"(");
    }
    while (!eq(p_peek(p),bracket?"]":")")) {
      if (p_accept(p,","))continue;
      Tok w = p_next(p);
      if (w.kind!=T_IDENT)fe_error(w.loc,"expected attribute name");
      if (nonempty)*nonempty = true;
      bool foreign = false, vendor = !bracket;
      Tok scope = {0};
      if (p_accept(p,"::")) {
        scope = w;
        vendor = attr_name(w,"gnu");
        foreign = !vendor;
        w = p_next(p);
        if (w.kind!=T_IDENT)fe_error(w.loc,"expected attribute identifier after '::'");
      }
      AttrName name = attribute_name(w);
      if ((vendor||(scope.text&&attr_name(scope,"clang")))&&attr_is(name,"musttail"))
      fe_error(w.loc,"musttail must be a standalone attribute immediately before return");
      FeAttrKind standard = bracket && !vendor && !foreign ? fe_standard_attr(w) : ATTR_NONE;
      if (standard)fe_attr_parse(p,&a->diagnostics,standard,w);
      else if (vendor && attr_is(name,"deprecated"))
      fe_attr_parse(p,bracket?&a->diagnostics:legacy,bracket?ATTR_DEPRECATED:ATTR_LEGACY_DEPRECATED,w);
      else if (bracket&&!vendor&&!foreign&&attr_is(name,"fallthrough"))
      fe_attr_parse(p,&a->diagnostics,ATTR_FALLTHROUGH,w);
      else if (bracket && vendor && attr_is(name,"const"))fe_attr_parse(p,&a->diagnostics,ATTR_GNU_CONST,w);
      else if (vendor && attr_is(name,"unused"))fe_attr_parse(p,&a->diagnostics,ATTR_MAYBE_UNUSED,w);
      else if (vendor && attr_is(name,"cleanup"))fe_attr_parse(p,&a->diagnostics,ATTR_CLEANUP,w);
      else if (vendor && attr_is(name,"used"))fe_attr_parse(p,&a->diagnostics,ATTR_USED,w);
      else if (vendor && attr_is(name,"retain"))fe_attr_parse(p,&a->diagnostics,ATTR_RETAIN,w);
      else if (vendor && attr_is(name,"section"))fe_attr_parse(p,&a->diagnostics,ATTR_SECTION,w);
      else if (vendor && attr_is(name,"weak"))fe_attr_parse(p,&a->diagnostics,ATTR_WEAK,w);
      else if (vendor && attr_is(name,"alias")) {
        if (alias_site==ALIAS_TYPE||(bracket&&alias_site==ALIAS_BRACKET_TYPE))fe_attr_type_alias(p,w);
        else fe_attr_parse(p,bracket?&a->diagnostics:legacy,ATTR_ALIAS,w);
      }
      else if (vendor && attr_is(name,"visibility"))fe_attr_parse(p,&a->diagnostics,ATTR_VISIBILITY,w);
      else if (vendor && attr_is(name,"uninitialized"))fe_attr_parse(p,&a->diagnostics,ATTR_UNINITIALIZED,w);
      else if (vendor && attr_is(name,"returns_twice"))fe_attr_parse(p,&a->diagnostics,ATTR_RETURNS_TWICE,w);
      else if (vendor && attr_is(name,"constructor"))fe_attr_parse(p,&a->diagnostics,ATTR_CONSTRUCTOR,w);
      else if (vendor && attr_is(name,"destructor"))fe_attr_parse(p,&a->diagnostics,ATTR_DESTRUCTOR,w);
      else if (vendor && attr_is(name,"gnu_inline"))fe_attr_parse(p,&a->diagnostics,ATTR_GNU_INLINE,w);
      else if (vendor && attr_is(name,"hot"))fe_attr_parse(p,&a->diagnostics,ATTR_HOT,w);
      else if (vendor && attr_is(name,"cold"))fe_attr_parse(p,&a->diagnostics,ATTR_COLD,w);
      else if (vendor && attr_is(name,"noinline"))fe_attr_parse(p,&a->diagnostics,ATTR_NOINLINE,w);
      else if (vendor && attr_is(name,"noipa"))fe_attr_parse(p,&a->diagnostics,ATTR_NOIPA,w);
      else if (vendor && attr_is(name,"always_inline"))fe_attr_parse(p,&a->diagnostics,ATTR_ALWAYS_INLINE,w);
      else if (vendor && attr_is(name,"target"))fe_attr_x64_target(p,&a->diagnostics,w);
      else if (vendor && attr_is(name,"address_space"))
      fe_error(w.loc,"address_space attribute is unsupported; use __seg_fs or __seg_gs for x86 named address spaces");
      else if (vendor && attr_is(name,"transparent_union"))a->transparent = w;
      else if (vendor && (attr_is(name,"ms_abi")||attr_is(name,"sysv_abi")||attr_is(name,"preserve_none"))) {
        if (p_accept(p,"("))
        fe_error(w.loc,"'%s' calling convention attribute does not take arguments",w.text);
        if (attr_is(name,"preserve_none")&&(!p->options||!p->options->native_musttail))
        fe_error(w.loc,"preserve_none requires the native x86-64 SysV scalar ABI");
        if (a->call_abi.text&&(attr_name(a->call_abi,"ms_abi")!=attr_is(name,"ms_abi")||
                             attr_name(a->call_abi,"preserve_none")!=attr_is(name,"preserve_none")))
        fe_error(w.loc,"conflicting ms_abi and sysv_abi attributes");
        a->call_abi = w;
      }
      else if (vendor && attr_is(name,"packed"))a->packed = true;
      else if (vendor && attr_is(name,"aligned")) {
        uint64_t n = 16;
        if (p_accept(p,"(")) {
          n = constant(p);
          p_expect(p,")");
        }
        expect_alignment(a,w,n);
      } else if (vendor && attr_is(name,"mode")) {
        p_expect(p,"(");
        a->mode = p_next(p);
        p_expect(p,")");
        if (attr_name(a->mode,"V4SF")&&(!p->options||p->options->no_sse||p->options->no_sse2))
        fe_error(w.loc,"mode V4SF requires native SSE vector support");
      } else if (vendor && attr_is(name,"vector_size")) {
        p_expect(p,"(");
        uint64_t size = constant(p);
        p_expect(p,")");
        if ((size!=8&&size!=16&&size!=32&&size!=64)||!p->options||
           (size>16&&fe_current_target!=FE_TARGET_X86_64)||p->options->no_sse||p->options->no_sse2)
        fe_error(w.loc,"native vector_size requires 8/16 bytes with SSE or 32/64-byte storage on x86-64 SysV");
        /* GCC supports declaring storage for wide vectors even at SSE2,
           e.g. the dynamic linker's audit ABI. Value operations still
           require the corresponding ISA. Match baseline SysV alignment. */
        unsigned features = p->function
            ? p->options->x64_subfeatures : p->pragma_xfeatures;
        unsigned limit = (features&(1u << FE_XF_AVX512F)) ? 64 :
        (features&(1u << FE_XF_AVX)) ? 32 : 16;
        a->vector_at = w;
        a->vector_bytes = (unsigned)size;
        a->vector_align = size < limit ? (unsigned)size : limit;
      } else if (!foreign&&(attr_is(name,"reproducible")||attr_is(name,"unsequenced"))) {
        /* Retain the attached type property without making an optimizer
           assumption about bodies or calls. Placement is checked below. */
        Tok paren = p_peek(p);
        bool unsequenced = attr_is(name,"unsequenced");
        if (p_accept(p,"(")) {
          const char *effect = unsequenced ? "unsequenced" : "reproducible";
          fe_semantic_error(paren.loc,"'%s' attribute does not take any arguments",effect);
          Tok arg = p_peek(p);
          if (!eq(arg,")"))fe_semantic_error(arg.loc,"expected ')' before attribute argument '%s'",arg.text);
          p_skip_attr_args(p);
        } else if (vendor) {
          a->gnu_effects |= unsequenced
              ? FE_FN_UNSEQUENCED : FE_FN_REPRODUCIBLE;
          a->gnu_effect_at = w;
        } else {
          a->standard_effects |= unsequenced
              ? FE_FN_UNSEQUENCED : FE_FN_REPRODUCIBLE;
          FunctionEffectAttr *at = fe_ast_alloc(sizeof *at);
          /* Retain every spelling site for required diagnostics, even
             when duplicate valid attributes denote a single type effect. */
          w.text = unsequenced ? "unsequenced" : "reproducible";
          w.has_spelling = false;
          *at = (FunctionEffectAttr){w, a->standard_effect_at};
          a->standard_effect_at = at;
        }
      } else if (vendor && (attr_is(name,"scalar_storage_order")||attr_is(name,"weakref")))
      fe_error(w.loc,"unsupported ABI-affecting attribute '%s'",w.text);
      else {
        /* Do not diagnose known standard spellings whose placement/codegen
           policy is not implemented here. GNU legacy annotations likewise
           retain their historic permissiveness. */
        bool gnu_hint = vendor && attr_is(name,"pure");
        if (bracket&&!gnu_hint)fe_attr_ignored(p,scope,w);
        if (p_accept(p,"("))p_skip_attr_args(p);
      }
      if (!p_accept(p,","))break;
    }
    p_expect(p,bracket?"]":")");
    p_expect(p,bracket?"]":")");
  }
}
static void misplaced_function_effect(Parser *p,Tok t) {
  if (t.text&&(!p->options||!p->options->no_attributes))
  fe_warn(t.loc,"'%s' attribute can only be applied to function declarators or type specifiers with function type [-Wattributes]",t.text);
}
typedef enum {
  EFFECT_IGNORED, EFFECT_DECLARATION, EFFECT_NON_FUNCTION
} EffectContext;
static void reject_standard_effects(Parser *p,FunctionEffectAttr *attr,EffectContext context) {
  const FeOptions *o = p->options;
  if (o&&o->no_attributes)return;
  for (;attr;attr=attr->next) {
    Tok at = attr->token;
    if (context==EFFECT_IGNORED)fe_attr_ignored(p,(Tok){0},at);
    else if (context==EFFECT_DECLARATION) {
      const char *rule =
          "standard '%s' attribute can only be applied to function declarators or type specifiers with function type [-Wattributes]";
      if (o&&(o->pedantic_errors||(o->werror&&!o->quiet)))fe_semantic_error(at.loc,rule,at.text);
      else fe_warn(at.loc,rule,at.text);
    } else {
      const char *rule =
          "'%s' attribute only applies to function types [-Wattributes]";
      if (o&&o->werror&&!o->quiet)fe_semantic_error(at.loc,rule,at.text);
      else fe_warn(at.loc,rule,at.text);
    }
  }
}
static bool function_or_pointer(Type *t) {
  return t->kind == TY_FN || (t->kind == TY_PTR && t->base->kind == TY_FN);
}
static void attributes(Parser *p,Attrs *a) {
  parse_attributes(p,a,false,NULL,&a->diagnostics,ALIAS_DECL);
}
/* GNU attribute lists after a named label belong to that label. A following
   standard attribute list starts the next declaration or statement instead. */
FeAttrs *p_gnu_label_attrs(Parser *p,bool *nonempty) {
  Attrs a = {0};
  parse_attributes(p,&a,true,nonempty,&a.diagnostics,ALIAS_DECL);
  return a.diagnostics;
}
/* Statements and labels see the same attribute-token grammar as declarations;
 * callers rewind only when the following token identifies a declaration. */
FeAttrs *p_statement_attrs(Parser *p) {
  Attrs a = {0};
  if (fe_has_brackets(p))attributes(p,&a);
  if (a.standard_effect_at) {
    Tok after = p_peek(p);
    bool label = (after.kind == T_IDENT && p->pos+1 < p->len && eq(p->toks[p->pos+1],":"))
        ||
    eq(after,"case") || eq(after,"default");
    reject_standard_effects(p,a.standard_effect_at,label?EFFECT_NON_FUNCTION:EFFECT_IGNORED);
  }
  misplaced_function_effect(p,a.gnu_effect_at);
  return a.diagnostics;
}
/* Alignment on an object declaration applies to the complete derived type
   (alignas(32) int *p aligns p, not the pointed-to int). Preserve that
   distinction while passing a common specifier through multiple declarators. */
typedef struct SpecAttr SpecAttr;
struct SpecAttr {
  Type *anchor, *base;
  Attrs attrs;
  SpecAttr *next;
};
enum { ATTR_BUCKETS = 256 };
static SpecAttr *decl_attrs[ATTR_BUCKETS];
static unsigned attr_bucket(const Type *t) {
  return (unsigned)(((uintptr_t)t >> 4) % ATTR_BUCKETS);
}
static const Attrs *final_attrs(const Type *t) {
  static const Attrs empty;
  for (SpecAttr *r=decl_attrs[attr_bucket(t)];r;r=r->next)
  if (r->anchor==t && !r->base)return &r->attrs;
  return &empty;
}
unsigned fe_aggregate_preferred_alignment(const Type *t) {
  unsigned preferred = t->kind == TY_ARRAY ? fe_vector_preferred_alignment(t->base) :
  t->tag ? t->tag->preferred_align : t->align;
  if (preferred<=t->align)return t->align;
  const Attrs *a = final_attrs(t);
  if (a->type_alias&&(a->alignment||a->packed))return t->align;
  return preferred;
}
static Type *record_attrs(Type *t,const Attrs *a) {
  /* A typedef with no prefix attributes needs no temporary type or table
     entry. Its storage class travels with each declarator, including any
     suffix attributes that can change the alignment of the alias. */
  if (!a->alignment && !a->packed && !a->standard_align.text && !a->mode.text &&
     !a->transparent.text && !a->call_abi.text && !a->vector_at.text &&
     !a->gnu_effects && !a->leading_effect_at)return t;
  Type *anchor = fe_ast_alloc(sizeof *anchor);
  *anchor = *t;
  unsigned h = attr_bucket(anchor);
  SpecAttr *r = fe_ast_alloc(sizeof *r);
  *r = (SpecAttr){anchor, t, *a, decl_attrs[h]};
  decl_attrs[h] = r;
  return anchor;
}
/* The native SysV path uses a scalar parameter home. Restrict transparent
   unions to representations we can pass in that home without reclassification. */
static void mark_transparent(Type *t,Tok attr) {
  Field *first = t->fields;
  if (t->kind!=TY_UNION||!first||t->incomplete)
  fe_error(attr.loc,"transparent_union requires a complete union");
  Type *a = first->type;
  bool integer = fe_is_integer(a) || a->kind == TY_PTR;
  if (!integer||!a->size||a->size>16||a->size!=t->size||a->bits!=a->size*8)
  fe_error(attr.loc,"unsupported transparent_union first member representation");
  for (Field *f=first;f;f=f->next) {
    Type *b = f->type;
    bool whole = fe_is_bool(b) || b->bits == b->size*8;
    bool scalar = fe_is_integer(b) || b->kind == TY_PTR ||
    (b->kind == TY_FLOAT && (b->bits == 32 || b->bits == 64));
    if (f->bit_width||f->offset||b->size!=a->size||!whole||!scalar||b->is_atomic)
    fe_error(attr.loc,"incompatible transparent_union member representation");
  }
  t->transparent_union = true;
}
static Type *apply_call_abi(Type *t,Tok at) {
  if (t->kind!=TY_FN&&t->kind!=TY_PTR&&t->kind!=TY_ARRAY)
  fe_error(at.loc,"%s requires a function type",at.text);
  bool ms = attr_name(at,"ms_abi"), pn = attr_name(at,"preserve_none");
  if (pn&&t->kind==TY_FN) {
    if (!t->prototype||t->vararg||t->old_style||
       (t->base->kind!=TY_VOID&&t->base->kind!=TY_PTR&&
        !(t->base->kind==TY_INT&&t->base->bits<=64)))
    fe_error(at.loc,"preserve_none requires a fixed prototype with integer, pointer or void result");
    unsigned n = 0;
    for (const Var *v=t->params;v;v=v->next)
    if (++n>6||(v->type->kind!=TY_PTR&&!(v->type->kind==TY_INT&&v->type->bits<=64)))
    fe_error(at.loc,"preserve_none supports up to six integer or pointer arguments");
  }
  if (t->kind==TY_FN&&t->explicit_x64_abi) {
    if (t->ms_abi!=ms||t->preserve_none!=pn)
    fe_error(at.loc,"conflicting ms_abi and sysv_abi attributes");
    return t;
  }
  Type *r = fe_ast_alloc(sizeof(*r));
  *r = *t;
  if (r->kind==TY_FN) {
    r->ms_abi = ms;
    r->preserve_none = pn;
    r->explicit_x64_abi = true;
  }
  else r->base = apply_call_abi(r->base,at);
  return r;
}
static Type *apply_vector(Type *t,Tok at,unsigned bytes,unsigned align) {
  if (t->kind==TY_VECTOR)return t;
  Type *r = fe_ast_alloc(sizeof(*r));
  *r = *t;
  if (t->kind==TY_PTR||t->kind==TY_FN||t->kind==TY_ARRAY) {
    r->base = apply_vector(t->base,at,bytes,align);
    if (t->kind==TY_ARRAY) {
      r->align = r->base->align;
      /* A nested zero-length array has a zero-size element type; the
         division below must not use it as a divisor. */
      if (r->base->size && t->count>UINT_MAX/r->base->size)
      fe_error(at.loc,"vector array size overflow");
      r->size = (unsigned)(t->count*r->base->size);
    }
    return r;
  }
  bool integer = t->kind == TY_INT && t->rank &&
  (t->bits == 8 || t->bits == 16 || t->bits == 32 || t->bits == 64);
  bool floating = t->kind == TY_FLOAT &&
  ((!t->float_family && (t->bits == 32 || t->bits == 64)) ||
      (t->bits == 16 && (t->float_family == 16
                         || t->float_family == FE_FLOAT_BF16)));
  if (!(integer||floating)||t->is_atomic)
  fe_error(at.loc,"native vector_size requires plain 8/16/32/64-bit integer, _Float16, __bf16, float or double lanes");
  Type *lane = fe_ast_alloc(sizeof(*lane));
  *lane = *t;
  lane->is_const = lane->is_volatile = lane->is_restrict = false;
  r->kind = TY_VECTOR;
  r->base = lane;
  r->align = align;
  r->size = bytes;
  r->bits = 8*bytes;
  r->vector_preferred_align = bytes;
  r->count = r->bits / t->bits;
  return r;
}
static Type *clone_final_type(Type *t);
Type *fe_function_effects(Type *t,unsigned effects) {
  if (t->kind!=TY_FN || !(effects&~t->fn_effects))return t;
  Type *r = clone_final_type(t);
  r->fn_effects |= effects;
  return r;
}
static Type *apply_attrs(Type *t,const Attrs *a) {
  if (t->address_space&&(a->mode.text||a->vector_at.text))
  fe_error(a->mode.text?a->mode.loc:a->vector_at.loc,"representation-changing attributes on x86 named address spaces are unsupported");
  if (a->gnu_effects) {
    if (t->kind==TY_PTR&&t->base->kind==TY_FN) {
      Type *base = fe_function_effects(t->base,a->gnu_effects);
      if (base!=t->base) {
        t = clone_final_type(t);
        t->base = base;
      }
    } else t = fe_function_effects(t,a->gnu_effects);
  }
  if (a->call_abi.text)t = apply_call_abi(t,a->call_abi);
  if (a->mode.text&&attr_name(a->mode,"V4SF")) {
    /* glibc's link.h uses the legacy GCC vector mode for GCC < 4.
       It is exactly four binary32 lanes, not a scalar mode. */
    Type *lane = t->kind == TY_VECTOR ? t->base : t;
    if (lane->kind!=TY_FLOAT||lane->bits!=32||lane->float_family||
       (t->kind==TY_VECTOR&&t->size!=16))
    fe_error(a->mode.loc,"mode V4SF requires a float type");
    t = apply_vector(t,a->mode,16,16);
  } else if (a->mode.text) {
    unsigned bits = attr_name(a->mode,"QI") ? 8 : attr_name(a->mode,"HI")
        ? 16 : attr_name(a->mode,"SI") ? 32 :
    attr_name(a->mode,"DI") || attr_name(a->mode,"word") || attr_name(a->mode,"pointer")
        ? 64 : attr_name(a->mode,"TI") ? 128 : 0;
    unsigned fbits = attr_name(a->mode,"SF") || attr_name(a->mode,"SC") ? 32 :
    attr_name(a->mode,"DF") || attr_name(a->mode,"DC") ? 64 :
    attr_name(a->mode,"XF") || attr_name(a->mode,"XC") ? 80 :
    attr_name(a->mode,"TF") || attr_name(a->mode,"TC") ? 128 : 0;
    if (fbits && (t->kind==TY_FLOAT || t->kind==TY_COMPLEX)) {
      Type *r = fe_basic(TY_FLOAT,fbits);
      if (fbits==128)r->float_family = 128;
      if (t->kind==TY_COMPLEX)r = fe_complex(r);
      r->is_const = t->is_const;
      r->is_volatile = t->is_volatile;
      r->is_atomic = t->is_atomic;
      t = r;
    } else {
      if (!bits || !fe_is_integer(t))fe_error(a->mode.loc,"unsupported mode attribute '%s'",a->mode.text);
      Type *r = fe_integer(bits,t->uns,bits<=8?1:bits<=16?2:bits<=32?3:bits<=64?4:6);
      r->explicit_int_sign = t->explicit_int_sign;
      r->is_const = t->is_const;
      r->is_volatile = t->is_volatile;
      r->is_atomic = t->is_atomic;
      t = r;
    }
  }
  if (a->vector_at.text)t = apply_vector(t,a->vector_at,a->vector_bytes,a->vector_align);
  if (a->alignment || a->packed || a->standard_align.text) {
    unsigned old_align = t->align;
    /* C23 6.7.6 forbids reducing an object or member's alignment below its
       type's minimum via alignas/_Alignas (except alignas(0), a no-op).
       Defer the check on TY_VOID placeholders until auto deduces the type. */
    if (a->standard_alignment && a->standard_alignment<t->align && t->kind!=TY_VOID)
    fe_semantic_error(a->standard_align.loc,"'%s' specifier cannot reduce alignment from %u to %u",
                        a->standard_align.text,t->align,a->standard_alignment);
    Type *r = fe_ast_alloc(sizeof *r);
    *r = *t;
    r->align = a->alignment ? a->alignment : 1;
    if (!a->packed && !a->type_alias && r->align<t->align)r->align = t->align;
    if (r->kind==TY_VECTOR) {
      if (a->type_alias||a->packed)r->vector_preferred_align = r->align;
      else if (r->align>r->vector_preferred_align)r->vector_preferred_align =
          r->align;
    }
    unsigned h = attr_bucket(r);
    SpecAttr *m = fe_ast_alloc(sizeof *m);
    *m = (SpecAttr){r, NULL, *a, decl_attrs[h]};
    m->attrs.unaltered_alignment = old_align;
    decl_attrs[h] = m;
    t = r;
  }
  if (a->transparent.text) {
    Type *r = fe_ast_alloc(sizeof *r);
    *r = *t;
    mark_transparent(r,a->transparent);
    t = r;
  }
  return t;
}

static Type *clone_final_type(Type *t) {
  Type *r = fe_ast_alloc(sizeof *r);
  *r = *t;
  const Attrs *a = final_attrs(t);
  if (a->alignment||a->packed||a->standard_align.text) {
    unsigned h = attr_bucket(r);
    SpecAttr *m = fe_ast_alloc(sizeof *m);
    *m = (SpecAttr){r, NULL, *a, decl_attrs[h]};
    decl_attrs[h] = m;
  }
  return r;
}
/* Restore the type's own alignment when typeof/typeof_unqual inspects an
   object or member whose declaration carries alignas/aligned/packed. */
static Type *type_without_decl_align(Type *t,const Attrs *a) {
  Type *r = fe_ast_alloc(sizeof *r);
  *r = *t;
  r->align = a->unaltered_alignment;
  return r;
}
Type *fe_reapply_decl_attrs(Type *t, Type *placeholder) {
  const Attrs *attrs = final_attrs(placeholder);
  if (!attrs->alignment && !attrs->packed && !attrs->standard_align.text)return t;
  Attrs a = *attrs;
  a.type_alias = false;
  return apply_attrs(t,&a);
}

/* Store only one-byte indices in the lookup table. Resolve dialect switches
   once per parser, so an inactive keyword still participates in typedef lookup. */
typedef enum {
  W_NONE, W_VA_LIST, W_COMPLEX, W_CHAR, W_SHORT, W_INT, W_LONG, W_SIGNED,
  W_UNSIGNED, W_VOID, W_BOOL, W_FLOAT, W_DOUBLE, W_INT128, W_BITINT, W_STRUCT,
  W_UNION, W_ENUM, W_ATOMIC, W_TYPEOF, W_TYPEOF_UNQUAL, W_CONST, W_VOLATILE,
  W_RESTRICT, W_TYPEDEF, W_SEG_FS, W_SEG_GS, W_STATIC, W_EXTERN, W_AUTO,
  W_AUTO_TYPE, W_REGISTER, W_TLS, W_CONSTEXPR, W_NORETURN, W_INLINE, W_ALIGNAS,
  W_EXTENSION, W_POSIT32, W_POSIT64
} TypeWord;
enum {
  ALWAYS, C23_OR_LATER, C99_OR_LATER, BARE_TYPEOF, BARE_INLINE
};
static const struct {
  const char *name;
  TypeWord word;
  unsigned dialect;
} type_words[] = {
  {"__builtin_va_list", W_VA_LIST, ALWAYS}, {"_Complex", W_COMPLEX, ALWAYS},
  {"_Posit32", W_POSIT32, ALWAYS}, {"_Posit64", W_POSIT64, ALWAYS},
  {"__complex", W_COMPLEX, ALWAYS}, {"__complex__", W_COMPLEX, ALWAYS},
  {"char", W_CHAR, ALWAYS}, {"short", W_SHORT, ALWAYS}, {"int", W_INT, ALWAYS},
  {"long", W_LONG, ALWAYS},
  {"signed", W_SIGNED, ALWAYS}, {"__signed", W_SIGNED, ALWAYS},
  {"__signed__", W_SIGNED, ALWAYS}, {"unsigned", W_UNSIGNED, ALWAYS},
  {"void", W_VOID, ALWAYS}, {"_Bool", W_BOOL, ALWAYS},
  {"bool", W_BOOL, C23_OR_LATER}, {"float", W_FLOAT, ALWAYS},
  {"double", W_DOUBLE, ALWAYS},
  {"__int128", W_INT128, ALWAYS}, {"_BitInt", W_BITINT, ALWAYS},
  {"struct", W_STRUCT, ALWAYS}, {"union", W_UNION, ALWAYS},
  {"enum", W_ENUM, ALWAYS},
  {"_Atomic", W_ATOMIC, ALWAYS}, {"typeof", W_TYPEOF, BARE_TYPEOF},
  {"__typeof", W_TYPEOF, ALWAYS}, {"__typeof__", W_TYPEOF, ALWAYS},
  {"typeof_unqual", W_TYPEOF_UNQUAL, C23_OR_LATER},
  {"__typeof_unqual", W_TYPEOF_UNQUAL, ALWAYS},
  {"__typeof_unqual__", W_TYPEOF_UNQUAL, ALWAYS},
  {"const", W_CONST, ALWAYS}, {"__const", W_CONST, ALWAYS},
  {"__const__", W_CONST, ALWAYS},
#if defined(__x86_64__) || defined(AIR_C23_TARGET_X86_64_LINUX_ELF)
  {"__seg_fs", W_SEG_FS, ALWAYS}, {"__seg_gs", W_SEG_GS, ALWAYS},
#endif
  {"volatile", W_VOLATILE, ALWAYS}, {"__volatile", W_VOLATILE, ALWAYS},
  {"__volatile__", W_VOLATILE, ALWAYS},
  {"restrict", W_RESTRICT, C99_OR_LATER}, {"__restrict", W_RESTRICT, ALWAYS},
  {"__restrict__", W_RESTRICT, ALWAYS},
  {"typedef", W_TYPEDEF, ALWAYS}, {"static", W_STATIC, ALWAYS},
  {"extern", W_EXTERN, ALWAYS}, {"auto", W_AUTO, ALWAYS},
  {"register", W_REGISTER, ALWAYS}, {"__auto_type", W_AUTO_TYPE, ALWAYS},
  {"_Thread_local", W_TLS, ALWAYS},
  {"thread_local", W_TLS, C23_OR_LATER}, {"__thread", W_TLS, ALWAYS},
  {"constexpr", W_CONSTEXPR, C23_OR_LATER},
  {"_Noreturn", W_NORETURN, ALWAYS}, {"inline", W_INLINE, BARE_INLINE},
  {"__inline", W_INLINE, ALWAYS}, {"__inline__", W_INLINE, ALWAYS},
  {"_Alignas", W_ALIGNAS, ALWAYS}, {"alignas", W_ALIGNAS, C23_OR_LATER},
  {"__extension__", W_EXTENSION, ALWAYS}
};
void p_init_type_words(Parser *p) {
  const FeOptions *o = p->options;
  const bool enabled[] = {
    [ALWAYS] = true, [C23_OR_LATER] = !o || o->c23,
    [C99_OR_LATER] = !o || o->standard_year >= 1999,
    [BARE_TYPEOF] = fe_bare_typeof(o), [BARE_INLINE] = fe_bare_inline(o)
  };
  enum { count = sizeof type_words / sizeof *type_words };
  _Static_assert (count<=FE_DECL_KEYWORD_SLOTS/2 && count<=UCHAR_MAX,"grow the decl keyword index");
  for (unsigned i=0;i<count;i++) {
    if (!enabled[type_words[i].dialect])continue;
    unsigned slot = fe_name_hash(type_words[i].name) % FE_DECL_KEYWORD_SLOTS;
    while (p->decl_keyword_slots[slot])slot = (slot+1) % FE_DECL_KEYWORD_SLOTS;
    p->decl_keyword_slots[slot] = i+1;
  }
}
static TypeWord type_keyword(Parser *p,const Tok *t) {
  /* Macro-generated identifiers may lack a cached hash. A zero value is
     a miss in the cache, never a reason to bypass spelling equality. */
  const char *name = t->text;
  unsigned slot = (fe_token_hash(t) ? fe_token_hash(t) : fe_name_hash(name))
      % FE_DECL_KEYWORD_SLOTS;
  while (p->decl_keyword_slots[slot]) {
    unsigned i = p->decl_keyword_slots[slot]-1;
    if (!strcmp(type_words[i].name,name))return type_words[i].word;
    slot = (slot+1) % FE_DECL_KEYWORD_SLOTS;
  }
  return W_NONE;
}
static unsigned ext_float(Tok t,unsigned *family) {
  unsigned n = 0, id = 0;
  if (t.text[0]!='_')return 0;
  if (eq(t,"_Float16"))n = id = 16;
  else if (eq(t,"__bf16")) {
    n = 16;
    id = FE_FLOAT_BF16;
  }
  else if (eq(t,"_Float32"))n = id = 32;
  else if (eq(t,"_Float64"))n = id = 64;
  else if (eq(t,"_Float128")||eq(t,"__float128"))n = id = 128;
  else if (eq(t,"_Float32x")) {
    n = 64;
    id = 33;
  }
  else if (eq(t,"_Float64x")) {
    n = 80;
    id = 65;
  }
  else if (eq(t,"__float80"))n = 80;
  if (family)*family = id;
  return n;
}
static bool c23(Parser *p) {
  return !p->options || p->options->c23;
}
bool p_is_type(Parser *p) {
  size_t saved = p->pos;
  while (p_accept(p,"__extension__")) {}
  Tok t = p_peek(p);
  bool starts = (t.kind == T_IDENT && (type_keyword(p,&t) || ext_float(t,NULL)))
      || attr_start(p);
  p->pos = saved;
  if (starts)return true;
  if (t.kind!=T_IDENT) return false;
  return p_is_typedef_name(p,t.text,fe_token_hash(&t));
}
enum {
  Q_CONST = 1, Q_VOLATILE = 2, Q_ATOMIC = 4, Q_RESTRICT = 8, Q_FS = 16,
  Q_GS = 32, Q_SEG = Q_FS | Q_GS
};
static void check_segment_qualifiers(Type *t,unsigned q,SrcLoc at) {
  if (!(q&Q_SEG) && !t->address_space)return;
  if ((q&Q_SEG)==Q_SEG || (t->address_space==FE_ADDR_FS && (q&Q_GS)) ||
     (t->address_space==FE_ADDR_GS && (q&Q_FS)))
  fe_error(at,"conflicting x86 named address spaces");
  if (t->is_atomic || (q&Q_ATOMIC))fe_error(at,"atomic access to an x86 named address space is unsupported");
  if (t->kind!=TY_VOID && t->kind!=TY_PTR &&
     (!fe_is_integer(t)||t->bits>64) &&
     (t->kind!=TY_FLOAT||(t->bits!=32&&t->bits!=64)))
  fe_error(at,"only scalar integer, pointer, float and double x86 named address space targets are supported");
}
static unsigned word_qualifier(TypeWord word) {
  switch (word) {
    case W_CONST : return Q_CONST;
    case W_VOLATILE : return Q_VOLATILE;
    case W_ATOMIC : return Q_ATOMIC;
    case W_RESTRICT : return Q_RESTRICT;
    case W_SEG_FS : return Q_FS;
    case W_SEG_GS : return Q_GS;
    default : return 0;
  }
}
static unsigned qualifier(Parser *p,Tok t) {
  return t.kind == T_IDENT ? word_qualifier(type_keyword(p,&t)) : 0;
}
typedef struct QualRef QualRef;
struct QualRef {
  Type *root, *view;
  QualRef *next;
};
static QualRef *waiting;
static void complete_qualifiers(Type *t) {
  QualRef **slot = &waiting;
  while (*slot) {
    QualRef *r = *slot;
    if (r->root!=t) {
      slot = &r->next;
      continue;
    }
    bool c = r->view->is_const, v = r->view->is_volatile,
        a = r->view->is_atomic;
    *r->view = *t;
    r->view->is_const = c;
    r->view->is_volatile = v;
    r->view->is_atomic = a;
    *slot = r->next;
  }
}
static Type *qualify(Type *t,unsigned q) {
  if (!q) return t;
  Type *r = clone_final_type(t);
  r->is_const |= !!(q&Q_CONST);
  r->is_volatile |= !!(q&Q_VOLATILE);
  r->is_atomic |= !!(q&Q_ATOMIC);
  r->is_restrict |= !!(q&Q_RESTRICT);
  if (q&Q_SEG)r->address_space = q&Q_GS ? FE_ADDR_GS : FE_ADDR_FS;
  if (t->incomplete && (t->kind==TY_STRUCT||t->kind==TY_UNION||t->kind==TY_ENUM)) {
    Type *root = t;
    for (QualRef *a=waiting;a;a=a->next)if (a->view==t) {
      root = a->root;
      break;
    }
    QualRef *a = fe_ast_alloc(sizeof *a);
    *a = (QualRef){root, r, waiting};
    waiting = a;
  }
  return r;
}
/* Concise structural spelling for qualifier diagnostics. Typedef tokens are
   kept at the use site, so one alias cannot rename a shared type node. */
static const char *type_join(const char *a,const char *b) {
  size_t na = strlen(a), nb = strlen(b);
  char *s = fe_ast_alloc(na+nb+1);
  memcpy(s,a,na);
  memcpy(s+na,b,nb+1);
  return s;
}
static const char *qualifier_spelling(Type *t,unsigned depth);
static const char *type_spelling(Type *t,unsigned depth) {
  if (!depth)return "type";
  switch (t->kind) {
    case TY_VOID : return "void";
    case TY_BOOL : return "_Bool";
    case TY_INT :
    if (t->is_plain_char)return "char";
    switch (t->rank) {
      case 1 : return t->uns ? "unsigned char" : "signed char";
      case 2 : return t->uns ? "unsigned short" : "short";
      case 3 : return t->uns ? "unsigned int" : "int";
      case 4 : return t->uns ? "unsigned long" : "long";
      case 5 : return t->uns ? "unsigned long long" : "long long";
      default : return "integer type";
    }
    case TY_FLOAT : return t->bits == 32 ? "float" : t->bits == 64
        && !t->rank ? "double" : "long double";
    case TY_VECTOR : return t->size == 32 ? "256-bit vector" : t->size == 8
        ? "64-bit vector" : "128-bit vector";
    case TY_POSIT : return t->bits == 32 ? "_Posit32" : "_Posit64";
    case TY_PTR : return type_join(qualifier_spelling(t->base,depth-1)," *");
    case TY_STRUCT : case TY_UNION : case TY_ENUM : {
      const char *k = t->kind == TY_STRUCT ? "struct" : t->kind == TY_UNION
          ? "union" : "enum";
      const char *tn = fe_type_tag_name(t);
      return tn ? type_join(type_join(k," "),tn) : k;
    }
    case TY_FN : {
      const char *s = type_join(qualifier_spelling(t->base,depth-1)," (");
      if (t->prototype&&!t->params&&!t->vararg)s = type_join(s,"void");
      unsigned n = 0;
      for (Var *v=t->params;v;v=v->next) {
        if (n)s = type_join(s,", ");
        if (++n>8) {
          s = type_join(s,"...");
          return type_join(s,")");
        }
        s = type_join(s,qualifier_spelling(v->type,depth-1));
      }
      if (t->vararg)s = type_join(s,n?", ...":"...");
      return type_join(s,")");
    }
    case TY_ARRAY : {
      Type *element = t;
      while (element->kind==TY_ARRAY)element = element->base;
      const char *s = qualifier_spelling(element,depth-1);
      for (Type *a=t;a->kind==TY_ARRAY;a=a->base) {
        char dim[40];
        if (fe_vla_dimension(a)||a->incomplete)snprintf(dim,sizeof dim,"[%s]",fe_vla_dimension(a)?"*":"");
        else snprintf(dim,sizeof dim,"[%zu]",a->count);
        s = type_join(s,dim);
      }
      return s;
    }
    default : return "non-pointer type";
  }
}
static const char *qualifier_spelling(Type *t,unsigned depth) {
  const char *s = type_spelling(t,depth);
  if (t->is_atomic)s = type_join(type_join("_Atomic(",s),")");
  if (t->is_restrict)s = type_join(s," restrict");
  if (t->is_volatile)s = type_join("volatile ",s);
  if (t->is_const)s = type_join("const ",s);
  return s;
}
static const char *qualifier_subject(Type *t,const char *alias) {
  const char *type = qualifier_spelling(t,6);
  if (!alias)return type_join(type_join("'",type),"'");
  return type_join(type_join(type_join(type_join("'",alias),"' (aka '"),type),"')");
}
/* _Atomic(T) forbids qualification already present on T. The qualifier
   form composes with const/volatile/restrict on a valid object type. */
static bool atomic_type_ok(Type *t,bool specifier,Tok at,const char *alias) {
  if (t->kind==TY_POSIT)fe_error(at.loc,"atomic posit objects are not supported");
  const char *why = t->kind == TY_FN ? "function" : t->kind == TY_ARRAY
      ? "array" :
  t->kind == TY_VECTOR ? "vector" :
  specifier && t->is_atomic ? "atomic" :
  t->address_space ? "address-space-qualified" :
  specifier && (t->is_const || t->is_volatile
                || t->is_restrict) ? "qualified" : NULL;
  if (!why)return true;
  fe_semantic_error(at.loc,"_Atomic cannot be applied to %s type %s",why,qualifier_subject(t,alias));
  return false;
}
static void ignored_function_cv(Parser *p,Type *t,Tok at,const char *qualifier,const char *alias) {
  const FeOptions *o = p->options;
  if (!o||p->extension_expression||!(o->warn_pedantic||o->pedantic_errors))return;
  const char *extension = o->c2y ? "" : " and is a Clang extension before C2Y";
  const char *subject = qualifier_subject(t,alias);
  if (!o->c2y&&o->pedantic_errors)
  fe_semantic_error(at.loc,"'%s' qualifier on function type %s has no effect%s",
                      qualifier,subject,extension);
  else fe_warn(at.loc,"'%s' qualifier on function type %s has no effect%s [-Wpedantic]",
               qualifier,subject,extension);
}
/* Declaration specifiers qualify an array's elements, including when a
   typedef hides more than one dimension. Bracket qualifiers on function
   parameters use qualify() directly: they qualify the adjusted pointer. */
static Type *qualify_elements(Type *t,unsigned q) {
  if (!q||t->kind!=TY_ARRAY)return qualify(t,q);
  Type *result = NULL, **next = &result;
  for (;t->kind==TY_ARRAY;t=t->base) {
    Type *copy = clone_final_type(t);
    *next = copy;
    next = &copy->base;
  }
  *next = qualify(t,q);
  return result;
}
/* A member of a cv-qualified aggregate has that qualification. Arrays
   represent it on their elements, just as declarations do, so decay must
   retain it through every dimension and stop at pointer elements. */
Type *fe_member_cv_type(Type *record,Type *field) {
  unsigned q = (record->is_const ? Q_CONST : 0) | (record->is_volatile
      ? Q_VOLATILE : 0);
  return qualify_elements(field,q);
}
/* Declaration-specifier qualification crosses array dimensions but stops
   at the pointer element. Do not mutate a typedef or qualify its referent. */
Type *fe_restrict_type(Type *t,SrcLoc at,const char *alias) {
  Type *element = t;
  while (element->kind==TY_ARRAY)element = element->base;
  if (element->kind!=TY_PTR) {
    const char *spelling = qualifier_spelling(t,6);
    if (alias)fe_semantic_error(at,"restrict requires a pointer or reference ('%s' (aka '%s') is invalid)",alias,spelling);
    else fe_semantic_error(at,"restrict requires a pointer or reference ('%s' is invalid)",spelling);
    return t;
  }
  if (element->base->kind==TY_FN) {
    fe_semantic_error(at,"pointer to function type '%s' may not be 'restrict' qualified",
                      qualifier_spelling(element->base,6));
    return t;
  }
  return qualify_elements(t,Q_RESTRICT);
}
/* Array elements share cv/restrict with their arrays. They do not share
   atomic qualification: an array of atomic objects is not atomic. */
static Type *unqual_array_elements(Type *t) {
  if (t->kind!=TY_ARRAY)return t;
  Type *element = t;
  bool any = false;
  for (;;) {
    any |= element->is_const || element->is_volatile || element->is_restrict;
    if (element->kind!=TY_ARRAY)break;
    element = element->base;
  }
  if (!any)return t;
  Type *result = NULL, **next = &result;
  for (Type *a=t;;a=a->base) {
    Type *copy = clone_final_type(a);
    copy->is_const = copy->is_volatile = copy->is_restrict = false;
    *next = copy;
    if (a==element)break;
    next = &copy->base;
  }
  return result;
}
/* constexpr qualifies the declared object, not its declaration specifier.
   Arrays represent their qualification on elements; a pointer element is
   qualified at its own level, never through its pointed-to type. */
Type *fe_constexpr_object_type(Type *t) {
  if (t->kind!=TY_ARRAY)return t->is_const ? t : qualify(t,Q_CONST);
  Type *element = fe_constexpr_object_type(t->base);
  if (element==t->base)return t;
  Type *r = fe_ast_alloc(sizeof(*r));
  *r = *t;
  r->base = element;
  return r;
}
/* The restriction covers actual subobjects, including all union fields,
   not the types reached by dereferencing embedded pointers. */
static bool forbidden_constexpr_qualifier(Type *t) {
  while (t->kind==TY_ARRAY) {
    if (t->is_volatile||t->is_atomic||t->is_restrict)return true;
    t = t->base;
  }
  return t->is_volatile || t->is_atomic || t->is_restrict;
}
static bool forbidden_constexpr_field(Type *t) {
  while (t->kind==TY_ARRAY)t = t->base;
  if (t->kind==TY_STRUCT||t->kind==TY_UNION)
  for (Field *f=t->fields;f;f=f->next)
  if (forbidden_constexpr_qualifier(f->type)||forbidden_constexpr_field(f->type))return true;
  return false;
}
void p_constexpr_qualifiers(Type *t,SrcLoc loc) {
  if (forbidden_constexpr_qualifier(t))
  fe_semantic_error(loc,"invalid qualifiers for 'constexpr' object");
  else if (forbidden_constexpr_field(t))
  fe_semantic_error(loc,"invalid qualifiers for field of 'constexpr' object");
}
static uint64_t constant(Parser *p) {
  Expr *e = p_assignment(p);
  if (!fe_is_integer(e->type)) {
    fe_semantic_error(e->loc,"expression is not an integer constant");
    return 0;
  }
  return p_const(p,e);
}
static size_t roundup(size_t value,size_t a) {
  return value+(a-1)-(value+(a-1)) % a;
}
/* Type.bits (and the reflection descriptor's bits) is a 32-bit bit count, so
   an object larger than UINT_MAX/8 bytes cannot describe its own bit width.
   Records are always reflected at definition, so diagnose them here. */
enum { MAX_RECORD_BYTES = UINT_MAX / 8 };
static Type *aggregate(Parser *p,TypeKind k,Attrs *outer);
static Type *enum_type(Parser *p,Attrs *outer);

static void underspecified_tag(TypeKind kind,const char *name,bool defining,SrcLoc loc,const char *where) {
  const char *verb = defining ? "defined" : "declared";
  const char *word = kind == TY_STRUCT ? "struct" : kind == TY_UNION
      ? "union" : "enum";
  if (name)fe_semantic_error(loc,"'%s %s' %s in %s",word,name,verb,where);
  else fe_semantic_error(loc,"anonymous %s %s in %s",word,verb,where);
}

/* Keep the full folded integer width for diagnostics and range checking.
   Returning an admissible placeholder after a constraint error lets the
   parser diagnose later declarations; semantic errors still rule out codegen. */
static unsigned bitint_width(Parser *p,SrcLoc at) {
  enum { maximum = 128 };
  Expr *n = p_assignment(p);
  if (!p_is_ice(n)) {
    fe_semantic_error(at,"'_BitInt' argument is not an integer constant expression");
    return 2;
  }
  uint64_t lo, hi;
  p_const_words(p,n,&lo,&hi);
  typedef unsigned __int128 Width;
  Width width = ((Width)hi << 64) | lo;
  bool negative = !n->type->uns && (hi >> 63);
  if (!negative && width && width<=maximum)return (unsigned)width;
  Width magnitude = negative ? 0-width : width;
  char number[42], *first = number+sizeof number;
  *--first = 0;
  do {
    *--first = (char)('0'+magnitude % 10);
    magnitude /= 10;
  } while (magnitude);
  if (negative)*--first = '-';
  if (negative||!width)
  fe_semantic_error(at,"'_BitInt' argument '%s' is not a positive integer constant expression",first);
  else fe_semantic_error(at,"'_BitInt' argument '%s' is larger than 'BITINT_MAXWIDTH' '%u'",first,maximum);
  return 2;
}

static unsigned storage_once(unsigned storage,unsigned flag,Tok at) {
  if (storage&flag)fe_semantic_error(at.loc,"duplicate '%s'",at.text);
  return storage | flag;
}
static Type *typespec(Parser *p,unsigned *storage,FeAttrs **decl_attrs_out,bool literal,bool enum_base) {
  bool sign = false, uns = false, sh = false, chr = false, it = false,
      fp = false, dbl = false, big = false;
  unsigned longs = 0, q = 0, sc = 0;
  bool seen = false, cmplx = false;
  bool auto_after_constexpr = false, constexpr_before_type = false;
  bool auto_after_type = false, typedef_after_auto = false;
  Tok tls = {0}, noreturn_spec = {0};
  Type *special = NULL;
  Tok start = p_peek(p), bitint = {0}, restrict_token = {0}, type_alias = {0};
  Tok atomic_token = {0}, const_token = {0}, volatile_token = {0};
  bool duplicate_atomic = false;
  Attrs attrs = {0};
  bool extension_specifier = false;
  size_t first_spec = p->pos;
  for (;;) {
    Tok t = p_peek(p);
    if (attr_start(p)) {
      AliasSite alias_site = !decl_attrs_out ? ALIAS_TYPE :
      (p->pos == first_spec ? ALIAS_DECL : ALIAS_BRACKET_TYPE);
      if (!seen) {
        attrs.standard_effect_at = attrs.leading_effect_at;
        parse_attributes(p,&attrs,false,NULL,&attrs.diagnostics,alias_site);
        attrs.leading_effect_at = attrs.standard_effect_at;
        attrs.standard_effects = 0;
        attrs.standard_effect_at = NULL;
      } else {
        /* After a type specifier, a standard declaration attribute cannot
           migrate backward to an entity or its leading attribute list. */
        FeAttrs *leading = attrs.diagnostics, *legacy = NULL;
        attrs.diagnostics = NULL;
        parse_attributes(p,&attrs,false,NULL,&legacy,alias_site);
        FeAttrs *post = attrs.diagnostics;
        FeAttrDiag *pd = post ? post->diag : NULL;
        if (post&&(post->nodiscard||(pd&&pd->noreturn_at.path)||post->deprecated||(pd&&pd->maybe_unused_at.path))) {
          FeAttrDiag md = {
            .nodiscard_at = pd ? pd->nodiscard_at : (SrcLoc){0},
            .noreturn_at = pd ? pd->noreturn_at : (SrcLoc){0},
            .deprecated_at = pd ? pd->deprecated_at : (SrcLoc){0},
            .maybe_unused_at = pd ? pd->maybe_unused_at : (SrcLoc){0}
          };
          FeAttrs misplaced = {
            .nodiscard = post->nodiscard, .deprecated = post->deprecated,
            .maybe_unused = pd && pd->maybe_unused_at.path != NULL, .diag = &md
          };
          fe_attr_validate(p,&misplaced,ATTR_TYPE_ONLY);
          post->nodiscard = NULL;
          post->deprecated = NULL;
          if (pd) {
            pd->noreturn_at = (SrcLoc){0};
            if (pd->maybe_unused_at.path)post->maybe_unused = false;
            pd->maybe_unused_at = (SrcLoc){0};
          }
        }
        attrs.diagnostics = leading;
        fe_attr_merge(&attrs.diagnostics,post);
        fe_attr_merge(&attrs.diagnostics,legacy);
      }
      continue;
    }
    if (t.kind!=T_IDENT)break;
    TypeWord word = type_keyword(p,&t);
    if (word==W_ALIGNAS) {
      p_next(p);
      p_expect(p,"(");
      uint64_t n = p_is_type(p) ? p_typename(p)->align : constant(p);
      p_expect(p,")");
      expect_alignment(&attrs,t,n);
      if (n>attrs.standard_alignment)attrs.standard_alignment = (unsigned)n;
      attrs.standard_align = t;
      continue;
    }
    if (word==W_ATOMIC && p->pos+1<p->len && eq(p->toks[p->pos+1],"(")) {
      if (seen) break;
      p_next(p);
      p_next(p);
      Tok operand = p_peek(p);
      Var *alias = operand.kind == T_IDENT ? p_lookup_hashed(p,operand.text,fe_token_hash(&operand)) : NULL;
      special = p_typename(p);
      if (atomic_type_ok(special,true,t,alias&&alias->kind==V_TYPEDEF?operand.text:NULL))
      special = qualify(special,Q_ATOMIC);
      p_expect(p,")");
      seen = true;
      continue;
    }
    unsigned qq = word_qualifier(word);
    if (qq) {
      if (qq==Q_RESTRICT)restrict_token = t;
      if (qq==Q_CONST)const_token = t;
      if (qq==Q_VOLATILE)volatile_token = t;
      if (qq==Q_ATOMIC) {
        if ((q&Q_ATOMIC)&&!duplicate_atomic&&p->options&&p->options->warn_pedantic&&!p->extension_expression)
        fe_warn(t.loc,"duplicate '_Atomic' declaration specifier [-Wpedantic]");
        duplicate_atomic = !!(q&Q_ATOMIC);
        atomic_token = t;
      }
      q |= qq;
      p_next(p);
      continue;
    }
    if ((sc&SC_CONSTEXPR) && (word==W_TYPEDEF||word==W_EXTERN||word==W_TLS)) {
      if (eq(t,"thread_local"))fe_semantic_error(t.loc,"'thread_local' used with 'constexpr'");
      else fe_semantic_error(t.loc,"'constexpr' used with '%s'",eq(t,"__thread")?"_Thread_local":t.text);
    }
    if (word==W_TYPEDEF) {
      sc = storage_once(sc,SC_TYPEDEF,t);
      typedef_after_auto = !!(sc&SC_AUTO);
    }
    else if (word==W_STATIC) sc = storage_once(sc,SC_STATIC,t);
    else if (word==W_EXTERN) sc = storage_once(sc,SC_EXTERN,t);
    else if (word==W_TLS) {
      sc = storage_once(sc,SC_TLS,t);
      tls = t;
    }
    else if (word==W_AUTO||word==W_AUTO_TYPE) {
      if (sc&SC_AUTO)fe_semantic_error(t.loc,"duplicate 'auto'");
      else auto_after_type = seen;
      sc |= SC_AUTO;
      auto_after_constexpr = !!(sc&SC_CONSTEXPR);
      if (word==W_AUTO_TYPE)sc |= SC_GNU_AUTO;
    }
    else if (word==W_CONSTEXPR) {
      if (sc&SC_CONSTEXPR)fe_semantic_error(t.loc,"duplicate 'constexpr'");
      if (sc&SC_EXTERN)fe_semantic_error(t.loc,"'constexpr' used with 'extern'");
      if (sc&SC_TYPEDEF)fe_semantic_error(t.loc,"'constexpr' used with 'typedef'");
      if (sc&SC_TLS)fe_semantic_error(t.loc,"'constexpr' used with '_Thread_local'");
      sc |= SC_CONSTEXPR;
      constexpr_before_type = !seen;
    }
    else if (word==W_INLINE)sc |= SC_INLINE;
    else if (word==W_REGISTER)sc = storage_once(sc,SC_REGISTER,t);
    else if (word==W_NORETURN) noreturn_spec = t;
    else if (word==W_EXTENSION) {
      extension_specifier = true;
      if (first_spec==p->pos)++first_spec;
    }
    else if (word==W_SIGNED) {
      if (sign||uns) fe_error(t.loc,"conflicting signedness");
      sign = true;
      seen = true;
    }
    else if (word==W_UNSIGNED) {
      if (sign||uns) fe_error(t.loc,"conflicting signedness");
      uns = true;
      seen = true;
    }
    else if (word==W_SHORT) {
      if (sh) fe_error(t.loc,"duplicate short");
      sh = true;
      seen = true;
    }
    else if (word==W_LONG) {
      if (++longs>2) fe_error(t.loc,"too many long specifiers");
      seen = true;
    }
    else if (word==W_INT) {
      if (it) fe_error(t.loc,"duplicate int");
      it = true;
      seen = true;
    }
    else if (word==W_CHAR) {
      if (chr) fe_error(t.loc,"duplicate char");
      chr = true;
      seen = true;
    }
    else if (word==W_FLOAT) {
      if (fp) fe_error(t.loc,"duplicate float");
      fp = true;
      seen = true;
    }
    else if (word==W_DOUBLE) {
      if (dbl) fe_error(t.loc,"duplicate double");
      dbl = true;
      seen = true;
    }
    else if (word==W_COMPLEX) {
      if (cmplx)fe_error(t.loc,"duplicate complex specifier");
      cmplx = true;
    }
    else if (word==W_POSIT32||word==W_POSIT64) {
      if (!p->options||!p->options->posit_types)
      fe_error(t.loc,"posit types require native x86-64 Linux C23 without LLVM, LTO, or alternate ABI");
      if (seen)fe_error(t.loc,"posit type cannot be combined with another type specifier");
      special = fe_basic(TY_POSIT,word==W_POSIT32?32:64);
      seen = true;
    }
    else if (word==W_VA_LIST) {
      if (seen)break;
      special = fe_builtin_va_list();
      seen = true;
    }
    else if (!word && ext_float(t,NULL)) {
      if (seen)break;
      unsigned id;
      unsigned width = ext_float(t,&id);
      Var *existing = p_lookup_hashed(p,t.text,fe_token_hash(&t));
      /* On GCC x86 the next wider _Float64x format is IEEE binary128
         when long double is binary64. */
      if (id==65&&p->options&&p->options->long_double_64)width = 128;
      special = existing
          && existing->kind == V_TYPEDEF ? existing->type : fe_basic(TY_FLOAT,width);
      if (!existing) {
        special->float_family = id;
        if ((id==32||id==33||id==64||id==65)&&!extension_specifier&&!p->extension_expression)
        fe_floatn_compat(p->options,t.loc,t.text);
      }
      seen = true;
    }
    else if (word==W_INT128) {
      if (big) fe_error(t.loc,"duplicate __int128");
      big = true;
      seen = true;
    }
    else if (word==W_BITINT) {
      if (special)fe_semantic_error(t.loc,"two or more data types in declaration specifiers");
      p_next(p);
      p_expect(p,"(");
      unsigned w = bitint_width(p,t.loc);
      p_expect(p,")");
      bitint = t;
      special = fe_integer(w,false,0);
      seen = true;
      continue;
    }
    else if (word==W_STRUCT || word==W_UNION || word==W_ENUM || word==W_BOOL || word==W_VOID ||
             word==W_TYPEOF || word==W_TYPEOF_UNQUAL) {
      if (seen) break;
      seen = true;
      p_next(p);
      if (word==W_STRUCT||word==W_UNION) special = aggregate(p,word==W_STRUCT?TY_STRUCT:TY_UNION,&attrs);
      else if (word==W_ENUM) special = enum_type(p,&attrs);
      else if (word==W_VOID) special = fe_basic(TY_VOID,0);
      else if (word==W_BOOL) special = fe_basic(TY_BOOL,1);
      else {
        p_expect(p,"(");
        bool unqual = word == W_TYPEOF_UNQUAL;
        bool from_type = p_is_type(p);
        bool value_unqual = false;
        Expr *vm_operand = NULL;
        if (from_type)special = p_typename(p);
        else {
          Expr *e = p_typeof_expression(p);
          special = e->type;
          if (p_is_vm(special))vm_operand = e;
          if (e->kind==X_FIELD&&e->field->bit_width)
          fe_semantic_error(t.loc,"'%s' applied to a bit-field",unqual?"typeof_unqual":"typeof");
          /* The AST retains storage qualification for lowering. Cast,
             assignment, increment, and other rvalues do not carry that
             outer qualification, even in an unevaluated type query. */
          value_unqual = !p_expr_is_lvalue(e) && (special->is_const
              || special->is_volatile ||
              special->is_atomic || special->is_restrict);
        }
        p_expect(p,")");
        /* typeof queries the type, not the spelling of its declaration. */
        const Attrs *decl = final_attrs(special);
        bool strip_decl_align = !from_type && !decl->type_alias &&
        (decl->alignment || decl->packed || decl->standard_align.text);
        if (unqual||value_unqual||vm_operand||special->explicit_int_sign||strip_decl_align) {
          if (unqual)special = unqual_array_elements(special);
          Type *u = strip_decl_align ? type_without_decl_align(special,decl) : clone_final_type(special);
          u->explicit_int_sign = false;
          if (unqual||value_unqual)u->is_const = u->is_volatile = u->is_atomic =
              u->is_restrict = false;
          if (vm_operand)fe_type_set_typeof_operand(u,vm_operand);
          special = u;
        }
      }
      continue;
    } else {
      if (seen)break;
      Var *v = p_lookup_hashed(p,t.text,fe_token_hash(&t));
      if (!v || v->kind!=V_TYPEDEF) break;
      fe_attr_deprecated(p,fe_var_attrs(v),t);
      special = v->type;
      type_alias = t;
      seen = true;
    }
    p_next(p);
  }
  if (bitint.text && !extension_specifier && !p->extension_expression) {
    char feature[64];
    snprintf(feature,sizeof feature,"'%s_BitInt(%u)'",uns?"unsigned ":sign?"signed ":"",special->bits);
    fe_c23_extension(p->options,bitint.loc,feature);
  }
  if (!seen&&cmplx) {
    seen = dbl = true;
  }
  if (!seen && (sc&SC_AUTO)) {
    if (eq(start,"auto"))p_c11_compat(p,start.loc,"ISO C does not support 'auto' type deduction before C23");
    special = fe_basic(TY_VOID,0);
    sc |= SC_INFER;
    seen = true;
  }
  if (!seen && (sc&SC_CONSTEXPR) && eq(p_peek(p),";")) {
    /* Let the declaration diagnose the absent declarator once. */
    special = fe_basic(TY_VOID,0);
    seen = true;
  }
  if ((sc&(SC_AUTO|SC_CONSTEXPR))==(SC_AUTO|SC_CONSTEXPR) && !(sc&SC_INFER)) {
    fe_semantic_error(start.loc,(auto_after_constexpr||constexpr_before_type)?
      "'auto' used with 'constexpr'":"'constexpr' used with 'auto'");
    sc &= ~(SC_AUTO | SC_GNU_AUTO);
  }
  if (!seen && enum_base) {
    fe_semantic_error(start.loc,"no 'enum' underlying type specified");
    special = fe_integer(32,false,3);
    seen = true;
  }
  if (!seen) fe_error(start.loc,"expected a type specifier, got '%s'",start.text);
  if ((sc&SC_GNU_AUTO)&&!(sc&SC_INFER))
  fe_error(start.loc,"__auto_type cannot be combined with a type specifier");
  /* With an explicit type, auto is a storage class rather than deduction.
     Leave the other storage class in place when recovering the declaration. */
  if ((sc&SC_AUTO)&&!(sc&SC_INFER)) {
    if (sc&(SC_TYPEDEF|SC_STATIC|SC_EXTERN|SC_REGISTER)) {
      fe_semantic_error(start.loc,typedef_after_auto?"'typedef' used with 'auto'":
                        "multiple storage classes in declaration specifiers");
      sc &= ~SC_AUTO;
    }
    if (tls.text) {
      fe_semantic_error(tls.loc,"'%s' used with 'auto'",tls.text);
      if (!auto_after_type)sc &= ~SC_AUTO;
    }
  }
  Type *r = special;
  if (bitint.text) {
    if (longs)fe_semantic_error(bitint.loc,"both 'long' and '_BitInt' in declaration specifiers");
    if (sh)fe_semantic_error(bitint.loc,"both 'short' and '_BitInt' in declaration specifiers");
    if (cmplx)fe_semantic_error(bitint.loc,"both 'complex' and '_BitInt' in declaration specifiers");
    if (chr||it||fp||dbl||big)fe_semantic_error(bitint.loc,"two or more data types in declaration specifiers");
    cmplx = false;
    unsigned w = special->bits;
    if (!uns&&w==1) {
      fe_semantic_error(bitint.loc,"'signed _BitInt' argument must be at least 2");
      w = 2;
    }
    if (r->bits!=w||r->uns!=uns)r = fe_integer(w,uns,0);
  } else if (special) {
    bool bi = special->kind == TY_INT && !special->rank;
    if (chr||it||sh||longs||fp||dbl||big||((sign||uns)&&!bi)) fe_error(start.loc,"invalid combination of type specifiers");
    if (bi && (sign||uns || special->bits==1)) {
      if (!uns && special->bits==1 && !special->uns) fe_error(start.loc,"'signed _BitInt' argument must be at least 2");
      if (sign||uns) r = fe_integer(special->bits,uns,0);
    }
  } else if (fp||dbl) {
    if (chr||it||sh||big||sign||uns||(fp&&(dbl||longs))||longs>1) fe_error(start.loc,"invalid floating type specifiers");
    r = longs ? fe_long_double(p->options) : fe_basic(TY_FLOAT,fp?32:64);
  } else {
    if ((chr&&(it||sh||longs||big))||(sh&&(longs||big))||(big&&(it||longs))) fe_error(start.loc,"invalid integer type specifiers");
    r = chr && !sign && !uns ? fe_char(p->options&&p->options->plain_char_unsigned) :
    fe_integer(big?128:chr?8:sh?16:longs==2?64u:longs?(fe_pointer_bits==32?32u:64u):32,uns,
                 big?6:chr?1:sh?2:longs==2?5:longs?4:3);
    r->explicit_int_sign = sign;
  }
  if (cmplx) {
    if (r->kind!=TY_FLOAT)fe_error(start.loc,"unsupported non-floating complex component");
    r = fe_complex(r);
  }
  if (c23(p)&&attrs.fixed_enum_spec&&eq(p_peek(p),";")) {
    bool file = p_file_scope(p);
    if (sc&SC_INLINE)fe_semantic_error(start.loc,"'inline' in empty declaration");
    if (noreturn_spec.text)fe_semantic_error(noreturn_spec.loc,"'_Noreturn' in empty declaration");
    if (file&&(sc&SC_AUTO))fe_semantic_error(start.loc,"'auto' in file-scope empty declaration");
    if (file&&(sc&SC_REGISTER))fe_semantic_error(start.loc,"'register' in file-scope empty declaration");
    unsigned storage_only = sc&(SC_STATIC | SC_EXTERN | SC_TYPEDEF | (file
        ? 0 : SC_AUTO | SC_REGISTER));
    if (attrs.fixed_enum_body) {
      if (storage_only)fe_warn(start.loc,"useless storage class specifier in empty declaration");
      if (tls.text)fe_warn(tls.loc,"useless '%s' in empty declaration",tls.text);
      if (q)fe_warn(start.loc,"useless type qualifier in empty declaration");
      if (attrs.standard_align.text)fe_warn(attrs.standard_align.loc,"useless '_Alignas' in empty declaration");
    } else {
      const char *context = "in empty declaration with 'enum' underlying type";
      if (storage_only)fe_semantic_error(start.loc,"storage class specifier %s",context);
      if (tls.text)fe_semantic_error(tls.loc,"'%s' %s",tls.text,context);
      if (q)fe_semantic_error(start.loc,"type qualifier %s",context);
      if (attrs.standard_align.text)
      fe_semantic_error(attrs.standard_align.loc,"'%s' %s",attrs.standard_align.text,context);
    }
    attrs.standard_align = (Tok){0};
    q = 0;
  }
  if (attrs.introduced_tag&&(sc&SC_CONSTEXPR))
  underspecified_tag(attrs.introduced_tag->kind,fe_type_tag_name(attrs.introduced_tag),
                       attrs.defines_tag,attrs.tag_loc,literal?"'constexpr' compound literal":"underspecified object declaration");
  if (storage) *storage = sc;
  else if (sc) fe_error(start.loc,"storage class not allowed in type name");
  if (decl_attrs_out)fe_attr_merge(decl_attrs_out,attrs.diagnostics);
  else fe_attr_validate(p,attrs.diagnostics,ATTR_TYPE_ONLY);
  attrs.diagnostics = NULL;
  if ((sc&SC_TYPEDEF)&&attrs.standard_align.text)
  fe_error(attrs.standard_align.loc,"standard alignment specifier is not allowed on a typedef");
  attrs.introduced_tag = NULL;
  if ((q&Q_ATOMIC)&&!(sc&SC_INFER)&&!atomic_type_ok(r,false,atomic_token,type_alias.text))q &= ~Q_ATOMIC;
  if (r->kind==TY_POSIT&&(q&Q_SEG))fe_error(start.loc,"named address spaces for posit are not supported");
  if (r->kind==TY_FN) {
    if (q&Q_CONST)ignored_function_cv(p,r,const_token,"const",type_alias.text);
    if (q&Q_VOLATILE)ignored_function_cv(p,r,volatile_token,"volatile",type_alias.text);
    q &= ~(Q_CONST | Q_VOLATILE);
  }
  if (enum_base&&(q&Q_RESTRICT)) {
    fe_semantic_error(restrict_token.loc,"invalid use of 'restrict' in 'enum' underlying type");
    q &= ~Q_RESTRICT;
  }
  if ((q&Q_RESTRICT)&&!(sc&SC_INFER)) {
    r = fe_restrict_type(r,restrict_token.loc,type_alias.text);
    q &= ~Q_RESTRICT;
  }
  if (attrs.standard_effects) {
    if (r->kind!=TY_FN)reject_standard_effects(p,attrs.standard_effect_at,EFFECT_IGNORED);
    else r = fe_function_effects(r,attrs.standard_effects);
    attrs.standard_effects = 0;
    attrs.standard_effect_at = NULL;
  }
  if (attrs.leading_effect_at&&(!decl_attrs_out||eq(p_peek(p),";"))) {
    reject_standard_effects(p,attrs.leading_effect_at,EFFECT_IGNORED);
    attrs.leading_effect_at = NULL;
  }
  check_segment_qualifiers(r,q,start.loc);
  if (enum_base&&(q&Q_SEG))fe_error(start.loc,"named address space on an enum underlying type");
  return record_attrs(qualify_elements(r,q),&attrs);
}
Type *p_typespec_attrs(Parser *p,unsigned *storage,FeAttrs **decl_attrs_out) {
  return typespec(p,storage,decl_attrs_out,false,false);
}
Type *p_typespec_literal(Parser *p,unsigned *storage) {
  return typespec(p,storage,NULL,true,false);
}
Type *p_typespec(Parser *p,unsigned *storage) {
  return p_typespec_attrs(p,storage,NULL);
}

#include "types_declarator.inc"
#include "types_compatible.inc"
#include "types_tags.inc"
