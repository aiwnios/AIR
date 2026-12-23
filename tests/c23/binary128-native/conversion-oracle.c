#include <string.h>
#include <stdio.h>
#include <stdint.h>
typedef __float128 Q;typedef _Float16 H;
struct rec{Q x;}; struct rec callee9(Q a,Q b,Q c,Q d,Q e,Q f,Q g,Q h,Q i){return (struct rec){a+b+c+d+e+f+g+h+i};}
extern Q reverse(Q),variadic(int,...),toq(H);extern float tof(H),myfabs(float);extern H fromf(float),fromq(Q);extern const Q decimal,folded;extern const unsigned long cint;
int main(void){
if(reverse(1.0Q)!=9 || variadic(9,1.0Q,2.0Q,3.0Q,4.0Q,5.0Q,6.0Q,7.0Q,8.0Q,9.0Q)!=45)return 1;
if(decimal!=1.0000000000000000000000000000000002Q||folded!=0x1p-112Q||cint!=0x7fffffffffffffffUL)return 2;
for(unsigned u=0;u<65536;u++){uint16_t w=u;H h;memcpy(&h,&w,2);
Q q=toq(h);float f=tof(h);if((w&0x7fff)>0x7c00){if(q==q||f==f)return 3;continue;}if(q!=(Q)h||f!=(float)h)return 4;
H a=fromf(f),b=fromq(q);if(memcmp(&a,&h,2)||memcmp(&b,&h,2))return 5;}
unsigned in[]={0x80000000u,0xff800000u,0xff800123u,0xffc40123u,0xbf800000u};
for(unsigned i=0;i<sizeof(in)/sizeof(*in);++i){float f;memcpy(&f,&in[i],4);f=myfabs(f);uint32_t out;memcpy(&out,&f,4);if(out!=(in[i]&0x7fffffffu))return 6;}
puts("reverse ABI, constants, varargs, all binary16 encodings and fabsf ok");}
