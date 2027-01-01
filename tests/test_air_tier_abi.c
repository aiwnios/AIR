/* ABI descriptor, init and accessor contracts for the public tier records. */
#undef NDEBUG
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "air/air.h"
#include "air/tier.h"

/* The record prefixes frozen when AirTierAbi was introduced. They must equal
 * the descriptor offsets forever: adding or reordering a field before the
 * descriptor is an ABI break, and these asserts catch it at build time. */
typedef struct {
  uint32_t t0_threshold;
  uint32_t t1_threshold;
  uint32_t t2_threshold;
  int t1_sched_mode;
  int t2_sched_mode;
  int t3_sched_mode;
  const char *name;
  uint8_t enable_t3;
  uint8_t direct_patch;
  void *volatile *dispatch_slot;
  uint8_t skip_t1;
  int enable_live_pgo;
  AirPgoProfile *pgo_profile;
  uint8_t disable_unroll;
  AirUnrollCaps unroll_caps;
  uint8_t disable_slp;
  AirSlpCaps slp_caps;
  const AirSlpCertificate *slp_certificate;
  AirUnrollCaps t3_unroll_caps;
  AirSlpCaps t3_slp_caps;
  const AirSlpCertificate *t3_slp_certificate;
  uint8_t disable_jump_thread;
  uint8_t disable_remat;
  AirTierTelemetry *telemetry;
} AirTierConfigV0;

typedef struct {
  void *ctx;
  AirTierAllocCodeFn alloc_code;
  AirTierFreeCodeFn free_code;
  AirTierFlushCodeFn flush_code;
  AirTierPatchRelocsFn patch_relocs;
  AirTierInlineFn inline_fn;
  AirTierSlpFn slp_fn;
  AirTierRewriteFn jump_thread_fn;
  AirTierRewriteFn remat_fn;
  AirTierOnPromoteFn on_promote;
} AirTierHostV0;

_Static_assert(sizeof(AirTierConfigV0) == AIR_TIER_CONFIG_ABI_OFFSET,
               "AirTierConfig prefix moved: the ABI descriptor offset is frozen");
_Static_assert(sizeof(AirTierHostV0) == AIR_TIER_HOST_ABI_OFFSET,
               "AirTierHost prefix moved: the ABI descriptor offset is frozen");
_Static_assert(offsetof(AirTierConfig, abi) == AIR_TIER_CONFIG_ABI_OFFSET,
               "AirTierConfig descriptor is not at its frozen offset");
_Static_assert(offsetof(AirTierHost, abi) == AIR_TIER_HOST_ABI_OFFSET,
               "AirTierHost descriptor is not at its frozen offset");

typedef struct {
  unsigned allocs;
  unsigned frees;
} AbiHostState;

static void *abi_alloc(void *ctx, size_t size, size_t align,
                       uint8_t **rw_out, void **exec_out) {
  AbiHostState *st = (AbiHostState *)ctx;
  void *memory = NULL;
  (void)align;
  assert(posix_memalign(&memory, 64, size ? size : 64) == 0);
  memset(memory, 0, size ? size : 64);
  st->allocs++;
  *rw_out = (uint8_t *)memory;
  *exec_out = memory;
  return memory;
}

static void abi_free(void *ctx, void *handle) {
  AbiHostState *st = (AbiHostState *)ctx;
  st->frees++;
  free(handle);
}

static void abi_flush(void *ctx, uint8_t *rw, void *exec, size_t size) {
  (void)ctx;
  (void)rw;
  (void)exec;
  (void)size;
}

static AirFunction tiny_function(AirValue *values, AirBlock *blocks) {
  values[0] = (AirValue){.op = AIR_IMM, .type = AIR_I64, .imm = 7};
  blocks[0] = (AirBlock){.start = 0, .end = 1, .exit = AIR_RET, .result = 0};
  AirFunction f = {
    .v = values, .nv = 1, .vcap = 1,
    .block = blocks, .nb = 1, .bcap = 1,
  };
  return f;
}

static AirTierHost test_host(AbiHostState *st) {
  AirTierHost host;
  air_tier_host_init(&host);
  air_tier_host_set_ctx(&host, st);
  air_tier_host_set_alloc_code(&host, abi_alloc);
  air_tier_host_set_free_code(&host, abi_free);
  air_tier_host_set_flush_code(&host, abi_flush);
  return host;
}

/* init() adds no non-zero default: every field before the descriptor stays
 * zero, i.e. the meaning of a zero-initialized record is unchanged. */
static void test_init_matches_zero_defaults(void) {
  AirTierConfig cfg;
  air_tier_config_init(&cfg);
  AirTierConfig zero = {0};
  assert(cfg.abi.size == (uint32_t)air_tier_config_size());
  assert(cfg.abi.version == AIR_TIER_ABI_VERSION);
  assert(memcmp(&cfg, &zero, AIR_TIER_CONFIG_ABI_OFFSET) == 0);

  AirTierHost host;
  air_tier_host_init(&host);
  AirTierHost host_zero = {0};
  assert(host.abi.size == (uint32_t)air_tier_host_size());
  assert(host.abi.version == AIR_TIER_ABI_VERSION);
  assert(memcmp(&host, &host_zero, AIR_TIER_HOST_ABI_OFFSET) == 0);
}

static void test_accessors_roundtrip(void) {
  AirTierConfig cfg;
  air_tier_config_init(&cfg);
  AirUnrollCaps unroll = {.max_trip = 3, .max_growth_values = 11,
                          .max_growth_blocks = 5};
  AirSlpCaps slp = {.max_growth_values = 13, .max_growth_blocks = 0,
                    .max_widenings = 2};
  air_tier_config_set_t0_threshold(&cfg, 7);
  air_tier_config_set_t1_threshold(&cfg, 8);
  air_tier_config_set_t2_threshold(&cfg, 9);
  air_tier_config_set_name(&cfg, "abi");
  air_tier_config_set_direct_patch(&cfg, 1);
  air_tier_config_set_enable_live_pgo(&cfg, -1);
  air_tier_config_set_unroll_caps(&cfg, unroll);
  air_tier_config_set_slp_caps(&cfg, slp);
  air_tier_config_set_vectorize_loops(&cfg, -1);
  air_tier_config_set_vectorize_unroll(&cfg, 3);
  air_tier_config_set_vectorize_max_values(&cfg, 96);
  assert(cfg.t0_threshold == 7 && cfg.t1_threshold == 8 && cfg.t2_threshold == 9);
  assert(strcmp(cfg.name, "abi") == 0);
  assert(cfg.direct_patch == 1 && cfg.enable_live_pgo == -1);
  assert(cfg.unroll_caps.max_trip == 3 && cfg.unroll_caps.max_growth_values == 11);
  assert(cfg.slp_caps.max_widenings == 2);
  assert(cfg.vectorize_loops == -1 && cfg.vectorize_unroll == 3 &&
         cfg.vectorize_max_values == 96);

  AirTierHost host;
  air_tier_host_init(&host);
  air_tier_host_set_alloc_code(&host, abi_alloc);
  air_tier_host_set_free_code(&host, abi_free);
  assert(host.alloc_code == abi_alloc && host.free_code == abi_free);

  /* A NULL record is a no-op, not a crash. */
  air_tier_config_set_t0_threshold(NULL, 1);
  air_tier_host_set_ctx(NULL, NULL);
}

static void test_zero_config_compiles_with_defaults(void) {
  AirValue values[1];
  AirBlock blocks[1];
  AirFunction f = tiny_function(values, blocks);
  AbiHostState st = {0};
  AirTierHost host = test_host(&st);
  AirTierConfig cfg = {0}; /* deliberately not initialized */
  AirCompileError err = {0};
  AirTierEntry *te = air_tier_compile_ex(AIR_TARGET_X64_SYSV, &f, NULL, 0,
                                         &cfg, sizeof cfg, &host, sizeof host,
                                         &err);
  assert(te != NULL);
  assert(air_tier_entry_level(te) == 0);
  air_tier_entry_free(te);
  assert(st.allocs == st.frees);
}

static void test_init_config_compiles(void) {
  AirValue values[1];
  AirBlock blocks[1];
  AirFunction f = tiny_function(values, blocks);
  AbiHostState st = {0};
  AirTierHost host = test_host(&st);
  AirTierConfig cfg;
  air_tier_config_init(&cfg);
  AirCompileError err = {0};
  AirTierEntry *te = air_tier_compile_ex(AIR_TARGET_X64_SYSV, &f, NULL, 0,
                                         &cfg, sizeof cfg, &host, sizeof host,
                                         &err);
  assert(te != NULL);
  air_tier_entry_free(te);
  assert(st.allocs == st.frees);
}

static void test_rejects_bad_descriptor(void) {
  AirValue values[1];
  AirBlock blocks[1];
  AirFunction f = tiny_function(values, blocks);
  AbiHostState st = {0};
  AirTierHost host = test_host(&st);
  AirTierConfig cfg;
  AirCompileError err = {0};

  air_tier_config_init(&cfg);
  cfg.abi.version = AIR_TIER_ABI_VERSION + 1;
  assert(air_tier_compile_ex(AIR_TARGET_X64_SYSV, &f, NULL, 0, &cfg,
                             sizeof cfg, &host, sizeof host, &err) == NULL);
  assert(err.message != NULL);

  air_tier_config_init(&cfg);
  cfg.abi.size = (uint32_t)sizeof cfg + 8;
  err = (AirCompileError){0};
  assert(air_tier_compile_ex(AIR_TARGET_X64_SYSV, &f, NULL, 0, &cfg,
                             sizeof cfg, &host, sizeof host, &err) == NULL);
  assert(err.message != NULL);

  air_tier_config_init(&cfg);
  cfg.abi.size = 4;
  err = (AirCompileError){0};
  assert(air_tier_compile_ex(AIR_TARGET_X64_SYSV, &f, NULL, 0, &cfg,
                             sizeof cfg, &host, sizeof host, &err) == NULL);
  assert(err.message != NULL);

  /* No entry was allocated before the descriptor was rejected. */
  assert(st.allocs == 0);
}

/* Passing only the original prefix sizes is exactly air_tier_compile(). */
static void test_legacy_prefix_sizes(void) {
  AirValue values[1];
  AirBlock blocks[1];
  AirFunction f = tiny_function(values, blocks);
  AbiHostState st = {0};
  AirTierConfig cfg = {0};
  AirTierHost host = {
    .ctx = &st,
    .alloc_code = abi_alloc,
    .free_code = abi_free,
    .flush_code = abi_flush,
  };
  AirCompileError err = {0};
  AirTierEntry *te = air_tier_compile_ex(AIR_TARGET_X64_SYSV, &f, NULL, 0,
                                         &cfg, AIR_TIER_CONFIG_ABI_OFFSET,
                                         &host, AIR_TIER_HOST_ABI_OFFSET, &err);
  assert(te != NULL);
  air_tier_entry_free(te);
  assert(st.allocs == st.frees);
}

/* Short records are read field by field: a size that stops inside the record
 * keeps the remaining fields at their defaults instead of reading past it. */
static void test_short_records_keep_defaults(void) {
  AirValue values[1];
  AirBlock blocks[1];
  AirFunction f = tiny_function(values, blocks);
  AbiHostState st = {0};
  AirTierHost host = test_host(&st);
  AirTierConfig cfg;
  air_tier_config_init(&cfg);
  cfg.t0_threshold = 3;
  AirCompileError err = {0};
  AirTierEntry *te = air_tier_compile_ex(AIR_TARGET_X64_SYSV, &f, NULL, 0,
                                         &cfg, sizeof cfg.t0_threshold,
                                         &host, AIR_TIER_HOST_ABI_OFFSET, &err);
  assert(te != NULL);
  air_tier_entry_free(te);
  assert(st.allocs == st.frees);
}

static void test_missing_required_host_callback(void) {
  AirValue values[1];
  AirBlock blocks[1];
  AirFunction f = tiny_function(values, blocks);
  AirTierHost host;
  air_tier_host_init(&host);
  AirCompileError err = {0};
  assert(air_tier_compile_ex(AIR_TARGET_X64_SYSV, &f, NULL, 0, NULL, 0,
                             &host, sizeof host, &err) == NULL);
  assert(err.message != NULL);
}

static void test_x64_ra_tail_policy(void) {
  AirValue values[1]; AirBlock blocks[1];
  AirFunction f=tiny_function(values,blocks);
  AbiHostState st={0}; AirTierHost host=test_host(&st);
  AirTierConfig cfg;memset(&cfg,0xA5,sizeof cfg);
  void (*init_fn)(AirTierConfig*)=&air_tier_config_init;
  init_fn(&cfg);
  assert(cfg.abi.size==sizeof cfg&&!cfg.x64_ra_policy_tiers);
  memset(&cfg,0xA5,sizeof cfg);
  air_tier_config_init_ex(&cfg,sizeof cfg);
  assert(cfg.abi.size==sizeof cfg&&!cfg.x64_ra_policy_tiers);
  air_tier_config_set_x64_ra_policy_tiers(&cfg,AIR_TIER_X64_RA_AT(1,AIR_X64_RA_LEAF_LINEAR));
  assert(cfg.x64_ra_policy_tiers==AIR_TIER_X64_RA_AT(1,AIR_X64_RA_LEAF_LINEAR));
  air_tier_config_set_x64_ra_policy_tiers(&cfg,AIR_TIER_X64_RA_AT(1,AIR_X64_RA_LEAF_CHEAP)|AIR_TIER_X64_RA_AT(2,AIR_X64_RA_AUCTION));
  assert(cfg.x64_ra_policy_tiers==(AIR_TIER_X64_RA_AT(1,AIR_X64_RA_LEAF_CHEAP)|AIR_TIER_X64_RA_AT(2,AIR_X64_RA_AUCTION)));
  /* The new aligned tail starts past any old caller's record. */
  cfg.abi.size=(uint32_t)offsetof(AirTierConfig,x64_ra_policy_tiers);
  cfg.x64_ra_policy_tiers=UINT64_MAX; /* must not be read with declared old extent */
  AirTierEntry *te=air_tier_compile_ex(AIR_TARGET_X64_SYSV,&f,NULL,0,&cfg,
      offsetof(AirTierConfig,x64_ra_policy_tiers),&host,sizeof host,NULL);
  assert(te);air_tier_entry_free(te);
  /* A dynamic old caller can allocate the newer byte count but still use
   * the legacy initializer/descriptor; its uninitialized tail is ignored. */
  te=air_tier_compile_ex(AIR_TARGET_X64_SYSV,&f,NULL,0,&cfg,sizeof cfg,&host,sizeof host,NULL);
  assert(te);air_tier_entry_free(te);
  air_tier_config_init(&cfg);cfg.x64_ra_policy_tiers=1u; /* tier 0 invalid */
  assert(!air_tier_compile_ex(AIR_TARGET_X64_SYSV,&f,NULL,0,&cfg,sizeof cfg,&host,sizeof host,NULL));
  air_tier_config_init(&cfg);cfg.x64_ra_policy_tiers=UINT64_C(1)<<8;
  assert(!air_tier_compile_ex(AIR_TARGET_X64_SYSV,&f,NULL,0,&cfg,sizeof cfg,&host,sizeof host,NULL));
  air_tier_config_init(&cfg);cfg.x64_ra_policy_tiers=AIR_TIER_X64_RA_AT(1,AIR_X64_RA_LEAF_CHEAP);
  assert(!air_tier_compile_ex(AIR_TARGET_AARCH64,&f,NULL,0,&cfg,sizeof cfg,&host,sizeof host,NULL));
  assert(st.allocs==st.frees);
}

int main(void) {
  test_init_matches_zero_defaults();
  test_x64_ra_tail_policy();
  test_accessors_roundtrip();
  test_zero_config_compiles_with_defaults();
  test_init_config_compiles();
  test_rejects_bad_descriptor();
  test_legacy_prefix_sizes();
  test_short_records_keep_defaults();
  test_missing_required_host_callback();
  printf("test_air_tier_abi: all checks passed.\n");
  return 0;
}
