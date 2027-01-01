/* Source control flow is dispatched using C-specific values. The native
 * adapter alone decides how CIR's two successors map to machine branches. */
static void cstmt(CL *c,const Stmt *s);
static CB cuser(CL *c,const char *name,int def,SrcLoc at){
  CLabel *l=c->labels;
  while(l&&strcmp(l->name,name))l=l->next;
  if(!l){l=fe_alloc(sizeof(*l));*l=(CLabel){.name=name,.block=cblock(c),.next=c->labels};c->labels=l;}
  if(def){if(l->defined)fe_error(at,"duplicate label %s",name);l->defined=true;}return l->block;
}
static void cgoto_label(CL *c,const char *label,SrcLoc at){
  CRegion *dest=c->regions;
  for(;dest&&(!dest->label||strcmp(dest->label,label));dest=dest->next){}
  if(!dest)fe_error(at,"undefined label %s",label);
  cunwind(c,dest->parent,at);
  cjump(c,cuser(c,label,0,at),at);
}
static void casm_statement(CL *c,const Stmt *s){
  if(cross_asm_statement(c,s))return;
  CV which=casm(c,s);
  const Strs *labels=&s->assembly->labels;
  /* Introduce ordinary CIR blocks instead of letting opaque machine code
     jump past output writeback, scope teardown, or AIR's allocator state. */
  for(size_t n=0;n<labels->len;n++){
    CB taken=cblock(c),next=cblock(c);
    CV index=cint(c,fe_integer(32,true,3),n+1,s->loc);
    cbranch(c,cequal(c,c->sint,which,index,s->loc),taken,next,s->loc);
    cplace(c,taken,s->loc);
    cgoto_label(c,labels->data[n],s->loc);
    cplace(c,next,s->loc);
  }
}
/* Only share direct integer literal returns with the same conversion. In
   particular an explicit cast may capture VLA bounds and cannot be skipped. */
static const Expr *ccase_literal(const Stmt *body, const Type *result){
  if(!body||body->kind!=S_RETURN||body->next)return NULL;
  const Expr *e=body->expr;
  if(!e||e->type!=result)return NULL;
  if(e->kind==X_CAST&&!e->of_type&&!e->posit_bits)e=e->a;
  return e->kind==X_INT&&e->type->kind==TY_INT&&e->type->bits<=64?e:NULL;
}
enum { C_RETURN_BUCKETS=64 };
static void ccases(CL *c,const Stmt *s,CSwitch *w,CCase **returns){
  for(;s;s=s->next){if(s->kind==S_SWITCH)continue;
    if(s->kind==S_CASE||s->kind==S_DEFAULT){
      CCase *x=fe_alloc(sizeof(*x));
      x->s=s;x->next=w->cases;w->cases=x;
      if(s->kind==S_DEFAULT){if(w->def)fe_error(s->loc,"duplicate default");w->def=x;}
      const Type *result=c->fn->type->base;
      const Expr *e=returns?ccase_literal(s->body,result):NULL;
      if(e){
        /* Bounded work even for large sparse switches. A collision simply
           misses an optimization. Keep the original dispatch order. */
        CCase **slot=&returns[e->integer % C_RETURN_BUCKETS];
        const Expr *prev=*slot?ccase_literal((*slot)->s->body,result):NULL;
        if(prev&&prev->integer==e->integer&&prev->type->bits==e->type->bits&&
           prev->type->uns==e->type->uns){
          x->block=(*slot)->block;x->shared_return=true;
        }else *slot=x;
      }
      if(!x->shared_return)x->block=cblock(c);
    }
    ccases(c,s->body,w,returns);ccases(c,fe_stmt_other(s),w,returns);
  }
}
/* Keep the scratch table off the recursive cstmt stack. */
static __attribute__((noinline)) void ccollect_cases(CL *c,const Stmt *body,CSwitch *w){
  Type *result=c->fn->type->base;
  if(c->m->merge_switch_returns&&!c->regions&&!c->active&&!c->inline_return&&
     fe_is_integer(result)&&result->bits<=64){
    CCase *returns[C_RETURN_BUCKETS]={0};
    ccases(c,body,w,returns);
  }else ccases(c,body,w,NULL);
}
/* Match AIR's signed word order. AIR already normalizes narrow integer
 * values; unsigned 64-bit selectors need a sign-bit bias on both sides.
 * The bias preserves modular distances, including a range across bit 63. */
static uint64_t cdispatch_key(Expr *e,Type *t){
  uint64_t key=p_const(NULL,e);
  if(t->bits==64)return t->uns?cir_switch_order(key):key;
  uint64_t mask=(UINT64_C(1)<<t->bits)-1;
  key&=mask;
  if(!t->uns&&(key&(UINT64_C(1)<<(t->bits-1))))key|=~mask;
  return key;
}
static int ccase_compare(const void *p,const void *q){
  uint64_t a=cir_switch_order(((const CirSwitchCase *)p)->key);
  uint64_t b=cir_switch_order(((const CirSwitchCase *)q)->key);
  return (a>b)-(a<b);
}
/* cir_verify rejects duplicate or overlapping switch keys, so ties cannot
 * reach code generation. */
#include "air/sort.h"
static inline int ccase_less(CirSwitchCase a,CirSwitchCase b){
  return ccase_compare(&a,&b)<0;
}
AIR_DEFINE_SORT(ccase_sort,CirSwitchCase,ccase_less)
static bool cdispatch_switch(CL *c,CSwitch *w,CV v,Type *t,CB fallback,SrcLoc loc){
  /* Small switches already have short direct branches. A >64-bit selector
     stays on the limb-aware comparison path, and kernel code avoids new
     indirect branches and inline jump-table data. */
  if(!c->m->optimize_switches||c->m->kernel_image||!t->bits||t->bits>64)return false;
  size_t count=0;
  for(CCase *x=w->cases;x;x=x->next)if(x!=w->def&&!x->s->case_empty)count++;
  if(count<4)return false;
  CirSwitchCase *cases=fe_alloc(count*sizeof *cases);
  size_t n=0;
  for(CCase *x=w->cases;x;x=x->next)if(x!=w->def&&!x->s->case_empty){
    uint64_t lo=cdispatch_key(x->s->expr,t);
    uint64_t span=x->s->step?cdispatch_key(x->s->step,t)-lo:0;
    cases[n++]=(CirSwitchCase){lo,span,x->block};
  }
  ccase_sort(cases,count);
  if(t->bits==64&&t->uns)v=cv(c,CIR_XOR,t,v,cint(c,t,UINT64_C(1)<<63,loc),loc);
  CirSwitch *d=fe_alloc(sizeof *d);
  *d=(CirSwitch){fallback,count,cases};
  ci(c,(CirInst){.op=CIR_SWITCH,.a=v,.loc=loc,.dispatch=d});
  c->ended=true;
  return true;
}
static void cdispatch_chain(CL *c,CSwitch *w,CV v,Type *t){
  for(CCase *x=w->cases;x;x=x->next)if(x!=w->def&&!x->s->case_empty){
    const Stmt *k=x->s;CB next=cblock(c);
    uint64_t lo,lohi;p_const_words(NULL,k->expr,&lo,&lohi);
    CV low=ci(c,(CirInst){.op=CIR_CONST,.type=cir_type(t),.imm=lo,.hi=lohi,.loc=k->loc});
    CV q;
    if(k->step){
      uint64_t hi,hihi;p_const_words(NULL,k->step,&hi,&hihi);
      /* Modular unsigned subtraction tests the inclusive interval without
         overflowing a signed endpoint or enumerating its values. */
      Type *u=fe_integer(t->bits,true,t->rank);
      CV key=ccast(c,t,v,u,k->loc),base=ccast(c,t,low,u,k->loc);
      CV span=ci(c,(CirInst){.op=CIR_CONST,.type=cir_type(u),.imm=hi-lo,.hi=hihi-lohi-(hi<lo),.loc=k->loc});
      CV dist=cminus(c,u,key,base,k->loc);
      q=cbinary(c,X_LE,u,dist,span,k->loc);
    } else q=cequal(c,t,v,low,k->loc);
    cbranch(c,q,x->block,next,k->loc);cplace(c,next,k->loc);
  }
}
/* Flat constant switches can prune before assembly. gcc does this even at
 * -O0: an unselected sizeof-dispatch arm may deliberately pair a memory
 * width with a different-width operand ("movw" and an unsigned long).
 * A user label or a case nested in another statement can be entered
 * independently; leave those switches to the ordinary CFG lowering. */
static bool cflat_no_entry(const Stmt *s){
  for(;s;s=s->next){
    if(s->kind==S_LABEL||s->kind==S_CASE||s->kind==S_DEFAULT||s->kind==S_SWITCH)return false;
    if(s->kind==S_DECL&&s->var&&(cvla(s->var->type)||fe_var_cleanup_fn(s->var)))return false;
    if(!cflat_no_entry(s->body)||!cflat_no_entry(fe_stmt_other(s))||!cflat_no_entry(fe_stmt_initial(s)))return false;
  }
  return true;
}
static bool ccase_label(const Stmt *s){return s&&(s->kind==S_CASE||s->kind==S_DEFAULT);}
/* A dense zero-based classification switch needs only a bounds check and
   a byte load. Keep the default on its own path and let the usual CIR
   inliner cost the resulting small function. Never speculate the load. */
static __attribute__((noinline)) bool cbyte_switch(CL *c,const Stmt *s){
  Type *t=s->expr->type,*result=c->fn->type->base;
  if(!c->m->merge_switch_returns||!c->m->optimize_switches||c->cross_named||
     c->regions||c->active||c->inline_return||!s->body||s->body->kind!=S_BLOCK||
     t->bits!=32||!fe_is_integer(t)||result->kind!=TY_INT||result->bits!=32)return false;
  enum { LIMIT=256 };
  unsigned char bytes[LIMIT],seen[LIMIT]={0};
  size_t count=0,width=0;
  const Stmt *fallback=NULL;
  for(const Stmt *q=s->body->body;q;q=q->next){
    if(q->kind==S_DEFAULT){
      const Stmt *r=q->body;
      if(fallback||!r||r->kind!=S_RETURN||r->next||!r->expr||!p_is_ice(r->expr))return false;
      fallback=r;
      continue;
    }
    const Stmt *r=q;
    size_t labels=0;
    while(r&&r->kind==S_CASE){
      if(++labels>LIMIT-count)return false;
      r=r->body;
    }
    const Expr *value=ccase_literal(r,result);
    if(!labels||!value||value->type->bits<32||value->integer>255)return false;
    for(const Stmt *k=q;k!=r;k=k->body){
      if(k->step||k->case_empty)return false;
      uint64_t key=cdispatch_key(k->expr,t);
      if(key>=LIMIT||seen[key])return false;
      seen[key]=1;
      bytes[key]=(unsigned char)value->integer;
      count++;
      if(width<=key)width=key+1;
    }
  }
  if(!fallback||count<16||count!=width)return false;
  unsigned char *data=fe_alloc(width);
  memcpy(data,bytes,width);
  char *name=fe_alloc(48);
  snprintf(name,48,".Lc23_switch.%zu",c->m->ndata);
  cir_add_data(c->m,(CirData){.name=name,.size=width,.align=1,.internal=true,
                              .readonly=true,.bytes=data});
  SrcLoc at=s->loc;
  CV index=ccast(c,t,cexpr(c,s->expr),c->u64,at);
  CB hit=cblock(c),miss=cblock(c);
  cbranch(c,cbinary(c,X_LT,c->u64,index,cint(c,c->u64,width,at),at),hit,miss,at);
  cplace(c,hit,at);
  CV base=ci(c,(CirInst){.op=CIR_SYMBOL,.type=cir_type(c->ptr),.sym=name,.loc=at});
  CV byte=cload(c,c->u8,cptroff(c,base,index,at),at);
  cret(c,ccast(c,c->u8,byte,result,at),at);
  cplace(c,miss,at);
  cstmt(c,fallback);
  return true;
}
static uint64_t ccase_order(Expr *e,Type *t){
  uint64_t v=p_const(NULL,e);
  if(t->bits<64)v&=(UINT64_C(1)<<t->bits)-1;
  return t->uns?v:v^(UINT64_C(1)<<(t->bits-1));
}
static bool cconstant_switch(CL *c,const Stmt *s){
  Type *t=s->expr->type;
  if(c->cross_named||!s->body||s->body->kind!=S_BLOCK||!t->bits||t->bits>64)return false;
  bool ice=p_is_ice(s->expr);
  const CInlinePlan *plan=c->inline_active?c->inline_active->plan:NULL;
  bool known=plan&&plan->dispatch==s;
  if(!ice&&!known&&cstatic_truth(s->expr)!=0)return false;
  uint64_t zero=t->uns?0:UINT64_C(1)<<(t->bits-1);
  uint64_t value=ice?ccase_order(s->expr,t):zero;
  if(known)value=zero^plan->dispatch_key; /* same signed order as ccase_order */
  const Stmt *chosen=NULL,*fallback=NULL;
  for(const Stmt *q=s->body->body;q;q=q->next){
    const Stmt *k=q;
    for(;ccase_label(k);k=k->body){
      if(k->kind==S_DEFAULT) fallback=q;
      else if(!k->case_empty) {
        uint64_t lo=ccase_order(k->expr,t),hi=k->step?ccase_order(k->step,t):lo;
        if(lo<=value&&value<=hi)chosen=q;
      }
    }
    if(ccase_label(q)){if(!cflat_no_entry(k))return false;}
    else {
      Stmt single=*q;single.next=NULL;
      if(!cflat_no_entry(&single))return false;
    }
  }
  if(known)c->f->constant_dispatches++;
  if(!ice)(void)cexpr(c,s->expr); /* Preserve calls, arguments and volatile reads. */
  if(!chosen)chosen=fallback;
  if(!chosen)return true;
  CB end=cblock(c),oldb=c->brk;
  CRegion *outer=c->active,*oldbr=c->breakregion;
  c->brk=end;c->breakregion=outer;
  for(const Stmt *q=chosen;q&&!c->ended;q=q->next){
    const Stmt *k=q;
    while(ccase_label(k))k=k->body;
    if(k){Stmt single=*k;single.next=NULL;cstmt(c,&single);}
  }
  if(!c->ended&&s->body->lexical_scope)cclose(c,outer,s->loc);
  c->active=outer;
  cjump(c,end,s->loc);cplace(c,end,s->loc);
  c->brk=oldb;c->breakregion=oldbr;
  return true;
}
/* Small exact-trip loops may be expanded at the typed boundary. The fresh
   induction object cannot be named by the caller unless its address escapes;
   inspect the full body before deleting any condition. */
static bool cunroll_var(const Expr *e,const Var *v){
  return e&&e->kind==X_VAR&&e->var==v;
}
static bool cunroll_expr(const Expr *e,const Var *v,unsigned *budget,bool strict){
  for(;e;e=e->next){
    if(!*budget)return false;
    --*budget;
    /* The no-wrap witness has semantic force beyond the small unroller's
       profitability proof. Exclude hidden initializer/type effects, calls,
       and unusual lvalues rather than infer their mutation behavior. */
    if(strict&&(e->kind>X_POSTDEC||e->has_range_init||e->kind==X_CALL||
               e->kind==X_COMPLEX_VALUE||e->kind==X_ADDR))return false;
    bool write=e->kind==X_ASSIGN||e->kind==X_PREINC||
        e->kind==X_POSTINC||e->kind==X_PREDEC||e->kind==X_POSTDEC;
    if(strict&&write&&(!e->a||(e->a->kind!=X_VAR&&e->a->kind!=X_DEREF&&
        e->a->kind!=X_INDEX&&e->a->kind!=X_FIELD)))return false;
    if(e->kind==X_STMT_EXPR||e->kind==X_LABEL_ADDR||e->kind==X_FRAME_ADDRESS||
       e->kind==X_ALLOCA||e->kind==X_UNREACHABLE||e->kind==X_SOURCE_UNREACHABLE||e->kind==X_GNU_SETJMP||
       e->kind==X_GNU_LONGJMP||p_is_vm(fe_expr_of_type(e)))return false;
    if((e->kind==X_ADDR||e->kind==X_ASSIGN||e->kind==X_PREINC||
        e->kind==X_POSTINC||e->kind==X_PREDEC||e->kind==X_POSTDEC)&&cunroll_var(e->a,v))
      return false;
    if(!cunroll_expr(e->a,v,budget,strict)||!cunroll_expr(e->b,v,budget,strict)||
       !cunroll_expr(fe_expr_c(e),v,budget,strict))return false;
  }
  return true;
}
static bool cunroll_body(const Stmt *s,const Var *v,unsigned *budget,bool strict){
  for(;s;s=s->next){
    if(!*budget)return false;
    --*budget;
    switch(s->kind){
    case S_EMPTY:break;
    case S_BLOCK:if(!cunroll_body(s->body,v,budget,strict))return false;break;
    case S_EXPR:if(!cunroll_expr(s->expr,v,budget,strict))return false;break;
    default:return false;
    }
  }
  return true;
}
static bool cunroll_int(Type *t){
  return t&&t->kind==TY_INT&&(t->bits==32||t->bits==64)&&
         !t->is_const&&!t->is_volatile&&!t->is_atomic;
}
static bool cguarded_u32_type(Type *t){
  return cunroll_int(t)&&t->bits==32&&t->uns;
}
/* Integer promotions may insert an identity cast even for an unsigned int
 * parameter spelling. Peel only equal-width unsigned casts with no VLA
 * type evaluation; never reinterpret signed/narrow/wide operands. */
static const Expr *cguarded_u32_identity(const Expr *e){
  while(e&&e->kind==X_CAST&&cguarded_u32_type(e->type)&&e->a&&
        cguarded_u32_type(e->a->type)&&!p_is_vm(fe_expr_of_type(e)))e=e->a;
  return e;
}
/* A same-width unsigned strict entered edge proves i < UINT_MAX.
 * Reuse the exact-loop body proof for no writes, escapes or side entries.
 * No global claim about i: only the subsequently executed unit increment. */
static bool cguarded_u32_nuw(CL *c,const Stmt *s){
  if(!c->guarded_nuw||c->inline_active||s->kind!=S_FOR||s->has_named_control)
    return false;
  const Stmt *d=s->initial;
  if(d&&d->kind==S_BLOCK&&!d->next)d=d->body;
  if(!d||d->next||d->kind!=S_DECL||!d->var||!d->var->initializer)return false;
  const Var *v=d->var;
  const Expr *test=s->expr,*step=s->step;
  if(v->kind!=V_OBJECT||!v->local||v->tls||fe_var_register_name(v)||
     v->cir_addr_taken||!cunroll_int(v->type)||v->type->bits!=32||!v->type->uns||
     !test||test->kind!=X_LT||!test->a||!test->b||
     !cunroll_var(cguarded_u32_identity(test->a),v)||
     !step||!cunroll_var(step->a,v)||
     (step->kind!=X_PREINC&&step->kind!=X_POSTINC))return false;
  Type *t=test->a->type,*b=test->b->type;
  if(!cguarded_u32_type(t)||!cguarded_u32_type(b))
    return false;
  const Expr *bound=cguarded_u32_identity(test->b);
  if(bound->kind==X_VAR){
    const Var *vbound=bound->var;
    if(vbound==v||!vbound->local||vbound->cir_mutated_or_addr)return false;
  }else if(!p_is_ice((Expr*)bound))return false;
  unsigned nodes=64;
  return cunroll_body(s->body,v,&nodes,true);
}
static const Expr *cunroll_literal(const Expr *e){
  while(e&&cunroll_int(e->type)&&e->kind==X_CAST)e=e->a;
  return e&&cunroll_int(e->type)&&e->kind==X_INT?e:NULL;
}
/* Narrow, non-evaluating recognizer for integer literals, including
   the simple arithmetic found in INT_MIN/INT_MAX test bounds. */
static bool cunroll_bound(const Expr *e,int64_t *out,unsigned depth){
  if(!e||!depth||!cunroll_int(e->type))return false;
  if(p_is_ice((Expr*)e)){
    uint64_t raw=p_const(NULL,(Expr*)e);
    if(e->type->uns){
      if(raw>(uint64_t)INT32_MAX)return false;
      *out=(int64_t)raw;
    }else if(e->type->bits==32){
      *out=(int32_t)raw;
    }else{
      *out=(int64_t)raw;
    }
    return *out>=INT32_MIN&&*out<=INT32_MAX;
  }
  int64_t a,b;
  switch(e->kind){
  case X_INT:
    if(e->type->uns){
      if(e->integer>(uint64_t)INT32_MAX)return false;
      *out=(int64_t)e->integer;
    }else if(e->type->bits==32){
      *out=(int32_t)e->integer;
    }else{
      *out=(int64_t)e->integer;
    }
    break;
  case X_CAST:return cunroll_bound(e->a,out,depth-1);
  case X_NEG:
    if(!cunroll_bound(e->a,&a,depth-1))return false;
    *out=-a;
    break;
  case X_ADD:case X_SUB:
    if(!cunroll_bound(e->a,&a,depth-1)||!cunroll_bound(e->b,&b,depth-1))return false;
    *out=e->kind==X_ADD?a+b:a-b;
    break;
  default:return false;
  }
  return *out>=INT32_MIN&&*out<=INT32_MAX;
}
typedef struct { const Var *index; int64_t start; int step; bool outer_var; } CExactIndex;
static bool cunroll_addr_expr(const Expr *e,const Var *v){
  for(;e;e=e->next){
    if(e->kind==X_ADDR&&cinline_mentions(e->a,v))return true;
    if(cunroll_addr_expr(e->a,v)||cunroll_addr_expr(e->b,v)||cunroll_addr_expr(fe_expr_c(e),v))return true;
  }
  return false;
}
static bool cunroll_addr_stmt(const Stmt *s,const Var *v){
  for(;s;s=s->next){
    const Var *sv=fe_stmt_var(s);
    if(cunroll_addr_expr(s->expr,v)||cunroll_addr_expr(fe_stmt_step(s),v)||
       (sv&&cunroll_addr_expr(sv->initializer,v))||
       cunroll_addr_stmt(fe_stmt_initial(s),v)||cunroll_addr_stmt(s->body,v)||
       cunroll_addr_stmt(fe_stmt_other(s),v))return true;
  }
  return false;
}
static int64_t cexact_loop(const Stmt *s,unsigned *cost,CExactIndex *index){
  if(s->kind!=S_FOR||s->has_named_control)return 0;
  const Stmt *d=s->initial;
  if(d&&d->kind==S_BLOCK&&!d->next)d=d->body;
  if(!d||d->next)return 0;
  Var *v=NULL;
  const Expr *init_expr=NULL;
  bool outer_var=false;
  if(d->kind==S_DECL&&d->var&&d->var->initializer){
    v=d->var;init_expr=d->var->initializer;
  }else if(d->kind==S_EXPR&&d->expr&&d->expr->kind==X_ASSIGN&&!d->expr->integer&&
           d->expr->a&&d->expr->a->kind==X_VAR&&d->expr->b){
    v=d->expr->a->var;init_expr=d->expr->b;outer_var=true;
  }else return 0;
  const Expr *test=s->expr,*step=s->step;
  if(v->kind!=V_OBJECT||!v->local||v->tls||fe_var_register_name(v)||!cunroll_int(v->type)||
     !test||!cunroll_var(test->a,v)||!step||!cunroll_var(step->a,v))return 0;
  int64_t lo,hi,n=0;
  if(index){
    if(!cunroll_bound(init_expr,&lo,8)||!cunroll_bound(test->b,&hi,8))return 0;
  }else{
    const Expr *start=cunroll_literal(init_expr),*limit=cunroll_literal(test->b);
    if(!start||!limit)return 0;
    lo=(int32_t)start->integer;hi=(int32_t)limit->integer;
  }
  bool up=step->kind==X_PREINC||step->kind==X_POSTINC;
  bool down=step->kind==X_PREDEC||step->kind==X_POSTDEC;
  if(up&&(test->kind==X_LT||test->kind==X_LE)){
    n=hi-lo+(test->kind==X_LE);
    if(n>0&&lo+n>INT32_MAX)return 0;
  }else if(down&&(test->kind==X_GT||test->kind==X_GE)){
    n=lo-hi+(test->kind==X_GE);
    if(n>0&&lo-n<INT32_MIN)return 0;
  }else return 0;
  if(n<2)return 0;
  unsigned nodes=64;
  if(!cunroll_body(s->body,v,&nodes,false))return 0;
  *cost=68-nodes;
  if(index)*index=(CExactIndex){v,lo,up?1:-1,outer_var};
  return n;
}
/* Filter nonlocal entry and frame observers before considering a loop.
   Direct calls outside a loop are unmodified; no calls are admitted inside. */
static bool cunroll_normal_expr(const Expr *e,unsigned *budget){
  for(;e;e=e->next){
    if(!*budget)return false;
    --*budget;
    if(e->kind==X_STMT_EXPR||e->kind==X_LABEL_ADDR||e->kind==X_FRAME_ADDRESS||
       e->kind==X_RETURN_ADDRESS||e->kind==X_ALLOCA||e->ordinary_alloca)return false;
    if(e->kind==X_CALL){
      const Expr *target=e->a;
      while(target&&(target->kind==X_CAST||target->kind==X_ADDR))target=target->a;
      if(!target||target->kind!=X_VAR||target->var->kind!=V_FUNCTION)return false;
      const Var *fn=target->var;
      const char *name=linkname(fn);
      const FeAttrs *fa=fe_var_attrs(fn);
      if((fa&&fa->returns_twice)||strstr(name,"setjmp")||strstr(name,"longjmp"))return false;
    }
    if(!cunroll_normal_expr(e->a,budget)||!cunroll_normal_expr(e->b,budget)||
       !cunroll_normal_expr(fe_expr_c(e),budget))return false;
  }
  return true;
}
static bool cunroll_normal_function(const Stmt *s,unsigned *budget){
  for(;s;s=s->next){
    if(!*budget)return false;
    --*budget;
    const Var *sv=fe_stmt_var(s);
    if(s->kind==S_ASM||s->kind==S_GOTO||
       (sv&&(fe_var_cleanup_fn(sv)||p_is_vm(sv->type)||
                 !cunroll_normal_expr(sv->initializer,budget))))return false;
    if(!cunroll_normal_expr(s->expr,budget)||!cunroll_normal_expr(fe_stmt_step(s),budget)||
       !cunroll_normal_function(fe_stmt_initial(s),budget)||!cunroll_normal_function(s->body,budget)||
       !cunroll_normal_function(fe_stmt_other(s),budget))return false;
  }
  return true;
}
static bool cunroll_eligible(const Stmt *body){
  unsigned scan=4096;
  return cunroll_normal_function(body,&scan);
}
/* Only straight-line typed word expressions. Normal memory accesses keep
   their C evaluation order and exact execution count. Do not copy calls,
   special memory operations, address escapes, declarations, or control flow. */
static bool cunroll_scalar_expr(const Expr *e,const Var *v){
  for(;e;e=e->next){
    Type *t=e->type;
    if(!t||t->is_volatile||t->is_atomic||p_is_vm(fe_expr_of_type(e)))return false;
    if(e->kind==X_CALL){
      if(!(t->kind==TY_VOID||(fe_is_integer(t)&&t->bits<=64)||t->kind==TY_FLOAT||t->kind==TY_PTR))
        return false;
      const Expr *tgt=e->a;
      while(tgt&&(tgt->kind==X_CAST||tgt->kind==X_ADDR))tgt=tgt->a;
      const FeAttrs *ta=tgt&&tgt->kind==X_VAR?fe_var_attrs(tgt->var):NULL;
      if(!tgt||tgt->kind!=X_VAR||tgt->var->kind!=V_FUNCTION||!tgt->var->internal||
         !tgt->var->body||tgt->var->has_nested||!ta||
         !ta->always_inline||ta->returns_twice)return false;
      if(!cunroll_scalar_expr(e->b,v))return false;
      continue;
    }
    if(!((fe_is_integer(t)&&t->bits<=64)||t->kind==TY_FLOAT||t->kind==TY_PTR||t->kind==TY_ARRAY))return false;
    switch(e->kind){
    case X_VAR:
      if(e->var->kind!=V_OBJECT||fe_var_register_name(e->var))return false;
      break;
    case X_INT:case X_FLOAT:case X_DEREF:case X_FIELD:case X_INDEX:case X_CAST:
    case X_NEG:case X_BNOT:case X_NOT:case X_ADD:case X_SUB:case X_MUL:
    case X_SHL:case X_SHR:case X_AND:case X_XOR:case X_OR:case X_COMMA:
    case X_LT:case X_LE:case X_GT:case X_GE:case X_EQ:case X_NE:
      break;
    case X_ASSIGN:
      if(!e->a||cunroll_var(e->a,v)||e->integer==X_DIV||e->integer==X_MOD)return false;
      break;
    default:return false;
    }
    if(!cunroll_scalar_expr(e->a,v)||!cunroll_scalar_expr(e->b,v)||
       !cunroll_scalar_expr(fe_expr_c(e),v))return false;
  }
  return true;
}
static bool cunroll_scalar_body(const Stmt *s,const Var *v){
  for(;s;s=s->next)switch(s->kind){
    case S_EMPTY:break;
    case S_BLOCK:if(!cunroll_scalar_body(s->body,v))return false;break;
    case S_EXPR:if(!cunroll_scalar_expr(s->expr,v))return false;break;
    default:return false;
  }
  return true;
}
/* Reserve just the source shapes consumed by the sealed native CIR byte
 * rules. This is a priority hint, not an alias/effects proof: the unchanged
 * CIR rule still validates every access, home, bound and terminator. */
static bool cbyte_index(const Expr *e,const Var *base,const Var *iv){
  return e&&e->kind==X_INDEX&&cunroll_var(e->a,base)&&cunroll_var(e->b,iv)&&
    e->type->kind==TY_INT&&e->type->bits==8&&e->type->uns&&
    !e->type->is_volatile&&!e->type->is_atomic&&!e->type->address_space;
}
static bool cprefer_native_byte_wrapper(CL *c,const Stmt *s,const CExactIndex *iv,int64_t n){
  if(!c->m->native_byte_loops||n!=8||iv->start!=0||iv->step!=1||iv->outer_var||
     s->expr->kind!=X_LT||c->inline_active||fe_var_lexical_owner(c->fn))return false;
  const Type *ft=fe_var_definition_type(c->fn);
  if(ft->old_style||ft->vararg||ft->base->kind!=TY_VOID)return false;
  const Stmt *outer=c->fn->body&&c->fn->body->kind==S_BLOCK?c->fn->body->body:NULL;
  if(outer!=s||(s->next&&(s->next->kind!=S_RETURN||s->next->expr||s->next->next)))return false;
  const Var *d=ft->params,*r=d?d->next:NULL;
  const Stmt *body=s->body;
  while(body&&body->kind==S_BLOCK&&!body->next)body=body->body;
  if(!d||!body||body->next||body->kind!=S_EXPR||!body->expr||
     body->expr->kind!=X_ASSIGN||body->expr->integer||!cbyte_index(body->expr->a,d,iv->index))return false;
  const Expr *value=body->expr->b;
  if(c->f->source_restrict_byte_pair&&r&&!r->next&&iv->index->type->bits==32&&!iv->index->type->uns){
    while(value&&value->kind==X_CAST&&value->a&&value->a->type->kind==TY_INT&&
          value->a->type->bits==8&&value->type->bits==8)value=value->a;
    return cbyte_index(value,r,iv->index);
  }
  if(r||iv->index->type->bits!=64||!iv->index->type->uns||d->type->kind!=TY_PTR)return false;
  const Type *byte=d->type->base;
  if(byte->kind!=TY_INT||byte->bits!=8||!byte->uns||byte->is_plain_char||byte->is_const||
     byte->is_volatile||byte->is_atomic||byte->address_space)return false;
  if(value&&value->kind==X_CAST&&value->type->bits==8)value=value->a;
  return value&&value->kind==X_INT&&value->type->bits==32&&!value->type->uns;
}
static bool cunroll_for(CL *c,const Stmt *s){
  unsigned cost=0;
  if(!c->unroll_budget||c->active)return false;
  CExactIndex iv;
  int64_t n=cexact_loop(s,&cost,&iv);
  /* The node budget is the code-growth cap; the trip cap keeps one loop from
     consuming all of it even when each iteration is tiny. */
  if(n<2||n>(int64_t)c->unroll_max_trip||(uint64_t)n*cost>c->unroll_budget||
     fe_var_cleanup_fn(iv.index)||iv.index->native_immediate_alias||iv.index->block_static||
     iv.index->is_constexpr||iv.index->inferred_vm||
     (iv.outer_var&&cunroll_addr_stmt(c->fn->body,iv.index))||
     !cunroll_scalar_body(s->body,iv.index))return false;
  if(cprefer_native_byte_wrapper(c,s,&iv,n))return false;
  c->unroll_budget-=(unsigned)n*cost;
  /* The exact analysis proved the initial and final values fit signed int.
     For a loop-declared object (S_DECL), it dies at loop exit. For an outer
     C89 variable (S_EXPR), materialize its exact final value after the
     unrolled body so post-loop reads remain C-conformant. */
  c->unroll_index=iv.index;
  for(unsigned k=0;k<(unsigned)n;k++){
    c->unroll_value=iv.start+(int64_t)k*iv.step;
    cstmt(c,s->body);
  }
  c->unroll_index=NULL;
  if(iv.outer_var){
    CV final_v=cint(c,iv.index->type,(uint64_t)(iv.start+n*iv.step),s->loc);
    cstore(c,iv.index->type,chome(c,iv.index),final_v,s->loc);
  }
  return true;
}
/* Form two straight-line traces by duplicating a cheap return tail at
   an adjacent if/return join. No labels or computed entries can name the
   tail; each original arm still evaluates it exactly once. */
static bool ctrace_leaf(const Expr *e,unsigned *cost){
  if(!e)return true;
  if(!*cost||e->next||fe_expr_c(e)||!fe_is_integer(e->type)||e->type->bits>64||
     e->type->is_volatile||e->type->is_atomic)return false;
  --*cost;
  switch(e->kind){
  case X_INT:case X_VAR:return true;
  case X_CAST:case X_NEG:case X_BNOT:case X_NOT:
    return ctrace_leaf(e->a,cost);
  case X_ADD:case X_SUB:case X_AND:case X_OR:case X_XOR:
    return ctrace_leaf(e->a,cost)&&ctrace_leaf(e->b,cost);
  default:return false;
  }
}
static bool ctrace_return(CL *c,const Stmt *s){
  if(!c->trace_budget||!s->next||s->next->kind!=S_RETURN||p_is_ice(s->expr))
    return false;
  const Stmt *tail=s->next;unsigned cost=5,arm_budget=32;
  if(!ctrace_leaf(tail->expr,&cost)||!cunroll_body(s->body,NULL,&arm_budget,false)||
     !cunroll_body(s->other,NULL,&arm_budget,false))return false;
  cost=9-cost; /* duplicated scalar ops + estimated native return machinery */
  if(cost>c->trace_budget)return false;
  c->trace_budget-=cost;
  CB yes=cblock(c),no=cblock(c);
  cstatement_condition(c,s->expr,yes,no,s->loc);
  for(unsigned arm=0;arm<2;arm++){
    cplace(c,arm?no:yes,s->loc);
    cstmt(c,arm?s->other:s->body);
    /* cstmt must not follow the original return's source successor. */
    Stmt once=*tail;once.next=NULL;
    cstmt(c,&once);
  }
  return true;
}
/* A short-circuit expression returned as bool needs no value join. Return
   its known result on the short edge and convert the last operand exactly
   once on the other edge. Keep cexpr's dead-call and truth handling. */
static bool cbool_return(CL *c,const Expr *e){
  Type *result=c->fn->type->base;
  /* Logical result splitting is not a sibling call and does not rely on
     eliding a debug frame. Preserve each operand's source location. */
  if(!e||result->kind!=TY_BOOL||(!c->m->tail_cond_returns&&!c->m->logical_value_chains)||
     !c->m->inline_small||
     c->inline_return||c->f->ms_abi||c->f->variadic||
     c->active||c->regions||c->fn->has_nested||fe_var_lexical_owner(c->fn))return false;
  if(e->kind==X_CAST&&!e->of_type&&!e->posit_bits&&e->type->kind==TY_BOOL)e=e->a;
  bool split=false;
  while((e->kind==X_LAND||e->kind==X_LOR)&&!e->source_truth&&!cshort_plain(e)){
    bool either=e->kind==X_LOR;
    CB done=cblock(c),rhs=cblock(c);
    ccondition(c,e->a,either?done:rhs,either?rhs:done,e->loc);
    cplace(c,done,e->loc);
    cret(c,cint(c,result,either,e->loc),e->loc);
    cplace(c,rhs,e->loc);
    e=e->b;
    split=true;
  }
  if(split)cret(c,ccast(c,e->type,cexpr(c,e),result,e->loc),e->loc);
  return split;
}
/* An ordinary return conditional does not need its private value-merge
 * slot if one of its selected arms is a direct call. The parser already
 * converted both operands to the conditional's common type. Do not peel
 * meaningful casts: a conversion after a call may be observable.
 * Leave the GNU omitted-middle and compile-time dead-arm paths to cexpr. */
static bool ctail_scalar(Type *t){
  return t->kind==TY_PTR||(fe_is_integer(t)&&t->bits<=64);
}
/* Separate declarations can have distinct Type objects for identical C
 * types, so p_convert can wrap both the return and a call operand. Never
 * skip VM type evaluation or a value/qualification/ABI change. */
static const Expr *ctail_identity(const Expr *e){
  while(e&&e->kind==X_CAST&&!e->of_type&&!e->posit_bits&&ctail_scalar(e->type)&&
        !p_is_vm(e->type)&&fe_types_identical(e->type,e->a->type))e=e->a;
  return e;
}
static bool ctail_cond_arm(const Expr *e,unsigned depth){
  e=ctail_identity(e);
  if(e->kind==X_CALL){
    const Expr *target=e->a;
    /* Only the ordinary function-designator decay, not a cast to another ABI. */
    if((target->kind==X_CAST||target->kind==X_ADDR)&&target->type->kind==TY_PTR&&
       target->a->type==target->type->base)target=target->a;
    if(target->kind!=X_VAR||target->var->kind!=V_FUNCTION)return false;
    Type *ft=target->var->type;
    return ft->prototype&&!ft->vararg&&!ft->ms_abi&&ctail_scalar(e->type);
  }
  return depth&&e->kind==X_COND&&!e->integer&&ctail_scalar(e->type)&&
    cstatic_truth(e->a)<0&&
    (ctail_cond_arm(e->b,depth-1)||ctail_cond_arm(fe_expr_c(e),depth-1));
}
static void ctail_cond_return(CL *c,const Expr *e,Type *common,SrcLoc at,unsigned depth){
  const Expr *cond=ctail_identity(e);
  if(depth&&cond->kind==X_COND&&fe_types_identical(cond->type,common)&&ctail_cond_arm(cond,depth)){
    CB yes=cblock(c),no=cblock(c);
    ccondition(c,cond->a,yes,no,cond->loc);
    cplace(c,yes,at);ctail_cond_return(c,cond->b,common,at,depth-1);
    cplace(c,no,at);ctail_cond_return(c,fe_expr_c(cond),common,at,depth-1);
    return;
  }
  CV v=cexpr(c,e); /* Still evaluated only on its selected edge. */
  v=ccast(c,e->type,v,common,at);
  cret(c,ccast(c,common,v,c->fn->type->base,at),at);
}
/* A constant-false do loop is an ordinary block if nothing needs its
 * break/continue destinations or an externally visible entry. Preserve
 * the original lexical body and every side effect; never discard an
 * arbitrary condition merely because its final value is known zero. */
static bool csingle_do_expr(const Expr *e,unsigned *budget){
  for(;e;e=e->next){
    if(!*budget)return false;
    --*budget;
    if(e->kind==X_STMT_EXPR||e->kind==X_LABEL_ADDR||e->kind==X_GNU_SETJMP||
       e->kind==X_GNU_LONGJMP||e->has_range_init||p_is_vm(fe_expr_of_type(e)))return false;
    if(!csingle_do_expr(e->a,budget)||!csingle_do_expr(e->b,budget)||
       !csingle_do_expr(fe_expr_c(e),budget))return false;
  }
  return true;
}
static bool csingle_do_body(const Stmt *s,unsigned *budget){
  for(;s;s=s->next){
    if(!*budget)return false;
    --*budget;
    if(s->kind==S_BREAK||s->kind==S_CONTINUE||s->kind==S_ASM||s->kind==S_LABEL||
       s->kind==S_GOTO||s->kind==S_CASE||s->kind==S_DEFAULT||s->has_named_control)return false;
    const Var *v=fe_stmt_var(s);
    if(v&&(p_is_vm(v->type)||v->inferred_vm||!csingle_do_expr(fe_var_initializer(v),budget)))return false;
    if(!csingle_do_expr(s->expr,budget)||!csingle_do_expr(fe_stmt_step(s),budget))return false;
    if(!csingle_do_body(s->body,budget)||!csingle_do_body(fe_stmt_initial(s),budget)||
       !csingle_do_body(fe_stmt_other(s),budget))return false;
  }
  return true;
}
static void cstmt(CL *c,const Stmt *s){
  for(;s;s=s->next){
    if(c->ended && s->kind!=S_CASE&&s->kind!=S_DEFAULT&&s->kind!=S_LABEL)cplace(c,cblock(c),s->loc);
    switch(s->kind){
    case S_EMPTY:break;
    case S_ASM:casm_statement(c,s);break;
    case S_BLOCK:{
      CRegion *outer=c->active;
      uint32_t prev_scope=c->cur_scope;
      if(s->lexical_scope&&!c->fn->has_nested){
        uint32_t sid=cir_push_scope(c->f,prev_scope);
        if(sid)c->cur_scope=sid;
      }
      cstmt(c,s->body);
      if(s->lexical_scope){cclose(c,outer,s->loc);csan_scope_leave(c,prev_scope,s->loc);}
      c->cur_scope=prev_scope;
      break;
    }
    case S_EXPR:if(s->expr)cstatement_value(c,s->expr);break;
    case S_DECL:cdecl(c,s);break;
    case S_RETURN:{
      if(s->musttail){
        if(c->m->lto||c->m->llvm_source_name)fe_error(s->loc,"musttail requires native source AOT");
        if(c->inline_return||chas_cleanup(c)||c->fn->has_nested)
          fe_error(s->loc,"musttail cannot leave a cleanup, nested or inlined frame");
        /* Evaluate arguments as normal before issuing the mandatory call.
         * Do not substitute builtins, inline the callee, or run post-call
         * conversions; the caller and callee have matching C prototypes. */
        const Expr *e=s->expr;
        if(!e||e->kind!=X_CALL)fe_error(s->loc,"musttail return requires an unconverted call");
        const Expr *target=e->a;
        while(target->kind==X_ADDR)target=target->a;
        const Var *v=target->kind==X_VAR&&target->var->kind==V_FUNCTION?target->var:NULL;
        CirInst i={.op=CIR_CALL,.type=cir_type(e->type),.loc=s->loc,.call_flags=CIR_CALL_MUSTTAIL};
        Type *ft=e->a->type;if(ft->kind==TY_PTR)ft=ft->base;
        if(ft->preserve_none)i.call_flags|=CIR_CALL_PRESERVE_NONE;
        /* Even implicit function-designator decay may appear as X_CAST.
         * Inspect the declaration through casts for contract checks only;
         * retain the original call expression and its linkage for codegen. */
        const Expr *origin=target;
        while(origin->kind==X_CAST||origin->kind==X_ADDR)origin=origin->a;
        if(origin->kind==X_VAR&&origin->var->kind==V_FUNCTION){
          const Var *decl=origin->var;const FeAttrs *a=fe_var_attrs(decl);
          if(fe_var_lexical_owner(decl)||(a&&a->returns_twice)||cir_setjmp_symbol_arity(linkname(decl)))
            fe_error(s->loc,"musttail cannot target a nested or returns-twice function");
          if(!fe_types_compatible(ft,decl->type,true))
            fe_error(s->loc,"musttail cast hides an incompatible callee prototype");
        }
        if(v)i.sym=linkname(v);
        else i.a=cexpr(c,e->a);
        size_t n=0;for(const Expr *p=e->b;p;p=p->next)++n;
        i.call=cir_call_alloc(n,0,true);n=0;
        for(const Expr *p=e->b;p;p=p->next){
          i.call->args[n]=cexpr(c,p);i.call->arg_types[n++]=cir_type(p->type);
        }
        cret(c,ci(c,i),s->loc);break;
      }
      if(cbool_return(c,s->expr))break;
      if(c->m->tail_cond_returns&&!c->inline_return&&!c->f->ms_abi&&!c->f->variadic&&
         !c->active&&!c->fn->has_nested&&!fe_var_lexical_owner(c->fn)&&
         s->expr&&ctail_identity(s->expr)->kind==X_COND&&ctail_cond_arm(s->expr,8)){
        ctail_cond_return(c,s->expr,s->expr->type,s->loc,8);
        break;
      }
      CV r=s->expr?cstatement_value(c,s->expr):0;
      if(c->inline_return){
        const CInlineReturn *result=c->inline_return;
        if(result->slot||result->direct){
          r=ccast(c,s->expr->type,r,result->type,s->loc);
          r=ccast(c,result->type,r,result->call_type,s->loc);
          if(result->direct){*result->direct=r;break;}
          cstore(c,result->call_type,result->slot,r,s->loc);
        }
        /* Admission excludes callee cleanup; do not unwind caller storage. */
        cjump(c,result->end,s->loc);break;
      }
      if(s->expr)r=ccast(c,s->expr->type,r,c->fn->type->base,s->loc);
      if(chas_cleanup(c)){
        /* Scalar values are already captured in CIR. Aggregate values are
           represented by an address, so save the return object before a
           callback can mutate its storage or restore an older VLA mark. */
        if(r&&crecord(c->fn->type->base)){
          Type *t=c->fn->type->base;CV copy=ctmp(c,t,s->loc);
          cstore(c,t,copy,r,s->loc);r=copy;
        }
        cunwind(c,NULL,s->loc);
      }
      cret(c,r,s->loc);break;
    }
    case S_IF:{
      int64_t kv=0;
      if(cstatic_eval_const(c,s->expr,&kv)){
        const Stmt *taken=kv?s->body:s->other;
        const Stmt *skipped=kv?s->other:s->body;
        /* A dead C arm may still publish an object-level assembler
         * contract. Lower such arms, then let cprune_unreachable() inspect
         * the complete fragment and preserve opaque assembler roots. */
        if(!cstmt_has_label(skipped)&&!live_may_emit_asm_stmt(skipped)){
          if(taken)cstmt(c,taken);
          break;
        }
      }
      if(ctrace_return(c,s)){s=s->next;break;}
      CB yes=cblock(c),end=cblock(c),no=s->other?cblock(c):end;
      cstatement_condition(c,s->expr,yes,no,s->loc);
      cplace(c,yes,s->loc);cstmt(c,s->body);cjump(c,end,s->loc);
      if(s->other){cplace(c,no,s->loc);cstmt(c,s->other);cjump(c,end,s->loc);}
      cplace(c,end,s->loc);break;
    }
    case S_WHILE:case S_FOR:case S_DO:{
      if(s->kind==S_DO&&c->m->tail_once_blocks&&c->m->inline_small&&c->f->has_musttail&&c->f->preserve_none&&!s->has_named_control&&s->expr&&p_is_ice(s->expr)){
        const Expr *literal=s->expr;while(literal->kind==X_CAST)literal=literal->a;
        int64_t k=1;unsigned budget=1024;
        if(literal->kind==X_INT&&cstatic_eval_const(c,s->expr,&k)&&!k&&
           csingle_do_body(s->body,&budget)){
          cstmt(c,s->body);break;
        }
      }
      if(cunroll_for(c,s))break;
      uint32_t prev_loop_scope=c->cur_scope;
      if(s->kind==S_FOR&&s->lexical_scope&&!c->fn->has_nested){
        uint32_t sid=cir_push_scope(c->f,prev_loop_scope);
        if(sid)c->cur_scope=sid;
      }
      CB oldb=c->brk,oldc=c->cont,body=cblock(c),test=cblock(c),end=cblock(c);
      uint32_t oldbs=c->san_break_scope,oldcs=c->san_continue_scope;
      c->san_break_scope=c->san_continue_scope=c->cur_scope;
      CRegion *outer=c->active,*oldbr=c->breakregion,*oldcr=c->contregion;
      CB step=s->kind==S_FOR?cblock(c):test;c->brk=end;c->cont=step;
      cstmt(c,fe_stmt_initial(s));
      c->breakregion=c->contregion=c->active;
      if(c->peel_budget){
        unsigned cost=0;
        if(cexact_loop(s,&cost,NULL)&&cost<=c->peel_budget){
          /* The initial condition is provably true. Place the first
             iteration before the loop header; retain the ordinary guard,
             body, and step for all subsequent iterations. */
          c->peel_budget-=cost;
          cstmt(c,s->body);
          (void)cexpr(c,fe_stmt_step(s));
        }
      }
      cjump(c,s->kind==S_DO?body:test,s->loc);
      cplace(c,test,s->loc);if(s->expr)cstatement_condition(c,s->expr,body,end,s->loc);else cjump(c,body,s->loc);
      CNamedControl named={s,end,step,c->contregion,c->named};
      cplace(c,body,s->loc);
      if(s->has_named_control)c->named=&named;
      cstmt(c,s->body);c->named=named.outer;
      cjump(c,step,s->loc);
      if(s->kind==S_FOR){
        cplace(c,step,s->loc);
        if(s->step){
          const Expr *saved=c->guarded_nuw_step;
          if(cguarded_u32_nuw(c,s))c->guarded_nuw_step=s->step;
          cexpr(c,s->step);
          c->guarded_nuw_step=saved;
        }
        cjump(c,test,s->loc);
      }
      if(!c->san_scope)c->cur_scope=prev_loop_scope;
      cplace(c,end,s->loc);cclose(c,outer,s->loc);
      csan_scope_leave(c,prev_loop_scope,s->loc);
      c->cur_scope=prev_loop_scope;
      c->san_break_scope=oldbs;c->san_continue_scope=oldcs;
      c->brk=oldb;c->cont=oldc;c->breakregion=oldbr;c->contregion=oldcr;break;
    }
    case S_BREAK:case S_CONTINUE:{
      bool br=s->kind==S_BREAK;
      CB dest=br?c->brk:c->cont;CRegion *scope=br?c->breakregion:c->contregion;
      if(s->named_target){
        CNamedControl *f=c->named;
        while(f&&f->stmt!=s->named_target)f=f->outer;
        if(!f)fe_error(s->loc,"named control target was not lowered");
        dest=br?f->br:f->cont;scope=f->scope;
      }
      if(dest==CNO)fe_error(s->loc,"jump outside enclosing construct");
      cunwind(c,scope,s->loc);
      csan_scope_leave(c,br?c->san_break_scope:c->san_continue_scope,s->loc);
      cjump(c,dest,s->loc);break;
    }
    case S_LABEL:{
      CB b=cuser(c,s->label,1,s->loc);cjump(c,b,s->loc);cplace(c,b,s->loc);
      if(s->address_taken)ci(c,(CirInst){.op=CIR_LABEL_MARK,
        .sym=cir_c_label(c->m,c->fn,s->label),.loc=s->loc});
      cstmt(c,s->body);break;
    }
    case S_GOTO:{
      if(s->expr){
        CV addr=cexpr(c,s->expr);
        ci(c,(CirInst){.op=CIR_INDIRECT_JUMP,.a=addr,.loc=s->loc});c->ended=true;break;
      }
      if(!s->label)fe_error(s->loc,"C IR goto lacks a target");
      cgoto_label(c,s->label,s->loc);break;
    }
    case S_CASE:case S_DEFAULT:{
      CCase *x=c->sw?c->sw->cases:NULL;while(x&&x->s!=s)x=x->next;
      if(!x)fe_error(s->loc,"case outside switch");
      cjump(c,x->block,s->loc); /* Preserve fallthrough into a shared return. */
      if(!x->shared_return){cplace(c,x->block,s->loc);cstmt(c,s->body);}
      break;
    }
    case S_SWITCH:{
      if(!s->has_named_control&&(cconstant_switch(c,s)||cbyte_switch(c,s)))break;
      CV v=cexpr(c,s->expr);CB end=cblock(c),oldb=c->brk;CSwitch w={.prev=c->sw};ccollect_cases(c,s->body,&w);c->sw=&w;c->brk=end;
      CRegion *oldbr=c->breakregion;c->breakregion=c->active;
      Type *t=s->expr->type;
      CB fallback=w.def?w.def->block:end;
      if(!cdispatch_switch(c,&w,v,t,fallback,s->loc))
        cdispatch_chain(c,&w,v,t);
      CNamedControl named={s,end,CNO,c->breakregion,c->named};
      cjump(c,fallback,s->loc);
      if(s->has_named_control)c->named=&named;
      cstmt(c,s->body);c->named=named.outer;
      cjump(c,end,s->loc);cplace(c,end,s->loc);
      c->sw=w.prev;c->brk=oldb;c->breakregion=oldbr;break;
    }
    default:fe_error(s->loc,"unsupported statement kind %d in direct C IR",s->kind);
    }
  }
}
