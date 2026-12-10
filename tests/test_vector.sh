#!/bin/sh
# Usage: test_vector.sh /path/to/airc [x64-sysv|x64-win64|aarch64|rv64]
set -eu
airc=$(realpath "${1:?pass airc}")
target=${2:-x64-sysv}
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
cd "$tmp"
for op in 0 1 2; do
  cat > "$op.air" <<AIR
air 3
fn f u64 u64 u64 u64
block 0
0 = arg u64 0 0 0 0 0
1 = arg u64 0 0 0 0 1
2 = arg u64 0 0 0 0 2
3 = v128_bin_mem u64 0 1 2 $op 0
ret 3
AIR
  "$airc" emit "$target" "$op.air" "$op.bin"
  printf '.text\n.balign 16\n.globl op%s\nop%s:\n.incbin "%s.bin"\n' "$op" "$op" "$op"
done > funcs.S
sed 's/0 1 2 2 0/0 1 2 3 0/' 2.air > bad.air
if "$airc" emit "$target" bad.air bad.bin > bad.log 2>&1 || [ -e bad.bin ]; then
  echo 'invalid vector bit operation was accepted' >&2
  exit 1
fi
cat > register.air <<'AIR'
air 2
.func .u64 f(.u64 %d, .u64 %a, .u64 %b) {
    xor.v128.mem %d, %a, %b;
    ret %d;
}
AIR
"$airc" emit "$target" register.air register.bin
printf '.text\n.balign 16\n.globl op_text\nop_text:\n.incbin "register.bin"\n' >> funcs.S
# Every tail length in the bounded SIMD reduction; memory operands are not aligned.
feature=
case "$target" in x64*) feature='feature avx2';; esac
for n in $(seq 16 128); do
  cat > cmp.air <<AIR
air 3
fn f u64 u64 u64
$feature
block 0
0 = arg u64 0 0 0 0 0
1 = arg u64 0 0 0 0 1
2 = memcmp_small u64 0 1 0 0 $n
ret 2
AIR
  "$airc" emit "$target" cmp.air "cmp$n.bin"
  printf '.text\n.balign 16\n.globl cmp%s\ncmp%s:\n.incbin "cmp%s.bin"\n' "$n" "$n" "$n" >> funcs.S
  printf 'CASE(%s)\n' "$n" >> sizes.inc
done
cat > test.c <<'C'
#ifdef MS
#define ABI __attribute__((ms_abi))
#else
#define ABI
#endif
typedef void * (ABI *Op)(void *,const void *,const void *);
extern void *ABI op0(void *,const void *,const void *);
extern void *ABI op1(void *,const void *,const void *);
extern void *ABI op2(void *,const void *,const void *);
extern void *ABI op_text(void *,const void *,const void *);
typedef unsigned long long (ABI *Cmp)(const void *,const void *);
#define CASE(n) extern unsigned long long ABI cmp##n(const void *,const void *);
#include "sizes.inc"
#undef CASE
static int test_cmps(void) {
#if defined(__x86_64__)
  if (!__builtin_cpu_supports("avx2")) return 0; /* Other tests still run. */
#endif
#define CASE(n) cmp##n,
  Cmp cmps[]={
#include "sizes.inc"
  };
#undef CASE
  unsigned char left[192],right[192];
  for (unsigned n=16;n<=128;n++) for (unsigned k=0;k<32;k++) {
    unsigned char *a=left+k,*b=right+31-k;
    for (unsigned i=0;i<192;i++) left[i]=0xAA,right[i]=0x55;
    for (unsigned i=0;i<n;i++) a[i]=b[i]=(unsigned char)(i*97+k);
    if (cmps[n-16](a,b)!=0 || cmps[n-16](a,a)!=0) return 3;
    for (unsigned i=0;i<n;i++) {
      b[i]^=(unsigned char)(1u<<(i%8));
      if (cmps[n-16](a,b)!=1) return 4;
      b[i]^=(unsigned char)(1u<<(i%8));
    }
  }
  return 0;
}
int test(void) {
  Op funcs[]={op0,op1,op2,op_text};
  for (unsigned op=0;op<4;op++)
    for (unsigned dst=0;dst<45;dst++)
      for (unsigned src=0;src<45;src++) {
        unsigned char buf[64], expected[64];
        for (unsigned i=0;i<64;i++)
          buf[i]=expected[i]=(unsigned char)(i*97+dst*17+src);
        for (unsigned i=0;i<16;i++) {
          unsigned a=buf[src+i], b=buf[23+i];
          expected[dst+i]=op==0?(a&b):op==1?(a|b):(a^b);
        }
        if (funcs[op](buf+dst,buf+src,buf+23)!=buf+dst) return 1;
        for (unsigned i=0;i<64;i++) if (buf[i]!=expected[i]) return 2;
      }
  return test_cmps();
}
C
case "$target" in
  x64-sysv|x64-win64)
    printf '.section .note.GNU-stack,"",@progbits\n' >> funcs.S
    flags=-O2
    [ "$target" != x64-win64 ] || flags="$flags -DMS"
    printf 'int test(void); int main(void){return test();}\n' > main.c
    ${CC:-cc} $flags test.c main.c funcs.S -o test
    ./test
    ;;
  aarch64|rv64)
    if [ "$target" = aarch64 ]; then
      triple=aarch64-linux-gnu; flags=
      qemu=${QEMU_AARCH64:-qemu-aarch64}
      start='bl test
mov x8,#93
svc #0'
    else
      triple=riscv64-linux-gnu; flags='-march=rv64gc -mabi=lp64d'
      qemu=${QEMU_RISCV64:-qemu-riscv64}
      start='call test
li a7,93
ecall'
    fi
    printf '.text\n.global _start\n_start:\n%s\n' "$start" > start.S
    ${CLANG:-clang} --target="$triple" $flags -fuse-ld=lld -O2 -ffreestanding -fno-stack-protector \
      -nostdlib -static test.c start.S funcs.S -o test
    "$qemu" ./test
    ;;
  *) exit 2;;
esac
printf '%s: vector bitops passed; checked all SIMD memcmp sizes where supported\n' "$target"
