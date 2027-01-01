/* Canonical C optimizer rules. Inventory: docs/optimizer-rules.tsv. */
#ifndef AIR_REWRITE_X64_DIV_ROLES_H
#define AIR_REWRITE_X64_DIV_ROLES_H

/* The divisor excludes both staging registers; the quotient ties to low. */
enum {
  AIR_X64_WORD_DIV_LOW_GPR = 0,
  AIR_X64_WORD_DIV_HIGH_GPR = 2,
  AIR_X64_WORD_DIV_QUOTIENT_GPR = 0
};

/* Allocator and scheduler consumers take the fixed/excluded set from the
 * packet instead of restating the RAX/RDX pair. */
#define AIR_X64_WORD_DIV_FIXED_MASK \
  ((1u << AIR_X64_WORD_DIV_LOW_GPR) | (1u << AIR_X64_WORD_DIV_HIGH_GPR))
#define AIR_X64_WORD_DIV_DIVISOR_EXCLUDED_MASK AIR_X64_WORD_DIV_FIXED_MASK

#endif
