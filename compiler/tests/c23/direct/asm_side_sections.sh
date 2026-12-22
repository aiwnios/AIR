#!/bin/sh
# Usage: asm_side_sections.sh /absolute/path/to/aircc
set -eu
cc=$1
here=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT HUP INT TERM
source=$here/asm_side_sections.c
"$cc" -std=gnu11 -c "$source" -o "$tmp/image.o"
"$cc" "$tmp/image.o" -o "$tmp/run"
"$tmp/run"
objcopy --dump-section .discard.air="$tmp/side" "$tmp/image.o"
objcopy --dump-section .discard.air.nested="$tmp/nested" "$tmp/image.o"
printf '\000\000\000\000AIR0AIR1' | cmp - "$tmp/side"
printf 'nested' | cmp - "$tmp/nested"
readelf -rW "$tmp/image.o" | awk '
    /Relocation section/ { side = ($0 ~ /[.]rela[.]discard[.]air. at/) }
    side && /R_X86_64_PC32.*[.]text [+]/ { found++ }
    /R_X86_64_PC32/ && !side { unexpected++ }
    END { exit !(found == 1 && !unexpected) }
'

# Removing only side sections leaves every primary machine byte unchanged.
sed -e '/^    asm volatile("1:/,/^    return /c\
    asm volatile("1: addq $2,%0" : "+r"(value));\
    return value * 3 + 1;' "$source" >"$tmp/control.c"
"$cc" -std=gnu11 -c "$tmp/control.c" -o "$tmp/control.o"
objcopy --dump-section .text="$tmp/test_text" "$tmp/image.o"
objcopy --dump-section .text="$tmp/control_text" "$tmp/control.o"
cmp "$tmp/test_text" "$tmp/control_text"

reject() {
    printf '%s\n' "$1" >"$tmp/reject.c"
    if "$cc" -std=gnu11 -c "$tmp/reject.c" -o "$tmp/reject.o" >"$tmp/reject.log" 2>&1; then
        printf 'Unexpected acceptance: %s\n' "$1" >&2
        exit 1
    fi
    grep -Fq "$2" "$tmp/reject.log"
}
reject 'void p(void){asm(".pushsection .air,\"a\"");}' 'unbalanced inline assembler'
reject 'void p(void){asm(".popsection");}' 'unmatched inline assembler'
reject 'void p(void){asm(".pushsection .text\n.popsection");}' 'may not alias the measured code section'
reject '__attribute__((section(".custom"))) void p(void){asm(".pushsection \".custom\"\n.popsection");}' 'may not alias the measured code section'
reject '__attribute__((retain)) void p(void){asm(".pushsection .text.p\n.popsection");}' 'may not alias the measured code section'
reject 'void p(void){asm("leaq ext(%rip), %rax\n.pushsection .air,\"a\"\n.popsection");}' 'relocations in measured inline assembler code'
