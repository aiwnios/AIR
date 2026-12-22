/* Normalized opcode selection only. Operand parsing, range checking and
 * actual instruction/fixup storage remain in their shared typed encoders. */
#ifndef AIR_RV64_OPCODE_TABLE_H
#define AIR_RV64_OPCODE_TABLE_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifndef AIR_EXPERIMENTAL_RV64_OPCODE_TABLE
#define AIR_EXPERIMENTAL_RV64_OPCODE_TABLE 1
#endif

typedef enum {
  AIR_RV64_TABLE_BRANCH=1, AIR_RV64_TABLE_JAL, AIR_RV64_TABLE_UPPER,
  AIR_RV64_TABLE_LOAD, AIR_RV64_TABLE_STORE,
  AIR_RV64_TABLE_RR, AIR_RV64_TABLE_RI, AIR_RV64_TABLE_JALR,
  AIR_RV64_TABLE_SHIFT, AIR_RV64_TABLE_SHIFT_WORD,
  AIR_RV64_TABLE_FP_RR, AIR_RV64_TABLE_FP_SQRT, AIR_RV64_TABLE_FP_D2
} AirRv64OpcodeShape;

typedef struct {
  char name[8];
  AirRv64OpcodeShape shape;
  uint32_t mask,match;
  bool standalone; /* The native guest dialect is wider than standalone. */
} AirRv64OpcodeRow;

static inline const AirRv64OpcodeRow *air_rv64_opcode_row(unsigned index) {
#if AIR_EXPERIMENTAL_RV64_OPCODE_TABLE
  static const AirRv64OpcodeRow table[]={
#include "generated/rv64_storage_opcodes.inc"
  };
  return index<sizeof table/sizeof table[0]?&table[index]:NULL;
#else
  (void)index;
  return NULL;
#endif
}

static inline bool air_rv64_opcode_name_equal(const char *s,const char *name) {
  while (*s && *name) {
    unsigned char c=(unsigned char)*s++;
    if (c>='a' && c<='z') c=(unsigned char)(c-'a'+'A');
    if (c!=(unsigned char)*name++) return false;
  }
  return !*s && !*name;
}

static inline const AirRv64OpcodeRow *air_rv64_opcode_lookup(const char *spelling) {
  if (!spelling) return NULL;
  const AirRv64OpcodeRow *row;
  for (unsigned i=0;(row=air_rv64_opcode_row(i));i++)
    if (air_rv64_opcode_name_equal(spelling,row->name)) return row;
  return NULL;
}
#endif
