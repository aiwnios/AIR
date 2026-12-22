typedef double _Complex DC;
typedef long double _Complex XC;
struct wrapped { XC c; int tag; };

DC pair(DC, DC);
DC squeeze(double, double, double, double, double, double, double, DC, double);
XC x87_pair(long double, XC, int, long double, XC);
struct wrapped wrapped_echo(struct wrapped);

#ifdef ABI_CALLEE
DC pair(DC a, DC b) {
    return __builtin_complex(__real__ b, __imag__ a);
}
DC squeeze(double a, double b, double c, double d, double e, double f, double g,
           DC h, double i) {
    return __builtin_complex(a+b+c+d+e+f+g+__real__ h, __imag__ h+i);
}
XC x87_pair(long double a, XC b, int c, long double d, XC e) {
    return __builtin_complex(a-__real__ b + (__real__ e+c), __imag__ b-__imag__ e+d);
}
struct wrapped wrapped_echo(struct wrapped x) {
    ++x.tag;
    return x;
}
#else
int main(void) {
    DC a=__builtin_complex(1.0,2.0), b=__builtin_complex(3.0,4.0);
    if(pair(a,b)!=__builtin_complex(3.0,2.0))return 1;
    if(squeeze(1,2,3,4,5,6,7,b,8)!=__builtin_complex(31.0,12.0))return 2;
    long double tiny=0x1p-60L, fine=1.0L+tiny;
    XC c=__builtin_complex(1.0L,7.0L), d=__builtin_complex(fine,3.0L);
    XC (*fp)(long double,XC,int,long double,XC)=x87_pair;
    for(int i=0;i<32;i++)
        if(fp(1.0L,c,0,tiny,d)!=__builtin_complex(fine,4.0L+tiny))return 3;
    struct wrapped w={d,42};
    w=wrapped_echo(w);
    return w.c!=d||w.tag!=43;
}
#endif
