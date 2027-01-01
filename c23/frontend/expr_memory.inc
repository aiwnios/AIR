#include "memory_builtin.h"
static Expr *memory_builtin(Parser *p,Tok token,const char *suffix){
    int name=memory_name_suffix(suffix);
    if(name<0)return NULL;
    MemBuiltin op=(MemBuiltin)name;
    const MemBuiltinSpec *spec=memory_builtin_spec(op);
    if(!spec->counted){
        p_expect(p,"(");Expr *arg=p_assignment(p);p_expect(p,")");
        Type *ch=fe_char(p->options&&p->options->plain_char_unsigned);ch->is_const=true;
        Expr *source=assign_in(p,arg,fe_ptr(ch));
        if(arg->kind==X_STRING){
            const char *end=memchr(arg->str_bytes,0,arg->len);
            if(end)return integer(token.loc,usize(),(uint64_t)(end-arg->str_bytes));
        }
        Expr *e=mk(X_MEM_BUILTIN,usize(),token.loc,source,NULL);
        e->integer=BM_STRLEN;return e;
    }
    bool search=spec->result==MEM_RET_MATCH;
    Type *v=fe_basic(TY_VOID,0),*dst=fe_ptr(v);
    Type *c=fe_basic(TY_VOID,0);c->is_const=true;
    Type *src=fe_ptr(c);
    p_expect(p,"(");Expr *arg=p_assignment(p);
    Expr *a=assign_in(p,arg,spec->effect==MEM_READ_ONLY?src:dst);
    p_expect(p,",");Expr *b=assign_in(p,p_assignment(p),spec->byte_arg?sint():src);
    p_expect(p,",");Expr *n=assign_in(p,p_assignment(p),usize());p_expect(p,")");
    /* Direct byte literals cannot change. Do not elide evaluation of
       an argument with effects, or scan past the literal's storage. */
    if(search&&arg->kind==X_STRING&&arg->type->kind==TY_ARRAY&&
       arg->type->base->size==1&&p_is_ice(b)&&p_is_ice(n)){
        uint64_t count=p_const(NULL,n);
        if(count<=arg->len){
            const char *hit=memchr(arg->str_bytes,(unsigned char)p_const(NULL,b),(size_t)count);
            if(!hit)return p_convert(integer(token.loc,sint(),0),dst);
            size_t offset=(size_t)(hit-arg->str_bytes);
            Expr *ptr=decay(arg);
            if(offset)ptr=mk(X_ADD,ptr->type,token.loc,ptr,integer(token.loc,usize(),offset));
            return p_convert(ptr,dst);
        }
    }
    if(spec->inline_only&&!p_is_ice(n))
        fe_error(token.loc,"inline memory builtin requires a constant byte count");
    Expr *e=mk(X_MEM_BUILTIN,spec->result==MEM_RET_ORDER?sint():spec->result==MEM_RET_VOID?v:dst,token.loc,a,b);
    e->c=n;e->integer=(uint64_t)op;return e;
}
