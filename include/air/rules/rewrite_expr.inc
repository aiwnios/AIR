/* Canonical C optimizer rules. Inventory: docs/optimizer-rules.tsv. */
#if !defined(AIR_RULES_STATS) || !AIR_RULES_STATS
#define air_rule_hit(rule) ((void)0)
#endif
#if defined(AIR_INTEGER_EQUAL_CASES)
case AIR_AND: air_rule_hit(AIR_RULE_STAT_keep_same_and); return lhs_width == result_width ? AIR_EQUAL_LHS : AIR_EQUAL_NO_RULE;
case AIR_OR: air_rule_hit(AIR_RULE_STAT_keep_same_or); return lhs_width == result_width ? AIR_EQUAL_LHS : AIR_EQUAL_NO_RULE;
/* ISLE: typed zero after the shared same-value guard. */
case AIR_SUB: air_rule_hit(AIR_RULE_STAT_cancel_self_difference); return AIR_EQUAL_ZERO;
/* match.pd: typed zero after the shared same-value guard. */
case AIR_XOR: air_rule_hit(AIR_RULE_STAT_cancel_self_xor); return AIR_EQUAL_ZERO;
#endif
#if defined(AIR_INTEGER_ZERO_LHS_CASES)
case AIR_SHL: air_rule_hit(AIR_RULE_STAT_zero_left_shl_identity); return AIR_ZERO_LHS_ZERO;
case AIR_SHR: air_rule_hit(AIR_RULE_STAT_zero_left_shr_identity); return AIR_ZERO_LHS_ZERO;
case AIR_SAR: air_rule_hit(AIR_RULE_STAT_zero_left_sar_identity); return AIR_ZERO_LHS_ZERO;
case AIR_SUB: air_rule_hit(AIR_RULE_STAT_zero_left_sub_identity); return AIR_ZERO_LHS_NEG_RHS;
#endif
#if defined(AIR_INTEGER_RHS_ZERO_CASES)
case AIR_ADD: air_rule_hit(AIR_RULE_STAT_add_with_zero_rhs); return AIR_RHS_LHS;
case AIR_SUB: air_rule_hit(AIR_RULE_STAT_sub_with_zero_rhs); return AIR_RHS_LHS;
case AIR_OR: air_rule_hit(AIR_RULE_STAT_or_with_zero_rhs); return AIR_RHS_LHS;
case AIR_XOR: air_rule_hit(AIR_RULE_STAT_xor_with_zero_rhs); return AIR_RHS_LHS;
case AIR_SHL: air_rule_hit(AIR_RULE_STAT_shl_with_zero_rhs); return AIR_RHS_LHS;
case AIR_SHR: air_rule_hit(AIR_RULE_STAT_shr_with_zero_rhs); return AIR_RHS_LHS;
case AIR_SAR: air_rule_hit(AIR_RULE_STAT_sar_with_zero_rhs); return AIR_RHS_LHS;
case AIR_MUL: air_rule_hit(AIR_RULE_STAT_mul_with_zero_rhs); return AIR_RHS_ZERO;
case AIR_AND: air_rule_hit(AIR_RULE_STAT_and_with_zero_rhs); return AIR_RHS_ZERO;
case AIR_UMULHI: air_rule_hit(AIR_RULE_STAT_high_multiply_by_zero); return AIR_RHS_ZERO;
#endif
#if defined(AIR_INTEGER_RHS_ONE_CASES)
case AIR_MUL: air_rule_hit(AIR_RULE_STAT_multiply_by_one); return AIR_RHS_LHS;
case AIR_UDIV: air_rule_hit(AIR_RULE_STAT_divide_by_one); return AIR_RHS_LHS;
case AIR_SDIV: air_rule_hit(AIR_RULE_STAT_signed_divide_by_one); return AIR_RHS_LHS;
case AIR_UMOD: air_rule_hit(AIR_RULE_STAT_modulo_by_one); return AIR_RHS_ZERO;
case AIR_SMOD: air_rule_hit(AIR_RULE_STAT_signed_modulo_by_one); return AIR_RHS_ZERO;
case AIR_UMULHI: air_rule_hit(AIR_RULE_STAT_high_multiply_by_one); return AIR_RHS_ZERO;
#endif
#if defined(AIR_INTEGER_RHS_ALL_BITS_CASES)
case AIR_AND: air_rule_hit(AIR_RULE_STAT_and_with_all_bits_rhs); return AIR_RHS_LHS;
case AIR_OR: air_rule_hit(AIR_RULE_STAT_or_with_all_bits_rhs); return AIR_RHS_ALL_BITS;
case AIR_XOR: air_rule_hit(AIR_RULE_STAT_complement_with_all_bits_rhs); return AIR_RHS_NOT_LHS;
case AIR_MUL: air_rule_hit(AIR_RULE_STAT_negate_with_all_bits_rhs); return AIR_RHS_NEG_LHS;
#endif
#if defined(AIR_INTEGER_MUL_POW2)
  /* ISLE integer bitvectors: a result-width power of two greater than one.
   * The caller has proved a constant RHS and matching LHS/result widths.
   * Zero and one stay with the preceding identity cases. */
  if (rhs > 1 && (rhs & (rhs - 1)) == 0) {
    unsigned shift = (unsigned)__builtin_ctzll(rhs);
    if (shift < width) { air_rule_hit(AIR_RULE_STAT_scale_by_bit); return shift; }
  }
#endif
#if defined(AIR_INTEGER_ADD_CONST_REASSOC)
  /* ISLE fits_in_64 and imm64_add specialized to AIR integer widths.
   * The caller checked the nested pure adds, operand width and constants.
   * Use AIR's typed fold for admissible immediate encodings and wrapping. */
  air_rule_hit(AIR_RULE_STAT_fold_nested_offset);
  return ae_fold_bin_typed(AIR_ADD, ty, first, second, result);
#endif
#if defined(AIR_INTEGER_XOR_LITERAL_COMPARE)
  /* Shift the literal through a bitwise bijection, not an ordering
   * comparison. Admit only compact signed-12-bit result constants;
   * an arbitrary replacement must not introduce a literal load. */
  if (!width || (cc != AIR_CC_EQ && cc != AIR_CC_NE))
    return 0;
  uint64_t mask = width == 64 ? UINT64_MAX : (UINT64_C(1) << width) - 1;
  if (!(literal & mask) || !(key & mask)) return 0;
  uint64_t bits = (key ^ literal) & mask;
  if (bits > 2047 && bits < mask - 2047) return 0;
  *adjusted = bits;
  air_rule_hit(AIR_RULE_STAT_adjust_xor_literal_equality);
  return 1;
#endif
#if defined(AIR_INTEGER_MERGE_MASK_EQUALITIES)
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
  air_rule_hit(AIR_RULE_STAT_compatible_mask_equalities);
  return 1;
#endif
#if defined(AIR_INTEGER_OR_COVERED_MASK)
  /* Fields fixed by OR need not survive the preceding AND. Width is the
   * input word width; bits outside it are not observed. */
  if (!width) return 0;
  uint64_t all = width == 64 ? UINT64_MAX : (UINT64_C(1) << width) - 1;
  if (((keep | forced) & all) != all) return 0;
  air_rule_hit(AIR_RULE_STAT_absorb_covered_mask);
  return 1;
#endif
#if defined(AIR_INTEGER_COMMON_MASK_UNION)
  /* Keep the result in the common positive 12-bit immediate range.
   * The adapter requires the same already-evaluated source word. */
  if (!width || !lhs_mask || !rhs_mask || (lhs_mask | rhs_mask) > 2047)
    return 0;
  uint64_t all = width == 64 ? UINT64_MAX : (UINT64_C(1) << width) - 1;
  if ((lhs_mask | rhs_mask) & ~all) return 0;
  *combined = lhs_mask | rhs_mask;
  air_rule_hit(AIR_RULE_STAT_combine_common_word_masks);
  return 1;
#endif
#if defined(AIR_INTEGER_COMMON_MASK_XOR)
  /* With the same already-evaluated word, bits in both masks cancel.
   * Keep compact inputs and leave equal masks to existing identities. */
  if (!width || !lhs_mask || !rhs_mask || lhs_mask == rhs_mask ||
      (lhs_mask | rhs_mask) > 2047)
    return 0;
  uint64_t all = width == 64 ? UINT64_MAX : (UINT64_C(1) << width) - 1;
  if ((lhs_mask | rhs_mask) & ~all) return 0;
  *combined = lhs_mask ^ rhs_mask;
  air_rule_hit(AIR_RULE_STAT_xor_common_word_masks);
  return 1;
#endif
#if defined(AIR_INTEGER_SELECTED_POWER_SHIFTS)
  /* Both powers are exact nonzero values in the operand width. The
   * selected count is always smaller than the logical shift width. */
  if (!width || !yes || !no || (yes & (yes - 1)) || (no & (no - 1)))
    return 0;
  uint64_t all = width == 64 ? UINT64_MAX : (UINT64_C(1) << width) - 1;
  if ((yes | no) & ~all) return 0;
  *yes_count = (unsigned)__builtin_ctzll(yes);
  *no_count = (unsigned)__builtin_ctzll(no);
  if (*yes_count >= width || *no_count >= width) return 0;
  air_rule_hit(AIR_RULE_STAT_divide_by_selected_powers);
  return 1;
#endif
#if defined(AIR_INTEGER_ONE_HOT_COMPARE)
  /* EQ against the sole occupied bit means nonzero; NE means zero. */
  if (!width || (cc != AIR_CC_EQ && cc != AIR_CC_NE) ||
      !mask || (mask & (mask - 1)) || mask != literal)
    return 0;
  uint64_t all = width == 64 ? UINT64_MAX : (UINT64_C(1) << width) - 1;
  if (mask & ~all) return 0;
  *normalized = cc == AIR_CC_EQ ? AIR_CC_NE : AIR_CC_EQ;
  air_rule_hit(AIR_RULE_STAT_normalize_one_hot_equality);
  return 1;
#endif
#if defined(AIR_INTEGER_LOGICAL_SHIFT_MASK_COMPARE)
  /* Prove the operation on the actual word width, not on the host's
   * masked shift count. Keep the results in the x64 signed-byte range. */
  if (!width || (cc != AIR_CC_EQ && cc != AIR_CC_NE) ||
      !count || count >= width || !mask || (literal & ~mask))
    return 0;
  uint64_t all = width == 64 ? UINT64_MAX : (UINT64_C(1) << width) - 1;
  if (mask > (all >> count) || mask > (UINT64_C(127) >> count)) return 0;
  *shifted_mask = mask << count;
  *shifted_literal = literal << count;
  air_rule_hit(AIR_RULE_STAT_move_logical_shift_mask_compare);
  return 1;
#endif
#if defined(AIR_INTEGER_TRUTH_SHIFT_MASK)
  /* A branch observes only zero versus nonzero, so moving the logical
   * shift into the mask preserves its condition exactly when no selected
   * bit is shifted out. This proof never licenses an integer replacement. */
  if (!width || !count || count >= width || !mask) return 0;
  uint64_t all = width == 64 ? UINT64_MAX : (UINT64_C(1) << width) - 1;
  if (mask > (all >> count)) return 0;
  *shifted_mask = mask << count;
  air_rule_hit(AIR_RULE_STAT_move_logical_shift_mask_truth);
  return 1;
#endif
#if defined(AIR_INTEGER_SIGN_BIT_ZERO_COMPARE)
  /* Only bit 63 denotes sign in the legalized AIR word. Unlike a
   * generic one-bit test, signed comparison can remove the AND. */
  if (width != 64 || (cc != AIR_CC_EQ && cc != AIR_CC_NE) ||
      mask != (UINT64_C(1) << 63) || literal != 0)
    return 0;
  *normalized = cc == AIR_CC_EQ ? AIR_CC_SGE : AIR_CC_SLT;
  air_rule_hit(AIR_RULE_STAT_fold_sign_bit_zero);
  return 1;
#endif
#if defined(AIR_INTEGER_ZERO32_BIT_SHIFT)
  /* Direct ZEXT(4) guarantees the logical shift extracts one bit
   * and exposes no upper bits of the original 64-bit carrier. */
  if (width != 64 || extent != 4 || cc != AIR_CC_NE ||
      mask != UINT32_C(0x80000000) || literal != 0)
    return 0;
  *count = 31;
  air_rule_hit(AIR_RULE_STAT_fold_zero_extended_bit31);
  return 1;
#endif
#if defined(AIR_POSIT_NAR_COMPARE)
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
#if defined(AIR_INTEGER_BIT_SELECT_MASK)
  /* (x & ~m) | (y & m) blends disjoint bit sets from x and y under mask m.
   * Reject zero or full-width masks; those belong to simpler identities. */
  if (!width || !mask) return 0;
  uint64_t all = width == 64 ? UINT64_MAX : (UINT64_C(1) << width) - 1;
  if ((mask & all) == 0 || (mask & all) == all) return 0;
  air_rule_hit(AIR_RULE_STAT_select_bits_by_mask);
  return 1;
#endif
#if defined(AIR_INTEGER_DOUBLE_NEG)
  /* Two's-complement negation is an involution at every integer width. */
  if (!width) return 0;
  air_rule_hit(AIR_RULE_STAT_cancel_double_neg);
  return 1;
#endif
#if defined(AIR_INTEGER_DOUBLE_NOT)
  /* Bitwise complement is an involution at every integer width. */
  if (!width) return 0;
  air_rule_hit(AIR_RULE_STAT_cancel_double_not);
  return 1;
#endif
#if defined(AIR_INTEGER_DEMORGAN_AND)
  /* De Morgan: (~x) & (~y) == ~(x | y) for all bitvector widths. */
  if (!width) return 0;
  air_rule_hit(AIR_RULE_STAT_demorgan_and_to_nor);
  return 1;
#endif
#if defined(AIR_INTEGER_DEMORGAN_OR)
  /* De Morgan: (~x) | (~y) == ~(x & y) for all bitvector widths. */
  if (!width) return 0;
  air_rule_hit(AIR_RULE_STAT_demorgan_or_to_nand);
  return 1;
#endif
#if defined(AIR_INTEGER_REDUNDANT_ZEXT)
  /* An outer zero-extension that is at least as wide as the inner one
   * preserves all zeroed upper bits, so the inner extension is redundant. */
  if (!width || !inner_bytes || !outer_bytes || inner_bytes > outer_bytes ||
      outer_bytes * 8 > width)
    return 0;
  air_rule_hit(AIR_RULE_STAT_drop_redundant_zext);
  return 1;
#endif
#if defined(AIR_INTEGER_REDUNDANT_SEXT)
  /* An outer sign-extension that is at least as wide as the inner one
   * replicates the same sign bit, so the inner extension is redundant. */
  if (!width || !inner_bytes || !outer_bytes || inner_bytes > outer_bytes ||
      outer_bytes * 8 > width)
    return 0;
  air_rule_hit(AIR_RULE_STAT_drop_redundant_sext);
  return 1;
#endif
#if defined(AIR_INTEGER_TRUNCATING_ZEXT_SEXT)
  /* The outer zero-extension observes only outer_bytes, which the inner
   * sign-extension leaves unchanged, so the inner extension is redundant
   * when the outer byte width does not exceed it. */
  if (!width || !inner_bytes || !outer_bytes || outer_bytes > inner_bytes ||
      inner_bytes > 4 || outer_bytes * 8 > width)
    return 0;
  air_rule_hit(AIR_RULE_STAT_zext_of_sext_truncates);
  return 1;
#endif
#if defined(AIR_INTEGER_TRUNCATING_SEXT_ZEXT)
  /* The outer sign-extension reads the sign of bit outer_bytes*8-1 only.
   * A narrower outer width keeps that bit inside the inner zero-extension's
   * unchanged low bytes, so the inner extension is redundant. */
  if (!width || !inner_bytes || !outer_bytes || outer_bytes > inner_bytes ||
      inner_bytes > 4 || outer_bytes * 8 > width)
    return 0;
  air_rule_hit(AIR_RULE_STAT_sext_of_zext_truncates);
  return 1;
#endif
#if defined(AIR_INTEGER_BOOLEAN_EXT)
  /* A boolean is already 0 or 1, so any nonzero integer extension of it is
   * the boolean itself; only the byte width has to be one AIR can encode. */
  if (!width || !ext_bytes || ext_bytes > 4 || ext_bytes * 8 > width)
    return 0;
  air_rule_hit(AIR_RULE_STAT_drop_boolean_extension);
  return 1;
#endif
#if defined(AIR_INTEGER_MASKED_COMPARE_TYPE)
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
  air_rule_hit(AIR_RULE_STAT_narrow_masked_compare);
  return 1;
#endif
#if defined(AIR_INTEGER_MASK_COMPARE_OR)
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
  air_rule_hit(AIR_RULE_STAT_mask_compare_to_or);
  return 1;
#endif
#if defined(AIR_INTEGER_MASK_COMPARE_AND)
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
  air_rule_hit(AIR_RULE_STAT_or_mask_compare_to_and);
  return 1;
#endif
#if defined(AIR_INTEGER_SHL_AND_MASK_COMPARE)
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
  air_rule_hit(AIR_RULE_STAT_shl_and_mask_compare);
  return 1;
#endif
#if defined(AIR_INTEGER_SHR_MASK_NARROW)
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
  air_rule_hit(AIR_RULE_STAT_shr_mask_narrow);
  return 1;
#endif
#if defined(AIR_INTEGER_ADD_COMPARE_COMMUTE)
  /* (x + C) cmp D <=> x cmp (D - C) for EQ/NE: the constant step is a bijection at the matched
   * width, so the comparison is exact for every C and D. */
  if (!width || (cc != AIR_CC_EQ && cc != AIR_CC_NE)) return 0;
  uint64_t all = width == 64 ? UINT64_MAX : (UINT64_C(1) << width) - 1;
  *adjusted = (literal - amount) & all;
  air_rule_hit(AIR_RULE_STAT_add_literal_compare_commute);
  return 1;
#endif
#if defined(AIR_INTEGER_SUB_COMPARE_COMMUTE)
  /* (x - C) cmp D <=> x cmp (D + C) for EQ/NE: the constant step is a bijection at the matched
   * width, so the comparison is exact for every C and D. */
  if (!width || (cc != AIR_CC_EQ && cc != AIR_CC_NE)) return 0;
  uint64_t all = width == 64 ? UINT64_MAX : (UINT64_C(1) << width) - 1;
  *adjusted = (literal + amount) & all;
  air_rule_hit(AIR_RULE_STAT_sub_literal_compare_commute);
  return 1;
#endif
#if defined(AIR_INTEGER_SHR_SHL_ROUNDTRIP)
  /* (x >>u k) << k clears the low k bits. */
  if (!width || !shift || shift >= width) return 0;
  uint64_t all = width == 64 ? UINT64_MAX : (UINT64_C(1) << width) - 1;
  *mask = (all << shift) & all;
  *narrow = !(*mask & ~UINT64_C(0xff)) ? AIR_U8
          : !(*mask & ~UINT64_C(0xffff)) ? AIR_U16
          : !(*mask & ~UINT64_C(0xffffffff)) ? AIR_U32 : AIR_U64;
  air_rule_hit(AIR_RULE_STAT_roundtrip_shr_shl);
  return 1;
#endif
#if defined(AIR_INTEGER_SHL_SHR_ROUNDTRIP)
  /* (x << k) >>u k clears the high k bits. */
  if (!width || !shift || shift >= width) return 0;
  uint64_t all = width == 64 ? UINT64_MAX : (UINT64_C(1) << width) - 1;
  *mask = all >> shift;
  *narrow = !(*mask & ~UINT64_C(0xff)) ? AIR_U8
          : !(*mask & ~UINT64_C(0xffff)) ? AIR_U16
          : !(*mask & ~UINT64_C(0xffffffff)) ? AIR_U32 : AIR_U64;
  air_rule_hit(AIR_RULE_STAT_roundtrip_shl_shr);
  return 1;
#endif
#if defined(AIR_INTEGER_MASK_SHIFT_CHAIN)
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
  air_rule_hit(AIR_RULE_STAT_mask_shift_chain);
  return 1;
#endif
#if defined(AIR_INTEGER_SHR_COMPARE_TYPE)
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
  air_rule_hit(AIR_RULE_STAT_narrow_shift_compare);
  return 1;
#endif
#if defined(AIR_INTEGER_ZEXT_AND_PAIR)
  /* (zext_n x) & (zext_n y) == zext_n (x & y): above n
   * bytes both operands are a zero fill, and the bitwise op of two such
   * fills is the fill of the op on the source bits. Require a common
   * nonzero byte width that fits in the matched word. */
  if (!width || !lhs_bytes || lhs_bytes != rhs_bytes || lhs_bytes > 4 ||
      lhs_bytes * 8 > width)
    return 0;
  *bytes = (unsigned)lhs_bytes;
  air_rule_hit(AIR_RULE_STAT_hoist_zext_and);
  return 1;
#endif
#if defined(AIR_INTEGER_ZEXT_OR_PAIR)
  /* (zext_n x) | (zext_n y) == zext_n (x | y): above n
   * bytes both operands are a zero fill, and the bitwise op of two such
   * fills is the fill of the op on the source bits. Require a common
   * nonzero byte width that fits in the matched word. */
  if (!width || !lhs_bytes || lhs_bytes != rhs_bytes || lhs_bytes > 4 ||
      lhs_bytes * 8 > width)
    return 0;
  *bytes = (unsigned)lhs_bytes;
  air_rule_hit(AIR_RULE_STAT_hoist_zext_or);
  return 1;
#endif
#if defined(AIR_INTEGER_ZEXT_XOR_PAIR)
  /* (zext_n x) ^ (zext_n y) == zext_n (x ^ y): above n
   * bytes both operands are a zero fill, and the bitwise op of two such
   * fills is the fill of the op on the source bits. Require a common
   * nonzero byte width that fits in the matched word. */
  if (!width || !lhs_bytes || lhs_bytes != rhs_bytes || lhs_bytes > 4 ||
      lhs_bytes * 8 > width)
    return 0;
  *bytes = (unsigned)lhs_bytes;
  air_rule_hit(AIR_RULE_STAT_hoist_zext_xor);
  return 1;
#endif
#if defined(AIR_INTEGER_SEXT_AND_PAIR)
  /* (sext_n x) & (sext_n y) == sext_n (x & y): above n
   * bytes both operands are a copy of the sign bit, and the bitwise op of two such
   * fills is the fill of the op on the source bits. Require a common
   * nonzero byte width that fits in the matched word. */
  if (!width || !lhs_bytes || lhs_bytes != rhs_bytes || lhs_bytes > 4 ||
      lhs_bytes * 8 > width)
    return 0;
  *bytes = (unsigned)lhs_bytes;
  air_rule_hit(AIR_RULE_STAT_hoist_sext_and);
  return 1;
#endif
#if defined(AIR_INTEGER_SEXT_OR_PAIR)
  /* (sext_n x) | (sext_n y) == sext_n (x | y): above n
   * bytes both operands are a copy of the sign bit, and the bitwise op of two such
   * fills is the fill of the op on the source bits. Require a common
   * nonzero byte width that fits in the matched word. */
  if (!width || !lhs_bytes || lhs_bytes != rhs_bytes || lhs_bytes > 4 ||
      lhs_bytes * 8 > width)
    return 0;
  *bytes = (unsigned)lhs_bytes;
  air_rule_hit(AIR_RULE_STAT_hoist_sext_or);
  return 1;
#endif
#if defined(AIR_INTEGER_SEXT_XOR_PAIR)
  /* (sext_n x) ^ (sext_n y) == sext_n (x ^ y): above n
   * bytes both operands are a copy of the sign bit, and the bitwise op of two such
   * fills is the fill of the op on the source bits. Require a common
   * nonzero byte width that fits in the matched word. */
  if (!width || !lhs_bytes || lhs_bytes != rhs_bytes || lhs_bytes > 4 ||
      lhs_bytes * 8 > width)
    return 0;
  *bytes = (unsigned)lhs_bytes;
  air_rule_hit(AIR_RULE_STAT_hoist_sext_xor);
  return 1;
#endif
#if defined(AIR_INTEGER_COMBINE_SHL)
  /* Combine (x << c1) << c2 into x << (c1 + c2) only when the sum stays
   * strictly inside the operand width (no overshift masking mismatch). */
  if (!width || first >= width || second >= width || first > width - 1 - second)
    return 0;
  *total = (unsigned)(first + second);
  air_rule_hit(AIR_RULE_STAT_combine_shl_shl);
  return 1;
#endif
#if defined(AIR_INTEGER_COMBINE_SHR)
  /* Combine (x >>u c1) >>u c2 into x >>u (c1 + c2) within operand width. */
  if (!width || first >= width || second >= width || first > width - 1 - second)
    return 0;
  *total = (unsigned)(first + second);
  air_rule_hit(AIR_RULE_STAT_combine_shr_shr);
  return 1;
#endif
#if defined(AIR_INTEGER_COMBINE_SAR)
  /* Combine (x >>s c1) >>s c2 into x >>s (c1 + c2) within operand width. */
  if (!width || first >= width || second >= width || first > width - 1 - second)
    return 0;
  *total = (unsigned)(first + second);
  air_rule_hit(AIR_RULE_STAT_combine_sar_sar);
  return 1;
#endif
#if defined(AIR_INTEGER_UDIV_POW2)
  /* Unsigned division by a power of two strictly between 1 and 2^width
   * reduces to a logical right shift by log2(divisor). */
  if (!width || divisor <= 1 || (divisor & (divisor - 1)) != 0) return 0;
  uint64_t all = width == 64 ? UINT64_MAX : (UINT64_C(1) << width) - 1;
  if (divisor & ~all) return 0;
  unsigned shift = (unsigned)__builtin_ctzll(divisor);
  if (shift >= width) return 0;
  *count = shift;
  air_rule_hit(AIR_RULE_STAT_udiv_pow2_shift);
  return 1;
#endif
#if defined(AIR_INTEGER_UMOD_POW2)
  /* Unsigned remainder by a power of two strictly between 1 and 2^width
   * reduces to bitwise AND with (divisor - 1). */
  if (!width || divisor <= 1 || (divisor & (divisor - 1)) != 0) return 0;
  uint64_t all = width == 64 ? UINT64_MAX : (UINT64_C(1) << width) - 1;
  if (divisor & ~all) return 0;
  *mask = divisor - 1;
  air_rule_hit(AIR_RULE_STAT_umod_pow2_mask);
  return 1;
#endif
#if defined(AIR_INTEGER_SELF_COMPARE)
  /* Pure integer self-comparisons are decided by predicate reflexivity.
   * Floating-point comparisons stay excluded because NaN is unordered. */
  if (!width || lhs != rhs) return 0;
  if (cc == AIR_CC_EQ || cc == AIR_CC_SLE || cc == AIR_CC_SGE ||
      cc == AIR_CC_ULE || cc == AIR_CC_UGE) {
    *result = 1;
    air_rule_hit(AIR_RULE_STAT_fold_self_compare);
    return 1;
  }
  if (cc == AIR_CC_NE || cc == AIR_CC_SLT || cc == AIR_CC_SGT ||
      cc == AIR_CC_ULT || cc == AIR_CC_UGT) {
    *result = 0;
    air_rule_hit(AIR_RULE_STAT_fold_self_compare);
    return 1;
  }
  return 0;
#endif
#if defined(AIR_INTEGER_NEGATE_LITERAL_COMPARE)
  /* -(x) CMP C is x CMP -C for equality; AIR arithmetic wraps, so an
   * ordering predicate is not admitted. Mask to the compared width. */
  if (!width || (cc != AIR_CC_EQ && cc != AIR_CC_NE)) return 0;
  uint64_t all = width == 64 ? UINT64_MAX : (UINT64_C(1) << width) - 1;
  *adjusted = (UINT64_C(0) - literal) & all;
  air_rule_hit(AIR_RULE_STAT_negate_literal_compare);
  return 1;
#endif
#if defined(AIR_INTEGER_NOT_ZERO_COMPARE)
  /* ~x CMP 0 is x CMP all-ones at the same width (EQ/NE only). */
  if (!width || zero != 0 || (cc != AIR_CC_EQ && cc != AIR_CC_NE)) return 0;
  *all_bits = width == 64 ? UINT64_MAX : (UINT64_C(1) << width) - 1;
  air_rule_hit(AIR_RULE_STAT_not_zero_compare);
  return 1;
#endif
#if defined(AIR_INTEGER_BOOLEAN_ONE_EQUALITY)
  /* A 0/1 producer compared EQ with 1 is the producer itself. */
  if (!width || cc != AIR_CC_EQ || literal != 1) return 0;
  air_rule_hit(AIR_RULE_STAT_boolean_one_equality);
  return 1;
#endif
#if defined(AIR_INTEGER_SELECT_ZERO_ONE)
  /* select c, 0, 1 is the logical not of c in the select's result width. */
  if (!width || yes != 0 || no != 1) return 0;
  air_rule_hit(AIR_RULE_STAT_select_zero_one);
  return 1;
#endif
#if defined(AIR_INTEGER_SELECT_ONE_ZERO)
  /* select c, 1, 0 is the 0/1 predicate c != 0. */
  if (!width || yes != 1 || no != 0) return 0;
  *normalized = AIR_CC_NE;
  air_rule_hit(AIR_RULE_STAT_select_one_zero);
  return 1;
#endif
#if defined(AIR_INTEGER_BOOLEAN_XOR_ONE)
  /* A 0/1 word XOR 1 is its logical complement. */
  if (!width || mask != 1) return 0;
  air_rule_hit(AIR_RULE_STAT_boolean_xor_one);
  return 1;
#endif
#if defined(AIR_INTEGER_ONE_MINUS_ZERO_ONE)
  /* 1 - z is !z for a 0/1 z. The left literal must be exactly one: 0 - z
   * is two's-complement negation, which is all ones for z=1. */
  if (!width || one != 1) return 0;
  air_rule_hit(AIR_RULE_STAT_zero_one_one_minus);
  return 1;
#endif
#if defined(AIR_INTEGER_ZERO_ONE_OR_ONE)
  /* A 0/1 value OR-ed with one is one. */
  if (!width || mask != 1) return 0;
  air_rule_hit(AIR_RULE_STAT_zero_one_or_one);
  return 1;
#endif
#if defined(AIR_INTEGER_MASK_ONE_NONZERO_COMPARE)
  /* x & 1 is already 0/1, so comparing it NE with zero is the value itself. */
  if (!width || cc != AIR_CC_NE || mask != 1) return 0;
  air_rule_hit(AIR_RULE_STAT_mask_one_nonzero_compare);
  return 1;
#endif
#if defined(AIR_INTEGER_ZERO_ONE_IS_ONE)
  /* A 0/1 value compared EQ with one, or NE with zero, is the value. */
  if ((cc == AIR_CC_EQ && literal == 1) || (cc == AIR_CC_NE && literal == 0)) {
    air_rule_hit(AIR_RULE_STAT_zero_one_compare_equal);
    return 1;
  }
  return 0;
#endif
#if defined(AIR_INTEGER_ZERO_ONE_IS_NOT_ONE)
  /* A 0/1 value compared EQ with zero, or NE with one, is its negation. */
  if ((cc == AIR_CC_EQ && literal == 0) || (cc == AIR_CC_NE && literal == 1)) {
    air_rule_hit(AIR_RULE_STAT_zero_one_compare_not);
    return 1;
  }
  return 0;
#endif
#if defined(AIR_INTEGER_SELECT_ZERO_ONE_CLASS)
  /* select z, 1, 0 is z when z is already 0/1. */
  if (!width || yes != 1 || no != 0) return 0;
  air_rule_hit(AIR_RULE_STAT_select_zero_one_value);
  return 1;
#endif
#if defined(AIR_INTEGER_ADD_ONE_COMPARE_KEEP)
  /* z + 1 is 1 or 2: equal 2 and not-equal 1 both mean z. Width 1 would
   * wrap 1 + 1 to zero, so at least two bits are required. */
  if (width < 2 || (cc != AIR_CC_EQ && cc != AIR_CC_NE)) return 0;
  if ((cc == AIR_CC_EQ && literal != 2) || (cc == AIR_CC_NE && literal != 1))
    return 0;
  air_rule_hit(AIR_RULE_STAT_zero_one_add_one_keep);
  return 1;
#endif
#if defined(AIR_INTEGER_ADD_ONE_COMPARE_NEGATE)
  /* z + 1 is 1 or 2: equal 1 and not-equal 2 both mean !z. */
  if (width < 2 || (cc != AIR_CC_EQ && cc != AIR_CC_NE)) return 0;
  if ((cc == AIR_CC_EQ && literal != 1) || (cc == AIR_CC_NE && literal != 2))
    return 0;
  air_rule_hit(AIR_RULE_STAT_zero_one_add_one_negate);
  return 1;
#endif
#if defined(AIR_INTEGER_MINMAX_PAIR_ADD)
  {
    /* minmax_select_pair: select(c, x, y) OP select(c, y, x) is x OP y for
     * a commutative OP and every selector c. The two selects must share one
     * already-evaluated condition and swap their arms exactly; no ordering
     * fact about the condition is assumed, so min/max pairs are the special
     * case where c orders x and y. */
    const AirValue *outer_value = &f->v[outer];
    const AirValue *left = &f->v[outer_value->a];
    const AirValue *right = &f->v[outer_value->b];
    unsigned width = air_int_width(left->type);
    if (outer_value->op == AIR_ADD && width &&
        left->op == AIR_SELECT && right->op == AIR_SELECT &&
        left->a == right->a && left->b == right->c && left->c == right->b &&
        left->b != left->c && left->type == right->type &&
        air_int_width(f->v[left->b].type) == width &&
        air_int_width(f->v[left->c].type) == width &&
        (outer_value->op == AIR_ICMP || air_int_width(outer_value->type) == width) &&
        (outer_value->op != AIR_ICMP || (1))) {
      x = left->b; y = left->c;
      air_rule_hit(AIR_RULE_STAT_minmax_pair_add);
    }
  }
#endif
#if defined(AIR_INTEGER_MINMAX_PAIR_AND)
  {
    /* minmax_select_pair: select(c, x, y) OP select(c, y, x) is x OP y for
     * a commutative OP and every selector c. The two selects must share one
     * already-evaluated condition and swap their arms exactly; no ordering
     * fact about the condition is assumed, so min/max pairs are the special
     * case where c orders x and y. */
    const AirValue *outer_value = &f->v[outer];
    const AirValue *left = &f->v[outer_value->a];
    const AirValue *right = &f->v[outer_value->b];
    unsigned width = air_int_width(left->type);
    if (outer_value->op == AIR_AND && width &&
        left->op == AIR_SELECT && right->op == AIR_SELECT &&
        left->a == right->a && left->b == right->c && left->c == right->b &&
        left->b != left->c && left->type == right->type &&
        air_int_width(f->v[left->b].type) == width &&
        air_int_width(f->v[left->c].type) == width &&
        (outer_value->op == AIR_ICMP || air_int_width(outer_value->type) == width) &&
        (outer_value->op != AIR_ICMP || (1))) {
      x = left->b; y = left->c;
      air_rule_hit(AIR_RULE_STAT_minmax_pair_and);
    }
  }
#endif
#if defined(AIR_INTEGER_MINMAX_PAIR_OR)
  {
    /* minmax_select_pair: select(c, x, y) OP select(c, y, x) is x OP y for
     * a commutative OP and every selector c. The two selects must share one
     * already-evaluated condition and swap their arms exactly; no ordering
     * fact about the condition is assumed, so min/max pairs are the special
     * case where c orders x and y. */
    const AirValue *outer_value = &f->v[outer];
    const AirValue *left = &f->v[outer_value->a];
    const AirValue *right = &f->v[outer_value->b];
    unsigned width = air_int_width(left->type);
    if (outer_value->op == AIR_OR && width &&
        left->op == AIR_SELECT && right->op == AIR_SELECT &&
        left->a == right->a && left->b == right->c && left->c == right->b &&
        left->b != left->c && left->type == right->type &&
        air_int_width(f->v[left->b].type) == width &&
        air_int_width(f->v[left->c].type) == width &&
        (outer_value->op == AIR_ICMP || air_int_width(outer_value->type) == width) &&
        (outer_value->op != AIR_ICMP || (1))) {
      x = left->b; y = left->c;
      air_rule_hit(AIR_RULE_STAT_minmax_pair_or);
    }
  }
#endif
#if defined(AIR_INTEGER_MINMAX_PAIR_XOR)
  {
    /* minmax_select_pair: select(c, x, y) OP select(c, y, x) is x OP y for
     * a commutative OP and every selector c. The two selects must share one
     * already-evaluated condition and swap their arms exactly; no ordering
     * fact about the condition is assumed, so min/max pairs are the special
     * case where c orders x and y. */
    const AirValue *outer_value = &f->v[outer];
    const AirValue *left = &f->v[outer_value->a];
    const AirValue *right = &f->v[outer_value->b];
    unsigned width = air_int_width(left->type);
    if (outer_value->op == AIR_XOR && width &&
        left->op == AIR_SELECT && right->op == AIR_SELECT &&
        left->a == right->a && left->b == right->c && left->c == right->b &&
        left->b != left->c && left->type == right->type &&
        air_int_width(f->v[left->b].type) == width &&
        air_int_width(f->v[left->c].type) == width &&
        (outer_value->op == AIR_ICMP || air_int_width(outer_value->type) == width) &&
        (outer_value->op != AIR_ICMP || (1))) {
      x = left->b; y = left->c;
      air_rule_hit(AIR_RULE_STAT_minmax_pair_xor);
    }
  }
#endif
#if defined(AIR_INTEGER_MINMAX_PAIR_MUL)
  {
    /* minmax_select_pair: select(c, x, y) OP select(c, y, x) is x OP y for
     * a commutative OP and every selector c. The two selects must share one
     * already-evaluated condition and swap their arms exactly; no ordering
     * fact about the condition is assumed, so min/max pairs are the special
     * case where c orders x and y. */
    const AirValue *outer_value = &f->v[outer];
    const AirValue *left = &f->v[outer_value->a];
    const AirValue *right = &f->v[outer_value->b];
    unsigned width = air_int_width(left->type);
    if (outer_value->op == AIR_MUL && width &&
        left->op == AIR_SELECT && right->op == AIR_SELECT &&
        left->a == right->a && left->b == right->c && left->c == right->b &&
        left->b != left->c && left->type == right->type &&
        air_int_width(f->v[left->b].type) == width &&
        air_int_width(f->v[left->c].type) == width &&
        (outer_value->op == AIR_ICMP || air_int_width(outer_value->type) == width) &&
        (outer_value->op != AIR_ICMP || (1))) {
      x = left->b; y = left->c;
      air_rule_hit(AIR_RULE_STAT_minmax_pair_mul);
    }
  }
#endif
#if defined(AIR_INTEGER_MINMAX_PAIR_EQ)
  {
    /* minmax_select_pair: select(c, x, y) OP select(c, y, x) is x OP y for
     * a commutative OP and every selector c. The two selects must share one
     * already-evaluated condition and swap their arms exactly; no ordering
     * fact about the condition is assumed, so min/max pairs are the special
     * case where c orders x and y. */
    const AirValue *outer_value = &f->v[outer];
    const AirValue *left = &f->v[outer_value->a];
    const AirValue *right = &f->v[outer_value->b];
    unsigned width = air_int_width(left->type);
    if (outer_value->op == AIR_ICMP && width &&
        left->op == AIR_SELECT && right->op == AIR_SELECT &&
        left->a == right->a && left->b == right->c && left->c == right->b &&
        left->b != left->c && left->type == right->type &&
        air_int_width(f->v[left->b].type) == width &&
        air_int_width(f->v[left->c].type) == width &&
        (outer_value->op == AIR_ICMP || air_int_width(outer_value->type) == width) &&
        (outer_value->op != AIR_ICMP || (outer_value->aux == AIR_CC_EQ))) {
      x = left->b; y = left->c;
      air_rule_hit(AIR_RULE_STAT_minmax_pair_eq);
    }
  }
#endif
#if defined(AIR_INTEGER_MINMAX_PAIR_NE)
  {
    /* minmax_select_pair: select(c, x, y) OP select(c, y, x) is x OP y for
     * a commutative OP and every selector c. The two selects must share one
     * already-evaluated condition and swap their arms exactly; no ordering
     * fact about the condition is assumed, so min/max pairs are the special
     * case where c orders x and y. */
    const AirValue *outer_value = &f->v[outer];
    const AirValue *left = &f->v[outer_value->a];
    const AirValue *right = &f->v[outer_value->b];
    unsigned width = air_int_width(left->type);
    if (outer_value->op == AIR_ICMP && width &&
        left->op == AIR_SELECT && right->op == AIR_SELECT &&
        left->a == right->a && left->b == right->c && left->c == right->b &&
        left->b != left->c && left->type == right->type &&
        air_int_width(f->v[left->b].type) == width &&
        air_int_width(f->v[left->c].type) == width &&
        (outer_value->op == AIR_ICMP || air_int_width(outer_value->type) == width) &&
        (outer_value->op != AIR_ICMP || (outer_value->aux == AIR_CC_NE))) {
      x = left->b; y = left->c;
      air_rule_hit(AIR_RULE_STAT_minmax_pair_ne);
    }
  }
#endif
#if defined(AIR_INTEGER_SELECT_NEG_ZERO)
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
#if defined(AIR_INTEGER_MINMAX_ABSORB)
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
#if defined(AIR_INTEGER_MINMAX_BOUND_DOMINANCE)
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
#if defined(AIR_INTEGER_MINMAX_ORDER_COMPARE)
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
#if defined(AIR_INTEGER_MINMAX_NEG_SUM)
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
#if defined(AIR_INTEGER_XOR_RHS_PAIR)
  /* xor_rhs_pair: (x ^ y) ^ y = x. The inner XOR must carry the other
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
#endif
#if defined(AIR_INTEGER_CONTAINS_OPERAND)
  /* and_contains_operand / or_contains_operand: the inner view already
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
#endif
#if defined(AIR_INTEGER_UNION_INTERSECTION_PAIR)
  /* union_intersection_pair: (x | y) ^ (x & y) = x ^ y for one common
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
#endif
#if defined(AIR_INTEGER_COMPLEMENT_PAIR)
  /* complement_pair: one operand is the other's complement, BNOT(x) or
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
#endif
#if defined(AIR_INTEGER_OR_XOR_PAIR)
  /* xor_shared_pair: (x ^ y) | x = x | y. Only the outer OR changes. */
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
#endif
#if defined(AIR_INTEGER_AND_NOT_XOR)
  /* not_xor_shared_pair: (x | y) & ~(x ^ y) = x & y. */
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
#endif
#if defined(AIR_INTEGER_OR_DECOMPOSED)
  /* decomposition_redundant: OR of a value and a decomposition of its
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
#endif
#if defined(AIR_INTEGER_XOR_XOR_OR)
  /* shared_lattice_pair: (x ^ y) ^ (x | y) = x & y. */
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
#endif
#if defined(AIR_INTEGER_OR_AND_XOR)
  /* shared_lattice_pair: (x & y) | (x ^ y) = x | y. */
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
#endif
#if defined(AIR_INTEGER_XOR_AND_XOR)
  /* shared_lattice_pair: (x & y) ^ (x ^ y) = x | y. */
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
#endif
#if defined(AIR_INTEGER_OR_AND_NOT_XOR)
  /* and_complement_xor_pair: (a & ~b) | (a ^ b) = a ^ b. */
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
#endif
#if defined(AIR_INTEGER_BITFIELD_EXTRACT)
  /* bitfield_extract_pair: ((x >> c) & m) << c = x & (m << c).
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
#endif
#if defined(AIR_INTEGER_ICMP_EXTENSION_PAIR)
  /* icmp_extension_sources: a comparison of two extensions of one kind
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
#endif
#if defined(AIR_INTEGER_ZEXT_COMPARE_SOURCES)
  /* zext_compare_sources: a comparison of two zero-extensions is a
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
#endif
#if defined(AIR_INTEGER_SEXT_COMPARE_SOURCES)
  /* sext_compare_sources: a comparison of two sign-extensions is a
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
#endif
#if defined(AIR_INTEGER_MIXED_EXTENSION_SOURCES)
  /* mixed_extension_sources: EQ/NE of a sign- and a zero-extension at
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
#endif
#if defined(AIR_INTEGER_SEXT_ZEXT_CHAIN_SOURCES)
  /* cast_chain_compare_sources: a sign-extension of a narrower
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
#endif
#if defined(AIR_INTEGER_TRUTH_VALUED)
  /* truth_valued: the captured word is 0/1. Known bits prove every bit
   * above bit zero is zero (boolean producers, immediates, masked words). */
  if (value == UINT32_MAX) return UINT32_MAX;
  AirLocalBits bits = air_local_bits(f, &f->v[value]);
  if (((bits.one | ~bits.zero) & ~UINT64_C(1)) != 0) return UINT32_MAX;
  truth = value;
#endif
#if defined(AIR_INTEGER_LOGICAL_INVERSE_PAIR)
  /* logical_inverse_pair: for a 0/1 truth, the logical inverse is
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
#endif
#if defined(AIR_INTEGER_ZERO_ONE_VALUED)
  /* zero_one_valued: known bits leave at most bit zero possibly set:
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
#endif
#if defined(AIR_INTEGER_ARITH_FOLD)
  /* Sealed arithmetic reassociation, cancellation and
   * factoring. The include site supplies the matched value
   * graph, its operands and the rewrite context; each block
   * proves its shape before building one replacement. */
  /* add_self_shift: x + x -> x << 1. match.pd turns x+x into x*2;
   * AIR's power-of-two multiply is already the shift, so build it directly.
   * Width 1 is excluded: a one-bit shift is not the multiply's sibling. */
  if (op == AIR_ADD && (w == 32u || w == 64u) && ae_child_eq(ae, ca, cb)) {
    uint16_t one = ae_make_const(ae, ty, 1, line);
    if (one != AE_NONE) {
      (*rewrites)++;
      air_rule_hit(AIR_RULE_STAT_add_self_shift);
      return ae_simplify_and_intern(ae, AIR_SHL, ty, ca, one, AE_NONE, 0, 0,
                                    line, debug_location, t, rewrites);
    }
  }
  /* cancel_sub_self_add: x - (x + y) -> -y. The inner ADD is matched on
   * both operand orders; only the outer result changes. */
  if (op == AIR_SUB && !ae_is_opaque(nb) && ae_op(nb) == AIR_ADD &&
      ae_type_width(ae_type(nb)) == w) {
    uint16_t offset = AE_NONE;
    if (ae_child_eq(ae, nb->a, ca)) offset = nb->b;
    else if (ae_child_eq(ae, nb->b, ca)) offset = nb->a;
    if (offset != AE_NONE &&
        ae_type_width(ae_type(ae_node(ae, offset))) == w) {
      (*rewrites)++;
      air_rule_hit(AIR_RULE_STAT_cancel_sub_self_add);
      return ae_simplify_and_intern(ae, AIR_NEG, ty, offset, AE_NONE, AE_NONE,
                                    0, 0, line, debug_location, t, rewrites);
    }
  }
  /* cancel_sub_self_sub: x - (x - y) -> y. Only the left operand of the
   * inner SUB cancels; y - x is not the same value. */
  if (op == AIR_SUB && !ae_is_opaque(nb) && ae_op(nb) == AIR_SUB &&
      ae_type_width(ae_type(nb)) == w && ae_child_eq(ae, nb->a, ca) &&
      ae_type_width(ae_type(ae_node(ae, nb->b))) == w) {
    (*rewrites)++;
    air_rule_hit(AIR_RULE_STAT_cancel_sub_self_sub);
    return nb->b;
  }
  /* cancel_shared_addend: (x+y)-(x+z) -> y-z, for any order in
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
        air_rule_hit(AIR_RULE_STAT_cancel_shared_addend);
        return ae_simplify_and_intern(ae, AIR_SUB, ty, y, z, AE_NONE, 0, 0,
                                      line, debug_location, t, rewrites);
      }
    }
  }
  /* cancel_shared_minuend: (x-y)-(x-z) -> z-y. Only a
   * shared left operand qualifies; reverse the surviving operands. */
  if (op == AIR_SUB && (w == 32u || w == 64u) &&
      !ae_is_opaque(na) && !ae_is_opaque(nb) &&
      ae_op(na) == AIR_SUB && ae_op(nb) == AIR_SUB &&
      ae_type(na) == ty && ae_type(nb) == ty &&
      na->a != AE_NONE && na->b != AE_NONE && nb->b != AE_NONE &&
      na->a == nb->a && ae_type(ae_node(ae, na->a)) == ty &&
      ae_type(ae_node(ae, na->b)) == ty && ae_type(ae_node(ae, nb->b)) == ty) {
    (*rewrites)++;
    air_rule_hit(AIR_RULE_STAT_cancel_shared_minuend);
    return ae_simplify_and_intern(ae, AIR_SUB, ty, nb->b, na->b, AE_NONE, 0, 0,
                                  line, debug_location, t, rewrites);
  }
  /* add_neg_to_sub: x + (-y) -> x - y, with the NEG on either side. */
  if (op == AIR_ADD) {
    uint16_t neg = AE_NONE, other = AE_NONE;
    if (!ae_is_opaque(na) && ae_op(na) == AIR_NEG) { neg = ca; other = cb; }
    else if (!ae_is_opaque(nb) && ae_op(nb) == AIR_NEG) { neg = cb; other = ca; }
    uint16_t negand = neg == AE_NONE ? AE_NONE : ae_node(ae, neg)->a;
    if (negand != AE_NONE &&
        ae_type_width(ae_type(ae_node(ae, negand))) == w &&
        ae_type_width(ae_type(ae_node(ae, other))) == w) {
      (*rewrites)++;
      air_rule_hit(AIR_RULE_STAT_add_neg_to_sub);
      return ae_simplify_and_intern(ae, AIR_SUB, ty, other, negand, AE_NONE, 0,
                                    0, line, debug_location, t, rewrites);
    }
  }
  /* sub_double_neg: (-x) - (-y) -> y - x. Cancels both materialized
   * negations directly rather than lowering through (-x) + y. */
  if (op == AIR_SUB && !ae_is_opaque(na) && !ae_is_opaque(nb) &&
      ae_op(na) == AIR_NEG && ae_op(nb) == AIR_NEG &&
      ae_type_width(ae_type(na)) == w && ae_type_width(ae_type(nb)) == w) {
    uint16_t x = na->a, y = nb->a;
    if (x != AE_NONE && y != AE_NONE &&
        ae_type_width(ae_type(ae_node(ae, x))) == w &&
        ae_type_width(ae_type(ae_node(ae, y))) == w) {
      (*rewrites)++;
      air_rule_hit(AIR_RULE_STAT_sub_double_neg);
      return ae_simplify_and_intern(ae, AIR_SUB, ty, y, x, AE_NONE, 0, 0,
                                    line, debug_location, t, rewrites);
    }
  }
  /* sub_neg_to_add: x - (-y) -> x + y. */
  if (op == AIR_SUB && !ae_is_opaque(nb) && ae_op(nb) == AIR_NEG) {
    uint16_t negand = nb->a;
    if (negand != AE_NONE &&
        ae_type_width(ae_type(ae_node(ae, negand))) == w) {
      (*rewrites)++;
      air_rule_hit(AIR_RULE_STAT_sub_neg_to_add);
      return ae_simplify_and_intern(ae, AIR_ADD, ty, ca, negand, AE_NONE, 0, 0,
                                    line, debug_location, t, rewrites);
    }
  }
  /* factor_mul_add: x*c1 + x*c2 -> x*(c1+c2). Both multipliers are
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
        air_rule_hit(AIR_RULE_STAT_factor_mul_add);
        return ae_simplify_and_intern(ae, AIR_MUL, ty, na->a, k, AE_NONE, 0, 0,
                                      line, debug_location, t, rewrites);
      }
    }
  }
  /* factor_mul_sub: x*c1 - x*c2 -> x*(c1-c2). The difference is taken in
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
        air_rule_hit(AIR_RULE_STAT_factor_mul_sub);
        return ae_simplify_and_intern(ae, AIR_MUL, ty, na->a, k, AE_NONE, 0, 0,
                                      line, debug_location, t, rewrites);
      }
    }
  }
  /* mul_plus_self: x*c + x -> x*(c+1), with the bare x on either side. */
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
          air_rule_hit(AIR_RULE_STAT_mul_plus_self);
          return ae_simplify_and_intern(ae, AIR_MUL, ty, mul->a, k, AE_NONE, 0,
                                        0, line, debug_location, t, rewrites);
        }
      }
    }
  }
  /* mul_minus_self: x*c - x -> x*(c-1), in the matched word's modular arithmetic. */
  if (op == AIR_SUB && !ae_is_opaque(na) && ae_op(na) == AIR_MUL &&
      ae_type_width(ae_type(na)) == w &&
      ae_is_const(ae_node(ae, na->b)) && ae_child_eq(ae, na->a, cb)) {
    uint64_t total = 0;
    if (ae_fold_bin_typed(AIR_SUB, ty, ae_imm(ae, na->b), 1, &total)) {
      uint16_t k = ae_make_const(ae, ty, total, line);
      if (k != AE_NONE) {
        (*rewrites)++;
        air_rule_hit(AIR_RULE_STAT_mul_minus_self);
        return ae_simplify_and_intern(ae, AIR_MUL, ty, na->a, k, AE_NONE, 0,
                                      0, line, debug_location, t, rewrites);
      }
    }
  }
  /* multiply_double_negation: (-x) * (-y) -> x * y. Two materialized
   * negations cancel; a single NEG operand is left alone. */
  if (op == AIR_MUL && !ae_is_opaque(na) && !ae_is_opaque(nb) &&
      ae_op(na) == AIR_NEG && ae_op(nb) == AIR_NEG &&
      ae_type_width(ae_type(na)) == w && ae_type_width(ae_type(nb)) == w) {
    uint16_t x = na->a, y = nb->a;
    if (x != AE_NONE && y != AE_NONE &&
        ae_type_width(ae_type(ae_node(ae, x))) == w &&
        ae_type_width(ae_type(ae_node(ae, y))) == w) {
      (*rewrites)++;
      air_rule_hit(AIR_RULE_STAT_multiply_double_negation);
      return ae_simplify_and_intern(ae, AIR_MUL, ty, x, y, AE_NONE, 0, 0,
                                    line, debug_location, t, rewrites);
    }
  }
  /* factor_shifted_difference: (x << k) - (y << k) -> (x - y) << k.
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
        air_rule_hit(AIR_RULE_STAT_factor_shifted_difference);
        return ae_simplify_and_intern(ae, AIR_SHL, ty, diff, k, AE_NONE, 0, 0,
                                      line, debug_location, t, rewrites);
      }
    }
  }
  /* factor_shifted_sum: (x << k) + (y << k) -> (x + y) << k.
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
        air_rule_hit(AIR_RULE_STAT_factor_shifted_sum);
        return ae_simplify_and_intern(ae, AIR_SHL, ty, sum, k, AE_NONE, 0, 0,
                                      line, debug_location, t, rewrites);
      }
    }
  }
  /* cancel_add_in_sub: (x + y) - x -> y and (x + y) - y -> x.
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
      air_rule_hit(AIR_RULE_STAT_cancel_add_in_sub);
      return survivor;
    }
  }
  /* cancel_sub_in_add: (x - y) + y -> x and y + (x - y) -> x.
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
      air_rule_hit(AIR_RULE_STAT_cancel_sub_in_add);
      return inner->a;
    }
  }
  /* cancel_sub_in_sub: (x - y) - x -> -y. The minuend cancels; the
   * remaining subtrahend is negated as an ordinary pure value. */
  if (op == AIR_SUB && !ae_is_opaque(na) && ae_op(na) == AIR_SUB &&
      ae_type_width(ae_type(na)) == w && ae_child_eq(ae, na->a, cb) &&
      ae_type_width(ae_type(ae_node(ae, na->b))) == w) {
    (*rewrites)++;
    air_rule_hit(AIR_RULE_STAT_cancel_sub_in_sub);
    return ae_simplify_and_intern(ae, AIR_NEG, ty, na->b, AE_NONE, AE_NONE,
                                  0, 0, line, debug_location, t, rewrites);
  }
  /* add_complement: x + ~x -> -1. The complement may be a materialized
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
        air_rule_hit(AIR_RULE_STAT_add_complement);
        return k;
      }
    }
  }
  /* complement_plus_one: ~x + 1 -> -x. The literal is on the right
   * after the commutative canonicalization above. */
  if (op == AIR_ADD && !ae_is_opaque(na) && ae_op(na) == AIR_BNOT &&
      ae_type_width(ae_type(ae_node(ae, na->a))) == w &&
      ae_is_const(nb) && ae_imm(ae, cb) == 1) {
    (*rewrites)++;
    air_rule_hit(AIR_RULE_STAT_complement_plus_one);
    return ae_simplify_and_intern(ae, AIR_NEG, ty, na->a, AE_NONE, AE_NONE,
                                  0, 0, line, debug_location, t, rewrites);
  }
  /* neg_minus_one: -x - 1 -> ~x. */
  if (op == AIR_SUB && !ae_is_opaque(na) && ae_op(na) == AIR_NEG &&
      ae_type_width(ae_type(ae_node(ae, na->a))) == w &&
      ae_is_const(nb) && ae_imm(ae, cb) == 1) {
    (*rewrites)++;
    air_rule_hit(AIR_RULE_STAT_neg_minus_one);
    return ae_simplify_and_intern(ae, AIR_BNOT, ty, na->a, AE_NONE, AE_NONE,
                                  0, 0, line, debug_location, t, rewrites);
  }
  /* add_and_or: (x & y) + (x | y) -> x + y. The AND/OR order is free. */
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
      air_rule_hit(AIR_RULE_STAT_add_and_or);
      return ae_simplify_and_intern(ae, AIR_ADD, ty, x, y, AE_NONE, 0, 0,
                                    line, debug_location, t, rewrites);
    }
  }
  /* sub_or_and: (x | y) - (x & y) -> x ^ y. The OR must be the minuend. */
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
      air_rule_hit(AIR_RULE_STAT_sub_or_and);
      return ae_simplify_and_intern(ae, AIR_XOR, ty, x, y, AE_NONE, 0, 0,
                                    line, debug_location, t, rewrites);
    }
  }
  /* add_and_xor: (x & y) + (x ^ y) -> x | y. The AND/XOR order is free. */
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
      air_rule_hit(AIR_RULE_STAT_add_and_xor);
      return ae_simplify_and_intern(ae, AIR_OR, ty, x, y, AE_NONE, 0, 0,
                                    line, debug_location, t, rewrites);
    }
  }
  /* sub_or_xor: (x | y) - (x ^ y) -> x & y. The OR must be the minuend. */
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
      air_rule_hit(AIR_RULE_STAT_sub_or_xor);
      return ae_simplify_and_intern(ae, AIR_AND, ty, x, y, AE_NONE, 0, 0,
                                    line, debug_location, t, rewrites);
    }
  }
  /* xor_double_complement: ~x ^ ~y -> x ^ y. Both operands are
   * materialized complements, so their XOR cancels the complement. */
  if (op == AIR_XOR && !ae_is_opaque(na) && !ae_is_opaque(nb) &&
      ae_op(na) == AIR_BNOT && ae_op(nb) == AIR_BNOT &&
      ae_type_width(ae_type(na)) == w && ae_type_width(ae_type(nb)) == w) {
    uint16_t x = na->a, y = nb->a;
    if (x != AE_NONE && y != AE_NONE &&
        ae_type_width(ae_type(ae_node(ae, x))) == w &&
        ae_type_width(ae_type(ae_node(ae, y))) == w) {
      (*rewrites)++;
      air_rule_hit(AIR_RULE_STAT_xor_double_complement);
      return ae_simplify_and_intern(ae, AIR_XOR, ty, x, y, AE_NONE, 0, 0,
                                    line, debug_location, t, rewrites);
    }
  }
  /* xor_all_bits: x ^ -1 -> ~x. The unary complement is canonical and
   * is the spelling the bitwise consumers already understand. */
  if (op == AIR_XOR && ae_is_const(nb)) {
    uint64_t all = w == 64 ? UINT64_MAX : (UINT64_C(1) << w) - 1;
    if (ae_imm(ae, cb) == all) {
      (*rewrites)++;
      air_rule_hit(AIR_RULE_STAT_xor_all_bits_to_not);
      return ae_simplify_and_intern(ae, AIR_BNOT, ty, ca, AE_NONE, AE_NONE,
                                    0, 0, line, debug_location, t, rewrites);
    }
  }
  /* and_low_mask: x & ((1 << 8n) - 1) -> zext(x, n). The low-byte mask
   * is exactly a zero extension, and extensions have more consumers. */
  if (op == AIR_AND && ae_is_const(nb)) {
    uint64_t m = ae_imm(ae, cb);
    if (m == UINT64_C(0xff) || m == UINT64_C(0xffff) ||
        m == UINT64_C(0xffffffff)) {
      unsigned bytes = m == UINT64_C(0xff) ? 1 : m == UINT64_C(0xffff) ? 2 : 4;
      if (bytes * 8 < w) {
        (*rewrites)++;
        air_rule_hit(AIR_RULE_STAT_and_low_mask_to_zext);
        return ae_simplify_and_intern(ae, AIR_ZEXT, ty, ca, AE_NONE, AE_NONE,
                                      (int)bytes, 0, line, debug_location, t,
                                      rewrites);
      }
    }
  }
  /* signed_compare: x <s y -> x <u y when both operands are known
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
      air_rule_hit(AIR_RULE_STAT_signed_compare_nonnegative);
      return ae_simplify_and_intern(ae, AIR_ICMP, ty, ca, cb, AE_NONE,
                                    (int)adjusted, 0, line, debug_location, t,
                                    rewrites);
    }
  }
#endif
