#!/bin/sh
set -eu
cc=$1
ref=$2
base=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
for opt in -O0 -O2; do
    "$cc" -std=gnu99 "$opt" -c "$base/producer.c" -o "$tmp/air.o"
    "$ref" -std=gnu99 "$opt" "$base/consumer.c" "$tmp/air.o" -o "$tmp/test"
    "$tmp/test"
    "$ref" -std=gnu99 "$opt" -c "$base/producer.c" -o "$tmp/ref.o"
    "$cc" -std=gnu99 "$opt" -c "$base/consumer.c" -o "$tmp/air.o"
    "$ref" "$tmp/ref.o" "$tmp/air.o" -o "$tmp/test"
    "$tmp/test"
done
