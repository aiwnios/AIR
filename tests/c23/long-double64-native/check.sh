#!/bin/sh
set -eu
candidate=$1
host=$2
dir=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT HUP INT TERM
for opt in -O0 -O2; do
    "$host" -std=gnu2x -mlong-double-64 "$opt" -c "$dir/host.c" -o "$tmp/host.o"
    "$candidate" -std=gnu23 -mlong-double-64 -mno-80387 "$opt" \
      -c "$dir/candidate.c" -o "$tmp/air.o"
    objdump -d "$tmp/air.o" >"$tmp/assembly"
    grep -q 'xmm0' "$tmp/assembly"
    if grep -Eq '[[:space:]]f(ld|st|add|sub|mul|div|com|nst|ist|xch|ucom)[a-z]*[[:space:]]' "$tmp/assembly"; then
        echo 'binary64 long double emitted an x87 instruction' >&2
        exit 1
    fi
    "$host" "$tmp/air.o" "$tmp/host.o" -o "$tmp/run"
    "$tmp/run"
done

"$candidate" -std=gnu23 -mlong-double-64 --emit-cir "$dir/candidate.c" -o "$tmp/ir"
grep -q 'f64' "$tmp/ir"
if grep -Eq '(^|[^[:alnum:]_])f80([^[:alnum:]_]|$)' "$tmp/ir"; then
    echo 'binary64 mode produced x87 long double in C IR' >&2
    exit 1
fi

cat >"$tmp/default.c" <<'C'
#include <float.h>
#ifdef __LONG_DOUBLE_64__
#error default mode must not advertise long-double-64
#endif
_Static_assert(sizeof(long double)==16 && _Alignof(long double)==16);
_Static_assert(LDBL_MANT_DIG==64 && __SIZEOF_LONG_DOUBLE__==16);
long double value(long double x){return x+1.0L;}
C
for mode in default switch; do
    if test "$mode" = switch; then set -- -mlong-double-64 -mlong-double-80; else set --; fi
    "$candidate" -std=gnu23 "$@" -c "$tmp/default.c" -o "$tmp/default.o"
    objdump -d "$tmp/default.o" | grep -Eq '[[:space:]]fld[a-z]*[[:space:]]'
done
if "$candidate" -std=gnu23 -mlong-double-128 -c "$tmp/default.c" -o "$tmp/bad.o" 2>"$tmp/errors"; then
    echo 'accepted an unsupported long-double ABI switch' >&2
    exit 1
fi
printf '%s\n' '__float80 run_x87(__float80 x) { return x+x; }' >"$tmp/x87.c"
if "$candidate" -std=gnu23 -mlong-double-64 -c "$tmp/x87.c" -o "$tmp/bad.o" 2>"$tmp/errors"; then
    echo 'binary64 mode silently emitted x87 for an explicit extended signature' >&2
    exit 1
fi
# With -mlong-double-64, GCC's _Float64x is binary128. Check the actual
# calling convention and the low significand bit, not just acceptance.
printf '%s\n' '_Float64x wide(_Float64x x) { return x; }' >"$tmp/f128.c"
cat >"$tmp/f128-host.c" <<'C'
extern _Float64x wide(_Float64x);
int main(void) {
    __float128 input=0x1.0000000000000000000000000001p0Q;
    _Float64x result=wide((_Float64x)input);
    return sizeof(result)!=16 || (__float128)result!=input;
}
C
"$candidate" -std=gnu23 -mlong-double-64 -c "$tmp/f128.c" -o "$tmp/f128.o"
"$host" -std=gnu2x -mlong-double-64 "$tmp/f128-host.c" "$tmp/f128.o" -o "$tmp/f128"
"$tmp/f128"
printf '%s\n' 'long double use_sse(long double x) { return x; }' >"$tmp/sse.c"
if "$candidate" -std=gnu23 -mlong-double-64 -mno-sse -c "$tmp/sse.c" -o "$tmp/bad.o" 2>"$tmp/errors"; then
    echo 'silently emitted a binary64 SSE signature with SSE disabled' >&2
    exit 1
fi
