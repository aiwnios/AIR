/* Keep the order operands in the AST even when AIR strengthens a legal
   operation to sequential consistency: their side effects still happen. */
#include "atomic_builtin.h"
typedef enum {
  ATOMIC_C, ATOMIC_GNU_FETCH, ATOMIC_GNU_FETCH_NEW, ATOMIC_GNU_N
} AtomicBuiltinFlavor;

static int gnu_atomic_order(Parser *p,Expr *e) {
  if (!p_is_ice(e))return -1;
  uint64_t lo, hi;
  p_const_words(p,e,&lo,&hi);
  if (hi||lo>5)fe_error(e->loc,"GNU atomic memory order must be in [0, 5]");
  return (int)lo;
}
static bool atomic_underaligned_pointer(Expr *,unsigned,unsigned);
static bool atomic_underaligned_object(Expr *e,unsigned width,unsigned depth) {
  if (depth>128)return true;
  /* A nested member can inherit reduced alignment from an outer field.
       Array decay and subscripting must not erase that field provenance. */
  while (e->kind==X_FIELD) {
    if (fe_field_alignment(e->field)<width)return true;
    e = e->a;
  }
  if (e->kind==X_INDEX||e->kind==X_DEREF)
  return atomic_underaligned_pointer(e->a,width,depth+1);
  return false;
}
static bool atomic_underaligned_pointer(Expr *e,unsigned width,unsigned depth) {
  if (depth>128)return true;
  while (e->kind==X_CAST) {
    Expr *source = e->a;
    if (source->type->kind==TY_ARRAY)
    return atomic_underaligned_object(source,width,depth+1);
    if (!ptr(source->type)) {
      if ((width&(width-1u))==0&&fe_is_integer(source->type)&&p_is_ice(source))
      return (p_const(NULL,source)&(width-1u)) != 0;
      return false;
    }
    e = source;
  }
  if (e->kind==X_ADDR)return atomic_underaligned_object(e->a,width,depth+1);
  if ((e->kind==X_ADD||e->kind==X_SUB)&&ptr(e->a->type)) {
    unsigned stride = e->a->type->base->size;
    if (stride%width&&(!p_is_ice(e->b)||(p_const(NULL,e->b)%width)*stride%width))
    return true;
    return atomic_underaligned_pointer(e->a,width,depth+1);
  }
  return false;
}
static bool atomic_underaligned_address(Expr *e,unsigned width) {
  return width && atomic_underaligned_pointer(e,width,0);
}
/* Only the x86-64 native target is accepted by the C23 compiler. The
   null alignment hint means a naturally aligned object, not address zero
   as a runtime access. Do not claim a lock-free width we cannot lower. */
static bool gnu_lock_free(unsigned width,Expr *address) {
  if (width!=1&&width!=2&&width!=4&&width!=8)return false;
  if (width==1||nullvalue(address))return true;
  if (atomic_underaligned_address(address,width))return false;
  while (address->kind==X_CAST) {
    Expr *source = address->a;
    if (fe_is_integer(source->type)&&p_is_ice(source))
    return !(p_const(NULL,source)&(width-1u));
    if (!ptr(source->type))return false;
    address = source;
  }
  return ptr(address->type) && address->type->base->align >= width;
}
static Expr *gnu_atomic_lock_free(Parser *p,Tok op) {
  p_expect(p,"(");
  Expr *size = p_value(p_assignment(p));
  p_expect(p,",");
  Expr *address = p_value(p_assignment(p));
  p_expect(p,")");
  if (!ptr(address->type)&&!nullvalue(address))
  fe_error(address->loc,"atomic lock-free alignment hint must be a pointer or null");
  bool always = fe_eq(op,"__atomic_always_lock_free");
  Type *r = fe_basic(TY_BOOL,1), *count = usize();
  size = assign_in(p,size,count);
  if (p_is_ice(size)) {
    uint64_t width = p_const(p,size);
    if (width<=8&&gnu_lock_free((unsigned)width,address))
    return integer(op.loc,r,1);
    if (always)return integer(op.loc,r,0);
  }
  if (always)fe_error(size->loc,"atomic_always_lock_free requires a constant size");
  /* An undecidable runtime query follows the libatomic size/address ABI.
       Unlike the compile-time query, this evaluates both arguments. */
  Type *pt = fe_ptr(fe_basic(TY_VOID,0)), *fn = fe_basic(TY_FN,0);
  Var *a = fe_ast_alloc(sizeof(*a)), *b = fe_ast_alloc(sizeof(*b)),
      *callee = fe_ast_alloc(sizeof(*callee));
  *a = (Var){
    .kind = V_OBJECT, .type = count, .next = b, .loc = op.loc
  };
  *b = (Var){.kind = V_OBJECT, .type = pt, .loc = op.loc};
  fn->base = r;
  fn->prototype = true;
  fn->params = a;
  *callee = (Var){
    .kind = V_FUNCTION, .name = op.text,
    .type = fn, .loc = op.loc, .external = true
  };
  fe_var_rare_ensure(callee)->asm_name = "__atomic_is_lock_free";
  Expr *target = mk(X_VAR,fn,op.loc,NULL,NULL);
  target->var = callee;
  size->next = p_convert(address,pt);
  return mk(X_CALL,r,op.loc,target,size);
}
static Expr *gnu_atomic_flag(Parser *p,Tok op,bool clear) {
  p_expect(p,"(");
  Expr *object = p_value(p_assignment(p));
  p_expect(p,",");
  Expr *order = p_value(p_assignment(p));
  p_expect(p,")");
  if (!ptr(object->type)||object->type->base->kind==TY_FN)
  fe_error(object->loc,"atomic flag operation requires an object pointer");
  if (object->type->base->is_const)
  fe_error(object->loc,"atomic object is read-only");
  if (!fe_is_integer(order->type))fe_error(order->loc,"atomic memory order must be integer");
  int kind = gnu_atomic_order(p,order);
  if (clear&&(kind==1||kind==2||kind==4))
  fe_error(order->loc,"consume, acquire and acq_rel memory orders are not valid for an atomic clear");
  /* The pointer's C pointee is not the memory access width. GCC defines
       these operations on the first byte even with a wider or void pointer. */
  Type *r = clear ? fe_basic(TY_VOID,0) : fe_basic(TY_BOOL,1);
  object->next = p_convert(order,sint());
  Expr *e = mk(X_ATOMIC,r,op.loc,object,NULL);
  e->int_bytes = clear ? "flag_clear" : "flag_test_and_set";
  return e;
}
static void gnu_validate_atomic_orders(Expr **args,unsigned first_order,
                                        const int orders[2],bool load,bool store,bool cmp) {
  if (load&&(orders[0]==3||orders[0]==4))
  fe_error(args[first_order]->loc,"release and acq_rel memory orders are not valid for an atomic load");
  if (store&&(orders[0]==1||orders[0]==2||orders[0]==4))
  fe_error(args[first_order]->loc,"consume, acquire and acq_rel memory orders are not valid for an atomic store");
  if (cmp&&(orders[1]==3||orders[1]==4))
  fe_error(args[first_order+1]->loc,"release and acq_rel are not valid compare-exchange failure memory orders");
  if (cmp&&orders[0]>=0&&orders[1]>=0) {
    /* Match GCC's accepted pairs, including RELEASE success with
           CONSUME/ACQUIRE failure. Our locked CAS is strong enough for
           both sides. Numeric ordering alone cannot check this table. */
    static const unsigned failures[] = {1u, 3u, 7u, 7u, 7u, 39u};
    if (!(failures[orders[0]]&(1u<<orders[1])))
    fe_error(args[first_order+1]->loc,"compare-exchange failure memory order is stronger than success memory order");
  }
}
static Expr *library_designator(Tok,const char *,Type *,Type *const *,size_t,bool);
static Expr *gnu_atomic_wide_call(Tok op,const char *name,bool sized,Type *result,
                                  Expr **args,unsigned n,bool cmp) {
  /* GCC's size-suffixed libatomic ABI passes the 128-bit value directly.
       As for the generic ABI, the runtime compare is strong and takes no
       weak parameter. Its source argument still must be evaluated once. */
  const char *symbol = op.text;
  if (!sized) {
    size_t len = strlen(name);
    char *buf = fe_ast_alloc(len+13);
    memcpy(buf,"__atomic_",9);
    memcpy(buf+9,name,len);
    memcpy(buf+9+len,"_16",4);
    symbol = buf;
  }
  Type *v = fe_basic(TY_VOID,0), *pt = fe_ptr(v), *types[6] = {0};
  Expr *list = NULL, **tail = &list;
  unsigned count = 0;
  for (unsigned i=0;i<n;++i) {
    if (cmp&&i==3)continue;
    Expr *e = args[i];
    if (!i||(cmp&&i==1))e = p_convert(e,pt);
    if (cmp&&i==2)e = mk(X_COMMA,e->type,e->loc,p_convert(args[3],v),e);
    types[count++] = e->type;
    *tail = e;
    tail = &e->next;
  }
  Expr *target = library_designator(op,symbol,result,types,count,false);
  return mk(X_CALL,result,op.loc,target,list);
}

/* GCC's scalar compare-exchange accepts the corresponding signed or
   unsigned integer as its expected buffer. These types share a complete
   native object representation, and C permits the corresponding integer
   type to access the object. Do not equate unrelated same-size types. */
static bool gnu_cas_corresponding(const Type *expected,const Type *object) {
  return expected->kind == TY_INT && object->kind == TY_INT &&
  expected->rank && expected->rank == object->rank &&
  !expected->is_plain_char && !object->is_plain_char &&
  !expected->address_space && expected->uns != object->uns &&
  expected->size == object->size && object->size <= 8 &&
  expected->bits == object->bits && object->bits == 8*object->size;
}

static bool gnu_cas_address_word(const Type *pointer,const Type *value) {
  /* GCC accepts integer desired operands as explicit conversions for
       this builtin, unlike assignment to a pointer. Support the
       representation-preserving native data/void pointer case only. */
  return pointer->kind == TY_PTR && pointer->base->kind != TY_FN &&
  !pointer->base->address_space && value->kind == TY_INT && value->rank &&
  value->size == pointer->size && value->bits == 8*pointer->size;
}

/* __atomic_load_4((const volatile void *)p, order) accesses four
   bytes regardless of the C type of p. Restore the width and qualifiers
   for the shared native/libatomic lowering; do not evaluate the address
   again or silently reinterpret a named-address-space pointer as flat. */
static Expr *gnu_sized_atomic_pointer(Expr *e,unsigned width,bool write) {
  Type *obj = ptr(e->type) ? e->type->base : NULL;
  if (!obj||obj->kind==TY_FN||obj->address_space)
  fe_error(e->loc,"sized atomic requires a generic object pointer");
  if (write&&obj->is_const)fe_error(e->loc,"sized atomic destination is read-only");
  Type *word = fe_integer(width*8,true,width==1?1:width==2?2:width==4?3:width==8?4:6);
  word->is_const = obj->is_const;
  word->is_volatile = obj->is_volatile;
  return p_convert(e,fe_ptr(word));
}

static Expr *atomic_builtin(Parser *p,Tok op,const char *name,AtomicBuiltinFlavor flavor,unsigned width) {
  if (!strcmp(name,"is_lock_free")) {
    p_expect(p,"(");
    Expr *arg = p_value(p_assignment(p));
    p_expect(p,")");
    if (!ptr(arg->type)||!arg->type->base->is_atomic)
    fe_error(op.loc,"operation requires pointer to atomic object");
    Type *t = arg->type->base;
    bool lock_free = (fe_is_integer(t) || ptr(t)) && t->align >= t->size &&
    (t->size == 1 || t->size == 2 || t->size == 4 || t->size == 8) &&
    (t->kind != TY_INT || t->bits == 8*t->size);
    Type *b = fe_basic(TY_BOOL,1);
    return mk(X_COMMA,b,op.loc,arg,integer(op.loc,b,lock_free));
  }
  bool fence = !strcmp(name,"thread_fence") || !strcmp(name,"signal_fence");
  bool load = !strcmp(name,"load"), store = !strcmp(name,"store"), ex = !strcmp(name,"exchange"),
      cmp = !strcmp(name,"compare_exchange");
  bool fetch = !strcmp(name,"fetch_add") || !strcmp(name,"fetch_sub")
      || !strcmp(name,"fetch_and") ||
  !strcmp(name,"fetch_or") || !strcmp(name,"fetch_xor") || !strcmp(name,"fetch_nand");
  bool gnu_fetch = flavor == ATOMIC_GNU_FETCH || flavor == ATOMIC_GNU_FETCH_NEW,
      gnu_n = flavor == ATOMIC_GNU_N;
  if ((gnu_fetch&&!fetch)||(!fence&&!load&&!store&&!ex&&!cmp&&!fetch))return NULL;
  unsigned n = fence ? 1 : load ? 2 : cmp ? (gnu_n ? 6u : 5u) : 3;
  Expr *args[6] = {0};
  p_expect(p,"(");
  for (unsigned i=0;i<n;i++) {
    if (i)p_expect(p,",");
    args[i] = p_value(p_assignment(p));
  }
  p_expect(p,")");
  Type *r = fe_basic(TY_VOID,0);
  bool wide_runtime = false;
  if (!fence) {
    if (width) {
      args[0] = gnu_sized_atomic_pointer(args[0],width,!load);
      if (cmp)args[1] = gnu_sized_atomic_pointer(args[1],width,true);
    }
    Type *pt = args[0]->type;
    if (!ptr(pt)||(flavor==ATOMIC_C&&!pt->base->is_atomic))
    fe_error(op.loc,gnu_n?"atomic operation requires an object pointer":"operation requires pointer to atomic object");
    Type *obj = pt->base;
    if (obj->address_space)fe_error(op.loc,"atomic access to an x86 named address space is unsupported");
    if (!load && obj->is_const)fe_error(op.loc,"atomic object is read-only");
    bool floating = flavor == ATOMIC_C && (load || store
        || ex) && obj->kind == TY_FLOAT && (obj->bits == 32 || obj->bits == 64);
    wide_runtime = (gnu_n
                    || gnu_fetch) && obj->kind == TY_INT && obj->size == 16
        && obj->bits == 128;
    if (!(fe_is_integer(obj)||ptr(obj)||floating) ||
           (!wide_runtime&&obj->size!=1&&obj->size!=2&&obj->size!=4&&obj->size!=8) ||
           (!gnu_fetch&&obj->kind==TY_INT&&obj->bits!=8*obj->size))
    fe_error(op.loc,"unsupported atomic scalar type");
    if (gnu_fetch&&((!fe_is_integer(obj)&&!ptr(obj))||fe_is_bool(obj)||
           obj->align<obj->size||atomic_underaligned_address(args[0],obj->size)))
    fe_error(op.loc,"GNU atomic fetch requires naturally aligned integer or pointer storage");
    if (gnu_n&&(obj->incomplete||obj->align<obj->size||atomic_underaligned_address(args[0],obj->size)))
    fe_error(op.loc,"GNU atomic operation requires naturally aligned scalar storage");
    Type *base = fe_ast_alloc(sizeof(*base));
    *base = *obj;
    base->is_atomic = base->is_volatile = base->is_const = base->is_restrict =
        false;
    bool address_fetch = fetch && ptr(base) && (gnu_fetch || !strcmp(name,"fetch_add")
        || !strcmp(name,"fetch_sub"));
    if (fetch&&!address_fetch&&(!fe_is_integer(base)||fe_is_bool(base)))
    fe_error(op.loc,"atomic fetch requires integer storage or a supported pointer operation");
    if (address_fetch) {
      if (gnu_fetch) {
        /* GNU pointer atomics operate on address bits with no
                   pointed-to type scaling, even for void pointers. */
        if (!fe_is_integer(args[1]->type)&&!ptr(args[1]->type)&&!nullvalue(args[1]))
        fe_error(args[1]->loc,"GNU atomic pointer fetch requires an integer or pointer operand");
        args[1] = p_convert(args[1],usize());
      } else if (!base->base->size||!fe_is_integer(args[1]->type))
      fe_error(op.loc,"atomic pointer fetch requires a complete pointed-to object and integer operand");
    }
    if (cmp) {
      Type *exp = args[1]->type;
      if (!ptr(exp)||exp->base->is_const||exp->base->is_atomic||
               (!compatible(exp->base,base)&&!(gnu_n&&gnu_cas_corresponding(exp->base,base))))
      fe_error(args[1]->loc,"compare-exchange expected operand must point to a compatible writable non-atomic value");
      args[2] = gnu_n && gnu_cas_address_word(base,args[2]->type) ?
      p_convert(args[2],base) : assign_in(p,args[2],base);
      r = fe_basic(TY_BOOL,1);
      if (gnu_n)args[3] = assign_in(p,args[3],r);
    } else {
      if (!load&&!address_fetch)args[1] = assign_in(p,args[1],base);
      if (!store)r = base;
    }
  }
  int orders[2] = {-1, -1};
  unsigned first_order = n-(cmp ? 2 : 1);
  for (unsigned i=first_order;i<n;i++) {
    if (!fe_is_integer(args[i]->type))fe_error(args[i]->loc,"atomic memory order must be integer");
    if (flavor!=ATOMIC_C)orders[i-first_order] = gnu_atomic_order(p,args[i]);
    args[i] = p_convert(args[i],sint());
  }
  if (gnu_n)gnu_validate_atomic_orders(args,first_order,orders,load,store,cmp);
  if (wide_runtime)return gnu_atomic_wide_call(op,gnu_n?name:op.text+9,width!=0,r,args,n,cmp);
  for (unsigned i=1;i<n;i++)args[i-1]->next = args[i];
  Expr *e = mk(X_ATOMIC,r,op.loc,args[0],NULL);
  e->int_bytes = name;
  e->integer = (gnu_fetch
                ? FE_ATOMIC_GNU_FETCH : 0) | (flavor == ATOMIC_GNU_FETCH_NEW
      ? FE_ATOMIC_FETCH_NEW : 0);
  return e;
}
static Expr *gnu_sync_builtin(Parser *p,Tok op,const FeSyncBuiltin *builtin,unsigned width) {
  p_expect(p,"(");
  Expr *args[3] = {0};
  for (unsigned i=0;i<builtin->operands;++i) {
    if (i)p_expect(p,",");
    args[i] = p_value(p_assignment(p));
  }
  /* GCC accepts a historical optional list of protected variables but
       ignores it without evaluation. __sync_synchronize takes no operands. */
  if (!width&&builtin->operands)while (p_accept(p,","))(void)p_assignment(p);
  p_expect(p,")");
  FeSyncKind kind = builtin->kind;
  Type *r = fe_basic(TY_VOID,0);
  uint64_t flags = 0;
  if (kind!=FE_SYNC_FENCE) {
    if (width)args[0] = gnu_sized_atomic_pointer(args[0],width,true);
    Type *object = ptr(args[0]->type) ? args[0]->type->base : NULL;
    if (!object||object->is_const||object->incomplete||
           (!fe_is_integer(object)&&!ptr(object))||fe_is_bool(object)||
           (object->size!=1&&object->size!=2&&object->size!=4&&object->size!=8)||
           (object->kind==TY_INT&&object->bits!=object->size*8)||
           object->align<object->size||atomic_underaligned_address(args[0],object->size))
    fe_error(args[0]->loc,"GNU sync requires naturally aligned writable integer or pointer storage");
    Type *value = fe_ast_alloc(sizeof(*value));
    *value = *object;
    value->is_atomic = value->is_const = value->is_volatile =
        value->is_restrict = false;
    bool fetch = kind == FE_SYNC_FETCH || kind == FE_SYNC_FETCH_NEW;
    for (unsigned i=1;i<builtin->operands;++i) {
      if (ptr(value)) {
        if (!fe_is_integer(args[i]->type)&&!ptr(args[i]->type)&&!nullvalue(args[i]))
        fe_error(args[i]->loc,"GNU sync pointer operation requires an integer or pointer operand");
        args[i] = p_convert(args[i],fetch?usize():value);
      } else args[i] = assign_in(p,args[i],value);
    }
    if (kind==FE_SYNC_RELEASE)args[0]->next = p_convert(integer(op.loc,usize(),0),value);
    else {
      for (unsigned i=1;i<builtin->operands;++i)args[i-1]->next = args[i];
      r = kind == FE_SYNC_BOOL_CAS ? fe_basic(TY_BOOL,1) : value;
    }
    if (fetch)flags = FE_ATOMIC_GNU_FETCH | (kind == FE_SYNC_FETCH_NEW
        ? FE_ATOMIC_FETCH_NEW : 0);
  }
  Expr *e = mk(X_ATOMIC,r,op.loc,args[0],NULL);
  e->int_bytes = builtin->op;
  e->integer = flags;
  return e;
}

static Expr *gnu_atomic_generic(Parser *p,Tok op) {
  bool load = fe_eq(op,"__atomic_load"), store = fe_eq(op,"__atomic_store");
  bool cmp = fe_eq(op,"__atomic_compare_exchange");
  unsigned n = load || store ? 3 : cmp ? 6 : 4, first_order = n-(cmp ? 2 : 1);
  Expr *args[6] = {0};
  p_expect(p,"(");
  for (unsigned i=0;i<n;++i) {
    if (i)p_expect(p,",");
    args[i] = p_value(p_assignment(p));
  }
  p_expect(p,")");
  unsigned buffers = load || store ? 2 : 3;
  unsigned width = 0;
  bool native = true;
  for (unsigned i=0;i<buffers;++i) {
    Type *t = ptr(args[i]->type) ? args[i]->type->base : NULL;
    if (!t||t->kind==TY_VOID||t->kind==TY_FN||t->incomplete||p_is_vm(t)||!t->size)
    fe_error(args[i]->loc,"generic atomic argument must point to a complete fixed-size object");
    if ((!i&&!load)||(i==1&&(load||cmp))||(i==2&&!cmp)) {
      if (t->is_const)fe_error(args[i]->loc,"generic atomic destination is read-only");
    }
    if (!i)width = t->size;
    else if (t->size!=width)fe_error(args[i]->loc,"generic atomic buffer has the wrong size");
    if (t->align<width||atomic_underaligned_address(args[i],width))native =
        false;
  }
  Type *r = fe_basic(cmp?TY_BOOL:TY_VOID,cmp?1:0);
  if (cmp)args[3] = assign_in(p,args[3],r);
  int orders[2] = {-1, -1};
  for (unsigned i=first_order;i<n;++i) {
    if (!fe_is_integer(args[i]->type))fe_error(args[i]->loc,"atomic memory order must be integer");
    orders[i-first_order] = gnu_atomic_order(p,args[i]);
    args[i] = p_convert(args[i],sint());
  }
  gnu_validate_atomic_orders(args,first_order,orders,load,store,cmp);
  if (native&&(width==1||width==2||width==4||width==8)) {
    for (unsigned i=1;i<n;++i)args[i-1]->next = args[i];
    Expr *e = mk(X_ATOMIC,r,op.loc,args[0],NULL);
    e->int_bytes = load ? "generic_load" : store ? "generic_store" : cmp
        ? "generic_compare_exchange" : "generic_exchange";
    e->integer = width;
    return e;
  }
  /* GCC's libatomic fallback is a byte-size ABI, even for an aggregate
       with internal padding. The fallback implements strong compare-and-
       exchange and takes no weak parameter. Evaluate that argument once
       anyway, as part of the desired pointer argument. */
  Type *v = fe_basic(TY_VOID,0), *pt = fe_ptr(v), *count = usize();
  Type *types[6] = {count, pt, pt, NULL, NULL, NULL};
  Expr *start = integer(op.loc,count,width), **tail = &start->next;
  for (unsigned i=0,k=1;i<n;++i) {
    if (cmp&&i==3)continue;
    Expr *e = args[i];
    if (i<buffers) {
      types[k++] = pt;
      e = p_convert(e,pt);
      if (cmp&&i==2)e = mk(X_COMMA,pt,e->loc,p_convert(args[3],v),e);
    } else types[k++] = sint();
    *tail = e;
    tail = &e->next;
  }
  Expr *target = library_designator(op,op.text,r,types,n+1-cmp,false);
  return mk(X_CALL,r,op.loc,target,start);
}
