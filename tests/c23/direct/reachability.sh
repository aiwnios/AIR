#!/bin/sh
set -eu
cc=$1
here=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT HUP INT TERM
"$cc" -std=gnu11 -c "$here/reachability.c" -o "$tmp/reach.o"
nm "$tmp/reach.o" >"$tmp/symbols"
for name in direct_root direct_leaf address_taken asm_referenced used_only retained_fn retained_data; do
    grep -q " $name$" "$tmp/symbols"
done
if grep -Eq ' (not_needed|dead_leaf)$' "$tmp/symbols"; then
    echo "unreachable static inline definitions should not be emitted" >&2
    exit 1
fi
readelf -SW "$tmp/reach.o" >"$tmp/sections"
grep -Eq '\.text\.retained_fn .* AXR ' "$tmp/sections"
grep -Eq '\.data\.retained_data .* WAR ' "$tmp/sections"
"$cc" "$tmp/reach.o" -Wl,--gc-sections -o "$tmp/run"
"$tmp/run"
nm "$tmp/run" >"$tmp/symbols"
grep -q ' retained_fn$' "$tmp/symbols"
grep -q ' retained_data$' "$tmp/symbols"
for name in retained_payload retained_status; do
    grep -Eq "\\.data\\.$name .* WAR " "$tmp/sections"
    grep -q " $name$" "$tmp/symbols"
done
if grep -q ' plain_payload$' "$tmp/symbols"; then
    echo "declarator retain leaked to an unrelated object of the same type" >&2
    exit 1
fi
