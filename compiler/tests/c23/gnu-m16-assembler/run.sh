#!/bin/sh
set -eu
cc=$1
ref=$2
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
cat >"$tmp/source.S" <<'ASM'
#if !defined(__ASSEMBLER__) || !defined(__i386__) || !defined(__ILP32__) || !defined(__tune_i386__)
#error wrong target profile
#endif
#if defined(__x86_64__) || defined(__LP64__) || defined(__SSE__) || defined(__SIZEOF_INT128__)
#error leaked host profile
#endif
#if __SIZEOF_POINTER__ != 4 || __SIZEOF_LONG__ != 4 || __SIZEOF_LONG_DOUBLE__ != 12
#error wrong data model
#endif
.text
.code16gcc
.globl test16
test16:
    movl $0x1234,%eax
    ret
.data
    .long __SIZEOF_POINTER__,__SIZEOF_LONG__
ASM
for tool in "$cc" "$ref"; do
    "$tool" -m16 -march=i386 -mregparm=3 -mpreferred-stack-boundary=2 -Wstrict-prototypes -g -c "$tmp/source.S" -o "$tmp/t.o"
    readelf -h "$tmp/t.o" |grep -Eq 'Class:.*ELF32'
    readelf -h "$tmp/t.o" |grep -Eq 'Machine:.*80386'
    readelf --debug-dump=rawline "$tmp/t.o" |grep -Eq 'DWARF Version:[[:space:]]+5'
    readelf --debug-dump=decodedline "$tmp/t.o" |grep -Eq 'source\.S[[:space:]]+([0-9]+)'
    for sec in text data; do objcopy -O binary -j ".$sec" "$tmp/t.o" "$tmp/$(basename "$tool").$sec"; done
done
for sec in text data; do cmp "$tmp/$(basename "$cc").$sec" "$tmp/$(basename "$ref").$sec"; done
# Without .code16gcc, GAS' regular 32-bit instruction mode remains in effect.
printf '.text\nmovl %%esp, %%eax\nret\n' >"$tmp/raw.s"
"$cc" -m16 -march=i386 -mregparm=3 -g -g0 -c "$tmp/raw.s" -o "$tmp/raw.o"
if readelf -SW "$tmp/raw.o"|grep -q '\.debug_'; then exit 1; fi
objcopy -O binary -j .text "$tmp/raw.o" "$tmp/raw.bin"
printf '\211\340\303' >"$tmp/expected"
cmp "$tmp/raw.bin" "$tmp/expected"
printf 'int f(void){return 1;}\n' >"$tmp/no.c"
if "$cc" -m16 -c "$tmp/no.c" -o "$tmp/bad.o"; then exit 1; fi
if "$cc" -m16 -E "$tmp/no.c" -o "$tmp/bad.i"; then exit 1; fi
if "$cc" -m16 "$tmp/raw.s" -o "$tmp/bad"; then exit 1; fi
