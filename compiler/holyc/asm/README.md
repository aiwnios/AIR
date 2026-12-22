# HolyC assembler encoding boundaries

HolyC keeps its existing guest syntax, opcode selection and fixups. On
AArch64, scalar register-offset `LDR` and `STR` for W/X and `LDRSW`
share the final AIR fields with the switch-table emitter when the index
uses UXTX or SXTX. The selected CSV row still distinguishes the operand
width and interprets register 31 as SP in the base field and ZR in the
target or index field. The guest checks that the scale is zero or the
selected access size (4 or 8 bytes); the shared packer receives only the
normalized scale bit. This corrects the former exchange of the data and
base register fields in those rows. W-index extensions, other
register-offset opcodes, and different address families are unchanged.

From a freshly bootstrapped AArch64 HCRT drive, run
`python3 tests/aarch64/check_assemblair_reg_offset.py AIWNIOS DRIVE SYSROOT`
from the repository root. The test uses QEMU and `llvm-mc` to check the
guest's emitted bytes and execute both word and doubleword accesses.
