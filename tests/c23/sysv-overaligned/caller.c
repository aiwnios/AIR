#include "abi.h"
int aligned(const void *p,W n) { return !((W)p & (n-1)); }
int exercise(W n) {
    B x; C y; D t;
#ifdef TEST_DYNAMIC_FRAME
    volatile unsigned char guard[n];
#else
    volatile unsigned char guard[8];
#endif
    for (W i=0;i<n;i++) guard[i]=(unsigned char)(n+i);
    for (int i=0;i<4;i++) x.v[i]=10+i;
    for (int i=0;i<8;i++) y.v[i]=20+i;
    for (int i=0;i<16;i++) t.v[i]=100+i;
    W (*volatile p)(PARAMS)=entry;
    W r=p(1,2,3,4,5,6,7,x,41,y,55);
    if (r) return 10+(int)r;
    if (x.v[3]!=13 || y.v[6]!=26) return 20;
    if (scan(1,2,3,4,5,6,7,x,37UL,y,x,t,1.25,93UL)) return 30;
    D out=transform(x,t,y);
    for (int i=0;i<16;i++) if(t.v[i]!=(W)(100+i)||out.v[i]!=(W)(130+i+i%4+i%8)) return 40;
    for (W i=0;i<n;i++) if(guard[i]!=(unsigned char)(n+i))return 50;
    return 0;
}
int main(void) { return phases(); }
