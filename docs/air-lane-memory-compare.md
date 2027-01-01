# Lane-memory comparisons

The former dedicated native 128/256-bit x64 memory comparison opcodes are
removed. Produce AIR_V128_LANE_MEM or AIR_V256_LANE_MEM, with a=destination,
b=left address, c=right address, type=U64 and the result equal to a.
Both source vectors are snapshotted before the write, even on overlap.

Set aux to AIR_LANE_CMPEQ, AIR_LANE_CMPSGE or AIR_LANE_CMPSGT plus
AIR_LANE_MEM_LE for former explicit x64 producers. Set imm to lane width in
bytes: 1/2/4 for all three comparisons, 8 for equality only in the explicit
LE mode. The former x64 compare encoding's 0..2/3..5/6..8/9 maps via
air_lane_compare_kind(code) and air_lane_compare_width(code).
Generic native-order lane-memory modes are unchanged; the LE flag preserves
the old explicit x64 comparison byte order even when the VM is hosted on a
big-endian CPU. Native non-x64 backends reject this explicit mode.
No new target instruction or target admission is implied. AVX2 remains
required for the 32-byte x64 form. The accumulator flag is invalid with LE.

The former 128-bit operation's conservative memory/escape barrier and the
256-bit operation's precise two-read/one-write footprint are preserved by
the shared mode memory classifier and AA. The static scheduler model
catalog uses AirSchedTarget.cost_model;
the existing word slots remain 0..4 and the explicit LE 128/256 comparison
slots are 5/6. AIR_MODE_COST_COUNT sizes the inline mode rows.
See air-sched-model.md for custom models and the compact target layout.
Recompile all callers that use native opcode ordinals or
custom model tables; there are no compatibility opcode aliases.

The native AIR opcode ordinal count falls from 130 to 128 (plus seven
terminators). AIR text uses v128_lane_mem/v256_lane_mem and the above mode;
former explicit x64 compare spellings are rejected. AIRBC 1.0/1.1 and bundle 1.2 have
their own explicit independent tag map; these removed native-only operations
had no scalar bytecode encoding. Full PGO function fingerprint revision
is 3 now (formerly 2) because it hashes native opcode ordinals. The
container format, typed CIR wire tags and PCH format are unchanged.

In the observed Aiwnios public snapshot f85ccdb, the CrossSSA admission
predicate in c/backend/block_lower.inc:4445–46 used a range starting at
the old 128-bit compare and separately tested the old 256-bit compare.
It already rejects both lane-memory opcode families. Start that range
at AIR_X64_V128_MOVEMASK and remove the redundant 256-bit comparison
predicate; no producer or admission-policy change is needed there.
