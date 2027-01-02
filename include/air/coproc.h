/* Pluggable zero-copy compiler-coprocessor acceleration interface for AIR.
 *
 * Because AirFunction is a flat columnar IR (contiguous AirValue[], AirBlock[],
 * AirVar[], and uint64_t bitsets in host/unified memory with zero pointer
 * chasing), whole-CFG dataflow fixpoints, global SSA dominance-frontier phi
 * placement, interference-graph construction I = (ACT^T * ACT) > 0, and
 * multi-function batched compilation map directly to zero-copy matrix/tensor
 * and GPU/SIMT accelerators:
 *  - Default ENABLED on IBM z17 (s390x): on-chip Telum II AIU via raw NNPA
 *    (0xB93B) reading/writing cache-coherent L2/L3 unified memory with zero
 *    driver init overhead.
 *  - Default DISABLED (opt-in via `AIR_CUDA_COPROC=1` or `aircc --air-cuda-coproc`)
 *    on Linux x86-64 / AArch64 with NVIDIA GPU (`libcuda.so.1` weak symbols +
 *    C23 `#embed` PTX): discrete GPU `cuInit` latency is avoided on short CLI
 *    compiles while batch/opt-in compilation uses SIMT-1024 in-SRAM solvers.
 *  - External registration (`air_register_coproc_ops`): ROCm HIP, Apple Metal
 *    (`MTLStorageModeShared`), OpenCL `CL_MEM_USE_HOST_PTR`, or NPUs. */
#pragma once
#include "block_ir.h"
#include "s390x_nnpa_graph.h"
#include "cuda_coproc.h"
#include "cpu_coproc.h"
#include <stdint.h>

typedef struct {
  const char *name;
  /* Global backward liveness fixpoint across nw * 64 slots. Returns 1 if solved. */
  int (*slot_live)(const AirFunction *f, unsigned nw, unsigned max_passes,
                   const uint64_t *use, const uint64_t *def,
                   uint64_t *in, uint64_t *out, int *converged_out);
  /* Fused global backward liveness + boolean interference I = (ACT^T * ACT) > 0. */
  int (*liveness_and_interference)(uint64_t (*interf)[4], const AirFunction *f,
                                   const AirAllocation *a, unsigned ncheck);
  /* Multi-function batched liveness + interference (solves bcnt functions in 1 launch). */
  int (*batch_liveness_and_interference)(unsigned bcnt, uint64_t (**interfs)[4],
                                         const AirFunction *const *fns,
                                         const AirAllocation *const *allocs,
                                         const unsigned *nchecks);
  /* Generic monotone CSR boolean fixpoint X = GEN | ((CSR * X > 0) & ~KILL)
   * used by Global SSA pruned liveness + Iterated Dominance Frontier (DF+)! */
  int (*csr_fixpoint)(unsigned nb, unsigned nw, unsigned max_passes,
                      const uint32_t *csr_off, const uint32_t *csr_to,
                      const uint64_t *gen, const uint64_t *kill,
                      uint64_t *in, uint64_t *out, int *converged_out);
  /* Fused 4-stage Control-Flow Global SSA solver (`idom -> Dom -> DF_T ->
   * LiveIn -> EntryPrune -> Sparse IDF+ Pruned Phi`): solves `bcnt` functions
   * in 1 persistent launch without building dominance frontiers on the CPU! */
  int (*batch_ssa_phi_solve)(unsigned bcnt, uint64_t (**ssa_outs)[4],
                             const AirFunction *const *fns,
                             const uint16_t *const *idoms,
                             const unsigned *nvars_arr);
} AirCoprocOps;

/* Process-wide provider slot shared across all translation units (strong
 * definition in src/air.c; weak fallback lets header-only tests link without
 * libair while still merging to one global symbol across TUs). */
#if defined(AIR_COPROC_STRONG_SLOT)
const AirCoprocOps *air_coproc_registered_ops = NULL;
#elif defined(__GNUC__) || defined(__clang__)
__attribute__((weak)) const AirCoprocOps *air_coproc_registered_ops = NULL;
#else
extern const AirCoprocOps *air_coproc_registered_ops;
#endif

static inline const AirCoprocOps **air_coproc_ops_slot(void) {
  return &air_coproc_registered_ops;
}

static inline void air_register_coproc_ops(const AirCoprocOps *ops) {
  __atomic_store_n(&air_coproc_registered_ops, ops, __ATOMIC_RELEASE);
}

static inline const AirCoprocOps *air_get_cpu_simd_coproc_ops(void) {
  static const AirCoprocOps cpu_simd_ops = {
      "cpu-simd-256",
      air_cpu_coproc_slot_live,
      air_cpu_coproc_liveness_and_interference,
      air_cpu_coproc_batch_liveness_and_interference,
      air_cpu_coproc_csr_fixpoint,
      NULL,
  };
  return &cpu_simd_ops;
}

static inline const AirCoprocOps *air_get_coproc_ops(void) {
  const AirCoprocOps *ops = __atomic_load_n(&air_coproc_registered_ops, __ATOMIC_ACQUIRE);
  if (ops) return ops;
#if defined(__s390x__) && defined(__linux__)
  static const AirCoprocOps z17_nnpa_ops = {
      "ibm-z17-nnpa-aiu",
      air_s390x_nnpa_slot_live,
      air_s390x_nnpa_liveness_and_interference,
      air_s390x_nnpa_batch_liveness_and_interference,
      NULL,
      air_s390x_nnpa_batch_ssa_phi_solve,
  };
  if (air_s390x_nnpa_caps() != 0) return &z17_nnpa_ops;
#elif (defined(__x86_64__) || defined(__aarch64__)) && defined(__linux__) && !defined(__ANDROID__)
  static const AirCoprocOps cuda_ptx_ops = {
      "nvidia-cuda-ptx91-sm86",
      air_cuda_coproc_slot_live,
      air_cuda_coproc_liveness_and_interference,
      air_cuda_coproc_batch_liveness_and_interference,
      air_cuda_coproc_csr_fixpoint,
      air_cuda_coproc_batch_ssa_phi_solve,
  };
  if (air_cuda_coproc_available()) return &cuda_ptx_ops;
#endif
  return NULL;
}
