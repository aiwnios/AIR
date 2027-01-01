#ifndef AIR_C23_DRIVER_OPTIONS_H
#define AIR_C23_DRIVER_OPTIONS_H

#include <string.h>
#include "../include/air/abi_profile.h"
#include "../include/air/features.h"

/* ABI architecture, diagnostic name, canonical triple, accepted aliases. */
#define C23_TARGETS(X) \
  X(X86_64, "x86_64", "x86_64-unknown-linux-gnu", "x86_64-linux-gnu", "x86_64") \
  X(AARCH64, "AArch64", "aarch64-linux-gnu", "aarch64-unknown-linux-gnu", "aarch64-none-elf", "aarch64") \
  X(RV64, "RV64", "riscv64-linux-gnu", "riscv64-unknown-linux-gnu", "riscv64-none-elf", "riscv64") \
  X(S390X, "s390x", "s390x-linux-gnu", "s390x-unknown-linux-gnu", "s390x") \
  X(E2K, "E2K", "e2k-linux-gnu", "e2k-unknown-linux-gnu", "e2k") \
  X(AIRBC, "AIRBC", "airbc", "airbc-none") \
  X(WASM32, "wasm32", "wasm32-wasi", "wasm32-unknown-wasi", "wasm32") \
  X(WASM64, "wasm64", "wasm64-wasi", "wasm64-unknown-wasi", "wasm64")

typedef struct {
  AirAbiArch arch;
  const char *name, *triple, *aliases[4];
} C23Target;

static const C23Target c23_targets[] = {
#define TARGET(arch, name, triple, ...) [AIR_ARCH_##arch] = {AIR_ARCH_##arch, name, triple, {__VA_ARGS__, NULL}},
  C23_TARGETS(TARGET)
#undef TARGET
};

static inline const C23Target *c23_target(const char *spelling) {
  for (size_t i = 0; i < sizeof(c23_targets)/sizeof(*c23_targets); ++i) {
    const C23Target *t = &c23_targets[i];
    if (!strcmp(spelling, t->triple)) return t;
    for (size_t j = 0; t->aliases[j]; ++j)
      if (!strcmp(spelling, t->aliases[j])) return t;
  }
  return NULL;
}

/* One policy spelling shared by the native driver and embedded frontend. */
static inline int c23_x64_ra_policy(const char *s) {
  if(!strcmp(s,"default"))return AIR_X64_RA_DEFAULT;
  if(!strcmp(s,"auction"))return AIR_X64_RA_AUCTION;
  if(!strcmp(s,"leaf-linear"))return AIR_X64_RA_LEAF_LINEAR;
  if(!strcmp(s,"leaf-cheap"))return AIR_X64_RA_LEAF_CHEAP;
  return -1;
}

#define C23_X64_SELECTORS(X) \
  X("graph-leaf-remat", AIR_X64_SELECT_GRAPH_LEAF_REMAT) \
  X("label-mask", AIR_X64_SELECT_LABEL_MASK) \
  X("pair-tile", AIR_X64_SELECT_PAIR_TILE) \
  X("pair-keep-x", AIR_X64_SELECT_PAIR_KEEP_X)

/* Forwarded as written. The third column distinguishes explicit disable
   from the default for options with three states. */
#define C23_FRONTEND_TOGGLES(X) \
  X("c-private-scalar-snapshot", private_scalar_snapshot, false) \
  X("c-sroa-snapshot", sroa_snapshot, false) \
  X("c-private-copy-loop", private_copy_loop, false) \
  X("c-direct-risc-frame-offsets", direct_risc_frame_offsets, 0) \
  X("loop-idioms", loop_idioms, 0) \
  X("source-heat-hints", source_heat_hints, false) \
  X("unroll-jam", unroll_jam, false) \
  X("loop-vectorize", loop_vectorize, 0) \
  X("frame-slp", frame_slp, -1) \
  X("strict-aliasing", air_strict_aliasing, -1) \
  X("tbaa", scalar_tbaa, 0) \
  X("vector-aa", vector_aa, 0) \
  X("lowbits-operands", lowbits_operands, false) \
  X("rotate-idioms", rotate_idioms, 0) \
  X("inline-constant-dispatch", inline_constant_dispatch, false) \
  X("tail-framed-locals", tail_framed_locals, false) \
  X("tail-handler-homes", tail_handler_homes, false) \
  X("tail-word-forward", tail_word_forward, false) \
  X("logical-value-chains", logical_value_chains, false) \
  X("tail-once-blocks", tail_once_blocks, false) \
  X("private-record-copy", private_record_copy, false) \
  X("bitfield-span-loads", bitfield_span_loads, false) \
  X("dead-entry-homes", dead_entry_homes, false) \
  X("sroa-small-partitions", sroa_small_partitions, false) \
  X("record-select-inline", record_select_inline, false) \
  X("large-dispatch-leaves", large_dispatch_leaves, false) \
  X("inline-branchy", inline_branchy, 0) \
  X("icache-align16", cir_options.x64_icache_selective16, false) \
  X("icache-align16-cold-entry", cir_options.x64_icache_cold16, false) \
  X("vplan-early-canonicalize", vplan_early_canonicalize, 0) \
  X("vplan-paired-reduce", vplan_paired_reduce, 0) \
  X("distinct-unreachable", distinct_unreachable, 0) \
  X("inline-proven-callbacks", inline_proven_callbacks, 0) \
  X("c-inline-residency", inline_residency, 0) \
  X("c-inner-mem2reg", inner_mem2reg, false) \
  X("cross-ssa", cross_ssa, 0) \
  X("cross-alloc", cross_alloc, 0) \
  X("cross-simd", cross_simd, 0) \
  X("cross-loop-loans", cross_loop_loans, 0) \
  X("regional-split", regional_split, 0) \
  X("cross-snapshots", cir_options.cross_snapshots, false) \
  X("cross-direct-exports", cir_options.cross_direct_exports, false) \
  X("cross-edge-transfers", cross_edge_transfers, 0) \
  X("dominated-facts", dominated_facts, false) \
  X("loop-forward", loop_forward, false) \
  X("abi-transfer", abi_transfer, false) \
  X("compact-wide-div", compact_wide_div, false) \
  X("x64-void-return", x64_void_return, false) \
  X("x64-scalar-fp-mem", x64_scalar_fp_mem, 0) \
  X("ssa-fp-constants", ssa_fp_constants, false) \
  X("x64-zext32", x64_zext32, false) \
  X("x64-narrow-store-load", x64_narrow_store_load, false) \
  X("x64-bucket-layout", x64_bucket_layout, false) \
  X("sched-hazard-cert", sched_hazard_cert, false) \
  X("graph-labels", graph_labels, false) \
  X("fixed-memory-builtins", fixed_memory_builtins, false) \
  X("freestanding-memory", freestanding_memory, false) \
  X("graph-regalloc", graph_regalloc, 0) \
  X("call-affinity", call_affinity, false) \
  X("c-block-provenance", block_provenance, -1) \
  X("x64-frame-chain", x64_frame_chain, -1) \
  X("c-direct-scalar-homes", direct_scalar_homes, -1) \
  X("c-large-dispatch", large_dispatch_slots, -1) \
  X("c-dispatch-homes", cir_options.dispatch_homes, false) \
  X("var-home-reuse", var_home_reuse, -1) \
  X("retain-values", retain_values, false) \
  X("retain-exports", retain_exports, false) \
  X("direct-scalar", direct_scalar, false) \
  X("direct-locals", direct_locals, 0) \
  X("vector-ssa", vector_ssa, 0) \
  X("cuda-coproc", cuda_coproc, 0)

/* The driver forwards only the final setting, in this order. PAIR has
   driver and frontend fields, ON enables a CirOptions field of the same name. */
#define C23_DRIVER_OPTIONS(PAIR, ON) \
  PAIR("c-scoped-mem2reg", scoped_mem2reg, scoped_mem2reg, -1) \
  PAIR("global-ssa", shared_ssa, shared_ssa, -1) \
  PAIR("licm", shared_licm, shared_licm, -1) \
  PAIR("multi-address", air_multi_address, air_multi_address, -1) \
  PAIR("remat", air_remat, air_remat, -1) \
  PAIR("cfg-thread", air_cfg_thread, air_cfg_thread, -1) \
  ON("cmov", air_cmov) \
  ON("local-slots", air_local_slots) \
  ON("shared-epilogue", air_shared_epilogue) \
  PAIR("cfg-cleanup", air_cfg_cleanup, air_cfg_cleanup, 0) \
  PAIR("icache-layout", air_icache_layout, air_icache_layout, -1) \
  PAIR("fn-layout", air_fn_layout, cir_options.air_fn_layout, false) \
  PAIR("indirect-mem2reg", indirect_mem2reg, indirect_mem2reg, -1) \
  PAIR("indirect-ssa", indirect_ssa, indirect_ssa, -1) \
  PAIR("label-sched", label_sched, label_sched, -1) \
  PAIR("label-combine", label_combine, label_combine, -1) \
  PAIR("indirect-sccp", indirect_sccp, indirect_sccp, -1) \
  PAIR("indirect-gvn", indirect_gvn, indirect_gvn, -1) \
  ON("opt-stats", opt_stats) \
  PAIR("global-regalloc", global_regalloc, global_regalloc, -1)

#endif
