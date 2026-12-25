/* Config-dependent flags are often stored in a local before a branch.
   Infer only zero/nonzero when a top-level write dominates every read and
   all direct writes have the same truth. Never remove any expression. */
static bool live_alternate_entry(const Stmt *,bool);
static bool ctvar(const Var *v){
  return v&&v->kind==V_OBJECT&&v->local&&!fe_var_capture_slot(v)&&!fe_var_register_name(v)&&fe_is_integer(v->type)&&
    !v->type->is_volatile&&!v->type->is_atomic;
}
static void ctwrite(Var *v,const Expr *value,bool dominates){
  if(!ctvar(v))return;
  if(dominates&&!v->truth_seen){
    /* All prior writes are superseded before any observable use. The
       caller has checked that the RHS does not itself use this value. */
    v->truth_writes=0;v->truth_dominated=true;
  }
  int t=cstatic_truth(value);
  v->truth_writes|=t<0?3:1u<<t;
}
/* Compound assignment stores the converted binary result, not its RHS.
   A zero AND mask is independent of the old value and of narrowing;
   otherwise treat the read/modify/write as unknown. */
static const Expr *ctstored(const Expr *e){
  if(!e->integer)return e->b;
  return e->integer==X_AND&&p_is_ice(e->b)&&cstatic_truth(e->b)==0?e->b:NULL;
}
static void ctstmt(const Stmt *,bool,bool *);
static void ctexpr(const Expr *,bool,bool *);
static void cttype(const Type *t,bool *jump){
  for(;t&&(t->kind==TY_PTR||t->kind==TY_ARRAY||t->kind==TY_FN);t=t->base){
    /* Native type capture evaluates a typeof VM operand before its array
       bound. Its reads, writes and escapes constrain local truth as well. */
    Expr *to=fe_type_typeof_operand(t),*vc=fe_type_vla_count(t);
    if(to)ctexpr(to,false,jump);
    if(vc)ctexpr(vc,false,jump);
  }
}
static void ctexpr(const Expr *e,bool escape,bool *jump){
  for(;e;e=e->next){
    if(e->kind==X_VAR&&ctvar(e->var)){
      e->var->truth_seen=true;
      if(escape)e->var->truth_writes=3;
    }
    bool write=e->kind==X_ASSIGN,update=e->kind==X_PREINC||e->kind==X_POSTINC||
      e->kind==X_PREDEC||e->kind==X_POSTDEC;
    if(write&&e->a->kind==X_VAR)ctwrite(e->a->var,ctstored(e),false);
    if(fe_expr_of_type(e))cttype(fe_expr_of_type(e),jump);
    ctexpr(e->a,escape||e->kind==X_ADDR||update,jump);
    if(e->b!=e->a)ctexpr(e->b,escape,jump);
    ctexpr(fe_expr_c(e),escape,jump);
    ctstmt(fe_expr_statements(e),false,jump);
  }
}
static void ctstmt(const Stmt *s,bool top,bool *jump){
  for(;s;s=s->next){
    const FeAsm *as=fe_stmt_assembly(s);
    if(s->kind==S_GOTO||(as&&as->labels.len))*jump=true;
    Var *v=fe_stmt_var(s);
    if(v){
      cttype(v->type,jump);
      if(v->initializer){
        ctexpr(v->initializer,false,jump);
        ctwrite(v,v->initializer,top&&!*jump);
      }
    }
    const Expr *e=s->expr;
    if(top&&!*jump&&s->kind==S_EXPR&&e&&e->kind==X_ASSIGN&&e->a->kind==X_VAR){
      /* A read on the RHS precedes the assignment. */
      ctexpr(e->b,false,jump);
      ctwrite(e->a->var,ctstored(e),!*jump);
      /* A direct name on the LHS cannot alias any other object. */
      ctexpr(e->a,false,jump);
    }else ctexpr(e,false,jump);
    ctexpr(fe_stmt_step(s),false,jump);
    if(as){
      for(const FeAsmArg *a=as->inputs;a;a=a->next)ctexpr(a->expr,true,jump);
      for(const FeAsmArg *a=as->outputs;a;a=a->next)ctexpr(a->expr,true,jump);
    }
    ctstmt(fe_stmt_initial(s),false,jump);
    int arm=s->kind==S_IF?cstatic_truth(s->expr):-1;
    if(arm!=0||live_alternate_entry(s->body,false))
      ctstmt(s->body,top&&s->kind==S_BLOCK&&!s->lexical_scope,jump);
    const Stmt *other=fe_stmt_other(s);
    if(arm!=1||live_alternate_entry(other,false))ctstmt(other,false,jump);
  }
}
static void clocal_truth(const Var *fn){
  if(!fn->body||fn->body->kind!=S_BLOCK)return;
  Type *ft=fe_var_definition_type(fn);
  Var *lists[]={fn->locals,ft->params};
  if(!lists[0]&&!lists[1])return;
  for(unsigned n=0;n<3;n++){
    bool changed=false,jump=false;
    for(unsigned i=0;i<2;i++)for(Var *v=lists[i];v;v=v->next){
      v->truth_writes=i?3:0;v->truth_seen=false;v->truth_dominated=false;
    }
    for(Var *v=ft->params;v;v=v->next)
      cttype(fe_var_declared_param_type(v),&jump);
    ctstmt(fn->body->body,true,&jump);
    for(unsigned i=0;i<2;i++)for(Var *v=lists[i];v;v=v->next)
      if(!v->native_truth&&v->truth_dominated&&(v->truth_writes==1||v->truth_writes==2)){
        v->native_truth=v->truth_writes;changed=true;
      }
    if(!changed)break;
  }
}
