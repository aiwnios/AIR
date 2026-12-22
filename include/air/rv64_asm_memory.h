/* Checked RV64 GPR load/store storage with signed base displacements.
 * A caller owns symbol lookup and supplies a displacement, not a PC/target. */
#ifndef AIR_RV64_ASM_MEMORY_H
#define AIR_RV64_ASM_MEMORY_H
#include <stdbool.h>
#include "risc64_bits.h"

enum { AIR_RV64_ASM_MEM_SIZE=4 };
typedef enum {
  AIR_RV64_MEM_NONE, AIR_RV64_MEM_I12, AIR_RV64_MEM_S12
} AirRv64AsmMemKind;
typedef enum {
  AIR_RV64_MEM_OK, AIR_RV64_MEM_INVALID, AIR_RV64_MEM_RANGE
} AirRv64AsmMemStatus;
typedef struct {
  uint32_t word;
  unsigned size;
  AirRv64AsmMemKind fixup;
} AirRv64AsmMem;

static inline bool air_rv64_mem_funct3(AirRv64AsmMemKind kind,unsigned f3) {
  return (kind==AIR_RV64_MEM_I12 && f3<=6) || (kind==AIR_RV64_MEM_S12 && f3<=3);
}

static inline bool air_rv64_mem_delta_fits(int64_t delta) {
  return delta>=-2048 && delta<=2047;
}

static inline AirRv64AsmMemStatus air_rv64_mem_emit(AirRv64AsmMemKind kind,unsigned f3,
                                                   unsigned reg,unsigned base,int64_t delta,
                                                   bool symbolic,AirRv64AsmMem *out) {
  if (!out || !air_rv64_mem_funct3(kind,f3) || reg>31 || base>31 || (symbolic && delta))
    return AIR_RV64_MEM_INVALID;
  if (!air_rv64_mem_delta_fits(delta)) return AIR_RV64_MEM_RANGE;
  uint32_t word=kind==AIR_RV64_MEM_I12 ? rv_i(0x03u|(f3<<12),reg,base,delta)
                                      : rv_s(0x23u|(f3<<12),base,reg,delta);
  *out=(AirRv64AsmMem){word,AIR_RV64_ASM_MEM_SIZE,symbolic?kind:AIR_RV64_MEM_NONE};
  return AIR_RV64_MEM_OK;
}

/* Return only an exact encoded word. A caller can keep its own byte storage
 * and endian adapter. A failed operation does not mutate the output. */
static inline AirRv64AsmMemStatus air_rv64_mem_fixup(uint32_t word,unsigned size,
                                                    AirRv64AsmMemKind kind,int64_t delta,
                                                    uint32_t *out) {
  unsigned f3=(word>>12)&7u;
  if (!out || size!=AIR_RV64_ASM_MEM_SIZE || !air_rv64_mem_funct3(kind,f3) ||
      (word&127u)!=(kind==AIR_RV64_MEM_I12?0x03u:0x23u))
    return AIR_RV64_MEM_INVALID;
  if (!air_rv64_mem_delta_fits(delta)) return AIR_RV64_MEM_RANGE;
  unsigned base=(word>>15)&31u;
  *out=kind==AIR_RV64_MEM_I12 ? rv_i(0x03u|(f3<<12),(word>>7)&31u,base,delta)
                             : rv_s(0x23u|(f3<<12),base,(word>>20)&31u,delta);
  return AIR_RV64_MEM_OK;
}
#endif
