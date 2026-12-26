#!/bin/sh
set -eu
cc=$1
ref=$2
base=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
for opt in -O0 -O2; do
    "$cc" -std=gnu11 "$opt" -mno-sse -c "$base/test.c" -o "$tmp/air.o"
    "$ref" -std=gnu11 "$opt" -mno-sse -c "$base/test.c" -o "$tmp/ref.o"
    for obj in air ref; do
        "$ref" "$tmp/$obj.o" -o "$tmp/test"
        "$tmp/test"
        objdump -d "$tmp/$obj.o" >"$tmp/dis"
        for hint in prefetchnta prefetcht0 prefetcht1 prefetcht2; do grep -w "$hint" "$tmp/dis"; done
    done
done
for args in 'p,n,0' 'p,0,n' 'p,-1,0' 'p,2,3' 'p,0,4' 'p,0,-1'; do
    printf 'void f(void*p,int n){__builtin_prefetch(%s);}\n' "$args" >"$tmp/bad.c"
    if "$cc" -std=gnu11 -fsyntax-only "$tmp/bad.c"; then exit 1; fi
done
# Cross-native hints are advertised by __has_builtin as well. AArch64 has
# baseline PRFM; base RV64 need not implement Zicbop and drops the hint but
# must retain the observable pointer-expression evaluation. This header-free
# test can compile without a target sysroot; link and execute with cross
# toolchains whenever they are installed.
for opt in -O0 -O2; do
    "$cc" -std=gnu11 "$opt" -ffreestanding --target=aarch64-linux-gnu -c "$base/test.c" -o "$tmp/a64.o"
    "$cc" -std=gnu11 "$opt" -ffreestanding --target=riscv64-linux-gnu -c "$base/test.c" -o "$tmp/rv.o"
    if command -v aarch64-linux-gnu-objdump >/dev/null 2>&1; then
        aarch64-linux-gnu-objdump -d "$tmp/a64.o" >"$tmp/a64.dis"
        for hint in pldl1keep pldl1strm pldl2keep pldl3keep pstl1keep pstl1strm pstl2keep pstl3keep; do
            grep -iE "prfm[[:space:]]+$hint," "$tmp/a64.dis"
        done
    fi
    if command -v aarch64-linux-gnu-gcc >/dev/null 2>&1 && command -v qemu-aarch64 >/dev/null 2>&1; then
        aarch64-linux-gnu-gcc -static "$tmp/a64.o" -o "$tmp/a64-test"
        qemu-aarch64 "$tmp/a64-test"
    fi
    if command -v riscv64-linux-gnu-gcc >/dev/null 2>&1 && command -v qemu-riscv64 >/dev/null 2>&1; then
        riscv64-linux-gnu-gcc -static "$tmp/rv.o" -o "$tmp/rv-test"
        qemu-riscv64 "$tmp/rv-test"
    fi
done
