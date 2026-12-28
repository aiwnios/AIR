# x86-64 FS/GS addressing

The full GNU-style IAS accepts FS and GS memory operand overrides (%fs:
and %gs:) on the supported native scalar, MMX, SSE, VEX, EVEX, predicate,
and VSIB instruction forms. The encoder carries the segment and address
width on the memory operand, before ModR/M selection and relocation. This
covers the register-offset TLS access used by CPython's mimalloc:
`movq %fs:(%r11), %r10`.

Legacy prefix ordering is significant: the segment byte goes before the
address-size and operand-size overrides, mandatory SIMD prefixes, LOCK and
REX; VEX and EVEX carry their normal register fields after the segment
byte. Segment presence does not alter compressed disp8*N. LEGACY high-byte
registers remain forbidden when a REX prefix would change their meaning.
Mixed 32/64-bit base/index registers, repeated segment selectors and
ineligible LOCK instructions are rejected.

The full GNU path admits register-indirect, based and index-only SIB,
signed disp32, absolute SIB, RIP/EIP-relative, explicit addr32, and
accumulator moffs MOV (32- or 64-bit offset). An absolute address that is
not sign-extended disp32 needs the accumulator moffs form or an actual
address-size override. The explicit operand syntax, a segment prefix
mnemonic, or the supported MOVS/LODS string syntax may supply the segment.
ELF fixups distinguish PC32, signed/unsigned absolute32, absolute64 and
local-exec TPOFF32 (which marks its referenced symbol STT_TLS even if the
definition is in another object). GNU uses R_X86_64_32 for an addr32 based
symbol while LLVM MC currently emits R_X86_64_32S for that case; the former
correctly admits the zero-extended address range. Relocation bias includes
the whole instruction, including trailing immediate bytes.

The standalone typed subset additionally accepts `%fs:(%r11)` in AT&T
and `FS:[R11]` in its existing Intel/HolyC-style notation. Existing raw
format restrictions remain: raw symbolic output supports only its PC32 and
PLT32 fixups, not new ELF-specific absolute/TLS relocations. The prefix-only
mnemonic, moffs and implicit string extensions belong to the full GNU IAS.
The assembler is not a new real-mode/32-bit execution-mode assembler or
general Intel-syntax GNU frontend; CS/DS/ES/SS reinterpretation, TLS
GOT/descriptor models and arbitrary unsupported instructions are outside
this change.

`tools/assemblair/test_segments.py` compares a matrix of 13,280 placements
against GNU as, including all legal GPR base/index pairs, scales, address
sizes, displacement boundaries and all header-derived memory forms for
both FS and GS. It independently checks representative machine bytes with
LLVM MC (when installed), compares relocation metadata, tests both standalone
dialects, rejects illegal shapes and links an actual thread-local object.
The execution fixture checks 65,536 values using linked local-exec TLS and a
register-derived offset. It does not modify the real thread pointer or run
privileged segment instructions.
