#!/bin/sh
set -eu
AIR=$1
HOST=$2
DIR=$(dirname "$0")
TMP=$(mktemp -d)
trap 'rm -rf "$TMP"' EXIT
for opt in -O0 -O2; do
    "$AIR" -std=gnu11 "$opt" -c "$DIR/callee.c" -o "$TMP/air-callee.o"
    "$HOST" -std=gnu11 "$opt" -c "$DIR/callee.c" -o "$TMP/host-callee.o"
    "$AIR" -std=gnu11 "$opt" -c "$DIR/caller.c" -o "$TMP/air-caller.o"
    "$HOST" -std=gnu11 "$opt" -c "$DIR/caller.c" -o "$TMP/host-caller.o"
    for pair in 'host air' 'air host' 'air air' 'host host'; do
        set -- $pair
        "$HOST" "$TMP/$1-caller.o" "$TMP/$2-callee.o" -o "$TMP/test"
        "$TMP/test" || { rc=$?; echo "$opt: $1 caller, $2 callee failed check $rc" >&2; exit "$rc"; }
    done
done
reject() {
    check=$1; source=$2; shift 2
    printf '%s\n' "$source" > "$TMP/bad.c"
    if "$AIR" -std=gnu11 "$@" -c "$TMP/bad.c" -o "$TMP/bad.o" 2> "$TMP/err"; then
        echo "unexpectedly accepted $source" >&2; exit 1
    fi
    grep -F "$check" "$TMP/err"
    test ! -f "$TMP/bad.o"
}
reject 'requires plain' 'typedef long double V __attribute__((vector_size(16))); V x;'
# Wide types are valid storage with baseline SSE2. Only value/ABI
# materialization is forbidden without the required ISA.
cat >"$TMP/storage.c" <<'SRC'
typedef float V __attribute__((vector_size(32)));
V storage;
_Static_assert(sizeof(V)==32 && _Alignof(V)==16, "wide storage ABI");
void *address(void) { return &storage; }
SRC
"$AIR" -std=gnu11 -mno-avx -c "$TMP/storage.c" -o "$TMP/storage.o"
reject 'wide vector ABI requires AVX' 'typedef float V __attribute__((vector_size(32))); V f(V x) { return x; }' -mno-avx
reject 'wide vector ABI requires AVX512F' 'typedef float V __attribute__((vector_size(64))); V f(V x) { return x; }' -mavx -mno-avx512f
reject 'native vector_size requires 8/16 bytes with SSE' 'typedef float V __attribute__((vector_size(16))); V x;' -mno-sse
reject 'cannot take address of vector element' 'typedef float V __attribute__((vector_size(16))); V x; float *f(void) { return &x[0]; }'
reject 'unsupported native vector binary' 'typedef float V __attribute__((vector_size(16))); V f(V x,V y) { return x+y; }'
reject '_Atomic cannot be applied to vector type' 'typedef float V __attribute__((vector_size(16))); _Atomic(V) x;'
reject 'volatile V4SF accesses are not implemented' 'typedef float V __attribute__((vector_size(16))); volatile V x; V f(void) { return x; }'
reject 'wide ms_abi vector return ABI differs' 'typedef float V __attribute__((vector_size(32))); extern V __attribute__((ms_abi)) f(V); V g(V a) { return f(a); }' -mavx
reject 'psrldqi128 immediate' 'typedef long long V __attribute__((vector_size(16))); V f(V x){return __builtin_ia32_psrldqi128(x,7);}'
reject 'unsupported 128-bit XMM inline asm operands' 'typedef int V __attribute__((vector_size(16))); void f(V a,V b,V c){asm("" : : "x"(a),"x"(b),"x"(c));}'
