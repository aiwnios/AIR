static FoldWord truncate_to(FoldWord u,Type *t) {
  if (fe_is_bool(t))return !!u;
  unsigned n = t->bits;
  if (n && n<128) {
    FoldWord mask = ((FoldWord)1 << n)-1;
    u &= mask;
    if (!t->uns && (u>>(n-1)))u |= ~mask;
  }
  return u;
}
static uint64_t constant_addr(Parser *p,Expr *e) {
  if (e->kind==X_DEREF)return p_const(p,e->a);
  if (e->kind==X_FIELD)return constant_addr(p,e->a)+e->field->offset;
  if (e->kind==X_INDEX)return p_const(p,e->a)+e->type->size*p_const(p,e->b);
  fe_nonconstant(e->loc,"address is not an integer constant");
}
static Expr *constant_object(Expr *e);
static Expr *constant_aggregate_value(Expr *e) {
  if (!e||(!aggregate(e->type)&&e->type->kind!=TY_ARRAY))return e;
  if (e->kind==X_VAR||e->kind==X_CAST||e->kind==X_FIELD||e->kind==X_INDEX)
  return constant_object(e);
  return e;
}
static Expr *constant_object(Expr *e) {
  if (e->kind==X_INIT_LIST&&e->constexpr_literal)
  return aggregate(e->type) || e->type->kind == TY_ARRAY ? e : e->a;
  if (e->kind==X_CAST&&aggregate(e->type)&&fe_types_compatible(e->type,e->a->type,true))
  return constant_object(e->a);
  if (e->kind==X_INDEX && p_is_ice(e->b)) {
    uint64_t i = p_const(NULL,e->b);
    Expr *base = e->a;
    while (base->kind==X_CAST)base = base->a;
    if (base->type->kind!=TY_ARRAY || i>=base->type->count)return NULL;
    Expr *init = base->kind == X_STRING ? base : constant_object(base);
    if (!init)return NULL;
    if (init->kind==X_STRING) {
      size_t w = e->type->size, off = (size_t)i*w;
      uint64_t v = 0;
      if (w>8)return NULL;
      for (size_t j=0;j<w && off+j<init->len;j++)v |= (uint64_t)(unsigned char)init->str_bytes[off+j]
          << (8*j);
      return integer(e->loc,e->type,v);
    }
    if (init->kind!=X_INIT_LIST)return NULL;
    Expr *x = init->a;
    while (x&&fe_expr_index(x)!=i)x = x->next;
    return x ? constant_aggregate_value(x) : zero(e->type,e->loc);
  }
  if (e->kind==X_VAR && e->var->is_constexpr) {
    Expr *value = e->var->initializer;
    if (value&&aggregate(e->type)&&(value->kind==X_CAST||value->kind==X_VAR||
                                      value->kind==X_FIELD||value->kind==X_INDEX))
    return constant_object(value);
    return value;
  }
  if (e->kind==X_FIELD) {
    if (e->a->type->kind==TY_COMPLEX) {
      Expr *real, *imag;
      if (e->type->is_volatile||e->a->type->is_volatile||
               !p_constant_complex_parts(e->a,&real,&imag))return NULL;
      return e->field->offset ? imag : real;
    }
    Expr *base = constant_object(e->a);
    if (!base||base->kind!=X_INIT_LIST)return NULL;
    Expr *x = base->a;
    if (e->a->type->kind==TY_UNION) {
      Field *active = base->field;
      if (!active) {
        active = e->a->type->fields;
        while (active&&fe_field_is_padding(active))active = active->next;
      }
      if (active!=e->field)return NULL;
      return x ? constant_aggregate_value(x) : zero(e->type,e->loc);
    }
    size_t ordinal = 0;
    for (Field *f=e->a->type->fields;f&&f!=e->field;f=f->next)ordinal++;
    while (x&&fe_expr_index(x)<ordinal)x = x->next;
    if (x&&fe_expr_index(x)!=ordinal)x = NULL;
    return x ? constant_aggregate_value(x) : zero(e->type,e->loc);
  }
  return NULL;
}
/* Keep the scalar conversions induced by each stage of a complex cast
   (narrowing then widening must not regain the lost information). */
bool p_constant_complex_parts(Expr *e,Expr **real,Expr **imag) {
  if (!e||e->type->kind!=TY_COMPLEX)return false;
  if (e->kind==X_COMPLEX_VALUE) {
    *real = e->a;
    *imag = e->b;
    return true;
  }
  Expr *source = NULL;
  if (e->kind==X_CAST)source = e->a;
  else if (e->kind==X_INIT_LIST&&e->a&&!e->a->next)source = e->a;
  else if (e->kind==X_VAR&&fe_var_initializer(e->var)&&!strncmp(e->var->name,".c23.compound.",14))
  source = fe_var_initializer(e->var);
  else if (e->kind==X_VAR||e->kind==X_FIELD||e->kind==X_INDEX)source =
      constant_object(e);
  if (!source||source==e||!p_constant_complex_parts(source,real,imag))return false;
  *real = p_convert(*real,e->type->base);
  *imag = p_convert(*imag,e->type->base);
  return true;
}
bool p_is_ice(Expr *e) {
  if (!e||!fe_is_integer(e->type))return false;
  switch (e->kind) {
    case X_INT : return true;
    case X_VAR : case X_FIELD : case X_INDEX : case X_INIT_LIST : {
      Expr *x = constant_object(e);
      return x && p_is_ice(x);
    }
    case X_CAST : return e->a->kind == X_FLOAT || p_is_ice(e->a);
    case X_NEG : case X_BNOT : case X_NOT : return p_is_ice(e->a);
    case X_COND : return p_is_ice(e->a) && p_is_ice(const_value(NULL,e->a)?e->b:e->c);
    case X_LAND : case X_LOR :
    if (!p_is_ice(e->a))return false;
    if ((const_value(NULL,e->a)!=0)==(e->kind==X_LOR))return true;
    return p_is_ice(e->b);
    default : return e->kind >= X_ADD && e->kind <= X_NE && p_is_ice(e->a)
        && p_is_ice(e->b);
  }
}
/* An arithmetic constant expression can contain a float anywhere along
   an explicit cast chain. Keep this separate from C's stronger ICE rule,
   which applies to constexpr integer destinations and static assertions. */
static bool constexpr_arithmetic(Expr *e) {
  if (!e||!arith(e->type))return false;
  switch (e->kind) {
    case X_INT : case X_FLOAT : return true;
    case X_VAR : case X_FIELD : case X_INDEX : case X_INIT_LIST :
    return constexpr_arithmetic(constant_object(e));
    case X_CAST : case X_NEG : case X_NOT : case X_BNOT :
    return constexpr_arithmetic(e->a);
    case X_COND :
    return constexpr_arithmetic(e->a) &&
    constexpr_arithmetic(p_const_truth(NULL,e->a)?e->b:e->c);
    case X_LAND : case X_LOR :
    if (!constexpr_arithmetic(e->a))return false;
    return p_const_truth(NULL,e->a) == (e->kind == X_LOR) ||
    constexpr_arithmetic(e->b);
    default :
    return e->kind >= X_ADD && e->kind <= X_NE &&
    constexpr_arithmetic(e->a) && constexpr_arithmetic(e->b);
  }
}
/* A constexpr pointer object stores only the null pointer. Verify the
   permitted value without address evaluation or pointer dereferencing. */
static bool constexpr_null_pointer(Parser *p,Expr *e) {
  if (!e)return false;
  switch (e->kind) {
    case X_INT : return const_value(p,e) == 0;
    case X_VAR : case X_FIELD : case X_INDEX : case X_INIT_LIST :
    return constexpr_null_pointer(p,constant_object(e));
    case X_CAST :
    if (ptr(e->a->type)||e->a->type->kind==TY_NULLPTR)return constexpr_null_pointer(p,e->a);
    return p_is_ice(e->a) && const_value(p,e->a) == 0;
    case X_COND :
    return constexpr_arithmetic(e->a) &&
    constexpr_null_pointer(p,p_const_truth(p,e->a)?e->b:e->c);
    default : return false;
  }
}
/* Check the lowered initializer tree after the per-assignment checks.
   This also covers copies of already initialized aggregate constants. */
void p_check_constexpr(Parser *p,Expr *e) {
  if (e->kind==X_INIT_LIST) {
    for (Expr *i=e->a;i;i=i->next)p_check_constexpr(p,i);
  } else if (e->kind==X_COMPLEX_VALUE) {
    p_check_constexpr(p,e->a);
    p_check_constexpr(p,e->b);
  } else if (e->kind==X_STRING&&e->type->kind==TY_ARRAY) {
    return;
  } else if (ptr(e->type)||e->type->kind==TY_NULLPTR) {
    if (!constexpr_null_pointer(p,e))
    fe_semantic_error(e->loc,"'constexpr' pointer initializer is not null");
  } else if (e->type->kind==TY_FLOAT) {
    if (constexpr_arithmetic(e))(void)p_const_real(p,e);
    else fe_semantic_error(e->loc,"initializer element is not a constant expression");
  } else if (fe_is_integer(e->type)) {
    if (p_is_ice(e))(void)const_value(p,e);
    else fe_semantic_error(e->loc,"initializer element is not constant");
  } else if (e->kind==X_CAST&&
             ((e->type->kind==TY_COMPLEX&&e->a->type->kind==TY_COMPLEX)||
              (aggregate(e->type)&&fe_types_compatible(e->type,e->a->type,true)))) {
    p_check_constexpr(p,e->a);
  } else if (!constant_object(e)) {
    fe_semantic_error(e->loc,"initializer element is not constant");
  }
}
/* Round at each source precision, not just once on storage. Integer to
   floating conversion must distinguish signed/unsigned all the way to 128. */
/* Keep special constants in target format through non-arithmetic value
   wrappers; going through a host float conversion would quiet an sNaN. */
static unsigned real_fraction(unsigned width) {
  return width == 32 ? 23 : width == 64 ? 52 : 63;
}
static void convert_raw_real(unsigned src,unsigned dst,uint64_t *bits,uint16_t *exp) {
  unsigned sf = real_fraction(src), df = real_fraction(dst);
  bool negative = src == 80 ? (*exp&0x8000) != 0 : (*bits >> (src-1)) != 0;
  uint64_t fraction = *bits&((UINT64_C(1) << sf)-1);
  bool nan = fraction != 0;
  if (df<sf)fraction >>= sf-df;
  else fraction <<= df-sf;
  if (nan)fraction |= UINT64_C(1) << (df-1); /* changing format quiets an sNaN */
  *bits = fraction | (dst == 32 ? UINT64_C(0x7f800000) :
                      dst == 64 ? UINT64_C(0x7ff0000000000000) : UINT64_C(1)
                      << 63);
  *exp = dst == 80 ? (negative ? 0xffff : 0x7fff) : 0;
  if (dst!=80&&negative)*bits |= UINT64_C(1) << (dst-1);
}
bool p_raw_real(Expr *e,uint64_t *bits,uint16_t *exp) {
  if (!e||e->type->kind!=TY_FLOAT||isquad(e))return false;
  if (e->kind==X_FLOAT&&e->real_raw) {
    *bits = e->integer;
    *exp = e->real_exponent;
    return true;
  }
  if (e->kind==X_NEG&&p_raw_real(e->a,bits,exp)) {
    if (e->type->bits==80)*exp ^= 0x8000;
    else *bits ^= UINT64_C(1) << (e->type->bits-1);
    return true;
  }
  Expr *v = NULL;
  if (e->kind==X_CAST||e->kind==X_INIT_LIST)v = e->a;
  else if (e->kind==X_COND)v = p_const_truth(NULL,e->a) ? e->b : e->c;
  else if (e->kind==X_VAR||e->kind==X_FIELD||e->kind==X_INDEX)v =
      constant_object(e);
  if (!v||v->type->kind!=TY_FLOAT||!p_raw_real(v,bits,exp))return false;
  if (v->type->bits!=e->type->bits)
  convert_raw_real(v->type->bits,e->type->bits,bits,exp);
  return true;
}
static bool raw_signals(Expr *e) {
  uint64_t bits;
  uint16_t exp;
  if (!p_raw_real(e,&bits,&exp))return false;
  unsigned fraction = real_fraction(e->type->bits);
  uint64_t quiet = UINT64_C(1) << (fraction-1);
  return !(bits&quiet) && (bits&(quiet-1));
}
#if FE_HOST_QUAD
static FeQuad quad_value(Parser *p,Expr *e) {
  if (e->type->kind!=TY_FLOAT) {
    FoldWord v = const_value(p,e);
    return (e->type->uns||e->type->kind==TY_PTR)
        ? (FeQuad)v : (FeQuad)(FoldSigned)v;
  }
  if (!isquad(e)&&e->type->bits!=16)return (FeQuad)p_const_real(p,e);
  if (e->type->bits==16) {
    bool bf = e->type->float_family == FE_FLOAT_BF16;
    if (e->kind==X_FLOAT)return short_value((uint16_t)e->integer,bf);
    if (e->kind==X_CAST&&fe_is_integer(e->a->type))
    return short_from_integer(const_value(p,e->a),e->a->type->uns,bf);
    FeQuad v;
    switch (e->kind) {
      case X_CAST : case X_INIT_LIST : v = quad_value(p,e->a);
      break;
      case X_NEG : v = -quad_value(p,e->a);
      break;
      case X_ADD : v = quad_value(p,e->a)+quad_value(p,e->b);
      break;
      case X_SUB : v = quad_value(p,e->a)-quad_value(p,e->b);
      break;
      case X_MUL : v = quad_value(p,e->a)*quad_value(p,e->b);
      break;
      case X_DIV : v = quad_value(p,e->a) / quad_value(p,e->b);
      break;
      case X_COND : v = quad_value(p,p_const_truth(p,e->a)?e->b:e->c);
      break;
      case X_VAR : case X_FIELD : case X_INDEX : {
        Expr *src = constant_object(e);
        if (!src||src==e)fe_nonconstant(e->loc,"expected 16-bit floating constant");
        v = quad_value(p,src);
        break;
      }
      default : fe_nonconstant(e->loc,"expected 16-bit arithmetic constant");
    }
    return short_value(short_bits(v,bf),bf);
  }
  switch (e->kind) {
    case X_FLOAT : {
      FeQuad q;
      memcpy(&q,&e->integer,8);
      memcpy((char *)&q+8,&e->real_hi,8);
      return q;
    }
    case X_CAST : return quad_value(p,e->a);
    case X_NEG : return -quad_value(p,e->a);
    case X_ADD : return quad_value(p,e->a)+quad_value(p,e->b);
    case X_SUB : return quad_value(p,e->a)-quad_value(p,e->b);
    case X_MUL : return quad_value(p,e->a)*quad_value(p,e->b);
    case X_DIV : return quad_value(p,e->a) / quad_value(p,e->b);
    case X_INIT_LIST : return quad_value(p,e->a);
    case X_COND : return quad_value(p,p_const_truth(p,e->a)?e->b:e->c);
    case X_VAR : case X_FIELD : case X_INDEX : {
      Expr *v = constant_object(e);
      if (v&&v!=e)return quad_value(p,v);
      break;
    }
    default : break;
  }
  fe_nonconstant(e->loc,"expected binary128 arithmetic constant expression");
}
#endif
void p_quad_words(Parser *p,Expr *e,uint64_t *lo,uint64_t *hi) {
#if FE_HOST_QUAD
    FeQuad q = quad_value(p,e);
  memcpy(lo,&q,8);
  memcpy(hi,(const char *)&q+8,8);
#else
    (void)p;
  (void)lo;
  (void)hi;
  fe_error(e->loc,"binary128 constant folding is unavailable on this host");
#endif
}
uint16_t p_short_word(Parser *p,Expr *e,bool bf) {
#if FE_HOST_QUAD
    return short_bits(quad_value(p,e),bf);
#else
    (void)p;
  (void)bf;
  fe_error(e->loc,"16-bit host constant folding unavailable");
#endif
}
long double p_const_real(Parser *p,Expr *e) {
#if FE_HOST_QUAD
    if (isquad(e)||(e->type->kind==TY_FLOAT&&e->type->bits==16))return (long double)quad_value(p,e);
  if (e->kind==X_CAST&&isquad(e->a)&&e->type->kind==TY_FLOAT) {
    FeQuad v = quad_value(p,e->a);
    return e->type->bits == 32 ? (long double)(float)v : e->type->bits == 64
        ? (long double)(double)v : (long double)v;
  }
#else
    if (isquad(e))fe_error(e->loc,"binary128 constant folding is unavailable on this host");
#endif
    long double x = 0;
  if (e->type->kind!=TY_FLOAT) {
    FoldWord u = const_value(p,e);
    return (e->type->uns||e->type->kind==TY_PTR)
        ? (long double)u : (long double)(FoldSigned)u;
  }
  switch (e->kind) {
    case X_FLOAT :
    if (!e->real_raw)x = expr_get_real(e);
    else if (e->type->bits==32) {
      uint32_t u = (uint32_t)e->integer;
      if (u&0x7fffff)u |= 0x400000;
      float f;
      memcpy(&f,&u,4);
      x = f;
    }
    else if (e->type->bits==64) {
      uint64_t u = e->integer;
      if (u&UINT64_C(0xfffffffffffff))u |= UINT64_C(0x8000000000000);
      double d;
      memcpy(&d,&u,8);
      x = d;
    }
    else {
      unsigned char raw[sizeof (long double)] = {0};
      uint64_t u = e->integer;
      if (u&UINT64_C(0x7fffffffffffffff))u |= UINT64_C(0x4000000000000000);
      memcpy(raw,&u,8);
      memcpy(raw+8,&e->real_exponent,2);
      memcpy(&x,raw,sizeof x);
    }
    break;
    case X_CAST :
    /* An integer (in particular a wide _BitInt or __int128) can lie
           just beyond a midpoint in the destination format. Rounding it
           through host long double first can collapse it onto that midpoint
           and produce a different result from one direct conversion. */
    if (fe_is_integer(e->a->type)&&(e->type->bits==32||e->type->bits==64)) {
      FoldWord u = const_value(p,e->a);
      if (e->type->bits==32)return e->a->type->uns
          ? (long double)(float)u : (long double)(float)(FoldSigned)u;
      return e->a->type->uns
          ? (long double)(double)u : (long double)(double)(FoldSigned)u;
    }
    x = p_const_real(p,e->a);
    break;
    case X_NEG : x = -p_const_real(p,e->a);
    break;
    case X_ADD : case X_SUB : case X_MUL : case X_DIV : {
      long double l = p_const_real(p,e->a), r = p_const_real(p,e->b);
      /* Native targets evaluate binary32/64 arithmetic at its own
           precision. A host long-double intermediate can round a result
           onto a midpoint and then round it the other way a second time. */
      if (e->type->bits==32) {
        float a = (float)l, b = (float)r;
        return e->kind == X_ADD ? (float)(a+b) : e->kind == X_SUB
            ? (float)(a-b) :
        e->kind == X_MUL ? (float)(a*b) : (float)(a / b);
      }
      if (e->type->bits==64) {
        double a = (double)l, b = (double)r;
        return e->kind == X_ADD ? (double)(a+b) : e->kind == X_SUB
            ? (double)(a-b) :
        e->kind == X_MUL ? (double)(a*b) : (double)(a / b);
      }
      x = e->kind == X_ADD ? l+r : e->kind == X_SUB ? l-r : e->kind == X_MUL
          ? l*r : l / r;
      break;
    }
    case X_VAR : case X_FIELD : case X_INDEX : case X_INIT_LIST : {
      Expr *v = constant_object(e);
      if (!v)fe_nonconstant(e->loc,"initializer is not a floating constant");
      x = p_const_real(p,v);
      break;
    }
    case X_COND : x = p_const_real(p,p_const_truth(p,e->a)?e->b:e->c);
    break;
    default : fe_nonconstant(e->loc,"expected arithmetic constant expression");
  }
  return e->type->bits == 32 ? (long double)(float)x : e->type->bits == 64
      ? (long double)(double)x : x;
}
typedef struct StaticIntRead {
  const Var *var;
  const struct StaticIntRead *parent;
} StaticIntRead;
static FoldWord fold_integer(Parser *,Expr *,const StaticIntRead *);
static bool const_test(Parser *p,Expr *e,const StaticIntRead *read) {
  /* Static scalar initializers may fold addresses that are not integer
       constant expressions. Do not extend static assertion semantics. */
  if (read) {
    bool truth;
    if (fe_static_address_truth(e,&truth))return truth;
    if (e->type->kind!=TY_FLOAT&&e->type->kind!=TY_COMPLEX)
    return fold_integer(p,e,read) != 0;
  }
  return p ? const_value(p,e) != 0 : p_const_truth(NULL,e);
}
/* Keep arithmetic in the unsigned 128-bit carrier so checking the
   target's signed result never invokes host signed overflow. */
static FoldWord fold_sign(Type *t) {
  return fe_is_integer(t) && !t->uns
      && t->bits ? ((FoldWord)1 << (t->bits-1)) : 0;
}
static void fold_overflow(Expr *e) {
  fe_error(e->loc,"signed integer overflow in constant expression");
}
static const char *try_int_bin(Expr *e,FoldWord a,FoldWord b,FoldWord *out) {
  bool uns = e->a->type->uns;
  FoldWord v = 0;
  FoldWord sign = fold_sign(e->type);
  switch (e->kind) {
    case X_ADD :
    v = a+b;
    if (sign && !((a^b)&sign) && ((a^v)&sign))return "signed integer overflow in constant expression";
    break;
    case X_SUB :
    v = a-b;
    if (sign && ((a^b)&sign) && ((a^v)&sign))return "signed integer overflow in constant expression";
    break;
    case X_MUL :
    if (sign&&a&&b) {
      FoldWord ma = a&sign ? 0-a : a, mb = b&sign ? 0-b : b;
      FoldWord limit = sign-!((a ^ b)&sign);
      if (mb>limit/ma)return "signed integer overflow in constant expression";
    }
    v = a*b;
    break;
    case X_DIV : case X_MOD :
    if (!b)return "division by zero in constant expression";
    if (!uns && e->type->bits && a==truncate_to((FoldWord)1<<(e->type->bits-1),e->type)&&b==~(FoldWord)0)return "signed division overflow";
    if (e->kind==X_DIV)v = uns
        ? a / b : (FoldWord)((FoldSigned)a / (FoldSigned)b);
    else v = uns ? a % b : (FoldWord)((FoldSigned)a % (FoldSigned)b);
    break;
    case X_SHL : case X_SHR :
    if (b>=e->a->type->bits)return "invalid constant shift count";
    if (e->kind==X_SHL && sign && !e->integer && a>((sign-1)>>b))
    return "signed left shift is not representable in constant expression";
    v = e->kind == X_SHL ? a << b : uns
        ? a >> b : (FoldWord)((FoldSigned)a >> b);
    break;
    case X_AND : v = a&b;
    break;
    case X_OR : v = a | b;
    break;
    case X_XOR : v = a ^ b;
    break;
    case X_EQ : v = a == b;
    break;
    case X_NE : v = a != b;
    break;
    case X_LT : v = uns ? a < b : (FoldSigned)a < (FoldSigned)b;
    break;
    case X_LE : v = uns ? a <= b : (FoldSigned)a <= (FoldSigned)b;
    break;
    case X_GT : v = uns ? a > b : (FoldSigned)a > (FoldSigned)b;
    break;
    case X_GE : v = uns ? a >= b : (FoldSigned)a >= (FoldSigned)b;
    break;
    default : return "not a constant expression";
  }
  *out = truncate_to(v,e->type);
  return NULL;
}
static FoldWord fold_integer(Parser *p,Expr *e,const StaticIntRead *read) {
  FoldWord a, b;
  switch (e->kind) {
    case X_ADDR : return constant_addr(p,e->a);
    case X_INT : {
      FoldWord u = e->integer;
      if (e->int_bytes) {
        u = 0;
        for (const char *q=e->int_bytes;*q;q++)u = u*10+(*q-'0');
      }
      return truncate_to(u,e->type);
    }
    case X_VAR : case X_FIELD : case X_INDEX : case X_INIT_LIST : {
      Expr *x = constant_object(e);
      if (x)return fold_integer(p,x,read);
      if (read&&e->kind==X_VAR&&e->static_const_definition_seen) {
        const Var *v = e->var;
        /* GCC accepts reads of initialized internal const arithmetic
               objects in static data initializers. Limit this extension to
               integral objects with stable, non-volatile static storage.
               An ordinary const object is still not an ICE. */
        const FeAttrs *va = fe_var_attrs(v);
        if (v->kind==V_OBJECT&&v->internal&&v->defined&&!v->local&&!v->tls&&v->initializer&&
               fe_is_integer(v->type)&&v->type->is_const&&!v->type->is_volatile&&!v->type->is_atomic&&
               !v->type->address_space&&!e->type->is_volatile&&!e->type->is_atomic&&
               !(va&&(va->weak||va->alias))) {
          for (const StaticIntRead *r=read;r;r=r->parent)
          if (r->var==v)fe_nonconstant(e->loc,"cyclic static const initializer");
          StaticIntRead next = {v, read};
          return truncate_to(fold_integer(p,v->initializer,&next),e->type);
        }
      }
      break;
    }
    case X_CAST :
    if (e->a->type->kind==TY_COMPLEX&&fe_is_bool(e->type))return p_const_truth(p,e->a);
    if (e->a->type->kind==TY_FLOAT&&fe_is_integer(e->type)) {
#if FE_HOST_QUAD
        FeQuad f = quad_value(p,e->a);
#else
        long double f = p_const_real(p,e->a);
#endif
        if (fe_is_bool(e->type))return f != 0;
      unsigned n = e->type->bits;
      bool unsigned_type = e->type->uns;
#if FE_HOST_QUAD
        FeQuad limit = (FeQuad)((FoldWord)1 << (n-1));
#else
        long double limit = (long double)((FoldWord)1 << (n-1));
#endif
        if (unsigned_type)limit *= 2;
#if FE_HOST_QUAD
        FeQuad min = unsigned_type ? 0 : -limit, lower = min-1;
#else
        long double min = unsigned_type ? 0 : -limit, lower = min-1;
#endif
        /* Truncation permits -0.5 -> unsigned zero and, say, -256.5 ->
           signed _BitInt(9). For wide targets min-1 can round to min in
           host extended precision, in which case min itself stays valid. */
      if (!(f<limit && (lower==min?f>=min:f>lower)))
      fe_error(e->loc,"floating constant is out of range for integer conversion");
      if (unsigned_type)return truncate_to((FoldWord)f,e->type);
      return truncate_to((FoldWord)(FoldSigned)f,e->type);
    }
    return truncate_to(fold_integer(p,e->a,read),e->type);
    case X_LAND : return const_test(p,e->a,read) && const_test(p,e->b,read);
    case X_LOR : return const_test(p,e->a,read) || const_test(p,e->b,read);
    case X_COND : return fold_integer(p,const_test(p,e->a,read)?e->b:e->c,read);
    case X_NEG : {
      FoldWord operand = fold_integer(p,e->a,read), sign = fold_sign(e->type);
      if (sign && operand==truncate_to(sign,e->type))fold_overflow(e);
      return truncate_to(0-operand,e->type);
    }
    case X_NOT : return !const_test(p,e->a,read);
    case X_BNOT : return truncate_to(~fold_integer(p,e->a,read),e->type);
    default : break;
  }
  if (!e->a||!e->b||e->kind<X_ADD||e->kind>X_NE)fe_nonconstant(e->loc,"expected integer constant expression");
  if (e->a->type->kind==TY_FLOAT && e->kind>=X_LT && e->kind<=X_NE) {
#if FE_HOST_QUAD
        FeQuad l = quad_value(p,e->a), r = quad_value(p,e->b);
#else
        long double l = p_const_real(p,e->a), r = p_const_real(p,e->b);
#endif
        switch (e->kind) {
      case X_LT : return l < r;
      case X_GT : return l > r;
      case X_LE : return l <= r;
      case X_GE : return l >= r;
      case X_EQ : return l == r;
      default : return l != r;
    }
  }
  if (!p&&(e->kind==X_EQ||e->kind==X_NE)) {
    bool l, r;
    if (fe_static_address_truth(e->a,&l)&&fe_static_address_truth(e->b,&r)&&!(l&&r))
    return (e->kind==X_EQ) == (l == r);
  }
  a = fold_integer(p,e->a,read);
  b = fold_integer(p,e->b,read);
  FoldWord result;
  const char *error = try_int_bin(e,a,b,&result);
  if (error)fe_error(e->loc,"%s",error);
  return result;
}
static FoldWord const_value(Parser *p,Expr *e) {
  return fold_integer(p,e,NULL);
}
uint64_t p_const(Parser *p,Expr *e) {
  return (uint64_t)const_value(p,e);
}
static bool const_complex_truth(Parser *p,Expr *e) {
  switch (e->kind) {
    case X_COMPLEX_VALUE : {
      /* Both components must be arithmetic constant expressions even
           if the first is already nonzero. */
#if FE_HOST_QUAD
        FeQuad real = quad_value(p,e->a), imag = quad_value(p,e->b);
#else
        long double real = p_const_real(p,e->a), imag = p_const_real(p,e->b);
#endif
        return real != 0 || imag != 0;
    }
    case X_COND :
    return const_complex_truth(p,p_const_truth(p,e->a)?e->b:e->c);
    case X_CAST : case X_INIT_LIST :
    if (e->a&&e->a->type->kind==TY_COMPLEX&&compatible(e->type,e->a->type))
    return const_complex_truth(p,e->a);
    break;
    case X_VAR : case X_FIELD : case X_INDEX : {
      Expr *v = constant_object(e);
      if (v&&v!=e)return const_complex_truth(p,v);
      break;
    }
    default : break;
  }
  fe_nonconstant(e->loc,"expected arithmetic constant expression for complex truth conversion");
}
bool p_const_truth(Parser *p,Expr *e) {
  bool truth;
  if (e->type->kind==TY_COMPLEX)return const_complex_truth(p,e);
#if FE_HOST_QUAD
    if (isquad(e))return quad_value(p,e) != 0;
#endif
    if (!p&&fe_static_address_truth(e,&truth))return truth;
  return e->type->kind == TY_FLOAT ? p_const_real(p,e) != 0 : const_value(p,e)
      != 0;
}
void p_const_words(Parser *p,Expr *e,uint64_t *lo,uint64_t *hi) {
  FoldWord u = const_value(p,e);
  *lo = (uint64_t)u;
  *hi = (uint64_t)(u >> 64);
}
void p_static_init_words(Expr *e,uint64_t *lo,uint64_t *hi) {
  StaticIntRead root = {0};
  FoldWord u = fold_integer(NULL,e,&root);
  *lo = (uint64_t)u;
  *hi = (uint64_t)(u >> 64);
}
