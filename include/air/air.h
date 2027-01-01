#ifndef AIR_AIR_H
#define AIR_AIR_H

#include "ir.h"

/* C literals can borrow mutable arrays with no allocation or serialization.
 * Optional passes that grow the IR require caller-owned heap storage. */
#define AIR_ARRAY_COUNT(a) (sizeof(a) / sizeof((a)[0]))
#define AIR_LITERAL(values, blocks)                                           \
  .v = (values), .nv = AIR_ARRAY_COUNT(values),                                \
  .block = (blocks), .nb = AIR_ARRAY_COUNT(blocks)

typedef enum {
  AIR_TARGET_X64_SYSV,
  AIR_TARGET_X64_WIN64,
  AIR_TARGET_AARCH64,
  AIR_TARGET_RV64,
  AIR_TARGET_WASM64, /* Standalone Wasm module, exports run and memory. */
  AIR_TARGET_WASM32,
  AIR_TARGET_WASM64_AUX, /* Late-link host-runtime bindings, scalar subset. */
  AIR_TARGET_E2K, /* Experimental jump-only guest ABI, not the native LCC ABI. */
  AIR_TARGET_S390X, /* Linux-on-Z 64-bit big-endian ELF ABI. */
} AirTarget;

/* Targets that natively codegen AIR_I32 / AIR_U32 SSA values and AirVars
 * without widening them to AIR_U64 + ZEXT/SEXT in integer legalization. */
static inline int air_target_native_i32(AirTarget target) {
  switch (target) {
  case AIR_TARGET_X64_SYSV:
  case AIR_TARGET_X64_WIN64:
  case AIR_TARGET_AARCH64:
  case AIR_TARGET_RV64:
  case AIR_TARGET_WASM64:
  case AIR_TARGET_WASM32:
  case AIR_TARGET_WASM64_AUX:
  case AIR_TARGET_S390X:
    return 1;
  default:
    return 0;
  }
}

typedef struct {
  uint8_t *bytes;
  size_t size;
} AirMachineCode;

/* Legacy numeric placeholder for a Wasm object table identity
 * (base + symbol id). Provenance is carried by AirValue.symbol_kind; the
 * magnitude alone never means "symbol". */
#define AIR_WASM_TABLE_ADDR_BASE UINT64_C(0x7FFF000000000000)

typedef enum {
  AIR_RELOC_X64_DATA, AIR_RELOC_X64_SHORT_ADDR, AIR_RELOC_X64_SHORT_CALL,
  AIR_RELOC_AARCH64_REL, AIR_RELOC_RV64_REL, AIR_RELOC_RAW,
  AIR_RELOC_WASM_I64, /* 10-byte i64.const signed LEB128 absolute address. */
  AIR_RELOC_WASM_FUNC, /* Wasm object: function index LEB at `site`. */
  AIR_RELOC_WASM_GLOBAL, /* Wasm object: global index LEB at `site`. */
  AIR_RELOC_WASM_MEMADDR, /* Wasm object: memory address LEB at `site`; id is
                             a data-entry index, addend an offset within it. */
  AIR_RELOC_WASM_TABLE, /* Wasm object: table index at `site`; id is a symbol. */
  AIR_RELOC_WASM_TYPE,  /* Wasm object: call_indirect type index at `site`. */
  AIR_RELOC_E2K_LITERAL64, /* 8 bytes: LE high word followed by LE low word. */
  AIR_RELOC_S390X_REL, /* 6-byte larl with 32-bit signed halfword disp at +2. */
  AIR_RELOC_S390X_PLT, /* Same field, but a brasl/jg call target (R_390_PLT32DBL). */
  AIR_RELOC_X64_ABS32, AIR_RELOC_X64_ABS32S, /* ELF absolute 32-bit address */
  AIR_RELOC_X64_TLSGD, /* ELF general-dynamic TLS index */
  AIR_RELOC_X64_TPOFF32, /* ELF local-exec TLS TP offset */
  AIR_RELOC_X64_GOTTPOFF, /* ELF initial-exec TLS GOT TP offset */
  AIR_RELOC_X64_REX_GOTPCRELX /* ELF relaxable address through GOT */
} AirRelocKind;

typedef struct {
  AirRelocKind kind;
  unsigned site;       /* Offset relative to code.bytes. */
  unsigned id;         /* Host data id, or raw relocation-table start. */
  int64_t addend;
  unsigned count;      /* Raw relocation count, or fixed encoded field size. */
} AirReloc;

typedef struct {
  AirReloc *items;
  size_t count;
  size_t cap; /* capacity, so appends never shrink a pre-reserved array */
} AirRelocs;

typedef struct {
  const char *message; /* Static storage; NULL on success. */
  unsigned line;      /* Source line when the rejected operation has one. */
} AirCompileError;

#ifdef __cplusplus
extern "C" {
#endif

/* Compile trusted IR in place with the baseline optimization pass. This API
 * emits self-contained code only. Use backend layouts directly for host
 * symbol/blob relocation and raw assembly. Output must be zero-initialized
 * (or disposed); on success it owns bytes. No executable memory is allocated. */
int air_compile(AirTarget target, AirFunction *f, AirMachineCode *out);
/* Compile without changing the source arrays. Useful for comparing targets.
 * The regular air_compile path remains zero-copy. */
int air_compile_copy(AirTarget target, const AirFunction *f, AirMachineCode *out);
/* Low-level emit for explicit host bindings. code and relocs start zeroed.
 * The caller resolves the returned offsets before executing the bytes. */
int air_compile_relocatable(AirTarget target, AirFunction *f,
                            AirMachineCode *code, AirRelocs *relocs);
/* Like air_compile (relocs=NULL) or air_compile_relocatable, with diagnostics.
 * Unsupported lowering returns zero and never publishes partial code. */
int air_compile_detailed(AirTarget target, AirFunction *f, AirMachineCode *code,
                         AirRelocs *relocs, AirCompileError *error);
/* A native request retains the existing frontend's typed source identity and
 * requested pipeline. All arrays and request contents are borrowed until the
 * synchronous batch returns. Every function must be ready independently (in
 * particular IPRA clobbers must already be published); compile order is input
 * order. A function, its mutable arrays and its request must not be shared
 * between simultaneous entries. */
typedef struct AirCrossRequest AirCrossRequest;
typedef struct {
  AirCrossRequest *cross;
  unsigned simd; /* 1: the optional SysV SIMD trial, including scalar rollback */
  /* Producer certifies independent, stable per-function observer/ABI state
   * and mutable array ownership until ordered emission. Zero stays serial. */
  unsigned ready_cohort;
} AirBatchNativeRequest;
/* For native requests no raw-source precomputation is installed: legalization
 * and SIMD trials can change the CFG and slot generation even at equal
 * dimensions. The canonical per-function consumer solves the current graph.
 * NULL native selects the existing plain backend batch policy. */
int air_compile_batch(AirTarget target, AirFunction *const *fns,
                      const AirBatchNativeRequest *native,
                      AirMachineCode *codes, AirRelocs *relocs,
                      AirCompileError *errors, unsigned count);
void air_compile_batch_ssa_precompute(AirFunction *const *fns, unsigned count,
                                      void **ssa_slab_out);
void air_compile_batch_precompute(AirTarget target, AirFunction *const *fns,
                                  const void *const *allocs,
                                  unsigned count, int exact_post_sched,
                                  void **slab_out);
void air_compile_batch_clear(AirFunction *const *fns, unsigned count,
                             void *slab);
/* Resolve the client ABI profile for one function without a target-specific
 * register view: per-function attachment, then the embedder resolver, then the
 * top of the thread-local scope. Returns 1 and fills `out` when a client
 * profile is active, or 0 when the target's native descriptor applies.
 * Stack-machine backends use this to validate what a profile can express. */
int air_abi_resolve_for_function(const AirFunction *f, AirAbiProfile *out);
/* Optional host-runtime binding names and ABI constants for Wasm AUX/JIT/AOT
 * emission. Zero/NULL fields select the default runtime bindings cleanly so
 * embedders can decouple import names and word-ABI width from any single host. */
/* Signature of one call site, for call_indirect type selection. `params` is
 * borrowed for the duration of the call to the resolver. */
typedef struct {
  unsigned nparams;
  const AirType *params;
  AirType ret;
} AirWasmCallSig;

typedef struct {
  unsigned fixed_word_argc;    /* 0 defaults to 16 fixed i64 argument words. */
  const char *import_module;   /* NULL defaults to "env". */
  const char *frame_cell_sym;  /* NULL defaults to "__aiwn_frame_cell". */
  const char *ffi_sym;         /* NULL defaults to "__aiwn_ffi". */
  const char *ffi_suspend_sym; /* NULL defaults to "__aiwn_ffi_suspend". */
  const char *jit_call_sym;    /* NULL defaults to "__aiwn_jit_call". */
  const char *memory_sym;      /* NULL defaults to "memory". */
  const char *scratch_sym;     /* NULL defaults to "__aiwn_scratch". */
  const char *table_sym;       /* NULL defaults to "__indirect_function_table". */
  const char *table_index_sym; /* NULL defaults to "__aiwn_table_index". */
  const char *exn_tag_sym;     /* NULL defaults to "__aiwn_exn_tag". */
  unsigned bundle_import_base; /* 0 defaults to 5 leading bundle imports. */
  unsigned bundle_call_trampoline_base; /* 0 = inline call_runtime; >0 = 6 in-bundle
                                           helpers (0..4 args + generic 5..16). */
  int plain_calls;             /* Bundle bodies: plain call_indirect with an
                                  i64 table index, no runtime JIT bridge. */
  int memory32;                /* Bundle bodies: memory32 instead of memory64. */
  /* Optional per-call signature resolution (see AirWasmJitOptions). */
  int (*call_signature)(void *ctx, const AirFunction *f, unsigned value_id,
                        const AirCall *call, AirWasmCallSig *out);
  void *call_signature_ctx;
  const AirWasmCallSig *call_types;
  unsigned ncall_types;
  /* Relocatable Wasm object output: record index relocations and name the
   * synthesized frame symbols in the caller's symbol table. */
  int object_relocs;
  unsigned frame_cell_symbol;
  unsigned frame_global_symbol;
} AirWasmRuntimeProfile;

/* Wasm64 JIT with cooperative polling on backward edges. The linker must
 * provide the configured suspending FFI import when polling is emitted. */
int air_compile_wasm_jit(AirFunction *f, AirMachineCode *code, AirRelocs *relocs,
                         AirCompileError *error, uint64_t flag_address,
                         uint64_t break_check_index, uint64_t yield_index);
typedef enum { AIR_WASM_GUEST, AIR_WASM_HOST, AIR_WASM_SUSPEND } AirWasmCallee;
typedef struct {
  uint64_t flag, check, yield, guest_base;
  uint64_t suspend[4]; /* Optional indirect host indices requiring JSPI. */
  AirWasmCallee (*classify)(uint64_t); /* Constants only; NULL uses guest_base. */
  const AirWasmRuntimeProfile *profile; /* NULL uses default runtime bindings. */
  int plain_indirect_calls; /* Emit call_indirect directly instead of the
                               runtime JIT bridge for indirect calls. */
  /* Optional per-call signature resolution for standard-ABI modules. The
   * emitter dedupes type-section entries by signature and pads call arguments
   * to the callee's parameter count. Returning 0 keeps the legacy single
   * signature (index 0) for that call. Only used when `bundle` is false. */
  int (*call_signature)(void *ctx, const AirFunction *f, unsigned value_id,
                        const AirCall *call, AirWasmCallSig *out);
  void *call_signature_ctx;
  /* Authoritative module type list for call_indirect indices. Required for
   * body-only emission with a resolver: the emitter dedupes call signatures
   * against it and fails if one is missing. */
  const AirWasmCallSig *call_types;
  unsigned ncall_types;
} AirWasmJitOptions;
int air_compile_wasm_jit_runtime(AirFunction *f, AirMachineCode *code, AirRelocs *relocs,
                                 AirCompileError *error, const AirWasmJitOptions *options);
/* Standard-ABI Wasm module. Functions with table calls require a signature
 * resolver; a zero return uses the caller's own signature. Such modules
 * import the configured table as a table32 of funcref regardless of memory
 * width and do not import the HolyC JIT call bridge. */
int air_compile_wasm_module(AirFunction *f, int memory64, AirMachineCode *code,
                           AirRelocs *relocs, AirCompileError *error,
                           const AirWasmJitOptions *options);
/* Body for a late-linked Wasm64 bundle. Includes local decls and final end,
 * but no size prefix/sections. Uses the configured bundle imports. */
int air_compile_wasm_bundle_body(AirFunction *f, AirMachineCode *body,
                                 AirRelocs *relocs, AirCompileError *error);
int air_compile_wasm_bundle_body_ex(AirFunction *f, AirMachineCode *body,
                                    AirRelocs *relocs, AirCompileError *error,
                                    const AirWasmRuntimeProfile *profile,
                                    uint64_t guest_base);
void air_relocs_dispose(AirRelocs *relocs);
void air_machine_code_dispose(AirMachineCode *out);

#ifdef __cplusplus
}
#endif

#endif
