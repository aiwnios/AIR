/* GNU declaration/type queries. Not all GCC attributes have an AIR metadata
 * representation; recognize only the ones inspected here, and diagnose the
 * rest instead of producing an unconditional false (or claiming support). */
typedef enum {
    HA_REPRODUCIBLE, HA_UNSEQUENCED, HA_NOINLINE, HA_NOIPA, HA_ALWAYS_INLINE,
    HA_RETURNS_TWICE, HA_PACKED, HA_USED, HA_RETAIN, HA_WEAK, HA_HOT, HA_COLD, HA_SECTION, HA_ALIAS, HA_VISIBILITY
} HasAttr;

static int query_attr_name(Tok t) {
    static const char *names[] = {
        "reproducible", "unsequenced", "noinline", "noipa", "always_inline",
        "returns_twice", "packed", "used", "retain", "weak", "hot", "cold", "section", "alias", "visibility"
    };
    const char *p=t.text;size_t len=strlen(p);
    if(len>4&&p[0]=='_'&&p[1]=='_'&&p[len-2]=='_'&&p[len-1]=='_'){
        p+=2;len-=4;
    }
    for(unsigned n=0;n<sizeof names/sizeof *names;n++)
        if(strlen(names[n])==len&&!strncmp(names[n],p,len))return (int)n;
    return -1;
}

static const FeAttrs *query_decl_attributes(const Expr *e){
    for(;e;){
        if(e->kind==X_VAR)return fe_var_attrs(e->var);
        if(e->kind==X_FIELD)return e->field->attrs;
        if(e->kind==X_DEREF&&e->a->kind==X_ADDR)e=e->a->a;
        else if(e->kind==X_CAST&&fe_types_compatible(e->type,e->a->type,true))e=e->a;
        else break;
    }
    return NULL;
}
static bool query_attributes(const FeAttrs *a,HasAttr kind,const char *arg) {
    if(!a)return false;
    const char *str=NULL;
    switch(kind){
    case HA_NOINLINE:return a->noinline||a->noipa;
    case HA_NOIPA:return a->noipa;
    case HA_ALWAYS_INLINE:return a->always_inline;
    case HA_RETURNS_TWICE:return a->returns_twice;
    case HA_PACKED:return a->packed;
    case HA_USED:return a->used;
    case HA_RETAIN:return a->retain;
    case HA_WEAK:return a->weak;
    case HA_HOT:return a->heat==FE_HEAT_HOT;
    case HA_COLD:return a->heat==FE_HEAT_COLD;
    case HA_SECTION:str=a->section;break;
    case HA_ALIAS:str=a->alias;break;
    case HA_VISIBILITY:{
        static const char *const names[]={NULL,"default","hidden","internal","protected"};
        str=names[a->visibility];break;
    }
    default:return false;
    }
    return str&&(!arg||!strcmp(str,arg));
}

static Expr *has_attribute_builtin(Parser *p,Tok op) {
    p_expect(p,"(");
    bool old=p->no_emit_static_compound;p->no_emit_static_compound=true;
    Type *type;Expr *operand=NULL;
    if(p_is_type(p))type=p_typename(p);
    else {operand=p_assignment(p);type=operand->type;}
    p->no_emit_static_compound=old;
    p_expect(p,",");
    Tok attr=p_next(p);
    if(attr.kind!=T_IDENT)fe_error(attr.loc,"expected identifier for attribute query");
    int kind=query_attr_name(attr);
    if(kind<0)fe_error(attr.loc,"unknown or unsupported attribute '%s' in __builtin_has_attribute",attr.text);
    const char *arg=NULL;
    if(p_accept(p,"(")&&!p_accept(p,")")){
        if(kind<HA_SECTION)
            fe_error(attr.loc,"wrong number of arguments specified for '%s' attribute; expected 0",attr.text);
        Expr *value=p_assignment(p);
        if(value->kind!=X_STRING||value->type->base->kind!=TY_INT||
           value->type->base->bits!=8||strlen(value->str_bytes)+1!=value->len)
            fe_error(attr.loc,"'%s' attribute query requires an ordinary string literal",attr.text);
        arg=value->str_bytes;p_expect(p,")");
    }
    p_expect(p,")");

    bool match;
    if(kind==HA_REPRODUCIBLE||kind==HA_UNSEQUENCED)
        match=type->kind==TY_FN&&(type->fn_effects&
              (kind==HA_REPRODUCIBLE?FE_FN_REPRODUCIBLE:FE_FN_UNSEQUENCED));
    else match=query_attributes(query_decl_attributes(operand),(HasAttr)kind,arg)||
               query_attributes(fe_tag_attrs(type),(HasAttr)kind,arg);
    return integer(op.loc,fe_basic(TY_BOOL,8),match);
}
