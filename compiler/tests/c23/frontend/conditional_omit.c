static int n;
static int pick(int x) { ++n; return x; }
static int fallback(void) { n += 100; return 13; }
static int a[2], b;
static const int *fallback_ptr(void) { n += 100; return &b; }

static_assert(_Generic((short)1 ?: 2U, unsigned int: 1, default: 0));
static_assert(_Generic((int *)0 ?: (const int *)0, const int *: 1, default: 0));
static_assert(_Generic((int *)0 ?: 0, int *: 1, default: 0));
static_assert(_Generic(1 ?: 2.0, double: 1, default: 0));

int main(void) {
    if ((pick(9) ?: fallback()) != 9 || n != 1) return 1;
    if ((pick(0) ?: fallback()) != 13 || n != 102) return 2;
    if ((0 ?: pick(0) ?: fallback()) != 13 || n != 203) return 3;
    int x = 2;
    if ((x++ ?: fallback()) != 2 || x != 3 || n != 203) return 4;
    x = 0;
    if ((x++ ?: fallback()) != 13 || x != 1 || n != 303) return 5;
    volatile int v = 7;
    if ((v ?: fallback()) != 7 || n != 303) return 6;
    int *p = a;
    if ((p++ ?: fallback_ptr()) != a || p != a + 1 || n != 303) return 7;
    p = 0;
    if ((p ?: fallback_ptr()) != &b || n != 403) return 8;
    unsigned long wide = 1UL << 40;
    if ((wide ?: 0.5) != 1099511627776.0) return 9;
    signed char negative = -1;
    if ((negative ?: 0UL) != ~0UL) return 10;
    double d = -0.0;
    if ((d ?: 0.25) != 0.25) return 11;
    d = -12.0;
    if ((d ?: 0.25) != -12.0) return 12;
    return 0;
}
