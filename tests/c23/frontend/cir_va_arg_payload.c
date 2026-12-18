/* Keep rare __builtin_va_arg type metadata intact through mixed CIR and the x87 copy. */

struct Pair { int tag; double value; };

static int check(int mode, ...)
{
    __builtin_va_list ap, copy;
    __builtin_va_start(ap, mode);
    int prefix = __builtin_va_arg(ap, int);
    __builtin_va_copy(copy, ap);
    long double x = __builtin_va_arg(ap, long double);
    double y = __builtin_va_arg(ap, double);
    struct Pair p = __builtin_va_arg(ap, struct Pair);
    unsigned __int128 z = __builtin_va_arg(ap, unsigned __int128);
    long double from_copy = __builtin_va_arg(copy, long double);
    __builtin_va_end(copy);
    __builtin_va_end(ap);

    __asm__ volatile ("addl $1, %0" : "+r"(prefix) : : "cc");
    if (prefix != 8 || x != 1.0L + 0x1p-60L || from_copy != x ||
        y != 5.25 || p.tag != 11 || p.value != 2.5 ||
        z != (((unsigned __int128)5 << 100) | 77))
        return 1;
    switch (mode) {
    case 2 ... 4: return 0;
    case 8: return 2;
    default: return 3;
    }
}

int main(void)
{
    struct Pair p = {11, 2.5};
    return check(3, 7, 1.0L + 0x1p-60L, 5.25, p,
                 ((unsigned __int128)5 << 100) | 77);
}
