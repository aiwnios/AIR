#!/bin/sh
set -eu
cc=$1
ref=$2
base=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
cat >"$tmp/optout.c" <<'C'
#if !__has_attribute(__uninitialized__)
#error missing feature query
#endif
extern void escape(int *);
void skip(void) {
    int value __attribute__((__uninitialized__));
    escape(&value);
}
C
for opt in -O0 -O2; do
    "$cc" -std=gnu11 "$opt" -ffreestanding -ftrivial-auto-var-init=zero -c "$base/target.c" -o "$tmp/air.o"
    if nm -u "$tmp/air.o" | grep -qw memset; then exit 1; fi
    "$ref" "$base/host.c" "$tmp/air.o" -o "$tmp/test"
    "$tmp/test"
    "$ref" -std=gnu11 "$opt" -ftrivial-auto-var-init=zero "$base/host.c" "$base/target.c" -o "$tmp/ref"
    "$tmp/ref"
    "$cc" -std=gnu11 "$opt" -ftrivial-auto-var-init=zero -S "$tmp/optout.c" -o "$tmp/zero.s"
    "$cc" -std=gnu11 "$opt" -S "$tmp/optout.c" -o "$tmp/default.s"
    cmp "$tmp/default.s" "$tmp/zero.s"
    "$cc" -std=gnu11 "$opt" -ftrivial-auto-var-init=zero -ftrivial-auto-var-init=uninitialized -S "$base/target.c" -o "$tmp/off.s"
    "$cc" -std=gnu11 "$opt" -S "$base/target.c" -o "$tmp/default.s"
    cmp "$tmp/default.s" "$tmp/off.s"
done
if "$cc" -ftrivial-auto-var-init=pattern -c "$base/target.c" -o "$tmp/bad.o"; then exit 1; fi
