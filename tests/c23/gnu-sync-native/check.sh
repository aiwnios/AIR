#!/bin/sh
set -eu
candidate=$1
host=$2
dir=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT HUP INT TERM
"$host" -std=gnu11 -O2 -c "$dir/../gnu-atomic-fetch/harness.c" -o "$tmp/harness.o"
for opt in -O0 -O2; do
    "$host" -std=gnu11 "$opt" -c "$dir/sync.c" -o "$tmp/gcc.o"
    "$candidate" -std=gnu11 "$opt" -c "$dir/sync.c" -o "$tmp/air.o"
    for obj in "$tmp/gcc.o" "$tmp/air.o"; do
        "$host" "$tmp/harness.o" "$obj" -pthread -o "$tmp/check"
        "$tmp/check"
    done
    objdump -d "$tmp/air.o" >"$tmp/asm"
    grep -q 'lock .*cmpxchg' "$tmp/asm"
    grep -q 'mfence' "$tmp/asm"
    if nm -u "$tmp/air.o" | grep -Eq '__atomic_|__sync_'; then
        echo 'native legacy scalar atomic unexpectedly requires a runtime helper' >&2
        exit 1
    fi
done
reject() {
    printf '%s\n' "$1" >"$tmp/bad.c"
    if "$candidate" -std=gnu11 -fsyntax-only "$tmp/bad.c" 2>"$tmp/errors"; then
        echo 'accepted an invalid legacy atomic invocation' >&2
        exit 1
    fi
    grep -q "$2" "$tmp/errors"
}
reject 'int f(_Bool *p) { return __sync_fetch_and_add(p,1); }' 'GNU sync requires'
reject 'void f(void) { __sync_synchronize(1); }' "expected ')'"
