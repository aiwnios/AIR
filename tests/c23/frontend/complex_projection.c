static volatile _Complex double z;
static int visits;

static _Complex double produce(void) {
    ++visits;
    return z;
}

static double real_input(void) {
    ++visits;
    return -0.0;
}

int main(void) {
    z = __builtin_complex(2.5, -0.0);
    static_assert(_Generic(__builtin_crealf(z), float: 1, default: 0));
    static_assert(_Generic(__builtin_cimag(z), double: 1, default: 0));
    static_assert(_Generic(__builtin_cimagl(z), long double: 1, default: 0));

    if (__builtin_crealf(produce()) != 2.5f || visits != 1) return 1;
    if (!__builtin_signbit(__builtin_cimagl(produce())) || visits != 2) return 2;
    if (!__builtin_signbit(__builtin_creal(real_input())) || visits != 3) return 3;
    if (__builtin_signbit(__builtin_cimag(real_input())) || visits != 4) return 4;
    _Complex long double ld = __builtin_complex(7.0L, 9.0L);
    return __builtin_creall(ld) != 7.0L || __builtin_cimagf(ld) != 9.0f;
}
