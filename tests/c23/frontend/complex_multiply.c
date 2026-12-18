/* Each component format uses a separate calling convention. Exercise both
   runtime multiplication and the real-domain specialization. */
#define CHECK(T, f, INF)                                                       \
static int f(void) {                                                           \
    volatile T _Complex a=__builtin_complex((T)3, (T)4);                         \
    volatile T _Complex b=__builtin_complex((T)-5, (T)2);                        \
    if(a*b!=__builtin_complex((T)-23, (T)-14))return 1;                          \
    T inf=INF;                                                                 \
    volatile T _Complex infinities=__builtin_complex(inf,inf);                  \
    /* The naive four multiplies yield (NaN,NaN); recover (Inf,Inf). */         \
    volatile T _Complex one=__builtin_complex((T)1,(T)0);                       \
    T _Complex z=infinities*one;                                                \
    if(__real__ z!=inf||__imag__ z!=inf)return 2;                                \
    volatile T _Complex rinf=__builtin_complex(inf,(T)0);                       \
    volatile T two=2;                                                          \
    z=two*rinf;                                                                \
    if(__real__ z!=inf||__imag__ z!=0)return 3;                                  \
    a=__builtin_complex((T)+0.0,(T)-0.0);                                       \
    z=a*(-two);                                                                \
    if((T)1/__real__ z!=-inf||(T)1/__imag__ z!=inf)return 4;                      \
    volatile T _Complex half=__builtin_complex((T)0.5,(T)-0.25);                \
    a*=half;                                                                  \
    volatile T real=2;                                                         \
    real*=b;                                                                  \
    if(real!=-10)return 5;                                                      \
    return 0;                                                                 \
}
CHECK(float, f32, __builtin_inff())
CHECK(double, f64, __builtin_inf())
CHECK(long double, f80, __builtin_infl())

static int calls;
static double _Complex rhs(void) {
    ++calls;
    return __builtin_complex(2.0,-3.0);
}
int main(void) {
    int r=f32();
    if(r)return r;
    r=f64();
    if(r)return 10+r;
    r=f80();
    if(r)return 20+r;
    float _Complex a[2]={__builtin_complex(3.0f,4.0f),__builtin_complex(5.0f,0.0f)};
    float _Complex *p=a;
    if((*(p++)*=rhs())!=__builtin_complex(18.0f,-1.0f)||calls!=1||p!=a+1)
        return 31;
    if(a[0]!=__builtin_complex(18.0f,-1.0f)||a[1]!=5.0f)
        return 32;
    return 0;
}
