#include <stdint.h>
#include <string.h>

static uint64_t bits(double x) {
    uint64_t u;
    memcpy(&u, &x, sizeof(u));
    return u;
}

static volatile _Complex double object;
static unsigned visits;

static volatile _Complex double *locate(void) {
    ++visits;
    return &object;
}

int main(void) {
    object = __builtin_complex(3.0, -0.0);
    _Complex double old = (*locate())++;
    if (visits != 1 || __real__ old != 3.0 || __real__ object != 4.0 ||
        bits(__imag__ old) != UINT64_C(0x8000000000000000) ||
        bits(__imag__ object) != UINT64_C(0x8000000000000000)) return 1;

    _Complex double new_value = --*locate();
    ++object;
    if (visits != 2 || __real__ new_value != 3.0 || __real__ object != 4.0 ||
        bits(__imag__ new_value) != UINT64_C(0x8000000000000000)) return 2;

    const double nan = __builtin_nan("0x15");
    object = __builtin_complex(6.0, nan);
    old = (*locate())--;
    if (visits != 3 || __real__ old != 6.0 || __real__ object != 5.0 ||
        bits(__imag__ old) != bits(nan) ||
        bits(__imag__ object) != bits(nan)) return 3;

    _Complex float f = __builtin_complex(2.0f, 7.0f);
    _Complex float f0 = f--;
    if (__real__ f != 1.0f || __real__ f0 != 2.0f ||
        __imag__ f != 7.0f || __imag__ f0 != 7.0f) return 4;

    _Complex long double ld = __builtin_complex(2.0L, 9.0L);
    _Complex long double ld0 = ++ld;
    --ld;
    if (__real__ ld != 2.0L || __real__ ld0 != 3.0L ||
        __imag__ ld != 9.0L || __imag__ ld0 != 9.0L) return 5;
    return 0;
}
