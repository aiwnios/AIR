/* Fold byte-valued lvalue reads of small, initialized entry const aggregates.
   Work before inliner admission, while storage provenance, field offsets and
   the active union initializer still exist. No padding byte is ever known. */
enum { CBYTES_SIZE=64, CBYTES_LOCALS=4, CBYTES_READS=64, CBYTES_MAX_DEPTH=32 };
typedef struct {
  Var *v;
  uint64_t known;
  unsigned char bytes[CBYTES_SIZE];
  bool rejected;
} CByteObject;
typedef struct { Expr *e; CByteObject *obj; unsigned offset; } CByteRead;
typedef struct {
  CByteObject objects[CBYTES_LOCALS];
  CByteRead reads[CBYTES_READS];
  unsigned nobjects,nreads,budget;
  CirByteOrder order;
} CBytePlan;
typedef struct { CByteObject *obj; unsigned pos,size; } CByteRef;

static bool cbyte_unqualified(const Type *t){
  return t&&!t->is_volatile&&!t->is_atomic&&!t->address_space&&!t->incomplete&&
    !fe_type_vla_count(t)&&!t->vla_star&&!fe_type_typeof_operand(t);
}
static bool cbyte_type(const Type *t){
  return cbyte_unqualified(t)&&t->kind==TY_INT&&t->rank==1&&t->bits==8&&t->size==1;
}
static bool cbyte_record(const Type *t){return t->kind==TY_STRUCT||t->kind==TY_UNION;}
static bool cbyte_shape(const Type *t,unsigned depth){
  if(!depth||!cbyte_unqualified(t)||!t->size||t->size>CBYTES_SIZE)return false;
  if(t->kind==TY_ARRAY)
    return t->base->size&&t->count<=t->size/t->base->size&&
      t->count*t->base->size==t->size&&cbyte_shape(t->base,depth-1);
  if(cbyte_record(t)){
    for(const Field *f=t->fields;f;f=f->next)
      if(f->bit_width||fe_field_is_padding(f)||f->offset>t->size||
         f->type->size>t->size-f->offset||!cbyte_shape(f->type,depth-1))return false;
    return t->fields!=NULL;
  }
  /* No integer padding, implementation-defined trap bits, or relocations. */
  return t->kind==TY_INT&&t->size<=8&&t->bits==8*t->size;
}
static bool cbyte_literal(Expr *e,uint64_t *lo,uint64_t *hi){
  return e&&p_is_ice(e)&&p_try_integer_words(e,lo,hi);
}
static bool cbyte_put(CByteObject *o,unsigned pos,unsigned char b){
  if(pos>=CBYTES_SIZE)return false;
  uint64_t mask=UINT64_C(1)<<pos;
  if(o->known&mask)return false; /* Do not guess which overlapping write wins. */
  o->known|=mask;o->bytes[pos]=b;return true;
}
static bool cbyte_image(CByteObject *o,const Type *t,Expr *e,unsigned pos,CirByteOrder order){
  if(pos>CBYTES_SIZE||t->size>CBYTES_SIZE-pos||(e&&e->has_range_init))return false;
  if(t->kind==TY_ARRAY){
    if(e&&e->kind==X_STRING){
      if(!cbyte_type(t->base)||e->len>(size_t)t->size+1)return false;
      for(unsigned j=0;j<t->size;j++)
        if(!cbyte_put(o,pos+j,j<e->len?(unsigned char)e->str_bytes[j]:0))return false;
      return true;
    }
    if(e&&e->kind!=X_INIT_LIST)return false;
    Expr *x=e?e->a:NULL;
    for(unsigned j=0;j<t->count;j++){
      while(x&&fe_expr_index(x)<j)x=x->next;
      Expr *at=x&&fe_expr_index(x)==j?x:NULL;
      if(!cbyte_image(o,t->base,at,pos+j*t->base->size,order))return false;
      if(at)x=x->next;
    }
    return !x;
  }
  if(cbyte_record(t)){
    if(e&&e->kind!=X_INIT_LIST)return false;
    Expr *x=e?e->a:NULL;
    const Field *f=t->fields;
    if(t->kind==TY_UNION){
      if(e&&e->field)while(f&&f!=e->field)f=f->next;
      return f&&(!x||!x->next)&&cbyte_image(o,f->type,x,pos+f->offset,order);
    }
    unsigned ordinal=0;
    for(;f;f=f->next,ordinal++){
      while(x&&fe_expr_index(x)<ordinal)x=x->next;
      Expr *at=x&&fe_expr_index(x)==ordinal?x:NULL;
      if(!cbyte_image(o,f->type,at,pos+f->offset,order))return false;
      if(at)x=x->next;
    }
    return !x;
  }
  if(e&&e->kind==X_INIT_LIST){
    if(e->a&&e->a->next)return false;
    e=e->a;
  }
  uint64_t value=0,hi;
  if(e&&!cbyte_literal(e,&value,&hi))return false;
  for(unsigned j=0;j<t->size;j++){
    unsigned sh=8*(order==CIR_BYTES_LITTLE?j:t->size-1-j);
    if(!cbyte_put(o,pos+j,(unsigned char)(value>>sh)))return false;
  }
  return true;
}
static CByteObject *cbyte_object(CBytePlan *p,const Var *v){
  for(unsigned j=0;j<p->nobjects;j++)if(p->objects[j].v==v)return &p->objects[j];
  return NULL;
}
static bool cbyte_subref(CByteRef *r,uint64_t off,unsigned size){
  if(!size||off>r->size||size>r->size-off)return false;
  r->pos+=(unsigned)off;r->size=size;return true;
}
static bool cbyte_lvalue(CBytePlan *,Expr *,CByteRef *,unsigned);
static bool cbyte_pointer(CBytePlan *p,Expr *e,CByteRef *r,unsigned depth){
  if(!depth||!cbyte_unqualified(e->type)||e->type->kind!=TY_PTR)return false;
  if(e->kind==X_ADDR)return cbyte_lvalue(p,e->a,r,depth-1);
  if(e->kind!=X_CAST||fe_expr_of_type(e))return false;
  /* The parser spells array decay as a cast. Also allow a direct character
     pointer view of an object's address, but not a stored pointer or cast
     through an integer/unknown base. */
  if(e->a->type->kind==TY_ARRAY&&e->type->base==e->a->type->base)
    return cbyte_lvalue(p,e->a,r,depth-1);
  return cbyte_type(e->type->base)&&e->a->kind==X_ADDR&&cbyte_lvalue(p,e->a->a,r,depth-1);
}
static bool cbyte_lvalue(CBytePlan *p,Expr *e,CByteRef *r,unsigned depth){
  if(!depth||!cbyte_unqualified(e->type))return false;
  switch(e->kind){
  case X_VAR:{
    CByteObject *o=cbyte_object(p,e->var);
    if(!o||e->type->size!=o->v->type->size)return false;
    *r=(CByteRef){o,0,e->type->size};return true;
  }
  case X_FIELD:
    return cbyte_record(e->a->type)&&e->field&&!e->field->bit_width&&
      cbyte_lvalue(p,e->a,r,depth-1)&&cbyte_subref(r,e->field->offset,e->type->size);
  case X_DEREF:
    return cbyte_pointer(p,e->a,r,depth-1)&&cbyte_subref(r,0,e->type->size);
  case X_INDEX:{
    uint64_t lo,hi;unsigned size=e->type->size;
    return size&&cbyte_pointer(p,e->a,r,depth-1)&&cbyte_literal(e->b,&lo,&hi)&&
      !hi&&lo<r->size/size&&cbyte_subref(r,lo*size,size);
  }
  default:return false;
  }
}
/* Declaration groups are not scopes. Only consecutive eligible entry
   declarations are considered: their pure, non-VLA initializers execute
   before any label, jump, opaque expression or alternate entry in the body. */
static bool cbyte_entry(CBytePlan *p,const Var *fn,Stmt *s,unsigned depth){
  if(!depth)return false;
  for(;s;s=s->next){
    if(s->kind==S_EMPTY)continue;
    if(s->kind==S_BLOCK&&!s->lexical_scope){
      if(!cbyte_entry(p,fn,s->body,depth-1))return false;
      continue;
    }
    Var *v=s->kind==S_DECL?s->var:NULL;
    if(!v||p->nobjects==CBYTES_LOCALS||v->kind!=V_OBJECT||!v->local||
       v->lexical_owner!=fn||v->rare||v->external||v->tls||v->block_static||
       v->is_constexpr||v->inferred_vm||!v->initializer||
       (!cbyte_record(v->type)&&v->type->kind!=TY_ARRAY))return false;
    const Type *q=v->type;
    while(q->kind==TY_ARRAY&&!q->is_const)q=q->base;
    if(!q->is_const||!cbyte_shape(v->type,CBYTES_MAX_DEPTH))return false;
    CByteObject *o=&p->objects[p->nobjects];
    *o=(CByteObject){.v=v};
    if(!cbyte_image(o,v->type,v->initializer,0,p->order))return false;
    p->nobjects++;
  }
  return true;
}
/* Do not miss evaluated uses in declarator/typeof bounds. Initially leave
   the function alone if it has any such dynamic type or opaque raw code. */
static bool cbyte_fixed_type(const Type *t){
  for(;t;t=t->kind==TY_ARRAY||t->kind==TY_PTR?t->base:NULL)
    if(fe_type_typeof_operand(t)||fe_type_vla_count(t)||t->vla_star)return false;
  return true;
}
static bool cbyte_walk_stmt(CBytePlan *,Stmt *,unsigned);
static bool cbyte_walk_expr(CBytePlan *p,Expr *e,bool value,unsigned depth){
  if(!depth)return !e;
  for(;e;e=e->next){
    if(!p->budget||e->has_range_init||!cbyte_fixed_type(fe_expr_of_type(e))||
       e->kind==X_FRAME_ADDRESS||e->kind==X_RETURN_ADDRESS)return false;
    p->budget--;
    CByteRef r;
    if(value&&cbyte_type(e->type)&&cbyte_lvalue(p,e,&r,CBYTES_MAX_DEPTH)&&
       (r.obj->known&(UINT64_C(1)<<r.pos))){
      if(p->nreads==CBYTES_READS)return false;
      p->reads[p->nreads++]=(CByteRead){e,r.obj,r.pos};
      continue;
    }
    if(e->kind==X_VAR){
      CByteObject *o=cbyte_object(p,e->var);
      if(o)o->rejected=true; /* address escape, write, or any unproved read */
    }
    bool lhs=e->kind==X_ADDR||e->kind==X_ASSIGN||e->kind==X_PREINC||
      e->kind==X_PREDEC||e->kind==X_POSTINC||e->kind==X_POSTDEC;
    if(!cbyte_walk_expr(p,e->a,value&&!lhs,depth-1)||
       (e->b!=e->a&&!cbyte_walk_expr(p,e->b,value,depth-1))||
       !cbyte_walk_expr(p,fe_expr_c(e),value,depth-1)||
       !cbyte_walk_stmt(p,fe_expr_statements(e),depth-1))return false;
  }
  return true;
}
static bool cbyte_walk_stmt(CBytePlan *p,Stmt *s,unsigned depth){
  if(!depth)return !s;
  for(;s;s=s->next){
    if(!p->budget||fe_stmt_assembly(s))return false;
    p->budget--;
    const Var *sv=fe_stmt_var(s);
    if((sv&&(!cbyte_fixed_type(sv->type)||
                 !cbyte_walk_expr(p,sv->initializer,true,depth-1)))||
       !cbyte_walk_expr(p,s->expr,true,depth-1)||!cbyte_walk_expr(p,fe_stmt_step(s),true,depth-1)||
       !cbyte_walk_stmt(p,fe_stmt_initial(s),depth-1)||!cbyte_walk_stmt(p,s->body,depth-1)||
       !cbyte_walk_stmt(p,fe_stmt_other(s),depth-1))return false;
  }
  return true;
}
static void cbyte_erase_decls(CBytePlan *p,Stmt **link){
  while(*link){
    Stmt *s=*link;
    if(s->kind==S_BLOCK&&!s->lexical_scope){
      cbyte_erase_decls(p,&s->body);
      if(!s->body){*link=s->next;continue;}
    }else if(s->kind==S_DECL){
      CByteObject *o=cbyte_object(p,s->var);
      if(o&&!o->rejected){*link=s->next;continue;}
    }else if(s->kind!=S_EMPTY)break;
    link=&s->next;
  }
}
static void cfold_const_bytes(Var *fn,CirByteOrder order){
  if(!fn->locals||!fn->body||fn->body->kind!=S_BLOCK||fn->has_nested||fe_var_lexical_owner(fn)||
     fe_var_capture_count(fn)||cnoipa(fn))return;
  CBytePlan p={.order=order,.budget=8192};
  (void)cbyte_entry(&p,fn,fn->body->body,CBYTES_MAX_DEPTH);
  if(!p.nobjects)return;
  Type *ft=fe_var_definition_type(fn);
  for(Var *v=ft->params;v;v=v->next)
    if(!cbyte_fixed_type(fe_var_declared_param_type(v)))return;
  if(!cbyte_walk_stmt(&p,fn->body->body,CBYTES_MAX_DEPTH))return;
  for(unsigned j=0;j<p.nreads;j++){
    CByteRead *r=&p.reads[j];
    if(r->obj->rejected)continue;
    Expr *e=r->e;
    *e=(Expr){.kind=X_INT,.type=e->type,.loc=e->loc,.next=e->next,
              .integer=r->obj->bytes[r->offset]};
  }
  /* The whole use walk proved that the accepted objects have no remaining
     observable use. Remove them from both statement and local-home lists. */
  cbyte_erase_decls(&p,&fn->body->body);
  for(Var **slot=&fn->locals;*slot;){
    CByteObject *o=cbyte_object(&p,*slot);
    if(o&&!o->rejected)*slot=(*slot)->next;
    else slot=&(*slot)->next;
  }
}
