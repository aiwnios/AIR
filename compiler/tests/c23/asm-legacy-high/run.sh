#!/bin/sh
set -eu
cc=$1
ref=$2
base=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
# GCC's %h allocation is only dependable at -O0, so that is the oracle.
"$ref" -std=gnu11 -O0 "$base/subject.c" -o "$tmp/ref"
"$tmp/ref" > "$tmp/ref.out"
for opt in -O0 -O2; do
    "$cc" -std=gnu11 "$opt" "$base/subject.c" -o "$tmp/air"
    "$tmp/air" > "$tmp/air.out"
    cmp "$tmp/ref.out" "$tmp/air.out"
done
# Too many independent %h homes must be diagnosed, never passed to GAS.
if "$cc" -std=gnu11 -O0 -c "$base/impossible.c" -o "$tmp/impossible.o" 2>"$tmp/err"; then
    echo 'expected a diagnostic for five %h register homes' >&2
    exit 1
fi
grep -q 'legacy' "$tmp/err"
if grep -q 'GNU assembler rejected' "$tmp/err"; then
    echo 'GAS, not the compiler, rejected the impossible %h operands' >&2
    exit 1
fi
