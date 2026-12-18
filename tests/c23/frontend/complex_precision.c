static const double _Complex rounded =
    (float _Complex)__builtin_complex(1.0 + 0x1p-30, -0.0);
static const long double _Complex widened = __builtin_complex(2.5f, -0.0f);
static double _Complex empty = {};
static constexpr float _Complex exact_source = __builtin_complex(6.5f, -0.0f);
static constexpr double _Complex exact_widened = exact_source;
static volatile double _Complex object;
static unsigned evaluations;

static float _Complex convert_input(double _Complex x) {
    ++evaluations;
    return x;
}

static long double _Complex convert_output(float _Complex x) {
    return x;
}

int main(void) {
    if (__real__ rounded != 1.0 || !__builtin_signbit(__imag__ rounded) ||
        __real__ widened != 2.5L || !__builtin_signbit(__imag__ widened) ||
        __real__ empty != 0.0 || __imag__ empty != 0.0 ||
        __real__ exact_widened != 6.5 || !__builtin_signbit(__imag__ exact_widened)) return 1;

    object = __builtin_complex(1.0 + 0x1p-30, 8.5);
    const long double _Complex converted =
        convert_output((double _Complex)convert_input(object));
    if (evaluations != 1 || __real__ converted != 1.0L ||
        __imag__ converted != 8.5L) return 2;

    float _Complex narrow = __builtin_complex(5.25L, -0.0L);
    object = narrow;
    if (__real__ object != 5.25 || !__builtin_signbit(__imag__ object)) return 3;
    return 0;
}
