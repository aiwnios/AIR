#!/bin/sh
set -eu
cc=$1
ref=$2
base=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
for opt in -O0 -O2; do
    "$cc" -std=gnu11 "$opt" -S "$base/test.c" -o "$tmp/air.s"
    grep -Eq '\.Lair_c23_frame_[0-9]+_[0-9]+\(%rbp\)' "$tmp/air.s"
    [ "$(grep -c '\.set .Lair_c23_frame_' "$tmp/air.s")" -ge 3 ]
    "$ref" "$tmp/air.s" -o "$tmp/test"
    "$tmp/test"
    "$ref" -std=gnu11 "$opt" "$base/test.c" -o "$tmp/ref"
    "$tmp/ref"
done
