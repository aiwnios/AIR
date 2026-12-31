static void csan_integer(CL *c,ExprKind k,Type *x,Type *y,CV a,CV b,SrcLoc at) {
  if (!(c->m->sanitizer&AIR_SAN_UNDEFINED)||!fe_is_integer(x)||!x->bits||x->bits>64||(x->bits<32&&x->rank)||fe_is_bool(x)||!a)return;
  if (y&&(!fe_is_integer(y)||!y->bits||y->bits>64))return;
  bool u = x->uns;
  bool wrap = c->m->sanitizer_wrapv;
  unsigned op = 0;
  switch (k) {
    case X_ADD : if (!u&&!wrap)op = AIR_UB_ADD;
    break;
    case X_SUB : if (!u&&!wrap)op = AIR_UB_SUB;
    break;
    case X_MUL : if (!u&&!wrap)op = AIR_UB_MUL;
    break;
    case X_NEG : if (!u&&!wrap)op = AIR_UB_NEG;
    break;
    case X_DIV : case X_MOD : op = AIR_UB_DIV;
    break;
    case X_SHL : op = AIR_UB_SHL;
    break;
    case X_SHR : op = AIR_UB_SHR;
    break;
    default : break;
  }
  if (op) {
    unsigned flags = (u ? AIR_UB_UNSIGNED : 0) | (wrap ? AIR_UB_WRAP : 0);
    if (y) {
      if (y->uns)flags |= AIR_UB_RIGHT_UNSIGNED;
      flags |= y->bits << 8;
    }
    cir_ubsan_check(c->m,c->f,c->block,op,x->bits,flags,a,b,at);
  }
}
static CV cbinary_values(CL *c,ExprKind k,Type *x,Type *y,CV a,CV b,Type *result,SrcLoc at) {
  if (c->m->sanitizer&AIR_SAN_UNDEFINED)csan_integer(c,k,x,y,a,b,at);
  if ((k==X_ADD||k==X_SUB)&&(cpointer(x)||cpointer(y))) {
    if (cpointer(x)&&cpointer(y)) {
      CV lhs = ccast(c,x,a,c->i64,at), rhs = ccast(c,y,b,c->i64,at);
      CV delta = cbinary(c,X_SUB,c->i64,lhs,rhs,at);
      size_t z = x->base ? x->base->size : 1;
      if (z>1||cvla(x->base))delta = cbinary(c,X_DIV,c->i64,delta,cextent(c,x->base,c->i64,at),at);
      return ccast(c,c->i64,delta,result,at);
    }
    if (!cpointer(x)) {
      CV v = a;
      a = b;
      b = v;
      Type *t = x;
      x = y;
      y = t;
    }
    b = cscale(c,b,y,x->base,at);
    if (k==X_SUB)b = cbinary(c,X_SUB,c->i64,cint(c,c->i64,0,at),b,at);
    return cptroff(c,a,b,at);
  }
  if (k==X_SHL||k==X_SHR)b = ccast(c,y,b,x,at);
  return cbinary(c,k,x,a,b,at);
}
typedef struct {
  CV real, imag;
} CComplexPair;
static CComplexPair ccomplex_parts_at(CL *c,Type *t,CV value,Type *component,SrcLoc l) {
  if (t->kind!=TY_COMPLEX)
  return (CComplexPair){ccast(c,t,value,component,l), 0};
  /* Snapshot both components immediately, with the original load qualifiers.
     The other operand may have effects; do not evaluate either twice. */
  Type source = *t->base;
  source.is_volatile |= t->is_volatile;
  CV real = cload(c,&source,value,l);
  CV addr = cptroff(c,value,cint(c,c->i64,source.size,l),l);
  CV imag = cload(c,&source,addr,l);
  return (CComplexPair){
    ccast(c,&source,real,component,l), ccast(c,&source,imag,component,l)
  };
}
/* A complex scalar compares unequal to zero if either component does.
   Read each component once, including volatile objects. Do not compare
   the address of the CIR's aggregate-shaped representation to zero. */
static CV ccomplex_truth(CL *c,Type *src,CV value,Type *to,SrcLoc at) {
  if (src->is_atomic)fe_error(at,"native atomic complex operation is not implemented");
  Type *component = src->base;
  if (component->bits!=32&&component->bits!=64&&component->bits!=80)
  fe_error(at,"native complex truth component width is not implemented");
  CComplexPair parts = ccomplex_parts_at(c,src,value,component,at);
  CV zero = cfloat(c,component,0,at);
  CV real = cbinary(c,X_NE,component,parts.real,zero,at);
  CV imag = cbinary(c,X_NE,component,parts.imag,zero,at);
  return ccast(c,c->sint,cbinary(c,X_OR,c->sint,real,imag,at),to,at);
}
static CComplexPair ccomplex_parts(CL *c,const Expr *e,Type *component) {
  CV value = cexpr(c,e);
  return ccomplex_parts_at(c,e->type,value,component,e->loc);
}
static void ccomplex_store(CL *c,Type *t,CV p,CComplexPair x,SrcLoc l) {
  Type component = *t->base;
  component.is_volatile |= t->is_volatile;
  cstore(c,&component,p,x.real,l);
  cstore(c,&component,cptroff(c,p,cint(c,c->i64,component.size,l),l),x.imag,l);
}
static CV ccomplex_temporary(CL *c,Type *t,CComplexPair x,SrcLoc l) {
  CV value = ctmp(c,t,l);
  ccomplex_store(c,t,value,x,l);
  return value;
}
static const char *ccomplex_mul_symbol(Type *component,SrcLoc l) {
  switch (component->bits) {
    case 32 : return "__mulsc3";
    case 64 : return "__muldc3";
    case 80 : return "__mulxc3";
    default : fe_error(l,"native complex multiplication component width is not implemented");
  }
}
static CV ccomplex_multiply(CL *c,Type *t,CComplexPair a,CComplexPair b,SrcLoc l) {
  Type *component = t->base;
  const char *symbol = ccomplex_mul_symbol(component,l);
  if (!a.imag||!b.imag) {
    /* C keeps the real operand in the real domain. In particular do not
       compute an artificial (infinity * zero) cross term anywhere. */
    CComplexPair z = a.imag ? a : b;
    CV real = a.imag ? b.real : a.real;
    CComplexPair prod = {
      cbinary(c,X_MUL,component,z.real,real,l), cbinary(c,X_MUL,component,z.imag,real,l)
    };
    return ccomplex_temporary(c,t,prod,l);
  }
  /* Use the target's compiler-runtime ABI, including NaN/Inf recovery
     rather than the incomplete four-multiply formula alone. No external
     frontend compiles these operands. The hosted link supplies libgcc. */
  CirCall *call = cir_call_uniform_args((CV[]){a.real,a.imag,b.real,b.imag},cir_type(component),4);
  return ci(c,(CirInst){.op=CIR_CALL,.type=cir_type(t),.loc=l,
    .sym=symbol,.call=call});
}
static CV cposit_call(CL *c,const char *symbol,Type *result,CV *args,
                      Type **types,unsigned n,SrcLoc at) {
  CirCall *call = cir_call_alloc(n,0,true);
  for (unsigned i=0;i<n;i++) {
    call->args[i] = args[i];
    call->arg_types[i] = cir_type(types[i]);
  }
  cir_add_visibility(c->m,(CirVisibility){symbol,FE_VIS_HIDDEN,false},at);
  return ci(c,(CirInst){.op=CIR_CALL,.type=cir_type(result),.loc=at,.sym=symbol,.call=call});
}
static CV cposit_truth(CL *c,Type *s,CV v,SrcLoc at) {
  CV zero = cint(c,s,0,at), nar = cint(c,s,UINT64_C(1)<<(s->bits-1),at);
  CV nonzero = cbinary(c,X_NE,c->sint,v,zero,at);
  CV not_nar = cbinary(c,X_NE,c->sint,v,nar,at);
  return cbinary(c,X_AND,c->sint,nonzero,not_nar,at);
}
/* Keep the wide helper's exact conversion, then clip to the actual
 * destination range before narrowing. Blend using a full-width 0/-1 mask
 * so the extra bounds do not introduce new control-flow edges. */
static CV cposit_bound_int(CL *c,Type *wide,CV v,uint64_t limit,
                           ExprKind cmp,SrcLoc at) {
  CV bound = cint(c,wide,limit,at);
  CV outside = cbinary(c,cmp,c->sint,v,bound,at);
  CV bit = ccast(c,c->sint,outside,wide,at);
  CV mask = cbinary(c,X_SUB,wide,cint(c,wide,0,at),bit,at);
  CV delta = cbinary(c,X_XOR,wide,v,bound,at);
  return cbinary(c,X_XOR,wide,v,cbinary(c,X_AND,wide,delta,mask,at),at);
}
#define CPOSIT_SYM(op)  (s->bits==32?C23_POSIT_RT_SYMBOL(32,op):C23_POSIT_RT_SYMBOL(64,op))
#define CPOSIT_TSYM(op) (t->bits==32?C23_POSIT_RT_SYMBOL(32,op):C23_POSIT_RT_SYMBOL(64,op))
static CV cposit_cast(CL *c,Type *s,CV v,Type *t,SrcLoc at) {
  if (s==t)return v;
  if (s->kind==TY_POSIT&&t->kind==TY_POSIT&&s->bits==t->bits)return v;
  if (s->kind==TY_POSIT&&fe_is_bool(t))return cposit_truth(c,s,v,at);
  if (s->kind==TY_POSIT&&t->kind==TY_POSIT) {
    const char *symbol = t->bits == 32 ? C23_POSIT_RT_SYMBOL(32,from_posit64)
    : C23_POSIT_RT_SYMBOL(64,from_posit32);
    return cposit_call(c,symbol,t,&v,&s,1,at);
  }
  if (s->kind==TY_POSIT) {
    if (fe_is_integer(t)) {
      bool uns = t->uns || fe_is_bool(t);
      Type *wide = uns ? c->u64 : c->i64;
      const char *symbol = uns ? CPOSIT_SYM(to_u64) : CPOSIT_SYM(to_i64);
      CV w = cposit_call(c,symbol,wide,&v,&s,1,at);
      if (t->bits&&t->bits<64) {
        uint64_t span = UINT64_C(1) << (t->bits-!uns);
        w = cposit_bound_int(c,wide,w,span-1,X_GT,at);
        if (!uns)w = cposit_bound_int(c,wide,w,0-span,X_LT,at);
      }
      return ccast(c,wide,w,t,at);
    }
    if (t->kind==TY_FLOAT) {
      /* x87 long double represents all Posit significand bits. */
      if (t->bits==80)return cposit_call(c,CPOSIT_SYM(to_ld),t,&v,&s,1,at);
#if AIR_POSIT_EXACT_F32
      if (s->bits==64&&t->bits==32)
      return cposit_call(c,CPOSIT_SYM(to_f32),t,&v,&s,1,at);
#endif
      /* A P32 is exact in binary64, but a P64 is not: to_f64 would round
         before the target rounds again to F32 or F80. Long double holds
         every posit exactly, so round once from it in that case. */
      if (s->bits==64&&t->bits!=64) {
        Type *ld = fe_basic(TY_FLOAT,80);
        const char *symbol = CPOSIT_SYM(to_ld);
        return ccast(c,ld,cposit_call(c,symbol,ld,&v,&s,1,at),t,at);
      }
      Type *d = fe_basic(TY_FLOAT,64);
      const char *symbol = CPOSIT_SYM(to_f64);
      return ccast(c,d,cposit_call(c,symbol,d,&v,&s,1,at),t,at);
    }
  }
  if (t->kind==TY_POSIT) {
    if (fe_is_integer(s)) {
      bool uns = s->uns || fe_is_bool(s);
      Type *wide = uns ? c->u64 : c->i64;
      CV w = ccast(c,s,v,wide,at);
      const char *symbol = uns ? CPOSIT_TSYM(from_u64) : CPOSIT_TSYM(from_i64);
      return cposit_call(c,symbol,t,&w,&wide,1,at);
    }
    if (s->kind==TY_FLOAT) {
      /* F32/F64 widen to binary64 exactly; a long double must not be
         narrowed to binary64 before the one posit rounding. */
      if (s->bits>64) {
        const char *symbol = CPOSIT_TSYM(from_ld);
        return cposit_call(c,symbol,t,&v,&s,1,at);
      }
      Type *d = fe_basic(TY_FLOAT,64);
      CV w = ccast(c,s,v,d,at);
      const char *symbol = CPOSIT_TSYM(from_f64);
      return cposit_call(c,symbol,t,&w,&d,1,at);
    }
  }
  fe_error(at,"internal: invalid posit cast");
  return 0;
}
#undef CPOSIT_SYM
#undef CPOSIT_TSYM
static CV cposit_arithmetic(CL *c,Type *t,ExprKind op,CV a,CV b,SrcLoc at) {
  static const char *const symbols[2][4] = {
    {
      C23_POSIT_RT_SYMBOL(32,add), C23_POSIT_RT_SYMBOL(32,sub),
      C23_POSIT_RT_SYMBOL(32,mul), C23_POSIT_RT_SYMBOL(32,div)
    },
    {
      C23_POSIT_RT_SYMBOL(64,add), C23_POSIT_RT_SYMBOL(64,sub),
      C23_POSIT_RT_SYMBOL(64,mul), C23_POSIT_RT_SYMBOL(64,div)
    }
  };
  if (t->kind!=TY_POSIT||(t->bits!=32&&t->bits!=64)||(op!=X_ADD&&op!=X_SUB&&op!=X_MUL&&op!=X_DIV))
  fe_error(at,"internal: invalid typed posit arithmetic");
  const char *symbol = symbols[t->bits == 64][op == X_ADD ? 0 : op == X_SUB
      ? 1 : op == X_MUL ? 2 : 3];
  CirType word = cir_type(t);
  CirCall *call = cir_call_uniform_args((CV[]){a,b},word,2);
  /* A hidden undefined reference must bind in the final link, never
     through ELF interposition or the public air_posit* API. */
  cir_add_visibility(c->m,(CirVisibility){symbol,FE_VIS_HIDDEN,false},at);
  return ci(c,(CirInst){.op=CIR_CALL,.type=word,.loc=at,.sym=symbol,.call=call});
}
static CV ccomplex_compare(CL *c,const Expr *e) {
  Type *x = e->a->type, *y = e->b->type;
  Type *component = fe_usual(x->kind==TY_COMPLEX?x->base:x,y->kind==TY_COMPLEX?y->base:y);
  if (component->bits!=32&&component->bits!=64&&component->bits!=80)
  fe_error(e->loc,"native complex comparison component width is not implemented");
  CComplexPair a = ccomplex_parts(c,e->a,component), b = ccomplex_parts(c,e->b,component);
  if (!a.imag)a.imag = cfloat(c,component,0,e->loc);
  if (!b.imag)b.imag = cfloat(c,component,0,e->loc);
  CV real = cbinary(c,e->kind,component,a.real,b.real,e->loc);
  CV imag = cbinary(c,e->kind,component,a.imag,b.imag,e->loc);
  /* Scalar comparisons, not bitwise representation compares: both zeros
     compare equal and either NaN makes the complete comparison unequal. */
  return cbinary(c,e->kind==X_EQ?X_AND:X_OR,c->sint,real,imag,e->loc);
}
