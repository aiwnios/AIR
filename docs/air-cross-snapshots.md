# Experimental scalar AirCross snapshots

`--air-cross-snapshots` is an independent typed native AOT AirCross
allocation option. It does not activate that trial. In the typed-policy
branch, use `aircc -O2 --air-cross-ssa --air-cross-alloc --air-cross-snapshots`
for SysV x86-64 or AArch64. The separately published independent main
algorithm uses the original parent admission environment for historical
compatibility. No new environment selector is introduced.
`--no-air-cross-snapshots` explicitly disables it. This snapshot algorithm
remains opt-in in ordinary O2/O3 and explicit aggressive mode. The x64 large-CFG and
AArch64 candidate-admission gates are unchanged. JIT, the interpreter,
wire formats, and the x64 rollback adapter are unchanged.

The scheduled `AirFunction` operand contract is block-local. The AirCross
side table already preserves an immutable, typed SSA root for each promoted
incoming value, including exact predecessor/edge inputs to phis. Until a
machine location is assigned, a physical color/home is not that identity.
The allocator adapter still needs a block-local VGET snapshot for a
nonliteral cross-block scalar; it no longer needs one per live alias of
that same immutable root. The optional block-local cache maps root ID and
block ordinal to the first emitted snapshot index. Only the ordinary scalar
use path participates; physical-home aliases of distinct roots, scoped
loop-loan reads, vector views, literal rematerialization and edge copies
retain their original paths. Each phi edge still snapshots all source
values before writing any destination, including split edges and backedges.
The ordinary allocator sees the extended lifetime of the reused snapshot
through its operand indices. Allocation failure leaves the old adapter
in place; unsupported or failed trials retain the existing fallback.

`AIR_CROSS_SSA_TRACE=1` reports first snapshots and redundant snapshot
reuses for enabled trials (AArch64 may subsequently reject its trial on
size/stack profitability). These are actual emitted intermediate values,
not machine-load or dynamic execution counts. An extended local snapshot
lifetime may increase register pressure; this change is not default-on.


## Immutable exported values

`--air-cross-direct-exports` independently enables a proof-only x64
native AirCross fast path. Existing typed producer metadata identifies
candidate immutable exported values. The proof requires an eligible exact
scalar view, exactly one reachable VSET, and domination of every VGET,
including strict same-block ordering. It directly renames the reads to
the scheduled writer's canonical root, skipping mutable-slot live-in
propagation and phi-placement for that variable. Mutable, multiple-writer,
non-dominating, unknown-type, or unproven values use the old proof. The
optional writer map is never allocated when there are no eligible
candidates; allocation failure retains the old path. The global frontier
is constructed only if a remaining eligible slot needs it. The physical
adapter and AIR block-local operand/wire contract do not change.

Both flags are default-off, including explicit aggressive AOT. Neither
changes parent AirCross trial admission. The existing diagnostic
`AIR_CROSS_SSA_TRACE=1` reports `cross-placement` applied, exports, reads,
rejected, and steps (charged placement budget units, not elapsed time).
A marked native producer uses feature ID 4 instead of the standalone
legacy descriptor bit 23; unmarked producers retain bit 23 and explicit
marked veto wins. Both carriers are cleared across deferred tier clones.
The direct proof keeps its private AirCrossRequest; marked C producers
resolve feature ID 17 into that existing request, unmarked clients keep
their legacy CirOptions bool. The separate feature-mapping branch adds no
algorithm or change to these default-off policies.
