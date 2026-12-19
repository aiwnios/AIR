#!/bin/sh
set -eu
candidate=$1
host=$2
dir=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT HUP INT TERM
"$host" -std=gnu11 -O2 -c "$dir/harness.c" -o "$tmp/harness.o"
for opt in -O0 -O2; do
    "$host" -std=gnu11 "$opt" -c "$dir/flags.c" -o "$tmp/gcc.o"
    "$candidate" -std=gnu11 "$opt" -c "$dir/flags.c" -o "$tmp/air.o"
    for obj in "$tmp/gcc.o" "$tmp/air.o"; do
        "$host" "$tmp/harness.o" "$obj" -pthread -latomic -o "$tmp/check"
        "$tmp/check"
    done
    objdump -d "$tmp/air.o" >"$tmp/asm"
    # Accept any byte GPR chosen by the allocator, but require a memory exchange.
    grep -Eq 'xchg[[:space:]]+%([abcd][lh]|[sd]il|[bs]pl|r([89]|1[0-5])b),[^[:space:]]*\(' "$tmp/asm"
    grep -q 'mfence' "$tmp/asm"
    nm -u "$tmp/air.o" | grep -q '__atomic_is_lock_free$'
done

reject() {
    printf '%s\n' "$1" >"$tmp/reject.c"
    if "$candidate" -std=gnu11 -fsyntax-only "$tmp/reject.c" 2>"$tmp/errors"; then
        echo 'accepted an invalid atomic builtin invocation' >&2
        exit 1
    fi
    grep -q "$2" "$tmp/errors"
}
reject 'int f(unsigned n) { return __atomic_always_lock_free(n, 0); }' 'requires a constant size'
reject 'void f(char *p) { __atomic_clear(p, __ATOMIC_ACQUIRE); }' 'not valid for an atomic clear'
reject 'void f(const char *p) { __atomic_clear(p, __ATOMIC_RELEASE); }' 'read-only'
reject 'int f(char *p) { return __atomic_test_and_set(p, 8); }' 'memory order must be'
reject 'void f(void) { __atomic_signal_fence(1.0); }' 'memory order must be integer'
