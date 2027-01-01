# Structured region memory PRE (experimental)

AIR's canonical SSA memory optimizer previously forwarded only from a
value established in a dominating block. Different available values on two
incoming edges could not be merged, and a load redundant on just one edge
remained at the join.

`include/air/block_spl_mem_pre.h` adds a bounded instance of the series /
parallel CFG decomposition approach of Cai et al., *Series-Parallel-Loop
Decompositions of Control-flow Graphs* (2026),
<https://arxiv.org/abs/2602.07627>. This is not a claim to implement that
paper's complete lifetime-optimal speculative PRE algorithm.

## Representation and proof

Reuse canonical `AirSsa` and its `AirFlow` CSR, dominator tree, and existing
`AirMemKey`/`AirAaFacts` alias helpers. No replacement IR or separate persistent
CFG is introduced. Recognize a two-way parallel region whose two arms are
series of atomic blocks and recursively nested parallel regions, with a unique branch and join. Every nonempty arm
block must have exactly one incoming and one outgoing edge, the branch must
have distinct successors, and the two arms must enter the join on distinct
edges. Triangles admit one empty arm. A region can occur inside an enclosing
loop; arbitrary cyclic subgraphs are not decomposed by the parallel grammar. The
separate LOOP production below admits a single-entry, single-backedge loop
with a returning series of blocks and an invariant memory address.

For an ordinary scalar integer load in a join after a short, pure,
nontrapping prefix, scan each series backward for an exact matching reaching
load or a typed, normalized store value. Stop at an unknown alias, partial
store overlap, volatile/atomic effect, call, or opaque barrier. Disjoint store
proofs reuse the existing memory optimizer's AA predicate. Frame/data address
and other supported pure address calculations can be rematerialized only
when needed, with a small bound.

- Both paths available: replace the original load with an SSA phi, or reuse
  a single dominating identical incoming value. No new load is introduced.
- Exactly one path available: insert the original load at the missing path's
  dedicated incoming edge, after preceding effects, then replace the join
  load with the phi. Split an empty arm's critical edge only when necessary.
  The insertion is not speculative: execution of that edge must have reached
  the original load, and only the permitted pure prefix is crossed.
- Neither path available: keep that read and consider later fully redundant reads.

Nested parallel regions compose per-key memory availability with an exact
inner join phi when both paths carry distinct known values. A missing inner
value can receive the original first anticipated read on its dedicated edge
only if every path from its merge to the anticipated read has a bounded,
nontrapping, effect-free continuation. The address and edge split must be
proved before committing any changes; if that proof fails, ordinary outer
placement remains available. A terminal join that returns
exactly the load and has no other effects is folded into direct arm returns,
eliminating its phi home, transfers, and join jump.

The bounded read-only prefix may eliminate up to three fully redundant reads
per join. Only the first ordinary read may receive a missing-edge load; the
pass never inserts one above a preceding read. A partial transform ends the
production; later fully available reads in a stable CFG use the same region.
Writes, volatile/opaque effects and trapping computations terminate scanning.
The broader prefix predicate recognizes nontrapping scalar integer math and
comparisons while the address rematerialization whitelist stays unchanged.
Ordinary terminal-load folding is disabled after a preceding read.

A flat partial triangle with a newly split missing edge can also copy a
one- or two-operation nontrapping scalar integer return suffix into the
two dedicated predecessors. Every other operand must dominate both edges;
no join-local phi, arbitrary operand rematerialization, additional load
or observable effect is copied. This avoids jumping from the new load
block back into a merge phi.

A flat full diamond can recognize a terminal DAG of two or three fully
available integer load leaves and at most two pure arithmetic nodes.
Every load must feed the terminal result, and all other operands must be
available on both incoming edges. The same suffix/DAG cloning machinery
maps each load to its exact arm value, clones the tiny return expression
in each predecessor, and uses the existing direct-return CFG operation.
It creates no new load or merge phi, preserves store order, and rejects
source hints, join phis, unproved leaves and other effects.

Existing stores remain in order. Fresh synthetic values carry no original
source-location ID; existing join phi predecessor and edge ordinals are
updated on a split. The canonical verifier is mandatory when PRE fires,
including configurations that otherwise skip verification. A failed trial
leaves the source `AirFunction` unchanged.

## Policy and limits

The shared pass is exposed as an **opt-in native x64 experiment**:

```sh
AIR_SSA_SPL_MEM_PRE_TRIAL=1 AIR_SSA_SPL_MEM_PRE_TRACE=1 aircc -O3 -c file.c
```

The call-site gate respects `--no-air-cfg-cleanup`. It runs after ordinary
SSA optimization, including loop passes, to avoid using stale original block
maps after splitting a critical edge. No default policy change is intended.
The candidate bounds function size, arm length, scanned instructions, pure
prefix length, rematerializations, and transformed loads; it refuses source
hint changes on a split and unsupported metadata. A small additional home
budget is allowed only for a PRE hit. The ordinary path remains available.

The LOOP production recognizes an anticipated header load with an invariant
address; it forwards the exact reaching store/load value from the backedge
via a loop-header phi. Its returning series can contain nested parallel
regions with exact child phis; a transparent arm inherits the header value.
A missing nested input may receive the next-iteration read only when the
latch is unconditional and the continuation to the next header is pure.
A conditional exiting latch must not execute that added read. A top-tested loop with a pure header guard can also carry a read from its
unique entered body. Known entry values require no CFG change. A missing
entry value receives the original read only on a cloned first-visit guard's
entered edge; a pure seed merge keeps the original header and its exit phis
intact. The zero-trip path reaches the original guard with identical inputs
and never touches the pointer. If necessary, the initial load is inserted only on
the entered edge, preserving the zero-trip guard. An unknown aliasing write,
volatile/opaque effect, or changing address defeats the transformation. A
transparent backedge with a known initial value can reuse that value without
a phi.

The bounded read-only loop-header prefix may carry up to three fully
available invariant cells; only the first ordinary read may receive a new
initial or returning-edge load. Later reads must have a proven entry and
backedge value, and the production stops after any partial placement that
can split an edge. Writes or opaque/volatile effects end the prefix.

Future work: broader cyclic regions, profile-aware profitability and
target-independent wiring. The loop trial advances
only nontrapping pure last uses that are ready before the recurrence update,
shortening overlapping live ranges so native register residency can coalesce
the old and new values without a split-edge jump. The x64 trial also reuses
a proven last-store 64-bit literal for an exact terminal return, when no
machine instruction has intervened.
Measure actual program runtime and compile cost on real projects before
default enablement. An eliminated load is not necessarily a speedup: phi edge
moves and rematerialized constants can cost more than load forwarding.
