#ifndef AIWN_HOLYC_LEX_OPERATORS_H
#define AIWN_HOLYC_LEX_OPERATORS_H

#include <stdint.h>

enum AiwnHolyCPair {
  AIWN_PAIR_NONE,
#define AIWN_LEX_PAIR(row, first, second, name, seed, guest) AIWN_PAIR_##name,
#include "lex_operators.def"
#undef AIWN_LEX_PAIR
  AIWN_PAIR_COUNT
};

/* No compiler-context or CIR pointers cross this interface. The seed and
 * the loaded HolyC lexer keep their existing token IDs and byte readers. */
__attribute__((visibility("hidden")))
unsigned AiwnHolyCPair(unsigned first, unsigned second);
__attribute__((visibility("hidden")))
int AiwnHolyCLexOperatorRows(uint32_t *r0, uint32_t *r1, uint32_t *r2,
                             uint64_t count);

#endif
