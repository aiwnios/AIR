/* Raw authored jumps are not allowed to skip C operand setup or the register
 * allocator's state. A bounded linking pass recognizes function-local tail
 * jumps into an entry anchor. Translate the edge to CIR and transport only
 * proven physical live-ins through fixed homes. The ordinary C path remains
 * a separate fragment: its ambient machine register semantics are unchanged.
 *
 * A second bounded case is physical register handoff between adjacent asm
 * statements in the same C statement list; neither a C label nor a statement
 * with possibly observable effects can intervene. */
enum { CROSS_LIMIT=128, CROSS_REGS=16 };
struct CAsmLink {
  const Stmt *s;
  CAsmLink *next,*prev_linear,*target;
  const char *anchor,*tail_name,*cut_start,*cut_end;
  const char *body,*normal_body;
  AsmRegisterEffects eff;
  unsigned input,output,normal_input;
  CB ingress;
  bool analyzed,selected;
};
typedef struct {
  CAsmLink *head,*last,**tail;
  size_t count;
  bool unsafe;
} CrossScan;

static bool cross_space(char c){return c==' '||c=='\t'||c=='\r';}
static bool cross_letter(char c){
  return (c>='a'&&c<='z')||(c>='A'&&c<='Z')||c=='_'||c=='.'||c=='$';
}
static bool cross_name_byte(char c){return cross_letter(c)||(c>='0'&&c<='9');}
static const char *cross_skip(const char *p,const char *end){
  while(p<end&&cross_space(*p))p++;
  return p;
}
static const char *cross_trim(const char *p,const char *end){
  while(end>p&&cross_space(end[-1]))end--;
  return end;
}
static bool cross_token(const char *p,const char *end,const char *word){
  return (size_t)(end-p)==strlen(word)&&!memcmp(p,word,(size_t)(end-p));
}
static void cross_expr(CrossScan *d,const Expr *e);
static void cross_scan(CrossScan *d,const Stmt *s,bool nested_expr){
  CAsmLink *prev=NULL;
  for(;s&&!d->unsafe;s=s->next){
    if(s->kind==S_ASM){
      if(nested_expr||d->count==CROSS_LIMIT){d->unsafe=true;return;}
      CAsmLink *r=fe_alloc(sizeof *r);
      *r=(CAsmLink){.s=s,.prev_linear=prev};
      *d->tail=r;d->tail=&r->next;d->last=r;d->count++;prev=r;
    }else prev=NULL;
    cross_expr(d,s->expr);cross_expr(d,fe_stmt_step(s));
    const Var *sv=fe_stmt_var(s);
    if(sv){if(p_is_vm(sv->type)){d->unsafe=true;return;}
      cross_expr(d,sv->initializer);}
    const FeAsm *as=fe_stmt_assembly(s);
    if(as){
      for(const FeAsmArg *a=as->outputs;a;a=a->next)cross_expr(d,a->expr);
      for(const FeAsmArg *a=as->inputs;a;a=a->next)cross_expr(d,a->expr);
    }
    cross_scan(d,fe_stmt_initial(s),nested_expr);
    cross_scan(d,s->body,nested_expr);cross_scan(d,fe_stmt_other(s),nested_expr);
    /* C labels wrap their first statement in the AST. Once that exact
       asm executes, its following unlabeled sibling is still adjacent. */
    const Stmt *l=s;
    while(l&&(l->kind==S_CASE||l->kind==S_DEFAULT||l->kind==S_LABEL)&&
          l->body&&!l->body->next)l=l->body;
    if(l!=s&&d->last&&d->last->s==l)prev=d->last;
  }
}
static void cross_expr(CrossScan *d,const Expr *e){
  for(;e&&!d->unsafe;e=e->next){
    if(fe_expr_statements(e))cross_scan(d,fe_expr_statements(e),true);
    cross_expr(d,e->a);cross_expr(d,e->b);cross_expr(d,fe_expr_c(e));
  }
}
static bool cross_placeholders(const FeAsm *a){
  if(!a->extended)return true;
  /* Added state operands must not make a previously invalid authored
     placeholder valid. There is at most one original operand. */
  for(const char *p=a->text;*p;p++){
    if(*p!='%')continue;
    if(p[1]=='%'){p++;continue;}
    if(!a->outputs)return false;
    if(p[1]=='0'&&!(p[2]>='0'&&p[2]<='9')){p++;continue;}
    if(p[1]=='['&&a->outputs->name){
      const char *end=strchr(p+2,']');
      if(end&&cross_token(p+2,end,a->outputs->name)){p=end;continue;}
    }
    return false;
  }
  return true;
}
static bool cross_asm_operands(const FeAsm *a){
  if(a->labels.len||a->inputs||!cross_placeholders(a))return false;
  /* Synthetic GPR operands append after all authored operands, so existing
     numeric placeholders are unchanged. This bounded form admits one
     frame object output, not authored register constraints or side effects. */
  const FeAsmArg *o=a->outputs;
  if(o&&(o->next||strcmp(o->constraint,"=m")||o->expr->kind!=X_VAR||
     !o->expr->var->local||o->expr->type->is_atomic||o->expr->type->is_volatile||
     o->expr->type->size>8||p_is_vm(o->expr->type)))return false;
  for(size_t i=0;i<a->clobbers.len;i++)
    if(strcmp(a->clobbers.data[i],"cc")&&strcmp(a->clobbers.data[i],"memory"))return false;
  return true;
}
static void cross_text(CAsmLink *r){
  const FeAsm *a=r->s->assembly;
  r->body=a->text;
  if(!cross_asm_operands(a)||strpbrk(a->text,"\\#"))return;
  /* Inspect a flat, unquoted statement stream. Section names can be quoted,
     but a semicolon inside quoted text is not a statement delimiter. */
  const char *count=r->body,*first=NULL,*first_end=NULL,*last=NULL,*last_end=NULL;
  while(*count){
    const char *p=count;bool quoted=false;
    while(*count&&(quoted||(*count!=';'&&*count!='\n'))){
      if(*count=='"')quoted=!quoted;
      count++;
    }
    if(quoted)return;
    const char *end=cross_trim(p,count);p=cross_skip(p,end);
    if(p<end){
      if(!first&&!cross_token(p,end,".text")){first=p;first_end=end;}
      last=p;last_end=end;
    }
    if(*count)count++;
  }
  if(!first||!last)return;
  bool set_directive=first_end-first>4&&!memcmp(first,".set",4)&&cross_space(first[4]);
  const char *name=set_directive?cross_skip(first+4,first_end):first;
  if(name<first_end&&cross_letter(*name)&&*name!='.'){
    const char *p=name;
    while(p<first_end&&cross_name_byte(*p))p++;
    const char *name_end=p;
    p=cross_skip(p,first_end);
    if(p<first_end&&*p==(set_directive?',':'=')){
      p=cross_skip(p+1,first_end);
      if(cross_token(p,first_end,".")){
        r->anchor=fe_copy(name,(size_t)(name_end-name));
        r->cut_start=first;r->cut_end=first_end;
        if(set_directive){
          /* For this proven entry-only symbol, GAS's two spellings are
             equivalent. Keep its ordinary address in the source stream. */
          size_t pre=(size_t)(first-a->text),n=(size_t)(name_end-name),rest=strlen(first_end);
          char *copy=fe_alloc(pre+n+2+rest+1);
          memcpy(copy,a->text,pre);memcpy(copy+pre,name,n);
          memcpy(copy+pre+n,"=.",2);memcpy(copy+pre+n+2,first_end,rest+1);
          r->normal_body=copy;
        }
      }
    }
  }
  if(last_end-last>3&&!memcmp(last,"jmp",3)&&cross_space(last[3])){
    const char *name=cross_skip(last+3,last_end),*p=name;
    if(p<last_end&&cross_letter(*p)&&*p!='.'){
      while(p<last_end&&cross_name_byte(*p))p++;
      if(p==last_end&&!r->anchor){
        r->tail_name=fe_copy(name,(size_t)(p-name));r->cut_start=last;r->cut_end=last_end;
      }
    }
  }
  if(r->cut_start){
    size_t pre=(size_t)(r->cut_start-a->text),rest=strlen(r->cut_end);
    char *copy=fe_alloc(pre+rest+1);memcpy(copy,a->text,pre);memcpy(copy+pre,r->cut_end,rest+1);
    r->body=copy;
  }
}
static size_t cross_refs(const char *text,const char *name){
  size_t n=strlen(name),count=0;
  for(const char *p=text;(p=strstr(p,name));p+=n)
    if((p==text||!cross_name_byte(p[-1]))&&!cross_name_byte(p[n]))count++;
  return count;
}
static bool cross_analyze(CAsmLink *r){
  if(!r->analyzed){
    const FeAsm *a=r->s->assembly;
    r->analyzed=cross_asm_operands(a)&&
      fe_asm_register_effects(r->body,a->extended,&r->eff)&&
      !((r->eff.inputs|r->eff.writes)&((1u<<4)|(1u<<5)));
  }
  return r->analyzed;
}
static bool cross_other_expr(const Expr *,const char *);
static bool cross_other_use(const Stmt *s,const char *name){
  for(;s;s=s->next){
    const FeAsm *as=fe_stmt_assembly(s);
    if(as){
      if(cross_refs(as->text,name))return true;
      for(const FeAsmArg *a=as->inputs;a;a=a->next)
        if(cross_other_expr(a->expr,name))return true;
      for(const FeAsmArg *a=as->outputs;a;a=a->next)
        if(cross_other_expr(a->expr,name))return true;
    }
    const Var *sv=fe_stmt_var(s);
    if(cross_other_expr(s->expr,name)||cross_other_expr(fe_stmt_step(s),name)||
       (sv&&cross_other_expr(sv->initializer,name))||
       cross_other_use(fe_stmt_initial(s),name)||cross_other_use(s->body,name)||
       cross_other_use(fe_stmt_other(s),name))return true;
  }
  return false;
}
static bool cross_other_expr(const Expr *e,const char *name){
  for(;e;e=e->next)
    if(cross_other_use(fe_expr_statements(e),name)||cross_other_expr(e->a,name)||
       cross_other_expr(e->b,name)||cross_other_expr(fe_expr_c(e),name))return true;
  return false;
}
static void cplan_cross_asm(CL *c,const Stmt *s,const Var *globals){
  Type *ft=fe_var_definition_type(c->fn);
  for(const Var *v=ft->params;v;v=v->next)
    if(p_is_vm(fe_var_declared_param_type(v)))return;
  CrossScan d={0};d.tail=&d.head;
  cross_scan(&d,s,false);
  if(d.unsafe||d.count<2)return;
  for(CAsmLink *r=d.head;r;r=r->next)cross_text(r);
  for(CAsmLink *dest=d.head;dest;dest=dest->next){
    if(!dest->anchor)continue;
    /* The only users of this entry name must be its definition and one or
       more exact recognized tail jumps, with no module-level reference. */
    bool valid=true;size_t incoming=0;
    for(const Var *v=globals;valid&&v;v=v->next){
      if(v->kind==V_MODULE_ASM&&cross_refs(v->initializer->str_bytes,dest->anchor))valid=false;
      if(v!=c->fn&&v->kind==V_FUNCTION&&v->body&&cross_other_use(v->body,dest->anchor))valid=false;
    }
    for(CAsmLink *r=d.head;valid&&r;r=r->next){
      bool source=r->tail_name&&!strcmp(r->tail_name,dest->anchor);
      size_t refs=cross_refs(r->s->assembly->text,dest->anchor);
      if(refs!=(size_t)(r==dest||source))valid=false;
      if(source){
        if(!cross_analyze(dest)||!cross_analyze(r)||r->eff.inputs||
           (dest->eff.inputs&~r->eff.writes)||r->target)valid=false;
        else incoming++;
      }
    }
    if(!valid||!incoming)continue;
    dest->selected=true;dest->input=dest->eff.inputs;
    dest->ingress=cblock(c);c->cross_named=true;
    for(CAsmLink *r=d.head;r;r=r->next)
      if(r->tail_name&&!strcmp(r->tail_name,dest->anchor)){
        r->target=dest;r->selected=true;r->output=dest->input;
      }
  }
  for(CAsmLink *r=d.head;r;r=r->next){
    CAsmLink *p=r->prev_linear;
    if(!p||p->anchor||p->tail_name||(r->anchor&&!r->ingress)||r->tail_name||
       !cross_analyze(p)||!cross_analyze(r)||!r->eff.inputs||
       (p->eff.inputs&~p->input)||(r->eff.inputs&~p->eff.writes))continue;
    p->output|=r->eff.inputs;
    /* An entry anchor can also be reached by ordinary C fallthrough. If
       a consecutive fragment explicitly defines that path's physical
       inputs, give the ordinary variant the same typed handoff. */
    if(r->ingress)r->normal_input=r->eff.inputs;
    else r->input=r->eff.inputs;
    p->selected=r->selected=true;
  }
  unsigned homes=0;
  for(CAsmLink *r=d.head;r;r=r->next)if(r->selected){
    homes|=r->input|r->output|r->normal_input;c->crossasm=d.head;
  }
  for(unsigned r=0;r<CROSS_REGS;r++)if(homes&(1u<<r))
    c->cross_home[r]=ctmp(c,c->u64,s->loc);
}
static bool cross_asm_statement(CL *c,const Stmt *s){
  CAsmLink *r=c->crossasm;
  while(r&&r->s->assembly!=s->assembly)r=r->next;
  if(!r||!r->selected)return false;
  if(r->ingress){
    CB after=cblock(c);
    (void)casm_full(c,s,NULL,r->normal_body,r->normal_input,0,r->eff.writes);
    cjump(c,after,s->loc);cplace(c,r->ingress,s->loc);
    (void)casm_full(c,s,NULL,r->body,r->input,r->output,r->eff.writes);
    cjump(c,after,s->loc);cplace(c,after,s->loc);
  }else{
    (void)casm_full(c,s,NULL,r->body,r->input,r->output,r->eff.writes);
    if(r->target)cjump(c,r->target->ingress,s->loc);
  }
  return true;
}
