#!/bin/sh
# Build the generated AArch64/RV64 fixtures as freestanding ELFs and run
# them under qemu-user. Exit 77 (CTest SKIP) when a cross tool is missing.
set -eu
gen=$1
dir=$2
for tool in clang qemu-aarch64 qemu-riscv64 riscv64-linux-gnu-gcc; do
  command -v "$tool" >/dev/null 2>&1 || {
    echo "SKIP: $tool is not available"
    exit 77
  }
done
mkdir -p "$dir"
"$gen" a64 "$dir"
"$gen" rv64 "$dir"

clang --target=aarch64-linux-gnu -O2 -nostdlib -static -fuse-ld=lld \
  "$dir/harness-a64.c" "$dir/fixtures-a64.S" -o "$dir/a64.elf"
qemu-aarch64 "$dir/a64.elf"
echo "aarch64 target-rule fixtures: PASS"

riscv64-linux-gnu-gcc -O2 -nostdlib -static -march=rv64gc -mabi=lp64d \
  "$dir/harness-rv64.c" "$dir/fixtures-rv64.S" -o "$dir/rv64.elf"
qemu-riscv64 "$dir/rv64.elf"
echo "rv64 target-rule fixtures: PASS"
