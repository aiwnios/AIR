> Historical snapshot of AIRRules at cfa05f3f. The links, commands and generation steps below describe that revision. See the [current C optimizer index](../../optimizer-rules.md).

# Verifying AIRRules work

This guide is for a developer or a verifier checking one AIRRules lane before
it merges. It covers the three mechanical checks every lane runs, how to read
the differential harness output (including `UNFIRED` and `OVERBROAD`), how the
harness separates the e-graph and block-local passes, how to scan lanes for
duplicate names, and how to add a new capture kind end to end.

A lane is **verified** when the bootstrap snapshot is current and the
differential and scalar-fuzz harnesses report no disagreement for that tip.
Verification is bounded and differential: it is evidence, not a proof of all
inputs. A `PASS` line means no counterexample was found in the fixed-seed
search, not that none exists.

## 1. Per-lane checks

Run these from the repository root after building:

```sh
# 1. The checked-in bootstrap snapshot must match the generator byte for byte.
python3 -OO tools/gen_optimizer_rules.py src/rules/optimizer.airrule \
  include/air/bootstrap --check \
  --x64-div-packets src/rules/drafts/x64-registers.airrule \
                    src/rules/drafts/x64-register-cohort.airrule \
  --frame-reload-draft src/rules/drafts/private-frame-load-reuse.airrule

# 2. Differential harness: interpreter equivalence across e-graph and local passes.
./build/test_air_rule_differential

# 3. Scalar proof identities plus a random-DAG differential of the real combiner.
./build/test_air_scalar_rule_fuzz

# 4. Cross-lane duplicate names (no build or checkout needed).
python3 tools/scan_optimizer_lanes.py --repo .. --pattern 'refs/heads/retard/*'
```

`ctest` runs the same checks under their registered names, together with the
rest of the rule lane:

```sh
ctest --test-dir build --output-on-failure \
  -R 'air_integer|air_rewrite|air_local|air_rule_differential|air_scalar_rule_fuzz'
```

That set includes `air_integer_identity_rules` (and its `_bootstrap` twin),
`air_rule_differential` (and its bootstrap twin), `air_scalar_rule_fuzz`,
`air_rewrite_generator`, `air_rewrite_inspector`,
`air_rewrite_bootstrap_current`, `air_local` and `air_local_bootstrap`.
`air_integer_rhs_rules` is built with `AIR_RULES_STATS=1` and checks the
per-rule matcher counters.

To verify one lane tip without disturbing any existing worktree:

```sh
git worktree add --detach /tmp/verify-tip retard/matchpd-bitwise-1221
cd /tmp/verify-tip/compiler
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build -j"$(nproc)" --target test_air_rule_differential test_air_scalar_rule_fuzz
# ... the four checks above ...
```

The bootstrap check needs no build; the two harnesses need only their own
targets. A full `cmake --build` is still the safest before running the whole
`ctest` filter.

## 2. Reading the differential output

`test_air_rule_differential` prints one line per catalog entry:

| Line | Meaning | Action |
|---|---|---|
| `AIR_RULE_DIFFERENTIAL_FIRED <rule> egraph=N local=M/T` | The rule rewrote at least once in the e-graph (`N` of `T` trials) and/or the block-local pass (`M` of `T`). | None; the equivalence check passed. |
| `AIR_RULE_DIFFERENTIAL_UNFIRED <rule>` | The shape was built and interpreted, but neither pass rewrote it in any trial. | Not a failure by itself. Confirm it is expected (cost-gated extraction, a rule whose guard needs a shape the family does not force, or a local-only rule the e-graph cannot select). If the rule is new, make the family force its domain rather than leaving it untested. |
| `AIR_RULE_DIFFERENTIAL_NEAR_MISS <rule>` | A near-miss entry stayed rejected in both passes. | The desired result for a negative control. |
| `AIR_RULE_DIFFERENTIAL_OVERBROAD <rule>` | A near-miss entry was rewritten by the e-graph or the local pass. | Treat as a correctness signal even if the result happens to be equivalent: the matcher admits a shape its proof was supposed to reject. Inspect the proof domain and the near-miss construction. |
| `MISCOMPILE rule <rule>: minimized inputs = [...]` | The unscheduled reference, the rule-disabled schedule, the rule-enabled schedule and/or the local-combine result disagreed. | The printed draw sequence is already minimized. Replay it with the same fixed seed, then fix the proof or the wrapper. |

A rule marked `near_miss` in `EXPR_RULES` is a negative control, not a rule
that failed to fire; `UNFIRED` is deliberately not printed for it. A normal
rule can print `UNFIRED` while still being correct: the harness exercises the
matcher, it does not require an edit. The `PASS` summary counts how many rules
had at least one e-graph rewrite and how many had at least one local rewrite,
so a lane that never fires in one pass is visible without failing.

`test_air_scalar_rule_fuzz` has no per-rule output. For every proof family it
asserts that admission implies the mathematical identity on random 8/16/32/64-
bit words, and it runs the real combiner on random 64-bit DAGs against the
plain C reference. A failure names the family or shrinks to the DAG that broke
equivalence. Rejection is allowed to be conservative; admission is not.

## 3. How the harness separates the passes

For every expression rule, `run_case` builds one small AIR function and
evaluates it four ways:

1. **Unscheduled reference** - the AIR interpreter on the function as written.
2. **E-graph disabled** - `air_schedule(..., AIR_SCHED_MODE_FULL, ...)`. The
   function is scheduled, but e-graph rewriting is off.
3. **E-graph enabled** - `air_schedule(..., AIR_SCHED_MODE_EGRAPH, ...)`, the
   production pre-RA rewrite pass.
4. **Block-local combine** - a separate copy through `air_optimize`, because
   `air_schedule` does not run the block-local pass. Keeping it on a separate
   copy avoids pre-simplifying the shapes the e-graph is meant to see.

All four must interpret to the same result. The `rewrote` mask records bit 0
for the e-graph and bit 1 for the local pass (`local_changed` or a matcher
counter hit when the build has `AIR_RULES_STATS`). `UNFIRED` requires both
bits clear; `OVERBROAD` fails if either bit is set on a near-miss entry.

This separation matters because a rule can be wired into only one consumer.
A local-only rule is still exercised for equivalence when the local pass runs,
while the e-graph arm stays clean; an e-graph rule can fire in the enabled arm
without the local pass changing anything. Neither arm proves memory effects or
control flow: CFG rules have their own checked-edit section in the same
binary, and target rules have a separate generator section.

## 4. Cross-lane duplicate scan

[`tools/scan_optimizer_lanes.py`](../tools/scan_optimizer_lanes.py) reads each
lane tip with `git show`, so nothing is checked out or built. It compares:

- **rule names** by their exact source block in `optimizer.airrule`;
- **proof names** by their registry and sealed signature
  (`PROOFS`, `MEMORY_PROOFS`, `TARGET_PROOFS`);
- **match constructors** by the capture-name tuple of every `match` arm.

A name that appears in several lanes with the same definition is shared
history and only counted. A name with different definitions, or a proof
registered in two registries, is a `CONFLICT` and the tool exits nonzero.
Duplicates of inherited names are expected; a conflict is the merge decision
that needs a human.

## 5. Adding a capture kind end to end

The `truth_value` and `zero_one_value` kinds are the worked examples. Follow
this order; each step has a real failure mode.

1. **Write the contract first.** State the fact, its inputs, its outputs and
   what invalidates it. Keep different facts in different kinds: `truth_value`
   serves logical inversion, `zero_one_value` is the general value class, and
   they deliberately do not share a classifier. A new kind is a new contract,
   not a rename.

2. **Register the proof in the generator.** Add a `ProofSignature` to
   `PROOFS` (or `MEMORY_PROOFS`/`TARGET_PROOFS`) in
   [`tools/gen_optimizer_rules.py`](../tools/gen_optimizer_rules.py), with
   ordered input kinds and ordered output kinds. The output kind name becomes
   part of `PROOF_KINDS`, and therefore of the closed `KINDS` registry, with no
   second table to update. If the kind is also a match capture, add it to
   `MATCH_KINDS` instead.

3. **Declare the match constructor.** Add it to
   `EXPR_MATCH_CONSTRUCTORS` (or the CFG equivalent) so diagnostics can
   suggest it, then extend `lower_expr` - or a table-driven
   `STRUCTURAL_RECIPES`/`ARITH_RECIPES` entry - to validate the capture flow:
   every proof input is a match capture or an earlier proof output, and every
   rewrite argument has the declared kind.

4. **Write the sealed proof fragment.** A scalar proof is a fixed C template
   emitted from `compile_rules` under a section macro; it fills its declared
   outputs and must not touch the edit. A structural proof is a
   `STRUCTURAL_EXPR` entry with a `section`, a `context` (`air` or `egraph`),
   the `rules` it serves, its `outputs` and a read-only body. `air` context
   provides `const AirFunction *f` and the matched value id; `egraph` context
   provides the graph and e-node ids. Never mutate the function or graph in a
   fragment.

5. **Add the rule to `optimizer.airrule`.** Match the shape, bind the proof
   outputs, and make the rewrite use only captures or proven outputs. The rule
   source contains no C.

6. **Wire the consumer.** In [`include/air/local_combine.h`](../include/air/local_combine.h)
   add a wrapper that initializes the output locals, defines the section
   macro and includes `rewrite_expr.inc`, then call it from the right branch of
   `air_local_combine`. For an e-graph recipe the consumer is the matching site
   in [`src/sched.c`](../src/sched.c). If the outer opcode is not already
   passed to the pass, extend the `shape` mask in `air_local_candidate` rather
   than making the wrapper unreachable. Add an `EXPR_SECTIONS` entry so
   `--coverage` reports the rule live with a generated symbol.

7. **Regenerate and check.**

   ```sh
   python3 tools/gen_optimizer_rules.py src/rules/optimizer.airrule include/air/bootstrap \
     --x64-div-packets src/rules/drafts/x64-registers.airrule src/rules/drafts/x64-register-cohort.airrule \
     --frame-reload-draft src/rules/drafts/private-frame-load-reuse.airrule
   ```

   Then run the `--check` form and the focused `ctest` filter.

8. **Test at every level.** A positive AIR fixture and a real near miss in
   [`tests/test_integer_identity_rules.c`](../tests/test_integer_identity_rules.c);
   a proof-family identity check (and a random-DAG shape) in
   [`tests/test_scalar_rule_fuzz.c`](../tests/test_scalar_rule_fuzz.c); a
   builder family plus an `EXPR_RULES` entry, with a `near_miss` twin where a
   shape must be rejected, in
   [`tests/test_air_rule_differential.c`](../tests/test_air_rule_differential.c);
   and a generator mutation (removal changes exactly its section, re-adding it
   under another name is a duplicate recipe) in
   [`tests/test_optimizer_rule_generator.py`](../tests/test_optimizer_rule_generator.py).

9. **Document it.** Add the semantic ID and negative control to
   [the ledger](airrules-semantics.md), refresh
   [the catalog](airrules-catalog.md) counts, and describe the new family in
   [the DSL guide](optimizer-rule-dsl.md).

## 6. Rolling verification snapshot

The lane tips below were checked with the commands in section 1 on
2026-12-22. Refresh this table for every verifier pass; a stale row is worse
than no row.

| Lane | Tip | bootstrap --check | differential | scalar fuzz |
|---|---|---|---|---|
| retard/matchpd-arith-1221 | d7256c38 | PASS | PASS | PASS |
| retard/matchpd-bitwise-1221 | 9b3923d5 | PASS | PASS | PASS |
| retard/matchpd-casts-1221 | ce2ff8ba | PASS | PASS | PASS |
| retard/matchpd-minmax-1221 | c6c525cc | PASS | PASS | PASS |
| retard/matchpd-select-1221 | 40e3fd74 | PASS | PASS | PASS |
| retard/audit-bootstrap-1221 | e44a439d | PASS (contained in the verified tree) | PASS | PASS |
| retard/audit-gaps-1221 | ca55dc49 | PASS | PASS | PASS |
| retard/audit-neon-1221 | 0a47fe65 | PASS | PASS | PASS |
| retard/audit-posit-1221 | 4a6ad9a3 | PASS | PASS | PASS |

The duplicate scan over those tips reported no conflicting rule, proof or
constructor definitions.
