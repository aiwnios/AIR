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
reject 'only four float lanes' 'typedef int V __attribute__((vector_size(16))); V x;'
reject 'requires 16 bytes' 'typedef float V __attribute__((vector_size(32))); V x;'
reject 'requires 16 bytes and SSE' 'typedef float V __attribute__((vector_size(16))); V x;' -mno-sse
reject 'cannot take address of vector element' 'typedef float V __attribute__((vector_size(16))); V x; float *f(void) { return &x[0]; }'
reject 'V4SF binary operators are not implemented' 'typedef float V __attribute__((vector_size(16))); V f(V x,V y) { return x+y; }'
reject '_Atomic cannot be applied to vector type' 'typedef float V __attribute__((vector_size(16))); _Atomic(V) x;'
reject 'volatile V4SF accesses are not implemented' 'typedef float V __attribute__((vector_size(16))); volatile V x; V f(void) { return x; }'
reject 'native V4SF requires a prototyped SysV' 'typedef float V __attribute__((vector_size(16))); extern V __attribute__((ms_abi)) f(V); V g(V a) { return f(a); }'
reject 'native V4SF requires a prototyped SysV' 'typedef float V __attribute__((vector_size(16))); struct S { V v; }; extern void f(int tag, ...); void g(struct S a) { f(0, a); }'
reject 'native V4SF va_arg is not implemented' 'typedef float V __attribute__((vector_size(16))); V f(int n, ...) { __builtin_va_list ap; __builtin_va_start(ap,n); return __builtin_va_arg(ap,V); }'
