#include <stdint.h>
#include <stdio.h>

/* Keep x runtime-only. Check both spellings of the negative-one constant,
 * as well as the legal rewrite when negative one is the divisor. */
#define DIVISIONS(bits, neg_one)                                               \
    __attribute__((noinline))                                                 \
    static uint##bits##_t reciprocal_bits##bits(uint##bits##_t x) {            \
        return __builtin_air_posit##bits##_to_bits(                            \
            __builtin_air_posit##bits##_from_bits(neg_one) /                   \
            __builtin_air_posit##bits##_from_bits(x));                         \
    }                                                                         \
    __attribute__((noinline))                                                 \
    static uint##bits##_t reciprocal##bits(uint##bits##_t x) {                 \
        return __builtin_air_posit##bits##_to_bits(                            \
            (-1p##bits) / __builtin_air_posit##bits##_from_bits(x));            \
    }                                                                         \
    __attribute__((noinline))                                                 \
    static uint##bits##_t negate##bits(uint##bits##_t x) {                     \
        return __builtin_air_posit##bits##_to_bits(                            \
            __builtin_air_posit##bits##_from_bits(x) /                         \
            __builtin_air_posit##bits##_from_bits(neg_one));                   \
    }
DIVISIONS(32, UINT32_C(0xc0000000))
DIVISIONS(64, UINT64_C(0xc000000000000000))

/* { x, (-1)/x, x/(-1) }, where the high 32 bits also encode the P32 case. */
static const uint32_t cases[][3] = {
    {0x48000000, 0xc8000000, 0xb8000000}, /* 2 */
    {0xb8000000, 0x38000000, 0x48000000}, /* -2 */
    {0x38000000, 0xb8000000, 0xc8000000}, /* 0.5 */
    {0, 0x80000000, 0},                   /* 0 */
    {0x80000000, 0x80000000, 0x80000000}, /* NaR */
};

int main(void) {
    for (unsigned i = 0; i < sizeof cases / sizeof *cases; ++i) {
        volatile uint32_t x = cases[i][0];
        volatile uint64_t y = (uint64_t)x << 32;
        uint64_t recip = (uint64_t)cases[i][1] << 32;
        uint64_t neg = (uint64_t)cases[i][2] << 32;
        uint32_t r32 = reciprocal_bits32(x), l32 = reciprocal32(x), n32 = negate32(x);
        uint64_t r64 = reciprocal_bits64(y), l64 = reciprocal64(y), n64 = negate64(y);
        printf("%u: %08x %08x %08x %016llx %016llx %016llx\n",
               i, r32, l32, n32, (unsigned long long)r64,
               (unsigned long long)l64, (unsigned long long)n64);
        if (r32 != cases[i][1] || l32 != cases[i][1] || n32 != cases[i][2] ||
            r64 != recip || l64 != recip || n64 != neg)
            return 1;
    }
    return 0;
}
