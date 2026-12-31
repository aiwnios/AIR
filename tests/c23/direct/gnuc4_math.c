#include <math.h>
#include <fenv.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#define TEST(T,SUF) \
static void test_##SUF(T a,T b){ \
 volatile T x=a,y=b; \
 int r[6],e[6]; \
 feclearexcept(FE_ALL_EXCEPT); r[0]=!!isgreater(x,y);e[0]=!!fetestexcept(FE_INVALID); \
 feclearexcept(FE_ALL_EXCEPT); r[1]=!!isgreaterequal(x,y);e[1]=!!fetestexcept(FE_INVALID); \
 feclearexcept(FE_ALL_EXCEPT); r[2]=!!isless(x,y);e[2]=!!fetestexcept(FE_INVALID); \
 feclearexcept(FE_ALL_EXCEPT); r[3]=!!islessequal(x,y);e[3]=!!fetestexcept(FE_INVALID); \
 feclearexcept(FE_ALL_EXCEPT); r[4]=!!islessgreater(x,y);e[4]=!!fetestexcept(FE_INVALID); \
 feclearexcept(FE_ALL_EXCEPT); r[5]=!!isunordered(x,y);e[5]=!!fetestexcept(FE_INVALID); \
 for(int i=0;i<6;i++)printf("%d%d",r[i],e[i]); \
 printf(" %d %d\n",!!signbit(x),!!signbit(y)); \
}
TEST(float,f)
TEST(double,d)
TEST(long double,l)
int main(void){
 uint32_t fb[]={0,0x80000000u,0x3f800000u,0xbf800000u,0x7f800000u,0xff800000u,0x7fc00001u,0xffc00001u,0x7f800001u};
 uint64_t db[]={0,0x8000000000000000ull,0x3ff0000000000000ull,0xbff0000000000000ull,0x7ff0000000000000ull,0xfff0000000000000ull,0x7ff8000000000001ull,0xfff8000000000001ull,0x7ff0000000000001ull};
 for(int i=0;i<9;i++)for(int j=0;j<9;j++){float x,y;double u,v;memcpy(&x,&fb[i],4);memcpy(&y,&fb[j],4);memcpy(&u,&db[i],8);memcpy(&v,&db[j],8);test_f(x,y);test_d(u,v);}
 long double ld[]={0.L,-0.L,1.L,-1.L,INFINITY,-INFINITY,NAN,-NAN};
 for(int i=0;i<8;i++)for(int j=0;j<8;j++)test_l(ld[i],ld[j]);
 volatile unsigned xcount=0,ycount=0; volatile double a[]={1.,NAN},b[]={2.,NAN};
 int r=isless(a[xcount++],b[ycount++]);
 if(xcount!=1||ycount!=1||!r)return 2;
 return 0;
}
