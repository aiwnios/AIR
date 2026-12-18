#!/bin/sh
set -eu
cc=$1
ref=$2
base=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
"$cc" -std=gnu11 -O0 -c "$base/positive.c" -o "$tmp/a.o"
"$ref" "$tmp/a.o" -o "$tmp/positive"
"$tmp/positive"
reject() {
    printf '%s\n' "$2" >"$tmp/reject.c"
    if "$cc" -std="$1" -pedantic-errors -fsyntax-only "$tmp/reject.c"; then exit 1; fi
}
reject gnu11 'struct S{int x;int a[];}; int f(struct S *p){return sizeof(p->a);}'
reject gnu11 'struct S{int b:1;}; int f(struct S *p){return __alignof__(p->b);}'
reject gnu11 'struct S; int f(struct S *p){return __alignof__(*p);}'
reject c23 'int f(int *p){return alignof(*p);}'
