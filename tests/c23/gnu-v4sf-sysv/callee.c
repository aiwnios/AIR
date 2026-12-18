#include "abi.h"

V4F identity(V4F a) { return a; }

V4F transform(float f,V4F a,long i,double d,V4F b,float tail) {
  if ((unsigned long)&a & 15) return (V4F){-1.0f};
  a[1] += f;
  return (V4F){a[1], b[2] + i, a[3] + d, b[3] + tail};
}

struct Single single(struct Single a) {
  a.vector[3] += a.vector[0];
  return a;
}

union Split split(union Split a) {
  union Split b = {.vector = a.vector};
  b.lane[0] += a.vector[2];
  return b;
}

struct Large large(struct Large a) {
  a.vector[2] += a.marker;
  a.marker += (long)a.vector[3];
  return a;
}

V4F exhaust(long a,long b,long c,long d,long e,long f,long seventh,
            float s0,V4F v1,double s2,V4F v3,float s4,V4F v5,double s6,V4F v7,
            float spill,V4F stack0,long stack_int,V4F stack1,double tail) {
  if (a!=100 || b!=101 || c!=102 || d!=103 || e!=104 || f!=105 || seventh!=106 ||
      stack_int!=108 || ((unsigned long)&stack0 & 15) || ((unsigned long)&stack1 & 15))
    return (V4F){-1.0f};
  return (V4F){s0 + v1[3] + s2, v3[1] + s4 + v5[2],
               s6 + v7[3] + spill, stack0[3] + stack_int + stack1[3] + tail};
}

V4F named_variadic(V4F a, long n, ...) {
  __builtin_va_list args;
  __builtin_va_start(args,n);
  a[1] += __builtin_va_arg(args,double);
  a[2] += __builtin_va_arg(args,long);
  __builtin_va_end(args);
  a[3] += n;
  return a;
}
