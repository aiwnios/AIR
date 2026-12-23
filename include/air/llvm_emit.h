#ifndef AIR_LLVM_EMIT_H
#define AIR_LLVM_EMIT_H

#include "air.h"
#include <stddef.h>
#include <stdio.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
  AIR_LLVM_SYM_NONE = 0,
  AIR_LLVM_SYM_DIRECT = 1,   /* Direct symbol address (@name) */
  AIR_LLVM_SYM_SLOT = 2,     /* Indirect 64-bit pointer slot (load ptr from @name) */
  AIR_LLVM_SYM_BLOB = 3,     /* Internal rodata/data blob (@name) */
} AirLlvmSymKind;

typedef struct AirLlvmCallbacks {
  void *ctx;
  /* Resolve AIR_DATA_ADDR / AIR_SHORT_ADDR (data_idx, is_short) to an LLVM
   * symbol name (without leading '@'). Returns AirLlvmSymKind. */
  AirLlvmSymKind (*resolve_data)(void *ctx, int data_idx, int is_short,
                                 char *name_out, size_t cap);
  /* Resolve a direct AIR_CALL (call->is_short != 0) to an LLVM symbol name
   * (without leading '@'). Returns AIR_LLVM_SYM_DIRECT for a direct call
   * (@name), AIR_LLVM_SYM_SLOT for an indirect call through a 64-bit pointer
   * slot (@name), or AIR_LLVM_SYM_NONE to decline. */
  AirLlvmSymKind (*resolve_call)(void *ctx, const AirCall *call,
                                 char *name_out, size_t cap);
} AirLlvmCallbacks;

typedef struct AirLlvmOptions {
  const char *fn_name;   /* LLVM function symbol name (without '@'). */
  int is_internal;       /* 1 = internal linkage, 0 = external linkage. */
  int no_red_zone;       /* 1 = emit "no-red-zone" attribute. */
  int tls_fs_segment;    /* 0 = %gs (addrspace(256)), 1 = %fs (addrspace(257)). */
  int win64_cc;          /* 1 = emit win64cc on function definitions & calls. */
  int tls_aarch64_x28;   /* 1 = AArch64 reserved x28 TLS (+reserve-x28, ldr [x28,#off]). */
} AirLlvmOptions;

/* Zero an LLVM emission options record before filling it in. */
static inline void air_llvm_options_init(AirLlvmOptions *o) {
  if (o) *o = (AirLlvmOptions){0};
}

/* Emit an AirFunction as a complete LLVM IR `define ... { ... }` function into
 * a newly allocated NUL-terminated buffer (*out_str, *out_len). Caller frees
 * *out_str with free(). Returns NULL on success, or a static diagnostic string
 * explaining why the function was declined (*out_str is untouched on error). */
const char *air_emit_llvm_fn_str(char **out_str, size_t *out_len,
                                 const AirFunction *f,
                                 const AirLlvmOptions *opts,
                                 const AirLlvmCallbacks *cb);

/* Convenience wrapper that writes air_emit_llvm_fn_str() directly to `out`. */
const char *air_emit_llvm_fn(FILE *out, const AirFunction *f,
                             const AirLlvmOptions *opts,
                             const AirLlvmCallbacks *cb);

/* Return static string containing standard LLVM intrinsic declarations. */
const char *air_llvm_intrinsics_str(void);

/* Emit standard LLVM intrinsic declarations referenced by air_emit_llvm_fn(). */
void air_emit_llvm_intrinsics(FILE *out);

#ifdef __cplusplus
}
#endif

#endif /* AIR_LLVM_EMIT_H */
