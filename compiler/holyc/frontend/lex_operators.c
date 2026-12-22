#include "lex_operators.h"

enum { ASCII_BYTES=128, OP_ROWS=3 };
typedef struct {
  uint8_t second, kind;
  uint16_t guest;
} AiwnPairRule;

static const AiwnPairRule rules[OP_ROWS * ASCII_BYTES]={
#define AIWN_LEX_PAIR(row, first, second, name, seed, guest) \
  [row*ASCII_BYTES+first]={second, AIWN_PAIR_##name, guest},
#include "lex_operators.def"
#undef AIWN_LEX_PAIR
};

unsigned AiwnHolyCPair(unsigned first, unsigned second) {
  if (first>=ASCII_BYTES || second>=ASCII_BYTES) return AIWN_PAIR_NONE;
  for (unsigned row=0; row<OP_ROWS; ++row) {
    const AiwnPairRule *r=&rules[row*ASCII_BYTES+first];
    if (r->kind && r->second==second) return r->kind;
  }
  return AIWN_PAIR_NONE;
}

int AiwnHolyCLexOperatorRows(uint32_t *r0, uint32_t *r1, uint32_t *r2,
                             uint64_t count) {
  if (!r0 || !r1 || !r2 || count<ASCII_BYTES) return 0;
  uint32_t *out[OP_ROWS]={r0,r1,r2};
  for (unsigned row=0; row<OP_ROWS; ++row)
    for (unsigned i=0; i<ASCII_BYTES; ++i) {
      const AiwnPairRule *r=&rules[row*ASCII_BYTES+i];
      out[row][i]=((uint32_t)r->guest<<16)|r->second;
    }
  return 1;
}
