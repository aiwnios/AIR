#ifndef AIWN_HOLYC_ENCODE_X64_H
#define AIWN_HOLYC_ENCODE_X64_H
#include <stdint.h>

/* Fixed operands only, with no executable allocation or caller symbol table.
 * NULL/0 means a size query. A negative result leaves the output unchanged.
 * The HolyC opcode and return constants are declared in Src/KernelA.HH. */
/* Verified HolyC USE64 R64 MOV/LEA compatibility for based addresses.
 * An absent index is -1 with scale 1. No symbol or relocation is accepted. */
int64_t aiwn_holyc_x64_fixed_mem64(uint8_t *dst, int64_t capacity, const char *name,
                                   int64_t store, int64_t reg, int64_t base,
                                   int index, unsigned scale, int64_t displacement);
int64_t aiwn_holyc_x64_rr(uint8_t *dst, int64_t capacity, int64_t op,
                          int64_t width, int64_t reg, int64_t src);
int64_t aiwn_holyc_x64_ri(uint8_t *dst, int64_t capacity, int64_t op,
                          int64_t width, int64_t reg, uint64_t bits);
/* Single opaque target slot used by AsmBuf's own expression/fixup queue.
 * fixup is {offset, bytes, kind=1 (direct PC-relative), addend} with addend
 * relative to the field address. Size-only still returns the descriptor. */
/* Branch: condition 0..15, 16 JMP, 17 CALL. */
int64_t aiwn_holyc_x64_branch(uint8_t *dst, int64_t capacity, int64_t branch,
                             int64_t fixup[4]);
/* Explicit RIP-relative symbolic memory forms using AIR's typed encoder.
 * fixup is {offset, bytes=4, kind=1 (direct PC-relative), addend} with addend
 * equal to -(size - offset) for the placeholder symbol at displacement 0. */
enum {
  AIWN_X64_RIP_LEA = 0,
  AIWN_X64_RIP_LOAD = 1,
  AIWN_X64_RIP_STORE_REG = 2,
  AIWN_X64_RIP_STORE_IMM = 3,
};
int64_t aiwn_holyc_x64_rip_mem(uint8_t *dst, int64_t capacity, int64_t form,
                               int64_t width, uint64_t arg, int64_t fixup[4]);
#endif
