#ifndef AIR_ABI_PROFILE_H
#define AIR_ABI_PROFILE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Unified ABI, calling-convention, and TLS-model descriptor shared across
 * C23, HolyC JIT/AOT, and cross-target drivers. Keeping these knobs in a
 * single value-type struct lets compiler passes and HolyC #exe{} blocks
 * inspect or switch contracts (e.g. aiwnios-sysv -> templeos-native for
 * ISO builds) without scattering target-specific conditionals. */

enum {
  AIR_ABI_MAX_ARG_REGS = 8,
  AIR_ABI_MAX_RET_REGS = 2,
  AIR_ABI_NAME_CAP = 48,
  AIR_ABI_PROFILE_STACK_DEPTH = 32,
  AIR_ABI_REG_NONE = -1,
  /* Dedicated sentinel for x86-64 %ah used by Aiwnios custom SysV to carry
   * the HolyC variadic argument count without clobbering %al/%rax. */
  AIR_ABI_REG_AH = 16
};

typedef enum {
  AIR_ARCH_X86_64 = 0,
  AIR_ARCH_AARCH64 = 1,
  AIR_ARCH_RV64 = 2,
  AIR_ARCH_S390X = 3,
  AIR_ARCH_E2K = 4,
  AIR_ARCH_AIRBC = 5,
  AIR_ARCH_WASM32 = 6,
  AIR_ARCH_WASM64 = 7
} AirAbiArch;

typedef enum {
  AIR_STACK_CLEANUP_CALLER = 0,
  AIR_STACK_CLEANUP_CALLEE = 1
} AirStackCleanup;

typedef enum {
  /* Host OS/runtime TLS (e.g. C11/C23 _Thread_local or POSIX/pthread TLS). */
  AIR_TLS_HOST = 0,
  /* Legacy Aiwnios peephole rewriting of HolyC Fs/Gs accesses into helper
   * calls or thread-local C variables (preserves HCRT/legacy compat). */
  AIR_TLS_FS_PEEPHOLE = 1,
  /* Real architectural %fs: / %gs: segment-prefix memory accesses (required
   * when compiling a native TempleOS ISO or bare-metal kernel from HolyC). */
  AIR_TLS_FS_GS_REAL = 2,
  /* Standard ELF initial/global-dynamic execution model (PIC/DSO safe). */
  AIR_TLS_GLOBAL_EXEC = 3,
  /* Standard ELF local-exec model (static/main-executable fast path). */
  AIR_TLS_LOCAL_EXEC = 4,
  /* Software-emulated TLS (e.g. WASI/AIRBC or targets without hardware TP). */
  AIR_TLS_EMULATED = 5
} AirTlsModel;

typedef enum {
  AIR_ABI_AIWNIOS_SYSV = 0,
  AIR_ABI_TEMPLEOS_PEEPHOLE = 1,
  AIR_ABI_TEMPLEOS_NATIVE = 2,
  AIR_ABI_SYSV = 3,
  AIR_ABI_MS = 4,
  AIR_ABI_AAPCS64 = 5,
  AIR_ABI_LP64D = 6,
  AIR_ABI_S390X = 7,
  AIR_ABI_E2K = 8,
  AIR_ABI_AIRBC = 9,
  AIR_ABI_WASM64 = 10,
  AIR_ABI_WASM32 = 11,
  AIR_ABI_CUSTOM = 12
} AirAbiPreset;

typedef struct {
  AirAbiPreset preset;
  AirAbiArch arch;
  char name[AIR_ABI_NAME_CAP];

  uint8_t n_int_arg_regs;
  uint8_t int_arg_regs[AIR_ABI_MAX_ARG_REGS];
  uint8_t n_fp_arg_regs;
  uint8_t fp_arg_regs[AIR_ABI_MAX_ARG_REGS];

  uint8_t n_int_ret_regs;
  uint8_t int_ret_regs[AIR_ABI_MAX_RET_REGS];
  uint8_t n_fp_ret_regs;
  uint8_t fp_ret_regs[AIR_ABI_MAX_RET_REGS];

  /* Bitmasks indexed by the target's architectural register encoding. */
  uint64_t callee_saved_gpr_mask;
  uint64_t callee_saved_fp_mask;

  uint16_t stack_align;
  uint16_t red_zone_size;
  uint16_t shadow_space_bytes;
  AirStackCleanup stack_cleanup;

  /* AIR_ABI_REG_NONE when unused, AIR_ABI_REG_AH for %ah, or GPR index. */
  int8_t argc_reg;
  bool variadic_fp_in_gpr;
  bool push_all_args;
  bool is_holyc;

  AirTlsModel tls_model;
} AirAbiProfile;

/* Initialize `out` from one of the built-in presets. */
void air_abi_profile_init_preset(AirAbiPreset preset, AirAbiProfile *out);

/* Return the default ABI preset for a target architecture and language mode.
 * Non-HolyC modes and non-x86-64 targets always select their native ABI. */
AirAbiPreset air_abi_default_preset(AirAbiArch arch, int is_holyc);

/* Name / parsing helpers. Parse functions return 0 on success, -1 on error. */
const char *air_abi_arch_name(AirAbiArch arch);
const char *air_abi_preset_name(AirAbiPreset preset);
const char *air_tls_model_name(AirTlsModel model);
const char *air_abi_argc_reg_name(int8_t reg);

int air_tls_model_parse(const char *spec, AirTlsModel *out);

/* Parse an ABI specification of the form `[preset][,key=value...]` into `out`.
 * NULL, empty string, or "default" selects air_abi_default_preset(arch, is_holyc).
 * Recognized keys: tls, argc-reg, stack-cleanup, stack-align, red-zone,
 * shadow-space, variadic-fp-in-gpr, push-args, int-args, fp-args. */
int air_abi_profile_parse(const char *spec, AirAbiArch arch, int is_holyc,
                          AirAbiProfile *out, char *err, size_t err_cap);

/* Thread-local active-profile stack so HolyC #exe{} blocks can push a
 * temporary ABI/TLS contract (e.g. templeos-native) and pop back cleanly. */
int air_abi_push_profile(const AirAbiProfile *profile);
int air_abi_pop_profile(void);
const AirAbiProfile *air_abi_current_profile(void);
void air_abi_reset_profile_stack(void);

/* Format a concise single-line summary of `p` into `buf`. */
int air_abi_profile_format(const AirAbiProfile *p, char *buf, size_t cap);

#ifdef __cplusplus
}
#endif

#endif /* AIR_ABI_PROFILE_H */
