#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <fenv.h>
int p0(double,double),p1(double,double),p2(double,double),p3(double,double),p4(double,double),p5(double,double),sb(double);
int main(void){
 int(*pred[])(double,double)={p0,p1,p2,p3,p4,p5};
 uint64_t db[]={0,0x8000000000000000ull,0x3ff0000000000000ull,0xbff0000000000000ull,0x7ff0000000000000ull,0xfff0000000000000ull,0x7ff8000000000001ull,0xfff8000000000001ull,0x7ff0000000000001ull};
 for(int i=0;i<9;i++)for(int j=0;j<9;j++){double x,y;memcpy(&x,db+i,8);memcpy(&y,db+j,8);for(int k=0;k<6;k++){feclearexcept(FE_ALL_EXCEPT);int r=pred[k](x,y);printf("%d%d",!!r,!!fetestexcept(FE_INVALID));} printf(" %d %d\n",!!sb(x),!!sb(y));}
}
