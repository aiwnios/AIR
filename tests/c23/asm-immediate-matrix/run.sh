#!/bin/sh
# Immediate-constraint acceptance must agree with GCC for every x86 letter.
set -eu
cc=$1
ref=$2
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
while IFS='|' read -r con expr; do
    [ -z "$con" ] && continue
    f="$tmp/imm.c"
    printf 'int f(void){ long r; __asm__ volatile("movq %%1, %%0" : "=r"(r) : "%s"(%s)); return (int)r; }\n' \
        "$con" "$expr" > "$f"
    g=accept
    "$ref" -w -c -o "$tmp/g.o" "$f" >/dev/null 2>&1 || g=reject
    a=accept
    "$cc" -c -o "$tmp/a.o" "$f" >/dev/null 2>&1 || a=reject
    if [ "$g" != "$a" ]; then
        echo "acceptance differs for '$con' with $expr: gcc=$g air=$a" >&2
        exit 1
    fi
done <<'EOF'
I|31
I|32
I|-1
J|63
J|64
K|-128
K|127
K|128
K|255u
K|-1
L|0xff
L|0xffff
L|0x100
L|-1
M|3
M|4
N|255
N|256
N|-1
e|-2147483647-1
e|2147483647
e|0x80000000u
e|0xffffffffu
e|2147483648LL
Z|0
Z|0xffffffffu
Z|0x80000000u
Z|0x100000000LL
Z|-1
n|42
i|42
g|1+2
EOF
