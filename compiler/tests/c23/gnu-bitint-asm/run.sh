#!/bin/sh
set -eu
cc=$1
ref=$2
base=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
for opt in -O0 -O2; do
    for compiler in "$cc" "$ref"; do
        "$compiler" -std=gnu23 "$opt" -c "$base/target.c" -o "$tmp/t.o"
        "$ref" -std=gnu23 "$opt" "$base/host.c" "$tmp/t.o" -o "$tmp/test"
        "$tmp/test"
    done
done
