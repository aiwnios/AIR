#include <stdarg.h>
#include "empty_abi.h"
extern volatile long seen;
struct E opaque(struct E e,long p,long q){seen=p+q;return e;}
long take_empty(long a,long b,long c,long d,long e,long f,...){
 va_list ap;va_start(ap,f);struct E unused=va_arg(ap,struct E);
 long one=va_arg(ap,long);
 double two=va_arg(ap,double);va_end(ap);
 return sizeof unused+a+b+c+d+e+f+one+(long)two;
}
