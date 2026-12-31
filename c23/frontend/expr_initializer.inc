static Expr *zero(Type *t,SrcLoc at) {
  if (t->kind==TY_COMPLEX)return complex_from_real(mk(X_FLOAT,t->base,at,NULL,NULL),t);
  if (aggregate(t)||t->kind==TY_ARRAY||t->kind==TY_VECTOR)return mk(X_INIT_LIST,t,at,NULL,NULL);
  if (t->kind==TY_FLOAT)return mk(X_FLOAT,t,at,NULL,NULL);
  return integer(at,t,0);
}
static void complete_array(Type *t,size_t n,SrcLoc at) {
  if (n>UINT_MAX || (t->base->size && n>UINT_MAX/t->base->size))fe_error(at,"array initializer too large");
  t->count = n;
  t->size = (unsigned)(n*t->base->size);
  t->incomplete = false;
}
/* A cursor identifies the current subobject relative to this pair of braces.
   Advancing from the deepest designator handles both brace elision and the
   implicit item immediately following a nested designator. */
typedef struct {
  Type *parent;
  size_t index;
  Field *field;
  size_t range_first, range_last;
  bool ranged;
} MemberPos;
typedef struct {
  MemberPos *data;
  size_t n, cap;
  Field *flex_field;
  Type *flex_array; /* object-only incomplete view, never a record member type */
  Expr **next_slot;
  size_t next_index; /* root array only; invalidated on every other write */
} Cursor;
static Type *copy_type(Type *t) {
  Type *copy = fe_ast_alloc(sizeof(*copy));
  *copy = *t;
  return copy;
}
static Field *next_init_field(Field *f,size_t *i) {
  while (f&&fe_field_is_padding(f)) {
    f = f->next;
    ++*i;
  }
  return f;
}
static void cursor_push(Cursor *c,Type *t,size_t i,Field *f) {
  /* Array/vector types use the fields/base union for an element type. */
  if (t->kind==TY_ARRAY||t->kind==TY_VECTOR)f = NULL;
  f = next_init_field(f,&i);
  if (t->kind==TY_UNION)i = 0;
  if (c->n==c->cap) {
    c->cap = c->cap ? 2*c->cap : 8;
    MemberPos *grown = realloc(c->data,c->cap*sizeof *grown);
    if (!grown)fe_error((SrcLoc){0},"out of memory");
    c->data = grown;
  }
  c->data[c->n++] = (MemberPos){.parent = t, .index = i, .field = f};
}
static Type *member_type(const Cursor *c,MemberPos m,SrcLoc at) {
  if (m.parent->kind==TY_VECTOR) {
    if (m.index>=m.parent->count)fe_error(at,"excess vector initializer lanes");
    return m.parent->base;
  }
  if (m.parent->kind==TY_ARRAY) {
    if (!m.parent->incomplete && m.index>=m.parent->count)fe_error(at,"excess array initializer");
    if (m.index>=UINT_MAX/(m.parent->base->size?m.parent->base->size:1))fe_error(at,"array initializer too large");
    return m.parent->base;
  }
  if (!m.field)fe_error(at,"excess member initializer");
  Type *t = m.field->type;
  if (t->kind==TY_ARRAY&&t->incomplete) {
    if (m.field!=c->flex_field)fe_error(at,"flexible array member initializer requires a GNU static object");
    return c->flex_array;
  }
  return t;
}
static void cursor_next(Cursor *c) {
  while (c->n) {
    MemberPos *m = &c->data[c->n-1];
    m->index++;
    if (m->parent->kind==TY_ARRAY||m->parent->kind==TY_VECTOR) {
      if (m->parent->incomplete||m->index<m->parent->count)return;
    } else if (m->parent->kind!=TY_UNION && m->field) {
      m->field = next_init_field(m->field->next,&m->index);
      if (m->field)return;
    }
    c->n--;
  }
}
/* Initializer lists are sparse: each element records its position in the
   aggregate. The object is zeroed before the list is consumed, so skipped
   positions need neither an AST node nor a store. Elements stay sorted and
   unique; a later designator replaces or merges the element at its index. */
static void init_write(Expr *root,Cursor *c,Expr *item,SrcLoc at) {
  Expr *list = root;
  /* A Cursor belongs to one pair of braces. A sequential root-array write
       can start at the link we just left, rather than rewalking its prefix.
       Invalidate before any replacement or nested write. */
  bool flat_array = c->n == 1 && c->data[0].parent->kind == TY_ARRAY;
  Expr **next = flat_array
      && c->data[0].index == c->next_index ? c->next_slot : NULL;
  c->next_slot = NULL;
  for (size_t level=0;level<c->n;level++) {
    MemberPos m = c->data[level];
    Type *t = member_type(c,m,at);
    if (m.parent->kind==TY_UNION) {
      if (list->field!=m.field)list->a = NULL;
      list->field = m.field;
    }
    Expr **slot = level == 0 && next ? next : &list->a;
    while (*slot&&fe_expr_index(*slot)<m.index)slot = &(*slot)->next;
    if (level+1==c->n) {
      fe_expr_set_index(item,m.index);
      if (*slot&&fe_expr_index(*slot)==m.index)item->next = (*slot)->next;
      else item->next = *slot;
      *slot = item;
      if (flat_array) {
        c->next_slot = &item->next;
        c->next_index = m.index+1;
      }
    } else {
      Expr *old = *slot;
      if (!old||fe_expr_index(old)!=m.index||old->kind!=X_INIT_LIST||old->has_range_init) {
        Expr *newlist = mk(X_INIT_LIST,t,at,NULL,NULL);
        fe_expr_set_index(newlist,m.index);
        if (old&&fe_expr_index(old)==m.index) {
          newlist->next = old->next;
          /* A constant string is an array image. Preserve its
                       unmodified elements in a later nested designator.
                       A saved runtime aggregate instead initializes this
                       whole object, so a nested override replaces it. */
          if (t->kind==TY_ARRAY&&old->kind==X_STRING&&!old->has_range_init) {
            unsigned width = t->base->size;
            Expr **entry = &newlist->a;
            for (size_t i=0;i<old->len;i+=width) {
              uint64_t word = 0;
              for (unsigned j=0;j<width;j++)word |= (uint64_t)(unsigned char)old->str_bytes[i+j]
                  << (8*j);
              Expr *image = integer(old->loc,t->base,word);
              fe_expr_set_index(image,i/width);
              *entry = image;
              entry = &image->next;
            }
          }
        } else newlist->next = old;
        *slot = newlist;
        list = newlist;
      } else list = old;
    }
  }
}
static bool range_constant(Expr *e);
static const Expr *range_constant_object(const Expr *e) {
  const Expr *x = e;
  while (x->kind==X_CAST)x = x->a;
  if (x->kind==X_VAR&&fe_var_initializer(x->var)&&
       (x->var->is_constexpr||!strncmp(x->var->name,".c23.compound.",14)))
  return fe_var_initializer(x->var);
  return NULL;
}
/* GNU stores a nonconstant range initializer as one saved value. In
   particular a saved record is opaque to a later nested override, while
   a constant braced image can still be updated member by member. */
static bool range_constant(Expr *e) {
  if (e->kind==X_INIT_LIST) {
    for (Expr *x=e->a;x;x=x->next)if (!range_constant(x))return false;
    return true;
  }
  if (e->kind==X_COMPLEX_VALUE)return range_constant(e->a) && range_constant(e->b);
  if (constant_form(e)||p_is_ice(e)||fe_static_asm_addressable(e))return true;
  if (e->kind==X_COND&&p_is_ice(e->a))
  return range_constant(p_const_truth(NULL,e->a)?e->b:e->c);
  const Expr *object = range_constant_object(e);
  return object && object != e && range_constant((Expr*)object);
}
static Expr *range_clone(const Expr *e) {
  Expr *r = fe_ast_alloc(sizeof(*r));
  *r = *e;
  r->next = NULL;
  fe_expr_clone_meta(r,e);
  if (e->kind==X_INIT_LIST&&!e->has_range_init) {
    /* Descendant overrides must not modify another member of the range
           or the original immutable recipe. Non-list expressions are pure
           AST shapes and can share their non-initializer children. */
    Expr **dst = &r->a;
    for (const Expr *x=e->a;x;x=x->next) {
      *dst = range_clone(x);
      dst = &(*dst)->next;
    }
    *dst = NULL;
  }
  return r;
}
static void range_write(Expr *root,Cursor *c,size_t level,const Expr *value,
                        const Expr *saved,SrcLoc at) {
  if (level==c->n) {
    Expr *item;
    if (saved) {
      item = fe_ast_alloc(sizeof(*item));
      *item = *value;
      item->next = NULL;
      item->has_range_init = 0;
      item->large_index = 0;
      fe_expr_set_range_init(item,saved);
    } else item = range_clone(value);
    init_write(root,c,item,at);
    return;
  }
  MemberPos *m = &c->data[level];
  if (!m->ranged) {
    range_write(root,c,level+1,value,saved,at);
    return;
  }
  for (size_t n=m->range_first;;n++) {
    m->index = n;
    range_write(root,c,level+1,value,saved,at);
    if (n==m->range_last)break;
  }
}
static const char constexpr_representation[] =
    "'constexpr' initializer not representable in type of object";
static Expr *string_init(Type *t,Expr *e,bool exact) {
  size_t units = e->len / e->type->base->size, width = t->base->size;
  Type *src = e->type->base, *dst = t->base;
  /* Byte strings can initialize any of the three character types. Wider
       strings require an element type compatible with the code unit type,
       not just an integer of the same width. Ignore cv but not _Atomic. */
  bool valid = !dst->is_atomic && (src->size == 1 ?
      dst->kind == TY_INT && dst->rank == 1 && dst->bits == 8 :
      fe_types_compatible(src,dst,true));
  if (!valid) {
    const char *name = src->is_plain_char ? "char" : src->size == 1
        ? "unsigned char" :
    src->size == 2 ? "unsigned short" : src->uns ? "unsigned int" : "int";
    fe_semantic_error(e->loc,"cannot initialize array from a string literal with type array of '%s'",name);
    /* Never copy bytes using the wrong element width. Complete an
           unknown bound so later declarations can still be checked. */
    if (t->incomplete)complete_array(t,units,e->loc);
    return zero(t,e->loc);
  }
  if (t->incomplete)complete_array(t,units,e->loc);
  if (units-1>t->count)fe_error(e->loc,"string exceeds array bound");
  if (e->len>t->size)e->len = t->size;
  if (exact&&e->type->base->uns!=t->base->uns) {
    /* The bytes encode values in the literal's element type
           (including plain-char mode and C23's unsigned u8 type).
           Copying the representation is ordinarily permitted, but
           constexpr requires each destination value to be exact. */
    for (size_t i=width-1;i<e->len;i+=width)if ((unsigned char)e->str_bytes[i]&128) {
      fe_semantic_error(e->loc,"%s",constexpr_representation);
      break;
    }
  }
  e->type = t;
  return e;
}
/* C23 constexpr initialization is stricter than ordinary assignment.
   Check the source value before the implicit conversion; a written cast
   has already changed the expression's value and is not rejected here. */
static Expr *init_assignment(Parser *p,Expr *e,Type *t,bool exact,bool arithmetic_detail) {
  if (exact&&t->kind==TY_COMPLEX) {
    if (arith(e->type)) {
      Expr *re = init_assignment(p,e,t->base,true,true);
      return complex_from_real(re,t);
    }
    Expr *re, *im;
    if (p_constant_complex_parts(e,&re,&im)) {
      re = init_assignment(p,re,t->base,true,true);
      im = init_assignment(p,im,t->base,true,true);
      return mk(X_COMPLEX_VALUE,t,e->loc,re,im);
    }
  }
  if (exact&&fe_is_integer(t)&&!p_is_ice(e)) {
    if (ptr(e->type)||e->type->kind==TY_ARRAY)
    fe_semantic_error(e->loc,"initialization of integer from pointer without a cast");
    fe_semantic_error(e->loc,constexpr_arithmetic(e)?
            "'constexpr' integer initializer is not an integer constant expression":
            "initializer element is not constant");
    return zero(t,e->loc);
  }
  if (exact&&t->kind==TY_FLOAT) {
    if (e->type->kind==TY_COMPLEX) {
      fe_semantic_error(e->loc,"'constexpr' initializer for a real type is of complex type");
      return zero(t,e->loc);
    }
    if (!constexpr_arithmetic(e)) {
      fe_semantic_error(e->loc,"initializer element is not a constant expression");
      if (arithmetic_detail)
      fe_semantic_error(e->loc,"'constexpr' initializer is not an arithmetic constant expression");
      return zero(t,e->loc);
    }
  }
  if (exact&&fe_is_integer(e->type)) {
    if (fe_is_integer(t)||t->kind==TY_FLOAT) {
      FoldWord v = const_value(p,e);
      bool negative = !e->type->uns && (FoldSigned)v < 0;
      FoldWord magnitude = negative ? 0-v : v;
      bool fits = true;
      if (fe_is_bool(t))fits = !negative && magnitude <= 1;
      else if (fe_is_integer(t)) {
        unsigned n = t->bits;
        FoldWord lim = (FoldWord)1 << (n-1);
        fits = t->uns ? !negative && (n == 128 || magnitude < lim*2)
        : negative ? magnitude <= lim : magnitude < lim;
      } else {
        unsigned precision = t->bits == 16 ? (t->float_family == FE_FLOAT_BF16
            ? 8 : 11) : t->bits == 32 ? 24 : t->bits == 64 ? 53 : t->bits == 128
            ? 113 : 64;
        /* Only binary16 has an exponent range smaller than the
                   integer carrier. Its largest finite value is below 2^16;
                   the significand check also excludes the final 31 integers. */
        if (t->bits==16&&t->float_family!=FE_FLOAT_BF16&&(magnitude>>16))
        fits = false;
        /* The low bits falling below the significand must all be
                   zero. This uses the integer carrier even for _BitInt(128). */
        FoldWord limit = (FoldWord)1 << precision;
        while (magnitude>=limit) {
          if (magnitude&1) {
            fits = false;
            break;
          }
          magnitude >>= 1;
        }
      }
      if (!fits) {
        if ((!p->options||!p->options->no_warn_overflow)&&
                   !fe_is_bool(t)&&fe_is_integer(t)&&!t->uns&&t->bits<e->type->bits)
        fe_warn(e->loc,"overflow in conversion from %u-bit integer to signed %u-bit integer [-Woverflow]",
                            e->type->bits,t->bits);
        fe_semantic_error(e->loc,"%s",constexpr_representation);
        return zero(t,e->loc);
      }
    }
  }
  /* Binary16 and bfloat16 have the same storage width but different
       ranges and precision. A conversion in either direction can lose values. */
  bool cross_short = t->bits == 16 && e->type->bits == 16 &&
  ((t->float_family == FE_FLOAT_BF16) != (e->type->float_family
      == FE_FLOAT_BF16));
  if (exact&&e->type->kind==TY_FLOAT&&t->kind==TY_FLOAT&&
       (cross_short||t->bits!=e->type->bits)&&raw_signals(e)) {
    fe_semantic_error(e->loc,"%s",constexpr_representation);
    return zero(t,e->loc);
  }
  if (exact&&e->type->kind==TY_FLOAT&&t->kind==TY_FLOAT&&
       (cross_short||t->bits<e->type->bits)) {
#if FE_HOST_QUAD
        FeQuad src = quad_value(p,e);
    FeQuad dst = t->bits == 16 ? short_value(short_bits(src,t->float_family==FE_FLOAT_BF16),t->float_family==FE_FLOAT_BF16) : t->bits
        == 32 ? (FeQuad)(float)src : t->bits == 64
        ? (FeQuad)(double)src : (FeQuad)(long double)src;
#else
        long double src = p_const_real(p,e);
    long double dst = t->bits == 32
        ? (long double)(float)src : (long double)(double)src;
#endif
        if (src==src&&src!=dst) {
      fe_semantic_error(e->loc,"%s",constexpr_representation);
      return zero(t,e->loc);
    }
  }
  return assign_context(p,e,t,"initialization");
}
static Expr *initializer(Parser *p,Type *t,bool flex_allowed,bool exact,bool static_duration,bool arithmetic_detail) {
  /* Initialization completes this object's array, not the declaration's
       possibly shared incomplete type (e.g. typedef int A[]). */
  if (t->kind==TY_ARRAY&&t->incomplete)t = copy_type(t);
  Tok tok = p_peek(p);
  size_t brace = p->pos;
  if (!p_accept(p,"{")) {
    Expr *e = p_assignment(p);
    /* Parentheses and a generic selection do not turn the selected
           string literal into an arbitrary array expression (N3605). */
    if (t->kind==TY_ARRAY&&fe_is_integer(t->base)&&e->kind==X_STRING)
    return string_init(t,e,exact);
    return init_assignment(p,e,t,exact,arithmetic_detail);
  }
  if (p->options&&p->options->parse_observe)
  p->options->parse_observe(p->options->parse_observe_ctx,FE_PARSE_INITIALIZER,brace,brace+1,NULL);
  if (fe_eq(p_peek(p),"}"))p_c11_compat(p,tok.loc,"ISO C forbids empty initializer braces before C23");
  if (t->kind==TY_VECTOR) {
    Expr *list = mk(X_INIT_LIST,t,tok.loc,NULL,NULL), **tail = &list->a;
    for (size_t lane=0;!p_accept(p,"}");lane++) {
      if (lane==t->count)fe_error(p_peek(p).loc,"excess vector initializer lanes");
      *tail = initializer(p,t->base,false,exact,static_duration,true);
      fe_expr_set_index(*tail,lane);
      tail = &(*tail)->next;
      if (!p_accept(p,",")) {
        p_expect(p,"}");
        break;
      }
    }
    return list;
  }
  if (!aggregate(t)&&t->kind!=TY_ARRAY) {
    if (p_accept(p,"}"))return zero(t,tok.loc);
    Expr *e = initializer(p,t,false,exact,static_duration,arithmetic_detail);
    p_accept(p,",");
    p_expect(p,"}");
    return e;
  }
  Expr *list = mk(X_INIT_LIST,t,tok.loc,NULL,NULL);
  size_t n = 0;
  Cursor c = {0};
  cursor_push(&c,t,0,t->fields);
  if (flex_allowed&&t->kind==TY_STRUCT) {
    Field *tail = t->fields;
    while (tail&&tail->next)tail = tail->next;
    if (tail&&tail->type->kind==TY_ARRAY&&tail->type->incomplete) {
      c.flex_field = tail;
      c.flex_array = copy_type(tail->type);
    }
  }
  while (!p_accept(p,"}")) {
    Tok at = p_peek(p);
    Type *dst = t;
    bool range = false;
    bool designated = fe_eq(at,".") || fe_eq(at,"[");
    if (designated) {
      c.n = 0;
      do {
        if (p_accept(p,"[")) {
          if (dst->kind!=TY_ARRAY)fe_error(at.loc,"array designator requires array");
          Expr *index = conditional(p);
          uint64_t i = 0;
          if (!fe_is_integer(index->type))fe_semantic_error(index->loc,"array designator index is not of integer type");
          else i = p_const(p,index);
          cursor_push(&c,dst,i,NULL);
          if (p_accept(p,"...")) {
            if (!p->options||!p->options->gnu)fe_error(at.loc,"unsupported array range designator");
            p_pedantic(p,at.loc,"ISO C forbids specifying range of elements to initialize");
            Expr *bound = conditional(p);
            uint64_t last = i;
            if (!fe_is_integer(bound->type))fe_semantic_error(bound->loc,"array designator endpoint is not of integer type");
            else last = p_const(p,bound);
            if (last<i || (!dst->incomplete&&last>=dst->count) ||
                           last>=UINT_MAX/(dst->base->size?dst->base->size:1))
            fe_error(at.loc,"invalid designator range");
            if (i<last) {
              MemberPos *m = &c.data[c.n-1];
              m->ranged = true;
              m->range_first = i;
              m->range_last = last;
              range = true;
            }
          }
          p_expect(p,"]");
        } else {
          p_expect(p,".");
          Tok name = p_next(p);
          for (FieldPath *path=require_member(p,dst,name);path;path=path->next) {
            cursor_push(&c,dst,dst->kind==TY_UNION?0:path->index,path->f);
            dst = path->f->type;
          }
        }
        dst = member_type(&c,c.data[c.n-1],at.loc);
      } while (fe_eq(p_peek(p),".")||fe_eq(p_peek(p),"["));
      p_expect(p,"=");
    } else {
      if (!c.n)fe_error(at.loc,"excess initializer");
      dst = member_type(&c,c.data[c.n-1],at.loc);
    }
    Expr *v = NULL;
    if (fe_eq(p_peek(p),"{")) {
      if (!aggregate(dst)&&dst->kind!=TY_ARRAY&&dst->kind!=TY_VECTOR)
      fe_warn(at.loc,"braces around scalar initializer");
      v = initializer(p,dst,false,exact,static_duration,true);
    }
    else {
      v = p_assignment(p);
      /* The optional braces can enclose a single literal, even if
               it appeared only after generic replacement. A designator or
               preceding element selects a subobject instead. */
      if (!designated&&!n&&t->kind==TY_ARRAY&&fe_is_integer(t->base)&&v->kind==X_STRING) {
        free(c.data);
        p_accept(p,",");
        p_expect(p,"}");
        return string_init(t,v,exact);
      }
      for (;;) {
        if (dst->kind==TY_ARRAY&&v->kind==X_STRING&&fe_is_integer(dst->base)) {
          v = string_init(dst==c.flex_array?copy_type(dst):dst,v,exact);
          break;
        }
        if (aggregate(dst)&&compatible(dst,v->type))break;
        /* GCC permits brace elision into vector lanes when the
                   containing array/record is initialized by scalars.
                   A vector-valued expression still initializes a whole vector. */
        if (dst->kind==TY_VECTOR&&v->type->kind==TY_VECTOR) {
          v = init_assignment(p,v,dst,exact,true);
          break;
        }
        if (!aggregate(dst)&&dst->kind!=TY_ARRAY&&dst->kind!=TY_VECTOR) {
          v = init_assignment(p,v,dst,exact,true);
          break;
        }
        cursor_push(&c,dst,0,dst->fields);
        dst = member_type(&c,c.data[c.n-1],at.loc);
      }
    }
    if (!range)init_write(list,&c,v,at.loc);
    else {
      /* Static constraints apply to every written range initializer,
               even when a later designator will discard all its stores. */
      if (static_duration)fe_validate_static_initializer(v->type,v);
      bool constant = static_duration || range_constant(v);
      const Expr *image = v;
      if (constant&&(aggregate(v->type)||v->type->kind==TY_ARRAY)) {
        const Expr *object = range_constant_object(v);
        if (object&&object->type->size==v->type->size&&
                   (object->kind==X_INIT_LIST||object->kind==X_STRING))
        image = object;
      }
      range_write(list,&c,0,image,constant?NULL:v,at.loc);
      for (size_t j=0;j<c.n;j++)c.data[j].ranged = false;
    }
    if (c.data[0].index>=n)n = c.data[0].index+1;
    cursor_next(&c);
    if (!p_accept(p,",")) {
      p_expect(p,"}");
      break;
    }
  }
  free(c.data);
  if (t->kind==TY_ARRAY&&t->incomplete)complete_array(t,n,tok.loc);
  if (c.flex_field) {
    size_t ordinal = 0;
    for (Field *f=t->fields;f!=c.flex_field;f=f->next)ordinal++;
    Expr *tail = list->a;
    while (tail&&fe_expr_index(tail)<ordinal)tail = tail->next;
    if (tail&&fe_expr_index(tail)==ordinal) {
      p_pedantic(p,tail->loc,"initialization of a flexible array member is a GNU extension");
      /* Multiple clauses may grow the final initializer beyond an
               earlier braced value. Count its completed shape, not the tag. */
      size_t count = 0;
      if (tail->kind==X_STRING)count = tail->len / c.flex_array->base->size;
      else if (tail->kind==X_INIT_LIST)for (Expr *e=tail->a;e;e=e->next)if (fe_expr_index(e)+1>count)count =
          fe_expr_index(e)+1;
      else fe_error(tail->loc,"invalid flexible array member initializer");
      complete_array(c.flex_array,count,tail->loc);
      tail->type = c.flex_array;
    }
  }
  return list;
}
Expr *p_initializer(Parser *p,Type *t) {
  return initializer(p,t,false,false,p_file_scope(p),false);
}
Expr *p_object_initializer(Parser *p,Var *v) {
  Type *t = v->type;
  if (t->kind==TY_ARRAY) {
    bool empty = empty_braces(p);
    if (t->incomplete&&empty&&p->options&&!p->extension_expression&&
           (p->options->warn_pedantic||p->options->pedantic_errors))
    fe_semantic_error(v->loc,"zero or negative size array '%s'",v->name);
    if (!empty&&init_vla(t)) {
      SrcLoc at = p_peek(p).loc;
      fe_semantic_error(at,"variable-sized object may not be initialized except with an empty initializer");
      discard_initializer(p);
      return zero(t,at);
    }
  }
  /* GCC permits this static-object extension even in -std=c11/c23
       without -pedantic-errors. initializer() diagnoses actual tail
       initialization through p_pedantic; automatic and constexpr objects
       and nested flexible members remain ineligible. */
  return initializer(p,v->type,p->options&&!v->local&&!v->is_constexpr,
                       v->is_constexpr,!v->local,false);
}
