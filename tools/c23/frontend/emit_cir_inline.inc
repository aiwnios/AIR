/* Source-specific admission, before loss of static address provenance.
 * A small GNU always_inline wrapper can require a compile-time immediate
 * that only becomes known at a call site. Keep this narrower than general
 * inlining: one entry asm, fixed locals, and either a straight-line return
 * or asm goto with a closed set of direct return edges. No calls, VLA
 * extents, external labels or observable frame intrinsics.
 * Admission and reachability use the same proof. */
enum { CINLINE_PARAMS=8, CINLINE_ASM_OPERANDS=30, CINLINE_EDGES=8 };
typedef struct {
  const Var *fn,*params[CINLINE_PARAMS];
  const Expr *args[CINLINE_PARAMS];
  const Stmt *assembly,*ret,*effect,*edge[CINLINE_EDGES];
  Expr *constant[CINLINE_PARAMS];
  Expr *immediate[CINLINE_ASM_OPERANDS];
  bool omit_initial[CINLINE_PARAMS],structured;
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
  case X_LAND:case X_LOR:case X_COMMA:case X_COND:case X_X64_CRC32:case X_X64_ROTATE:case X_X64_BMI:
    return cinline_expr(e->a)&&cinline_expr(e->b)&&cinline_expr(fe_expr_c(e));
  default:return false;
  }
}
static bool cinline_decls(const Stmt *s){
  for(;s;s=s->next){
    if(s->kind==S_EMPTY)continue;
    if(s->kind==S_BLOCK&&!s->lexical_scope&&cinline_decls(s->body))continue;
    if(s->kind!=S_DECL||!s->var||s->var->kind!=V_OBJECT||!s->var->local||
       s->var->initializer||s->var->cleanup_fn||p_is_vm(s->var->type))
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
  *copy=*e;copy->a=a;copy->b=b;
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
static bool cinline_forward_plan(const Expr *call,CInlinePlan *p){
  const Expr *t=call->a;
  while(t->kind==X_CAST||t->kind==X_ADDR)t=t->a;
  if(t->kind!=X_VAR||t->var->kind!=V_FUNCTION)return false;
  const Var *f=t->var;
  if(f->has_nested||!f->internal||!f->inline_hint||!f->body||f->body->kind!=S_BLOCK||f->asm_name||f->link_alias||cnoipa(f)||
     (f->attrs&&(f->attrs->weak||f->attrs->noinline||f->attrs->section||f->attrs->alias||f->attrs->returns_twice)))return false;
  Type *ft=f->definition_type?f->definition_type:f->type;
  Type *ct=call->a->type;if(ct->kind==TY_PTR)ct=ct->base;
  if(!ft->prototype||ft->vararg||ft->old_style||!cinline_scalar(ft->base)||
     !fe_types_compatible(ct,ft,false))return false;
  const Stmt *r=f->body->body;
  if(!r||r->next||r->kind!=S_RETURN||!r->expr)return false;
  const Expr *e=r->expr;while(e->kind==X_CAST)e=e->a;
  if(e->kind!=X_CALL||e->ordinary_alloca||!cinline_scalar(e->type))return false;
  const Expr *target=e->a;while(target->kind==X_CAST||target->kind==X_ADDR)target=target->a;
  if(target->kind!=X_VAR||target->var->kind!=V_FUNCTION||target->var->internal||target->var->body||
     (target->var->attrs&&target->var->attrs->returns_twice))return false;
  const char *name=linkname(target->var);
  if(!strncmp(name,"__builtin_",10)||!strncmp(name,"__air_",6)||!strcmp(name,"setjmp")||
     !strcmp(name,"_setjmp")||!strcmp(name,"sigsetjmp")||!strcmp(name,"__sigsetjmp"))return false;
  *p=(CInlinePlan){.fn=f,.ret=r};
  const Expr *actual=call->b;
  for(const Var *v=ft->params;v;v=v->next){
    if(!actual||p->nparams==CINLINE_PARAMS||!cinline_scalar(v->type)||v->type->is_volatile||
       v->type->is_atomic||p_is_vm(v->type)||(v->declared_param_type&&p_is_vm(v->declared_param_type)))return false;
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
  return t->kind==TY_VOID||t->kind==TY_PTR||(fe_is_integer(t)&&t->bits<=64);
}
/* An ordinary unsigned __int128 intermediary can use the existing typed
 * wide-integer lowering. Do not extend the parameter or return ABI here. */
static bool cinline_cfg_wide(Type *t){
  return t&&t->kind==TY_INT&&t->bits==128&&t->rank==6&&t->uns&&
    !t->is_volatile&&!t->is_atomic&&!t->address_space&&!p_is_vm(t);
}
static bool cinline_cfg_local(const Var *v,const Var *fn){
  if(!v||!v->local||v->lexical_owner!=fn||v->kind!=V_OBJECT||v->register_name||
     v->capture_slot||v->cleanup_fn||v->inferred_vm||
     (!cinline_cfg_type(v->type)&&!cinline_cfg_wide(v->type)))return false;
  for(const Type *t=v->type;t;t=t->kind==TY_PTR?t->base:NULL)
    if(t->typeof_operand)return false;
  return true;
}
static bool cinline_cfg_expr(const Expr *e,const Var *fn,unsigned *budget){
  if(!e)return true;
  bool wide=cinline_cfg_wide(e->type);
  if(!*budget||(!wide&&!cinline_cfg_type(e->type))||e->next||fe_expr_statements(e)||fe_expr_of_type(e))return false;
  if(wide&&e->kind!=X_VAR&&e->kind!=X_INT&&e->kind!=X_CAST&&
     e->kind!=X_MUL&&e->kind!=X_SHR)return false;
  --*budget;
  switch(e->kind){
  case X_VAR:return cinline_cfg_local(e->var,fn);
  case X_INT:return true;
  case X_CAST:case X_DEREF:case X_INDEX:case X_NEG:case X_BNOT:case X_NOT:
  case X_ADD:case X_SUB:case X_MUL:case X_DIV:case X_MOD:case X_SHL:case X_SHR:
  case X_AND:case X_XOR:case X_OR:case X_LT:case X_LE:case X_GT:case X_GE:
  case X_EQ:case X_NE:case X_LAND:case X_LOR:case X_COMMA:case X_COND:
  case X_ASSIGN:case X_PREINC:case X_PREDEC:case X_POSTINC:case X_POSTDEC:
    return cinline_cfg_expr(e->a,fn,budget)&&
      (e->b==e->a||cinline_cfg_expr(e->b,fn,budget))&&cinline_cfg_expr(fe_expr_c(e),fn,budget);
  default:return false;
  }
}
static bool cinline_cfg_body(const Stmt *s,const Var *fn,unsigned *budget){
  for(;s;s=s->next){
    if(!*budget||s->label||s->named_target)return false;
    --*budget;
    switch(s->kind){
    case S_EMPTY:case S_BLOCK:case S_EXPR:case S_IF:case S_WHILE:case S_DO:
    case S_FOR:case S_BREAK:case S_CONTINUE:break;
    case S_DECL:
      if(!cinline_cfg_local(s->var,fn)||!cinline_cfg_expr(s->var->initializer,fn,budget))return false;
      break;
    case S_RETURN:{
      const Type *ft=fn->definition_type?fn->definition_type:fn->type;
      if(!s->expr&&ft->base->kind!=TY_VOID)return false;
      break;
    }
    default:return false;
    }
    if(!cinline_cfg_expr(s->expr,fn,budget)||!cinline_cfg_expr(s->step,fn,budget)||
       !cinline_cfg_body(s->initial,fn,budget)||!cinline_cfg_body(s->body,fn,budget)||
       !cinline_cfg_body(s->other,fn,budget))return false;
  }
  return true;
}
static bool cinline_cfg_plan(const Var *fn,const Type *ft){
  if(!fn->inline_only||!fn->inline_def_gnu||fn->attrs->noinline||fn->attrs->returns_twice||
     fn->asm_name||!cinline_cfg_type(ft->base))return false;
  unsigned home_budget=8,nodes=128;
  for(const Var *v=fn->locals;v;v=v->next)
    if(!home_budget--||!cinline_cfg_local(v,fn))return false;
  for(const Var *v=ft->params;v;v=v->next)if(!cinline_cfg_type(v->type)||!cinline_cfg_local(v,fn))return false;
  const Stmt *s=fn->body->body,*tail=NULL;
  for(const Stmt *x=s;x;x=x->next)if(x->kind!=S_EMPTY)tail=x;
  if(ft->base->kind!=TY_VOID&&(!tail||tail->kind!=S_RETURN||!tail->expr))return false;
  return cinline_cfg_body(s,fn,&nodes);
}
static bool cinline_plan(const Expr *call,CInlinePlan *p){
  const Expr *target=call->a;
  Type *ft=target->type;
  if(ft->kind==TY_PTR)ft=ft->base;
  if(ft->kind!=TY_FN||!ft->prototype||ft->vararg)return false;
  while(target->kind==X_CAST||target->kind==X_ADDR)target=target->a;
  if(target->kind!=X_VAR||target->var->kind!=V_FUNCTION)return false;
  const Var *fn=target->var;
  if(fn->lexical_owner||fn->has_nested||!fn->body||(!fn->internal&&!fn->inline_only)||!fn->inline_hint||!fn->attrs||!fn->attrs->always_inline||
     fn->attrs->weak||fn->attrs->section||fn->attrs->alias||fn->link_alias||cnoipa(fn))
    return false;
  Type *definition=fn->definition_type?fn->definition_type:fn->type;
  if(definition->old_style||!fe_types_compatible(ft,definition,false)||!cinline_scalar(definition->base))
    return false;
  if(fn->body->kind!=S_BLOCK)return false;
  *p=(CInlinePlan){.fn=fn};
  const Stmt *first=fn->body->body;
  if(fn->inline_only&&first&&first->kind==S_RETURN&&!first->next&&
     (cinline_expr(first->expr)||cinline_native_return(first->expr)))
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
       p_is_vm(v->type)||(v->declared_param_type&&p_is_vm(v->declared_param_type))||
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
static bool cinline_alias_uses(const Stmt *,const Var *,bool *);
static bool cinline_alias_expr(const Expr *,const Var *,bool *);
static bool cinline_alias_type(const Type *t,const Var *v,bool *used){
  for(;t&&(t->kind==TY_PTR||t->kind==TY_ARRAY);t=t->base)
    if(!cinline_alias_expr(t->vla_count,v,used))return false;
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
    if(!cinline_alias_expr(s->expr,v,used)||!cinline_alias_expr(s->step,v,used)||
       (s->var&&(!cinline_alias_type(s->var->type,v,used)||
                !cinline_alias_expr(s->var->initializer,v,used))))return false;
    if(s->assembly){
      for(const FeAsmArg *a=s->assembly->inputs;a;a=a->next)
        if(!cinline_alias_expr(a->expr,v,used))return false;
      for(const FeAsmArg *a=s->assembly->outputs;a;a=a->next)
        if(!cinline_alias_expr(a->expr,v,used))return false;
    }
    if(!cinline_alias_uses(s->initial,v,used)||!cinline_alias_uses(s->body,v,used)||
       !cinline_alias_uses(s->other,v,used))return false;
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
    if(v->kind!=V_OBJECT||!v->local||v->capture_slot||v->cleanup_fn||v->type->kind!=TY_PTR||
       v->type->is_volatile||v->type->is_atomic||v->register_name||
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
static CV cinline_cfg_lower(CL *c,const Expr *call,const CInlinePlan *p){
  Type *ft=p->fn->definition_type?p->fn->definition_type:p->fn->type;
  CInlineReturn result={cblock(c),0,ft->base,call->type};
  if(result.type->kind!=TY_VOID)result.slot=ctmp(c,call->type,call->loc);
  const CInlineReturn *outer=c->inline_return;
  unsigned unroll=c->unroll_budget,peel=c->peel_budget,trace=c->trace_budget;
  c->inline_return=&result;
  c->unroll_budget=c->peel_budget=c->trace_budget=0;
  cstmt(c,p->fn->body);
  c->inline_return=outer;
  c->unroll_budget=unroll;c->peel_budget=peel;c->trace_budget=trace;
  if(result.slot){
    /* A non-void inline body must end in an explicit value return. */
    if(!c->ended)fe_error(call->loc,"internal: inline value body falls through");
  }else cjump(c,result.end,call->loc);
  cplace(c,result.end,call->loc);
  return result.slot?cload(c,call->type,result.slot,call->loc):0;
}
static CV cinline_lower(CL *c,const Expr *call,const CInlinePlan *p){
  CV args[CINLINE_PARAMS];
  /* Evaluate each runtime argument once in caller scope, before installing new
     parameter homes. A parameter also used as an output still gets a
     separate ordinary C object, changed only by that asm's writeback. */
  for(size_t n=0;n<p->nparams;n++)if(!p->omit_initial[n])args[n]=cexpr(c,p->args[n]);
  CHome *outer=c->homes;
  for(size_t n=0;n<p->nparams;n++){
    Var *v=(Var*)p->params[n];SrcLoc at=call->loc;
    cbind(c,v);
    if(p->omit_initial[n])continue;
    CV val=ccast(c,p->args[n]->type,args[n],v->type,at);
    cstore(c,v->type,chome(c,v),val,at);
  }
  for(Var *v=p->fn->locals;v;v=v->next)cbind(c,v);
  if(p->effect)cexpr(c,p->effect->expr);
  CV which=p->assembly?casm_with_immediates(c,p->assembly,p):0;
  CV result=p->structured?cinline_cfg_lower(c,call,p):
    p->assembly&&p->assembly->assembly->labels.len?
    cinline_goto(c,call,p,which):cinline_result(c,call,p->ret);
  c->homes=outer;
  return result;
}
