/* Preserve source-side evaluation and keep non-atomic expected storage
   separate from the atomic object on either compare-exchange outcome. */
static CV catomic(CL *c,CirAtomic op,Type *t,CV address,CV val,CV desired,SrcLoc at){
  CirInst i={.op=CIR_ATOMIC_OP,.imm=op,.type=cir_type(t),.a=address,.b=val,.loc=at};
  if(desired){i.args=fe_alloc(sizeof(*i.args));i.args[0]=desired;i.nargs=1;}
  return ci(c,i);
}
static CV cgatomic_fetch_padded(CL *c,Type *t,Type *value_type,CV address,CV val,unsigned operation,SrcLoc at){
  /* A CAS compares the physical carrier, not a sign-normalized value.
     Otherwise a different padding representation can livelock retries. */
  Type *raw=fe_integer(t->size*8,true,4);
  static const ExprKind ops[]={X_ADD,X_SUB,X_AND,X_OR,X_XOR};
  uint64_t mask=UINT64_MAX>>(64-t->bits);
  CV value_mask=cint(c,raw,mask,at),pad_mask=cint(c,raw,~mask,at);
  CV operand=ccast(c,value_type,val,raw,at);
  CB retry=cblock(c),done=cblock(c);
  cjump(c,retry,at);cplace(c,retry,at);
  CV before=catomic(c,C_ATOMIC_LOAD,raw,address,0,0,at);
  CV changed=cbinary(c,ops[operation],raw,before,operand,at);
  CV data=cbinary(c,X_AND,raw,changed,value_mask,at);
  CV pad=cbinary(c,X_AND,raw,before,pad_mask,at);
  CV desired=cbinary(c,X_OR,raw,data,pad,at);
  CV seen=catomic(c,C_ATOMIC_COMPARE,raw,address,before,desired,at);
  cbranch(c,cequal(c,raw,seen,before,at),done,retry,at);cplace(c,done,at);
  return ccast(c,raw,before,value_type,at);
}
static CV catomic_expr(CL *c,const Expr *e){
  const char *name=e->bytes;SrcLoc l=e->loc;
  /* The GNU compare-exchange spelling also evaluates a weak flag. The
     single x86 LOCK CMPXCHG implements the always-strong variation. */
  CV a[6]={0};size_t n=0;
  for(const Expr *arg=e->a;arg;arg=arg->next)a[n++]=cexpr(c,arg);
  if(!strcmp(name,"thread_fence")||!strcmp(name,"signal_fence"))
    return catomic(c,*name=='t'?C_ATOMIC_THREAD_FENCE:C_ATOMIC_SIGNAL_FENCE,e->type,0,0,0,l);
  Type *t=e->a->type->base;
  if(!strcmp(name,"load"))return catomic(c,C_ATOMIC_LOAD,t,a[0],0,0,l);
  if(!strcmp(name,"store")||!strcmp(name,"exchange")){
    CV old=catomic(c,C_ATOMIC_EXCHANGE,t,a[0],a[1],0,l);
    return !strcmp(name,"store")?0:old;
  }
  if(!strcmp(name,"compare_exchange")){
    Type *expected=e->a->next->type->base;
    CV initial=cload(c,expected,a[1],l);
    CV old=catomic(c,C_ATOMIC_COMPARE,t,a[0],initial,a[2],l);
    CV equal=cequal(c,t,old,initial,l);
    CB fail=cblock(c),done=cblock(c);
    cbranch(c,equal,done,fail,l);cplace(c,fail,l);
    cstore(c,expected,a[1],old,l);cjump(c,done,l);cplace(c,done,l);
    return ccast(c,c->sint,equal,e->type,l);
  }
  static const char *const names[]={"fetch_add","fetch_sub","fetch_and","fetch_or","fetch_xor"};
  for(size_t j=0;j<sizeof names/sizeof(*names);j++)if(!strcmp(name,names[j])){
    if(e->integer&&t->bits<t->size*8)
      return cgatomic_fetch_padded(c,t,e->type,a[0],a[1],(unsigned)j,l);
    if(t->kind==TY_PTR)a[1]=cscale(c,a[1],e->a->next->type,t->base,l);
    return catomic(c,(CirAtomic)(C_ATOMIC_ADD+j),t,a[0],a[1],0,l);
  }
  fe_error(l,"unsupported atomic builtin '%s'",name);
}
/* Compound assignments and increments are single C RMW operations.
   Evaluate the RHS and object location before this loop; only the load,
   pure calculation and locked CAS may repeat if another thread wins. */
static CV catomic_update(CL *c,Type *obj,Type *calc,Type *rhs,CV p,CV r,ExprKind op,
                         bool return_old,SrcLoc at){
  CB attempt=cblock(c),done=cblock(c);
  cjump(c,attempt,at);cplace(c,attempt,at);
  CV old=catomic(c,C_ATOMIC_LOAD,obj,p,0,0,at);
  CV initial=ccast(c,obj,old,calc,at);
  CV result=cbinary_values(c,op,calc,rhs,initial,r,calc,at);
  CV desired=ccast(c,calc,result,obj,at);
  CV seen=catomic(c,C_ATOMIC_COMPARE,obj,p,old,desired,at);
  CV ok=cequal(c,obj,seen,old,at);
  cbranch(c,ok,done,attempt,at);cplace(c,done,at);
  return return_old?old:desired;
}
