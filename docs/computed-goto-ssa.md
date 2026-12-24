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
LICM, SCCP, reachability-based deletion, threading, GVN and other
cross-block clients need their own edge and legality proofs.
