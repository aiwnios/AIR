# Computed-goto SSA and label scheduling

Native GNU C on x86-64 SysV supports two independent experimental
controls at `-O2` and above; neither is enabled by default.

* `--air-indirect-ssa` refines scoped private-local promotion and admits
  shared virtual-slot SSA using a conservative union of all same-function
  address-taken labels. The shared pass requires either a closed native
  C producer attestation or (for direct AIR without assembly) local
  U64 LADDR/COPY/SELECT proofs for every indirect exit. Its sparse graph
  has a bounded edge budget. This is not a new frame-alias analysis.
* `--air-label-sched` admits the existing scheduler and AEGraph in
  functions whose raw records are all certified zero-byte, block-leading
  ELF labels. An anchor remains a barrier and is not included in an
  AEGraph or instruction scheduling window. The same proof is rechecked
  after scheduling. This does not select graph register allocation,
  strict-alias load forwarding or cross-block transformations.

Both controls have explicit `--no-` spellings. Genuine raw assembly,
unproved targets, unsupported producer policies, debug and unwind
metadata remain conservative. The front end does not grant these
experiments below O2. Existing graph-label and named-home options
retain their independent selection policy.

The ordinary CFG APIs deliberately still decline indirect exits:
LICM, reachability-based deletion, and threading still need their own
edge and legality proofs. The independent SCCP/GVN paths below do not
change the generic CFG API.

## Additional independent passes

* `--air-label-combine` enables the nine formerly blanket-gated local
  integer combine families after validating every raw-label anchor once
  per optimizer invocation. It does not change `air_can_schedule`, memory
  reload gates or CFG mutation gates. The flag is not retained in deferred
  tier clones.
* `--air-indirect-sccp` uses the same finite target proof and a separate,
  bounded sparse worklist (4,096 blocks, 512 slots, 1,048,576 lattice
  cells, 16,777,216 work units). A shared virtual fan-out state joins all
  reached indirect sources and distributes only monotone changes to every
  possible target, avoiding a dense sources × targets × slots scan. Only proven full-width
  integer constants and direct conditional branches are rewritten; no
  indirect edge, address-taken block or assembly record is removed.
  Work-budget exhaustion/allocation failure leaves the function untouched.
* `--air-indirect-gvn` computes exact dominators on the bounded (64 blocks,
  512 values) overapproximate indirect graph. Transitive reachability marks
  every cyclic block, including irreducible SCCs, so carriers defined
  within a cycle are never assumed once-defined. The existing GVN value,
  carrier, call and effect restrictions are unchanged.

All three switches are native x86-64 SysV AOT O2+ default-off, with explicit
negative spellings. Unproved destinations/raw assembly, debug and unwind
preserve existing behavior. GVN remains bounded; no general memory GVN/PRE,
LICM, edge threading, loop unrolling or address-taken block deletion is
claimed.
