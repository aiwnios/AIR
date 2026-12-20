#!/bin/sh
# Make a native object without running an assembler. Link against a normal C
# translation unit with each compiler; test both default PIE and non-PIE.
set -eu
ias=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT HUP INT TERM
cc=${CC:-cc}
"$cc" -std=c17 -Wall -Wextra -Werror -pedantic "$ias/tests/elf_fixture.c" "$ias/ias_elf.c" -o "$tmp/write"
"$tmp/write" "$tmp/fixture.o"
"$tmp/write" "$tmp/repeat.o"
cmp "$tmp/fixture.o" "$tmp/repeat.o"
readelf -WhSsr "$tmp/fixture.o" >"$tmp/readelf"
grep -q 'REL (Relocatable file)' "$tmp/readelf"
grep -q 'R_X86_64_PLT32 .*foreign_add - 4' "$tmp/readelf"
grep -q 'R_X86_64_PC32 .*local_data - 4' "$tmp/readelf"
grep -q 'R_X86_64_64 .*\.rodata.str1.1 + 1' "$tmp/readelf"
grep -q 'WEAK *DEFAULT *UND ias_optional' "$tmp/readelf"
grep -q 'LOCAL *DEFAULT *ABS ias_abs' "$tmp/readelf"
grep -q 'GLOBAL *DEFAULT *COM ias_common' "$tmp/readelf"
cat >"$tmp/main.c" <<'SRC'
#include <string.h>
extern int ias_entry(void);
extern char *ias_str, ias_bss[64], ias_common[16];
extern _Thread_local int ias_tls;
int foreign_add(int n) { return n + 4; }
int main(void) {
    char zeros[64] = {0};
    return ias_entry()!=46 || strcmp(ias_str,"ello") ||
           memcmp(ias_bss,zeros,sizeof ias_bss) || memcmp(ias_common,zeros,sizeof ias_common) ||
           ias_tls!=23;
}
SRC
for compiler in "${GCC:-gcc}" "${CLANG:-clang}"; do
    for flags in '-fPIE -pie' '-fno-pie -no-pie'; do
        "$compiler" -std=c17 $flags "$tmp/main.c" "$tmp/fixture.o" -o "$tmp/app"
        "$tmp/app"
    done
done
# Independent partial link also tests relocation and section rewriting
# outside our writer.
ld -r "$tmp/fixture.o" -o "$tmp/partial.o"
"$cc" "$tmp/main.c" "$tmp/partial.o" -o "$tmp/partial"
"$tmp/partial"
echo 'native AMD64 ELF writer: deterministic, 10 invalid cases, readelf, GCC/Clang PIE + non-PIE, ld -r passed'
