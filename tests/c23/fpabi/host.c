#include <stdarg.h>
#include <stdint.h>
#include <string.h>

extern float air_roundtrip(float, float (*)(float));
extern double air_mix(int,float,double,long,float,double);
extern int air_varargs(void);
extern float air_stack(int,float,double,int,float,double,int,float,double,int,float,double,int,float,double,int,float,int);

float host_identity(float x) { return x; }
double host_mix(int a,float b,double c,long d,float e,double f) {
    return a + 2*b + 4*c + 8*d + 16*e + 32*f;
}
int host_varargs(unsigned n, ...) {
    va_list ap; va_start(ap, n);
    for (unsigned i=0; i<n; i++) {
        if (va_arg(ap,double) != 0.25 + i || va_arg(ap,int) != (int)(n-i)) {
            va_end(ap); return 0;
        }
    }
    va_end(ap); return 1;
}
extern float air_fmaf(float,float,float), air_muladdf(float,float,float);
extern double air_fma(double,double,double), air_muladd(double,double,double);
int main(void) {
    /* The rounded intermediate product is 1, but a fused operation returns
       the negative square of the delta. Avoid constant folding across TUs. */
    if (air_fmaf(1+0x1p-13f,1-0x1p-13f,-1)!=-0x1p-26f) return 5;
    if (air_fma(1+0x1p-27,1-0x1p-27,-1)!=-0x1p-54) return 6;
    if (air_muladd(2,3,4)!=10 || air_muladdf(2,3,4)!=10) return 7;
    const uint32_t bits[] = {0, 0x80000000, 0x7fcab123, 1, 0x7f800000};
    for (unsigned j=0;j<sizeof(bits)/sizeof(*bits);++j) {
        float a; memcpy(&a,bits+j,4);
        float b=air_roundtrip(a,host_identity);
        uint32_t out; memcpy(&out,&b,4);
        if (out!=bits[j]) return 1;
    }
    if (air_mix(-3,0.5f,-3.25,4,0.25f,1.25)!=61) return 2;
    if (!air_varargs()) return 3;
    if (air_stack(1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,17,18)!=171) return 4;
    return 0;
}
