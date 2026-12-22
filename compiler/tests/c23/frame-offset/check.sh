#!/bin/sh
set -eu
candidate=$1
host=$2
dir=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT HUP INT TERM
for opt in -O0 -O2; do
    "$host" -std=gnu11 "$opt" -Dframe_probe=host_probe -c "$dir/candidate.c" -o "$tmp/host.o"
    "$candidate" -std=gnu11 "$opt" -c "$dir/candidate.c" -o "$tmp/candidate.o"
    "$host" "$dir/harness.c" "$tmp/candidate.o" "$tmp/host.o" -o "$tmp/check"
    "$tmp/check"
done
"$candidate" -std=gnu11 -O2 -fverbose-asm -S "$dir/candidate.c" -o "$tmp/fold.s"
grep -Eq 'AIR direct frame offsets frame_probe: [1-9][0-9]*' "$tmp/fold.s"
