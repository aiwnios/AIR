#!/usr/bin/env python3
"""Comprehensive C23 / SysV ABI / Codegen differential stress suite for aircc.

Generates deterministic hand-crafted edge-case matrices and seeded randomized
multi-TU C programs, compiles them with reference compilers (gcc/clang) and
aircc (-O0 and -O2) in both single-TU and cross-TU ABI interoperability modes,
and verifies 100% bit-exact stdout and exit-code parity.
"""

from __future__ import annotations

import argparse
from dataclasses import dataclass
import pathlib
import random
import shutil
import subprocess
import sys
import tempfile


@dataclass(frozen=True)
class MultiTuCase:
    name: str
    category: str
    header: str
    callee: str
    caller: str


@dataclass(frozen=True)
class SingleTuCase:
    name: str
    category: str
    source: str


COMMON_MACROS = """\
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <stddef.h>
#include <stdarg.h>

static inline uint32_t f32_bits(float v) {
    uint32_t u = 0;
    memcpy(&u, &v, sizeof(u));
    return u;
}

static inline uint64_t f64_bits(double v) {
    uint64_t u = 0;
    memcpy(&u, &v, sizeof(u));
    return u;
}

static inline void dump_u128(const char *tag, unsigned __int128 v) {
    uint64_t lo = (uint64_t)v;
    uint64_t hi = (uint64_t)(v >> 64);
    printf("%s:%016llx_%016llx\\n", tag,
           (unsigned long long)hi, (unsigned long long)lo);
}
"""


def build_int_fp_case() -> MultiTuCase:
    header = COMMON_MACROS + """\
typedef struct {
    _Bool b;
    signed char sc;
    unsigned char uc;
    short ss;
    unsigned short us;
    int si;
    unsigned int ui;
    long sl;
    unsigned long ul;
    long long sll;
    unsigned long long ull;
    __int128 s128;
    unsigned __int128 u128;
    float f;
    double d;
} AllScalars;

_Bool abi_bool(_Bool x, signed char sc, unsigned short us, int k);
signed char abi_schar(signed char a, unsigned char b, short c, unsigned short d);
unsigned short abi_ushort(unsigned long raw, _Bool flip);
__int128 abi_i128(__int128 a, unsigned __int128 b, __int128 c, unsigned __int128 d,
                  int shift, double df, float ff);
AllScalars abi_mix_all(_Bool b, signed char sc, unsigned char uc,
                       short ss, unsigned short us, int si, unsigned int ui,
                       long sl, unsigned long ul, long long sll,
                       unsigned long long ull, __int128 s128,
                       unsigned __int128 u128, float f, double d);
"""
    callee = """\
#include "case.h"

_Bool abi_bool(_Bool x, signed char sc, unsigned short us, int k) {
    return (x ^ (sc < 0)) || ((us & 1) && (k != 0));
}

signed char abi_schar(signed char a, unsigned char b, short c, unsigned short d) {
    int sum = (int)a * 3 - (int)b + (c >> 3) - (int)(d & 0xffu);
    return (signed char)sum;
}

unsigned short abi_ushort(unsigned long raw, _Bool flip) {
    unsigned short v = (unsigned short)(raw ^ (flip ? 0xdeadbeef12345678ul : 0x1122334455667788ul));
    return (unsigned short)((v << 3) | (v >> 13));
}

__int128 abi_i128(__int128 a, unsigned __int128 b, __int128 c, unsigned __int128 d,
                  int shift, double df, float ff) {
    unsigned sh = (unsigned)shift & 127u;
    unsigned __int128 ua = (unsigned __int128)a;
    unsigned __int128 uc = (unsigned __int128)c;
    unsigned __int128 r = (ua << sh) ^ (b >> (sh & 63u));
    r += (uc * (d | 1u)) - (unsigned __int128)(int64_t)df + (unsigned __int128)(uint32_t)ff;
    if (a < 0) {
        __int128 q = a / (c ? c : 1);
        __int128 rem = a % (c ? c : 1);
        r ^= (unsigned __int128)(q - rem);
    }
    return (__int128)r;
}

AllScalars abi_mix_all(_Bool b, signed char sc, unsigned char uc,
                       short ss, unsigned short us, int si, unsigned int ui,
                       long sl, unsigned long ul, long long sll,
                       unsigned long long ull, __int128 s128,
                       unsigned __int128 u128, float f, double d) {
    AllScalars out;
    out.b = !b;
    out.sc = (signed char)(sc + uc - 17);
    out.uc = (unsigned char)(uc ^ (unsigned char)ss);
    out.ss = (short)(ss - (short)us);
    out.us = (unsigned short)(us + (unsigned short)si);
    out.si = si ^ (int)ui;
    out.ui = ui + (unsigned int)sl;
    out.sl = sl - (long)ul;
    out.ul = ul ^ (unsigned long)sll;
    out.sll = sll + (long long)(ull >> 7);
    out.ull = ull * 1315423911ull + (unsigned long long)out.ul;
    out.s128 = s128 + (__int128)(long long)d - (__int128)(int)f;
    out.u128 = u128 ^ ((unsigned __int128)out.ull << 33);
    out.f = (float)(f * -1.5f + (float)sc + (float)(ul & 0xfffful));
    out.d = d / 3.0 + (double)ull - (double)sll + (double)s128;
    return out;
}
"""
    caller = """\
#include "case.h"

int main(void) {
    /* Narrow return & param edge cases */
    for (int i = -3; i <= 3; ++i) {
        _Bool b = abi_bool(i != 0, (signed char)(i * 40), (unsigned short)(0xfff0 + i), i);
        signed char sc = abi_schar((signed char)(-128 + i * 19), (unsigned char)(200 + i),
                                   (short)(-30000 + i * 7), (unsigned short)(65500 + i));
        unsigned short us = abi_ushort(0xfedcba9876543210ul + (unsigned long)i * 0x12345ul, (i & 1) != 0);
        printf("narrow:%d:%d:%d:%u\\n", i, (int)b, (int)sc, (unsigned)us);
    }

    /* __int128 arithmetic, shifts, signed/unsigned division, float/double casts */
    const __int128 svals[4] = {
        ((__int128)-1 << 100) | 0x123456789abcdef1LL,
        ((__int128)0x7fffffffffffffffLL << 64) | 0xffffffffffffffffULL,
        (__int128)-987654321012345678LL,
        (__int128)0,
    };
    const unsigned __int128 uvals[4] = {
        ((unsigned __int128)0xfedcba9876543210ULL << 64) | 0x0123456789abcdefULL,
        ((unsigned __int128)1ULL << 127) | 1ULL,
        (unsigned __int128)0xffffffffffffffffULL,
        (unsigned __int128)42ULL,
    };
    const int shifts[5] = {0, 1, 63, 64, 127};
    for (int i = 0; i < 4; ++i) {
        for (int s = 0; s < 5; ++s) {
            __int128 r = abi_i128(svals[i], uvals[(i + 1) & 3],
                                  svals[(i + 2) & 3] | 3, uvals[(i + 3) & 3],
                                  shifts[s], -12345.625 * (i + 1), 3.25f * (s + 1));
            dump_u128("i128", (unsigned __int128)r);
        }
    }

    /* Float/Double edge bits (-0.0, +0.0, subnormal, inf, uint64_t >= 2^63) */
    volatile double d_neg0 = -0.0;
    volatile double d_pos0 = +0.0;
    volatile float f_neg0 = -0.0f;
    volatile float f_sub = 0x1.0p-140f;
    volatile double d_sub = 0x1.0p-1050;
    volatile uint64_t u64_hi = 0x923456789abcdef0ULL;
    volatile int64_t s64_lo = -0x7123456789abcdefLL;
    double from_u64 = (double)u64_hi;
    float ffrom_u64 = (float)u64_hi;
    double from_s64 = (double)s64_lo;
    uint64_t back_u64 = (uint64_t)from_u64;
    int64_t back_s64 = (int64_t)from_s64;
    printf("fpbits:%08x:%016llx:%016llx:%08x:%016llx\\n",
           f32_bits(f_neg0),
           (unsigned long long)f64_bits(d_neg0),
           (unsigned long long)f64_bits(d_pos0),
           f32_bits(f_sub),
           (unsigned long long)f64_bits(d_sub));
    printf("fpconv:%016llx:%08x:%016llx:%016llx:%016llx\\n",
           (unsigned long long)f64_bits(from_u64),
           f32_bits(ffrom_u64),
           (unsigned long long)f64_bits(from_s64),
           (unsigned long long)back_u64,
           (unsigned long long)back_s64);

    AllScalars res = abi_mix_all(
        (_Bool)7, (signed char)-119, (unsigned char)241,
        (short)-22222, (unsigned short)55555, -123456789, 0xf1234567u,
        -0x123456789abcdef0L, 0xfedcba9876543210UL,
        -0x1122334455667788LL, 0x99aabbccddeeff00ULL,
        svals[0], uvals[0], -12.375f, 987654.125);
    printf("all:%d:%d:%u:%d:%u:%d:%u:%ld:%lu:%lld:%llu:%08x:%016llx\\n",
           (int)res.b, (int)res.sc, (unsigned)res.uc, (int)res.ss, (unsigned)res.us,
           res.si, res.ui, res.sl, res.ul, res.sll, res.ull,
           f32_bits(res.f), (unsigned long long)f64_bits(res.d));
    dump_u128("all_s128", (unsigned __int128)res.s128);
    dump_u128("all_u128", res.u128);
    return 0;
}
"""
    return MultiTuCase("int_widths_and_fp", "scalars", header, callee, caller)


def build_bitfields_case() -> MultiTuCase:
    header = COMMON_MACROS + """\
struct BfCross {
    unsigned a : 20;
    unsigned b : 20;
    unsigned : 0;
    signed int c : 15;
    unsigned int d : 18;
    signed long e : 39;
    unsigned long f : 25;
};

struct [[gnu::packed]] BfPacked {
    unsigned char tag;
    unsigned a : 5;
    signed int b : 19;
    unsigned long c : 37;
    signed long d : 13;
    unsigned : 4;
    _Bool flag : 1;
};

struct BfSmallRet {
    signed a : 5;
    unsigned b : 6;
    signed c : 11;
    unsigned d : 10;
};

struct BfCross step_bf_cross(struct BfCross x, int delta);
struct BfPacked step_bf_packed(struct BfPacked x, long delta);
struct BfSmallRet step_bf_small(struct BfSmallRet x);
"""
    callee = """\
#include "case.h"

struct BfCross step_bf_cross(struct BfCross x, int delta) {
    x.a += (unsigned)delta;
    x.b ^= 0x55555u;
    x.c -= delta * 3;
    x.d = (x.d << 1) | 1u;
    x.e += (long)x.c * 17L;
    x.f--;
    return x;
}

struct BfPacked step_bf_packed(struct BfPacked x, long delta) {
    x.tag ^= 0x5au;
    x.a += 7u;
    x.b = -x.b - (int)(delta & 0xff);
    x.c += (unsigned long)delta * 0x10001ul;
    x.d -= (long)x.a;
    x.flag = !x.flag;
    return x;
}

struct BfSmallRet step_bf_small(struct BfSmallRet x) {
    x.a--;
    x.b += 19u;
    x.c = -x.c + 3;
    x.d ^= 0x2aau;
    return x;
}
"""
    caller = """\
#include "case.h"

int main(void) {
    printf("sz:%zu:%zu:%zu:%zu:%zu:%zu\\n",
           sizeof(struct BfCross), _Alignof(struct BfCross),
           sizeof(struct BfPacked), _Alignof(struct BfPacked),
           sizeof(struct BfSmallRet), _Alignof(struct BfSmallRet));

    struct BfCross c = {0xfffffU, 0x12345U, -12345, 0x3ffffU, -0x123456789L, 0x1ffffffUL};
    for (int i = 0; i < 4; ++i) {
        c = step_bf_cross(c, i * 11 - 7);
        printf("cross:%u:%u:%d:%u:%lld:%llu\\n",
               c.a, c.b, c.c, c.d, (long long)c.e, (unsigned long long)c.f);
    }

    struct BfPacked p = {0x33u, 29u, -100001, 0x123456789UL, -2000L, 1};
    for (int i = 0; i < 4; ++i) {
        p = step_bf_packed(p, (long)i * 99999L - 12345L);
        printf("packed:%u:%u:%d:%llu:%lld:%d\\n",
               (unsigned)p.tag, p.a, p.b,
               (unsigned long long)p.c, (long long)p.d, (int)p.flag);
    }

    struct BfSmallRet s = {-16, 63u, -1024, 511u};
    for (int i = 0; i < 4; ++i) {
        s = step_bf_small(s);
        printf("small:%d:%u:%d:%u\\n", s.a, s.b, s.c, s.d);
    }
    return 0;
}
"""
    return MultiTuCase("bitfields_matrix", "bitfields", header, callee, caller)


def build_structs_sysv_case() -> MultiTuCase:
    header = COMMON_MACROS + """\
typedef struct { uint8_t b[1]; } S1;
typedef struct { uint8_t b[2]; } S2;
typedef struct { uint8_t b[3]; } S3;
typedef struct { uint8_t b[5]; } S5;
typedef struct { uint8_t b[7]; } S7;
typedef struct { uint8_t b[9]; } S9;
typedef struct { uint8_t b[13]; } S13;
typedef struct { uint8_t b[15]; } S15;
typedef struct { uint8_t b[17]; } S17;
typedef struct { uint8_t b[24]; } S24;
typedef struct { uint8_t b[33]; } S33;
typedef struct { uint64_t w[8]; } S64;

typedef struct { float a, b; } Hfa2;
typedef struct { float a, b, c; } Hfa3;
typedef struct { float a, b, c, d; } Hfa4;
typedef struct { double a, b; } Dbl2;
typedef struct { int i; double d; } IntDbl;
typedef struct { double d; int i; char c; } DblIntChar;
typedef struct { char c; float f; int i; float g; } Mixed16;
typedef struct { long a, b; } IntPair;

typedef struct {
    int tag;
    union {
        double d;
        uint64_t u;
        struct { float x, y; } f2;
    } u;
    char tail;
} NestedUnion;

typedef union {
    struct { int a; float b; } p;
    uint64_t u;
    double d;
} TopUnion;

S1 f_s1(S1 x);
S3 f_s3(S3 x);
S5 f_s5(S5 x);
S7 f_s7(S7 x);
S9 f_s9(S9 x);
S13 f_s13(S13 x);
S15 f_s15(S15 x);
S17 f_s17(S17 x);
S24 f_s24(S24 x);
S33 f_s33(S33 x);
S64 f_s64(S64 x, S17 y);

Hfa2 f_hfa2(Hfa2 a, Hfa3 b, Hfa4 c);
Hfa3 f_hfa3(Hfa3 a, int k);
Hfa4 f_hfa4(Hfa4 a, double scale);
Dbl2 f_dbl2(Dbl2 a, Dbl2 b);
IntDbl f_intdbl(IntDbl x, DblIntChar y);
DblIntChar f_dblintchar(DblIntChar x, Mixed16 y);

/* SysV register boundary spill tests:
 * 5 GPRs used -> IntPair (needs 2 GPRs) MUST go entirely on stack!
 * 7 XMMs used -> Dbl2 (needs 2 XMMs) MUST go entirely on stack! */
IntPair f_gpr_boundary(long a, long b, long c, long d, long e, IntPair p, long after);
Dbl2 f_xmm_boundary(double a, double b, double c, double d,
                    double e, double f, double g, Dbl2 p, double after);

NestedUnion f_nested_union(NestedUnion x, TopUnion y);
"""
    callee = """\
#include "case.h"

#define ROT_BYTES(T, N) \
T f_s##N(T x) { \
    T r; \
    for (int i = 0; i < N; ++i) r.b[i] = (uint8_t)(x.b[(i + 1) % N] ^ (uint8_t)(i * 13 + 5)); \
    return r; \
}

ROT_BYTES(S1, 1)
ROT_BYTES(S3, 3)
ROT_BYTES(S5, 5)
ROT_BYTES(S7, 7)
ROT_BYTES(S9, 9)
ROT_BYTES(S13, 13)
ROT_BYTES(S15, 15)
ROT_BYTES(S17, 17)
ROT_BYTES(S24, 24)
ROT_BYTES(S33, 33)

S64 f_s64(S64 x, S17 y) {
    S64 r;
    for (int i = 0; i < 8; ++i) {
        r.w[i] = x.w[7 - i] + ((uint64_t)y.b[i] << 8) + (uint64_t)y.b[16 - i];
    }
    return r;
}

Hfa2 f_hfa2(Hfa2 a, Hfa3 b, Hfa4 c) {
    return (Hfa2){a.a + b.b - c.c, a.b * b.c + c.d - c.a};
}

Hfa3 f_hfa3(Hfa3 a, int k) {
    return (Hfa3){a.c + k, a.a * 2.0f, a.b - k * 0.5f};
}

Hfa4 f_hfa4(Hfa4 a, double scale) {
    return (Hfa4){a.d + (float)scale, a.c - 1.0f, a.b * 2.0f, a.a};
}

Dbl2 f_dbl2(Dbl2 a, Dbl2 b) {
    return (Dbl2){a.a * b.b + 1.5, a.b - b.a * 0.25};
}

IntDbl f_intdbl(IntDbl x, DblIntChar y) {
    return (IntDbl){x.i + y.i + y.c, x.d - y.d};
}

DblIntChar f_dblintchar(DblIntChar x, Mixed16 y) {
    return (DblIntChar){x.d + y.f - y.g, x.i ^ y.i, (char)(x.c + y.c)};
}

IntPair f_gpr_boundary(long a, long b, long c, long d, long e, IntPair p, long after) {
    return (IntPair){a + b + c + p.a + after, d - e + p.b - after};
}

Dbl2 f_xmm_boundary(double a, double b, double c, double d,
                    double e, double f, double g, Dbl2 p, double after) {
    return (Dbl2){a + b + c + d + p.a + after, e + f + g + p.b - after};
}

NestedUnion f_nested_union(NestedUnion x, TopUnion y) {
    NestedUnion r = x;
    r.tag = x.tag + (int)y.p.a;
    if (x.tag & 1) {
        r.u.d = x.u.d + y.d;
    } else {
        r.u.u = x.u.u ^ y.u;
    }
    r.tail = (char)(x.tail + (int)y.p.b);
    return r;
}
"""
    caller = """\
#include "case.h"

#define CHECK_BYTES(TAG, VAL, N) do { \
    printf("%s:", TAG); \
    for (int i = 0; i < (N); ++i) printf("%02x", (VAL).b[i]); \
    printf("\\n"); \
} while (0)

int main(void) {
    S1 s1 = {{0x11}};
    S3 s3 = {{0x21, 0x22, 0x23}};
    S5 s5 = {{1, 2, 3, 4, 5}};
    S7 s7 = {{10, 20, 30, 40, 50, 60, 70}};
    S9 s9 = {{1, 3, 5, 7, 9, 11, 13, 15, 17}};
    S13 s13 = {{2, 4, 6, 8, 10, 12, 14, 16, 18, 20, 22, 24, 26}};
    S15 s15 = {{1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15}};
    S17 s17 = {{0x80, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 0xff}};
    S24 s24; for (int i = 0; i < 24; ++i) s24.b[i] = (uint8_t)(i * 7 + 3);
    S33 s33; for (int i = 0; i < 33; ++i) s33.b[i] = (uint8_t)(i * 11 + 9);
    S64 s64; for (int i = 0; i < 8; ++i) s64.w[i] = 0x0102030405060708ULL * (uint64_t)(i + 1);

    CHECK_BYTES("s1", f_s1(s1), 1);
    CHECK_BYTES("s3", f_s3(s3), 3);
    CHECK_BYTES("s5", f_s5(s5), 5);
    CHECK_BYTES("s7", f_s7(s7), 7);
    CHECK_BYTES("s9", f_s9(s9), 9);
    CHECK_BYTES("s13", f_s13(s13), 13);
    CHECK_BYTES("s15", f_s15(s15), 15);
    CHECK_BYTES("s17", f_s17(s17), 17);
    CHECK_BYTES("s24", f_s24(s24), 24);
    CHECK_BYTES("s33", f_s33(s33), 33);

    S64 r64 = f_s64(s64, s17);
    printf("s64:");
    for (int i = 0; i < 8; ++i) printf("%016llx:", (unsigned long long)r64.w[i]);
    printf("\\n");

    Hfa2 r2 = f_hfa2((Hfa2){1.5f, -2.25f}, (Hfa3){3.0f, 4.5f, -5.0f}, (Hfa4){1.0f, 2.0f, 3.0f, 4.0f});
    Hfa3 r3 = f_hfa3((Hfa3){1.25f, -2.5f, 3.75f}, 7);
    Hfa4 r4 = f_hfa4((Hfa4){-1.0f, 2.0f, -3.0f, 4.0f}, 2.5);
    Dbl2 rd = f_dbl2((Dbl2){1.5, -2.5}, (Dbl2){4.0, -8.0});
    printf("hfa2:%08x:%08x\\n", f32_bits(r2.a), f32_bits(r2.b));
    printf("hfa3:%08x:%08x:%08x\\n", f32_bits(r3.a), f32_bits(r3.b), f32_bits(r3.c));
    printf("hfa4:%08x:%08x:%08x:%08x\\n", f32_bits(r4.a), f32_bits(r4.b), f32_bits(r4.c), f32_bits(r4.d));
    printf("dbl2:%016llx:%016llx\\n", (unsigned long long)f64_bits(rd.a), (unsigned long long)f64_bits(rd.b));

    IntDbl rid = f_intdbl((IntDbl){42, 3.5}, (DblIntChar){-1.25, -100, 9});
    DblIntChar rdic = f_dblintchar((DblIntChar){5.5, 0x1234, -3}, (Mixed16){7, 2.25f, -99, -1.5f});
    printf("id:%d:%016llx\\n", rid.i, (unsigned long long)f64_bits(rid.d));
    printf("dic:%016llx:%d:%d\\n", (unsigned long long)f64_bits(rdic.d), rdic.i, (int)rdic.c);

    IntPair gpr_b = f_gpr_boundary(10, 20, 30, 40, 50, (IntPair){1000, 2000}, 777);
    Dbl2 xmm_b = f_xmm_boundary(1.0, 2.0, 3.0, 4.0, 5.0, 6.0, 7.0, (Dbl2){100.5, -200.25}, 0.125);
    printf("gprb:%ld:%ld\\n", gpr_b.a, gpr_b.b);
    printf("xmmb:%016llx:%016llx\\n", (unsigned long long)f64_bits(xmm_b.a), (unsigned long long)f64_bits(xmm_b.b));

    NestedUnion nu1 = {1, {.d = 12.5}, 5};
    TopUnion tu1 = {.d = -3.25};
    NestedUnion nr1 = f_nested_union(nu1, tu1);
    NestedUnion nu2 = {2, {.u = 0x123456789abcdef0ULL}, -7};
    TopUnion tu2 = {.p = {11, 4.0f}};
    NestedUnion nr2 = f_nested_union(nu2, tu2);
    printf("nu1:%d:%016llx:%d\\n", nr1.tag, (unsigned long long)nr1.u.u, (int)nr1.tail);
    printf("nu2:%d:%016llx:%d\\n", nr2.tag, (unsigned long long)nr2.u.u, (int)nr2.tail);
    return 0;
}
"""
    return MultiTuCase("structs_sysv_matrix", "structs", header, callee, caller)


def build_varargs_case() -> MultiTuCase:
    header = COMMON_MACROS + """\
typedef struct { long a, b; } VaPair;
typedef struct { double a, b; } VaDbl2;
typedef struct { int i; double d; } VaMix;
typedef struct { long a, b, c; } VaMem;

uint64_t va_many_mixed(int count, ...);
uint64_t va_gpr_boundary_struct(long g1, long g2, long g3, long g4, long g5, ...);
double va_xmm_boundary_struct(double x1, double x2, double x3, double x4,
                              double x5, double x6, double x7, ...);
uint64_t va_copy_forward(int mode, ...);
"""
    callee = """\
#include "case.h"

static uint64_t consume_forwarded(int count, va_list ap) {
    uint64_t acc = 0x123456789abcdef0ULL;
    for (int i = 0; i < count; ++i) {
        if (i % 3 == 0) {
            acc = acc * 131ULL + (uint64_t)va_arg(ap, long);
        } else if (i % 3 == 1) {
            double d = va_arg(ap, double);
            acc ^= f64_bits(d);
        } else {
            VaMix m = va_arg(ap, VaMix);
            acc += (uint64_t)(unsigned)m.i ^ f64_bits(m.d);
        }
    }
    return acc;
}

uint64_t va_many_mixed(int count, ...) {
    va_list ap;
    va_start(ap, count);
    uint64_t h = 0xcbf29ce484222325ULL;
    for (int i = 0; i < count; ++i) {
        int kind = va_arg(ap, int);
        if (kind == 0) {
            long v = va_arg(ap, long);
            h = (h ^ (uint64_t)v) * 1099511628211ULL;
        } else if (kind == 1) {
            double d = va_arg(ap, double);
            h = (h ^ f64_bits(d)) * 1099511628211ULL;
        } else if (kind == 2) {
            VaMix m = va_arg(ap, VaMix);
            h = (h ^ (uint64_t)(unsigned)m.i ^ f64_bits(m.d)) * 1099511628211ULL;
        } else {
            VaMem mem = va_arg(ap, VaMem);
            h = (h ^ (uint64_t)mem.a ^ (uint64_t)mem.b ^ (uint64_t)mem.c) * 1099511628211ULL;
        }
    }
    va_end(ap);
    return h;
}

uint64_t va_gpr_boundary_struct(long g1, long g2, long g3, long g4, long g5, ...) {
    /* 5 GPRs used (g1..g5), gp_offset starts at 40 (only 1 GPR slot left).
     * VaPair needs 2 GPRs -> MUST come entirely from overflow_arg_area! */
    va_list ap;
    va_start(ap, g5);
    VaPair p = va_arg(ap, VaPair);
    long tail = va_arg(ap, long);
    va_end(ap);
    return (uint64_t)(g1 + g2 + g3 + g4 + g5 + p.a * 3 + p.b * 5 + tail * 7);
}

double va_xmm_boundary_struct(double x1, double x2, double x3, double x4,
                              double x5, double x6, double x7, ...) {
    /* 7 XMMs used, fp_offset starts at 160 (only 1 XMM slot left).
     * VaDbl2 needs 2 XMMs -> MUST come entirely from overflow_arg_area! */
    va_list ap;
    va_start(ap, x7);
    VaDbl2 p = va_arg(ap, VaDbl2);
    double tail = va_arg(ap, double);
    va_end(ap);
    return x1 + x2 + x3 + x4 + x5 + x6 + x7 + p.a * 2.0 + p.b * 3.0 + tail * 5.0;
}

uint64_t va_copy_forward(int mode, ...) {
    va_list ap, cp;
    va_start(ap, mode);
    va_copy(cp, ap);
    uint64_t a = consume_forwarded(mode, ap);
    uint64_t b = consume_forwarded(mode, cp);
    va_end(cp);
    va_end(ap);
    return a ^ (b * 3ULL);
}
"""
    caller = """\
#include "case.h"

int main(void) {
    uint64_t h1 = va_many_mixed(
        10,
        0, 100L,
        1, 2.5,
        2, (VaMix){7, -3.25},
        3, (VaMem){11L, -22L, 33L},
        0, -999999999999L,
        1, -0.125,
        2, (VaMix){-55, 8.75},
        3, (VaMem){1000L, 2000L, 3000L},
        0, 42L,
        1, 64.5
    );
    uint64_t gpr_b = va_gpr_boundary_struct(1, 2, 3, 4, 5, (VaPair){101, 202}, 303L);
    double xmm_b = va_xmm_boundary_struct(1.0, 2.0, 3.0, 4.0, 5.0, 6.0, 7.0,
                                          (VaDbl2){11.5, -22.25}, 33.125);
    uint64_t vc = va_copy_forward(
        7,
        10L, 1.5, (VaMix){3, -4.5},
        20L, 2.25, (VaMix){-9, 8.125},
        30L
    );
    printf("va:%016llx:%016llx:%016llx:%016llx\\n",
           (unsigned long long)h1,
           (unsigned long long)gpr_b,
           (unsigned long long)f64_bits(xmm_b),
           (unsigned long long)vc);
    return 0;
}
"""
    return MultiTuCase("varargs_matrix", "varargs", header, callee, caller)


def build_sysv_edge_abi_case() -> MultiTuCase:
    header = COMMON_MACROS + """\
typedef struct { double d; long l; } DblLong;
typedef struct { long l; double d; } LongDbl;
typedef struct { float a, b; int c; } Float2Int;
typedef struct { int a; float b, c; } IntFloat2;
typedef struct { _Alignas(16) long a; long b, c; } Align16Mem;
typedef struct { _Alignas(16) long a[4]; } Align16Big;
typedef struct { long double ld; } LdWrap;
typedef struct { long double ld; long k; } LdMem;
typedef signed _BitInt(17) Bi17;
typedef unsigned _BitInt(65) Ubi65;
typedef signed _BitInt(127) Bi127;

DblLong abi_ret_xmm_rax(double d, long l);
LongDbl abi_ret_rax_xmm(long l, double d);
Float2Int abi_ret_f2i(float a, float b, int c);
IntFloat2 abi_ret_if2(int a, float b, float c);

/* Partial register shortage: DblLong needs 1 XMM + 1 GPR.
 * When 6 GPRs are exhausted, DblLong MUST spill entirely to stack without
 * consuming the free XMM register (verified by trailing double arg `after_d`). */
double abi_partial_gpr_exhaust(long g1, long g2, long g3, long g4, long g5, long g6,
                               DblLong p, double after_d);
long abi_partial_xmm_exhaust(double x1, double x2, double x3, double x4,
                             double x5, double x6, double x7, double x8,
                             DblLong p, long after_l);

/* Stack args beyond 6 GPRs & 8 XMMs with narrow scalars and mixed structs */
uint64_t abi_stack_mix(long g1, long g2, long g3, long g4, long g5, long g6,
                       double x1, double x2, double x3, double x4,
                       double x5, double x6, double x7, double x8,
                       signed char sc, _Bool b, unsigned short us, float flt,
                       DblLong dl, LongDbl ld_s, Align16Mem a16, Align16Big a32);

long double abi_ld_cross(long double a, LdWrap b, LdMem c);
Bi127 abi_bitint_cross(Bi17 a, Ubi65 b, Bi127 c);
"""
    callee = """\
#include "case.h"

DblLong abi_ret_xmm_rax(double d, long l) {
    return (DblLong){d * 2.5 - 1.0, l ^ 0x12345678L};
}

LongDbl abi_ret_rax_xmm(long l, double d) {
    return (LongDbl){l * 3L - 7L, d + 4.25};
}

Float2Int abi_ret_f2i(float a, float b, int c) {
    return (Float2Int){a + b, a - b, c * 5 + 3};
}

IntFloat2 abi_ret_if2(int a, float b, float c) {
    return (IntFloat2){a - 11, b * 2.0f, c + b};
}

double abi_partial_gpr_exhaust(long g1, long g2, long g3, long g4, long g5, long g6,
                               DblLong p, double after_d) {
    return (double)(g1 + g2 + g3 + g4 + g5 + g6 + p.l) + p.d * 2.0 + after_d * 3.0;
}

long abi_partial_xmm_exhaust(double x1, double x2, double x3, double x4,
                             double x5, double x6, double x7, double x8,
                             DblLong p, long after_l) {
    return (long)(x1 + x2 + x3 + x4 + x5 + x6 + x7 + x8 + p.d) + p.l * 2L + after_l * 3L;
}

uint64_t abi_stack_mix(long g1, long g2, long g3, long g4, long g5, long g6,
                       double x1, double x2, double x3, double x4,
                       double x5, double x6, double x7, double x8,
                       signed char sc, _Bool b, unsigned short us, float flt,
                       DblLong dl, LongDbl ld_s, Align16Mem a16, Align16Big a32) {
    uint64_t h = (uint64_t)(g1 + g2 + g3 + g4 + g5 + g6);
    h ^= f64_bits(x1 + x2 + x3 + x4 + x5 + x6 + x7 + x8);
    h = h * 131ULL + (uint64_t)(long long)sc;
    h = h * 131ULL + (uint64_t)b;
    h = h * 131ULL + (uint64_t)us;
    h = h * 131ULL + (uint64_t)f32_bits(flt);
    h = h * 131ULL ^ f64_bits(dl.d) ^ (uint64_t)dl.l;
    h = h * 131ULL ^ (uint64_t)ld_s.l ^ f64_bits(ld_s.d);
    h = h * 131ULL ^ (uint64_t)(a16.a + a16.b + a16.c);
    h = h * 131ULL ^ (uint64_t)(a32.a[0] + a32.a[1] + a32.a[2] + a32.a[3]);
    return h;
}

long double abi_ld_cross(long double a, LdWrap b, LdMem c) {
    return a + b.ld * 2.0L - c.ld + (long double)c.k * 0x1p-60L;
}

Bi127 abi_bitint_cross(Bi17 a, Ubi65 b, Bi127 c) {
    return ((Bi127)a << 70) ^ (Bi127)(b * 3uwb) ^ (c >> 5);
}
"""
    caller = """\
#include "case.h"

int main(void) {
    DblLong dl = abi_ret_xmm_rax(3.5, 999L);
    LongDbl ld = abi_ret_rax_xmm(-44L, -1.75);
    Float2Int f2i = abi_ret_f2i(2.25f, -0.5f, 17);
    IntFloat2 if2 = abi_ret_if2(100, 1.5f, 2.25f);
    printf("ret:%016llx:%ld:%ld:%016llx\\n",
           (unsigned long long)f64_bits(dl.d), dl.l, ld.l, (unsigned long long)f64_bits(ld.d));
    printf("retf:%08x:%08x:%d:%d:%08x:%08x\\n",
           f32_bits(f2i.a), f32_bits(f2i.b), f2i.c, if2.a, f32_bits(if2.b), f32_bits(if2.c));

    double pg = abi_partial_gpr_exhaust(1, 2, 3, 4, 5, 6, (DblLong){7.25, 100L}, -3.5);
    long px = abi_partial_xmm_exhaust(1.0, 2.0, 3.0, 4.0, 5.0, 6.0, 7.0, 8.0,
                                      (DblLong){12.0, 55L}, 77L);
    printf("part:%016llx:%ld\\n", (unsigned long long)f64_bits(pg), px);

    uint64_t sm = abi_stack_mix(
        10, 20, 30, 40, 50, 60,
        1.0, 2.0, 3.0, 4.0, 5.0, 6.0, 7.0, 8.0,
        (signed char)-99, (_Bool)1, (unsigned short)54321u, -6.75f,
        (DblLong){9.5, -12345L}, (LongDbl){67890L, -2.25},
        (Align16Mem){11L, 22L, 33L}, (Align16Big){{101L, 202L, 303L, 404L}}
    );
    printf("sm:%016llx\\n", (unsigned long long)sm);

    long double ldv = abi_ld_cross(1.0L + 0x1p-60L, (LdWrap){0.25L}, (LdMem){0.5L, 7L});
    uint64_t ld_words[2] = {0, 0};
    memcpy(ld_words, &ldv, 10);
    printf("ld:%016llx:%04llx\\n",
           (unsigned long long)ld_words[0], (unsigned long long)(ld_words[1] & 0xffffULL));

    Bi127 bi = abi_bitint_cross((Bi17)-12345, ((Ubi65)1 << 64) | 0x55uwb,
                                ((Bi127)0x123456789abcdef0LL << 50) | 0x777);
    dump_u128("bi127", (unsigned __int128)bi);
    return 0;
}
"""
    return MultiTuCase("sysv_edge_abi", "abi_edge", header, callee, caller)


def build_side_effect_and_va_split_case() -> MultiTuCase:
    header = COMMON_MACROS + """\
typedef struct { int i; double d; } VaMix2;
typedef struct { unsigned a : 7; int b : 9; unsigned c : 16; } BfElem;

/* VaMix2 needs 1 GPR + 1 XMM.
 * Case A: 5 GPRs used (1 GPR left) and 8 XMMs used (0 XMM left) -> MUST spill to overflow!
 * Case B: 6 GPRs used (0 GPRs left) and 7 XMMs used (1 XMM left) -> MUST spill to overflow! */
uint64_t va_mix_spill_no_xmm(long g1, long g2, long g3, long g4, long g5,
                             double x1, double x2, double x3, double x4,
                             double x5, double x6, double x7, double x8, ...);
uint64_t va_mix_spill_no_gpr(long g1, long g2, long g3, long g4, long g5, long g6,
                             double x1, double x2, double x3, double x4,
                             double x5, double x6, double x7, ...);
long va_zero_named(...);
"""
    callee = """\
#include "case.h"

uint64_t va_mix_spill_no_xmm(long g1, long g2, long g3, long g4, long g5,
                             double x1, double x2, double x3, double x4,
                             double x5, double x6, double x7, double x8, ...) {
    va_list ap;
    va_start(ap);
    VaMix2 m = va_arg(ap, VaMix2);
    long tail = va_arg(ap, long);
    va_end(ap);
    return (uint64_t)(g1 + g2 + g3 + g4 + g5 + m.i + tail) ^ f64_bits(x1 + x2 + x3 + x4 + x5 + x6 + x7 + x8 + m.d);
}

uint64_t va_mix_spill_no_gpr(long g1, long g2, long g3, long g4, long g5, long g6,
                             double x1, double x2, double x3, double x4,
                             double x5, double x6, double x7, ...) {
    va_list ap;
    va_start(ap);
    VaMix2 m = va_arg(ap, VaMix2);
    double tail = va_arg(ap, double);
    va_end(ap);
    return (uint64_t)(g1 + g2 + g3 + g4 + g5 + g6 + m.i) ^ f64_bits(x1 + x2 + x3 + x4 + x5 + x6 + x7 + m.d + tail);
}

long va_zero_named(...) {
    va_list ap;
    va_start(ap);
    long a = va_arg(ap, long);
    double b = va_arg(ap, double);
    int c = va_arg(ap, int);
    va_end(ap);
    return a * 10L + (long)b + c;
}
"""
    caller = """\
#include "case.h"

static int idx_calls = 0;
static int next_idx(int base) {
    ++idx_calls;
    return base;
}

int main(void) {
    uint64_t a = va_mix_spill_no_xmm(1, 2, 3, 4, 5,
                                     1.0, 2.0, 3.0, 4.0, 5.0, 6.0, 7.0, 8.0,
                                     (VaMix2){42, -3.5}, 99L);
    uint64_t b = va_mix_spill_no_gpr(1, 2, 3, 4, 5, 6,
                                     1.0, 2.0, 3.0, 4.0, 5.0, 6.0, 7.0,
                                     (VaMix2){-77, 12.25}, 6.5);
    long z = va_zero_named(13L, 4.0, 7);

    /* Side-effecting LHS on bitfield & struct compound assignment */
    BfElem arr[4] = {
        { .a = 10, .b = -20, .c = 300, .a = 15 },
        { 1, 2, 3 },
        { 4, -5, 6 },
        { 7, 8, 9 },
    };
    arr[next_idx(0)].b += 5;
    arr[next_idx(1)].a ^= 3u;
    arr[next_idx(2)].c--;
    printf("vamix:%016llx:%016llx:%ld\\n",
           (unsigned long long)a, (unsigned long long)b, z);
    printf("lhs:%d:%u:%d:%u:%u\\n",
           idx_calls, arr[0].a, arr[0].b, arr[1].a, arr[2].c);
    return 0;
}
"""
    return MultiTuCase("side_effect_and_va_split", "abi_edge", header, callee, caller)


def build_control_flow_case() -> SingleTuCase:
    src = COMMON_MACROS + """\
#include <setjmp.h>

static int side_log = 0;
static int bump(int bit, int ret) {
    side_log = (side_log * 31) + bit;
    return ret;
}

static int dense_switch(int x) {
    int acc = 0;
    for (int step = 0; step < 3; ++step) {
        switch ((x + step) & 15) {
        case 0: acc += 11; break;
        case 1: acc += 23; /* fallthrough */
        case 2: acc += 37; break;
        case 3: acc ^= 0x55; break;
        case 4: acc += 41; continue;
        case 5: acc += 53; break;
        case 6: acc -= 17; break;
        case 7: acc += 71; break;
        case 8: acc += 83; break;
        case 9: acc += 97; break;
        case 10: acc += 101; break;
        case 11: acc += 107; break;
        case 12: acc += 113; break;
        case 13: acc += 127; break;
        case 14: acc += 131; break;
        default: acc += 137; break;
        }
        acc += 5;
    }
    return acc;
}

static int64_t sparse_switch(int64_t v) {
    switch (v) {
    case -0x80000000LL: return 1001;
    case -1: return 1002;
    case 0: return 1003;
    case 1000000LL: return 1004;
    case 0x7fffffffLL: return 1005;
    default: return v ^ 0x5a5a5a5aLL;
    }
}

static int duff_copy(int *dst, const int *src, int n) {
    int q = (n + 3) / 4;
    switch (n % 4) {
    case 0: do { *dst++ = *src++ + 1;
    case 3:      *dst++ = *src++ + 2;
    case 2:      *dst++ = *src++ + 3;
    case 1:      *dst++ = *src++ + 4;
            } while (--q > 0);
    }
    return dst[-1];
}

static jmp_buf jb_env;
static void trigger_jmp(int depth, int val) {
    if (depth > 0) trigger_jmp(depth - 1, val + 1);
    longjmp(jb_env, val);
}

int main(void) {
    for (int i = -2; i < 20; ++i) {
        printf("dsw:%d:%d\\n", i, dense_switch(i));
    }
    const int64_t svs[6] = {-0x80000000LL, -1, 0, 1000000LL, 0x7fffffffLL, 42};
    for (int i = 0; i < 6; ++i) {
        printf("ssw:%d:%lld\\n", i, (long long)sparse_switch(svs[i]));
    }

    int src[11] = {1,2,3,4,5,6,7,8,9,10,11};
    int dst[11] = {0};
    int duff_last = duff_copy(dst, src, 11);
    printf("duff:%d:", duff_last);
    for (int i = 0; i < 11; ++i) printf("%d,", dst[i]);
    printf("\\n");

    /* Short-circuit &&/|| + deep ternaries + goto */
    for (int a = 0; a < 2; ++a) {
        for (int b = 0; b < 2; ++b) {
            for (int c = 0; c < 2; ++c) {
                side_log = 1;
                int sc1 = (bump(1, a) && bump(2, b)) || bump(3, c);
                int log1 = side_log;
                side_log = 1;
                int tern = bump(4, a)
                    ? (bump(5, b) ? bump(6, 10) : (bump(7, c) ? 20 : 30))
                    : (bump(8, c) ? 40 : (bump(9, b) ? 50 : 60));
                int log2 = side_log;
                printf("sc:%d:%d:%d:%d:%d:%d\\n", sc1, log1, tern, log2, a, b);
            }
        }
    }

    /* Goto forward/backward loop */
    int gsum = 0, giter = 0;
restart:
    ++giter;
    for (int i = 0; i < 10; ++i) {
        if (i == 3) continue;
        if (i == 7) goto skip_out;
        gsum += i * giter;
    }
skip_out:
    if (giter < 3) goto restart;
    printf("goto:%d:%d\\n", giter, gsum);

    /* setjmp / longjmp */
    volatile int state = 100;
    volatile int hits = 0;
    int r = setjmp(jb_env);
    if (r == 0) {
        state += 17;
        trigger_jmp(4, 0); /* longjmp(0) must return 1 */
    } else if (hits == 0) {
        ++hits;
        state += r * 10;
        trigger_jmp(2, 77);
    } else {
        state += r;
    }
    printf("sj:%d:%d:%d\\n", r, state, hits);
    return 0;
}
"""
    return SingleTuCase("control_flow_matrix", "control_flow", src)


def build_indirect_vla_complit_atomic_case() -> SingleTuCase:
    src = COMMON_MACROS + """\
#include <stdatomic.h>

typedef struct { int x; double y; } Pair;
typedef Pair (*PairFn)(Pair, int, double);

static Pair fn_add(Pair p, int k, double d) { return (Pair){p.x + k, p.y + d}; }
static Pair fn_mul(Pair p, int k, double d) { return (Pair){p.x * k, p.y * d}; }
static Pair fn_mix(Pair p, int k, double d) { return (Pair){p.x - k, p.y - d * 0.5}; }

static PairFn pick_fn(int idx) {
    static PairFn tbl[3] = {fn_add, fn_mul, fn_mix};
    return tbl[idx % 3];
}

static long vla_worker(int n, int m) {
    long total = 0;
    for (int round = 0; round < 3; ++round) {
        int mat[n + round][m];
        total += (long)sizeof(mat);
        for (int i = 0; i < n + round; ++i) {
            for (int j = 0; j < m; ++j) {
                mat[i][j] = (i + 1) * (j + 2) + round;
            }
        }
        if (round == 1) continue;
        for (int i = 0; i < n + round; ++i) {
            for (int j = 0; j < m; ++j) {
                total += mat[i][j];
                if (i == 2 && j == 1) goto next_round;
            }
        }
    next_round:;
    }
    return total;
}

int main(void) {
    /* Function pointers & indirect struct calls */
    Pair p = {10, 2.5};
    for (int i = 0; i < 6; ++i) {
        p = pick_fn(i)(p, i + 2, 1.25 * (i + 1));
        printf("fnp:%d:%d:%016llx\\n", i, p.x, (unsigned long long)f64_bits(p.y));
    }

    /* VLAs */
    for (int n = 2; n <= 5; ++n) {
        printf("vla:%d:%ld\\n", n, vla_worker(n, n + 1));
    }

    /* Compound literals (lvalue mutation & address-of) */
    int *cp = &(int){41};
    *cp += 1;
    Pair *pp = &(Pair){.x = 7, .y = 3.5};
    pp->x += 5;
    pp->y *= 2.0;
    int arr_elem = ((int[]){10, 20, 30, 40})[2];
    int mut_lit = ((Pair){100, 1.0}).x += 23;
    printf("clit:%d:%d:%016llx:%d:%d\\n",
           *cp, pp->x, (unsigned long long)f64_bits(pp->y), arr_elem, mut_lit);

    /* _Atomic scalar ops */
    _Atomic(_Bool) ab = 0;
    _Atomic(int) ai = 10;
    _Atomic(unsigned long long) aull = 0x100000000ULL;
    atomic_store(&ab, 1);
    int prev_i = atomic_fetch_add(&ai, 15);
    int ex_i = atomic_exchange(&ai, 99);
    int expected = 99;
    _Bool cas_ok = atomic_compare_exchange_strong(&ai, &expected, 123);
    _Bool cas_fail = atomic_compare_exchange_strong(&ai, &expected, 456);
    aull += 0x22ULL;
    unsigned long long prev_ull = atomic_fetch_xor(&aull, 0xffULL);
    printf("atom:%d:%d:%d:%d:%d:%d:%d:%llu:%llu\\n",
           (int)atomic_load(&ab), prev_i, ex_i, (int)cas_ok, (int)cas_fail,
           expected, atomic_load(&ai), prev_ull, atomic_load(&aull));
    return 0;
}
"""
    return SingleTuCase("indirect_vla_complit_atomic", "c_features", src)


def generate_random_abi_case(idx: int, seed: int) -> MultiTuCase:
    rng = random.Random(seed ^ (idx * 0x9e3779b9))
    scalar_types = ["char", "signed char", "unsigned char", "short", "unsigned short",
                    "int", "unsigned int", "long", "unsigned long", "float", "double", "_Bool"]

    # Build 3 randomized structs of varied sizes & layouts (ints, floats, bitfields, unions)
    structs_code = []
    struct_names = []
    struct_fields: dict[str, list[tuple[str, str]]] = {}

    for s_idx in range(3):
        sname = f"RS{s_idx}"
        struct_names.append(sname)
        n_fields = rng.randint(2, 6)
        lines = [f"typedef struct {{"]
        fields: list[tuple[str, str]] = []
        for f_idx in range(n_fields):
            fname = f"f{f_idx}"
            kind = rng.choice(["scalar", "scalar", "bf", "union"])
            if kind == "bf":
                bw = rng.choice([1, 3, 5, 7, 11, 15, 19])
                bt = rng.choice(["unsigned int", "signed int"])
                lines.append(f"    {bt} {fname} : {bw};")
                fields.append((fname, "int"))
            elif kind == "union":
                lines.append(f"    union {{ double d; uint64_t u; struct {{ int a; float b; }} s; }} {fname};")
                fields.append((fname + ".u", "u64"))
            else:
                ty = rng.choice(scalar_types)
                lines.append(f"    {ty} {fname};")
                fields.append((fname, ty))
        lines.append(f"}} {sname};")
        structs_code.append("\n".join(lines))
        struct_fields[sname] = fields

    # Build randomized function signature with 5..12 params (mixing scalars and structs)
    n_params = rng.randint(5, 12)
    is_vararg = rng.choice([False, True])
    ret_is_struct = rng.choice([True, False])
    ret_type = rng.choice(struct_names) if ret_is_struct else rng.choice(["long", "double", "unsigned long", "float"])

    params = []
    for p_idx in range(n_params):
        if rng.random() < 0.45:
            pt = rng.choice(struct_names)
        else:
            pt = rng.choice(scalar_types)
        params.append((pt, f"p{p_idx}"))

    sig_params = ", ".join(f"{ty} {nm}" for ty, nm in params)
    if is_vararg:
        sig_params += ", ..."

    header = COMMON_MACROS + "\n" + "\n\n".join(structs_code) + f"\n\n{ret_type} rand_fn({sig_params});\n"

    # Callee body: compute deterministic hash over all params + varargs, return struct or scalar
    callee_lines = ['#include "case.h"', f"{ret_type} rand_fn({sig_params}) {{",
                    "    uint64_t h = 0x9e3779b97f4a7c15ULL;"]
    for ty, nm in params:
        if ty in struct_fields:
            for fn, fkind in struct_fields[ty]:
                if fkind == "float":
                    callee_lines.append(f"    h = (h * 131ULL) ^ f32_bits({nm}.{fn});")
                elif fkind == "double":
                    callee_lines.append(f"    h = (h * 131ULL) ^ f64_bits({nm}.{fn});")
                elif fkind == "u64":
                    callee_lines.append(f"    h = (h * 131ULL) ^ {nm}.{fn};")
                else:
                    callee_lines.append(f"    h = (h * 131ULL) ^ (uint64_t)(long long){nm}.{fn};")
        elif ty == "float":
            callee_lines.append(f"    h = (h * 131ULL) ^ f32_bits({nm});")
        elif ty == "double":
            callee_lines.append(f"    h = (h * 131ULL) ^ f64_bits({nm});")
        else:
            callee_lines.append(f"    h = (h * 131ULL) ^ (uint64_t)(long long){nm};")

    n_va = rng.randint(2, 5) if is_vararg else 0
    va_types = []
    if is_vararg:
        callee_lines.append(f"    va_list ap; va_start(ap, {params[-1][1]});")
        for v_idx in range(n_va):
            vt = rng.choice(["long", "double", struct_names[v_idx % len(struct_names)]])
            va_types.append(vt)
            vnm = f"va_{v_idx}"
            callee_lines.append(f"    {vt} {vnm} = va_arg(ap, {vt});")
            if vt in struct_fields:
                for fn, fkind in struct_fields[vt]:
                    if fkind == "float":
                        callee_lines.append(f"    h = (h * 131ULL) ^ f32_bits({vnm}.{fn});")
                    elif fkind == "double":
                        callee_lines.append(f"    h = (h * 131ULL) ^ f64_bits({vnm}.{fn});")
                    elif fkind == "u64":
                        callee_lines.append(f"    h = (h * 131ULL) ^ {vnm}.{fn};")
                    else:
                        callee_lines.append(f"    h = (h * 131ULL) ^ (uint64_t)(long long){vnm}.{fn};")
            elif vt == "double":
                callee_lines.append(f"    h = (h * 131ULL) ^ f64_bits({vnm});")
            else:
                callee_lines.append(f"    h = (h * 131ULL) ^ (uint64_t){vnm};")
        callee_lines.append("    va_end(ap);")

    # Control flow mixing in callee
    callee_lines.append("    switch ((int)(h & 3ULL)) {")
    callee_lines.append("    case 0: h ^= (h >> 17); break;")
    callee_lines.append("    case 1: h += 0x123456789ULL; /* fallthrough */")
    callee_lines.append("    case 2: h *= 0xbf58476d1ce4e5b9ULL; break;")
    callee_lines.append("    default: h = (h << 7) | (h >> 57); break;")
    callee_lines.append("    }")

    if ret_is_struct:
        callee_lines.append(f"    {ret_type} out = {{0}};")
        for f_idx, (fn, fkind) in enumerate(struct_fields[ret_type]):
            if fkind == "float":
                callee_lines.append(f"    out.{fn} = (float)((h >> {(f_idx * 7) % 48}) & 0x3ffu) * 0.25f;")
            elif fkind == "double":
                callee_lines.append(f"    out.{fn} = (double)((h >> {(f_idx * 11) % 48}) & 0xfffu) * 0.125;")
            elif fkind == "u64":
                callee_lines.append(f"    out.{fn} = h ^ {f_idx + 1}ULL;")
            elif fkind == "_Bool":
                callee_lines.append(f"    out.{fn} = (_Bool)((h >> {f_idx}) & 1ULL);")
            else:
                callee_lines.append(f"    out.{fn} = ({fkind})((h >> {(f_idx * 5) % 40}) & 0x7fffULL);")
        callee_lines.append("    return out;")
    elif ret_type in ("float", "double"):
        callee_lines.append(f"    return ({ret_type})(h & 0xfffffu) * 0.125;")
    else:
        callee_lines.append(f"    return ({ret_type})h;")
    callee_lines.append("}")

    def gen_val(ty: str) -> str:
        if ty in struct_fields:
            inits = []
            for fn, fkind in struct_fields[ty]:
                if fkind == "float":
                    inits.append(f".{fn} = {rng.randint(-50, 50) * 0.25}f")
                elif fkind == "double":
                    inits.append(f".{fn} = {rng.randint(-50, 50) * 0.125}")
                elif fkind == "u64":
                    base = fn[:-2]
                    inits.append(f".{base} = {{.u = 0x{rng.getrandbits(64):016x}ULL}}")
                elif fkind == "_Bool":
                    inits.append(f".{fn} = {rng.choice([0, 1])}")
                else:
                    inits.append(f".{fn} = ({fkind}){rng.randint(-100, 100)}")
            return f"({ty}){{" + ", ".join(inits) + "}"
        if ty == "_Bool":
            return str(rng.choice([0, 1, 5]))
        if ty == "float":
            return f"{rng.randint(-100, 100) * 0.25}f"
        if ty == "double":
            return f"{rng.randint(-100, 100) * 0.125}"
        if "unsigned" in ty:
            return f"({ty})0x{rng.getrandbits(32):x}U"
        return f"({ty}){rng.randint(-10000, 10000)}"

    caller_lines = ['#include "case.h"', "int main(void) {"]
    for round_i in range(3):
        call_args = [gen_val(ty) for ty, _ in params] + [gen_val(vt) for vt in va_types]
        caller_lines.append(f"    {ret_type} r{round_i} = rand_fn(" + ", ".join(call_args) + ");")
        if ret_is_struct:
            for fn, fkind in struct_fields[ret_type]:
                if fkind == "float":
                    caller_lines.append(f'    printf("r{round_i}.{fn}:%08x\\n", f32_bits(r{round_i}.{fn}));')
                elif fkind == "double":
                    caller_lines.append(f'    printf("r{round_i}.{fn}:%016llx\\n", (unsigned long long)f64_bits(r{round_i}.{fn}));')
                elif fkind == "u64":
                    caller_lines.append(f'    printf("r{round_i}.{fn}:%016llx\\n", (unsigned long long)r{round_i}.{fn});')
                else:
                    caller_lines.append(f'    printf("r{round_i}.{fn}:%lld\\n", (long long)r{round_i}.{fn});')
        elif ret_type == "float":
            caller_lines.append(f'    printf("r{round_i}:%08x\\n", f32_bits(r{round_i}));')
        elif ret_type == "double":
            caller_lines.append(f'    printf("r{round_i}:%016llx\\n", (unsigned long long)f64_bits(r{round_i}));')
        else:
            caller_lines.append(f'    printf("r{round_i}:%016llx\\n", (unsigned long long)r{round_i});')
    caller_lines.append("    return 0;\n}")

    return MultiTuCase(f"rand_abi_{idx:02d}", "random_abi", header, "\n".join(callee_lines), "\n".join(caller_lines))


def run_cmd(argv: list[str], cwd: pathlib.Path, timeout: int = 30) -> tuple[int, str, str]:
    p = subprocess.run(argv, cwd=cwd, capture_output=True, text=True, timeout=timeout)
    return p.returncode, p.stdout, p.stderr


def save_failure(keep_dir: pathlib.Path | None, tag: str, files: dict[str, str], msg: str) -> None:
    if not keep_dir:
        return
    d = keep_dir / tag
    d.mkdir(parents=True, exist_ok=True)
    for name, content in files.items():
        (d / name).write_text(content, encoding="utf-8")
    (d / "DIAGNOSTIC.txt").write_text(msg, encoding="utf-8")


def check_multi_tu(case: MultiTuCase, aircc: str, refs: list[str], opts: list[str],
                 keep_dir: pathlib.Path | None) -> tuple[int, int, list[str]]:
    passed = 0
    failed = 0
    failures: list[str] = []
    files = {"case.h": case.header, "callee.c": case.callee, "caller.c": case.caller}

    with tempfile.TemporaryDirectory(prefix=f"diff-{case.name}-") as td:
        root = pathlib.Path(td)
        for name, content in files.items():
            (root / name).write_text(content, encoding="utf-8")

        # Reference oracle output from each ref compiler
        ref_outputs: dict[str, str] = {}
        for ref in refs:
            rc, out, err = run_cmd([ref, "-std=c23", "-O2", "-c", "callee.c", "-o", f"callee.{ref}.o"], root)
            if rc != 0:
                failures.append(f"{case.name} [{ref} compile callee]: {err.strip()}")
                return 0, 1, failures
            rc, out, err = run_cmd([ref, "-std=c23", "-O2", "-c", "caller.c", "-o", f"caller.{ref}.o"], root)
            if rc != 0:
                failures.append(f"{case.name} [{ref} compile caller]: {err.strip()}")
                return 0, 1, failures
            rc, out, err = run_cmd([ref, f"caller.{ref}.o", f"callee.{ref}.o", "-o", f"ref_{ref}"], root)
            if rc != 0:
                failures.append(f"{case.name} [{ref} link]: {err.strip()}")
                return 0, 1, failures
            rc, out, err = run_cmd([str(root / f"ref_{ref}")], root)
            if rc != 0:
                failures.append(f"{case.name} [{ref} exec rc={rc}]: {err.strip()}")
                return 0, 1, failures
            ref_outputs[ref] = out

        oracle_ref = refs[0]
        oracle_out = ref_outputs[oracle_ref]
        for ref, out in ref_outputs.items():
            if out != oracle_out:
                failures.append(f"{case.name}: reference mismatch between {oracle_ref} and {ref}")
                return 0, 1, failures

        for opt in opts:
            # Compile both TUs with aircc
            rc1, _, err1 = run_cmd([aircc, "-std=c23", opt, "-c", "callee.c", "-o", f"callee.air.{opt}.o"], root)
            rc2, _, err2 = run_cmd([aircc, "-std=c23", opt, "-c", "caller.c", "-o", f"caller.air.{opt}.o"], root)
            if rc1 != 0 or rc2 != 0:
                failed += 1
                msg = f"compile failed ({opt}): callee_rc={rc1} {err1} | caller_rc={rc2} {err2}"
                failures.append(f"{case.name} [aircc {opt}]: {msg.strip()}")
                save_failure(keep_dir, f"{case.name}_{opt}_compile", files, msg)
                continue

            # Self-hosted (aircc caller + aircc callee)
            exe = root / f"self_{opt}"
            rc, _, err = run_cmd([oracle_ref, f"caller.air.{opt}.o", f"callee.air.{opt}.o", "-o", str(exe)], root)
            if rc != 0:
                failed += 1
                failures.append(f"{case.name} [aircc {opt} self link]: {err.strip()}")
                save_failure(keep_dir, f"{case.name}_{opt}_self_link", files, err)
            else:
                rc, out, err = run_cmd([str(exe)], root)
                if rc != 0 or out != oracle_out:
                    failed += 1
                    msg = f"rc={rc}\nexpected:\n{oracle_out[:800]}\ngot:\n{out[:800]}\nstderr:\n{err}"
                    failures.append(f"{case.name} [aircc {opt} self]: output mismatch (rc={rc})")
                    save_failure(keep_dir, f"{case.name}_{opt}_self", files, msg)
                else:
                    passed += 1

            # Cross-TU interoperability against each ref
            for ref in refs:
                for air_role in ("caller", "callee"):
                    c_obj = f"caller.air.{opt}.o" if air_role == "caller" else f"caller.{ref}.o"
                    e_obj = f"callee.air.{opt}.o" if air_role == "callee" else f"callee.{ref}.o"
                    x_exe = root / f"cross_{ref}_{opt}_{air_role}"
                    rc, _, err = run_cmd([ref, c_obj, e_obj, "-o", str(x_exe)], root)
                    if rc != 0:
                        failed += 1
                        failures.append(f"{case.name} [{ref} cross {opt} air={air_role} link]: {err.strip()}")
                        save_failure(keep_dir, f"{case.name}_{ref}_{opt}_{air_role}_link", files, err)
                        continue
                    rc, out, err = run_cmd([str(x_exe)], root)
                    if rc != 0 or out != oracle_out:
                        failed += 1
                        msg = f"rc={rc}\nexpected:\n{oracle_out[:800]}\ngot:\n{out[:800]}\nstderr:\n{err}"
                        failures.append(f"{case.name} [{ref} cross {opt} air={air_role}]: mismatch (rc={rc})")
                        save_failure(keep_dir, f"{case.name}_{ref}_{opt}_{air_role}", files, msg)
                    else:
                        passed += 1

    return passed, failed, failures


def check_single_tu(case: SingleTuCase, aircc: str, refs: list[str], opts: list[str],
                  keep_dir: pathlib.Path | None) -> tuple[int, int, list[str]]:
    passed = 0
    failed = 0
    failures: list[str] = []
    files = {"main.c": case.source}

    with tempfile.TemporaryDirectory(prefix=f"diff-{case.name}-") as td:
        root = pathlib.Path(td)
        (root / "main.c").write_text(case.source, encoding="utf-8")

        ref_outputs: dict[str, str] = {}
        for ref in refs:
            exe = root / f"ref_{ref}"
            rc, _, err = run_cmd([ref, "-std=c23", "-O2", "main.c", "-o", str(exe)], root)
            if rc != 0:
                failures.append(f"{case.name} [{ref} compile]: {err.strip()}")
                return 0, 1, failures
            rc, out, err = run_cmd([str(exe)], root)
            if rc != 0:
                failures.append(f"{case.name} [{ref} exec rc={rc}]: {err.strip()}")
                return 0, 1, failures
            ref_outputs[ref] = out

        oracle_ref = refs[0]
        oracle_out = ref_outputs[oracle_ref]
        for ref, out in ref_outputs.items():
            if out != oracle_out:
                failures.append(f"{case.name}: ref mismatch {oracle_ref} vs {ref}")
                return 0, 1, failures

        for opt in opts:
            exe = root / f"air_{opt}"
            rc, _, err = run_cmd([aircc, "-std=c23", opt, "main.c", "-o", str(exe)], root)
            if rc != 0:
                failed += 1
                failures.append(f"{case.name} [aircc {opt} compile]: {err.strip()}")
                save_failure(keep_dir, f"{case.name}_{opt}_compile", files, err)
                continue
            rc, out, err = run_cmd([str(exe)], root)
            if rc != 0 or out != oracle_out:
                failed += 1
                msg = f"rc={rc}\nexpected:\n{oracle_out[:800]}\ngot:\n{out[:800]}\nstderr:\n{err}"
                failures.append(f"{case.name} [aircc {opt}]: mismatch (rc={rc})")
                save_failure(keep_dir, f"{case.name}_{opt}", files, msg)
            else:
                passed += 1

    return passed, failed, failures


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cc", default=None, help="path to aircc executable")
    parser.add_argument("--ref", action="append", help="reference compiler (default: available gcc, clang)")
    parser.add_argument("--opt", action="append", help="aircc optimization flag (default: -O0, -O2)")
    parser.add_argument("--random", type=int, default=20, help="number of randomized multi-TU ABI cases")
    parser.add_argument("--seed", type=lambda x: int(x, 0), default=0x5150A12C)
    parser.add_argument("--keep-failures", type=pathlib.Path, default=None)
    parser.add_argument("--filter", default=None, help="only run cases matching substring")
    args = parser.parse_args()

    repo_root = pathlib.Path(__file__).resolve().parents[2]
    aircc = str(pathlib.Path(args.cc).resolve()) if args.cc else str(repo_root / "build" / "aircc")
    refs = args.ref or [c for c in ("gcc", "clang") if shutil.which(c)]
    if not refs:
        print("error: no reference compiler (gcc/clang) found", file=sys.stderr)
        return 2
    opts = args.opt or ["-O0", "-O2"]

    multi_cases = [
        build_int_fp_case(),
        build_bitfields_case(),
        build_structs_sysv_case(),
        build_varargs_case(),
        build_sysv_edge_abi_case(),
        build_side_effect_and_va_split_case(),
    ] + [generate_random_abi_case(i, args.seed) for i in range(args.random)]

    single_cases = [
        build_control_flow_case(),
        build_indirect_vla_complit_atomic_case(),
    ]

    if args.filter:
        multi_cases = [c for c in multi_cases if args.filter in c.name or args.filter in c.category]
        single_cases = [c for c in single_cases if args.filter in c.name or args.filter in c.category]

    total_passed = 0
    total_failed = 0
    all_failures: list[str] = []

    for c in multi_cases:
        p, f, errs = check_multi_tu(c, aircc, refs, opts, args.keep_failures)
        total_passed += p
        total_failed += f
        all_failures.extend(errs)
        status = "PASS" if f == 0 else "FAIL"
        print(f"[{status}] {c.name:28s} ({c.category:12s}) {p}/{p+f} checks", flush=True)

    for c in single_cases:
        p, f, errs = check_single_tu(c, aircc, refs, opts, args.keep_failures)
        total_passed += p
        total_failed += f
        all_failures.extend(errs)
        status = "PASS" if f == 0 else "FAIL"
        print(f"[{status}] {c.name:28s} ({c.category:12s}) {p}/{p+f} checks", flush=True)

    print(f"\nSummary: {total_passed}/{total_passed + total_failed} differential checks passed", flush=True)
    if all_failures:
        print("Failures:", file=sys.stderr)
        for e in all_failures:
            print(f"  - {e}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
