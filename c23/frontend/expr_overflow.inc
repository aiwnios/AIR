static Expr *overflow_builtin(Parser *p,Tok token,const char *suffix){
    CirOverflow op;unsigned rank;bool unsigned_alias;
    if(!overflow_name_suffix(suffix,&op,&rank,&unsigned_alias))return NULL;
    p_expect(p,"(");Expr *a=p_value(p_assignment(p));p_expect(p,",");
    Expr *b=p_value(p_assignment(p));p_expect(p,",");
    Expr *out=p_value(p_assignment(p));p_expect(p,")");
    if(!ptr(out->type))fe_error(out->loc,"overflow builtin requires a result pointer");
    Type *result=out->type->base;
    if(result->address_space)fe_error(out->loc,"overflow result in an x86 named address space is unsupported");
    if(result->kind!=TY_INT||result->is_const||result->is_atomic||!result->bits||result->bits>128)
        fe_error(out->loc,"overflow result must point to a writable non-atomic non-enumeration non-boolean integer");
    if(rank){
        Type *t=fe_integer(rank==3?32:64,unsigned_alias,rank);
        if(!compatible(t,result))fe_error(out->loc,"result pointer does not match the typed overflow builtin");
        a=assign_in(p,a,t);b=assign_in(p,b,t);
    }else{
        if(!fe_is_integer(a->type)||!fe_is_integer(b->type)||a->type->bits>128||b->type->bits>128)
            fe_error(token.loc,"generic overflow operands must have integer types");
    }
    Expr *e=mk(X_OVERFLOW,fe_basic(TY_BOOL,1),token.loc,a,b);
    e->c=out;e->integer=op;return e;
}
