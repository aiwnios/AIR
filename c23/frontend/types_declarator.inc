typedef struct Shape Shape;
struct Shape {
  TypeKind k;
  unsigned q, effects;
  bool unspecified, vararg, prototype, old_style, vla_star, prototype_vla_star,
      has_static, posit_params;
  size_t count;
  Expr *bound;
  Var *params;
  SrcLoc loc;
  Tok grouped_abi;
  Shape *next;
};
enum { SHAPE_INLINE = 2, SHAPE_BLOCK = 8 };
typedef struct ShapeBlock {
  struct ShapeBlock *next;
  unsigned used;
  Shape nodes[SHAPE_BLOCK];
} ShapeBlock;
typedef struct {
  Shape *head, **tail, *inline_nodes;
  unsigned inline_used;
  ShapeBlock *blocks;
  Attrs attrs;
  FunctionEffectAttr *entity_effect_at;
  bool has_entity;
} Chain;
static Shape *append(Chain *s,TypeKind k,SrcLoc loc) {
  /* Declarator shapes are temporary; only their resolved types and AST
     operands escape apply(). Keep shallow chains on the caller's stack. */
  Shape *d;
  if (s->inline_used<SHAPE_INLINE)d = &s->inline_nodes[s->inline_used++];
  else {
    if (!s->blocks||s->blocks->used==SHAPE_BLOCK) {
      ShapeBlock *block = malloc(sizeof *block);
      if (!block)fe_error(loc,"out of memory");
      block->used = 0;
      block->next = s->blocks;
      s->blocks = block;
    }
    d = &s->blocks->nodes[s->blocks->used++];
  }
  *d = (Shape){.k = k, .loc = loc};
  *s->tail = d;
  s->tail = &d->next;
  return d;
}
Type *fe_adjust_parameter(Type *t) {
  if (t->kind==TY_ARRAY)return qualify(fe_ptr(t->base),(t->is_const?Q_CONST:0)|(t->is_volatile?Q_VOLATILE:0)|(t->is_restrict?Q_RESTRICT:0)|(t->is_atomic?Q_ATOMIC:0));
  return t->kind == TY_FN ? fe_ptr(t) : t;
}
Type *fe_default_arg_type(Type *t) {
  if (t->kind==TY_FLOAT&&t->bits==32)return fe_basic(TY_FLOAT,64);
  if (fe_is_bool(t)||(fe_is_integer(t)&&t->rank&&t->rank<3))return fe_integer(32,false,3);
  return t;
}
bool p_legacy_identifier(Parser *p,Tok t) {
  static const char *const keywords[] = {
    "break", "case", "continue", "default", "do", "else", "for", "goto", "if",
    "return", "sizeof", "switch", "while", "_Alignof", "_Generic",
    "_Static_assert", NULL
  };
  if (t.kind!=T_IDENT||p_is_type(p)||oneof(t,keywords))return false;
  return !c23(p) || !(eq(t,"alignof") || eq(t,"static_assert")
                      || p_c23_literal_name(p,t));
}
/* Inspect only balanced GNU attribute tokens, without attaching attributes
   or evaluating arguments. Callers restore the position for real parameters. */
static void skip_gnu_attribute_sequence(Parser *p) {
  while (gnu_attribute(p)) {
    p_next(p);
    p_expect(p,"(");
    p_skip_attr_args(p);
  }
}
static bool recover_attributed_ellipsis(Parser *p) {
  if (!gnu_attribute(p))return false;
  size_t saved = p->pos;
  skip_gnu_attribute_sequence(p);
  Tok ellipsis = p_peek(p);
  if (!p_accept(p,"...")) {
    p->pos = saved;
    return false;
  }
  /* There is no parameter to receive the attribute. Model the bare ellipsis
     only to finish this prototype and restore the surrounding parser scope.
     The semantic error prevents use of the recovered type for emission. */
  fe_semantic_error(ellipsis.loc,"expected a parameter declaration before '...' token");
  return true;
}
static void parameters(Parser *p,Shape *d) {
  d->prototype = true;
  if (p_accept(p,")")) {
    d->prototype = !p->options || p->options->c23;
    return;
  }
  /* A sole, literal void contributes no parameter or binding. Keep
     qualified, attributed and typedef spellings on the diagnostic path. */
  if (eq(p_peek(p),"void") && p->pos+1<p->len && eq(p->toks[p->pos+1],")")) {
    p->pos += 2;
    return;
  }
  Var **next = &d->params;
  if (p_legacy_identifier(p,p_peek(p))) {
    /* Parse the extension here, then diagnose it as a definition (or a
       forbidden identifier-only declaration) when the context is known. */
    d->old_style = true;
    d->prototype = false;
    do {
      Tok id = p_peek(p);
      if (!p_legacy_identifier(p,id))fe_error(id.loc,"expected a parameter identifier");
      p_next(p);
      for (Var *v=d->params;v;v=v->next)
      if (!strcmp(v->name,id.text))fe_error(id.loc,"duplicate parameter name '%s'",id.text);
      Var *v = fe_ast_alloc(sizeof(*v));
      *v = (Var){
        .kind = V_OBJECT, .name = id.text, .loc = id.loc, .local = true
      };
      *next = v;
      next = &v->next;
    } while (p_accept(p,","));
    p_expect(p,")");
    return;
  }
  bool outer_star = p->prototype_has_star;
  p->prototype_has_star = false;
  ++p->prototype_depth;
  p_enter(p);
  do {
    if (p_accept(p,"...")||recover_attributed_ellipsis(p)) {
      d->vararg = true;
      break;
    }
    Tok start = p_peek(p);
    unsigned sc = 0;
    const char *name = NULL;
    FeAttrs *a = NULL;
    Type *base = p_typespec_attrs(p,&sc,&a);
    Type *pt = p_parameter_declarator(p,base,&name,true,&a);
    if (fe_posit_signature(pt))fe_error(start.loc,"posit functions cannot be used as callback parameters");
    if (pt->address_space)fe_error(start.loc,"address-space-qualified parameter storage is unsupported");
    fe_attr_validate(p,a,ATTR_OBJECT);
    if (a&&a->has_cleanup&&a->diag&&a->diag->cleanup.text&&(!p->options||!p->options->no_attributes))
    fe_warn(a->diag->cleanup.loc,"cleanup attribute ignored on parameter [-Wattributes]");
    if (a&&(a->section||a->used||a->retain||a->weak||a->alias))fe_error(a->loc,"linkage attributes cannot apply to a function parameter");
    /* The unnamed, unqualified sole void parameter denotes an empty
       prototype, not an ordinary object parameter. Its constraints also
       apply through typedefs. Consume remaining parameters for recovery. */
    if (pt->kind==TY_VOID&&!(sc&SC_INFER)) {
      if (pt->is_const||pt->is_volatile||pt->is_atomic||pt->is_restrict)
      fe_semantic_error(start.loc,"'void' as parameter must not have type qualifiers");
      if (sc&SC_CONSTEXPR)fe_semantic_error(start.loc,"function parameter cannot be constexpr");
      if (sc&SC_TLS)fe_semantic_error(start.loc,"'_Thread_local' is only allowed on variable declarations");
      if (sc&~(SC_CONSTEXPR|SC_TLS))
      fe_semantic_error(start.loc,"invalid storage class specifier in function declarator");
      if (name)fe_semantic_error(start.loc,"argument may not have 'void' type");
      if (a)fe_semantic_error(start.loc,"invalid attribute on a void parameter");
      if (d->params||!eq(p_peek(p),")"))
      fe_semantic_error(start.loc,"'void' must be the first and only parameter if specified");
      continue;
    }
    if (sc&SC_CONSTEXPR) {
      if (name)fe_semantic_error(start.loc,"storage class specified for parameter '%s'",name);
      else fe_semantic_error(start.loc,"storage class specified for unnamed parameter");
      sc &= ~SC_CONSTEXPR;
    }
    if (sc&SC_AUTO) {
      if (name)fe_semantic_error(start.loc,"storage class specified for parameter '%s'",name);
      else fe_semantic_error(start.loc,"storage class specified for unnamed parameter");
      if (sc&SC_INFER)pt = fe_integer(32,false,3);
      sc &= ~(SC_AUTO | SC_INFER | SC_GNU_AUTO);
    }
    if (sc&~SC_REGISTER) fe_error(start.loc,"invalid parameter storage class");
    Type *declared = pt;
    if (pt->kind==TY_FN&&pt->old_style)fe_error(start.loc,"parameter function type cannot have an identifier list");
    pt = fe_adjust_parameter(pt);
    if (pt->kind==TY_POSIT)d->posit_params = true;
    Var *v = fe_ast_alloc(sizeof *v);
    *v = (Var){
      .kind = V_OBJECT, .name = name, .type = pt, .loc = start.loc,
      .local = true, .parameter_register = (sc&SC_REGISTER) != 0
    };
    if (declared&&declared!=pt)fe_var_rare_ensure(v)->declared_param_type =
        declared;
    if (a)fe_var_rare_ensure(v)->attrs = a;
    *next = v;
    next = &v->next;
    if (name) p_bind(p,v);
  } while (p_accept(p,","));
  p_expect(p,")");
  p_leave(p);
  --p->prototype_depth;
  d->prototype_vla_star = p->prototype_has_star;
  p->prototype_has_star = outer_star;
}
/* The existing GNU layout attributes can describe derived declarators.
 * C23 declaration diagnostics may attach only to the identifier itself,
 * not to one of the nested pointer, function or array types. */
static void shape_attrs(Parser *p,Chain *c,bool entity,Shape *appertains) {
  Attrs *a = &c->attrs;
  if (!a->standard_effects && !a->standard_effect_at && !attr_start(p)) return;
  FeAttrs *previous = a->diagnostics;
  unsigned earlier_gnu = a->gnu_effects;
  Tok earlier_gnu_at = a->gnu_effect_at;
  a->gnu_effects = 0;
  a->gnu_effect_at = (Tok){0};
  FeAttrs *legacy = NULL;
  if (!entity)a->diagnostics = NULL;
  parse_attributes(p,a,false,NULL,entity?&a->diagnostics:&legacy,
                   !c->has_entity?ALIAS_TYPE:(entity?ALIAS_DECL:ALIAS_BRACKET_TYPE));
  if (appertains&&appertains->k==TY_FN) {
    appertains->effects |= a->standard_effects | a->gnu_effects;
    a->gnu_effects = 0;
    a->gnu_effect_at = (Tok){0};
  } else if (a->standard_effect_at) {
    if (entity)c->entity_effect_at = a->standard_effect_at;
    else reject_standard_effects(p,a->standard_effect_at,EFFECT_IGNORED);
  }
  a->standard_effects = 0;
  a->standard_effect_at = NULL;
  a->gnu_effects |= earlier_gnu;
  if (!a->gnu_effect_at.text)a->gnu_effect_at = earlier_gnu_at;
  if (!entity) {
    /* GNU linkage attributes on a derived suffix name the declaration,
       not the function, array or pointed-to type being built there. */
    if (a->diagnostics) {
      FeAttrs *at = a->diagnostics;
      FeAttrDiag *ad = at->diag;
      bool function_heat = c->has_entity && appertains && appertains == c->head
          && appertains->k == TY_FN && at->heat;
      bool function_target = c->has_entity && appertains
          && appertains == c->head && appertains->k == TY_FN &&
      (at->target_on || at->target_off);
      bool function_noipa = appertains && appertains->k == TY_FN && at->noipa;
      /* In the opt-in AIR LLVM route, do not lose an ordinary GNU inlining
         policy written after the declared function's parameter suffix.
         A derived function-pointer type is not itself a function symbol. */
      bool function_inline = p->options && p->options->llvm_inline_policies &&
      c->has_entity && appertains && appertains->k == TY_FN
          && (at->always_inline || at->noinline);
      if (function_inline&&appertains!=c->head)
      fe_error(at->loc,"AIR LLVM: inlining attributes on a derived function type are unsupported");
      if (at->has_cleanup||at->section||at->used||at->retain||at->weak||
         at->returns_twice||at->visibility||at->ctor_priority||at->dtor_priority||function_noipa||function_inline||function_heat||function_target) {
        FeAttrDiag ldg = {
          .cleanup = at->has_cleanup && ad ? ad->cleanup : (Tok){0},
          .noipa_at = function_noipa && ad ? ad->noipa_at : (SrcLoc){0}
        };
        FeAttrs link = {
          .loc = at->loc, .section = at->section,
          .diag = (at->has_cleanup || function_noipa) ? &ldg : NULL,
          .used = at->used, .retain = at->retain, .weak = at->weak,
          .returns_twice = at->returns_twice,
          .visibility = at->visibility, .noipa = function_noipa,
          .has_cleanup = at->has_cleanup,
          .target_on = function_target ? at->target_on : 0,
          .target_off = function_target ? at->target_off : 0,
          .heat = function_heat ? at->heat : FE_HEAT_NONE,
          .always_inline = function_inline && at->always_inline,
          .noinline = function_inline && at->noinline,
          .ctor_priority = at->ctor_priority, .dtor_priority = at->dtor_priority
        };
        if (function_noipa) {
          at->noipa = false;
          if (ad)ad->noipa_at = (SrcLoc){0};
        }
        if (function_target)at->target_on = at->target_off = 0;
        if (function_heat)at->heat = FE_HEAT_NONE;
        if (function_inline)at->always_inline = at->noinline = false;
        at->section = NULL;
        at->used = at->retain = at->weak = at->returns_twice = false;
        at->visibility = FE_VIS_NONE;
        at->has_cleanup = false;
        if (ad)ad->cleanup = (Tok){0};
        at->ctor_priority = at->dtor_priority = 0;
        fe_attr_merge(&previous,&link);
      }
    }
    fe_attr_validate(p,a->diagnostics,ATTR_TYPE_ONLY);
    a->diagnostics = previous;
    fe_attr_merge(&a->diagnostics,legacy);
  }
}
/* A GNU attribute can start either a parameter declaration or the
   grouped declarator itself. Look through its balanced tokens without
   applying it or evaluating an attribute argument twice. */
static bool starts_parameters(Parser *p) {
  size_t saved = p->pos;
  skip_gnu_attribute_sequence(p);
  bool result = eq(p_peek(p),")") || eq(p_peek(p),"...") || p_is_type(p);
  p->pos = saved;
  return result;
}
static void shape(Parser *p,Chain *c,const char **name,bool abstr) {
  Tok t = p_peek(p);
  Shape *suffix = NULL;
  if (p_accept(p,"*")) {
    if (p->options&&p->options->parse_observe)
    p->options->parse_observe(p->options->parse_observe_ctx,FE_PARSE_DECL_POINTER,p->pos-1,p->pos,NULL);
    unsigned q = 0, r;
    for (;;) {
      shape_attrs(p,c,false,NULL);
      r = qualifier(p,p_peek(p));
      if (!r)break;
      q |= r;
      p_next(p);
    }
    shape(p,c,name,abstr);
    append(c,TY_PTR,t.loc)->q = q;
    return;
  }
  if (eq(t,"(")) {
    /* In an abstract declarator "(type)" introduces function parameters;
       "(*...)" instead groups declarator operations. */
    p_next(p);
    bool params = abstr && starts_parameters(p);
    if (params) {
      suffix = append(c,TY_FN,t.loc);
      parameters(p,suffix);
    }
    else {
      Tok grouped = {0};
      if (gnu_attribute(p)) {
        Tok prior = c->attrs.call_abi;
        c->attrs.call_abi = (Tok){0};
        shape_attrs(p,c,false,NULL);
        grouped = c->attrs.call_abi;
        c->attrs.call_abi = prior;
      }
      shape(p,c,name,abstr);
      if (grouped.text)append(c,TY_FN,grouped.loc)->grouped_abi = grouped;
      p_expect(p,")");
    }
  } else if (t.kind==T_IDENT && !type_keyword(p,&t)) {
    p_check_c23_identifier(p,t);
    *name = p_next(p).text;
    shape_attrs(p,c,true,NULL);
  }
  else if (!abstr) fe_error(t.loc,"expected a declarator name, got '%s'",t.text);
  for (;;) {
    shape_attrs(p,c,false,suffix);
    t = p_peek(p);
    if (p_accept(p,"[")) {
      Shape *d = append(c,TY_ARRAY,t.loc);
      suffix = d;
      unsigned q;
      bool has_static = false;
      for (;;) {
        if (p_accept(p,"static")) {
          if (has_static)fe_semantic_error(p_peek(p).loc,"duplicate 'static' in array declarator");
          has_static = true;
          continue;
        }
        if ((q=qualifier(p,p_peek(p)))) {
          d->q |= q;
          p_next(p);
          continue;
        }
        break;
      }
      d->has_static = has_static;
      if (p_accept(p,"]")) {
        if (has_static)fe_semantic_error(t.loc,"'static' may not be used without an array size");
        d->unspecified = true;
      }
      else {
        /* Only the stand-alone star is special. In [*p] the star
           starts a normal assignment expression. */
        if (eq(p_peek(p),"*") && p->pos+1<p->len && eq(p->toks[p->pos+1],"]")) {
          Tok star = p_next(p);
          if (!p->prototype_depth)
          fe_semantic_error(star.loc,"array [*] is only allowed in function prototype scope");
          if (has_static)
          fe_semantic_error(star.loc,"static cannot be used with an unspecified variable length array bound");
          if (p->prototype_depth)p->prototype_has_star = true;
          d->vla_star = true;
        } else {
          Expr *n = p_assignment(p);
          if (!fe_is_integer(n->type))fe_error(n->loc,"array bound must have integer type");
          if (!p_is_ice(n)) {
            if (p->options&&p->options->warn_vla)fe_warn(n->loc,"variable length array [-Wvla]");
            d->bound = n;
          }
          else {
            uint64_t lo, hi;
            p_const_words(p,n,&lo,&hi);
            unsigned w = n->type->bits;
            if (!n->type->uns && w && w<=128 &&
               ((w>64?hi>>(w-65):lo>>(w-1))&1u))fe_error(n->loc,"array bound is negative");
            if (hi || lo>SIZE_MAX)fe_error(n->loc,"array bound exceeds size_t");
            /* The GNU zero-length extension applies to explicitly written
               constant bounds, including adjusted array parameters. A VLA
               bound, an omitted bound, and [*] never reach this branch. */
            if (!lo)p_pedantic(p,n->loc,"ISO C forbids zero-size arrays");
            d->count = (size_t)lo;
          }
        }
        p_expect(p,"]");
      }
    } else if (p_accept(p,"(")) {
      suffix = append(c,TY_FN,t.loc);
      parameters(p,suffix);
    }
    else break;
  }
}
static Type *apply(Shape *s,Type *base,bool default_ms_abi) {
  if (!s)return base;
  Type *inner = apply(s->next,base,default_ms_abi);
  if (s->grouped_abi.text)return apply_call_abi(inner,s->grouped_abi);
  if (s->k==TY_PTR) {
    if (inner->kind==TY_POSIT||fe_posit_signature(inner))
    fe_error(s->loc,"pointer to posit or posit function is not supported");
    if (inner->kind==TY_FN&&inner->old_style)fe_error(s->loc,"pointer type cannot have an old-style parameter identifier list");
    Type *ptr = fe_ptr(inner);
    check_segment_qualifiers(ptr,s->q,s->loc);
    ptr = qualify(ptr,s->q&~Q_RESTRICT);
    return s->q&Q_RESTRICT ? fe_restrict_type(ptr,s->loc,NULL) : ptr;
  }
  if (s->k==TY_FN) {
    if (inner->address_space)fe_error(s->loc,"function cannot return address-space-qualified storage by value");
    if (inner->kind==TY_FN||inner->kind==TY_ARRAY) fe_error(s->loc,"function cannot return array or function");
    Type *t = fe_basic(TY_FN,0);
    t->base = inner;
    t->params = s->params;
    t->prototype = s->prototype;
    t->vararg = s->vararg;
    t->old_style = s->old_style;
    t->prototype_vla_star = s->prototype_vla_star;
    t->fn_effects = s->effects;
    t->ms_abi = default_ms_abi;
    t->posit_signature = s->posit_params || inner->kind == TY_POSIT;
    return t;
  }
  if ((s->q&Q_SEG)||inner->address_space)fe_error(s->loc,"x86 named address space arrays are unsupported; use a pointer to a qualified element");
  if (inner->kind==TY_POSIT)fe_error(s->loc,"arrays of posit are not supported");
  if (inner->incomplete||inner->kind==TY_FN) fe_error(s->loc,"array element must be a complete object type");
  if (inner->size && s->count>UINT_MAX/inner->size) fe_error(s->loc,"array object exceeds size limit");
  Type *t = type_new(TY_ARRAY,inner->size*s->count,inner->align);
  t->base = inner;
  t->count = s->count;
  fe_type_set_vla_count(t,s->bound);
  t->vla_star = s->vla_star;
  t->incomplete = s->unspecified;
  return qualify(t,s->q);
}
static inline bool simple_decl_term(const Tok *t) {
  return t->kind == T_PUNCT && t->text[1] == 0 &&
  (t->text[0] == ';' || t->text[0] == ',' || t->text[0] == ')' ||
      t->text[0] == '=' || t->text[0] == ':');
}
typedef enum { DECL_ORDINARY, DECL_PARAMETER, DECL_TYPEDEF } DeclRole;
static Type *declarator_attrs(Parser *p,Type *base,const char **name,bool abstr,FeAttrs **attrs_out,DeclRole role) {
  const char *ignored = NULL;
  if (!name) name = &ignored;
  *name = NULL;
  /* Fast path for the common unattributed `T x` and `T *x` declarators
   * terminated directly by `; , ) = :`: skips zeroing Attrs/Chain/Shape
   * stack buffers and attribute/shape passes on most locals and parameters. */
  /* A different type may share this small bucket. Only an entry for
     this exact anchor carries prefix attributes into its declarator. */
  SpecAttr *prefix_attr = decl_attrs[attr_bucket(base)];
  while (prefix_attr && !(prefix_attr->anchor==base && prefix_attr->base))
  prefix_attr = prefix_attr->next;
  if (!prefix_attr && !(p->options && p->options->parse_observe)) {
    const Tok *t0 = p_current(p);
    /* Both unnamed parameters and type names such as (T) can end
       here, without a shape, a name or additional attributes. */
    if (abstr && (fe_token_eq(t0,",") || fe_token_eq(t0,")"))) return base;
    if (t0->kind==T_IDENT && p->pos+1<p->len && simple_decl_term(&p->toks[p->pos+1]) &&
       !type_keyword(p,t0) && !gnu_attribute(p)) {
      p_check_c23_identifier(p,*t0);
      *name = t0->text;
      ++p->pos;
      return base;
    }
    if (base->kind!=TY_POSIT && base->kind!=TY_FN && t0->kind==T_PUNCT && t0->text[0]=='*' &&
       t0->text[1]==0 && p->pos+1<p->len) {
      const Tok *t1 = &p->toks[p->pos+1];
      if (abstr && (fe_token_eq(t1,",") || fe_token_eq(t1,")"))) {
        ++p->pos;
        return fe_ptr(base);
      }
      const Tok *t2 = p->pos+2 < p->len ? &p->toks[p->pos+2] : &p->eof;
      if (t1->kind==T_IDENT && simple_decl_term(t2) && t2->text[0]!=':' &&
         !type_keyword(p,t1) &&
         !(t1->text[0]=='_' && (!strcmp(t1->text,"__attribute__")||!strcmp(t1->text,"__attribute")))) {
        p_check_c23_identifier(p,*t1);
        *name = t1->text;
        p->pos += 2;
        return fe_ptr(base);
      }
    }
  }
  Shape inline_shapes[SHAPE_INLINE];
  Chain c = {
    .inline_nodes = inline_shapes, .has_entity = attrs_out != NULL
  };
  if (prefix_attr) {
    c.attrs = prefix_attr->attrs;
    base = prefix_attr->base;
  }
  c.attrs.type_alias = role == DECL_TYPEDEF;
  if (attr_start(p))
  parse_attributes(p,&c.attrs,false,NULL,&c.attrs.diagnostics,attrs_out?ALIAS_BRACKET_TYPE:ALIAS_TYPE);
  reject_standard_effects(p,c.attrs.standard_effect_at,EFFECT_IGNORED);
  c.attrs.standard_effects = 0;
  c.attrs.standard_effect_at = NULL;
  c.tail = &c.head;
  shape(p,&c,name,abstr);
  bool param = role == DECL_PARAMETER;
  for (Shape *s=c.head;s;s=s->next)if (s->k==TY_ARRAY&&(!param||s!=c.head)) {
    if (s->has_static)
    fe_semantic_error(s->loc,"'static' used in array declarator %s",
                        param?"that is not the outermost array of a parameter":"outside of function prototype");
    if (s->q&Q_RESTRICT)
    fe_semantic_error(s->loc,"restrict array qualification is only valid on the outermost array of a parameter");
    if (s->q&Q_ATOMIC)
    fe_semantic_error(s->loc,"_Atomic array qualification is only valid on the outermost array of a parameter");
    if (s->q&(Q_CONST|Q_VOLATILE))
    fe_semantic_error(s->loc,"type qualifier used in array declarator %s",
                        param?"that is not the outermost array of a parameter":"outside of function prototype");
    s->q &= ~(Q_CONST | Q_VOLATILE | Q_RESTRICT | Q_ATOMIC);
  }
  if (p->options&&p->options->warn_strict_prototypes&&!p->options->quiet) {
    for (Shape *s=c.head;s;s=s->next)if (s->k==TY_FN&&!s->grouped_abi.text&&!s->prototype) {
      /* A legacy definition can inherit a previous prototype. Declarations
         and nested function-pointer declarators still warrant a warning. */
      Var *prior = *name ? p_lookup(p,*name) : NULL;
      if (s==c.head&&(s->old_style||eq(p_peek(p),"{"))&&prior&&
         prior->kind==V_FUNCTION&&prior->type->prototype)continue;
      fe_group_warn(s->loc,p->options->strict_proto_severity,"function declarator lacks a prototype [-Wstrict-prototypes]");
    }
  }
  if (attrs_out)fe_attr_merge(attrs_out,c.attrs.diagnostics);
  else fe_attr_validate(p,c.attrs.diagnostics,ATTR_TYPE_ONLY);
  c.attrs.diagnostics = NULL;
  Type *t = apply(c.head,base,p->options&&p->options->x64_default_ms_abi);
  while (c.blocks) {
    ShapeBlock *next = c.blocks->next;
    free(c.blocks);
    c.blocks = next;
  }
  /* The complete declarator distinguishes a function from an object which
     points to one. GNU aligned on a function is a separate extension. */
  if (t->kind==TY_FN&&c.attrs.standard_align.text)
  fe_semantic_error(c.attrs.standard_align.loc,"'%s' cannot specify alignment for a function",
                      c.attrs.standard_align.text);
  if (c.attrs.leading_effect_at||c.entity_effect_at) {
    EffectContext context = function_or_pointer(t)
        ? EFFECT_DECLARATION : EFFECT_NON_FUNCTION;
    reject_standard_effects(p,c.attrs.leading_effect_at,context);
    reject_standard_effects(p,c.entity_effect_at,context);
  }
  if (c.attrs.gnu_effects&&!function_or_pointer(t))misplaced_function_effect(p,c.attrs.gnu_effect_at);
  return apply_attrs(t,&c.attrs);
}
Type *p_named_declarator(Parser *p,Type *base,const char **name,unsigned storage,FeAttrs **attrs_out) {
  return declarator_attrs(p,base,name,false,attrs_out,storage&SC_TYPEDEF?DECL_TYPEDEF:DECL_ORDINARY);
}
Type *p_parameter_declarator(Parser *p,Type *base,const char **name,bool abstr,FeAttrs **attrs_out) {
  return declarator_attrs(p,base,name,abstr,attrs_out,DECL_PARAMETER);
}
Type *p_declarator(Parser *p,Type *base,const char **name,bool abstr) {
  return declarator_attrs(p,base,name,abstr,NULL,DECL_ORDINARY);
}
Type *p_post_attributes(Parser *p,Type *t,FeAttrs **attrs) {
  if (!attr_start(p)) return t;
  Attrs a = {0};
  parse_attributes(p,&a,false,NULL,&a.diagnostics,ALIAS_BRACKET_TYPE);
  reject_standard_effects(p,a.standard_effect_at,function_or_pointer(t)?EFFECT_DECLARATION:EFFECT_NON_FUNCTION);
  fe_attr_merge(attrs,a.diagnostics);
  a.diagnostics = NULL;
  return apply_attrs(t,&a);
}
bool p_is_vm(Type *t) {
  for (;t && (t->kind==TY_ARRAY||t->kind==TY_PTR||t->kind==TY_FN);t=t->base)if (fe_vla_dimension(t))return true;
  return false;
}
Expr *p_size_expr(Type *t,SrcLoc at) {
  if (t->incomplete || t->kind==TY_FN)fe_error(at,"sizeof requires a complete object type");
  Expr *e = fe_ast_alloc(sizeof *e);
  bool dynamic = false;
  for (Type *b=t;b->kind==TY_ARRAY;b=b->base)if (fe_vla_dimension(b))dynamic =
      true;
  *e = (Expr){
    .kind = dynamic ? X_VLA_SIZE : X_INT, .type = fe_integer(64,true,4),
    .loc = at
  };
  if (dynamic)e->of_type = t;
  else e->integer = t->size;
  return e;
}
Type *p_typename(Parser *p) {
  Type *base = p_typespec(p,NULL);
  const char *name = NULL;
  SrcLoc loc = p_peek(p).loc;
  Type *r = p_declarator(p,base,&name,true);
  if (name) fe_error(loc,"unexpected name '%s' in type name",name);
  return r;
}
