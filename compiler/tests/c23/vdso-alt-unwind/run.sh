#!/bin/sh
set -eu
cc=$1
ref=$2
base=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
for compiler in "$cc" "$ref"; do
    "$compiler" -std=gnu11 -O2 -fasynchronous-unwind-tables -fno-omit-frame-pointer -c "$base/test.c" -o "$tmp/t.o"
    readelf --debug-dump=frames "$tmp/t.o" >"$tmp/frames"
    grep -qw FDE "$tmp/frames"
    objdump -d -j .altinstr_replacement "$tmp/t.o" | grep -Eq 'rdpid[[:space:]]+%rax'
    "$ref" "$tmp/t.o" -o "$tmp/test"
    "$tmp/test"
done
for insn in '.byte 0x50' '.byte 0xf3,0x0f,0xc7,0xfc' '.byte 0xf3,0x0f,0xc7,0xf8,0x50' '.skip 8,0x50'; do
    printf 'void f(void){asm(".pushsection .altinstr_replacement,\\\"ax\\\"; %s; .popsection");}\n' "$insn" >"$tmp/bad.c"
    if "$cc" -std=gnu11 -fasynchronous-unwind-tables -c "$tmp/bad.c" -o "$tmp/bad.o"; then exit 1; fi
done
