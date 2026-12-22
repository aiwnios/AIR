#!/bin/sh
set -eu
d=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT HUP INT TERM
"$1" -O2 -c "$d/kernels.c" -o "$tmp/kernels.o"
"$2" -O2 "$d/harness.c" "$tmp/kernels.o" -o "$tmp/run"
"$tmp/run"
