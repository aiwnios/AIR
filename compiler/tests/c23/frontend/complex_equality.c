static volatile float _Complex f32;
static volatile double _Complex f64;
static volatile long double _Complex f80;
static volatile unsigned calls_a, calls_b;

static float _Complex left(void) {
    ++calls_a;
    return f32;
}
static float _Complex right(void) {
    ++calls_b;
    return f32;
}

int main(void) {
    f32 = __builtin_complex(0.0f, -0.0f);
    f64 = __builtin_complex(-0.0, 0.0);
    f80 = __builtin_complex(0.0L, -0.0L);
    if (f32 != f64 || !(f80 == f32) || !(0 == f64))
        return 1;
    if (left() != right() || calls_a != 1 || calls_b != 1)
        return 2;

    _Complex double z = __builtin_complex(3.0, 4.0);
    if (z == 3 || !(z != 3.0L) || z != __builtin_complex(3.0f, 4.0f))
        return 3;
    f32 = 16777216.0f;
    if (f32 != 16777217 || f32 == 16777217.0)
        return 4;

    double n = __builtin_nan("");
    f64 = __builtin_complex(1.0, n);
    if (f64 == f64 || !(f64 != f64) || f64 == 1)
        return 5;
    f64 = __builtin_complex(n, 0.0);
    if (f64 == 0 || !(0 != f64))
        return 6;
    f80 = __builtin_complex(__builtin_nanl(""), 0.0L);
    if (f80 == f80 || !(f80 != f80))
        return 7;
    return 0;
}
