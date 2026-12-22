#!/bin/sh
# Usage: code_model.sh /absolute/path/to/aircc
set -eu
cc=$1
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT HUP INT TERM
cat >"$tmp/ref.c" <<'SRC'
int var=17;
int *ref(void){return &var;}
int main(void){return *ref()!=17;}
SRC
"$cc" -c "$tmp/ref.c" -o "$tmp/default.o"
"$cc" -fno-PIE -c "$tmp/ref.c" -o "$tmp/nonpie.o"
"$cc" -fno-PIE -mcmodel=kernel -c "$tmp/ref.c" -o "$tmp/kernel.o"
readelf -rW "$tmp/default.o" | grep -q 'R_X86_64_PC32 .*\.data.rel.ro.local'
readelf -rW "$tmp/nonpie.o" | grep -q 'R_X86_64_32 .* var'
readelf -rW "$tmp/kernel.o" | grep -q 'R_X86_64_32S .* var'
"$cc" -fPIE "$tmp/ref.c" -o "$tmp/pie"
"$tmp/pie"
"$cc" -fno-PIE -no-pie "$tmp/ref.c" -o "$tmp/nonpie"
"$tmp/nonpie"
ld -e ref -Ttext=0xffffffff81000000 -o "$tmp/kernel" "$tmp/kernel.o"
objdump -d "$tmp/kernel" | grep -q 'mov.*0xffffffff81'
if ld -e ref -Ttext=0xffffffff81000000 -o "$tmp/wrong" "$tmp/nonpie.o" >"$tmp/wrong.log" 2>&1; then
    echo "unsigned-low code model should not link against high-half symbol addresses" >&2
    exit 1
fi
if "$cc" -mcmodel=kernel -c "$tmp/ref.c" -o "$tmp/wrong.o" >"$tmp/pic.log" 2>&1; then
    echo "kernel code model was unexpectedly accepted with default PIC" >&2
    exit 1
fi
"$cc" -fPIE -dM -E "$tmp/ref.c" | grep -q '^#define __PIE__ 2$'
"$cc" -fno-PIE -mcmodel=kernel -dM -E "$tmp/ref.c" | grep -q '^#define __code_model_kernel__ 1$'
