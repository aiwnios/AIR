/* C99 scalar truth is independent of which complex component is nonzero. */
static _Bool static_yes = (_Bool)(_Complex double)1.0;
static _Bool static_no = (_Bool)(_Complex double)-0.0;
static int static_cond = (_Complex double)1.0 ? 21 : 1;
static int *static_ptr = (_Complex double)1.0 ? &static_cond : 0;

static volatile unsigned trace;
static volatile float _Complex single_zero;
static volatile double _Complex values[2];

static double _Complex read_value(unsigned id, unsigned i) {
    trace = 10 * trace + id;
    return values[i];
}
static _Bool bool_argument(_Bool value) {
    return value;
}

int complex_truth_reads(void) {
    if (single_zero)
        return 7;
    return 0;
}

int main(void) {
    if (!static_yes || static_no || static_cond != 21 || static_ptr != &static_cond)
        return 1;

    single_zero = __builtin_complex(-0.0f, 0.0f);
    if (complex_truth_reads())
        return 2;
    if (!(!single_zero && !(_Bool)single_zero))
        return 3;
    values[0] = __builtin_complex(0.0, -0.0);
    values[1] = __builtin_complex(0.0, 3.5);
    _Bool from_imaginary = values[1], from_zero = values[0];
    if (!from_imaginary || from_zero || !bool_argument(values[1]) || bool_argument(values[0]))
        return 4;
    if ((values[0] ? 1 : 0) || !(values[1] ? 1 : 0))
        return 5;

    if (read_value(1, 0) && read_value(9, 1))
        return 6;
    if (trace != 1)
        return 7;
    trace = 0;
    if (!(read_value(2, 1) || read_value(9, 0)))
        return 8;
    if (trace != 2)
        return 9;
    trace = 0;
    int logical_value = read_value(3, 0) || read_value(4, 1);
    if (logical_value != 1 || trace != 34)
        return 10;

    unsigned i = 0;
    while (values[1 - i])
        ++i;
    if (i != 1)
        return 11;

    volatile long double _Complex wide = __builtin_complex(-0.0L, (long double)__builtin_nan(""));
    if (!wide || !(_Bool)wide)
        return 12;
    wide = __builtin_complex(0.0L, -0.0L);
    if (wide || (_Bool)wide)
        return 13;
    return 0;
}
