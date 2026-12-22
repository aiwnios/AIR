/* ABI profile consumption in the shared AArch64/RV64 backend. */
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#undef NDEBUG
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "air/air.h"
#include "air/risc64_layout.h"

#if defined(__linux__)
#include <sys/wait.h>
#include <unistd.h>
#endif

#define BLOCK(s, e, x, r, t) { .start = (s), .end = (e), .exit = (x), .result = (r), .target = (t) }

static void witness_fill(AirValue v[6], AirBlock b[1], AirFunction *f,
                         uint8_t pf[1]) {
  v[0] = (AirValue){.op = AIR_ARG, .type = AIR_I64, .imm = 0};
  v[1] = (AirValue){.op = AIR_FRAME_ADDR, .type = AIR_I64, .imm = (uint64_t)-8};
  v[2] = (AirValue){.op = AIR_IMM, .type = AIR_I64, .imm = 5};
  v[3] = (AirValue){.op = AIR_STORE, .type = AIR_I64, .a = 1, .b = 2, .aux = 8};
  v[4] = (AirValue){.op = AIR_LOAD, .type = AIR_I64, .a = 1, .aux = 8};
  v[5] = (AirValue){.op = AIR_ADD, .type = AIR_I64, .a = 0, .b = 4};
  b[0] = (AirBlock){.start = 0, .end = 6, .result = 5, .exit = AIR_RET};
  pf[0] = 0;
  *f = (AirFunction){.v = v, .nv = 6, .block = b, .nb = 1,
                     .param_f64 = pf, .argc = 1, .frame_size = 16};
}

static AirAbiProfile parse_or_die(const char *spec, AirAbiArch arch) {
  AirAbiProfile p;
  char err[256] = "";
  assert(air_abi_profile_parse(spec, arch, 0, &p, err, sizeof err) == 0);
  return p;
}

/* Native default and explicit native preset must emit identical objects, and
 * a custom preset must move the argument/result registers. */
static void test_native_identity_and_custom(AirTarget target, AirAbiArch arch,
                                           const char *preset,
                                           const char *custom_spec) {
  AirValue v[6];
  AirBlock b[1];
  uint8_t pf[1];
  AirFunction f;
  AirCompileError e = {0};

  witness_fill(v, b, &f, pf);
  AirMachineCode native = {0};
  assert(air_compile_detailed(target, &f, &native, NULL, &e));

  AirAbiProfile z;
  air_abi_profile_init_preset(arch == AIR_ARCH_RV64 ? AIR_ABI_LP64D : AIR_ABI_AAPCS64, &z);
  witness_fill(v, b, &f, pf);
  f.abi_profile = &z;
  AirMachineCode explicit_z = {0};
  assert(air_compile_detailed(target, &f, &explicit_z, NULL, &e));
  assert(explicit_z.size == native.size &&
         !memcmp(explicit_z.bytes, native.bytes, native.size));
  air_machine_code_dispose(&explicit_z);

  AirAbiProfile custom = parse_or_die(custom_spec, arch);
  witness_fill(v, b, &f, pf);
  f.abi_profile = &custom;
  AirMachineCode custom_mc = {0};
  assert(air_compile_detailed(target, &f, &custom_mc, NULL, &e));
  assert(custom_mc.size != native.size ||
         memcmp(custom_mc.bytes, native.bytes, native.size));
  (void)preset;
  air_machine_code_dispose(&custom_mc);
  air_machine_code_dispose(&native);
}

/* The saved-register mask is consumed by the backend's callee-saved query and
 * by the callee-saved promotion pools. */
static void test_saved_mask_view(void) {
  AirRiscCode code = {.rv = 0};
  AirFunction f = {0};
  RiscLayout l = {.s = &code, .f = &f,
                  .sp = 31, .fp = 29, .link = 30,
                  .t0 = 8, .t1 = 9, .t2 = 10, .t3 = 11, .tmp = 12};
  AirAbiProfile p = parse_or_die("aapcs64,callee-saved-gpr=x20+x21", AIR_ARCH_AARCH64);
  f.abi_profile = &p;
  risc_abi_view_init(&f, 0, &l.abi);
  assert(risc_callee_saved(&l, 20) && risc_callee_saved(&l, 21));
  assert(!risc_callee_saved(&l, 19) && !risc_callee_saved(&l, 22));
  assert(!risc_callee_saved(&l, 28));

  /* Native set still covers x19..x28. */
  f.abi_profile = NULL;
  risc_abi_view_init(&f, 0, &l.abi);
  for (unsigned r = 19; r <= 28; r++) assert(risc_callee_saved(&l, r));
  assert(!risc_callee_saved(&l, 18));
}

/* A profile that claims a fixed-role register is a compile error, not a
 * silent fallback. */
static void test_fixed_role_rejection(void) {
  struct { AirTarget target; AirAbiArch arch; const char *spec; } cases[] = {
      {AIR_TARGET_AARCH64, AIR_ARCH_AARCH64, "aapcs64,int-args=x28"}, /* TLS */
      {AIR_TARGET_AARCH64, AIR_ARCH_AARCH64, "aapcs64,int-args=x18"}, /* platform */
      {AIR_TARGET_AARCH64, AIR_ARCH_AARCH64, "aapcs64,int-args=x8"},  /* scratch */
      {AIR_TARGET_RV64, AIR_ARCH_RV64, "lp64d,int-args=x4"},        /* tp */
  };
  for (size_t k = 0; k < sizeof cases / sizeof *cases; k++) {
    AirValue v[6];
    AirBlock b[1];
    uint8_t pf[1];
    AirFunction f;
    witness_fill(v, b, &f, pf);
    AirAbiProfile p = parse_or_die(cases[k].spec, cases[k].arch);
    f.abi_profile = &p;
    AirMachineCode mc = {0};
    AirCompileError e = {0};
    assert(!air_compile_detailed(cases[k].target, &f, &mc, NULL, &e));
    assert(e.message && strstr(e.message, "fixed architectural register"));
    air_machine_code_dispose(&mc);
  }
}

#if defined(__linux__)
static const char *find_qemu(const char *name, char *buf, size_t cap) {
  snprintf(buf, cap, "/usr/bin/%s", name);
  if (access(buf, X_OK) == 0) return buf;
  snprintf(buf, cap, "/usr/sbin/%s", name);
  if (access(buf, X_OK) == 0) return buf;
  return NULL;
}

static void write_hex(FILE *fp, const char *sym, const uint8_t *bytes, size_t len) {
  fprintf(fp, "  .globl %s\n  .p2align 2\n%s:\n", sym, sym);
  for (size_t i = 0; i < len; i++) {
    if ((i % 16) == 0) fprintf(fp, "  .byte ");
    fprintf(fp, "0x%02x%s", bytes[i],
            (i + 1 == len || (i % 16) == 15) ? "\n" : ",");
  }
}

static int run_cross(const char *qemu_name, const char *triple,
                     const char *arch_asm, const AirAbiProfile *profile,
                     AirTarget target) {
  char qemu_path[256];
  const char *qemu = find_qemu(qemu_name, qemu_path, sizeof qemu_path);
  if (!qemu) { printf("%s not found; skipping\n", qemu_name); return 0; }
  if (system("command -v clang >/dev/null 2>&1 && command -v ld.lld >/dev/null 2>&1") != 0) {
    printf("clang/ld.lld not found; skipping %s\n", qemu_name);
    return 0;
  }
  AirValue v[6];
  AirBlock b[1];
  uint8_t pf[1];
  AirFunction f;
  witness_fill(v, b, &f, pf);
  f.abi_profile = profile;
  AirMachineCode mc = {0};
  AirCompileError e = {0};
  assert(air_compile_detailed(target, &f, &mc, NULL, &e));

  char dir_tmpl[] = "/tmp/air_risc_abi_XXXXXX";
  char *dir = mkdtemp(dir_tmpl);
  assert(dir);
  char spath[256], opath[256], bpath[256];
  snprintf(spath, sizeof spath, "%s/w.s", dir);
  snprintf(opath, sizeof opath, "%s/w.o", dir);
  snprintf(bpath, sizeof bpath, "%s/w", dir);
  FILE *fp = fopen(spath, "w");
  assert(fp);
  fprintf(fp, "  .text\n  .globl _start\n_start:\n%s", arch_asm);
  write_hex(fp, "jit_fn", mc.bytes, mc.size);
  fclose(fp);
  char cmd[2048];
  snprintf(cmd, sizeof cmd,
           "clang --target=%s -c %s -o %s && ld.lld -static -o %s %s",
           triple, spath, opath, bpath, opath);
  assert(system(cmd) == 0);
  snprintf(cmd, sizeof cmd, "%s %s", qemu, bpath);
  int status = system(cmd);
  assert(WIFEXITED(status));
  int rc = WEXITSTATUS(status);
  printf("%s abi witness exited %d (expected 0)\n", qemu_name, rc);
  assert(rc == 0);
  remove(spath);
  remove(opath);
  remove(bpath);
  rmdir(dir);
  air_machine_code_dispose(&mc);
  return 0;
}

static void test_qemu_witnesses(void) {
  AirAbiProfile aarch64 = parse_or_die(
      "aapcs64,int-args=x1+x2+x3+x4+x5+x6+x7,int-rets=x2,fp-rets=v0,"
      "callee-saved-gpr=x20+x21", AIR_ARCH_AARCH64);
  run_cross("qemu-aarch64", "aarch64-linux-gnu",
            "  mov x20, #111\n"
            "  mov x21, #222\n"
            "  mov x1, #37\n"
            "  bl jit_fn\n"
            "  cmp x2, #42\n"
            "  b.ne .Lfail\n"
            "  cmp x20, #111\n"
            "  b.ne .Lfail\n"
            "  cmp x21, #222\n"
            "  b.ne .Lfail\n"
            "  mov x0, #0\n"
            "  b .Lexit\n"
            ".Lfail:\n"
            "  mov x0, #1\n"
            ".Lexit:\n"
            "  mov x8, #93\n"
            "  svc #0\n",
            &aarch64, AIR_TARGET_AARCH64);

  AirAbiProfile rv64 = parse_or_die(
      "lp64d,int-args=x11+x12+x13+x14+x15+x16+x17,int-rets=x12,fp-rets=f10,"
      "callee-saved-gpr=x9", AIR_ARCH_RV64);
  run_cross("qemu-riscv64", "riscv64-linux-gnu",
            "  li s1, 77\n"
            "  li a1, 37\n"
            "  call jit_fn\n"
            "  li t0, 42\n"
            "  bne a2, t0, .Lfail\n"
            "  li t1, 77\n"
            "  bne s1, t1, .Lfail\n"
            "  li a0, 0\n"
            "  li a7, 93\n"
            "  ecall\n"
            ".Lfail:\n"
            "  li a0, 1\n"
            "  li a7, 93\n"
            "  ecall\n",
            &rv64, AIR_TARGET_RV64);
}
#endif

int main(void) {
  test_native_identity_and_custom(
      AIR_TARGET_AARCH64, AIR_ARCH_AARCH64, "aarch64",
      "aapcs64,int-args=x1+x2+x3+x4+x5+x6+x7,int-rets=x2,callee-saved-gpr=x20+x21");
  test_native_identity_and_custom(
      AIR_TARGET_RV64, AIR_ARCH_RV64, "riscv64",
      "lp64d,int-args=x11+x12+x13+x14+x15+x16+x17,int-rets=x12,callee-saved-gpr=x9");
  test_saved_mask_view();
  test_fixed_role_rejection();
#if defined(__linux__)
  test_qemu_witnesses();
#endif
  printf("test_risc_abi_profile passed\n");
  return 0;
}
