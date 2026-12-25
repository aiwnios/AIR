#include "bit_intrinsics.h"

/* Evaluate constant arguments independently of the native word algorithm.
   GCC does not specify the runtime value of clz/ctz on zero. Counting the
   full width is a consistent result for AIR's own constant folding. */
static uint64_t fold_bits(FeBitOp op,uint64_t v,unsigned width) {
    switch(op){
    case FE_BIT_CLRSB:
        if(v>>(width-1))v^=UINT64_MAX>>(64-width);
        /* For clrsb the MSB itself does not count. */
        --width;
        /* fall through */
    case FE_BIT_CLZ:{unsigned n=width;for(;v;v>>=1)n--;return n;}
    case FE_BIT_CTZ:case FE_BIT_FFS:{
        if(!v)return op==FE_BIT_FFS?0:width;
        unsigned n=op==FE_BIT_FFS;for(;!(v&1);v>>=1)n++;return n;
    }
    case FE_BIT_POPCOUNT:case FE_BIT_PARITY:{
        unsigned n=0;for(;v;v&=v-1)n++;return op==FE_BIT_PARITY?n&1:n;
    }
    case FE_BIT_BSR32:case FE_BIT_BSR64:{
        unsigned n=0;for(;v>>=1;n++){}return n;
    }
    case FE_BIT_BSWAP:{
        uint64_t out=0;for(unsigned i=0;i<width;i+=8){out=(out<<8)|(v&255);v>>=8;}
        return out;
    }
    default:abort();
    }
}
static Expr *bit_intrinsic_op(Parser *p,Tok t,FeBitOp op,unsigned width,unsigned rank) {
    if(op==FE_BIT_FIRST_LEADING_ONE){
        p_expect(p,"(");Expr *a=p_value(p_assignment(p));p_expect(p,")");
        Type *src=a->type,*res=fe_integer(32,true,3);
        if(!fe_is_integer(src)||!src->uns||src->kind==TY_BOOL)
            fe_error(t.loc,"__builtin_stdc_first_leading_one requires an unsigned integer operand");
        if(p_is_ice(a)){
            uint64_t lo,hi;p_const_words(p,a,&lo,&hi);
            if(!lo&&!hi)return integer(t.loc,res,0);
            FoldWord value=((FoldWord)hi<<64)|lo;
            unsigned pos=src->bits;
            for(;value>>=1;--pos){}
            return integer(t.loc,res,pos);
        }
        Expr *e=mk(X_BIT_INTRINSIC,res,t.loc,a,NULL);e->integer=op;return e;
    }
    Type *arg=fe_integer(width,true,rank),*res=op==FE_BIT_BSWAP?arg:op==FE_BIT_BSR64?fe_integer(64,false,5):sint();
    bool signed_arg=op==FE_BIT_FFS||op==FE_BIT_CLRSB||op==FE_BIT_BSR32||op==FE_BIT_BSR64;
    p_expect(p,"(");
    Expr *e=assign_in(p,p_assignment(p),signed_arg?fe_integer(width,false,rank):arg);
    p_expect(p,")");e=p_convert(e,arg);
    if(p_is_ice(e)){
        uint64_t value=p_const(p,e);
        /* GCC likewise leaves literal zero to the actual BSR instruction;
           no portable bit index or required destination value exists. */
        if((op!=FE_BIT_BSR32&&op!=FE_BIT_BSR64)||value)return integer(t.loc,res,fold_bits(op,value,width));
    }
    Expr *eout=mk(X_BIT_INTRINSIC,res,t.loc,e,NULL);eout->integer=op;return eout;
}
static Expr *bit_intrinsic(Parser *p,Tok t,const char *suffix) {
    unsigned width,rank;
    FeBitOp op=fe_bit_intrinsic_suffix(suffix,&width,&rank);
    if(!op)return NULL;
    return bit_intrinsic_op(p,t,op,width,rank);
}
