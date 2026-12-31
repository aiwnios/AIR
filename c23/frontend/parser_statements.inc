static void check_for_init_declarations(Parser *p,SrcLoc at) {
  const FeOptions *o = p->options;
  if (!o||o->quiet||o->standard_year<1999||o->warn_c11_c23<0)return;
  bool pedantic = !o->c23 && (o->warn_pedantic || o->pedantic_errors);
  if (!pedantic&&o->warn_c11_c23==0)return;
  const char *group = o->warn_c11_c23 > 0 ? "-Wc11-c23-compat" : "-Wpedantic";
  void(*diagnose)(SrcLoc, const char *, ...) =
      (pedantic && o->pedantic_errors)
      || o->werror ? fe_semantic_error : fe_warn;

  /* The scope has just been entered and only the initial declaration has
     been parsed. Inspect its own bindings, not the parent scope, so a
     reference to an existing tag is not mistaken for a declaration. */
  for (unsigned i=0;i<BUCKETS;i++) {
    for (Binding *b=first_binding(&p->scope->names,i);b;b=b->next) {
      Var *v = b->var;
      if (v->kind!=V_OBJECT)
      diagnose(at,"declaration of non-variable '%s' in 'for' loop initial declaration [%s]",b->name,group);
      else if (v->block_static)
      diagnose(v->loc,"declaration of static variable '%s' in 'for' loop initial declaration [%s]",b->name,group);
      else if (!v->local)
      /* An extern binding can share the Var of an earlier declaration. */
      diagnose(at,"declaration of 'extern' variable '%s' in 'for' loop initial declaration [%s]",b->name,group);
    }
    for (Binding *b=first_binding(&p->scope->tags,i);b;b=b->next) {
      const char *kind = b->tag->kind == TY_STRUCT
          ? "struct" : b->tag->kind == TY_UNION ? "union" : "enum";
      diagnose(at,"'%s %s' declared in 'for' loop initial declaration [%s]",kind,b->name,group);
    }
  }
}

static Stmt *block(Parser *p,bool new_scope) {
  size_t first = p->pos;
  SrcLoc loc = p_expect(p,"{").loc;
  if (new_scope) p_enter(p);
  Stmt *b = statement(S_BLOCK,loc);
  b->lexical_scope = true;
  Stmt **tail = &b->body;
  local_labels(p);
  while (!p_accept(p,"}")) {
    if (p_peek(p).kind==T_EOF) fe_error(loc,"unterminated compound statement");
    Stmt *s = p_stmt(p);
    *tail = s;
    tail = &s->next;
  }
  if (new_scope) p_leave(p);
  if (p->options&&p->options->parse_observe)
  p->options->parse_observe(p->options->parse_observe_ctx,FE_PARSE_BLOCK,first,p->pos,b);
  return b;
}
Stmt *p_stmt_expr_block(Parser *p) {
  Context *c = p->scope->ctx;
  ExprScope *scope = parse_alloc(c,sizeof(*scope));
  scope->previous = c->stmt_expr;
  c->stmt_expr = scope;
  Stmt *s = block(p,true);
  c->stmt_expr = scope->previous;
  return s;
}
static Expr *paren_expr(Parser *p) {
  p_expect(p,"(");
  Expr *e = p_expr(p);
  p_expect(p,")");
  return e;
}
static void selection_declaration_compat(Parser *p,Tok first) {
  const FeOptions *o = p->options;
  if (!o||o->warn_c23_c2y<0||p->extension_expression||fe_eq(first,"__extension__"))return;
  const char *message = "ISO C does not support if declarations before C2Y";
  if (!o->c2y&&o->pedantic_errors)fe_semantic_error(first.loc,"%s",message);
  else if (o->warn_c23_c2y>0)fe_warn(first.loc,"%s [-Wc23-c2y-compat]",message);
  else if (!o->c2y&&o->warn_pedantic)fe_warn(first.loc,"%s [-Wpedantic]",message);
}
static Expr *selection_test(Parser *p,bool *scoped,Stmt **ini) {
  p_expect(p,"(");
  Expr *e;
  if (p_is_type(p)) {
    if (!*scoped) {
      p_enter(p);
      *scoped = true;
    }
    Tok first = p_peek(p);
    selection_declaration_compat(p,first);
    SelectionDeclaration declaration = {0};
    *ini = parse_declaration(p,false,&declaration);
    if (declaration.separator&&!fe_eq(p_peek(p),")")) {
      if (!declaration.count)fe_semantic_error(first.loc,"empty declaration in selection condition");
      e = p_expr(p);
    } else {
      Var *v = declaration.object;
      e = fe_ast_alloc(sizeof *e);
      if (declaration.separator) {
        fe_semantic_error(p_peek(p).loc,"expected expression after selection declaration");
        v = NULL;
      } else if (declaration.count>1) {
        fe_semantic_error(first.loc,"declaration in condition can only declare a single object");
        v = NULL;
      } else if (!v||!declaration.initialized) {
        fe_semantic_error(first.loc,"declaration in the controlling expression must have an initializer");
        v = NULL;
      }
      if (v) {
        *e = (Expr){
          .kind = X_VAR, .type = v->type, .loc = first.loc, .var = v
        };
        v->referenced = true;
      } else *e = (Expr){
        .kind = X_INT, .type = fe_integer(32,false,3), .loc = first.loc
      };
    }
  } else e = p_expr(p);
  p_expect(p,")");
  return e;
}
/* The selection header has the lifetime of its entire statement. An
   existing lexical block executes the declaration once, protects its VM
   region and unwinds cleanup on any exit; the IF/SWITCH CFG is unchanged. */
static Stmt *with_selection_declaration(Stmt *ini,Stmt *s) {
  if (!ini)return s;
  Stmt **last = &ini->body;
  while (*last)last = &(*last)->next;
  *last = s;
  ini->lexical_scope = true;
  return ini;
}
static Expr *condition(Expr *e) {
  e = p_value(e);
  if (!fe_has_truth(e->type))
  fe_error(e->loc,"controlling expression must have scalar type");
  return e;
}
/* C99 made a selection/iteration itself and each of its substatements
   separate blocks. A compound body already creates the required scope. */
static bool control_blocks(Parser *p) {
  return !p->options || p->options->standard_year >= 1999;
}
static Stmt *control_body(Parser *p) {
  size_t first = p->pos;
  bool braced = fe_eq(p_peek(p),"{");
  Stmt *b;
  if (!control_blocks(p)||braced)b = p_stmt(p);
  else {
    b = statement(S_BLOCK,p_peek(p).loc);
    b->lexical_scope = true;
    p_enter(p);
    b->body = p_stmt(p);
    p_leave(p);
  }
  if (!braced&&p->options&&p->options->parse_observe)
  p->options->parse_observe(p->options->parse_observe_ctx,FE_PARSE_CONTROL_BODY,first,p->pos,b);
  return b;
}
/* Only the immediately labeled control statement's body is in scope.
   Its initializer, condition and increment are not named jump targets. */
static Stmt *named_body(Parser *p,Stmt *target,Label *name) {
  Context *c = p->scope->ctx;
  NamedControl f = {name, target, c->named};
  bool loop = target->kind != S_SWITCH;
  if (name)c->named = &f;
  if (loop)++c->loop_depth;
  Stmt *body = control_body(p);
  if (loop)--c->loop_depth;
  c->named = f.outer;
  return body;
}
/* Switch dispatch uses promoted values. Diagnostics also need the original
   integer values and the domain of a narrower controlling expression. A
   sign-and-magnitude view handles those comparisons without converting a
   full-width unsigned constant to a host signed type. */
typedef struct {
  CaseWord magnitude;
  bool negative;
} CaseNumber;
static CaseWord case_bits(Parser *p, Expr *e) {
  uint64_t lo, hi;
  p_const_words(p,e,&lo,&hi);
  return ((CaseWord)hi<<64) | lo;
}
static CaseNumber case_number(CaseWord bits,Type *t) {
  bool negative = !t->uns && (bits >> 127) != 0;
  return (CaseNumber){negative ? 0-bits : bits, negative};
}
static bool case_same(CaseNumber a,CaseNumber b) {
  return a.magnitude == b.magnitude && a.negative == b.negative;
}
static CaseWord case_mask(unsigned n) {
  return ~(CaseWord)0 >> (128-n);
}
static CaseWord case_order(CaseWord u,Type *t) {
  u &= case_mask(t->bits);
  return t->uns ? u : u ^ ((CaseWord)1 << (t->bits-1));
}
static int case_bound(CaseNumber n,unsigned bits,bool uns) {
  CaseWord sign = (CaseWord)1 << (bits-1);
  if (n.negative)return uns || n.magnitude > sign ? -1 : 0;
  return n.magnitude > (uns ? case_mask(bits) : sign-1) ? 1 : 0;
}
static const char *case_decimal(CaseNumber n,char *buf) {
  char *end = buf+40;
  *end = '\0';
  do {
    *--end = (char)('0'+n.magnitude % 10);
    n.magnitude /= 10;
  } while (n.magnitude);
  if (n.negative)*--end = '-';
  return end;
}
static const char *case_type_name(Type *t,char *buf,size_t cap) {
  if (t->kind==TY_BOOL)return "_Bool";
  if (t->kind==TY_ENUM&&t->base)t = t->base;
  if (t->is_plain_char)return "char";
  if (!t->rank) {
    snprintf(buf,cap,"%s_BitInt(%u)",t->uns?"unsigned ":"",t->bits);
    return buf;
  }
  switch (t->rank) {
    case 1 : return t->uns ? "unsigned char" : "signed char";
    case 2 : return t->uns ? "short unsigned int" : "short int";
    case 3 : return t->uns ? "unsigned int" : "int";
    case 4 : return t->uns ? "long unsigned int" : "long int";
    case 5 : return t->uns ? "long long unsigned int" : "long long int";
    default : return t->uns ? "unsigned __int128" : "__int128";
  }
}
/* GNU case labels may fold an integer sentinel cast to a pointer and back.
   The address must be purely numeric: a relocation for an object/function,
   or a runtime pointer, is never a valid switch key. Keep the exception
   here rather than broadening C integer constant expressions everywhere. */
static bool case_constant(Parser *p,Expr *e) {
  if (p_is_ice(e))return true;
  if (e->kind!=X_CAST||!fe_is_integer(e->type)||e->a->kind!=X_CAST||
     e->a->type->kind!=TY_PTR||e->type->bits>e->a->type->bits||
     !p_is_ice(e->a->a))return false;
  const FeOptions *o = p->options;
  if (o&&!p->extension_expression) {
    const char *msg =
        "case label is not an integer constant expression [-Wpedantic]";
    if (o->pedantic_errors || (o->warn_pedantic&&o->werror&&!o->quiet))
    fe_semantic_error(e->loc,"%s",msg);
    else if (o->warn_pedantic)fe_warn(e->loc,"%s",msg);
  }
  return true;
}
typedef struct {
  Expr *converted;
  CaseWord bits;
  CaseNumber from, to;
} CaseEndpoint;
static CaseEndpoint case_endpoint(Parser *p,Expr *e,Type *ct) {
  Expr *converted = p_convert(e,ct);
  CaseWord source = case_bits(p,e), bits = case_bits(p,converted);
  return (CaseEndpoint){
    converted, bits, case_number(source,e->type), case_number(bits,ct)
  };
}
static void case_conversion(Parser *p,SrcLoc loc,Expr *e,Type *ct,CaseEndpoint v,bool range) {
  if (case_same(v.from,v.to)) return;
  const FeOptions *o = p->options;
  char from[41], to[41], typename[40], sourcename[40];
  if (range&&o&&!p->extension_expression&&(o->pedantic_errors||o->warn_pedantic)) {
    const char *fmt =
        "conversion of '%s' to '%s' in range expression changes value to '%s' [-Wpedantic]";
    if (o->pedantic_errors)fe_semantic_error(loc,fmt,case_decimal(v.from,from),case_type_name(ct,typename,sizeof typename),case_decimal(v.to,to));
    else fe_warn(loc,fmt,case_decimal(v.from,from),case_type_name(ct,typename,sizeof typename),case_decimal(v.to,to));
  } else if ((!o||!o->no_warn_overflow) &&
            (case_bound(v.from,ct->bits,ct->uns&&e->type->uns)!=0) &&
            (ct->uns||!e->type->uns||case_bound(v.from,ct->bits,true)!=0||
             (o&&(o->warn_pedantic||o->pedantic_errors)))) {
    /* Negative values fitting the signed counterpart (e.g. case -1 for
       unsigned int) are not ordinary -Woverflow diagnostics. */
    fe_warn(loc,"%sconversion from '%s' to '%s' changes value from '%s' to '%s' [-Woverflow]",
            ct->uns?(e->type->uns?"":"unsigned "):"overflow in ",
            case_type_name(e->type,sourcename,sizeof sourcename),case_type_name(ct,typename,sizeof typename),
            case_decimal(v.from,from),case_decimal(v.to,to));
  }
}
static void case_extension(Parser *p,SrcLoc at) {
  const FeOptions *o = p->options;
  if (!o||p->extension_expression||o->warn_c23_c2y<0)return;
  const char *msg =
      "ISO C does not support range expressions in switch statements before C2Y";
  if (o->pedantic_errors)fe_semantic_error(at,"%s [-Wpedantic]",msg);
  else if (o->warn_pedantic||o->warn_c23_c2y>0)
  fe_warn(at,"%s [%s]",msg,o->warn_pedantic?"-Wpedantic":"-Wc23-c2y-compat");
}
static void case_domain(Parser *p,Switch *sw,SrcLoc at,CaseNumber low,CaseNumber high) {
  if (!sw->domain_bits||(p->options&&p->options->no_warn_switch_range))return;
  int a = case_bound(low,sw->domain_bits,sw->domain_uns), b = case_bound(high,sw->domain_bits,sw->domain_uns);
  if (b<0)fe_warn(at,"case label value is less than minimum value for type [-Wswitch-outside-range]");
  else if (a>0)fe_warn(at,"case label value exceeds maximum value for type [-Wswitch-outside-range]");
  else {
    if (a<0)fe_warn(at,"lower value in case label range less than minimum value for type [-Wswitch-outside-range]");
    if (b>0)fe_warn(at,"upper value in case label range exceeds maximum value for type [-Wswitch-outside-range]");
  }
}
static Stmt *parse_stmt(Parser *p,Label *direct,bool follows_label);
/* The identifier after standard attributes can be a typedef in the ordinary
   namespace and still name a label. In contrast, 'enum :' is a type specifier. */
static bool typedef_label_start(Parser *p) {
  Tok t = p_peek(p);
  if (t.kind!=T_IDENT||p->pos+1>=p->len||!fe_eq(p->toks[p->pos+1],":"))return false;
  Var *v = p_lookup(p,t.text);
  return v && v->kind == V_TYPEDEF;
}
/* These two positions are accepted as pre-C23 extensions. Diagnose
   them without disrupting label binding, switch edges or declaration scope. */
static void free_label_diagnostic(Parser *p,SrcLoc at,const char *message) {
  const FeOptions *o = p->options;
  if (!o||o->quiet||p->extension_expression)return;
  bool pedantic = !o->c23 && (o->warn_pedantic || o->pedantic_errors);
  bool implicit = o->warn_c11_c23 > 0 || (o->warn_c11_c23 == 0 && pedantic);
  if (o->warn_free_labels<0||(!o->warn_free_labels&&!implicit))return;
  if (o->free_label_severity>0||
     (!o->free_label_severity&&(o->werror||(!o->c23&&o->pedantic_errors))))
  fe_semantic_error(at,"%s [-Wfree-labels]",message);
  else fe_group_warn(at,-1,"%s [-Wfree-labels]",message);
}
static void labeled_declaration_diagnostic(Parser *p) {
  Tok t = p_peek(p);
  /* The declaration itself applies the GNU suppression after this point. */
  if (!fe_eq(t,"__extension__"))
  free_label_diagnostic(p,t.loc,
      "a label can only be part of a statement and a declaration is not a statement");
}
static Stmt *after_label(Parser *p,Label *name,SrcLoc loc) {
  if (name&&(fe_eq(p_peek(p),"__attribute__")||fe_eq(p_peek(p),"__attribute"))) {
    bool nonempty = false;
    FeAttrs *a = p_gnu_label_attrs(p,&nonempty);
    fe_attr_validate(p,a,ATTR_LABEL);
    fe_attr_merge(&name->attrs,a);
    if (nonempty&&(!p->options||!p->options->no_attributes)&&
       !fe_has_brackets(p)&&!fe_eq(p_peek(p),"__extension__")&&
       (is_assert(p)||(p_is_type(p)&&!typedef_label_start(p))))
    fe_warn(loc,"GNU-style attribute between label and declaration appertains to the label [-Wattributes]");
  }
  if (fe_eq(p_peek(p),"}")) {
    free_label_diagnostic(p,loc,"label at end of compound statement");
    return statement(S_EMPTY,p_peek(p).loc);
  }
  return parse_stmt(p,name,true);
}
static bool bracket_attributes(Parser *p) {
  bool found = false;
  while (fe_eq(p_peek(p),"[") && p->pos+1<p->len && fe_eq(p->toks[p->pos+1],"[")) {
    Tok t = p_next(p);
    p_next(p);
    found = true;
    unsigned depth = 0;
    for (;;) {
      Tok a = p_next(p);
      if (a.kind==T_EOF) fe_error(t.loc,"unterminated attribute specifier");
      if (fe_eq(a,"]") && !depth && p_accept(p,"]")) break;
      if (fe_eq(a,"(") || fe_eq(a,"[") || fe_eq(a,"{")) depth++;
      else if (fe_eq(a,")") || fe_eq(a,"]") || fe_eq(a,"}")) {
        if (!depth) fe_error(a.loc,"unmatched delimiter in attribute");
        depth--;
      }
    }
  }
  return found;
}
/* Stop the literal parser immediately after the final adjacent string, so
 * the parentheses containing an asm operand are not parsed as a call. */
static const char *asm_string(Parser *p) {
  Tok tok = p_peek(p);
  size_t start = p->pos, end = start, len = p->len;
  while (end<len && p->toks[end].kind==T_STRING) {
    if (p->toks[end].text[0]!='"') fe_error(p->toks[end].loc,"asm requires ordinary string literals");
    ++end;
  }
  if (end==start) fe_error(tok.loc,"asm requires a string literal");
  p->len = end;
  Expr *e = p_assignment(p);
  p->len = len;
  if (e->kind!=X_STRING || !e->len || e->len!=strlen(e->str_bytes)+1)
  fe_error(tok.loc,"invalid assembler string");
  return e->str_bytes;
}
static bool asm_colon(Parser *p,unsigned *pending) {
  if (*pending) {
    --*pending;
    return true;
  }
  if (p_accept(p,"::")) {
    *pending = 1;
    return true;
  }
  return p_accept(p,":");
}
static bool asm_section_end(Parser *p,unsigned pending) {
  return pending || fe_eq(p_peek(p),":") || fe_eq(p_peek(p),"::") || fe_eq(p_peek(p),")");
}
static bool asm_lv(Expr *e) {
  return e->kind == X_VAR || e->kind == X_DEREF || e->kind == X_INDEX
      || e->kind == X_FIELD || e->kind == X_INIT_LIST;
}
static FeAsmArg *asm_args(Parser *p,Strs *names,bool output,SrcLoc statement_loc) {
  FeAsmArg *head = NULL, **tail = &head;
  do {
    Tok t = p_peek(p);
    FeAsmArg *arg = fe_ast_alloc(sizeof(*arg));
    *tail = arg;
    tail = &arg->next;
    if (p_accept(p,"[")) {
      Tok name = ident(p);
      p_expect(p,"]");
      for (size_t i=0;i<names->len;i++) if (!strcmp(names->data[i],name.text)) fe_error(name.loc,"duplicate asm operand name '%s'",name.text);
      fe_strpush(names,name.text);
      arg->name = name.text;
    }
    arg->constraint = asm_string(p);
    const char *con = arg->constraint;
    bool output_spelling = con[0] == '=' || con[0] == '+' ||
    (con[0] == '&' && (con[1] == '=' || con[1] == '+'));
    if (!con[0] || output != output_spelling)
    fe_error(t.loc,"invalid %s asm constraint '%s'",output?"output":"input",arg->constraint);
    p_expect(p,"(");
    arg->expr = p_expr(p);
    p_expect(p,")");
    if (arg->expr->type->kind==TY_POSIT||fe_posit_signature(arg->expr->type))
    fe_error(t.loc,"posit inline assembly operands require an explicit bit representation");
    if (arg->expr->type->address_space)
    fe_error(t.loc,"inline assembly operands in x86 named address spaces are unsupported; use an explicit value temporary");
    if (p_nested_designator(arg->expr)) p_require_complete_value(arg->expr);
    if (output && (!asm_lv(arg->expr) || arg->expr->type->is_const))
    fe_error(t.loc,"asm output must be a modifiable lvalue");
    if (output)fe_asm_check_flag_output(statement_loc,arg->constraint,arg->expr->type);
    if (arg->expr->kind==X_VAR && arg->expr->var->kind==V_GLOBAL_RSP &&
       strcmp(arg->constraint,output?"+r":"r"))
    fe_error(t.loc,"reserved stack register accepts only r input or +r balanced asm constraint");
  } while (p_accept(p,","));
  return head;
}
static Stmt *asm_statement(Parser *p) {
  Tok start = p_next(p);
  Stmt *s = statement(S_ASM,start.loc);
  FeAsm *a = fe_ast_alloc(sizeof(*a));
  s->assembly = a;
  bool is_goto = false;
  while (true) {
    if (p_accept(p,"volatile") || p_accept(p,"__volatile__") || p_accept(p,"__volatile")) a->is_volatile =
        true;
    else if (p_accept(p,"inline") || p_accept(p,"__inline__") || p_accept(p,"__inline")) {}
    else if (p_accept(p,"goto")) is_goto = true;
    else break;
  }
  p_expect(p,"(");
  a->text = asm_string(p);
  unsigned pending = 0;
  Strs names = {0};
  for (unsigned n=0;asm_colon(p,&pending);++n) {
    if (n>3 || (n==3 && !is_goto)) fe_error(start.loc,"too many asm operand sections");
    a->extended = true;
    if (asm_section_end(p,pending)) continue;
    if (n==0) a->outputs = asm_args(p,&names,true,start.loc);
    else if (n==1) a->inputs = asm_args(p,&names,false,start.loc);
    else if (n==2) do {
      fe_strpush(&a->clobbers,asm_string(p));
    } while (p_accept(p,","));
    else do {
      Tok n = ident(p);
      fe_strpush(&a->label_spellings,n.text);
      fe_strpush(&a->labels,jump_label(p,n,start.loc));
    } while (p_accept(p,","));
  }
  if (is_goto && !a->labels.len) fe_error(start.loc,"asm goto requires labels");
  if (!a->outputs || is_goto) a->is_volatile = true;
  /* Select the actual target dialect before any cross-fragment symbol,
     CFG, or relocation analysis. Basic asm is not a GNU template. */
  if (a->extended) a->text = fe_asm_att_template(start.loc,a->text);
  p_expect(p,")");
  p_expect(p,";");
  return s;
}
enum { FALLTHROUGH_NONE, FALLTHROUGH_CASE, FALLTHROUGH_OTHER };
/* Empty statements and labels alone do not execute code. A case or default
   in a following compound statement can still be the next statement. */
static int fallthrough_entry(const Stmt *s) {
  for (;s;s=s->next) {
    if (s->kind==S_CASE||s->kind==S_DEFAULT)return FALLTHROUGH_CASE;
    if (s->kind==S_EMPTY&&!s->explicit_fallthrough)continue;
    if (s->kind==S_BLOCK||s->kind==S_LABEL) {
      int body = fallthrough_entry(s->body);
      if (body!=FALLTHROUGH_NONE)return body;
      continue;
    }
    return FALLTHROUGH_OTHER;
  }
  return FALLTHROUGH_NONE;
}
static void check_fallthrough(Stmt *s,int after) {
  for (;s;s=s->next) {
    int next = fallthrough_entry(s->next);
    if (next==FALLTHROUGH_NONE)next = after;
    if (s->explicit_fallthrough&&next!=FALLTHROUGH_CASE)
    fe_semantic_error(s->loc,"attribute 'fallthrough' not preceding a case label or default label");
    switch (s->kind) {
      case S_BLOCK : case S_CASE : case S_DEFAULT : case S_LABEL :
      check_fallthrough(s->body,next);
      break;
      case S_IF :
      check_fallthrough(s->body,next);
      check_fallthrough(s->other,next);
      break;
      case S_FOR : case S_WHILE : case S_DO :
      /* A loop can only fall through to a label in the same iteration. */
      check_fallthrough(s->body,FALLTHROUGH_NONE);
      break;
      default : break; /* Nested switches validate their own attributes. */
    }
  }
}
Stmt *p_stmt(Parser *p) {
  size_t first = p->pos;
  Stmt *s = parse_stmt(p,NULL,false);
  if (p->options&&p->options->parse_observe)
  p->options->parse_observe(p->options->parse_observe_ctx,FE_PARSE_STMT,first,p->pos,s);
  return s;
}
/* musttail has statement semantics, not an ignorable declaration hint.
 * Recognize the standalone GNU spelling and its C23 vendor equivalent.
 * Other placements, attribute lists and arguments fail closed. */
static bool accept_musttail(Parser *p) {
  size_t mark = p->pos;
  bool gnu = p_accept(p,"__attribute__") || p_accept(p,"__attribute");
  if (gnu) {
    if (!p_accept(p,"(")||!p_accept(p,"("))goto miss;
  } else if (!p_accept(p,"[")||!p_accept(p,"[")||
           !(p_accept(p,"gnu")||p_accept(p,"__gnu__")||p_accept(p,"clang"))||!p_accept(p,"::"))goto miss;
  if (!p_accept(p,"musttail")&&!p_accept(p,"__musttail__"))goto miss;
  if (!p_accept(p,gnu?")":"]")||!p_accept(p,gnu?")":"]"))
  fe_error(p_peek(p).loc,"musttail does not take arguments or share an attribute list");
  return true;
  miss : p->pos = mark;
  return false;
}
static bool musttail_word(Type *t) {
  return t->kind == TY_PTR || (t->kind == TY_INT && t->bits <= 64);
}
static void check_musttail(Parser *p,Expr *e,SrcLoc at) {
  if (e->kind!=X_CALL)fe_error(at,"musttail requires returning a call without conversion");
  Type *ft = e->a->type;
  if (ft->kind==TY_PTR)ft = ft->base;
  Type *here = fe_var_definition_type(p->function);
  if (ft->kind!=TY_FN||!ft->prototype||!here->prototype||ft->vararg||here->vararg||
     ft->ms_abi||here->ms_abi||!fe_types_compatible(here,ft,true))
  fe_error(at,"musttail requires matching nonvariadic SysV prototypes");
  if (here->base->kind!=TY_VOID&&!musttail_word(here->base))
  fe_error(at,"musttail requires a scalar integer, pointer or void result");
  unsigned n = 0;
  for (Var *v=ft->params;v;v=v->next)
  if (++n>6||!musttail_word(v->type))
  fe_error(at,"musttail supports up to six integer or pointer arguments");
  if (fe_var_lexical_owner(p->function))fe_error(at,"musttail cannot transfer a nested frame");
  fe_var_rare_ensure(p->function)->has_musttail = true;
}
static Stmt *parse_stmt(Parser *p,Label *direct,bool follows_label) {
  Tok t = p_peek(p);
  Context *c = p->scope->ctx;
  size_t first = p->pos;
  /* Rewind only for declarations so the type parser can apply attributes
   * such as gnu::aligned instead of discarding them as statement hints. */
  bool mandatory = accept_musttail(p);
  if (mandatory) {
    t = p_peek(p);
    if (!fe_eq(t,"return"))fe_error(t.loc,"musttail must precede return");
    if (!p->options||!p->options->native_musttail)
    fe_error(t.loc,"musttail requires the native x86-64 SysV C target without unwind instrumentation");
  }
  size_t attrs = p->pos;
  FeAttrs *label_attrs = NULL;
  if (bracket_attributes(p)) {
    if (p_is_type(p)&&!typedef_label_start(p)) {
      if (follows_label)labeled_declaration_diagnostic(p);
      p->pos = attrs;
      return declaration(p,false);
    }
    p->pos = attrs;
    label_attrs = p_statement_attrs(p);
    t = p_peek(p);
    bool label = p->pos+1 < p->len && t.kind == T_IDENT && fe_eq(p->toks[p->pos+1],":");
    fe_attr_validate(p,label_attrs,(label||fe_eq(t,"case")||fe_eq(t,"default"))?
                     ATTR_LABEL:fe_eq(t,";")?ATTR_NULL_STATEMENT:ATTR_STATEMENT);
  }
  if (fe_eq(t,"__asm__") || fe_eq(t,"__asm") || (fe_bare_asm(p->options) && fe_eq(t,"asm"))) return asm_statement(p);
  if (fe_eq(t,"{")) return block(p,true);
  if (fe_eq(t,"__label__"))fe_error(t.loc,"local label declarations must precede all block declarations and statements");
  Stmt *s = statement(S_EMPTY,t.loc);
  if (p_accept(p,";")) {
    if (label_attrs&&label_attrs->diag&&label_attrs->diag->fallthrough_at.path) {
      SrcLoc at = label_attrs->diag->fallthrough_at;
      if (!c->sw||c->stmt_expr!=c->sw->expr)fe_semantic_error(at,"invalid use of attribute 'fallthrough'");
      else {
        s->loc = at;
        s->explicit_fallthrough = true;
        c->sw->has_fallthrough = true;
      }
    }
    return s;
  }
  if (p_accept(p,"return")) {
    s->kind = S_RETURN;
    s->musttail = mandatory;
    if (p_accept(p,";")) {
      if (mandatory)fe_error(t.loc,"musttail requires returning a call");
      if (p->function->type->base->kind!=TY_VOID) fe_error(t.loc,"non-void function must return a value");
    } else {
      Expr *e = p_expr(p);
      Type *ret = p->function->type->base;
      if (mandatory)check_musttail(p,e,t.loc);
      if (ret->kind==TY_VOID && e->type->kind!=TY_VOID) fe_error(t.loc,"value returned from void function");
      s->expr = mandatory || ret->kind == TY_VOID ? e : p_assign_value(p,e,ret);
      p_expect(p,";");
    }
    return s;
  }
  if (p_accept(p,"if")) {
    bool scoped = control_blocks(p);
    if (scoped)p_enter(p);
    Stmt *ini = NULL;
    s->kind = S_IF;
    s->expr = condition(selection_test(p,&scoped,&ini));
    s->body = control_body(p);
    if (p_accept(p,"else")) s->other = control_body(p);
    if (scoped)p_leave(p);
    return with_selection_declaration(ini,s);
  }
  if (p_accept(p,"while")) {
    bool scoped = control_blocks(p);
    if (scoped)p_enter(p);
    s->kind = S_WHILE;
    s->expr = condition(paren_expr(p));
    s->body = named_body(p,s,direct);
    if (scoped)p_leave(p);
    return s;
  }
  if (p_accept(p,"do")) {
    bool scoped = control_blocks(p);
    if (scoped)p_enter(p);
    s->kind = S_DO;
    s->body = named_body(p,s,direct);
    size_t tail = p->pos;
    p_expect(p,"while");
    if (p->options&&p->options->parse_observe)
    p->options->parse_observe(p->options->parse_observe_ctx,FE_PARSE_DO_TAIL,tail,p->pos,s);
    s->expr = condition(paren_expr(p));
    p_expect(p,";");
    if (scoped)p_leave(p);
    return s;
  }
  if (p_accept(p,"for")) {
    p_expect(p,"(");
    /* Preserve legacy GNU declaration initializers as an extension. */
    bool scoped = control_blocks(p) || p_is_type(p);
    if (scoped)p_enter(p);
    s->kind = S_FOR;
    s->lexical_scope = scoped;
    if (p_is_type(p)) {
      s->initial = declaration(p,false);
      check_for_init_declarations(p,t.loc);
    }
    else if (!p_accept(p,";")) {
      Stmt *init = statement(S_EXPR,p_peek(p).loc);
      init->expr = p_expr(p);
      p_require_complete_value(init->expr);
      s->initial = init;
      p_expect(p,";");
    }
    if (!p_accept(p,";")) {
      s->expr = condition(p_expr(p));
      p_expect(p,";");
    }
    if (!p_accept(p,")")) {
      s->step = p_expr(p);
      p_require_complete_value(s->step);
      p_expect(p,")");
    }
    s->body = named_body(p,s,direct);
    if (scoped)p_leave(p);
    return s;
  }
  if (p_accept(p,"switch")) {
    bool scoped = control_blocks(p);
    if (scoped)p_enter(p);
    Stmt *ini = NULL;
    s->kind = S_SWITCH;
    s->expr = selection_test(p,&scoped,&ini);
    Type *input = s->expr->type;
    if (!fe_is_integer(input)||input->incomplete||!input->bits) {
      fe_semantic_error(s->expr->loc,"switch quantity not an integer of complete type");
      input = fe_integer(32,false,3);
    }
    Type *ct = input->kind == TY_ENUM && input->base ? input->base : input;
    unsigned domain = input->bits;
    if (s->expr->kind==X_FIELD&&s->expr->field->bit_width)domain =
        s->expr->field->bit_width;
    if (ct->kind==TY_BOOL||(ct->rank&&ct->rank<=3&&domain<32))ct = fe_integer(32,false,3);
    s->expr = p_convert(s->expr,ct);
    Switch sw = {
      .control = ct, .domain_bits = domain < ct->bits ? domain : 0,
      .domain_uns = input->uns, .outer = c->sw, .origin = p->scope->vm,
      .expr = c->stmt_expr
    };
    c->sw = &sw;
    s->body = named_body(p,s,direct);
    c->sw = sw.outer;
    if (sw.has_fallthrough)check_fallthrough(s->body,FALLTHROUGH_NONE);
    if (scoped)p_leave(p);
    return with_selection_declaration(ini,s);
  }
  if (p_accept(p,"case")) {
    if (!c->sw) fe_error(t.loc,"case outside switch");
    if (!can_jump(c->sw->origin,p->scope->vm)) fe_error(t.loc,"case enters variably modified scope or cleanup declaration");
    s->kind = S_CASE;
    Type *ct = c->sw->control;
    Expr *e = p_assignment(p);
    bool range = p_accept(p,"...");
    Expr *end = range ? p_assignment(p) : e;
    if (range)case_extension(p,t.loc);
    bool low_valid = case_constant(p,e), high_valid = !range || case_constant(p,end);
    if (!low_valid||!high_valid) {
      fe_semantic_error(t.loc,range?"case range endpoint is not an integer constant":"case label does not reduce to an integer constant");
      s->case_empty = true; /* recover the labeled statement, not an invented case key */
    } else {
      CaseEndpoint low = case_endpoint(p,e,ct), high = range ? case_endpoint(p,end,ct) : low;
      s->expr = low.converted;
      s->step = range ? high.converted : NULL;
      case_conversion(p,t.loc,e,ct,low,range);
      if (range&&(!case_same(low.from,high.from)||!fe_builtin_types_compatible(e->type,end->type)))
      case_conversion(p,t.loc,end,ct,high,true);
      CaseWord lo = case_order(low.bits,ct), hi = case_order(high.bits,ct);
      if (hi<lo) {
        fe_warn(t.loc,"empty range specified");
        s->case_empty = true;
      } else {
        Switch *sw = c->sw;
        unsigned at = 0, count = sw->ncases;
        while (at<count) {
          unsigned mid = at+(count-at) / 2;
          if (sw->cases[mid].low<lo)at = mid+1;
          else count = mid;
        }
        bool overlap = (at > 0 && sw->cases[at-1].high >= lo) ||
        (at < sw->ncases && sw->cases[at].low <= hi);
        if (overlap)fe_semantic_error(t.loc,lo==hi?"duplicate case value":"duplicate (or overlapping) case value");
        else {
          if (sw->ncases==sw->casecap) {
            unsigned cap = sw->casecap ? sw->casecap*2 : 16;
            Case *grown = parse_alloc(c,cap*sizeof(*grown));
            if (sw->ncases)memcpy(grown,sw->cases,sw->ncases*sizeof(*grown));
            sw->cases = grown;
            sw->casecap = cap;
          }
          memmove(&sw->cases[at+1],&sw->cases[at],(sw->ncases-at)*sizeof(*sw->cases));
          sw->cases[at] = (Case){lo, hi};
          sw->ncases++;
          case_domain(p,sw,t.loc,low.to,high.to);
        }
      }
    }
    p_expect(p,":");
    if (p->options&&p->options->parse_observe)
    p->options->parse_observe(p->options->parse_observe_ctx,FE_PARSE_CASE,first,p->pos,s);
    s->body = after_label(p,NULL,t.loc);
    return s;
  }
  if (p_accept(p,"default")) {
    if (!c->sw || c->sw->has_default) fe_error(t.loc,"unexpected default label");
    if (!can_jump(c->sw->origin,p->scope->vm)) fe_error(t.loc,"default enters variably modified scope or cleanup declaration");
    c->sw->has_default = true;
    s->kind = S_DEFAULT;
    p_expect(p,":");
    if (p->options&&p->options->parse_observe)
    p->options->parse_observe(p->options->parse_observe_ctx,FE_PARSE_CASE,first,p->pos,s);
    s->body = after_label(p,NULL,t.loc);
    return s;
  }
  if (p_accept(p,"goto")) {
    if (p_accept(p,"*")) {
      if (!p->options) fe_error(t.loc,"indirect goto requires GNU mode");
      p_pedantic(p,t.loc,"ISO C forbids 'goto *expr;'");
      s->kind = S_GOTO;
      s->expr = p_value(p_expr(p));
      if (s->expr->type->kind!=TY_PTR) fe_error(t.loc,"computed goto requires a pointer");
      Jump *j = parse_alloc(c,sizeof(*j));
      *j = (Jump){
        .origin = p->scope->vm, .expr = c->stmt_expr, .loc = t.loc,
        .next = c->indirect
      };
      c->indirect = j;
      p_expect(p,";");
      return s;
    }
    Tok n = ident(p);
    s->kind = S_GOTO;
    s->label = jump_label(p,n,t.loc);
    p_expect(p,";");
    return s;
  }
  if (p_accept(p,"break") || p_accept(p,"continue")) {
    s->kind = fe_eq(t,"break") ? S_BREAK : S_CONTINUE;
    if (p_peek(p).kind==T_IDENT) {
      Tok n = p_next(p);
      if (!p->options||!p->options->c2y)
      fe_semantic_error(n.loc,"ISO C does not support '%s' statement with an identifier operand before C2Y",t.text);
      else {
        Label *l = find_label(p,n);
        NamedControl *f = c->named;
        while (f&&f->label!=l)f = f->outer;
        if (!f)
        fe_semantic_error(n.loc,s->kind==S_BREAK?
            "'break' label does not name an enclosing loop or 'switch'":
            "'continue' label does not name an enclosing loop");
        else if (s->kind==S_CONTINUE&&f->target->kind==S_SWITCH)
        fe_semantic_error(n.loc,"label of 'continue' refers to a switch statement");
        else {
          l->named_used = true;
          f->target->has_named_control = true;
          s->named_target = f->target;
        }
      }
    } else if (!c->loop_depth&&(s->kind==S_CONTINUE||!c->sw))
    fe_error(t.loc,"'%s' outside its enclosing construct",t.text);
    p_expect(p,";");
    return s;
  }
  /* "enum : T { ... }" starts an anonymous fixed-underlying declaration,
     not a label. A typedef name can still be a label in its own namespace. */
  if (t.kind==T_IDENT && p->pos+1<p->len && fe_eq(p->toks[p->pos+1],":") && !fe_eq(t,"enum")) {
    p_next(p);
    p_next(p);
    Label *l = label(p,t);
    if (l->defined) fe_error(t.loc,"duplicate label '%s'",t.text);
    l->defined = true;
    l->target = p->scope->vm;
    l->expr = c->stmt_expr;
    l->definition = s;
    fe_attr_merge(&l->attrs,label_attrs);
    s->kind = S_LABEL;
    s->label = l->key;
    if (p->options&&p->options->parse_observe)
    p->options->parse_observe(p->options->parse_observe_ctx,FE_PARSE_LABEL,first,p->pos,s);
    s->body = after_label(p,l,t.loc);
    return s;
  }
  if (is_assert(p) || p_is_type(p)) {
    if (follows_label)labeled_declaration_diagnostic(p);
    return declaration(p,false);
  }
  s->kind = S_EXPR;
  s->expr = p_expr(p);
  p_require_complete_value(s->expr);
  p_expect(p,";");
  return s;
}
