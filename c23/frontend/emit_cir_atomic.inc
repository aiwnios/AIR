/* Preserve source-side evaluation and keep non-atomic expected storage
   separate from the atomic object on either compare-exchange outcome. */
static CV catomic(CL *c,CirAtomic op,Type *t,CV address,CV val,CV desired,SrcLoc at){
  CirInst i={.op=CIR_ATOMIC_OP,.imm=op,.hi=desired,.type=cir_type(t),.a=address,.b=val,.loc=at};
  return ci(c,i);
}
static const ExprKind atomic_fetch_ops[]={X_ADD,X_SUB,X_AND,X_OR,X_XOR,X_AND};
static CV cgatomic_fetch_cas(CL *c,Type *t,Type *value_type,Type *operand_type,
                             CV address,CV val,unsigned operation,bool return_new,SrcLoc at){
  /* A CAS compares the physical carrier, not a sign-normalized value.
     Otherwise a different padding representation can livelock retries. */
  Type *raw=fe_integer(t->size*8,true,4);
  uint64_t mask=UINT64_MAX>>(64-t->bits);
  CV value_mask=cint(c,raw,mask,at),pad_mask=cint(c,raw,~mask,at);
  CV operand=ccast(c,operand_type,val,raw,at);
  CB retry=cblock(c),done=cblock(c);
  cjump(c,retry,at);cplace(c,retry,at);
  CV before=catomic(c,C_ATOMIC_LOAD,raw,address,0,0,at);
  CV changed=cbinary(c,atomic_fetch_ops[operation],raw,before,operand,at);
  if(operation==5)changed=cunary(c,X_BNOT,raw,changed,raw,at);
  CV data=cbinary(c,X_AND,raw,changed,value_mask,at);
  CV pad=cbinary(c,X_AND,raw,before,pad_mask,at);
  CV desired=cbinary(c,X_OR,raw,data,pad,at);
  CV seen=catomic(c,C_ATOMIC_COMPARE,raw,address,before,desired,at);
  cbranch(c,cequal(c,raw,seen,before,at),done,retry,at);cplace(c,done,at);
  return ccast(c,raw,return_new?desired:before,value_type,at);
}
static Type *generic_atomic_data_type(Type *raw,const Expr *ptr){
  if(!ptr->type->base->is_volatile)return raw;
  Type *t=fe_alloc(sizeof(*t));*t=*raw;t->is_volatile=true;return t;
}
/* Only a failed compare-exchange writes the observed value to expected.
   The comparison type and expected storage type need not be identical. */
static CV ccompare_exchange_result(CL *c,Type *t,Type *expected,CV addr,CV old,
                                   CV initial,Type *result,SrcLoc l){
  CV equal=cequal(c,t,old,initial,l);
  CB fail=cblock(c),done=cblock(c);
  cbranch(c,equal,done,fail,l);cplace(c,fail,l);
  cstore(c,expected,addr,old,l);cjump(c,done,l);cplace(c,done,l);
  return ccast(c,c->sint,equal,result,l);
}
static CV cgatomic_generic(CL *c,const Expr *e,const CV *a){
  Type *raw=fe_integer((unsigned)e->integer*8,true,4);
  const char *name=e->int_bytes+8;
  const Expr *b=e->a->next,*d=b->next;SrcLoc l=e->loc;
  Type *btype=generic_atomic_data_type(raw,b);
  if(!strcmp(name,"load")){
    CV old=catomic(c,C_ATOMIC_LOAD,raw,a[0],0,0,l);
    cstore(c,btype,a[1],old,l);return 0;
  }
  if(!strcmp(name,"store")||!strcmp(name,"exchange")){
    CV desired=cload(c,btype,a[1],l);
    CV old=catomic(c,C_ATOMIC_EXCHANGE,raw,a[0],desired,0,l);
    if(!strcmp(name,"exchange"))cstore(c,generic_atomic_data_type(raw,d),a[2],old,l);
    return 0;
  }
  CV initial=cload(c,btype,a[1],l);
  CV desired=cload(c,generic_atomic_data_type(raw,d),a[2],l);
  CV old=catomic(c,C_ATOMIC_COMPARE,raw,a[0],initial,desired,l);
  return ccompare_exchange_result(c,raw,btype,a[1],old,initial,e->type,l);
}
static CV catomic_expr(CL *c,const Expr *e){
  const char *name=e->int_bytes;SrcLoc l=e->loc;
  /* The GNU compare-exchange spelling also evaluates a weak flag. The
     single x86 LOCK CMPXCHG implements the always-strong variation. */
  CV a[6]={0};size_t n=0;
  for(const Expr *arg=e->a;arg;arg=arg->next)a[n++]=cexpr(c,arg);
  if(!strcmp(name,"thread_fence")||!strcmp(name,"signal_fence"))
    return catomic(c,*name=='t'?C_ATOMIC_THREAD_FENCE:C_ATOMIC_SIGNAL_FENCE,e->type,0,0,0,l);
  if(!strncmp(name,"generic_",8))return cgatomic_generic(c,e,a);
  Type *t=e->a->type->base;
  bool clear=!strcmp(name,"flag_clear");
  if(clear||!strcmp(name,"flag_test_and_set")){
    Type *byte=c->u8;
    CV value=cint(c,byte,clear?0:1,l);
    CV old=catomic(c,C_ATOMIC_EXCHANGE,byte,a[0],value,0,l);
    return clear?0:ccast(c,c->sint,cbinary(c,X_NE,byte,old,cint(c,byte,0,l),l),e->type,l);
  }
  bool sync_bool=!strcmp(name,"sync_bool_cas");
  if(sync_bool||!strcmp(name,"sync_value_cas")){
    CV old=catomic(c,C_ATOMIC_COMPARE,t,a[0],a[1],a[2],l);
    return sync_bool?ccast(c,c->sint,cequal(c,t,old,a[1],l),e->type,l):old;
  }
  if(!strcmp(name,"load"))return catomic(c,C_ATOMIC_LOAD,t,a[0],0,0,l);
  if(!strcmp(name,"store")||!strcmp(name,"exchange")){
    CV old=catomic(c,C_ATOMIC_EXCHANGE,t,a[0],a[1],0,l);
    return !strcmp(name,"store")?0:old;
  }
  if(!strcmp(name,"compare_exchange")){
    Type *expected=e->a->next->type->base;
    CV initial=cload(c,expected,a[1],l);
    /* Match CMPXCHG's object-width comparison even when the expected
       integer and the atomic object extend the same bits differently. */
    if(expected->kind==TY_INT&&t->kind==TY_INT&&expected->uns!=t->uns)
      initial=ccast(c,expected,initial,t,l);
    CV old=catomic(c,C_ATOMIC_COMPARE,t,a[0],initial,a[2],l);
    return ccompare_exchange_result(c,t,expected,a[1],old,initial,e->type,l);
  }
  static const char *const names[]={"fetch_add","fetch_sub","fetch_and","fetch_or","fetch_xor","fetch_nand"};
  for(size_t j=0;j<sizeof names/sizeof(*names);j++)if(!strcmp(name,names[j])){
    bool gnu=e->integer&FE_ATOMIC_GNU_FETCH,new_value=e->integer&FE_ATOMIC_FETCH_NEW;
    Type *rhs=e->a->next->type;
    if(j==5||(gnu&&t->bits<t->size*8))
      return cgatomic_fetch_cas(c,t,e->type,rhs,a[0],a[1],(unsigned)j,new_value,l);
    Type *carrier=gnu&&t->kind==TY_PTR?c->u64:t;
    if(!gnu&&t->kind==TY_PTR)a[1]=cscale(c,a[1],rhs,t->base,l);
    CV old=catomic(c,(CirAtomic)(C_ATOMIC_ADD+j),carrier,a[0],a[1],0,l);
    if(new_value){
      /* The builtin wraps at object width even for a signed scalar.
         Compute the result from the RMW's old value, never a new load. */
      Type *raw=fe_integer(carrier->size*8,true,4);
      CV x=ccast(c,carrier,old,raw,l),y=ccast(c,rhs,a[1],raw,l);
      return ccast(c,raw,cbinary(c,atomic_fetch_ops[j],raw,x,y,l),e->type,l);
    }
    return ccast(c,carrier,old,e->type,l);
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
