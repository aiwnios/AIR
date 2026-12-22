#!/bin/sh
set -eu
native=$1
gcc=$2
dir=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT

for cc in "$gcc" "$native"; do
    for opt in 0 2; do
        "$cc" -std=c23 -pedantic-errors -fsigned-char -O"$opt" "$dir/positive.c" "$dir/second.c" -o "$tmp/run"
        "$tmp/run"
    done
    for mode in -c -fsyntax-only; do
        if "$cc" -std=c23 -pedantic-errors -fsigned-char "$mode" "$dir/negative.c"                -o "$tmp/bad.o" >"$tmp/errors" 2>&1; then
            echo 'accepted invalid constexpr conversions' >&2
            exit 1
        fi
        test ! -e "$tmp/bad.o"
        expected=$(awk '/expect-error/{print NR}' "$dir/negative.c")
        seen=$(awk -F: '$1~/negative[.]c$/ && $4~/error/ {print $2}' "$tmp/errors")
        test "$expected" = "$seen"
    done
done
