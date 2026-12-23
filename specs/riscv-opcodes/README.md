# Pinned RISC-V International opcode sources

The unmodified `rv_i`, `rv64_i`, `rv_m`, `rv64_m`, `rv_f`, `rv_d`,
`rv64_d`, `rv_a`, `rv64_a` (upstream `extensions/`) and
`arg_lut.csv` files are from [riscv-opcodes at a97ddb2](https://github.com/riscv/riscv-opcodes/tree/a97ddb2afb310d34f681ef0e41845a4130b5decb).
The complete upstream BSD-3-Clause notice and full commit ID are retained
alongside them. Update the pin, checksums and admitted output deliberately.

```sh
python3 compiler/tools/gen_rv64_opcodes.py
python3 compiler/tools/gen_rv64_opcodes.py --check
```

The generated C snapshot (73 rows) selects 40 rows already supported by both
consumers: conditional branches, JAL/JALR, LUI/AUIPC, GPR loads and stores,
basic register-register/immediate integer operations, and the three
64-bit shift-immediate forms.
It also selects 33 HolyC-only rows: eleven M-extension rows, three word
shift immediates, six RV64I word arithmetic forms, five RV32F arithmetic
forms, and eight mixed-register RV64D conversions/moves. The FP forms
with an upstream `rm` operand bind it to the guest's existing implicit
RTZ and keep the existing register banks and arity. The D block is
installed in its original place and order. The standalone parser does not
accept these rows. The legacy `MULHS` (ISA MULHSU) and `MULHSU`
(ISA MULHU) spellings remain unchanged outside the table.
It records mask, match and operand shape, not per-mnemonic packing or
object-writer policy. It verifies non-overlapping complete fields,
normalized operand shape, unique encodings and exact pinned input bytes.

The same generator compiles the ordered `holyc-rv64-compat.csv` manifest
into `compiler/holyc/asm/Rv64OpcodeCatalog.HC`, baked into HCRT.
All 137 guest registrations come from it: 100 derive fields from pinned
ISA rows, while 37 explicitly preserve aliases, legacy fields, or the
intentional historical duplicate in original order. There is no runtime
CSV, generated-source, Python, or network dependency. The stock typed
encoder still owns immediate ranges, exact little-endian storage and
symbolic branch/jump fixups.

The existing host flag selects the previous default versus legacy guest
registration order and the standalone lookup mode. Configure with
`-DAIR_EXPERIMENTAL_RV64_OPCODE_TABLE=OFF` for the legacy mode. To switch
only guest ordering in a matching default build, Aiwnios's HolyC assembler
honours the Aiwnios runtime knob `AIR_RV64_GENERATED_OPCODES=0` for one run;
AIR itself does not read that variable.
Other mnemonics, pseudo-ops, aliases, relocations and target features are
not newly accepted. The binary install includes the upstream notice.

A fresh RV64 HCRT can run the exact parity check:

```sh
python3 tests/rv64/check_assemblair_opcode_rows.py AIWNIOS DRIVE /usr/riscv64-linux-gnu
python3 tests/rv64/check_assemblair_opcode_catalog.py AIWNIOS DRIVE /usr/riscv64-linux-gnu
```

This verifies both guest modes and row counts, signed immediate and
symbolic output in both standalone builds, and little-endian byte parity
with GNU and LLVM.

The related `check_assemblair_address.py` and `check_assemblair_upper.py`
exercise the generated and legacy memory/upper handlers and real fixups.

See the [HolyC opcode boundary checkpoint](../../../tests/rv64/README.assemblair-opcode-boundary.md)
for the remaining manual registrations and verified compatibility gaps.
