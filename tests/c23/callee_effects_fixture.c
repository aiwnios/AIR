#include <stdint.h>
#include <stdio.h>
#include <stdatomic.h>
#define NI __attribute__((noinline))
static int global, *escaped;
static volatile int vol;
static _Atomic int atom;
static NI int leaf(const int *p) { return *p + 1; }
static NI int f10(const int *p) { return leaf(p) + 10; }
static NI int f9(const int *p) { return f10(p) + 9; }
static NI int f8(const int *p) { return f9(p) + 8; }
static NI int f7(const int *p) { return f8(p) + 7; }
static NI int f6(const int *p) { return f7(p) + 6; }
static NI int f5(const int *p) { return f6(p) + 5; }
static NI int f4(const int *p) { return f5(p) + 4; }
static NI int f3(const int *p) { return f4(p) + 3; }
static NI int f2(const int *p) { return f3(p) + 2; }
static NI int f1(const int *p) { return f2(p) + 1; }
static NI int f0(const int *p) { return f1(p) + 0; }
static NI int fan(const int *p) {return f0(p)+f1(p)+f2(p)+f3(p)+f4(p)+f5(p)+f6(p)+f7(p)+f8(p)+f9(p)+f10(p);}
static NI int write_global(int x) { global=x; return x+9; }
static NI int write_ptr(int *p,int x) { *p=x; return x+1; }
static NI int write_volatile(int x) {vol=x; return vol;}
static NI int write_atomic(int x) {return atomic_exchange(&atom,x);}
static NI int checked(int x,int y,int *out) {return __builtin_add_overflow(x,y,out);}
/* The old readonly summary omitted CIR_OVERFLOW's output write and
 * forwarded the first load across checked() at O2/O3. */
static NI int checked_witness(int *restrict p,int a,int b) {
  int before=*p;
  int overflow=checked(a,b,p);
  return before*100+*p+overflow;
}
static NI int recursive(int n,int *p) {return n ? recursive(n-1,p) : ++*p;}
static NI uintptr_t ptrbits(int *p) {return (uintptr_t)p;}
static NI void capture(int *p) {escaped=p;}
NI int external_func(int *p) {return ++*p;}
static NI int call_indirect(int (*fn)(int*), int *p) {return fn(p);}
typedef struct {long x[5];} Big;
static NI Big aggregate(int x) {return (Big){{x,x+1,x+2,x+3,x+4}};}
static NI uint64_t test(int seed) {
  int x=seed+3, y=seed+7, z=seed+9;
  global=seed;
  int ga=global, ret=write_global(seed+19), gb=global;
  uint64_t h=(uint64_t)(ga + gb + ret + fan(&x));
  h=h*31+(unsigned)x;h=h*31+(unsigned)write_ptr(&x,seed+21);h=h*31+(unsigned)x;
  h=h*31+(unsigned)write_volatile(seed+11);
  h=h*31+(unsigned)write_atomic(seed+4);
  h=h*31+(unsigned)checked(seed,13,&y);h=h*31+(unsigned)y;
  h=h*31+(unsigned)recursive(3,&z);h=h*31+(unsigned)z;
  uintptr_t a=ptrbits(&x);h=h*31+(unsigned)*(int*)a;
  capture(&x);*escaped+=17;h=h*31+(unsigned)x;
  h=h*31+(unsigned)call_indirect(external_func,&x);h=h*31+(unsigned)x;
  Big b=aggregate(seed);h=h*31+(unsigned)b.x[0];h=h*31+(unsigned)b.x[4];
  return h;
}
int main(void) {
  int out=9;
  int result=checked_witness(&out,10,20);
  if(result!=930||out!=30) return 1;
  uint64_t h=0;
  for(int i=0;i<10000;i++) h=h*123+(uint64_t)test(i);
  printf("%llu\n",(unsigned long long)h);
}
