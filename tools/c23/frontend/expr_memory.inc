#include "memory_builtin.h"
static Expr *memory_builtin(Parser *p,Tok token){
    int name=memory_name(token.text);
    if(name<0)return NULL;
    MemBuiltin op=(MemBuiltin)name;
    if(op==BM_STRLEN){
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
    bool set=op==BM_SET || op==BM_SET_INLINE,cmp=op==BM_CMP;
    bool force_inline=op==BM_COPY_INLINE || op==BM_SET_INLINE;
    Type *v=fe_basic(TY_VOID,0),*dst=fe_ptr(v);
    Type *c=fe_basic(TY_VOID,0);c->is_const=true;
    Type *src=fe_ptr(c);
    p_expect(p,"(");Expr *a=assign_in(p,p_assignment(p),cmp?src:dst);
    p_expect(p,",");Expr *b=assign_in(p,p_assignment(p),set?sint():src);
    p_expect(p,",");Expr *n=assign_in(p,p_assignment(p),usize());p_expect(p,")");
    if(force_inline&&!p_is_ice(n))
        fe_error(token.loc,"inline memory builtin requires a constant byte count");
    Expr *e=mk(X_MEM_BUILTIN,cmp?sint():force_inline?v:dst,token.loc,a,b);
    e->c=n;e->integer=(uint64_t)op;return e;
}
