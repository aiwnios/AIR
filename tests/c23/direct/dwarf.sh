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
    "$cc" "$o" nodebug.o -o nodebug
    ./nodebug

    # Check the default driver paths as users see them. They may choose
    # different assemblers with different inter-function alignment NOPs.
    # All actual function addresses, sizes and instruction bytes must match.
    for obj in debug nodebug; do
        readelf -sW "$obj.o" | awk '$4=="FUNC" && $7~/^[0-9]+$/ {print $8, $2, $3}' \
            | LC_ALL=C sort >"$obj.funcs"
        objcopy --dump-section ".text=$obj.text" "$obj.o"
    done
    cmp debug.funcs nodebug.funcs
    printf '%s\n' caller included main >expected
    cut -d' ' -f1 debug.funcs | cmp expected -
    n=$(wc -c <debug.text)
    test "$n" -eq "$(wc -c <nodebug.text)"
    while read -r name start size; do
        offset=$((0x$start))
        test "$size" -gt 0 && test "$((offset + size))" -le "$n" || exit 1
        for obj in debug nodebug; do
            dd if="$obj.text" of="$obj.$name.bytes" bs=1 skip="$offset" count="$size" 2>/dev/null
        done
        cmp "debug.$name.bytes" "nodebug.$name.bytes"
    done <debug.funcs

    # Isolate -g itself: with the assembler held fixed, even padding must
    # match byte for byte. Keep all DWARF/addr2line checks above on defaults.
    "$cc" -fno-integrated-as "$o" -g -c debug.c -o control-g.o
    "$cc" -fno-integrated-as "$o" -g -g0 -c debug.c -o control-g0.o
    objcopy --dump-section .text=control-g.text control-g.o
    objcopy --dump-section .text=control-g0.text control-g0.o
    cmp control-g.text control-g0.text
done
