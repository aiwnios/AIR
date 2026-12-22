# AArch64 shifted integer register forms

The guest assembler and AIR native encoder share final register, shift,
and count fields. The guest still selects its original CSV rows and
keeps its existing syntax: `ADD W1,W2,W3,LSL,31` and
`ORR X1,X2,X3,ROR,63` are examples. These rows interpret register 31 as
ZR, not SP. W counts are 0–31, X counts 0–63, and ROR belongs to the
logical family only. Unshifted forms, ADD/SUB extended registers and
other instruction classes do not change; the disassembler is unchanged.

This fixes the former use of the shift selector in the destination
field and loss of the shift count. When an extended-row qualifier leaves
a trailing count, the guest resumes its row search instead of treating
that partial match as the instruction. This lets ADD/SUB LSL reach the
shifted row without changing accepted bare extended forms.

To check a fresh AArch64 HCRT drive,
run `python3 tests/aarch64/check_assemblair_shifted.py AIWNIOS DRIVE SYSROOT`.
The oracle uses QEMU and `llvm-mc` and can optionally compare
`BASE_AIWN BASE_DRIVE` without executing the old faulty code.
