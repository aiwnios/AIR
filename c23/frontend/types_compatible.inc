typedef struct EnumDef EnumDef;
typedef struct Enumerator Enumerator;
struct Enumerator {
  Var *var;
  Enumerator *next;
};
struct EnumDef {
  Type *tag, *fixed;
  Enumerator *values;
  EnumDef *next;
};
/* Scratch for a single enum body. Keep the list authoritative for declaration
   recovery, compatibility and type finalization; indexing a whole scope would
   incorrectly conflate shadowing and C23 redeclarations with duplicates. */
typedef struct {
  Enumerator **slots;
  size_t capacity, count;
} EnumSeen;
static Enumerator **enum_seen_slot(EnumSeen *seen,const char *name) {
  size_t i = fe_name_hash(name)&(seen->capacity-1);
  while (seen->slots[i] && strcmp(seen->slots[i]->var->name,name))
  i = (i+1)&(seen->capacity-1);
  return &seen->slots[i];
}
static Enumerator *enum_seen_find(EnumSeen *seen,Enumerator *list,Tok name,Enumerator ***slot) {
  /* No allocation for a body of 16 or fewer. Above that grow at half-full;
     only the scratch table changes address, never enumerators or their Vars. */
  if (seen->count>=16 && seen->count>=seen->capacity/2) {
    if (seen->count>SIZE_MAX/4/sizeof *seen->slots)fe_error(name.loc,"too many enumerators");
    size_t capacity = 4*seen->count;
    free(seen->slots);
    seen->slots = fe_alloc(capacity*sizeof *seen->slots);
    seen->capacity = capacity;
    for (Enumerator *e=list;e;e=e->next)*enum_seen_slot(seen,e->var->name) = e;
  }
  if (seen->slots) {
    *slot = enum_seen_slot(seen,name.text);
    return **slot;
  }
  while (list && strcmp(list->var->name,name.text))list = list->next;
  return list;
}
static EnumDef *enum_defs;
static EnumDef *enum_definition(Type *t) {
  for (EnumDef *d=enum_defs;d;d=d->next)if (d->tag==t)return d;
  return NULL;
}
typedef struct ActiveTag ActiveTag;
struct ActiveTag {
  Type *tag;
  ActiveTag *outer;
};
static ActiveTag *active_tags;
typedef struct Comparing Comparing;
struct Comparing {
  Type *left, *right;
  Comparing *outer;
};
static bool compare_types(Type *a,Type *b,bool skipq,bool strict,bool anon,Comparing *stack) {
  if (a==b)return true;
  if (!a||!b)return false;
  if (a->address_space!=b->address_space)return false;
  if (!skipq && (a->is_const!=b->is_const||a->is_volatile!=b->is_volatile||a->is_atomic!=b->is_atomic||a->is_restrict!=b->is_restrict))return false;
  if (a->kind!=b->kind) {
    if (strict)return false;
    if (a->kind==TY_ENUM && fe_is_integer(b))return compare_types(a->base,b,true,false,false,stack);
    if (b->kind==TY_ENUM && fe_is_integer(a))return compare_types(a,b->base,true,false,false,stack);
    return false;
  }
  /* Recursive records are compared coinductively. The pair is initially
     assumed compatible only while all of its member constraints are tested. */
  for (Comparing *p=stack;p;p=p->outer)if (p->left==a&&p->right==b)return true;
  Comparing item = {a, b, stack};
  stack = &item;
  switch (a->kind) {
    case TY_VECTOR : return a->count == b->count && compare_types(a->base,b->base,false,strict,false,stack);
    case TY_COMPLEX : return compare_types(a->base,b->base,false,strict,false,stack);
    case TY_ARRAY :
    if (strict && (a->count!=b->count||a->incomplete!=b->incomplete))return false;
    if (!a->incomplete&&!b->incomplete&&!fe_vla_dimension(a)&&!fe_vla_dimension(b)&&a->count!=b->count)return false;
    /* fall through */
    case TY_PTR : return compare_types(a->base,b->base,false,strict,false,stack);
    case TY_FN : {
      if (a->ms_abi!=b->ms_abi||a->preserve_none!=b->preserve_none)return false;
      if (!compare_types(a->base,b->base,false,strict,false,stack))return false;
      if (!a->prototype||!b->prototype) {
        if (strict && a->prototype!=b->prototype)return false;
        if (!a->prototype&&!b->prototype)return true;
        Type *proto = a->prototype ? a : b, *legacy = a->prototype ? b : a;
        if (proto->vararg)return false;
        if (legacy->old_style) {
          Var *x = proto->params, *y = legacy->params;
          for (;x&&y;x=x->next,y=y->next)
          if (!compare_types(x->type,fe_default_arg_type(y->type),true,strict,false,stack))return false;
          return !x && !y;
        }
        for (Var *v=proto->params;v;v=v->next)
        if (fe_default_arg_type(v->type)!=v->type)return false;
        return true;
      }
      if (a->vararg!=b->vararg)return false;
      Var *i = a->params, *j = b->params;
      for (;i&&j;i=i->next,j=j->next)if (!compare_types(i->type,j->type,true,strict,false,stack))return false;
      return !i && !j;
    }
    case TY_ENUM : case TY_STRUCT : case TY_UNION : {
      Type *aid = fe_type_tag_identity(a), *bid = fe_type_tag_identity(b);
      if (aid && aid==bid)return true;
      if (!anon) {
        /* A structurally compatible tag from a different scope is still a
         distinct type for typedef and same-scope member redeclarations. */
        const char *an = fe_type_tag_name(a), *bn = fe_type_tag_name(b);
        if (strict)return false;
        if (!a->structural_tag||!b->structural_tag||!an||!bn||strcmp(an,bn))return false;
        if (a->incomplete||b->incomplete) {
          /* An active definition is not an opaque forward declaration.
           A different-scope tag cannot match it before its members or
           enumerators are known. The same tag already matched by identity. */
          for (ActiveTag *p=active_tags;p;p=p->outer)
          if ((a->incomplete&&p->tag==aid)||
             (b->incomplete&&p->tag==bid))return false;
          return true;
        }
      }
      if (a->align!=b->align || a->size!=b->size)return false;
      if (a->kind==TY_ENUM) {
        EnumDef *x = enum_definition(aid), *y = enum_definition(bid);
        if (!x||!y)return false;
        if (!!x->fixed!=!!y->fixed || (x->fixed&&!compare_types(x->fixed,y->fixed,false,strict,false,stack)))return false;
        size_t nx = 0, ny = 0;
        for (Enumerator *i=x->values;i;i=i->next) {
          nx++;
          Enumerator *j = y->values;
          while (j&&strcmp(j->var->name,i->var->name))j = j->next;
          if (!j||i->var->enum_value!=j->var->enum_value||i->var->enum_value_hi!=j->var->enum_value_hi)return false;
        }
        for (Enumerator *j=y->values;j;j=j->next)ny++;
        return nx == ny;
      }
      Field *i = a->fields, *j = b->fields;
      for (;i&&j;i=i->next,j=j->next) {
        /* Flexible members must correspond to flexible members. A sized
         member can fit into the same tail padding without making the
         declarations structurally compatible. This is different from
         compatible array bounds under a pointer in an ordinary member. */
        bool iflex = i->type->kind == TY_ARRAY && i->type->incomplete;
        bool jflex = j->type->kind == TY_ARRAY && j->type->incomplete;
        if (iflex!=jflex) {
          /* GNU zero-length members have the same compatibility as a
           flexible tail in separate compatible types, but a positive
           explicitly sized member (or a VLA) does not. */
          Type *sized = iflex ? j->type : i->type;
          if (strict||sized->kind!=TY_ARRAY||sized->count||fe_vla_dimension(sized))return false;
        }
        if (!!i->name!=!!j->name || (i->name&&strcmp(i->name,j->name)) || i->bit_width!=j->bit_width ||
         i->offset!=j->offset||i->bit_offset!=j->bit_offset||i->type->align!=j->type->align||
         !compare_types(i->type,j->type,false,strict,!i->name,stack))return false;
      }
      return !i && !j;
    }
    default : return a->bits == b->bits && a->rank == b->rank
        && a->uns == b->uns && a->is_plain_char == b->is_plain_char
        && a->float_family == b->float_family;
  }
}
bool fe_types_identical(Type *a,Type *b) {
  return compare_types(a,b,false,true,false,NULL);
}
static bool same_member_type(Type *a,Type *b,bool compare_members) {
  return compare_types(a,b,false,true,compare_members,NULL);
}
bool fe_types_compatible(Type *a,Type *b,bool skipq) {
  return compare_types(a,b,skipq,false,false,NULL);
}
/* GNU's type-comparison builtin removes the outermost qualification.
   Array dimensions do not introduce a pointer qualification boundary. */
bool fe_builtin_types_compatible(Type *a,Type *b) {
  while (a->kind==TY_ARRAY&&b->kind==TY_ARRAY) {
    if (!a->incomplete&&!b->incomplete&&!fe_vla_dimension(a)&&!fe_vla_dimension(b)&&a->count!=b->count)
    return false;
    a = a->base;
    b = b->base;
  }
  return fe_types_compatible(a,b,true);
}
