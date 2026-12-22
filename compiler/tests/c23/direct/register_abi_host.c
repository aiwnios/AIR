#include "register_abi_shared.h"
static struct IJ cb(long a,long b,long c,long d,long e,struct IJ x,long f) {
 x.i+=a+b+c+d+e+f; x.j^=f;return x;
}
int main(void){
  struct MF m={5,-1.25f};
  struct IJ v={13,18};
  struct MF m1=after_sse(1,2,3,4,5,6,7,8,m,18,v);
  struct EE p=after_gp(1,2,3,4,5,6,m,21.5,v);
  struct IJ u=by_callback(cb,v);
  return m1.i!=54 || m1.f!=34.75f || p.a!=57 || p.b!=20.25 || u.i!=35 || u.j!=19;
}
