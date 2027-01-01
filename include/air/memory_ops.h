/* Native byte-range semantics, independent of frontend builtin spellings.
 * The current opcode-to-kind adapter is the only mapping that a future
 * value-kind encoding needs to replace. No per-value metadata allocation. */
#pragma once
#include "ir.h"

typedef enum {
  AIR_MEM_KIND_NONE,
  AIR_MEM_COPY_SNAPSHOT,
  AIR_MEM_FILL_BYTE,
  AIR_MEM_COMPARE_DIFFERENT,
  AIR_MEM_FIND_BYTE,
  AIR_MEM_LENGTH_NUL,
  AIR_MEM_KIND_COUNT
} AirMemoryKind;

typedef enum {
  AIR_MEM_EXTENT_FIXED,      /* imm, 1..128 bytes */
  AIR_MEM_EXTENT_BOUNDED,    /* c, at most count; stop at first match */
  AIR_MEM_EXTENT_NUL         /* stop at first NUL, no explicit count */
} AirMemoryExtent;

typedef enum {
  AIR_MEM_RESULT_DST,
  AIR_MEM_RESULT_DIFFERENT,  /* 0 equal, 1 unequal; NOT lexicographic */
  AIR_MEM_RESULT_MATCH,      /* first matching address or 0 */
  AIR_MEM_RESULT_LENGTH
} AirMemoryResult;

typedef struct {
  uint8_t arity;
  uint8_t read_mask;          /* address operands, ordered a then b then c */
  uint8_t write_mask;         /* only a is currently a write address */
  uint8_t extent, result;
} AirMemoryContract;

static inline AirMemoryKind air_memory_kind(AirOp op, int aux) {
  (void)aux;
  switch (op) {
  case AIR_MEMCPY_SMALL: return AIR_MEM_COPY_SNAPSHOT;
  case AIR_MEMSET_SMALL: return AIR_MEM_FILL_BYTE;
  case AIR_MEMCMP_SMALL: return AIR_MEM_COMPARE_DIFFERENT;
  case AIR_MEMCHR: return AIR_MEM_FIND_BYTE;
  case AIR_STRLEN: return AIR_MEM_LENGTH_NUL;
  default: return AIR_MEM_KIND_NONE;
  }
}

static inline const AirMemoryContract *air_memory_contract(AirOp op, int aux) {
  static const AirMemoryContract specs[AIR_MEM_KIND_COUNT] = {
    [AIR_MEM_COPY_SNAPSHOT] = {2,2,1,AIR_MEM_EXTENT_FIXED,AIR_MEM_RESULT_DST},
    [AIR_MEM_FILL_BYTE] = {1,0,1,AIR_MEM_EXTENT_FIXED,AIR_MEM_RESULT_DST},
    [AIR_MEM_COMPARE_DIFFERENT] = {2,3,0,AIR_MEM_EXTENT_FIXED,AIR_MEM_RESULT_DIFFERENT},
    [AIR_MEM_FIND_BYTE] = {3,1,0,AIR_MEM_EXTENT_BOUNDED,AIR_MEM_RESULT_MATCH},
    [AIR_MEM_LENGTH_NUL] = {1,1,0,AIR_MEM_EXTENT_NUL,AIR_MEM_RESULT_LENGTH}
  };
  AirMemoryKind kind=air_memory_kind(op, aux);
  return kind==AIR_MEM_KIND_NONE ? NULL : &specs[kind];
}

static inline int air_memory_writes(AirOp op, int aux) {
  const AirMemoryContract *spec = air_memory_contract(op, aux);
  return spec && spec->write_mask;
}

/* Dynamic searches have only an upper bound or a sentinel. Neither grants
 * permission to read the entire range. Reject them in fixed-footprint proofs. */
static inline unsigned air_memory_fixed_size(const AirValue *v,
                                               const AirMemoryContract *spec) {
  return spec && spec->extent==AIR_MEM_EXTENT_FIXED &&
         v->imm && v->imm<=128u ? (unsigned)v->imm : 0;
}
