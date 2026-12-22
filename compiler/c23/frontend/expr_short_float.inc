/* Integer representation conversion; both formats are 2 bytes in memory
   but have different exponent widths, precision and rounding boundaries. */
static FeQuad short_value(uint16_t word,bool bf){
    unsigned p=bf?7:10,em=bf?255:31,bias=em/2;
    unsigned e=(word>>p)&em,f=word&((1u<<p)-1);
    FoldWord bits=(FoldWord)(word>>15)<<127;
    if(e==em)bits|=((FoldWord)32767<<112)|((FoldWord)f<<(112-p));
    else if(e||f){
        int exp=(int)(e?e:1)-(int)bias;
        if(!e){while(!(f&(1u<<p))){f<<=1;--exp;} f&=(1u<<p)-1;}
        bits|=((FoldWord)(exp+16383)<<112)|((FoldWord)f<<(112-p));
    }
    FeQuad q;memcpy(&q,&bits,16);return q;
}
static uint16_t short_bits(FeQuad q,bool bf){
    unsigned p=bf?7:10,em=bf?255:31,bias=em/2;
    FoldWord b;memcpy(&b,&q,16);
    unsigned sign=(unsigned)(b>>127)<<15,e=(unsigned)(b>>112)&32767;
    FoldWord one=(FoldWord)1<<112,frac=b&(one-1);
    if(e==32767)return sign|(em<<p)|(frac?((unsigned)(frac>>(112-p))|(1u<<(p-1))):0);
    if(!e)return sign;
    int exponent=(int)e-16383+(int)bias;
    if(exponent>=(int)em)return sign|(em<<p);
    if(exponent<-(int)p)return sign;
    unsigned shift=112-p+(exponent<=0?1-exponent:0);
    FoldWord significand=one|frac,raw=significand>>shift,halfway=(FoldWord)1<<(shift-1);
    FoldWord rem=significand&((halfway<<1)-1);
    raw+=rem>halfway||(rem==halfway&&(raw&1));
    unsigned base=exponent<=0?0:((unsigned)(exponent-1)<<p);
    return sign|(base+(unsigned)raw);
}
/* Use an odd-jammed exact 113-bit intermediary for integer-to-short: even
   a 128-bit source immediately next to a bfloat midpoint rounds correctly. */
static FeQuad short_from_integer(FoldWord v,bool uns,bool bf){
    bool neg=!uns&&(FoldSigned)v<0;
    FoldWord mag=neg?0-v:v;unsigned n=0;
    for(FoldWord x=mag;x;x>>=1)++n;
    if(n>113){
        unsigned drop=n-113;FoldWord mask=((FoldWord)1<<drop)-1;
        bool lost=(mag&mask)!=0;mag=(mag>>drop)|(FoldWord)lost;mag<<=drop;
    }
    FeQuad q=(FeQuad)mag;if(neg)q=-q;
    return short_value(short_bits(q,bf),bf);
}
static uint16_t short_literal(const char *text,bool bf,SrcLoc at){
    /* Avoid double rounding adversarial decimal inputs: parse to quad
       toward zero, then jam discarded digits into its lowest bit. This
       intermediate has far more than two spare bits for both destinations. */
    fenv_t old;if(feholdexcept(&old))fe_error(at,"cannot save floating-point environment");
    if(fesetround(FE_TOWARDZERO))fe_error(at,"cannot select round-toward-zero");
    FeQuad q=strtof128(text,NULL);
    bool sticky=fetestexcept(FE_INEXACT)!=0;
    if(fesetenv(&old))fe_error(at,"cannot restore floating-point environment");
    if(sticky){FoldWord raw;memcpy(&raw,&q,16);raw|=1;memcpy(&q,&raw,16);}
    return short_bits(q,bf);
}
