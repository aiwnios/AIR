/* Shared fixed-size copy lowering after language-specific legality checks. */
#pragma once
#include <stdbool.h>
#include "air/memory_ops.h"

enum { AIR_SMALL_COPY_MAX = 128 };
typedef unsigned (*AirSmallCopyEmit)(void *, AirValue);

/* The source and destination are already evaluated. The frontend owns
 * volatile/overlap admission, padding, and the fallback. Preserve its GPR
 * carrier type. An empty copy emits no access, and returns dst (even ID 0).
 * A nonempty copy retains the backend's existing AIR_MEMORY copy mode semantics. */
static inline bool air_lower_small_copy(void *ctx, AirSmallCopyEmit emit,
    AirType word, unsigned dst, unsigned src, uint64_t size, unsigned *out) {
  if (!emit || !out || (word != AIR_I64 && word != AIR_U64) ||
      size > AIR_SMALL_COPY_MAX)
    return false;
  if (size)
    emit(ctx, (AirValue){.op=AIR_MEMORY,.aux=air_memory_aux(AIR_MEM_COPY_SNAPSHOT,0), .type=word, .a=dst, .b=src, .imm=size});
  *out=dst;
  return true;
}
