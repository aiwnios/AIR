#!/bin/sh
set -eu
cc=$1
ref=$2
base=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
for opt in -O0 -O2; do
    "$cc" -std=gnu11 "$opt" -mno-sse -c "$base/test.c" -o "$tmp/air.o"
    "$ref" -std=gnu11 "$opt" -mno-sse -c "$base/test.c" -o "$tmp/ref.o"
    for obj in air ref; do
        "$ref" "$tmp/$obj.o" -o "$tmp/test"
        "$tmp/test"
        objdump -d "$tmp/$obj.o" >"$tmp/dis"
        for hint in prefetchnta prefetcht0 prefetcht1 prefetcht2; do grep -w "$hint" "$tmp/dis"; done
    done
done
for args in 'p,n,0' 'p,0,n' 'p,-1,0' 'p,2,3' 'p,0,4' 'p,0,-1'; do
    printf 'void f(void*p,int n){__builtin_prefetch(%s);}\n' "$args" >"$tmp/bad.c"
    if "$cc" -std=gnu11 -fsyntax-only "$tmp/bad.c"; then exit 1; fi
done
