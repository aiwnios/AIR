#include "register_abi_shared.h"
struct MF after_sse(double a,double b,double c,double d,double e,double f,double g,double h,
                    struct MF x,long tail,struct IJ y){
  x.i+=tail+y.i+y.j;
  x.f+=(float)(a+b+c+d+e+f+g+h);
  return x;
}
struct EE after_gp(long a,long b,long c,long d,long e,long f,struct MF x,double tail,struct IJ y){
  return (struct EE){.a=(double)(a+b+c+d+e+f+x.i+y.i+y.j),.b=x.f+tail};
}
struct IJ by_callback(PairCB cb,struct IJ x){
  struct IJ r=cb(1,2,3,4,5,x,6);r.i++;r.j--;return r;
}
