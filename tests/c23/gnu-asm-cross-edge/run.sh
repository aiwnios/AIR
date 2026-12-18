#!/bin/sh
set -eu
native=$1
gcc=$2
dir=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
for set_anchor in 0 1; do
    "$gcc" -std=gnu11 -O0 -fno-pie -no-pie -fno-omit-frame-pointer \
        -DSET_ANCHOR="$set_anchor" "$dir/subject.c" -o "$tmp/gcc"
    "$tmp/gcc"
    for opt in 0 2; do
        "$native" -std=gnu11 -O"$opt" -fno-pie -no-pie -fno-omit-frame-pointer \
            -DSET_ANCHOR="$set_anchor" "$dir/subject.c" -o "$tmp/aircc"
        "$tmp/aircc"
    done
done
"$native" -std=gnu11 --emit-cir "$dir/subject.c" -o "$tmp/out.cir"
for r in rax rcx; do
    grep -F "[=r register=$r " "$tmp/out.cir"
    grep -F "[r register=$r " "$tmp/out.cir"
done
if "$native" -std=gnu11 -DUNDEFINED_LIVE_IN=1 -c "$dir/subject.c" \
     -o "$tmp/bad.o" >"$tmp/error" 2>&1; then
    echo 'accepted a raw cross-edge with no proven live-in definition' >&2
    exit 1
fi
grep -E '(relocation|undefined|cross.fragment|cross-statement asm transfer)' "$tmp/error"
