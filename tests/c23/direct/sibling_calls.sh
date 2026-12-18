#!/bin/sh
set -eu
cc=$1
here=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT HUP INT TERM
check() {
    "$cc" -std=gnu11 "$@" -c "$here/sibling_calls.c" -o "$tmp/tail.o"
    objdump -dr "$tmp/tail.o" >"$tmp/tail.dis"
}
op() {
    sed -n "/<$1>:/,/^$/p" "$tmp/tail.dis" | grep -Eq "[[:space:]]$2[[:space:]]"
}
check -O1 -foptimize-sibling-calls
op can_tail jmp
for func in local_escaped stack_args adjust different_abi reenter; do
    op "$func" call
    if op "$func" jmp; then exit 1; fi
done
check -O2
op can_tail jmp
check -foptimize-sibling-calls -O2 -fno-optimize-sibling-calls
op can_tail call
if op can_tail jmp; then exit 1; fi
check -fno-optimize-sibling-calls -O1 -foptimize-sibling-calls
op can_tail jmp
