static Expr *object_size_builtin(Parser *,Tok);
static Expr *cursor_operand(Parser *p) {
  Expr *e = p_value(p_assignment(p));
  Type *t = fe_builtin_va_list();
  if (e->type->kind!=TY_PTR || !fe_types_compatible(e->type->base,t->base,true))
  fe_error(e->loc,"expected a SysV va_list cursor");
  return e;
}
/* C23 does not evaluate the optional va_start tail. It can contain
   preprocessing tokens that are not even a valid C expression. */
static void c23_va_start_tail(Parser *p,Tok t) {
  bool warn = !p->options || !p->options->no_warn_varargs;
  Tok first = p_peek(p);
  if (first.kind==T_IDENT) {
    p_next(p);
    if (fe_eq(p_peek(p),")")) {
      if (!warn)return;
      Var *last = fe_var_definition_type(p->function)->params;
      while (last&&last->next)last = last->next;
      if (!last||p_lookup(p,first.text)!=last)
      fe_warn(t.loc,"optional second parameter of 'va_start' not last named argument [-Wvarargs]");
      else if (last->parameter_register)
      fe_warn(t.loc,"undefined behavior when second parameter of 'va_start' is declared with 'register' storage [-Wvarargs]");
      return;
    }
  }
  unsigned depth = 0;
  for (;;) {
    Tok v = p_peek(p);
    if (v.kind==T_EOF)fe_error(t.loc,"unterminated va_start argument list");
    if (fe_eq(v,")")) {
      if (!depth)break;
      --depth;
    }
    else if (fe_eq(v,"("))++depth;
    p_next(p);
  }
  if (warn)fe_warn(t.loc,"'va_start' macro used with additional arguments other than identifier of the last named argument [-Wvarargs]");
}
static Expr *va_builtin(Parser *p,Tok t,ExprKind k) {
  p_expect(p,"(");
  bool c23_start = fe_eq(t,"__builtin_c23_va_start");
  if (c23_start&&fe_eq(p_peek(p),")"))fe_error(t.loc,"expected expression before ')' token");
  Expr *a = cursor_operand(p), *b = NULL;
  Type *result = fe_basic(TY_VOID,0);
  if (k==X_VA_START) {
    if (!p->function || !p->function->type->vararg)
    fe_error(t.loc,"va_start is allowed only in variadic functions");
    if (p_accept(p,",")) {
      if (c23_start)c23_va_start_tail(p,t);
      else(void)p_assignment(p); /* No evaluation of the last formal. */
    } else if (!(p->options&&p->options->c23)&&!c23_start)
    fe_error(t.loc,"legacy va_start requires the last named parameter");
  } else if (k==X_VA_COPY) {
    p_expect(p,",");
    b = cursor_operand(p);
  }
  else if (k==X_VA_ARG) {
    p_expect(p,",");
    result = p_typename(p);
    if (result->kind==TY_POSIT)fe_error(t.loc,"posit is not supported in variadic arguments");
    if (result->incomplete||result->kind==TY_VOID||result->kind==TY_FN||result->kind==TY_ARRAY)
    fe_error(t.loc,"va_arg requires a complete, non-array object type");
  }
  p_expect(p,")");
  return mk(k,result,t.loc,a,b);
}
static Expr *complex_projection(Expr *z,bool imaginary,SrcLoc at) {
  Field *f = fe_ast_alloc(sizeof(*f));
  f->type = z->type->base;
  f->offset = imaginary ? f->type->size : 0;
  Expr *e = mk(X_FIELD,member_qualified(z->type,f->type),at,z,NULL);
  e->field = f;
  return e;
}
static bool constexpr_arithmetic(Expr *e);
static bool constant_signbit(Expr *e) {
  if (e->type->bits==128) {
    uint64_t lo, hi;
    p_quad_words(NULL,e,&lo,&hi);
    return (hi>>63) != 0;
  }
  if (e->type->bits==16)return (p_short_word(NULL,e,e->type->float_family==FE_FLOAT_BF16)>>15)
      != 0;
  uint64_t bits;
  uint16_t exponent;
  if (p_raw_real(e,&bits,&exponent))
  return e->type->bits == 80
      ? (exponent&0x8000) != 0 : (bits >> (e->type->bits-1)) != 0;
  /* p_const_real rounds to target precision, including underflow to a
       signed zero. The native front end uses the AMD64 extended format. */
  long double value = p_const_real(NULL,e);
  memcpy(&exponent,(const unsigned char *)&value+8,sizeof exponent);
  return (exponent&0x8000) != 0;
}
static unsigned constant_fpclass(Expr *e,FeFloatShape shape) {
  unsigned width = e->type->bits;
  uint64_t lo = 0, hi = 0;
  uint16_t exp = 0;
  if (width==16)lo = p_short_word(NULL,e,e->type->float_family==FE_FLOAT_BF16);
  else if (width==128)p_quad_words(NULL,e,&lo,&hi);
  else if (p_raw_real(e,&lo,&exp))hi = exp;
  else {
    Expr tmp = {.type = e->type, .loc = e->loc};
    expr_set_real(&tmp,p_const_real(NULL,e));
    lo = tmp.integer;
    hi = tmp.real_exponent;
  }
  uint64_t word = shape.offset ? hi : lo, ex = word&shape.exponent;
  bool frac = (word&shape.fraction) || (lo&shape.low_fraction);
  if (ex==shape.exponent)return frac ? FE_FPNAN : FE_FPINF;
  if (ex)return FE_FPNORMAL;
  return frac ? FE_FPSUBNORMAL : FE_FPZERO;
}
static Expr *fpclassify_builtin(Parser *p,Tok t) {
  p_expect(p,"(");
  int32_t *table = fe_ast_alloc(FE_FPCOUNT*sizeof *table);
  for (unsigned j=0;j<FE_FPCOUNT;j++) {
    Expr *v = p_value(p_assignment(p));
    if (!fe_is_integer(v->type)||!p_is_ice(v))
    fe_error(v->loc,"__builtin_fpclassify category must be an integer constant expression");
    table[j] = (int32_t)p_const(p,v);
    p_expect(p,",");
  }
  Expr *a = p_value(p_assignment(p));
  p_expect(p,")");
  FeFloatShape shape = fe_float_shape(a->type);
  if (a->type->kind!=TY_FLOAT||!shape.word_bits)
  fe_error(a->loc,"__builtin_fpclassify requires a supported real floating argument");
  if (constexpr_arithmetic(a))return integer(t.loc,sint(),table[constant_fpclass(a,shape)]);
  Expr *e = mk(X_FPCLASSIFY,sint(),t.loc,a,NULL);
  e->fpclasses = table;
  return e;
}
static uint64_t nan_payload(Parser *p,Tok t) {
  Expr *e = p_assignment(p);
  if (e->kind!=X_STRING||e->type->base->size!=1)
  fe_error(t.loc,"NaN builtin requires a narrow string literal payload");
  const char *s = e->str_bytes, *end = s+e->len-1;
  unsigned radix = 10;
  if (end-s>=2&&s[0]=='0'&&(s[1]=='x'||s[1]=='X')) {
    radix = 16;
    s += 2;
    if (s==end)fe_error(t.loc,"invalid NaN payload");
  }
  else if (s<end&&*s=='0')radix = 8;
  uint64_t result = 0;
  for (;s<end;s++) {
    unsigned d = digit(*s);
    if (d>=radix)fe_error(t.loc,"invalid NaN payload");
    result = result*radix+d; /* target payload takes only low fraction bits */
  }
  return result;
}
/* AMD64 object masks are unioned over all possible members; only bits
   which are padding for every possible union member may be cleared. */
static void value_bits(unsigned char *mask,size_t start,size_t n) {
  for (size_t j=start;j<start+n;++j)mask[j / 8] |= 1u << (j % 8);
}
static void padding_mask(Type *t,unsigned char *mask,size_t start,bool *vol,SrcLoc at) {
  *vol |= t->is_volatile;
  if (t->incomplete||t->is_atomic||fe_type_vla_count(t))
  fe_error(at,"clear_padding requires complete fixed-size non-atomic members");
  if (t->kind==TY_ARRAY) {
    if (!t->base->size)return;
    for (size_t j=0;j<t->count;++j)padding_mask(t->base,mask,start+j*t->base->size*8,vol,at);
  } else if (aggregate(t)) {
    for (Field *f=t->fields;f;f=f->next) {
      size_t field = start+f->offset*8;
      if (f->bit_width) {
        if (f->name)value_bits(mask,field+f->bit_offset,f->bit_width);
        *vol |= f->type->is_volatile;
      } else if (f->name||aggregate(f->type)) {
        padding_mask(f->type,mask,field,vol,at);
      }
    }
  } else if (t->kind==TY_COMPLEX) {
    padding_mask(t->base,mask,start,vol,at);
    padding_mask(t->base,mask,start+t->base->size*8,vol,at);
  } else if (fe_is_integer(t)||t->kind==TY_FLOAT||t->kind==TY_PTR||t->kind==TY_NULLPTR) {
    size_t bits = (t->kind == TY_BOOL || t->kind == TY_PTR
                   || t->kind == TY_NULLPTR) ? t->size*8 : t->bits;
    value_bits(mask,start,bits);
  } else fe_error(at,"clear_padding unsupported object representation");
}
/* Consult the preprocessor's invocation range without rewriting
   diagnostics, #line directives or include resolution. */
static Expr *source_builtin(Parser *p,Tok t,const char *s) {
  const char *text = NULL;
  if ((s[0]=='L'&&!strcmp(s,"LINE"))||(s[0]=='C'&&!strcmp(s,"COLUMN"))) {
    p_expect(p,"(");
    p_expect(p,")");
    unsigned line = fe_token_expansion_column(&t) ? fe_token_expansion_line(&t) : t.loc.line;
    unsigned column = fe_token_expansion_column(&t) ? fe_token_expansion_column(&t) : t.loc.column;
    return integer(t.loc,fe_integer(32,true,3),s[0]=='L'?line:column);
  }
  const char *path = t.loc.path ? t.loc.path : "";
  if (s[0]=='F') {
    if (!strcmp(s,"FILE"))text = fe_macro_path(p->options,path);
    else if (!strcmp(s,"FILE_NAME"))text = fe_macro_path(p->options,fe_source_basename(path));
    else if (!strcmp(s,"FUNCTION"))text = p->function ? p->function->name : "";
    else return NULL;
  } else return NULL;
  p_expect(p,"(");
  p_expect(p,")");
  size_t n = strlen(text)+1;
  Type *ch = fe_char(p->options&&p->options->plain_char_unsigned);
  Expr *e = mk(X_STRING,array(ch,n),t.loc,NULL,NULL);
  e->str_bytes = text;
  e->len = n;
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
                                Type *const *args,size_t count,bool vararg) {
  Type *fn = fe_basic(TY_FN,0);
  fn->base = result;
  fn->prototype = true;
  fn->vararg = vararg;
  Var **link = &fn->params;
  for (size_t i=0;i<count;++i) {
    Var *param = fe_ast_alloc(sizeof(*param));
    *param = (Var){
      .kind = V_OBJECT, .type = args[i], .loc = t.loc
    };
    *link = param;
    link = &param->next;
  }
  Var *callee = fe_ast_alloc(sizeof(*callee));
  *callee = (Var){
    .kind = V_FUNCTION, .name = t.text,
    .type = fn, .loc = t.loc, .external = true
  };
  if (symbol)fe_var_rare_ensure(callee)->asm_name = symbol;
  Expr *e = mk(X_VAR,fn,t.loc,NULL,NULL);
  e->var = callee;
  return e;
}

static Type *conditional_pointee(Type *a,Type *b,bool array_quals);
static bool branchless_choice_selectable(const Type *t) {
  if (!t)return false;
  if (t->kind==TY_BOOL||t->kind==TY_ENUM||t->kind==TY_PTR)return true;
  if (t->kind==TY_INT)return t->bits <= 64;
  if (t->kind==TY_FLOAT)return t->bits == 32 || t->bits == 64;
  return false;
}
static Expr *branchless_choice_builtin(Parser *p,Tok t) {
  p_expect(p,"(");
  Expr *cond = p_value(p_assignment(p));
  p_expect(p,",");
  Expr *a = p_value(p_assignment(p));
  p_expect(p,",");
  Expr *b = p_value(p_assignment(p));
  p_expect(p,")");
  if (!fe_has_truth(cond->type))
  fe_error(cond->loc,"branchless choice condition must be scalar");
  Type *l = a->type, *r = b->type, *res = NULL;
  if (arith(l)&&arith(r)) {
    if (!branchless_choice_selectable(l)||!branchless_choice_selectable(r))
    fe_error(t.loc,"branchless choice requires selectable scalar or pointer arms");
    a = promote(a);
    b = promote(b);
    res = fe_usual(a->type,b->type);
    if (!branchless_choice_selectable(res))
    fe_error(t.loc,"branchless choice result type is not selectable");
  } else if (ptr(l)&&nullvalue(b)) {
    res = l;
  } else if (ptr(r)&&nullvalue(a)) {
    res = r;
  } else if (ptr(l)&&ptr(r)) {
    if (pointer_space_conflict(l->base,r->base))
    fe_error(t.loc,"branchless choice arms point to disjoint address spaces");
    bool array_quals = !p->options || p->options->gnu || p->options->c23;
    Type *base = conditional_pointee(l->base,r->base,array_quals);
    if (base)res = fe_ptr(base);
  }
  if (!res) {
    if (!branchless_choice_selectable(l)||!branchless_choice_selectable(r))
    fe_error(t.loc,"branchless choice requires selectable scalar or pointer arms");
    fe_error(t.loc,"incompatible types in branchless choice");
  }
  Expr *e = mk(X_BRANCHLESS_CHOICE,res,t.loc,cond,p_convert(a,res));
  e->c = p_convert(b,res);
  return e;
}

static Expr *expect_builtin(Parser *p,Tok t,bool with_probability) {
  p_expect(p,"(");
  Expr *e = assign_in(p,p_assignment(p),sword());
  p_expect(p,",");
  Expr *hint = assign_in(p,p_assignment(p),sword());
  long double probability = 0.9L; /* GCC default. Not a measured profile. */
  if (with_probability) {
    p_expect(p,",");
    Expr *prob = p_value(p_assignment(p));
    if (!constexpr_arithmetic(prob))
    fe_error(prob->loc,"__builtin_expect_with_probability requires a constant floating-point probability");
    probability = p_const_real(p,p_convert(prob,fe_basic(TY_FLOAT,64)));
    if (!(probability>=0 && probability<=1))
    fe_error(prob->loc,"__builtin_expect_with_probability probability is outside [0.0, 1.0]");
  }
  p_expect(p,")");
  if (p_is_ice(e))return e; /* Preserve constant-expression status. */
  if (!p_is_ice(hint))return mk(X_COMMA,sword(),t.loc,hint,e);
  uint64_t expected = p_const(p,hint);
  const Expr *v = e;
  while (v->kind==X_CAST&&fe_is_integer(v->a->type)&&v->type->bits>=v->a->type->bits)v =
      v->a;
  bool boolean = v->type->kind == TY_BOOL || v->kind == X_NOT
      || v->kind == X_LOR || v->kind == X_LAND ||
  (v->kind >= X_LT && v->kind <= X_NE);
  /* P(x==0) gives exact truth probability. For arbitrary nonzero values
       P(x==k) only lower-bounds P(x!=0); never predict false from it. */
  if (expected&&((boolean&&expected!=1)||(!boolean&&probability<=0.5L)))return e;
  if (!expected)probability = 1.0L-probability;
  e->source_truth = 1u+(unsigned)(probability*1000.0L+0.5L);
  return e;
}

static Type *air_vector_type(const Type *lane_src,unsigned bytes) {
  Type *lane = fe_ast_alloc(sizeof(*lane));
  *lane = *lane_src;
  lane->is_const = lane->is_volatile = lane->is_restrict = lane->is_atomic =
      false;
  Type *r = fe_ast_alloc(sizeof(*r));
  r->kind = TY_VECTOR;
  r->base = lane;
  r->align = r->size = bytes;
  r->bits = 8*bytes;
  r->count = r->bits / lane->bits;
  return r;
}
static bool air_vec_width(Parser *p,uint64_t bytes) {
  return p->options && p->options->target == FE_TARGET_X86_64 &&
  !p->options->no_sse && !p->options->no_sse2 &&
  (bytes == 16 || (bytes == 32 && p->options->march_avx2));
}

static bool air_vec_matches(const Type *a,const Type *b) {
  return b->kind == TY_VECTOR && a->size == b->size &&
  a->base->kind == b->base->kind && a->base->size == b->base->size;
}

/* Private intrinsics use names, so the installed headers need no copy
   of the IR opcode numbers. Only expose operations supported by x64. */
static Expr *air_vec_builtin(Parser *p,Tok t,const char *s) {
  static const struct {
    const char *name;
    AirVecLaneOp lane;
  } ops[] = {
    /* Packed integer addition/subtraction wrap per lane; ieq/isgt return
       all-bits masks and isgt uses signed machine comparisons. */
    {"iadd", AIR_LANE_ADD}, {"isub", AIR_LANE_SUB},
    {"ieq", AIR_LANE_CMPEQ}, {"isgt", AIR_LANE_CMPSGT},
    {"shuffle_bytes", AIR_LANE_SHUFFLE_BYTES},
    {"add", AIR_LANE_FADD}, {"sub", AIR_LANE_FSUB}, {"mul", AIR_LANE_FMUL},
    {"div", AIR_LANE_FDIV}, {"min", AIR_LANE_FMIN}, {"max", AIR_LANE_FMAX},
    {"sqrt", AIR_LANE_FSQRT}, {"and", AIR_LANE_AND}, {"andnot", AIR_LANE_ANDN},
    {"or", AIR_LANE_OR}, {"xor", AIR_LANE_XOR}, {"unpacklo", AIR_LANE_UNPACKLO},
    {"unpackhi", AIR_LANE_UNPACKHI}, {"shuffle", AIR_LANE_SHUFFLE},
    {"permute2f128", AIR_LANE_PERMUTE2F128}, {"cmp", AIR_LANE_FCMP},
    {"blendv", AIR_LANE_BLENDV},
  };
  for (size_t n=0;n<sizeof ops/sizeof *ops;n++)if (!strcmp(s,ops[n].name)) {
    AirVecLaneOp lane = ops[n].lane;
    p_expect(p,"(");
    Expr *a = p_value(p_assignment(p)), *b = NULL, *mask = NULL;
    if (lane!=AIR_LANE_FSQRT) {
      p_expect(p,",");
      b = p_value(p_assignment(p));
    }
    if (lane==AIR_LANE_BLENDV) {
      p_expect(p,",");
      mask = p_value(p_assignment(p));
    }
    uint64_t imm = 0;
    if (lane==AIR_LANE_SHUFFLE||lane==AIR_LANE_PERMUTE2F128||lane==AIR_LANE_FCMP) {
      p_expect(p,",");
      Expr *ie = p_assignment(p);
      if (!p_is_ice(ie)||(imm=const_value(p,ie))>(lane==AIR_LANE_FCMP?31u:255u))
      fe_error(ie->loc,"invalid immediate for __builtin_air_vec_%s",s);
    }
    p_expect(p,")");
    Type *v = a->type;
    bool bitwise = lane==AIR_LANE_AND||lane==AIR_LANE_ANDN||lane==AIR_LANE_OR||lane==AIR_LANE_XOR;
    bool integer = lane==AIR_LANE_ADD||lane==AIR_LANE_SUB||lane==AIR_LANE_CMPEQ||
                   lane==AIR_LANE_CMPSGT||lane==AIR_LANE_SHUFFLE_BYTES;
    bool fp_ok = v->kind==TY_VECTOR&&v->base->kind==TY_FLOAT&&
                 (v->base->size==4||v->base->size==8)&&!integer;
    bool int_ok = v->kind==TY_VECTOR&&v->base->kind==TY_INT&&
                  (bitwise||integer)&&v->size==32;
    if (v->kind!=TY_VECTOR||!air_vec_width(p,v->size)||!(fp_ok||int_ok)||
           (b&&!air_vec_matches(v,b->type))||
           (mask?(v->size!=32||!air_vec_matches(v,mask->type)):
                 !air_simd_lane_rr_valid(lane,v->size,v->base->size|(imm<<8),v->size)))
    fe_error(t.loc,"invalid vector operands for __builtin_air_vec_%s",s);
    Type *rt = fe_ast_alloc(sizeof(*rt));
    *rt = *v;
    rt->is_const = rt->is_volatile = rt->is_atomic = false;
    Expr *e = mk(mask?X_VECTOR_BLENDV:X_VECTOR_LANE,rt,t.loc,a,b);
    e->integer = lane | (imm << 8);
    e->c = mask;
    return e;
  }
  /* By-value integer lane constructor. Fold only a literal list of plain
     integer constants; a dynamic list evaluates its original typed
     initializers. This is not a substitution for the address of a mutable
     compound literal. The byte image is private to the x86 LE value path. */
  if (!strcmp(s,"pack_lanes")) {
    p_expect(p,"(");
    Expr *v = p_assignment(p);
    p_expect(p,")");
    Type *vt = v->type;
    if (vt->kind != TY_VECTOR || vt->base->kind != TY_INT || vt->size != 32 ||
        !air_vec_width(p,vt->size))
      fe_error(t.loc,"invalid vector constructor for __builtin_air_vec_pack_lanes");
    unsigned eb = (unsigned)vt->base->size;
    if (eb != 1 && eb != 2 && eb != 4 && eb != 8)
      fe_error(t.loc,"invalid vector constructor element width");
    if (v->kind != X_INIT_LIST || v->of_type || v->has_range_init ||
        vt->is_volatile || vt->is_atomic || vt->base->is_volatile || vt->base->is_atomic)
      return p_value(v);
    unsigned char image[32] = {0};
    for (Expr *e=v->a; e; e=e->next) {
      size_t n=fe_expr_index(e);
      if (n >= 32/eb) return p_value(v);
      if (!p_is_ice(e)) {
        if (eb==8) return mk(X_VECTOR_PACK4,vt,t.loc,v,NULL);
        return p_value(v);
      }
      uint64_t bits=const_value(p,e);
      for (unsigned j=0;j<eb;++j) image[n*eb+j]=(unsigned char)(bits>>(j*8));
    }
    char *bytes=fe_ast_alloc(sizeof image);
    memcpy(bytes,image,sizeof image);
    Expr *lit=mk(X_STRING,array(fe_char(true),sizeof image),t.loc,NULL,NULL);
    lit->str_bytes=bytes;
    lit->len=sizeof image;
    return mk(X_VECTOR_LOAD,vt,t.loc,p_value(lit),NULL);
  }
  if (!strcmp(s,"shift_left") || !strcmp(s,"shift_right") || !strcmp(s,"permute_qwords")) {
    bool perm=!strcmp(s,"permute_qwords"), left=!strcmp(s,"shift_left");
    p_expect(p,"(");Expr *a=p_value(p_assignment(p));p_expect(p,",");
    Expr *count=p_value(p_assignment(p));p_expect(p,")");
    Type *vt=a->type;
    if(vt->kind!=TY_VECTOR || vt->size!=32 || !air_vec_width(p,32) ||
       vt->base->kind!=TY_INT || (vt->base->size!=2&&vt->base->size!=4&&vt->base->size!=8) ||
       !fe_is_integer(count->type))fe_error(t.loc,"invalid operands to packed integer operation");
    bool known=p_is_ice(count); uint64_t c=known?const_value(p,count):0;
    if(perm && (vt->base->size!=8||!known||c>255))fe_error(t.loc,"expected byte immediate for qword permutation");
    if(perm || (known && c < vt->base->bits)){
      Expr *e=mk(X_VECTOR_LANE,vt,t.loc,a,NULL);
      e->integer=(perm?AIR_LANE_PERMUTE_QWORDS:left?AIR_LANE_SHL:AIR_LANE_SHR)|(c<<8);
      return e;
    }
    /* PSLL/PSRL use the entire unsigned low qword, NOT a modulo-width
       count. Match the intrinsic's int conversion before zero-extending:
       every negative or excessive count produces a zero vector. */
    Type *u64=fe_integer(64,true,5);
    Expr *wide=p_convert(p_convert(count,fe_integer(32,true,3)),u64);
    Expr *b=mk(X_VECTOR_SPLAT,air_vector_type(u64,32),t.loc,wide,NULL);b->integer=8;
    Expr *e=mk(X_VECTOR_LANE,vt,t.loc,a,b);e->integer=left?AIR_LANE_SHL_COUNT:AIR_LANE_SHR_COUNT;
    return e;
  }
  if (!strcmp(s,"movemask8")) {
    p_expect(p,"(");
    Expr *v = p_value(p_assignment(p));
    p_expect(p,")");
    if(v->type->kind!=TY_VECTOR||v->type->size!=32||v->type->base->kind!=TY_INT||
       !air_vec_width(p,32))fe_error(t.loc,"invalid operands for __builtin_air_vec_movemask8");
    Expr *e=mk(X_VECTOR_MOVEMASK,sint(),t.loc,v,NULL);
    e->integer=32;
    return e;
  }
  if (!strcmp(s,"splat")) {
    p_expect(p,"(");
    Expr *be = p_assignment(p);
    if (!p_is_ice(be))fe_error(be->loc,"__builtin_air_vec_splat requires constant byte width");
    uint64_t bytes = const_value(p,be);
    p_expect(p,",");
    Expr *v = p_value(p_assignment(p));
    p_expect(p,")");
    bool ok_fp = v->type->kind == TY_FLOAT && (v->type->bits == 32
        || v->type->bits == 64);
    bool ok_int = v->type->kind == TY_INT && (v->type->bits == 8
        || v->type->bits == 16 || v->type->bits == 32 || v->type->bits == 64);
    if (!air_vec_width(p,bytes)||!(ok_fp||ok_int)||(bytes==16&&v->type->size<4))
    fe_error(t.loc,"invalid __builtin_air_vec_splat width or scalar type");
    Expr *e = mk(X_VECTOR_SPLAT,air_vector_type(v->type,bytes),t.loc,v,NULL);
    e->integer = v->type->size;
    return e;
  }
  if (!strcmp(s,"load")) {
    p_expect(p,"(");
    Expr *ae = p_assignment(p);
    if (!p_is_ice(ae))fe_error(ae->loc,"__builtin_air_vec_load requires constant align flag");
    uint64_t aligned = const_value(p,ae);
    p_expect(p,",");
    Expr *be = p_assignment(p);
    if (!p_is_ice(be))fe_error(be->loc,"__builtin_air_vec_load requires constant byte width");
    uint64_t bytes = const_value(p,be);
    p_expect(p,",");
    Expr *ptr_e = p_value(p_assignment(p));
    p_expect(p,")");
    if (aligned>1||!air_vec_width(p,bytes)||!ptr(ptr_e->type)||
           ptr_e->type->base->is_volatile||ptr_e->type->base->is_atomic||ptr_e->type->base->address_space)
    fe_error(t.loc,"invalid __builtin_air_vec_load operands");
    Type *base = ptr_e->type->base;
    Type *rt = NULL;
    if (base->kind==TY_VECTOR&&base->size==bytes) {
      rt = fe_ast_alloc(sizeof(*rt));
      *rt = *base;
      rt->is_const = rt->is_volatile = rt->is_atomic = false;
    } else if ((base->kind==TY_FLOAT&&(base->bits==32||base->bits==64))||
                 (base->kind==TY_INT&&(base->bits==8||base->bits==16||base->bits==32||base->bits==64))) {
      rt = air_vector_type(base,bytes);
    } else fe_error(ptr_e->loc,"unsupported pointer type for __builtin_air_vec_load");
    Expr *e = mk(X_VECTOR_LOAD,rt,t.loc,ptr_e,NULL);
    e->integer = aligned;
    return e;
  }
  if (!strcmp(s,"store")) {
    p_expect(p,"(");
    Expr *ae = p_assignment(p);
    if (!p_is_ice(ae))fe_error(ae->loc,"__builtin_air_vec_store requires constant align flag");
    uint64_t aligned = const_value(p,ae);
    p_expect(p,",");
    Expr *ptr_e = p_value(p_assignment(p));
    p_expect(p,",");
    Expr *vec_e = p_value(p_assignment(p));
    p_expect(p,")");
    if (aligned>1||!ptr(ptr_e->type)||ptr_e->type->base->is_const||
           ptr_e->type->base->is_volatile||ptr_e->type->base->is_atomic||
           ptr_e->type->base->address_space||
           vec_e->type->kind!=TY_VECTOR||!air_vec_width(p,vec_e->type->size))
    fe_error(t.loc,"invalid __builtin_air_vec_store operands");
    Expr *e = mk(X_VECTOR_STORE,fe_basic(TY_VOID,0),t.loc,ptr_e,vec_e);
    e->integer = aligned;
    return e;
  }
  return NULL;
}

static bool integer_vector128(const Type *t) {
  return t->kind == TY_VECTOR && t->size == 16 && t->base->kind == TY_INT;
}
static Type *vector_mask_type(Type *vector) {
  unsigned n = vector->base->bits;
  Type *r = fe_ast_alloc(sizeof(*r));
  *r = *vector;
  r->base = fe_integer(n,false,n==8?1:n==16?2:n==32?3:4);
  r->align = 16;
  r->uns = r->is_const = r->is_volatile = r->is_atomic = false;
  return r;
}
static Expr *vector_builtin(Parser *p,Tok t,ExprKind kind) {
  p_expect(p,"(");
  Expr *a = p_value(p_assignment(p)), *b = NULL;
  if (kind!=X_VECTOR_MOVEMASK) {
    p_expect(p,",");
    b = p_value(p_assignment(p));
  }
  p_expect(p,")");
  if (!integer_vector128(a->type))
  fe_error(a->loc,"x86 vector builtin requires a 128-bit integer vector");
  if (kind==X_VECTOR_MOVEMASK)return mk(kind,sint(),t.loc,a,NULL);
  if (kind==X_VECTOR_CMP) {
    if (!integer_vector128(b->type)||a->type->base->bits!=16||b->type->base->bits!=16)
    fe_error(t.loc,"pcmpeqw128 requires two vectors of eight 16-bit integers");
    Expr *e = mk(kind,vector_mask_type(a->type),t.loc,a,b);
    e->integer = 1;
    return e;
  }
  if (a->type->base->bits!=64||!fe_is_integer(b->type)||!p_is_ice(b))
  fe_error(t.loc,"psrldqi128 requires a 64-bit lane vector and an immediate");
  uint64_t bits, hi;
  p_const_words(p,b,&bits,&hi);
  if (hi||bits>2040||bits%8)fe_error(b->loc,"psrldqi128 immediate must encode an 8-bit byte count");
  Expr *e = mk(kind,a->type,t.loc,a,NULL);
  e->integer = bits / 8;
  return e;
}
static Expr *x64_bmi_expr(Parser *p,Tok t,unsigned bmi) {
  unsigned width = air_x64_bmi_width(bmi), op = air_x64_bmi_operation(bmi);
  unsigned isa = fe_x64_bmi_isa(bmi);
  /* At file scope, typeof/sizeof/_Generic can inspect the signature
       under the pragma without producing any machine instruction. */
  unsigned available = p->function ? p->function->x64_isa : t.x64_isa;
  if (!(available&isa))
  fe_error(t.loc,"%s requires a function with #pragma GCC target(\"%s\")",t.text,
                 isa==FE_X64_BMI?"bmi":"bmi2");
  Type *word = fe_integer(width*8,true,width==2?2:width==4?3:5);
  p_expect(p,"(");
  Expr *a = assign_in(p,p_assignment(p),word), *b = NULL;
  if (op!=AIR_BMI_TZCNT) {
    p_expect(p,",");
    b = assign_in(p,p_assignment(p),word);
  }
  p_expect(p,")");
  Expr *e = mk(X_X64_BMI,word,t.loc,a,b);
  e->integer = bmi;
  return e;
}
static Expr *x64_carry_expr(Parser *p,Tok t,unsigned carry) {
  unsigned width = carry&15;
  Type *byte = fe_integer(8,true,1), *word = fe_integer(width*8,true,width==4?3:5);
  p_expect(p,"(");
  Expr *cf = assign_in(p,p_assignment(p),byte);
  p_expect(p,",");
  Expr *lhs = assign_in(p,p_assignment(p),word);
  p_expect(p,",");
  Expr *rhs = assign_in(p,p_assignment(p),word);
  p_expect(p,",");
  Expr *dst = p_value(p_assignment(p));
  p_expect(p,")");
  Type *output = word;
  if (!nullvalue(dst)) {
    Type *base = ptr(dst->type) ? dst->type->base : NULL;
    if (!base||base->is_const||base->is_atomic||base->address_space||
           (base->kind!=TY_VOID&&!compatible(base,word)))
    fe_error(dst->loc,"%s output requires a pointer to a writable compatible unsigned integer",t.text);
    if (base->is_volatile) {
      output = fe_ast_alloc(sizeof(*output));
      *output = *word;
      output->is_volatile = true;
    }
  }
  dst = assign_in(p,dst,fe_ptr(output));
  cf->next = lhs;
  lhs->next = rhs;
  rhs->next = dst;
  Expr *e = mk(X_X64_CARRY,byte,t.loc,cf,NULL);
  e->of_type = output;
  e->integer = carry;
  return e;
}
static Expr *x64_flags_expr(Parser *p,Tok t,unsigned flags_mode) {
  p_expect(p,"(");
  Type *word = fe_integer(64,true,5);
  Expr *a = NULL;
  if (flags_mode==2)a = assign_in(p,p_assignment(p),word);
  p_expect(p,")");
  return mk(X_X64_FLAGS,a?fe_basic(TY_VOID,0):word,t.loc,a,NULL);
}
/* Dispatch builtins with the "__builtin_ia32_" prefix already stripped. */
static Expr *ia32_builtin(Parser *p,Tok t,const char *s) {
  const FeWmmOp *w = fe_wmm_find(s);
  if (w) {
    unsigned isa = p->function ? p->function->x64_isa : t.x64_isa;
    if (!p->options || p->options->target!=FE_TARGET_X86_64 || p->options->no_sse ||
           p->options->no_sse2 || !(isa&w->isa))
    fe_error(t.loc,"%s requires x86-64 SSE2 and the %s target option",
                     t.text,w->isa==FE_X64_AES?"aes":"pclmul");
    Expr *v[2] = {0};
    unsigned imm = 0;
    p_expect(p,"(");
    for (unsigned n=0;n<w->vectors;n++) {
      if (n)p_expect(p,",");
      v[n] = p_value(p_assignment(p));
      Type *vt = v[n]->type;
      if (!integer_vector128(vt) || !compatible(vt->base,fe_integer(64,false,5)))
      fe_error(v[n]->loc,"%s requires a vector of two signed long long lanes",t.text);
    }
    if (w->immediate) {
      p_expect(p,",");
      Expr *i = p_assignment(p);
      if (!fe_is_integer(i->type)||!p_is_ice(i))
      fe_error(i->loc,"%s requires an integer constant immediate",t.text);
      uint64_t lo, hi;
      p_const_words(p,i,&lo,&hi);
      if (hi||lo>255)fe_error(i->loc,"%s immediate must be in [0,255]",t.text);
      imm = (unsigned)lo;
    }
    p_expect(p,")");
    Expr *e = mk(X_X64_WMM,v[0]->type,t.loc,v[0],v[1]);
    e->integer = ((unsigned)(w-fe_wmm_ops) << 8) | imm;
    return e;
  }
  switch (s[0]) {
    case 'a' :
    case 's' : {
      unsigned carry = fe_x64_carry_suffix(s);
      return carry ? x64_carry_expr(p,t,carry) : NULL;
    }
    case 'b' : {
      unsigned width, rank;
      FeBitOp bsr = fe_bit_ia32_suffix(s,&width,&rank);
      if (bsr)return bit_intrinsic_op(p,t,bsr,width,rank);
      unsigned bmi = fe_x64_bmi_suffix(s);
      return bmi ? x64_bmi_expr(p,t,bmi) : NULL;
    }
    case 'c' : {
      unsigned crc_width = fe_x64_crc32_suffix(s);
      if (!crc_width)return NULL;
      if (!p->function||!(p->function->x64_isa&FE_X64_CRC32))
      fe_error(t.loc,"%s requires a function with #pragma GCC target(\"crc32\")",t.text);
      Type *state = fe_integer(crc_width==8?64:32,true,crc_width==8?5:3);
      Type *input = fe_integer(crc_width*8,true,crc_width==8?5:crc_width==4?3:crc_width==2?2:1);
      p_expect(p,"(");
      Expr *acc = assign_in(p,p_assignment(p),state);
      p_expect(p,",");
      Expr *value = assign_in(p,p_assignment(p),input);
      p_expect(p,")");
      Expr *e = mk(X_X64_CRC32,state,t.loc,acc,value);
      e->integer = crc_width;
      return e;
    }
    case 'm' :
    if (strcmp(s,"movntdq"))return NULL;
    if (!p->options||p->options->no_sse||p->options->no_sse2)
    fe_error(t.loc,"__builtin_ia32_movntdq requires SSE2");
    p_expect(p,"(");
    Expr *dst = p_value(p_assignment(p));
    p_expect(p,",");
    Expr *source = p_value(p_assignment(p));
    p_expect(p,")");
    if (nullvalue(dst))dst = p_convert(dst,fe_ptr(fe_basic(TY_VOID,0)));
    Type *object = ptr(dst->type) ? dst->type->base : NULL;
    Type *lane = fe_integer(64,false,5); /* GCC's V2DI: signed long long lanes. */
    if (!object||object->is_const||object->is_volatile||object->is_atomic||object->address_space||
           (object->kind!=TY_VOID&&(!integer_vector128(object)||!compatible(object->base,lane)))||
           !integer_vector128(source->type)||!compatible(source->type->base,lane))
    fe_error(t.loc,"__builtin_ia32_movntdq requires a writable V2DI or void pointer and a V2DI value");
    /* The caller must provide a 16-byte-aligned destination and issue
           any fence needed for observing the streaming store. */
    return mk(X_VECTOR_MOVNTDQ,fe_basic(TY_VOID,0),t.loc,dst,source);
    case 'p' : {
      if (!strcmp(s,"pause")) {
        p_expect(p,"(");
        p_expect(p,")");
        return mk(X_X64_PAUSE,fe_basic(TY_VOID,0),t.loc,NULL,NULL);
      }
      if (!strcmp(s,"pmovmskb128"))return vector_builtin(p,t,X_VECTOR_MOVEMASK);
      if (!strcmp(s,"pcmpeqw128"))return vector_builtin(p,t,X_VECTOR_CMP);
      if (!strcmp(s,"psrldqi128"))return vector_builtin(p,t,X_VECTOR_SHR_BYTES);
      unsigned bmi = fe_x64_bmi_suffix(s);
      return bmi ? x64_bmi_expr(p,t,bmi) : NULL;
    }
    case 'r' : {
      FeX64Counter counter = fe_x64_counter_suffix(s);
      if (counter) {
        p_expect(p,"(");
        Expr *a = NULL;
        if (counter==FE_X64_RDPMC)a = assign_in(p,p_assignment(p),sint());
        if (counter==FE_X64_RDTSCP)a = assign_in(p,p_assignment(p),fe_ptr(fe_integer(32,true,3)));
        p_expect(p,")");
        Expr *e = mk(X_X64_COUNTER,fe_integer(64,true,5),t.loc,a,NULL);
        e->integer = counter;
        return e;
      }
      unsigned rotate = fe_x64_rotate_suffix(s);
      if (rotate) {
        unsigned width = rotate&3;
        Type *word = fe_integer(width*8,true,width);
        p_expect(p,"(");
        Expr *a = assign_in(p,p_assignment(p),word);
        p_expect(p,",");
        Expr *b = assign_in(p,p_assignment(p),sint());
        p_expect(p,")");
        Expr *e = mk(X_X64_ROTATE,word,t.loc,a,b);
        e->integer = rotate;
        return e;
      }
      unsigned flags_mode = fe_x64_flags_suffix(s);
      return flags_mode ? x64_flags_expr(p,t,flags_mode) : NULL;
    }
    case 't' : {
      unsigned bmi = fe_x64_bmi_suffix(s);
      return bmi ? x64_bmi_expr(p,t,bmi) : NULL;
    }
    case 'w' : {
      unsigned flags_mode = fe_x64_flags_suffix(s);
      return flags_mode ? x64_flags_expr(p,t,flags_mode) : NULL;
    }
    default : return NULL;
  }
}
static Expr *abs_builtin(Parser *p,Tok t,Type *type) {
  p_expect(p,"(");
  Expr *a = assign_in(p,p_assignment(p),type);
  p_expect(p,")");
  if (p_is_ice(a)) {
    FoldWord v = const_value(NULL,a), min = (FoldWord)1 << (type->bits-1);
    FoldSigned n = (FoldSigned)v;
    if (n!=-(FoldSigned)min)return integer(t.loc,type,(uint64_t)(n<0?-n:n));
  }
  return mk(X_ABS,type,t.loc,a,NULL);
}
static Expr *math_builtin_expr(Parser *p,Tok t,const char *s) {
  unsigned math_width = 0, math_arity = fe_math_builtin_suffix(s,&math_width);
  if (!math_arity)return NULL;
  /* long double hosted calls use the native libc ABI; a forced
       binary64 long double can use the equivalent double symbol. */
  const char *symbol = s;
  Type *f = math_width == 80 ? fe_long_double(p->options) : fe_basic(TY_FLOAT,math_width);
  if (math_width==80&&f->bits==64)symbol = fe_copy(symbol,strlen(symbol)-1);
  Type *args[] = {f, f};
  return library_designator(t,symbol,f,args,math_arity,false);
}
static Expr *complex_part_builtin(Parser *p,Tok t,bool imag,unsigned width) {
  p_expect(p,"(");
  Expr *a = p_value(p_assignment(p));
  p_expect(p,")");
  Type *out = width == 80 ? fe_long_double(p->options) : fe_basic(TY_FLOAT,width);
  if (a->type->kind==TY_COMPLEX) {
    if (a->type->is_atomic)fe_error(t.loc,"native atomic complex projection is not implemented");
    /* Unlike GNU __real__/__imag__, builtins yield a value rather
           than an assignable component of the original object. */
    return mk(X_CAST,out,t.loc,complex_projection(a,imag,t.loc),NULL);
  }
  if (!arith(a->type))fe_error(t.loc,"complex component builtin requires an arithmetic argument");
  if (!imag)return mk(X_CAST,out,t.loc,a,NULL);
  return mk(X_COMMA,out,t.loc,a,mk(X_FLOAT,out,t.loc,NULL,NULL));
}
static Expr *float_special_builtin(Parser *p,Tok t,bool quiet,bool signaling,unsigned width) {
  p_expect(p,"(");
  uint64_t payload = (signaling || quiet) ? nan_payload(p,t) : 0;
  p_expect(p,")");
  Type *out = width == 80 ? fe_long_double(p->options) : fe_basic(TY_FLOAT,width);
  width = out->bits;
  unsigned fraction = width == 32 ? 23 : width == 64 ? 52 : 63;
  uint64_t quiet_bit = UINT64_C(1) << (fraction-1);
  payload &= quiet_bit-1;
  if (quiet)payload |= quiet_bit;
  if (signaling&&!payload)payload = quiet_bit >> 1;
  Expr *e = mk(X_FLOAT,out,t.loc,NULL,NULL);
  e->real_raw = true;
  e->integer = payload | (width == 32 ? UINT64_C(0x7f800000) :
                          width == 64 ? UINT64_C(0x7ff0000000000000) : UINT64_C(1)
                          << 63);
  e->real_hi = 0;
  e->real_exponent = width == 80 ? 0x7fff : 0;
  return e;
}
static Expr *setjmp_builtin(Parser *p,Tok t,bool jump) {
  if (!p->function)fe_error(t.loc,"%s is only available in a function",t.text);
  p_expect(p,"(");
  Expr *buffer = p_value(p_assignment(p));
  if (buffer->type->kind!=TY_PTR||buffer->type->base->kind==TY_FN||
       buffer->type->base->address_space||(!jump&&buffer->type->base->is_const))
  fe_error(buffer->loc,"%s requires a%s generic object pointer",t.text,jump?"":" writable");
  if (jump) {
    p_expect(p,",");
    Expr *value = p_assignment(p);
    uint64_t lo, hi;
    if (!fe_is_integer(value->type)||!p_is_ice(value))
    fe_error(value->loc,"__builtin_longjmp requires the integer constant 1");
    p_const_words(p,value,&lo,&hi);
    if (lo!=1||hi)fe_error(value->loc,"__builtin_longjmp requires the integer constant 1");
  }
  p_expect(p,")");
  return mk(jump?X_GNU_LONGJMP:X_GNU_SETJMP,jump?fe_basic(TY_VOID,0):sint(),t.loc,buffer,NULL);
}
static Expr *address_builtin(Parser *p,Tok t,bool ret) {
  const char *which = ret ? "return address" : "frame address";
  if (!p->function)fe_error(t.loc,"%s is only available in a function",which);
  p_expect(p,"(");
  Expr *level = p_assignment(p);
  p_expect(p,")");
  if (!p_is_ice(level))fe_error(level->loc,"%s depth must be an integer constant",which);
  uint64_t depth, hi;
  p_const_words(p,level,&depth,&hi);
  if (hi||depth>UINT_MAX)fe_error(level->loc,"%s depth must be nonnegative and representable",which);
  Expr *e = mk(ret?X_RETURN_ADDRESS:X_FRAME_ADDRESS,fe_ptr(fe_basic(TY_VOID,0)),t.loc,NULL,NULL);
  e->integer = depth;
  return e;
}
static Expr *va_arg_builtin(Parser *p,Tok t) {
  if (p->options&&p->options->target!=FE_TARGET_X86_64)
  fe_error(t.loc,"direct va_arg builtin is not supported for this target; use va_arg from <stdarg.h>");
  return va_builtin(p,t,X_VA_ARG);
}
static Expr *unreachable_or_trap_builtin(Parser *p,Tok t,bool is_trap) {
  p_expect(p,"(");
  p_expect(p,")");
  ExprKind kind = p->options->distinct_unreachable && !is_trap
      ? X_SOURCE_UNREACHABLE : X_UNREACHABLE;
  Expr *u = mk(kind,fe_basic(TY_VOID,0),t.loc,NULL,NULL);
  u->integer = is_trap ? 1 : 0;
  return u;
}
/* Dispatch builtins with the "__builtin_" prefix already stripped. */
static Expr *gnu_builtin(Parser *p,Tok t,const char *s) {
  unsigned width = 0;
  switch (s[0]) {
    case '_' :
    if (!strcmp(s,"__clear_cache")) {
      Type *v = fe_basic(TY_VOID,0), *address = fe_ptr(v);
      Type *args[] = {address, address};
      return library_designator(t,CIR_X64_CLEAR_CACHE,v,args,2,false);
    }
    return NULL;
    case 'C' :
    case 'F' :
    case 'L' :
    return source_builtin(p,t,s);
    case 'a' :
    if (!strcmp(s,"abort")) {
      /* The explicit spelling denotes the ABI function even with
               -fno-builtin or in a freestanding translation unit. */
      p_expect(p,"(");
      p_expect(p,")");
      return mk(X_ABORT,fe_basic(TY_VOID,0),t.loc,NULL,NULL);
    }
    if (!strcmp(s,"abs"))return abs_builtin(p,t,sint());
    if (!strcmp(s,"alloca")) {
      p_expect(p,"(");
      Expr *n = assign_in(p,p_assignment(p),usize());
      p_expect(p,")");
      return mk(X_ALLOCA,fe_ptr(fe_basic(TY_VOID,0)),t.loc,n,NULL);
    }
    if (!strcmp(s,"assume_aligned")) {
      Type *v = fe_basic(TY_VOID,0), *cv = fe_basic(TY_VOID,0);
      cv->is_const = true;
      p_expect(p,"(");
      Expr *ptr_arg = assign_in(p,p_assignment(p),fe_ptr(cv));
      p_expect(p,",");
      Expr *alignment = assign_in(p,p_assignment(p),usize());
      Expr *effects = alignment;
      if (p_accept(p,",")) {
        Expr *offset = p_value(p_assignment(p));
        /* GCC's optional vararg accepts any scalar, but only an
                   integer can describe a meaningful byte offset. */
        if (!fe_is_integer(offset->type))
        fe_error(offset->loc,"__builtin_assume_aligned offset must be integer");
        effects = mk(X_COMMA,offset->type,t.loc,alignment,offset);
      }
      p_expect(p,")");
      Type *result = fe_ptr(v);
      /* A valid hint returns its original pointer. Do not retain unsafe
               alignment assumptions; evaluating arguments remains mandatory.
               Arguments have no fixed relative evaluation order in C. */
      return mk(X_COMMA,result,t.loc,effects,p_convert(ptr_arg,result));
    }
    if (!strncmp(s,"air_",4)) {
      if (!strcmp(s+4,"x86_imm")||!strcmp(s+4,"x86_immset")) {
        p_expect(p,"(");
        Expr *e = p_assignment(p);
        p_expect(p,",");
        Expr *bound = p_assignment(p);
        p_expect(p,")");
        if (!fe_is_integer(e->type)||!p_is_ice(e)||!p_is_ice(bound))
        fe_error(t.loc,"intrinsic requires an integer constant immediate");
        uint64_t max = const_value(p,bound);
        if (!strcmp(s+4,"x86_immset")) {
          uint64_t imm = const_value(p,e);
          if (max>0xffff||imm>15||!(max&(1u<<imm)))
          fe_error(t.loc,"unsupported immediate value for this intrinsic");
        } else if (max>255 || const_value(p,e)>max)
        fe_error(t.loc,"intrinsic immediate is outside [0,%u]",(unsigned)max);
        return integer(t.loc,sint(),0);
      }
      if (!strcmp(s+4,"x86_require")) {
        p_expect(p,"(");
        Expr *e = p_assignment(p);
        p_expect(p,")");
        if (!p_is_ice(e))fe_error(t.loc,"expected constant x86 target feature mask");
        uint64_t need = const_value(p,e);
        if (!need||p->options->target!=FE_TARGET_X86_64||p->options->no_sse||
                   (need & ~(uint64_t)p->options->x64_subfeatures)) {
          static const char *names[] = {
            "sse2",
#define FE_X86_FEATURE(key, name, parent) name,
#include "../x86_extra_features.def"
#undef FE_X86_FEATURE
                    };
          for (unsigned j=0;j<FE_XF_COUNT;j++)
          if ((need&(1u<<j))&&!(p->options->x64_subfeatures&(1u<<j)))
          fe_error(t.loc,"intrinsic requires the %s target option",names[j]);
          fe_error(t.loc,"intrinsic requires native x86 target features");
        }
        return integer(t.loc,sint(),0);
      }
      if (!strcmp(s+4,"va_kind")) {
        p_expect(p,"(");
        Type *ty = p_typename(p);
        p_expect(p,")");
        if (ptr(ty)||ty->kind==TY_NULLPTR||(fe_is_integer(ty)&&ty->bits<=64))return integer(t.loc,sint(),0);
        if (ty->kind==TY_FLOAT)return integer(t.loc,sint(),ty->bits==80?2:1);
        if (fe_is_integer(ty)&&ty->bits<=128)return integer(t.loc,sint(),4u+(1u|(1u<<2)));
        if (aggregate(ty)) {
          CirType ct = cir_type(ty);
          if (!ct.size)return integer(t.loc,sint(),3);
          if (ct.flags&CIR_BY_MEMORY)return integer(t.loc,sint(),2);
          if (ct.abi==CIR_ABI_SSE128)return integer(t.loc,sint(),1);
          if (ct.abi)return integer(t.loc,sint(),4u+ct.abi);
        }
        fe_error(t.loc,"unsupported va_arg classification for this ABI");
      }
      /* Map the private legacy spelling to the same semantic operation so
               old preprocessed C remains usable. No output-mode-dependent parsing. */
      if (!strcmp(s+4,"llvm_va_arg"))return va_arg_builtin(p,t);
      if (!strncmp(s+4,"vec_",4))return air_vec_builtin(p,t,s+8);
      if (p->options&&p->options->posit_types) {
        bool into_posit = false;
        unsigned posit_bits = fe_posit_repr_builtin_suffix(s,&into_posit);
        if (posit_bits) {
          p_expect(p,"(");
          Expr *a = p_value(p_assignment(p));
          p_expect(p,")");
          Type *type = into_posit ? fe_basic(TY_POSIT,posit_bits) : fe_integer(posit_bits,true,posit_bits==32?3:4);
          if (a->type->bits!=posit_bits||(into_posit?
                         a->type->kind!=TY_INT||!a->type->uns:a->type->kind!=TY_POSIT))
          fe_error(a->loc,"posit representation builtin expects the matching %s",
                                 into_posit?"unsigned integer word":"posit type");
          /* This conversion is a bit-preserving CIR identity, not a C cast. */
          Expr *e = mk(X_CAST,type,t.loc,a,NULL);
          e->posit_bits = true;
          return e;
        }
      }
      return NULL;
    }
    return overflow_builtin(p,t,s);
    case 'b' :
    if (!strcmp(s,"branchless_choice"))return branchless_choice_builtin(p,t);
    return bit_intrinsic(p,t,s);
    case 'c' :
    if (!strncmp(s,"cimag",5)&&fe_float_width_suffix(s+5,&width))return complex_part_builtin(p,t,true,width);
    if (!strncmp(s,"creal",5)&&fe_float_width_suffix(s+5,&width))return complex_part_builtin(p,t,false,width);
    if (!strcmp(s,"complex")) {
      p_expect(p,"(");
      Expr *re = p_value(p_assignment(p));
      p_expect(p,",");
      Expr *im = p_value(p_assignment(p));
      p_expect(p,")");
      if (re->type->kind!=TY_FLOAT||!compatible(re->type,im->type))
      fe_error(t.loc,"__builtin_complex requires two matching real floating operands");
      return mk(X_COMPLEX_VALUE,fe_complex(re->type),t.loc,re,im);
    }
    if (!strcmp(s,"clear_padding")) {
      p_expect(p,"(");
      Expr *address = p_value(p_assignment(p));
      p_expect(p,")");
      Type *object = ptr(address->type) ? address->type->base : NULL;
      if (object&&object->address_space)fe_error(t.loc,"clear_padding in an x86 named address space is unsupported");
      if (!object||object->incomplete||object->is_const||object->is_atomic)
      fe_error(t.loc,"clear_padding requires a pointer to a writable complete object");
      Expr *e = mk(X_CLEAR_PADDING,fe_basic(TY_VOID,0),t.loc,address,NULL);
      if (aggregate(object)||object->kind==TY_ARRAY||object->kind==TY_COMPLEX) {
        /* Bound compile-time storage and bytewise masks for large objects. */
        if (object->size>65536)fe_error(t.loc,"clear_padding aggregate exceeds 65536 bytes");
        bool vol = false;
        unsigned char *mask = fe_ast_alloc(object->size);
        padding_mask(object,mask,0,&vol,t.loc);
        e->pad_mask = (const char *)mask;
        e->real_raw = vol;
      } else if (!fe_is_integer(object)&&object->kind!=TY_PTR&&object->kind!=TY_FLOAT)
      fe_error(t.loc,"clear_padding unsupported object representation");
      e->of_type = object;
      return e;
    }
    if (!strcmp(s,"choose_expr")) {
      p_expect(p,"(");
      bool sel = const_value(p,p_assignment(p)) != 0;
      p_expect(p,",");
      Expr *a = p_assignment(p);
      p_expect(p,",");
      Expr *b = p_assignment(p);
      p_expect(p,")");
      return sel ? a : b;
    }
    if (!strcmp(s,"constant_p")) {
      p_expect(p,"(");
      Expr *e = p_assignment(p);
      p_expect(p,")");
      return integer(t.loc,sint(),builtin_constant_form(e));
    }
    if (!strcmp(s,"c23_va_start"))return va_builtin(p,t,X_VA_START);
    return bit_intrinsic(p,t,s);
    case 'e' :
    if (!strncmp(s,"expect",6)) {
      if (!s[6])return expect_builtin(p,t,false);
      if (!strcmp(s+6,"_with_probability"))return expect_builtin(p,t,true);
      return NULL;
    }
    if (!strcmp(s,"extract_return_addr")) {
      /* This native frontend targets x86-64 SysV, whose saved return
               address is already a code pointer (no tag or offset to strip). */
      p_expect(p,"(");
      Type *address = fe_ptr(fe_basic(TY_VOID,0));
      Expr *source = assign_in(p,p_assignment(p),address);
      p_expect(p,")");
      return mk(X_CAST,address,t.loc,source,NULL);
    }
    return NULL;
    case 'f' :
    /* The explicit IEC 60559 operation rounds only once. Calling libm keeps
           its semantics on baseline targets without hardware FMA and does not
           authorize contraction of ordinary multiplication/addition. */
    if (!strncmp(s,"fma",3)&&(!s[3]||(s[3]=='f'&&!s[4]))) {
      bool single = s[3] == 'f';
      Type *fp = fe_basic(TY_FLOAT,single?32:64), *args[] = {fp, fp, fp};
      Expr *e = library_designator(t,single?"fmaf":"fma",fp,args,3,false);
      e->var->ieee_fma_builtin = p->options && p->options->no_math_errno &&
      (p->options->target == FE_TARGET_AARCH64 ||
          p->options->target == FE_TARGET_RV64 ||
          (p->options->target == FE_TARGET_X86_64 &&
           !p->options->no_sse));
      return e;
    }
    if (!strncmp(s,"fabs",4)&&fe_float_width_suffix(s+4,&width)) {
      Type *f = width == 80 ? fe_long_double(p->options) : fe_basic(TY_FLOAT,width);
      p_expect(p,"(");
      Expr *a = assign_in(p,p_assignment(p),f);
      p_expect(p,")");
      if (constexpr_arithmetic(a)) {
        Expr *r = mk(X_FLOAT,f,t.loc,NULL,NULL);
        uint64_t bits;
        uint16_t exp;
        if (p_raw_real(a,&bits,&exp)) {
          r->integer = bits;
          r->real_hi = 0;
          r->real_exponent = exp;
          r->real_raw = true;
        }
        else expr_set_real(r,p_const_real(NULL,a));
        if (f->bits==80)r->real_exponent &= 0x7fff;
        else r->integer &= (UINT64_C(1) << (f->bits-1))-1;
        return r;
      }
      return mk(X_FABS,f,t.loc,a,NULL);
    }
    if (!strcmp(s,"fpclassify"))return fpclassify_builtin(p,t);
    if (!strcmp(s,"frame_address"))return address_builtin(p,t,false);
    return bit_intrinsic(p,t,s);
    case 'h' :
    if (!strcmp(s,"has_attribute"))return has_attribute_builtin(p,t);
    if (!strncmp(s,"huge_val",8)&&fe_float_width_suffix(s+8,&width))
    return float_special_builtin(p,t,false,false,width);
    return NULL;
    case 'i' :
    if (!strncmp(s,"ia32_",5))return ia32_builtin(p,t,s+5);
    if (s[1]=='s') {
      unsigned relation = fe_quiet_cmp_suffix(s);
      if (relation) {
        p_expect(p,"(");
        Expr *a = p_value(p_assignment(p));
        p_expect(p,",");
        Expr *b = p_value(p_assignment(p));
        p_expect(p,")");
        if ((a->type->kind!=TY_FLOAT&&!fe_is_integer(a->type))||
                   (b->type->kind!=TY_FLOAT&&!fe_is_integer(b->type))||
                   (a->type->kind!=TY_FLOAT&&b->type->kind!=TY_FLOAT))
        fe_error(t.loc,"ordered floating comparison requires real arithmetic operands with at least one floating operand");
        Type *common = fe_usual(promote(a)->type,promote(b)->type);
        a = p_convert(a,common);
        b = p_convert(b,common);
        if (common->bits<=80&&constexpr_arithmetic(a)&&constexpr_arithmetic(b)) {
          long double x = p_const_real(NULL,a), y = p_const_real(NULL,b);
          bool unordered = x != x || y != y;
          bool v = relation == FE_FCMP_UNORDERED ? unordered : !unordered &&
          (relation == FE_FCMP_GT ? x > y : relation == FE_FCMP_GE ? x >= y :
              relation == FE_FCMP_LT ? x < y : relation == FE_FCMP_LE
              ? x <= y : x != y);
          return integer(t.loc,sint(),v);
        }
        Expr *e = mk(X_FP_QUIET_CMP,sint(),t.loc,a,b);
        /* RV64 ordered FLT/FLE signal quiet NaNs. Guard ordered
                   relations using quiet equality, while still observing an
                   sNaN in either operand. Other unproven targets and
                   binary128 helper calls use the conservative form too. */
        if (common->bits==128||(p->options&&p->options->target!=FE_TARGET_X86_64&&p->options->target!=FE_TARGET_AARCH64))
        relation |= FE_FCMP_GUARD;
        /* GCC RV64 restores fflags after FLT/FLE; these four
                   ordered predicates do not raise invalid, even for sNaN.
                   Lessgreater/unordered still use FEQ and observe sNaNs. */
        if (p->options&&p->options->target==FE_TARGET_RV64&&
                   (relation&~FE_FCMP_GUARD)<=FE_FCMP_LE)
        relation |= FE_FCMP_NAN_BITS;
        e->integer = relation;
        return e;
      }
      if (!strcmp(s+2,"inf")||!strcmp(s+2,"inf_sign")) {
        p_expect(p,"(");
        Expr *a = p_value(p_assignment(p));
        p_expect(p,")");
        if (a->type->kind!=TY_FLOAT)fe_error(t.loc,"infinity test requires a real floating argument");
        unsigned w = a->type->bits;
        if (w!=32&&w!=64&&w!=80)
        fe_error(t.loc,"unsupported floating format for infinity test");
        uint64_t bits;
        uint16_t exp;
        if (p_raw_real(a,&bits,&exp)) {
          bool neg = w == 80 ? (exp >> 15) != 0 : (bits >> (w-1)) != 0;
          uint64_t mag = w == 80 ? bits : bits&((UINT64_C(1) << (w-1))-1);
          bool inf = w == 80 ? ((exp&0x7fff) == 0x7fff && mag == (UINT64_C(1)
              << 63)) :
          mag == (w == 32 ? UINT32_C(0x7f800000) : UINT64_C(0x7ff0000000000000));
          return integer(t.loc,sint(),inf?(neg?UINT64_MAX:1):0);
        }
        if (constexpr_arithmetic(a)) {
          long double x = p_const_real(NULL,a);
          return integer(t.loc,sint(),isinf(x)?(signbit(x)?UINT64_MAX:1):0);
        }
        return mk(X_ISINF,sint(),t.loc,a,NULL);
      }
      if (!strcmp(s+2,"finite")) {
        p_expect(p,"(");
        Expr *a = p_value(p_assignment(p));
        p_expect(p,")");
        if (a->type->kind!=TY_FLOAT)fe_error(t.loc,"__builtin_isfinite requires a real floating argument");
        unsigned w = a->type->bits;
        if (w!=32&&w!=64&&w!=80)
        fe_error(t.loc,"unsupported floating format for __builtin_isfinite");
        uint64_t bits;
        uint16_t exponent;
        if (p_raw_real(a,&bits,&exponent)) {
          uint64_t mask = w == 32 ? UINT32_C(0x7f800000) : UINT64_C(0x7ff0000000000000);
          bool finite = w == 80
              ? (exponent&0x7fff) != 0x7fff : (bits&mask) != mask;
          return integer(t.loc,sint(),finite);
        }
        if (constexpr_arithmetic(a))return integer(t.loc,sint(),isfinite(p_const_real(NULL,a)));
        return mk(X_ISFINITE,sint(),t.loc,a,NULL);
      }
      if (!strcmp(s+2,"nan")) {
        p_expect(p,"(");
        Expr *a = p_value(p_assignment(p));
        p_expect(p,")");
        if (a->type->kind!=TY_FLOAT)fe_error(t.loc,"__builtin_isnan requires a real floating argument");
        if (a->type->bits!=32 && a->type->bits!=64 && a->type->bits!=80)
        fe_error(t.loc,"unsupported floating format for __builtin_isnan");
        uint64_t bits;
        uint16_t exponent;
        if (p_raw_real(a,&bits,&exponent)) {
          bool nan = a->type->bits == 32 ? (bits&UINT32_C(0x7fffffff))
              > UINT32_C(0x7f800000) :
          a->type->bits == 64 ? (bits&UINT64_C(0x7fffffffffffffff)) > UINT64_C(0x7ff0000000000000) :
          (exponent&0x7fff) == 0x7fff && (bits&UINT64_C(0x7fffffffffffffff));
          return integer(t.loc,sint(),nan);
        }
        if (a->kind==X_FLOAT) {
          long double r = expr_get_real(a);
          return integer(t.loc,sint(),r!=r);
        }
        return mk(X_ISNAN,sint(),t.loc,a,NULL);
      }
      return NULL;
    }
    if (s[1]=='n'&&s[2]=='f'&&fe_float_width_suffix(s+3,&width))
    return float_special_builtin(p,t,false,false,width);
    return NULL;
    case 'l' :
    if (!strcmp(s,"labs"))return abs_builtin(p,t,sword());
    if (!strcmp(s,"llabs"))return abs_builtin(p,t,fe_integer(64,false,5));
    if (!strcmp(s,"longjmp"))return setjmp_builtin(p,t,true);
    return math_builtin_expr(p,t,s);
    case 'm' : {
      if (!strcmp(s,"malloc")) {
        /* This explicit hosted library builtin is an ordinary external
               SysV call; the user need not have included a declaration. */
        Type *size = usize(), *result = fe_ptr(fe_basic(TY_VOID,0)),
            *fn = fe_basic(TY_FN,0);
        Var *param = fe_ast_alloc(sizeof(*param)), *callee = fe_ast_alloc(sizeof(*callee));
        *param = (Var){.kind = V_OBJECT, .type = size, .loc = t.loc};
        fn->base = result;
        fn->prototype = true;
        fn->params = param;
        *callee = (Var){
          .kind = V_FUNCTION, .name = "malloc", .type = fn, .loc = t.loc,
          .external = true
        };
        p_expect(p,"(");
        Expr *n = assign_in(p,p_assignment(p),size);
        p_expect(p,")");
        Expr *target = mk(X_VAR,fn,t.loc,NULL,NULL);
        target->var = callee;
        return mk(X_CALL,result,t.loc,target,n);
      }
      /* Plain memchr uses the standalone's native first-match lowering below.
           Keep the hosted library fallback only for the two new GNU spellings. */
      if (!strcmp(s,"memrchr")) {
        Type *v = fe_basic(TY_VOID,0), *cv = fe_basic(TY_VOID,0);
        cv->is_const = true;
        Type *args[] = {fe_ptr(cv), sint(), usize()};
        return library_designator(t,s,fe_ptr(v),args,3,false);
      }
      Expr *memory = memory_builtin(p,t,s);
      if (memory)return memory;
      return overflow_builtin(p,t,s);
    }
    case 'n' :
    if (s[1]=='a'&&s[2]=='n') {
      if (s[3]=='s'&&fe_float_width_suffix(s+4,&width))
      return float_special_builtin(p,t,false,true,width);
      if (fe_float_width_suffix(s+3,&width))
      return float_special_builtin(p,t,true,false,width);
      return NULL;
    }
    return math_builtin_expr(p,t,s);
    case 'o' :
    if (!strcmp(s,"offsetof")) {
      p_expect(p,"(");
      Type *ty = p_typename(p);
      p_expect(p,",");
      uint64_t off = 0;
      Expr *dynamic = NULL;
      for (;;) {
        Tok name = p_next(p);
        for (FieldPath *path=require_member(p,ty,name);path;path=path->next) {
          if (path->f->bit_width)fe_error(name.loc,"offsetof on bit-field");
          off += path->f->offset;
          ty = path->f->type;
        }
        while (p_accept(p,"[")) {
          if (ty->kind!=TY_ARRAY)fe_error(name.loc,"offsetof member is not an array");
          Expr *index = p_value(p_assignment(p));
          p_expect(p,"]");
          ty = ty->base;
          if (!fe_is_integer(index->type))fe_error(index->loc,"offsetof index is not an integer");
          if (p_is_ice(index)||!p->options||!p->options->gnu)off += p_const(p,index)*ty->size;
          else {
            p_pedantic(p,index->loc,"nonconstant array index in offsetof");
            Expr *term = mk(X_MUL,usize(),index->loc,p_convert(index,usize()),integer(index->loc,usize(),ty->size));
            dynamic = dynamic ? mk(X_ADD,usize(),index->loc,dynamic,term) : term;
          }
        }
        if (!p_accept(p,"."))break;
      }
      p_expect(p,")");
      Expr *fixed = integer(t.loc,usize(),off);
      return dynamic ? mk(X_ADD,usize(),t.loc,dynamic,fixed) : fixed;
    }
    if (!strcmp(s,"object_size"))return object_size_builtin(p,t);
    return NULL;
    case 'p' :
    if (!strcmp(s,"printf")) {
      Type *ch = fe_char(p->options&&p->options->plain_char_unsigned);
      ch->is_const = true;
      Type *args[] = {fe_ptr(ch)};
      return library_designator(t,"printf",sint(),args,1,true);
    }
    if (!strcmp(s,"prefetch")) {
      p_expect(p,"(");
      Expr *address = p_value(p_assignment(p));
      if (!ptr(address->type)&&!nullvalue(address))fe_error(address->loc,"prefetch address must be a pointer");
      unsigned rw = 0, locality = 3;
      for (unsigned arg=1;arg<=2&&p_accept(p,",");arg++) {
        Expr *option = p_assignment(p);
        if (!fe_is_integer(option->type)||!p_is_ice(option))
        fe_error(option->loc,"prefetch control argument must be an integer constant");
        uint64_t value = p_const(p,option);
        if (value>(arg==1?1u:3u))fe_error(option->loc,"prefetch control argument is out of range");
        if (arg==1)rw = (unsigned)value;
        else locality = (unsigned)value;
      }
      p_expect(p,")");
      if (ptr(address->type)&&address->type->base->address_space)
      fe_error(t.loc,"prefetch in an x86 named address space is unsupported");
      Type *v = fe_basic(TY_VOID,0);
      Expr *e = mk(X_PREFETCH,v,t.loc,p_convert(address,fe_ptr(v)),NULL);
      e->integer = (rw << 2) | locality;
      return e;
    }
    return bit_intrinsic(p,t,s);
    case 'r' :
    if (!strcmp(s,"rawmemchr")) {
      Type *v = fe_basic(TY_VOID,0), *cv = fe_basic(TY_VOID,0);
      cv->is_const = true;
      Type *args[] = {fe_ptr(cv), sint(), usize()};
      return library_designator(t,s,fe_ptr(v),args,2,false);
    }
    if (!strcmp(s,"return_address"))return address_builtin(p,t,true);
    return NULL;
    case 's' : {
      if (fe_signbit_suffix(s,&width)) {
        p_expect(p,"(");
        Expr *a = p_value(p_assignment(p));
        p_expect(p,")");
        if (width) {
          Type *f = width == 80 ? fe_long_double(p->options) : fe_basic(TY_FLOAT,width);
          if (width==128)f->float_family = 128;
          a = assign_in(p,a,f);
        }
        if (a->type->kind!=TY_FLOAT||!fe_float_shape(a->type).word_bits)
        fe_error(t.loc,"__builtin_signbit requires a supported real floating argument");
        if (constexpr_arithmetic(a))return integer(t.loc,sint(),constant_signbit(a));
        return mk(X_SIGNBIT,sint(),t.loc,a,NULL);
      }
      if (!strcmp(s,"setjmp"))return setjmp_builtin(p,t,false);
      if (!strcmp(s,"strlen"))return memory_builtin(p,t,s);
      if (!strcmp(s,"stdc_first_leading_one"))return bit_intrinsic(p,t,s);
      const FeStringBuiltin *string = fe_string_builtin_suffix(s);
      if (string) {
        bool uns = p->options && p->options->plain_char_unsigned;
        /* strstr takes two const char pointers but returns char *. */
        Type *result = string->pointer_result ? fe_ptr(fe_char(uns)) : sint();
        Type *ch = fe_char(uns);
        ch->is_const = true;
        Type *input = fe_ptr(ch);
        Type *args[] = {input, input, string->bounded ? usize() : NULL};
        return library_designator(t,string->symbol,result,args,string->bounded?3:2,false);
      }
      return overflow_builtin(p,t,s);
    }
    case 't' :
    if (!strcmp(s,"trap"))return unreachable_or_trap_builtin(p,t,true);
    if (!strcmp(s,"types_compatible_p")) {
      p_expect(p,"(");
      Type *l = p_typename(p);
      p_expect(p,",");
      Type *r = p_typename(p);
      p_expect(p,")");
      return integer(t.loc,sint(),fe_builtin_types_compatible(l,r));
    }
    return NULL;
    case 'u' :
    if (!strcmp(s,"unreachable"))return unreachable_or_trap_builtin(p,t,false);
    return overflow_builtin(p,t,s);
    case 'v' :
    if (s[1]!='a'||s[2]!='_')return NULL;
    if (!strcmp(s+3,"start"))return va_builtin(p,t,X_VA_START);
    if (!strcmp(s+3,"copy"))return va_builtin(p,t,X_VA_COPY);
    if (!strcmp(s+3,"end"))return va_builtin(p,t,X_VA_END);
    if (!strcmp(s+3,"arg"))return va_arg_builtin(p,t);
    return NULL;
    default : return NULL;
  }
}
static Expr *gnu_atomic_builtin(Parser *p,Tok t,const char *s) {
  const char *op;
  unsigned width;
  switch (fe_atomic_suffix(s,&op,&width)) {
    case FE_ATOMIC_FORM_N : return atomic_builtin(p,t,op,ATOMIC_GNU_N,width);
    case FE_ATOMIC_FORM_FETCH : return atomic_builtin(p,t,op,ATOMIC_GNU_FETCH,width);
    case FE_ATOMIC_FORM_FETCH_NEW : return atomic_builtin(p,t,op,ATOMIC_GNU_FETCH_NEW,width);
    case FE_ATOMIC_FORM_GENERIC : return gnu_atomic_generic(p,t);
    case FE_ATOMIC_FORM_LOCK_FREE : return gnu_atomic_lock_free(p,t);
    case FE_ATOMIC_FORM_CLEAR : return gnu_atomic_flag(p,t,true);
    case FE_ATOMIC_FORM_TEST_SET : return gnu_atomic_flag(p,t,false);
    default : return NULL;
  }
}
static Expr *sync_atomic_builtin(Parser *p,Tok t,const char *s) {
  unsigned width;
  const FeSyncBuiltin *sync = fe_sync_suffix(s,&width);
  return sync ? gnu_sync_builtin(p,t,sync,width) : NULL;
}
static Expr *builtin(Parser *p,Tok t) {
  if (t.text[1]!='_')return fe_eq(t,"_Generic") ? generic(p,t) : NULL;
  switch (t.text[2]) {
    case 'b' :
    if (!strcmp(t.text,"__branchless_choice"))return branchless_choice_builtin(p,t);
    return strncmp(t.text,"__builtin_",10) ? NULL : gnu_builtin(p,t,t.text+10);
    case 'a' :
    if (!strncmp(t.text,"__atomic_",9))return gnu_atomic_builtin(p,t,t.text+9);
    if (!strncmp(t.text,"__air_atomic_",13))return atomic_builtin(p,t,t.text+13,ATOMIC_C,0);
    return NULL;
    case 's' :
    return strncmp(t.text,"__sync_",7) ? NULL : sync_atomic_builtin(p,t,t.text+7);
    case 'f' :
    if (strcmp(t.text+2,"func__"))return NULL;
    break;
    case 'F' :
    if (strcmp(t.text+2,"FUNCTION__"))return NULL;
    break;
    case 'P' :
    if (strcmp(t.text+2,"PRETTY_FUNCTION__"))return NULL;
    break;
    default : return NULL;
  }
  if (!p->function)fe_error(t.loc,"function name outside function");
  size_t n = strlen(p->function->name)+1;
  Type *ch = fe_char(p->options&&p->options->plain_char_unsigned);
  ch->is_const = true;
  Expr *e = mk(X_STRING,array(ch,n),t.loc,NULL,NULL);
  e->str_bytes = p->function->name;
  e->len = n;
  return e;
}
