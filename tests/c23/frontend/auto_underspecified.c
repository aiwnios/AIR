#include <stdatomic.h>

extern auto external = 5;
extern int external;

static int ordinary = 17;

static int inferred_size(void) {
    auto inferred = sizeof ordinary;
    return inferred == sizeof(int);
}

float one(_Atomic float *p) {
    *p = -0.0f;
    const auto old = atomic_exchange(p, 1.25f);
    const auto now = atomic_load(p);
    union { float value; unsigned bits; } bits = { .value = old };
    return bits.bits == 0x80000000u && now == 1.25f;
}

double two(_Atomic double *p) {
    atomic_store(p, -0.0);
    const auto old = atomic_exchange(p, 2.5);
    const auto now = *p;
    union { double value; unsigned long bits; } bits = { .value = old };
    return bits.bits == 0x8000000000000000ul && now == 2.5;
}

int main(void) {
    _Atomic float f = 0;
    _Atomic double d = 0;
    return !(external == 5 && inferred_size() && one(&f) && two(&d));
}
