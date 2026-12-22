#!/bin/sh
set -eu
cc=$1
ref=$2
base=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
flags() { readelf -SW "$1" | awk '/[[:space:]]\.testdata[[:space:]]/ {print $(NF-3)}'; }
for mode in -fno-pie -fPIC -fPIE; do
    "$cc" "$mode" -c "$base/data.c" -o "$tmp/air.o"
    "$ref" "$mode" -c "$base/data.c" -o "$tmp/ref.o"
    test "$(flags "$tmp/air.o")" = "$(flags "$tmp/ref.o")"
    readelf -rW "$tmp/air.o" | grep -Eq 'R_X86_64_64.*[[:space:]]a[[:space:]]'
done
