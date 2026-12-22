#include "abi.h"
#ifdef AIR_ABI_FREESTANDING
_Noreturn void abi_fail(void);
#else
#include <stdio.h>
#include <stdlib.h>
#endif

uint64_t abi_bias = 31;
static uint64_t callback(uint64_t x) {
  return x*UINT64_C(18376430) + 0x4711;
}
static void check(int ok, const char *check_name, unsigned k) {
  if (!ok) {
#ifdef AIR_ABI_FREESTANDING
    (void)check_name;
    (void)k;
    abi_fail();
#else
    fprintf(stderr,"%s: vector %u failed\n",check_name,k);
    exit(1);
#endif
  }
}
int main(void) {
  constexpr unsigned vectors = 4096;
  for (unsigned k=0; k<vectors; ++k) {
    uint64_t i=k, x=UINT64_C(0x9123456789ab21cd)+i*65537;
    double d=(double)i+0.25;
    uint64_t expected=abi_bias;
    for(uint64_t j=0;j<10;j++)
      expected+=(j+3)*(x+j*17)+(j+13)*(4*i+1+2*j);
    check(abi_banks(x,d,x+17,d+0.5,x+34,d+1.0,x+51,d+1.5,x+68,d+2.0,
                    x+85,d+2.5,x+102,d+3.0,x+119,d+3.5,x+136,d+4.0,x+153,d+4.5)
            ==expected,"GPR/FPR/stack banks",k);
    Pair p=abi_pair((Pair){x,i+7},i+2);
    check(p.x==i*2+9 && p.y==(x^(i+2+0x1234)),"integer pair return",k);
    Mixed m=abi_mixed((Mixed){x,d},i+11,0.5);
    check(m.x==x+i+11 && m.f==(double)(i*2+1),"mixed FPR/GPR aggregate",k);
    Big b=abi_big((Big){x,i+13,19-i},i);
    check(b.x==19 && b.y==(x^(i+31)) && b.z==13,"indirect large aggregate return",k);
    Wide w=((Wide)(x+101)<<64)|(i*43);
    unsigned int u0=0x80000000u+k, u1=0xf0000080u+k;
    int16_t s=(int16_t)(k%1025)-512;
    uint64_t v=abi_variadic(d,x,(uint64_t)(i+5),w,d+0.5,u0,d+1.0,s,
                            (Pair){i+22,x+23},u1,d+1.5);
    /* Independent coefficient sum of the declared argument sequence. */
    expected=x+(i+5)*3+(i*43)*5+(x+101)*7+(i*4+1)*11+
       (i*4+3)*13+(i*4+5)*17+(i*4+7)*19+u0*UINT64_C(23)+
       u1*UINT64_C(29)+(uint64_t)(s+2048)*31+(i+22)*37+(x+23)*41;
    check(v==expected,"variadic promotions/even pair/stack",k);
    check(abi_call_host(i,callback)==(callback(i+31)^UINT64_C(0x7284241311195fc3)),
          "indirect callback and external global",k);
  }
#ifndef AIR_ABI_FREESTANDING
  printf("C23 ABI: %u checks, %u vectors\n",vectors*6,vectors);
#endif
  return 0;
}
