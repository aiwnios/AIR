#include "memory_abi_shared.h"
struct Big fbig(long a,long b,long c,long d,long e,long f,long g,struct Big x,double y){
 x.a+=y;x.b+=a+b+c+d+e+f+g;
 if(x.c[0]){x.c[39]++;return x;}
 x.c[38]++;return x;
}
struct Wire fwire(struct Wire x,struct Wire y,long n){
 x.tag+=y.tag;x.data+=y.data+n;return x;
}
struct Aligned falign(long a,long b,long c,long d,long e,long f,long g,struct Aligned x,long q){
 x.a+=a+b+c+d+e+f+g;x.b+=q;x.c[39]++;return x;
}
