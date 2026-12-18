static_assert(__builtin_signbit(-0.0f));
static_assert(__builtin_signbit(-0.0));
static_assert(__builtin_signbit(-0.0L));
static_assert(!__builtin_signbit(0.0L));
static_assert(__builtin_signbit(-__builtin_inf()));
static_assert(!__builtin_signbit(__builtin_nan("0x3")));
static_assert(__builtin_signbit(-__builtin_nan("0x15")));
static_assert(__builtin_signbit(-__builtin_nansl("0x15")));

static volatile float f = -0.0f;
static volatile double d = -0.0;
static volatile long double ld = -0.0L;
static int visits;

static double read_value(void) {
    ++visits;
    return d;
}

int main(void) {
    if (!__builtin_signbit(f) || !__builtin_signbit(read_value()) ||
        !__builtin_signbit(ld) || visits != 1) return 1;
    d = 0.0;
    if (__builtin_signbit(read_value()) || visits != 2) return 2;
    ld = -__builtin_nanl("0x15");
    if (!__builtin_signbit(ld)) return 3;
    ld = __builtin_nanl("0x15");
    if (__builtin_signbit(ld)) return 4;
    f = -__builtin_nanf("0x15");
    if (!__builtin_signbit(f)) return 5;
    return !__builtin_signbit(visits == 2 ? -d : d);
}
