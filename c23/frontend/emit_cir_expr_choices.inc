/* A direct call with ordinary scalar arguments cannot publish labels or
   assembler fragments in its enclosing function. A short-circuited call
   of this form need not produce even an unreachable symbol relocation. */
static bool cplain_call(const Expr *e) {
  while (e->kind==X_NOT||(e->kind==X_CAST&&!e->of_type&&fe_is_integer(e->type)))
  e = e->a;
  if (e->kind!=X_CALL)return false;
  const Expr *fn = e->a;
  if (fn->kind==X_CAST||fn->kind==X_ADDR)fn = fn->a;
  if (fn->kind!=X_VAR||fn->var->kind!=V_FUNCTION)return false;
  for (const Expr *a=e->b;a;a=a->next) {
    const Expr *v = a;
    /* Prototype conversions wrap even a plain source variable. A VM cast
       can contain evaluated bounds and is not one of these wrappers. */
    while (v->kind==X_CAST&&!v->of_type&&!p_is_vm(v->type))v = v->a;
    if (v->kind!=X_INT&&v->kind!=X_VAR&&v->kind!=X_FLOAT)return false;
  }
  return true;
}
/* A constant conditional is often used as a portability switch (e.g.
 * selecting an endian helper). Its live value needs no cross-block slot.
 * Only omit expression trees with no possible incoming label, assembly
 * fragment or variably-modified type. The parser already converted both
 * operands to the common result type before reaching this point. */
static bool cplain_dead_arm(const Expr *e,unsigned depth) {
  if (!e||!depth)return false;
  switch (e->kind) {
    case X_INT : case X_FLOAT : case X_VAR : return true;
    case X_CAST : return !e->of_type && !p_is_vm(e->type) && cplain_dead_arm(e->a,depth-1);
    case X_ADDR : return e->a->kind == X_VAR;
    case X_CALL :
    if (!cplain_dead_arm(e->a,depth-1))return false;
    for (const Expr *a=e->b;a;a=a->next)if (!cplain_dead_arm(a,depth-1))return false;
    return true;
    default : return false;
  }
}

/* Folding a vector conditional must not remove an entry label, emit an
 * assembler fragment at another address, or skip evaluation of a VM type.
 * Bound the walk: an opaque or large ignored expression follows normal CFG
 * emission. Children are visited by kind rather than reading union members. */
static bool cvec_int_literal(const Expr *e) {
  for (unsigned depth=0; e && depth<8; ++depth, e=e->a) {
    if (!fe_is_integer(e->type) || e->type->bits>64 || e->type->is_volatile ||
        e->type->is_atomic) return false;
    if (e->kind==X_INT) return true;
    if (e->kind!=X_CAST || fe_expr_of_type(e)) return false;
  }
  return false;
}
static int cvec_literal_truth(const Expr *e) {
  if (!e || !fe_is_integer(e->type) || e->type->bits>64) return -1;
  if (!cvec_int_literal(e) &&
      !(e->kind>=X_LT && e->kind<=X_NE && cvec_int_literal(e->a) && cvec_int_literal(e->b)))
    return -1;
  return p_const(NULL,(Expr *)e)!=0;
}

static bool cvec_ordinary_arm_walk(const Expr *e,unsigned *budget,CInlinePlan *plan) {
  if (!e || !*budget || !e->type || p_is_vm(e->type) ||
      fe_expr_of_type(e) || e->has_range_init) return false;
  --*budget;
  switch(e->kind) {
  case X_INT: case X_FLOAT: case X_VAR: case X_STRING: return true;
  case X_CAST: case X_ADDR: case X_DEREF: case X_FIELD:
  case X_NOT: case X_BNOT: case X_NEG: case X_VECTOR_SPLAT: case X_VECTOR_LOAD:
    return cvec_ordinary_arm_walk(e->a,budget,plan);
  case X_ADD: case X_SUB: case X_MUL: case X_DIV: case X_MOD: case X_INDEX:
  case X_SHL: case X_SHR: case X_AND: case X_XOR: case X_OR: case X_LT:
  case X_LE: case X_GT: case X_GE: case X_EQ: case X_NE: case X_LAND: case X_LOR:
    return cvec_ordinary_arm_walk(e->a,budget,plan) && cvec_ordinary_arm_walk(e->b,budget,plan);
  case X_VECTOR_LANE:
    return cvec_ordinary_arm_walk(e->a,budget,plan) && (!e->b || cvec_ordinary_arm_walk(e->b,budget,plan));
  case X_COND:
    return cvec_ordinary_arm_walk(e->a,budget,plan) && cvec_ordinary_arm_walk(e->b,budget,plan)
        && cvec_ordinary_arm_walk(e->c,budget,plan);
  case X_CALL: case X_INIT_LIST:
    if (e->kind==X_CALL) {
      if (cinline_plan(e,plan) || !cvec_ordinary_arm_walk(e->a,budget,plan))return false;
    }
    for (const Expr *a=e->kind==X_CALL?e->b:e->a; a; a=a->next)
      if (!cvec_ordinary_arm_walk(a,budget,plan))return false;
    return true;
  default: return false;
  }
}

/* The plan must not enlarge either recursive cexpr or the recursive walk. */
static __attribute__((noinline)) bool cvec_ordinary_arm(const Expr *e) {
  unsigned budget=256;
  CInlinePlan plan;
  return cvec_ordinary_arm_walk(e,&budget,&plan);
}
/* The same predicate drives AST liveness and emission. When it succeeds
   no part of the call expression is placed in the enclosing function. */
static bool cshort_plain(const Expr *e) {
  return (e->kind==X_LAND||e->kind==X_LOR) && cplain_call(e->b) &&
  cstatic_truth(e->a) == (e->kind == X_LOR);
}
/* A condition can route its result straight to a successor. Only operands
   used as C values need the merge slot in cexpr. Keep the leaf truth
   conversion, e.g. for pointers, signed zero, and unordered floats. */
static void ccondition(CL *c,const Expr *e,CB yes,CB no,SrcLoc at) {
  if (e->source_truth) {
    ctest_known(c,e,cexpr(c,e),yes,no,at);
    return;
  }
  switch (e->kind) {
    case X_LAND : case X_LOR : {
      bool either = e->kind == X_LOR;
      if (cshort_plain(e)) {
        (void)cexpr(c,e->a); /* Keep effects of the always-evaluated operand. */
        cjump(c,either?yes:no,at);
        return;
      }
      CB rhs = cblock(c);
      ccondition(c,e->a,either?yes:rhs,either?rhs:no,at);
      cplace(c,rhs,e->b->loc);
      ccondition(c,e->b,yes,no,at);
      return;
    }
    case X_NOT : ccondition(c,e->a,no,yes,at);
    return;
    case X_COMMA : (void)cexpr(c,e->a);
    ccondition(c,e->b,yes,no,at);
    return;
    case X_COND : {
      /* Consume the ternary as control flow instead of materializing its
       value: each arm is tested only on its own path.  The GNU ?: form keeps
       the generic path because its true arm refers to the evaluated a. */
      if (e->integer) {
        ctest_known(c,e,cexpr(c,e),yes,no,at);
        return;
      }
      CB mid = cblock(c), other = cblock(c);
      ccondition(c,e->a,mid,other,at);
      cplace(c,mid,at);
      ccondition(c,e->b,yes,no,at);
      cplace(c,other,at);
      ccondition(c,e->c,yes,no,at);
      return;
    }
    default : ctest_known(c,e,cexpr(c,e),yes,no,at);
    return;
  }
}
/* Only admit a statement/control expression with no previously computed
   temporary that a second return could otherwise need to resurrect. */
static const Expr *csetjmp_casts(const Expr *e) {
  while (e&&e->kind==X_CAST&&!e->of_type&&fe_is_integer(e->type))e = e->a;
  return e && e->kind == X_GNU_SETJMP ? e : NULL;
}
static void cstatement_condition(CL *c,const Expr *e,CB yes,CB no,SrcLoc at) {
  const Expr *prior = c->allowed_setjmp, *root = e;
  while (root->kind==X_NOT)root = root->a;
  c->allowed_setjmp = csetjmp_casts(root);
  if (!c->allowed_setjmp&&root->kind>=X_LT&&root->kind<=X_NE) {
    if (fe_is_integer(root->b->type)&&p_is_ice(root->b))c->allowed_setjmp =
        csetjmp_casts(root->a);
    if (!c->allowed_setjmp&&fe_is_integer(root->a->type)&&p_is_ice(root->a))
    c->allowed_setjmp = csetjmp_casts(root->b);
  }
  ccondition(c,e,yes,no,at);
  c->allowed_setjmp = prior;
}
static CV cstatement_value(CL *c,const Expr *e) {
  const Expr *prior = c->allowed_setjmp;
  c->allowed_setjmp = csetjmp_casts(e);
  CV value = cexpr(c,e);
  c->allowed_setjmp = prior;
  return value;
}
static void ceval_extent_operand(CL *c,const Expr *e) {
  if (!e)return;
  /* Retain effects such as sizeof *p++ without reading array contents. */
  if (p_expr_is_lvalue(e))(void)caddr(c,e);
  else(void)cexpr(c,e);
}
/* Contract only a direct typed floating expression. Never chase assignments,
   casts or calls, or change the evaluation of observable accesses. */
static const Expr *cfma_unwrap(const Expr *e) {
  while (e->kind==X_CAST&&e->fp_implicit_cast)e = e->a;
  return e;
}
static bool cfma_auto_object(const Var *v) {
  return v->kind == V_OBJECT && v->local && !v->external && !v->block_static
      && !v->tls &&
  !fe_var_register_name(v) && !v->type->is_volatile && !v->type->is_atomic;
}
static bool cfma_leaf(const CL *c,const Expr *e,unsigned width) {
  e = cfma_unwrap(e);
  const Type *t = e->type;
  if (t->kind!=TY_FLOAT||t->bits!=width||t->is_volatile||t->is_atomic||t->address_space)
  return false;
  if (e->kind==X_FLOAT)return true;
  if (e->kind==X_VAR)return cfma_auto_object(e->var);
  /* The nontrapping source tier also permits plain pointer subscripts.
     Accept only an automatic pointer and automatic integer index or literal;
     no calls, casts, volatile/atomic loads, or index side effects. */
  if (c->m->fp_contract_vector&&!c->f->ms_abi&&e->kind==X_INDEX&&!e->register_compound&&
     e->a&&e->a->type->kind==TY_PTR&&!e->a->type->address_space&&e->b&&
     fe_is_integer(e->b->type)&&(e->b->kind==X_INT||
       (e->b->kind==X_VAR&&cfma_auto_object(e->b->var)))) {
    if (e->a->kind==X_VAR&&cfma_auto_object(e->a->var))return true;
    const Expr *array = e->a->kind == X_CAST ? e->a->a : NULL;
    if (array&&array->kind==X_VAR&&array->type->kind==TY_ARRAY&&
       !array->type->incomplete&&!fe_vla_dimension(array->type)&&
       array->var->kind==V_OBJECT&&!array->var->tls&&!fe_var_register_name(array->var)&&
       !array->type->is_volatile&&!array->type->is_atomic&&!array->type->address_space&&
       fe_types_compatible(array->type->base,e->a->type->base,true))return true;
  }
  /* Preserve scalar contraction when SLP is declined. Still require a
     bounded direct automatic array: no indirect, variable index or VLA. */
  if (!c->m->fp_contract_private_array||e->kind!=X_INDEX||e->register_compound||
     !e->b||e->b->kind!=X_INT||!e->a||e->a->kind!=X_CAST)return false;
  const Expr *array = e->a->a;
  if (!array||array->kind!=X_VAR||array->type->kind!=TY_ARRAY||
     !cfma_auto_object(array->var)||array->type->incomplete||
     fe_vla_dimension(array->type)||e->b->integer>=array->type->count)
  return false;
  const Type *el = array->type->base;
  return el->kind == TY_FLOAT && el->bits == width && !el->is_volatile
      && !el->is_atomic && !el->address_space;
}
static CV cfma_emit(CL *c,Type *t,CV a,CV b,CV z,SrcLoc loc) {
  CirType fp = cir_type(t);
  CirCall *call = cir_call_uniform_args((CV[]){a,b,z},fp,3);
  call->native_ieee_fma = true;
  call->contracted_expression = true;
  return ci(c,(CirInst){.op=CIR_CALL,.type=fp,.loc=loc,
                       .sym=t->bits==32?"fmaf":"fma",.call=call});
}
static CV ccontract_fma(CL *c,const Expr *e) {
  if (c->inline_active||
     !(c->m->fp_contract_risc||(c->m->fp_contract&&(c->fn->x64_isa&FE_X64_FMA))))return 0;
  if (e->kind!=X_ADD&&e->kind!=X_SUB)return 0;
  Type *t = e->type;
  if (t->kind!=TY_FLOAT||(t->bits!=32&&t->bits!=64))return 0;
  const Expr *mul = cfma_unwrap(e->a), *add = cfma_unwrap(e->b);
  bool reverse = c->m->fp_contract_vector && !c->f->ms_abi && e->kind == X_ADD
      && mul->kind != X_MUL && add->kind == X_MUL;
  if (reverse) {
    const Expr *tmp = mul;
    mul = add;
    add = tmp;
  }
  if (mul->kind!=X_MUL||mul->type->kind!=TY_FLOAT||mul->type->bits!=t->bits||
     !cfma_leaf(c,mul->a,t->bits)||!cfma_leaf(c,mul->b,t->bits))return 0;
  bool negate = e->kind == X_SUB;
  if (add->kind==X_NEG) {
    if (add->type->kind!=TY_FLOAT||add->type->bits!=t->bits)return 0;
    negate = !negate;
    add = add->a;
  }
  if (!cfma_leaf(c,add,t->bits))return 0;
  CV z = reverse ? cexpr(c,add) : 0;
  CV left = cexpr(c,mul->a);
  CV right = cexpr(c,mul->b);
  if (!reverse)z = cexpr(c,add);
  if (negate)z = cv(c,CIR_NEG,t,z,0,e->loc);
  return cfma_emit(c,t,left,right,z,e->loc);
}
/* Both compared operands have already been evaluated on every path.  Reuse
   their values only when the chosen arms are precisely the same ordinary
   integer reads, with no possible side effects, conversions or address
   changes. This is not a general eager conditional or speculative load. */
static bool cminmax_same(const Expr *a,const Expr *b,unsigned depth) {
  if (!a||!b||!depth||a->kind!=b->kind||a->register_compound||b->register_compound||
     a->type->is_volatile||b->type->is_volatile||a->type->is_atomic||b->type->is_atomic||
     a->type->address_space||b->type->address_space||
     !fe_types_compatible(a->type,b->type,true))return false;
  switch (a->kind) {
    case X_INT : return fe_is_integer(a->type) && a->type->bits <= 64
        && a->integer == b->integer;
    case X_VAR : return a->var == b->var && cfma_auto_object(a->var) &&
    !fe_var_link_alias(a->var) && !fe_var_asm_name(a->var);
    case X_INDEX : return a->a->type->kind == TY_PTR &&
    !a->a->type->base->is_volatile && !a->a->type->base->is_atomic &&
    fe_is_integer(a->b->type) &&
    cminmax_same(a->a,b->a,depth-1) && cminmax_same(a->b,b->b,depth-1);
    case X_CAST : return !a->of_type && !b->of_type &&
    fe_types_compatible(a->type,a->a->type,true) &&
    fe_types_compatible(b->type,b->a->type,true) && cminmax_same(a->a,b->a,depth-1);
    default : return false;
  }
}
/* Only reconsider local scalars when a small inlined helper exposes a
   complementary min/max pair. This is a profitability witness, not a
   cross-statement equivalence proof; each ternary independently proves its
   own values and effects. Do not normalize unrelated scalar conditionals. */
static const Var *cminmax_local_var(const Expr *e) {
  /* The pairing test is only profitability. Identity casts on arms need
     not have identical AST shape (the actual ternary's safety test below
     is independent and stricter). */
  for (unsigned budget=4;e&&budget--;) {
    if (e->kind==X_VAR)return e->var;
    if (e->kind!=X_CAST||!fe_types_compatible(e->type,e->a->type,true))break;
    e = e->a;
  }
  return NULL;
}
static bool cminmax_local_pair(const CL *c,const Expr *e) {
  if (!c->inline_active)return false;
  const Expr *cond = e->a;
  const Var *t = cminmax_local_var(e->b), *f = cminmax_local_var(e->c);
  if (!t||!f||t==f)return false;
  unsigned budget = 16;
  for (const Var *v=c->inline_active->fn->locals;v&&budget--;v=v->next) {
    if (v->kind!=V_OBJECT||!v->initializer)continue;
    const Expr *other = v->initializer;
    while (other->kind==X_CAST&&!other->of_type&&
          fe_types_compatible(other->type,other->a->type,true))other = other->a;
    if (other->kind!=X_COND||other==e||other->a->kind!=cond->kind||
       !cminmax_same(other->a->a,cond->a,5)||!cminmax_same(other->a->b,cond->b,5))continue;
    if (cminmax_local_var(other->b)==f&&cminmax_local_var(other->c)==t)return true;
  }
  return false;
}
static CV cminmax_select(CL *c,const Expr *e) {
  const Expr *cond = e->a;
  Type *t = e->type;
  if (t->kind!=TY_INT||t->bits!=32||t->size!=4||cond->source_truth||
     (cond->kind!=X_LT&&cond->kind!=X_LE&&cond->kind!=X_GT&&cond->kind!=X_GE)||
     !fe_types_compatible(t,cond->a->type,true)||!fe_types_compatible(t,cond->b->type,true))return 0;
  /* The measured benefit is an indexed map.  Do not force scalar local
     min/max branchless (e.g. PNG Paeth predictor recurrences). */
  const Expr *lhs = cond->a, *rhs = cond->b;
  while (lhs->kind==X_CAST&&!lhs->of_type&&fe_types_compatible(lhs->type,lhs->a->type,true))lhs =
      lhs->a;
  while (rhs->kind==X_CAST&&!rhs->of_type&&fe_types_compatible(rhs->type,rhs->a->type,true))rhs =
      rhs->a;
  if (lhs->kind==X_INDEX||rhs->kind==X_INDEX) {
    if (!c->m->minmax_select||c->cont==CNO||c->inline_active||
       (lhs->kind!=X_INDEX&&lhs->kind!=X_INT)||(rhs->kind!=X_INDEX&&rhs->kind!=X_INT))return 0;
  } else {
    /* Separately measured: local scalar min/max, never an arbitrary eager
       arm. Keep this off unless explicitly requested. */
    if (!c->m->minmax_local_select||lhs->kind!=X_VAR||rhs->kind!=X_VAR||
       !cminmax_local_pair(c,e))return 0;
  }
  bool forward = cminmax_same(cond->a,e->b,5) && cminmax_same(cond->b,e->c,5);
  if (!forward&&!(cminmax_same(cond->b,e->b,5)&&cminmax_same(cond->a,e->c,5)))return 0;
  CV a = cexpr(c,cond->a), b = cexpr(c,cond->b);
  CV compare = cbinary(c,cond->kind,t,a,b,e->loc);
  return ci(c,(CirInst){.op=CIR_SELECT,.subop=CIR_SELECT_COSTED,.type=cir_type(t),.a=forward?a:b,.b=forward?b:a,.yes=compare,.loc=e->loc});
}
/* Joining the selected record bytes, rather than a private address, keeps
   the inliner escape test intact. Limit this to small fixed ordinary local
   records in private inline-hinted value helpers; no extra evaluation of
   a dead expression, volatile field, or special-ABI object. */
static bool csmall_record_cond(const CL *c,Type *t,const Expr *e) {
  if (!c->m->record_select_inline||!e||e->kind!=X_COND||e->integer||!c->fn||!c->f||
     !c->fn->internal||!c->fn->inline_hint||c->inline_active||c->fn_escape_barrier||c->regions||c->active||
     c->f->ms_abi||c->f->variadic||c->f->preserve_none||c->f->has_musttail||
     t->kind!=TY_STRUCT||!t->size||t->size>16||t->align>8||
     c->f->result.kind!=CIR_AGG||c->f->result.size!=t->size||c->f->result.flags||
     (c->f->result.abi!=AIR_ABI_INTEGER&&c->f->result.abi!=(AIR_ABI_INTEGER|(AIR_ABI_INTEGER<<2)))||
     !fe_types_identical(t,c->fn->type->base)||
     !e->b||!e->c||e->b->kind!=X_VAR||e->c->kind!=X_VAR)return false;
  const Var *x = e->b->var, *y = e->c->var;
  if (!x||!y||!x->local||!y->local||x->kind!=V_OBJECT||y->kind!=V_OBJECT||
     x->cir_addr_taken||y->cir_addr_taken||x->tls||y->tls||
     fe_var_capture_slot(x)||fe_var_capture_slot(y)||fe_var_register_name(x)||fe_var_register_name(y)||
     x->type->is_volatile||y->type->is_volatile||x->type->is_atomic||y->type->is_atomic||
     x->type->address_space||y->type->address_space||
     t->is_volatile||t->is_atomic||t->address_space||t->incomplete||t->transparent_union||
     (fe_tag_attrs(t)&&fe_tag_attrs(t)->packed))return false;
  unsigned nf = 0;
  for (const Field *f=t->fields;f;f=f->next) {
    const Type *ft = f->type;
    if (++nf>4||!f->name||f->pending.bit||f->pending.packed||f->bit_width||f->bit_offset||
       !ft||ft->kind!=TY_INT||ft->bits!=ft->size*8u||
       (ft->size!=1&&ft->size!=2&&ft->size!=4&&ft->size!=8)||
       ft->is_volatile||ft->is_atomic||ft->address_space)return false;
  }
  return nf != 0;
}
/* Representation-only NaN test for a value already evaluated. Avoid
   touching floating flags when the target's quiet ordered predicates
   promise not to signal even on sNaN (GCC RV64). */
static CV cquiet_nan_bits(CL *c,Type *type,CV value,SrcLoc at) {
  Type scalar = *type;
  scalar.is_volatile = scalar.is_atomic = false;
  FeFloatShape shape = fe_float_shape(&scalar);
  CV p = ctmp(c,&scalar,at);
  cstore(c,&scalar,p,value,at);
  Type *word = shape.word_bits == 16 ? fe_integer(16,true,2) :
  shape.word_bits == 32 ? fe_integer(32,true,3) : c->u64;
  CV addr = shape.offset ? cptroff(c,p,cint(c,c->i64,shape.offset,at),at) : p;
  CV raw = cload(c,word,addr,at), emask = cint(c,word,shape.exponent,at);
  CV exponent = cbinary(c,X_AND,word,raw,emask,at);
  CV frac = cint(c,c->sint,0,at);
  if (shape.fraction) {
    CV bits = cbinary(c,X_AND,word,raw,cint(c,word,shape.fraction,at),at);
    frac = cbinary(c,X_NE,word,bits,cint(c,word,0,at),at);
  }
  if (shape.low_fraction) {
    CV bits = cload(c,c->u64,p,at);
    if (shape.low_fraction!=UINT64_MAX)
    bits = cbinary(c,X_AND,c->u64,bits,cint(c,c->u64,shape.low_fraction,at),at);
    frac = cbinary(c,X_OR,c->sint,frac,cbinary(c,X_NE,c->u64,bits,cint(c,c->u64,0,at),at),at);
  }
  return cbinary(c,X_AND,c->sint,cequal(c,word,exponent,emask,at),frac,at);
}
