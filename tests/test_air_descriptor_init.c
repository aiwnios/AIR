/* Descriptor initialization and field-domain validation.
 *
 * Regression for the bug class where a descriptor living in a heap-grown
 * array was only partially assigned: AirCall.sysv_ret_abi left as heap
 * garbage silently changed the return ABI. Every AIR descriptor now has a
 * zeroing init helper, and air_valid() rejects out-of-domain flag/enum
 * fields instead of trusting them.
 */
#undef NDEBUG
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "air/air.h"
#include "air/block_ir.h"
#include "air/block_sched.h"
#include "air/llvm_emit.h"
#include "air/pgo.h"
#include "air/tier.h"

static int all_zero(const void *p, size_t n) {
  const unsigned char *b = (const unsigned char *)p;
  for (size_t i = 0; i < n; i++)
    if (b[i]) return 0;
  return 1;
}

static void test_init_helpers(void) {
  AirCall call;
  memset(&call, 0xa5, sizeof call);
  air_call_init(&call);
  assert(all_zero(&call, sizeof call));

  AirRawAsm asm_blob;
  memset(&asm_blob, 0xa5, sizeof asm_blob);
  air_raw_asm_init(&asm_blob);
  assert(all_zero(&asm_blob, sizeof asm_blob));

  AirFunction fn;
  memset(&fn, 0xa5, sizeof fn);
  air_function_init(&fn);
  assert(all_zero(&fn, sizeof fn));

  AirLlvmOptions opts;
  memset(&opts, 0xa5, sizeof opts);
  air_llvm_options_init(&opts);
  assert(all_zero(&opts, sizeof opts));

  AirSchedTarget sched;
  memset(&sched, 0xa5, sizeof sched);
  air_sched_target_init(&sched);
  assert(all_zero(&sched, sizeof sched));

  AirPgoEntry pgo;
  memset(&pgo, 0xa5, sizeof pgo);
  air_pgo_entry_init(&pgo);
  assert(all_zero(&pgo, sizeof pgo));

  AirAbiProfile abi;
  memset(&abi, 0xa5, sizeof abi);
  air_abi_profile_init(&abi);
  assert(abi.argc_reg == AIR_ABI_REG_NONE);
  abi.argc_reg = 0;
  assert(all_zero(&abi, sizeof abi));
}

/* One minimal function fixture with room for two values, one block, one
 * variable, two calls, two call arguments and two parameters. */
typedef struct {
  AirValue v[4];
  AirBlock b[2];
  AirVar vars[1];
  AirCall calls[2];
  AirCallArg args[2];
  uint8_t pf[2];
  uint8_t pr[2];
  AirFunction f;
} Fx;

static void base(Fx *x) {
  memset(x, 0, sizeof *x);
  x->v[0] = (AirValue){.op = AIR_IMM, .type = AIR_U64, .imm = 1};
  x->b[0] = (AirBlock){.start = 0, .end = 1, .exit = AIR_RET, .result = 0};
  x->f.v = x->v;
  x->f.nv = 1;
  x->f.block = x->b;
  x->f.nb = 1;
}

static void check(Fx *x, int want, const char *what) {
  int got = air_valid(&x->f);
  if (got != want) fprintf(stderr, "air_valid=%d want %d: %s\n", got, want, what);
  assert(got == want);
}

/* A function whose single AIR_CALL references calls[0]. */
static void with_call(Fx *x, AirCall *c) {
  memset(x, 0, sizeof *x);
  x->v[0] = (AirValue){.op = AIR_IMM, .type = AIR_U64, .imm = 1};
  x->v[1] = (AirValue){.op = AIR_CALL, .type = AIR_U64, .aux = 0};
  x->b[0] = (AirBlock){.start = 0, .end = 2, .exit = AIR_RET, .result = 1};
  x->f.v = x->v;
  x->f.nv = 2;
  x->f.block = x->b;
  x->f.nb = 1;
  x->f.calls = c;
  x->f.ncalls = 1;
}

/* A function whose single AIR_RAW_ASM references asms[0]. */
static void with_asm(Fx *x, AirRawAsm *a) {
  memset(x, 0, sizeof *x);
  x->v[0] = (AirValue){.op = AIR_RAW_ASM, .type = AIR_U64, .aux = 0};
  x->b[0] = (AirBlock){.start = 0, .end = 1, .exit = AIR_RET, .result = 0};
  x->f.v = x->v;
  x->f.nv = 1;
  x->f.block = x->b;
  x->f.nb = 1;
  x->f.asms = a;
  x->f.nasms = 1;
}

#define CASE(what, stmt) \
  do { Fx x; base(&x); stmt; check(&x, 0, what); } while (0)

static void test_call_domains(void) {
  /* A malloc'd, never-written descriptor must be rejected, not interpreted. */
  {
    AirCall c;
    memset(&c, 0xa5, sizeof c);
    Fx x;
    with_call(&x, &c);
    check(&x, 0, "poisoned AirCall");
  }
#define CALL_CASE(what, stmt) \
  do { \
    AirCall c; \
    air_call_init(&c); \
    c.is_short = 1; \
    stmt; \
    Fx x; \
    with_call(&x, &c); \
    check(&x, 0, what); \
  } while (0)
  CALL_CASE("ret_f64=2", c.ret_f64 = 2);
  CALL_CASE("is_vararg=2", c.is_vararg = 2);
  CALL_CASE("is_short=3", c.is_short = 3);
  CALL_CASE("has_vargc_val=2", c.has_vargc_val = 2);
  CALL_CASE("frame_read_only=2", c.frame_read_only = 2);
  CALL_CASE("is_self_tail=2", c.is_self_tail = 2);
  CALL_CASE("is_sibling_tail=2", c.is_sibling_tail = 2);
  CALL_CASE("x64_skip_rax_setup=2", c.x64_skip_rax_setup = 2);
  CALL_CASE("x64_ms_abi=2", c.x64_ms_abi = 2);
  CALL_CASE("x64_tls_gd=2", c.x64_tls_gd = 2);
  CALL_CASE("sysv_ret_abi=99", c.sysv_ret_abi = 99);
  CALL_CASE("offset without abi", c.sysv_ret_offset = -8);
  CALL_CASE("vargc_imm=256", c.vargc_imm = 256);
  CALL_CASE("short_data_idx=-2", c.short_data_idx = -2);
  CALL_CASE("tls_gd_data_idx=-1", c.tls_gd_data_idx = -1);
#undef CALL_CASE

  /* Bound metadata of an unreferenced descriptor still feeds passes that
   * walk the whole calls array. */
  {
    AirCall c;
    air_call_init(&c);
    c.has_vargc_val = 1;
    c.vargc_val = 99;
    Fx x;
    base(&x);
    x.f.calls = &c;
    x.f.ncalls = 1;
    check(&x, 0, "unreferenced vargc_val out of range");
  }
  {
    AirCall c;
    air_call_init(&c);
    c.arg_start = 0;
    c.nargs = 3;
    Fx x;
    base(&x);
    x.f.calls = &c;
    x.f.ncalls = 1;
    check(&x, 0, "unreferenced nargs past call_args");
  }

  /* The initialized descriptor is accepted and the optional fields stay
   * meaningful when set together. */
  {
    AirCall c;
    air_call_init(&c);
    c.is_short = 1;
    c.short_data_idx = 0;
    c.has_vargc_val = 1;
    c.vargc_val = 0;
    c.is_vararg = 1;
    c.vararg_fixed = 0;
    Fx x;
    with_call(&x, &c);
    check(&x, 1, "initialized AirCall");
  }
}

static void test_raw_asm_domains(void) {
  uint8_t nop = 0x90;
  {
    AirRawAsm a = {.bytes = &nop, .len = 1};
    Fx x;
    with_asm(&x, &a);
    check(&x, 1, "plain raw asm");
  }
#define ASM_CASE(what, stmt) \
  do { \
    AirRawAsm a = {.bytes = &nop, .len = 1}; \
    stmt; \
    Fx x; \
    with_asm(&x, &a); \
    check(&x, 0, what); \
  } while (0)
  ASM_CASE("unknown contract", a.contract = AIR_ASM_CONTRACT_GPR_ONLY+1);
  ASM_CASE("GPR-only with FPR clobber", a.contract = AIR_ASM_CONTRACT_GPR_ONLY; a.fpr_clobbers = 1);
  ASM_CASE("GPR-only with FPR pin", a.contract = AIR_ASM_CONTRACT_GPR_ONLY; a.fpr_pinned = 1);
  ASM_CASE("GPR-only fragment", a.contract = AIR_ASM_CONTRACT_GPR_ONLY; a.x64_fragment = AIR_X64_FRAGMENT_ELF_LABEL);
  { AirRawAsm a = {.bytes = &nop, .len = 1, .contract = AIR_ASM_CONTRACT_GPR_ONLY};
    Fx x; with_asm(&x, &a); check(&x, 1, "verified GPR-only raw asm"); }
  /* An old binary may leave any value in the historic padding. Neither
   * legacy contract may reject or acquire the new positive proof. */
  for (unsigned contract = 0; contract <= AIR_ASM_CONTRACT_CHECKED; contract++) {
    AirRawAsm a = {.bytes = &nop, .len = 1, .contract = contract};
    size_t start = offsetof(AirRawAsm, flags_written) + sizeof a.flags_written;
    size_t end = offsetof(AirRawAsm, gpr_inputs);
    assert(start <= end);
    memset((unsigned char *)&a + start, 0xa5, end - start);
    assert(!air_raw_asm_gpr_only(&a));
    Fx x; with_asm(&x, &a); check(&x, 1, "legacy raw asm padding is ignored");
  }
  ASM_CASE("memory=4", a.memory = 4);
  ASM_CASE("x64_fragment=99", a.x64_fragment = 99);
#undef ASM_CASE
}

static void test_function_domains(void) {
  CASE("function ret_f64=2", x.f.ret_f64 = 2);
  CASE("function is_vararg=2", x.f.is_vararg = 2);
  CASE("function is_aot=2", x.f.is_aot = 2);
  CASE("function enable_unroll=2", x.f.enable_unroll = 2);
  CASE("function skip_verify=2", x.f.skip_verify = 2);
  const unsigned proven = AIR_X64_OPT_ICACHE_LAYOUT | AIR_X64_OPT_ICACHE_ELF_ENTRY;
  CASE("empty x64 entry contract", x.f.x64_opt_flags = proven);
  CASE("unaligned x64 entry contract",
       do { x.f.x64_opt_flags = proven; x.f.x64_icache_entry_align = 3; } while (0));
  CASE("out-of-range x64 entry contract",
       do { x.f.x64_opt_flags = proven; x.f.x64_icache_entry_align = 128; } while (0));
  CASE("x64 entry contract without layout",
       do { x.f.x64_opt_flags = AIR_X64_OPT_ICACHE_ELF_ENTRY;
            x.f.x64_icache_entry_align = 16; } while (0));
  CASE("selective16 without ELF entry",
       x.f.x64_opt_flags = AIR_X64_OPT_ICACHE_LAYOUT | AIR_X64_OPT_ICACHE_SELECTIVE16);
  CASE("selective16 with 32B entry",
       do { x.f.x64_opt_flags = proven | AIR_X64_OPT_ICACHE_SELECTIVE16;
            x.f.x64_icache_entry_align = 32; } while (0));
  CASE("switch layout without ELF entry",
       x.f.x64_opt_flags = AIR_X64_OPT_ICACHE_LAYOUT | AIR_X64_OPT_ICACHE_SWITCH);
  CASE("cold16 without selective16",
       do { x.f.x64_opt_flags = proven | AIR_X64_OPT_ICACHE_COLD16;
            x.f.x64_icache_entry_align = 16; } while (0));
  CASE("function x64_select bit 128", x.f.x64_select = 128);
  CASE("function target_features unknown bit",
       x.f.target_features = (uint32_t)(AIR_FEATURE_KNOWN_MASK + 1u));
  CASE("function x64_opt_flags bit 20", x.f.x64_opt_flags = 1u << 20);
  { Fx x; base(&x); x.f.is_aot=1; x.f.x64_opt_flags=AIR_X64_OPT_AGGRESSIVE_AOT; assert(air_valid(&x.f)); }
  /* Optimization IDs are checked before indexing/shifting. Marked and
   * explicitly empty are distinct from unmarked legacy descriptors. */
  { Fx x; base(&x); x.f.features.words[0]=UINT64_MAX;
    check(&x,1,"unmarked features ignored");
    assert(!air_function_feature_enabled(&x.f,AIR_OPT_FEATURE_CROSS_SSA));
    x.f.x64_opt_flags=AIR_OPT_FEATURES|AIR_X64_OPT_AGGRESSIVE_AOT;
    check(&x,0,"marked features invalid bits");
    AirFeatures features={0};
    _Static_assert(AIR_OPT_FEATURE_X64_SCALAR_FP_MEM == 37, "stable scalar FP feature ID");
    for (unsigned id=0;id<AIR_OPT_FEATURE_COUNT;id++) {
      assert(air_features_set(&features,(AirOptFeatureId)id,1));
      assert(air_features_test(&features,(AirOptFeatureId)id));
    }
    assert(air_features_valid(&features));
    AirFeatures save=features;
    assert(!air_features_set(&features,(AirOptFeatureId)-1,1));
    assert(!air_features_set(&features,AIR_OPT_FEATURE_COUNT,1));
    assert(!air_features_set(&features,(AirOptFeatureId)64,1));
    assert(!air_features_test(&features,(AirOptFeatureId)64));
    assert(!memcmp(&features,&save,sizeof features));
    assert(air_features_set(&features,AIR_OPT_FEATURE_CROSS_SIMD,0));
    assert(!air_features_test(&features,AIR_OPT_FEATURE_CROSS_SIMD));
    air_function_set_features(&x.f,features);
    check(&x,1,"marked features policy");
    assert(air_function_feature_enabled(&x.f,AIR_OPT_FEATURE_CROSS_SSA));
    assert(!air_function_feature_enabled(&x.f,AIR_OPT_FEATURE_CROSS_SIMD));
    x.f.x64_opt_flags|=AIR_OPT_CROSS_SNAPSHOTS;
    x.f.x64_icache_tuning=(AirX64IcacheTuning){4,0};
    check(&x,0,"marked malformed I-cache alignment");
    x.f.x64_icache_tuning=(AirX64IcacheTuning){6,65};
    check(&x,0,"marked malformed I-cache bias");
    x.f.x64_icache_tuning=(AirX64IcacheTuning){6,63};
    check(&x,1,"tagged numeric tuning does not require active layout");
    AirFunction copy={0}; assert(air_function_clone(&x.f,&copy));
    assert(!(copy.x64_opt_flags&(AIR_OPT_FEATURES|AIR_OPT_CROSS_SNAPSHOTS)));
    /* Preserve the legacy aggressive request; current JIT tiers set it
       independently of the resolved native producer feature record. */
    assert(copy.x64_opt_flags&AIR_X64_OPT_AGGRESSIVE_AOT);
    for (unsigned i=0;i<AIR_OPT_FEATURE_WORDS;i++) assert(!copy.features.words[i]);
    assert(!copy.x64_icache_tuning.align_plus1 && !copy.x64_icache_tuning.pad);
    air_function_restore_trial_features(&copy,&x.f);
    assert(air_function_feature_enabled(&copy,AIR_OPT_FEATURE_ICACHE_TUNING));
    assert(copy.x64_icache_tuning.align_plus1==6&&copy.x64_icache_tuning.pad==63);
    air_function_free(&copy);
    x.f.x64_icache_tuning=(AirX64IcacheTuning){0xff,0xff};
    air_function_set_features(&x.f,(AirFeatures){0});
    assert(x.f.x64_opt_flags & AIR_OPT_FEATURES);
    check(&x,1,"explicit empty features policy");
    x.f.x64_opt_flags|=AIR_X64_OPT_VECTOR_SSA;
    x.f.x64_select=AIR_X64_SELECT_PAIR_KEEP_X|AIR_X64_SELECT_PAIR_TILE;
    assert(!air_function_vector_ssa_enabled(&x.f));
    assert(!air_function_pair_keep_x_enabled(&x.f));
    assert(!air_function_pair_tile_enabled(&x.f));
    x.f.x64_opt_flags&=~(uint32_t)AIR_OPT_FEATURES;
    assert(air_function_vector_ssa_enabled(&x.f));
    assert(air_function_pair_keep_x_enabled(&x.f));
    assert(air_function_pair_tile_enabled(&x.f));
    x.f.x64_opt_flags&=~(uint32_t)AIR_X64_OPT_VECTOR_SSA;x.f.x64_select=0;
    AirFeatures typed={0};
    air_features_set(&typed,AIR_OPT_FEATURE_VECTOR_SSA,1);
    air_features_set(&typed,AIR_OPT_FEATURE_KEEP_X,1);
    air_features_set(&typed,AIR_OPT_FEATURE_STRIPE_TILE,1);
    air_function_set_features(&x.f,typed);
    assert(air_function_vector_ssa_enabled(&x.f));
    assert(air_function_pair_keep_x_enabled(&x.f));
    assert(air_function_pair_tile_enabled(&x.f));
    assert(!air_function_feature_or_legacy(&x.f,AIR_OPT_FEATURE_COUNT,1));
  }
  CASE("function npins=33", x.f.npins = 33);
  CASE("function pin_regs=32", do { x.f.npins = 1; x.f.pin_regs[0] = 32; } while (0));
  CASE("function frame_size=-1", x.f.frame_size = -1);
  CASE("function e2k page offset", x.f.e2k_code_page_offset = 4096);
  CASE("function callcap<ncalls", do { x.f.calls = x.calls; x.f.callcap = 1; x.f.ncalls = 2; } while (0));
  CASE("function vars type", do { x.f.vars = x.vars; x.f.nvars = 1; x.vars[0].type = AIR_TYPE_COUNT; } while (0));
  CASE("function param_f64", do { x.f.param_f64 = x.pf; x.f.argc = 1; x.pf[0] = 3; } while (0));
  CASE("function param_restrict", do { x.f.param_f64 = x.pf; x.f.param_restrict = x.pr; x.f.argc = 1; x.pr[0] = 2; } while (0));
  CASE("function missing v", do { x.f.v = NULL; x.f.nv = 1; } while (0));
  CASE("function missing block", do { x.f.block = NULL; x.f.nb = 1; } while (0));
  CASE("function missing vars", x.f.nvars = 1);
  CASE("function missing calls", x.f.ncalls = 1);
  CASE("function missing call_args", x.f.ncall_args = 1);
  CASE("function missing asms", x.f.nasms = 1);
  CASE("function missing hazard certs", x.f.ncir_hazard_certs = 1);
  CASE("function sysv_ret_abi=99", x.f.sysv_ret_abi = 99);
}

static void test_abi_profile_shape(void) {
  AirAbiProfile p;
  air_abi_profile_init(&p);
  assert(air_abi_profile_shape_valid(&p));
  p.arch = 99;
  assert(!air_abi_profile_shape_valid(&p));
  p.arch = AIR_ARCH_X86_64;
  p.n_int_arg_regs = AIR_ABI_MAX_ARG_REGS + 1;
  assert(!air_abi_profile_shape_valid(&p));
  p.n_int_arg_regs = 1;
  p.int_arg_regs[0] = 64;
  assert(!air_abi_profile_shape_valid(&p));
  p.int_arg_regs[0] = 0;
  p.argc_reg = -2;
  assert(!air_abi_profile_shape_valid(&p));
  p.argc_reg = AIR_ABI_REG_NONE;
  p.stack_align = 3;
  assert(!air_abi_profile_shape_valid(&p));
  p.stack_align = 16;
  assert(air_abi_profile_shape_valid(&p));

  unsigned depth = air_abi_profile_depth();
  p.n_fp_arg_regs = AIR_ABI_MAX_ARG_REGS + 1;
  assert(air_abi_push_profile(&p) == -1);
  assert(air_abi_profile_depth() == depth);
  p.n_fp_arg_regs = 0;
  assert(air_abi_push_profile(&p) == 0);
  assert(air_abi_pop_profile() == 0);
}

static void test_sched_target_domains(void) {
  AirSchedTarget t;
  air_sched_target_init(&t);
  assert(!air_sched_target_valid(&t));
  t = air_sched_target_default(AIR_TARGET_X64_SYSV);
  assert(air_sched_target_valid(&t));
  t.prefer_latency = 2;
  assert(!air_sched_target_valid(&t));
  t = air_sched_target_default(AIR_TARGET_X64_SYSV);
  t.nhazard_certs = 1;
  assert(!air_sched_target_valid(&t));

  Fx x;
  base(&x);
  t = air_sched_target_default(AIR_TARGET_X64_SYSV);
  t.issue_width = 0;
  assert(!air_schedule_with_target(&x.f, NULL, &t, AIR_SCHED_MODE_FAST, NULL));
}

static void test_llvm_options_domains(void) {
  Fx x;
  base(&x);
  AirLlvmOptions opts;
  air_llvm_options_init(&opts);
  opts.fn_name = "f";
  opts.is_internal = 2;
  char *text = NULL;
  size_t len = 0;
  const char *err = air_emit_llvm_fn_str(&text, &len, &x.f, &opts, NULL);
  assert(err && strstr(err, "invalid LLVM option flag"));
  assert(!text && !len);
  opts.is_internal = 0;
  err = air_emit_llvm_fn_str(&text, &len, &x.f, &opts, NULL);
  assert(!err && text && len);
  free(text);
}

typedef struct { unsigned allocs, frees; } HostState;

static void *host_alloc(void *ctx, size_t size, size_t align, uint8_t **rw_out,
                        void **exec_out) {
  HostState *st = (HostState *)ctx;
  void *memory = NULL;
  (void)align;
  if (posix_memalign(&memory, 64, size ? size : 64)) return NULL;
  memset(memory, 0, size ? size : 64);
  st->allocs++;
  *rw_out = (uint8_t *)memory;
  *exec_out = memory;
  return memory;
}

static void host_free(void *ctx, void *handle) {
  HostState *st = (HostState *)ctx;
  st->frees++;
  free(handle);
}

static void host_flush(void *ctx, uint8_t *rw, void *exec, size_t size) {
  (void)ctx; (void)rw; (void)exec; (void)size;
}

static void test_tier_config_domains(void) {
  HostState st = {0};
  AirTierHost host;
  air_tier_host_init(&host);
  air_tier_host_set_ctx(&host, &st);
  air_tier_host_set_alloc_code(&host, host_alloc);
  air_tier_host_set_free_code(&host, host_free);
  air_tier_host_set_flush_code(&host, host_flush);

  Fx x;
  base(&x);
  AirTierConfig cfg;
  air_tier_config_init(&cfg);
  AirCompileError err = {0};
  AirTierEntry *te = air_tier_compile(AIR_TARGET_X64_SYSV, &x.f, NULL, 0, &cfg, &host, &err);
  assert(te && !err.message);
  air_tier_entry_free(te);

  air_tier_config_init(&cfg);
  cfg.enable_t3 = 2;
  err = (AirCompileError){0};
  assert(!air_tier_compile(AIR_TARGET_X64_SYSV, &x.f, NULL, 0, &cfg, &host, &err));
  assert(err.message && strstr(err.message, "not 0 or 1"));

  air_tier_config_init(&cfg);
  cfg.t1_sched_mode = AIR_SCHED_MODE_EGRAPH + 1;
  err = (AirCompileError){0};
  assert(!air_tier_compile(AIR_TARGET_X64_SYSV, &x.f, NULL, 0, &cfg, &host, &err));
  assert(err.message && strstr(err.message, "scheduler mode"));
  assert(st.frees >= 1);
}

int main(void) {
  test_init_helpers();
  test_call_domains();
  test_raw_asm_domains();
  test_function_domains();
  test_abi_profile_shape();
  test_sched_target_domains();
  test_llvm_options_domains();
  test_tier_config_domains();
  puts("air_descriptor_init: ok");
  return 0;
}
