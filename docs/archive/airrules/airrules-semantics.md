> Historical snapshot of AIRRules at cfa05f3f. The links, commands and generation steps below describe that revision. See the [current C optimizer index](../../optimizer-rules.md).

# AIRRules: one semantic catalog

AIRRules describes what a rewrite means, what proves it legal, and where
it may run. GCC, Cranelift and V8 are references for discovering identities
and legality constraints, not three inputs to the build. Do not copy their
rules or import their parsers. Fold equivalent typed facts into one ID even
if the references match different operand orders. Keep different observable
contracts, such as a word result and a truth-only use, in separate entries.

See the [AIRRules catalog](airrules-catalog.md) for the current inventory,
the sealed proof catalog, the consolidated cannot-express list and the rule
authoring walkthrough.

## Reference coverage

| Reference | What maps to AIR | What must not transfer by implication |
|---|---|---|
| GCC 16.2.0 [match.pd](https://github.com/gcc-mirror/gcc/blob/78d4ac73dd391005b895a6148cd9831e28e1208b/gcc/match.pd), [genmatch](https://github.com/gcc-mirror/gcc/blob/78d4ac73dd391005b895a6148cd9831e28e1208b/gcc/genmatch.cc#L2605), [GIMPLE fold](https://github.com/gcc-mirror/gcc/blob/78d4ac73dd391005b895a6148cd9831e28e1208b/gcc/gimple-fold.cc#L6686), [Ranger](https://github.com/gcc-mirror/gcc/blob/78d4ac73dd391005b895a6148cd9831e28e1208b/gcc/tree-vrp.cc#L1083), [alias/SCCVN](https://github.com/gcc-mirror/gcc/blob/78d4ac73dd391005b895a6148cd9831e28e1208b/gcc/tree-ssa-sccvn.cc#L4150) | Arithmetic, comparisons, integer casts, mask motion and known bits. Share structural tests but define AIR overlap precedence explicitly. Valueized/ranged facts belong to a checked provider. | Source-language undefined, trapping and instrumented overflow are distinct from wraparound AIR arithmetic. Dropped GENERIC evaluation is distinct from a dropped GIMPLE SSA use. Alias, provenance, caller effects, FP modes and GCC target costs need separate proof or policy. |
| Cranelift [arithmetic](https://github.com/bytecodealliance/wasmtime/blob/150776ea0b44aca413f97aa259968c9c7da83649/cranelift/codegen/src/opts/arithmetic.isle), [extensions](https://github.com/bytecodealliance/wasmtime/blob/150776ea0b44aca413f97aa259968c9c7da83649/cranelift/codegen/src/opts/extends.isle), [constants/FP](https://github.com/bytecodealliance/wasmtime/blob/150776ea0b44aca413f97aa259968c9c7da83649/cranelift/codegen/src/opts/cprop.isle), [vector](https://github.com/bytecodealliance/wasmtime/blob/150776ea0b44aca413f97aa259968c9c7da83649/cranelift/codegen/src/opts/vector.isle), [e-graph](https://github.com/bytecodealliance/wasmtime/blob/150776ea0b44aca413f97aa259968c9c7da83649/cranelift/codegen/src/egraph/mod.rs#L89), [skeleton](https://github.com/bytecodealliance/wasmtime/blob/150776ea0b44aca413f97aa259968c9c7da83649/cranelift/codegen/src/opts/skeleton.isle) | Type-directed scalar widths and conversions; prefer bounded directional rewrites/check dominance during extraction. Cranelift distinguishes pure replacement from an action on effectful skeleton instructions; changes to terminators require fresh CFG analysis. | An equivalent value does not expose all its old operands at a new use. Eliminating a trapping/effectful instruction is not ordinary value replacement. Const FP must respect NaN behavior, vectors need exact lane/mask semantics, and Wasm-specific traps or Spectre lowering are not generic identities. |
| V8 [TurboFan reducer](https://github.com/v8/v8/blob/880cdcf60abbfb6ca6a48b240750b9e997d1152b/src/compiler/machine-operator-reducer.cc#L2298), [Turboshaft machine](https://github.com/v8/v8/blob/880cdcf60abbfb6ca6a48b240750b9e997d1152b/src/compiler/turboshaft/machine-optimization-reducer.h#L136), [branch facts](https://github.com/v8/v8/blob/880cdcf60abbfb6ca6a48b240750b9e997d1152b/src/compiler/turboshaft/branch-elimination-reducer.h#L181), [copying/PHIs](https://github.com/v8/v8/blob/880cdcf60abbfb6ca6a48b240750b9e997d1152b/src/compiler/turboshaft/copying-phase.h#L364), [epochs](https://github.com/v8/v8/blob/880cdcf60abbfb6ca6a48b240750b9e997d1152b/src/compiler/turboshaft/value-numbering-reducer.h#L183), [late load elimination](https://github.com/v8/v8/blob/880cdcf60abbfb6ca6a48b240750b9e997d1152b/src/compiler/turboshaft/late-load-elimination-reducer.h) | Same-source mask checks require agreement on overlap and the same effective width. Width-cover OR is a pure scalar identity. Scope branch facts to the exact incoming edge; PHIs map by predecessor origin, not incidental order. Effects and alias/escape changes invalidate memory facts. | A known predecessor is not proof of alias freedom, and a quiet join is not proof of a quiet backedge. Do not transplant tagged-object representations, GC/deopt states, unchecked shift conventions, JS coercions, or memory epoch rules without an AIR contract. |

Coverage is an inventory, not an import claim. At the GCC pin there are
12,293 physical lines in match.pd and 884 line-anchored simplify sites,
121 match sites and 381 for declarations. These are source sites before
operator/template expansion, not semantic rule counts. Cranelift source
sites should be inventoried by typed ISLE family and skeleton action;
TurboFan and Turboshaft are inventoried by reducer family, then
deduplicated across both. The compiler does not need these upstream files.

## Ledger and current state

One row per semantic family: stable ID; source pins and reference ranges;
typed input/output domains (operand width, result width, lanes); semantic
mode (overflow, shift, FP/exception, effects); normalized equation or
action; proof provider and its invalidation scope; overlap precedence and
cost hook; positive and negative test IDs; state and consuming pass.
Identity requires matching contracts, not merely identical output on one
test. Canonicalizing pure words should not need CFG or memory facts; an
effectful action must revalidate its typed witness immediately before use.

- **Shipped:** existing scheduler/local families include pure integer
  identities, literal folding, width-aware extension and shift chains,
  equality cancellation of common translations, known-bit contradictions,
  bounded interval/select combines and ordinary empty jump forwarding.
  Signed integer comparison against the minimum word folds as a decided
  posit NaR compare (`x < NaR` is false, `x >= NaR` is true); `AIR_FCMP`
  is excluded because IEEE NaN is unordered, not a minimum.
  Some still live as C tables or helpers. Moving them into AIRRules is
  migration, not additional semantic coverage.
- **Shipped strength reductions (AIRRules):** division by one is the
  dividend (`udiv_one`, `sdiv_one`), remainder by one is zero
  (`umod_one`, `smod_one`), and the high half of a multiply by zero or one
  is zero (`umulhi_zero`, `umulhi_one`). All six use the already-masked RHS
  dispatch and its existing caller guards; the AIR integer RHS test checks
  the admitted cases and rejects every other opcode/constant pair.
- **Pilot:** checked taken-edge retargeting, private byte-loop copy,
  terminal truth/falsehood, exact private slot edge/join, live
  single-entry bridge checks, repeated loop-header test folding and one
  checked edge split. See slot join,
  bridge branch, [loop test](cfg-loop-test.md)
  and [edge split](cfg-edge-split.md). They have bounded proof domains;
  their presence does not enable broad CFG or memory rewrites.
- **Proof-needed:** the first scalar queue is shipped (see the status
  column below); new scalar candidates still need AIR compile/runtime
  fixtures. Broader joins require all-live-predecessor agreement;
  guard/PHI rewrites require exact edge identity, live definition/use and
  fresh topology. Memory forwarding needs access width, alias/escape,
  volatility, ordering and non-speculation proofs. Deleting a pure
  consumer must not delete its observable producer.
- **Target-owned:** legal instruction folding, encoding/immediate costs,
  addressing and vector instruction selection. Keep the semantic decision
  target independent and put profitability/availability in backend hooks.
- **Nonportable as written:** C UB/trap/sanitizer-dependent folds,
  V8 tagged/GC/deopt rules, source-layout and libm assumptions, and
  target-specific vector masks. Strict FP must separately account for
  NaNs (including signaling), signed zero, infinities, current rounding,
  fenv and exceptions. Posit does not inherit IEEE FP guards.

Start with type/effect acceptance, then constants and known-bit
contradictions, then canonical value folds, and target selection last.
Do not enumerate unbounded associative/commutative forms. One-use can
justify profitability, but cannot make dropping or moving a volatile
load legal. At an overlap pick one canonical new shape, not actions that
undo each other.

## First scalar queue

These candidates are distinct from the existing local patterns at the
audited base. They operate on already-evaluated, same-width scalar integer
operands (start with W=32 or 64), unless marked truth-only. Check both
native IR shape and runtime behavior; numbers below are 8-bit witnesses
that should be lifted to actual AIR widths.

Status is `shipped` when the canonical rule and its C proof consumer are
present, with the rule name in parentheses. `move_logical_shift_mask_truth`
was added on `retard/dsl-scalar-1221`; the others predate that branch.

| Semantic ID | Status | Admission and rewrite | Negative control |
|---|---|---|---|
| icmp.eq.adjust_xor_literal | shipped, W=8..64 (`adjust_xor_literal_equality`) | (x XOR K) EQ/NE C → x EQ/NE (C XOR K). Both literals masked to W, C nonzero to leave the existing zero-RHS rule alone. Common transformed expressions on both sides are already handled separately. | Unsigned order: (0x7f XOR 0x80) < 1 is false, whereas 0x7f < (1 XOR 0x80) is true. |
| icmp.eq.signbit_as_signed_order | shipped (`fold_sign_bit_zero`) | Implemented for legalized 64-bit AIR words: (x AND 2⁶³) NE 0 → signed x < 0; EQ → signed x ≥ 0. Exact input/mask types and a 64-bit zero carrier (either integer signedness); skip shared ANDs and opaque IR barriers. The compare keeps its result type. A zero-extended 32-bit value does not acquire a sign at bit 31 here. | A lower bit, a second selected bit, or nonzero compare literal does not prove the same sign condition. For example, x=1 with mask=2⁶³+1 tests nonzero but signed x<0 is false. |
| icmp.ne.zero_extended_bit31 | shipped (`fold_zero_extended_bit31`) | An explicit AIR ZEXT of 4 bytes puts the operand in `[0, UINT32_MAX]` and proves that `(x & (1<<31)) != 0` is exactly the word `x >> 31`. Match one materialized integer result, one proven AND use and identical operand/result word types; decline conditional-exit blocks to preserve masked-branch fusion. No assumption based on source type names or immediate width. Conservative use tracking can decline a redundant-but-mentioned narrow result extension. | `x=1<<32` has bit 31 clear despite a nonzero right shift; full-width inputs, sign-extension, other masks, EQ and shared ANDs are not admitted. |
| icmp.eq.agreeing_masks | shipped, W=8..64 (`compatible_mask_equalities`) | Combine two EQ checks on the same SSA source and width into one with union of masks and required bits. Both literals must fit their masks and overlapping required bits must agree. Keep contradiction folding separate and never conflate two reads. Require known dead old comparisons or a cost win. | (x&1)==0 AND (x&1)==1 is false; naive union matches x=1. |
| word.or.common_mask_union | shipped, W=8..64 (`combine_common_word_masks`) | `(x AND M) OR (x AND N)` → `x AND (M OR N)` for the same already-evaluated AIR word, dead masked intermediates, and a compact positive union. Two separate loads are not the same SSA value, even if they read the same address. | x=0, y=8, M=5, N=10: replacing `(x AND M) OR (y AND N)` would incorrectly return zero instead of eight. |
| word.xor.common_mask_difference | shipped, W=8..64 (`xor_common_word_masks`) | `(x AND M) XOR (x AND N)` → `x AND (M XOR N)` under the same materialized AIR-word, dead-AND condition as the OR union. Require two distinct nonzero compact masks and use the exact symmetric difference, not union. Existing identities handle equal masks. | x=15, M=5, N=15: the shared bits cancel and the result is 10, not the union 15. |
| word.or.covered_mask | shipped, W=8..64 (`absorb_covered_mask`) | (x AND M) OR K → x OR K when M OR K fills W bits. Does not license dropping observable x producers. | M=0x0f, K=0x70, x=0x80: source 0x70, unsafe rewrite 0xf0. |
| icmp.eq.move_lshr_mask | shipped, W=8..64 (`move_logical_shift_mask_compare`) | [GCC compare](https://github.com/gcc-mirror/gcc/blob/78d4ac73dd391005b895a6148cd9831e28e1208b/gcc/match.pd#L5490) and [Turboshaft EQ](https://github.com/v8/v8/blob/880cdcf60abbfb6ca6a48b240750b9e997d1152b/src/compiler/turboshaft/machine-optimization-reducer.h#L2806) map to one ID. Move a constant logical right shift out of comparison of masked bits by shifting mask and compared literal left. Start with 0<s<W; shifted constants cannot lose bits, and comparison result type stays unchanged. | s=1, M=C=0x80: original EQ is false; blindly truncating shifted mask/literal to 8 bits gives 0==0. |
| truth.move_lshr_mask | shipped here, W=8..64 (`move_logical_shift_mask_truth`) | [Turboshaft branch condition](https://github.com/v8/v8/blob/880cdcf60abbfb6ca6a48b240750b9e997d1152b/src/compiler/turboshaft/machine-optimization-reducer.h#L3308) belongs to the same mask-motion family but is a separate truth-only consumer contract. (x LSHR s) AND M has the same nonzero condition as x AND (M << s) when no bits are lost, not the same integer. Rewrite the proven truth consumer, not unrelated users. | x=0x08, s=1, M=0x04: numeric values are 4 and 8 despite identical truth. |

Test competing rules and literal boundaries, unsupported dimensions and
stale proofs, deliberately distinct producers (e.g. two volatile loads),
and add/compare unaffected controls. A portable identity is not a speed
claim; require matched code size, generated instructions and runtime data
before choosing target defaults.

## Scalar widths and additional identities

The local scalar proofs admit 8-, 16-, 32- and 64-bit integer words where
the identity is a pure bit-vector fact. AIR represents a narrow value as
the canonical low bits of a 64-bit carrier, and `air_lower_integers_owned`
legalizes it before the production optimizer; every admitted proof
therefore computes with an explicit width mask and requires masks,
literals and shifted results to stay inside that word. Two entries remain
64-bit only because their meaning depends on legalization:

- `icmp.eq.signbit_as_signed_order`: only bit 63 is the sign of the
  legalized word. Bit 31 of a zero-extended 32-bit value is not a sign.
- `icmp.ne.zero_extended_bit31`: the proof consumes an explicit ZEXT of
  four bytes, so it describes a 32-bit origin inside a 64-bit carrier.

The fixed RHS family already used the width mask supplied by its caller,
so 8/16-bit words need no separate rule there.

These identities were added after the first queue. Each is exact at every
legal integer width. The handwritten cheap bitwise folds in `block_ir.h`
were removed in their favor, so there is one implementation.

| Rule | Identity | Sealed proof |
|---|---|---|
| cancel_complement_and | x & ~x → 0 | complement_pair |
| fill_complement_or | x \| ~x → all ones | complement_pair |
| fill_complement_xor | x ^ ~x → all ones | complement_pair |
| xor_union_intersection | (x \| y) ^ (x & y) → x ^ y | union_intersection_pair |
| cancel_nested_xor | (x ^ y) ^ y → x | xor_rhs_pair |
| absorb_or_over_and | x \| (x & y) → x | and_contains_operand |
| absorb_and_over_or | x & (x \| y) → x | or_contains_operand |

A complement may be written as `BNOT(x)` or as `x` XOR the width mask.
The absorption and nested-XOR edits only replace the outer result; the
inner value and any other user keep their exact integer value.

### Min/max, abs, sign-bit and clamp forms

AIR has no `MIN`/`MAX`/`ABS` opcode. An ordered compare feeding two
arm-swapped `SELECT`s is the min/max pair, and a select whose arms are a word
and its negation is the abs/sign shape. The pair identities below hold for
*every* selector, not only an ordering compare, so their proof never has to
classify the comparison: it checks one shared, already-evaluated condition
value and an exact arm swap. That is also why they are exact for wrapping AIR
words where a source-level `min`/`max` of signed values would be UB-sensitive.

| Rule | Identity | Admission | Negative control |
|---|---|---|---|
| minmax_pair_add | `select(c,x,y) + select(c,y,x) → x + y` | Two integer `SELECT`s with one shared condition value, exactly swapped arms, distinct arms, equal select type, and both arms at the result width W=8..64. The outer ADD keeps its type. | Different condition values, unswapped arms, or a non-commutative `SUB`: `3 - 5` is not `5 - 3`. |
| minmax_pair_and | `(x & y)` variant | Same pair proof; outer AND. | Same as above. |
| minmax_pair_or | `(x \| y)` variant | Same pair proof; outer OR. | Same as above. |
| minmax_pair_xor | `(x ^ y)` variant | Same pair proof; outer XOR. | Same as above. |
| minmax_pair_mul | `(x * y)` variant | Same pair proof; outer MUL. | Same as above. |
| minmax_pair_eq | `select(c,x,y) == select(c,y,x) → x == y` | Outer predicate exactly `EQ`; the selects' operand type supplies the width. | Ordered predicates are not commutative: with c false, `SLT` compares `y < x`. |
| minmax_pair_ne | `!=` variant | Outer predicate exactly `NE`. | As `EQ`. |
| minmax_neg_zero_compare | `select(c,x,-x) == 0 → x == 0` (and `!= 0`) | Outer `EQ`/`NE` against a zero literal of the select's width; one select arm is `NEG` of the other; the selector is arbitrary. | A nonzero compare literal, or two arms not related by `NEG` (for example `select(c,x,z)`). |
| minmax_absorb | `min(min(x,y),z) → min(x,y)` and `max(max(x,y),z) → max(x,y)` when `z∈{x,y}`; `min(max(x,y),z) → z` and `max(min(x,y),z) → z` | Every select is a genuine ordered min/max (ordering `ICMP`, arms exactly its operands); outer and inner use the same signedness family. | `z` outside the inner select's inputs, or a non-ordering selector (`EQ`): no absorption is proved. |
| minmax_bound_dominance | `min(max(x,a),max(x,b)) → max(x,min(a,b))` and the three same-direction relatives, expressed as keeping one existing bound | Both arms are literal bounds on one word with the same direction and family as the outer min/max; the surviving literal is the smaller one for a min and the larger for a max. | Bounds on different inputs, or a lower bound and an upper bound: neither dominates the other. |
| minmax_ordered_compare | `min<max → x!=y`, `min<=max → true`, `min>max → false`, `min>=max → x==y` | The pair is a genuine min/max under a signedness matching the outer ordered compare; non-strict outcomes become `x<=x` / `x>x` self-comparisons. | Outer unsigned compare over a signed pair, or a selector that is not an ordering compare. |
| minmax_neg_sum | `select(c,x,-x) + select(c,-x,x) → 0` | One shared selector, swapped arms, one arm the `NEG` of the other. | Arms not related by `NEG` (the ordinary pair rule may still apply, but the sum is not zero). |

These subsume match.pd's `min op max -> x op y` family, because a min/max
pair is exactly the arm-swapped select pair under an ordering compare. They
are consumed by `air_local_minmax_pair` and `air_local_select_neg_zero` in
`local_combine.h`; the pair rules are also exercised by the e-graph
differential harness.

The nested forms are consumed by `air_local_minmax_absorb`,
`air_local_minmax_bound`, `air_local_minmax_order` and
`air_local_minmax_neg_sum` in the same file. Absorption follows match.pd's
`(minmax:c (minmax:c @0 @1) @0)` and `min(max(x,y),y)` families.
`minmax_bound_dominance` is the literal-clamp case that
`air_local_fold_bounds` cannot see because the outer arms are selects rather
than immediates.

Not expressible in the current DSL (they stay with the C or older path):
`max(a,-a) -> abs(a)` and `min(a,-a) -> -abs(a)` need an ABS operation and an
edit that can create new operations; `MIN(X,C1) < C2 -> X<C2 || C1<C2`,
`MAX(A,B)==0 -> (A|B)==0` and the clamp-distribution forms need to synthesize
several new values; `min(a, a+CST)` needs a range/interval fact that survives
modular wraparound; a clamp whose two bounds are non-literal values needs an
ordering fact between them, which no sealed proof provides; saturating
add/sub need sign-bit overflow facts and an AIR-native saturating operation to
be worth rewriting.

One exact form still needs a two-level fact: once `min<max` has been
normalized to `x!=y`, `select(x!=y,min,max)` is `min` and the `x==y` form is
`max`. The classifier proves one select at a time and cannot tie an `NE`/`EQ`
selector to the pair it orders; a sealed `minmax_pair_relation` fact
(`NE(x,y)` iff `min(x,y)!=max(x,y)`) would be enough. Clamp idempotence
(`min(max(min(max(x,a),b),a),b) -> min(max(x,a),b)`) needs no new fact, only a
four-level structural proof; it is deferred rather than unsafe.

These seven proofs inspect AIR value operands (is one operand the
complement, inner value or shared pair of another?). A structural fragment
contract covers this case: a fragment emitted under a `STRUCTURAL_EXPR`
section is included in a wrapper that provides `const AirFunction *f` and
the rewritten value id `outer`, and fills the outputs the wrapper
initializes; the wrapper applies the edit and the fragment never mutates
the function. An output may be a small decision, a folded constant, a value
id, or an `AirCc` predicate; the multi-output form is exercised by
`narrow_compare_extensions`, whose fragment also runs in a second context:
the e-graph wrapper provides `AeGraph *ae`, the matched e-node ids and the
instruction `aux`, and returns two source ids plus the predicate the wrapper
re-interns. All seven are ported: `cancel_nested_xor`
(`AIR_INTEGER_XOR_RHS_PAIR`, output `source`), `absorb_or_over_and` and
`absorb_and_over_or` (`AIR_INTEGER_CONTAINS_OPERAND`, output `survivor`),
`xor_union_intersection` (`AIR_INTEGER_UNION_INTERSECTION_PAIR`, outputs
`pair_a`, `pair_b`) and the complement trio
(`AIR_INTEGER_COMPLEMENT_PAIR`, output `edit`). Their handwritten matchers
are gone. The union/intersection wrapper keeps its single-use guard because
deadness is not a DSL fact. Each fragment lists the rules that contribute
to it, and the generator rejects a source that removes one of them (a
shared section would otherwise reference a missing stats entry).

[test_integer_identity_rules.c](../tests/test_integer_identity_rules.c)
cross-checks each transform against its declared identity on 8/16/32/64-bit
words, with the documented negative controls pinned.

### XOR/AND/OR lattice identities

Seven further structural rules port bitwise lattice simplifications from
match.pd, and one normalizes a bitfield extract. Each generated proof reads
the operand structure of already evaluated AIR values and fills the values
the wrapper edit needs; no producer is removed, so an inner value with other
users keeps its exact integer value. All are exact at every legal integer
width and run in the ordinary local combine path.

| Rule | match.pd | Identity | Sealed proof | Negative control |
|---|---|---|---|---|
| or_xor_absorb | 1505 | (x ^ y) \| x → x \| y | xor_shared_pair | the XOR does not contain the other OR operand |
| and_not_xor | 1525 | (x \| y) & ~(x ^ y) → x & y | not_xor_shared_pair | the OR and the XOR do not share both operands |
| or_decomposed_redundant | 1594 | (x \| y) \| (x & y) → x \| y and (x \| y) \| (x ^ y) → x \| y | decomposition_redundant | the decomposition shares only one OR operand |
| xor_xor_or_intersection | 1876 | (x ^ y) ^ (x \| y) → x & y | shared_lattice_pair | the OR uses an independent second operand |
| or_and_xor_union | 1884 | (x & y) \| (x ^ y) → x \| y | shared_lattice_pair | the AND is not over the XOR's pair |
| xor_and_xor_union | 1884 | (x & y) ^ (x ^ y) → x \| y | shared_lattice_pair | the two decompositions disagree on one operand |
| or_and_complement_xor | 1508 | (a & ~b) \| (a ^ b) → a ^ b | and_complement_xor_pair | the AND complements an independent value |
| bitfield_extract_shift_mask | bitfield | ((x >> c) & m) << c → x & (m << c), 0<c<W | bitfield_extract_pair | mask immediate still observed; differing counts; zero count |

The complement in `and_not_xor` and `or_and_complement_xor` may be
`BNOT(v)` or `v` XOR the width mask, as in the complement trio. The
shared-pair proof primitive requires both decompositions to be binary
bitwise values of one integer type and to use the same unordered operand
pair. `(x | y) ^ (x & y) → x ^ y` (match.pd 1871) was already shipped as
`xor_union_intersection`.

The bitfield rule is exact even when `m` has bits above `W-c`: the wrapper
computes `(m << c)` in the width mask, and both sides lose those bits. It
reuses the AND's mask immediate as the new constant only after the host
proves that no other value reads the immediate or the AND; otherwise it
declines and leaves the shift chain intact.

[test_scalar_rule_fuzz.c](../tests/test_scalar_rule_fuzz.c) is a
bounded, fixed-seed differential check. For every proof family it asserts
that admission implies the mathematical identity on random 8/16/32/64-bit
words, and it runs the real combiner on random 64-bit DAGs against a plain
C reference evaluator forced to GCC -O0 where available. Rejection is
allowed to be conservative; admission is not.

## Truth-only and select/compare canonicalization

The theme's simplest forms already exist and are not duplicated here:
`select` of equal arms and `select` on a constant condition
(`local_combine.h`, `sched.c`); `bool != 0` becoming the boolean and
`bool == 0` becoming its negation (`block_ir.h`); `select (zero c), x, y`
becoming `select c, y, x` (e-graph); and a constant `JNZ`/`SWITCH`
condition folded to a direct edge (`block_ir.h`). The rules below are the
remaining scalar identities. Each keeps every evaluated producer and edits
only the matched consumer; a shared producer or literal blocks the edit
because the wrapper requires a dead slot for the rewritten constant.

| Rule | Identity | Admission | Negative control |
|---|---|---|---|
| negate_literal_compare | `(-x) CMP C → x CMP -C` (mod 2^W) | EQ/NE only; W=8..64; AIR arithmetic wraps, so ordering is not admitted | Unsigned order: `x=0, C=1` gives `0 < 1` true before and `0 < UINT64_MAX` false after. |
| not_zero_compare | `(~x) CMP 0 → x CMP all-ones` | EQ/NE only; W=8..64; literal exactly zero | A nonzero literal keeps the compare; the all-ones value is width-masked. |
| boolean_one_equality | `b == 1 → b` for a 0/1 producer `b` | EQ only; literal exactly 1; producer and result share one type | `b != 1` and `b == 2` keep their compare; a non-boolean word equal to 1 is not a boolean. |
| select_zero_one | `select c, 0, 1 → !c` | Integer arms exactly 0 and 1; nonzero result width | Arms 0 and 2 are not an inversion. |
| select_one_zero | `select c, 1, 0 → c != 0` | Non-boolean condition; integer arms exactly 1 and 0 | A boolean condition keeps the existing `select → c` identity; arms 1 and 2 are not a predicate. |
| boolean_xor_one | `b ^ 1 → !b` | `b` is a 0/1 producer (ICMP/FCMP/ZERO) and mask is exactly 1 | `x ^ 1` for an arbitrary word stays: x=2 gives 3, not 1. |
| mask_one_nonzero_compare | `(x & 1) != 0 → x & 1` | NE only; mask exactly 1; the masked word has the comparison's result type | `(x & 2) != 0` is 1 for x=2 while `x & 2` is 2; EQ keeps the compare. |

`boolean_xor_one`, `select_zero_one` and `select_one_zero` consume the
already-evaluated 0/1 or selector value; they never remove its producer.
`mask_one_nonzero_compare` replaces only the comparison with its masked
operand, which is already 0/1. The generated proofs are
`negate_compare_literal`, `complement_zero_compare`,
`boolean_one_predicate`, `select_zero_one_pair`, `select_one_zero_pair`,
`boolean_xor_mask` and `mask_one_nonzero_predicate`, each a pure scalar
fact with no CFG, memory or effect input. [test_scalar_rule_fuzz.c](../tests/test_scalar_rule_fuzz.c)
checks that every admission implies its identity on random words.

### Logical inversion of truth values

`truth_valued` is the first proof to produce the `truth_value` capture kind:
a value id whose known bits prove every bit above bit zero is zero. Boolean
producers (`ICMP`, `FCMP`, `ZERO`), 0/1 immediates and masked words such as
`x & 1` qualify; an arbitrary argument or a zero-extended 32-bit word does
not. A later proof in the same arm consumes the capture, so a rule cannot
invent a truth fact: `logical_inverse_pair(truth, inverse)` accepts only
`x == 0`, `x != 1`, `x ^ 1` or `!x` (`AIR_ZERO`) for that exact truth id.

| Rule | Identity | Admission | Negative control |
|---|---|---|---|
| cancel_logical_inverse_and | `t & !t → 0` | `t` proved 0/1; inverse is one of the four forms; either operand order | A non-0/1 word with `!x` does not fold, and `t & (t == 1)` is not an inverse. |
| fill_logical_inverse_or | `t \| !t → 1` | same | `t \| (t ^ 2)` keeps its bit 1; the fill is one, not all ones. |
| fill_logical_inverse_xor | `t ^ !t → 1` | same | `t ^ (t ^ 0)` is zero, not one. |

Bitwise `~x` is deliberately not a logical inverse in AIR: a boolean is a
0/1 word inside a W-bit carrier, so `~x` is the width complement, not `!x`.
The existing complement trio (`cancel_complement_and`,
`fill_complement_or`, `fill_complement_xor`) already owns that shape with
all-ones results; `x | ~x` is all ones, not one. `truth_valued` and
`logical_inverse_pair` are structural proofs with no CFG, memory or effect
input; the wrappers keep both producers and only replace the outer result.

### General zero-one value class

`zero_one_value` is a separate sealed result from `truth_value`, produced by
`zero_one_valued(value)`: known bits leave at most bit zero possibly set, so
`(bits.one | ~bits.zero) & ~1 == 0`. This admits boolean producers, 0/1
immediates, `x & 1`, comparisons of 0/1 words, selects of 0/1 arms, and
zero/sign extensions of a 0/1 word (the sign bit is then known zero). Unknown
words, `x + 1` and a wide ZEXT of an unknown word decline. The logical
inversion family above keeps its own `truth_value` classifier; the two
contracts are not merged. The compare rules run after the narrower
`boolean_one_equality` and `mask_one_nonzero_compare` fast paths; those keep
their own contracts and this class covers the remaining 0/1 producers.

| Rule | Identity (match.pd) | Admission | Negative control |
|---|---|---|---|
| zero_one_compare_equal | `z == 1 → z`, `z != 0 → z` (4257) | `z` proved 0/1; exact predicate/literal pair; the kept value has the comparison's result type | `z < 1` and a non-0/1 word `!= 1` keep their compare. |
| zero_one_compare_not | `z == 0 → !z`, `z != 1 → !z` (4257) | `z` proved 0/1; exact predicate/literal pair | `z == 1` and `z != 0` are the keep forms, not the negation. |
| zero_one_multiply | `z1 * z2 → z1 & z2` (2497) | both factors proved 0/1 and sharing the multiply's type | One non-0/1 factor (for example `x + 1`) keeps the multiply. |
| select_zero_one_value | `select z, 1, 0 → z` | `z` proved 0/1, arms exactly 1 and 0, kept value has the select's type | A condition not proved 0/1 keeps the ordinary `c != 0` select form; arms 1 and 2 decline. |
| zero_one_add_one_keep | `(z + 1) == 2 → z`, `(z + 1) != 1 → z` | `z` proved 0/1, at least two bits wide | `(z + 1) == 1` belongs to the negation form; literal 3 or a non-0/1 addend keeps the compare. |
| zero_one_add_one_negate | `(z + 1) == 1 → !z`, `(z + 1) != 2 → !z` | same | `(z + 1) == 2` is the keep form. |
| fold_zero_one_sum_to_or | `z1 + z2 - z1*z2 → z1 \| z2` | both terms proved 0/1, same width; the product may be raw `MUL` or already canonicalized to `AND` | A product over a different operand pair or a non-0/1 term keeps the `SUB`. |
| zero_one_xor_one | `z ^ 1 → !z` (logical_inverted_value) | `z` proved 0/1, mask exactly 1 | `z ^ 2` keeps the XOR; a non-0/1 word with `^ 1` is not a boolean complement (x=2 gives 3, not 1). |
| zero_one_one_minus | `1 - z → !z` | `z` proved 0/1, left literal exactly 1 | `0 - z` is two's-complement negation: for z=1 it is all-ones, not zero. |
| zero_one_or_one | `z \| 1 → 1` | `z` proved 0/1, mask exactly 1 | `x \| 1` for a non-0/1 x is not one. |

Two requested forms were already generic and are covered by tests rather than
new rules: `z & 0 → 0` is the fixed `and_with_zero_rhs` identity for every
left operand, and `select(z, a, a) → a` is the select equal-arm rule for
every condition. A select with both arms 0/1 is already classified by
`zero_one_valued` whatever the condition is, because known bits intersect
the two arms.

The requested expansion directions are not added because they undo a cheaper
canonical form or are not exact: `z1 & z2 → z1*z2` would invert the shipped
`zero_one_multiply`; `z1 ^ z2 → z1 + z2` holds only at width one
(`1 ^ 1 = 0` but `1 + 1 = 2`), and AIR has no one-bit integer type;
`z1 == z2 → !(z1 ^ z2)` and `z1 < z2 → !z1 & z2` replace one comparison with
two operations. The exact reduction for the OR identity is shipped as
`fold_zero_one_sum_to_or` instead.

The compare rules edit only the matched `AIR_ICMP`; a kept value is returned
as the result and a negated one becomes `AIR_ZERO` of the same already-
evaluated value. The multiply rule rewrites `AIR_MUL` in place to `AIR_AND`
of the two proven values, so neither producer is removed. The OR-sum rule
edits only the outer `AIR_SUB`; the `ADD` and product views keep their
values and other users. `AIR_MUL` local
combine is entered for the usual 0/1 producers (comparisons, masks, selects,
extensions, shifts and immediates) so the rule can see them. All three proofs
are structural known-bits facts with no CFG, memory or effect input;
[test_scalar_rule_fuzz.c](../tests/test_scalar_rule_fuzz.c) runs the real
combiner on random DAGs containing the 0/1 product and comparison shapes.

## Extension hoisting

An AIR integer extension is `AIR_ZEXT`/`AIR_SEXT` with `aux` equal to the
source width in bytes (1, 2 or 4) on the canonical 64-bit carrier. The
extension fills every bit above `8*aux` with zero (ZEXT) or with the sign bit
(SEXT). A bitwise operation of two fills is the fill of that operation on the
source bits, so the op commutes with the extension when both sides use the
same extension kind and byte width. The consumer is the pre-RA e-graph in
`src/sched.c`, which replaces the pair by one extension of the op on the
already-evaluated sources; the original form stays available in the e-class,
so extraction, not deadness bookkeeping, decides the cost.

| Rule | Identity | Sealed proof |
|---|---|---|
| hoist_zext_and | `(zext_n x) & (zext_n y) → zext_n (x & y)` | matching_extension_pair |
| hoist_zext_or | `(zext_n x) \| (zext_n y) → zext_n (x \| y)` | matching_extension_pair |
| hoist_zext_xor | `(zext_n x) ^ (zext_n y) → zext_n (x ^ y)` | matching_extension_pair |
| hoist_sext_and | `(sext_n x) & (sext_n y) → sext_n (x & y)` | matching_extension_pair |
| hoist_sext_or | `(sext_n x) \| (sext_n y) → sext_n (x \| y)` | matching_extension_pair |
| hoist_sext_xor | `(sext_n x) ^ (sext_n y) → sext_n (x ^ y)` | matching_extension_pair |
| zext_of_sext_truncates | `zext_m(sext_n x) → zext_m x`, `m ≤ n` | truncating_extension |
| sext_of_zext_truncates | `sext_m(zext_n x) → sext_m x`, `m ≤ n` | truncating_extension |
| drop_boolean_extension | `ext_n(b) → b` for boolean `b` | boolean_extension |
| narrow_compare_extensions | `icmp(cc, ext_n x, ext_n y) → icmp(cc′, x, y)` when `x`, `y` are canonical at `n` | icmp_extension_sources |

The truncation rules are exact because the outer extension only reads
`m` bytes and the inner one leaves those bytes untouched. They compose the
same fact as the existing local-pass truncation and are new to the e-graph.
The boolean rule follows from `b ∈ {0,1}`. The comparison rule needs each
source to be canonical at `n` bytes: zero fill above the width for a ZEXT
source, or a sign fill with the sign bit set for a SEXT source, proved from
the producer (constant, extension, arithmetic/zero shift, or masked word).
Booleans are canonical by construction. When both sources are known
nonnegative, signed ordered predicates `SLT..SGE` normalize to `ULT..UGE`,
which is the predicate transform the multi-output fragment returns. Raw
arguments, mixed extension kinds, unequal widths and sources of different
types are rejected.

The comparison port follows the spirit of GCC's
[match.pd:8113](https://github.com/gcc-mirror/gcc/blob/78d4ac73dd391005b895a6148cd9831e28e1208b/gcc/match.pd#L8113)
`(cmp (convert@0 @00) (convert?@1 @10))` fold (from
`fold_sign_changed_comparison`/`fold_widened_comparison`), narrowed to the
case where the extension is provably a no-op on each source. GCC may compare
in the shorter mode because its comparison operands carry the narrow type;
AIR comparisons always run on the 64-bit carrier, so the AIR proof instead
has to establish source canonicality before dropping the extensions.

[GCC match.pd](https://github.com/gcc-mirror/gcc/blob/78d4ac73dd391005b895a6148cd9831e28e1208b/gcc/match.pd)
has the neighboring conversion families: hoisting a conversion out of
`plus`/`minus` at [match.pd:4538](https://github.com/gcc-mirror/gcc/blob/78d4ac73dd391005b895a6148cd9831e28e1208b/gcc/match.pd#L4538),
pulling a conversion into a bitwise op at
[match.pd:2296](https://github.com/gcc-mirror/gcc/blob/78d4ac73dd391005b895a6148cd9831e28e1208b/gcc/match.pd#L2296)
with a `single_use` profitability guard, and the `~X ^ ~Y → X ^ Y` /
conversion normalization at
[match.pd:2012](https://github.com/gcc-mirror/gcc/blob/78d4ac73dd391005b895a6148cd9831e28e1208b/gcc/match.pd#L2012).
The AIR proof is narrower than a generic `convert`: both sides must be the
same extension kind, their byte widths must be equal and nonzero and at most
four, and `8n` must not exceed the matched word width. Different widths,
mixed ZEXT/SEXT, an over-wide byte count, or sources of different AIR types
are rejected, so the edit never invents a fill the original did not have.

Positive and negative fixtures live in
[test_integer_identity_rules.c](../tests/test_integer_identity_rules.c)
(`check_extension_pair`, `check_extension_pair_proofs`, `check_icmp_extension`,
`check_unary_cast`, `check_boolean_sext`): each shape is scheduled and
interpreted before and after, then the surviving extension count and the
predicate are checked; mismatched widths, mixed kinds and mismatched source
types keep both extensions. The random DAG fuzz and the e-graph differential
harness (`FAM_EXT_PAIR`, `FAM_ICMP_EXT`) also cover the family. The guard's
byte-width domain is checked directly because the scalar interpreter only
represents 1/2/4-byte extensions.

`AIR_BITCAST_I2F`/`AIR_BITCAST_F2I` round trips are already folded by the
block-local pass in `block_ir.h`, so they are not duplicated here; their
float payload and NaN-sign semantics need a separate FP ledger entry before
any e-graph port.

### Integer arithmetic reassociation, cancellation and factoring

These ten rules cover ordinary wrapping AIR integer arithmetic at the
legalized 32- and 64-bit word types. Each match names an already-evaluated
AIR value shape, the sealed proof reads only its operands at the matched
width, and the edit replaces only the outer result with one pure value.
No producer, literal or other user is removed, and the replacement is
interned through the same simplifier, so a trapping or volatile operand is
never dropped or speculated.

| Rule | Identity | Sealed proof |
|---|---|---|
| add_self_shift | x + x → x << 1 | self_add_shift |
| cancel_sub_self_add | x - (x + y) → -y | add_contains_operand |
| cancel_sub_self_sub | x - (x - y) → y | sub_left_operand |
| add_neg_to_sub | x + (-y) → x - y | negated_operand_pair |
| sub_neg_to_add | x - (-y) → x + y | negated_operand |
| factor_mul_add | x*c1 + x*c2 → x*(c1+c2) | sum_immediates |
| factor_mul_sub | x*c1 - x*c2 → x*(c1-c2) | difference_immediates |
| mul_plus_self | x*c + x → x*(c+1) | successor_immediate |
| multiply_double_negation | (-x) * (-y) → x * y | double_negated_pair |
| factor_shifted_difference | (x << k) - (y << k) → (x - y) << k | shared_shift_operands |

[GCC match.pd](https://github.com/gcc-mirror/gcc/blob/78d4ac73dd391005b895a6148cd9831e28e1208b/gcc/match.pd#L6050)
writes x+x as x*2; AIR already strength-reduces a power-of-two multiply to a
shift, so the rule builds that shift directly. The wrapping shift-distribution
family at
[match.pd:1323](https://github.com/gcc-mirror/gcc/blob/78d4ac73dd391005b895a6148cd9831e28e1208b/gcc/match.pd#L1323)
is the reference for keeping ADD/SUB under one shared shift. The two factoring
rules and `mul_plus_self` require the same SSA multiplier, never two
equal-looking loads, and take the folded constant in the matched word's
modular arithmetic. `add_neg_to_sub` also canonicalizes the existing zero-left
NEG path, so `(-x) + y` becomes `y - x` instead of staying an ADD.
`factor_shifted_difference` is the minus arm of the wrapping shift-distribution
family; a left shift is multiplication by 2^k, so it distributes over both ADD
and SUB for every count.

[test_integer_identity_rules.c](../tests/test_integer_identity_rules.c)
pins every positive shape and a near miss on the real e-graph pass (distinct
operands, a disjoint inner operand, a non-negated pair, a different multiplier
source), at 32 and 64 bits. The rule differential harness interprets random
64-bit instances of each shape before and after the pass, including the
disjoint near misses.

The following match.pd arithmetic candidates are deliberately not ported
because the current DSL cannot express the deciding fact:

- `(X * CST) * Y -> (X * Y) * CST`: no use-count or profitability fact exists
  in the DSL, so the rule would duplicate the `X * Y` producer without a
  single-use proof. Deadness is handled by a C wrapper today, not by a rule.
- `(X + C) / N -> X / N + C / N`: duplicates a trapping division and needs a
  range proof that `X + C` does not overflow; the DSL has no range provider.
- `X / X -> 1` and `(X * C) / C -> X`: AIR UDIV/SDIV by zero traps, so they
  need a nonzero/range fact the DSL does not have. GCC may assume the source
  avoided undefined overflow or division by zero; AIR cannot.
- `X * (2^k + 1) -> (X << k) + X`: a real strength reduction, but it raises
  the operation count unless a target cost says the multiply is more
  expensive. Cost hooks exist only for `target|` instruction selection, not
  for rewriting a value.

What would be needed is one new sealed provider for range/nonzero facts
(and, for the first two, a single-use or cost fact) before these can be
admitted without weakening the proof contract.

### Typed comparison through extensions

`narrow_zext_compare` and `narrow_sext_compare` consume two extensions of one
kind and byte width. Their structural proof carries the narrow AIR type of the
pair as a `type` capture - the typed-result fact that is a full `AirType`
(width and signedness), not the width-only `int_type` - and returns both source
ids plus the predicate to use on them. A zero-extension is nonnegative by
construction, so a signed ordered predicate on a ZEXT pair is the unsigned
one. A sign-extension is nonnegative only when bit `8n-1` of each source is
proved zero, which is the same range requirement as before; the proof then
normalizes `SLT..SGE` to `ULT..UGE`. When each source is canonical at `n`
bytes the extensions are dropped and the sources compared; otherwise the
operands stay and only the predicate changes. The rewrite keeps the
comparison's result type. [match.pd:8113](https://github.com/gcc-mirror/gcc/blob/78d4ac73dd391005b895a6148cd9831e28e1208b/gcc/match.pd#L8113)
is the reference family (`fold_sign_changed_comparison` /
`fold_widened_comparison`); GCC can compare in the shorter mode because its
operands carry the narrow type, while AIR must prove the narrow facts itself.
Two more consumers use the same typed-result fact. `narrow_masked_compare`
covers the truncation form: both operands are `AND`-masked by one full
`n`-byte mask, so they are unsigned narrow values and a signed ordered
predicate is the unsigned one; `narrow_mixed_extension_compare` covers
`EQ`/`NE` of a sign- and a zero-extension at one byte width when both sources
are canonical, and reports the unsigned narrow type only when the
sign-extended source is nonnegative-canonical. `narrow_shift_compare`
normalizes a signed ordered predicate on a pair of logical right shifts by one
count - both results are nonnegative - and records the byte bound as the
narrow type. `narrow_cast_chain_compare` folds a `SEXT_m` of a narrower
`ZEXT_n` to the inner `ZEXT_n` and compares the inner values at `U{8n}`. All
six fire in the e-graph differential family and keep the extension count and predicate asserted by
[test_integer_identity_rules.c](../tests/test_integer_identity_rules.c).

### Mask and complement compares

`mask_compare_to_or` rewrites `icmp(EQ/NE, x & M, C)` to
`icmp(EQ/NE, x | ~M, C | ~M)` at the matched width, and
`or_mask_compare_to_and` is its dual: `icmp(EQ/NE, x | M, C)` becomes
`icmp(EQ/NE, x & ~M, C & ~M)`. The first is exact when `C` is contained in
`M`; the second when `M` is contained in `C`. Otherwise one side is
unsatisfiable while the other can still hold. The OR/AND restores or removes
exactly the bits the other operation fixed, so the whole-value comparison is
preserved and the literal moves with the mask. The form `(x | ~M) == ~C` is
only equal when `C` and `~C` agree on `M`, which is why the exact constant is
`C | ~M`, not `~C`. Each proof reports the narrow type of the mask it
introduces (U8/U16/U32 or U64) as a typed-result fact. Ordered predicates are
not admitted: they do not compare whole values. Both rules move only toward
the shape whose mask has fewer set bits, so the pair cannot undo each other.
A codegen fixture compiles `(x & ~0xff) == ~0xff` before and after the e-graph
pass and executes both: on the pinned x64 backend the emitted function shrinks
from 38 to 26 bytes with identical results. Compares of one operand under
complementary masks already merge through `compatible_mask_equalities` when
the combined mask is a compact positive immediate, and the block-local
AND-with-all-ones fold finishes that merge to `x == (C | D)`.

### Shift and mask compares

`shl_and_mask_compare` rewrites `icmp(EQ/NE, (x << k) & M, C)` to
`icmp(EQ/NE, x & (M >> k), C >> k)` when `M` and `C` have no bits in the low
`k` range and `C` is inside `M`; otherwise the left side is unsatisfiable
while the right side can still hold. `shr_mask_narrow` rewrites
`icmp(cc, (x >> k) & M, C)` to `icmp(cc, (x >> k) & (M & (all >> k)), C)`:
a logical right shift has zeros above `64-k`, so mask bits above that range
can never be set. Both report the narrow type of the folded mask as a
typed-result fact. The left-shift result contains no left shift, and the
right-shift mask has no impossible bits, so neither rule can match its own
output; the codegen fixture schedules the result twice and asserts the second
pass performs no e-graph rewrite, next to the before/after emitted-byte
check.

### Mask-shift chains

`roundtrip_shr_shl` rewrites `(x >>u k) << k` to `x & (all << k)` and
`roundtrip_shl_shr` rewrites `(x << k) >>u k` to `x & (all >> k)`: the two
shifts clear the low or high `k` bits. `mask_shift_chain` rewrites
`((x << k) & M) >>u k` to `x & (M >> k)` when `M` avoids the low `k` bits.
Each proof reports the narrow type of its folded mask as a typed-result fact.
The production scheduler applies these rewrites only to equal-width 64-bit
word shifts and checks the full shift-count payload before narrowing it.
A narrower type annotation alone does not prove that native code truncates
the intermediate shift result.
Every result is one AND with no nested shift, so none of the three can match
again.

### Compare of add/sub

`add_literal_compare_commute` rewrites `icmp(EQ/NE, x + C, D)` to
`icmp(EQ/NE, x, D - C)` and `sub_literal_compare_commute` rewrites
`icmp(EQ/NE, x - C, D)` to `icmp(EQ/NE, x, D + C)`, in the matched width's
modular arithmetic. The constant step is a bijection, so equality is exact for
every `C` and `D`; ordered predicates are not preserved and are rejected.
The scheduler matches only equal-width 64-bit word operands and never uses
the Boolean result width for the arithmetic. The codegen fixture compiles
`(x + 3) == 10` before and after the e-graph pass and executes both.

## Target-lowering rules

`target|` rules are the last family: legal instruction folding, immediate
and addressing choices. They describe the semantic decision, not a
machine instruction. The generator validates the typed shape and lowers
each rule to one fixed C predicate in `rewrite_target.h`; no source token
becomes code. Availability and profitability remain backend hooks
(`x64_lea_available`, `x64_cost_lea_displacement`, `x64_cost_lea_sum` in
`x64_layout.h`), so the same decision can be costed differently per
target. The first family is x64:

| Rule | Decision | Backend consumer |
|---|---|---|
| x64_add_imm_lea | `ADD x, imm32` may become `LEA [x+disp]` | x64 ADD/SUB immediate lowering |
| x64_sub_imm_lea | `SUB x, imm32` may become `LEA [x-disp]`; no positive disp32 for INT32_MIN | x64 ADD/SUB immediate lowering |
| x64_add_reg_lea | `ADD x, y` may become `LEA [x+y]` at 32/64-bit words | x64 register ADD when dst is free and the index is encodable |
| x64_cmp_zero_test | `CMP x, 0` is the same condition as `TEST x, x` | x64 compare lowering |
| x64_store_immediate | a store immediate may use its direct form at its width | x64 store lowering |
| a64_shift_imm | `SHL/SHR/SAR` by a nonzero 6-bit count | AArch64 shift-immediate lowering |
| a64_add_sub_imm | `ADD/SUB` in the imm12 or imm12<<12 domain | AArch64 add/sub immediate lowering |
| a64_logic_imm | `AND/OR/XOR` with a logical bitmask immediate | AArch64 logical-immediate lowering |
| a64_test_bit | one selected bit in a masked branch | AArch64 TBZ/TBNZ |
| a64_cmp_imm | `CMP` immediate in the imm12 domain | AArch64 compare lowering |
| rv64_shift_imm | shift by a nonzero low-six count | RV64 SLLI/SRLI/SRAI |
| rv64_andi_mask | `AND` with a signed 12-bit mask | RV64 ANDI |
| rv64_addi_offset | `ADD/SUB` offset in signed 12 bits | RV64 ADDI |
| rv64_mul_short | multiply by 3, 5 or 9 | RV64 shift+add |

These rules run after the scalar AEGraph path has already reduced
values; they never re-implement its identities. The cost hooks, not the
DSL, decide whether a selected form is used for particular registers.
`risc64_layout.h` consumes the same generated header through its
`risc_*_immediate` hooks; x64 and RISC never share an instruction
spelling, only the typed decision.
