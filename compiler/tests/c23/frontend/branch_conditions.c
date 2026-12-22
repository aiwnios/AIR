/* Branch-only and value contexts evaluate exactly the same selected operands. */
static volatile unsigned trace;
static volatile int x, y, z;
static unsigned cleanups;

static int step(unsigned id, int value) {
    trace = 10 * trace + id;
    return value;
}

static void record_cleanup(int *value) {
    cleanups = 10 * cleanups + *value;
}

int only_branch(void) {
    if (x || y || z)
        return 19;
    return 37;
}

int as_value(void) {
    return x || y || z;
}

static int omitted_middle(int value) {
    return step(1, value) ?: step(2, 7);
}

int main(void) {
    if (step(1, 0) && step(9, 1))
        return 1;
    if (trace != 1)
        return 2;

    trace = 0;
    if (!(step(1, -3) && (step(2, 0) || step(3, 5))) || trace != 123)
        return 3;
    if ((step(4, 1) || step(9, 0)) && (step(5, 0), step(6, 0)))
        return 4;
    if (trace != 123456)
        return 5;

    trace = 0;
    int normal = (step(1, 0) || step(2, 17) || step(9, -1)) + 3;
    if (normal != 4 || trace != 12)
        return 6;
    trace = 0;
    if (omitted_middle(49) != 49 || trace != 1)
        return 7;
    trace = 0;
    if (omitted_middle(0) != 7 || trace != 12)
        return 8;
    trace = 0;
    if ((unsigned char)step(1, 256) || step(2, 0) || trace != 12)
        return 9;

    x = y = 0;
    z = -93;
    if (only_branch() != 19 || as_value() != 1)
        return 10;
    z = 0;
    if (only_branch() != 37 || as_value() != 0)
        return 11;

    volatile double negzero = -0.0, quiet_nan = __builtin_nan("");
    volatile long double wide_nan = (long double)__builtin_nan("");
    trace = 0;
    if (negzero || !(quiet_nan && step(1, 1)) || !(wide_nan || step(9, 0)))
        return 12;
    if (quiet_nan < 1.0 || !(quiet_nan != 1.0) || trace != 1)
        return 13;
    if (wide_nan >= 1.0L || !(wide_nan != 1.0L))
        return 14;

    volatile double _Complex complex_zero = __builtin_complex(0.0, -0.0);
    volatile double _Complex complex_nonzero = __builtin_complex(0.0, 1.0);
    if (!(complex_zero == 0.0 && complex_nonzero != 0.0))
        return 15;

    trace = 0;
    for (int i = 0; i < 4 && step(i + 1, 1); ++i) {
        int n = i + 1;
        int array[n];
        int guard __attribute__((cleanup(record_cleanup))) = n;
        array[n - 1] = guard;
        if (i == 1 && array[1] == 2)
            continue;
        if (i == 2 && array[n - 1] == 3)
            break;
    }
    if (trace != 123 || cleanups != 123)
        return 16;

    trace = 0;
    int n = 0;
    do {
        ++n;
    } while (n < 4 && (step(n, n == 1) || step(n + 2, 0)));
    if (n != 2 || trace != 124)
        return 17;
    trace = 0;
    n = 0;
    while (((++n, step(n, n)) < 3) && !step(4, 0))
        ;
    if (n != 3 || trace != 14243)
        return 18;

    /* Proven false still evaluates the nonconstant left operand. */
    trace = 0;
    if ((step(1, 1) && 0) && step(9, 1))
        return 19;
    if (trace != 1)
        return 20;

    /* A skipped GNU statement expression captures no VLA or cleanup. */
    trace = cleanups = 0;
    if (step(1, 0) && ({
        int count = step(9, 2), values[count];
        int guard __attribute__((cleanup(record_cleanup))) = 9;
        values[0] = guard;
        values[0];
    }))
        return 21;
    if (trace != 1 || cleanups != 0)
        return 22;
    trace = 0;
    if (!(step(1, 1) && ({
        int count = step(2, 2), values[count];
        int guard __attribute__((cleanup(record_cleanup))) = 8;
        values[0] = guard;
        values[0];
    })))
        return 23;
    if (trace != 12 || cleanups != 8)
        return 24;
    return 0;
}
