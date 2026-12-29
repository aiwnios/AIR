# Assemblair: typed x86-64 slice

Assemblair is the typed instruction layer used by the paired native Linux
x64 build. `AIWN_EXPERIMENTAL_ASSEMBLAIR` defaults on for an eligible build;
set it to `OFF` to test the compatibility path. This build setting does not
select the checked HolyC source contract or change GNU constraints.
To exercise both clients, build `aircc airc23-fe` and run
`ctest -R aiwn_assemblair_route`. GAS input under `aircc -fintegrated-as`
uses the typed path where supported and the wider IAS parser otherwise.
Native x86-64 ELF AIRcc defaults to integrated assembly unless configured otherwise.
See the assembly routes and cutover status.

In the matching HCRT, ordinary `asm { ... };` and `AsmBuf` use the real
HolyC parser and pass resolved scalar, register, and simple base/index operands
directly to the same encoder (there's no conversion to assembly text). Legacy
instruction selection still decides validity and layout. Its sizing pass
captures the selected bytes: the shared result is used only when it reproduces
them exactly. A shorter displacement can be retried as disp32. Labels,
fixups, frame symbols, base-less and 32-bit addresses, aliased high/low byte
registers 4–7, and all other unverified forms use the existing encoder. This
changes neither legacy scheduling/volatility nor the meaning of register
pins, and does not change pre-existing HolyC label/relocation behavior.
`AIWN_ASSEMBLAIR_TRACE=1` reports the instructions actually emitted by the
shared HolyC path.

## Portable one-instruction tool

Build from this directory without building Aiwnios or AIRcc:

```sh
cmake -S tools/assemblair -B build-assemblair
cmake --build build-assemblair
ctest --test-dir build-assemblair
build-assemblair/assemblair holyc 'MOV RAX,[RDI+RSI*8]'
# 488b04f7
build-assemblair/assemblair att 'call helper@PLT+7'
# e800000000   plt32 offset=1 symbol=helper addend=3
```

In the `holyc` and `att` modes, printed bytes target x64 regardless of host. A fixup in the listing
must be applied by a caller; these bytes are not a linked program. Unknown
syntax exits unsuccessfully without issuing a byte listing. This is not a
full GAS/ELF driver. The CLI has been built and run on Linux x64, Linux
RV64 under QEMU, and Emscripten/Node; a MinGW-w64 PE executable was also
cross-built. Other host toolchains and target ISAs are not implied. See
[image inclusion and remaining responsibilities](IMAGE.md).

Each x64 parser adapter turns **one** statement into an AssemblairInsn with a
width and typed operands. Binary instructions are destination-first regardless
of source dialect. Register indices, byte widths and immediate bit patterns
are separate from symbol spellings. The encoder returns up to 15 bytes plus
an optional typed PC-relative fixup. Fixup offsets are relative to the returned
instruction; the addend includes the shared encoder's PC bias.

Assemblair passes that record directly to the IAS x86-64 encoder. The
existing AT&T assembler still parses its original syntax and calls the same
move, effective address, integer ALU, branch and nullary encoding kernels.
Both routes use the same relocation finalizer. The typed route neither
formats nor reparses instruction text. It validates operand widths and
symbol grammar before encoding, and maps target fixups to the Assemblair result. Only the ELF writer translates
these to ELF relocation numbers. No ELF headers are needed to build the
standalone utility.

### Native x64 field tables

The shared typed MOV/MOVABS, LEA, integer ALU, CALL/JMP/JE/JNE and RET/NOP
now select generated descriptors from the original `X64_ops.csv`. The
same selected plain-GPR forms are available in IAS, which additionally
uses the generated Jcc aliases and relative/indirect route records.
The generator admits only existing verified operand shapes; guest
compatibility rows for other variants are not a promise of ISA coverage.
No per-mnemonic code supplies the keyed encodings for these forms.

Native legacy and VEX descriptors share the opcode field packer.
The legacy selector retains the previous choices for accumulator and
sign-extended immediates, while the branch selector leaves symbol fixup
and exact current-location shortening to IAS. IAS also selects the
inc/dec, unary arithmetic, condition-set, register/memory push and pop,
bit scan, BT/BTR/BTC, rotate/shift, and CL-based SHLD forms from those
descriptors. The remaining incumbent fixed, REP/string, x87, SSE move,
extension move, XCHG, BTS and two-operand IMUL paths select descriptors
too. Exact grammar, inferred widths, and immediate choices do not expand.
The selector still distinguishes semantic policies (e.g. high-byte
registers must not be encoded with REX, and EAX/EAX exchange cannot use
the NOP alias). Three selected native corrections, for BTS register,
two-operand IMUL and FLD m80, are explicitly marked `verified:ias` in the
extra CSV rather than using incomplete historical rows; legacy guest
output excludes them. The guest and decoder keep compatibility selection in
this patch; the checked typed adapter continues to use the established
shared subset.

From the repository root, rebuild or check the selected legacy C table:

```sh
python3 tools/gen_x64_opcodes.py generate-legacy
python3 tools/gen_x64_opcodes.py generate-legacy --check
```

## Admitted syntax

- Register/immediate MOV, ADD, ADC, SUB, SBB, AND, OR, XOR, CMP and TEST,
  with ordinary low GPRs of matching width.
- Integer MOV to/from one memory operand, including a sized immediate store;
  LEA from one memory operand to a 16/32/64-bit GPR. Ordinary addressing
  uses 64-bit base/index GPRs, scale 1/2/4/8 and a signed 32-bit displacement.
  AT&T admits plain symbol + addend only with `(%rip)`; HolyC admits explicit
  `[RIP+label]` and `[RIP+label+signed_addend]` (or `-signed_addend`). Bare
  `[symbol]` and numeric `[RIP+disp]` are not admitted in standalone `holyc`
  mode. The parsed memory record contains neither a relocation code nor an
  object-writer decision.
- Direct CALL, JMP, JE/JZ and JNE/JNZ to named symbols; explicit GNU PLT
  references on the AT&T side. No local-label resolution is performed here.
- RET and NOP.
- A small AT&T adapter (GNU source-first order, optional width suffixes and
  explicit MOVABS) and a HolyC/Intel-style adapter (case-insensitive opcode
  and register names, destination first, no dollar prefix on immediates).
  Only unambiguous decimal and hexadecimal integers are admitted.

## Generated VEX and EVEX forms

Native IAS and the standalone AT&T and HolyC-style statement tools share a
role-driven vector encoder. The Intel XED NDS catalog covers 242
packed XMM/YMM forms and 22 scalar XMM forms. Packed r/m operands have
full vector width; scalar r/m operands use XMM registers or m32/m64
memory. The same catalog also
provides 32 reserved-vvvv transfer forms: 17 register/load forms and
15 memory-only stores, covering aligned, unaligned, duplication, and
some non-temporal transfers. The 20 VEX packed immediate shift forms use
vvvv as the destination and ModR/M.reg as the opcode group; their source
operand is register-only. The 51 reserved-vvvv unary compute and conversion
forms use a same-width vector register or proven memory source, sometimes
narrower for XMM, and optionally an imm8. See the offline XED import
for exact coverage and regeneration. The generated vector catalog includes
1,015 descriptors: 487 VEX and 528 EVEX. Of the 416 packed EVEX compute
forms, 343 use NDS (including 144 read/write-destination forms such as
FMA and ternary logic), and 73 use reserved-vvvv unary input with optional
imm8. All have a same-width register or full-width memory source; proven
forms also accept element broadcast. Another 54 EVEX transfer forms cover
all three widths.
The 52 AVX512F scalar EVEX NDS forms use three XMM register roles, with
m32/m64 as the final source alternative. This includes scalar arithmetic,
FMA3 and several scalar imm8 operations (e.g. `VGETMANTSS`).
For example:

```sh
build-assemblair/assemblair att 'vshufps $0x1b,(%r13,%r12,4),%ymm11,%ymm15'
build-assemblair/assemblair holyc 'VSHUFPS YMM15,YMM11,[R13+R12*4],0x1b'
build-assemblair/assemblair att 'vaddps -8192(%r13),%zmm30,%zmm31'
build-assemblair/assemblair att 'vaddss 508(%r13),%xmm30,%xmm31{%k7}{z}'
```

The same AT&T statement works in a source file assembled by
`aircc -fintegrated-as`. VEX register indices are 0–15; verified EVEX forms use 0–31 at their
admitted widths. When both prefixes can represent the same undecorated
XMM/YMM instruction, the VEX form is canonical. High register indices
or EVEX-only decorations select the compatible EVEX form instead. A numeric
`disp(%rip)` is available in AT&T; the HolyC-style adapter uses ordinary
resolved base/index expressions. With a full ZMM memory tuple, automatic
selection uses compressed disp8 only for a suitable multiple of 64
and an actual base register. Numeric RIP-relative and no-base addresses
still use disp32. Independently verified ZMM register destinations may
use an optional merge mask k1–k7 or a mask followed by zeroing. For example,
`vaddps %zmm29,%zmm30,%zmm31{%k7}{z}` in AT&T and
`VADDPS ZMM31{k7}{z},ZMM30,ZMM29` in HolyC-style input. An omitted mask
uses aaa=0; explicit k0, standalone zeroing and source-operand masks are invalid. Verified EVEX memory
sources can broadcast m32 with `{1to16}` or m64 with `{1to8}`, as
specified by the form; e.g., `vaddps 508(%r13){1to16},%zmm30,%zmm31{%k7}{z}`.
For broadcast, compressed disp8 is scaled by the element (4 or 8 bytes)
instead of the normal 16/32/64-byte vector tuple. The decorator count
must equal vector width divided by element width (e.g. m32 in XMM uses
`{1to4}`). Rounding, symbolic vector displacements and forced EVEX
disp8 remain unadmitted.
Scalar/legacy two-operand forms, memory-size qualifiers and checked HolyC
inline-effect contracts are outside this slice. Legacy guest `AsmBuf` and
`UAsm` continue to use their separate compatibility table; the CLI's
HolyC-style spelling does not imply a guest cutover.

Author reviewed rows in `compiler/holyc/asm/X64_ops_extra.csv` with
`source=verified:vex` or `source=verified:evex`. Each row supplies the
architectural opcode fields, explicit width/feature, and ordered operand roles (`REG`, `VVVV`,
`RM`, optional `IMM8`). The lengths are independent; EVEX rows additionally specify the tuple.
No-vvvv VEX/EVEX loads use `REG:... , RM:...` roles and stores use
`MEM:... , REG:...`. When copying between registers the load encoding
is the canonical choice; the reverse store opcode requires real memory.
The EVEX transfers reserve vvvv and V' and can use a destination mask;
the `full+k` memory-store policy explicitly refuses zeroing. They do
not use a broadcast tuple. `import_xed_evex_transfers.py --check` with
the same two pinned files reproduces the 30 register/load and 24
store descriptors, independently of the NDS catalog.
Existing SSE-derived rows are not evidence of valid VEX arity or ISA
requirements. See Intel's [instruction set reference](https://www.intel.com/content/www/us/en/developer/articles/technical/intel-sdm.html),
Volume 2, for these instruction forms and the VEX field definitions.
The bulk ZMM import uses [pinned Intel XED AVX512F data](https://github.com/intelxed/xed/blob/0bcb6237345c5066726dcc08b3d87928df3b5b26/datafiles/avx512f/avx512-foundation-isa.xed.txt)
(Apache-2.0) as an offline reference, not a build or runtime dependency.
`tools/import_xed_evex.py path/to/avx512-foundation-isa.xed.txt --check`
requires the exact pinned file and verifies that the accepted rows agree
with the canonical CSV; `--output` instead writes a merged copy. Of 938
physical patterns, 284 prove 142 register/full-memory pairs at ZMM width.
The optional-width catalog is generated from the same commit's
[pinned Skylake XED records](https://github.com/intelxed/xed/blob/0bcb6237345c5066726dcc08b3d87928df3b5b26/datafiles/avx512-skx/skx-isa.xed.txt).
Of 1,860 physical patterns, 548 prove 274 register/full-memory pairs in
AVX512F_128 or AVX512F_256; no ZMM records are promoted to other widths.
This includes register destinations with an explicit read/write role as well
as reserved-vvvv unary forms. Each pair requires matching destination access
and exact opcode/prefix fields; unary conversion pairs must retain lane width.
Mask policies require XED MASK1 and ZEROSTR evidence. The 215 m32 and 201 m64
broadcast forms require separate XED `BROADCAST_ENABLED`, `BCASTSTR` and
element-size evidence; their suffix policies are `+b32` and `+b64`.

### Packed EVEX import boundary

The two pinned inputs contain 2,798 physical patterns. 832 are consumed
by this pass (416 register/memory pairs). The remaining 1,966 patterns
are accounted for below. The scalar and move importers cover some of the
separately handled rows; these skip counts are not a count of unsupported
mnemonics or distinct instructions.

| Reason excluded by packed compute import | Physical patterns |
| --- | ---: |
| Other ISA or width, not established AVX512F or AVX512F+VL here | 903 |
| Scalar records, handled by separate scalar imports | 288 |
| Move transfer catalog or special move tuple | 126 |
| VSIB gather/scatter addressing | 72 |
| Opmask result or dedicated control operand | 108 |
| Nonstandard opcode group or addressing fields | 60 |
| Embedded rounding/SAE/broadcast alternative | 78 |
| Explicit/implicit operand roles outside admitted shapes | 37 |
| Vector width, mask, or immediate role isn't modeled | 140 |
| Register width or r/m role isn't modeled | 46 |
| Non-full memory tuple or width | 66 |
| Mixed unary lane widths need explicit memory/type selection | 24 |
| Missing or duplicate physical alternate | 18 |
| Unknown map/prefix constraint | 8 |

`python3 tools/import_xed_evex_scalar.py path/to/avx512-foundation-isa.xed.txt --check`
checks the scalar subset of that same pinned file: 104 exact physical records
prove 52 unique register/memory pairs. `scalar32+kz` and `scalar64+kz` require
AVX512F (not VL), XMM roles, and the matching 4- or 8-byte displacement scale.
They retain destination merge/zero masks and do not support broadcast. The
import rejects embedded rounding/SAE alternatives, mixed-element conversions,
non-XMM destinations and ambiguous, register-only or memory-only variants.
Fixed scalar L'L=0 with EVEX.b=0 leaves the instruction's normal MXCSR behavior;
low unmasked forms still prefer VEX when both are available.

`VMOVSS` and `VMOVSD` have independent scalar transfer rows: 8 VEX and 6
EVEX. The two-operand forms require real m32/m64 memory and leave vvvv
reserved. An EVEX load can merge or zero its low lane and clears above
it; an EVEX store uses a merge-only memory mask. The three-register form
instead copies upper XMM lanes from vvvv even if the mask blocks the low
lane. Where the VEX register move can swap its ModR/M fields and shorten
from C4 to C5, the encoder uses the distinct pinned reverse opcode; EVEX
never needs that alias. Reg/reg without the upper-lane source is rejected.
Use `tools/import_xed_scalar_moves.py --vex path/to/avx-isa.txt --evex
path/to/avx512-foundation-isa.xed.txt --check` to reproduce the rows.

From the repository root:

```sh
python3 tools/gen_x64_opcodes.py generate-vex
python3 tools/gen_x64_opcodes.py generate-vex --check
```

The generated `tools/assemblair/x64_vex_forms.c` is checked in for bootstrap
and compiled into IAS. Builds need neither Python nor the CSV at runtime. Each
registered vector descriptor has register and multiple memory examples
in the GNU/LLVM byte oracle, for both standalone spellings and native IAS.
The scalar/legacy encoder paths and external GNU assembler default are
unchanged.

## Memory widths and limits

The default `AUTO` policy uses the shared encoder's shortest legal
displacement. A zero displacement with RBP or R13 still needs a byte;
RIP-relative and index-only SIB addresses always use four bytes. `DISP8`
requires a base register and a signed 8-bit displacement; `DISP32` forces
four bytes even for zero. RSP is invalid as an index, but R12 is valid.
The private AT&T adapter reads GNU's `{disp8}` and `{disp32}` prefixes for
supported memory instructions and rejects impossible requests instead of
substituting a different width. This does not change AIRcc's existing
AT&T parser. The HolyC-style adapter uses `[base+index*scale+disp]`
and accepts `I8`/`U8` through `I64`/`U64` at memory operands, e.g.
`MOV U64 [RAX],1`. Its default is `AUTO`, not a promise of an exact
legacy HolyC encoding. For example, Aiwnios `44cdac77`'s legacy
`AsmBuf` emits eight bytes for `MOV RBX,[RSP+8]`; the default here
emits five and has the same addressing semantics. A caller that needs
the legacy byte length can set `disp_width` to `DISP32` after parsing.
Use the actual HolyC type qualifier, not Intel's `QWORD PTR` spelling.

This is not a complete GNU, Intel or HolyC parser. It does not admit
directives, numeric/scoped labels, general address expressions, absolute
or frame/symbol address modes, segment/address-size overrides,
GOT/TLS relocations, high-byte registers, or vector forms outside the
generated subset. Other memory
instructions, indirect branches and extended assembly are out of scope.
GNU extended constraints and register/memory effects remain the frontend's
responsibility. The typed record does not infer a scheduling proof or relax
the existing AIR inline-assembly scheduling barrier.

## Checked inline blocks (paired native Linux x64 build only)

Within an unlocked HolyC function, write
`asm (inputs, outputs, scratch, flags_in, flags_written, memory) { ... };`.
The six values are non-negative **integer literal tokens** (or macros expanding
to one). There is no new external/public assembly API. Example:

```c
I64 AddEight(I64 n) {
  I64 reg R15 x=n;
  asm (0x8000,0x8000,0,0,0x3f,0) { ADD R15,8 };
  return x;
}
```

* GPR bit positions use x64 encoding order (RAX=0, RCX=1, RDX=2,
  RBX=3, RSP=4, RBP=5, RSI=6, RDI=7, R8…R15=8…15). All inputs and
  outputs must name unambiguous explicit `reg Rn` variables of the function.
  An input can also be an output. Scratch permits **unpinned RAX/RCX/RDX**
  only. RSP and RBP may not be declared. An unused input is permitted;
  an output must be written, even if tied.
* Flags bits 0…5 are CF/PF/AF/ZF/SF/OF. Status writes must be declared.
  Incoming flags must be zero: no compiler mechanism binds flags across
  statements. CMP followed by ADC inside one block works. Memory bits:
  0=none, 1=read, 2=write, 3=both. Address registers still need inputs.
* Admit 1…32 typed straight-line instructions; register/immediate integer
  operations, MOV memory forms, LEA and NOP. The legacy HolyC parser resolves
  operands; memory must have a 64-bit base and may have an index, scale and
  constant displacement. No labels, branches, calls, returns, stack/frame
  manipulation, relocation-dependent operands, opaque instructions or legacy
  fallback. Checked blocks use AIR's canonical encoding; they never publish
  partially checked bytes. Ordinary `asm { ... };` retains its old policy.
* The check validates physical effects; it **does not** allocate operands,
  save otherwise-live registers, prove memory safety or loosen the scheduler.
  It relies on the existing raw-block barrier and existing HolyC register
  variable synchronization. There are no GNU-style virtual operand, tie or
  early-clobber constraints here. GNU extended asm keeps its own machinery.

Run `ctest -R aiwn_assemblair_checked` in the paired build for positive
and negative checks, including independent live R14 and frame-local values
around a loop containing a checked R15 block.

The comparison uses admitted real examples from Aiwnios's
Src/UAsmX64.HC (44cdac77), such as ADD RAX,0xf00f1e, MOV DIL,1 and
SUB EAX,1. Matching the semantics does not promise that the legacy
assembler picks the same byte length. The test compares new adapter bytes
and fixups against AIRcc's actual AT&T IAS path, then runs the adapter's
output with a native C caller. MOV RAX,35; ADD RAX,7; RET matches measured
legacy AsmBuf bytes exactly. The test also runs a longer legacy sequence
containing register moves. Both encodings return 39 even though IAS and
legacy AsmBuf choose different, equivalent register-move opcodes.

With AIR_BUILD_C23 and AIR_BUILD_TESTS enabled, build
air_assemblair_probe and aircc, then run CTest's air_assemblair_typed_slice.
The probe is test-only and is not installed.

## Private instruction effects

`assemblair_effects` summarizes only encodable typed instructions; it has
no effect on AIRcc or the existing scheduling barrier. It reports reads and
writes by physical GPR alias. A low-byte or word destination conservatively
reads the previous physical register (its upper bits survive); a dword
destination zero-extends and writes the whole register. Address base/index
reads are also reported as a subset, independently of memory data reads or
writes. In particular LEA has address dependencies but touches no memory.
Nothing in the summary proves that two loads or stores cannot alias.

Arithmetic and logical operators clobber status flags, including any
undefined flag values. ADC/SBB read CF; the admitted conditions read ZF.
CMP/TEST write no GPR. Flow marks fallthrough, direct jump, conditional
jump, call, or return; a direct target remains in the typed instruction.
Calls and returns are opaque across the ABI/stack boundary. Unmodeled
legacy assembly can use the separate opaque volatile fallback: assume
unknown control and register/memory effects rather than guessing from
text. Volatile here means a compiler retention requirement, not a CPU
ordering instruction. Neither an effect mask nor a non-volatile marker
authorizes scheduler motion.

The `air_assemblair_effects` test checks equivalent spellings from both
dialect adapters, exact flag and memory effects, and read-after-write,
write-after-read, and write-after-write alias cases.

## Private fixed-register effect contracts

`assemblair_check_contract` is a deliberately bounded check for a
straight-line block of already allocated typed instructions. The caller
declares exact physical GPR inputs, outputs and clobbers, status-flag
inputs and allowed flag clobbers, memory read/write permissions and
fallthrough. A tied input/output can name the same physical alias, but
a clobber cannot overlap an input or output. A claimed output must be
written. Stack-pointer writes or declarations clobbering RSP are not
admitted.

A read before a full register write needs an external input, including a
base/index register or preserved upper bits of a byte/word write. A
full dword/qword write makes later reads internal, but a read-modify-write
instruction is checked for its input first. Every write still needs an
output or clobber, even when it only serves as a temporary. Definitions
also track flag values separately from clobbers: a logical instruction
clobbers AF without defining its result. Volatile opaque legacy assembly
keeps its separate fallback; calls, returns, branches and unmodeled records
do not pass this checker.

This is not a parser for GNU/HolyC constraints, a register allocator, or
an early-clobber/tie verifier for virtual values. The frontend would need
to prove allocation, ABI behavior, its actual memory footprint and
reachability separately. A memory permission is broad and makes no
claim about bounds or aliasing. The explicitly checked HolyC statement above consumes this checker. Its
summaries do not authorize instruction motion; the existing whole-function
scheduling gate is unchanged.


## Standalone AArch64 and RV64

```sh
assemblair aarch64 'add x0, x1, #42'
assemblair rv64 'ld a0, 8(sp)'
```

These modes assemble one instruction to eight hexadecimal digits in
little-endian byte order, without object headers, relocation records or
an external assembler. An unsupported or malformed statement exits with
an error and emits no bytes. The x64 `att`/`holyc` modes retain their existing
syntax and fixup reporting.

| Target | Supported subset |
|---|---|
| AArch64 | 32/64-bit ADD/SUB (including flag-setting forms and CMP), register AND/ORR/EOR and MOV, MOVZ/MOVK, scaled unsigned-offset LDR/STR, B/BL/B.cond/CBZ/CBNZ, BR/BLR/RET and NOP. The same register width is required for integer operands; SP and ZR are checked according to the instruction form. |
| RV64 | RV64I integer arithmetic/logical/shift instructions, signed-immediate forms, base+offset integer loads/stores, LUI/AUIPC, BEQ/BNE/BLT/BGE and unsigned forms, JAL/JALR, RET and NOP. Registers may use x0–x31 or ABI names. LUI/AUIPC take the unsigned 20-bit **field**, not the field shifted left 12 bits. |

Direct branch operands are signed **byte offsets from the address of the
branch itself**, not from the following instruction and not word numbers.
AArch64 B/BL accept −134,217,728 through +134,217,724; B.cond and CBZ/CBNZ
accept −1,048,576 through +1,048,572. Both require multiples of four.
RV64 conditional branches accept −4,096 through +4,094 and JAL accepts
−1,048,576 through +1,048,574. Both require multiples of two; callers must
still target actual instruction boundaries. JALR uses its signed 12-bit
address displacement, not a PC-relative branch operand.

Symbolic labels, pseudo-instruction expansion beyond the documented
aliases, data directives, multiple instructions and non-integer extensions
are not implemented in the one-statement CLI modes. Neither parser changes
the existing guest assembler syntax or enables a new target for AIRcc.

With the default RV64 table enabled, all 40 physical standalone
mnemonics select their fixed bits from the checked-in
`include/air/generated/rv64_storage_opcodes.inc`. The two zero-operand
spelling aliases keep their grammar and select ADDI (`nop`) or JALR
(`ret`) from that same table. Guest-only rows do not widen the standalone
parser; operand validation, symbolic fixups and object writing remain
separate. `-DAIR_EXPERIMENTAL_RV64_OPCODE_TABLE=OFF` retains the previous
physical lookup as an independent control. `asm_rv64_generated_selection`
covers every admitted row and both aliases with GNU/LLVM checks when those
reference tools are available.

## Standalone s390x (SystemZ)

```sh
assemblair s390x 'lg %r2,-16(%r3,%r4)'
assemblair s390x 'j -8'
assemblair s390x program.s -o program.bin
```

This mode emits big-endian 2-, 4- or 6-byte instructions. Operands use GNU-style
`%r0`–`%r15`, signed decimal or hex immediates, and signed 20-bit displacements
for long memory operands. `disp(%rB)` uses one base; `disp(%rX,%rB)` uses an
index and base where supported. Register zero in an address field means no base
or index. No automatic short/long substitution is performed.

| Form | Supported instructions |
|---|---|
| Register | `lr ar sr cr lgr agr sgr msgr cgr clgr ltgr lgfr llgfr ngr ogr xgr br bcr basr nopr` |
| Immediate | `lghi aghi mghi cghi lgfi agfi cgfi clgfi llilf iihf iilf` |
| Memory and shifts | `lay lg stg lgb llgc lgh llgh lgf llgf stcy sthy sty lmg stmg sllg srlg srag` |
| PC-relative | `brc brcl bras brasl brct brctg larl`, `j`/`jg` and their `e`, `ne`, `l`, `h`, `le`, `he`, `o`, `no` suffixes |

The generated table additionally accepts the z14 `mgrk %rEven,%r2,%r3`
register form. Its signed 128-bit product uses the even/odd destination
pair; both source operands can be any GPR. Source assembly checks the
register shape, not whether the execution CPU implements the instruction
(z14 miscellaneous-instruction-extensions facility 2).

A numeric PC-relative operand is a byte displacement from the start of the
instruction. It must be even. Short branches accept −65,536 through +65,534;
long branches and `larl` accept −4,294,967,296 through +4,294,967,294. Source-file
mode also accepts named local targets with an optional signed byte addend,
e.g. `.Lhere+2`. It does not relax branches, emit padding, process directives,
link symbols, write ELF, implement a full SystemZ assembler, or enable HolyC or
AIRcc to parse s390x assembly. The underlying AIR instruction fields are shared
in `include/air/emitters/s390x_fields.h`.

## Multiline source-file assembly

To assemble a multiline source file into raw `.text` bytes without invoking an
external assembler, pass a source file (or `-` for standard input) and `-o`:

```sh
assemblair att program.s -o program.bin
assemblair holyc program.hc -o program.bin
assemblair aarch64 program.s -o program.bin
assemblair rv64 program.s -o program.bin
assemblair s390x program.s -o program.bin
assemblair e2k program.s -o program.bin
```

`-o <output>` may appear either before or after `<source>`. The existing
three-argument CLI (`assemblair <target> 'one instruction'`) is unchanged.
It does not resolve source-local labels; x64 still reports supported symbolic
fixups, and one-statement AArch64/RV64/s390x/E2K require numeric branch offsets.

- **Layout and local labels:** A two-pass layout scans lines in order,
  supports CRLF/LF endings, blank and comment-only lines (producing a 0-byte
  file if no instructions are present), label-only lines, trailing labels at
  EOF, multiple labels on one line (`a: b: nop`), and `label: insn`. Label
  names are case-sensitive (`[A-Za-z_.][A-Za-z0-9_.$]*`, rejecting `"."` and
  lengths >= 256). Forward and backward references resolve strictly against
  labels defined in the same source file. AArch64/RV64/E2K use bare label names,
  not arithmetic expressions such as `label+4`; s390x permits a single signed
  byte addend. In HolyC mode avoid register spellings as labels (use `.Lrax`,
  not `RAX`), since the existing operand parser gives registers priority.
- **Comments per target:** `att`, `rv64`, and `s390x` strip `#` and `//`
  comments; `holyc`, `aarch64` and `e2k` strip `//` comments only
  (`#` remains the AArch64 immediate prefix).
- **Shared encoders and checked fixups:** Each statement reuses the existing
  x64 IAS, typed AArch64/RV64 fields, AIR's SystemZ field encoders, or the AIR
  E2K bundle encoder. Fixup application enforces target signed ranges
  and alignment without 64-bit arithmetic overflow:
  - x86-64 (`att`/`holyc`): signed 32-bit PC-relative displacement for local
    `CALL`/`JMP`/`JE`/`JZ`/`JNE`/`JNZ`, AT&T RIP-relative `(%rip)` memory
    references, and HolyC explicit `[RIP+label]`/`[RIP+label±addend]` memory
    references.
  - AArch64: `B`/`BL` signed 28-bit and `B.cond`/`CBZ`/`CBNZ` signed 21-bit,
    both 4-byte aligned.
  - RV64: conditional branches signed 13-bit and `JAL` signed 21-bit, both
    2-byte aligned.
  - s390x: signed 16-bit and 32-bit big-endian halfword displacement fields,
    both relative to the instruction start.
  - E2K: `disp` and `ibranch`, signed 28-bit in 8-byte units from bundle start.
- **Diagnostics:** Errors report `<file>:<line>: ...` to stderr (including
  embedded NUL bytes, invalid/duplicate/undefined labels, unsupported
  directives, malformed/unsupported instructions, `@PLT` references, and
  out-of-range or misaligned branch displacements). On any failure, the tool
  exits non-zero without creating or writing the output file on an assembly
  error. Output I/O errors are reported separately.
- **Out of scope:** No general directives (section, data, zero-fill, alignment,
  or `.extern` directives all require `--elf`), no external symbol imports or
  `@PLT` references in raw mode, no instruction relaxation beyond each
  encoder's existing behavior, and no fallback to an external assembler.

## Relocatable ELF64 object output

Pass `--elf` (and optionally `--export <symbol>` and repeatable
`--extern <symbol>`) in source-file mode to emit a relocatable little-endian
ELF64 (`ET_REL`) object instead of raw `.text` bytes:

```sh
assemblair att program.s --elf -o program.o
assemblair holyc program.hc --elf --export entry -o program.o
assemblair aarch64 program.s --elf --export entry --extern ext_fn -o program.o
assemblair rv64 program.s --elf --export entry --extern ext_fn -o program.o
```

`<source>` (or `-` for standard input), `-o <output>`, `--elf`,
`--export <symbol>`, and `--extern <symbol>` may appear in any order.
`--export` and `--extern` require `--elf` (otherwise exit code `2`). Existing
raw source-file (`<source> -o <output>`) and one-statement modes are unchanged.

- **Shared writer:** Emission reuses the existing AIR integrated assembler
  ELF writer (`tools/assemblair/ias_elf.c`, via `ias_elf_write_ex`)
  through `elf_emit.c`. No second ELF serializer or machine emitter is
  introduced. `ias_elf_write` remains unchanged for AMD64 callers (including
  AIRcc). In `ias_elf_write_ex`, supported relocations are:
  - `EM_X86_64`: existing static AMD64 relocation set (unchanged)
  - `EM_AARCH64`: `R_AARCH64_JUMP26`, `R_AARCH64_CALL26` (4-byte aligned)
  - `EM_RISCV`: `R_RISCV_JAL` (4-byte aligned, or 2-byte with `EF_RISCV_RVC`)
- **Sections and symbols:** Each object always contains `.text`
  (`SHT_PROGBITS`, `SHF_ALLOC | SHF_EXECINSTR`), `.note.GNU-stack`
  (`SHT_PROGBITS`, flags `0`, size `0`), writer-generated `.symtab`, `.strtab`,
  and `.shstrtab`, plus optional `.rodata` (`SHT_PROGBITS`, `SHF_ALLOC`),
  `.data` (`SHT_PROGBITS`, `SHF_ALLOC | SHF_WRITE`), and `.bss` (`SHT_NOBITS`,
  `SHF_ALLOC | SHF_WRITE`, zero file bytes) only when selected in source.
  `.rela.text` (`SHT_RELA`) is emitted only when at least one external
  relocation is present. Source labels are emitted in deterministic definition
  order with section-relative `st_value` as `STB_LOCAL`/`STT_NOTYPE`
  (`STV_DEFAULT`, `st_size = 0`). If `--export <symbol>` is supplied, it must
  name a valid defined label in any section; that symbol is emitted as
  `STB_GLOBAL`/`STV_DEFAULT` (`st_size = 0`) with `STT_FUNC` in `.text` or
  `STT_OBJECT` in `.rodata`/`.data`/`.bss`. Referenced external symbols are
  emitted in deterministic declaration order as `SHN_UNDEF`
  `STB_GLOBAL`/`STT_NOTYPE` (`STV_DEFAULT`, `st_size = 0`). Unreferenced
  declared externs are omitted. The writer orders all local symbols before
  globals and sets `sh_info` accordingly.
- **Section, data, zero-fill, and alignment directives (`--elf` only):**
  - Section selection (standalone line, not following a label): `.text`,
    `.rodata`, `.data`, `.bss`, or canonical `.section <name>,"<flags>",@/%<type>`
    (`.text` with `"ax"` and `progbits`, `.rodata` with `"a"` and `progbits`,
    `.data` with `"aw"` and `progbits`, `.bss` with `"aw"` and `nobits`).
    Switching back and forth appends to the target section. Instructions are
    only allowed in `.text` (and must be 4-byte aligned on AArch64/RV64).
  - Integer data (`.text`, `.rodata`, `.data` only; little-endian;
    comma-separated strict decimal or `0x` hex literals with optional unary
    `+`/`-`): `.byte` (`-128..255`), `.2byte`/`.short` (`-32768..65535`),
    `.4byte`/`.long`/`.int` (`-2147483648..4294967295`), `.8byte`/`.quad`
    (`-9223372036854775808..18446744073709551615`).
  - Zero/fill reservation: `.zero`, `.space`, `.skip <count>[, <fill>]`
    (non-negative count, optional fill byte `0..255`; `.bss` allows only
    default or `0` fill and consumes no file bytes).
  - Alignment: `.balign <align>[, <fill>]` (power of two in `1..4096`) and
    `.p2align <exp>[, <fill>]` (`exp` in `0..12`), raising the section's
    `sh_addralign`. Default `.text` padding emits NOPs (`0x90` on x86-64,
    `0xd503201f` on aligned AArch64, `0x00000013` on aligned RV64; `0x00`
    otherwise). `.rodata`/`.data` default to `0x00`; `.bss` advances logically
    and rejects non-zero fill.
  - Bounds: each section is capped at `16 MiB` (`16777216` bytes) and maximum
    alignment is `4096` bytes.
- **Explicit external declarations and relocations:** External symbols must be
  declared explicitly via `--extern <symbol>` (repeatable) or a standalone
  source line `.extern <symbol>` (not following a label). Undefined local
  labels remain an assembly error even with `--elf`. Duplicate declarations,
  conflicts with defined labels, and `--export` naming an external symbol are
  rejected. Supported direct external branch/call relocations are:
  - `att` / `holyc`: direct `CALL`, `JMP`, `JE`/`JZ`, `JNE`/`JNZ` ->
    `R_X86_64_PLT32` (preserving any integer symbol addend with the x64 PC bias)
  - `aarch64`: `B` -> `R_AARCH64_JUMP26` and `BL` -> `R_AARCH64_CALL26`
    (zero addend, 4-byte aligned)
  - `rv64`: `JAL` -> `R_RISCV_JAL` (zero addend, exact 21-bit signed range
    enforced by the linker; no synthesized `AUIPC`, PLT, or relaxation)
- **Target header and ABI fields:** s390x and E2K are raw-only. All ELF targets emit `ELFCLASS64`,
  `ELFDATA2LSB`, `EV_CURRENT`, `ELFOSABI_NONE` (`0`), `EI_ABIVERSION = 0`,
  and `ET_REL`:

| Target | `e_machine` | `e_flags` | `.text` align |
|---|---|---|---|
| `att` / `holyc` | `EM_X86_64` (62) | `0` | `16` |
| `aarch64` | `EM_AARCH64` (183) | `0` | `4` |
| `rv64` | `EM_RISCV` (243) | `0x4` (`EF_RISCV_FLOAT_ABI_DOUBLE`, LP64D, no `EF_RISCV_RVC`) | `4` |

- **Diagnostics and safety:** Validation (including `--export` and `--extern`
  checks) runs before opening or truncating the output path. Invalid CLI flag
  combinations exit with code `2`. Assembly, unsupported directive, `.extern`
  in raw mode, `@PLT`, undefined local label, unsupported external relocation
  kind, or export/extern conflict errors exit non-zero without creating or
  overwriting the output file.
- **Limits (out of scope):** Raw mode remains directive-free. Under `--elf`,
  there are no `.globl`/`.global`/`.local`/`.weak`/`.hidden`/`.protected`/`.internal`/`.type`/`.size`
  directives, no `.word`/`.align` (use `.2byte`/`.short`/`.4byte`/`.long` and
  `.balign`/`.p2align`), no strings (`.ascii`/`.asciz`/`.string`), no octal/binary/char
  literals or symbolic/arithmetic data expressions or data relocations, no
  cross-section symbolic references from `.text` to `.rodata`/`.data`/`.bss`,
  no custom/merge/TLS/group sections (`.pushsection`, `.popsection`, `.comm`,
  `.org`, `.set`, `.equ`, `.reloc`, `.cfi_*`), no `@PLT` syntax in source
  mode, no RIP-relative external memory relocations (including HolyC
  `[RIP+label±addend]`), no conditional external branches (AArch64 `B.cond`/`CBZ`/`CBNZ`, RV64
  `BEQ`/`BNE`/`BLT`/`BGE`/`BLTU`/`BGEU`), no RV64 `AUIPC`/PLT/relaxation or
  trampolines, no RV64 soft-float (`lp64`) or `EF_RISCV_RVC` flag selection, no
  `.riscv.attributes` section or Arm `$x` mapping symbols, no runtime
  loader/JIT/debugger or s390x/E2K ELF claims, and no external assembler fallback.

Every supported standalone AArch64 instruction selects fixed bits from C
descriptors generated offline from `compiler/holyc/asm/AArch64_ops.csv`.
The parser lowers CMP to SUBS, register/SP MOV to ORR/ADD, and NOP to the
zero-operand-field HINT encoding; this does not add HINT or new pseudos to the
accepted grammar. Operand classes, range checks, local label fields and
JUMP26/CALL26 ELF relocations are unchanged. Refresh or check the C table with
`python3 tools/gen_aarch64_assemblair.py [--check]` from the checkout.
The executable needs neither the CSV nor the generator at runtime.

AIR codegen and the standalone encoders share typed register fields and
branch packing in `include/air/risc64_bits.h`. The standalone CTests use
LLVM MC, GNU `as`/`objdump`, `readelf`, native/cross GNU and LLVM linkers,
and QEMU when available: `asm_source_files` compares raw multiline bytes
against LLVM/GNU oracles, executes raw bodies, and verifies raw-mode
rejection of `.extern`/`--extern`; `asm_fixup_hooks` checks local fixups and
external relocation eligibility; `asm_elf_unit` checks `ias_elf_write_ex` and
`elf_emit` validation (including relocations) directly; `asm_elf_objects`
verifies ELF64 headers, symbols, `.rela.text`, `readelf -r`, determinism,
CLI permutations, diagnostics, negative unresolved/range/unsupported controls,
and direct linked execution of Assemblair-emitted `.o` files (including
separate-object external definitions at nonzero offsets) on native x86-64
(`gcc`/`clang`/`ld.lld`/`ld -r`, PIE and non-PIE), AArch64 (`ld.lld` +
`qemu-aarch64`), and RV64 (`riscv64-linux-gnu-gcc` GNU `ld` and `ld.lld` +
`qemu-riscv64`).
`asm_s390x_source` independently compares SystemZ raw encodings against GNU and
LLVM and runs a stack/local-call loop under `qemu-s390x` when available. Use
`ASSEMBLAIR_S390X_AS` and `ASSEMBLAIR_S390X_LD` for non-PATH GNU tools.

## E2K Elbrus-v3 bundles

The `e2k` target emits a bounded Elbrus-v3 subset on any supported host,
using AIR's existing E2K bundle encoder. The argument can be one operation
or one explicit, single-line bundle in braces:

```sh
assemblair e2k 'addd,0 %dr1,%dr2,%dr3'
# 0100000483828111
assemblair e2k '{ ldd,0 %dr1,-8,%dr2; std,2 %dr2,-16,%dr4 }'
# 1200001482d4816784d08227f0fff8ff
assemblair e2k program.s -o program.bin
```

- Scalar ADD/SUB, AND/OR/XOR, SHL/SHR/SAR and MUL use the `s` or `d`
  suffix. Cyclic shifts `scls/scld` (left) and `scrs/scrd` (right)
  take `value, count, destination`; the count may be a register.
  `popcnts/popcntd`, `lzcnts/lzcntd`, and `bitrevs/bitrevd` take
  `source, destination`. POPCNT and LZCNT use channels 1 or 4;
  BITREV uses 0, 1, 3 or 4. Byte/halfword/word/doubleword loads and stores are
  `ldb/ldh/ldw/ldd` and `stb/sth/stw/std`. Their operand order is
  `address-base, displacement-or-index, data-register` for both loads
  and stores.
- Use `%dr0`–`%dr63`, `%dg0`–`%dg31`, and `%db[0]`–`%db[127]`
  (also `%r`, `%g`, `%b`). For scalar ALU and load/store operations, the
  first source can also be an unsigned 5-bit literal. In a memory operand
  that literal is added to the register or displacement in the second
  source. The second source admits
  decimal or hexadecimal signed 64-bit literals, subject to the AIR
  encoder's width constraints. Integer comparisons `cmpe` (equal),
  `cmpb` / `cmpbe` (unsigned less / less-or-equal), `cmpl` / `cmple`
  (signed less / less-or-equal), and `cmpande` (bitwise AND equals zero)
  take the `sb` (32-bit) or `db` (64-bit) suffix and a `%pred0`–`%pred31`
  destination.
- A comma after an operation name selects an explicit channel 0–5.
  Without it, the adapter takes the first channel the AIR encoder
  accepts. Comparisons, memory operations and control flow still follow
  hardware scheduling rules. The text adapter is not a dependency checker,
  latency scheduler, or automatic packer across lines. An optional
  `? %predN` or `? ~%predN` predicates scalar operations, `ct` or `ibranch`.
- Supported control forms are `nop [0..7]`,
  `setwd wsz=N,nfx=0|1,dbl=0|1`, `setbn rbs=N,rsz=N,rcur=N`,
  `disp %ctprN,target`, `ct %ctprN`,
  `return %ctpr3`, and `ibranch target`. Prepare a CTPR in an earlier
  bundle before using it. `setbn` configures the rotating `%db[]` window:
  `rbs` is the base in register pairs, `rsz+1` is its size in pairs, and
  `rcur` is the initial pair index (at most `rsz`). Do not use a based
  register in the bundle that changes its mapping. Branch displacements are measured in **bytes**
  from the start of the bundle, with 8-byte alignment and inclusive
  bounds −1,073,741,824 to +1,073,741,816. Write a signed numeric delta
  or MCST's `.+N` / `.-N` spelling in either mode, or a bare local label
  in raw source mode. Raw source accepts `//` comments.
- Bytes are little-endian bundle words. Multiline brace groups, directives,
  general expressions, symbol addends, external relocations, inline native
  calls, object writing and Elbrus-v4+ extensions are outside this subset.

The `asm_e2k_target` test includes MCST GNU assembler byte goldens, local
labels and invalid forms. Set `ASSEMBLAIR_E2K_AS` and
`ASSEMBLAIR_E2K_OBJCOPY` to an MCST E2K toolchain to recheck the byte oracle
live. Set `ASSEMBLAIR_E2K_QEMU` to run actual source-mode output under
OpenE2K QEMU, inside a test-only Linux startup/exit wrapper.

### E2K source descriptor table

All 55 existing raw E2K spellings use the same checked-in generated C
selector: 48 scalar rows from AIR's `src/e2k_opcodes.inc`, plus `nop`,
`setwd`, `setbn`, `disp`, `ibranch`, `ct` and `return`. The latter
select typed syntax handlers rather than ALS opcodes. Channel selection,
extensions, literal placement, branch fixups and bundle legality remain with
AIR's shared encoder. No runtime metadata or Python is required. To check a regenerated table against the independent
MCST metadata, run this from the Assemblair tools directory:

```sh
python3 gen_e2k_source_table.py --check \
    --verify-mcst <path/to/e2k-opc.h> --verify-mcst-control <path/to/e2k-opc.c>
```

The reference files are from
[OpenE2K/binutils-gdb b4bebd940a30](https://github.com/OpenE2K/binutils-gdb/tree/b4bebd940a30e3ec7b470f8c2a865b5a894e0d1d/opcodes)
and are not shipped. This does not add a HolyC E2K assembler.

### SystemZ descriptor source

The standalone s390x scalar selector uses checked-in generated C by
default. `isa/s390x-scalar.tbl` records only mnemonic, operand schema,
and numeric opcode facts, independently arranged from [IBM
SA22-7832-14](https://www.ibm.com/docs/en/module_1678991624569/pdf/SA22-7832-14.pdf),
chapter 5 and Figure 7-1. From this directory, run
`python3 gen_s390x_table.py` to regenerate the C rows, or append
`--check` to verify them. The generator also emits all existing ordered
HolyC guest registrations (63 rows). All 72 canonical standalone
descriptors come from the 73 numeric facts; `svc` remains guest-only.
The standalone branch aliases only normalize the spelling and implicit
condition mask before the same generated lookup. They do not add a byte
encoder, nor do they change guest alias or fixup behavior. To cross-check
the numeric facts using the pinned [GNU metadata](https://gnu.googlesource.com/binutils-gdb/+/2bf1f788bd7941375af27741715af645faa1cee6/opcodes/s390-opc.txt),
pass its local copy as `--verify-binutils FILE`. No source-database or network
access is needed at build or run time; generation and verification are
maintainer steps.

The common format path retains the signed-20-bit RXY/RSY and relative
rules. The generated table also includes unsigned-12-bit RX `la`, `l`,
and `st`, signed-16-bit RI `lhi` and `ahi`, and GPR RRE `lcgr`.
The existing native FPR rows `ldr`, `adbr`, `cdbr`, `ddbr`, `mdbr`,
`sdbr`, `ld`, `std`, `ldy`, and `stdy` accept `%f0`–`%f15` for their
data operands; memory base and index still require GPRs. The existing
`bcr`, `brc`, and `brcl` forms and their standalone aliases now select
these same descriptors; condition masks and local displacement rules
are unchanged. `dsgr` and `dlgr` require an even first GPR
(`%r0`, `%r2`, …, `%r14`) naming the start of the pair; the divisor is
an ordinary GPR. Both use the shared RRE packing.
`mgrk` uses that same even destination-pair constraint and a shared
RRF field packer; executing it requires z14 (MI2). CMake's
`-DASSEMBLAIR_S390X_GENERATED_TABLE=OFF` explicitly opts out to the frozen
pre-generated standalone selector. The HolyC boot source separately retains
`ASSEMBLAIR_S390X_GUEST_LEGACY_TABLE` for fallback checks. Neither fallback
is active by default.

### Compiler-owned constant stream

For already encoded machine code or constant initializers the compiler can
pair a metadata stream with an out-of-band `AirIasStream` (see `ias.h`).
Use `air_ias_stream_bytes` for raw section bytes or
`air_ias_stream_reloc32` for a 4-byte AMD64 relocation field, with the
offset of the next metadata line. Events at one offset execute in insertion
order; bytes and names are copied. Stream fragments can be rebased and
joined in final function order. Finish with `air_ias_assemble_stream` and
`air_ias_stream_dispose`. Use a zero-initialized stream; check every append
or join. All existing symbol binding, section selection, deferred fixups,
CFI/DWARF layout and ELF writing stay in the same IAS implementation. The
channel is not an assembly directive and cannot be invoked by source text.

AIRcc uses it for eligible native x86-64 C object builds. A translation unit
with source-authored file-scope assembly or a nontrivial inline template
uses the normal text channel. Fixed bare inline mnemonics and x87 helpers
generated by the compiler still follow ordinary assembly and placement
checks; surrounding native code can use the binary channel. Metadata directives (including symbols,
CFI, sections and data-relocation expressions) remain textual. `-S`,
standalone assembly, explicit external assembly and other targets are
unchanged. `AIRCC_DIRECT_OBJECT=0` uses the ordinary integrated text path
for comparison; `AIRCC_DIRECT_OBJECT_TRACE=1` reports event count, payload
(including fixup names) and remaining metadata size. The archiver and
linker still receive normal ELF relocatable objects; neither is replaced.
