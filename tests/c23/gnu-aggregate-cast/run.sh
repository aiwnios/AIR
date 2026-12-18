#!/bin/sh
set -eu
cc=$1
ref=$2
base=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
for opt in -O0 -O2; do
    "$cc" -std=gnu11 "$opt" -c "$base/test.c" -o "$tmp/air.o"
    "$ref" "$tmp/air.o" -o "$tmp/test"
    "$tmp/test"
    "$ref" -std=gnu11 "$opt" "$base/test.c" -o "$tmp/ref"
    "$tmp/ref"
done
reject() {
    printf '%s\n' "$2" >"$tmp/bad.c"
    if "$cc" -std="$1" -fsyntax-only "$tmp/bad.c"; then exit 1; fi
}
reject gnu11 'union U{void *p;}; union U f(int *p){return (union U)p;}'
reject gnu11 'union U{int i;}; void f(void){(void)&(union U)3;}'
reject c23 'struct S{int i;}; struct S f(struct S s){return (struct S)s;}'
