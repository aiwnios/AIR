#include "abi.h"
#if CASE == 1
struct mixed go(struct mixed v, int k) { v.d += k; v.i -= k; return v; }
#elif CASE == 2
struct large go(struct large v, long k, struct large w) {
  return (struct large){{v.a[2]+w.a[1], w.a[0]-v.a[1], v.a[0]+k+w.a[2]}};
}
#elif CASE == 3
#include <stdarg.h>
double go(unsigned n, ...) {
  va_list ap; va_start(ap, n);
  double result=0;
  for(unsigned i=0;i<n;++i) {
    int a=va_arg(ap,int); double b=va_arg(ap,double); result+=(i+1)*(a+b);
  }
  va_end(ap); return result;
}
#elif CASE == 4
double go(int a,int b,int c,int d,int e,int f,int g,int h,double i,double j,double k,double l,double m,double n,double o,double p,double q,double r) {
  return a-b+c-d+e-f+g-h+i-j+k-l+m-n+o-p+q-r;
}
#elif CASE == 5
signed char go(signed char a, unsigned short b, _Bool c) { return a == -112 && b == 65000 && c ? -99 : 43; }
#elif CASE == 6
double go(func cb, int n) { return cb(n, 2.5) + cb(n+1, 0.25); }
#elif CASE == 7
_Thread_local int tls_var=11;
int *go(int d) { tls_var+=d; return &tls_var; }
#elif CASE == 8
bigbits go(bigbits a, unsigned n) { return (a << n) ^ (a >> (67-n)); }
#elif CASE == 9
long double go(long double a,long double b) { return a-b; }
#elif CASE == 10
struct sse_pair go(union word w,struct sse_pair s) { return (struct sse_pair){s.d+w.u,s.c,s.b,s.a}; }
#elif CASE == 11
long go(cb9 cb,long a,long b,long c,long d,long e,long f,long g,long h,long i) {
  return cb(i,h,g,f,e,d,c,b,a)+2*cb(a,b,c,d,e,f,g,h,i);
}
#elif CASE >= 12 && CASE <= 15
#include <stdarg.h>
#if CASE == 12
long go(long a,long b,long c,long d,long e,long mark,...) {
  long fixed=a+2*b+3*c+4*d+5*e+6*mark;
#elif CASE == 13
long go(long a,long b,long c,long d,long e,long f,long g,long h,long mark,...) {
  long fixed=a+2*b+3*c+4*d+5*e+6*f+7*g+8*h+9*mark;
#elif CASE == 14
long go(double a,double b,double c,double d,double e,double f,double g,double h,
        double i,long mark,...) {
  long fixed=(long)a+2*(long)b+3*(long)c+4*(long)d+5*(long)e+6*(long)f+7*(long)g+8*(long)h+9*(long)i+10*mark;
#else
long go(long a,double b,long c,double d,long e,double f,long g,double h,long i,double j,
        long k,double l,long m,double n,long o,double p,long q,double r,long s,double mark,...) {
  long fixed=a+2*(long)b+3*c+4*(long)d+5*e+6*(long)f+7*g+8*(long)h+9*i+10*(long)j+11*k+12*(long)l+
             13*m+14*(long)n+15*o+16*(long)p+17*q+18*(long)r+19*s+20*(long)mark;
#endif
  va_list ap; va_start(ap, mark);
  long x=va_arg(ap,long), y=va_arg(ap,long);
  va_list copy; va_copy(copy,ap);
  long z=va_arg(copy,long), z2=va_arg(ap,long);
#if CASE >= 14
  double last=va_arg(ap,double); if(last!=11.25) return -1;
#endif
  va_end(copy); va_end(ap);
  return fixed+2*x+3*y+4*z+5*z2;
}
#elif CASE == 16
#include <stdarg.h>
struct result go(float a,float b,float c,float d,float e,float f,float g,
                 float h,float last,...) {
  va_list ap; va_start(ap);
  double tail=va_arg(ap,double); int k=va_arg(ap,int);
  va_end(ap);
  return (struct result){a+b+c+d+e+f+g+h,last,tail+k};
}
#elif CASE == 17
double go(long a,long b,long c,long d,long e,long f,struct mixed_arg m,double tail) {
  return a+b+c+d+e+f+m.l+2*m.d+3*tail;
}
#elif CASE == 18
long go(double a,double b,double c,double d,double e,double f,double g,double h,
        struct mixed_arg m,long tail) {
  return (long)(a+b+c+d+e+f+g+h+m.d)+2*m.l+3*tail;
}
#elif CASE >= 19 && CASE <= 22
#include <stdarg.h>
#if CASE == 19
int go(long a,long b,long c,long d,long mark,...) {
  int named=a==1 && b==2 && c==3 && d==4 && mark==5;
#elif CASE == 20
int go(double a,double b,double c,double d,double e,double f,double mark,...) {
  int named=a==1 && b==2 && c==3 && d==4 && e==5 && f==6 && mark==7;
#elif CASE == 21
int go(long a,long b,long c,long d,long e,
       double x1,double x2,double x3,double x4,double x5,double x6,double x7,double mark,...) {
  int named=a==1 && b==2 && c==3 && d==4 && e==5 &&
            x1==1 && x2==2 && x3==3 && x4==4 && x5==5 && x6==6 && x7==7 && mark==8;
#else
int go(long a,long b,long c,long d,long e,long f,
       double x1,double x2,double x3,double x4,double x5,double x6,double mark,...) {
  int named=a==1 && b==2 && c==3 && d==4 && e==5 && f==6 &&
            x1==1 && x2==2 && x3==3 && x4==4 && x5==5 && x6==6 && mark==7;
#endif
  /* The aggregate cannot use only part of its prescribed register group.
     It must go entirely on the stack, preserving the spare slot for a scalar. */
  va_list ap; va_start(ap,mark);
  struct arg_pair p=va_arg(ap,struct arg_pair);
#if CASE == 19
  long first=va_arg(ap,long), second=va_arg(ap,long);
  int unnamed=p.a==-19L && p.b==23L && first==37L && second==-41L;
#elif CASE == 20
  double first=va_arg(ap,double), second=va_arg(ap,double);
  int unnamed=p.a==-19.25 && p.b==23.5 && first==37.75 && second==-41.125;
#else
  double first=va_arg(ap,double);
  long second=va_arg(ap,long);
  int unnamed=p.l==-19L && p.d==23.5 && first==37.75 && second==-41L;
#endif
  va_end(ap);
  return !(named && unnamed);
}
#endif
