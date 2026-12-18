#!/bin/sh
set -eu
native=$1
gcc=$2
dir=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
for tool in "$gcc" "$native"; do
    for opt in 0 2; do
        "$tool" -std=gnu11 -O"$opt" "$dir/subject.c" -o "$tmp/run"
        "$tmp/run"
    done
done
