#!/bin/sh
set -eu
cc=$1
ref=$2
base=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
for compiler in "$cc" "$ref"; do
    for tu in one two; do
        "$compiler" -std=gnu99 -O0 -fasynchronous-unwind-tables -c "$base/$tu.c" -o "$tmp/$tu.o"
        if nm -g --defined-only "$tmp/$tu.o" | grep -Eq ' (flags|external_default|required_inline)$'; then exit 1; fi
    done
    "$ref" "$base/host.c" "$tmp/one.o" "$tmp/two.o" -o "$tmp/test"
    "$tmp/test"
done

printf 'inline int plain(void){return 1;} extern inline int ext(void){return 2;}\n' >"$tmp/std.c"
for compiler in "$cc" "$ref"; do
    "$compiler" -std=gnu99 -O0 -c "$tmp/std.c" -o "$tmp/t.o"
    nm -g --defined-only "$tmp/t.o" | grep -Eq ' T ext$'
    if nm -g --defined-only "$tmp/t.o"|grep -Eq ' T plain$'; then exit 1; fi
    "$compiler" -std=gnu89 -O0 -c "$tmp/std.c" -o "$tmp/t.o"
    nm -g --defined-only "$tmp/t.o" | grep -Eq ' T plain$'
    if nm -g --defined-only "$tmp/t.o"|grep -Eq ' T ext$'; then exit 1; fi
    printf 'inline int f(void){return 9;} extern int f(void); int main(void){return f()!=9;}\n' >"$tmp/late.c"
    "$compiler" -std=c99 -O0 -c "$tmp/late.c" -o "$tmp/t.o"
    nm -g --defined-only "$tmp/t.o" | grep -Eq ' T f$'
    "$ref" "$tmp/t.o" -o "$tmp/test"
    "$tmp/test"
done
