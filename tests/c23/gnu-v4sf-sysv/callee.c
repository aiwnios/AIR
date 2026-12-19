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

V2D unnamed_vectors(int n, ...) {
  __builtin_va_list args;
  __builtin_va_start(args,n);
  V2D sum={0,0};
  for(int i=0;i<n;i++){
    long k=__builtin_va_arg(args,long);
    V2D v=__builtin_va_arg(args,V2D);
    sum[0]+=v[0]+k;
    sum[1]+=v[1]-k;
  }
  __builtin_va_end(args);
  return sum;
}

struct Single unnamed_single(int n, ...) {
  __builtin_va_list args;
  __builtin_va_start(args,n);
  struct Single r=__builtin_va_arg(args,struct Single);
  __builtin_va_end(args);
  return r;
}

unsigned vector_ge(const V16C *a,const V16C *b) {
  return __builtin_ia32_pmovmskb128((V16C)(*a>=*b));
}
unsigned vector_eq16(const V8U *a,const V8U *b) {
  return __builtin_ia32_pmovmskb128((V16C)(*a==*b));
}
unsigned vector_eq32(const V4I *a,const V4I *b) {
  return __builtin_ia32_pmovmskb128((V16C)(*a==*b));
}
unsigned vector_builtins(const V2I *a,const V8S *b) {
  V2I x=__builtin_ia32_psrldqi128(*a,8);
  V8S y=__builtin_ia32_pcmpeqw128((V8S)x,*b);
  return __builtin_ia32_pmovmskb128((V16C)y);
}
V2I vector_asm(V2I x){
  V2I out;
  asm("pshufd $0x4e,%1,%0" : "=x"(out) : "x"(x));
  asm("psrldq $1,%0" : "+x"(out));
  asm("" : "+x"(out)); /* keep even the zero-byte authored barrier */
  return out;
}
unsigned long vector_asm_mixed(V2I in,unsigned long mask){
  unsigned long out;
  asm("movq %1,%0\nxorq %2,%0" : "=&r"(out) : "x"(in),"r"(mask) : "cc");
  return out;
}
