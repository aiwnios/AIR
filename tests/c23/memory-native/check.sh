#!/bin/sh
set -eu
candidate=$1
host=$2
dir=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT HUP INT TERM
"$host" -std=c17 -O2 -c "$dir/harness.c" -o "$tmp/harness.o"
for opt in -O0 -O2; do
    "$candidate" -std=c23 -ffreestanding -fno-builtin -mno-sse -mno-80387 "$opt" \
      -c "$dir/candidate.c" -o "$tmp/candidate.o"
    if nm -u "$tmp/candidate.o" | grep -E '[[:space:]]U[[:space:]]'; then
        echo 'native memory builtin generated an external dependency' >&2
        exit 1
    fi
    "$host" "$tmp/harness.o" "$tmp/candidate.o" -o "$tmp/check"
    "$tmp/check"
done
