#!/bin/sh
set -eu
cc=$1
ref=$2
base=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
cat >"$tmp/main.c" <<'C'
int public_edge(void),private_edge(void),indirect_edge(int (*)(int,...)),outside(int,...);
int main(void){return public_edge()!=71||private_edge()!=74||indirect_edge(outside)!=71;}
C
for opt in -O0 -O2; do
    for mode in skip-rax-setup no-skip-rax-setup; do
        "$cc" -std=gnu11 "$opt" -mno-sse "-m$mode" -c "$base/caller.c" -o "$tmp/$mode.o"
        "$ref" "$tmp/main.c" "$base/host.S" "$tmp/$mode.o" -o "$tmp/test"
        "$tmp/test"
    done
    # Public and indirect edges must retain RAX setup; only the private body shrinks.
    for name in public_edge indirect_edge; do
        for mode in skip-rax-setup no-skip-rax-setup; do
            nm -S "$tmp/$mode.o" | awk -v n="$name" '$4==n {print $2}' >"$tmp/$mode.size"
        done
        cmp "$tmp/skip-rax-setup.size" "$tmp/no-skip-rax-setup.size"
    done
    a=$(nm -S "$tmp/skip-rax-setup.o" | awk '$4=="private_edge" {print $2}')
    b=$(nm -S "$tmp/no-skip-rax-setup.o" | awk '$4=="private_edge" {print $2}')
    test "$((0x$a))" -lt "$((0x$b))"
done
if "$cc" -mskip-rax-setup -c "$base/caller.c" -o "$tmp/bad.o"; then exit 1; fi
