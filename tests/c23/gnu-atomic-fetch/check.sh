#!/bin/sh
set -eu
candidate=$1
host=$2
dir=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT HUP INT TERM
"$host" -std=gnu11 -O2 -c "$dir/harness.c" -o "$tmp/harness.o"
for opt in -O0 -O2; do
    "$host" -std=gnu11 "$opt" -c "$dir/fetch.c" -o "$tmp/gcc.o"
    "$candidate" -std=gnu11 "$opt" -c "$dir/fetch.c" -o "$tmp/air.o"
    for obj in "$tmp/gcc.o" "$tmp/air.o"; do
        "$host" "$tmp/harness.o" "$obj" -pthread -o "$tmp/check"
        "$tmp/check"
    done
    objdump -d "$tmp/air.o" | grep -q 'lock .*cmpxchg'
    if nm -u "$tmp/air.o" | grep -q '__atomic_'; then
        echo 'native scalar fetch unexpectedly requires a runtime helper' >&2
        exit 1
    fi
done
printf '%s\n' 'int f(_Bool *p) { return __atomic_or_fetch(p,1,__ATOMIC_RELAXED); }' >"$tmp/bad.c"
if "$candidate" -std=gnu11 -fsyntax-only "$tmp/bad.c" 2>"$tmp/errors"; then
    echo 'accepted an unsupported boolean fetch' >&2
    exit 1
fi
grep -q 'GNU atomic fetch requires' "$tmp/errors"
