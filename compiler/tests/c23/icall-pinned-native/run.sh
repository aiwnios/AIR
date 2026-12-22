#!/bin/sh
set -eu
native=$1
gcc=$2
dir=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
tmp=$(mktemp -d)
trap "rm -rf \"$tmp\"" EXIT HUP INT TERM

for tool in "$gcc" "$native"; do
    for opt in -O0 -O2; do
        "$tool" -std=c11 "$opt" "$dir/test.c" -o "$tmp/icall-pinned"
        "$tmp/icall-pinned"
    done
done
