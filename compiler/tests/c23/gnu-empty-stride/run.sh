#!/bin/sh
set -eu
cc=$1
ref=$2
base=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
for opt in -O0 -O2; do
    "$cc" -std=gnu11 "$opt" -c "$base/positive.c" -o "$tmp/test.o"
    "$ref" "$tmp/test.o" -o "$tmp/test"
    "$tmp/test"
done
for expr in 'struct empty {}; long f(struct empty *p){return p-p;}' 'struct forward; void f(struct forward *p){p++;}' 'struct forward; void f(struct forward *p){(void)&p[1];}'; do
    printf '%s\n' "$expr" >"$tmp/reject.c"
    if "$cc" -std=gnu11 -fsyntax-only "$tmp/reject.c"; then exit 1; fi
done
printf 'struct empty {};\n' >"$tmp/reject.c"
if "$cc" -std=c23 -pedantic-errors -fsyntax-only "$tmp/reject.c"; then exit 1; fi
