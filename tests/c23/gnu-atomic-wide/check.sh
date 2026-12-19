#!/bin/sh
set -eu
candidate=$1
host=$2
dir=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT HUP INT TERM
for opt in -O0 -O2; do
    "$host" -std=gnu11 "$opt" "$dir/wide.c" -latomic -o "$tmp/gcc"
    "$tmp/gcc"
    "$candidate" -std=gnu11 "$opt" -DAIR_CHECK_WEAK_SIDE_EFFECT -c "$dir/wide.c" -o "$tmp/air.o"
    nm -u "$tmp/air.o" >"$tmp/external"
    for sym in load store exchange compare_exchange fetch_nand nand_fetch; do
        grep -q "[[:space:]]__atomic_${sym}_16\$" "$tmp/external"
    done
    "$host" "$tmp/air.o" -latomic -o "$tmp/air"
    "$tmp/air"
done
