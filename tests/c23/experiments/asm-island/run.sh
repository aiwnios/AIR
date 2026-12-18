#!/bin/sh
# This tests the assembly model alone, not compiler support for hidden edges.
set -eu
cc=$(realpath "$1")
here=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT HUP INT TERM
for gap in 0 127 128 511; do
    as --64 --defsym MODEL_PADDING="$gap" "$here/bridge.s" -o "$tmp/bridge.o"
    # Both cross-fragment jumps are encoded at a fixed-width opcode even
    # when padding crosses the short-displacement threshold.
    objdump -d "$tmp/bridge.o" >"$tmp/dis"
    test "$(grep -c 'e9 .*jmp' "$tmp/dis")" -eq 2
    for opt in -O0 -O2; do
        "$cc" "$opt" -DEXPECTED_SPAN="$((20+gap))" "$here/driver.c" "$tmp/bridge.o" -o "$tmp/model"
        "$tmp/model"
        printf 'PASS standalone raw bridge model: padding=%s %s\n' "$gap" "$opt"
    done
done
