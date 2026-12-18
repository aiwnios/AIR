#include <stdarg.h>
long add_variadic(long n, ...) {
  va_list a,b;
  va_start(a,n);
  long sum=va_arg(a,long);
  va_copy(b,a);
  for(long j=1;j<n;j++){
    sum+=va_arg(a,long);
    if(va_arg(a,double)!=va_arg(b,long)*1.25)return -1;
    (void)va_arg(b,double);
  }
  va_end(b);
  va_end(a);
  return sum;
}
long stack_named(long a,long b,long c,long d,long e,long f,long g,
                 double h,double i,double j,double k,double l,double m,double n,double o,double p,...) {
  va_list ap;va_start(ap,p);
  long x=va_arg(ap,long);
  double y=va_arg(ap,double);va_end(ap);
  return a+b+c+d+e+f+g+(long)(h+i+j+k+l+m+n+o+p)+x+(long)y;
}
