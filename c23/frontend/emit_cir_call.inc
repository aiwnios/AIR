static CV calloca(CL *c,const Expr *n,SrcLoc at) {
  c->f->has_alloca = true;
  CV bytes = ccast(c,n->type,cexpr(c,n),c->u64,at);
  return ci(c,(CirInst){.op=CIR_ALLOCA,.type=cir_type(c->ptr),.a=bytes,.loc=at});
}
/* SysV packs complex float in one SSE lane, complex double in two,
   and complex x87 in memory on input and ST0/ST1 on output. */
static bool complex_abi_supported(Type *t,Type *fn) {
  if (t->kind!=TY_COMPLEX)return true;
  if (fn->ms_abi||!fn->prototype||fn->vararg)return false;
  Type *base = t->base;
  return (base->bits==32&&base->size==4)
      || (base->bits == 64 && base->size == 8) ||
  (base->bits == 80 && base->size == 16);
}
static bool contains_vector128(const Type *t) {
  if (t->kind==TY_VECTOR)return true;
  if (t->kind==TY_ARRAY)return contains_vector128(t->base);
  if (t->kind==TY_STRUCT||t->kind==TY_UNION)
  for (const Field *f=t->fields;f;f=f->next)
  if (contains_vector128(f->type))return true;
  return false;
}
/* A vector passed in registers is an ABI edge, unlike a local temporary or
 * a pointer. Refuse mismatched baseline/AVX/AVX512 call boundaries instead
 * of silently passing in YMM/ZMM where GCC would use a stack argument. */
static unsigned fn_vector_features(unsigned base,const FeAttrs *a) {
  return a ? (base&~a->vector_off) | a->vector_on : base;
}
static void check_vector_width(const Type *t,unsigned features,SrcLoc at) {
  if (t->kind==TY_ARRAY) {
    check_vector_width(t->base,features,at);
    return;
  }
  if (t->kind==TY_STRUCT||t->kind==TY_UNION) {
    for (const Field *f=t->fields;f;f=f->next)check_vector_width(f->type,features,at);
    return;
  }
  if (t->kind!=TY_VECTOR)return;
  if ((t->size==64&&!(features&(1u<<FE_XF_AVX512F)))||
     (t->size==32&&!(features&(1u<<FE_XF_AVX))))
  fe_error(at,"wide vector ABI requires %s on both sides of the call",t->size==64?"AVX512F":"AVX");
}
static void check_vector_abi(const Type *t,const Type *fn,bool result,bool llvm,SrcLoc at) {
  if (!contains_vector128(t))return;
  if (!fn->prototype)fe_error(at,"native vectors require a fixed prototype");
  if (!fn->ms_abi)return;
  /* Raw vectors are indirect parameters under the default MS convention;
     this is not __vectorcall. GCC and Clang disagree on wide direct results
     for the Linux ms_abi attribute. Do not silently choose an incompatible
     shape. Packed aggregates and variadic MS calls need separate contracts. */
  if (llvm||fn->vararg||t->kind!=TY_VECTOR||
     (t->size!=16&&t->size!=32&&t->size!=64))
  fe_error(at,"native ms_abi vector edges require fixed raw-vector parameters");
  if (result&&t->size!=16)
  fe_error(at,"wide ms_abi vector return ABI differs between GCC and Clang");
}
/* A same-TU no-op can be called with the addresses of linker symbols
   which only exist when its configured body uses them. Do not treat
   interposable definitions or parameter-bound evaluation as no-ops. */
static bool cempty_call(CL *c,const Var *v,Type *ft,const Expr *args) {
  const FeAttrs *va = fe_var_attrs(v);
  if (!v->body||v->inline_only||fe_var_link_alias(v)||cnoipa(v)||
     (!v->internal&&!c->m->kernel_image)||
     (va&&(va->weak||va->alias||va->returns_twice))||
     !ft->prototype||ft->vararg||ft->base->kind!=TY_VOID||
     !fe_types_compatible(ft,v->type,true))return false;
  if (v->body->kind!=S_BLOCK||v->body->body||v->body->next)return false;
  for (Var *p=v->type->params;p;p=p->next)
  if (!cinline_scalar(p->type)||p->type->is_volatile||p->type->is_atomic||
       p_is_vm(fe_var_declared_param_type(p)))return false;
  /* Admit only literals and simple address expressions. Any other input
     (including calls, volatile reads or VLA casts) keeps the whole call. */
  for (const Expr *arg=args;arg;arg=arg->next) {
    const Expr *a = arg;
    while (a->kind==X_CAST&&(a->type->kind==TY_PTR||fe_is_integer(a->type))&&
          (!a->of_type||!p_is_vm(a->of_type)))a = a->a;
    if (a->kind==X_INT||a->kind==X_STRING)continue;
    if (a->kind==X_ADDR&&a->a->kind==X_VAR)continue;
    if (a->kind==X_VAR&&(a->type->kind==TY_ARRAY||a->type->kind==TY_FN))continue;
    return false;
  }
  return true;
}
static CV ccall(CL *c,const Expr *e) {
  Type *ft = e->a->type;
  if (ft->kind==TY_PTR)ft = ft->base;
  if (ft->kind!=TY_FN)fe_error(e->loc,"call of a non-function in C IR");
  if (!complex_abi_supported(e->type,ft))fe_error(e->loc,"native complex function result ABI is not implemented");
  for (const Expr *p=e->b;p;p=p->next)if (!complex_abi_supported(p->type,ft))
  fe_error(p->loc,"native complex parameter ABI is not implemented");
  check_vector_abi(e->type,ft,true,!!c->m->llvm_source_name,e->loc);
  for (const Expr *p=e->b;p;p=p->next)check_vector_abi(p->type,ft,false,!!c->m->llvm_source_name,p->loc);
  const Expr *target = e->a;
  while (target->kind==X_CAST||target->kind==X_ADDR)target = target->a;
  const Var *direct = target->kind == X_VAR
      && target->var->kind == V_FUNCTION ? target->var : NULL;
  bool callback = false;
  if (!direct&&e->a->kind==X_VAR&&!c->inline_active&&ft->prototype&&!ft->vararg&&!ft->ms_abi) {
    CCallback *p = ccallback_slot(c->callbacks,e->a->var);
    if (p&&p->target&&p->param->lexical_owner==c->fn&&
       fe_types_compatible(ft,fe_var_definition_type(p->target),false)) {
      direct = p->target;
      callback = true;
    }
  }
  unsigned missing = direct ? (direct->x64_isa&~c->fn->x64_isa) : 0;
  const FeAttrs *da = direct ? fe_var_attrs(direct) : NULL;
  const FeAttrs *caller = fe_var_attrs(c->fn);
  unsigned base = c->m->x64_vector_base;
  unsigned given = fn_vector_features(base,caller);
  unsigned want = fn_vector_features(base,da);
  if (!ft->ms_abi) {
    unsigned shared = direct ? (given&want) : given;
    check_vector_width(e->type,shared,e->loc);
    for (const Expr *arg=e->b;arg;arg=arg->next)check_vector_width(arg->type,shared,arg->loc);
  }
  bool vector_mismatch = (want&~given) != 0;
  if (vector_mismatch&&direct&&direct->body&&da&&da->always_inline)fe_error(e->loc,"cannot inline '%s' into a function without its x86 target features",direct->name);
  if (missing&&direct->body&&da&&da->always_inline)
  fe_error(e->loc,"cannot inline '%s' into a function without the %s target option",direct->name,
             (missing&FE_X64_AES)?"aes":(missing&FE_X64_PCLMUL)?"pclmul":
             (missing&FE_X64_CRC32)?"crc32":(missing&FE_X64_BMI)?"bmi":(missing&FE_X64_FMA)?"fma":"bmi2");
  CInlinePlan inl;
  if (!ft->preserve_none&&!missing&&!vector_mismatch&&(cinline_plan(e,&inl)||cinline_native_plan(c,e,direct,callback,&inl)||
     ((c->m->inline_small||(c->m->kernel_image&&c->m->prune_orphan_statics&&c->f->section))&&
      cinline_forward_plan(e,&inl,c->m->inline_small))))return cinline_lower(c,e,&inl);
  CirInst i = {
    .op = CIR_CALL, .type = cir_type(e->type), .loc = e->loc
  };
  if (ft->vararg||!ft->prototype)i.call_flags |= CIR_CALL_VARIADIC;
  if (c->m->llvm_source_name&&!ft->prototype)i.call_flags |= CIR_CALL_NO_PROTOTYPE;
  if (ft->ms_abi)i.call_flags |= CIR_CALL_MS_ABI;
  if (ft->preserve_none)i.call_flags |= CIR_CALL_PRESERVE_NONE;
  const Var *lexical_owner = NULL;
  size_t nfixed = 0;
  if (cir_variadic(&i) && ft->prototype)
  for (const Var *param=ft->params;param;param=param->next)++nfixed;
  if (direct) {
    const Var *callee = direct;
    lexical_owner = fe_var_lexical_owner(callee);
    if (!lexical_owner&&cempty_call(c,callee,ft,e->b))return 0;
    if (e->ordinary_alloca&&!callee->defined&&!callee->internal&&!fe_var_asm_name(callee)&&
       !(da&&(da->weak||da->alias)))
    return calloca(c,e->b,e->loc);
    i.sym = linkname(callee);
    if ((da&&da->returns_twice)||cir_setjmp_symbol_arity(i.sym))
    i.call_flags |= CIR_CALL_RETURNS_TWICE;
    if (!lexical_owner&&callee->internal&&callee->body&&!cnoipa(callee)&&
       !(da&&(da->weak||da->alias))&&
       fe_types_compatible(ft,callee->type,true))
    i.call_flags |= CIR_CALL_PRIVATE_DIRECT;
  }
  else i.a = cexpr(c,e->a);
  size_t nargs = lexical_owner ? 1 : 0;
  for (const Expr *p=e->b;p;p=p->next)++nargs;
  if (direct&&!lexical_owner&&!c->m->freestanding_memory&&c->m->inline_small&&
     !direct->defined&&!direct->internal&&!fe_var_asm_name(direct)&&
     !(da&&(da->weak||da->alias))&&
     i.sym&&!strcmp(i.sym,"memcpy")&&nargs==3&&!cir_variadic(&i)) {
    const Expr *e0 = e->b, *e1 = e0->next, *e2 = e1->next;
    if (e0->type->kind==TY_PTR&&e1->type->kind==TY_PTR&&fe_is_integer(e2->type)) {
      CV a = cexpr(c,e0), b = cexpr(c,e1), n = cexpr(c,e2);
      uint64_t sz = 0;
      if (cconst_u64(c,e2,n,&sz)&&sz<=64) {
        if (sz) {
          CirType bytes = {
            .kind = CIR_AGG, .size = (unsigned)sz, .align = 1
          };
          ci(c,(CirInst){.op=CIR_COPY,.type=bytes,.a=a,.b=b,.loc=e->loc});
        }
        return e->type->kind == TY_VOID ? 0 : ccast(c,e0->type,a,e->type,e->loc);
      }
      /* Size was not a compile-time constant: emit the ordinary memcpy call
         using the already-evaluated argument values. */
      CirCall *call = cir_call_alloc(3,0,true);
      call->args[0] = a;
      call->arg_types[0] = cir_type(e0->type);
      call->args[1] = b;
      call->arg_types[1] = cir_type(e1->type);
      call->args[2] = n;
      call->arg_types[2] = cir_type(e2->type);
      i.call = call;
      return ci(c,i);
    }
  }
  if (i.sym && (!strcmp(i.sym,"__air_va_start") || !strcmp(i.sym,"__air_va_copy") || !strcmp(i.sym,"__air_va_end"))) {
    CirOp op = !strcmp(i.sym,"__air_va_start") ? CIR_VA_START :
    !strcmp(i.sym,"__air_va_copy") ? CIR_VA_COPY : CIR_VA_END;
    if (nargs!=(op==CIR_VA_COPY?2u:1u))fe_error(i.loc,"invalid number of va_list operands");
    /* Keep source argument evaluation order; CIR depends on the side effects. */
    CV a0 = cexpr(c,e->b);
    CV b0 = 0;
    if (op==CIR_VA_COPY)b0 = cexpr(c,e->b->next);
    return ci(c,(CirInst){.op=op,.loc=i.loc,.a=a0,.b=b0});
  }
  CirCall *call = cir_call_alloc(nargs,nfixed,true);
  size_t n = 0;
  if (lexical_owner) {
    call->args[n] = cframe_for(c,lexical_owner,i.loc);
    call->arg_types[n++] = cir_type(c->ptr);
  }
  for (const Expr *p=e->b;p;p=p->next) {
    CV value = cexpr(c,p);
    if (ft->ms_abi&&p->type->kind==TY_VECTOR) {
      /* MS specifies a pointer to a private argument, not a pointer to the
         source object. An unaligned-qualified source still needs a naturally
         aligned copy before a foreign callee can issue an aligned load. */
      Type natural = *p->type;
      natural.align = natural.size;
      CV home = ctmp(c,&natural,p->loc);
      cstore(c,p->type,home,value,p->loc);
      call->args[n] = home;
      call->arg_types[n++] = cir_type(c->ptr);
    } else {
      call->args[n] = value;
      call->arg_types[n++] = cir_type(p->type);
    }
  }
  if (c->m->llvm_source_name) {
    bool aggregate = i.type.kind == CIR_AGG;
    for (size_t j=0;j<nargs;j++)aggregate |= call->arg_types[j].kind == CIR_AGG;
    if (aggregate) {
      if (!call)call = fe_alloc(sizeof *call);
      uint32_t *shape = fe_alloc((nargs+1)*sizeof *shape);
      shape[0] = cir_llvm_shape(e->type);
      size_t j = lexical_owner ? 2 : 1;
      for (const Expr *p=e->b;p;p=p->next)shape[j++] = cir_llvm_shape(p->type);
      call->llvm_shape_index = cir_llvm_call_shapes(c->m,shape,nargs+1);
      free(shape);
    }
  }
  if (direct&&da&&da->heat==FE_HEAT_COLD) {
    if (!call)call = fe_alloc(sizeof *call); /* annotated zero-argument call only */
    call->source_cold = true;
  }
  if (call)call->native_ieee_fma = direct && direct->ieee_fma_builtin
      && !callback && ft == direct->type;
  i.call = call;
  return ci(c,i);
}
