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
  if(!left){left=256;next=fe_alloc(left*sizeof *next);}
  Type *t=next++; --left;
  t->kind=kind; t->size=size; t->align=align; t->bits=size*CHAR_BIT;
  return t;
}

Type *fe_integer(unsigned bits, bool uns, unsigned rank) {
  /* _BitInt objects use a power-of-two container in this LP64 ABI. */
  unsigned size=1;
  while (size < (bits+7)/8 && size<=UINT_MAX/2) size*=2;
  /* The AMD64 psABI stores bit-precise values over 64 bits as an array
     of 64-bit limbs. __int128 is different: its required alignment is 16. */
  unsigned maxalign=rank?16:8;
  Type *t=type_new(TY_INT,size,size>maxalign?maxalign:size);
  t->bits=bits;
  t->rank=rank;
  t->uns=uns;
  return t;
}

Type *fe_char(bool uns) { Type *t=fe_integer(8,uns,1);t->is_plain_char=true;return t; }

Type *fe_wchar(const FeOptions *o) {
  if (o && o->short_wchar) return fe_integer(16, true, 2);
  /* Linux AAPCS64 defines wchar_t as unsigned int; x86-64 and RV64 use int. */
  return fe_integer(32, o && o->target == FE_TARGET_AARCH64, 3);
}

static unsigned fe_pointer_bits = 64;
static FeTarget fe_current_target = FE_TARGET_X86_64;

void fe_set_pointer_width(unsigned bits) { fe_pointer_bits = bits == 32 ? 32 : 64; }
unsigned fe_pointer_width(void) { return fe_pointer_bits; }
void fe_set_target(FeTarget target) { fe_current_target = target; }

Type *fe_basic(TypeKind k,unsigned bits) {
  switch(k) {
  case TY_INT: return fe_integer(bits,false,bits<=8?1:bits<=16?2:bits<=32?3:bits<=64?4:6);
  case TY_BOOL: { Type *t=type_new(k,1,1); t->bits=1; t->uns=true; return t; }
  case TY_FLOAT: { unsigned n=bits<=16?2:bits<=32?4:bits<=64?8:16; Type *t=type_new(k,n,n); t->bits=bits; return t; }
  case TY_VOID: case TY_FN: { Type *t=type_new(k,0,1); t->incomplete=k==TY_VOID; return t; }
  case TY_NULLPTR: case TY_PTR:
    return type_new(k, fe_pointer_bits / 8, fe_pointer_bits / 8);
  case TY_POSIT: {
    if(bits!=32&&bits!=64)fe_error((SrcLoc){0},"invalid internal posit width");
    return type_new(k,bits/8,bits/8);
  }
  default: return type_new(k,0,1);
  }
}
Type *fe_long_double(const FeOptions *options) {
  bool binary64=options&&options->long_double_64;
  Type *t=fe_basic(TY_FLOAT,binary64?64:80);
  if(binary64)t->rank=FE_FLOAT_LDOUBLE64_RANK;
  return t;
}
Type *fe_complex(Type *component) {
  Type *t=type_new(TY_COMPLEX,2*component->size,component->align);t->base=component;t->bits=2*component->bits;
  return t;
}
Type *fe_ptr(Type *base) { Type *t=fe_basic(TY_PTR,fe_pointer_bits); t->base=base; return t; }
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
    const char *const names[] = {"__stack", "__gr_top", "__vr_top",
                                 "__gr_offs", "__vr_offs"};
    Field **next = &rec->fields;
    for (unsigned j = 0; j < 5; j++) {
      Field *f = fe_ast_alloc(sizeof *f);
      *f = (Field){.name = names[j], .type = j < 3 ? ptr : i32,
                   .offset = j < 3 ? j * 8u : 24u + (j - 3u) * 4u};
      *next = f; next = &f->next;
    }
    return lists[target] = rec;
  }
  if (target == FE_TARGET_RV64)
    /* LP64D va_list is a pointer to the next argument slot. */
    return lists[target] = ptr;
  /* SysV AMD64 psABI, as an array (not pointer or bare record). The array
     reliably adjusts to a cursor pointer at a function parameter. */
  Type *cursor=type_new(TY_STRUCT,24,8);
  fe_type_set_tag(cursor,cursor,"__va_list_tag");
  Type *u32=fe_integer(32,true,3);
  const char *const names[]={"gp_offset","fp_offset","overflow_arg_area","reg_save_area"};
  Field **next=&cursor->fields;
  for(unsigned j=0;j<4;j++){
    Field *f=fe_ast_alloc(sizeof *f);
    *f=(Field){.name=names[j],.type=j<2?u32:ptr,.offset=j<2?j*4:8+(j-2)*8};
    *next=f;next=&f->next;
  }
  lists[target]=type_new(TY_ARRAY,24,8);lists[target]->base=cursor;lists[target]->count=1;
  return lists[target];
}
bool fe_is_integer(Type *t) {
  return t && (t->kind==TY_INT || t->kind==TY_BOOL || t->kind==TY_ENUM);
}
static Type *promote(Type *t) {
  if (t->kind==TY_ENUM && t->base) t=t->base;
  if (t->kind==TY_BOOL || (t->kind==TY_INT && t->rank && t->rank<3)) return fe_integer(32,false,3);
  return t;
}
Type *fe_usual(Type *a,Type *b) {
  if(a->kind==TY_COMPLEX||b->kind==TY_COMPLEX)return fe_complex(fe_usual(a->kind==TY_COMPLEX?a->base:a,b->kind==TY_COMPLEX?b->base:b));
  if (a->kind==TY_FLOAT || b->kind==TY_FLOAT) {
    if (a->kind!=TY_FLOAT) return b;
    if (b->kind!=TY_FLOAT) return a;
    if(a->bits==16&&b->bits==16&&a->float_family!=b->float_family)
      return a->float_family==FE_FLOAT_BF16?b:a;
    if(a->bits==b->bits&&(a->rank||b->rank)){
      /* Explicit _Float64 ranks above a standard type of the same
         format, while long double ranks above double and _Float32x. */
      if(a->float_family==64||b->float_family==64)return a->float_family==64?a:b;
      return a->rank>=b->rank?a:b;
    }
    return a->bits >= b->bits?a:b;
  }
  a=promote(a); b=promote(b);
  /* Rank first follows precision, then distinguishes same-width long/long
     long and prefers a standard type over same-width _BitInt. */
  if (a->bits < b->bits || (a->bits==b->bits && a->rank < b->rank)) {
    Type *tmp=a; a=b; b=tmp;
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
struct FunctionEffectAttr { Tok token; FunctionEffectAttr *next; };
typedef struct {
  unsigned alignment,unaltered_alignment,standard_alignment,vector_bytes,vector_align; bool packed,type_alias;
  Tok mode,transparent,call_abi,standard_align,gnu_effect_at,vector_at;
  FunctionEffectAttr *standard_effect_at,*leading_effect_at;
  unsigned standard_effects,gnu_effects;
  FeAttrs *diagnostics;
  Type *introduced_tag; SrcLoc tag_loc; bool defines_tag,fixed_enum_spec,fixed_enum_body;
} Attrs;
static bool gnu_attribute(Parser *p) {
  return eq(p_peek(p),"__attribute__")||eq(p_peek(p),"__attribute");
}
static bool attr_start(Parser *p) {
  /* Only GNU's leading underscore, a bracket, or its <: digraph can
     introduce attributes. Most declarator lookaheads are ordinary names
     or punctuation, so avoid repeated full token comparisons there. */
  const char *s=p_peek(p).text;
  if (!s) return false;
  if (s[0]=='_') return gnu_attribute(p);
  return (s[0]=='[' || s[0]=='<') && fe_has_brackets(p);
}
/* GNU accepts both name and __name__. Normalize the comparison span
   once per attribute, keeping the original token for diagnostics. */
typedef struct { const char *text; size_t len; } AttrName;
static AttrName attribute_name(Tok t) {
  const char *s=t.text;
  size_t n=strlen(s);
  if(n>=4 && s[0]=='_' && s[1]=='_' && s[n-2]=='_' && s[n-1]=='_'){
    s+=2;n-=4;
  }
  return (AttrName){s,n};
}
static inline bool attr_matches(AttrName name,const char *s,size_t len) {
  return name.len==len && !memcmp(name.text,s,len);
}
#define attr_is(name,word) attr_matches((name),"" word,sizeof(word)-1)
#define attr_name(t,word) attr_is(attribute_name(t),word)
static void expect_alignment(Attrs *a,Tok at,uint64_t n) {
  if(n>UINT_MAX || (n && (n & (n-1))))fe_error(at.loc,"alignment must be zero or a power of two");
  if(n>a->alignment)a->alignment=(unsigned)n;
}
static uint64_t constant(Parser *p);
typedef enum { ALIAS_DECL, ALIAS_BRACKET_TYPE, ALIAS_TYPE } AliasSite;
/* Legacy GNU syntax may attach aliases and deprecation to the declaration
   from specifier or suffix positions where bracket attributes name a type. */
static void parse_attributes(Parser *p,Attrs *a,bool gnu_only,bool *nonempty,FeAttrs **legacy,AliasSite alias_site) {
  while(gnu_only?gnu_attribute(p):attr_start(p)) {
    bool bracket=fe_has_brackets(p);
    if(bracket){
      if(!p->extension_expression)
        fe_c23_extension(p->options,p_peek(p).loc,"'[[]]' attributes");
      p_expect(p,"[");p_expect(p,"[");
    }
    else {p_next(p);p_expect(p,"(");p_expect(p,"(");}
    while(!eq(p_peek(p),bracket?"]":")")) {
      if(p_accept(p,","))continue;
      Tok w=p_next(p);
      if(w.kind!=T_IDENT)fe_error(w.loc,"expected attribute name");
      if(nonempty)*nonempty=true;
      bool foreign=false, vendor=!bracket;Tok scope={0};
      if(p_accept(p,"::")){
        scope=w;vendor=attr_name(w,"gnu");foreign=!vendor;w=p_next(p);
        if(w.kind!=T_IDENT)fe_error(w.loc,"expected attribute identifier after '::'");
      }
      AttrName name=attribute_name(w);
      if((vendor||(scope.text&&attr_name(scope,"clang")))&&attr_is(name,"musttail"))
        fe_error(w.loc,"musttail must be a standalone attribute immediately before return");
      FeAttrKind standard=bracket&&!vendor&&!foreign?fe_standard_attr(w):ATTR_NONE;
      if(standard)fe_attr_parse(p,&a->diagnostics,standard,w);
      else if(vendor && attr_is(name,"deprecated"))
        fe_attr_parse(p,bracket?&a->diagnostics:legacy,bracket?ATTR_DEPRECATED:ATTR_LEGACY_DEPRECATED,w);
      else if(bracket&&!vendor&&!foreign&&attr_is(name,"fallthrough"))
        fe_attr_parse(p,&a->diagnostics,ATTR_FALLTHROUGH,w);
      else if(bracket && vendor && attr_is(name,"const"))fe_attr_parse(p,&a->diagnostics,ATTR_GNU_CONST,w);
      else if(vendor && attr_is(name,"unused"))fe_attr_parse(p,&a->diagnostics,ATTR_MAYBE_UNUSED,w);
      else if(vendor && attr_is(name,"cleanup"))fe_attr_parse(p,&a->diagnostics,ATTR_CLEANUP,w);
      else if(vendor && attr_is(name,"used"))fe_attr_parse(p,&a->diagnostics,ATTR_USED,w);
      else if(vendor && attr_is(name,"retain"))fe_attr_parse(p,&a->diagnostics,ATTR_RETAIN,w);
      else if(vendor && attr_is(name,"section"))fe_attr_parse(p,&a->diagnostics,ATTR_SECTION,w);
      else if(vendor && attr_is(name,"weak"))fe_attr_parse(p,&a->diagnostics,ATTR_WEAK,w);
      else if(vendor && attr_is(name,"alias")){
        if(alias_site==ALIAS_TYPE||(bracket&&alias_site==ALIAS_BRACKET_TYPE))fe_attr_type_alias(p,w);
        else fe_attr_parse(p,bracket?&a->diagnostics:legacy,ATTR_ALIAS,w);
      }
      else if(vendor && attr_is(name,"visibility"))fe_attr_parse(p,&a->diagnostics,ATTR_VISIBILITY,w);
      else if(vendor && attr_is(name,"uninitialized"))fe_attr_parse(p,&a->diagnostics,ATTR_UNINITIALIZED,w);
      else if(vendor && attr_is(name,"returns_twice"))fe_attr_parse(p,&a->diagnostics,ATTR_RETURNS_TWICE,w);
      else if(vendor && attr_is(name,"constructor"))fe_attr_parse(p,&a->diagnostics,ATTR_CONSTRUCTOR,w);
      else if(vendor && attr_is(name,"destructor"))fe_attr_parse(p,&a->diagnostics,ATTR_DESTRUCTOR,w);
      else if(vendor && attr_is(name,"gnu_inline"))fe_attr_parse(p,&a->diagnostics,ATTR_GNU_INLINE,w);
      else if(vendor && attr_is(name,"hot"))fe_attr_parse(p,&a->diagnostics,ATTR_HOT,w);
      else if(vendor && attr_is(name,"cold"))fe_attr_parse(p,&a->diagnostics,ATTR_COLD,w);
      else if(vendor && attr_is(name,"noinline"))fe_attr_parse(p,&a->diagnostics,ATTR_NOINLINE,w);
      else if(vendor && attr_is(name,"noipa"))fe_attr_parse(p,&a->diagnostics,ATTR_NOIPA,w);
      else if(vendor && attr_is(name,"always_inline"))fe_attr_parse(p,&a->diagnostics,ATTR_ALWAYS_INLINE,w);
      else if(vendor && attr_is(name,"target"))fe_attr_x64_target(p,&a->diagnostics,w);
      else if(vendor && attr_is(name,"address_space"))
        fe_error(w.loc,"address_space attribute is unsupported; use __seg_fs or __seg_gs for x86 named address spaces");
      else if(vendor && attr_is(name,"transparent_union"))a->transparent=w;
      else if(vendor && (attr_is(name,"ms_abi")||attr_is(name,"sysv_abi")||attr_is(name,"preserve_none"))){
        if(p_accept(p,"("))
          fe_error(w.loc,"'%s' calling convention attribute does not take arguments",w.text);
        if(attr_is(name,"preserve_none")&&(!p->options||!p->options->native_musttail))
          fe_error(w.loc,"preserve_none requires the native x86-64 SysV scalar ABI");
        if(a->call_abi.text&&(attr_name(a->call_abi,"ms_abi")!=attr_is(name,"ms_abi")||
                             attr_name(a->call_abi,"preserve_none")!=attr_is(name,"preserve_none")))
          fe_error(w.loc,"conflicting ms_abi and sysv_abi attributes");
        a->call_abi=w;
      }
      else if(vendor && attr_is(name,"packed"))a->packed=true;
      else if(vendor && attr_is(name,"aligned")) {
        uint64_t n=16;if(p_accept(p,"(")){n=constant(p);p_expect(p,")");}expect_alignment(a,w,n);
      } else if(vendor && attr_is(name,"mode")) {
        p_expect(p,"(");a->mode=p_next(p);p_expect(p,")");
        if(attr_name(a->mode,"V4SF")&&(!p->options||p->options->no_sse||p->options->no_sse2))
          fe_error(w.loc,"mode V4SF requires native SSE vector support");
      } else if(vendor && attr_is(name,"vector_size")) {
        p_expect(p,"(");uint64_t size=constant(p);p_expect(p,")");
        if((size!=8&&size!=16&&size!=32&&size!=64)||!p->options||
           (size>16&&fe_current_target!=FE_TARGET_X86_64)||p->options->no_sse||p->options->no_sse2)
          fe_error(w.loc,"native vector_size requires 8/16 bytes with SSE or 32/64-byte storage on x86-64 SysV");
        /* GCC supports declaring storage for wide vectors even at SSE2,
           e.g. the dynamic linker's audit ABI. Value operations still
           require the corresponding ISA. Match baseline SysV alignment. */
        unsigned features=p->function?p->options->x64_subfeatures:p->pragma_xfeatures;
        unsigned limit=(features&(1u<<FE_XF_AVX512F))?64:
                       (features&(1u<<FE_XF_AVX))?32:16;
        a->vector_at=w;a->vector_bytes=(unsigned)size;
        a->vector_align=size<limit?(unsigned)size:limit;
      } else if(!foreign&&(attr_is(name,"reproducible")||attr_is(name,"unsequenced"))) {
        /* Retain the attached type property without making an optimizer
           assumption about bodies or calls. Placement is checked below. */
        Tok paren=p_peek(p);
        bool unsequenced=attr_is(name,"unsequenced");
        if(p_accept(p,"(")){
          const char *effect=unsequenced?"unsequenced":"reproducible";
          fe_semantic_error(paren.loc,"'%s' attribute does not take any arguments",effect);
          Tok arg=p_peek(p);
          if(!eq(arg,")"))fe_semantic_error(arg.loc,"expected ')' before attribute argument '%s'",arg.text);
          p_skip_attr_args(p);
        } else if(vendor){
          a->gnu_effects|=unsequenced?FE_FN_UNSEQUENCED:FE_FN_REPRODUCIBLE;
          a->gnu_effect_at=w;
        } else {
          a->standard_effects|=unsequenced?FE_FN_UNSEQUENCED:FE_FN_REPRODUCIBLE;
          FunctionEffectAttr *at=fe_ast_alloc(sizeof *at);
          /* Retain every spelling site for required diagnostics, even
             when duplicate valid attributes denote a single type effect. */
          w.text=unsequenced?"unsequenced":"reproducible";w.has_spelling=false;
          *at=(FunctionEffectAttr){w,a->standard_effect_at};a->standard_effect_at=at;
        }
      } else if(vendor && (attr_is(name,"scalar_storage_order")||attr_is(name,"weakref")))
        fe_error(w.loc,"unsupported ABI-affecting attribute '%s'",w.text);
      else {
        /* Do not diagnose known standard spellings whose placement/codegen
           policy is not implemented here. GNU legacy annotations likewise
           retain their historic permissiveness. */
        bool gnu_hint=vendor&&attr_is(name,"pure");
        if(bracket&&!gnu_hint)fe_attr_ignored(p,scope,w);
        if(p_accept(p,"("))p_skip_attr_args(p);
      }
      if(!p_accept(p,","))break;
    }
    p_expect(p,bracket?"]":")");p_expect(p,bracket?"]":")");
  }
}
static void misplaced_function_effect(Parser *p,Tok t){
  if(t.text&&(!p->options||!p->options->no_attributes))
    fe_warn(t.loc,"'%s' attribute can only be applied to function declarators or type specifiers with function type [-Wattributes]",t.text);
}
typedef enum { EFFECT_IGNORED, EFFECT_DECLARATION, EFFECT_NON_FUNCTION } EffectContext;
static void reject_standard_effects(Parser *p,FunctionEffectAttr *attr,EffectContext context){
  const FeOptions *o=p->options;
  if(o&&o->no_attributes)return;
  for(;attr;attr=attr->next){
    Tok at=attr->token;
    if(context==EFFECT_IGNORED)fe_attr_ignored(p,(Tok){0},at);
    else if(context==EFFECT_DECLARATION){
      const char *rule="standard '%s' attribute can only be applied to function declarators or type specifiers with function type [-Wattributes]";
      if(o&&(o->pedantic_errors||(o->werror&&!o->quiet)))fe_semantic_error(at.loc,rule,at.text);
      else fe_warn(at.loc,rule,at.text);
    }else{
      const char *rule="'%s' attribute only applies to function types [-Wattributes]";
      if(o&&o->werror&&!o->quiet)fe_semantic_error(at.loc,rule,at.text);
      else fe_warn(at.loc,rule,at.text);
    }
  }
}
static bool function_or_pointer(Type *t){
  return t->kind==TY_FN||(t->kind==TY_PTR&&t->base->kind==TY_FN);
}
static void attributes(Parser *p,Attrs *a) {
  parse_attributes(p,a,false,NULL,&a->diagnostics,ALIAS_DECL);
}
/* GNU attribute lists after a named label belong to that label. A following
   standard attribute list starts the next declaration or statement instead. */
FeAttrs *p_gnu_label_attrs(Parser *p,bool *nonempty) {
  Attrs a={0};
  parse_attributes(p,&a,true,nonempty,&a.diagnostics,ALIAS_DECL);
  return a.diagnostics;
}
/* Statements and labels see the same attribute-token grammar as declarations;
 * callers rewind only when the following token identifies a declaration. */
FeAttrs *p_statement_attrs(Parser *p) {
  Attrs a={0};
  if(fe_has_brackets(p))attributes(p,&a);
  if(a.standard_effect_at){
    Tok after=p_peek(p);
    bool label=(after.kind==T_IDENT&&p->pos+1<p->len&&eq(p->toks[p->pos+1],":"))||
               eq(after,"case")||eq(after,"default");
    reject_standard_effects(p,a.standard_effect_at,label?EFFECT_NON_FUNCTION:EFFECT_IGNORED);
  }
  misplaced_function_effect(p,a.gnu_effect_at);
  return a.diagnostics;
}
/* Alignment on an object declaration applies to the complete derived type
   (alignas(32) int *p aligns p, not the pointed-to int). Preserve that
   distinction while passing a common specifier through multiple declarators. */
typedef struct SpecAttr SpecAttr;
struct SpecAttr { Type *anchor,*base; Attrs attrs; SpecAttr *next; };
enum { ATTR_BUCKETS=256 };
static SpecAttr *decl_attrs[ATTR_BUCKETS];
static unsigned attr_bucket(const Type *t){return (unsigned)(((uintptr_t)t>>4) % ATTR_BUCKETS);}
static const Attrs *final_attrs(const Type *t) {
  static const Attrs empty;
  for(SpecAttr *r=decl_attrs[attr_bucket(t)];r;r=r->next)
    if(r->anchor==t && !r->base)return &r->attrs;
  return &empty;
}
unsigned fe_aggregate_preferred_alignment(const Type *t) {
  unsigned preferred=t->kind==TY_ARRAY?fe_vector_preferred_alignment(t->base):
                     t->tag?t->tag->preferred_align:t->align;
  if(preferred<=t->align)return t->align;
  const Attrs *a=final_attrs(t);
  if(a->type_alias&&(a->alignment||a->packed))return t->align;
  return preferred;
}
static Type *record_attrs(Type *t,const Attrs *a) {
  /* A typedef with no prefix attributes needs no temporary type or table
     entry. Its storage class travels with each declarator, including any
     suffix attributes that can change the alignment of the alias. */
  if(!a->alignment && !a->packed && !a->standard_align.text && !a->mode.text &&
     !a->transparent.text && !a->call_abi.text && !a->vector_at.text &&
     !a->gnu_effects && !a->leading_effect_at)return t;
  Type *anchor=fe_ast_alloc(sizeof *anchor);*anchor=*t;
  unsigned h=attr_bucket(anchor);SpecAttr *r=fe_ast_alloc(sizeof *r);*r=(SpecAttr){anchor,t,*a,decl_attrs[h]};decl_attrs[h]=r;
  return anchor;
}
/* The native SysV path uses a scalar parameter home. Restrict transparent
   unions to representations we can pass in that home without reclassification. */
static void mark_transparent(Type *t,Tok attr) {
  Field *first=t->fields;
  if(t->kind!=TY_UNION||!first||t->incomplete)
    fe_error(attr.loc,"transparent_union requires a complete union");
  Type *a=first->type;
  bool integer=fe_is_integer(a)||a->kind==TY_PTR;
  if(!integer||!a->size||a->size>16||a->size!=t->size||a->bits!=a->size*8)
    fe_error(attr.loc,"unsupported transparent_union first member representation");
  for(Field *f=first;f;f=f->next){
    Type *b=f->type;
    bool whole=fe_is_bool(b)||b->bits==b->size*8;
    bool scalar=fe_is_integer(b)||b->kind==TY_PTR||
                (b->kind==TY_FLOAT&&(b->bits==32||b->bits==64));
    if(f->bit_width||f->offset||b->size!=a->size||!whole||!scalar||b->is_atomic)
      fe_error(attr.loc,"incompatible transparent_union member representation");
  }
  t->transparent_union=true;
}
static Type *apply_call_abi(Type *t,Tok at) {
  if(t->kind!=TY_FN&&t->kind!=TY_PTR&&t->kind!=TY_ARRAY)
    fe_error(at.loc,"%s requires a function type",at.text);
  bool ms=attr_name(at,"ms_abi"),pn=attr_name(at,"preserve_none");
  if(pn&&t->kind==TY_FN){
    if(!t->prototype||t->vararg||t->old_style||
       (t->base->kind!=TY_VOID&&t->base->kind!=TY_PTR&&
        !(t->base->kind==TY_INT&&t->base->bits<=64)))
      fe_error(at.loc,"preserve_none requires a fixed prototype with integer, pointer or void result");
    unsigned n=0;
    for(const Var *v=t->params;v;v=v->next)
      if(++n>6||(v->type->kind!=TY_PTR&&!(v->type->kind==TY_INT&&v->type->bits<=64)))
        fe_error(at.loc,"preserve_none supports up to six integer or pointer arguments");
  }
  if(t->kind==TY_FN&&t->explicit_x64_abi){
    if(t->ms_abi!=ms||t->preserve_none!=pn)
      fe_error(at.loc,"conflicting ms_abi and sysv_abi attributes");
    return t;
  }
  Type *r=fe_ast_alloc(sizeof(*r));*r=*t;
  if(r->kind==TY_FN){r->ms_abi=ms;r->preserve_none=pn;r->explicit_x64_abi=true;}
  else r->base=apply_call_abi(r->base,at);
  return r;
}
static Type *apply_vector(Type *t,Tok at,unsigned bytes,unsigned align) {
  if(t->kind==TY_VECTOR)return t;
  Type *r=fe_ast_alloc(sizeof(*r));*r=*t;
  if(t->kind==TY_PTR||t->kind==TY_FN||t->kind==TY_ARRAY){
    r->base=apply_vector(t->base,at,bytes,align);
    if(t->kind==TY_ARRAY){
      r->align=r->base->align;
      /* A nested zero-length array has a zero-size element type; the
         division below must not use it as a divisor. */
      if(r->base->size && t->count>UINT_MAX/r->base->size)
        fe_error(at.loc,"vector array size overflow");
      r->size=(unsigned)(t->count*r->base->size);
    }
    return r;
  }
  bool integer=t->kind==TY_INT&&t->rank&&
    (t->bits==8||t->bits==16||t->bits==32||t->bits==64);
  bool floating=t->kind==TY_FLOAT&&
    ((!t->float_family&&(t->bits==32||t->bits==64))||
     (t->bits==16&&(t->float_family==16||t->float_family==FE_FLOAT_BF16)));
  if(!(integer||floating)||t->is_atomic)
    fe_error(at.loc,"native vector_size requires plain 8/16/32/64-bit integer, _Float16, __bf16, float or double lanes");
  Type *lane=fe_ast_alloc(sizeof(*lane));*lane=*t;
  lane->is_const=lane->is_volatile=lane->is_restrict=false;
  r->kind=TY_VECTOR;r->base=lane;
  r->align=align;r->size=bytes;r->bits=8*bytes;r->vector_preferred_align=bytes;r->count=r->bits/t->bits;
  return r;
}
static Type *clone_final_type(Type *t);
Type *fe_function_effects(Type *t,unsigned effects) {
  if(t->kind!=TY_FN || !(effects&~t->fn_effects))return t;
  Type *r=clone_final_type(t);
  r->fn_effects|=effects;
  return r;
}
static Type *apply_attrs(Type *t,const Attrs *a) {
  if(t->address_space&&(a->mode.text||a->vector_at.text))
    fe_error(a->mode.text?a->mode.loc:a->vector_at.loc,"representation-changing attributes on x86 named address spaces are unsupported");
  if(a->gnu_effects){
    if(t->kind==TY_PTR&&t->base->kind==TY_FN){
      Type *base=fe_function_effects(t->base,a->gnu_effects);
      if(base!=t->base){t=clone_final_type(t);t->base=base;}
    } else t=fe_function_effects(t,a->gnu_effects);
  }
  if(a->call_abi.text)t=apply_call_abi(t,a->call_abi);
  if(a->mode.text&&attr_name(a->mode,"V4SF")) {
    /* glibc's link.h uses the legacy GCC vector mode for GCC < 4.
       It is exactly four binary32 lanes, not a scalar mode. */
    Type *lane=t->kind==TY_VECTOR?t->base:t;
    if(lane->kind!=TY_FLOAT||lane->bits!=32||lane->float_family||
       (t->kind==TY_VECTOR&&t->size!=16))
      fe_error(a->mode.loc,"mode V4SF requires a float type");
    t=apply_vector(t,a->mode,16,16);
  } else if(a->mode.text) {
    unsigned bits=attr_name(a->mode,"QI")?8:attr_name(a->mode,"HI")?16:attr_name(a->mode,"SI")?32:
        attr_name(a->mode,"DI")||attr_name(a->mode,"word")||attr_name(a->mode,"pointer")?64:attr_name(a->mode,"TI")?128:0;
    unsigned fbits=attr_name(a->mode,"SF")||attr_name(a->mode,"SC")?32:
        attr_name(a->mode,"DF")||attr_name(a->mode,"DC")?64:
        attr_name(a->mode,"XF")||attr_name(a->mode,"XC")?80:
        attr_name(a->mode,"TF")||attr_name(a->mode,"TC")?128:0;
    if(fbits && (t->kind==TY_FLOAT || t->kind==TY_COMPLEX)) {
      Type *r=fe_basic(TY_FLOAT,fbits);if(fbits==128)r->float_family=128;
      if(t->kind==TY_COMPLEX)r=fe_complex(r);
      r->is_const=t->is_const;r->is_volatile=t->is_volatile;r->is_atomic=t->is_atomic;t=r;
    } else {
    if(!bits || !fe_is_integer(t))fe_error(a->mode.loc,"unsupported mode attribute '%s'",a->mode.text);
    Type *r=fe_integer(bits,t->uns,bits<=8?1:bits<=16?2:bits<=32?3:bits<=64?4:6);
    r->explicit_int_sign=t->explicit_int_sign;
    r->is_const=t->is_const;r->is_volatile=t->is_volatile;r->is_atomic=t->is_atomic;t=r;
    }
  }
  if(a->vector_at.text)t=apply_vector(t,a->vector_at,a->vector_bytes,a->vector_align);
  if(a->alignment || a->packed || a->standard_align.text) {
    unsigned old_align=t->align;
    /* C23 6.7.6 forbids reducing an object or member's alignment below its
       type's minimum via alignas/_Alignas (except alignas(0), a no-op).
       Defer the check on TY_VOID placeholders until auto deduces the type. */
    if(a->standard_alignment && a->standard_alignment<t->align && t->kind!=TY_VOID)
      fe_semantic_error(a->standard_align.loc,"'%s' specifier cannot reduce alignment from %u to %u",
                        a->standard_align.text,t->align,a->standard_alignment);
    Type *r=fe_ast_alloc(sizeof *r);*r=*t;r->align=a->alignment?a->alignment:1;
    if(!a->packed && !a->type_alias && r->align<t->align)r->align=t->align;
    if(r->kind==TY_VECTOR){
      if(a->type_alias||a->packed)r->vector_preferred_align=r->align;
      else if(r->align>r->vector_preferred_align)r->vector_preferred_align=r->align;
    }
    unsigned h=attr_bucket(r);SpecAttr *m=fe_ast_alloc(sizeof *m);*m=(SpecAttr){r,NULL,*a,decl_attrs[h]};
    m->attrs.unaltered_alignment=old_align;decl_attrs[h]=m;
    t=r;
  }
  if(a->transparent.text) {
    Type *r=fe_ast_alloc(sizeof *r);*r=*t;mark_transparent(r,a->transparent);t=r;
  }
  return t;
}

static Type *clone_final_type(Type *t) {
  Type *r=fe_ast_alloc(sizeof *r);*r=*t;
  const Attrs *a=final_attrs(t);
  if(a->alignment||a->packed||a->standard_align.text) {
    unsigned h=attr_bucket(r);
    SpecAttr *m=fe_ast_alloc(sizeof *m);*m=(SpecAttr){r,NULL,*a,decl_attrs[h]};decl_attrs[h]=m;
  }
  return r;
}
/* Restore the type's own alignment when typeof/typeof_unqual inspects an
   object or member whose declaration carries alignas/aligned/packed. */
static Type *type_without_decl_align(Type *t,const Attrs *a) {
  Type *r=fe_ast_alloc(sizeof *r);*r=*t;
  r->align=a->unaltered_alignment;
  return r;
}
Type *fe_reapply_decl_attrs(Type *t, Type *placeholder) {
  const Attrs *attrs=final_attrs(placeholder);
  if(!attrs->alignment && !attrs->packed && !attrs->standard_align.text)return t;
  Attrs a=*attrs;
  a.type_alias=false;
  return apply_attrs(t,&a);
}

/* Store only one-byte indices in the lookup table. Resolve dialect switches
   once per parser, so an inactive keyword still participates in typedef lookup. */
typedef enum {
  W_NONE,W_VA_LIST,W_COMPLEX,W_CHAR,W_SHORT,W_INT,W_LONG,W_SIGNED,W_UNSIGNED,
  W_VOID,W_BOOL,W_FLOAT,W_DOUBLE,W_INT128,W_BITINT,W_STRUCT,W_UNION,W_ENUM,
  W_ATOMIC,W_TYPEOF,W_TYPEOF_UNQUAL,W_CONST,W_VOLATILE,W_RESTRICT,W_TYPEDEF,W_SEG_FS,W_SEG_GS,
  W_STATIC,W_EXTERN,W_AUTO,W_AUTO_TYPE,W_REGISTER,W_TLS,W_CONSTEXPR,W_NORETURN,
  W_INLINE,W_ALIGNAS,W_EXTENSION,W_POSIT32,W_POSIT64
} TypeWord;
enum { ALWAYS, C23_OR_LATER, C99_OR_LATER, BARE_TYPEOF, BARE_INLINE };
static const struct { const char *name; TypeWord word; unsigned dialect; } type_words[]={
  {"__builtin_va_list",W_VA_LIST,ALWAYS},{"_Complex",W_COMPLEX,ALWAYS},
  {"_Posit32",W_POSIT32,ALWAYS},{"_Posit64",W_POSIT64,ALWAYS},
  {"__complex",W_COMPLEX,ALWAYS},{"__complex__",W_COMPLEX,ALWAYS},
  {"char",W_CHAR,ALWAYS},{"short",W_SHORT,ALWAYS},{"int",W_INT,ALWAYS},{"long",W_LONG,ALWAYS},
  {"signed",W_SIGNED,ALWAYS},{"__signed",W_SIGNED,ALWAYS},
  {"__signed__",W_SIGNED,ALWAYS},{"unsigned",W_UNSIGNED,ALWAYS},
  {"void",W_VOID,ALWAYS},{"_Bool",W_BOOL,ALWAYS},
  {"bool",W_BOOL,C23_OR_LATER},{"float",W_FLOAT,ALWAYS},{"double",W_DOUBLE,ALWAYS},
  {"__int128",W_INT128,ALWAYS},{"_BitInt",W_BITINT,ALWAYS},
  {"struct",W_STRUCT,ALWAYS},{"union",W_UNION,ALWAYS},{"enum",W_ENUM,ALWAYS},
  {"_Atomic",W_ATOMIC,ALWAYS},{"typeof",W_TYPEOF,BARE_TYPEOF},
  {"__typeof",W_TYPEOF,ALWAYS},{"__typeof__",W_TYPEOF,ALWAYS},
  {"typeof_unqual",W_TYPEOF_UNQUAL,C23_OR_LATER},{"__typeof_unqual",W_TYPEOF_UNQUAL,ALWAYS},
  {"__typeof_unqual__",W_TYPEOF_UNQUAL,ALWAYS},
  {"const",W_CONST,ALWAYS},{"__const",W_CONST,ALWAYS},{"__const__",W_CONST,ALWAYS},
#if defined(__x86_64__) || defined(AIR_C23_TARGET_X86_64_LINUX_ELF)
  {"__seg_fs",W_SEG_FS,ALWAYS},{"__seg_gs",W_SEG_GS,ALWAYS},
#endif
  {"volatile",W_VOLATILE,ALWAYS},{"__volatile",W_VOLATILE,ALWAYS},
  {"__volatile__",W_VOLATILE,ALWAYS},
  {"restrict",W_RESTRICT,C99_OR_LATER},{"__restrict",W_RESTRICT,ALWAYS},
  {"__restrict__",W_RESTRICT,ALWAYS},
  {"typedef",W_TYPEDEF,ALWAYS},{"static",W_STATIC,ALWAYS},
  {"extern",W_EXTERN,ALWAYS},{"auto",W_AUTO,ALWAYS},
  {"register",W_REGISTER,ALWAYS},{"__auto_type",W_AUTO_TYPE,ALWAYS},
  {"_Thread_local",W_TLS,ALWAYS},
  {"thread_local",W_TLS,C23_OR_LATER},{"__thread",W_TLS,ALWAYS},
  {"constexpr",W_CONSTEXPR,C23_OR_LATER},
  {"_Noreturn",W_NORETURN,ALWAYS},{"inline",W_INLINE,BARE_INLINE},
  {"__inline",W_INLINE,ALWAYS},{"__inline__",W_INLINE,ALWAYS},
  {"_Alignas",W_ALIGNAS,ALWAYS},{"alignas",W_ALIGNAS,C23_OR_LATER},
  {"__extension__",W_EXTENSION,ALWAYS}
};
void p_init_type_words(Parser *p) {
  const FeOptions *o=p->options;
  const bool enabled[]={
    [ALWAYS]=true, [C23_OR_LATER]=!o||o->c23, [C99_OR_LATER]=!o||o->standard_year>=1999,
    [BARE_TYPEOF]=fe_bare_typeof(o), [BARE_INLINE]=fe_bare_inline(o)
  };
  enum { count=sizeof type_words/sizeof *type_words };
  _Static_assert(count<=FE_DECL_KEYWORD_SLOTS/2 && count<=UCHAR_MAX,"grow the decl keyword index");
  for(unsigned i=0;i<count;i++){
    if(!enabled[type_words[i].dialect])continue;
    unsigned slot=fe_name_hash(type_words[i].name)%FE_DECL_KEYWORD_SLOTS;
    while(p->decl_keyword_slots[slot])slot=(slot+1)%FE_DECL_KEYWORD_SLOTS;
    p->decl_keyword_slots[slot]=i+1;
  }
}
static TypeWord type_keyword(Parser *p,const Tok *t) {
  /* Macro-generated identifiers may lack a cached hash. A zero value is
     a miss in the cache, never a reason to bypass spelling equality. */
  const char *name=t->text;
  unsigned slot=(fe_token_hash(t)?fe_token_hash(t):fe_name_hash(name))%FE_DECL_KEYWORD_SLOTS;
  while(p->decl_keyword_slots[slot]){
    unsigned i=p->decl_keyword_slots[slot]-1;
    if(!strcmp(type_words[i].name,name))return type_words[i].word;
    slot=(slot+1)%FE_DECL_KEYWORD_SLOTS;
  }
  return W_NONE;
}
static unsigned ext_float(Tok t,unsigned *family) {
  unsigned n=0,id=0;
  if(t.text[0]!='_')return 0;
  if(eq(t,"_Float16"))n=id=16;
  else if(eq(t,"__bf16")){n=16;id=FE_FLOAT_BF16;}
  else if(eq(t,"_Float32"))n=id=32;
  else if(eq(t,"_Float64"))n=id=64;
  else if(eq(t,"_Float128")||eq(t,"__float128"))n=id=128;
  else if(eq(t,"_Float32x")){n=64;id=33;}
  else if(eq(t,"_Float64x")){n=80;id=65;}
  else if(eq(t,"__float80"))n=80;
  if(family)*family=id;
  return n;
}
static bool c23(Parser *p){return !p->options || p->options->c23;}
bool p_is_type(Parser *p) {
  size_t saved=p->pos;
  while(p_accept(p,"__extension__")){}
  Tok t=p_peek(p);
  bool starts=(t.kind==T_IDENT && (type_keyword(p,&t) || ext_float(t,NULL))) || attr_start(p);
  p->pos=saved;
  if(starts)return true;
  if (t.kind!=T_IDENT) return false;
  return p_is_typedef_name(p,t.text,fe_token_hash(&t));
}
enum { Q_CONST=1,Q_VOLATILE=2,Q_ATOMIC=4,Q_RESTRICT=8,Q_FS=16,Q_GS=32,Q_SEG=Q_FS|Q_GS };
static void check_segment_qualifiers(Type *t,unsigned q,SrcLoc at){
  if(!(q&Q_SEG) && !t->address_space)return;
  if((q&Q_SEG)==Q_SEG || (t->address_space==FE_ADDR_FS && (q&Q_GS)) ||
     (t->address_space==FE_ADDR_GS && (q&Q_FS)))
    fe_error(at,"conflicting x86 named address spaces");
  if(t->is_atomic || (q&Q_ATOMIC))fe_error(at,"atomic access to an x86 named address space is unsupported");
  if(t->kind!=TY_VOID && t->kind!=TY_PTR &&
     (!fe_is_integer(t)||t->bits>64) &&
     (t->kind!=TY_FLOAT||(t->bits!=32&&t->bits!=64)))
    fe_error(at,"only scalar integer, pointer, float and double x86 named address space targets are supported");
}
static unsigned word_qualifier(TypeWord word) {
  switch(word){
    case W_CONST:return Q_CONST;
    case W_VOLATILE:return Q_VOLATILE;
    case W_ATOMIC:return Q_ATOMIC;
    case W_RESTRICT:return Q_RESTRICT;
    case W_SEG_FS:return Q_FS;
    case W_SEG_GS:return Q_GS;
    default:return 0;
  }
}
static unsigned qualifier(Parser *p,Tok t) {
  return t.kind==T_IDENT?word_qualifier(type_keyword(p,&t)):0;
}
typedef struct QualRef QualRef;
struct QualRef { Type *root,*view; QualRef *next; };
static QualRef *waiting;
static void complete_qualifiers(Type *t) {
  QualRef **slot=&waiting;
  while(*slot) {
    QualRef *r=*slot;
    if(r->root!=t){slot=&r->next;continue;}
    bool c=r->view->is_const,v=r->view->is_volatile,a=r->view->is_atomic;
    *r->view=*t; r->view->is_const=c;r->view->is_volatile=v;r->view->is_atomic=a;
    *slot=r->next;
  }
}
static Type *qualify(Type *t,unsigned q) {
  if (!q) return t;
  Type *r=clone_final_type(t);
  r->is_const |= !!(q&Q_CONST); r->is_volatile |= !!(q&Q_VOLATILE); r->is_atomic |= !!(q&Q_ATOMIC);
  r->is_restrict |= !!(q&Q_RESTRICT);
  if(q&Q_SEG)r->address_space=q&Q_GS?FE_ADDR_GS:FE_ADDR_FS;
  if(t->incomplete && (t->kind==TY_STRUCT||t->kind==TY_UNION||t->kind==TY_ENUM)) {
    Type *root=t;
    for(QualRef *a=waiting;a;a=a->next)if(a->view==t){root=a->root;break;}
    QualRef *a=fe_ast_alloc(sizeof *a);*a=(QualRef){root,r,waiting};waiting=a;
  }
  return r;
}
/* Concise structural spelling for qualifier diagnostics. Typedef tokens are
   kept at the use site, so one alias cannot rename a shared type node. */
static const char *type_join(const char *a,const char *b){
  size_t na=strlen(a),nb=strlen(b);char *s=fe_ast_alloc(na+nb+1);
  memcpy(s,a,na);memcpy(s+na,b,nb+1);return s;
}
static const char *qualifier_spelling(Type *t,unsigned depth);
static const char *type_spelling(Type *t,unsigned depth){
  if(!depth)return "type";
  switch(t->kind){
  case TY_VOID:return "void";
  case TY_BOOL:return "_Bool";
  case TY_INT:
    if(t->is_plain_char)return "char";
    switch(t->rank){
    case 1:return t->uns?"unsigned char":"signed char";
    case 2:return t->uns?"unsigned short":"short";
    case 3:return t->uns?"unsigned int":"int";
    case 4:return t->uns?"unsigned long":"long";
    case 5:return t->uns?"unsigned long long":"long long";
    default:return "integer type";
    }
  case TY_FLOAT:return t->bits==32?"float":t->bits==64&&!t->rank?"double":"long double";
  case TY_VECTOR:return t->size==32?"256-bit vector":t->size==8?"64-bit vector":"128-bit vector";
  case TY_POSIT:return t->bits==32?"_Posit32":"_Posit64";
  case TY_PTR:return type_join(qualifier_spelling(t->base,depth-1)," *");
  case TY_STRUCT:case TY_UNION:case TY_ENUM:{
    const char *k=t->kind==TY_STRUCT?"struct":t->kind==TY_UNION?"union":"enum";
    const char *tn=fe_type_tag_name(t);
    return tn?type_join(type_join(k," "),tn):k;
  }
  case TY_FN:{
    const char *s=type_join(qualifier_spelling(t->base,depth-1)," (");
    if(t->prototype&&!t->params&&!t->vararg)s=type_join(s,"void");
    unsigned n=0;
    for(Var *v=t->params;v;v=v->next){
      if(n)s=type_join(s,", ");
      if(++n>8){s=type_join(s,"...");return type_join(s,")");}
      s=type_join(s,qualifier_spelling(v->type,depth-1));
    }
    if(t->vararg)s=type_join(s,n?", ...":"...");
    return type_join(s,")");
  }
  case TY_ARRAY:{
    Type *element=t;
    while(element->kind==TY_ARRAY)element=element->base;
    const char *s=qualifier_spelling(element,depth-1);
    for(Type *a=t;a->kind==TY_ARRAY;a=a->base){
      char dim[40];
      if(fe_vla_dimension(a)||a->incomplete)snprintf(dim,sizeof dim,"[%s]",fe_vla_dimension(a)?"*":"");
      else snprintf(dim,sizeof dim,"[%zu]",a->count);
      s=type_join(s,dim);
    }
    return s;
  }
  default:return "non-pointer type";
  }
}
static const char *qualifier_spelling(Type *t,unsigned depth){
  const char *s=type_spelling(t,depth);
  if(t->is_atomic)s=type_join(type_join("_Atomic(",s),")");
  if(t->is_restrict)s=type_join(s," restrict");
  if(t->is_volatile)s=type_join("volatile ",s);
  if(t->is_const)s=type_join("const ",s);
  return s;
}
static const char *qualifier_subject(Type *t,const char *alias){
  const char *type=qualifier_spelling(t,6);
  if(!alias)return type_join(type_join("'",type),"'");
  return type_join(type_join(type_join(type_join("'",alias),"' (aka '"),type),"')");
}
/* _Atomic(T) forbids qualification already present on T. The qualifier
   form composes with const/volatile/restrict on a valid object type. */
static bool atomic_type_ok(Type *t,bool specifier,Tok at,const char *alias){
  if(t->kind==TY_POSIT)fe_error(at.loc,"atomic posit objects are not supported");
  const char *why=t->kind==TY_FN?"function":t->kind==TY_ARRAY?"array":
    t->kind==TY_VECTOR?"vector":
    specifier&&t->is_atomic?"atomic":
    t->address_space?"address-space-qualified":
    specifier&&(t->is_const||t->is_volatile||t->is_restrict)?"qualified":NULL;
  if(!why)return true;
  fe_semantic_error(at.loc,"_Atomic cannot be applied to %s type %s",why,qualifier_subject(t,alias));
  return false;
}
static void ignored_function_cv(Parser *p,Type *t,Tok at,const char *qualifier,const char *alias){
  const FeOptions *o=p->options;
  if(!o||p->extension_expression||!(o->warn_pedantic||o->pedantic_errors))return;
  const char *extension=o->c2y?"":" and is a Clang extension before C2Y";
  const char *subject=qualifier_subject(t,alias);
  if(!o->c2y&&o->pedantic_errors)
    fe_semantic_error(at.loc,"'%s' qualifier on function type %s has no effect%s",
                      qualifier,subject,extension);
  else fe_warn(at.loc,"'%s' qualifier on function type %s has no effect%s [-Wpedantic]",
               qualifier,subject,extension);
}
/* Declaration specifiers qualify an array's elements, including when a
   typedef hides more than one dimension. Bracket qualifiers on function
   parameters use qualify() directly: they qualify the adjusted pointer. */
static Type *qualify_elements(Type *t,unsigned q){
  if(!q||t->kind!=TY_ARRAY)return qualify(t,q);
  Type *result=NULL,**next=&result;
  for(;t->kind==TY_ARRAY;t=t->base){
    Type *copy=clone_final_type(t);*next=copy;next=&copy->base;
  }
  *next=qualify(t,q);
  return result;
}
/* A member of a cv-qualified aggregate has that qualification. Arrays
   represent it on their elements, just as declarations do, so decay must
   retain it through every dimension and stop at pointer elements. */
Type *fe_member_cv_type(Type *record,Type *field){
  unsigned q=(record->is_const?Q_CONST:0)|(record->is_volatile?Q_VOLATILE:0);
  return qualify_elements(field,q);
}
/* Declaration-specifier qualification crosses array dimensions but stops
   at the pointer element. Do not mutate a typedef or qualify its referent. */
Type *fe_restrict_type(Type *t,SrcLoc at,const char *alias){
  Type *element=t;
  while(element->kind==TY_ARRAY)element=element->base;
  if(element->kind!=TY_PTR){
    const char *spelling=qualifier_spelling(t,6);
    if(alias)fe_semantic_error(at,"restrict requires a pointer or reference ('%s' (aka '%s') is invalid)",alias,spelling);
    else fe_semantic_error(at,"restrict requires a pointer or reference ('%s' is invalid)",spelling);
    return t;
  }
  if(element->base->kind==TY_FN){
    fe_semantic_error(at,"pointer to function type '%s' may not be 'restrict' qualified",
                      qualifier_spelling(element->base,6));
    return t;
  }
  return qualify_elements(t,Q_RESTRICT);
}
/* Array elements share cv/restrict with their arrays. They do not share
   atomic qualification: an array of atomic objects is not atomic. */
static Type *unqual_array_elements(Type *t){
  if(t->kind!=TY_ARRAY)return t;
  Type *element=t;bool any=false;
  for(;;){
    any|=element->is_const||element->is_volatile||element->is_restrict;
    if(element->kind!=TY_ARRAY)break;
    element=element->base;
  }
  if(!any)return t;
  Type *result=NULL,**next=&result;
  for(Type *a=t;;a=a->base){
    Type *copy=clone_final_type(a);
    copy->is_const=copy->is_volatile=copy->is_restrict=false;
    *next=copy;
    if(a==element)break;
    next=&copy->base;
  }
  return result;
}
/* constexpr qualifies the declared object, not its declaration specifier.
   Arrays represent their qualification on elements; a pointer element is
   qualified at its own level, never through its pointed-to type. */
Type *fe_constexpr_object_type(Type *t) {
  if(t->kind!=TY_ARRAY)return t->is_const?t:qualify(t,Q_CONST);
  Type *element=fe_constexpr_object_type(t->base);
  if(element==t->base)return t;
  Type *r=fe_ast_alloc(sizeof(*r));*r=*t;r->base=element;return r;
}
/* The restriction covers actual subobjects, including all union fields,
   not the types reached by dereferencing embedded pointers. */
static bool forbidden_constexpr_qualifier(Type *t) {
  while(t->kind==TY_ARRAY){
    if(t->is_volatile||t->is_atomic||t->is_restrict)return true;
    t=t->base;
  }
  return t->is_volatile||t->is_atomic||t->is_restrict;
}
static bool forbidden_constexpr_field(Type *t) {
  while(t->kind==TY_ARRAY)t=t->base;
  if(t->kind==TY_STRUCT||t->kind==TY_UNION)
    for(Field *f=t->fields;f;f=f->next)
      if(forbidden_constexpr_qualifier(f->type)||forbidden_constexpr_field(f->type))return true;
  return false;
}
void p_constexpr_qualifiers(Type *t,SrcLoc loc) {
  if(forbidden_constexpr_qualifier(t))
    fe_semantic_error(loc,"invalid qualifiers for 'constexpr' object");
  else if(forbidden_constexpr_field(t))
    fe_semantic_error(loc,"invalid qualifiers for field of 'constexpr' object");
}
static uint64_t constant(Parser *p) {
  Expr *e=p_assignment(p);
  if(!fe_is_integer(e->type)) {
    fe_semantic_error(e->loc,"expression is not an integer constant");
    return 0;
  }
  return p_const(p,e);
}
static size_t roundup(size_t value,size_t a) { return value+(a-1)-(value+(a-1))%a; }
/* Type.bits (and the reflection descriptor's bits) is a 32-bit bit count, so
   an object larger than UINT_MAX/8 bytes cannot describe its own bit width.
   Records are always reflected at definition, so diagnose them here. */
enum { MAX_RECORD_BYTES = UINT_MAX / 8 };
static Type *aggregate(Parser *p,TypeKind k,Attrs *outer);
static Type *enum_type(Parser *p,Attrs *outer);

static void underspecified_tag(TypeKind kind,const char *name,bool defining,SrcLoc loc,const char *where) {
  const char *verb=defining?"defined":"declared";
  const char *word=kind==TY_STRUCT?"struct":kind==TY_UNION?"union":"enum";
  if(name)fe_semantic_error(loc,"'%s %s' %s in %s",word,name,verb,where);
  else fe_semantic_error(loc,"anonymous %s %s in %s",word,verb,where);
}

/* Keep the full folded integer width for diagnostics and range checking.
   Returning an admissible placeholder after a constraint error lets the
   parser diagnose later declarations; semantic errors still rule out codegen. */
static unsigned bitint_width(Parser *p,SrcLoc at) {
  enum { maximum=128 };
  Expr *n=p_assignment(p);
  if(!p_is_ice(n)){
    fe_semantic_error(at,"'_BitInt' argument is not an integer constant expression");
    return 2;
  }
  uint64_t lo,hi;p_const_words(p,n,&lo,&hi);
  typedef unsigned __int128 Width;
  Width width=((Width)hi<<64)|lo;
  bool negative=!n->type->uns&&(hi>>63);
  if(!negative && width && width<=maximum)return (unsigned)width;
  Width magnitude=negative?0-width:width;
  char number[42],*first=number+sizeof number;
  *--first=0;
  do {
    *--first=(char)('0'+magnitude%10);
    magnitude/=10;
  }while(magnitude);
  if(negative)*--first='-';
  if(negative||!width)
    fe_semantic_error(at,"'_BitInt' argument '%s' is not a positive integer constant expression",first);
  else fe_semantic_error(at,"'_BitInt' argument '%s' is larger than 'BITINT_MAXWIDTH' '%u'",first,maximum);
  return 2;
}

static unsigned storage_once(unsigned storage,unsigned flag,Tok at){
  if(storage&flag)fe_semantic_error(at.loc,"duplicate '%s'",at.text);
  return storage|flag;
}
static Type *typespec(Parser *p,unsigned *storage,FeAttrs **decl_attrs_out,bool literal,bool enum_base) {
  bool sign=false,uns=false,sh=false,chr=false,it=false,fp=false,dbl=false,big=false;
  unsigned longs=0,q=0,sc=0;
  bool seen=false,cmplx=false;
  bool auto_after_constexpr=false,constexpr_before_type=false;
  bool auto_after_type=false,typedef_after_auto=false;
  Tok tls={0},noreturn_spec={0};
  Type *special=NULL;
  Tok start=p_peek(p),bitint={0},restrict_token={0},type_alias={0};
  Tok atomic_token={0},const_token={0},volatile_token={0};
  bool duplicate_atomic=false;
  Attrs attrs={0};
  bool extension_specifier=false;
  size_t first_spec=p->pos;
  for (;;) {
    Tok t=p_peek(p);
    if(attr_start(p)){
      AliasSite alias_site=!decl_attrs_out?ALIAS_TYPE:
        (p->pos==first_spec?ALIAS_DECL:ALIAS_BRACKET_TYPE);
      if(!seen){
        attrs.standard_effect_at=attrs.leading_effect_at;
        parse_attributes(p,&attrs,false,NULL,&attrs.diagnostics,alias_site);
        attrs.leading_effect_at=attrs.standard_effect_at;
        attrs.standard_effects=0;attrs.standard_effect_at=NULL;
      } else {
        /* After a type specifier, a standard declaration attribute cannot
           migrate backward to an entity or its leading attribute list. */
        FeAttrs *leading=attrs.diagnostics,*legacy=NULL;attrs.diagnostics=NULL;
        parse_attributes(p,&attrs,false,NULL,&legacy,alias_site);
        FeAttrs *post=attrs.diagnostics;
        FeAttrDiag *pd=post?post->diag:NULL;
        if(post&&(post->nodiscard||(pd&&pd->noreturn_at.path)||post->deprecated||(pd&&pd->maybe_unused_at.path))){
          FeAttrDiag md={.nodiscard_at=pd?pd->nodiscard_at:(SrcLoc){0},
                         .noreturn_at=pd?pd->noreturn_at:(SrcLoc){0},
                         .deprecated_at=pd?pd->deprecated_at:(SrcLoc){0},
                         .maybe_unused_at=pd?pd->maybe_unused_at:(SrcLoc){0}};
          FeAttrs misplaced={.nodiscard=post->nodiscard,.deprecated=post->deprecated,
                             .maybe_unused=pd&&pd->maybe_unused_at.path!=NULL,.diag=&md};
          fe_attr_validate(p,&misplaced,ATTR_TYPE_ONLY);
          post->nodiscard=NULL;post->deprecated=NULL;
          if(pd){
            pd->noreturn_at=(SrcLoc){0};
            if(pd->maybe_unused_at.path)post->maybe_unused=false;
            pd->maybe_unused_at=(SrcLoc){0};
          }
        }
        attrs.diagnostics=leading;fe_attr_merge(&attrs.diagnostics,post);
        fe_attr_merge(&attrs.diagnostics,legacy);
      }
      continue;
    }
    if(t.kind!=T_IDENT)break;
    TypeWord word=type_keyword(p,&t);
    if(word==W_ALIGNAS){
      p_next(p);p_expect(p,"(");
      uint64_t n=p_is_type(p)?p_typename(p)->align:constant(p);
      p_expect(p,")");expect_alignment(&attrs,t,n);
      if(n>attrs.standard_alignment)attrs.standard_alignment=(unsigned)n;
      attrs.standard_align=t;continue;
    }
    if (word==W_ATOMIC && p->pos+1<p->len && eq(p->toks[p->pos+1],"(")) {
      if(seen) break;
      p_next(p);p_next(p);
      Tok operand=p_peek(p);Var *alias=operand.kind==T_IDENT?p_lookup_hashed(p,operand.text,fe_token_hash(&operand)):NULL;
      special=p_typename(p);
      if(atomic_type_ok(special,true,t,alias&&alias->kind==V_TYPEDEF?operand.text:NULL))
        special=qualify(special,Q_ATOMIC);
      p_expect(p,")");seen=true;continue;
    }
    unsigned qq=word_qualifier(word);
    if(qq){
      if(qq==Q_RESTRICT)restrict_token=t;
      if(qq==Q_CONST)const_token=t;
      if(qq==Q_VOLATILE)volatile_token=t;
      if(qq==Q_ATOMIC){
        if((q&Q_ATOMIC)&&!duplicate_atomic&&p->options&&p->options->warn_pedantic&&!p->extension_expression)
          fe_warn(t.loc,"duplicate '_Atomic' declaration specifier [-Wpedantic]");
        duplicate_atomic=!!(q&Q_ATOMIC);atomic_token=t;
      }
      q|=qq;p_next(p);continue;
    }
    if ((sc&SC_CONSTEXPR) && (word==W_TYPEDEF||word==W_EXTERN||word==W_TLS)) {
      if(eq(t,"thread_local"))fe_semantic_error(t.loc,"'thread_local' used with 'constexpr'");
      else fe_semantic_error(t.loc,"'constexpr' used with '%s'",eq(t,"__thread")?"_Thread_local":t.text);
    }
    if(word==W_TYPEDEF) {sc=storage_once(sc,SC_TYPEDEF,t);typedef_after_auto=!!(sc&SC_AUTO);}
    else if(word==W_STATIC) sc=storage_once(sc,SC_STATIC,t);
    else if(word==W_EXTERN) sc=storage_once(sc,SC_EXTERN,t);
    else if(word==W_TLS) {
      sc=storage_once(sc,SC_TLS,t);tls=t;
    }
    else if(word==W_AUTO||word==W_AUTO_TYPE){
      if(sc&SC_AUTO)fe_semantic_error(t.loc,"duplicate 'auto'");
      else auto_after_type=seen;
      sc|=SC_AUTO;auto_after_constexpr=!!(sc&SC_CONSTEXPR);
      if(word==W_AUTO_TYPE)sc|=SC_GNU_AUTO;
    }
    else if(word==W_CONSTEXPR){
      if(sc&SC_CONSTEXPR)fe_semantic_error(t.loc,"duplicate 'constexpr'");
      if(sc&SC_EXTERN)fe_semantic_error(t.loc,"'constexpr' used with 'extern'");
      if(sc&SC_TYPEDEF)fe_semantic_error(t.loc,"'constexpr' used with 'typedef'");
      if(sc&SC_TLS)fe_semantic_error(t.loc,"'constexpr' used with '_Thread_local'");
      sc|=SC_CONSTEXPR;constexpr_before_type=!seen;
    }
    else if(word==W_INLINE)sc|=SC_INLINE;
    else if(word==W_REGISTER)sc=storage_once(sc,SC_REGISTER,t);
    else if(word==W_NORETURN) noreturn_spec=t;
    else if(word==W_EXTENSION){
      extension_specifier=true;
      if(first_spec==p->pos)++first_spec;
    }
    else if(word==W_SIGNED) {if(sign||uns) fe_error(t.loc,"conflicting signedness"); sign=true; seen=true;}
    else if(word==W_UNSIGNED) {if(sign||uns) fe_error(t.loc,"conflicting signedness"); uns=true; seen=true;}
    else if(word==W_SHORT) {if(sh) fe_error(t.loc,"duplicate short"); sh=true;seen=true;}
    else if(word==W_LONG) {if(++longs>2) fe_error(t.loc,"too many long specifiers"); seen=true;}
    else if(word==W_INT) {if(it) fe_error(t.loc,"duplicate int"); it=true;seen=true;}
    else if(word==W_CHAR) {if(chr) fe_error(t.loc,"duplicate char"); chr=true;seen=true;}
    else if(word==W_FLOAT) {if(fp) fe_error(t.loc,"duplicate float"); fp=true;seen=true;}
    else if(word==W_DOUBLE) {if(dbl) fe_error(t.loc,"duplicate double"); dbl=true;seen=true;}
    else if(word==W_COMPLEX) {
      if(cmplx)fe_error(t.loc,"duplicate complex specifier");
      cmplx=true;
    }
    else if(word==W_POSIT32||word==W_POSIT64){
      if(!p->options||!p->options->posit_types)
        fe_error(t.loc,"posit types require native x86-64 Linux C23 without LLVM, LTO, or alternate ABI");
      if(seen)fe_error(t.loc,"posit type cannot be combined with another type specifier");
      special=fe_basic(TY_POSIT,word==W_POSIT32?32:64);seen=true;
    }
    else if(word==W_VA_LIST){
      if(seen)break;
      special=fe_builtin_va_list();seen=true;
    }
    else if(!word && ext_float(t,NULL)) {
      if(seen)break;
      unsigned id;unsigned width=ext_float(t,&id);Var *existing=p_lookup_hashed(p,t.text,fe_token_hash(&t));
      /* On GCC x86 the next wider _Float64x format is IEEE binary128
         when long double is binary64. */
      if(id==65&&p->options&&p->options->long_double_64)width=128;
      special=existing&&existing->kind==V_TYPEDEF?existing->type:fe_basic(TY_FLOAT,width);
      if(!existing){
        special->float_family=id;
        if((id==32||id==33||id==64||id==65)&&!extension_specifier&&!p->extension_expression)
          fe_floatn_compat(p->options,t.loc,t.text);
      }
      seen=true;
    }
    else if(word==W_INT128) {if(big) fe_error(t.loc,"duplicate __int128"); big=true;seen=true;}
    else if(word==W_BITINT) {
      if(special)fe_semantic_error(t.loc,"two or more data types in declaration specifiers");
      p_next(p);p_expect(p,"(");unsigned w=bitint_width(p,t.loc);p_expect(p,")");
      bitint=t;
      special=fe_integer(w,false,0);seen=true;continue;
    }
    else if (word==W_STRUCT || word==W_UNION || word==W_ENUM || word==W_BOOL || word==W_VOID ||
             word==W_TYPEOF || word==W_TYPEOF_UNQUAL) {
      if(seen) break;
      seen=true; p_next(p);
      if(word==W_STRUCT||word==W_UNION) special=aggregate(p,word==W_STRUCT?TY_STRUCT:TY_UNION,&attrs);
      else if(word==W_ENUM) special=enum_type(p,&attrs);
      else if(word==W_VOID) special=fe_basic(TY_VOID,0);
      else if(word==W_BOOL) special=fe_basic(TY_BOOL,1);
      else {
        p_expect(p,"(");
        bool unqual=word==W_TYPEOF_UNQUAL;
        bool from_type=p_is_type(p);
        bool value_unqual=false;Expr *vm_operand=NULL;
        if(from_type)special=p_typename(p);
        else {
          Expr *e=p_typeof_expression(p);special=e->type;
          if(p_is_vm(special))vm_operand=e;
          if(e->kind==X_FIELD&&e->field->bit_width)
            fe_semantic_error(t.loc,"'%s' applied to a bit-field",unqual?"typeof_unqual":"typeof");
          /* The AST retains storage qualification for lowering. Cast,
             assignment, increment, and other rvalues do not carry that
             outer qualification, even in an unevaluated type query. */
          value_unqual=!p_expr_is_lvalue(e)&&(special->is_const||special->is_volatile||
                        special->is_atomic||special->is_restrict);
        }
        p_expect(p,")");
        /* typeof queries the type, not the spelling of its declaration. */
        const Attrs *decl=final_attrs(special);
        bool strip_decl_align=!from_type&&!decl->type_alias&&
          (decl->alignment||decl->packed||decl->standard_align.text);
        if(unqual||value_unqual||vm_operand||special->explicit_int_sign||strip_decl_align) {
          if(unqual)special=unqual_array_elements(special);
          Type *u=strip_decl_align?type_without_decl_align(special,decl):clone_final_type(special);
          u->explicit_int_sign=false;
          if(unqual||value_unqual)u->is_const=u->is_volatile=u->is_atomic=u->is_restrict=false;
          if(vm_operand)fe_type_set_typeof_operand(u,vm_operand);
          special=u;
        }
      }
      continue;
    } else {
      if(seen)break;
      Var *v=p_lookup_hashed(p,t.text,fe_token_hash(&t));
      if(!v || v->kind!=V_TYPEDEF) break;
      fe_attr_deprecated(p,fe_var_attrs(v),t);
      special=v->type; type_alias=t; seen=true;
    }
    p_next(p);
  }
  if(bitint.text && !extension_specifier && !p->extension_expression) {
    char feature[64];
    snprintf(feature,sizeof feature,"'%s_BitInt(%u)'",uns?"unsigned ":sign?"signed ":"",special->bits);
    fe_c23_extension(p->options,bitint.loc,feature);
  }
  if(!seen&&cmplx){seen=dbl=true;}
  if(!seen && (sc&SC_AUTO)) {
    if(eq(start,"auto"))p_c11_compat(p,start.loc,"ISO C does not support 'auto' type deduction before C23");
    special=fe_basic(TY_VOID,0);sc|=SC_INFER;seen=true;
  }
  if(!seen && (sc&SC_CONSTEXPR) && eq(p_peek(p),";")){
    /* Let the declaration diagnose the absent declarator once. */
    special=fe_basic(TY_VOID,0);seen=true;
  }
  if((sc&(SC_AUTO|SC_CONSTEXPR))==(SC_AUTO|SC_CONSTEXPR) && !(sc&SC_INFER)){
    fe_semantic_error(start.loc,(auto_after_constexpr||constexpr_before_type)?
      "'auto' used with 'constexpr'":"'constexpr' used with 'auto'");
    sc&=~(SC_AUTO|SC_GNU_AUTO);
  }
  if(!seen && enum_base){
    fe_semantic_error(start.loc,"no 'enum' underlying type specified");
    special=fe_integer(32,false,3);seen=true;
  }
  if(!seen) fe_error(start.loc,"expected a type specifier, got '%s'",start.text);
  if((sc&SC_GNU_AUTO)&&!(sc&SC_INFER))
    fe_error(start.loc,"__auto_type cannot be combined with a type specifier");
  /* With an explicit type, auto is a storage class rather than deduction.
     Leave the other storage class in place when recovering the declaration. */
  if((sc&SC_AUTO)&&!(sc&SC_INFER)){
    if(sc&(SC_TYPEDEF|SC_STATIC|SC_EXTERN|SC_REGISTER)){
      fe_semantic_error(start.loc,typedef_after_auto?"'typedef' used with 'auto'":
                        "multiple storage classes in declaration specifiers");
      sc&=~SC_AUTO;
    }
    if(tls.text){
      fe_semantic_error(tls.loc,"'%s' used with 'auto'",tls.text);
      if(!auto_after_type)sc&=~SC_AUTO;
    }
  }
  Type *r=special;
  if(bitint.text) {
    if(longs)fe_semantic_error(bitint.loc,"both 'long' and '_BitInt' in declaration specifiers");
    if(sh)fe_semantic_error(bitint.loc,"both 'short' and '_BitInt' in declaration specifiers");
    if(cmplx)fe_semantic_error(bitint.loc,"both 'complex' and '_BitInt' in declaration specifiers");
    if(chr||it||fp||dbl||big)fe_semantic_error(bitint.loc,"two or more data types in declaration specifiers");
    cmplx=false;
    unsigned w=special->bits;
    if(!uns&&w==1){
      fe_semantic_error(bitint.loc,"'signed _BitInt' argument must be at least 2");
      w=2;
    }
    if(r->bits!=w||r->uns!=uns)r=fe_integer(w,uns,0);
  } else if(special) {
    bool bi=special->kind==TY_INT && !special->rank;
    if(chr||it||sh||longs||fp||dbl||big||((sign||uns)&&!bi)) fe_error(start.loc,"invalid combination of type specifiers");
    if(bi && (sign||uns || special->bits==1)) {
      if(!uns && special->bits==1 && !special->uns) fe_error(start.loc,"'signed _BitInt' argument must be at least 2");
      if(sign||uns) r=fe_integer(special->bits,uns,0);
    }
  } else if(fp||dbl) {
    if(chr||it||sh||big||sign||uns||(fp&&(dbl||longs))||longs>1) fe_error(start.loc,"invalid floating type specifiers");
    r=longs?fe_long_double(p->options):fe_basic(TY_FLOAT,fp?32:64);
  } else {
    if((chr&&(it||sh||longs||big))||(sh&&(longs||big))||(big&&(it||longs))) fe_error(start.loc,"invalid integer type specifiers");
    r=chr&&!sign&&!uns?fe_char(p->options&&p->options->plain_char_unsigned):
      fe_integer(big?128:chr?8:sh?16:longs==2?64u:longs?(fe_pointer_bits==32?32u:64u):32,uns,
                 big?6:chr?1:sh?2:longs==2?5:longs?4:3);
    r->explicit_int_sign=sign;
  }
  if(cmplx){if(r->kind!=TY_FLOAT)fe_error(start.loc,"unsupported non-floating complex component");r=fe_complex(r);}
  if(c23(p)&&attrs.fixed_enum_spec&&eq(p_peek(p),";")){
    bool file=p_file_scope(p);
    if(sc&SC_INLINE)fe_semantic_error(start.loc,"'inline' in empty declaration");
    if(noreturn_spec.text)fe_semantic_error(noreturn_spec.loc,"'_Noreturn' in empty declaration");
    if(file&&(sc&SC_AUTO))fe_semantic_error(start.loc,"'auto' in file-scope empty declaration");
    if(file&&(sc&SC_REGISTER))fe_semantic_error(start.loc,"'register' in file-scope empty declaration");
    unsigned storage_only=sc&(SC_STATIC|SC_EXTERN|SC_TYPEDEF|(file?0:SC_AUTO|SC_REGISTER));
    if(attrs.fixed_enum_body){
      if(storage_only)fe_warn(start.loc,"useless storage class specifier in empty declaration");
      if(tls.text)fe_warn(tls.loc,"useless '%s' in empty declaration",tls.text);
      if(q)fe_warn(start.loc,"useless type qualifier in empty declaration");
      if(attrs.standard_align.text)fe_warn(attrs.standard_align.loc,"useless '_Alignas' in empty declaration");
    }else{
      const char *context="in empty declaration with 'enum' underlying type";
      if(storage_only)fe_semantic_error(start.loc,"storage class specifier %s",context);
      if(tls.text)fe_semantic_error(tls.loc,"'%s' %s",tls.text,context);
      if(q)fe_semantic_error(start.loc,"type qualifier %s",context);
      if(attrs.standard_align.text)
        fe_semantic_error(attrs.standard_align.loc,"'%s' %s",attrs.standard_align.text,context);
    }
    attrs.standard_align=(Tok){0};q=0;
  }
  if(attrs.introduced_tag&&(sc&SC_CONSTEXPR))
    underspecified_tag(attrs.introduced_tag->kind,fe_type_tag_name(attrs.introduced_tag),
                       attrs.defines_tag,attrs.tag_loc,literal?"'constexpr' compound literal":"underspecified object declaration");
  if(storage) *storage=sc;
  else if(sc) fe_error(start.loc,"storage class not allowed in type name");
  if(decl_attrs_out)fe_attr_merge(decl_attrs_out,attrs.diagnostics);
  else fe_attr_validate(p,attrs.diagnostics,ATTR_TYPE_ONLY);
  attrs.diagnostics=NULL;
  if((sc&SC_TYPEDEF)&&attrs.standard_align.text)
    fe_error(attrs.standard_align.loc,"standard alignment specifier is not allowed on a typedef");
  attrs.introduced_tag=NULL;
  if((q&Q_ATOMIC)&&!(sc&SC_INFER)&&!atomic_type_ok(r,false,atomic_token,type_alias.text))q&=~Q_ATOMIC;
  if(r->kind==TY_POSIT&&(q&Q_SEG))fe_error(start.loc,"named address spaces for posit are not supported");
  if(r->kind==TY_FN){
    if(q&Q_CONST)ignored_function_cv(p,r,const_token,"const",type_alias.text);
    if(q&Q_VOLATILE)ignored_function_cv(p,r,volatile_token,"volatile",type_alias.text);
    q&=~(Q_CONST|Q_VOLATILE);
  }
  if(enum_base&&(q&Q_RESTRICT)){
    fe_semantic_error(restrict_token.loc,"invalid use of 'restrict' in 'enum' underlying type");
    q&=~Q_RESTRICT;
  }
  if((q&Q_RESTRICT)&&!(sc&SC_INFER)){
    r=fe_restrict_type(r,restrict_token.loc,type_alias.text);
    q&=~Q_RESTRICT;
  }
  if(attrs.standard_effects){
    if(r->kind!=TY_FN)reject_standard_effects(p,attrs.standard_effect_at,EFFECT_IGNORED);
    else r=fe_function_effects(r,attrs.standard_effects);
    attrs.standard_effects=0;attrs.standard_effect_at=NULL;
  }
  if(attrs.leading_effect_at&&(!decl_attrs_out||eq(p_peek(p),";"))){
    reject_standard_effects(p,attrs.leading_effect_at,EFFECT_IGNORED);
    attrs.leading_effect_at=NULL;
  }
  check_segment_qualifiers(r,q,start.loc);
  if(enum_base&&(q&Q_SEG))fe_error(start.loc,"named address space on an enum underlying type");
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

typedef struct Shape Shape;
struct Shape {
  TypeKind k; unsigned q, effects;
  bool unspecified,vararg,prototype,old_style,vla_star,prototype_vla_star,has_static,posit_params;
  size_t count; Expr *bound; Var *params; SrcLoc loc; Tok grouped_abi; Shape *next;
};
enum { SHAPE_INLINE=2,SHAPE_BLOCK=8 };
typedef struct ShapeBlock {struct ShapeBlock *next;unsigned used;Shape nodes[SHAPE_BLOCK];} ShapeBlock;
typedef struct {
  Shape *head, **tail,*inline_nodes;
  unsigned inline_used;
  ShapeBlock *blocks;
  Attrs attrs;
  FunctionEffectAttr *entity_effect_at;
  bool has_entity;
} Chain;
static Shape *append(Chain *s,TypeKind k,SrcLoc loc) {
  /* Declarator shapes are temporary; only their resolved types and AST
     operands escape apply(). Keep shallow chains on the caller's stack. */
  Shape *d;
  if(s->inline_used<SHAPE_INLINE)d=&s->inline_nodes[s->inline_used++];
  else{
    if(!s->blocks||s->blocks->used==SHAPE_BLOCK){
      ShapeBlock *block=malloc(sizeof *block);
      if(!block)fe_error(loc,"out of memory");
      block->used=0;block->next=s->blocks;s->blocks=block;
    }
    d=&s->blocks->nodes[s->blocks->used++];
  }
  *d=(Shape){.k=k,.loc=loc};
  *s->tail=d; s->tail=&d->next; return d;
}
Type *fe_adjust_parameter(Type *t){
  if(t->kind==TY_ARRAY)return qualify(fe_ptr(t->base),(t->is_const?Q_CONST:0)|(t->is_volatile?Q_VOLATILE:0)|(t->is_restrict?Q_RESTRICT:0)|(t->is_atomic?Q_ATOMIC:0));
  return t->kind==TY_FN?fe_ptr(t):t;
}
Type *fe_default_arg_type(Type *t){
  if(t->kind==TY_FLOAT&&t->bits==32)return fe_basic(TY_FLOAT,64);
  if(fe_is_bool(t)||(fe_is_integer(t)&&t->rank&&t->rank<3))return fe_integer(32,false,3);
  return t;
}
bool p_legacy_identifier(Parser *p,Tok t) {
  static const char *const keywords[]={
    "break","case","continue","default","do","else","for","goto","if",
    "return","sizeof","switch","while","_Alignof","_Generic","_Static_assert",NULL
  };
  if(t.kind!=T_IDENT||p_is_type(p)||oneof(t,keywords))return false;
  return !c23(p)||!(eq(t,"alignof")||eq(t,"static_assert")||p_c23_literal_name(p,t));
}
/* Inspect only balanced GNU attribute tokens, without attaching attributes
   or evaluating arguments. Callers restore the position for real parameters. */
static void skip_gnu_attribute_sequence(Parser *p) {
  while(gnu_attribute(p)){
    p_next(p);p_expect(p,"(");p_skip_attr_args(p);
  }
}
static bool recover_attributed_ellipsis(Parser *p) {
  if(!gnu_attribute(p))return false;
  size_t saved=p->pos;
  skip_gnu_attribute_sequence(p);
  Tok ellipsis=p_peek(p);
  if(!p_accept(p,"...")){
    p->pos=saved;
    return false;
  }
  /* There is no parameter to receive the attribute. Model the bare ellipsis
     only to finish this prototype and restore the surrounding parser scope.
     The semantic error prevents use of the recovered type for emission. */
  fe_semantic_error(ellipsis.loc,"expected a parameter declaration before '...' token");
  return true;
}
static void parameters(Parser *p,Shape *d) {
  d->prototype=true;
  if(p_accept(p,")")) { d->prototype=!p->options || p->options->c23; return; }
  /* A sole, literal void contributes no parameter or binding. Keep
     qualified, attributed and typedef spellings on the diagnostic path. */
  if(eq(p_peek(p),"void") && p->pos+1<p->len && eq(p->toks[p->pos+1],")")){
    p->pos+=2;return;
  }
  Var **next=&d->params;
  if(p_legacy_identifier(p,p_peek(p))){
    /* Parse the extension here, then diagnose it as a definition (or a
       forbidden identifier-only declaration) when the context is known. */
    d->old_style=true;d->prototype=false;
    do{
      Tok id=p_peek(p);
      if(!p_legacy_identifier(p,id))fe_error(id.loc,"expected a parameter identifier");
      p_next(p);
      for(Var *v=d->params;v;v=v->next)
        if(!strcmp(v->name,id.text))fe_error(id.loc,"duplicate parameter name '%s'",id.text);
      Var *v=fe_ast_alloc(sizeof(*v));
      *v=(Var){.kind=V_OBJECT,.name=id.text,.loc=id.loc,.local=true};
      *next=v;next=&v->next;
    }while(p_accept(p,","));
    p_expect(p,")");return;
  }
  bool outer_star=p->prototype_has_star;
  p->prototype_has_star=false;
  ++p->prototype_depth;
  p_enter(p);
  do {
    if(p_accept(p,"...")||recover_attributed_ellipsis(p)){d->vararg=true; break;}
    Tok start=p_peek(p); unsigned sc=0; const char *name=NULL;
    FeAttrs *a=NULL;
    Type *base=p_typespec_attrs(p,&sc,&a);
    Type *pt=p_parameter_declarator(p,base,&name,true,&a);
    if(fe_posit_signature(pt))fe_error(start.loc,"posit functions cannot be used as callback parameters");
    if(pt->address_space)fe_error(start.loc,"address-space-qualified parameter storage is unsupported");
    fe_attr_validate(p,a,ATTR_OBJECT);
    if(a&&a->has_cleanup&&a->diag&&a->diag->cleanup.text&&(!p->options||!p->options->no_attributes))
      fe_warn(a->diag->cleanup.loc,"cleanup attribute ignored on parameter [-Wattributes]");
    if(a&&(a->section||a->used||a->retain||a->weak||a->alias))fe_error(a->loc,"linkage attributes cannot apply to a function parameter");
    /* The unnamed, unqualified sole void parameter denotes an empty
       prototype, not an ordinary object parameter. Its constraints also
       apply through typedefs. Consume remaining parameters for recovery. */
    if(pt->kind==TY_VOID&&!(sc&SC_INFER)){
      if(pt->is_const||pt->is_volatile||pt->is_atomic||pt->is_restrict)
        fe_semantic_error(start.loc,"'void' as parameter must not have type qualifiers");
      if(sc&SC_CONSTEXPR)fe_semantic_error(start.loc,"function parameter cannot be constexpr");
      if(sc&SC_TLS)fe_semantic_error(start.loc,"'_Thread_local' is only allowed on variable declarations");
      if(sc&~(SC_CONSTEXPR|SC_TLS))
        fe_semantic_error(start.loc,"invalid storage class specifier in function declarator");
      if(name)fe_semantic_error(start.loc,"argument may not have 'void' type");
      if(a)fe_semantic_error(start.loc,"invalid attribute on a void parameter");
      if(d->params||!eq(p_peek(p),")"))
        fe_semantic_error(start.loc,"'void' must be the first and only parameter if specified");
      continue;
    }
    if(sc&SC_CONSTEXPR){
      if(name)fe_semantic_error(start.loc,"storage class specified for parameter '%s'",name);
      else fe_semantic_error(start.loc,"storage class specified for unnamed parameter");
      sc&=~SC_CONSTEXPR;
    }
    if(sc&SC_AUTO){
      if(name)fe_semantic_error(start.loc,"storage class specified for parameter '%s'",name);
      else fe_semantic_error(start.loc,"storage class specified for unnamed parameter");
      if(sc&SC_INFER)pt=fe_integer(32,false,3);
      sc&=~(SC_AUTO|SC_INFER|SC_GNU_AUTO);
    }
    if(sc&~SC_REGISTER) fe_error(start.loc,"invalid parameter storage class");
    Type *declared=pt;
    if(pt->kind==TY_FN&&pt->old_style)fe_error(start.loc,"parameter function type cannot have an identifier list");
    pt=fe_adjust_parameter(pt);
    if(pt->kind==TY_POSIT)d->posit_params=true;
    Var *v=fe_ast_alloc(sizeof *v);
    *v=(Var){.kind=V_OBJECT,.name=name,.type=pt,.loc=start.loc,.local=true,.parameter_register=(sc&SC_REGISTER)!=0};
    if(declared&&declared!=pt)fe_var_rare_ensure(v)->declared_param_type=declared;
    if(a)fe_var_rare_ensure(v)->attrs=a;
    *next=v; next=&v->next; if(name) p_bind(p,v);
  } while(p_accept(p,","));
  p_expect(p,")");p_leave(p);
  --p->prototype_depth;
  d->prototype_vla_star=p->prototype_has_star;
  p->prototype_has_star=outer_star;
}
/* The existing GNU layout attributes can describe derived declarators.
 * C23 declaration diagnostics may attach only to the identifier itself,
 * not to one of the nested pointer, function or array types. */
static void shape_attrs(Parser *p,Chain *c,bool entity,Shape *appertains) {
  Attrs *a=&c->attrs;
  if (!a->standard_effects && !a->standard_effect_at && !attr_start(p)) return;
  FeAttrs *previous=a->diagnostics;
  unsigned earlier_gnu=a->gnu_effects;
  Tok earlier_gnu_at=a->gnu_effect_at;
  a->gnu_effects=0;a->gnu_effect_at=(Tok){0};
  FeAttrs *legacy=NULL;
  if(!entity)a->diagnostics=NULL;
  parse_attributes(p,a,false,NULL,entity?&a->diagnostics:&legacy,
                   !c->has_entity?ALIAS_TYPE:(entity?ALIAS_DECL:ALIAS_BRACKET_TYPE));
  if(appertains&&appertains->k==TY_FN){
    appertains->effects|=a->standard_effects|a->gnu_effects;
    a->gnu_effects=0;a->gnu_effect_at=(Tok){0};
  }else if(a->standard_effect_at){
    if(entity)c->entity_effect_at=a->standard_effect_at;
    else reject_standard_effects(p,a->standard_effect_at,EFFECT_IGNORED);
  }
  a->standard_effects=0;a->standard_effect_at=NULL;
  a->gnu_effects|=earlier_gnu;
  if(!a->gnu_effect_at.text)a->gnu_effect_at=earlier_gnu_at;
  if(!entity){
    /* GNU linkage attributes on a derived suffix name the declaration,
       not the function, array or pointed-to type being built there. */
    if(a->diagnostics){
      FeAttrs *at=a->diagnostics;
      FeAttrDiag *ad=at->diag;
      bool function_heat=c->has_entity&&appertains&&appertains==c->head&&appertains->k==TY_FN&&at->heat;
      bool function_target=c->has_entity&&appertains&&appertains==c->head&&appertains->k==TY_FN&&
        (at->target_on||at->target_off);
      bool function_noipa=appertains&&appertains->k==TY_FN&&at->noipa;
      /* In the opt-in AIR LLVM route, do not lose an ordinary GNU inlining
         policy written after the declared function's parameter suffix.
         A derived function-pointer type is not itself a function symbol. */
      bool function_inline=p->options&&p->options->llvm_inline_policies&&
        c->has_entity&&appertains&&appertains->k==TY_FN&&(at->always_inline||at->noinline);
      if(function_inline&&appertains!=c->head)
        fe_error(at->loc,"AIR LLVM: inlining attributes on a derived function type are unsupported");
      if(at->has_cleanup||at->section||at->used||at->retain||at->weak||
         at->returns_twice||at->visibility||at->ctor_priority||at->dtor_priority||function_noipa||function_inline||function_heat||function_target){
        FeAttrDiag ldg={.cleanup=at->has_cleanup&&ad?ad->cleanup:(Tok){0},
                        .noipa_at=function_noipa&&ad?ad->noipa_at:(SrcLoc){0}};
        FeAttrs link={.loc=at->loc,.section=at->section,
                      .diag=(at->has_cleanup||function_noipa)?&ldg:NULL,
                      .used=at->used,.retain=at->retain,.weak=at->weak,.returns_twice=at->returns_twice,
                      .visibility=at->visibility,.noipa=function_noipa,.has_cleanup=at->has_cleanup,
                      .target_on=function_target?at->target_on:0,.target_off=function_target?at->target_off:0,
                      .heat=function_heat?at->heat:FE_HEAT_NONE,.always_inline=function_inline&&at->always_inline,
                      .noinline=function_inline&&at->noinline,
                      .ctor_priority=at->ctor_priority,.dtor_priority=at->dtor_priority};
        if(function_noipa){at->noipa=false;if(ad)ad->noipa_at=(SrcLoc){0};}
        if(function_target)at->target_on=at->target_off=0;
        if(function_heat)at->heat=FE_HEAT_NONE;
        if(function_inline)at->always_inline=at->noinline=false;
        at->section=NULL;at->used=at->retain=at->weak=at->returns_twice=false;
        at->visibility=FE_VIS_NONE;at->has_cleanup=false;if(ad)ad->cleanup=(Tok){0};at->ctor_priority=at->dtor_priority=0;
        fe_attr_merge(&previous,&link);
      }
    }
    fe_attr_validate(p,a->diagnostics,ATTR_TYPE_ONLY);a->diagnostics=previous;
    fe_attr_merge(&a->diagnostics,legacy);
  }
}
/* A GNU attribute can start either a parameter declaration or the
   grouped declarator itself. Look through its balanced tokens without
   applying it or evaluating an attribute argument twice. */
static bool starts_parameters(Parser *p) {
  size_t saved=p->pos;
  skip_gnu_attribute_sequence(p);
  bool result=eq(p_peek(p),")")||eq(p_peek(p),"...")||p_is_type(p);
  p->pos=saved;return result;
}
static void shape(Parser *p,Chain *c,const char **name,bool abstr) {
  Tok t=p_peek(p);Shape *suffix=NULL;
  if(p_accept(p,"*")) {
    if(p->options&&p->options->parse_observe)
      p->options->parse_observe(p->options->parse_observe_ctx,FE_PARSE_DECL_POINTER,p->pos-1,p->pos,NULL);
    unsigned q=0,r;
    for(;;){shape_attrs(p,c,false,NULL);r=qualifier(p,p_peek(p));if(!r)break;q|=r;p_next(p);}
    shape(p,c,name,abstr);append(c,TY_PTR,t.loc)->q=q;return;
  }
  if(eq(t,"(")) {
    /* In an abstract declarator "(type)" introduces function parameters;
       "(*...)" instead groups declarator operations. */
    p_next(p);
    bool params=abstr&&starts_parameters(p);
    if(params){suffix=append(c,TY_FN,t.loc);parameters(p,suffix);}
    else {
      Tok grouped={0};
      if(gnu_attribute(p)){
        Tok prior=c->attrs.call_abi;c->attrs.call_abi=(Tok){0};
        shape_attrs(p,c,false,NULL);
        grouped=c->attrs.call_abi;c->attrs.call_abi=prior;
      }
      shape(p,c,name,abstr);
      if(grouped.text)append(c,TY_FN,grouped.loc)->grouped_abi=grouped;
      p_expect(p,")");
    }
  } else if(t.kind==T_IDENT && !type_keyword(p,&t)) {
    p_check_c23_identifier(p,t);
    *name=p_next(p).text;
    shape_attrs(p,c,true,NULL);
  }
  else if(!abstr) fe_error(t.loc,"expected a declarator name, got '%s'",t.text);
  for(;;) {
    shape_attrs(p,c,false,suffix);t=p_peek(p);
    if(p_accept(p,"[")) {
      Shape *d=append(c,TY_ARRAY,t.loc);suffix=d;unsigned q;bool has_static=false;
      for(;;) {
        if(p_accept(p,"static")) {
          if(has_static)fe_semantic_error(p_peek(p).loc,"duplicate 'static' in array declarator");
          has_static=true;continue;
        }
        if((q=qualifier(p,p_peek(p)))) {d->q|=q; p_next(p);continue;}
        break;
      }
      d->has_static=has_static;
      if(p_accept(p,"]")) {
        if(has_static)fe_semantic_error(t.loc,"'static' may not be used without an array size");
        d->unspecified=true;
      }
      else {
        /* Only the stand-alone star is special. In [*p] the star
           starts a normal assignment expression. */
        if(eq(p_peek(p),"*") && p->pos+1<p->len && eq(p->toks[p->pos+1],"]")) {
          Tok star=p_next(p);
          if(!p->prototype_depth)
            fe_semantic_error(star.loc,"array [*] is only allowed in function prototype scope");
          if(has_static)
            fe_semantic_error(star.loc,"static cannot be used with an unspecified variable length array bound");
          if(p->prototype_depth)p->prototype_has_star=true;
          d->vla_star=true;
        } else {
          Expr *n=p_assignment(p);
          if(!fe_is_integer(n->type))fe_error(n->loc,"array bound must have integer type");
          if(!p_is_ice(n)) {
            if(p->options&&p->options->warn_vla)fe_warn(n->loc,"variable length array [-Wvla]");
            d->bound=n;
          }
          else {
            uint64_t lo,hi;p_const_words(p,n,&lo,&hi);
            unsigned w=n->type->bits;
            if(!n->type->uns && w && w<=128 &&
               ((w>64?hi>>(w-65):lo>>(w-1))&1u))fe_error(n->loc,"array bound is negative");
            if(hi || lo>SIZE_MAX)fe_error(n->loc,"array bound exceeds size_t");
            /* The GNU zero-length extension applies to explicitly written
               constant bounds, including adjusted array parameters. A VLA
               bound, an omitted bound, and [*] never reach this branch. */
            if(!lo)p_pedantic(p,n->loc,"ISO C forbids zero-size arrays");
            d->count=(size_t)lo;
          }
        }
        p_expect(p,"]");
      }
    } else if(p_accept(p,"(")){suffix=append(c,TY_FN,t.loc);parameters(p,suffix);}
    else break;
  }
}
static Type *apply(Shape *s,Type *base,bool default_ms_abi) {
  if(!s)return base;
  Type *inner=apply(s->next,base,default_ms_abi);
  if(s->grouped_abi.text)return apply_call_abi(inner,s->grouped_abi);
  if(s->k==TY_PTR){
    if(inner->kind==TY_POSIT||fe_posit_signature(inner))
      fe_error(s->loc,"pointer to posit or posit function is not supported");
    if(inner->kind==TY_FN&&inner->old_style)fe_error(s->loc,"pointer type cannot have an old-style parameter identifier list");
    Type *ptr=fe_ptr(inner);
    check_segment_qualifiers(ptr,s->q,s->loc);
    ptr=qualify(ptr,s->q&~Q_RESTRICT);
    return s->q&Q_RESTRICT?fe_restrict_type(ptr,s->loc,NULL):ptr;
  }
  if(s->k==TY_FN) {
    if(inner->address_space)fe_error(s->loc,"function cannot return address-space-qualified storage by value");
    if(inner->kind==TY_FN||inner->kind==TY_ARRAY) fe_error(s->loc,"function cannot return array or function");
    Type *t=fe_basic(TY_FN,0);t->base=inner;t->params=s->params;t->prototype=s->prototype;
    t->vararg=s->vararg;t->old_style=s->old_style;t->prototype_vla_star=s->prototype_vla_star;
    t->fn_effects=s->effects;t->ms_abi=default_ms_abi;
    t->posit_signature=s->posit_params||inner->kind==TY_POSIT;return t;
  }
  if((s->q&Q_SEG)||inner->address_space)fe_error(s->loc,"x86 named address space arrays are unsupported; use a pointer to a qualified element");
  if(inner->kind==TY_POSIT)fe_error(s->loc,"arrays of posit are not supported");
  if(inner->incomplete||inner->kind==TY_FN) fe_error(s->loc,"array element must be a complete object type");
  if(inner->size && s->count>UINT_MAX/inner->size) fe_error(s->loc,"array object exceeds size limit");
  Type *t=type_new(TY_ARRAY,inner->size*s->count,inner->align);
  t->base=inner;t->count=s->count;fe_type_set_vla_count(t,s->bound);t->vla_star=s->vla_star;
  t->incomplete=s->unspecified;return qualify(t,s->q);
}
static inline bool simple_decl_term(const Tok *t) {
  return t->kind == T_PUNCT && t->text[1] == 0 &&
         (t->text[0] == ';' || t->text[0] == ',' || t->text[0] == ')' ||
          t->text[0] == '=' || t->text[0] == ':');
}
typedef enum { DECL_ORDINARY, DECL_PARAMETER, DECL_TYPEDEF } DeclRole;
static Type *declarator_attrs(Parser *p,Type *base,const char **name,bool abstr,FeAttrs **attrs_out,DeclRole role) {
  const char *ignored=NULL;if(!name) name=&ignored; *name=NULL;
  /* Fast path for the common unattributed `T x` and `T *x` declarators
   * terminated directly by `; , ) = :`: skips zeroing Attrs/Chain/Shape
   * stack buffers and attribute/shape passes on most locals and parameters. */
  /* A different type may share this small bucket. Only an entry for
     this exact anchor carries prefix attributes into its declarator. */
  SpecAttr *prefix_attr=decl_attrs[attr_bucket(base)];
  while(prefix_attr && !(prefix_attr->anchor==base && prefix_attr->base))
    prefix_attr=prefix_attr->next;
  if(!prefix_attr && !(p->options && p->options->parse_observe)) {
    const Tok *t0=p_current(p);
    /* Both unnamed parameters and type names such as (T) can end
       here, without a shape, a name or additional attributes. */
    if(abstr && (fe_token_eq(t0,",") || fe_token_eq(t0,")"))) return base;
    if(t0->kind==T_IDENT && p->pos+1<p->len && simple_decl_term(&p->toks[p->pos+1]) &&
       !type_keyword(p,t0) && !gnu_attribute(p)) {
      p_check_c23_identifier(p,*t0);
      *name=t0->text;
      ++p->pos;
      return base;
    }
    if(base->kind!=TY_POSIT && base->kind!=TY_FN && t0->kind==T_PUNCT && t0->text[0]=='*' &&
       t0->text[1]==0 && p->pos+1<p->len) {
      const Tok *t1=&p->toks[p->pos+1];
      if(abstr && (fe_token_eq(t1,",") || fe_token_eq(t1,")"))){
        ++p->pos;
        return fe_ptr(base);
      }
      const Tok *t2=p->pos+2<p->len?&p->toks[p->pos+2]:&p->eof;
      if(t1->kind==T_IDENT && simple_decl_term(t2) && t2->text[0]!=':' &&
         !type_keyword(p,t1) &&
         !(t1->text[0]=='_' && (!strcmp(t1->text,"__attribute__")||!strcmp(t1->text,"__attribute")))) {
        p_check_c23_identifier(p,*t1);
        *name=t1->text;
        p->pos+=2;
        return fe_ptr(base);
      }
    }
  }
  Shape inline_shapes[SHAPE_INLINE];
  Chain c={.inline_nodes=inline_shapes,.has_entity=attrs_out!=NULL};
  if(prefix_attr){c.attrs=prefix_attr->attrs;base=prefix_attr->base;}
  c.attrs.type_alias=role==DECL_TYPEDEF;
  if(attr_start(p))
    parse_attributes(p,&c.attrs,false,NULL,&c.attrs.diagnostics,attrs_out?ALIAS_BRACKET_TYPE:ALIAS_TYPE);
  reject_standard_effects(p,c.attrs.standard_effect_at,EFFECT_IGNORED);
  c.attrs.standard_effects=0;c.attrs.standard_effect_at=NULL;
  c.tail=&c.head;shape(p,&c,name,abstr);
  bool param=role==DECL_PARAMETER;
  for(Shape *s=c.head;s;s=s->next)if(s->k==TY_ARRAY&&(!param||s!=c.head)){
    if(s->has_static)
      fe_semantic_error(s->loc,"'static' used in array declarator %s",
                        param?"that is not the outermost array of a parameter":"outside of function prototype");
    if(s->q&Q_RESTRICT)
      fe_semantic_error(s->loc,"restrict array qualification is only valid on the outermost array of a parameter");
    if(s->q&Q_ATOMIC)
      fe_semantic_error(s->loc,"_Atomic array qualification is only valid on the outermost array of a parameter");
    if(s->q&(Q_CONST|Q_VOLATILE))
      fe_semantic_error(s->loc,"type qualifier used in array declarator %s",
                        param?"that is not the outermost array of a parameter":"outside of function prototype");
    s->q&=~(Q_CONST|Q_VOLATILE|Q_RESTRICT|Q_ATOMIC);
  }
  if(p->options&&p->options->warn_strict_prototypes&&!p->options->quiet){
    for(Shape *s=c.head;s;s=s->next)if(s->k==TY_FN&&!s->grouped_abi.text&&!s->prototype){
      /* A legacy definition can inherit a previous prototype. Declarations
         and nested function-pointer declarators still warrant a warning. */
      Var *prior=*name?p_lookup(p,*name):NULL;
      if(s==c.head&&(s->old_style||eq(p_peek(p),"{"))&&prior&&
         prior->kind==V_FUNCTION&&prior->type->prototype)continue;
      fe_group_warn(s->loc,p->options->strict_proto_severity,"function declarator lacks a prototype [-Wstrict-prototypes]");
    }
  }
  if(attrs_out)fe_attr_merge(attrs_out,c.attrs.diagnostics);
  else fe_attr_validate(p,c.attrs.diagnostics,ATTR_TYPE_ONLY);
  c.attrs.diagnostics=NULL;
  Type *t=apply(c.head,base,p->options&&p->options->x64_default_ms_abi);
  while(c.blocks){ShapeBlock *next=c.blocks->next;free(c.blocks);c.blocks=next;}
  /* The complete declarator distinguishes a function from an object which
     points to one. GNU aligned on a function is a separate extension. */
  if(t->kind==TY_FN&&c.attrs.standard_align.text)
    fe_semantic_error(c.attrs.standard_align.loc,"'%s' cannot specify alignment for a function",
                      c.attrs.standard_align.text);
  if(c.attrs.leading_effect_at||c.entity_effect_at){
    EffectContext context=function_or_pointer(t)?EFFECT_DECLARATION:EFFECT_NON_FUNCTION;
    reject_standard_effects(p,c.attrs.leading_effect_at,context);
    reject_standard_effects(p,c.entity_effect_at,context);
  }
  if(c.attrs.gnu_effects&&!function_or_pointer(t))misplaced_function_effect(p,c.attrs.gnu_effect_at);
  return apply_attrs(t,&c.attrs);
}
Type *p_named_declarator(Parser *p,Type *base,const char **name,unsigned storage,FeAttrs **attrs_out){
  return declarator_attrs(p,base,name,false,attrs_out,storage&SC_TYPEDEF?DECL_TYPEDEF:DECL_ORDINARY);
}
Type *p_parameter_declarator(Parser *p,Type *base,const char **name,bool abstr,FeAttrs **attrs_out){
  return declarator_attrs(p,base,name,abstr,attrs_out,DECL_PARAMETER);
}
Type *p_declarator(Parser *p,Type *base,const char **name,bool abstr) {
  return declarator_attrs(p,base,name,abstr,NULL,DECL_ORDINARY);
}
Type *p_post_attributes(Parser *p,Type *t,FeAttrs **attrs) {
  if (!attr_start(p)) return t;
  Attrs a={0};parse_attributes(p,&a,false,NULL,&a.diagnostics,ALIAS_BRACKET_TYPE);
  reject_standard_effects(p,a.standard_effect_at,function_or_pointer(t)?EFFECT_DECLARATION:EFFECT_NON_FUNCTION);
  fe_attr_merge(attrs,a.diagnostics);a.diagnostics=NULL;return apply_attrs(t,&a);
}
bool p_is_vm(Type *t) {
  for(;t && (t->kind==TY_ARRAY||t->kind==TY_PTR||t->kind==TY_FN);t=t->base)if(fe_vla_dimension(t))return true;
  return false;
}
Expr *p_size_expr(Type *t,SrcLoc at) {
  if(t->incomplete || t->kind==TY_FN)fe_error(at,"sizeof requires a complete object type");
  Expr *e=fe_ast_alloc(sizeof *e);
  bool dynamic=false;for(Type *b=t;b->kind==TY_ARRAY;b=b->base)if(fe_vla_dimension(b))dynamic=true;
  *e=(Expr){.kind=dynamic?X_VLA_SIZE:X_INT,.type=fe_integer(64,true,4),.loc=at};
  if(dynamic)e->of_type=t;
  else e->integer=t->size;
  return e;
}
Type *p_typename(Parser *p) {
  Type *base=p_typespec(p,NULL);
  const char *name=NULL; SrcLoc loc=p_peek(p).loc;
  Type *r=p_declarator(p,base,&name,true);
  if(name) fe_error(loc,"unexpected name '%s' in type name",name);
  return r;
}

typedef struct EnumDef EnumDef;
typedef struct Enumerator Enumerator;
struct Enumerator {Var *var; Enumerator *next;};
struct EnumDef {Type *tag,*fixed; Enumerator *values; EnumDef *next;};
/* Scratch for a single enum body. Keep the list authoritative for declaration
   recovery, compatibility and type finalization; indexing a whole scope would
   incorrectly conflate shadowing and C23 redeclarations with duplicates. */
typedef struct { Enumerator **slots; size_t capacity,count; } EnumSeen;
static Enumerator **enum_seen_slot(EnumSeen *seen,const char *name) {
  size_t i=fe_name_hash(name)&(seen->capacity-1);
  while(seen->slots[i] && strcmp(seen->slots[i]->var->name,name))
    i=(i+1)&(seen->capacity-1);
  return &seen->slots[i];
}
static Enumerator *enum_seen_find(EnumSeen *seen,Enumerator *list,Tok name,Enumerator ***slot) {
  /* No allocation for a body of 16 or fewer. Above that grow at half-full;
     only the scratch table changes address, never enumerators or their Vars. */
  if(seen->count>=16 && seen->count>=seen->capacity/2) {
    if(seen->count>SIZE_MAX/4/sizeof *seen->slots)fe_error(name.loc,"too many enumerators");
    size_t capacity=4*seen->count;
    free(seen->slots);seen->slots=fe_alloc(capacity*sizeof *seen->slots);
    seen->capacity=capacity;
    for(Enumerator *e=list;e;e=e->next)*enum_seen_slot(seen,e->var->name)=e;
  }
  if(seen->slots){*slot=enum_seen_slot(seen,name.text);return **slot;}
  while(list && strcmp(list->var->name,name.text))list=list->next;
  return list;
}
static EnumDef *enum_defs;
static EnumDef *enum_definition(Type *t){for(EnumDef *d=enum_defs;d;d=d->next)if(d->tag==t)return d;return NULL;}
typedef struct ActiveTag ActiveTag;
struct ActiveTag {Type *tag; ActiveTag *outer;};
static ActiveTag *active_tags;
typedef struct Comparing Comparing;
struct Comparing {Type *left,*right; Comparing *outer;};
static bool compare_types(Type *a,Type *b,bool skipq,bool strict,bool anon,Comparing *stack) {
  if(a==b)return true;
  if(!a||!b)return false;
  if(a->address_space!=b->address_space)return false;
  if(!skipq && (a->is_const!=b->is_const||a->is_volatile!=b->is_volatile||a->is_atomic!=b->is_atomic||a->is_restrict!=b->is_restrict))return false;
  if(a->kind!=b->kind) {
    if(strict)return false;
    if(a->kind==TY_ENUM && fe_is_integer(b))return compare_types(a->base,b,true,false,false,stack);
    if(b->kind==TY_ENUM && fe_is_integer(a))return compare_types(a,b->base,true,false,false,stack);
    return false;
  }
  /* Recursive records are compared coinductively. The pair is initially
     assumed compatible only while all of its member constraints are tested. */
  for(Comparing *p=stack;p;p=p->outer)if(p->left==a&&p->right==b)return true;
  Comparing item={a,b,stack};stack=&item;
  switch(a->kind) {
  case TY_VECTOR:return a->count==b->count&&compare_types(a->base,b->base,false,strict,false,stack);
  case TY_COMPLEX:return compare_types(a->base,b->base,false,strict,false,stack);
  case TY_ARRAY:
    if(strict && (a->count!=b->count||a->incomplete!=b->incomplete))return false;
    if(!a->incomplete&&!b->incomplete&&!fe_vla_dimension(a)&&!fe_vla_dimension(b)&&a->count!=b->count)return false;
    /* fall through */
  case TY_PTR:return compare_types(a->base,b->base,false,strict,false,stack);
  case TY_FN:{
    if(a->ms_abi!=b->ms_abi||a->preserve_none!=b->preserve_none)return false;
    if(!compare_types(a->base,b->base,false,strict,false,stack))return false;
    if(!a->prototype||!b->prototype){
      if(strict && a->prototype!=b->prototype)return false;
      if(!a->prototype&&!b->prototype)return true;
      Type *proto=a->prototype?a:b,*legacy=a->prototype?b:a;
      if(proto->vararg)return false;
      if(legacy->old_style){
        Var *x=proto->params,*y=legacy->params;
        for(;x&&y;x=x->next,y=y->next)
          if(!compare_types(x->type,fe_default_arg_type(y->type),true,strict,false,stack))return false;
        return !x&&!y;
      }
      for(Var *v=proto->params;v;v=v->next)
        if(fe_default_arg_type(v->type)!=v->type)return false;
      return true;
    }
    if(a->vararg!=b->vararg)return false;
    Var *i=a->params,*j=b->params;
    for(;i&&j;i=i->next,j=j->next)if(!compare_types(i->type,j->type,true,strict,false,stack))return false;
    return !i&&!j;
  }
  case TY_ENUM:case TY_STRUCT:case TY_UNION:{
    Type *aid=fe_type_tag_identity(a),*bid=fe_type_tag_identity(b);
    if(aid && aid==bid)return true;
    if(!anon) {
      /* A structurally compatible tag from a different scope is still a
         distinct type for typedef and same-scope member redeclarations. */
      const char *an=fe_type_tag_name(a),*bn=fe_type_tag_name(b);
      if(strict)return false;
      if(!a->structural_tag||!b->structural_tag||!an||!bn||strcmp(an,bn))return false;
      if(a->incomplete||b->incomplete){
        /* An active definition is not an opaque forward declaration.
           A different-scope tag cannot match it before its members or
           enumerators are known. The same tag already matched by identity. */
        for(ActiveTag *p=active_tags;p;p=p->outer)
          if((a->incomplete&&p->tag==aid)||
             (b->incomplete&&p->tag==bid))return false;
        return true;
      }
    }
    if(a->align!=b->align || a->size!=b->size)return false;
    if(a->kind==TY_ENUM){
      EnumDef *x=enum_definition(aid),*y=enum_definition(bid);
      if(!x||!y)return false;
      if(!!x->fixed!=!!y->fixed || (x->fixed&&!compare_types(x->fixed,y->fixed,false,strict,false,stack)))return false;
      size_t nx=0,ny=0;
      for(Enumerator *i=x->values;i;i=i->next){nx++;
        Enumerator *j=y->values;
        while(j&&strcmp(j->var->name,i->var->name))j=j->next;
        if(!j||i->var->enum_value!=j->var->enum_value||i->var->enum_value_hi!=j->var->enum_value_hi)return false;
      }
      for(Enumerator *j=y->values;j;j=j->next)ny++;
      return nx==ny;
    }
    Field *i=a->fields,*j=b->fields;
    for(;i&&j;i=i->next,j=j->next){
      /* Flexible members must correspond to flexible members. A sized
         member can fit into the same tail padding without making the
         declarations structurally compatible. This is different from
         compatible array bounds under a pointer in an ordinary member. */
      bool iflex=i->type->kind==TY_ARRAY&&i->type->incomplete;
      bool jflex=j->type->kind==TY_ARRAY&&j->type->incomplete;
      if(iflex!=jflex){
        /* GNU zero-length members have the same compatibility as a
           flexible tail in separate compatible types, but a positive
           explicitly sized member (or a VLA) does not. */
        Type *sized=iflex?j->type:i->type;
        if(strict||sized->kind!=TY_ARRAY||sized->count||fe_vla_dimension(sized))return false;
      }
      if(!!i->name!=!!j->name || (i->name&&strcmp(i->name,j->name)) || i->bit_width!=j->bit_width ||
         i->offset!=j->offset||i->bit_offset!=j->bit_offset||i->type->align!=j->type->align||
         !compare_types(i->type,j->type,false,strict,!i->name,stack))return false;
    }
    return !i&&!j;
  }
  default:return a->bits==b->bits&&a->rank==b->rank&&a->uns==b->uns&&a->is_plain_char==b->is_plain_char&&a->float_family==b->float_family;
  }
}
bool fe_types_identical(Type *a,Type *b){return compare_types(a,b,false,true,false,NULL);}
static bool same_member_type(Type *a,Type *b,bool compare_members) {
  return compare_types(a,b,false,true,compare_members,NULL);
}
bool fe_types_compatible(Type *a,Type *b,bool skipq) {
  return compare_types(a,b,skipq,false,false,NULL);
}
/* GNU's type-comparison builtin removes the outermost qualification.
   Array dimensions do not introduce a pointer qualification boundary. */
bool fe_builtin_types_compatible(Type *a,Type *b){
  while(a->kind==TY_ARRAY&&b->kind==TY_ARRAY){
    if(!a->incomplete&&!b->incomplete&&!fe_vla_dimension(a)&&!fe_vla_dimension(b)&&a->count!=b->count)
      return false;
    a=a->base;b=b->base;
  }
  return fe_types_compatible(a,b,true);
}
static Type *tagged(Parser *p,TypeKind k,const char *name,bool defining,bool local,SrcLoc loc,Attrs *spec) {
  Type *t=name?(local?p_current_tag(p,name):p_tag(p,name)):NULL;
  bool introduced=defining||!t;
  if(introduced&&(p->constexpr_initializer_depth||p->auto_initializer_depth))
    underspecified_tag(k,name,defining,loc,"underspecified object initializer");
  bool incompatible=t&&t->kind!=k;
  if(incompatible){
    if(k!=TY_ENUM||!c23(p))fe_error(loc,"tag '%s' used with a different kind",name);
    fe_semantic_error(loc,"'%s' defined as wrong kind of tag",name);
    t=NULL;
  }
  if(defining && t)for(ActiveTag *a=active_tags;a;a=a->outer)if(a->tag==t)fe_error(loc,"nested redefinition of tag '%s'",name);
  if(defining && !c23(p) && t && !t->incomplete && (k!=TY_ENUM || enum_definition(t)))fe_error(loc,"redefinition of tag '%s'",name);
  if(!t) {
    t=type_new(k,0,1);t->incomplete=true;fe_type_set_tag(t,t,name);t->structural_tag=c23(p);
    if(name&&!incompatible)p_bind_tag(p,name,t);
  }
  if(introduced&&spec){spec->introduced_tag=t;spec->tag_loc=loc;spec->defines_tag=defining;}
  return t;
}
/* GNU attributes after a referenced tag may decorate the following
   declarator: "struct S __attribute__((section(...))) object". */
static void tag_declarator_attrs(Attrs *tag,Attrs *outer,bool declares_tag,bool pre_used,bool pre_retain){
  FeAttrs *a=tag->diagnostics;
  if(declares_tag||!a)return;
  /* Only GNU attributes *after* a tag reference can mark the declarator.
     Leave the tag-keyword position and tag-only declarations to validation. */
  FeAttrs moved={.loc=a->loc,.section=a->section,
                 .used=a->used&&!pre_used,.retain=a->retain&&!pre_retain};
  if(!moved.section&&!moved.used&&!moved.retain)return;
  a->section=NULL;a->used=pre_used;a->retain=pre_retain;
  fe_attr_merge(&outer->diagnostics,&moved);
}
/* Parse the shared struct/union/enum prefix. Snapshot GNU tag flags
   before trailing attributes, which may instead decorate a declarator. */
static const char *tag_prefix(Parser *p,Attrs *att,Tok *start,
                              bool *pre_used,bool *pre_retain){
  parse_attributes(p,att,false,NULL,&att->diagnostics,ALIAS_TYPE);
  *start=p_peek(p);const char *name=NULL;
  reject_standard_effects(p,att->standard_effect_at,EFFECT_NON_FUNCTION);
  if(start->kind==T_IDENT){p_check_c23_identifier(p,*start);name=p_next(p).text;}
  *pre_used=att->diagnostics&&att->diagnostics->used;
  *pre_retain=att->diagnostics&&att->diagnostics->retain;
  if(gnu_attribute(p))attributes(p,att);
  return name;
}
/* Keep the authoritative layout list in declaration order. Build a sparse
   name index only for wide records, retaining unnamed fields in the ordinal
   used by designators. No entries are deleted, so an empty slot ends a probe. */
struct FieldIndex { size_t mask; FieldSlot slots[]; };
static FieldSlot *field_slot(FieldIndex *index,const char *name) {
  size_t i=fe_name_hash(name)&index->mask;
  while(index->slots[i].field && strcmp(index->slots[i].field->name,name))
    i=(i+1)&index->mask;
  return &index->slots[i];
}
const FieldSlot *p_indexed_member(FieldIndex *index,const char *name) {
  FieldSlot *slot=field_slot(index,name);
  return slot->field?slot:NULL;
}
static FieldIndex *index_member(FieldIndex *index,Field *first,Field *f,size_t count,SrcLoc at) {
  if(count>=16 && !(count&(count-1))) {
    /* Double when half full. The index is private until the type is complete. */
    if(count>(SIZE_MAX-sizeof *index)/sizeof(FieldSlot)/4)
      fe_error(at,"too many record members");
    free(index);
    index=fe_alloc(sizeof *index+4*count*sizeof(FieldSlot));
    index->mask=4*count-1;
    size_t i=0;
    for(Field *old=first;old;old=old->next,++i)
      if(old->name)*field_slot(index,old->name)=(FieldSlot){old,i};
  }
  if(!f->name)return index;
  if(index) {
    FieldSlot *slot=field_slot(index,f->name);
    if(slot->field)fe_error(at,"duplicate member '%s'",f->name);
    *slot=(FieldSlot){f,count};
  } else {
    for(Field *old=first;old;old=old->next)
      if(old->name&&!strcmp(old->name,f->name))fe_error(at,"duplicate member '%s'",f->name);
  }
  return index;
}

static Type *aggregate(Parser *p,TypeKind k,Attrs *outer) {
  Attrs att={0};Tok start;bool pre_used,pre_retain;
  const char *name=tag_prefix(p,&att,&start,&pre_used,&pre_retain);
  bool defining=eq(p_peek(p),"{");
  if(!name&&!defining)fe_error(start.loc,"expected a tag or member list");
  /* A stand-alone struct/union declaration opens a binding in this scope. */
  bool declaration=defining || eq(p_peek(p),";");
  Type *tag=tagged(p,k,name,defining,declaration,start.loc,outer);
  tag_declarator_attrs(&att,outer,declaration,pre_used,pre_retain);
  fe_attr_validate(p,att.diagnostics,defining?ATTR_TAG_DEF:declaration?ATTR_TAG_DECL:ATTR_TYPE_ONLY);
  bool repeated=defining&&!tag->incomplete;
  if(declaration&&!repeated)fe_attr_merge(&fe_type_tag_ensure(tag)->attrs,att.diagnostics);
  else if(!declaration&&name)fe_attr_deprecated(p,fe_tag_attrs(tag),start);
  if(!defining)return tag;
  Type *t=repeated?type_new(k,0,1):tag;
  ActiveTag active={tag,active_tags};active_tags=&active;
  size_t brace=p->pos;
  p_next(p);
  /* Collect member widths first: GNU permits "packed" after the closing
     brace, and it changes allocation-unit placement of preceding members. */
  FieldIndex *index=NULL;
  size_t field_count=0;
  bool promoted=false;
  size_t endbits=0; unsigned maxalign=1,maxplacement=1;Field **tail=&t->fields;
  while(!p_accept(p,"}")) {
    Tok first=p_peek(p);
    if(p->options&&p->options->gnu&&p_accept(p,";"))continue;
    if(eq(first,"_Static_assert")||eq(first,"static_assert")){p_static_assertion(p);continue;}
    /* A member declaration has its own __extension__ scope, just like
       a file- or block-scope declaration. Do not mask the next member. */
    bool old_extension=p->extension_expression;
    if(eq(first,"__extension__"))p->extension_expression=true;
    FeAttrs *lead=NULL;
    Type *base=p_typespec_attrs(p,NULL,&lead);
    do {
      FeAttrs *member_attrs=NULL;fe_attr_merge(&member_attrs,lead);
      const char *fn=NULL; Type *ft=base;
      if(!eq(p_peek(p),";"))
        ft=declarator_attrs(p,base,&fn,eq(p_peek(p),":"),&member_attrs,DECL_ORDINARY);
      if(ft->kind==TY_POSIT)fe_error(first.loc,"posit record members are not supported");
      if(ft->address_space)fe_error(first.loc,"address-space-qualified record member storage is unsupported");
      bool bit=p_accept(p,":"); uint64_t width=bit?constant(p):0;
      Attrs post={0};
      if(bit){
        if(gnu_attribute(p))attributes(p,&post);
        fe_attr_merge(&member_attrs,post.diagnostics);
        if(post.mode.text||post.call_abi.text||post.transparent.text)
          fe_error(first.loc,"invalid GNU type attribute after bit-field width");
        const Attrs *layout=final_attrs(ft);
        if(layout->standard_align.text)
          fe_semantic_error(layout->standard_align.loc,"standard alignment specifier cannot be applied to a bit-field");
      }
      fe_attr_validate(p,member_attrs,ATTR_MEMBER);
      if(bit && (!fe_is_integer(ft) || width>ft->bits || (!width&&fn)))fe_error(first.loc,"invalid bit-field");
      /* rank == 0 denotes _BitInt, whose default sign is not
         implementation-defined. Likewise preserve the declared enum type. */
      if(bit&&p->options&&p->options->unsigned_bitfields&&ft->kind==TY_INT&&
         ft->rank&&(!ft->uns||ft->is_plain_char)&&!ft->explicit_int_sign) {
        /* A shared specifier or typedef may also declare a non-bit-field. */
        ft=clone_final_type(ft);ft->uns=true;ft->is_plain_char=false;
      }
      if(!bit && !fn && ft->kind!=TY_STRUCT && ft->kind!=TY_UNION)fe_error(first.loc,"missing member declarator");
      if(p_is_vm(ft))fe_error(first.loc,"record member cannot have variably modified type");
      bool flex=ft->kind==TY_ARRAY && ft->incomplete;
      if(ft->kind==TY_FN || (ft->incomplete&&!flex))fe_error(first.loc,"member has incomplete or function type");
      Field *f=fe_ast_alloc(sizeof *f); *f=(Field){.name=fn,.type=ft,.bit_width=(unsigned)width,.attrs=member_attrs};
      f->pending.bit=bit;f->pending.pack=first.pack;f->pending.packed=post.packed;
      /* expect_alignment accepts only zero or powers of two in unsigned range.
         Encoding zero separately retains the distinction between absent and 1. */
      if(post.alignment)f->pending.align_log_plus_1=1+__builtin_ctz(post.alignment);
      index=index_member(index,t->fields,f,field_count++,first.loc);
      if(!fn&&!bit)promoted=true;
      *tail=f; tail=&f->next;
      if(flex && (!eq(p_peek(p),";") || p->pos+1>=p->len || !eq(p->toks[p->pos+1],"}") || k==TY_UNION))fe_error(first.loc,"flexible array member must finish a structure");
    }while(p_accept(p,","));
    p_expect(p,";");
    p->extension_expression=old_extension;
  }
  if(p->options&&p->options->parse_observe)
    p->options->parse_observe(p->options->parse_observe_ctx,FE_PARSE_RECORD,brace,p->pos,NULL);
  /* Promoted names require a recursive search to diagnose ambiguity. */
  if(promoted)free(index);
  else t->field_index=index;
  if(!field_count)p_pedantic(p,start.loc,k==TY_UNION?"union has no members":"struct has no members");
  if(gnu_attribute(p))parse_attributes(p,&att,true,NULL,&att.diagnostics,ALIAS_TYPE);
  fe_attr_validate(p,att.diagnostics,ATTR_TAG_DEF);
  for(Field *f=t->fields;f;f=f->next) {
    Type *ft=f->type;unsigned width=f->bit_width;
    const Attrs *fa=final_attrs(ft);
    /* A field's own attribute is queryable. Neither a packed containing
       record nor pragma pack decorates its individual field declarations. */
    if((fa->packed&&!fa->type_alias)||f->pending.packed)
      fe_attr_merge(&f->attrs,&(FeAttrs){.loc=start.loc,.packed=true});
    bool packed=att.packed||fa->packed||f->pending.packed;
    unsigned a=packed?1:ft->align,requested=fa->type_alias?0:fa->alignment;
    /* Alignment of the typedef is part of the member type. Unlike an
       aligned attribute on the member itself, it does not defeat packed. */
    if(f->pending.align_log_plus_1) {
      unsigned post_alignment=1u<<(f->pending.align_log_plus_1-1);
      if(post_alignment>requested)requested=post_alignment;
    }
    if(requested>a)a=requested;
    if(f->pending.pack && f->pending.pack<a)a=f->pending.pack;
    /* The vector's preferred placement is independent of the aggregate's
       required alignment; GCC caps the whole record, not these offsets.
       Explicit packing still caps the member placement. */
    unsigned placement=a;
    if(!packed&&!f->pending.pack&&!f->pending.bit){
      unsigned preferred=fe_vector_preferred_alignment(ft);
      if(preferred>placement)placement=preferred;
    }
    fe_field_set_alignment(f,placement);
    /* GNU pack caps member alignment, but bit-fields become consecutive
       bits even when the cap equals the natural alignment. */
    if(f->pending.pack)packed=true;
    /* On SysV x86, unnamed bit-fields reserve bits and obey the same
       allocation-unit boundaries, but do not raise aggregate alignment.
       This applies to nonzero widths in structs and unions as well. */
    if(!f->pending.bit||f->name){
      if(a>maxalign)maxalign=a;
      if(placement>maxplacement)maxplacement=placement;
    }
    size_t startbit=k==TY_UNION?0:endbits,finish;
    if(f->pending.bit) {
      /* A GNU alignment attribute moves the start of this field, not just
         the end of the record. It leaves the base type's storage unit
         intact. A pragma-pack cap applies to nonzero-width fields only. */
      unsigned storage_align=fa->unaltered_alignment&&!fa->type_alias?
                              fa->unaltered_alignment:ft->align;
      size_t unit=(size_t)storage_align*8;
      if(width&&f->pending.pack&&requested>f->pending.pack)requested=f->pending.pack;
      if(requested)startbit=roundup(startbit,(size_t)requested*8);
      if(!width || (!packed&&startbit%unit+width>ft->size*8))startbit=roundup(startbit,unit);
      if(packed) { f->offset=startbit/8;f->bit_offset=(unsigned)(startbit%8); }
      else {f->offset=(startbit/unit)*storage_align; f->bit_offset=(unsigned)(startbit%unit);}
      finish=startbit+width;
    } else {
      /* a is the member alignment and can be as large as UINT_MAX. Compute
         the bit alignment in size_t: a*8 in 32 bits wraps to zero for
         alignments >= 2^29 and roundup() would divide by zero. */
      startbit=roundup(startbit,(size_t)placement*8);f->offset=startbit/8;finish=startbit+(size_t)ft->size*8;
    }
    if(finish>endbits)endbits=finish;
    if(finish>((uint64_t)UINT_MAX)*8)fe_error(start.loc,"record too large");
  }
  if(att.alignment>maxalign)maxalign=att.alignment;
  if(maxalign>maxplacement)maxplacement=maxalign;
  /* Keep the layout arithmetic in 64 bits: rounding the last 4 GiB record up
     to its alignment used to wrap the 32-bit size to zero. Type.size is an
     unsigned field, so a larger object cannot be represented at all. */
  uint64_t object_bytes=roundup((endbits+7)/8,maxplacement);
  if(object_bytes>MAX_RECORD_BYTES)fe_error(start.loc,"record too large");
  t->size=(unsigned)object_bytes;t->bits=t->size*8;t->align=maxalign;t->incomplete=false;
  if(maxplacement>maxalign)fe_type_tag_ensure(t)->preferred_align=maxplacement;
  active_tags=active.outer;
  if(repeated) {
    if(!same_member_type(tag,t,true)){
      fe_semantic_error(start.loc,"redefinition of struct or union '%s' with incompatible members",name);
      return tag;
    }
    fe_attr_merge(&fe_type_tag_ensure(tag)->attrs,att.diagnostics);
    Field *one=tag->fields,*two=t->fields;
    for(;one&&two;one=one->next,two=two->next)fe_attr_merge(&one->attrs,two->attrs);
  }
  if(att.packed)fe_attr_merge(&fe_type_tag_ensure(tag)->attrs,&(FeAttrs){.loc=start.loc,.packed=true});
  if(att.transparent.text)mark_transparent(tag,att.transparent);
  fe_reflect_record(tag,start.loc);
  complete_qualifiers(tag);return tag;
}
/* Keep the mathematical sign separate from the magnitude. An unsigned
   initializer at UINTMAX_MAX need not have the same sign as a signed -1;
   an implicit successor must be checked before unsigned wraparound. */
typedef unsigned __int128 EnumWide;
typedef struct { EnumWide mag; bool negative; } EnumNumber;
static bool enum_fits(EnumNumber n,unsigned width,bool uns){
  if(uns)return !n.negative&&(width==128||n.mag<((EnumWide)1<<width));
  EnumWide half=(EnumWide)1<<(width-1);
  return n.negative?n.mag<=half:n.mag<half;
}
static Type *enum_unqual(Type *t){
  if(!t->is_const&&!t->is_volatile&&!t->is_atomic)return t;
  Type *u=fe_ast_alloc(sizeof(*u));*u=*t;u->is_const=u->is_volatile=u->is_atomic=false;return u;
}
static void enum_layout(Type *t,Type *base){
  t->base=base;t->size=base->size;t->align=base->align;t->rank=base->rank;t->uns=base->uns;t->bits=base->bits;
}
static Type *enum_widen(EnumNumber n,bool uns){
  for(unsigned rank=3;rank<=6;rank++){
    unsigned width=rank==3?32:rank==6?128:64;
    if(enum_fits(n,width,uns))return fe_integer(width,uns,rank);
  }
  return NULL;
}
static void enum_range_diagnostic(Parser *p,SrcLoc at,const char *message){
  if(!p->options||p->extension_expression)return;
  if(p->options->pedantic_errors)fe_semantic_error(at,"%s",message);
  else if(p->options->warn_pedantic)fe_warn(at,"%s [-Wpedantic]",message);
}
typedef struct EnumBaseContext EnumBaseContext;
struct EnumBaseContext {
  EnumBaseContext *outer;
  Scope *scope;
  const char *name;
  bool nested_definition, nested_without_fixed;
};
static EnumBaseContext *enum_bases;
static void skip_enum_body(Parser *p){
  unsigned braces=0;
  while(p_peek(p).kind!=T_EOF&&(braces||!eq(p_peek(p),"}"))){
    Tok skip=p_next(p);
    if(eq(skip,"{"))++braces;
    else if(eq(skip,"}"))--braces;
  }
}
static Type *enum_type(Parser *p,Attrs *outer) {
  Attrs att={0};Tok start;bool pre_used,pre_retain;
  const char *name=tag_prefix(p,&att,&start,&pre_used,&pre_retain);
  Type *fixed=NULL;
  EnumBaseContext selecting={.outer=enum_bases,.scope=p->scope,.name=name};
  size_t colon=p->pos;
  if(p_accept(p,":")&&(!name||p_is_type(p))){
    if(name&&c23(p))enum_bases=&selecting;
    fixed=enum_unqual(typespec(p,NULL,NULL,false,true));
    enum_bases=selecting.outer;
    if(fixed->kind!=TY_BOOL&&(fixed->kind!=TY_INT||!fixed->rank)){
      fe_semantic_error(start.loc,"invalid 'enum' underlying type; expected a non-bit-precise integer type");
      fixed=fe_integer(32,false,3);
    }
    p_c11_compat(p,start.loc,"ISO C does not support specifying 'enum' underlying types before C23");
  }else{
    /* A named enum in a generic association or unnamed bit-field can
       end immediately before the enclosing construct's colon. */
    p->pos=colon;
  }
  bool defining=eq(p_peek(p),"{");
  if(!defining && !name)fe_error(start.loc,"expected an enum tag or definition");
  if(defining&&name){
    /* The outer declaration has committed to a fixed representation, but
       its base can itself contain a type definition (for example typeof).
       Record nested definitions in this scope before completing the tag. */
    for(EnumBaseContext *b=enum_bases;b;b=b->outer){
      if(b->scope!=p->scope||strcmp(b->name,name))continue;
      b->nested_definition=true;
      if(!fixed){
        fe_semantic_error(start.loc,"'enum' declared with but defined without fixed underlying type");
        b->nested_without_fixed=true;
      }
      break;
    }
    if(selecting.nested_definition)fe_semantic_error(start.loc,"nested redefinition of enum '%s'",name);
  }
  if(c23(p)&&defining&&name&&active_tags){
    Type *current=p_current_tag(p,name);
    for(ActiveTag *a=active_tags;current&&current->kind==TY_ENUM&&a;a=a->outer){
      if(a->tag!=current)continue;
      fe_semantic_error(start.loc,"nested redefinition of enum '%s'",name);
      p_next(p);skip_enum_body(p);p_expect(p,"}");
      if(gnu_attribute(p))attributes(p,&att);
      if(!current->incomplete)return current;
      /* Preserve the in-progress tag and its enumerators. A complete
         recovery type lets sizeof and similar enclosing expressions
         continue checking without finalizing that earlier definition. */
      Type *recovery=type_new(TY_ENUM,0,1);
      fe_type_set_tag(recovery,current,name);
      recovery->structural_tag=current->structural_tag;
      enum_layout(recovery,fe_integer(32,false,3));
      return recovery;
    }
  }
  if(c23(p)&&fixed&&!defining&&!eq(p_peek(p),";"))
    fe_semantic_error(start.loc,"'enum' underlying type may not be specified here");
  if(outer && fixed){outer->fixed_enum_spec=true;outer->fixed_enum_body=defining;}
  /* A bare enum reference can refer outward, even without a declarator.
     A fixed forward declaration, like a definition, opens a local tag. */
  bool declaration=defining || eq(p_peek(p),";");
  Type *t=tagged(p,TY_ENUM,name,defining,defining||(fixed&&declaration),start.loc,outer);
  tag_declarator_attrs(&att,outer,declaration,pre_used,pre_retain);
  fe_attr_validate(p,att.diagnostics,defining?ATTR_TAG_DEF:declaration?ATTR_TAG_DECL:ATTR_TYPE_ONLY);
  if(declaration&&!defining)fe_attr_merge(&fe_type_tag_ensure(t)->attrs,att.diagnostics);
  else if(!declaration&&name)fe_attr_deprecated(p,fe_tag_attrs(t),start);
  EnumDef *old=enum_definition(t);
  if(selecting.nested_without_fixed){
    /* The nested nonfixed definition already diagnosed the conflict. Keep
       its types and names available without binding the outer definition's
       enumerators a second time during recovery. */
    if(defining){
      fe_semantic_error(p_peek(p).loc,"conflicting redefinition of enum '%s'",name);
      p_next(p);skip_enum_body(p);p_expect(p,"}");
      if(gnu_attribute(p))attributes(p,&att);
    }
    return t;
  }
  const char *conflict=NULL;
  if(defining&&!fixed&&t->enum_fixed)
    conflict="'enum' declared with but defined without fixed underlying type";
  else if(fixed&&t->base&&!t->enum_fixed)
    conflict="'enum' declared both with and without fixed underlying type";
  else if(fixed&&t->enum_fixed&&!same_member_type(t->base,fixed,false))
    conflict="'enum' underlying type incompatible with previous declaration";
  if(conflict){
    fe_semantic_error(start.loc,"%s",conflict);
    /* Keep the established tag and its enumerators intact. Finish parsing
       the mismatched declaration using a separate recovery type. */
    Type *recovery=type_new(TY_ENUM,0,1);fe_type_set_tag(recovery,recovery,name);
    recovery->structural_tag=c23(p);recovery->incomplete=true;
    t=recovery;old=NULL;
  }
  Type *base=fixed?fixed:t->base?t->base:fe_integer(32,false,3);
  EnumNumber value={0},down={0},up={0};
  Type *integer=fe_integer(32,false,3),*previous=NULL;
  SrcLoc last=start.loc;
  bool outside_standard=false;
  if(fixed){
    /* C23 makes the representation available inside a fixed enum body. */
    enum_layout(t,fixed);
    t->enum_fixed=true;t->incomplete=false;complete_qualifiers(t);
  }
  if(defining) {
    EnumDef *ed=fe_ast_alloc(sizeof *ed);*ed=(EnumDef){.tag=t,.fixed=fixed,.next=enum_defs};
    if(!old)enum_defs=ed;
    SrcLoc conflict_at={0};
    bool recovering_range=false;
    EnumSeen seen={0};
    ActiveTag active={t,active_tags};active_tags=&active;
    if(p->options&&p->options->parse_observe)
      p->options->parse_observe(p->options->parse_observe_ctx,FE_PARSE_ENUM,p->pos,p->pos+1,NULL);
    p_next(p);
    do {
      if(eq(p_peek(p),"}"))break;
      Tok n=p_next(p);if(n.kind!=T_IDENT)fe_error(n.loc,"expected enumerator");
      if(p_c23_literal_name(p,n)) {
        fe_semantic_error(n.loc,"cannot use keyword '%s' as enumeration constant",n.text);
        fe_note(n.loc,"'%s' is a keyword with '-std=c23' onwards",n.text);
        /* Skip a malformed enum body as a unit, preserving following declarations. */
        skip_enum_body(p);
        break;
      }
      Attrs ea={0};attributes(p,&ea);
      reject_standard_effects(p,ea.standard_effect_at,EFFECT_NON_FUNCTION);
      fe_attr_validate(p,ea.diagnostics,ATTR_ENUMERATOR);
      last=n.loc;
      Type *source=NULL;
      if(p_accept(p,"=")){
        Expr *e=p_assignment(p);uint64_t lo,hi;
        if(!fe_is_integer(e->type)) {
          fe_semantic_error(n.loc,"enumerator is not an integer constant expression");
          value=(EnumNumber){0};
        }else{
          p_const_words(p,e,&lo,&hi);
          EnumWide bits=((EnumWide)hi<<64)|lo;
          value.negative=!e->type->uns&&(hi>>63);
          value.mag=value.negative?0-bits:bits;
          source=enum_unqual(e->type);
        }
      }else if(previous){
        if(value.negative){
          if(--value.mag==0)value.negative=false;
        }else if(value.mag==~(EnumWide)0){
          fe_semantic_error(n.loc,"overflow in enumeration values");
          value.mag=0; /* parse following declarations, but do not emit */
        }else ++value.mag;
      }
      Enumerator *prev=old?old->values:NULL;
      while(prev && strcmp(prev->var->name,n.text))prev=prev->next;
      Type *et=fixed?t:prev?prev->var->type:integer;
      bool outside_int=!enum_fits(value,32,false),range_error=false;
      if(fixed){
        if(!enum_fits(value,fixed->bits,fixed->uns)){
          fe_semantic_error(n.loc,source?"enumerator value outside the range of underlying type":
                            "overflow in enumeration values");
          range_error=true;
        }
      }else if(prev){
        /* A redeclaration keeps the enumerator's established type. In
           particular, fitting the inferred enum representation does not
           suffice if the original enumerators all had type int. */
        if(!enum_fits(value,et->bits,et->uns)){
          fe_semantic_error(n.loc,"value of redeclared enumerator outside the range of its previous type");
          range_error=true;
        }
      }else if(outside_int){
        p_c11_compat(p,n.loc,"ISO C restricts enumerator values to range of 'int' before C23");
        if(!c23(p))enum_range_diagnostic(p,n.loc,"ISO C restricts enumerator values to range of 'int'");
        if(source)et=source;
        else if(previous&&enum_fits(value,previous->bits,previous->uns))et=previous;
        else{
          et=enum_widen(value,previous&&previous->uns);
          if(!et){fe_semantic_error(n.loc,"overflow in enumeration values");et=previous;}
        }
        if(!enum_fits(value,64,source?!value.negative:et->uns)){
          outside_standard=true;
          if(c23(p))enum_range_diagnostic(p,n.loc,"enumerator value outside the range of 'intmax_t' or 'uintmax_t'");
        }
      }
      previous=et;
      EnumWide bits=value.negative?0-value.mag:value.mag;
      uint64_t lo=(uint64_t)bits,hi=(uint64_t)(bits>>64);
      if(old){
        recovering_range|=range_error;
        if(!prev||(!range_error&&(prev->var->enum_value!=lo||prev->var->enum_value_hi!=hi))){
          if(prev){
            fe_semantic_error(n.loc,"conflicting redeclaration of enumerator '%s'",n.text);
            fe_note(prev->var->loc,"previous definition of '%s'",n.text);
          }
          if(!conflict_at.path)conflict_at=n.loc;
        }
      }
      Enumerator **slot=NULL;
      Enumerator *duplicate=enum_seen_find(&seen,ed->values,n,&slot);
      if(duplicate){
        fe_semantic_error(n.loc,"redeclaration of enumerator '%s'",n.text);
        fe_note(duplicate->var->loc,"previous definition of '%s'",n.text);
        if(old&&!conflict_at.path)conflict_at=n.loc;
        continue;
      }
      Var *v=prev?prev->var:fe_ast_alloc(sizeof *v);
      if(!prev){
        *v=(Var){.kind=V_ENUM,.name=n.text,.loc=n.loc,.type=et,.enum_value=lo,.enum_value_hi=hi,
                 .defined=true};
        if(c23(p))p_bind_enumerator(p,v);
        else p_bind(p,v);
      }
      if(ea.diagnostics)fe_attr_merge(&fe_var_rare_ensure(v)->attrs,ea.diagnostics);
      Enumerator *entry=fe_ast_alloc(sizeof *entry);*entry=(Enumerator){v,ed->values};ed->values=entry;
      if(slot)*slot=entry;
      ++seen.count;
      EnumNumber *extreme=value.negative?&down:&up;
      if(value.mag>extreme->mag)*extreme=value;
    }while(p_accept(p,","));
    free(seen.slots);
    p_expect(p,"}");active_tags=active.outer;
    if(gnu_attribute(p))parse_attributes(p,&att,true,NULL,&att.diagnostics,ALIAS_TYPE);
    fe_attr_validate(p,att.diagnostics,ATTR_TAG_DEF);
    fe_attr_merge(&fe_type_tag_ensure(t)->attrs,att.diagnostics);
    if(old) {
      size_t nold=0,nnew=0;for(Enumerator *e=old->values;e;e=e->next)nold++;for(Enumerator *e=ed->values;e;e=e->next)nnew++;
      if(conflict_at.path||(nold!=nnew&&!recovering_range))
        fe_semantic_error(conflict_at.path?conflict_at:start.loc,"conflicting redefinition of enum '%s'",name);
    }
    if(att.packed)fe_attr_merge(&fe_type_tag_ensure(t)->attrs,&(FeAttrs){.loc=start.loc,.packed=true});
    if(!fixed&&!old) {
      bool uns=!down.negative;
      bool narrow=att.packed||(p->options&&p->options->short_enums);
      if(narrow&&enum_fits(down,8,uns)&&enum_fits(up,8,uns))base=fe_integer(8,uns,1);
      else if(narrow&&enum_fits(down,16,uns)&&enum_fits(up,16,uns))base=fe_integer(16,uns,2);
      else if(enum_fits(down,32,uns)&&enum_fits(up,32,uns))base=fe_integer(32,uns,3);
      else if(enum_fits(down,64,uns)&&enum_fits(up,64,uns))base=fe_integer(64,uns,4);
      else {
        /* Pedantic C23 restricts enum values to intmax_t/uintmax_t. In
           GNU/non-pedantic mode native __int128 can cover mixed extremes. */
        if(!outside_standard&&c23(p))enum_range_diagnostic(p,last,"enumeration values exceed range of 'intmax_t'");
        if(!enum_fits(down,128,uns)||!enum_fits(up,128,uns)){
          fe_warn(last,"enumeration values exceed range of largest integer");
          uns=true;
        }
        base=fe_integer(128,uns,6);
      }
      /* Completed nonfixed enumerators only keep plain int when every
         constant fits int; otherwise their type is the enum itself. */
      bool all_int=enum_fits(down,32,false)&&enum_fits(up,32,false);
      for(Enumerator *e=ed->values;e;e=e->next)e->var->type=all_int?integer:t;
    }
  }
  enum_layout(t,base);
  t->incomplete=!defining&&!fixed&&t->incomplete;if(!t->incomplete)complete_qualifiers(t);return t;
}
