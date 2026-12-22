# Checked AIR edge slot facts

This experiment works on bounded, validated in-memory AIR only. It adds
no new IR liveness model, first-class SSA phi, switch or indirect edge
representation. It is not in the default optimization pipeline.

* `air_cfg_query_slot_input(f, cfg, from, to, slot, out)` accepts the
  same unmodified graph as the successful `air_cfg_analyze`. It returns
  a physical edge, slot index/type, and the last source-local VSET
  definition and its operand. Multiple writes to the same addressless
  AirVar in the source are ordered. Multiple predecessors of the
  destination are independent. If the source inherits the value without
  a local VSET, the input is unknown: this includes an entry value, a
  forwarded loop input, or a merge of different reaching values. The
  returned operand remains block-local; it is not legal to copy its index
  into the successor's operands. False leaves the output unchanged.
* `air_cfg_prove_same_slot_latch(f, source, out)` consumes this fact
  (the same validated input scan) for a single physical taken edge.
  The selected destination must be one real, unannotated natural
  backedge latch whose only operations are an immediate and VSET, and
  the header must read this slot before redefining it. It is enough
  that the selected edge's input is the identical typed immediate
  before the latch; other predecessors may arrive with different
  values. This is a particular state-preserving path, not a proof of
  equivalence at an arbitrary join or the whole latch. The edit never
  retargets other predecessors or removes the old latch.
* `air_cfg_commit_same_slot_latch(f, proof)` re-proves on the same
  function and compares the edge, latch, condition, slot and exact
  literal, and relevant definition/read identities before writing only
  that JNZ's target. A changed relevant fact fails atomically.
  Unrelated edits do not automatically invalidate an otherwise
  re-proved edit. Do not retain an immutable analysis across mutation
  or use a proof from a different function.

Only 64 blocks and 1024 values/virtual slots are admitted. The effect
gate allows scalar word/BOOL pure operations and typed VGET/VSET on
addressless slots. It rejects frame/data addressing, pointer escapes,
all memory reads/writes (including nominally private frame accesses),
calls, opaque/indirect control, profile/debug/unwind tracking and shadow
bounds effects. This is not permission to move loads or stores. A
future memory domain needs a sized, nonescaping frontend home/alias
contract and disjointness/effect proof, not inference from a constant
offset or a VGET's type.

The executable oracle has a shared latch: one predecessor carries 17
and the other 29. The header observes the slot in its returned sum.
Changing only the proven edge matches original AIR interpreter and
x86-64 native results; changing the other edge fails the independent
sum. Fuel accounts for two instructions and one terminator skipped
when, and only when, the proven edge is used. It also checks signed word
wrap, canonical BOOL, inherited/ambiguous inputs and stale, malformed
and effectful refusals.
