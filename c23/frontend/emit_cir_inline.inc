/* Source-specific admission, before loss of static address provenance.
 * A small GNU always_inline wrapper can require a compile-time immediate
 * that only becomes known at a call site. Keep this narrower than general
 * inlining: one entry asm, fixed locals, and either a straight-line return
 * or asm goto with a closed set of direct return edges. No calls, VLA
 * extents, external labels or observable frame intrinsics.
 * Admission and reachability use the same proof. */
enum { CINLINE_PARAMS=16, CINLINE_ASM_OPERANDS=30, CINLINE_EDGES=8 };
typedef struct CInlinePlan {
  const Stmt *dispatch;
  uint32_t dispatch_key;
  const Var *fn,*params[CINLINE_PARAMS];
  const Expr *args[CINLINE_PARAMS];
  const Stmt *assembly,*ret,*effect,*edge[CINLINE_EDGES];
  Expr *constant[CINLINE_PARAMS];
  Expr *immediate[CINLINE_ASM_OPERANDS];
  bool omit_initial[CINLINE_PARAMS],structured,native,branchy,callback_origin;
  size_t nparams;
} CInlinePlan;

static CV casm_with_immediates(CL *,const Stmt *,const CInlinePlan *);

static bool cinline_scalar(Type *t){
  return t->kind==TY_VOID || t->kind==TY_PTR || t->kind==TY_FLOAT || fe_is_integer(t);
}
static bool cinline_expr(const Expr *e){
  if(!e)return true;
  if(e->type->is_volatile||e->type->is_atomic)return false;
  switch(e->kind){
  case X_VAR:case X_INT:case X_FLOAT:case X_STRING:return true;
  case X_BIT_INTRINSIC:return (e->integer==FE_BIT_BSR32||e->integer==FE_BIT_BSR64)&&cinline_expr(e->a);
  case X_CAST:case X_ADDR:case X_DEREF:case X_FIELD:case X_INDEX:
  case X_NEG:case X_BNOT:case X_NOT:
  case X_ADD:case X_SUB:case X_MUL:case X_DIV:case X_MOD:case X_SHL:case X_SHR:
  case X_AND:case X_XOR:case X_OR:case X_LT:case X_LE:case X_GT:case X_GE:case X_EQ:case X_NE:
  case X_LAND:case X_LOR:case X_COMMA:case X_COND:case X_BRANCHLESS_CHOICE:case X_X64_CRC32:case X_X64_ROTATE:case X_X64_BMI:
    return cinline_expr(e->a)&&cinline_expr(e->b)&&cinline_expr(fe_expr_c(e));
  default:return false;
  }
}
static bool cinline_decls(const Stmt *s){
  for(;s;s=s->next){
    if(s->kind==S_EMPTY)continue;
    if(s->kind==S_BLOCK&&!s->lexical_scope&&cinline_decls(s->body))continue;
    if(s->kind!=S_DECL||!s->var||s->var->kind!=V_OBJECT||!s->var->local||
       s->var->initializer||fe_var_cleanup_fn(s->var)||p_is_vm(s->var->type))
      return false;
  }
  return true;
}
static const Var *cinline_alias_ref(const Expr *e){
  for(;;){
    if(e->kind==X_CAST)e=e->a;
    else if(e->kind==X_ADDR&&e->a->kind==X_DEREF)e=e->a->a;
    else return e->kind==X_VAR?e->var:NULL;
  }
}
static Expr *cinline_alias_value(const Expr *e){
  if(e->kind==X_CAST||(e->kind==X_ADDR&&e->a->kind==X_DEREF)){
    Expr *arg=cinline_alias_value(e->kind==X_CAST?e->a:e->a->a);
    return arg?p_convert(arg,e->type):NULL;
  }
  return e->kind==X_VAR&&e->var->native_immediate_alias?e->var->initializer:NULL;
}
/* The leading asm sees each parameter's initial value. Rebuild only pure
 * typed expression nodes, preserving the parser's promotions and casts.
 * Do not substitute under address-taking of an actual parameter object. */
static Expr *cinline_operand(const Expr *e,const CInlinePlan *p,unsigned *used,bool lvalue){
  if(!e)return NULL;
  if(e->kind==X_VAR){
    if(!lvalue)for(size_t n=0;n<p->nparams;n++)if(e->var==p->params[n]&&p->constant[n]){
      *used|=1u<<n;
      return p_convert(p->constant[n],e->type);
    }
    return (Expr*)e;
  }
  /* A record member inherits address-taking from its base; subscripting
     and dereferencing evaluate their pointer operands as values. */
  Expr *a=cinline_operand(e->a,p,used,e->kind==X_ADDR||(e->kind==X_FIELD&&lvalue));
  Expr *b=cinline_operand(e->b,p,used,false);
  Expr *ec=fe_expr_c(e);
  Expr *c=cinline_operand(ec,p,used,false);
  if(a==e->a&&b==e->b&&c==ec)return (Expr*)e;
  Expr *copy=fe_alloc(sizeof(*copy));
  *copy=*e;fe_expr_clone_meta(copy,e);copy->a=a;copy->b=b;
  if(fe_expr_has_c((ExprKind)copy->kind))copy->c=c;
  copy->next=NULL;
  return copy;
}
static bool cinline_mentions(const Expr *e,const Var *v){
  if(!e)return false;
  if(e->kind==X_VAR&&e->var==v)return true;
  return cinline_mentions(e->a,v)||cinline_mentions(e->b,v)||cinline_mentions(fe_expr_c(e),v);
}
static bool cinline_needs_initial(const CInlinePlan *p,const Var *v){
  const FeAsm *a=p->assembly->assembly;
  size_t index=0;bool writes=false;
  for(const FeAsmArg *o=a->outputs;o;o=o->next,index++){
    if(!cinline_mentions(o->expr,v))continue;
    if(o->expr->kind==X_VAR&&o->expr->var==v&&
       (!strcmp(o->constraint,"=r")||!strcmp(o->constraint,"=&r")))writes=true;
    else return true;
  }
  for(const FeAsmArg *i=a->inputs;i;i=i->next,index++)
    if(!p->immediate[index]&&cinline_mentions(i->expr,v))return true;
  if(writes)return false;
  if(p->ret&&cinline_mentions(p->ret->expr,v))return true;
  for(size_t n=0;n<a->labels.len;n++)if(cinline_mentions(p->edge[n]->expr,v))return true;
  return false;
}
static bool cinline_body(const Stmt *s,CInlinePlan *p){
  bool saw_label=false;
  for(;s;s=s->next){
    if(s->kind==S_EMPTY)continue;
    if(!p->assembly){
      if(s->kind==S_BLOCK&&!s->lexical_scope&&cinline_decls(s->body))continue;
      if(s->kind!=S_ASM||!s->assembly->extended||s->assembly->labels.len>CINLINE_EDGES)return false;
      p->assembly=s;continue;
    }
    if(s->kind==S_RETURN&&!p->ret&&!saw_label&&cinline_expr(s->expr)){
      p->ret=s;continue;
    }
    /* A closed, acyclic asm-goto region: direct return on every target.
       No ordinary, externally reachable, or address-taken labels. */
    const Stmt *r=s->body;
    if(s->kind!=S_LABEL||s->address_taken||!r||r->kind!=S_RETURN||r->next||
       !cinline_expr(r->expr))return false;
    const Strs *labels=&p->assembly->assembly->labels;
    bool found=false;
    for(size_t n=0;n<labels->len;n++)if(!strcmp(s->label,labels->data[n])){
      if(p->edge[n])return false;
      p->edge[n]=r;found=true;
    }
    if(!found)return false;
    saw_label=true;
    if(!p->ret)p->ret=r; /* ordinary fallthrough reaches first label */
  }
  if(!p->assembly)return false;
  for(size_t n=0;n<p->assembly->assembly->labels.len;n++)if(!p->edge[n])return false;
  return true;
}
/* Keep the relocation of a tiny inline forwarder in its caller's explicit
   kernel section. Restrict its body to a single direct, external scalar call:
   no recursion, local labels, escaping frame or hidden evaluation. The usual
   argument-home lowering evaluates each actual once, even if a formal is
   reordered, unused, or forwarded twice. */
static bool cinline_forward_plan(const Expr *call,CInlinePlan *p,bool allow_static){
  const Expr *t=call->a;
  while(t->kind==X_CAST||t->kind==X_ADDR)t=t->a;
  if(t->kind!=X_VAR||t->var->kind!=V_FUNCTION)return false;
  const Var *f=t->var;
  const FeAttrs *fa=fe_var_attrs(f);
  if(f->has_nested||!f->internal||(!f->inline_hint&&!allow_static)||!f->body||f->body->kind!=S_BLOCK||fe_var_asm_name(f)||fe_var_link_alias(f)||cnoipa(f)||
     (fa&&(fa->weak||fa->noinline||fa->section||fa->alias||fa->returns_twice)))return false;
  Type *ft=fe_var_definition_type(f);
  Type *ct=call->a->type;if(ct->kind==TY_PTR)ct=ct->base;
  if(!ft->prototype||ft->vararg||ft->old_style||!cinline_scalar(ft->base)||
     !fe_types_compatible(ct,ft,false))return false;
  const Stmt *r=f->body->body;
  if(!r||r->next||r->kind!=S_RETURN||!r->expr)return false;
  const Expr *e=r->expr;while(e->kind==X_CAST)e=e->a;
  if(e->kind!=X_CALL||e->ordinary_alloca||!cinline_scalar(e->type))return false;
  const Expr *target=e->a;while(target->kind==X_CAST||target->kind==X_ADDR)target=target->a;
  const FeAttrs *ta=target->kind==X_VAR?fe_var_attrs(target->var):NULL;
  if(target->kind!=X_VAR||target->var->kind!=V_FUNCTION||target->var->internal||target->var->body||
     (ta&&ta->returns_twice))return false;
  const char *name=linkname(target->var);
  if(!strncmp(name,"__builtin_",10)||!strncmp(name,"__air_",6)||cir_setjmp_symbol_arity(name))return false;
  *p=(CInlinePlan){.fn=f,.ret=r};
  const Expr *actual=call->b;
  for(const Var *v=ft->params;v;v=v->next){
    if(!actual||p->nparams==CINLINE_PARAMS||!cinline_scalar(v->type)||v->type->is_volatile||
       v->type->is_atomic||p_is_vm(v->type)||p_is_vm(fe_var_declared_param_type(v)))return false;
    size_t n=p->nparams++;p->params[n]=v;p->args[n]=actual;actual=actual->next;
  }
  if(actual)return false;
  for(const Expr *a=e->b;a;a=a->next){
    const Expr *v=a;while(v->kind==X_CAST||v->kind==X_NEG)v=v->a;
    if(v->kind==X_INT||v->kind==X_FLOAT)continue;
    if(v->kind!=X_VAR)return false;
    size_t n=0;while(n<p->nparams&&p->params[n]!=v->var)n++;
    if(n==p->nparams)return false;
  }
  return true;
}
/* Let an extern GNU inline wrapper return one native builtin operation
 * (possibly with implicit conversions) without duplicating its effects. */
static bool cinline_native_return(const Expr *e){
  while(e&&e->kind==X_CAST&&(!e->of_type||!p_is_vm(e->of_type)))e=e->a;
  if(e&&e->kind==X_X64_CARRY){
    for(const Expr *arg=e->a;arg;arg=arg->next)if(!cinline_expr(arg))return false;
    return true;
  }
  return e&&(e->kind==X_X64_COUNTER||(e->kind==X_X64_FLAGS&&!e->a))&&cinline_expr(e->a);
}
/* Bounded true inlining for GNU extern always_inline functions without an
   external definition. Reuse typed C control lowering, not textual
   substitution, and admit only local scalar state and structured control.
   No observations of the caller frame, assembly, nested calls, variably
   modified types, or callee cleanups are introduced into the caller. */
static bool cinline_cfg_type(Type *t){
  if(!t||t->is_volatile||t->is_atomic||t->address_space||p_is_vm(t))return false;
  return t->kind==TY_VOID||t->kind==TY_PTR||(fe_is_integer(t)&&t->bits<=64)||
    (t->kind==TY_FLOAT&&(t->bits==32||t->bits==64));
}
/* An ordinary unsigned __int128 intermediary can use the existing typed
 * wide-integer lowering. Do not extend the parameter or return ABI here. */
static bool cinline_cfg_wide(Type *t){
  return t&&t->kind==TY_INT&&t->bits==128&&t->rank==6&&t->uns&&
    !t->is_volatile&&!t->is_atomic&&!t->address_space&&!p_is_vm(t);
}
static bool cinline_cfg_local(const Var *v,const Var *fn){
  if(!v||!v->local||v->lexical_owner!=fn||v->kind!=V_OBJECT||
     (v->rare&&(v->rare->register_name||v->rare->capture_slot||v->rare->cleanup_fn))||v->inferred_vm||
     (!cinline_cfg_type(v->type)&&!cinline_cfg_wide(v->type)))return false;
  for(const Type *t=v->type;t;t=t->kind==TY_PTR?t->base:NULL)
    if(fe_type_typeof_operand(t))return false;
  return true;
}
static bool cinline_cfg_expr(const Expr *e,const Var *fn,unsigned *budget,bool native,bool tiny,bool spec){
  if(!e)return true;
  if(!*budget||e->next||fe_expr_statements(e)||fe_expr_of_type(e))return false;
  /* Allow reading same-TU/global non-volatile objects (including const tables
     that decay from TY_ARRAY) inside native inlines. */
  if(native&&e->kind==X_VAR&&e->var&&!e->var->local&&e->var->kind==V_OBJECT&&
     e->var->type&&!e->var->type->is_volatile&&!e->var->type->is_atomic&&
     !e->var->type->address_space&&!p_is_vm(e->var->type)){
    --*budget;
    return true;
  }
  /* Allow string literals (e.g. assert() messages) in specialized always_inline
     templates such as LZ4_compress_generic_validated. */
  if(spec&&e->kind==X_STRING){
    --*budget;
    return true;
  }
  /* Allow array member decay (e.g. cctx->hashTable) inside native inlines. */
  if(native&&e->kind==X_FIELD&&e->type&&e->type->kind==TY_ARRAY&&
     e->a&&e->a->kind==X_DEREF&&!e->a->type->is_volatile&&
     !e->a->type->is_atomic&&!e->a->type->address_space&&!e->field->bit_width&&
     !p_is_vm(e->type)){
    --*budget;
    return cinline_cfg_expr(e->a->a,fn,budget,native,tiny,spec);
  }
  bool wide=cinline_cfg_wide(e->type);
  if(!wide&&!cinline_cfg_type(e->type))return false;
  if(wide&&e->kind!=X_VAR&&e->kind!=X_INT&&e->kind!=X_CAST&&
     e->kind!=X_MUL&&e->kind!=X_SHR)return false;
  --*budget;
  switch(e->kind){
  case X_VAR:return cinline_cfg_local(e->var,fn);
  case X_INT:case X_FLOAT:return true;
  case X_SOURCE_UNREACHABLE:case X_UNREACHABLE:return native&&!tiny;
  case X_BIT_INTRINSIC:return native&&cinline_cfg_expr(e->a,fn,budget,native,tiny,spec);
  case X_X64_ROTATE:case X_X64_BMI:case X_X64_CRC32:
    return native&&cinline_cfg_expr(e->a,fn,budget,native,tiny,spec)&&
      cinline_cfg_expr(e->b,fn,budget,native,tiny,spec)&&
      cinline_cfg_expr(fe_expr_c(e),fn,budget,native,tiny,spec);
  case X_ADDR:return native&&cinline_cfg_expr(e->a,fn,budget,native,tiny,spec);
  case X_FIELD:
    /* Admit simple scalar fields through a record pointer without
       admitting aggregate C locals or aggregate call/return ABI. */
    return native&&e->a->kind==X_DEREF&&!e->a->type->is_volatile&&
      !e->a->type->is_atomic&&!e->a->type->address_space&&!e->field->bit_width&&
      cinline_cfg_expr(e->a->a,fn,budget,native,tiny,spec);
  case X_MEM_BUILTIN:
    return native&&e->integer==BM_COPY&&p_is_ice(e->c)&&p_const(NULL,e->c)<=32&&
      cinline_cfg_expr(e->a,fn,budget,native,tiny,spec)&&cinline_cfg_expr(e->b,fn,budget,native,tiny,spec);
  case X_PREFETCH:return native&&!tiny&&cinline_cfg_expr(e->a,fn,budget,native,tiny,spec);
  case X_CALL:{
    if(!native||tiny)return false;
    const Expr *target=e->a;
    while(target->kind==X_CAST||target->kind==X_ADDR)target=target->a;
    const FeAttrs *ta=target->kind==X_VAR?fe_var_attrs(target->var):NULL;
    if(target->kind!=X_VAR||target->var->kind!=V_FUNCTION||fe_var_lexical_owner(target->var)||
       (ta&&ta->returns_twice))return false;
    if(!spec&&(!target->var->internal||!target->var->body)){
      const char *nm=linkname(target->var);
      if(strcmp(nm,"memcpy")&&strcmp(nm,"memset")&&strcmp(nm,"memmove"))return false;
    }
    if(spec&&!target->var->internal){
      const char *nm=linkname(target->var);
      if(cir_setjmp_symbol_arity(nm))
        return false;
    }
    for(const Expr *arg=e->b;arg;arg=arg->next){
      Expr copy=*arg;copy.next=NULL;
      if(!cinline_cfg_expr(&copy,fn,budget,native,tiny,spec))return false;
    }
    return true;
  }
  case X_CAST:case X_DEREF:case X_INDEX:case X_NEG:case X_BNOT:case X_NOT:
  case X_ADD:case X_SUB:case X_MUL:case X_DIV:case X_MOD:case X_SHL:case X_SHR:
  case X_AND:case X_XOR:case X_OR:case X_LT:case X_LE:case X_GT:case X_GE:
  case X_EQ:case X_NE:case X_LAND:case X_LOR:case X_COMMA:case X_COND:case X_BRANCHLESS_CHOICE:
  case X_ASSIGN:case X_PREINC:case X_PREDEC:case X_POSTINC:case X_POSTDEC:
    return cinline_cfg_expr(e->a,fn,budget,native,tiny,spec)&&
      (e->b==e->a||cinline_cfg_expr(e->b,fn,budget,native,tiny,spec))&&cinline_cfg_expr(fe_expr_c(e),fn,budget,native,tiny,spec);
  default:return false;
  }
}
/* A GNU inline-only wrapper can forward to a different, ordinary ELF
   function. In particular, EDG forwards to std::addressof by decaying a
   nested array member. Admit only address formation in the aggregate paths:
   the call stays a call and no aggregate value or local is materialized. */
static bool cinline_gnu_forward_arg(const Expr *e,const Var *fn,unsigned *budget){
  Expr arg=*e;arg.next=NULL;
  unsigned left=*budget;
  if(cinline_cfg_expr(&arg,fn,&left,false,false,false)){*budget=left;return true;}
  e=&arg;
  bool decay=false;
  while(e->kind==X_CAST&&cinline_cfg_type(e->type)&&!fe_expr_of_type(e)){
    if(!*budget)return false;
    --*budget;
    decay=e->type->kind==TY_PTR&&e->a->type->kind==TY_ARRAY;
    e=e->a;
  }
  if(e->kind==X_ADDR){
    if(!*budget||!cinline_cfg_type(e->type))return false;
    --*budget;e=e->a;
  }else if(!decay)return false;
  while(e->kind==X_FIELD){
    if(!*budget||e->type->address_space||p_is_vm(e->type)||e->field->bit_width)return false;
    --*budget;e=e->a;
  }
  if(!*budget||e->kind!=X_DEREF||e->type->address_space||p_is_vm(e->type))return false;
  --*budget;
  return cinline_cfg_expr(e->a,fn,budget,false,false,false);
}
static bool cinline_gnu_forward_return(const Var *fn,const Expr *e){
  const FeAttrs *fa=fe_var_attrs(fn);
  if(!fn->inline_def_gnu||fn->locals||fa->noinline||fa->returns_twice)return false;
  unsigned budget=64;
  while(e&&e->kind==X_CAST&&cinline_cfg_type(e->type)&&!fe_expr_of_type(e)){
    if(!budget)return false;
    --budget;e=e->a;
  }
  if(!e||e->kind!=X_CALL||e->ordinary_alloca||!cinline_cfg_type(e->type))return false;
  const Expr *target=e->a;
  Type *ft=target->type;
  if(ft->kind==TY_PTR)ft=ft->base;
  if(ft->kind!=TY_FN||!ft->prototype||ft->vararg||ft->ms_abi)return false;
  if(target->kind==X_CAST&&!fe_expr_of_type(target))target=target->a;
  const FeAttrs *ta=target->kind==X_VAR?fe_var_attrs(target->var):NULL;
  if(target->kind!=X_VAR||target->var->kind!=V_FUNCTION||target->var==fn||
     target->var->internal||target->var->inline_only||fe_var_lexical_owner(target->var)||
     !fe_types_compatible(target->var->type,ft,false)||
     (ta&&ta->returns_twice))return false;
  const char *name=linkname(target->var);
  if(!strncmp(name,"__builtin_",10)||!strncmp(name,"__air_",6)||cir_setjmp_symbol_arity(name))return false;
  for(const Expr *a=e->b;a;a=a->next)
    if(!cinline_cfg_type(a->type)||!cinline_gnu_forward_arg(a,fn,&budget))return false;
  return true;
}
static bool cinline_cfg_body(const Stmt *s,const Var *fn,unsigned *budget,bool native,bool tiny,bool spec){
  for(;s;s=s->next){
    if(!*budget||fe_stmt_named_target(s))return false;
    if((fe_stmt_label(s)||s->has_named_control)&&(!spec||s->address_taken))return false;
    --*budget;
    switch(s->kind){
    case S_EMPTY:case S_BLOCK:case S_EXPR:case S_IF:break;
    case S_WHILE:case S_DO:case S_FOR:case S_BREAK:case S_CONTINUE:
      if(tiny)return false;
      break;
    case S_LABEL:
      if(!spec||s->address_taken)return false;
      break;
    case S_GOTO:case S_SWITCH:case S_CASE:case S_DEFAULT:
      if(!spec)return false;
      break;
    case S_DECL:
      if(!cinline_cfg_local(s->var,fn)||!cinline_cfg_expr(s->var->initializer,fn,budget,native,tiny,spec))return false;
      break;
    case S_RETURN:{
      const Type *ft=fe_var_definition_type(fn);
      if(!s->expr&&ft->base->kind!=TY_VOID)return false;
      break;
    }
    default:return false;
    }
    if(!cinline_cfg_expr(s->expr,fn,budget,native,tiny,spec)||!cinline_cfg_expr(fe_stmt_step(s),fn,budget,native,tiny,spec)||
       !cinline_cfg_body(fe_stmt_initial(s),fn,budget,native,tiny,spec)||!cinline_cfg_body(s->body,fn,budget,native,tiny,spec)||
       !cinline_cfg_body(fe_stmt_other(s),fn,budget,native,tiny,spec))return false;
  }
  return true;
}
static bool cinline_cfg_plan(const Var *fn,const Type *ft){
  const FeAttrs *fa=fe_var_attrs(fn);
  if(!fn->inline_only||!fn->inline_def_gnu||fa->noinline||fa->returns_twice||
     fe_var_asm_name(fn)||!cinline_cfg_type(ft->base))return false;
  unsigned home_budget=8,nodes=128;
  for(const Var *v=fn->locals;v;v=v->next)
    if(!home_budget--||!cinline_cfg_local(v,fn))return false;
  for(const Var *v=ft->params;v;v=v->next)if(!cinline_cfg_type(v->type)||!cinline_cfg_local(v,fn))return false;
  const Stmt *s=fn->body->body,*tail=NULL;
  for(const Stmt *x=s;x;x=x->next)if(x->kind!=S_EMPTY)tail=x;
  if(ft->base->kind!=TY_VOID&&(!tail||tail->kind!=S_RETURN||!tail->expr))return false;
  return cinline_cfg_body(s,fn,&nodes,false,false,false);
}
static bool cinline_plan(const Expr *call,CInlinePlan *p){
  const Expr *target=call->a;
  Type *ft=target->type;
  if(ft->kind==TY_PTR)ft=ft->base;
  if(ft->kind!=TY_FN||!ft->prototype||ft->vararg)return false;
  while(target->kind==X_CAST||target->kind==X_ADDR)target=target->a;
  if(target->kind!=X_VAR||target->var->kind!=V_FUNCTION)return false;
  const Var *fn=target->var;
  const FeAttrs *fa=fe_var_attrs(fn);
  if(fe_var_lexical_owner(fn)||fn->has_nested||!fn->body||(!fn->internal&&!fn->inline_only)||!fn->inline_hint||!fa||!fa->always_inline||
     fa->weak||fa->section||fa->alias||fe_var_link_alias(fn)||cnoipa(fn))
    return false;
  Type *definition=fe_var_definition_type(fn);
  if(definition->old_style||!fe_types_compatible(ft,definition,false)||!cinline_scalar(definition->base))
    return false;
  if(fn->body->kind!=S_BLOCK)return false;
  *p=(CInlinePlan){.fn=fn};
  const Stmt *first=fn->body->body;
  if(fn->inline_only&&first&&first->kind==S_RETURN&&!first->next&&
     (cinline_expr(first->expr)||cinline_native_return(first->expr)||
      cinline_gnu_forward_return(fn,first->expr)))
    p->ret=first;
  else if(fn->inline_only&&definition->base->kind==TY_VOID&&first&&first->kind==S_EXPR&&!first->next&&
          first->expr&&first->expr->kind==X_X64_FLAGS&&first->expr->a&&cinline_expr(first->expr->a))
    p->effect=first;
  else if(cinline_cfg_plan(fn,definition))p->structured=true;
  else if(!cinline_body(first,p))return false;
  if(!p->structured&&definition->base->kind!=TY_VOID){
    if(!p->ret||!p->ret->expr)return false;
    for(size_t n=0;p->assembly&&n<p->assembly->assembly->labels.len;n++)if(!p->edge[n]->expr)return false;
  }
  const Expr *arg=call->b;
  for(const Var *v=definition->params;v;v=v->next){
    if(!arg||p->nparams==CINLINE_PARAMS||!cinline_scalar(v->type)||
       p_is_vm(v->type)||p_is_vm(fe_var_declared_param_type(v))||
       v->type->is_atomic||v->type->is_volatile)
      return false;
    size_t n=p->nparams++;
    p->params[n]=v;p->args[n]=arg;
    if(!p->structured&&cinline_expr(arg)){
      Expr *a=cinline_alias_value(arg);
      if(!a)a=(Expr*)arg;
      if(p_is_ice(a)||fe_static_asm_addressable(a))p->constant[n]=p_convert(a,v->type);
    }
    arg=arg->next;
  }
  if(arg)return false;
  if(!p->assembly)return fn->inline_only;
  const FeAsm *a=p->assembly->assembly;
  size_t index=0;unsigned used=0;
  for(const FeAsmArg *o=a->outputs;o;o=o->next){
    if(index++==CINLINE_ASM_OPERANDS||!cinline_expr(o->expr))return false;
  }
  for(const FeAsmArg *i=a->inputs;i;i=i->next,index++){
    if(index==CINLINE_ASM_OPERANDS||!cinline_expr(i->expr))return false;
    bool number=!strcmp(i->constraint,"n"),symbol=!strcmp(i->constraint,"i");
    if(!number&&!symbol)continue;
    unsigned deps=0;
    Expr *candidate=cinline_operand(i->expr,p,&deps,false);
    if(!p_is_ice(candidate)&&(!symbol||!fe_static_asm_addressable(candidate)))return false;
    if(deps){p->immediate[index]=candidate;used|=deps;}
  }
  /* A proven immediate-only address is used by the assembler, not by a
     load/store. In particular, do not introduce an absolute address in
     code whose purpose is to obtain an early-boot RIP-relative address. */
  for(size_t n=0;n<p->nparams;n++)
    p->omit_initial[n]=(used&(1u<<n))&&!cinline_needs_initial(p,p->params[n]);
  return used!=0||fn->inline_only;
}
/* Ordinary C calls use a distinct admission path. The earlier GNU
 * inline-only/asm proof is also consulted by symbol liveness; it must not
 * assume that these budgeted call sites will all inline. */
/* Bounded direct, static pointer/word leafs with structured conditional
 * returns. Aggregate lvalues below are traversed for address formation
 * only; aggregate parameters, values, objects, calls and VLAs remain out.
 * Keep this separate from the tiny and forced whitelists. */
static bool cinline_branchy_expr(const Expr *e,const Var *fn,unsigned *left,bool address){
  if(!e)return !address;
  Type *t=e->type;
  if(!*left||!t||t->is_volatile||t->is_atomic||t->address_space||p_is_vm(t)||
     e->next||fe_expr_statements(e)||fe_expr_of_type(e))return false;
  --*left;
  if(!address&&!cinline_cfg_type(t))return false;
  if(address&&!p_expr_is_lvalue(e))return false;
  switch(e->kind){
  case X_VAR:return !address&&cinline_cfg_local(e->var,fn);
  case X_INT:return !address;
  case X_FIELD:
    return !e->field->bit_width&&cinline_branchy_expr(e->a,fn,left,true);
  case X_DEREF:
    return cinline_branchy_expr(e->a,fn,left,false);
  case X_INDEX:
    return cinline_branchy_expr(e->a,fn,left,e->a->type->kind==TY_ARRAY)&&
           cinline_branchy_expr(e->b,fn,left,false);
  case X_ADDR:
    return !address&&cinline_branchy_expr(e->a,fn,left,true);
  case X_CAST:
    return !address&&cinline_branchy_expr(e->a,fn,left,e->a->type->kind==TY_ARRAY);
  case X_ASSIGN:
    /* Only mutate the callee's own scalar object. Reads and pointer
       formation through ordinary nonvolatile lvalues use typed lowering. */
    return !address&&e->a->kind==X_VAR&&cinline_cfg_local(e->a->var,fn)&&
      cinline_branchy_expr(e->a,fn,left,false)&&cinline_branchy_expr(e->b,fn,left,false)&&
      !fe_expr_c(e);
  case X_NEG:case X_BNOT:case X_NOT:case X_ADD:case X_SUB:case X_MUL:
  case X_SHL:case X_SHR:case X_AND:case X_XOR:case X_OR:
  case X_LT:case X_LE:case X_GT:case X_GE:case X_EQ:case X_NE:
  case X_LAND:case X_LOR:case X_COMMA:case X_COND:case X_BRANCHLESS_CHOICE:
    return !address&&cinline_branchy_expr(e->a,fn,left,false)&&
      cinline_branchy_expr(e->b,fn,left,false)&&cinline_branchy_expr(fe_expr_c(e),fn,left,false);
  default:return false;
  }
}
static bool cinline_branchy_body(const Stmt *s,const Var *fn,unsigned *left,
                                unsigned *branches,bool *returns){
  *returns=false;
  for(;s;s=s->next){
    if(!*left||fe_stmt_label(s)||s->has_named_control||fe_stmt_named_target(s))return false;
    --*left;
    bool a=false,b=false;
    switch(s->kind){
    case S_EMPTY:break;
    case S_BLOCK:
      if(!cinline_branchy_body(s->body,fn,left,branches,&a))return false;
      break;
    case S_DECL:
      if(!cinline_cfg_local(s->var,fn)||!cinline_branchy_expr(s->var->initializer,fn,left,false))return false;
      break;
    case S_EXPR:
      if(!cinline_branchy_expr(s->expr,fn,left,false))return false;
      break;
    case S_RETURN:
      if(!s->expr||!cinline_branchy_expr(s->expr,fn,left,false))return false;
      a=true;break;
    case S_IF:
      if(++*branches>8||!cinline_branchy_expr(s->expr,fn,left,false)||
         !cinline_branchy_body(s->body,fn,left,branches,&a)||
         !cinline_branchy_body(s->other,fn,left,branches,&b))return false;
      a=a&&b;break;
    default:return false;
    }
    *returns=*returns||a;
  }
  return true;
}
static bool cinline_must_return(const Stmt *s){
  const Stmt *tail=NULL;
  for(const Stmt *x=s;x;x=x->next)if(x->kind!=S_EMPTY)tail=x;
  if(!tail)return false;
  if(tail->kind==S_RETURN)return tail->expr!=NULL;
  if(tail->kind==S_BLOCK||tail->kind==S_LABEL)return cinline_must_return(tail->body);
  if(tail->kind==S_IF)
    return tail->other&&cinline_must_return(tail->body)&&cinline_must_return(tail->other);
  return false;
}
/* Follow only bit-preserving transfers through read-only native parameter
 * homes. Never rely on the heuristic constant-argument count for a key.
 * Caller locals must be unaliased const objects with an independently
 * evaluable initializer. The actual call arguments still execute normally. */
static bool cinline_dispatch_type(Type *t){
  return cinline_cfg_type(t)&&fe_is_integer(t)&&t->bits==32;
}
static bool croot_init_ok(const Expr *,const Var *,unsigned *);
static bool cinline_dispatch_key(CL *c,const Expr *e,uint32_t *key){
  const CInlineActive *frame=c->inline_active;
  for(unsigned depth=0;depth<8;depth++){
    for(unsigned casts=0;e&&e->kind==X_CAST;casts++){
      if(casts==4||fe_expr_of_type(e)||!cinline_dispatch_type(e->type))return false;
      e=e->a;
    }
    if(!e||!cinline_dispatch_type(e->type))return false;
    if(e->kind==X_INT){*key=(uint32_t)e->integer;return true;}
    if(e->kind==X_NEG&&e->a->kind==X_INT&&cinline_dispatch_type(e->a->type)){
      *key=0u-(uint32_t)e->a->integer;
      return true;
    }
    if(e->kind!=X_VAR||!e->var||!cinline_dispatch_type(e->var->type))return false;
    const Var *v=e->var;
    if(!frame){
      uint64_t lo,hi;unsigned budget=48;
      if(c->fn_escape_barrier||!cinline_cfg_local(v,c->fn)||!v->type->is_const||
         v->cir_mutated_or_addr||v->cir_addr_taken||!v->initializer||
         !cinline_dispatch_type(v->initializer->type)||!croot_init_ok(v->initializer,v,&budget)||
         !p_try_integer_words(v->initializer,&lo,&hi))return false;
      *key=(uint32_t)lo;
      return true;
    }
    const CInlinePlan *p=frame->plan;
    if(!p->native||frame->callback_origin)return false;
    size_t i=0;
    while(i<p->nparams&&p->params[i]!=v)i++;
    if(i==p->nparams)return false;
    CHome *h=cfind_home(c,v);
    if(!h||!h->value_only)return false;
    e=p->args[i];
    frame=frame->parent;
  }
  return false;
}
static bool cinline_body_writes(const Stmt *,const Var *);
/* Admit a single flat dispatch with small, call-free arms. Reuse the
 * ordinary tiny-body whitelist, not the large template's relaxed rules. */
static bool cinline_dispatch_plan(CL *c,CInlinePlan *p,const Stmt *s,unsigned *left){
  if(c->cross_named||s->next||s->has_named_control||fe_stmt_label(s)||
     !s->body||s->body->kind!=S_BLOCK||!cinline_dispatch_type(s->expr->type))return false;
  const Expr *sel=s->expr;
  if(sel->kind==X_CAST&&!fe_expr_of_type(sel))sel=sel->a;
  if(sel->kind!=X_VAR||!cinline_dispatch_type(sel->type))return false;
  size_t i=0;
  while(i<p->nparams&&p->params[i]!=sel->var)i++;
  if(i==p->nparams||!cinline_dispatch_type(sel->var->type)||
     !cinline_dispatch_key(c,p->args[i],&p->dispatch_key))return false;
  for(const Stmt *q=s->body->body;q;q=q->next){
    const Stmt *k=q;
    while(k&&(k->kind==S_CASE||k->kind==S_DEFAULT)){
      if(!*left||k->has_named_control||fe_stmt_label(k))return false;
      --*left;
      k=k->body;
    }
    if(!k)continue;
    Stmt arm=*k;arm.next=NULL;
    if(!cinline_cfg_body(&arm,p->fn,left,true,true,false))return false;
  }
  if(cinline_body_writes(s,sel->var))return false;
  p->dispatch=s;
  return true;
}
static bool cinline_native_plan(CL *c,const Expr *call,const Var *fn,bool callback,CInlinePlan *p){
  const FeAttrs *fa=fn?fe_var_attrs(fn):NULL;
  if(!fn||!fn->internal||!fn->body||fn==c->fn||fe_var_lexical_owner(fn)||fn->has_nested||
     fe_var_asm_name(fn)||fe_var_link_alias(fn)||fe_var_capture_count(fn)||cnoipa(fn)||csource_noipa(c->fn)||
     (fa&&(fa->noinline||fa->returns_twice||fa->weak||
                  fa->section||fa->alias)))return false;
  /* Exact callback proof is unchanged. Honor original always_inline on
     its private target only under the explicit opt-in, with the bounded
     ordinary forced-body path (not the newer large direct-call spec path). */
  const bool forced=fa&&fa->always_inline&&
    (!callback||c->m->inline_proven_callbacks);
  const bool hinted=!callback&&fn->inline_hint;
  if(!forced&&!c->m->inline_small)return false;
  unsigned depth=0;
  for(const CInlineActive *a=c->inline_active;a;a=a->parent)
    if(a->fn==fn||++depth==8)return false;
  Type *ft=call->a->type;if(ft->kind==TY_PTR)ft=ft->base;
  Type *definition=fe_var_definition_type(fn);
  if(!ft->prototype||ft->vararg||ft->ms_abi||definition->old_style||
     !fe_types_compatible(ft,definition,false)||!cinline_cfg_type(ft->base)||
     fn->body->kind!=S_BLOCK)return false;
  /* Count compile-time constant integer args at this call site. Large
     always_inline templates (like LZ4_compress_generic_validated and
     LZ4_decompress_generic) fold away ~70% of their body when specialized
     on constant enum directives. */
  unsigned nconst_args=0;
  for(const Expr *ca=call->b;ca;ca=ca->next){
    int64_t kv=0;
    if(ca->type&&fe_is_integer(ca->type)&&cstatic_eval_const(c,ca,&kv))nconst_args++;
  }
  const bool spec=!callback&&forced&&c->m->inline_small&&nconst_args>=2;
  const bool branchy=!forced&&!callback&&c->m->inline_branchy&&
    fn->internal&&ft->base->kind==TY_PTR;
  unsigned nhomes=0,homes=spec?128:forced?24:hinted?10:8;
  for(const Var *v=fn->locals;v;v=v->next)
    if(!homes--||!cinline_cfg_local(v,fn))return false;
    else ++nhomes;
  *p=(CInlinePlan){.fn=fn,.structured=true,.native=true,.callback_origin=callback&&forced};
  const Expr *arg=call->b;
  for(const Var *v=definition->params;v;v=v->next){
    if(!arg||p->nparams==CINLINE_PARAMS||!cinline_cfg_type(v->type)||
       !cinline_cfg_local(v,fn)||p_is_vm(fe_var_declared_param_type(v)))return false;
    p->params[p->nparams]=v;p->args[p->nparams++]=arg;arg=arg->next;
  }
  if(arg)return false;
  const Stmt *body=fn->body->body;
  /* Bounded early inline: allow small same-TU static helpers (e.g. get_bits,
   * qoi_write_32, LZ4_wildCopy8, XXH3 helpers) to inline their loops and
   * nested helper calls within the per-caller budget. */
  unsigned max=spec?6144:forced?384:hinted?112:80;
  unsigned left=max;
  bool ordinary=(forced||hinted||nhomes<=8)&&cinline_cfg_body(body,fn,&left,true,callback&&!forced,spec);
  if(!ordinary&&c->m->inline_constant_dispatch&&forced&&!callback&&!spec&&
     ft->base->kind==TY_VOID&&body&&body->kind==S_SWITCH&&
     (!c->inline_active||(c->inline_active->plan->native&&!c->inline_active->callback_origin))){
    max=left=128;
    ordinary=cinline_dispatch_plan(c,p,body,&left);
  }
  if(!ordinary){
    unsigned branches=0;bool returns=false;
    max=left=256;
    if(!branchy||!cinline_branchy_body(body,fn,&left,&branches,&returns)||
       !returns||!branches)return false;
    p->branchy=true;
  }
  if(!p->branchy&&ft->base->kind!=TY_VOID&&!cinline_must_return(body))return false;
  unsigned cost=max-left+2*(unsigned)p->nparams+2;
  /* Charging all arms of a folded switch displaces unrelated inlines.
     Cap these leaves independently, including parameters and setup. */
  if(p->dispatch){
    if(cost>768-c->dispatch_cost)return false;
    c->dispatch_cost+=cost;
    return true;
  }
  /* Tiny always_inline helpers (e.g. unaligned read32/write32, hash, ctz)
   * are smaller than a call site and should never starve inside a caller;
   * specialized always_inline templates fold most of their body away. */
  if(forced&&cost<=48)cost=0;
  else if(spec&&cost>256)cost=256;
  if(cost<=c->inline_budget)c->inline_budget-=cost;
  else {
    /* A large caller can exhaust its budget before reaching most of
       its small accessors. Reserve bounded space for explicitly inline
       leaves only. The tiny-body check excludes loops and nested calls. */
    unsigned leaf=24;
    if(!hinted||!ordinary||cost>24||cost>16384-c->inline_leaf_cost||
       !cinline_cfg_body(body,fn,&leaf,true,true,false))return false;
    c->inline_leaf_cost+=cost;
  }
  if(body&&body->kind==S_RETURN&&!body->next){p->ret=body;p->structured=false;}
  return true;
}
static bool cinline_alias_uses(const Stmt *,const Var *,bool *);
static bool cinline_alias_expr(const Expr *,const Var *,bool *);
static bool cinline_alias_type(const Type *t,const Var *v,bool *used){
  for(;t&&(t->kind==TY_PTR||t->kind==TY_ARRAY);t=t->base)
    if(!cinline_alias_expr(fe_type_vla_count(t),v,used))return false;
  return true;
}
static bool cinline_alias_expr(const Expr *e,const Var *v,bool *used){
  for(;e;e=e->next){
    if(e->kind==X_VAR&&e->var==v)return false;
    if(!cinline_alias_type(fe_expr_of_type(e),v,used)||!cinline_alias_uses(fe_expr_statements(e),v,used))return false;
    if(e->kind==X_CALL){
      bool mentions=false;
      for(const Expr *a=e->b;a;a=a->next)
        if(cinline_alias_ref(a)==v){mentions=true;break;}
      if(mentions){
        CInlinePlan p;
        if(!cinline_plan(e,&p)||!cinline_alias_expr(e->a,v,used))return false;
        for(size_t n=0;n<p.nparams;n++){
          const Expr *a=p.args[n];
          if(cinline_alias_ref(a)==v){
            if(!p.omit_initial[n])return false;
            *used=true;
          }else{
            Expr single=*a;single.next=NULL;
            if(!cinline_alias_expr(&single,v,used))return false;
          }
        }
        continue;
      }
    }
    if(!cinline_alias_expr(e->a,v,used)||!cinline_alias_expr(e->b,v,used)||
       !cinline_alias_expr(fe_expr_c(e),v,used))return false;
  }
  return true;
}
static bool cinline_alias_uses(const Stmt *s,const Var *v,bool *used){
  for(;s;s=s->next){
    const Var *sv=fe_stmt_var(s);
    if(!cinline_alias_expr(s->expr,v,used)||!cinline_alias_expr(fe_stmt_step(s),v,used)||
       (sv&&(!cinline_alias_type(sv->type,v,used)||
                !cinline_alias_expr(sv->initializer,v,used))))return false;
    const FeAsm *as=fe_stmt_assembly(s);
    if(as){
      for(const FeAsmArg *a=as->inputs;a;a=a->next)
        if(!cinline_alias_expr(a->expr,v,used))return false;
      for(const FeAsmArg *a=as->outputs;a;a=a->next)
        if(!cinline_alias_expr(a->expr,v,used))return false;
    }
    if(!cinline_alias_uses(fe_stmt_initial(s),v,used)||!cinline_alias_uses(s->body,v,used)||
       !cinline_alias_uses(fe_stmt_other(s),v,used))return false;
  }
  return true;
}
/* A simple entry-prefix declaration dominates every use: no label or
 * other control statement is allowed in the prefix, even inside an
 * initializer (e.g. a GNU statement expression). Any use of the object
 * outside a proven immediate operand prevents removal of the variable
 * and its normal initializer; this also excludes escapes and writes. */
static bool cinline_alias_prefix(const Stmt *s,const Stmt *body){
  for(;s;s=s->next){
    if(s->kind==S_EMPTY)continue;
    if(s->kind==S_BLOCK&&!s->lexical_scope){
      if(!cinline_alias_prefix(s->body,body))return false;
      continue;
    }
    if(s->kind!=S_DECL||!s->var||p_is_vm(s->var->type)||
       !cinline_expr(s->var->initializer))return false;
    Var *v=s->var;
    if(v->kind!=V_OBJECT||!v->local||
       (v->rare&&(v->rare->capture_slot||v->rare->cleanup_fn||v->rare->register_name))||
       v->type->kind!=TY_PTR||v->type->is_volatile||v->type->is_atomic||
       !v->initializer||!fe_static_asm_addressable(v->initializer))continue;
    bool used=false;
    v->native_immediate_alias=true;
    if(!cinline_alias_uses(body,v,&used)||!used)v->native_immediate_alias=false;
  }
  return true;
}
static void cinline_aliases(const Var *fn){
  if(fn->body->kind==S_BLOCK)(void)cinline_alias_prefix(fn->body->body,fn->body);
}
static CV cinline_result(CL *c,const Expr *call,const Stmt *r){
  if(!r||!r->expr)return 0;
  CV value=cexpr(c,r->expr);
  return ccast(c,r->expr->type,value,call->type,call->loc);
}
static CV cinline_goto(CL *c,const Expr *call,const CInlinePlan *p,CV which){
  const size_t nedge=p->assembly->assembly->labels.len;
  CB end=cblock(c),edges[CINLINE_EDGES],fall=0;
  const bool returns_value=call->type->kind!=TY_VOID;
  CV result=returns_value?ctmp(c,call->type,call->loc):0;
  for(size_t n=0;n<nedge;n++){
    edges[n]=cblock(c);
    if(p->edge[n]==p->ret)fall=edges[n];
  }
  for(size_t n=0;n<nedge;n++){
    CB next=cblock(c);
    CV id=cint(c,fe_integer(32,true,3),n+1,call->loc);
    cbranch(c,cequal(c,c->sint,which,id,call->loc),edges[n],next,call->loc);
    cplace(c,next,call->loc);
  }
  if(fall)cjump(c,fall,call->loc);
  else{
    CV v=cinline_result(c,call,p->ret);
    if(returns_value)cstore(c,call->type,result,v,call->loc);
    cjump(c,end,call->loc);
  }
  for(size_t n=0;n<nedge;n++){
    cplace(c,edges[n],call->loc);
    CV v=cinline_result(c,call,p->edge[n]);
    if(returns_value)cstore(c,call->type,result,v,call->loc);
    cjump(c,end,call->loc);
  }
  cplace(c,end,call->loc);
  return returns_value?cload(c,call->type,result,call->loc):0;
}
static bool cinline_has_return(const Stmt *s){
  for(;s;s=s->next)
    if(s->kind==S_RETURN||cinline_has_return(fe_stmt_initial(s))||
       cinline_has_return(s->body)||cinline_has_return(fe_stmt_other(s)))return true;
  return false;
}
/* Admission already excludes hidden entry/exit, cleanup and escaping
   control flow. A sole scalar return at the outer body's tail dominates the
   inline continuation: keep its converted CIR value, not a result slot and
   jump. Retain the join for every early or nested return. */
static bool cinline_single_tail_return(const Stmt *s){
  for(;s;s=s->next){
    if(s->kind==S_RETURN){
      if(!s->expr)return false;
      for(s=s->next;s;s=s->next)if(s->kind!=S_EMPTY)return false;
      return true;
    }
    if(cinline_has_return(fe_stmt_initial(s))||cinline_has_return(s->body)||
       cinline_has_return(fe_stmt_other(s)))return false;
  }
  return false;
}
static CV cinline_cfg_lower(CL *c,const Expr *call,const CInlinePlan *p){
  Type *ft=fe_var_definition_type(p->fn);
  CV direct=0;
  bool single=ft->base->kind!=TY_VOID&&cinline_single_tail_return(p->fn->body->body);
  CInlineReturn result={.type=ft->base,.call_type=call->type};
  if(single)result.direct=&direct;
  else{
    result.end=cblock(c);
    if(result.type->kind!=TY_VOID){
      result.slot=ctmp(c,call->type,call->loc);
      if(c->inline_active&&!c->fn->has_nested)
        cir_set_local_scope(c->f,result.slot,c->inline_active->caller_scope);
    }
  }
  const CInlineReturn *outer=c->inline_return;
  CLabel *outer_labels=c->labels;
  CRegion *outer_regions=c->regions;
  CSwitch *outer_sw=c->sw;
  CB outer_brk=c->brk,outer_cont=c->cont;
  unsigned peel=c->peel_budget,trace=c->trace_budget;
  /* The caller's scan saw the call, not this body. Share its remaining
     unroll budget across eligible copies, including nested calls. Only
     restore a budget suspended for a body that failed the scan. */
  unsigned suspended=0;
  if(c->unroll_budget&&!cunroll_eligible(p->fn->body)){
    suspended=c->unroll_budget;
    c->unroll_budget=0;
  }
  c->inline_return=&result;
  c->labels=NULL;c->regions=NULL;c->sw=NULL;c->brk=0;c->cont=0;
  cscanregions(c,p->fn->body,c->active);
  /* Peeling can duplicate calls. Tracing duplicates the return path,
     which here writes a result slot and jumps to an inline join. */
  c->peel_budget=c->trace_budget=0;
  cstmt(c,p->fn->body);
  for(CLabel *l=c->labels;l;l=l->next)
    if(!l->defined)fe_error(call->loc,"undefined label %s in inline body",l->name);
  c->inline_return=outer;
  c->labels=outer_labels;c->regions=outer_regions;c->sw=outer_sw;c->brk=outer_brk;c->cont=outer_cont;
  if(suspended)c->unroll_budget=suspended;
  c->peel_budget=peel;c->trace_budget=trace;
  if(single)return direct;
  if(result.slot){
    /* A non-void inline body must end in an explicit value return. */
    if(!c->ended){
      /* cinline_must_return / branchy admission proofs exclude reachable
         fallthrough, though the statement lowerer can leave an unreachable
         join block after an if/else that returns on both arms. */
      if(p->branchy||p->native)ctrap(c,call->loc);
      else fe_error(call->loc,"internal: inline value body falls through");
    }
  }else cjump(c,result.end,call->loc);
  cplace(c,result.end,call->loc);
  return result.slot?cload(c,call->type,result.slot,call->loc):0;
}
/* Read-only parameters and initialized locals do not need a stack home.
 * This only visits shapes accepted by the native whitelist (no indirect
 * entry or inline asm). Never promote an object whose address is taken.
 * A dereference/index assignment modifies pointee storage, not the pointer. */
static bool cinline_var_written(const Expr *e,const Var *v){
  for(;e;e=e->next){
    switch(e->kind){
    case X_ADDR:if(cinline_mentions(e->a,v))return true;break;
    case X_ASSIGN:case X_PREINC:case X_PREDEC:case X_POSTINC:case X_POSTDEC:
      if(e->a->kind==X_VAR&&e->a->var==v)return true;
      break;
    default:break;
    }
    if(cinline_var_written(e->a,v)||(e->b!=e->a&&cinline_var_written(e->b,v))||
       cinline_var_written(fe_expr_c(e),v))return true;
  }
  return false;
}
static bool cinline_body_writes(const Stmt *s,const Var *v){
  for(;s;s=s->next){
    const Var *sv=fe_stmt_var(s);
    if(cinline_var_written(s->expr,v)||cinline_var_written(fe_stmt_step(s),v)||
       (sv&&cinline_var_written(sv->initializer,v))||
       cinline_body_writes(fe_stmt_initial(s),v)||cinline_body_writes(s->body,v)||
       cinline_body_writes(fe_stmt_other(s),v))return true;
  }
  return false;
}
/* A byte parameter has a small, exhaustive domain. For an already admitted
   branchy leaf inside a loop, one shared byte table can replace the whole
   decision tree at each expansion. Keep cheap predicates as arithmetic.
   Only signed int operations on small operands are accepted. With at most
   80 nodes, even a sum of all the literals cannot overflow int. */
static bool cinline_map_expr(const Expr *e,const Var *key,unsigned *left){
  if(!e||!*left||e->source_truth)return false;
  --*left;
  if(e->kind==X_VAR)return e->var==key;
  if(e->type->kind!=TY_INT||e->type->bits!=32||e->type->uns)return false;
  switch(e->kind){
  case X_INT:return e->integer<=65535;
  case X_CAST:return !e->of_type&&!e->posit_bits&&cinline_map_expr(e->a,key,left);
  case X_ADD:case X_SUB:case X_LT:case X_LE:case X_GT:case X_GE:
  case X_EQ:case X_NE:case X_LAND:case X_LOR:
    return cinline_map_expr(e->a,key,left)&&cinline_map_expr(e->b,key,left);
  default:return false;
  }
}
static const Expr *cinline_map_result(const Stmt *s,Type *result){
  if(s&&s->kind==S_BLOCK&&!s->next)s=s->body;
  if(!s||s->kind!=S_RETURN||s->next||!s->expr)return NULL;
  const Expr *e=s->expr;
  if(e->kind==X_CAST&&e->type==result&&!e->of_type&&!e->posit_bits)e=e->a;
  return e;
}
static __attribute__((noinline)) const char *cinline_map_build(CL *c,const Var *fn,const Var *key){
  Type *result=fe_var_definition_type(fn)->base;
  unsigned left=80,compound=0;
  const Stmt *s=fn->body->body;
  for(;s&&s->kind==S_IF;s=s->next){
    if(s->other||!cinline_map_expr(s->expr,key,&left)||
       !cinline_map_expr(cinline_map_result(s->body,result),key,&left))return NULL;
    if(s->expr->kind==X_LAND||s->expr->kind==X_LOR)++compound;
  }
  const Expr *last=cinline_map_result(s,result);
  /* Charge the 256 bytes only for at least three compound tests. */
  if(compound<3||!last)return NULL;
  bool neg=last->kind==X_NEG;
  if(neg){
    if(last->type->kind!=TY_INT||last->type->bits!=32||last->type->uns)return NULL;
    last=last->a;
  }
  if(last->kind!=X_INT||last->type->kind!=TY_INT||last->type->bits!=32||
     last->type->uns||last->integer>(neg?128:127))return NULL;
  int64_t fallback=neg?-(int64_t)last->integer:(int64_t)last->integer;
  CHome binding={.var=key,.has_const=true};
  CL eval={.homes=&binding};
  unsigned char data[256];
  for(unsigned i=0;i<256;i++){
    binding.const_val=i;
    int64_t value=fallback;
    for(const Stmt *q=fn->body->body;q!=s;q=q->next){
      int64_t match;
      if(!cstatic_eval_const(&eval,q->expr,&match))return NULL;
      if(match){
        if(!cstatic_eval_const(&eval,cinline_map_result(q->body,result),&value)||
           value < -128||value > 127)return NULL;
        break;
      }
    }
    data[i]=(unsigned char)value;
  }
  char *name=fe_alloc(48);
  snprintf(name,48,".Lc23_map.%zu",c->m->ndata);
  unsigned char *bytes=fe_alloc(sizeof data);
  memcpy(bytes,data,sizeof data);
  cir_add_data(c->m,(CirData){.name=name,.size=sizeof data,.align=1,
                              .internal=true,.readonly=true,.bytes=bytes});
  return name;
}
static const char *cinline_byte_map(CL *c,const CInlinePlan *p){
  const Var *key=p->params[0];
  Type *t=key->type,*r=fe_var_definition_type(p->fn)->base;
  if(t->kind!=TY_INT||t->bits!=8||!t->uns||t->rank!=1||
     r->kind!=TY_INT||r->bits!=32||p->fn->locals||
     !p->fn->body->body||p->fn->body->body->kind!=S_IF||p_is_ice((Expr*)p->args[0]))return NULL;
  /* Cache failures too, bounding evaluation work per module. */
  for(unsigned i=0;i<C_BYTE_MAP_LIMIT;i++){
    CByteMap *map=&c->maps[i];
    if(!map->fn){
      map->fn=p->fn;
      map->name=cinline_map_build(c,p->fn,key);
    }
    if(map->fn==p->fn)return map->name;
  }
  return NULL;
}
static CV cinline_lower(CL *c,const Expr *call,const CInlinePlan *p){
  CV args[CINLINE_PARAMS];
  /* Evaluate each runtime argument once in caller scope, before installing new
     parameter homes. A parameter also used as an output still gets a
     separate ordinary C object, changed only by that asm's writeback. */
  for(size_t n=0;n<p->nparams;n++)if(!p->omit_initial[n])args[n]=cexpr(c,p->args[n]);
  if(c->cont&&p->native&&p->structured&&p->nparams==1&&!p->omit_initial[0]&&
     c->m->merge_switch_returns&&c->m->inline_small&&!p->callback_origin){
    const char *map=cinline_byte_map(c,p);
    if(map){
      SrcLoc at=call->loc;
      CV key=ccast(c,p->args[0]->type,args[0],p->params[0]->type,at);
      CV index=ccast(c,p->params[0]->type,key,c->u64,at);
      CV base=ci(c,(CirInst){.op=CIR_SYMBOL,.type=cir_type(c->ptr),.sym=map,.loc=at});
      Type *byte=fe_integer(8,false,1);
      return ccast(c,byte,cload(c,byte,cptroff(c,base,index,at),at),call->type,at);
    }
  }
  CHome *outer=c->homes;
  size_t outer_count=c->home_count;
  uint32_t outer_scope=c->cur_scope;
  CInlineActive active={p->fn,c->inline_active,p->callback_origin||
    (c->inline_active&&c->inline_active->callback_origin),outer_scope,p};
  if(active.callback_origin){
    c->f->inline_residency|=c->m->inline_residency;
  }
  c->inline_active=&active;
  if(!c->fn->has_nested&&!crecord(call->type)){
    uint32_t sid=cir_push_scope(c->f,outer_scope);
    if(sid)c->cur_scope=sid;
  }
  for(size_t n=0;n<p->nparams;n++){
    Var *v=(Var*)p->params[n];SrcLoc at=call->loc;
    if(p->omit_initial[n]){cbind(c,v);continue;}
    CV val=ccast(c,p->args[n]->type,args[n],v->type,at);
    if(p->native&&!cinline_body_writes(p->fn->body,v)){
      cbind_value(c,v,val);
      if(fe_is_integer(v->type)&&v->type->bits<=64){
        int64_t ev=0;uint64_t kv=0;
        if(cstatic_eval_const(c,p->args[n],&ev)){
          c->homes->has_const=true;
          c->homes->const_val=(!v->type->uns&&v->type->bits==32)?(int32_t)ev:ev;
        }else if(cconst_u64(c,p->args[n],args[n],&kv)){
          c->homes->has_const=true;
          c->homes->const_val=(!v->type->uns&&v->type->bits==32)?(int32_t)kv:(int64_t)kv;
        }
      }
    }
    else {cbind(c,v);cstore(c,v->type,chome(c,v),val,at);}
  }
  for(Var *v=p->fn->locals;v;v=v->next){
    if(p->native&&v->initializer&&!cinline_mentions(v->initializer,v)&&
       !cinline_body_writes(p->fn->body,v))cbind_value(c,v,0);
    else cbind(c,v);
  }
  const Var *outer_unroll=c->unroll_index;
  c->unroll_index=NULL;
  if(p->effect)cexpr(c,p->effect->expr);
  CV which=p->assembly?casm_with_immediates(c,p->assembly,p):0;
  CV result=p->structured?cinline_cfg_lower(c,call,p):
    p->assembly&&p->assembly->assembly->labels.len?
    cinline_goto(c,call,p,which):cinline_result(c,call,p->ret);
  c->unroll_index=outer_unroll;
  c->cur_scope=outer_scope;
  chome_restore(c,outer,outer_count);
  c->inline_active=active.parent;
  return result;
}
