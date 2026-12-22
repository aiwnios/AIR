# Checked AIR slot joins

`air/cfg_slot_join.h` offers one explicitly requested lowering, not a
default optimization or a new SSA pass. It builds on the checked virtual
slot and exact physical edge contracts in `cfg_edge_transfer.h`.
Call `air_cfg_open_slot_join_graph` once for a validated, immutable
function. It reuses the predecessor masks already computed by the
existing reachable CFG analysis; querying another read or slot does
not traverse the CFG again. Discard the analysis after any mutation.

For one slot and destination, `air_cfg_query_slot_join` reports:

- **Equal** or **different**: every supported reachable physical arm has
  a final local VSET writing a known typed literal. These statuses
  identify predecessor sources separately for NEXT, JMP, taken JNZ and
  not-taken JNZ. The resulting bits are supplied only for equality.
- **Inherited**: a source lacks such a *local definition*; this includes
  a dominating write forwarded through an otherwise empty block. The
  query does not walk backward to guess a reaching definition.
- **Unknown value**: an arm writes a nonliteral expression. It is not
  compared by value ID, which is only meaningful in its own block.
- **Duplicate**: one JNZ names the same destination with both physical
  arms. The predecessor bitmap cannot identify one of them consistently.
- **Unreachable**, **entry**, or **unsupported**: an unreachable
  destination has no facts; function entry has an implicit invocation
  input even if it is also a loop header. Unreachable predecessor blocks
  do not contribute. The graph must meet the existing bounded
  addressless-slot effect gate, with no loads, stores, pointer escape,
  calls, debug/profile tracking or unmodelled control. Unknown inputs
  never yield partial equality or a claimed complete conflict.

`air_cfg_prove_join_read` uses that join decision to implement a real
lowering: in a block with two or more reachable predecessors, one VGET
before any local VSET of the same slot can become AIR_IMM of the exact
same type/bits. The checked commit re-runs the proof against the live
graph and compares all physical arm masks before making a same-index
edit. Operand indices, blocks, other values and source line remain
unchanged; the virtual-slot use hint is adjusted. A read after a local
write, changed predecessor/literal, malformed function or effectful
graph is refused without mutating AIR. No mutable analysis or arbitrary
phi data structure is introduced.

The native x86-64 and AIR interpreter oracle observes the result of a
slot join in a real returned expression. A conflicting dead edge is
excluded; differing live values, inherited/nonliteral inputs, duplicate
branches, and stale or effectful edits are negative cases. A separate
fixed-point oracle compares captured reachable predecessor masks on
12,000 random CFGs, including joins, loops and disconnected blocks.
