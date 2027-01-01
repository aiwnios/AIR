/* Ready-queue admission policy. Module invariants are evaluated once, and
 * the function mask combines shared native facts with producer ownership. */
#pragma once
#include "cir.h"
#include "air/ready_admission.h"

enum {
  CIR_READY_MODULE_DISABLED = 1u << 0,
  CIR_READY_MODULE_TARGET = 1u << 1,
  CIR_READY_MODULE_NO_OPTIONS = 1u << 2,
  CIR_READY_MODULE_LAYOUT = 1u << 3,
  CIR_READY_MODULE_VERIFY = 1u << 4,
  CIR_READY_MODULE_FILE_ASM = 1u << 5,
  CIR_READY_MODULE_LTO = 1u << 6,
  CIR_READY_MODULE_VERBOSE = 1u << 7,
  CIR_READY_MODULE_STATS = 1u << 8,
  CIR_READY_MODULE_REPORT = 1u << 9,
  CIR_READY_MODULE_DEBUG = 1u << 10,
  CIR_READY_MODULE_PGO_GEN = 1u << 11,
  CIR_READY_MODULE_PGO_USE = 1u << 12,
  CIR_READY_MODULE_CROSS_TRACE = 1u << 13
};

static inline uint32_t cir_ready_module_rejections(bool requested,
    CirTarget target, const CirOptions *options, bool fn_layout,
    bool verify_placement, bool no_source_file_asm, bool lto,
    bool opt_report, bool cross_trace) {
  uint32_t reject =
      air_ready_reject_if(CIR_READY_MODULE_DISABLED, !requested)
    | air_ready_reject_if(CIR_READY_MODULE_TARGET, target != CIR_TARGET_X86_64)
    | air_ready_reject_if(CIR_READY_MODULE_LAYOUT, fn_layout)
    | air_ready_reject_if(CIR_READY_MODULE_VERIFY, verify_placement)
    | air_ready_reject_if(CIR_READY_MODULE_FILE_ASM, !no_source_file_asm)
    | air_ready_reject_if(CIR_READY_MODULE_LTO, lto)
    | air_ready_reject_if(CIR_READY_MODULE_REPORT, opt_report)
    | air_ready_reject_if(CIR_READY_MODULE_CROSS_TRACE, cross_trace);
  if (!options) return reject | CIR_READY_MODULE_NO_OPTIONS;
  return reject
    | air_ready_reject_if(CIR_READY_MODULE_VERBOSE, options->verbose_asm)
    | air_ready_reject_if(CIR_READY_MODULE_STATS, options->opt_stats)
    | air_ready_reject_if(CIR_READY_MODULE_DEBUG, options->debug_input != NULL)
    | air_ready_reject_if(CIR_READY_MODULE_PGO_GEN, options->pgo_gen_path != NULL)
    | air_ready_reject_if(CIR_READY_MODULE_PGO_USE, options->pgo_use_path != NULL);
}

enum {
  CIR_READY_QUEUE_DISABLED = 1u << AIR_READY_FIRST_PRODUCER_BIT,
  CIR_READY_ALREADY_COMPILED = 1u << 10,
  CIR_READY_MUSTTAIL = 1u << 11,
  CIR_READY_MS_ABI = 1u << 12,
  CIR_READY_PLACEMENT = 1u << 13,
  CIR_READY_STATS = 1u << 14,
  CIR_READY_REGLEAF = 1u << 15,
  CIR_READY_HAZARD = 1u << 16,
  CIR_READY_BLOCK_COUNTS = 1u << 17,
  CIR_READY_BRANCH_PROB = 1u << 18,
  CIR_READY_SOURCE_LIMIT = 1u << 19,
  CIR_READY_CALL_ARGS_LIMIT = 1u << 20,
  CIR_READY_SWITCH_CASES_LIMIT = 1u << 21,
  CIR_READY_HINT_OWNER = 1u << 22,
  CIR_READY_CFI_OWNER = 1u << 23,
  CIR_READY_NO_SOURCE = 1u << 24,
  CIR_READY_MAX_BLOCKS = 256u,
  CIR_READY_RESOURCE_LIMIT = 8192u
};

static inline uint32_t cir_ready_function_rejections(bool enabled, int compiled,
    const AirFunction *f, const CirFn *src, bool placement, bool regleaf,
    bool hazard, const AirSourceHints *owned_hints, const void *owned_context) {
  uint32_t reject = air_ready_common_rejections(f, CIR_READY_MAX_BLOCKS)
    | air_ready_reject_if(CIR_READY_QUEUE_DISABLED, !enabled)
    | air_ready_reject_if(CIR_READY_ALREADY_COMPILED, compiled)
    | air_ready_reject_if(CIR_READY_PLACEMENT, placement)
    | air_ready_reject_if(CIR_READY_REGLEAF, regleaf)
    | air_ready_reject_if(CIR_READY_HAZARD, hazard);
  if (!src) return reject | CIR_READY_NO_SOURCE;
  reject |= air_ready_reject_if(CIR_READY_MUSTTAIL, src->has_musttail)
          | air_ready_reject_if(CIR_READY_MS_ABI, src->ms_abi)
          | air_ready_reject_if(CIR_READY_SOURCE_LIMIT, src->next_id > CIR_READY_RESOURCE_LIMIT);
  if (!f) return reject;
  /* These pointer comparisons carry no dereference. The ownership exception
   * admits only inline self-references which cir_air explicitly rebinds. */
  return reject
    | air_ready_reject_if(CIR_READY_STATS, f->x64_opt_stats != NULL)
    | air_ready_reject_if(CIR_READY_BLOCK_COUNTS, f->block_counts != NULL)
    | air_ready_reject_if(CIR_READY_BRANCH_PROB, f->branch_prob != NULL)
    | air_ready_reject_if(CIR_READY_CALL_ARGS_LIMIT, f->ncall_args > CIR_READY_RESOURCE_LIMIT)
    | air_ready_reject_if(CIR_READY_SWITCH_CASES_LIMIT, f->nswitch_cases > CIR_READY_RESOURCE_LIMIT)
    | air_ready_reject_if(CIR_READY_HINT_OWNER, (f->source_hints != NULL) & (f->source_hints != owned_hints))
    | air_ready_reject_if(CIR_READY_CFI_OWNER, (f->x64_cfi != NULL) & (f->x64_cfi_context != owned_context));
}
