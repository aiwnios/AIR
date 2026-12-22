#!/bin/sh
set -eu
cc=$1
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
cat >"$tmp/test.c" <<'C'
extern void escape(void *, unsigned long);
void fixed(void) { unsigned char storage[16385]; escape(storage,sizeof(storage)); }
void runtime(unsigned n) { unsigned char storage[n]; escape(storage,sizeof(storage)); }
C
for opt in -O0 -O2; do
    "$cc" -std=gnu11 "$opt" -S "$tmp/test.c" -o "$tmp/base.s"
    "$cc" -std=gnu11 "$opt" -fno-stack-clash-protection -S "$tmp/test.c" -o "$tmp/off.s"
    cmp "$tmp/base.s" "$tmp/off.s"
done
if "$cc" -std=gnu11 -fstack-clash-protection -S "$tmp/test.c" -o "$tmp/on.s"; then exit 1; fi
