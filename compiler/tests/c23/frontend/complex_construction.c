#include <stdint.h>
#include <string.h>

static constexpr double _Complex zeros=__builtin_complex(-0.0,0.0);
static constexpr double _Complex from_real=__builtin_nans("0x1234");
static constexpr long double _Complex ext=__builtin_complex(1.25L,-2.5L);
static constexpr float _Complex narrowed=__builtin_complex(0.5,2.0);
static constexpr double _Complex copy=from_real;
static double _Complex explicit_real=(double _Complex)-4.5;
static float _Complex empty={};

static uint64_t bits(const double *x) {
    uint64_t u;
    memcpy(&u,x,sizeof u);
    return u;
}

static int dynamic(double re, double im) {
    double _Complex x=__builtin_complex(re,im);
    double _Complex y=x;
    __imag__ y=4.5;
    x=y;
    return __real__ x==re && __imag__ x==4.5;
}
int main(void) {
    const double r=__real__ zeros, i=__imag__ zeros;
    const double nr=__real__ copy, ni=__imag__ copy;
    return !(bits(&r)==0x8000000000000000ULL && bits(&i)==0 &&
             bits(&nr)==0x7ff0000000001234ULL && bits(&ni)==0 &&
             __real__ ext==1.25L && __imag__ ext==-2.5L &&
             __real__ narrowed==0.5f && __imag__ narrowed==2.0f &&
             __real__ explicit_real==-4.5 && __imag__ explicit_real==0.0 &&
             __real__ empty==0.0f && __imag__ empty==0.0f && dynamic(8,9));
}
