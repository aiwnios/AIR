#!/bin/sh
# Usage: sections.sh /absolute/path/to/aircc
set -eu
cc=$1
here=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT HUP INT TERM
"$cc" -c "$here/sections.c" -o "$tmp/image.o"
readelf -SW "$tmp/image.o" >"$tmp/sections"
readelf -rW "$tmp/image.o" >"$tmp/relocs"
grep -Eq '\.c23\.text .*PROGBITS.* AX .* 32$' "$tmp/sections"
grep -Eq '\.c23\.data .*PROGBITS.* WA ' "$tmp/sections"
grep -Eq '\.c23\.ro .*PROGBITS.* A ' "$tmp/sections"
grep -Eq '\.bss\.c23 .*NOBITS.* WA ' "$tmp/sections"
grep -Eq '\.c23\.tdata .*PROGBITS.* WAT ' "$tmp/sections"
grep -Eq '\.init_array\.00500 .*INIT_ARRAY.* WA ' "$tmp/sections"
grep -q 'R_X86_64_TLSGD' "$tmp/relocs"
grep -q 'R_X86_64_PLT32.*probe' "$tmp/relocs"
objcopy --dump-section .c23.offsets="$tmp/marker" "$tmp/image.o"
LC_ALL=C grep -aq -- '->AIR_TEST 4' "$tmp/marker"
"$cc" -Wl,-T,"$here/sections.ld" "$tmp/image.o" -o "$tmp/run"
"$tmp/run"
cat >"$tmp/conflict.c" <<'SRC'
extern int x __attribute__((section(".c23.first")));
int x __attribute__((section(".c23.second")));
SRC
if "$cc" -fsyntax-only "$tmp/conflict.c" >"$tmp/reject.log" 2>&1; then
    echo "conflicting redeclarations were not diagnosed" >&2
    exit 1
fi
grep -q 'conflicting section attribute names' "$tmp/reject.log"
printf 'int x __attribute__((section(".bss.nonzero"))) = 1;\n' >"$tmp/nonzero.c"
if "$cc" -c "$tmp/nonzero.c" -o "$tmp/nonzero.o" >"$tmp/reject.log" 2>&1; then
    echo "nonzero bytes accepted in NOBITS" >&2
    exit 1
fi
grep -q 'nonzero initializer' "$tmp/reject.log"
