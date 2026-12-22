#!/bin/sh
set -eu
candidate=$1
reference=$2
root=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
for opt in -O0 -O2; do
    for side in caller callee; do
        "$candidate" -std=c23 "$opt" -c "$root/$side.c" -o "$tmp/air-$side.o"
        "$reference" -std=c23 "$opt" -c "$root/$side.c" -o "$tmp/host-$side.o"
    done
    "$reference" "$tmp/air-caller.o" "$tmp/host-callee.o" -o "$tmp/air-caller"
    "$reference" "$tmp/host-caller.o" "$tmp/air-callee.o" -o "$tmp/air-callee"
    "$tmp/air-caller"
    "$tmp/air-callee"
done

# AIR distinguishes the imaginary suffix from decimal/hex digits, keeps its
# type precision in static/local storage and emits no C2Y pedantic warning.
for opt in -O0 -O2; do
    "$candidate" -std=c2y -pedantic-errors "$opt" "$root/imaginary.c" -o "$tmp/imaginary"
    "$tmp/imaginary"
done
printf '%s\n' '_Complex float value = 0x1.4p+0iF;' \
    '__extension__ _Complex double quiet = 2.e1J;' > "$tmp/pedantic.c"
"$candidate" -std=c23 -pedantic -fsyntax-only "$tmp/pedantic.c" > "$tmp/diagnostics" 2>&1
test "$(grep -c 'warning: imaginary constants are a C2Y feature or GCC extension' "$tmp/diagnostics")" -eq 1
if "$candidate" -std=c23 -pedantic-errors -fsyntax-only "$tmp/pedantic.c" > "$tmp/diagnostics" 2>&1; then
    exit 1
fi
test "$(grep -c 'error: imaginary constants are a C2Y feature or GCC extension' "$tmp/diagnostics")" -eq 1
printf '%s\n' '_Complex float invalid = 1.ifj;' > "$tmp/invalid.c"
if "$candidate" -std=c2y -fsyntax-only "$tmp/invalid.c" > "$tmp/diagnostics" 2>&1; then exit 1; fi
grep -q 'invalid floating suffix' "$tmp/diagnostics"
