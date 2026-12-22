#include "common.h"
cf conjugate(cf z) {
    return __builtin_complex(__real__ z,-__imag__ z);
}
cf overflow(double a,double b,double c,double d,double e,double f,double g,double h,
            cf z,int tag) {
    return __builtin_complex(__real__ z+(float)(a+b+c+d+e+f+g+h),__imag__ z+(float)tag);
}
_BitInt(33) bitint_alias(cf z) {
    typedef _BitInt(33) B __attribute__((may_alias));
    return *(B *)&z;
}
