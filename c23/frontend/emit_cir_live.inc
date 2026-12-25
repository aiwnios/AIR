/* The backend need not implement instructions present only in unreachable
   static inline header definitions. Syntax and semantic diagnostics have
   already run for every definition. Keep block-scope static storage only
   when a live expression, relocation, assembler spelling, or explicit
   retention contract requires it. File-scope objects remain roots. */
typedef struct {
  Var *globals;
  Var **work,**named_data;
  size_t used,cap,nnamed;
  bool conservative;
  /* A dead arm was skipped but may emit assembler, so the conservative walk
   * has to be replayed for this function. */
  bool need_conservative;
} CReach;
static bool scoped_storage(const Var *v){
  return v&&v->kind==V_OBJECT&&v->block_static&&v->defined&&!v->external;
}
static void live_queue(CReach *r,Var *v){
  if(v->native_live)return;
  v->native_live=true;
  if(r->used==r->cap)fe_error(v->loc,"native definition reachability worklist overflow");
  r->work[r->used++]=v;
}
static void live_fn(CReach *r,Var *v) {
  if(v&&v->kind==V_FUNCTION&&v->body&&!v->inline_only)live_queue(r,v);
}
static void live_ref(CReach *r,Var *v){
  if(!v)return;
  if(scoped_storage(v))live_queue(r,v);
  else if(v->kind==V_OBJECT&&v->name&&r->nnamed){
    /* Distinct C declaration objects can denote the same explicitly
       selected ELF spelling. A file-scope extern is one such use. */
    const char *name=linkname(v);
    for(size_t i=0;i<r->nnamed;i++)
      if(!strcmp(linkname(r->named_data[i]),name))live_queue(r,r->named_data[i]);
  }else live_fn(r,v);
}
static bool asm_name_byte(unsigned char c) {
  return c>=128||(c>='A'&&c<='Z')||(c>='a'&&c<='z')||(c>='0'&&c<='9')||c=='_'||c=='.'||c=='$';
}
/* Whole-token GAS substitutions draw their spellings from arguments that
   can be scanned directly (including .irp's argument list). Conservatively
   keep unknown candidates if text can instead synthesize a new spelling. */
static bool asm_synthesizes_names(const char *s){
  if(strstr(s,".altmacro")||strstr(s,".irpc")||strstr(s,".include"))return true;
  for(const char *p=s;*p;p++){
    if(*p!='\\')continue;
    if(p>s&&asm_name_byte((unsigned char)p[-1]))return true;
    if(p[1]=='('&&p[2]==')'){
      if(asm_name_byte((unsigned char)p[3])||p[3]=='\\')return true;
      p+=2;continue;
    }
    if(p[1]=='@'||p[1]=='+'){
      if(asm_name_byte((unsigned char)p[2])||p[2]=='\\')return true;
      p++;continue;
    }
    if(!asm_name_byte((unsigned char)p[1]))return true;
    while(asm_name_byte((unsigned char)p[1]))p++;
    if(p[1]=='\\'){
      if(p[2]!='('||p[3]!=')'||asm_name_byte((unsigned char)p[4])||p[4]=='\\')return true;
      p+=3;
    }
  }
  return false;
}
static bool asm_spells_name(const char *text,const char *name){
  size_t n=strlen(name);
  for(const char *p=text;(p=strstr(p,name));p+=n){
    bool start=p==text||!asm_name_byte((unsigned char)p[-1])||
      (p[-1]=='$'&&(p==text+1||!asm_name_byte((unsigned char)p[-2])));
    if(start&&!asm_name_byte((unsigned char)p[n]))return true;
  }
  return false;
}
static void live_asm(CReach *r,const char *text) {
  if(!text||!*text)return;
  bool conservative=asm_synthesizes_names(text);
  for(Var *v=r->globals;v;v=v->next)if(!v->native_live&&
      ((v->kind==V_FUNCTION&&v->inline_hint&&v->internal)||scoped_storage(v))){
    if(conservative){live_ref(r,v);continue;}
    if(asm_spells_name(text,linkname(v)))live_ref(r,v);
  }
}
static void live_stmt(CReach *r,const Stmt *s);
static void live_expr(CReach *r,const Expr *e);
static bool live_may_emit_asm_stmt(const Stmt *s);
static bool live_may_emit_asm_expr(const Expr *e);
static void live_type(CReach *r,const Type *t) {
  for(;t&&(t->kind==TY_PTR||t->kind==TY_ARRAY||t->kind==TY_FN);t=t->base){
    Expr *to=fe_type_typeof_operand(t),*vc=fe_type_vla_count(t);
    if(to)live_expr(r,to);
    if(vc){
      if(!r->conservative&&live_may_emit_asm_expr(vc))r->need_conservative=true;
      live_expr(r,vc);
    }
  }
}
static void live_expr(CReach *r,const Expr *e) {
  for(;e;e=e->next){
    if(e->kind==X_VLA_COUNT){
      live_expr(r,e->a);live_expr(r,fe_type_typeof_operand(e->of_type));
      live_expr(r,fe_type_vla_count(e->of_type));
      continue;
    }
    if(cshort_plain(e)){
      live_expr(r,e->a);continue;
    }
    if(!r->conservative&&(e->kind==X_LAND||e->kind==X_LOR||e->kind==X_COND)){
      int a=cstatic_truth(e->a);
      live_expr(r,e->a);
      if(e->kind==X_COND){
        if(a!=0&&e->b!=e->a)live_expr(r,e->b);
        else if(live_may_emit_asm_expr(e->b))r->need_conservative=true;
        if(a!=1)live_expr(r,e->c);
        else if(live_may_emit_asm_expr(e->c))r->need_conservative=true;
      }else if(a!=(e->kind==X_LOR))live_expr(r,e->b);
      else if(live_may_emit_asm_expr(e->b))r->need_conservative=true;
      continue;
    }
    if(e->kind==X_PREFETCH)r->need_conservative=true;
    if(e->kind==X_CALL){
      CInlinePlan plan;
      if(cinline_plan(e,&plan)){
        r->need_conservative=true;
        live_expr(r,e->b);
        /* A direct, proven inlined call does not need an ELF function,
           but its asm/return still refer to ordinary source objects. */
        live_stmt(r,plan.fn->body);
        continue;
      }
    }
    if(e->kind==X_VAR||e->kind==X_LABEL_ADDR)live_ref(r,e->var);
    if(fe_expr_of_type(e))live_type(r,fe_expr_of_type(e));
    live_expr(r,e->a);live_expr(r,e->b);live_expr(r,fe_expr_c(e));
    if(fe_expr_statements(e))live_stmt(r,fe_expr_statements(e));
  }
}
/* A dead arm can nevertheless be entered through a label or switch case
   owned by an outer construct. Leave assembler reachability conservative. */
static bool live_alternate_entry(const Stmt *s,bool nested_switch){
  for(;s;s=s->next){
    if(s->kind==S_LABEL||s->kind==S_ASM||
       (!nested_switch&&(s->kind==S_CASE||s->kind==S_DEFAULT)))return true;
    if(live_alternate_entry(fe_stmt_initial(s),nested_switch)||
       live_alternate_entry(s->body,nested_switch||s->kind==S_SWITCH)||
       live_alternate_entry(fe_stmt_other(s),nested_switch))return true;
  }
  return false;
}
static void live_stmt(CReach *r,const Stmt *s) {
  for(;s;s=s->next){
    live_expr(r,s->expr);live_expr(r,fe_stmt_step(s));
    const Var *sv=fe_stmt_var(s);
    if(sv){
      if(fe_var_cleanup_fn(sv))live_ref(r,fe_var_cleanup_fn(sv));
      live_type(r,sv->type);
      if(!sv->block_static)live_expr(r,sv->initializer);
    }
    const FeAsm *as=fe_stmt_assembly(s);
    if(as){
      r->need_conservative=true;
      live_asm(r,as->text);
      for(FeAsmArg *a=as->inputs;a;a=a->next)live_expr(r,a->expr);
      for(FeAsmArg *a=as->outputs;a;a=a->next)live_expr(r,a->expr);
    }
    int truth=!r->conservative&&s->kind==S_IF?cstatic_truth(s->expr):-1;
    live_stmt(r,fe_stmt_initial(s));
    if(truth!=0||live_alternate_entry(s->body,false))live_stmt(r,s->body);
    else if(live_may_emit_asm_stmt(s->body))r->need_conservative=true;
    const Stmt *other=fe_stmt_other(s);
    if(truth!=1||live_alternate_entry(other,false))live_stmt(r,other);
    else if(live_may_emit_asm_stmt(other))r->need_conservative=true;
  }
}
static bool live_may_emit_asm_stmt(const Stmt *s);
static bool live_may_emit_asm_expr(const Expr *e);
static bool live_may_emit_asm_type(const Type *t){
  for(;t&&(t->kind==TY_ARRAY||t->kind==TY_PTR||t->kind==TY_FN);t=t->base)
    if(live_may_emit_asm_expr(fe_type_vla_count(t)))return true;
  return false;
}
static bool live_may_emit_asm_expr(const Expr *e){
  for(;e;e=e->next){
    CInlinePlan plan;
    if(e->kind==X_PREFETCH||(e->kind==X_CALL&&cinline_plan(e,&plan))||
       live_may_emit_asm_type(fe_expr_of_type(e))||live_may_emit_asm_stmt(fe_expr_statements(e))||
       live_may_emit_asm_expr(e->a)||(e->b!=e->a&&live_may_emit_asm_expr(e->b))||
       live_may_emit_asm_expr(fe_expr_c(e)))return true;
  }
  return false;
}
static bool live_may_emit_asm_stmt(const Stmt *s){
  for(;s;s=s->next){
    const Var *sv=fe_stmt_var(s);
    if(fe_stmt_assembly(s)||live_may_emit_asm_expr(s->expr)||live_may_emit_asm_expr(fe_stmt_step(s))||
      (sv&&(live_may_emit_asm_type(sv->type)||live_may_emit_asm_expr(sv->initializer)))||
      live_may_emit_asm_stmt(fe_stmt_initial(s))||live_may_emit_asm_stmt(s->body)||live_may_emit_asm_stmt(fe_stmt_other(s)))return true;
  }
  return false;
}
static void live_definitions(Var *globals) {
  CReach r={.globals=globals};
  size_t named=0;
  for(Var *v=globals;v;v=v->next)if((v->kind==V_FUNCTION&&v->body)||scoped_storage(v)){
    r.cap++;v->native_live=false;
    if(scoped_storage(v)&&fe_var_asm_name(v))named++;
  }
  r.work=r.cap?fe_alloc(r.cap*sizeof *r.work):NULL;
  r.named_data=named?fe_alloc(named*sizeof *r.named_data):NULL;
  if(named)for(Var *v=globals;v;v=v->next)
    if(scoped_storage(v)&&fe_var_asm_name(v))r.named_data[r.nnamed++]=v;
  for(Var *v=globals;v;v=v->next){
    live_ref(&r,fe_var_link_alias(v));
    const FeAttrs *va=fe_var_attrs(v);
    if(v->kind==V_FUNCTION){
      if(!fe_var_lexical_owner(v)&&(!v->internal||!v->inline_hint||(va&&(va->used||va->retain||va->ctor_priority||va->dtor_priority))))live_fn(&r,v);
    }else if(v->kind==V_MODULE_ASM)live_asm(&r,v->initializer->str_bytes);
    else if(scoped_storage(v)){
      /* A chosen ELF section can itself be a linker-visible use. */
      if(va&&(va->used||va->retain||va->section))live_queue(&r,v);
    }else if(v->kind==V_OBJECT&&v->defined&&!v->external)
      live_expr(&r,v->initializer);
  }
  for(size_t i=0;i<r.used;i++){
    Var *v=r.work[i];
    if(v->kind==V_OBJECT){
      /* A live object carries its own relocation dependencies. */
      r.conservative=true;live_expr(&r,v->initializer);continue;
    }
    Type *ft=fe_var_definition_type(v);
    /* If CIR lowering must retain unreachable assembler fragments, that
       function's AST liveness must also retain otherwise dead references.
       Rather than pre-scanning the whole body, walk once and replay the walk
       conservatively only if a skipped arm turned out to contain assembler
       (the replay marks a superset, so the final reachability is identical). */
    r.conservative=false;
    r.need_conservative=false;
    for(Var *p=ft->params;p&&!r.conservative;p=p->next)
      r.conservative=live_may_emit_asm_type(fe_var_declared_param_type(p));
    for(Var *p=ft->params;p;p=p->next)
      live_type(&r,fe_var_declared_param_type(p));
    clocal_truth(v);
    cinline_aliases(v);
    live_stmt(&r,v->body);
    if(r.need_conservative&&!r.conservative){
      r.conservative=true;
      for(Var *p=ft->params;p;p=p->next)
        live_type(&r,fe_var_declared_param_type(p));
      live_stmt(&r,v->body);
    }
  }
}
