#!/bin/sh
set -eu
cc=$1
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT HUP INT TERM
cd "$tmp"
cat > inherited.h <<'SRC'
static __attribute__((noinline)) int included(int x) {
  x += 2;
  return x;
}
SRC
cat > debug.c <<'SRC'
#include "inherited.h"

__attribute__((noinline)) int caller(int x) {
  int n = included(x);
  n *= 7;
  return n - 2;
}
int main(void) {
  return caller(4) != 40;
}
SRC
for o in -O0 -O2; do
    "$cc" -g "$o" -c debug.c -o debug.o
    "$cc" -g "$o" debug.c -o debug
    ./debug
    readelf --debug-dump=info -W debug.o >info
    readelf --debug-dump=decodedline debug.o >lines
    grep -q 'DW_TAG_compile_unit' info
    grep -q 'DW_TAG_subprogram' info
    grep -Eq 'DW_AT_name .*caller' info
    grep -Eq 'inherited.h +2 +0' lines
    grep -Eq 'debug.c +5 +0' lines
    address=$(nm -an debug | awk '$NF=="caller" {print $1}')
    addr2line -f -e debug "$address" >resolved
    grep -xq 'caller' resolved
    grep -Eq 'debug.c:(3|4)$' resolved
    "$cc" -g "$o" -g0 -c debug.c -o nodebug.o
    if readelf -SW nodebug.o | grep -q '\.debug_'; then exit 1; fi
    objcopy --dump-section .text=with-text debug.o
    objcopy --dump-section .text=no-text nodebug.o
    cmp with-text no-text
done
