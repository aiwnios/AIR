# Checked loop-header test folding

`air/cfg_loop_test.h` is the loop member of the CFG rule family. It folds a
conditional header terminator when *every* reachable incoming edge
independently proves the same outcome, instead of trusting array order or a
single known value. It is an explicit checked rewrite, not a default
optimizer outside the existing one-attempt slot dispatcher.

```
rule fold_repeated_loop_test
  match cfg| loop_test(head:block, read:value, bound:value, predicate:value)
  require loop_incoming_outcomes(head, read, bound, predicate) as proof
  rewrite cfg| resolve_loop_test(head, proof)
end
```

## Proof

The header must be a `JNZ` on a word `EQ`/`NE` comparison of one `VGET` and a
same-typed literal, with no local `VSET` before that read. The function must
pass the bounded effect gate: pure word/BOOL operations, virtual-slot
`VGET`/`VSET`, and ordinary or volatile scalar `LOAD`/`STORE`/`FRAME_ADDR`
are admitted; calls, pins, switches, indirect control, atomics, debug/profile
metadata and label-address formation are refused. Memory cannot name or
change an addressless slot, and no admitted operation moves it, so the proof
needs no alias analysis for the header condition. Any other natural loop in
the function is independent: `members[head]` is this header's own union.
For this header:

- no outside predecessor into any other loop member;
- at least one real backedge (a self-edge counts).

A self-edge on the taken arm carries exactly the outcome that made it taken,
so it is one inductive edge fact; it is never evidence for the first entry.

For each exact predecessor edge, the proof walks backward over at most 16
single-predecessor blocks. It records the closest local test of the header
slot and the closest local write, and keeps the physical arm (taken or
not-taken) that leaves the test block toward the header. A test only counts
when it executes after the write that supplies the header value, so a stale
test cannot authorize the edit. Two forms of edge evidence are admitted:

1. **branch test** - the predecessor path reads the header slot (directly or
   through a forwarded value that is exactly the written operand), and the
   test outcomes imply the header test outcome;
2. **value outcome** - the closest write is a typed literal or `ARG | mask`
   whose forced bits decide the header comparison.

All edges must agree on one outcome. Different dynamic values, different
edge kinds (taken, not-taken, jump), multiple preheader entries, several
natural loops and more than two predecessors are handled by walking the
complete predecessor set, never by position.

## Live-out values

The edit changes only the header terminator. Every value, memory operation,
slot and block ID survives, and the discarded arm is unreachable on all
reachable paths, so a value carried out of the loop on the surviving exit is
preserved. The unit oracle exercises this with an accumulator held in frame
memory and returned after the loop, and with a validated volatile
load/store kept in the header.

## Edit

`air_cfg_commit_loop_test` recomputes the complete proof immediately before
editing and compares the header, test value, query, predecessor masks,
evidence masks, type and outcome. Only the header terminator becomes
`JMP`/`NEXT`; its `result` is cleared, liveness is recomputed for that block,
and every producer, slot and block-local value ID is preserved. A removed
arm was never taken on any reachable path, so no live-out value changes.

## Tests and controls

`test_air_cfg_slot_join` covers a two-edge loop where the preheader proves on
its fallthrough arm and the latch on its taken arm, two sequential natural
loops committed one after the other, a self-loop taken edge, and runtime
equality of the AIR interpreter before and after each edit. Negative controls
include a disagreeing incoming test, a second outside entry into a loop
member, a changed slot read, stale captures, an atomic RMW, and label-address
formation. Validated volatile memory and frame addresses are positive cases:
they stay in place and the fold still holds.

`air_c23_native_loop_test` compiles real C fixtures. `hot` keeps a redundant
header test that both incoming edges prove; `cold` is the already-folded
loop; `no_fold` keeps its test because the preheader only constrains the
bound argument. `hot_mem`/`cold_mem` keep the accumulator in frame memory and
return it as a live-out value. Emitted byte lengths are `hot=118`,
`cold=118`, `no_fold=119`, `hot_mem=93`, `cold_mem=93`, and everything runs
against an independent Python oracle. In the historical build with the now-retired `AIR_EXPERIMENTAL_LOOP_TEST=OFF` switch,
`hot` is 122 and `hot_mem` is 97: the compare and branch remain, while the
controls are unchanged.

## Duplicate audit

No other implementation performs this rewrite, so nothing was migrated:

- `air_fold_edge_branches` folds a *direct successor's* branch from one
  predecessor's test; it skips backward edges (`dst <= k`) and has no loop
  entry or multi-edge agreement proof.
- `air_cfg_prove_repeated_test` handles acyclic joins only; its
  `air_cfg_walk_acyclic` refuses every loop.
- `air_cfg_prove_phi_outcomes` folds a loop header from *materialized values*
  (literal or `ARG | mask`), not from edge-local branch tests; the dispatcher
  tries it first and this rule only when it declines.
- `air_eval_pure_vget_branch` in jump threading propagates one known reaching
  constant through empty blocks; it is not an all-incoming-edge proof.
- `air_cfg_prove_edge_split` (see [edge split](cfg-edge-split.md)) inserts an
  empty bridge on one edge; it removes no test and proves no outcome.
- `air_rewrite_natural_taken` retargets one named taken edge across an empty
  trampoline; it does not remove a header test or reason about PHI inputs.

The named PHI operand rules (`match_named_phi_pair`, `match_named_phi_triple`)
are observational only: they bind exact predecessor rows as typed captures and
edit nothing, so they neither duplicate nor change any rewrite.
