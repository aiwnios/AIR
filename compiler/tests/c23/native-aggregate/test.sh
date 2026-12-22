#!/bin/sh
# Usage: test.sh /path/to/standalone/aircc [gcc]
# GCC compiles only the cross-compiler control objects.
set -eu
candidate=$1
reference=${2:-cc}
dir=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT HUP INT TERM
for feature in atomics bitint param_bounds; do
    "$candidate" -std=c23 "$dir/$feature.c" -o "$tmp/$feature"
    "$tmp/$feature"
done
for part in caller callee; do
    "$candidate" -std=c23 -c "$dir/$part.c" -o "$tmp/air-$part.o"
    "$reference" -c "$dir/$part.c" -o "$tmp/ref-$part.o"
done
for roles in air-air air-ref ref-air; do
    "$candidate" "$tmp/${roles%-*}-caller.o" "$tmp/${roles#*-}-callee.o" -o "$tmp/test"
    "$tmp/test"
done
if "$reference" -std=c23 -fsyntax-only "$dir/bitabi-caller.c" >/dev/null 2>&1; then
    for part in caller callee; do
        "$candidate" -std=c23 -c "$dir/bitabi-$part.c" -o "$tmp/air-$part.o"
        "$reference" -std=c23 -c "$dir/bitabi-$part.c" -o "$tmp/ref-$part.o"
    done
    for roles in air-air air-ref ref-air; do
        "$candidate" "$tmp/${roles%-*}-caller.o" "$tmp/${roles#*-}-callee.o" -o "$tmp/test"
        "$tmp/test"
    done
else
    echo "reference compiler lacks _BitInt; skipping reference ABI comparisons" >&2
fi
