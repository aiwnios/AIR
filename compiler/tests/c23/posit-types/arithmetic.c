/* Deliberately use the raw public names for these ordinary uint wrappers.
   This must not capture the private compiler calls and recurse. */
#include "air/posit.h"

#define ARITHMETIC(bits, name, op)                                          \
    uint##bits##_t air_posit##bits##_##name(uint##bits##_t a, uint##bits##_t b) { \
        _Posit##bits x = __builtin_air_posit##bits##_from_bits(a);            \
        _Posit##bits y = __builtin_air_posit##bits##_from_bits(b);            \
        return __builtin_air_posit##bits##_to_bits(x op y);                 \
    }
ARITHMETIC(32, add, +)
ARITHMETIC(32, sub, -)
ARITHMETIC(32, mul, *)
ARITHMETIC(32, div, /)
ARITHMETIC(64, add, +)
ARITHMETIC(64, sub, -)
ARITHMETIC(64, mul, *)
ARITHMETIC(64, div, /)

#define UNARY(bits, name, op)                                                        \
    uint##bits##_t posit##bits##_##name(uint##bits##_t a) {                           \
        volatile _Posit##bits x = __builtin_air_posit##bits##_from_bits(a);           \
        return __builtin_air_posit##bits##_to_bits(op x);                            \
    }
UNARY(32, plus, +)
UNARY(32, neg, -)
UNARY(64, plus, +)
UNARY(64, neg, -)

#define CMP_BRIDGE(bits, name, op)                                               \
    int posit##bits##_##name(uint##bits##_t a, uint##bits##_t b) {                \
        volatile _Posit##bits x = __builtin_air_posit##bits##_from_bits(a);      \
        volatile _Posit##bits y = __builtin_air_posit##bits##_from_bits(b);      \
        return x op y;                                                         \
    }
CMP_BRIDGE(32, eq, ==)
CMP_BRIDGE(32, ne, !=)
CMP_BRIDGE(64, eq, ==)
CMP_BRIDGE(64, ne, !=)
CMP_BRIDGE(32, lt, <)
CMP_BRIDGE(32, le, <=)
CMP_BRIDGE(32, gt, >)
CMP_BRIDGE(32, ge, >=)
CMP_BRIDGE(64, lt, <)
CMP_BRIDGE(64, le, <=)
CMP_BRIDGE(64, gt, >)
CMP_BRIDGE(64, ge, >=)

/* Exercise a rounded result carried through a real private typed call,
   ordered comparisons, then a different TU's ordinary integer ABI. */
#define CHAIN(bits)                                                             \
    __attribute__((noinline))                                                  \
    static _Posit##bits positive_or_negative_div##bits(_Posit##bits a,         \
                                                       _Posit##bits b) {        \
        return -(+a / b);                                                      \
    }                                                                         \
    uint##bits##_t posit##bits##_chain(uint##bits##_t a, uint##bits##_t b,       \
                                       uint##bits##_t limit, unsigned *pred) { \
        _Posit##bits q=positive_or_negative_div##bits(                         \
            __builtin_air_posit##bits##_from_bits(a),                          \
            __builtin_air_posit##bits##_from_bits(b));                         \
        volatile _Posit##bits r=__builtin_air_posit##bits##_from_bits(limit);   \
        *pred=(unsigned)(q==r)+2u*(unsigned)(q<r)+4u*(unsigned)(q>=r);           \
        return __builtin_air_posit##bits##_to_bits(q);                         \
    }
CHAIN(32)
CHAIN(64)

int posit_constant_comparison(void) {
    return (__builtin_air_posit32_from_bits(UINT32_C(0x80000000)) ==
            __builtin_air_posit32_from_bits(UINT32_C(0x80000000))) +
           2 * (__builtin_air_posit64_from_bits(UINT64_C(0x8000000000000000)) !=
                __builtin_air_posit64_from_bits(UINT64_C(0x8000000000000000))) +
           4 * (__builtin_air_posit64_from_bits(0ul) ==
                __builtin_air_posit64_from_bits(0ul)) +
           8 * (__builtin_air_posit32_from_bits(UINT32_C(0x80000000)) !=
                __builtin_air_posit32_from_bits(0u)) +
           16 * (__builtin_air_posit32_from_bits(UINT32_C(0x80000000)) <
                 __builtin_air_posit32_from_bits(UINT32_C(0x80000001))) +
           32 * (__builtin_air_posit64_from_bits(0ul) >
                 __builtin_air_posit64_from_bits(UINT64_C(0xffffffffffffffff)));
}

static int calls;
static _Posit64 next_value(uint64_t u) {
    ++calls;
    return __builtin_air_posit64_from_bits(u);
}

/* Cover operator precedence, compound reads/writes and no duplicate
   argument evaluation, without assuming the order of the operands of +. */
int posit_arithmetic_controls(void) {
    static_assert(_Generic(__builtin_air_posit64_from_bits(0ul)+
                           __builtin_air_posit64_from_bits(0ul), _Posit64: 1) == 1);
    const uint64_t one = UINT64_C(0x4000000000000000);
    const uint64_t two = UINT64_C(0x4800000000000000);
    const uint64_t three = UINT64_C(0x4c00000000000000);
    volatile _Posit64 sum = next_value(one);
    sum += next_value(one);
    sum *= next_value(two);
    sum -= next_value(one);
    if (calls!=4 || __builtin_air_posit64_to_bits(sum)!=three) return 1;
    _Posit64 prec = next_value(one) + next_value(one) * next_value(two);
    if (calls!=7 || __builtin_air_posit64_to_bits(prec)!=three) return 2;
    (void)(0 ? next_value(two) + next_value(one) : next_value(one));
    if (calls!=8) return 3;
    sum /= next_value(two);
    if (calls!=9 || __builtin_air_posit64_to_bits(sum)!=UINT64_C(0x4400000000000000)) return 4;
    _Posit64 q=next_value(one)/next_value(two)+next_value(one);
    if (calls!=12 || __builtin_air_posit64_to_bits(q)!=UINT64_C(0x4400000000000000)) return 5;
    volatile _Posit32 s=__builtin_air_posit32_from_bits(0x40000000u);
    s/=__builtin_air_posit32_from_bits(0u);
    if (__builtin_air_posit32_to_bits(s)!=0x80000000u) return 6;
    static_assert(_Generic(+s, _Posit32: 1) == 1);
    static_assert(_Generic(-sum, _Posit64: 1) == 1);
    if (__builtin_air_posit64_to_bits(+next_value(one))!=one || calls!=13) return 7;
    if (__builtin_air_posit64_to_bits(-next_value(one))!=UINT64_C(0xc000000000000000) ||
        calls!=14) return 8;
    static_assert(_Generic(s==s, int: 1) == 1);
    static_assert(_Generic(sum!=sum, int: 1) == 1);
    const uint64_t nar=UINT64_C(0x8000000000000000);
    if (!(next_value(nar)==next_value(nar)) || calls!=16) return 9;
    if (!(next_value(one)!=next_value(nar)) || calls!=18) return 10;
    if (posit_constant_comparison()!=61) return 11;
    static_assert(_Generic(s<s, int: 1) == 1);
    static_assert(_Generic(sum>=sum, int: 1) == 1);
    if (!(next_value(nar)<next_value(one)) || calls!=20) return 12;
    if (!(next_value(one)>=next_value(nar)) || calls!=22) return 13;
    /* Identities resolved in AIR still evaluate their operands once. */
    _Posit64 zero64=__builtin_air_posit64_from_bits(0ul);
    _Posit64 one64=__builtin_air_posit64_from_bits(one);
    if (__builtin_air_posit64_to_bits(next_value(one)+zero64)!=one || calls!=23) return 14;
    if (__builtin_air_posit64_to_bits(next_value(one)*one64)!=one || calls!=24) return 15;
    if (__builtin_air_posit64_to_bits(next_value(one)/one64)!=one || calls!=25) return 16;
    if (__builtin_air_posit64_to_bits(-(-next_value(one)))!=one || calls!=26) return 17;
    if (__builtin_air_posit64_to_bits(next_value(one)*zero64)!=0 || calls!=27) return 18;
    if (__builtin_air_posit64_to_bits(next_value(one)+
        __builtin_air_posit64_from_bits(nar))!=nar || calls!=28) return 19;
    if (__builtin_air_posit64_to_bits(next_value(one)/zero64)!=nar || calls!=29) return 20;
    return 0;
}
