#include <stdint.h>
#ifndef AIR_ABI_FREESTANDING
#include <stdio.h>
#endif

#define BANK_ARGS \
  uint64_t u0, double f0, uint64_t u1, double f1, uint64_t u2, double f2, \
  uint64_t u3, double f3, uint64_t u4, double f4, uint64_t u5, double f5, \
  uint64_t u6, double f6, uint64_t u7, double f7, uint64_t u8, double f8

typedef double (*BankCallback)(BANK_ARGS);
extern double air_native_banks(BANK_ARGS);
extern double air_native_forward(BankCallback, BANK_ARGS);

static double callback(BANK_ARGS) {
  /* All 18 operands are live to catch argument-bank or spill duplication. */
  return (double)(u0+u1+u2+u3+u4+u5+u6+u7+u8) + f0+f1+f2+f3+f4+f5+f6+f7+f8;
}
#define BANK_VALUES i,f,i+1,f+1,i+2,f+2,i+3,f+3,i+4,f+4,i+5,f+5,i+6,f+6,i+7,f+7,i+8,f+8

int main(void) {
  for (uint64_t i=0;i<4096;i++) {
    double f=(double)i+0.5;
    double v=air_native_banks(BANK_VALUES);
    double forward=air_native_forward(callback,BANK_VALUES);
    if(v!=(double)(3*i+24) || forward!=(double)(18*i+72)+4.5) {
#ifndef AIR_ABI_FREESTANDING
      fprintf(stderr,"direct AIR argument banks failed at %llu: %.1f forward %.1f\n",
              (unsigned long long)i,v,forward);
#endif
      return 1;
    }
  }
#ifndef AIR_ABI_FREESTANDING
  puts("direct AIR scalar backend: 8192 inbound/outbound argument checks");
#endif
  return 0;
}
