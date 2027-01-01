# Word builtin family
AIR's native opcode enumeration now contains one unary pure word family
`AIR_WORD_BUILTIN`, replacing six individually named native opcodes. Build
AIR and all callers together: enum values change; `AirSchedTarget` now selects a static model
catalog by its one-byte ID (see air-sched-model.md). `AirValue` itself does not grow.

Use `air_word_builtin_mode(kind, width_in_bytes, rotate_count)` as the
`aux` field. `imm` is zero, `a` supplies the word, `type` is U64 except
POPCNT also permits the original I64 carrier. The table in ir.h supplies
the accepted width, count and zero contracts. No memory operands, flag
writes, or target execution side effects are modeled.

| Old native producer | New mode (width in bytes) |
| --- | --- |
| AIR_X64_BSR32 | AIR_WORD_OP_BSR, 4, 0 (zero undefined) |
| AIR_X64_BSR64 | AIR_WORD_OP_BSR, 8, 0 (zero undefined) |
| AIR_X64_CTZ | AIR_WORD_OP_CTZ, old width, 0 (zero returns width in bits) |
| AIR_X64_TZCNT | AIR_WORD_OP_CTZ, old width, 0, OR AIR_WORD_BUILTIN_REQUIRE_BMI |
| AIR_X64_ROR_IMM | AIR_WORD_OP_ROR, old aux high byte divided by 8, old aux low byte |
| AIR_POPCNT | AIR_WORD_OP_POPCNT, 8, 0 |

The BMI bit preserves a raw producer's explicit x86 ISA selection contract;
the frontend remains responsible for target admission. Baseline CTZ is
4/8 bytes and explicit BMI CTZ is 2/4/8. ROR valid counts are 1..bits-1.
Do not invent compatibility aliases: update Aiwnios/HolyC C producers
and custom scheduling tables to use the new names and rebuild. Native
text's existing AIR 3/3.1 record layout is unchanged, with the new
`word_builtin` mnemonic and packed decimal mode replacing the old
spelling and operand encoding. Old native mnemonic names fail closed.

AIRBC 1.0/1.1 and bundle 1.2 wire tags are explicit and independent of
native enum order. None of the removed native opcodes had a published
wire tag. The new family has no wire tag; the encoder rejects unsupported
native modes before writing an invalid zero tag. Direct scalar interpreter
POPCNT support remains separate; full VM preserves its existing bit-scan
and rotate support. No new target admission is implied by the family.

The observed downstream Aiwnios public snapshot f85ccdb (`c/backend/block_lower.inc`:2976)
uses `air_emit(..., AIR_POPCNT, AIR_I64, ..., 0, 0)` for HolyC BCNT.
Supply the POPCNT mode in the existing aux argument:
`air_emit(al, AIR_WORD_BUILTIN, AIR_I64, ba[0], 0, 0,
air_word_builtin_mode(AIR_WORD_OP_POPCNT,8,0), 0)`.
The separate native batch API migration in the integration chain inserts
`const AirBatchNativeRequest *native` after the function array; callers of
`air_compile_batch` pass NULL for the existing plain backend batch behavior.
The observed Aiwnios lowering uses the unchanged precompute/clear APIs
and has no direct call to that API in this file.

The full PGO function fingerprint hashes native AirOp ordinals, so its
fingerprint revision changes from 1 to 2; old fingerprinted observations
cannot match after this schema migration. The PGO container format,
CIR-own wire tags and preprocessor PCH format are unchanged. Legacy
unhashed/name-based observations retain their existing contract, which
does not serialize AirOp. AEGraph word operations remain opaque and
retain original full value payload; compact native link recipes admit
only the unchanged core scalar ordinal subset.
