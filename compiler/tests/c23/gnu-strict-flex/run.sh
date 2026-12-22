#!/bin/sh
set -eu
cc=$1
ref=$2
base=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
printf 'int check(void*,void*,void*,void*),pad(void); int main(void){return check(0,0,0,0)||pad();}\n' >"$tmp/main.c"
for compiler in "$cc" "$ref"; do
    "$compiler" -std=gnu11 -O2 -fstrict-flex-arrays=3 -c "$base/test.c" -o "$tmp/t.o"
    "$ref" "$tmp/main.c" "$tmp/t.o" -o "$tmp/test"
    "$tmp/test"
done
for mode in 0 1 2; do
    if "$cc" -fstrict-flex-arrays="$mode" -c "$base/test.c" -o "$tmp/bad.o"; then exit 1; fi
done
