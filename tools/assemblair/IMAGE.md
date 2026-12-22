# What still owns assembly in an Aiwnios image

A host runs the tool; a target is the instruction set it writes. The
standalone C11 utility can emit subsets of x86-64, AArch64, RV64, s390x
and Elbrus-v3 independently of its host OS/ISA. It does not emit Wasm.
Native x64 HolyC uses AIR for a bounded fixed-operand byte API and the
default raw AsmBuf and proved single-label compiled-inline routes for near
CALL, JMP and Jcc. The checked x64 source contract is still explicit;
native AArch64/RV64 guests use their shared fields without a new switch.
See the [assembly routes and cutover status](../../../docs/assemblair-status.md)
and the [x64 HolyC API and cutover inventory](../../docs/HOLYC_X64_ENCODE.md).

## Compiler layout

The guest assembler/disassembler files formerly under `Src/` now live
under `compiler/holyc/asm/` with the same basenames: `Asm*.HC` (including
`AsmLib.HC` and `AsmResolve.HC`), `UAsm*.HC`, and the AArch64/x64 opcode
tables and their inputs. `Src/FULL_PACKAGE.HC` still selects the same
target pair in the same order, including AArch64 after KMain.
`Src/Compiler.HC` still includes AsmLib before, and AsmResolve after,
the parser/codegen group. `Src/ADbg.HC` still selects the E2K and s390x
disassembly fallbacks. Staged T: drives and runtime asset packages include
`compiler/holyc/asm/`, not the rest of the C compiler source.

This separates compatibility syntax, opcode selection, debugger/disassembly
tables and guest relocation handling (HolyC) from shared typed field
packing and standalone syntax adapters (`compiler/tools/assemblair/`
and `compiler/include/air/risc64_bits.h`). Assemblair's CLI handles explicit
x64, AArch64, RV64, s390x and E2K subsets, either one statement or a multiline
source file yielding raw bytes with local-label fixups. For x64, AArch64 and
RV64, `--elf` produces a relocatable little-endian ELF64 object via AIR's shared
`ias_elf` writer. It supports canonical `.text`, `.rodata`, `.data` and `.bss`
sections with data, zero-fill and alignment directives. `--export` gives a
named local label global visibility as `STT_FUNC` in `.text` or `STT_OBJECT`
in data. Explicit external declarations (`--extern` / `.extern`) support direct
branch and call relocations (`R_X86_64_PLT32`, `R_AARCH64_JUMP26`,
`R_AARCH64_CALL26`, `R_RISCV_JAL`). s390x and E2K remain raw-only.
See the [README](README.md).
The guests use shared RV64 R/I/S/B/U/J packing and ordinary AArch64
register/immediate fields. RV64 FENCE, unconverted x64/AArch64 paths and
the s390x guest encoder retain their existing lowering. Moving the sources does not
remove an assembler or change any guest instruction syntax.

## Inclusion and consumers

| Image path | Source included or consulted |
|---|---|
| x86-64 native | `Src/FULL_PACKAGE.HC` includes `UAsmX64.HC`, then `AsmX64.HC`. The former loads the native generated C rows, or includes generated `X64Opcodes.HC` on fallback hosts. Both assembly and disassembly consume the same rows; removing the mnemonic/operand tables breaks more than byte generation. |
| RV64 native | The same package selects `UAsmRiscV.HC` plus `AsmRISCV.HC`, not x64. The opt-out QEMU smoke booted its own HCRT and a real `asm { ADDI s2,zero,77 };` wrote the R18 HolyC variable. |
| AArch64 native | `UAsmARM64.HC` and `AsmARM64.HC` are included after KMain. No x64 encoder is selected. |
| s390x native | The package includes `AsmS390X.HC`; `ADbg.HC` supplies `UAsmS390X.HC` in the debugger. |
| E2K | The package does not select a legacy x64 encoder. `ADbg.HC` includes the E2K disassembler. The statement frontend rejects x86-style inline asm here. The standalone E2K path reuses AIR's bundle encoder; it does not change this guest path. |
| Wasm HCRT | The bootstrap selects TARGET_WASM; it does not include any TARGET_X86 asm pair. The statement frontend rejects native inline asm; `Uf` uses Wasm image/function-body information. |
| JVM | The desktop image **builder** uses the native x64 HCRT as its seed and captures typed compiler IR. Emission and packaged methods are filtered by explicit capture/dependency recipes in `ports/jvm/tools`; one cannot infer that the JAR contains or executes an x64 encoder simply because the seed does. An exact JAR member/size claim needs a concrete packaging build. |

The C bootstrap in `c/main.c` drives FULL_PACKAGE, emits STAGE1.HC and
compiles HCRT_TOS.HC → FULL_PACKAGE. The self-hosted HolyC statement parser
then calls PrsAsmBlk for ordinary blocks and standalone opcode statements.
Expression thunks, frame-symbol lookup, labels/exports, patch collection
and native/AOT relocation serialization are HolyC services today, not
operations in a portable one-instruction assembler. AsmBuf returns an actual
guest buffer with resolved patches. DisasmBuf/Uf/Un are debugger services,
not syntax adapters.

## Native x64 opcode row data

Matching in-tree native x64 CMake builds initialize the existing HolyC
opcode hash and decoder buckets from the pregenerated native
compiler/src/x64_opcode_rows.c table. This is the original ordered guest
row subset of the same CSV data, not a second opcode source. The bridge
copies scalar row fields and the guest owns its alias and display
strings. Other build configurations keep the generated X64Opcodes.HC
fallback. No runtime source file or CSV parsing is needed for native row
loading.

After HolyC parses operands, default USE64 assembly delegates plain
MOV, ADC, ADD, OR, AND, SBB, SUB, XOR, CMP and TEST register pairs at
8/16/32/64 bits, including extended GPRs. The CSV-derived guest index
preserves the latest same-length row in source order. The shared IAS
descriptor independently admits the selected ModR/M direction and owns
the REX, prefix, opcode and operand fields. There is no reparse or
preliminary guest encoding. Ordinary byte forms keep their redundant
legacy REX.W; AH/CH/DH/BH now use no REX, and any combination of one of
them with a REX-only byte register is rejected instead of silently
selecting SPL/BPL/SIL/DIL. R8W and R9W are registered as word operands.

Fixed signed 32-bit constants in USE64 MOV R8D–R15D now use the same
native IAS encoder. They keep the old six-byte layout, but remove an
incorrect REX.W that made the CPU read eight immediate bytes instead
of four. The operand width and zero extension are unchanged from the
intended 32-bit instruction. This route does not change symbol sizing,
immediates outside the historical signed range, low registers or other modes.

USE64 ADC, ADD, AND, CMP, OR, SBB, SUB and XOR with a nonaccumulator
R32/R64 and a fixed signed immediate also use the generated guest index
and common IAS fields. For these group rows the shortest encoding is
the signed imm8 form (83) exactly for −128…127; larger signed 32-bit
values use imm32 (81). ModR/M, REX, sizes and bytes match the prior
guest. Accumulator aliases, TEST's alternate group, symbolic immediates,
and anything with a memory operand still use their existing paths.

Unadmitted forms (including XCHG's alternative directions/accumulator
encoding), custom opcode registration, other immediates, memory, and
other modes retain the existing guest path. Symbols, resolution, AOT layout
and decoder rules are unchanged; the legacy assembler as a whole
is not yet removable. The native HCRT
row test checks every
materialized mnemonic/decoder record plus selected legacy/VEX bytes
and disassembly. Its optional baseline and source-free drive checks
compare the same receipts against the earlier HCRT and a fresh boot
built without the fallback HC source.

A default USE64 cohort now also delegates whole R64 MOV loads/stores
and LEA to the generated IAS descriptors, without legacy sizing first.
It accepts an actual 64-bit base, optionally one 64-bit index with scale
1/2/4/8, and a resolved signed numeric displacement. Inferred or explicit
qword operands retain the original REX, ModR/M, SIB and displacement
bytes: bare RSP keeps its historical forced disp32, indexed RSP/R12 use
ordinary sizing, and R12 is a legal index via REX.X. Bare R12, RSP as an
index, and no-base forms remain on their existing paths; 32-bit operands
or addresses, segment overrides, immediates and all symbolic/frame/RIP
fixups are likewise outside this native route. No additional syntax
or normalization of unresolved expressions is introduced.

Write the base before a scaled index, for example
`LEA R8,[RBX+R12*4-8]`. An index-first spelling such as
`[R12*4+RBX-8]` is rejected with a source diagnostic, rather than treating
`RBX` as a term in the displacement expression. This does not add
index-only or symbolic address forms. Width and mode restrictions above
still apply, and the same based syntax is used by AsmBuf, JIT and AOT.

## Native HolyC register-only VEX

Ordinary native x64 `asm { ... };` and `AsmBuf` can select verified
USE64 VEX forms with three same-width registers, for example
`VADDPS XMM8,XMM1,XMM15`, `VPADDD YMM0,YMM1,YMM2`, and
`VPERMD YMM15,YMM7,YMM8`. HolyC passes the mnemonic, width and register
numbers to the same generated AIR descriptors and byte emitter used by
Assemblair. No generated vector opcode rows or YMM names enter the guest
hash. YMM0–YMM15 are recognized only as unresolved register tokens in
this operand context. For an existing two-operand mnemonic, the initial
YMM register tokens must be followed by visible commas in the same source
fragment (ordinary whitespace is allowed). This keeps legacy forward
symbolic operands such as `YMM0[RAX]` on their original path. The native
assembler does not infer a third operand for legacy two-operand
instructions, and custom row registration retains the old path.

In an Assemblair-enabled native build, the same guest parser also hands
resolved three- or four-operand VEX recipes to C Assemblair (for example
`VPSLLD YMM8,YMM15,7` and `VSHUFPS XMM9,XMM3,[R12+R13*4+128],0x93`).
The host selects the generated descriptor using typed vector registers,
an optional immediate and an optional unsized base/index memory operand.
Explicit memory sizes, non-64-bit addresses, symbolic/segment/RIP fixups,
ZMM/EVEX, decorators, naked opcode statements and checked `asm(...)` are
outside this route. The individual instruction's bytes and length come
from the descriptor; the surrounding guest blob still owns labels/fixups.
Two-operand legacy forms retain their original bytes. Neither UAsm nor the
debugger's opcode tables are changed. Some newly admitted bytes may not have
a multi-operand rendering in the old decoder. These instructions require the corresponding CPU/OS AVX
capabilities when executed; byte assembly itself does not require AVX.

`AsmBuf` can also give C AssemblAIR the complete raw text, before starting
HolyC's lexer, in native x64 builds with AssemblAIR enabled. Initially this
handles a fixup-free `asm { ... };` containing up to eight generated VEX
register triples, with the default USE64 mode or an initial `USE64`. The
shared C parser and the same generated RRR selector produce provisional
bytes for the whole block. Before publishing, HolyC validates the source
names against the live guest hash, so macros, redefined registers and
custom opcode registrations still win. A declined candidate changes no
bytes, hash counts, symbols or relocations. Mixed blocks, labels, comments,
expressions, other modes and legacy or broader syntax go through the
original guest parser in full. Compiled inline ASM, checked ASM, opcode
rows, disassembly and symbol/fixup behavior are unchanged.
Normal asm has the same opaque effects and register/ABI responsibilities as
before. This slice is qualified on native Linux x64.
`ctest -R aiwn_holyc_x64_native_vex` checks native HCRT bytes against
GNU, the unchanged old instructions/labels, rejected operands, and
real JIT/AOT execution on an AVX-capable Linux host.

## What cannot be deleted yet

The shared encoder does **not** copy the full HolyC opcode database. The
enabled host links AIR's existing x64 IAS kernels; the guest still recognizes
its original HolyC syntax and consults its existing instruction tables.
Normal inline assembly/AsmBuf can bypass final legacy encoding for a verified
subset; unsupported forms and unconverted sizing/validation still use the old rows. Checked
blocks skip the legacy encoder after parsing, but still use its opcode/operand
recognition. Removing all of AsmX64, UAsmX64, X64Opcodes, or the shared x64
hash would break interactive assembly, disassembly, or existing HCRT inputs.

The legacy x64 ModRM helper has non-canonical choices (e.g. RSP-based
displacement width), and base-less operands reserve guest relocation records.
Any replacement must preserve lengths, fixups, address modes and historical
diagnostics, including USE16/USE32 and unresolved labels. Existing API and
real HCRT comparisons are more useful than counting identical mnemonics.
The long x64 AsmTest function is an interactive test fixture, **not** the
production assembler. Dropping its embedded example string would not show
that a production encoder had been replaced.

## USE16 packing no longer has a guest copy

The x64 HolyC `EncodeSib16` entry keeps its six-argument guest ABI but now
always calls the x64 host's built-in resolved ModR/M encoder. The underlying
`air/x64_addr16.h` primitive is also available through AIR's x64 IAS helper.
The default build no longer includes a second encoder and does not need
`AIWN_EXPERIMENTAL_ASSEMBLAIR`, AIRcc, or a new external AIR checkout for the
bridge. Use a matching Aiwnios runtime and HCRT when rebuilding the image.

This covers the same eight resolved address forms, historical mode choice
and low-16-bit displacement truncation, optional output pointers, and old
rejection behavior. Opcode selection and prefix order, base-less/symbolic
relocations, 32/64-bit encoders, and UAsm/disassembly are unchanged. USE16
byte output is for cross-assembly; it does not add 16-bit addressing to
long mode or replace any other assembler.

Run `ctest -R aiwn_assemblair_addr16` in a paired native AIRcc build (both
assembler-switch settings work), or run the same GNU `.code16` oracle
and real HolyC AsmBuf fixture against a booted native drive:

```sh
python3 tests/backend/check_assemblair_addr16.py --native /path/to/aiwnios /path/to/drive
python3 tests/backend/report_assemblair_addr16_image.py old/HCRT2.BIN new/HCRT2.BIN
```

The test covers 960 accepted vectors (704 checked against GNU bytes) and
354 rejected forms. The HCRT report distinguishes the removed guest span
from total image size, including a real relocation to the built-in bridge.

## Resolved 32/64-bit address lowering

For ordinary numeric base/index memory operands in USE32 and USE64, the x64
HolyC guest and AIR IAS use the portable `air/x64_mem_fields.h` layout and
byte packer. Both sizing and final encoding use the same return length. The
new default route covers resolved fixed memory operands other than indirect
call/jump: the guest still picks opcodes and prefixes, and its unresolved
address path still owns relocation sizing and serialization. Legacy bare
RSP retains a forced disp32; the irregular bare-R12 form and unrepresentable
addresses stay on the guest path. This adds coverage even for instructions
outside the typed statement subset, such as INC. It does not remove all of
the guest `EncodeSib` routine. The broader experimental selector is
unchanged.

Both modes compare 553 native HolyC `AsmBuf` outputs to GNU as and check the
USE32 prefix and bare-R12 fallback bytes. The paired opt-in test also checks
1,099 native AIRcc IAS encodings against GNU as with external fallback
disabled. The address traces prove the opt-in route ran; compatibility
cases, including USE16, stay enabled. On a paired default Linux x64 boot the
HCRT grew by 24 bytes (5,521,207 → 5,521,231) with the same patch-table offset.
This is encoder sharing, not an image-size or compile-speed win.


## RV64 typed packing used by the normal HolyC guest

The native RV64 guest's existing R/I/S/B/U/J format functions now call
the same typed bit-packing primitives used by standalone Assemblair and
AIR codegen. No enable flag or new guest syntax is required. The guest
continues to select opcode rows, parse registers and operands, and resolve
local labels; initial B/J emission and the existing post-label
re-encoding go through the shared packers. FENCE packing and the rest of the guest assembler are unchanged. In particular, existing
guest extensions outside the standalone subset retain their existing
opcode handling.

Reproduce with a booted RV64 T: drive and a matching native Aiwnios binary:

```sh
python3 tests/rv64/check_assemblair_shared.py   build-assemblair/assemblair build-rv64/aiwnios rv64-drive /usr/riscv64-linux-gnu
```

This runs real HolyC integer assembly and the legacy MUL extension, and
compares 24 bytes produced by actual guest parsing and forward-label
fixup against standalone Assemblair. It compares old and new builds
without requiring the guest to parse the standalone assembly dialect.
The S/U/J regression additionally executes a stack store/load and a
forward JAL, then compares the emitted bytes to Assemblair and LLVM.
It checks the existing exported helpers directly, including the old
S-helper bits above U32 (not used by instruction emission):

```sh
python3 tests/rv64/check_assemblair_shared_suj.py \
  build-assemblair/assemblair build-rv64/aiwnios rv64-drive /usr/riscv64-linux-gnu
```

The RV64 guest changes do not replace the target parser or fixup logic.


## Ordinary AArch64 fields used by the normal HolyC guest

After the existing parser selects an opcode row, matching unshifted
register ALU instructions, add/sub immediate forms and scalar
unsigned-offset loads/stores use the same R and I12 bit packers as AIR and
standalone Assemblair. The scalar set includes byte/halfword LDR/STR,
byte/halfword signed loads, LDRSW and ordinary W/X LDR/STR. Guest register
spellings and offset truncation are unchanged; SIMD and PRFM stay on their
legacy path. The guest checks the generated row’s field
layout; alternate layouts fall back to the existing setter. It still
selects the opcode and therefore the SP/ZR meaning of register 31.
Its grammar, label and relocation handling, shifted/extended operands,
logical-immediate table and debugger disassembly are unchanged. These
normal native build paths need no new enable flag.

```sh
python3 tests/aarch64/check_assemblair_shared.py   build-assemblair/assemblair build-aarch64/aiwnios aarch64-drive aarch64-sysroot
```

With a matching booted AArch64 T: drive this executes a guest-emitted
stack/memory/ALU body, compares 15 guest instructions with Assemblair
(and LLVM when available), and checks the pre-change bytes for a
separate logical-immediate and forward-label fixup case.

The additional scaled scalar forms can be checked against LLVM and a matching
prior guest (including legacy wrapped offsets) with:

```sh
python3 tests/aarch64/check_assemblair_shared_scaled.py \
  build-aarch64/aiwnios aarch64-drive aarch64-sysroot [prior-aiwnios prior-drive]
```

### Immediate B/BL in the native guest

The generated B/BL row's exact imm26 layout uses the shared word-displacement
packer in both initial HolyC assembly and final local-label fixup. This does
not change accepted expressions, guest operand truncation, branch-symbol
handling, or the guest's existing AOT relocation diagnostics. Other
native-guest branch formats keep their previous paths.

```sh
python3 tests/aarch64/check_assemblair_shared_branches.py \
  build-assemblair/assemblair build-aarch64/aiwnios aarch64-drive aarch64-sysroot
```

The check traces the selected packer before and after fixups, independently
verifies the emitted words and executes backward and forward branches and
calls in a real guest under QEMU.

### Indirect register branches in the native guest

The generated BR, BLR and RET rows use the shared Rn field packer for
X0–X30. As before, a bare HolyC RET emits no instruction; this does not add
the standalone parser's default-register syntax. The legacy X31 encoding
fallback, ERET/DRPS and AOT behavior are unchanged.

```sh
python3 tests/aarch64/check_assemblair_shared_indirect.py \
  build-aarch64/aiwnios aarch64-drive aarch64-sysroot [prior-aiwnios prior-drive]
```

The check compares all three register forms against LLVM and executes a
forward indirect call and tail jump between guest-emitted buffers. It never
executes the X31 fallback words.

### Conditional branch in the native guest

The generated `B_cond . condition` row with its exact cond/imm19 fields now
shares the standalone word-displacement packer. The existing condition names,
byte displacement conversion, label passes and AOT restrictions are unchanged.
This does not change the native-guest CBZ/CBNZ paths or accept standalone syntax.

```sh
python3 tests/aarch64/check_assemblair_shared_cond19.py \
  build-assemblair/assemblair build-aarch64/aiwnios aarch64-drive aarch64-sysroot
```

The check compares all 16 condition encodings and traces both initial and
resolved words. A branch body executes taken and untaken branches, including a
backward target, in a real guest under QEMU.

### Local compare branches in the native guest

Native CBZ/CBNZ local JIT fixups now convert the resolved byte displacement to
words before packing the checked generated imm19/register layout. Previously
a label eight bytes away encoded a branch 32 bytes away. This applies only to
a single locally scoped symbol defined by the asm blob (with an optional
expression addend). Misaligned or out-of-range displacements are rejected.
Initial numeric/pre-scaled fields and nonlocal expressions retain their
existing handling. Rejection removes the failed block's own definitions
(including provisional exports) and scoped reference placeholders before
reporting the error. A previous same-name definition, unrelated symbols,
and successful exports remain available. B_cond and AOT restrictions are
unchanged.

```sh
python3 tests/aarch64/check_assemblair_shared_cb19.py \
  build-assemblair/assemblair build-aarch64/aiwnios aarch64-drive aarch64-sysroot
```

Append a prior Aiwnios binary and its matching drive to verify the exact old
misencoded words without executing them. The updated guest executes both branch
directions, checks the signed endpoints, and verifies unchanged numeric fields.

### MOVZ/MOVK halfword shifts in the native guest

The existing three-operand HolyC forms (for example `MOVZ X0,0x1234,48`)
now encode the third operand, which was previously ignored. It accepts both
the native disassembler's halfword indices (0–1 for W or 0–3 for X) and their
LSL bit counts (0/16 for W or 0/16/32/48 for X). Other values are refused.
Existing immediate-field truncation and the grammar are unchanged; MOVN
remains on its previous path.

```sh
python3 tests/aarch64/check_assemblair_shared_wide16.py \
  build-aarch64/aiwnios aarch64-drive aarch64-sysroot [prior-aiwnios prior-drive]
```

The check compares LLVM encodings and executes both widths in QEMU. The
optional prior binary is only used to read its emitted words, not to execute
the old wrong bodies.

### W logical-immediate correction

The AArch64 guest's W-width AND/ORR/EOR/ANDS now use AIR's canonical
width-aware logical-immediate encoder. These forms no longer use the
historical projection of 64-bit masks, which could set the reserved
`N=1` bit and accepted zero. The normal signed 32-bit spelling `-2`
now produces the same legal field as `0xfffffffe`. Zero, all ones and
values outside an unsigned or signed 32-bit spelling are rejected.

This is not a table retirement. `ArmImmTab.HC` and `Val2ImmSImmR`
remain unchanged: the latter is a guest export and is also used by the
distinct legacy bitfield and X-width instruction paths. The old lookup
scans only the first 2,667 pairs of the 5,334-pair table. The focused
guest test verifies the old lookup result and exact legacy X/bitfield
bytes while exercising both corrected W results in QEMU:

```sh
python3 tests/aarch64/check_assemblair_logical_w.py \
  build-aarch64/aiwnios aarch64-drive aarch64-sysroot
```

The independent portable `arm64_logical_fields` test reconstructs all
valid decoder fields and aliases at both widths (1,302 canonical W
masks, 5,334 canonical X masks).
