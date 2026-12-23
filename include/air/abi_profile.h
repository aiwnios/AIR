#ifndef AIR_ABI_PROFILE_H
#define AIR_ABI_PROFILE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Unified ABI, calling-convention, and TLS-model descriptor.
 *
 * The descriptor is a value type: it describes argument/result register
 * files, callee-saved sets, stack shape, cleanup ownership, variadic policy,
 * an optional argc register, and the TLS model. AIR itself does not consume
 * it in code generation; a client (for example a language frontend or a
 * vendor runtime) owns the mapping from a profile to emitted code. Keeping
 * the knobs in one struct lets passes and scopes inspect or switch contracts
 * without scattering target-specific conditionals.
 *
 * Every field is reproducible from a textual specification:
 *   [preset][,key=value...]
 * See air_abi_profile_parse() for the complete key list. Register lists use
 * '+', '|', or ':' as their inner separator because ',' separates keys. */

enum {
  AIR_ABI_MAX_ARG_REGS = 8,
  AIR_ABI_MAX_RET_REGS = 2,
  AIR_ABI_NAME_CAP = 48,
  AIR_ABI_PROFILE_STACK_DEPTH = 32,
  AIR_ABI_REG_NONE = -1,
  /* Dedicated sentinel for x86-64 %ah. It is not a general-purpose register
   * id: it names the high byte of %rax used by some guests to carry a
   * variadic argument count without clobbering %al. */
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
  /* Host OS/runtime TLS (e.g. C11 _Thread_local or POSIX/pthread TLS). */
  AIR_TLS_HOST = 0,
  /* Guest peephole rewriting of segmented accesses into helper calls or
   * thread-local C variables (preserves legacy guest compatibility). */
  AIR_TLS_FS_PEEPHOLE = 1,
  /* Real architectural %fs: / %gs: segment-prefix memory accesses (required
   * when compiling a bare-metal or ring-0 guest image). */
  AIR_TLS_FS_GS_REAL = 2,
  /* Standard ELF initial/global-dynamic execution model (PIC/DSO safe). */
  AIR_TLS_GLOBAL_EXEC = 3,
  /* Standard ELF local-exec model (static/main-executable fast path). */
  AIR_TLS_LOCAL_EXEC = 4,
  /* Software-emulated TLS (e.g. WASI/AIRBC or targets without hardware TP). */
  AIR_TLS_EMULATED = 5
} AirTlsModel;

typedef enum {
  AIR_ABI_AIWNIOS_SYSV = 0,  /* guest SysV variant: %ah argc + peephole TLS */
  AIR_ABI_TEMPLEOS_PEEPHOLE = 1, /* classic stack convention, hosted TLS */
  AIR_ABI_TEMPLEOS_NATIVE = 2,   /* classic stack convention, real FS/GS */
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

/* Zero a profile before filling it in. argc_reg keeps its "unused" sentinel
 * instead of the all-zero GPR id 0. */
static inline void air_abi_profile_init(AirAbiProfile *p) {
  if (!p) return;
  *p = (AirAbiProfile){0};
  p->argc_reg = AIR_ABI_REG_NONE;
}

/* Cheap structural check for a borrowed profile: array counts fit their fixed
 * files, register ids are addressable and enums/scalars are in range. It is
 * deliberately weaker than air_abi_profile_validate() (which also checks
 * uniqueness and return/saved disjointness) so header-only layout consumers
 * can reject heap garbage without linking the full library. */
static inline int air_abi_profile_shape_valid(const AirAbiProfile *p) {
  if (!p) return 0;
  if ((unsigned)p->preset > (unsigned)AIR_ABI_CUSTOM ||
      (unsigned)p->arch > (unsigned)AIR_ARCH_WASM64 ||
      (unsigned)p->tls_model > (unsigned)AIR_TLS_EMULATED)
    return 0;
  if (p->stack_cleanup != AIR_STACK_CLEANUP_CALLER &&
      p->stack_cleanup != AIR_STACK_CLEANUP_CALLEE)
    return 0;
  if (p->n_int_arg_regs > AIR_ABI_MAX_ARG_REGS ||
      p->n_fp_arg_regs > AIR_ABI_MAX_ARG_REGS ||
      p->n_int_ret_regs > AIR_ABI_MAX_RET_REGS ||
      p->n_fp_ret_regs > AIR_ABI_MAX_RET_REGS)
    return 0;
  for (uint8_t i = 0; i < p->n_int_arg_regs; i++)
    if (p->int_arg_regs[i] >= 64) return 0;
  for (uint8_t i = 0; i < p->n_fp_arg_regs; i++)
    if (p->fp_arg_regs[i] >= 64) return 0;
  for (uint8_t i = 0; i < p->n_int_ret_regs; i++)
    if (p->int_ret_regs[i] >= 64) return 0;
  for (uint8_t i = 0; i < p->n_fp_ret_regs; i++)
    if (p->fp_ret_regs[i] >= 64) return 0;
  if (p->arch == AIR_ARCH_X86_64 &&
      ((p->callee_saved_gpr_mask | p->callee_saved_fp_mask) & ~UINT64_C(0xffff)))
    return 0;
  if (p->argc_reg != AIR_ABI_REG_NONE && p->argc_reg != AIR_ABI_REG_AH &&
      (p->argc_reg < 0 || p->argc_reg >= 16))
    return 0;
  if (p->stack_align && (p->stack_align & (p->stack_align - 1)))
    return 0;
  return 1;
}

struct AirFunction;

/* Optional embedder hook: resolve a per-function ABI when the function has no
 * explicit AirFunction.abi_profile attachment. Return non-zero and fill `out`
 * to apply it. The pointer is the AirFunction being compiled; a client that
 * includes air/ir.h can cast it to `const AirFunction *`. */
typedef int (*AirAbiFunctionResolver)(const struct AirFunction *f,
                                      AirAbiProfile *out, void *context);

/* Install (or clear with NULL) the resolver for this thread. Precedence for a
 * compiled function: AirFunction.abi_profile, then this resolver, then the
 * thread-local profile stack, then the target's native descriptor. */
void air_abi_set_function_resolver(AirAbiFunctionResolver resolver, void *context);

/* Run the installed resolver, if any. Returns 1 when it produced a profile. */
int air_abi_resolve_function(const struct AirFunction *f, AirAbiProfile *out);

/* Check a profile against a stack-machine backend (Wasm, JVM). Such a backend
 * passes every argument as a local/operand-stack word, so push_all_args
 * describes the only passing model and is accepted either way, while a
 * register argument file cannot be expressed. Returns NULL when usable, or a
 * static reason string. */
const char *air_abi_stack_machine_reject(const AirAbiProfile *p);

/* Initialize `out` from one of the built-in presets. */
void air_abi_profile_init_preset(AirAbiPreset preset, AirAbiProfile *out);

/* Return the default ABI preset for a target architecture and language mode.
 * Non-guest modes and non-x86-64 targets always select their native ABI. */
AirAbiPreset air_abi_default_preset(AirAbiArch arch, int is_holyc);

/* Name / parsing helpers. Parse functions return 0 on success, -1 on error. */
const char *air_abi_arch_name(AirAbiArch arch);
const char *air_abi_preset_name(AirAbiPreset preset);
const char *air_tls_model_name(AirTlsModel model);
const char *air_abi_argc_reg_name(int8_t reg);

int air_abi_arch_parse(const char *spec, AirAbiArch *out);
int air_tls_model_parse(const char *spec, AirTlsModel *out);

/* Parse an ABI specification of the form `[preset][,key=value...]` into `out`.
 * NULL, empty string, or "default" selects air_abi_default_preset(arch,
 * is_holyc). The first token may also be a preset name on its own.
 *
 * Recognized keys (all optional, later keys win):
 *   arch=x86_64|aarch64|riscv64|s390x|e2k|airbc|wasm32|wasm64
 *   name=TEXT
 *   tls=host|fs-peephole|fs-gs-real|global-exec|local-exec|emulated
 *   argc-reg=none|ah|REG
 *   stack-cleanup=caller|callee
 *   stack-align=N (power of two, 1..256)
 *   red-zone=N (0..4096)
 *   shadow-space=N (0..4096)
 *   variadic-fp-in-gpr=0|1
 *   push-args=0|1
 *   holyc-mode=0|1
 *   int-args=LIST | N       (N is shorthand for the first N preset regs)
 *   fp-args=LIST  | N
 *   int-rets=LIST
 *   fp-rets=LIST
 *   callee-saved-gpr=LIST   (replaces the mask)
 *   callee-saved-fp=LIST
 *
 * LIST is '+', '|', or ':' separated. An entry is a register name, a decimal
 * register id, or a 0x-prefixed mask literal. Register names accept the
 * x86-64 GPR names (rax..r15, plus 32-bit aliases), xmmN/vN/fN for FP banks,
 * and xN/rN/aN/sN generics. Values are validated by
 * air_abi_profile_validate(). */
int air_abi_profile_parse(const char *spec, AirAbiArch arch, int is_holyc,
                          AirAbiProfile *out, char *err, size_t err_cap);

/* Convenience: parse a specification and push it as the active profile.
 * On failure the profile stack is unchanged. */
int air_abi_push_spec(const char *spec, AirAbiArch arch, int is_holyc,
                      char *err, size_t err_cap);

/* Validate register counts, ids, uniqueness, stack alignment, argc register,
 * and return/save disjointness. Returns 0 when valid; -1 with a message in
 * err otherwise. */
int air_abi_profile_validate(const AirAbiProfile *p, char *err, size_t err_cap);

/* Thread-local active-profile stack so scopes (for example a directive block)
 * can push a temporary ABI/TLS contract and pop back cleanly. The empty stack
 * returns the fallback profile (AIR_ABI_SYSV unless a client replaces it with
 * air_abi_set_fallback_profile). */int air_abi_push_profile(const AirAbiProfile *profile);
int air_abi_pop_profile(void);
const AirAbiProfile *air_abi_current_profile(void);
/* Number of explicitly pushed profiles. Zero means the fallback profile is
 * active; a target can use this to keep its native descriptor on the empty
 * stack and honor a client profile only when one is pushed. */
unsigned air_abi_profile_depth(void);
void air_abi_reset_profile_stack(void);
/* Replace the profile returned by an empty stack. Passing NULL restores the
 * built-in AIR_ABI_SYSV fallback. */
int air_abi_set_fallback_profile(const AirAbiProfile *profile);

/* Separate thread-local TARGET stack for ABI profiles requested by consumer
 * compile-time directives (e.g. HolyC #exe{} blocks). Distinct from the base
 * stack so a target AOT request never alters the driver's active contract. */
int air_abi_target_push_profile(const AirAbiProfile *profile);
int air_abi_target_pop_profile(void);
const AirAbiProfile *air_abi_target_current_profile(void);
void air_abi_target_reset_profile_stack(void);

/* Format a concise single-line summary of `p` into `buf`. */
int air_abi_profile_format(const AirAbiProfile *p, char *buf, size_t cap);

#ifdef __cplusplus
}
#endif

#endif /* AIR_ABI_PROFILE_H */
