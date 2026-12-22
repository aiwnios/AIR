#!/bin/sh
set -eu
cc=$1
ref=$2
base=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
for compiler in "$cc" "$ref"; do
    for opt in -O0 -O2; do
        "$compiler" -std=gnu99 "$opt" -c "$base/test.c" -o "$tmp/t.o"
        "$ref" "$tmp/t.o" -o "$tmp/test"
        "$tmp/test"
    done
done
