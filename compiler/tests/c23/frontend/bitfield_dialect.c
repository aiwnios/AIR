/* Compile with and without -funsigned-bitfields. */
typedef int Plain;
typedef signed int Explicit;
typedef Explicit ExplicitAlias;
typedef _BitInt(22) SignedBits;
typedef unsigned _BitInt(22) UnsignedBits;
enum Fixed : signed short { MinusOne = -1 };

struct Mixed {
    Plain plain : 3, ordinary;
    ExplicitAlias explicit : 3;
    typeof(Explicit) derived : 3;
    char plain_char : 3;
    signed char signed_char : 3;
    unsigned fixed_unsigned : 3;
    SignedBits signed_bits : 7;
    UnsignedBits unsigned_bits : 7;
    enum Fixed fixed_enum : 3;
    unsigned full : 32;
    unsigned long narrow_long : 31;
};

static volatile struct Mixed global = {.plain = -1, .ordinary = -1};

static int compare_layout_tag(void) {
    struct Effective { int p : 3; char c : 3; } a = {.p = 1, .c = 2};
#if EXPECT_BITFIELD_UNSIGNED
    {
        struct Effective { unsigned p : 3; unsigned char c : 3; } b = a;
        return b.p + b.c;
    }
#else
    return a.p + a.c;
#endif
}

int main(void) {
    static_assert(_Generic(+global.plain, int : 1, default : 0));
    static_assert(_Generic(+global.fixed_unsigned, int : 1, default : 0));
    static_assert(_Generic(+global.full, unsigned int : 1, default : 0));
    static_assert(_Generic(+global.narrow_long, int : 1, default : 0));
    if (global.plain != (EXPECT_BITFIELD_UNSIGNED ? 7 : -1) || global.ordinary != -1)
        return 1;
    volatile int minus_one = -1;
    global.plain = global.explicit = global.signed_char = minus_one;
    global.plain_char = global.derived = global.fixed_unsigned = minus_one;
    global.signed_bits = global.unsigned_bits = -64;
    global.fixed_enum = MinusOne;
    if (global.plain != (EXPECT_BITFIELD_UNSIGNED ? 7 : -1) ||
        global.explicit != -1 || global.ordinary != -1 ||
        global.derived != (EXPECT_BITFIELD_UNSIGNED ? 7 : -1) ||
        global.plain_char != (EXPECT_BITFIELD_UNSIGNED || CHAR_UNSIGNED ? 7 : -1) ||
        global.signed_char != -1 || global.fixed_unsigned != 7 ||
        global.signed_bits != -64 || global.unsigned_bits != 64 || global.fixed_enum != -1)
        return 2;
    if (!(global.fixed_unsigned > minus_one))
        return 3;
    return compare_layout_tag() != 3;
}
