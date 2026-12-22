#include <stdarg.h>
typedef __float128 Q;
typedef _Float16 H;
struct rec {Q x;};
extern struct rec callee9(Q,Q,Q,Q,Q,Q,Q,Q,Q);
Q reverse(Q t){return callee9(t,t,t,t,t,t,t,t,t).x;}
Q variadic(int n,...){va_list v;va_start(v,n);Q sum=0.0Q;for(int i=0;i<n;++i)sum+=va_arg(v,Q);va_end(v);return sum;}
const Q decimal=1.0000000000000000000000000000000002Q;
const Q folded=(1.0Q+0x1p-112Q)-1.0Q;
const unsigned long cint=(unsigned long)(0x1p63Q-0.25Q);
H fromf(float f){return (H)f;} float tof(H h){return (float)h;}
H fromq(Q q){return (H)q;} Q toq(H h){return (Q)h;}
float myfabs(float f){return __builtin_fabsf(f);}
