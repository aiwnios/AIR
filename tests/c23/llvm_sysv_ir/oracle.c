#include <stdio.h>
extern signed char narrow_s(signed char);
extern unsigned short narrow_u(unsigned short);
extern _Bool narrow_b(_Bool);
extern unsigned char mixed(int, signed char, unsigned short, _Bool, unsigned long, long, signed char, unsigned short);
extern unsigned compute(unsigned,unsigned,volatile unsigned *);
extern int ptrtest(const unsigned char *, const unsigned char *);
extern _Bool bmem(volatile _Bool *, int);
signed char native_s(signed char x){return (signed char)(30+x);}
unsigned short native_u(unsigned short x){return (unsigned short)(300+x);}
_Bool native_b(_Bool x){return !x;}
unsigned char native_mixed(int a, signed char b, unsigned short c,_Bool d,unsigned long e,long f,signed char g,unsigned short h){
  return (unsigned char)(a+(int)b+c+d+(int)e+(int)f+(int)g+h);
}
unsigned check(unsigned seed,unsigned count,volatile unsigned *p){
  unsigned ans=seed;
  for(unsigned i=0;i<count;i++){
    switch(i&7){
      case 0:ans+=0x80000000U;break;case 1: ans*=7U;break;
      case 3:ans>>=4;break;case 5:ans<<=3;break;case 6:ans^=p[1];break;
      case 7:--ans;break;default:ans^=i;break;
    }
    *p=ans;
  }
  return ans+*p;
}
extern signed char callback(signed char(*)(signed char,unsigned short,_Bool),signed char,unsigned short,_Bool);
static signed char cb(signed char a,unsigned short b,_Bool c){return (signed char)(a+b+c);}
typedef signed char (*AddressOnly)(signed char,unsigned short,_Bool);
extern AddressOnly external_function_address(void);
extern AddressOnly external_relocated_pointer;
signed char native_address_only(signed char a,unsigned short b,_Bool c){
  return (signed char)(a+b+c+1);
}
int main(void){
  AddressOnly returned=external_function_address(),relocated=external_relocated_pointer;
  if(returned!=native_address_only||relocated!=native_address_only||
     returned(-97,65500,1)!=native_address_only(-97,65500,1)||
     relocated(-88,55555,0)!=native_address_only(-88,55555,0))return 6;
  for(int j=-127;j<128;j++)
    if(callback(cb,j,50000+j,(_Bool)(j&1))!=cb(j,50000+j,(_Bool)(j&1)))return 5;
  for(int j=-127;j<128;j++)if(narrow_s(j)!=native_s(j)||narrow_u(50000+j)!=native_u(50000+j)||
      narrow_b((_Bool)(j&1))!=native_b((_Bool)(j&1)))return 1;
  for(unsigned j=0;j<100;j++){
    volatile unsigned p[]={1000-j,j*877},q[]={1000-j,j*877};
    if(compute(0xFFFFFFFD-j,j,p)!=check(0xFFFFFFFD-j,j,q)||p[0]!=q[0]||p[1]!=q[1])return 2;
    if(mixed(-7,-12,50000,1,j, -49,-79,65500)!=(unsigned char)(native_mixed(-7,-12,50000,1,j,-49,-79,65500)+1))return 3;
  }
  unsigned char a[5]={0};volatile _Bool b=0;
  if(!ptrtest(a,a+5)||ptrtest(a,a+1)||!bmem(&b,-5)||bmem(&b,0))return 4;
  puts("ABI and codegen checks passed");
}
