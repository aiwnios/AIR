#!/bin/sh
# Usage: gnuc_compat.sh /absolute/path/to/aircc
set -eu
cc=$1
fe=$(dirname "$cc")/airc23-fe
inc=${AIRC23_INCLUDE:-$(dirname "$cc")/air-c23-include}
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT HUP INT TERM

cat >"$tmp/compat.c" <<'SRC'
#include <limits.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#if __has_include(<sys/cdefs.h>)
#include <sys/cdefs.h>
#endif

#ifndef __GNUC__
#error expected __GNUC__ to be defined by default
#endif
#ifdef __attribute__
#error glibc <sys/cdefs.h> erased __attribute__
#endif

struct __attribute__((packed)) Packed {
    char a;
    int b;
};

struct __attribute__((aligned(16))) Aligned {
    char c;
};

static int cleaned = 0;
static void on_exit_scope(int *p) { cleaned += *p; }

int main(void) {
    {
        int scoped __attribute__((cleanup(on_exit_scope))) = 19;
        (void)scoped;
    }
    double d = -1.5;
    long double ld = -2.5L;
    if (sizeof(struct Packed) != 5) return 1;
    if (_Alignof(struct Aligned) != 16) return 2;
    if (cleaned != 19) return 3;
    if (CHAR_BIT != 8 || INT_MAX != 2147483647) return 4;
    if (!signbit(ld) || isnan(d) || isinf(d) || !isgreater(2.0f, d)) return 5;
    return 0;
}
SRC

# Verify preservation under default, strict ISO C23 (__STRICT_ANSI__), GNU23, and C11.
for flags in "" "-std=c23" "-std=gnu23" "-std=c11"; do
    "$cc" $flags "$tmp/compat.c" -lm -o "$tmp/compat"
    "$tmp/compat"
done

# Verify -fgnuc-version=5.1.0 also compiles <limits.h> cleanly and overrides predefines.
cat >"$tmp/gnuc5.c" <<'SRC'
#include <limits.h>
#if __has_include(<sys/cdefs.h>)
#include <sys/cdefs.h>
#endif
#if __GNUC__ != 5 || __GNUC_MINOR__ != 1 || __GNUC_PATCHLEVEL__ != 0
#error unexpected -fgnuc-version=5.1.0 predefines
#endif
#ifdef __attribute__
#error glibc <sys/cdefs.h> erased __attribute__ under -fgnuc-version=5.1.0
#endif
struct __attribute__((packed)) Packed { char a; int b; };
int main(void) { return sizeof(struct Packed) == 5 && CHAR_BIT == 8 ? 0 : 1; }
SRC
"$cc" -fgnuc-version=5.1.0 "$tmp/gnuc5.c" -o "$tmp/gnuc5"
"$tmp/gnuc5"

# Verify -fgnuc-version=0 disables __GNUC__* and matches Clang override/order rules.
cat >"$tmp/gnuc0.c" <<'SRC'
#include <limits.h>
#if __has_include(<sys/cdefs.h>)
#include <sys/cdefs.h>
#endif
#if defined(__GNUC__) || defined(__GNUC_MINOR__) || defined(__GNUC_PATCHLEVEL__)
#error -fgnuc-version=0 must leave __GNUC__* undefined
#endif
int main(void) { return CHAR_BIT == 8 ? 0 : 1; }
SRC
"$cc" -fgnuc-version=0 "$tmp/gnuc0.c" -o "$tmp/gnuc0"
"$tmp/gnuc0"
"$cc" -fgnuc-version=4.2.1 -fgnuc-version=0 "$tmp/gnuc0.c" -o "$tmp/gnuc0_last"
"$tmp/gnuc0_last"

"$cc" -fgnuc-version=0 -fgnuc-version=5.1.0 "$tmp/gnuc5.c" -o "$tmp/gnuc5_last"
"$tmp/gnuc5_last"

"$cc" -dM -E -x c /dev/null >"$tmp/def.macros"
grep -q '^#define __GNUC__ 4$' "$tmp/def.macros"
grep -q '^#define __GNUC_MINOR__ 2$' "$tmp/def.macros"
grep -q '^#define __GNUC_PATCHLEVEL__ 1$' "$tmp/def.macros"
grep -q '^#define __VERSION__ "AIRcc 0.2"$' "$tmp/def.macros"
cat >"$tmp/vector-mode.c" <<'SRC'
typedef float X __attribute__((__mode__(__V4SF__)));
typedef float Y __attribute__((vector_size(16)));
_Static_assert(sizeof(X)==16, "mode vector size");
int main(void) {
    X x={1,2,3,4}; Y y=x;
    return y[0]!=1 || y[3]!=4;
}
SRC
"$cc" -std=c11 -msse2 "$tmp/vector-mode.c" -o "$tmp/vector-mode"
cat >"$tmp/cpuid.c" <<'SRC'
#include <cpuid.h>
#include <stdio.h>
int main(void) {
    unsigned a,b,c,d,sig; int ia,ib,ic,id;
    unsigned top=__get_cpuid_max(0,&sig);
    if (!top || !__get_cpuid(0,&a,&b,&c,&d) || a!=top || b!=sig) return 1;
    __cpuid_count(0,0,ia,ib,ic,id);
    if ((unsigned)ia!=a || (unsigned)ib!=b || (unsigned)ic!=c || (unsigned)id!=d) return 2;
    if (__get_cpuid(0x7fffffffu,&a,&b,&c,&d)) return 3;
    printf("%08x %08x %08x %08x\n",(unsigned)ia,(unsigned)ib,(unsigned)ic,(unsigned)id);
    return 0;
}
SRC
"$cc" -std=c11 -O2 "$tmp/cpuid.c" -o "$tmp/cpuid-air"
gcc -std=c11 -O2 "$tmp/cpuid.c" -o "$tmp/cpuid-gcc"
"$tmp/cpuid-air" > "$tmp/cpuid-air.txt"
"$tmp/cpuid-gcc" > "$tmp/cpuid-gcc.txt"
cmp "$tmp/cpuid-air.txt" "$tmp/cpuid-gcc.txt"
"$tmp/vector-mode"

"$cc" -std=c23 -dM -E -x c /dev/null >"$tmp/c23.macros"
grep -q '^#define __GNUC__ 4$' "$tmp/c23.macros"
grep -q '^#define __STRICT_ANSI__ 1$' "$tmp/c23.macros"

"$cc" -D__GNUC__=7 -fgnuc-version=0 -dM -E -x c /dev/null >"$tmp/d_then_0.macros"
grep -q '^#define __GNUC__ 7$' "$tmp/d_then_0.macros"
if grep -q '^#define __GNUC_MINOR__ ' "$tmp/d_then_0.macros"; then
    echo "unexpected __GNUC_MINOR__ with -fgnuc-version=0" >&2
    exit 1
fi

"$cc" -U__GNUC__ -dM -E -x c /dev/null >"$tmp/undef.macros"
if grep -q '^#define __GNUC__ ' "$tmp/undef.macros"; then
    echo "-U__GNUC__ did not undefine __GNUC__" >&2
    exit 1
fi

# Direct airc23-fe invocation must match aircc defaults and -fgnuc-version=.
AIRC23_INCLUDE=$inc "$fe" -std=c23 -E -o /dev/null "$tmp/compat.c"
AIRC23_INCLUDE=$inc "$fe" -fgnuc-version=5.1.0 -E -o /dev/null "$tmp/gnuc5.c"
AIRC23_INCLUDE=$inc "$fe" -fgnuc-version=0 -E -o /dev/null "$tmp/gnuc0.c"

for bad in "-fgnuc-version=" "-fgnuc-version=abc" "-fgnuc-version=4." "-fgnuc-version=4.2.1.0" "-fgnuc-version=1000"; do
    if "$cc" "$bad" -E -x c /dev/null >"$tmp/bad.log" 2>&1; then
        echo "expected invalid option to fail: $bad" >&2
        exit 1
    fi
done


# -D and -U are an ordered list, independent of the selected profile.
"$cc" -U__GNUC__ -D__GNUC__=7 -dM -E -x c /dev/null >"$tmp/redefined.macros"
grep -q '^#define __GNUC__ 7$' "$tmp/redefined.macros"
"$cc" -DMARK=7 -UMARK -dM -E -x c /dev/null >"$tmp/removed.macros"
if grep -q '^#define MARK ' "$tmp/removed.macros"; then exit 1; fi

# GCC 4 exposes quiet comparison and fixed-width signbit spellings in glibc.
# Check every NaN/zero/infinity pair (including sNaN exception behavior) and
# exact single evaluation under the explicit compatibility profile.
srcdir=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
for opt in O0 O2 O3; do
    gcc -"$opt" "$srcdir/gnuc4_math.c" -lm -o "$tmp/gnu4-math-gcc"
    "$cc" -std=gnu11 -"$opt" -fgnuc-version=4 "$srcdir/gnuc4_math.c" -lm -o "$tmp/gnu4-math-air"
    "$tmp/gnu4-math-gcc" >"$tmp/gnu4-math-gcc.out"
    "$tmp/gnu4-math-air" >"$tmp/gnu4-math-air.out"
    cmp "$tmp/gnu4-math-gcc.out" "$tmp/gnu4-math-air.out"
done

# Declaring wide storage does not grant AVX permission. GCC has two alignment
# notions for these types: ABI required and GNU preferred placement.
# Pin the same baseline ISA on both sides: some GCC distributions default to
# x86-64-v3, where the required alignment of wide vectors is different.
gcc -march=x86-64 -mno-avx "$srcdir/gnuc4_vector_layout.c" -o "$tmp/gnu4-layout-gcc"
"$cc" -march=x86-64 -mno-avx -fgnuc-version=4 "$srcdir/gnuc4_vector_layout.c" -o "$tmp/gnu4-layout-air"
"$tmp/gnu4-layout-gcc" >"$tmp/gnu4-layout-gcc.out"
"$tmp/gnu4-layout-air" >"$tmp/gnu4-layout-air.out"
cmp "$tmp/gnu4-layout-gcc.out" "$tmp/gnu4-layout-air.out"
cat >"$tmp/gnu4-vector-noisa.c" <<'SRC'
typedef float wide __attribute__((vector_size(32)));
wide x,y;
int main(void) { x=x+y; return 0; }
SRC
if "$cc" -march=x86-64 -mno-avx -fgnuc-version=4 "$tmp/gnu4-vector-noisa.c" -o "$tmp/gnu4-vector-noisa" >"$tmp/gnu4-vector-noisa.log" 2>&1; then
    echo "wide vector declaration incorrectly granted AVX permission" >&2
    exit 1
fi

# RV64 FLT/FLE (unlike FEQ) signal quiet NaNs. Exercise actual target
# exceptions through a GCC-hosted executable when cross tools are available.
for arch in aarch64 riscv64; do
    crossgcc="$arch-linux-gnu-gcc"
    qemu="qemu-$arch"
    if command -v "$crossgcc" >/dev/null 2>&1 && command -v "$qemu" >/dev/null 2>&1; then
        "$crossgcc" -O2 -c "$srcdir/gnuc4_cross_pred.c" -o "$tmp/cross-gcc.o"
        "$cc" --target="$arch-linux-gnu" -ffreestanding -O2 -fgnuc-version=4              -c "$srcdir/gnuc4_cross_pred.c" -o "$tmp/cross-air.o"
        for arm in gcc air; do
            "$crossgcc" -static -O2 "$srcdir/gnuc4_cross_harness.c" "$tmp/cross-$arm.o" -lm -o "$tmp/cross-$arm"
            "$qemu" "$tmp/cross-$arm" >"$tmp/cross-$arm.out"
        done
        cmp "$tmp/cross-gcc.out" "$tmp/cross-air.out"
    fi
done

"$cc" -fgnuc-version=3 -dM -E -x c /dev/null >"$tmp/gnuc3.macros"
grep -q '^#define __GNUC__ 3$' "$tmp/gnuc3.macros"

"$cc" -fgnuc-version=4.0.0 -dM -E -x c /dev/null >"$tmp/gnuc40.macros"
grep -q '^#define __GNUC__ 4$' "$tmp/gnuc40.macros"
grep -q '^#define __GNUC_MINOR__ 0$' "$tmp/gnuc40.macros"
grep -q '^#define __GNUC_PATCHLEVEL__ 0$' "$tmp/gnuc40.macros"
# GCC 4.1 turns on glibc's returns_twice declaration spelling. Ensure
# the newly visible attribute is accepted, not erased by the preprocessor.
cat >"$tmp/gnu421.c" <<'SRC'
#if __has_include(<sys/cdefs.h>)
#include <sys/cdefs.h>
#endif
#if __GNUC__ != 4 || __GNUC_MINOR__ != 2 || __GNUC_PATCHLEVEL__ != 1
#error expected default GNUC 4.2.1
#endif
#if defined(__GLIBC__)
extern int checkpoint(void) __attribute_returns_twice__;
#else
extern int checkpoint(void) __attribute__((returns_twice));
#endif
int f(int x) { return x + checkpoint(); }
SRC
"$cc" -O3 -c "$tmp/gnu421.c" -o "$tmp/gnu421.o"
