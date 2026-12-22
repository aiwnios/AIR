# Register-allocation affinity interface (checkpoint)

Status: draft for coordination. Owner of allocator internals: this worker
(`wrk_9639df24`). Owner of typed edge/copy metadata: Astra (Bibisi). Integration:
Sol. Base pin `c37db9d61e149ceeb32a13fa34bee8054e8fd722`.

## What the allocator currently derives by itself

The x64 allocator (`compiler/include/air/x64_layout.h`) already sees the whole
function, so it can derive weak affinities without new metadata:

- **Edge/phi affinity**: a block exit consumes `b->result`; the successor may
  read that value. `AirBlock.{exit,result,target}` plus the CFG successor set
  (`JMP`/`JNZ`/`NEXT`/`SWITCH`, indirect `JMPI` excluded) name the value that
  flows along each edge.
- **Copy affinity**: `AIR_COPY` (`v->a` to `v->b`), and call argument/result
  placement (`AirCall.{arg_start,nargs}`, `call_args[j].val`,
  `x64_result_gpr`/`x64_result_xmm`).
- **Variable affinity**: `AIR_VGET`/`AIR_VSET` with `v->imm` naming an `AirVar`
  whose home is `var_reg[v]` or `var_slot[v]`.

This is enough to prefer the same home for a block result and its successor
use, and to coalesce a copy source with its destination when their ranges
touch. It is *not* enough to see typed phi/copy groups that the frontend has
already lowered away, or to know which edge values are simultaneously live.

## Proposed typed metadata (Astra owns it)

Read-only, optional, attached to `AirFunction` (NULL keeps today's behavior):

```c
typedef enum { AIR_AFF_PHI = 0, AIR_AFF_COPY = 1, AIR_AFF_ARG = 2 } AirAffKind;

typedef struct {
  unsigned from;   /* value id whose home should be preferred */
  unsigned to;     /* value id that should inherit it */
  uint8_t  kind;   /* AirAffKind */
  uint8_t  type;   /* AIR_* scalar type of the pair */
  uint16_t flags;  /* 1 = from is dead after the edge (safe to coalesce) */
} AirAffPair;

typedef struct {
  unsigned pred, succ;      /* edge, succ == pred + 1 for fallthrough */
  unsigned first, count;    /* slice into AirAffinity::pairs */
} AirAffEdge;

typedef struct {
  const AirAffPair *pairs;
  const AirAffEdge *edges;
  unsigned npairs, nedges;
} AirAffinity;
```

Consumption contract:

- The allocator treats each pair as a *preference*, never as a correctness
  fact: it may assign `from` and `to` the same register/slot when their
  segments do not overlap, and must ignore the pair otherwise.
- `flags & 1` (from dead after the edge) permits a destructive coalesce at the
  edge; without it the pair only biases eviction/splitting choices.
- Edge entries are grouped per (pred, succ) and sorted by `pred`; the
  allocator builds an index once per function. Missing/empty metadata keeps
  the current CFG-derived fallback.
- No ownership transfer: the allocator never frees the metadata, and it is
  not serialized into the LTO wire format (it is a backend-internal hint
  recomputed by the frontend/backend that produced the AirFunction).

## Where it lives

- Metadata types: a new `compiler/include/air/regalloc_affinity.h` owned by
  Astra, included by `ir.h` only as an optional pointer field on
  `AirFunction` (or a separate `air_regalloc_hints(const AirFunction *)`
  accessor to avoid touching `ir.h` layout).
- Producer: Astra's typed edge/copy lowering, before PRE; it fills the arrays
  from the same typed IR it already walks.
- Consumer: this worker's whole-function linear scan. The scan reads pairs at
  edge boundaries and at copy definitions; it never mutates the metadata.

## Split of work

1. **This worker**: allocator internals - lifetime holes, call/backedge
   splitting, spill/eviction, linear-scan decisions, segment records and the
   emitter transitions. Fallback to the per-block allocator when metadata or
   CFG properties are unsupported (indirect jumps, raw asm, pins).
2. **Astra (Bibisi)**: typed edge/copy metadata above, then PRE.
3. **Sol**: integration and final benchmark table; no duplicate writes to
   `x64_layout.h` from the other lanes.

## Current stage

- Worktree: `/home/chuddie/scratch-regalloc` (disk-backed, never pushed),
  rebased on the authoritative pin `3e5b5261c5aab2bfdf7a868ea437167baa4d63f9`.
- Stage 0: `--air-global-regalloc` flag plumbing plus an optional
  callee-saved home for SSA values that survive calls; default off, so
  ordinary output is byte-identical.
- Stage 1 (WIP, handed off): per-value segment records in `AirAllocation`
  (`AirSegment`, `AirSegMove`, `seg_off`/`move_off`), `air_home_at()`, a
  segment-aware `x64_read_gpr`/`x64_read_xmm`/`x64_store_result_*`, a move
  hook at each value position, and `compiler/include/air/x64_global_alloc.h`:
  cross-block liveness bitsets, live ranges with holes, loop/PGO-weighted
  linear scan, call splitting with save/reload moves, and callee-saved
  preference for call-spanning ranges. It builds and runs on small inputs
  but its generated code has NOT been differentially validated, and the
  remaining direct `a->reg`/`a->spill` operand reads in the emitter are not
  yet converted. Fallback to the per-block scan covers raw asm, pins,
  indirect jumps, setjmp and `va_start`.

## Handoff

The allocator lane moves to Bibisi's team. My allocator internals stay as the
base; Astra adds the typed edge/copy metadata above, then PRE; Sol integrates.
No duplicate writes to `x64_layout.h`.
