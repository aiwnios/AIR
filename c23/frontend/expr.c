/* C expression parsing and scalar conversions, shared by initializers and statements. */
#include "static_image.h"
#include "x64_builtin.h"
#include "../posit_runtime.h"
#include "air/posit_math.h"
#include "air/expr.h"
#include "air/simd.h"
#include "float_shape.h"
#include <ctype.h>
#include <float.h>
#include <fenv.h>
#include <limits.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

/* Recursive-descent expressions (parentheses, casts, unary chains and
 * right-nested ?:) have no natural bound; stop before the C stack is
 * exhausted and report an ordinary diagnostic. */
enum { FE_EXPR_MAX_DEPTH = 1024 };
static void expr_depth_enter(Parser *p) {
  if (p->expression_depth >= FE_EXPR_MAX_DEPTH)
  fe_error(p_current(p)->loc, "expression nesting exceeds implementation limit");
  ++p->expression_depth;
}
static void expr_depth_leave(Parser *p) {
  --p->expression_depth;
}

/* Work with compilers that support the __int128 type specifier but do not
   predeclare GCC's private __int128_t and __uint128_t aliases. */
typedef unsigned __int128 FoldWord;
typedef __int128 FoldSigned;
static FoldWord const_value(Parser *,Expr *);
#if defined(__x86_64__) && defined(__GLIBC__)
#  define FE_HOST_QUAD 1
typedef __float128 FeQuad;
extern FeQuad strtof128(const char *,char **);
#else
#  define FE_HOST_QUAD 0
#endif
static bool isquad(const Expr *e) {
  return e->type->kind == TY_FLOAT && e->type->bits == 128;
}
#if FE_HOST_QUAD
static FeQuad quad_value(Parser *,Expr *);
#  include "expr_short_float.inc"
#endif
static FoldWord truncate_to(FoldWord,Type *);
static Expr *zero(Type *,SrcLoc);
static Expr *initializer(Parser *,Type *,bool,bool,bool,bool);
static Expr *mk(ExprKind k,Type *t,SrcLoc at,Expr *a,Expr *b) {
  /* Expressions live through lowering. Each block is zeroed once and
       never moved, so argument, initializer and subtree links stay valid. */
  static Expr *next;
  static unsigned left;
  if (!left) {
    left = 256;
    next = fe_alloc(left*sizeof *next);
  }
  Expr *e = next++;
  --left;
  e->kind = k;
  e->type = t;
  e->loc = at;
  e->a = a;
  e->b = b;
  return e;
}
static Type *sint(void) {
  return fe_integer(32,false,3);
}
static Type *sword(void) {
  unsigned b = fe_pointer_width();
  return fe_integer(b,false,b==32?3:4);
}
static Type *usize(void) {
  unsigned b = fe_pointer_width();
  return fe_integer(b,true,b==32?3:4);
}
/* Store literal bits instead of a host long double so Expr stays 8-byte
   aligned, preserves NaN payloads, and does not grow with x87 padding. */
static void expr_set_real(Expr *e,long double x) {
#if LDBL_MANT_DIG == 64 && defined(__x86_64__)
    e->integer = 0;
  e->real_hi = 0;
  if (e->type->bits==32) {
    float v = (float)x;
    uint32_t u = 0;
    memcpy(&u,&v,4);
    e->integer = u;
  } else if (e->type->bits==64) {
    double v = (double)x;
    memcpy(&e->integer,&v,8);
  } else {
    memcpy(&e->integer,&x,8);
    memcpy(&e->real_exponent,(const char *)&x+8,2);
  }
#else
    fe_error(e->loc,"native extended literal encoding needs the x87 host format");
#endif
}
/* Reconstruct only the 10-byte x87 payload that expr_set_real stored. */
static long double expr_get_real(const Expr *e) {
#if LDBL_MANT_DIG == 64 && defined(__x86_64__)
    if (e->type->bits==32) {
    float f;
    uint32_t u = (uint32_t)e->integer;
    memcpy(&f,&u,4);
    return (long double)f;
  }
  if (e->type->bits==64) {
    double d;
    memcpy(&d,&e->integer,8);
    return (long double)d;
  }
  unsigned char raw[sizeof (long double)] = {0};
  memcpy(raw,&e->integer,8);
  memcpy(raw+8,&e->real_exponent,2);
  long double x;
  memcpy(&x,raw,sizeof x);
  return x;
#else
    fe_error(e->loc,"native extended literal encoding needs the x87 host format");
#endif
}
static Expr *integer(SrcLoc at,Type *t,uint64_t n) {
  Expr *e = mk(X_INT,t,at,NULL,NULL);
  e->integer = n;
  return e;
}
static Expr *integer_wide(SrcLoc at,Type *t,FoldWord v) {
  Expr *e = integer(at,t,(uint64_t)v);
  if (t->bits>64&&v>UINT64_MAX) {
    char repr[42];
    size_t pos = sizeof (repr);
    repr[--pos] = 0;
    do {
      repr[--pos] = (char)('0'+v % 10);
      v /= 10;
    } while (v);
    e->int_bytes = fe_copy(repr+pos,sizeof(repr)-pos-1);
  }
  return e;
}
static Type *array(Type *base,size_t len) {
  Type *r = fe_ast_alloc(sizeof(*r));
  *r = (Type){
    .kind = TY_ARRAY, .base = base, .count = len, .align = base->align,
    .size = (unsigned)(len*base->size)
  };
  return r;
}
static bool ptr(Type *t) {
  return t->kind == TY_PTR;
}
static bool arith(Type *t) {
  return fe_is_integer(t) || t->kind == TY_FLOAT;
}
static bool direct_cast_scalar(Type *t) {
  return arith(t) || ptr(t) || t->kind == TY_NULLPTR;
}
static bool aggregate(Type *t) {
  return t->kind == TY_STRUCT || t->kind == TY_UNION;
}
/* Anonymous structure/union members promote names without flattening
   their storage: preserve each field link for layout, lvalues and unions. */
typedef struct FieldPath {
  Field *f;
  size_t index;
  struct FieldPath *next;
} FieldPath;
static FieldPath *find_member(Type *t,const char *name,SrcLoc at) {
  FieldPath *result = NULL;
  size_t i = 0;
  if (t->field_index) {
    const FieldSlot *slot = p_indexed_member(t->field_index,name);
    if (!slot)return NULL;
    result = fe_ast_alloc(sizeof(*result));
    *result = (FieldPath){slot->field, slot->ordinal, NULL};
    return result;
  }
  for (Field *f=t->fields;f;f=f->next,i++) {
    FieldPath *suffix = NULL;
    if (!f->name&&aggregate(f->type)) {
      suffix = find_member(f->type,name,at);
      if (!suffix)continue;
    }
    else if (!f->name||strcmp(f->name,name))continue;
    if (result)fe_error(at,"ambiguous promoted member '%s'",name);
    result = fe_ast_alloc(sizeof(*result));
    *result = (FieldPath){f, i, suffix};
  }
  return result;
}
static FieldPath *require_member(Parser *p,Type *t,Tok name) {
  if (!aggregate(t)||name.kind!=T_IDENT)fe_error(name.loc,"invalid member lookup");
  p_check_c23_identifier(p,name);
  FieldPath *path = find_member(t,name.text,name.loc);
  if (!path)fe_error(name.loc,"unknown field '%s'",name.text);
  for (FieldPath *q=path;q;q=q->next)fe_attr_deprecated(p,q->f->attrs,name);
  return path;
}
static Type *member_qualified(Type *record,Type *field) {
  if (!record->is_const&&!record->is_volatile)return field;
  return fe_member_cv_type(record,field);
}
static bool vector_lane(const Expr *e) {
  return e->kind == X_INDEX && e->a->type->kind == TY_VECTOR;
}
static bool lv(const Expr *e) {
  return e->kind == X_INVALID_LITERAL || e->kind == X_VAR || e->kind == X_DEREF
      || (e->kind == X_INDEX && (!vector_lane(e) || lv(e->a)))
      || e->kind == X_STRING
      || (e->kind == X_INIT_LIST && !e->non_lvalue_initializer)
      || (e->kind == X_FIELD && lv(e->a));
}
bool p_expr_is_lvalue(const Expr *e) {
  return lv(e);
}
static unsigned qual(Type *t) {
  return t->is_const | (unsigned)t->is_volatile << 1
      | (unsigned)t->is_atomic << 2 | (unsigned)t->is_restrict << 3;
}
static bool compatible(Type *a,Type *b) {
  return fe_types_compatible(a,b,true);
}
Expr *p_convert(Expr *e,Type *t) {
  if (e->type==t)return e;
  if (t->kind!=TY_VOID&&(t->kind==TY_POSIT||e->type->kind==TY_POSIT)&&!compatible(e->type,t))
  fe_error(e->loc,"implicit posit conversion is not supported");
  Expr *cast = mk(X_CAST,t,e->loc,e,NULL);
  cast->fp_implicit_cast = t->kind == TY_FLOAT && e->type->kind == TY_FLOAT
      && t->bits == e->type->bits;
  return cast;
}
bool p_nested_designator(const Expr *e) {
  return e->kind == X_VAR && e->var->kind == V_FUNCTION && fe_var_lexical_owner(e->var);
}
/* An incomplete object's location and type can be used without its value.
   For example, &*p and typeof(*p) remain valid for a forward-declared tag. */
void p_require_complete_value(const Expr *e) {
  if (p_nested_designator(e))
  fe_semantic_error(e->loc,"nested function '%s' can only be called directly",e->var->name);
  Type *t = e->type;
  if (!t->incomplete||t->kind==TY_ARRAY||t->kind==TY_VOID||!lv(e))return;
  const char *tn = fe_type_tag_name(t);
  if (tn) {
    const char *tag = t->kind == TY_STRUCT ? "struct" : t->kind == TY_UNION
        ? "union" : "enum";
    fe_semantic_error(e->loc,"incomplete type '%s %s' where a complete type is required",tag,tn);
  } else fe_semantic_error(e->loc,"incomplete type where a complete type is required");
}
/* Preserve storage provenance through direct member access, but stop at
   a dereference: a pointer loaded from the literal can name other storage. */
static bool register_compound_object(const Expr *e) {
  while (e->kind==X_FIELD)e = e->a;
  return e->register_compound;
}
static Expr *decay(Expr *e) {
  if (e->type->kind==TY_ARRAY) {
    if (register_compound_object(e))
    fe_semantic_error(e->loc,"address of register compound literal requested");
    return p_convert(e,fe_ptr(e->type->base));
  }
  if (e->type->kind==TY_FN) {
    if (fe_posit_signature(e->type))
    fe_error(e->loc,"posit functions can only be called directly");
    return p_convert(e,fe_ptr(e->type));
  }
  return e;
}
Expr *p_value(Expr *e) {
  p_require_complete_value(e);
  e = decay(e);
  if (e->type->address_space) {
    /* The child is still the qualified storage access. Its value has
           ordinary representation (including a pointer's own target type). */
    Type *value = fe_ast_alloc(sizeof(*value));
    *value = *e->type;
    value->address_space = FE_ADDR_FLAT;
    return p_convert(e,value);
  }
  return e;
}
/* These operators produce values of the bit-field's range, not new
   full-width integer objects. Preserve that provenance at the promotion
   boundary without making their result an addressable bit-field. */
static unsigned promotion_field_width(const Expr *e) {
  for (;e;) {
    switch (e->kind) {
      case X_FIELD : return e->field ? e->field->bit_width : 0;
      case X_ASSIGN : case X_PREINC : case X_PREDEC : e = e->a;
      break;
      case X_COMMA : e = e->b;
      break;
      default : return 0;
    }
  }
  return 0;
}
static Expr *promote(Expr *e) {
  Type *t = e->type;
  unsigned width = promotion_field_width(e);
  Type *base = t->kind == TY_ENUM && t->base ? t->base : t;
  /* A conventional field's width, not its storage container, determines
       whether int can represent all its values. _BitInt is exempt. */
  if (base->kind==TY_INT&&base->rank&&width&&width<=32)
  return p_convert(e,base->uns&&width==32?fe_integer(32,true,3):sint());
  return (fe_is_bool(t) || (fe_is_integer(t)&&t->rank&&t->rank<3)) ? p_convert(e,sint()) : e;
}
/* Named address spaces are disjoint from flat memory and each other.
   Check recursively before GNU's ordinary incompatible-pointer warning
   path, which must not silently change a future access's segment. */
static bool pointer_space_conflict(Type *a,Type *b) {
  for (;;) {
    if (a->address_space!=b->address_space)return true;
    if ((a->kind!=TY_PTR&&a->kind!=TY_ARRAY)||(b->kind!=TY_PTR&&b->kind!=TY_ARRAY))return false;
    a = a->base;
    b = b->base;
  }
}
static bool nullvalue(Expr *e) {
  if (e->type->kind==TY_NULLPTR)return true;
  if (e->kind==X_CAST && ptr(e->type) && e->type->base->kind==TY_VOID&&!e->type->base->address_space&&!qual(e->type->base))e =
      e->a;
  return fe_is_integer(e->type) && p_is_ice(e) && const_value(NULL,e) == 0;
}
/* A record lvalue is not modifiable if any actual member or nested
   array element is const-qualified. Pointer referents are not members. */
static bool const_subobject(Type *t) {
  while (t->kind==TY_ARRAY) {
    if (t->is_const)return true;
    t = t->base;
  }
  if (t->is_const)return true;
  if (aggregate(t))
  for (Field *f=t->fields;f;f=f->next)
  if (const_subobject(f->type))return true;
  return false;
}
static void modifiable(Expr *e) {
  if (e->kind==X_VAR && e->var->kind==V_GLOBAL_RSP)
  fe_error(e->loc,"cannot assign to the reserved stack register from C");
  if (!lv(e)||e->type->incomplete||e->type->kind==TY_ARRAY||e->type->kind==TY_FN||e->type->kind==TY_VOID)
  fe_error(e->loc,"expected a modifiable lvalue");
  if (e->type->is_const||(aggregate(e->type)&&const_subobject(e->type)))
  fe_semantic_error(e->loc,"assignment of read-only location; expected a modifiable lvalue");
}
/* C23 arrays have their element's cv-qualification, even through multiple
   dimensions. A pointer element is a boundary: int ** and const int ** do
   not become assignment-compatible by stripping nested qualification. */
static unsigned array_cv(Type *t) {
  unsigned q = 0;
  while (t->kind==TY_ARRAY) {
    q |= qual(t)&11u;
    t = t->base;
  }
  return q | (qual(t)&11u);
}
static unsigned target_qual(Type *t,bool array_quals) {
  return array_quals && t->kind == TY_ARRAY ? array_cv(t) : qual(t);
}
static bool array_assignable(Type *a,Type *b) {
  while (a->kind==TY_ARRAY&&b->kind==TY_ARRAY) {
    if (!a->incomplete&&!b->incomplete&&!fe_vla_dimension(a)&&!fe_vla_dimension(b)&&a->count!=b->count)return false;
    a = a->base;
    b = b->base;
  }
  return a->kind != TY_ARRAY && b->kind != TY_ARRAY
      && a->is_atomic == b->is_atomic && compatible(a,b);
}
static Expr *complex_from_real(Expr *e,Type *t) {
  Expr *zero = mk(X_FLOAT,t->base,e->loc,NULL,NULL);
  return mk(X_COMPLEX_VALUE,t,e->loc,p_convert(e,t->base),zero);
}
static Expr *complex_convert(Expr *e,Type *t) {
  if (e->type->base->bits!=t->base->bits&&(e->type->is_atomic||t->is_atomic))
  fe_error(e->loc,"native atomic complex precision conversion is not implemented");
  return mk(X_CAST,t,e->loc,e,NULL);
}
static Expr *assign_context(Parser *p,Expr *e,Type *t,const char *action) {
  e = p_value(e);
  Type *s = e->type;
  if (t->kind==TY_COMPLEX&&arith(s))return complex_from_real(e,t);
  if (t->kind==TY_COMPLEX&&s->kind==TY_COMPLEX)return complex_convert(e,t);
  if ((arith(t)&&arith(s))||(fe_is_bool(t) && fe_has_truth(s))||compatible(t,s))return p_convert(e,t);
  if (ptr(t)&&nullvalue(e))return p_convert(e,t);
  if (ptr(t)&&ptr(s)) {
    Type *dst = t->base, *src = s->base;
    if (pointer_space_conflict(dst,src))fe_error(e->loc,"implicit conversion between disjoint address spaces requires an explicit cast");
    bool arrays = p && p->options && (p->options->c23 || p->options->gnu);
    bool through_array = arrays && dst->kind == TY_ARRAY
        && src->kind == TY_ARRAY && array_assignable(dst,src);
    unsigned discarded = target_qual(src,arrays)&~target_qual(dst,arrays);
    /* An ordinary void pointer carries an atomic object's address without
           authorizing a non-atomic access. Match GCC/Clang: preserve cv (and
           nested pointee types), but do not require atomic-qualified void. */
    if (dst->kind==TY_VOID&&!dst->is_atomic&&src->is_atomic)
    discarded &= ~(1u << 2);
    bool object_compatible = dst->is_atomic == src->is_atomic && compatible(dst,src);
    if (object_compatible||through_array||dst->kind==TY_VOID||src->kind==TY_VOID) {
      if (through_array&&array_cv(dst)!=array_cv(src))
      p_c11_compat(p,e->loc,"pointers to arrays with different qualifiers before C23");
      if (discarded) {
        const char *q = discarded == 1 ? "'const' qualifier" : discarded == 2
            ? "'volatile' qualifier" : "qualifiers";
        const char *option = arrays && (dst->kind == TY_ARRAY
            || src->kind == TY_ARRAY) ?
        "-Wdiscarded-array-qualifiers" : "-Wdiscarded-qualifiers";
        if (p&&p->options&&(p->options->pedantic_errors||(p->options->werror&&!p->options->quiet)))
        fe_semantic_error(e->loc,"%s discards %s from pointer target type [%s]",action,q,option);
        else fe_warn(e->loc,"%s discards %s from pointer target type [%s]",action,q,option);
        return p_convert(e,t);
      }
      if (arrays&&dst->kind==TY_ARRAY&&src->kind==TY_VOID&&(qual(src)&~qual(dst)))
      p_c11_compat(p,e->loc,"array with qualifier on the element is not qualified before C23");
      return p_convert(e,t);
    }
  }
  if (t->kind==TY_NULLPTR && nullvalue(e))return p_convert(e,t);
  if (t->kind==TY_NULLPTR||s->kind==TY_NULLPTR) {
    fe_semantic_error(e->loc,"incompatible types in %s involving nullptr_t",action);
    return p_convert(e,t);
  }
  if (ptr(t)&&ptr(s)&&t->base->kind==TY_FN&&s->base->kind==TY_FN&&t->base->ms_abi!=s->base->ms_abi)
  fe_error(e->loc,"implicit conversion between different function calling conventions");
  if (p&&p->options&&p->options->c23&&ptr(t)&&ptr(s)&&t->base->kind==TY_ENUM&&s->base->kind==TY_ENUM) {
    fe_semantic_error(e->loc,"%s from incompatible pointer type",action);
    return p_convert(e,t);
  }
  /* GNU modes diagnose incompatible pointer conversions but continue.
       This matters for byte-buffer APIs whose callers use unsigned char *. */
  if (ptr(t)&&t->base->address_space&&fe_is_integer(s))
  fe_error(e->loc,"integer conversion to an x86 named address space requires an explicit cast");
  if (p&&p->options&&p->options->gnu && ((ptr(t)&&(ptr(s)||fe_is_integer(s)))||(fe_is_integer(t)&&ptr(s)))) {
    fe_warn(e->loc,"incompatible pointer conversion");
    return p_convert(e,t);
  }
  fe_error(e->loc,"incompatible assignment");
}
static Expr *assign_in(Parser *p,Expr *e,Type *t) {
  return assign_context(p,e,t,"assignment");
}
Expr *p_assign_value(Parser *p,Expr *e,Type *t) {
  return assign_context(p,e,t,"return");
}
static unsigned digit(char ch) {
  if (ch>='0'&&ch<='9')return (unsigned)(ch-'0');
  if (ch>='A'&&ch<='F')return (unsigned)(ch-'A'+10);
  if (ch>='a'&&ch<='f')return (unsigned)(ch-'a'+10);
  return 16;
}
/* A preprocessing number is deliberately broader than a C constant
   (6.4.8 vs. 6.4.4). Check full digit runs before discarding separators. */
static const char *number_digits(const char *s,unsigned base,bool separators,Tok t,bool *have) {
  *have = false;
  while (digit(*s)<base) {
    *have = true;
    ++s;
    if (*s=='\'') {
      if (!separators || digit(s[1])>=base)
      fe_error(t.loc,"invalid digit separator in '%s'",t.text);
      ++s;
    }
  }
  if (*s=='\'')fe_error(t.loc,"invalid digit separator in '%s'",t.text);
  return s;
}
static bool imaginary_suffix(char c) {
  return c == 'i' || c == 'I' || c == 'j' || c == 'J';
}
/* Diagnose only after recognizing a well-formed floating suffix. Integer
   imaginary constants are a separate GNU extension, not a C2Y spelling. */
static void floating_imaginary_extension(Parser *p,SrcLoc at) {
  const FeOptions *o = p->options;
  if (!o||o->quiet||p->extension_expression)return;
  bool pedantic = !o->c2y && (o->warn_pedantic || o->pedantic_errors);
  if (!pedantic&&o->warn_c23_c2y<=0)return;
  const char *m = pedantic
      ? "imaginary constants are a C2Y feature or GCC extension [-Wpedantic]" :
  "imaginary constants are a C2Y feature [-Wc23-c2y-compat]";
  if ((pedantic&&o->pedantic_errors)||o->werror)fe_semantic_error(at,"%s",m);
  else fe_warn(at,"%s",m);
}
/* The integer and floating literal paths share the same posit suffix grammar. */
static unsigned posit_suffix(Tok t,const char **cursor) {
  const char *q = *cursor;
  unsigned bits;
  if (q[1]=='3'&&q[2]=='2')bits = 32;
  else if (q[1]=='6'&&q[2]=='4')bits = 64;
  else fe_error(t.loc,"invalid posit suffix in '%s'",t.text);
  *cursor += 3;
  return bits;
}
/* Unsuffixed decimal literals representable as int need no suffix or
   floating-point parser. A leading zero with more digits is not decimal. */
static Expr *number(Parser *p,Tok t) {
  const char *d = t.text;
  if (*d>='0' && *d<='9' && (*d!='0' || !d[1])) {
    uint32_t v = 0;
    do {
      v = v*10u+(unsigned)(*d++-'0');
      if (!*d && v<=INT32_MAX)return integer(t.loc,sint(),v);
    } while (v<=(uint32_t)INT32_MAX/10u && *d>='0' && *d<='9');
  }
  const char *s = t.text;
  bool c23 = !p->options || p->options->c23,
      gnu = p->options && p->options->gnu;
  bool hex = s[0] == '0' && (s[1] == 'x' || s[1] == 'X');
  bool bin = s[0] == '0' && (s[1] == 'b' || s[1] == 'B');
  bool oct = s[0] == '0' && (s[1] == 'o' || s[1] == 'O');
  if (oct&&!p->extension_expression)fe_octal_prefix(p->options,t.loc);
  if (oct&&strchr(s,'.')) {
    fe_semantic_error(t.loc,"invalid prefix on floating constant '%s'",s);
    return integer(t.loc,sint(),0);
  }
  bool fp = !bin && !oct && (strchr(s,'.') || strpbrk(s,hex?"pP":"eE"));
  if (fp) {
    unsigned base = hex ? 16 : 10, bits = 64;
    bool first, last = false;
    const char *after = number_digits(s+(hex?2:0),base,c23,t,&first);
    if (*after=='.')after = number_digits(after+1,base,c23,t,&last);
    if (!first&&!last)fe_error(t.loc,"floating constant requires significand digits");
    if (*after && strchr(hex?"pP":"eE",*after)) {
      bool exponent;
      ++after;
      if (*after=='+'||*after=='-')++after;
      after = number_digits(after,10,c23,t,&exponent);
      if (!exponent)fe_error(t.loc,"floating constant requires exponent digits");
    } else if (hex)fe_error(t.loc,"hexadecimal floating constant requires a binary exponent");
    const char *end_number = after;
    unsigned family = 0, posit_bits = 0;
    bool imaginary = imaginary_suffix(*after), long_suffix = false;
    if (imaginary)++after;
    if (*after=='p'||*after=='P') {
      posit_bits = posit_suffix(t,&after);
    } else if (*after=='f'||*after=='F') {
      bits = 32;
      ++after;
      if (!strncmp(after,"16",2)) {
        after += 2;
        family = bits = 16;
      }
      else if (!strncmp(after,"128",3)) {
        after += 3;
        family = bits = 128;
      }
      else if (!strncmp(after,"32",2)) {
        after += 2;
        family = 32;
        if (*after=='x'||*after=='X') {
          ++after;
          family = 33;
          bits = 64;
        }
      } else if (!strncmp(after,"64",2)) {
        after += 2;
        family = 64;
        bits = 64;
        if (*after=='x'||*after=='X') {
          ++after;
          family = 65;
          bits = 80;
        }
      }
    } else if ((*after=='b'||*after=='B')&&(after[1]=='f'||after[1]=='F')&&!strncmp(after+2,"16",2)) {
      if (!gnu&&!p->extension_expression)fe_error(t.loc,"bf16 floating suffix requires GNU mode");
      after += 4;
      bits = 16;
      family = FE_FLOAT_BF16;
    } else if (*after=='q'||*after=='Q') {
      if (!gnu&&!p->extension_expression)fe_error(t.loc,"Q floating suffix requires GNU mode");
      ++after;
      family = bits = 128;
    } else if (*after=='l'||*after=='L') {
      long_suffix = true;
      ++after;
    }
    if (!imaginary&&imaginary_suffix(*after)) {
      imaginary = true;
      ++after;
    }
    if (*after)fe_error(t.loc,"invalid floating suffix in '%s'",t.text);
    if (imaginary)floating_imaginary_extension(p,t.loc);
    if (family&&!p->extension_expression)fe_floatn_compat(p->options,t.loc,NULL);
    char *clean = fe_ast_alloc((size_t)(end_number-s)+1);
    size_t n = 0;
    for (;s<end_number;++s)if (*s!='\'')clean[n++] = *s;
    clean[n] = 0;
    if (family==65&&p->options&&p->options->long_double_64)
    bits = 128;
    if (posit_bits) {
      uint64_t word = 0;
      bool exact;
      if (posit_bits==32) {
        uint32_t w = 0;
        exact = air_posit32_from_text(clean,&w);
        word = w;
      }
      else exact = air_posit64_from_text(clean,&word);
      if (!exact) {
        /* Only literals beyond the bounded exact accumulator reach
                   the host conversion, which may carry a shorter significand. */
        long double value = strtold(clean,NULL);
        word = posit_bits == 32 ? air_posit32_from_ld(value) : air_posit64_from_ld(value);
      }
      Expr *e = mk(X_INT,fe_basic(TY_POSIT,posit_bits),t.loc,NULL,NULL);
      e->integer = word;
      return e;
    }
    Type *component = long_suffix ? fe_long_double(p->options) : fe_basic(TY_FLOAT,bits);
    component->float_family = family;
    bits = component->bits;
    /* Convert directly to the chosen precision instead of double rounding
           a decimal token through the host's extended value representation. */
    Expr *e = mk(X_FLOAT,component,t.loc,NULL,NULL);
    if (bits==16) {
#if FE_HOST_QUAD
            e->integer = short_literal(clean,family==FE_FLOAT_BF16,t.loc);
#else
            fe_error(t.loc,"16-bit floating literals need a native binary128 conversion on this host");
#endif
        } else if (bits==128) {
#if FE_HOST_QUAD
            FeQuad q = strtof128(clean,NULL);
      memcpy(&e->integer,&q,8);
      memcpy(&e->real_hi,(const char *)&q+8,8);
#else
            fe_error(t.loc,"binary128 literals need a native binary128 conversion on this host");
#endif
        } else {
      long double v = bits == 32 ? (long double)strtof(clean,NULL) :
      bits == 64 ? (long double)strtod(clean,NULL) : strtold(clean,NULL);
      expr_set_real(e,v);
    }
    if (!imaginary)return e;
    Expr *zero = mk(X_FLOAT,component,t.loc,NULL,NULL);
    return mk(X_COMPLEX_VALUE,fe_complex(component),t.loc,zero,e);
  }
  if (bin&&!c23&&!gnu)fe_error(t.loc,"binary integer constant requires C23 or GNU mode");
  if (bin)p_c11_compat(p,t.loc,"binary constants are a C23 feature");
  unsigned radix = hex ? 16 : bin ? 2 : *s == '0' ? 8 : 10;
  const char *start = s+(hex || bin || oct ? 2 : 0);
  bool any;
  const char *q = number_digits(start,radix,c23,t,&any);
  if (oct&&(*q=='8'||*q=='9')) {
    fe_semantic_error(t.loc,"invalid digit in octal constant '%s'",s);
    return integer(t.loc,sint(),0);
  }
  if (oct&&!any) {
    fe_semantic_error(t.loc,"invalid suffix on integer constant '%s'",s);
    return integer(t.loc,sint(),0);
  }
  if (!any)fe_error(t.loc,"invalid integer literal '%s'",t.text);
  FoldWord v = 0;
  for (const char *d=start;d<q;d++)if (*d!='\'') {
    unsigned a = digit(*d);
    /* A radix of at most 16 can add at most four significant bits. */
    if ((v>>124) && v>((~(FoldWord)0)-a)/radix)fe_error(t.loc,"integer literal exceeds 128 bits");
    v = v*radix+a;
  }
  bool u = *q == 'u' || *q == 'U', wb = false;
  unsigned l = 0;
  if (u)++q;
  if (!strncmp(q,"wb",2)||!strncmp(q,"WB",2)) {
    if (!p->extension_expression)
    fe_c23_extension(p->options,t.loc,"literal 'wb' suffixes");
    wb = true;
    q += 2;
  } else if (*q=='l'||*q=='L') {
    char c = *q++;
    l = 1;
    if (*q==c) {
      ++l;
      ++q;
    }
  }
  if (!u&&(*q=='u'||*q=='U')) {
    u = true;
    ++q;
  }
  if (*q=='p'||*q=='P') {
    unsigned posit_bits = posit_suffix(t,&q);
    if (u||wb||l)fe_error(t.loc,"posit suffix cannot be combined with integer suffixes in '%s'",t.text);
    if (v>UINT64_MAX)fe_error(t.loc,"integer posit literal exceeds 64 bits");
    Expr *e = mk(X_INT,fe_basic(TY_POSIT,posit_bits),t.loc,NULL,NULL);
    e->integer = posit_bits == 32 ? air_posit32_from_u64((uint64_t)v) :
    air_posit64_from_u64((uint64_t)v);
    return e;
  }
  if (oct&&*q) {
    fe_semantic_error(t.loc,"invalid suffix on integer constant '%s'",s);
    return integer(t.loc,sint(),0);
  }
  if (*q)fe_error(t.loc,"invalid integer suffix or digit in '%s'",t.text);
  if (wb) {
    unsigned bits = 1;
    for (FoldWord n=v;n>1;n>>=1)bits++;
    bits += !u;
    if (bits>128)fe_error(t.loc,"literal exceeds supported _BitInt width");
    return integer_wide(t.loc,fe_integer(bits,u,0),v);
  }
  if (v>UINT64_MAX)fe_error(t.loc,"integer literal exceeds standard integer range");
  if (!u&&radix==10&&v>INT64_MAX) {
    /* GCC's extension: an unsuffixed decimal too large for intmax_t is
           treated as unsigned with a warning. -pedantic-errors rejects it. */
    if (p->options&&p->options->pedantic_errors)
    fe_error(t.loc,"integer constant is so large that it is unsigned");
    fe_warn(t.loc,"integer constant is so large that it is unsigned");
    u = true;
  }
  for (unsigned rank=3+l;rank<=5;rank++) {
    unsigned bits = rank == 3 ? 32 : 64;
    uint64_t sm = bits == 32 ? INT32_MAX : INT64_MAX;
    if (!u && v<=sm)return integer(t.loc,fe_integer(bits,false,rank),v);
    if ((u||radix!=10)&&(bits==64||v<=UINT32_MAX))return integer(t.loc,fe_integer(bits,true,rank),v);
  }
  fe_error(t.loc,"decimal literal has no representable integer type");
}
static uint32_t escape(const char **pp,SrcLoc at) {
  const char *q = *pp;
  unsigned c = (unsigned char)*q++;
  if (c!='\\') {
    *pp = q;
    return c;
  }
  c = (unsigned char)*q++;
  uint32_t val = 0;
  switch (c) {
    case 'a' : val = 7;
    break;
    case 'b' : val = 8;
    break;
    case 't' : val = 9;
    break;
    case 'n' : val = 10;
    break;
    case 'v' : val = 11;
    break;
    case 'f' : val = 12;
    break;
    case 'r' : val = 13;
    break;
    case '\\' : case '\'' : case '"' : case '?' : val = c;
    break;
    case 'e' : val = 27;
    break;
    case 'x' :
    if (digit(*q)==16)fe_error(at,"empty hexadecimal escape");
    while (digit(*q)<16) {
      unsigned d = digit(*q++);
      if (val>(UINT32_MAX-d)/16)fe_error(at,"hexadecimal escape is out of range");
      val = 16*val+d;
    }
    break;
    case 'u' : case 'U' : for (unsigned i=0;i<(c=='u'?4u:8u);i++) {
      if (digit(*q)==16)fe_error(at,"invalid universal character");
      val = 16*val+digit(*q++);
    }
    break;
    default : if (c<'0'||c>'7')fe_error(at,"unknown escape sequence");
    val = c-'0';
    for (int i=1;i<3&&*q>='0'&&*q<='7';i++)val = 8*val+(unsigned)(*q++-'0');
  }
  *pp = q;
  return val;
}
static void putbyte(unsigned char **buf,unsigned char *scratch,size_t *len,size_t *cap,unsigned val) {
  if (*len+1>=*cap) {
    size_t ncap = *cap*2;
    unsigned char *grown;
    if (*buf==scratch) {
      grown = malloc(ncap);
      if (!grown)fe_error((SrcLoc){0},"out of memory");
      if (*len)memcpy(grown,scratch,*len);
    } else {
      grown = realloc(*buf,ncap);
      if (!grown)fe_error((SrcLoc){0},"out of memory");
    }
    *buf = grown;
    *cap = ncap;
  }
  (*buf)[(*len)++] = (unsigned char)val;
}
static void utf8(unsigned char **buf,unsigned char *scratch,size_t *len,size_t *cap,uint32_t x) {
  unsigned n = x < 128 ? 1 : x < 2048 ? 2 : x < 65536 ? 3 : 4;
  if (n==1) {
    putbyte(buf,scratch,len,cap,x);
    return;
  }
  putbyte(buf,scratch,len,cap,((0xffu<<(8-n))&255u)|(x>>(6*(n-1))));
  while (--n)putbyte(buf,scratch,len,cap,128|((x>>(6*(n-1)))&63));
}
static unsigned encoding(Tok t,char delim) {
  const char *q = strchr(t.text,delim);
  if (!q)fe_error(t.loc,"bad literal spelling");
  return q == t.text ? 0 : q-t.text == 2 ? 8 : *t.text == 'L'
      ? 1 : *t.text == 'u' ? 16 : 32;
}
static uint32_t source_char(const char **pp,SrcLoc at) {
  const unsigned char *p = (const unsigned char *)*pp;
  unsigned c = *p++, need;
  if (c<128) {
    *pp = (const char *)p;
    return c;
  }
  if (c>=0xc2&&c<=0xdf) {
    need = 1;
    c &= 31;
  }
  else if (c>=0xe0&&c<=0xef) {
    need = 2;
    c &= 15;
  }
  else if (c>=0xf0&&c<=0xf4) {
    need = 3;
    c &= 7;
  }
  else fe_error(at,"invalid UTF-8 literal");
  unsigned min = need == 1 ? 128 : need == 2 ? 2048 : 65536;
  while (need--) {
    unsigned b = *p++;
    if ((b&0xc0)!=0x80)fe_error(at,"invalid UTF-8 continuation");
    c = (c << 6) | (b&63);
  }
  if (c<min||c>0x10ffff||(c>=0xd800&&c<=0xdfff))fe_error(at,"invalid UTF-8 scalar");
  *pp = (const char *)p;
  return c;
}
static Expr *literal(Parser *p,Tok t) {
  /* 32-byte inline scratch avoids heap allocs for all character literals
       and packs short string literals directly into the spelling arena. */
  bool str = t.kind == T_STRING;
  char delim = str ? '"' : '\'';
  unsigned char scratch[32];
  size_t cap = sizeof scratch, len = 0;
  unsigned char *buf = scratch;
  SrcLoc start = t.loc;
  unsigned enc = encoding(t,delim);
  /* Concatenation determines the encoding for all components, even an
       ordinary string preceding its first wide neighbor. */
  bool invalid_concat = false;
  for (size_t i=p->pos;str && i<p->len && p->toks[i].kind==T_STRING;i++) {
    unsigned next = encoding(p->toks[i],delim);
    if (next&&enc&&next!=enc) {
      if (!invalid_concat)
      fe_semantic_error(p->toks[i].loc,"unsupported non-standard concatenation of string literals with different encodings");
      invalid_concat = true;
    } else if (next)enc = next;
  }
  Type *elem = enc == 1 ? fe_wchar(p->options) : enc == 16 ? fe_integer(16,true,2) : enc
      == 32 ? fe_integer(32,true,3) :
  enc == 8 && p->options && p->options->c23 ? fe_integer(8,true,1) : fe_char(p->options&&p->options->plain_char_unsigned);
  /* GCC's -Wwrite-strings in C makes the literal's element type const.
       Keep the canonical character type and character constants unmodified. */
  if (str&&p->options&&p->options->write_strings) {
    Type *qualified = fe_ast_alloc(sizeof(*qualified));
    *qualified = *elem;
    qualified->is_const = true;
    elem = qualified;
  }
  if (invalid_concat) {
    /* Consume the malformed sequence once. A typed empty recovery node
           lets parsing continue, but the error prevents all codegen. */
    while (p_peek(p).kind==T_STRING)p_next(p);
    char *empty = fe_spell_alloc(elem->size);
    memset(empty,0,elem->size);
    Expr *e = mk(X_STRING,array(elem,1),start,NULL,NULL);
    e->str_bytes = empty;
    e->len = elem->size;
    return e;
  }
  unsigned unit = elem->size;
  uint64_t v = 0;
  bool utf8_char = !str && enc == 8;
  for (;;) {
    const char *q = strchr(t.text,delim)+1;
    while (*q&&*q!=delim) {
      const char *spelling = q;
      bool slash = *q == '\\', ucn = slash && (q[1] == 'u' || q[1] == 'U');
      uint32_t x = slash ? escape(&q,t.loc) : source_char(&q,t.loc);
      bool unicode = ucn || !slash;
      if (unicode&&(x>0x10ffff||(x>=0xd800&&x<=0xdfff))) {
        if (!utf8_char)fe_error(t.loc,"invalid Unicode scalar");
        fe_semantic_error(t.loc,"invalid Unicode scalar in character literal");
        if (buf!=scratch)free(buf);
        return integer(start,elem,0);
      }
      if (unit==1 && unicode) {
        if (utf8_char&&x>127) {
          fe_semantic_error(t.loc,"character not encodable in a single code unit");
          if (buf!=scratch)free(buf);
          return integer(start,elem,0);
        }
        size_t old = len;
        utf8(&buf,scratch,&len,&cap,x);
        for (size_t k=old;k<len;k++)v = (v << 8) | buf[k];
      } else {
        if (unit==1&&x>255) {
          if (!utf8_char)fe_error(t.loc,"escape out of range for byte literal");
          fe_semantic_error(t.loc,"%s escape sequence out of range",spelling[1]=='x'?"hex":"octal");
          if (buf!=scratch)free(buf);
          return integer(start,elem,0);
        }
        if (unit==2 && x>65535) {
          if (!str||!unicode)fe_error(t.loc,"character does not fit one UTF-16 code unit");
          x -= 0x10000;
          unsigned hi = 0xd800+(x >> 10);
          putbyte(&buf,scratch,&len,&cap,hi);
          putbyte(&buf,scratch,&len,&cap,hi>>8);
          x = 0xdc00+(x&1023);
        }
        for (unsigned j=0;j<unit;j++)putbyte(&buf,scratch,&len,&cap,x>>(j*8));
        v = unit == 1 ? (v << 8) | (unsigned char)x : x;
      }
    }
    if (!*q)fe_error(t.loc,"unterminated literal");
    if (!str||p_peek(p).kind!=T_STRING)break;
    t = p_next(p);
  }
  if (!str) {
    if (buf!=scratch)free(buf);
    if (!len) {
      fe_semantic_error(start,"empty character constant");
      return integer(start,enc?elem:sint(),0);
    }
    if (enc && len!=unit) {
      if (!utf8_char)fe_error(start,"prefixed character literal must have one code unit");
      fe_semantic_error(start,"multi-character literal cannot have an encoding prefix");
      return integer(start,elem,0);
    }
    /* Ordinary single-byte constants have type int, with the value
           obtained from plain char in this target's execution encoding. */
    if (!enc && len==1 && !elem->uns && (v&128))v |= ~UINT64_C(255);
    return integer(start,enc?elem:sint(),v);
  }
  for (unsigned j=0;j<unit;j++)putbyte(&buf,scratch,&len,&cap,0);
  const char *final_bytes;
  if (buf==scratch) {
    char *packed = fe_spell_alloc(len);
    memcpy(packed,scratch,len);
    final_bytes = packed;
  } else {
    final_bytes = (const char *)buf;
  }
  Expr *e = mk(X_STRING,array(elem,len/unit),start,NULL,NULL);
  e->str_bytes = final_bytes;
  e->len = len;
  return e;
}
static Expr *cast(Parser *p);
static Expr *unary(Parser *p);
static Expr *conditional(Parser *p);
/* Builtins taking types cannot be parsed as ordinary call arguments. */
/* ISO C2Y introduces type control and allows incomplete/function
   associations. Before C2Y GCC accepts these as extensions; compatibility
   flags may independently enable or suppress their diagnostics. */
static void generic_c2y(Parser *p,SrcLoc at,const char *feature) {
  const FeOptions *o = p->options;
  if (!o||p->extension_expression||o->warn_c23_c2y<0)return;
  const char *group = o->warn_c23_c2y > 0 ? "-Wc23-c2y-compat" : "-Wpedantic";
  if (!o->c2y&&o->pedantic_errors)
  fe_semantic_error(at,"ISO C does not support %s before C2Y [%s]",feature,group);
  else if (o->warn_c23_c2y>0||(!o->c2y&&o->warn_pedantic)) {
    if (o->werror&&!o->quiet)
    fe_semantic_error(at,"ISO C does not support %s before C2Y [%s]",feature,group);
    else fe_warn(at,"ISO C does not support %s before C2Y [%s]",feature,group);
  }
}
static Expr *generic(Parser *p,Tok op) {
  p_expect(p,"(");
  bool type_control = p_is_type(p);
  Type *control;
  if (type_control) {
    SrcLoc at = p_peek(p).loc;
    generic_c2y(p,at,"use of type name as '_Generic' controlling operand");
    control = p_typename(p);
    if (p_is_vm(control))fe_error(at,"variable length type in '_Generic' controlling operand");
  } else {
    /* Generic selection uses the converted type but never requires the
           value of its controlling expression, even with an incomplete tag. */
    control = decay(p_assignment(p))->type;
  }
  p_expect(p,",");
  Expr *hit = NULL, *fallback = NULL;
  Type **seen = NULL;
  size_t n = 0;
  do {
    Type *key = NULL;
    if (!p_accept(p,"default")) {
      SrcLoc at = p_peek(p).loc;
      key = p_typename(p);
      if (p_is_vm(key))fe_error(at,"'_Generic' association has variable length type");
      if (key->kind==TY_FN)
      generic_c2y(p,at,"'_Generic' association with function type");
      else if (key->kind==TY_VOID||key->incomplete)
      generic_c2y(p,at,"'_Generic' association with incomplete type");
      for (size_t i=0;i<n;i++)if (fe_types_compatible(key,seen[i],false))fe_error(op.loc,"duplicate compatible generic association");
      Type **tmp = realloc(seen,(n+1)*sizeof(*seen));
      if (!tmp)fe_error(op.loc,"out of memory");
      seen = tmp;
      seen[n++] = key;
    } else if (fallback)fe_error(op.loc,"duplicate default generic association");
    p_expect(p,":");
    Expr *arm = p_assignment(p);
    if (!key)fallback = arm;
    else if (type_control?fe_types_compatible(key,control,false):!qual(key)&&compatible(key,control))hit =
        arm;
  } while (p_accept(p,","));
  p_expect(p,")");
  free(seen);
  if (!hit&&!fallback)fe_error(op.loc,"no matching generic association");
  return hit ? hit : fallback;
}
static bool constant_form(Expr *e) {
  switch (e->kind) {
    case X_INT : case X_FLOAT : case X_STRING : return true;
    case X_CAST : case X_BNOT : case X_NOT : case X_NEG : return constant_form(e->a);
    case X_COND : return constant_form(e->a) && constant_form(e->b)
        && constant_form(e->c);
    default : return e->kind >= X_ADD && e->kind <= X_LOR && constant_form(e->a)
        && constant_form(e->b);
  }
}
/* This is a GCC builtin fold, not an integer constant expression rule.
   In particular a volatile/atomic read or call must not disappear merely
   because another operand would make the numerical result independent. */
static bool probe_pure(Expr *e) {
  if (e->type->is_volatile||e->type->is_atomic)return false;
  switch (e->kind) {
    case X_INT : case X_FLOAT : case X_STRING : case X_VAR : return true;
    case X_CAST : case X_NOT : case X_BNOT : return probe_pure(e->a);
    case X_LAND : case X_LOR : case X_AND : case X_OR : case X_XOR :
    return probe_pure(e->a) && probe_pure(e->b);
    default : return false;
  }
}
enum { PROBE_UNKNOWN = -1, PROBE_ZERO, PROBE_NONZERO };
static int probe_truth(Expr *e) {
  if (!fe_is_integer(e->type))return PROBE_UNKNOWN;
  switch (e->kind) {
    case X_INT : {
      uint64_t lo, hi;
      p_const_words(NULL,e,&lo,&hi);
      return (lo||hi) ? PROBE_NONZERO : PROBE_ZERO;
    }
    case X_CAST :
    if (probe_truth(e->a)==PROBE_ZERO)return PROBE_ZERO;
    return PROBE_UNKNOWN;
    case X_NOT : {
      int a = probe_truth(e->a);
      return a == PROBE_UNKNOWN ? a : !a;
    }
    case X_LAND : case X_LOR : {
      int stop = e->kind == X_LAND ? PROBE_ZERO : PROBE_NONZERO;
      int a = probe_truth(e->a);
      if (a==stop)return stop; /* An unevaluated arm may have effects. */
      int b = probe_truth(e->b);
      if (a!=PROBE_UNKNOWN&&(b!=PROBE_UNKNOWN))return b;
      if (b==stop&&probe_pure(e->a))return stop;
      return PROBE_UNKNOWN;
    }
    case X_MUL : case X_AND :
    if ((probe_truth(e->a)==PROBE_ZERO&&probe_pure(e->b))||
           (probe_truth(e->b)==PROBE_ZERO&&probe_pure(e->a)))return PROBE_ZERO;
    return PROBE_UNKNOWN;
    case X_COND : {
      int predicate = probe_truth(e->a);
      return predicate == PROBE_UNKNOWN ? predicate : probe_truth(predicate?e->b:e->c);
    }
    default : return PROBE_UNKNOWN;
  }
}
static bool builtin_constant_form(Expr *e) {
  /* A constant mask or comparison can select the constant arm even when
       the unselected arm calls a function.  Use the checked evaluator, not
       the diagnostic ICE path: this builtin never evaluates its operand. */
  bool truth;
  if (constant_form(e)||p_try_integer_truth(e,&truth)||probe_truth(e)!=PROBE_UNKNOWN)return true;
  if (e->kind==X_COND) {
    int predicate = probe_truth(e->a);
    if (predicate!=PROBE_UNKNOWN)return builtin_constant_form(predicate?e->b:e->c);
  }
  return false;
}
#include "expr_atomic.inc"
#include "expr_bit_intrinsics.inc"
#include "expr_overflow.inc"
#include "expr_memory.inc"
#include "expr_builtins.inc"
static Expr *primary(Parser *p) {
  Tok t = p_next(p);
  if (fe_eq(t,"(")) {
    if (fe_eq(p_peek(p),"{")) {
      if (!p->function)fe_error(t.loc,"statement expression at file scope");
      if (!t.system_header)
      p_pedantic(p,t.loc,"ISO C forbids braced-groups within expressions");
      Stmt *block = p_stmt_expr_block(p);
      Stmt **tail = &block->body;
      while (*tail&&(*tail)->next)tail = &(*tail)->next;
      /* A label does not stop the final expression statement from
               producing the value of the enclosing GNU expression. */
      while (*tail&&(*tail)->kind==S_LABEL)tail = &(*tail)->body;
      Expr *val = NULL;
      if (*tail&&(*tail)->kind==S_EXPR) {
        val = (*tail)->expr;
        *tail = NULL;
      }
      p_expect(p,")");
      Expr *e = mk(X_STMT_EXPR,val?val->type:fe_basic(TY_VOID,0),t.loc,val,NULL);
      e->statements = block->body;
      return e;
    }
    Expr *a = p_expr(p);
    p_expect(p,")");
    return a;
  }
  if (t.kind==T_NUMBER)return number(p,t);
  if (t.kind==T_STRING||t.kind==T_CHARACTER)return literal(p,t);
  if (t.kind==T_IDENT) {
    if (aircc_posit_runtime_name(t.text))fe_error(t.loc,"identifier is reserved for the AIRcc posit runtime");
    if (t.text[0]=='_') {
      Expr *intrinsic = builtin(p,t);
      if (intrinsic)return intrinsic;
    }
    /* In earlier dialects these spellings use ordinary name lookup. */
    if (!p->options||p->options->c23) {
      if (fe_eq(t,"true")||fe_eq(t,"false"))
      return integer(t.loc,fe_basic(TY_BOOL,8),fe_eq(t,"true"));
      if (fe_eq(t,"nullptr")) {
        p_c11_compat(p,t.loc,"ISO C does not support 'nullptr' before C23");
        return integer(t.loc,fe_basic(TY_NULLPTR,64),0);
      }
    }
    Type *view = NULL;
    Var *v = p_lookup_view_hashed(p,t.text,fe_token_hash(&t),&view);
    if (v&&v->kind==V_AUTO_PENDING) {
      fe_semantic_error(t.loc,"underspecified '%s' referenced in its initializer",t.text);
      return integer(t.loc,sint(),0);
    }
    if (!v&&p->options&&p->options->gnu&&p->options->standard_year<1999&&
           fe_eq(p_peek(p),"("))
    v = p_implicit_function(p,t,&view);
    if (!v||v->kind==V_TYPEDEF)fe_error(t.loc,"undeclared expression identifier '%s'",t.text);
    if (v->checking_constexpr_initializer)
    fe_semantic_error(t.loc,"underspecified '%s' referenced in its initializer",t.text);
    v->referenced = true;
    fe_attr_deprecated(p,fe_var_attrs(v),t);
    if (v->kind==V_ENUM)
    return integer_wide(t.loc,v->type,((FoldWord)v->enum_value_hi<<64)|v->enum_value);
    if (p->function&&fe_var_lexical_owner(p->function)&&v->local&&v->kind==V_OBJECT&&
           v->lexical_owner&&v->lexical_owner!=p->function) {
      if (fe_var_register_name(v)||p_is_vm(v->type))
      fe_error(t.loc,"variably modified or fixed-register nested function capture is not supported");
      if (!fe_var_capture_slot(v))
      fe_var_rare_ensure(v)->capture_slot = ++fe_var_rare_ensure(v->lexical_owner)->capture_count;
    }
    Expr *e = mk(X_VAR,view?view:v->type,t.loc,NULL,NULL);
    e->var = v;
    if (v->internal&&v->type->is_const)
    e->static_const_definition_seen = v->defined && fe_var_initializer(v);
    return e;
  }
  fe_error(t.loc,"expected expression, found '%s'",t.text);
}
static bool gnu_empty_stride(Parser *p,Type *base) {
  return p->options && p->options->gnu && !base->incomplete &&
  (aggregate(base) || base->kind == TY_ARRAY) && !base->size;
}
static bool step_pointer(Parser *p,Type *t) {
  if (!ptr(t))return false;
  Type *base = t->base;
  return base->size || p_is_vm(base) || gnu_empty_stride(p,base)
      || (p->options &&
          (base->kind == TY_VOID || (p->options->gnu && base->kind == TY_FN)));
}
static void complex_incdec_extension(Parser *p,SrcLoc at) {
  const FeOptions *o = p->options;
  if (!o||p->extension_expression||o->warn_c23_c2y<0)return;
  bool old_pedantic = !o->c2y && (o->warn_pedantic || o->pedantic_errors);
  if (!old_pedantic&&o->warn_c23_c2y<=0)return;
  const char *msg =
      "ISO C does not support '++' and '--' on complex types before C2Y";
  const char *group = o->warn_c23_c2y > 0 ? "-Wc23-c2y-compat" : "-Wpedantic";
  if (old_pedantic&&o->pedantic_errors)fe_semantic_error(at,"%s [%s]",msg,group);
  else fe_warn(at,"%s [%s]",msg,group);
}
static Expr *incdec(Parser *p,Expr *e,Tok t,bool pre) {
  modifiable(e);
  if (e->type->kind==TY_COMPLEX) {
    Type *component = e->type->base;
    if (e->type->is_atomic)fe_error(t.loc,"native atomic complex increment is not implemented");
    if (component->kind!=TY_FLOAT||(component->bits!=32&&component->bits!=64&&component->bits!=80))
    fe_error(t.loc,"native complex increment component width is not implemented");
    complex_incdec_extension(p,t.loc);
  } else if (!arith(e->type)&&!step_pointer(p,e->type))fe_error(t.loc,"invalid increment operand");
  if (ptr(e->type)&&e->type->base->kind==TY_VOID)
  p_pedantic(p,t.loc,"arithmetic on a void pointer is a GNU extension");
  return mk(fe_eq(t,"++")?(pre?X_PREINC:X_POSTINC):(pre?X_PREDEC:X_POSTDEC),e->type,t.loc,e,NULL);
}
static Expr *parameter_arg(Parser *p,Expr *x,const Var *param,Expr *callee,unsigned n) {
  Type *t = param->type;
  if (!t->transparent_union) {
    const char *name = callee->kind == X_VAR ? callee->var->name : NULL;
    char context[256];
    if (name)snprintf(context,sizeof context,"passing argument %u of '%s'",n,name);
    else snprintf(context,sizeof context,"passing argument %u",n);
    Type *src = x->type;
    if (t->kind==TY_NULLPTR&&!nullvalue(x)) {
      fe_semantic_error(x->loc,"incompatible type for %s",context);
      const char *actual = src->kind == TY_FLOAT ? (src->bits == 32
          ? "float" : src->bits == 64
          && !src->rank ? "double" : "long double") :
      fe_is_integer(src) ? (src->bits == 32
                            && !src->uns ? "int" : "integer type") :
      ptr(src) ? "pointer type" : "non-null-pointer type";
      fe_note(param->loc,"expected 'nullptr_t' but argument is of type '%s'",actual);
      return p_convert(x,t);
    }
    if (ptr(t)&&ptr(src)&&t->base->kind==TY_ARRAY&&src->base->kind==TY_ARRAY&&
           !array_assignable(t->base,src->base)) {
      fe_semantic_error(x->loc,"%s from incompatible pointer type",context);
      return p_convert(x,t);
    }
    return assign_context(p,x,t,context);
  }
  Field *first = t->fields, *pointer = NULL, *fallback = NULL;
  if (compatible(t,x->type)) {
    Expr *field = mk(X_FIELD,first->type,x->loc,x,NULL);
    field->field = first;
    return field;
  }
  for (Field *f=first;f;f=f->next) {
    Type *m = f->type, *s = x->type;
    if (compatible(m,s)) {
      if (f==first||m->kind!=TY_FLOAT)return p_convert(x,first->type);
      /* The caller passes the union object's representation using the
               first member's ABI. A numeric float-to-int conversion would
               lose the sign bit of -0.0, for example. Construct the selected
               member once, then read the first member for the ABI transfer. */
      Expr *init = mk(X_INIT_LIST,t,x->loc,p_convert(x,m),NULL);
      init->field = f;
      init->non_lvalue_initializer = true;
      Expr *repr = mk(X_FIELD,first->type,x->loc,init,NULL);
      repr->field = first;
      return repr;
    }
    if (!ptr(m))continue;
    if (!pointer)pointer = f;
    if (ptr(s)&&!(qual(s->base)&~qual(m->base))) {
      if (compatible(m->base,s->base))return p_convert(x,first->type);
      if ((m->base->kind==TY_VOID&&s->base->kind!=TY_FN)||
               (s->base->kind==TY_VOID&&m->base->kind!=TY_FN))fallback = f;
    }
  }
  if (fallback||(pointer&&nullvalue(x)))return p_convert(x,first->type);
  fe_error(x->loc,"argument does not match a transparent_union member");
}
/* Rewrite printf("...%r...", ...) by spelling each posit conversion as %s
   and wrapping its argument in the runtime decimal-text helper. The C
   library keeps ownership of every ordinary directive; only the Posit
   conversion needs AIRcc's runtime. */
static Expr *posit_printf_args(Parser *p, Expr *raw) {
  if (!raw) return NULL;
  const Expr *literal = raw;
  /* Arguments are value-converted, so a string literal normally arrives
       as an array-to-pointer cast around the X_STRING node. */
  if (literal->kind == X_CAST && !literal->of_type && literal->a &&
        literal->a->kind == X_STRING)
  literal = literal->a;
  if (literal->kind != X_STRING || !literal->str_bytes) return NULL;
  const char *text = literal->str_bytes;
  size_t len = literal->len;
  if (len < 2 || text[len - 1] != '\0') return NULL;
  enum { POSIT_PRINTF_MAX_ARGS = 64 };
  unsigned char conversion[POSIT_PRINTF_MAX_ARGS] = {0};
  size_t arg = 0;
  bool any = false;
  for (size_t i = 0; text[i];) {
    if (text[i] != '%') {
      ++i;
      continue;
    }
    if (text[i + 1] == '%') {
      i += 2;
      continue;
    }
    size_t j = i + 1;
    while (text[j] && strchr("-+ #0'", text[j])) ++j;
    bool width_star = false, precision_star = false;
    if (text[j] == '*') {
      width_star = true;
      ++j;
    }
    else while (text[j] >= '0' && text[j] <= '9') ++j;
    if (text[j] == '.') {
      ++j;
      if (text[j] == '*') {
        precision_star = true;
        ++j;
      }
      else while (text[j] >= '0' && text[j] <= '9') ++j;
    }
    while (text[j] && strchr("hljztL", text[j])) ++j;
    char conv = text[j];
    if (!conv) break;
    size_t value = arg +(width_star ? 1 : 0) +(precision_star ? 1 : 0);
    arg = value + 1;
    if (conv == 'r' || conv == 'R') {
      if (width_star || precision_star || value >= POSIT_PRINTF_MAX_ARGS) return NULL;
      conversion[value] = (unsigned char)conv;
      any = true;
    }
    i = j + 1;
  }
  if (!any) return NULL;

  char *rewritten = fe_ast_alloc(len);
  memcpy(rewritten, text, len);
  for (size_t i = 0; rewritten[i];) {
    if (rewritten[i] != '%') {
      ++i;
      continue;
    }
    if (rewritten[i + 1] == '%') {
      i += 2;
      continue;
    }
    size_t j = i + 1;
    while (rewritten[j] && strchr("-+ #0'", rewritten[j])) ++j;
    if (rewritten[j] == '*') ++j;
    else while (rewritten[j] >= '0' && rewritten[j] <= '9') ++j;
    if (rewritten[j] == '.') {
      ++j;
      if (rewritten[j] == '*') ++j;
      else while (rewritten[j] >= '0' && rewritten[j] <= '9') ++j;
    }
    while (rewritten[j] && strchr("hljztL", rewritten[j])) ++j;
    if (rewritten[j] == 'r' || rewritten[j] == 'R') rewritten[j] = 's';
    i = j + 1;
  }
  Expr *format = mk(X_STRING, literal->type, literal->loc, NULL, NULL);
  format->str_bytes = rewritten;
  format->len = len;

  Type *string_type = fe_ptr(fe_char(p->options && p->options->plain_char_unsigned));
  Expr *head = NULL, **tail = &head;
  size_t index = 0;
  for (Expr *x = raw; x; ++index) {
    Expr *next = x->next;
    Expr *y = x;
    if (index == 0) {
      if (raw->kind == X_CAST && raw->a == literal) {
        raw->a = format;
        y = raw;
      }
      else y = format;
    }
    else if (conversion[index - 1]) {
      if (x->type->kind != TY_POSIT ||
                (conversion[index - 1] == 'r') != (x->type->bits == 32))
      return NULL;
      x->next = NULL;
      y = mk(X_POSIT_STRING, string_type, x->loc, x, NULL);
      y->posit_op = conversion[index - 1] == 'R';
    }
    y->next = NULL;
    *tail = y;
    tail = &y->next;
    x = next;
  }
  return head;
}

static Expr *postfix(Parser *p,Expr *a) {
  for (;;) {
    Tok t = p_peek(p);
    /* Includes <: as an alternate spelling for [. */
    switch (t.text?t.text[0]:0) {
      case '(' : case '[' : case '<' : case '.' : case '-' : case '+' : break;
      default : return a;
    }
    if (p_accept(p,"(")) {
      bool nested = p_nested_designator(a);
      bool posit_direct = a->kind == X_VAR && a->var->kind == V_FUNCTION
          && fe_posit_signature(a->type);
      Expr *fn = posit_direct ? p_convert(a,fe_ptr(a->type)) : nested ? decay(a) : p_value(a);
      Type *ft = fn->type;
      if (ptr(ft))ft = ft->base;
      if (ft->kind!=TY_FN)fe_error(t.loc,"called expression is not a function");
      if (nested&&p_is_vm(ft->base)&&p->function!=fe_var_lexical_owner(a->var))
      fe_error(t.loc,"variably modified nested function result requires its declaring function");
      Expr *raw = NULL, **raw_tail = &raw;
      unsigned raw_count = 0;
      if (!p_accept(p,")")) {
        do {
          Expr *x = p_value(p_assignment(p));
          x->next = NULL;
          *raw_tail = x;
          raw_tail = &x->next;
          ++raw_count;
        } while (p_accept(p,","));
        p_expect(p,")");
      }
      const char *callee = p->options && p->options->posit_types &&
      a->kind == X_VAR && a->var->kind == V_FUNCTION ? a->var->name : NULL;
      if (callee&&!strcmp(callee,"printf")) {
        Expr *rewritten = posit_printf_args(p,raw);
        if (rewritten)raw = rewritten;
      }
      unsigned posit_op = 0, posit_arity = 0;
      if (callee) {
        static const struct {
          const char *name;
          unsigned op, arity;
        } math[] = {
          {"fabs", 1, 1}, {"sqrt", 2, 1}, {"trunc", 3, 1}, {"floor", 4, 1},
          {"ceil", 5, 1}, {"round", 6, 1}, {"fma", 7, 3}
        };
        for (unsigned i=0;i<sizeof math/sizeof math[0];++i)
        if (!strcmp(callee,math[i].name)) {
          posit_op = math[i].op;
          posit_arity = math[i].arity;
        }
      }
      bool posit_math = posit_op && raw_count == posit_arity;
      Type *posit_type = NULL;
      for (Expr *x=raw;posit_math&&x;x=x->next) {
        if (x->type->kind!=TY_POSIT)posit_math = false;
        else if (!posit_type)posit_type = x->type;
        else if (posit_type->bits!=x->type->bits)posit_math = false;
      }
      if (posit_math) {
        Expr *x = raw, *y = x ? x->next : NULL, *z = y ? y->next : NULL;
        Expr *e = mk(X_POSIT_MATH,posit_type,t.loc,x,y);
        e->posit_op = (uint16_t)posit_op;
        if (z) {
          e->c = z;
          z->next = NULL;
        }
        else if (y)y->next = NULL;
        else x->next = NULL;
        a = e;
        fe_attr_call(p,e,fn);
        continue;
      }
      Var *param = ft->prototype ? ft->params : NULL;
      Expr *args = NULL, **tail = &args;
      unsigned arg_number = 1;
      for (Expr *x=raw;x;) {
        Expr *next = x->next;
        x->next = NULL;
        if (param) {
          x = parameter_arg(p,x,param,a,arg_number++);
          param = param->next;
        }
        else if (ft->prototype&&!ft->vararg)fe_error(t.loc,"too many function arguments");
        else {
          if (x->type->kind==TY_POSIT)fe_error(x->loc,"posit is not supported in variadic arguments");
          x = promote(x);
          x = p_convert(x,fe_default_arg_type(x->type));
        }
        *tail = x;
        tail = &x->next;
        x = next;
      }
      if (param)fe_error(t.loc,"too few function arguments");
      bool ordinary_alloca = p->options && p->options->gnu && p->options->hosted
          &&
      !p->options->no_builtin_alloca && a->kind == X_VAR &&
      a->var->kind == V_FUNCTION && !strcmp(a->var->name,"alloca") &&
      !ft->ms_abi && ft->prototype && !ft->vararg && ft->params
          && !ft->params->next &&
      compatible(ft->params->type,usize()) && compatible(ft->base,fe_ptr(fe_basic(TY_VOID,0)));
      a = mk(X_CALL,ft->base,t.loc,fn,args);
      a->ordinary_alloca = ordinary_alloca;
      fe_attr_call(p,a,fn);
    } else if (p_accept(p,"[")) {
      Expr *i = p_expr(p);
      p_expect(p,"]");
      if (a->type->kind==TY_VECTOR) {
        i = p_value(i);
        if (!fe_is_integer(i->type))fe_error(t.loc,"vector index must be an integer");
        a = mk(X_INDEX,member_qualified(a->type,a->type->base),t.loc,a,promote(i));
        continue;
      }
      bool a_reg = a->type->kind == TY_ARRAY && register_compound_object(a);
      bool i_reg = i->type->kind == TY_ARRAY && register_compound_object(i);
      /* C2Y permits direct indexing without an observable address
               conversion. The unchecked cast is just internal lowering;
               the selected subobject still belongs to register storage. */
      if ((a_reg!=i_reg) && (a_reg?fe_is_integer(i->type):fe_is_integer(a->type))) {
        if (!p->options||!p->options->c2y)
        p_pedantic(p,t.loc,"ISO C forbids subscripting 'register' array before C2Y");
        if (i_reg) {
          Expr *sw = a;
          a = i;
          i = sw;
        }
        a = p_convert(a,fe_ptr(a->type->base));
        i = p_value(i);
      } else {
        a = p_value(a);
        i = p_value(i);
      }
      if (!ptr(a->type)) {
        Expr *sw = a;
        a = i;
        i = sw;
      }
      if (!ptr(a->type)||!fe_is_integer(i->type)||(!a->type->base->size&&!p_is_vm(a->type->base)&&!gnu_empty_stride(p,a->type->base)))fe_error(t.loc,"invalid indexing operands");
      a = mk(X_INDEX,a->type->base,t.loc,a,promote(i));
      a->register_compound = a_reg || i_reg;
    } else if (fe_eq(t,".")||fe_eq(t,"->")) {
      p_next(p);
      if (fe_eq(t,"->")) {
        a = p_value(a);
        if (!ptr(a->type))fe_error(t.loc,"arrow requires pointer");
        a = mk(X_DEREF,a->type->base,t.loc,a,NULL);
      }
      Tok name = p_next(p);
      for (FieldPath *path=require_member(p,a->type,name);path;path=path->next) {
        Field *f = path->f;
        a = mk(X_FIELD,member_qualified(a->type,f->type),t.loc,a,NULL);
        a->field = f;
      }
    } else if (fe_eq(t,"++")||fe_eq(t,"--")) {
      p_next(p);
      a = incdec(p,a,t,false);
    }
    else break;
  }
  return a;
}
/* A parenthesized type can start either a compound literal expression or
   sizeof(type). Retain its specifiers until the following brace decides. */
static Type *compound_or_cast_type(Parser *p,unsigned *sc) {
  Type *base = p_typespec_literal(p,sc);
  const char *name = NULL;
  Type *t = p_declarator(p,base,&name,true);
  if (name)fe_error(p_peek(p).loc,"unexpected name in cast type");
  p_expect(p,")");
  return t;
}
/* A pointer to a VLA is variably modified but is not itself a VLA. */
static bool init_vla(Type *t) {
  for (;t&&t->kind==TY_ARRAY;t=t->base)if (fe_type_vla_count(t))return true;
  return false;
}
static bool empty_braces(Parser *p) {
  return fe_eq(p_peek(p),"{") && p->pos+1 < p->len && fe_eq(p->toks[p->pos+1],"}");
}
/* Recover through the complete initializer after a constraint violation.
   No invalid VLA element count should reach the fixed-size designator code. */
static void discard_initializer(Parser *p) {
  if (!p_accept(p,"{")) {
    (void)p_assignment(p);
    return;
  }
  unsigned depth = 1;
  while (depth) {
    Tok t = p_next(p);
    if (t.kind==T_EOF)fe_error(t.loc,"unterminated array initializer");
    if (fe_eq(t,"{"))++depth;
    else if (fe_eq(t,"}"))--depth;
  }
}
static Expr *compound_literal(Parser *p,Type *t,unsigned sc,bool unevaluated) {
  SrcLoc at = p_peek(p).loc;
  if (t->kind==TY_POSIT&&(p_file_scope(p)||(sc&(SC_STATIC|SC_TLS|SC_CONSTEXPR))))
  fe_error(at,"posit objects require non-atomic automatic storage in this experiment");
  if (sc) {
    if (!p->options||!p->options->c23)
    p_pedantic(p,at,"ISO C forbids storage class specifiers in compound literals before C23");
    p_c11_compat(p,at,"ISO C forbids storage class specifiers in compound literals before C23");
  }
  unsigned allowed = SC_STATIC | SC_TLS | SC_CONSTEXPR | SC_REGISTER;
  if (sc&~allowed) {
    fe_semantic_error(at,"expected a compound-literal type name without this storage class");
    sc &= allowed;
  }
  if (sc&SC_CONSTEXPR)sc &= ~SC_TLS; /* Already diagnosed conflicting storage. */
  if ((sc&SC_REGISTER)&&(sc&SC_STATIC)) {
    fe_semantic_error(at,"multiple storage classes in declaration specifiers");
    sc &= ~SC_REGISTER;
  } else if ((sc&SC_REGISTER)&&(sc&SC_TLS)) {
    fe_semantic_error(at,"'thread_local' used with 'register'");
    sc &= ~SC_TLS;
  }
  if ((sc&SC_REGISTER)&&p_file_scope(p)) {
    fe_semantic_error(at,"file-scope compound literal specifies 'register'");
    sc &= ~SC_REGISTER;
  }
  if ((sc&SC_TLS)&&!(sc&SC_STATIC)&&!p_file_scope(p)) {
    fe_semantic_error(at,"compound literal implicitly auto and declared 'thread_local'");
    sc &= ~SC_TLS;
  }
  if (t->kind==TY_ARRAY&&t->incomplete&&empty_braces(p)&&
       p->options&&p->options->c23&&!p->extension_expression) {
    if (p->options->pedantic_errors)
    fe_semantic_error(at,"array of unknown size with empty initializer [-Wpedantic]");
    else p_pedantic(p,at,"array of unknown size with empty initializer");
  }
  if (init_vla(t)) {
    /* There is no variable-size storage for a compound literal in AIR.
           Reject rather than materializing an undersized temporary. */
    fe_semantic_error(at,"compound literal has variable size");
    discard_initializer(p);
    return postfix(p,zero(t,at));
  }
  if (t->address_space)fe_error(at,"address-space-qualified compound literal storage is unsupported");
  bool exact = (sc&SC_CONSTEXPR) != 0;
  if (exact) {
    p_constexpr_qualifiers(t,at);
    if (p_is_vm(t))fe_semantic_error(at,"'constexpr' object has variably modified type");
    t = fe_constexpr_object_type(t);
    ++p->constexpr_initializer_depth;
  }
  bool static_duration = p_file_scope(p) || (sc&(SC_STATIC | SC_TLS));
  bool old_no_emit = p->no_emit_static_compound;
  p->no_emit_static_compound |= unevaluated;
  Expr *init = initializer(p,t,false,exact,static_duration,true);
  p->no_emit_static_compound = old_no_emit;
  if (exact) {
    --p->constexpr_initializer_depth;
    p_check_constexpr(p,init);
  }
  if (t->kind==TY_ARRAY&&t->incomplete)t = init->type;
  /* Unevaluated affects runtime materialization, not the constraints
       attached to the literal's declared storage duration. */
  if (static_duration&&!exact&&!fe_check_compound_image(t,init))
  return postfix(p,mk(X_INVALID_LITERAL,t,at,NULL,NULL));
  if (static_duration)p_record_inline_storage(p,t,at,NULL);
  if (!unevaluated&&static_duration) {
    static unsigned serial;
    char tmp[64];
    snprintf(tmp,sizeof(tmp),".c23.compound.%u",serial++);
    Var *v = fe_ast_alloc(sizeof(*v));
    *v = (Var){
      .kind = V_OBJECT, .name = fe_copy(tmp,strlen(tmp)),
      .type = t, .loc = at, .defined = true, .internal = true,
      .tls = !!(sc&SC_TLS),
      .is_constexpr = exact, .initializer = init, .next = p->globals
    };
    /* A nested literal can be referenced by an unevaluated static
           initializer's constant address without emitting its storage. */
    if (!old_no_emit)p->globals = v;
    Expr *ref = mk(X_VAR,t,at,NULL,NULL);
    ref->var = v;
    return postfix(p,ref);
  }
  if (init->kind!=X_INIT_LIST)init = mk(X_INIT_LIST,t,at,init,NULL);
  /* A fixed-size pointer compound literal can still have a variable
       array bound in its type. Associate that effect with the literal,
       so a fixed-size sizeof may discard it without evaluating it. */
  if (p_is_vm(t))init->of_type = t;
  init->constexpr_literal = exact;
  init->register_compound = !!(sc&SC_REGISTER);
  return postfix(p,init);
}
/* Countof and incomplete-array alignof have the same diagnostic policy.
 * Keep the compatibility warning distinct from the pre-C2y extension error. */
static void size_query_c2y(Parser *p,SrcLoc at,const char *legacy,const char *compat) {
  const FeOptions *o = p->options;
  if (!o||p->extension_expression)return;
  if (!o->c2y&&o->pedantic_errors)fe_semantic_error(at,"%s",legacy);
  else if (o->warn_c23_c2y>0)fe_warn(at,"%s [-Wc23-c2y-compat]",compat);
  else if (!o->c2y&&o->warn_pedantic)fe_warn(at,"%s [-Wpedantic]",legacy);
}
static Expr *unary_inner(Parser *p) {
  Tok t = p_peek(p);
  /* Most operands are primaries. Only these first bytes can introduce
       unary operators (including named GNU extensions). */
  switch (t.text?t.text[0]:0) {
    case '_' : case 'a' : case 's' : case '+' : case '-' : case '~' :
    case '!' : case '&' : case '*' : break;
    default : return postfix(p,primary(p));
  }
  if (fe_eq(t,"__real")||fe_eq(t,"__real__")||fe_eq(t,"__imag")||fe_eq(t,"__imag__")) {
    p_next(p);
    Expr *z = cast(p);
    if (z->type->kind!=TY_COMPLEX)fe_error(t.loc,"complex component selection requires a complex operand");
    return complex_projection(z,fe_eq(t,"__imag")||fe_eq(t,"__imag__"),t.loc);
  }
  if (p_accept(p,"&&")) {
    if (!p->options||!p->function)fe_error(t.loc,"label address requires function scope");
    p_pedantic(p,t.loc,"taking the address of a label is non-standard");
    Tok label = p_next(p);
    if (label.kind!=T_IDENT)fe_error(label.loc,"expected label name");
    Expr *e = mk(X_LABEL_ADDR,fe_ptr(fe_basic(TY_VOID,0)),t.loc,NULL,NULL);
    e->label_name = p_use_label(p,label);
    e->var = p->function;
    return e;
  }
  if (fe_eq(t,"++")||fe_eq(t,"--")) {
    p_next(p);
    size_t start = p->pos;
    if (p_accept(p,"(")&&p_is_type(p)) {
      /* A compound literal is a postfix expression and can appear
               here. A cast alone cannot serve as the unary operand. */
      unsigned sc = 0;
      Type *type = compound_or_cast_type(p,&sc);
      if (!fe_eq(p_peek(p),"{"))
      fe_error(t.loc,"prefix '%s' requires a modifiable lvalue, not a cast",t.text);
      return incdec(p,compound_literal(p,type,sc,false),t,true);
    }
    p->pos = start;
    return incdec(p,unary(p),t,true);
  }
  bool countof = fe_eq(t,"_Countof");
  if (countof||fe_eq(t,"sizeof")||fe_eq(t,"_Alignof")||fe_eq(t,"alignof")||fe_eq(t,"__alignof__")||fe_eq(t,"__alignof")) {
    p_next(p);
    Type *ty = NULL;
    Expr *operand = NULL;
    if (p_accept(p,"(")) {
      if (p_is_type(p)) {
        unsigned sc = 0;
        ty = compound_or_cast_type(p,&sc);
        if (fe_eq(p_peek(p),"{"))operand = compound_literal(p,ty,sc,true);
        else if (sc)fe_semantic_error(t.loc,"storage class specifier in '%s' (storage class not allowed in type name)",t.text);
      } else p->pos--;
    }
    if (!ty)operand = unary(p);
    if (operand)ty = operand->type;
    if (countof) {
      size_query_c2y(p,t.loc,"'_Countof' is a C2y extension",
          "'_Countof' is incompatible with C standards before C2y");
      if (ty->kind!=TY_ARRAY||ty->incomplete) {
        fe_semantic_error(t.loc,ty->incomplete?"invalid application of '_Countof' to an incomplete type":
                                       "'_Countof' requires an argument of array type");
        return integer(t.loc,usize(),0);
      }
      /* Only the outside dimension controls evaluation. In
               particular int[5][n++] has a constant count of five. */
      if (!fe_vla_dimension(ty))return integer(t.loc,usize(),ty->count);
      Expr *e = mk(X_VLA_COUNT,usize(),t.loc,operand,NULL);
      e->of_type = ty;
      return e;
    }
    bool size = fe_eq(t,"sizeof");
    if (operand&&fe_expr_field(operand)&&fe_expr_field(operand)->bit_width)
    fe_error(t.loc,"size or alignment of bit-field");
    if (!size&&operand) {
      bool gnu_operator = fe_eq(t,"__alignof__") || fe_eq(t,"__alignof");
      if (!gnu_operator)p_pedantic(p,t.loc,"ISO C does not allow alignof(expression)");
      /* GNU alignment queries inspect the declaration, not just its type.
               A named function has its own link alignment, not an aligned
               function type; an incomplete array still has element alignment. */
      bool named_function = gnu_operator && ty->kind == TY_FN
          && operand->kind == X_VAR &&
      operand->var->kind == V_FUNCTION;
      if (named_function||ty->kind==TY_ARRAY||(!ty->incomplete&&ty->kind!=TY_VOID&&ty->kind!=TY_FN)) {
        unsigned alignment = gnu_operator ? fe_vector_preferred_alignment(ty) : ty->align;
        if (fe_expr_field(operand)&&fe_field_alignment(fe_expr_field(operand)))alignment =
            fe_field_alignment(fe_expr_field(operand));
        else if (operand->kind==X_VAR&&fe_var_link_alignment(operand->var)>alignment)
        alignment = fe_var_link_alignment(operand->var);
        return integer(t.loc,usize(),alignment);
      }
    }
    /* GNU C assigns a byte stride to arithmetic on void and function
           pointers. Its sizeof extension makes that unit size observable. */
    if ((ty->kind==TY_FN||ty->kind==TY_VOID)&&p->options&&p->options->gnu) {
      p_pedantic(p,t.loc,size?(ty->kind==TY_VOID?"invalid application of 'sizeof' to a void type":"invalid application of 'sizeof' to a function type"):
                         (ty->kind==TY_VOID?"invalid application of 'alignof' to a void type":"invalid application of 'alignof' to a function type"));
      return integer(t.loc,usize(),size?1:ty->align);
    }
    if (!size&&ty->incomplete&&ty->kind==TY_ARRAY) {
      /* N3273 permits this alignment query only: the missing outer
               bound does not change alignment of the complete element type. */
      size_query_c2y(p,t.loc,"'alignof' on an incomplete array type is a C2y extension",
          "'alignof' on an incomplete array type is incompatible with C standards before C2y");
      return integer(t.loc,usize(),ty->align);
    }
    if (!size&&(ty->incomplete||ty->kind==TY_FN||ty->kind==TY_VOID)) {
      fe_semantic_error(t.loc,"invalid application of 'alignof' to %s",
                ty->kind==TY_VOID?"void type":ty->kind==TY_FN?"function type":"incomplete type");
      return integer(t.loc,usize(),1);
    }
    if (ty->incomplete||ty->kind==TY_FN||ty->kind==TY_VOID)fe_error(t.loc,"size or alignment of incomplete/non-object type");
    if (!size)return integer(t.loc,usize(),(fe_eq(t,"__alignof__")||fe_eq(t,"__alignof"))?
            fe_vector_preferred_alignment(ty):ty->align);
    Expr *e = p_size_expr(ty,t.loc);
    /* Only a VLA sizeof expression computes its operand's location.
           The fixed-size case and a type-name operand do not do so. */
    if (e->kind==X_VLA_SIZE)e->a = operand;
    return e;
  }
  if (fe_eq(t,"+")||fe_eq(t,"-")||fe_eq(t,"~")||fe_eq(t,"!")||fe_eq(t,"&")||fe_eq(t,"*")) {
    p_next(p);
    Expr *a = cast(p);
    if (fe_eq(t,"&")) {
      if (a->type->kind==TY_POSIT||fe_posit_signature(a->type))
      fe_error(t.loc,"address-taking of posit objects and functions is not supported");
      if (p_nested_designator(a))fe_error(t.loc,"nested function '%s' can only be called directly",a->var->name);
      if (vector_lane(a))fe_error(t.loc,"cannot take address of vector element");
      if (register_compound_object(a)) {
        fe_semantic_error(t.loc,"address of register compound literal requested");
        return p_convert(integer(t.loc,sint(),0),fe_ptr(a->type));
      }
      if (fe_expr_field(a)&&fe_expr_field(a)->bit_width) {
        fe_semantic_error(t.loc,"cannot take address of bit-field");
        return p_convert(integer(t.loc,sint(),0),fe_ptr(a->type));
      }
      if ((!lv(a)&&a->type->kind!=TY_FN)||
               (a->kind==X_VAR&&fe_var_register_name(a->var)))fe_error(t.loc,"not addressable");
      return mk(X_ADDR,fe_ptr(a->type),t.loc,a,NULL);
    }
    a = p_value(a);
    if (fe_eq(t,"*")) {
      if (!ptr(a->type))fe_error(t.loc,"dereference requires pointer");
      return mk(X_DEREF,a->type->base,t.loc,a,NULL);
    }
    if (fe_eq(t,"!")) {
      if (!fe_has_truth(a->type))fe_error(t.loc,"logical not requires scalar");
      return mk(X_NOT,sint(),t.loc,a,NULL);
    }
    if (a->type->kind==TY_POSIT) {
      if (fe_eq(t,"~"))fe_error(t.loc,"invalid unary operand");
      Type *type = fe_basic(TY_POSIT,a->type->bits);
      /* Unary + is an unqualified rvalue identity, not an lvalue
               or promotion. Keep the operand's actual qualified load. */
      if (fe_eq(t,"+"))return mk(X_CAST,type,t.loc,a,NULL);
      return mk(X_POSIT_NEG,type,t.loc,a,NULL);
    }
    if (a->type->kind==TY_NULLPTR) {
      fe_semantic_error(t.loc,"wrong type argument to unary %s",fe_eq(t,"+")?"plus":fe_eq(t,"-")?"minus":"complement");
      return integer(t.loc,sint(),0);
    }
    if (!arith(a->type)||(fe_eq(t,"~")&&!fe_is_integer(a->type)))fe_error(t.loc,"invalid unary operand");
    a = promote(a);
    if (fe_eq(t,"+")) {
      /* Unary + performs value conversion even when the arithmetic
               value does not change; it never preserves an lvalue. */
      Type *type = a->type;
      if (qual(type)) {
        type = fe_ast_alloc(sizeof(*type));
        *type = *a->type;
        type->is_const = type->is_volatile = type->is_atomic =
            type->is_restrict = false;
      }
      return mk(X_CAST,type,t.loc,a,NULL);
    }
    return mk(fe_eq(t,"-")?X_NEG:X_BNOT,a->type,t.loc,a,NULL);
  }
  return postfix(p,primary(p));
}
static Expr *unary(Parser *p) {
  expr_depth_enter(p);
  Expr *e = unary_inner(p);
  expr_depth_leave(p);
  return e;
}
static Expr *cast_inner(Parser *p) {
  if (p_accept(p,"__extension__")) {
    bool prev = p->extension_expression;
    p->extension_expression = true;
    Expr *e = cast(p);
    p->extension_expression = prev;
    return e;
  }
  if (p_accept(p,"(")) {
    if (p_is_type(p)) {
      unsigned sc = 0;
      Type *t = compound_or_cast_type(p,&sc);
      if (fe_eq(p_peek(p),"{"))return compound_literal(p,t,sc,false);
      if (sc)fe_semantic_error(p_peek(p).loc,"storage class specifier in cast");
      Expr *a = p_value(cast(p));
      if (t->kind==TY_VECTOR&&a->type->kind==TY_VECTOR&&t->size==a->type->size)
      return mk(X_CAST,t,a->loc,a,NULL); /* representation, not lane conversion */
      if (t->kind==TY_COMPLEX&&arith(a->type))return complex_from_real(a,t);
      if (t->kind==TY_COMPLEX&&a->type->kind==TY_COMPLEX)return complex_convert(a,t);
      if (fe_is_bool(t)&&a->type->kind==TY_COMPLEX)return p_convert(a,t);
      if (arith(t)&&a->type->kind==TY_COMPLEX) {
        if (a->type->is_atomic)fe_error(a->loc,"native atomic complex projection is not implemented");
        /* Value conversion selects the real component, not complex truth.
               Keep the original object's cv access and evaluate a only once. */
        return mk(X_CAST,t,a->loc,complex_projection(a,false,a->loc),NULL);
      }
      if (aggregate(t)&&!t->incomplete&&p->options&&p->options->gnu) {
        if (compatible(t,a->type)) {
          p_pedantic(p,a->loc,"ISO C forbids casts to the same aggregate type");
          return mk(X_CAST,t,a->loc,a,NULL);
        }
        if (t->kind==TY_UNION) {
          for (Field *f=t->fields;f;f=f->next)if (f->name&&compatible(f->type,a->type)) {
            p_pedantic(p,a->loc,"ISO C forbids casts to union type");
            Expr *init = mk(X_INIT_LIST,t,a->loc,p_convert(a,f->type),NULL);
            init->field = f;
            init->non_lvalue_initializer = true;
            return init;
          }
          fe_error(a->loc,"cast to union type from type not present in union");
        }
      }
      if ((t->kind==TY_NULLPTR&&!nullvalue(a))||
           (a->type->kind==TY_NULLPTR&&t->kind!=TY_NULLPTR&&t->kind!=TY_VOID&&!ptr(t)&&!fe_is_bool(t))) {
        fe_semantic_error(a->loc,"invalid conversion involving nullptr_t");
        return p_convert(a,t);
      }
      if (t->kind==TY_POSIT||a->type->kind==TY_POSIT) {
        bool ok = t->kind == TY_VOID
            || (t->kind == TY_POSIT && (a->type->kind == TY_POSIT || arith(a->type)))
            ||
        (a->type->kind == TY_POSIT && (fe_is_integer(t)
            || t->kind == TY_FLOAT));
        if (!ok)
        fe_error(a->loc,"invalid posit cast");
      } else if (t->kind!=TY_VOID&&(!direct_cast_scalar(t)||!direct_cast_scalar(a->type)))
      fe_error(a->loc,"invalid cast");
      /* Even a same-type cast is an rvalue, not the original object or
           a bit-field subject to the field's narrow integer promotion. */
      Expr *e = mk(X_CAST,t,a->loc,a,NULL);
      if (p_is_vm(t))e->of_type = t;
      return e;
    }
    p->pos--;
  }
  return unary(p);
}
static Expr *cast(Parser *p) {
  expr_depth_enter(p);
  Expr *e = cast_inner(p);
  expr_depth_leave(p);
  return e;
}
/* Index the operator family by the first byte. A zero precedence rejects
   delimiters, ++/-- and other punctuation without a spelling search. */
typedef struct {
  unsigned char k, prec;
  bool assignable;
} Operator;
static const struct {
  Operator single, doubled, equal;
} ops[128] = {
  ['|'] = {
    .single = {X_OR, 3, true}, .doubled = {X_LOR, 1, false}
  },
  ['&'] = {
    .single = {X_AND, 5, true}, .doubled = {X_LAND, 2, false}
  },
  ['^'] = {.single = {X_XOR, 4, true}},
  ['='] = {.equal = {X_EQ, 6, false}}, ['!'] = {.equal = {X_NE, 6, false}},
  ['<'] = {
    .single = {X_LT, 7, false}, .doubled = {X_SHL, 8, true}, .equal = {X_LE, 7,
      false}
  },
  ['>'] = {
    .single = {X_GT, 7, false}, .doubled = {X_SHR, 8, true}, .equal = {X_GE, 7,
      false}
  },
  ['+'] = {.single = {X_ADD, 9, true}}, ['-'] = {.single = {X_SUB, 9, true}},
  ['*'] = {.single = {X_MUL, 10, true}}, ['/'] = {.single = {X_DIV, 10, true}},
  ['%'] = {.single = {X_MOD, 10, true}}
};
static const Operator *operator_for(const Tok *t,bool compound) {
  if (t->kind!=T_PUNCT)return NULL;
  const unsigned char *s = (const unsigned char *)t->text;
  unsigned c = *s++;
  if (!c||c>=sizeof ops/sizeof *ops)return NULL;
  const Operator *op = &ops[c].single;
  if (*s=='='&&!compound) {
    op = &ops[c].equal;
    s++;
  }
  else if (*s==c) {
    op = &ops[c].doubled;
    s++;
  }
  if (!op->prec)return NULL;
  if (compound && (!op->assignable || *s++!='='))return NULL;
  return *s ? NULL : op;
}
static Expr *binary(Parser *p,ExprKind k,SrcLoc at,Expr *a,Expr *b) {
  a = p_value(a);
  b = p_value(b);
  Type *l = a->type, *r = b->type;
  if (l->kind==TY_POSIT||r->kind==TY_POSIT) {
    if (k==X_EQ||k==X_NE||k==X_LT||k==X_LE||k==X_GT||k==X_GE) {
      if (l->kind!=TY_POSIT||r->kind!=TY_POSIT||l->bits!=r->bits)
      fe_error(at,"posit comparison requires two operands of the same posit type");
      Expr *e = mk(X_POSIT_CMP,sint(),at,a,b);
      e->integer = k;
      return e;
    }
    if (k!=X_ADD&&k!=X_SUB&&k!=X_MUL&&k!=X_DIV)
    fe_error(at,"unsupported posit operator; only +, -, *, /, and comparisons are implemented");
    if (l->kind!=TY_POSIT||r->kind!=TY_POSIT||l->bits!=r->bits)
    fe_error(at,"posit arithmetic requires two operands of the same posit type");
    /* Neither the ordinary arithmetic conversions nor integer folding
           may observe the opaque representation. */
    Expr *e = mk(X_POSIT_ARITH,fe_basic(TY_POSIT,l->bits),at,a,b);
    e->integer = k;
    return e;
  }
  if (l->kind==TY_VECTOR||r->kind==TY_VECTOR) {
    if (integer_vector128(l)&&integer_vector128(r)&&compatible(l,r)&&
           (k==X_AND||k==X_OR||k==X_XOR)) {
      /* Bitwise operations are lane-independent but keep the original
               GNU integer vector type, unlike compare results. */
      Type *type = fe_ast_alloc(sizeof(*type));
      *type = *l;
      type->is_const = type->is_volatile = type->is_atomic = type->is_restrict =
          false;
      Expr *e = mk(X_VECTOR_BITWISE,type,at,a,b);
      e->integer = k == X_AND ? 0 : k == X_OR ? 1 : 2;
      return e;
    }
    if (integer_vector128(l)&&integer_vector128(r)&&compatible(l,r)&&l->base->bits<=32&&
           (k==X_EQ||(k==X_GE&&!l->base->uns))) {
      Expr *e = mk(X_VECTOR_CMP,vector_mask_type(l),at,a,b);
      unsigned width = l->base->bits;
      e->integer = (width == 8 ? 0 : width == 16 ? 1 : 2)+(k == X_GE ? 3 : 0);
      return e;
    }
    fe_error(at,"unsupported native vector binary operation or lane type");
  }
  if (k==X_LAND||k==X_LOR) {
    if (!fe_has_truth(l)||!fe_has_truth(r))fe_error(at,"logical operator requires scalar operands");
    return mk(k,sint(),at,a,b);
  }
  if (l->kind==TY_COMPLEX||r->kind==TY_COMPLEX) {
    if (k!=X_EQ&&k!=X_NE&&k!=X_MUL)
    fe_error(at,"native complex arithmetic and ordered comparison are not implemented");
    if ((l->kind!=TY_COMPLEX&&!arith(l))||(r->kind!=TY_COMPLEX&&!arith(r)))
    fe_error(at,"complex operation requires arithmetic operands");
    if ((l->kind==TY_COMPLEX&&l->is_atomic)||(r->kind==TY_COMPLEX&&r->is_atomic))
    fe_error(at,"native atomic complex operation is not implemented");
    Type *result = sint();
    if (k==X_MUL) {
      result = fe_usual(l,r);
      /* A scalar operand's load qualifiers do not qualify the
               arithmetic result's real/imaginary component type. */
      Type *component = result->base;
      if (qual(component)) {
        Type *unqualified = fe_basic(TY_FLOAT,component->bits);
        unqualified->rank = component->rank;
        unqualified->float_family = component->float_family;
        result->base = unqualified;
      }
    }
    return mk(k,result,at,promote(a),promote(b));
  }
  bool eq = k == X_EQ || k == X_NE,
      cmp = eq || k == X_LT || k == X_GT || k == X_LE || k == X_GE;
  if (ptr(l)||ptr(r)||l->kind==TY_NULLPTR||r->kind==TY_NULLPTR) {
    if (k==X_ADD&&!ptr(l)&&ptr(r))return binary(p,k,at,b,a);
    if ((k==X_ADD||k==X_SUB)&&step_pointer(p,l)&&fe_is_integer(r)) {
      if (l->base->kind==TY_VOID)p_pedantic(p,at,"arithmetic on a void pointer is a GNU extension");
      return mk(k,l,at,a,promote(b));
    }
    bool both = ptr(l) && ptr(r);
    if (both&&pointer_space_conflict(l->base,r->base)&&!(eq&&(nullvalue(a)||nullvalue(b))))
    fe_error(at,"operation between pointers to disjoint address spaces requires an explicit cast");
    bool arrays = both && p->options && (p->options->c23 || p->options->gnu) &&
    l->base->kind == TY_ARRAY && r->base->kind == TY_ARRAY && array_assignable(l->base,r->base);
    if (arrays&&(cmp||k==X_SUB)&&array_cv(l->base)!=array_cv(r->base))
    p_c11_compat(p,at,"pointers to arrays with different qualifiers before C23");
    if (k==X_SUB&&step_pointer(p,l)&&ptr(r)&&(compatible(l->base,r->base)||arrays)) {
      if (l->base->kind==TY_VOID)p_pedantic(p,at,"arithmetic on a void pointer is a GNU extension");
      /* Subtraction counts elements; unlike p+i, no quotient exists at zero stride. */
      if (!l->base->size&&!p_is_vm(l->base)&&(aggregate(l->base)||l->base->kind==TY_ARRAY))
      fe_error(at,"subtraction of pointers to zero-sized objects");
      return mk(k,sword(),at,a,b);
    }
    if (cmp && ((ptr(l)&&ptr(r)&&(compatible(l->base,r->base)||arrays||(eq&&(l->base->kind==TY_VOID||r->base->kind==TY_VOID))))||(eq&&((nullvalue(a)&&nullvalue(b))||(ptr(l)&&nullvalue(b))||(ptr(r)&&nullvalue(a))))))
    {
      Type *address = ptr(l) ? l : ptr(r) ? r : fe_ptr(fe_basic(TY_VOID,0));
      return mk(k,sint(),at,p_convert(a,address),p_convert(b,address));
    }
    if (l->kind==TY_NULLPTR||r->kind==TY_NULLPTR) {
      fe_semantic_error(at,cmp&&!eq&&(ptr(l)||ptr(r))?
                "ordered comparison of a pointer with nullptr_t":"invalid operands involving nullptr_t");
      return integer(at,sint(),0);
    }
    fe_error(at,"invalid pointer operands");
  }
  if (!arith(l)||!arith(r))fe_error(at,"expected arithmetic operands");
  if (k==X_SHL||k==X_SHR||k==X_MOD||k==X_AND||k==X_XOR||k==X_OR) {
    if (!fe_is_integer(l)||!fe_is_integer(r))fe_error(at,"operator requires integer operands");
  }
  a = promote(a);
  b = promote(b);
  if (k==X_SHL||k==X_SHR) {
    Expr *shift = mk(k,a->type,at,a,b);
    /* GNU accepts wrapping signed left shifts as a constant-expression
           extension. Keep the decision on the AST for static initializers
           later folded without a Parser. Shift counts are still checked. */
    shift->integer = k == X_SHL && p->options && p->options->gnu
        && !p->options->pedantic_errors;
    return shift;
  }
  Type *common = fe_usual(a->type,b->type);
  return mk(k,cmp?sint():common,at,p_convert(a,common),p_convert(b,common));
}
/* The shared expression core owns the precedence-climbing control flow;
   this dialect supplies C operator classification and Expr construction. */
static const AirToken *c_expr_current(void *ctx) {
  Parser *p = ctx;
  const Tok *t = p_current(p);
  return t->kind == T_EOF ? NULL : t;
}
static void c_expr_advance(void *ctx,const AirToken *t) {
  (void)t;
  p_next((Parser *)ctx);
}
static int c_expr_prefix(void *ctx,const AirToken *t,AirExprOp *out) {
  (void)ctx;
  (void)t;
  (void)out;
  return 0;
}
static int c_expr_infix(void *ctx,const AirToken *t,AirExprOp *out) {
  (void)ctx;
  const Operator *op = operator_for(t,false);
  if (!op)return 0;
  *out = (AirExprOp){.prec = op->prec, .id = op->k};
  return 1;
}
static int c_expr_primary(void *ctx,AirExprId *out) {
  *out = (AirExprId)(intptr_t)cast((Parser *)ctx);
  return 1;
}
static int c_expr_prefix_apply(void *ctx,const AirExprOp *op,const AirToken *at,
                              AirExprId operand,AirExprId *out) {
  (void)ctx;
  (void)op;
  (void)at;
  (void)operand;
  (void)out;
  return 0;
}
static int c_expr_infix_apply(void *ctx,const AirExprOp *op,const AirToken *at,
                             AirExprId lhs,AirExprId rhs,AirExprId *out) {
  Parser *p = ctx;
  *out = (AirExprId)(intptr_t)binary(p,(ExprKind)op->id,at->loc,
                                    (Expr *)(intptr_t)lhs,(Expr *)(intptr_t)rhs);
  return 1;
}
static int c_expr_postfix_apply(void *ctx,const AirExprOp *op,const AirToken *at,
                               AirExprId operand,AirExprId *out) {
  (void)ctx;
  (void)op;
  (void)at;
  (void)operand;
  (void)out;
  return 0;
}
static Expr *binparse_inner(Parser *p,unsigned min) {
  AirExprDialect d = {
    .ctx = p, .current = c_expr_current, .advance = c_expr_advance,
    .prefix = c_expr_prefix, .infix = c_expr_infix
  };
  AirExprHooks h = {
    .primary = c_expr_primary, .prefix = c_expr_prefix_apply,
    .infix = c_expr_infix_apply, .postfix = c_expr_postfix_apply
  };
  AirExprId out = 0;
  if (!air_expr_parse(&d,&h,min,&out))fe_error(p_current(p)->loc,"invalid expression");
  return (Expr *)(intptr_t)out;
}
static Expr *binparse(Parser *p,unsigned min) {
  expr_depth_enter(p);
  Expr *e = binparse_inner(p,min);
  expr_depth_leave(p);
  return e;
}
/* Compatible C23 record declarations in distinct scopes can disagree on
   whether a member's pointed-to array has a known bound. Construct a
   composite for the conditional, without completing either source tag. */
typedef struct ConditionalPair ConditionalPair;
struct ConditionalPair {
  Type *left, *right, *result;
  const ConditionalPair *outer;
};
static Type *conditional_composite(Type *a,Type *b,const ConditionalPair *seen) {
  if (a==b||a->kind!=b->kind)return a;
  switch (a->kind) {
    case TY_ENUM : case TY_STRUCT : case TY_UNION : {
      if (a->incomplete||b->incomplete)return a->incomplete ? b : a;
      if (a->kind==TY_ENUM||fe_type_tag_identity(a)==fe_type_tag_identity(b))return a;
      /* Register the new record before walking its fields: a recursive
           pointer member needs to keep the completed composite as well. */
      for (const ConditionalPair *p=seen;p;p=p->outer)
      if (p->left==a&&p->right==b)return p->result;
      Type *r = fe_ast_alloc(sizeof(*r));
      *r = *a;
      ConditionalPair pair = {a, b, r, seen};
      r->field_index = NULL; /* The cloned fields below have new identities. */
      Field **tail = &r->fields;
      for (Field *x=a->fields,*y=b->fields;x&&y;x=x->next,y=y->next) {
        Field *f = fe_ast_alloc(sizeof(*f));
        *f = *x;
        f->next = NULL;
        /* GCC treats direct flexible and zero-length members as
               compatible, but preserves the left record's member bound. */
        if (x->type->kind!=TY_ARRAY||y->type->kind!=TY_ARRAY||
               x->type->incomplete==y->type->incomplete)
        f->type = conditional_composite(x->type,y->type,&pair);
        *tail = f;
        tail = &f->next;
      }
      return r;
    }
    case TY_PTR : case TY_ARRAY : case TY_FN : {
      Type *pick = a;
      if ((a->kind==TY_ARRAY&&a->incomplete&&!b->incomplete)||
           (a->kind==TY_FN&&!a->prototype&&b->prototype))pick = b;
      Type *base = conditional_composite(a->base,b->base,seen);
      Var *params = pick->params;
      if (a->kind==TY_FN&&a->prototype&&b->prototype&&a->params!=b->params) {
        Var **tail = &params;
        for (Var *x=a->params,*y=b->params;x&&y;x=x->next,y=y->next) {
          Type *t = conditional_composite(x->type,y->type,seen);
          if (t==x->type&&tail==&params)continue;
          if (tail==&params) {
            for (Var *old=a->params;old!=x;old=old->next) {
              Var *v = fe_ast_alloc(sizeof(*v));
              *v = *old;
              *tail = v;
              tail = &v->next;
            }
          }
          Var *v = fe_ast_alloc(sizeof(*v));
          *v = *x;
          v->type = t;
          *tail = v;
          tail = &v->next;
        }
      }
      if (base!=pick->base||params!=pick->params) {
        Type *r = fe_ast_alloc(sizeof(*r));
        *r = *pick;
        r->base = base;
        r->params = params;
        pick = r;
      }
      return a->kind == TY_FN ? fe_function_effects(pick,a->fn_effects|b->fn_effects) : pick;
    }
    default : return a;
  }
}
Type *fe_composite_types(Type *a,Type *b) {
  return conditional_composite(a,b,NULL);
}
/* Arrays carry their element qualification transparently, unlike an
   additional pointer level. Merge const/volatile through array dimensions
   where C23 (or legacy GNU C) permits array element qualification. */
static Type *conditional_pointee(Type *a,Type *b,bool array_quals) {
  Type *pick = a, *element = NULL;
  if (array_quals&&a->kind==TY_ARRAY&&b->kind==TY_ARRAY) {
    if (!a->incomplete&&!b->incomplete&&!fe_vla_dimension(a)&&!fe_vla_dimension(b)&&a->count!=b->count)
    return NULL;
    element = conditional_pointee(a->base,b->base,true);
    if (!element)return NULL;
    if (a->incomplete&&!b->incomplete)pick = b;
  } else if (a->kind==TY_VOID||b->kind==TY_VOID) {
    pick = b->kind == TY_VOID ? b : a;
    /* Ordinary void works as a common target for object pointers;
           atomic void is only compatible with another void target. */
    if (a->kind!=b->kind&&pick->is_atomic)return NULL;
  } else if (a->is_atomic==b->is_atomic&&compatible(a,b)) {
    pick = fe_composite_types(a,b);
  } else return NULL;
  unsigned q = qual(a) | qual(b);
  if (array_quals&&pick->kind==TY_VOID)q = target_qual(a,true) | target_qual(b,true);
  bool is_const = (q&1) != 0;
  /* Atomic qualification is not merged like const or volatile. Preserve
       it only when both compatible pointed-to types already have it. */
  bool is_atomic = a->is_atomic && b->is_atomic;
  bool is_volatile = (q&2) != 0;
  bool is_restrict = (q&8) != 0 && pick->kind == TY_PTR;
  if ((!element||element==pick->base)&&is_const==pick->is_const&&
       is_atomic==pick->is_atomic&&is_volatile==pick->is_volatile&&is_restrict==pick->is_restrict)return pick;
  Type *base = fe_ast_alloc(sizeof(*base));
  *base = *pick;
  if (element)base->base = element;
  base->is_const = is_const;
  base->is_atomic = is_atomic;
  base->is_volatile = is_volatile;
  base->is_restrict = is_restrict;
  return base;
}
static Expr *conditional_inner(Parser *p) {
  Expr *cond = binparse(p,1);
  if (!p_accept(p,"?"))return cond;
  cond = p_value(cond);
  if (!fe_has_truth(cond->type))fe_error(cond->loc,"condition must be scalar");
  bool omitted = fe_eq(p_peek(p),":");
  if (omitted && (!p->options || !p->options->gnu))
  fe_error(p_peek(p).loc,"empty true operand requires GNU conditional-expression syntax");
  if (omitted)p_pedantic(p,p_peek(p).loc,"ISO C forbids omitting the middle term of a '?:' expression");
  Expr *a = omitted ? cond : p_value(p_expr(p));
  p_expect(p,":");
  Expr *b = p_value(conditional(p));
  Type *t = NULL, *l = a->type, *r = b->type;
  if (arith(l)&&arith(r)) {
    a = promote(a);
    b = promote(b);
    t = fe_usual(a->type,b->type);
  }
  else if (ptr(l)&&nullvalue(b))t = l;
  else if (ptr(r)&&nullvalue(a))t = r;
  else if (ptr(l)&&ptr(r)) {
    if (pointer_space_conflict(l->base,r->base))
    fe_error(cond->loc,"conditional arms point to disjoint address spaces");
    bool array_quals = !p->options || p->options->gnu || p->options->c23;
    Type *base = conditional_pointee(l->base,r->base,array_quals);
    if (base) {
      Type *a = l->base, *b = r->base;
      if (array_quals&&base->kind==TY_VOID&&
                ((a->kind==TY_ARRAY&&(array_cv(a)&~qual(b)))||
                 (b->kind==TY_ARRAY&&(array_cv(b)&~qual(a)))))
      p_c11_compat(p,cond->loc,"pointer to array loses qualifier in conditional before C23");
      if (array_quals&&a->kind==TY_ARRAY&&b->kind==TY_ARRAY&&array_cv(a)!=array_cv(b))
      p_c11_compat(p,cond->loc,"pointers to arrays with different qualifiers before C23");
      t = fe_ptr(base);
    } else if (l->base->is_atomic||r->base->is_atomic||
                 (p->options&&p->options->c23&&(l->base->kind==TY_ARRAY||r->base->kind==TY_ARRAY||
                                              (aggregate(l->base)&&aggregate(r->base))))) {
      fe_semantic_error(cond->loc,"pointer type mismatch in conditional expression: incompatible conditional arms");
      t = fe_ptr(fe_basic(TY_VOID,0));
    }
  } else if (compatible(l,r))t = l;
  if (!t&&(l->kind==TY_NULLPTR||r->kind==TY_NULLPTR)) {
    fe_semantic_error(a->loc,"type mismatch in conditional expression involving nullptr_t");
    return integer(cond->loc,sint(),0);
  }
  if (!t)fe_error(a->loc,"incompatible conditional arms");
  Expr *e = mk(X_COND,t,cond->loc,cond,p_convert(a,t));
  e->c = p_convert(b,t);
  e->integer = omitted;
  return e;
}
static Expr *conditional(Parser *p) {
  expr_depth_enter(p);
  Expr *e = conditional_inner(p);
  expr_depth_leave(p);
  return e;
}
Expr *p_assignment(Parser *p) {
  Expr *a = conditional(p);
  const Operator *op = operator_for(p_current(p),true);
  if (!op&&!fe_eq(p_peek(p),"="))return a;
  modifiable(a);
  Tok t = p_next(p);
  Expr *b = p_assignment(p);
  Expr *e = mk(X_ASSIGN,a->type,t.loc,a,NULL);
  if (op) {
    Expr *converted = binary(p,op->k,t.loc,a,b);
    if (converted->type->kind==TY_COMPLEX&&a->type->is_atomic)
    fe_error(t.loc,"native atomic compound complex operation is not implemented");
    e->integer = op->k;
    e->b = converted->b;
    e->c = converted;
  }
  else {
    Type *dest = a->type;
    if (dest->kind==TY_ENUM&&!dest->uns&&dest->bits&&fe_is_integer(b->type)&&
           (!p->options||!p->options->no_warn_overflow)&&p_is_ice(b)) {
      FoldWord value = const_value(p,b), converted = truncate_to(value,dest);
      bool sign_changed = (converted >> 127) && b->type->uns;
      if (value!=converted||sign_changed)
      fe_warn(b->loc,"overflow in conversion from %u-bit integer to signed %u-bit enum [-Woverflow]",
                        b->type->bits,dest->bits);
    }
    e->b = assign_in(p,b,dest);
  }
  return e;
}
static Expr *nested_type_ref(Parser *p,Expr *e,bool pointer) {
  if (p_is_vm(e->type->base)&&p->function!=fe_var_lexical_owner(e->var))
  fe_error(e->loc,"variably modified nested function type requires its declaring function");
  ++p->nested_typeof_refs;
  return mk(X_NESTED_TYPE_REF,pointer?fe_ptr(e->type):e->type,e->loc,NULL,NULL);
}
Expr *p_expr(Parser *p) {
  Expr *a = p_assignment(p);
  while (p_accept(p,",")) {
    Expr *b = p_assignment(p);
    if (p->nested_typeof_depth&&p_nested_designator(b))b = nested_type_ref(p,b,true);
    else b = p_value(b);
    a = mk(X_COMMA,b->type,a->loc,p_value(a),b);
  }
  return a;
}
Expr *p_typeof_expression(Parser *p) {
  unsigned saved = p->nested_typeof_refs;
  ++p->nested_typeof_depth;
  Expr *e = p_expr(p);
  if (p_nested_designator(e))e = nested_type_ref(p,e,false);
  --p->nested_typeof_depth;
  unsigned count = p->nested_typeof_refs-saved;
  p->nested_typeof_refs = saved;
  if (count) {
    /* The eventual result only supplies a type. No operator, argument,
           initializer or discarded left arm may consume its address. */
    const Expr *result = e;
    while (result->kind==X_COMMA)result = result->b;
    if (count!=1||result->kind!=X_NESTED_TYPE_REF)
    fe_semantic_error(e->loc,"nested function in typeof may supply a type but not a function value");
  }
  return e;
}
#include "expr_constant.inc"
#include "expr_object_size.inc"
bool p_try_integer_truth(Expr *e,bool *out) {
  FoldWord value;
  if (!bos_integer(e,&value))return false;
  *out = value != 0;
  return true;
}
bool p_try_integer_words(Expr *e,uint64_t *lo,uint64_t *hi) {
  FoldWord value;
  if (!bos_integer(e,&value))return false;
  *lo = (uint64_t)value;
  *hi = (uint64_t)(value >> 64);
  return true;
}
#include "expr_initializer.inc"
