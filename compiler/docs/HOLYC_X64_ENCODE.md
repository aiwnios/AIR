# Calling the shared x64 byte encoder from HolyC

Native x64 Aiwnios CMake builds using the matching in-tree AIR sources
expose two bounded data-writing functions. They are available in a matching
HCRT and in its paired aircc HolyC JIT, independently of
AIWN_EXPERIMENTAL_ASSEMBLAIR. The host links AIR's typed x64 encoding
kernels, not a second text assembler. This interface is verified on native
Linux x64; it is not an API for AArch64, RV64, s390x, E2K, Wasm, JVM or
unmatched external AIR trees.

~~~holyc
I64 AirX64EncodeRR(U8 *dst,I64 capacity,I64 op,I64 width,I64 reg,I64 src);
I64 AirX64EncodeRI(U8 *dst,I64 capacity,I64 op,I64 width,I64 reg,U64 bits);
~~~

- The first operand is the destination/register being compared. Width is
  1, 2, 4 or 8 bytes for both register operands. Register numbers 0–15 are
  x86 hardware numbers (RAX, RCX, RDX, RBX, RSP, RBP, RSI, RDI, R8–R15).
  At byte width 4–7 mean SPL, BPL, SIL and DIL; AH/CH/DH/BH are not offered.
- KernelA defines AIR_X64_ENC_MOV, ADD, SUB, AND, OR, XOR, CMP and TEST
  (each with the AIR_X64_ENC_ prefix). RI takes a bit pattern, not a
  string; the shared encoder rejects values the form cannot represent.
  For example, non-MOV 64-bit immediates must be sign-extended from an
  encodable imm32. There is no memory-operand, segment, symbol or branch
  form in the public byte API.
- Positive return values are the actual encoded size (at most 15).
  NULL,0 asks for exactly the same validated size with no write.
  AIR_X64_ENC_BAD_ARGS (-1), AIR_X64_ENC_NO_SPACE (-2) and
  AIR_X64_ENC_UNSUPPORTED (-3) leave the entire destination unchanged.
  A non-null buffer must cover the stated capacity. Only the returned
  byte span is written; no executable memory is allocated.

~~~holyc
#exe {
  I64 n=AirX64EncodeRI(NULL,0,AIR_X64_ENC_ADD,8,7,7);
  StreamPrint("I64 air_add_size=%d;\n",n);
}
U8 bytes[15];
I64 n=AirX64EncodeRI(bytes,sizeof bytes,AIR_X64_ENC_ADD,8,7,7);
~~~

This uses HolyC's existing #exe source stream; it does not add a constexpr
language feature. An ordinary call can write a file or inspect the bytes as
data. It does not interpret or execute them.

## Native AsmBuf cutover: unresolved local near branches

The production x64 guest uses the same typed backend for **USE64 near
CALL, JMP and all 16 Jcc conditions with pending local operands in raw
AsmBuf**. HolyC still selects the existing opcode row (including aliases)
and owns the syntax, local scope, source location and expression thunk. It hands AIR one normalized target slot; AIR returns
the byte length, bytes and typed fixup (field offset, width, relative kind
and addend). Both sizing and emission invoke the same encoder. The guest
associates the slot with the retained expression, then uses its existing
patch queue and late resolution. Raw AsmBuf resolves exactly once after
placing the blob so a thunk cannot bind to a stale pre-placement address.
The backend addend is relative to the displacement field and equals
minus its width. No ELF symbol/PLT operation enters the guest. The internal
bridge is not a public symbolic encoding API.

## Compiled inline local control

Ordinary compiled inline x64 HolyC can also use this branch encoder for
the same USE64 near rows when its parsed expression is exactly one
pending local label address. The proof inspects the existing expression
IR (a single unresolved local import node); it does not parse the
operand text again. Compound expressions in compiled inline asm stay on
the existing route. Neither the raw AsmBuf admission nor the surrounding
compiler's opaque asm effects are broadened.

For compiled inline asm, the frontend still hands local records to CIR
as offsets within the source assembly body. The backend applies a local
fixup against that particular fragment's body origin, after its wrapper
and at its final data placement, rather than the common data-section
base. Relative arithmetic uses the executable view for both addresses.
This preserves the original six-/seven-byte encoding, the backend
wrapper convention, and the same behavior in JIT and AOT. Exported labels
and non-local relocation policies are unchanged.

HolyC requires its historical redundant REX.W and fixed near width:
CALL/JMP are six bytes with their four-byte field at offset two, and
Jcc are seven bytes with the field at offset three. Forward/backward
labels and addends are resolved by the guest and must fit signed rel32.
Short-branch relaxation is not introduced: the legacy matcher rejects
REL8 rows, and its short-only forms remain rejected. The ordinary text
and typed encoders keep their previous widths and prefix behavior.
GNU's forced-near references can be assembled with \`{disp32} rex.W\`.
Each consumer retains its own symbol table and object format. The existing instruction
table also describes disassembly; this cutover does not change it.
Behind the same pre-existing AIWN_ASSEMBLAIR_TRACE environment variable,
the guest-host bridge reports size/emit and descriptor fields without
printing symbol names.

## What neither interface replaces

| Still owned by HolyC / fallback | Missing shared backend contract |
| --- | --- |
| Unsupported instruction rows, segment/prefix rules, high-byte registers, x87/SSE/VEX, system opcodes, unadmitted control forms, and legacy USE16/USE32 full instruction assembly | Typed rows and mode/address semantics broad enough to preserve legacy diagnostics and byte choices. The fixed public API is deliberately not a replacement for the legacy assembler. |
| Compiled-inline compound expressions; already-bound, numeric, global/imported, indirect/far targets; short-only forms and rel8/rel32 relaxation | Normalized expression/target forms, candidate-size queries and branch-size policy that agree with the surrounding guest layout. A named typed rel32 form alone cannot choose or resize a guest rel8 branch. |
| RIP/frame-relative and base-less memory, MOFF and special displacement-width choices; symbolic MOV R64 may need imm64 | A descriptor for each address/relocation family, including forced widths, symbol/field association and range checks, instead of assuming every operand follows the local CALL rule. |
| PrsX86AddrMode and PrsAsmImm; labels (@@ locals, global labels and exported :: labels), deferred expressions, IMPORT, ALIGN, LIST/NOLIST, USE16/32/64, BINFILE and DU8/16/32/64 | These are syntax, scope, source and file layout services, not opcode packing. Keep them in the frontend and pass normalized operands plus fixups to the shared backend. |
| AsmResolvePatches, JITFixupAiwniosAOTBlob, AsmSerializeRelocs and module patch records | The local near-branch adapter only consumes an existing end-relative field; arbitrary compiled-inline label arithmetic is not normalized. Legacy naming, expression ownership, frame offsets, host address resolution, module exports/imports and debug locations are not yet a portable fixup interface. |
| UAsmX64, X64Opcodes, DisasmBuf, Uf/Un and debugger maps | Decoding/disassembly is separate from emission and still needs these sources and tables. |

The tests use the real matching HCRT via aircc and the direct Aiwnios
CLI, compare buffer contents and local near-branch fixups with GNU as, and run
the existing disassembler over the resulting buffer. Separate compiled
inline tests execute local CALL/RET, taken jumps and a backward Jcc in
multiple wrapped blobs using JIT and a freshly built and loaded AOT
module. No machine bytes from the public API are executed.
