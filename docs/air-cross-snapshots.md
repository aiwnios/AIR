# Experimental scalar AirCross snapshots

`--air-cross-snapshots` is an independent typed native AOT AirCross
allocation option. It does not activate that trial. Use
`--air-cross-ssa --air-cross-alloc --air-cross-snapshots` for SysV x86-64 or
AArch64 testing, or add `--air-cross-snapshots` to `-O3-aggressive`.
`--no-air-cross-snapshots` explicitly disables it. Ordinary O2/O3 and
explicit aggressive mode are unchanged unless this experimental option is selected. The x64 large-CFG and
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
