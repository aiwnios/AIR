#!/bin/sh
# Usage: check.sh /path/to/aircc /path/to/ABI oracle C compiler
set -eu
air=$1
host=$2
dir=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
"$host" -std=gnu11 -O2 -pthread -c "$dir/harness.c" -o "$tmp/harness.o"
for opt in -O0 -O2; do
    for cc in "$air" "$host"; do
        "$cc" -std=gnu11 "$opt" -c "$dir/candidate.c" -o "$tmp/candidate.o"
        "$host" -pthread "$tmp/harness.o" "$tmp/candidate.o" -o "$tmp/test"
        timeout 12 "$tmp/test"
        if [ "$cc" = "$air" ]; then
            if nm -u "$tmp/candidate.o" | grep -Eq '(__atomic_|__sync_)'; then
                echo 'native atomic operations unexpectedly require an external helper' >&2; exit 1
            fi
            objdump -d "$tmp/candidate.o" > "$tmp/candidate.asm"
            grep -q 'lock cmpxchg' "$tmp/candidate.asm"
            grep -Eq '[[:space:]]xchg[[:space:]].*\(' "$tmp/candidate.asm"
        fi
    done
done

reject() {
    diagnostic=$1; source=$2
    printf '%s\n' "$source" > "$tmp/bad.c"
    if "$air" -std=gnu11 -c "$tmp/bad.c" -o "$tmp/bad.o" >"$tmp/err" 2>&1; then
        echo "expected a compile-time atomic diagnostic: $source" >&2; exit 1
    fi
    grep -F "$diagnostic" "$tmp/err"
    test ! -f "$tmp/bad.o"
}
reject 'not valid for an atomic load' 'int x; int f(void) {return __atomic_load_n(&x,__ATOMIC_RELEASE);}'
reject 'not valid for an atomic store' 'int x; void f(void) {__atomic_store_n(&x,1,__ATOMIC_ACQUIRE);}'
reject 'not valid compare-exchange failure' 'int x,e; int f(void){return __atomic_compare_exchange_n(&x,&e,1,0,__ATOMIC_SEQ_CST,__ATOMIC_RELEASE);}'
reject 'stronger than success' 'int x,e; int f(void){return __atomic_compare_exchange_n(&x,&e,1,0,__ATOMIC_RELAXED,__ATOMIC_ACQUIRE);}'
reject 'must be in [0, 5]' 'int x; int f(void){return __atomic_load_n(&x, ((__int128)1 << 64));}'
reject 'must be integer' 'int x; int f(void){return __atomic_load_n(&x, 0.0);}'
reject 'unsupported atomic scalar type' 'float x; float f(void){return __atomic_load_n(&x,__ATOMIC_RELAXED);}'
reject 'unsupported atomic scalar type' '__int128 x; __int128 f(void){return __atomic_load_n(&x,__ATOMIC_RELAXED);}'
reject 'naturally aligned scalar storage' 'struct __attribute__((packed)) T {char c; int x;} t; int f(void){return __atomic_load_n(&t.x,__ATOMIC_RELAXED);}'
reject 'read-only' 'const int x=0; void f(void){__atomic_store_n(&x,1,__ATOMIC_RELAXED);}'
reject 'expected operand must point to a compatible writable non-atomic value' 'int x; const int e=0; int f(void){return __atomic_compare_exchange_n(&x,&e,1,0,0,0);}'
