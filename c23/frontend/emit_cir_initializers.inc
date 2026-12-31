static void czero_widths(CL *c,Type *t,CV p,SrcLoc at,bool vol) {
  for (unsigned i=0;i<t->size;) {
    unsigned z = t->size-i;
    z = z >= 8 ? 8 : z >= 4 ? 4 : z >= 2 ? 2 : 1;
    Type *word = fe_integer(z*8,true,3);
    if (vol) {
      Type *q = fe_alloc(sizeof(*q));
      *q = *word;
      q->is_volatile = true;
      word = q;
    }
    CV q = i ? cptroff(c,p,cint(c,c->i64,i,at),at) : p;
    cstore(c,word,q,cint(c,word,0,at),at);
    i += z;
  }
}
static void czero(CL *c,Type *t,CV p,SrcLoc at) {
  czero_widths(c,t,p,at,false);
}
typedef struct CInitOnce {
  const Expr *expr;
  CV value;
  struct CInitOnce *next;
} CInitOnce;
static void cinit_inner(CL *,Type *,CV,const Expr *,CInitOnce **);
static CV cinit_value(CL *c,Type *t,const Expr *e,CInitOnce **cache) {
  const Expr *key = fe_expr_range_init(e);
  if (!key)return cexpr(c,e);
  for (CInitOnce *a=*cache;a;a=a->next)if (a->expr==key)return a->value;
  CV value;
  if (t->kind==TY_ARRAY||crecord(t)) {
    /* Snapshot the semantic value, not a pointer to an authored object
       which a different initializer expression could still mutate. */
    value = ctmp(c,t,key->loc);
    cinit_inner(c,t,value,key,cache);
  } else value = cexpr(c,key);
  CInitOnce *entry = fe_alloc(sizeof(*entry));
  *entry = (CInitOnce){key, value, *cache};
  *cache = entry;
  return value;
}
static void cinit_inner(CL *c,Type *t,CV p,const Expr *e,CInitOnce **cache) {
  if (e->has_range_init) {
    cstore(c,t,p,cinit_value(c,t,e,cache),e->loc);
    return;
  }
  /* A local string-initialized array compound literal has its own
     writable object. The AST's object wrapper contains a whole-array
     string payload with the exact array type, not an element initializer. */
  if (t->kind==TY_ARRAY&&e->kind==X_INIT_LIST&&e->a&&fe_expr_index(e->a)==0&&
     e->a->kind==X_STRING&&!e->a->next&&e->a->type==t)e = e->a;
  if (e->kind==X_STRING&&t->kind==TY_ARRAY) {
    czero(c,t,p,e->loc);
    for (size_t j=0;j<t->size&&j<e->len;j++) {
      CV dst_p = cptroff(c,p,cint(c,c->i64,j,e->loc),e->loc);
      CV val_b = cint(c,c->u8,(unsigned char)e->str_bytes[j],e->loc);
      cstore(c,c->u8,dst_p,val_b,e->loc);
    }
    return;
  }
  /* The destination is already the by-value join: don't allocate a
     second record just to copy it here after both source arms meet. */
  if (csmall_record_cond(c,t,e)) {
    CB yes = cblock(c), no = cblock(c), end = cblock(c);
    ccondition(c,e->a,yes,no,e->loc);
    cplace(c,yes,e->b->loc);
    cstore(c,t,p,cexpr(c,e->b),e->b->loc);
    cjump(c,end,e->loc);
    cplace(c,no,e->c->loc);
    cstore(c,t,p,cexpr(c,e->c),e->c->loc);
    cjump(c,end,e->loc);
    cplace(c,end,e->loc);
    return;
  }
  if (e->kind!=X_INIT_LIST) {
    cstore(c,t,p,cexpr(c,e),e->loc);
    return;
  }
  if (t->kind==TY_COMPLEX) {
    if (e->a)cinit_inner(c,t,p,e->a,cache);
    else czero(c,t,p,e->loc);
    return;
  }
  if (t->kind!=TY_ARRAY&&!crecord(t)) {
    if (!e->a) {
      /* Zero-initialized float subobjects carry their float literal op, not
         integer CONST with an f32/f64/f80 type (important for x87 legalization). */
      CV zero = t->kind == TY_FLOAT ? cfloat(c,t,0,e->loc) : cint(c,t,0,e->loc);
      cstore(c,t,p,zero,e->loc);
    }
    else cinit_inner(c,t,p,e->a,cache);
    return;
  }
  czero(c,t,p,e->loc);
  for (const Expr *x=e->a;x;x=x->next) {
    size_t xi = fe_expr_index(x);
    if (t->kind==TY_ARRAY||t->kind==TY_VECTOR) {
      CV dst = cptroff(c,p,cint(c,c->i64,xi*t->base->size,x->loc),x->loc);
      cinit_inner(c,t->base,dst,x,cache);
    }
    else {
      Field *f;
      if (t->kind==TY_UNION) {
        f = e->field;
        if (!f) {
          f = t->fields;
          while (f&&fe_field_is_padding(f))f = f->next;
        }
      } else {
        f = t->fields;
        for (size_t k=0;k<xi&&f;k++)f = f->next;
      }
      if (!f)fe_error(x->loc,"excess record initializer");
      if (fe_field_is_padding(f))continue;
      CV dst = cptroff(c,p,cint(c,c->i64,f->offset,x->loc),x->loc);
      if (f->bit_width) {
        Expr lhs = {
          .kind = X_FIELD, .type = f->type, .field = f, .loc = x->loc
        };
        cwrite(c,&lhs,dst,cinit_value(c,f->type,x,cache));
      }
      else cinit_inner(c,f->type,dst,x,cache);
    }
  }
}
static void cinit(CL *c,Type *t,CV p,const Expr *e) {
  CInitOnce *cache = NULL;
  cinit_inner(c,t,p,e,&cache);
}
static bool cvolatile_storage(Type *t) {
  if (t->is_volatile)return true;
  if (t->kind==TY_ARRAY)return cvolatile_storage(t->base);
  if (crecord(t))for (Field *f=t->fields;f;f=f->next)if (cvolatile_storage(f->type))return true;
  return false;
}
static void cauto_clear(CL *c,CV p,CV bytes,bool vol,SrcLoc at) {
  CB done = cblock(c);
  cmemloop(c,p,cint(c,c->u8,0,at),bytes,true,false,vol,at,done);
  cplace(c,done,at);
}
/* Only source scopes without arbitrary labels/entries participate. Mark
   after cleanup effects, and reopen on each ordinary declaration execution. */
static void csan_scope_leave(CL *c,uint32_t target,SrcLoc l) {
  if (!c->san_scope||c->ended)return;
  for (uint32_t scope=c->cur_scope;scope&&scope!=target;scope=c->f->scope_parent[scope]) {
    size_t n = c->f->blocks[0].len;
    for (size_t k=0;k<n;++k) {
      const CirInst i = c->f->blocks[0].inst[k];
      if (i.op==CIR_LOCAL&&(i.subop&CIR_LOCAL_SAN_SCOPE)&&i.id<c->f->local_scope_cap&&c->f->local_scope[i.id]==scope)
      cir_asan_scope_marker(c->f,c->block,i.id,i.imm,true,l);
    }
  }
}
static void cdecl(CL *c,const Stmt *s) {
  Var *v = s->var;
  if (!v||v->native_immediate_alias)return;
  /* Explicit declarator bounds precede the initializer. Inferred pointers
     get their bounds from the expression, whose own scope can contain the
     declarations that compute and capture those bounds. */
  if (!v->inferred_vm)ccapture(c,v->type);
  if (!v->local||v->kind!=V_OBJECT)return;
  CHome *home = (c->inline_active || v->cir_direct_scalar) ? cfind_home(c,v) : NULL;
  if (home&&home->value_only) {
    CV value = cexpr(c,v->initializer);
    home->value = ccast(c,v->initializer->type,value,v->type,v->loc);
    return;
  }
  if (cvla(v->type)) {
    CV bytes, object = cvla_object(c,s,v->type,&bytes);
    cbind_at(c,v,object);
    if (v->initializer&&(v->initializer->kind!=X_INIT_LIST||v->initializer->a))
    fe_error(v->loc,"variable length arrays require an empty initializer");
    if (v->initializer||v->auto_zero)cauto_clear(c,object,bytes,cvolatile_storage(v->type),v->loc);
  } else {
    if (c->cur_scope&&!c->fn->has_nested&&!(v->rare&&v->rare->capture_slot)) {
      CV ptr = chome(c,v);
      if (ptr) {
        cir_set_local_scope(c->f,ptr,c->cur_scope);
        if (c->san_scope&&v->type->size) {
          for (size_t k=0;k<c->f->blocks[0].len;++k) {
            CirInst *i = &c->f->blocks[0].inst[k];
            if (i->op==CIR_LOCAL&&i->id==ptr) {
              i->subop |= CIR_LOCAL_SAN_SCOPE;
              cir_asan_scope_marker(c->f,c->block,ptr,v->type->size,false,v->loc);
              break;
            }
          }
        }
      }
    }
    if (v->initializer) {
      cinit(c,v->type,chome(c,v),v->initializer);
      if (v->inferred_vm)ccapture(c,v->type);
    } else if (v->auto_zero&&v->type->size) {
      CV object = chome(c,v);
      bool vol = cvolatile_storage(v->type);
      if (v->type->size<=128)czero_widths(c,v->type,object,v->loc,vol);
      else cauto_clear(c,object,cint(c,c->u64,v->type->size,v->loc),vol,v->loc);
    }
  }
  if (fe_var_cleanup_fn(v)&&!cvla(v->type))(void)center_lifetime(c,s);
}
