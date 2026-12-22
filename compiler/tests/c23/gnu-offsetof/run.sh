#!/bin/sh
set -eu
cc=$1
ref=$2
base=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
for opt in -O0 -O2; do
    "$ref" -std=gnu11 "$opt" "$base/test.c" -o "$tmp/reference"
    "$tmp/reference"
    "$cc" -std=gnu11 "$opt" -c "$base/test.c" -o "$tmp/a.o"
    "$ref" "$tmp/a.o" -o "$tmp/test"
    "$tmp/test"
done
printf 'struct S{int bit:1;}; int x=__builtin_offsetof(struct S,bit);\n' >"$tmp/reject.c"
if "$cc" -std=gnu11 -fsyntax-only "$tmp/reject.c"; then exit 1; fi
printf 'struct S{int a[4];}; int f(int i){return __builtin_offsetof(struct S,a[i]);}\n' >"$tmp/reject.c"
if "$cc" -std=c23 -pedantic-errors -fsyntax-only "$tmp/reject.c"; then exit 1; fi
