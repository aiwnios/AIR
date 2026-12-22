# Opt-in CFG rule: a named taken edge

`air/cfg_explicit_rewrite.h` exposes one explicit experiment,
`air_rewrite_natural_taken(f, source)`. No default optimizer, frontend
or CLI path calls it. The grammar matches a JNZ's named taken edge,
destination block and local condition value; its sealed proof captures
a natural header, and the edit retargets only that same named edge.

```
rule natural_taken_bypass
  match cfg| taken(src:block, edge:edge, via:block, condition:value)
  require transparent_loop_edges(edge, via, condition, incoming:taken_predecessor, latch:natural_backedge)
  rewrite cfg| retarget_loop(edge, incoming, latch)
end
```

The graph must already have a natural loop in AIR's reachable,
conservative CFG analysis. The old destination `via` is an
instruction-empty, source-unannotated direct jump to that header. The
header dominates both `source` and `via`; both are natural-loop members.
The input is a validated in-memory AIR function, bounded to 64 blocks
and 1024 values. The generated rule uses `air_cfg_query_edge` for the reachable
taken edge into `via` and the direct natural backedge out of it. The
checked edit must consume both of those facts, in order, from that same
analysis; a bare block ID does not authorize an edit. The
read-only query names one explicit arm and establishes a backedge only
when the destination dominates the source, not when its index is smaller.
A duplicate JNZ destination, switch/indirect edge, or unreachable source
does not yield a named fact. The queries and commit run immediately on the
same analyzed graph; neither fact is a proof about aliasing or values.
The effect/shape gate runs first and declines every nonempty trampoline,
even a single load, call, or virtual-slot write. There is one on-demand CFG
analysis, no repeated rule scan or new work in ordinary compilation. The use of a natural loop never depends on
physical block numbering, source braces, or frontend scope.

The skipped block is a transparent state transfer. AIR values are
block-local and there are no per-edge SSA argument lists in this IR.
Virtual slots are shared ordered state: an empty block cannot write
them, read memory, trap or move the source condition. Therefore the
selected edge delivers the same state to the header. An additional
predecessor to `via` **is allowed**: its edge and the entire `via` block
remain in place. The selected JNZ's condition, false successor, source
line, numbering and side-effect/value lists are unchanged. The real
fixture uses two latches, changes one true edge, and returns a live sum
on the selected latch's false exit. Both generated programs are checked against the independent triangular-number result,
as is the unoptimized AIR interpreter. The fuel witness skips exactly
one trampoline terminator when the selected edge is taken, and skips
none when only the other predecessor visits the trampoline.

The proof is consumed immediately and never cached across CFG changes.
The commit rechecks the named edge's source, original target, condition
and false successor before the one-field update. Rejects leave the
function untouched. This probe declines unmodelled edge or source
metadata: profile counters, debug/unwind callbacks, exported target
maps, pinned/raw or indirect control, address-taken labels, switches,
non-integer conditions, and nonempty or annotated trampolines. It does
not claim a proof for arbitrary PHIs, copied instructions, memory
aliases, memcpy, or loop transformations. Generalizing beyond an
empty state transfer needs an explicit representation of the
new effects or edge values.
