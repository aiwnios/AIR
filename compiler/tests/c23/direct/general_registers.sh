#!/bin/sh
# Usage: general_registers.sh /absolute/path/to/aircc
set -eu
cc=$1
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT HUP INT TERM
cat >"$tmp/gp.c" <<'SRC'
#include <stdarg.h>
struct Big { long a,b,c; };
struct Big take(struct Big x,long y){x.c+=x.a+y;return x;}
long probe(long n,...){
    va_list ap;va_start(ap,n);n+=va_arg(ap,long);va_end(ap);return n;
}
int main(void){return take((struct Big){4,0,9},2).c!=15||probe(8,9L)!=17;}
SRC
"$cc" -c "$tmp/gp.c" -o "$tmp/gp-default.o"
"$cc" -mgeneral-regs-only -mno-red-zone -O2 -c "$tmp/gp.c" -o "$tmp/gp.o"
objdump -d "$tmp/gp-default.o" | grep -q 'xmm'
if objdump -d "$tmp/gp.o" | grep -Eq 'xmm|ymm|zmm'; then
    echo "compiler emitted implicit SIMD despite -mgeneral-regs-only" >&2
    exit 1
fi
"$cc" "$tmp/gp.o" -o "$tmp/gp"
"$tmp/gp"
"$cc" -mgeneral-regs-only -dM -E "$tmp/gp.c" >"$tmp/macros"
if grep -Eq '^#define __SSE2?__' "$tmp/macros"; then
    echo "disabled SSE predefines remain present" >&2
    exit 1
fi
printf 'double f(double x){return x+x;}\n' >"$tmp/fp.c"
printf 'long f(long x){return (long)((long double)x / 3.0L);}\n' >"$tmp/x87.c"
if "$cc" -mno-sse -c "$tmp/fp.c" -o "$tmp/no.o" || "$cc" -mno-80387 -c "$tmp/x87.c" -o "$tmp/no.o"; then
    echo "accepted floating operations despite target mode" >&2
    exit 1
fi
