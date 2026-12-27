#!/bin/sh
# Usage: gnuc_compat.sh /absolute/path/to/aircc
set -eu
cc=$1
fe=$(dirname "$cc")/airc23-fe
inc=$(dirname "$cc")/air-c23-include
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
grep -q '^#define __GNUC__ 3$' "$tmp/def.macros"
grep -q '^#define __GNUC_MINOR__ 0$' "$tmp/def.macros"
grep -q '^#define __GNUC_PATCHLEVEL__ 0$' "$tmp/def.macros"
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
grep -q '^#define __GNUC__ 3$' "$tmp/c23.macros"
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
