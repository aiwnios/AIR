#!/bin/sh
set -eu
native=$1
gcc=$2
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT

cat >"$tmp/pressure.c" <<'C'
long preserved_inputs(long a, long b)
{
  register long out asm("r11") = 0;
  asm volatile(
      "call touch_volatile\n\t"
      "movq %1,%0\n\t"
      "addq %2,%0"
      : "+r"(out) : "r"(a), "r"(b)
      : "rax", "rcx", "rdx", "rsi", "rdi", "r8", "r9", "r10", "cc", "memory");
  return out;
}
C
cat >"$tmp/check.s" <<'ASM'
.text
.globl touch_volatile
touch_volatile:
  mov $39, %rax
  mov $31, %rcx
  mov $32, %rdx
  mov $33, %rsi
  mov $34, %rdi
  mov $35, %r8
  mov $36, %r9
  mov $37, %r10
  mov $38, %r11
  ret
.globl main
main:
  push %rbx
  push %r12
  push %r13
  push %r14
  push %r15
  mov $12, %rbx
  mov $13, %r12
  mov $14, %r13
  mov $15, %r14
  mov $16, %r15
  mov $57, %rdi
  mov $113, %rsi
  call preserved_inputs
  cmp $170, %rax
  jne fail
  cmp $12, %rbx
  jne fail
  cmp $13, %r12
  jne fail
  cmp $14, %r13
  jne fail
  cmp $15, %r14
  jne fail
  cmp $16, %r15
  jne fail
  xor %eax, %eax
  jmp done
fail:
  mov $1, %eax
done:
  pop %r15
  pop %r14
  pop %r13
  pop %r12
  pop %rbx
  ret
.section .note.GNU-stack,"",@progbits
ASM
"$gcc" -c "$tmp/check.s" -o "$tmp/check.o"
for tool in "$native" "$gcc"; do
  for opt in 0 2; do
    "$tool" -std=gnu11 -O"$opt" -mno-red-zone -fasynchronous-unwind-tables \
      -c "$tmp/pressure.c" -o "$tmp/pressure.o"
    readelf --debug-dump=frames "$tmp/pressure.o" | grep -Eq 'DW_CFA_offset: r(3 |1[2-5] )'
    "$gcc" "$tmp/pressure.o" "$tmp/check.o" -o "$tmp/run"
    "$tmp/run"
  done
done
