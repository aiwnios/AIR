static_assert(_Generic((char)0, char: 1, signed char: 0, unsigned char: 0));
static_assert(_Generic((signed char)0, char: 0, signed char: 1, unsigned char: 0));
static_assert(_Generic((unsigned char)0, char: 0, signed char: 0, unsigned char: 1));
static_assert(_Generic((long)0, long: 1, long long: 0));
static_assert(_Generic(0ll, int: 0, long: 0, long long: 1));
static_assert(_Generic(0uLL, unsigned long: 0, unsigned long long: 1));
static_assert(_Generic(0x8000000000000000LL, unsigned long: 0, unsigned long long: 1));
static_assert(_Generic(5LL + 1U, long long: 1, unsigned long long: 0));
static_assert(_Generic(1LL + 1UL, long long: 0, unsigned long long: 1));
static_assert(_Generic(1UL + 1LL, long long: 0, unsigned long long: 1));
static_assert(_Generic(1LL + 1ULL, long long: 0, unsigned long long: 1));
static_assert(_Generic((unsigned _BitInt(64))0 + 1LL, unsigned long long: 1, unsigned _BitInt(64): 0));

static_assert(_Generic(~(unsigned char)0, int: 1, unsigned char: 0));
static_assert(_Generic((short)1 << 8, int: 1, short: 0));
static_assert(_Generic(+(signed char)1, int: 1, signed char: 0));
static_assert(_Generic(-(signed char)1, int: 1, signed char: 0));

int main(void) {
    volatile long long x = -7;
    volatile unsigned long y = 2;
    return (x + y) != 0xfffffffffffffffbULL;
}
