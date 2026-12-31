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
static void expr_depth_leave(Parser *p) { --p->expression_depth; }

/* Work with compilers that support the __int128 type specifier but do not
   predeclare GCC's private __int128_t and __uint128_t aliases. */
typedef unsigned __int128 FoldWord;
typedef __int128 FoldSigned;
static FoldWord const_value(Parser *,Expr *);
#if defined(__x86_64__) && defined(__GLIBC__)
#define FE_HOST_QUAD 1
typedef __float128 FeQuad;
extern FeQuad strtof128(const char *,char **);
#else
#define FE_HOST_QUAD 0
#endif
static bool isquad(const Expr *e){return e->type->kind==TY_FLOAT&&e->type->bits==128;}
#if FE_HOST_QUAD
static FeQuad quad_value(Parser *,Expr *);
#include "expr_short_float.inc"
#endif
static FoldWord truncate_to(FoldWord,Type *);
static Expr *zero(Type *,SrcLoc);
static Expr *initializer(Parser *,Type *,bool,bool,bool,bool);
static Expr *mk(ExprKind k,Type *t,SrcLoc at,Expr *a,Expr *b) {
    /* Expressions live through lowering. Each block is zeroed once and
       never moved, so argument, initializer and subtree links stay valid. */
    static Expr *next;
    static unsigned left;
    if(!left){left=256;next=fe_alloc(left*sizeof *next);}
    Expr *e=next++; --left;
    e->kind=k; e->type=t; e->loc=at; e->a=a; e->b=b;
    return e;
}
static Type *sint(void){return fe_integer(32,false,3);}
static Type *sword(void){unsigned b=fe_pointer_width();return fe_integer(b,false,b==32?3:4);}
static Type *usize(void){unsigned b=fe_pointer_width();return fe_integer(b,true,b==32?3:4);}
/* Store literal bits instead of a host long double so Expr stays 8-byte
   aligned, preserves NaN payloads, and does not grow with x87 padding. */
static void expr_set_real(Expr *e,long double x){
#if LDBL_MANT_DIG == 64 && defined(__x86_64__)
    e->integer=0;e->real_hi=0;
    if(e->type->bits==32){
        float v=(float)x;uint32_t u=0;memcpy(&u,&v,4);e->integer=u;
    }else if(e->type->bits==64){
        double v=(double)x;memcpy(&e->integer,&v,8);
    }else{
        memcpy(&e->integer,&x,8);
        memcpy(&e->real_exponent,(const char *)&x+8,2);
    }
#else
    fe_error(e->loc,"native extended literal encoding needs the x87 host format");
#endif
}
/* Reconstruct only the 10-byte x87 payload that expr_set_real stored. */
static long double expr_get_real(const Expr *e){
#if LDBL_MANT_DIG == 64 && defined(__x86_64__)
    if(e->type->bits==32){
        float f;uint32_t u=(uint32_t)e->integer;memcpy(&f,&u,4);return (long double)f;
    }
    if(e->type->bits==64){
        double d;memcpy(&d,&e->integer,8);return (long double)d;
    }
    unsigned char raw[sizeof(long double)]={0};
    memcpy(raw,&e->integer,8);memcpy(raw+8,&e->real_exponent,2);
    long double x;memcpy(&x,raw,sizeof x);return x;
#else
    fe_error(e->loc,"native extended literal encoding needs the x87 host format");
#endif
}
static Expr *integer(SrcLoc at,Type *t,uint64_t n){Expr *e=mk(X_INT,t,at,NULL,NULL);e->integer=n;return e;}
static Expr *integer_wide(SrcLoc at,Type *t,FoldWord v){
    Expr *e=integer(at,t,(uint64_t)v);
    if(t->bits>64&&v>UINT64_MAX){
        char repr[42];size_t pos=sizeof(repr);repr[--pos]=0;
        do{repr[--pos]=(char)('0'+v%10);v/=10;}while(v);
        e->int_bytes=fe_copy(repr+pos,sizeof(repr)-pos-1);
    }
    return e;
}
static Type *array(Type *base,size_t len) {
    Type *r=fe_ast_alloc(sizeof(*r)); *r=(Type){.kind=TY_ARRAY,.base=base,.count=len,.align=base->align,.size=(unsigned)(len*base->size)}; return r;
}
static bool ptr(Type *t){return t->kind==TY_PTR;}
static bool arith(Type *t){return fe_is_integer(t)||t->kind==TY_FLOAT;}
static bool direct_cast_scalar(Type *t){return arith(t)||ptr(t)||t->kind==TY_NULLPTR;}
static bool aggregate(Type *t){return t->kind==TY_STRUCT||t->kind==TY_UNION;}
/* Anonymous structure/union members promote names without flattening
   their storage: preserve each field link for layout, lvalues and unions. */
typedef struct FieldPath {Field *f;size_t index;struct FieldPath *next;} FieldPath;
static FieldPath *find_member(Type *t,const char *name,SrcLoc at){
    FieldPath *result=NULL;size_t i=0;
    if(t->field_index){
        const FieldSlot *slot=p_indexed_member(t->field_index,name);
        if(!slot)return NULL;
        result=fe_ast_alloc(sizeof(*result));*result=(FieldPath){slot->field,slot->ordinal,NULL};
        return result;
    }
    for(Field *f=t->fields;f;f=f->next,i++){
        FieldPath *suffix=NULL;
        if(!f->name&&aggregate(f->type)){suffix=find_member(f->type,name,at);if(!suffix)continue;}
        else if(!f->name||strcmp(f->name,name))continue;
        if(result)fe_error(at,"ambiguous promoted member '%s'",name);
        result=fe_ast_alloc(sizeof(*result));*result=(FieldPath){f,i,suffix};
    }return result;
}
static FieldPath *require_member(Parser *p,Type *t,Tok name){
    if(!aggregate(t)||name.kind!=T_IDENT)fe_error(name.loc,"invalid member lookup");
    p_check_c23_identifier(p,name);
    FieldPath *path=find_member(t,name.text,name.loc);
    if(!path)fe_error(name.loc,"unknown field '%s'",name.text);
    for(FieldPath *q=path;q;q=q->next)fe_attr_deprecated(p,q->f->attrs,name);
    return path;
}
static Type *member_qualified(Type *record,Type *field){
    if(!record->is_const&&!record->is_volatile)return field;
    return fe_member_cv_type(record,field);
}
static bool vector_lane(const Expr *e){return e->kind==X_INDEX&&e->a->type->kind==TY_VECTOR;}
static bool lv(const Expr *e){return e->kind==X_INVALID_LITERAL || e->kind==X_VAR || e->kind==X_DEREF || (e->kind==X_INDEX&&(!vector_lane(e)||lv(e->a))) || e->kind==X_STRING || (e->kind==X_INIT_LIST&&!e->non_lvalue_initializer) || (e->kind==X_FIELD && lv(e->a));}
bool p_expr_is_lvalue(const Expr *e){return lv(e);}
static unsigned qual(Type *t){return t->is_const | (unsigned)t->is_volatile<<1 | (unsigned)t->is_atomic<<2 | (unsigned)t->is_restrict<<3;}
static bool compatible(Type *a,Type *b){return fe_types_compatible(a,b,true);}
Expr *p_convert(Expr *e,Type *t){
    if(e->type==t)return e;
    if(t->kind!=TY_VOID&&(t->kind==TY_POSIT||e->type->kind==TY_POSIT)&&!compatible(e->type,t))
        fe_error(e->loc,"implicit posit conversion is not supported");
    Expr *cast=mk(X_CAST,t,e->loc,e,NULL);
    cast->fp_implicit_cast=t->kind==TY_FLOAT&&e->type->kind==TY_FLOAT&&t->bits==e->type->bits;
    return cast;
}
bool p_nested_designator(const Expr *e){
    return e->kind==X_VAR&&e->var->kind==V_FUNCTION&&fe_var_lexical_owner(e->var);
}
/* An incomplete object's location and type can be used without its value.
   For example, &*p and typeof(*p) remain valid for a forward-declared tag. */
void p_require_complete_value(const Expr *e){
    if(p_nested_designator(e))
        fe_semantic_error(e->loc,"nested function '%s' can only be called directly",e->var->name);
    Type *t=e->type;
    if(!t->incomplete||t->kind==TY_ARRAY||t->kind==TY_VOID||!lv(e))return;
    const char *tn=fe_type_tag_name(t);
    if(tn){
        const char *tag=t->kind==TY_STRUCT?"struct":t->kind==TY_UNION?"union":"enum";
        fe_semantic_error(e->loc,"incomplete type '%s %s' where a complete type is required",tag,tn);
    }else fe_semantic_error(e->loc,"incomplete type where a complete type is required");
}
/* Preserve storage provenance through direct member access, but stop at
   a dereference: a pointer loaded from the literal can name other storage. */
static bool register_compound_object(const Expr *e){
    while(e->kind==X_FIELD)e=e->a;
    return e->register_compound;
}
static Expr *decay(Expr *e){
    if(e->type->kind==TY_ARRAY){
        if(register_compound_object(e))
            fe_semantic_error(e->loc,"address of register compound literal requested");
        return p_convert(e,fe_ptr(e->type->base));
    }
    if(e->type->kind==TY_FN){
        if(fe_posit_signature(e->type))
            fe_error(e->loc,"posit functions can only be called directly");
        return p_convert(e,fe_ptr(e->type));
    }
    return e;
}
Expr *p_value(Expr *e){
    p_require_complete_value(e);
    e=decay(e);
    if(e->type->address_space){
        /* The child is still the qualified storage access. Its value has
           ordinary representation (including a pointer's own target type). */
        Type *value=fe_ast_alloc(sizeof(*value));*value=*e->type;value->address_space=FE_ADDR_FLAT;
        return p_convert(e,value);
    }
    return e;
}
/* These operators produce values of the bit-field's range, not new
   full-width integer objects. Preserve that provenance at the promotion
   boundary without making their result an addressable bit-field. */
static unsigned promotion_field_width(const Expr *e){
    for(;e;){
        switch(e->kind){
        case X_FIELD:return e->field?e->field->bit_width:0;
        case X_ASSIGN:case X_PREINC:case X_PREDEC:e=e->a;break;
        case X_COMMA:e=e->b;break;
        default:return 0;
        }
    }
    return 0;
}
static Expr *promote(Expr *e){
    Type *t=e->type;
    unsigned width=promotion_field_width(e);
    Type *base=t->kind==TY_ENUM&&t->base?t->base:t;
    /* A conventional field's width, not its storage container, determines
       whether int can represent all its values. _BitInt is exempt. */
    if(base->kind==TY_INT&&base->rank&&width&&width<=32)
        return p_convert(e,base->uns&&width==32?fe_integer(32,true,3):sint());
    return (fe_is_bool(t) || (fe_is_integer(t)&&t->rank&&t->rank<3))?p_convert(e,sint()):e;
}
/* Named address spaces are disjoint from flat memory and each other.
   Check recursively before GNU's ordinary incompatible-pointer warning
   path, which must not silently change a future access's segment. */
static bool pointer_space_conflict(Type *a,Type *b){
    for(;;){
        if(a->address_space!=b->address_space)return true;
        if((a->kind!=TY_PTR&&a->kind!=TY_ARRAY)||(b->kind!=TY_PTR&&b->kind!=TY_ARRAY))return false;
        a=a->base;b=b->base;
    }
}
static bool nullvalue(Expr *e){
    if(e->type->kind==TY_NULLPTR)return true;
    if(e->kind==X_CAST && ptr(e->type) && e->type->base->kind==TY_VOID&&!e->type->base->address_space&&!qual(e->type->base))e=e->a;
    return fe_is_integer(e->type)&&p_is_ice(e)&&const_value(NULL,e)==0;
}
/* A record lvalue is not modifiable if any actual member or nested
   array element is const-qualified. Pointer referents are not members. */
static bool const_subobject(Type *t){
    while(t->kind==TY_ARRAY){
        if(t->is_const)return true;
        t=t->base;
    }
    if(t->is_const)return true;
    if(aggregate(t))
        for(Field *f=t->fields;f;f=f->next)
            if(const_subobject(f->type))return true;
    return false;
}
static void modifiable(Expr *e){
    if(e->kind==X_VAR && e->var->kind==V_GLOBAL_RSP)
        fe_error(e->loc,"cannot assign to the reserved stack register from C");
    if(!lv(e)||e->type->incomplete||e->type->kind==TY_ARRAY||e->type->kind==TY_FN||e->type->kind==TY_VOID)
        fe_error(e->loc,"expected a modifiable lvalue");
    if(e->type->is_const||(aggregate(e->type)&&const_subobject(e->type)))
        fe_semantic_error(e->loc,"assignment of read-only location; expected a modifiable lvalue");
}
/* C23 arrays have their element's cv-qualification, even through multiple
   dimensions. A pointer element is a boundary: int ** and const int ** do
   not become assignment-compatible by stripping nested qualification. */
static unsigned array_cv(Type *t){
    unsigned q=0;
    while(t->kind==TY_ARRAY){q|=qual(t)&11u;t=t->base;}
    return q|(qual(t)&11u);
}
static unsigned target_qual(Type *t,bool array_quals){
    return array_quals&&t->kind==TY_ARRAY?array_cv(t):qual(t);
}
static bool array_assignable(Type *a,Type *b){
    while(a->kind==TY_ARRAY&&b->kind==TY_ARRAY){
        if(!a->incomplete&&!b->incomplete&&!fe_vla_dimension(a)&&!fe_vla_dimension(b)&&a->count!=b->count)return false;
        a=a->base;b=b->base;
    }
    return a->kind!=TY_ARRAY&&b->kind!=TY_ARRAY&&a->is_atomic==b->is_atomic&&compatible(a,b);
}
static Expr *complex_from_real(Expr *e,Type *t){
    Expr *zero=mk(X_FLOAT,t->base,e->loc,NULL,NULL);
    return mk(X_COMPLEX_VALUE,t,e->loc,p_convert(e,t->base),zero);
}
static Expr *complex_convert(Expr *e,Type *t){
    if(e->type->base->bits!=t->base->bits&&(e->type->is_atomic||t->is_atomic))
        fe_error(e->loc,"native atomic complex precision conversion is not implemented");
    return mk(X_CAST,t,e->loc,e,NULL);
}
static Expr *assign_context(Parser *p,Expr *e,Type *t,const char *action){
    e=p_value(e); Type *s=e->type;
    if(t->kind==TY_COMPLEX&&arith(s))return complex_from_real(e,t);
    if(t->kind==TY_COMPLEX&&s->kind==TY_COMPLEX)return complex_convert(e,t);
    if((arith(t)&&arith(s))||(fe_is_bool(t) && fe_has_truth(s))||compatible(t,s))return p_convert(e,t);
    if(ptr(t)&&nullvalue(e))return p_convert(e,t);
    if(ptr(t)&&ptr(s)){
        Type *dst=t->base,*src=s->base;
        if(pointer_space_conflict(dst,src))fe_error(e->loc,"implicit conversion between disjoint address spaces requires an explicit cast");
        bool arrays=p&&p->options&&(p->options->c23||p->options->gnu);
        bool through_array=arrays&&dst->kind==TY_ARRAY&&src->kind==TY_ARRAY&&array_assignable(dst,src);
        unsigned discarded=target_qual(src,arrays)&~target_qual(dst,arrays);
        /* An ordinary void pointer carries an atomic object's address without
           authorizing a non-atomic access. Match GCC/Clang: preserve cv (and
           nested pointee types), but do not require atomic-qualified void. */
        if(dst->kind==TY_VOID&&!dst->is_atomic&&src->is_atomic)
            discarded&=~(1u<<2);
        bool object_compatible=dst->is_atomic==src->is_atomic&&compatible(dst,src);
        if(object_compatible||through_array||dst->kind==TY_VOID||src->kind==TY_VOID){
            if(through_array&&array_cv(dst)!=array_cv(src))
                p_c11_compat(p,e->loc,"pointers to arrays with different qualifiers before C23");
            if(discarded){
                const char *q=discarded==1?"'const' qualifier":discarded==2?"'volatile' qualifier":"qualifiers";
                const char *option=arrays&&(dst->kind==TY_ARRAY||src->kind==TY_ARRAY)?
                    "-Wdiscarded-array-qualifiers":"-Wdiscarded-qualifiers";
                if(p&&p->options&&(p->options->pedantic_errors||(p->options->werror&&!p->options->quiet)))
                    fe_semantic_error(e->loc,"%s discards %s from pointer target type [%s]",action,q,option);
                else fe_warn(e->loc,"%s discards %s from pointer target type [%s]",action,q,option);
                return p_convert(e,t);
            }
            if(arrays&&dst->kind==TY_ARRAY&&src->kind==TY_VOID&&(qual(src)&~qual(dst)))
                p_c11_compat(p,e->loc,"array with qualifier on the element is not qualified before C23");
            return p_convert(e,t);
        }
    }
    if(t->kind==TY_NULLPTR && nullvalue(e))return p_convert(e,t);
    if(t->kind==TY_NULLPTR||s->kind==TY_NULLPTR){
        fe_semantic_error(e->loc,"incompatible types in %s involving nullptr_t",action);
        return p_convert(e,t);
    }
    if(ptr(t)&&ptr(s)&&t->base->kind==TY_FN&&s->base->kind==TY_FN&&t->base->ms_abi!=s->base->ms_abi)
        fe_error(e->loc,"implicit conversion between different function calling conventions");
    if(p&&p->options&&p->options->c23&&ptr(t)&&ptr(s)&&t->base->kind==TY_ENUM&&s->base->kind==TY_ENUM){
        fe_semantic_error(e->loc,"%s from incompatible pointer type",action);
        return p_convert(e,t);
    }
    /* GNU modes diagnose incompatible pointer conversions but continue.
       This matters for byte-buffer APIs whose callers use unsigned char *. */
    if(ptr(t)&&t->base->address_space&&fe_is_integer(s))
        fe_error(e->loc,"integer conversion to an x86 named address space requires an explicit cast");
    if(p&&p->options&&p->options->gnu && ((ptr(t)&&(ptr(s)||fe_is_integer(s)))||(fe_is_integer(t)&&ptr(s)))){
        fe_warn(e->loc,"incompatible pointer conversion");return p_convert(e,t);
    }
    fe_error(e->loc,"incompatible assignment");
}
static Expr *assign_in(Parser *p,Expr *e,Type *t){return assign_context(p,e,t,"assignment");}
Expr *p_assign_value(Parser *p,Expr *e,Type *t){return assign_context(p,e,t,"return");}
static unsigned digit(char ch){if(ch>='0'&&ch<='9')return (unsigned)(ch-'0'); if(ch>='A'&&ch<='F')return (unsigned)(ch-'A'+10); if(ch>='a'&&ch<='f')return (unsigned)(ch-'a'+10);return 16;}
/* A preprocessing number is deliberately broader than a C constant
   (6.4.8 vs. 6.4.4). Check full digit runs before discarding separators. */
static const char *number_digits(const char *s,unsigned base,bool separators,Tok t,bool *have){
    *have=false;
    while(digit(*s)<base){
        *have=true;++s;
        if(*s=='\''){
            if(!separators || digit(s[1])>=base)
                fe_error(t.loc,"invalid digit separator in '%s'",t.text);
            ++s;
        }
    }
    if(*s=='\'')fe_error(t.loc,"invalid digit separator in '%s'",t.text);
    return s;
}
static bool imaginary_suffix(char c){return c=='i'||c=='I'||c=='j'||c=='J';}
/* Diagnose only after recognizing a well-formed floating suffix. Integer
   imaginary constants are a separate GNU extension, not a C2Y spelling. */
static void floating_imaginary_extension(Parser *p,SrcLoc at){
    const FeOptions *o=p->options;
    if(!o||o->quiet||p->extension_expression)return;
    bool pedantic=!o->c2y&&(o->warn_pedantic||o->pedantic_errors);
    if(!pedantic&&o->warn_c23_c2y<=0)return;
    const char *m=pedantic?"imaginary constants are a C2Y feature or GCC extension [-Wpedantic]":
                          "imaginary constants are a C2Y feature [-Wc23-c2y-compat]";
    if((pedantic&&o->pedantic_errors)||o->werror)fe_semantic_error(at,"%s",m);
    else fe_warn(at,"%s",m);
}
/* Unsuffixed decimal literals representable as int need no suffix or
   floating-point parser. A leading zero with more digits is not decimal. */
static Expr *number(Parser *p,Tok t){
    const char *d=t.text;
    if (*d>='0' && *d<='9' && (*d!='0' || !d[1])){
        uint32_t v=0;
        do {
            v=v*10u+(unsigned)(*d++-'0');
            if(!*d && v<=INT32_MAX)return integer(t.loc,sint(),v);
        } while(v<=(uint32_t)INT32_MAX/10u && *d>='0' && *d<='9');
    }
    const char *s=t.text;
    bool c23=!p->options||p->options->c23,gnu=p->options&&p->options->gnu;
    bool hex=s[0]=='0'&&(s[1]=='x'||s[1]=='X');
    bool bin=s[0]=='0'&&(s[1]=='b'||s[1]=='B');
    bool oct=s[0]=='0'&&(s[1]=='o'||s[1]=='O');
    if(oct&&!p->extension_expression)fe_octal_prefix(p->options,t.loc);
    if(oct&&strchr(s,'.')){
        fe_semantic_error(t.loc,"invalid prefix on floating constant '%s'",s);
        return integer(t.loc,sint(),0);
    }
    bool fp=!bin && !oct && (strchr(s,'.')||strpbrk(s,hex?"pP":"eE"));
    if(fp){
        unsigned base=hex?16:10,bits=64;bool first,last=false;
        const char *after=number_digits(s+(hex?2:0),base,c23,t,&first);
        if(*after=='.')after=number_digits(after+1,base,c23,t,&last);
        if(!first&&!last)fe_error(t.loc,"floating constant requires significand digits");
        if(*after && strchr(hex?"pP":"eE",*after)){
            bool exponent;
            ++after;if(*after=='+'||*after=='-')++after;
            after=number_digits(after,10,c23,t,&exponent);
            if(!exponent)fe_error(t.loc,"floating constant requires exponent digits");
        }else if(hex)fe_error(t.loc,"hexadecimal floating constant requires a binary exponent");
        const char *end_number=after;unsigned family=0,posit_bits=0;
        bool imaginary=imaginary_suffix(*after),long_suffix=false;
        if(imaginary)++after;
        if(*after=='p'||*after=='P'){
            if(after[1]=='3'&&after[2]=='2'){posit_bits=32;after+=3;}
            else if(after[1]=='6'&&after[2]=='4'){posit_bits=64;after+=3;}
            else fe_error(t.loc,"invalid posit suffix in '%s'",t.text);
        }else if(*after=='f'||*after=='F'){
            bits=32;++after;
            if(!strncmp(after,"16",2)){after+=2;family=bits=16;}
            else if(!strncmp(after,"128",3)){after+=3;family=bits=128;}
            else if(!strncmp(after,"32",2)){
                after+=2;family=32;
                if(*after=='x'||*after=='X'){++after;family=33;bits=64;}
            }else if(!strncmp(after,"64",2)){
                after+=2;family=64;bits=64;
                if(*after=='x'||*after=='X'){++after;family=65;bits=80;}
            }
        }else if((*after=='b'||*after=='B')&&(after[1]=='f'||after[1]=='F')&&!strncmp(after+2,"16",2)){
            if(!gnu&&!p->extension_expression)fe_error(t.loc,"bf16 floating suffix requires GNU mode");
            after+=4;bits=16;family=FE_FLOAT_BF16;
        }else if(*after=='q'||*after=='Q'){
            if(!gnu&&!p->extension_expression)fe_error(t.loc,"Q floating suffix requires GNU mode");
            ++after;family=bits=128;
        }else if(*after=='l'||*after=='L'){long_suffix=true;++after;}
        if(!imaginary&&imaginary_suffix(*after)){imaginary=true;++after;}
        if(*after)fe_error(t.loc,"invalid floating suffix in '%s'",t.text);
        if(imaginary)floating_imaginary_extension(p,t.loc);
        if(family&&!p->extension_expression)fe_floatn_compat(p->options,t.loc,NULL);
        char *clean=fe_ast_alloc((size_t)(end_number-s)+1);size_t n=0;
        for(;s<end_number;++s)if(*s!='\'')clean[n++]=*s;
        clean[n]=0;
        if(family==65&&p->options&&p->options->long_double_64)
            bits=128;
        if(posit_bits){
            uint64_t word=0;
            bool exact;
            if(posit_bits==32){uint32_t w=0;exact=air_posit32_from_text(clean,&w);word=w;}
            else exact=air_posit64_from_text(clean,&word);
            if(!exact){
                /* Only literals beyond the bounded exact accumulator reach
                   the host conversion, which may carry a shorter significand. */
                long double value=strtold(clean,NULL);
                word=posit_bits==32?air_posit32_from_ld(value):air_posit64_from_ld(value);
            }
            Expr *e=mk(X_INT,fe_basic(TY_POSIT,posit_bits),t.loc,NULL,NULL);
            e->integer=word;
            return e;
        }
        Type *component=long_suffix?fe_long_double(p->options):fe_basic(TY_FLOAT,bits);
        component->float_family=family;bits=component->bits;
        /* Convert directly to the chosen precision instead of double rounding
           a decimal token through the host's extended value representation. */
        Expr *e=mk(X_FLOAT,component,t.loc,NULL,NULL);
        if(bits==16){
#if FE_HOST_QUAD
            e->integer=short_literal(clean,family==FE_FLOAT_BF16,t.loc);
#else
            fe_error(t.loc,"16-bit floating literals need a native binary128 conversion on this host");
#endif
        }else if(bits==128){
#if FE_HOST_QUAD
            FeQuad q=strtof128(clean,NULL);
            memcpy(&e->integer,&q,8);memcpy(&e->real_hi,(const char *)&q+8,8);
#else
            fe_error(t.loc,"binary128 literals need a native binary128 conversion on this host");
#endif
        }else{
            long double v=bits==32?(long double)strtof(clean,NULL):
                          bits==64?(long double)strtod(clean,NULL):strtold(clean,NULL);
            expr_set_real(e,v);
        }
        if(!imaginary)return e;
        Expr *zero=mk(X_FLOAT,component,t.loc,NULL,NULL);
        return mk(X_COMPLEX_VALUE,fe_complex(component),t.loc,zero,e);
    }
    if(bin&&!c23&&!gnu)fe_error(t.loc,"binary integer constant requires C23 or GNU mode");
    if(bin)p_c11_compat(p,t.loc,"binary constants are a C23 feature");
    unsigned radix=hex?16:bin?2:*s=='0'?8:10;
    const char *start=s+(hex||bin||oct?2:0);bool any;
    const char *q=number_digits(start,radix,c23,t,&any);
    if(oct&&(*q=='8'||*q=='9')){
        fe_semantic_error(t.loc,"invalid digit in octal constant '%s'",s);
        return integer(t.loc,sint(),0);
    }
    if(oct&&!any){
        fe_semantic_error(t.loc,"invalid suffix on integer constant '%s'",s);
        return integer(t.loc,sint(),0);
    }
    if(!any)fe_error(t.loc,"invalid integer literal '%s'",t.text);
    FoldWord v=0;
    for(const char *d=start;d<q;d++)if(*d!='\''){
        unsigned a=digit(*d);
        /* A radix of at most 16 can add at most four significant bits. */
        if((v>>124) && v>((~(FoldWord)0)-a)/radix)fe_error(t.loc,"integer literal exceeds 128 bits");
        v=v*radix+a;
    }
    bool u=*q=='u'||*q=='U',wb=false;unsigned l=0;
    if(u)++q;
    if(!strncmp(q,"wb",2)||!strncmp(q,"WB",2)){
        if(!p->extension_expression)
            fe_c23_extension(p->options,t.loc,"literal 'wb' suffixes");
        wb=true;q+=2;
    }else if(*q=='l'||*q=='L'){
        char c=*q++;l=1;if(*q==c){++l;++q;}
    }
    if(!u&&(*q=='u'||*q=='U')){u=true;++q;}
    if(*q=='p'||*q=='P'){
        unsigned posit_bits=0;
        if(q[1]=='3'&&q[2]=='2'){posit_bits=32;q+=3;}
        else if(q[1]=='6'&&q[2]=='4'){posit_bits=64;q+=3;}
        else fe_error(t.loc,"invalid posit suffix in '%s'",t.text);
        if(u||wb||l)fe_error(t.loc,"posit suffix cannot be combined with integer suffixes in '%s'",t.text);
        if(v>UINT64_MAX)fe_error(t.loc,"integer posit literal exceeds 64 bits");
        Expr *e=mk(X_INT,fe_basic(TY_POSIT,posit_bits),t.loc,NULL,NULL);
        e->integer=posit_bits==32?air_posit32_from_u64((uint64_t)v):
                                 air_posit64_from_u64((uint64_t)v);
        return e;
    }
    if(oct&&*q){
        fe_semantic_error(t.loc,"invalid suffix on integer constant '%s'",s);
        return integer(t.loc,sint(),0);
    }
    if(*q)fe_error(t.loc,"invalid integer suffix or digit in '%s'",t.text);
    if(wb){
        unsigned bits=1;for(FoldWord n=v;n>1;n>>=1)bits++;
        bits+=!u; if(bits>128)fe_error(t.loc,"literal exceeds supported _BitInt width");
        return integer_wide(t.loc,fe_integer(bits,u,0),v);
    }
    if(v>UINT64_MAX)fe_error(t.loc,"integer literal exceeds standard integer range");
    if(!u&&radix==10&&v>INT64_MAX){
        /* GCC's extension: an unsuffixed decimal too large for intmax_t is
           treated as unsigned with a warning. -pedantic-errors rejects it. */
        if(p->options&&p->options->pedantic_errors)
            fe_error(t.loc,"integer constant is so large that it is unsigned");
        fe_warn(t.loc,"integer constant is so large that it is unsigned");
        u=true;
    }
    for(unsigned rank=3+l;rank<=5;rank++){
        unsigned bits=rank==3?32:64;uint64_t sm=bits==32?INT32_MAX:INT64_MAX;
        if(!u && v<=sm)return integer(t.loc,fe_integer(bits,false,rank),v);
        if((u||radix!=10)&&(bits==64||v<=UINT32_MAX))return integer(t.loc,fe_integer(bits,true,rank),v);
    }
    fe_error(t.loc,"decimal literal has no representable integer type");
}
static uint32_t escape(const char **pp,SrcLoc at){
    const char *q=*pp; unsigned c=(unsigned char)*q++; if(c!='\\'){*pp=q;return c;}
    c=(unsigned char)*q++;uint32_t val=0;
    switch(c){
    case 'a':val=7;break;case 'b':val=8;break;case 't':val=9;break;case 'n':val=10;break;case 'v':val=11;break;case 'f':val=12;break;case 'r':val=13;break;
    case '\\':case '\'':case '"':case '?':val=c;break;case 'e':val=27;break;
    case 'x':
        if(digit(*q)==16)fe_error(at,"empty hexadecimal escape");
        while(digit(*q)<16){unsigned d=digit(*q++);
            if(val>(UINT32_MAX-d)/16)fe_error(at,"hexadecimal escape is out of range");
            val=16*val+d;
        }
        break;
    case 'u':case 'U':for(unsigned i=0;i<(c=='u'?4u:8u);i++){if(digit(*q)==16)fe_error(at,"invalid universal character");val=16*val+digit(*q++);}break;
    default:if(c<'0'||c>'7')fe_error(at,"unknown escape sequence"); val=c-'0';for(int i=1;i<3&&*q>='0'&&*q<='7';i++)val=8*val+(unsigned)(*q++-'0');
    }
    *pp=q;return val;
}
static void putbyte(unsigned char **buf,unsigned char *scratch,size_t *len,size_t *cap,unsigned val){
    if(*len+1>=*cap){
        size_t ncap=*cap*2;
        unsigned char *grown;
        if(*buf==scratch){
            grown=malloc(ncap);
            if(!grown)fe_error((SrcLoc){0},"out of memory");
            if(*len)memcpy(grown,scratch,*len);
        }else{
            grown=realloc(*buf,ncap);
            if(!grown)fe_error((SrcLoc){0},"out of memory");
        }
        *buf=grown;*cap=ncap;
    }
    (*buf)[(*len)++]=(unsigned char)val;
}
static void utf8(unsigned char **buf,unsigned char *scratch,size_t *len,size_t *cap,uint32_t x){
    unsigned n=x<128?1:x<2048?2:x<65536?3:4;
    if(n==1){putbyte(buf,scratch,len,cap,x);return;}
    putbyte(buf,scratch,len,cap,((0xffu<<(8-n))&255u)|(x>>(6*(n-1))));
    while(--n)putbyte(buf,scratch,len,cap,128|((x>>(6*(n-1)))&63));
}
static unsigned encoding(Tok t,char delim){
    const char *q=strchr(t.text,delim);if(!q)fe_error(t.loc,"bad literal spelling");
    return q==t.text?0:q-t.text==2?8:*t.text=='L'?1:*t.text=='u'?16:32;
}
static uint32_t source_char(const char **pp,SrcLoc at){
    const unsigned char *p=(const unsigned char *)*pp;unsigned c=*p++,need;
    if(c<128){*pp=(const char *)p;return c;}
    if(c>=0xc2&&c<=0xdf){need=1;c&=31;}
    else if(c>=0xe0&&c<=0xef){need=2;c&=15;}
    else if(c>=0xf0&&c<=0xf4){need=3;c&=7;}
    else fe_error(at,"invalid UTF-8 literal");
    unsigned min=need==1?128:need==2?2048:65536;
    while(need--){unsigned b=*p++;if((b&0xc0)!=0x80)fe_error(at,"invalid UTF-8 continuation");c=(c<<6)|(b&63);}
    if(c<min||c>0x10ffff||(c>=0xd800&&c<=0xdfff))fe_error(at,"invalid UTF-8 scalar");
    *pp=(const char *)p;return c;
}
static Expr *literal(Parser *p,Tok t){
    /* 32-byte inline scratch avoids heap allocs for all character literals
       and packs short string literals directly into the spelling arena. */
    bool str=t.kind==T_STRING; char delim=str?'"':'\'';
    unsigned char scratch[32];
    size_t cap=sizeof scratch,len=0;
    unsigned char *buf=scratch;
    SrcLoc start=t.loc;unsigned enc=encoding(t,delim);
    /* Concatenation determines the encoding for all components, even an
       ordinary string preceding its first wide neighbor. */
    bool invalid_concat=false;
    for(size_t i=p->pos;str && i<p->len && p->toks[i].kind==T_STRING;i++){
        unsigned next=encoding(p->toks[i],delim);
        if(next&&enc&&next!=enc){
            if(!invalid_concat)
                fe_semantic_error(p->toks[i].loc,"unsupported non-standard concatenation of string literals with different encodings");
            invalid_concat=true;
        }else if(next)enc=next;
    }
    Type *elem=enc==1?fe_wchar(p->options):enc==16?fe_integer(16,true,2):enc==32?fe_integer(32,true,3):
        enc==8 && p->options && p->options->c23?fe_integer(8,true,1):fe_char(p->options&&p->options->plain_char_unsigned);
    /* GCC's -Wwrite-strings in C makes the literal's element type const.
       Keep the canonical character type and character constants unmodified. */
    if(str&&p->options&&p->options->write_strings){
        Type *qualified=fe_ast_alloc(sizeof(*qualified));*qualified=*elem;
        qualified->is_const=true;elem=qualified;
    }
    if(invalid_concat){
        /* Consume the malformed sequence once. A typed empty recovery node
           lets parsing continue, but the error prevents all codegen. */
        while(p_peek(p).kind==T_STRING)p_next(p);
        char *empty=fe_spell_alloc(elem->size);
        memset(empty,0,elem->size);
        Expr *e=mk(X_STRING,array(elem,1),start,NULL,NULL);
        e->str_bytes=empty;e->len=elem->size;return e;
    }
    unsigned unit=elem->size;uint64_t v=0;
    bool utf8_char=!str&&enc==8;
    for(;;){
        const char *q=strchr(t.text,delim)+1;
        while(*q&&*q!=delim){
            const char *spelling=q;
            bool slash=*q=='\\',ucn=slash&&(q[1]=='u'||q[1]=='U');
            uint32_t x=slash?escape(&q,t.loc):source_char(&q,t.loc);
            bool unicode=ucn||!slash;
            if(unicode&&(x>0x10ffff||(x>=0xd800&&x<=0xdfff))){
                if(!utf8_char)fe_error(t.loc,"invalid Unicode scalar");
                fe_semantic_error(t.loc,"invalid Unicode scalar in character literal");
                if(buf!=scratch)free(buf);
                return integer(start,elem,0);
            }
            if(unit==1 && unicode){
                if(utf8_char&&x>127){
                    fe_semantic_error(t.loc,"character not encodable in a single code unit");
                    if(buf!=scratch)free(buf);
                    return integer(start,elem,0);
                }
                size_t old=len;utf8(&buf,scratch,&len,&cap,x);
                for(size_t k=old;k<len;k++)v=(v<<8)|buf[k];
            }else{
                if(unit==1&&x>255){
                    if(!utf8_char)fe_error(t.loc,"escape out of range for byte literal");
                    fe_semantic_error(t.loc,"%s escape sequence out of range",spelling[1]=='x'?"hex":"octal");
                    if(buf!=scratch)free(buf);
                    return integer(start,elem,0);
                }
                if(unit==2 && x>65535){if(!str||!unicode)fe_error(t.loc,"character does not fit one UTF-16 code unit");x-=0x10000;
                    unsigned hi=0xd800+(x>>10);putbyte(&buf,scratch,&len,&cap,hi);putbyte(&buf,scratch,&len,&cap,hi>>8);x=0xdc00+(x&1023);}
                for(unsigned j=0;j<unit;j++)putbyte(&buf,scratch,&len,&cap,x>>(j*8));
                v=unit==1?(v<<8)|(unsigned char)x:x;
            }
        }
        if(!*q)fe_error(t.loc,"unterminated literal");
        if(!str||p_peek(p).kind!=T_STRING)break;
        t=p_next(p);
    }
    if(!str){
        if(buf!=scratch)free(buf);
        if(!len){
            fe_semantic_error(start,"empty character constant");
            return integer(start,enc?elem:sint(),0);
        }
        if(enc && len!=unit){
            if(!utf8_char)fe_error(start,"prefixed character literal must have one code unit");
            fe_semantic_error(start,"multi-character literal cannot have an encoding prefix");
            return integer(start,elem,0);
        }
        /* Ordinary single-byte constants have type int, with the value
           obtained from plain char in this target's execution encoding. */
        if(!enc && len==1 && !elem->uns && (v&128))v|=~UINT64_C(255);
        return integer(start,enc?elem:sint(),v);}
    for(unsigned j=0;j<unit;j++)putbyte(&buf,scratch,&len,&cap,0);
    const char *final_bytes;
    if(buf==scratch){
        char *packed=fe_spell_alloc(len);
        memcpy(packed,scratch,len);
        final_bytes=packed;
    }else{
        final_bytes=(const char *)buf;
    }
    Expr *e=mk(X_STRING,array(elem,len/unit),start,NULL,NULL);e->str_bytes=final_bytes;e->len=len;return e;
}
static Expr *cast(Parser *p);
static Expr *unary(Parser *p);
static Expr *conditional(Parser *p);
/* Builtins taking types cannot be parsed as ordinary call arguments. */
/* ISO C2Y introduces type control and allows incomplete/function
   associations. Before C2Y GCC accepts these as extensions; compatibility
   flags may independently enable or suppress their diagnostics. */
static void generic_c2y(Parser *p,SrcLoc at,const char *feature){
    const FeOptions *o=p->options;
    if(!o||p->extension_expression||o->warn_c23_c2y<0)return;
    const char *group=o->warn_c23_c2y>0?"-Wc23-c2y-compat":"-Wpedantic";
    if(!o->c2y&&o->pedantic_errors)
        fe_semantic_error(at,"ISO C does not support %s before C2Y [%s]",feature,group);
    else if(o->warn_c23_c2y>0||(!o->c2y&&o->warn_pedantic)){
        if(o->werror&&!o->quiet)
            fe_semantic_error(at,"ISO C does not support %s before C2Y [%s]",feature,group);
        else fe_warn(at,"ISO C does not support %s before C2Y [%s]",feature,group);
    }
}
static Expr *generic(Parser *p,Tok op){
    p_expect(p,"(");bool type_control=p_is_type(p);Type *control;
    if(type_control){
        SrcLoc at=p_peek(p).loc;
        generic_c2y(p,at,"use of type name as '_Generic' controlling operand");
        control=p_typename(p);
        if(p_is_vm(control))fe_error(at,"variable length type in '_Generic' controlling operand");
    }else{
        /* Generic selection uses the converted type but never requires the
           value of its controlling expression, even with an incomplete tag. */
        control=decay(p_assignment(p))->type;
    }
    p_expect(p,",");
    Expr *hit=NULL,*fallback=NULL;Type **seen=NULL;size_t n=0;
    do{
        Type *key=NULL;
        if(!p_accept(p,"default")){
            SrcLoc at=p_peek(p).loc;
            key=p_typename(p);
            if(p_is_vm(key))fe_error(at,"'_Generic' association has variable length type");
            if(key->kind==TY_FN)
                generic_c2y(p,at,"'_Generic' association with function type");
            else if(key->kind==TY_VOID||key->incomplete)
                generic_c2y(p,at,"'_Generic' association with incomplete type");
            for(size_t i=0;i<n;i++)if(fe_types_compatible(key,seen[i],false))fe_error(op.loc,"duplicate compatible generic association");
            Type **tmp=realloc(seen,(n+1)*sizeof(*seen));if(!tmp)fe_error(op.loc,"out of memory");seen=tmp;seen[n++]=key;
        }else if(fallback)fe_error(op.loc,"duplicate default generic association");
        p_expect(p,":");Expr *arm=p_assignment(p);
        if(!key)fallback=arm;
        else if(type_control?fe_types_compatible(key,control,false):!qual(key)&&compatible(key,control))hit=arm;
    }while(p_accept(p,","));
    p_expect(p,")");free(seen);if(!hit&&!fallback)fe_error(op.loc,"no matching generic association");
    return hit?hit:fallback;
}
static bool constant_form(Expr *e){
    switch(e->kind){
    case X_INT:case X_FLOAT:case X_STRING:return true;
    case X_CAST:case X_BNOT:case X_NOT:case X_NEG:return constant_form(e->a);
    case X_COND:return constant_form(e->a)&&constant_form(e->b)&&constant_form(e->c);
    default:return e->kind>=X_ADD&&e->kind<=X_LOR&&constant_form(e->a)&&constant_form(e->b);
    }
}
/* This is a GCC builtin fold, not an integer constant expression rule.
   In particular a volatile/atomic read or call must not disappear merely
   because another operand would make the numerical result independent. */
static bool probe_pure(Expr *e){
    if(e->type->is_volatile||e->type->is_atomic)return false;
    switch(e->kind){
    case X_INT:case X_FLOAT:case X_STRING:case X_VAR:return true;
    case X_CAST:case X_NOT:case X_BNOT:return probe_pure(e->a);
    case X_LAND:case X_LOR:case X_AND:case X_OR:case X_XOR:
        return probe_pure(e->a)&&probe_pure(e->b);
    default:return false;
    }
}
enum { PROBE_UNKNOWN=-1,PROBE_ZERO,PROBE_NONZERO };
static int probe_truth(Expr *e){
    if(!fe_is_integer(e->type))return PROBE_UNKNOWN;
    switch(e->kind){
    case X_INT: {
        uint64_t lo,hi;p_const_words(NULL,e,&lo,&hi);
        return (lo||hi)?PROBE_NONZERO:PROBE_ZERO;
    }
    case X_CAST:
        if(probe_truth(e->a)==PROBE_ZERO)return PROBE_ZERO;
        return PROBE_UNKNOWN;
    case X_NOT:{
        int a=probe_truth(e->a);return a==PROBE_UNKNOWN?a:!a;
    }
    case X_LAND:case X_LOR:{
        int stop=e->kind==X_LAND?PROBE_ZERO:PROBE_NONZERO;
        int a=probe_truth(e->a);
        if(a==stop)return stop; /* An unevaluated arm may have effects. */
        int b=probe_truth(e->b);
        if(a!=PROBE_UNKNOWN&&(b!=PROBE_UNKNOWN))return b;
        if(b==stop&&probe_pure(e->a))return stop;
        return PROBE_UNKNOWN;
    }
    case X_MUL:case X_AND:
        if((probe_truth(e->a)==PROBE_ZERO&&probe_pure(e->b))||
           (probe_truth(e->b)==PROBE_ZERO&&probe_pure(e->a)))return PROBE_ZERO;
        return PROBE_UNKNOWN;
    case X_COND:{
        int predicate=probe_truth(e->a);
        return predicate==PROBE_UNKNOWN?predicate:probe_truth(predicate?e->b:e->c);
    }
    default:return PROBE_UNKNOWN;
    }
}
static bool builtin_constant_form(Expr *e){
    /* A constant mask or comparison can select the constant arm even when
       the unselected arm calls a function.  Use the checked evaluator, not
       the diagnostic ICE path: this builtin never evaluates its operand. */
    bool truth;
    if(constant_form(e)||p_try_integer_truth(e,&truth)||probe_truth(e)!=PROBE_UNKNOWN)return true;
    if(e->kind==X_COND){
        int predicate=probe_truth(e->a);
        if(predicate!=PROBE_UNKNOWN)return builtin_constant_form(predicate?e->b:e->c);
    }
    return false;
}
/* Keep the order operands in the AST even when AIR strengthens a legal
   operation to sequential consistency: their side effects still happen. */
#include "atomic_builtin.h"
typedef enum { ATOMIC_C, ATOMIC_GNU_FETCH, ATOMIC_GNU_FETCH_NEW, ATOMIC_GNU_N } AtomicBuiltinFlavor;

static int gnu_atomic_order(Parser *p,Expr *e){
    if(!p_is_ice(e))return -1;
    uint64_t lo,hi;p_const_words(p,e,&lo,&hi);
    if(hi||lo>5)fe_error(e->loc,"GNU atomic memory order must be in [0, 5]");
    return (int)lo;
}
static bool atomic_underaligned_pointer(Expr *,unsigned,unsigned);
static bool atomic_underaligned_object(Expr *e,unsigned width,unsigned depth){
    if(depth>128)return true;
    /* A nested member can inherit reduced alignment from an outer field.
       Array decay and subscripting must not erase that field provenance. */
    while(e->kind==X_FIELD){
        if(fe_field_alignment(e->field)<width)return true;
        e=e->a;
    }
    if(e->kind==X_INDEX||e->kind==X_DEREF)
        return atomic_underaligned_pointer(e->a,width,depth+1);
    return false;
}
static bool atomic_underaligned_pointer(Expr *e,unsigned width,unsigned depth){
    if(depth>128)return true;
    while(e->kind==X_CAST){
        Expr *source=e->a;
        if(source->type->kind==TY_ARRAY)
            return atomic_underaligned_object(source,width,depth+1);
        if(!ptr(source->type)){
            if((width&(width-1u))==0&&fe_is_integer(source->type)&&p_is_ice(source))
                return (p_const(NULL,source)&(width-1u))!=0;
            return false;
        }
        e=source;
    }
    if(e->kind==X_ADDR)return atomic_underaligned_object(e->a,width,depth+1);
    if((e->kind==X_ADD||e->kind==X_SUB)&&ptr(e->a->type)){
        unsigned stride=e->a->type->base->size;
        if(stride%width&&(!p_is_ice(e->b)||(p_const(NULL,e->b)%width)*stride%width))
            return true;
        return atomic_underaligned_pointer(e->a,width,depth+1);
    }
    return false;
}
static bool atomic_underaligned_address(Expr *e,unsigned width){
    return width&&atomic_underaligned_pointer(e,width,0);
}
/* Only the x86-64 native target is accepted by the C23 compiler. The
   null alignment hint means a naturally aligned object, not address zero
   as a runtime access. Do not claim a lock-free width we cannot lower. */
static bool gnu_lock_free(unsigned width,Expr *address){
    if(width!=1&&width!=2&&width!=4&&width!=8)return false;
    if(width==1||nullvalue(address))return true;
    if(atomic_underaligned_address(address,width))return false;
    while(address->kind==X_CAST){
        Expr *source=address->a;
        if(fe_is_integer(source->type)&&p_is_ice(source))
            return !(p_const(NULL,source)&(width-1u));
        if(!ptr(source->type))return false;
        address=source;
    }
    return ptr(address->type)&&address->type->base->align>=width;
}
static Expr *gnu_atomic_lock_free(Parser *p,Tok op){
    p_expect(p,"(");Expr *size=p_value(p_assignment(p));p_expect(p,",");
    Expr *address=p_value(p_assignment(p));p_expect(p,")");
    if(!ptr(address->type)&&!nullvalue(address))
        fe_error(address->loc,"atomic lock-free alignment hint must be a pointer or null");
    bool always=fe_eq(op,"__atomic_always_lock_free");
    Type *r=fe_basic(TY_BOOL,1),*count=usize();
    size=assign_in(p,size,count);
    if(p_is_ice(size)){
        uint64_t width=p_const(p,size);
        if(width<=8&&gnu_lock_free((unsigned)width,address))
            return integer(op.loc,r,1);
        if(always)return integer(op.loc,r,0);
    }
    if(always)fe_error(size->loc,"atomic_always_lock_free requires a constant size");
    /* An undecidable runtime query follows the libatomic size/address ABI.
       Unlike the compile-time query, this evaluates both arguments. */
    Type *pt=fe_ptr(fe_basic(TY_VOID,0)),*fn=fe_basic(TY_FN,0);
    Var *a=fe_ast_alloc(sizeof(*a)),*b=fe_ast_alloc(sizeof(*b)),*callee=fe_ast_alloc(sizeof(*callee));
    *a=(Var){.kind=V_OBJECT,.type=count,.next=b,.loc=op.loc};
    *b=(Var){.kind=V_OBJECT,.type=pt,.loc=op.loc};
    fn->base=r;fn->prototype=true;fn->params=a;
    *callee=(Var){.kind=V_FUNCTION,.name=op.text,
                  .type=fn,.loc=op.loc,.external=true};
    fe_var_rare_ensure(callee)->asm_name="__atomic_is_lock_free";
    Expr *target=mk(X_VAR,fn,op.loc,NULL,NULL);target->var=callee;
    size->next=p_convert(address,pt);
    return mk(X_CALL,r,op.loc,target,size);
}
static Expr *gnu_atomic_flag(Parser *p,Tok op,bool clear){
    p_expect(p,"(");Expr *object=p_value(p_assignment(p));p_expect(p,",");
    Expr *order=p_value(p_assignment(p));p_expect(p,")");
    if(!ptr(object->type)||object->type->base->kind==TY_FN)
        fe_error(object->loc,"atomic flag operation requires an object pointer");
    if(object->type->base->is_const)
        fe_error(object->loc,"atomic object is read-only");
    if(!fe_is_integer(order->type))fe_error(order->loc,"atomic memory order must be integer");
    int kind=gnu_atomic_order(p,order);
    if(clear&&(kind==1||kind==2||kind==4))
        fe_error(order->loc,"consume, acquire and acq_rel memory orders are not valid for an atomic clear");
    /* The pointer's C pointee is not the memory access width. GCC defines
       these operations on the first byte even with a wider or void pointer. */
    Type *r=clear?fe_basic(TY_VOID,0):fe_basic(TY_BOOL,1);
    object->next=p_convert(order,sint());
    Expr *e=mk(X_ATOMIC,r,op.loc,object,NULL);
    e->int_bytes=clear?"flag_clear":"flag_test_and_set";
    return e;
}
static void gnu_validate_atomic_orders(Expr **args,unsigned first_order,
                                        const int orders[2],bool load,bool store,bool cmp){
    if(load&&(orders[0]==3||orders[0]==4))
        fe_error(args[first_order]->loc,"release and acq_rel memory orders are not valid for an atomic load");
    if(store&&(orders[0]==1||orders[0]==2||orders[0]==4))
        fe_error(args[first_order]->loc,"consume, acquire and acq_rel memory orders are not valid for an atomic store");
    if(cmp&&(orders[1]==3||orders[1]==4))
        fe_error(args[first_order+1]->loc,"release and acq_rel are not valid compare-exchange failure memory orders");
    if(cmp&&orders[0]>=0&&orders[1]>=0){
        /* Match GCC's accepted pairs, including RELEASE success with
           CONSUME/ACQUIRE failure. Our locked CAS is strong enough for
           both sides. Numeric ordering alone cannot check this table. */
        static const unsigned failures[]={1u,3u,7u,7u,7u,39u};
        if(!(failures[orders[0]]&(1u<<orders[1])))
            fe_error(args[first_order+1]->loc,"compare-exchange failure memory order is stronger than success memory order");
    }
}
static Expr *library_designator(Tok,const char *,Type *,Type *const *,size_t,bool);
static Expr *gnu_atomic_wide_call(Tok op,const char *name,bool sized,Type *result,
                                  Expr **args,unsigned n,bool cmp){
    /* GCC's size-suffixed libatomic ABI passes the 128-bit value directly.
       As for the generic ABI, the runtime compare is strong and takes no
       weak parameter. Its source argument still must be evaluated once. */
    const char *symbol=op.text;
    if(!sized){
        size_t len=strlen(name);
        char *buf=fe_ast_alloc(len+13);
        memcpy(buf,"__atomic_",9);memcpy(buf+9,name,len);
        memcpy(buf+9+len,"_16",4);symbol=buf;
    }
    Type *v=fe_basic(TY_VOID,0),*pt=fe_ptr(v),*types[6]={0};
    Expr *list=NULL,**tail=&list;
    unsigned count=0;
    for(unsigned i=0;i<n;++i){
        if(cmp&&i==3)continue;
        Expr *e=args[i];
        if(!i||(cmp&&i==1))e=p_convert(e,pt);
        if(cmp&&i==2)e=mk(X_COMMA,e->type,e->loc,p_convert(args[3],v),e);
        types[count++]=e->type;
        *tail=e;tail=&e->next;
    }
    Expr *target=library_designator(op,symbol,result,types,count,false);
    return mk(X_CALL,result,op.loc,target,list);
}

/* GCC's scalar compare-exchange accepts the corresponding signed or
   unsigned integer as its expected buffer. These types share a complete
   native object representation, and C permits the corresponding integer
   type to access the object. Do not equate unrelated same-size types. */
static bool gnu_cas_corresponding(const Type *expected,const Type *object){
    return expected->kind==TY_INT&&object->kind==TY_INT&&
           expected->rank&&expected->rank==object->rank&&
           !expected->is_plain_char&&!object->is_plain_char&&
           !expected->address_space&&expected->uns!=object->uns&&
           expected->size==object->size&&object->size<=8&&
           expected->bits==object->bits&&object->bits==8*object->size;
}

static bool gnu_cas_address_word(const Type *pointer,const Type *value){
    /* GCC accepts integer desired operands as explicit conversions for
       this builtin, unlike assignment to a pointer. Support the
       representation-preserving native data/void pointer case only. */
    return pointer->kind==TY_PTR&&pointer->base->kind!=TY_FN&&
           !pointer->base->address_space&&value->kind==TY_INT&&value->rank&&
           value->size==pointer->size&&value->bits==8*pointer->size;
}

/* __atomic_load_4((const volatile void *)p, order) accesses four
   bytes regardless of the C type of p. Restore the width and qualifiers
   for the shared native/libatomic lowering; do not evaluate the address
   again or silently reinterpret a named-address-space pointer as flat. */
static Expr *gnu_sized_atomic_pointer(Expr *e,unsigned width,bool write){
    Type *obj=ptr(e->type)?e->type->base:NULL;
    if(!obj||obj->kind==TY_FN||obj->address_space)
        fe_error(e->loc,"sized atomic requires a generic object pointer");
    if(write&&obj->is_const)fe_error(e->loc,"sized atomic destination is read-only");
    Type *word=fe_integer(width*8,true,width==1?1:width==2?2:width==4?3:width==8?4:6);
    word->is_const=obj->is_const;word->is_volatile=obj->is_volatile;
    return p_convert(e,fe_ptr(word));
}

static Expr *atomic_builtin(Parser *p,Tok op,const char *name,AtomicBuiltinFlavor flavor,unsigned width){
    if(!strcmp(name,"is_lock_free")){
        p_expect(p,"(");Expr *arg=p_value(p_assignment(p));p_expect(p,")");
        if(!ptr(arg->type)||!arg->type->base->is_atomic)
            fe_error(op.loc,"operation requires pointer to atomic object");
        Type *t=arg->type->base;
        bool lock_free=(fe_is_integer(t)||ptr(t)) && t->align>=t->size &&
            (t->size==1||t->size==2||t->size==4||t->size==8) &&
            (t->kind!=TY_INT||t->bits==8*t->size);
        Type *b=fe_basic(TY_BOOL,1);
        return mk(X_COMMA,b,op.loc,arg,integer(op.loc,b,lock_free));
    }
    bool fence=!strcmp(name,"thread_fence")||!strcmp(name,"signal_fence");
    bool load=!strcmp(name,"load"),store=!strcmp(name,"store"),ex=!strcmp(name,"exchange"),cmp=!strcmp(name,"compare_exchange");
    bool fetch=!strcmp(name,"fetch_add")||!strcmp(name,"fetch_sub")||!strcmp(name,"fetch_and")||
        !strcmp(name,"fetch_or")||!strcmp(name,"fetch_xor")||!strcmp(name,"fetch_nand");
    bool gnu_fetch=flavor==ATOMIC_GNU_FETCH||flavor==ATOMIC_GNU_FETCH_NEW,gnu_n=flavor==ATOMIC_GNU_N;
    if((gnu_fetch&&!fetch)||(!fence&&!load&&!store&&!ex&&!cmp&&!fetch))return NULL;
    unsigned n=fence?1:load?2:cmp?(gnu_n?6u:5u):3;
    Expr *args[6]={0};p_expect(p,"(");for(unsigned i=0;i<n;i++){if(i)p_expect(p,",");args[i]=p_value(p_assignment(p));}p_expect(p,")");
    Type *r=fe_basic(TY_VOID,0);
    bool wide_runtime=false;
    if(!fence){
        if(width){
            args[0]=gnu_sized_atomic_pointer(args[0],width,!load);
            if(cmp)args[1]=gnu_sized_atomic_pointer(args[1],width,true);
        }
        Type *pt=args[0]->type;
        if(!ptr(pt)||(flavor==ATOMIC_C&&!pt->base->is_atomic))
            fe_error(op.loc,gnu_n?"atomic operation requires an object pointer":"operation requires pointer to atomic object");
        Type *obj=pt->base;
        if(obj->address_space)fe_error(op.loc,"atomic access to an x86 named address space is unsupported");
        if(!load && obj->is_const)fe_error(op.loc,"atomic object is read-only");
        bool floating=flavor==ATOMIC_C&&(load||store||ex)&&obj->kind==TY_FLOAT&&(obj->bits==32||obj->bits==64);
        wide_runtime=(gnu_n||gnu_fetch)&&obj->kind==TY_INT&&obj->size==16&&obj->bits==128;
        if(!(fe_is_integer(obj)||ptr(obj)||floating) ||
           (!wide_runtime&&obj->size!=1&&obj->size!=2&&obj->size!=4&&obj->size!=8) ||
           (!gnu_fetch&&obj->kind==TY_INT&&obj->bits!=8*obj->size))
            fe_error(op.loc,"unsupported atomic scalar type");
        if(gnu_fetch&&((!fe_is_integer(obj)&&!ptr(obj))||fe_is_bool(obj)||
           obj->align<obj->size||atomic_underaligned_address(args[0],obj->size)))
            fe_error(op.loc,"GNU atomic fetch requires naturally aligned integer or pointer storage");
        if(gnu_n&&(obj->incomplete||obj->align<obj->size||atomic_underaligned_address(args[0],obj->size)))
            fe_error(op.loc,"GNU atomic operation requires naturally aligned scalar storage");
        Type *base=fe_ast_alloc(sizeof(*base));*base=*obj;
        base->is_atomic=base->is_volatile=base->is_const=base->is_restrict=false;
        bool address_fetch=fetch&&ptr(base)&&(gnu_fetch||!strcmp(name,"fetch_add")||!strcmp(name,"fetch_sub"));
        if(fetch&&!address_fetch&&(!fe_is_integer(base)||fe_is_bool(base)))
            fe_error(op.loc,"atomic fetch requires integer storage or a supported pointer operation");
        if(address_fetch){
            if(gnu_fetch){
                /* GNU pointer atomics operate on address bits with no
                   pointed-to type scaling, even for void pointers. */
                if(!fe_is_integer(args[1]->type)&&!ptr(args[1]->type)&&!nullvalue(args[1]))
                    fe_error(args[1]->loc,"GNU atomic pointer fetch requires an integer or pointer operand");
                args[1]=p_convert(args[1],usize());
            }else if(!base->base->size||!fe_is_integer(args[1]->type))
                fe_error(op.loc,"atomic pointer fetch requires a complete pointed-to object and integer operand");
        }
        if(cmp){
            Type *exp=args[1]->type;
            if(!ptr(exp)||exp->base->is_const||exp->base->is_atomic||
               (!compatible(exp->base,base)&&!(gnu_n&&gnu_cas_corresponding(exp->base,base))))
                fe_error(args[1]->loc,"compare-exchange expected operand must point to a compatible writable non-atomic value");
            args[2]=gnu_n&&gnu_cas_address_word(base,args[2]->type)?
                p_convert(args[2],base):assign_in(p,args[2],base);
            r=fe_basic(TY_BOOL,1);
            if(gnu_n)args[3]=assign_in(p,args[3],r);
        }else{if(!load&&!address_fetch)args[1]=assign_in(p,args[1],base);if(!store)r=base;}
    }
    int orders[2]={-1,-1};unsigned first_order=n-(cmp?2:1);
    for(unsigned i=first_order;i<n;i++){
        if(!fe_is_integer(args[i]->type))fe_error(args[i]->loc,"atomic memory order must be integer");
        if(flavor!=ATOMIC_C)orders[i-first_order]=gnu_atomic_order(p,args[i]);
        args[i]=p_convert(args[i],sint());
    }
    if(gnu_n)gnu_validate_atomic_orders(args,first_order,orders,load,store,cmp);
    if(wide_runtime)return gnu_atomic_wide_call(op,gnu_n?name:op.text+9,width!=0,r,args,n,cmp);
    for(unsigned i=1;i<n;i++)args[i-1]->next=args[i];
    Expr *e=mk(X_ATOMIC,r,op.loc,args[0],NULL);e->int_bytes=name;
    e->integer=(gnu_fetch?FE_ATOMIC_GNU_FETCH:0)|(flavor==ATOMIC_GNU_FETCH_NEW?FE_ATOMIC_FETCH_NEW:0);
    return e;
}
static Expr *gnu_sync_builtin(Parser *p,Tok op,const FeSyncBuiltin *builtin,unsigned width){
    p_expect(p,"(");Expr *args[3]={0};
    for(unsigned i=0;i<builtin->operands;++i){if(i)p_expect(p,",");args[i]=p_value(p_assignment(p));}
    /* GCC accepts a historical optional list of protected variables but
       ignores it without evaluation. __sync_synchronize takes no operands. */
    if(!width&&builtin->operands)while(p_accept(p,","))(void)p_assignment(p);
    p_expect(p,")");
    FeSyncKind kind=builtin->kind;
    Type *r=fe_basic(TY_VOID,0);
    uint64_t flags=0;
    if(kind!=FE_SYNC_FENCE){
        if(width)args[0]=gnu_sized_atomic_pointer(args[0],width,true);
        Type *object=ptr(args[0]->type)?args[0]->type->base:NULL;
        if(!object||object->is_const||object->incomplete||
           (!fe_is_integer(object)&&!ptr(object))||fe_is_bool(object)||
           (object->size!=1&&object->size!=2&&object->size!=4&&object->size!=8)||
           (object->kind==TY_INT&&object->bits!=object->size*8)||
           object->align<object->size||atomic_underaligned_address(args[0],object->size))
            fe_error(args[0]->loc,"GNU sync requires naturally aligned writable integer or pointer storage");
        Type *value=fe_ast_alloc(sizeof(*value));*value=*object;
        value->is_atomic=value->is_const=value->is_volatile=value->is_restrict=false;
        bool fetch=kind==FE_SYNC_FETCH||kind==FE_SYNC_FETCH_NEW;
        for(unsigned i=1;i<builtin->operands;++i){
            if(ptr(value)){
                if(!fe_is_integer(args[i]->type)&&!ptr(args[i]->type)&&!nullvalue(args[i]))
                    fe_error(args[i]->loc,"GNU sync pointer operation requires an integer or pointer operand");
                args[i]=p_convert(args[i],fetch?usize():value);
            }else args[i]=assign_in(p,args[i],value);
        }
        if(kind==FE_SYNC_RELEASE)args[0]->next=p_convert(integer(op.loc,usize(),0),value);
        else{
            for(unsigned i=1;i<builtin->operands;++i)args[i-1]->next=args[i];
            r=kind==FE_SYNC_BOOL_CAS?fe_basic(TY_BOOL,1):value;
        }
        if(fetch)flags=FE_ATOMIC_GNU_FETCH|(kind==FE_SYNC_FETCH_NEW?FE_ATOMIC_FETCH_NEW:0);
    }
    Expr *e=mk(X_ATOMIC,r,op.loc,args[0],NULL);e->int_bytes=builtin->op;e->integer=flags;
    return e;
}


static Expr *gnu_atomic_generic(Parser *p,Tok op){
    bool load=fe_eq(op,"__atomic_load"),store=fe_eq(op,"__atomic_store");
    bool cmp=fe_eq(op,"__atomic_compare_exchange");
    unsigned n=load||store?3:cmp?6:4,first_order=n-(cmp?2:1);
    Expr *args[6]={0};
    p_expect(p,"(");
    for(unsigned i=0;i<n;++i){if(i)p_expect(p,",");args[i]=p_value(p_assignment(p));}
    p_expect(p,")");
    unsigned buffers=load||store?2:3;
    unsigned width=0;
    bool native=true;
    for(unsigned i=0;i<buffers;++i){
        Type *t=ptr(args[i]->type)?args[i]->type->base:NULL;
        if(!t||t->kind==TY_VOID||t->kind==TY_FN||t->incomplete||p_is_vm(t)||!t->size)
            fe_error(args[i]->loc,"generic atomic argument must point to a complete fixed-size object");
        if((!i&&!load)||(i==1&&(load||cmp))||(i==2&&!cmp)){
            if(t->is_const)fe_error(args[i]->loc,"generic atomic destination is read-only");
        }
        if(!i)width=t->size;
        else if(t->size!=width)fe_error(args[i]->loc,"generic atomic buffer has the wrong size");
        if(t->align<width||atomic_underaligned_address(args[i],width))native=false;
    }
    Type *r=fe_basic(cmp?TY_BOOL:TY_VOID,cmp?1:0);
    if(cmp)args[3]=assign_in(p,args[3],r);
    int orders[2]={-1,-1};
    for(unsigned i=first_order;i<n;++i){
        if(!fe_is_integer(args[i]->type))fe_error(args[i]->loc,"atomic memory order must be integer");
        orders[i-first_order]=gnu_atomic_order(p,args[i]);
        args[i]=p_convert(args[i],sint());
    }
    gnu_validate_atomic_orders(args,first_order,orders,load,store,cmp);
    if(native&&(width==1||width==2||width==4||width==8)){
        for(unsigned i=1;i<n;++i)args[i-1]->next=args[i];
        Expr *e=mk(X_ATOMIC,r,op.loc,args[0],NULL);
        e->int_bytes=load?"generic_load":store?"generic_store":cmp?"generic_compare_exchange":"generic_exchange";
        e->integer=width;
        return e;
    }
    /* GCC's libatomic fallback is a byte-size ABI, even for an aggregate
       with internal padding. The fallback implements strong compare-and-
       exchange and takes no weak parameter. Evaluate that argument once
       anyway, as part of the desired pointer argument. */
    Type *v=fe_basic(TY_VOID,0),*pt=fe_ptr(v),*count=usize();
    Type *types[6]={count,pt,pt,NULL,NULL,NULL};
    Expr *start=integer(op.loc,count,width),**tail=&start->next;
    for(unsigned i=0,k=1;i<n;++i){
        if(cmp&&i==3)continue;
        Expr *e=args[i];
        if(i<buffers){
            types[k++]=pt;
            e=p_convert(e,pt);
            if(cmp&&i==2)e=mk(X_COMMA,pt,e->loc,p_convert(args[3],v),e);
        }else types[k++]=sint();
        *tail=e;tail=&e->next;
    }
    Expr *target=library_designator(op,op.text,r,types,n+1-cmp,false);
    return mk(X_CALL,r,op.loc,target,start);
}
#include "expr_bit_intrinsics.inc"
#include "expr_overflow.inc"
#include "expr_memory.inc"
static Expr *object_size_builtin(Parser *,Tok);
static Expr *cursor_operand(Parser *p){
    Expr *e=p_value(p_assignment(p));Type *t=fe_builtin_va_list();
    if(e->type->kind!=TY_PTR || !fe_types_compatible(e->type->base,t->base,true))
        fe_error(e->loc,"expected a SysV va_list cursor");
    return e;
}
/* C23 does not evaluate the optional va_start tail. It can contain
   preprocessing tokens that are not even a valid C expression. */
static void c23_va_start_tail(Parser *p,Tok t){
    bool warn=!p->options||!p->options->no_warn_varargs;
    Tok first=p_peek(p);
    if(first.kind==T_IDENT){
        p_next(p);
        if(fe_eq(p_peek(p),")")){
            if(!warn)return;
            Var *last=fe_var_definition_type(p->function)->params;
            while(last&&last->next)last=last->next;
            if(!last||p_lookup(p,first.text)!=last)
                fe_warn(t.loc,"optional second parameter of 'va_start' not last named argument [-Wvarargs]");
            else if(last->parameter_register)
                fe_warn(t.loc,"undefined behavior when second parameter of 'va_start' is declared with 'register' storage [-Wvarargs]");
            return;
        }
    }
    unsigned depth=0;
    for(;;){
        Tok v=p_peek(p);
        if(v.kind==T_EOF)fe_error(t.loc,"unterminated va_start argument list");
        if(fe_eq(v,")")){if(!depth)break;--depth;}
        else if(fe_eq(v,"("))++depth;
        p_next(p);
    }
    if(warn)fe_warn(t.loc,"'va_start' macro used with additional arguments other than identifier of the last named argument [-Wvarargs]");
}
static Expr *va_builtin(Parser *p,Tok t,ExprKind k) {
    p_expect(p,"(");
    bool c23_start=fe_eq(t,"__builtin_c23_va_start");
    if(c23_start&&fe_eq(p_peek(p),")"))fe_error(t.loc,"expected expression before ')' token");
    Expr *a=cursor_operand(p),*b=NULL;
    Type *result=fe_basic(TY_VOID,0);
    if(k==X_VA_START){
        if(!p->function || !p->function->type->vararg)
            fe_error(t.loc,"va_start is allowed only in variadic functions");
        if(p_accept(p,",")){
            if(c23_start)c23_va_start_tail(p,t);
            else (void)p_assignment(p); /* No evaluation of the last formal. */
        }else if(!(p->options&&p->options->c23)&&!c23_start)
            fe_error(t.loc,"legacy va_start requires the last named parameter");
    }else if(k==X_VA_COPY){p_expect(p,",");b=cursor_operand(p);}
    else if(k==X_VA_ARG){
        p_expect(p,",");result=p_typename(p);
        if(result->kind==TY_POSIT)fe_error(t.loc,"posit is not supported in variadic arguments");
        if(result->incomplete||result->kind==TY_VOID||result->kind==TY_FN||result->kind==TY_ARRAY)
            fe_error(t.loc,"va_arg requires a complete, non-array object type");
    }
    p_expect(p,")");return mk(k,result,t.loc,a,b);
}
static Expr *complex_projection(Expr *z,bool imaginary,SrcLoc at){
    Field *f=fe_ast_alloc(sizeof(*f));f->type=z->type->base;
    f->offset=imaginary?f->type->size:0;
    Expr *e=mk(X_FIELD,member_qualified(z->type,f->type),at,z,NULL);
    e->field=f;return e;
}
static bool constexpr_arithmetic(Expr *e);
static bool constant_signbit(Expr *e){
    if(e->type->bits==128){uint64_t lo,hi;p_quad_words(NULL,e,&lo,&hi);return (hi>>63)!=0;}
    if(e->type->bits==16)return (p_short_word(NULL,e,e->type->float_family==FE_FLOAT_BF16)>>15)!=0;
    uint64_t bits;uint16_t exponent;
    if(p_raw_real(e,&bits,&exponent))
        return e->type->bits==80?(exponent&0x8000)!=0:(bits>>(e->type->bits-1))!=0;
    /* p_const_real rounds to target precision, including underflow to a
       signed zero. The native front end uses the AMD64 extended format. */
    long double value=p_const_real(NULL,e);
    memcpy(&exponent,(const unsigned char *)&value+8,sizeof exponent);
    return (exponent&0x8000)!=0;
}
static unsigned constant_fpclass(Expr *e,FeFloatShape shape){
    unsigned width=e->type->bits;uint64_t lo=0,hi=0;uint16_t exp=0;
    if(width==16)lo=p_short_word(NULL,e,e->type->float_family==FE_FLOAT_BF16);
    else if(width==128)p_quad_words(NULL,e,&lo,&hi);
    else if(p_raw_real(e,&lo,&exp))hi=exp;
    else {
        Expr tmp={.type=e->type,.loc=e->loc};
        expr_set_real(&tmp,p_const_real(NULL,e));lo=tmp.integer;hi=tmp.real_exponent;
    }
    uint64_t word=shape.offset?hi:lo,ex=word&shape.exponent;
    bool frac=(word&shape.fraction)||(lo&shape.low_fraction);
    if(ex==shape.exponent)return frac?FE_FPNAN:FE_FPINF;
    if(ex)return FE_FPNORMAL;
    return frac?FE_FPSUBNORMAL:FE_FPZERO;
}
static Expr *fpclassify_builtin(Parser *p,Tok t){
    p_expect(p,"(");int32_t *table=fe_ast_alloc(FE_FPCOUNT*sizeof *table);
    for(unsigned j=0;j<FE_FPCOUNT;j++){
        Expr *v=p_value(p_assignment(p));
        if(!fe_is_integer(v->type)||!p_is_ice(v))
            fe_error(v->loc,"__builtin_fpclassify category must be an integer constant expression");
        table[j]=(int32_t)p_const(p,v);p_expect(p,",");
    }
    Expr *a=p_value(p_assignment(p));p_expect(p,")");
    FeFloatShape shape=fe_float_shape(a->type);
    if(a->type->kind!=TY_FLOAT||!shape.word_bits)
        fe_error(a->loc,"__builtin_fpclassify requires a supported real floating argument");
    if(constexpr_arithmetic(a))return integer(t.loc,sint(),table[constant_fpclass(a,shape)]);
    Expr *e=mk(X_FPCLASSIFY,sint(),t.loc,a,NULL);e->fpclasses=table;return e;
}
static uint64_t nan_payload(Parser *p,Tok t){
    Expr *e=p_assignment(p);
    if(e->kind!=X_STRING||e->type->base->size!=1)
        fe_error(t.loc,"NaN builtin requires a narrow string literal payload");
    const char *s=e->str_bytes,*end=s+e->len-1;
    unsigned radix=10;
    if(end-s>=2&&s[0]=='0'&&(s[1]=='x'||s[1]=='X')){radix=16;s+=2;
        if(s==end)fe_error(t.loc,"invalid NaN payload");}
    else if(s<end&&*s=='0')radix=8;
    uint64_t result=0;
    for(;s<end;s++){
        unsigned d=digit(*s);
        if(d>=radix)fe_error(t.loc,"invalid NaN payload");
        result=result*radix+d; /* target payload takes only low fraction bits */
    }
    return result;
}
/* AMD64 object masks are unioned over all possible members; only bits
   which are padding for every possible union member may be cleared. */
static void value_bits(unsigned char *mask,size_t start,size_t n) {
    for(size_t j=start;j<start+n;++j)mask[j/8]|=1u<<(j%8);
}
static void padding_mask(Type *t,unsigned char *mask,size_t start,bool *vol,SrcLoc at) {
    *vol|=t->is_volatile;
    if(t->incomplete||t->is_atomic||fe_type_vla_count(t))
        fe_error(at,"clear_padding requires complete fixed-size non-atomic members");
    if(t->kind==TY_ARRAY){
        if(!t->base->size)return;
        for(size_t j=0;j<t->count;++j)padding_mask(t->base,mask,start+j*t->base->size*8,vol,at);
    }else if(aggregate(t)){
        for(Field *f=t->fields;f;f=f->next){
            size_t field=start+f->offset*8;
            if(f->bit_width){
                if(f->name)value_bits(mask,field+f->bit_offset,f->bit_width);
                *vol|=f->type->is_volatile;
            }else if(f->name||aggregate(f->type)){
                padding_mask(f->type,mask,field,vol,at);
            }
        }
    }else if(t->kind==TY_COMPLEX){
        padding_mask(t->base,mask,start,vol,at);
        padding_mask(t->base,mask,start+t->base->size*8,vol,at);
    }else if(fe_is_integer(t)||t->kind==TY_FLOAT||t->kind==TY_PTR||t->kind==TY_NULLPTR){
        size_t bits=(t->kind==TY_BOOL||t->kind==TY_PTR||t->kind==TY_NULLPTR)?t->size*8:t->bits;
        value_bits(mask,start,bits);
    }else fe_error(at,"clear_padding unsupported object representation");
}
/* Consult the preprocessor's invocation range without rewriting
   diagnostics, #line directives or include resolution. */
static Expr *source_builtin(Parser *p,Tok t,const char *s){
    const char *text=NULL;
    if((s[0]=='L'&&!strcmp(s,"LINE"))||(s[0]=='C'&&!strcmp(s,"COLUMN"))){
        p_expect(p,"(");p_expect(p,")");
        unsigned line=fe_token_expansion_column(&t)?fe_token_expansion_line(&t):t.loc.line;
        unsigned column=fe_token_expansion_column(&t)?fe_token_expansion_column(&t):t.loc.column;
        return integer(t.loc,fe_integer(32,true,3),s[0]=='L'?line:column);
    }
    const char *path=t.loc.path?t.loc.path:"";
    if(s[0]=='F'){
        if(!strcmp(s,"FILE"))text=fe_macro_path(p->options,path);
        else if(!strcmp(s,"FILE_NAME"))text=fe_macro_path(p->options,fe_source_basename(path));
        else if(!strcmp(s,"FUNCTION"))text=p->function?p->function->name:"";
        else return NULL;
    }else return NULL;
    p_expect(p,"(");p_expect(p,")");
    size_t n=strlen(text)+1;
    Type *ch=fe_char(p->options&&p->options->plain_char_unsigned);
    Expr *e=mk(X_STRING,array(ch,n),t.loc,NULL,NULL);e->str_bytes=text;e->len=n;
    /* These expressions have pointer type, unlike a spelled string
       literal used to infer and initialize a character array directly. */
    return p_value(e);
}
#include "expr_has_attribute.inc"

#include "string_builtin.h"
#include "math_builtin.h"

/* An explicit library builtin designates the ABI symbol without inserting
 * a declaration in C scope. Normal postfix calls handle argument checks,
 * conversions and (where applicable) promotions through the prototype. */
static Expr *library_designator(Tok t,const char *symbol,Type *result,
                                Type *const *args,size_t count,bool vararg){
    Type *fn=fe_basic(TY_FN,0);
    fn->base=result;fn->prototype=true;fn->vararg=vararg;
    Var **link=&fn->params;
    for(size_t i=0;i<count;++i){
        Var *param=fe_ast_alloc(sizeof(*param));
        *param=(Var){.kind=V_OBJECT,.type=args[i],.loc=t.loc};
        *link=param;link=&param->next;
    }
    Var *callee=fe_ast_alloc(sizeof(*callee));
    *callee=(Var){.kind=V_FUNCTION,.name=t.text,
                  .type=fn,.loc=t.loc,.external=true};
    if(symbol)fe_var_rare_ensure(callee)->asm_name=symbol;
    Expr *e=mk(X_VAR,fn,t.loc,NULL,NULL);e->var=callee;return e;
}

static Type *conditional_pointee(Type *a,Type *b,bool array_quals);
static bool branchless_choice_selectable(const Type *t){
    if(!t)return false;
    if(t->kind==TY_BOOL||t->kind==TY_ENUM||t->kind==TY_PTR)return true;
    if(t->kind==TY_INT)return t->bits<=64;
    if(t->kind==TY_FLOAT)return t->bits==32||t->bits==64;
    return false;
}
static Expr *branchless_choice_builtin(Parser *p,Tok t){
    p_expect(p,"(");
    Expr *cond=p_value(p_assignment(p));
    p_expect(p,",");
    Expr *a=p_value(p_assignment(p));
    p_expect(p,",");
    Expr *b=p_value(p_assignment(p));
    p_expect(p,")");
    if(!fe_has_truth(cond->type))
        fe_error(cond->loc,"branchless choice condition must be scalar");
    Type *l=a->type,*r=b->type,*res=NULL;
    if(arith(l)&&arith(r)){
        if(!branchless_choice_selectable(l)||!branchless_choice_selectable(r))
            fe_error(t.loc,"branchless choice requires selectable scalar or pointer arms");
        a=promote(a);b=promote(b);res=fe_usual(a->type,b->type);
        if(!branchless_choice_selectable(res))
            fe_error(t.loc,"branchless choice result type is not selectable");
    }else if(ptr(l)&&nullvalue(b)){
        res=l;
    }else if(ptr(r)&&nullvalue(a)){
        res=r;
    }else if(ptr(l)&&ptr(r)){
        if(pointer_space_conflict(l->base,r->base))
            fe_error(t.loc,"branchless choice arms point to disjoint address spaces");
        bool array_quals=!p->options||p->options->gnu||p->options->c23;
        Type *base=conditional_pointee(l->base,r->base,array_quals);
        if(base)res=fe_ptr(base);
    }
    if(!res){
        if(!branchless_choice_selectable(l)||!branchless_choice_selectable(r))
            fe_error(t.loc,"branchless choice requires selectable scalar or pointer arms");
        fe_error(t.loc,"incompatible types in branchless choice");
    }
    Expr *e=mk(X_BRANCHLESS_CHOICE,res,t.loc,cond,p_convert(a,res));
    e->c=p_convert(b,res);
    return e;
}

static Expr *expect_builtin(Parser *p,Tok t,bool with_probability){
    p_expect(p,"(");Expr *e=assign_in(p,p_assignment(p),sword());p_expect(p,",");
    Expr *hint=assign_in(p,p_assignment(p),sword());
    long double probability=0.9L; /* GCC default. Not a measured profile. */
    if(with_probability){
        p_expect(p,",");Expr *prob=p_value(p_assignment(p));
        if(!constexpr_arithmetic(prob))
            fe_error(prob->loc,"__builtin_expect_with_probability requires a constant floating-point probability");
        probability=p_const_real(p,p_convert(prob,fe_basic(TY_FLOAT,64)));
        if(!(probability>=0 && probability<=1))
            fe_error(prob->loc,"__builtin_expect_with_probability probability is outside [0.0, 1.0]");
    }
    p_expect(p,")");
    if(p_is_ice(e))return e; /* Preserve constant-expression status. */
    if(!p_is_ice(hint))return mk(X_COMMA,sword(),t.loc,hint,e);
    uint64_t expected=p_const(p,hint);
    const Expr *v=e;
    while(v->kind==X_CAST&&fe_is_integer(v->a->type)&&v->type->bits>=v->a->type->bits)v=v->a;
    bool boolean=v->type->kind==TY_BOOL||v->kind==X_NOT||v->kind==X_LOR||v->kind==X_LAND||
                 (v->kind>=X_LT&&v->kind<=X_NE);
    /* P(x==0) gives exact truth probability. For arbitrary nonzero values
       P(x==k) only lower-bounds P(x!=0); never predict false from it. */
    if(expected&&((boolean&&expected!=1)||(!boolean&&probability<=0.5L)))return e;
    if(!expected)probability=1.0L-probability;
    e->source_truth=1u+(unsigned)(probability*1000.0L+0.5L);
    return e;
}

static Type *air_vector_type(const Type *lane_src,unsigned bytes){
    Type *lane=fe_ast_alloc(sizeof(*lane));
    *lane=*lane_src;
    lane->is_const=lane->is_volatile=lane->is_restrict=lane->is_atomic=false;
    Type *r=fe_ast_alloc(sizeof(*r));
    r->kind=TY_VECTOR;r->base=lane;
    r->align=r->size=bytes;r->bits=8*bytes;
    r->count=r->bits/lane->bits;
    return r;
}
static bool air_vec_width(Parser *p,uint64_t bytes){
    return p->options&&p->options->target==FE_TARGET_X86_64&&
           !p->options->no_sse&&!p->options->no_sse2&&
           (bytes==16||(bytes==32&&p->options->march_avx2));
}

static bool air_vec_matches(const Type *a,const Type *b){
    return b->kind==TY_VECTOR&&a->size==b->size&&
           a->base->kind==b->base->kind&&a->base->size==b->base->size;
}

/* Private intrinsics use names, so the installed headers need no copy
   of the IR opcode numbers. Only expose operations supported by x64. */
static Expr *air_vec_builtin(Parser *p,Tok t,const char *s){
    static const struct { const char *name; AirVecLaneOp lane; } ops[]={
        {"add",AIR_LANE_FADD},{"sub",AIR_LANE_FSUB},{"mul",AIR_LANE_FMUL},
        {"div",AIR_LANE_FDIV},{"min",AIR_LANE_FMIN},{"max",AIR_LANE_FMAX},
        {"sqrt",AIR_LANE_FSQRT},{"and",AIR_LANE_AND},{"andnot",AIR_LANE_ANDN},
        {"or",AIR_LANE_OR},{"xor",AIR_LANE_XOR},{"unpacklo",AIR_LANE_UNPACKLO},
        {"unpackhi",AIR_LANE_UNPACKHI},{"shuffle",AIR_LANE_SHUFFLE},
        {"permute2f128",AIR_LANE_PERMUTE2F128},{"cmp",AIR_LANE_FCMP},
        {"blendv",AIR_LANE_BLENDV},
    };
    for(size_t n=0;n<sizeof ops/sizeof *ops;n++)if(!strcmp(s,ops[n].name)){
        AirVecLaneOp lane=ops[n].lane;
        p_expect(p,"(");
        Expr *a=p_value(p_assignment(p)),*b=NULL,*mask=NULL;
        if(lane!=AIR_LANE_FSQRT){p_expect(p,",");b=p_value(p_assignment(p));}
        if(lane==AIR_LANE_BLENDV){p_expect(p,",");mask=p_value(p_assignment(p));}
        uint64_t imm=0;
        if(lane==AIR_LANE_SHUFFLE||lane==AIR_LANE_PERMUTE2F128||lane==AIR_LANE_FCMP){
            p_expect(p,",");
            Expr *ie=p_assignment(p);
            if(!p_is_ice(ie)||(imm=const_value(p,ie))>(lane==AIR_LANE_FCMP?31u:255u))
                fe_error(ie->loc,"invalid immediate for __builtin_air_vec_%s",s);
        }
        p_expect(p,")");
        Type *v=a->type;
        if(v->kind!=TY_VECTOR||!air_vec_width(p,v->size)||v->base->kind!=TY_FLOAT||
           (v->base->size!=4&&v->base->size!=8)||(b&&!air_vec_matches(v,b->type))||
           (mask?(v->size!=32||!air_vec_matches(v,mask->type)):
                 !air_simd_lane_rr_valid(lane,v->size,v->base->size|(imm<<8),v->size)))
            fe_error(t.loc,"invalid vector operands for __builtin_air_vec_%s",s);
        Type *rt=fe_ast_alloc(sizeof(*rt));*rt=*v;
        rt->is_const=rt->is_volatile=rt->is_atomic=false;
        Expr *e=mk(mask?X_VECTOR_BLENDV:X_VECTOR_LANE,rt,t.loc,a,b);
        e->integer=lane|(imm<<8);e->c=mask;return e;
    }
    if(!strcmp(s,"splat")){
        p_expect(p,"(");
        Expr *be=p_assignment(p);
        if(!p_is_ice(be))fe_error(be->loc,"__builtin_air_vec_splat requires constant byte width");
        uint64_t bytes=const_value(p,be);
        p_expect(p,",");
        Expr *v=p_value(p_assignment(p));
        p_expect(p,")");
        bool ok_fp=v->type->kind==TY_FLOAT&&(v->type->bits==32||v->type->bits==64);
        bool ok_int=v->type->kind==TY_INT&&(v->type->bits==8||v->type->bits==16||v->type->bits==32||v->type->bits==64);
        if(!air_vec_width(p,bytes)||!(ok_fp||ok_int)||(bytes==16&&v->type->size<4))
            fe_error(t.loc,"invalid __builtin_air_vec_splat width or scalar type");
        Expr *e=mk(X_VECTOR_SPLAT,air_vector_type(v->type,bytes),t.loc,v,NULL);
        e->integer=v->type->size;return e;
    }
    if(!strcmp(s,"load")){
        p_expect(p,"(");
        Expr *ae=p_assignment(p);
        if(!p_is_ice(ae))fe_error(ae->loc,"__builtin_air_vec_load requires constant align flag");
        uint64_t aligned=const_value(p,ae);
        p_expect(p,",");
        Expr *be=p_assignment(p);
        if(!p_is_ice(be))fe_error(be->loc,"__builtin_air_vec_load requires constant byte width");
        uint64_t bytes=const_value(p,be);
        p_expect(p,",");
        Expr *ptr_e=p_value(p_assignment(p));
        p_expect(p,")");
        if(aligned>1||!air_vec_width(p,bytes)||!ptr(ptr_e->type)||
           ptr_e->type->base->is_volatile||ptr_e->type->base->is_atomic||ptr_e->type->base->address_space)
            fe_error(t.loc,"invalid __builtin_air_vec_load operands");
        Type *base=ptr_e->type->base;
        Type *rt=NULL;
        if(base->kind==TY_VECTOR&&base->size==bytes){
            rt=fe_ast_alloc(sizeof(*rt));*rt=*base;
            rt->is_const=rt->is_volatile=rt->is_atomic=false;
        }else if((base->kind==TY_FLOAT&&(base->bits==32||base->bits==64))||
                 (base->kind==TY_INT&&(base->bits==8||base->bits==16||base->bits==32||base->bits==64))){
            rt=air_vector_type(base,bytes);
        }else fe_error(ptr_e->loc,"unsupported pointer type for __builtin_air_vec_load");
        Expr *e=mk(X_VECTOR_LOAD,rt,t.loc,ptr_e,NULL);e->integer=aligned;return e;
    }
    if(!strcmp(s,"store")){
        p_expect(p,"(");
        Expr *ae=p_assignment(p);
        if(!p_is_ice(ae))fe_error(ae->loc,"__builtin_air_vec_store requires constant align flag");
        uint64_t aligned=const_value(p,ae);
        p_expect(p,",");
        Expr *ptr_e=p_value(p_assignment(p));
        p_expect(p,",");
        Expr *vec_e=p_value(p_assignment(p));
        p_expect(p,")");
        if(aligned>1||!ptr(ptr_e->type)||ptr_e->type->base->is_const||
           ptr_e->type->base->is_volatile||ptr_e->type->base->is_atomic||
           ptr_e->type->base->address_space||
           vec_e->type->kind!=TY_VECTOR||!air_vec_width(p,vec_e->type->size))
            fe_error(t.loc,"invalid __builtin_air_vec_store operands");
        Expr *e=mk(X_VECTOR_STORE,fe_basic(TY_VOID,0),t.loc,ptr_e,vec_e);
        e->integer=aligned;return e;
    }
    return NULL;
}

static bool integer_vector128(const Type *t){
    return t->kind==TY_VECTOR&&t->size==16&&t->base->kind==TY_INT;
}
static Type *vector_mask_type(Type *vector){
    unsigned n=vector->base->bits;
    Type *r=fe_ast_alloc(sizeof(*r));*r=*vector;
    r->base=fe_integer(n,false,n==8?1:n==16?2:n==32?3:4);
    r->align=16;r->uns=r->is_const=r->is_volatile=r->is_atomic=false;
    return r;
}
static Expr *vector_builtin(Parser *p,Tok t,ExprKind kind){
    p_expect(p,"(");Expr *a=p_value(p_assignment(p)),*b=NULL;
    if(kind!=X_VECTOR_MOVEMASK){p_expect(p,",");b=p_value(p_assignment(p));}
    p_expect(p,")");
    if(!integer_vector128(a->type))
        fe_error(a->loc,"x86 vector builtin requires a 128-bit integer vector");
    if(kind==X_VECTOR_MOVEMASK)return mk(kind,sint(),t.loc,a,NULL);
    if(kind==X_VECTOR_CMP){
        if(!integer_vector128(b->type)||a->type->base->bits!=16||b->type->base->bits!=16)
            fe_error(t.loc,"pcmpeqw128 requires two vectors of eight 16-bit integers");
        Expr *e=mk(kind,vector_mask_type(a->type),t.loc,a,b);e->integer=1;return e;
    }
    if(a->type->base->bits!=64||!fe_is_integer(b->type)||!p_is_ice(b))
        fe_error(t.loc,"psrldqi128 requires a 64-bit lane vector and an immediate");
    uint64_t bits,hi;p_const_words(p,b,&bits,&hi);
    if(hi||bits>2040||bits%8)fe_error(b->loc,"psrldqi128 immediate must encode an 8-bit byte count");
    Expr *e=mk(kind,a->type,t.loc,a,NULL);e->integer=bits/8;return e;
}
static Expr *x64_bmi_expr(Parser *p,Tok t,unsigned bmi){
    unsigned width=air_x64_bmi_width(bmi),op=air_x64_bmi_operation(bmi);
    unsigned isa=fe_x64_bmi_isa(bmi);
    /* At file scope, typeof/sizeof/_Generic can inspect the signature
       under the pragma without producing any machine instruction. */
    unsigned available=p->function?p->function->x64_isa:t.x64_isa;
    if(!(available&isa))
        fe_error(t.loc,"%s requires a function with #pragma GCC target(\"%s\")",t.text,
                 isa==FE_X64_BMI?"bmi":"bmi2");
    Type *word=fe_integer(width*8,true,width==2?2:width==4?3:5);
    p_expect(p,"(");Expr *a=assign_in(p,p_assignment(p),word),*b=NULL;
    if(op!=AIR_BMI_TZCNT){p_expect(p,",");b=assign_in(p,p_assignment(p),word);}
    p_expect(p,")");
    Expr *e=mk(X_X64_BMI,word,t.loc,a,b);e->integer=bmi;return e;
}
static Expr *x64_carry_expr(Parser *p,Tok t,unsigned carry){
    unsigned width=carry&15;
    Type *byte=fe_integer(8,true,1),*word=fe_integer(width*8,true,width==4?3:5);
    p_expect(p,"(");Expr *cf=assign_in(p,p_assignment(p),byte);p_expect(p,",");
    Expr *lhs=assign_in(p,p_assignment(p),word);p_expect(p,",");
    Expr *rhs=assign_in(p,p_assignment(p),word);p_expect(p,",");
    Expr *dst=p_value(p_assignment(p));p_expect(p,")");
    Type *output=word;
    if(!nullvalue(dst)){
        Type *base=ptr(dst->type)?dst->type->base:NULL;
        if(!base||base->is_const||base->is_atomic||base->address_space||
           (base->kind!=TY_VOID&&!compatible(base,word)))
            fe_error(dst->loc,"%s output requires a pointer to a writable compatible unsigned integer",t.text);
        if(base->is_volatile){output=fe_ast_alloc(sizeof(*output));*output=*word;output->is_volatile=true;}
    }
    dst=assign_in(p,dst,fe_ptr(output));
    cf->next=lhs;lhs->next=rhs;rhs->next=dst;
    Expr *e=mk(X_X64_CARRY,byte,t.loc,cf,NULL);e->of_type=output;e->integer=carry;return e;
}
static Expr *x64_flags_expr(Parser *p,Tok t,unsigned flags_mode){
    p_expect(p,"(");Type *word=fe_integer(64,true,5);Expr *a=NULL;
    if(flags_mode==2)a=assign_in(p,p_assignment(p),word);
    p_expect(p,")");return mk(X_X64_FLAGS,a?fe_basic(TY_VOID,0):word,t.loc,a,NULL);
}
/* Dispatch builtins with the "__builtin_ia32_" prefix already stripped. */
static Expr *ia32_builtin(Parser *p,Tok t,const char *s){
    const FeWmmOp *w=fe_wmm_find(s);
    if(w){
        unsigned isa=p->function?p->function->x64_isa:t.x64_isa;
        if(!p->options || p->options->target!=FE_TARGET_X86_64 || p->options->no_sse ||
           p->options->no_sse2 || !(isa&w->isa))
            fe_error(t.loc,"%s requires x86-64 SSE2 and the %s target option",
                     t.text,w->isa==FE_X64_AES?"aes":"pclmul");
        Expr *v[2]={0};
        unsigned imm=0;
        p_expect(p,"(");
        for(unsigned n=0;n<w->vectors;n++){
            if(n)p_expect(p,",");
            v[n]=p_value(p_assignment(p));
            Type *vt=v[n]->type;
            if(!integer_vector128(vt) || !compatible(vt->base,fe_integer(64,false,5)))
                fe_error(v[n]->loc,"%s requires a vector of two signed long long lanes",t.text);
        }
        if(w->immediate){
            p_expect(p,",");Expr *i=p_assignment(p);
            if(!fe_is_integer(i->type)||!p_is_ice(i))
                fe_error(i->loc,"%s requires an integer constant immediate",t.text);
            uint64_t lo,hi;p_const_words(p,i,&lo,&hi);
            if(hi||lo>255)fe_error(i->loc,"%s immediate must be in [0,255]",t.text);
            imm=(unsigned)lo;
        }
        p_expect(p,")");
        Expr *e=mk(X_X64_WMM,v[0]->type,t.loc,v[0],v[1]);
        e->integer=((unsigned)(w-fe_wmm_ops)<<8)|imm;return e;
    }
    switch(s[0]){
    case 'a':
    case 's':{
        unsigned carry=fe_x64_carry_suffix(s);
        return carry?x64_carry_expr(p,t,carry):NULL;
    }
    case 'b':{
        unsigned width,rank;
        FeBitOp bsr=fe_bit_ia32_suffix(s,&width,&rank);
        if(bsr)return bit_intrinsic_op(p,t,bsr,width,rank);
        unsigned bmi=fe_x64_bmi_suffix(s);
        return bmi?x64_bmi_expr(p,t,bmi):NULL;
    }
    case 'c':{
        unsigned crc_width=fe_x64_crc32_suffix(s);
        if(!crc_width)return NULL;
        if(!p->function||!(p->function->x64_isa&FE_X64_CRC32))
            fe_error(t.loc,"%s requires a function with #pragma GCC target(\"crc32\")",t.text);
        Type *state=fe_integer(crc_width==8?64:32,true,crc_width==8?5:3);
        Type *input=fe_integer(crc_width*8,true,crc_width==8?5:crc_width==4?3:crc_width==2?2:1);
        p_expect(p,"(");Expr *acc=assign_in(p,p_assignment(p),state);p_expect(p,",");
        Expr *value=assign_in(p,p_assignment(p),input);p_expect(p,")");
        Expr *e=mk(X_X64_CRC32,state,t.loc,acc,value);e->integer=crc_width;return e;
    }
    case 'm':
        if(strcmp(s,"movntdq"))return NULL;
        if(!p->options||p->options->no_sse||p->options->no_sse2)
            fe_error(t.loc,"__builtin_ia32_movntdq requires SSE2");
        p_expect(p,"(");Expr *dst=p_value(p_assignment(p));p_expect(p,",");
        Expr *source=p_value(p_assignment(p));p_expect(p,")");
        if(nullvalue(dst))dst=p_convert(dst,fe_ptr(fe_basic(TY_VOID,0)));
        Type *object=ptr(dst->type)?dst->type->base:NULL;
        Type *lane=fe_integer(64,false,5); /* GCC's V2DI: signed long long lanes. */
        if(!object||object->is_const||object->is_volatile||object->is_atomic||object->address_space||
           (object->kind!=TY_VOID&&(!integer_vector128(object)||!compatible(object->base,lane)))||
           !integer_vector128(source->type)||!compatible(source->type->base,lane))
            fe_error(t.loc,"__builtin_ia32_movntdq requires a writable V2DI or void pointer and a V2DI value");
        /* The caller must provide a 16-byte-aligned destination and issue
           any fence needed for observing the streaming store. */
        return mk(X_VECTOR_MOVNTDQ,fe_basic(TY_VOID,0),t.loc,dst,source);
    case 'p':{
        if(!strcmp(s,"pause")){
            p_expect(p,"(");p_expect(p,")");
            return mk(X_X64_PAUSE,fe_basic(TY_VOID,0),t.loc,NULL,NULL);
        }
        if(!strcmp(s,"pmovmskb128"))return vector_builtin(p,t,X_VECTOR_MOVEMASK);
        if(!strcmp(s,"pcmpeqw128"))return vector_builtin(p,t,X_VECTOR_CMP);
        if(!strcmp(s,"psrldqi128"))return vector_builtin(p,t,X_VECTOR_SHR_BYTES);
        unsigned bmi=fe_x64_bmi_suffix(s);
        return bmi?x64_bmi_expr(p,t,bmi):NULL;
    }
    case 'r':{
        FeX64Counter counter=fe_x64_counter_suffix(s);
        if(counter){
            p_expect(p,"(");Expr *a=NULL;
            if(counter==FE_X64_RDPMC)a=assign_in(p,p_assignment(p),sint());
            if(counter==FE_X64_RDTSCP)a=assign_in(p,p_assignment(p),fe_ptr(fe_integer(32,true,3)));
            p_expect(p,")");
            Expr *e=mk(X_X64_COUNTER,fe_integer(64,true,5),t.loc,a,NULL);e->integer=counter;return e;
        }
        unsigned rotate=fe_x64_rotate_suffix(s);
        if(rotate){
            unsigned width=rotate&3;
            Type *word=fe_integer(width*8,true,width);
            p_expect(p,"(");Expr *a=assign_in(p,p_assignment(p),word);p_expect(p,",");
            Expr *b=assign_in(p,p_assignment(p),sint());p_expect(p,")");
            Expr *e=mk(X_X64_ROTATE,word,t.loc,a,b);e->integer=rotate;return e;
        }
        unsigned flags_mode=fe_x64_flags_suffix(s);
        return flags_mode?x64_flags_expr(p,t,flags_mode):NULL;
    }
    case 't':{
        unsigned bmi=fe_x64_bmi_suffix(s);
        return bmi?x64_bmi_expr(p,t,bmi):NULL;
    }
    case 'w':{
        unsigned flags_mode=fe_x64_flags_suffix(s);
        return flags_mode?x64_flags_expr(p,t,flags_mode):NULL;
    }
    default:return NULL;
    }
}
static Expr *abs_builtin(Parser *p,Tok t,Type *type){
    p_expect(p,"(");Expr *a=assign_in(p,p_assignment(p),type);p_expect(p,")");
    if(p_is_ice(a)){
        FoldWord v=const_value(NULL,a),min=(FoldWord)1<<(type->bits-1);
        FoldSigned n=(FoldSigned)v;
        if(n!=-(FoldSigned)min)return integer(t.loc,type,(uint64_t)(n<0?-n:n));
    }
    return mk(X_ABS,type,t.loc,a,NULL);
}
static Expr *math_builtin_expr(Parser *p,Tok t,const char *s){
    unsigned math_width=0,math_arity=fe_math_builtin_suffix(s,&math_width);
    if(!math_arity)return NULL;
    /* long double hosted calls use the native libc ABI; a forced
       binary64 long double can use the equivalent double symbol. */
    const char *symbol=s;
    Type *f=math_width==80?fe_long_double(p->options):fe_basic(TY_FLOAT,math_width);
    if(math_width==80&&f->bits==64)symbol=fe_copy(symbol,strlen(symbol)-1);
    Type *args[]={f,f};return library_designator(t,symbol,f,args,math_arity,false);
}
static Expr *complex_part_builtin(Parser *p,Tok t,bool imag,unsigned width){
    p_expect(p,"(");Expr *a=p_value(p_assignment(p));p_expect(p,")");
    Type *out=width==80?fe_long_double(p->options):fe_basic(TY_FLOAT,width);
    if(a->type->kind==TY_COMPLEX){
        if(a->type->is_atomic)fe_error(t.loc,"native atomic complex projection is not implemented");
        /* Unlike GNU __real__/__imag__, builtins yield a value rather
           than an assignable component of the original object. */
        return mk(X_CAST,out,t.loc,complex_projection(a,imag,t.loc),NULL);
    }
    if(!arith(a->type))fe_error(t.loc,"complex component builtin requires an arithmetic argument");
    if(!imag)return mk(X_CAST,out,t.loc,a,NULL);
    return mk(X_COMMA,out,t.loc,a,mk(X_FLOAT,out,t.loc,NULL,NULL));
}
static Expr *float_special_builtin(Parser *p,Tok t,bool quiet,bool signaling,unsigned width){
    p_expect(p,"(");
    uint64_t payload=(signaling||quiet)?nan_payload(p,t):0;
    p_expect(p,")");
    Type *out=width==80?fe_long_double(p->options):fe_basic(TY_FLOAT,width);
    width=out->bits;
    unsigned fraction=width==32?23:width==64?52:63;
    uint64_t quiet_bit=UINT64_C(1)<<(fraction-1);
    payload&=quiet_bit-1;
    if(quiet)payload|=quiet_bit;
    if(signaling&&!payload)payload=quiet_bit>>1;
    Expr *e=mk(X_FLOAT,out,t.loc,NULL,NULL);
    e->real_raw=true;
    e->integer=payload|(width==32?UINT64_C(0x7f800000):
                        width==64?UINT64_C(0x7ff0000000000000):UINT64_C(1)<<63);
    e->real_hi=0;e->real_exponent=width==80?0x7fff:0;
    return e;
}
static Expr *setjmp_builtin(Parser *p,Tok t,bool jump){
    if(!p->function)fe_error(t.loc,"%s is only available in a function",t.text);
    p_expect(p,"(");
    Expr *buffer=p_value(p_assignment(p));
    if(buffer->type->kind!=TY_PTR||buffer->type->base->kind==TY_FN||
       buffer->type->base->address_space||(!jump&&buffer->type->base->is_const))
        fe_error(buffer->loc,"%s requires a%s generic object pointer",t.text,jump?"":" writable");
    if(jump){
        p_expect(p,",");Expr *value=p_assignment(p);uint64_t lo,hi;
        if(!fe_is_integer(value->type)||!p_is_ice(value))
            fe_error(value->loc,"__builtin_longjmp requires the integer constant 1");
        p_const_words(p,value,&lo,&hi);
        if(lo!=1||hi)fe_error(value->loc,"__builtin_longjmp requires the integer constant 1");
    }
    p_expect(p,")");
    return mk(jump?X_GNU_LONGJMP:X_GNU_SETJMP,jump?fe_basic(TY_VOID,0):sint(),t.loc,buffer,NULL);
}
static Expr *address_builtin(Parser *p,Tok t,bool ret){
    const char *which=ret?"return address":"frame address";
    if(!p->function)fe_error(t.loc,"%s is only available in a function",which);
    p_expect(p,"(");Expr *level=p_assignment(p);p_expect(p,")");
    if(!p_is_ice(level))fe_error(level->loc,"%s depth must be an integer constant",which);
    uint64_t depth,hi;p_const_words(p,level,&depth,&hi);
    if(hi||depth>UINT_MAX)fe_error(level->loc,"%s depth must be nonnegative and representable",which);
    Expr *e=mk(ret?X_RETURN_ADDRESS:X_FRAME_ADDRESS,fe_ptr(fe_basic(TY_VOID,0)),t.loc,NULL,NULL);
    e->integer=depth;return e;
}
static Expr *va_arg_builtin(Parser *p,Tok t){
    if(p->options&&p->options->target!=FE_TARGET_X86_64)
        fe_error(t.loc,"direct va_arg builtin is not supported for this target; use va_arg from <stdarg.h>");
    return va_builtin(p,t,X_VA_ARG);
}
static Expr *unreachable_or_trap_builtin(Parser *p,Tok t,bool is_trap){
    p_expect(p,"(");p_expect(p,")");
    ExprKind kind=p->options->distinct_unreachable&&!is_trap
                   ?X_SOURCE_UNREACHABLE:X_UNREACHABLE;
    Expr *u=mk(kind,fe_basic(TY_VOID,0),t.loc,NULL,NULL);
    u->integer=is_trap?1:0;
    return u;
}
/* Dispatch builtins with the "__builtin_" prefix already stripped. */
static Expr *gnu_builtin(Parser *p,Tok t,const char *s){
    unsigned width=0;
    switch(s[0]){
    case '_':
        if(!strcmp(s,"__clear_cache")){
            Type *v=fe_basic(TY_VOID,0),*address=fe_ptr(v);
            Type *args[]={address,address};
            return library_designator(t,CIR_X64_CLEAR_CACHE,v,args,2,false);
        }
        return NULL;
    case 'C':
    case 'F':
    case 'L':
        return source_builtin(p,t,s);
    case 'a':
        if(!strcmp(s,"abort")){
            /* The explicit spelling denotes the ABI function even with
               -fno-builtin or in a freestanding translation unit. */
            p_expect(p,"(");p_expect(p,")");
            return mk(X_ABORT,fe_basic(TY_VOID,0),t.loc,NULL,NULL);
        }
        if(!strcmp(s,"abs"))return abs_builtin(p,t,sint());
        if(!strcmp(s,"alloca")){
            p_expect(p,"(");Expr *n=assign_in(p,p_assignment(p),usize());p_expect(p,")");
            return mk(X_ALLOCA,fe_ptr(fe_basic(TY_VOID,0)),t.loc,n,NULL);
        }
        if(!strcmp(s,"assume_aligned")){
            Type *v=fe_basic(TY_VOID,0),*cv=fe_basic(TY_VOID,0);cv->is_const=true;
            p_expect(p,"(");Expr *ptr_arg=assign_in(p,p_assignment(p),fe_ptr(cv));
            p_expect(p,",");Expr *alignment=assign_in(p,p_assignment(p),usize());
            Expr *effects=alignment;
            if(p_accept(p,",")){
                Expr *offset=p_value(p_assignment(p));
                /* GCC's optional vararg accepts any scalar, but only an
                   integer can describe a meaningful byte offset. */
                if(!fe_is_integer(offset->type))
                    fe_error(offset->loc,"__builtin_assume_aligned offset must be integer");
                effects=mk(X_COMMA,offset->type,t.loc,alignment,offset);
            }
            p_expect(p,")");Type *result=fe_ptr(v);
            /* A valid hint returns its original pointer. Do not retain unsafe
               alignment assumptions; evaluating arguments remains mandatory.
               Arguments have no fixed relative evaluation order in C. */
            return mk(X_COMMA,result,t.loc,effects,p_convert(ptr_arg,result));
        }
        if(!strncmp(s,"air_",4)){
            if(!strcmp(s+4,"x86_imm")||!strcmp(s+4,"x86_immset")){
                p_expect(p,"(");Expr *e=p_assignment(p);p_expect(p,",");
                Expr *bound=p_assignment(p);p_expect(p,")");
                if(!fe_is_integer(e->type)||!p_is_ice(e)||!p_is_ice(bound))
                    fe_error(t.loc,"intrinsic requires an integer constant immediate");
                uint64_t max=const_value(p,bound);
                if(!strcmp(s+4,"x86_immset")){
                    uint64_t imm=const_value(p,e);
                    if(max>0xffff||imm>15||!(max&(1u<<imm)))
                        fe_error(t.loc,"unsupported immediate value for this intrinsic");
                }else if(max>255 || const_value(p,e)>max)
                    fe_error(t.loc,"intrinsic immediate is outside [0,%u]",(unsigned)max);
                return integer(t.loc,sint(),0);
            }
            if(!strcmp(s+4,"x86_require")){
                p_expect(p,"(");Expr *e=p_assignment(p);p_expect(p,")");
                if(!p_is_ice(e))fe_error(t.loc,"expected constant x86 target feature mask");
                uint64_t need=const_value(p,e);
                if(!need||p->options->target!=FE_TARGET_X86_64||p->options->no_sse||
                   (need & ~(uint64_t)p->options->x64_subfeatures)){
                    static const char *names[]={"sse2",
#define FE_X86_FEATURE(key, name, parent) name,
#include "../x86_extra_features.def"
#undef FE_X86_FEATURE
                    };
                    for(unsigned j=0;j<FE_XF_COUNT;j++)
                        if((need&(1u<<j))&&!(p->options->x64_subfeatures&(1u<<j)))
                            fe_error(t.loc,"intrinsic requires the %s target option",names[j]);
                    fe_error(t.loc,"intrinsic requires native x86 target features");
                }
                return integer(t.loc,sint(),0);
            }
            if(!strcmp(s+4,"va_kind")){
                p_expect(p,"(");Type *ty=p_typename(p);p_expect(p,")");
                if(ptr(ty)||ty->kind==TY_NULLPTR||(fe_is_integer(ty)&&ty->bits<=64))return integer(t.loc,sint(),0);
                if(ty->kind==TY_FLOAT)return integer(t.loc,sint(),ty->bits==80?2:1);
                if(fe_is_integer(ty)&&ty->bits<=128)return integer(t.loc,sint(),4u+(1u|(1u<<2)));
                if(aggregate(ty)){
                    CirType ct=cir_type(ty);
                    if(!ct.size)return integer(t.loc,sint(),3);
                    if(ct.flags&CIR_BY_MEMORY)return integer(t.loc,sint(),2);
                    if(ct.abi==CIR_ABI_SSE128)return integer(t.loc,sint(),1);
                    if(ct.abi)return integer(t.loc,sint(),4u+ct.abi);
                }
                fe_error(t.loc,"unsupported va_arg classification for this ABI");
            }
            /* Map the private legacy spelling to the same semantic operation so
               old preprocessed C remains usable. No output-mode-dependent parsing. */
            if(!strcmp(s+4,"llvm_va_arg"))return va_arg_builtin(p,t);
            if(!strncmp(s+4,"vec_",4))return air_vec_builtin(p,t,s+8);
            if(p->options&&p->options->posit_types){
                bool into_posit=false;
                unsigned posit_bits=fe_posit_repr_builtin_suffix(s,&into_posit);
                if(posit_bits){
                    p_expect(p,"(");Expr *a=p_value(p_assignment(p));p_expect(p,")");
                    Type *type=into_posit?fe_basic(TY_POSIT,posit_bits):fe_integer(posit_bits,true,posit_bits==32?3:4);
                    if(a->type->bits!=posit_bits||(into_posit?
                         a->type->kind!=TY_INT||!a->type->uns:a->type->kind!=TY_POSIT))
                        fe_error(a->loc,"posit representation builtin expects the matching %s",
                                 into_posit?"unsigned integer word":"posit type");
                    /* This conversion is a bit-preserving CIR identity, not a C cast. */
                    Expr *e=mk(X_CAST,type,t.loc,a,NULL);
                    e->posit_bits=true;
                    return e;
                }
            }
            return NULL;
        }
        return overflow_builtin(p,t,s);
    case 'b':
        if(!strcmp(s,"branchless_choice"))return branchless_choice_builtin(p,t);
        return bit_intrinsic(p,t,s);
    case 'c':
        if(!strncmp(s,"cimag",5)&&fe_float_width_suffix(s+5,&width))return complex_part_builtin(p,t,true,width);
        if(!strncmp(s,"creal",5)&&fe_float_width_suffix(s+5,&width))return complex_part_builtin(p,t,false,width);
        if(!strcmp(s,"complex")){
            p_expect(p,"(");Expr *re=p_value(p_assignment(p));p_expect(p,",");
            Expr *im=p_value(p_assignment(p));p_expect(p,")");
            if(re->type->kind!=TY_FLOAT||!compatible(re->type,im->type))
                fe_error(t.loc,"__builtin_complex requires two matching real floating operands");
            return mk(X_COMPLEX_VALUE,fe_complex(re->type),t.loc,re,im);
        }
        if(!strcmp(s,"clear_padding")){
            p_expect(p,"(");Expr *address=p_value(p_assignment(p));p_expect(p,")");
            Type *object=ptr(address->type)?address->type->base:NULL;
            if(object&&object->address_space)fe_error(t.loc,"clear_padding in an x86 named address space is unsupported");
            if(!object||object->incomplete||object->is_const||object->is_atomic)
                fe_error(t.loc,"clear_padding requires a pointer to a writable complete object");
            Expr *e=mk(X_CLEAR_PADDING,fe_basic(TY_VOID,0),t.loc,address,NULL);
            if(aggregate(object)||object->kind==TY_ARRAY||object->kind==TY_COMPLEX){
                /* Bound compile-time storage and bytewise masks for large objects. */
                if(object->size>65536)fe_error(t.loc,"clear_padding aggregate exceeds 65536 bytes");
                bool vol=false;
                unsigned char *mask=fe_ast_alloc(object->size);
                padding_mask(object,mask,0,&vol,t.loc);
                e->pad_mask=(const char *)mask;e->real_raw=vol;
            }else if(!fe_is_integer(object)&&object->kind!=TY_PTR&&object->kind!=TY_FLOAT)
                fe_error(t.loc,"clear_padding unsupported object representation");
            e->of_type=object;return e;
        }
        if(!strcmp(s,"choose_expr")){
            p_expect(p,"(");bool sel=const_value(p,p_assignment(p))!=0;p_expect(p,",");Expr *a=p_assignment(p);
            p_expect(p,",");Expr *b=p_assignment(p);p_expect(p,")");return sel?a:b;
        }
        if(!strcmp(s,"constant_p")){
            p_expect(p,"(");Expr *e=p_assignment(p);p_expect(p,")");return integer(t.loc,sint(),builtin_constant_form(e));
        }
        if(!strcmp(s,"c23_va_start"))return va_builtin(p,t,X_VA_START);
        return bit_intrinsic(p,t,s);
    case 'e':
        if(!strncmp(s,"expect",6)){
            if(!s[6])return expect_builtin(p,t,false);
            if(!strcmp(s+6,"_with_probability"))return expect_builtin(p,t,true);
            return NULL;
        }
        if(!strcmp(s,"extract_return_addr")){
            /* This native frontend targets x86-64 SysV, whose saved return
               address is already a code pointer (no tag or offset to strip). */
            p_expect(p,"(");
            Type *address=fe_ptr(fe_basic(TY_VOID,0));
            Expr *source=assign_in(p,p_assignment(p),address);
            p_expect(p,")");
            return mk(X_CAST,address,t.loc,source,NULL);
        }
        return NULL;
    case 'f':
        /* The explicit IEC 60559 operation rounds only once. Calling libm keeps
           its semantics on baseline targets without hardware FMA and does not
           authorize contraction of ordinary multiplication/addition. */
        if(!strncmp(s,"fma",3)&&(!s[3]||(s[3]=='f'&&!s[4]))){
            bool single=s[3]=='f';
            Type *fp=fe_basic(TY_FLOAT,single?32:64),*args[]={fp,fp,fp};
            Expr *e=library_designator(t,single?"fmaf":"fma",fp,args,3,false);
            e->var->ieee_fma_builtin=p->options&&p->options->no_math_errno&&
                (p->options->target==FE_TARGET_AARCH64||
                 p->options->target==FE_TARGET_RV64||
                 (p->options->target==FE_TARGET_X86_64&&
                  !p->options->no_sse));
            return e;
        }
        if(!strncmp(s,"fabs",4)&&fe_float_width_suffix(s+4,&width)){
            Type *f=width==80?fe_long_double(p->options):fe_basic(TY_FLOAT,width);
            p_expect(p,"(");Expr *a=assign_in(p,p_assignment(p),f);p_expect(p,")");
            if(constexpr_arithmetic(a)){
                Expr *r=mk(X_FLOAT,f,t.loc,NULL,NULL);
                uint64_t bits;uint16_t exp;
                if(p_raw_real(a,&bits,&exp)){r->integer=bits;r->real_hi=0;r->real_exponent=exp;r->real_raw=true;}
                else expr_set_real(r,p_const_real(NULL,a));
                if(f->bits==80)r->real_exponent&=0x7fff;
                else r->integer&=(UINT64_C(1)<<(f->bits-1))-1;
                return r;
            }
            return mk(X_FABS,f,t.loc,a,NULL);
        }
        if(!strcmp(s,"fpclassify"))return fpclassify_builtin(p,t);
        if(!strcmp(s,"frame_address"))return address_builtin(p,t,false);
        return bit_intrinsic(p,t,s);
    case 'h':
        if(!strcmp(s,"has_attribute"))return has_attribute_builtin(p,t);
        if(!strncmp(s,"huge_val",8)&&fe_float_width_suffix(s+8,&width))
            return float_special_builtin(p,t,false,false,width);
        return NULL;
    case 'i':
        if(!strncmp(s,"ia32_",5))return ia32_builtin(p,t,s+5);
        if(s[1]=='s'){
            unsigned relation=fe_quiet_cmp_suffix(s);
            if(relation){
                p_expect(p,"(");Expr *a=p_value(p_assignment(p));p_expect(p,",");
                Expr *b=p_value(p_assignment(p));p_expect(p,")");
                if((a->type->kind!=TY_FLOAT&&!fe_is_integer(a->type))||
                   (b->type->kind!=TY_FLOAT&&!fe_is_integer(b->type))||
                   (a->type->kind!=TY_FLOAT&&b->type->kind!=TY_FLOAT))
                    fe_error(t.loc,"ordered floating comparison requires real arithmetic operands with at least one floating operand");
                Type *common=fe_usual(promote(a)->type,promote(b)->type);
                a=p_convert(a,common);b=p_convert(b,common);
                if(common->bits<=80&&constexpr_arithmetic(a)&&constexpr_arithmetic(b)){
                    long double x=p_const_real(NULL,a),y=p_const_real(NULL,b);
                    bool unordered=x!=x||y!=y;
                    bool v=relation==FE_FCMP_UNORDERED?unordered:!unordered&&
                       (relation==FE_FCMP_GT?x>y:relation==FE_FCMP_GE?x>=y:
                        relation==FE_FCMP_LT?x<y:relation==FE_FCMP_LE?x<=y:x!=y);
                    return integer(t.loc,sint(),v);
                }
                Expr *e=mk(X_FP_QUIET_CMP,sint(),t.loc,a,b);
                /* RV64 ordered FLT/FLE signal quiet NaNs. Guard ordered
                   relations using quiet equality, while still observing an
                   sNaN in either operand. Other unproven targets and
                   binary128 helper calls use the conservative form too. */
                if(common->bits==128||(p->options&&p->options->target!=FE_TARGET_X86_64&&p->options->target!=FE_TARGET_AARCH64))
                    relation|=FE_FCMP_GUARD;
                /* GCC RV64 restores fflags after FLT/FLE; these four
                   ordered predicates do not raise invalid, even for sNaN.
                   Lessgreater/unordered still use FEQ and observe sNaNs. */
                if(p->options&&p->options->target==FE_TARGET_RV64&&
                   (relation&~FE_FCMP_GUARD)<=FE_FCMP_LE)
                    relation|=FE_FCMP_NAN_BITS;
                e->integer=relation;return e;
            }
            if(!strcmp(s+2,"inf")||!strcmp(s+2,"inf_sign")){
                p_expect(p,"(");Expr *a=p_value(p_assignment(p));p_expect(p,")");
                if(a->type->kind!=TY_FLOAT)fe_error(t.loc,"infinity test requires a real floating argument");
                unsigned w=a->type->bits;
                if(w!=32&&w!=64&&w!=80)
                    fe_error(t.loc,"unsupported floating format for infinity test");
                uint64_t bits;uint16_t exp;
                if(p_raw_real(a,&bits,&exp)){
                    bool neg=w==80?(exp>>15)!=0:(bits>>(w-1))!=0;
                    uint64_t mag=w==80?bits:bits&((UINT64_C(1)<<(w-1))-1);
                    bool inf=w==80?((exp&0x7fff)==0x7fff&&mag==(UINT64_C(1)<<63)):
                             mag==(w==32?UINT32_C(0x7f800000):UINT64_C(0x7ff0000000000000));
                    return integer(t.loc,sint(),inf?(neg?UINT64_MAX:1):0);
                }
                if(constexpr_arithmetic(a)){
                    long double x=p_const_real(NULL,a);
                    return integer(t.loc,sint(),isinf(x)?(signbit(x)?UINT64_MAX:1):0);
                }
                return mk(X_ISINF,sint(),t.loc,a,NULL);
            }
            if(!strcmp(s+2,"finite")){
                p_expect(p,"(");Expr *a=p_value(p_assignment(p));p_expect(p,")");
                if(a->type->kind!=TY_FLOAT)fe_error(t.loc,"__builtin_isfinite requires a real floating argument");
                unsigned w=a->type->bits;
                if(w!=32&&w!=64&&w!=80)
                    fe_error(t.loc,"unsupported floating format for __builtin_isfinite");
                uint64_t bits;uint16_t exponent;
                if(p_raw_real(a,&bits,&exponent)){
                    uint64_t mask=w==32?UINT32_C(0x7f800000):UINT64_C(0x7ff0000000000000);
                    bool finite=w==80?(exponent&0x7fff)!=0x7fff:(bits&mask)!=mask;
                    return integer(t.loc,sint(),finite);
                }
                if(constexpr_arithmetic(a))return integer(t.loc,sint(),isfinite(p_const_real(NULL,a)));
                return mk(X_ISFINITE,sint(),t.loc,a,NULL);
            }
            if(!strcmp(s+2,"nan")){
                p_expect(p,"(");Expr *a=p_value(p_assignment(p));p_expect(p,")");
                if(a->type->kind!=TY_FLOAT)fe_error(t.loc,"__builtin_isnan requires a real floating argument");
                if(a->type->bits!=32 && a->type->bits!=64 && a->type->bits!=80)
                    fe_error(t.loc,"unsupported floating format for __builtin_isnan");
                uint64_t bits;uint16_t exponent;
                if(p_raw_real(a,&bits,&exponent)){
                    bool nan=a->type->bits==32 ? (bits&UINT32_C(0x7fffffff))>UINT32_C(0x7f800000) :
                        a->type->bits==64 ? (bits&UINT64_C(0x7fffffffffffffff))>UINT64_C(0x7ff0000000000000) :
                        (exponent&0x7fff)==0x7fff && (bits&UINT64_C(0x7fffffffffffffff));
                    return integer(t.loc,sint(),nan);
                }
                if(a->kind==X_FLOAT){long double r=expr_get_real(a);return integer(t.loc,sint(),r!=r);}
                return mk(X_ISNAN,sint(),t.loc,a,NULL);
            }
            return NULL;
        }
        if(s[1]=='n'&&s[2]=='f'&&fe_float_width_suffix(s+3,&width))
            return float_special_builtin(p,t,false,false,width);
        return NULL;
    case 'l':
        if(!strcmp(s,"labs"))return abs_builtin(p,t,sword());
        if(!strcmp(s,"llabs"))return abs_builtin(p,t,fe_integer(64,false,5));
        if(!strcmp(s,"longjmp"))return setjmp_builtin(p,t,true);
        return math_builtin_expr(p,t,s);
    case 'm':{
        if(!strcmp(s,"malloc")){
            /* This explicit hosted library builtin is an ordinary external
               SysV call; the user need not have included a declaration. */
            Type *size=usize(),*result=fe_ptr(fe_basic(TY_VOID,0)),*fn=fe_basic(TY_FN,0);
            Var *param=fe_ast_alloc(sizeof(*param)),*callee=fe_ast_alloc(sizeof(*callee));
            *param=(Var){.kind=V_OBJECT,.type=size,.loc=t.loc};
            fn->base=result;fn->prototype=true;fn->params=param;
            *callee=(Var){.kind=V_FUNCTION,.name="malloc",.type=fn,.loc=t.loc,.external=true};
            p_expect(p,"(");Expr *n=assign_in(p,p_assignment(p),size);p_expect(p,")");
            Expr *target=mk(X_VAR,fn,t.loc,NULL,NULL);target->var=callee;
            return mk(X_CALL,result,t.loc,target,n);
        }
        /* Plain memchr uses the standalone's native first-match lowering below.
           Keep the hosted library fallback only for the two new GNU spellings. */
        if(!strcmp(s,"memrchr")){
            Type *v=fe_basic(TY_VOID,0),*cv=fe_basic(TY_VOID,0);cv->is_const=true;
            Type *args[]={fe_ptr(cv),sint(),usize()};
            return library_designator(t,s,fe_ptr(v),args,3,false);
        }
        Expr *memory=memory_builtin(p,t,s);if(memory)return memory;
        return overflow_builtin(p,t,s);
    }
    case 'n':
        if(s[1]=='a'&&s[2]=='n'){
            if(s[3]=='s'&&fe_float_width_suffix(s+4,&width))
                return float_special_builtin(p,t,false,true,width);
            if(fe_float_width_suffix(s+3,&width))
                return float_special_builtin(p,t,true,false,width);
            return NULL;
        }
        return math_builtin_expr(p,t,s);
    case 'o':
        if(!strcmp(s,"offsetof")){
            p_expect(p,"(");Type *ty=p_typename(p);p_expect(p,",");uint64_t off=0;Expr *dynamic=NULL;
            for(;;){
                Tok name=p_next(p);
                for(FieldPath *path=require_member(p,ty,name);path;path=path->next){
                    if(path->f->bit_width)fe_error(name.loc,"offsetof on bit-field");
                    off+=path->f->offset;ty=path->f->type;
                }
                while(p_accept(p,"[")){if(ty->kind!=TY_ARRAY)fe_error(name.loc,"offsetof member is not an array");
                    Expr *index=p_value(p_assignment(p));p_expect(p,"]");ty=ty->base;
                    if(!fe_is_integer(index->type))fe_error(index->loc,"offsetof index is not an integer");
                    if(p_is_ice(index)||!p->options||!p->options->gnu)off+=p_const(p,index)*ty->size;
                    else{
                        p_pedantic(p,index->loc,"nonconstant array index in offsetof");
                        Expr *term=mk(X_MUL,usize(),index->loc,p_convert(index,usize()),integer(index->loc,usize(),ty->size));
                        dynamic=dynamic?mk(X_ADD,usize(),index->loc,dynamic,term):term;
                    }
                }
                if(!p_accept(p,"."))break;
            }p_expect(p,")");
            Expr *fixed=integer(t.loc,usize(),off);
            return dynamic?mk(X_ADD,usize(),t.loc,dynamic,fixed):fixed;
        }
        if(!strcmp(s,"object_size"))return object_size_builtin(p,t);
        return NULL;
    case 'p':
        if(!strcmp(s,"printf")){
            Type *ch=fe_char(p->options&&p->options->plain_char_unsigned);
            ch->is_const=true;
            Type *args[]={fe_ptr(ch)};
            return library_designator(t,"printf",sint(),args,1,true);
        }
        if(!strcmp(s,"prefetch")){
            p_expect(p,"(");Expr *address=p_value(p_assignment(p));
            if(!ptr(address->type)&&!nullvalue(address))fe_error(address->loc,"prefetch address must be a pointer");
            unsigned rw=0,locality=3;
            for(unsigned arg=1;arg<=2&&p_accept(p,",");arg++){
                Expr *option=p_assignment(p);
                if(!fe_is_integer(option->type)||!p_is_ice(option))
                    fe_error(option->loc,"prefetch control argument must be an integer constant");
                uint64_t value=p_const(p,option);
                if(value>(arg==1?1u:3u))fe_error(option->loc,"prefetch control argument is out of range");
                if(arg==1)rw=(unsigned)value;else locality=(unsigned)value;
            }
            p_expect(p,")");
            if(ptr(address->type)&&address->type->base->address_space)
                fe_error(t.loc,"prefetch in an x86 named address space is unsupported");
            Type *v=fe_basic(TY_VOID,0);
            Expr *e=mk(X_PREFETCH,v,t.loc,p_convert(address,fe_ptr(v)),NULL);
            e->integer=(rw<<2)|locality;return e;
        }
        return bit_intrinsic(p,t,s);
    case 'r':
        if(!strcmp(s,"rawmemchr")){
            Type *v=fe_basic(TY_VOID,0),*cv=fe_basic(TY_VOID,0);cv->is_const=true;
            Type *args[]={fe_ptr(cv),sint(),usize()};
            return library_designator(t,s,fe_ptr(v),args,2,false);
        }
        if(!strcmp(s,"return_address"))return address_builtin(p,t,true);
        return NULL;
    case 's':{
        if(fe_signbit_suffix(s,&width)){
            p_expect(p,"(");Expr *a=p_value(p_assignment(p));p_expect(p,")");
            if(width){
                Type *f=width==80?fe_long_double(p->options):fe_basic(TY_FLOAT,width);
                if(width==128)f->float_family=128;
                a=assign_in(p,a,f);
            }
            if(a->type->kind!=TY_FLOAT||!fe_float_shape(a->type).word_bits)
                fe_error(t.loc,"__builtin_signbit requires a supported real floating argument");
            if(constexpr_arithmetic(a))return integer(t.loc,sint(),constant_signbit(a));
            return mk(X_SIGNBIT,sint(),t.loc,a,NULL);
        }
        if(!strcmp(s,"setjmp"))return setjmp_builtin(p,t,false);
        if(!strcmp(s,"strlen"))return memory_builtin(p,t,s);
        if(!strcmp(s,"stdc_first_leading_one"))return bit_intrinsic(p,t,s);
        const FeStringBuiltin *string=fe_string_builtin_suffix(s);
        if(string){
            bool uns=p->options&&p->options->plain_char_unsigned;
            /* strstr takes two const char pointers but returns char *. */
            Type *result=string->pointer_result?fe_ptr(fe_char(uns)):sint();
            Type *ch=fe_char(uns);ch->is_const=true;
            Type *input=fe_ptr(ch);
            Type *args[]={input,input,string->bounded?usize():NULL};
            return library_designator(t,string->symbol,result,args,string->bounded?3:2,false);
        }
        return overflow_builtin(p,t,s);
    }
    case 't':
        if(!strcmp(s,"trap"))return unreachable_or_trap_builtin(p,t,true);
        if(!strcmp(s,"types_compatible_p")){
            p_expect(p,"(");Type *l=p_typename(p);p_expect(p,",");Type *r=p_typename(p);p_expect(p,")");
            return integer(t.loc,sint(),fe_builtin_types_compatible(l,r));
        }
        return NULL;
    case 'u':
        if(!strcmp(s,"unreachable"))return unreachable_or_trap_builtin(p,t,false);
        return overflow_builtin(p,t,s);
    case 'v':
        if(s[1]!='a'||s[2]!='_')return NULL;
        if(!strcmp(s+3,"start"))return va_builtin(p,t,X_VA_START);
        if(!strcmp(s+3,"copy"))return va_builtin(p,t,X_VA_COPY);
        if(!strcmp(s+3,"end"))return va_builtin(p,t,X_VA_END);
        if(!strcmp(s+3,"arg"))return va_arg_builtin(p,t);
        return NULL;
    default:return NULL;
    }
}
static Expr *gnu_atomic_builtin(Parser *p,Tok t,const char *s){
    const char *op;
    unsigned width;
    switch(fe_atomic_suffix(s,&op,&width)){
    case FE_ATOMIC_FORM_N:return atomic_builtin(p,t,op,ATOMIC_GNU_N,width);
    case FE_ATOMIC_FORM_FETCH:return atomic_builtin(p,t,op,ATOMIC_GNU_FETCH,width);
    case FE_ATOMIC_FORM_FETCH_NEW:return atomic_builtin(p,t,op,ATOMIC_GNU_FETCH_NEW,width);
    case FE_ATOMIC_FORM_GENERIC:return gnu_atomic_generic(p,t);
    case FE_ATOMIC_FORM_LOCK_FREE:return gnu_atomic_lock_free(p,t);
    case FE_ATOMIC_FORM_CLEAR:return gnu_atomic_flag(p,t,true);
    case FE_ATOMIC_FORM_TEST_SET:return gnu_atomic_flag(p,t,false);
    default:return NULL;
    }
}
static Expr *sync_atomic_builtin(Parser *p,Tok t,const char *s){
    unsigned width;
    const FeSyncBuiltin *sync=fe_sync_suffix(s,&width);
    return sync?gnu_sync_builtin(p,t,sync,width):NULL;
}
static Expr *builtin(Parser *p,Tok t){
    if(t.text[1]!='_')return fe_eq(t,"_Generic")?generic(p,t):NULL;
    switch(t.text[2]){
    case 'b':
        if(!strcmp(t.text,"__branchless_choice"))return branchless_choice_builtin(p,t);
        return strncmp(t.text,"__builtin_",10)?NULL:gnu_builtin(p,t,t.text+10);
    case 'a':
        if(!strncmp(t.text,"__atomic_",9))return gnu_atomic_builtin(p,t,t.text+9);
        if(!strncmp(t.text,"__air_atomic_",13))return atomic_builtin(p,t,t.text+13,ATOMIC_C,0);
        return NULL;
    case 's':
        return strncmp(t.text,"__sync_",7)?NULL:sync_atomic_builtin(p,t,t.text+7);
    case 'f':
        if(strcmp(t.text+2,"func__"))return NULL;
        break;
    case 'F':
        if(strcmp(t.text+2,"FUNCTION__"))return NULL;
        break;
    case 'P':
        if(strcmp(t.text+2,"PRETTY_FUNCTION__"))return NULL;
        break;
    default:return NULL;
    }
    if(!p->function)fe_error(t.loc,"function name outside function");
    size_t n=strlen(p->function->name)+1;Type *ch=fe_char(p->options&&p->options->plain_char_unsigned);ch->is_const=true;
    Expr *e=mk(X_STRING,array(ch,n),t.loc,NULL,NULL);e->str_bytes=p->function->name;e->len=n;return e;
}
static Expr *primary(Parser *p){
    Tok t=p_next(p);
    if(fe_eq(t,"(")){
        if(fe_eq(p_peek(p),"{")){
            if(!p->function)fe_error(t.loc,"statement expression at file scope");
            if(!t.system_header)
                p_pedantic(p,t.loc,"ISO C forbids braced-groups within expressions");
            Stmt *block=p_stmt_expr_block(p);Stmt **tail=&block->body;
            while(*tail&&(*tail)->next)tail=&(*tail)->next;
            /* A label does not stop the final expression statement from
               producing the value of the enclosing GNU expression. */
            while(*tail&&(*tail)->kind==S_LABEL)tail=&(*tail)->body;
            Expr *val=NULL;if(*tail&&(*tail)->kind==S_EXPR){val=(*tail)->expr;*tail=NULL;}
            p_expect(p,")");Expr *e=mk(X_STMT_EXPR,val?val->type:fe_basic(TY_VOID,0),t.loc,val,NULL);
            e->statements=block->body;return e;
        }Expr *a=p_expr(p);p_expect(p,")");return a;}
    if(t.kind==T_NUMBER)return number(p,t);
    if(t.kind==T_STRING||t.kind==T_CHARACTER)return literal(p,t);
    if(t.kind==T_IDENT){
        if(aircc_posit_runtime_name(t.text))fe_error(t.loc,"identifier is reserved for the AIRcc posit runtime");
        if(t.text[0]=='_'){
            Expr *intrinsic=builtin(p,t);if(intrinsic)return intrinsic;
        }
        /* In earlier dialects these spellings use ordinary name lookup. */
        if(!p->options||p->options->c23){
            if(fe_eq(t,"true")||fe_eq(t,"false"))
                return integer(t.loc,fe_basic(TY_BOOL,8),fe_eq(t,"true"));
            if(fe_eq(t,"nullptr")){
                p_c11_compat(p,t.loc,"ISO C does not support 'nullptr' before C23");
                return integer(t.loc,fe_basic(TY_NULLPTR,64),0);
            }
        }
        Type *view=NULL;Var *v=p_lookup_view_hashed(p,t.text,fe_token_hash(&t),&view);
        if(v&&v->kind==V_AUTO_PENDING){
            fe_semantic_error(t.loc,"underspecified '%s' referenced in its initializer",t.text);
            return integer(t.loc,sint(),0);
        }
        if(!v&&p->options&&p->options->gnu&&p->options->standard_year<1999&&
           fe_eq(p_peek(p),"("))
            v=p_implicit_function(p,t,&view);
        if(!v||v->kind==V_TYPEDEF)fe_error(t.loc,"undeclared expression identifier '%s'",t.text);
        if(v->checking_constexpr_initializer)
            fe_semantic_error(t.loc,"underspecified '%s' referenced in its initializer",t.text);
        v->referenced=true;
        fe_attr_deprecated(p,fe_var_attrs(v),t);
        if(v->kind==V_ENUM)
            return integer_wide(t.loc,v->type,((FoldWord)v->enum_value_hi<<64)|v->enum_value);
        if(p->function&&fe_var_lexical_owner(p->function)&&v->local&&v->kind==V_OBJECT&&
           v->lexical_owner&&v->lexical_owner!=p->function){
            if(fe_var_register_name(v)||p_is_vm(v->type))
                fe_error(t.loc,"variably modified or fixed-register nested function capture is not supported");
            if(!fe_var_capture_slot(v))
                fe_var_rare_ensure(v)->capture_slot=++fe_var_rare_ensure(v->lexical_owner)->capture_count;
        }
        Expr *e=mk(X_VAR,view?view:v->type,t.loc,NULL,NULL);e->var=v;
        if(v->internal&&v->type->is_const)
            e->static_const_definition_seen=v->defined&&fe_var_initializer(v);
        return e;
    }
    fe_error(t.loc,"expected expression, found '%s'",t.text);
}
static bool gnu_empty_stride(Parser *p,Type *base){
    return p->options&&p->options->gnu&&!base->incomplete&&
        (aggregate(base)||base->kind==TY_ARRAY)&&!base->size;
}
static bool step_pointer(Parser *p,Type *t){
    if(!ptr(t))return false;
    Type *base=t->base;
    return base->size||p_is_vm(base)||gnu_empty_stride(p,base)||(p->options&&
        (base->kind==TY_VOID||(p->options->gnu&&base->kind==TY_FN)));
}
static void complex_incdec_extension(Parser *p,SrcLoc at){
    const FeOptions *o=p->options;
    if(!o||p->extension_expression||o->warn_c23_c2y<0)return;
    bool old_pedantic=!o->c2y&&(o->warn_pedantic||o->pedantic_errors);
    if(!old_pedantic&&o->warn_c23_c2y<=0)return;
    const char *msg="ISO C does not support '++' and '--' on complex types before C2Y";
    const char *group=o->warn_c23_c2y>0?"-Wc23-c2y-compat":"-Wpedantic";
    if(old_pedantic&&o->pedantic_errors)fe_semantic_error(at,"%s [%s]",msg,group);
    else fe_warn(at,"%s [%s]",msg,group);
}
static Expr *incdec(Parser *p,Expr *e,Tok t,bool pre){
    modifiable(e);
    if(e->type->kind==TY_COMPLEX){
        Type *component=e->type->base;
        if(e->type->is_atomic)fe_error(t.loc,"native atomic complex increment is not implemented");
        if(component->kind!=TY_FLOAT||(component->bits!=32&&component->bits!=64&&component->bits!=80))
            fe_error(t.loc,"native complex increment component width is not implemented");
        complex_incdec_extension(p,t.loc);
    }else if(!arith(e->type)&&!step_pointer(p,e->type))fe_error(t.loc,"invalid increment operand");
    if(ptr(e->type)&&e->type->base->kind==TY_VOID)
        p_pedantic(p,t.loc,"arithmetic on a void pointer is a GNU extension");
    return mk(fe_eq(t,"++")?(pre?X_PREINC:X_POSTINC):(pre?X_PREDEC:X_POSTDEC),e->type,t.loc,e,NULL);
}
static Expr *parameter_arg(Parser *p,Expr *x,const Var *param,Expr *callee,unsigned n){
    Type *t=param->type;
    if(!t->transparent_union){
        const char *name=callee->kind==X_VAR?callee->var->name:NULL;
        char context[256];
        if(name)snprintf(context,sizeof context,"passing argument %u of '%s'",n,name);
        else snprintf(context,sizeof context,"passing argument %u",n);
        Type *src=x->type;
        if(t->kind==TY_NULLPTR&&!nullvalue(x)){
            fe_semantic_error(x->loc,"incompatible type for %s",context);
            const char *actual=src->kind==TY_FLOAT?(src->bits==32?"float":src->bits==64&&!src->rank?"double":"long double"):
                fe_is_integer(src)?(src->bits==32&&!src->uns?"int":"integer type"):
                ptr(src)?"pointer type":"non-null-pointer type";
            fe_note(param->loc,"expected 'nullptr_t' but argument is of type '%s'",actual);
            return p_convert(x,t);
        }
        if(ptr(t)&&ptr(src)&&t->base->kind==TY_ARRAY&&src->base->kind==TY_ARRAY&&
           !array_assignable(t->base,src->base)){
            fe_semantic_error(x->loc,"%s from incompatible pointer type",context);
            return p_convert(x,t);
        }
        return assign_context(p,x,t,context);
    }
    Field *first=t->fields,*pointer=NULL,*fallback=NULL;
    if(compatible(t,x->type)){
        Expr *field=mk(X_FIELD,first->type,x->loc,x,NULL);
        field->field=first;
        return field;
    }
    for(Field *f=first;f;f=f->next){
        Type *m=f->type,*s=x->type;
        if(compatible(m,s)){
            if(f==first||m->kind!=TY_FLOAT)return p_convert(x,first->type);
            /* The caller passes the union object's representation using the
               first member's ABI. A numeric float-to-int conversion would
               lose the sign bit of -0.0, for example. Construct the selected
               member once, then read the first member for the ABI transfer. */
            Expr *init=mk(X_INIT_LIST,t,x->loc,p_convert(x,m),NULL);
            init->field=f;init->non_lvalue_initializer=true;
            Expr *repr=mk(X_FIELD,first->type,x->loc,init,NULL);
            repr->field=first;
            return repr;
        }
        if(!ptr(m))continue;
        if(!pointer)pointer=f;
        if(ptr(s)&&!(qual(s->base)&~qual(m->base))){
            if(compatible(m->base,s->base))return p_convert(x,first->type);
            if((m->base->kind==TY_VOID&&s->base->kind!=TY_FN)||
               (s->base->kind==TY_VOID&&m->base->kind!=TY_FN))fallback=f;
        }
    }
    if(fallback||(pointer&&nullvalue(x)))return p_convert(x,first->type);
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
        if (text[i] != '%') { ++i; continue; }
        if (text[i + 1] == '%') { i += 2; continue; }
        size_t j = i + 1;
        while (text[j] && strchr("-+ #0'", text[j])) ++j;
        bool width_star = false, precision_star = false;
        if (text[j] == '*') { width_star = true; ++j; }
        else while (text[j] >= '0' && text[j] <= '9') ++j;
        if (text[j] == '.') {
            ++j;
            if (text[j] == '*') { precision_star = true; ++j; }
            else while (text[j] >= '0' && text[j] <= '9') ++j;
        }
        while (text[j] && strchr("hljztL", text[j])) ++j;
        char conv = text[j];
        if (!conv) break;
        size_t value = arg + (width_star ? 1 : 0) + (precision_star ? 1 : 0);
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
        if (rewritten[i] != '%') { ++i; continue; }
        if (rewritten[i + 1] == '%') { i += 2; continue; }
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
            if (raw->kind == X_CAST && raw->a == literal) { raw->a = format; y = raw; }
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

static Expr *postfix(Parser *p,Expr *a){
    for(;;){Tok t=p_peek(p);
        /* Includes <: as an alternate spelling for [. */
        switch(t.text?t.text[0]:0){
        case '(': case '[': case '<': case '.': case '-': case '+': break;
        default: return a;
        }
        if(p_accept(p,"(")){
            bool nested=p_nested_designator(a);
            bool posit_direct=a->kind==X_VAR&&a->var->kind==V_FUNCTION&&fe_posit_signature(a->type);
            Expr *fn=posit_direct?p_convert(a,fe_ptr(a->type)):nested?decay(a):p_value(a);
            Type *ft=fn->type;if(ptr(ft))ft=ft->base;
            if(ft->kind!=TY_FN)fe_error(t.loc,"called expression is not a function");
            if(nested&&p_is_vm(ft->base)&&p->function!=fe_var_lexical_owner(a->var))
                fe_error(t.loc,"variably modified nested function result requires its declaring function");
            Expr *raw=NULL,**raw_tail=&raw;unsigned raw_count=0;
            if(!p_accept(p,")")){do{Expr *x=p_value(p_assignment(p));
                x->next=NULL;
                *raw_tail=x;raw_tail=&x->next;++raw_count;
            }while(p_accept(p,","));p_expect(p,")");}
            const char *callee=p->options&&p->options->posit_types&&
                a->kind==X_VAR&&a->var->kind==V_FUNCTION?a->var->name:NULL;
            if(callee&&!strcmp(callee,"printf")){
                Expr *rewritten=posit_printf_args(p,raw);
                if(rewritten)raw=rewritten;
            }
            unsigned posit_op=0,posit_arity=0;
            if(callee){
                static const struct {const char *name;unsigned op,arity;} math[]={
                    {"fabs",1,1},{"sqrt",2,1},{"trunc",3,1},{"floor",4,1},
                    {"ceil",5,1},{"round",6,1},{"fma",7,3}};
                for(unsigned i=0;i<sizeof math/sizeof math[0];++i)
                    if(!strcmp(callee,math[i].name)){posit_op=math[i].op;posit_arity=math[i].arity;}
            }
            bool posit_math=posit_op&&raw_count==posit_arity;
            Type *posit_type=NULL;
            for(Expr *x=raw;posit_math&&x;x=x->next){
                if(x->type->kind!=TY_POSIT)posit_math=false;
                else if(!posit_type)posit_type=x->type;
                else if(posit_type->bits!=x->type->bits)posit_math=false;
            }
            if(posit_math){
                Expr *x=raw,*y=x?x->next:NULL,*z=y?y->next:NULL;
                Expr *e=mk(X_POSIT_MATH,posit_type,t.loc,x,y);
                e->posit_op=(uint16_t)posit_op;
                if(z){e->c=z;z->next=NULL;}
                else if(y)y->next=NULL;
                else x->next=NULL;
                a=e;
                fe_attr_call(p,e,fn);
                continue;
            }
            Var *param=ft->prototype?ft->params:NULL;Expr *args=NULL,**tail=&args;unsigned arg_number=1;
            for(Expr *x=raw;x;){
                Expr *next=x->next;
                x->next=NULL;
                if(param){x=parameter_arg(p,x,param,a,arg_number++);param=param->next;}
                else if(ft->prototype&&!ft->vararg)fe_error(t.loc,"too many function arguments");
                else {
                    if(x->type->kind==TY_POSIT)fe_error(x->loc,"posit is not supported in variadic arguments");
                    x=promote(x);x=p_convert(x,fe_default_arg_type(x->type));
                }
                *tail=x;tail=&x->next;
                x=next;
            }
            if(param)fe_error(t.loc,"too few function arguments");
            bool ordinary_alloca=p->options&&p->options->gnu&&p->options->hosted&&
                !p->options->no_builtin_alloca&&a->kind==X_VAR&&
                a->var->kind==V_FUNCTION&&!strcmp(a->var->name,"alloca")&&
                !ft->ms_abi&&ft->prototype&&!ft->vararg&&ft->params&&!ft->params->next&&
                compatible(ft->params->type,usize())&&compatible(ft->base,fe_ptr(fe_basic(TY_VOID,0)));
            a=mk(X_CALL,ft->base,t.loc,fn,args);
            a->ordinary_alloca=ordinary_alloca;
            fe_attr_call(p,a,fn);
        }else if(p_accept(p,"[")){
            Expr *i=p_expr(p);p_expect(p,"]");
            if(a->type->kind==TY_VECTOR){
                i=p_value(i);
                if(!fe_is_integer(i->type))fe_error(t.loc,"vector index must be an integer");
                a=mk(X_INDEX,member_qualified(a->type,a->type->base),t.loc,a,promote(i));
                continue;
            }
            bool a_reg=a->type->kind==TY_ARRAY&&register_compound_object(a);
            bool i_reg=i->type->kind==TY_ARRAY&&register_compound_object(i);
            /* C2Y permits direct indexing without an observable address
               conversion. The unchecked cast is just internal lowering;
               the selected subobject still belongs to register storage. */
            if((a_reg!=i_reg) && (a_reg?fe_is_integer(i->type):fe_is_integer(a->type))){
                if(!p->options||!p->options->c2y)
                    p_pedantic(p,t.loc,"ISO C forbids subscripting 'register' array before C2Y");
                if(i_reg){Expr *sw=a;a=i;i=sw;}
                a=p_convert(a,fe_ptr(a->type->base)); i=p_value(i);
            }else {a=p_value(a);i=p_value(i);}
            if(!ptr(a->type)){Expr *sw=a;a=i;i=sw;}
            if(!ptr(a->type)||!fe_is_integer(i->type)||(!a->type->base->size&&!p_is_vm(a->type->base)&&!gnu_empty_stride(p,a->type->base)))fe_error(t.loc,"invalid indexing operands");
            a=mk(X_INDEX,a->type->base,t.loc,a,promote(i));
            a->register_compound=a_reg||i_reg;
        }else if(fe_eq(t,".")||fe_eq(t,"->")){
            p_next(p);if(fe_eq(t,"->")){a=p_value(a);if(!ptr(a->type))fe_error(t.loc,"arrow requires pointer");a=mk(X_DEREF,a->type->base,t.loc,a,NULL);}
            Tok name=p_next(p);
            for(FieldPath *path=require_member(p,a->type,name);path;path=path->next){
                Field *f=path->f;a=mk(X_FIELD,member_qualified(a->type,f->type),t.loc,a,NULL);a->field=f;
            }
        }else if(fe_eq(t,"++")||fe_eq(t,"--")){p_next(p);a=incdec(p,a,t,false);}
        else break;
    }return a;
}
/* A parenthesized type can start either a compound literal expression or
   sizeof(type). Retain its specifiers until the following brace decides. */
static Type *compound_or_cast_type(Parser *p,unsigned *sc){
    Type *base=p_typespec_literal(p,sc);
    const char *name=NULL;
    Type *t=p_declarator(p,base,&name,true);
    if(name)fe_error(p_peek(p).loc,"unexpected name in cast type");
    p_expect(p,")");
    return t;
}
/* A pointer to a VLA is variably modified but is not itself a VLA. */
static bool init_vla(Type *t){
    for(;t&&t->kind==TY_ARRAY;t=t->base)if(fe_type_vla_count(t))return true;
    return false;
}
static bool empty_braces(Parser *p){
    return fe_eq(p_peek(p),"{")&&p->pos+1<p->len&&fe_eq(p->toks[p->pos+1],"}");
}
/* Recover through the complete initializer after a constraint violation.
   No invalid VLA element count should reach the fixed-size designator code. */
static void discard_initializer(Parser *p){
    if(!p_accept(p,"{")){(void)p_assignment(p);return;}
    unsigned depth=1;
    while(depth){
        Tok t=p_next(p);
        if(t.kind==T_EOF)fe_error(t.loc,"unterminated array initializer");
        if(fe_eq(t,"{"))++depth;
        else if(fe_eq(t,"}"))--depth;
    }
}
static Expr *compound_literal(Parser *p,Type *t,unsigned sc,bool unevaluated){
    SrcLoc at=p_peek(p).loc;
    if(t->kind==TY_POSIT&&(p_file_scope(p)||(sc&(SC_STATIC|SC_TLS|SC_CONSTEXPR))))
        fe_error(at,"posit objects require non-atomic automatic storage in this experiment");
    if(sc){
        if(!p->options||!p->options->c23)
            p_pedantic(p,at,"ISO C forbids storage class specifiers in compound literals before C23");
        p_c11_compat(p,at,"ISO C forbids storage class specifiers in compound literals before C23");
    }
    unsigned allowed=SC_STATIC|SC_TLS|SC_CONSTEXPR|SC_REGISTER;
    if(sc&~allowed){
        fe_semantic_error(at,"expected a compound-literal type name without this storage class");
        sc&=allowed;
    }
    if(sc&SC_CONSTEXPR)sc&=~SC_TLS; /* Already diagnosed conflicting storage. */
    if((sc&SC_REGISTER)&&(sc&SC_STATIC)){
        fe_semantic_error(at,"multiple storage classes in declaration specifiers");
        sc&=~SC_REGISTER;
    }else if((sc&SC_REGISTER)&&(sc&SC_TLS)){
        fe_semantic_error(at,"'thread_local' used with 'register'");
        sc&=~SC_TLS;
    }
    if((sc&SC_REGISTER)&&p_file_scope(p)){
        fe_semantic_error(at,"file-scope compound literal specifies 'register'");
        sc&=~SC_REGISTER;
    }
    if((sc&SC_TLS)&&!(sc&SC_STATIC)&&!p_file_scope(p)){
        fe_semantic_error(at,"compound literal implicitly auto and declared 'thread_local'");
        sc&=~SC_TLS;
    }
    if(t->kind==TY_ARRAY&&t->incomplete&&empty_braces(p)&&
       p->options&&p->options->c23&&!p->extension_expression){
        if(p->options->pedantic_errors)
            fe_semantic_error(at,"array of unknown size with empty initializer [-Wpedantic]");
        else p_pedantic(p,at,"array of unknown size with empty initializer");
    }
    if(init_vla(t)){
        /* There is no variable-size storage for a compound literal in AIR.
           Reject rather than materializing an undersized temporary. */
        fe_semantic_error(at,"compound literal has variable size");
        discard_initializer(p);
        return postfix(p,zero(t,at));
    }
    if(t->address_space)fe_error(at,"address-space-qualified compound literal storage is unsupported");
    bool exact=(sc&SC_CONSTEXPR)!=0;
    if(exact){
        p_constexpr_qualifiers(t,at);
        if(p_is_vm(t))fe_semantic_error(at,"'constexpr' object has variably modified type");
        t=fe_constexpr_object_type(t);
        ++p->constexpr_initializer_depth;
    }
    bool static_duration=p_file_scope(p)||(sc&(SC_STATIC|SC_TLS));
    bool old_no_emit=p->no_emit_static_compound;
    p->no_emit_static_compound|=unevaluated;
    Expr *init=initializer(p,t,false,exact,static_duration,true);
    p->no_emit_static_compound=old_no_emit;
    if(exact){--p->constexpr_initializer_depth;p_check_constexpr(p,init);}
    if(t->kind==TY_ARRAY&&t->incomplete)t=init->type;
    /* Unevaluated affects runtime materialization, not the constraints
       attached to the literal's declared storage duration. */
    if(static_duration&&!exact&&!fe_check_compound_image(t,init))
        return postfix(p,mk(X_INVALID_LITERAL,t,at,NULL,NULL));
    if(static_duration)p_record_inline_storage(p,t,at,NULL);
    if(!unevaluated&&static_duration){
        static unsigned serial;
        char tmp[64];snprintf(tmp,sizeof(tmp),".c23.compound.%u",serial++);
        Var *v=fe_ast_alloc(sizeof(*v));*v=(Var){.kind=V_OBJECT,.name=fe_copy(tmp,strlen(tmp)),
            .type=t,.loc=at,.defined=true,.internal=true,.tls=!!(sc&SC_TLS),
            .is_constexpr=exact,.initializer=init,.next=p->globals};
        /* A nested literal can be referenced by an unevaluated static
           initializer's constant address without emitting its storage. */
        if(!old_no_emit)p->globals=v;
        Expr *ref=mk(X_VAR,t,at,NULL,NULL);ref->var=v;return postfix(p,ref);
    }
    if(init->kind!=X_INIT_LIST)init=mk(X_INIT_LIST,t,at,init,NULL);
    /* A fixed-size pointer compound literal can still have a variable
       array bound in its type. Associate that effect with the literal,
       so a fixed-size sizeof may discard it without evaluating it. */
    if(p_is_vm(t))init->of_type=t;
    init->constexpr_literal=exact;
    init->register_compound=!!(sc&SC_REGISTER);
    return postfix(p,init);
}
static Expr *unary_inner(Parser *p){
    Tok t=p_peek(p);
    /* Most operands are primaries. Only these first bytes can introduce
       unary operators (including named GNU extensions). */
    switch(t.text?t.text[0]:0){
    case '_': case 'a': case 's': case '+': case '-': case '~':
    case '!': case '&': case '*': break;
    default: return postfix(p,primary(p));
    }
    if(fe_eq(t,"__real")||fe_eq(t,"__real__")||fe_eq(t,"__imag")||fe_eq(t,"__imag__")){
        p_next(p);Expr *z=cast(p);
        if(z->type->kind!=TY_COMPLEX)fe_error(t.loc,"complex component selection requires a complex operand");
        return complex_projection(z,fe_eq(t,"__imag")||fe_eq(t,"__imag__"),t.loc);
    }
    if(p_accept(p,"&&")){
        if(!p->options||!p->function)fe_error(t.loc,"label address requires function scope");
        p_pedantic(p,t.loc,"taking the address of a label is non-standard");
        Tok label=p_next(p);if(label.kind!=T_IDENT)fe_error(label.loc,"expected label name");
        Expr *e=mk(X_LABEL_ADDR,fe_ptr(fe_basic(TY_VOID,0)),t.loc,NULL,NULL);
        e->label_name=p_use_label(p,label);e->var=p->function;return e;
    }
    if(fe_eq(t,"++")||fe_eq(t,"--")){
        p_next(p);size_t start=p->pos;
        if(p_accept(p,"(")&&p_is_type(p)){
            /* A compound literal is a postfix expression and can appear
               here. A cast alone cannot serve as the unary operand. */
            unsigned sc=0;Type *type=compound_or_cast_type(p,&sc);
            if(!fe_eq(p_peek(p),"{"))
                fe_error(t.loc,"prefix '%s' requires a modifiable lvalue, not a cast",t.text);
            return incdec(p,compound_literal(p,type,sc,false),t,true);
        }
        p->pos=start;
        return incdec(p,unary(p),t,true);
    }
    bool countof=fe_eq(t,"_Countof");
    if(countof||fe_eq(t,"sizeof")||fe_eq(t,"_Alignof")||fe_eq(t,"alignof")||fe_eq(t,"__alignof__")||fe_eq(t,"__alignof")){
        p_next(p);Type *ty=NULL;Expr *operand=NULL;
        if(p_accept(p,"(")){
            if(p_is_type(p)){
                unsigned sc=0;ty=compound_or_cast_type(p,&sc);
                if(fe_eq(p_peek(p),"{"))operand=compound_literal(p,ty,sc,true);
                else if(sc)fe_semantic_error(t.loc,"storage class specifier in '%s' (storage class not allowed in type name)",t.text);
            }else p->pos--;
        }
        if(!ty)operand=unary(p);
        if(operand)ty=operand->type;
        if(countof){
            const FeOptions *o=p->options;
            if(o&&!p->extension_expression){
                const char *legacy="'_Countof' is a C2y extension";
                const char *compat="'_Countof' is incompatible with C standards before C2y";
                if(!o->c2y&&o->pedantic_errors)fe_semantic_error(t.loc,"%s",legacy);
                else if(o->warn_c23_c2y>0)fe_warn(t.loc,"%s [-Wc23-c2y-compat]",compat);
                else if(!o->c2y&&o->warn_pedantic)fe_warn(t.loc,"%s [-Wpedantic]",legacy);
            }
            if(ty->kind!=TY_ARRAY||ty->incomplete){
                fe_semantic_error(t.loc,ty->incomplete?"invalid application of '_Countof' to an incomplete type":
                                       "'_Countof' requires an argument of array type");
                return integer(t.loc,usize(),0);
            }
            /* Only the outside dimension controls evaluation. In
               particular int[5][n++] has a constant count of five. */
            if(!fe_vla_dimension(ty))return integer(t.loc,usize(),ty->count);
            Expr *e=mk(X_VLA_COUNT,usize(),t.loc,operand,NULL);
            e->of_type=ty;return e;
        }
        bool size=fe_eq(t,"sizeof");
        if(operand&&fe_expr_field(operand)&&fe_expr_field(operand)->bit_width)
            fe_error(t.loc,"size or alignment of bit-field");
        if(!size&&operand){
            bool gnu_operator=fe_eq(t,"__alignof__")||fe_eq(t,"__alignof");
            if(!gnu_operator)p_pedantic(p,t.loc,"ISO C does not allow alignof(expression)");
            /* GNU alignment queries inspect the declaration, not just its type.
               A named function has its own link alignment, not an aligned
               function type; an incomplete array still has element alignment. */
            bool named_function=gnu_operator&&ty->kind==TY_FN&&operand->kind==X_VAR&&
                                operand->var->kind==V_FUNCTION;
            if(named_function||ty->kind==TY_ARRAY||(!ty->incomplete&&ty->kind!=TY_VOID&&ty->kind!=TY_FN)){
                unsigned alignment=gnu_operator?fe_vector_preferred_alignment(ty):ty->align;
                if(fe_expr_field(operand)&&fe_field_alignment(fe_expr_field(operand)))alignment=fe_field_alignment(fe_expr_field(operand));
                else if(operand->kind==X_VAR&&fe_var_link_alignment(operand->var)>alignment)
                    alignment=fe_var_link_alignment(operand->var);
                return integer(t.loc,usize(),alignment);
            }
        }
        /* GNU C assigns a byte stride to arithmetic on void and function
           pointers. Its sizeof extension makes that unit size observable. */
        if((ty->kind==TY_FN||ty->kind==TY_VOID)&&p->options&&p->options->gnu){
            p_pedantic(p,t.loc,size?(ty->kind==TY_VOID?"invalid application of 'sizeof' to a void type":"invalid application of 'sizeof' to a function type"):
                         (ty->kind==TY_VOID?"invalid application of 'alignof' to a void type":"invalid application of 'alignof' to a function type"));
            return integer(t.loc,usize(),size?1:ty->align);
        }
        if(!size&&ty->incomplete&&ty->kind==TY_ARRAY){
            /* N3273 permits this alignment query only: the missing outer
               bound does not change alignment of the complete element type. */
            const FeOptions *o=p->options;
            if(o&&!p->extension_expression){
                const char *legacy="'alignof' on an incomplete array type is a C2y extension";
                const char *compat="'alignof' on an incomplete array type is incompatible with C standards before C2y";
                if(!o->c2y&&o->pedantic_errors)fe_semantic_error(t.loc,"%s",legacy);
                else if(o->warn_c23_c2y>0)fe_warn(t.loc,"%s [-Wc23-c2y-compat]",compat);
                else if(!o->c2y&&o->warn_pedantic)fe_warn(t.loc,"%s [-Wpedantic]",legacy);
            }
            return integer(t.loc,usize(),ty->align);
        }
        if(!size&&(ty->incomplete||ty->kind==TY_FN||ty->kind==TY_VOID)){
            fe_semantic_error(t.loc,"invalid application of 'alignof' to %s",
                ty->kind==TY_VOID?"void type":ty->kind==TY_FN?"function type":"incomplete type");
            return integer(t.loc,usize(),1);
        }
        if(ty->incomplete||ty->kind==TY_FN||ty->kind==TY_VOID)fe_error(t.loc,"size or alignment of incomplete/non-object type");
        if(!size)return integer(t.loc,usize(),(fe_eq(t,"__alignof__")||fe_eq(t,"__alignof"))?
            fe_vector_preferred_alignment(ty):ty->align);
        Expr *e=p_size_expr(ty,t.loc);
        /* Only a VLA sizeof expression computes its operand's location.
           The fixed-size case and a type-name operand do not do so. */
        if(e->kind==X_VLA_SIZE)e->a=operand;
        return e;
    }
    if(fe_eq(t,"+")||fe_eq(t,"-")||fe_eq(t,"~")||fe_eq(t,"!")||fe_eq(t,"&")||fe_eq(t,"*")){
        p_next(p);Expr *a=cast(p);
        if(fe_eq(t,"&")){
            if(a->type->kind==TY_POSIT||fe_posit_signature(a->type))
                fe_error(t.loc,"address-taking of posit objects and functions is not supported");
            if(p_nested_designator(a))fe_error(t.loc,"nested function '%s' can only be called directly",a->var->name);
            if(vector_lane(a))fe_error(t.loc,"cannot take address of vector element");
            if(register_compound_object(a)){
                fe_semantic_error(t.loc,"address of register compound literal requested");
                return p_convert(integer(t.loc,sint(),0),fe_ptr(a->type));
            }
            if(fe_expr_field(a)&&fe_expr_field(a)->bit_width){
                fe_semantic_error(t.loc,"cannot take address of bit-field");
                return p_convert(integer(t.loc,sint(),0),fe_ptr(a->type));
            }
            if((!lv(a)&&a->type->kind!=TY_FN)||
               (a->kind==X_VAR&&fe_var_register_name(a->var)))fe_error(t.loc,"not addressable");
            return mk(X_ADDR,fe_ptr(a->type),t.loc,a,NULL);
        }
        a=p_value(a);
        if(fe_eq(t,"*")){if(!ptr(a->type))fe_error(t.loc,"dereference requires pointer");return mk(X_DEREF,a->type->base,t.loc,a,NULL);}
        if(fe_eq(t,"!")){if(!fe_has_truth(a->type))fe_error(t.loc,"logical not requires scalar");return mk(X_NOT,sint(),t.loc,a,NULL);}
        if(a->type->kind==TY_POSIT){
            if(fe_eq(t,"~"))fe_error(t.loc,"invalid unary operand");
            Type *type=fe_basic(TY_POSIT,a->type->bits);
            /* Unary + is an unqualified rvalue identity, not an lvalue
               or promotion. Keep the operand's actual qualified load. */
            if(fe_eq(t,"+"))return mk(X_CAST,type,t.loc,a,NULL);
            return mk(X_POSIT_NEG,type,t.loc,a,NULL);
        }
        if(a->type->kind==TY_NULLPTR){
            fe_semantic_error(t.loc,"wrong type argument to unary %s",fe_eq(t,"+")?"plus":fe_eq(t,"-")?"minus":"complement");
            return integer(t.loc,sint(),0);
        }
        if(!arith(a->type)||(fe_eq(t,"~")&&!fe_is_integer(a->type)))fe_error(t.loc,"invalid unary operand");
        a=promote(a);
        if(fe_eq(t,"+")){
            /* Unary + performs value conversion even when the arithmetic
               value does not change; it never preserves an lvalue. */
            Type *type=a->type;
            if(qual(type)){
                type=fe_ast_alloc(sizeof(*type));*type=*a->type;
                type->is_const=type->is_volatile=type->is_atomic=type->is_restrict=false;
            }
            return mk(X_CAST,type,t.loc,a,NULL);
        }
        return mk(fe_eq(t,"-")?X_NEG:X_BNOT,a->type,t.loc,a,NULL);
    }
    return postfix(p,primary(p));
}
static Expr *unary(Parser *p){
    expr_depth_enter(p);
    Expr *e=unary_inner(p);
    expr_depth_leave(p);
    return e;
}
static Expr *cast_inner(Parser *p){
    if(p_accept(p,"__extension__")){
        bool prev=p->extension_expression;p->extension_expression=true;
        Expr *e=cast(p);p->extension_expression=prev;return e;
    }
    if(p_accept(p,"(")){if(p_is_type(p)){
        unsigned sc=0;Type *t=compound_or_cast_type(p,&sc);
        if(fe_eq(p_peek(p),"{"))return compound_literal(p,t,sc,false);
        if(sc)fe_semantic_error(p_peek(p).loc,"storage class specifier in cast");
        Expr *a=p_value(cast(p));
        if(t->kind==TY_VECTOR&&a->type->kind==TY_VECTOR&&t->size==a->type->size)
            return mk(X_CAST,t,a->loc,a,NULL); /* representation, not lane conversion */
        if(t->kind==TY_COMPLEX&&arith(a->type))return complex_from_real(a,t);
        if(t->kind==TY_COMPLEX&&a->type->kind==TY_COMPLEX)return complex_convert(a,t);
        if(fe_is_bool(t)&&a->type->kind==TY_COMPLEX)return p_convert(a,t);
        if(arith(t)&&a->type->kind==TY_COMPLEX){
            if(a->type->is_atomic)fe_error(a->loc,"native atomic complex projection is not implemented");
            /* Value conversion selects the real component, not complex truth.
               Keep the original object's cv access and evaluate a only once. */
            return mk(X_CAST,t,a->loc,complex_projection(a,false,a->loc),NULL);
        }
        if(aggregate(t)&&!t->incomplete&&p->options&&p->options->gnu){
            if(compatible(t,a->type)){
                p_pedantic(p,a->loc,"ISO C forbids casts to the same aggregate type");
                return mk(X_CAST,t,a->loc,a,NULL);
            }
            if(t->kind==TY_UNION){
                for(Field *f=t->fields;f;f=f->next)if(f->name&&compatible(f->type,a->type)){
                    p_pedantic(p,a->loc,"ISO C forbids casts to union type");
                    Expr *init=mk(X_INIT_LIST,t,a->loc,p_convert(a,f->type),NULL);
                    init->field=f;init->non_lvalue_initializer=true;
                    return init;
                }
                fe_error(a->loc,"cast to union type from type not present in union");
            }
        }
        if((t->kind==TY_NULLPTR&&!nullvalue(a))||
           (a->type->kind==TY_NULLPTR&&t->kind!=TY_NULLPTR&&t->kind!=TY_VOID&&!ptr(t)&&!fe_is_bool(t))){
            fe_semantic_error(a->loc,"invalid conversion involving nullptr_t");
            return p_convert(a,t);
        }
        if(t->kind==TY_POSIT||a->type->kind==TY_POSIT){
            bool ok=t->kind==TY_VOID||(t->kind==TY_POSIT&&(a->type->kind==TY_POSIT||arith(a->type)))||
                (a->type->kind==TY_POSIT&&(fe_is_integer(t)||t->kind==TY_FLOAT));
            if(!ok)
                fe_error(a->loc,"invalid posit cast");
        }else if(t->kind!=TY_VOID&&(!direct_cast_scalar(t)||!direct_cast_scalar(a->type)))
            fe_error(a->loc,"invalid cast");
        /* Even a same-type cast is an rvalue, not the original object or
           a bit-field subject to the field's narrow integer promotion. */
        Expr *e=mk(X_CAST,t,a->loc,a,NULL);
        if(p_is_vm(t))e->of_type=t;
        return e;}
        p->pos--;}
    return unary(p);
}
static Expr *cast(Parser *p){
    expr_depth_enter(p);
    Expr *e=cast_inner(p);
    expr_depth_leave(p);
    return e;
}
/* Index the operator family by the first byte. A zero precedence rejects
   delimiters, ++/-- and other punctuation without a spelling search. */
typedef struct {unsigned char k,prec; bool assignable;} Operator;
static const struct {Operator single,doubled,equal;} ops[128]={
    ['|']={.single={X_OR,3,true}, .doubled={X_LOR,1,false}},
    ['&']={.single={X_AND,5,true},.doubled={X_LAND,2,false}},
    ['^']={.single={X_XOR,4,true}},
    ['=']={.equal={X_EQ,6,false}}, ['!']={.equal={X_NE,6,false}},
    ['<']={.single={X_LT,7,false},.doubled={X_SHL,8,true},.equal={X_LE,7,false}},
    ['>']={.single={X_GT,7,false},.doubled={X_SHR,8,true},.equal={X_GE,7,false}},
    ['+']={.single={X_ADD,9,true}}, ['-']={.single={X_SUB,9,true}},
    ['*']={.single={X_MUL,10,true}}, ['/']={.single={X_DIV,10,true}},
    ['%']={.single={X_MOD,10,true}}
};
static const Operator *operator_for(const Tok *t,bool compound){
    if(t->kind!=T_PUNCT)return NULL;
    const unsigned char *s=(const unsigned char *)t->text;
    unsigned c=*s++;
    if(!c||c>=sizeof ops/sizeof *ops)return NULL;
    const Operator *op=&ops[c].single;
    if(*s=='='&&!compound){op=&ops[c].equal;s++;}
    else if(*s==c){op=&ops[c].doubled;s++;}
    if(!op->prec)return NULL;
    if(compound && (!op->assignable || *s++!='='))return NULL;
    return *s?NULL:op;
}
static Expr *binary(Parser *p,ExprKind k,SrcLoc at,Expr *a,Expr *b){
    a=p_value(a);b=p_value(b);Type *l=a->type,*r=b->type;
    if(l->kind==TY_POSIT||r->kind==TY_POSIT){
        if(k==X_EQ||k==X_NE||k==X_LT||k==X_LE||k==X_GT||k==X_GE){
            if(l->kind!=TY_POSIT||r->kind!=TY_POSIT||l->bits!=r->bits)
                fe_error(at,"posit comparison requires two operands of the same posit type");
            Expr *e=mk(X_POSIT_CMP,sint(),at,a,b);
            e->integer=k;
            return e;
        }
        if(k!=X_ADD&&k!=X_SUB&&k!=X_MUL&&k!=X_DIV)
            fe_error(at,"unsupported posit operator; only +, -, *, /, and comparisons are implemented");
        if(l->kind!=TY_POSIT||r->kind!=TY_POSIT||l->bits!=r->bits)
            fe_error(at,"posit arithmetic requires two operands of the same posit type");
        /* Neither the ordinary arithmetic conversions nor integer folding
           may observe the opaque representation. */
        Expr *e=mk(X_POSIT_ARITH,fe_basic(TY_POSIT,l->bits),at,a,b);
        e->integer=k;
        return e;
    }
    if(l->kind==TY_VECTOR||r->kind==TY_VECTOR){
        if(integer_vector128(l)&&integer_vector128(r)&&compatible(l,r)&&
           (k==X_AND||k==X_OR||k==X_XOR)){
            /* Bitwise operations are lane-independent but keep the original
               GNU integer vector type, unlike compare results. */
            Type *type=fe_ast_alloc(sizeof(*type));*type=*l;
            type->is_const=type->is_volatile=type->is_atomic=type->is_restrict=false;
            Expr *e=mk(X_VECTOR_BITWISE,type,at,a,b);
            e->integer=k==X_AND?0:k==X_OR?1:2;return e;
        }
        if(integer_vector128(l)&&integer_vector128(r)&&compatible(l,r)&&l->base->bits<=32&&
           (k==X_EQ||(k==X_GE&&!l->base->uns))){
            Expr *e=mk(X_VECTOR_CMP,vector_mask_type(l),at,a,b);
            unsigned width=l->base->bits;
            e->integer=(width==8?0:width==16?1:2)+(k==X_GE?3:0);
            return e;
        }
        fe_error(at,"unsupported native vector binary operation or lane type");
    }
    if(k==X_LAND||k==X_LOR){
        if(!fe_has_truth(l)||!fe_has_truth(r))fe_error(at,"logical operator requires scalar operands");
        return mk(k,sint(),at,a,b);
    }
    if(l->kind==TY_COMPLEX||r->kind==TY_COMPLEX){
        if(k!=X_EQ&&k!=X_NE&&k!=X_MUL)
            fe_error(at,"native complex arithmetic and ordered comparison are not implemented");
        if((l->kind!=TY_COMPLEX&&!arith(l))||(r->kind!=TY_COMPLEX&&!arith(r)))
            fe_error(at,"complex operation requires arithmetic operands");
        if((l->kind==TY_COMPLEX&&l->is_atomic)||(r->kind==TY_COMPLEX&&r->is_atomic))
            fe_error(at,"native atomic complex operation is not implemented");
        Type *result=sint();
        if(k==X_MUL){
            result=fe_usual(l,r);
            /* A scalar operand's load qualifiers do not qualify the
               arithmetic result's real/imaginary component type. */
            Type *component=result->base;
            if(qual(component)){
                Type *unqualified=fe_basic(TY_FLOAT,component->bits);
                unqualified->rank=component->rank;
                unqualified->float_family=component->float_family;
                result->base=unqualified;
            }
        }
        return mk(k,result,at,promote(a),promote(b));
    }
    bool eq=k==X_EQ||k==X_NE,cmp=eq||k==X_LT||k==X_GT||k==X_LE||k==X_GE;
    if(ptr(l)||ptr(r)||l->kind==TY_NULLPTR||r->kind==TY_NULLPTR){
        if(k==X_ADD&&!ptr(l)&&ptr(r))return binary(p,k,at,b,a);
        if((k==X_ADD||k==X_SUB)&&step_pointer(p,l)&&fe_is_integer(r)){
            if(l->base->kind==TY_VOID)p_pedantic(p,at,"arithmetic on a void pointer is a GNU extension");
            return mk(k,l,at,a,promote(b));
        }
        bool both=ptr(l)&&ptr(r);
        if(both&&pointer_space_conflict(l->base,r->base)&&!(eq&&(nullvalue(a)||nullvalue(b))))
            fe_error(at,"operation between pointers to disjoint address spaces requires an explicit cast");
        bool arrays=both&&p->options&&(p->options->c23||p->options->gnu)&&
            l->base->kind==TY_ARRAY&&r->base->kind==TY_ARRAY&&array_assignable(l->base,r->base);
        if(arrays&&(cmp||k==X_SUB)&&array_cv(l->base)!=array_cv(r->base))
            p_c11_compat(p,at,"pointers to arrays with different qualifiers before C23");
        if(k==X_SUB&&step_pointer(p,l)&&ptr(r)&&(compatible(l->base,r->base)||arrays)){
            if(l->base->kind==TY_VOID)p_pedantic(p,at,"arithmetic on a void pointer is a GNU extension");
            /* Subtraction counts elements; unlike p+i, no quotient exists at zero stride. */
            if(!l->base->size&&!p_is_vm(l->base)&&(aggregate(l->base)||l->base->kind==TY_ARRAY))
                fe_error(at,"subtraction of pointers to zero-sized objects");
            return mk(k,sword(),at,a,b);
        }
        if(cmp && ((ptr(l)&&ptr(r)&&(compatible(l->base,r->base)||arrays||(eq&&(l->base->kind==TY_VOID||r->base->kind==TY_VOID))))||(eq&&((nullvalue(a)&&nullvalue(b))||(ptr(l)&&nullvalue(b))||(ptr(r)&&nullvalue(a))))))
            {
                Type *address=ptr(l)?l:ptr(r)?r:fe_ptr(fe_basic(TY_VOID,0));
                return mk(k,sint(),at,p_convert(a,address),p_convert(b,address));
            }
        if(l->kind==TY_NULLPTR||r->kind==TY_NULLPTR){
            fe_semantic_error(at,cmp&&!eq&&(ptr(l)||ptr(r))?
                "ordered comparison of a pointer with nullptr_t":"invalid operands involving nullptr_t");
            return integer(at,sint(),0);
        }
        fe_error(at,"invalid pointer operands");
    }
    if(!arith(l)||!arith(r))fe_error(at,"expected arithmetic operands");
    if(k==X_SHL||k==X_SHR||k==X_MOD||k==X_AND||k==X_XOR||k==X_OR){
        if(!fe_is_integer(l)||!fe_is_integer(r))fe_error(at,"operator requires integer operands");
    }
    a=promote(a);b=promote(b);
    if(k==X_SHL||k==X_SHR){
        Expr *shift=mk(k,a->type,at,a,b);
        /* GNU accepts wrapping signed left shifts as a constant-expression
           extension. Keep the decision on the AST for static initializers
           later folded without a Parser. Shift counts are still checked. */
        shift->integer=k==X_SHL&&p->options&&p->options->gnu&&!p->options->pedantic_errors;
        return shift;
    }
    Type *common=fe_usual(a->type,b->type);
    return mk(k,cmp?sint():common,at,p_convert(a,common),p_convert(b,common));
}
/* The shared expression core owns the precedence-climbing control flow;
   this dialect supplies C operator classification and Expr construction. */
static const AirToken *c_expr_current(void *ctx) {
    Parser *p=ctx; const Tok *t=p_current(p);
    return t->kind==T_EOF?NULL:t;
}
static void c_expr_advance(void *ctx,const AirToken *t) {
    (void)t; p_next((Parser *)ctx);
}
static int c_expr_prefix(void *ctx,const AirToken *t,AirExprOp *out) {
    (void)ctx;(void)t;(void)out;return 0;
}
static int c_expr_infix(void *ctx,const AirToken *t,AirExprOp *out) {
    (void)ctx;
    const Operator *op=operator_for(t,false);
    if(!op)return 0;
    *out=(AirExprOp){.prec=op->prec,.id=op->k};
    return 1;
}
static int c_expr_primary(void *ctx,AirExprId *out) {
    *out=(AirExprId)(intptr_t)cast((Parser *)ctx);return 1;
}
static int c_expr_prefix_apply(void *ctx,const AirExprOp *op,const AirToken *at,
                              AirExprId operand,AirExprId *out) {
    (void)ctx;(void)op;(void)at;(void)operand;(void)out;return 0;
}
static int c_expr_infix_apply(void *ctx,const AirExprOp *op,const AirToken *at,
                             AirExprId lhs,AirExprId rhs,AirExprId *out) {
    Parser *p=ctx;
    *out=(AirExprId)(intptr_t)binary(p,(ExprKind)op->id,at->loc,
                                    (Expr *)(intptr_t)lhs,(Expr *)(intptr_t)rhs);
    return 1;
}
static int c_expr_postfix_apply(void *ctx,const AirExprOp *op,const AirToken *at,
                               AirExprId operand,AirExprId *out) {
    (void)ctx;(void)op;(void)at;(void)operand;(void)out;return 0;
}
static Expr *binparse_inner(Parser *p,unsigned min){
    AirExprDialect d={.ctx=p,.current=c_expr_current,.advance=c_expr_advance,
                      .prefix=c_expr_prefix,.infix=c_expr_infix};
    AirExprHooks h={.primary=c_expr_primary,.prefix=c_expr_prefix_apply,
                    .infix=c_expr_infix_apply,.postfix=c_expr_postfix_apply};
    AirExprId out=0;
    if(!air_expr_parse(&d,&h,min,&out))fe_error(p_current(p)->loc,"invalid expression");
    return (Expr *)(intptr_t)out;
}
static Expr *binparse(Parser *p,unsigned min){
    expr_depth_enter(p);
    Expr *e=binparse_inner(p,min);
    expr_depth_leave(p);
    return e;
}
/* Compatible C23 record declarations in distinct scopes can disagree on
   whether a member's pointed-to array has a known bound. Construct a
   composite for the conditional, without completing either source tag. */
typedef struct ConditionalPair ConditionalPair;
struct ConditionalPair {Type *left,*right,*result;const ConditionalPair *outer;};
static Type *conditional_composite(Type *a,Type *b,const ConditionalPair *seen){
    if(a==b||a->kind!=b->kind)return a;
    switch(a->kind){
    case TY_ENUM:case TY_STRUCT:case TY_UNION:{
        if(a->incomplete||b->incomplete)return a->incomplete?b:a;
        if(a->kind==TY_ENUM||fe_type_tag_identity(a)==fe_type_tag_identity(b))return a;
        /* Register the new record before walking its fields: a recursive
           pointer member needs to keep the completed composite as well. */
        for(const ConditionalPair *p=seen;p;p=p->outer)
            if(p->left==a&&p->right==b)return p->result;
        Type *r=fe_ast_alloc(sizeof(*r));*r=*a;
        ConditionalPair pair={a,b,r,seen};
        r->field_index=NULL; /* The cloned fields below have new identities. */
        Field **tail=&r->fields;
        for(Field *x=a->fields,*y=b->fields;x&&y;x=x->next,y=y->next){
            Field *f=fe_ast_alloc(sizeof(*f));*f=*x;f->next=NULL;
            /* GCC treats direct flexible and zero-length members as
               compatible, but preserves the left record's member bound. */
            if(x->type->kind!=TY_ARRAY||y->type->kind!=TY_ARRAY||
               x->type->incomplete==y->type->incomplete)
                f->type=conditional_composite(x->type,y->type,&pair);
            *tail=f;tail=&f->next;
        }
        return r;
    }
    case TY_PTR:case TY_ARRAY:case TY_FN:{
        Type *pick=a;
        if((a->kind==TY_ARRAY&&a->incomplete&&!b->incomplete)||
           (a->kind==TY_FN&&!a->prototype&&b->prototype))pick=b;
        Type *base=conditional_composite(a->base,b->base,seen);
        Var *params=pick->params;
        if(a->kind==TY_FN&&a->prototype&&b->prototype&&a->params!=b->params){
            Var **tail=&params;
            for(Var *x=a->params,*y=b->params;x&&y;x=x->next,y=y->next){
                Type *t=conditional_composite(x->type,y->type,seen);
                if(t==x->type&&tail==&params)continue;
                if(tail==&params){
                    for(Var *old=a->params;old!=x;old=old->next){
                        Var *v=fe_ast_alloc(sizeof(*v));*v=*old;*tail=v;tail=&v->next;
                    }
                }
                Var *v=fe_ast_alloc(sizeof(*v));*v=*x;v->type=t;*tail=v;tail=&v->next;
            }
        }
        if(base!=pick->base||params!=pick->params){
            Type *r=fe_ast_alloc(sizeof(*r));*r=*pick;r->base=base;r->params=params;pick=r;
        }
        return a->kind==TY_FN?fe_function_effects(pick,a->fn_effects|b->fn_effects):pick;
    }
    default:return a;
    }
}
Type *fe_composite_types(Type *a,Type *b){return conditional_composite(a,b,NULL);}
/* Arrays carry their element qualification transparently, unlike an
   additional pointer level. Merge const/volatile through array dimensions
   where C23 (or legacy GNU C) permits array element qualification. */
static Type *conditional_pointee(Type *a,Type *b,bool array_quals){
    Type *pick=a,*element=NULL;
    if(array_quals&&a->kind==TY_ARRAY&&b->kind==TY_ARRAY){
        if(!a->incomplete&&!b->incomplete&&!fe_vla_dimension(a)&&!fe_vla_dimension(b)&&a->count!=b->count)
            return NULL;
        element=conditional_pointee(a->base,b->base,true);
        if(!element)return NULL;
        if(a->incomplete&&!b->incomplete)pick=b;
    }else if(a->kind==TY_VOID||b->kind==TY_VOID){
        pick=b->kind==TY_VOID?b:a;
        /* Ordinary void works as a common target for object pointers;
           atomic void is only compatible with another void target. */
        if(a->kind!=b->kind&&pick->is_atomic)return NULL;
    }else if(a->is_atomic==b->is_atomic&&compatible(a,b)){
        pick=fe_composite_types(a,b);
    }else return NULL;
    unsigned q=qual(a)|qual(b);
    if(array_quals&&pick->kind==TY_VOID)q=target_qual(a,true)|target_qual(b,true);
    bool is_const=(q&1)!=0;
    /* Atomic qualification is not merged like const or volatile. Preserve
       it only when both compatible pointed-to types already have it. */
    bool is_atomic=a->is_atomic&&b->is_atomic;
    bool is_volatile=(q&2)!=0;
    bool is_restrict=(q&8)!=0&&pick->kind==TY_PTR;
    if((!element||element==pick->base)&&is_const==pick->is_const&&
       is_atomic==pick->is_atomic&&is_volatile==pick->is_volatile&&is_restrict==pick->is_restrict)return pick;
    Type *base=fe_ast_alloc(sizeof(*base));*base=*pick;
    if(element)base->base=element;
    base->is_const=is_const;base->is_atomic=is_atomic;base->is_volatile=is_volatile;base->is_restrict=is_restrict;
    return base;
}
static Expr *conditional_inner(Parser *p){
    Expr *cond=binparse(p,1);if(!p_accept(p,"?"))return cond;
    cond=p_value(cond);if(!fe_has_truth(cond->type))fe_error(cond->loc,"condition must be scalar");
    bool omitted=fe_eq(p_peek(p),":");
    if(omitted && (!p->options || !p->options->gnu))
        fe_error(p_peek(p).loc,"empty true operand requires GNU conditional-expression syntax");
    if(omitted)p_pedantic(p,p_peek(p).loc,"ISO C forbids omitting the middle term of a '?:' expression");
    Expr *a=omitted?cond:p_value(p_expr(p));
    p_expect(p,":");Expr *b=p_value(conditional(p));Type *t=NULL,*l=a->type,*r=b->type;
    if(arith(l)&&arith(r)){a=promote(a);b=promote(b);t=fe_usual(a->type,b->type);}
    else if(ptr(l)&&nullvalue(b))t=l;else if(ptr(r)&&nullvalue(a))t=r;
    else if(ptr(l)&&ptr(r)){
        if(pointer_space_conflict(l->base,r->base))
            fe_error(cond->loc,"conditional arms point to disjoint address spaces");
        bool array_quals=!p->options||p->options->gnu||p->options->c23;
        Type *base=conditional_pointee(l->base,r->base,array_quals);
        if(base){
            Type *a=l->base,*b=r->base;
            if(array_quals&&base->kind==TY_VOID&&
                ((a->kind==TY_ARRAY&&(array_cv(a)&~qual(b)))||
                 (b->kind==TY_ARRAY&&(array_cv(b)&~qual(a)))))
                p_c11_compat(p,cond->loc,"pointer to array loses qualifier in conditional before C23");
            if(array_quals&&a->kind==TY_ARRAY&&b->kind==TY_ARRAY&&array_cv(a)!=array_cv(b))
                p_c11_compat(p,cond->loc,"pointers to arrays with different qualifiers before C23");
            t=fe_ptr(base);
        }else if(l->base->is_atomic||r->base->is_atomic||
                 (p->options&&p->options->c23&&(l->base->kind==TY_ARRAY||r->base->kind==TY_ARRAY||
                                              (aggregate(l->base)&&aggregate(r->base))))){
            fe_semantic_error(cond->loc,"pointer type mismatch in conditional expression: incompatible conditional arms");
            t=fe_ptr(fe_basic(TY_VOID,0));
        }
    }else if(compatible(l,r))t=l;
    if(!t&&(l->kind==TY_NULLPTR||r->kind==TY_NULLPTR)){
        fe_semantic_error(a->loc,"type mismatch in conditional expression involving nullptr_t");
        return integer(cond->loc,sint(),0);
    }
    if(!t)fe_error(a->loc,"incompatible conditional arms");
    Expr *e=mk(X_COND,t,cond->loc,cond,p_convert(a,t));
    e->c=p_convert(b,t);e->integer=omitted;return e;
}
static Expr *conditional(Parser *p){
    expr_depth_enter(p);
    Expr *e=conditional_inner(p);
    expr_depth_leave(p);
    return e;
}
Expr *p_assignment(Parser *p){
    Expr *a=conditional(p);const Operator *op=operator_for(p_current(p),true);
    if(!op&&!fe_eq(p_peek(p),"="))return a;
    modifiable(a);Tok t=p_next(p);Expr *b=p_assignment(p);Expr *e=mk(X_ASSIGN,a->type,t.loc,a,NULL);
    if(op){
        Expr *converted=binary(p,op->k,t.loc,a,b);
        if(converted->type->kind==TY_COMPLEX&&a->type->is_atomic)
            fe_error(t.loc,"native atomic compound complex operation is not implemented");
        e->integer=op->k;e->b=converted->b;e->c=converted;
    }
    else{
        Type *dest=a->type;
        if(dest->kind==TY_ENUM&&!dest->uns&&dest->bits&&fe_is_integer(b->type)&&
           (!p->options||!p->options->no_warn_overflow)&&p_is_ice(b)){
            FoldWord value=const_value(p,b),converted=truncate_to(value,dest);
            bool sign_changed=(converted>>127)&&b->type->uns;
            if(value!=converted||sign_changed)
                fe_warn(b->loc,"overflow in conversion from %u-bit integer to signed %u-bit enum [-Woverflow]",
                        b->type->bits,dest->bits);
        }
        e->b=assign_in(p,b,dest);
    }
    return e;
}
static Expr *nested_type_ref(Parser *p,Expr *e,bool pointer){
    if(p_is_vm(e->type->base)&&p->function!=fe_var_lexical_owner(e->var))
        fe_error(e->loc,"variably modified nested function type requires its declaring function");
    ++p->nested_typeof_refs;
    return mk(X_NESTED_TYPE_REF,pointer?fe_ptr(e->type):e->type,e->loc,NULL,NULL);
}
Expr *p_expr(Parser *p){
    Expr *a=p_assignment(p);
    while(p_accept(p,",")){
        Expr *b=p_assignment(p);
        if(p->nested_typeof_depth&&p_nested_designator(b))b=nested_type_ref(p,b,true);
        else b=p_value(b);
        a=mk(X_COMMA,b->type,a->loc,p_value(a),b);
    }
    return a;
}
Expr *p_typeof_expression(Parser *p){
    unsigned saved=p->nested_typeof_refs;
    ++p->nested_typeof_depth;
    Expr *e=p_expr(p);
    if(p_nested_designator(e))e=nested_type_ref(p,e,false);
    --p->nested_typeof_depth;
    unsigned count=p->nested_typeof_refs-saved;
    p->nested_typeof_refs=saved;
    if(count){
        /* The eventual result only supplies a type. No operator, argument,
           initializer or discarded left arm may consume its address. */
        const Expr *result=e;
        while(result->kind==X_COMMA)result=result->b;
        if(count!=1||result->kind!=X_NESTED_TYPE_REF)
            fe_semantic_error(e->loc,"nested function in typeof may supply a type but not a function value");
    }
    return e;
}
static FoldWord truncate_to(FoldWord u,Type *t){
    if(fe_is_bool(t))return !!u;
    unsigned n=t->bits;
    if(n && n<128){FoldWord mask=((FoldWord)1<<n)-1;u&=mask;if(!t->uns && (u>>(n-1)))u|=~mask;}
    return u;
}
static uint64_t constant_addr(Parser *p,Expr *e){
    if(e->kind==X_DEREF)return p_const(p,e->a);
    if(e->kind==X_FIELD)return constant_addr(p,e->a)+e->field->offset;
    if(e->kind==X_INDEX)return p_const(p,e->a)+e->type->size*p_const(p,e->b);
    fe_nonconstant(e->loc,"address is not an integer constant");
}
static Expr *constant_object(Expr *e);
static Expr *constant_aggregate_value(Expr *e) {
    if(!e||(!aggregate(e->type)&&e->type->kind!=TY_ARRAY))return e;
    if(e->kind==X_VAR||e->kind==X_CAST||e->kind==X_FIELD||e->kind==X_INDEX)
        return constant_object(e);
    return e;
}
static Expr *constant_object(Expr *e){
    if(e->kind==X_INIT_LIST&&e->constexpr_literal)
        return aggregate(e->type)||e->type->kind==TY_ARRAY?e:e->a;
    if(e->kind==X_CAST&&aggregate(e->type)&&fe_types_compatible(e->type,e->a->type,true))
        return constant_object(e->a);
    if(e->kind==X_INDEX && p_is_ice(e->b)){
        uint64_t i=p_const(NULL,e->b);Expr *base=e->a;
        while(base->kind==X_CAST)base=base->a;
        if(base->type->kind!=TY_ARRAY || i>=base->type->count)return NULL;
        Expr *init=base->kind==X_STRING?base:constant_object(base);
        if(!init)return NULL;
        if(init->kind==X_STRING){
            size_t w=e->type->size,off=(size_t)i*w;uint64_t v=0;
            if(w>8)return NULL;
            for(size_t j=0;j<w && off+j<init->len;j++)v|=(uint64_t)(unsigned char)init->str_bytes[off+j]<<(8*j);
            return integer(e->loc,e->type,v);
        }
        if(init->kind!=X_INIT_LIST)return NULL;
        Expr *x=init->a;while(x&&fe_expr_index(x)!=i)x=x->next;return x?constant_aggregate_value(x):zero(e->type,e->loc);
    }
    if(e->kind==X_VAR && e->var->is_constexpr){
        Expr *value=e->var->initializer;
        if(value&&aggregate(e->type)&&(value->kind==X_CAST||value->kind==X_VAR||
                                      value->kind==X_FIELD||value->kind==X_INDEX))
            return constant_object(value);
        return value;
    }
    if(e->kind==X_FIELD){
        if(e->a->type->kind==TY_COMPLEX){
            Expr *real,*imag;
            if(e->type->is_volatile||e->a->type->is_volatile||
               !p_constant_complex_parts(e->a,&real,&imag))return NULL;
            return e->field->offset?imag:real;
        }
        Expr *base=constant_object(e->a);
        if(!base||base->kind!=X_INIT_LIST)return NULL;
        Expr *x=base->a;
        if(e->a->type->kind==TY_UNION){
            Field *active=base->field;
            if(!active){
                active=e->a->type->fields;
                while(active&&fe_field_is_padding(active))active=active->next;
            }
            if(active!=e->field)return NULL;
            return x?constant_aggregate_value(x):zero(e->type,e->loc);
        }
        size_t ordinal=0;
        for(Field *f=e->a->type->fields;f&&f!=e->field;f=f->next)ordinal++;
        while(x&&fe_expr_index(x)<ordinal)x=x->next;
        if(x&&fe_expr_index(x)!=ordinal)x=NULL;
        return x?constant_aggregate_value(x):zero(e->type,e->loc);
    }return NULL;
}
/* Keep the scalar conversions induced by each stage of a complex cast
   (narrowing then widening must not regain the lost information). */
bool p_constant_complex_parts(Expr *e,Expr **real,Expr **imag){
    if(!e||e->type->kind!=TY_COMPLEX)return false;
    if(e->kind==X_COMPLEX_VALUE){*real=e->a;*imag=e->b;return true;}
    Expr *source=NULL;
    if(e->kind==X_CAST)source=e->a;
    else if(e->kind==X_INIT_LIST&&e->a&&!e->a->next)source=e->a;
    else if(e->kind==X_VAR&&fe_var_initializer(e->var)&&!strncmp(e->var->name,".c23.compound.",14))
        source=fe_var_initializer(e->var);
    else if(e->kind==X_VAR||e->kind==X_FIELD||e->kind==X_INDEX)source=constant_object(e);
    if(!source||source==e||!p_constant_complex_parts(source,real,imag))return false;
    *real=p_convert(*real,e->type->base);
    *imag=p_convert(*imag,e->type->base);
    return true;
}
bool p_is_ice(Expr *e){
    if(!e||!fe_is_integer(e->type))return false;
    switch(e->kind){
    case X_INT:return true;
    case X_VAR:case X_FIELD:case X_INDEX:case X_INIT_LIST:{Expr *x=constant_object(e);return x && p_is_ice(x);}
    case X_CAST:return e->a->kind==X_FLOAT || p_is_ice(e->a);
    case X_NEG:case X_BNOT:case X_NOT:return p_is_ice(e->a);
    case X_COND:return p_is_ice(e->a) && p_is_ice(const_value(NULL,e->a)?e->b:e->c);
    case X_LAND:case X_LOR:
        if(!p_is_ice(e->a))return false;
        if((const_value(NULL,e->a)!=0)==(e->kind==X_LOR))return true;
        return p_is_ice(e->b);
    default:return e->kind>=X_ADD&&e->kind<=X_NE&&p_is_ice(e->a)&&p_is_ice(e->b);
    }
}
/* An arithmetic constant expression can contain a float anywhere along
   an explicit cast chain. Keep this separate from C's stronger ICE rule,
   which applies to constexpr integer destinations and static assertions. */
static bool constexpr_arithmetic(Expr *e){
    if(!e||!arith(e->type))return false;
    switch(e->kind){
    case X_INT:case X_FLOAT:return true;
    case X_VAR:case X_FIELD:case X_INDEX:case X_INIT_LIST:
        return constexpr_arithmetic(constant_object(e));
    case X_CAST:case X_NEG:case X_NOT:case X_BNOT:
        return constexpr_arithmetic(e->a);
    case X_COND:
        return constexpr_arithmetic(e->a)&&
            constexpr_arithmetic(p_const_truth(NULL,e->a)?e->b:e->c);
    case X_LAND:case X_LOR:
        if(!constexpr_arithmetic(e->a))return false;
        return p_const_truth(NULL,e->a)==(e->kind==X_LOR)||
            constexpr_arithmetic(e->b);
    default:
        return e->kind>=X_ADD&&e->kind<=X_NE&&
            constexpr_arithmetic(e->a)&&constexpr_arithmetic(e->b);
    }
}
/* A constexpr pointer object stores only the null pointer. Verify the
   permitted value without address evaluation or pointer dereferencing. */
static bool constexpr_null_pointer(Parser *p,Expr *e){
    if(!e)return false;
    switch(e->kind){
    case X_INT:return const_value(p,e)==0;
    case X_VAR:case X_FIELD:case X_INDEX:case X_INIT_LIST:
        return constexpr_null_pointer(p,constant_object(e));
    case X_CAST:
        if(ptr(e->a->type)||e->a->type->kind==TY_NULLPTR)return constexpr_null_pointer(p,e->a);
        return p_is_ice(e->a)&&const_value(p,e->a)==0;
    case X_COND:
        return constexpr_arithmetic(e->a)&&
            constexpr_null_pointer(p,p_const_truth(p,e->a)?e->b:e->c);
    default:return false;
    }
}
/* Check the lowered initializer tree after the per-assignment checks.
   This also covers copies of already initialized aggregate constants. */
void p_check_constexpr(Parser *p,Expr *e){
    if(e->kind==X_INIT_LIST){
        for(Expr *i=e->a;i;i=i->next)p_check_constexpr(p,i);
    }else if(e->kind==X_COMPLEX_VALUE){
        p_check_constexpr(p,e->a);p_check_constexpr(p,e->b);
    }else if(e->kind==X_STRING&&e->type->kind==TY_ARRAY){
        return;
    }else if(ptr(e->type)||e->type->kind==TY_NULLPTR){
        if(!constexpr_null_pointer(p,e))
            fe_semantic_error(e->loc,"'constexpr' pointer initializer is not null");
    }else if(e->type->kind==TY_FLOAT){
        if(constexpr_arithmetic(e))(void)p_const_real(p,e);
        else fe_semantic_error(e->loc,"initializer element is not a constant expression");
    }else if(fe_is_integer(e->type)){
        if(p_is_ice(e))(void)const_value(p,e);
        else fe_semantic_error(e->loc,"initializer element is not constant");
    }else if(e->kind==X_CAST&&
             ((e->type->kind==TY_COMPLEX&&e->a->type->kind==TY_COMPLEX)||
              (aggregate(e->type)&&fe_types_compatible(e->type,e->a->type,true)))){
        p_check_constexpr(p,e->a);
    }else if(!constant_object(e)){
        fe_semantic_error(e->loc,"initializer element is not constant");
    }
}
/* Round at each source precision, not just once on storage. Integer to
   floating conversion must distinguish signed/unsigned all the way to 128. */
/* Keep special constants in target format through non-arithmetic value
   wrappers; going through a host float conversion would quiet an sNaN. */
static unsigned real_fraction(unsigned width){return width==32?23:width==64?52:63;}
static void convert_raw_real(unsigned src,unsigned dst,uint64_t *bits,uint16_t *exp){
    unsigned sf=real_fraction(src),df=real_fraction(dst);
    bool negative=src==80?(*exp&0x8000)!=0:(*bits>>(src-1))!=0;
    uint64_t fraction=*bits&((UINT64_C(1)<<sf)-1);
    bool nan=fraction!=0;
    if(df<sf)fraction>>=sf-df;else fraction<<=df-sf;
    if(nan)fraction|=UINT64_C(1)<<(df-1); /* changing format quiets an sNaN */
    *bits=fraction|(dst==32?UINT64_C(0x7f800000):
                   dst==64?UINT64_C(0x7ff0000000000000):UINT64_C(1)<<63);
    *exp=dst==80?(negative?0xffff:0x7fff):0;
    if(dst!=80&&negative)*bits|=UINT64_C(1)<<(dst-1);
}
bool p_raw_real(Expr *e,uint64_t *bits,uint16_t *exp){
    if(!e||e->type->kind!=TY_FLOAT||isquad(e))return false;
    if(e->kind==X_FLOAT&&e->real_raw){*bits=e->integer;*exp=e->real_exponent;return true;}
    if(e->kind==X_NEG&&p_raw_real(e->a,bits,exp)){
        if(e->type->bits==80)*exp^=0x8000;
        else *bits^=UINT64_C(1)<<(e->type->bits-1);
        return true;
    }
    Expr *v=NULL;
    if(e->kind==X_CAST||e->kind==X_INIT_LIST)v=e->a;
    else if(e->kind==X_COND)v=p_const_truth(NULL,e->a)?e->b:e->c;
    else if(e->kind==X_VAR||e->kind==X_FIELD||e->kind==X_INDEX)v=constant_object(e);
    if(!v||v->type->kind!=TY_FLOAT||!p_raw_real(v,bits,exp))return false;
    if(v->type->bits!=e->type->bits)
        convert_raw_real(v->type->bits,e->type->bits,bits,exp);
    return true;
}
static bool raw_signals(Expr *e){
    uint64_t bits;uint16_t exp;
    if(!p_raw_real(e,&bits,&exp))return false;
    unsigned fraction=real_fraction(e->type->bits);
    uint64_t quiet=UINT64_C(1)<<(fraction-1);
    return !(bits&quiet)&&(bits&(quiet-1));
}
#if FE_HOST_QUAD
static FeQuad quad_value(Parser *p,Expr *e){
    if(e->type->kind!=TY_FLOAT){
        FoldWord v=const_value(p,e);
        return (e->type->uns||e->type->kind==TY_PTR)?(FeQuad)v:(FeQuad)(FoldSigned)v;
    }
    if(!isquad(e)&&e->type->bits!=16)return (FeQuad)p_const_real(p,e);
    if(e->type->bits==16){
        bool bf=e->type->float_family==FE_FLOAT_BF16;
        if(e->kind==X_FLOAT)return short_value((uint16_t)e->integer,bf);
        if(e->kind==X_CAST&&fe_is_integer(e->a->type))
            return short_from_integer(const_value(p,e->a),e->a->type->uns,bf);
        FeQuad v;
        switch(e->kind){
        case X_CAST:case X_INIT_LIST:v=quad_value(p,e->a);break;
        case X_NEG:v=-quad_value(p,e->a);break;
        case X_ADD:v=quad_value(p,e->a)+quad_value(p,e->b);break;
        case X_SUB:v=quad_value(p,e->a)-quad_value(p,e->b);break;
        case X_MUL:v=quad_value(p,e->a)*quad_value(p,e->b);break;
        case X_DIV:v=quad_value(p,e->a)/quad_value(p,e->b);break;
        case X_COND:v=quad_value(p,p_const_truth(p,e->a)?e->b:e->c);break;
        case X_VAR:case X_FIELD:case X_INDEX:{
            Expr *src=constant_object(e);if(!src||src==e)fe_nonconstant(e->loc,"expected 16-bit floating constant");
            v=quad_value(p,src);break;
        }
        default:fe_nonconstant(e->loc,"expected 16-bit arithmetic constant");
        }
        return short_value(short_bits(v,bf),bf);
    }
    switch(e->kind){
    case X_FLOAT:{FeQuad q;memcpy(&q,&e->integer,8);memcpy((char *)&q+8,&e->real_hi,8);return q;}
    case X_CAST:return quad_value(p,e->a);
    case X_NEG:return -quad_value(p,e->a);
    case X_ADD:return quad_value(p,e->a)+quad_value(p,e->b);
    case X_SUB:return quad_value(p,e->a)-quad_value(p,e->b);
    case X_MUL:return quad_value(p,e->a)*quad_value(p,e->b);
    case X_DIV:return quad_value(p,e->a)/quad_value(p,e->b);
    case X_INIT_LIST:return quad_value(p,e->a);
    case X_COND:return quad_value(p,p_const_truth(p,e->a)?e->b:e->c);
    case X_VAR:case X_FIELD:case X_INDEX:{
        Expr *v=constant_object(e);if(v&&v!=e)return quad_value(p,v);break;
    }
    default:break;
    }
    fe_nonconstant(e->loc,"expected binary128 arithmetic constant expression");
}
#endif
void p_quad_words(Parser *p,Expr *e,uint64_t *lo,uint64_t *hi){
#if FE_HOST_QUAD
    FeQuad q=quad_value(p,e);memcpy(lo,&q,8);memcpy(hi,(const char *)&q+8,8);
#else
    (void)p;(void)lo;(void)hi;fe_error(e->loc,"binary128 constant folding is unavailable on this host");
#endif
}
uint16_t p_short_word(Parser *p,Expr *e,bool bf){
#if FE_HOST_QUAD
    return short_bits(quad_value(p,e),bf);
#else
    (void)p;(void)bf;fe_error(e->loc,"16-bit host constant folding unavailable");
#endif
}
long double p_const_real(Parser *p,Expr *e){
#if FE_HOST_QUAD
    if(isquad(e)||(e->type->kind==TY_FLOAT&&e->type->bits==16))return (long double)quad_value(p,e);
    if(e->kind==X_CAST&&isquad(e->a)&&e->type->kind==TY_FLOAT){
        FeQuad v=quad_value(p,e->a);
        return e->type->bits==32?(long double)(float)v:e->type->bits==64?(long double)(double)v:(long double)v;
    }
#else
    if(isquad(e))fe_error(e->loc,"binary128 constant folding is unavailable on this host");
#endif
    long double x=0;
    if(e->type->kind!=TY_FLOAT){FoldWord u=const_value(p,e);
        return (e->type->uns||e->type->kind==TY_PTR)?(long double)u:(long double)(FoldSigned)u;}
    switch(e->kind){
    case X_FLOAT:
        if(!e->real_raw)x=expr_get_real(e);
        else if(e->type->bits==32){uint32_t u=(uint32_t)e->integer;
            if(u&0x7fffff)u|=0x400000;
            float f;memcpy(&f,&u,4);x=f;}
        else if(e->type->bits==64){uint64_t u=e->integer;
            if(u&UINT64_C(0xfffffffffffff))u|=UINT64_C(0x8000000000000);
            double d;memcpy(&d,&u,8);x=d;}
        else {unsigned char raw[sizeof(long double)]={0};
            uint64_t u=e->integer;
            if(u&UINT64_C(0x7fffffffffffffff))u|=UINT64_C(0x4000000000000000);
            memcpy(raw,&u,8);memcpy(raw+8,&e->real_exponent,2);memcpy(&x,raw,sizeof x);}
        break;
    case X_CAST:
        /* An integer (in particular a wide _BitInt or __int128) can lie
           just beyond a midpoint in the destination format. Rounding it
           through host long double first can collapse it onto that midpoint
           and produce a different result from one direct conversion. */
        if(fe_is_integer(e->a->type)&&(e->type->bits==32||e->type->bits==64)){
            FoldWord u=const_value(p,e->a);
            if(e->type->bits==32)return e->a->type->uns?(long double)(float)u:(long double)(float)(FoldSigned)u;
            return e->a->type->uns?(long double)(double)u:(long double)(double)(FoldSigned)u;
        }
        x=p_const_real(p,e->a);break;
    case X_NEG:x=-p_const_real(p,e->a);break;
    case X_ADD:case X_SUB:case X_MUL:case X_DIV:{
        long double l=p_const_real(p,e->a),r=p_const_real(p,e->b);
        /* Native targets evaluate binary32/64 arithmetic at its own
           precision. A host long-double intermediate can round a result
           onto a midpoint and then round it the other way a second time. */
        if(e->type->bits==32){
            float a=(float)l,b=(float)r;
            return e->kind==X_ADD?(float)(a+b):e->kind==X_SUB?(float)(a-b):
                   e->kind==X_MUL?(float)(a*b):(float)(a/b);
        }
        if(e->type->bits==64){
            double a=(double)l,b=(double)r;
            return e->kind==X_ADD?(double)(a+b):e->kind==X_SUB?(double)(a-b):
                   e->kind==X_MUL?(double)(a*b):(double)(a/b);
        }
        x=e->kind==X_ADD?l+r:e->kind==X_SUB?l-r:e->kind==X_MUL?l*r:l/r;
        break;
    }
    case X_VAR:case X_FIELD:case X_INDEX:case X_INIT_LIST:{Expr *v=constant_object(e);
        if(!v)fe_nonconstant(e->loc,"initializer is not a floating constant");
        x=p_const_real(p,v);break;}
    case X_COND:x=p_const_real(p,p_const_truth(p,e->a)?e->b:e->c);break;
    default:fe_nonconstant(e->loc,"expected arithmetic constant expression");
    }
    return e->type->bits==32?(long double)(float)x:e->type->bits==64?(long double)(double)x:x;
}
typedef struct StaticIntRead {
    const Var *var;
    const struct StaticIntRead *parent;
} StaticIntRead;
static FoldWord fold_integer(Parser *,Expr *,const StaticIntRead *);
static bool const_test(Parser *p,Expr *e,const StaticIntRead *read){
    /* Static scalar initializers may fold addresses that are not integer
       constant expressions. Do not extend static assertion semantics. */
    if(read){
        bool truth;
        if(fe_static_address_truth(e,&truth))return truth;
        if(e->type->kind!=TY_FLOAT&&e->type->kind!=TY_COMPLEX)
            return fold_integer(p,e,read)!=0;
    }
    return p?const_value(p,e)!=0:p_const_truth(NULL,e);
}
/* Keep arithmetic in the unsigned 128-bit carrier so checking the
   target's signed result never invokes host signed overflow. */
static FoldWord fold_sign(Type *t){
    return fe_is_integer(t)&&!t->uns&&t->bits?((FoldWord)1<<(t->bits-1)):0;
}
static void fold_overflow(Expr *e){
    fe_error(e->loc,"signed integer overflow in constant expression");
}
static const char *try_int_bin(Expr *e,FoldWord a,FoldWord b,FoldWord *out){
    bool uns=e->a->type->uns;FoldWord v=0;
    FoldWord sign=fold_sign(e->type);
    switch(e->kind){
    case X_ADD:
        v=a+b;
        if(sign && !((a^b)&sign) && ((a^v)&sign))return "signed integer overflow in constant expression";
        break;
    case X_SUB:
        v=a-b;
        if(sign && ((a^b)&sign) && ((a^v)&sign))return "signed integer overflow in constant expression";
        break;
    case X_MUL:
        if(sign&&a&&b){
            FoldWord ma=a&sign?0-a:a,mb=b&sign?0-b:b;
            FoldWord limit=sign-!((a^b)&sign);
            if(mb>limit/ma)return "signed integer overflow in constant expression";
        }
        v=a*b;break;
    case X_DIV:case X_MOD:
        if(!b)return "division by zero in constant expression";
        if(!uns && e->type->bits && a==truncate_to((FoldWord)1<<(e->type->bits-1),e->type)&&b==~(FoldWord)0)return "signed division overflow";
        if(e->kind==X_DIV)v=uns?a/b:(FoldWord)((FoldSigned)a/(FoldSigned)b);
        else v=uns?a%b:(FoldWord)((FoldSigned)a%(FoldSigned)b);
        break;
    case X_SHL:case X_SHR:
        if(b>=e->a->type->bits)return "invalid constant shift count";
        if(e->kind==X_SHL && sign && !e->integer && a>((sign-1)>>b))
            return "signed left shift is not representable in constant expression";
        v=e->kind==X_SHL?a<<b:uns?a>>b:(FoldWord)((FoldSigned)a>>b);break;
    case X_AND:v=a&b;break;case X_OR:v=a|b;break;case X_XOR:v=a^b;break;
    case X_EQ:v=a==b;break;case X_NE:v=a!=b;break;
    case X_LT:v=uns?a<b:(FoldSigned)a<(FoldSigned)b;break;case X_LE:v=uns?a<=b:(FoldSigned)a<=(FoldSigned)b;break;
    case X_GT:v=uns?a>b:(FoldSigned)a>(FoldSigned)b;break;case X_GE:v=uns?a>=b:(FoldSigned)a>=(FoldSigned)b;break;
    default:return "not a constant expression";
    }*out=truncate_to(v,e->type);return NULL;
}
static FoldWord fold_integer(Parser *p,Expr *e,const StaticIntRead *read){
    FoldWord a,b;
    switch(e->kind){
    case X_ADDR:return constant_addr(p,e->a);
    case X_INT:{
        FoldWord u=e->integer;if(e->int_bytes){u=0;for(const char *q=e->int_bytes;*q;q++)u=u*10+(*q-'0');}
        return truncate_to(u,e->type);
    }
    case X_VAR:case X_FIELD:case X_INDEX:case X_INIT_LIST:{
        Expr *x=constant_object(e);
        if(x)return fold_integer(p,x,read);
        if(read&&e->kind==X_VAR&&e->static_const_definition_seen){
            const Var *v=e->var;
            /* GCC accepts reads of initialized internal const arithmetic
               objects in static data initializers. Limit this extension to
               integral objects with stable, non-volatile static storage.
               An ordinary const object is still not an ICE. */
            const FeAttrs *va=fe_var_attrs(v);
            if(v->kind==V_OBJECT&&v->internal&&v->defined&&!v->local&&!v->tls&&v->initializer&&
               fe_is_integer(v->type)&&v->type->is_const&&!v->type->is_volatile&&!v->type->is_atomic&&
               !v->type->address_space&&!e->type->is_volatile&&!e->type->is_atomic&&
               !(va&&(va->weak||va->alias))){
                for(const StaticIntRead *r=read;r;r=r->parent)
                    if(r->var==v)fe_nonconstant(e->loc,"cyclic static const initializer");
                StaticIntRead next={v,read};
                return truncate_to(fold_integer(p,v->initializer,&next),e->type);
            }
        }
        break;
    }
    case X_CAST:
        if(e->a->type->kind==TY_COMPLEX&&fe_is_bool(e->type))return p_const_truth(p,e->a);
        if(e->a->type->kind==TY_FLOAT&&fe_is_integer(e->type)){
        #if FE_HOST_QUAD
        FeQuad f=quad_value(p,e->a);
#else
        long double f=p_const_real(p,e->a);
#endif
        if(fe_is_bool(e->type))return f!=0;
        unsigned n=e->type->bits;bool unsigned_type=e->type->uns;
        #if FE_HOST_QUAD
        FeQuad limit=(FeQuad)((FoldWord)1<<(n-1));
#else
        long double limit=(long double)((FoldWord)1<<(n-1));
#endif
        if(unsigned_type)limit*=2;
        #if FE_HOST_QUAD
        FeQuad min=unsigned_type?0:-limit, lower=min-1;
#else
        long double min=unsigned_type?0:-limit, lower=min-1;
#endif
        /* Truncation permits -0.5 -> unsigned zero and, say, -256.5 ->
           signed _BitInt(9). For wide targets min-1 can round to min in
           host extended precision, in which case min itself stays valid. */
        if(!(f<limit && (lower==min?f>=min:f>lower)))
            fe_error(e->loc,"floating constant is out of range for integer conversion");
        if(unsigned_type)return truncate_to((FoldWord)f,e->type);
        return truncate_to((FoldWord)(FoldSigned)f,e->type);}
        return truncate_to(fold_integer(p,e->a,read),e->type);
    case X_LAND:return const_test(p,e->a,read)&&const_test(p,e->b,read);
    case X_LOR:return const_test(p,e->a,read)||const_test(p,e->b,read);
    case X_COND:return fold_integer(p,const_test(p,e->a,read)?e->b:e->c,read);
    case X_NEG:{
        FoldWord operand=fold_integer(p,e->a,read),sign=fold_sign(e->type);
        if(sign && operand==truncate_to(sign,e->type))fold_overflow(e);
        return truncate_to(0-operand,e->type);
    }
    case X_NOT:return !const_test(p,e->a,read);
    case X_BNOT:return truncate_to(~fold_integer(p,e->a,read),e->type);
    default:break;
    }
    if(!e->a||!e->b||e->kind<X_ADD||e->kind>X_NE)fe_nonconstant(e->loc,"expected integer constant expression");
    if(e->a->type->kind==TY_FLOAT && e->kind>=X_LT && e->kind<=X_NE){
        #if FE_HOST_QUAD
        FeQuad l=quad_value(p,e->a),r=quad_value(p,e->b);
#else
        long double l=p_const_real(p,e->a),r=p_const_real(p,e->b);
#endif
        switch(e->kind){case X_LT:return l<r;case X_GT:return l>r;case X_LE:return l<=r;case X_GE:return l>=r;case X_EQ:return l==r;default:return l!=r;}
    }
    if(!p&&(e->kind==X_EQ||e->kind==X_NE)){
        bool l,r;
        if(fe_static_address_truth(e->a,&l)&&fe_static_address_truth(e->b,&r)&&!(l&&r))
            return (e->kind==X_EQ)==(l==r);
    }
    a=fold_integer(p,e->a,read);b=fold_integer(p,e->b,read);
    FoldWord result;
    const char *error=try_int_bin(e,a,b,&result);
    if(error)fe_error(e->loc,"%s",error);
    return result;
}
static FoldWord const_value(Parser *p,Expr *e){
    return fold_integer(p,e,NULL);
}
uint64_t p_const(Parser *p,Expr *e){return (uint64_t)const_value(p,e);}
static bool const_complex_truth(Parser *p,Expr *e){
    switch(e->kind){
    case X_COMPLEX_VALUE:{
        /* Both components must be arithmetic constant expressions even
           if the first is already nonzero. */
        #if FE_HOST_QUAD
        FeQuad real=quad_value(p,e->a),imag=quad_value(p,e->b);
#else
        long double real=p_const_real(p,e->a),imag=p_const_real(p,e->b);
#endif
        return real!=0||imag!=0;
    }
    case X_COND:
        return const_complex_truth(p,p_const_truth(p,e->a)?e->b:e->c);
    case X_CAST:case X_INIT_LIST:
        if(e->a&&e->a->type->kind==TY_COMPLEX&&compatible(e->type,e->a->type))
            return const_complex_truth(p,e->a);
        break;
    case X_VAR:case X_FIELD:case X_INDEX:{
        Expr *v=constant_object(e);
        if(v&&v!=e)return const_complex_truth(p,v);
        break;
    }
    default:break;
    }
    fe_nonconstant(e->loc,"expected arithmetic constant expression for complex truth conversion");
}
bool p_const_truth(Parser *p,Expr *e){
    bool truth;
    if(e->type->kind==TY_COMPLEX)return const_complex_truth(p,e);
#if FE_HOST_QUAD
    if(isquad(e))return quad_value(p,e)!=0;
#endif
    if(!p&&fe_static_address_truth(e,&truth))return truth;
    return e->type->kind==TY_FLOAT?p_const_real(p,e)!=0:const_value(p,e)!=0;
}
void p_const_words(Parser *p,Expr *e,uint64_t *lo,uint64_t *hi){
    FoldWord u=const_value(p,e);*lo=(uint64_t)u;*hi=(uint64_t)(u>>64);
}
void p_static_init_words(Expr *e,uint64_t *lo,uint64_t *hi){
    StaticIntRead root={0};
    FoldWord u=fold_integer(NULL,e,&root);*lo=(uint64_t)u;*hi=(uint64_t)(u>>64);
}
#include "expr_object_size.inc"
bool p_try_integer_truth(Expr *e,bool *out){
    FoldWord value;if(!bos_integer(e,&value))return false;
    *out=value!=0;return true;
}
bool p_try_integer_words(Expr *e,uint64_t *lo,uint64_t *hi){
    FoldWord value;if(!bos_integer(e,&value))return false;
    *lo=(uint64_t)value;*hi=(uint64_t)(value>>64);return true;
}
static Expr *zero(Type *t,SrcLoc at){
    if(t->kind==TY_COMPLEX)return complex_from_real(mk(X_FLOAT,t->base,at,NULL,NULL),t);
    if(aggregate(t)||t->kind==TY_ARRAY||t->kind==TY_VECTOR)return mk(X_INIT_LIST,t,at,NULL,NULL);
    if(t->kind==TY_FLOAT)return mk(X_FLOAT,t,at,NULL,NULL);
    return integer(at,t,0);
}
static void complete_array(Type *t,size_t n,SrcLoc at){
    if(n>UINT_MAX || (t->base->size && n>UINT_MAX/t->base->size))fe_error(at,"array initializer too large");
    t->count=n;t->size=(unsigned)(n*t->base->size);t->incomplete=false;
}
/* A cursor identifies the current subobject relative to this pair of braces.
   Advancing from the deepest designator handles both brace elision and the
   implicit item immediately following a nested designator. */
typedef struct {
    Type *parent;size_t index;Field *field;
    size_t range_first,range_last;bool ranged;
} MemberPos;
typedef struct {
    MemberPos *data;size_t n,cap;
    Field *flex_field;
    Type *flex_array; /* object-only incomplete view, never a record member type */
    Expr **next_slot;size_t next_index; /* root array only; invalidated on every other write */
} Cursor;
static Type *copy_type(Type *t){
    Type *copy=fe_ast_alloc(sizeof(*copy));*copy=*t;return copy;
}
static Field *next_init_field(Field *f,size_t *i){
    while(f&&fe_field_is_padding(f)){f=f->next;++*i;}
    return f;
}
static void cursor_push(Cursor *c,Type *t,size_t i,Field *f){
    /* Array/vector types use the fields/base union for an element type. */
    if(t->kind==TY_ARRAY||t->kind==TY_VECTOR)f=NULL;
    f=next_init_field(f,&i);
    if(t->kind==TY_UNION)i=0;
    if(c->n==c->cap){c->cap=c->cap?2*c->cap:8;MemberPos *grown=realloc(c->data,c->cap*sizeof *grown);if(!grown)fe_error((SrcLoc){0},"out of memory");c->data=grown;}
    c->data[c->n++]=(MemberPos){.parent=t,.index=i,.field=f};
}
static Type *member_type(const Cursor *c,MemberPos m,SrcLoc at){
    if(m.parent->kind==TY_VECTOR){
        if(m.index>=m.parent->count)fe_error(at,"excess vector initializer lanes");
        return m.parent->base;
    }
    if(m.parent->kind==TY_ARRAY) {
        if(!m.parent->incomplete && m.index>=m.parent->count)fe_error(at,"excess array initializer");
        if(m.index>=UINT_MAX/(m.parent->base->size?m.parent->base->size:1))fe_error(at,"array initializer too large");
        return m.parent->base;
    }
    if(!m.field)fe_error(at,"excess member initializer");
    Type *t=m.field->type;
    if(t->kind==TY_ARRAY&&t->incomplete){
        if(m.field!=c->flex_field)fe_error(at,"flexible array member initializer requires a GNU static object");
        return c->flex_array;
    }
    return t;
}
static void cursor_next(Cursor *c){
    while(c->n){
        MemberPos *m=&c->data[c->n-1];
        m->index++;
        if(m->parent->kind==TY_ARRAY||m->parent->kind==TY_VECTOR){
            if(m->parent->incomplete||m->index<m->parent->count)return;
        }else if(m->parent->kind!=TY_UNION && m->field){
            m->field=next_init_field(m->field->next,&m->index);
            if(m->field)return;
        }
        c->n--;
    }
}
/* Initializer lists are sparse: each element records its position in the
   aggregate. The object is zeroed before the list is consumed, so skipped
   positions need neither an AST node nor a store. Elements stay sorted and
   unique; a later designator replaces or merges the element at its index. */
static void init_write(Expr *root,Cursor *c,Expr *item,SrcLoc at){
    Expr *list=root;
    /* A Cursor belongs to one pair of braces. A sequential root-array write
       can start at the link we just left, rather than rewalking its prefix.
       Invalidate before any replacement or nested write. */
    bool flat_array=c->n==1 && c->data[0].parent->kind==TY_ARRAY;
    Expr **next=flat_array && c->data[0].index==c->next_index ? c->next_slot : NULL;
    c->next_slot=NULL;
    for(size_t level=0;level<c->n;level++){
        MemberPos m=c->data[level];Type *t=member_type(c,m,at);
        if(m.parent->kind==TY_UNION){
            if(list->field!=m.field)list->a=NULL;
            list->field=m.field;
        }
        Expr **slot=level==0&&next?next:&list->a;
        while(*slot&&fe_expr_index(*slot)<m.index)slot=&(*slot)->next;
        if(level+1==c->n){
            fe_expr_set_index(item,m.index);
            if(*slot&&fe_expr_index(*slot)==m.index)item->next=(*slot)->next;
            else item->next=*slot;
            *slot=item;
            if(flat_array){c->next_slot=&item->next;c->next_index=m.index+1;}
        }else{
            Expr *old=*slot;
            if(!old||fe_expr_index(old)!=m.index||old->kind!=X_INIT_LIST||old->has_range_init){
                Expr *newlist=mk(X_INIT_LIST,t,at,NULL,NULL);
                fe_expr_set_index(newlist,m.index);
                if(old&&fe_expr_index(old)==m.index){
                    newlist->next=old->next;
                    /* A constant string is an array image. Preserve its
                       unmodified elements in a later nested designator.
                       A saved runtime aggregate instead initializes this
                       whole object, so a nested override replaces it. */
                    if(t->kind==TY_ARRAY&&old->kind==X_STRING&&!old->has_range_init){
                        unsigned width=t->base->size;
                        Expr **entry=&newlist->a;
                        for(size_t i=0;i<old->len;i+=width){
                            uint64_t word=0;
                            for(unsigned j=0;j<width;j++)word|=(uint64_t)(unsigned char)old->str_bytes[i+j]<<(8*j);
                            Expr *image=integer(old->loc,t->base,word);
                            fe_expr_set_index(image,i/width);
                            *entry=image;entry=&image->next;
                        }
                    }
                }else newlist->next=old;
                *slot=newlist;list=newlist;
            }else list=old;
        }
    }
}
static bool range_constant(Expr *e);
static const Expr *range_constant_object(const Expr *e){
    const Expr *x=e;
    while(x->kind==X_CAST)x=x->a;
    if(x->kind==X_VAR&&fe_var_initializer(x->var)&&
       (x->var->is_constexpr||!strncmp(x->var->name,".c23.compound.",14)))
        return fe_var_initializer(x->var);
    return NULL;
}
/* GNU stores a nonconstant range initializer as one saved value. In
   particular a saved record is opaque to a later nested override, while
   a constant braced image can still be updated member by member. */
static bool range_constant(Expr *e){
    if(e->kind==X_INIT_LIST){
        for(Expr *x=e->a;x;x=x->next)if(!range_constant(x))return false;
        return true;
    }
    if(e->kind==X_COMPLEX_VALUE)return range_constant(e->a)&&range_constant(e->b);
    if(constant_form(e)||p_is_ice(e)||fe_static_asm_addressable(e))return true;
    if(e->kind==X_COND&&p_is_ice(e->a))
        return range_constant(p_const_truth(NULL,e->a)?e->b:e->c);
    const Expr *object=range_constant_object(e);
    return object&&object!=e&&range_constant((Expr*)object);
}
static Expr *range_clone(const Expr *e){
    Expr *r=fe_ast_alloc(sizeof(*r));*r=*e;r->next=NULL;
    fe_expr_clone_meta(r,e);
    if(e->kind==X_INIT_LIST&&!e->has_range_init){
        /* Descendant overrides must not modify another member of the range
           or the original immutable recipe. Non-list expressions are pure
           AST shapes and can share their non-initializer children. */
        Expr **dst=&r->a;
        for(const Expr *x=e->a;x;x=x->next){*dst=range_clone(x);dst=&(*dst)->next;}
        *dst=NULL;
    }
    return r;
}
static void range_write(Expr *root,Cursor *c,size_t level,const Expr *value,
                        const Expr *saved,SrcLoc at){
    if(level==c->n){
        Expr *item;
        if(saved){
            item=fe_ast_alloc(sizeof(*item));*item=*value;
            item->next=NULL;item->has_range_init=0;item->large_index=0;
            fe_expr_set_range_init(item,saved);
        }else item=range_clone(value);
        init_write(root,c,item,at);return;
    }
    MemberPos *m=&c->data[level];
    if(!m->ranged){range_write(root,c,level+1,value,saved,at);return;}
    for(size_t n=m->range_first;;n++){
        m->index=n;
        range_write(root,c,level+1,value,saved,at);
        if(n==m->range_last)break;
    }
}
static const char constexpr_representation[]=
    "'constexpr' initializer not representable in type of object";
static Expr *string_init(Type *t,Expr *e,bool exact){
    size_t units=e->len/e->type->base->size, width=t->base->size;
    Type *src=e->type->base,*dst=t->base;
    /* Byte strings can initialize any of the three character types. Wider
       strings require an element type compatible with the code unit type,
       not just an integer of the same width. Ignore cv but not _Atomic. */
    bool valid=!dst->is_atomic&&(src->size==1 ?
        dst->kind==TY_INT&&dst->rank==1&&dst->bits==8 :
        fe_types_compatible(src,dst,true));
    if(!valid){
        const char *name=src->is_plain_char?"char":src->size==1?"unsigned char":
            src->size==2?"unsigned short":src->uns?"unsigned int":"int";
        fe_semantic_error(e->loc,"cannot initialize array from a string literal with type array of '%s'",name);
        /* Never copy bytes using the wrong element width. Complete an
           unknown bound so later declarations can still be checked. */
        if(t->incomplete)complete_array(t,units,e->loc);
        return zero(t,e->loc);
    }
    if(t->incomplete)complete_array(t,units,e->loc);
    if(units-1>t->count)fe_error(e->loc,"string exceeds array bound");
    if(e->len>t->size)e->len=t->size;
    if(exact&&e->type->base->uns!=t->base->uns){
        /* The bytes encode values in the literal's element type
           (including plain-char mode and C23's unsigned u8 type).
           Copying the representation is ordinarily permitted, but
           constexpr requires each destination value to be exact. */
        for(size_t i=width-1;i<e->len;i+=width)if((unsigned char)e->str_bytes[i]&128){
            fe_semantic_error(e->loc,"%s",constexpr_representation);
            break;
        }
    }
    e->type=t;return e;
}
/* C23 constexpr initialization is stricter than ordinary assignment.
   Check the source value before the implicit conversion; a written cast
   has already changed the expression's value and is not rejected here. */
static Expr *init_assignment(Parser *p,Expr *e,Type *t,bool exact,bool arithmetic_detail){
    if(exact&&t->kind==TY_COMPLEX){
        if(arith(e->type)){
            Expr *re=init_assignment(p,e,t->base,true,true);
            return complex_from_real(re,t);
        }
        Expr *re,*im;
        if(p_constant_complex_parts(e,&re,&im)){
            re=init_assignment(p,re,t->base,true,true);
            im=init_assignment(p,im,t->base,true,true);
            return mk(X_COMPLEX_VALUE,t,e->loc,re,im);
        }
    }
    if(exact&&fe_is_integer(t)&&!p_is_ice(e)){
        if(ptr(e->type)||e->type->kind==TY_ARRAY)
            fe_semantic_error(e->loc,"initialization of integer from pointer without a cast");
        fe_semantic_error(e->loc,constexpr_arithmetic(e)?
            "'constexpr' integer initializer is not an integer constant expression":
            "initializer element is not constant");
        return zero(t,e->loc);
    }
    if(exact&&t->kind==TY_FLOAT){
        if(e->type->kind==TY_COMPLEX){
            fe_semantic_error(e->loc,"'constexpr' initializer for a real type is of complex type");
            return zero(t,e->loc);
        }
        if(!constexpr_arithmetic(e)){
            fe_semantic_error(e->loc,"initializer element is not a constant expression");
            if(arithmetic_detail)
                fe_semantic_error(e->loc,"'constexpr' initializer is not an arithmetic constant expression");
            return zero(t,e->loc);
        }
    }
    if(exact&&fe_is_integer(e->type)){
        if(fe_is_integer(t)||t->kind==TY_FLOAT){
            FoldWord v=const_value(p,e);
            bool negative=!e->type->uns&&(FoldSigned)v<0;
            FoldWord magnitude=negative?0-v:v;
            bool fits=true;
            if(fe_is_bool(t))fits=!negative&&magnitude<=1;
            else if(fe_is_integer(t)){
                unsigned n=t->bits;
                FoldWord lim=(FoldWord)1<<(n-1);
                fits=t->uns ? !negative && (n==128 || magnitude<lim*2)
                            : negative ? magnitude<=lim : magnitude<lim;
            }else{
                unsigned precision=t->bits==16?(t->float_family==FE_FLOAT_BF16?8:11):t->bits==32?24:t->bits==64?53:t->bits==128?113:64;
                /* Only binary16 has an exponent range smaller than the
                   integer carrier. Its largest finite value is below 2^16;
                   the significand check also excludes the final 31 integers. */
                if(t->bits==16&&t->float_family!=FE_FLOAT_BF16&&(magnitude>>16))
                    fits=false;
                /* The low bits falling below the significand must all be
                   zero. This uses the integer carrier even for _BitInt(128). */
                FoldWord limit=(FoldWord)1<<precision;
                while(magnitude>=limit){
                    if(magnitude&1){fits=false;break;}
                    magnitude>>=1;
                }
            }
            if(!fits){
                if((!p->options||!p->options->no_warn_overflow)&&
                   !fe_is_bool(t)&&fe_is_integer(t)&&!t->uns&&t->bits<e->type->bits)
                    fe_warn(e->loc,"overflow in conversion from %u-bit integer to signed %u-bit integer [-Woverflow]",
                            e->type->bits,t->bits);
                fe_semantic_error(e->loc,"%s",constexpr_representation);
                return zero(t,e->loc);
            }
        }
    }
    /* Binary16 and bfloat16 have the same storage width but different
       ranges and precision. A conversion in either direction can lose values. */
    bool cross_short=t->bits==16&&e->type->bits==16&&
        ((t->float_family==FE_FLOAT_BF16)!=(e->type->float_family==FE_FLOAT_BF16));
    if(exact&&e->type->kind==TY_FLOAT&&t->kind==TY_FLOAT&&
       (cross_short||t->bits!=e->type->bits)&&raw_signals(e)){
        fe_semantic_error(e->loc,"%s",constexpr_representation);
        return zero(t,e->loc);
    }
    if(exact&&e->type->kind==TY_FLOAT&&t->kind==TY_FLOAT&&
       (cross_short||t->bits<e->type->bits)){
#if FE_HOST_QUAD
        FeQuad src=quad_value(p,e);
        FeQuad dst=t->bits==16?short_value(short_bits(src,t->float_family==FE_FLOAT_BF16),t->float_family==FE_FLOAT_BF16):t->bits==32?(FeQuad)(float)src:t->bits==64?(FeQuad)(double)src:(FeQuad)(long double)src;
#else
        long double src=p_const_real(p,e);
        long double dst=t->bits==32?(long double)(float)src:(long double)(double)src;
#endif
        if(src==src&&src!=dst){
            fe_semantic_error(e->loc,"%s",constexpr_representation);
            return zero(t,e->loc);
        }
    }
    return assign_context(p,e,t,"initialization");
}
static Expr *initializer(Parser *p,Type *t,bool flex_allowed,bool exact,bool static_duration,bool arithmetic_detail){
    /* Initialization completes this object's array, not the declaration's
       possibly shared incomplete type (e.g. typedef int A[]). */
    if(t->kind==TY_ARRAY&&t->incomplete)t=copy_type(t);
    Tok tok=p_peek(p);
    size_t brace=p->pos;
    if(!p_accept(p,"{")){
        Expr *e=p_assignment(p);
        /* Parentheses and a generic selection do not turn the selected
           string literal into an arbitrary array expression (N3605). */
        if(t->kind==TY_ARRAY&&fe_is_integer(t->base)&&e->kind==X_STRING)
            return string_init(t,e,exact);
        return init_assignment(p,e,t,exact,arithmetic_detail);
    }
    if(p->options&&p->options->parse_observe)
        p->options->parse_observe(p->options->parse_observe_ctx,FE_PARSE_INITIALIZER,brace,brace+1,NULL);
    if(fe_eq(p_peek(p),"}"))p_c11_compat(p,tok.loc,"ISO C forbids empty initializer braces before C23");
    if(t->kind==TY_VECTOR){
        Expr *list=mk(X_INIT_LIST,t,tok.loc,NULL,NULL),**tail=&list->a;
        for(size_t lane=0;!p_accept(p,"}");lane++){
            if(lane==t->count)fe_error(p_peek(p).loc,"excess vector initializer lanes");
            *tail=initializer(p,t->base,false,exact,static_duration,true);
            fe_expr_set_index(*tail,lane);tail=&(*tail)->next;
            if(!p_accept(p,",")){p_expect(p,"}");break;}
        }
        return list;
    }
    if(!aggregate(t)&&t->kind!=TY_ARRAY){
        if(p_accept(p,"}"))return zero(t,tok.loc);
        Expr *e=initializer(p,t,false,exact,static_duration,arithmetic_detail);p_accept(p,",");p_expect(p,"}");return e;
    }
    Expr *list=mk(X_INIT_LIST,t,tok.loc,NULL,NULL);
    size_t n=0;Cursor c={0};cursor_push(&c,t,0,t->fields);
    if(flex_allowed&&t->kind==TY_STRUCT){
        Field *tail=t->fields;
        while(tail&&tail->next)tail=tail->next;
        if(tail&&tail->type->kind==TY_ARRAY&&tail->type->incomplete){
            c.flex_field=tail;
            c.flex_array=copy_type(tail->type);
        }
    }
    while(!p_accept(p,"}")){
        Tok at=p_peek(p);Type *dst=t;bool range=false;
        bool designated=fe_eq(at,".")||fe_eq(at,"[");
        if(designated){
            c.n=0;
            do{
                if(p_accept(p,"[")){
                    if(dst->kind!=TY_ARRAY)fe_error(at.loc,"array designator requires array");
                    Expr *index=conditional(p);uint64_t i=0;
                    if(!fe_is_integer(index->type))fe_semantic_error(index->loc,"array designator index is not of integer type");
                    else i=p_const(p,index);
                    cursor_push(&c,dst,i,NULL);
                    if(p_accept(p,"...")){
                        if(!p->options||!p->options->gnu)fe_error(at.loc,"unsupported array range designator");
                        p_pedantic(p,at.loc,"ISO C forbids specifying range of elements to initialize");
                        Expr *bound=conditional(p);uint64_t last=i;
                        if(!fe_is_integer(bound->type))fe_semantic_error(bound->loc,"array designator endpoint is not of integer type");
                        else last=p_const(p,bound);
                        if(last<i || (!dst->incomplete&&last>=dst->count) ||
                           last>=UINT_MAX/(dst->base->size?dst->base->size:1))
                            fe_error(at.loc,"invalid designator range");
                        if(i<last){
                            MemberPos *m=&c.data[c.n-1];
                            m->ranged=true;m->range_first=i;m->range_last=last;range=true;
                        }
                    }
                    p_expect(p,"]");
                }else{p_expect(p,".");Tok name=p_next(p);
                    for(FieldPath *path=require_member(p,dst,name);path;path=path->next){
                        cursor_push(&c,dst,dst->kind==TY_UNION?0:path->index,path->f);dst=path->f->type;
                    }
                }
                dst=member_type(&c,c.data[c.n-1],at.loc);
            }while(fe_eq(p_peek(p),".")||fe_eq(p_peek(p),"["));
            p_expect(p,"=");
        }else{
            if(!c.n)fe_error(at.loc,"excess initializer");
            dst=member_type(&c,c.data[c.n-1],at.loc);
        }
        Expr *v=NULL;
        if(fe_eq(p_peek(p),"{")){
            if(!aggregate(dst)&&dst->kind!=TY_ARRAY&&dst->kind!=TY_VECTOR)
                fe_warn(at.loc,"braces around scalar initializer");
            v=initializer(p,dst,false,exact,static_duration,true);
        }
        else {
            v=p_assignment(p);
            /* The optional braces can enclose a single literal, even if
               it appeared only after generic replacement. A designator or
               preceding element selects a subobject instead. */
            if(!designated&&!n&&t->kind==TY_ARRAY&&fe_is_integer(t->base)&&v->kind==X_STRING){
                free(c.data);p_accept(p,",");p_expect(p,"}");
                return string_init(t,v,exact);
            }
            for(;;){
                if(dst->kind==TY_ARRAY&&v->kind==X_STRING&&fe_is_integer(dst->base)){
                    v=string_init(dst==c.flex_array?copy_type(dst):dst,v,exact);break;
                }
                if(aggregate(dst)&&compatible(dst,v->type))break;
                /* GCC permits brace elision into vector lanes when the
                   containing array/record is initialized by scalars.
                   A vector-valued expression still initializes a whole vector. */
                if(dst->kind==TY_VECTOR&&v->type->kind==TY_VECTOR){
                    v=init_assignment(p,v,dst,exact,true);break;
                }
                if(!aggregate(dst)&&dst->kind!=TY_ARRAY&&dst->kind!=TY_VECTOR){v=init_assignment(p,v,dst,exact,true);break;}
                cursor_push(&c,dst,0,dst->fields);dst=member_type(&c,c.data[c.n-1],at.loc);
            }
        }
        if(!range)init_write(list,&c,v,at.loc);
        else {
            /* Static constraints apply to every written range initializer,
               even when a later designator will discard all its stores. */
            if(static_duration)fe_validate_static_initializer(v->type,v);
            bool constant=static_duration||range_constant(v);
            const Expr *image=v;
            if(constant&&(aggregate(v->type)||v->type->kind==TY_ARRAY)){
                const Expr *object=range_constant_object(v);
                if(object&&object->type->size==v->type->size&&
                   (object->kind==X_INIT_LIST||object->kind==X_STRING))
                    image=object;
            }
            range_write(list,&c,0,image,constant?NULL:v,at.loc);
            for(size_t j=0;j<c.n;j++)c.data[j].ranged=false;
        }
        if(c.data[0].index>=n)n=c.data[0].index+1;
        cursor_next(&c);
        if(!p_accept(p,",")){p_expect(p,"}");break;}
    }
    free(c.data);if(t->kind==TY_ARRAY&&t->incomplete)complete_array(t,n,tok.loc);
    if(c.flex_field){
        size_t ordinal=0;
        for(Field *f=t->fields;f!=c.flex_field;f=f->next)ordinal++;
        Expr *tail=list->a;
        while(tail&&fe_expr_index(tail)<ordinal)tail=tail->next;
        if(tail&&fe_expr_index(tail)==ordinal){
            p_pedantic(p,tail->loc,"initialization of a flexible array member is a GNU extension");
            /* Multiple clauses may grow the final initializer beyond an
               earlier braced value. Count its completed shape, not the tag. */
            size_t count=0;
            if(tail->kind==X_STRING)count=tail->len/c.flex_array->base->size;
            else if(tail->kind==X_INIT_LIST)for(Expr *e=tail->a;e;e=e->next)if(fe_expr_index(e)+1>count)count=fe_expr_index(e)+1;
            else fe_error(tail->loc,"invalid flexible array member initializer");
            complete_array(c.flex_array,count,tail->loc);tail->type=c.flex_array;
        }
    }
    return list;
}
Expr *p_initializer(Parser *p,Type *t){return initializer(p,t,false,false,p_file_scope(p),false);}
Expr *p_object_initializer(Parser *p,Var *v){
    Type *t=v->type;
    if(t->kind==TY_ARRAY){
        bool empty=empty_braces(p);
        if(t->incomplete&&empty&&p->options&&!p->extension_expression&&
           (p->options->warn_pedantic||p->options->pedantic_errors))
            fe_semantic_error(v->loc,"zero or negative size array '%s'",v->name);
        if(!empty&&init_vla(t)){
            SrcLoc at=p_peek(p).loc;
            fe_semantic_error(at,"variable-sized object may not be initialized except with an empty initializer");
            discard_initializer(p);
            return zero(t,at);
        }
    }
    /* GCC permits this static-object extension even in -std=c11/c23
       without -pedantic-errors. initializer() diagnoses actual tail
       initialization through p_pedantic; automatic and constexpr objects
       and nested flexible members remain ineligible. */
    return initializer(p,v->type,p->options&&!v->local&&!v->is_constexpr,
                       v->is_constexpr,!v->local,false);
}
