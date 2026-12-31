static bool cdirect_scalar_type(Type *t) {
  if (!t)return false;
  if (t->kind==TY_PTR)return true;
  if (t->kind==TY_FLOAT)return t->bits == 32 || t->bits == 64;
  return fe_is_integer(t) && (t->bits == 1 || t->bits == 8 || t->bits == 16
      || t->bits == 32 || t->bits == 64);
}

static void cscan_mark_lvalue(const Expr *e,bool addr_taken) {
  while (e) {
    if (e->kind==X_VAR) {
      if (e->var) {
        e->var->cir_mutated_or_addr = true;
        if (addr_taken)e->var->cir_addr_taken = true;
      }
      return;
    }
    if (e->kind==X_FIELD||e->kind==X_CAST||e->kind==X_INDEX) {
      e = e->a;
      continue;
    }
    if (e->kind==X_COMMA) {
      e = e->b;
      continue;
    }
    if (e->kind==X_COND) {
      cscan_mark_lvalue(e->b,addr_taken);
      e = fe_expr_c(e);
      continue;
    }
    return;
  }
}

/* Source escape facts use the declared C name, not a linker alias. */
static bool csource_returns_twice(const Var *v) {
  const FeAttrs *a = fe_var_attrs(v);
  return (a&&a->returns_twice) || cir_setjmp_symbol_arity(v->name);
}
static void cscan_type_mut(const Type *t,bool *has_barrier,bool *locals_barrier);
static void cscan_stmt_mut(const Stmt *s,bool *has_barrier,bool *locals_barrier);
static void cscan_expr_mut(const Expr *e,bool *has_barrier,bool *locals_barrier) {
  for (;e;e=e->next) {
    if (e->has_range_init)cscan_expr_mut(fe_expr_range_init(e),has_barrier,locals_barrier);
    if (fe_expr_of_type(e))cscan_type_mut(fe_expr_of_type(e),has_barrier,locals_barrier);
    switch ((ExprKind)e->kind) {
      case X_VAR :
      break;
      case X_INDEX :
      cscan_expr_mut(e->a,has_barrier,locals_barrier);
      cscan_expr_mut(e->b,has_barrier,locals_barrier);
      break;
      case X_ADDR :
      cscan_mark_lvalue(e->a,true);
      cscan_expr_mut(e->a,has_barrier,locals_barrier);
      break;
      case X_ASSIGN :
      case X_PREINC : case X_PREDEC : case X_POSTINC : case X_POSTDEC :
      cscan_mark_lvalue(e->a,false);
      cscan_expr_mut(e->a,has_barrier,locals_barrier);
      cscan_expr_mut(e->b,has_barrier,locals_barrier);
      cscan_expr_mut(fe_expr_c(e),has_barrier,locals_barrier);
      break;
      case X_VA_START : case X_VA_COPY : case X_VA_END : case X_VA_ARG :
      case X_CLEAR_PADDING : case X_ATOMIC :
      cscan_mark_lvalue(e->a,true);
      cscan_mark_lvalue(e->b,true);
      cscan_expr_mut(e->a,has_barrier,locals_barrier);
      cscan_expr_mut(e->b,has_barrier,locals_barrier);
      cscan_expr_mut(fe_expr_c(e),has_barrier,locals_barrier);
      break;
      case X_GNU_SETJMP : case X_GNU_LONGJMP : case X_LABEL_ADDR :
      case X_FRAME_ADDRESS : case X_RETURN_ADDRESS : case X_ALLOCA :
      *has_barrier = true;
      cscan_expr_mut(e->a,has_barrier,locals_barrier);
      cscan_expr_mut(e->b,has_barrier,locals_barrier);
      break;
      case X_CALL : {
        const Expr *target = e->a;
        if (target&&target->kind==X_VAR&&target->var) {
          /* An ordinary named call is the same target for both checks. */
          if (csource_returns_twice(target->var)) {
            *has_barrier = true;
            if (locals_barrier)*locals_barrier = true;
          }
        } else if (locals_barrier&&!*locals_barrier) {
          /* Only the local-home proof unwraps casts/address-of. */
          while (target&&(target->kind==X_CAST||target->kind==X_ADDR))target =
              target->a;
          if (target&&target->kind==X_VAR&&target->var&&csource_returns_twice(target->var))
          *locals_barrier = true;
        }
        cscan_expr_mut(e->a,has_barrier,locals_barrier);
        cscan_expr_mut(e->b,has_barrier,locals_barrier);
        break;
      }
      case X_STMT_EXPR :
      cscan_stmt_mut(fe_expr_statements(e),has_barrier,locals_barrier);
      break;
      default :
      cscan_expr_mut(e->a,has_barrier,locals_barrier);
      cscan_expr_mut(e->b,has_barrier,locals_barrier);
      cscan_expr_mut(fe_expr_c(e),has_barrier,locals_barrier);
      break;
    }
  }
}

static void cscan_stmt_mut(const Stmt *s,bool *has_barrier,bool *locals_barrier) {
  for (;s;s=s->next) {
    if (s->kind==S_ASM) {
      *has_barrier = true;
      continue;
    }
    /* A static label table can hide label-address expressions outside the
     * function AST. Computed goto still acts as a local-binding barrier.
     * Keep this separate from existing parameter and escape classification
     * so opt-out behavior stays byte-identical. */
    if (locals_barrier&&s->kind==S_GOTO&&s->expr)*locals_barrier = true;
    if (s->kind==S_DECL&&s->var&&s->var->initializer)
    cscan_expr_mut(s->var->initializer,has_barrier,locals_barrier);
    if (s->expr)cscan_expr_mut(s->expr,has_barrier,locals_barrier);
    if (fe_stmt_step(s))cscan_expr_mut(fe_stmt_step(s),has_barrier,locals_barrier);
    if (fe_stmt_initial(s))cscan_stmt_mut(fe_stmt_initial(s),has_barrier,locals_barrier);
    if (s->body)cscan_stmt_mut(s->body,has_barrier,locals_barrier);
    if (fe_stmt_other(s))cscan_stmt_mut(fe_stmt_other(s),has_barrier,locals_barrier);
  }
}

static void cscan_type_mut(const Type *t,bool *has_barrier,bool *locals_barrier) {
  for (;t&&(t->kind==TY_ARRAY||t->kind==TY_PTR||t->kind==TY_FN);t=t->base) {
    Expr *vc = fe_type_vla_count(t), *to = fe_type_typeof_operand(t);
    if (vc)cscan_expr_mut(vc,has_barrier,locals_barrier);
    if (to)cscan_expr_mut(to,has_barrier,locals_barrier);
  }
}

static bool cbyte_loop_wrapper_candidate(const CirModule *m,const Var *fn,const Type *ft) {
  if (!m->native_byte_loops||ft->old_style||ft->vararg||ft->base->kind!=TY_VOID||fe_var_lexical_owner(fn))
  return false;
  unsigned np = 0;
  for (const Var *p=ft->params;p;p=p->next) {
    if (p->type->kind!=TY_PTR)return false;
    if (++np>2)return false;
  }
  if (!np)return false;
  const Stmt *outer = fn->body
      && fn->body->kind == S_BLOCK ? fn->body->body : NULL;
  return outer && outer->kind == S_FOR &&
  (!outer->next
      || (outer->next->kind == S_RETURN && !outer->next->expr
          && !outer->next->next));
}

/* The initial local pilot needs no new CFG or escape reconstruction.
 * Only declarations in the uninterrupted entry prefix qualify. Every
 * preceding initializer must be an ordinary expression that cannot jump
 * into/out of a statement expression or evaluate a variably modified type.
 * Ordinary direct calls are allowed, except returns-twice/nonlocal forms.
 * The existing whole-function mutation/address walk provides the other
 * proof; don't infer addresslessness from a const qualifier. */
static bool croot_init_ok(const Expr *e,const Var *v,unsigned *budget) {
  for (;e;e=e->next) {
    if (!*budget)return false;
    --*budget;
    if (e->has_range_init||!e->type||p_is_vm(e->type))return false;
    switch ((ExprKind)e->kind) {
      case X_VAR : if (e->var==v)return false;
      break;
      case X_INT : case X_FLOAT : case X_STRING : break;
      case X_CAST : if (e->of_type)return false;
      break;
      case X_ADDR : case X_DEREF : case X_FIELD : case X_INDEX :
      case X_NEG : case X_BNOT : case X_NOT : case X_ADD : case X_SUB : case X_MUL :
      case X_DIV : case X_MOD : case X_SHL : case X_SHR : case X_AND : case X_XOR : case X_OR :
      case X_LT : case X_LE : case X_GT : case X_GE : case X_EQ : case X_NE :
      case X_LAND : case X_LOR : case X_COMMA : case X_COND : case X_BRANCHLESS_CHOICE :
      case X_ASSIGN : case X_PREINC : case X_PREDEC : case X_POSTINC : case X_POSTDEC : break;
      case X_CALL : {
        const Expr *target = e->a;
        while (target&&(target->kind==X_CAST||target->kind==X_ADDR)) {
          if (target->kind==X_CAST&&target->of_type)return false;
          target = target->a;
        }
        if (!target||target->kind!=X_VAR||!target->var||
         target->var->kind!=V_FUNCTION)return false;
        if (csource_returns_twice(target->var))return false;
        break;
      }
      default : return false;
    }
    if (!croot_init_ok(e->a,v,budget)||!croot_init_ok(e->b,v,budget)||
       !croot_init_ok(fe_expr_c(e),v,budget))return false;
  }
  return true;
}
static bool cmark_entry_locals(const Stmt *s,CMemOriginCensus *census,unsigned *budget) {
  for (;s;s=s->next) {
    if (!*budget)return false;
    --*budget;
    if (s->kind==S_EMPTY)continue;
    if (s->kind==S_BLOCK&&!s->lexical_scope) {
      if (!cmark_entry_locals(s->body,census,budget))return false;
      continue;
    }
    if (s->kind!=S_DECL||!s->var)return false;
    Var *v = s->var;
    if (v->kind!=V_OBJECT||!v->local||p_is_vm(v->type)||v->inferred_vm||
       fe_var_cleanup_fn(v)||(fe_var_attrs(v)&&fe_var_attrs(v)->has_cleanup))return false;
    unsigned init_budget = 128;
    if (v->initializer&&!croot_init_ok(v->initializer,v,&init_budget))return false;
    if (!v->initializer||v->native_immediate_alias||v->cir_mutated_or_addr||
       !cdirect_scalar_type(v->type)||v->type->is_volatile||v->type->is_atomic||
       v->type->address_space||fe_var_capture_slot(v)||fe_var_register_name(v))continue;
    v->cir_direct_scalar = true;
    if (census)census->locals_direct++;
  }
  return true;
}

static bool cclassify_direct_scalars(const CirModule *m,const Var *fn,const Type *ft,
                                     bool enable_direct,CMemOriginCensus *census) {
  for (Var *p=ft->params;p;p=p->next) {
    p->cir_addr_taken = false;
    p->cir_mutated_or_addr = false;
    p->cir_direct_scalar = false;
  }
  for (Var *l=fn->locals;l;l=l->next) {
    l->cir_addr_taken = false;
    l->cir_mutated_or_addr = false;
    l->cir_direct_scalar = false;
  }
  bool fn_barrier = ft->vararg || fn->has_nested ||
  cbyte_loop_wrapper_candidate(m,fn,ft);
  bool local_barrier = false;
  bool *local_barrier_out = enable_direct
      && m->direct_scalar_locals ? &local_barrier : NULL;
  if (!fn_barrier||census) {
    for (const Var *p=ft->params;p;p=p->next) {
      cscan_type_mut(fe_var_declared_param_type(p),&fn_barrier,local_barrier_out);
    }
    for (const Var *l=fn->locals;l;l=l->next)cscan_type_mut(l->type,&fn_barrier,local_barrier_out);
    cscan_stmt_mut(fn->body,&fn_barrier,local_barrier_out);
  }
  for (Var *p=ft->params;p;p=p->next) {
    if (census)census->params_total++;
    if (fn_barrier) {
      if (census)census->params_rej_barrier++;
      continue;
    }
    if (p->type->transparent_union||!cdirect_scalar_type(p->type)) {
      if (census)census->params_rej_type++;
      continue;
    }
    if (p->type->is_volatile||p->type->is_atomic||
       (p->rare&&(p->rare->capture_slot||p->rare->register_name||p->rare->cleanup_fn||
                  (p->rare->attrs&&p->rare->attrs->has_cleanup)))) {
      if (census)census->params_rej_qual++;
      continue;
    }
    if (p->cir_mutated_or_addr) {
      if (census)census->params_rej_mut_addr++;
      continue;
    }
    if (enable_direct) {
      p->cir_direct_scalar = true;
      if (census)census->params_direct++;
    }
  }
  if (enable_direct&&m->direct_scalar_locals&&!fn_barrier&&!local_barrier&&fn->body&&fn->body->kind==S_BLOCK) {
    unsigned budget = 128;
    (void)cmark_entry_locals(fn->body->body,census,&budget);
  }
  if (census) {
    for (Var *l=fn->locals;l;l=l->next) {
      if (l->kind!=V_OBJECT||!l->local)continue;
      census->locals_total++;
      if (!fn_barrier&&!l->cir_mutated_or_addr&&cdirect_scalar_type(l->type)&&
         !l->type->is_volatile&&!l->type->is_atomic&&!fe_var_capture_slot(l)&&!fe_var_cleanup_fn(l))
      census->locals_readonly_scalar++;
    }
  }
  return fn_barrier;
}
