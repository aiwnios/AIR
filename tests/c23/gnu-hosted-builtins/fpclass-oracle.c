#include <stdint.h>
#include <stdio.h>
#include <string.h>
#define C(x) __builtin_fpclassify(-191,241,-274,381,-87,(x))
extern int classify_f(float),classify_d(double),classify_ld(long double),classify_q(__float128),classify_h(_Float16),single(double),once;
#define CK(v) do{if(!(v)){fprintf(stderr,"%s at line %d\n",#v,__LINE__);return 1;}}while(0)
int main(void){
  float f[]={0.0f,-0.0f,0x1p-149f,1.0f,__builtin_inff(),-__builtin_inff(),__builtin_nanf(""),__builtin_nansf("43")};
  double d[]={0.0,-0.0,0x1p-1074,1.0,__builtin_inf(),-__builtin_inf(),__builtin_nan(""),__builtin_nans("41")};
  long double l[]={0.0L,-0.0L,0x1p-16445L,1.0L,__builtin_infl(),-__builtin_infl(),__builtin_nanl(""),__builtin_nansl("37")};
  __float128 q[]={0.0Q,-0.0Q,0x1p-16494Q,1.0Q,(__float128)__builtin_inf(),-(__float128)__builtin_inf(),(__float128)__builtin_nan("")};
  for(unsigned i=0;i<8;i++){CK(classify_f(f[i])==C(f[i]));CK(classify_d(d[i])==C(d[i]));CK(classify_ld(l[i])==C(l[i]));if(i<7)CK(classify_q(q[i])==C(q[i]));}
  for(unsigned i=0;i<65536;i++){uint16_t bits=i;_Float16 h;memcpy(&h,&bits,2);CK(classify_h(h)==C(h));}
  CK(single(0.0)==-87 && once==1);return 0;
}
