/* Prove a single callback target for a private parameter, without cloning
   its owner or changing the ABI. Track only plain calls and forwarding.
   Any other reference to the owner or the parameter invalidates the proof. */
enum { CCALLBACK_SLOTS=64, CCALLBACK_INPUTS=16, CCALLBACK_DEPTH=4, CCALLBACK_NODES=65536 };
typedef struct {
  const Var *param,*target,*inputs[CCALLBACK_INPUTS];
  unsigned count,depth;
  bool invalid;
} CCallback;
struct CCallbacks {
  CCallback slots[CCALLBACK_SLOTS];
  unsigned nodes,nesting,count;
};

static bool ccallback_private(const Var *v){
  if(v->kind!=V_FUNCTION||!v->internal||!v->native_live||!v->body||v->inline_only||v->lexical_owner||
     v->has_nested||v->asm_name||v->link_alias||cnoipa(v)||v->x64_isa||
     (v->attrs&&(v->attrs->weak||v->attrs->alias||v->attrs->used||v->attrs->retain||
                 v->attrs->section||v->attrs->returns_twice)))return false;
  const Type *ft=v->definition_type?v->definition_type:v->type;
  return ft->prototype&&!ft->vararg&&!ft->old_style&&!ft->ms_abi;
}
static bool ccallback_pointer(const Type *t){
  return t->kind==TY_PTR&&t->base->kind==TY_FN;
}
static CCallback *ccallback_slot(CCallbacks *c,const Var *v){
  if(!c||!ccallback_pointer(v->type))return NULL;
  for(unsigned i=0;i<c->count;i++)if(c->slots[i].param==v)return &c->slots[i];
  return NULL;
}
static void ccallback_escape(CCallbacks *c,const Var *v){
  if(!v)return;
  if(v->kind==V_FUNCTION){
    for(unsigned i=0;i<c->count;i++)
      if(c->slots[i].param->lexical_owner==v)c->slots[i].invalid=true;
  }else{
    CCallback *p=ccallback_slot(c,v);
    if(p)p->invalid=true;
  }
}
/* Strip only function decay and compatible prototype conversions. In
   particular, &parameter is an escape, not a forwarded callback. */
static const Var *ccallback_value(const Expr *e){
  if(!ccallback_pointer(e->type))return NULL;
  Type *ft=e->type->base;
  if(!ft->prototype||ft->vararg||ft->old_style||ft->ms_abi)return NULL;
  while(e->kind==X_CAST&&!e->of_type&&ccallback_pointer(e->type)&&
        fe_types_compatible(ft,e->type->base,false))e=e->a;
  if(e->kind==X_ADDR&&e->a->type->kind==TY_FN)e=e->a;
  if(e->kind!=X_VAR)return NULL;
  Type *t=e->var->type;
  if(ccallback_pointer(t))t=t->base;
  return t->kind==TY_FN&&fe_types_compatible(ft,t,false)?e->var:NULL;
}
/* An exhausted scan is not evidence that remaining calls agree. Fail
   closed for the whole TU, including deeply nested/shared AST recipes. */
static bool ccallback_enter(CCallbacks *c){
  if(!c->nodes||c->nesting>=128){c->nodes=0;return false;}
  --c->nodes;++c->nesting;return true;
}
static void ccallback_one(CCallbacks *,const Expr *,const Var *);
static void ccallback_expr(CCallbacks *c,const Expr *e,const Var *fn){
  for(;e&&c->nodes;e=e->next)ccallback_one(c,e,fn);
}
static void ccallback_stmt(CCallbacks *,const Stmt *,const Var *);
static void ccallback_type(CCallbacks *c,const Type *t,const Var *fn){
  for(;t&&(t->kind==TY_PTR||t->kind==TY_ARRAY||t->kind==TY_FN);t=t->base){
    ccallback_expr(c,t->typeof_operand,fn);
    ccallback_expr(c,t->vla_count,fn);
  }
}
static void ccallback_call(CCallbacks *c,const Expr *e,const Var *fn){
  const Var *callee=ccallback_value(e->a);
  if(!callee||!fn||cnoipa(fn)||callee==fn){
    ccallback_expr(c,e->a,fn);
    ccallback_expr(c,e->b,fn);
    return;
  }
  /* Calling a tracked parameter does not expose its storage. In contrast,
     if a private owner is used anywhere except as the callee of an
     understood direct call, ccallback_one invalidates all its slots. */
  const Var *param=NULL;
  if(callee->kind==V_FUNCTION&&ccallback_private(callee)){
    Type *ft=callee->definition_type?callee->definition_type:callee->type;
    if(fe_types_compatible(e->a->type->base,ft,false))param=ft->params;
    else ccallback_escape(c,callee);
  }
  for(const Expr *a=e->b;a;a=a->next){
    CCallback *p=param?ccallback_slot(c,param):NULL;
    const Var *v=p?ccallback_value(a):NULL;
    if(p){
      if(!v||p->count==CCALLBACK_INPUTS)p->invalid=true;
      else p->inputs[p->count++]=v;
    }
    if(!v||v->kind==V_FUNCTION)ccallback_one(c,a,fn);
    if(param)param=param->next;
  }
  if(param)ccallback_escape(c,callee);
}
static void ccallback_one(CCallbacks *c,const Expr *e,const Var *fn){
  if(!ccallback_enter(c))return;
  if(e->kind==X_CALL){ccallback_call(c,e,fn);--c->nesting;return;}
  if(e->kind==X_VAR)ccallback_escape(c,e->var);
  ccallback_type(c,fe_expr_of_type(e),fn);
  ccallback_expr(c,e->a,fn);
  if(e->b!=e->a)ccallback_expr(c,e->b,fn);
  ccallback_expr(c,fe_expr_c(e),fn);
  ccallback_stmt(c,fe_expr_statements(e),fn);
  --c->nesting;
}
static void ccallback_stmt(CCallbacks *c,const Stmt *s,const Var *fn){
  for(;s&&c->nodes;s=s->next){
    if(!ccallback_enter(c))return;
    if(s->assembly){
      if(*s->assembly->text){c->nodes=0;--c->nesting;return;}
      for(const FeAsmArg *a=s->assembly->inputs;a;a=a->next)ccallback_expr(c,a->expr,fn);
      for(const FeAsmArg *a=s->assembly->outputs;a;a=a->next)ccallback_expr(c,a->expr,fn);
    }
    if(s->var){
      ccallback_escape(c,s->var->cleanup_fn);
      ccallback_type(c,s->var->type,fn);
      ccallback_expr(c,s->var->initializer,fn);
    }
    ccallback_expr(c,s->expr,fn);
    ccallback_expr(c,s->step,fn);
    ccallback_stmt(c,s->initial,fn);
    ccallback_stmt(c,s->body,fn);
    ccallback_stmt(c,s->other,fn);
    --c->nesting;
  }
}
static CCallbacks *ccallbacks(Var *globals){
  CCallbacks *c=NULL;
  for(const Var *f=globals;f;f=f->next){
    if(f->kind==V_MODULE_ASM){free(c);return NULL;}
    if(!ccallback_private(f))continue;
    const Type *ft=f->definition_type?f->definition_type:f->type;
    for(const Var *p=ft->params;p;p=p->next)if(ccallback_pointer(p->type)&&cinline_cfg_local(p,f)){
      if(!c)c=fe_alloc(sizeof *c);
      if(c->count==CCALLBACK_SLOTS){free(c);return NULL;}
      c->slots[c->count++].param=p;
    }
  }
  if(!c)return NULL;
  c->nodes=CCALLBACK_NODES;
  for(const Var *v=globals;v&&c->nodes;v=v->next){
    ccallback_escape(c,v->link_alias);
    if(v->asm_name)for(unsigned j=0;j<c->count;j++)
      if(!strcmp(v->asm_name,c->slots[j].param->lexical_owner->name))c->slots[j].invalid=true;
    ccallback_expr(c,v->initializer,NULL);
    if(!v->body)continue;
    const Type *ft=v->definition_type?v->definition_type:v->type;
    for(const Var *p=ft->params;p;p=p->next)
      ccallback_type(c,p->declared_param_type?p->declared_param_type:p->type,v);
    ccallback_stmt(c,v->body,v);
  }
  if(!c->nodes){free(c);return NULL;}
  /* Resolve only after ALL incoming edges are known. A cycle or unknown
     source never acquires an initial fact. */
  for(unsigned round=1;round<=CCALLBACK_DEPTH;round++){
    bool changed=false;
    for(unsigned i=0;i<c->count;i++){
      CCallback *p=&c->slots[i];
      if(p->invalid||p->target||!p->count)continue;
      const Var *target=NULL;
      for(unsigned j=0;j<p->count;j++){
        const Var *v=p->inputs[j];
        CCallback *src=ccallback_slot(c,v);
        if(src)v=src->depth<round?src->target:NULL;
        if(!v||!ccallback_private(v)||v==p->param->lexical_owner||(target&&target!=v)){
          target=NULL;break;
        }
        target=v;
      }
      if(target){p->target=target;p->depth=round;changed=true;}
    }
    if(!changed)break;
  }
  return c;
}
