# C23 private scalar provenance in native x64 lowering

At native x86-64 SysV `-O3` this runs automatically only in functions with
a switch of more than 16 cases, or a computed jump plus more than 16
block-entry label records. Large fanout selects candidate functions, not
legal successor edges. The existing per-local proof below is still required.
Small scalar loops deliberately retain their old defaults.
`--air-c-block-provenance` requests all eligible functions at `-O2` or
`-O3`; `--no-air-c-block-provenance` disables the pass. The last explicit
setting wins. At `-O1` and below no block-home promotion runs.

A C local's storage identity and its current value are different. The C23
frontend already rejects pointer escape or address derivation by inspecting all
uses of each exact `CIR_LOCAL` identity (including auxiliary call and asm
operands). This pass reuses that proof. A normal typed store must be the first
access in the only basic block that accesses the local. Every read and write
must agree on a complete ordinary 1/2/4/8-byte integer or pointer type, and
each stored value must match it. Then each read has one uniquely determined
prior write in the same execution of that block. The pointer never became
observable: a call, another thread, or an arbitrary pointer cannot modify the
home in a defined C execution. The value in the home can of course itself be
a pointer to nonprivate mutable storage. Nothing about its pointee is assumed.

For a proven home, the existing in-process Apter records preserve its stable
home ID, scalar storage type including signedness, true storage alignment, and
private classification. The optional third edge of a block-value load points
to the existing SSA producer ID from the last store. This is the value *before*
the typed store's normalization; the actual x64 lowering captures the normalized
AIR value at that store and reuses it on reads. This produces neither a stack
object nor an AIR virtual slot. Common AIR scheduling and allocation see the
real value's live range (and may spill it normally). No serialization, new IR,
stack-address equivalence, or reused/register-specific physical state is involved.

Unknown or address-taken/derived locals, first-load, multiple accessing blocks,
volatile/atomic/partial or mismatched types, aggregates, ABI/debug/unwind
special cases, opaque asm, physical-frame operations, returns-twice and
dynamic-frame functions retain the previous path. Computed goto is permissible
only when actual target labels start their blocks: every visit then executes
the first store before any load. No control edge is inferred or eliminated.
No cross-block memory value or PHI is guessed. Planner work is linear, with
one temporary array indexed by existing CIR value ID (limit 65,536). Unsupported
or oversized functions and planner allocation failure keep usual lowering.

See `tests/c23/block_provenance.py` for executable GCC-oracle controls,
flag ordering, same-block clobber and narrow signed conversion, alternate
computed-goto entries, and address-escape, volatile, partial and cross-block
nonactivation checks. Set `AIR_SHARED_CIR_VERIFY=1` for shared-arena structural
and hazard checks; `-fverbose-asm` prints accepted homes and replaced reads/writes.
