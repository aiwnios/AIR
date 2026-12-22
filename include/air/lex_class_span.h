/* Shared scanner for lexical byte spans. Dialects supply the class table;
 * syntax, spelling, special characters, diagnostics and stream state stay
 * with the producer. This helper never consumes NUL or a rejecting byte. */
#pragma once
#include <stddef.h>
#include <stdint.h>

#ifndef AIR_EXPERIMENTAL_SHARED_LEX_SPAN
#define AIR_EXPERIMENTAL_SHARED_LEX_SPAN 0
#endif

/* AIR_LEX_TO_NUL requires a readable NUL sentinel. Other nonzero limits
 * require either limit readable bytes or a readable NUL before the cap.
 * A zero limit dereferences neither pointer. If copy is provided, its
 * non-overlapping storage must hold every accepted byte, no terminator. */
#define AIR_LEX_TO_NUL SIZE_MAX
static inline const unsigned char *
air_lex_class_end(const unsigned char *p, size_t limit,
                  const unsigned char classes[256], unsigned mask,
                  unsigned char *copy) {
  /* AIRcc's prepared text owns a sentinel. With a rejecting class for NUL,
   * the count and separate NUL test aren't needed in this specialization. */
  if (limit == AIR_LEX_TO_NUL && !copy && !(classes[0] & mask)) {
    while (classes[*p] & mask) ++p;
    return p;
  }
  while (limit) {
    unsigned c = *p;
    if (!c || !(classes[c] & mask)) break;
    if (copy) *copy++ = (unsigned char)c;
    ++p;
    --limit;
  }
  return p;
}
