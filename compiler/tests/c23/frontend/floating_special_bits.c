#include <stdint.h>
#include <string.h>

static constexpr float s32 = __builtin_nansf("0x1234");
static constexpr double s64 = __builtin_nans("0x123456");
static constexpr long double s80 = __builtin_nansl("0x123456789");
static const float default32 = __builtin_nansf("");
static const double default64 = __builtin_nans("0");
static const long double default80 = __builtin_nansl("0");
static const long double converted80=__builtin_nans("0x1234");
static const float converted32=__builtin_nan("0x123456789");
static const long double negative80 = -__builtin_nansl("01");

static int check32(const float *p, uint32_t expected) {
    uint32_t got;
    memcpy(&got,p,sizeof got);
    return got==expected;
}
static int check64(const double *p, uint64_t expected) {
    uint64_t got;
    memcpy(&got,p,sizeof got);
    return got==expected;
}
static int check80(const long double *p, uint64_t expected, uint16_t sexp) {
    unsigned char got[10];
    uint64_t word;
    uint16_t exp;
    memcpy(got,p,sizeof got);
    memcpy(&word,got,sizeof word);
    memcpy(&exp,got+8,sizeof exp);
    return word==expected && exp==sexp;
}
int main(void) {
    float x=__builtin_nansf("0x400000");
    double y=__builtin_nans("0x12");
    long double z=__builtin_nansl("07");
    float inf32=__builtin_inff();
    double inf64=__builtin_inf();
    long double inf80=__builtin_infl();
    double q64=__builtin_nan("0x21");
    return !(check32(&s32,0x7f801234U) &&
        check64(&s64,0x7ff0000000123456ULL) &&
        check80(&s80,0x8000000123456789ULL,0x7fff) &&
        check32(&default32,0x7fa00000U) &&
        check64(&default64,0x7ff4000000000000ULL) &&
        check80(&default80,0xa000000000000000ULL,0x7fff) &&
        check80(&converted80,0xc00000000091a000ULL,0x7fff) &&
        check32(&converted32,0x7fc00009U) &&
        check80(&negative80,0x8000000000000001ULL,0xffff) &&
        check32(&x,0x7fa00000U) && check64(&y,0x7ff0000000000012ULL) &&
        check80(&z,0x8000000000000007ULL,0x7fff) &&
        check32(&inf32,0x7f800000U) && check64(&inf64,0x7ff0000000000000ULL) &&
        check80(&inf80,0x8000000000000000ULL,0x7fff) &&
        check64(&q64,0x7ff8000000000021ULL));
}
