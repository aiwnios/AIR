# Native TLS relocation provenance

The native C producer represents ELF local-exec TPOFF and initial-exec
GOTTPOFF using AIR_X64_ABS_ADDR32 values tagged with their explicit
relocation kind. The general function validator previously admitted
symbol provenance only on AIR_IMM. Since native C ordinarily skips
redundant input validation, these functions compiled but failed shared
flow/SSA admission. This was an accidental optimization veto, not an
architectural constraint.

Accept only the existing exact native AOT TLS descriptor: U64,
AIR_X64_ABS_ADDR32, zero addend and operands, nonnegative symbol-table
index and no separate symbol_id. Reject tags on ordinary literals and
other malformed combinations. The TLS offset remains a symbolic,
nonconstant relocation identity: shared SSA roundtrips the kind and
symbol index; existing x64 rematerialization excludes tagged values.
The emitted relocation and actual TLS access rules are unchanged.

At d914bbdc the real CPython _PyFloat_ExactDealloc (source 3c3c05ec,
original -O3 -g -fno-omit-frame-pointer) was declined by graph allocation,
109 bytes, two saved GPRs and a count spill. With this validator change
it colors (1/1 vs 0/0), 69 bytes, no count spill or callee-GPR saves
except the requested frame chain. Multi-address selection uses the
existing address group to remove a separate increment-address LEA.
This is isolated source/verbose-machine-code evidence; full workload
validation and performance characterization are separate.

Tests: canonical SSA build/destroy preserves both the existing TLS
relocation kinds; malformed op, type, addend, symbol ID, operands or
non-AOT metadata rejected. Existing x64 TLS/RMW/inline regression
passes. Threaded alias oracle (eight threads, pointer aliases either
TLS variable, direct TLS reads/stores and ordinary pointer accesses
interleaved) passes 32 O0/O2/O3/aggressive × debug/non-debug × PIC/PIE
× assembler combinations and PIC DSOs, checking original relocation
models and exact expected results.
