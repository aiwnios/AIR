> Historical snapshot of AIRRules at cfa05f3f. The links, commands and generation steps below describe that revision. See the [current C optimizer index](../../optimizer-rules.md).

# AIRRules catalog

AIRRules is the declarative optimizer-rule source of AIR. One canonical file,
[`src/rules/optimizer.airrule`](../src/rules/optimizer.airrule), is compiled by
[`tools/gen_optimizer_rules.py`](../tools/gen_optimizer_rules.py) into ordinary
static C headers. There is no rule parser, callback registry, matching VM or
executable rule text in the compiler: the generator validates every recipe and
the consumers call fixed generated functions.

This catalog describes the inventory, the reference material, the facts the
DSL still cannot express, and how to add a rule. It is the companion to
[the DSL guide](optimizer-rule-dsl.md), [the semantics ledger](airrules-semantics.md)
and [the verification guide](airrules-verification.md).

## 1. What AIRRules has now

### 1.1 One source, five families

The production catalog in `optimizer.airrule` currently holds **192 rules**:
**153 `expr|`**, **21 `target|`** and **18 `cfg|`**. Two further catalogs are
inspection-only drafts: the memory rules and the register packets. `--coverage`
reports all 192 production rules as live, with no dead rules, unused proofs or
unused constructors. Every generated expression section now has an include
site: the block-local pass and the e-graph both consume the fragments. The
differential harness covers 160 entries (133 positive shapes and 27 near
misses); every positive shape fires in at least one pass and every near miss
is rejected.

| Family | Source | Rules | What it decides | Runtime consumer | Generated output |
|---|---|---|---|---|---|
| Expression (`expr\|`) | `optimizer.airrule` | 153 | Scalar integer identities, constant folding, mask motion, extensions, min/max, arithmetic reassociation | Pre-RA e-graph (`src/sched.c`), block-local combine (`include/air/local_combine.h`), RHS/identity dispatch (`src/rules/integer_identity.h`, `src/rules/integer_rhs.h`) | `rewrite_expr.inc`, `rewrite_stats.h` |
| Target (`target\|`) | `optimizer.airrule` | 21 | Legal instruction folding, immediate domains, addressing decisions | `x64_layout.h`, `risc64_layout.h`, `s390x_layout.h`, `src/e2k.c` | `rewrite_target.h` |
| Control flow (`cfg\|`) | `optimizer.airrule` | 18 | Jump threading, loop tests, PHI joins, edge splits, CIR byte-copy/fill/popcount/terminal-return adapters | `include/air/block_ir.h`, `cfg_*.h`, C23 and HolyC frontends | `rewrite_cfg.h`, `rewrite_cfg_optin.h`, `rewrite_cir_copy.h`, `rewrite_cir_return.h`, `rewrite_cir_popcount.h` |
| Memory (`mem`, draft) | `src/rules/drafts/private-frame-*.airrule` | 3 | Private frame overwrite elision, load reuse, store forwarding | Inspection only; no runtime proof or edit | None |
| Register (`reg`, draft) | `src/rules/drafts/x64-register*.airrule` | 3 packets | Native x64 divide, legacy CL shift, signed quotient machine operands | Validation input for native quotient roles | `rewrite_x64_div_roles.h` (quotient packets) |

Across the production catalog there are **186 distinct match constructors**
and **87 distinct rewrite constructors**. The target family has one sealed C
template per rule; the backend keeps availability and profitability hooks.

### 1.2 Sealed proof catalog

Proof names are registered in `PROOFS`, `MEMORY_PROOFS` and `TARGET_PROOFS` in
the generator. There are **146 registered signatures**: 123 in the production
catalog (105 expression, 18 CFG), 16 target and 7 memory. `--proofs` prints the
exact ordered input and output kinds of each. The current expression proofs
are:

```
add_compare_commutes, add_contains_operand, add_one_compare_keep,
add_one_compare_negate, and_complement_xor_pair, and_contains_operand,
and_or_operands, and_xor_operands, bit_select_mask_pair,
bitfield_extract_pair, boolean_extension, boolean_one_predicate,
boolean_xor_mask, cast_chain_compare_sources, combined_shift_amount,
common_addend_residuals, common_minuend_residuals, compact_mask_difference,
compact_mask_union, compact_shifted_mask, compact_truth_shifted_mask,
compact_xor_compare, complement_pair, complement_successor,
complement_zero_compare, covers_word, decomposition_redundant,
demorgan_pair, difference_immediates, double_complement_operands,
double_negated_pair, double_unary_self, icmp_extension_sources,
logical_inverse_pair, low_byte_extension, mask_compare_and, mask_compare_or,
mask_one_nonzero_predicate, mask_shift_chain_mask, masked_compare_type,
matching_extension_pair, merge_compact_masks, minmax_absorbed,
minmax_bound_dominance, minmax_order_compare, minmax_select_pair,
mixed_extension_sources, nar_compare_result, neg_pair_cancels,
negate_compare_literal, negated_operand, negated_operand_pair,
negation_predecessor, nonnegative_compare_predicate, not_xor_shared_pair,
one_hot_compare_predicate, one_minus_zero_one, or_and_operands,
or_contains_operand, or_xor_operands, pow2_exponent, redundant_extension,
rhs_is_all_bits, rhs_is_one, rhs_is_zero, same_value, same_width_value,
select_neg_zero, select_one_zero_pair, select_zero_one_class_pair,
select_zero_one_pair, selected_power_shifts, self_add_shift,
self_compare_result, sext_compare_sources, shared_lattice_pair,
shared_shift_operands, shl_and_commutes, shl_shr_roundtrip_mask,
shr_compare_type, shr_mask_narrow, shr_shl_roundtrip_mask,
sub_addend_cancel, sub_compare_commutes, sub_left_operand,
sub_minuend_cancel, sub_subtrahend_cancel, successor_immediate,
sum_immediates, top_bit_zero_predicate, truncating_extension, truth_valued,
udiv_pow2_shift_amount, umod_pow2_mask_value, union_intersection_pair,
xor_compare_eligible, xor_rhs_pair, xor_shared_pair, zero32_bit_shift,
zero_left_at_width, zero_one_is_not_one, zero_one_is_one,
zero_one_or_one_mask, zero_one_valued, zext_compare_sources
```

The CFG proofs are:

```
all_incoming_test, all_phi_outcomes, boolean_return_arms,
counted_memory_idiom, fixed_byte_fill, follow_empty,
incoming_edge_operands, inverted_boolean_return_arms,
loop_incoming_outcomes, mergeable_phi_edges, named_phi_operands,
named_phi_operands3, private_copy, private_popcount, restrict_copy,
single_entry_bridge, splittable_edge, transparent_loop_edges
```

Target proofs: `arm_bitmask, arm_imm12, large_immediate, lea_immediate,
lea_negative_immediate, mul_short_factor, power_of_two, shift_immediate,
signed_disp20, signed_imm12, signed_imm16, signed_imm32, single_bit,
store_immediate_legal, word_width, zero_immediate`.

Memory proofs: `full_unobserved_overwrite, observable_effect_ordered,
private_frame_exact_store_load, private_frame_slot8,
private_frame_zext32_loads, same_block_forward_available,
same_block_reload_available`.

A proof signature permits source-level bindings; it is not blanket
permission to combine the proof with any constructor or edit. Each recipe is
validated explicitly, and a proof output can only reach an edit through the
recipe's capture flow.

### 1.3 Capture kinds

Match captures come from the matched AIR shape. Draft kinds are only legal in
the memory/register catalogs. Proof-result kinds exist only because a sealed
proof signature declares them, so a rule cannot invent a fact by naming it.

| Group | Kinds |
|---|---|
| Match | `int_type`, `immediate`, `value`, `block`, `edge`, `predicate`, `local`, `branch_arm` |
| Draft | `air_store`, `air_load`, `gpr64` |
| Proof result | `value`, `int_type`, `immediate`, `shift_amount`, `predicate`, `xor_domain`, `xor_adjusted_literal`, `type`, `truth_value`, `zero_one_value`, `block`, `edge`, `taken_predecessor`, `natural_backedge`, `local`, `copy_range`, `fill_range`, `checked_popcount`, `memory_idiom`, `checked_return`, `checked_test`, `branch_arm`, `checked_bridge`, `checked_operands`, `checked_phi_branch`, `checked_loop_test`, `checked_edge_split`, `checked_phi_merge`, `air_store`, `checked_frame_slot8`, `checked_dead_store`, `air_load`, `checked_frame_zext32_slot`, `checked_ordered_reuse`, `checked_load_reuse`, `checked_frame_store_slot`, `checked_store_forward` |

`int_type` is an integer **width** fact: it carries the width of the matched
word. `type` is the typed-result fact: a full `AirType` with its width and
signedness, produced by a proof (for example the narrow AIR type of an
extension pair in `narrow_zext_compare`/`narrow_sext_compare`, or of the masked
and mixed-extension compares) and consumable by a later proof or the rewrite. A rule cannot invent one by naming it; it
must flow from a sealed proof signature.

### 1.4 Structural fragment contracts

A `STRUCTURAL_EXPR` fragment reads the operands of the value it matches instead
of scalar facts. Each entry declares the context the wrapper provides, the
rules it serves and its ordered outputs:

| Section | Context | Outputs | Rules served |
|---|---|---|---|
| `AIR_INTEGER_XOR_RHS_PAIR` | air | `source` | cancel_nested_xor |
| `AIR_INTEGER_CONTAINS_OPERAND` | air | `survivor` | absorb_or_over_and, absorb_and_over_or |
| `AIR_INTEGER_UNION_INTERSECTION_PAIR` | air | `pair_a`, `pair_b` | xor_union_intersection |
| `AIR_INTEGER_COMPLEMENT_PAIR` | air | `edit` | cancel_complement_and, fill_complement_or, fill_complement_xor |
| `AIR_INTEGER_OR_XOR_PAIR` | air | `other` | or_xor_absorb |
| `AIR_INTEGER_AND_NOT_XOR` | air | `first`, `second` | and_not_xor |
| `AIR_INTEGER_OR_DECOMPOSED` | air | `kept` | or_decomposed_redundant |
| `AIR_INTEGER_XOR_XOR_OR` | air | `first`, `second` | xor_xor_or_intersection |
| `AIR_INTEGER_OR_AND_XOR` | air | `first`, `second` | or_and_xor_union |
| `AIR_INTEGER_XOR_AND_XOR` | air | `first`, `second` | xor_and_xor_union |
| `AIR_INTEGER_OR_AND_NOT_XOR` | air | `kept` | or_and_complement_xor |
| `AIR_INTEGER_BITFIELD_EXTRACT` | air | `source`, `slot`, `new_mask` | bitfield_extract_shift_mask |
| `AIR_INTEGER_ICMP_EXTENSION_PAIR` | egraph | `lhs_source`, `rhs_source`, `predicate`, `matched` | narrow_compare_extensions |
| `AIR_INTEGER_ZEXT_COMPARE_SOURCES` | egraph | `lhs_source`, `rhs_source`, `predicate`, `narrow`, `matched` | narrow_zext_compare |
| `AIR_INTEGER_SEXT_COMPARE_SOURCES` | egraph | `lhs_source`, `rhs_source`, `predicate`, `narrow`, `matched` | narrow_sext_compare |
| `AIR_INTEGER_MASKED_COMPARE_TYPE` | egraph | `narrow`, `adjusted` | narrow_masked_compare |
| `AIR_INTEGER_MIXED_EXTENSION_SOURCES` | egraph | `lhs_source`, `rhs_source`, `narrow`, `matched` | narrow_mixed_extension_compare |
| `AIR_INTEGER_SHR_COMPARE_TYPE` | egraph | `narrow`, `adjusted` | narrow_shift_compare |
| `AIR_INTEGER_SEXT_ZEXT_CHAIN_SOURCES` | egraph | `lhs_source`, `rhs_source`, `predicate`, `narrow`, `matched` | narrow_cast_chain_compare |
| `AIR_INTEGER_TRUTH_VALUED` | air | `truth` | cancel_logical_inverse_and, fill_logical_inverse_or, fill_logical_inverse_xor |
| `AIR_INTEGER_LOGICAL_INVERSE_PAIR` | air | - | cancel_logical_inverse_and, fill_logical_inverse_or, fill_logical_inverse_xor |
| `AIR_INTEGER_ZERO_ONE_VALUED` | air | `zero_one` | zero_one_compare_equal, zero_one_compare_not, zero_one_multiply, fold_zero_one_sum_to_or |

Two contexts exist:

- **air**: the wrapper provides `const AirFunction *f` and the matched
  `AirValue` id `outer`. The fragment never mutates the function.
- **egraph**: the wrapper provides `AeGraph *ae`, the matched e-node ids
  `ca`/`cb` and the instruction `aux`. The fragment never mutates the graph.

Outputs are plain C locals initialized to a no-match value: value ids, folded
constants, small decisions or an `AirCc` predicate. A predicate output is a
transformed condition code; the wrapper uses it only after the fragment's
decision output admits. `AIR_INTEGER_ICMP_EXTENSION_PAIR` is the first fragment
to return two value ids plus a predicate, and `AIR_INTEGER_TRUTH_VALUED`
produces the `truth_value` capture that a later fragment in the same arm
consumes. `AIR_INTEGER_ZERO_ONE_VALUED` produces the separate general
`zero_one_value` class.

### 1.5 Generated outputs

The generator writes eight files, plus two optional ones:

```
rewrite_expr.inc      rewrite_cfg.h          rewrite_cfg_optin.h
rewrite_cir_copy.h    rewrite_cir_return.h  rewrite_cir_popcount.h
rewrite_stats.h       rewrite_target.h
```

`rewrite_x64_div_roles.h` is added with `--x64-div-packets` and
`rewrite_frame_reload.h` with `--frame-reload-draft`. Checked snapshots live in
`include/air/bootstrap/` for builds without Python; `--check` compares every
generated file byte for byte and CTest `air_rewrite_bootstrap_current` runs it.
Builds with `AIR_USE_GENERATED_REWRITE_RULES` consume the build-tree copies.

### 1.6 Vector types (HolyC V4I32)

HolyC's `V4I32` is a 16-byte opaque vector value handled by the HolyC
frontend through pointer load/insert operations (`AIWN_HAVE_HOLYC_V4I32`).
AIR has no vector element type in `AirType`: 16-byte values live in memory and
are moved or combined by the `AIR_V128_*` and `AIR_X64_V128_*` opcodes
(`AIR_V128_BIN_MEM`, `AIR_V128_ARITH_MEM`, `AIR_X64_V128_CMP`,
`AIR_X64_V128_MOVEMASK`, `AIR_X64_V128_SHR_BYTES`, `AIR_X64_V128_MOVNTDQ`).
Those are memory or destination forms, not pure scalar SSA expressions, and
both `ae_is_pure_rewritable` and the AIRRules capture kinds (`int_type`,
`type`, `value`, ...) describe scalar words only. AIRRules therefore has no
vector constructors or proofs today: V4I32 is outside the scalar engine's
scope. Adding vector rules would need a vector value kind with lane and mask
semantics, effect-aware memory matching and a lane-level proof provider, none
of which the current DSL has.

## 2. What each reference contributes

| Reference | Conceptual contribution | Where AIR agrees | Where AIR deliberately differs |
|---|---|---|---|
| GCC 16.2.0 [match.pd](https://github.com/gcc-mirror/gcc/blob/78d4ac73dd391005b895a6148cd9831e28e1208b/gcc/match.pd) | Algebraic identities over integer arithmetic, comparisons, conversions, bit tests and min/max; the idea of typed patterns with predicate guards | The identity set and the shape of guarded rewrites; min/max algebra; mask and comparison normalization; extension and truncation composition | AIR is wrapping bit-vector arithmetic with explicit widths, not GENERIC/GIMPLE with undefined overflow. AIR keeps ADD/SUB/MUL wrap semantics and never assumes source-level UB unless a separate policy says so. Unbounded associative/commutative enumeration is not done. Costs and use counts are not in the DSL. |
| Cranelift [ISLE](https://github.com/bytecodealliance/wasmtime/blob/150776ea0b44aca413f97aa259968c9c7da83649/cranelift/codegen/src/opts/arithmetic.isle) | Type-directed scalar widths and conversions, bounded directional rewrites, pure replacement versus action on effectful skeleton instructions | Typed width facts, explicit extension/truncation direction, conservative admission, and keeping an equivalent value from exposing all old operands | AIR rules never delete a producer with effects or traps, and memory rewrites need an explicit effect certificate. AIR does not transplant Wasm traps or Spectre lowering. Memory rules remain inspection-only until alias, escape, volatility and ordering are proved. |
| V8 TurboFan/Turboshaft [machine reducer](https://github.com/v8/v8/blob/880cdcf60abbfb6ca6a48b240750b9e997d1152b/src/compiler/turboshaft/machine-optimization-reducer.h) | Mask motion, branch-condition facts, truth-only contracts, PHI reasoning by predecessor origin | Separate truth-only rule IDs (`move_logical_shift_mask_truth`), exact predecessor-set PHI proofs, and mask-motion identities | AIR does not transplant tagged-object representations, GC/deopt states, JS coercions or epoch-based memory facts. Air booleans are 0/1 words in a W-bit carrier, so bitwise complement is not logical negation. |

Coverage is an inventory, not an import claim. The compiler does not read or
parse any reference file; the pins are provenance for the semantics.

## 3. What we lack

This is the consolidated cannot-express list from the five scalar rule lanes
(arithmetic, bitwise, casts, min/max, select), plus the memory/register limits.
A row is a missing *fact or contract*, not a missing pattern: forcing the
pattern without it would weaken the proof.

| Missing fact or contract | Lane | Exact need | What it would unlock |
|---|---|---|---|
| New-value materialization | bitwise, select | A sealed edit or rewrite constructor that creates one new pure value (for example a `BNOT`) in the same block from an existing operand, with an explicit slot/deadness contract. Today a rewrite may only reuse matched operands and proven values. | Identities whose normal form introduces a new unary op: `x ^ y` as `~(x ~ y)`, reverse De Morgan forms, and `~x & y` normalizations. |
| Range / nonzero provider | arithmetic, casts | A sealed proof returning an interval (or at least a nonzero fact) for a value, consumable by a later proof in the same arm. Known bits are not a range. | `X / X -> 1`, `(X * C) / C -> X`, safe splitting of `(X + C) / N`, and narrow-range compare folds. |
| Single-use / deadness capture | arithmetic, bitwise, casts | A match or proof fact that a producer is used only by the matched value, so a rule can justify replacing or duplicating it. Deadness is currently a C-wrapper guard, never a DSL fact. | `(X * CST) * Y -> (X * Y) * CST` and other rules that would otherwise duplicate a producer. |
| Cost hook for value rewrites | arithmetic | A per-target cost for `expr\|` rewrites. Cost hooks exist only for `target\|` instruction selection. | `X * (2^k + 1) -> (X << k) + X`, which raises the op count unless a multiply is known to be expensive. |
| Type capture | casts | A `type` capture kind carrying a full `AirType` (width and signedness), not just the `int_type` width. It must be bindable from a value or an aux field and consumable by proofs. | The general GCC narrow-comparison case `(T)x cmp (T)y` where the comparison can be expressed at T. |
| `minmax_pair_relation` | min/max | A sealed fact `NE(x,y) iff min(x,y) != max(x,y)`, tying an `NE`/`EQ` selector to the pair it orders. | `select(x!=y,min,max) -> min` and the `x==y` form `-> max` after order normalization. |
| Deeper structural proof | min/max | No new fact: a four-level fragment (the current classifier proves one select at a time). | Clamp idempotence `min(max(min(max(x,a),b),a),b) -> min(max(x,a),b)`. |
| Consumer / re-truncation context | casts | A fact that a value is observed only at n bytes by its single consumer. AIR has no separate truncation node, and the DSL matches one expression, not a use chain. | `(T)(A) +- (T)(B) -> (T)(A +- B)`: AIR ADD/SUB wraps at the carrier width, so the fold is unsound without knowing the result is re-truncated. |
| Trapping / undefined-overflow policy | arithmetic | An explicit per-op definedness/trapping policy to license GCC folds that assume the source avoided UB. | Division-related folds; AIR division by zero traps, so GCC's assumptions cannot be imported silently. |
| FP payload / NaN contract | casts | A ledger decision for bitcast round trips across F32/F64, including NaN payloads and the sign of zero. | Porting `BITCAST_I2F(BITCAST_F2I(x)) -> x` to the e-graph; the block-local pass already does it. |
| Memory effect certificate | memory drafts | A production-grade alias/escape/volatility/ordering proof plus a promotion-aware revalidation after the edit. | Enabling private-frame overwrite elision or reload reuse; the IR proof alone can regress frame promotion. |

### Canonicalization gaps found in the match.pd survey

Equivalent spellings that the optimizer kept distinct, with the rule that was
missing. Rows marked *implemented* are now in the production catalog; the
declined rows are recorded rather than forced, because AIR lacks the fact the
rewrite needs.

| Equivalent spellings | Missed rule | Status |
|---|---|---|
| `x ^ -1` vs `~x` | The e-graph had no complement canonicalization (the block-local RHS dispatch did). | implemented: `xor_all_bits_to_not` |
| `x & 0xff` vs `zext(x,1)` | A low-byte mask and a zero extension were distinct spellings. | implemented: `and_low_mask_to_zext` |
| `x <s y` vs `x <u y` when both operands are known nonnegative | The e-graph kept the signed predicate. | implemented: `signed_compare_nonnegative` |
| `(x + y) - x` vs `y`, and `(x + y) - y`, `(x - y) + y`, `x + (y - x)`, `(x - y) - x` | No operand-cancellation rule between nested add/sub. | implemented: `cancel_add_in_sub`, `cancel_sub_in_add`, `cancel_sub_in_sub` |
| `(x & m) + (y & m)` vs `(x + y) & m` | Only equal when the consumer re-truncates; AIR has no re-truncation context. | declined, recorded |
| `x - (x & y)` vs `x & ~y` | The normal form needs a materialized `BNOT`, which this shape has no contract for. | declined, recorded |
| `(x ^ y) ^ y` vs `x`, `(x | y) & y` vs `y`, `x & -1` vs `x` | The identity exists only in the block-local pass, not the e-graph. | recorded, not duplicated |

Recently closed gaps for context: the `type` capture (a full `AirType`
typed-result fact, consumed by `narrow_zext_compare`/`narrow_sext_compare`),
the multi-output structural fragment with a predicate output (this lane), the min/max pair algebra and arithmetic recipes
that merged from the sibling lanes, the truth-only mask-motion contract, and
the `truth_value` capture with the logical-inversion family (`truth_valued`
and `logical_inverse_pair`), and the general `zero_one_value` class with its
compare, select, add-one and OR-sum consumers (kept separate from
`truth_value`). Every generated block-local expression section
now has an include site, and the differential harness runs both the e-graph
and the block-local pass, asserting each rule's matcher counter when it has
one.

## 4. How to write a rule

This walkthrough follows `narrow_compare_extensions`, a real rule with a
structural e-graph proof, from the reference idea to the harness.

### 4.1 Start from a reference identity and an AIR contract

GCC's [match.pd:8113](https://github.com/gcc-mirror/gcc/blob/78d4ac73dd391005b895a6148cd9831e28e1208b/gcc/match.pd#L8113)
folds `(cmp (convert@0 @00) (convert?@1 @10))`, comparing in the shorter mode
when the conversion's type is available. AIR comparisons always run on the
64-bit carrier, so the AIR form is narrower: drop both extensions only when
each source is provably canonical at the extension width, and normalize signed
order to unsigned when both sources are nonnegative.

### 4.2 Declare the rule

```
rule narrow_compare_extensions
  match expr| icmp_extension_pair(width:int_type, comparison:predicate, lhs:value, rhs:value)
  require icmp_extension_sources(width, comparison, lhs, rhs) as (lhs_source, rhs_source, adjusted)
  rewrite expr| compare_values(width, adjusted, lhs_source, rhs_source)
end
```

The match introduces typed captures. The proof binds three results, and the
rewrite refers to them by name. A reference never redeclares a type.

### 4.3 Register the proof and the constructors

Add `icmp_extension_sources` to `PROOFS` with its ordered kinds
(`int_type, predicate, value, value -> value, value, predicate`), add
`icmp_extension_pair` to `EXPR_MATCH_CONSTRUCTORS`, and extend `lower_expr` to
check the capture flow: every proof input must be a match capture or an
earlier proof output, and every rewrite input must be a capture or a proof
output of the declared kind.

### 4.4 Write the sealed proof

Scalar proofs are emitted from fixed C templates in `compile_rules`; structural
proofs come from `STRUCTURAL_EXPR` entries. This rule's entry declares the
egraph context, its outputs and the rules it serves:

```python
"icmp_extension_pair": {
    "section": "AIR_INTEGER_ICMP_EXTENSION_PAIR",
    "context": "egraph",
    "rules": ("narrow_compare_extensions",),
    "outputs": ("lhs_source", "rhs_source", "predicate", "matched"),
    "body": """... fills the outputs from ae/ca/cb/aux ...""",
},
```

The body reads the graph, checks the extension pair, proves canonicality with
`ae_extension_canonical`, proves nonnegativity with `ae_known_nonnegative`, and
fills `lhs_source`, `rhs_source`, `predicate` and `matched`. It never mutates
the graph.

### 4.5 Write the consumer

In `src/sched.c`, a wrapper declares the output locals, includes the generated
section and copies the outputs out:

```c
static inline int ae_icmp_extension_sources(AeGraph *ae, uint16_t ca, uint16_t cb,
                                            int aux, uint16_t *lhs_source_out,
                                            uint16_t *rhs_source_out,
                                            AirCc *predicate_out) {
  uint16_t lhs_source = AE_NONE, rhs_source = AE_NONE;
  AirCc predicate = AIR_CC_EQ;
  unsigned matched = 0;
#define AIR_INTEGER_ICMP_EXTENSION_PAIR
#include <air/rules/rewrite_expr.inc>
#undef AIR_INTEGER_ICMP_EXTENSION_PAIR
  ...
}
```

The rewrite site in `ae_simplify_and_intern` applies the edit only when the
fragment admits, and re-interns the result through the same simplifier so the
new shape is normalized and deduplicated.

### 4.6 Regenerate and check

```sh
cd compiler
python3 tools/gen_optimizer_rules.py src/rules/optimizer.airrule include/air/bootstrap \
  --x64-div-packets src/rules/drafts/x64-registers.airrule src/rules/drafts/x64-register-cohort.airrule \
  --frame-reload-draft src/rules/drafts/private-frame-load-reuse.airrule
python3 tools/gen_optimizer_rules.py src/rules/optimizer.airrule include/air/bootstrap --check \
  --x64-div-packets src/rules/drafts/x64-registers.airrule src/rules/drafts/x64-register-cohort.airrule \
  --frame-reload-draft src/rules/drafts/private-frame-load-reuse.airrule
```

`--validate` checks the catalog without writing, `--inspect RULE` shows each
binding's origin, and `--explain RULE` shows the arms, the proof chain and the
emitted symbols.

### 4.7 Test it

- **Shape and interpretation fixture** in
  [test_integer_identity_rules.c](../tests/test_integer_identity_rules.c):
  build a real `AirFunction`, interpret before, schedule in
  `AIR_SCHED_MODE_EGRAPH`, interpret after, and assert the surviving shape and
  the predicate. Negative controls must keep the original shape: raw
  non-canonical sources, mixed extension kinds, mismatched widths and source
  types.
- **Differential family** in
  [test_air_rule_differential.c](../tests/test_air_rule_differential.c): add a
  builder family plus entries in `EXPR_RULES`; the harness interprets the
  same random function unscheduled, scheduled with the rule disabled and
  scheduled with it enabled, and shrinks any disagreement.
- **Generator removal variant** in
  [test_optimizer_rule_generator.py](../tests/test_optimizer_rule_generator.py):
  removing the rule must remove exactly its guarded section and stats entry,
  and re-adding it under another name must be rejected as a duplicate recipe.
- Run the focused lane:

```sh
ctest -R 'air_integer|air_rewrite|air_local|air_rule_differential|air_scalar_rule_fuzz'
```

Then run the cross-lane duplicate scan and read the harness markers as
described in [the verification guide](airrules-verification.md).

## 5. Open gaps and roadmap

Short term, in proof-value order:

1. **Type capture** (`type` kind) so the general narrow-comparison fold can
   use the comparison type instead of proving source canonicality.
2. **Range/nonzero provider** shared by arithmetic and casts; it unblocks the
   largest number of declined GCC patterns.
3. **Single-use capture** to let rules, not only C wrappers, justify replacing
   or duplicating a producer.
4. **New-value materialization** for bitwise normal forms that need one new
   unary value.
5. **`minmax_pair_relation`** and the deeper clamp proof for the min/max lane.
6. Keep the differential harness building a shape for every catalog rule.
   Every positive shape now fires at least once (e-graph and block-local
   passes are run on separate copies, so neither pre-simplifies the other's
   shape), and the eight marked near misses are rejected.

Medium term:

- Promote a memory rule from inspection-only to production only with the full
  effect certificate and a promotion-aware post-edit check.
- Give register packets runtime consumers where the allocator actually reads
  the roles, without turning the packet into a general allocation solver.
- Keep extending the differential harnesses rather than adding unproved
  patterns: every new proof family needs a positive shape, a real near miss
  and an interpreter comparison.

Guardrails that do not change:

- The DSL stays closed. A new constructor or proof needs an explicit sealed
  recipe in the generator, never embedded C in the rule source.
- Rules never drop an effectful or trapping producer, never move a volatile
  access, and never assume source-level undefined behavior.
- Target cost and profitability stay in backend hooks, not in the rule source.
- `--check` must stay clean: the bootstrap snapshot is a compatibility
  contract, not a cache.

## 6. Width-source audit

The width a proof reasons about and the width an edit materializes must be the
same fact. This audit covers every proof family and the capture lowering.

| Family / proofs | Width or type fact checked by the proof | Width used by the edit | Verdict |
|---|---|---|---|
| Expression scalar (`int_type`) | The matched value's width, threaded from the match through the proof to the rewrite. | Same capture. Materializing mask/shift edits now consume a proof input `word:type` (a full `AirType`) instead of the raw matched width. | Same source. `check_mask_result_width` is a regression that fails on the old result-vs-operand binding. |
| Extension and cast-chain fragments | Derived inside the fragment from `AeNode` types (`ae_type_width(ae_type(node))`), never from the ICMP result width. | Re-interns the ICMP at its result type with unchanged source ids. | Same source. |
| CFG terminal returns (`boolean_return_arms`, `inverted_boolean_return_arms`) | The comparison is a signed-int compare (optionally through a `_Bool` cast) and each arm returns an exact signed-int literal of the same type. | Returns the original comparison value, or its zero test; no new typed value. | Same value flow, no materialization. |
| CFG joins and PHIs (`incoming_edge_operands`, `named_phi_operands[3]`, `all_phi_outcomes`, `loop_incoming_outcomes`) | Exact predecessor rows: defining block, VSET and value ids, and exact type. | Re-runs the same proof before committing and changes only the terminator. | Same source; the edit revalidates. |
| CFG structural (`follow_empty`, `transparent_loop_edges`, `single_entry_bridge`, `splittable_edge`, `mergeable_phi_edges`) | Block and edge identity only; no width. | Same block/edge ids. | Not width-sensitive. |
| CFG byte work (`private_copy`, `restrict_copy`, `fixed_byte_fill`, `private_popcount`) | Exact bounded loop, element width, count and no live-out induction state; the sealed range is a proof output. | Consumes the proof's range to replace the loop with one bulk operation. | Same source (proof-produced range). |
| Memory (`private_frame_slot8`, `private_frame_zext32_loads`, `same_block_reload_available`, `private_frame_exact_store_load`, `same_block_forward_available`) | Exact access mode, slot containment, width, result type and distance. | The production consumer requires `entry->width == width` and `entry->type == type` before calling the predicates, and re-proves the exact pair and offset. | Same source; mismatch is rejected before the proof runs. |
| Memory ordering (`observable_effect_ordered`, `full_unobserved_overwrite`) | Ordering and full-overwrite facts. | Inspection-only drafts. | No runtime edit. |
| Target lowering (`target\|`) | Immediate and width domains are sealed proof outputs (`word_width`, `signed_imm12`, `arm_bitmask`, `shift_immediate`, ...). | The backend hook receives the same immediate and width from the matched instruction; a target rule produces a decision, not a value. | Same source; no materialization. |
| Register packets (`gpr64`) | Fixed physical-register roles at one instruction-expansion boundary. `gpr64` is a 64-bit GPR and the packet fixes the tied and excluded aliases. | `rewrite_x64_div_roles.h` supplies the same RAX/RDX roles to the existing 64-bit divide staging. | Same width (one 64-bit word); there is no second width to confuse. |
| Memory drafts (`air_store`, `air_load`) | Access mode, width, result type and slot containment are proof inputs; the drafts are inspection-only. | No runtime edit; the two predicates used by frame reload are covered by the memory row above. | No edit width. |
| Vector / lane facts (`V4I32`) | HolyC vectors | A vector value kind with lane and mask semantics plus effect-aware memory matching: `AirType` has no vector element type, and the `AIR_V128_*` opcodes are memory or destination forms, not pure scalar SSA. | Any lane-level AIRRules rewrite; documented as out of the scalar engine's scope in section 1.6. |
| Generated capture lowering (`Captures.bind`/`ref`) | Exact kind equality between declared and expected (`int_type`, `type`, `immediate`, `value`, ...); proof inputs must be match captures or earlier proof outputs; rewrite inputs must be captures or proof outputs. | n/a | A width of one kind cannot be passed where another is expected. The only remaining freedom is which IR field the C matcher binds, which is why materializing edits consume a proof-produced `word:type`. |

The class that started this audit - a proof run at the ICMP result width while the
edit materialized at the operand width - was found in six proofs
(`mask_compare_or`, `mask_compare_and`, `shl_and_commutes`, `shr_mask_narrow`,
`masked_compare_type`, `shr_compare_type`) and fixed. The two mask rules now
take the word type as a proof input, so the generator's capture check rejects
an edit that tries to use a different type.
