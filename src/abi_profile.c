#ifndef AIR_ABI_PROFILE_H
#include "air/abi_profile.h"
#endif

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void set_err(char *err, size_t err_cap, const char *msg) {
  if (err && err_cap) {
    snprintf(err, err_cap, "%s", msg ? msg : "invalid ABI specification");
  }
}

static void copy_name(char dst[AIR_ABI_NAME_CAP], const char *src) {
  if (!src) {
    dst[0] = '\0';
    return;
  }
  snprintf(dst, AIR_ABI_NAME_CAP, "%s", src);
}

static int eq_ci(const char *a, const char *b) {
  if (!a || !b) return 0;
  for (; *a && *b; ++a, ++b) {
    if (tolower((unsigned char)*a) != tolower((unsigned char)*b)) return 0;
  }
  return *a == *b;
}

static uint64_t reg_mask_of(const uint8_t *regs, size_t n) {
  uint64_t m = 0;
  for (size_t i = 0; i < n; ++i) {
    if (regs[i] < 64) m |= (UINT64_C(1) << regs[i]);
  }
  return m;
}

static void fill_seq(uint8_t *dst, uint8_t start, uint8_t count) {
  for (uint8_t i = 0; i < count && i < AIR_ABI_MAX_ARG_REGS; ++i) {
    dst[i] = (uint8_t)(start + i);
  }
}

const char *air_abi_arch_name(AirAbiArch arch) {
  switch (arch) {
    case AIR_ARCH_X86_64: return "x86_64";
    case AIR_ARCH_AARCH64: return "aarch64";
    case AIR_ARCH_RV64: return "riscv64";
    case AIR_ARCH_S390X: return "s390x";
    case AIR_ARCH_E2K: return "e2k";
    case AIR_ARCH_AIRBC: return "airbc";
    case AIR_ARCH_WASM32: return "wasm32";
    case AIR_ARCH_WASM64: return "wasm64";
    default: return "unknown";
  }
}

const char *air_abi_preset_name(AirAbiPreset preset) {
  switch (preset) {
    case AIR_ABI_AIWNIOS_SYSV: return "aiwnios-sysv";
    case AIR_ABI_TEMPLEOS_PEEPHOLE: return "templeos-peephole";
    case AIR_ABI_TEMPLEOS_NATIVE: return "templeos-native";
    case AIR_ABI_SYSV: return "sysv";
    case AIR_ABI_MS: return "ms";
    case AIR_ABI_AAPCS64: return "aapcs64";
    case AIR_ABI_LP64D: return "lp64d";
    case AIR_ABI_S390X: return "s390x";
    case AIR_ABI_E2K: return "e2k";
    case AIR_ABI_AIRBC: return "airbc";
    case AIR_ABI_WASM64: return "wasm64";
    case AIR_ABI_WASM32: return "wasm32";
    case AIR_ABI_CUSTOM: return "custom";
    default: return "unknown";
  }
}

const char *air_tls_model_name(AirTlsModel model) {
  switch (model) {
    case AIR_TLS_HOST: return "host";
    case AIR_TLS_FS_PEEPHOLE: return "fs-peephole";
    case AIR_TLS_FS_GS_REAL: return "fs-gs-real";
    case AIR_TLS_GLOBAL_EXEC: return "global-exec";
    case AIR_TLS_LOCAL_EXEC: return "local-exec";
    case AIR_TLS_EMULATED: return "emulated";
    default: return "unknown";
  }
}

const char *air_abi_argc_reg_name(int8_t reg) {
  switch (reg) {
    case AIR_ABI_REG_NONE: return "none";
    case AIR_ABI_REG_AH: return "ah";
    case 0: return "rax";
    case 1: return "rcx";
    case 2: return "rdx";
    case 3: return "rbx";
    case 6: return "rsi";
    case 7: return "rdi";
    case 8: return "r8";
    case 9: return "r9";
    case 10: return "r10";
    case 11: return "r11";
    default: return "custom";
  }
}

int air_tls_model_parse(const char *spec, AirTlsModel *out) {
  if (!spec || !*spec || !out) return -1;
  if (eq_ci(spec, "host") || eq_ci(spec, "hosted")) {
    *out = AIR_TLS_HOST;
    return 0;
  }
  if (eq_ci(spec, "fs-peephole") || eq_ci(spec, "peephole")) {
    *out = AIR_TLS_FS_PEEPHOLE;
    return 0;
  }
  if (eq_ci(spec, "fs-gs-real") || eq_ci(spec, "real") || eq_ci(spec, "native")) {
    *out = AIR_TLS_FS_GS_REAL;
    return 0;
  }
  if (eq_ci(spec, "global-exec") || eq_ci(spec, "global-dynamic")) {
    *out = AIR_TLS_GLOBAL_EXEC;
    return 0;
  }
  if (eq_ci(spec, "local-exec") || eq_ci(spec, "initial-exec")) {
    *out = AIR_TLS_LOCAL_EXEC;
    return 0;
  }
  if (eq_ci(spec, "emulated") || eq_ci(spec, "emu")) {
    *out = AIR_TLS_EMULATED;
    return 0;
  }
  return -1;
}

AirAbiPreset air_abi_default_preset(AirAbiArch arch, int is_holyc) {
  /* HolyC on x86-64 defaults to Aiwnios's custom SysV ABI (%ah argc + peephole
   * TLS) so host interop stays fast while preserving HolyC varargs semantics.
   * All C modes and non-x86-64 targets default to their native platform ABI. */
  switch (arch) {
    case AIR_ARCH_X86_64:
      return is_holyc ? AIR_ABI_AIWNIOS_SYSV : AIR_ABI_SYSV;
    case AIR_ARCH_AARCH64:
      return AIR_ABI_AAPCS64;
    case AIR_ARCH_RV64:
      return AIR_ABI_LP64D;
    case AIR_ARCH_S390X:
      return AIR_ABI_S390X;
    case AIR_ARCH_E2K:
      return AIR_ABI_E2K;
    case AIR_ARCH_AIRBC:
      return AIR_ABI_AIRBC;
    case AIR_ARCH_WASM32:
      return AIR_ABI_WASM32;
    case AIR_ARCH_WASM64:
      return AIR_ABI_WASM64;
    default:
      return AIR_ABI_SYSV;
  }
}

void air_abi_profile_init_preset(AirAbiPreset preset, AirAbiProfile *out) {
  if (!out) return;
  memset(out, 0, sizeof(*out));
  out->preset = preset;
  out->argc_reg = AIR_ABI_REG_NONE;
  copy_name(out->name, air_abi_preset_name(preset));

  static const uint8_t x64_sysv_int[] = {7, 6, 2, 1, 8, 9}; /* rdi,rsi,rdx,rcx,r8,r9 */
  static const uint8_t x64_sysv_saved[] = {3, 12, 13, 14, 15}; /* rbx,r12-r15 */
  static const uint8_t x64_ms_int[] = {1, 2, 8, 9}; /* rcx,rdx,r8,r9 */
  static const uint8_t x64_ms_saved[] = {3, 6, 7, 12, 13, 14, 15};
  static const uint8_t x64_ms_saved_fp[] = {6, 7, 8, 9, 10, 11, 12, 13, 14, 15};
  static const uint8_t tos_saved[] = {3, 6, 7, 10, 11, 12, 13, 14, 15};
  static const uint8_t s390x_int[] = {2, 3, 4, 5, 6}; /* r2..r6 */
  static const uint8_t s390x_fp[] = {0, 2, 4, 6}; /* f0,f2,f4,f6 */
  static const uint8_t s390x_saved[] = {6, 7, 8, 9, 10, 11, 12, 13, 14, 15};
  static const uint8_t s390x_saved_fp[] = {8, 9, 10, 11, 12, 13, 14, 15};

  switch (preset) {
    case AIR_ABI_AIWNIOS_SYSV:
      out->arch = AIR_ARCH_X86_64;
      out->n_int_arg_regs = 6;
      memcpy(out->int_arg_regs, x64_sysv_int, sizeof(x64_sysv_int));
      out->n_fp_arg_regs = 8;
      fill_seq(out->fp_arg_regs, 0, 8);
      out->n_int_ret_regs = 2;
      out->int_ret_regs[0] = 0; /* rax */
      out->int_ret_regs[1] = 2; /* rdx */
      out->n_fp_ret_regs = 2;
      out->fp_ret_regs[0] = 0;
      out->fp_ret_regs[1] = 1;
      out->callee_saved_gpr_mask = reg_mask_of(x64_sysv_saved, sizeof(x64_sysv_saved));
      out->callee_saved_fp_mask = 0;
      out->stack_align = 16;
      out->red_zone_size = 128;
      out->stack_cleanup = AIR_STACK_CLEANUP_CALLER;
      /* Aiwnios HolyC passes variadic argc in %ah to leave %al free for SysV
       * SSE-register counts when crossing into C functions. */
      out->argc_reg = AIR_ABI_REG_AH;
      out->variadic_fp_in_gpr = false;
      out->push_all_args = false;
      out->is_holyc = true;
      out->tls_model = AIR_TLS_FS_PEEPHOLE;
      break;

    case AIR_ABI_TEMPLEOS_PEEPHOLE:
      out->arch = AIR_ARCH_X86_64;
      out->n_int_arg_regs = 0;
      out->n_fp_arg_regs = 0;
      out->n_int_ret_regs = 1;
      out->int_ret_regs[0] = 0; /* rax */
      out->n_fp_ret_regs = 1;
      out->fp_ret_regs[0] = 0;
      out->callee_saved_gpr_mask = reg_mask_of(tos_saved, sizeof(tos_saved));
      out->callee_saved_fp_mask = 0;
      out->stack_align = 8;
      out->red_zone_size = 0;
      out->stack_cleanup = AIR_STACK_CLEANUP_CALLEE;
      out->argc_reg = AIR_ABI_REG_NONE;
      out->variadic_fp_in_gpr = true;
      out->push_all_args = true;
      out->is_holyc = true;
      out->tls_model = AIR_TLS_FS_PEEPHOLE;
      break;

    case AIR_ABI_TEMPLEOS_NATIVE:
      air_abi_profile_init_preset(AIR_ABI_TEMPLEOS_PEEPHOLE, out);
      out->preset = AIR_ABI_TEMPLEOS_NATIVE;
      copy_name(out->name, "templeos-native");
      /* Native TempleOS ISO builds execute directly on ring-0/flat x86-64 with
       * real %fs: (CTask) and %gs: (CCPU) segment bases. */
      out->tls_model = AIR_TLS_FS_GS_REAL;
      break;

    case AIR_ABI_SYSV:
      out->arch = AIR_ARCH_X86_64;
      out->n_int_arg_regs = 6;
      memcpy(out->int_arg_regs, x64_sysv_int, sizeof(x64_sysv_int));
      out->n_fp_arg_regs = 8;
      fill_seq(out->fp_arg_regs, 0, 8);
      out->n_int_ret_regs = 2;
      out->int_ret_regs[0] = 0;
      out->int_ret_regs[1] = 2;
      out->n_fp_ret_regs = 2;
      out->fp_ret_regs[0] = 0;
      out->fp_ret_regs[1] = 1;
      out->callee_saved_gpr_mask = reg_mask_of(x64_sysv_saved, sizeof(x64_sysv_saved));
      out->callee_saved_fp_mask = 0;
      out->stack_align = 16;
      out->red_zone_size = 128;
      out->stack_cleanup = AIR_STACK_CLEANUP_CALLER;
      out->tls_model = AIR_TLS_HOST;
      break;

    case AIR_ABI_MS:
      out->arch = AIR_ARCH_X86_64;
      out->n_int_arg_regs = 4;
      memcpy(out->int_arg_regs, x64_ms_int, sizeof(x64_ms_int));
      out->n_fp_arg_regs = 4;
      fill_seq(out->fp_arg_regs, 0, 4);
      out->n_int_ret_regs = 1;
      out->int_ret_regs[0] = 0;
      out->n_fp_ret_regs = 1;
      out->fp_ret_regs[0] = 0;
      out->callee_saved_gpr_mask = reg_mask_of(x64_ms_saved, sizeof(x64_ms_saved));
      out->callee_saved_fp_mask = reg_mask_of(x64_ms_saved_fp, sizeof(x64_ms_saved_fp));
      out->stack_align = 16;
      out->red_zone_size = 0;
      out->shadow_space_bytes = 32;
      out->stack_cleanup = AIR_STACK_CLEANUP_CALLER;
      out->variadic_fp_in_gpr = true;
      out->tls_model = AIR_TLS_HOST;
      break;

    case AIR_ABI_AAPCS64:
      out->arch = AIR_ARCH_AARCH64;
      out->n_int_arg_regs = 8;
      fill_seq(out->int_arg_regs, 0, 8); /* x0..x7 */
      out->n_fp_arg_regs = 8;
      fill_seq(out->fp_arg_regs, 0, 8); /* v0..v7 */
      out->n_int_ret_regs = 2;
      out->int_ret_regs[0] = 0;
      out->int_ret_regs[1] = 1;
      out->n_fp_ret_regs = 2;
      out->fp_ret_regs[0] = 0;
      out->fp_ret_regs[1] = 1;
      /* x19..x28 callee-saved; v8..v15 low 64 bits callee-saved. */
      out->callee_saved_gpr_mask = UINT64_C(0x3ff) << 19;
      out->callee_saved_fp_mask = UINT64_C(0xff) << 8;
      out->stack_align = 16;
      out->red_zone_size = 0;
      out->stack_cleanup = AIR_STACK_CLEANUP_CALLER;
      out->tls_model = AIR_TLS_HOST;
      break;

    case AIR_ABI_LP64D:
      out->arch = AIR_ARCH_RV64;
      out->n_int_arg_regs = 8;
      fill_seq(out->int_arg_regs, 10, 8); /* a0..a7 (x10..x17) */
      out->n_fp_arg_regs = 8;
      fill_seq(out->fp_arg_regs, 10, 8); /* fa0..fa7 (f10..f17) */
      out->n_int_ret_regs = 2;
      out->int_ret_regs[0] = 10;
      out->int_ret_regs[1] = 11;
      out->n_fp_ret_regs = 2;
      out->fp_ret_regs[0] = 10;
      out->fp_ret_regs[1] = 11;
      /* s0-s1 (x8-x9) and s2-s11 (x18-x27). */
      out->callee_saved_gpr_mask = (UINT64_C(0x3) << 8) | (UINT64_C(0x3ff) << 18);
      /* fs0-fs1 (f8-f9) and fs2-fs11 (f18-f27). */
      out->callee_saved_fp_mask = (UINT64_C(0x3) << 8) | (UINT64_C(0x3ff) << 18);
      out->stack_align = 16;
      out->red_zone_size = 0;
      out->stack_cleanup = AIR_STACK_CLEANUP_CALLER;
      out->variadic_fp_in_gpr = true;
      out->tls_model = AIR_TLS_HOST;
      break;

    case AIR_ABI_S390X:
      out->arch = AIR_ARCH_S390X;
      out->n_int_arg_regs = 5;
      memcpy(out->int_arg_regs, s390x_int, sizeof(s390x_int));
      out->n_fp_arg_regs = 4;
      memcpy(out->fp_arg_regs, s390x_fp, sizeof(s390x_fp));
      out->n_int_ret_regs = 1;
      out->int_ret_regs[0] = 2;
      out->n_fp_ret_regs = 1;
      out->fp_ret_regs[0] = 0;
      out->callee_saved_gpr_mask = reg_mask_of(s390x_saved, sizeof(s390x_saved));
      out->callee_saved_fp_mask = reg_mask_of(s390x_saved_fp, sizeof(s390x_saved_fp));
      out->stack_align = 8;
      out->red_zone_size = 0;
      out->shadow_space_bytes = 160; /* ELF s390x register save area */
      out->stack_cleanup = AIR_STACK_CLEANUP_CALLER;
      out->tls_model = AIR_TLS_GLOBAL_EXEC;
      break;

    case AIR_ABI_E2K:
      out->arch = AIR_ARCH_E2K;
      /* Elbrus E2K uses hardware windowed parameter registers (%r0..%r7) with
       * automatic window save/restore instead of a software callee-saved mask. */
      out->n_int_arg_regs = 8;
      fill_seq(out->int_arg_regs, 0, 8);
      out->n_fp_arg_regs = 8;
      fill_seq(out->fp_arg_regs, 0, 8);
      out->n_int_ret_regs = 1;
      out->int_ret_regs[0] = 0;
      out->n_fp_ret_regs = 1;
      out->fp_ret_regs[0] = 0;
      out->callee_saved_gpr_mask = 0;
      out->callee_saved_fp_mask = 0;
      out->stack_align = 16;
      out->red_zone_size = 0;
      out->stack_cleanup = AIR_STACK_CLEANUP_CALLER;
      out->tls_model = AIR_TLS_GLOBAL_EXEC;
      break;

    case AIR_ABI_AIRBC:
      out->arch = AIR_ARCH_AIRBC;
      out->n_int_arg_regs = 0;
      out->n_fp_arg_regs = 0;
      out->n_int_ret_regs = 1;
      out->int_ret_regs[0] = 0;
      out->n_fp_ret_regs = 1;
      out->fp_ret_regs[0] = 0;
      out->stack_align = 8;
      out->red_zone_size = 0;
      out->stack_cleanup = AIR_STACK_CLEANUP_CALLER;
      out->push_all_args = true;
      out->tls_model = AIR_TLS_EMULATED;
      break;

    case AIR_ABI_WASM32:
      out->arch = AIR_ARCH_WASM32;
      out->n_int_arg_regs = 0;
      out->n_fp_arg_regs = 0;
      out->n_int_ret_regs = 1;
      out->int_ret_regs[0] = 0;
      out->n_fp_ret_regs = 1;
      out->fp_ret_regs[0] = 0;
      out->stack_align = 16;
      out->red_zone_size = 0;
      out->stack_cleanup = AIR_STACK_CLEANUP_CALLER;
      out->tls_model = AIR_TLS_EMULATED;
      break;

    case AIR_ABI_WASM64:
      out->arch = AIR_ARCH_WASM64;
      out->n_int_arg_regs = 0;
      out->n_fp_arg_regs = 0;
      out->n_int_ret_regs = 1;
      out->int_ret_regs[0] = 0;
      out->n_fp_ret_regs = 1;
      out->fp_ret_regs[0] = 0;
      out->stack_align = 16;
      out->red_zone_size = 0;
      out->stack_cleanup = AIR_STACK_CLEANUP_CALLER;
      out->tls_model = AIR_TLS_EMULATED;
      break;

    case AIR_ABI_CUSTOM:
    default:
      air_abi_profile_init_preset(AIR_ABI_SYSV, out);
      out->preset = AIR_ABI_CUSTOM;
      copy_name(out->name, "custom");
      break;
  }
}

static int parse_preset_token(const char *tok, AirAbiArch arch, int is_holyc,
                              AirAbiPreset *out) {
  if (eq_ci(tok, "default") || eq_ci(tok, "native")) {
    *out = air_abi_default_preset(arch, is_holyc);
    return 0;
  }
  if (eq_ci(tok, "aiwnios-sysv") || eq_ci(tok, "holyc-sysv")) {
    *out = AIR_ABI_AIWNIOS_SYSV;
    return 0;
  }
  if (eq_ci(tok, "templeos-peephole") || eq_ci(tok, "templeos-bridge") ||
      eq_ci(tok, "templeos-legacy")) {
    *out = AIR_ABI_TEMPLEOS_PEEPHOLE;
    return 0;
  }
  if (eq_ci(tok, "templeos-native") || eq_ci(tok, "templeos-iso")) {
    *out = AIR_ABI_TEMPLEOS_NATIVE;
    return 0;
  }
  if (eq_ci(tok, "sysv")) {
    *out = AIR_ABI_SYSV;
    return 0;
  }
  if (eq_ci(tok, "ms") || eq_ci(tok, "win64")) {
    *out = AIR_ABI_MS;
    return 0;
  }
  if (eq_ci(tok, "aapcs64")) {
    *out = AIR_ABI_AAPCS64;
    return 0;
  }
  if (eq_ci(tok, "lp64d")) {
    *out = AIR_ABI_LP64D;
    return 0;
  }
  if (eq_ci(tok, "s390x")) {
    *out = AIR_ABI_S390X;
    return 0;
  }
  if (eq_ci(tok, "e2k")) {
    *out = AIR_ABI_E2K;
    return 0;
  }
  if (eq_ci(tok, "airbc")) {
    *out = AIR_ABI_AIRBC;
    return 0;
  }
  if (eq_ci(tok, "wasm64")) {
    *out = AIR_ABI_WASM64;
    return 0;
  }
  if (eq_ci(tok, "wasm32")) {
    *out = AIR_ABI_WASM32;
    return 0;
  }
  return -1;
}

static int parse_argc_reg(const char *val, int8_t *out) {
  if (eq_ci(val, "none") || eq_ci(val, "off")) { *out = AIR_ABI_REG_NONE; return 0; }
  if (eq_ci(val, "ah")) { *out = AIR_ABI_REG_AH; return 0; }
  if (eq_ci(val, "rax") || eq_ci(val, "al")) { *out = 0; return 0; }
  if (eq_ci(val, "rcx")) { *out = 1; return 0; }
  if (eq_ci(val, "rdx")) { *out = 2; return 0; }
  if (eq_ci(val, "rbx")) { *out = 3; return 0; }
  if (eq_ci(val, "rsi")) { *out = 6; return 0; }
  if (eq_ci(val, "rdi")) { *out = 7; return 0; }
  if (eq_ci(val, "r8")) { *out = 8; return 0; }
  if (eq_ci(val, "r9")) { *out = 9; return 0; }
  if (eq_ci(val, "r10")) { *out = 10; return 0; }
  if (eq_ci(val, "r11")) { *out = 11; return 0; }
  return -1;
}

static int parse_bool(const char *val, bool *out) {
  if (eq_ci(val, "1") || eq_ci(val, "true") || eq_ci(val, "yes") || eq_ci(val, "on")) {
    *out = true;
    return 0;
  }
  if (eq_ci(val, "0") || eq_ci(val, "false") || eq_ci(val, "no") || eq_ci(val, "off")) {
    *out = false;
    return 0;
  }
  return -1;
}

static int parse_u16(const char *val, uint16_t max_val, uint16_t *out) {
  char *end = NULL;
  unsigned long n = strtoul(val, &end, 10);
  if (end == val || *end || n > max_val) return -1;
  *out = (uint16_t)n;
  return 0;
}

static int apply_kv_override(AirAbiProfile *p, const char *key, const char *val,
                             char *err, size_t err_cap) {
  if (eq_ci(key, "tls") || eq_ci(key, "tls-model")) {
    if (air_tls_model_parse(val, &p->tls_model) != 0) {
      set_err(err, err_cap, "unknown TLS model override");
      return -1;
    }
    return 0;
  }
  if (eq_ci(key, "argc-reg")) {
    if (parse_argc_reg(val, &p->argc_reg) != 0) {
      set_err(err, err_cap, "unknown argc-reg override (expected ah, none, or x86-64 GPR)");
      return -1;
    }
    return 0;
  }
  if (eq_ci(key, "stack-cleanup")) {
    if (eq_ci(val, "caller")) p->stack_cleanup = AIR_STACK_CLEANUP_CALLER;
    else if (eq_ci(val, "callee")) p->stack_cleanup = AIR_STACK_CLEANUP_CALLEE;
    else {
      set_err(err, err_cap, "stack-cleanup override expects caller or callee");
      return -1;
    }
    return 0;
  }
  if (eq_ci(key, "stack-align")) {
    uint16_t align = 0;
    if (parse_u16(val, 256, &align) != 0 || !align || (align & (align - 1)) != 0) {
      set_err(err, err_cap, "stack-align must be a power of two in 1..256");
      return -1;
    }
    p->stack_align = align;
    return 0;
  }
  if (eq_ci(key, "red-zone")) {
    if (parse_u16(val, 4096, &p->red_zone_size) != 0) {
      set_err(err, err_cap, "invalid red-zone size");
      return -1;
    }
    return 0;
  }
  if (eq_ci(key, "shadow-space")) {
    if (parse_u16(val, 4096, &p->shadow_space_bytes) != 0) {
      set_err(err, err_cap, "invalid shadow-space size");
      return -1;
    }
    return 0;
  }
  if (eq_ci(key, "variadic-fp-in-gpr")) {
    if (parse_bool(val, &p->variadic_fp_in_gpr) != 0) {
      set_err(err, err_cap, "variadic-fp-in-gpr expects 0/1 or true/false");
      return -1;
    }
    return 0;
  }
  if (eq_ci(key, "push-args")) {
    if (parse_bool(val, &p->push_all_args) != 0) {
      set_err(err, err_cap, "push-args expects 0/1 or true/false");
      return -1;
    }
    return 0;
  }
  if (eq_ci(key, "int-args")) {
    uint16_t n = 0;
    if (parse_u16(val, AIR_ABI_MAX_ARG_REGS, &n) != 0) {
      set_err(err, err_cap, "int-args must be in 0..8");
      return -1;
    }
    p->n_int_arg_regs = (uint8_t)n;
    return 0;
  }
  if (eq_ci(key, "fp-args")) {
    uint16_t n = 0;
    if (parse_u16(val, AIR_ABI_MAX_ARG_REGS, &n) != 0) {
      set_err(err, err_cap, "fp-args must be in 0..8");
      return -1;
    }
    p->n_fp_arg_regs = (uint8_t)n;
    return 0;
  }
  set_err(err, err_cap, "unknown ABI override key");
  return -1;
}

int air_abi_profile_parse(const char *spec, AirAbiArch arch, int is_holyc,
                          AirAbiProfile *out, char *err, size_t err_cap) {
  if (!out) {
    set_err(err, err_cap, "null output profile");
    return -1;
  }
  if (err && err_cap) err[0] = '\0';

  AirAbiPreset base = air_abi_default_preset(arch, is_holyc);
  air_abi_profile_init_preset(base, out);
  out->is_holyc = is_holyc != 0;

  if (!spec || !*spec || eq_ci(spec, "default")) {
    return 0;
  }

  size_t len = strlen(spec);
  if (len >= 512) {
    set_err(err, err_cap, "ABI specification is too long");
    return -1;
  }
  char buf[512];
  memcpy(buf, spec, len + 1);

  bool saw_override = false;
  bool first = true;
  char *cursor = buf;
  while (cursor && *cursor) {
    char *comma = strchr(cursor, ',');
    if (comma) *comma = '\0';
    if (!*cursor) {
      set_err(err, err_cap, "empty token in ABI specification");
      return -1;
    }
    char *eq = strchr(cursor, '=');
    if (!eq && first) {
      AirAbiPreset preset = base;
      if (parse_preset_token(cursor, arch, is_holyc, &preset) != 0) {
        set_err(err, err_cap, "unknown ABI preset");
        return -1;
      }
      air_abi_profile_init_preset(preset, out);
      if (is_holyc) out->is_holyc = true;
    } else if (!eq) {
      set_err(err, err_cap, "expected key=value override after ABI preset");
      return -1;
    } else {
      *eq = '\0';
      if (apply_kv_override(out, cursor, eq + 1, err, err_cap) != 0) {
        return -1;
      }
      saw_override = true;
    }
    first = false;
    cursor = comma ? comma + 1 : NULL;
  }

  if (saw_override && out->preset != AIR_ABI_CUSTOM) {
    char custom_name[AIR_ABI_NAME_CAP];
    snprintf(custom_name, sizeof(custom_name), "%.40s+custom", out->name);
    copy_name(out->name, custom_name);
    out->preset = AIR_ABI_CUSTOM;
  }
  return 0;
}

static _Thread_local AirAbiProfile g_abi_stack[AIR_ABI_PROFILE_STACK_DEPTH];
static _Thread_local unsigned g_abi_stack_depth = 0;
static _Thread_local AirAbiProfile g_abi_fallback;
static _Thread_local bool g_abi_fallback_init = false;

int air_abi_push_profile(const AirAbiProfile *profile) {
  if (!profile || g_abi_stack_depth >= AIR_ABI_PROFILE_STACK_DEPTH) return -1;
  g_abi_stack[g_abi_stack_depth++] = *profile;
  return 0;
}

int air_abi_pop_profile(void) {
  if (!g_abi_stack_depth) return -1;
  --g_abi_stack_depth;
  return 0;
}

const AirAbiProfile *air_abi_current_profile(void) {
  if (g_abi_stack_depth) return &g_abi_stack[g_abi_stack_depth - 1];
  if (!g_abi_fallback_init) {
    air_abi_profile_init_preset(AIR_ABI_AIWNIOS_SYSV, &g_abi_fallback);
    g_abi_fallback_init = true;
  }
  return &g_abi_fallback;
}

void air_abi_reset_profile_stack(void) {
  g_abi_stack_depth = 0;
}

int air_abi_profile_format(const AirAbiProfile *p, char *buf, size_t cap) {
  if (!p || !buf || !cap) return 0;
  return snprintf(buf, cap,
                  "%s (arch=%s, int-args=%u, fp-args=%u, align=%u, red-zone=%u, "
                  "cleanup=%s, argc-reg=%s, tls=%s)",
                  p->name, air_abi_arch_name(p->arch),
                  (unsigned)p->n_int_arg_regs, (unsigned)p->n_fp_arg_regs,
                  (unsigned)p->stack_align, (unsigned)p->red_zone_size,
                  p->stack_cleanup == AIR_STACK_CLEANUP_CALLEE ? "callee" : "caller",
                  air_abi_argc_reg_name(p->argc_reg),
                  air_tls_model_name(p->tls_model));
}
