#include "case.h"
struct Big big(struct Big v,long p){v.a+=p;v.b^=v.a;return v;}
struct Mixed mix(struct Mixed v,int a){v.q+=(double)a;v.j-=a;return v;}
struct Small small(struct Small x){x.a-=4;x.b+=10;return x;}
struct FloatTail ftail(struct FloatTail x){x.tag+=9;x.value*=2.0f;return x;}
struct Packed packed(struct Packed v,long p){v.a-=3;v.b+=p;return v;}
