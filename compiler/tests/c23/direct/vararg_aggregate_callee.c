#include <stdarg.h>
#include "vararg_aggregate.h"
long consume_mix(unsigned control,...){
 va_list ap;va_start(ap,control);long sum=0;
 if(control){
   for(int i=0;i<5;i++)sum+=va_arg(ap,long);
 }
 struct Pair p=va_arg(ap,struct Pair);
 struct Memory m=va_arg(ap,struct Memory);
 W w=va_arg(ap,W);
 double a=va_arg(ap,double);
 va_end(ap);
 return sum+(long)p.a+p.b+m.x+m.y+m.z+(long)(w>>70)+(long)a;
}
