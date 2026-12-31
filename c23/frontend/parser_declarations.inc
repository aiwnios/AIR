static void old_parameters(Parser *p,Type *t) {
  p_enter(p);
  while (!fe_eq(p_peek(p),"{")) {
    if (!p_is_type(p))fe_error(p_peek(p).loc,"parameter identifier list requires a function definition");
    SrcLoc start = p_peek(p).loc;
    unsigned sc = 0;
    Type *base = p_typespec(p,&sc);
    if (sc&~SC_REGISTER)fe_error(start,"invalid storage class for old-style parameter");
    do {
      const char *name = NULL;
      Type *declared = p_parameter_declarator(p,base,&name,false,NULL);
      Var *param = t->params;
      while (param&&strcmp(param->name,name))param = param->next;
      if (!param)fe_error(start,"declaration for unlisted parameter '%s'",name);
      if (param->type)fe_error(start,"duplicate declaration of parameter '%s'",name);
      if (declared->kind==TY_VOID||(declared->kind==TY_FN&&declared->old_style))
      fe_error(start,"invalid type for old-style parameter '%s'",name);
      if (declared->kind==TY_POSIT||fe_posit_signature(declared))
      fe_error(start,"posit functions require a fixed prototype");
      param->type = fe_adjust_parameter(declared);
      if (declared!=param->type)fe_var_rare_ensure(param)->declared_param_type =
          declared;
      if (param->type->incomplete)fe_error(start,"incomplete type for old-style parameter '%s'",name);
      p_bind(p,param);
    } while (p_accept(p,","));
    p_expect(p,";");
  }
  for (Var *param=t->params;param;param=param->next) {
    if (param->type)continue;
    if (!p->options || p->options->standard_year>=1999)
    fe_error(param->loc,"missing declaration of parameter '%s'",param->name);
    const FeOptions *o = p->options;
    if (o->warn_missing_param_type>0||(!o->warn_missing_param_type&&o->wextra))
    fe_group_warn(param->loc,o->missing_param_type_severity,
                    "type of '%s' defaults to 'int' [-Wmissing-parameter-type]",param->name);
    param->type = fe_integer(32,false,3);
  }
  p_leave(p);
}
static void old_style_definition_diagnostic(Parser *p,SrcLoc loc) {
  const FeOptions *o = p->options;
  if (!o||o->warn_old_style_definition<0||(!o->warn_old_style_definition&&!o->c23))return;
  int severity = o->old_style_severity;
  bool promoted = severity > 0 || (!severity && o->werror);
  if (!severity&&o->c23&&o->pedantic_errors)severity = 1;
  fe_group_warn(loc,severity,"old-style function definition [%s]",
                promoted?"-Werror=old-style-definition":"-Wold-style-definition");
}
static bool ms_entry_source_scalar(Type *t,bool result) {
  if (t->kind==TY_VECTOR)return t->size == 16 || (!result && (t->size == 32
      || t->size == 64));
  if (t->kind==TY_VOID)return result;
  if (t->kind==TY_PTR)return t->size == 8;
  if (t->kind==TY_FLOAT)return (t->bits==32&&t->size==4)
      || (t->bits == 64 && t->size == 8);
  if (fe_is_bool(t))return t->size == 1;
  if (t->kind==TY_INT&&!t->rank)return false; /* _BitInt ABI is not verified. */
  return fe_is_integer(t) && t->bits == 8*t->size &&
  (t->size == 1 || t->size == 2 || t->size == 4 || t->size == 8);
}
static void function_body(Parser *p,Var *v,Type *t,SrcLoc loc) {
  if (t->ms_abi) {
    if (!t->prototype||t->old_style||t->vararg||fe_var_lexical_owner(v))
    fe_error(loc,"ms_abi definition requires a non-variadic fixed prototype");
    if (t->base->kind==TY_VECTOR&&t->base->size>16)
    fe_error(loc,"wide ms_abi vector return ABI differs between GCC and Clang");
    if (!ms_entry_source_scalar(t->base,true))
    fe_error(loc,"ms_abi definition requires a scalar or void result");
    unsigned n = 0;
    for (Var *v=t->params;v;v=v->next)
    if (++n>64||!ms_entry_source_scalar(v->type,false))
    fe_error(v->loc,"ms_abi definition supports at most 64 scalar parameters");
  }
  if (v->body) fe_error(loc,"redefinition of function '%s'",v->name);
  if (t->prototype_vla_star)
  fe_semantic_error(loc,"array [*] is only allowed in function prototype scope");
  t = fe_function_effects(t,v->type->fn_effects);
  if (!t->old_style||!v->type->prototype)v->type = t;
  Var *caller = p->function;
  if (t!=v->type)fe_var_rare_ensure(v)->definition_type = t;
  v->defined = true;
  v->external = false;
  p->function = v;
  Context *c = p->scope->ctx;
  Label *outer_labels = c->labels;
  Jump *outer_indirect = c->indirect;
  Switch *outer_switch = c->sw;
  NamedControl *outer_named = c->named;
  ExprScope *outer_stmt_expr = c->stmt_expr;
  unsigned outer_loops = c->loop_depth;
  c->labels = NULL;
  c->indirect = NULL;
  c->sw = NULL;
  c->named = NULL;
  c->stmt_expr = NULL;
  c->loop_depth = 0;
  p_enter(p);
  p->scope->function_entry = true;
  p->scope->vm = NULL;
  for (Var *param=t->params;param;param=param->next) {
    param->local = true;
    param->lexical_owner = v;
    param->unused_check = FE_UNUSED_PARAMETER;
    if (param->name) p_bind(p,param);
  }
  unsigned nodiscard_start = p->nodiscard_calls;
  v->body = block(p,false);
  if (p->nodiscard_calls!=nodiscard_start)fe_attr_discarded(p,v->body);
  for (Label *l=c->labels;l;l=l->next) {
    if ((l->uses||l->addressed)&&!l->defined) fe_error(l->loc,"reference to undefined label '%s'",l->name);
    if (l->addressed) {
      l->definition->address_taken = true;
      for (Jump *j=c->indirect;j;j=j->next) {
        /* Opaque target values cannot choose a stack restoration mark.
           Restrict a computed branch to labels in the same VM region. */
        if (l->target!=j->origin)fe_error(j->loc,"computed goto can cross a variably modified scope or cleanup declaration");
        ExprScope *e = j->expr;
        while (e&&e!=l->expr)e = e->previous;
        if (e!=l->expr)fe_error(j->loc,"computed goto can enter a statement expression");
      }
    }
    if (!l->uses && !l->addressed && !l->named_used && !(l->attrs && l->attrs->maybe_unused) && fe_attr_enabled(p->options,FE_UNUSED_LABEL))
    fe_warn(l->loc,"unused label '%s'",l->name);
    for (Jump *j=l->uses;j;j=j->next) {
      if (!can_jump(j->origin,l->target))
      fe_semantic_error(j->loc,"jump to '%s' enters scope of a variably modified identifier or cleanup declaration",l->name);
      ExprScope *e = j->expr;
      while (e&&e!=l->expr)e = e->previous;
      if (e!=l->expr)fe_error(j->loc,"goto '%s' enters a statement expression",l->name);
    }
  }
  p_leave(p);
  c->labels = outer_labels;
  c->indirect = outer_indirect;
  c->sw = outer_switch;
  c->named = outer_named;
  c->stmt_expr = outer_stmt_expr;
  c->loop_depth = outer_loops;
  p->function = caller;
}
/* C23 reserves the new name within its own initializer; unlike GNU
 * __auto_type, it must not resolve an outer object of the same name.
 * Keep the pending binding scoped even inside GNU statement expressions. */
static Expr *infer_object(Parser *p,Type *placeholder,Type **result,const char *name,
                          bool standard) {
  p_expect(p,"=");
  Var pending = {.kind = V_AUTO_PENDING, .name = name};
  Var *old = p->scope->pending_auto;
  if (standard) {
    p->scope->pending_auto = &pending;
    ++p->auto_initializer_depth;
  }
  Expr *e = p_value(p_assignment(p));
  Type *t = e->type;
  if (standard) {
    --p->auto_initializer_depth;
    p->scope->pending_auto = old;
  }
  if (t->kind==TY_VOID || t->incomplete) fe_error(e->loc,"inferred object has incomplete type");
  Type *u = fe_ast_alloc(sizeof(*u));
  *u = *t;
  u->is_const = placeholder->is_const;
  u->is_volatile = placeholder->is_volatile;
  u->is_atomic = placeholder->is_atomic;
  u->is_restrict = false;
  u->address_space = placeholder->address_space;
  if (placeholder->is_restrict)u = fe_restrict_type(u,e->loc,NULL);
  /* Alignment specifiers and attributes on the auto/typeof declaration
     apply to the deduced object after its type is known. */
  u = fe_reapply_decl_attrs(u,placeholder);
  *result = u;
  return p_convert(e,u);
}
/* GNU cleanup behaves as a call with &object at lifetime exit. Keep the
   resolved declaration (not just the spelling) so shadows don't retarget it. */
static void bind_cleanup(Parser *p,Var *v,unsigned sc) {
  const FeAttrs *va = fe_var_attrs(v);
  if (!va||!va->has_cleanup||!va->diag||!va->diag->cleanup.text)return;
  Tok a = va->diag->cleanup;
  if (sc&SC_REGISTER)fe_error(a.loc,"address of register variable '%s' requested by cleanup",v->name);
  Var *fn = p_lookup(p,a.text);
  if (!fn||fn->kind!=V_FUNCTION)fe_error(a.loc,"cleanup argument '%s' is not a function",a.text);
  Type *ft = fn->type;
  if (!ft->prototype||ft->vararg||!ft->params||ft->params->next||ft->params->type->kind!=TY_PTR)
  fe_error(a.loc,"cleanup function must have a prototype with one pointer parameter");
  if (ft->base->kind==TY_STRUCT||ft->base->kind==TY_UNION||ft->base->kind==TY_COMPLEX)
  fe_error(a.loc,"aggregate or complex cleanup result is not supported");
  Type *dst = ft->params->type->base, *src = v->type;
  if (dst->kind!=TY_VOID&&!fe_types_compatible(src,dst,true))
  fe_error(a.loc,"cleanup function '%s' has incompatible pointer parameter for '%s'",fn->name,v->name);
  if ((src->is_const&&!dst->is_const)||(src->is_volatile&&!dst->is_volatile)||(src->is_atomic&&!dst->is_atomic))
  fe_warn(a.loc,"cleanup function '%s' discards qualifiers from '%s'",fn->name,v->name);
  fn->referenced = true;
  v->referenced = true;
  fe_var_rare_ensure(v)->cleanup_fn = fn;
  VM *entry = parse_alloc(p->scope->ctx,sizeof(*entry));
  entry->previous = p->scope->vm;
  p->scope->vm = entry;
}
static void init_object(Parser *p,Var *v) {
  if (v->initializer) fe_error(v->loc,"duplicate initializer for '%s'",v->name);
  if (v->is_constexpr) {
    ++p->constexpr_initializer_depth;
    v->checking_constexpr_initializer = true;
  }
  v->initializer = p_object_initializer(p,v);
  if (v->is_constexpr) {
    --p->constexpr_initializer_depth;
    v->checking_constexpr_initializer = false;
  }
  if (v->type->kind==TY_ARRAY && v->type->incomplete)
  v->type = v->initializer->type;
}
/* glibc's redirection macros concatenate a prefix and an ABI-specific
 * assembler name. Let the normal expression parser do literal decoding. */
static const char *asm_label(Parser *p) {
  if (!p_accept(p,"__asm__") && !p_accept(p,"__asm") &&
      !(fe_bare_asm(p->options) && p_accept(p,"asm"))) return NULL;
  p_expect(p,"(");
  Tok tok = p_peek(p);
  if (tok.kind!=T_STRING || tok.text[0]!='"') fe_error(tok.loc,"assembler name requires an ordinary string literal");
  Expr *e = p_assignment(p);
  p_expect(p,")");
  if (e->kind!=X_STRING || !e->len || e->len!=strlen(e->str_bytes)+1 || e->len==1)
  fe_error(tok.loc,"invalid assembler label string");
  return e->str_bytes;
}
static void set_asm_name(Var *v,const char *label,SrcLoc loc) {
  if (!label) return;
  const char *prev = fe_var_asm_name(v);
  if (prev && strcmp(prev,label)) fe_error(loc,"conflicting assembler labels for '%s'",v->name);
  fe_var_rare_ensure(v)->asm_name = label;
}
static void merge_link_attrs(Var *v,FeAttrs *attrs) {
  if (attrs)fe_attr_merge(&fe_var_rare_ensure(v)->attrs,attrs);
  const FeAttrs *va = fe_var_attrs(v);
  if (!va)return;
  if (va->weak && v->internal)fe_error(va->loc,"weak declaration '%s' must have external linkage",v->name);
  if (va->alias&&(fe_var_body(v)||fe_var_initializer(v)))
  fe_error(va->loc,"'%s' cannot have both a definition and an alias target",v->name);
}
static void bind_global_rsp(Parser *p,const char *name,Type *t,FeAttrs *attrs,SrcLoc loc) {
  fe_attr_validate(p,attrs,ATTR_OBJECT);
  if (attrs&&(attrs->section||attrs->used||attrs->retain||attrs->weak||attrs->alias))
  fe_error(loc,"linkage attributes cannot apply to a reserved stack register");
  if (t->is_atomic || (t->kind!=TY_PTR && (t->kind!=TY_INT || t->bits!=64 || !t->uns)))
  fe_error(loc,"reserved stack register requires a 64-bit unsigned integer or pointer");
  if (fe_eq(p_peek(p),"="))fe_error(loc,"cannot initialize a reserved stack register");
  Binding *old = find(&root(p)->names,name);
  if (old) {
    if (old->var->kind!=V_GLOBAL_RSP || !fe_types_compatible(old->var->type,t,false))
    fe_error(loc,"conflicting declaration of reserved stack register '%s'",name);
    return;
  }
  if (find(&p->scope->ctx->linkage,name))
  fe_error(loc,"reserved stack register '%s' conflicts with an ELF symbol",name);
  Var *v = variable(V_GLOBAL_RSP,name,t,loc);
  fe_var_rare_ensure(v)->register_name = "rsp";
  if (attrs)fe_attr_merge(&fe_var_rare_ensure(v)->attrs,attrs);
  p_bind(p,v);
  /* Keep same-TU conflicting extern declarations visible to global(), but
     deliberately do not append any relocatable symbol or static storage. */
  bind(p->scope->ctx,&p->scope->ctx->linkage,name)->var = v;
}
/* Once an inferred declarator has a constraint error, do not bind any
   guessed type. Synchronize at a declaration end, respecting initializer
   delimiters; a bare invalid body may end without a semicolon. */
static void skip_bad_auto_declaration(Parser *p,bool bare_body) {
  unsigned depth = 0;
  for (;;) {
    Tok t = p_peek(p);
    if (t.kind==T_EOF||(!depth&&fe_eq(t,"}")))return;
    if (!depth&&p_accept(p,";"))return;
    p_next(p);
    if (fe_eq(t,"{")||fe_eq(t,"(")||fe_eq(t,"["))++depth;
    else if ((fe_eq(t,"}")||fe_eq(t,")")||fe_eq(t,"]"))&&depth) {
      --depth;
      if (!depth&&bare_body) {
        p_accept(p,";");
        return;
      }
    }
  }
}
typedef struct {
  Var *object;
  unsigned count;
  bool separator, initialized;
} SelectionDeclaration;
static Stmt *declaration_body(Parser *p,bool file,SelectionDeclaration *selection) {
  unsigned char x64_isa = file ? p_peek(p).x64_isa : 0;
  Tok begin = p_peek(p);
  /* File declarations attach directly to the globals list. Only a parse
     observer consumes their otherwise empty statement groups. */
  Stmt *out = !file || (p->options && p->options->parse_observe) ? statement(S_BLOCK,begin.loc) : NULL;
  Stmt **tail = out ? &out->body : NULL;
  if (is_assert(p)) {
    p_static_assertion(p);
    return out;
  }
  /* C90 permits a function definition without declaration-specifiers. Only
     synthesize the return type here, never in the general type-name parser:
     casts, prototype operands and modern dialects still need real types. */
  const FeOptions *o = p->options;
  bool implicit_result = file && o && o->standard_year < 1999 &&
  p->pos+1 < p->len && fe_eq(p->toks[p->pos+1],"(") && p_legacy_identifier(p,begin);
  unsigned sc = 0;
  FeAttrs *leading = NULL;
  Type *base = implicit_result ? fe_integer(32,false,3) : p_typespec_attrs(p,&sc,&leading);
  if (p_accept(p,";")) {
    if (selection)selection->separator = true;
    fe_attr_validate(p,leading,ATTR_TYPE_ONLY);
    if (sc&SC_CONSTEXPR)fe_semantic_error(begin.loc,"'constexpr' in empty declaration");
    else if (sc&SC_INFER)fe_semantic_error(begin.loc,"'auto' in empty declaration");
    return out;
  }
  Tok name_token = p_peek(p);
  if (selection&&fe_eq(name_token,")")) {
    fe_semantic_error(name_token.loc,"expected identifier in selection declaration");
    return out;
  }
  /* A second boolean type keyword is often a legacy typedef or object
     name. Recover at the end of the declaration without inventing a name. */
  bool c23 = !p->options || p->options->c23;
  bool underscored = fe_eq(name_token,"_Bool");
  if ((underscored || (c23 && fe_eq(name_token,"bool"))) &&
     p->pos+1<p->len && fe_eq(p->toks[p->pos+1],";")) {
    if (base->kind==TY_ENUM)
    fe_semantic_error(name_token.loc,"expected ';', identifier or '(' before '%s'",name_token.text);
    else {
      fe_semantic_error(name_token.loc,(sc&SC_TYPEDEF)?"'%s' cannot be defined via 'typedef'":
                        "'%s' cannot be used here",name_token.text);
      fe_note(name_token.loc,"'%s' is a keyword with '-std=%s' onwards",name_token.text,
              underscored?"c99":"c23");
    }
    fe_warn(name_token.loc,"useless type name in empty declaration");
    p_next(p);
    p_expect(p,";");
    return out;
  }
  bool constexpr_extern = (sc&(SC_CONSTEXPR | SC_EXTERN)) == (SC_CONSTEXPR
      | SC_EXTERN);
  if (sc&SC_CONSTEXPR) {
    /* Combination errors were emitted while reading the specifiers. Use
       ordinary object/typedef recovery so TLS and linkage do not cascade. */
    sc &= ~SC_TLS;
    if (sc&(SC_EXTERN|SC_TYPEDEF))sc &= ~SC_CONSTEXPR;
  }
  bool first = true;
  do {
    const char *name = NULL;
    Tok decl = p_peek(p);
    SrcLoc loc = decl.loc;
    FeAttrs *attrs = NULL;
    fe_attr_merge(&attrs,leading);
    Type *t = p_named_declarator(p,base,&name,sc,&attrs);
    if (!name) fe_error(loc,"missing declarator name");
    if (t->address_space&&!(sc&SC_TYPEDEF))
    fe_error(loc,"x86 named address space object declarations are unsupported; use a pointer to qualified storage");
    if (implicit_result) {
      if (t->kind!=TY_FN || (!t->old_style&&!fe_eq(p_peek(p),"{")))
      fe_error(loc,"omitted declaration specifiers require a function definition");
      if (o->warn_implicit_int>0)
      fe_group_warn(loc,o->implicit_int_severity,"return type defaults to 'int' [-Wimplicit-int]");
      else if (o->warn_return_type>0||(!o->warn_return_type&&o->wall))
      fe_group_warn(loc,o->return_type_severity,"return type defaults to 'int' [-Wreturn-type]");
    }
    if (selection)++selection->count;
    if (file&&(sc&SC_AUTO)&&!(sc&SC_INFER)) {
      fe_semantic_error(loc,"file-scope declaration of '%s' specifies 'auto'",name);
      sc &= ~SC_AUTO;
    }
    if ((sc&SC_CONSTEXPR)&&t->kind==TY_FN) {
      fe_semantic_error(loc,"'constexpr' requires an initialized data declaration");
      sc &= ~SC_CONSTEXPR;
    }
    if ((sc&SC_CONSTEXPR)&&fe_eq(p_peek(p),"{")) {
      fe_semantic_error(loc,"'constexpr' requires an initialized data declaration");
      /* An object declaration without '=' cannot own a body. Consume its
         balanced braces to continue at the next external declaration. */
      unsigned depth = 0;
      do {
        Tok bad = p_next(p);
        if (bad.kind==T_EOF)fe_error(loc,"unterminated invalid object declaration");
        if (fe_eq(bad,"{"))++depth;
        else if (fe_eq(bad,"}"))--depth;
      } while (depth);
      p_accept(p,";");
      return out;
    }
    const char *asm_name = asm_label(p), *register_name = NULL;
    if (aircc_posit_runtime_name(name)||aircc_posit_runtime_name(asm_name)||
       (attrs&&aircc_posit_runtime_name(attrs->alias)))
    fe_error(loc,"symbol is reserved for the AIRcc posit runtime");
    if (sc&SC_REGISTER) {
      if (t->kind==TY_FN||(sc&(SC_STATIC|SC_EXTERN|SC_TLS|SC_TYPEDEF)))
      fe_error(loc,"invalid register storage class");
      if (file&&!asm_name)fe_error(loc,"a file-scope register variable requires a GNU fixed register");
      if (asm_name) {
        if (sc&SC_CONSTEXPR)fe_error(loc,"constexpr object cannot use a fixed register");
        if (!p->options||!p->options->gnu)fe_error(loc,"fixed register variables require GNU mode");
        if (file) {
          p_pedantic(p,loc,"ISO C does not support global register variables");
          if (strcmp(asm_name,"rsp"))
          fe_error(loc,"unsupported global register '%s'; only the reserved x86-64 stack pointer rsp is supported",asm_name);
        } else {
          if (!fe_asm_valid_gpr(asm_name))fe_error(loc,"unsupported fixed local register '%s'",asm_name);
          if (t->kind!=TY_PTR&&(!fe_is_integer(t)||t->bits>64))
          fe_error(loc,"native fixed register variables require a GPR-sized integer or pointer");
        }
        register_name = asm_name;
        asm_name = NULL;
        t = p_post_attributes(p,t,&attrs);
      }
    } else if (asm_name) {
      if ((sc&SC_TYPEDEF)||(!file&&!(sc&(SC_STATIC|SC_EXTERN))&&t->kind!=TY_FN))
      fe_error(loc,"assembler name on a local automatic object requires register storage");
      t = p_post_attributes(p,t,&attrs);
    }
    if (sc&SC_TLS) {
      if (t->kind==TY_FN || (sc&(SC_TYPEDEF|SC_CONSTEXPR)))
      fe_error(loc,"thread-local storage class requires an object declaration");
      if (!file && !(sc&(SC_STATIC|SC_EXTERN)))
      fe_error(loc,"block-scope thread-local storage requires static or extern");
    }
    Expr *inferred = NULL;
    if (sc&SC_INFER) {
      bool standard = p->options && p->options->c23 && !(sc&SC_GNU_AUTO);
      if (fe_eq(p_peek(p),"=")&&p->pos+1<p->len&&fe_eq(p->toks[p->pos+1],"{")) {
        fe_semantic_error(loc,"expected expression, not a braced initializer for type inference");
        skip_bad_auto_declaration(p,false);
        return out;
      }
      /* Attributes/alignas wrap the void placeholder in a fresh Type node,
         while pointer, array, or function declarators change its kind. */
      if (!first||t->kind!=TY_VOID||(sc&SC_TYPEDEF)||((sc&SC_EXTERN)&&(!standard||!file))) {
        fe_semantic_error(loc,"type inference requires a plain identifier declarator");
        skip_bad_auto_declaration(p,fe_eq(p_peek(p),"{"));
        return out;
      }
      if (!fe_eq(p_peek(p),"=")) {
        fe_semantic_error(loc,"'auto' requires an initialized data declaration");
        skip_bad_auto_declaration(p,fe_eq(p_peek(p),"{"));
        return out;
      }
      Binding *prior = standard ? find(&p->scope->names,name) : NULL;
      if (prior) {
        fe_semantic_error(loc,"underspecified declaration of '%s', which is already declared in this scope",name);
        Var *old = prior->var;
        if (!file&&old->kind==V_OBJECT&&!old->local&&!old->block_static)
        fe_semantic_error(loc,"declaration of '%s' with no linkage follows extern declaration",name);
        skip_bad_auto_declaration(p,false);
        return out;
      }
      inferred = infer_object(p,t,&t,name,standard);
    }
    if (sc&SC_CONSTEXPR) {
      p_constexpr_qualifiers(t,loc);
      if (p_is_vm(t))fe_semantic_error(loc,"'constexpr' object has variably modified type");
      t = fe_constexpr_object_type(t);
    }
    if (p_is_vm(t)) {
      if (file || (sc&SC_EXTERN) || (!(sc&SC_TYPEDEF) && t->kind==TY_ARRAY && (sc&(SC_STATIC|SC_TLS))))
      fe_error(loc,"variably modified declaration '%s' has invalid scope or storage",name);
      VM *vm = parse_alloc(p->scope->ctx,sizeof(*vm));
      vm->previous = p->scope->vm;
      p->scope->vm = vm;
    }
    if (t->kind==TY_POSIT&&!(sc&SC_TYPEDEF)&&
       (file||(sc&(SC_STATIC|SC_EXTERN|SC_TLS|SC_CONSTEXPR))||t->is_atomic||(attrs&&attrs->has_cleanup)))
    fe_error(loc,"posit objects require non-atomic automatic storage in this experiment");
    if (file && register_name) {
      bind_global_rsp(p,name,t,attrs,loc);
    } else if (sc&SC_TYPEDEF) {
      if (t->kind==TY_FN&&t->old_style)
      fe_error(loc,"parameter names (without types) in function declaration");
      fe_attr_validate(p,attrs,ATTR_TYPEDEF);
      Var *alias = type_alias(p,name,t,loc);
      if (attrs)fe_attr_merge(&fe_var_rare_ensure(alias)->attrs,attrs);
      if (p_is_vm(t)) {
        /* Typedef formation evaluates variable bounds once even if the
         * declared type is subsequently used for multiple objects. */
        alias->local = true;
        Stmt *item = statement(S_DECL,loc);
        item->var = alias;
        *tail = item;
        tail = &item->next;
      }
    } else if (t->kind==TY_FN) {
      if (fe_posit_signature(t)&&(!file||!(sc&SC_STATIC)||!t->prototype||t->vararg||t->old_style||
          t->ms_abi||t->explicit_x64_abi||asm_name||
          (attrs&&(attrs->alias||attrs->weak||attrs->retain||attrs->visibility))))
      fe_error(loc,"posit functions require a static, fixed SysV prototype and no ABI or linkage override");
      if (!file&&fe_eq(p_peek(p),"{")) {
        if (!p->function||!p->options||!p->options->gnu)
        fe_error(loc,"nested function definitions require GNU C mode");
        p_pedantic(p,loc,"ISO C forbids nested functions");
        if (!first||(sc&~(SC_AUTO|SC_INLINE))||asm_name||t->ms_abi||!t->prototype||t->vararg||t->old_style)
        fe_error(loc,"nested functions require a directly callable non-variadic prototype");
        if (p_is_vm(t->base)) {
          /* GNU constructs the return type in the declaring function,
             even if the nested body never runs. */
          Var *capture = variable(V_TYPEDEF,name,t->base,loc);
          capture->local = true;
          Stmt *init = statement(S_DECL,loc);
          init->var = capture;
          out->body = init;
        }
        for (Var *param=t->params;param;param=param->next)
        if (p_is_vm(fe_var_declared_param_type(param)))
        fe_error(param->loc,"variably modified nested function parameters are not supported");
        fe_attr_validate(p,attrs,ATTR_FUNCTION);
        if (attrs&&(attrs->alias||attrs->weak||attrs->used||attrs->retain||attrs->section||
                   attrs->visibility||attrs->always_inline||attrs->ctor_priority||attrs->dtor_priority))
        fe_error(loc,"linkage or always-inline attributes on a nested function are not supported");
        Var *v = variable(V_FUNCTION,name,t,loc);
        v->internal = true;
        v->x64_isa = p->function->x64_isa;
        size_t len = strlen(name)+64;
        char *symbol = fe_ast_alloc(len);
        snprintf(symbol,len,".c23.nested.%u.%s",p->scope->ctx->unique++,name);
        FeVarRare *vr = fe_var_rare_ensure(v);
        vr->nested_owner = p->function;
        vr->asm_name = symbol;
        vr->attrs = attrs;
        p->function->has_nested = true;
        p_bind(p,v);
        append_global(p,v);
        function_body(p,v,t,loc);
        return out;
      }
      if (!file&&(sc&SC_AUTO))
      fe_error(loc,"forward declarations of nested functions are not supported");
      if (t->old_style) {
        if (!file||!first||fe_eq(p_peek(p),";")||fe_eq(p_peek(p),","))
        fe_error(loc,"parameter names (without types) in function declaration");
        old_style_definition_diagnostic(p,loc);
        old_parameters(p,t);
      } else if (!t->prototype&&fe_eq(p_peek(p),"{")) {
        Type *definition = fe_ast_alloc(sizeof(*definition));
        *definition = *t;
        definition->old_style = true;
        t = definition;
        old_style_definition_diagnostic(p,loc);
      }
      Binding *prior = file ? find(&root(p)->names,name) : NULL;
      bool definition = fe_eq(p_peek(p),"{");
      /* A rejected declaration does not replace the previous function's
         type or attributes, and need not stop unrelated diagnostics. */
      if (prior&&prior->var->kind==V_FUNCTION&&!definition&&
         !fe_types_compatible(prior->var->type,t,false)) {
        fe_semantic_error(loc,"conflicting types for '%s'",name);
        fe_note(prior->var->loc,"previous declaration of '%s'",name);
        first = false;
        continue;
      }
      if (definition&&p->options&&!(sc&SC_STATIC)&&strcmp(name,"main")) {
        bool declared = prior && prior->var->kind == V_FUNCTION;
        if (p->options->warn_missing_prototypes&&(!declared||!prior->var->type->prototype))
        fe_warn(loc,"no previous prototype for '%s' [-Wmissing-prototypes]",name);
        else if (p->options->warn_missing_declarations&&!declared)
        fe_warn(loc,"no previous declaration for '%s' [-Wmissing-declarations]",name);
      }
      fe_attr_validate(p,attrs,ATTR_FUNCTION);
      if (attrs&&attrs->nodiscard&&t->base->kind==TY_VOID&&(!p->options||!p->options->no_attributes))
      fe_warn(attrs->diag?attrs->diag->nodiscard_at:attrs->loc,"'nodiscard' attribute applied to '%s' with void return type [-Wattributes]",name);
      if (attrs&&attrs->alias&&!file)fe_error(attrs->loc,"alias declarations require file scope");
      if (attrs&&(attrs->ctor_priority||attrs->dtor_priority)) {
        if (!file)fe_error(attrs->loc,"constructor and destructor attributes require file scope");
        if (t->base->kind!=TY_VOID||t->params||t->vararg)
        fe_error(attrs->loc,"constructor and destructor require a void function with no arguments");
      }
      Var *v = global(p,V_FUNCTION,name,t,loc,sc);
      set_asm_name(v,asm_name,loc);
      v->inline_hint |= !!(sc&SC_INLINE);
      v->x64_isa |= x64_isa;
      if (file&&(!(sc&SC_INLINE)||(sc&SC_EXTERN)))v->inline_file_external =
          true;
      if (file&&p->options&&p->pragma_xfeatures!=p->options->x64_subfeatures) {
        FeAttrs pragma = {
          .loc = loc,
          .vector_on = p->pragma_xfeatures&~p->options->x64_subfeatures,
          .vector_off = p->options->x64_subfeatures&~p->pragma_xfeatures
        };
        fe_attr_merge(&fe_var_rare_ensure(v)->attrs,&pragma);
      }
      merge_link_attrs(v,attrs);
      const FeAttrs *target = fe_var_attrs(v);
      if (target)v->x64_isa = (v->x64_isa&~target->target_off)
          | target->target_on;
      if (!file) p_bind(p,v);
      if (fe_eq(p_peek(p),"{")) {
        if (!file || !first) fe_error(loc,"function definition not allowed here");
        const FeAttrs *va = fe_var_attrs(v);
        if (va&&va->alias)fe_error(loc,"'%s' cannot have both a definition and an alias target",name);
        bool inl = !!(sc&SC_INLINE), ext = !!(sc&SC_EXTERN);
        bool gnu = (va && va->gnu_inline) ||
        (p->options && (p->options->gnu89_inline > 0 ||
                        (!p->options->gnu89_inline
                         && p->options->standard_year < 1999)));
        if (v->body&&v->inline_def_gnu&&v->inline_definition&&v->inline_def_extern&&
           !v->internal&&!(inl&&gnu&&ext)) {
          if (va&&va->always_inline)
          fe_error(loc,"replacement of an always_inline GNU inline body is unsupported");
          /* With no forced inlining, calls may choose the ordinary
             external definition instead of the prior inline-only body. */
          v->body = NULL;
          v->locals = NULL;
        }
        v->inline_definition = inl;
        v->inline_def_gnu = gnu;
        v->inline_def_extern = ext;
        if (target&&(target->vector_on||target->vector_off)) {
          const FeOptions *saved = p->options;
          FeOptions scoped = *saved;
          uint32_t f = (saved->x64_subfeatures&~target->vector_off)
              | target->vector_on;
          scoped.x64_subfeatures = f;
          scoped.march_avx = (f >> FE_XF_AVX)&1;
          scoped.march_avx2 = (f >> FE_XF_AVX2)&1;
          scoped.march_avx512 = (f >> FE_XF_AVX512F)&1;
          scoped.march_fma = (f >> FE_XF_FMA)&1;
          scoped.no_sse2 = !(f&1);
          if (f&1)scoped.no_sse = false;
          p->options = &scoped;
          function_body(p,v,t,loc);
          p->options = saved;
        } else function_body(p,v,t,loc);
        return out;
      }
    } else {
      fe_attr_validate(p,attrs,ATTR_OBJECT);
      if (attrs&&attrs->has_cleanup&&attrs->diag&&attrs->diag->cleanup.text&&(file||(sc&(SC_STATIC|SC_EXTERN|SC_TLS)))&&(!p->options||!p->options->no_attributes))
      fe_warn(attrs->diag->cleanup.loc,"cleanup attribute ignored for non-automatic object [-Wattributes]");
      if (attrs&&attrs->uninitialized&&(file||(sc&(SC_STATIC|SC_EXTERN|SC_TLS))))
      fe_warn(attrs->loc,"uninitialized attribute ignored for non-automatic object");
      if (attrs&&(attrs->section||attrs->used||attrs->retain||attrs->weak||attrs->alias)&&!file&&!(sc&(SC_STATIC|SC_EXTERN)))
      fe_error(loc,"linkage attributes cannot apply to an automatic object");
      if (attrs&&attrs->alias&&(!file||!(sc&(SC_EXTERN|SC_STATIC))))
      fe_error(loc,"object aliases require file scope and extern or static");
      /* GNU C allows address-only linker symbols with no object extent. */
      if (t->kind==TY_VOID && (!(p->options&&p->options->gnu) || !(sc&SC_EXTERN) ||
          (sc&(SC_TLS|SC_CONSTEXPR)) || inferred || fe_eq(p_peek(p),"=") || (attrs&&attrs->alias)))
      fe_error(loc,"object '%s' has void type",name);
      Binding *prior = (sc&SC_CONSTEXPR) ? find(&p->scope->names,name) : NULL;
      if (prior) {
        fe_semantic_error(loc,"underspecified declaration of '%s', which is already declared in this scope",name);
        /* Parse the initializer with the new type without mutating the
           earlier declaration or generating a second definition. */
        Var *old = prior->var, *recovery = variable(V_OBJECT,name,t,loc);
        if (!file&&old->kind==V_OBJECT&&!old->local&&!old->block_static) {
          fe_semantic_error(loc,"declaration of '%s' with no linkage follows extern declaration",name);
          fe_note(old->loc,"previous declaration of '%s'",name);
        }
        recovery->is_constexpr = true;
        recovery->local = !file;
        prior->var = recovery;
        if (p_accept(p,"="))init_object(p,recovery);
        else fe_semantic_error(loc,"'constexpr' requires an initialized data declaration");
        prior->var = old;
        first = false;
        continue;
      }
      Var *v;
      bool selection_initialized = selection && (inferred || fe_eq(p_peek(p),"="));
      if (file || (sc&SC_EXTERN)) {
        /* A file-scope constexpr definition has internal linkage. A
           later compatible extern declaration finds the same binding. */
        unsigned link_storage = sc | ((file
            && (sc&SC_CONSTEXPR)) ? SC_STATIC : 0);
        v = global(p,V_OBJECT,name,t,loc,link_storage);
        set_asm_name(v,asm_name,loc);
        merge_link_attrs(v,attrs);
        if (!file) {
          if (p->options&&p->options->c23&&(t->kind==TY_STRUCT||t->kind==TY_UNION)&&
             !t->incomplete&&!v->type->incomplete)bind_record_extern(p,v,t,loc);
          else p_bind(p,v);
        }
        v->is_constexpr = !!(sc&SC_CONSTEXPR) || v->is_constexpr;
        bool has_init = inferred || p_accept(p,"=");
        if (file&&v->internal) {
          if (file_const_type(t)) {
            if (has_init||(!v->initializer&&(v->defined||!(sc&SC_EXTERN))))
            record_unused_const(p,v,t,decl);
          } else v->unused_check = FE_UNUSED_VARIABLE;
        }
        /* C23: a file-scope TLS object without extern is a definition, even
           without an initializer. Unlike an ordinary tentative definition it
           must already have a complete composite type, and cannot be repeated. */
        const FeAttrs *va = fe_var_attrs(v);
        bool tls_def = file && v->tls && p->options && p->options->c23 &&
        (!(sc&SC_EXTERN) || has_init) && !(va && va->alias);
        if (tls_def&&v->defined) {
          fe_semantic_error(loc,"redefinition of '%s'",name);
          fe_note(v->rare?v->rare->tls_definition_loc:(SrcLoc){0},"previous definition of '%s'",name);
          if (has_init&&!inferred) {
            Var recovery = *v;
            recovery.initializer = NULL;
            init_object(p,&recovery);
          }
          first = false;
          continue;
        }
        if (tls_def) {
          fe_var_rare_ensure(v)->tls_definition_loc = loc;
          if (!has_init&&v->type->incomplete) {
            if (v->internal&&v->type->kind==TY_ARRAY&&p->options->pedantic_errors)
            fe_semantic_error(loc,"array size missing in '%s'",name);
            else fe_semantic_error(loc,"storage size of '%s' isn't known",name);
          }
        }
        if (has_init) {
          if (!file) fe_error(loc,"block-scope extern object cannot have initializer");
          if (va&&va->alias)fe_error(loc,"'%s' cannot have both a definition and an alias target",name);
          if (inferred) {
            if (sc&SC_EXTERN)fe_warn(loc,"'%s' initialized and declared 'extern'",name);
            v->initializer = inferred;
          } else {
            if (file&&constexpr_extern)fe_warn(loc,"'%s' initialized and declared 'extern'",name);
            init_object(p,v);
          }
          v->defined = true;
          v->external = false;
        } else if (!(sc&SC_EXTERN)) {
          v->defined = true;
          v->external = false;
        }
      } else {
        v = variable(V_OBJECT,name,t,loc);
        if (register_name)fe_var_rare_ensure(v)->register_name = register_name;
        p_bind(p,v);
        set_asm_name(v,asm_name,loc);
        if (attrs)fe_attr_merge(&fe_var_rare_ensure(v)->attrs,attrs);
        v->unused_check = FE_UNUSED_VARIABLE;
        if (sc&SC_STATIC) {
          size_t n = strlen(name)+64;
          char *symbol = fe_ast_alloc(n);
          snprintf(symbol,n,".c23.static.%u.%s",p->scope->ctx->unique++,name);
          const FeAttrs *va = fe_var_attrs(v);
          if (va&&va->weak)fe_error(loc,"weak declaration '%s' must have external linkage",name);
          v->name = symbol;
          v->internal = true;
          v->tls = !!(sc&SC_TLS);
          v->block_static = true;
          append_global(p,v);
        } else {
          v->auto_zero = p->options && p->options->auto_var_zero && !(attrs
              && attrs->uninitialized);
          v->local = true;
          v->lexical_owner = p->function;
          v->next = p->function->locals;
          p->function->locals = v;
          bind_cleanup(p,v,sc);
        }
        v->defined = true;
        v->is_constexpr = !!(sc&SC_CONSTEXPR);
        if (inferred) {
          v->initializer = inferred;
          v->inferred_vm = v->local && p_is_vm(v->type);
        } else if (p_accept(p,"=")) init_object(p,v);
        if (v->local||p_is_vm(v->type)) {
          Stmt *item = statement(S_DECL,loc);
          item->var = v;
          *tail = item;
          tail = &item->next;
        }
        if (v->type->incomplete) fe_error(loc,"object '%s' has incomplete type",name);
        if (sc&(SC_STATIC|SC_TLS))p_record_inline_storage(p,v->type,loc,name);
      }
      if (selection) {
        selection->object = v;
        selection->initialized = selection_initialized;
      }
      if (sc&SC_CONSTEXPR) {
        if (!v->initializer) fe_semantic_error(loc,"'constexpr' requires an initialized data declaration");
        else {
          /* Its own initializer cannot refer to this object as an already
             established constant. Install the value only after validation. */
          Expr *value = v->initializer;
          v->initializer = NULL;
          p_check_constexpr(p,value);
          v->initializer = value;
        }
      }
    }
    if (fe_eq(p_peek(p),",")&&first&&(sc&SC_CONSTEXPR))
    fe_semantic_error(loc,"'constexpr' requires a single declarator");
    if ((sc&SC_INFER) && fe_eq(p_peek(p),",")) {
      fe_semantic_error(loc,"type inference requires a single declarator");
      skip_bad_auto_declaration(p,false);
      return out;
    }
    first = false;
  } while (p_accept(p,","));
  if (selection)selection->separator = p_accept(p,";");
  else p_expect(p,";");
  return out;
}
static Stmt *parse_declaration(Parser *p,bool file,SelectionDeclaration *selection) {
  /* GNU __extension__ in front of a declaration covers its initializer
     or function body as well as its type specifiers. */
  size_t first = p->pos;
  bool old = p->extension_expression;
  while (p_accept(p,"__extension__"))p->extension_expression = true;
  Stmt *s = declaration_body(p,file,selection);
  p->extension_expression = old;
  if (p->options&&p->options->parse_observe)
  p->options->parse_observe(p->options->parse_observe_ctx,file?FE_PARSE_FILE_DECL:FE_PARSE_DECL,first,p->pos,s);
  return s;
}
static Stmt *declaration(Parser *p,bool file) {
  return parse_declaration(p,file,NULL);
}
