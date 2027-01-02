/* Shared raw readiness facts only. Producer ownership and finalized native
 * solver admission have different limits and are intentionally not conflated. */
#pragma once
#include "ir.h"

enum {
  AIR_READY_NO_FUNCTION = 1u << 0,
  AIR_READY_NOT_AOT = 1u << 1,
  AIR_READY_RAW_ASM = 1u << 2,
  AIR_READY_ABI_PROFILE = 1u << 3,
  AIR_READY_DEBUG = 1u << 4,
  AIR_READY_BLOCK_LIMIT = 1u << 5,
  AIR_READY_SLOT_LIMIT = 1u << 6,
  AIR_READY_VALUE_LIMIT = 1u << 7,
  AIR_READY_EMPTY_CFG = 1u << 8,
  AIR_READY_FIRST_PRODUCER_BIT = 9u,
  AIR_READY_MAX_SLOTS = 256u,
  AIR_READY_MAX_VALUES = 8192u,
  AIR_READY_NATIVE_MAX_BLOCKS = 1024u
};

static inline uint32_t air_ready_reject_if(uint32_t flag, int reject) {
  return flag & (0u - (uint32_t)(reject != 0));
}

static inline uint32_t air_ready_common_rejections(const AirFunction *f,
                                                     unsigned max_blocks) {
  if (!f) return AIR_READY_NO_FUNCTION;
  return air_ready_reject_if(AIR_READY_NOT_AOT, !f->is_aot)
       | air_ready_reject_if(AIR_READY_RAW_ASM, f->nasms != 0)
       | air_ready_reject_if(AIR_READY_ABI_PROFILE, f->abi_profile != NULL)
       | air_ready_reject_if(AIR_READY_DEBUG, f->x64_debug != NULL)
       | air_ready_reject_if(AIR_READY_BLOCK_LIMIT, f->nb > max_blocks)
       | air_ready_reject_if(AIR_READY_SLOT_LIMIT, f->nvars > AIR_READY_MAX_SLOTS)
       | air_ready_reject_if(AIR_READY_VALUE_LIMIT, f->nv > AIR_READY_MAX_VALUES);
}

static inline uint32_t air_ready_native_rejections(const AirFunction *f) {
  uint32_t reject = air_ready_common_rejections(f, AIR_READY_NATIVE_MAX_BLOCKS);
  if (!f) return reject;
  return reject | air_ready_reject_if(AIR_READY_EMPTY_CFG, f->nb == 0 || f->ssa_mode != 0);
}
