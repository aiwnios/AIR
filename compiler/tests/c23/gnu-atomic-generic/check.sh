#!/bin/sh
set -eu
candidate=$1
host=$2
dir=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT HUP INT TERM
"$host" -std=gnu11 -O2 -c "$dir/harness.c" -o "$tmp/harness.o"
for opt in -O0 -O2; do
    "$host" -std=gnu11 "$opt" -c "$dir/generic.c" -o "$tmp/gcc.o"
    "$host" -std=gnu11 "$opt" -c "$dir/native.c" -o "$tmp/gcc-native.o"
    "$candidate" -std=gnu11 "$opt" -DAIR_CHECK_WEAK_SIDE_EFFECT -c "$dir/generic.c" -o "$tmp/air.o"
    "$candidate" -std=gnu11 "$opt" -c "$dir/native.c" -o "$tmp/air-native.o"
    for origin in gcc air; do
        "$host" "$tmp/harness.o" "$tmp/$origin.o" "$tmp/$origin-native.o" -latomic -pthread -o "$tmp/check"
        "$tmp/check"
    done
    nm -u "$tmp/air.o" >"$tmp/external"
    for sym in load store exchange compare_exchange; do
        grep -q "[[:space:]]__atomic_${sym}\$" "$tmp/external"
    done
    if nm -u "$tmp/air-native.o" | grep -q '__atomic_'; then
        echo 'generic atomic 8-byte aligned storage unexpectedly uses the runtime' >&2
        exit 1
    fi
done
# Packed array element addresses retain the enclosing field alignment.
cat >"$tmp/packed.c" <<'C'
struct __attribute__((packed)) Packet {char tag; unsigned values[2];};
_Alignas(16) static struct Packet data;
_Static_assert(!__atomic_always_lock_free(4, &data.values[1]), "packed array member");
_Static_assert(!__atomic_always_lock_free(4, data.values+1), "packed array decay");
unsigned load_packed(void){
    unsigned answer;
    __atomic_load(&data.values[1],&answer,__ATOMIC_ACQUIRE);
    return answer;
}
int main(void){
    unsigned value=0xdeadbeef;
    __atomic_store(&data.values[1],&value,__ATOMIC_RELEASE);
    return load_packed()!=value;
}
C
"$candidate" -std=gnu11 -O2 -c "$tmp/packed.c" -o "$tmp/packed.o"
nm -u "$tmp/packed.o" | grep -q '[[:space:]]__atomic_load$'
"$host" "$tmp/packed.o" -latomic -o "$tmp/packed"
"$tmp/packed"

reject() {
    printf '%s\n' "$1" >"$tmp/bad.c"
    if "$candidate" -std=gnu11 -fsyntax-only "$tmp/bad.c" 2>"$tmp/errors"; then
        echo 'accepted an invalid generic atomic invocation' >&2
        exit 1
    fi
    grep -q "$2" "$tmp/errors"
}
reject 'struct __attribute__((packed)) P {char a; unsigned b[2];}; unsigned f(struct P *p) {return __atomic_load_n(p->b+1,__ATOMIC_RELAXED);}' 'requires naturally aligned'
reject 'void f(int *p,char *q) { __atomic_load(p,q,__ATOMIC_RELAXED); }' 'wrong size'
reject 'void f(int *p, const int *q) { __atomic_load(p,q,__ATOMIC_RELAXED); }' 'read-only'
reject 'void f(int *p, int *q) { __atomic_load(p,q,__ATOMIC_RELEASE); }' 'not valid for an atomic load'
