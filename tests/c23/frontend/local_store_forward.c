static volatile int io;

int scan_local(const unsigned char *s, unsigned n) {
    int c, sum = 0;
    for (unsigned i = 0; i < n; ++i) {
        c = s[i];
        switch (c) {
        case 1: sum += 11; break;
        case 6: sum += 13; break;
        case 12: sum += c; break;
        case 15: sum += 17; break;
        default: sum -= c; break;
        }
    }
    return sum;
}

static int narrowed(int x, unsigned u) {
    signed char a = x;
    unsigned short b = u;
    int result = 0;
    for (int i = 0; i < 2; i++) {
        a = a - 1;
        if (a < 0) result += a;
        b = b + 1;
        if (b < 30) result -= b;
    }
    return result;
}

static __attribute__((noinline)) void mutate(int *p) { *p = -18; }
static int escaping(void) {
    int x = 7;
    int *p = &x;
    mutate(p);
    if (x != -18) return 1;
    unsigned char *first = (unsigned char *)p;
    *first = 0x54;
    if (*first != 0x54) return 2;
    x = 21;
    __asm__ volatile ("incl %0" : "+m"(x) : : "cc");
    return x != 22;
}

static int volatile_atomic(int a) {
    volatile int v = a;
    _Atomic int w = a;
    v = v + 1;
    w = v + 3;
    io = w;
    return v + w;
}

static int joining(int a, int b, int choose) {
    int x = a;
    if (choose) x = b;
    return x;
}

int main(void) {
    const unsigned char sample[] = {1, 6, 12, 15, 2, 255};
    if (scan_local(sample, 6) != -204) return 1;
    if (narrowed(255, 65535) != -6) return 2;
    if (escaping()) return 3;
    if (volatile_atomic(7) != 19 || io != 11) return 4;
    if (joining(7, 9, 0) != 7 || joining(7, 9, 1) != 9) return 5;
    return 0;
}
