#!/bin/sh
set -eu
cc=$1
ref=$2
base=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
for opt in -O0 -O2; do
    "$cc" "$opt" -S "$base/stores.c" -o "$tmp/base.s"
    "$cc" "$opt" -fno-allow-store-data-races -S "$base/stores.c" -o "$tmp/negative.s"
    cmp "$tmp/base.s" "$tmp/negative.s"
    "$cc" "$opt" -fno-allow-store-data-races -c "$base/stores.c" -o "$tmp/air.o"
    "$ref" "$base/host.c" "$tmp/air.o" -o "$tmp/test"
    "$tmp/test"
done
if "$cc" -O2 -fallow-store-data-races -c "$base/stores.c" -o "$tmp/bad.o"; then exit 1; fi
