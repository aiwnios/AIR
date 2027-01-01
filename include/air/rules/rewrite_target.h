/* Canonical C optimizer rules. Inventory: docs/optimizer-rules.tsv. */
#ifndef AIR_REWRITE_TARGET_H
#define AIR_REWRITE_TARGET_H

#include <stdint.h>
#include <limits.h>
#include "air/risc64_bits.h"

/* x64_add_imm_lea: semantic target decision; cost and availability stay in the backend. */
static inline int air_x64_target_x64_add_imm_lea(uint64_t imm) {
  return imm != 0 && (int64_t)imm >= INT32_MIN && (int64_t)imm <= INT32_MAX;
}
/* x64_sub_imm_lea: semantic target decision; cost and availability stay in the backend. */
static inline int air_x64_target_x64_sub_imm_lea(uint64_t imm) {
  return imm != 0 && imm != (uint64_t)INT32_MIN &&
         (int64_t)imm >= INT32_MIN && (int64_t)imm <= INT32_MAX;
}
/* x64_add_reg_lea: semantic target decision; cost and availability stay in the backend. */
static inline int air_x64_target_x64_add_reg_lea(uint64_t width) {
  return width == 32 || width == 64;
}
/* x64_cmp_zero_test: semantic target decision; cost and availability stay in the backend. */
static inline int air_x64_target_x64_cmp_zero_test(uint64_t rhs) {
  return rhs == 0;
}
/* x64_store_immediate: semantic target decision; cost and availability stay in the backend. */
static inline int air_x64_target_x64_store_immediate(uint64_t width, uint64_t value) {
  return (width <= 2 || value != 0) &&
         (width != 8 || value == (uint64_t)(int64_t)(int32_t)value);
}
/* a64_shift_imm: semantic target decision; cost and availability stay in the backend. */
static inline int air_a64_target_a64_shift_imm(uint64_t imm) {
  return (imm & 63) != 0;
}
/* a64_add_sub_imm: semantic target decision; cost and availability stay in the backend. */
static inline int air_a64_target_a64_add_sub_imm(uint64_t imm) {
  return imm < 4096 || ((imm & 0xfff) == 0 && (imm >> 12) < 4096);
}
/* a64_logic_imm: semantic target decision; cost and availability stay in the backend. */
static inline int air_a64_target_a64_logic_imm(uint64_t imm) {
  uint32_t enc;
  return arm_encode_bitmask(imm, &enc);
}
/* a64_test_bit: semantic target decision; cost and availability stay in the backend. */
static inline int air_a64_target_a64_test_bit(uint64_t mask) {
  return mask != 0 && (mask & (mask - 1)) == 0;
}
/* rv64_shift_imm: semantic target decision; cost and availability stay in the backend. */
static inline int air_rv64_target_rv64_shift_imm(uint64_t imm) {
  return (imm & 63) != 0;
}
/* rv64_andi_mask: semantic target decision; cost and availability stay in the backend. */
static inline int air_rv64_target_rv64_andi_mask(uint64_t imm) {
  return (int64_t)imm >= -2048 && (int64_t)imm <= 2047;
}
/* rv64_addi_offset: semantic target decision; cost and availability stay in the backend. */
static inline int air_rv64_target_rv64_addi_offset(uint64_t imm) {
  return (int64_t)imm >= -2048 && (int64_t)imm <= 2047;
}
/* rv64_mul_short: semantic target decision; cost and availability stay in the backend. */
static inline int air_rv64_target_rv64_mul_short(uint64_t imm) {
  return imm == 3 || imm == 5 || imm == 9;
}
/* a64_cmp_imm: semantic target decision; cost and availability stay in the backend. */
static inline int air_a64_target_a64_cmp_imm(uint64_t imm) {
  return imm < 4096 || ((imm & 0xfff) == 0 && (imm >> 12) < 4096);
}
/* s390x_shift_imm: semantic target decision; cost and availability stay in the backend. */
static inline int air_s390x_target_s390x_shift_imm(uint64_t imm) {
  return (imm & 63) != 0;
}
/* s390x_add_imm16: semantic target decision; cost and availability stay in the backend. */
static inline int air_s390x_target_s390x_add_imm16(uint64_t imm) {
  return (int64_t)imm >= -32768 && (int64_t)imm <= 32767;
}
/* s390x_add_imm32: semantic target decision; cost and availability stay in the backend. */
static inline int air_s390x_target_s390x_add_imm32(uint64_t imm) {
  return (int64_t)imm >= INT32_MIN && (int64_t)imm <= INT32_MAX;
}
/* s390x_address_disp20: semantic target decision; cost and availability stay in the backend. */
static inline int air_s390x_target_s390x_address_disp20(uint64_t imm) {
  return (int64_t)imm >= -524288 && (int64_t)imm <= 524287;
}
/* e2k_commute_immediate: semantic target decision; cost and availability stay in the backend. */
static inline int air_e2k_target_e2k_commute_immediate(uint64_t imm) {
  return imm >= 32;
}
/* e2k_invert_compare: semantic target decision; cost and availability stay in the backend. */
static inline int air_e2k_target_e2k_invert_compare(uint64_t imm) {
  return imm >= 32;
}
/* e2k_strength_reduce_power: semantic target decision; cost and availability stay in the backend. */
static inline int air_e2k_target_e2k_strength_reduce_power(uint64_t imm) {
  return imm && (imm & (imm - 1)) == 0;
}
#endif
