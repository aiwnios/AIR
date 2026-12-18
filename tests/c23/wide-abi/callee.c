#include "case.h"

u65 pair65(u65 v, unsigned long add){return v+add;}
i97 signed97(i97 v, unsigned int divisor){return v/(i97)divisor;}
u128 just_fits(unsigned long a, unsigned long b, unsigned long c,
                u128 x, unsigned long d, u128 y){
    return x^y^((u128)(a+b+c+d)<<64);
}
u128 spills_pair(unsigned long a, unsigned long b, unsigned long c,
                   unsigned long d, unsigned long e, u128 x, unsigned long f){
    return x^((u128)(a+b+c+d+e+f)<<64);
}
u128 spills_both(unsigned long a, unsigned long b, unsigned long c,
                   unsigned long d, unsigned long e, unsigned long f,
                   unsigned long before, u128 x, unsigned long after){
    return x^((u128)(a+b+c+d+e+f+before+after)<<73);
}
u128 interleave_fp(double a, unsigned long b, u128 x, double c, i97 y, float d){
    return x^(u128)y^((u128)b<<75)^(unsigned long)(a+c+d);
}
u65 callback65(u65 (*func)(u65,unsigned long),u65 value,unsigned long add){
    return func(value,add)+11;
}
