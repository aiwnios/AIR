/* VLA extents are evaluated at declarations and owned by the originating
   declarator; a later use of the same typedef does not evaluate them again. */
static bool cvla(const Type *t){
  for(;t&&t->kind==TY_ARRAY;t=t->base)if(fe_vla_dimension(t))return true;
  return false;
}
static CV cbound(CL *c,const Expr *expr,bool capture){
  for(CDim *d=c->dims;d;d=d->next)if(d->expr==expr)return d->bound;
  CV value=cexpr(c,expr);
  if((c->m->sanitizer&AIR_SAN_UNDEFINED)&&fe_is_integer(expr->type)&&expr->type->bits&&expr->type->bits<=64)
    cir_ubsan_check(c->m,c->f,c->block,AIR_UB_VLA_BOUND,expr->type->bits,expr->type->uns?AIR_UB_UNSIGNED:0,value,0,expr->loc);
  value=ccast(c,expr->type,value,c->u64,expr->loc);
  if(capture){
    CDim *d=fe_alloc(sizeof(*d));
    *d=(CDim){.expr=expr,.bound=value,.next=c->dims};
    c->dims=d;
  }
  return value;
}
/* Like captured array bounds, a typeof operand belongs to its original
   declaration. Referencing a typedef later must not replay its side effects. */
static void ctypeof_eval(CL *c,const Expr *expr){
  if(!expr)return;
  for(CTypeEval *e=c->typeofs;e;e=e->next)if(e->expr==expr)return;
  CTypeEval *e=fe_alloc(sizeof(*e));*e=(CTypeEval){expr,c->typeofs};c->typeofs=e;
  const Expr *last=expr;
  while(last->kind==X_COMMA)last=last->b;
  if(last->kind==X_NESTED_TYPE_REF){
    /* e.g. typeof((++n, nested)) evaluates the prefix for a VM type,
       without ever materializing the nested function's address. */
    for(const Expr *x=expr;x!=last;x=x->b)(void)cexpr(c,x->a);
    return;
  }
  /* A typeof operand does not undergo lvalue conversion. Computing a
     location can still evaluate a subscript or an incremented pointer. */
  if(p_expr_is_lvalue(expr))(void)caddr(c,expr);
  else (void)cexpr(c,expr);
}
static void ccapture(CL *c,Type *t){
  for(;t&&(t->kind==TY_ARRAY||t->kind==TY_PTR||t->kind==TY_FN);t=t->base){
    Expr *to=fe_type_typeof_operand(t),*vc=fe_type_vla_count(t);
    ctypeof_eval(c,to);
    if(vc)(void)cbound(c,vc,true);
  }
}
static CV cextent(CL *c,Type *t,Type *as,SrcLoc at){
  if(!cvla(t)){
    if(t->incomplete)fe_error(at,"incomplete object has no C IR extent");
    return cint(c,as,t->size,at);
  }
  if(t->vla_star)fe_error(at,"unspecified prototype array bound cannot be evaluated");
  ctypeof_eval(c,fe_type_typeof_operand(t));
  Expr *vc=fe_type_vla_count(t);
  CV n=vc?ccast(c,c->u64,cbound(c,vc,false),as,at):cint(c,as,t->count,at);
  CV unit=cextent(c,t->base,as,at);
  if((c->m->sanitizer&AIR_SAN_UNDEFINED)&&as->bits==64)
    cir_ubsan_check(c->m,c->f,c->block,AIR_UB_SIZE_MUL,64,AIR_UB_UNSIGNED,n,unit,at);
  return cbinary(c,X_MUL,as,n,unit,at);
}

/* A mark belongs to each allocation's declaration, not just its compound
   statement. A backwards goto can cross the declaration in the same scope. */
static CRegion *cregion(CL *c,const Stmt *s,CRegion *parent){
  CRegion *r=fe_alloc(sizeof(*r));
  *r=(CRegion){.stmt=s,.parent=parent,.next=c->regions};
  c->regions=r;
  return r;
}
static CRegion *cscanregions(CL *c,const Stmt *s,CRegion *active){
  for(;s;s=s->next){
    if(s->kind==S_DECL&&s->var&&s->var->local&&s->var->kind==V_OBJECT&&(cvla(s->var->type)||fe_var_cleanup_fn(s->var))){
      active=cregion(c,s,active);
    }else if(s->kind==S_BLOCK){
      CRegion *end=cscanregions(c,s->body,active);
      if(!s->lexical_scope)active=end;
    }else if(s->kind==S_FOR){
      CRegion *inner=cscanregions(c,s->initial,active);
      cscanregions(c,s->body,inner);
    }else{
      if(s->kind==S_LABEL){
        CRegion *r=cregion(c,s,active);
        r->label=s->label;
      }
      CRegion *end=cscanregions(c,s->body,active);
      cscanregions(c,fe_stmt_other(s),active);
      if(s->kind==S_LABEL||s->kind==S_CASE||s->kind==S_DEFAULT)active=end;
    }
  }
  return active;
}
static bool chas_cleanup(const CL *c){
  for(const CRegion *r=c->active;r;r=r->parent){
    Var *v=fe_stmt_var(r->stmt);
    if(v&&fe_var_cleanup_fn(v))return true;
  }
  return false;
}
static void ccleanup_call(CL *c,Var *v,SrcLoc at){
  Var *fn=fe_var_cleanup_fn(v);
  Expr callee={.kind=X_VAR,.type=fn->type,.var=fn,.loc=at};
  Expr object={.kind=X_VAR,.type=v->type,.var=v,.loc=at};
  Expr pointer={.kind=X_ADDR,.type=fe_ptr(v->type),.a=&object,.loc=at};
  Expr call={.kind=X_CALL,.type=fn->type->base,.a=&callee,.b=&pointer,.loc=at};
  (void)ccall(c,&call);
}
static void cunwind(CL *c,CRegion *dest,SrcLoc at){
  CRegion *r=c->active;
  for(;r&&r!=dest;r=r->parent){}
  if(r!=dest)fe_error(at,"C IR jump enters a variable-length array or cleanup lifetime");
  if(c->ended)return;
  CV restore=0;
  for(r=c->active;r!=dest;r=r->parent){
    Var *v=fe_stmt_var(r->stmt);
    if(v&&fe_var_cleanup_fn(v)){
      /* Restore younger VLA regions before the callback but retain this
         object's storage until after its own callback returns. */
      if(restore)ci(c,(CirInst){.op=CIR_STACK_RESTORE,.a=restore,.loc=at});
      restore=0;ccleanup_call(c,v,at);
    }
    if(r->mark)restore=r->mark;
  }
  if(restore)ci(c,(CirInst){.op=CIR_STACK_RESTORE,.a=restore,.loc=at});
}
static void cclose(CL *c,CRegion *dest,SrcLoc at){
  cunwind(c,dest,at);
  c->active=dest;
}
static CRegion *center_lifetime(CL *c,const Stmt *s){
  CRegion *r=c->regions;
  for(;r&&r->stmt!=s;r=r->next){}
  if(!r)r=cregion(c,s,c->active);
  if(r->parent!=c->active)fe_error(s->loc,"C IR inconsistent automatic object scope");
  c->active=r;return r;
}
static CV cvla_object(CL *c,const Stmt *s,Type *t,CV *bytes){
  CRegion *r=center_lifetime(c,s);
  r->mark=ci(c,(CirInst){.op=CIR_STACK_SAVE,.type=cir_type(c->ptr),.loc=s->loc});
  *bytes=cextent(c,t,c->u64,s->loc);
  return ci(c,(CirInst){.op=CIR_VLA_ALLOC,.type=cir_type(c->ptr),.a=*bytes,.hi=t->align,.loc=s->loc});
}
