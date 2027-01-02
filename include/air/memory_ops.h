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
  AIR_MEM_COPY_FORWARD,      /* overlapping forward byte propagation (e.g. IBM Z MVC) */
  AIR_MEM_COMPARE_LEX,       /* unsigned lexicographic comparison (<0, 0, >0), NOT bool */
  AIR_MEM_KIND_COUNT
} AirMemoryKind;

typedef enum {
  AIR_MEM_EXTENT_FIXED,      /* imm, 1..128 bytes (or 0 => dynamic c length) */
  AIR_MEM_EXTENT_BOUNDED,    /* c, at most count; stop at first match */
  AIR_MEM_EXTENT_NUL         /* stop at first NUL, no explicit count */
} AirMemoryExtent;

typedef enum {
  AIR_MEM_RESULT_DST,
  AIR_MEM_RESULT_DIFFERENT,  /* 0 equal, 1 unequal; NOT lexicographic */
  AIR_MEM_RESULT_MATCH,      /* first matching address or 0 */
  AIR_MEM_RESULT_LENGTH,
  AIR_MEM_RESULT_ORDERING    /* signed <0, 0, >0 lexicographic byte order */
} AirMemoryResult;

typedef struct {
  uint8_t arity;
  uint8_t read_mask;          /* address operands, ordered a then b then c */
  uint8_t write_mask;         /* only a is currently a write address */
  uint8_t extent, result;
} AirMemoryContract;

/* Fixed byte-memory kind occupies aux[15:8]; only fill has an
 * immediate byte in aux[7:0]. Dynamic scans retain their own opcodes. */
static inline int air_memory_aux(AirMemoryKind kind, unsigned byte) {
  return ((unsigned)kind << 8) | (kind == AIR_MEM_FILL_BYTE ? byte & 255u : 0);
}

/* Exact packed predicate on valid nodes; no short-circuit chain or
 * load from an unrelated descriptor. */
static inline int air_memory_is(AirOp op, int aux, AirMemoryKind kind) {
  return ((unsigned)op == AIR_MEMORY) &
         (((unsigned)aux >> 8) == (unsigned)kind);
}

/* Verify before admitting untrusted text/IR. Never infer a kind from
 * a truncated or reserved aux value. */
static inline int air_memory_mode_valid(int aux) {
  unsigned mode = (unsigned)aux >> 8;
  int ok_kind = ((mode >= AIR_MEM_COPY_SNAPSHOT) & (mode <= AIR_MEM_COMPARE_DIFFERENT)) |
                (mode == AIR_MEM_COPY_FORWARD) | (mode == AIR_MEM_COMPARE_LEX);
  return ok_kind & ((mode == AIR_MEM_FILL_BYTE) | (((unsigned)aux & 255u) == 0));
}

static inline unsigned air_memory_fill_byte(int aux) { return (unsigned)aux & 255u; }

static inline AirMemoryKind air_memory_kind(AirOp op, int aux) {
  switch (op) {
  case AIR_MEMORY: return air_memory_mode_valid(aux) ?
      (AirMemoryKind)((unsigned)aux >> 8) : AIR_MEM_KIND_NONE;
  case AIR_MEMCHR: return AIR_MEM_FIND_BYTE;
  case AIR_STRLEN: return AIR_MEM_LENGTH_NUL;
  default: return AIR_MEM_KIND_NONE;
  }
}

static inline const AirMemoryContract *air_memory_contract(AirOp op, int aux) {
  static const AirMemoryContract specs[AIR_MEM_KIND_COUNT] = {
    [AIR_MEM_COPY_SNAPSHOT]     = {2,2,1,AIR_MEM_EXTENT_FIXED,AIR_MEM_RESULT_DST},
    [AIR_MEM_FILL_BYTE]         = {1,0,1,AIR_MEM_EXTENT_FIXED,AIR_MEM_RESULT_DST},
    [AIR_MEM_COMPARE_DIFFERENT] = {2,3,0,AIR_MEM_EXTENT_FIXED,AIR_MEM_RESULT_DIFFERENT},
    [AIR_MEM_FIND_BYTE]         = {3,1,0,AIR_MEM_EXTENT_BOUNDED,AIR_MEM_RESULT_MATCH},
    [AIR_MEM_LENGTH_NUL]        = {1,1,0,AIR_MEM_EXTENT_NUL,AIR_MEM_RESULT_LENGTH},
    [AIR_MEM_COPY_FORWARD]      = {2,2,1,AIR_MEM_EXTENT_FIXED,AIR_MEM_RESULT_DST},
    [AIR_MEM_COMPARE_LEX]       = {2,3,0,AIR_MEM_EXTENT_FIXED,AIR_MEM_RESULT_ORDERING}
  };
  AirMemoryKind kind=air_memory_kind(op, aux);
  return kind==AIR_MEM_KIND_NONE ? NULL : &specs[kind];
}

/* Valid-node write predicate; admission checks mode/payload first. */
static inline int air_memory_writes(AirOp op, int aux) {
  unsigned kind = (unsigned)aux >> 8;
  return ((unsigned)op == AIR_MEMORY) &
         ((kind == AIR_MEM_COPY_SNAPSHOT) | (kind == AIR_MEM_FILL_BYTE) |
          (kind == AIR_MEM_COPY_FORWARD));
}

/* Dynamic searches have only an upper bound or a sentinel. Neither grants
 * permission to read the entire range. Reject them in fixed-footprint proofs. */
static inline unsigned air_memory_fixed_size(const AirValue *v,
                                               const AirMemoryContract *spec) {
  return spec && spec->extent==AIR_MEM_EXTENT_FIXED &&
         v->imm && v->imm<=128u ? (unsigned)v->imm : 0;
}
