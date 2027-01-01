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
  /* Typed C only: a producer-proven compiler-synthesized fixed ordinary
   * object copy, represented by the native memmove-shaped AIR_CALL. Not a
   * source call to a function named memmove and not valid for data resolution. */
  AIR_LLVM_SYM_C_MEMMOVE = 4,
} AirLlvmSymKind;

/* Bound explicit synthetic fixed copies at the LLVM module boundary.
 * AIR_MEMORY copy mode remains 1..128 on every backend. */
enum { AIR_LLVM_C_MEMMOVE_MAX = 1u << 20 };

typedef struct AirLlvmCallbacks {
  void *ctx;
  /* Resolve AIR_DATA_ADDR / AIR_SHORT_ADDR (data_idx, is_short) to an LLVM
   * symbol name (without leading '@'). Returns AirLlvmSymKind. */
  AirLlvmSymKind (*resolve_data)(void *ctx, int data_idx, int is_short,
                                 char *name_out, size_t cap);
  /* Resolve a direct AIR_CALL (call->is_short != 0) to an LLVM symbol name
   * (without leading '@'). Returns AIR_LLVM_SYM_DIRECT for a direct call
   * (@name), AIR_LLVM_SYM_SLOT for an indirect call through a 64-bit pointer
   * slot (@name), or AIR_LLVM_SYM_NONE to decline. The typed C callback may
   * return AIR_LLVM_SYM_C_MEMMOVE only for a proven synthetic fixed copy;
   * it supplies the exact ptr(ptr,ptr,u64) signature separately. */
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

/* Exact hosted x86-64 SysV scalar C ABI boundary. AIR's ordinary value
 * carriers and scalar calling flags intentionally do not encode source
 * pointer, narrow integer, or float ABI types. The C module producer must
 * supply the source-proven signature for the function and each call.
 * Fixed scalar calls, direct ordinary-promoted scalar variadic calls,
 * fixed-prototype indirect scalar calls, and semantic variadic definitions.
 * Callers declare llvm.va_start.p0(ptr), llvm.va_copy.p0(ptr, ptr),
 * llvm.va_end.p0(ptr) as needed. Aggregate/non-SysV ABI remains unsupported.
 * The generic AIR LLVM API and options/callbacks layout above are unchanged. */
typedef enum AirLlvmCType {
  AIR_LLVM_C_VOID = 0, AIR_LLVM_C_BOOL,
  AIR_LLVM_C_I8, AIR_LLVM_C_U8, AIR_LLVM_C_I16, AIR_LLVM_C_U16,
  AIR_LLVM_C_I32, AIR_LLVM_C_U32, AIR_LLVM_C_I64, AIR_LLVM_C_U64,
  AIR_LLVM_C_PTR, AIR_LLVM_C_F32, AIR_LLVM_C_F64,
  /* Exact source coercions for 16-byte, align-8, two-INTEGER records.
   * The flat physical plan uses BYVAL16 only on complete GP rollback. */
  AIR_LLVM_C_PAIR, AIR_LLVM_C_I64_I32, AIR_LLVM_C_PTR_I32, AIR_LLVM_C_BYVAL16,
  AIR_LLVM_C_I128, AIR_LLVM_C_U128, AIR_LLVM_C_I128_STACK
} AirLlvmCType;

/* Packed source ABI descriptors; no machine AIR or wire format change.
 * Integer pieces use byte widths 1..8, then exact pointer/FP/vector types. */
enum {
  AIR_LC_REG = 0x10000000, AIR_LC_MEM = 0x20000000,
  AIR_LC_BYVAL = 0x30000000, AIR_LC_SRET = 0x40000000,
  AIR_LC_PIECE = 0x50000000, AIR_LC_TAG = 0x70000000,
  AIR_LC_PTR = 9, AIR_LC_FLOAT, AIR_LC_DOUBLE, AIR_LC_V2F32,
  AIR_LC_V16I8, AIR_LC_V8I16, AIR_LC_V4I32, AIR_LC_V2I64,
  AIR_LC_V4F32, AIR_LC_V2F64
};
static inline AirLlvmCType air_lc_reg(unsigned size,unsigned align,unsigned lo,unsigned hi){
  return (AirLlvmCType)(AIR_LC_REG | (align<<15) | (size<<10) | (hi<<5) | lo);
}
static inline AirLlvmCType air_lc_memory(unsigned tag,unsigned size,unsigned align){
  return (AirLlvmCType)(tag | (size<<5) | align);
}
static inline unsigned air_lc_tag(AirLlvmCType t){return ((unsigned)t)&AIR_LC_TAG;}
static inline unsigned air_lc_size(AirLlvmCType t){
  return air_lc_tag(t)==AIR_LC_REG?((unsigned)t>>10)&31:((unsigned)t&~AIR_LC_TAG)>>5;
}
static inline unsigned air_lc_align(AirLlvmCType t){
  return air_lc_tag(t)==AIR_LC_REG?((unsigned)t>>15)&31:(unsigned)t&31;
}
static inline unsigned air_lc_piece(AirLlvmCType t,unsigned lane){return ((unsigned)t>>(lane*5))&31;}
static inline unsigned air_lc_piece_class(unsigned p){return !p?0:p<=AIR_LC_PTR?AIR_ABI_INTEGER:AIR_ABI_SSE;}
static inline unsigned air_lc_piece_size(unsigned p){return p<=8?p:p==AIR_LC_FLOAT?4:p>=AIR_LC_V16I8?16:8;}


/* Only the typed C definition consumes this source-level optimization
 * policy. It is not a calling-convention property. Zero preserves old output. */
typedef enum AirLlvmCInlinePolicy {
  AIR_LLVM_C_INLINE_NONE=0, AIR_LLVM_C_INLINE_ALWAYS, AIR_LLVM_C_INLINE_NEVER
} AirLlvmCInlinePolicy;
/* Symbol visibility is source linkage metadata, not a call ABI property.
 * Only typed C definitions and matching declarations consume it. */
typedef enum AirLlvmCVisibility {
  AIR_LLVM_C_VIS_DEFAULT=0, AIR_LLVM_C_VIS_HIDDEN, AIR_LLVM_C_VIS_PROTECTED
} AirLlvmCVisibility;
typedef struct AirLlvmCSignature {
  AirLlvmCType result;
  const AirLlvmCType *params;
  unsigned argc; /* actual args for a call, declared args for a definition */
  unsigned fixed_argc; /* variadic: exact declared prefix, otherwise 0 */
  int variadic; /* declaration/def: argc==fixed_argc; call: includes tail */
  AirLlvmCInlinePolicy inline_policy;
  AirLlvmCVisibility visibility;
  /* Source-proven direct fixed scalar external returns-twice declaration
   * and call-site contract. Never inferred from native register assignment. */
  int returns_twice;
  /* Function-local sorted AIR blocks of source address-taken labels.
   * Calls and ordinary functions use zero. Source adapter proves origins. */
  const unsigned *indirect_targets;
  unsigned nindirect_targets;
} AirLlvmCSignature;

/* Result must remain valid while the call is emitted; NULL declines. The
 * callback supplies the original, exactly validated C source call signature,
 * not a guess based on machine argument register classes. */
typedef const AirLlvmCSignature *(*AirLlvmCCallSignature)(
    void *ctx, const AirCall *call, unsigned value_id);

/* Shared spelling helpers for declarations. NULL type name for invalid
 * enum; extension attribute is "" for types needing no sign/zeroext. */
const char *air_llvm_c_type_name(AirLlvmCType t);
const char *air_llvm_c_ext_attr(AirLlvmCType t);
/* Empty for default, keyword and space for non-default, NULL if invalid. */
const char *air_llvm_c_visibility_spelling(AirLlvmCVisibility v);
/* Whether t is an ordinary C scalar after default argument promotions. */
int air_llvm_c_promoted_vararg(AirLlvmCType t);
int air_llvm_c_is_aggregate(AirLlvmCType t);
int air_llvm_c_is_i128(AirLlvmCType t);
/* Produce a physical slot signature from source-proven logical types.
 * Same all-or-stack GP/SSE bank policy as native CIR→AIR. Aggregate
 * variadics intentionally remain outside this bounded profile. */
int air_llvm_c_flatten_signature(const AirLlvmCSignature *source,
    AirLlvmCSignature *flat, AirLlvmCType params[64]);

/* Emit an exact typed C ABI scalar function. Otherwise the buffer ownership
 * and diagnostic behavior are the same as air_emit_llvm_fn_str(). */
const char *air_emit_llvm_c_fn_str(char **out_str, size_t *out_len,
    const AirFunction *f, const AirLlvmOptions *opts,
    const AirLlvmCallbacks *cb, const AirLlvmCSignature *sig,
    AirLlvmCCallSignature sig_cb, void *sig_ctx);
const char *air_emit_llvm_c_fn(FILE *out, const AirFunction *f,
    const AirLlvmOptions *opts, const AirLlvmCallbacks *cb,
    const AirLlvmCSignature *sig, AirLlvmCCallSignature sig_cb, void *sig_ctx);

/* Return static string containing standard LLVM intrinsic declarations. */
const char *air_llvm_intrinsics_str(void);

/* Emit standard LLVM intrinsic declarations referenced by air_emit_llvm_fn(). */
void air_emit_llvm_intrinsics(FILE *out);

#ifdef __cplusplus
}
#endif

#endif /* AIR_LLVM_EMIT_H */
