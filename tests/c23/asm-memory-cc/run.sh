#!/bin/sh
set -eu
cc=$1
ref=$2
base=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
"$ref" -std=gnu11 -O0 "$base/subject.c" -o "$tmp/ref"
"$tmp/ref" > "$tmp/ref.out"
for opt in -O0 -O2; do
    "$cc" -std=gnu11 "$opt" "$base/subject.c" -o "$tmp/air"
    "$tmp/air" > "$tmp/air.out"
    cmp "$tmp/ref.out" "$tmp/air.out"
done
