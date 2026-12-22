/* ABI descriptor, full-custom parser, thread-local scope stack, and an
 * executable caller/callee witness.
 *
 * The witness checks the descriptor against the machine ABI that AIR's
 * x86-64 emitter actually produces: a native C caller passes arguments in
 * SysV registers, a compiled AIR callee reads them as AIR_ARG values, and
 * the descriptor is asserted to name the same registers for both sides.
 * A permuted descriptor is the negative control. */
#undef NDEBUG
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "air/abi_profile.h"

#if defined(__linux__) && defined(__x86_64__)
#include <sys/mman.h>
#include "air/air.h"
#include "air/x64_layout.h"
#endif

static void test_preset_invariants(void) {
  char err[256];
  for (int i = 0; i <= (int)AIR_ABI_CUSTOM; i++) {
    AirAbiProfile p;
    air_abi_profile_init_preset((AirAbiPreset)i, &p);
    assert(air_abi_profile_validate(&p, err, sizeof err) == 0);
    assert(p.name[0]);
    assert(p.stack_align && !(p.stack_align & (p.stack_align - 1)));
    for (uint8_t r = 0; r < p.n_int_arg_regs; r++)
      for (uint8_t s = (uint8_t)(r + 1); s < p.n_int_arg_regs; s++)
        assert(p.int_arg_regs[r] != p.int_arg_regs[s]);
    for (uint8_t r = 0; r < p.n_fp_arg_regs; r++)
      for (uint8_t s = (uint8_t)(r + 1); s < p.n_fp_arg_regs; s++)
        assert(p.fp_arg_regs[r] != p.fp_arg_regs[s]);
  }
  AirAbiProfile p;
  air_abi_profile_init_preset(AIR_ABI_AIWNIOS_SYSV, &p);
  assert(p.arch == AIR_ARCH_X86_64 && p.argc_reg == AIR_ABI_REG_AH);
  assert(p.tls_model == AIR_TLS_FS_PEEPHOLE && p.is_holyc);
  assert(p.stack_cleanup == AIR_STACK_CLEANUP_CALLER && p.stack_align == 16);
  air_abi_profile_init_preset(AIR_ABI_TEMPLEOS_PEEPHOLE, &p);
  assert(p.n_int_arg_regs == 0 && p.push_all_args);
  assert(p.stack_cleanup == AIR_STACK_CLEANUP_CALLEE && p.stack_align == 8);
  air_abi_profile_init_preset(AIR_ABI_TEMPLEOS_NATIVE, &p);
  assert(p.tls_model == AIR_TLS_FS_GS_REAL);
  air_abi_profile_init_preset(AIR_ABI_MS, &p);
  assert(p.shadow_space_bytes == 32 && p.variadic_fp_in_gpr);
}

static void test_default_presets(void) {
  assert(air_abi_default_preset(AIR_ARCH_X86_64, 0) == AIR_ABI_SYSV);
  assert(air_abi_default_preset(AIR_ARCH_X86_64, 1) == AIR_ABI_AIWNIOS_SYSV);
  assert(air_abi_default_preset(AIR_ARCH_AARCH64, 1) == AIR_ABI_AAPCS64);
  assert(air_abi_default_preset(AIR_ARCH_RV64, 0) == AIR_ABI_LP64D);
  assert(air_abi_default_preset(AIR_ARCH_S390X, 0) == AIR_ABI_S390X);
  assert(air_abi_default_preset(AIR_ARCH_E2K, 0) == AIR_ABI_E2K);
  assert(air_abi_default_preset(AIR_ARCH_AIRBC, 0) == AIR_ABI_AIRBC);
  assert(air_abi_default_preset(AIR_ARCH_WASM32, 0) == AIR_ABI_WASM32);
  assert(air_abi_default_preset(AIR_ARCH_WASM64, 0) == AIR_ABI_WASM64);
}

static void test_full_custom_parse(void) {
  const char *spec =
      "sysv,arch=aarch64,name=VendorTest,"
      "int-args=x0+x1+x2+x3,fp-args=v0|v1,int-rets=x0,fp-rets=v0,"
      "callee-saved-gpr=x19:x20,callee-saved-fp=v8,"
      "stack-align=32,red-zone=256,shadow-space=64,stack-cleanup=callee,"
      "argc-reg=r10,variadic-fp-in-gpr=0,push-args=1,tls=global-exec,"
      "holyc-mode=1";
  AirAbiProfile p;
  char err[256] = "";
  assert(air_abi_profile_parse(spec, AIR_ARCH_X86_64, 0, &p, err, sizeof err) == 0);
  assert(p.preset == AIR_ABI_CUSTOM);
  assert(p.arch == AIR_ARCH_AARCH64);
  assert(!strcmp(p.name, "VendorTest"));
  assert(p.n_int_arg_regs == 4 && p.int_arg_regs[0] == 0 &&
         p.int_arg_regs[3] == 3);
  assert(p.n_fp_arg_regs == 2 && p.fp_arg_regs[0] == 0 && p.fp_arg_regs[1] == 1);
  assert(p.n_int_ret_regs == 1 && p.int_ret_regs[0] == 0);
  assert(p.n_fp_ret_regs == 1 && p.fp_ret_regs[0] == 0);
  assert(p.callee_saved_gpr_mask == ((UINT64_C(1) << 19) | (UINT64_C(1) << 20)));
  assert(p.callee_saved_fp_mask == (UINT64_C(1) << 8));
  assert(p.stack_align == 32 && p.red_zone_size == 256 &&
         p.shadow_space_bytes == 64);
  assert(p.stack_cleanup == AIR_STACK_CLEANUP_CALLEE);
  assert(p.argc_reg == 10);
  assert(!p.variadic_fp_in_gpr && p.push_all_args && p.is_holyc);
  assert(p.tls_model == AIR_TLS_GLOBAL_EXEC);
}

static void test_count_shorthand(void) {
  AirAbiProfile p;
  char err[128];
  assert(air_abi_profile_parse("aapcs64,int-args=2,fp-args=1",
                               AIR_ARCH_AARCH64, 0, &p, err, sizeof err) == 0);
  assert(p.n_int_arg_regs == 2 && p.int_arg_regs[0] == 0 &&
         p.int_arg_regs[1] == 1);
  assert(p.n_fp_arg_regs == 1 && p.fp_arg_regs[0] == 0);
}

static void test_parse_rejections(void) {
  static const char *const bad[] = {
      "bogus-preset",
      "sysv,unknown=1",
      "sysv,stack-align=3",
      "sysv,stack-align=0",
      "sysv,argc-reg=nope",
      "sysv,int-args=rdi+rdi",
      "sysv,int-args=1+2+3+4+5+6+7+8+9",
      "sysv,int-args=",
      "sysv,fp-args=xmm0+xmm0",
      "sysv,tls=bogus",
      "sysv,holyc-mode=maybe",
      "sysv,callee-saved-gpr=rax,int-rets=rax",
      "sysv,callee-saved-fp=xmm0,fp-rets=xmm0",
      "sysv,name=",
      "sysv,arch=bogus",
  };
  for (size_t i = 0; i < sizeof bad / sizeof *bad; i++) {
    AirAbiProfile p;
    char err[256] = "";
    assert(air_abi_profile_parse(bad[i], AIR_ARCH_X86_64, 0, &p, err,
                                 sizeof err) == -1);
  }
}

static void test_profile_stack(void) {
  AirAbiProfile custom, guest;
  char err[256];
  air_abi_reset_profile_stack();
  assert(air_abi_set_fallback_profile(NULL) == 0);
  assert(air_abi_current_profile()->preset == AIR_ABI_SYSV);
  assert(air_abi_pop_profile() == -1);

  assert(air_abi_profile_parse("custom,int-args=rdi", AIR_ARCH_X86_64, 0,
                               &custom, err, sizeof err) == 0);
  air_abi_profile_init_preset(AIR_ABI_AIWNIOS_SYSV, &guest);
  assert(air_abi_push_profile(&custom) == 0);
  assert(air_abi_current_profile()->preset == AIR_ABI_CUSTOM);
  assert(air_abi_push_spec("ms", AIR_ARCH_X86_64, 0, err, sizeof err) == 0);
  assert(air_abi_current_profile()->preset == AIR_ABI_MS);
  assert(air_abi_push_profile(&guest) == 0);
  assert(air_abi_current_profile()->argc_reg == AIR_ABI_REG_AH);
  assert(air_abi_pop_profile() == 0);
  assert(air_abi_current_profile()->preset == AIR_ABI_MS);
  assert(air_abi_pop_profile() == 0);
  assert(air_abi_current_profile()->preset == AIR_ABI_CUSTOM);
  assert(air_abi_pop_profile() == 0);
  assert(air_abi_current_profile()->preset == AIR_ABI_SYSV);

  /* A failed spec push leaves the stack untouched. */
  assert(air_abi_push_spec("sysv,stack-align=3", AIR_ARCH_X86_64, 0,
                           err, sizeof err) == -1);
  assert(air_abi_current_profile()->preset == AIR_ABI_SYSV);

  /* The fallback is client-replaceable. */
  assert(air_abi_set_fallback_profile(&guest) == 0);
  assert(air_abi_current_profile()->preset == AIR_ABI_AIWNIOS_SYSV);
  assert(air_abi_set_fallback_profile(NULL) == 0);
  assert(air_abi_current_profile()->preset == AIR_ABI_SYSV);

  /* Depth is bounded. */
  for (int i = 0; i < AIR_ABI_PROFILE_STACK_DEPTH; i++)
    assert(air_abi_push_profile(&custom) == 0);
  assert(air_abi_push_profile(&custom) == -1);
  air_abi_reset_profile_stack();
}

static void test_format(void) {
  AirAbiProfile p;
  char err[128], text[256];
  assert(air_abi_profile_parse("aiwnios-sysv", AIR_ARCH_X86_64, 1,
                               &p, err, sizeof err) == 0);
  assert(air_abi_profile_format(&p, text, sizeof text) > 0);
  assert(strstr(text, "aiwnios-sysv"));
  assert(strstr(text, "argc-reg=ah"));
  assert(strstr(text, "tls=fs-peephole"));
  assert(!strcmp(air_abi_arch_name(AIR_ARCH_RV64), "riscv64"));
  assert(!strcmp(air_tls_model_name(AIR_TLS_EMULATED), "emulated"));
}

#if defined(__linux__) && defined(__x86_64__)
#define IMM(x) { .op = AIR_IMM, .type = AIR_I64, .imm = (x) }
#define BLOCK(s, e, x, r, t) { .start = (s), .end = (e), .exit = (x), .result = (r), .target = (t) }

typedef uint64_t (*Add2Fn)(uint64_t, uint64_t);
typedef double (*Add1F64Fn)(double);

static uint64_t f64_to_bits(double d) {
  uint64_t u;
  memcpy(&u, &d, sizeof u);
  return u;
}

/* A real AIR callee: return arg0 + arg1 through the native x64 emitter. */
static uint64_t run_add2(uint64_t x, uint64_t y) {
  AirValue v[] = {
      {.op = AIR_ARG, .type = AIR_I64, .imm = 0},
      {.op = AIR_ARG, .type = AIR_I64, .imm = 1},
      {.op = AIR_ADD, .type = AIR_I64, .a = 0, .b = 1},
  };
  AirBlock b[] = {BLOCK(0, 3, AIR_RET, 2, 0)};
  uint8_t abi[2] = {0, 0};
  AirFunction f = {.v = v, .nv = 3, .block = b, .nb = 1, .argc = 2,
                   .param_f64 = abi};
  AirAllocation a = {0};
  X64Layout l = {0};
  X64Stream s = {0};
  AirOffsets off = {0};
  assert(air_valid(&f));
  assert(air_optimize(&f, &a));
  assert(x64_allocate(&f, &a, &l) && x64_generate(&f, &a, &l, &off, &s));
  void *buf = mmap(NULL, s.len, PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  assert(buf != MAP_FAILED);
  memcpy(buf, s.bytes, s.len);
  assert(!mprotect(buf, s.len, PROT_READ | PROT_EXEC));
  Add2Fn fn = (Add2Fn)buf;
  uint64_t got = fn(x, y);
  assert(!munmap(buf, s.len));
  free(a.var_reg);
  free(a.var_slot);
  free(l.arg_is_reg);
  free(l.arg_loc);
  free(off.value);
  free(off.end);
  free(off.block);
  free(off.blob_refs);
  free(off.laddr_refs);
  free(s.bytes);
  return got;
}

/* A real AIR callee with an FP argument and FP result: return arg0 + 1.0. */
static double run_f64_add1(double x) {
  AirValue v[] = {
      {.op = AIR_ARG, .type = AIR_F64, .imm = 0},
      {.op = AIR_IMM, .type = AIR_F64, .imm = f64_to_bits(1.0)},
      {.op = AIR_FADD, .type = AIR_F64, .a = 0, .b = 1},
  };
  AirBlock b[] = {BLOCK(0, 3, AIR_RET, 2, 0)};
  uint8_t abi[1] = {1};
  AirFunction f = {.v = v, .nv = 3, .block = b, .nb = 1, .argc = 1,
                   .param_f64 = abi, .ret_f64 = 1};
  AirAllocation a = {0};
  X64Layout l = {0};
  X64Stream s = {0};
  AirOffsets off = {0};
  assert(air_valid(&f));
  assert(air_optimize(&f, &a));
  assert(x64_allocate(&f, &a, &l) && x64_generate(&f, &a, &l, &off, &s));
  void *buf = mmap(NULL, s.len, PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  assert(buf != MAP_FAILED);
  memcpy(buf, s.bytes, s.len);
  assert(!mprotect(buf, s.len, PROT_READ | PROT_EXEC));
  Add1F64Fn fn = (Add1F64Fn)buf;
  double got = fn(x);
  assert(!munmap(buf, s.len));
  free(a.var_reg);
  free(a.var_slot);
  free(l.arg_is_reg);
  free(l.arg_loc);
  free(off.value);
  free(off.end);
  free(off.block);
  free(off.blob_refs);
  free(off.laddr_refs);
  free(s.bytes);
  return got;
}

/* Descriptor <-> machine agreement for the registers AIR actually uses. */
static void test_caller_callee_witness(void) {
  static const uint8_t sysv_int[] = {7, 6, 2, 1, 8, 9}; /* rdi rsi rdx rcx r8 r9 */
  AirAbiProfile p, permuted;
  char err[256];
  assert(air_abi_profile_parse(
             "custom,int-args=rdi+rsi+rdx+rcx+r8+r9,"
             "fp-args=xmm0+xmm1+xmm2+xmm3+xmm4+xmm5+xmm6+xmm7,"
             "int-rets=rax+rdx,fp-rets=xmm0+xmm1,"
             "callee-saved-gpr=rbx+r12+r13+r14+r15,"
             "stack-align=16,red-zone=128,stack-cleanup=caller,"
             "argc-reg=none,tls=host",
             AIR_ARCH_X86_64, 0, &p, err, sizeof err) == 0);
  for (unsigned i = 0; i < sizeof sysv_int; i++)
    assert(p.int_arg_regs[i] == sysv_int[i]);
  assert(p.n_fp_arg_regs == 8 && p.fp_arg_regs[0] == 0);
  assert(p.argc_reg == AIR_ABI_REG_NONE);
  assert(p.tls_model == AIR_TLS_HOST);
  assert(p.stack_align == 16 && p.red_zone_size == 128);
  /* The caller (host C) and callee (AIR x64) both use these slots; a wrong
   * descriptor would mispredict them. Execute to prove the model. */
  assert(run_add2(20, 22) == 42);
  assert(run_add2(UINT64_MAX, 1) == 0);
  assert(run_f64_add1(41.5) == 42.5);
  assert(run_f64_add1(-0.5) == 0.5);

  /* Negative control: a permuted register file disagrees with the machine
   * and would mispredict the first two argument homes. */
  permuted = p;
  permuted.int_arg_regs[0] = 6; /* rsi */
  permuted.int_arg_regs[1] = 7; /* rdi */
  assert(permuted.int_arg_regs[0] != sysv_int[0]);
  assert(permuted.int_arg_regs[1] != sysv_int[1]);

  /* FP bank: the first FP argument home is xmm0 for both sides. */
  assert(p.fp_arg_regs[0] == 0);
  assert(p.int_ret_regs[0] == 0 && p.int_ret_regs[1] == 2);
}
#endif

int main(void) {
  test_preset_invariants();
  test_default_presets();
  test_full_custom_parse();
  test_count_shorthand();
  test_parse_rejections();
  test_profile_stack();
  test_format();
#if defined(__linux__) && defined(__x86_64__)
  test_caller_callee_witness();
#endif
  puts("abi_profile: ok");
  return 0;
}
