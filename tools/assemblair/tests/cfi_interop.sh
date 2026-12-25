#!/bin/sh
set -eu
ias=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT HUP INT TERM
cc=${CC:-cc}
"$cc" -std=c17 -Wall -Wextra -Werror -pedantic "$ias/tests/cfi_fixture.c" "$ias/ias_cfi.c" "$ias/ias_elf.c" -o "$tmp/write"
"$tmp/write" "$tmp/native.o"
cat >"$tmp/gas.s" <<'GAS'
.text
.globl ias_frame
.type ias_frame,@function
ias_frame:
  .cfi_startproc
  subq $24,%rsp
  .cfi_adjust_cfa_offset 24
  .cfi_remember_state
  call probe_unwind
  .cfi_adjust_cfa_offset 8
  .cfi_restore_state
  addq $24,%rsp
  .cfi_adjust_cfa_offset -24
  ret
  .cfi_endproc
.size ias_frame,.-ias_frame
.section .text.cfi_sample,"ax",@progbits
  nop
  .cfi_startproc
  pushq %rbp
  .cfi_def_cfa_offset 16
  .cfi_rel_offset %rbp, 0
  movq %rsp,%rbp
  .cfi_def_cfa_register %rbp
  .cfi_register %rax, %rdx
  .space 64
  .cfi_undefined %rax
  .space 256
  .cfi_same_value %rdx
  .space 65536
  .cfi_def_cfa %rsp,8
  .cfi_restore %rbp
  ret
  .cfi_endproc
.section .note.GNU-stack,"",@progbits
GAS
as -o "$tmp/gas.o" "$tmp/gas.s"
objcopy --dump-section ".eh_frame=$tmp/native.cfi" "$tmp/native.o"
objcopy --dump-section ".eh_frame=$tmp/gas.cfi" "$tmp/gas.o"
cmp "$tmp/native.cfi" "$tmp/gas.cfi"
readelf -Wrwf "$tmp/native.o" >"$tmp/frames"
grep -q 'R_X86_64_PC32 .*\.text + 0' "$tmp/frames"
grep -q 'R_X86_64_PC32 .*\.text.cfi_sample + 1' "$tmp/frames"
grep -q 'DW_CFA_advance_loc4: 65536 ' "$tmp/frames"
cat >"$tmp/host.c" <<'SRC'
#define _GNU_SOURCE
#include <dlfcn.h>
#include <string.h>
#include <unwind.h>
static unsigned reached;
extern void ias_frame(void);
static _Unwind_Reason_Code visit(struct _Unwind_Context *context, void *unused) {
    (void)unused;
    Dl_info info;
    if (dladdr((void *)(_Unwind_GetIP(context) - 1), &info) && info.dli_sname) {
        if (!strcmp(info.dli_sname,"ias_frame")) reached |= 1;
        if (!strcmp(info.dli_sname,"main")) reached |= 2;
    }
    return _URC_NO_REASON;
}
void probe_unwind(void) { _Unwind_Backtrace(visit, 0); }
int main(void) {
    ias_frame();
    return reached != 3;
}
SRC
for object in native gas; do
    "$cc" -O2 -fomit-frame-pointer -fasynchronous-unwind-tables -rdynamic "$tmp/host.c" "$tmp/$object.o" -ldl -o "$tmp/$object"
    "$tmp/$object"
done
objcopy --remove-section=.eh_frame "$tmp/native.o" "$tmp/no_frame.o"
"$cc" -O2 -fomit-frame-pointer -fasynchronous-unwind-tables -rdynamic "$tmp/host.c" "$tmp/no_frame.o" -ldl -o "$tmp/no_frame"
if "$tmp/no_frame"; then
    echo "unwind control unexpectedly passed without CFI" >&2
    exit 1
fi
echo 'native AMD64 CFI: GNU as byte parity, two PC32 relocations, unwind execution and no-frame control passed'
