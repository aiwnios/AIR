> Historical snapshot of AIRRules at cfa05f3f. The links, commands and generation steps below describe that revision. See the [current C optimizer index](../../optimizer-rules.md).

# AIR optimizer rules

The build reads one canonical [AIRRules file](../src/rules/optimizer.airrule).
Both the scalar and checked CFG rules compile into ordinary static C.
The native compiler has no rule parser, callback registry, matching VM,
dynamic allocation for rules, or executable text.

The [AIRRules catalog](airrules-catalog.md) is the companion inventory: what
the five rule families contain, the sealed proof catalog, what the DSL still
cannot express, and an end-to-end rule walkthrough.

## Scalar rules

Use the same match, proof and rewrite structure as the CFG rules:

```
rule cancel_self_xor
  match expr| xor(width:int_type, lhs:value, rhs:value)
  require same_value(lhs, rhs)
  rewrite expr| zero(width)
end
```

The scheduler supplies its existing same-value proof and result width.
The generated dispatch returns the ordinary typed zero, after constant
folding, without dropping independent effects or traps in the producer.
SUB remains before XOR in the same-value dispatch. A rule can bind only
values allowed by its constructor or proof, and its rewrite must use the
same checked operands and result type. Duplicate recipes are errors. No
new optimizer stage, priority mechanism, or native option is introduced.

GCC match-and-simplify and Cranelift ISLE inspired these patterns, but
neither language is a build input or parsed by the generator. The migration
keeps the previous generated C byte-for-byte, including internal provenance
comments. The former integer identity and RHS `.def` rows now live in this
same file. Their generated switches keep the old caller guards and case order.

For an integer multiplication by a constant power of two greater than one,
the matcher binds its base-two exponent and builds a left shift at the
original result width. The scheduler still canonicalizes the constant to the
right, requires the data operand to match the result width, and interprets
the multiplier as a width-masked bit pattern. The generated guard checks the
power of two and rejects out-of-range shift counts. Zero and one retain their
earlier simplifications. The rule operates on AIR's integer bitvectors, not
on source-level signed shifts, and does not change overflow checks, float
operations, effect barriers, or trapping producers. Any unhandled match drops
through to the existing scheduler cases.

The nested form recognizes `(x + C1) + C2` and rebuilds one add with the
width-correct sum of the two literal constants. It matches two ordinary
integer adds at the same result type, requires the unchanged data value at
that width, and rejects opaque producers as nested operations. The `sum_immediates` proof uses the existing AIR fold for supported integer
encodings. Unsupported widths or unrepresentable constants refuse the
match, and signed result bits are normalized without host signed overflow.
The scheduler still owns both the match's effect/width facts and replacing
the value; this recipe does not cross a barrier or delete a trapping input.
Other associative operators keep their existing path.

The accepted constructors, proof names and edits are closed. There is no
embedded C, user-defined predicate, open-ended nested matching or
cross-category rewrite. An unrecognized form is an error, not a rule that
silently does nothing.

The fixed RHS dispatch can replace XOR by bitwise complement and multiply by
modular negation when the immediate is all ones at an exact 64-bit result
width. The already evaluated LHS must also be a full word; its signedness
does not change these bitwise operations. The rewrite retains the original
result type, the LHS's other uses, and any volatile, calling, or trapping
producer. A narrow or zero-extended mask is not enough. One-bit multiply
by one still takes the identity arm. AEGraph keeps its existing minimum
size threshold; a lone operation may bypass it. This adds neither a C
signed-overflow assumption nor a target instruction path.

## Capture grammar

Every match output and sealed proof result is a typed capture. The closed
type registry is shared by constructors and proofs: `int_type`, `immediate`,
`value`, `block`, `edge`, `predicate`, `local` and `branch_arm` for structural
AIR identities; `air_store`, `air_load` and `gpr64` in the draft catalogs;
and the sealed result types such as `shift_amount`, `checked_test` or
`checked_phi_branch`. A misspelled type reports the closest known kind, for
example `capture via must declare type block (unknown capture type 'val';
did you mean 'value'?)`. A known but wrong kind keeps the plain
`must declare type` diagnostic.

`truth_value` is a sealed proof result, not a match input: it is a value id
that a proof has established to be 0/1. The `truth_valued` proof produces it
from a word whose known bits leave only bit zero (a boolean producer, a 0/1
immediate, or a masked word such as `x & 1`), and a later proof in the same
arm may consume it, for example `logical_inverse_pair(truth, inverse)`.
Because the kind is registered from the proof signature, a rule can only
obtain one by running that proof; it cannot capture an arbitrary value as
`truth_value`.

`zero_one_value` is the general companion, with its own proof and kind. The
`zero_one_valued` proof classifies a word whose known bits leave at most bit
zero possibly set (`(may_one | ~may_zero) & ~1 == 0`): boolean producers,
0/1 immediates, `x & 1`, comparisons of 0/1 words, selects of 0/1 arms, and
zero- or sign-extensions of a 0/1 word. It is deliberately not the same fact
as `truth_value`: the logical-inversion family keeps its own classifier so
the two contracts can evolve separately.

`type` is a typed-result fact: a full AIR type (width and signedness) rather
than the width-only `int_type`. It is produced by a sealed proof - for example
the narrow AIR type of an extension pair in `narrow_zext_compare` and
`narrow_sext_compare` - and may be consumed by a later proof or by the
rewrite. The rewrite constructor `compare_narrow(width, predicate, lhs, rhs,
narrow)` records it, so a rule cannot name a type it did not prove.

A capture may also carry a repetition marker before the type: `name?:type`
(zero or one), `name*:type` (zero or more) or `name+:type` (one or more).
Required captures precede flexible ones, and at most one repeated capture is
allowed and it must be last. `--inspect` reports `"repeat"` for any capture
that is not a single value.

The repetition markers are grammar-level today. Every sealed constructor and
proof in this tree has a fixed arity, and `require_form` refuses optional or
repeated arguments unless a recipe explicitly opts in; none does. The
production catalog is therefore unchanged. A future sealed constructor can
consume the new shape without reopening the parser, and a repeated capture is
referenceable as its element type.

## Ordered alternatives

One rule can carry several arms separated by `alt`:

```
rule keep_same_operand
  match expr| and_same(width:int_type, lhs:value, rhs:value)
  require same_width_value(width, lhs, rhs)
  rewrite expr| keep_lhs(width, lhs)
  alt
  match expr| or_same(width:int_type, lhs:value, rhs:value)
  require same_width_value(width, lhs, rhs)
  rewrite expr| keep_lhs(width, lhs)
end
```

Each alternative is a complete match/require/rewrite arm. All arms of one
rule must use the same match signature: the same capture names, types and
repetition markers in the same order. Arms are ordered and the first
successful match commits; there is no backtracking. The generated scalar
dispatch is a C switch keyed by the opcode, so at most one arm is a candidate
for a given instruction, and arms may repeat a constructor when their guards
select different switch sections. A repeated arm that would emit the same
committed case twice is rejected by the lowering (`duplicate fixed
identity`, `duplicate expression recipe`) instead of silently losing the
later arm.

When consecutive arms of one rule commit to the same switch body, the
generator emits one fallthrough label group (`case AIR_ADD:` followed by
`case AIR_SUB: return ...;`). The first arm's provenance comment is kept.
Identical bodies from independent rules are not merged: that would reorder
the pinned bootstrap dispatch, and the existing output is a compatibility
contract.

Expression rules always admit alternatives because every arm lowers to an
opcode-keyed switch case. A checked CFG/CIR adapter normally has one match
identity, so further arms are rejected. The terminal-return adapter is the
exception: it matches the diamond once and then commits the first arm whose
polarity proof succeeds, so `terminal_branch` arms compose into one ordered
`if (prove...) return commit...;` chain in source order. Any other CFG arm
would need a second entry point or a new proof recipe and is rejected with a
diagnostic naming the boundary. Guard fallthrough inside one opcode is not
generated for expression rules: the adapters return one committed decision
per case and callers rely on a single no-rule fallthrough, so a second guard
for the same constructor and section is rejected rather than evaluated
speculatively. Memory and register drafts do not accept alternatives.

## Generator diagnostics

The generator validates the whole source before writing any file and reports
the source line, the expected form, and a closest legal name where one
exists. Unknown proofs, constructors, register packet families and capture
types all carry a suggestion; an arity error shows the sealed name, the
expected count and what was actually written. Invalid rules never modify a
previously generated output, and `--check` reports stale files without
rewriting them.

## Differential safety harness

`tests/test_air_rule_differential.c` (ctest `air_rule_differential`) is a
bounded, deterministic differential check of the generated adapters. It
never reimplements a rule: it builds small AIR functions around each rule's
matched shape and asks the production engine to decide.

- For every expression rule, a fixed-seed xorshift stream synthesizes typed
  operands and immediates. The same function is interpreted three ways: as
  written, after `AIR_SCHED_MODE_FULL` (e-graph rewriting disabled), and
  after `AIR_SCHED_MODE_EGRAPH` (rules enabled). Any disagreement is a
  miscompile. Every random draw is logged, so a failure is replayed and
  shrunk by trying simpler values; the minimized draw log and rule name are
  printed before the assertion fires.
- CFG rules are checked on small CFGs containing the matched shape: the
  checked edit runs directly, interpreter results must agree before and
  after, and a near miss (wrong candidate, mismatched edge, or a mutated
  proof input) must be rejected with every value and block byte-identical.
  Covered adapters: jump threading, `taken`/natural loop bypass,
  repeated-test join, live-slot bridge, PHI operand matching and PHI
  literal branch.

The CIR-source adapters (`cir_rewrite_terminal_truth` and
`cir_rewrite_private_byte_copy`) are not reachable from this AIR test
target: they consume a `CirFn` from the C23 frontend and are covered by
that frontend's native tests. Named PHI pair/triple and loop-test folding
belong to another lane and are absent from this checkout. Memory drafts
are inspection-only - no runtime proof or edit function exists for them -
so they cannot be run differentially here.

The run prints how many expression rules had at least one e-graph rewrite and
lists any that did not; rules whose dispatch lives in the local-combine path
rather than e-graph extraction are still exercised for equivalence but may
not report a rewrite. The harness is bounded to a few hundred cases and runs
in well under a second.

## Coverage and explanation

`--coverage` prints a deterministic JSON inventory without writing files:

```sh
python3 tools/gen_optimizer_rules.py src/rules/optimizer.airrule --coverage
```

Each `rules` entry lists the source line, category, match and rewrite
constructors in arm order, the sealed proof signatures it invokes, the
generated output file(s) and C symbols, the consuming pass and source files,
any proof result bound but never consumed (`unused_outputs`), and a status. The
top-level `unused_proofs`, `unused_constructors` and `dead_rules` arrays flag
registered proofs or constructors no rule uses, and rules that contribute no
generated symbol. `unclassified_rules` lists rules whose constructors have no
inventory entry yet (for example a constructor added by another lane): they
are reported, never counted as dead. A rule with no inventory entry and no
generated symbol gets the `pending` status, not `live`; its constructors stay
in `unclassified_rules` until an adapter exists. Pending is a work marker, not
a shipped rule: `dead_rules` ignores it, but a live entry with no C symbol is a
generator error. A rule must not be documented as shipped while it is pending.
Draft catalogs use the same shape with `inspection-only` status; register
packets report `dead_packets` for packets with no runtime artifact. Coverage still validates the complete source first,
so it never inventories an invalid catalog. The inventory is per source file:
a memory draft that only uses the store proofs reports the load proofs as
unused.

`--explain RULE` prints one rule's ordered arms, each proof input with its
origin (`match` or an earlier proof step), the proof outputs, the rewrite and
its origins, and the generated C symbols, followed by the consuming files:

```sh
python3 tools/gen_optimizer_rules.py src/rules/optimizer.airrule --explain adjust_xor_literal_equality
```

Both modes are read-only like `--inspect`, accept one rule source, and cannot
be combined with `--x64-div-packets` or `--frame-reload-draft`.

## Target recipes

`target|` is the backend-selection category. It uses the same typed
captures and sealed proofs, but its output is a C predicate in
`rewrite_target.h`, not a value edit:

```
rule x64_cmp_zero_test
  match target| compare_immediate(width:int_type, lhs:value, rhs:immediate)
  require zero_immediate(rhs)
  rewrite target| compare_as_test(width, lhs, rhs)
end
```

The rule source can only name the documented reshape; each target
constructor has one fixed C template in the generator. Integer cost,
register availability and instruction choice stay in the backend hook, so
the DSL never embeds x64 opcodes, register names or a cost model. Target
rules run after scalar value reduction and must not duplicate the AEGraph
scalar path.

Beyond x86-64, AArch64, and RV64, `target|` covers s390x and E2K selection
decisions:

- **s390x:** `s390x_shift_imm` (6-bit shift counts), `s390x_add_imm16`
  (`AGHI` signed 16-bit immediate), `s390x_add_imm32` (`AGFI` signed 32-bit
  immediate), and `s390x_address_disp20` (`LAY` signed 20-bit displacement,
  `-524288..524287`).
- **E2K:** `e2k_commute_immediate` (commute operands when a constant exceeds
  the 5-bit `src1` encoding), `e2k_invert_compare` (invert a large-immediate
  compare instead of forcing a register materialization), and
  `e2k_strength_reduce_power` (exact power-of-two strength reduction).

## Expanded ISLE/match.pd rewrite families

Additional scalar `expr|` rules lower to guarded `#if defined(AIR_...)`
sections in `rewrite_expr.inc` so callers opt in per family without altering
unrelated passes:

- **Bit-select / mask blend:** `select_bits_by_mask`
  (`AIR_INTEGER_BIT_SELECT_MASK`) canonicalizes `(x & ~m) | (y & m)` for
  nontrivial in-width masks.
- **Double unary involution:** `cancel_double_neg`
  (`AIR_INTEGER_DOUBLE_NEG`) and `cancel_double_not`
  (`AIR_INTEGER_DOUBLE_NOT`) simplify `-(-x)` and `~(~x)`.
- **De Morgan simplifications:** `demorgan_and_to_nor`
  (`AIR_INTEGER_DEMORGAN_AND`) and `demorgan_or_to_nand`
  (`AIR_INTEGER_DEMORGAN_OR`) rewrite `(~x) & (~y)` and `(~x) | (~y)`.
- **Redundant widening extensions:** `drop_redundant_zext`
  (`AIR_INTEGER_REDUNDANT_ZEXT`) and `drop_redundant_sext`
  (`AIR_INTEGER_REDUNDANT_SEXT`) drop an inner zero- or sign-extension whose
  byte width does not exceed the outer extension.
- **Extension hoisting:** `hoist_zext_and`/`_or`/`_xor`
  (`AIR_INTEGER_ZEXT_AND_PAIR`, `..._OR_PAIR`, `..._XOR_PAIR`) and
  `hoist_sext_and`/`_or`/`_xor` (`AIR_INTEGER_SEXT_*_PAIR`) move one of two
  equal-width extensions out of a bitwise op. The `matching_extension_pair`
  proof admits only a common nonzero byte width of 1, 2 or 4 that fits in the
  matched word; the e-graph consumer in `src/sched.c` keeps the outer opcode
  and rebuilds one extension over the op on the sources.
- **Shift-of-shift combining:** `combine_shl_shl`
  (`AIR_INTEGER_COMBINE_SHL`), `combine_shr_shr`
  (`AIR_INTEGER_COMBINE_SHR`), and `combine_sar_sar`
  (`AIR_INTEGER_COMBINE_SAR`) combine consecutive shifts only when
  `first + second < width`.
- **Unsigned power-of-two strength reductions:** `udiv_pow2_shift`
  (`AIR_INTEGER_UDIV_POW2`) and `umod_pow2_mask` (`AIR_INTEGER_UMOD_POW2`)
  lower division and remainder by in-width powers of two greater than one.
- **Integer self-comparison folding:** `fold_self_compare`
  (`AIR_INTEGER_SELF_COMPARE`) folds reflexive pure integer comparisons
  (`==`, `<=`, `>=` to `1`; `!=`, `<`, `>` to `0`), excluding floating-point
  NaN comparisons.
- **Truncation composition across extension kinds:** `zext_of_sext_truncates`
  (`AIR_INTEGER_TRUNCATING_ZEXT_SEXT`) and `sext_of_zext_truncates`
  (`AIR_INTEGER_TRUNCATING_SEXT_ZEXT`) drop an inner extension when the outer
  one is no wider, since the outer observes only bytes the inner fixed.
- **Boolean extension:** `drop_boolean_extension` (`AIR_INTEGER_BOOLEAN_EXT`)
  removes a byte extension of a value already known to be 0 or 1.
- **Comparison folding across extensions:** `narrow_compare_extensions`
  (`AIR_INTEGER_ICMP_EXTENSION_PAIR`) compares the canonical sources of two
  same-kind, same-width extensions and normalizes signed order to unsigned
  when both sources are nonnegative. Its structural fragment is the first
  multi-output proof with a predicate result: it returns two value ids and
  the transformed `AirCc`, and it runs in the e-graph context (see below).

### Structural fragment outputs

A `STRUCTURAL_EXPR` fragment fills named outputs that its wrapper declares and
initializes to a no-match value. Outputs are plain C locals: value ids,
folded constants, small decisions, or an `AirCc` predicate. A predicate output
is a transformed condition code; the wrapper uses it only after the fragment's
decision output admits, and the fragment may map signed order to unsigned only
when it has proved both operands nonnegative. The `narrow_compare_extensions`
fragment returns `lhs_source`, `rhs_source`, `predicate` and `matched`.

Fragments declare their context. The original context is the AIR wrapper with
`const AirFunction *f` and the matched `AirValue` id `outer`. The comparison
fragment uses the e-graph context instead: `AeGraph *ae`, the matched e-node
ids `ca`/`cb`, and the instruction's `aux`. It reads the graph, never mutates
it, and leaves the rewrite (re-interning an `AIR_ICMP` on the returned sources
with the returned predicate) to the wrapper in `src/sched.c`.
- **Min/max pair algebra:** `minmax_pair_add`, `minmax_pair_and`,
  `minmax_pair_or`, `minmax_pair_xor`, `minmax_pair_mul`,
  `minmax_pair_eq` and `minmax_pair_ne`
  (`AIR_INTEGER_MINMAX_PAIR_*`) collapse `select(c,x,y) OP select(c,y,x)`
  to `x OP y` for a commutative `OP`. The two selects must share one
  already-evaluated condition and swap their arms exactly; no ordering fact
  about the condition is needed, so an ordinary min/max pair is the special
  case. The outer operation keeps its result type and every other user.
- **Abs/sign-bit zero compare:** `minmax_neg_zero_compare`
  (`AIR_INTEGER_SELECT_NEG_ZERO`) turns `select(c,x,-x) == 0` into
  `x == 0` (and the `!=` form into `x != 0`), for every selector `c`.
- **Truth-only and select/compare canonicalization:** seven guarded families.
  `negate_literal_compare` (`AIR_INTEGER_NEGATE_LITERAL_COMPARE`) moves an
  equality compare through unary negation, `not_zero_compare`
  (`AIR_INTEGER_NOT_ZERO_COMPARE`) turns a complement-against-zero compare into
  an all-ones compare, and `boolean_one_equality`
  (`AIR_INTEGER_BOOLEAN_ONE_EQUALITY`) drops `bool == 1`. The select pair
  `select_zero_one` (`AIR_INTEGER_SELECT_ZERO_ONE`) and `select_one_zero`
  (`AIR_INTEGER_SELECT_ONE_ZERO`) canonicalize `c ? 0 : 1` to `!c` and
  `c ? 1 : 0` to `c != 0`; `boolean_xor_one`
  (`AIR_INTEGER_BOOLEAN_XOR_ONE`) turns `bool ^ 1` into `!bool`; and
  `mask_one_nonzero_compare` (`AIR_INTEGER_MASK_ONE_NONZERO_COMPARE`) drops
  `(x & 1) != 0` to `x & 1`. Each proof is a pure scalar fact; the wrappers in
  `local_combine.h` keep every evaluated producer and require a dead slot
  before rewriting a constant.
- **Nested min/max absorption:** `minmax_absorb` (`AIR_INTEGER_MINMAX_ABSORB`)
  keeps the inner select for `min(min(x,y),z)` / `max(max(x,y),z)` when `z`
  is an inner input, and keeps `z` for the mixed `min(max(x,y),z)` /
  `max(min(x,y),z)` forms.
- **Literal clamp dominance:** `minmax_bound_dominance`
  (`AIR_INTEGER_MINMAX_BOUND_DOMINANCE`) keeps the dominating existing bound
  in `min(max(x,a),max(x,b))` and its three same-direction relatives, the
  case `air_local_fold_bounds` cannot see (both outer arms are selects).
- **Ordered pair comparison:** `minmax_ordered_compare`
  (`AIR_INTEGER_MINMAX_ORDER_COMPARE`) rewrites an ordered compare of a
  genuine min/max pair: `min<max` to `x!=y`, `min>=max` to `x==y`, and the
  non-strict forms to decided self-comparisons.
- **Sign pair sum:** `minmax_neg_sum` (`AIR_INTEGER_MINMAX_NEG_SUM`) folds
  `select(c,x,-x) + select(c,-x,x)` to zero.
- **Arithmetic reassociation/cancellation/factoring:** `add_self_shift`,
  `cancel_sub_self_add`, `cancel_sub_self_sub`, `add_neg_to_sub`,
  `sub_neg_to_add`, `factor_mul_add`, `factor_mul_sub`, `mul_plus_self`,
  `multiply_double_negation` and `factor_shifted_difference`
  lower to one `AIR_INTEGER_ARITH_FOLD` section included inside the
  scheduler's e-graph simplifier. Each rule proves one operand identity on the
  matched value graph and returns exactly one replacement built through the
  same simplifier. The include site supplies the matched operands and rewrite
  context; a rule never copies a source token into C, removes an operand's
  producer, or moves an effectful value. `add_neg_to_sub` deliberately
  canonicalizes `(-x) + y` to `y - x`; the other rules leave unrelated users
  and literals in place.
- **Logical inversion of truth values:** `cancel_logical_inverse_and`,
  `fill_logical_inverse_or` and `fill_logical_inverse_xor` share the
  `truth_valued` and `logical_inverse_pair` proofs
  (`AIR_INTEGER_TRUTH_VALUED`, `AIR_INTEGER_LOGICAL_INVERSE_PAIR`). For a word
  proved 0/1, its logical inverse may be `x == 0`, `x != 1`, `x ^ 1` or
  `!x` (`AIR_ZERO`); the AND of a truth and its inverse folds to zero, the OR
  and XOR to one. Bitwise `~x` is not a logical inverse in a W-bit carrier
  (AIR booleans are 0/1 words), so it stays with the complement trio that
  folds it to all-ones. The pair is recognized in either operand order.
- **General 0/1 value class:** `zero_one_compare_equal`, `zero_one_compare_not`
  and `zero_one_multiply` consume the `zero_one_valued` proof
  (`AIR_INTEGER_ZERO_ONE_VALUED`) together with `zero_one_is_one` /
  `zero_one_is_not_one` (`AIR_INTEGER_ZERO_ONE_IS_ONE`,
  `AIR_INTEGER_ZERO_ONE_IS_NOT_ONE`). A 0/1 value compared EQ with one or NE
  with zero is the value; EQ with zero or NE with one is its negation; the
  product of two 0/1 values is their AND. The class is wider than
  `truth_value` and keeps a separate proof and kind. Further consumers
  canonicalize `select z, 1, 0` to `z`
  (`AIR_INTEGER_SELECT_ZERO_ONE_CLASS`), decide `z + 1` comparisons against
  1 and 2 (`AIR_INTEGER_ADD_ONE_COMPARE_KEEP`,
  `AIR_INTEGER_ADD_ONE_COMPARE_NEGATE`), and turn
  `z1 + z2 - z1*z2` into `z1 | z2`. The truth-only forms `z ^ 1 → !z`,
  `1 - z → !z` and `z | 1 → 1` reuse the same class
  (`AIR_INTEGER_BOOLEAN_XOR_ONE`, `AIR_INTEGER_ONE_MINUS_ZERO_ONE`,
  `AIR_INTEGER_ZERO_ONE_OR_ONE`); `0 - z` is deliberately not `!z`.

## Checked CFG recipes
The CFG source uses AIR's existing closed schema. For example:

```
rule forward_empty_jump
  match cfg| jump(src:block, via:block)
  require follow_empty(via, dest:block)
  rewrite cfg| jump_or_next(src, dest)
end
```

A `block` capture is an existing AIR block ID. The match introduces typed
captures; a sealed fact can introduce a derived block. References never
redeclare a type. No embedded C or open grammar is allowed.

Write `require predicate(inputs) as name` for one proof result, or
`require predicate(inputs) as (first, second)` for multiple results.
The sealed signature supplies each result's type in order. The older trailing
`name:type` arguments generate identical C; do not mix the two spellings in one
call. A zero-output proof has no binding clause. Results must have distinct
names and cannot shadow any input or earlier capture.

For example, the selected divisors proof can be written as
`require selected_power_shifts(width, yes, no) as (yes_count, no_count)`.
The names represent exponent results in the same order as the input divisors;
they are not free expressions or two fresh calls.

The XOR-literal recipe requires two ordered proofs:

```
require xor_compare_eligible(width, comparison) as domain
require compact_xor_compare(domain, key, literal) as adjusted
```

The first proof checks the supported widths and equality predicates and
produces the mask used by the second proof. The second proof checks the
masked literals and their compact XOR result. Only its proven result can
reach the edit. The generated helper returns immediately if either proof
fails. All other current recipes require exactly one proof; extra or
reordered clauses are rejected, not ignored. A new ordered recipe must
define how each proof uses the earlier captures and how its result reaches
an edit before the generator will accept it.

- The CFG adapter resolves and commits an already-selected direct jump.
  It uses the pass's immutable empty-block cache, the existing **16-hop**
  bound, and the same jump-to-physical-next canonicalization. The generator
  proves that the edited block is the matched jump's source and that the
  replacement target is the fact's result. The host can refine that target
  between resolution and commit only through its original pure-value
  proof; that proof still runs in the same pass arm and is not expressed
  in this DSL. Neither source order nor source scopes establish a loop. The
  adapter cannot turn a conditional/indirect jump into a different kind,
  change its other edge, delete a block, rewrite label addresses, copy
  metadata, or touch liveness. Value-specific and conditional cases
  remain in the original pass with their original phase order.

The CMake and Bazel builds generate to their build trees from
`optimizer.airrule` and the generator. Standalone AIR and the default native Aiwnios CMake
build share the adapter module, even with no AIRcc co-build. A co-build
runs one generation action. Bazel `//:headers` exports the generated
include path and selection define to consumers, including the HolyC backend.

The same generated C also has a checked-in placement,
`include/air/bootstrap`, for consumers that cannot run the generator. There is
still one rule source and one generator; the snapshot is a regenerated copy of
that output, never hand-written rule text. Installed/raw-header users and
Python-less CMake bootstraps consume it automatically, and there is no runtime
Python requirement. The C bootstrap can be forced onto it even on a host with
Python:

```sh
# CMake: AIR library and the HolyC C bootstrap both consume the snapshot
cmake -S . -B build-bootstrap -DAIR_REWRITE_BOOTSTRAP_RULES=ON
# Bazel equivalent (see .bazelrc)
bazel build --config=air-bootstrap-rules //:aiwnios //:hcrt
```

In that configuration `AIR_USE_GENERATED_REWRITE_RULES` is not defined, so
every include site in `sched.c`, `local_combine.h` and the CFG/C23 adapters
selects `air/bootstrap/*` instead of `<air/rules/*>`. The default native build
keeps using the build-tree output when Python is available.

The snapshot embedding is executed, not only diffed. The `*_bootstrap`
variants of the integer RHS, integer identity, local-combine, target-selection,
CFG-adapter (including the opt-in loop bypass, loop test, edge split and PHI
merge paths) and rule differential tests run the same oracles with
`AIR_FORCE_BOOTSTRAP_RULES=1`, which clears the selection define in that
translation unit. `air_rule_embedding_differential` then runs the deterministic
differential harness through both embeddings and requires identical output.
The harness reports e-graph rewrites (an AIR library entry point) separately
from local-combine rewrites (inline in the harness translation unit), digests
every generated target decision over a fixed boundary corpus, the register
packet fields and the frame-reload draft decisions, and replays the opt-in CFG
adapters. The gate requires a positive count in every one of those sections,
so the snapshot itself is proven live rather than just present. Bazel carries
the same target selector and CFG adapter tests as CMake, each in both
embeddings. The C bootstrap itself is verified by building `aiwnios` from the
snapshot and running `aiwnios -db`: the fresh HCRT bootstrap reports `Errs:0`
and produces byte-identical `HCRT2.BIN` and `HCRT2.DBG.Z` to the
generated-rules build.

Update those snapshots after editing the rules, then run the drift/negative test:

```sh
cd compiler
python3 tools/gen_optimizer_rules.py src/rules/optimizer.airrule include/air/bootstrap \
  --x64-div-packets src/rules/drafts/x64-registers.airrule src/rules/drafts/x64-register-cohort.airrule \
  --frame-reload-draft src/rules/drafts/private-frame-load-reuse.airrule
python3 tools/gen_optimizer_rules.py src/rules/optimizer.airrule include/air/bootstrap --check \
  --x64-div-packets src/rules/drafts/x64-registers.airrule src/rules/drafts/x64-register-cohort.airrule \
  --frame-reload-draft src/rules/drafts/private-frame-load-reuse.airrule
```

CTest `air_rewrite_bootstrap_current` runs the `--check` form, so a stale
snapshot fails the test suite immediately instead of a later consumer build.
The remaining gap is inherent to generator-less builds: the snapshot is
committed generated text, so it must be regenerated (never edited) and its
drift is caught by that test rather than by construction.

The generator rejects type/capture errors, unproven edits, duplicate
cases, unsupported constructs, and mixed-category replacements before
writing any output. The tests compare the build artifacts and fallback
byte-for-byte, check deterministic output in two directories, and run
the consumers. Any future predicates or edits must have explicit C
contracts, including what happens to CFG, dominance and liveness facts.
The bounded loop-PHI rule is an explicit exception: it may edit a proved
existing header branch when the separate loop experiment is enabled. No rule
does arbitrary graph matching or silently rewrites frontend memory or scope. A separate
opt-in named-edge probe checks one transparent
jump. Its edit consumes the exact taken predecessor and direct natural
backedge proven from one unchanged CFG, without modifying the default pass
or treating a structural edge as a value/alias proof.

The opt-in C23 private byte-loop copy rule is a separate
source-native consumer. It requires disjoint private objects, an exact bounded
byte loop, and no induction-state live-out; no default path admits copy loops.
The [AIR counted-loop memory idioms](air-loop-idioms.md) are the AIR-level
counterpart: `lower_memory_loop` matches one canonical natural loop and the C
proof owns the trip count, exact addresses, direction and liveness before
lowering to `memcpy_small`/`memset_small`.

## Inspecting checked rules

The build-time generator can print the checked source-level rule catalog
without writing any files. Omit the output directory and use `--inspect`
for all rules, or append one rule name:

```sh
cd compiler
python3 tools/gen_optimizer_rules.py src/rules/optimizer.airrule --inspect
python3 tools/gen_optimizer_rules.py src/rules/optimizer.airrule --inspect adjust_xor_literal_equality
```

The versioned JSON lists rules in source order, with source line numbers,
typed match outputs, ordered proof inputs/outputs, and rewrite inputs.
A reference's `from_proof: null` means the match bound it; a number is the
one-based step in that rule's `require` array. The XOR example shows that
the mask domain comes from step 1 and the literal used by the final edit
comes from step 2. `divide_by_selected_powers` shows two checked results
from the same step. Legacy inline proof outputs and `as` bindings have the
same representation.

Inspection performs the full generation validation first, even when only
one rule is requested. Invalid unselected rules still fail: the command
never presents an invalid portion of the catalog as usable. This is the
DSL contract, not an execution trace, a list of hardcoded C checks, or an
optimizer-wide precedence claim. It does not change compiled adapters,
measure why a particular input did not match, instrument the compiler,
or add a Python dependency to bootstrap consumers.

## Authoring workflow

1. Run `python3 tools/gen_optimizer_rules.py src/rules/optimizer.airrule --proofs`
   to see the registered contracts: category, ordered input types, and ordered
   output types. Registration is not blanket permission to combine the proof
   with any constructor or edit.
2. Keep the match, checked facts and replacement in the same category.
   Bind proof outputs once, then refer to them by name without redeclaring
   their types. A new combination still needs an explicit sealed recipe,
   including which values it can replace and what it must preserve.
3. Run `python3 tools/gen_optimizer_rules.py src/rules/optimizer.airrule --validate`
   before touching generated files. It checks the full catalog, reports the
   first error with a source line, and writes nothing. Use `--inspect RULE`
   to review which proof supplies each edit operand.
4. Regenerate and check the bootstrap snapshots. Add a positive execution
   test and rejection controls for changed types, live values, effects, and
   stale proofs as applicable. Show emitted output separately from matcher
   cost; a shorter instruction sequence alone does not measure compile time.

## Register packets and native quotient roles

`src/rules/drafts/x64-registers.airrule` describes one existing machine
expansion: native x64 unsigned 64-bit divide. Run the same generator with
`--validate` or `--inspect x64_unsigned_word_divide` on that file. A register
draft has a version header and a separate, read-only catalog. Neither
draft is itself an optimizer input. The build accepts both as validation
inputs for the native quotient constants described below.

The named `gpr64` slots are instruction-expansion operands at the
`native_allocation` boundary. The dividend is fixed to RAX, the quotient
is tied to that same physical alias, and the divisor excludes RAX and RDX.
The high scratch slot writes RDX during setup, before DIV consumes its
divisor, so this is an early clobber of the expansion, not a new annotation
on DIV. The validator permits only this complete sealed contract.

The packet describes the machine operands *after* the relevant preparatory
copies, not the allocator's original SSA homes or a function calling
convention. An incoming RDX value live across DIV may still need a save,
and a quotient may be copied from RAX to another allocated register.
The tied slots do not mean equal SSA values; the source dividend and
divisor may be the same SSA value as long as it reaches the required
machine operands. Flag liveness, spill repair, trapping behavior, other
divide forms, and general allocation reasoning are outside its scope.

### Legacy CL shift and signed quotient

`src/rules/drafts/x64-register-cohort.airrule` uses that same inspection
mode for two more native word expansions. Constant-count shifts, BMI2
`SHLX`, right shifts, signed remainder, and inline asm are not described
by this cohort.

- **Legacy variable `AIR_SHL`:** the setup uses the full RCX alias, but the
  `REX.W D3 /4` register form reads only CL. The data and result share the
  destructive work register, which excludes RCX during the shift. Setup
  first protects any unread count that overlaps that work register. The
  final allocated result may still be copied to RCX afterward; an
  unrelated live RCX value can be saved and restored by the allocator.
- **Signed `AIR_SDIV` quotient:** the low dividend and quotient share RAX
  at their respective phases. The prepared divisor excludes RAX and RDX.
  The existing emitter copies it away from either alias before setting up
  the dividend; `CQO` reads RAX and writes the full RDX high half before
  `IDIV` consumes the divisor. `IDIV` writes RAX and RDX, but only RAX is
  the requested quotient. This is not the unsigned packet's zero-high
  setup, and it does not describe the signed remainder result.

These are typed instruction-expansion obligations, not constraints on
the original SSA operands or global register reservations. The inspector
reports the CL slice, setup writes and exact forms. Neither packet models
EFLAGS, changes clobbers/traps, rewrites an operand, or introduces a
runtime rules engine. The SHL packet remains inspect-only.

For the existing x64 unsigned and signed quotient paths, CMake and Bazel
validate both register packet inputs and generate `rewrite_x64_div_roles.h`.
The header supplies compile-time dividend, scratch and quotient registers
to the existing staging and result extraction. It also supplies the fixed
RAX/RDX mask consumed by the leaf variable-home reservation and the
per-block linear scan, replacing the former hardcoded pair in
`x64_layout.h`. The sealed packet, not a separate C table, therefore drives
a real allocator decision; emitted code stays byte-identical because the
checked pair is still RAX/RDX. The compiler does not consult the DSL or a
descriptor at runtime. The generator rejects missing or duplicate quotient
packets and verifies the tied, excluded RAX/RDX roles before producing any
file. The remainder and high-multiply paths, save/restore, and actual
DIV/IDIV instruction emitters retain their existing policies.

Generate or check the additional bootstrap snapshot with:

```sh
cd compiler
python3 tools/gen_optimizer_rules.py src/rules/optimizer.airrule include/air/bootstrap \
  --x64-div-packets src/rules/drafts/x64-registers.airrule src/rules/drafts/x64-register-cohort.airrule
```

Add `--check` to validate all six generated files without writing. Raw-header
and Python-free builds use the matching snapshot.

## Memory effect draft (inspection only)

`src/rules/drafts/private-frame-overwrite.airrule` uses the ordinary
match/require/rewrite form to describe one future store elision. The match
names two *true* scalar `AIR_STORE` records in one AIR block, not virtual
slots (`AIR_VSET`) or frontend source-level assignments. Inspect the
draft with `--inspect elide_private_frame_overwrite` or use `--validate`;
these only type-check the declarations and certificate dependencies. They
do not inspect AIR memory or run these proofs.

The first sealed obligation would prove that the two stores write exactly
the same, fully allocated, aligned eight-byte private frame interval
through direct frame addresses. It must reject any potential escape of
the frame, including through derived pointers. Equal numeric offsets do
not suffice. The second would prove strict execution order, complete
overwrite before observation, no alternate entry, and no use of the first
store result. A partial overlap, unknown read or alias, volatile/atomic
or opaque/ordered operation, call, asm, or possible intervening trap
would fail closed.

The sole permitted edit consumes the exact certificate for the *earlier*
store and changes only its opcode to `AIR_NOP`. It cannot remove either
address or RHS producer or suppress an effect or trap from them. That is
not permission to accept a call or other opaque producer. The certificate
is tied to the exact function and pair; a future consumer must reject
stale or foreign evidence and recheck before editing.

The existing shared frame-slot SSA/liveness path is a reference for the
ownership and unused-store obligations; the scalar collector alone does
not prove the whole pattern or rule out every intervening effect. The
draft neither calls this path nor extends ordinary x64 SSA, and it has
no runtime fallback or generated output. Fewer AIR stores do not imply
fewer physical stores. On the audited base, an existing-frame probe with
two full 8-byte writes to one promoted private slot and a call between
them kept the slot in a callee-saved GPR (`registered_frame_slots == 1`,
61 bytes of native code). Changing only the earlier store to `AIR_NOP`,
the edit shape the rule would apply, dropped promotion to zero and grew
the code to 68 bytes, adding an explicit frame store before the call and
a reload after it. A second probe satisfies the draft certificate - two
full 8-byte stores to one private slot, no observation of the slot
between them, the earlier store completely overwritten - and still lost
promotion (1 to 0) after the same edit, turning the remaining store and
load into memory traffic even though the removed store was provably
dead. Promotion is a whole-function property: `x64_frame_weights` ranks
slots by access count and a must-def fixed point, so deleting any store
can drop a slot below the profitability threshold or remove a
definition that its loads relied on. The IR dead-store proof therefore
does not preserve the variable-level promotion fact. Enabling this rule
needs a promotion-aware check or a post-edit proof that cannot regress
spills; neither exists, so it stays inspection-only. Any later rollout
also needs matched native spill/store/load checks and held-out
comparisons in addition to the IR proof.

### Repeat a private load without speculating it

`src/rules/drafts/private-frame-load-reuse.airrule` uses the same
`memory_rules 1` draft mode to describe an existing load-to-load reuse
case from `frame_reload.h`. Inspect with `--inspect reuse_private_frame_load32`.
Two ordinary `AIR_LOAD` records in one block must use the same direct,
nonescaping, fully contained negative frame interval: four aligned bytes,
exact mode 4, zero-extended into `AIR_U64`. A virtual read, other width
or result type, sign extension, incoming argument home, or potentially
escaping address does not match this draft.

Availability is a separate certificate for the exact ordered pair. The
first load must already have executed and still be the known cache entry
within 16 AIR records in this block. This draft is narrower than the
existing reload helper: require an acyclic function under target admission,
no intervening possibly-aliasing or opaque effects, and at most one plain
in-bounds direct frame store whose range is proved disjoint. A volatile
or atomic access, call, asm, trap, unknown address/mode, or overlapping
store blocks the proof. A store-to-load forwarding value is not a valid
substitute for the earlier load.

The existing cache already reuses an available, evaluated LOAD as
`AIR_COPY` and refreshes the use information. Its exact cached-LOAD
path now consumes two build-time `rewrite_frame_reload.h` predicates:
after the host has matched frame offset, width and result type, the
generated availability condition checks full access mode equality and an
inclusive distance of 16 AIR records, while the generated ownership proof
requires a 4-byte pair to be the draft's aligned, fully contained,
non-escaping zero-extending `AIR_U64` loads. A sign-extending 4-byte pair,
an unaligned or incoming-home slot, a potentially escaping frame address,
a volatile access, a potentially aliasing operation, and an intervening
same-slot write keep both loads; the 8-byte and other exact-width shapes
retain the incumbent match. The 4-byte U64 example is a verified consumer
of both primitives. Availability and cache population/invalidation stay
under their existing rules. No address producer is removed and no access
moves or becomes speculative.

To regenerate the reload snapshot as well, add
`--frame-reload-draft src/rules/drafts/private-frame-load-reuse.airrule`
to the snapshot command above. With both explicit draft options
`--check` compares all seven generated files. Python-free builds use
the same checked predicate.

`MEMORY_PROOFS` also defines `observable_effect_ordered` for load-reuse
recipes that insert an explicit effect-ordering certificate between
`private_frame_zext32_loads` and `same_block_reload_available`.
`bind_memory_pair` accepts this variable-length proof chain while keeping
both the legacy two-proof form and the three-proof form strictly checked.
In `rewrite_frame_reload.h`, the generator emits
`air_rule_frame_effect_preserves_entry`, which `frame_reload.h` calls on
volatile accesses, frame stores, and side-effecting barriers: non-aliased
private non-escaping negative frame slots survive unrelated volatile
accesses, while overlapping stores/volatiles, unknown memory modes, calls,
inline asm, and fences still invalidate the cache entry. The volatile
access itself is never cached or forwarded across.

### Forward a stored private-frame value

`forward_private_frame_store` in the same draft describes the store-to-load
counterpart. One ordinary `AIR_STORE` and one later `AIR_LOAD` in the block
must address the same aligned private frame slot with the same exact width
and type; the load must not extend or truncate the stored value. The
generated `air_rule_frame_private_store_load(f, earlier, later, &offset)`
in `rewrite_frame_reload.h` also requires that nothing between them can
write the slot: an intervening store must be a disjoint plain frame store,
and volatile/atomic accesses, unknown addresses or modes, calls, inline
asm and traps fail closed. Reads do not change the slot and are allowed.
A frame address that escapes before the load fails closed; an escape after
it cannot affect the forwarded value.

The consumer is the existing store-to-load forwarding entry in
`frame_reload.h`: the wildcard entry keeps the stored SSA value, and the
later load now re-proves the exact pair before it becomes `AIR_COPY`.
`test_air_local.c` pins the exact pair, a disjoint intervening store, and
the controls that must not admit: an intervening same-slot write (the
later store still wins), a possible alias, a volatile access, an escaping
address, a width mismatch and a type mismatch.

### Why store elision stays off

`elide_private_frame_overwrite` still has no production consumer, and the
exact invariant it needs is: after the edit the allocator's promotion
decision for the addressed slot must be unchanged. Promotion is decided
later by `x64_frame_weights` from per-slot access weights, a `n_ops >= 3`
rule in loop-free functions, a must-def fixed point over writes and reads,
and a competition for callee-saved registers. Eliding a store decrements
the slot's weight and access count and can remove a definition its loads
relied on, so no pre-edit proof can establish the invariant in general.

A sufficient "provably untaken" condition is that the slot can never be a
candidate: it has no direct frame `LOAD` anywhere in the function
(promotion needs a read), lies outside the first 512 bytes window or is
unaligned, is marked blocked by a non-candidate access, or the function
fails the promotion admission test. The no-`LOAD` and blocked cases are
local; the general case needs a post-layout recheck or an allocator hook
that can compare the before/after promotion masks.

## Native C23 terminal returns

```
rule return_terminal_truth
  match cfg| terminal_branch(source:block, taken:block, otherwise:block, truth:value)
  require boolean_return_arms(source, taken, otherwise, truth, result:checked_return)
  rewrite cfg| return_truth(source, result)
end
```

The C23 branch must use a signed-int comparison result, optionally
normalized through a trailing `_Bool` cast. Each arm must have an exact
signed-int literal return. The direct rule checks the ordered pair
`(1, 0)` and returns the original comparison value. The separately
checked `return_terminal_falsehood` rule accepts `(0, 1)` and returns
whether that same comparison result is zero. It never flips or runs
the original comparison twice: in particular, `!(x < y)` is not
`x >= y` when either input is NaN. If the inverse edit cannot reserve
both new values up front, it leaves the original terminator untouched.
The operands, loads, calls, and stores remain where they were.
Ordinary reachability cleanup runs once after a successful edit; it
retains a terminal arm still reached from another predecessor.

A successful shape match scans once for inline assembly, label-address
control, and returns-twice calls before editing. These rules decline
raw integer truthiness, nonliteral or effectful arms, nonmatching result
types and alternate ABI/control paths. They run only for optimized native
source C23 on this branch, not in debug, kernel, LLVM, LTO, or HolyC.
There is no runtime parser or staging flag.

## Repeated tests at a forward join

```
rule repeated_test_join
  match cfg| repeated_test(head:block, condition:value)
  require all_incoming_test(head, condition) as proof
  rewrite cfg| resolve_test(head, proof)
end
```

The two or more incoming edges must individually imply the same result
for the destination test of an addressless integer virtual slot. They
may carry different runtime values, and the proof distinguishes the
taken edge from the physical fallthrough. A fact can cross up to eight
unconditional JMP/NEXT blocks, each with a single reachable predecessor
and no slot writes or effects (at most 32 pure values per block). The
checked edit recomputes the reachable predecessor set and the routes
before changing only the join's terminator. No test whose predicate reads
memory is admitted. Independent loads and stores in the existing join
body remain in their original positions, including volatile accesses.

The native x86-64, RV64, and AArch64 AIR compiler entry points try the
rule after ordinary optimization and before scheduling, for at most 64
blocks and 1,024 values. They try at most one forwarded candidate, without
removing the existing literal-join fallback. Backedges, ambiguous arm
identities, unknown control, and debug or profile annotations decline.


## Native x86-64 live-slot bridge

```
rule bridge_slot_branch
  match cfg| bridge_branch(source:block, arm:branch_arm, via:block, later:block)
  require single_entry_bridge(source, arm, via, later) as proof
  rewrite cfg| resolve_bridge(later, proof)
end
```

The checked bridge rule names one exact
physical arm and resolves only the later conditional across one live
slot-writing JMP/NEXT bridge. The native driver shares its one-attempt
budget with the repeated-join rule. The checked proof and revalidation
remain in C; generated code cannot search for a different edge or infer a
memory value.

## Observing incoming virtual-slot operands

```
rule match_phi_operands
  match cfg| phi_slot_read(head:block, read:value)
  require incoming_edge_operands(head, read) as operands
  rewrite cfg| report_incoming(head, read, operands)
end
```

This generated matcher reports provenance and makes no edit. An AIR join
reads an addressless virtual slot, not a raw SSA PHI that can address a
value ID in another block. Each returned row identifies an exact reachable
predecessor and physical edge kind plus the defining block, `VSET` and
value IDs, and exact type. Rows may carry different nonliteral expressions.
If the write is not in the predecessor itself, only a fully checked,
single-predecessor chain may be followed back to its last write. Ambiguous
incoming definitions, duplicate arms, unmodeled control and memory effects,
redefinition before the join read, and type mismatches decline the match.

The result contains numeric identities, not borrowed pointers to IR
objects. It covers two or more incoming edges, within the existing
64-block/1024-value and virtual-slot caps, and the same signed/unsigned
word and Boolean types used by the existing transfer proof. Source
subword integer objects already use canonical sign- or zero-extended
words through the normal C23/HolyC lowering. The source CIR two-arm
descriptor remains unchanged. Discard expression analyses after mutation;
the structural recheck compares every current provenance row and cannot
revalidate semantic analyses of a modified expression.

## Literal branch on incoming operands

```
rule phi_literal_branch
  match cfg| phi_literal_branch(head:block, read:value, bound:value, predicate:value)
  require incoming_edge_operands(head, read) as operands
  require all_phi_outcomes(operands, bound, predicate) as proof
  rewrite cfg| resolve_phi_branch(head, proof)
end
```

The native x86-64, RV64, and AArch64 AIR entry points consider this rule after
the repeated-test and bridge candidates, with the same one-attempt
budget. It matches word EQ/NE of
one slot read and a same-type literal. Every edge must prove the same
truth value. A producer can be a literal or a direct argument OR a
literal whose forced bits contradict equality. The latter rule cannot
prove equality, and does not apply to a value derived from a volatile
load. Independent supported volatile accesses remain in order. The
commit recomputes all incoming operands and their outcomes, and
changes only the join terminator and its liveness. No producer value is
moved, replaced, or newly exposed across a block boundary.

The observational matcher also accepts a bounded natural loop header.
It reports the dedicated preheader, the loop members, and whether each
physical incoming edge is a dominance-proven backedge. The preheader
and every latch must define the slot locally. A latch can compute a
new value using its current slot read; the report names that actual
block-local definition, not an invented cross-iteration SSA operand.
The proof rejects multiple entries, ambiguous arms, inherited loop
inputs, and loops without an exact dominating preheader. The editing
PHI-branch adapter separately accepts a function with one natural loop,
only at its header. This proof is part of the ordinary optimizer, independent of the build configuration.
There is no longer a CMake or macro opt-out.
Read-only loop matching and acyclic edits remain available. The entry and every local latch operand must
independently imply the same comparison outcome using the ordinary
literal/forced-bit rules. It does not derive invariants from a recurrence.
The surviving edge must stay in the loop and the removed edge must
be an exit, and the slot cannot be read outside the loop. Revalidation
rechecks the complete edge set and all producer facts before removing
the conditional; unrelated volatile operations stay in place.

A separate [loop-header test fold](cfg-loop-test.md) covers the case where
every incoming edge proves the same outcome through its own local branch
test or materialized value, even when the edges arrive through short
trampoline chains. It walks each exact predecessor path (at most 16 blocks),
never by array position, and refuses a stale test or a disagreeing edge.
The loop-test rule is always compiled; the slot dispatcher
tries the PHI literal rule first and this rule only after it declines. It
admits validated ordinary/volatile memory and preserves live-out values.

A separate [edge split](cfg-edge-split.md) rule appends one empty bridge on an
explicit arm into a join and revalidates the whole topology before and after
the edit; it has no default caller.

Named PHI operand rules bind exact predecessor rows as typed captures:

```
rule match_named_phi_pair
  match cfg| phi_named_pair(head:block, read:value, first:block, second:block)
  require incoming_edge_operands(head, read) as operands
  require named_phi_operands(operands, first, second) as (first_value, second_value)
  rewrite cfg| report_named_pair(head, read, first_value, second_value)
end
```

The names must be the complete predecessor set, in the caller's order, so a
reversed order, an extra path or a repeated name is refused instead of
silently reading an array prefix. The triple form covers joins with three
predecessors. Both are observational and edit nothing.

RV64 and AArch64 use the same checked dispatcher through the native
AIR compile entry point. The separately scheduled HolyC runtime is not
enabled by this change.

## Per-rule matcher counters

The generator emits `rewrite_stats.h` beside the other adapters. Every
generated matcher records one counter per rule name through
`air_rule_hit`. Ordinary builds define nothing: the macro expands to a
no-op, so the release compiler contains no counter storage. Configure a
diagnostic build with `-DAIR_RULES_STATS=1` (or define the macro in a
single test translation unit) to compile the counters in. Generated
matchers are inline in headers, so each including translation unit owns
one counter array; `air_rule_hit_count` reads it in that unit.

A hit is one entry into the rule's guarded matcher after the surrounding
host dispatch. A recipe with a further literal or width check can still
decline the rewrite after counting. The counters measure which rules are
reached, not how many edits were committed. The `air_integer_rhs_rules`
test is compiled with the macro enabled and checks real increments; all
other tests and release targets leave it off.

Cost was measured by compiling Lua 5.4.7 and the SQLite 3.50.4
amalgamation with three AIRcc builds pinned to one CPU, interleaving
five runs and keeping the best: the pre-change compiler, this tree with
counters off, and this tree with `AIR_RULES_STATS=1`. With counters
off, compile time matched the pre-change compiler (SQLite 1.68 s vs
1.82 s best-of-5 with equal 1.84 s medians, Lua 1.63 s vs 1.63 s; the
SQLite delta is machine noise on a shared host). With counters on, Lua
took 1.67 s (+2.5% over off) and SQLite 1.67 s (within noise). The
emitted object files are identical with counters on and off, so the
instrumentation only costs compile time in the diagnostic build.
