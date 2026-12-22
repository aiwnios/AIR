#!/bin/sh
set -eu
AIR=$1
HOST=$2
TMP=$(mktemp -d)
trap 'rm -rf "$TMP"' EXIT
cd "$TMP"

cat >addr.c <<'C'
#define GET_STACK_ADDR(addend) ({                                        \
  unsigned long result;                                                 \
  asm(".weak\tape_stack_vaddr\n\t"                                     \
      "movabs\t%1+ape_stack_vaddr,%0" : "=r"(result) : "i"(addend));     \
  result;                                                               \
})
unsigned long without_addend(void) {
  unsigned long value;
  asm(".weak\tape_stack_vaddr\n\t"
      "movabs\t$ape_stack_vaddr,%0" : "=r"(value));
  return value;
}
/* An unfixed AIR output uses a high scratch register; also check the low
   register REX/opcode and weak relocation using standard GNU binding. */
unsigned long fixed_rsi(void) {
  register unsigned long value asm("rsi");
  asm(".weak\tape_stack_vaddr\n\t"
      "movabs\t$ape_stack_vaddr,%0" : "=r"(value));
  return value;
}
unsigned long zero(void) { return GET_STACK_ADDR(0); }
unsigned long plus(void) { return GET_STACK_ADDR(0x200000004L); }
unsigned long minus(void) { return GET_STACK_ADDR(-71L); }
C
cat >harness.c <<'C'
unsigned long without_addend(void), fixed_rsi(void), zero(void), plus(void), minus(void);
int main(void) {
  return without_addend()!=0x700000000000ul || fixed_rsi()!=0x700000000000ul ||
    zero()!=0x700000000000ul ||
    plus()!=0x700200000004ul || minus()!=0x6fffffffffb9ul;
}
C
cat >start.S <<'ASM'
  .text
  .globl _start
_start:
  call main
  mov %eax,%edi
  mov $60,%eax
  syscall
  .section .note.GNU-stack,"",@progbits
ASM
"$HOST" -fno-pie -ffreestanding -fno-stack-protector -c harness.c -o harness.o
"$HOST" -fno-pie -c start.S -o start.o
for opt in -O0 -O2; do
  for CC in "$AIR" "$HOST"; do
    "$CC" -std=gnu11 "$opt" -fno-pie -c addr.c -o addr.o
    test "$(readelf -rW addr.o | grep -c 'R_X86_64_64.*ape_stack_vaddr')" -eq 5
    objdump -d addr.o | grep -Eq 'movabs[[:space:]].*,%rsi$'
    "$HOST" -static -no-pie -nostdlib start.o harness.o addr.o \
      -Wl,-z,text,--defsym,ape_stack_vaddr=0x700000000000 -o static.exe
    ./static.exe
    if readelf -dW static.exe | grep -q TEXTREL; then
      echo 'unexpected text relocation in fixed-address executable' >&2
      exit 1
    fi
  done
done
"$AIR" -std=gnu11 -fno-pie -O2 -c addr.c -o air-static.o

# The permitted relocatable object is not suitable for a dynamic text
# relocation. Force a real dynamic provider and a strict external linker.
printf 'char ape_stack_vaddr;\n' >provider.c
"$HOST" -fPIC -shared provider.c -o libprovider.so
if "$HOST" -pie -Wl,-z,text,--no-as-needed harness.c air-static.o \
    ./libprovider.so -o dyn.exe >error 2>&1; then
  echo 'strict dynamic link unexpectedly accepted a text relocation' >&2
  exit 1
fi
grep -Ei 'textrel|read-only segment|dynamic relocations' error

reject() {
  msg=$1; source=$2; shift 2
  rm -f bad.o
  if "$AIR" -std=gnu11 -O2 "$@" -c "$source" -o bad.o >error 2>&1; then
    echo "expected rejection of $source $*" >&2
    exit 1
  fi
  grep -F "$msg" error
  test ! -f bad.o
}
reject 'requires non-PIC fixed-address code' addr.c
reject 'requires non-PIC fixed-address code' addr.c -fPIC
reject 'requires non-PIC fixed-address code' addr.c -fPIE
printf '%s\n' 'unsigned long f(void){unsigned long r; asm(".weak a\nmovabs $b,%0":"=r"(r));return r;}' >bad.c
reject 'relocations in measured inline assembler code' bad.c -fno-pie
printf '%s\n' 'unsigned long f(void){unsigned long r; asm(".weak a\n2: movabs $a,%0":"=r"(r));return r;}' >bad.c
reject 'relocations in measured inline assembler code' bad.c -fno-pie
printf '%s\n' 'unsigned long f(void){unsigned long r; asm(".weak a\n.quad a":"=r"(r));return r;}' >bad.c
reject 'relocations in measured inline assembler code' bad.c -fno-pie
printf '%s\n' 'unsigned long f(void){unsigned long r; asm(".weak a\nmovq $a,%0":"=r"(r));return r;}' >bad.c
reject 'relocations in measured inline assembler code' bad.c -fno-pie
printf '%s\n' 'unsigned long f(void){unsigned long r; asm(".weak a\nmovabs $a,%0\nmovabs $a,%0":"=r"(r));return r;}' >bad.c
reject 'relocations in measured inline assembler code' bad.c -fno-pie
