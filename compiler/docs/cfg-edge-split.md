# One checked edge split

`air/cfg_edge_split.h` inserts an empty bridge block on one exact edge into a
real join. It is an explicit entry point, not part of the default optimizer.

```
rule split_named_edge
  match cfg| split_edge(src:block, dst:block)
  require splittable_edge(src, dst) as proof
  rewrite cfg| insert_edge_block(src, dst, proof)
end
```

## Proof

The function must be valid and bounded (64 CFG blocks, 1,024 values), without
block-indexed metadata (profile counters, branch probabilities, E2K block
tables), raw assembly, pins or switches. On the unmodified function the
existing predecessor/dominance analysis must find the exact edge `src -> dst`
with a distinct physical arm:

- `JMP` and taken `JNZ` arms retarget their explicit target;
- a `NEXT` edge becomes an explicit `JMP`;
- the implicit `JNZ` fallthrough arm is refused, because redirecting it would
  require renumbering blocks.

`dst` must already have at least two reachable predecessors, so the edit
really inserts a new edge into a join rather than renaming a private path.

## Edit

`air_cfg_commit_edge_split` re-proves the edge, the join, the source
terminator and the predecessor mask immediately before editing. It appends the
bridge as the last block (so no existing block, switch target, label address
or value is renumbered), retargets only the selected arm, and then re-runs
`air_valid` plus the complete predecessor and dominance analysis. The proposed
topology must show `pred[bridge] == {src}` and
`pred[dst] == (old_preds - {src}) + {bridge}`; otherwise the source arm and
block count are rolled back and the proof fails. The bridge is an empty
unconditional jump, so the program's values and runtime behavior are
unchanged.

## Tests and controls

`test_air_cfg_slot_join` splits a taken arm, a `JMP` arm and a `NEXT` arm,
checks the appended empty block, unchanged values, unchanged dominators for
all old blocks, and interpreter equality before/after. Negative controls are
a non-edge, the implicit fallthrough arm, a non-join destination, a self-edge
and a stale proof whose source arm moved before commit.

Object evidence on the taken-arm fixture: the emitted function is 59 bytes
before the split and 64 after, exactly one extra five-byte unconditional jump
for the bridge; no value or memory operation is added and both versions
interpret to the same results. This rule enables topology edits, it is not a
code-size optimization.

## Duplicate audit

No other pass inserts a bridge on an arbitrary edge. `air_cfg_forward_empty`
and `air_thread_jumps` only retarget or forward existing empty blocks without
changing the block count; `air_cfg_prepare_transparent_natural_loop` bypasses
an existing trampoline; this rule creates one. Nothing was migrated.
