#!/usr/bin/env python3
"""Compile typed AIR optimizer rules into ordinary C adapters."""
from __future__ import annotations

import argparse
import difflib
import re
import sys
from dataclasses import dataclass
from pathlib import Path

IDENT = r"[a-z][a-z0-9_]{0,62}"
TERM = re.compile(rf"({IDENT})\(([^()]*)\)")
CAPTURE = re.compile(rf"({IDENT})([?*+]?)(?::({IDENT}))?")
# Positional capture repetition. The empty marker is the ordinary single
# capture every sealed recipe uses; the others are grammar-level today and
# need a sealed recipe that explicitly opts in before C can be generated.
REPEAT = {"": "one", "?": "optional", "*": "zero_or_more", "+": "one_or_more"}
OUTPUTS = ("rewrite_expr.inc", "rewrite_cfg.h", "rewrite_cfg_optin.h", "rewrite_cir_copy.h",
           "rewrite_cir_return.h", "rewrite_stats.h", "rewrite_target.h",
           "rewrite_cir_popcount.h")
# Sanity bound on the canonical rule source, not a consumer limit: the
# generator parses the whole text into Python objects and emits ordinary C
# headers.  It exists to catch a runaway input, and fails loudly rather than
# truncating.  Keep generous headroom over the current ~38 KiB.
MAX_RULE_SOURCE = 64 * 1024


class RuleError(ValueError):
    """Invalid source, not a generator failure."""


@dataclass(frozen=True)
class Arg:
    name: str
    kind: str | None
    repeat: str = "one"  # one, optional, zero_or_more or one_or_more


@dataclass(frozen=True)
class Term:
    name: str
    args: tuple[Arg, ...]
    line: int

    def spelling(self) -> str:
        """Canonical source form for expected-shape diagnostics."""
        return f"{self.name}({', '.join(spell_arg(a) for a in self.args)})"


def spell_arg(arg: Arg) -> str:
    marker = {"one": "", "optional": "?", "zero_or_more": "*", "one_or_more": "+"}[arg.repeat]
    return arg.name + marker + (f":{arg.kind}" if arg.kind is not None else "")


@dataclass(frozen=True)
class Arm:
    """One ordered alternative: its own pattern, guards and edit."""
    pattern: Term
    proofs: tuple["ProofCall", ...]
    replacement: Term


@dataclass(frozen=True)
class ProofSignature:
    category: str
    inputs: tuple[str, ...]
    outputs: tuple[str, ...] = ()


# A signature permits source-level bindings, not a runtime call. A recipe
# still chooses an explicit proof/commit implementation and checks that the
# bound operands and result are the ones its edit is allowed to use.
PROOFS = {
    "same_value": ProofSignature("expr", ("value", "value")),
    "complement_pair": ProofSignature("expr", ("int_type", "value", "value")),
    "union_intersection_pair": ProofSignature("expr", ("int_type", "value", "value")),
    "xor_rhs_pair": ProofSignature("expr", ("int_type", "value", "value"), ("value",)),
    "and_contains_operand": ProofSignature("expr", ("int_type", "value", "value")),
    "or_contains_operand": ProofSignature("expr", ("int_type", "value", "value")),
    "xor_shared_pair": ProofSignature("expr", ("int_type", "value", "value"), ("value",)),
    "not_xor_shared_pair": ProofSignature(
        "expr", ("int_type", "value", "value"), ("value", "value")),
    "decomposition_redundant": ProofSignature(
        "expr", ("int_type", "value", "value"), ("value",)),
    "shared_lattice_pair": ProofSignature(
        "expr", ("int_type", "value", "value"), ("value", "value")),
    "and_complement_xor_pair": ProofSignature(
        "expr", ("int_type", "value", "value"), ("value",)),
    "bitfield_extract_pair": ProofSignature(
        "expr", ("int_type", "value", "immediate", "immediate"),
        ("value", "value", "immediate")),
    "pow2_exponent": ProofSignature("expr", ("int_type", "immediate"), ("shift_amount",)),
    "sum_immediates": ProofSignature("expr", ("int_type", "immediate", "immediate"), ("immediate",)),
    "xor_compare_eligible": ProofSignature("expr", ("int_type", "predicate"), ("xor_domain",)),
    "compact_xor_compare": ProofSignature("expr", ("xor_domain", "immediate", "immediate"),
                                          ("xor_adjusted_literal",)),
    "merge_compact_masks": ProofSignature(
        "expr", ("int_type", "immediate", "immediate", "immediate", "immediate"),
        ("immediate", "immediate")),
    "covers_word": ProofSignature("expr", ("int_type", "immediate", "immediate")),
    "compact_mask_union": ProofSignature("expr", ("int_type", "immediate", "immediate"), ("immediate",)),
    "compact_mask_difference": ProofSignature(
        "expr", ("int_type", "immediate", "immediate"), ("immediate",)),
    "selected_power_shifts": ProofSignature(
        "expr", ("int_type", "immediate", "immediate"), ("shift_amount", "shift_amount")),
    "one_hot_compare_predicate": ProofSignature(
        "expr", ("int_type", "predicate", "immediate", "immediate"), ("predicate",)),
    "compact_shifted_mask": ProofSignature(
        "expr", ("int_type", "predicate", "immediate", "immediate", "immediate"),
        ("immediate", "immediate")),
    "compact_truth_shifted_mask": ProofSignature(
        "expr", ("int_type", "immediate", "immediate"), ("immediate",)),
    "top_bit_zero_predicate": ProofSignature(
        "expr", ("int_type", "predicate", "immediate", "immediate"), ("predicate",)),
    "zero32_bit_shift": ProofSignature(
        "expr", ("int_type", "predicate", "immediate", "immediate", "immediate"), ("shift_amount",)),
    "nar_compare_result": ProofSignature(
        "expr", ("int_type", "predicate", "immediate"), ("immediate",)),
    "bit_select_mask_pair": ProofSignature(
        "expr", ("int_type", "value", "value", "immediate")),
    "double_unary_self": ProofSignature(
        "expr", ("int_type", "value")),
    "demorgan_pair": ProofSignature(
        "expr", ("int_type", "value", "value")),
    "redundant_extension": ProofSignature(
        "expr", ("int_type", "value", "immediate", "immediate")),
    "matching_extension_pair": ProofSignature(
        "expr", ("int_type", "immediate", "immediate"), ("immediate",)),
    "truncating_extension": ProofSignature(
        "expr", ("int_type", "immediate", "immediate")),
    "boolean_extension": ProofSignature(
        "expr", ("int_type", "immediate")),
    "icmp_extension_sources": ProofSignature(
        "expr", ("int_type", "predicate", "value", "value"),
        ("value", "value", "predicate")),
    "zext_compare_sources": ProofSignature(
        "expr", ("int_type", "immediate", "predicate"),
        ("value", "value", "predicate", "type")),
    "sext_compare_sources": ProofSignature(
        "expr", ("int_type", "immediate", "predicate"),
        ("value", "value", "predicate", "type")),
    "masked_compare_type": ProofSignature(
        "expr", ("int_type", "immediate", "predicate"),
        ("type", "predicate")),
    "mixed_extension_sources": ProofSignature(
        "expr", ("int_type", "immediate", "predicate"),
        ("value", "value", "type")),
    "shr_compare_type": ProofSignature(
        "expr", ("int_type", "immediate", "predicate"), ("type", "predicate")),
    "cast_chain_compare_sources": ProofSignature(
        "expr", ("int_type", "immediate", "immediate", "predicate"),
        ("value", "value", "predicate", "type")),
    "mask_compare_or": ProofSignature(
        "expr", ("type", "predicate", "immediate", "immediate"),
        ("immediate", "immediate", "type")),
    "mask_compare_and": ProofSignature(
        "expr", ("type", "predicate", "immediate", "immediate"),
        ("immediate", "immediate", "type")),
    "shl_and_commutes": ProofSignature(
        "expr", ("type", "predicate", "immediate", "immediate", "immediate"),
        ("type", "immediate", "immediate")),
    "shr_mask_narrow": ProofSignature(
        "expr", ("type", "immediate", "immediate"), ("type", "immediate")),
    "shr_shl_roundtrip_mask": ProofSignature(
        "expr", ("int_type", "immediate"), ("type", "immediate")),
    "shl_shr_roundtrip_mask": ProofSignature(
        "expr", ("int_type", "immediate"), ("type", "immediate")),
    "mask_shift_chain_mask": ProofSignature(
        "expr", ("int_type", "immediate", "immediate"), ("type", "immediate")),
    "add_compare_commutes": ProofSignature(
        "expr", ("int_type", "predicate", "immediate", "immediate"), ("immediate",)),
    "sub_compare_commutes": ProofSignature(
        "expr", ("int_type", "predicate", "immediate", "immediate"), ("immediate",)),
    "combined_shift_amount": ProofSignature(
        "expr", ("int_type", "immediate", "immediate"), ("shift_amount",)),
    "udiv_pow2_shift_amount": ProofSignature(
        "expr", ("int_type", "immediate"), ("shift_amount",)),
    "umod_pow2_mask_value": ProofSignature(
        "expr", ("int_type", "immediate"), ("immediate",)),
    "self_compare_result": ProofSignature(
        "expr", ("int_type", "predicate", "value", "value"), ("immediate",)),
    # Arithmetic reassociation/cancellation/factoring facts. Each one reads
    # already-evaluated value operands at the matched integer width and only
    # exposes identities the edit may consume.
    "self_add_shift": ProofSignature(
        "expr", ("int_type", "value", "value"), ("shift_amount",)),
    "add_contains_operand": ProofSignature(
        "expr", ("int_type", "value", "value"), ("value",)),
    "sub_left_operand": ProofSignature(
        "expr", ("int_type", "value", "value"), ("value",)),
    "common_addend_residuals": ProofSignature(
        "expr", ("int_type", "value", "value"), ("value", "value")),
    "common_minuend_residuals": ProofSignature(
        "expr", ("int_type", "value", "value"), ("value", "value")),
    "negated_operand_pair": ProofSignature(
        "expr", ("int_type", "value", "value"), ("value", "value")),
    "negated_operand": ProofSignature(
        "expr", ("int_type", "value"), ("value",)),
    "difference_immediates": ProofSignature(
        "expr", ("int_type", "immediate", "immediate"), ("immediate",)),
    "successor_immediate": ProofSignature(
        "expr", ("int_type", "immediate"), ("immediate",)),
    "predecessor_immediate": ProofSignature(
        "expr", ("int_type", "immediate"), ("immediate",)),
    "double_negated_pair": ProofSignature(
        "expr", ("int_type", "value", "value"), ("value", "value")),
    "shared_shift_operands": ProofSignature(
        "expr", ("int_type", "value", "value"), ("value", "value", "shift_amount")),
    # Operand cancellation between an outer add/sub and one operand of an
    # inner add/sub. Each returns the surviving value; the recipe rechecks it.
    "sub_addend_cancel": ProofSignature(
        "expr", ("int_type", "value", "value"), ("value",)),
    "sub_subtrahend_cancel": ProofSignature(
        "expr", ("int_type", "value", "value"), ("value",)),
    "sub_minuend_cancel": ProofSignature(
        "expr", ("int_type", "value", "value"), ("value",)),
    "complement_successor": ProofSignature(
        "expr", ("int_type", "value", "immediate")),
    "negation_predecessor": ProofSignature(
        "expr", ("int_type", "value", "immediate")),
    "and_or_operands": ProofSignature(
        "expr", ("int_type", "value", "value"), ("value", "value")),
    "or_and_operands": ProofSignature(
        "expr", ("int_type", "value", "value"), ("value", "value")),
    "and_xor_operands": ProofSignature(
        "expr", ("int_type", "value", "value"), ("value", "value")),
    "or_xor_operands": ProofSignature(
        "expr", ("int_type", "value", "value"), ("value", "value")),
    "double_complement_operands": ProofSignature(
        "expr", ("int_type", "value", "value")),
    "low_byte_extension": ProofSignature(
        "expr", ("int_type", "immediate"), ("immediate",)),
    "nonnegative_compare_predicate": ProofSignature(
        "expr", ("int_type", "predicate", "value", "value"), ("predicate",)),
    "minmax_select_pair": ProofSignature(
        "expr", ("int_type", "value", "value"), ("value", "value")),
    "select_neg_zero": ProofSignature(
        "expr", ("int_type", "predicate", "value", "immediate"), ("value",)),
    "negate_compare_literal": ProofSignature(
        "expr", ("int_type", "predicate", "immediate"), ("immediate",)),
    "complement_zero_compare": ProofSignature(
        "expr", ("int_type", "predicate", "immediate"), ("immediate",)),
    "boolean_one_predicate": ProofSignature(
        "expr", ("int_type", "predicate", "immediate")),
    "select_zero_one_pair": ProofSignature(
        "expr", ("int_type", "immediate", "immediate")),
    "select_one_zero_pair": ProofSignature(
        "expr", ("int_type", "immediate", "immediate"), ("predicate",)),
    "boolean_xor_mask": ProofSignature(
        "expr", ("int_type", "immediate")),
    "mask_one_nonzero_predicate": ProofSignature(
        "expr", ("int_type", "predicate", "immediate")),
    "minmax_absorbed": ProofSignature(
        "expr", ("int_type", "value", "value"), ("value",)),
    "minmax_bound_dominance": ProofSignature(
        "expr", ("int_type", "value", "value"), ("value",)),
    "minmax_order_compare": ProofSignature(
        "expr", ("int_type", "predicate", "value", "value"),
        ("predicate", "value", "value")),
    "neg_pair_cancels": ProofSignature(
        "expr", ("int_type", "value", "value")),
    "truth_valued": ProofSignature("expr", ("value",), ("truth_value",)),
    "logical_inverse_pair": ProofSignature("expr", ("truth_value", "value")),
    "zero_one_valued": ProofSignature("expr", ("value",), ("zero_one_value",)),
    "zero_one_is_one": ProofSignature("expr", ("predicate", "immediate")),
    "zero_one_is_not_one": ProofSignature("expr", ("predicate", "immediate")),
    "select_zero_one_class_pair": ProofSignature(
        "expr", ("int_type", "immediate", "immediate")),
    "add_one_compare_keep": ProofSignature(
        "expr", ("int_type", "predicate", "immediate")),
    "add_one_compare_negate": ProofSignature(
        "expr", ("int_type", "predicate", "immediate")),
    "one_minus_zero_one": ProofSignature("expr", ("int_type", "immediate")),
    "zero_one_or_one_mask": ProofSignature("expr", ("int_type", "immediate")),
    "follow_empty": ProofSignature("cfg", ("block",), ("block",)),
    "transparent_loop_edges": ProofSignature("cfg", ("edge", "block", "value"),
                                              ("taken_predecessor", "natural_backedge")),
    "private_copy": ProofSignature("cfg", ("block", "local", "local", "local"), ("copy_range",)),
    "restrict_copy": ProofSignature("cfg", ("block",), ("copy_range",)),
    "fixed_byte_fill": ProofSignature("cfg", ("block",), ("fill_range",)),
    "private_popcount": ProofSignature("cfg", ("block", "local", "local"),
                                      ("checked_popcount",)),
    "counted_memory_idiom": ProofSignature("cfg", ("block",), ("memory_idiom",)),
    "boolean_return_arms": ProofSignature("cfg", ("block", "block", "block", "value"),
                                          ("checked_return",)),
    "inverted_boolean_return_arms": ProofSignature("cfg", ("block", "block", "block", "value"),
                                                   ("checked_return",)),
    "all_incoming_test": ProofSignature("cfg", ("block", "value"), ("checked_test",)),
    "single_entry_bridge": ProofSignature("cfg", ("block", "branch_arm", "block", "block"),
                                          ("checked_bridge",)),
    "incoming_edge_operands": ProofSignature("cfg", ("block", "value"), ("checked_operands",)),
    "all_phi_outcomes": ProofSignature("cfg", ("checked_operands", "value", "value"),
                                      ("checked_phi_branch",)),
    "named_phi_operands": ProofSignature("cfg", ("checked_operands", "block", "block"),
                                        ("value", "value")),
    "named_phi_operands3": ProofSignature(
        "cfg", ("checked_operands", "block", "block", "block"),
        ("value", "value", "value")),
    "loop_incoming_outcomes": ProofSignature(
        "cfg", ("block", "value", "value", "value"), ("checked_loop_test",)),
    "splittable_edge": ProofSignature("cfg", ("block", "block"),
                                      ("checked_edge_split",)),
    "mergeable_phi_edges": ProofSignature(
        "cfg", ("block", "value", "block", "block"), ("checked_phi_merge",)),
}


# These spellings are available only in the read-only memory draft. They
# name trusted proof obligations, not runnable predicates or new optimizer
# capabilities. Keep them out of the production proof catalog and C emitter.
MEMORY_PROOFS = {
    "private_frame_slot8": ProofSignature("mem", ("block", "air_store", "air_store"),
                                          ("checked_frame_slot8",)),
    "full_unobserved_overwrite": ProofSignature(
        "mem", ("checked_frame_slot8", "air_store", "air_store"), ("checked_dead_store",)),
    "private_frame_zext32_loads": ProofSignature(
        "mem", ("block", "air_load", "air_load"), ("checked_frame_zext32_slot",)),
    "observable_effect_ordered": ProofSignature(
        "mem", ("checked_frame_zext32_slot", "air_load", "air_load"),
        ("checked_ordered_reuse",)),
    "same_block_reload_available": ProofSignature(
        "mem", ("checked_frame_zext32_slot", "air_load", "air_load"), ("checked_load_reuse",)),
    "private_frame_exact_store_load": ProofSignature(
        "mem", ("block", "air_store", "air_load"), ("checked_frame_store_slot",)),
    "same_block_forward_available": ProofSignature(
        "mem", ("checked_frame_store_slot", "air_store", "air_load"),
        ("checked_store_forward",)),
}

# Target-lowering facts. These are pure scalar decisions (immediate forms,
# word widths); the backend keeps availability and profitability hooks.
TARGET_PROOFS = {
    "lea_immediate": ProofSignature("target", ("immediate",)),
    "lea_negative_immediate": ProofSignature("target", ("immediate",)),
    "word_width": ProofSignature("target", ("int_type",)),
    "zero_immediate": ProofSignature("target", ("immediate",)),
    "store_immediate_legal": ProofSignature("target", ("immediate", "immediate")),
    "shift_immediate": ProofSignature("target", ("immediate",)),
    "arm_imm12": ProofSignature("target", ("immediate",)),
    "arm_bitmask": ProofSignature("target", ("immediate",)),
    "single_bit": ProofSignature("target", ("immediate",)),
    "signed_imm12": ProofSignature("target", ("immediate",)),
    "mul_short_factor": ProofSignature("target", ("immediate",)),
    "signed_imm16": ProofSignature("target", ("immediate",)),
    "signed_imm32": ProofSignature("target", ("immediate",)),
    "signed_disp20": ProofSignature("target", ("immediate",)),
    "large_immediate": ProofSignature("target", ("immediate",)),
    "power_of_two": ProofSignature("target", ("immediate",)),
}


# Host dispatch supplies the advertised literal/width fact before this
# generated case is entered. Only mathematically fixed pure cases are
# admitted by this family; the source cannot choose an unsafe replacement.
FIXED_EXPR = {
    "and_same": ("AND", {"same_width_value": "keep_lhs"}),
    "or_same": ("OR", {"same_width_value": "keep_lhs"}),
    "zero_left_shl": ("SHL", {"zero_left_at_width": "zero"}),
    "zero_left_shr": ("SHR", {"zero_left_at_width": "zero"}),
    "zero_left_sar": ("SAR", {"zero_left_at_width": "zero"}),
    "zero_left_sub": ("SUB", {"zero_left_at_width": "negate_rhs"}),
    "add_rhs": ("ADD", {"rhs_is_zero": "keep_lhs"}),
    "sub_rhs": ("SUB", {"rhs_is_zero": "keep_lhs"}),
    "or_rhs": ("OR", {"rhs_is_zero": "keep_lhs", "rhs_is_all_bits": "all_bits"}),
    "xor_rhs": ("XOR", {"rhs_is_zero": "keep_lhs", "rhs_is_all_bits": "bit_not_lhs"}),
    "shl_rhs": ("SHL", {"rhs_is_zero": "keep_lhs"}),
    "shr_rhs": ("SHR", {"rhs_is_zero": "keep_lhs"}),
    "sar_rhs": ("SAR", {"rhs_is_zero": "keep_lhs"}),
    "mul_rhs": ("MUL", {"rhs_is_zero": "zero", "rhs_is_one": "keep_lhs",
                        "rhs_is_all_bits": "negate_lhs"}),
    "and_rhs": ("AND", {"rhs_is_zero": "zero", "rhs_is_all_bits": "keep_lhs"}),
    "udiv_one": ("UDIV", {"rhs_is_one": "keep_lhs"}),
    "sdiv_one": ("SDIV", {"rhs_is_one": "keep_lhs"}),
    "umod_one": ("UMOD", {"rhs_is_one": "zero"}),
    "smod_one": ("SMOD", {"rhs_is_one": "zero"}),
    "umulhi_one": ("UMULHI", {"rhs_is_one": "zero"}),
    "umulhi_zero": ("UMULHI", {"rhs_is_zero": "zero"}),
}
FIXED_GUARDS = {
    "same_width_value": (("int_type", "value", "value"), "AIR_INTEGER_EQUAL_CASES"),
    "zero_left_at_width": (("int_type", "immediate", "value"), "AIR_INTEGER_ZERO_LHS_CASES"),
    "rhs_is_zero": (("int_type", "value", "immediate"), "AIR_INTEGER_RHS_ZERO_CASES"),
    "rhs_is_one": (("int_type", "value", "immediate"), "AIR_INTEGER_RHS_ONE_CASES"),
    "rhs_is_all_bits": (("int_type", "value", "immediate"), "AIR_INTEGER_RHS_ALL_BITS_CASES"),
}
for name, (kinds, _) in FIXED_GUARDS.items():
    PROOFS[name] = ProofSignature("expr", kinds)


# Capture types the grammar knows about. Match kinds are structural AIR
# identities; proof kinds are sealed fact results. Keeping one registry lets
# an unknown spelling get a precise diagnostic instead of a generic type
# mismatch deep inside a recipe.
MATCH_KINDS = ("int_type", "type", "immediate", "value", "block", "edge",
               "predicate", "local", "branch_arm")
DRAFT_KINDS = ("air_store", "air_load", "gpr64")
PROOF_KINDS = tuple(dict.fromkeys(
    kind for signature in (*PROOFS.values(), *MEMORY_PROOFS.values())
    for kind in (*signature.inputs, *signature.outputs)))
KINDS = MATCH_KINDS + DRAFT_KINDS + PROOF_KINDS


# Constructors each sealed lowering path knows. Used only to turn an unknown
# name into a closest-match hint; the lowerers still enforce the real contract.
MINMAX_PAIR = ("minmax_pair_add", "minmax_pair_and", "minmax_pair_or",
               "minmax_pair_xor", "minmax_pair_mul", "minmax_pair_eq",
               "minmax_pair_ne")
EXPR_MATCH_CONSTRUCTORS = tuple(FIXED_EXPR) + (
    "sub", "xor", "mul", "nested_add", "and_mask_equalities", "or_masked_word",
    "union_masked_words", "xor_masked_words", "udiv_selected_literals",
    "one_hot_literal_compare", "logical_shift_mask_compare", "masked_zero_compare",
    "zero32_mask_compare", "xor_literal_compare", "compare_nar",
    "bit_select", "double_neg", "double_not", "demorgan_and", "demorgan_or",
    "nested_zext", "nested_sext", "nested_shl", "nested_shr", "nested_sar", "zext_and_pair", "zext_or_pair", "zext_xor_pair", "sext_and_pair", "sext_or_pair", "sext_xor_pair", "udiv_pow2", "umod_pow2", "self_compare", *MINMAX_PAIR, "select_neg_zero", "negate_literal_compare", "not_zero_compare", "boolean_one_equality", "select_zero_one", "select_one_zero", "boolean_xor_one", "mask_one_nonzero_compare", "minmax_absorb", "minmax_bound_pair", "minmax_order_pair", "minmax_neg_pair", "or_xor", "and_not_xor", "or_decomposed", "xor_xor_or", "or_of_and_xor", "xor_and_xor", "or_and_not_xor", "bitfield_extract", "add_self", "sub_self_add", "sub_self_sub", "sub_sums_common", "sub_diffs_common", "add_neg", "sub_double_neg", "sub_neg", "factored_mul_add", "factored_mul_sub", "mul_plus_self", "mul_minus_self", "mul_double_neg", "shl_sub_factor", "shl_add_factor", "nested_zext_sext", "nested_sext_zext", "boolean_ext", "icmp_extension_pair", "logical_inverse_and", "logical_inverse_or", "logical_inverse_xor", "zero_one_compare_equal", "zero_one_compare_not", "zero_one_multiply", "select_zero_one_value", "zero_one_add_one_keep", "zero_one_add_one_negate", "zero_one_or_sum", "zero_one_xor_one", "zero_one_one_minus", "zero_one_or_one", "zext_pair_compare", "sext_pair_compare", "masked_pair_compare", "mixed_extension_pair_compare", "shr_pair_compare", "sext_zext_chain_pair", "and_mask_compare", "or_mask_literal_compare", "shl_masked_compare", "shr_mask_compare", "shr_shl_pair", "shl_shr_pair", "shl_and_shr_chain", "add_literal_compare", "sub_literal_compare", "sub_addend", "sub_subtrahend", "sub_minuend", "add_complement", "complement_plus_one", "neg_minus_one", "and_or_sum", "or_and_difference", "and_xor_sum", "or_xor_difference", "double_complement_xor", "xor_all_bits", "and_low_mask", "signed_compare")
CFG_MATCH_CONSTRUCTORS = ("jump", "taken", "repeated_test", "bridge_branch", "phi_slot_read",
                          "phi_literal_branch", "byte_loop", "memory_loop", "restrict_byte_loop",
                          "byte_fill_loop", "terminal_branch", "popcount_loop")

# Rewrites that materialize immediates at a word width. Their width argument
# must be a `type` capture the proof consumed, never a raw matched width: that
# keeps one width source between proof and edit.
MATERIALIZING_REWRITES = frozenset(("or_mask_compare", "and_mask_compare_fold"))

# Extension-hoisting arms: match constructor -> (extension op, outer bitwise
# op, generated macro, rule name for the matcher counter). The consumer keeps
# the matched outer opcode and replaces the pair of equal-width extensions by
# one extension of that op on their already-evaluated sources.
EXTENSION_PAIR_MATCH = {
    "zext_and_pair": ("zext", "and", "AIR_INTEGER_ZEXT_AND_PAIR", "hoist_zext_and"),
    "zext_or_pair": ("zext", "or", "AIR_INTEGER_ZEXT_OR_PAIR", "hoist_zext_or"),
    "zext_xor_pair": ("zext", "xor", "AIR_INTEGER_ZEXT_XOR_PAIR", "hoist_zext_xor"),
    "sext_and_pair": ("sext", "and", "AIR_INTEGER_SEXT_AND_PAIR", "hoist_sext_and"),
    "sext_or_pair": ("sext", "or", "AIR_INTEGER_SEXT_OR_PAIR", "hoist_sext_or"),
    "sext_xor_pair": ("sext", "xor", "AIR_INTEGER_SEXT_XOR_PAIR", "hoist_sext_xor"),
}


@dataclass(frozen=True)
class ProofCall:
    name: str
    line: int
    signature: ProofSignature
    inputs: tuple[Arg, ...]
    outputs: tuple[Arg, ...]

    @property
    def args(self) -> tuple[Arg, ...]:
        """Normalized legacy view for existing lowerers."""
        return self.inputs + self.outputs

    def bind(self, captures: Captures) -> tuple[tuple[str, ...], tuple[str, ...]]:
        refs = tuple(captures.ref(a, k, self.line) for a, k in zip(self.inputs, self.signature.inputs))
        outputs = tuple(captures.bind(a, k, self.line)
                        for a, k in zip(self.outputs, self.signature.outputs))
        return refs, outputs


@dataclass(frozen=True)
class Rule:
    name: str
    line: int
    category: str
    pattern: Term
    proofs: tuple[ProofCall, ...]
    replacement: Term
    alternatives: tuple[Arm, ...] = ()

    @property
    def require(self) -> ProofCall:
        """Legacy single-proof recipes must never silently drop another proof."""
        if len(self.proofs) != 1:
            fail(self.proofs[1].line, "this recipe supports only one require clause")
        return self.proofs[0]

    @property
    def arms(self) -> tuple[Arm, ...]:
        """The primary arm followed by every ordered alternative."""
        return (Arm(self.pattern, self.proofs, self.replacement),) + self.alternatives

    def with_arm(self, arm: Arm) -> "Rule":
        """A single-arm view for the existing sealed lowerers."""
        return Rule(self.name, self.line, self.category, arm.pattern, arm.proofs, arm.replacement)


def fail(line: int, msg: str) -> None:
    raise RuleError(f"line {line}: {msg}")


def suggest(name: str, options) -> str:
    """A closest-match hint for an unknown constructor/proof/kind name."""
    close = difflib.get_close_matches(name, sorted(set(options)), n=1)
    return f" (did you mean '{close[0]}'?)" if close else ""


def kind_note(declared: str | None) -> str:
    """Explain an unknown capture type without hiding the expected one."""
    if declared is None or declared in KINDS:
        return ""
    close = difflib.get_close_matches(declared, KINDS, n=1)
    if close:
        return f" (unknown capture type '{declared}'; did you mean '{close[0]}'?)"
    return f" (unknown capture type '{declared}'; known kinds: {', '.join(KINDS)})"


def term(text: str, line: int) -> Term:
    m = TERM.fullmatch(text)
    if not m:
        fail(line, f"expected a sealed constructor or predicate with parentheses, got '{text.strip()}'")
    args = []
    for spelling in m[2].split(","):
        a = CAPTURE.fullmatch(spelling.strip())
        if not a:
            fail(line, f"invalid typed capture or reference '{spelling.strip()}' "
                       "(expected name, name:type, name?:type, name*:type or name+:type)")
        args.append(Arg(a[1], a[3], REPEAT[a[2]]))
    check_arg_order(args, line)
    return Term(m[1], tuple(args), line)


def check_arg_order(args: list[Arg], line: int) -> None:
    """Required captures precede optional ones; at most one repeated tail."""
    seen_flexible = None
    repeated = None
    for arg in args:
        if arg.repeat != "one" and seen_flexible is None:
            seen_flexible = arg
        elif arg.repeat == "one" and seen_flexible is not None:
            fail(line, f"capture {arg.name} is required after {seen_flexible.repeat} "
                       f"capture {seen_flexible.name}; flexible captures must be trailing")
        if arg.repeat in ("zero_or_more", "one_or_more"):
            if repeated is not None:
                fail(line, f"repeated capture {arg.name} follows repeated capture {repeated.name}")
            repeated = arg
            if arg is not args[-1]:
                fail(line, f"repeated capture {arg.name} must be the last argument")


def proof_call(text: str, line: int, category: str) -> ProofCall:
    alias = re.fullmatch(
        rf"(.+?)\s+as\s+({IDENT}|\(\s*{IDENT}(?:\s*,\s*{IDENT})+\s*\))", text)
    call = term(alias[1] if alias else text, line)
    registry = (MEMORY_PROOFS if category == "mem" else
                TARGET_PROOFS if category == "target" else PROOFS)
    signature = registry.get(call.name)
    if signature is None:
        fail(line, f"unknown sealed proof: {call.name}{suggest(call.name, registry)}")
    if signature.category != category:
        fail(line, f"proof {call.name} requires category {signature.category}")
    n_in, n_out = len(signature.inputs), len(signature.outputs)
    if alias:
        names = alias[2]
        if names.startswith("("):
            names = tuple(name.strip() for name in names[1:-1].split(","))
            if len(names) != n_out:
                fail(line, f"'{call.name}(...) as (...)' requires {n_out} output name(s)")
        else:
            if n_out != 1:
                fail(line, "'as' requires a proof with exactly one output")
            names = (names,)
        if len(call.args) != n_in:
            fail(line, f"'{call.name}(...) as' takes {n_in} input reference(s) and no in-call output")
        outputs = tuple(Arg(name, kind) for name, kind in zip(names, signature.outputs))
    else:
        require_form(call, call.name, n_in + n_out)
        outputs = call.args[n_in:]
        for arg, kind in zip(outputs, signature.outputs):
            if arg.kind != kind:
                fail(line, f"capture {arg.name} must declare type {kind}{kind_note(arg.kind)}")
    return ProofCall(call.name, line, signature, call.args[:n_in], outputs)


def source_rows(text: str) -> list[tuple[int, str]]:
    if len(text.encode("utf-8")) > MAX_RULE_SOURCE:
        fail(1, f"rule source exceeds {MAX_RULE_SOURCE // 1024} KiB")
    entries = ((i, s.split("#", 1)[0].strip())
               for i, s in enumerate(text.splitlines(), 1))
    return [(line, s) for line, s in entries if s]


def parse(rows: list[tuple[int, str]], *, memory_draft: bool = False) -> list[Rule]:
    categories = "mem" if memory_draft else "expr|cfg|target"
    if not rows:
        fail(1, "expected at least one rule")
    out = []
    seen = set()
    pos = 0
    while pos < len(rows):
        start, head = rows[pos]
        if len(rows) - pos < 5:
            fail(start, "expected rule, match, require, rewrite, end")
        if not re.fullmatch(rf"rule {IDENT}", head):
            fail(start, "expected rule NAME")
        name = head[5:]
        if name in seen:
            fail(start, f"duplicate rule: {name}")
        seen.add(name)
        pos += 1
        arms: list[Arm] = []
        first: Arm | None = None
        rule_category = None
        while True:
            if pos >= len(rows):
                fail(start, "expected match")
            a, match = rows[pos]
            m = re.fullmatch(rf"match ({categories})\| (.+)", match)
            if not m:
                fail(a, "expected 'match mem|'" if memory_draft else
                     "expected 'match expr|' or 'match cfg|', got '" + match + "'")
            category = m[1]
            if rule_category is None:
                rule_category = category
            elif category != rule_category:
                fail(a, f"alternative category must be {rule_category}")
            pattern = term(m[2], a)
            if first is not None:
                if tuple((x.name, x.kind, x.repeat) for x in pattern.args) != tuple(
                        (x.name, x.kind, x.repeat) for x in first.pattern.args):
                    fail(pattern.line, "alternative must have the same signature as the first "
                                       f"match: expected {first.pattern.spelling()}")
            pos += 1
            require_start = pos
            while pos < len(rows) and rows[pos][1].startswith("require "):
                pos += 1
            if pos == require_start:
                fail(rows[pos][0] if pos < len(rows) else a, "expected require")
            if len(rows) - pos < 2:
                fail(start, "expected rewrite and end after require")
            (c, rewrite), (d, end) = rows[pos:pos + 2]
            r = re.fullmatch(rf"rewrite ({categories})\| (.+)", rewrite)
            if not r or r[1] != category:
                fail(c, f"rewrite category must be {category}")
            proofs = tuple(proof_call(guard[8:], line, category)
                           for line, guard in rows[require_start:pos])
            arm = Arm(pattern, proofs, term(r[2], c))
            arms.append(arm)
            if first is None:
                first = arm
            pos += 2
            if end == "end":
                break
            if end != "alt":
                fail(d, "expected end")
            if pos >= len(rows) or not rows[pos][1].startswith("match "):
                fail(rows[pos][0] if pos < len(rows) else d, "expected match after alt")
        out.append(Rule(name, start, rule_category, arms[0].pattern, arms[0].proofs,
                        arms[0].replacement, tuple(arms[1:])))
    return out


class Captures:
    """Typed binding table for one rule; only sealed fact outputs can bind."""
    def __init__(self) -> None:
        self.kinds: dict[str, str] = {}
        self.repeats: dict[str, str] = {}

    def bind(self, arg: Arg, kind: str, line: int) -> str:
        if arg.kind != kind:
            fail(line, f"capture {arg.name} must declare type {kind}{kind_note(arg.kind)}")
        if arg.name in self.kinds or arg.name == "result_type":
            fail(line, f"already-bound or reserved capture: {arg.name}")
        self.kinds[arg.name] = kind
        self.repeats[arg.name] = arg.repeat
        return arg.name

    def ref(self, arg: Arg, kind: str, line: int) -> str:
        if arg.kind is not None:
            fail(line, f"reference {arg.name} must not redeclare a type")
        if arg.name not in self.kinds:
            fail(line, f"unbound reference: {arg.name}")
        if self.kinds[arg.name] != kind:
            fail(line, f"reference {arg.name} is not a {kind} (it is a {self.kinds[arg.name]})")
        return arg.name


def require_form(t: Term | ProofCall, name: str, arity: int, *, variadic: bool = False) -> None:
    got = f"{t.name}({len(t.args)} argument(s))"
    if t.name != name:
        fail(t.line, f"expected sealed {name} with {arity} argument(s), got {got}")
    if not variadic:
        flexible = next((a for a in t.args if a.repeat != "one"), None)
        if flexible is not None:
            fail(t.line, f"sealed {name} does not accept optional or repeated capture "
                         f"'{spell_arg(flexible)}'")
        if len(t.args) != arity:
            fail(t.line, f"expected sealed {name} with {arity} argument(s), got {got}")


@dataclass(frozen=True)
class RegisterMachineForm:
    encoding: str
    admission: tuple[str, ...]
    setup: tuple[str, ...]
    fixed_setup_writes: tuple[str, ...]
    subregister_reads: tuple[tuple[str, str, str], ...] = ()  # role, alias, slice


@dataclass(frozen=True)
class RegisterRecipe:
    target: str
    op: str
    phase: str
    roles: tuple[tuple[str, str, str], ...]  # role, type, access
    constraints: tuple[tuple[str, tuple[int | str, ...]], ...]
    form: RegisterMachineForm | None = None


# Integers refer to machine-operand slots in the sealed order. Strings refer
# to canonical physical register alias groups. There is deliberately no
# disjunction, implicit alias conversion, or allocation solver in this draft.
REGISTER_RECIPES = {
    # include/air/x64_layout.h: safe divisor copy, RAX dividend, clear RDX,
    # DIV r/m64, then deliver the quotient from RAX.
    "x64_udiv64": RegisterRecipe(
        "x64", "AIR_UDIV", "native_allocation",
        (("dividend", "gpr64", "read"), ("divisor", "gpr64", "read"),
         ("quotient", "gpr64", "write"), ("high", "gpr64", "scratch")),
        (("fixed", (0, "rax")), ("tied", (2, 0)),
         ("early_clobber", (3, "rdx")), ("excludes", (1, "rax", "rdx"))),
    ),
    # Legacy register SHL D3 /4, never an immediate or BMI2 shift.
    "x64_shl_cl64": RegisterRecipe(
        "x64", "AIR_SHL", "native_allocation",
        (("data", "gpr64", "read"), ("count", "gpr64", "read"), ("result", "gpr64", "write")),
        (("fixed", (1, "rcx")), ("tied", (2, 0)), ("excludes", (0, "rcx"))),
        RegisterMachineForm(
            "REX.W D3 /4 mod=3",
            ("native AIR_SHL word form", "non-immediate count", "legacy CL encoding only"),
            ("stage data into non-RCX destructive work register",
             "stage count into full RCX after any needed source copies"),
            ("rcx",),
            (("count", "rcx", "cl"),),
        ),
    ),
    # Existing signed quotient: separate divisor, stage low dividend,
    # sign-extend RAX into RDX with CQO, then IDIV (register ModR/M).
    "x64_sdiv64_quotient": RegisterRecipe(
        "x64", "AIR_SDIV", "native_allocation",
        (("dividend", "gpr64", "read"), ("divisor", "gpr64", "read"),
         ("quotient", "gpr64", "write"), ("high", "gpr64", "scratch")),
        (("fixed", (0, "rax")), ("tied", (2, 0)),
         ("early_clobber", (3, "rdx")), ("excludes", (1, "rax", "rdx"))),
        RegisterMachineForm(
            "CQO; REX.W F7 /7 mod=3",
            ("native AIR_SDIV word quotient form", "register divisor after setup", "not remainder"),
            ("copy divisor out of RAX or RDX if needed", "stage low dividend in RAX",
             "CQO reads RAX and fills RDX with its sign before divisor use"),
            ("rax", "rdx"),
        ),
    ),
}
REGISTER_ALIASES = frozenset(("rax", "rcx", "rdx"))
REGISTER_RESERVED_NAMES = REGISTER_ALIASES | {"cl"}


def register_catalog(rows: list[tuple[int, str]]) -> list[dict]:
    version_line, version = rows[0]
    if version != "register_rules 1":
        fail(version_line, "expected register_rules 1")
    if len(rows) == 1:
        fail(version_line, "expected at least one register packet")
    seen_names, seen_families = set(), set()
    catalog = []
    pos = 1
    while pos < len(rows):
        line, head = rows[pos]
        h = re.fullmatch(rf"packet ({IDENT})", head)
        if not h:
            fail(line, "expected register packet NAME")
        name = h[1]
        if name in seen_names:
            fail(line, f"duplicate register packet: {name}")
        seen_names.add(name)
        if len(rows) - pos < 4:
            fail(line, "expected phase, register match, constraints and end")
        phase_line, phase = rows[pos + 1]
        match_line, match = rows[pos + 2]
        prefix = "match reg| "
        if not match.startswith(prefix):
            fail(match_line, "expected 'match reg|'")
        pattern = term(match[len(prefix):], match_line)
        recipe = REGISTER_RECIPES.get(pattern.name)
        if recipe is None:
            fail(match_line, f"unknown sealed register packet family: {pattern.name}"
                 + suggest(pattern.name, REGISTER_RECIPES))
        if pattern.name in seen_families:
            fail(match_line, f"duplicate register packet family: {pattern.name}")
        seen_families.add(pattern.name)
        if phase != f"phase {recipe.phase}":
            fail(phase_line, f"expected phase {recipe.phase}")
        require_form(pattern, pattern.name, len(recipe.roles))
        captures = Captures()
        operands = []
        for arg, (role, kind, access) in zip(pattern.args, recipe.roles):
            if arg.name in REGISTER_RESERVED_NAMES:
                fail(match_line, f"reserved physical register alias: {arg.name}")
            captures.bind(arg, kind, match_line)
            operands.append({"name": arg.name, "role": role, "type": kind, "access": access})
        pos += 3
        checked = []
        for predicate, expected in recipe.constraints:
            pos_line, row = rows[pos] if pos < len(rows) else rows[-1]
            if not row.startswith("require "):
                fail(pos_line, f"expected required register constraint {predicate}")
            req = term(row[8:], pos_line)
            require_form(req, predicate, len(expected))
            args = []
            for arg, item in zip(req.args, expected):
                if isinstance(item, int):
                    operand = operands[item]
                    ref = captures.ref(arg, operand["type"], pos_line)
                    if ref != operand["name"]:
                        fail(pos_line, f"{predicate} must use matched {operand['role']} operand")
                    args.append({"operand": ref})
                else:
                    if arg.kind is not None or arg.name not in REGISTER_ALIASES:
                        fail(pos_line, f"expected canonical physical register alias {item}")
                    if arg.name != item:
                        fail(pos_line, f"{predicate} requires physical register alias {item}")
                    args.append({"physical_register": item})
            checked.append({"predicate": predicate, "line": pos_line, "arguments": args})
            pos += 1
        end_line, end = rows[pos] if pos < len(rows) else rows[-1]
        if end != "end":
            fail(end_line, "expected end after the last register constraint")
        pos += 1
        packet = {"packet": name, "line": line, "target": recipe.target,
                  "air_op": recipe.op, "phase": recipe.phase, "phase_line": phase_line,
                  "scope": "instruction_expansion", "runtime_consumer": False,
                  "match": {"constructor": pattern.name, "line": match_line,
                            "operands": operands}, "require": checked}
        if recipe.form is not None:
            form = recipe.form
            packet["machine_form"] = {
                "encoding": form.encoding, "admission": form.admission,
                "setup": form.setup, "fixed_setup_writes": form.fixed_setup_writes,
                "subregister_reads": [
                    {"role": role, "physical_alias": alias, "slice": part}
                    for role, alias, part in form.subregister_reads
                ],
                "models_flags": False,
            }
        catalog.append(packet)
    return catalog


def lower_cfg(rule: Rule) -> str:
    p, g, r = rule.pattern, rule.require, rule.replacement
    if p.name != "jump":
        fail(p.line, f"unsupported CFG constructor {p.name}" + suggest(p.name, CFG_MATCH_CONSTRUCTORS))
    require_form(p, "jump", 2)
    bound = Captures()
    src, via = (bound.bind(a, "block", p.line) for a in p.args)
    require_form(g, "follow_empty", 2)
    if bound.ref(g.args[0], "block", g.line) != via:
        fail(g.line, "follow_empty must start at the matched jump's destination")
    dst = bound.bind(g.args[1], "block", g.line)
    require_form(r, "jump_or_next", 2)
    root, target = (bound.ref(a, "block", r.line) for a in r.args)
    if (root, target) != (src, dst):
        fail(r.line, "edit must retarget the matched jump to the proven forwarding result")

    # Alpha-rename to fixed C names. Split resolve/commit around the
    # caller's existing optional value refinement; it cannot change the
    # selected edge or block identity, only the checked destination.
    return f"""/* {rule.name}: ordinary direct jumps only, inside air_thread_jumps.
 * The caller has validated the function and selected its AIR_JMP arm.
 * Resolve once from the frozen cache. Before commit the caller may refine
 * the destination with its separate, existing bounded pure-value proof. */
static inline unsigned air_rewrite_forward_empty_target(const AirBlock *b,
                                                        const unsigned *empty_next) {{
  return air_follow_empty(empty_next, b->target);
}}

static inline void air_rewrite_commit_direct_jump(const AirFunction *f, unsigned src,
                                                  AirBlock *b, unsigned dst) {{
  {rule_hit(rule.name)}
  b->target = dst;
  if (dst == src + 1 && src + 1 < f->nb) {{
    b->exit = AIR_NEXT;
    b->target = 0;
  }}
}}
"""



def lower_cfg_optin(rule: Rule) -> str:
    p, g, r = rule.pattern, rule.require, rule.replacement
    require_form(p, "taken", 4)
    bound = Captures()
    _, edge, via, cond = (bound.bind(a, k, p.line)
                          for a, k in zip(p.args, ("block", "edge", "block", "value")))
    require_form(g, "transparent_loop_edges", 5)
    refs = tuple(bound.ref(a, k, g.line)
                 for a, k in zip(g.args[:3], ("edge", "block", "value")))
    if refs != (edge, via, cond):
        fail(g.line, "loop proof must use the named taken edge and its bound destination/condition")
    kinds = ("taken_predecessor", "natural_backedge")
    facts = tuple(bound.bind(a, k, g.line) for a, k in zip(g.args[3:], kinds))
    require_form(r, "retarget_loop", 3)
    target = tuple(bound.ref(a, k, r.line)
                   for a, k in zip(r.args, ("edge", *kinds)))
    if target != (edge, *facts):
        fail(r.line, "loop edit must use the matched edge and both checked edge facts")

    return f"""/* {rule.name}: explicit entry point; no default-pass caller. */
static inline bool air_rewrite_natural_taken(AirFunction *f, unsigned source) {{
  AirCfgTakenEdge edge;
  if (!air_cfg_read_named_taken(f, source, &edge)) return false;
  AirCfg cfg;
  unsigned header;
  if (!air_cfg_prepare_transparent_natural_loop(f, &edge, &cfg, &header)) return false;
  AirCfgEdgeFact incoming, latch;
  if (!air_cfg_query_edge(f, &cfg, edge.src, edge.via, &incoming) ||
      incoming.kind != AIR_CFG_EDGE_TAKEN) return false;
  if (!air_cfg_query_edge(f, &cfg, edge.via, header, &latch) ||
      latch.kind != AIR_CFG_EDGE_JUMP || !latch.backedge) return false;
  if (!air_cfg_commit_checked_loop(f, &edge, &incoming, &latch)) return false;
  {rule_hit(rule.name)}
  return true;
}}
"""



def lower_cfg_repeated_test(rule: Rule) -> str:
    p, g, r = rule.pattern, rule.require, rule.replacement
    require_form(p, "repeated_test", 2)
    bound = Captures()
    head, condition = (bound.bind(a, k, p.line)
                       for a, k in zip(p.args, ("block", "value")))
    require_form(g, "all_incoming_test", 3)
    inputs, (proof,) = g.bind(bound)
    if inputs != (head, condition):
        fail(g.line, "join proof must use the matched head and condition")
    require_form(r, "resolve_test", 2)
    if (bound.ref(r.args[0], "block", r.line),
            bound.ref(r.args[1], "checked_test", r.line)) != (head, proof):
        fail(r.line, "join edit must use the matched head and its checked test")
    return f"""/* {rule.name}: explicit entry point. */
static inline int air_rewrite_repeated_test_join(AirFunction *f, AirAllocation *a,
                                                  unsigned head) {{
  if (!f || !f->block || head>=f->nb || f->block[head].exit!=AIR_JNZ) return 0;
  unsigned condition=f->block[head].result;
  AirCfgRepeatedTest proof;
  if (!air_cfg_prove_repeated_test(f,head,&proof) || proof.old_result!=condition) return 0;
  if (!air_cfg_commit_repeated_test(f,a,&proof)) return 0;
  {rule_hit(rule.name)}
  return 1;
}}
"""


def lower_cfg_bridge_branch(rule: Rule) -> str:
    p, g, r = rule.pattern, rule.require, rule.replacement
    require_form(p, "bridge_branch", 4)
    bound = Captures()
    inputs = tuple(bound.bind(a, k, p.line)
                   for a, k in zip(p.args, ("block", "branch_arm", "block", "block")))
    require_form(g, "single_entry_bridge", 5)
    matched, (proof,) = g.bind(bound)
    if matched != inputs:
        fail(g.line, "bridge proof must use the exact matched source, arm, bridge and later branch")
    require_form(r, "resolve_bridge", 2)
    if (bound.ref(r.args[0], "block", r.line),
            bound.ref(r.args[1], "checked_bridge", r.line)) != (inputs[3], proof):
        fail(r.line, "bridge edit must resolve only the later branch using its checked proof")
    return f"""/* {rule.name}: one preselected source arm, without searching for another. */
static inline bool air_rewrite_bridge_branch(AirFunction *f, AirAllocation *a,
                                             unsigned src, AirCfgEdgeKind arm,
                                             unsigned via, unsigned later) {{
  if (!f || !a || !a->last || a->cap<f->nv) return false;
  AirCfgSlotJoinGraph graph;
  AirCfgBridgeBranch proof;
  if (!air_cfg_open_slot_join_graph_mode(f,&graph,true) ||
      !air_cfg_prove_bridge_branch(&graph,src,arm,&proof) ||
      proof.first.to!=via || proof.through.to!=later ||
      !air_cfg_commit_bridge_branch_mode(f,&proof,true)) return false;
  {rule_hit(rule.name)}
  air_liveness_block(f,a,&f->block[later]);
  return true;
}}
"""


def lower_cfg_phi_operands(rule: Rule) -> str:
    p, g, r = rule.pattern, rule.require, rule.replacement
    require_form(p, "phi_slot_read", 2)
    bound = Captures()
    head, read = (bound.bind(a, k, p.line)
                  for a, k in zip(p.args, ("block", "value")))
    require_form(g, "incoming_edge_operands", 3)
    inputs, (operands,) = g.bind(bound)
    if inputs != (head, read):
        fail(g.line, "incoming operand proof must use the matched head and read")
    require_form(r, "report_incoming", 3)
    report = tuple(bound.ref(a, k, r.line)
                   for a, k in zip(r.args, ("block", "value", "checked_operands")))
    if report != (head, read, operands):
        fail(r.line, "report_incoming must use the matched head and read and their checked operands")
    return f"""/* {rule.name}: observational match; neither values nor edges are edited. */
static inline bool air_match_phi_operands(const AirFunction *f,unsigned head,unsigned read,
                                           AirCfgPhiOperands *out) {{
  if (!air_cfg_query_phi_operands(f,head,read,out)) return false;
  {rule_hit(rule.name)}
  return true;
}}
"""


def lower_cfg_phi_branch(rule: Rule) -> str:
    p, r = rule.pattern, rule.replacement
    require_form(p, "phi_literal_branch", 4)
    if len(rule.proofs) != 2 or tuple(g.name for g in rule.proofs) != (
            "incoming_edge_operands", "all_phi_outcomes"):
        fail(p.line, "PHI literal branch needs incoming operands then their outcomes")
    bound = Captures()
    head, read, literal, predicate = (bound.bind(a, k, p.line) for a, k in
                                      zip(p.args, ("block", "value", "value", "value")))
    first, second = rule.proofs
    inputs, (operands,) = first.bind(bound)
    if inputs != (head, read):
        fail(first.line, "incoming operands must match this join and read")
    inputs, (proof,) = second.bind(bound)
    if inputs != (operands, literal, predicate):
        fail(second.line, "PHI outcomes must use the checked operands and matched comparison")
    require_form(r, "resolve_phi_branch", 2)
    if (bound.ref(r.args[0], "block", r.line),
            bound.ref(r.args[1], "checked_phi_branch", r.line)) != (head, proof):
        fail(r.line, "PHI branch edit must use the matched head and its checked outcomes")
    return f"""/* {rule.name}: one preselected join, all incoming values checked. */
static inline bool air_rewrite_phi_literal_branch(AirFunction *f,AirAllocation *a,unsigned head) {{
  AirCfgPhiTest test;
  AirCfgPhiOperands operands;
  AirCfgPhiBranch proof;
  if (!air_cfg_match_phi_test(f,head,&test) ||
      !air_cfg_query_phi_operands_for_branch(f,head,test.read,&operands) ||
      !air_cfg_prove_phi_outcomes(f,&test,&operands,&proof)) return false;
  if (!air_cfg_commit_phi_branch(f,a,&proof)) return false;
  {rule_hit(rule.name)}
  return true;
}}
"""


def lower_cfg_named_phi(rule: Rule) -> str:
    p, r = rule.pattern, rule.replacement
    pair = p.name == "phi_named_pair"
    n = 2 if pair else 3
    require_form(p, p.name, 2 + n)
    proof_name = "named_phi_operands" if pair else "named_phi_operands3"
    if len(rule.proofs) != 2 or tuple(g.name for g in rule.proofs) != (
            "incoming_edge_operands", proof_name):
        fail(p.line, f"named PHI edges need incoming operands then {proof_name}")
    bound = Captures()
    kinds = ("block", "value") + ("block",) * n
    binds = tuple(bound.bind(a, k, p.line) for a, k in zip(p.args, kinds))
    head, read, *preds = binds
    first, second = rule.proofs
    inputs, (operands,) = first.bind(bound)
    if inputs != (head, read):
        fail(first.line, "incoming operands must match this join and read")
    inputs, values = second.bind(bound)
    if inputs != (operands, *preds):
        fail(second.line,
             f"{proof_name} must name the checked operands and every matched predecessor")
    rewrite_name = "report_named_pair" if pair else "report_named_triple"
    require_form(r, rewrite_name, 2 + n)
    report = tuple(bound.ref(a, k, r.line) for a, k in
                   zip(r.args, ("block", "value") + ("value",) * n))
    if report != (head, read, *values):
        fail(r.line, f"{rewrite_name} must report the named edges in their bound order")
    tag = "pair" if pair else "triple"
    args = ", ".join(f"unsigned {name}" for name in ("head", "read", *preds))
    values_c = ", ".join(f"unsigned *{name}_value" for name in preds)
    preds_c = ", ".join(preds)
    nulls = " || ".join(f"!{name}_value" for name in preds)
    stores = "\n".join(f"  *{name}_value = rows[{i}].value;"
                       for i, name in enumerate(preds))
    return f"""/* {rule.name}: exact named incoming edges, never an array prefix. */
static inline bool air_match_named_phi_{tag}(const AirFunction *f, {args},
                                             {values_c}) {{
  AirCfgPhiOperands operands;
  AirCfgPhiOperand rows[{n}];
  unsigned preds[{n}] = {{{preds_c}}};
  if (!f || {nulls} ||
      !air_cfg_query_phi_operands(f, head, read, &operands) ||
      !air_cfg_phi_named(&operands, preds, {n}, rows)) return false;
{stores}
  {rule_hit(rule.name)}
  return true;
}}
"""


def lower_cfg_loop_test(rule: Rule) -> str:
    p, g, r = rule.pattern, rule.require, rule.replacement
    require_form(p, "loop_test", 4)
    bound = Captures()
    kinds = ("block", "value", "value", "value")
    head, read, literal, predicate = (bound.bind(a, k, p.line)
                                      for a, k in zip(p.args, kinds))
    require_form(g, "loop_incoming_outcomes", 5)
    inputs, (proof,) = g.bind(bound)
    if inputs != (head, read, literal, predicate):
        fail(g.line, "loop proof must use the matched header, read, bound and predicate")
    require_form(r, "resolve_loop_test", 2)
    if (bound.ref(r.args[0], "block", r.line),
            bound.ref(r.args[1], "checked_loop_test", r.line)) != (head, proof):
        fail(r.line, "loop edit must resolve the matched header using its checked test")
    return f"""/* {rule.name}: explicit entry point; every incoming edge is re-proven. */
static inline bool air_rewrite_loop_test(AirFunction *f, AirAllocation *a,
                                        unsigned head) {{
  AirCfgLoopTest proof;
  if (!f || !a || !a->last || a->cap < f->nv ||
      !air_cfg_prove_loop_test(f, head, &proof)) return false;
  if (!air_cfg_commit_loop_test(f, a, &proof)) return false;
  {rule_hit(rule.name)}
  return true;
}}
"""


def lower_cfg_edge_split(rule: Rule) -> str:
    p, g, r = rule.pattern, rule.require, rule.replacement
    require_form(p, "split_edge", 2)
    bound = Captures()
    src, dst = (bound.bind(a, k, p.line) for a, k in zip(p.args, ("block", "block")))
    require_form(g, "splittable_edge", 3)
    inputs, (proof,) = g.bind(bound)
    if inputs != (src, dst):
        fail(g.line, "edge split proof must use the matched source and destination")
    require_form(r, "insert_edge_block", 3)
    refs = tuple(bound.ref(a, k, r.line)
                 for a, k in zip(r.args, ("block", "block", "checked_edge_split")))
    if refs != (src, dst, proof):
        fail(r.line, "edge split edit must insert on the matched edge using its checked proof")
    return f"""/* {rule.name}: explicit entry point; no default-pass caller. */
static inline bool air_rewrite_edge_split(AirFunction *f, unsigned src, unsigned dst) {{
  AirCfgEdgeSplit proof;
  if (!air_cfg_prove_edge_split(f, src, dst, &proof)) return false;
  return air_cfg_commit_edge_split(f, &proof);
}}
"""


def lower_cfg_phi_merge(rule: Rule) -> str:
    p, g, r = rule.pattern, rule.require, rule.replacement
    require_form(p, "phi_edge_merge", 4)
    bound = Captures()
    kinds = ("block", "value", "block", "block")
    head, read, source, bridge = (bound.bind(a, k, p.line)
                                  for a, k in zip(p.args, kinds))
    require_form(g, "mergeable_phi_edges", 5)
    inputs, (proof,) = g.bind(bound)
    if inputs != (head, read, source, bridge):
        fail(g.line, "merge proof must use the matched join, read and both predecessors")
    require_form(r, "merge_phi_edge", 4)
    refs = tuple(bound.ref(a, k, r.line) for a, k in
                 zip(r.args, ("block", "block", "block", "checked_phi_merge")))
    if refs != (head, source, bridge, proof):
        fail(r.line, "merge edit must retarget the named source edge into its checked bridge")
    return f"""/* {rule.name}: explicit entry point; exact rows are re-proven. */
static inline bool air_rewrite_phi_merge(AirFunction *f, unsigned head, unsigned read,
                                        unsigned from, unsigned bridge) {{
  AirCfgPhiMerge proof;
  if (!air_cfg_prove_phi_merge(f, head, read, from, bridge, &proof)) return false;
  return air_cfg_commit_phi_merge(f, &proof);
}}
"""


def lower_cfg_byte_copy(rule: Rule) -> str:
    p, g, r = rule.pattern, rule.require, rule.replacement
    require_form(p, "byte_loop", 4)
    bound = Captures()
    kinds = ("block", "local", "local", "local")
    inputs = tuple(bound.bind(a, k, p.line) for a, k in zip(p.args, kinds))
    require_form(g, "private_copy", 5)
    refs = tuple(bound.ref(a, k, g.line) for a, k in zip(g.args[:4], kinds))
    if refs != inputs:
        fail(g.line, "copy proof must use the matched head and the matched source, destination, and index locals")
    region = bound.bind(g.args[4], "copy_range", g.line)
    require_form(r, "bulk_copy", 2)
    if (bound.ref(r.args[0], "block", r.line), bound.ref(r.args[1], "copy_range", r.line)) != (inputs[0], region):
        fail(r.line, "bulk_copy must replace the matched loop using its proven range")
    return f"""/* {rule.name}: called only by the explicit C23 source-native pilot. */
static inline bool cir_rewrite_private_byte_copy(CirFn *f, const CirCopyFacts *facts,
                                                 CirId head) {{
  CirByteCopyRange range;
  if (!cir_match_private_byte_loop(f, facts, head, &range)) return false;
  if (!cir_prove_private_byte_copy(f, facts, &range)) return false;
  cir_commit_private_byte_copy(f, &range);
  {rule_hit(rule.name)}
  return true;
}}
"""


def lower_cfg_restrict_copy(rule: Rule) -> str:
    p, g, r = rule.pattern, rule.require, rule.replacement
    require_form(p, "restrict_byte_loop", 1)
    bound = Captures()
    head = bound.bind(p.args[0], "block", p.line)
    require_form(g, "restrict_copy", 2)
    inputs, (region,) = g.bind(bound)
    if inputs != (head,):
        fail(g.line, "restrict copy proof must use the matched head")
    require_form(r, "bulk_copy", 2)
    if (bound.ref(r.args[0], "block", r.line), bound.ref(r.args[1], "copy_range", r.line)) != (head, region):
        fail(r.line, "bulk_copy must replace the matched restrict loop using its proven range")
    return f"""/* {rule.name}: source-qualified pair and sealed five-block proof. */
static inline bool cir_rewrite_restrict_byte_copy(CirFn *f, CirId head) {{
  CirByteCopyRange range;
  if (!cir_prove_restrict_byte_copy(f, head, &range)) return false;
  cir_commit_restrict_byte_copy(f, &range);
  {rule_hit(rule.name)}
  return true;
}}
"""


def lower_cfg_popcount_loop(rule: Rule) -> str:
    p, g, r = rule.pattern, rule.require, rule.replacement
    require_form(p, "popcount_loop", 3)
    bound = Captures()
    kinds = ("block", "local", "local")
    inputs = tuple(bound.bind(a, k, p.line) for a, k in zip(p.args, kinds))
    require_form(g, "private_popcount", 4)
    refs = tuple(bound.ref(a, k, g.line) for a, k in zip(g.args[:3], kinds))
    if refs != inputs:
        fail(g.line, "popcount proof must use the matched head, word and count")
    result = bound.bind(g.args[3], "checked_popcount", g.line)
    require_form(r, "replace_popcount_body", 2)
    if (bound.ref(r.args[0], "block", r.line),
            bound.ref(r.args[1], "checked_popcount", r.line)) != (inputs[0], result):
        fail(r.line, "popcount edit must use the matched head and its checked proof")
    return f"""/* {rule.name}: guarded private-cell popcount in source-native C23. */
static inline bool cir_rewrite_popcount_loop(CirFn *f, const CirCopyFacts *facts,
                                              CirId head) {{
  CirPopcountLoop loop;
  if (!cir_match_popcount_loop(f, facts, head, &loop)) return false;
  if (!cir_prove_popcount_loop(f, facts, &loop)) return false;
  cir_commit_popcount_loop(f, &loop);
  {rule_hit(rule.name)}
  return true;
}}
"""


def lower_cfg_byte_fill(rule: Rule) -> str:
    p, g, r = rule.pattern, rule.require, rule.replacement
    require_form(p, "byte_fill_loop", 1)
    bound = Captures()
    head = bound.bind(p.args[0], "block", p.line)
    require_form(g, "fixed_byte_fill", 2)
    inputs, (region,) = g.bind(bound)
    if inputs != (head,):
        fail(g.line, "fixed byte fill proof must use the matched head")
    require_form(r, "write_fill", 2)
    if (bound.ref(r.args[0], "block", r.line), bound.ref(r.args[1], "fill_range", r.line)) != (head, region):
        fail(r.line, "write_fill must replace the matched loop using its proven fill range")
    return f"""/* {rule.name}: one sealed native C23 byte-fill wrapper. */
static inline bool cir_rewrite_fixed_byte_fill(CirFn *f, CirId head) {{
  CirByteFillRange range;
  if (!cir_prove_fixed_byte_fill(f, head, &range)) return false;
  cir_commit_fixed_byte_fill(f, &range);
  {rule_hit(rule.name)}
  return true;
}}
"""


def lower_cfg_memory_loop(rule: Rule) -> str:
    p, g, r = rule.pattern, rule.require, rule.replacement
    require_form(p, "memory_loop", 1)
    bound = Captures()
    head = bound.bind(p.args[0], "block", p.line)
    require_form(g, "counted_memory_idiom", 2)
    if bound.ref(g.args[0], "block", g.line) != head:
        fail(g.line, "idiom proof must use the matched loop header")
    bound.bind(g.args[1], "memory_idiom", g.line)
    require_form(r, "lower_memory_idiom", 2)
    if (bound.ref(r.args[0], "block", r.line) != head or
            bound.ref(r.args[1], "memory_idiom", r.line) != "idiom"):
        fail(r.line, "lower_memory_idiom must use the matched header and its proven idiom")
    return f"""/* {rule.name}: explicit AIR entry point; the exact proof re-runs before edit. */
static inline bool air_rewrite_memory_idiom(AirFunction *f, unsigned head) {{
  AirLoopIdiom idiom;
  if (!air_loop_idiom_match(f, head, &idiom)) return false;
  if (!air_loop_idiom_commit(f, &idiom)) return false;
  {rule_hit(rule.name)}
  return true;
}}
"""


def lower_cfg_terminal_return(rule: Rule) -> tuple[bool, str]:
    p, g, r = rule.pattern, rule.require, rule.replacement
    require_form(p, "terminal_branch", 4)
    bound = Captures()
    kinds = ("block", "block", "block", "value")
    inputs = tuple(bound.bind(a, k, p.line) for a, k in zip(p.args, kinds))
    inverted = g.name == "inverted_boolean_return_arms"
    require_form(g, "inverted_boolean_return_arms" if inverted else "boolean_return_arms", 5)
    refs = tuple(bound.ref(a, k, g.line) for a, k in zip(g.args[:4], kinds))
    if refs != inputs:
        fail(g.line, "terminal proof must use the source, ordered arms, and matched truth")
    result = bound.bind(g.args[4], "checked_return", g.line)
    require_form(r, "return_falsehood" if inverted else "return_truth", 2)
    if (bound.ref(r.args[0], "block", r.line),
            bound.ref(r.args[1], "checked_return", r.line)) != (inputs[0], result):
        fail(r.line, "return edit must use the matched source and its checked return")

    polarity = "true" if inverted else "false"
    return inverted, f"""  /* {rule.name}: match exactly the proven arm polarity. */
  if (cir_prove_boolean_return_arms(f, facts, &plan, {polarity})) {{
    if (!cir_commit_return_truth(f, &plan, {polarity})) return false;
    {rule_hit(rule.name)}
    return true;
  }}
"""


def composes_terminal_chain(rule: Rule) -> bool:
    """Only the terminal adapter matches once and then commits an ordered chain."""
    return all(arm.pattern.name == "terminal_branch" for arm in rule.arms)


def terminal_return_adapter(edits: dict[bool, str]) -> str:
    # Insertion order is source order: separate rules or ordered alt arms.
    return """/* C23 source-native terminal diamond. */
static inline bool cir_rewrite_terminal_truth(CirFn *f, CirTerminalFacts *facts,
                                              CirId source) {
  CirCheckedReturn plan;
  if (!cir_match_terminal_branch(f, source, &plan)) return false;
""" + "".join(edits.values()) + """  return false;
}
"""


def lower_xor_literal_compare(rule: Rule) -> str:
    p, r = rule.pattern, rule.replacement
    require_form(p, "xor_literal_compare", 5)
    bound = Captures()
    kinds = ("int_type", "predicate", "value", "immediate", "immediate")
    width, predicate, operand, key, literal = (bound.bind(a, k, p.line)
                                               for a, k in zip(p.args, kinds))
    names = tuple(g.name for g in rule.proofs)
    if names != ("xor_compare_eligible", "compact_xor_compare"):
        fail(rule.proofs[0].line,
             "expected xor_compare_eligible then compact_xor_compare, with no other proofs")
    eligibility, compact = rule.proofs
    inputs, (domain,) = eligibility.bind(bound)
    if inputs != (width, predicate):
        fail(eligibility.line, "xor_compare_eligible must prove the matched width and predicate")
    inputs, (adjusted,) = compact.bind(bound)
    if inputs != (domain, key, literal):
        fail(compact.line, "compact_xor_compare must use the proven domain and both matched literals")
    require_form(r, "compare_immediate", 4)
    args = tuple(bound.ref(a, k, r.line) for a, k in
                 zip(r.args, ("int_type", "predicate", "value", "xor_adjusted_literal")))
    if args != (width, predicate, operand, adjusted):
        fail(r.line, "compare_immediate must preserve width, predicate, operand and proven literal")
    return p.name



def lower_fixed_expr(rule: Rule) -> tuple[str, str, str]:
    p, g, r = rule.pattern, rule.require, rule.replacement
    op, permitted = FIXED_EXPR[p.name]
    wanted = permitted.get(g.name)
    if wanted is None:
        fail(g.line, f"invalid literal or width proof for {p.name}")
    kinds, section = FIXED_GUARDS[g.name]
    require_form(p, p.name, len(kinds))
    captures = Captures()
    width, lhs, rhs = tuple(captures.bind(arg, k, p.line) for arg, k in zip(p.args, kinds))
    refs, _ = g.bind(captures)
    if refs != (width, lhs, rhs):
        fail(g.line, f"{g.name} must prove the matched width and ordered operands")
    lhs_edits = ("keep_lhs", "bit_not_lhs", "negate_lhs")
    require_form(r, wanted, 2 if wanted in (*lhs_edits, "negate_rhs") else 1)
    if captures.ref(r.args[0], "int_type", r.line) != width:
        fail(r.line, "fixed identity must retain the matched result width")
    if len(r.args) == 2:
        value = lhs if wanted in lhs_edits else rhs
        if captures.ref(r.args[1], "value", r.line) != value:
            fail(r.line, f"{wanted} must use its matched operand")
    if g.name == "same_width_value":
        c_result = "lhs_width == result_width ? AIR_EQUAL_LHS : AIR_EQUAL_NO_RULE"
    elif g.name == "zero_left_at_width":
        c_result = "AIR_ZERO_LHS_NEG_RHS" if wanted == "negate_rhs" else "AIR_ZERO_LHS_ZERO"
    elif wanted in ("bit_not_lhs", "negate_lhs"):
        # The all-bits group is entered only when rhs == mask, so the unary
        # alias is exact at every width. The consumer still checks that the
        # operand carrier width matches the result width before emitting it.
        result = "AIR_RHS_NOT_LHS" if wanted == "bit_not_lhs" else "AIR_RHS_NEG_LHS"
        c_result = result
    else:
        c_result = {"keep_lhs": "AIR_RHS_LHS", "zero": "AIR_RHS_ZERO", "all_bits": "AIR_RHS_ALL_BITS"}[wanted]
    return section, op, f"{rule_hit(rule.name)} return {c_result};"


# Table-driven structural lattice identities. Each entry is one sealed
# recipe: (ordered match capture kinds, proof, ordered proof input kinds,
# ordered proof output kinds, rewrite, ordered rewrite arguments as
# (capture, kind)). The proof body and the wrapper edit live in
# STRUCTURAL_EXPR and local_combine.h respectively.
STRUCTURAL_RECIPES = {
    # (x ^ y) | x -> x | y   [match.pd 1505]
    "or_xor": (("int_type", "value", "value"),
               "xor_shared_pair", ("int_type", "value", "value"), ("value",),
               "or_operands",
               (("width", "int_type"), ("lhs", "value"), ("other", "value"))),
    # (x | y) & ~(x ^ y) -> x & y   [match.pd 1525]
    "and_not_xor": (("int_type", "value", "value"),
                    "not_xor_shared_pair", ("int_type", "value", "value"),
                    ("value", "value"), "and_operands",
                    (("width", "int_type"), ("x", "value"), ("y", "value"))),
    # (x | y) | (x & y) -> x | y, and the same with (x ^ y)   [match.pd 1594]
    "or_decomposed": (("int_type", "value", "value"),
                      "decomposition_redundant", ("int_type", "value", "value"),
                      ("value",), "keep_lhs",
                      (("width", "int_type"), ("kept", "value"))),
    # (x ^ y) ^ (x | y) -> x & y   [match.pd 1876]
    "xor_xor_or": (("int_type", "value", "value"),
                   "shared_lattice_pair", ("int_type", "value", "value"),
                   ("value", "value"), "and_operands",
                   (("width", "int_type"), ("x", "value"), ("y", "value"))),
    # (x & y) | (x ^ y) -> x | y   [match.pd 1884]
    "or_of_and_xor": (("int_type", "value", "value"),
                      "shared_lattice_pair", ("int_type", "value", "value"),
                      ("value", "value"), "or_operands",
                      (("width", "int_type"), ("x", "value"), ("y", "value"))),
    # (x & y) ^ (x ^ y) -> x | y   [match.pd 1884]
    "xor_and_xor": (("int_type", "value", "value"),
                    "shared_lattice_pair", ("int_type", "value", "value"),
                    ("value", "value"), "or_operands",
                    (("width", "int_type"), ("x", "value"), ("y", "value"))),
    # (a & ~b) | (a ^ b) -> a ^ b   [match.pd 1508]
    "or_and_not_xor": (("int_type", "value", "value"),
                       "and_complement_xor_pair", ("int_type", "value", "value"),
                       ("value",), "keep_lhs",
                       (("width", "int_type"), ("kept", "value"))),
    # ((x >> c) & m) << c -> x & (m << c), reusing the dead mask immediate.
    "bitfield_extract": (("int_type", "value", "immediate", "immediate"),
                         "bitfield_extract_pair",
                         ("int_type", "value", "immediate", "immediate"),
                         ("value", "value", "immediate"), "and_recycled",
                         (("width", "int_type"), ("source", "value"),
                          ("slot", "value"))),
}


def lower_structural_recipe(rule: Rule) -> str:
    """Validate one table-driven structural identity and name its section.

    The match binds the recipe's capture kinds in order. The sealed proof
    receives those captures in order and binds its declared results; the
    rewrite may name only the match captures or those results.
    """
    (match_kinds, proof_name, proof_inputs, proof_outputs, rewrite_name,
     rewrite_args) = STRUCTURAL_RECIPES[rule.pattern.name]
    p, g, r = rule.pattern, rule.require, rule.replacement
    require_form(p, p.name, len(match_kinds))
    bound = Captures()
    matched = tuple(bound.bind(a, k, p.line) for a, k in zip(p.args, match_kinds))
    require_form(g, proof_name, len(proof_inputs) + len(proof_outputs))
    in_refs = tuple(bound.ref(a, k, g.line)
                    for a, k in zip(g.args[:len(proof_inputs)], proof_inputs))
    if in_refs != matched:
        fail(g.line, f"{proof_name} must prove the matched width and ordered operands")
    for a, k in zip(g.args[len(proof_inputs):], proof_outputs):
        bound.bind(a, k, g.line)
    require_form(r, rewrite_name, len(rewrite_args))
    for arg, (name, kind) in zip(r.args, rewrite_args):
        if bound.ref(arg, kind, r.line) != name:
            fail(r.line, f"{rewrite_name} must use the matched or proven {name}")
    return p.name

def lower_arith(rule: Rule) -> str:
    """Check one sealed arithmetic identity's captures, proofs and edit.

    Recipe slots are positional, never capture names: alpha-renaming a rule
    must generate the same C. A slot index names a match capture first, then
    a proof output in binding order.
    """
    p, r = rule.pattern, rule.replacement
    recipe = ARITH_RECIPES[p.name]
    bound = Captures()
    names: list[str] = []
    require_form(p, p.name, len(recipe.match))
    for arg, kind in zip(p.args, recipe.match):
        names.append(bound.bind(arg, kind, p.line))
    if len(rule.proofs) != len(recipe.proofs):
        fail(p.line, f"{p.name} requires exactly {len(recipe.proofs)} sealed proof(s)")
    for proof, (name, inputs, outputs) in zip(rule.proofs, recipe.proofs):
        require_form(proof, name, len(inputs) + len(outputs))
        for arg, slot in zip(proof.args[:len(inputs)], inputs):
            ref = names[slot]
            if bound.ref(arg, bound.kinds[ref], proof.line) != ref:
                fail(proof.line, f"{name} must prove {ref}")
        signature = PROOFS[name]
        for arg, kind in zip(proof.args[len(inputs):], signature.outputs):
            if arg.kind != kind:
                fail(proof.line, f"capture {arg.name} must declare type {kind}")
            names.append(bound.bind(arg, kind, proof.line))
    require_form(r, recipe.rewrite, len(recipe.rewrite_refs))
    for arg, slot in zip(r.args, recipe.rewrite_refs):
        ref = names[slot]
        bound.ref(arg, bound.kinds[ref], r.line)
    return p.name

def lower_logical_inverse(rule: Rule) -> str:
    """One truth-valued operand and its logical inverse fold an outer op."""
    p, r = rule.pattern, rule.replacement
    require_form(p, p.name, 3)
    bound = Captures()
    width, lhs, rhs = (bound.bind(a, k, p.line)
                       for a, k in zip(p.args, ("int_type", "value", "value")))
    if tuple(proof.name for proof in rule.proofs) != ("truth_valued",
                                                     "logical_inverse_pair"):
        fail(p.line, "logical inverse needs truth_valued then logical_inverse_pair")
    truth_proof, inverse_proof = rule.proofs
    inputs, (truth,) = truth_proof.bind(bound)
    if inputs != (lhs,):
        fail(truth_proof.line, "truth_valued must classify the matched lhs")
    inputs, _ = inverse_proof.bind(bound)
    if inputs != (truth, rhs):
        fail(inverse_proof.line,
             "logical_inverse_pair must use the proven truth and the matched rhs")
    wanted = "zero" if p.name == "logical_inverse_and" else "one"
    require_form(r, wanted, 1)
    if bound.ref(r.args[0], "int_type", r.line) != width:
        fail(r.line, f"{wanted} must use the matched result width")
    return p.name


def lower_zero_one(rule: Rule) -> str:
    """A general 0/1 value class consumed by compare and multiply rules."""
    p, r = rule.pattern, rule.replacement
    bound = Captures()
    if p.name in ("zero_one_xor_one", "zero_one_one_minus", "zero_one_or_one"):
        second_names = {"zero_one_xor_one": "boolean_xor_mask",
                        "zero_one_one_minus": "one_minus_zero_one",
                        "zero_one_or_one": "zero_one_or_one_mask"}
        second_name = second_names[p.name]
        require_form(p, p.name, 3)
        width, operand, literal = (bound.bind(a, k, p.line)
                                   for a, k in zip(p.args, ("int_type", "value", "immediate")))
        if tuple(proof.name for proof in rule.proofs) != ("zero_one_valued", second_name):
            fail(p.line, f"{p.name} needs zero_one_valued then {second_name}")
        first, second = rule.proofs
        inputs, (zero_one,) = first.bind(bound)
        if inputs != (operand,):
            fail(first.line, "zero_one_valued must classify the matched operand")
        inputs, _ = second.bind(bound)
        if inputs != (width, literal):
            fail(second.line, f"{second_name} must check the matched width and immediate")
        if p.name == "zero_one_or_one":
            require_form(r, "one", 1)
            if bound.ref(r.args[0], "int_type", r.line) != width:
                fail(r.line, "one must use the matched result width")
        else:
            require_form(r, "zero_one_not", 2)
            if (bound.ref(r.args[0], "int_type", r.line),
                    bound.ref(r.args[1], "zero_one_value", r.line)) != (width, zero_one):
                fail(r.line, "zero_one_not must preserve the matched width and proven value")
        return p.name
    if p.name == "zero_one_or_sum":
        require_form(p, p.name, 3)
        width, lhs, rhs = (bound.bind(a, k, p.line)
                           for a, k in zip(p.args, ("int_type", "value", "value")))
        if tuple(proof.name for proof in rule.proofs) != ("zero_one_valued",) * 2:
            fail(p.line, "zero-one sum needs two zero_one_valued proofs")
        captures = []
        for proof, operand in zip(rule.proofs, (lhs, rhs)):
            inputs, (capture,) = proof.bind(bound)
            if inputs != (operand,):
                fail(proof.line,
                     "zero_one_valued must classify each matched operand in order")
            captures.append(capture)
        require_form(r, "or_zero_one", 3)
        refs = (bound.ref(r.args[0], "int_type", r.line),
                bound.ref(r.args[1], "zero_one_value", r.line),
                bound.ref(r.args[2], "zero_one_value", r.line))
        if refs != (width, *captures):
            fail(r.line, "or_zero_one must preserve the matched width and both proven values")
        return p.name
    if p.name == "select_zero_one_value":
        require_form(p, p.name, 4)
        kinds = ("int_type", "value", "immediate", "immediate")
        width, condition, yes, no = (bound.bind(a, k, p.line)
                                     for a, k in zip(p.args, kinds))
        if tuple(proof.name for proof in rule.proofs) != ("zero_one_valued",
                                                         "select_zero_one_class_pair"):
            fail(p.line, "select zero-one needs zero_one_valued then select_zero_one_class_pair")
        first, second = rule.proofs
        inputs, (zero_one,) = first.bind(bound)
        if inputs != (condition,):
            fail(first.line, "zero_one_valued must classify the matched condition")
        inputs, _ = second.bind(bound)
        if inputs != (width, yes, no):
            fail(second.line, "select_zero_one_class_pair must check the matched width and arms")
        require_form(r, "keep_zero_one", 2)
        if (bound.ref(r.args[0], "int_type", r.line),
                bound.ref(r.args[1], "zero_one_value", r.line)) != (width, zero_one):
            fail(r.line, "keep_zero_one must preserve the matched width and proven value")
        return p.name
    if p.name in ("zero_one_add_one_keep", "zero_one_add_one_negate"):
        require_form(p, p.name, 4)
        kinds = ("int_type", "value", "predicate", "immediate")
        width, base, cmp, literal = (bound.bind(a, k, p.line)
                                     for a, k in zip(p.args, kinds))
        wanted_proof = ("add_one_compare_keep" if p.name == "zero_one_add_one_keep"
                        else "add_one_compare_negate")
        if tuple(proof.name for proof in rule.proofs) != ("zero_one_valued", wanted_proof):
            fail(p.line, f"{p.name} needs zero_one_valued then {wanted_proof}")
        first, second = rule.proofs
        inputs, (zero_one,) = first.bind(bound)
        if inputs != (base,):
            fail(first.line, "zero_one_valued must classify the matched base")
        inputs, _ = second.bind(bound)
        if inputs != (width, cmp, literal):
            fail(second.line, f"{wanted_proof} must check the matched width, predicate and literal")
        wanted = "keep_zero_one" if p.name == "zero_one_add_one_keep" else "zero_one_not"
        require_form(r, wanted, 2)
        if (bound.ref(r.args[0], "int_type", r.line),
                bound.ref(r.args[1], "zero_one_value", r.line)) != (width, zero_one):
            fail(r.line, f"{wanted} must preserve the matched width and proven value")
        return p.name
    if p.name == "zero_one_multiply":
        require_form(p, p.name, 3)
        width, lhs, rhs = (bound.bind(a, k, p.line)
                           for a, k in zip(p.args, ("int_type", "value", "value")))
        if tuple(proof.name for proof in rule.proofs) != ("zero_one_valued",) * 2:
            fail(p.line, "zero-one multiply needs two zero_one_valued proofs")
        captures = []
        for proof, operand in zip(rule.proofs, (lhs, rhs)):
            inputs, (capture,) = proof.bind(bound)
            if inputs != (operand,):
                fail(proof.line,
                     "zero_one_valued must classify each matched operand in order")
            captures.append(capture)
        require_form(r, "and_zero_one", 3)
        refs = (bound.ref(r.args[0], "int_type", r.line),
                bound.ref(r.args[1], "zero_one_value", r.line),
                bound.ref(r.args[2], "zero_one_value", r.line))
        if refs != (width, *captures):
            fail(r.line, "and_zero_one must preserve the matched width and both proven values")
        return p.name
    require_form(p, p.name, 4)
    kinds = ("int_type", "predicate", "value", "immediate")
    width, cmp, operand, literal = (bound.bind(a, k, p.line)
                                    for a, k in zip(p.args, kinds))
    wanted_proof = ("zero_one_is_one" if p.name == "zero_one_compare_equal"
                    else "zero_one_is_not_one")
    if tuple(proof.name for proof in rule.proofs) != ("zero_one_valued", wanted_proof):
        fail(p.line, f"{p.name} needs zero_one_valued then {wanted_proof}")
    first, second = rule.proofs
    inputs, (zero_one,) = first.bind(bound)
    if inputs != (operand,):
        fail(first.line, "zero_one_valued must classify the matched operand")
    inputs, _ = second.bind(bound)
    if inputs != (cmp, literal):
        fail(second.line, f"{wanted_proof} must check the matched predicate and literal")
    wanted = "keep_zero_one" if p.name == "zero_one_compare_equal" else "zero_one_not"
    require_form(r, wanted, 2)
    if (bound.ref(r.args[0], "int_type", r.line),
            bound.ref(r.args[1], "zero_one_value", r.line)) != (width, zero_one):
        fail(r.line, f"{wanted} must preserve the matched width and proven zero-one value")
    return p.name


def lower_expr(rule: Rule) -> str:
    """Check capture flow for exactly the scalar recipes used by AIR today."""
    p, r = rule.pattern, rule.replacement
    if p.name in STRUCTURAL_RECIPES:
        return lower_structural_recipe(rule)
    if p.name in ARITH_RECIPES:
        return lower_arith(rule)
    if p.name == "xor_literal_compare":
        return lower_xor_literal_compare(rule)
    if p.name in ("logical_inverse_and", "logical_inverse_or", "logical_inverse_xor"):
        return lower_logical_inverse(rule)
    if p.name in ("zero_one_compare_equal", "zero_one_compare_not",
                  "zero_one_multiply", "select_zero_one_value",
                  "zero_one_add_one_keep", "zero_one_add_one_negate",
                  "zero_one_or_sum", "zero_one_xor_one", "zero_one_one_minus",
                  "zero_one_or_one"):
        return lower_zero_one(rule)
    g = rule.require
    bound = Captures()
    if p.name in ("and_complement", "or_complement", "xor_complement"):
        require_form(p, p.name, 3)
        width, lhs, rhs = (bound.bind(a, k, p.line)
                           for a, k in zip(p.args, ("int_type", "value", "value")))
        require_form(g, "complement_pair", 3)
        if tuple(bound.ref(a, k, g.line) for a, k in
                 zip(g.args, ("int_type", "value", "value"))) != (width, lhs, rhs):
            fail(g.line, "complement_pair must prove the matched width and ordered operands")
        wanted = "zero" if p.name == "and_complement" else "all_bits"
        require_form(r, wanted, 1)
        if bound.ref(r.args[0], "int_type", r.line) != width:
            fail(r.line, f"{wanted} must use the matched result width")
        return p.name
    if p.name == "or_and_xor":
        require_form(p, "or_and_xor", 3)
        width, lhs, rhs = (bound.bind(a, k, p.line)
                           for a, k in zip(p.args, ("int_type", "value", "value")))
        require_form(g, "union_intersection_pair", 3)
        if tuple(bound.ref(a, k, g.line) for a, k in
                 zip(g.args, ("int_type", "value", "value"))) != (width, lhs, rhs):
            fail(g.line, "union_intersection_pair must prove the matched width and operand pair")
        require_form(r, "xor_operands", 3)
        if tuple(bound.ref(a, k, r.line) for a, k in
                 zip(r.args, ("int_type", "value", "value"))) != (width, lhs, rhs):
            fail(r.line, "xor_operands must preserve the width and matched operand pair")
        return p.name
    if p.name == "nested_xor":
        require_form(p, "nested_xor", 3)
        width, inner, rhs = (bound.bind(a, k, p.line)
                             for a, k in zip(p.args, ("int_type", "value", "value")))
        require_form(g, "xor_rhs_pair", 4)
        inputs, (source,) = g.bind(bound)
        if inputs != (width, inner, rhs):
            fail(g.line, "xor_rhs_pair must prove the matched width, inner value and RHS")
        require_form(r, "xor_cancelled", 2)
        if (bound.ref(r.args[0], "int_type", r.line),
                bound.ref(r.args[1], "value", r.line)) != (width, source):
            fail(r.line, "xor_cancelled must keep the width and proven source")
        return p.name
    if p.name in ("or_absorbed", "and_absorbed"):
        require_form(p, p.name, 3)
        width, operand, inner = (bound.bind(a, k, p.line)
                                 for a, k in zip(p.args, ("int_type", "value", "value")))
        proof = "and_contains_operand" if p.name == "or_absorbed" else "or_contains_operand"
        require_form(g, proof, 3)
        if tuple(bound.ref(a, k, g.line) for a, k in
                 zip(g.args, ("int_type", "value", "value"))) != (width, inner, operand):
            fail(g.line, f"{proof} must prove the matched width, inner value and surviving operand")
        require_form(r, "keep_lhs", 2)
        if (bound.ref(r.args[0], "int_type", r.line),
                bound.ref(r.args[1], "value", r.line)) != (width, operand):
            fail(r.line, "keep_lhs must retain the matched width and surviving operand")
        return p.name
    if p.name == "compare_nar":
        require_form(p, p.name, 4)
        width, comparison, operand, literal = (
            bound.bind(a, k, p.line)
            for a, k in zip(p.args, ("int_type", "predicate", "value", "immediate")))
        require_form(g, "nar_compare_result", 4)
        inputs, (result,) = g.bind(bound)
        if inputs != (width, comparison, literal):
            fail(g.line, "nar_compare_result must prove the matched width, predicate and literal")
        require_form(r, "const", 2)
        if (bound.ref(r.args[0], "int_type", r.line) != width or
                bound.ref(r.args[1], "immediate", r.line) != result):
            fail(r.line, "const must use the matched width and the proven result")
        return p.name
    if p.name in ("sub", "xor"):
        require_form(p, p.name, 3)
        width, lhs, rhs = (bound.bind(a, k, p.line)
                           for a, k in zip(p.args, ("int_type", "value", "value")))
        require_form(g, "same_value", 2)
        if tuple(bound.ref(a, "value", g.line) for a in g.args) != (lhs, rhs):
            fail(g.line, "same_value must compare the matched operands")
        require_form(r, "zero", 1)
        if bound.ref(r.args[0], "int_type", r.line) != width:
            fail(r.line, "zero must use the matched result width")
        return p.name
    if p.name == "mul":
        require_form(p, "mul", 3)
        width, operand, factor = (bound.bind(a, k, p.line)
                                  for a, k in zip(p.args, ("int_type", "value", "immediate")))
        require_form(g, "pow2_exponent", 3)
        if (bound.ref(g.args[0], "int_type", g.line),
                bound.ref(g.args[1], "immediate", g.line)) != (width, factor):
            fail(g.line, "pow2_exponent must check the matched width and factor")
        exponent = bound.bind(g.args[2], "shift_amount", g.line)
        require_form(r, "shift_left", 3)
        args = tuple(bound.ref(a, k, r.line)
                     for a, k in zip(r.args, ("int_type", "value", "shift_amount")))
        if args != (width, operand, exponent):
            fail(r.line, "shift_left must use the matched width and operand and the proven exponent")
        return p.name
    if p.name == "nested_add":
        require_form(p, "nested_add", 4)
        width, operand, first, second = (bound.bind(a, k, p.line) for a, k in
                                         zip(p.args, ("int_type", "value", "immediate", "immediate")))
        require_form(g, "sum_immediates", 4)
        args = tuple(bound.ref(a, k, g.line) for a, k in
                     zip(g.args[:3], ("int_type", "immediate", "immediate")))
        if args != (width, first, second):
            fail(g.line, "sum_immediates must use the matched width and both ordered immediates")
        total = bound.bind(g.args[3], "immediate", g.line)
        require_form(r, "add_immediate", 3)
        args = tuple(bound.ref(a, k, r.line)
                     for a, k in zip(r.args, ("int_type", "value", "immediate")))
        if args != (width, operand, total):
            fail(r.line, "add_immediate must use the matched width and operand and the proven sum")
        return p.name
    if p.name == "and_mask_equalities":
        require_form(p, "and_mask_equalities", 6)
        kinds = ("int_type", "value") + ("immediate",) * 4
        width, operand, lm, lv, rm, rv = (bound.bind(a, k, p.line)
                                         for a, k in zip(p.args, kinds))
        require_form(g, "merge_compact_masks", 7)
        guard = tuple(bound.ref(a, k, g.line) for a, k in
                      zip(g.args[:5], ("int_type",) + ("immediate",) * 4))
        if guard != (width, lm, lv, rm, rv):
            fail(g.line, "merge_compact_masks must prove both ordered masks and values")
        mask, value = (bound.bind(a, "immediate", g.line) for a in g.args[5:])
        require_form(r, "masked_equal", 4)
        args = tuple(bound.ref(a, k, r.line) for a, k in
                     zip(r.args, ("int_type", "value", "immediate", "immediate")))
        if args != (width, operand, mask, value):
            fail(r.line, "masked_equal must preserve width, operand and the proven mask and value")
        return p.name
    if p.name == "or_masked_word":
        require_form(p, "or_masked_word", 4)
        width, operand, keep, forced = (bound.bind(a, k, p.line) for a, k in
                                        zip(p.args, ("int_type", "value", "immediate", "immediate")))
        require_form(g, "covers_word", 3)
        guard = tuple(bound.ref(a, k, g.line) for a, k in
                      zip(g.args, ("int_type", "immediate", "immediate")))
        if guard != (width, keep, forced):
            fail(g.line, "covers_word must prove the matched width and both ordered masks")
        require_form(r, "or_immediate", 3)
        args = tuple(bound.ref(a, k, r.line) for a, k in
                     zip(r.args, ("int_type", "value", "immediate")))
        if args != (width, operand, forced):
            fail(r.line, "or_immediate must preserve width, operand and the outer literal")
        return p.name
    if p.name in ("union_masked_words", "xor_masked_words"):
        require_form(p, p.name, 4)
        width, operand, lhs_mask, rhs_mask = (bound.bind(a, k, p.line) for a, k in
            zip(p.args, ("int_type", "value", "immediate", "immediate")))
        is_union = p.name == "union_masked_words"
        proof_name = "compact_mask_union" if is_union else "compact_mask_difference"
        require_form(g, proof_name, 4)
        inputs, (combined,) = g.bind(bound)
        if inputs != (width, lhs_mask, rhs_mask):
            fail(g.line, f"{proof_name} must prove the matched width and both ordered masks")
        require_form(r, "and_immediate", 3)
        args = tuple(bound.ref(a, k, r.line) for a, k in
                     zip(r.args, ("int_type", "value", "immediate")))
        if args != (width, operand, combined):
            fact = "union" if is_union else "symmetric difference"
            fail(r.line, f"and_immediate must use the matched word and the proven {fact}")
        return p.name
    if p.name == "udiv_selected_literals":
        require_form(p, "udiv_selected_literals", 5)
        kinds = ("int_type", "value", "value", "immediate", "immediate")
        width, dividend, truth, yes, no = (bound.bind(a, k, p.line)
                                           for a, k in zip(p.args, kinds))
        require_form(g, "selected_power_shifts", 5)
        proof_inputs, proof_outputs = g.bind(bound)
        if proof_inputs != (width, yes, no):
            fail(g.line, "selected_power_shifts must prove the matched width and ordered arms")
        require_form(r, "shift_right_selected", 5)
        args = tuple(bound.ref(a, k, r.line) for a, k in
                     zip(r.args, ("int_type", "value", "value", "shift_amount", "shift_amount")))
        if args != (width, dividend, truth, *proof_outputs):
            fail(r.line, "shift_right_selected must preserve width, dividend, truth and proven arm order")
        return p.name
    if p.name == "one_hot_literal_compare":
        require_form(p, "one_hot_literal_compare", 5)
        kinds = ("int_type", "predicate", "value", "immediate", "immediate")
        width, cmp, masked, mask, literal = (bound.bind(a, k, p.line)
                                             for a, k in zip(p.args, kinds))
        require_form(g, "one_hot_compare_predicate", 5)
        inputs, outputs = g.bind(bound)
        if inputs != (width, cmp, mask, literal):
            fail(g.line, "one_hot_compare_predicate must prove the matched width, predicate and literals")
        require_form(r, "compare_masked_zero", 3)
        args = tuple(bound.ref(a, k, r.line) for a, k in
                     zip(r.args, ("int_type", "predicate", "value")))
        if args != (width, outputs[0], masked):
            fail(r.line, "compare_masked_zero must preserve width, the proven predicate and the masked value")
        return p.name
    if p.name == "logical_shift_mask_compare":
        require_form(p, "logical_shift_mask_compare", 6)
        kinds = ("int_type", "predicate", "value") + ("immediate",) * 3
        width, cmp, operand, count, mask, literal = (bound.bind(a, k, p.line)
                                                      for a, k in zip(p.args, kinds))
        require_form(g, "compact_shifted_mask", 7)
        inputs, outputs = g.bind(bound)
        if inputs != (width, cmp, count, mask, literal):
            fail(g.line, "compact_shifted_mask must prove the matched width, predicate and ordered literals")
        require_form(r, "compare_shifted_mask", 5)
        args = tuple(bound.ref(a, k, r.line) for a, k in
                     zip(r.args, ("int_type", "predicate", "value", "immediate", "immediate")))
        if args != (width, cmp, operand, *outputs):
            fail(r.line, "compare_shifted_mask must preserve width, predicate, operand and both proven literals")
        return p.name
    if p.name == "truth_masked_shift":
        require_form(p, "truth_masked_shift", 4)
        kinds = ("int_type", "value", "immediate", "immediate")
        width, operand, count, mask = (bound.bind(a, k, p.line)
                                       for a, k in zip(p.args, kinds))
        require_form(g, "compact_truth_shifted_mask", 4)
        inputs, (shifted,) = g.bind(bound)
        if inputs != (width, count, mask):
            fail(g.line, "compact_truth_shifted_mask must prove the matched width, count and mask")
        require_form(r, "truth_shifted_mask", 3)
        args = tuple(bound.ref(a, k, r.line) for a, k in
                     zip(r.args, ("int_type", "value", "immediate")))
        if args != (width, operand, shifted):
            fail(r.line, "truth_shifted_mask must preserve width and operand and use the proven mask")
        return p.name
    if p.name == "masked_zero_compare":
        require_form(p, "masked_zero_compare", 5)
        kinds = ("int_type", "predicate", "value", "immediate", "immediate")
        width, cmp, operand, mask, zero = (bound.bind(a, k, p.line)
                                           for a, k in zip(p.args, kinds))
        require_form(g, "top_bit_zero_predicate", 5)
        inputs, (new_cmp,) = g.bind(bound)
        if inputs != (width, cmp, mask, zero):
            fail(g.line, "top_bit_zero_predicate must prove the matched width, predicate and literals")
        require_form(r, "signed_compare_zero", 4)
        args = tuple(bound.ref(a, k, r.line) for a, k in
                     zip(r.args, ("int_type", "predicate", "value", "immediate")))
        if args != (width, new_cmp, operand, zero):
            fail(r.line, "signed_compare_zero must preserve the matched width, proven predicate, operand and zero")
        return p.name
    if p.name == "zero32_mask_compare":
        require_form(p, "zero32_mask_compare", 6)
        kinds = ("int_type", "predicate", "value", "immediate", "immediate", "immediate")
        width, cmp, operand, extent, mask, zero = (bound.bind(a, k, p.line)
                                                   for a, k in zip(p.args, kinds))
        require_form(g, "zero32_bit_shift", 6)
        inputs, (count,) = g.bind(bound)
        if inputs != (width, cmp, extent, mask, zero):
            fail(g.line, "zero32_bit_shift must prove the matched width, predicate and narrow origin")
        require_form(r, "shift_right", 3)
        args = tuple(bound.ref(a, k, r.line) for a, k in
                     zip(r.args, ("int_type", "value", "shift_amount")))
        if args != (width, operand, count):
            fail(r.line, "shift_right must use the matched word and proven count")
        return p.name
    if p.name == "bit_select":
        require_form(p, "bit_select", 4)
        kinds = ("int_type", "value", "value", "immediate")
        width, lhs, rhs, mask = (bound.bind(a, k, p.line) for a, k in zip(p.args, kinds))
        require_form(g, "bit_select_mask_pair", 4)
        if tuple(bound.ref(a, k, g.line) for a, k in zip(g.args, kinds)) != (width, lhs, rhs, mask):
            fail(g.line, "bit_select_mask_pair must prove the matched width, operands and mask")
        require_form(r, "blend_by_mask", 4)
        if tuple(bound.ref(a, k, r.line) for a, k in zip(r.args, kinds)) != (width, lhs, rhs, mask):
            fail(r.line, "blend_by_mask must preserve the matched width, operands and mask")
        return p.name
    if p.name in ("double_neg", "double_not"):
        require_form(p, p.name, 2)
        width, operand = (bound.bind(a, k, p.line) for a, k in zip(p.args, ("int_type", "value")))
        require_form(g, "double_unary_self", 2)
        if tuple(bound.ref(a, k, g.line) for a, k in zip(g.args, ("int_type", "value"))) != (width, operand):
            fail(g.line, "double_unary_self must prove the matched width and operand")
        require_form(r, "keep_lhs", 2)
        if tuple(bound.ref(a, k, r.line) for a, k in zip(r.args, ("int_type", "value"))) != (width, operand):
            fail(r.line, "keep_lhs must retain the matched width and operand")
        return p.name
    if p.name in ("demorgan_and", "demorgan_or"):
        require_form(p, p.name, 3)
        kinds = ("int_type", "value", "value")
        width, lhs, rhs = (bound.bind(a, k, p.line) for a, k in zip(p.args, kinds))
        require_form(g, "demorgan_pair", 3)
        if tuple(bound.ref(a, k, g.line) for a, k in zip(g.args, kinds)) != (width, lhs, rhs):
            fail(g.line, "demorgan_pair must prove the matched width and ordered operands")
        wanted = "not_or" if p.name == "demorgan_and" else "not_and"
        require_form(r, wanted, 3)
        if tuple(bound.ref(a, k, r.line) for a, k in zip(r.args, kinds)) != (width, lhs, rhs):
            fail(r.line, f"{wanted} must preserve the matched width and ordered operands")
        return p.name
    if p.name in ("nested_zext", "nested_sext", "nested_zext_sext", "nested_sext_zext"):
        require_form(p, p.name, 4)
        kinds = ("int_type", "value", "immediate", "immediate")
        width, operand, inner_w, outer_w = (bound.bind(a, k, p.line) for a, k in zip(p.args, kinds))
        widening = p.name in ("nested_zext", "nested_sext")
        proof = "redundant_extension" if widening else "truncating_extension"
        proof_kinds = kinds if widening else ("int_type", "immediate", "immediate")
        require_form(g, proof, len(proof_kinds))
        checked = ((width, operand, inner_w, outer_w) if widening
                   else (width, inner_w, outer_w))
        if tuple(bound.ref(a, k, g.line) for a, k in zip(g.args, proof_kinds)) != checked:
            fail(g.line, f"{proof} must prove the matched width, operand and extension widths")
        wanted = ("zext_once" if p.name in ("nested_zext", "nested_zext_sext")
                  else "sext_once")
        require_form(r, wanted, 3)
        if tuple(bound.ref(a, k, r.line) for a, k in zip(r.args, ("int_type", "value", "immediate"))) != (
                width, operand, outer_w):
            fail(r.line, f"{wanted} must preserve the matched width, operand and outer width")
        return p.name
    if p.name == "boolean_ext":
        require_form(p, p.name, 3)
        kinds = ("int_type", "value", "immediate")
        width, operand, ext_w = (bound.bind(a, k, p.line) for a, k in zip(p.args, kinds))
        require_form(g, "boolean_extension", 2)
        if tuple(bound.ref(a, k, g.line) for a, k in zip(g.args, ("int_type", "immediate"))) != (
                width, ext_w):
            fail(g.line, "boolean_extension must prove the matched width and extension width")
        require_form(r, "keep_lhs", 2)
        if tuple(bound.ref(a, k, r.line) for a, k in zip(r.args, ("int_type", "value"))) != (width, operand):
            fail(r.line, "keep_lhs must retain the matched width and boolean operand")
        return p.name
    if p.name == "icmp_extension_pair":
        require_form(p, p.name, 4)
        kinds = ("int_type", "predicate", "value", "value")
        width, comparison, lhs, rhs = (bound.bind(a, k, p.line) for a, k in zip(p.args, kinds))
        require_form(g, "icmp_extension_sources", 7)
        inputs, outputs = g.bind(bound)
        if inputs != (width, comparison, lhs, rhs):
            fail(g.line, "icmp_extension_sources must prove the matched width, predicate "
                         "and both operands")
        require_form(r, "compare_values", 4)
        args = tuple(bound.ref(a, k, r.line) for a, k in
                     zip(r.args, ("int_type", "predicate", "value", "value")))
        if args != (width, outputs[2], outputs[0], outputs[1]):
            fail(r.line, "compare_values must use the matched width, the proven predicate "
                         "and both proven source values")
        return p.name
    if p.name in EXTENSION_PAIR_MATCH:
        ext, outer, _macro, _rule = EXTENSION_PAIR_MATCH[p.name]
        require_form(p, p.name, 5)
        kinds = ("int_type", "value", "value", "immediate", "immediate")
        width, lhs, rhs, lhs_bytes, rhs_bytes = (
            bound.bind(a, k, p.line) for a, k in zip(p.args, kinds))
        require_form(g, "matching_extension_pair", 4)
        inputs, (proven_bytes,) = g.bind(bound)
        if inputs != (width, lhs_bytes, rhs_bytes):
            fail(g.line, "matching_extension_pair must prove the matched width and both extension widths")
        require_form(r, f"{ext}_bitwise_{outer}", 4)
        args = tuple(bound.ref(a, k, r.line) for a, k in
                     zip(r.args, ("int_type", "value", "value", "immediate")))
        if args != (width, lhs, rhs, proven_bytes):
            fail(r.line, f"{ext}_bitwise_{outer} must preserve width and both matched extension "
                         "values and use the proven byte width")
        return p.name
    if p.name in ("zext_pair_compare", "sext_pair_compare"):
        ext = "zext" if p.name == "zext_pair_compare" else "sext"
        require_form(p, p.name, 5)
        kinds = ("int_type", "predicate", "value", "value", "immediate")
        width, comparison, lhs, rhs, ext_bytes = (
            bound.bind(a, k, p.line) for a, k in zip(p.args, kinds))
        require_form(g, f"{ext}_compare_sources", 7)
        inputs, outputs = g.bind(bound)
        if inputs != (width, ext_bytes, comparison):
            fail(g.line, f"{ext}_compare_sources must prove the matched width, "
                         "extension width and predicate")
        require_form(r, "compare_narrow", 5)
        args = tuple(bound.ref(a, k, r.line) for a, k in
                     zip(r.args, ("int_type", "predicate", "value", "value", "type")))
        if args != (width, outputs[2], outputs[0], outputs[1], outputs[3]):
            fail(r.line, "compare_narrow must use the matched width, the proven predicate, "
                         "both proven sources and the proven narrow type")
        return p.name
    if p.name == "masked_pair_compare":
        require_form(p, p.name, 5)
        kinds = ("int_type", "predicate", "value", "value", "immediate")
        width, comparison, lhs, rhs, mask = (
            bound.bind(a, k, p.line) for a, k in zip(p.args, kinds))
        require_form(g, "masked_compare_type", 5)
        inputs, outputs = g.bind(bound)
        if inputs != (width, mask, comparison):
            fail(g.line, "masked_compare_type must prove the matched width, mask and predicate")
        require_form(r, "compare_narrow", 5)
        args = tuple(bound.ref(a, k, r.line) for a, k in
                     zip(r.args, ("int_type", "predicate", "value", "value", "type")))
        if args != (width, outputs[1], lhs, rhs, outputs[0]):
            fail(r.line, "compare_narrow must use the matched width, the proven predicate, "
                         "both matched operands and the proven narrow type")
        return p.name
    if p.name == "mixed_extension_pair_compare":
        require_form(p, p.name, 5)
        kinds = ("int_type", "predicate", "value", "value", "immediate")
        width, comparison, lhs, rhs, ext_bytes = (
            bound.bind(a, k, p.line) for a, k in zip(p.args, kinds))
        require_form(g, "mixed_extension_sources", 6)
        inputs, outputs = g.bind(bound)
        if inputs != (width, ext_bytes, comparison):
            fail(g.line, "mixed_extension_sources must prove the matched width, "
                         "extension width and predicate")
        require_form(r, "compare_narrow", 5)
        args = tuple(bound.ref(a, k, r.line) for a, k in
                     zip(r.args, ("int_type", "predicate", "value", "value", "type")))
        if args != (width, comparison, outputs[0], outputs[1], outputs[2]):
            fail(r.line, "compare_narrow must use the matched width and predicate, "
                         "both proven sources and the proven narrow type")
        return p.name
    if p.name == "shr_pair_compare":
        require_form(p, p.name, 5)
        kinds = ("int_type", "predicate", "value", "value", "immediate")
        width, comparison, lhs, rhs, shift = (
            bound.bind(a, k, p.line) for a, k in zip(p.args, kinds))
        require_form(g, "shr_compare_type", 5)
        inputs, outputs = g.bind(bound)
        if inputs != (width, shift, comparison):
            fail(g.line, "shr_compare_type must prove the matched width, shift count "
                         "and predicate")
        require_form(r, "compare_narrow", 5)
        args = tuple(bound.ref(a, k, r.line) for a, k in
                     zip(r.args, ("int_type", "predicate", "value", "value", "type")))
        if args != (width, outputs[1], lhs, rhs, outputs[0]):
            fail(r.line, "compare_narrow must use the matched width, the proven predicate, "
                         "both matched operands and the proven narrow type")
        return p.name
    if p.name == "sext_zext_chain_pair":
        require_form(p, p.name, 6)
        kinds = ("int_type", "predicate", "value", "value", "immediate", "immediate")
        width, comparison, lhs, rhs, inner_bytes, outer_bytes = (
            bound.bind(a, k, p.line) for a, k in zip(p.args, kinds))
        require_form(g, "cast_chain_compare_sources", 8)
        inputs, outputs = g.bind(bound)
        if inputs != (width, inner_bytes, outer_bytes, comparison):
            fail(g.line, "cast_chain_compare_sources must prove the matched width, both "
                         "chain widths and predicate")
        require_form(r, "compare_narrow", 5)
        args = tuple(bound.ref(a, k, r.line) for a, k in
                     zip(r.args, ("int_type", "predicate", "value", "value", "type")))
        if args != (width, outputs[2], outputs[0], outputs[1], outputs[3]):
            fail(r.line, "compare_narrow must use the matched width, the proven predicate, "
                         "both proven sources and the proven narrow type")
        return p.name
    if p.name in ("and_mask_compare", "or_mask_literal_compare"):
        to_or = p.name == "and_mask_compare"
        require_form(p, p.name, 5)
        kinds = ("type", "predicate", "value", "immediate", "immediate")
        word, comparison, operand, mask, literal = (
            bound.bind(a, k, p.line) for a, k in zip(p.args, kinds))
        proof = "mask_compare_or" if to_or else "mask_compare_and"
        require_form(g, proof, 7)
        inputs, outputs = g.bind(bound)
        if inputs != (word, comparison, mask, literal):
            fail(g.line, f"{proof} must prove the matched word type, predicate, "
                         "mask and literal")
        wanted = "or_mask_compare" if to_or else "and_mask_compare_fold"
        require_form(r, wanted, 6)
        args = tuple(bound.ref(a, k, r.line) for a, k in
                     zip(r.args, ("type", "predicate", "value", "immediate",
                                  "immediate", "type")))
        if args != (word, comparison, operand, *outputs):
            fail(r.line, f"{wanted} must preserve word type, predicate and operand "
                         "and use the proven mask, literal and narrow type")
        if wanted in MATERIALIZING_REWRITES and (
                bound.kinds.get(r.args[0].name) != "type" or
                r.args[0].name not in {a.name for a in g.inputs}):
            fail(r.line, f"{wanted} materializes at the word type: pass the same "
                         "type capture the proof consumed, not a matched width")
        return p.name
    if p.name == "shl_masked_compare":
        require_form(p, p.name, 6)
        kinds = ("type", "predicate", "value", "immediate", "immediate",
                 "immediate")
        word, comparison, operand, shift, mask, literal = (
            bound.bind(a, k, p.line) for a, k in zip(p.args, kinds))
        require_form(g, "shl_and_commutes", 8)
        inputs, outputs = g.bind(bound)
        if inputs != (word, comparison, shift, mask, literal):
            fail(g.line, "shl_and_commutes must prove the matched width, predicate, "
                         "shift, mask and literal")
        require_form(r, "commuted_and_compare", 6)
        args = tuple(bound.ref(a, k, r.line) for a, k in
                     zip(r.args, ("type", "predicate", "value", "immediate",
                                  "immediate", "type")))
        if args != (word, comparison, operand, outputs[1], outputs[2], outputs[0]):
            fail(r.line, "commuted_and_compare must preserve word type, predicate and "
                         "operand and use the proven mask, literal and narrow type")
        if bound.kinds.get(r.args[0].name) != "type" or \
                r.args[0].name not in {a.name for a in g.inputs}:
            fail(r.line, "commuted_and_compare materializes at the word type: pass "
                         "the same type capture the proof consumed, not a matched width")
        return p.name
    if p.name == "shr_mask_compare":
        require_form(p, p.name, 5)
        kinds = ("type", "predicate", "value", "immediate", "immediate")
        word, comparison, shifted, mask, shift = (
            bound.bind(a, k, p.line) for a, k in zip(p.args, kinds))
        require_form(g, "shr_mask_narrow", 5)
        inputs, outputs = g.bind(bound)
        if inputs != (word, shift, mask):
            fail(g.line, "shr_mask_narrow must prove the matched width, shift count "
                         "and mask")
        require_form(r, "shr_mask_narrowed", 5)
        args = tuple(bound.ref(a, k, r.line) for a, k in
                     zip(r.args, ("type", "predicate", "value", "immediate",
                                  "type")))
        if args != (word, comparison, shifted, outputs[1], outputs[0]):
            fail(r.line, "shr_mask_narrowed must preserve word type, predicate and "
                         "shifted value and use the proven mask and narrow type")
        if bound.kinds.get(r.args[0].name) != "type" or \
                r.args[0].name not in {a.name for a in g.inputs}:
            fail(r.line, "shr_mask_narrowed materializes at the word type: pass the "
                         "same type capture the proof consumed, not a matched width")
        return p.name
    if p.name in ("shr_shl_pair", "shl_shr_pair"):
        require_form(p, p.name, 3)
        width, operand, shift = (
            bound.bind(a, k, p.line) for a, k in
            zip(p.args, ("int_type", "value", "immediate")))
        proof = ("shr_shl_roundtrip_mask" if p.name == "shr_shl_pair"
                 else "shl_shr_roundtrip_mask")
        require_form(g, proof, 4)
        inputs, outputs = g.bind(bound)
        if inputs != (width, shift):
            fail(g.line, f"{proof} must prove the matched width and shift count")
        require_form(r, "and_immediate", 3)
        if tuple(bound.ref(a, k, r.line) for a, k in
                 zip(r.args, ("int_type", "value", "immediate"))) != (
                     width, operand, outputs[1]):
            fail(r.line, "and_immediate must preserve width and operand and use the "
                         "proven mask")
        return p.name
    if p.name == "shl_and_shr_chain":
        require_form(p, p.name, 4)
        width, operand, mask, shift = (
            bound.bind(a, k, p.line) for a, k in
            zip(p.args, ("int_type", "value", "immediate", "immediate")))
        require_form(g, "mask_shift_chain_mask", 5)
        inputs, outputs = g.bind(bound)
        if inputs != (width, mask, shift):
            fail(g.line, "mask_shift_chain_mask must prove the matched width, mask "
                         "and shift count")
        require_form(r, "and_immediate", 3)
        if tuple(bound.ref(a, k, r.line) for a, k in
                 zip(r.args, ("int_type", "value", "immediate"))) != (
                     width, operand, outputs[1]):
            fail(r.line, "and_immediate must preserve width and operand and use the "
                         "proven folded mask")
        return p.name
    if p.name in ("add_literal_compare", "sub_literal_compare"):
        is_add = p.name == "add_literal_compare"
        require_form(p, p.name, 5)
        kinds = ("int_type", "predicate", "value", "immediate", "immediate")
        width, comparison, operand, amount, literal = (
            bound.bind(a, k, p.line) for a, k in zip(p.args, kinds))
        proof = "add_compare_commutes" if is_add else "sub_compare_commutes"
        require_form(g, proof, 5)
        inputs, (adjusted,) = g.bind(bound)
        if inputs != (width, comparison, amount, literal):
            fail(g.line, f"{proof} must prove the matched width, predicate, constant "
                         "and literal")
        require_form(r, "compare_immediate", 4)
        if tuple(bound.ref(a, k, r.line) for a, k in
                 zip(r.args, ("int_type", "predicate", "value", "immediate"))) != (
                     width, comparison, operand, adjusted):
            fail(r.line, "compare_immediate must preserve width, predicate and operand "
                         "and use the proven literal")
        return p.name
    if p.name in ("nested_shl", "nested_shr", "nested_sar"):
        require_form(p, p.name, 4)
        kinds = ("int_type", "value", "immediate", "immediate")
        width, operand, first, second = (bound.bind(a, k, p.line) for a, k in zip(p.args, kinds))
        require_form(g, "combined_shift_amount", 4)
        inputs, (total,) = g.bind(bound)
        if inputs != (width, first, second):
            fail(g.line, "combined_shift_amount must prove the matched width and ordered shift counts")
        wanted = {"nested_shl": "shift_left", "nested_shr": "shift_right", "nested_sar": "shift_arith_right"}[p.name]
        require_form(r, wanted, 3)
        if tuple(bound.ref(a, k, r.line) for a, k in zip(r.args, ("int_type", "value", "shift_amount"))) != (
                width, operand, total):
            fail(r.line, f"{wanted} must preserve width and operand and use the proven total shift")
        return p.name
    if p.name == "udiv_pow2":
        require_form(p, "udiv_pow2", 3)
        width, dividend, divisor = (bound.bind(a, k, p.line) for a, k in zip(p.args, ("int_type", "value", "immediate")))
        require_form(g, "udiv_pow2_shift_amount", 3)
        inputs, (count,) = g.bind(bound)
        if inputs != (width, divisor):
            fail(g.line, "udiv_pow2_shift_amount must prove the matched width and divisor")
        require_form(r, "shift_right", 3)
        if tuple(bound.ref(a, k, r.line) for a, k in zip(r.args, ("int_type", "value", "shift_amount"))) != (
                width, dividend, count):
            fail(r.line, "shift_right must preserve width and dividend and use the proven shift count")
        return p.name
    if p.name == "umod_pow2":
        require_form(p, "umod_pow2", 3)
        width, dividend, divisor = (bound.bind(a, k, p.line) for a, k in zip(p.args, ("int_type", "value", "immediate")))
        require_form(g, "umod_pow2_mask_value", 3)
        inputs, (mask,) = g.bind(bound)
        if inputs != (width, divisor):
            fail(g.line, "umod_pow2_mask_value must prove the matched width and divisor")
        require_form(r, "and_immediate", 3)
        if tuple(bound.ref(a, k, r.line) for a, k in zip(r.args, ("int_type", "value", "immediate"))) != (
                width, dividend, mask):
            fail(r.line, "and_immediate must preserve width and dividend and use the proven mask")
        return p.name
    if p.name == "self_compare":
        require_form(p, "self_compare", 4)
        kinds = ("int_type", "predicate", "value", "value")
        width, cmp, lhs, rhs = (bound.bind(a, k, p.line) for a, k in zip(p.args, kinds))
        require_form(g, "self_compare_result", 5)
        inputs, (result,) = g.bind(bound)
        if inputs != (width, cmp, lhs, rhs):
            fail(g.line, "self_compare_result must prove the matched width, predicate and operands")
        require_form(r, "const", 2)
        if (bound.ref(r.args[0], "int_type", r.line) != width or
                bound.ref(r.args[1], "immediate", r.line) != result):
            fail(r.line, "const must use the matched width and proven boolean result")
        return p.name
    if p.name in MINMAX_PAIR:
        require_form(p, p.name, 3)
        width, lhs, rhs = (bound.bind(a, k, p.line)
                           for a, k in zip(p.args, ("int_type", "value", "value")))
        require_form(g, "minmax_select_pair", 5)
        inputs, outputs = g.bind(bound)
        if inputs != (width, lhs, rhs):
            fail(g.line, "minmax_select_pair must prove the matched width and both select operands")
        require_form(r, "minmax_pair_result", 3)
        if tuple(bound.ref(a, k, r.line) for a, k in
                 zip(r.args, ("int_type", "value", "value"))) != (width, *outputs):
            fail(r.line, "minmax_pair_result must keep the width and use both proven values")
        return p.name
    if p.name == "select_neg_zero":
        require_form(p, "select_neg_zero", 4)
        kinds = ("int_type", "predicate", "value", "immediate")
        width, cmp, selected, zero = (bound.bind(a, k, p.line) for a, k in zip(p.args, kinds))
        require_form(g, "select_neg_zero", 5)
        inputs, (value,) = g.bind(bound)
        if inputs != (width, cmp, selected, zero):
            fail(g.line, "select_neg_zero must prove the matched width, predicate, select and zero")
        require_form(r, "compare_values", 4)
        if tuple(bound.ref(a, k, r.line) for a, k in
                 zip(r.args, ("int_type", "predicate", "value", "immediate"))) != (
                     width, cmp, value, zero):
            fail(r.line, "compare_values must keep the width, predicate and zero and use the proven value")
        return p.name
    if p.name == "negate_literal_compare":
        require_form(p, p.name, 4)
        kinds = ("int_type", "predicate", "value", "immediate")
        width, cmp, operand, literal = (bound.bind(a, k, p.line)
                                        for a, k in zip(p.args, kinds))
        require_form(g, "negate_compare_literal", 4)
        inputs, (adjusted,) = g.bind(bound)
        if inputs != (width, cmp, literal):
            fail(g.line, "negate_compare_literal must prove the matched width, predicate and literal")
        require_form(r, "compare_immediate", 4)
        if tuple(bound.ref(a, k, r.line) for a, k in zip(r.args, kinds)) != (
                width, cmp, operand, adjusted):
            fail(r.line, "compare_immediate must preserve width, predicate and operand "
                         "and use the proven literal")
        return p.name
    if p.name == "not_zero_compare":
        require_form(p, p.name, 4)
        kinds = ("int_type", "predicate", "value", "immediate")
        width, cmp, operand, zero = (bound.bind(a, k, p.line)
                                     for a, k in zip(p.args, kinds))
        require_form(g, "complement_zero_compare", 4)
        inputs, (all_bits,) = g.bind(bound)
        if inputs != (width, cmp, zero):
            fail(g.line, "complement_zero_compare must prove the matched width, predicate and zero")
        require_form(r, "compare_immediate", 4)
        if tuple(bound.ref(a, k, r.line) for a, k in zip(r.args, kinds)) != (
                width, cmp, operand, all_bits):
            fail(r.line, "compare_immediate must preserve width, predicate and operand "
                         "and use the proven all-ones literal")
        return p.name
    if p.name == "boolean_one_equality":
        require_form(p, p.name, 4)
        kinds = ("int_type", "predicate", "value", "immediate")
        width, cmp, operand, literal = (bound.bind(a, k, p.line)
                                        for a, k in zip(p.args, kinds))
        require_form(g, "boolean_one_predicate", 3)
        if tuple(bound.ref(a, k, g.line) for a, k in
                 zip(g.args, ("int_type", "predicate", "immediate"))) != (
                width, cmp, literal):
            fail(g.line, "boolean_one_predicate must prove the matched width, predicate and literal")
        require_form(r, "keep_lhs", 2)
        if (bound.ref(r.args[0], "int_type", r.line),
                bound.ref(r.args[1], "value", r.line)) != (width, operand):
            fail(r.line, "keep_lhs must retain the matched width and boolean operand")
        return p.name
    if p.name == "select_zero_one":
        require_form(p, p.name, 4)
        kinds = ("int_type", "value", "immediate", "immediate")
        width, condition, yes, no = (bound.bind(a, k, p.line)
                                     for a, k in zip(p.args, kinds))
        require_form(g, "select_zero_one_pair", 3)
        if tuple(bound.ref(a, k, g.line) for a, k in
                 zip(g.args, ("int_type", "immediate", "immediate"))) != (width, yes, no):
            fail(g.line, "select_zero_one_pair must prove the matched width and ordered arms")
        require_form(r, "logical_not_lhs", 2)
        if (bound.ref(r.args[0], "int_type", r.line),
                bound.ref(r.args[1], "value", r.line)) != (width, condition):
            fail(r.line, "logical_not_lhs must preserve the matched width and condition")
        return p.name
    if p.name == "select_one_zero":
        require_form(p, p.name, 4)
        kinds = ("int_type", "value", "immediate", "immediate")
        width, condition, yes, no = (bound.bind(a, k, p.line)
                                     for a, k in zip(p.args, kinds))
        require_form(g, "select_one_zero_pair", 4)
        inputs, (normalized,) = g.bind(bound)
        if inputs != (width, yes, no):
            fail(g.line, "select_one_zero_pair must prove the matched width and ordered arms")
        require_form(r, "compare_immediate", 4)
        if tuple(bound.ref(a, k, r.line) for a, k in
                 zip(r.args, ("int_type", "predicate", "value", "immediate"))) != (
                     width, normalized, condition, no):
            fail(r.line, "compare_immediate must preserve width, condition and zero arm "
                         "and use the proven predicate")
        return p.name
    if p.name == "boolean_xor_one":
        require_form(p, p.name, 3)
        kinds = ("int_type", "value", "immediate")
        width, operand, mask = (bound.bind(a, k, p.line)
                                for a, k in zip(p.args, kinds))
        require_form(g, "boolean_xor_mask", 2)
        if tuple(bound.ref(a, k, g.line) for a, k in
                 zip(g.args, ("int_type", "immediate"))) != (width, mask):
            fail(g.line, "boolean_xor_mask must prove the matched width and mask")
        require_form(r, "logical_not_lhs", 2)
        if (bound.ref(r.args[0], "int_type", r.line),
                bound.ref(r.args[1], "value", r.line)) != (width, operand):
            fail(r.line, "logical_not_lhs must preserve the matched width and operand")
        return p.name
    if p.name == "mask_one_nonzero_compare":
        require_form(p, p.name, 4)
        kinds = ("int_type", "predicate", "value", "immediate")
        width, cmp, masked, mask = (bound.bind(a, k, p.line)
                                    for a, k in zip(p.args, kinds))
        require_form(g, "mask_one_nonzero_predicate", 3)
        if tuple(bound.ref(a, k, g.line) for a, k in
                 zip(g.args, ("int_type", "predicate", "immediate"))) != (
                width, cmp, mask):
            fail(g.line, "mask_one_nonzero_predicate must prove the matched width, "
                         "predicate and mask")
        require_form(r, "keep_lhs", 2)
        if (bound.ref(r.args[0], "int_type", r.line),
                bound.ref(r.args[1], "value", r.line)) != (width, masked):
            fail(r.line, "keep_lhs must retain the matched width and masked operand")
        return p.name
    if p.name == "minmax_absorb":
        require_form(p, "minmax_absorb", 3)
        width, inner, survivor = (bound.bind(a, k, p.line)
                                  for a, k in zip(p.args, ("int_type", "value", "value")))
        require_form(g, "minmax_absorbed", 4)
        inputs, (kept,) = g.bind(bound)
        if inputs != (width, inner, survivor):
            fail(g.line, "minmax_absorbed must prove the matched width, inner select and survivor")
        require_form(r, "keep_lhs", 2)
        if tuple(bound.ref(a, k, r.line) for a, k in zip(r.args, ("int_type", "value"))) != (
                width, kept):
            fail(r.line, "keep_lhs must keep the matched width and the proven survivor")
        return p.name
    if p.name == "minmax_bound_pair":
        require_form(p, "minmax_bound_pair", 3)
        width, first, second = (bound.bind(a, k, p.line)
                                for a, k in zip(p.args, ("int_type", "value", "value")))
        require_form(g, "minmax_bound_dominance", 4)
        inputs, (survivor,) = g.bind(bound)
        if inputs != (width, first, second):
            fail(g.line, "minmax_bound_dominance must prove the matched width and both bounds")
        require_form(r, "keep_lhs", 2)
        if tuple(bound.ref(a, k, r.line) for a, k in zip(r.args, ("int_type", "value"))) != (
                width, survivor):
            fail(r.line, "keep_lhs must keep the matched width and the dominating bound")
        return p.name
    if p.name == "minmax_order_pair":
        require_form(p, "minmax_order_pair", 4)
        kinds = ("int_type", "predicate", "value", "value")
        width, cmp, first, second = (bound.bind(a, k, p.line)
                                     for a, k in zip(p.args, kinds))
        require_form(g, "minmax_order_compare", 7)
        inputs, outputs = g.bind(bound)
        if inputs != (width, cmp, first, second):
            fail(g.line, "minmax_order_compare must prove the matched width, predicate and pair")
        require_form(r, "compare_values", 4)
        if tuple(bound.ref(a, k, r.line) for a, k in
                 zip(r.args, ("int_type", "predicate", "value", "value"))) != (width, *outputs):
            fail(r.line, "compare_values must keep the width and use the proven predicate and operands")
        return p.name
    if p.name == "minmax_neg_pair":
        require_form(p, "minmax_neg_pair", 3)
        width, first, second = (bound.bind(a, k, p.line)
                                for a, k in zip(p.args, ("int_type", "value", "value")))
        require_form(g, "neg_pair_cancels", 3)
        if tuple(bound.ref(a, k, g.line) for a, k in zip(g.args, ("int_type", "value", "value"))) != (
                width, first, second):
            fail(g.line, "neg_pair_cancels must prove the matched width and both selects")
        require_form(r, "zero", 1)
        if bound.ref(r.args[0], "int_type", r.line) != width:
            fail(r.line, "zero must use the matched result width")
        return p.name
    fail(p.line, "unsupported expression constructor " + p.name +
         suggest(p.name, EXPR_MATCH_CONSTRUCTORS))


# Closed proof functions specialized to the helper's existing C ABI. The
# first produces the mask; the second reads it. No proof is re-evaluated in
# the edit. Parameter names are fixed C bindings, never source spellings.
XOR_PROOF_C = {
    "xor_compare_eligible": """  if (!width || (cc != AIR_CC_EQ && cc != AIR_CC_NE))
    return 0;
  uint64_t mask = width == 64 ? UINT64_MAX : (UINT64_C(1) << width) - 1;
""",
    "compact_xor_compare": """  if (!(literal & mask) || !(key & mask)) return 0;
  uint64_t bits = (key ^ literal) & mask;
  if (bits > 2047 && bits < mask - 2047) return 0;
""",
}

# Structural expression proofs read the operands of the value they match
# instead of scalar facts. Each entry names its context; a fragment is included
# in a wrapper that provides exactly that context:
#   context "air":
#     const AirFunction *f;  the function being rewritten; never mutated
#     unsigned outer;        index of the AirValue the rule matches
#   context "egraph":
#     AeGraph *ae;           the equality graph being saturated; never mutated
#     uint16_t ca, cb;       the two e-node ids the binary rule matches
#     int aux;               the matched instruction's predicate/aux field
# The fragment must fill every declared output (initialized by the wrapper to
# a no-match value) and leave every edit to the wrapper. Outputs are plain C
# locals of the wrapper: value ids, predicates, small decisions or folded
# constants. A predicate output is an AirCc: the wrapper only uses it after the
# fragment's decision output admits, and the fragment may normalize signed to
# unsigned order when it has proved both operands nonnegative.
# Extend this table, not the wrapper, when another structural rule is ported.
STRUCTURAL_EXPR = {
    "nested_xor": {
        "section": "AIR_INTEGER_XOR_RHS_PAIR",
        "rules": ("cancel_nested_xor",),
        "outputs": ("source",),
        "body": """  /* xor_rhs_pair: (x ^ y) ^ y = x. The inner XOR must carry the other
   * outer operand, and every exposed value keeps the outer type. Only the
   * outer result is replaced; the inner XOR keeps all its other users. */
  const AirValue *outer_value = &f->v[outer];
  unsigned width = air_int_width(outer_value->type);
  if (!width) return UINT32_MAX;
  unsigned inner = f->v[outer_value->a].op == AIR_XOR ? outer_value->a
                 : f->v[outer_value->b].op == AIR_XOR ? outer_value->b
                 : UINT32_MAX;
  if (inner == UINT32_MAX) return UINT32_MAX;
  unsigned rhs = inner == outer_value->a ? outer_value->b : outer_value->a;
  const AirValue *in = &f->v[inner];
  if (in->type != outer_value->type || f->v[rhs].type != outer_value->type)
    return UINT32_MAX;
  source = in->a == rhs ? in->b : in->b == rhs ? in->a : UINT32_MAX;
  if (source != UINT32_MAX && f->v[source].type != outer_value->type)
    source = UINT32_MAX;
  if (source != UINT32_MAX)
    air_rule_hit(AIR_RULE_STAT_cancel_nested_xor);
""",
    },
    "or_absorbed": {
        "section": "AIR_INTEGER_CONTAINS_OPERAND",
        "rules": ("absorb_or_over_and", "absorb_and_over_or"),
        "outputs": ("survivor",),
        "body": """  /* and_contains_operand / or_contains_operand: the inner view already
   * contains the surviving operand, so the outer op keeps it. Only the
   * outer result is replaced; the inner value keeps its exact value. */
  const AirValue *outer_value = &f->v[outer];
  unsigned width = air_int_width(outer_value->type);
  if (!width) return UINT32_MAX;
  AirOp inner_op = outer_value->op == AIR_OR ? AIR_AND
                  : outer_value->op == AIR_AND ? AIR_OR : AIR_NOP;
  if (inner_op == AIR_NOP) return UINT32_MAX;
  unsigned inner = f->v[outer_value->a].op == inner_op ? outer_value->a
                 : f->v[outer_value->b].op == inner_op ? outer_value->b
                 : UINT32_MAX;
  if (inner == UINT32_MAX) return UINT32_MAX;
  unsigned other = inner == outer_value->a ? outer_value->b : outer_value->a;
  const AirValue *in = &f->v[inner];
  if (in->type != outer_value->type || f->v[other].type != outer_value->type)
    return UINT32_MAX;
  if (in->a != other && in->b != other) return UINT32_MAX;
  survivor = other;
  air_rule_hit(outer_value->op == AIR_OR ? AIR_RULE_STAT_absorb_or_over_and
                                         : AIR_RULE_STAT_absorb_and_over_or);
""",
    },
    "or_and_xor": {
        "section": "AIR_INTEGER_UNION_INTERSECTION_PAIR",
        "rules": ("xor_union_intersection",),
        "outputs": ("pair_a", "pair_b"),
        "body": """  /* union_intersection_pair: (x | y) ^ (x & y) = x ^ y for one common
   * operand pair, in either operand order. */
  const AirValue *outer_value = &f->v[outer];
  unsigned width = air_int_width(outer_value->type);
  if (!width) return 0;
  unsigned uni = f->v[outer_value->a].op == AIR_OR ? outer_value->a
               : f->v[outer_value->b].op == AIR_OR ? outer_value->b : UINT32_MAX;
  if (uni == UINT32_MAX) return 0;
  unsigned inter = uni == outer_value->a ? outer_value->b : outer_value->a;
  const AirValue *u = &f->v[uni], *n = &f->v[inter];
  if (n->op != AIR_AND || u->type != outer_value->type ||
      n->type != outer_value->type)
    return 0;
  unsigned x, y;
  if (u->a == n->a && u->b == n->b) { x = u->a; y = u->b; }
  else if (u->a == n->b && u->b == n->a) { x = u->a; y = u->b; }
  else return 0;
  if (f->v[x].type != outer_value->type || f->v[y].type != outer_value->type)
    return 0;
  pair_a = x;
  pair_b = y;
  air_rule_hit(AIR_RULE_STAT_xor_union_intersection);
""",
    },
    "and_complement": {
        "section": "AIR_INTEGER_COMPLEMENT_PAIR",
        "rules": ("cancel_complement_and", "fill_complement_or", "fill_complement_xor"),
        "outputs": ("edit",),
        "body": """  /* complement_pair: one operand is the other's complement, BNOT(x) or
   * x XOR the width mask. The outer op then folds: AND to zero, OR and XOR
   * to all ones of the matched width. */
  const AirValue *outer_value = &f->v[outer];
  unsigned width = air_int_width(outer_value->type);
  if (!width) return 0;
  uint64_t all = width == 64 ? UINT64_MAX : (UINT64_C(1) << width) - 1;
  const AirValue *left = &f->v[outer_value->a], *right = &f->v[outer_value->b];
  if (left->type != right->type) return 0;
  int complement = 0;
  for (unsigned side = 0; side < 2 && !complement; side++) {
    const AirValue *one = side ? right : left;
    unsigned other = side ? outer_value->a : outer_value->b;
    if (one->op == AIR_BNOT) {
      complement = one->a == other;
    } else if (one->op == AIR_XOR) {
      unsigned literal = one->a == other ? one->b
                       : one->b == other ? one->a : UINT32_MAX;
      const AirValue *constant = literal != UINT32_MAX ? &f->v[literal] : 0;
      complement = constant && constant->op == AIR_IMM &&
                   constant->type == one->type && (constant->imm & all) == all;
    }
  }
  if (!complement) return 0;
  if (outer_value->op == AIR_AND) edit = 1;
  else if (outer_value->op == AIR_OR || outer_value->op == AIR_XOR) edit = 2;
  else return 0;
  air_rule_hit(outer_value->op == AIR_AND ? AIR_RULE_STAT_cancel_complement_and
              : outer_value->op == AIR_OR ? AIR_RULE_STAT_fill_complement_or
              : AIR_RULE_STAT_fill_complement_xor);
""",
    },
    # xor_shared_pair: (x ^ y) | x = x | y. Output: other.
    "or_xor": {
        "section": "AIR_INTEGER_OR_XOR_PAIR",
        "rules": ("or_xor_absorb",),
        "outputs": ("other",),
        "body": """  /* xor_shared_pair: (x ^ y) | x = x | y. Only the outer OR changes. */
  const AirValue *outer_value = &f->v[outer];
  unsigned width = air_int_width(outer_value->type);
  if (!width || outer_value->op != AIR_OR) return UINT32_MAX;
  unsigned lhs = outer_value->a, inner = outer_value->b;
  if (f->v[inner].op != AIR_XOR) { unsigned t = lhs; lhs = inner; inner = t; }
  const AirValue *in = &f->v[inner];
  if (in->op != AIR_XOR || in->type != outer_value->type ||
      f->v[lhs].type != outer_value->type) return UINT32_MAX;
  other = in->a == lhs ? in->b : in->b == lhs ? in->a : UINT32_MAX;
  if (other != UINT32_MAX && f->v[other].type != outer_value->type)
    other = UINT32_MAX;
  if (other != UINT32_MAX)
    air_rule_hit(AIR_RULE_STAT_or_xor_absorb);
""",
    },
    # not_xor_shared_pair: (x | y) & ~(x ^ y) = x & y. Outputs: first, second.
    "and_not_xor": {
        "section": "AIR_INTEGER_AND_NOT_XOR",
        "rules": ("and_not_xor",),
        "outputs": ("first", "second"),
        "body": """  /* not_xor_shared_pair: (x | y) & ~(x ^ y) = x & y. */
  const AirValue *outer_value = &f->v[outer];
  unsigned width = air_int_width(outer_value->type);
  if (!width || outer_value->op != AIR_AND) return UINT32_MAX;
  uint64_t all = width == 64 ? UINT64_MAX : (UINT64_C(1) << width) - 1;
  for (unsigned order = 0; order < 2; order++) {
    unsigned un = order ? outer_value->b : outer_value->a;
    unsigned nc = order ? outer_value->a : outer_value->b;
    const AirValue *u = &f->v[un], *c = &f->v[nc];
    if (u->op != AIR_OR || u->type != outer_value->type ||
        c->type != outer_value->type) continue;
    unsigned xv = c->op == AIR_XOR && f->v[c->a].op != AIR_XOR ? c->b : c->a;
    const AirValue *xn = &f->v[xv];
    if (xn->op != AIR_XOR || !air_local_is_complement(f, nc, xv, all)) continue;
    unsigned x, y;
    if (u->a == xn->a && u->b == xn->b) { x = u->a; y = u->b; }
    else if (u->a == xn->b && u->b == xn->a) { x = u->a; y = u->b; }
    else continue;
    if (f->v[x].type != outer_value->type || f->v[y].type != outer_value->type)
      continue;
    first = x; second = y;
    air_rule_hit(AIR_RULE_STAT_and_not_xor);
    break;
  }
""",
    },
    # decomposition_redundant: (x | y) | (x & y) = (x | y) | (x ^ y) = x | y.
    # Output: kept (the inner OR).
    "or_decomposed": {
        "section": "AIR_INTEGER_OR_DECOMPOSED",
        "rules": ("or_decomposed_redundant",),
        "outputs": ("kept",),
        "body": """  /* decomposition_redundant: OR of a value and a decomposition of its
   * operands. Both (x & y) and (x ^ y) add only bits the OR already has. */
  const AirValue *outer_value = &f->v[outer];
  if (outer_value->op != AIR_OR || !air_int_width(outer_value->type))
    return UINT32_MAX;
  unsigned un = outer_value->a, inner = outer_value->b;
  if (f->v[un].op != AIR_OR) { unsigned t = un; un = inner; inner = t; }
  const AirValue *u = &f->v[un], *in = &f->v[inner];
  if (u->op != AIR_OR || (in->op != AIR_AND && in->op != AIR_XOR) ||
      u->type != outer_value->type || in->type != outer_value->type)
    return UINT32_MAX;
  if (!((in->a == u->a && in->b == u->b) || (in->a == u->b && in->b == u->a)))
    return UINT32_MAX;
  if (f->v[u->a].type != outer_value->type || f->v[u->b].type != outer_value->type)
    return UINT32_MAX;
  kept = un;
  air_rule_hit(AIR_RULE_STAT_or_decomposed_redundant);
""",
    },
    # shared_lattice_pair for XOR of (x ^ y) and (x | y): result x & y.
    "xor_xor_or": {
        "section": "AIR_INTEGER_XOR_XOR_OR",
        "rules": ("xor_xor_or_intersection",),
        "outputs": ("first", "second"),
        "body": """  /* shared_lattice_pair: (x ^ y) ^ (x | y) = x & y. */
  const AirValue *outer_value = &f->v[outer];
  unsigned width = air_int_width(outer_value->type);
  if (!width) return UINT32_MAX;
  unsigned p = outer_value->a, q = outer_value->b;
  AirOp po = f->v[p].op, qo = f->v[q].op;
  if (!((po == AIR_XOR && qo == AIR_OR) || (po == AIR_OR && qo == AIR_XOR)))
    return UINT32_MAX;
  unsigned x, y;
  if (!air_local_shared_pair(f, p, q, &x, &y)) return UINT32_MAX;
  first = x; second = y;
  air_rule_hit(AIR_RULE_STAT_xor_xor_or_intersection);
""",
    },
    # shared_lattice_pair for OR of (x & y) and (x ^ y): result x | y.
    "or_of_and_xor": {
        "section": "AIR_INTEGER_OR_AND_XOR",
        "rules": ("or_and_xor_union",),
        "outputs": ("first", "second"),
        "body": """  /* shared_lattice_pair: (x & y) | (x ^ y) = x | y. */
  const AirValue *outer_value = &f->v[outer];
  unsigned width = air_int_width(outer_value->type);
  if (!width) return UINT32_MAX;
  unsigned p = outer_value->a, q = outer_value->b;
  AirOp po = f->v[p].op, qo = f->v[q].op;
  if (!((po == AIR_AND && qo == AIR_XOR) || (po == AIR_XOR && qo == AIR_AND)))
    return UINT32_MAX;
  unsigned x, y;
  if (!air_local_shared_pair(f, p, q, &x, &y)) return UINT32_MAX;
  first = x; second = y;
  air_rule_hit(AIR_RULE_STAT_or_and_xor_union);
""",
    },
    # shared_lattice_pair for XOR of (x & y) and (x ^ y): result x | y.
    "xor_and_xor": {
        "section": "AIR_INTEGER_XOR_AND_XOR",
        "rules": ("xor_and_xor_union",),
        "outputs": ("first", "second"),
        "body": """  /* shared_lattice_pair: (x & y) ^ (x ^ y) = x | y. */
  const AirValue *outer_value = &f->v[outer];
  unsigned width = air_int_width(outer_value->type);
  if (!width) return UINT32_MAX;
  unsigned p = outer_value->a, q = outer_value->b;
  AirOp po = f->v[p].op, qo = f->v[q].op;
  if (!((po == AIR_AND && qo == AIR_XOR) || (po == AIR_XOR && qo == AIR_AND)))
    return UINT32_MAX;
  unsigned x, y;
  if (!air_local_shared_pair(f, p, q, &x, &y)) return UINT32_MAX;
  first = x; second = y;
  air_rule_hit(AIR_RULE_STAT_xor_and_xor_union);
""",
    },
    # and_complement_xor_pair: (a & ~b) | (a ^ b) = a ^ b. Output: kept.
    "or_and_not_xor": {
        "section": "AIR_INTEGER_OR_AND_NOT_XOR",
        "rules": ("or_and_complement_xor",),
        "outputs": ("kept",),
        "body": """  /* and_complement_xor_pair: (a & ~b) | (a ^ b) = a ^ b. */
  const AirValue *outer_value = &f->v[outer];
  unsigned width = air_int_width(outer_value->type);
  if (!width || outer_value->op != AIR_OR) return UINT32_MAX;
  uint64_t all = width == 64 ? UINT64_MAX : (UINT64_C(1) << width) - 1;
  unsigned xorv = outer_value->a, conj = outer_value->b;
  if (f->v[xorv].op != AIR_XOR) { unsigned t = xorv; xorv = conj; conj = t; }
  const AirValue *xn = &f->v[xorv], *an = &f->v[conj];
  if (xn->op != AIR_XOR || an->op != AIR_AND ||
      xn->type != outer_value->type || an->type != outer_value->type)
    return UINT32_MAX;
  unsigned a, b;
  if (an->a == xn->a) { a = an->a; b = xn->b; }
  else if (an->a == xn->b) { a = an->a; b = xn->a; }
  else if (an->b == xn->a) { a = an->b; b = xn->b; }
  else if (an->b == xn->b) { a = an->b; b = xn->a; }
  else return UINT32_MAX;
  unsigned other_and = an->a == a ? an->b : an->a;
  if (!air_local_is_complement(f, other_and, b, all)) return UINT32_MAX;
  kept = xorv;
  air_rule_hit(AIR_RULE_STAT_or_and_complement_xor);
""",
    },
    # bitfield_extract_pair: ((x >> c) & m) << c = x & (m << c).
    # Outputs: source, slot (the dead mask immediate), new_mask.
    "bitfield_extract": {
        "section": "AIR_INTEGER_BITFIELD_EXTRACT",
        "rules": ("bitfield_extract_shift_mask",),
        "outputs": ("source", "slot", "new_mask"),
        "body": """  /* bitfield_extract_pair: ((x >> c) & m) << c = x & (m << c).
   * SHL is not commutative: the AND must be the left operand and the
   * shift count the right operand. */
  const AirValue *outer_value = &f->v[outer];
  unsigned width = air_int_width(outer_value->type);
  if (!width || outer_value->op != AIR_SHL) return UINT32_MAX;
  unsigned anded = outer_value->a, shl_count = outer_value->b;
  if (f->v[anded].op != AIR_AND || f->v[shl_count].op != AIR_IMM)
    return UINT32_MAX;
  uint64_t count = f->v[shl_count].imm;
  if (!count || count >= width) return UINT32_MAX;
  const AirValue *an = &f->v[anded];
  if (an->type != outer_value->type) return UINT32_MAX;
  unsigned shr = an->a, maskv = an->b;
  if (f->v[shr].op != AIR_SHR) { unsigned t = shr; shr = maskv; maskv = t; }
  const AirValue *sn = &f->v[shr], *mn = &f->v[maskv];
  if (sn->op != AIR_SHR || mn->op != AIR_IMM ||
      sn->type != outer_value->type || mn->type != outer_value->type ||
      f->v[sn->a].type != outer_value->type)
    return UINT32_MAX;
  if (f->v[sn->b].op != AIR_IMM || f->v[sn->b].imm != count)
    return UINT32_MAX;
  uint64_t all = width == 64 ? UINT64_MAX : (UINT64_C(1) << width) - 1;
  if (mn->imm & ~all) return UINT32_MAX;
  source = sn->a;
  slot = maskv;
  new_mask = (mn->imm << count) & all;
  air_rule_hit(AIR_RULE_STAT_bitfield_extract_shift_mask);
""",
    },
    "icmp_extension_pair": {
        "section": "AIR_INTEGER_ICMP_EXTENSION_PAIR",
        "context": "egraph",
        "rules": ("narrow_compare_extensions",),
        "outputs": ("lhs_source", "rhs_source", "predicate", "matched"),
        "body": """  /* icmp_extension_sources: a comparison of two extensions of one kind
   * and byte width is the comparison of their sources when each source is
   * canonical at that width (or boolean, which is canonical by
   * construction). The predicate is normalized from signed to unsigned
   * order when both sources are known nonnegative. This is the multi-output
   * form of the fragment contract: two e-node ids and a predicate. The
   * wrapper applies the edit. */
  const AeNode *left = ae_node(ae, ca), *right = ae_node(ae, cb);
  if (!ae_is_opaque(left) && !ae_is_opaque(right) &&
      (ae_op(left) == AIR_ZEXT || ae_op(left) == AIR_SEXT) &&
      ae_op(right) == ae_op(left) && left->a != AE_NONE && right->a != AE_NONE &&
      ae_type(left) == ae_type(right) && ae_aux(left) == ae_aux(right) &&
      ae_type(ae_node(ae, left->a)) == ae_type(ae_node(ae, right->a))) {
    unsigned bytes = (unsigned)ae_aux(left);
    int sign = ae_op(left) == AIR_SEXT;
    if (bytes && bytes <= 4 && bytes * 8 < ae_type_width(ae_type(left)) &&
        ae_extension_canonical(ae, left->a, bytes, sign, 4) &&
        ae_extension_canonical(ae, right->a, bytes, sign, 4)) {
      AirCc cc = (AirCc)aux;
      if (cc >= AIR_CC_SLT && cc <= AIR_CC_SGE &&
          ae_known_nonnegative(ae, left->a, 4) &&
          ae_known_nonnegative(ae, right->a, 4))
        cc = (AirCc)(cc + 4);
      lhs_source = left->a;
      rhs_source = right->a;
      predicate = cc;
      matched = 1;
      air_rule_hit(AIR_RULE_STAT_narrow_compare_extensions);
    }
  }
""",
    },
    "zext_pair_compare": {
        "section": "AIR_INTEGER_ZEXT_COMPARE_SOURCES",
        "context": "egraph",
        "rules": ("narrow_zext_compare",),
        "outputs": ("lhs_source", "rhs_source", "predicate", "narrow", "matched"),
        "body": """  /* zext_compare_sources: a comparison of two zero-extensions is a
   * comparison of unsigned narrow values. A signed ordered predicate is
   * the unsigned one because both operands are nonnegative. When each
   * source is already canonical at the byte width, the extensions are
   * no-ops and the sources are compared directly; otherwise the operands
   * stay and only the predicate is normalized. The narrow AIR type is a
   * typed-result fact of this proof. */
  const AeNode *left = ae_node(ae, ca), *right = ae_node(ae, cb);
  if (!ae_is_opaque(left) && !ae_is_opaque(right) && ae_op(left) == AIR_ZEXT &&
      ae_op(right) == AIR_ZEXT && left->a != AE_NONE && right->a != AE_NONE &&
      ae_type(left) == ae_type(right) && ae_aux(left) == ae_aux(right)) {
    unsigned bytes = (unsigned)ae_aux(left);
    /* Equal-width ZEXT may leave the compare sign bit set. */
    if (bytes && bytes <= 4 && bytes * 8 < ae_type_width(ae_type(left))) {
      int canonical = ae_extension_canonical(ae, left->a, bytes, 0, 4) &&
                      ae_extension_canonical(ae, right->a, bytes, 0, 4);
      AirCc cc = (AirCc)aux;
      int normalize = cc >= AIR_CC_SLT && cc <= AIR_CC_SGE;
      if (normalize) cc = (AirCc)(cc + 4);
      if (canonical || normalize) {
        lhs_source = canonical ? left->a : ca;
        rhs_source = canonical ? right->a : cb;
        predicate = cc;
        narrow = bytes == 1 ? AIR_U8 : bytes == 2 ? AIR_U16 : AIR_U32;
        matched = 1;
        air_rule_hit(AIR_RULE_STAT_narrow_zext_compare);
      }
    }
  }
""",
    },
    "sext_pair_compare": {
        "section": "AIR_INTEGER_SEXT_COMPARE_SOURCES",
        "context": "egraph",
        "rules": ("narrow_sext_compare",),
        "outputs": ("lhs_source", "rhs_source", "predicate", "narrow", "matched"),
        "body": """  /* sext_compare_sources: a comparison of two sign-extensions is a
   * comparison of signed narrow values. When the sources are proved
   * nonnegative the operands are too, so a signed ordered predicate may
   * be written as the unsigned one. When each source is canonical at the
   * byte width the extensions are no-ops and the sources are compared
   * directly; otherwise the operands stay and only the predicate is
   * normalized. The narrow AIR type is a typed-result fact of this proof. */
  const AeNode *left = ae_node(ae, ca), *right = ae_node(ae, cb);
  if (!ae_is_opaque(left) && !ae_is_opaque(right) && ae_op(left) == AIR_SEXT &&
      ae_op(right) == AIR_SEXT && left->a != AE_NONE && right->a != AE_NONE &&
      ae_aux(left) == ae_aux(right)) {
    unsigned bytes = (unsigned)ae_aux(left);
    if (bytes && bytes <= 4 && bytes * 8 <= ae_type_width(ae_type(left))) {
      int canonical = ae_extension_canonical(ae, left->a, bytes, 1, 4) &&
                      ae_extension_canonical(ae, right->a, bytes, 1, 4);
      int nonnegative = ae_known_bit_zero(ae, left->a, bytes * 8 - 1, 4) &&
                        ae_known_bit_zero(ae, right->a, bytes * 8 - 1, 4);
      AirCc cc = (AirCc)aux;
      int normalize = nonnegative && cc >= AIR_CC_SLT && cc <= AIR_CC_SGE;
      if (normalize) cc = (AirCc)(cc + 4);
      if (canonical || normalize) {
        lhs_source = canonical ? left->a : ca;
        rhs_source = canonical ? right->a : cb;
        predicate = cc;
        narrow = bytes == 1 ? AIR_I8 : bytes == 2 ? AIR_I16 : AIR_I32;
        matched = 1;
        air_rule_hit(AIR_RULE_STAT_narrow_sext_compare);
      }
    }
  }
""",
    },
    "mixed_extension_pair_compare": {
        "section": "AIR_INTEGER_MIXED_EXTENSION_SOURCES",
        "context": "egraph",
        "rules": ("narrow_mixed_extension_compare",),
        "outputs": ("lhs_source", "rhs_source", "narrow", "matched"),
        "body": """  /* mixed_extension_sources: EQ/NE of a sign- and a zero-extension at
   * one byte width. When both sources are canonical at that width both
   * extensions are no-ops, so the sources compare directly. The narrow type
   * is unsigned only when the sign-extended source is nonnegative. */
  const AeNode *left = ae_node(ae, ca), *right = ae_node(ae, cb);
  if (!ae_is_opaque(left) && !ae_is_opaque(right) &&
      ((ae_op(left) == AIR_SEXT && ae_op(right) == AIR_ZEXT) ||
       (ae_op(left) == AIR_ZEXT && ae_op(right) == AIR_SEXT)) &&
      left->a != AE_NONE && right->a != AE_NONE &&
      ae_aux(left) == ae_aux(right) && (aux == AIR_CC_EQ || aux == AIR_CC_NE)) {
    unsigned bytes = (unsigned)ae_aux(left);
    if (bytes && bytes <= 4 && bytes * 8 <= ae_type_width(ae_type(left))) {
      unsigned sx = ae_op(left) == AIR_SEXT ? left->a : right->a;
      unsigned zx = ae_op(left) == AIR_ZEXT ? left->a : right->a;
      if (ae_type(ae_node(ae, sx)) == ae_type(ae_node(ae, zx)) &&
          ae_extension_canonical(ae, sx, bytes, 1, 4) &&
          ae_extension_canonical(ae, zx, bytes, 0, 4)) {
        lhs_source = left->a;
        rhs_source = right->a;
        narrow = ae_extension_canonical(ae, sx, bytes, 0, 4)
                     ? (bytes == 1 ? AIR_U8 : bytes == 2 ? AIR_U16 : AIR_U32)
                     : (bytes == 1 ? AIR_I8 : bytes == 2 ? AIR_I16 : AIR_I32);
        matched = 1;
        air_rule_hit(AIR_RULE_STAT_narrow_mixed_extension_compare);
      }
    }
  }
""",
    },
    "sext_zext_chain_pair": {
        "section": "AIR_INTEGER_SEXT_ZEXT_CHAIN_SOURCES",
        "context": "egraph",
        "rules": ("narrow_cast_chain_compare",),
        "outputs": ("lhs_source", "rhs_source", "predicate", "narrow", "matched"),
        "body": """  /* cast_chain_compare_sources: a sign-extension of a narrower
   * zero-extension is that zero-extension, because the sign bit at the
   * outer width is above every bit the inner one can set. Both sides must
   * use the same chain widths. The narrow type is the inner unsigned type,
   * and a signed ordered predicate on the nonnegative inner values is the
   * unsigned one. */
  const AeNode *outer_left = ae_node(ae, ca), *outer_right = ae_node(ae, cb);
  if (!ae_is_opaque(outer_left) && !ae_is_opaque(outer_right) &&
      ae_op(outer_left) == AIR_SEXT && ae_op(outer_right) == AIR_SEXT &&
      outer_left->a != AE_NONE && outer_right->a != AE_NONE &&
      ae_aux(outer_left) == ae_aux(outer_right)) {
    unsigned inner_lhs = outer_left->a, inner_rhs = outer_right->a;
    const AeNode *left = ae_node(ae, inner_lhs), *right = ae_node(ae, inner_rhs);
    if (!ae_is_opaque(left) && !ae_is_opaque(right) && ae_op(left) == AIR_ZEXT &&
        ae_op(right) == AIR_ZEXT && left->a != AE_NONE && right->a != AE_NONE &&
        ae_aux(left) == ae_aux(right)) {
      unsigned inner = (unsigned)ae_aux(left), outer_bytes = (unsigned)ae_aux(outer_left);
      if (inner && inner < outer_bytes && outer_bytes <= 4 &&
          outer_bytes * 8 <= ae_type_width(ae_type(outer_left))) {
        AirCc cc = (AirCc)aux;
        if (cc >= AIR_CC_SLT && cc <= AIR_CC_SGE) cc = (AirCc)(cc + 4);
        lhs_source = inner_lhs;
        rhs_source = inner_rhs;
        predicate = cc;
        narrow = inner == 1 ? AIR_U8 : inner == 2 ? AIR_U16 : AIR_U32;
        matched = 1;
        air_rule_hit(AIR_RULE_STAT_narrow_cast_chain_compare);
      }
    }
  }
""",
    },
    "truth_valued": {
        "section": "AIR_INTEGER_TRUTH_VALUED",
        "rules": ("cancel_logical_inverse_and", "fill_logical_inverse_or",
                  "fill_logical_inverse_xor"),
        "outputs": ("truth",),
        "body": """  /* truth_valued: the captured word is 0/1. Known bits prove every bit
   * above bit zero is zero (boolean producers, immediates, masked words). */
  if (value == UINT32_MAX) return UINT32_MAX;
  AirLocalBits bits = air_local_bits(f, &f->v[value]);
  if (((bits.one | ~bits.zero) & ~UINT64_C(1)) != 0) return UINT32_MAX;
  truth = value;
""",
    },
    "logical_inverse_pair": {
        "section": "AIR_INTEGER_LOGICAL_INVERSE_PAIR",
        "rules": ("cancel_logical_inverse_and", "fill_logical_inverse_or",
                  "fill_logical_inverse_xor"),
        "outputs": (),
        "body": """  /* logical_inverse_pair: for a 0/1 truth, the logical inverse is
   * x == 0, x != 1, x ^ 1 or !x (AIR_ZERO). Bitwise ~x is excluded: AIR
   * booleans are 0/1 in a W-bit carrier, so ~x is not !x; the complement
   * trio already owns it with all-ones results. */
  if (truth == UINT32_MAX || inverse == UINT32_MAX) return 0;
  const AirValue *y = &f->v[inverse];
  if (y->op == AIR_ZERO) return y->a == truth;
  if (y->op == AIR_ICMP) {
    unsigned x = y->a, c = y->b;
    if (f->v[x].op == AIR_IMM) { unsigned tmp = x; x = c; c = tmp; }
    if (x != truth || f->v[c].op != AIR_IMM) return 0;
    return (y->aux == AIR_CC_EQ && f->v[c].imm == 0) ||
           (y->aux == AIR_CC_NE && f->v[c].imm == 1);
  }
  if (y->op == AIR_XOR) {
    unsigned x = y->a, c = y->b;
    if (f->v[x].op == AIR_IMM) { unsigned tmp = x; x = c; c = tmp; }
    return x == truth && f->v[c].op == AIR_IMM && f->v[c].imm == 1;
  }
  return 0;
""",
    },
    "zero_one_valued": {
        "section": "AIR_INTEGER_ZERO_ONE_VALUED",
        "rules": ("zero_one_compare_equal", "zero_one_compare_not",
                  "zero_one_multiply"),
        "outputs": ("zero_one",),
        "body": """  /* zero_one_valued: known bits leave at most bit zero possibly set:
   * (may_one | may_zero_complement) has no bit above zero. This admits
   * boolean producers, 0/1 immediates, x & 1, comparisons of 0/1 words and
   * selects of 0/1 arms. A zero- or sign-extension of a 0/1 word is also
   * 0/1: its sign bit is known zero, so the upper fill stays clear. */
  if (value == UINT32_MAX) return UINT32_MAX;
  const AirValue *word = &f->v[value];
  AirLocalBits bits = air_local_bits(f, word);
  uint64_t may = bits.one | ~bits.zero;
  if ((word->op == AIR_ZEXT || word->op == AIR_SEXT) && (unsigned)word->aux >= 1) {
    AirLocalBits inner = air_local_bits(f, &f->v[word->a]);
    if (((inner.one | ~inner.zero) & ~UINT64_C(1)) == 0) may &= UINT64_C(1);
  }
  if (may & ~UINT64_C(1)) return UINT32_MAX;
  zero_one = value;
""",
    },
}

@dataclass(frozen=True)
class ArithRecipe:
    """One sealed arithmetic identity: typed shape, proof flow, emitted C.

    Slots are positional: `match` lists capture kinds in order, proof inputs
    are capture slot indices, and `rewrite_refs` indexes match captures then
    proof outputs in binding order. Capture spellings stay free to rename.
    """
    match: tuple[str, ...]
    proofs: tuple[tuple[str, tuple[int, ...], tuple[str, ...]], ...]
    rewrite: str
    rewrite_refs: tuple[int, ...]
    body: str


# Sealed integer arithmetic identities. Each recipe names one concrete AIR
# value shape, the ordered proof flow that establishes it, and the one
# replacement the edit may build. The emitted C runs at an include site in
# sched.c (inside ae_simplify_and_intern) that provides:
#   AeGraph *ae; AirOp op; AirType ty; uint16_t ca, cb;
#   const AeNode *na, *nb; unsigned w; int line; unsigned debug_location;
#   const AirSchedTarget *t; unsigned *rewrites;
# and the pure-node helpers ae_node/ae_op/ae_type/ae_is_const/ae_imm/
# ae_child_eq/ae_is_opaque/ae_type_width/ae_make_const/ae_fold_bin_typed/
# ae_simplify_and_intern. A block proves its shape before touching the graph;
# %HIT% becomes the per-rule matcher counter. Every replacement keeps both
# matched operands (or an existing operand) evaluated: no producer is removed.
ARITH_RECIPES = {
    "add_self": ArithRecipe(
        match=("int_type", "value", "value"),
        proofs=(("self_add_shift", (0, 1, 2), ("shift_amount",)),),
        rewrite="shift_left", rewrite_refs=(0, 1, 3),
        body="""  /* add_self_shift: x + x -> x << 1. match.pd turns x+x into x*2;
   * AIR's power-of-two multiply is already the shift, so build it directly.
   * Width 1 is excluded: a one-bit shift is not the multiply's sibling. */
  if (op == AIR_ADD && (w == 32u || w == 64u) && ae_child_eq(ae, ca, cb)) {
    uint16_t one = ae_make_const(ae, ty, 1, line);
    if (one != AE_NONE) {
      (*rewrites)++;
      %HIT%
      return ae_simplify_and_intern(ae, AIR_SHL, ty, ca, one, AE_NONE, 0, 0,
                                    line, debug_location, t, rewrites);
    }
  }
"""),
    "sub_self_add": ArithRecipe(
        match=("int_type", "value", "value"),
        proofs=(("add_contains_operand", (0, 2, 1), ("value",)),),
        rewrite="negate_rhs", rewrite_refs=(0, 3),
        body="""  /* cancel_sub_self_add: x - (x + y) -> -y. The inner ADD is matched on
   * both operand orders; only the outer result changes. */
  if (op == AIR_SUB && !ae_is_opaque(nb) && ae_op(nb) == AIR_ADD &&
      ae_type_width(ae_type(nb)) == w) {
    uint16_t offset = AE_NONE;
    if (ae_child_eq(ae, nb->a, ca)) offset = nb->b;
    else if (ae_child_eq(ae, nb->b, ca)) offset = nb->a;
    if (offset != AE_NONE &&
        ae_type_width(ae_type(ae_node(ae, offset))) == w) {
      (*rewrites)++;
      %HIT%
      return ae_simplify_and_intern(ae, AIR_NEG, ty, offset, AE_NONE, AE_NONE,
                                    0, 0, line, debug_location, t, rewrites);
    }
  }
"""),
    "sub_self_sub": ArithRecipe(
        match=("int_type", "value", "value"),
        proofs=(("sub_left_operand", (0, 2, 1), ("value",)),),
        rewrite="keep_lhs", rewrite_refs=(0, 3),
        body="""  /* cancel_sub_self_sub: x - (x - y) -> y. Only the left operand of the
   * inner SUB cancels; y - x is not the same value. */
  if (op == AIR_SUB && !ae_is_opaque(nb) && ae_op(nb) == AIR_SUB &&
      ae_type_width(ae_type(nb)) == w && ae_child_eq(ae, nb->a, ca) &&
      ae_type_width(ae_type(ae_node(ae, nb->b))) == w) {
    (*rewrites)++;
    %HIT%
    return nb->b;
  }
"""),
    "sub_sums_common": ArithRecipe(
        match=("int_type", "value", "value"),
        proofs=(("common_addend_residuals", (0, 1, 2), ("value", "value")),),
        rewrite="subtract_operands", rewrite_refs=(0, 3, 4),
        body="""  /* cancel_shared_addend: (x+y)-(x+z) -> y-z, for any order in
   * each ADD, with one shared, already evaluated SSA value. */
  if (op == AIR_SUB && (w == 32u || w == 64u) &&
      !ae_is_opaque(na) && !ae_is_opaque(nb) &&
      ae_op(na) == AIR_ADD && ae_op(nb) == AIR_ADD &&
      ae_type(na) == ty && ae_type(nb) == ty &&
      na->a != AE_NONE && na->b != AE_NONE &&
      nb->a != AE_NONE && nb->b != AE_NONE) {
    const uint16_t left[2] = {na->a, na->b}, right[2] = {nb->a, nb->b};
    for (unsigned i = 0; i < 2; i++) {
      for (unsigned j = 0; j < 2; j++) {
        uint16_t x = left[i], y = left[1u-i], z = right[1u-j];
        if (x != right[j] || ae_type(ae_node(ae, x)) != ty ||
            ae_type(ae_node(ae, y)) != ty || ae_type(ae_node(ae, z)) != ty)
          continue;
        (*rewrites)++;
        %HIT%
        return ae_simplify_and_intern(ae, AIR_SUB, ty, y, z, AE_NONE, 0, 0,
                                      line, debug_location, t, rewrites);
      }
    }
  }
"""),
    "sub_diffs_common": ArithRecipe(
        match=("int_type", "value", "value"),
        proofs=(("common_minuend_residuals", (0, 1, 2), ("value", "value")),),
        rewrite="subtract_operands", rewrite_refs=(0, 3, 4),
        body="""  /* cancel_shared_minuend: (x-y)-(x-z) -> z-y. Only a
   * shared left operand qualifies; reverse the surviving operands. */
  if (op == AIR_SUB && (w == 32u || w == 64u) &&
      !ae_is_opaque(na) && !ae_is_opaque(nb) &&
      ae_op(na) == AIR_SUB && ae_op(nb) == AIR_SUB &&
      ae_type(na) == ty && ae_type(nb) == ty &&
      na->a != AE_NONE && na->b != AE_NONE && nb->b != AE_NONE &&
      na->a == nb->a && ae_type(ae_node(ae, na->a)) == ty &&
      ae_type(ae_node(ae, na->b)) == ty && ae_type(ae_node(ae, nb->b)) == ty) {
    (*rewrites)++;
    %HIT%
    return ae_simplify_and_intern(ae, AIR_SUB, ty, nb->b, na->b, AE_NONE, 0, 0,
                                  line, debug_location, t, rewrites);
  }
"""),
    "add_neg": ArithRecipe(
        match=("int_type", "value", "value"),
        proofs=(("negated_operand_pair", (0, 1, 2), ("value", "value")),),
        rewrite="subtract_operands", rewrite_refs=(0, 3, 4),
        body="""  /* add_neg_to_sub: x + (-y) -> x - y, with the NEG on either side. */
  if (op == AIR_ADD) {
    uint16_t neg = AE_NONE, other = AE_NONE;
    if (!ae_is_opaque(na) && ae_op(na) == AIR_NEG) { neg = ca; other = cb; }
    else if (!ae_is_opaque(nb) && ae_op(nb) == AIR_NEG) { neg = cb; other = ca; }
    uint16_t negand = neg == AE_NONE ? AE_NONE : ae_node(ae, neg)->a;
    if (negand != AE_NONE &&
        ae_type_width(ae_type(ae_node(ae, negand))) == w &&
        ae_type_width(ae_type(ae_node(ae, other))) == w) {
      (*rewrites)++;
      %HIT%
      return ae_simplify_and_intern(ae, AIR_SUB, ty, other, negand, AE_NONE, 0,
                                    0, line, debug_location, t, rewrites);
    }
  }
"""),
    "sub_neg": ArithRecipe(
        match=("int_type", "value", "value"),
        proofs=(("negated_operand", (0, 2), ("value",)),),
        rewrite="add_operands", rewrite_refs=(0, 1, 3),
        body="""  /* sub_neg_to_add: x - (-y) -> x + y. */
  if (op == AIR_SUB && !ae_is_opaque(nb) && ae_op(nb) == AIR_NEG) {
    uint16_t negand = nb->a;
    if (negand != AE_NONE &&
        ae_type_width(ae_type(ae_node(ae, negand))) == w) {
      (*rewrites)++;
      %HIT%
      return ae_simplify_and_intern(ae, AIR_ADD, ty, ca, negand, AE_NONE, 0, 0,
                                    line, debug_location, t, rewrites);
    }
  }
"""),
    "factored_mul_add": ArithRecipe(
        match=("int_type", "value", "immediate", "immediate"),
        proofs=(("sum_immediates", (0, 2, 3), ("immediate",)),),
        rewrite="multiply_immediate", rewrite_refs=(0, 1, 4),
        body="""  /* factor_mul_add: x*c1 + x*c2 -> x*(c1+c2). Both multipliers are
   * already-evaluated constants of the matched word; the shared operand is
   * the same SSA value, never two equal-looking loads. */
  if (op == AIR_ADD && !ae_is_opaque(na) && !ae_is_opaque(nb) &&
      ae_op(na) == AIR_MUL && ae_op(nb) == AIR_MUL &&
      ae_type_width(ae_type(na)) == w && ae_type_width(ae_type(nb)) == w &&
      ae_is_const(ae_node(ae, na->b)) && ae_is_const(ae_node(ae, nb->b)) &&
      ae_child_eq(ae, na->a, nb->a)) {
    uint64_t total = 0;
    if (ae_fold_bin_typed(AIR_ADD, ty, ae_imm(ae, na->b), ae_imm(ae, nb->b),
                         &total)) {
      uint16_t k = ae_make_const(ae, ty, total, line);
      if (k != AE_NONE) {
        (*rewrites)++;
        %HIT%
        return ae_simplify_and_intern(ae, AIR_MUL, ty, na->a, k, AE_NONE, 0, 0,
                                      line, debug_location, t, rewrites);
      }
    }
  }
"""),
    "factored_mul_sub": ArithRecipe(
        match=("int_type", "value", "immediate", "immediate"),
        proofs=(("difference_immediates", (0, 2, 3), ("immediate",)),),
        rewrite="multiply_immediate", rewrite_refs=(0, 1, 4),
        body="""  /* factor_mul_sub: x*c1 - x*c2 -> x*(c1-c2). The difference is taken in
   * the matched word's modular arithmetic, never in host signed math. */
  if (op == AIR_SUB && !ae_is_opaque(na) && !ae_is_opaque(nb) &&
      ae_op(na) == AIR_MUL && ae_op(nb) == AIR_MUL &&
      ae_type_width(ae_type(na)) == w && ae_type_width(ae_type(nb)) == w &&
      ae_is_const(ae_node(ae, na->b)) && ae_is_const(ae_node(ae, nb->b)) &&
      ae_child_eq(ae, na->a, nb->a)) {
    uint64_t total = 0;
    if (ae_fold_bin_typed(AIR_SUB, ty, ae_imm(ae, na->b), ae_imm(ae, nb->b),
                         &total)) {
      uint16_t k = ae_make_const(ae, ty, total, line);
      if (k != AE_NONE) {
        (*rewrites)++;
        %HIT%
        return ae_simplify_and_intern(ae, AIR_MUL, ty, na->a, k, AE_NONE, 0, 0,
                                      line, debug_location, t, rewrites);
      }
    }
  }
"""),
    "mul_plus_self": ArithRecipe(
        match=("int_type", "value", "immediate"),
        proofs=(("successor_immediate", (0, 2), ("immediate",)),),
        rewrite="multiply_immediate", rewrite_refs=(0, 1, 3),
        body="""  /* mul_plus_self: x*c + x -> x*(c+1), with the bare x on either side. */
  if (op == AIR_ADD) {
    uint16_t mul_id = AE_NONE, other = AE_NONE;
    if (!ae_is_opaque(na) && ae_op(na) == AIR_MUL) { mul_id = ca; other = cb; }
    else if (!ae_is_opaque(nb) && ae_op(nb) == AIR_MUL) { mul_id = cb; other = ca; }
    const AeNode *mul = mul_id == AE_NONE ? NULL : ae_node(ae, mul_id);
    if (mul != NULL && ae_type_width(ae_type(mul)) == w &&
        ae_is_const(ae_node(ae, mul->b)) && ae_child_eq(ae, mul->a, other)) {
      uint64_t total = 0;
      if (ae_fold_bin_typed(AIR_ADD, ty, ae_imm(ae, mul->b), 1, &total)) {
        uint16_t k = ae_make_const(ae, ty, total, line);
        if (k != AE_NONE) {
          (*rewrites)++;
          %HIT%
          return ae_simplify_and_intern(ae, AIR_MUL, ty, mul->a, k, AE_NONE, 0,
                                        0, line, debug_location, t, rewrites);
        }
      }
    }
  }
"""),
    "mul_minus_self": ArithRecipe(
        match=("int_type", "value", "immediate"),
        proofs=(("predecessor_immediate", (0, 2), ("immediate",)),),
        rewrite="multiply_immediate", rewrite_refs=(0, 1, 3),
        body="""  /* mul_minus_self: x*c - x -> x*(c-1), in the matched word's modular arithmetic. */
  if (op == AIR_SUB && !ae_is_opaque(na) && ae_op(na) == AIR_MUL &&
      ae_type_width(ae_type(na)) == w &&
      ae_is_const(ae_node(ae, na->b)) && ae_child_eq(ae, na->a, cb)) {
    uint64_t total = 0;
    if (ae_fold_bin_typed(AIR_SUB, ty, ae_imm(ae, na->b), 1, &total)) {
      uint16_t k = ae_make_const(ae, ty, total, line);
      if (k != AE_NONE) {
        (*rewrites)++;
        %HIT%
        return ae_simplify_and_intern(ae, AIR_MUL, ty, na->a, k, AE_NONE, 0,
                                      0, line, debug_location, t, rewrites);
      }
    }
  }
"""),
    "sub_double_neg": ArithRecipe(
        match=("int_type", "value", "value"),
        proofs=(("double_negated_pair", (0, 1, 2), ("value", "value")),),
        rewrite="subtract_operands", rewrite_refs=(0, 4, 3),
        body="""  /* sub_double_neg: (-x) - (-y) -> y - x. Cancels both materialized
   * negations directly rather than lowering through (-x) + y. */
  if (op == AIR_SUB && !ae_is_opaque(na) && !ae_is_opaque(nb) &&
      ae_op(na) == AIR_NEG && ae_op(nb) == AIR_NEG &&
      ae_type_width(ae_type(na)) == w && ae_type_width(ae_type(nb)) == w) {
    uint16_t x = na->a, y = nb->a;
    if (x != AE_NONE && y != AE_NONE &&
        ae_type_width(ae_type(ae_node(ae, x))) == w &&
        ae_type_width(ae_type(ae_node(ae, y))) == w) {
      (*rewrites)++;
      %HIT%
      return ae_simplify_and_intern(ae, AIR_SUB, ty, y, x, AE_NONE, 0, 0,
                                    line, debug_location, t, rewrites);
    }
  }
"""),
    "mul_double_neg": ArithRecipe(
        match=("int_type", "value", "value"),
        proofs=(("double_negated_pair", (0, 1, 2), ("value", "value")),),
        rewrite="multiply_operands", rewrite_refs=(0, 3, 4),
        body="""  /* multiply_double_negation: (-x) * (-y) -> x * y. Two materialized
   * negations cancel; a single NEG operand is left alone. */
  if (op == AIR_MUL && !ae_is_opaque(na) && !ae_is_opaque(nb) &&
      ae_op(na) == AIR_NEG && ae_op(nb) == AIR_NEG &&
      ae_type_width(ae_type(na)) == w && ae_type_width(ae_type(nb)) == w) {
    uint16_t x = na->a, y = nb->a;
    if (x != AE_NONE && y != AE_NONE &&
        ae_type_width(ae_type(ae_node(ae, x))) == w &&
        ae_type_width(ae_type(ae_node(ae, y))) == w) {
      (*rewrites)++;
      %HIT%
      return ae_simplify_and_intern(ae, AIR_MUL, ty, x, y, AE_NONE, 0, 0,
                                    line, debug_location, t, rewrites);
    }
  }
"""),
    "shl_sub_factor": ArithRecipe(
        match=("int_type", "value", "value"),
        proofs=(("shared_shift_operands", (0, 1, 2), ("value", "value", "shift_amount")),),
        rewrite="shift_left_difference", rewrite_refs=(0, 3, 4, 5),
        body="""  /* factor_shifted_difference: (x << k) - (y << k) -> (x - y) << k.
   * A left shift is multiplication by 2^k in the wrapping word, so it
   * distributes over subtraction for every in-word count. */
  if (op == AIR_SUB && !ae_is_opaque(na) && !ae_is_opaque(nb) &&
      ae_op(na) == AIR_SHL && ae_op(nb) == AIR_SHL &&
      ae_type_width(ae_type(na)) == w && ae_type_width(ae_type(nb)) == w &&
      na->b != AE_NONE && nb->b != AE_NONE &&
      ae_is_const(ae_node(ae, na->b)) && ae_is_const(ae_node(ae, nb->b)) &&
      ae_child_eq(ae, na->b, nb->b) &&
      ae_type_width(ae_type(ae_node(ae, na->a))) == w &&
      ae_type_width(ae_type(ae_node(ae, nb->a))) == w) {
    uint16_t k = ae_make_const(ae, ty, ae_imm(ae, na->b), line);
    if (k != AE_NONE) {
      uint16_t diff = ae_simplify_and_intern(ae, AIR_SUB, ty, na->a, nb->a,
                                             AE_NONE, 0, 0, line,
                                             debug_location, t, rewrites);
      if (diff != AE_NONE) {
        (*rewrites)++;
        %HIT%
        return ae_simplify_and_intern(ae, AIR_SHL, ty, diff, k, AE_NONE, 0, 0,
                                      line, debug_location, t, rewrites);
      }
    }
  }
"""),
    "shl_add_factor": ArithRecipe(
        match=("int_type", "value", "value"),
        proofs=(("shared_shift_operands", (0, 1, 2), ("value", "value", "shift_amount")),),
        rewrite="shift_left_sum", rewrite_refs=(0, 3, 4, 5),
        body="""  /* factor_shifted_sum: (x << k) + (y << k) -> (x + y) << k.
   * A left shift distributes over modular addition, collapsing paired
   * scaled-index offsets like (i << 3) + (j << 3) into a single shift. */
  if (op == AIR_ADD && !ae_is_opaque(na) && !ae_is_opaque(nb) &&
      ae_op(na) == AIR_SHL && ae_op(nb) == AIR_SHL &&
      ae_type_width(ae_type(na)) == w && ae_type_width(ae_type(nb)) == w &&
      na->b != AE_NONE && nb->b != AE_NONE &&
      ae_is_const(ae_node(ae, na->b)) && ae_is_const(ae_node(ae, nb->b)) &&
      ae_child_eq(ae, na->b, nb->b) &&
      ae_type_width(ae_type(ae_node(ae, na->a))) == w &&
      ae_type_width(ae_type(ae_node(ae, nb->a))) == w) {
    uint16_t k = ae_make_const(ae, ty, ae_imm(ae, na->b), line);
    if (k != AE_NONE) {
      uint16_t sum = ae_simplify_and_intern(ae, AIR_ADD, ty, na->a, nb->a,
                                            AE_NONE, 0, 0, line,
                                            debug_location, t, rewrites);
      if (sum != AE_NONE) {
        (*rewrites)++;
        %HIT%
        return ae_simplify_and_intern(ae, AIR_SHL, ty, sum, k, AE_NONE, 0, 0,
                                      line, debug_location, t, rewrites);
      }
    }
  }
"""),
    "sub_addend": ArithRecipe(
        match=("int_type", "value", "value"),
        proofs=(("sub_addend_cancel", (0, 1, 2), ("value",)),),
        rewrite="keep_lhs", rewrite_refs=(0, 3),
        body="""  /* cancel_add_in_sub: (x + y) - x -> y and (x + y) - y -> x.
   * The inner ADD may carry either order; the outer RHS must be one of its
   * addends, and the other addend is the whole difference. */
  if (op == AIR_SUB && !ae_is_opaque(na) && ae_op(na) == AIR_ADD &&
      ae_type_width(ae_type(na)) == w) {
    uint16_t survivor = AE_NONE;
    if (ae_child_eq(ae, na->a, cb)) survivor = na->b;
    else if (ae_child_eq(ae, na->b, cb)) survivor = na->a;
    if (survivor != AE_NONE &&
        ae_type_width(ae_type(ae_node(ae, survivor))) == w) {
      (*rewrites)++;
      %HIT%
      return survivor;
    }
  }
"""),
    "sub_subtrahend": ArithRecipe(
        match=("int_type", "value", "value"),
        proofs=(("sub_subtrahend_cancel", (0, 1, 2), ("value",)),),
        rewrite="keep_lhs", rewrite_refs=(0, 3),
        body="""  /* cancel_sub_in_add: (x - y) + y -> x and y + (x - y) -> x.
   * Only the subtrahend cancels an addend; (x - y) + x does not fold. */
  if (op == AIR_ADD) {
    uint16_t sub_id = AE_NONE, other = AE_NONE;
    if (!ae_is_opaque(na) && ae_op(na) == AIR_SUB) { sub_id = ca; other = cb; }
    else if (!ae_is_opaque(nb) && ae_op(nb) == AIR_SUB) { sub_id = cb; other = ca; }
    const AeNode *inner = sub_id == AE_NONE ? NULL : ae_node(ae, sub_id);
    if (inner != NULL && ae_type_width(ae_type(inner)) == w &&
        ae_child_eq(ae, inner->b, other) &&
        ae_type_width(ae_type(ae_node(ae, inner->a))) == w) {
      (*rewrites)++;
      %HIT%
      return inner->a;
    }
  }
"""),
    "sub_minuend": ArithRecipe(
        match=("int_type", "value", "value"),
        proofs=(("sub_minuend_cancel", (0, 1, 2), ("value",)),),
        rewrite="negate_rhs", rewrite_refs=(0, 3),
        body="""  /* cancel_sub_in_sub: (x - y) - x -> -y. The minuend cancels; the
   * remaining subtrahend is negated as an ordinary pure value. */
  if (op == AIR_SUB && !ae_is_opaque(na) && ae_op(na) == AIR_SUB &&
      ae_type_width(ae_type(na)) == w && ae_child_eq(ae, na->a, cb) &&
      ae_type_width(ae_type(ae_node(ae, na->b))) == w) {
    (*rewrites)++;
    %HIT%
    return ae_simplify_and_intern(ae, AIR_NEG, ty, na->b, AE_NONE, AE_NONE,
                                  0, 0, line, debug_location, t, rewrites);
  }
"""),
    "add_complement": ArithRecipe(
        match=("int_type", "value", "value"),
        proofs=(("complement_pair", (0, 1, 2), ()),),
        rewrite="all_bits", rewrite_refs=(0,),
        body="""  /* add_complement: x + ~x -> -1. The complement may be a materialized
   * BNOT or an XOR with the width's all-ones word, on either side. */
  if (op == AIR_ADD) {
    uint64_t all = w == 64 ? UINT64_MAX : (UINT64_C(1) << w) - 1;
    int paired = 0;
    if (!ae_is_opaque(na) && ae_op(na) == AIR_BNOT && ae_child_eq(ae, na->a, cb))
      paired = 1;
    else if (!ae_is_opaque(nb) && ae_op(nb) == AIR_BNOT && ae_child_eq(ae, nb->a, ca))
      paired = 1;
    else if (!ae_is_opaque(na) && ae_op(na) == AIR_XOR &&
             ae_is_const(ae_node(ae, na->b)) && ae_imm(ae, na->b) == all &&
             ae_child_eq(ae, na->a, cb))
      paired = 1;
    else if (!ae_is_opaque(nb) && ae_op(nb) == AIR_XOR &&
             ae_is_const(ae_node(ae, nb->b)) && ae_imm(ae, nb->b) == all &&
             ae_child_eq(ae, nb->a, ca))
      paired = 1;
    if (paired) {
      uint16_t k = ae_make_const(ae, ty, all, line);
      if (k != AE_NONE) {
        (*rewrites)++;
        %HIT%
        return k;
      }
    }
  }
"""),
    "complement_plus_one": ArithRecipe(
        match=("int_type", "value", "immediate"),
        proofs=(("complement_successor", (0, 1, 2), ()),),
        rewrite="negate_lhs", rewrite_refs=(0, 1),
        body="""  /* complement_plus_one: ~x + 1 -> -x. The literal is on the right
   * after the commutative canonicalization above. */
  if (op == AIR_ADD && !ae_is_opaque(na) && ae_op(na) == AIR_BNOT &&
      ae_type_width(ae_type(ae_node(ae, na->a))) == w &&
      ae_is_const(nb) && ae_imm(ae, cb) == 1) {
    (*rewrites)++;
    %HIT%
    return ae_simplify_and_intern(ae, AIR_NEG, ty, na->a, AE_NONE, AE_NONE,
                                  0, 0, line, debug_location, t, rewrites);
  }
"""),
    "neg_minus_one": ArithRecipe(
        match=("int_type", "value", "immediate"),
        proofs=(("negation_predecessor", (0, 1, 2), ()),),
        rewrite="bit_not_lhs", rewrite_refs=(0, 1),
        body="""  /* neg_minus_one: -x - 1 -> ~x. */
  if (op == AIR_SUB && !ae_is_opaque(na) && ae_op(na) == AIR_NEG &&
      ae_type_width(ae_type(ae_node(ae, na->a))) == w &&
      ae_is_const(nb) && ae_imm(ae, cb) == 1) {
    (*rewrites)++;
    %HIT%
    return ae_simplify_and_intern(ae, AIR_BNOT, ty, na->a, AE_NONE, AE_NONE,
                                  0, 0, line, debug_location, t, rewrites);
  }
"""),
    "and_or_sum": ArithRecipe(
        match=("int_type", "value", "value"),
        proofs=(("and_or_operands", (0, 1, 2), ("value", "value")),),
        rewrite="add_operands", rewrite_refs=(0, 3, 4),
        body="""  /* add_and_or: (x & y) + (x | y) -> x + y. The AND/OR order is free. */
  if (op == AIR_ADD && !ae_is_opaque(na) && !ae_is_opaque(nb) &&
      ae_type_width(ae_type(na)) == w && ae_type_width(ae_type(nb)) == w &&
      ((ae_op(na) == AIR_AND && ae_op(nb) == AIR_OR) ||
       (ae_op(na) == AIR_OR && ae_op(nb) == AIR_AND))) {
    const AeNode *c = ae_op(na) == AIR_AND ? na : nb;
    const AeNode *d = ae_op(na) == AIR_AND ? nb : na;
    uint16_t x = AE_NONE, y = AE_NONE;
    if (c->a != AE_NONE && c->b != AE_NONE && d->a != AE_NONE && d->b != AE_NONE) {
      if (ae_child_eq(ae, c->a, d->a) && ae_child_eq(ae, c->b, d->b)) {
        x = c->a; y = c->b;
      } else if (ae_child_eq(ae, c->a, d->b) && ae_child_eq(ae, c->b, d->a)) {
        x = c->a; y = c->b;
      }
    }
    if (x != AE_NONE && ae_type_width(ae_type(ae_node(ae, x))) == w &&
        ae_type_width(ae_type(ae_node(ae, y))) == w) {
      (*rewrites)++;
      %HIT%
      return ae_simplify_and_intern(ae, AIR_ADD, ty, x, y, AE_NONE, 0, 0,
                                    line, debug_location, t, rewrites);
    }
  }
"""),
    "or_and_difference": ArithRecipe(
        match=("int_type", "value", "value"),
        proofs=(("or_and_operands", (0, 1, 2), ("value", "value")),),
        rewrite="xor_operands", rewrite_refs=(0, 3, 4),
        body="""  /* sub_or_and: (x | y) - (x & y) -> x ^ y. The OR must be the minuend. */
  if (op == AIR_SUB && !ae_is_opaque(na) && !ae_is_opaque(nb) &&
      ae_op(na) == AIR_OR && ae_op(nb) == AIR_AND &&
      ae_type_width(ae_type(na)) == w && ae_type_width(ae_type(nb)) == w) {
    uint16_t x = AE_NONE, y = AE_NONE;
    if (ae_child_eq(ae, na->a, nb->a) && ae_child_eq(ae, na->b, nb->b)) {
      x = na->a; y = na->b;
    } else if (ae_child_eq(ae, na->a, nb->b) && ae_child_eq(ae, na->b, nb->a)) {
      x = na->a; y = na->b;
    }
    if (x != AE_NONE && ae_type_width(ae_type(ae_node(ae, x))) == w &&
        ae_type_width(ae_type(ae_node(ae, y))) == w) {
      (*rewrites)++;
      %HIT%
      return ae_simplify_and_intern(ae, AIR_XOR, ty, x, y, AE_NONE, 0, 0,
                                    line, debug_location, t, rewrites);
    }
  }
"""),
    "and_xor_sum": ArithRecipe(
        match=("int_type", "value", "value"),
        proofs=(("and_xor_operands", (0, 1, 2), ("value", "value")),),
        rewrite="or_operands", rewrite_refs=(0, 3, 4),
        body="""  /* add_and_xor: (x & y) + (x ^ y) -> x | y. The AND/XOR order is free. */
  if (op == AIR_ADD && !ae_is_opaque(na) && !ae_is_opaque(nb) &&
      ae_type_width(ae_type(na)) == w && ae_type_width(ae_type(nb)) == w &&
      ((ae_op(na) == AIR_AND && ae_op(nb) == AIR_XOR) ||
       (ae_op(na) == AIR_XOR && ae_op(nb) == AIR_AND))) {
    const AeNode *c = ae_op(na) == AIR_AND ? na : nb;
    const AeNode *d = ae_op(na) == AIR_AND ? nb : na;
    uint16_t x = AE_NONE, y = AE_NONE;
    if (c->a != AE_NONE && c->b != AE_NONE && d->a != AE_NONE && d->b != AE_NONE) {
      if (ae_child_eq(ae, c->a, d->a) && ae_child_eq(ae, c->b, d->b)) {
        x = c->a; y = c->b;
      } else if (ae_child_eq(ae, c->a, d->b) && ae_child_eq(ae, c->b, d->a)) {
        x = c->a; y = c->b;
      }
    }
    if (x != AE_NONE && ae_type_width(ae_type(ae_node(ae, x))) == w &&
        ae_type_width(ae_type(ae_node(ae, y))) == w) {
      (*rewrites)++;
      %HIT%
      return ae_simplify_and_intern(ae, AIR_OR, ty, x, y, AE_NONE, 0, 0,
                                    line, debug_location, t, rewrites);
    }
  }
"""),
    "or_xor_difference": ArithRecipe(
        match=("int_type", "value", "value"),
        proofs=(("or_xor_operands", (0, 1, 2), ("value", "value")),),
        rewrite="and_operands", rewrite_refs=(0, 3, 4),
        body="""  /* sub_or_xor: (x | y) - (x ^ y) -> x & y. The OR must be the minuend. */
  if (op == AIR_SUB && !ae_is_opaque(na) && !ae_is_opaque(nb) &&
      ae_op(na) == AIR_OR && ae_op(nb) == AIR_XOR &&
      ae_type_width(ae_type(na)) == w && ae_type_width(ae_type(nb)) == w) {
    uint16_t x = AE_NONE, y = AE_NONE;
    if (ae_child_eq(ae, na->a, nb->a) && ae_child_eq(ae, na->b, nb->b)) {
      x = na->a; y = na->b;
    } else if (ae_child_eq(ae, na->a, nb->b) && ae_child_eq(ae, na->b, nb->a)) {
      x = na->a; y = na->b;
    }
    if (x != AE_NONE && ae_type_width(ae_type(ae_node(ae, x))) == w &&
        ae_type_width(ae_type(ae_node(ae, y))) == w) {
      (*rewrites)++;
      %HIT%
      return ae_simplify_and_intern(ae, AIR_AND, ty, x, y, AE_NONE, 0, 0,
                                    line, debug_location, t, rewrites);
    }
  }
"""),
    "double_complement_xor": ArithRecipe(
        match=("int_type", "value", "value"),
        proofs=(("double_complement_operands", (0, 1, 2), ()),),
        rewrite="xor_operands", rewrite_refs=(0, 1, 2),
        body="""  /* xor_double_complement: ~x ^ ~y -> x ^ y. Both operands are
   * materialized complements, so their XOR cancels the complement. */
  if (op == AIR_XOR && !ae_is_opaque(na) && !ae_is_opaque(nb) &&
      ae_op(na) == AIR_BNOT && ae_op(nb) == AIR_BNOT &&
      ae_type_width(ae_type(na)) == w && ae_type_width(ae_type(nb)) == w) {
    uint16_t x = na->a, y = nb->a;
    if (x != AE_NONE && y != AE_NONE &&
        ae_type_width(ae_type(ae_node(ae, x))) == w &&
        ae_type_width(ae_type(ae_node(ae, y))) == w) {
      (*rewrites)++;
      %HIT%
      return ae_simplify_and_intern(ae, AIR_XOR, ty, x, y, AE_NONE, 0, 0,
                                    line, debug_location, t, rewrites);
    }
  }
"""),
    "xor_all_bits": ArithRecipe(
        match=("int_type", "value", "immediate"),
        proofs=(("rhs_is_all_bits", (0, 1, 2), ()),),
        rewrite="bit_not_lhs", rewrite_refs=(0, 1),
        body="""  /* xor_all_bits: x ^ -1 -> ~x. The unary complement is canonical and
   * is the spelling the bitwise consumers already understand. */
  if (op == AIR_XOR && ae_is_const(nb)) {
    uint64_t all = w == 64 ? UINT64_MAX : (UINT64_C(1) << w) - 1;
    if (ae_imm(ae, cb) == all) {
      (*rewrites)++;
      %HIT%
      return ae_simplify_and_intern(ae, AIR_BNOT, ty, ca, AE_NONE, AE_NONE,
                                    0, 0, line, debug_location, t, rewrites);
    }
  }
"""),
    "and_low_mask": ArithRecipe(
        match=("int_type", "value", "immediate"),
        proofs=(("low_byte_extension", (0, 2), ("immediate",)),),
        rewrite="zext_once", rewrite_refs=(0, 1, 3),
        body="""  /* and_low_mask: x & ((1 << 8n) - 1) -> zext(x, n). The low-byte mask
   * is exactly a zero extension, and extensions have more consumers. */
  if (op == AIR_AND && ae_is_const(nb)) {
    uint64_t m = ae_imm(ae, cb);
    if (m == UINT64_C(0xff) || m == UINT64_C(0xffff) ||
        m == UINT64_C(0xffffffff)) {
      unsigned bytes = m == UINT64_C(0xff) ? 1 : m == UINT64_C(0xffff) ? 2 : 4;
      if (bytes * 8 < w) {
        (*rewrites)++;
        %HIT%
        return ae_simplify_and_intern(ae, AIR_ZEXT, ty, ca, AE_NONE, AE_NONE,
                                      (int)bytes, 0, line, debug_location, t,
                                      rewrites);
      }
    }
  }
"""),
    "signed_compare": ArithRecipe(
        match=("int_type", "predicate", "value", "value"),
        proofs=(("nonnegative_compare_predicate", (0, 1, 2, 3), ("predicate",)),),
        rewrite="compare_values", rewrite_refs=(0, 4, 2, 3),
        body="""  /* signed_compare: x <s y -> x <u y when both operands are known
   * nonnegative. Only ordered predicates change; EQ/NE are unaffected. */
  if (op == AIR_ICMP &&
      ae_type_width(ae_type(na)) == ae_type_width(ae_type(nb)) &&
      ae_known_nonnegative(ae, ca, 4) && ae_known_nonnegative(ae, cb, 4)) {
    AirCc cc = (AirCc)aux, adjusted = cc;
    switch (cc) {
    case AIR_CC_SLT: adjusted = AIR_CC_ULT; break;
    case AIR_CC_SLE: adjusted = AIR_CC_ULE; break;
    case AIR_CC_SGT: adjusted = AIR_CC_UGT; break;
    case AIR_CC_SGE: adjusted = AIR_CC_UGE; break;
    default: break;
    }
    if (adjusted != cc) {
      (*rewrites)++;
      %HIT%
      return ae_simplify_and_intern(ae, AIR_ICMP, ty, ca, cb, AE_NONE,
                                    (int)adjusted, 0, line, debug_location, t,
                                    rewrites);
    }
  }
"""),
}


@dataclass
class Case:
    """One rendered switch entry; grouped opcodes share one committed body."""
    comment: str
    ops: list[str]
    body: str
    group: str

    def render(self) -> str:
        labels = "".join(f"case AIR_{op}:\n" for op in self.ops[:-1])
        return f"{self.comment}{labels}case AIR_{self.ops[-1]}: {self.body}\n"


def add_case(table: list[Case], op: str, comment: str, body: str, group: str,
             line: int, duplicate: str) -> None:
    """Append an opcode arm, deduplicating identical bodies of the same rule.

    Deduplication is deliberately scoped to one rule's ordered alternatives:
    merging independent long-standing rules would reorder the pinned bootstrap
    dispatch for no semantic gain, and the existing output is a compatibility
    contract.
    """
    for case in table:
        if op in case.ops:
            fail(line, duplicate)
    if table and table[-1].group == group and table[-1].body == body:
        table[-1].ops.append(op)
    else:
        table.append(Case(comment, [op], body, group))

@dataclass(frozen=True)
class TargetRecipe:
    """Sealed target decision: fixed match/edit shape and fixed C template.

    The rule source only supplies the documented names. No source token is
    ever copied into the emitted C, and the backend keeps the cost hook.
    """
    target: str
    match: tuple[tuple[str, str], ...]
    proof: str
    proof_args: tuple[str, ...]
    rewrite: str
    rewrite_args: tuple[str, ...]
    c_params: tuple[str, ...]
    c_body: str


TARGET_RECIPES = {
    # ADD x, imm32 -> LEA [x + disp] when the destination is free.
    "add_immediate": TargetRecipe(
        "x64",
        (("width", "int_type"), ("lhs", "value"), ("imm", "immediate")),
        "lea_immediate", ("imm",),
        "form_lea_displacement", ("width", "lhs", "imm"),
        ("uint64_t imm",),
        "return imm != 0 && (int64_t)imm >= INT32_MIN && (int64_t)imm <= INT32_MAX;"),
    # SUB x, imm32 -> LEA [x - disp]; INT32_MIN has no positive disp32.
    "sub_immediate": TargetRecipe(
        "x64",
        (("width", "int_type"), ("lhs", "value"), ("imm", "immediate")),
        "lea_negative_immediate", ("imm",),
        "form_lea_negative_displacement", ("width", "lhs", "imm"),
        ("uint64_t imm",),
        "return imm != 0 && imm != (uint64_t)INT32_MIN &&\n"
        "         (int64_t)imm >= INT32_MIN && (int64_t)imm <= INT32_MAX;"),
    # ADD x, y -> LEA [x + y] only at the word widths the encoder handles.
    "add_registers": TargetRecipe(
        "x64",
        (("width", "int_type"), ("lhs", "value"), ("rhs", "value")),
        "word_width", ("width",),
        "form_lea_sum", ("width", "lhs", "rhs"),
        ("uint64_t width",),
        "return width == 32 || width == 64;"),
    # CMP x, 0 -> TEST x, x.
    "compare_immediate": TargetRecipe(
        "x64",
        (("width", "int_type"), ("lhs", "value"), ("rhs", "immediate")),
        "zero_immediate", ("rhs",),
        "compare_as_test", ("width", "lhs", "rhs"),
        ("uint64_t rhs",),
        "return rhs == 0;"),
    # Store the immediate directly only when the mode/encoding allows it.
    "store_immediate": TargetRecipe(
        "x64",
        (("width", "immediate"), ("value", "immediate")),
        "store_immediate_legal", ("width", "value"),
        "store_immediate_direct", ("width", "value"),
        ("uint64_t width, uint64_t value",),
        "return (width <= 2 || value != 0) &&\n"
        "         (width != 8 || value == (uint64_t)(int64_t)(int32_t)value);"),
    # AArch64 keeps the 6-bit shift-immediate form for LSL/LSR/ASR.
    "a64_shift": TargetRecipe(
        "a64",
        (("width", "int_type"), ("lhs", "value"), ("imm", "immediate")),
        "shift_immediate", ("imm",),
        "shift_by_immediate", ("width", "lhs", "imm"),
        ("uint64_t imm",),
        "return (imm & 63) != 0;"),
    # AArch64 ADD/SUB immediate is imm12 or imm12 shifted by 12.
    "a64_add_sub": TargetRecipe(
        "a64",
        (("width", "int_type"), ("lhs", "value"), ("imm", "immediate")),
        "arm_imm12", ("imm",),
        "add_sub_immediate", ("width", "lhs", "imm"),
        ("uint64_t imm",),
        "return imm < 4096 || ((imm & 0xfff) == 0 && (imm >> 12) < 4096);"),
    # AArch64 AND/OR/XOR immediate needs a logical bitmask encoding.
    "a64_logic": TargetRecipe(
        "a64",
        (("width", "int_type"), ("lhs", "value"), ("imm", "immediate")),
        "arm_bitmask", ("imm",),
        "logic_immediate", ("width", "lhs", "imm"),
        ("uint64_t imm",),
        "uint32_t enc;\n  return arm_encode_bitmask(imm, &enc);"),
    # A single selected bit becomes TBZ/TBNZ without reading NZCV.
    "a64_test_bit": TargetRecipe(
        "a64",
        (("width", "int_type"), ("value", "value"), ("mask", "immediate")),
        "single_bit", ("mask",),
        "test_bit", ("width", "value", "mask"),
        ("uint64_t mask",),
        "return mask != 0 && (mask & (mask - 1)) == 0;"),
    # AArch64 CMP immediate shares the ADD/SUB imm12 domain.
    "a64_cmp": TargetRecipe(
        "a64",
        (("width", "int_type"), ("lhs", "value"), ("imm", "immediate")),
        "arm_imm12", ("imm",),
        "compare_immediate", ("width", "lhs", "imm"),
        ("uint64_t imm",),
        "return imm < 4096 || ((imm & 0xfff) == 0 && (imm >> 12) < 4096);"),
    # RV64 shift immediates are the low six count bits.
    "rv64_shift": TargetRecipe(
        "rv64",
        (("width", "int_type"), ("lhs", "value"), ("imm", "immediate")),
        "shift_immediate", ("imm",),
        "shift_by_immediate", ("width", "lhs", "imm"),
        ("uint64_t imm",),
        "return (imm & 63) != 0;"),
    # RV64 ANDI sign-extends a 12-bit immediate.
    "rv64_andi": TargetRecipe(
        "rv64",
        (("width", "int_type"), ("lhs", "value"), ("imm", "immediate")),
        "signed_imm12", ("imm",),
        "and_immediate", ("width", "lhs", "imm"),
        ("uint64_t imm",),
        "return (int64_t)imm >= -2048 && (int64_t)imm <= 2047;"),
    # RV64 ADDI covers the post-negation ADD/SUB offset.
    "rv64_addi": TargetRecipe(
        "rv64",
        (("width", "int_type"), ("lhs", "value"), ("imm", "immediate")),
        "signed_imm12", ("imm",),
        "add_immediate", ("width", "lhs", "imm"),
        ("uint64_t imm",),
        "return (int64_t)imm >= -2048 && (int64_t)imm <= 2047;"),
    # RV64 has no multiply-immediate; small factors become shift+add.
    "rv64_mul_short": TargetRecipe(
        "rv64",
        (("width", "int_type"), ("lhs", "value"), ("imm", "immediate")),
        "mul_short_factor", ("imm",),
        "multiply_shift_add", ("width", "lhs", "imm"),
        ("uint64_t imm",),
        "return imm == 3 || imm == 5 || imm == 9;"),
    # s390x shift-immediate uses the low six count bits.
    "s390x_shift": TargetRecipe(
        "s390x",
        (("width", "int_type"), ("lhs", "value"), ("imm", "immediate")),
        "shift_immediate", ("imm",),
        "shift_by_immediate", ("width", "lhs", "imm"),
        ("uint64_t imm",),
        "return (imm & 63) != 0;"),
    # s390x AGHI takes a signed 16-bit immediate.
    "s390x_add16": TargetRecipe(
        "s390x",
        (("width", "int_type"), ("lhs", "value"), ("imm", "immediate")),
        "signed_imm16", ("imm",),
        "add_immediate_16", ("width", "lhs", "imm"),
        ("uint64_t imm",),
        "return (int64_t)imm >= -32768 && (int64_t)imm <= 32767;"),
    # s390x AGFI takes a signed 32-bit immediate.
    "s390x_add32": TargetRecipe(
        "s390x",
        (("width", "int_type"), ("lhs", "value"), ("imm", "immediate")),
        "signed_imm32", ("imm",),
        "add_immediate_32", ("width", "lhs", "imm"),
        ("uint64_t imm",),
        "return (int64_t)imm >= INT32_MIN && (int64_t)imm <= INT32_MAX;"),
    # s390x LAY takes a signed 20-bit displacement.
    "s390x_disp20": TargetRecipe(
        "s390x",
        (("width", "int_type"), ("lhs", "value"), ("imm", "immediate")),
        "signed_disp20", ("imm",),
        "address_immediate", ("width", "lhs", "imm"),
        ("uint64_t imm",),
        "return (int64_t)imm >= -524288 && (int64_t)imm <= 524287;"),
    # E2K may swap a commutative operand only when src1 can hold it.
    "e2k_swap": TargetRecipe(
        "e2k",
        (("width", "int_type"), ("lhs", "value"), ("imm", "immediate")),
        "large_immediate", ("imm",),
        "commute_immediate", ("width", "lhs", "imm"),
        ("uint64_t imm",),
        "return imm >= 32;"),
    # E2K inverts a large-immediate compare instead of forcing a register.
    "e2k_invert": TargetRecipe(
        "e2k",
        (("width", "int_type"), ("lhs", "value"), ("imm", "immediate")),
        "large_immediate", ("imm",),
        "invert_compare", ("width", "lhs", "imm"),
        ("uint64_t imm",),
        "return imm >= 32;"),
    # E2K strength-reduces exact powers of two.
    "e2k_pow2": TargetRecipe(
        "e2k",
        (("width", "int_type"), ("lhs", "value"), ("imm", "immediate")),
        "power_of_two", ("imm",),
        "strength_reduce_power", ("width", "lhs", "imm"),
        ("uint64_t imm",),
        "return imm && (imm & (imm - 1)) == 0;"),
}


def lower_target(rule: Rule) -> str:
    """Validate one target decision and emit its fixed C predicate."""
    p, g, r = rule.pattern, rule.require, rule.replacement
    recipe = TARGET_RECIPES.get(p.name)
    if recipe is None:
        fail(p.line, f"unsupported target constructor: {p.name}")
    bound = Captures()
    require_form(p, p.name, len(recipe.match))
    for arg, (name, kind) in zip(p.args, recipe.match):
        if arg.name != name:
            fail(p.line, f"{p.name} capture must be {name}")
        bound.bind(arg, kind, p.line)
    require_form(g, recipe.proof, len(recipe.proof_args))
    for arg, name in zip(g.args, recipe.proof_args):
        if bound.ref(arg, bound.kinds[name], g.line) != name:
            fail(g.line, f"{recipe.proof} must prove {name}")
    require_form(r, recipe.rewrite, len(recipe.rewrite_args))
    for arg, name in zip(r.args, recipe.rewrite_args):
        if bound.ref(arg, bound.kinds[name], r.line) != name:
            fail(r.line, f"{recipe.rewrite} must preserve {name}")
    params = ", ".join(recipe.c_params)
    return f"""/* {rule.name}: semantic target decision; cost and availability stay in the backend. */
static inline int air_{recipe.target}_target_{rule.name}({params}) {{
  {recipe.c_body}
}}
"""


def compile_rules(rules: list[Rule]) -> dict[str, str]:
    # Emit only sealed C recipes. No source tokens become executable code.
    expr: list[Case] = []
    fixed: dict[str, list[Case]] = {}
    seen_expr = set()
    arith: list[str] = []
    xor_proofs = ()
    # These provenance comments describe where the patterns originated.
    # Retain exact bootstrap output across the source grammar migration.
    identity = {"sub": ("SUB", "ISLE"), "xor": ("XOR", "match.pd")}
    cfg = None
    optin = None
    repeated_test = None
    bridge_branch = None
    phi_operands = None
    named_phi = []
    phi_branch = None
    loop_test = None
    edge_split = None
    phi_merge = None
    copy = None
    restrict_copy = ""
    byte_fill = ""
    idiom = None
    terminal = {}
    popcount = None
    target = []
    for rule in rules:
        for arm_index, arm in enumerate(rule.arms):
            if arm_index and rule.category != "expr" and not composes_terminal_chain(rule):
                fail(arm.pattern.line,
                     f"alternative {arm.pattern.name} cannot extend the sealed {rule.category} "
                     f"adapter '{rule.arms[0].pattern.name}': only terminal_branch arms compose "
                     "into one resolve-prove-commit function")
            one = rule.with_arm(arm)
            if one.category == "expr":
                if one.pattern.name in FIXED_EXPR:
                    section, op, body = lower_fixed_expr(one)
                    add_case(fixed.setdefault(section, []), op, "", body, rule.name,
                             one.pattern.line, f"duplicate fixed identity: {section} {op}")
                    continue
                kind = lower_expr(one)
                if kind in seen_expr:
                    fail(one.pattern.line, f"duplicate expression recipe: {kind}")
                seen_expr.add(kind)
                if kind == "xor_literal_compare":
                    xor_proofs = one.proofs
                if kind in ARITH_RECIPES:
                    arith.append(ARITH_RECIPES[kind].body.replace("%HIT%", rule_hit(one.name)))
                if kind in identity:
                    op, origin = identity[kind]
                    add_case(expr, op,
                             f"/* {origin}: typed zero after the shared same-value guard. */\n",
                             f"{rule_hit(one.name)} return AIR_EQUAL_ZERO;", rule.name, one.pattern.line,
                             f"duplicate expression recipe: {kind}")
            elif one.category == "target":
                target.append(lower_target(one))
            elif one.pattern.name == "taken":
                if optin is not None:
                    fail(one.pattern.line, "duplicate opt-in CFG adapter")
                optin = lower_cfg_optin(one)
            elif one.pattern.name == "repeated_test":
                if repeated_test is not None:
                    fail(one.pattern.line, "duplicate repeated-test CFG adapter")
                repeated_test = lower_cfg_repeated_test(one)
            elif one.pattern.name == "bridge_branch":
                if bridge_branch is not None:
                    fail(one.pattern.line, "duplicate bridge CFG adapter")
                bridge_branch = lower_cfg_bridge_branch(one)
            elif one.pattern.name == "phi_slot_read":
                if phi_operands is not None:
                    fail(one.pattern.line, "duplicate incoming PHI operands adapter")
                phi_operands = lower_cfg_phi_operands(one)
            elif one.pattern.name in ("phi_named_pair", "phi_named_triple"):
                named_phi.append(lower_cfg_named_phi(one))
            elif one.pattern.name == "phi_literal_branch":
                if phi_branch is not None:
                    fail(one.pattern.line, "duplicate PHI literal branch adapter")
                phi_branch = lower_cfg_phi_branch(one)
            elif one.pattern.name == "loop_test":
                if loop_test is not None:
                    fail(one.pattern.line, "duplicate loop test adapter")
                loop_test = lower_cfg_loop_test(one)
            elif one.pattern.name == "split_edge":
                if edge_split is not None:
                    fail(one.pattern.line, "duplicate edge split adapter")
                edge_split = lower_cfg_edge_split(one)
            elif one.pattern.name == "phi_edge_merge":
                if phi_merge is not None:
                    fail(one.pattern.line, "duplicate PHI merge adapter")
                phi_merge = lower_cfg_phi_merge(one)
            elif one.pattern.name == "byte_loop":
                if copy is not None:
                    fail(one.pattern.line, "duplicate CIR byte-copy adapter")
                copy = lower_cfg_byte_copy(one)
            elif one.pattern.name == "restrict_byte_loop":
                if restrict_copy:
                    fail(one.pattern.line, "duplicate CIR restrict-copy adapter")
                restrict_copy = lower_cfg_restrict_copy(one)
            elif one.pattern.name == "byte_fill_loop":
                if byte_fill:
                    fail(one.pattern.line, "duplicate CIR byte-fill adapter")
                byte_fill = lower_cfg_byte_fill(one)
            elif one.pattern.name == "memory_loop":
                if idiom is not None:
                    fail(one.pattern.line, "duplicate AIR memory-loop adapter")
                idiom = lower_cfg_memory_loop(one)
            elif one.pattern.name == "terminal_branch":
                polarity, code = lower_cfg_terminal_return(one)
                if polarity in terminal:
                    fail(one.pattern.line, "duplicate CIR terminal-return polarity")
                terminal[polarity] = code
            elif one.pattern.name == "popcount_loop":
                if popcount is not None:
                    fail(one.pattern.line, "duplicate CIR popcount adapter")
                popcount = lower_cfg_popcount_loop(one)
            else:
                if cfg is not None:
                    fail(one.pattern.line, "duplicate CFG adapter")
                cfg = lower_cfg(one)
    if (not expr or cfg is None or optin is None or repeated_test is None or
            bridge_branch is None or phi_operands is None or
            len(named_phi) != 2 or phi_branch is None or loop_test is None or
            edge_split is None or phi_merge is None or copy is None or
            idiom is None or len(terminal) != 2 or popcount is None):
        fail(1, "expected expression, direct CFG, and opt-in CFG/CIR rules")
    header = ("/* Generated by gen_optimizer_rules.py from optimizer.airrule. Do not edit. */\n"
              "#include <air/rule_stats.h>\n")
    scalar = ("/* Generated by gen_optimizer_rules.py from scalar rule sources. Do not edit. */\n"
              "#if !defined(AIR_RULES_STATS) || !AIR_RULES_STATS\n"
              "#define air_rule_hit(rule) ((void)0)\n#endif\n"
              "#if defined(AIR_INTEGER_EQUAL_CASES)\n"
              + "".join(case.render() for case in fixed.pop("AIR_INTEGER_EQUAL_CASES", []))
              + "".join(case.render() for case in expr) + "#endif\n")
    for section, cases in fixed.items():
        scalar += f"#if defined({section})\n" + "".join(case.render() for case in cases) + "#endif\n"
    if "mul" in seen_expr:
        scalar += """#if defined(AIR_INTEGER_MUL_POW2)
  /* ISLE integer bitvectors: a result-width power of two greater than one.
   * The caller has proved a constant RHS and matching LHS/result widths.
   * Zero and one stay with the preceding identity cases. */
  if (rhs > 1 && (rhs & (rhs - 1)) == 0) {
    unsigned shift = (unsigned)__builtin_ctzll(rhs);
    if (shift < width) { """ + rule_hit("scale_by_bit") + """ return shift; }
  }
#endif
"""
    if "nested_add" in seen_expr:
        scalar += """#if defined(AIR_INTEGER_ADD_CONST_REASSOC)
  /* ISLE fits_in_64 and imm64_add specialized to AIR integer widths.
   * The caller checked the nested pure adds, operand width and constants.
   * Use AIR's typed fold for admissible immediate encodings and wrapping. */
  """ + rule_hit("fold_nested_offset") + """
  return ae_fold_bin_typed(AIR_ADD, ty, first, second, result);
#endif
"""
    if xor_proofs:
        scalar += """#if defined(AIR_INTEGER_XOR_LITERAL_COMPARE)
  /* Shift the literal through a bitwise bijection, not an ordering
   * comparison. Admit only compact signed-12-bit result constants;
   * an arbitrary replacement must not introduce a literal load. */
""" + "".join(XOR_PROOF_C[proof.name] for proof in xor_proofs) + """  *adjusted = bits;
  """ + rule_hit("adjust_xor_literal_equality") + """
  return 1;
#endif
"""
    if "and_mask_equalities" in seen_expr:
        scalar += """#if defined(AIR_INTEGER_MERGE_MASK_EQUALITIES)
  /* Both constraints must describe valid subsets and agree on overlap.
   * Keep both merged literals in the small positive immediate domain.
   * Masks and literals must stay inside the typed word. */
  if (!width || !lm || !rm ||
      (lv & ~lm) || (rv & ~rm) || ((lv ^ rv) & lm & rm) ||
      (lm | rm) > 2047)
    return 0;
  uint64_t all = width == 64 ? UINT64_MAX : (UINT64_C(1) << width) - 1;
  if ((lm | rm) > all || (lv | rv) > all) return 0;
  *mask = lm | rm;
  *expected = lv | rv;
  """ + rule_hit("compatible_mask_equalities") + """
  return 1;
#endif
"""
    if "or_masked_word" in seen_expr:
        scalar += """#if defined(AIR_INTEGER_OR_COVERED_MASK)
  /* Fields fixed by OR need not survive the preceding AND. Width is the
   * input word width; bits outside it are not observed. */
  if (!width) return 0;
  uint64_t all = width == 64 ? UINT64_MAX : (UINT64_C(1) << width) - 1;
  if (((keep | forced) & all) != all) return 0;
  """ + rule_hit("absorb_covered_mask") + """
  return 1;
#endif
"""
    if "union_masked_words" in seen_expr:
        scalar += """#if defined(AIR_INTEGER_COMMON_MASK_UNION)
  /* Keep the result in the common positive 12-bit immediate range.
   * The adapter requires the same already-evaluated source word. */
  if (!width || !lhs_mask || !rhs_mask || (lhs_mask | rhs_mask) > 2047)
    return 0;
  uint64_t all = width == 64 ? UINT64_MAX : (UINT64_C(1) << width) - 1;
  if ((lhs_mask | rhs_mask) & ~all) return 0;
  *combined = lhs_mask | rhs_mask;
  """ + rule_hit("combine_common_word_masks") + """
  return 1;
#endif
"""
    if "xor_masked_words" in seen_expr:
        scalar += """#if defined(AIR_INTEGER_COMMON_MASK_XOR)
  /* With the same already-evaluated word, bits in both masks cancel.
   * Keep compact inputs and leave equal masks to existing identities. */
  if (!width || !lhs_mask || !rhs_mask || lhs_mask == rhs_mask ||
      (lhs_mask | rhs_mask) > 2047)
    return 0;
  uint64_t all = width == 64 ? UINT64_MAX : (UINT64_C(1) << width) - 1;
  if ((lhs_mask | rhs_mask) & ~all) return 0;
  *combined = lhs_mask ^ rhs_mask;
  """ + rule_hit("xor_common_word_masks") + """
  return 1;
#endif
"""
    if "udiv_selected_literals" in seen_expr:
        scalar += """#if defined(AIR_INTEGER_SELECTED_POWER_SHIFTS)
  /* Both powers are exact nonzero values in the operand width. The
   * selected count is always smaller than the logical shift width. */
  if (!width || !yes || !no || (yes & (yes - 1)) || (no & (no - 1)))
    return 0;
  uint64_t all = width == 64 ? UINT64_MAX : (UINT64_C(1) << width) - 1;
  if ((yes | no) & ~all) return 0;
  *yes_count = (unsigned)__builtin_ctzll(yes);
  *no_count = (unsigned)__builtin_ctzll(no);
  if (*yes_count >= width || *no_count >= width) return 0;
  """ + rule_hit("divide_by_selected_powers") + """
  return 1;
#endif
"""
    if "one_hot_literal_compare" in seen_expr:
        scalar += """#if defined(AIR_INTEGER_ONE_HOT_COMPARE)
  /* EQ against the sole occupied bit means nonzero; NE means zero. */
  if (!width || (cc != AIR_CC_EQ && cc != AIR_CC_NE) ||
      !mask || (mask & (mask - 1)) || mask != literal)
    return 0;
  uint64_t all = width == 64 ? UINT64_MAX : (UINT64_C(1) << width) - 1;
  if (mask & ~all) return 0;
  *normalized = cc == AIR_CC_EQ ? AIR_CC_NE : AIR_CC_EQ;
  """ + rule_hit("normalize_one_hot_equality") + """
  return 1;
#endif
"""
    if "logical_shift_mask_compare" in seen_expr:
        scalar += """#if defined(AIR_INTEGER_LOGICAL_SHIFT_MASK_COMPARE)
  /* Prove the operation on the actual word width, not on the host's
   * masked shift count. Keep the results in the x64 signed-byte range. */
  if (!width || (cc != AIR_CC_EQ && cc != AIR_CC_NE) ||
      !count || count >= width || !mask || (literal & ~mask))
    return 0;
  uint64_t all = width == 64 ? UINT64_MAX : (UINT64_C(1) << width) - 1;
  if (mask > (all >> count) || mask > (UINT64_C(127) >> count)) return 0;
  *shifted_mask = mask << count;
  *shifted_literal = literal << count;
  """ + rule_hit("move_logical_shift_mask_compare") + """
  return 1;
#endif
"""
    if "truth_masked_shift" in seen_expr:
        scalar += """#if defined(AIR_INTEGER_TRUTH_SHIFT_MASK)
  /* A branch observes only zero versus nonzero, so moving the logical
   * shift into the mask preserves its condition exactly when no selected
   * bit is shifted out. This proof never licenses an integer replacement. */
  if (!width || !count || count >= width || !mask) return 0;
  uint64_t all = width == 64 ? UINT64_MAX : (UINT64_C(1) << width) - 1;
  if (mask > (all >> count)) return 0;
  *shifted_mask = mask << count;
  """ + rule_hit("move_logical_shift_mask_truth") + """
  return 1;
#endif
"""
    if "masked_zero_compare" in seen_expr:
        scalar += """#if defined(AIR_INTEGER_SIGN_BIT_ZERO_COMPARE)
  /* Only bit 63 denotes sign in the legalized AIR word. Unlike a
   * generic one-bit test, signed comparison can remove the AND. */
  if (width != 64 || (cc != AIR_CC_EQ && cc != AIR_CC_NE) ||
      mask != (UINT64_C(1) << 63) || literal != 0)
    return 0;
  *normalized = cc == AIR_CC_EQ ? AIR_CC_SGE : AIR_CC_SLT;
  """ + rule_hit("fold_sign_bit_zero") + """
  return 1;
#endif
"""
    if "zero32_mask_compare" in seen_expr:
        scalar += """#if defined(AIR_INTEGER_ZERO32_BIT_SHIFT)
  /* Direct ZEXT(4) guarantees the logical shift extracts one bit
   * and exposes no upper bits of the original 64-bit carrier. */
  if (width != 64 || extent != 4 || cc != AIR_CC_NE ||
      mask != UINT32_C(0x80000000) || literal != 0)
    return 0;
  *count = 31;
  """ + rule_hit("fold_zero_extended_bit31") + """
  return 1;
#endif
"""
    if "compare_nar" in seen_expr:
        scalar += """#if defined(AIR_POSIT_NAR_COMPARE)
  /* NaR is the minimum posit encoding (2022 section 5.3), so a signed compare
   * against it is decided: x < NaR is false and x >= NaR is true. This
   * deliberately excludes unsigned predicates (raw bit tests, not posit
   * order) and the non-constant outcomes of <=, >, == and !=. */
  if (width != 32 && width != 64) return 0;
  uint64_t nar = width == 32 ? UINT32_C(0x80000000) : (UINT64_C(1) << 63);
  if (literal != nar) return 0;
  if (cc == AIR_CC_SLT) { *result = 0; return 1; }
  if (cc == AIR_CC_SGE) { *result = 1; return 1; }
  return 0;
#endif
"""
    if "bit_select" in seen_expr:
        scalar += """#if defined(AIR_INTEGER_BIT_SELECT_MASK)
  /* (x & ~m) | (y & m) blends disjoint bit sets from x and y under mask m.
   * Reject zero or full-width masks; those belong to simpler identities. */
  if (!width || !mask) return 0;
  uint64_t all = width == 64 ? UINT64_MAX : (UINT64_C(1) << width) - 1;
  if ((mask & all) == 0 || (mask & all) == all) return 0;
  """ + rule_hit("select_bits_by_mask") + """
  return 1;
#endif
"""
    if "double_neg" in seen_expr:
        scalar += """#if defined(AIR_INTEGER_DOUBLE_NEG)
  /* Two's-complement negation is an involution at every integer width. */
  if (!width) return 0;
  """ + rule_hit("cancel_double_neg") + """
  return 1;
#endif
"""
    if "double_not" in seen_expr:
        scalar += """#if defined(AIR_INTEGER_DOUBLE_NOT)
  /* Bitwise complement is an involution at every integer width. */
  if (!width) return 0;
  """ + rule_hit("cancel_double_not") + """
  return 1;
#endif
"""
    if "demorgan_and" in seen_expr:
        scalar += """#if defined(AIR_INTEGER_DEMORGAN_AND)
  /* De Morgan: (~x) & (~y) == ~(x | y) for all bitvector widths. */
  if (!width) return 0;
  """ + rule_hit("demorgan_and_to_nor") + """
  return 1;
#endif
"""
    if "demorgan_or" in seen_expr:
        scalar += """#if defined(AIR_INTEGER_DEMORGAN_OR)
  /* De Morgan: (~x) | (~y) == ~(x & y) for all bitvector widths. */
  if (!width) return 0;
  """ + rule_hit("demorgan_or_to_nand") + """
  return 1;
#endif
"""
    if "nested_zext" in seen_expr:
        scalar += """#if defined(AIR_INTEGER_REDUNDANT_ZEXT)
  /* An outer zero-extension that is at least as wide as the inner one
   * preserves all zeroed upper bits, so the inner extension is redundant. */
  if (!width || !inner_bytes || !outer_bytes || inner_bytes > outer_bytes ||
      outer_bytes * 8 > width)
    return 0;
  """ + rule_hit("drop_redundant_zext") + """
  return 1;
#endif
"""
    if "nested_sext" in seen_expr:
        scalar += """#if defined(AIR_INTEGER_REDUNDANT_SEXT)
  /* An outer sign-extension that is at least as wide as the inner one
   * replicates the same sign bit, so the inner extension is redundant. */
  if (!width || !inner_bytes || !outer_bytes || inner_bytes > outer_bytes ||
      outer_bytes * 8 > width)
    return 0;
  """ + rule_hit("drop_redundant_sext") + """
  return 1;
#endif
"""
    if "nested_zext_sext" in seen_expr:
        scalar += """#if defined(AIR_INTEGER_TRUNCATING_ZEXT_SEXT)
  /* The outer zero-extension observes only outer_bytes, which the inner
   * sign-extension leaves unchanged, so the inner extension is redundant
   * when the outer byte width does not exceed it. */
  if (!width || !inner_bytes || !outer_bytes || outer_bytes > inner_bytes ||
      inner_bytes > 4 || outer_bytes * 8 > width)
    return 0;
  """ + rule_hit("zext_of_sext_truncates") + """
  return 1;
#endif
"""
    if "nested_sext_zext" in seen_expr:
        scalar += """#if defined(AIR_INTEGER_TRUNCATING_SEXT_ZEXT)
  /* The outer sign-extension reads the sign of bit outer_bytes*8-1 only.
   * A narrower outer width keeps that bit inside the inner zero-extension's
   * unchanged low bytes, so the inner extension is redundant. */
  if (!width || !inner_bytes || !outer_bytes || outer_bytes > inner_bytes ||
      inner_bytes > 4 || outer_bytes * 8 > width)
    return 0;
  """ + rule_hit("sext_of_zext_truncates") + """
  return 1;
#endif
"""
    if "boolean_ext" in seen_expr:
        scalar += """#if defined(AIR_INTEGER_BOOLEAN_EXT)
  /* A boolean is already 0 or 1, so any nonzero integer extension of it is
   * the boolean itself; only the byte width has to be one AIR can encode. */
  if (!width || !ext_bytes || ext_bytes > 4 || ext_bytes * 8 > width)
    return 0;
  """ + rule_hit("drop_boolean_extension") + """
  return 1;
#endif
"""
    if "masked_pair_compare" in seen_expr:
        scalar += """#if defined(AIR_INTEGER_MASKED_COMPARE_TYPE)
  /* Both operands are masked by one full n-byte mask, so they are unsigned
   * narrow values; a signed ordered predicate is the unsigned one. */
  if (!width || !mask || cc < AIR_CC_SLT || cc > AIR_CC_SGE) return 0;
  uint64_t all = width == 64 ? UINT64_MAX : (UINT64_C(1) << width) - 1;
  /* A full-carrier mask retains the signed comparison's sign bit. */
  if ((mask & ~all) || (mask & (UINT64_C(1) << (width - 1)))) return 0;
  AirType narrow_type = mask == 0xff ? AIR_U8
                      : mask == 0xffff ? AIR_U16
                      : mask == 0xffffffff ? AIR_U32 : AIR_I64;
  if (narrow_type == AIR_I64) return 0;
  *narrow = narrow_type;
  *adjusted = (AirCc)(cc + 4);
  """ + rule_hit("narrow_masked_compare") + """
  return 1;
#endif
"""
    if "and_mask_compare" in seen_expr:
        scalar += """#if defined(AIR_INTEGER_MASK_COMPARE_OR)
  unsigned width = air_int_width(word);
  /* (x & M) cmp C == (x | ~M) cmp (C | ~M): the OR restores exactly the bits
   * the AND removed and the literal follows. Only EQ/NE compare whole values
   * this way; ordered compares need the masked operand itself. The narrow
   * type records how many bytes the masked value can occupy. */
  if (!width || (cc != AIR_CC_EQ && cc != AIR_CC_NE)) return 0;
  uint64_t all = width == 64 ? UINT64_MAX : (UINT64_C(1) << width) - 1;
  /* The literal must already live in the mask: otherwise the AND compare is
   * unsatisfiable while the OR compare can still hold. */
  if (literal & ~mask & all) return 0;
  /* One-way canonical form: only move to the shape whose mask has fewer set
   * bits, so the dual rule cannot undo this one. */
  if (__builtin_popcountll(~mask & all) >= __builtin_popcountll(mask & all))
    return 0;
  *or_mask = ~mask & all;
  *or_literal = literal | *or_mask;
  *narrow = !(*or_mask & ~UINT64_C(0xff)) ? AIR_U8
          : !(*or_mask & ~UINT64_C(0xffff)) ? AIR_U16
          : !(*or_mask & ~UINT64_C(0xffffffff)) ? AIR_U32 : AIR_U64;
  """ + rule_hit("mask_compare_to_or") + """
  return 1;
#endif
"""
    if "or_mask_literal_compare" in seen_expr:
        scalar += """#if defined(AIR_INTEGER_MASK_COMPARE_AND)
  unsigned width = air_int_width(word);
  /* (x | M) cmp C == (x & ~M) cmp (C & ~M): the AND removes exactly the
   * bits the OR fixed and the literal follows. Only EQ/NE compare whole
   * values. Exact when C already contains M; otherwise the OR compare is
   * unsatisfiable while the AND compare can still hold. */
  if (!width || (cc != AIR_CC_EQ && cc != AIR_CC_NE)) return 0;
  uint64_t all = width == 64 ? UINT64_MAX : (UINT64_C(1) << width) - 1;
  if (mask & ~literal & all) return 0;
  /* Same one-way canonical form as the AND-to-OR direction. */
  if (__builtin_popcountll(~mask & all) >= __builtin_popcountll(mask & all))
    return 0;
  *and_mask = ~mask & all;
  *and_literal = literal & *and_mask;
  *narrow = !(*and_mask & ~UINT64_C(0xff)) ? AIR_U8
          : !(*and_mask & ~UINT64_C(0xffff)) ? AIR_U16
          : !(*and_mask & ~UINT64_C(0xffffffff)) ? AIR_U32 : AIR_U64;
  """ + rule_hit("or_mask_compare_to_and") + """
  return 1;
#endif
"""
    if "shl_masked_compare" in seen_expr:
        scalar += """#if defined(AIR_INTEGER_SHL_AND_MASK_COMPARE)
  unsigned width = air_int_width(word);
  /* ((x << k) & M) cmp C == (x & (M >> k)) cmp (C >> k): the low k bits of a
   * left shift are zero, so M and C must not use them. Exact only when C is
   * inside M; otherwise the left side is unsatisfiable while the right side
   * can still hold. The output has no shift, so the rule cannot re-match. */
  if (!width || !shift || shift >= width) return 0;
  uint64_t all = width == 64 ? UINT64_MAX : (UINT64_C(1) << width) - 1;
  uint64_t low = (UINT64_C(1) << shift) - 1;
  if ((mask & low) || (literal & low) || (mask & ~all) || (literal & ~all) ||
      (literal & ~mask))
    return 0;
  *folded_mask = (mask >> shift) & all;
  *folded_literal = literal >> shift;
  *narrow = !(*folded_mask & ~UINT64_C(0xff)) ? AIR_U8
          : !(*folded_mask & ~UINT64_C(0xffff)) ? AIR_U16
          : !(*folded_mask & ~UINT64_C(0xffffffff)) ? AIR_U32 : AIR_U64;
  """ + rule_hit("shl_and_mask_compare") + """
  return 1;
#endif
"""
    if "shr_mask_compare" in seen_expr:
        scalar += """#if defined(AIR_INTEGER_SHR_MASK_NARROW)
  unsigned width = air_int_width(word);
  /* A logical right shift by k has zeros above 64-k, so mask bits above that
   * range can never be set and are dropped. One-way: the narrowed mask has no
   * such bits, so the proof declines on its own result. */
  if (!width || !shift || shift >= width) return 0;
  uint64_t all = width == 64 ? UINT64_MAX : (UINT64_C(1) << width) - 1;
  uint64_t folded = mask & (all >> shift);
  if (folded == mask) return 0;
  *folded_mask = folded;
  *narrow = !(folded & ~UINT64_C(0xff)) ? AIR_U8
          : !(folded & ~UINT64_C(0xffff)) ? AIR_U16
          : !(folded & ~UINT64_C(0xffffffff)) ? AIR_U32 : AIR_U64;
  """ + rule_hit("shr_mask_narrow") + """
  return 1;
#endif
"""
    for kind, inverse in (("add_literal_compare", "sub"), ("sub_literal_compare", "add")):
        if kind not in seen_expr:
            continue
        macro = "AIR_INTEGER_ADD_COMPARE_COMMUTE" if kind == "add_literal_compare" \
            else "AIR_INTEGER_SUB_COMPARE_COMMUTE"
        rule = "add_literal_compare_commute" if kind == "add_literal_compare" \
            else "sub_literal_compare_commute"
        shape = "(x + C) cmp D <=> x cmp (D - C)" if kind == "add_literal_compare" \
            else "(x - C) cmp D <=> x cmp (D + C)"
        fold = "(literal - amount)" if kind == "add_literal_compare" else "(literal + amount)"
        scalar += f"""#if defined({macro})
  /* {shape} for EQ/NE: the constant step is a bijection at the matched
   * width, so the comparison is exact for every C and D. */
  if (!width || (cc != AIR_CC_EQ && cc != AIR_CC_NE)) return 0;
  uint64_t all = width == 64 ? UINT64_MAX : (UINT64_C(1) << width) - 1;
  *adjusted = {fold} & all;
  """ + rule_hit(rule) + """
  return 1;
#endif
"""
    if "shr_shl_pair" in seen_expr:
        scalar += """#if defined(AIR_INTEGER_SHR_SHL_ROUNDTRIP)
  /* (x >>u k) << k clears the low k bits. */
  if (!width || !shift || shift >= width) return 0;
  uint64_t all = width == 64 ? UINT64_MAX : (UINT64_C(1) << width) - 1;
  *mask = (all << shift) & all;
  *narrow = !(*mask & ~UINT64_C(0xff)) ? AIR_U8
          : !(*mask & ~UINT64_C(0xffff)) ? AIR_U16
          : !(*mask & ~UINT64_C(0xffffffff)) ? AIR_U32 : AIR_U64;
  """ + rule_hit("roundtrip_shr_shl") + """
  return 1;
#endif
"""
    if "shl_shr_pair" in seen_expr:
        scalar += """#if defined(AIR_INTEGER_SHL_SHR_ROUNDTRIP)
  /* (x << k) >>u k clears the high k bits. */
  if (!width || !shift || shift >= width) return 0;
  uint64_t all = width == 64 ? UINT64_MAX : (UINT64_C(1) << width) - 1;
  *mask = all >> shift;
  *narrow = !(*mask & ~UINT64_C(0xff)) ? AIR_U8
          : !(*mask & ~UINT64_C(0xffff)) ? AIR_U16
          : !(*mask & ~UINT64_C(0xffffffff)) ? AIR_U32 : AIR_U64;
  """ + rule_hit("roundtrip_shl_shr") + """
  return 1;
#endif
"""
    if "shl_and_shr_chain" in seen_expr:
        scalar += """#if defined(AIR_INTEGER_MASK_SHIFT_CHAIN)
  /* ((x << k) & M) >>u k == x & (M >> k): the final shift removes exactly the
   * bits the mask can keep from the shifted-in low range, so M must not use
   * them. */
  if (!width || !shift || shift >= width) return 0;
  uint64_t all = width == 64 ? UINT64_MAX : (UINT64_C(1) << width) - 1;
  uint64_t low = (UINT64_C(1) << shift) - 1;
  if ((mask & low) || (mask & ~all)) return 0;
  *folded = (mask >> shift) & all;
  *narrow = !(*folded & ~UINT64_C(0xff)) ? AIR_U8
          : !(*folded & ~UINT64_C(0xffff)) ? AIR_U16
          : !(*folded & ~UINT64_C(0xffffffff)) ? AIR_U32 : AIR_U64;
  """ + rule_hit("mask_shift_chain") + """
  return 1;
#endif
"""
    if "shr_pair_compare" in seen_expr:
        scalar += """#if defined(AIR_INTEGER_SHR_COMPARE_TYPE)
  /* Both operands are logical right shifts by one count, hence nonnegative.
   * A count that leaves at most n bytes gives the narrow type U8/U16/U32; a
   * signed ordered predicate is the unsigned one. */
  if (!width || !shift || shift >= width || cc < AIR_CC_SLT || cc > AIR_CC_SGE)
    return 0;
  unsigned bound = width - shift;
  AirType narrow_type = bound <= 8 ? AIR_U8 : bound <= 16 ? AIR_U16
                      : bound <= 32 ? AIR_U32 : AIR_I64;
  if (narrow_type == AIR_I64) return 0;
  *narrow = narrow_type;
  *adjusted = (AirCc)(cc + 4);
  """ + rule_hit("narrow_shift_compare") + """
  return 1;
#endif
"""
    for kind, (ext, outer, macro, rule_name) in EXTENSION_PAIR_MATCH.items():
        if kind not in seen_expr:
            continue
        bitwise = {"and": "&", "or": "|", "xor": "^"}[outer]
        upper = ("a zero fill" if ext == "zext" else
                 "a copy of the sign bit")
        scalar += f"""#if defined({macro})
  /* ({ext}_n x) {bitwise} ({ext}_n y) == {ext}_n (x {bitwise} y): above n
   * bytes both operands are {upper}, and the bitwise op of two such
   * fills is the fill of the op on the source bits. Require a common
   * nonzero byte width that fits in the matched word. */
  if (!width || !lhs_bytes || lhs_bytes != rhs_bytes || lhs_bytes > 4 ||
      lhs_bytes * 8 > width)
    return 0;
  *bytes = (unsigned)lhs_bytes;
  {rule_hit(rule_name)}
  return 1;
#endif
"""
    if "nested_shl" in seen_expr:
        scalar += """#if defined(AIR_INTEGER_COMBINE_SHL)
  /* Combine (x << c1) << c2 into x << (c1 + c2) only when the sum stays
   * strictly inside the operand width (no overshift masking mismatch). */
  if (!width || first >= width || second >= width || first > width - 1 - second)
    return 0;
  *total = (unsigned)(first + second);
  """ + rule_hit("combine_shl_shl") + """
  return 1;
#endif
"""
    if "nested_shr" in seen_expr:
        scalar += """#if defined(AIR_INTEGER_COMBINE_SHR)
  /* Combine (x >>u c1) >>u c2 into x >>u (c1 + c2) within operand width. */
  if (!width || first >= width || second >= width || first > width - 1 - second)
    return 0;
  *total = (unsigned)(first + second);
  """ + rule_hit("combine_shr_shr") + """
  return 1;
#endif
"""
    if "nested_sar" in seen_expr:
        scalar += """#if defined(AIR_INTEGER_COMBINE_SAR)
  /* Combine (x >>s c1) >>s c2 into x >>s (c1 + c2) within operand width. */
  if (!width || first >= width || second >= width || first > width - 1 - second)
    return 0;
  *total = (unsigned)(first + second);
  """ + rule_hit("combine_sar_sar") + """
  return 1;
#endif
"""
    if "udiv_pow2" in seen_expr:
        scalar += """#if defined(AIR_INTEGER_UDIV_POW2)
  /* Unsigned division by a power of two strictly between 1 and 2^width
   * reduces to a logical right shift by log2(divisor). */
  if (!width || divisor <= 1 || (divisor & (divisor - 1)) != 0) return 0;
  uint64_t all = width == 64 ? UINT64_MAX : (UINT64_C(1) << width) - 1;
  if (divisor & ~all) return 0;
  unsigned shift = (unsigned)__builtin_ctzll(divisor);
  if (shift >= width) return 0;
  *count = shift;
  """ + rule_hit("udiv_pow2_shift") + """
  return 1;
#endif
"""
    if "umod_pow2" in seen_expr:
        scalar += """#if defined(AIR_INTEGER_UMOD_POW2)
  /* Unsigned remainder by a power of two strictly between 1 and 2^width
   * reduces to bitwise AND with (divisor - 1). */
  if (!width || divisor <= 1 || (divisor & (divisor - 1)) != 0) return 0;
  uint64_t all = width == 64 ? UINT64_MAX : (UINT64_C(1) << width) - 1;
  if (divisor & ~all) return 0;
  *mask = divisor - 1;
  """ + rule_hit("umod_pow2_mask") + """
  return 1;
#endif
"""
    if "self_compare" in seen_expr:
        scalar += """#if defined(AIR_INTEGER_SELF_COMPARE)
  /* Pure integer self-comparisons are decided by predicate reflexivity.
   * Floating-point comparisons stay excluded because NaN is unordered. */
  if (!width || lhs != rhs) return 0;
  if (cc == AIR_CC_EQ || cc == AIR_CC_SLE || cc == AIR_CC_SGE ||
      cc == AIR_CC_ULE || cc == AIR_CC_UGE) {
    *result = 1;
    """ + rule_hit("fold_self_compare") + """
    return 1;
  }
  if (cc == AIR_CC_NE || cc == AIR_CC_SLT || cc == AIR_CC_SGT ||
      cc == AIR_CC_ULT || cc == AIR_CC_UGT) {
    *result = 0;
    """ + rule_hit("fold_self_compare") + """
    return 1;
  }
  return 0;
#endif
"""
    if "negate_literal_compare" in seen_expr:
        scalar += """#if defined(AIR_INTEGER_NEGATE_LITERAL_COMPARE)
  /* -(x) CMP C is x CMP -C for equality; AIR arithmetic wraps, so an
   * ordering predicate is not admitted. Mask to the compared width. */
  if (!width || (cc != AIR_CC_EQ && cc != AIR_CC_NE)) return 0;
  uint64_t all = width == 64 ? UINT64_MAX : (UINT64_C(1) << width) - 1;
  *adjusted = (UINT64_C(0) - literal) & all;
  """ + rule_hit("negate_literal_compare") + """
  return 1;
#endif
"""
    if "not_zero_compare" in seen_expr:
        scalar += """#if defined(AIR_INTEGER_NOT_ZERO_COMPARE)
  /* ~x CMP 0 is x CMP all-ones at the same width (EQ/NE only). */
  if (!width || zero != 0 || (cc != AIR_CC_EQ && cc != AIR_CC_NE)) return 0;
  *all_bits = width == 64 ? UINT64_MAX : (UINT64_C(1) << width) - 1;
  """ + rule_hit("not_zero_compare") + """
  return 1;
#endif
"""
    if "boolean_one_equality" in seen_expr:
        scalar += """#if defined(AIR_INTEGER_BOOLEAN_ONE_EQUALITY)
  /* A 0/1 producer compared EQ with 1 is the producer itself. */
  if (!width || cc != AIR_CC_EQ || literal != 1) return 0;
  """ + rule_hit("boolean_one_equality") + """
  return 1;
#endif
"""
    if "select_zero_one" in seen_expr:
        scalar += """#if defined(AIR_INTEGER_SELECT_ZERO_ONE)
  /* select c, 0, 1 is the logical not of c in the select's result width. */
  if (!width || yes != 0 || no != 1) return 0;
  """ + rule_hit("select_zero_one") + """
  return 1;
#endif
"""
    if "select_one_zero" in seen_expr:
        scalar += """#if defined(AIR_INTEGER_SELECT_ONE_ZERO)
  /* select c, 1, 0 is the 0/1 predicate c != 0. */
  if (!width || yes != 1 || no != 0) return 0;
  *normalized = AIR_CC_NE;
  """ + rule_hit("select_one_zero") + """
  return 1;
#endif
"""
    if "boolean_xor_one" in seen_expr or "zero_one_xor_one" in seen_expr:
        scalar += """#if defined(AIR_INTEGER_BOOLEAN_XOR_ONE)
  /* A 0/1 word XOR 1 is its logical complement. */
  if (!width || mask != 1) return 0;
  """ + rule_hit("boolean_xor_one") + """
  return 1;
#endif
"""
    if "zero_one_one_minus" in seen_expr:
        scalar += """#if defined(AIR_INTEGER_ONE_MINUS_ZERO_ONE)
  /* 1 - z is !z for a 0/1 z. The left literal must be exactly one: 0 - z
   * is two's-complement negation, which is all ones for z=1. */
  if (!width || one != 1) return 0;
  """ + rule_hit("zero_one_one_minus") + """
  return 1;
#endif
"""
    if "zero_one_or_one" in seen_expr:
        scalar += """#if defined(AIR_INTEGER_ZERO_ONE_OR_ONE)
  /* A 0/1 value OR-ed with one is one. */
  if (!width || mask != 1) return 0;
  """ + rule_hit("zero_one_or_one") + """
  return 1;
#endif
"""
    if "mask_one_nonzero_compare" in seen_expr:
        scalar += """#if defined(AIR_INTEGER_MASK_ONE_NONZERO_COMPARE)
  /* x & 1 is already 0/1, so comparing it NE with zero is the value itself. */
  if (!width || cc != AIR_CC_NE || mask != 1) return 0;
  """ + rule_hit("mask_one_nonzero_compare") + """
  return 1;
#endif
"""
    if "zero_one_compare_equal" in seen_expr:
        scalar += """#if defined(AIR_INTEGER_ZERO_ONE_IS_ONE)
  /* A 0/1 value compared EQ with one, or NE with zero, is the value. */
  if ((cc == AIR_CC_EQ && literal == 1) || (cc == AIR_CC_NE && literal == 0)) {
    """ + rule_hit("zero_one_compare_equal") + """
    return 1;
  }
  return 0;
#endif
"""
    if "zero_one_compare_not" in seen_expr:
        scalar += """#if defined(AIR_INTEGER_ZERO_ONE_IS_NOT_ONE)
  /* A 0/1 value compared EQ with zero, or NE with one, is its negation. */
  if ((cc == AIR_CC_EQ && literal == 0) || (cc == AIR_CC_NE && literal == 1)) {
    """ + rule_hit("zero_one_compare_not") + """
    return 1;
  }
  return 0;
#endif
"""
    if "select_zero_one_value" in seen_expr:
        scalar += """#if defined(AIR_INTEGER_SELECT_ZERO_ONE_CLASS)
  /* select z, 1, 0 is z when z is already 0/1. */
  if (!width || yes != 1 || no != 0) return 0;
  """ + rule_hit("select_zero_one_value") + """
  return 1;
#endif
"""
    if "zero_one_add_one_keep" in seen_expr:
        scalar += """#if defined(AIR_INTEGER_ADD_ONE_COMPARE_KEEP)
  /* z + 1 is 1 or 2: equal 2 and not-equal 1 both mean z. Width 1 would
   * wrap 1 + 1 to zero, so at least two bits are required. */
  if (width < 2 || (cc != AIR_CC_EQ && cc != AIR_CC_NE)) return 0;
  if ((cc == AIR_CC_EQ && literal != 2) || (cc == AIR_CC_NE && literal != 1))
    return 0;
  """ + rule_hit("zero_one_add_one_keep") + """
  return 1;
#endif
"""
    if "zero_one_add_one_negate" in seen_expr:
        scalar += """#if defined(AIR_INTEGER_ADD_ONE_COMPARE_NEGATE)
  /* z + 1 is 1 or 2: equal 1 and not-equal 2 both mean !z. */
  if (width < 2 || (cc != AIR_CC_EQ && cc != AIR_CC_NE)) return 0;
  if ((cc == AIR_CC_EQ && literal != 1) || (cc == AIR_CC_NE && literal != 2))
    return 0;
  """ + rule_hit("zero_one_add_one_negate") + """
  return 1;
#endif
"""
    names = {rule.name for rule in rules}
    used_proofs = {proof.name for rule in rules for arm in rule.arms for proof in arm.proofs}
    emitted = set()
    for kind in MINMAX_PAIR:
        if kind not in seen_expr:
            continue
        suffix = kind.removeprefix("minmax_pair_")
        op = {"eq": "ICMP", "ne": "ICMP"}.get(suffix, suffix.upper())
        if suffix == "eq":
            predicate = "outer_value->aux == AIR_CC_EQ"
        elif suffix == "ne":
            predicate = "outer_value->aux == AIR_CC_NE"
        else:
            predicate = "1"
        scalar += f"""#if defined(AIR_INTEGER_MINMAX_PAIR_{suffix.upper()})
  {{
    /* minmax_select_pair: select(c, x, y) OP select(c, y, x) is x OP y for
     * a commutative OP and every selector c. The two selects must share one
     * already-evaluated condition and swap their arms exactly; no ordering
     * fact about the condition is assumed, so min/max pairs are the special
     * case where c orders x and y. */
    const AirValue *outer_value = &f->v[outer];
    const AirValue *left = &f->v[outer_value->a];
    const AirValue *right = &f->v[outer_value->b];
    unsigned width = air_int_width(left->type);
    if (outer_value->op == AIR_{op} && width &&
        left->op == AIR_SELECT && right->op == AIR_SELECT &&
        left->a == right->a && left->b == right->c && left->c == right->b &&
        left->b != left->c && left->type == right->type &&
        air_int_width(f->v[left->b].type) == width &&
        air_int_width(f->v[left->c].type) == width &&
        (outer_value->op == AIR_ICMP || air_int_width(outer_value->type) == width) &&
        (outer_value->op != AIR_ICMP || ({predicate}))) {{
      x = left->b; y = left->c;
      air_rule_hit(AIR_RULE_STAT_{kind});
    }}
  }}
#endif
"""
    if "select_neg_zero" in seen_expr:
        scalar += """#if defined(AIR_INTEGER_SELECT_NEG_ZERO)
  {
    /* select_neg_zero: select(c, x, -x) == 0 is x == 0 for every selector c,
     * because an arm and its negation are both zero exactly when x is. Only
     * the equality predicates are admitted and the zero literal stays. */
    const AirValue *outer_value = &f->v[outer];
    if (outer_value->op == AIR_ICMP &&
        (outer_value->aux == AIR_CC_EQ || outer_value->aux == AIR_CC_NE)) {
      unsigned first = outer_value->a, second = outer_value->b;
      const AirValue *sel = &f->v[first];
      const AirValue *zero = &f->v[second];
      if (sel->op != AIR_SELECT) {
        unsigned swap = first; first = second; second = swap;
        sel = &f->v[first]; zero = &f->v[second];
      }
      unsigned width = air_int_width(sel->type);
      const AirValue *yes = &f->v[sel->b], *no = &f->v[sel->c];
      unsigned common = UINT32_MAX;
      if (sel->op == AIR_SELECT && width &&
          zero->op == AIR_IMM && zero->imm == 0 &&
          air_int_width(zero->type) == width &&
          yes->type == sel->type && no->type == sel->type) {
        if (yes->op == AIR_NEG && yes->a == sel->c) common = sel->c;
        else if (no->op == AIR_NEG && no->a == sel->b) common = sel->b;
      }
      if (common != UINT32_MAX && air_int_width(f->v[common].type) == width) {
        value = common;
        air_rule_hit(AIR_RULE_STAT_minmax_neg_zero_compare);
      }
    }
  }
#endif
"""
    if "minmax_absorb" in seen_expr:
        scalar += """#if defined(AIR_INTEGER_MINMAX_ABSORB)
  {
    /* minmax_absorbed: min(min(x,y), z) and max(max(x,y), z) keep the inner
     * select when z is one of its inputs; min(max(x,y), z) and
     * max(min(x,y), z) keep z. Every select here is a checked ordering
     * compare, so the four match.pd absorption forms share one proof. */
    const AirValue *outer_value = &f->v[outer];
    AirLocalMinMax o;
    if (outer_value->op == AIR_SELECT && air_local_minmax(f, outer_value, &o)) {
      for (unsigned pick = 0; pick < 2 && kept == UINT32_MAX; pick++) {
        unsigned inner = pick ? outer_value->c : outer_value->b;
        unsigned survivor = pick ? outer_value->b : outer_value->c;
        AirLocalMinMax m;
        if (f->v[inner].op != AIR_SELECT || inner == survivor) continue;
        if (!air_local_minmax(f, &f->v[inner], &m)) continue;
        if (o.family != m.family) continue;
        if (survivor != m.x && survivor != m.y) continue;
        kept = o.max == m.max ? inner : survivor;
        air_rule_hit(AIR_RULE_STAT_minmax_absorb);
      }
    }
  }
#endif
"""
    if "minmax_bound_pair" in seen_expr:
        scalar += """#if defined(AIR_INTEGER_MINMAX_BOUND_DOMINANCE)
  {
    /* minmax_bound_dominance: two same-direction literal bounds on one word.
     * min(max(x,a),max(x,b)) = max(x,min(a,b)) and its three relatives, so the
     * result is the existing select with the smaller literal for a min and
     * the larger literal for a max. Literal clamp forms whose other arm is
     * itself a bound are not covered by air_local_fold_bounds. */
    const AirValue *outer_value = &f->v[outer];
    AirLocalMinMax o;
    if (outer_value->op == AIR_SELECT && air_local_minmax(f, outer_value, &o)) {
      unsigned u = outer_value->b, w = outer_value->c;
      AirLocalBound bu, bw;
      if (u != w && air_local_bound(f, &f->v[u], &bu) &&
          air_local_bound(f, &f->v[w], &bw) &&
          bu.input == bw.input && bu.family == bw.family &&
          bu.max == bw.max && bu.family == o.family) {
        AirCc cc = bu.family == 1
                    ? (o.max ? AIR_CC_SGE : AIR_CC_SLE)
                    : (o.max ? AIR_CC_UGE : AIR_CC_ULE);
        survivor = air_fold_icmp(cc, f->v[bu.literal].imm,
                                 f->v[bw.literal].imm) ? u : w;
        air_rule_hit(AIR_RULE_STAT_minmax_bound_dominance);
      }
    }
  }
#endif
"""
    if "minmax_order_pair" in seen_expr:
        scalar += """#if defined(AIR_INTEGER_MINMAX_ORDER_COMPARE)
  {
    /* minmax_order_compare: for a genuine min/max pair (one ordering compare,
     * swapped arms), an ordered compare of the pair is a plain compare of its
     * inputs: min<max is x!=y, min<=max is true, min>max is false and
     * min>=max is x==y. Constant outcomes stay as self-comparisons so the
     * ordinary self-compare path decides them. */
    const AirValue *outer_value = &f->v[outer];
    if (outer_value->op == AIR_ICMP) {
      AirCc cc = (AirCc)outer_value->aux;
      const AirValue *left = &f->v[outer_value->a];
      const AirValue *right = &f->v[outer_value->b];
      AirLocalMinMax m;
      int family = air_local_cc_family(cc);
      if (left->op == AIR_SELECT && right->op == AIR_SELECT &&
          left->a == right->a && left->b == right->c && left->c == right->b &&
          left->b != left->c && left->type == right->type && family &&
          air_local_minmax(f, left, &m) && m.family == family) {
        AirCc norm = m.max ? air_local_cc_swapped(cc) : cc;
        AirCc out = cc;
        unsigned x = m.x, y = m.y;
        switch (norm) {
        case AIR_CC_SLT: case AIR_CC_ULT: out = AIR_CC_NE; break;
        case AIR_CC_SLE: case AIR_CC_ULE:
          out = family == 1 ? AIR_CC_SLE : AIR_CC_ULE; y = x; break;
        case AIR_CC_SGT: case AIR_CC_UGT:
          out = family == 1 ? AIR_CC_SGT : AIR_CC_UGT; y = x; break;
        case AIR_CC_SGE: case AIR_CC_UGE: out = AIR_CC_EQ; break;
        default: break;
        }
        normalized = out;
        first = x;
        second = y;
        air_rule_hit(AIR_RULE_STAT_minmax_ordered_compare);
      }
    }
  }
#endif
"""
    if "minmax_neg_pair" in seen_expr:
        scalar += """#if defined(AIR_INTEGER_MINMAX_NEG_SUM)
  {
    /* neg_pair_cancels: select(c,x,-x) + select(c,-x,x) is zero for every
     * selector c, because the two arms of one select cancel in the other. */
    const AirValue *outer_value = &f->v[outer];
    if (outer_value->op == AIR_ADD && air_int_width(outer_value->type)) {
      const AirValue *l = &f->v[outer_value->a];
      const AirValue *r = &f->v[outer_value->b];
      if (l->op == AIR_SELECT && r->op == AIR_SELECT && l->a == r->a &&
          l->b == r->c && l->c == r->b &&
          l->type == outer_value->type && r->type == outer_value->type) {
        const AirValue *p = &f->v[l->b], *q = &f->v[l->c];
        unsigned base = UINT32_MAX;
        if (p->op == AIR_NEG && p->a == l->c) base = l->c;
        else if (q->op == AIR_NEG && q->a == l->b) base = l->b;
        if (base != UINT32_MAX && air_int_width(f->v[base].type) ==
            air_int_width(outer_value->type)) {
          cancelled = 1;
          air_rule_hit(AIR_RULE_STAT_minmax_neg_sum);
        }
      }
    }
  }
#endif
"""
    names = {rule.name for rule in rules}
    emitted = set()
    for kind, recipe in STRUCTURAL_EXPR.items():
        if recipe.get("context", "air") not in ("air", "egraph"):
            fail(1, f"structural fragment {recipe['section']} has unknown context "
                    f"{recipe.get('context')}")
        if ((kind not in seen_expr and kind not in used_proofs) or
                recipe["section"] in emitted):
            continue
        missing = [name for name in recipe["rules"] if name not in names]
        if missing:
            fail(1, f"structural fragment {recipe['section']} needs rule(s) "
                    f"{', '.join(missing)}")
        emitted.add(recipe["section"])
        scalar += (f"#if defined({recipe['section']})\n{recipe['body']}"
                   "#endif\n")
    if arith:
        scalar += ("#if defined(AIR_INTEGER_ARITH_FOLD)\n"
                   "  /* Sealed arithmetic reassociation, cancellation and\n"
                   "   * factoring. The include site supplies the matched value\n"
                   "   * graph, its operands and the rewrite context; each block\n"
                   "   * proves its shape before building one replacement. */\n"
                   + "".join(arith) + "#endif\n")
    target_header = ("/* Generated by gen_optimizer_rules.py from target rule sources. Do not edit. */\n"
                     "#ifndef AIR_REWRITE_TARGET_H\n#define AIR_REWRITE_TARGET_H\n\n"
                     "#include <stdint.h>\n#include <limits.h>\n"
                     '#include "air/risc64_bits.h"\n\n'
                     + "".join(target) + "#endif\n")
    return {OUTPUTS[0]: scalar, OUTPUTS[1]: header + cfg,
            OUTPUTS[2]: (header + "#if defined(AIR_REWRITE_CFG_REPEATED_TEST)\n"
                         + repeated_test + "#elif defined(AIR_REWRITE_CFG_BRIDGE_BRANCH)\n"
                         + bridge_branch + "#elif defined(AIR_REWRITE_CFG_PHI_OPERANDS)\n"
                         + phi_operands + "".join(named_phi)
                         + "#elif defined(AIR_REWRITE_CFG_PHI_BRANCH)\n"
                         + phi_branch + "#elif defined(AIR_REWRITE_CFG_LOOP_TEST)\n"
                         + loop_test + "#elif defined(AIR_REWRITE_CFG_EDGE_SPLIT)\n"
                         + edge_split + "#elif defined(AIR_REWRITE_CFG_PHI_MERGE)\n"
                         + phi_merge + "#elif defined(AIR_REWRITE_CFG_MEMORY_LOOP)\n"
                         + idiom + "#else\n" + optin + "#endif\n"),
            OUTPUTS[3]: header + copy + restrict_copy + byte_fill,
            OUTPUTS[4]: header + terminal_return_adapter(terminal),
            OUTPUTS[5]: stats_header(rules),
            OUTPUTS[6]: target_header, OUTPUTS[7]: header + popcount}


def rule_hit(rule: str) -> str:
    """One generated matcher entry counter; the macro is a no-op by default."""
    return f"air_rule_hit(AIR_RULE_STAT_{rule});"


def stats_header(rules: list[Rule]) -> str:
    names = []
    for rule in rules:
        if rule.name not in names:
            names.append(rule.name)
    ids = "".join(f"  AIR_RULE_STAT_{name},\n" for name in names)
    return f"""/* Generated by gen_optimizer_rules.py from AIR rule sources. Do not edit. */
#ifndef AIR_REWRITE_STATS_H
#define AIR_REWRITE_STATS_H

/* Per-rule matcher counters. Off in ordinary builds: air_rule_hit expands
 * to nothing unless AIR_RULES_STATS is defined to 1. Generated matchers are
 * inline in headers, so an enabled build keeps one counter array per
 * including translation unit. */
#if defined(AIR_RULES_STATS) && AIR_RULES_STATS
enum {{
{ids}  AIR_RULE_STAT_COUNT
}};
static unsigned long air_rule_hits[AIR_RULE_STAT_COUNT];
static inline void air_rule_hit(unsigned rule) {{ air_rule_hits[rule]++; }}
static inline unsigned long air_rule_hit_count(unsigned rule) {{
  return air_rule_hits[rule];
}}
#else
#define air_rule_hit(rule) ((void)0)
#endif

#endif
"""


def describe_arm(arm: Arm) -> dict:
    """Describe one arm's DSL facts, after the same validation used for C emission."""
    bindings: dict[str, tuple[str | None, int | None]] = {}

    def declarations(args, step):
        for arg in args:
            bindings[arg.name] = (arg.kind, step)
        described = []
        for arg in args:
            item = {"name": arg.name, "type": arg.kind}
            if arg.repeat != "one":
                item["repeat"] = arg.repeat
            described.append(item)
        return described

    def references(args):
        refs = []
        for arg in args:
            kind, step = bindings[arg.name]
            refs.append({"name": arg.name, "type": kind, "from_proof": step})
        return refs

    match = {"constructor": arm.pattern.name, "line": arm.pattern.line,
             "outputs": declarations(arm.pattern.args, None)}
    requirements = []
    for step, proof in enumerate(arm.proofs, 1):
        inputs = references(proof.inputs)
        requirements.append({"proof": proof.name, "line": proof.line, "step": step,
                             "inputs": inputs, "outputs": declarations(proof.outputs, step)})
    rewrite = {"constructor": arm.replacement.name, "line": arm.replacement.line,
               "inputs": references(arm.replacement.args)}
    return {"match": match, "require": requirements, "rewrite": rewrite}


def rule_hit(rule: str) -> str:
    """One generated matcher entry counter; the macro is a no-op by default."""
    return f"air_rule_hit(AIR_RULE_STAT_{rule});"


def stats_header(rules: list[Rule]) -> str:
    names = []
    for rule in rules:
        if rule.name not in names:
            names.append(rule.name)
    ids = "".join(f"  AIR_RULE_STAT_{name},\n" for name in names)
    return f"""/* Generated by gen_optimizer_rules.py from AIR rule sources. Do not edit. */
#ifndef AIR_REWRITE_STATS_H
#define AIR_REWRITE_STATS_H

/* Per-rule matcher counters. Off in ordinary builds: air_rule_hit expands
 * to nothing unless AIR_RULES_STATS is defined to 1. Generated matchers are
 * inline in headers, so an enabled build keeps one counter array per
 * including translation unit. */
#if defined(AIR_RULES_STATS) && AIR_RULES_STATS
enum {{
{ids}  AIR_RULE_STAT_COUNT
}};
static unsigned long air_rule_hits[AIR_RULE_STAT_COUNT];
static inline void air_rule_hit(unsigned rule) {{ air_rule_hits[rule]++; }}
static inline unsigned long air_rule_hit_count(unsigned rule) {{
  return air_rule_hits[rule];
}}
#else
#define air_rule_hit(rule) ((void)0)
#endif

#endif
"""


def describe_rule(rule: Rule) -> dict:
    item = {"rule": rule.name, "line": rule.line, "category": rule.category}
    item.update(describe_arm(rule.arms[0]))
    if rule.alternatives:
        item["alternatives"] = [describe_arm(arm) for arm in rule.alternatives]
    return item


# Static rule-to-artifact inventory for --coverage and --explain. The lowering
# text remains the source of truth; these entries name the consuming
# translation unit and the symbols a rule contributes so the inventory needs
# no build-tree search. A generator test checks every symbol against the
# emitted C for the production catalog.
@dataclass(frozen=True)
class Site:
    output: str
    symbols: tuple[str, ...]
    consumers: tuple[str, ...]


EXPR_CONSUMERS = ("src/sched.c", "include/air/local_combine.h",
                  "src/rules/integer_identity.h", "src/rules/integer_rhs.h")
PASSES = {
    "rewrite_expr.inc": "scalar scheduler/local combine",
    "rewrite_cfg.h": "jump threading",
    "rewrite_cfg_optin.h": "opt-in CFG probes",
    "rewrite_cir_copy.h": "C23 private byte copy",
    "rewrite_cir_return.h": "C23 terminal return",
    "rewrite_cir_popcount.h": "C23 private popcount loop",
    "rewrite_x64_div_roles.h": "x64 native allocation",
    "rewrite_target.h": "target selection",
}
EXPR_SECTIONS = {
    "mul": "AIR_INTEGER_MUL_POW2",
    "nested_add": "AIR_INTEGER_ADD_CONST_REASSOC",
    "xor_literal_compare": "AIR_INTEGER_XOR_LITERAL_COMPARE",
    "and_mask_equalities": "AIR_INTEGER_MERGE_MASK_EQUALITIES",
    "or_masked_word": "AIR_INTEGER_OR_COVERED_MASK",
    "union_masked_words": "AIR_INTEGER_COMMON_MASK_UNION",
    "xor_masked_words": "AIR_INTEGER_COMMON_MASK_XOR",
    "udiv_selected_literals": "AIR_INTEGER_SELECTED_POWER_SHIFTS",
    "one_hot_literal_compare": "AIR_INTEGER_ONE_HOT_COMPARE",
    "logical_shift_mask_compare": "AIR_INTEGER_LOGICAL_SHIFT_MASK_COMPARE",
    "masked_zero_compare": "AIR_INTEGER_SIGN_BIT_ZERO_COMPARE",
    "zero32_mask_compare": "AIR_INTEGER_ZERO32_BIT_SHIFT",
    # Defined by the scalar lane: truth-only mask motion.
    "truth_masked_shift": "AIR_INTEGER_TRUTH_SHIFT_MASK",
    # Posit NaR folding: a section with no per-rule hit counter.
    "compare_nar": "AIR_POSIT_NAR_COMPARE",
    # Structural proof pilot: AirFunction/value-id context, value-id output.
    "nested_xor": "AIR_INTEGER_XOR_RHS_PAIR",
    "or_absorbed": "AIR_INTEGER_CONTAINS_OPERAND",
    "and_absorbed": "AIR_INTEGER_CONTAINS_OPERAND",
    "or_and_xor": "AIR_INTEGER_UNION_INTERSECTION_PAIR",
    "and_complement": "AIR_INTEGER_COMPLEMENT_PAIR",
    "or_complement": "AIR_INTEGER_COMPLEMENT_PAIR",
    "xor_complement": "AIR_INTEGER_COMPLEMENT_PAIR",
    # Structural lattice identities: AirFunction-aware proofs, wrapper edits.
    "or_xor": "AIR_INTEGER_OR_XOR_PAIR",
    "and_not_xor": "AIR_INTEGER_AND_NOT_XOR",
    "or_decomposed": "AIR_INTEGER_OR_DECOMPOSED",
    "xor_xor_or": "AIR_INTEGER_XOR_XOR_OR",
    "or_of_and_xor": "AIR_INTEGER_OR_AND_XOR",
    "xor_and_xor": "AIR_INTEGER_XOR_AND_XOR",
    "or_and_not_xor": "AIR_INTEGER_OR_AND_NOT_XOR",
    "bitfield_extract": "AIR_INTEGER_BITFIELD_EXTRACT",
    # ISLE/match.pd bitwise, extension, shift-combine, strength-reduction and comparison rules.
    "bit_select": "AIR_INTEGER_BIT_SELECT_MASK",
    "double_neg": "AIR_INTEGER_DOUBLE_NEG",
    "double_not": "AIR_INTEGER_DOUBLE_NOT",
    "demorgan_and": "AIR_INTEGER_DEMORGAN_AND",
    "demorgan_or": "AIR_INTEGER_DEMORGAN_OR",
    "nested_zext": "AIR_INTEGER_REDUNDANT_ZEXT",
    "nested_sext": "AIR_INTEGER_REDUNDANT_SEXT",
    "nested_zext_sext": "AIR_INTEGER_TRUNCATING_ZEXT_SEXT",
    "nested_sext_zext": "AIR_INTEGER_TRUNCATING_SEXT_ZEXT",
    "boolean_ext": "AIR_INTEGER_BOOLEAN_EXT",
    # Structural comparison fold: two value ids and a predicate output.
    "icmp_extension_pair": "AIR_INTEGER_ICMP_EXTENSION_PAIR",
    # Comparison through an extension pair, carrying the narrow AIR type.
    "zext_pair_compare": "AIR_INTEGER_ZEXT_COMPARE_SOURCES",
    "sext_pair_compare": "AIR_INTEGER_SEXT_COMPARE_SOURCES",
    "masked_pair_compare": "AIR_INTEGER_MASKED_COMPARE_TYPE",
    "mixed_extension_pair_compare": "AIR_INTEGER_MIXED_EXTENSION_SOURCES",
    "shr_pair_compare": "AIR_INTEGER_SHR_COMPARE_TYPE",
    "sext_zext_chain_pair": "AIR_INTEGER_SEXT_ZEXT_CHAIN_SOURCES",
    "and_mask_compare": "AIR_INTEGER_MASK_COMPARE_OR",
    "or_mask_literal_compare": "AIR_INTEGER_MASK_COMPARE_AND",
    "shl_masked_compare": "AIR_INTEGER_SHL_AND_MASK_COMPARE",
    "shr_mask_compare": "AIR_INTEGER_SHR_MASK_NARROW",
    "shr_shl_pair": "AIR_INTEGER_SHR_SHL_ROUNDTRIP",
    "shl_shr_pair": "AIR_INTEGER_SHL_SHR_ROUNDTRIP",
    "shl_and_shr_chain": "AIR_INTEGER_MASK_SHIFT_CHAIN",
    "add_literal_compare": "AIR_INTEGER_ADD_COMPARE_COMMUTE",
    "sub_literal_compare": "AIR_INTEGER_SUB_COMPARE_COMMUTE",
    # Extension is a bitwise homomorphism; one section per op/ext kind.
    "zext_and_pair": "AIR_INTEGER_ZEXT_AND_PAIR",
    "zext_or_pair": "AIR_INTEGER_ZEXT_OR_PAIR",
    "zext_xor_pair": "AIR_INTEGER_ZEXT_XOR_PAIR",
    "sext_and_pair": "AIR_INTEGER_SEXT_AND_PAIR",
    "sext_or_pair": "AIR_INTEGER_SEXT_OR_PAIR",
    "sext_xor_pair": "AIR_INTEGER_SEXT_XOR_PAIR",
    "nested_shl": "AIR_INTEGER_COMBINE_SHL",
    "nested_shr": "AIR_INTEGER_COMBINE_SHR",
    "nested_sar": "AIR_INTEGER_COMBINE_SAR",
    "udiv_pow2": "AIR_INTEGER_UDIV_POW2",
    "umod_pow2": "AIR_INTEGER_UMOD_POW2",
    "self_compare": "AIR_INTEGER_SELF_COMPARE",
    # Sealed arithmetic reassociation/cancellation/factoring family.
    "add_self": "AIR_INTEGER_ARITH_FOLD",
    "sub_self_add": "AIR_INTEGER_ARITH_FOLD",
    "sub_self_sub": "AIR_INTEGER_ARITH_FOLD",
    "sub_sums_common": "AIR_INTEGER_ARITH_FOLD",
    "sub_diffs_common": "AIR_INTEGER_ARITH_FOLD",
    "add_neg": "AIR_INTEGER_ARITH_FOLD",
    "sub_double_neg": "AIR_INTEGER_ARITH_FOLD",
    "sub_neg": "AIR_INTEGER_ARITH_FOLD",
    "factored_mul_add": "AIR_INTEGER_ARITH_FOLD",
    "factored_mul_sub": "AIR_INTEGER_ARITH_FOLD",
    "mul_plus_self": "AIR_INTEGER_ARITH_FOLD",
    "mul_minus_self": "AIR_INTEGER_ARITH_FOLD",
    "mul_double_neg": "AIR_INTEGER_ARITH_FOLD",
    "shl_sub_factor": "AIR_INTEGER_ARITH_FOLD",
    "shl_add_factor": "AIR_INTEGER_ARITH_FOLD",
    # Min/max pair algebra (select-complement form) and abs/sign-bit zero.
    "minmax_pair_add": "AIR_INTEGER_MINMAX_PAIR_ADD",
    "minmax_pair_and": "AIR_INTEGER_MINMAX_PAIR_AND",
    "minmax_pair_or": "AIR_INTEGER_MINMAX_PAIR_OR",
    "minmax_pair_xor": "AIR_INTEGER_MINMAX_PAIR_XOR",
    "minmax_pair_mul": "AIR_INTEGER_MINMAX_PAIR_MUL",
    "minmax_pair_eq": "AIR_INTEGER_MINMAX_PAIR_EQ",
    "minmax_pair_ne": "AIR_INTEGER_MINMAX_PAIR_NE",
    "select_neg_zero": "AIR_INTEGER_SELECT_NEG_ZERO",
    # Truth-only and select/compare canonicalization.
    "negate_literal_compare": "AIR_INTEGER_NEGATE_LITERAL_COMPARE",
    "not_zero_compare": "AIR_INTEGER_NOT_ZERO_COMPARE",
    "boolean_one_equality": "AIR_INTEGER_BOOLEAN_ONE_EQUALITY",
    "select_zero_one": "AIR_INTEGER_SELECT_ZERO_ONE",
    "select_one_zero": "AIR_INTEGER_SELECT_ONE_ZERO",
    "boolean_xor_one": "AIR_INTEGER_BOOLEAN_XOR_ONE",
    "mask_one_nonzero_compare": "AIR_INTEGER_MASK_ONE_NONZERO_COMPARE",
    # Nested min/max absorption and clamp dominance, ordered pair compares,
    # and the sign-cancelling select pair.
    "minmax_absorb": "AIR_INTEGER_MINMAX_ABSORB",
    "minmax_bound_pair": "AIR_INTEGER_MINMAX_BOUND_DOMINANCE",
    "minmax_order_pair": "AIR_INTEGER_MINMAX_ORDER_COMPARE",
    "minmax_neg_pair": "AIR_INTEGER_MINMAX_NEG_SUM",
    # Logical inversion of a truth-valued word; the two proof fragments are
    # shared by the AND/OR/XOR consumers.
    "logical_inverse_and": "AIR_INTEGER_LOGICAL_INVERSE_PAIR",
    "logical_inverse_or": "AIR_INTEGER_LOGICAL_INVERSE_PAIR",
    "logical_inverse_xor": "AIR_INTEGER_LOGICAL_INVERSE_PAIR",
    # General 0/1 value class: the shared known-bits classifier plus its two
    # comparison consumers and the multiply-to-AND consumer.
    "zero_one_compare_equal": "AIR_INTEGER_ZERO_ONE_IS_ONE",
    "zero_one_compare_not": "AIR_INTEGER_ZERO_ONE_IS_NOT_ONE",
    "zero_one_multiply": "AIR_INTEGER_ZERO_ONE_VALUED",
    "select_zero_one_value": "AIR_INTEGER_SELECT_ZERO_ONE_CLASS",
    "zero_one_add_one_keep": "AIR_INTEGER_ADD_ONE_COMPARE_KEEP",
    "zero_one_add_one_negate": "AIR_INTEGER_ADD_ONE_COMPARE_NEGATE",
    "zero_one_or_sum": "AIR_INTEGER_ZERO_ONE_VALUED",
    "zero_one_xor_one": "AIR_INTEGER_BOOLEAN_XOR_ONE",
    "zero_one_one_minus": "AIR_INTEGER_ONE_MINUS_ZERO_ONE",
    "zero_one_or_one": "AIR_INTEGER_ZERO_ONE_OR_ONE",
}
CFG_SITES = {
    "jump": Site("rewrite_cfg.h", ("air_rewrite_forward_empty_target",
                                   "air_rewrite_commit_direct_jump"),
                 ("include/air/block_ir.h",)),
    "taken": Site("rewrite_cfg_optin.h", ("air_rewrite_natural_taken",),
                  ("include/air/cfg_explicit_rewrite.h",)),
    "repeated_test": Site("rewrite_cfg_optin.h", ("air_rewrite_repeated_test_join",),
                          ("include/air/cfg_repeated_test.h",)),
    "bridge_branch": Site("rewrite_cfg_optin.h", ("air_rewrite_bridge_branch",),
                          ("include/air/cfg_bridge_branch.h",)),
    "phi_slot_read": Site("rewrite_cfg_optin.h", ("air_match_phi_operands",),
                          ("include/air/cfg_phi_operands.h",)),
    "phi_literal_branch": Site("rewrite_cfg_optin.h", ("air_rewrite_phi_literal_branch",),
                               ("include/air/cfg_phi_branch.h",)),
    # Defined by the CFG lane: exact named PHI edges and loop-test folding.
    "phi_named_pair": Site("rewrite_cfg_optin.h", ("air_match_named_phi_pair",),
                           ("include/air/cfg_phi_operands.h",)),
    "phi_named_triple": Site("rewrite_cfg_optin.h", ("air_match_named_phi_triple",),
                             ("include/air/cfg_phi_operands.h",)),
    "loop_test": Site("rewrite_cfg_optin.h", ("air_rewrite_loop_test",),
                      ("include/air/cfg_loop_test.h",)),
    "byte_loop": Site("rewrite_cir_copy.h", ("cir_rewrite_private_byte_copy",),
                      ("c23/frontend/cir_private_copy.inc",)),
    "restrict_byte_loop": Site("rewrite_cir_copy.h", ("cir_rewrite_restrict_byte_copy",),
                               ("c23/frontend/cir_private_copy.inc",)),
    "byte_fill_loop": Site("rewrite_cir_copy.h", ("cir_rewrite_fixed_byte_fill",),
                           ("c23/frontend/cir_byte_fill.inc",)),
    "terminal_branch": Site("rewrite_cir_return.h", ("cir_rewrite_terminal_truth",),
                            ("c23/frontend/emit_cir_terminal_return.inc",)),
    "popcount_loop": Site("rewrite_cir_popcount.h", ("cir_rewrite_popcount_loop",),
                          ("c23/frontend/cir_popcount_loop.inc",)),
    # Defined by the CFG lane: edge split and PHI edge merge adapters.
    "split_edge": Site("rewrite_cfg_optin.h", ("air_rewrite_edge_split",),
                       ("include/air/cfg_edge_split.h",)),
    "phi_edge_merge": Site("rewrite_cfg_optin.h", ("air_rewrite_phi_merge",),
                           ("include/air/cfg_phi_merge.h",)),
    "memory_loop": Site("rewrite_cfg_optin.h", ("air_rewrite_memory_idiom",),
                        ("include/air/cfg_loop_idiom.h",)),
}


TARGET_CONSUMERS = ("include/air/x64_layout.h", "include/air/risc64_layout.h",
                    "include/air/s390x_layout.h", "src/e2k.c")


def arm_sites(arm: Arm, rule_name: str) -> tuple[Site, ...]:
    """The generated artifacts and consumers one arm contributes to."""
    name = arm.pattern.name
    if name in TARGET_RECIPES:
        return (Site("rewrite_target.h",
                     (f"air_{TARGET_RECIPES[name].target}_target_{rule_name}",),
                     TARGET_CONSUMERS),)
    if name in FIXED_EXPR:
        guard = arm.proofs[0].name if arm.proofs else ""
        if guard not in FIXED_GUARDS:
            raise RuleError(f"line {arm.pattern.line}: {name} needs a fixed width/literal proof")
        section = FIXED_GUARDS[guard][1]
        return (Site("rewrite_expr.inc", (section, f"case AIR_{FIXED_EXPR[name][0]}"),
                     EXPR_CONSUMERS),)
    if name in ("sub", "xor"):
        return (Site("rewrite_expr.inc", ("AIR_INTEGER_EQUAL_CASES", f"case AIR_{name.upper()}"),
                     EXPR_CONSUMERS),)
    if name in EXPR_SECTIONS:
        return (Site("rewrite_expr.inc", (EXPR_SECTIONS[name],), EXPR_CONSUMERS),)
    if name in CFG_SITES:
        return (CFG_SITES[name],)
    return ()


def unused_proof_outputs(rule: Rule) -> list[str]:
    """Proof results bound by an arm but never consumed later in that arm."""
    unused = []
    for index, arm in enumerate(rule.arms, 1):
        bound = [a.name for a in arm.pattern.args]
        used = set()
        outputs = []
        for proof in arm.proofs:
            for a in proof.inputs:
                if a.name in bound:
                    used.add(a.name)
            output_names = [a.name for a in proof.outputs]
            bound += output_names
            outputs += output_names
        for a in arm.replacement.args:
            if a.name in bound:
                used.add(a.name)
        unused += [name if len(rule.arms) == 1 else f"arm {index}:{name}"
                   for name in outputs if name not in used]
    return unused


def coverage_item(rule: Rule, status: str = "live") -> dict:
    arms = rule.arms
    sites = [site for arm in arms for site in arm_sites(arm, rule.name)]
    # A constructor from another lane may be valid before this inventory
    # knows it. Report it as unclassified instead of pretending the rule is
    # dead; only a live rule with no symbols and no unclassified arm is dead.
    unclassified = [arm.pattern.name for arm in arms
                    if not arm_sites(arm, rule.name)] if status == "live" else []
    # No inventory entry means no generated symbol: the adapter is pending,
    # so do not present the rule as live in coverage.
    if status == "live" and not sites:
        status = "pending"
    proofs = []
    for arm in arms:
        for proof in describe_arm(arm)["require"]:
            entry = {"proof": proof["proof"],
                     "inputs": [f"{a['name']}:{a['type']}" for a in proof["inputs"]],
                     "outputs": [f"{a['name']}:{a['type']}" for a in proof["outputs"]]}
            if entry not in proofs:
                proofs.append(entry)
    return {
        "rule": rule.name,
        "line": rule.line,
        "category": rule.category,
        "constructors": {"match": [arm.pattern.name for arm in arms],
                         "rewrite": [arm.replacement.name for arm in arms]},
        "proofs": proofs,
        "outputs": sorted({site.output for site in sites}),
        "symbols": sorted({symbol for site in sites for symbol in site.symbols}),
        "passes": sorted({PASSES[site.output] for site in sites if site.output in PASSES}),
        "consumers": sorted({consumer for site in sites for consumer in site.consumers}),
        "unused_outputs": unused_proof_outputs(rule),
        "unclassified": unclassified,
        "status": status,
    }


def coverage_summary(items: list[dict], proofs, constructors) -> dict:
    live_without_symbols = [item["rule"] for item in items
                            if item["status"] == "live" and not item["symbols"]]
    if live_without_symbols:
        raise RuleError("live rule(s) emit no C symbol: " + ", ".join(live_without_symbols))
    used_proofs = {entry["proof"] for item in items for entry in item["proofs"]}
    used_constructors = {name for item in items for name in item["constructors"]["match"]}
    return {
        "schema": 1,
        "rules": items,
        "unused_proofs": sorted(set(proofs) - used_proofs),
        "unused_constructors": sorted(set(constructors) - used_constructors),
        "dead_rules": [item["rule"] for item in items
                       if item["status"] == "live" and not item["symbols"]
                       and not item["unclassified"]],
        "unclassified_rules": [item["rule"] for item in items if item["unclassified"]],
    }


def coverage_catalog(rules: list[Rule]) -> dict:
    return coverage_summary([coverage_item(rule) for rule in rules],
                            PROOFS, EXPR_MATCH_CONSTRUCTORS + CFG_MATCH_CONSTRUCTORS)


def memory_coverage(rules: list[Rule]) -> dict:
    items = [coverage_item(rule, "inspection-only") for rule in rules]
    return coverage_summary(items, MEMORY_PROOFS,
                            ("same_block_stores", "same_block_loads"))


def register_coverage(packets: list[dict]) -> dict:
    items = []
    for packet in packets:
        quotient = packet["air_op"] in ("AIR_UDIV", "AIR_SDIV")
        items.append({
            "packet": packet["packet"],
            "line": packet["line"],
            "category": "reg",
            "constructors": {"match": [packet["match"]["constructor"]], "rewrite": []},
            "proofs": [{"proof": r["predicate"],
                        "inputs": [arg.get("operand", arg.get("physical_register"))
                                   for arg in r["arguments"]],
                        "outputs": []} for r in packet["require"]],
            "outputs": ["rewrite_x64_div_roles.h"] if quotient else [],
            "symbols": ["AIR_X64_WORD_DIV_LOW_GPR", "AIR_X64_WORD_DIV_HIGH_GPR",
                        "AIR_X64_WORD_DIV_QUOTIENT_GPR"] if quotient else [],
            "consumers": ["include/air/x64_layout.h"] if quotient else [],
            "unused_outputs": [],
            "status": "instruction-expansion" if quotient else "inspection-only",
        })
    return {"schema": 1, "register_packets": items,
            "unused_proofs": [], "unused_constructors": [],
            "dead_packets": [item["packet"] for item in items if not item["symbols"]]}


def explain_rule(rule: Rule) -> str:
    """Human-readable arm order, proof chain and generated C symbols."""
    lines = [f"rule {rule.name} [{rule.category}] line {rule.line}"]
    for index, arm in enumerate(rule.arms, 1):
        described = describe_arm(arm)
        lines.append(f"  arm {index}: match {arm.pattern.spelling()}")
        for step, proof in enumerate(described["require"], 1):
            inputs = ", ".join(
                f"{a['name']}:{a['type']} <- " +
                ("match" if a["from_proof"] is None else f"proof {a['from_proof']}")
                for a in proof["inputs"])
            outputs = ", ".join(f"{a['name']}:{a['type']}" for a in proof["outputs"]) or "-"
            lines.append(f"    proof {step}: {proof['proof']}({inputs}) -> {outputs}")
        rewrite = described["rewrite"]
        inputs = ", ".join(
            f"{a['name']}:{a['type']} <- " +
            ("match" if a["from_proof"] is None else f"proof {a['from_proof']}")
            for a in rewrite["inputs"])
        lines.append(f"    rewrite: {rewrite['constructor']}({inputs})")
        for site in arm_sites(arm, rule.name):
            lines.append(f"    emits: {site.output} {' '.join(site.symbols)}")
    consumers = sorted({consumer for arm in rule.arms
                        for site in arm_sites(arm, rule.name) for consumer in site.consumers})
    passes = sorted({PASSES[site.output] for arm in rule.arms
                     for site in arm_sites(arm, rule.name) if site.output in PASSES})
    if passes:
        lines.append("  pass: " + ", ".join(passes))
    if consumers:
        lines.append("  consumer: " + ", ".join(consumers))
    return "\n".join(lines) + "\n"


def explain_register_packet(packet: dict) -> str:
    lines = [f"packet {packet['packet']} [reg] line {packet['line']}",
             f"  target: {packet['target']} {packet['air_op']} ({packet['phase']})",
             f"  match: {packet['match']['constructor']}(" +
             ", ".join(f"{a['name']}:{a['type']} [{a['access']}]"
                       for a in packet["match"]["operands"]) + ")"]
    for index, rule in enumerate(packet["require"], 1):
        args = ", ".join(arg.get("operand", arg.get("physical_register"))
                         for arg in rule["arguments"])
        lines.append(f"  constraint {index}: {rule['predicate']}({args})")
    quotient = packet["air_op"] in ("AIR_UDIV", "AIR_SDIV")
    if quotient:
        lines.append("  emits: rewrite_x64_div_roles.h AIR_X64_WORD_DIV_LOW_GPR "
                     "AIR_X64_WORD_DIV_HIGH_GPR AIR_X64_WORD_DIV_QUOTIENT_GPR")
        lines.append("  pass: x64 native allocation")
        lines.append("  consumer: include/air/x64_layout.h")
    else:
        lines.append("  emits: (inspection only)")
    return "\n".join(lines) + "\n"


def bind_memory_pair(rule: Rule, operation: str, proof_names: tuple[str, ...], action: str
                     ) -> tuple[Captures, str, str, tuple[str, ...]]:
    """Bind a same-block memory pair and its ordered ownership/effect/final proofs."""
    p = rule.pattern
    require_form(p, f"same_block_{operation}s", 3)
    if len(proof_names) < 2 or tuple(proof.name for proof in rule.proofs) != proof_names:
        expected = " then ".join(proof_names)
        fail(p.line, f"expected {expected}, with no other proofs")
    captures = Captures()
    kind = f"air_{operation}"
    block, earlier, later = (captures.bind(arg, k, p.line) for arg, k in
                             zip(p.args, ("block", kind, kind)))
    own = rule.proofs[0]
    ownership, (slot,) = own.bind(captures)
    if ownership != (block, earlier, later):
        fail(own.line, f"ownership must cover both matched {operation}s in order and in their matched block")
    certificates = []
    for checked in rule.proofs[1:]:
        required, (certificate,) = checked.bind(captures)
        if required != (slot, earlier, later):
            fail(checked.line, f"{action} must prove the same ordered {operation} pair in its checked frame slot")
        certificates.append(certificate)
    return captures, earlier, later, tuple(certificates)


def memory_store_draft(rule: Rule) -> dict:
    captures, earlier, _, (dead,) = bind_memory_pair(
        rule, "store", ("private_frame_slot8", "full_unobserved_overwrite"), "overwrite")
    r = rule.replacement
    require_form(r, "nop_earlier_store", 2)
    edit = tuple(captures.ref(arg, k, r.line)
                 for arg, k in zip(r.args, ("air_store", "checked_dead_store")))
    if edit != (earlier, dead):
        fail(r.line, "edit must consume the dead-store proof for the matched earlier store")
    item = describe_rule(rule)
    item["runtime_consumer"] = False
    item["required_runtime_facts"] = {
        "private_frame_slot8": {
            "access_bytes": 8, "alignment_bytes": 8,
            "ownership": "same direct frame allocation; signed offset in [-frame_size,-8]",
            "address": "AIR_FRAME_ADDR with zero mode; every potential frame escape fails closed",
            "stores": "two distinct plain I64/U64 AIR_STORE records, mode exactly 8",
            "range": "exactly equal full intervals; no partial overlap",
        },
        "full_unobserved_overwrite": [
            "strict execution order in one ordinary block with no alternate entry between stores",
            "no intervening read, possible alias, volatile/atomic, unknown memory, call, asm, or trap",
            "earlier store has no result use",
        ],
        "nop_earlier_store": [
            "reject stale or foreign certificates and recheck both obligations on the current function",
            "only change the earlier store opcode; keep both address and RHS producer records",
        ],
    }
    return item


def memory_load_draft(rule: Rule) -> dict:
    proof_names = tuple(proof.name for proof in rule.proofs)
    ordered = ("private_frame_zext32_loads", "observable_effect_ordered", "same_block_reload_available")
    legacy = ("private_frame_zext32_loads", "same_block_reload_available")
    selected = ordered if proof_names == ordered else legacy
    captures, earlier, later, certs = bind_memory_pair(rule, "load", selected, "reload")
    reuse = certs[-1]
    r = rule.replacement
    require_form(r, "copy_later_load", 3)
    edit = tuple(captures.ref(arg, k, r.line)
                 for arg, k in zip(r.args, ("air_load", "air_load", "checked_load_reuse")))
    if edit != (later, earlier, reuse):
        fail(r.line, "edit must copy the matched earlier load to the later load using its availability proof")
    item = describe_rule(rule)
    item["runtime_consumer"] = False
    facts = {
        "private_frame_zext32_loads": {
            "access_bytes": 4, "alignment_bytes": 4,
            "ownership": "same direct, nonescaping frame allocation; signed offset in [-frame_size,-4]",
            "address": "AIR_FRAME_ADDR with zero mode",
            "loads": "two distinct ordinary AIR_LOAD records, mode exactly 4, both AIR_U64",
            "range": "exactly equal full intervals; zero-extend loaded 32 bits to U64",
        },
        "same_block_reload_available": {
            "max_distance_records": 16,
            "requires": [
                "same ordinary block in an acyclic function under existing target frame-reload admission",
                "earlier load already executed and still the exact bounded cache hit, not a stored-value entry",
                "no intervening potential alias, trap, ordered or opaque effect",
                "only pure nontrapping definitions and at most one proved-disjoint in-bounds plain frame store",
            ],
        },
        "copy_later_load": [
            "reject stale or foreign certificates and recheck both obligations on the current function",
            "change only later load into AIR_COPY of earlier value; preserve its result type and provenance",
            "do not remove or move the earlier load or address producers; refresh use/liveness metadata",
        ],
    }
    if selected == ordered:
        facts["observable_effect_ordered"] = [
            "intervening volatile accesses may survive only when non-overlapping with a proven private non-escaping frame slot",
            "calls, inline asm, fences, unknown memory modes, and overlapping accesses always invalidate",
        ]
    item["required_runtime_facts"] = facts
    return item


def memory_forward_draft(rule: Rule) -> dict:
    """Bind one same-block store/load pair and its ordered ownership/forward proofs."""
    p = rule.pattern
    require_form(p, "same_block_store_load", 3)
    expected = ("private_frame_exact_store_load", "same_block_forward_available")
    if tuple(proof.name for proof in rule.proofs) != expected:
        fail(p.line, f"expected {' then '.join(expected)}, with no other proofs")
    captures = Captures()
    block, earlier, later = (captures.bind(arg, k, p.line) for arg, k in
                             zip(p.args, ("block", "air_store", "air_load")))
    own = rule.proofs[0]
    inputs, (slot,) = own.bind(captures)
    if inputs != (block, earlier, later):
        fail(own.line, "ownership must cover both matched accesses in order and in their matched block")
    checked = rule.proofs[1]
    inputs, (forward,) = checked.bind(captures)
    if inputs != (slot, earlier, later):
        fail(checked.line, "forwarding must prove the same ordered store/load pair in its checked frame slot")
    r = rule.replacement
    require_form(r, "forward_later_load", 3)
    edit = tuple(captures.ref(arg, k, r.line) for arg, k in
                 zip(r.args, ("air_load", "air_store", "checked_store_forward")))
    if edit != (later, earlier, forward):
        fail(r.line, "edit must forward the matched store value to the later load using its checked proof")
    item = describe_rule(rule)
    item["runtime_consumer"] = False
    item["required_runtime_facts"] = {
        "private_frame_exact_store_load": {
            "ownership": "same direct frame allocation; signed offset in [-frame_size,-width]",
            "address": "AIR_FRAME_ADDR with zero mode; every potential frame escape fails closed",
            "access": "one plain AIR_STORE and one plain AIR_LOAD, equal exact mode 1/2/4/8, "
                      "matching AIR type whose width is mode*8",
            "range": "exactly equal full intervals; no partial overlap",
        },
        "same_block_forward_available": [
            "strict execution order in one ordinary block with no alternate entry between them",
            "no intervening observation, possible alias, volatile/atomic, unknown memory, call, asm, fence or trap",
            "the stored value producer stays; only the load becomes a copy of it",
        ],
        "forward_later_load": [
            "reject stale or foreign certificates and recheck both obligations on the current function",
            "change only the later load into AIR_COPY of the stored value; keep address producers",
        ],
    }
    return item


MEMORY_DRAFT_LOWERERS = {
    "same_block_stores": memory_store_draft,
    "same_block_loads": memory_load_draft,
    "same_block_store_load": memory_forward_draft,
}


def memory_catalog(rows: list[tuple[int, str]]) -> list[dict]:
    version_line, version = rows[0]
    if version != "memory_rules 1":
        fail(version_line, "expected memory_rules 1")
    if len(rows) == 1:
        fail(version_line, "expected at least one memory rule")
    seen = set()
    catalog = []
    for rule in parse(rows[1:], memory_draft=True):
        p = rule.pattern
        if rule.alternatives:
            fail(rule.alternatives[0].pattern.line,
                 "memory rules do not support alternatives; one rule describes one sealed memory recipe")
        lower = MEMORY_DRAFT_LOWERERS.get(p.name)
        if lower is None:
            fail(p.line, "expected sealed same_block_stores or same_block_loads with 3 argument(s)"
                 + suggest(p.name, MEMORY_DRAFT_LOWERERS))
        if p.name in seen:
            fail(p.line, f"duplicate sealed memory recipe: {p.name}")
        seen.add(p.name)
        catalog.append(lower(rule))
    return catalog


def compile_x64_div_roles(paths: list[Path]) -> str:
    """Lower only the two incumbent native quotient register contracts."""
    expected = {"x64_udiv64": "AIR_UDIV", "x64_sdiv64_quotient": "AIR_SDIV"}
    roles = {}
    for path in paths:
        rows = source_rows(path.read_text(encoding="utf-8"))
        if not rows:
            raise RuleError(f"{path}: expected register_rules 1")
        for packet in register_catalog(rows):
            name = packet["match"]["constructor"]
            if name not in expected:
                continue
            if name in roles:
                raise RuleError(f"duplicate lowered x64 quotient packet: {name}")
            access = (("dividend", "read"), ("divisor", "read"),
                      ("quotient", "write"), ("high", "scratch"))
            operands = packet["match"]["operands"]
            if (packet["target"], packet["air_op"], packet["phase"]) != (
                    "x64", expected[name], "native_allocation") or tuple(
                    (op["role"], op["access"]) for op in operands) != access or any(
                    op["type"] != "gpr64" for op in operands):
                raise RuleError(f"{name}: incompatible native quotient operand contract")
            bound_roles = {op["name"]: op["role"] for op in operands}
            facts = {rule["predicate"]: tuple(
                bound_roles[arg["operand"]] if "operand" in arg else arg["physical_register"]
                for arg in rule["arguments"]) for rule in packet["require"]}
            if facts.keys() != {"fixed", "tied", "early_clobber", "excludes"}:
                raise RuleError(f"{name}: incompatible native quotient constraint set")
            low_role, low = facts["fixed"]
            high_role, high = facts["early_clobber"]
            quotient, tied_input = facts["tied"]
            if (low_role, high_role, quotient, tied_input) != (
                    "dividend", "high", "quotient", "dividend") or facts["excludes"] != ("divisor", low, high):
                raise RuleError(f"{name}: quotient tie and divisor exclusion must match the staging roles")
            # This bridge describes fixed architectural operands, not a way
            # to select a different register for DIV or IDIV to read/write.
            if (low, high) != ("rax", "rdx"):
                raise RuleError(f"{name}: x64 word divide requires the RAX/RDX pair")
            gpr = {"rax": 0, "rdx": 2}
            roles[name] = (gpr[low], gpr[high], gpr[low])
    if roles.keys() != expected.keys():
        raise RuleError("x64 quotient lowering requires both UDIV and SDIV packets")
    low, high, result = roles["x64_udiv64"]
    if (low, high, result) != roles["x64_sdiv64_quotient"]:
        raise RuleError("signed and unsigned quotient packets must agree on physical roles")
    return f"""/* Generated by gen_optimizer_rules.py from the sealed x64 quotient packets. */
#ifndef AIR_REWRITE_X64_DIV_ROLES_H
#define AIR_REWRITE_X64_DIV_ROLES_H

/* The divisor excludes both staging registers; the quotient ties to low. */
enum {{
  AIR_X64_WORD_DIV_LOW_GPR = {low},
  AIR_X64_WORD_DIV_HIGH_GPR = {high},
  AIR_X64_WORD_DIV_QUOTIENT_GPR = {result}
}};

/* Allocator and scheduler consumers take the fixed/excluded set from the
 * packet instead of restating the RAX/RDX pair. */
#define AIR_X64_WORD_DIV_FIXED_MASK \\
  ((1u << AIR_X64_WORD_DIV_LOW_GPR) | (1u << AIR_X64_WORD_DIV_HIGH_GPR))
#define AIR_X64_WORD_DIV_DIVISOR_EXCLUDED_MASK AIR_X64_WORD_DIV_FIXED_MASK

#endif
"""


def compile_frame_reload_availability(path: Path) -> str:
    """Lower only the incumbent exact cached LOAD match, not its host policy."""
    rows = source_rows(path.read_text(encoding="utf-8"))
    if not rows:
        raise RuleError(f"{path}: expected memory_rules 1")
    catalog = memory_catalog(rows)
    matches = [r for r in catalog if r["match"]["constructor"] == "same_block_loads"]
    forwards = [r for r in catalog if r["match"]["constructor"] == "same_block_store_load"]
    if len(matches) != 1:
        raise RuleError("frame reload lowering requires the sealed load-to-load recipe")
    if len(forwards) > 1:
        raise RuleError("frame reload lowering accepts at most one store-to-load recipe")
    recipe = matches[0]
    facts = recipe["required_runtime_facts"]
    distance = facts["same_block_reload_available"]["max_distance_records"]
    if distance != 16 or recipe["rewrite"]["constructor"] != "copy_later_load":
        raise RuleError("frame reload lowering must keep the incumbent cached LOAD match")
    ownership = facts["private_frame_zext32_loads"]
    access = ownership["access_bytes"]
    align = ownership["alignment_bytes"]
    forward = ""
    if forwards:
        if forwards[0]["rewrite"]["constructor"] != "forward_later_load":
            raise RuleError("frame reload lowering must forward the stored value")
        forward = """/* private_frame_exact_store_load / same_block_forward_available: the
 * later load reads exactly the width and type an earlier store wrote to the
 * same aligned private frame slot, and no intervening write, volatile or
 * opaque operation may change or order against that slot. Reads do not
 * change it. The frame may not escape. */
static inline int air_rule_frame_private_store_load(
    const AirFunction *f, unsigned earlier, unsigned later, int64_t *offset) {
  if (!f || !offset || earlier >= later || later >= f->nv) return 0;
  const AirValue *store = &f->v[earlier], *load = &f->v[later];
  if (store->op != AIR_STORE || load->op != AIR_LOAD) return 0;
  unsigned width = (unsigned)store->aux & 15u;
  /* The load's signed flag is bit-identical at full width; volatile and
   * extension flags are not. */
  if ((width != 1 && width != 2 && width != 4 && width != 8) ||
      (store->aux & ~15) || (load->aux & ~(15 | 16)) ||
      ((unsigned)load->aux & 15u) != width) return 0;
  const AirValue *stored = &f->v[store->b];
  if (load->type != stored->type || air_int_width(load->type) != width * 8)
    return 0;
  const AirValue *left = &f->v[store->a], *right = &f->v[load->a];
  if (left->op != AIR_FRAME_ADDR || right->op != AIR_FRAME_ADDR ||
      left->imm != right->imm || left->aux || right->aux) return 0;
  int64_t off = (int64_t)left->imm;
  if (off > -(int64_t)width || off < -(int64_t)f->frame_size ||
      (off & (int64_t)(width - 1))) return 0;
  for (unsigned i = earlier + 1; i < later; i++) {
    const AirValue *v = &f->v[i];
    int arity = air_arity(v->op);
    if (arity >= 1 && f->v[v->a].op == AIR_FRAME_ADDR &&
        v->op != AIR_LOAD && v->op != AIR_STORE)
      return 0;
    if (arity >= 2 && f->v[v->b].op == AIR_FRAME_ADDR) return 0;
    if (arity == 3 && f->v[v->c].op == AIR_FRAME_ADDR) return 0;
    if (v->op == AIR_CALL) {
      const AirCall *call = &f->calls[v->aux];
      if ((!call->is_short && f->v[v->a].op == AIR_FRAME_ADDR) ||
          (call->has_vargc_val && f->v[call->vargc_val].op == AIR_FRAME_ADDR))
        return 0;
      for (unsigned j = 0; j < call->nargs; j++)
        if (f->v[f->call_args[call->arg_start + j].val].op == AIR_FRAME_ADDR)
          return 0;
    }
  }
  for (unsigned j = earlier + 1; j < later; j++) {
    const AirValue *v = &f->v[j];
    if (v->op == AIR_VSET) continue;
    if (v->op == AIR_STORE || v->op == AIR_ATOMIC_RMW) {
      const AirValue *base = v->op == AIR_STORE ? &f->v[v->a] : 0;
      unsigned access = (unsigned)v->aux & 15u;
      if (!base || base->op != AIR_FRAME_ADDR ||
          (access != 1 && access != 2 && access != 4 && access != 8) ||
          air_mem_is_volatile(v) || air_mem_has_unknown_mode(v))
        return 0;
      int64_t voff = (int64_t)base->imm;
      if (!(voff + (int64_t)access <= off || off + (int64_t)width <= voff))
        return 0;
      continue;
    }
    if (v->op == AIR_LOAD) {
      if (air_mem_is_volatile(v) || air_mem_has_unknown_mode(v)) return 0;
      continue;
    }
    if (!air_edge_pure(v->op)) return 0;
  }
  *offset = off;
  return 1;
}

"""
    return f"""/* Generated by gen_optimizer_rules.py from the sealed frame reload recipe. */
#ifndef AIR_REWRITE_FRAME_RELOAD_H
#define AIR_REWRITE_FRAME_RELOAD_H

/* The host already matched offset, width and type on a real cached LOAD
 * in this block and maintained effect/alias validity. Store-forwarding
 * wildcard entries are separate; this proves no frame ownership. A
 * 4-byte pair must also be the draft's zero-extending U32-to-U64 loads;
 * every other exact width keeps the incumbent policy. */
static inline int air_rule_frame_cached_load_available(
    unsigned prior_mode, unsigned mode, unsigned width,
    int prior_zero_extended, int zero_extended, unsigned distance) {{
  return prior_mode == mode && distance <= {distance}u &&
         (width != 4u || (prior_zero_extended && zero_extended));
}}

/* private_frame_zext32_loads: the ordered pair are two ordinary
 * {access}-byte AIR_U64 loads of the same fully contained, {align}-byte
 * aligned private frame interval, zero-extended from {access * 8} bits. The
 * frame may not escape: a derived address, a call argument, a stored or a
 * returned frame address fails closed. */
static inline int air_rule_frame_private_load_pair(
    const AirFunction *f, unsigned earlier, unsigned later, int64_t *offset) {{
  if (!f || !offset || earlier >= later || later >= f->nv)
    return 0;
  const AirValue *first = &f->v[earlier], *second = &f->v[later];
  if (first->op != AIR_LOAD || second->op != AIR_LOAD ||
      first->type != AIR_U64 || second->type != AIR_U64 ||
      first->aux != {access}u || second->aux != {access}u)
    return 0;
  const AirValue *left = &f->v[first->a], *right = &f->v[second->a];
  if (left->op != AIR_FRAME_ADDR || right->op != AIR_FRAME_ADDR ||
      left->imm != right->imm || left->aux || right->aux)
    return 0;
  int64_t off = (int64_t)left->imm;
  if (off > -{access} || off < -(int64_t)f->frame_size ||
      (off & {align - 1}))
    return 0;
  for (unsigned i = 0; i < f->nv; i++) {{
    const AirValue *v = &f->v[i];
    int arity = air_arity(v->op);
    if (arity >= 1 && f->v[v->a].op == AIR_FRAME_ADDR &&
        v->op != AIR_LOAD && v->op != AIR_STORE)
      return 0;
    if (arity >= 2 && f->v[v->b].op == AIR_FRAME_ADDR) return 0;
    if (arity == 3 && f->v[v->c].op == AIR_FRAME_ADDR) return 0;
    if (v->op == AIR_CALL) {{
      const AirCall *call = &f->calls[v->aux];
      if ((!call->is_short && f->v[v->a].op == AIR_FRAME_ADDR) ||
          (call->has_vargc_val && f->v[call->vargc_val].op == AIR_FRAME_ADDR))
        return 0;
      for (unsigned j = 0; j < call->nargs; j++)
        if (f->v[f->call_args[call->arg_start + j].val].op == AIR_FRAME_ADDR)
          return 0;
    }}
  }}
  for (unsigned k = 0; k < f->nb; k++)
    if (air_exit_has_value(f->block[k].exit) &&
        f->v[f->block[k].result].op == AIR_FRAME_ADDR)
      return 0;
  *offset = off;
  return 1;
}}

{forward}/* Effect-ordering predicate for private non-escaping frame reload entries.
 * An unrelated volatile access cannot alias a proven private frame slot, so
 * its cache entry survives. Calls, inline asm, fences, unknown memory modes,
 * and overlapping stores or volatile accesses still invalidate. */
static inline int air_rule_frame_effect_preserves_entry(
    int entry_is_private_frame, int access_is_frame_range,
    int access_overlaps_entry, int access_is_store,
    int access_is_volatile, int access_has_unknown_mode,
    int is_call_or_barrier) {{
  if (is_call_or_barrier || access_has_unknown_mode) return 0;
  if (!access_is_frame_range)
    return entry_is_private_frame && access_is_volatile ? 1 : 0;
  if (access_overlaps_entry && (access_is_store || access_is_volatile))
    return 0;
  return 1;
}}

#endif
"""


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("rules", type=Path)
    ap.add_argument("output_dir", type=Path, nargs="?")
    ap.add_argument("--x64-div-packets", type=Path, nargs=2, metavar=("UNSIGNED", "SIGNED"),
                    help="also build or check the sealed native x64 quotient role header")
    ap.add_argument("--frame-reload-draft", type=Path, metavar="RULES",
                    help="also build or check the incumbent cached LOAD availability header")
    mode = ap.add_mutually_exclusive_group()
    mode.add_argument("--check", action="store_true", help="compare outputs without writing")
    mode.add_argument("--inspect", metavar="RULE", nargs="?", const=True,
                      help="print validated DSL bindings as JSON (one rule or all), without writing")
    mode.add_argument("--validate", action="store_true",
                      help="check the complete source and recipe contracts without writing")
    mode.add_argument("--proofs", action="store_true",
                      help="print the sealed proof signatures as JSON, without writing")
    mode.add_argument("--coverage", action="store_true",
                      help="print the rule/constructor/proof coverage inventory as JSON, without writing")
    mode.add_argument("--explain", metavar="RULE",
                      help="print one rule's arm order, proof chain and generated C symbols")
    a = ap.parse_args()
    mode_name = ("--inspect" if a.inspect is not None else "--validate" if a.validate else
                 "--proofs" if a.proofs else "--coverage" if a.coverage else
                 "--explain" if a.explain is not None else None)
    if mode_name is None and a.output_dir is None:
        ap.error("output_dir is required when generating or checking C")
    if mode_name is not None and a.output_dir is not None:
        ap.error(f"omit output_dir with {mode_name}")
    if mode_name is not None and a.x64_div_packets:
        ap.error("--x64-div-packets is only for C generation or --check")
    if mode_name is not None and a.frame_reload_draft:
        ap.error("--frame-reload-draft is only for C generation or --check")
    try:
        # Validate the entire source before touching any existing outputs.
        rows = source_rows(a.rules.read_text(encoding="utf-8"))
        draft = rows[0][1].split()[0] if rows else None
        if draft in ("register_rules", "memory_rules"):
            registers = draft == "register_rules"
            label = "register packet" if registers else "memory rule"
            if not a.validate and a.inspect is None and not a.coverage and a.explain is None:
                fail(rows[0][0],
                     f"{label} drafts support only --validate and --inspect, --coverage and --explain")
            items = register_catalog(rows) if registers else memory_catalog(rows)
            if a.validate:
                return 0
            import json

            if a.coverage:
                if registers:
                    print(json.dumps(register_coverage(items), indent=2))
                else:
                    print(json.dumps(memory_coverage(parse(rows[1:], memory_draft=True)), indent=2))
                return 0
            if a.explain is not None:
                if registers:
                    selected = [item for item in items if item["packet"] == a.explain]
                    if not selected:
                        raise RuleError(f"unknown register packet: {a.explain}")
                    print(explain_register_packet(selected[0]), end="")
                else:
                    selected = [r for r in parse(rows[1:], memory_draft=True)
                                if r.name == a.explain]
                    if not selected:
                        raise RuleError(f"unknown memory rule: {a.explain}")
                    print(explain_rule(selected[0]), end="")
                return 0
            name_key = "packet" if registers else "rule"
            selected = [item for item in items if a.inspect is True or a.inspect == item[name_key]]
            if not selected:
                raise RuleError(f"unknown {label}: {a.inspect}")
            key = "register_packets" if registers else "memory_rules"
            print(json.dumps({"schema": 1, key: selected}, indent=2))
            return 0
        rules = parse(rows)
        files = compile_rules(rules)
        if a.x64_div_packets:
            files["rewrite_x64_div_roles.h"] = compile_x64_div_roles(a.x64_div_packets)
        if a.frame_reload_draft:
            files["rewrite_frame_reload.h"] = compile_frame_reload_availability(a.frame_reload_draft)
        if a.validate:
            return 0
        if a.coverage:
            import json

            print(json.dumps(coverage_catalog(rules), indent=2))
        elif a.explain is not None:
            selected = [r for r in rules if r.name == a.explain]
            if not selected:
                raise RuleError(f"unknown rule: {a.explain}")
            print(explain_rule(selected[0]), end="")
        elif a.proofs:
            import json

            catalog = {**PROOFS, **TARGET_PROOFS}
            print(json.dumps({"schema": 1, "proofs": [
                {"proof": name, "category": sig.category, "inputs": sig.inputs, "outputs": sig.outputs}
                for name, sig in sorted(catalog.items())
            ]}, indent=2))
        elif a.inspect is not None:
            import json

            selected = [r for r in rules if a.inspect is True or a.inspect == r.name]
            if not selected:
                raise RuleError(f"unknown rule: {a.inspect}")
            print(json.dumps({"schema": 1, "rules": [describe_rule(r) for r in selected]}, indent=2))
        elif a.check:
            stale = [name for name, text in files.items()
                     if not (a.output_dir / name).is_file()
                     or (a.output_dir / name).read_bytes() != text.encode("ascii")]
            if stale:
                raise RuleError("stale generated outputs: " + ", ".join(stale))
        else:
            a.output_dir.mkdir(parents=True, exist_ok=True)
            for name, text in files.items():
                path = a.output_dir / name
                content = text.encode("ascii")
                if not path.is_file() or path.read_bytes() != content:
                    path.write_bytes(content)
    except (OSError, UnicodeError, RuleError) as e:
        print(f"{a.rules}: {e}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
