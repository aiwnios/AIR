#include "abi.h"
#include <stdarg.h>
W call_body(PARAMS) {
    if (a+b+c+d+e+f != 21 || stack!=7 || gap!=41 || end!=55) return 1;
    if (!aligned(&x,32) || !aligned(&y,64)) return 2;
    for (int i=0;i<4;i++) if (x.v[i]!=(W)(10+i)) return 3;
    for (int i=0;i<8;i++) if (y.v[i]!=(W)(20+i)) return 4;
    x.v[3]=y.v[6]=0; /* caller's copies remain live */
    return 0;
}
W scan(W a,W b,W c,W d,W e,W f,W s,B named,...) {
    va_list ap,cp;
    va_start(ap,named);
    W pad=va_arg(ap,W); va_copy(cp,ap);
    C y=va_arg(ap,C); B x=va_arg(ap,B); D t=va_arg(ap,D);
    double fp=va_arg(ap,double); W tail=va_arg(ap,W);
    C yy=va_arg(cp,C);
    va_end(cp); va_end(ap);
    return a+b+c+d+e+f+s!=28 || named.v[1]!=11 || pad!=37 || y.v[7]!=27 ||
           x.v[3]!=13 || t.v[15]!=115 || fp!=1.25 || tail!=93 || yy.v[4]!=24;
}
D transform(B x,D y,C z) {
    if (!aligned(&y,128)) y.v[0]=10000;
    for (int i=0;i<16;i++) y.v[i]+=x.v[i%4]+z.v[i%8];
    return y;
}
