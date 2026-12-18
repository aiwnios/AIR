#!/bin/sh
# Usage: check.sh /path/to/aircc /path/to/host-cc
set -eu
candidate=$1
host=$2
dir=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT HUP INT TERM
"$host" -std=c17 -O2 -pthread -c "$dir/harness.c" -o "$tmp/harness.o"
for opt in -O0 -O2; do
    "$candidate" -std=c23 "$opt" -c "$dir/candidate.c" -o "$tmp/candidate.o"
    "$host" -pthread "$tmp/harness.o" "$tmp/candidate.o" -o "$tmp/atomic-test"
    "$tmp/atomic-test"
done
