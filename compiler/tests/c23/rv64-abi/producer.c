#include "abi.h"
#include <stdarg.h>

uint64_t abi_banks(BANKS) {
  const uint64_t u[] = {u0,u1,u2,u3,u4,u5,u6,u7,u8,u9};
  const double f[] = {f0,f1,f2,f3,f4,f5,f6,f7,f8,f9};
  uint64_t acc = abi_bias;
  for (uint64_t i=0; i<10; ++i)
    acc += (i+3)*u[i] + (i+13)*(uint64_t)(f[i]*4.0);
  return acc;
}
Pair abi_pair(Pair x, uint64_t n) {
  return (Pair){x.y + n, x.x ^ (n + 0x1234)};
}
Mixed abi_mixed(Mixed x, uint64_t n, double y) {
  return (Mixed){x.x + n, x.f * 2.0 + y};
}
Big abi_big(Big x, uint64_t n) {
  return (Big){x.z+n, x.x ^ (n+31), x.y-n};
}
uint64_t abi_variadic(double named, uint64_t seed, ...) {
  va_list ap;
  /* named uses fa0; seed uses a0. The unnamed pair consumes an even
     register pair. More promoted ints/doubles and a struct spill. */
  va_start(ap,seed);
  uint64_t first = va_arg(ap,uint64_t);
  Wide wide = va_arg(ap,Wide);
  double f0 = va_arg(ap,double);
  unsigned int u0 = va_arg(ap,unsigned int);
  double f1 = va_arg(ap,double);
  int s = va_arg(ap,int);
  Pair p = va_arg(ap,Pair);
  unsigned int u1 = va_arg(ap,unsigned int);
  double f2 = va_arg(ap,double);
  va_end(ap);
  return seed + first*3 + (uint64_t)wide*5 + (uint64_t)(wide>>64)*7 +
    (uint64_t)(named*4.0)*11 + (uint64_t)(f0*4.0)*13 +
    (uint64_t)(f1*4.0)*17 + (uint64_t)(f2*4.0)*19 + u0*UINT64_C(23) +
    u1*UINT64_C(29) + (uint64_t)(s+2048)*31 + p.x*37 + p.y*41;
}
uint64_t abi_call_host(uint64_t x, uint64_t (*callback)(uint64_t)) {
  return callback(x+abi_bias) ^ UINT64_C(0x7284241311195fc3);
}
