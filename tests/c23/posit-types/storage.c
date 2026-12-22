/* Compile with native AIRcc, not the C compiler used to bootstrap AIRcc. */
#if !__has_builtin(__builtin_air_posit32_from_bits) || !__has_builtin(__builtin_air_posit64_to_bits)
#error native posit builtins are not advertised
#endif

typedef _Posit32 P32;
typedef _Posit64 P64;
static_assert(sizeof(P32)==4 && alignof(P32)==4);
static_assert(sizeof(P64)==8 && alignof(P64)==8);
static_assert(__builtin_types_compatible_p(P32, _Posit32));
static_assert(!__builtin_types_compatible_p(P32, P64));
static_assert(!__builtin_types_compatible_p(P32, unsigned));
static_assert(!__builtin_types_compatible_p(P32, float));
static_assert(!__builtin_types_compatible_p(P64, unsigned long));
static_assert(!__builtin_types_compatible_p(P64, double));
static_assert(_Generic(__builtin_air_posit32_from_bits(0u), P32: 1, P64: 2, unsigned: 3, float: 4) == 1);
static_assert(_Generic(__builtin_air_posit64_from_bits(0ul), P64: 1, P32: 2, unsigned long: 3, double: 4) == 1);

static P32 __attribute__((noinline))
pick32(unsigned control, P32 a, P32 b, P32 c, P32 d, P32 e, P32 f, P32 g, P32 h) {
    switch (control & 7) {
    case 0: return a; case 1: return b; case 2: return c; case 3: return d;
    case 4: return e; case 5: return f; case 6: return g; default: return h;
    }
}

static P64 __attribute__((noinline))
pick64(unsigned control, P32 a, double f, const P64 b, P64 c, P64 d, P64 e, P64 g, P64 h) {
    if (f!=2.25 || __builtin_air_posit32_to_bits(a)!=0x40000000u)
        return __builtin_air_posit64_from_bits(0x8000000000000000ul);
    return control&1 ? h : b;
}

static unsigned opt32(unsigned v) {
    auto x = __builtin_air_posit32_from_bits(v);
    P32 y = {};
    const volatile P32 z = (P32)x;
    y = z;
    (void)y;
    return __builtin_air_posit32_to_bits(y);
}

int main(void) {
    unsigned long bounds[] = {0ul, 1ul, ~0ul, 0x7ffffffffffffffful, 0x8000000000000000ul,
                             0x4000000000000000ul, 0xc000000000000000ul};
    for (unsigned j=0; j<sizeof(bounds)/sizeof(*bounds); ++j) {
        const volatile P64 edge = __builtin_air_posit64_from_bits(bounds[j]);
        if (__builtin_air_posit64_to_bits(edge)!=bounds[j]) return 5;
    }
    unsigned x = 1u;
    unsigned long y = 1ul;
    for (unsigned i=0; i!=4096; ++i) {
        x = x * 1664525u + 1013904223u;
        y = y * 6364136223846793005ul + 1442695040888963407ul;
        if (opt32(x)!=x) return 1;
        P32 a = __builtin_air_posit32_from_bits(x);
        P32 b = __builtin_air_posit32_from_bits(~x);
        P32 c = __builtin_air_posit32_from_bits(x^0x80000000u);
        P32 d = __builtin_air_posit32_from_bits(0u);
        P32 e = __builtin_air_posit32_from_bits(0x80000000u);
        P32 f = __builtin_air_posit32_from_bits(0xc0000000u);
        P32 g = __builtin_air_posit32_from_bits(0x7fffffffu);
        P32 h = __builtin_air_posit32_from_bits(1u);
        unsigned want[] = {x,~x,x^0x80000000u,0u,0x80000000u,0xc0000000u,0x7fffffffu,1u};
        if (__builtin_air_posit32_to_bits(pick32(i,a,b,c,d,e,f,g,h))!=want[i&7])
            return 2;
        P32 one = __builtin_air_posit32_from_bits(0x40000000u);
        P64 hi = __builtin_air_posit64_from_bits(y);
        P64 lo = __builtin_air_posit64_from_bits(~y);
        P64 r = pick64(i,one,2.25,hi,hi,hi,lo,lo,lo);
        if (__builtin_air_posit64_to_bits(r)!=((i&1)?~y:y))
            return 3;
        if (__builtin_air_posit64_to_bits((i&1)?hi:lo)!=((i&1)?y:~y))
            return 4;
    }
    return 0;
}
