#include "abi.h"
#if CASE == 6
static double callback(int n,double x) { return n*x; }
#elif CASE == 11
static long callback9(long a,long b,long c,long d,long e,long f,long g,long h,long i) {
  return a+2*b+3*c+4*d+5*e+6*f+7*g+8*h+9*i;
}
#endif
int main(void) {
#if CASE == 1
  struct mixed x=go((struct mixed){4.25,-2},7); return !(x.d==11.25 && x.i==-9);
#elif CASE == 2
  struct large x=go((struct large){{1,2,4}},16,(struct large){{32,64,128}});
  return !(x.a[0]==68 && x.a[1]==30 && x.a[2]==145);
#elif CASE == 3
  /* All integer-register and floating-register save slots are exhausted. */
  return go(9,1,1.5,2,2.5,3,3.5,4,4.5,5,5.5,6,6.5,7,7.5,8,8.5,9,9.5)!=592.5;
#elif CASE == 4
  return go(1,2,4,8,16,32,64,128,1.,2.,4.,8.,16.,32.,64.,128.,0.5,0.25)!=-169.75;
#elif CASE == 5
  return go(-112,65000,1)!=-99 || go(112,65000,0)!=43;
#elif CASE == 6
  return go(callback,4)!=11.25;
#elif CASE == 7
  if (tls_var!=11 || go(5)!=&tls_var || tls_var!=16) return 1;
  tls_var=39; return *go(-7)!=32;
#elif CASE == 8
  bigbits x=((bigbits)1<<65)|3;
  return go(x,3)!=26;
#elif CASE == 9
  /* 2^-60 survives the addition in x86-64 long double, but not in double. */
  return go(1.L+0x1p-60L,1.L)!=0x1p-60L;
#elif CASE == 10
  struct sse_pair s=go((union word){.u=4},(struct sse_pair){1,2,3,5});
  return !(s.a==9 && s.b==3 && s.c==2 && s.d==1);
#elif CASE == 11
  return go(callback9,1,2,3,4,5,6,7,8,9)!=(165+2*285);
#elif CASE == 12
  return go(1L,2L,3L,4L,5L,6L,17L,-19L,23L)!=91+34-57+207;
#elif CASE == 13
  return go(1L,2L,3L,4L,5L,6L,7L,8L,9L,17L,-19L,23L)!=285+34-57+207;
#elif CASE == 14
  return go(1.,2.,3.,4.,5.,6.,7.,8.,9.,10L,17L,-19L,23L,11.25)!=385+34-57+207;
#elif CASE == 15
  return go(1L,2.,3L,4.,5L,6.,7L,8.,9L,10.,11L,12.,13L,14.,15L,16.,
            17L,18.,19L,20.,17L,-19L,23L,11.25)!=2870+34-57+207;
#elif CASE == 16
  struct result r=go(1,2,3,4,5,6,7,8,9.25f,10.5f,-17);
  return r.a!=36 || r.b!=9.25 || r.c!=-6.5;
#elif CASE == 17
  return go(1L,2L,3L,4L,5L,6L,(struct mixed_arg){-1.25,8},3.5)!=37.0;
#elif CASE == 18
  return go(1.,2.,3.,4.,5.,6.,7.,8.,(struct mixed_arg){1.25,8},-3L)!=44;
#elif CASE == 19
  return go(1L,2L,3L,4L,5L,(struct arg_pair){-19L,23L},37L,-41L);
#elif CASE == 20
  return go(1.,2.,3.,4.,5.,6.,7.,(struct arg_pair){-19.25,23.5},37.75,-41.125);
#elif CASE == 21
  return go(1L,2L,3L,4L,5L,1.,2.,3.,4.,5.,6.,7.,8.,
            (struct arg_pair){-19L,23.5},37.75,-41L);
#elif CASE == 22
  return go(1L,2L,3L,4L,5L,6L,1.,2.,3.,4.,5.,6.,7.,
            (struct arg_pair){-19L,23.5},37.75,-41L);
#endif
}
