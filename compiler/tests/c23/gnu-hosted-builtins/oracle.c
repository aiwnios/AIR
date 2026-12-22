#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include <math.h>
#include <stdint.h>
extern int p;
extern void *align(void);
extern int mem(void),i(double),j(float),k(long double);
extern long long z(long long),q(unsigned __int128);
extern double d(double);
extern long double l(long double);
extern double mathlog10(double),mathlog2(double);
extern long double mathlogl(long double);
extern float mathnext(float,float);
#define CK(x) do{if(!(x)){fprintf(stderr,"%d %s\n",__LINE__,#x);return 1;}}while(0)
int main(void){
  const char *x=align(); CK(*x=='a'&&p==18); CK(mem()); CK(q((unsigned __int128)123<<64)==123);
  CK(z(-1234567890123LL)==1234567890123LL);CK(z(-1)==1&&z(0)==0&&z(3)==3);
  CK(d(-1.0)==1.0&&!signbit(d(-0.0))); CK(l(-0.125L)==0.125L&&!signbit(l(-0.0L)));
  uint64_t raw=0xfff0012340001024ULL;double s;memcpy(&s,&raw,8);double v=d(s); uint64_t b;memcpy(&b,&v,8);CK(b==(raw&0x7fffffffffffffffULL));
  CK(mathlog10(1000.)==3.0 && mathlog2(32.)==5.0 && mathlogl(1.L)==0.L);
  CK(mathnext(0.f,1.f)==0x1p-149f && mathnext(1.f,0.f)==0x1.fffffep-1f);
  CK(i(-INFINITY)==-1&&j(INFINITY)==1&&k(-INFINITY)==-1);
  CK(i(NAN)==0&&j(NAN)==0&&k(NAN)==0&&i(-0.0)==0&&j(5.f)==0&&k(0x1p-16445L)==0);
}
