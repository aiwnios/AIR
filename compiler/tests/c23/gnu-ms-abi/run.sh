#!/bin/sh
set -eu
cc=$1
ref=$2
base=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
for opt in -O0 -O2; do
    "$cc" -std=gnu11 "$opt" -c "$base/test.c" -o "$tmp/air.o"
    "$ref" -std=gnu11 "$opt" "$base/host.c" "$tmp/air.o" -o "$tmp/test"
    "$tmp/test"
    "$ref" -std=gnu11 "$opt" "$base/host.c" "$base/test.c" -o "$tmp/ref"
    "$tmp/ref"
done
reject() {
    printf '%s\n' "$1" >"$tmp/bad.c"
    if "$cc" -std=gnu11 -c "$tmp/bad.c" -o "$tmp/bad.o"; then exit 1; fi
}
reject '__attribute__((ms_abi)) int x(int a, ...){return a;}'
reject 'struct S{int a;}; __attribute__((ms_abi)) struct S x(void){return (struct S){1};}'
reject 'extern int __attribute__((ms_abi)) x(double); int y(void){return x(2);}'
reject 'extern int __attribute__((ms_abi)) x(int,...); int y(void){return x(2,3);}'
reject 'extern int __attribute__((ms_abi)) x(int); int (*y)(int)=x;'
