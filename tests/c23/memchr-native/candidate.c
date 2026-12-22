#if !__has_builtin(__builtin_memchr)
#error missing __builtin_memchr
#endif

typedef __SIZE_TYPE__ Size;
typedef unsigned char Byte;
static_assert(_Generic(__builtin_memchr((const void *)0, 0, 0), void *: 1, default: 0));

void *search_bytes(const void *p, int c, Size n) {
    return __builtin_memchr(p, c, n);
}

const Byte *literal_hit(void) {
    return __builtin_memchr("a\0\377ba", -1, 5);
}
const Byte *literal_first(void) {
    return __builtin_memchr("xabac", 'a', 5);
}
const Byte *literal_nul(void) {
    return __builtin_memchr("abc", 0, sizeof "abc");
}
void *literal_miss(void) {
    return __builtin_memchr("xax", 'a', 1);
}
void *literal_empty(void) {
    return __builtin_memchr("xax", 'x', 0);
}

static unsigned np, nc, nn;
static const void *eval_p(const void *p) { ++np; return p; }
static int eval_c(void) { ++nc; return 0x174; }
static Size eval_n(Size n) { ++nn; return n; }
int search_effects(const void *p, Size n, const void *expected) {
    np = nc = nn = 0;
    void *result = __builtin_memchr(eval_p(p), eval_c(), eval_n(n));
    return result == expected && np == 1 && nc == 1 && nn == 1;
}
int search_const_zero_effects(const void *p) {
    np = nc = 0;
    void *result = __builtin_memchr(eval_p(p), eval_c(), 0);
    return result == 0 && np == 1 && nc == 1;
}
